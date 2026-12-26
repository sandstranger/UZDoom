/*
** gl_interface.h
**
** OpenGL system interface
**
**---------------------------------------------------------------------------
**
** Copyright 2005-2019 Christoph Oelckers
** Copyright 2017-2025 GZDoom Maintainers and Contributors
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

#ifndef R_RENDER
#define R_RENDER

#include "m_argv.h"
struct RenderContext
{
	unsigned int flags;
	unsigned int maxuniforms;
	unsigned int maxuniformblock;
	unsigned int uniformblockalignment;
	float glslversion;
	// OpenGL ES (Android): the context the driver created and the feature level the renderer uses.
	// The renderer needs GLES 3.2 (esversion 320): vertex attrib binding, base vertex draws, GLSL ES 3.20.
	int esphysical;		// e.g. 320; 0 on desktop GL
	int esversion;		// 320 on GLES, 0 on desktop GL
	// Capability table (desktop GL: all true / not applicable)
	bool floatlinear;		// 32-bit float textures can be sampled with linear filtering
	bool bgra;				// BGRA uploads (EXT_texture_format_BGRA8888 on GLES; desktop: always)
	// Compressed texture formats: BC7 (BPTC), BC1/BC3 (S3TC), ASTC LDR (core in GLES 3.2). The BC images are transcoded
	// to ASTC (bctranscode.cpp) on Android: always by default, where the GPU lacks their format with
	// gl_texture_astc_transcode 0.
	bool texbptc;
	bool texs3tc;
	bool texs3tcsrgb;		// the sRGB S3TC formats (GLES: their own extension)
	bool texastc;
	bool colorbuffer16f;	// R16F/RG16F/RGBA16F are color-renderable (EXT_color_buffer_half_float/_float)
	bool colorbuffer32f;	// R32F/RG32F/RGBA32F are color-renderable (EXT_color_buffer_float)
	int msrtt;				// multisampled render-to-texture: 0 none, 1 EXT, 2 IMG
	int msrttMaxSamples;
	bool msrtt2;			// EXT_multisampled_render_to_texture2: every color attachment and depth stencil textures too
	// Qualcomm's own GLES driver never writes the depth and stencil of a TEXTURE drawn with samples on the tile (texture2)
	// to memory: whatever reads it afterwards - a shader, a blit, the next pass - gets garbage, uncompressed (Adreno 830,
	// V@0800.80). A renderbuffer of the first extension is right there, and a blit makes a texture of it, compressed (UBWC).
	// ANGLE on the same GPU is right with either.
	bool msrttDepthLost;
	void *pFramebufferTexture2DMultisample;	// glFramebufferTexture2DMultisample{EXT,IMG}
	void *pRenderbufferStorageMultisampleRTT;	// glRenderbufferStorageMultisample{EXT,IMG} (the RTT-compatible one)
	int msaaMaxSamples;		// multisampled renderbuffers: highest count every scene format supports
	bool angle;				// the GLES driver is ANGLE (GL_RENDERER / GL_VERSION name it)
	// GL_EXT_buffer_storage (GLES): buffers mapped once for their whole lifetime. Used WITHOUT
	// GL_MAP_COHERENT_BIT: the written ranges are flushed explicitly (glFlushMappedBufferRange),
	// coherent mappings are not reliable on every driver (Mali).
	bool bufferstorage;
	void *pBufferStorage;	// glBufferStorageEXT
	// EXT_shader_framebuffer_fetch (GLES): 0 none, 1 coherent, 2 the non-coherent one. The window frames' colour
	// mapping and colormap read each pixel where they draw it (FGLRenderer::WindowFrameWanted)
	int framebufferFetch;
	void *pFramebufferFetchBarrier;	// glFramebufferFetchBarrierEXT
	// GL_EXT_multi_draw_indirect (GLES 3.1+): listed, its entry points there, and its test draw right (hw_multidrawtest.h,
	// on ANGLE and native drivers alike); baseInstance: GL_EXT_base_instance listed and the commands' base instances right
	bool multiDrawIndirect;
	bool baseInstance;
	void *pMultiDrawArraysIndirect;		// glMultiDrawArraysIndirectEXT
	void *pMultiDrawElementsIndirect;	// glMultiDrawElementsIndirectEXT
	int max_texturesize;
	char * vendorstring;
	char * modelstring;
};

extern RenderContext gl;

// An OpenGL ES extension entry point (Android, through SDL), nullptr elsewhere or when missing
void *gl_GetESProcAddress(const char *name);

EXTERN_FARG(glversion);

#endif
