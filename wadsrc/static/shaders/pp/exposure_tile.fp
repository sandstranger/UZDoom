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
**  EXTRACT  the scene to an eighth of its size (three halvings): the brightest channel of 16 taps, their average
**  COMBINE  the last, small image to the one value, adapted from the last frame's: read from a texture, not blended
**           (OpenGL ES blends no 32 bit float target without GL_EXT_float_blend)
**  neither  a quarter of the size (two halvings)
** The 16 taps lie evenly over the part of the source a pixel stands for, whatever its size: no row or column of it is
** left out, as the halvings of odd sizes do (the old average is up to 5% off).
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

void main()
{
	// the part of the source this pixel stands for: the same everywhere in the pass
	vec2 cell = vec2(dFdx(TexCoord.x), dFdy(TexCoord.y));
	vec4 taps = vec4(-0.375, -0.125, 0.125, 0.375);
	vec4 x = TexCoord.x + taps * cell.x;
	vec4 y = TexCoord.y + taps * cell.y;
	float light =
		Light(vec2(x.x, y.x)) + Light(vec2(x.y, y.x)) + Light(vec2(x.z, y.x)) + Light(vec2(x.w, y.x)) +
		Light(vec2(x.x, y.y)) + Light(vec2(x.y, y.y)) + Light(vec2(x.z, y.y)) + Light(vec2(x.w, y.y)) +
		Light(vec2(x.x, y.z)) + Light(vec2(x.y, y.z)) + Light(vec2(x.z, y.z)) + Light(vec2(x.w, y.z)) +
		Light(vec2(x.x, y.w)) + Light(vec2(x.y, y.w)) + Light(vec2(x.z, y.w)) + Light(vec2(x.w, y.w));
	light *= 0.0625;

#ifdef COMBINE
	float exposureAdjustment = 1.0 / max(ExposureBase + light * ExposureScale, ExposureMin);
	if (ExposureSpeed < 1.0)
		exposureAdjustment = mix(texture(LastExposureTexture, vec2(0.5)).x, exposureAdjustment, ExposureSpeed);
	FragColor = vec4(exposureAdjustment, 0.0, 0.0, 1.0);
#else
	FragColor = vec4(light, 0.0, 0.0, 1.0);
#endif
}
