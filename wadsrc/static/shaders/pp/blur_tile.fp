/*
** blur_tile.fp
**
** One pass of the bloom and the menu blur for tile based GPUs (PPBloom::RenderBloomTiles)
**
**---------------------------------------------------------------------------
**
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
** blur.fp's 7 tap gaussian in both directions at once, with the halving or the doubling of the size that followed or
** went before it in passes of their own: 16 filtered taps, each standing for a 2x2 block of the kernel's texels
** (PPBloom::TileKernel), and one pass where there were three. Every pass of a tile based GPU writes its whole target
** out of the tile memory and the next one reads it back.
*/

layout(location=0) in vec2 TexCoord;
layout(location=0) out vec4 FragColor;

// The colors (Rgb11f bloom levels, the 8 bit scene) are read and summed as mediump: half floats hold them exactly
// and take half the registers. The texture coordinates stay highp.
precision mediump sampler2D;
layout(binding=0) uniform sampler2D SourceTexture;

mediump vec3 BlurRow(vec4 x, float y, mediump float nearWeight, mediump float farWeight)
{
	return
		(texture(SourceTexture, vec2(x.y, y)).rgb + texture(SourceTexture, vec2(x.z, y)).rgb) * nearWeight +
		(texture(SourceTexture, vec2(x.x, y)).rgb + texture(SourceTexture, vec2(x.w, y)).rgb) * farWeight;
}

void main()
{
	vec2 texel = vec2(TexelScale) / vec2(textureSize(SourceTexture, 0));
	vec4 taps = vec4(-FarOffset, -NearOffset, NearOffset, FarOffset);
	vec4 x = TexCoord.x + taps * texel.x;
	vec4 y = TexCoord.y + taps * texel.y;
	mediump float nearWeight = NearWeight;
	mediump float farWeight = FarWeight;
	FragColor = vec4(
		(BlurRow(x, y.y, nearWeight, farWeight) + BlurRow(x, y.z, nearWeight, farWeight)) * nearWeight +
		(BlurRow(x, y.x, nearWeight, farWeight) + BlurRow(x, y.w, nearWeight, farWeight)) * farWeight, 1.0);
}
