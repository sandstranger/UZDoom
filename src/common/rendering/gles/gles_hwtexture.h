/*
** gles_hwtexture.h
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

#pragma once
class FBitmap;
class FTexture;

#include "tarray.h"
#include "hw_ihwtexture.h"


#ifdef LoadImage
#undef LoadImage
#endif

#define SHADED_TEXTURE -1
#define DIRECT_PALETTE -2

#include "tarray.h"
#include "gles_system.h"
#include "hw_ihwtexture.h"

class FCanvasTexture;
class FImageSource;

namespace OpenGLESRenderer
{

class FHardwareTexture : public IHardwareTexture
{
public:

	static unsigned int lastbound[MAX_TEXTURES];

	static int GetTexDimension(int value)
	{
		if (value > gles.max_texturesize) return gles.max_texturesize;
		return value;
	}

	static void InitGlobalState() { for (int i = 0; i < MAX_TEXTURES; i++) lastbound[i] = 0; }

private:

	bool forcenofilter;
	bool noCompress = false;	// (FTexture::GetNoCompress: no forced ASTC)
public:
	uint64_t samplerKey = 0;	// the sampler state the texture object has (FSamplerManager::Key), 0: its defaults
private:

	unsigned int glTexID = 0;
	uint8_t* texBuffer;

	int glTextureBytes;
	bool mipmapped = false;
	size_t texMemory = 0;	// (the GPU memory of its levels: StatTextureBytes, the memory statistics)

	// Forced ASTC by source (ASTCCache::SourceKey): set by BindOrCreate for its CreateTexture, which records the chain
	uint64_t astcSourceKey = 0;
	FTexture *astcSourceTex = nullptr;

	void SetTextureBytes(size_t bytes);
	bool CreateFromASTCSource(FTexture *tex, uint64_t key, int texunit);

public:
	FHardwareTexture(int numchannels = 4, bool disablefilter = false)
	{
		forcenofilter = disablefilter;
		glTextureBytes = numchannels;

		texBuffer = nullptr;
	}

	~FHardwareTexture();

	static void Unbind(int texunit);
	static void UnbindAll();

	void BindToFrameBuffer(int w, int h);

	unsigned int Bind(int texunit, bool needmipmap);
	bool BindOrCreate(FTexture* tex, int texunit, int clampmode, int translation, int flags);
	// Whether the uncompressed textures with data are compressed to ASTC (the launcher's setForceASTCTextures)
	static bool ForcedASTC();
	// The source key of tex's forced ASTC upload through BindOrCreate (0: none), and whether it has a record
	static uint64_t ASTCSourceKey(FTexture *tex, int translation, int flags, bool mipmap);
	static bool HasASTCSource(FTexture *tex, int translation, int flags, bool noMips);

	void AllocateBuffer(int w, int h, int texelsize);
	uint8_t* MapBuffer();

	unsigned int CreateTexture(unsigned char* buffer, int w, int h, int texunit, bool mipmap, const char* name, bool noGLSwizzle = false);
	bool CreateCompressed(FImageSource* src, int texunit, bool reduceQuality, bool world);
	unsigned int CreateCompressedTexture(unsigned char* buffer, int w, int h, int texunit, bool mipmap, CompressionFormat format, const char* name);
	void Finalize() { }
	unsigned int GetTextureHandle()
	{
		return glTexID;
	}

	int numChannels() { return glTextureBytes; }
};

}
