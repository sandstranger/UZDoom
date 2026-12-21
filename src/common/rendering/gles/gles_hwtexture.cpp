/*
** gles_hwtexture.cpp
**
** GL texture abstraction
**
**---------------------------------------------------------------------------
**
** Copyright 2019 Christoph Oelckers
** Copyright 2019-2025 GZDoom Maintainers and Contributors
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
** Code written prior to 2026 is also licensed under:
**
** SPDX-License-Identifier: BSD-3-Clause
**
**---------------------------------------------------------------------------
**
*/

#include "gles_system.h"

#include "c_cvars.h"
#include "hw_material.h"

#include "hw_cvars.h"
#include "gles_renderer.h"
#include "gles_samplers.h"
#include "gles_renderstate.h"
#include "gles_hwtexture.h"
#include "printf.h"
#include "bctranscode.h"
#include "astccache.h"
#include "filesystem.h"
#include "image.h"
#include "memstats.h"
#include <algorithm>
#include <vector>

EXTERN_CVAR(Int, gl_texture_astc_transcode)

#ifndef GL_TEXTURE_MAX_LEVEL
#define GL_TEXTURE_MAX_LEVEL 0x813D	// (GLES 3.0 / desktop GL; the compressed path runs on those only)
#endif

namespace OpenGLESRenderer
{


TexFilter_s TexFilter[] = {
	{GL_NEAREST,					GL_NEAREST,		false},
	{GL_NEAREST_MIPMAP_NEAREST,		GL_NEAREST,		true},
	{GL_LINEAR,						GL_LINEAR,		false},
	{GL_LINEAR_MIPMAP_NEAREST,		GL_LINEAR,		true},
	{GL_LINEAR_MIPMAP_LINEAR,		GL_LINEAR,		true},
	{GL_NEAREST_MIPMAP_LINEAR,		GL_NEAREST,		true},
	{GL_LINEAR_MIPMAP_LINEAR,		GL_NEAREST,		true},
};

//===========================================================================
//
//	Static texture data
//
//===========================================================================
unsigned int FHardwareTexture::lastbound[FHardwareTexture::MAX_TEXTURES];

void FHardwareTexture::SetTextureBytes(size_t bytes)
{
	StatTextureBytes.fetch_add((int64_t)bytes - (int64_t)texMemory, std::memory_order_relaxed);
	texMemory = bytes;
}

//===========================================================================
//
// A BGRA image at half the size (2x2 pixels averaged, 1x2 / 2x1 at an odd edge: as the ASTC chains' mip levels)
//
//===========================================================================

static void HalveBGRA(const uint8_t *src, int w, int h, std::vector<uint8_t> &out)
{
	const int nw = std::max(1, w >> 1), nh = std::max(1, h >> 1);
	out.resize((size_t)nw * nh * 4);
	for (int y = 0; y < nh; y++)
	{
		const int y0 = std::min(y * 2, h - 1), y1 = std::min(y * 2 + 1, h - 1);
		for (int x = 0; x < nw; x++)
		{
			const int x0 = std::min(x * 2, w - 1), x1 = std::min(x * 2 + 1, w - 1);
			const uint8_t *a = src + ((size_t)y0 * w + x0) * 4, *b = src + ((size_t)y0 * w + x1) * 4;
			const uint8_t *c = src + ((size_t)y1 * w + x0) * 4, *d = src + ((size_t)y1 * w + x1) * 4;
			uint8_t *o = out.data() + ((size_t)y * nw + x) * 4;
			for (int i = 0; i < 4; i++)
				o[i] = (uint8_t)((a[i] + b[i] + c[i] + d[i] + 2) >> 2);
		}
	}
}

//===========================================================================
//
//	Loads the texture image into the hardware
//
// NOTE: For some strange reason I was unable to find the source buffer
// should be one line higher than the actual texture. I got extremely
// strange crashes deep inside the GL driver when I didn't do it!
//
//===========================================================================

unsigned int FHardwareTexture::CreateTexture(unsigned char * buffer, int w, int h, int texunit, bool mipmap, const char *name, bool noGLSwizzle /*= false*/)
{
	int rh,rw;
	int texformat = GL_RGBA;// TexFormat[gl_texture_format];
	bool deletebuffer=false;
	bool noData = false;

	// When running in SW mode buffer will be null, so set it to the texBuffer already created
	// There could be other use cases I do not know about which means this is a bad idea..
	if (buffer == nullptr)
		buffer = texBuffer;

	bool firstCall = glTexID == 0;
	if (firstCall)
	{
		glGenTextures(1, &glTexID);
		samplerKey = 0;	// (a new texture: its sampler state is the defaults)
	}

	int textureBinding = UINT_MAX;
	if (texunit == -1)	glGetIntegerv(GL_TEXTURE_BINDING_2D, &textureBinding);
	if (texunit > 0) glActiveTexture(GL_TEXTURE0+texunit);
	if (texunit >= 0) lastbound[texunit] = glTexID;
	glBindTexture(GL_TEXTURE_2D, glTexID);


	rw = GetTexDimension(w);
	rh = GetTexDimension(h);

	if (!buffer)
	{
		// The texture must at least be initialized if no data is present.
		mipmapped = false;
		buffer=(unsigned char *)calloc(4,rw * (rh+1));
		deletebuffer=true;
		noData = true;
		//texheight=-h;
	}
	else
	{
		if (rw < w || rh < h)
		{
			// The texture is larger than what the hardware can handle so scale it down.
			unsigned char * scaledbuffer=(unsigned char *)calloc(4,rw * (rh+1));
			if (scaledbuffer)
			{
				Resize(w, h, rw, rh, buffer, scaledbuffer);
				deletebuffer=true;
				buffer=scaledbuffer;
			}
		}


	}
	// store the physical size.

	int sourcetype;
	bool swapRB = false;
	unsigned char *swapped = nullptr;

	if (gles.esVersion > 0 && gles.glesMode != GLES_MODE_GLES)
	{
		// OpenGL ES 2.0 / 3.0 (Android). 1 byte: GL_ALPHA (the shaders read alpha; core in both,
		// unlike GL_RED in GLES 2.0 and texture swizzles). 4 bytes arrive in BGRA order: GL_BGRA
		// needs EXT_texture_format_BGRA8888 (internal format BGRA as well); without it the data
		// is uploaded as RGBA and red/blue are swapped by texture swizzle (GLES 3.0) or on the CPU.
		if (glTextureBytes == 1)
		{
			glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
			sourcetype = texformat = GL_ALPHA;
		}
		else if (noGLSwizzle)
		{
			// the data is already in RGBA order (Selaco's lightmaps)
			sourcetype = texformat = GL_RGBA;
		}
		else if (noData)
		{
			// Without data the texture is a copy (the wipe screens): RGBA like the frame buffers it is copied from, as
			// the GL renderer has it. A copy into a BGRA_EXT texture is no GLES 3.0 copy, and ANGLE does it with a draw
			// whose pass loads the whole target first (two full screen loads in the frame a wipe starts).
			sourcetype = texformat = GL_RGBA;
		}
		else if (gles.bgraTextures)
		{
			sourcetype = texformat = GL_BGRA;
		}
		else
		{
			sourcetype = texformat = GL_RGBA;
			swapRB = true;
			if (!gles.textureSwizzle && buffer)
			{
				const size_t n = size_t(rw) * size_t(rh);
				swapped = (unsigned char *)malloc(n * 4);
				if (swapped)
				{
					for (size_t i = 0; i < n; i++)
					{
						swapped[i * 4 + 0] = buffer[i * 4 + 2];
						swapped[i * 4 + 1] = buffer[i * 4 + 1];
						swapped[i * 4 + 2] = buffer[i * 4 + 0];
						swapped[i * 4 + 3] = buffer[i * 4 + 3];
					}
				}
			}
		}
	}
	else if (gles.glesMode == GLES_MODE_GLES)
	{
		if (glTextureBytes == 1)
		{
			glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
			sourcetype = GL_ALPHA;
			texformat = GL_ALPHA;
		}
		else
		{
			sourcetype = GL_BGRA; // These two must be the same
			texformat = GL_BGRA;
		}
	}
	else
	{
		if (glTextureBytes == 1) //Use Red channel instread becuase Alpha does not work in OpenGL, swizzle later
		{
			glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
			sourcetype = GL_RED;
			texformat = GL_RED;
		}
		else
		{
			sourcetype = GL_BGRA;
#ifdef ANDROID //karin: These two must be the same on OpenGLES
			texformat = GL_BGRA;
#else
			texformat = GL_RGBA;
#endif
		}
	}

	// Forced ASTC on the GLES 3.2 path (setForceASTCTextures, the launcher's choice): the textures with data (not the
	// copies and render targets, the 1 byte ones, Selaco's lightmaps) as ASTC - the launcher's footprint for a mipmapped
	// texture, 4x4 for one without mips - with mip levels built on the CPU (glGenerateMipmap takes no compressed
	// textures)
	int astcLevels = 0;
	if (ForcedASTC() && !noData && !noGLSwizzle && !noCompress && glTextureBytes == 4)
	{
		const bool mips = mipmap && TexFilter[gl_texture_filter].mipmapping;
		const int levels = mips ? BCT_FullMipLevels(rw, rh) : 1;
		const int astcFormat = BCT_ForcedASTCFormat(mips);
		std::vector<uint8_t> astc;
		uint64_t chainHash = 0;
		if (astcFormat != 0 && ASTCCache::EncodeBGRA(buffer, rw, rh, levels, astcFormat, astc, &chainHash))
		{
			glGetError();	// (what came before is not this upload's)
			size_t pos = 0;
			int lw = rw, lh = rh;
			for (int level = 0; level < levels; level++)
			{
				const size_t size = BCT_LevelSize(astcFormat, lw, lh);
				glCompressedTexImage2D(GL_TEXTURE_2D, level, astcFormat, lw, lh, 0, (GLsizei)size, astc.data() + pos);
				pos += size;
				lw = std::max(1, lw >> 1);
				lh = std::max(1, lh >> 1);
			}
			if (glGetError() == GL_NO_ERROR)
			{
				astcLevels = levels;
				glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, astcLevels - 1);
				swapRB = false;		// (RGBA order: no swizzle)
				SetTextureBytes(astc.size());
				if (astcSourceKey != 0 && astcSourceTex != nullptr && chainHash != 0)
				{
					// (BindOrCreate's texture, its buffer made: the next upload takes this chain by source)
					ASTCCache::SourceRecord rec;
					rec.chainHash = chainHash;
					rec.chainSize = astc.size();
					rec.w = rw;
					rec.h = rh;
					rec.levels = astcLevels;
					rec.format = astcFormat;
					rec.stateSize = astcSourceTex->SaveBufferState(rec.state, sizeof(rec.state));
					if (rec.stateSize > 0) ASTCCache::SourcePut(astcSourceKey, rec);
				}
			}
		}
	}
	if (astcLevels == 0)
	{
		glTexImage2D(GL_TEXTURE_2D, 0, texformat, rw, rh, 0, sourcetype, GL_UNSIGNED_BYTE, swapped ? swapped : buffer);
		SetTextureBytes((size_t)rw * rh * (glTextureBytes == 1 ? 1 : 4));
	}
	if (swapped) free(swapped);

	if (gles.esVersion > 0 && gles.textureSwizzle)
	{
		// set every time: the texture object may have held another format before
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, swapRB ? GL_BLUE : GL_RED);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, swapRB ? GL_RED : GL_BLUE);
	}

	if (gles.esVersion == 0 && gles.glesMode != GLES_MODE_GLES)
	{
		// The shader is using the alpha channel instead of red, this work on GLES but not on GL
		// So the texture uses GL_RED and this swizzels the red channel into the alpha channel
		if (glTextureBytes == 1)
		{
			GLint swizzleMask[] = { GL_ZERO, GL_ZERO, GL_ZERO, GL_RED };
#ifdef ANDROID //karin: no GL_TEXTURE_SWIZZLE_RGBA on OpenGLES
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, swizzleMask[0]);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_G, swizzleMask[1]);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, swizzleMask[2]);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, swizzleMask[3]);
#else
			glTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_RGBA, swizzleMask);
#endif
		}
#ifdef _GLESxxx //karin: swap R and B as GL_BGRA on OpenGLES
		else
		{
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, GL_BLUE);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, GL_RED);
		}
#endif
	}

	if (deletebuffer && buffer) free(buffer);

	if (astcLevels > 0)
	{
		mipmapped = true;	// (the levels it has; never glGenerateMipmap on a compressed texture)
	}
	else if (mipmap && TexFilter[gl_texture_filter].mipmapping)
	{
		glGenerateMipmap(GL_TEXTURE_2D);
		mipmapped = true;
		SetTextureBytes(texMemory + texMemory / 3);
	}

	if (texunit > 0) glActiveTexture(GL_TEXTURE0);
	else if (texunit == -1) glBindTexture(GL_TEXTURE_2D, textureBinding);
	return glTexID;
}


//===========================================================================
//
// Selaco's compressed lightmaps (BC7, one level): transcoded to ASTC 4x4 on the GLES 3.2 path (through the ASTC cache;
// always by default, else where the GPU lacks BPTC: gl_texture_astc_transcode), as they are where the GPU has BPTC and
// gl_texture_astc_transcode is 0, else (the GLES 2.0 path) decoded to RGBA.
// Sampled with the material samplers: one level that is complete for any filter (GL_TEXTURE_MAX_LEVEL 0);
// the decoded ones get mipmaps, the GLES 2.0 path has no other way to be complete for a mipmap filter.
//
//===========================================================================

unsigned int FHardwareTexture::CreateCompressedTexture(unsigned char* buffer, int w, int h, int texunit, bool mipmap, CompressionFormat format, const char* name)
{
	if (format == IHardwareTexture::COMPRESSION_NONE)
		return CreateTexture(buffer, w, h, texunit, mipmap, name, true);
	if (format != IHardwareTexture::COMPRESSION_BC7_UNORM || buffer == nullptr || w <= 0 || h <= 0)
		return 0;

	const int bcFormat = 0x8E8C;	// GL_COMPRESSED_RGBA_BPTC_UNORM
	const size_t size = (size_t)((w + 3) / 4) * ((h + 3) / 4) * 16;
	const bool native = gles.bptcTextures && gles.texMaxLevel && gl_texture_astc_transcode == 0;
	const bool astc = !native && BCT_Available() && gles.astcTextures && gles.texMaxLevel && gl_texture_astc_transcode != 2;

	if (!native && !astc)
	{
		TArray<uint8_t> bgra(size_t(w) * h * 4, true);
		if (!BCT_DecodeToBGRA(buffer, size, w, h, bcFormat, bgra.Data(), w * 4))
			return 0;
		return CreateTexture(bgra.Data(), w, h, texunit, true, name);
	}

	std::vector<uint8_t> data;
	const uint8_t* upload = buffer;
	int uploadFormat = bcFormat;
	size_t uploadSize = size;
	if (astc)
	{
		// (a lightmap: no mips, looked at closely - 4x4)
		uploadFormat = BCT_ASTCFormat(bcFormat, false);
		if (ASTCCache::TranscodeBC(buffer, size, w, h, 1, bcFormat, uploadFormat, data) != 1)
			return 0;
		upload = data.data();
		uploadSize = data.size();
	}

	if (glTexID == 0)
	{
		glGenTextures(1, &glTexID);
		samplerKey = 0;
	}
	int textureBinding = 0;
	if (texunit == -1) glGetIntegerv(GL_TEXTURE_BINDING_2D, &textureBinding);
	if (texunit > 0) glActiveTexture(GL_TEXTURE0 + texunit);
	if (texunit >= 0) lastbound[texunit] = glTexID;
	glBindTexture(GL_TEXTURE_2D, glTexID);

	glCompressedTexImage2D(GL_TEXTURE_2D, 0, uploadFormat, w, h, 0, (GLsizei)uploadSize, upload);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
	if (astc && gles.esVersion > 0 && gles.textureSwizzle)
	{
		// (RGBA order: no swizzle; the texture object may have had a BGRA image)
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, GL_RED);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, GL_BLUE);
	}
	mipmapped = true;	// (never glGenerateMipmap on a compressed texture)
	glTextureBytes = 4;
	SetTextureBytes(uploadSize);

	if (texunit > 0) glActiveTexture(GL_TEXTURE0);
	else if (texunit == -1) glBindTexture(GL_TEXTURE_2D, textureBinding);
	return glTexID;
}

void FHardwareTexture::AllocateBuffer(int w, int h, int texelsize)
{
	if (texelsize < 1 || texelsize > 4) texelsize = 4;
	glTextureBytes = texelsize;
	bufferpitch = w;

	if (texBuffer)
		delete[] texBuffer;

	texBuffer = new uint8_t[size_t(w) * size_t(h) * size_t(texelsize)];
	return;
}

uint8_t* FHardwareTexture::MapBuffer()
{
	return texBuffer;
}

//===========================================================================
//
//	Destroys the texture
//
//===========================================================================
FHardwareTexture::~FHardwareTexture()
{
	if (glTexID != 0) glDeleteTextures(1, &glTexID);
	SetTextureBytes(0);

	if (texBuffer)
		delete[] texBuffer;
}


//===========================================================================
//
//	Binds this patch
//
//===========================================================================
unsigned int FHardwareTexture::Bind(int texunit, bool needmipmap)
{
	if (glTexID != 0)
	{
		if (lastbound[texunit] == glTexID) return glTexID;
		lastbound[texunit] = glTexID;
		if (texunit != 0) glActiveTexture(GL_TEXTURE0 + texunit);
		glBindTexture(GL_TEXTURE_2D, glTexID);
		// Check if we need mipmaps on a texture that was creted without them.
		if (needmipmap && !mipmapped && TexFilter[gl_texture_filter].mipmapping)
		{
			glGenerateMipmap(GL_TEXTURE_2D);
			mipmapped = true;
			SetTextureBytes(texMemory + texMemory / 3);
		}
		if (texunit != 0) glActiveTexture(GL_TEXTURE0);
		return glTexID;
	}
	return 0;
}

void FHardwareTexture::Unbind(int texunit)
{
	if (lastbound[texunit] != 0)
	{
		if (texunit != 0) glActiveTexture(GL_TEXTURE0+texunit);
		glBindTexture(GL_TEXTURE_2D, 0);
		if (texunit != 0) glActiveTexture(GL_TEXTURE0);
		lastbound[texunit] = 0;
	}
}

void FHardwareTexture::UnbindAll()
{
	for(int texunit = 0; texunit < 16; texunit++)
	{
		Unbind(texunit);
	}
}


//===========================================================================
//
//	Binds this texture's surfaces to the current framrbuffer
//
//===========================================================================

void FHardwareTexture::BindToFrameBuffer(int width, int height)
{
	// Color only. The depth/stencil buffer of a camera view comes from the render target pool
	// (FGLRenderer::BindToFrameBuffer) and goes back after the view: one per size, shared by all
	// camera textures, instead of one kept per texture (which was never freed).
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, glTexID, 0);
}


//===========================================================================
//
//	Binds a texture to the renderer
//
//===========================================================================

//===========================================================================
//
// A GPU only image (DDS: BC1 / BC3 / BC7 - Selaco's textures): on the GLES 3.2 path transcoded to ASTC (the app's
// astc-encoder; made once, then taken from the ASTC cache) - always by default (gl_texture_astc_transcode 1), else
// where the GPU lacks the format; uploaded as it is where the GPU has it and gl_texture_astc_transcode is 0. Returns
// false for the rest (the GLES 2.0 path without the format): they go through the CPU, decoded to RGBA.
//
//===========================================================================

bool FHardwareTexture::CreateCompressed(FImageSource *src, int texunit, bool reduceQuality, bool world)
{
	const int bcFormat = src->getGLFormat();
	const int kind = BCT_Kind(bcFormat);
	const int w = src->GetWidth(), h = src->GetHeight();
	if (kind == 0 || w <= 0 || h <= 0 || gl_texture_astc_transcode == 2)
		return false;

	bool native = gl_texture_astc_transcode == 0 &&
		(kind == 7 ? gles.bptcTextures : (gles.s3tcTextures && (!BCT_IsSRGB(bcFormat) || gles.s3tcSRGBTextures)));
	const bool astc = !native && BCT_Available() && gles.astcTextures;
	if (!native && !astc)
		return false;

	auto levelBytes = [bcFormat](int lw, int lh) { return BCT_LevelSize(bcFormat, lw, lh); };

	// The levels from base up (as many as are there) into the texture
	auto upload = [&](const uint8_t *base, size_t baseSize, int bw, int bh, int baseMips, int uploadFormat)
	{
		if (glTexID == 0)
		{
			glGenTextures(1, &glTexID);
			samplerKey = 0;
		}
		if (texunit > 0) glActiveTexture(GL_TEXTURE0 + texunit);
		if (texunit >= 0) lastbound[texunit] = glTexID;
		glBindTexture(GL_TEXTURE_2D, glTexID);

		size_t pos = 0;
		int levels = 0, lw = bw, lh = bh;
		for (int level = 0; level < baseMips; level++)
		{
			const size_t size = BCT_LevelSize(uploadFormat, lw, lh);
			if (size == 0 || baseSize - pos < size)
				break;
			glCompressedTexImage2D(GL_TEXTURE_2D, level, uploadFormat, lw, lh, 0, (GLsizei)size, base + pos);
			pos += size;
			levels++;
			lw = std::max(1, lw >> 1);
			lh = std::max(1, lh >> 1);
		}
		// (the levels there are: complete for any filter; never glGenerateMipmap on a compressed texture)
		if (gles.texMaxLevel)
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, std::max(levels - 1, 0));
		if (BCT_IsASTC(uploadFormat) && gles.esVersion > 0 && gles.textureSwizzle)
		{
			// (RGBA order: no swizzle; the texture object may have had a BGRA image)
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, GL_RED);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, GL_BLUE);
		}
		mipmapped = true;
		glTextureBytes = 4;
		SetTextureBytes(pos);

		if (texunit > 0) glActiveTexture(GL_TEXTURE0);
		return levels > 0;
	};

	// By source (ASTCCache::SourceKey): the transcode an earlier upload made, the lump neither read nor hashed
	uint64_t sourceKey = 0;
	if (!native && gles.texMaxLevel)
	{
		const int32_t params[] = { 0x53444c47 /* GLDS */, bcFormat, w, h, reduceQuality, world, hw_TextureQuality(),
			(int32_t)gl_texture_maxsize, gles.max_texturesize };
		sourceKey = ASTCCache::SourceKey(src->LumpNum(), params, sizeof(params));
		ASTCCache::SourceRecord rec;
		std::vector<uint8_t> chain;
		if (sourceKey != 0 && ASTCCache::SourceGet(sourceKey, rec, chain) && BCT_IsASTC(rec.format) &&
			chain.size() == BCT_ChainSize(rec.format, rec.w, rec.h, rec.levels))
			return upload(chain.data(), chain.size(), rec.w, rec.h, rec.levels, rec.format);
	}

	FileReader reader = fileSystem.OpenFileReader(src->LumpNum(), FileSys::EReaderType::READER_SHARED, 0);
	if (!reader.isOpen())
		return false;
	unsigned char *data = nullptr;
	size_t totalSize = 0, level0Size = 0;
	int mips = 0;
	src->ReadCompressedPixels(&reader, &data, totalSize, level0Size, mips);
	if (data == nullptr || totalSize == 0)
	{
		free(data);
		return false;
	}

	// The levels left out (gl_texture_quality for the sprites and decals, gl_texture_maxsize for the world
	// textures): the texture starts at a smaller level of the chain, as the mip levels are already there. Only the
	// rest is transcoded and uploaded.
	const int skip = hw_TextureSkipLevels(w, h, std::max(mips, 1), reduceQuality, world);
	size_t offset = 0;
	int bw = w, bh = h, skipped = 0;
	while (skipped < skip && offset + levelBytes(bw, bh) < totalSize)
	{
		offset += levelBytes(bw, bh);
		bw = std::max(1, bw >> 1);
		bh = std::max(1, bh >> 1);
		skipped++;
	}
	uint8_t *base = data + offset;
	const size_t baseSize = totalSize - offset;
	const int baseMips = std::max(mips, 1) - skipped;
	if (bw > gles.max_texturesize || bh > gles.max_texturesize)
	{
		free(data);
		return false;
	}

	if (!gles.texMaxLevel)
	{
		// GLES 2.0 path: no GL_TEXTURE_MAX_LEVEL - the levels must go down to 1x1 (or be decoded and mipmapped)
		int fullLevels = 1, lw = bw, lh = bh;
		while (lw > 1 || lh > 1) { lw = std::max(1, lw >> 1); lh = std::max(1, lh >> 1); fullLevels++; }
		size_t chain = 0;
		lw = bw, lh = bh;
		for (int level = 0; level < fullLevels; level++)
		{
			chain += levelBytes(lw, lh);
			lw = std::max(1, lw >> 1); lh = std::max(1, lh >> 1);
		}
		const bool pow2 = (bw & (bw - 1)) == 0 && (bh & (bh - 1)) == 0;
		if (baseMips < fullLevels || baseSize < chain || (!pow2 && !gles.npotAvailable))
		{
			free(data);
			return false;
		}
	}

	int uploadFormat = bcFormat;
	std::vector<uint8_t> astcChain;
	const uint8_t *uploadData = base;
	size_t uploadSize = baseSize;
	int uploadMips = baseMips;
	if (!native)
	{
		// the world's footprint for a mipmapped world texture, 4x4 for the rest (sprites, the interface)
		uploadFormat = BCT_ASTCFormat(bcFormat, world && baseMips > 1);
		uint64_t hash = 0;
		uploadMips = ASTCCache::TranscodeBC(base, baseSize, bw, bh, baseMips, bcFormat, uploadFormat, astcChain, &hash);
		if (uploadMips <= 0)
		{
			free(data);
			return false;
		}
		uploadData = astcChain.data();
		uploadSize = astcChain.size();
		if (sourceKey != 0 && hash != 0)
		{
			ASTCCache::SourceRecord rec;
			rec.chainHash = hash;
			rec.chainSize = uploadSize;
			rec.w = bw;
			rec.h = bh;
			rec.levels = uploadMips;
			rec.format = uploadFormat;
			ASTCCache::SourcePut(sourceKey, rec);
		}
	}

	const bool uploaded = upload(uploadData, uploadSize, bw, bh, uploadMips, uploadFormat);
	free(data);
	return uploaded;
}

//===========================================================================
//
// Forced ASTC by source (ASTCCache::SourceKey): BindOrCreate's texture made from its buffer has the same chain for
// the same buffer key (FTexture::BufferSourceKey) and upload: the gl_texture_maxsize halving, the GPU's size, the
// levels (CreateTexture). The chain an earlier upload recorded is uploaded as CreateTexture's forced path does,
// the texture given the state its buffer left.
//
//===========================================================================

bool FHardwareTexture::ForcedASTC()
{
	return BCT_Available() && gles.astcTextures && gles.texMaxLevel && gles.esVersion > 0 && ASTCCache::ForceAll();
}

uint64_t FHardwareTexture::ASTCSourceKey(FTexture *tex, int translation, int flags, bool mipmap)
{
	if (tex == nullptr || tex->isHardwareCanvas() || (flags & CTF_Indexed) || tex->GetNoCompress() || !ForcedASTC())
		return 0;
	const int32_t params[] = { 0x53454c47 /* GLES */, (int32_t)gl_texture_maxsize, gles.max_texturesize, mipmap,
		mipmap && TexFilter[gl_texture_filter].mipmapping };
	return tex->BufferSourceKey(translation, flags | CTF_ProcessData, params, sizeof(params));
}

bool FHardwareTexture::HasASTCSource(FTexture *tex, int translation, int flags, bool noMips)
{
	// (PrecacheMaterial's BindOrCreate: a new texture, mipmapped)
	return ASTCCache::SourceHas(ASTCSourceKey(tex, translation, flags, true));
}

bool FHardwareTexture::CreateFromASTCSource(FTexture *tex, uint64_t key, int texunit)
{
	ASTCCache::SourceRecord rec;
	std::vector<uint8_t> chain;
	if (!ASTCCache::SourceGet(key, rec, chain) || !BCT_IsASTC(rec.format) || rec.w > gles.max_texturesize ||
		rec.h > gles.max_texturesize || chain.size() != BCT_ChainSize(rec.format, rec.w, rec.h, rec.levels) ||
		!tex->RestoreBufferState(rec.state, rec.stateSize))
		return false;

	if (glTexID == 0)
	{
		glGenTextures(1, &glTexID);
		samplerKey = 0;
	}
	if (texunit > 0) glActiveTexture(GL_TEXTURE0 + texunit);
	if (texunit >= 0) lastbound[texunit] = glTexID;
	glBindTexture(GL_TEXTURE_2D, glTexID);

	size_t pos = 0;
	int lw = rec.w, lh = rec.h;
	for (int level = 0; level < rec.levels; level++)
	{
		const size_t size = BCT_LevelSize(rec.format, lw, lh);
		glCompressedTexImage2D(GL_TEXTURE_2D, level, rec.format, lw, lh, 0, (GLsizei)size, chain.data() + pos);
		pos += size;
		lw = std::max(1, lw >> 1);
		lh = std::max(1, lh >> 1);
	}
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, rec.levels - 1);
	if (gles.esVersion > 0 && gles.textureSwizzle)
	{
		// (RGBA order: no swizzle)
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, GL_RED);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, GL_BLUE);
	}
	SetTextureBytes(pos);
	mipmapped = true;	// (the levels it has; never glGenerateMipmap on a compressed texture)
	noCompress = tex->GetNoCompress();

	if (texunit > 0) glActiveTexture(GL_TEXTURE0);
	return true;
}

bool FHardwareTexture::BindOrCreate(FTexture *tex, int texunit, int clampmode, int translation, int flags)
{
	bool needmipmap = (clampmode <= CLAMP_XY) && !forcenofilter;

	// Bind it to the system.
	if (!Bind(texunit, needmipmap))
	{
		if (flags & CTF_Indexed)
		{
			glTextureBytes = 1;
			forcenofilter = true;
			needmipmap = false;
		}
		int w = 0, h = 0;

		// Create this texture

		FTextureBuffer texbuffer;
		FImageSource *src = tex->GetImage();

		if (src && src->IsGPUOnly() && !(flags & CTF_Indexed) && !tex->isHardwareCanvas() && CreateCompressed(src, texunit, (flags & CTF_ReduceQuality) != 0, needmipmap))
		{
			if (forcenofilter && clampmode <= CLAMP_XY) clampmode += CLAMP_NOFILTER - CLAMP_NONE;
			GLRenderer->mSamplerManager->BindCached(texunit, clampmode, samplerKey);
			return true;
		}

		if (!tex->isHardwareCanvas())
		{
			// Forced ASTC by source: the chain of an earlier upload, the image not decoded
			const uint64_t sourceKey = glTextureBytes == 4 ? ASTCSourceKey(tex, translation, flags, needmipmap) : 0;
			if (sourceKey != 0 && CreateFromASTCSource(tex, sourceKey, texunit))
			{
				if (forcenofilter && clampmode <= CLAMP_XY) clampmode += CLAMP_NOFILTER - CLAMP_NONE;
				GLRenderer->mSamplerManager->BindCached(texunit, clampmode, samplerKey);
				return true;
			}
			astcSourceKey = sourceKey;	// (CreateTexture records the chain)
			astcSourceTex = tex;
			texbuffer = tex->CreateTexBuffer(translation, flags | CTF_ProcessData);
			w = texbuffer.mWidth;
			h = texbuffer.mHeight;
		}
		else
		{
			w = tex->GetWidth();
			h = tex->GetHeight();
		}
		// A world texture larger than gl_texture_maxsize (32-bit builds: 1024) at half the size until it fits
		unsigned char *pixels = texbuffer.mBuffer;
		std::vector<uint8_t> scaled, scaled2;
		const int maxSize = gl_texture_maxsize;
		if (pixels != nullptr && needmipmap && glTextureBytes == 4 && maxSize > 0)
		{
			while (w > maxSize || h > maxSize)
			{
				HalveBGRA(pixels, w, h, scaled2);
				scaled.swap(scaled2);
				pixels = scaled.data();
				w = std::max(1, w >> 1);
				h = std::max(1, h >> 1);
			}
		}
		noCompress = tex->GetNoCompress();
		const unsigned int created = CreateTexture(pixels, w, h, texunit, needmipmap, "FHardwareTexture.BindOrCreate");
		astcSourceKey = 0;
		astcSourceTex = nullptr;
		if (!created)
		{
			// could not create texture
			return false;
		}
	}
	if (forcenofilter && clampmode <= CLAMP_XY) clampmode += CLAMP_NOFILTER - CLAMP_NONE;
	GLRenderer->mSamplerManager->BindCached(texunit, clampmode, samplerKey);
	return true;
}

}
