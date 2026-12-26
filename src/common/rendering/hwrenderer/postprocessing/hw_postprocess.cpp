/*
** hw_postprocess.cpp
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

#include "v_video.h"
#include "hw_postprocess.h"
#include "hw_cvars.h"
#include "hwrenderer/postprocessing/hw_postprocess_cvars.h"
#include "hwrenderer/postprocessing/hw_postprocessshader.h"
#include <random>
#include "texturemanager.h"
#include "filesystem.h"
#include "cmdlib.h"

#include "stats.h"

Postprocess hw_postprocess;

PPResource *PPResource::First = nullptr;
TArray<PostProcessShader> PostProcessShaders;

bool gpuStatActive = false;
bool keepGpuStatActive = false;
FString gpuStatOutput;

ADD_STAT(gpu)
{
	keepGpuStatActive = true;
	return gpuStatOutput;
}

/////////////////////////////////////////////////////////////////////////////

void PPBloom::UpdateTextures(int width, int height)
{
	if (width == lastWidth && height == lastHeight)
		return;

	int bloomWidth = (width + 1) / 2;
	int bloomHeight = (height + 1) / 2;

	for (int i = 0; i < NumBloomLevels; i++)
	{
		auto &blevel = levels[i];
		blevel.Viewport.left = 0;
		blevel.Viewport.top = 0;
		blevel.Viewport.width = (bloomWidth + 1) / 2;
		blevel.Viewport.height = (bloomHeight + 1) / 2;
		// Bloom is non-negative RGB (bloomextract clamps at 0, the alpha is never read) blended into
		// nothing: packed floats keep its range at half the bytes a pass of the chain reads and writes
		blevel.VTexture = { blevel.Viewport.width, blevel.Viewport.height, PixelFormat::Rgb11f };
		blevel.HTexture = { blevel.Viewport.width, blevel.Viewport.height, PixelFormat::Rgb11f };

		bloomWidth = blevel.Viewport.width;
		bloomHeight = blevel.Viewport.height;
	}

	lastWidth = width;
	lastHeight = height;
}

bool PPBloom::Active(int sceneWidth, int sceneHeight, int fixedcm)
{
	// Only bloom things if enabled and no special fixed light mode is active
	return gl_bloom && fixedcm == CM_DEFAULT && !gl_ssao_debug && sceneWidth > 0 && sceneHeight > 0;
}

//-----------------------------------------------------------------------------
//
// The blur for tile based GPUs
//
// The gaussian of BlurStep (7 taps, weights w0 to w3 from its middle out) in both directions and the change of size
// that follows or goes before it are one kernel: the product of a horizontal and a vertical one, symmetric about the
// pixel's middle. A filtered tap between two texels reads both at once, in any ratio, so 4 taps hold 8 texels of a
// direction and 16 the whole kernel.
//
//  TileKeep    blur: the middle texel halved onto the two sides, (w0 / 2, w1) and (w2, w3)
//  TileHalve   blur, then every second pixel between two texels, each half of them: the weights 0.5, 1.5, 2.5 and 3.5
//              texels away are the averages of two neighbouring ones of the blur
//  TileDouble  the source doubled (filtered), then the blur: TileKeep's taps at half the source's texels. Between the
//              source's texels the doubled image is a line, so a tap between two of its pixels differs from them
//              only where a texel's middle lies between them.
//
//-----------------------------------------------------------------------------

BlurTileUniforms PPBloom::TileKernel(const BlurUniforms &blur, TileStep step)
{
	const float w[5] = { blur.SampleWeights[0], blur.SampleWeights[1], blur.SampleWeights[3], blur.SampleWeights[5], 0.f };
	BlurTileUniforms kernel = {};
	float distance[4], weight[4];
	if (step == TileHalve)
	{
		for (int i = 0; i < 4; i++)
		{
			distance[i] = i + 0.5f;
			weight[i] = (w[i] + w[i + 1]) * 0.5f;
		}
	}
	else
	{
		for (int i = 0; i < 4; i++)
		{
			distance[i] = (float)i;
			weight[i] = i == 0 ? w[0] * 0.5f : w[i];
		}
	}
	// (the weights of a narrow blur vanish away from its middle)
	auto join = [&](int i, float &offset, float &sum)
	{
		sum = weight[i] + weight[i + 1];
		offset = sum > 1e-12f ? (distance[i] * weight[i] + distance[i + 1] * weight[i + 1]) / sum : distance[i];
	};
	join(0, kernel.NearOffset, kernel.NearWeight);
	join(2, kernel.FarOffset, kernel.FarWeight);
	kernel.TexelScale = step == TileDouble ? 0.5f : 1.f;
	return kernel;
}

void PPBloom::TileBlurStep(PPRenderState *renderstate, const BlurUniforms &blur, PPTexture &input, PPTexture &output, PPViewport viewport, TileStep step)
{
	renderstate->Clear();
	renderstate->Shader = &TileBlurShaders[step];
	renderstate->Uniforms.Set(TileKernel(blur, step));
	renderstate->Viewport = viewport;
	renderstate->SetInputTexture(0, &input, PPFilterMode::Linear);
	renderstate->SetOutputTexture(&output);
	renderstate->SetNoBlend();
	renderstate->Draw();
}

// level 0's V texture blurred down to the last level and up again: a pass a level each way
PPTexture &PPBloom::TileBlur(PPRenderState *renderstate, const BlurUniforms &blur, int numLevels)
{
	const int last = numLevels - 1;
	for (int i = 0; i < last; i++)
		TileBlurStep(renderstate, blur, levels[i].VTexture, levels[i + 1].VTexture, levels[i + 1].Viewport, TileHalve);
	TileBlurStep(renderstate, blur, levels[last].VTexture, levels[last].HTexture, levels[last].Viewport, TileKeep);
	for (int i = last; i > 0; i--)
		TileBlurStep(renderstate, blur, levels[i].HTexture, levels[i - 1].HTexture, levels[i - 1].Viewport, TileDouble);
	return levels[0].HTexture;
}

void PPBloom::CopyToFinal(PPRenderState *renderstate)
{
	renderstate->Clear();
	renderstate->Shader = &ImageCopy;
	renderstate->Viewport = screen->mScreenViewport;
	renderstate->SetInputCurrent(0);
	renderstate->SetOutputFinal();
	renderstate->SetNoBlend();
	renderstate->Draw();
}

void PPBloom::RenderBloom(PPRenderState *renderstate, int sceneWidth, int sceneHeight, int fixedcm)
{
	if (!Active(sceneWidth, sceneHeight, fixedcm))
	{
		return;
	}

	renderstate->PushGroup("bloom");

	UpdateTextures(sceneWidth, sceneHeight);

	ExtractUniforms extractUniforms;
	extractUniforms.Scale = screen->SceneScale();
	extractUniforms.Offset = screen->SceneOffset();

	auto &level0 = levels[0];

	// Extract blooming pixels from scene texture:
	renderstate->Clear();
	renderstate->Shader = &BloomExtract;
	renderstate->Uniforms.Set(extractUniforms);
	renderstate->Viewport = level0.Viewport;
	renderstate->SetInputCurrent(0, PPFilterMode::Linear);
	renderstate->SetInputTexture(1, hw_postprocess.exposure.Current(renderstate));
	renderstate->SetOutputTexture(&level0.VTexture);
	renderstate->SetNoBlend();
	renderstate->Draw();

	const float blurAmount = gl_bloom_amount;
	BlurUniforms blurUniforms;
	ComputeBlurSamples(7, blurAmount, blurUniforms.SampleWeights);

	if (renderstate->TilePasses)
	{
		PPTexture &bloom = TileBlur(renderstate, blurUniforms, NumBloomLevels);

		// The bloom is not blended over the scene's own image: its pass would begin by loading the whole image back into
		// the tiles. The scene and the bloom go into another target at once instead, the window when nothing follows
		// (PPRenderState::FinalOutputToWindow), else the next pipeline image.
		const IntRect &scene = screen->mSceneViewport, &whole = screen->mScreenViewport;
		if (scene.left == whole.left && scene.top == whole.top && scene.width == whole.width && scene.height == whole.height)
		{
			renderstate->Clear();
			renderstate->Shader = &BloomCompose;
			renderstate->Viewport = whole;
			renderstate->SetInputTexture(0, &bloom, PPFilterMode::Linear);
			renderstate->SetInputCurrent(1);
			renderstate->SetOutputFinal();
			renderstate->SetNoBlend();
			renderstate->Draw();
			renderstate->PopGroup();
			return;
		}
		// a smaller view (a status bar): the whole image into that target first, the bloom blended over its part in the
		// same pass
		CopyToFinal(renderstate);

		renderstate->Clear();
		renderstate->Shader = &BloomCombine;
		renderstate->Viewport = screen->mSceneViewport;
		renderstate->SetInputTexture(0, &bloom, PPFilterMode::Linear);
		renderstate->SetOutputCurrent();
		renderstate->SetAdditiveBlend();
		renderstate->Draw();
		renderstate->PopGroup();
		return;
	}

	// Blur and downscale:
	for (int i = 0; i < NumBloomLevels - 1; i++)
	{
		auto &blevel = levels[i];
		auto &next = levels[i + 1];

		BlurStep(renderstate, blurUniforms, blevel.VTexture, blevel.HTexture, blevel.Viewport, false);
		BlurStep(renderstate, blurUniforms, blevel.HTexture, blevel.VTexture, blevel.Viewport, true);

		// Linear downscale:
		renderstate->Clear();
		renderstate->Shader = &BloomCombine;
		renderstate->Uniforms.Clear();
		renderstate->Viewport = next.Viewport;
		renderstate->SetInputTexture(0, &blevel.VTexture, PPFilterMode::Linear);
		renderstate->SetOutputTexture(&next.VTexture);
		renderstate->SetNoBlend();
		renderstate->Draw();
	}

	// Blur and upscale:
	for (int i = NumBloomLevels - 1; i > 0; i--)
	{
		auto &blevel = levels[i];
		auto &next = levels[i - 1];

		BlurStep(renderstate, blurUniforms, blevel.VTexture, blevel.HTexture, blevel.Viewport, false);
		BlurStep(renderstate, blurUniforms, blevel.HTexture, blevel.VTexture, blevel.Viewport, true);

		// Linear upscale:
		renderstate->Clear();
		renderstate->Shader = &BloomCombine;
		renderstate->Uniforms.Clear();
		renderstate->Viewport = next.Viewport;
		renderstate->SetInputTexture(0, &blevel.VTexture, PPFilterMode::Linear);
		renderstate->SetOutputTexture(&next.VTexture);
		renderstate->SetNoBlend();
		renderstate->Draw();
	}

	BlurStep(renderstate, blurUniforms, level0.VTexture, level0.HTexture, level0.Viewport, false);
	BlurStep(renderstate, blurUniforms, level0.HTexture, level0.VTexture, level0.Viewport, true);

	// Add bloom back to scene texture:
	renderstate->Clear();
	renderstate->Shader = &BloomCombine;
	renderstate->Uniforms.Clear();
	renderstate->Viewport = screen->mSceneViewport;
	renderstate->SetInputTexture(0, &level0.VTexture, PPFilterMode::Linear);
	renderstate->SetOutputCurrent();
	renderstate->SetAdditiveBlend();
	renderstate->Draw();

	renderstate->PopGroup();
}

void PPBloom::RenderBlur(PPRenderState *renderstate, int sceneWidth, int sceneHeight, float gameinfobluramount, bool force)
{
	// No scene, no blur!
	if (sceneWidth <= 0 || sceneHeight <= 0)
		return;

	UpdateTextures(sceneWidth, sceneHeight);

	// first, respect the CVar
	float blurAmount = gl_menu_blur;

	// if CVar is negative, use the gameinfo entry
	if (force || gl_menu_blur < 0)
		blurAmount = gameinfobluramount;

	// if blurAmount == 0 or somehow still returns negative, exit to prevent a crash, clearly we don't want this
	if (blurAmount <= 0.0)
	{
		return;
	}

	renderstate->PushGroup("blur");

	int numLevels = 3;
	assert(numLevels <= NumBloomLevels);

	auto &level0 = levels[0];

	// Grab the area we want to bloom:
	renderstate->Clear();
	renderstate->Shader = &BloomCombine;
	renderstate->Uniforms.Clear();
	renderstate->Viewport = level0.Viewport;
	renderstate->SetInputCurrent(0, PPFilterMode::Linear);
	renderstate->SetOutputTexture(&level0.VTexture);
	renderstate->SetNoBlend();
	renderstate->Draw();

	BlurUniforms blurUniforms;
	ComputeBlurSamples(7, blurAmount, blurUniforms.SampleWeights);

	if (renderstate->TilePasses)
	{
		PPTexture &blurred = TileBlur(renderstate, blurUniforms, numLevels);

		// it covers the image it is made of: straight into the window if the backend offers it, the 2D follows there
		renderstate->Clear();
		renderstate->Shader = &BloomCombine;
		renderstate->Viewport = screen->mScreenViewport;
		renderstate->SetInputTexture(0, &blurred, PPFilterMode::Linear);
		if (renderstate->FinalOutputToWindow)
		{
			renderstate->Shader = &ImageCopy;
			renderstate->SetOutputFinal();
		}
		else
		{
			renderstate->SetOutputCurrent();
		}
		renderstate->SetNoBlend();
		renderstate->Draw();
		renderstate->PopGroup();
		return;
	}

	// Blur and downscale:
	for (int i = 0; i < numLevels - 1; i++)
	{
		auto &blevel = levels[i];
		auto &next = levels[i + 1];

		BlurStep(renderstate, blurUniforms, blevel.VTexture, blevel.HTexture, blevel.Viewport, false);
		BlurStep(renderstate, blurUniforms, blevel.HTexture, blevel.VTexture, blevel.Viewport, true);

		// Linear downscale:
		renderstate->Clear();
		renderstate->Shader = &BloomCombine;
		renderstate->Uniforms.Clear();
		renderstate->Viewport = next.Viewport;
		renderstate->SetInputTexture(0, &blevel.VTexture, PPFilterMode::Linear);
		renderstate->SetOutputTexture(&next.VTexture);
		renderstate->SetNoBlend();
		renderstate->Draw();
	}

	// Blur and upscale:
	for (int i = numLevels - 1; i > 0; i--)
	{
		auto &blevel = levels[i];
		auto &next = levels[i - 1];

		BlurStep(renderstate, blurUniforms, blevel.VTexture, blevel.HTexture, blevel.Viewport, false);
		BlurStep(renderstate, blurUniforms, blevel.HTexture, blevel.VTexture, blevel.Viewport, true);

		// Linear upscale:
		renderstate->Clear();
		renderstate->Shader = &BloomCombine;
		renderstate->Uniforms.Clear();
		renderstate->Viewport = next.Viewport;
		renderstate->SetInputTexture(0, &blevel.VTexture, PPFilterMode::Linear);
		renderstate->SetOutputTexture(&next.VTexture);
		renderstate->SetNoBlend();
		renderstate->Draw();
	}

	BlurStep(renderstate, blurUniforms, level0.VTexture, level0.HTexture, level0.Viewport, false);
	BlurStep(renderstate, blurUniforms, level0.HTexture, level0.VTexture, level0.Viewport, true);

	// Copy blur back to scene texture:
	renderstate->Clear();
	renderstate->Shader = &BloomCombine;
	renderstate->Uniforms.Clear();
	renderstate->Viewport = screen->mScreenViewport;
	renderstate->SetInputTexture(0, &level0.VTexture, PPFilterMode::Linear);
	renderstate->SetOutputCurrent();
	renderstate->SetNoBlend();
	renderstate->Draw();

	renderstate->PopGroup();
}

void PPBloom::BlurStep(PPRenderState *renderstate, const BlurUniforms &blurUniforms, PPTexture &input, PPTexture &output, PPViewport viewport, bool vertical)
{
	renderstate->Clear();
	renderstate->Shader = vertical ? &BlurVertical : &BlurHorizontal;
	renderstate->Uniforms.Set(blurUniforms);
	renderstate->Viewport = viewport;
	renderstate->SetInputTexture(0, &input);
	renderstate->SetOutputTexture(&output);
	renderstate->SetNoBlend();
	renderstate->Draw();
}

float PPBloom::ComputeBlurGaussian(float n, float theta) // theta = Blur Amount
{
	return (float)((1.0f / sqrtf(2 * (float)M_PI * theta)) * expf(-(n * n) / (2.0f * theta * theta)));
}

void PPBloom::ComputeBlurSamples(int sampleCount, float blurAmount, float *sampleWeights)
{
	sampleWeights[0] = ComputeBlurGaussian(0, blurAmount);

	float totalWeights = sampleWeights[0];

	for (int i = 0; i < sampleCount / 2; i++)
	{
		float weight = ComputeBlurGaussian(i + 1.0f, blurAmount);

		sampleWeights[i * 2 + 1] = weight;
		sampleWeights[i * 2 + 2] = weight;

		totalWeights += weight * 2;
	}

	for (int i = 0; i < sampleCount; i++)
	{
		sampleWeights[i] /= totalWeights;
	}
}

/////////////////////////////////////////////////////////////////////////////

void PPLensDistort::Render(PPRenderState *renderstate)
{
	if (gl_lens == 0)
	{
		return;
	}

	float k[4] =
	{
		gl_lens_k,
		gl_lens_k * gl_lens_chromatic,
		gl_lens_k * gl_lens_chromatic * gl_lens_chromatic,
		0.0f
	};
	float kcube[4] =
	{
		gl_lens_kcube,
		gl_lens_kcube * gl_lens_chromatic,
		gl_lens_kcube * gl_lens_chromatic * gl_lens_chromatic,
		0.0f
	};

	float aspect = screen->mSceneViewport.width / (float)screen->mSceneViewport.height;

	// Scale factor to keep sampling within the input texture
	float r2 = aspect * aspect * 0.25f + 0.25f;
	float sqrt_r2 = sqrt(r2);
	float f0 = 1.0f + max(r2 * (k[0] + kcube[0] * sqrt_r2), 0.0f);
	float f2 = 1.0f + max(r2 * (k[2] + kcube[2] * sqrt_r2), 0.0f);
	float f = max(f0, f2);
	float scale = 1.0f / f;

	LensUniforms uniforms;
	uniforms.AspectRatio = aspect;
	uniforms.Scale = scale;
	uniforms.LensDistortionCoefficient = k;
	uniforms.CubicDistortionValue = kcube;

	renderstate->PushGroup("lens");

	renderstate->Clear();
	renderstate->Shader = &Lens;
	renderstate->Uniforms.Set(uniforms);
	renderstate->Viewport = screen->mScreenViewport;
	renderstate->SetInputCurrent(0, PPFilterMode::Linear);
	renderstate->SetOutputFinal();
	renderstate->SetNoBlend();
	renderstate->Draw();

	renderstate->PopGroup();
}

/////////////////////////////////////////////////////////////////////////////

void PPFXAA::Render(PPRenderState *renderstate)
{
	if (0 == gl_fxaa)
	{
		return;
	}

	CreateShaders();

	FXAAUniforms uniforms;
	uniforms.ReciprocalResolution = { 1.0f / screen->mScreenViewport.width, 1.0f / screen->mScreenViewport.height };

	renderstate->PushGroup("fxaa");

	renderstate->Clear();
	// the luma into the image's alpha: at the end of the pass that made the image, or in one of its own
	if (!renderstate->InPlaceMaps || !renderstate->MapInPlace(PPPixelMap::Luma))
	{
		renderstate->Shader = &FXAALuma;
		renderstate->Uniforms.Clear();
		renderstate->Viewport = screen->mScreenViewport;
		renderstate->SetInputCurrent(0, PPFilterMode::Nearest);
		renderstate->SetOutputNext();
		renderstate->SetNoBlend();
		renderstate->Draw();
	}

	renderstate->Viewport = screen->mScreenViewport;
	renderstate->SetNoBlend();
	renderstate->Shader = &FXAA;
	renderstate->Uniforms.Set(uniforms);
	renderstate->SetInputCurrent(0, PPFilterMode::Linear);
	renderstate->SetOutputFinal();
	renderstate->Draw();

	renderstate->PopGroup();
}

int PPFXAA::GetMaxVersion()
{
	return screen->glslversion >= 4.f ? 400 : 330;
}

void PPFXAA::CreateShaders()
{
	if (LastQuality == gl_fxaa)
		return;

	FXAALuma = { "shaders/pp/fxaa.fp", "#define FXAA_LUMA_PASS\n", {} };
	FXAA = { "shaders/pp/fxaa.fp", GetDefines(), FXAAUniforms::Desc(), GetMaxVersion() };
	LastQuality = gl_fxaa;
}

FString PPFXAA::GetDefines()
{
	int quality;

	switch (gl_fxaa)
	{
	default:
	case IFXAAShader::Low:     quality = 10; break;
	case IFXAAShader::Medium:  quality = 12; break;
	case IFXAAShader::High:    quality = 29; break;
	case IFXAAShader::Extreme: quality = 39; break;
	}

	const int gatherAlpha = GetMaxVersion() >= 400 ? 1 : 0;

	// TODO: enable FXAA_GATHER4_ALPHA on OpenGL earlier than 4.0
	// when GL_ARB_gpu_shader5/GL_NV_gpu_shader5 extensions are supported

	FString result;
	result.Format(
		"#define FXAA_QUALITY__PRESET %i\n"
		"#define FXAA_GATHER4_ALPHA %i\n",
		quality, gatherAlpha);

	return result;
}

/////////////////////////////////////////////////////////////////////////////

void PPCameraExposure::Render(PPRenderState *renderstate, int sceneWidth, int sceneHeight)
{
	CameraTexture.KeepBackend = true;	// the exposure adapts from the previous frame's value
	if (!gl_bloom)
	{
		return;
	}

	renderstate->PushGroup("exposure");

	if (renderstate->TilePasses)
	{
		RenderTiles(renderstate, sceneWidth, sceneHeight);
		renderstate->PopGroup();
		return;
	}

	UpdateTextures(sceneWidth, sceneHeight);

	ExposureExtractUniforms extractUniforms;
	extractUniforms.Scale = screen->SceneScale();
	extractUniforms.Offset = screen->SceneOffset();

	ExposureCombineUniforms combineUniforms;
	combineUniforms.ExposureBase = gl_exposure_base;
	combineUniforms.ExposureMin = gl_exposure_min;
	combineUniforms.ExposureScale = gl_exposure_scale;
	combineUniforms.ExposureSpeed = gl_exposure_speed;

	auto &level0 = ExposureLevels[0];

	// Extract light blevel from scene texture:
	renderstate->Clear();
	renderstate->Shader = &ExposureExtract;
	renderstate->Uniforms.Set(extractUniforms);
	renderstate->Viewport = level0.Viewport;
	renderstate->SetInputCurrent(0, PPFilterMode::Linear);
	renderstate->SetOutputTexture(&level0.Texture);
	renderstate->SetNoBlend();
	renderstate->Draw();

	// Find the average value:
	for (size_t i = 0; i + 1 < ExposureLevels.size(); i++)
	{
		auto &blevel = ExposureLevels[i];
		auto &next = ExposureLevels[i + 1];

		renderstate->Shader = &ExposureAverage;
		renderstate->Uniforms.Clear();
		renderstate->Viewport = next.Viewport;
		renderstate->SetInputTexture(0, &blevel.Texture, PPFilterMode::Linear);
		renderstate->SetOutputTexture(&next.Texture);
		renderstate->SetNoBlend();
		renderstate->Draw();
	}

	// Combine average value with current camera exposure:
	renderstate->Shader = &ExposureCombine;
	renderstate->Uniforms.Set(combineUniforms);
	renderstate->Viewport.left = 0;
	renderstate->Viewport.top = 0;
	renderstate->Viewport.width = 1;
	renderstate->Viewport.height = 1;
	renderstate->SetInputTexture(0, &ExposureLevels.back().Texture, PPFilterMode::Linear);
	renderstate->SetOutputTexture(&CameraTexture);
	if (!FirstExposureFrame && CameraTexture.Backend)
		renderstate->SetAlphaBlend();
	else
		renderstate->SetNoBlend();
	renderstate->Draw();

	renderstate->PopGroup();

	FirstExposureFrame = false;
}

//-----------------------------------------------------------------------------
//
// The exposure for tile based GPUs: the scene to an eighth in one pass, then a
// 32nd a pass, and the last pixels (32 x 32 at most) with the adaptation: 3
// passes for any scene up to 4K instead of 13 (5 with a quarter a pass)
// (exposure_tile.fp)
//
//-----------------------------------------------------------------------------

void PPCameraExposure::RenderTiles(PPRenderState *renderstate, int sceneWidth, int sceneHeight)
{
	TileCamera[0].KeepBackend = TileCamera[1].KeepBackend = true;	// carried from frame to frame
	if (sceneWidth != TileWidth || sceneHeight != TileHeight)
	{
		TileWidth = sceneWidth;
		TileHeight = sceneHeight;
		TileLevels.clear();
		int width = max((sceneWidth + 4) / 8, 1), height = max((sceneHeight + 4) / 8, 1);
		for (;;)
		{
			PPExposureLevel level;
			level.Viewport.left = 0;
			level.Viewport.top = 0;
			level.Viewport.width = width;
			level.Viewport.height = height;
			level.Texture = { width, height, PixelFormat::R16f };
			TileLevels.push_back(std::move(level));
			if (width <= 32 && height <= 32) break;
			width = max((width + 16) / 32, 1);
			height = max((height + 16) / 32, 1);
		}
	}

	// The exposure is one value, whatever the size of the scene it was measured in: a savegame's picture or a new
	// resolution goes on from it (starting over made the bloom jump after every save). Nothing to go on from only when
	// its texture does not exist: the first frame, or a renderer started anew.
	const bool firstFrame = !TileCamera[TileCameraIndex].Backend;

	ExposureTileUniforms uniforms = {};
	uniforms.Scale = screen->SceneScale();
	uniforms.Offset = screen->SceneOffset();
	uniforms.ExposureBase = gl_exposure_base;
	uniforms.ExposureMin = gl_exposure_min;
	uniforms.ExposureScale = gl_exposure_scale;
	uniforms.ExposureSpeed = firstFrame ? 1.f : clamp<float>(gl_exposure_speed, 0.f, 1.f);

	for (size_t i = 0; i < TileLevels.size(); i++)
	{
		renderstate->Clear();
		renderstate->Viewport = TileLevels[i].Viewport;
		if (i == 0)
		{
			renderstate->Shader = &TileExtract;
			renderstate->Uniforms.Set(uniforms);
			renderstate->SetInputCurrent(0, PPFilterMode::Linear);
		}
		else
		{
			renderstate->Shader = &TileAverage;
			renderstate->SetInputTexture(0, &TileLevels[i - 1].Texture, PPFilterMode::Linear);
		}
		renderstate->SetOutputTexture(&TileLevels[i].Texture);
		renderstate->SetNoBlend();
		renderstate->Draw();
	}

	PPTexture &before = TileCamera[TileCameraIndex];
	TileCameraIndex ^= 1;
	renderstate->Clear();
	renderstate->Shader = &TileCombine;
	renderstate->Uniforms.Set(uniforms);
	renderstate->Viewport.left = 0;
	renderstate->Viewport.top = 0;
	renderstate->Viewport.width = 1;
	renderstate->Viewport.height = 1;
	renderstate->SetInputTexture(0, &TileLevels.back().Texture, PPFilterMode::Linear);
	renderstate->SetInputTexture(1, &before);
	renderstate->SetOutputTexture(&TileCamera[TileCameraIndex]);
	renderstate->SetNoBlend();
	renderstate->Draw();
}

void PPCameraExposure::UpdateTextures(int width, int height)
{
	// the first level a quarter of the scene a side (it was half): the extract's one filtered tap a texel reads a 2 x 2
	// quad of each 4 x 4 block, a quarter of the pixels, for a value that is an average of the whole scene adapted over
	// frames; the levels after it halve as before. (The tile path, RenderTiles, starts at an eighth.)
	int firstwidth = max(width / 4, 1);
	int firstheight = max(height / 4, 1);

	if (ExposureLevels.size() > 0 && ExposureLevels[0].Viewport.width == firstwidth && ExposureLevels[0].Viewport.height == firstheight)
	{
		return;
	}

	ExposureLevels.clear();

	int i = 0;
	do
	{
		width = max(width / (i == 0 ? 4 : 2), 1);
		height = max(height / (i == 0 ? 4 : 2), 1);

		PPExposureLevel blevel;
		blevel.Viewport.left = 0;
		blevel.Viewport.top = 0;
		blevel.Viewport.width = width;
		blevel.Viewport.height = height;
		// The brightest channel of the scene, averaged down to one pixel: half floats hold it with
		// precision to spare at half the bytes (the first level is a sixteenth of the screen). The 1x1
		// CameraTexture the adaptation blends into over time stays R32f.
		blevel.Texture = { blevel.Viewport.width, blevel.Viewport.height, PixelFormat::R16f };
		ExposureLevels.push_back(std::move(blevel));

		i++;

	} while (width > 1 || height > 1);

	FirstExposureFrame = true;
}

/////////////////////////////////////////////////////////////////////////////

bool PPColormap::Active(int fixedcm, float flash)
{
	return (fixedcm >= CM_FIRSTSPECIALCOLORMAP && fixedcm < CM_MAXCOLORMAP) || flash != 1.f;
}

void PPColormap::Render(PPRenderState *renderstate, int fixedcm, float flash)
{
	ColormapUniforms uniforms;

	if (fixedcm < CM_FIRSTSPECIALCOLORMAP || fixedcm >= CM_MAXCOLORMAP)
	{
		if (flash == 1.f)
			return;

		uniforms.MapStart = { 0,0,0, flash };
		uniforms.MapRange = { 0,0,0, 1.f };
	}
	else
	{
		FSpecialColormap* scm = &SpecialColormaps[fixedcm - CM_FIRSTSPECIALCOLORMAP];

		uniforms.MapStart = { scm->ColorizeStart[0], scm->ColorizeStart[1], scm->ColorizeStart[2], flash };
		uniforms.MapRange = { scm->ColorizeEnd[0] - scm->ColorizeStart[0],
			scm->ColorizeEnd[1] - scm->ColorizeStart[1], scm->ColorizeEnd[2] - scm->ColorizeStart[2], 0.f };
	}

	renderstate->PushGroup("colormap");

	if (renderstate->InPlaceMaps && renderstate->MapInPlace(PPPixelMap::Colormap, &uniforms))
	{
		renderstate->PopGroup();
		return;
	}

	renderstate->Clear();
	renderstate->Shader = &Colormap;
	renderstate->Uniforms.Set(uniforms);
	renderstate->Viewport = screen->mScreenViewport;
	renderstate->SetInputCurrent(0);
	renderstate->SetOutputFinal();
	renderstate->SetNoBlend();
	renderstate->Draw();

	renderstate->PopGroup();
}

/////////////////////////////////////////////////////////////////////////////

void PPTonemap::UpdateTextures()
{
	// level.info->tonemap cannot be ETonemapMode::Palette, so it's fine to only check gl_tonemap here
	if (ETonemapMode((int)gl_tonemap) == ETonemapMode::Palette && !PaletteTexture.Data)
	{
		std::shared_ptr<void> data(new uint32_t[512 * 512], [](void *p) { delete[](uint32_t*)p; });

		uint8_t *lut = (uint8_t *)data.get();
		for (int r = 0; r < 64; r++)
		{
			for (int g = 0; g < 64; g++)
			{
				for (int b = 0; b < 64; b++)
				{
					PalEntry color = GPalette.BaseColors[(uint8_t)PTM_BestColor((uint32_t *)GPalette.BaseColors, (r << 2) | (r >> 4), (g << 2) | (g >> 4), (b << 2) | (b >> 4),
						gl_paltonemap_reverselookup, gl_paltonemap_powtable, 0, 256)];
					int index = ((r * 64 + g) * 64 + b) * 4;
					lut[index] = color.r;
					lut[index + 1] = color.g;
					lut[index + 2] = color.b;
					lut[index + 3] = 255;
				}
			}
		}

		PaletteTexture = { 512, 512, PixelFormat::Rgba8, data };
	}
}

void PPTonemap::Render(PPRenderState *renderstate)
{
	ETonemapMode current_tonemap = (level_tonemap != ETonemapMode::None) ? level_tonemap : ETonemapMode((int)gl_tonemap);

	if (current_tonemap == ETonemapMode::None)
	{
		return;
	}

	UpdateTextures();

	PPShader *shader = nullptr;
	PPPixelMap map;
	switch (current_tonemap)
	{
	default:
	case ETonemapMode::Linear:		shader = &LinearShader; map = PPPixelMap::Linear; break;
	case ETonemapMode::Reinhard:		shader = &ReinhardShader; map = PPPixelMap::Reinhard; break;
	case ETonemapMode::HejlDawson:	shader = &HejlDawsonShader; map = PPPixelMap::HejlDawson; break;
	case ETonemapMode::Uncharted2:	shader = &Uncharted2Shader; map = PPPixelMap::Uncharted2; break;
	case ETonemapMode::Palette:		shader = &PaletteShader; map = PPPixelMap::Palette; break;
	}

	renderstate->PushGroup("tonemap");

	if (renderstate->InPlaceMaps && renderstate->MapInPlace(map, nullptr, map == PPPixelMap::Palette ? &PaletteTexture : nullptr))
	{
		renderstate->PopGroup();
		return;
	}

	renderstate->Clear();
	renderstate->Shader = shader;
	renderstate->Viewport = screen->mScreenViewport;
	renderstate->SetInputCurrent(0);
	if (current_tonemap == ETonemapMode::Palette)
		renderstate->SetInputTexture(1, &PaletteTexture);
	renderstate->SetOutputFinal();
	renderstate->SetNoBlend();
	renderstate->Draw();

	renderstate->PopGroup();
}

/////////////////////////////////////////////////////////////////////////////

PPAmbientOcclusion::PPAmbientOcclusion()
{
	// Must match quality enum in PPAmbientOcclusion::DeclareShaders
	double numDirections[NumAmbientRandomTextures] = { 2.0, 4.0, 8.0 };

	std::mt19937 generator(1337);
	std::uniform_real_distribution<double> distribution(0.0, 1.0);
	for (int quality = 0; quality < NumAmbientRandomTextures; quality++)
	{
		std::shared_ptr<void> data(new int16_t[16 * 4], [](void *p) { delete[](int16_t*)p; });
		int16_t *randomValues = (int16_t *)data.get();

		for (int i = 0; i < 16; i++)
		{
			double angle = 2.0 * M_PI * distribution(generator) / numDirections[quality];
			double x = cos(angle);
			double y = sin(angle);
			double z = distribution(generator);
			double w = distribution(generator);

			randomValues[i * 4 + 0] = (int16_t)clamp(x * 32767.0, -32768.0, 32767.0);
			randomValues[i * 4 + 1] = (int16_t)clamp(y * 32767.0, -32768.0, 32767.0);
			randomValues[i * 4 + 2] = (int16_t)clamp(z * 32767.0, -32768.0, 32767.0);
			randomValues[i * 4 + 3] = (int16_t)clamp(w * 32767.0, -32768.0, 32767.0);
		}

		AmbientRandomTexture[quality] = { 4, 4, PixelFormat::Rgba16_snorm, data };
	}
}

void PPAmbientOcclusion::CreateShaders()
{
	if (gl_ssao == LastQuality)
		return;

	// Must match quality values in PPAmbientOcclusion::UpdateTextures
	int numDirections, numSteps;
	switch (gl_ssao)
	{
	default:
	case LowQuality:    numDirections = 2; numSteps = 4; break;
	case MediumQuality: numDirections = 4; numSteps = 4; break;
	case HighQuality:   numDirections = 8; numSteps = 4; break;
	}

	FString defines;
	defines.Format(R"(
		#define USE_RANDOM_TEXTURE
		#define RANDOM_TEXTURE_WIDTH 4.0
		#define NUM_DIRECTIONS %d.0
		#define NUM_STEPS %d.0
	)", numDirections, numSteps);

	LinearDepth = { "shaders/pp/lineardepth.fp", "", LinearDepthUniforms::Desc() };
	LinearDepthMS = { "shaders/pp/lineardepth.fp", "#define MULTISAMPLE\n", LinearDepthUniforms::Desc() };
	AmbientOcclude = { "shaders/pp/ssao.fp", defines, SSAOUniforms::Desc() };
	AmbientOccludeMS = { "shaders/pp/ssao.fp", defines + "\n#define MULTISAMPLE\n", SSAOUniforms::Desc() };
	BlurVertical = { "shaders/pp/depthblur.fp", "#define BLUR_VERTICAL\n", DepthBlurUniforms::Desc() };
	BlurHorizontal = { "shaders/pp/depthblur.fp", "#define BLUR_HORIZONTAL\n", DepthBlurUniforms::Desc() };
	Combine = { "shaders/pp/ssaocombine.fp", "", AmbientCombineUniforms::Desc() };
	CombineMS = { "shaders/pp/ssaocombine.fp", "#define MULTISAMPLE\n", AmbientCombineUniforms::Desc() };
	CombineWindow = { "shaders/pp/ssaocombine.fp", "#define COMPOSE\n", AmbientCombineUniforms::Desc() };
	CombineRestart = { "shaders/pp/ssaocombine.fp", "#define COMPOSE\n#define RESTART\n", AmbientCombineUniforms::Desc() };
	CombineRestartData = { "shaders/pp/ssaocombine.fp", "#define COMPOSE\n#define RESTART\n#define SCENEDATA\n", AmbientCombineUniforms::Desc() };

	LastQuality = gl_ssao;
}

void PPAmbientOcclusion::UpdateTextures(int width, int height, bool halfDepth)
{
	const PixelFormat depthFormat = halfDepth ? PixelFormat::R16f : PixelFormat::R32f;
	if ((width <= 0 || height <= 0) || (width == LastWidth && height == LastHeight && depthFormat == LinearDepthTexture.Format))
		return;

	// a quarter of the scene a side (it was half): the occlusion is soft and blurred along the depth, and every pass
	// takes its size from these (InvFullResolution, RadiusToScreen, the blur's texel offsets, the combine's filtered
	// read): a sixteenth of the scene's pixels for the linear depth, the occlusion and the two blurs instead of a quarter
	AmbientWidth = (width + 3) / 4;
	AmbientHeight = (height + 3) / 4;

	// Tile-based GPUs: half floats, every occlusion sample and blur tap reads it. Their step is a 2048th of the distance or
	// less, which the bias (gl_ssao_bias) hides: a flat wall stays clean.
	LinearDepthTexture = { AmbientWidth, AmbientHeight, depthFormat };
	// the occlusion alone (R8, a quarter of the bytes of the Rg16f that also carried a copy of the linear depth): the
	// blurs read that depth from LinearDepthTexture itself, the same texel
	Ambient0 = { AmbientWidth, AmbientHeight, PixelFormat::R8 };
	Ambient1 = { AmbientWidth, AmbientHeight, PixelFormat::R8 };

	LastWidth = width;
	LastHeight = height;
}

void PPAmbientOcclusion::Render(PPRenderState *renderstate, float m5, int sceneWidth, int sceneHeight)
{
	if (gl_ssao == 0 || sceneWidth == 0 || sceneHeight == 0 || level_noAmbientOcclusion)
	{
		return;
	}

	CreateShaders();
	UpdateTextures(sceneWidth, sceneHeight, renderstate->TilePasses);

	float bias = gl_ssao_bias;
	float aoRadius = gl_ssao_radius;
	const float blurAmount = gl_ssao_blur;
	float aoStrength = gl_ssao_strength;

	//float tanHalfFovy = tan(fovy * (M_PI / 360.0f));
	float tanHalfFovy = 1.0f / m5;
	float invFocalLenX = tanHalfFovy * (sceneWidth / (float)sceneHeight);
	float invFocalLenY = tanHalfFovy;
	float nDotVBias = clamp(bias, 0.0f, 1.0f);
	float r2 = aoRadius * aoRadius;

	float blurSharpness = 1.0f / blurAmount;

	auto sceneScale = screen->SceneScale();
	auto sceneOffset = screen->SceneOffset();

	int randomTexture = clamp(gl_ssao - 1, 0, NumAmbientRandomTextures - 1);

	LinearDepthUniforms linearUniforms;
	linearUniforms.SampleIndex = 0;
	linearUniforms.LinearizeDepthA = 1.0f / screen->GetZFar() - 1.0f / screen->GetZNear();
	linearUniforms.LinearizeDepthB = max(1.0f / screen->GetZNear(), 1.e-8f);
	linearUniforms.InverseDepthRangeA = 1.0f;
	linearUniforms.InverseDepthRangeB = 0.0f;
	linearUniforms.Scale = sceneScale;
	linearUniforms.Offset = sceneOffset;

	SSAOUniforms ssaoUniforms;
	ssaoUniforms.SampleIndex = 0;
	ssaoUniforms.UVToViewA = { 2.0f * invFocalLenX, 2.0f * invFocalLenY };
	ssaoUniforms.UVToViewB = { -invFocalLenX, -invFocalLenY };
	ssaoUniforms.InvFullResolution = { 1.0f / AmbientWidth, 1.0f / AmbientHeight };
	ssaoUniforms.NDotVBias = nDotVBias;
	ssaoUniforms.NegInvR2 = -1.0f / r2;
	ssaoUniforms.RadiusToScreen = aoRadius * 0.5f / tanHalfFovy * AmbientHeight;
	ssaoUniforms.AOMultiplier = 1.0f / (1.0f - nDotVBias);
	ssaoUniforms.AOStrength = aoStrength;
	ssaoUniforms.Scale = sceneScale;
	ssaoUniforms.Offset = sceneOffset;

	DepthBlurUniforms blurUniforms;
	blurUniforms.BlurSharpness = blurSharpness;
	blurUniforms.PowExponent = gl_ssao_exponent;

	AmbientCombineUniforms combineUniforms;
	combineUniforms.SampleCount = screen->SceneSampleCount();
	combineUniforms.Scale = screen->SceneScale();
	combineUniforms.Offset = screen->SceneOffset();
	combineUniforms.DebugMode = gl_ssao_debug;

	IntRect ambientViewport;
	ambientViewport.left = 0;
	ambientViewport.top = 0;
	ambientViewport.width = AmbientWidth;
	ambientViewport.height = AmbientHeight;

	renderstate->PushGroup("ssao");

	// Calculate linear depth values
	renderstate->Clear();
	const bool msaaInput = screen->SceneDataMultisampled();
	renderstate->Shader = msaaInput ? &LinearDepthMS : &LinearDepth;
	renderstate->Uniforms.Set(linearUniforms);
	renderstate->Viewport = ambientViewport;
	renderstate->SetInputSceneDepth(0);
	renderstate->SetInputSceneColor(1);
	renderstate->SetOutputTexture(&LinearDepthTexture);
	renderstate->SetNoBlend();
	renderstate->Draw();

	// Apply ambient occlusion
	renderstate->Clear();
	renderstate->Shader = msaaInput ? &AmbientOccludeMS : &AmbientOcclude;
	renderstate->Uniforms.Set(ssaoUniforms);
	renderstate->Viewport = ambientViewport;
	renderstate->SetInputTexture(0, &LinearDepthTexture);
	renderstate->SetInputSceneNormal(1);
	renderstate->SetInputTexture(2, &AmbientRandomTexture[randomTexture], PPFilterMode::Nearest, PPWrapMode::Repeat);
	renderstate->SetOutputTexture(&Ambient0);
	renderstate->SetNoBlend();
	renderstate->Draw();

	// Blur SSAO texture
	if (gl_ssao_debug < 2)
	{
		renderstate->Clear();
		renderstate->Shader = &BlurHorizontal;
		renderstate->Uniforms.Set(blurUniforms);
		renderstate->Viewport = ambientViewport;
		renderstate->SetInputTexture(0, &Ambient0);
		renderstate->SetInputTexture(1, &LinearDepthTexture);
		renderstate->SetOutputTexture(&Ambient1);
		renderstate->SetNoBlend();
		renderstate->Draw();

		renderstate->Clear();
		renderstate->Shader = &BlurVertical;
		renderstate->Uniforms.Set(blurUniforms);
		renderstate->Viewport = ambientViewport;
		renderstate->SetInputTexture(0, &Ambient1);
		renderstate->SetInputTexture(1, &LinearDepthTexture);
		renderstate->SetOutputTexture(&Ambient0);
		renderstate->SetNoBlend();
		renderstate->Draw();
	}

	// Add SSAO back to scene texture:
	renderstate->Clear();
	renderstate->Shader = msaaInput ? &CombineMS : &Combine;
	renderstate->Uniforms.Set(combineUniforms);
	renderstate->Viewport = screen->mSceneViewport;
	if (gl_ssao_debug < 4)
		renderstate->SetInputTexture(0, &Ambient0, PPFilterMode::Linear);
	else
		renderstate->SetInputSceneNormal(0, PPFilterMode::Linear);
	renderstate->SetInputSceneFog(1);
	if (renderstate->FinalOutputToWindow || renderstate->RestartScene)
	{
		// the scene, its occlusion and its depth into the window, where the rest of the scene and the frame follow, or
		// into the scene's fresh targets (PPRenderState::RestartScene; with the G-buffer going on, its fog and normals too)
		const bool restart = !renderstate->FinalOutputToWindow, data = restart && renderstate->RestartSceneData;
		renderstate->Shader = data ? &CombineRestartData : restart ? &CombineRestart : &CombineWindow;
		renderstate->SetInputSceneColor(2);
		renderstate->SetInputSceneDepth(3);
		renderstate->SetInputTexture(4, &LinearDepthTexture);	// gl_ssao_debug 3's depth view
		if (data) renderstate->SetInputSceneNormal(5);
		if (restart) renderstate->SetOutputSceneColor();
		else renderstate->SetOutputFinal();
		renderstate->WriteDepth = true;
		renderstate->SetNoBlend();
		renderstate->Draw();
		renderstate->PopGroup();
		return;
	}
	renderstate->SetInputTexture(2, &LinearDepthTexture);	// gl_ssao_debug 3's depth view
	renderstate->SetOutputSceneColor();
	if (gl_ssao_debug != 0)
		renderstate->SetNoBlend();
	else
		renderstate->SetAlphaBlend();
	renderstate->Draw();

	renderstate->PopGroup();
}

/////////////////////////////////////////////////////////////////////////////

PPPresent::PPPresent()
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

	std::shared_ptr<void> pixels(new float[64], [](void *p) { delete[](float*)p; });
	memcpy(pixels.get(), data, 64 * sizeof(float));
	Dither = { 8, 8, PixelFormat::R32f, pixels };
}

/////////////////////////////////////////////////////////////////////////////


void PPShadowMap::Update(PPRenderState* renderstate)
{
	ShadowMapUniforms uniforms;
	uniforms.ShadowmapQuality = (float)gl_shadowmap_quality;
	uniforms.NodesCount = screen->mShadowMap.NodesCount();

	renderstate->PushGroup("shadowmap");

	renderstate->Clear();
	renderstate->Shader = &ShadowMap;
	renderstate->Uniforms.Set(uniforms);
	renderstate->Viewport = { 0, 0, gl_shadowmap_quality, 1024 };
	renderstate->SetShadowMapBuffers(true);
	renderstate->SetOutputShadowMap();
	renderstate->SetNoBlend();
	renderstate->Draw();

	renderstate->PopGroup();
}

/////////////////////////////////////////////////////////////////////////////

CVAR(Bool, gl_custompost, true, 0)

void PPCustomShaders::Run(PPRenderState *renderstate, FString target)
{
	if (!gl_custompost)
		return;

	CreateShaders();

	int width = renderstate->Viewport.width;
	int height = renderstate->Viewport.height;

	if (width > 0 && height > 0 && width <= 16384 && height <= 16384)
	{
		mLastWidth = width;
		mLastHeight = height;
	}

	// the last shader of the stage takes the window if the caller offered it (PPRenderState::FinalOutputToWindow)
	int last = -1;
	for (int i = 0; i < (int)mShaders.size(); i++)
	{
		if (mShaders[i]->Desc->Target == target && mShaders[i]->Desc->Enabled)
			last = i;
	}
	for (int i = 0; i <= last; i++)
	{
		auto &shader = mShaders[i];
		if (shader->Desc->Target == target && shader->Desc->Enabled)
		{
			shader->Run(renderstate, i == last);
		}
	}
}

bool PPCustomShaders::AnyEnabled(const char *target)
{
	if (!gl_custompost)
		return false;
	for (const auto &shader : PostProcessShaders)
	{
		if (shader.Enabled && shader.Target.Compare(target) == 0)	// (as Run's FString ==)
			return true;
	}
	return false;
}

// whether an enabled shader reads LastInputTexture: the copy that keeps it runs only then, and the window tail would
// change what it holds (the image before the pass that went into the window)
bool PPCustomShaders::AnyEnabledUsesLastInput()
{
	if (!gl_custompost)
		return false;
	CreateShaders();
	for (auto &shader : mShaders)
	{
		if (shader->Desc->Enabled && shader->UsesLastInput)
			return true;
	}
	return false;
}

void PPCustomShaders::UpdateLastInputTexture(PPRenderState *renderstate)
{
	// Only for custom shaders that run and read it (LastInputTexture in their source): nothing else reads the last
	// input, and keeping it is a copy of the whole scene every frame. A shader that does not name it gets the old copy
	// bound, or none, and never samples it.
	if (!AnyEnabledUsesLastInput())
		return;

	int width = renderstate->Viewport.width;
	int height = renderstate->Viewport.height;

	if (width <= 0 || height <= 0 || width > 16384 || height > 16384)
		return;

	if (!mLastInputTexture ||
		mLastInputTexture->GetRead()->Width != width ||
		mLastInputTexture->GetRead()->Height != height)
	{
		mLastInputTexture = std::make_unique<PPPersistentBuffer>(width, height, PixelFormat::Rgba16f);
	}

	renderstate->CopyToTexture(mLastInputTexture->GetWrite());

	mLastInputTexture->Swap();
}

void PPCustomShaders::CreateShaders()
{
	if (mShaders.size() == PostProcessShaders.Size())
		return;

	mShaders.clear();

	for (unsigned int i = 0; i < PostProcessShaders.Size(); i++)
	{
		mShaders.push_back(std::make_unique<PPCustomShaderInstance>(&PostProcessShaders[i], &mLastInputTexture));
	}
}

/////////////////////////////////////////////////////////////////////////////

PPCustomShaderInstance::PPCustomShaderInstance(PostProcessShader *desc, std::unique_ptr<PPPersistentBuffer> *lastInputTexture) : Desc(desc), LastInputTexture(lastInputTexture)
{
	// Does the program read the last input? Its source names the sampler, or includes another file that may.
	const int lump = fileSystem.CheckNumForFullName(Desc->ShaderLumpName.GetChars());
	if (lump >= 0)
	{
		const FString code = GetStringFromLump(lump);
		UsesLastInput = code.IndexOf("LastInputTexture") >= 0 || code.IndexOf("#include") >= 0;
	}

	// Build an uniform block to be used as input
	TMap<FString, PostProcessUniformValue>::Iterator it(Desc->Uniforms);
	TMap<FString, PostProcessUniformValue>::Pair *pair;
	size_t offset = 0;
	while (it.NextPair(pair))
	{
		FString type;
		FString name = pair->Key;

		switch (pair->Value.Type)
		{
		case PostProcessUniformType::Float: AddUniformField(offset, name, UniformType::Float, sizeof(float)); break;
		case PostProcessUniformType::Int: AddUniformField(offset, name, UniformType::Int, sizeof(int)); break;
		case PostProcessUniformType::Vec2: AddUniformField(offset, name, UniformType::Vec2, sizeof(float) * 2); break;
		case PostProcessUniformType::Vec3: AddUniformField(offset, name, UniformType::Vec3, sizeof(float) * 3, sizeof(float) * 4); break;
		case PostProcessUniformType::Vec4: AddUniformField(offset, name, UniformType::Vec4, sizeof(float) * 4); break;
		default: break;
		}
	}
	UniformStructSize = ((int)offset + 15) / 16 * 16;

	// Build the input textures
	FString uniformTextures;
	uniformTextures += "layout(binding=0) uniform sampler2D InputTexture;\n";

	TMap<FString, FString>::Iterator itTextures(Desc->Textures);
	TMap<FString, FString>::Pair *pairTextures;
	int binding = 1;
	while (itTextures.NextPair(pairTextures))
	{
		uniformTextures.AppendFormat("layout(binding=%d) uniform sampler2D %s;\n", binding++, pairTextures->Key.GetChars());
	}

	// Setup pipeline
	FString pipelineInOut;
	if (screen->IsVulkan())
	{
		pipelineInOut += "layout(location=0) in vec2 TexCoord;\n";
		pipelineInOut += "layout(location=0) out vec4 FragColor;\n";
	}
	else
	{
		pipelineInOut += "in vec2 TexCoord;\n";
		pipelineInOut += "out vec4 FragColor;\n";
	}

	LastInputTextureBinding = binding;
	uniformTextures.AppendFormat("layout(binding=%d) uniform sampler2D LastInputTexture;\n", LastInputTextureBinding);

	FString prolog;
	prolog += uniformTextures;
	prolog += pipelineInOut;
	// Note: Automatic uniforms (InputTimeDelta, InputTime, InputTimeGame) are added by backends

	Shader = PPShader(Desc->ShaderLumpName, prolog, Fields);
}

void PPCustomShaderInstance::Run(PPRenderState *renderstate, bool last)
{
	renderstate->PushGroup(Desc->Name);

	renderstate->Clear();
	renderstate->Shader = &Shader;
	renderstate->Viewport = screen->mScreenViewport;
	renderstate->SetNoBlend();
	if (last)
		renderstate->SetOutputFinal();
	else
		renderstate->SetOutputNext();
	//renderstate->SetDebugName(Desc->ShaderLumpName.GetChars());

	SetTextures(renderstate);
	SetUniforms(renderstate);

	renderstate->Draw();

	renderstate->PopGroup();
}

void PPCustomShaderInstance::SetTextures(PPRenderState *renderstate)
{
	renderstate->SetInputCurrent(0, PPFilterMode::Linear);

	int textureIndex = 1;
	TMap<FString, FString>::Iterator it(Desc->Textures);
	TMap<FString, FString>::Pair *pair;
	while (it.NextPair(pair))
	{
		FString name = pair->Value;

		if (!name.CompareNoCase("SceneDepth"))
		{
			renderstate->SetInputSceneDepth(textureIndex);
			textureIndex++;
		}
		else
		{
			auto gtex = TexMan.GetGameTexture(TexMan.CheckForTexture(name.GetChars(), ETextureType::Any), true);
			if (gtex && gtex->isValid())
			{
				// Why does this completely circumvent the normal way of handling textures?
				// This absolutely needs fixing because it will also circumvent any potential caching system that may get implemented.
				//
				// To do: fix the above problem by adding PPRenderState::SetInput(FTexture *tex)

				auto tex = gtex->GetTexture();
				auto &pptex = Textures[tex];
				if (!pptex)
				{
					auto buffer = tex->CreateTexBuffer(0);

					std::shared_ptr<void> data(new uint32_t[buffer.mWidth * buffer.mHeight], [](void *p) { delete[](uint32_t*)p; });

					int count = buffer.mWidth * buffer.mHeight;
					uint8_t *pixels = (uint8_t *)data.get();
					for (int i = 0; i < count; i++)
					{
						int pos = i << 2;
						pixels[pos] = buffer.mBuffer[pos + 2];
						pixels[pos + 1] = buffer.mBuffer[pos + 1];
						pixels[pos + 2] = buffer.mBuffer[pos];
						pixels[pos + 3] = buffer.mBuffer[pos + 3];
					}

					pptex = std::make_unique<PPTexture>(buffer.mWidth, buffer.mHeight, PixelFormat::Rgba8, data);
				}

				renderstate->SetInputTexture(textureIndex, pptex.get(), PPFilterMode::Linear, PPWrapMode::Repeat);
				textureIndex++;
			}
		}
	}

	if (LastInputTexture && *LastInputTexture && LastInputTextureBinding >= 0)
	{
		auto texture = (*LastInputTexture)->GetRead();
		if (texture->Backend)
		{
			renderstate->SetInputTexture(LastInputTextureBinding, texture, PPFilterMode::Linear, PPWrapMode::Clamp);
		}
	}
}

void PPCustomShaderInstance::SetUniforms(PPRenderState *renderstate)
{
	TArray<uint8_t> uniforms;
	uniforms.Resize(UniformStructSize);

	TMap<FString, PostProcessUniformValue>::Iterator it(Desc->Uniforms);
	TMap<FString, PostProcessUniformValue>::Pair *pair;
	while (it.NextPair(pair))
	{
		auto it2 = FieldOffset.find(pair->Key);
		if (it2 != FieldOffset.end())
		{
			uint8_t *dst = &uniforms[it2->second];
			float fValues[4];
			int iValues[4];
			switch (pair->Value.Type)
			{
			case PostProcessUniformType::Float:
				fValues[0] = (float)pair->Value.Values[0];
				memcpy(dst, fValues, sizeof(float));
				break;
			case PostProcessUniformType::Int:
				iValues[0] = (int)pair->Value.Values[0];
				memcpy(dst, iValues, sizeof(int));
				break;
			case PostProcessUniformType::Vec2:
				fValues[0] = (float)pair->Value.Values[0];
				fValues[1] = (float)pair->Value.Values[1];
				memcpy(dst, fValues, sizeof(float) * 2);
				break;
			case PostProcessUniformType::Vec3:
				fValues[0] = (float)pair->Value.Values[0];
				fValues[1] = (float)pair->Value.Values[1];
				fValues[2] = (float)pair->Value.Values[2];
				memcpy(dst, fValues, sizeof(float) * 3);
				break;
			case PostProcessUniformType::Vec4:
				fValues[0] = (float)pair->Value.Values[0];
				fValues[1] = (float)pair->Value.Values[1];
				fValues[2] = (float)pair->Value.Values[2];
				fValues[3] = (float)pair->Value.Values[3];
				memcpy(dst, fValues, sizeof(float) * 4);
				break;
			default:
				break;
			}
		}
	}

	auto timeDeltaOffset = FieldOffset.find("InputTimeDelta");
	if (timeDeltaOffset != FieldOffset.end())
	{
		if (uniforms.Size() < timeDeltaOffset->second + sizeof(float))
			uniforms.Resize(static_cast<unsigned>(timeDeltaOffset->second + sizeof(float)));
		memcpy(&uniforms[timeDeltaOffset->second], &renderstate->TimeDelta, sizeof(float));
	}

	auto timeOffset = FieldOffset.find("InputTime");
	if (timeOffset != FieldOffset.end())
	{
		if (uniforms.Size() < timeOffset->second + sizeof(float))
			uniforms.Resize(static_cast<unsigned>(timeOffset->second + sizeof(float)));
		memcpy(&uniforms[timeOffset->second], &renderstate->Time, sizeof(float));
	}

	auto timeGameOffset = FieldOffset.find("InputTimeGame");
	if (timeGameOffset != FieldOffset.end())
	{
		if (uniforms.Size() < timeGameOffset->second + sizeof(float))
			uniforms.Resize(static_cast<unsigned>(timeGameOffset->second + sizeof(float)));
		memcpy(&uniforms[timeGameOffset->second], &renderstate->TimeGame, sizeof(float));
	}

	renderstate->Uniforms.Data = uniforms;
}

void PPCustomShaderInstance::AddUniformField(size_t &offset, const FString &name, UniformType type, size_t fieldsize, size_t alignment)
{
	if (alignment == 0) alignment = fieldsize;
	offset = (offset + alignment - 1) / alignment * alignment;

	FieldOffset[name] = offset;

	auto name2 = std::make_unique<FString>(name);
	auto chars = name2->GetChars();
	FieldNames.push_back(std::move(name2));
	Fields.push_back({ chars, type, offset });
	offset += fieldsize;

	if (fieldsize != alignment) // Workaround for buggy OpenGL drivers that does not do std140 layout correctly for vec3
	{
		name2 = std::make_unique<FString>(name + "_F39350FF12DE_padding");
		chars = name2->GetChars();
		FieldNames.push_back(std::move(name2));
		Fields.push_back({ chars, UniformType::Float, offset });
		offset += alignment - fieldsize;
	}
}


bool PPTonemap::Active() const
{
	return level_tonemap != ETonemapMode::None || ETonemapMode((int)gl_tonemap) != ETonemapMode::None;
}

bool Postprocess::NeedsSceneTexture(bool inPlaceMaps, bool hasSSAO) const
{
	if (gl_bloom || gl_lens || gl_fxaa != 0 || (hasSSAO && gl_ssao != 0) || (tonemap.Active() && !inPlaceMaps))
		return true;
	if (gl_custompost)
	{
		for (const auto &shader : PostProcessShaders)
		{
			if (shader.Enabled) return true;
		}
	}
	return false;
}

bool Postprocess::EndsWithPass1(const PPRenderState *state, int fixedcm, float flash)
{
	if (!state->TilePasses || gl_lens || gl_fxaa != 0)
		return false;
	if (!state->InPlaceMaps && (tonemap.Active() || PPColormap::Active(fixedcm, flash)))
		return false;
	return !customShaders.AnyEnabled("scene") && !customShaders.AnyEnabled("screen") && !customShaders.AnyEnabledUsesLastInput();
}

bool Postprocess::EndsWithSSAO(const PPRenderState *state)
{
	// (a flash or a special colormap may come: only where they are drawn in place)
	return state->InPlaceMaps && !gl_bloom && !gl_ssao_debug && EndsWithPass1(state, CM_DEFAULT, 1.f) && !customShaders.AnyEnabled("beforebloom");
}

void Postprocess::Pass1(PPRenderState* state, int fixedcm, int sceneWidth, int sceneHeight)
{
	// The backend's offer of the window (EndsWithPass1) goes to the last pass here
	const bool window = state->FinalOutputToWindow;
	const bool bloomDraws = PPBloom::Active(sceneWidth, sceneHeight, fixedcm);
	state->FinalOutputToWindow = false;
	exposure.Render(state, sceneWidth, sceneHeight);
	state->FinalOutputToWindow = window && !bloomDraws;
	customShaders.Run(state, "beforebloom");
	if (bloomDraws)
	{
		state->FinalOutputToWindow = window;
		bloom.RenderBloom(state, sceneWidth, sceneHeight, fixedcm);
	}
	else if (state->FinalOutputToWindow)
	{
		// no pass at all (a multisampled scene, which had to be resolved): the image itself
		bloom.CopyToFinal(state);
	}
	state->FinalOutputToWindow = false;
}

void Postprocess::Pass2(PPRenderState* state, int fixedcm, float flash, int sceneWidth, int sceneHeight)
{
	// The backend's offer of the window (PPRenderState::FinalOutputToWindow) goes to the last effect that may draw,
	// by the same tests that make each of them draw; one that then draws nothing leaves the frame in the pipeline.
	int last = -1;
	if (state->FinalOutputToWindow)
	{
		// (a map drawn in place reads no texture and leaves the image where it is)
		if (tonemap.Active() && !state->InPlaceMaps) last = 0;
		if (PPColormap::Active(fixedcm, flash) && !state->InPlaceMaps) last = 1;
		if (gl_lens) last = 2;
		if (gl_fxaa != 0) last = 3;
		if (customShaders.AnyEnabled("scene")) last = 4;
	}
	state->FinalOutputToWindow = last == 0;
	tonemap.Render(state);
	state->FinalOutputToWindow = last == 1;
	colormap.Render(state, fixedcm, flash);
	state->FinalOutputToWindow = last == 2;
	lens.Render(state);
	state->FinalOutputToWindow = last == 3;
	fxaa.Render(state);

	state->FinalOutputToWindow = last == 4;
	customShaders.Run(state, "scene");
	state->FinalOutputToWindow = false;

	customShaders.UpdateLastInputTexture(state);
}
