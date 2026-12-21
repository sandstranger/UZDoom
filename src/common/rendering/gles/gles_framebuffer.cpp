/*
** gles_framebuffer.cpp
**
** Implementation of non-hardware specific parts of the frame buffer
**
**---------------------------------------------------------------------------
**
** Copyright 2010-2020 Christoph Oelckers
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

#include "gles_system.h"
#include "v_video.h"
#include "m_png.h"
#include "version.h"

#include "i_time.h"

#include "gles_framebuffer.h"
#include "gles_renderer.h"
#include "gles_samplers.h"
#include "gles_renderbuffers.h"
#include "hw_clock.h"
#include "hw_vrmodes.h"
#include "hw_skydome.h"
#include "hw_viewpointbuffer.h"
#include "hw_lightbuffer.h"
#include "hw_bonebuffer.h"
#include "gles_shaderprogram.h"
#include "r_videoscale.h"
#include "gles_buffers.h"
#include "gles_postprocessstate.h"
#include "v_draw.h"
#include "printf.h"
#include "gles_hwtexture.h"

#include "flatvertices.h"
#include "hw_cvars.h"
#include "hw_batching.h"
#include "hw_passtrace.h"

void *gl_GetESProcAddress(const char *name);	// gl_interface.cpp
#include "hw_programcache.h"
#include "selaco.h"
#include "hw_shadowmap_texpath.h"

EXTERN_CVAR (Bool, vid_vsync)
EXTERN_CVAR(Int, gl_tonemap)
EXTERN_CVAR(Bool, cl_capfps)
EXTERN_CVAR(Int, gl_pipeline_depth);

EXTERN_CVAR(Bool, gl_sort_textures);

extern bool vid_hdr_active;

namespace OpenGLESRenderer
{
	FGLRenderer *GLRenderer;

	// the dynamic lights' shadow maps (hw_shadowmap_texpath.h)
	static HWShadowMapTexPath shadowTexPath;
	// [1]: the dirty rows in one instanced draw (RowsVertexShader), [0]: a scissored screen quad per run of rows
	static FShaderProgram *shadowTexShader[2] = { nullptr, nullptr };
	static GLint shadowTexQualityLoc[2] = { -1, -1 }, shadowTexNodesLoc[2] = { -1, -1 };

//==========================================================================
//
//
//
//==========================================================================

OpenGLFrameBuffer::OpenGLFrameBuffer(void *hMonitor, bool fullscreen) :
	Super(hMonitor, fullscreen)
{
	// SetVSync needs to be at the very top to workaround a bug in Nvidia's OpenGL driver.
	// If wglSwapIntervalEXT is called after glBindFramebuffer in a frame the setting is not changed!
	Super::SetVSync(vid_vsync);
	FHardwareTexture::InitGlobalState();

	// Make sure all global variables tracking OpenGL context state are reset..
	gl_RenderState.Reset();

	GLRenderer = nullptr;
}

OpenGLFrameBuffer::~OpenGLFrameBuffer()
{
	PPResource::ResetAll();
	gl_RenderState.ReleaseBatchResources();

	if (mVertexData != nullptr) delete mVertexData;
	if (mSkyData != nullptr) delete mSkyData;
	if (mViewpoints != nullptr) delete mViewpoints;
	if (mLights != nullptr) delete mLights;
	if (mBones != nullptr) delete mBones;
	mShadowMap.Reset();
	shadowTexPath.Destroy();
	for (auto &program : shadowTexShader)
	{
		delete program;
		program = nullptr;
	}

	if (GLRenderer)
	{
		delete GLRenderer;
		GLRenderer = nullptr;
	}
}

//==========================================================================
//
// Initializes the GL renderer
//
//==========================================================================

void OpenGLFrameBuffer::InitializeState()
{
	static bool first=true;

	mPipelineNbr = gl_pipeline_depth == 0? min(4, HW_MAX_PIPELINE_BUFFERS) : clamp(*gl_pipeline_depth, 1, HW_MAX_PIPELINE_BUFFERS);
	mPipelineType = 1;

	InitGLES();
	GLVertexBuffer::ResetBindingState();	// GLES 3.2 mode: the new context's vertex array object holds no formats yet

	// Move some state to the framebuffer object for easier access.
	hwcaps = gles.flags;
	vendorstring = gles.vendorstring;

	// The MSAA menu only offers the sample counts this device renders the scene with.
	V_SetMultisampleLimit(FGLRenderBuffers::MultisampleLimit(), FGLRenderBuffers::MultisamplePath());

	glDepthFunc(GL_LESS);

	glEnable(GL_DITHER);
	glDisable(GL_CULL_FACE);
	glDisable(GL_POLYGON_OFFSET_FILL);

	glEnable(GL_BLEND);
	if (gles.depthClampAvailable) glEnable(GL_DEPTH_CLAMP);

	glDisable(GL_DEPTH_TEST);

	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

	glClearColor(0.0f, 0.0f, 0.0f, 0.0f);

	glClearDepthf(1.0f);

	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

	SetViewportRects(nullptr);

	mVertexData = new FFlatVertexBuffer(GetWidth(), GetHeight(), mPipelineNbr);
	mSkyData = new FSkyVertexBuffer;
	mViewpoints = new HWViewpointBuffer(mPipelineNbr);
	mLights = new FLightBuffer(mPipelineNbr);
	mBones = new BoneBuffer(mPipelineNbr);
	const uint64_t rendererNS = I_nsTime();
	GLRenderer = new FGLRenderer(this);
	GLRenderer->Initialize(GetWidth(), GetHeight());
	if (g_SelacoMode) Printf("  renderer set up (shader manager, buffers) %.0f ms\n", (I_nsTime() - rendererNS) / 1e6);
	static_cast<GLDataBuffer*>(mLights->GetBuffer())->BindBase();
	static_cast<GLDataBuffer*>(mBones->GetBuffer())->BindBase();
	// the shader variants earlier runs built on first use come from the binary cache now
	GLRenderer->mShaderManager->PrewarmVariants();
}

//==========================================================================
//
// Updates the screen
//
//==========================================================================

void OpenGLFrameBuffer::Update()
{
	twoD.Reset();
	Flush3D.Reset();

	Flush3D.Clock();
	GLRenderer->Flush();
	Flush3D.Unclock();

	Swap();
	Super::Update();
}

void OpenGLFrameBuffer::CopyScreenToBuffer(int width, int height, uint8_t* scr)
{
	IntRect bounds;
	bounds.left = 0;
	bounds.top = 0;
	bounds.width = width;
	bounds.height = height;
	GLRenderer->CopyToBackbuffer(&bounds, true);

	// strictly speaking not needed as the glReadPixels should block until the scene is rendered, but this is to safeguard against shitty drivers
#ifndef ANDROID	
	glFinish();
#endif	
#ifdef ANDROID //karin: glReadPixels using GL_RGBA
	uint8_t* scr4 = (uint8_t *)calloc(width * height * 4, 1);
	glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, scr4);
	for(int y = 0; y < height; y++)
	{
		for(int x = 0; x < width; x++)
		{
			int index = width * y + x;
			int srcIndex = index * 3;
			int src4Index = index * 4;
			scr[srcIndex] = scr4[src4Index];
			scr[srcIndex + 1] = scr4[src4Index + 1];
			scr[srcIndex + 2] = scr4[src4Index + 2];
		}
	}
	free(scr4);
#else
	glReadPixels(0, 0, width, height, GL_RGB, GL_UNSIGNED_BYTE, scr);
#endif
}

//===========================================================================
//
// Camera texture rendering
//
//===========================================================================

// The first view into a canvas or camera texture: the texture holds nothing defined yet, so its pass starts with a
// clear to transparent black (what drivers give a new texture) instead of loading it. Doom CE's three 1x1 shader canvases
// loaded their new textures after every level start (the title loop's demos: 3 colour loads in the frame).
// the bound frame buffer's colour cleared to transparent black: whole, whatever the scissor, mask and clear colour
static void ClearBoundColor()
{
	GLboolean scissor, mask[4];
	GLfloat color[4];
	glGetBooleanv(GL_SCISSOR_TEST, &scissor);
	glGetBooleanv(GL_COLOR_WRITEMASK, mask);
	glGetFloatv(GL_COLOR_CLEAR_VALUE, color);
	glDisable(GL_SCISSOR_TEST);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	glClearColor(0, 0, 0, 0);
	glClear(GL_COLOR_BUFFER_BIT);
	glClearColor(color[0], color[1], color[2], color[3]);
	glColorMask(mask[0], mask[1], mask[2], mask[3]);
	if (scissor) glEnable(GL_SCISSOR_TEST);
}

static void ClearNewViewTexture(FCanvasTexture* tex)
{
	auto hw = tex->SystemTextures.GetHardwareTexture(0, 0);
	if (!hw || hw->viewContentWritten) return;
	hw->viewContentWritten = true;
	ClearBoundColor();
}

void OpenGLFrameBuffer::RenderTextureView(FCanvasTexture* tex, std::function<void(IntRect &)> renderFunc, bool depthStencil)
{
	GLRenderer->StartOffscreen();
	GLRenderer->BindToFrameBuffer(tex, depthStencil);
	ClearNewViewTexture(tex);

	IntRect bounds;
	bounds.left = bounds.top = 0;
	bounds.width = FHardwareTexture::GetTexDimension(tex->GetWidth());
	bounds.height = FHardwareTexture::GetTexDimension(tex->GetHeight());

	renderFunc(bounds);
	GLRenderer->EndOffscreen();

	tex->SetUpdated(true);
	static_cast<OpenGLFrameBuffer*>(screen)->camtexcount++;
}

//===========================================================================
//
// Selaco's lightmaps: the master lightmaps of a level (their contents come
// from P_RenderLightGroups, through RenderLightmapSlice)
//
//===========================================================================

void OpenGLFrameBuffer::InitLightmap(IVector2 LMTextureSize, int LMTextureCount, TArray<uint8_t>& LMTextureData, bool LMCompressed)
{
	if (LMTextureData.Size() > 0)
	{
		GLRenderer->CreateLightmaps(LMTextureSize.X, LMTextureSize.Y, LMTextureCount);
		LMTextureData.Reset(); // We no longer need this, release the memory
	}
	else
	{
		GLRenderer->DeleteLightmaps();	// a level without them: not kept (a few hundred MB on some levels)
	}
	gl_RenderState.ClearLastMaterial();
}

void OpenGLFrameBuffer::RenderLightmapSlice(int slice, std::function<void(IntRect&)> renderFunc)
{
	if (slice < 0 || slice >= GLRenderer->mLightMapCount)
		return;

	GLRenderer->StartOffscreen();
	gl_RenderState.ClearLastMaterial();
	if (gles.lightmapArrays)
		glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GLRenderer->mLightMapArray, 0, slice);
	else
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, GLRenderer->mLightMapTextures[slice], 0);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, 0);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, 0);

	IntRect bounds;
	bounds.left = bounds.top = 0;
	bounds.width = GLRenderer->mLightMapWidth;
	bounds.height = GLRenderer->mLightMapHeight;

	// (the composite shaders do not sample the master lightmaps: the one drawn to is attached)
	GLRenderer->mInLightmapPass = true;
	renderFunc(bounds);
	GLRenderer->mInLightmapPass = false;

	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
	GLRenderer->EndOffscreen();
	gl_RenderState.ClearLastMaterial();
}

//===========================================================================
//
//
//
//===========================================================================

const char* OpenGLFrameBuffer::DeviceName() const
{
	return gles.modelstring;
}

//==========================================================================
//
// Swap the buffers
//
//==========================================================================


void OpenGLFrameBuffer::Swap()
{
	BatchStatsEndFrame();
	// a pipeline depth/stencil buffer no longer used (HUD models gone) goes back to the render target pool
	if (GLRenderer && GLRenderer->mScreenBuffers) GLRenderer->mScreenBuffers->ReleaseIdlePipelineDepth();
	if (GLRenderer && GLRenderer->mBuffers && GLRenderer->mBuffers != GLRenderer->mScreenBuffers) GLRenderer->mBuffers->ReleaseIdlePipelineDepth();
	GLESRenderTargetPool::FrameEnd();
	ProgramBinaryCache::ProcessPendingTrim();
#ifdef ANDROID
	// The window's depth/stencil are never read: don't let a tiler write them back.
	if (gles.invalidateFramebuffer || gles.pDiscardFramebuffer)
	{
		typedef void (APIENTRY *DISCARDFB)(GLenum, GLsizei, const GLenum *);
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		static const GLenum attachments[] = { 0x1801 /* GL_DEPTH(_EXT) */, 0x1802 /* GL_STENCIL(_EXT) */ };
		if (gles.invalidateFramebuffer) glInvalidateFramebuffer(GL_FRAMEBUFFER, 2, attachments);
		else ((DISCARDFB)gles.pDiscardFramebuffer)(GL_FRAMEBUFFER, 2, attachments);
	}
#endif
	// gl_passtrace: the render passes a tiler runs for the frame (hw_passtrace.h), hooked and unhooked between frames
	if (gles.esVersion > 0)
	{
		if (PassTrace::Installed()) PassTrace::EndFrame();
		if (PassTrace::Wanted() != PassTrace::Installed())
		{
			if (PassTrace::Installed()) PassTrace::Unhook();
			else
			{
				PassTrace::Begin(gl_GetESProcAddress);
				PassTrace::HookLoader();
				PassTrace::Hook("glFramebufferTexture2DMultisampleEXT", &gles.pFramebufferTexture2DMultisample);
				PassTrace::Hook("glDiscardFramebufferEXT", &gles.pDiscardFramebuffer);
				PassTrace::Hook("glMultiDrawArraysIndirectEXT", &gles.pMultiDrawArraysIndirect);
				PassTrace::Hook("glMultiDrawElementsIndirectEXT", &gles.pMultiDrawElementsIndirect);
			}
		}
	}

	Finish.Reset();
	Finish.Clock();

	mVertexData->DropSync();
	gl_RenderState.EndStreamFrame();	// fence of the instance/index stream region this frame wrote

	FPSLimit();
	SwapBuffers();

	mVertexData->NextPipelineBuffer();
	mVertexData->WaitSync();
	gl_RenderState.BeginStreamFrame();

	Finish.Unclock();
	camtexcount = 0;
	FHardwareTexture::UnbindAll();
	gl_RenderState.ClearLastMaterial();
}

//==========================================================================
//
// Enable/disable vertical sync
//
//==========================================================================

void OpenGLFrameBuffer::SetVSync(bool vsync)
{
	Super::SetVSync(vsync);
}

//===========================================================================
//
//
//===========================================================================

void OpenGLFrameBuffer::SetTextureFilterMode()
{
	if (GLRenderer != nullptr && GLRenderer->mSamplerManager != nullptr) GLRenderer->mSamplerManager->SetTextureFilterMode();
}

IHardwareTexture *OpenGLFrameBuffer::CreateHardwareTexture(int numchannels)
{
	return new FHardwareTexture(numchannels);
}

bool OpenGLFrameBuffer::UploadsBySource(FTexture *tex, int translation, int scaleflags, bool noMips)
{
	return FHardwareTexture::HasASTCSource(tex, translation, scaleflags, noMips);
}

void OpenGLFrameBuffer::PrecacheMaterial(FMaterial *mat, int translation)
{
	if (mat->Source()->GetUseType() == ETextureType::SWCanvas) return;

	int numLayers = mat->NumLayers();
	MaterialLayerInfo* layer;
	auto base = static_cast<FHardwareTexture*>(mat->GetLayer(0, translation, &layer));

	if (base->BindOrCreate(layer->layerTexture, 0, CLAMP_NONE, translation, layer->scaleFlags))
	{
		for (int i = 1; i < numLayers; i++)
		{
			auto systex = static_cast<FHardwareTexture*>(mat->GetLayer(i, 0, &layer));
			systex->BindOrCreate(layer->layerTexture, i, CLAMP_NONE, 0, layer->scaleFlags);
		}
	}
	// unbind everything.
	FHardwareTexture::UnbindAll();
	gl_RenderState.ClearLastMaterial();
}

IVertexBuffer *OpenGLFrameBuffer::CreateVertexBuffer()
{
	return new GLVertexBuffer;
}

IIndexBuffer *OpenGLFrameBuffer::CreateIndexBuffer()
{
	return new GLIndexBuffer;
}

IDataBuffer *OpenGLFrameBuffer::CreateDataBuffer(int bindingpoint, bool ssbo, bool needsresize)
{
	return new GLDataBuffer(bindingpoint, ssbo);
}


void OpenGLFrameBuffer::SetViewportRects(IntRect *bounds)
{
	Super::SetViewportRects(bounds);
	if (!bounds)
	{
		auto vrmode = VRMode::GetVRMode(true);
		vrmode->AdjustViewport(this);
	}
}


FRenderState* OpenGLFrameBuffer::RenderState()
{
	return &gl_RenderState;
}


void OpenGLFrameBuffer::FirstEye()
{
	//GLRenderer->mBuffers->CurrentEye() = 0;  // always begin at zero, in case eye count changed
}

void OpenGLFrameBuffer::NextEye(int eyecount)
{
	//GLRenderer->mBuffers->NextEye(eyecount);
}

void OpenGLFrameBuffer::SetSceneRenderTarget(bool useSSAO)
{
#ifndef NO_RENDER_BUFFER
	GLRenderer->mBuffers->BindSceneFB(useSSAO);
#endif
}



void OpenGLFrameBuffer::WaitForCommands(bool finish)
{
#ifdef __ANDROID__
	// No glFinish on the phone: it ends the tile pass and waits for the whole GPU. The callers (a level's geometry
	// copied into every pipeline buffer, the save picture) rewrite the buffers of frames still drawing; those frames'
	// fences went to the GPU with their swaps, so waiting on them flushes nothing. The light, bone and viewpoint
	// buffers turn with the same frames.
	if (mVertexData) mVertexData->WaitAllSyncs();
#else
	glFinish();
#endif
}

//===========================================================================
//
// The savegame picture gets render buffers of its own size, as on the GL
// renderer. In a corner of the screen sized ones the post-process passes
// (tonemap, FXAA, lens, custom shaders...) would squeeze their whole input
// texture - the full screen - into the picture: black with a tiny image.
// Created only for the picture and released right after it.
//
//===========================================================================

void OpenGLFrameBuffer::SetSaveBuffers(bool yes)
{
	if (!GLRenderer) return;
	if (yes)
	{
		if (!GLRenderer->mSaveBuffers) GLRenderer->mSaveBuffers = new FGLRenderBuffers();
		GLRenderer->mSaveBuffers->Setup(SAVEPICWIDTH, SAVEPICHEIGHT, SAVEPICWIDTH, SAVEPICHEIGHT);
		GLRenderer->mBuffers = GLRenderer->mSaveBuffers;
	}
	else
	{
		GLRenderer->mBuffers = GLRenderer->mScreenBuffers;
		delete GLRenderer->mSaveBuffers;	// its render targets go back to the pool
		GLRenderer->mSaveBuffers = nullptr;
	}
}


//===========================================================================
//
//
//
//===========================================================================

bool OpenGLFrameBuffer::ShadowMapsSupported()
{
	// (the instanced program failing keeps the shadows: the scissored one takes over)
	return gles.shadowMaps && (!shadowTexShader[0] || !shadowTexShader[0]->Failed());
}

//==========================================================================
//
// The dynamic lights' shadow maps: the lights in view that changed are traced into their rows of an R32F texture
// (hw_shadowmap_texpath.h, shaders/pp/shadowmap_tex.fp), sampled by the material shaders' light functions
//
//==========================================================================

void OpenGLFrameBuffer::UpdateShadowMap()
{
	mShadowMap.SetStorageBuffers(false);
	mShadowMap.SetRows(HWShadowMapTexPath::ROWS);

	// the rows are picked on the CPU; GL work (and the state guard's queries) only in a frame that changes something
	const bool fresh = shadowTexPath.shadowTex == 0 || shadowTexPath.width != gl_shadowmap_quality;
	if (fresh) mShadowMap.InvalidateRows();
	if (mShadowMap.PerformUpdate())
	{
		const bool treeUpload = mShadowMap.TreeChanged() || shadowTexPath.nodesTex == 0;
		auto &dirty = mShadowMap.DirtyRows();
		if (fresh || treeUpload || dirty.Size() > 0)
		{
			FGLPostProcessState savedState;
			savedState.SaveTextureBindings(3);
			if (fresh) shadowTexPath.Prepare(gl_shadowmap_quality);
			if (treeUpload) shadowTexPath.UploadTree(mShadowMap.Tree());
			if (dirty.Size() > 0)
			{
				shadowTexPath.UploadLights(mShadowMap.LightData());
				// the instanced program, or the scissored one (gl_shadowmap_instancing off, or the instanced one failed)
				auto compile = [](int instanced)
				{
					if (shadowTexShader[instanced]) return;
					// desktop GLSL like the post-process effects (converted to GLSL ES 3.20)
					auto shader = shadowTexShader[instanced] = new FShaderProgram();
					shader->SetDesktopGLSL(true);
					if (instanced) shader->Compile(FShaderProgram::Vertex, "shadowmap_rows.vp", HWShadowMapTexPath::RowsVertexShader, "", 330);
					else shader->Compile(FShaderProgram::Vertex, "shaders/pp/screenquad.vp", "", 330);
					shader->Compile(FShaderProgram::Fragment, "shaders/pp/shadowmap_tex.fp", "", 330);
					shader->Link(instanced ? "shaders/glsl/shadowmap_tex_rows" : "shaders/glsl/shadowmap_tex");
					if (!shader->Failed())
					{
						GLuint program = shader->Handle();
						glUseProgram(program);
						glUniform1i(glGetUniformLocation(program, "NodesTex"), 0);
						glUniform1i(glGetUniformLocation(program, "LinesTex"), 1);
						glUniform1i(glGetUniformLocation(program, "LightsTex"), 2);
						shadowTexQualityLoc[instanced] = glGetUniformLocation(program, "ShadowmapQuality");
						shadowTexNodesLoc[instanced] = glGetUniformLocation(program, "NodesCount");
					}
					else if (instanced) Printf(TEXTCOLOR_RED "The instanced shadow map shader failed: one draw per run of rows\n");
					else Printf(TEXTCOLOR_RED "The shadow map shader failed: dynamic lights cast no shadows\n");
				};
				int instanced = gl_shadowmap_instancing && HWShadowMapTexPath::InstancingAvailable() ? 1 : 0;
				if (instanced)
				{
					compile(1);
					if (shadowTexShader[1]->Failed()) instanced = 0;
				}
				if (!instanced) compile(0);
				if (!shadowTexShader[instanced]->Failed())
				{
					shadowTexShader[instanced]->Bind();
					glUniform1f(shadowTexQualityLoc[instanced], (float)gl_shadowmap_quality);
					glUniform1i(shadowTexNodesLoc[instanced], shadowTexPath.nodesCount);
					glActiveTexture(GL_TEXTURE0);
					glBindTexture(GL_TEXTURE_2D, shadowTexPath.nodesTex);
					glActiveTexture(GL_TEXTURE1);
					glBindTexture(GL_TEXTURE_2D, shadowTexPath.linesTex);
					glActiveTexture(GL_TEXTURE2);
					glBindTexture(GL_TEXTURE_2D, shadowTexPath.lightsTex);
					glActiveTexture(GL_TEXTURE0);

					shadowTexPath.DrawRows(dirty, dirty.Size() == (unsigned)IShadowMap::LightsShadowmapped, instanced != 0, gles.vao,
						[] { GLRenderer->RenderScreenQuad(); });
					IShadowMap::Draws = shadowTexPath.draws;

					const auto& viewport = screen->mScreenViewport;
					glViewport(viewport.left, viewport.top, viewport.width, viewport.height);
				}
			}
		}
		mShadowMap.FinishUpdate();
	}
	glActiveTexture(GL_TEXTURE0 + gles.shadowmapUnit);
	glBindTexture(GL_TEXTURE_2D, shadowTexPath.shadowTex);
	glActiveTexture(GL_TEXTURE0);
}

void OpenGLFrameBuffer::BeginFrame()
{
	SetViewportRects(nullptr);
	mViewpoints->Clear();
	if (GLRenderer != nullptr)
		GLRenderer->BeginFrame();
}

//===========================================================================
//
//	Takes a screenshot
//
//===========================================================================

TArray<uint8_t> OpenGLFrameBuffer::GetScreenshotBuffer(int &pitch, ESSType &color_type, float &gamma)
{
	const auto &viewport = mOutputLetterbox;

	// Grab what is in the back buffer.
	// We cannot rely on SCREENWIDTH/HEIGHT here because the output may have been scaled.
	TArray<uint8_t> pixels;
#ifdef ANDROID //karin: glReadPixels using GL_RGBA
	pixels.Resize(viewport.width * viewport.height * 4);
#else
	pixels.Resize(viewport.width * viewport.height * 3);
#endif
	glPixelStorei(GL_PACK_ALIGNMENT, 1);
#ifdef ANDROID //karin: glReadPixels using GL_RGBA
	glReadPixels(viewport.left, viewport.top, viewport.width, viewport.height, GL_RGBA, GL_UNSIGNED_BYTE, &pixels[0]);
#else
	glReadPixels(viewport.left, viewport.top, viewport.width, viewport.height, GL_RGB, GL_UNSIGNED_BYTE, &pixels[0]);
#endif
	glPixelStorei(GL_PACK_ALIGNMENT, 4);

	// Copy to screenshot buffer:
	int w = SCREENWIDTH;
	int h = SCREENHEIGHT;

	TArray<uint8_t> ScreenshotBuffer(w * h * 3, true);

	float rcpWidth = 1.0f / w;
	float rcpHeight = 1.0f / h;
	for (int y = 0; y < h; y++)
	{
		for (int x = 0; x < w; x++)
		{
			float u = (x + 0.5f) * rcpWidth;
			float v = (y + 0.5f) * rcpHeight;
			int sx = u * viewport.width;
			int sy = v * viewport.height;
#ifdef ANDROID //karin: glReadPixels using GL_RGBA
			int sindex = (sx + sy * viewport.width) * 4;
#else
			int sindex = (sx + sy * viewport.width) * 3;
#endif
			int dindex = (x + (h - y - 1) * w) * 3;
			ScreenshotBuffer[dindex] = pixels[sindex];
			ScreenshotBuffer[dindex + 1] = pixels[sindex + 1];
			ScreenshotBuffer[dindex + 2] = pixels[sindex + 2];
		}
	}

	pitch = w * 3;
	color_type = SS_RGB;

	// Screenshot should not use gamma correction if it was already applied to rendered image
	gamma = 1;
	if (vid_hdr_active && vid_fullscreen)
		gamma *= 2.2f;
	return ScreenshotBuffer;
}

//===========================================================================
//
// 2D drawing
//
//===========================================================================

void OpenGLFrameBuffer::Draw2D()
{
	if (GLRenderer != nullptr)
	{
		GLRenderer->mBuffers->BindCurrentFB();
		if (GLRenderer->mNext2DCoversScreen)
		{
			// a wipe's frame: drawn over its target's last image, which every frame of the wipe loaded whole
			GLRenderer->mNext2DCoversScreen = false;
			ClearBoundColor();
		}
		::Draw2D(twod, gl_RenderState);
	}
}

void OpenGLFrameBuffer::PostProcessScene(bool swscene, int fixedcm, float flash, const std::function<void()> &afterBloomDrawEndScene2D)
{
	//if (!swscene) GLRenderer->mBuffers->BlitSceneToTexture(); // Copy the resulting scene to the current post process texture
	GLRenderer->PostProcessScene(fixedcm, flash, afterBloomDrawEndScene2D);
}

// Menu background blur: a post-process effect (GLES 3.2 with gles_postprocess)
void OpenGLFrameBuffer::BlurScene(float amount, bool force)
{
	if (GLRenderer != nullptr)
		GLRenderer->BlurScene(amount);
}

void OpenGLFrameBuffer::UpdatePalette()
{
	if (GLRenderer != nullptr)
		GLRenderer->ClearTonemapPalette();
}

//==========================================================================
//
// OpenGLFrameBuffer :: WipeStartScreen
//
// Called before the current screen has started rendering. This needs to
// save what was drawn the previous frame so that it can be animated into
// what gets drawn this frame.
//
//==========================================================================

FTexture *OpenGLFrameBuffer::WipeStartScreen()
{
	// the frame the wipe starts in goes through the scene texture: WipeEndScreen reads it (a window frame's image is
	// gone with the swap). The start screen itself is the scene texture's last image (FGLRenderer::WindowOutputWanted).
	if (GLRenderer != nullptr) GLRenderer->mForceFrameTarget = true;
	const auto &viewport = screen->mScreenViewport;

	auto tex = new FWrapperTexture(viewport.width, viewport.height, 1);
	tex->GetSystemTexture()->CreateTexture(nullptr, viewport.width, viewport.height, 0, false, "WipeStartScreen");
#ifndef ANDROID	
	glFinish();
#endif	
	static_cast<FHardwareTexture*>(tex->GetSystemTexture())->Bind(0, false);

	GLRenderer->mBuffers->BindReadableFB();	// a multisampled frame buffer cannot be copied from
	PassTrace::Mark("WipeScreen");
	glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, viewport.left, viewport.top, viewport.width, viewport.height);
	return tex;
}

//==========================================================================
//
// OpenGLFrameBuffer :: WipeEndScreen
//
// The screen we want to animate to has just been drawn.
//
//==========================================================================

void OpenGLFrameBuffer::NextFrameCoversScreen()
{
	if (GLRenderer != nullptr) GLRenderer->mNext2DCoversScreen = true;
}

FTexture *OpenGLFrameBuffer::WipeEndScreen()
{
	GLRenderer->FinishFrameInPipeline();
	const auto &viewport = screen->mScreenViewport;
	auto tex = new FWrapperTexture(viewport.width, viewport.height, 1);
	tex->GetSystemTexture()->CreateTexture(NULL, viewport.width, viewport.height, 0, false, "WipeEndScreen");
#ifndef ANDROID	
	glFinish();
#endif
	static_cast<FHardwareTexture*>(tex->GetSystemTexture())->Bind(0, false);
	GLRenderer->mBuffers->BindReadableFB();	// a multisampled frame buffer cannot be copied from
	PassTrace::Mark("WipeScreen");
	glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, viewport.left, viewport.top, viewport.width, viewport.height);
	return tex;
}

bool OpenGLFrameBuffer::HasNVidiaVRAMExt() { return gles.nv_vram_ext; }
bool OpenGLFrameBuffer::HasATIVRAMExt() { return gles.ati_vram_ext; }

}
