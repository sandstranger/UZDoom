/*
** gl_renderbuffers.h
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

#pragma once

#include "hwrenderer/postprocessing/hw_postprocess.h"
#include <unordered_map>

namespace OpenGLRenderer
{

class FGLRenderBuffers;

class PPGLTexture
{
public:
	void Bind(int index, int filter = GL_NEAREST, int wrap = GL_CLAMP_TO_EDGE)
	{
		// A format that cannot be filtered would make the texture incomplete (it samples as black).
		if (nearestOnly) filter = GL_NEAREST;
		glActiveTexture(GL_TEXTURE0 + index);
		glBindTexture(GL_TEXTURE_2D, handle);
		SetState(handle, filter, wrap);
	}

	// The filter and wrap these textures were last given, by handle (it is the texture object's state: copies of a
	// PPGLTexture, the pool and the present set it as well). Every bind set all four parameters again, 60 GL calls a
	// frame on the stand (2026-12-18). SetState and SetFilter work on the texture bound at the active unit, Forget is for
	// a new texture of the handle (its defaults), SetBoundFilter for the one bound at a unit (GLStateTrack).
	static void SetState(GLuint handle, int filter, int wrap)
	{
		uint32_t &known = States()[handle];
		const uint32_t f = uint32_t(filter) & 0xffff, w = uint32_t(wrap) & 0xffff;
		if ((known & 0xffff) != f)
		{
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
		}
		if ((known >> 16) != w)
		{
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap);
		}
		known = f | (w << 16);
	}
	static void SetFilter(GLuint handle, int filter)
	{
		uint32_t &known = States()[handle];
		const uint32_t f = uint32_t(filter) & 0xffff;
		if ((known & 0xffff) == f) return;
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
		known = (known & 0xffff0000u) | f;
	}
	static void SetBoundFilter(int unit, int filter)
	{
		if (unit >= 0 && unit < GLStateTrack::Units && GLStateTrack::Get().texture2D[unit] != 0) SetFilter(GLStateTrack::Get().texture2D[unit], filter);
		else
		{
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
		}
	}
	static void Forget(GLuint handle)
	{
		States().erase(handle);
	}

	int Width = -1;
	int Height = -1;
	bool nearestOnly = false;
	bool pooled = false;		// render target without initial data: comes from / returns to the RT pool
	GLuint internalFormat = 0;

	explicit operator bool() const { return handle != 0; }

private:
	GLuint handle = 0;
	static std::unordered_map<GLuint, uint32_t> &States() { static std::unordered_map<GLuint, uint32_t> states; return states; }

	friend class FGLRenderBuffers;
	friend class PPGLTextureBackend;
	friend class GLPPRenderState;
	friend class GLRenderTargetPool;
};

// Pool of render target textures (no initial data), shared by all FGLRenderBuffers and the
// post-process textures: a released texture is handed out again for the same size/format,
// unused ones are freed after a while or when the pool exceeds its budget.
class GLRenderTargetPool
{
public:
	static bool Acquire(PPGLTexture &tex, int width, int height, GLuint format);
	static void Release(PPGLTexture &tex);
	// Renderbuffers (camera view depth/stencil): created on a miss, kept for reuse on release.
	static GLuint AcquireRenderbuffer(GLenum format, int width, int height);
	static void ReleaseRenderbuffer(GLuint handle, GLenum format, int width, int height);
	static uint64_t Frame();
	static void FrameEnd();
	static void Trim(bool all);
	static void TrackAllocation(int64_t bytes);
	static size_t TextureBytes(int width, int height, GLuint format);
};

class PPGLFrameBuffer
{
public:
	void Bind()
	{
		glBindFramebuffer(GL_FRAMEBUFFER, handle);
	}

	explicit operator bool() const { return handle != 0; }

private:
	GLuint handle = 0;

	friend class FGLRenderBuffers;
	friend class PPGLTextureBackend;
	friend class GLPPRenderState;
};

class PPGLRenderBuffer
{
private:
	GLuint handle = 0;

	explicit operator bool() const { return handle != 0; }

	friend class FGLRenderBuffers;
};

class PPGLTextureBackend : public PPTextureBackend
{
public:
	~PPGLTextureBackend()
	{
		// the frame buffer first: a pooled texture must not stay attached anywhere
		if (FB.handle != 0)
		{
			glDeleteFramebuffers(1, &FB.handle);
			FB.handle = 0;
		}
		if (Tex.handle != 0)
		{
			if (Tex.pooled)
			{
				GLRenderTargetPool::Release(Tex);
			}
			else
			{
				GLRenderTargetPool::TrackAllocation(-(int64_t)GLRenderTargetPool::TextureBytes(Tex.Width, Tex.Height, Tex.internalFormat));
				glDeleteTextures(1, &Tex.handle);
			}
			Tex.handle = 0;
		}
	}

	// Released to the pool once no pass has used it for gl_rtpool_maxage frames.
	bool Idle() const override;

	PPGLTexture Tex;
	PPGLFrameBuffer FB;
	uint64_t LastUse = 0;
};

class FShaderProgram;

class GLPPRenderState : public PPRenderState
{
public:
	GLPPRenderState(FGLRenderBuffers *buffers);

	bool MapInPlace(PPPixelMap map, const ColormapUniforms *colormap, PPTexture *palette) override;
	// framebuffer fetch, and no map's program failed to build
	static bool MapsAvailable();
	static void ClearMaps();

	void PushGroup(const FString &name) override;
	void PopGroup() override;
	void Draw() override;
	void CopyToTexture(PPTexture* dst) override;

private:
	PPGLTextureBackend *GetGLTexture(PPTexture *texture);
	FShaderProgram *GetGLShader(PPShader *shader);

	FGLRenderBuffers *buffers;
};

class FGLRenderBuffers
{
public:
	FGLRenderBuffers();
	~FGLRenderBuffers();

	void Setup(int width, int height, int sceneWidth, int sceneHeight);

	void BindSceneFB(bool sceneData);
	void BindSceneColorTexture(int index);
	void BindSceneFogTexture(int index);
	void BindSceneNormalTexture(int index);
	void BindSceneDepthTexture(int index);
	void BlitSceneToTexture();

	// SSAO on a tile based GPU (gl_tilepost): the occlusion is not blended over the scene's targets, whose render pass
	// would begin by loading them back into the tiles. Its combine writes the occluded scene and its depth (with the
	// G-buffer going on, the fog and normals too) into the second set of scene targets, cleared as they are bound, and
	// the scene goes on there: BindSceneRestartFB before that draw, EndSceneRestart after it. The stencil of a portal's
	// scene (stencilValue > 0) is restored from the old set's. False from CanRestartScene: the blend as before.
	bool CanRestartScene(int stencilValue, bool sceneData);
	bool BindSceneRestartFB(bool sceneData);
	void RestartSceneOutside(bool sceneData);
	void EndSceneRestart(int stencilValue);
	// at the start of a scene (OpenGLFrameBuffer::SetSceneRenderTarget): back to the first set
	void StartScene();

	// The render pass of the current pipeline image goes on (no other frame buffer was bound since it was drawn): a
	// map drawn in place over it continues that pass (GLPPRenderState::MapInPlace). After the exposure's passes, a
	// copy, a resolve, it would load the image back: the map takes its own pass then.
	bool ImagePassOpen() const { return mImagePassOpen; }
	void SetImagePassOpen(bool open) { mImagePassOpen = open; }
	// the current image is the scene's multisampled render-to-texture frame buffer: a map in place would read and map
	// every sample by itself
	bool CurrentFBMultisampled() const { return !mWindowFrame && mCurrentPipelineTexture == mScenePipe && mSceneSharesPipeline && mMSAAMode == MSAA_RenderToTexture; }

	// MSAA without multisample textures (GLES 3.0): the multisampled G-buffer is resolved into
	// single-sampled textures before SSAO reads it.
	void ResolveSceneData(bool stencil = false);
	// ... and of render-to-texture MSAA where the driver loses a depth texture's contents (gl.msrttDepthLost): only the
	// depth stencil, out of the renderbuffer it is drawn into.
	bool SceneDataMultisampled() const { return mSceneSamples > 1 && mMSAAMode != MSAA_RenderToTexture && !mResolveSceneData; }
	int GetSceneSamples() const { return mSceneSamples > 1 ? mSceneSamples : 1; }
	// Highest sample count offered for the scene (see the definition).
	static int MultisampleLimit();
	static const char *MultisamplePath();
	// After the last use of the pipeline depth buffer in a frame.
	void InvalidatePipelineDepth();
	// GLES: attaches the pipeline depth/stencil buffer (from the render target pool) when depth is
	// cleared into a pipeline frame buffer (HUD models) or the stencil test is turned on while one is
	// bound (2D with stencil); before that the pipeline has none. Clearing a stencil it does not have
	// yet (Draw2D does every frame) needs none. Each call with a pipeline frame buffer bound is a use.
	void EnsurePipelineDepth();
	// GLES, once a frame: the pipeline depth/stencil buffer not used for gl_rtpool_maxage frames
	// (the HUD models are gone) is detached and goes back to the render target pool.
	void ReleaseIdlePipelineDepth();
	// Before leaving the frame's last render pass: the bound scene/pipeline frame buffer's
	// depth/stencil need not be written back.
	void InvalidateBoundDepth();

	void BindCurrentTexture(int index, int filter = GL_NEAREST, int wrap = GL_CLAMP_TO_EDGE);
	void BindCurrentFB();
	bool BindNextFB();
	void NextTexture();

	PPGLFrameBuffer GetCurrentFB() const { return mPipelineFB[mCurrentPipelineTexture]; }

	void BindOutputFB();

	// A window frame (FGLRenderer::BeginFrame: nothing of the frame needs the pipeline): the scene frame buffer's
	// binds go to the window instead, whose clear waits for the first of them. The pipeline keeps its last image
	// where it was (the wipe's start screen reads it: BindImageFB).
	void SetWindowFrame(bool on) { mWindowFrame = on; mWindowClearPending = on; }
	bool WindowFrame() const { return mWindowFrame; }
	// ... and something of it is in the window already: another target drawn now breaks the window's pass
	bool WindowPassStarted() const { return mWindowFrame && !mWindowClearPending; }
	// the frame buffer of the current pipeline image, whatever the frame draws into
	void BindImageFB();

	void BlitToEyeTexture(int eye, bool allowInvalidate=true);
	void BlitFromEyeTexture(int eye);
	void BindEyeTexture(int eye, int texunit);
	int NextEye(int eyeCount);
	int & CurrentEye() { return mCurrentEye; }

	void BindDitherTexture(int texunit);

	void BindShadowMapFB();
	void BindShadowMapTexture(int index);

	int GetWidth() const { return mWidth; }
	int GetHeight() const { return mHeight; }

	int GetSceneWidth() const { return mSceneWidth; }
	int GetSceneHeight() const { return mSceneHeight; }

private:
	void ClearScene();
	// the scene's targets of one set (see CanRestartScene)
	struct SceneSet
	{
		PPGLTexture depthStencilTex, fogTex, normalTex;
		PPGLRenderBuffer multisampleBuf, depthStencilBuf, fogBuf, normalBuf;
		PPGLFrameBuffer fb, dataFB;
	};
	void DeleteSceneSet(SceneSet &set);
	bool MakeOtherScene(bool sceneData);
	void SwapSceneSets();
	void ClearPipeline();
	void ClearEyeBuffers();
	void ClearShadowMap();
	void CreateScene(int width, int height, int samples, bool needsSceneTextures);
	void CreateSceneES(int width, int height, int samples, bool needsSceneTextures);
	void CreatePipeline(int width, int height);
	void CreatePipelineTexture(int index);
	void ReleasePipelineDepth();
	void CreateEyeBuffers(int eye);
	void CreateShadowMap();

	PPGLTexture Create2DTexture(const char *name, GLuint format, int width, int height, const void *data = nullptr);
	PPGLTexture Create2DMultisampleTexture(const char *name, GLuint format, int width, int height, int samples, bool fixedSampleLocations);
	PPGLRenderBuffer CreateRenderBuffer(const char *name, GLuint format, int width, int height);
	PPGLRenderBuffer CreateRenderBuffer(const char *name, GLuint format, int width, int height, int samples);
	PPGLFrameBuffer CreateFrameBuffer(const char *name, PPGLTexture colorbuffer);
	PPGLFrameBuffer CreateFrameBuffer(const char *name, PPGLTexture colorbuffer, PPGLRenderBuffer depthstencil);
	PPGLFrameBuffer CreateFrameBuffer(const char *name, PPGLRenderBuffer colorbuffer, PPGLRenderBuffer depthstencil);
	PPGLFrameBuffer CreateFrameBuffer(const char *name, PPGLTexture colorbuffer0, PPGLTexture colorbuffer1, PPGLTexture colorbuffer2, PPGLTexture depthstencil, bool multisample);
	PPGLFrameBuffer CreateFrameBuffer(const char *name, PPGLRenderBuffer color0, PPGLRenderBuffer color1, PPGLRenderBuffer color2, PPGLRenderBuffer depthstencil);
	PPGLFrameBuffer CreateDepthFrameBuffer(const char *name, PPGLTexture depthstencil);
	PPGLFrameBuffer CreateFrameBufferRTT(const char *name, PPGLTexture colorbuffer, PPGLRenderBuffer depthstencil, int samples);
	PPGLFrameBuffer CreateFrameBufferRTT(const char *name, PPGLTexture colorbuffer0, PPGLTexture colorbuffer1, PPGLTexture colorbuffer2, PPGLTexture depthstencil, PPGLRenderBuffer depthstencilBuf, int samples);
	PPGLRenderBuffer CreateRenderBufferRTT(const char *name, GLuint format, int width, int height, int samples);
	bool CheckFrameBufferCompleteness();
	void ClearFrameBuffer(bool stencil, bool depth);
	void DeleteTexture(PPGLTexture &handle);
	void DeleteRenderBuffer(PPGLRenderBuffer &handle);
	void DeleteFrameBuffer(PPGLFrameBuffer &handle);

	int mWidth = 0;
	int mHeight = 0;
	int mSamples = 0;		// requested count the scene buffers were created for
	int mSceneSamples = 0;	// count they actually have (0: single-sampled)
	int mMaxSamples = 0;	// multisampled renderbuffers
	int mSceneWidth = 0;
	int mSceneHeight = 0;

	static const int NumPipelineTextures = 2;
	int mCurrentPipelineTexture = 0;
	PPGLRenderBuffer mPipelineDepthStencilBuf;
	// GLES: the pipeline depth/stencil buffer comes from the render target pool
	bool mPipelineDepthPooled = false;
	int mPipelineDepthWidth = 0, mPipelineDepthHeight = 0;
	uint64_t mPipelineDepthLastUse = 0;	// GLRenderTargetPool::Frame()

	// Buffers for the scene
	PPGLTexture mSceneMultisampleTex;
	PPGLTexture mSceneDepthStencilTex;
	PPGLTexture mSceneFogTex;
	PPGLTexture mSceneNormalTex;
	PPGLRenderBuffer mSceneMultisampleBuf;
	PPGLRenderBuffer mSceneDepthStencilBuf;
	PPGLRenderBuffer mSceneFogBuf;
	PPGLRenderBuffer mSceneNormalBuf;
	PPGLFrameBuffer mSceneFB;
	PPGLFrameBuffer mSceneDataFB;
	bool mSceneUsesTextures = false;
	// GLES without MSAA: the scene frame buffer draws into pipeline texture mScenePipe itself and is used
	// for everything drawn into that texture afterwards (BindCurrentFB).
	bool mSceneSharesPipeline = false;
	// The pipeline texture the scene's color is in: the scene frame buffers' color attachment (without MSAA, with
	// render-to-texture MSAA), else what it is resolved into (always 0 then). A restart of the scene
	// (BindSceneRestartFB) takes the other one.
	int mScenePipe = 0;
	// the second set of scene targets, made at the first restart of the scene; its frame buffers draw into pipeline
	// texture 1 - mScenePipe
	SceneSet mOtherScene;
	bool mOtherSceneData = false;	// it has its fog and normals (the G-buffer went on in it)
	bool mSceneSetsSwapped = false;
	bool mImagePassOpen = false;
	bool mSceneBoundData = false;	// BindSceneFB's last bind was the G-buffer's frame buffer

	void BindWindow();
	bool mWindowFrame = false;
	bool mWindowClearPending = false;

	// GLES: how the scene is multisampled
	enum EMSAAMode { MSAA_None, MSAA_RenderToTexture, MSAA_Renderbuffers };
	EMSAAMode mMSAAMode = MSAA_None;
	bool mResolveSceneData = false;
	bool mResolveSceneDepth = false;	// render-to-texture: only the depth stencil (gl.msrttDepthLost)
	PPGLFrameBuffer mSceneFogResolveFB;
	PPGLFrameBuffer mSceneNormalResolveFB;
	PPGLFrameBuffer mSceneDepthResolveFB;

	// Effect/HUD buffers
	PPGLTexture mPipelineTexture[NumPipelineTextures];
	PPGLFrameBuffer mPipelineFB[NumPipelineTextures];

	// Eye buffers
	TArray<PPGLTexture> mEyeTextures;
	TArray<PPGLFrameBuffer> mEyeFBs;
	int mCurrentEye = 0;

	// Shadow map texture
	PPGLTexture mShadowMapTexture;
	PPGLFrameBuffer mShadowMapFB;
	int mCurrentShadowMapSize = 0;

	PPGLTexture mDitherTexture;

	static bool FailedCreate;

	friend class GLPPRenderState;
};

}
