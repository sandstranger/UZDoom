/*
** material_specular.fp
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

// x: how much of the light at lights[i] this pixel gets, y: of its highlight; lightcolor: its color (read for the lights
// that reach the pixel only)
vec2 lightAttenuation(int i, vec3 normal, vec3 viewdir, float glossiness, float specularLevel, out vec3 lightcolor)
{
	vec3 lightdir;
	float attenuation = lightReach(i, lightdir);
	lightcolor = vec3(0.0);
	if (attenuation <= 0.0)
		return vec2(0.0); // Early out lights touching surface but not this fragment

	vec4 color = lights[i+1];
	if (color.a < 0.0) // Sign bit is the attenuated light flag
		attenuation *= clamp(dot(normal, lightdir), 0.0, 1.0);

	if (attenuation > 0.0) // Skip shadow map test if possible
		attenuation *= shadowAttenuation(lights[i], color.a);

	if (attenuation <= 0.0)
		return vec2(0.0);

	lightcolor = color.rgb;
	vec3 halfdir = normalize(viewdir + lightdir);
	float specAngle = clamp(dot(halfdir, normal), 0.0, 1.0);
	float phExp = glossiness * 4.0;
	return vec2(attenuation, attenuation * specularLevel * pow(specAngle, phExp));
}

vec3 ProcessMaterialLight(Material material, vec3 color)
{
	vec4 dynlight = uDynLightColor + uLightProbeColor;
	vec4 specular = vec4(0.0, 0.0, 0.0, 1.0);

	vec3 normal = material.Normal;
	vec3 viewdir = normalize(uCameraPos.xyz - pixelpos.xyz);

	vec4 addlight = vec4(0.0);
	bool additive = false;
	if (uLightIndex >= 0)
	{
		vec4 header = lights[uLightIndex];
		ivec4 lightRange = CLAMP_LIGHT_RANGE(ivec4(header) + ivec4(uLightIndex + 1));
		additive = lightRange.w > lightRange.z;
		vec3 lightcolor;
		if (header.x > 0.0)
		{
			// many lights: those of this part of the surface
			FOR_LIGHTS_OF_CELL(lightRange.x, lightRange.w)
			{
				int i = LIGHT_OF_CELL(lightRange.x);
				vec2 attenuation = lightAttenuation(i, normal, viewdir, material.Glossiness, material.SpecularLevel, lightcolor);
				if (i >= lightRange.z)
				{
					addlight.rgb += lightcolor * attenuation.x;
				}
				else
				{
					if (i >= lightRange.y) attenuation = -attenuation;	// subtractive
					dynlight.rgb += lightcolor * attenuation.x;
					specular.rgb += lightcolor * attenuation.y;
				}
			}
		}
		else
		{
			// modulated lights
			for(int i=lightRange.x; i<lightRange.y; i+=4)
			{
				vec2 attenuation = lightAttenuation(i, normal, viewdir, material.Glossiness, material.SpecularLevel, lightcolor);
				dynlight.rgb += lightcolor * attenuation.x;
				specular.rgb += lightcolor * attenuation.y;
			}

			// subtractive lights
			for(int i=lightRange.y; i<lightRange.z; i+=4)
			{
				vec2 attenuation = lightAttenuation(i, normal, viewdir, material.Glossiness, material.SpecularLevel, lightcolor);
				dynlight.rgb -= lightcolor * attenuation.x;
				specular.rgb -= lightcolor * attenuation.y;
			}

			// additive lights
			for(int i=lightRange.z; i<lightRange.w; i+=4)
			{
				vec2 attenuation = lightAttenuation(i, normal, viewdir, material.Glossiness, material.SpecularLevel, lightcolor);
				addlight.rgb += lightcolor * attenuation.x;
			}
		}
	}

	// The level's light blend mode (MAPINFO lightblendmode) is compiled in (a shader variant, see
	// FShader::GetLightBlendVariant) instead of a branch on uLightBlendMode: the default costs nothing.
#ifdef LIGHT_BLEND_MODE
#if LIGHT_BLEND_MODE == 1
	{	// COLOR_CORRECT_CLAMPING
		dynlight.rgb = color + desaturate(dynlight).rgb;
		specular.rgb = desaturate(specular).rgb;

		dynlight.rgb = ((dynlight.rgb / max(max(max(dynlight.r, dynlight.g), dynlight.b), 1.4) * 1.4));
		specular.rgb = ((specular.rgb / max(max(max(specular.r, specular.g), specular.b), 1.4) * 1.4));
	}
#else
	{	// UNCLAMPED
		dynlight.rgb = color + desaturate(dynlight).rgb;
		specular.rgb = desaturate(specular).rgb;
	}
#endif
#else
	{
		dynlight.rgb = clamp(color + desaturate(dynlight).rgb, 0.0, 1.4);
		specular.rgb = clamp(desaturate(specular).rgb, 0.0, 1.4);
	}
#endif

	vec3 frag = material.Base.rgb * dynlight.rgb + material.Specular * specular.rgb;

	if (additive)
		frag = clamp(frag + desaturate(addlight).rgb, 0.0, 1.0);

	return frag;
}
