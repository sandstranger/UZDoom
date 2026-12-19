/*
** depthblur.fp
**
**
**
**---------------------------------------------------------------------------
**
** Copyright 2016 Magnus Norddahl
** Copyright 2017-2025 GZDoom Maintainers and Contributors
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
*/

layout(location=0) in vec2 TexCoord;
layout(location=0) out vec4 FragColor;

layout(binding=0) uniform sampler2D AODepthTexture;	// the occlusion (R8)
layout(binding=1) uniform sampler2D DepthTexture;		// the linear depth of the same texels (R32F)

#define KERNEL_RADIUS 3.0

void AddSample(vec2 blurSample, float r, float centerDepth, inout float totalAO, inout float totalW)
{
	const float blurSigma = KERNEL_RADIUS * 0.5;
	const float blurFalloff = 1.0 / (2.0 * blurSigma * blurSigma);

	float ao = blurSample.x;
	float z = blurSample.y;

	float deltaZ = (z - centerDepth) * BlurSharpness;
	float w = exp2(-r * r * blurFalloff - deltaZ * deltaZ);

	totalAO += w * ao;
	totalW += w;
}

void main()
{
#define SAMPLE(offset) vec2(textureOffset(AODepthTexture, TexCoord, offset).x, textureOffset(DepthTexture, TexCoord, offset).x)
	vec2 centerSample = SAMPLE(ivec2( 0, 0));
	float centerDepth = centerSample.y;
	float totalAO = centerSample.x;
	float totalW = 1.0;

#if defined(BLUR_HORIZONTAL)
	AddSample(SAMPLE(ivec2(-3, 0)), 3.0, centerDepth, totalAO, totalW);
	AddSample(SAMPLE(ivec2(-2, 0)), 2.0, centerDepth, totalAO, totalW);
	AddSample(SAMPLE(ivec2(-1, 0)), 1.0, centerDepth, totalAO, totalW);
	AddSample(SAMPLE(ivec2( 1, 0)), 1.0, centerDepth, totalAO, totalW);
	AddSample(SAMPLE(ivec2( 2, 0)), 2.0, centerDepth, totalAO, totalW);
	AddSample(SAMPLE(ivec2( 3, 0)), 3.0, centerDepth, totalAO, totalW);
#else
	AddSample(SAMPLE(ivec2(0, -3)), 3.0, centerDepth, totalAO, totalW);
	AddSample(SAMPLE(ivec2(0, -2)), 2.0, centerDepth, totalAO, totalW);
	AddSample(SAMPLE(ivec2(0, -1)), 1.0, centerDepth, totalAO, totalW);
	AddSample(SAMPLE(ivec2(0,  1)), 1.0, centerDepth, totalAO, totalW);
	AddSample(SAMPLE(ivec2(0,  2)), 2.0, centerDepth, totalAO, totalW);
	AddSample(SAMPLE(ivec2(0,  3)), 3.0, centerDepth, totalAO, totalW);
#endif

	float fragAO = totalAO / totalW;

#if defined(BLUR_HORIZONTAL)
	FragColor = vec4(fragAO, 0.0, 0.0, 1.0);
#else
	FragColor = vec4(pow(clamp(fragAO, 0.0, 1.0), PowExponent), 0.0, 0.0, 1.0);
#endif
}
