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

vec3 lightContribution(int i, vec3 normal)
{
#ifdef SHADER_LITE
	vec4 lightpos = lights[i];
	vec4 lightcolor = lights[i+1];

	float lightdistance = distance(lightpos.xyz, pixelpos.xyz);

	vec3 lightdir = normalize(lightpos.xyz - pixelpos.xyz);
	float dotprod = dot(normal, lightdir);

    float frontside = 1.0;

    frontside = step(-0.0001, dotprod); // frontside = 1 when lit from the front, otherwise its 0

    float attenuation = clamp((lightpos.w - lightdistance) / lightpos.w, 0.0, 1.0);
    
	//if (lightspot1.w == 1.0)
	//	attenuation *= spotLightAttenuation(lightpos, lightspot1.xyz, lightspot2.x, lightspot2.y);


	// lightcolor.a = -1025 when attenuation is enabled, otherwise its 1025
	// -1 <= dotprod <= 1
	// Therefore when attenuation enabled: dotprod = dotprod, when disabled dotprod = 1025, which gets clamped to 1 below to make effective nop
	dotprod = max(dotprod, lightcolor.a);
	attenuation *= clamp(dotprod, 0.0, 1.0);

	attenuation *= frontside;

    return lightcolor.rgb * attenuation;

#else

	vec3 lightdir;
	float attenuation = lightReach(i, lightdir);
	if (attenuation <= 0.0)
		return vec3(0.0); // Early out lights touching surface but not this fragment

	float dotprod = dot(normal, lightdir);
	if (dotprod < -0.0001) return vec3(0.0);	// light hits from the backside. This can happen with full sector light lists and must be rejected for all cases. Note that this can cause precision issues.

	vec4 lightcolor = lights[i+1];
	if (lightcolor.a < 0.0) // Sign bit is the attenuated light flag
		attenuation *= clamp(dotprod, 0.0, 1.0);

	if (attenuation <= 0.0) // Skip shadow map test if possible
		return vec3(0.0);

	return lightcolor.rgb * (attenuation * shadowAttenuation(lights[i], lightcolor.a));

#endif
}

vec3 ProcessMaterialLight(Material material, vec3 color)
{
	vec4 lightProbeColor = uLightProbeColor;

	vec4 dynlight = uDynLightColor + lightProbeColor;
	vec3 normal = material.Normal;

	//
	// apply heavy probes
	//
	if (uHeavyProbeSampleCount > 0)
	{
		for (int i = 0; i < uHeavyProbeSampleCount; i++)
		{
			float dotProd = max(dot(normal, -uHeavyProbeSampleDirs[i].xyz), 0.0);
			dynlight.rgb += dotProd * uHeavyProbeSampleColors[i].rgb;
		}
	}

	vec4 addlight = vec4(0.0);
	bool additive = false;
	if (uLightIndex >= 0)
	{
		vec4 header = lights[uLightIndex];
		ivec4 lightRange = CLAMP_LIGHT_RANGE(ivec4(header) + ivec4(uLightIndex + 1));
		additive = lightRange.w > lightRange.z;
		if (header.x > 0.0)
		{
			// many lights: those of this part of the surface
			FOR_LIGHTS_OF_CELL(lightRange.x, lightRange.w)
			{
				int i = LIGHT_OF_CELL(lightRange.x);
				vec3 light = lightContribution(i, normal);
				if (i < lightRange.y) dynlight.rgb += light;
				else if (i < lightRange.z) dynlight.rgb -= light;
				else addlight.rgb += light;
			}
		}
		else
		{
			// modulated lights
			for(int i=lightRange.x; i<lightRange.y; i+=4)
			{
				dynlight.rgb += lightContribution(i, normal);
			}

			// subtractive lights
			for(int i=lightRange.y; i<lightRange.z; i+=4)
			{
				dynlight.rgb -= lightContribution(i, normal);
			}

			// additive lights
			for(int i=lightRange.z; i<lightRange.w; i+=4)
			{
				addlight.rgb += lightContribution(i, normal);
			}
		}
	}

	vec3 frag;

	// The level's light blend mode (MAPINFO lightblendmode) is compiled in (a shader variant, see
	// FShader::GetLightBlendVariant) instead of a branch on uLightBlendMode: the default costs nothing.
#ifdef LIGHT_BLEND_MODE
#if LIGHT_BLEND_MODE == 1
	{	// COLOR_CORRECT_CLAMPING
		vec3 lightcolor = color + desaturate(dynlight).rgb;
		frag = material.Base.rgb * ((lightcolor / max(max(max(lightcolor.r, lightcolor.g), lightcolor.b), 1.4) * 1.4));
	}
#else
	{	// UNCLAMPED
		frag = material.Base.rgb * (color + desaturate(dynlight).rgb);
	}
#endif
#else
	{
		frag = material.Base.rgb * clamp(color + desaturate(dynlight).rgb, 0.0, 1.4);
	}
#endif

	if (additive)
		frag = clamp(frag + desaturate(addlight).rgb, 0.0, 1.0);

	return frag;
}
