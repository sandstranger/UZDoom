/*
** gles_renderer.h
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
#include "gles_renderbuffers.h"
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
class BoneBuffer;
class DPSprite;
class FGLRenderBuffers;
class FGL2DDrawer;
class SWSceneDrawer;
class HWViewpointBuffer;
struct FRenderViewpoint;

namespace OpenGLESRenderer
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
	FSamplerManager* mSamplerManager = nullptr;
	unsigned int mFBID = 0;
	unsigned int mStencilValue = 0;

	int mOldFBID = 0;

	FGLRenderBuffers *mBuffers = nullptr;
	FGLRenderBuffers *mScreenBuffers = nullptr;
	FGLRenderBuffers *mSaveBuffers = nullptr;	// only while a savegame picture is rendered
	FPresentShader *mPresentShader = nullptr;

	//FRotator mAngles;

	FGLRenderer(OpenGLFrameBuffer *fb);
	~FGLRenderer() ;

	void Initialize(int width, int height);

	void ClearBorders();

	void PresentStereo();
	void RenderScreenQuad();
	void PostProcessScene(int fixedcm, float flash, const std::function<void()> &afterBloomDrawEndScene2D);
	void BlurScene(float gameinfobluramount);
	void ClearTonemapPalette();

	void CopyToBackbuffer(const IntRect *bounds, bool applyGamma);
	void DrawPresentTexture(const IntRect &box, bool applyGamma);
	// A window frame's brightness, contrast and saturation: one draw at the end of the window's pass that reads each
	// pixel where it is (framebuffer fetch); false when it drew nothing
	bool ColorMapWindowInPlace();
	// how much of the frame about to be drawn can go into the window (BeginFrame): 2 all of it, 1 the last pass of its
	// post process and what follows it (the window tail), 3 the menu's blur and what follows it, 0 nothing
	int WindowOutputWanted();
	bool mWindowTailWanted = false;	// this frame's post process may end in the window (PPRenderState::FinalOutputToWindow)
	bool mWindowBlurWanted = false;	// the menu's blur may
	bool mNext2DCoversScreen = false;	// NextFrameCoversScreen: the next Draw2D clears its target first
	bool mForceFrameTarget = false;	// the frame a wipe starts in: its end screen is read from the scene texture
	int mFramesSinceTarget = 0;
	unsigned int mFetchPresentProgram = 0;	// ColorMapWindowInPlace's
	int mFetchPresentUniforms[5] = {};
	bool mFetchPresentFailed = false;
	void Flush();
	void FinishFrameInPipeline();	// a wipe's end screen: Flush without the copy to the window
	void BeginFrame();

	bool StartOffscreen();
	void EndOffscreen();

	void BindToFrameBuffer(FTexture* tex, bool depthStencil = true);

	// Selaco's master lightmaps (the light groups are composited into them, the walls and flats sample them):
	// a 2D array texture (gles.lightmapArrays) or one 2D texture per master (the GLES 2.0 path, up to
	// gles.lightmapUnitCount), on the units from gles.lightmapUnit
	void CreateLightmaps(int width, int height, int count);
	void DeleteLightmaps();
	void BindLightmaps();		// where they are not bound yet (the material binding unbinds every unit)
	bool LightmapsActive() const { return mLightMapCount > 0 && !mInLightmapPass; }
	unsigned int mLightMapArray = 0;
	bool mLightMapArrayBound = false;
	unsigned int mLightMapTextures[4] = {};
	int mLightMapWidth = 0;
	int mLightMapHeight = 0;
	int mLightMapCount = 0;		// the masters there are textures for
	bool mInLightmapPass = false;

private:
	// Camera views: depth/stencil from the render target pool while one renders.
	void AttachOffscreenDepth(int width, int height);
	void ReleaseOffscreenDepth();
	unsigned int mOffscreenDepth = 0;
	unsigned int mOffscreenStencil = 0;	// separate stencil without packed depth/stencil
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
