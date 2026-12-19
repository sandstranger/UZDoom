/*
** ssaocombine.fp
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

layout(binding=0) uniform sampler2D AODepthTexture;

#if defined(MULTISAMPLE)
layout(binding=1) uniform sampler2DMS SceneFogTexture;
#else
layout(binding=1) uniform sampler2D SceneFogTexture;
#endif

#ifdef COMPOSE
layout(binding=2) uniform sampler2D SceneColorTexture;
layout(binding=3) uniform sampler2D SceneDepthTexture;
#else
layout(binding=2) uniform sampler2D LinearDepthTexture;	// for the depth debug view (the occlusion is R8 alone)
#endif

void main()
{
	vec2 uv = Offset + TexCoord * Scale;

#if defined(MULTISAMPLE)
	ivec2 texSize = textureSize(SceneFogTexture);
#else
	ivec2 texSize = textureSize(SceneFogTexture, 0);
#endif
	ivec2 ipos = ivec2(uv * vec2(texSize));

#if defined(MULTISAMPLE)
	vec3 fogColor = texelFetch(SceneFogTexture, ipos, 0).rgb;
#else
	vec3 fogColor = texelFetch(SceneFogTexture, ipos, 0).rgb;
#endif

	vec4 ssao = texture(AODepthTexture, TexCoord);
	float attenutation = ssao.x;

#ifdef COMPOSE
	// The scene with its ambient occlusion and its depth into the window, where the rest of the frame follows: neither
	// the scene's colors nor its depth have to be loaded into the tiles of their own frame buffer again for that.
	FragColor = vec4(mix(texelFetch(SceneColorTexture, ipos, 0).rgb, fogColor, 1.0 - attenutation), 1.0);
	gl_FragDepth = texelFetch(SceneDepthTexture, ipos, 0).x;
#else
	if (DebugMode == 0)
		FragColor = vec4(fogColor, 1.0 - attenutation);
	else if (DebugMode < 3)
		FragColor = vec4(attenutation, attenutation, attenutation, 1.0);
	else if (DebugMode == 3)
		FragColor = vec4(vec3(texture(LinearDepthTexture, TexCoord).x / 1000.0), 1.0);
	else
		FragColor = vec4(ssao.xyz, 1.0);
#endif
}
