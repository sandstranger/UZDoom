/*
** gles_system.h
**
** GLSL shader handling
**
**---------------------------------------------------------------------------
**
** Copyright 2013-2016 Christoph Oelckers
** Copyright 2017-2025 GZDoom Maintainers and Contributors
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
*/

#ifndef __GLES_SYSTEM_H
#define __GLES_SYSTEM_H

#include <math.h>
#include <float.h>
#include <limits.h>
#include <stdlib.h>
#include <stdio.h>
#include <stddef.h>
#include <string.h>
#include <ctype.h>
#include <limits.h>
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <signal.h>
#if !defined(__APPLE__) && !defined(__FreeBSD__) && !defined(__OpenBSD__) && !defined(__DragonFly__)
#include <malloc.h>
#endif
#include <time.h>

#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>

#define USE_GLAD_LOADER 0 // Set to 1 to use the GLAD loader, otherwise use noramal GZDoom loader for PC

#if (USE_GLAD_LOADER)
	#include "glad/glad.h"

	// Below are used extensions for GLES
	typedef void* (APIENTRYP PFNGLMAPBUFFERRANGEEXTPROC)(GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access);
	GLAPI PFNGLMAPBUFFERRANGEEXTPROC glMapBufferRange;

	typedef GLboolean(APIENTRYP PFNGLUNMAPBUFFEROESPROC)(GLenum target);
	GLAPI PFNGLUNMAPBUFFEROESPROC glUnmapBuffer;

	typedef void (APIENTRYP PFNGLVERTEXATTRIBIPOINTERPROC) (GLuint index, GLint size, GLenum type, GLsizei stride, const void* pointer);
	GLAPI PFNGLVERTEXATTRIBIPOINTERPROC glVertexAttribIPointer;

	typedef GLsync(APIENTRYP PFNGLFENCESYNCPROC)(GLenum condition, GLbitfield flags);
	GLAPI PFNGLFENCESYNCPROC glFenceSync;

	typedef GLenum(APIENTRYP PFNGLCLIENTWAITSYNCPROC)(GLsync sync, GLbitfield flags, GLuint64 timeout);
	GLAPI PFNGLCLIENTWAITSYNCPROC glClientWaitSync;

	typedef void (APIENTRYP PFNGLDELETESYNCPROC)(GLsync sync);
	GLAPI PFNGLDELETESYNCPROC glDeleteSync;

	#define GL_DEPTH24_STENCIL8               0x88F0
	#define GL_MAP_PERSISTENT_BIT             0x0040
	#define GL_MAP_READ_BIT                   0x0001
	#define GL_MAP_WRITE_BIT                  0x0002
	#define GL_MAP_UNSYNCHRONIZED_BIT         0x0020
	#define GL_MAP_INVALIDATE_BUFFER_BIT      0x0008
	#define GL_BGRA                           0x80E1
	#define GL_DEPTH_CLAMP                    0x864F
	#define GL_TEXTURE_MAX_ANISOTROPY_EXT     0x84FE
	#define GL_INT_2_10_10_10_REV             0x8D9F
	#define GL_RED                            0x1903
	#define GL_TEXTURE_SWIZZLE_RGBA           0x8E46
	#define GL_SYNC_GPU_COMMANDS_COMPLETE     0x9117
	#define GL_SYNC_FLUSH_COMMANDS_BIT        0x00000001
	#define GL_ALREADY_SIGNALED               0x911A
	#define GL_CONDITION_SATISFIED            0x911C
    #define GL_TEXTURE_SWIZZLE_A 0x8E45
    #define GL_TEXTURE_SWIZZLE_B 0x8E44
    #define GL_TEXTURE_SWIZZLE_G 0x8E43
    #define GL_TEXTURE_SWIZZLE_R 0x8E42
    #define GL_TEXTURE_SWIZZLE_RGBA 0x8E46

#else
	#include "gl_load/gl_load.h"
#endif

#if defined(__APPLE__)
	#include <OpenGL/OpenGL.h>
#endif

// This is the number of vec4s make up the light data
#define LIGHT_VEC4_NUM 4

//#define NO_RENDER_BUFFER

//#define NPOT_EMULATION

namespace OpenGLESRenderer
{
	enum
	{
		GLES_MODE_GLES = 0,
		GLES_MODE_OGL2 = 1,
		GLES_MODE_OGL3 = 2,		// desktop OpenGL 3.3+
		GLES_MODE_GLES3 = 3,	// OpenGL ES 3.2 context (Android), GLSL ES 3.20
	};

	struct RenderContextGLES
	{
		unsigned int flags;
		unsigned int maxlights;
		unsigned int numlightvectors;
		bool useMappedBuffers;
		bool depthStencilAvailable;
		bool npotAvailable;
		bool forceGLSLv100;
		bool depthClampAvailable;
		bool anistropicFilterAvailable;
		int glesMode;
		const char* shaderVersionString;
		int max_texturesize;
		char* vendorstring;
		char* modelstring;
		bool nv_vram_ext;
		bool ati_vram_ext;
		bool essl320;	// shaders are converted to GLSL ES 3.20 (the GLES 3.2 mode on Android)

		// Capability table of the context actually created (not of the requested mode)
		int esVersion;			// 200, 300, 310, 320 for OpenGL ES contexts, 0 for desktop GL
		bool bgraTextures;		// EXT_texture_format_BGRA8888
		// Compressed textures (the BC images of DDS): kept as they are where the GPU has the format (S3TC: BC1/BC3,
		// BPTC: BC7) with gl_texture_astc_transcode 0, else transcoded to ASTC on the GLES 3.2 path (always, by
		// default on Android), else decoded (the GLES 2.0 path)
		bool s3tcTextures;
		bool s3tcSRGBTextures;
		bool bptcTextures;
		bool astcTextures;
		bool texMaxLevel;		// GL_TEXTURE_MAX_LEVEL (not on the GLES 2.0 path: a mip chain must be complete)
		// Selaco's lightmaps: the master lightmaps in a 2D array texture on one unit (GLES 3.0 / desktop GL 3.3),
		// else (GLES 2.0 path) one 2D texture each on units of their own, up to lightmapUnitCount of them
		bool lightmapArrays;
		int lightmapUnit;		// the (first) unit
		int lightmapUnitCount;
		// the dynamic lights' shadow maps (hw_shadowmap_texpath.h; GLES 3.2 mode / desktop GL 3.3): an R32F target,
		// texelFetch, a unit of their own below the lightmaps' (the material layers have 0-11)
		bool shadowMaps;
		// the fragment shaders' uniforms have room for a surface's light grid after its lights (FDynLightData::BuildGrid)
		bool lightGrid;
		int shadowmapUnit;
		unsigned int vao;		// the vertex array object everything draws with (0 in a GLES 2.0 context)
		bool textureSwizzle;	// GL_TEXTURE_SWIZZLE_* (GLES 3.0 / desktop GL 3.3)
		bool syncObjects;		// glFenceSync & co (GLES 3.0 / desktop GL 3.2)
		bool mapRanges;			// unsynchronized glMapBufferRange (GLES 3.0 / desktop GL 3.3): the staged vertex uploads (GLBuffer::FlushStaged)
		bool bufferStorage;		// GL_EXT_buffer_storage, GLES 3.2 mode: persistent mappings (used non-coherent, explicitly flushed)
		void *pBufferStorage;	// glBufferStorageEXT
		bool integerAttribs;	// glVertexAttribIPointer (GLES 3.0 / desktop GL 3.0)
		bool attribBinding;		// GLES 3.2 mode: vertex attrib binding (glVertexAttribFormat/glBindVertexBuffer/glVertexBindingDivisor)
		bool invalidateFramebuffer;	// glInvalidateFramebuffer (GLES 3.0)
		int framebufferFetch;	// EXT_shader_framebuffer_fetch: 0 none, 1 coherent, 2 the non-coherent one (GLES 3.2 mode)
		void *pFramebufferFetchBarrier;	// glFramebufferFetchBarrierEXT (the non-coherent one)
		void *pDiscardFramebuffer;	// glDiscardFramebufferEXT (GLES 2.0 + EXT_discard_framebuffer)
		bool programBinaryOES;	// GLES 2.0 path + GL_OES_get_program_binary: glProgramBinary/glGetProgramBinary are the OES ones
		bool programBinaryHint;	// glProgramParameteri(GL_PROGRAM_BINARY_RETRIEVABLE_HINT) exists (GLES 3.0 / desktop GL), not with OES
		int msrtt;				// multisampled render-to-texture: 0 none, 1 EXT, 2 IMG
		int msrttMaxSamples;
		void *pFramebufferTexture2DMultisample;
		void *pRenderbufferStorageMultisampleRTT;
		bool msaaRenderbuffers;	// multisampled renderbuffers + blit resolve (GLES 3.0 core; GLES 2.0: ANGLE/NV extensions)
		int windowSamples;		// the window surface's own samples (sdlglvideo.cpp: gl_multisample on the system's driver), 0 none
		void *pRenderbufferStorageMultisample;	// their entry points: core on GLES 3.0, ...ANGLE/...NV on GLES 2.0
		void *pBlitFramebuffer;
		bool angle;				// the driver is ANGLE (GL_RENDERER names it)
		// GL_EXT_multi_draw_indirect (GLES 3.2 mode): listed, its entry points there, and its test draw right
		// (hw_multidrawtest.h, ANGLE and native drivers alike); baseInstance: GL_EXT_base_instance and its test the same
		bool multiDrawIndirect;
		bool baseInstance;
		void *pMultiDrawArraysIndirect;
		void *pMultiDrawElementsIndirect;
		int maxSamples;			// multisampled renderbuffers: highest count RGBA8 and depth/stencil both support
		// Post-process render targets (GLES 3.2 mode)
		bool colorbuffer16f;	// R16F/RG16F/RGBA16F are color-renderable (EXT_color_buffer_half_float/_float)
		bool colorbuffer32f;	// R32F/RG32F/RGBA32F/R11F_G11F_B10F are color-renderable (EXT_color_buffer_float)
		bool floatlinear;		// 32-bit float textures can be sampled with linear filtering (OES_texture_float_linear)
	};

	extern RenderContextGLES gles;

	void InitGLES();
}

#ifdef _MSC_VER
#pragma warning(disable : 4244)     // MIPS
#pragma warning(disable : 4136)     // X86
#pragma warning(disable : 4051)     // ALPHA

#pragma warning(disable : 4018)     // signed/unsigned mismatch
#pragma warning(disable : 4305)     // truncate from double to float
#endif

#ifdef ANDROID //karin: custom GLES version
#include "c_cvars.h"
#include <atomic>
extern std::atomic<int> harm_gl_es;
#define HARM_GL_ES_DEFAULT 0
#define HARM_GL_ES_GLES2 2
#define HARM_GL_ES_GLES3 3
// 4 used to select a GLES 3.2 context with its own shader path; it is mapped to HARM_GL_ES_GLES3.
#define USING_GLES_AUTO (harm_gl_es == HARM_GL_ES_DEFAULT)
#define USING_GLES_2 (harm_gl_es == HARM_GL_ES_GLES2)
#define USING_GLES_3 (harm_gl_es == HARM_GL_ES_GLES3)
#endif

#endif //__GL_PCH_H
