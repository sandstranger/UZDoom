/*
** gl_renderer.h
**
** Renderer interface
**
**---------------------------------------------------------------------------
**
** Copyright 2005-2020 Christoph Oelckers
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

#ifndef __GL_RENDERER_H
#define __GL_RENDERER_H

#include "v_video.h"
#include "vectors.h"
#include "matrix.h"
#include "gl_renderbuffers.h"
#include <functional>

#ifdef _MSC_VER
#pragma warning(disable:4244)
#endif

struct particle_t;
class FCanvasTexture;
class FFlatVertexBuffer;
class FSkyVertexBuffer;
class HWPortal;
class FLightBuffer;
class DPSprite;
class FGLRenderBuffers;
class FGL2DDrawer;
class SWSceneDrawer;
class HWViewpointBuffer;
struct FRenderViewpoint;

namespace OpenGLRenderer
{
	class FHardwareTexture;
	class FShaderManager;
	class FSamplerManager;
	class OpenGLFrameBuffer;
	class FPresentShaderBase;
	class FPresentShader;
	class FPresent3DCheckerShader;
	class FPresent3DColumnShader;
	class FPresent3DRowShader;
	class FShadowMapShader;

class FGLRenderer
{
public:

	OpenGLFrameBuffer *framebuffer;
	int mMirrorCount = 0;
	int mPlaneMirrorCount = 0;
	FShaderManager *mShaderManager = nullptr;
	FSamplerManager *mSamplerManager = nullptr;
	unsigned int mFBID;
	unsigned int mVAOID;
	unsigned int mStencilValue = 0;

	int mOldFBID;

	FGLRenderBuffers *mBuffers = nullptr;
	FGLRenderBuffers *mScreenBuffers = nullptr;
	FGLRenderBuffers *mSaveBuffers = nullptr;
	FPresentShader *mPresentShader = nullptr;
	FPresent3DCheckerShader *mPresent3dCheckerShader = nullptr;
	FPresent3DColumnShader *mPresent3dColumnShader = nullptr;
	FPresent3DRowShader *mPresent3dRowShader = nullptr;
	FShadowMapShader *mShadowMapShader = nullptr;

	int mLightMapID = 0;
	int mLightMapWidth = 0;
	int mLightMapHeight = 0;
	int mLightMapSliceCount = 0;

	//FRotator mAngles;

	FGLRenderer(OpenGLFrameBuffer *fb);
	~FGLRenderer() ;

	void Initialize(int width, int height);

	void ClearBorders();

	void PresentStereo();
	void RenderScreenQuad();
	void PostProcessScene(int fixedcm, float flash, const std::function<void()> &afterBloomDrawEndScene2D);
	void AmbientOccludeScene(float m5, bool gbufferDone);
	void ClearTonemapPalette();
	void BlurScene(float gameinfobluramount, bool force = false);
	void CopyToBackbuffer(const IntRect *bounds, bool applyGamma);
	void DrawPresentTexture(const IntRect &box, bool applyGamma);
	void Flush();
	void FinishFrameInPipeline();	// a wipe's end screen: Flush without the copy to the window
	void BeginFrame();

	// Window frames (gl_postprocess.cpp): how much of the frame about to be drawn can go into the window (2 all of
	// it, 1 the last pass of its post process and what follows it: the window tail, 3 the menu's blur and what follows
	// it, 0 nothing), and the present's colour mapping, which a window frame draws at the end of its pass reading each
	// pixel where it is (framebuffer fetch). False when it drew nothing.
	int WindowOutputWanted();
	bool mWindowTailWanted = false;	// this frame's post process may end in the window (PPRenderState::FinalOutputToWindow)
	bool mWindowBlurWanted = false;	// the menu's blur may
	bool ColorMapWindowInPlace();
	bool mNext2DCoversScreen = false;	// NextFrameCoversScreen: the next Draw2D clears its target first
	bool mForceFrameTarget = false;	// the frame a wipe starts in: its end screen is read from the pipeline
	int mFramesSinceTarget = 0;
	unsigned int mFetchProgram = 0;	// the colour mapping
	int mFetchUniforms[8] = {};
	bool mFetchFailed = false;

	bool StartOffscreen();
	void EndOffscreen();

	void BindToFrameBuffer(FTexture* tex, bool depthStencil = true);

private:
	// Camera views: depth/stencil from the render target pool while one renders.
	void AttachOffscreenDepth(int width, int height);
	void ReleaseOffscreenDepth();
	unsigned int mOffscreenDepth = 0;
	int mOffscreenDepthWidth = 0, mOffscreenDepthHeight = 0;

	bool QuadStereoCheckInitialRenderContextState();
	void PresentAnaglyph(bool r, bool g, bool b);
	void PresentSideBySide(int);
	void PresentTopBottom();
	void prepareInterleavedPresent(FPresentShaderBase& shader);
	void PresentColumnInterleaved();
	void PresentRowInterleaved();
	void PresentCheckerInterleaved();
	void PresentQuadStereo();

};

struct TexFilter_s
{
	int minfilter;
	int magfilter;
	bool mipmapping;
} ;


extern FGLRenderer *GLRenderer;

}
#endif
