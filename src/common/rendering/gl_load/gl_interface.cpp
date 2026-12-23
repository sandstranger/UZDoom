/*
** gl_interface.cpp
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

#include "gl_system.h"
#include "engineerrors.h"
#include "tarray.h"
#include "basics.h"
#include "m_argv.h"
#include "version.h"
#include "v_video.h"
#include "printf.h"
#include "gl_interface.h"
#include "hw_multidrawtest.h"
#ifdef ANDROID
#include "AngleShaderCache.h"
#endif
#ifdef __ANDROID__
#include <SDL.h>
#endif

static TArray<FString>  m_Extensions;
RenderContext gl;
static double realglversion;
static bool bindless;

FARG(glversion, "", "", "",
	"");

//==========================================================================
//
//
//
//==========================================================================

static void CollectExtensions()
{
	const char *extension;

	int max = 0;
	glGetIntegerv(GL_NUM_EXTENSIONS, &max);

	// Use modern method to collect extensions
	for (int i = 0; i < max; i++)
	{
		extension = (const char*)glGetStringi(GL_EXTENSIONS, i);
		m_Extensions.Push(FString(extension));
	}
}

//==========================================================================
//
//
//
//==========================================================================

static bool CheckExtension(const char *ext)
{
	for (unsigned int i = 0; i < m_Extensions.Size(); ++i)
	{
		if (m_Extensions[i].CompareNoCase(ext) == 0) return true;
	}

	return false;
}



//==========================================================================
//
//
//
//==========================================================================

static void InitContext()
{
	gl.flags=0;
}

//==========================================================================
//
//
//
//==========================================================================

#define FUDGE_FUNC(name, ext) 	if (_ptrc_##name == NULL) _ptrc_##name = _ptrc_##name##ext;

//==========================================================================
//
// OpenGL ES context (Android): the renderer needs and uses the GLES 3.2
// feature set. Everything optional is taken from the
// extension list and the entry points actually present - no desktop version is
// substituted.
//
//==========================================================================

static void *GetESProc(const char *name)
{
#ifdef __ANDROID__
	return SDL_GL_GetProcAddress(name);
#else
	return nullptr;
#endif
}

void *gl_GetESProcAddress(const char *name)
{
	return GetESProc(name);
}

// Multisampled renderbuffers: GL_MAX_SAMPLES, lowered to the largest count glGetInternalformativ
// reports for any of the scene formats (RGBA8 color, RGBA8/RGB10_A2 G-buffer attachments,
// packed depth/stencil) - a count above it is an error for that format.
static int MaxSceneRenderbufferSamples()
{
	static const GLenum formats[] = { GL_RGBA8, GL_RGB10_A2, GL_DEPTH24_STENCIL8 };
	GLint limit = 0;
	glGetIntegerv(GL_MAX_SAMPLES, &limit);
	for (GLenum format : formats)
	{
		GLint count = 0, best = 0;
		glGetInternalformativ(GL_RENDERBUFFER, format, GL_NUM_SAMPLE_COUNTS, 1, &count);
		if (count > 0) glGetInternalformativ(GL_RENDERBUFFER, format, GL_SAMPLES, 1, &best);
		limit = min(limit, best);
	}
	return limit >= 2 ? limit : 0;
}

static void LoadESCapabilities()
{
	int v = 0;
	if (gl.esphysical < 320)
		I_FatalError("The OpenGL renderer needs OpenGL ES 3.2 (context: %s).\n", (const char *)glGetString(GL_VERSION));

	gl.esversion = 320;
	realglversion = gl.esphysical / 100.0;

	// Dialect of the engine's GLSL sources that is converted to GLSL ES 3.20: the uniform
	// buffer light/bone path (no shader storage), sampler bindings assigned from C++.
	gl.glslversion = 3.31f;

	// glInvalidateFramebuffer is core. GLES 3.2 has gl_ClipDistance only with EXT_clip_cull_distance: with it the
	// clip planes of portals, mirrors and the 3D floors' splits are the hardware's, as on desktop GL (no discard in
	// the shaders, which costs a tile-based GPU its early depth test and hidden surface removal, and the scene does
	// not split walls and sprites itself); without it the shaders emulate them (FShader::GetClipVariant).
	gl.flags |= RFL_INVALIDATE_BUFFER;
	GLint maxClipDistances = 0;
	if (CheckExtension("GL_EXT_clip_cull_distance"))
		glGetIntegerv(GL_MAX_CLIP_DISTANCES, &maxClipDistances);	// GL_MAX_CLIP_DISTANCES_EXT, the same value
	if (maxClipDistances < 5)	// main.vp writes 5
		gl.flags |= RFL_NO_CLIP_PLANES;
	Printf("Clip planes: %s\n", (gl.flags & RFL_NO_CLIP_PLANES) ? "emulated in the shaders (no GL_EXT_clip_cull_distance)" : "GL_EXT_clip_cull_distance");
	if (CheckExtension("GL_KHR_debug")) gl.flags |= RFL_DEBUG;

	gl.floatlinear = CheckExtension("GL_OES_texture_float_linear");
	gl.bgra = CheckExtension("GL_EXT_texture_format_BGRA8888");
	gl.texbptc = CheckExtension("GL_EXT_texture_compression_bptc");
	// S3TC (BC1, BC3): ANGLE names it its own way - GL_EXT_texture_compression_dxt1 and GL_ANGLE_texture_compression_dxt5
	// (dxt3 too), not GL_EXT_texture_compression_s3tc - with the same formats (0x83F0-0x83F3): the BC images (Selaco's)
	// are taken there too (with gl_texture_astc_transcode 0; Android transcodes every BC image to ASTC by default)
	gl.texs3tc = CheckExtension("GL_EXT_texture_compression_s3tc") ||
		(CheckExtension("GL_EXT_texture_compression_dxt1") && CheckExtension("GL_ANGLE_texture_compression_dxt5"));
	gl.texs3tcsrgb = CheckExtension("GL_EXT_texture_compression_s3tc_srgb");
	// ASTC LDR: core in OpenGL ES 3.2, the context this renderer runs on (the extension too, should a driver list it)
	gl.texastc = gl.esversion >= 320 || CheckExtension("GL_KHR_texture_compression_astc_ldr");
	gl.colorbuffer32f = CheckExtension("GL_EXT_color_buffer_float");
	gl.colorbuffer16f = gl.colorbuffer32f || CheckExtension("GL_EXT_color_buffer_half_float");

	// Multisampled render-to-texture (inline resolve on tile-based GPUs). EXT and IMG are
	// separate APIs with their own entry points and limits.
	if (CheckExtension("GL_EXT_multisampled_render_to_texture"))
	{
		gl.pFramebufferTexture2DMultisample = GetESProc("glFramebufferTexture2DMultisampleEXT");
		gl.pRenderbufferStorageMultisampleRTT = GetESProc("glRenderbufferStorageMultisampleEXT");
		if (gl.pFramebufferTexture2DMultisample && gl.pRenderbufferStorageMultisampleRTT)
		{
			gl.msrtt = 1;
			gl.msrtt2 = CheckExtension("GL_EXT_multisampled_render_to_texture2");
			glGetIntegerv(0x8D57 /* GL_MAX_SAMPLES_EXT */, &gl.msrttMaxSamples);
		}
	}
	if (gl.msrtt == 0 && CheckExtension("GL_IMG_multisampled_render_to_texture"))
	{
		gl.pFramebufferTexture2DMultisample = GetESProc("glFramebufferTexture2DMultisampleIMG");
		gl.pRenderbufferStorageMultisampleRTT = GetESProc("glRenderbufferStorageMultisampleIMG");
		if (gl.pFramebufferTexture2DMultisample && gl.pRenderbufferStorageMultisampleRTT)
		{
			gl.msrtt = 2;
			glGetIntegerv(0x9135 /* GL_MAX_SAMPLES_IMG */, &gl.msrttMaxSamples);
		}
	}
	if (gl.msrtt == 0 || gl.msrttMaxSamples < 2)
	{
		gl.msrtt = gl.msrttMaxSamples = 0;
		gl.msrtt2 = false;
		gl.pFramebufferTexture2DMultisample = gl.pRenderbufferStorageMultisampleRTT = nullptr;
	}
	gl.msaaMaxSamples = MaxSceneRenderbufferSamples();
	// the window's own samples (the default framebuffer is bound while the context is set up)
	gl.windowSamples = 0;
	glGetIntegerv(GL_SAMPLES, &gl.windowSamples);

	// Persistent buffer mappings. Not exposed as RFL_BUFFER_STORAGE: that flag makes the scene code
	// write vertices and lights at any time, even between draws, which needs coherent mappings. Here
	// the scene keeps writing between Map and Unmap and the backend flushes what was written at Unmap.
	if (CheckExtension("GL_EXT_buffer_storage"))
	{
		gl.pBufferStorage = GetESProc("glBufferStorageEXT");
		gl.bufferstorage = gl.pBufferStorage != nullptr;
	}

	// Multi draw indirect: the merged walls and flats as one call (FGLRenderState::DrawMultiBatch). Listed in the
	// context's extensions, entry points handed out, and a test draw that came out right - native drivers and ANGLE
	// (which emulates the commands without the Vulkan features) alike; base instances on top of it the same way.
	gl.multiDrawIndirect = gl.baseInstance = false;
	gl.pMultiDrawArraysIndirect = gl.pMultiDrawElementsIndirect = nullptr;
	if (gl.esphysical >= 310 && CheckExtension("GL_EXT_multi_draw_indirect"))
	{
		gl.pMultiDrawArraysIndirect = GetESProc("glMultiDrawArraysIndirectEXT");
		gl.pMultiDrawElementsIndirect = GetESProc("glMultiDrawElementsIndirectEXT");
		const char *failure = HW_TestMultiDrawIndirect(gl.pMultiDrawArraysIndirect, gl.pMultiDrawElementsIndirect, false);
		gl.multiDrawIndirect = failure == nullptr;
		const char *baseFailure = "GL_EXT_base_instance not listed";
		if (gl.multiDrawIndirect && CheckExtension("GL_EXT_base_instance"))
		{
			baseFailure = HW_TestMultiDrawIndirect(gl.pMultiDrawArraysIndirect, gl.pMultiDrawElementsIndirect, true);
			gl.baseInstance = baseFailure == nullptr;
		}
		if (!gl.multiDrawIndirect)
			gl.pMultiDrawArraysIndirect = gl.pMultiDrawElementsIndirect = nullptr;
		Printf("GL_EXT_multi_draw_indirect: %s; base instances: %s\n", gl.multiDrawIndirect ? "used" : failure,
			gl.baseInstance ? "used" : (gl.multiDrawIndirect ? baseFailure : "-"));
	}
	else
	{
		Printf("GL_EXT_multi_draw_indirect: not listed\n");
	}

	gl.framebufferFetch = 0;
	gl.pFramebufferFetchBarrier = nullptr;
	if (CheckExtension("GL_EXT_shader_framebuffer_fetch"))
		gl.framebufferFetch = 1;
	else if (CheckExtension("GL_EXT_shader_framebuffer_fetch_non_coherent")
			&& (gl.pFramebufferFetchBarrier = GetESProc("glFramebufferFetchBarrierEXT")) != nullptr)
		gl.framebufferFetch = 2;
#ifdef ANDROID
	// ANGLE's first framebuffer fetch draw would switch every later render pass to its fetch mode for good
	// (permanentlySwitchToFramebufferFetchMode, render pass objects on a tile based GPU): on an Adreno 830 that left
	// PREY's MSAA 2x at 45 fps instead of 62 until a new context. The copy the fetch saves costs far less.
	if (gl.framebufferFetch != 0 && angle_enabled() && angle_framebuffer_fetch_permanent())
	{
		gl.framebufferFetch = 0;
		gl.pFramebufferFetchBarrier = nullptr;
		Printf("GL framebuffer fetch: left unused (ANGLE would switch every later render pass to its fetch mode)\n");
	}
#endif
	Printf("GL framebuffer fetch: %s\n", gl.framebufferFetch == 1 ? "coherent" : gl.framebufferFetch == 2 ? "non-coherent" : "no");

	glGetIntegerv(GL_MAX_FRAGMENT_UNIFORM_COMPONENTS, &v);
	gl.maxuniforms = v;
	glGetIntegerv(GL_MAX_UNIFORM_BLOCK_SIZE, &v);
	gl.maxuniformblock = min(65536, v);
	glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &v);
	gl.uniformblockalignment = v;

	glGetIntegerv(GL_MAX_TEXTURE_SIZE, &gl.max_texturesize);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	bindless = false;

	Printf("OpenGL ES %d.%d context%s, GLES 3.2 renderer; float16 targets %s, float32 targets %s, float32 filtering %s, MSAA render-to-texture %s (max %d), MSAA renderbuffers max %d, window samples %d\n",
		gl.esphysical / 100, (gl.esphysical / 10) % 10, gl.angle ? " (ANGLE)" : "", gl.colorbuffer16f ? "yes" : "no", gl.colorbuffer32f ? "yes" : "no", gl.floatlinear ? "yes" : "no",
		gl.msrtt == 1 ? (gl.msrtt2 ? "EXT 2" : "EXT") : gl.msrtt == 2 ? "IMG" : "no", gl.msrttMaxSamples, gl.msaaMaxSamples, gl.windowSamples);
	Printf("Dynamic buffers: %s, written ranges flushed explicitly\n", gl.bufferstorage ? "persistently mapped (EXT_buffer_storage)" : "mapped per use");
}


void gl_LoadExtensions()
{
	int v = 0;

	InitContext();
	CollectExtensions();

	const char *glversion = (const char*)glGetString(GL_VERSION);

	gl.esphysical = gl.esversion = 0;
	gl.msrtt = gl.msrttMaxSamples = gl.msaaMaxSamples = 0;
	gl.msrtt2 = false;
	gl.pFramebufferTexture2DMultisample = gl.pRenderbufferStorageMultisampleRTT = nullptr;
	gl.bufferstorage = false;
	gl.pBufferStorage = nullptr;
	gl.vendorstring = (char*)glGetString(GL_VENDOR);
	gl.modelstring = (char*)glGetString(GL_RENDERER);
	gl.angle = (gl.modelstring && strstr(gl.modelstring, "ANGLE")) || (glversion && strstr(glversion, "ANGLE"));
	if (glversion && strncmp(glversion, "OpenGL ES ", 10) == 0)
	{
		int major = 0, minor = 0;
		if (sscanf(glversion + 10, "%d.%d", &major, &minor) >= 1)
			gl.esphysical = major * 100 + minor * 10;
		LoadESCapabilities();
		return;
	}
	gl.floatlinear = gl.colorbuffer16f = gl.colorbuffer32f = gl.bgra = true;

	const char *version = Args->CheckValue(FArg_glversion);
	realglversion = strtod(glversion, NULL);


	if (version == NULL)
	{
		version = glversion;
	}
	else
	{
		double v1 = strtod(version, NULL);
		if (v1 >= 3.0 && v1 < 3.3)
		{
			v1 = 3.3;	// promote '3' to 3.3 to avoid falling back to the legacy path.
			version = "3.3";
		}
		if (realglversion < v1) version = glversion;
		else Printf("Emulating OpenGL v %s\n", version);
	}

	float gl_version = (float)strtod(version, NULL) + 0.01f;

	// Don't even start if it's lower than 2.0 or no framebuffers are available (The framebuffer extension is needed for glGenerateMipmapsEXT!)
	if (gl_version < 3.3f)
	{
		I_FatalError("Unsupported OpenGL version.\nAt least OpenGL 3.3 is required to run " GAMENAME ".\n");
	}


	// add 0.01 to account for roundoff errors making the number a tad smaller than the actual version
	gl.glslversion = strtod((char*)glGetString(GL_SHADING_LANGUAGE_VERSION), NULL) + 0.01f;

	// first test for optional features
	if (CheckExtension("GL_ARB_texture_compression")) gl.flags |= RFL_TEXTURE_COMPRESSION;
	if (CheckExtension("GL_EXT_texture_compression_s3tc")) gl.flags |= RFL_TEXTURE_COMPRESSION_S3TC;
	gl.texs3tc = !!(gl.flags & RFL_TEXTURE_COMPRESSION_S3TC);
	gl.texs3tcsrgb = gl.texs3tc;
	gl.texbptc = gl_version >= 4.2f || CheckExtension("GL_ARB_texture_compression_bptc");
	gl.texastc = CheckExtension("GL_KHR_texture_compression_astc_ldr");

	if (CheckExtension("GL_ATI_meminfo")) gl.flags |= RFL_ATI_MEM;
	if (CheckExtension("GL_NVX_gpu_memory_info")) gl.flags |= RFL_NV_MEM;

	if (gl_version < 4.f)
	{
#ifdef _WIN32
		if (strstr(gl.vendorstring, "ATI Tech"))
		{
			gl.flags |= RFL_NO_CLIP_PLANES;	// gl_ClipDistance is horribly broken on ATI GL3 drivers for Windows.
		}
#endif
		gl.glslversion = 3.31f;	// Force GLSL down to 3.3.
	}
	else if (gl_version >= 4.5f)
	{
		// Assume that everything works without problems on GL 4.5 drivers where these things are core features.
		gl.flags |= RFL_SHADER_STORAGE_BUFFER | RFL_BUFFER_STORAGE;

		// Mesa implements shader storage only for fragment shaders.
		// Just disable the feature there. The light buffer may just use a uniform buffer without any adverse effects.
		glGetIntegerv(GL_MAX_VERTEX_SHADER_STORAGE_BLOCKS, &v);
		if (v == 0)
			gl.flags &= ~RFL_SHADER_STORAGE_BUFFER;
	}

	// Multi draw indirect on desktop GL: core in 4.3 (base instances in 4.2); the same test draw as on OpenGL ES decides
	gl.multiDrawIndirect = gl.baseInstance = false;
	gl.pMultiDrawArraysIndirect = gl.pMultiDrawElementsIndirect = nullptr;
	if (gl_version >= 4.3f && realglversion >= 4.3 && glMultiDrawArraysIndirect && glMultiDrawElementsIndirect)
	{
		void *arrays = (void *)glMultiDrawArraysIndirect, *elements = (void *)glMultiDrawElementsIndirect;
		const char *failure = HW_TestMultiDrawIndirect(arrays, elements, false);
		gl.multiDrawIndirect = failure == nullptr;
		const char *baseFailure = "-";
		if (gl.multiDrawIndirect)
		{
			baseFailure = HW_TestMultiDrawIndirect(arrays, elements, true);
			gl.baseInstance = baseFailure == nullptr;
			gl.pMultiDrawArraysIndirect = arrays;
			gl.pMultiDrawElementsIndirect = elements;
		}
		Printf("Multi draw indirect (GL 4.3): %s; base instances: %s\n", gl.multiDrawIndirect ? "used" : failure,
			gl.baseInstance ? "used" : baseFailure);
	}



	if (gl_version >= 4.3f || CheckExtension("GL_ARB_invalidate_subdata")) gl.flags |= RFL_INVALIDATE_BUFFER;
	if (gl_version >= 4.3f || CheckExtension("GL_KHR_debug")) gl.flags |= RFL_DEBUG;

	glGetIntegerv(GL_MAX_FRAGMENT_UNIFORM_COMPONENTS, &v);
	gl.maxuniforms = v;
	glGetIntegerv(GL_MAX_UNIFORM_BLOCK_SIZE, &v);
	gl.maxuniformblock = min(65536, v);
	glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &v);
	gl.uniformblockalignment = v;

	glGetIntegerv(GL_MAX_TEXTURE_SIZE, &gl.max_texturesize);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glGetIntegerv(GL_MAX_SAMPLES, &gl.msaaMaxSamples);

	bindless = CheckExtension("GL_ARB_bindless_texture");
}

//==========================================================================
//
//
//
//==========================================================================

void gl_PrintStartupLog()
{
	int v = 0;
	// GL_CONTEXT_PROFILE_MASK and GL_MAX_VARYING_FLOATS do not exist in OpenGL ES.
	if (gl.esversion == 0) glGetIntegerv(GL_CONTEXT_PROFILE_MASK, &v);

	Printf ("GL_VENDOR: %s\n", glGetString(GL_VENDOR));
	Printf ("GL_RENDERER: %s\n", glGetString(GL_RENDERER));
	if (gl.esversion == 0)
		Printf ("GL_VERSION: %s (%s profile)\n", glGetString(GL_VERSION), (v & GL_CONTEXT_CORE_PROFILE_BIT)? "Core" : "Compatibility");
	else
		Printf ("GL_VERSION: %s (used as OpenGL ES 3.0)\n", glGetString(GL_VERSION));
	Printf ("GL_SHADING_LANGUAGE_VERSION: %s\n", glGetString(GL_SHADING_LANGUAGE_VERSION));
	Printf (PRINT_LOG, "GL_EXTENSIONS:");
	for (unsigned i = 0; i < m_Extensions.Size(); i++)
	{
		Printf(PRINT_LOG, " %s", m_Extensions[i].GetChars());
	}

	glGetIntegerv(GL_MAX_TEXTURE_SIZE, &v);
	Printf("\nMax. texture size: %d\n", v);
	glGetIntegerv(GL_MAX_TEXTURE_IMAGE_UNITS, &v);
	Printf ("Max. texture units: %d\n", v);
	if (gl.esversion == 0)
	{
		glGetIntegerv(GL_MAX_VARYING_FLOATS, &v);
		Printf ("Max. varying: %d\n", v);
	}
	else
	{
		glGetIntegerv(0x8DFC /* GL_MAX_VARYING_VECTORS */, &v);
		Printf ("Max. varying vectors: %d\n", v);
	}

	if (gl.flags & RFL_SHADER_STORAGE_BUFFER)
	{
		glGetIntegerv(GL_MAX_COMBINED_SHADER_STORAGE_BLOCKS, &v);
		Printf("Max. combined shader storage blocks: %d\n", v);
		glGetIntegerv(GL_MAX_VERTEX_SHADER_STORAGE_BLOCKS, &v);
		Printf("Max. vertex shader storage blocks: %d\n", v);
	}
	else
	{
		glGetIntegerv(GL_MAX_UNIFORM_BLOCK_SIZE, &v);
		Printf("Max. uniform block size: %d\n", v);
		glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &v);
		Printf("Uniform block alignment: %d\n", v);
		if (CheckExtension("GL_EXT_robustness") || CheckExtension("GL_KHR_robustness"))
		{
			v = 0;
			glGetIntegerv(0x90F3 /* GL_CONTEXT_ROBUST_ACCESS_EXT */, &v);
			Printf("Robust buffer access: %s\n", v ? "yes" : "no");
		}
	}
}

void setGlVersion(double glv)
{
	realglversion = glv;
}

std::pair<double, bool> gl_getInfo()
{
	// gl_ARB_bindless_texture is the closest we can get to determine Vulkan support from OpenGL.
	// This isn't foolproof because Intel doesn't support it but for NVidia and AMD support of this extension means Vulkan support.
	return std::make_pair(realglversion, bindless);
}
