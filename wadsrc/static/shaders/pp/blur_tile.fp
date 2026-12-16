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

layout(binding=0) uniform sampler2D SourceTexture;

vec3 BlurRow(vec4 x, float y)
{
	return
		(texture(SourceTexture, vec2(x.y, y)).rgb + texture(SourceTexture, vec2(x.z, y)).rgb) * NearWeight +
		(texture(SourceTexture, vec2(x.x, y)).rgb + texture(SourceTexture, vec2(x.w, y)).rgb) * FarWeight;
}

void main()
{
	vec2 texel = vec2(TexelScale) / vec2(textureSize(SourceTexture, 0));
	vec4 taps = vec4(-FarOffset, -NearOffset, NearOffset, FarOffset);
	vec4 x = TexCoord.x + taps * texel.x;
	vec4 y = TexCoord.y + taps * texel.y;
	FragColor = vec4(
		(BlurRow(x, y.y) + BlurRow(x, y.z)) * NearWeight +
		(BlurRow(x, y.x) + BlurRow(x, y.w)) * FarWeight, 1.0);
}
