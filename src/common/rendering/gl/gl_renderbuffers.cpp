/*
** gl_renderbuffers.cpp
**
** Postprocessing framework
**
**---------------------------------------------------------------------------
**
** Copyright 2017-2025 GZDoom Maintainers and Contributors
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
** Copyright 2016-2020 Magnus Norddahl
**
** SPDX-License-Identifier: Zlib
**
**---------------------------------------------------------------------------
**
*/

#include "gl_system.h"
#include "v_video.h"
#include "gl_interface.h"
#include "printf.h"
#include "hw_cvars.h"
#include "gl_debug.h"
#include "gl_renderer.h"
#include "hw_passtrace.h"
#include "gl_renderbuffers.h"
#include "gl_postprocessstate.h"
#include "gl_shaderprogram.h"
#include "gl_buffers.h"
#include "hwrenderer/postprocessing/hw_postprocess_cvars.h"
#include "hwrenderer/postprocessing/hw_tilemaps.h"

#include <algorithm>
#include <random>
#include "hw_batching.h"
#include "engineerrors.h"
#ifdef ANDROID
#include "AngleShaderCache.h"	// angle_msrtss_native
#endif

EXTERN_CVAR(Int, gl_debug_level)
CVAR(Int, gl_multisample, 1, CVAR_ARCHIVE|CVAR_GLOBALCONFIG);
// shared with the GLES renderer (gles_renderbuffers.cpp); see UseMSRTT
CVAR(Bool, gl_msaa_angle_rtt, false, CVAR_ARCHIVE|CVAR_GLOBALCONFIG);
// the restart of the scene for its ambient occlusion (FGLRenderBuffers::CanRestartScene); off: the occlusion is blended
// over the scene's own targets, which a tiler loads back for it
CVAR(Bool, gl_scenerestart, true, 0)

namespace OpenGLRenderer
{

//==========================================================================
//
// Initialize render buffers and textures used in rendering passes
//
//==========================================================================

// The G-buffer of the ambient occlusion next to the scene's RGBA8. GLES: two bytes a pixel each instead of four - with the
// depth stencil 12 bytes a sample in tile memory, not 16: larger tiles, fewer of them. The fog's color is only what dark
// corners fade to (RGB565, dithered by the GPU: GL_DITHER), the normals are octahedral (EncodeNormal in main.fp).
static GLuint SceneFogFormat() { return gl.esversion > 0 ? GL_RGB565 : GL_RGBA8; }
static GLuint SceneNormalFormat() { return gl.esversion > 0 ? GL_RG8 : GL_RGB10_A2; }

FGLRenderBuffers::FGLRenderBuffers()
{
	mMaxSamples = gl.msaaMaxSamples;
}

//==========================================================================
//
// MSAA limit of the scene. On GLES it is the one of the tile-based path,
// multisampled render-to-texture: the samples only exist in tile memory and
// are resolved when a tile is written out, so its limit is what the GPU
// renders without extra memory traffic. Without that extension the scene is
// multisampled in renderbuffers that are resolved by a blit; their limit is
// the smallest one of the formats the scene uses (GL_MAX_SAMPLES is only an
// upper bound on GLES 3.0).
//
//==========================================================================

// ANGLE on Vulkan lists EXT_multisampled_render_to_texture even where the Vulkan driver lacks
// VK_EXT_multisampled_render_to_single_sampled, and then emulates it: each render pass resolves the samples
// at its end and, when it starts by loading, first "unresolves" the texture back into a hidden multisampled
// image with a full-screen draw. With the post-process, 2D and capture passes that is several full-screen
// copies a frame - very slow even on a Snapdragon 8 Elite, while the native GLES driver resolves on chip.
// Multisampled renderbuffers resolved by a blit are what ANGLE turns into a render pass resolve attachment,
// so they are used there instead (gl_msaa_angle_rtt 1: its render-to-texture all the same).
// Where ANGLE runs it on the driver's VK_EXT_multisampled_render_to_single_sampled (angle_msrtss_native: Mali's newer
// drivers, the only way ANGLE offers it on ARM; Adreno, where AndroidGraphicsLayer forces it) the samples stay in tile
// memory as on a native driver and a resumed pass reloads the single-sampled texture: render-to-texture there.
static bool UseMSRTT()
{
	if (gl.esversion == 0 || !gl.msrtt) return false;
	if (gl.angle && gl.msaaMaxSamples >= 2 && !gl_msaa_angle_rtt)
	{
#ifdef ANDROID
		if (angle_msrtss_native()) return true;
#endif
		return false;
	}
	return true;
}

// 4x at most, whatever the driver reports: on a tile-based GPU 4 samples per pixel fit the tile memory at
// full tile size, 8x and 16x shrink the tiles and multiply the passes over the screen.
int FGLRenderBuffers::MultisampleLimit()
{
	const int MAX_SAMPLES = 4;
	return std::min(UseMSRTT() ? gl.msrttMaxSamples : gl.msaaMaxSamples, MAX_SAMPLES);
}

const char *FGLRenderBuffers::MultisamplePath()
{
	if (gl.esversion == 0) return "multisampled render buffers";
	if (UseMSRTT() && gl.msrtt == 1 && gl.angle) return "render-to-texture (EXT), resolved in tile memory (ANGLE)";
	if (UseMSRTT() && gl.msrtt == 1) return "render-to-texture (EXT), resolved in tile memory";
	if (UseMSRTT() && gl.msrtt == 2) return "render-to-texture (IMG), resolved in tile memory";
	if (gl.angle && gl.msrtt) return "multisampled renderbuffers, blit resolve (ANGLE: its render-to-texture is emulated)";
	return "multisampled renderbuffers, blit resolve";
}

//==========================================================================
//
// Free render buffer resources
//
//==========================================================================

FGLRenderBuffers::~FGLRenderBuffers()
{
	ClearScene();
	ClearPipeline();
	ClearEyeBuffers();
	ClearShadowMap();
	DeleteTexture(mDitherTexture);
}

void FGLRenderBuffers::ClearScene()
{
	DeleteSceneSet(mOtherScene);
	mOtherSceneData = false;
	mScenePipe = 0;
	mSceneSetsSwapped = false;
	if (mSceneDataFB.handle == mSceneFB.handle) mSceneDataFB.handle = 0;	// render-to-texture: one frame buffer
	DeleteFrameBuffer(mSceneFB);
	DeleteFrameBuffer(mSceneDataFB);
	DeleteFrameBuffer(mSceneFogResolveFB);
	DeleteFrameBuffer(mSceneNormalResolveFB);
	DeleteFrameBuffer(mSceneDepthResolveFB);
	// Every handle is checked by the delete functions, so both sets can be cleared.
	DeleteTexture(mSceneMultisampleTex);
	DeleteTexture(mSceneFogTex);
	DeleteTexture(mSceneNormalTex);
	DeleteTexture(mSceneDepthStencilTex);
	DeleteRenderBuffer(mSceneMultisampleBuf);
	DeleteRenderBuffer(mSceneFogBuf);
	DeleteRenderBuffer(mSceneNormalBuf);
	DeleteRenderBuffer(mSceneDepthStencilBuf);
	mMSAAMode = MSAA_None;
	mResolveSceneData = false;
	mResolveSceneDepth = false;
	mSceneSamples = 0;
	mSceneSharesPipeline = false;
}

void FGLRenderBuffers::ClearPipeline()
{
	ReleasePipelineDepth();
	for (int i = 0; i < NumPipelineTextures; i++)
	{
		DeleteFrameBuffer(mPipelineFB[i]);
		DeleteTexture(mPipelineTexture[i]);
	}
}

void FGLRenderBuffers::ClearEyeBuffers()
{
	for (auto handle : mEyeFBs)
		DeleteFrameBuffer(handle);

	for (auto handle : mEyeTextures)
		DeleteTexture(handle);

	mEyeTextures.Clear();
	mEyeFBs.Clear();
}

void FGLRenderBuffers::DeleteTexture(PPGLTexture &tex)
{
	if (tex.handle != 0)
	{
		if (tex.pooled)
		{
			GLRenderTargetPool::Release(tex);
		}
		else
		{
			GLRenderTargetPool::TrackAllocation(-(int64_t)GLRenderTargetPool::TextureBytes(tex.Width, tex.Height, tex.internalFormat));
			glDeleteTextures(1, &tex.handle);
		}
	}
	tex.handle = 0;
}

void FGLRenderBuffers::DeleteRenderBuffer(PPGLRenderBuffer &buf)
{
	if (buf.handle != 0)
	{
		glDeleteRenderbuffers(1, &buf.handle);
		rtStatsGL.deleted++;
	}
	buf.handle = 0;
}

void FGLRenderBuffers::DeleteFrameBuffer(PPGLFrameBuffer &fb)
{
	if (fb.handle != 0)
		glDeleteFramebuffers(1, &fb.handle);
	fb.handle = 0;
}

//==========================================================================
//
// Makes sure all render buffers have sizes suitable for rending at the
// specified resolution
//
//==========================================================================

void FGLRenderBuffers::Setup(int width, int height, int sceneWidth, int sceneHeight)
{
	if (width <= 0 || height <= 0)
		I_FatalError("Requested invalid render buffer sizes: screen = %dx%d", width, height);

	bool needsSceneTextures = (gl_ssao != 0);
	int samples = V_MultisampleCount(gl_multisample, MultisampleLimit());
	// SSAO needs the G-buffer, which multisampled render-to-texture holds only with its second
	// extension: else those scene buffers are multisampled renderbuffers, limited to what their
	// formats support.
	if (gl.esversion > 0 && needsSceneTextures && !(UseMSRTT() && gl.msrtt == 1 && gl.msrtt2)) samples = V_MultisampleCount(samples, mMaxSamples);

	GLint activeTex;
	GLint textureBinding;
	glGetIntegerv(GL_ACTIVE_TEXTURE, &activeTex);
	glActiveTexture(GL_TEXTURE0);
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &textureBinding);

	const bool resized = width != mWidth || height != mHeight;
	// A texture of the scene's render pass drawn with one count of samples on the tile (render-to-texture: the pipeline
	// texture, the G-buffer's textures) must not be attached with another: under ANGLE (the driver's
	// VK_EXT_multisampled_render_to_single_sampled) that drew garbage over the whole scene after an MSAA change, as in
	// DoomBFA (a05ac1cc) and PREY (7e6e2a4a6). Only the scene was made again for a new count, over the same pipeline
	// texture, and the pool hands a texture out by its size and format. A new count makes the pipeline again too, the
	// pool's free textures given up before, so nothing of the old set comes back.
	const bool samplesChanged = !resized && mWidth > 0 && samples != mSamples && gl.esversion > 0;
	if (resized || samplesChanged)
	{
		// Release the old set before the new one is created (the pool drops textures of the
		// old size right away instead of keeping both sets alive).
		ClearScene();
		if (samplesChanged)
		{
			ClearPipeline();
			GLRenderTargetPool::Trim(true);
		}
		CreatePipeline(width, height);
		GLRenderTargetPool::Trim(true);
	}

	if (resized || mSamples != samples || mSceneUsesTextures != needsSceneTextures)
	{
		if (gl.esversion > 0) CreateSceneES(width, height, samples, needsSceneTextures);
		else CreateScene(width, height, samples, needsSceneTextures);
		if (GLRenderer && this == GLRenderer->mScreenBuffers)
		{
			rtStatsGL.msaaSamples = mSceneSamples;
			rtStatsGL.msaaPath = mMSAAMode == MSAA_RenderToTexture ? MultisamplePath() :
				gl.esversion == 0 ? "multisampled render buffers" :
				mResolveSceneData ? "multisampled renderbuffers, blit resolve (SSAO G-buffer)" : "multisampled renderbuffers, blit resolve";
		}
	}

	mWidth = width;
	mHeight = height;
	mSamples = samples;
	mSceneUsesTextures = needsSceneTextures;
	mSceneWidth = sceneWidth;
	mSceneHeight = sceneHeight;

	glBindTexture(GL_TEXTURE_2D, textureBinding);
	glActiveTexture(activeTex);
	glBindRenderbuffer(GL_RENDERBUFFER, 0);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);

	if (FailedCreate)
	{
		ClearScene();
		ClearPipeline();
		ClearEyeBuffers();
		mWidth = 0;
		mHeight = 0;
		mSamples = 0;
		mSceneWidth = 0;
		mSceneHeight = 0;
		I_FatalError("Unable to create render buffers.");
	}
}

//==========================================================================
//
// Creates the scene buffers
//
//==========================================================================

void FGLRenderBuffers::CreateScene(int width, int height, int samples, bool needsSceneTextures)
{
	ClearScene();
	mSceneSamples = samples > 1 ? samples : 0;

	if (samples > 1)
	{
		if (needsSceneTextures)
		{
			mSceneMultisampleTex = Create2DMultisampleTexture("SceneMultisample", GL_RGBA8, width, height, samples, false);
			mSceneDepthStencilTex = Create2DMultisampleTexture("SceneDepthStencil", GL_DEPTH24_STENCIL8, width, height, samples, false);
			mSceneFogTex = Create2DMultisampleTexture("SceneFog", GL_RGBA8, width, height, samples, false);
			mSceneNormalTex = Create2DMultisampleTexture("SceneNormal", GL_RGBA8, width, height, samples, false);
			mSceneFB = CreateFrameBuffer("SceneFB", mSceneMultisampleTex, {}, {}, mSceneDepthStencilTex, true);
			mSceneDataFB = CreateFrameBuffer("SceneGBufferFB", mSceneMultisampleTex, mSceneFogTex, mSceneNormalTex, mSceneDepthStencilTex, true);
		}
		else
		{
			mSceneMultisampleBuf = CreateRenderBuffer("SceneMultisample", GL_RGBA8, width, height, samples);
			mSceneDepthStencilBuf = CreateRenderBuffer("SceneDepthStencil", GL_DEPTH24_STENCIL8, width, height, samples);
			mSceneFB = CreateFrameBuffer("SceneFB", mSceneMultisampleBuf, mSceneDepthStencilBuf);
			mSceneDataFB = CreateFrameBuffer("SceneGBufferFB", mSceneMultisampleBuf, mSceneDepthStencilBuf);
		}
	}
	else
	{
		if (needsSceneTextures)
		{
			mSceneDepthStencilTex = Create2DTexture("SceneDepthStencil", GL_DEPTH24_STENCIL8, width, height);
			mSceneFogTex = Create2DTexture("SceneFog", SceneFogFormat(), width, height);
			mSceneNormalTex = Create2DTexture("SceneNormal", SceneNormalFormat(), width, height);
			mSceneFB = CreateFrameBuffer("SceneFB", mPipelineTexture[0], {}, {}, mSceneDepthStencilTex, false);
			mSceneDataFB = CreateFrameBuffer("SceneGBufferFB", mPipelineTexture[0], mSceneFogTex, mSceneNormalTex, mSceneDepthStencilTex, false);
		}
		else
		{
			mSceneDepthStencilBuf = CreateRenderBuffer("SceneDepthStencil", GL_DEPTH24_STENCIL8, width, height);
			mSceneFB = CreateFrameBuffer("SceneFB", mPipelineTexture[0], mSceneDepthStencilBuf);
			mSceneDataFB = CreateFrameBuffer("SceneGBufferFB", mPipelineTexture[0], mSceneDepthStencilBuf);
		}
		mSceneSharesPipeline = gl.esversion > 0;
	}
}

//==========================================================================
//
// Creates the buffers needed for post processing steps
//
//==========================================================================

void FGLRenderBuffers::CreatePipeline(int width, int height)
{
	ClearPipeline();
	ClearEyeBuffers();

	mWidth = width;
	mHeight = height;
	// GLES: 2D and the post-process passes never use depth/stencil, only HUD models do (they
	// clear it first): the buffer is created when that happens (EnsurePipelineDepth).
	if (gl.esversion == 0)
		mPipelineDepthStencilBuf = CreateRenderBuffer("PipelineDepthStencil", GL_DEPTH24_STENCIL8, width, height);
	// The second texture is only needed by post-process passes that ping-pong; created on first use.
	CreatePipelineTexture(0);
}

void FGLRenderBuffers::CreatePipelineTexture(int i)
{
	if (mPipelineTexture[i]) return;
	// GLES: the scene and every pipeline stage stay RGBA8 - half the tile store/load traffic of
	// RGBA16F on tile-based GPUs; HDR is kept for the effect textures that need it.
	mPipelineTexture[i] = Create2DTexture("PipelineTexture", gl.esversion > 0 ? GL_RGBA8 : GL_RGBA16F, mWidth, mHeight);
	mPipelineFB[i] = CreateFrameBuffer("PipelineFB", mPipelineTexture[i], mPipelineDepthStencilBuf);
}

//==========================================================================
//
// Creates eye buffers if needed
//
//==========================================================================

void FGLRenderBuffers::CreateEyeBuffers(int eye)
{
	if (mEyeFBs.Size() > unsigned(eye))
		return;

	GLint activeTex, textureBinding, frameBufferBinding;
	glGetIntegerv(GL_ACTIVE_TEXTURE, &activeTex);
	glActiveTexture(GL_TEXTURE0);
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &textureBinding);
	glGetIntegerv(GL_FRAMEBUFFER_BINDING, &frameBufferBinding);

	while (mEyeFBs.Size() <= unsigned(eye))
	{
		PPGLTexture texture = Create2DTexture("EyeTexture", gl.esversion > 0 ? GL_RGBA8 : GL_RGBA16F, mWidth, mHeight);
		mEyeTextures.Push(texture);
		mEyeFBs.Push(CreateFrameBuffer("EyeFB", texture));
	}

	glBindTexture(GL_TEXTURE_2D, textureBinding);
	glActiveTexture(activeTex);
	glBindFramebuffer(GL_FRAMEBUFFER, frameBufferBinding);
}

//==========================================================================
//
// Creates a 2D texture defaulting to linear filtering and clamp to edge
//
//==========================================================================

PPGLTexture FGLRenderBuffers::Create2DTexture(const char *name, GLuint format, int width, int height, const void *data)
{
	PPGLTexture tex;
	tex.Width = width;
	tex.Height = height;

	if (gl.esversion > 0 && !data)
	{
		// GLES 3.0 capability table for render targets: a float format is only used when it
		// is color-renderable on this device, otherwise the closest renderable one.
		switch (format)
		{
		case GL_RGBA16F:	if (!gl.colorbuffer16f) format = GL_RGBA8; break;
		case GL_RG16F:		if (!gl.colorbuffer16f) format = GL_RG8; break;
		case GL_R16F:		if (!gl.colorbuffer16f) format = GL_R8; break;
		case GL_R32F:		if (!gl.colorbuffer32f) format = gl.colorbuffer16f ? GL_R16F : GL_R8; break;
		case GL_RG32F:		if (!gl.colorbuffer32f) format = gl.colorbuffer16f ? GL_RG16F : GL_RG8; break;
		case GL_RGBA32F:	if (!gl.colorbuffer32f) format = gl.colorbuffer16f ? GL_RGBA16F : GL_RGBA8; break;
		case GL_RGBA16:		format = GL_RGBA8; break;	// no 16-bit normalized formats in GLES 3.0
		case GL_R11F_G11F_B10F:	if (!gl.colorbuffer32f) format = gl.colorbuffer16f ? GL_RGBA16F : GL_RGBA8; break;	// renderable with EXT_color_buffer_float
		default: break;
		}
	}
	tex.internalFormat = format;

	if (!data && GLRenderTargetPool::Acquire(tex, width, height, format))
	{
		glBindTexture(GL_TEXTURE_2D, tex.handle);
		const GLint filter = tex.nearestOnly ? GL_NEAREST : GL_LINEAR;
		PPGLTexture::SetState(tex.handle, filter, GL_CLAMP_TO_EDGE);
		return tex;
	}

	glGenTextures(1, &tex.handle);
	PPGLTexture::Forget(tex.handle);
	glBindTexture(GL_TEXTURE_2D, tex.handle);
	FGLDebug::LabelObject(GL_TEXTURE, tex.handle, name);
	tex.pooled = data == nullptr;
	GLRenderTargetPool::TrackAllocation((int64_t)GLRenderTargetPool::TextureBytes(width, height, format));
	rtStatsGL.created++;

	GLenum dataformat = 0, datatype = 0;
	switch (format)
	{
	case GL_RGBA8:				dataformat = GL_RGBA; datatype = GL_UNSIGNED_BYTE; break;
	case GL_RG8:				dataformat = GL_RG; datatype = GL_UNSIGNED_BYTE; break;
	case GL_RGB565:				dataformat = GL_RGB; datatype = GL_UNSIGNED_SHORT_5_6_5; break;
	case GL_R8:					dataformat = GL_RED; datatype = GL_UNSIGNED_BYTE; break;
	case GL_RGBA16:				dataformat = GL_RGBA; datatype = GL_UNSIGNED_SHORT; break;
	case GL_RGBA16F:			dataformat = GL_RGBA; datatype = GL_FLOAT; break;
	case GL_RGBA32F:			dataformat = GL_RGBA; datatype = GL_FLOAT; break;
	case GL_RGBA16_SNORM:		dataformat = GL_RGBA; datatype = GL_SHORT; break;
	case GL_R32F:				dataformat = GL_RED; datatype = GL_FLOAT; break;
	case GL_R16F:				dataformat = GL_RED; datatype = GL_FLOAT; break;
	case GL_RG32F:				dataformat = GL_RG; datatype = GL_FLOAT; break;
	case GL_RG16F:				dataformat = GL_RG; datatype = GL_FLOAT; break;
	case GL_RGB10_A2:			dataformat = GL_RGBA; datatype = GL_UNSIGNED_INT_2_10_10_10_REV; break;
	case GL_R11F_G11F_B10F:		dataformat = GL_RGB; datatype = GL_FLOAT; break;
	case GL_DEPTH_COMPONENT24:	dataformat = GL_DEPTH_COMPONENT; datatype = gl.esversion > 0 ? GL_UNSIGNED_INT : GL_FLOAT; break;	// GLES: only UNSIGNED_INT is valid
	case GL_STENCIL_INDEX8:		dataformat = GL_STENCIL_INDEX; datatype = GL_INT; break;
	case GL_DEPTH24_STENCIL8:	dataformat = GL_DEPTH_STENCIL; datatype = GL_UNSIGNED_INT_24_8; break;
	default: I_FatalError("Unknown format passed to FGLRenderBuffers.Create2DTexture");
	}

#ifdef ANDROID
	// GLES has no GL_RGBA16_SNORM: use GL_RGBA8_SNORM (SSAO random texture). Every one of the
	// 4 * width * height components is converted, into a copy (the source belongs to the caller).
	TArray<int8_t> snorm8;
	if (format == GL_RGBA16_SNORM)
	{
		format = GL_RGBA8_SNORM;
		dataformat = GL_RGBA;
		datatype = GL_BYTE;
		if (data)
		{
			const size_t n = size_t(width) * size_t(height) * 4;
			snorm8.Resize((unsigned)n);
			for (size_t i = 0; i < n; i++)
				snorm8[(unsigned)i] = int8_t(((const int16_t*)data)[i] / 256);
			data = snorm8.Data();
		}
	}
#endif

	// Depth formats (GLES 3.0) and 32-bit float formats without OES_texture_float_linear are not
	// filterable: with linear filtering the texture would be incomplete and sample as black.
	// (This used to be done for every render texture on Android, which also took linear
	// filtering away from bloom, scaling and the other post-process passes.)
	bool depthFormat = format == GL_DEPTH24_STENCIL8 || format == GL_DEPTH_COMPONENT24 || format == GL_STENCIL_INDEX8;
	bool float32 = format == GL_R32F || format == GL_RG32F || format == GL_RGBA32F;
	tex.nearestOnly = (depthFormat && gl.esversion > 0) || (float32 && !gl.floatlinear);
	const GLint filter = tex.nearestOnly ? GL_NEAREST : GL_LINEAR;

	if (data == nullptr && gl.esversion > 0 && glTexStorage2D != nullptr)
	{
		// OpenGL ES: storage of its own right away (immutable). ANGLE creates the image of a texture
		// made by glTexImage2D only when the texture is first used - until then every copy into it
		// (glCopyTexSubImage2D) is kept as a staged update holding a temporary image of its own. The
		// custom post-process shaders' last input got a full screen copied into it every frame, and
		// nothing may ever sample it: GPU memory grew by the screen size a frame until the process
		// was killed. Render targets are never respecified (the pool hands one out only for the
		// same size and format), so immutable storage fits them.
		glTexStorage2D(GL_TEXTURE_2D, 1, format, width, height);
	}
	else
	{
		glTexImage2D(GL_TEXTURE_2D, 0, format, width, height, 0, dataformat, datatype, data);
	}
	PPGLTexture::SetState(tex.handle, filter, GL_CLAMP_TO_EDGE);
	return tex;
}

PPGLTexture FGLRenderBuffers::Create2DMultisampleTexture(const char *name, GLuint format, int width, int height, int samples, bool fixedSampleLocations)
{
	PPGLTexture tex;
	tex.Width = width;
	tex.Height = height;
	glGenTextures(1, &tex.handle);
	glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, tex.handle);
	FGLDebug::LabelObject(GL_TEXTURE, tex.handle, name);
	glTexImage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, samples, format, width, height, fixedSampleLocations);
	glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, 0);
	return tex;
}

//==========================================================================
//
// Creates a render buffer
//
//==========================================================================

PPGLRenderBuffer FGLRenderBuffers::CreateRenderBuffer(const char *name, GLuint format, int width, int height)
{
	PPGLRenderBuffer buf;
	glGenRenderbuffers(1, &buf.handle);
	glBindRenderbuffer(GL_RENDERBUFFER, buf.handle);
	FGLDebug::LabelObject(GL_RENDERBUFFER, buf.handle, name);
	glRenderbufferStorage(GL_RENDERBUFFER, format, width, height);
	rtStatsGL.created++;
	return buf;
}

PPGLRenderBuffer FGLRenderBuffers::CreateRenderBuffer(const char *name, GLuint format, int width, int height, int samples)
{
	if (samples <= 1)
		return CreateRenderBuffer(name, format, width, height);

	PPGLRenderBuffer buf;
	glGenRenderbuffers(1, &buf.handle);
	glBindRenderbuffer(GL_RENDERBUFFER, buf.handle);
	FGLDebug::LabelObject(GL_RENDERBUFFER, buf.handle, name);
	glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, format, width, height);
	rtStatsGL.created++;
	return buf;
}

// Renderbuffer for an EXT/IMG multisampled-render-to-texture frame buffer: it must come from
// the extension's own entry point to be compatible with the implicitly resolved color texture.
PPGLRenderBuffer FGLRenderBuffers::CreateRenderBufferRTT(const char *name, GLuint format, int width, int height, int samples)
{
	typedef void (APIENTRY *RBSMS)(GLenum, GLsizei, GLenum, GLsizei, GLsizei);
	PPGLRenderBuffer buf;
	glGenRenderbuffers(1, &buf.handle);
	glBindRenderbuffer(GL_RENDERBUFFER, buf.handle);
	FGLDebug::LabelObject(GL_RENDERBUFFER, buf.handle, name);
	((RBSMS)gl.pRenderbufferStorageMultisampleRTT)(GL_RENDERBUFFER, samples, format, width, height);
	rtStatsGL.created++;
	return buf;
}

PPGLFrameBuffer FGLRenderBuffers::CreateFrameBufferRTT(const char *name, PPGLTexture colorbuffer, PPGLRenderBuffer depthstencil, int samples)
{
	typedef void (APIENTRY *FT2DMS)(GLenum, GLenum, GLenum, GLuint, GLint, GLsizei);
	PPGLFrameBuffer fb;
	glGenFramebuffers(1, &fb.handle);
	glBindFramebuffer(GL_FRAMEBUFFER, fb.handle);
	FGLDebug::LabelObject(GL_FRAMEBUFFER, fb.handle, name);
	((FT2DMS)gl.pFramebufferTexture2DMultisample)(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, colorbuffer.handle, 0, samples);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depthstencil.handle);
	if (CheckFrameBufferCompleteness())
		ClearFrameBuffer(true, true);
	else
	{
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		glDeleteFramebuffers(1, &fb.handle);
		fb.handle = 0;
	}
	return fb;
}

// EXT_multisampled_render_to_texture2: every attachment a texture of its own, its samples only in tile memory (the depth
// stencil in the renderbuffer, if there is one: gl.msrttDepthLost)
PPGLFrameBuffer FGLRenderBuffers::CreateFrameBufferRTT(const char *name, PPGLTexture colorbuffer0, PPGLTexture colorbuffer1, PPGLTexture colorbuffer2, PPGLTexture depthstencil, PPGLRenderBuffer depthstencilBuf, int samples)
{
	typedef void (APIENTRY *FT2DMS)(GLenum, GLenum, GLenum, GLuint, GLint, GLsizei);
	auto attach = (FT2DMS)gl.pFramebufferTexture2DMultisample;
	PPGLFrameBuffer fb;
	glGenFramebuffers(1, &fb.handle);
	glBindFramebuffer(GL_FRAMEBUFFER, fb.handle);
	FGLDebug::LabelObject(GL_FRAMEBUFFER, fb.handle, name);
	attach(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, colorbuffer0.handle, 0, samples);
	if (colorbuffer1.handle != 0)
		attach(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, colorbuffer1.handle, 0, samples);
	if (colorbuffer2.handle != 0)
		attach(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT2, GL_TEXTURE_2D, colorbuffer2.handle, 0, samples);
	if (depthstencilBuf.handle != 0)
		glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depthstencilBuf.handle);
	else
		attach(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, depthstencil.handle, 0, samples);
	if (colorbuffer1.handle != 0)
	{
		static const GLenum buffers[] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2 };
		glDrawBuffers(colorbuffer2.handle != 0 ? 3 : 2, buffers);
	}
	if (CheckFrameBufferCompleteness())
		ClearFrameBuffer(true, true);
	else
	{
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		glDeleteFramebuffers(1, &fb.handle);
		fb.handle = 0;
	}
	return fb;
}

PPGLFrameBuffer FGLRenderBuffers::CreateFrameBuffer(const char *name, PPGLRenderBuffer color0, PPGLRenderBuffer color1, PPGLRenderBuffer color2, PPGLRenderBuffer depthstencil)
{
	PPGLFrameBuffer fb;
	glGenFramebuffers(1, &fb.handle);
	glBindFramebuffer(GL_FRAMEBUFFER, fb.handle);
	FGLDebug::LabelObject(GL_FRAMEBUFFER, fb.handle, name);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, color0.handle);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_RENDERBUFFER, color1.handle);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT2, GL_RENDERBUFFER, color2.handle);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depthstencil.handle);
	if (CheckFrameBufferCompleteness())
		ClearFrameBuffer(true, true);
	return fb;
}

PPGLFrameBuffer FGLRenderBuffers::CreateDepthFrameBuffer(const char *name, PPGLTexture depthstencil)
{
	PPGLFrameBuffer fb;
	glGenFramebuffers(1, &fb.handle);
	glBindFramebuffer(GL_FRAMEBUFFER, fb.handle);
	FGLDebug::LabelObject(GL_FRAMEBUFFER, fb.handle, name);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, depthstencil.handle, 0);
	GLenum none = GL_NONE;
	glDrawBuffers(1, &none);
	glReadBuffer(GL_NONE);
	CheckFrameBufferCompleteness();
	return fb;
}

//==========================================================================
//
// Creates a frame buffer
//
//==========================================================================

PPGLFrameBuffer FGLRenderBuffers::CreateFrameBuffer(const char *name, PPGLTexture colorbuffer)
{
	PPGLFrameBuffer fb;
	glGenFramebuffers(1, &fb.handle);
	glBindFramebuffer(GL_FRAMEBUFFER, fb.handle);
	FGLDebug::LabelObject(GL_FRAMEBUFFER, fb.handle, name);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, colorbuffer.handle, 0);
	if (CheckFrameBufferCompleteness())
		ClearFrameBuffer(false, false);
	return fb;
}

PPGLFrameBuffer FGLRenderBuffers::CreateFrameBuffer(const char *name, PPGLTexture colorbuffer, PPGLRenderBuffer depthstencil)
{
	PPGLFrameBuffer fb;
	glGenFramebuffers(1, &fb.handle);
	glBindFramebuffer(GL_FRAMEBUFFER, fb.handle);
	FGLDebug::LabelObject(GL_FRAMEBUFFER, fb.handle, name);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, colorbuffer.handle, 0);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depthstencil.handle);
	if (CheckFrameBufferCompleteness())
		ClearFrameBuffer(true, true);
	return fb;
}

PPGLFrameBuffer FGLRenderBuffers::CreateFrameBuffer(const char *name, PPGLRenderBuffer colorbuffer, PPGLRenderBuffer depthstencil)
{
	PPGLFrameBuffer fb;
	glGenFramebuffers(1, &fb.handle);
	glBindFramebuffer(GL_FRAMEBUFFER, fb.handle);
	FGLDebug::LabelObject(GL_FRAMEBUFFER, fb.handle, name);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, colorbuffer.handle);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depthstencil.handle);
	if (CheckFrameBufferCompleteness())
		ClearFrameBuffer(true, true);
	return fb;
}

PPGLFrameBuffer FGLRenderBuffers::CreateFrameBuffer(const char *name, PPGLTexture colorbuffer0, PPGLTexture colorbuffer1, PPGLTexture colorbuffer2, PPGLTexture depthstencil, bool multisample)
{
	PPGLFrameBuffer fb;
	glGenFramebuffers(1, &fb.handle);
	glBindFramebuffer(GL_FRAMEBUFFER, fb.handle);
	FGLDebug::LabelObject(GL_FRAMEBUFFER, fb.handle, name);
	if (multisample)
	{
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D_MULTISAMPLE, colorbuffer0.handle, 0);
		if (colorbuffer1.handle != 0)
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D_MULTISAMPLE, colorbuffer1.handle, 0);
		if (colorbuffer2.handle != 0)
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT2, GL_TEXTURE_2D_MULTISAMPLE, colorbuffer2.handle, 0);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D_MULTISAMPLE, depthstencil.handle, 0);
	}
	else
	{
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, colorbuffer0.handle, 0);
		if (colorbuffer1.handle != 0)
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, colorbuffer1.handle, 0);
		if (colorbuffer2.handle != 0)
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT2, GL_TEXTURE_2D, colorbuffer2.handle, 0);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, depthstencil.handle, 0);
	}
	if (CheckFrameBufferCompleteness())
		ClearFrameBuffer(true, true);
	return fb;
}

//==========================================================================
//
// Verifies that the frame buffer setup is valid
//
//==========================================================================

bool FGLRenderBuffers::CheckFrameBufferCompleteness()
{
	GLenum result = glCheckFramebufferStatus(GL_FRAMEBUFFER);
	if (result == GL_FRAMEBUFFER_COMPLETE)
		return true;

	if (gl_debug_level > 0)
	{
		FString error = "glCheckFramebufferStatus failed: ";
		switch (result)
		{
		default: error.AppendFormat("error code %d", (int)result); break;
		case GL_FRAMEBUFFER_UNDEFINED: error << "GL_FRAMEBUFFER_UNDEFINED"; break;
		case GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT: error << "GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT"; break;
		case GL_FRAMEBUFFER_INCOMPLETE_MISSING_ATTACHMENT: error << "GL_FRAMEBUFFER_INCOMPLETE_MISSING_ATTACHMENT"; break;
		case GL_FRAMEBUFFER_INCOMPLETE_DRAW_BUFFER: error << "GL_FRAMEBUFFER_INCOMPLETE_DRAW_BUFFER"; break;
		case GL_FRAMEBUFFER_INCOMPLETE_READ_BUFFER: error << "GL_FRAMEBUFFER_INCOMPLETE_READ_BUFFER"; break;
		case GL_FRAMEBUFFER_UNSUPPORTED: error << "GL_FRAMEBUFFER_UNSUPPORTED"; break;
		case GL_FRAMEBUFFER_INCOMPLETE_MULTISAMPLE: error << "GL_FRAMEBUFFER_INCOMPLETE_MULTISAMPLE"; break;
		case GL_FRAMEBUFFER_INCOMPLETE_LAYER_TARGETS: error << "GL_FRAMEBUFFER_INCOMPLETE_LAYER_TARGETS"; break;
		}
		Printf("%s\n", error.GetChars());
	}

	return false;
}

//==========================================================================
//
// Clear frame buffer to make sure it never contains uninitialized data
//
//==========================================================================

void FGLRenderBuffers::ClearFrameBuffer(bool stencil, bool depth)
{
	GLboolean scissorEnabled;
	GLint stencilValue;
	GLdouble depthValue;
	glGetBooleanv(GL_SCISSOR_TEST, &scissorEnabled);
	glGetIntegerv(GL_STENCIL_CLEAR_VALUE, &stencilValue);
#ifdef ANDROID
	GLfloat t;
	glGetFloatv(GL_DEPTH_CLEAR_VALUE, &t);
	depthValue = t;
#else
	glGetDoublev(GL_DEPTH_CLEAR_VALUE, &depthValue);
#endif
	glDisable(GL_SCISSOR_TEST);
	glClearColor(0.0, 0.0, 0.0, 0.0);
	glClearDepth(0.0);
	glClearStencil(0);
	GLenum flags = GL_COLOR_BUFFER_BIT;
	if (stencil)
		flags |= GL_STENCIL_BUFFER_BIT;
	if (depth)
		flags |= GL_DEPTH_BUFFER_BIT;
	glClear(flags);
	glClearStencil(stencilValue);
	glClearDepth(depthValue);
	if (scissorEnabled)
		glEnable(GL_SCISSOR_TEST);
}

//==========================================================================
//
// Resolves the multisample frame buffer by copying it to the first pipeline texture
//
//==========================================================================

void FGLRenderBuffers::BlitSceneToTexture()
{
	mImagePassOpen = true;	// a window frame: the window's pass
	if (mWindowFrame) return;	// the scene is in the window: the pipeline keeps its last image
	mCurrentPipelineTexture = mScenePipe;

	if (mSceneSamples <= 1 || mMSAAMode == MSAA_RenderToTexture)
	{
		// the scene's pass goes on in the image (BindCurrentFB), unless it ended in the G-buffer's frame buffer
		mImagePassOpen = mSceneSharesPipeline && !mSceneBoundData;
		// The scene depth is not read after the scene pass (single-sampled: the pipeline continues
		// on its own depth buffer; render-to-texture: the color was resolved inline and the
		// multisampled depth is undefined anyway). Don't let a tiler write it back.
		// The scene frame buffer stays bound: without MSAA the HUD and 2D continue in the same
		// render pass (BindCurrentFB), binding another frame buffer here would end it.
		if ((gl.flags & RFL_INVALIDATE_BUFFER) && mSceneFB)
		{
			if (mSceneBoundData && mSceneDataFB && mSceneDataFB.handle != mSceneFB.handle)
			{
				// the scene ended in the G-buffer (a portal after the last occlusion): its fog, normals and depth stencil
				// are read no more, its pass would write them out as the frame buffer changes
				glBindFramebuffer(GL_FRAMEBUFFER, mSceneDataFB.handle);
				static const GLenum data[] = { GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2, GL_DEPTH_STENCIL_ATTACHMENT };
				glInvalidateFramebuffer(GL_FRAMEBUFFER, 3, data);
			}
			glBindFramebuffer(GL_FRAMEBUFFER, mSceneFB.handle);
			GLenum attachments[1] = { GL_DEPTH_STENCIL_ATTACHMENT };
			glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, attachments);
		}
		return;
	}

	rtStatsGL.resolves++;
	mImagePassOpen = false;	// the image comes from a blit
	glBindFramebuffer(GL_READ_FRAMEBUFFER, mSceneFB.handle);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, mPipelineFB[mCurrentPipelineTexture].handle);
	glBlitFramebuffer(0, 0, mWidth, mHeight, 0, 0, mWidth, mHeight, GL_COLOR_BUFFER_BIT, GL_NEAREST);

	if ((gl.flags & RFL_INVALIDATE_BUFFER) != 0)
	{
		GLenum attachments[2] = { GL_COLOR_ATTACHMENT0, GL_DEPTH_STENCIL_ATTACHMENT };
		glInvalidateFramebuffer(GL_READ_FRAMEBUFFER, 2, attachments);
	}

	glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
}

//==========================================================================
//
// GLES 3.0 MSAA with SSAO: there are no multisample textures, so the
// multisampled G-buffer (color, fog, normal, depth renderbuffers) is resolved
// attachment by attachment into single-sampled textures for the SSAO passes.
// Render-to-texture MSAA with its depth stencil in a renderbuffer
// (gl.msrttDepthLost): that one alone, the colors are resolved on the tile.
//
//==========================================================================

void FGLRenderBuffers::ResolveSceneData(bool stencil)
{
	if (!mResolveSceneData && !mResolveSceneDepth) return;
	rtStatsGL.resolves++;

	glBindFramebuffer(GL_READ_FRAMEBUFFER, mSceneDataFB.handle);
	if (mResolveSceneData)
	{
		struct { GLenum attachment; GLuint target; } colors[] = {
			{ GL_COLOR_ATTACHMENT0, mPipelineFB[mScenePipe].handle },
			{ GL_COLOR_ATTACHMENT1, mSceneFogResolveFB.handle },
			{ GL_COLOR_ATTACHMENT2, mSceneNormalResolveFB.handle } };
		for (auto &c : colors)
		{
			glReadBuffer(c.attachment);
			glBindFramebuffer(GL_DRAW_FRAMEBUFFER, c.target);
			glBlitFramebuffer(0, 0, mWidth, mHeight, 0, 0, mWidth, mHeight, GL_COLOR_BUFFER_BIT, GL_NEAREST);
		}
		glReadBuffer(GL_COLOR_ATTACHMENT0);
	}
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, mSceneDepthResolveFB.handle);
	// (the stencil of a portal's scene for its restart: EndSceneRestart)
	glBlitFramebuffer(0, 0, mWidth, mHeight, 0, 0, mWidth, mHeight, stencil ? GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT : GL_DEPTH_BUFFER_BIT, GL_NEAREST);

	glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
}

void FGLRenderBuffers::EnsurePipelineDepth()
{
	if (gl.esversion == 0 || mWidth <= 0) return;	// desktop GL: made with the pipeline
	GLint fb = 0;
	glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fb);
	bool pipelineBound = false;
	for (auto &pfb : mPipelineFB)
		if (pfb && (GLint)pfb.handle == fb) pipelineBound = true;
	if (!pipelineBound) return;	// the scene frame buffer has its own

	mPipelineDepthLastUse = GLRenderTargetPool::Frame();
	if (mPipelineDepthStencilBuf) return;

	GLint rb = 0;
	glGetIntegerv(GL_RENDERBUFFER_BINDING, &rb);
	mPipelineDepthStencilBuf.handle = GLRenderTargetPool::AcquireRenderbuffer(GL_DEPTH24_STENCIL8, mWidth, mHeight);
	mPipelineDepthPooled = true;
	mPipelineDepthWidth = mWidth;
	mPipelineDepthHeight = mHeight;
	for (auto &pfb : mPipelineFB)
	{
		if (!pfb) continue;
		glBindFramebuffer(GL_FRAMEBUFFER, pfb.handle);
		glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, mPipelineDepthStencilBuf.handle);
	}
	glBindFramebuffer(GL_FRAMEBUFFER, fb);
	glBindRenderbuffer(GL_RENDERBUFFER, rb);

	// Defined contents from the start (the stencil test may be turned on before anything clears it, and a
	// buffer from the pool holds what it had): the whole buffer, whatever the write masks and scissor are,
	// which are left as they were.
	GLboolean depthMask = GL_TRUE;
	GLint stencilMask = 0xff;
	const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
	glGetBooleanv(GL_DEPTH_WRITEMASK, &depthMask);
	glGetIntegerv(GL_STENCIL_WRITEMASK, &stencilMask);
	glDepthMask(GL_TRUE);
	glStencilMask(0xff);
	if (scissor) glDisable(GL_SCISSOR_TEST);
	glClearDepth(1);
	glClearStencil(0);
	glClear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
	if (scissor) glEnable(GL_SCISSOR_TEST);
	glStencilMask((GLuint)stencilMask);
	glDepthMask(depthMask);
}

// Detaches the pipeline depth/stencil buffer from the pipeline frame buffers and frees it: back to the
// render target pool if it came from there (GLES), deleted otherwise (desktop GL).
void FGLRenderBuffers::ReleasePipelineDepth()
{
	if (!mPipelineDepthStencilBuf) return;
	if (!mPipelineDepthPooled)
	{
		DeleteRenderBuffer(mPipelineDepthStencilBuf);
		return;
	}
	GLint fb = 0;
	glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fb);
	for (auto &pfb : mPipelineFB)
	{
		if (!pfb) continue;
		glBindFramebuffer(GL_FRAMEBUFFER, pfb.handle);
		glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, 0);
	}
	glBindFramebuffer(GL_FRAMEBUFFER, fb);
	GLRenderTargetPool::ReleaseRenderbuffer(mPipelineDepthStencilBuf.handle, GL_DEPTH24_STENCIL8, mPipelineDepthWidth, mPipelineDepthHeight);
	mPipelineDepthStencilBuf.handle = 0;
	mPipelineDepthPooled = false;
}

void FGLRenderBuffers::InvalidatePipelineDepth()
{
	if (!(gl.flags & RFL_INVALIDATE_BUFFER) || !mPipelineDepthStencilBuf.handle) return;
	GLint fb = 0;
	glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fb);
	GLenum attachments[1] = { GL_DEPTH_STENCIL_ATTACHMENT };
	for (auto &pfb : mPipelineFB)
	{
		if (!pfb) continue;
		glBindFramebuffer(GL_FRAMEBUFFER, pfb.handle);
		glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, attachments);
	}
	glBindFramebuffer(GL_FRAMEBUFFER, fb);
}

//==========================================================================
//
// Eye textures and their frame buffers
//
//==========================================================================

void FGLRenderBuffers::BlitToEyeTexture(int eye, bool allowInvalidate)
{
	CreateEyeBuffers(eye);

	glBindFramebuffer(GL_READ_FRAMEBUFFER, mPipelineFB[mCurrentPipelineTexture].handle);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, mEyeFBs[eye].handle);
	glBlitFramebuffer(0, 0, mWidth, mHeight, 0, 0, mWidth, mHeight, GL_COLOR_BUFFER_BIT, GL_NEAREST);

	if ((gl.flags & RFL_INVALIDATE_BUFFER) != 0 && allowInvalidate)
	{
		GLenum attachments[2] = { GL_COLOR_ATTACHMENT0, GL_DEPTH_STENCIL_ATTACHMENT };
		glInvalidateFramebuffer(GL_READ_FRAMEBUFFER, 2, attachments);
	}

	glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
}

void FGLRenderBuffers::BlitFromEyeTexture(int eye)
{
	if (mEyeFBs.Size() <= unsigned(eye)) return;

	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, mPipelineFB[mCurrentPipelineTexture].handle);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, mEyeFBs[eye].handle);
	glBlitFramebuffer(0, 0, mWidth, mHeight, 0, 0, mWidth, mHeight, GL_COLOR_BUFFER_BIT, GL_NEAREST);

	if ((gl.flags & RFL_INVALIDATE_BUFFER) != 0)
	{
		GLenum attachments[2] = { GL_COLOR_ATTACHMENT0, GL_DEPTH_STENCIL_ATTACHMENT };
		glInvalidateFramebuffer(GL_READ_FRAMEBUFFER, 2, attachments);
	}

	glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
}

void FGLRenderBuffers::BindEyeTexture(int eye, int texunit)
{
	CreateEyeBuffers(eye);
	glActiveTexture(GL_TEXTURE0 + texunit);
	glBindTexture(GL_TEXTURE_2D, mEyeTextures[eye].handle);
}

void FGLRenderBuffers::BindDitherTexture(int texunit)
{
	if (!mDitherTexture)
	{
		static const float data[64] =
		{
			 .0078125, .2578125, .1328125, .3828125, .0234375, .2734375, .1484375, .3984375,
			 .7578125, .5078125, .8828125, .6328125, .7734375, .5234375, .8984375, .6484375,
			 .0703125, .3203125, .1953125, .4453125, .0859375, .3359375, .2109375, .4609375,
			 .8203125, .5703125, .9453125, .6953125, .8359375, .5859375, .9609375, .7109375,
			 .0390625, .2890625, .1640625, .4140625, .0546875, .3046875, .1796875, .4296875,
			 .7890625, .5390625, .9140625, .6640625, .8046875, .5546875, .9296875, .6796875,
			 .1015625, .3515625, .2265625, .4765625, .1171875, .3671875, .2421875, .4921875,
			 .8515625, .6015625, .9765625, .7265625, .8671875, .6171875, .9921875, .7421875,
		};

		glActiveTexture(GL_TEXTURE0 + texunit);
		mDitherTexture = Create2DTexture("DitherTexture", GL_R32F, 8, 8, data);
	}
	mDitherTexture.Bind(1, GL_NEAREST, GL_REPEAT);
}

//==========================================================================
//
// Shadow map texture and frame buffers
//
//==========================================================================

void FGLRenderBuffers::BindShadowMapFB()
{
	CreateShadowMap();
	glBindFramebuffer(GL_FRAMEBUFFER, mShadowMapFB.handle);
}

void FGLRenderBuffers::BindShadowMapTexture(int texunit)
{
	CreateShadowMap();
	glActiveTexture(GL_TEXTURE0 + texunit);
	glBindTexture(GL_TEXTURE_2D, mShadowMapTexture.handle);
}

void FGLRenderBuffers::ClearShadowMap()
{
	DeleteFrameBuffer(mShadowMapFB);
	DeleteTexture(mShadowMapTexture);
	mCurrentShadowMapSize = 0;
}

void FGLRenderBuffers::CreateShadowMap()
{
	if (mShadowMapTexture.handle != 0 && gl_shadowmap_quality == mCurrentShadowMapSize)
		return;

	ClearShadowMap();

	GLint activeTex, textureBinding, frameBufferBinding;
	glGetIntegerv(GL_ACTIVE_TEXTURE, &activeTex);
	glActiveTexture(GL_TEXTURE0);
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &textureBinding);
	glGetIntegerv(GL_FRAMEBUFFER_BINDING, &frameBufferBinding);

	mShadowMapTexture = Create2DTexture("ShadowMap", GL_R32F, gl_shadowmap_quality, 1024);
	PPGLTexture::SetState(mShadowMapTexture.handle, GL_NEAREST, GL_CLAMP_TO_EDGE);

	mShadowMapFB = CreateFrameBuffer("ShadowMapFB", mShadowMapTexture);

	glBindTexture(GL_TEXTURE_2D, textureBinding);
	glActiveTexture(activeTex);
	glBindFramebuffer(GL_FRAMEBUFFER, frameBufferBinding);

	mCurrentShadowMapSize = gl_shadowmap_quality;
}

//==========================================================================
//
// Makes the scene frame buffer active (multisample, depth, stecil, etc.)
//
//==========================================================================

void FGLRenderBuffers::BindSceneFB(bool sceneData)
{
	rtStatsGL.fboBinds++;
	if (mWindowFrame)
	{
		BindWindow();	// (no SSAO in a window frame: no scene data)
		return;
	}
	mSceneBoundData = sceneData;
	glBindFramebuffer(GL_FRAMEBUFFER, sceneData ? mSceneDataFB.handle : mSceneFB.handle);
}

//==========================================================================
//
// The restart of the scene for its ambient occlusion (see CanRestartScene)
//
//==========================================================================

namespace
{
	// raw ESSL programs drawn into the scene's new targets after the occlusion's combine, in the same render pass
	struct RestartProgram
	{
		GLuint handle = 0;
		bool failed = false;
		GLint bit = -1;
	};
	RestartProgram RestartCopy[2];	// [sceneData]: the old targets' contents outside the scene's view
	RestartProgram RestartStencil;	// one bit of the old stencil

	// (OpenGL ES 3.1 for the stencil texturing: every shader of a program has the same version)
	const char *const RestartVertex = "#version 310 es\nin vec4 PositionInProjection;\nvoid main() { gl_Position = PositionInProjection; }\n";

	bool BuildRestartProgram(RestartProgram &program, const char *fragment, const char *const *samplers, int numSamplers)
	{
		if (program.handle != 0) return true;
		if (program.failed) return false;
		const char *sources[2] = { RestartVertex, fragment };
		const GLenum types[2] = { GL_VERTEX_SHADER, GL_FRAGMENT_SHADER };
		GLuint built = glCreateProgram();
		bool ok = built != 0;
		char log[512] = {};
		for (int i = 0; i < 2 && ok; i++)
		{
			GLuint shader = glCreateShader(types[i]);
			glShaderSource(shader, 1, &sources[i], nullptr);
			glCompileShader(shader);
			GLint status = 0;
			glGetShaderiv(shader, GL_COMPILE_STATUS, &status);
			if (status) glAttachShader(built, shader);
			else
			{
				glGetShaderInfoLog(shader, sizeof(log) - 1, nullptr, log);
				ok = false;
			}
			glDeleteShader(shader);
		}
		if (ok)
		{
			glBindAttribLocation(built, VATTR_VERTEX, "PositionInProjection");
			glLinkProgram(built);
			GLint status = 0;
			glGetProgramiv(built, GL_LINK_STATUS, &status);
			ok = status != 0;
			if (!ok) glGetProgramInfoLog(built, sizeof(log) - 1, nullptr, log);
		}
		if (!ok)
		{
			Printf("A program of the scene's restart did not build: the ambient occlusion is blended over the scene\n%s\n", log);
			if (built != 0) glDeleteProgram(built);
			program.failed = true;
			return false;
		}
		program.handle = built;
		glUseProgram(built);
		for (int i = 0; i < numSamplers; i++)
		{
			const GLint location = glGetUniformLocation(built, samplers[i]);
			if (location >= 0) glUniform1i(location, i);
		}
		program.bit = glGetUniformLocation(built, "Bit");
		return true;
	}

	bool UseRestartCopy(bool sceneData)
	{
		RestartProgram &program = RestartCopy[sceneData ? 1 : 0];
		if (program.handle != 0)
		{
			glUseProgram(program.handle);
			return true;
		}
		if (program.failed) return false;
		static const char *const samplers[] = { "SceneColor", "SceneDepth", "SceneFog", "SceneNormal" };
		FString fragment = "#version 310 es\n";
		if (sceneData) fragment << "#define SCENEDATA\n";
		fragment <<
			"precision highp float;\nprecision highp int;\nprecision highp sampler2D;\n"
			"uniform sampler2D SceneColor;\nuniform sampler2D SceneDepth;\n"
			"layout(location = 0) out vec4 FragColor;\n"
			"#ifdef SCENEDATA\n"
			"uniform sampler2D SceneFog;\nuniform sampler2D SceneNormal;\n"
			"layout(location = 1) out vec4 FragFog;\nlayout(location = 2) out vec4 FragNormal;\n"
			"#endif\n"
			"void main()\n{\n"
			"	ivec2 p = ivec2(gl_FragCoord.xy);\n"
			"	FragColor = texelFetch(SceneColor, p, 0);\n"
			"	gl_FragDepth = texelFetch(SceneDepth, p, 0).x;\n"
			"#ifdef SCENEDATA\n"
			"	FragFog = texelFetch(SceneFog, p, 0);\n"
			"	FragNormal = texelFetch(SceneNormal, p, 0);\n"
			"#endif\n"
			"}\n";
		if (!BuildRestartProgram(program, fragment.GetChars(), samplers, sceneData ? 4 : 2)) return false;
		glUseProgram(program.handle);
		return true;
	}

	// stencil texturing (OpenGL ES 3.1)
	bool UseRestartStencil()
	{
		static const char *const samplers[] = { "SceneStencil" };
		static const char *const fragment =
			"#version 310 es\n"
			"precision highp float;\nprecision highp int;\n"
			"uniform highp usampler2D SceneStencil;\nuniform uint Bit;\n"
			"layout(location = 0) out vec4 FragColor;\n"
			"void main()\n{\n"
			"	if ((texelFetch(SceneStencil, ivec2(gl_FragCoord.xy), 0).r & Bit) == 0u) discard;\n"
			"	FragColor = vec4(0.0);\n"
			"}\n";
		if (!BuildRestartProgram(RestartStencil, fragment, samplers, 1)) return false;
		glUseProgram(RestartStencil.handle);
		return true;
	}

	void ClearRestartPrograms()
	{
		for (RestartProgram *program : { &RestartCopy[0], &RestartCopy[1], &RestartStencil })
		{
			if (program->handle != 0) glDeleteProgram(program->handle);
			*program = {};
		}
	}
}

// Without it (OpenGL), with the scene in the window, or with multisample textures (OpenGL): the blend. A portal's scene
// (its stencil marks where it is drawn) needs stencil texturing to restore that.
// (the programs it needs are made here: one that does not build leaves the blend)
bool FGLRenderBuffers::CanRestartScene(int stencilValue, bool sceneData)
{
	if (gl.esversion == 0 || !gl_scenerestart || mWindowFrame || !mSceneFB) return false;
	const bool textures = mSceneUsesTextures && (mMSAAMode == MSAA_None || mMSAAMode == MSAA_RenderToTexture);
	if (!textures && !mResolveSceneData) return false;
	if (stencilValue > 0 && (stencilValue > 255 || !UseRestartStencil())) return false;
	const IntRect &view = screen->mSceneViewport;
	const bool outside = view.left > 0 || view.top > 0 || view.left + view.width < mWidth || view.top + view.height < mHeight;
	if (outside && !UseRestartCopy(sceneData)) return false;
	return true;
}

// At the start of a scene: it is drawn into the first set (the second one has no G-buffer unless a scene went on in it)
void FGLRenderBuffers::StartScene()
{
	if (mSceneSetsSwapped) SwapSceneSets();
}

bool FGLRenderBuffers::MakeOtherScene(bool sceneData)
{
	SceneSet &o = mOtherScene;
	if (o.fb && (!sceneData || mOtherSceneData)) return true;

	// (made between the post process' own bindings: the texture unit it set up stays as it was)
	GLint activeTex, textureBinding;
	glGetIntegerv(GL_ACTIVE_TEXTURE, &activeTex);
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &textureBinding);
	const int w = mWidth, h = mHeight;
	if (mMSAAMode == MSAA_Renderbuffers)
	{
		if (!o.fb)
		{
			o.multisampleBuf = CreateRenderBuffer("SceneMultisample", GL_RGBA8, w, h, mSceneSamples);
			o.depthStencilBuf = CreateRenderBuffer("SceneDepthStencil", GL_DEPTH24_STENCIL8, w, h, mSceneSamples);
			o.fb = CreateFrameBuffer("SceneFB", o.multisampleBuf, o.depthStencilBuf);
		}
		if (sceneData)
		{
			o.fogBuf = CreateRenderBuffer("SceneFog", SceneFogFormat(), w, h, mSceneSamples);
			o.normalBuf = CreateRenderBuffer("SceneNormal", SceneNormalFormat(), w, h, mSceneSamples);
			o.dataFB = CreateFrameBuffer("SceneGBufferFB", o.multisampleBuf, o.fogBuf, o.normalBuf, o.depthStencilBuf);
		}
	}
	else
	{
		const int other = 1 - mScenePipe;
		glActiveTexture(GL_TEXTURE0);
		CreatePipelineTexture(other);
		if (!o.fb)
		{
			if (mResolveSceneDepth) o.depthStencilBuf = CreateRenderBufferRTT("SceneDepthStencil", GL_DEPTH24_STENCIL8, w, h, mSceneSamples);
			else o.depthStencilTex = Create2DTexture("SceneDepthStencil", GL_DEPTH24_STENCIL8, w, h);
			o.fb = mMSAAMode == MSAA_RenderToTexture
				? CreateFrameBufferRTT("SceneFB", mPipelineTexture[other], {}, {}, o.depthStencilTex, o.depthStencilBuf, mSceneSamples)
				: CreateFrameBuffer("SceneFB", mPipelineTexture[other], {}, {}, o.depthStencilTex, false);
		}
		if (sceneData)
		{
			o.fogTex = Create2DTexture("SceneFog", SceneFogFormat(), w, h);
			o.normalTex = Create2DTexture("SceneNormal", SceneNormalFormat(), w, h);
			o.dataFB = mMSAAMode == MSAA_RenderToTexture
				? CreateFrameBufferRTT("SceneGBufferFB", mPipelineTexture[other], o.fogTex, o.normalTex, o.depthStencilTex, o.depthStencilBuf, mSceneSamples)
				: CreateFrameBuffer("SceneGBufferFB", mPipelineTexture[other], o.fogTex, o.normalTex, o.depthStencilTex, false);
		}
		glBindTexture(GL_TEXTURE_2D, textureBinding);
		glActiveTexture(activeTex);
	}
	if (sceneData) mOtherSceneData = true;
	if (!o.fb || (sceneData && !o.dataFB))
	{
		DeleteSceneSet(o);
		mOtherSceneData = false;
		return false;
	}
	return true;
}

void FGLRenderBuffers::DeleteSceneSet(SceneSet &set)
{
	if (set.dataFB.handle == set.fb.handle) set.dataFB.handle = 0;
	DeleteFrameBuffer(set.fb);
	DeleteFrameBuffer(set.dataFB);
	DeleteTexture(set.depthStencilTex);
	DeleteTexture(set.fogTex);
	DeleteTexture(set.normalTex);
	DeleteRenderBuffer(set.multisampleBuf);
	DeleteRenderBuffer(set.depthStencilBuf);
	DeleteRenderBuffer(set.fogBuf);
	DeleteRenderBuffer(set.normalBuf);
}

void FGLRenderBuffers::SwapSceneSets()
{
	SceneSet &o = mOtherScene;
	if (mMSAAMode == MSAA_Renderbuffers)
	{
		// (the resolve targets stay: both sets resolve into them)
		std::swap(mSceneMultisampleBuf, o.multisampleBuf);
		std::swap(mSceneDepthStencilBuf, o.depthStencilBuf);
		std::swap(mSceneFogBuf, o.fogBuf);
		std::swap(mSceneNormalBuf, o.normalBuf);
	}
	else
	{
		// (a depth stencil in renderbuffers: both sets' are blitted into the one texture)
		if (mResolveSceneDepth) std::swap(mSceneDepthStencilBuf, o.depthStencilBuf);
		else std::swap(mSceneDepthStencilTex, o.depthStencilTex);
		std::swap(mSceneFogTex, o.fogTex);
		std::swap(mSceneNormalTex, o.normalTex);
		mScenePipe = 1 - mScenePipe;
	}
	std::swap(mSceneFB, o.fb);
	std::swap(mSceneDataFB, o.dataFB);
	mOtherSceneData = o.dataFB.handle != 0;
	mSceneSetsSwapped = !mSceneSetsSwapped;
}

// The combine's frame buffer: the other set, nothing of it loaded (the combine and EndSceneRestart write every pixel,
// the stencil is cleared). False: it could not be made, the combine goes over the scene's own frame buffer.
bool FGLRenderBuffers::BindSceneRestartFB(bool sceneData)
{
	if (!MakeOtherScene(sceneData))
	{
		BindSceneFB(false);
		return false;
	}
	rtStatsGL.fboBinds++;
	glBindFramebuffer(GL_FRAMEBUFFER, sceneData ? mOtherScene.dataFB.handle : mOtherScene.fb.handle);
	static const GLenum buffers[] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2 };
	if (sceneData) glDrawBuffers(3, buffers);	// (a frame buffer's own state; the render state set the old one's to 1)
	if (gl.flags & RFL_INVALIDATE_BUFFER)
	{
		static const GLenum attachments[] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2, GL_DEPTH_STENCIL_ATTACHMENT };
		static const GLenum attachmentsScene[] = { GL_COLOR_ATTACHMENT0, GL_DEPTH_STENCIL_ATTACHMENT };
		if (sceneData) glInvalidateFramebuffer(GL_FRAMEBUFFER, 4, attachments);
		else glInvalidateFramebuffer(GL_FRAMEBUFFER, 2, attachmentsScene);
	}
	glStencilMask(0xff);
	glClearStencil(0);
	glClear(GL_STENCIL_BUFFER_BIT);
	return true;
}

// After the combine, in its render pass and with its depth state (gl_FragDepth): the old set's contents outside the
// scene's view (a status bar's place, what is around a smaller view: up to four rectangles)
void FGLRenderBuffers::RestartSceneOutside(bool sceneData)
{
	const IntRect &view = screen->mSceneViewport;
	const int right = view.left + view.width, top = view.top + view.height;
	if (view.left <= 0 && view.top <= 0 && right >= mWidth && top >= mHeight) return;
	if (!UseRestartCopy(sceneData)) return;	// (CanRestartScene built it)
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, mPipelineTexture[mScenePipe].handle);
	glActiveTexture(GL_TEXTURE1);
	glBindTexture(GL_TEXTURE_2D, mSceneDepthStencilTex.handle);
	if (sceneData)
	{
		glActiveTexture(GL_TEXTURE2);
		glBindTexture(GL_TEXTURE_2D, mSceneFogTex.handle);
		glActiveTexture(GL_TEXTURE3);
		glBindTexture(GL_TEXTURE_2D, mSceneNormalTex.handle);
	}
	glActiveTexture(GL_TEXTURE0);
	glViewport(0, 0, mWidth, mHeight);
	glEnable(GL_SCISSOR_TEST);
	const int rects[4][4] = {
		{ 0, 0, mWidth, view.top },
		{ 0, top, mWidth, mHeight - top },
		{ 0, view.top, view.left, view.height },
		{ right, view.top, mWidth - right, view.height } };
	for (auto &r : rects)
	{
		if (r[2] <= 0 || r[3] <= 0) continue;
		glScissor(r[0], r[1], r[2], r[3]);
		GLRenderer->RenderScreenQuad();
	}
	// the scene's own (HWDrawInfo::Set3DViewport: the 3D has no other), the post process state turns the test back on
	glScissor(view.left, view.top, view.width, view.height);
	glDisable(GL_SCISSOR_TEST);
}

// Then, still in that render pass: the stencil of a portal's scene, and the sets swap
void FGLRenderBuffers::EndSceneRestart(int stencilValue)
{
	if (stencilValue > 0 && UseRestartStencil())
	{
		// where the portal's scene is drawn, and the portals around it: each bit up to its value, one draw each
		glViewport(0, 0, mWidth, mHeight);
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, mSceneDepthStencilTex.handle);
		glTexParameteri(GL_TEXTURE_2D, GL_DEPTH_STENCIL_TEXTURE_MODE, GL_STENCIL_INDEX);
		glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
		glEnable(GL_STENCIL_TEST);
		glStencilFunc(GL_ALWAYS, 0xff, 0xff);
		glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
		for (int bit = 1; bit <= stencilValue; bit <<= 1)
		{
			glStencilMask(bit);
			glUniform1ui(RestartStencil.bit, bit);
			GLRenderer->RenderScreenQuad();
		}
		glTexParameteri(GL_TEXTURE_2D, GL_DEPTH_STENCIL_TEXTURE_MODE, GL_DEPTH_COMPONENT);
		// as the portal left them (HWPortal::SetupStencil: SetStencil(1, SOP_Keep) before stencilValue went up)
		glStencilMask(0xff);
		glStencilFunc(GL_EQUAL, stencilValue, ~0u);
		glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
		glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
		glDisable(GL_STENCIL_TEST);	// (the post process state turns it back on)
	}
	SwapSceneSets();
}

//==========================================================================
//
// Binds the scene color texture to the specified texture unit
//
//==========================================================================

void FGLRenderBuffers::BindSceneColorTexture(int index)
{
	glActiveTexture(GL_TEXTURE0 + index);
	if (SceneDataMultisampled())
		glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, mSceneMultisampleTex.handle);
	else
		glBindTexture(GL_TEXTURE_2D, mPipelineTexture[mScenePipe].handle);
}

//==========================================================================
//
// Binds the scene fog data texture to the specified texture unit
//
//==========================================================================

void FGLRenderBuffers::BindSceneFogTexture(int index)
{
	glActiveTexture(GL_TEXTURE0 + index);
	if (SceneDataMultisampled())
		glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, mSceneFogTex.handle);
	else
		glBindTexture(GL_TEXTURE_2D, mSceneFogTex.handle);
}

//==========================================================================
//
// Binds the scene normal data texture to the specified texture unit
//
//==========================================================================

void FGLRenderBuffers::BindSceneNormalTexture(int index)
{
	glActiveTexture(GL_TEXTURE0 + index);
	if (SceneDataMultisampled())
		glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, mSceneNormalTex.handle);
	else
		glBindTexture(GL_TEXTURE_2D, mSceneNormalTex.handle);
}

//==========================================================================
//
// Binds the depth texture to the specified texture unit
//
//==========================================================================

void FGLRenderBuffers::BindSceneDepthTexture(int index)
{
	glActiveTexture(GL_TEXTURE0 + index);
	if (SceneDataMultisampled())
		glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, mSceneDepthStencilTex.handle);
	else
		glBindTexture(GL_TEXTURE_2D, mSceneDepthStencilTex.handle);
}

//==========================================================================
//
// Binds the current scene/effect/hud texture to the specified texture unit
//
//==========================================================================

void FGLRenderBuffers::BindCurrentTexture(int index, int filter, int wrap)
{
	mPipelineTexture[mCurrentPipelineTexture].Bind(index, filter, wrap);
}

//==========================================================================
//
// Makes the frame buffer for the current texture active
//
//==========================================================================

void FGLRenderBuffers::BindCurrentFB()
{
	rtStatsGL.fboBinds++;
	if (mWindowFrame)
	{
		BindWindow();	// (no effect runs in a window frame: everything of it goes into the window)
		return;
	}
	// Without MSAA the scene frame buffer renders into pipeline texture 0 itself. While that
	// texture is current, drawing on through the scene frame buffer keeps the scene, the HUD and
	// the 2D in one render pass on a tiler; another frame buffer object with the same texture ends
	// the pass (the whole image stored, then loaded back for the 2D).
	if (mCurrentPipelineTexture == mScenePipe && mSceneSharesPipeline && mSceneFB)
		glBindFramebuffer(GL_FRAMEBUFFER, mSceneFB.handle);
	else
		mPipelineFB[mCurrentPipelineTexture].Bind();
}

void FGLRenderBuffers::InvalidateBoundDepth()
{
	if (!(gl.flags & RFL_INVALIDATE_BUFFER)) return;
	GLint fb = 0;
	glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fb);
	if (fb == 0) return;
	bool ours = mSceneFB && (GLint)mSceneFB.handle == fb;
	for (auto &pfb : mPipelineFB)
		if (pfb && (GLint)pfb.handle == fb) ours = true;
	if (!ours) return;
	static const GLenum attachments[] = { GL_DEPTH_STENCIL_ATTACHMENT };
	glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, attachments);
}

//==========================================================================
//
// Makes the frame buffer for the next texture active
//
//==========================================================================

// true: it was made, and cleared, here
bool FGLRenderBuffers::BindNextFB()
{
	int out = (mCurrentPipelineTexture + 1) % NumPipelineTextures;
	const bool made = !mPipelineTexture[out];
	if (made)
	{
		// first ping-pong pass: create the second pipeline texture without disturbing the
		// texture bindings the post-process pass has already set up
		GLint activeTex, textureBinding;
		glGetIntegerv(GL_ACTIVE_TEXTURE, &activeTex);
		glGetIntegerv(GL_TEXTURE_BINDING_2D, &textureBinding);
		CreatePipelineTexture(out);
		glBindTexture(GL_TEXTURE_2D, textureBinding);
		glActiveTexture(activeTex);
	}
	rtStatsGL.fboBinds++;
	// the scene's own frame buffer for its pipeline texture, as BindCurrentFB has it: a pass drawing on over the image
	// (a blend, the 2D) in another frame buffer object with the same texture would begin by loading it back
	if (out == mScenePipe && mSceneSharesPipeline && mSceneFB)
		glBindFramebuffer(GL_FRAMEBUFFER, mSceneFB.handle);
	else
		mPipelineFB[out].Bind();
	return made;
}

//==========================================================================
//
// Next pipeline texture now contains the output
//
//==========================================================================

void FGLRenderBuffers::NextTexture()
{
	mCurrentPipelineTexture = (mCurrentPipelineTexture + 1) % NumPipelineTextures;
}

//==========================================================================
//
// Makes the screen frame buffer active
//
//==========================================================================

void FGLRenderBuffers::BindOutputFB()
{
	rtStatsGL.fboBinds++;
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

//==========================================================================
//
// A window frame's binds of the scene frame buffer: the window, cleared the
// first time it is bound in the frame (the shadow map, the camera views and
// the wipe's copies come before the scene: cleared at the frame's start, the
// window's clear would be a pass of its own, stored, then loaded back for
// the scene). Every mask on, no scissor: what the engine's state starts from.
//
//==========================================================================

void FGLRenderBuffers::BindWindow()
{
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	if (!mWindowClearPending) return;
	mWindowClearPending = false;
	glDisable(GL_SCISSOR_TEST);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	glDepthMask(GL_TRUE);
	glStencilMask(0xff);
	glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
	glClearDepth(1.0);
	glClearStencil(0);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
}

// the frame buffer of the current pipeline image (the wipe's copies), a window frame's or not; not the multisampled
// render-to-texture one, which is not read from
void FGLRenderBuffers::BindImageFB()
{
	rtStatsGL.fboBinds++;
	mImagePassOpen = false;	// (copied from: the copy ends the pass)
	if (mCurrentPipelineTexture == mScenePipe && mSceneSharesPipeline && mSceneFB && mMSAAMode != MSAA_RenderToTexture)
		glBindFramebuffer(GL_FRAMEBUFFER, mSceneFB.handle);
	else
		mPipelineFB[mCurrentPipelineTexture].Bind();
}

//==========================================================================
//
// Returns true if render buffers are supported and should be used
//
//==========================================================================

bool FGLRenderBuffers::FailedCreate = false;

//==========================================================================
//
// Creates or updates textures used by postprocess effects
//
//==========================================================================

PPGLTextureBackend *GLPPRenderState::GetGLTexture(PPTexture *texture)
{
	if (!texture->Backend)
	{
		// The pass that needs the texture may have bound its inputs already: making one binds it, over whatever the active unit
		// holds, and a nested FGLPostProcessState puts nothing back. A pass whose target was made here read that target, not yet
		// written, for its first input: stripes of raw tile memory over the scene in every frame that made the effects' textures
		// anew (after a savegame's picture, with the autosave of a new level).
		GLint activeTex = GL_TEXTURE0, textureBinding = 0;
		glGetIntegerv(GL_ACTIVE_TEXTURE, &activeTex);
		glGetIntegerv(GL_TEXTURE_BINDING_2D, &textureBinding);

		auto backend = std::make_unique<PPGLTextureBackend>();

		int glformat;
		switch (texture->Format)
		{
		default:
		case PixelFormat::Rgba8: glformat = GL_RGBA8; break;
		// GLES: the pipeline textures are RGBA8 (see PipelineTexture), so a half float post-process texture would
		// hold nothing more than their 8 bits - and glCopyTexSubImage2D cannot copy normalized data into a float
		// texture there (GL_INVALID_OPERATION): the custom shaders' previous frame (PPCustomShaders, the one user
		// left now that the bloom is Rgb11f) was never copied at all.
		case PixelFormat::Rgba16f: glformat = gl.esversion > 0 ? GL_RGBA8 : GL_RGBA16F; break;
		case PixelFormat::R32f: glformat = GL_R32F; break;
		case PixelFormat::Rg16f: glformat = GL_RG16F; break;
		case PixelFormat::Rgba16_snorm: glformat = GL_RGBA16_SNORM; break;
		case PixelFormat::Rgb11f: glformat = GL_R11F_G11F_B10F; break;
		case PixelFormat::R16f: glformat = GL_R16F; break;
		case PixelFormat::R8: glformat = GL_R8; break;
		}

		if (texture->Data)
			backend->Tex = buffers->Create2DTexture("PPTexture", glformat, texture->Width, texture->Height, texture->Data.get());
		else
			backend->Tex = buffers->Create2DTexture("PPTexture", glformat, texture->Width, texture->Height);

		glActiveTexture(activeTex);
		glBindTexture(GL_TEXTURE_2D, textureBinding);

		texture->Backend = std::move(backend);
	}
	auto glbackend = static_cast<PPGLTextureBackend*>(texture->Backend.get());
	glbackend->LastUse = GLRenderTargetPool::Frame();
	return glbackend;
}

//==========================================================================
//
// Compile the shaders declared by post process effects
//
//==========================================================================

FShaderProgram *GLPPRenderState::GetGLShader(PPShader *shader)
{
	if (!shader->Backend)
	{
		auto glshader = std::make_unique<FShaderProgram>();
		FString prolog;
		if (!shader->Uniforms.empty())
			prolog = UniformBlockDecl::Create("Uniforms", shader->Uniforms, POSTPROCESS_BINDINGPOINT);
		prolog += shader->Defines;

		prolog += "uniform float InputTimeDelta;\n";
		prolog += "uniform float InputTime;\n";
		prolog += "uniform float InputTimeGame;\n";

		glshader->Compile(FShaderProgram::Vertex, shader->VertexShader.GetChars(), "", shader->Version);
		glshader->Compile(FShaderProgram::Fragment, shader->FragmentShader.GetChars(), prolog.GetChars(), shader->Version);
		glshader->Link(shader->FragmentShader.GetChars());
		if (!shader->Uniforms.empty())
			glshader->SetUniformBufferLocation(POSTPROCESS_BINDINGPOINT, "Uniforms");
		shader->Backend = std::move(glshader);
	}
	return static_cast<FShaderProgram*>(shader->Backend.get());
}

//==========================================================================
//
// Renders one post process effect
//
//==========================================================================

static TilePixelMaps tilePixelMaps;

GLPPRenderState::GLPPRenderState(FGLRenderBuffers *buffers) : buffers(buffers)
{
	TilePasses = gl.esversion > 0 && gl_tilepost;
	InPlaceMaps = TilePasses && MapsAvailable();
}

bool GLPPRenderState::MapsAvailable()
{
	return gl.esversion > 0 && gl.framebufferFetch != 0 && !tilePixelMaps.Failed();
}

void GLPPRenderState::ClearMaps()
{
	tilePixelMaps.Clear();
	ClearRestartPrograms();
}

//==========================================================================
//
// A color map over the current image, in the render pass that is drawing it
// (the window's or the pipeline frame buffer's)
//
//==========================================================================

bool GLPPRenderState::MapInPlace(PPPixelMap map, const ColormapUniforms *colormap, PPTexture *palette)
{
	// the image's pass ended (FGLRenderBuffers::ImagePassOpen), or every sample would be read and mapped by itself:
	// the effect's own pass reads the image
	if (!buffers->ImagePassOpen() || buffers->CurrentFBMultisampled()) return false;

	FGLPostProcessState savedState;
	if (!tilePixelMaps.Use(map, gl.framebufferFetch))
	{
		InPlaceMaps = false;
		return false;
	}
	if (palette)
	{
		savedState.SaveTextureBindings(TilePixelMaps::PaletteUnit + 1);
		GetGLTexture(palette)->Tex.Bind(TilePixelMaps::PaletteUnit, GL_NEAREST, GL_CLAMP_TO_EDGE);
	}
	if (colormap) tilePixelMaps.SetColormap(*colormap);

	buffers->BindCurrentFB();
	Viewport = screen->mScreenViewport;
	glViewport(Viewport.left, Viewport.top, Viewport.width, Viewport.height);
	glDisable(GL_BLEND);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	if (gl.framebufferFetch == 2)
	{
		// non-coherent: what the pass drew so far, visible to the read
		typedef void (APIENTRY *FETCHBARRIER)(void);
		((FETCHBARRIER)gl.pFramebufferFetchBarrier)();
	}
	GLRenderer->RenderScreenQuad();
	return true;
}

void GLPPRenderState::Draw()
{
	FGLPostProcessState savedState;

	// The scene's depth is done once the effects begin: a tiler drops it with the frame buffer the first pass leaves.
	if (TilePasses && !KeepSceneDepth) buffers->InvalidateBoundDepth();

	// Bind input textures
	for (unsigned int index = 0; index < Textures.Size(); index++)
	{
		savedState.SaveTextureBindings(index + 1);

		const PPTextureInput &input = Textures[index];
		int filter = (input.Filter == PPFilterMode::Nearest) ? GL_NEAREST : GL_LINEAR;
		int wrap = (input.Wrap == PPWrapMode::Clamp) ? GL_CLAMP_TO_EDGE : GL_REPEAT;

		switch (input.Type)
		{
		default:
		case PPTextureType::CurrentPipelineTexture:
			buffers->BindCurrentTexture(index, filter, wrap);
			break;

		case PPTextureType::NextPipelineTexture:
			I_FatalError("PPTextureType::NextPipelineTexture not allowed as input\n");
			break;

		case PPTextureType::PPTexture:
			GetGLTexture(input.Texture)->Tex.Bind(index, filter, wrap);
			break;

		case PPTextureType::SceneColor:
			buffers->BindSceneColorTexture(index);
			break;

		case PPTextureType::SceneFog:
			buffers->BindSceneFogTexture(index);
			break;

		case PPTextureType::SceneNormal:
			buffers->BindSceneNormalTexture(index);
			break;

		case PPTextureType::SceneDepth:
			buffers->BindSceneDepthTexture(index);
			break;
		}
	}

	// Set render target
	bool madeTarget = false;	// its frame buffer was made here, and cleared: nothing to load, nothing to throw away
	bool restart = false;
	switch (Output.Type)
	{
	default:
		I_FatalError("Unsupported postprocess output type\n");
		break;

	case PPTextureType::CurrentPipelineTexture:
		buffers->BindCurrentFB();
		break;

	case PPTextureType::NextPipelineTexture:
		madeTarget = buffers->BindNextFB();
		break;

	case PPTextureType::PPTexture:
		if (GetGLTexture(Output.Texture)->FB)
			GetGLTexture(Output.Texture)->FB.Bind();
		else
		{
			GetGLTexture(Output.Texture)->FB = buffers->CreateFrameBuffer("PPTextureFB"/*Output.Texture.GetChars()*/, GetGLTexture(Output.Texture)->Tex);
			madeTarget = true;
		}
		break;

	case PPTextureType::SceneColor:
		// (RestartScene: the scene's second set of targets, where it goes on - FGLRenderBuffers::CanRestartScene)
		if (RestartScene) restart = madeTarget = buffers->BindSceneRestartFB(RestartSceneData);
		else buffers->BindSceneFB(false);
		break;

	case PPTextureType::SwapChain:
		// the window tail (PPRenderState::FinalOutputToWindow): the pass that ends the post process draws the window,
		// cleared as it is bound (nothing of it loaded into a tile); the rest of the frame follows it there
		buffers->SetWindowFrame(true);
		buffers->BindCurrentFB();
		break;
	}

	// Set blend mode
	const bool opaque = BlendMode.BlendOp == STYLEOP_Add && BlendMode.SrcAlpha == STYLEALPHA_One && BlendMode.DestAlpha == STYLEALPHA_Zero && BlendMode.Flags == 0;
	if (opaque)
	{
		glDisable(GL_BLEND);
	}
	else
	{
		// To do: support all the modes
		glEnable(GL_BLEND);
		glBlendEquation(GL_FUNC_ADD);
		if (BlendMode.SrcAlpha == STYLEALPHA_One && BlendMode.DestAlpha == STYLEALPHA_One)
			glBlendFunc(GL_ONE, GL_ONE);
		else
			glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	}

	// Tile-based GPUs: a pass that writes every pixel of its target without blending needs none of
	// the old contents loaded into tile memory - nor the pipeline depth/stencil, which no
	// post-process pass uses (HUD models clear it before drawing).
	if (opaque && !madeTarget && (gl.flags & RFL_INVALIDATE_BUFFER) && Viewport.left == 0 && Viewport.top == 0)
	{
		int width = 0, height = 0;
		bool pipeline = false, readsOutput = false;
		switch (Output.Type)
		{
		case PPTextureType::CurrentPipelineTexture:
		case PPTextureType::NextPipelineTexture:
			width = buffers->GetWidth();
			height = buffers->GetHeight();
			pipeline = true;
			break;
		case PPTextureType::PPTexture:
			width = Output.Texture->Width;
			height = Output.Texture->Height;
			break;
		default:
			break;
		}
		for (auto &input : Textures)
		{
			if (Output.Type == PPTextureType::CurrentPipelineTexture && input.Type == PPTextureType::CurrentPipelineTexture) readsOutput = true;
			if (Output.Type == PPTextureType::PPTexture && input.Type == PPTextureType::PPTexture && input.Texture == Output.Texture) readsOutput = true;
		}
		if (width > 0 && Viewport.width == width && Viewport.height == height && !readsOutput)
		{
			static const GLenum attachments[] = { GL_COLOR_ATTACHMENT0, GL_DEPTH_STENCIL_ATTACHMENT };
			glInvalidateFramebuffer(GL_FRAMEBUFFER, pipeline ? 2 : 1, attachments);
		}
	}

	// Setup viewport
	glViewport(Viewport.left, Viewport.top, Viewport.width, Viewport.height);

	auto shader = GetGLShader(Shader);

	// Set uniforms
	if (Uniforms.Data.Size() > 0)
	{
		if (!shader->Uniforms)
			shader->Uniforms.reset(screen->CreateDataBuffer(POSTPROCESS_BINDINGPOINT, false, false));
		// (a buffer the GPU still reads would be replaced by a new one: only for values that changed)
		if (shader->UniformData.Size() != Uniforms.Data.Size() || memcmp(shader->UniformData.Data(), Uniforms.Data.Data(), Uniforms.Data.Size()) != 0)
		{
			shader->Uniforms->SetData(Uniforms.Data.Size(), Uniforms.Data.Data(), BufferUsageType::Static);
			shader->UniformData = Uniforms.Data;
		}
		static_cast<GLDataBuffer*>(shader->Uniforms.get())->BindBase();
	}

	// Set shader
	shader->Bind();

	if (!shader->TimeLocsKnown)
	{
		GLuint program = shader->Handle();
		shader->TimeDeltaLoc = glGetUniformLocation(program, "InputTimeDelta");
		shader->TimeLoc = glGetUniformLocation(program, "InputTime");
		shader->TimeGameLoc = glGetUniformLocation(program, "InputTimeGame");
		shader->TimeLocsKnown = true;
	}
	if (shader->TimeDeltaLoc != -1) glUniform1f(shader->TimeDeltaLoc, TimeDelta);
	if (shader->TimeLoc != -1) glUniform1f(shader->TimeLoc, Time);
	if (shader->TimeGameLoc != -1) glUniform1f(shader->TimeGameLoc, TimeGame);

	// Draw the screen quad
	if (WriteDepth)
	{
		// gl_FragDepth, over the whole viewport (the guard turns the test back on if the scene had it)
		GLint depthFunc = GL_LESS;
		GLboolean depthMask = GL_TRUE;
		glGetIntegerv(GL_DEPTH_FUNC, &depthFunc);
		glGetBooleanv(GL_DEPTH_WRITEMASK, &depthMask);
		glEnable(GL_DEPTH_TEST);
		glDepthFunc(GL_ALWAYS);
		glDepthMask(GL_TRUE);
		GLRenderer->RenderScreenQuad();
		if (restart) buffers->RestartSceneOutside(RestartSceneData);
		glDepthMask(depthMask);
		glDepthFunc(depthFunc);
		glDisable(GL_DEPTH_TEST);
	}
	else
	{
		GLRenderer->RenderScreenQuad();
	}

	// Advance to next PP texture if our output was sent there
	if (Output.Type == PPTextureType::NextPipelineTexture)
		buffers->NextTexture();
	if (restart)
		buffers->EndSceneRestart(screen->stencilValue);
	// what goes on in the current image's pass (MapInPlace): a pass into another target ends it
	if (Output.Type == PPTextureType::CurrentPipelineTexture || Output.Type == PPTextureType::NextPipelineTexture || Output.Type == PPTextureType::SwapChain)
		buffers->SetImagePassOpen(true);
	else if (Output.Type == PPTextureType::PPTexture)
		buffers->SetImagePassOpen(false);

	glViewport(screen->mScreenViewport.left, screen->mScreenViewport.top, screen->mScreenViewport.width, screen->mScreenViewport.height);
}

void GLPPRenderState::CopyToTexture(PPTexture* dst)
{
	buffers->SetImagePassOpen(false);	// (the copy ends the image's pass)
	PPGLTextureBackend* backend = GetGLTexture(dst);
	GLuint dstTexture = backend->Tex.handle;

	// OpenGL ES 3.2: texture to texture (glCopyImageSubData) - no read frame buffer, no texture binding
	const PPGLTexture &src = buffers->mPipelineTexture[buffers->mCurrentPipelineTexture];
	if (gl.esversion > 0 && src.handle != 0 && src.internalFormat == backend->Tex.internalFormat &&
		dst->Width <= src.Width && dst->Height <= src.Height && dst->Width <= backend->Tex.Width && dst->Height <= backend->Tex.Height)
	{
		glCopyImageSubData(src.handle, GL_TEXTURE_2D, 0, 0, 0, 0, dstTexture, GL_TEXTURE_2D, 0, 0, 0, 0, dst->Width, dst->Height, 1);
		return;
	}

	GLuint srcFB = buffers->mPipelineFB[buffers->mCurrentPipelineTexture].handle;
	glBindFramebuffer(GL_READ_FRAMEBUFFER, srcFB);

	glBindTexture(GL_TEXTURE_2D, dstTexture);

	PassTrace::Mark("CopyToTexture (LastInputTexture)");
	glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, dst->Width, dst->Height);

	glBindTexture(GL_TEXTURE_2D, 0);
}

void GLPPRenderState::PushGroup(const FString &name)
{
	FGLDebug::PushGroup(name.GetChars());
}

void GLPPRenderState::PopGroup()
{
	FGLDebug::PopGroup();
}


// Store the current stereo 3D eye buffer, and Load the next one

int FGLRenderBuffers::NextEye(int eyeCount)
{
	int nextEye = (mCurrentEye + 1) % eyeCount;
	if (nextEye == mCurrentEye) return mCurrentEye;
	BlitToEyeTexture(mCurrentEye);
	mCurrentEye = nextEye;
	BlitFromEyeTexture(mCurrentEye);
	return mCurrentEye;
}


//==========================================================================
//
// GLES 3.0 scene buffers. MSAA, in order of preference:
//  - EXT/IMG multisampled render-to-texture: the samples live in tile memory and are
//    resolved into the pipeline texture when the tile is written out (no multisampled
//    buffer in memory, no blit). With SSAO only EXT_multisampled_render_to_texture2 holds the
//    G-buffer (its fog, normals and depth stencil are textures resolved the same way).
//  - multisampled renderbuffers + glBlitFramebuffer resolve (GLES 3.0 core); with SSAO
//    the G-buffer attachments are resolved into textures before SSAO (ResolveSceneData).
//  - no multisampling.
//
//==========================================================================

void FGLRenderBuffers::CreateSceneES(int width, int height, int samples, bool needsSceneTextures)
{
	ClearScene();
	if (samples > 1 && needsSceneTextures && UseMSRTT() && gl.msrtt == 1 && gl.msrtt2)
	{
		int s = V_MultisampleCount(samples, gl.msrttMaxSamples);
		mSceneDepthStencilTex = Create2DTexture("SceneDepthStencil", GL_DEPTH24_STENCIL8, width, height);
		mSceneFogTex = Create2DTexture("SceneFog", SceneFogFormat(), width, height);
		mSceneNormalTex = Create2DTexture("SceneNormal", SceneNormalFormat(), width, height);
		// the depth stencil texture itself, or a renderbuffer it is blitted from before something reads it (ResolveSceneData)
		if (gl.msrttDepthLost)
		{
			mSceneDepthStencilBuf = CreateRenderBufferRTT("SceneDepthStencil", GL_DEPTH24_STENCIL8, width, height, s);
			mSceneDepthResolveFB = CreateDepthFrameBuffer("SceneDepthResolveFB", mSceneDepthStencilTex);
		}
		mSceneFB = CreateFrameBufferRTT("SceneFB", mPipelineTexture[0], {}, {}, mSceneDepthStencilTex, mSceneDepthStencilBuf, s);
		mSceneDataFB = CreateFrameBufferRTT("SceneGBufferFB", mPipelineTexture[0], mSceneFogTex, mSceneNormalTex, mSceneDepthStencilTex, mSceneDepthStencilBuf, s);
		if (mSceneFB && mSceneDataFB)
		{
			mMSAAMode = MSAA_RenderToTexture;
			mResolveSceneDepth = gl.msrttDepthLost;
			mSceneSamples = s;
			mSceneSharesPipeline = true;	// (see the branch below)
			return;
		}
		ClearScene();
		Printf("Multisampled render-to-texture G-buffer incomplete; using multisampled renderbuffers.\n");
	}
	if (samples > 1 && !needsSceneTextures && UseMSRTT())
	{
		int s = V_MultisampleCount(samples, gl.msrttMaxSamples);
		mSceneDepthStencilBuf = CreateRenderBufferRTT("SceneDepthStencil", GL_DEPTH24_STENCIL8, width, height, s);
		mSceneFB = CreateFrameBufferRTT("SceneFB", mPipelineTexture[0], mSceneDepthStencilBuf, s);
		if (mSceneFB)
		{
			mSceneDataFB = mSceneFB;
			mMSAAMode = MSAA_RenderToTexture;
			mSceneSamples = s;
			// What follows the scene in its pipeline texture (the weapon, the maps drawn in place, the 2D) goes on in
			// its render pass, its samples resolved once at its end: another frame buffer object with that texture
			// would begin by loading the resolved image back.
			mSceneSharesPipeline = true;
			return;
		}
		DeleteRenderBuffer(mSceneDepthStencilBuf);
		Printf("Multisampled render-to-texture frame buffer incomplete; using multisampled renderbuffers.\n");
	}
	// multisampled renderbuffers can have a lower limit than render-to-texture
	samples = V_MultisampleCount(samples, mMaxSamples);
	if (samples > 1)
	{
		mMSAAMode = MSAA_Renderbuffers;
		mSceneSamples = samples;
		mSceneMultisampleBuf = CreateRenderBuffer("SceneMultisample", GL_RGBA8, width, height, samples);
		mSceneDepthStencilBuf = CreateRenderBuffer("SceneDepthStencil", GL_DEPTH24_STENCIL8, width, height, samples);
		mSceneFB = CreateFrameBuffer("SceneFB", mSceneMultisampleBuf, mSceneDepthStencilBuf);
		if (needsSceneTextures)
		{
			mResolveSceneData = true;
			mSceneFogBuf = CreateRenderBuffer("SceneFog", SceneFogFormat(), width, height, samples);
			mSceneNormalBuf = CreateRenderBuffer("SceneNormal", SceneNormalFormat(), width, height, samples);
			mSceneDataFB = CreateFrameBuffer("SceneGBufferFB", mSceneMultisampleBuf, mSceneFogBuf, mSceneNormalBuf, mSceneDepthStencilBuf);
			// single-sampled copies read by SSAO
			mSceneDepthStencilTex = Create2DTexture("SceneDepthStencil", GL_DEPTH24_STENCIL8, width, height);
			mSceneFogTex = Create2DTexture("SceneFog", SceneFogFormat(), width, height);
			mSceneNormalTex = Create2DTexture("SceneNormal", SceneNormalFormat(), width, height);
			mSceneFogResolveFB = CreateFrameBuffer("SceneFogResolveFB", mSceneFogTex);
			mSceneNormalResolveFB = CreateFrameBuffer("SceneNormalResolveFB", mSceneNormalTex);
			mSceneDepthResolveFB = CreateDepthFrameBuffer("SceneDepthResolveFB", mSceneDepthStencilTex);
		}
		else
		{
			mSceneDataFB = CreateFrameBuffer("SceneGBufferFB", mSceneMultisampleBuf, mSceneDepthStencilBuf);
		}
		return;
	}
	CreateScene(width, height, 0, needsSceneTextures);
}

//==========================================================================
//
// Render target pool
//
//==========================================================================

namespace
{
	struct PoolEntry
	{
		GLuint handle;
		int width, height;
		GLuint format;
		bool nearestOnly;
		size_t bytes;
		uint64_t released;	// frame of release
		bool renderbuffer = false;
	};
	TArray<PoolEntry> FreeTargets;
	size_t FreeBytes = 0;
	uint64_t PoolFrame = 0;
}


#if defined(__arm__) || defined(__i386__)
CVAR(Int, gl_rtpool_budget_mb, 16, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
#else
CVAR(Int, gl_rtpool_budget_mb, 48, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
#endif
CVAR(Int, gl_rtpool_maxage, 300, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)	// frames an unused target may stay

size_t GLRenderTargetPool::TextureBytes(int width, int height, GLuint format)
{
	size_t bpp;
	switch (format)
	{
	case GL_R8:				bpp = 1; break;
	case GL_RG8: case GL_R16F: case GL_RGB565:	bpp = 2; break;
	case GL_RGBA16F: case GL_RG32F: case GL_RGBA16: case GL_RGBA16_SNORM: bpp = 8; break;
	case GL_RGBA32F:		bpp = 16; break;
	default:				bpp = 4; break;
	}
	if (width <= 0 || height <= 0) return 0;
	return size_t(width) * size_t(height) * bpp;
}

void GLRenderTargetPool::TrackAllocation(int64_t bytes)
{
	int64_t now = int64_t(rtStatsGL.bytes) + bytes;
	rtStatsGL.bytes = now > 0 ? size_t(now) : 0;
	if (rtStatsGL.bytes > rtStatsGL.peakBytes) rtStatsGL.peakBytes = rtStatsGL.bytes;
}

bool GLRenderTargetPool::Acquire(PPGLTexture &tex, int width, int height, GLuint format)
{
	for (unsigned i = 0; i < FreeTargets.Size(); i++)
	{
		auto &e = FreeTargets[i];
		if (!e.renderbuffer && e.width == width && e.height == height && e.format == format)
		{
			tex.handle = e.handle;
			tex.nearestOnly = e.nearestOnly;
			tex.pooled = true;
			tex.internalFormat = format;
			FreeBytes -= e.bytes;
			FreeTargets.Delete(i);
			rtStatsGL.poolHits++;
			return true;
		}
	}
	rtStatsGL.poolMisses++;
	return false;
}

void GLRenderTargetPool::Release(PPGLTexture &tex)
{
	if (!tex.handle) return;
	size_t bytes = TextureBytes(tex.Width, tex.Height, tex.internalFormat);
	FreeTargets.Push({ tex.handle, tex.Width, tex.Height, tex.internalFormat, tex.nearestOnly, bytes, PoolFrame });
	FreeBytes += bytes;
	tex.handle = 0;
	Trim(false);
}

void GLRenderTargetPool::Trim(bool all)
{
	const size_t budget = size_t(std::max(0, (int)gl_rtpool_budget_mb)) << 20;
	const uint64_t maxAge = (uint64_t)std::max(1, (int)gl_rtpool_maxage);
	// oldest releases first
	for (unsigned i = 0; i < FreeTargets.Size();)
	{
		auto &e = FreeTargets[i];
		if (all || FreeBytes > budget || PoolFrame - e.released > maxAge)
		{
			if (e.renderbuffer) glDeleteRenderbuffers(1, &e.handle);
			else glDeleteTextures(1, &e.handle);
			FreeBytes -= e.bytes;
			TrackAllocation(-(int64_t)e.bytes);
			rtStatsGL.deleted++;
			FreeTargets.Delete(i);
		}
		else i++;
	}
}

GLuint GLRenderTargetPool::AcquireRenderbuffer(GLenum format, int width, int height)
{
	for (unsigned i = 0; i < FreeTargets.Size(); i++)
	{
		auto &e = FreeTargets[i];
		if (e.renderbuffer && e.width == width && e.height == height && e.format == format)
		{
			GLuint handle = e.handle;
			FreeBytes -= e.bytes;
			FreeTargets.Delete(i);
			rtStatsGL.poolHits++;
			return handle;
		}
	}
	rtStatsGL.poolMisses++;
	GLuint handle = 0;
	GLint binding = 0;
	glGetIntegerv(GL_RENDERBUFFER_BINDING, &binding);
	glGenRenderbuffers(1, &handle);
	glBindRenderbuffer(GL_RENDERBUFFER, handle);
	glRenderbufferStorage(GL_RENDERBUFFER, format, width, height);
	glBindRenderbuffer(GL_RENDERBUFFER, binding);
	TrackAllocation((int64_t)TextureBytes(width, height, format));
	rtStatsGL.created++;
	return handle;
}

void GLRenderTargetPool::ReleaseRenderbuffer(GLuint handle, GLenum format, int width, int height)
{
	if (!handle) return;
	size_t bytes = TextureBytes(width, height, format);
	FreeTargets.Push({ handle, width, height, format, false, bytes, PoolFrame, true });
	FreeBytes += bytes;
	Trim(false);
}

uint64_t GLRenderTargetPool::Frame()
{
	return PoolFrame;
}

void GLRenderTargetPool::FrameEnd()
{
	PoolFrame++;
	// render targets of post-process effects that were turned off go back to the pool
	PPResource::ReleaseIdleBackends();
	if (FreeTargets.Size()) Trim(false);
	rtStatsGL.pooledFreeBytes = FreeBytes;
}

bool PPGLTextureBackend::Idle() const
{
	return GLRenderTargetPool::Frame() - LastUse > (uint64_t)std::max(1, (int)gl_rtpool_maxage);
}

void FGLRenderBuffers::ReleaseIdlePipelineDepth()
{
	if (!mPipelineDepthPooled || !mPipelineDepthStencilBuf) return;
	if (GLRenderTargetPool::Frame() - mPipelineDepthLastUse <= (uint64_t)std::max(1, (int)gl_rtpool_maxage)) return;
	ReleasePipelineDepth();
}


}  // namespace OpenGLRenderer
