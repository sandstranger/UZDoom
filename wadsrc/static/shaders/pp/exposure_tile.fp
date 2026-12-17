/*
** exposure_tile.fp
**
** The camera exposure's passes for tile based GPUs (PPCameraExposure::RenderTiles)
**
**---------------------------------------------------------------------------
**
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
** exposureextract.fp, exposureaverage.fp and exposurecombine.fp with more than one halving a pass:
**  EXTRACT  the scene to an eighth of its size (three halvings): the brightest channel of 4 x 4 taps, their average
**  COMBINE  the last image (32 x 32 at most) to the one value, adapted from the last frame's: read from a texture, not
**           blended (OpenGL ES blends no 32 bit float target without GL_EXT_float_blend)
**  neither  a 32nd of the size (five halvings)
** The taps lie evenly over the part of the source a pixel stands for, whatever its size: no row or column of it is
** left out, as the halvings of odd sizes do (the old average is up to 5% off). 16 x 16 of them over 32 x 32 texels
** sit on the corners between texel pairs, the linear filter averages each pair: the exact average. Every pass a level
** of the old was a render pass of its own: the scene to its one value in 3 passes, at any size up to 4K.
*/

layout(location=0) in vec2 TexCoord;
layout(location=0) out vec4 FragColor;

layout(binding=0) uniform sampler2D SourceTexture;
#ifdef COMBINE
layout(binding=1) uniform sampler2D LastExposureTexture;
#endif

float Light(vec2 uv)
{
#ifdef EXTRACT
	vec3 color = texture(SourceTexture, Offset + uv * Scale).rgb;
	return max(max(color.r, color.g), color.b);
#else
	return texture(SourceTexture, uv).x;
#endif
}

#ifdef EXTRACT
#define TAPS 4
#else
#define TAPS 16
#endif

void main()
{
	// the part of the source this pixel stands for: the same everywhere in the pass
	vec2 cell = vec2(dFdx(TexCoord.x), dFdy(TexCoord.y));
	float light = 0.0;
	for (int j = 0; j < TAPS; j++)
	{
		float y = TexCoord.y + ((float(j) + 0.5) / float(TAPS) - 0.5) * cell.y;
		for (int i = 0; i < TAPS; i++)
			light += Light(vec2(TexCoord.x + ((float(i) + 0.5) / float(TAPS) - 0.5) * cell.x, y));
	}
	light *= 1.0 / float(TAPS * TAPS);

#ifdef COMBINE
	float exposureAdjustment = 1.0 / max(ExposureBase + light * ExposureScale, ExposureMin);
	if (ExposureSpeed < 1.0)
		exposureAdjustment = mix(texture(LastExposureTexture, vec2(0.5)).x, exposureAdjustment, ExposureSpeed);
	FragColor = vec4(exposureAdjustment, 0.0, 0.0, 1.0);
#else
	FragColor = vec4(light, 0.0, 0.0, 1.0);
#endif
}
