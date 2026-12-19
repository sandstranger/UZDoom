/*
** bloomcombine.fp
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

precision mediump sampler2D;	// colors: half floats hold them exactly
layout(binding=0) uniform sampler2D Bloom;
#ifdef COMPOSE
layout(binding=1) uniform sampler2D SceneTexture;
#endif

void main()
{
#if defined(COMPOSE)
	// the scene and its bloom into another target at once (the window), instead of the bloom blended over the scene
	FragColor = vec4(texture(SceneTexture, TexCoord).rgb + texture(Bloom, TexCoord).rgb, 1.0);
#elif defined(COPY)
	FragColor = vec4(texture(Bloom, TexCoord).rgb, 1.0);
#else
	FragColor = vec4(texture(Bloom, TexCoord).rgb, 0.0);
#endif
}
