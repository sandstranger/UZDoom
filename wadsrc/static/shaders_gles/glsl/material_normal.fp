/*
** material_normal.fp
**
**
**
**---------------------------------------------------------------------------
**
** Copyright 2013-2016 Christoph Oelckers
** Copyright 2017-2025 GZDoom Maintainers and Contributors
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
*/

// The color math in mediump (half floats): the light's position and reach (lightReach) stay highp
mediump vec3 lightContribution(int i, mediump vec3 normal)
{
	mediump vec3 lightdir;
	mediump float attenuation = lightReach(i, lightdir);
	if (attenuation <= 0.0)
		return vec3(0.0); // Early out lights touching surface but not this fragment

	mediump float dotprod = dot(normal, lightdir);
	if (dotprod < -0.0001) return vec3(0.0);	// light hits from the backside. This can happen with full sector light lists and must be rejected for all cases. Note that this can cause precision issues.

	vec4 lightcolor = lights[i+1];	// .a: the shadow map row and the attenuation flag, highp
	if (lightcolor.a < 0.0) // Sign bit is the attenuated light flag
		attenuation *= clamp(dotprod, 0.0, 1.0);

	if (attenuation <= 0.0)
		return vec3(0.0);	// no shadow map lookups where the light does not reach

	mediump vec3 color = lightcolor.rgb;
	mediump float shadow = shadowAttenuation(lights[i], lightcolor.a);
	return color * (attenuation * shadow);
}


vec3 ProcessMaterialLight(Material material, vec3 color)
{
	mediump vec4 dynlight = uDynLightColor + uLightProbeColor;
	mediump vec3 normal = material.Normal;
	mediump vec3 ambient = color;

#if (DEF_LIGHT_GRID == 1)
	// many lights: those of this part of the surface
	mediump vec4 addlight = vec4(0.0);
	FOR_LIGHTS_OF_CELL(uLightRange.x, uLightRange.w)
	{
		int i = LIGHT_OF_CELL(uLightRange.x);
		mediump vec3 light = lightContribution(i, normal);
		if (i < uLightRange.y) dynlight.rgb += light;
		else if (i < uLightRange.z) dynlight.rgb -= light;
		else addlight.rgb += light;
	}
#else
#if (DEF_DYNAMIC_LIGHTS_MOD == 1)
	// modulated lights

	// Some very old GLES2 hardware does not allow non-constants in a for-loop expression because it can not unroll it.
	// However they do allow 'break', so use stupid hack
	#if (USE_GLSL_V100 == 1)

		for(int i = 0; i < 8; i++) // Max 8 lights
		{
			if(i == ((uLightRange.y - uLightRange.x) / 4))
				break;

			dynlight.rgb += lightContribution(i * 4, normal);
		}

	#else

		for(int i=uLightRange.x; i<uLightRange.y; i+=4)
		{
			dynlight.rgb += lightContribution(i, normal);
		}

	#endif
#endif

#if (DEF_DYNAMIC_LIGHTS_SUB == 1)
	// subtractive lights
	#if (USE_GLSL_V100 == 1)

		for(int i = 0; i < 4; i++) // Max 4 lights
		{
			if(i == ((uLightRange.z - uLightRange.y) / 4))
				break;

			dynlight.rgb -= lightContribution(uLightRange.y + (i * 4), normal);
		}

	#else

		for(int i=uLightRange.y; i<uLightRange.z; i+=4)
		{
			dynlight.rgb -= lightContribution(i, normal);
		}

	#endif
#endif
#endif

#if (DEF_LIGHT_BLEND_MODE == 1)
	// COLOR_CORRECT_CLAMPING
	mediump vec3 lightcolor = ambient + desaturate(dynlight).rgb;
	mediump vec3 frag = material.Base.rgb * ((lightcolor / max(max(max(lightcolor.r, lightcolor.g), lightcolor.b), 1.4) * 1.4));
#elif (DEF_LIGHT_BLEND_MODE == 2)
	// UNCLAMPED
	mediump vec3 frag = material.Base.rgb * (ambient + desaturate(dynlight).rgb);
#else
	mediump vec3 frag = material.Base.rgb * clamp(ambient + desaturate(dynlight).rgb, 0.0, 1.4);
#endif

#if (DEF_DYNAMIC_LIGHTS_ADD == 1)
#if (DEF_LIGHT_GRID != 1)
	mediump vec4 addlight = vec4(0.0,0.0,0.0,0.0);

	// additive lights
	#if (USE_GLSL_V100 == 1)

		for(int i = 0; i < 4; i++) // Max 4 lights
		{
			if(i == ((uLightRange.w - uLightRange.z) / 4))
				break;

			addlight.rgb += lightContribution(uLightRange.z + (i * 4), normal);
		}

	#else

		for(int i=uLightRange.z; i<uLightRange.w; i+=4)
		{
			addlight.rgb += lightContribution(i, normal);
		}

	#endif
#endif

	frag = clamp(frag + desaturate(addlight).rgb, 0.0, 1.0);
#endif

	return frag;
}
