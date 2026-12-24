/*
** gl_renderer.cpp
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

#include "gl_system.h"
#include "files.h"
#include "v_video.h"
#include "m_png.h"
#include "filesystem.h"
#include "i_time.h"
#include "cmdlib.h"
#include "version.h"
#include "gl_interface.h"
#include "gl_framebuffer.h"
#include "hw_cvars.h"
#include "gl_debug.h"
#include "gl_renderer.h"
#include "gl_renderstate.h"
#include "gl_renderbuffers.h"
#include "gl_shaderprogram.h"
#include "flatvertices.h"
#include "gl_samplers.h"
#include "hw_lightbuffer.h"
#include "r_videoscale.h"
#include "model.h"
#include "gl_postprocessstate.h"
#include "gl_buffers.h"
#include "texturemanager.h"
#ifdef ANDROID
#include "SwappyController.h"
#endif

EXTERN_CVAR(Int, screenblocks)

CUSTOM_CVAR(Int, gl_max_transfer_threads, 2, CVAR_ARCHIVE | CVAR_GLOBALCONFIG | CVAR_NOINITCALL)
{
	if (self < 0) self = 0;
	else if (self > 4) self = 4;

	Printf("This won't take effect until " GAMENAME " is restarted.\n");
}

namespace OpenGLRenderer
{

//===========================================================================
//
// Renderer interface
//
//===========================================================================

//-----------------------------------------------------------------------------
//
// Initialize
//
//-----------------------------------------------------------------------------

FGLRenderer::FGLRenderer(OpenGLFrameBuffer *fb)
{
	framebuffer = fb;
}

void FGLRenderer::Initialize(int width, int height)
{
	mScreenBuffers = new FGLRenderBuffers();
	mSaveBuffers = new FGLRenderBuffers();
	mBuffers = mScreenBuffers;
	mPresentShader = new FPresentShader();
	mPresent3dCheckerShader = new FPresent3DCheckerShader();
	mPresent3dColumnShader = new FPresent3DColumnShader();
	mPresent3dRowShader = new FPresent3DRowShader();
	mShadowMapShader = new FShadowMapShader();

	// needed for the core profile, because someone decided it was a good idea to remove the default VAO.
	glGenVertexArrays(1, &mVAOID);
	glBindVertexArray(mVAOID);
	FGLDebug::LabelObject(GL_VERTEX_ARRAY, mVAOID, "FGLRenderer.mVAOID");
	// OpenGL ES 3.2: the vertex array object holds no attribute format yet
	if (gl.esversion > 0) GLVertexBuffer::ResetBindingState();

	mFBID = 0;
	mOldFBID = 0;

	mShaderManager = new FShaderManager;
	mSamplerManager = new FSamplerManager(framebuffer->isIntelArc());
}

FGLRenderer::~FGLRenderer()
{
	FlushModels();
	TexMan.FlushAll();
	if (mShaderManager != nullptr) delete mShaderManager;
	if (mSamplerManager != nullptr) delete mSamplerManager;
	if (mFBID != 0) glDeleteFramebuffers(1, &mFBID);
	if (mVAOID != 0)
	{
		glBindVertexArray(0);
		glDeleteVertexArrays(1, &mVAOID);
	}
	if (mBuffers) delete mBuffers;
	if (mSaveBuffers) delete mSaveBuffers;
	if (mFetchProgram != 0) glDeleteProgram(mFetchProgram);
	GLPPRenderState::ClearMaps();
	if (mPresentShader) delete mPresentShader;
	if (mPresent3dCheckerShader) delete mPresent3dCheckerShader;
	if (mPresent3dColumnShader) delete mPresent3dColumnShader;
	if (mPresent3dRowShader) delete mPresent3dRowShader;
	if (mShadowMapShader) delete mShadowMapShader;
}

//===========================================================================
//
//
//
//===========================================================================

bool FGLRenderer::StartOffscreen()
{
#ifdef ANDROID
	if (mBuffers->WindowPassStarted()) SwappyWindowPassBroken();
#endif
	bool firstBind = (mFBID == 0);
	if (mFBID == 0)
		glGenFramebuffers(1, &mFBID);
	glGetIntegerv(GL_FRAMEBUFFER_BINDING, &mOldFBID);
	glBindFramebuffer(GL_FRAMEBUFFER, mFBID);
	if (firstBind)
		FGLDebug::LabelObject(GL_FRAMEBUFFER, mFBID, "OffscreenFB");
	return true;
}

//===========================================================================
//
//
//
//===========================================================================

void FGLRenderer::EndOffscreen()
{
	if (mOffscreenDepth)
	{
		glBindFramebuffer(GL_FRAMEBUFFER, mFBID);
		ReleaseOffscreenDepth();
	}
	glBindFramebuffer(GL_FRAMEBUFFER, mOldFBID);
}

//===========================================================================
//
// Camera views: one depth/stencil buffer per size from the render target
// pool, shared by all camera textures of that size (they render one after
// another and each view clears it first). After the view it is invalidated -
// a tiler does not write it back - and returned.
//
//===========================================================================

void FGLRenderer::AttachOffscreenDepth(int width, int height)
{
	ReleaseOffscreenDepth();
	mOffscreenDepth = GLRenderTargetPool::AcquireRenderbuffer(GL_DEPTH24_STENCIL8, width, height);
	mOffscreenDepthWidth = width;
	mOffscreenDepthHeight = height;
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, mOffscreenDepth);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, mOffscreenDepth);
}

void FGLRenderer::ReleaseOffscreenDepth()
{
	if (!mOffscreenDepth) return;
	if (gl.flags & RFL_INVALIDATE_BUFFER)
	{
		static const GLenum attachments[] = { GL_DEPTH_ATTACHMENT, GL_STENCIL_ATTACHMENT };
		glInvalidateFramebuffer(GL_FRAMEBUFFER, 2, attachments);
	}
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, 0);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, 0);
	GLRenderTargetPool::ReleaseRenderbuffer(mOffscreenDepth, GL_DEPTH24_STENCIL8, mOffscreenDepthWidth, mOffscreenDepthHeight);
	mOffscreenDepth = 0;
}

//===========================================================================
//
//
//
//===========================================================================

void FGLRenderer::BindToFrameBuffer(FTexture *tex, bool depthStencil)
{
	auto BaseLayer = static_cast<FHardwareTexture*>(tex->GetHardwareTexture(0, 0));
	// must create the hardware texture first
	BaseLayer->BindOrCreate(tex, 0, 0, 0, 0);
	FHardwareTexture::Unbind(0);
	gl_RenderState.ClearLastMaterial();
	BaseLayer->BindToFrameBuffer(tex->GetWidth(), tex->GetHeight());
	// (a 2D canvas without stencil drawing has none: nothing for the pass to load or store)
	if (depthStencil)
		AttachOffscreenDepth(FHardwareTexture::GetTexDimension(tex->GetWidth()), FHardwareTexture::GetTexDimension(tex->GetHeight()));
}

//===========================================================================
//
//
//
//===========================================================================

void FGLRenderer::BeginFrame()
{
	mScreenBuffers->Setup(screen->mScreenViewport.width, screen->mScreenViewport.height, screen->mSceneViewport.width, screen->mSceneViewport.height);
	// mSaveBuffers are set up by SetSaveBuffers when a savegame picture is rendered.
	// Straight into the window when nothing of the frame needs the pipeline, or from the last pass of its post process
	// on (gl_postprocess.cpp)
	const int windowOutput = WindowOutputWanted();
	mScreenBuffers->SetWindowFrame(windowOutput == 2);
	mLastFrameInWindow = windowOutput == 2;
	mWindowTailWanted = windowOutput == 1;
	mWindowBlurWanted = windowOutput == 3;
}

}
