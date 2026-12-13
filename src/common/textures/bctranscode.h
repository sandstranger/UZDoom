#pragma once

#include <stddef.h>
#include <stdint.h>
#include <vector>

// The BC compressed images (DDS: BC1, BC3, BC7) on Android: transcoded to ASTC LDR (core in OpenGL ES 3.2) - each
// level decoded (bcdec, libraries/bcdec) and compressed again (AstcTextures: the app's astc-encoder,
// app/src/main/jni/astcencsources) - or decoded to BGRA for the paths that need pixels. ASTC's footprints differ from
// BC's 4x4 blocks of 8 or 16 bytes, so a transcode is a new chain with level sizes of its own (BCT_LevelSize).

enum
{
	BCT_RGB_S3TC_DXT1 = 0x83F0,
	BCT_RGBA_S3TC_DXT1 = 0x83F1,
	BCT_RGBA_S3TC_DXT5 = 0x83F3,
	BCT_SRGB_S3TC_DXT1 = 0x8C4C,
	BCT_SRGB_ALPHA_S3TC_DXT1 = 0x8C4D,
	BCT_SRGB_ALPHA_S3TC_DXT5 = 0x8C4F,
	BCT_RGBA_BPTC_UNORM = 0x8E8C,
	BCT_SRGB_ALPHA_BPTC_UNORM = 0x8E8D,
};

// Whether anything is transcoded, decoded or compressed: Android's only (UZDOOM_ASTC: the app's astctex target); on a
// PC the GPU takes the BC formats and the functions below do nothing (0 / false)
bool BCT_Available();

// The kind of BC format (1 = BC1, 3 = BC3, 7 = BC7), 0 for any other format
int BCT_Kind(int glFormat);

// The S3TC formats (BC1, BC3), else BPTC (BC7)
inline bool BCT_IsS3TC(int glFormat) { int k = BCT_Kind(glFormat); return k == 1 || k == 3; }

// The sRGB variants
bool BCT_IsSRGB(int glFormat);

// Whether glFormat is one of the ASTC 2D LDR formats (GL_COMPRESSED_RGBA_ASTC_* / GL_COMPRESSED_SRGB8_ALPHA8_ASTC_*)
bool BCT_IsASTC(int glFormat);

// The ASTC format a BC format is transcoded to, 0 if it is not one of the BC formats (or nothing is transcoded): sRGB
// if the BC format is; the launcher's footprint for a world texture with mip levels (world), 4x4 for the rest (the
// interface, sprites without mips: what is looked at 1:1)
int BCT_ASTCFormat(int bcFormat, bool world);

// The ASTC format of the forced compression of an uncompressed (BGRA) image: linear, the footprint as above
int BCT_ForcedASTCFormat(bool world);

// The bytes of a w x h level of a compressed format: BC in 4x4 blocks of 8 (BC1) or 16 bytes, ASTC in blocks of its
// footprint, 16 bytes each. 0 for any other format.
size_t BCT_LevelSize(int glFormat, int w, int h);
// The levels [0, levels) of a w x h chain of glFormat, each half the size of the one before
size_t BCT_ChainSize(int glFormat, int w, int h, int levels);

// Transcodes a BC mip chain (level 0 is w x h, the levels follow each other: the DDS layout) to astcFormat into out.
// Stops at a level the data is too short for. Returns the number of levels transcoded (0: none, out empty).
int BCT_TranscodeToASTC(const uint8_t *data, size_t totalSize, int w, int h, int numMips, int bcFormat, int astcFormat,
	std::vector<uint8_t> &out);

// Forced ASTC for the uncompressed images: the levels of a w x h image down to 1x1, and the encoder - a BGRA image
// (FBitmap's layout, rows of w pixels) to astcFormat with its mip levels (box filtered: glGenerateMipmap takes no
// compressed textures), the levels one after the other in out (BCT_ChainSize bytes). False on an error.
int BCT_FullMipLevels(int w, int h);
bool BCT_EncodeBGRAToASTC(const uint8_t *bgra, int w, int h, int levels, int astcFormat, uint8_t *out);

// Decodes level 0 of a BC image to BGRA (FBitmap's layout), pitch in bytes. Returns false for another format or too
// little data.
bool BCT_DecodeToBGRA(const uint8_t *data, size_t size, int w, int h, int glFormat, uint8_t *bgra, int pitch);
