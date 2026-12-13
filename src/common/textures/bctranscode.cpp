/*
** bctranscode.cpp
** The BC compressed images (DDS: BC1, BC3, BC7) on Android: transcoded to ASTC LDR (bcdec decodes a level, the app's
** astc-encoder through AstcTextures compresses it again), or decoded to BGRA; and the forced ASTC compression of the
** uncompressed images.
*/

#include <string.h>
#include <algorithm>
#include <vector>
#include "bctranscode.h"
#ifdef UZDOOM_ASTC	// (Android's only: a PC's GPU takes the BC formats, nothing is transcoded or decoded there)
#include "AstcTextures.h"
#define BCDEC_IMPLEMENTATION
#include "bcdec.h"
#endif

bool BCT_Available()
{
#ifdef UZDOOM_ASTC
	return true;
#else
	return false;
#endif
}

int BCT_Kind(int glFormat)
{
	switch (glFormat)
	{
	case BCT_RGB_S3TC_DXT1:
	case BCT_RGBA_S3TC_DXT1:
	case BCT_SRGB_S3TC_DXT1:
	case BCT_SRGB_ALPHA_S3TC_DXT1:
		return 1;
	case BCT_RGBA_S3TC_DXT5:
	case BCT_SRGB_ALPHA_S3TC_DXT5:
		return 3;
	case BCT_RGBA_BPTC_UNORM:
	case BCT_SRGB_ALPHA_BPTC_UNORM:
		return 7;
	default:
		return 0;
	}
}

bool BCT_IsSRGB(int glFormat)
{
	return glFormat == BCT_SRGB_S3TC_DXT1 || glFormat == BCT_SRGB_ALPHA_S3TC_DXT1 || glFormat == BCT_SRGB_ALPHA_S3TC_DXT5 ||
		glFormat == BCT_SRGB_ALPHA_BPTC_UNORM;
}

static inline size_t BCT_BlockBytes(int kind)
{
	return kind == 1 ? 8 : 16;
}

#ifdef UZDOOM_ASTC
bool BCT_IsASTC(int glFormat)
{
	return astctex::IsGLFormat((uint32_t)glFormat);
}

static astctex::Footprint BCT_Footprint(bool world)
{
	return world ? astctex::WorldFootprint() : astctex::DetailFootprint();
}

int BCT_ASTCFormat(int bcFormat, bool world)
{
	if (BCT_Kind(bcFormat) == 0)
		return 0;
	return (int)astctex::GLFormat(BCT_Footprint(world), BCT_IsSRGB(bcFormat));
}

int BCT_ForcedASTCFormat(bool world)
{
	return (int)astctex::GLFormat(BCT_Footprint(world), false);
}

size_t BCT_LevelSize(int glFormat, int w, int h)
{
	if (w <= 0 || h <= 0)
		return 0;
	astctex::Footprint footprint;
	if (astctex::FromGLFormat((uint32_t)glFormat, &footprint, nullptr))
		return astctex::LevelSize(w, h, footprint);
	const int kind = BCT_Kind(glFormat);
	if (kind == 0)
		return 0;
	return (size_t)std::max(1, (w + 3) / 4) * std::max(1, (h + 3) / 4) * BCT_BlockBytes(kind);
}

// One block, RGBA out at the pitch (bytes)
static inline void BCT_DecodeBlock(int kind, const uint8_t *block, uint8_t *rgba, int pitch)
{
	switch (kind)
	{
	case 1: bcdec_bc1(block, rgba, pitch); break;
	case 3: bcdec_bc3(block, rgba, pitch); break;
	default: bcdec_bc7(block, rgba, pitch); break;
	}
}

int BCT_TranscodeToASTC(const uint8_t *data, size_t totalSize, int w, int h, int numMips, int bcFormat, int astcFormat,
	std::vector<uint8_t> &out)
{
	out.clear();
	const int kind = BCT_Kind(bcFormat);
	astctex::Footprint footprint;
	bool srgb = false;
	if (kind == 0 || data == nullptr || w <= 0 || h <= 0 || !astctex::FromGLFormat((uint32_t)astcFormat, &footprint, &srgb))
		return 0;

	// BC1 in the formats without alpha carries none: its 1 bit alpha is ignored as the GPU would
	const bool opaqueFormat = bcFormat == BCT_RGB_S3TC_DXT1 || bcFormat == BCT_SRGB_S3TC_DXT1;
	const astctex::Content content = srgb ? astctex::Content::ColorSRGB : astctex::Content::Color;
	const size_t blockBytes = BCT_BlockBytes(kind);
	std::vector<uint8_t> rgba;	// one level, decoded into whole 4x4 blocks
	size_t pos = 0;
	int levels = 0;

	for (int level = 0; level < std::max(numMips, 1); level++)
	{
		const int blocksX = std::max(1, (w + 3) / 4);
		const int blocksY = std::max(1, (h + 3) / 4);
		const size_t levelBytes = (size_t)blocksX * blocksY * blockBytes;
		if (totalSize < pos || totalSize - pos < levelBytes)
			break;

		const size_t pitch = (size_t)blocksX * 4 * 4;
		rgba.resize(pitch * blocksY * 4);
		const uint8_t *src = data + pos;
		for (int by = 0; by < blocksY; by++)
			for (int bx = 0; bx < blocksX; bx++)
				BCT_DecodeBlock(kind, src + ((size_t)by * blocksX + bx) * blockBytes, rgba.data() + (size_t)by * 4 * pitch + (size_t)bx * 16, (int)pitch);

		// the level's own w x h texels of the decoded blocks (the encoder pads its edge blocks itself)
		const size_t astcBytes = astctex::LevelSize(w, h, footprint);
		const size_t at = out.size();
		out.resize(at + astcBytes);
		const bool opaque = opaqueFormat || astctex::IsOpaque(rgba.data(), w, h, pitch);
		if (!astctex::Encode(rgba.data(), w, h, pitch, astctex::Order::RGBA, footprint, content, opaque, out.data() + at))
		{
			out.resize(at);
			break;
		}

		pos += levelBytes;
		levels++;
		w = std::max(1, w >> 1);
		h = std::max(1, h >> 1);
	}
	return levels;
}

bool BCT_EncodeBGRAToASTC(const uint8_t *bgra, int w, int h, int levels, int astcFormat, uint8_t *out)
{
	astctex::Footprint footprint;
	bool srgb = false;
	if (bgra == nullptr || out == nullptr || !astctex::FromGLFormat((uint32_t)astcFormat, &footprint, &srgb))
		return false;
	const bool opaque = astctex::IsOpaque(bgra, w, h, 0);
	return astctex::EncodeChain(bgra, w, h, 0, astctex::Order::BGRA, levels, footprint,
		srgb ? astctex::Content::ColorSRGB : astctex::Content::Color, opaque, out);
}

bool BCT_DecodeToBGRA(const uint8_t *data, size_t size, int w, int h, int glFormat, uint8_t *bgra, int pitch)
{
	const int kind = BCT_Kind(glFormat);
	if (kind == 0 || data == nullptr || w <= 0 || h <= 0)
		return false;

	const size_t blockBytes = BCT_BlockBytes(kind);
	const int blocksX = std::max(1, (w + 3) / 4);
	const int blocksY = std::max(1, (h + 3) / 4);
	if (size < (size_t)blocksX * blocksY * blockBytes)
		return false;

	uint8_t block[4 * 4 * 4];
	for (int by = 0; by < blocksY; by++)
	{
		for (int bx = 0; bx < blocksX; bx++)
		{
			BCT_DecodeBlock(kind, data + ((size_t)by * blocksX + bx) * blockBytes, block, 16);
			for (int y = 0; y < 4 && by * 4 + y < h; y++)
			{
				uint8_t *out = bgra + (size_t)(by * 4 + y) * pitch + (size_t)bx * 16;
				const uint8_t *in = block + y * 16;
				for (int x = 0; x < 4 && bx * 4 + x < w; x++)
				{
					out[x * 4 + 0] = in[x * 4 + 2];
					out[x * 4 + 1] = in[x * 4 + 1];
					out[x * 4 + 2] = in[x * 4 + 0];
					out[x * 4 + 3] = in[x * 4 + 3];
				}
			}
		}
	}
	return true;
}
#else
bool BCT_IsASTC(int)
{
	return false;
}

int BCT_ASTCFormat(int, bool)
{
	return 0;
}

int BCT_ForcedASTCFormat(bool)
{
	return 0;
}

size_t BCT_LevelSize(int glFormat, int w, int h)
{
	const int kind = BCT_Kind(glFormat);
	if (kind == 0 || w <= 0 || h <= 0)
		return 0;
	return (size_t)std::max(1, (w + 3) / 4) * std::max(1, (h + 3) / 4) * BCT_BlockBytes(kind);
}

int BCT_TranscodeToASTC(const uint8_t *, size_t, int, int, int, int, int, std::vector<uint8_t> &out)
{
	out.clear();
	return 0;
}

bool BCT_EncodeBGRAToASTC(const uint8_t *, int, int, int, int, uint8_t *)
{
	return false;	// (never asked for: BCT_Available() is false)
}

bool BCT_DecodeToBGRA(const uint8_t *, size_t, int, int, int, uint8_t *, int)
{
	return false;
}
#endif

size_t BCT_ChainSize(int glFormat, int w, int h, int levels)
{
	size_t size = 0;
	for (int level = 0; level < levels; level++)
	{
		size += BCT_LevelSize(glFormat, w, h);
		w = std::max(1, w >> 1);
		h = std::max(1, h >> 1);
	}
	return size;
}

int BCT_FullMipLevels(int w, int h)
{
	int levels = 1;
	while (w > 1 || h > 1)
	{
		w = std::max(1, w >> 1);
		h = std::max(1, h >> 1);
		levels++;
	}
	return levels;
}
