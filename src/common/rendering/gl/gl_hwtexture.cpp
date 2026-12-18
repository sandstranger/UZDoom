/*
** gl_hwtexture.cpp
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

#include "gl_system.h"

#include "c_cvars.h"
#include "hw_material.h"

#include "gl_interface.h"
#include "hw_cvars.h"
#include "memstats.h"
#include "gl_debug.h"
#include "gl_renderer.h"
#include "gl_renderstate.h"
#include "gl_samplers.h"
#include "gl_hwtexture.h"
#include "bctranscode.h"
#include "astccache.h"

#include "image.h"
#include "filesystem.h"

EXTERN_CVAR(Int, gl_texture_astc_transcode)

namespace OpenGLRenderer
{

static int UploadForcedASTC(const unsigned char* bgra, int w, int h, bool mipmaps, size_t *bytes = nullptr, uint64_t *chainHash = nullptr, int *astcFormat = nullptr);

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
size_t FHardwareTexture::sLiveTextures = 0;
size_t FHardwareTexture::sTextureBytes = 0;
size_t FHardwareTexture::sTextureUploads = 0;

// The GPU memory of this texture's levels: sTextureBytes (the GL renderer's statistics) and StatTextureBytes (memstats)
void FHardwareTexture::TrackBytes(size_t bytes)
{
	sTextureBytes = sTextureBytes - mTrackedBytes + bytes;
	StatTextureBytes.fetch_add((int64_t)bytes - (int64_t)mTrackedBytes, std::memory_order_relaxed);
	mTrackedBytes = bytes;
}

//===========================================================================
//
// A world texture larger than gl_texture_maxsize (32-bit builds: 1024) at half the size until it fits: 2x2 pixels
// averaged (1x2 / 2x1 at an odd edge), as the ASTC chains' mip levels. buffer then points into scaled.
//
//===========================================================================

static void FitTextureSize(const unsigned char *&buffer, int &w, int &h, std::vector<uint8_t> &scaled)
{
	const int maxSize = gl_texture_maxsize;
	if (buffer == nullptr || maxSize <= 0)
		return;
	std::vector<uint8_t> next;
	while (w > maxSize || h > maxSize)
	{
		const int nw = std::max(1, w >> 1), nh = std::max(1, h >> 1);
		next.resize((size_t)nw * nh * 4);
		for (int y = 0; y < nh; y++)
		{
			const int y0 = std::min(y * 2, h - 1), y1 = std::min(y * 2 + 1, h - 1);
			for (int x = 0; x < nw; x++)
			{
				const int x0 = std::min(x * 2, w - 1), x1 = std::min(x * 2 + 1, w - 1);
				const uint8_t *a = buffer + ((size_t)y0 * w + x0) * 4, *b = buffer + ((size_t)y0 * w + x1) * 4;
				const uint8_t *c = buffer + ((size_t)y1 * w + x0) * 4, *d = buffer + ((size_t)y1 * w + x1) * 4;
				uint8_t *o = next.data() + ((size_t)y * nw + x) * 4;
				for (int i = 0; i < 4; i++)
					o[i] = (uint8_t)((a[i] + b[i] + c[i] + d[i] + 2) >> 2);
			}
		}
		scaled.swap(next);
		buffer = scaled.data();
		w = nw;
		h = nh;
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
	int texformat = GL_RGBA8;// TexFormat[gl_texture_format];
	bool deletebuffer=false;
	bool noData = false;

	// a world texture (mipmapped, 4 bytes, not a canvas or a lightmap) within gl_texture_maxsize
	std::vector<uint8_t> scaled;
	if (mipmap && glBufferID == 0 && !noGLSwizzle && (glTextureBytes == 0 || glTextureBytes == 4))
	{
		const unsigned char *pixels = buffer;
		FitTextureSize(pixels, w, h, scaled);
		buffer = const_cast<unsigned char *>(pixels);
	}

	/*
	if (forcenocompression)
	{
		texformat = GL_RGBA8;
	}
	*/
	bool firstCall = glTexID == 0;
	if (firstCall)
	{
		glGenTextures(1, &glTexID);
		if (glTexID != 0) sLiveTextures++;
	}

	int textureBinding = UINT_MAX;
	if (texunit == -1)	glGetIntegerv(GL_TEXTURE_BINDING_2D, &textureBinding);
	if (texunit > 0) glActiveTexture(GL_TEXTURE0+texunit);
	if (texunit >= 0) lastbound[texunit] = glTexID;
	glBindTexture(GL_TEXTURE_2D, glTexID);

	FGLDebug::LabelObject(GL_TEXTURE, glTexID, name);

	rw = GetTexDimension(w);
	rh = GetTexDimension(h);
	if (glBufferID > 0)
	{
		glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
		buffer = nullptr;
	}
	else if (!buffer)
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
	if (glTextureBytes > 0)
	{
		if (glTextureBytes < 4) glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
		static const int ITypes[] = { GL_R8, GL_RG8, GL_RGB8, GL_RGBA8 };
		static const int STypes[] = { GL_RED, GL_RG, GL_BGR, GL_BGRA };
		static const int NTypes[] = { GL_RED, GL_RG, GL_RGB, GL_RGBA };

		texformat = ITypes[glTextureBytes - 1];
		sourcetype = noGLSwizzle ? NTypes[glTextureBytes - 1] : STypes[glTextureBytes - 1];
	}
	else
	{
		sourcetype = GL_BGRA;
	}

	bool swapRB = false;
	if (gl.esversion > 0)
	{
		// OpenGL ES 3.0: no GL_BGR, GL_BGRA only with EXT_texture_format_BGRA8888 (then also as
		// internal format); without it the BGRA data is uploaded as RGBA8 and red/blue are
		// swapped by texture swizzle (core in GLES 3.0), so no CPU copy is needed.
		if (glTextureBytes == 1)
		{
			glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
			sourcetype = GL_RED;
			texformat = GL_R8;
		}
		else if (noData || noGLSwizzle)
		{
			// Without data the texture is a copy or render target (wipe screens, camera
			// textures): RGBA8 like the frame buffers it is copied from. A copy into a BGRA_EXT
			// texture is not a valid GLES 3.0 copy (GL_INVALID_OPERATION, the wipes came out empty).
			// (noGLSwizzle: the data is already in RGBA order, e.g. Selaco's lightmaps)
			texformat = GL_RGBA8;
			sourcetype = GL_RGBA;
		}
		else if (gl.bgra)
		{
			texformat = sourcetype = GL_BGRA;
		}
		else
		{
			texformat = GL_RGBA8;
			sourcetype = GL_RGBA;
			swapRB = true;
		}
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, swapRB ? GL_BLUE : GL_RED);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, swapRB ? GL_RED : GL_BLUE);
	}

	// Forced ASTC: the textures with data (not the copies and render targets, the 1 byte ones, Selaco's lightmaps)
	int astcLevels = 0;
	size_t astcBytes = 0;
	uint64_t astcHash = 0;
	int astcFormat = 0;
	if (firstCall && glBufferID == 0 && !noData && !noGLSwizzle && !noCompress && (glTextureBytes == 0 || glTextureBytes == 4))
		astcLevels = UploadForcedASTC(buffer, rw, rh, mipmap && TexFilter[gl_texture_filter].mipmapping && !forcenofilter, &astcBytes, &astcHash, &astcFormat);
	if (astcLevels > 0 && astcHash != 0 && astcSourceKey != 0 && astcSourceTex != nullptr)
	{
		// (BindOrCreate's texture, its buffer made: the next upload takes this chain by source)
		ASTCCache::SourceRecord rec;
		rec.chainHash = astcHash;
		rec.chainSize = astcBytes;
		rec.w = rw;
		rec.h = rh;
		rec.levels = astcLevels;
		rec.format = astcFormat;
		rec.stateSize = astcSourceTex->SaveBufferState(rec.state, sizeof(rec.state));
		if (rec.stateSize > 0) ASTCCache::SourcePut(astcSourceKey, rec);
	}

	if (astcLevels > 0)
		;
	else if (!firstCall && glBufferID > 0)
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, rw, rh, sourcetype, GL_UNSIGNED_BYTE, buffer);
	else
		glTexImage2D(GL_TEXTURE_2D, 0, texformat, rw, rh, 0, sourcetype, GL_UNSIGNED_BYTE, buffer);

	{
		sTextureUploads++;
		size_t bytes = size_t(rw) * size_t(rh) * size_t(glTextureBytes >= 1 && glTextureBytes <= 4 ? glTextureBytes : 4);
		if (mipmap && TexFilter[gl_texture_filter].mipmapping) bytes += bytes / 3;
		TrackBytes(astcLevels > 0 ? astcBytes : bytes);
	}

	if (deletebuffer && buffer) free(buffer);
	else if (glBufferID)
	{
		glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
		glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
	}

	if (astcLevels > 0)
	{
		mipmapped = true;	// (the levels it has; never glGenerateMipmap on a compressed texture)
	}
	else if (mipmap && TexFilter[gl_texture_filter].mipmapping && !forcenofilter)
	{
		glGenerateMipmap(GL_TEXTURE_2D);
		mipmapped = true;
	}
	else if (!mipmap)
	{
		// We don't want mipmaps, so disable mipmaps
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
	}

	if (texunit > 0) glActiveTexture(GL_TEXTURE0);
	else if (texunit == -1) glBindTexture(GL_TEXTURE_2D, textureBinding);

	SetHardwareState(HardwareState::READY, texunit);

	return glTexID;
}

unsigned int FHardwareTexture::CreateCompressedTexture(unsigned char* buffer, int w, int h, int texunit, bool mipmap, CompressionFormat format, const char* name)
{
	// [NL]: I know this is undercooked, but I've just put in what I need to get compressed lightmaps working.
	int dataSize = 0;
	int totalSize = 0;
	int glFormat = 0;
	int mipmaps = 1; // TODO: Implement mipmaps

	switch (format)
	{
		case IHardwareTexture::COMPRESSION_NONE:
			dataSize = w * h * 4;
			totalSize = dataSize; // TODO: Should include the size of the mipmaps
			glFormat = GL_RGBA8; // TODO: Should be smarter, I guess?
			break;

		case IHardwareTexture::COMPRESSION_BC7_UNORM:
			dataSize = (w / 4) * (h / 4) * sizeof(uint64_t) * 2;
			totalSize = dataSize; // TODO: Should include the size of the mipmaps
			glFormat = GL_COMPRESSED_RGBA_BPTC_UNORM;
			break;
		
		default:
			I_FatalError("Unsupported compression format in OpenGL: %d", format);
			return 0;
	}
	
	unsigned int result = CreateCompressedTexture(buffer, dataSize, totalSize, w, h, glFormat, texunit, mipmaps, name, !mipmap);
	SetHardwareState(HardwareState::READY, texunit);

	return result;
}

bool FHardwareTexture::SwapToLoadedImage() {
	if (glInfo.glTexID > 0) {
		assert(glTexID == 0 && glBufferID == 0);

		glTexID = glInfo.glTexID;
		sLiveTextures++;	// (the destructor counts it down again)
		TrackBytes(glInfo.bytes);
		glTextureBytes = glInfo.glTextureBytes;
		mipmapped = glInfo.mipmapped;
		forcenofilter = glInfo.forcenofilter;

		glInfo = GLLoadInfo();	// Reset
		
		return true;
	}

	return false;
}

// Remove background loaded image, probably because it finished loading too late
void FHardwareTexture::DestroyLoadedImage() {
	if (glInfo.glTexID > 0 && glInfo.glTexID != glTexID) {
		glDeleteTextures(1, &glInfo.glTexID);
	}
	glInfo = GLLoadInfo();
}

void FHardwareTexture::CreateInvalid(int texUnit) {
	unsigned char buff[4] = {255, 0, 255, 255};
	if (glInfo.glTexID >= 0) DestroyLoadedImage();
	CreateTexture(buff, 1, 1, texUnit, false, "FailedTexture");
}


//===========================================================================
//
// The BC compressed images (DDS: BC1, BC3, BC7) are transcoded to ASTC (bctranscode.cpp: decoded, compressed again
// with the app's astc-encoder) - always by default on Android (gl_texture_astc_transcode 1), else only where the GPU
// lacks their format. ASTC's levels have sizes of their own (its footprint): the transcode is a new chain the upload
// takes instead (PrepareCompressedUpload). A transcode is made once: it is kept in RAM and on disk (astccache.cpp)
// and taken from there next time.
//
//===========================================================================

//===========================================================================
//
// Forced ASTC (OpenGL ES: setForceASTCTextures, the launcher's choice): a texture with data uploaded as ASTC - the
// launcher's footprint for a mipmapped texture, 4x4 for one without mips (what is looked at 1:1) - its mip levels
// built on the CPU (glGenerateMipmap takes no compressed textures); made once, then from the ASTC cache. The texture
// is bound. Returns the levels uploaded, 0 when not forced (or the upload failed: the caller uploads RGBA then).
//
//===========================================================================

static bool ForcedASTC()
{
	return BCT_Available() && gl.texastc && gl.esversion > 0 && ASTCCache::ForceAll();
}

static int UploadForcedASTC(const unsigned char* bgra, int w, int h, bool mipmaps, size_t *bytes, uint64_t *chainHash, int *astcFormat)
{
	if (bgra == nullptr || w <= 0 || h <= 0 || !ForcedASTC())
		return 0;
	const int levels = mipmaps ? BCT_FullMipLevels(w, h) : 1;
	const int format = BCT_ForcedASTCFormat(mipmaps);
	std::vector<uint8_t> astc;
	if (format == 0 || !ASTCCache::EncodeBGRA(bgra, w, h, levels, format, astc, chainHash))
		return 0;

	glGetError();	// (what came before is not this upload's)
	size_t pos = 0;
	int lw = w, lh = h;
	for (int level = 0; level < levels; level++)
	{
		const size_t size = BCT_LevelSize(format, lw, lh);
		glCompressedTexImage2D(GL_TEXTURE_2D, level, format, lw, lh, 0, (GLsizei)size, astc.data() + pos);
		pos += size;
		lw = std::max(1, lw >> 1);
		lh = std::max(1, lh >> 1);
	}
	if (glGetError() != GL_NO_ERROR)
	{
		if (chainHash) *chainHash = 0;
		return 0;	// (the caller's glTexImage2D and glGenerateMipmap define every level again)
	}
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, levels - 1);
	if (bytes) *bytes = pos;
	if (astcFormat) *astcFormat = format;
	if (gl.esversion > 0)
	{
		// the ASTC data is in RGBA order: no red / blue swizzle
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, GL_RED);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, GL_BLUE);
	}
	return levels;
}

// Whether a BC image in this format is transcoded to ASTC: always with gl_texture_astc_transcode 1 (Android's default),
// else where the GPU does not take the format
static bool TranscodesToASTC(int format)
{
	const int kind = BCT_Kind(format);
	if (kind == 0 || !BCT_Available() || !gl.texastc)
		return false;
	const bool supported = kind == 7 ? gl.texbptc : (gl.texs3tc && (!BCT_IsSRGB(format) || gl.texs3tcsrgb));
	return !(supported && gl_texture_astc_transcode == 0);	// (the GPU takes the BC format and may keep it)
}

int PrepareCompressedUpload(unsigned char *&buffer, size_t &totalSize, int w, int h, int &numMips, int format, bool world,
	std::vector<uint8_t> &storage, uint64_t *chainHash)
{
	if (chainHash) *chainHash = 0;
	if (buffer == nullptr || totalSize == 0 || !TranscodesToASTC(format))
		return format;
	const int astcFormat = BCT_ASTCFormat(format, world);
	const int levels = ASTCCache::TranscodeBC(buffer, totalSize, w, h, std::max(numMips, 1), format, astcFormat, storage, chainHash);
	if (levels <= 0)
		return format;	// (nothing transcoded: the BC chain as it is, which a GPU without the format shows black)
	buffer = storage.data();
	totalSize = storage.size();
	numMips = levels;
	return astcFormat;
}

//===========================================================================
//
// By source (ASTCCache::SourceKey): a DDS's transcode is the same for the same lump and level skipping
// (CreateCompressedTexture: gl_texture_quality, gl_texture_maxsize) and GPU size; a texture made from its buffer
// (BindOrCreate) has the same forced ASTC chain for the same buffer key (FTexture::BufferSourceKey) and upload
// (CreateTexture: the gl_texture_maxsize halving, the GPU's size, the levels). An earlier upload's record gives the
// chain: the lump is not read, the image not decoded. (The encoder's revision and settings are in every key.)
//
//===========================================================================

static uint64_t CompressedSourceKey(FImageSource *src, int format, bool noMips, bool reduceQuality, bool world)
{
	if (!TranscodesToASTC(format))
		return 0;
	const int32_t params[] = { 0x53444c47 /* GLDS */, format, src->GetWidth(), src->GetHeight(), noMips, reduceQuality, world,
		hw_TextureQuality(), (int32_t)gl_texture_maxsize, gl.max_texturesize };
	return ASTCCache::SourceKey(src->LumpNum(), params, sizeof(params));
}

uint64_t FHardwareTexture::ASTCSourceKey(FTexture *tex, int translation, int flags, bool mipmap, bool nofilter)
{
	if (tex == nullptr || tex->isHardwareCanvas() || (flags & CTF_Indexed) || tex->GetNoCompress() || !ForcedASTC())
		return 0;
	const int32_t params[] = { 0x4c47 /* GL */, (int32_t)gl_texture_maxsize, gl.max_texturesize, mipmap,
		mipmap && TexFilter[gl_texture_filter].mipmapping && !nofilter };
	return tex->BufferSourceKey(translation, flags | CTF_ProcessData, params, sizeof(params));
}

bool FHardwareTexture::HasASTCSource(FTexture *tex, int translation, int flags, bool noMips)
{
	// (PrecacheMaterial's BindOrCreate: a new texture, noMips its filter)
	return ASTCCache::SourceHas(ASTCSourceKey(tex, translation, flags, !noMips, noMips));
}

bool FHardwareTexture::CreateFromASTCSource(FTexture *tex, uint64_t key, int texunit)
{
	ASTCCache::SourceRecord rec;
	std::vector<uint8_t> chain;
	if (!ASTCCache::SourceGet(key, rec, chain) || !BCT_IsASTC(rec.format) || rec.w > gl.max_texturesize ||
		rec.h > gl.max_texturesize || chain.size() != BCT_ChainSize(rec.format, rec.w, rec.h, rec.levels) ||
		!tex->RestoreBufferState(rec.state, rec.stateSize))
		return false;

	glGenTextures(1, &glTexID);
	if (glTexID != 0) sLiveTextures++;
	if (texunit > 0) glActiveTexture(GL_TEXTURE0 + texunit);
	if (texunit >= 0) lastbound[texunit] = glTexID;
	glBindTexture(GL_TEXTURE_2D, glTexID);
	FGLDebug::LabelObject(GL_TEXTURE, glTexID, "FHardwareTexture.BindOrCreate");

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
	if (gl.esversion > 0)
	{
		// the ASTC data is in RGBA order: no red / blue swizzle
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, GL_RED);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, GL_BLUE);
	}
	sTextureUploads++;
	TrackBytes(pos);
	mipmapped = true;	// (the levels it has; never glGenerateMipmap on a compressed texture)
	noCompress = tex->GetNoCompress();

	if (texunit > 0) glActiveTexture(GL_TEXTURE0);
	SetHardwareState(HardwareState::READY, texunit);
	return true;
}

int SkipCompressedLevels(unsigned char *&buffer, size_t &totalSize, int &w, int &h, int &numMips, int format, int skip)
{
	int skipped = 0;
	while (skipped < skip && numMips > 1 && BCT_LevelSize(format, w, h) < totalSize)
	{
		const size_t size = BCT_LevelSize(format, w, h);
		if (size == 0)
			break;	// (a format of unknown level sizes: nothing left out)
		buffer += size;
		totalSize -= size;
		w = std::max(1, w >> 1);
		h = std::max(1, h >> 1);
		numMips--;
		skipped++;
	}
	return skipped;
}

// Add a BC7 compressed texture and mipmaps
unsigned int FHardwareTexture::BackgroundCreateCompressedTexture(GLsync* fence, unsigned char* buffer, uint32_t dataSize, uint32_t totalSize, int w, int h, int format, int texunit, int numMips, const char* name, bool forceNoMips, bool allowQualityReduction, bool world) {
	int rh, rw;
	// The levels left out (gl_texture_quality, gl_texture_maxsize) before the transcode: only the rest is made and
	// uploaded, from level 0
	{
		size_t chainSize = totalSize;
		if (SkipCompressedLevels(buffer, chainSize, w, h, numMips, format,
			hw_TextureSkipLevels(w, h, numMips, allowQualityReduction, world && numMips > 1 && !forceNoMips)) > 0)
		{
			totalSize = (uint32_t)chainSize;
			dataSize = (uint32_t)BCT_LevelSize(format, w, h);
		}
	}
	// (a BC image to ASTC: its chain in astcChain from here on; the world's footprint for a mipmapped texture)
	std::vector<uint8_t> astcChain;
	{
		size_t chainSize = totalSize;
		const int uploadFormat = PrepareCompressedUpload(buffer, chainSize, w, h, numMips, format, numMips > 1 && !forceNoMips, astcChain);
		if (uploadFormat != format)
		{
			format = uploadFormat;
			totalSize = (uint32_t)chainSize;
			dataSize = (uint32_t)BCT_LevelSize(format, w, h);
		}
	}

	glGetError();

	bool firstCall = glInfo.glTexID == 0;
	if (firstCall)
	{
		glGenTextures(1, &glInfo.glTexID);
	}
	auto err = glGetError();
	assert(err == GL_NO_ERROR);
	assert(firstCall);
	assert(texunit >= 0);

	if (texunit > 0) glActiveTexture(GL_TEXTURE0 + texunit);
	glBindTexture(GL_TEXTURE_2D, glInfo.glTexID);
	glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);

	FGLDebug::LabelObject(GL_TEXTURE, glInfo.glTexID, name);

	rw = GetTexDimension(w);
	rh = GetTexDimension(h);

	if (rw < w || rh < h) {
		if (texunit > 0) glActiveTexture(GL_TEXTURE0);
		return 0;	// We can't resize the texture, 
	}

	bool mipmap = numMips > 1 && !forceNoMips;

	uint32_t mipWidth = w, mipHeight = h;
	size_t mipSize = dataSize, dataPos = 0;
	const int startMip = 0;	// (the levels left out are gone from the buffer already)
	int mipCnt = 0, maxMips = mipmap ? numMips - startMip : 1;

	size_t uploaded = 0;
	for (uint32_t x = 0; x < numMips && mipCnt < maxMips; x++) {
		if (mipSize == 0 || totalSize - dataPos < mipSize)
			break;

		if (x >= startMip) {
			mipCnt++;
			uploaded += mipSize;
			if (x == startMip) {
				// Base texture
				glCompressedTexImage2D(GL_TEXTURE_2D, 0, format, mipWidth, mipHeight, 0, mipSize, buffer + dataPos);
			}
			else {
				glInfo.mipmapped = true;
				glInfo.forcenofilter = false;

				// Mip
				CreateCompressedMipmap(glInfo.glTexID, buffer + dataPos, x - startMip, mipWidth, mipHeight, format, mipSize, texunit);
			}
		}

		dataPos += mipSize;

		mipWidth = std::max(1u, (mipWidth >> 1));
		mipHeight = std::max(1u, (mipHeight >> 1));
		mipSize = BCT_LevelSize(format, (int)mipWidth, (int)mipHeight);
	}

	if (forceNoMips) {
		glInfo.forcenofilter = true;
	}

	// Set the uploaded mipmap count so the sampler gets the correct data
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, mipCnt - 1);

	if (texunit > 0) glActiveTexture(GL_TEXTURE0);

	glInfo.mipmapped = true;	// Mark the texture as mipmapped regardless, so the generator is never asked to create mipmaps, which it cannot do on a compressed texture
	glInfo.bytes = uploaded;


	// No fence: uploaded on the drawing context, which orders the upload before every later draw, nothing to wait for
	// nor to flush (a flush ends the tile pass, a finish waits for the whole GPU). A fence only for an auxiliary
	// context's upload (the loader threads on GLX/WGL), which the drawing context must not use before it is done;
	// its flush is that context's own and sends the fence on. Never on Android: no auxiliary contexts there.
#ifndef __ANDROID__
	if (fence != nullptr) {
		*fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
		glFlush();
	}
#else
	(void)fence;
#endif

	return glInfo.glTexID;
}


unsigned int FHardwareTexture::CreateCompressedTexture(unsigned char* buffer, uint32_t dataSize, uint32_t totalSize, int w, int h, int format, int texunit, int numMips, const char* name, bool forceNoMips, bool allowQualityReduction, bool world, uint64_t sourceKey) {
	int rh, rw;
	// The levels left out (gl_texture_quality, gl_texture_maxsize) before the transcode: only the rest is made and
	// uploaded, from level 0
	{
		size_t chainSize = totalSize;
		if (SkipCompressedLevels(buffer, chainSize, w, h, numMips, format,
			hw_TextureSkipLevels(w, h, numMips, allowQualityReduction, world && numMips > 1 && !forceNoMips)) > 0)
		{
			totalSize = (uint32_t)chainSize;
			dataSize = (uint32_t)BCT_LevelSize(format, w, h);
		}
	}
	// (a BC image to ASTC: its chain in astcChain from here on; the world's footprint for a mipmapped texture)
	std::vector<uint8_t> astcChain;
	{
		uint64_t chainHash = 0;
		size_t chainSize = totalSize;
		const int uploadFormat = PrepareCompressedUpload(buffer, chainSize, w, h, numMips, format, numMips > 1 && !forceNoMips, astcChain, &chainHash);
		if (uploadFormat != format)
		{
			format = uploadFormat;
			totalSize = (uint32_t)chainSize;
			dataSize = (uint32_t)BCT_LevelSize(format, w, h);
			if (sourceKey != 0 && chainHash != 0)
			{
				// (the next upload of the lump takes this transcode by source)
				ASTCCache::SourceRecord rec;
				rec.chainHash = chainHash;
				rec.chainSize = totalSize;
				rec.w = w;
				rec.h = h;
				rec.levels = std::max(numMips, 1);
				rec.format = format;
				ASTCCache::SourcePut(sourceKey, rec);
			}
		}
	}
	
	glGetError();

	bool firstCall = glTexID == 0;
	if (firstCall)
	{
		glGenTextures(1, &glTexID);
		if (glTexID != 0) sLiveTextures++;
	}
	auto err = glGetError();
	assert(err == GL_NO_ERROR);
	assert(firstCall);

	int textureBinding = UINT_MAX;
	if (texunit == -1)	glGetIntegerv(GL_TEXTURE_BINDING_2D, &textureBinding);
	if (texunit > 0) glActiveTexture(GL_TEXTURE0 + texunit);
	if (texunit >= 0) lastbound[texunit] = glTexID;
	glBindTexture(GL_TEXTURE_2D, glTexID);
	glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);

	FGLDebug::LabelObject(GL_TEXTURE, glTexID, name);

	rw = GetTexDimension(w);
	rh = GetTexDimension(h);

	if (rw < w || rh < h) {
		if (texunit > 0) glActiveTexture(GL_TEXTURE0);
		else if (texunit == -1) glBindTexture(GL_TEXTURE_2D, textureBinding);
		return 0;	// We can't resize the texture, 
	}

    if(numMips == 0)
    	numMips = 1;	// Guard against accidental zero
	
	bool mipmap = numMips > 1 && !forceNoMips;

	uint32_t mipWidth = w, mipHeight = h;
	size_t mipSize = dataSize, dataPos = 0;
	const int startMip = 0;	// (the levels left out are gone from the buffer already)
	int mipCnt = 0, maxMips = mipmap ? numMips - startMip : 1;

		size_t uploaded = 0;
		for (uint32_t x = 0; x < numMips && mipCnt < maxMips; x++) {
			if (mipSize == 0 || totalSize - dataPos < mipSize)
				break;

			if (x >= startMip) {
				mipCnt++;
				uploaded += mipSize;
				if (x == startMip) {
					// Base texture
					glCompressedTexImage2D(GL_TEXTURE_2D, 0, format, mipWidth, mipHeight, 0, mipSize, buffer + dataPos);
				}
				else {
					mipmapped = true;
					forcenofilter = false;

					// Mip
					CreateCompressedMipmap(glTexID, buffer + dataPos, x - startMip, mipWidth, mipHeight, format, mipSize, texunit);
				}
			}

			dataPos += mipSize;

			mipWidth = std::max(1u, (mipWidth >> 1));
			mipHeight = std::max(1u, (mipHeight >> 1));
			mipSize = BCT_LevelSize(format, (int)mipWidth, (int)mipHeight);
		}

	if (forceNoMips) {
		forcenofilter = true;
	}

	// Set the uploaded mipmap count so the sampler gets the correct data
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, mipCnt - 1);

	mipmapped = true; // Mark the texture as mipmapped regardless, so the generator is never asked to create mipmaps, which it cannot do on a compressed texture
	TrackBytes(uploaded);

	if (texunit > 0) glActiveTexture(GL_TEXTURE0);
	else if (texunit == -1) glBindTexture(GL_TEXTURE_2D, textureBinding);

	return glTexID;
}


// @Cockatrice - For now I am naively assuming that sprite textures do not ever use more than one texunit.
// I do not yet understand why we use different texture units for material layers, perhaps it's because the tex unit
// is used as a slot in the shader? 
// This code will have to be significantly refactored for thread safety if it turns out there will be more than one texture load per glTexID
unsigned int FHardwareTexture::BackgroundCreateTexture(GLsync* fence, unsigned char* buffer, int w, int h, int texunit, bool mipmap, bool indexed, const char* name, bool forceNoMips)
{
	// See todotodo.txt
	int rh, rw;
	int texformat = GL_RGBA8;
	bool deletebuffer = false;

	// a world texture within gl_texture_maxsize (see CreateTexture)
	std::vector<uint8_t> scaled;
	if (mipmap && !indexed && !forceNoMips)
	{
		const unsigned char *pixels = buffer;
		FitTextureSize(pixels, w, h, scaled);
		buffer = const_cast<unsigned char *>(pixels);
	}

	glGetError();
	
	bool firstCall = glInfo.glTexID == 0;
	if (firstCall)
	{
		glGenTextures(1, &glInfo.glTexID);
	}
	auto err = glGetError();
	assert(err == GL_NO_ERROR);
	assert(firstCall);

	if (texunit > 0) glActiveTexture(GL_TEXTURE0 + texunit);
	glBindTexture(GL_TEXTURE_2D, glInfo.glTexID);
	glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);

	FGLDebug::LabelObject(GL_TEXTURE, glInfo.glTexID, name);

	rw = GetTexDimension(w);
	rh = GetTexDimension(h);
	
	if (rw < w || rh < h)
	{
		// The texture is larger than what the hardware can handle so scale it down.
		unsigned char* scaledbuffer = (unsigned char*)calloc(4, rw * (rh + 1));
		if (scaledbuffer)
		{
			Resize(w, h, rw, rh, buffer, scaledbuffer);
			deletebuffer = true;
			buffer = scaledbuffer;
		}
	}



	// store the physical size.
	int sourcetype;
	if (indexed)
	{
		mipmap = false;
		glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
		texformat = GL_R8;
		sourcetype = GL_RED;
	}
	else
	{
		sourcetype = GL_BGRA;
		if (gl.esversion > 0)
		{
			// OpenGL ES 3.0: same BGRA handling as CreateTexture
			bool swapRB = !gl.bgra;
			if (gl.bgra) texformat = GL_BGRA;
			else sourcetype = GL_RGBA;
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, swapRB ? GL_BLUE : GL_RED);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, swapRB ? GL_RED : GL_BLUE);
		}
	}


	// Forced ASTC (see UploadForcedASTC)
	size_t astcBytes = 0;
	const int astcLevels = indexed ? 0 : UploadForcedASTC(buffer, rw, rh, mipmap && TexFilter[gl_texture_filter].mipmapping && !forceNoMips, &astcBytes);
	if (astcLevels == 0)
	{
		glTexImage2D(GL_TEXTURE_2D, 0, texformat, rw, rh, 0, sourcetype, GL_UNSIGNED_BYTE, buffer);
		glInfo.bytes = size_t(rw) * size_t(rh) * (indexed ? 1 : 4);
		if (mipmap && TexFilter[gl_texture_filter].mipmapping && !forceNoMips) glInfo.bytes += glInfo.bytes / 3;
	}
	else
		glInfo.bytes = astcBytes;

	if (deletebuffer && buffer) free(buffer);

	if (astcLevels > 0)
	{
		glInfo.mipmapped = true;
	}
	else if (mipmap && TexFilter[gl_texture_filter].mipmapping && !forceNoMips)
	{
		glGenerateMipmap(GL_TEXTURE_2D);
		glInfo.mipmapped = true;
	}
	else if (forceNoMips) {
		glInfo.forcenofilter = true;
	}

	if (texunit > 0) glActiveTexture(GL_TEXTURE0);

	// No fence: uploaded on the drawing context, which orders the upload before every later draw, nothing to wait for
	// nor to flush (a flush ends the tile pass, a finish waits for the whole GPU). A fence only for an auxiliary
	// context's upload (the loader threads on GLX/WGL), which the drawing context must not use before it is done;
	// its flush is that context's own and sends the fence on. Never on Android: no auxiliary contexts there.
#ifndef __ANDROID__
	if (fence != nullptr) {
		*fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
		glFlush();
	}
#else
	(void)fence;
#endif
	
	return glInfo.glTexID;
}


bool FHardwareTexture::CreateCompressedMipmap(unsigned int texID, unsigned char* buffer, int mipLevel, int w, int h, int format, int32_t size, int texunit) {
	int rh, rw;

	if (texID == 0)
		return false;

	// Commented out for now, the few times this is called, the texture unit and texID are already bound
	//if (texunit > 0) glActiveTexture(GL_TEXTURE0 + texunit);
	//glBindTexture(GL_TEXTURE_2D, texID);

	rw = GetTexDimension(w);
	rh = GetTexDimension(h);

	if (rw < w || rh < h)
		return false;	// We can't create a mipmap of this size, so just bail since we can't work with the pixel data to shrink it

	glCompressedTexImage2D(GL_TEXTURE_2D, mipLevel, format, w, h, 0, size, buffer);

	//if (texunit > 0) glActiveTexture(GL_TEXTURE0);

	return true;
}


//===========================================================================
//
//
//
//===========================================================================
void FHardwareTexture::AllocateBuffer(int w, int h, int texelsize)
{
	int rw = GetTexDimension(w);
	int rh = GetTexDimension(h);
	if (texelsize < 1 || texelsize > 4) texelsize = 4;
	glTextureBytes = texelsize;
	bufferpitch = w;
	if (rw == w || rh == h)
	{
		glGenBuffers(1, &glBufferID);
		glBindBuffer(GL_PIXEL_UNPACK_BUFFER, glBufferID);
		// size_t arithmetic: w*h*4 overflows int for very large canvases on 32-bit builds
		const size_t bytes = size_t(w) * size_t(h) * size_t(texelsize);
		glBufferData(GL_PIXEL_UNPACK_BUFFER, (GLsizeiptr)bytes, nullptr, GL_STREAM_DRAW);
		glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
#ifdef ANDROID
		size = (decltype(size))bytes;
#endif
	}
}


uint8_t *FHardwareTexture::MapBuffer()
{
	glBindBuffer(GL_PIXEL_UNPACK_BUFFER, glBufferID);
#ifdef ANDROID
	// The whole buffer is rewritten: invalidating it lets the driver hand out fresh storage
	// instead of waiting for the GPU to finish the previous upload from it.
	return (uint8_t*)glMapBufferRange (GL_PIXEL_UNPACK_BUFFER, 0, size, GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT);
#else
	return (uint8_t*)glMapBuffer(GL_PIXEL_UNPACK_BUFFER, GL_WRITE_ONLY);
#endif
}

//===========================================================================
//
//	Destroys the texture
//
//===========================================================================
FHardwareTexture::~FHardwareTexture()
{
	DestroyLoadedImage();
	if (glTexID != 0)
	{
		glDeleteTextures(1, &glTexID);
		sLiveTextures--;
		TrackBytes(0);
	}
	if (glBufferID != 0) glDeleteBuffers(1, &glBufferID);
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
		// Check if we need mipmaps on a texture that was created without them.
		if (needmipmap && !mipmapped && TexFilter[gl_texture_filter].mipmapping && !forcenofilter)
		{
			// CreateTexture limits textures created without mipmaps to their base level: lift that again
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 1000);
			glGenerateMipmap(GL_TEXTURE_2D);
			mipmapped = true;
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

bool FHardwareTexture::BindOrCreate(FTexture *tex, int texunit, int clampmode, int translation, int flags, bool noMips)
{
	if (noMips) forcenofilter = true;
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
		FImageSource* src = tex->GetImage();
		// By source: the ASTC transcode an earlier upload of the lump made, the lump neither read nor hashed
		const uint64_t compressedKey = src && src->IsGPUOnly() ?
			CompressedSourceKey(src, src->getGLFormat(), noMips || forcenofilter, (flags & CTF_ReduceQuality) != 0, needmipmap) : 0;
		ASTCCache::SourceRecord compressedRec;
		std::vector<uint8_t> compressedChain;
		if (compressedKey != 0 && ASTCCache::SourceGet(compressedKey, compressedRec, compressedChain) &&
			BCT_IsASTC(compressedRec.format) &&
			compressedChain.size() == BCT_ChainSize(compressedRec.format, compressedRec.w, compressedRec.h, compressedRec.levels))
		{
			// (the levels are skipped already, the chain is ASTC: nothing left out, nothing transcoded)
			const uint32_t level0 = (uint32_t)BCT_LevelSize(compressedRec.format, compressedRec.w, compressedRec.h);
			unsigned int result = CreateCompressedTexture(compressedChain.data(), level0, (uint32_t)compressedChain.size(), compressedRec.w,
				compressedRec.h, compressedRec.format, texunit, compressedRec.levels, "::BindOrCreate(Compressed)", noMips || forcenofilter, false, false);
			if (result == 0) CreateInvalid(texunit);	// Too large for the hardware
			SetHardwareState(HardwareState::READY, texunit);
		}
		else if (src && src->IsGPUOnly()) {
			assert(glBufferID == 0);

			int fmt = src->getGLFormat();

			// Create a reader
			FileReader reader = fileSystem.OpenFileReader(src->LumpNum(), FileSys::EReaderType::READER_SHARED, 0);
			if (!reader.isOpen()) {
				Printf(TEXTCOLOR_RED "Lump: %s cannot be read: Uninitialized reader!\n", fileSystem.GetFileFullName(src->LumpNum(), false));
				SetHardwareState(HardwareState::READY, texunit);
				return false;
			}

			// Read and upload texture
			int numMipLevels;
			size_t dataSize = 0, totalSize = 0;
			unsigned char* pixelData = nullptr;
			src->ReadCompressedPixels(&reader, &pixelData, totalSize, dataSize, numMipLevels);

			if (pixelData == nullptr || dataSize == 0) {
				Printf(TEXTCOLOR_RED "Lump: %s could not be read as a compressed texture\n", fileSystem.GetFileFullName(src->LumpNum(), false));
				if (pixelData) free(pixelData);
				CreateInvalid(texunit);
				return true;
			}

			unsigned int result = CreateCompressedTexture(pixelData, (uint32_t)dataSize, (uint32_t)totalSize, tex->GetWidth(), tex->GetHeight(), fmt, texunit, numMipLevels, "::BindOrCreate(Compressed)", noMips || forcenofilter, flags & CTF_ReduceQuality, needmipmap, compressedKey);
			free(pixelData);

			if (result == 0) CreateInvalid(texunit);	// Too large for the hardware
			SetHardwareState(HardwareState::READY, texunit);
		}
		else {
			FTextureBuffer texbuffer;

			if (!tex->isHardwareCanvas())
			{
				// Forced ASTC by source: the chain of an earlier upload, the image not decoded
				const uint64_t sourceKey = glTexID == 0 && glBufferID == 0 && (glTextureBytes == 0 || glTextureBytes == 4) ?
					ASTCSourceKey(tex, translation, flags, needmipmap, forcenofilter) : 0;
				if (sourceKey != 0 && CreateFromASTCSource(tex, sourceKey, texunit))
				{
					if (forcenofilter && clampmode <= CLAMP_XY) clampmode += CLAMP_NOFILTER - CLAMP_NONE;
					GLRenderer->mSamplerManager->Bind(texunit, clampmode, 255);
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
			noCompress = tex->GetNoCompress();
			const unsigned int created = CreateTexture(texbuffer.mBuffer, w, h, texunit, needmipmap, "FHardwareTexture.BindOrCreate");
			astcSourceKey = 0;
			astcSourceTex = nullptr;
			if (!created)
			{
				// could not create texture
				return false;
			}
		}
	}
	if (forcenofilter && clampmode <= CLAMP_XY) clampmode += CLAMP_NOFILTER - CLAMP_NONE;
	GLRenderer->mSamplerManager->Bind(texunit, clampmode, 255);
	return true;
}

}
