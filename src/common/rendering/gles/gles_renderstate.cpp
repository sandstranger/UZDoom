/*
** gles_renderstate.cpp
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


#include "gles_system.h"
#include "hw_cvars.h"
#include "flatvertices.h"
#include "gles_shader.h"
#include "gles_renderer.h"
#include "hw_lightbuffer.h"
#include "hw_bonebuffer.h"
#include "gles_renderbuffers.h"
#include "gles_hwtexture.h"
#include "gles_buffers.h"
#include "gles_renderer.h"
#include "gles_samplers.h"

#include "hw_clock.h"
#include "hw_multidrawtest.h"
#include "printf.h"

#include "hwrenderer/data/hw_viewpointbuffer.h"

#include "hw_batching.h"
#include "engineerrors.h"
#include "flatvertices.h"
#include "printf.h"
#include <stddef.h>
#include <algorithm>

EXTERN_CVAR(Bool, gl_es_persistent_buffers)
EXTERN_CVAR(Bool, r_batch_multidraw)

namespace OpenGLESRenderer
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
	mInstancedVariant = 0;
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

bool FGLRenderState::ApplyShader()
{
	static const float nulvec[] = { 0.f, 0.f, 0.f, 0.f };

	ShaderFlavourData flavour;

	// Need to calc light data now in order to select correct shader
	float* lightPtr = NULL;
	int modLights = 0;
	int subLights = 0;
	int addLights = 0;
	int totalLights = 0;

	flavour.hasSpotLight = false;
	const float *lightGridPtr = nullptr;	// the surface's light grid (FDynLightData::BuildGrid), for listedLights lights
	int listedLights = 0;

	if (mLightIndex >= 0)
	{
		lightPtr = ((float*)screen->mLights->GetBuffer()->Memory());
		lightPtr += ((int64_t)mLightIndex * 4);

		// Calculate how much light data there is to upload, this is stored in the first 4 floats
		modLights = int(lightPtr[1]) / LIGHT_VEC4_NUM;
		subLights = (int(lightPtr[2]) - int(lightPtr[1])) / LIGHT_VEC4_NUM;
		addLights = (int(lightPtr[3]) - int(lightPtr[2])) / LIGHT_VEC4_NUM;

		// Here we limit the number of lights, but don't change the light data so priority has to be mod, sub then add
		if (modLights > (int)gles.maxlights)
			modLights = gles.maxlights;

		if (modLights + subLights > (int)gles.maxlights)
			subLights = gles.maxlights - modLights;

		if (modLights + subLights + addLights > (int)gles.maxlights)
			addLights = gles.maxlights - modLights - subLights;

		totalLights = modLights + subLights + addLights;

		// The grid follows the lights of the list, all of them
		if (lightPtr[0] > 0.f && gles.lightGrid)
		{
			listedLights = int(lightPtr[3]) / LIGHT_VEC4_NUM;
			lightGridPtr = lightPtr + 4 + int(lightPtr[3]) * 4;
			flavour.lightGrid = true;
		}

		// Skip passed the first 4 floats so the upload below only contains light data
		lightPtr += 4;

		float* findSpotsPtr = lightPtr + 11; // The 11th float contains '1' if the light is a spot light, see hw_dynlightdata.cpp

		for (int n = 0; n < totalLights; n++)
		{
			if (*findSpotsPtr > 0) // This is a spot light
			{
				flavour.hasSpotLight = true;
				break;
			}
			findSpotsPtr += LIGHT_VEC4_NUM * 4;
		}
	}


	int tm = GetTextureModeAndFlags(mTempTM);
	flavour.textureMode = tm & 0xffff;
	flavour.texFlags = tm >> 16; //Move flags to start of word

	if (mTextureClamp && flavour.textureMode == TM_NORMAL) flavour.textureMode = TM_CLAMPY; // fixme. Clamp can now be combined with all modes.

	if (flavour.textureMode == -1)
		flavour.textureMode = 0;


	flavour.blendFlags = (int)(mStreamData.uTextureAddColor.a + 0.01);
	flavour.paletteInterpolate = !!(flavour.blendFlags & 0x4000);

	flavour.twoDFog = false;
	flavour.fogEnabled = false;
	flavour.fogEquationRadial = false;
	flavour.colouredFog = false;

	flavour.fogEquationRadial = (gl_fogmode == 2);

	flavour.twoDFog = false;
	flavour.fogEnabled = false;
	flavour.colouredFog = false;

	if (mFogEnabled)
	{
		if (mFogEnabled == 2)
		{
			flavour.twoDFog = true;
		}
		else if (gl_fogmode)
		{
			flavour.fogEnabled = true;

			if ((GetFogColor() & 0xffffff) != 0)
				flavour.colouredFog = true;
		}
	}

	flavour.doDesaturate = mStreamData.uDesaturationFactor != 0;
	flavour.useULightLevel = (mLightParms[3] >= 0); //#define uLightLevel uLightAttr.a

	// Yes create shaders for all combinations of active lights to avoid more branches
	flavour.dynLightsMod = (modLights > 0);
	flavour.dynLightsSub = (subLights > 0);
	flavour.dynLightsAdd = (addLights > 0);

	flavour.useObjectColor2 = (mStreamData.uObjectColor2.a > 0);
	flavour.useGlowTopColor = mGlowEnabled && (mStreamData.uGlowTopColor[3] > 0);
	flavour.useGlowBottomColor = mGlowEnabled && (mStreamData.uGlowBottomColor[3] > 0);

	flavour.useColorMap = (mColorMapSpecial >= CM_FIRSTSPECIALCOLORMAP) || (mColorMapFlash != 1);

	flavour.buildLighting = (mHwUniforms->mPalLightLevels >> 16) == 5; // Build engine mode
	flavour.bandedSwLight = !!(mHwUniforms->mPalLightLevels & 0xFF);
	// Light mode 16 (vanilla Doom's light equations) only changes the software lighting path
	flavour.vanillaLighting = flavour.useULightLevel && (mHwUniforms->mPalLightLevels >> 16) == 16;
	flavour.lightBlendMode = clamp(mHwUniforms->mLightBlendMode, 0, 2);

#ifdef NPOT_EMULATION
	flavour.npotEmulation = (mStreamData.uNpotEmulation.Y != 0);
#endif

	flavour.instancing = mInstancedVariant;

	// Selaco's lightmaps: the level has them and the vertices have lightmap coordinates (walls, flats, sprites:
	// not the 2D drawing, the instanced walls and sprites or the lightmap composite pass itself; the multi draws'
	// commands draw the vertices themselves, with their lightmap coordinates)
	flavour.lightmaps = GLRenderer->LightmapsActive() && mSpecialEffect <= EFF_NONE && (mInstancedVariant == 0 || mInstancedVariant == 4) &&
		mVertexBuffer != nullptr && static_cast<GLVertexBuffer*>(mVertexBuffer)->HasAttribute(VATTR_LIGHTMAP);
	if (flavour.lightmaps)
		GLRenderer->BindLightmaps();

	auto previous = activeShader ? activeShader->cur : nullptr;
	if (mSpecialEffect > EFF_NONE)
	{
		activeShader = GLRenderer->mShaderManager->BindEffect(mSpecialEffect, mPassType, flavour);
	}
	else
	{
		activeShader = GLRenderer->mShaderManager->Get(mTextureEnabled ? mEffectState : SHADER_NoTexture, mAlphaThreshold >= 0.f, mPassType);

		activeShader->Bind(flavour);
	}
	if (activeShader && activeShader->cur != previous) batchStats.shaderSwitches++;


	if (mHwUniforms)
	{
		activeShader->cur->muProjectionMatrix.Set(&mHwUniforms->ProjectionMatrix);
		activeShader->cur->muViewMatrix.Set(&mHwUniforms->ViewMatrix);
		activeShader->cur->muNormalViewMatrix.Set(&mHwUniforms->NormalViewMatrix);
		activeShader->cur->muCameraPos.Set(&mHwUniforms->mCameraPos.X);
		activeShader->cur->muClipLine.Set(&mHwUniforms->mClipLine.X);
		activeShader->cur->muGlobVis.Set(mHwUniforms->mGlobVis);
		activeShader->cur->muPalLightLevels.Set(mHwUniforms->mPalLightLevels & 0xFF); // JUST pass the pal levels, clear the top bits
		activeShader->cur->muViewHeight.Set(mHwUniforms->mViewHeight);
		activeShader->cur->muClipHeight.Set(mHwUniforms->mClipHeight);
		activeShader->cur->muClipHeightDirection.Set(mHwUniforms->mClipHeightDirection);
		if (gles.shadowMaps) activeShader->cur->muShadowmapFilter.Set(mHwUniforms->mShadowmapFilter);	// the shadow maps' PCF taps
		activeShader->cur->muThickFogDistance.Set(mHwUniforms->mThickFogDistance);
		activeShader->cur->muThickFogMultiplier.Set(mHwUniforms->mThickFogMultiplier);
	}

	glVertexAttrib4fv(VATTR_COLOR, &mStreamData.uVertexColor.X);
	glVertexAttrib4fv(VATTR_NORMAL, &mStreamData.uVertexNormal.X);
	if (flavour.lightmaps)
		glVertexAttrib4f(VATTR_LIGHTMAP, 0.f, 0.f, -1.f, 1.f);	// (no lightmap where a buffer has no coordinates)

	activeShader->cur->muDesaturation.Set(mStreamData.uDesaturationFactor);

	// The built-in shaders have these as compile-time flavour flags; mods' material shaders read the
	// GL renderer's uniforms for them (with the same values as there).
	if (activeShader->mUserShader)
	{
		int fogset = 0;
		if (mFogEnabled)
		{
			if (mFogEnabled == 2) fogset = -3;	// 2D rendering with 'foggy' overlay
			else if ((GetFogColor() & 0xffffff) == 0) fogset = gl_fogmode;
			else fogset = -gl_fogmode;
		}
		activeShader->cur->muFogEnabled.Set(fogset);
		activeShader->cur->muTextureMode.Set(tm);
	}

	activeShader->cur->muLightParms.Set(mLightParms);
	activeShader->cur->muFogColor.Set(mStreamData.uFogColor);
	activeShader->cur->muObjectColor.Set(mStreamData.uObjectColor);
	activeShader->cur->muDynLightColor.Set(&mStreamData.uDynLightColor.X);
	activeShader->cur->muLightProbeColor.Set(&mStreamData.uLightProbeColor.X);
	activeShader->cur->muInterpolationFactor.Set(mStreamData.uInterpolationFactor);
	activeShader->cur->muTimer.Set((double)(screen->FrameTime - firstFrame) * (double)mShaderTimer / 1000.);
	activeShader->cur->muAlphaThreshold.Set(mAlphaThreshold);
	activeShader->cur->muBoneIndexBase.Set(-1);
	activeShader->cur->muClipSplit.Set(mClipSplit);
	activeShader->cur->muSpecularMaterial.Set(mGlossiness, mSpecularLevel);
	activeShader->cur->muAddColor.Set(mStreamData.uAddColor);
	activeShader->cur->muTextureAddColor.Set(mStreamData.uTextureAddColor);
	activeShader->cur->muTextureModulateColor.Set(mStreamData.uTextureModulateColor);
	activeShader->cur->muTextureBlendColor.Set(mStreamData.uTextureBlendColor);
	activeShader->cur->muDetailParms.Set(&mStreamData.uDetailParms.X);
#ifdef NPOT_EMULATION
	activeShader->cur->muNpotEmulation.Set(&mStreamData.uNpotEmulation.X);
#endif

	if (flavour.useColorMap)
	{
		if (mColorMapSpecial < CM_FIRSTSPECIALCOLORMAP || mColorMapSpecial >= CM_MAXCOLORMAP)
		{
			activeShader->cur->muFixedColormapStart.Set( 0,0,0, mColorMapFlash );
			activeShader->cur->muFixedColormapRange.Set( 0,0,0, 1.f );
		}
		else
		{
			FSpecialColormap* scm = &SpecialColormaps[mColorMapSpecial - CM_FIRSTSPECIALCOLORMAP];

			//uniforms.MapStart = { scm->ColorizeStart[0], scm->ColorizeStart[1], scm->ColorizeStart[2], flash };
			activeShader->cur->muFixedColormapStart.Set( scm->ColorizeStart[0], scm->ColorizeStart[1], scm->ColorizeStart[2], mColorMapFlash );
			activeShader->cur->muFixedColormapRange.Set( scm->ColorizeEnd[0] - scm->ColorizeStart[0],
				scm->ColorizeEnd[1] - scm->ColorizeStart[1], scm->ColorizeEnd[2] - scm->ColorizeStart[2], 0.f );
		}
	}

	if (mGlowEnabled || activeShader->cur->currentglowstate)
	{
		activeShader->cur->muGlowTopColor.Set(&mStreamData.uGlowTopColor.X);
		activeShader->cur->muGlowBottomColor.Set(&mStreamData.uGlowBottomColor.X);
		activeShader->cur->muGlowTopPlane.Set(&mStreamData.uGlowTopPlane.X);
		activeShader->cur->muGlowBottomPlane.Set(&mStreamData.uGlowBottomPlane.X);
		activeShader->cur->currentglowstate = mGlowEnabled;
	}

	if (mGradientEnabled || activeShader->cur->currentgradientstate)
	{
		activeShader->cur->muObjectColor2.Set(mStreamData.uObjectColor2);
		activeShader->cur->muGradientTopPlane.Set(&mStreamData.uGradientTopPlane.X);
		activeShader->cur->muGradientBottomPlane.Set(&mStreamData.uGradientBottomPlane.X);
		activeShader->cur->currentgradientstate = mGradientEnabled;
	}

	if (mSplitEnabled || activeShader->cur->currentsplitstate)
	{
		activeShader->cur->muSplitTopPlane.Set(&mStreamData.uSplitTopPlane.X);
		activeShader->cur->muSplitBottomPlane.Set(&mStreamData.uSplitBottomPlane.X);
		activeShader->cur->currentsplitstate = mSplitEnabled;
	}


	if (mTextureMatrixEnabled)
	{
		matrixToGL(mTextureMatrix, activeShader->cur->texturematrix_index);
		activeShader->cur->currentTextureMatrixState = true;
	}
	else if (activeShader->cur->currentTextureMatrixState)
	{
		activeShader->cur->currentTextureMatrixState = false;
		matrixToGL(identityMatrix, activeShader->cur->texturematrix_index);
	}

	if (mModelMatrixEnabled)
	{
		matrixToGL(mModelMatrix, activeShader->cur->modelmatrix_index);
		VSMatrix norm;
		norm.computeNormalMatrix(mModelMatrix);
		matrixToGL(norm, activeShader->cur->normalmodelmatrix_index);
		activeShader->cur->currentModelMatrixState = true;
	}
	else if (activeShader->cur->currentModelMatrixState)
	{
		activeShader->cur->currentModelMatrixState = false;
		matrixToGL(identityMatrix, activeShader->cur->modelmatrix_index);
		matrixToGL(identityMatrix, activeShader->cur->normalmodelmatrix_index);
	}

	// Upload the light data
	if (mLightIndex >= 0)
	{
		// Calculate the total number of vec4s we need
		int totalVectors = totalLights * LIGHT_VEC4_NUM;

		if (totalVectors > (int)gles.numlightvectors)
			totalVectors = gles.numlightvectors;

		if (lightGridPtr)
		{
			// The lights used and, where they end (uLightRange.w), the grid: its two vectors, then the cells with the
			// numbers for as many lights
			static TArray<float> vectors;
			const int words = FDynLightData::GridWords(totalLights), listedWords = FDynLightData::GridWords(listedLights);
			const int gridVectors = FDynLightData::GridVectors(totalLights);
			vectors.Resize((totalVectors + gridVectors) * 4);
			float *to = vectors.Data();
			memcpy(to, lightPtr, totalVectors * 4 * sizeof(float));
			to += totalVectors * 4;
			memcpy(to, lightGridPtr, 8 * sizeof(float));
			for (int cell = 0; cell < FDynLightData::GridCells * FDynLightData::GridCells; cell++)
				memcpy(to + 8 + cell * words, lightGridPtr + 8 + cell * listedWords, words * sizeof(float));
			glUniform4fv(activeShader->cur->lights_index, totalVectors + gridVectors, vectors.Data());
		}
		else
		{
			glUniform4fv(activeShader->cur->lights_index, totalVectors, lightPtr);
		}

		int range[4] = { 0,
			modLights * LIGHT_VEC4_NUM,
			(modLights + subLights) * LIGHT_VEC4_NUM,
			(modLights + subLights + addLights) * LIGHT_VEC4_NUM };

		activeShader->cur->muLightRange.Set(range);
	}

	if (gles.glesMode >= GLES_MODE_OGL3)
	{
		// Upload bone data
		// NOTE, this is pretty inefficient, it will be reloading the same data over and over in a single frame
		// Need to add something to detect a start of new frame then only update the data when it's been changed
		if ((mBoneIndexBase >= 0))
		{
			float* bonesPtr = ((float*)screen->mBones->GetBuffer()->Memory());

			int number = screen->mBones->GetCurrentIndex();

			glUniformMatrix4fv(activeShader->cur->bones_index, number, false, bonesPtr);

			activeShader->cur->muBoneIndexBase.Set(mBoneIndexBase);
		}
	}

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
		stSplitEnabled = mSplitEnabled;
	}

	if (mMaterial.mChanged)
	{
		ApplyMaterial(mMaterial.mMaterial, mMaterial.mClampMode, mMaterial.mTranslation, mMaterial.mOverrideShader);
		mMaterial.mChanged = false;
	}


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

void FGLRenderState::ApplyBuffers()
{
	// an instanced draw follows (GLES 3.2 mode: the colour attribute may stay on the instance stream)
	const bool forInstances = mInstancedVariant != 0;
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
		GLVertexBuffer::RestoreColorAttribute();	// GLES 3.2 mode: back from the instance stream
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

void FGLRenderState::ApplyMaterial(FMaterial *mat, int clampmode, int translation, int overrideshader)
{
	if (mat->Source()->isHardwareCanvas() && !mat->Source()->GetTranslucency())
	{
		mTempTM = TM_OPAQUE;
	}
	else
	{
		mTempTM = TM_NORMAL;
	}
	auto tex = mat->Source();
	mEffectState = overrideshader >= 0 ? overrideshader : mat->GetShaderIndex();
	mShaderTimer = tex->GetShaderSpeed();
	SetSpecular(tex->GetGlossiness(), tex->GetSpecularLevel());
	if (tex->isHardwareCanvas()) static_cast<FCanvasTexture*>(tex->GetTexture())->NeedUpdate();

	clampmode = tex->GetClampMode(clampmode);

	// avoid rebinding the same texture multiple times.
	if (mat == lastMaterial && lastClamp == clampmode && translation == lastTranslation) return;
	lastMaterial = mat;
	lastClamp = clampmode;
	lastTranslation = translation;

	int maxbound = 0;

	int numLayers = mat->NumLayers();
	MaterialLayerInfo* layer;
	auto base = static_cast<FHardwareTexture*>(mat->GetLayer(0, translation, &layer));

	if (base->BindOrCreate(tex->GetTexture(), 0, clampmode, translation, layer->scaleFlags))
	{
		if (!(layer->scaleFlags & CTF_Indexed))
		{
			for (int i = 1; i < numLayers; i++)
			{
				auto systex = static_cast<FHardwareTexture*>(mat->GetLayer(i, 0, &layer));
				// fixme: Upscale flags must be disabled for certain layers.
				systex->BindOrCreate(layer->layerTexture, i, clampmode, 0, layer->scaleFlags);
				maxbound = i;
			}
		}
		else
		{
			for (int i = 1; i < 3; i++)
			{
				auto systex = static_cast<FHardwareTexture*>(mat->GetLayer(i, translation, &layer));
				// (the texture first: the sampler state is the bound texture's - before, the one bound at i got it)
				if (systex->Bind(i, false) != 0)
					GLRenderer->mSamplerManager->BindCached(i, CLAMP_NONE, systex->samplerKey);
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
	if (srcblend != stSrcBlend || dstblend != stDstBlend)
	{
		stSrcBlend = srcblend;
		stDstBlend = dstblend;
		glBlendFunc(srcblend, dstblend);
	}
	if (blendequation != stBlendEquation)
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
	glDepthRangef(min, max);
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

}

void FGLRenderState::Clear(int targets)
{
	FlushForImmediate();
	// A pipeline frame buffer gets its depth/stencil buffer when depth is first cleared into it (HUD
	// models). Clearing a stencil it does not have yet (Draw2D does every frame) needs none.
	if ((targets & CT_Depth) && GLRenderer && GLRenderer->mBuffers)
		GLRenderer->mBuffers->EnsurePipelineDepth();
	// This always clears to default values.
	int gltarget = 0;
	if (targets & CT_Depth)
	{
		gltarget |= GL_DEPTH_BUFFER_BIT;

		glClearDepthf(1);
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
	// Stencil used after the effects (2D drawing with stencil): the pipeline frame buffer needs its buffer
	if (on && GLRenderer && GLRenderer->mBuffers)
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

}

void FGLRenderState::EnableLineSmooth(bool on)
{

}


//==========================================================================
//
//
//
//==========================================================================
void FGLRenderState::ClearScreen()
{
	FlushForImmediate();

	screen->mViewpoints->Set2D(*this, SCREENWIDTH, SCREENHEIGHT);
	SetColor(0, 0, 0);
	Apply();

	glDisable(GL_DEPTH_TEST);

	glDrawArrays(GL_TRIANGLE_STRIP, FFlatVertexBuffer::FULLSCREEN_INDEX, 4);

	glEnable(GL_DEPTH_TEST);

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

	if (gles.depthClampAvailable)
	{
		if (!on) glDisable(GL_DEPTH_CLAMP);
		else glEnable(GL_DEPTH_CLAMP);
	}

	mLastDepthClamp = on;
	return res;
}

//==========================================================================
//
// Draw batching / GPU instancing (hw_batching.cpp). Only in GLES 3.2 mode: the instanced
// shader flavours need GLSL ES 3.20 and the draws vertex attrib binding.
//
//==========================================================================

bool FGLRenderState::BatchingSupported(EBatchKind kind)
{
	if (mBatchCaps < 0)
	{
		mBatchCaps = 0;
		const char *version = (const char *)glGetString(GL_VERSION);
		int major = 0;
		bool es = version && strncmp(version, "OpenGL ES", 9) == 0;
		if (version) sscanf(es ? version + 9 : version, "%*[^0-9]%d", &major);
		if (version && !es) sscanf(version, "%d", &major);
		// The entry points are looked up by name; the context version decides whether they exist.
		bool core = es && major >= 3 && gles.glesMode == GLES_MODE_GLES3;
		if (core && gles.essl320)
		{
			GLint maxAttribs = 0;
			glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &maxAttribs);
			bool instancing = glDrawArraysInstanced && glDrawElementsInstanced && gles.attribBinding &&
				maxAttribs >= BATCH_MIN_VERTEX_ATTRIBS;
			mBatchCaps = 1 | (instancing ? 2 : 0);
			DPrintf(DMSG_NOTIFY, "Draw batching: merged draws available, instancing %s (GL_MAX_VERTEX_ATTRIBS %d)\n",
				instancing ? "available" : "unavailable", maxAttribs);
		}
	}
	if (kind == BK_Draws)
	{
		// each submission's own geometry, a command with its own instance: multi draw indirect with base instances
		// (gles_system.cpp tested both on this context)
		return (mBatchCaps & 2) != 0 && gles.multiDrawIndirect && gles.baseInstance;
	}
	return (mBatchCaps & (kind == BK_Merge ? 1 : 2)) != 0;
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
	return gles.bufferStorage && gl_es_persistent_buffers;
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
		((BUFFERSTORAGE)gles.pBufferStorage)(target, (GLsizeiptr)total, nullptr, GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT);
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
			glBindBuffer(target, 0);
			if (&buf == &mInstanceStream) GLVertexBuffer::InstanceStreamGone();	// (GLES 3.2 mode: still on its binding point)
			glDeleteBuffers(1, &buf.id);
			buf = {};
			mBatchCaps = 0;
			Printf("Draw batching disabled: out of GPU memory for the stream buffer\n");
			return SIZE_MAX;
		}
	}
	offset = buf.pos;
	void *p = glMapBufferRange(target, (GLintptr)offset, (GLsizeiptr)bytes, GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT | GL_MAP_INVALIDATE_RANGE_BIT);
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
// Multi draw indirect (gles.multiDrawIndirect): the items of a batch as commands, one
// glMultiDraw*IndirectEXT per run of items of the same kind (indexed triangles, or a
// primitive of the vertex buffer), in their order - an ordered scope's order stays.
// Instanced: each command's base instance is its item's instance (gles.baseInstance).
//
//==========================================================================

bool FGLRenderState::DrawMultiCommands(FDrawBatch &batch, bool instanced)
{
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
	auto multiDrawArrays = (MultiDrawArraysIndirectProc)gles.pMultiDrawArraysIndirect;
	auto multiDrawElements = (MultiDrawElementsIndirectProc)gles.pMultiDrawElementsIndirect;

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
			if (mIndexBuffer && gles.angle)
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
	unsigned count = batch.instances.Size();
	if (mSpecialEffect > EFF_NONE) return false;
	if (batch.kind == BK_Draws && !(gles.multiDrawIndirect && gles.baseInstance)) return false;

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

	// The instanced flavour of the shader the regular draw would use. It is compiled on first
	// use; if the driver rejects it, instancing is switched off and the batch is replayed.
	mInstancedVariant = batch.kind == BK_Quad ? 1 : (batch.kind == BK_Model ? 2 : (batch.kind == BK_Wall ? 3 : 4));
	try
	{
		Apply();
	}
	catch (CRecoverableError &err)
	{
		mInstancedVariant = 0;
		mBatchCaps &= ~2;
		Printf("Instanced shader flavour unavailable, drawing without instancing:\n%s\n", err.GetMessage());
		return false;
	}
	mInstancedVariant = 0;
	if (!activeShader || !activeShader->cur || activeShader->cur->hShader == 0) return false;

	// GLES 3.2: the instance formats and the divisor belong to binding point GLES32_INSTANCE_BINDING once and for
	// all - one glBindVertexBuffer for the stream; nothing to undo afterwards
	GLVertexBuffer::BindInstances(streamId, offset, sizeof(FInstanceGPU), offsetof(FInstanceGPU, color));

	if (batch.kind == BK_Draws)
	{
		// each item a command of its own geometry, its base instance its instance
		if (!DrawMultiCommands(batch, true)) return false;
		batchStats.instancedDraws++;
		return true;
	}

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
	return true;
}

bool FGLRenderState::DrawMergedBatch(FDrawBatch &batch)
{
	if (gles.multiDrawIndirect && r_batch_multidraw)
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
	drawcalls.Clock();
	glDrawElements(GL_TRIANGLES, batch.mergedIndices, GL_UNSIGNED_INT, (void *)(intptr_t)offset);
	drawcalls.Unclock();
	batchStats.mergedDraws++;
	mCurrentIndexBuffer = nullptr;	// the stream buffer is bound as element array buffer now
	return true;
}

void FGLRenderState::ReleaseBatchResources()
{
	if (mInstanceStream.id || mInstanceStream.persistentId) GLVertexBuffer::InstanceStreamGone();	// (GLES 3.2 mode: still on its binding point)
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

void FGLRenderState::ApplyViewport(void* data)
{
	// The viewpoint uniforms are read from this pointer by every draw, pending batches included.
	FlushForImmediate();
	mHwUniforms = reinterpret_cast<HWViewpointUniforms*>(static_cast<uint8_t*>(data));

}
}
