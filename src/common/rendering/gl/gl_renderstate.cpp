/*
** gl_renderstate.cpp
**
** Render state maintenance
**
**---------------------------------------------------------------------------
**
** Copyright 2009-2016 Christoph Oelckers
** Copyright 2017-2025 GZDoom Maintainers and Contributors
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
*/


#include "gl_system.h"
#include "gl_interface.h"
#include "hw_cvars.h"
#include "flatvertices.h"
#include "gl_shader.h"
#include "gl_renderer.h"
#include "hw_lightbuffer.h"
#include "hw_bonebuffer.h"
#include "gl_renderbuffers.h"
#include "gl_hwtexture.h"
#include "gl_buffers.h"
#include "hw_clock.h"
#include "hw_batching.h"
#include "flatvertices.h"
#include "printf.h"
#include <stddef.h>
#include <algorithm>
#include "hwrenderer/data/hw_viewpointbuffer.h"
#include "hw_multidrawtest.h"
#include "texturemanager.h"

EXTERN_CVAR(Bool, gl_es_persistent_buffers)
EXTERN_CVAR(Bool, r_batch_multidraw)

namespace OpenGLRenderer
{

FGLRenderState gl_RenderState;

static VSMatrix identityMatrix(1);

static void matrixToGL(const VSMatrix &mat, int loc)
{
	glUniformMatrix4fv(loc, 1, false, (float*)&mat);
}

//==========================================================================
//
// This only gets called once upon setup.
// With OpenGL the state is persistent and cannot be cleared, once set up.
//
//==========================================================================

void FGLRenderState::Reset()
{
	FRenderState::Reset();
	mVertexBuffer = mCurrentVertexBuffer = nullptr;
	mGlossiness = 0.0f;
	mSpecularLevel = 0.0f;
	mShaderTimer = 0.0f;

	stRenderStyle = DefaultRenderStyle();
	stSrcBlend = stDstBlend = -1;
	stBlendEquation = -1;
	stAlphaTest = 0;
	mLastDepthClamp = true;

	mEffectState = 0;
	activeShader = nullptr;

	mCurrentVertexBuffer = nullptr;
	mCurrentVertexOffsets[0] = mVertexOffsets[0] = 0;
	mCurrentIndexBuffer = nullptr;

	mDepthFunc = DF_Less;
	mCullMode = Cull_None;
	mDepthFuncDirty = mCullDirty = true;
	mInstancedShader = nullptr;
	// Called for a new context: whatever the old one owned is gone with it.
	mInstanceStream = {};
	mIndexStream = {};
	mIndirectStream = {};
	mBatchCaps = -1;
}

//==========================================================================
//
// Apply shader settings
//
//==========================================================================

bool FGLRenderState::ClipEmulationActive() const
{
#ifdef ANDROID
	return (gl.flags & RFL_NO_CLIP_PLANES) && (mClipPlane0 || mSplitEnabled || mClipSplit[0] > -1000000.f || mClipSplit[1] < 1000000.f);
#else
	return false;
#endif
}

bool FGLRenderState::ApplyShader()
{
	static const float nulvec[] = { 0.f, 0.f, 0.f, 0.f };
	FShader *previous = activeShader;
	if (mInstancedShader)
	{
		activeShader = mInstancedShader;
		activeShader->Bind();
	}
	else if (mSpecialEffect > EFF_NONE)
	{
		activeShader = GLRenderer->mShaderManager->BindEffect(mSpecialEffect, mPassType);
		if (activeShader && ClipEmulationActive())
		{
			activeShader = activeShader->GetClipVariant();
			activeShader->Bind();
		}
	}
	else
	{
		activeShader = GLRenderer->mShaderManager->Get(mTextureEnabled ? mEffectState : SHADER_NoTexture, mAlphaThreshold >= 0.f, mPassType);
		if (mLightBlendMode) activeShader = activeShader->GetLightBlendVariant(mLightBlendMode);	// a level's lightblendmode
		if (ClipEmulationActive()) activeShader = activeShader->GetClipVariant();
		activeShader->Bind();
	}
	if (activeShader != previous) batchStats.shaderSwitches++;

	int fogset = 0;

	if (mFogEnabled)
	{
		if (mFogEnabled == 2)
		{
			fogset = -3;	// 2D rendering with 'foggy' overlay.
		}
		else if ((GetFogColor() & 0xffffff) == 0)
		{
			fogset = gl_fogmode;
		}
		else
		{
			fogset = -gl_fogmode;
		}
	}

	glVertexAttrib4fv(VATTR_COLOR, &mStreamData.uVertexColor.X);
	glVertexAttrib4fv(VATTR_NORMAL, &mStreamData.uVertexNormal.X);

	activeShader->muDesaturation.Set(mStreamData.uDesaturationFactor);
	activeShader->muFogEnabled.Set(fogset);

	activeShader->muTextureMode.Set(GetTextureModeAndFlags(mTempTM));
	activeShader->muLightParms.Set(mLightParms);
	activeShader->muFogColor.Set(mStreamData.uFogColor);
	activeShader->muObjectColor.Set(mStreamData.uObjectColor);
	activeShader->muDynLightColor.Set(&mStreamData.uDynLightColor.X);
	activeShader->muLightProbeColor.Set(&mStreamData.uLightProbeColor.X);
	activeShader->muInterpolationFactor.Set(mStreamData.uInterpolationFactor);
	activeShader->muTimer.Set((double)(screen->FrameTime - firstFrame) * (double)mShaderTimer / 1000.);
	activeShader->muAlphaThreshold.Set(mAlphaThreshold);
	activeShader->muLightIndex.Set(-1);
	activeShader->muBoneIndexBase.Set(-1);
	activeShader->muClipSplit.Set(mClipSplit);
	activeShader->muSpecularMaterial.Set(mGlossiness, mSpecularLevel);
	activeShader->muAddColor.Set(mStreamData.uAddColor);
	activeShader->muTextureAddColor.Set(mStreamData.uTextureAddColor);
	activeShader->muTextureModulateColor.Set(mStreamData.uTextureModulateColor);
	activeShader->muTextureBlendColor.Set(mStreamData.uTextureBlendColor);
	activeShader->muDetailParms.Set(&mStreamData.uDetailParms.X);
#ifdef NPOT_EMULATION
	activeShader->muNpotEmulation.Set(&mStreamData.uNpotEmulation.X);
#endif

	activeShader->muHeavyProbeSampleCount.Set(mStreamData.uHeavyProbeSampleCount);
	if (mStreamData.uHeavyProbeSampleCount > 0)
	{
		activeShader->muHeavyProbeSampleColors.Set(&mStreamData.uHeavyProbeSampleColors[0].X);
		activeShader->muHeavyProbeSampleDirs.Set(&mStreamData.uHeavyProbeSampleDirs[0].X);
	}

	if (mGlowEnabled || activeShader->currentglowstate)
	{
		activeShader->muGlowTopColor.Set(&mStreamData.uGlowTopColor.X);
		activeShader->muGlowBottomColor.Set(&mStreamData.uGlowBottomColor.X);
		activeShader->muGlowTopPlane.Set(&mStreamData.uGlowTopPlane.X);
		activeShader->muGlowBottomPlane.Set(&mStreamData.uGlowBottomPlane.X);
		activeShader->currentglowstate = mGlowEnabled;
	}

	if (mGradientEnabled || activeShader->currentgradientstate)
	{
		activeShader->muObjectColor2.Set(mStreamData.uObjectColor2);
		activeShader->muGradientTopPlane.Set(&mStreamData.uGradientTopPlane.X);
		activeShader->muGradientBottomPlane.Set(&mStreamData.uGradientBottomPlane.X);
		activeShader->currentgradientstate = mGradientEnabled;
	}

	if (mSplitEnabled || activeShader->currentsplitstate)
	{
		activeShader->muSplitTopPlane.Set(&mStreamData.uSplitTopPlane.X);
		activeShader->muSplitBottomPlane.Set(&mStreamData.uSplitBottomPlane.X);
		activeShader->currentsplitstate = mSplitEnabled;
	}


	if (mTextureMatrixEnabled)
	{
		matrixToGL(mTextureMatrix, activeShader->texturematrix_index);
		activeShader->currentTextureMatrixState = true;
	}
	else if (activeShader->currentTextureMatrixState)
	{
		activeShader->currentTextureMatrixState = false;
		matrixToGL(identityMatrix, activeShader->texturematrix_index);
	}

	if (mModelMatrixEnabled)
	{
		matrixToGL(mModelMatrix, activeShader->modelmatrix_index);
		VSMatrix norm;
		norm.computeNormalMatrix(mModelMatrix);
		matrixToGL(norm, activeShader->normalmodelmatrix_index);
		activeShader->currentModelMatrixState = true;
	}
	else if (activeShader->currentModelMatrixState)
	{
		activeShader->currentModelMatrixState = false;
		matrixToGL(identityMatrix, activeShader->modelmatrix_index);
		matrixToGL(identityMatrix, activeShader->normalmodelmatrix_index);
	}

	int index = mLightIndex;
	// Mess alert for crappy AncientGL!
	if (!screen->mLights->GetBufferType() && index >= 0)
	{
		size_t start, size;
		index = screen->mLights->GetBinding(index, &start, &size);

		if (start != mLastMappedLightIndex || screen->mPipelineNbr > 1) // If multiple buffers always bind
		{
			mLastMappedLightIndex = start;
			static_cast<GLDataBuffer*>(screen->mLights->GetBuffer())->BindRange(nullptr, start, size);
		}
	}

	activeShader->muLightIndex.Set(index);

	index = mBoneIndexBase;
	if (!screen->mBones->GetBufferType() && index >= 0) // Uniform buffer fallback support
	{
		size_t start, size;
		index = screen->mBones->GetBinding(index, &start, &size);

		if (start != mLastMappedBoneIndexBase || screen->mPipelineNbr > 1) // If multiple buffers always bind
		{
			mLastMappedBoneIndexBase = start;
			static_cast<GLDataBuffer*>(screen->mBones->GetBuffer())->BindRange(nullptr, start, size);
		}
	}
	activeShader->muBoneIndexBase.Set(index);

	return true;
}


//==========================================================================
//
// Apply State
//
//==========================================================================

void FGLRenderState::ApplyState()
{
	if (mRenderStyle != stRenderStyle)
	{
		ApplyBlendMode();
		stRenderStyle = mRenderStyle;
	}

	if (mSplitEnabled != stSplitEnabled)
	{
		if (gl.flags & RFL_NO_CLIP_PLANES)
		{
			// no hardware clip planes (OpenGL ES): the split planes are applied in the shaders
		}
		else if (mSplitEnabled)
		{
			glEnable(GL_CLIP_DISTANCE3);
			glEnable(GL_CLIP_DISTANCE4);
		}
		else
		{
			glDisable(GL_CLIP_DISTANCE3);
			glDisable(GL_CLIP_DISTANCE4);
		}
		stSplitEnabled = mSplitEnabled;
	}

	if (mMaterial.mChanged)
	{
		ApplyMaterial();
		mMaterial.mChanged = false;
	}

	if (mBias.mChanged)
	{
		if (mBias.mFactor == 0 && mBias.mUnits == 0)
		{
			glDisable(GL_POLYGON_OFFSET_FILL);
		}
		else
		{
			glEnable(GL_POLYGON_OFFSET_FILL);
		}
		glPolygonOffset(mBias.mFactor, mBias.mUnits);
		mBias.mChanged = false;
	}
}

void FGLRenderState::ApplyBuffers()
{
	// an instanced draw follows (OpenGL ES 3.2: the colour attribute may stay on the instance stream)
	const bool forInstances = mInstancedShader != nullptr;
	if (mVertexBuffer != mCurrentVertexBuffer || mVertexOffsets[0] != mCurrentVertexOffsets[0] || mVertexOffsets[1] != mCurrentVertexOffsets[1])
	{
		assert(mVertexBuffer != nullptr);
		static_cast<GLVertexBuffer*>(mVertexBuffer)->Bind(mVertexOffsets, forInstances);
		batchStats.bufferBinds++;
		mCurrentVertexBuffer = mVertexBuffer;
		mCurrentVertexOffsets[0] = mVertexOffsets[0];
		mCurrentVertexOffsets[1] = mVertexOffsets[1];
	}
	else if (!forInstances && GLVertexBuffer::ColorAttributeTaken())
	{
		GLVertexBuffer::RestoreColorAttribute();	// OpenGL ES 3.2: back from the instance stream
	}
	if (mIndexBuffer != mCurrentIndexBuffer)
	{
		if (mIndexBuffer)
		{
			static_cast<GLIndexBuffer*>(mIndexBuffer)->Bind();
			batchStats.bufferBinds++;
		}
		mCurrentIndexBuffer = mIndexBuffer;
	}
}

void FGLRenderState::ApplyDepthAndCulling()
{
	if (mDepthFuncDirty)
	{
		static int df2gl[] = { GL_LESS, GL_LEQUAL, GL_ALWAYS };
		glDepthFunc(df2gl[mDepthFunc]);
		mDepthFuncDirty = false;
	}
	if (mCullDirty)
	{
		if (mCullMode != Cull_None)
		{
			glEnable(GL_CULL_FACE);
			glFrontFace(mCullMode == Cull_CCW ? GL_CCW : GL_CW);
		}
		else
		{
			glDisable(GL_CULL_FACE);
		}
		mCullDirty = false;
	}
}

void FGLRenderState::Apply()
{
	ApplyState();
	ApplyDepthAndCulling();
	ApplyBuffers();
	ApplyShader();
}

//===========================================================================
//
//	Binds a texture to the renderer
//
//===========================================================================

void FGLRenderState::ApplyMaterial()
{
	if (mMaterial.mMaterial->Source()->isHardwareCanvas() && !mMaterial.mMaterial->Source()->GetTranslucency())
	{
		mTempTM = TM_OPAQUE;
	}
	else
	{
		mTempTM = TM_NORMAL;
	}
	auto tex = mMaterial.mMaterial->Source();
	mEffectState = mMaterial.mOverrideShader >= 0 ? mMaterial.mOverrideShader : mMaterial.mMaterial->GetShaderIndex();
	mShaderTimer = tex->GetShaderSpeed();
	SetSpecular(tex->GetGlossiness(), tex->GetSpecularLevel());
	if (tex->isHardwareCanvas()) static_cast<FCanvasTexture*>(tex->GetTexture())->NeedUpdate();

	int clampmode = tex->GetClampMode(mMaterial.mClampMode);

	// avoid rebinding the same texture multiple times.
	if (mMaterial.mMaterial == lastMaterial && lastClamp == clampmode && mMaterial.mTranslation == lastTranslation) return;
	lastMaterial = mMaterial.mMaterial;
	lastClamp = clampmode;
	lastTranslation = mMaterial.mTranslation;
	batchStats.textureSwitches++;

	int maxbound = 0;

	int numLayers = mMaterial.mMaterial->NumLayers();
	MaterialLayerInfo* layer;
	auto base = static_cast<FHardwareTexture*>(mMaterial.mMaterial->GetLayer(0, mMaterial.mTranslation, &layer));

	if (base->BindOrCreate(tex->GetTexture(), 0, clampmode, mMaterial.mTranslation, layer->scaleFlags, tex->GetNoMipmaps()))
	{
		if (!(layer->scaleFlags & CTF_Indexed))
		{
			for (int i = 1; i < numLayers; i++)
			{
				auto systex = static_cast<FHardwareTexture*>(mMaterial.mMaterial->GetLayer(i, 0, &layer));
				// fixme: Upscale flags must be disabled for certain layers.
				systex->BindOrCreate(layer->layerTexture, i, clampmode, 0, layer->scaleFlags, tex->GetNoMipmaps());
				maxbound = i;
			}
		}
		else
		{
			for (int i = 1; i < 3; i++)
			{
				auto systex = static_cast<FHardwareTexture*>(mMaterial.mMaterial->GetLayer(i, mMaterial.mTranslation, &layer));
				systex->Bind(i, false);
				maxbound = i;
			}
		}
	}
	// unbind everything from the last texture that's still active
	for (int i = maxbound + 1; i <= maxBoundMaterial; i++)
	{
		FHardwareTexture::Unbind(i);
		maxBoundMaterial = maxbound;
	}
}

//==========================================================================
//
// Apply blend mode from RenderStyle
//
//==========================================================================

void FGLRenderState::ApplyBlendMode()
{
	static int blendstyles[] = { GL_ZERO, GL_ONE, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR, GL_DST_COLOR, GL_ONE_MINUS_DST_COLOR, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA };
	static int renderops[] = { 0, GL_FUNC_ADD, GL_FUNC_SUBTRACT, GL_FUNC_REVERSE_SUBTRACT, -1, -1, -1, -1,
		-1, -1, -1, -1, -1, -1, -1, -1 };

	int srcblend = blendstyles[mRenderStyle.SrcAlpha%STYLEALPHA_MAX];
	int dstblend = blendstyles[mRenderStyle.DestAlpha%STYLEALPHA_MAX];
	int blendequation = renderops[mRenderStyle.BlendOp & 15];

	if (blendequation == -1)	// This was a fuzz style.
	{
		srcblend = GL_DST_COLOR;
		dstblend = GL_ONE_MINUS_SRC_ALPHA;
		blendequation = GL_FUNC_ADD;
	}

	// Checks must be disabled until all draw code has been converted.
	//if (srcblend != stSrcBlend || dstblend != stDstBlend)
	{
		stSrcBlend = srcblend;
		stDstBlend = dstblend;
		glBlendFunc(srcblend, dstblend);
	}
	//if (blendequation != stBlendEquation)
	{
		stBlendEquation = blendequation;
		glBlendEquation(blendequation);
	}

}

//==========================================================================
//
// API dependent draw calls
//
//==========================================================================

static int dt2gl[] = { GL_POINTS, GL_LINES, GL_TRIANGLES, GL_TRIANGLE_FAN, GL_TRIANGLE_STRIP };

void FGLRenderState::Draw(int dt, int index, int count, bool apply)
{
	if (mPendingBatches && !mFlushingBatch)
	{
		FlushBatches(BB_Draw);
		apply = true;	// the flush changed the GL state
	}
	batchStats.draws++;
	if (apply)
	{
		Apply();
	}
	GLBuffer::FlushPendingWrites();
	drawcalls.Clock();
	glDrawArrays(dt2gl[dt], index, count);
	drawcalls.Unclock();
}

void FGLRenderState::DrawIndexed(int dt, int index, int count, bool apply)
{
	if (mPendingBatches && !mFlushingBatch)
	{
		FlushBatches(BB_Draw);
		apply = true;
	}
	batchStats.draws++;
	if (apply)
	{
		Apply();
	}
	GLBuffer::FlushPendingWrites();
	drawcalls.Clock();
	glDrawElements(dt2gl[dt], count, GL_UNSIGNED_INT, (void*)(intptr_t)(index * sizeof(uint32_t)));
	drawcalls.Unclock();
}

void FGLRenderState::SetDepthMask(bool on)
{
	FlushForImmediate();
	glDepthMask(on);
}

void FGLRenderState::SetDepthFunc(int func)
{
	// applied by the next draw (ApplyDepthAndCulling); part of the batch key meanwhile
	mDepthFunc = func;
	mDepthFuncDirty = true;
}

void FGLRenderState::SetDepthRange(float min, float max)
{
	FlushForImmediate();
	glDepthRange(min, max);
}

void FGLRenderState::SetColorMask(bool r, bool g, bool b, bool a)
{
	FlushForImmediate();
	glColorMask(r, g, b, a);
}

void FGLRenderState::SetStencil(int offs, int op, int flags = -1)
{
	FlushForImmediate();
	static int op2gl[] = { GL_KEEP, GL_INCR, GL_DECR };

	glStencilFunc(GL_EQUAL, screen->stencilValue + offs, ~0);		// draw sky into stencil
	glStencilOp(GL_KEEP, GL_KEEP, op2gl[op]);		// this stage doesn't modify the stencil

	if (flags != -1)
	{
		bool cmon = !(flags & SF_ColorMaskOff);
		glColorMask(cmon, cmon, cmon, cmon);						// don't write to the graphics buffer
		glDepthMask(!(flags & SF_DepthMaskOff));
	}
}

void FGLRenderState::ToggleState(int state, bool on)
{
	if (on)
	{
		glEnable(state);
	}
	else
	{
		glDisable(state);
	}
}

void FGLRenderState::SetCulling(int mode)
{
	// applied by the next draw (ApplyDepthAndCulling); part of the batch key meanwhile
	mCullMode = mode;
	mCullDirty = true;
}

void FGLRenderState::EnableClipDistance(int num, bool state)
{
	FlushForImmediate();
	// Update the viewpoint-related clip plane setting.
	if (num == 0) mClipPlane0 = state;
	if (!(gl.flags & RFL_NO_CLIP_PLANES))
	{
		ToggleState(GL_CLIP_DISTANCE0 + num, state);
	}
}

void FGLRenderState::Clear(int targets)
{
	FlushForImmediate();
	// GLES: a pipeline frame buffer gets its depth/stencil buffer when depth is cleared into it (HUD
	// models). Clearing a stencil it does not have yet (Draw2D does every frame) needs none.
	if ((targets & CT_Depth) && gl.esversion > 0 && GLRenderer && GLRenderer->mBuffers)
		GLRenderer->mBuffers->EnsurePipelineDepth();
	// This always clears to default values.
	int gltarget = 0;
	if (targets & CT_Depth)
	{
		gltarget |= GL_DEPTH_BUFFER_BIT;
		glClearDepth(1);
	}
	if (targets & CT_Stencil)
	{
		gltarget |= GL_STENCIL_BUFFER_BIT;
		glClearStencil(0);
	}
	if (targets & CT_Color)
	{
		gltarget |= GL_COLOR_BUFFER_BIT;
		glClearColor(screen->mSceneClearColor[0], screen->mSceneClearColor[1], screen->mSceneClearColor[2], screen->mSceneClearColor[3]);
	}
	glClear(gltarget);
}

void FGLRenderState::EnableStencil(bool on)
{
	FlushForImmediate();
	// GLES: stencil used while a pipeline frame buffer is bound (2D with stencil) needs its buffer
	if (on && gl.esversion > 0 && GLRenderer && GLRenderer->mBuffers)
		GLRenderer->mBuffers->EnsurePipelineDepth();
	ToggleState(GL_STENCIL_TEST, on);
}

void FGLRenderState::SetScissor(int x, int y, int w, int h)
{
	FlushForImmediate();
	if (w > -1)
	{
		glEnable(GL_SCISSOR_TEST);
		glScissor(x, y, w, h);
	}
	else
	{
		glDisable(GL_SCISSOR_TEST);
	}
}

void FGLRenderState::SetViewport(int x, int y, int w, int h)
{
	FlushForImmediate();
	glViewport(x, y, w, h);
}

void FGLRenderState::EnableDepthTest(bool on)
{
	FlushForImmediate();
	ToggleState(GL_DEPTH_TEST, on);
}

void FGLRenderState::EnableMultisampling(bool on)
{
	FlushForImmediate();
	if (gl.esversion == 0) ToggleState(GL_MULTISAMPLE, on);	// always on for multisampled targets in OpenGL ES
}

void FGLRenderState::EnableLineSmooth(bool on)
{
	FlushForImmediate();
	if (gl.esversion == 0) ToggleState(GL_LINE_SMOOTH, on);	// not in OpenGL ES
}

//==========================================================================
//
//
//
//==========================================================================
void FGLRenderState::ClearScreen()
{
	FlushForImmediate();
	bool multi = gl.esversion == 0 && glIsEnabled(GL_MULTISAMPLE);

	screen->mViewpoints->Set2D(*this, SCREENWIDTH, SCREENHEIGHT);
	SetColor(0, 0, 0);
	Apply();

	if (multi) glDisable(GL_MULTISAMPLE);
	glDisable(GL_DEPTH_TEST);

	glDrawArrays(GL_TRIANGLE_STRIP, FFlatVertexBuffer::FULLSCREEN_INDEX, 4);

	glEnable(GL_DEPTH_TEST);
	if (multi) glEnable(GL_MULTISAMPLE);
}



//==========================================================================
//
// Below are less frequently altrered state settings which do not get
// buffered by the state object, but set directly instead.
//
//==========================================================================

bool FGLRenderState::SetDepthClamp(bool on)
{
	FlushForImmediate();
	bool res = mLastDepthClamp;
	if (gl.esversion == 0)	// OpenGL ES 3.0 has no depth clamping
	{
		if (!on) glDisable(GL_DEPTH_CLAMP);
		else glEnable(GL_DEPTH_CLAMP);
	}
	mLastDepthClamp = on;
	return res;
}

//==========================================================================
//
// Draw batching / GPU instancing (hw_batching.cpp)
//
//==========================================================================

bool FGLRenderState::BatchingSupported(EBatchKind kind)
{
	if (mBatchCaps < 0)
	{
		// The entry points are looked up by name; that alone does not prove the context has
		// them, so the version of the context that was actually created decides.
		const char *version = (const char *)glGetString(GL_VERSION);
		int major = 0, minor = 0;
		bool es = version && strncmp(version, "OpenGL ES", 9) == 0;
		if (version) sscanf(es ? version + 9 : version, "%*[^0-9]%d.%d", &major, &minor);
		if (version && !es) sscanf(version, "%d.%d", &major, &minor);
		bool core = es ? major >= 3 : (major > 3 || (major == 3 && minor >= 3));

		GLint maxAttribs = 0;
		glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &maxAttribs);
		bool instancing = core && glDrawArraysInstanced && glDrawElementsInstanced && glVertexAttribDivisor && glVertexAttribIPointer &&
			maxAttribs >= BATCH_MIN_VERTEX_ATTRIBS;
		// 32-bit indices are core in GLES 3.0 and desktop GL
		bool merge = core && glBufferSubData;
		mBatchCaps = (merge ? 1 : 0) | (instancing ? 2 : 0);
		DPrintf(DMSG_NOTIFY, "Draw batching: merged draws %s, instancing %s (GL_MAX_VERTEX_ATTRIBS %d)\n",
			merge ? "available" : "unavailable", instancing ? "available" : "unavailable", maxAttribs);
	}
	if (kind == BK_Draws)
	{
		// each submission's own geometry, a command with its own instance: multi draw indirect with base instances
		// (gl_interface.cpp tested both on this context)
		return (mBatchCaps & 2) != 0 && gl.multiDrawIndirect && gl.baseInstance;
	}
	return (mBatchCaps & (kind == BK_Merge ? 1 : 2)) != 0;
}

// The instanced shaders read the instance's dynamic light list (gl_shader.cpp's InstancingFragmentDecl), through the
// light block window of the batch (DrawInstancedBatch binds it)
bool FGLRenderState::InstanceLightIndexSupported()
{
	return BatchingSupported(BK_Quad);
}

// Instance/index streams. With GL_EXT_buffer_storage (OpenGL ES) the data goes into a
// persistent, non-coherent mapping: one region per frame in flight, guarded by a fence of
// its own (BeginStreamFrame), each upload a memcpy plus an explicit flush of its range - no
// driver copies, no mapping calls. Otherwise (or when this frame's region is full) a buffer
// that is only ever appended to and orphaned when full (glBufferData with no data), written
// through unsynchronized range mappings: a range that was never written in this storage is
// nothing the GPU may still read, so neither a wait nor a driver copy of a buffer that pending
// draws reference (glBufferSubData on a tiler: the whole buffer is ghosted) is needed.
// Returns the byte offset or SIZE_MAX; 'bufferId' is the buffer that holds the data.

bool FGLRenderState::PersistentStreamsAvailable()
{
	return gl.esversion > 0 && gl.bufferstorage && gl_es_persistent_buffers && glFenceSync && glClientWaitSync && glDeleteSync && glFlushMappedBufferRange;
}

size_t FGLRenderState::UploadPersistentStream(StreamBuffer &buf, unsigned int target, size_t regionSize, const void *data, size_t bytes)
{
	if (buf.persistentFailed || !mStreamFrameUsable || bytes > regionSize) return SIZE_MAX;
	if (buf.persistentId == 0)
	{
		if (!PersistentStreamsAvailable())
		{
			buf.persistentFailed = true;
			return SIZE_MAX;
		}
		const size_t total = regionSize * STREAM_FRAMES;
		glGenBuffers(1, &buf.persistentId);
		glBindBuffer(target, buf.persistentId);
		for (int i = 0; i < 16 && glGetError() != GL_NO_ERROR; i++) {}
		typedef void (APIENTRY *BUFFERSTORAGE)(GLenum, GLsizeiptr, const void *, GLbitfield);
		((BUFFERSTORAGE)gl.pBufferStorage)(target, (GLsizeiptr)total, nullptr, GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT);
		if (glGetError() == GL_NO_ERROR)
			buf.persistentMap = (char *)glMapBufferRange(target, 0, (GLsizeiptr)total, GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_FLUSH_EXPLICIT_BIT);
		if (buf.persistentMap == nullptr)
		{
			glDeleteBuffers(1, &buf.persistentId);
			buf.persistentId = 0;
			buf.persistentFailed = true;
			DPrintf(DMSG_NOTIFY, "Persistent stream buffer unavailable, streaming through orphaned buffers\n");
			return SIZE_MAX;
		}
		buf.regionSize = regionSize;
		buf.regionPos = 0;
	}
	if (buf.regionPos + bytes > buf.regionSize) return SIZE_MAX;	// this frame's region is full: the orphaned stream takes the rest

	const size_t offset = size_t(mStreamFrame) * buf.regionSize + buf.regionPos;
	memcpy(buf.persistentMap + offset, data, bytes);
	glBindBuffer(target, buf.persistentId);
	glFlushMappedBufferRange(target, (GLintptr)offset, (GLsizeiptr)bytes);
	buf.regionPos = (buf.regionPos + bytes + 15) & ~size_t(15);
	mStreamFrameWritten = true;
	return offset;
}

void FGLRenderState::EndStreamFrame()
{
	if (!mStreamFrameWritten) return;
	void *&fence = mStreamFences[mStreamFrame];
	if (fence) glDeleteSync((GLsync)fence);
	fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
	mStreamFrameWritten = false;
}

void FGLRenderState::BeginStreamFrame()
{
	mStreamFrame = (mStreamFrame + 1) % STREAM_FRAMES;
	mInstanceStream.regionPos = mIndexStream.regionPos = mIndirectStream.regionPos = 0;
	mStreamFrameUsable = true;
	void *&fence = mStreamFences[mStreamFrame];
	if (fence)
	{
		// The region was last written STREAM_FRAMES frames ago. Its fence is polled, never waited
		// for: a region the GPU is still on is left alone this frame (the data streams through the
		// orphaned buffers) and polled again the next time around. A wait here would only stall
		// the CPU for a GPU that is behind anyway, the swap already paces the frames.
		// No GL_SYNC_FLUSH_COMMANDS_BIT: the fence went to the GPU with the swap of its own frame
		// (EndStreamFrame comes before SwapBuffers), and a flush on a tiler ends the render pass
		// in progress - every tile stored and loaded again - for nothing.
		const GLenum status = glClientWaitSync((GLsync)fence, 0, 0);
		if (status == GL_ALREADY_SIGNALED || status == GL_CONDITION_SATISFIED)
		{
			glDeleteSync((GLsync)fence);
			fence = nullptr;
		}
		else
		{
			mStreamFrameUsable = false;
		}
	}
}

size_t FGLRenderState::UploadStream(StreamBuffer &buf, unsigned int target, size_t maxCapacity, size_t regionSize, const void *data, size_t bytes, unsigned int &bufferId)
{
	if (bytes == 0 || bytes > maxCapacity) return SIZE_MAX;
	double t0 = BatchStatsTiming() ? BatchTimeMs() : 0;

	size_t offset = UploadPersistentStream(buf, target, regionSize, data, bytes);
	if (offset != SIZE_MAX)
	{
		bufferId = buf.persistentId;
		batchStats.instanceUploads++;
		batchStats.uploadBytes += bytes;
		if (t0 != 0) batchStats.uploadMs += BatchTimeMs() - t0;
		return offset;
	}

	bool allocate = false;
	if (buf.id == 0)
	{
		glGenBuffers(1, &buf.id);
		buf.capacity = std::min(maxCapacity, std::max<size_t>(bytes * 4, 64 * 1024));
		allocate = true;
	}
	glBindBuffer(target, buf.id);
	if (bytes > buf.capacity)
	{
		buf.capacity = std::min(maxCapacity, std::max(bytes, buf.capacity * 2));
		allocate = true;
	}
	else if (buf.pos + bytes > buf.capacity)
	{
		allocate = true;	// orphan
	}
	if (allocate)
	{
		while (glGetError() != GL_NO_ERROR) {}
		glBufferData(target, buf.capacity, nullptr, GL_STREAM_DRAW);
		buf.pos = 0;
		if (glGetError() == GL_OUT_OF_MEMORY)
		{
			// Degrade to unbatched drawing instead of failing.
			glBindBuffer(target, 0);
			if (&buf == &mInstanceStream) GLVertexBuffer::InstanceStreamGone();	// (OpenGL ES 3.2: still on its binding point)
			glDeleteBuffers(1, &buf.id);
			buf = {};
			mBatchCaps = 0;
			Printf("Draw batching disabled: out of GPU memory for the stream buffer\n");
			return SIZE_MAX;
		}
	}
	offset = buf.pos;
	void *p = glMapBufferRange(target, (GLintptr)offset, (GLsizeiptr)bytes, GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
	if (p != nullptr)
	{
		memcpy(p, data, bytes);
		glUnmapBuffer(target);
	}
	else
	{
		glBufferSubData(target, offset, bytes, data);
	}
	buf.pos = (offset + bytes + 15) & ~size_t(15);
	bufferId = buf.id;

	batchStats.instanceUploads++;
	batchStats.uploadBytes += bytes;
	if (t0 != 0) batchStats.uploadMs += BatchTimeMs() - t0;
	return offset;
}

//==========================================================================
//
// Multi draw indirect (gl.multiDrawIndirect): the items of a batch as commands, one
// glMultiDraw*IndirectEXT per run of items of the same kind (indexed triangles, or a
// primitive of the vertex buffer), in their order - an ordered scope's order stays.
// Instanced: each command's base instance is its item's instance (gl.baseInstance).
//
//==========================================================================

bool FGLRenderState::DrawMultiCommands(FDrawBatch &batch, bool instanced)
{
	static const int dt2gl[] = { GL_POINTS, GL_LINES, GL_TRIANGLES, GL_TRIANGLE_FAN, GL_TRIANGLE_STRIP };
	const unsigned n = batch.items.Size();
	unsigned numElements = 0;
	for (auto &item : batch.items) numElements += item.indexed ? 1 : 0;
	const size_t elementBytes = numElements * sizeof(HWDrawElementsIndirectCommand);
	mCommandBytes.Resize(unsigned(elementBytes + (n - numElements) * sizeof(HWDrawArraysIndirectCommand)));
	auto elements = (HWDrawElementsIndirectCommand *)mCommandBytes.Data();
	auto arrays = (HWDrawArraysIndirectCommand *)(mCommandBytes.Data() + elementBytes);
	unsigned e = 0, a = 0;
	for (unsigned i = 0; i < n; i++)
	{
		auto &item = batch.items[i];
		if (item.indexed) elements[e++] = { uint32_t(item.count), 1, uint32_t(item.index), 0, instanced ? i : 0u };
		else arrays[a++] = { uint32_t(item.count), 1, uint32_t(item.index), instanced ? i : 0u };
	}

#if defined(__arm__) || defined(__i386__)
	const size_t maxStream = 256 * 1024;
	const size_t regionSize = 64 * 1024;
#else
	const size_t maxStream = 1024 * 1024;
	const size_t regionSize = 128 * 1024;	// 6000+ commands per frame in the persistent stream
#endif
	unsigned int streamId = 0;
	const size_t offset = UploadStream(mIndirectStream, GL_DRAW_INDIRECT_BUFFER, maxStream, regionSize, mCommandBytes.Data(), mCommandBytes.Size(), streamId);
	if (offset == SIZE_MAX) return false;
	// (UploadStream left the stream bound to GL_DRAW_INDIRECT_BUFFER, both ways it writes)

	typedef void (HW_MDI_APIENTRY *MultiDrawArraysIndirectProc)(GLenum mode, const void *indirect, GLsizei drawcount, GLsizei stride);
	typedef void (HW_MDI_APIENTRY *MultiDrawElementsIndirectProc)(GLenum mode, GLenum type, const void *indirect, GLsizei drawcount, GLsizei stride);
	auto multiDrawArrays = (MultiDrawArraysIndirectProc)gl.pMultiDrawArraysIndirect;
	auto multiDrawElements = (MultiDrawElementsIndirectProc)gl.pMultiDrawElementsIndirect;

	GLBuffer::FlushPendingWrites();
	drawcalls.Clock();
	e = a = 0;
	for (unsigned first = 0; first < n; )
	{
		const bool indexed = batch.items[first].indexed != 0;
		const int drawType = batch.items[first].drawType;
		unsigned last = first + 1;
		while (last < n && (batch.items[last].indexed != 0) == indexed && batch.items[last].drawType == drawType) last++;
		const GLsizei count = GLsizei(last - first);
		if (indexed)
		{
			multiDrawElements(dt2gl[drawType], GL_UNSIGNED_INT, (const void *)(uintptr_t)(offset + e * sizeof(HWDrawElementsIndirectCommand)), count, sizeof(HWDrawElementsIndirectCommand));
			e += count;
			// ANGLE (Vulkan) keeps the index buffer offset of the draw before a multi draw as its last one and may skip
			// binding the buffer again for the next direct draw of it: bound anew, it binds it. Native drivers need none
			// (two GL calls a multi draw)
			if (mIndexBuffer && gl.angle)
			{
				glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
				static_cast<GLIndexBuffer*>(mIndexBuffer)->Bind();
			}
		}
		else
		{
			multiDrawArrays(dt2gl[drawType], (const void *)(uintptr_t)(offset + elementBytes + a * sizeof(HWDrawArraysIndirectCommand)), count, sizeof(HWDrawArraysIndirectCommand));
			a += count;
		}
		batchStats.multiDraws++;
		batchStats.multiDrawCommands += count;
		first = last;
	}
	drawcalls.Unclock();
	return true;
}

bool FGLRenderState::DrawInstancedBatch(FDrawBatch &batch)
{
	const int variant = batch.kind == BK_Quad ? 1 : (batch.kind == BK_Model ? 2 : (batch.kind == BK_Wall ? 3 : 4));
	if (batch.kind == BK_Draws && !(gl.multiDrawIndirect && gl.baseInstance)) return false;
	unsigned count = batch.instances.Size();

	// The material decides the shader (ApplyMaterial sets mEffectState), so apply it first.
	ApplyState();
	if (mSpecialEffect > EFF_NONE) return false;
	FShader *shader = GLRenderer->mShaderManager->GetInstanced(mTextureEnabled ? mEffectState : SHADER_NoTexture, mAlphaThreshold >= 0.f, mPassType, variant, ClipEmulationActive(), mLightBlendMode);
	if (!shader) return false;

#if defined(__arm__) || defined(__i386__)
	const size_t maxStream = 512 * 1024;
	const size_t regionSize = 256 * 1024;	// 2048 instances per frame in the persistent stream
#else
	const size_t maxStream = 2048 * 1024;
	const size_t regionSize = 512 * 1024;	// 4096 instances per frame in the persistent stream
#endif
	unsigned int streamId = 0;
	size_t offset = UploadStream(mInstanceStream, GL_ARRAY_BUFFER, maxStream, regionSize, batch.instances.Data(), count * sizeof(FInstanceGPU), streamId);
	if (offset == SIZE_MAX) return false;

	mInstancedShader = shader;
	ApplyDepthAndCulling();
	ApplyBuffers();
	ApplyShader();
	mInstancedShader = nullptr;

	// the dynamic light lists: the batch's window of the light buffer (the instances' indexes are relative to it,
	// FRenderState::PrepareInstanceValues), not the block of the first surface's
	if (InstanceLightIndexSupported() && !screen->mLights->GetBufferType())
	{
		size_t start, size;
		screen->mLights->GetBinding(unsigned(batch.key.lightIndex), &start, &size);
		if (start != mLastMappedLightIndex || screen->mPipelineNbr > 1)
		{
			mLastMappedLightIndex = start;
			static_cast<GLDataBuffer*>(screen->mLights->GetBuffer())->BindRange(nullptr, start, size);
		}
	}

	// Per-instance attributes. The per-vertex ones (bound by ApplyBuffers) keep divisor 0.
	const GLsizei stride = sizeof(FInstanceGPU);
	static const int dt2gl[] = { GL_POINTS, GL_LINES, GL_TRIANGLES, GL_TRIANGLE_FAN, GL_TRIANGLE_STRIP };
	if (gl.esversion > 0)
	{
		// OpenGL ES 3.2: the instance formats and the divisor belong to binding point GLES32_INSTANCE_BINDING once
		// and for all - one glBindVertexBuffer for the stream; nothing to undo afterwards
		GLVertexBuffer::BindInstances(streamId, offset, stride, offsetof(FInstanceGPU, color));
		if (batch.kind == BK_Draws)
		{
			// each item a command of its own geometry, its base instance its instance
			if (!DrawMultiCommands(batch, true)) return false;
			batchStats.instancedDraws++;
			return true;
		}
		GLBuffer::FlushPendingWrites();
		drawcalls.Clock();
		if (batch.kind == BK_Quad || batch.kind == BK_Wall)
			glDrawArraysInstanced(GL_TRIANGLE_STRIP, FFlatVertexBuffer::QUAD_INDEX, 4, count);
		else if (batch.key.indexed)
			glDrawElementsInstanced(dt2gl[batch.key.drawType], batch.key.count, GL_UNSIGNED_INT, (void *)(intptr_t)(batch.key.first * sizeof(uint32_t)), count);
		else
			glDrawArraysInstanced(dt2gl[batch.key.drawType], batch.key.first, batch.key.count, count);
		drawcalls.Unclock();
		batchStats.instancedDraws++;
		return true;
	}

	glBindBuffer(GL_ARRAY_BUFFER, streamId);
	auto attrib = [&](GLuint loc, size_t field)
	{
		glEnableVertexAttribArray(loc);
		glVertexAttribPointer(loc, 4, GL_FLOAT, GL_FALSE, stride, (void *)(intptr_t)(offset + field));
		glVertexAttribDivisor(loc, 1);
	};
	for (int i = 0; i < 4; i++) attrib(VATTR_INSTANCE0 + i, offsetof(FInstanceGPU, xform) + i * 4 * sizeof(float));
	attrib(VATTR_COLOR, offsetof(FInstanceGPU, color));
	attrib(VATTR_INSTANCE_LIGHT, offsetof(FInstanceGPU, lightAttr));
	attrib(VATTR_INSTANCE_DYNLIGHT, offsetof(FInstanceGPU, dynLight));
	glEnableVertexAttribArray(VATTR_INSTANCE_COLORS);
	glVertexAttribIPointer(VATTR_INSTANCE_COLORS, 4, GL_UNSIGNED_INT, stride, (void *)(intptr_t)(offset + offsetof(FInstanceGPU, objectColor)));
	glVertexAttribDivisor(VATTR_INSTANCE_COLORS, 1);

	bool drawn = true;
	if (batch.kind == BK_Draws)
	{
		// each item a command of its own geometry, its base instance its instance (desktop GL 4.3)
		drawn = DrawMultiCommands(batch, true);
		if (drawn) batchStats.instancedDraws++;
	}
	else
	{
		GLBuffer::FlushPendingWrites();
		drawcalls.Clock();
		if (batch.kind == BK_Quad || batch.kind == BK_Wall)
		{
			// The reserved quad of the flat vertex buffer supplies the corner index in aPosition.x.
			glDrawArraysInstanced(GL_TRIANGLE_STRIP, FFlatVertexBuffer::QUAD_INDEX, 4, count);
		}
		else if (batch.key.indexed)
		{
			glDrawElementsInstanced(dt2gl[batch.key.drawType], batch.key.count, GL_UNSIGNED_INT, (void *)(intptr_t)(batch.key.first * sizeof(uint32_t)), count);
		}
		else
		{
			glDrawArraysInstanced(dt2gl[batch.key.drawType], batch.key.first, batch.key.count, count);
		}
		drawcalls.Unclock();
		batchStats.instancedDraws++;
	}

	// Leave no divisor or enabled instance array behind for the regular draws.
	static const GLuint locs[] = { VATTR_INSTANCE0, VATTR_INSTANCE0 + 1, VATTR_INSTANCE0 + 2, VATTR_INSTANCE0 + 3, VATTR_COLOR,
		VATTR_INSTANCE_LIGHT, VATTR_INSTANCE_DYNLIGHT, VATTR_INSTANCE_COLORS };
	for (GLuint loc : locs)
	{
		glVertexAttribDivisor(loc, 0);
		glDisableVertexAttribArray(loc);
	}
	mCurrentVertexBuffer = nullptr;	// re-establish the per-vertex layout with the next draw
	return drawn;
}

bool FGLRenderState::DrawMergedBatch(FDrawBatch &batch)
{
	if (gl.multiDrawIndirect && r_batch_multidraw)
	{
		// the items as commands: nothing triangulated or copied on the CPU
		Apply();
		if (DrawMultiCommands(batch, false))
		{
			batchStats.mergedDraws++;
			return true;
		}
	}
	auto vd = screen->mVertexData;
	mMergedIndices.Resize(batch.mergedIndices);
	BuildMergedIndices(batch, vd->ibo_data.Data(), vd->ibo_data.Size(), mMergedIndices.Data());

	Apply();
#if defined(__arm__) || defined(__i386__)
	const size_t maxStream = 1024 * 1024;
	const size_t regionSize = 512 * 1024;	// 128K indices per frame in the persistent stream
#else
	const size_t maxStream = 4096 * 1024;
	const size_t regionSize = 1024 * 1024;	// 256K indices per frame in the persistent stream
#endif
	unsigned int streamId = 0;
	size_t offset = UploadStream(mIndexStream, GL_ELEMENT_ARRAY_BUFFER, maxStream, regionSize, mMergedIndices.Data(), batch.mergedIndices * sizeof(uint32_t), streamId);
	if (offset == SIZE_MAX)
	{
		mCurrentIndexBuffer = nullptr;
		return false;
	}
	GLBuffer::FlushPendingWrites();
	drawcalls.Clock();
	glDrawElements(GL_TRIANGLES, batch.mergedIndices, GL_UNSIGNED_INT, (void *)(intptr_t)offset);
	drawcalls.Unclock();
	batchStats.mergedDraws++;
	mCurrentIndexBuffer = nullptr;	// the stream buffer is bound as element array buffer now
	return true;
}

void FGLRenderState::ReleaseBatchResources()
{
	if (mInstanceStream.id || mInstanceStream.persistentId) GLVertexBuffer::InstanceStreamGone();	// (OpenGL ES 3.2: still on its binding point)
	if (mInstanceStream.id) glDeleteBuffers(1, &mInstanceStream.id);
	if (mIndexStream.id) glDeleteBuffers(1, &mIndexStream.id);
	if (mIndirectStream.id) glDeleteBuffers(1, &mIndirectStream.id);
	if (mIndirectStream.persistentId) glDeleteBuffers(1, &mIndirectStream.persistentId);
	// deleting a mapped buffer releases its mapping
	if (mInstanceStream.persistentId) glDeleteBuffers(1, &mInstanceStream.persistentId);
	if (mIndexStream.persistentId) glDeleteBuffers(1, &mIndexStream.persistentId);
	for (void *&fence : mStreamFences)
	{
		if (fence) glDeleteSync((GLsync)fence);
		fence = nullptr;
	}
	mStreamFrame = 0;
	mStreamFrameWritten = false;
	mStreamFrameUsable = true;
	mInstanceStream = {};
	mIndexStream = {};
	mIndirectStream = {};
	mMergedIndices.Reset();
	mBatchCaps = -1;
}

}
