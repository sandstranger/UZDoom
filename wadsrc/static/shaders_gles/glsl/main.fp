/*
** main.fp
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

// Vertex outputs a variant actually reads. A tile-based GPU stores every vertex output in memory
// between the vertex and the fragment phase, used or not, so the ones a variant does not need are
// not declared (and not computed). Colors and normals are mediump: half the storage, and enough
// for values in [0, 1] / unit vectors. Texture coordinates, positions and distances keep the
// default (highp where the stage has it). User shaders get all of them.
#if defined(USER_SHADER) || (DEF_USE_GLOW_TOP_COLOR == 1) || (DEF_USE_GLOW_BOTTOM_COLOR == 1)
#define VARYING_GLOW 1
#else
#define VARYING_GLOW 0
#endif
#if defined(USER_SHADER) || (DEF_USE_OBJECT_COLOR_2 == 1)
#define VARYING_GRADIENT 1
#else
#define VARYING_GRADIENT 0
#endif
// PBR (GLSL ES 3.00): material_pbr.fp's ambient term reads the normal too, dynamic lights or not.
// Vanilla lighting: walls and planes have different colormap equations.
#if defined(USER_SHADER) || (defined(PBR) && __VERSION__ >= 300) || (DEF_VANILLA_LIGHTING == 1) || (DEF_DYNAMIC_LIGHTS_MOD == 1) || (DEF_DYNAMIC_LIGHTS_SUB == 1) || (DEF_DYNAMIC_LIGHTS_ADD == 1)
#define VARYING_NORMAL 1
#else
#define VARYING_NORMAL 0
#endif

varying vec4 vTexCoord;
varying mediump vec4 vColor;
varying vec4 pixelpos;
#if VARYING_GLOW
varying vec3 glowdist;
#endif
#if VARYING_GRADIENT
varying mediump vec3 gradientdist;
#endif
#if VARYING_NORMAL
#ifdef SUPPORTS_SHADOWMAPS
varying highp vec4 vWorldNormal;	// the shadow map's plane projections need it exact
#else
varying mediump vec4 vWorldNormal;
#endif
#endif
#ifdef USER_SHADER
varying mediump vec4 vEyeNormal;
#endif

#ifdef LIGHTMAPS
// Selaco's lightmaps: texture coordinates and the master lightmap (-1: none), the light the lightmap
// bakes in for this point. The masters are a 2D array texture (GLES 3.0 / desktop GL 3.3) or 2D
// textures of their own (the GLES 2.0 path, up to 4).
varying vec3 vLightmap;

mediump vec3 LightmapColor(vec3 lm)
{
#ifdef LIGHTMAP_ARRAY
	return texture(LightMap, lm).rgb;
#else
	if (lm.z < 0.5) return texture2D(LightMap0, lm.xy).rgb;
	if (lm.z < 1.5) return texture2D(LightMap1, lm.xy).rgb;
	if (lm.z < 2.5) return texture2D(LightMap2, lm.xy).rgb;
	if (lm.z < 3.5) return texture2D(LightMap3, lm.xy).rgb;
	return vec3(0.0);
#endif
}
#endif

// Colors, unit vectors and material factors: mediump (half floats where the GPU has them: half the registers and twice
// the arithmetic a cycle on tile-based GPUs), finer than the 8 bits a channel they come from and go to. Positions,
// distances, texture coordinates and the light and fog equations keep the default (highp where the stage has it).
struct Material
{
	mediump vec4 Base;
	mediump vec4 Bright;
	mediump vec4 Glow;
	mediump vec3 Normal;
	mediump vec3 Specular;
	mediump float Glossiness;
	mediump float SpecularLevel;
	// PBR materials (material_pbr.fp, GLSL ES 3.00 only)
	mediump float Metallic;
	mediump float Roughness;
	mediump float AO;
};

vec4 Process(vec4 color);
vec4 ProcessTexel();
Material ProcessMaterial(); // note that this is deprecated. Use SetupMaterial!
void SetupMaterial(inout Material mat);
vec4 ProcessLight(Material mat, vec4 color);
vec3 ProcessMaterialLight(Material material, vec3 color);
vec2 GetTexCoord();

#ifdef USER_SHADER
// Mods' material shaders (GLSL ES 3.00 only) are written for the GL renderer's main.fp: what they use of
// it that the built-in shaders here have as compile-time flavour flags, with the same values as there.
uniform int uFogEnabled;	// 0 no fog, 1/2 black fog (gl_fogmode), -1/-2 colored fog, -3 2D 'fog' overlay

// These get Or'ed into uTextureMode because it only uses its 3 lowermost bits.
const int TEXF_Brightmap = 0x10000;
const int TEXF_Detailmap = 0x20000;
const int TEXF_Glowmap = 0x40000;
const int TEXF_ClampY = 0x80000;
#endif


//===========================================================================
//
// Color to grayscale
//
//===========================================================================

mediump float grayscale(mediump vec4 color)
{
	return dot(color.rgb, vec3(0.3, 0.56, 0.14));
}

//===========================================================================
//
// Desaturate a color
//
//===========================================================================

mediump vec4 dodesaturate(mediump vec4 texel, mediump float factor)
{
	if (factor != 0.0)
	{
		mediump float gray = grayscale(texel);
		return mix (texel, vec4(gray,gray,gray,texel.a), factor);
	}
	else
	{
		return texel;
	}
}

//===========================================================================
//
// Desaturate a color
//
//===========================================================================

mediump vec4 desaturate(mediump vec4 texel)
{
#if (DEF_DO_DESATURATE == 1)
	return dodesaturate(texel, uDesaturationFactor);
#else
	return texel;
#endif
}

//===========================================================================
//
// Texture tinting code originally from JFDuke but with a few more options
//
//===========================================================================

const int Tex_Blend_Alpha = 1;
const int Tex_Blend_Screen = 2;
const int Tex_Blend_Overlay = 3;
const int Tex_Blend_Hardlight = 4;

 vec4 ApplyTextureManipulation(vec4 texel)
 {
	// Step 1: desaturate according to the material's desaturation factor.
	texel = dodesaturate(texel, uTextureModulateColor.a);

	// Step 2: Invert if requested // TODO FIX
	//if ((blendflags & 8) != 0)
	//{
	//	texel.rgb = vec3(1.0 - texel.r, 1.0 - texel.g, 1.0 - texel.b);
	//}

	// Step 3: Apply additive color
	texel.rgb += uTextureAddColor.rgb;

	// Step 4: Colorization, including gradient if set.
	texel.rgb *= uTextureModulateColor.rgb;

	// Before applying the blend the value needs to be clamped to [0..1] range.
	texel.rgb = clamp(texel.rgb, 0.0, 1.0);

	// Step 5: Apply a blend. This may just be a translucent overlay or one of the blend modes present in current Build engines.
#if (DEF_BLEND_FLAGS != 0)

	vec3 tcol = texel.rgb * 255.0;	// * 255.0 to make it easier to reuse the integer math.
	vec4 tint = uTextureBlendColor * 255.0;

#if (DEF_BLEND_FLAGS == 1)

	tcol.b = tcol.b * (1.0 - uTextureBlendColor.a) + tint.b * uTextureBlendColor.a;
	tcol.g = tcol.g * (1.0 - uTextureBlendColor.a) + tint.g * uTextureBlendColor.a;
	tcol.r = tcol.r * (1.0 - uTextureBlendColor.a) + tint.r * uTextureBlendColor.a;

#elif (DEF_BLEND_FLAGS == 2) // Tex_Blend_Screen:
	tcol.b = 255.0 - (((255.0 - tcol.b) * (255.0 - tint.r)) / 256.0);
	tcol.g = 255.0 - (((255.0 - tcol.g) * (255.0 - tint.g)) / 256.0);
	tcol.r = 255.0 - (((255.0 - tcol.r) * (255.0 - tint.b)) / 256.0);

#elif (DEF_BLEND_FLAGS == 3) // Tex_Blend_Overlay:

	tcol.b = tcol.b < 128.0? (tcol.b * tint.b) / 128.0 : 255.0 - (((255.0 - tcol.b) * (255.0 - tint.b)) / 128.0);
	tcol.g = tcol.g < 128.0? (tcol.g * tint.g) / 128.0 : 255.0 - (((255.0 - tcol.g) * (255.0 - tint.g)) / 128.0);
	tcol.r = tcol.r < 128.0? (tcol.r * tint.r) / 128.0 : 255.0 - (((255.0 - tcol.r) * (255.0 - tint.r)) / 128.0);

#elif (DEF_BLEND_FLAGS == 4) // Tex_Blend_Hardlight:

	tcol.b = tint.b < 128.0 ? (tcol.b * tint.b) / 128.0 : 255.0 - (((255.0 - tcol.b) * (255.0 - tint.b)) / 128.0);
	tcol.g = tint.g < 128.0 ? (tcol.g * tint.g) / 128.0 : 255.0 - (((255.0 - tcol.g) * (255.0 - tint.g)) / 128.0);
	tcol.r = tint.r < 128.0 ? (tcol.r * tint.r) / 128.0 : 255.0 - (((255.0 - tcol.r) * (255.0 - tint.r)) / 128.0);

#endif

	texel.rgb = tcol / 255.0;

#endif

	return texel;
}

#ifdef USER_SHADER
//===========================================================================
//
// The GL renderer's forms for mods' material shaders: the blend flags
// passed in rather than chosen at compile time, and RGB to HSV
//
//===========================================================================

vec4 ApplyTextureManipulation(vec4 texel, int blendflags)
{
	// Step 1: desaturate according to the material's desaturation factor.
	texel = dodesaturate(texel, uTextureModulateColor.a);

	// Step 2: Invert if requested
	if ((blendflags & 8) != 0)
	{
		texel.rgb = vec3(1.0 - texel.r, 1.0 - texel.g, 1.0 - texel.b);
	}

	// Step 3: Apply additive color
	texel.rgb += uTextureAddColor.rgb;

	// Step 4: Colorization, including gradient if set.
	texel.rgb *= uTextureModulateColor.rgb;

	// Before applying the blend the value needs to be clamped to [0..1] range.
	texel.rgb = clamp(texel.rgb, 0.0, 1.0);

	// Step 5: Apply a blend. This may just be a translucent overlay or one of the blend modes present in current Build engines.
	if ((blendflags & 7) != 0)
	{
		vec3 tcol = texel.rgb * 255.0;	// * 255.0 to make it easier to reuse the integer math.
		vec4 tint = uTextureBlendColor * 255.0;

		switch (blendflags & 7)
		{
			default:
				tcol.b = tcol.b * (1.0 - uTextureBlendColor.a) + tint.b * uTextureBlendColor.a;
				tcol.g = tcol.g * (1.0 - uTextureBlendColor.a) + tint.g * uTextureBlendColor.a;
				tcol.r = tcol.r * (1.0 - uTextureBlendColor.a) + tint.r * uTextureBlendColor.a;
				break;

			// The following 3 are taken 1:1 from the Build engine
			case Tex_Blend_Screen:
				tcol.b = 255.0 - (((255.0 - tcol.b) * (255.0 - tint.r)) / 256.0);
				tcol.g = 255.0 - (((255.0 - tcol.g) * (255.0 - tint.g)) / 256.0);
				tcol.r = 255.0 - (((255.0 - tcol.r) * (255.0 - tint.b)) / 256.0);
				break;

			case Tex_Blend_Overlay:
				tcol.b = tcol.b < 128.0? (tcol.b * tint.b) / 128.0 : 255.0 - (((255.0 - tcol.b) * (255.0 - tint.b)) / 128.0);
				tcol.g = tcol.g < 128.0? (tcol.g * tint.g) / 128.0 : 255.0 - (((255.0 - tcol.g) * (255.0 - tint.g)) / 128.0);
				tcol.r = tcol.r < 128.0? (tcol.r * tint.r) / 128.0 : 255.0 - (((255.0 - tcol.r) * (255.0 - tint.r)) / 128.0);
				break;

			case Tex_Blend_Hardlight:
				tcol.b = tint.b < 128.0 ? (tcol.b * tint.b) / 128.0 : 255.0 - (((255.0 - tcol.b) * (255.0 - tint.b)) / 128.0);
				tcol.g = tint.g < 128.0 ? (tcol.g * tint.g) / 128.0 : 255.0 - (((255.0 - tcol.g) * (255.0 - tint.g)) / 128.0);
				tcol.r = tint.r < 128.0 ? (tcol.r * tint.r) / 128.0 : 255.0 - (((255.0 - tcol.r) * (255.0 - tint.r)) / 128.0);
				break;
		}
		texel.rgb = tcol / 255.0;
	}
	return texel;
}

vec3 rgb2hsv(vec3 c)
{
	vec4 K = vec4(0.0, -1.0 / 3.0, 2.0 / 3.0, -1.0);
	vec4 p = mix(vec4(c.bg, K.wz), vec4(c.gb, K.xy), step(c.b, c.g));
	vec4 q = mix(vec4(p.xyw, c.r), vec4(c.r, p.yzx), step(p.x, c.r));

	float d = q.x - min(q.w, q.y);
	float e = 1.0e-10;
	return vec3(abs(q.z + (q.w - q.y) / (6.0 * d + e)), d / (q.x + e), q.x);
}
#endif

//===========================================================================
//
// This function is common for all (non-special-effect) fragment shaders
//
//===========================================================================

mediump vec4 getTexel(vec2 st)
{
	mediump vec4 texel = texture2D(tex, st);

#if (DEF_TEXTURE_MODE == 1)

	texel.rgb = vec3(1.0,1.0,1.0);

#elif (DEF_TEXTURE_MODE == 2)// TM_OPAQUE

	texel.a = 1.0;

#elif (DEF_TEXTURE_MODE == 3)// TM_INVERSE

	texel = vec4(1.0-texel.r, 1.0-texel.b, 1.0-texel.g, texel.a);

#elif (DEF_TEXTURE_MODE == 4)// TM_ALPHATEXTURE

	mediump float gray = grayscale(texel);
	texel = vec4(1.0, 1.0, 1.0, gray*texel.a);

#elif (DEF_TEXTURE_MODE == 5)// TM_CLAMPY

	if (st.t < 0.0 || st.t > 1.0)
	{
		texel.a = 0.0;
	}

#elif (DEF_TEXTURE_MODE == 6)// TM_OPAQUEINVERSE

	texel = vec4(1.0-texel.r, 1.0-texel.b, 1.0-texel.g, 1.0);


#elif (DEF_TEXTURE_MODE == 7)//TM_FOGLAYER

	return texel;

#endif

	// Apply the texture modification colors.
#if (DEF_BLEND_FLAGS != 0)

	// only apply the texture manipulation if it contains something.
	texel = ApplyTextureManipulation(texel);

#endif

	// Apply the Doom64 style material colors on top of everything from the texture modification settings.
	// This may be a bit redundant in terms of features but the data comes from different sources so this is unavoidable.

	texel.rgb += uAddColor.rgb;

#if (DEF_USE_OBJECT_COLOR_2 == 1)
	texel *= mix(uObjectColor, uObjectColor2, gradientdist.z);
#else
	texel *= uObjectColor;
#endif

	// Last but not least apply the desaturation from the sector's light.
	return desaturate(texel);
}




//===========================================================================
//
// Doom software lighting equation
//
//===========================================================================

#define DOOMLIGHTFACTOR 232.0

float R_DoomLightingEquation_OLD(float light)
{
	// z is the depth in view space, positive going into the screen
	float z = pixelpos.w;


		/* L in the range 0 to 63 */
	float L = light * 63.0/31.0;

	float min_L = clamp(36.0/31.0 - L, 0.0, 1.0);

	// Fix objects getting totally black when close.
	if (z < 0.0001)
		z = 0.0001;

	float scale = 1.0 / z;
	float index = (59.0/31.0 - L) - (scale * DOOMLIGHTFACTOR/31.0 - DOOMLIGHTFACTOR/31.0);

	// Result is the normalized colormap index (0 bright .. 1 dark)
	return clamp(index, min_L, 1.0) / 32.0;
}


//===========================================================================
//
// zdoom colormap equation
//
//===========================================================================
float R_ZDoomColormap(float light, float z)
{
	float L = light * 255.0;
	float vis = min(uGlobVis / z, 24.0 / 32.0);
	float shade = 2.0 - (L + 12.0) / 128.0;
	float lightscale = shade - vis;
	return lightscale * 31.0;
}

#if (DEF_VANILLA_LIGHTING == 1)
//===========================================================================
//
// Vanilla Doom wall colormap equation
//
//===========================================================================
float R_WallColormap(float lightnum, float z, vec3 normal)
{
	// R_ScaleFromGlobalAngle calculation
	float projection = 160.0; // projection depends on SCREENBLOCKS!! 160 is the fullscreen value
	vec2 line_v1 = pixelpos.xz; // in vanilla this is the first curline vertex
	vec2 line_normal = normal.xz;
	float texscale = projection * clamp(dot(normalize(uCameraPos.xz - line_v1), line_normal), 0.0, 1.0) / z;

	float lightz = clamp(16.0 * texscale, 0.0, 47.0);

	// scalelight[lightnum][lightz] lookup
	float startmap = (15.0 - lightnum) * 4.0;
	return startmap - lightz * 0.5;
}

//===========================================================================
//
// Vanilla Doom plane colormap equation
//
//===========================================================================
float R_PlaneColormap(float lightnum, float z)
{
	float lightz = clamp(z / 16.0, 0.0, 127.0);

	// zlight[lightnum][lightz] lookup
	float startmap = (15.0 - lightnum) * 4.0;
	float scale = 160.0 / (lightz + 1.0);
	return startmap - scale * 0.5;
}
#endif

//===========================================================================
//
// Colormap of the software light modes: vanilla Doom's equations with light
// mode 16, ZDoom's otherwise
//
//===========================================================================
float R_DoomColormap(float light, float z)
{
#if (DEF_VANILLA_LIGHTING == 1)
	float lightnum = clamp(light * 15.0, 0.0, 15.0);

	if (dot(vWorldNormal.xyz, vWorldNormal.xyz) > 0.5)
	{
		vec3 normal = normalize(vWorldNormal.xyz);
		return mix(R_WallColormap(lightnum, z, normal), R_PlaneColormap(lightnum, z), abs(normal.y));
	}
	else // vWorldNormal is not set on sprites
	{
		return R_PlaneColormap(lightnum, z);
	}
#else
	return R_ZDoomColormap(light, z);
#endif
}

//===========================================================================
//
// Doom software lighting equation
//
//===========================================================================
float R_DoomLightingEquation(float light)
{
	// z is the depth in view space, positive going into the screen
	float z;

#if (DEF_FOG_RADIAL == 1)
	z = distance(pixelpos.xyz, uCameraPos.xyz);
#else
	z = pixelpos.w;
#endif

#if (DEF_BUILD_LIGHTING == 1) // gl_lightmode 5: Build software lighting emulation.
	// This is a lot more primitive than Doom's lighting...
	float numShades = float(uPalLightLevels);
	float curshade = (1.0 - light) * (numShades - 1.0);
	float visibility = max(uGlobVis * uLightFactor * abs(z), 0.0);
	float shade = clamp((curshade + visibility), 0.0, numShades - 1.0);
	return clamp(shade * uLightDist, 0.0, 1.0);
#endif

	float colormap = R_DoomColormap(light, z);

#if (DEF_BANDED_SW_LIGHTING == 1)
	colormap = floor(colormap) + 0.5;
#endif

	// Result is the normalized colormap index (0 bright .. 1 dark)
	return clamp(colormap, 0.0, 31.0) / 32.0;
}


#if defined(SUPPORTS_SHADOWMAPS) && VARYING_NORMAL

// The dynamic lights' 1D shadow maps (OpenGLFrameBuffer::UpdateShadowMap, shadowmap_tex.fp): a row a light, the hit
// distances of rays around it in four projections; the same sampling as the GL renderer's main.fp

float shadowDirToU(vec2 dir)
{
	if (abs(dir.y) > abs(dir.x))
	{
		float x = dir.x / dir.y * 0.125;
		if (dir.y >= 0.0)
			return 0.125 + x;
		else
			return (0.50 + 0.125) + x;
	}
	else
	{
		float y = dir.y / dir.x * 0.125;
		if (dir.x >= 0.0)
			return (0.25 + 0.125) - y;
		else
			return (0.75 + 0.125) - y;
	}
}

vec2 shadowUToDir(float u)
{
	u *= 4.0;
	int side = int(u);
	if (side == 0) return vec2(u * 2.0 - 1.0, 1.0);
	if (side == 1) return vec2(1.0, 1.0 - (u - 1.0) * 2.0);
	if (side == 2) return vec2(1.0 - (u - 2.0) * 2.0, -1.0);
	return vec2(-1.0, (u - 3.0) * 2.0 - 1.0);
}

float sampleShadowmap(vec3 planePoint, float v)
{
	float bias = 1.0;
	float negD = dot(vWorldNormal.xyz, planePoint);

	vec3 ray = planePoint;

	vec2 isize = vec2(textureSize(ShadowMap, 0));
	float scale = isize.x * 0.25;

	// Snap to shadow map texel grid
	if (abs(ray.z) > abs(ray.x))
	{
		ray.y = ray.y / abs(ray.z);
		ray.x = ray.x / abs(ray.z);
		ray.x = (floor((ray.x + 1.0) * 0.5 * scale) + 0.5) / scale * 2.0 - 1.0;
		ray.z = sign(ray.z);
	}
	else
	{
		ray.y = ray.y / abs(ray.x);
		ray.z = ray.z / abs(ray.x);
		ray.z = (floor((ray.z + 1.0) * 0.5 * scale) + 0.5) / scale * 2.0 - 1.0;
		ray.x = sign(ray.x);
	}

	float t = negD / dot(vWorldNormal.xyz, ray) - bias;
	vec2 dir = ray.xz * t;

	float u = shadowDirToU(dir);
	float dist2 = dot(dir, dir);
	float hit = texture(ShadowMap, vec2(u, v)).x;
	return step(dist2, hit * hit);
}

float sampleShadowmapPCF(vec3 planePoint, float v)
{
	float bias = 1.0;
	float negD = dot(vWorldNormal.xyz, planePoint);

	vec3 ray = planePoint;

	if (abs(ray.z) > abs(ray.x))
		ray.y = ray.y / abs(ray.z);
	else
		ray.y = ray.y / abs(ray.x);

	float scale = float(textureSize(ShadowMap, 0).x);
	float texelPos = floor(shadowDirToU(ray.xz) * scale);

	float sum = 0.0;
	float step_count = float(uShadowmapFilter);

	texelPos -= step_count + 0.5;
	for (float x = -step_count; x <= step_count; x++)
	{
		float u = fract(texelPos / scale);
		vec2 dir = shadowUToDir(u);

		ray.x = dir.x;
		ray.z = dir.y;
		float t = negD / dot(vWorldNormal.xyz, ray) - bias;
		dir = ray.xz * t;

		float dist2 = dot(dir, dir);
		float hit = texture(ShadowMap, vec2(u, v)).x;
		sum += step(dist2, hit * hit);
		texelPos++;
	}
	return sum / (step_count * 2.0 + 1.0);
}

float shadowAttenuation(vec4 lightpos, float lightcolorA)
{
	float shadowIndex = abs(lightcolorA) - 1.0;
	if (shadowIndex >= 1024.0)
		return 1.0; // No shadow map row for this light

	vec3 planePoint = pixelpos.xyz - lightpos.xyz;
	planePoint += 0.01; // nudge light position slightly as Doom maps tend to have their lights perfectly aligned with planes

	if (dot(planePoint.xz, planePoint.xz) < 1.0)
		return 1.0; // Light is too close

	float v = (shadowIndex + 0.5) / float(textureSize(ShadowMap, 0).y);

	if (uShadowmapFilter <= 0)
		return sampleShadowmap(planePoint, v);
	else
		return sampleShadowmapPCF(planePoint, v);
}

#else

float shadowAttenuation(vec4 lightpos, float lightcolorA)
{
	return 1.0;
}

#endif


float spotLightAttenuation(vec4 lightpos, vec3 spotdir, float lightCosInnerAngle, float lightCosOuterAngle)
{
	vec3 lightDirection = normalize(lightpos.xyz - pixelpos.xyz);
	float cosDir = dot(lightDirection, spotdir);
	return smoothstep(lightCosOuterAngle, lightCosInnerAngle, cosDir);
}

// The light at lights[i] for this pixel: how much of it gets here before the angle to the surface and the shadow, and
// the direction to it. Most of a surface's lights do not reach most of its pixels: for those only the first of the
// light's four vectors is read, and nothing has to be normalized.
float lightReach(int i, out vec3 lightdir)
{
	vec4 lightpos = lights[i];
	vec3 tolight = (lightpos.xyz - pixelpos.xyz) / lightpos.w;	// in parts of its radius: the square fits every precision
	float distsquare = dot(tolight, tolight);
	lightdir = vec3(0.0);
	if (distsquare >= 1.0)
		return 0.0;

	float invdist = inversesqrt(max(distsquare, 1.0e-6));
	lightdir = tolight * invdist;
	float attenuation = clamp(1.0 - distsquare * invdist, 0.0, 1.0);

#if (DEF_HAS_SPOTLIGHT == 1) // Only perform test below if there are ANY spot lights on this surface.
	vec4 lightspot = lights[i+2];
	if (lightspot.w == 1.0)
	{
		vec4 angles = lights[i+3];
		attenuation *= smoothstep(angles.y, angles.x, dot(lightdir, lightspot.xyz));
	}
#endif
	return attenuation;
}

#if (DEF_LIGHT_GRID == 1)
//===========================================================================
//
// The light grid of a surface with many lights (FDynLightData::BuildGrid): after the lights, the two vectors that turn
// a position into its cell of 8 x 8, then every cell's lights, a bit a light, 16 to a number
//
//===========================================================================

#if defined(GL_ES) || __VERSION__ >= 400
#define LOWEST_BIT(v) findLSB(v)
#else
#define LOWEST_BIT(v) int(log2(float((v) & (~(v) + 1u))) + 0.5)
#endif

// where the numbers of this pixel's cell start, counted in the floats of lights[]
int lightGridCell(int grid, int lightcount)
{
	vec4 position = vec4(pixelpos.xyz, 1.0);
	int across = int(clamp(dot(lights[grid], position), 0.0, 7.0));
	int along = int(clamp(dot(lights[grid + 1], position), 0.0, 7.0));
	int words = lightcount <= 32 ? 2 : (lightcount <= 64 ? 4 : 8);
	return (grid + 2) * 4 + (along * 8 + across) * words;
}

uint lightGridBits(int number)
{
	return uint(lights[number >> 2][number & 3]);
}

// The body that follows runs for the lights of this pixel's cell in their order, LIGHT_OF_CELL(first) as the index of the
// loops over all of them. first: the first light's vector, end: the one after the last light's (the grid's first)
#define FOR_LIGHTS_OF_CELL(first, end) for (int lgword = 0, lgnumber = lightGridCell((end), ((end) - (first)) / 4); lgword * 64 < (end) - (first); lgword++, lgnumber++) for (uint lgbits = lightGridBits(lgnumber); lgbits != 0u; lgbits &= lgbits - 1u)
#define LIGHT_OF_CELL(first) ((first) + (lgword * 16 + LOWEST_BIT(lgbits)) * 4)
#endif

#if defined(NORMALMAP) && __VERSION__ >= 300 && VARYING_NORMAL
//===========================================================================
//
// Adjust normal vector according to the normal map (specular and PBR
// materials, GLSL ES 3.00), as the GL renderer does
//
//===========================================================================

mat3 cotangent_frame(vec3 n, vec3 p, vec2 uv)
{
	// get edge vectors of the pixel triangle
	vec3 dp1 = dFdx(p);
	vec3 dp2 = dFdy(p);
	vec2 duv1 = dFdx(uv);
	vec2 duv2 = dFdy(uv);

	// solve the linear system
	vec3 dp2perp = cross(n, dp2); // cross(dp2, n);
	vec3 dp1perp = cross(dp1, n); // cross(n, dp1);
	vec3 t = dp2perp * duv1.x + dp1perp * duv2.x;
	vec3 b = dp2perp * duv1.y + dp1perp * duv2.y;

	// construct a scale-invariant frame
	float invmax = inversesqrt(max(dot(t,t), dot(b,b)));
	return mat3(t * invmax, b * invmax, n);
}

mediump vec3 ApplyNormalMap(vec2 texcoord)
{
	vec3 interpolatedNormal = normalize(vWorldNormal.xyz);

	mediump vec3 map = texture2D(normaltexture, texcoord).xyz;
	map = map * 255./127. - 128./127.; // Math so "odd" because 0.5 cannot be precisely described in an unsigned format
	map.y = -map.y;	// green up

	mat3 tbn = cotangent_frame(interpolatedNormal, pixelpos.xyz, vTexCoord.st);
	return normalize(tbn * map);
}
#else
mediump vec3 ApplyNormalMap(vec2 texcoord)
{
#if VARYING_NORMAL
	return normalize(vWorldNormal.xyz);
#else
	return vec3(0.0, 0.0, 1.0);	// only read by the dynamic lights, which this variant has none of
#endif
}
#endif

//===========================================================================
//
// Sets the common material properties.
//
//===========================================================================

void SetMaterialProps(inout Material material, vec2 texCoord)
{

#ifdef NPOT_EMULATION

#if (DEF_NPOT_EMULATION == 1)
		float period = floor(texCoord.t / uNpotEmulation.y);
		texCoord.s += uNpotEmulation.x * floor(mod(texCoord.t, uNpotEmulation.y));
		texCoord.t = period + mod(texCoord.t, uNpotEmulation.y);
#endif

#endif

	material.Base = getTexel(texCoord.st);
	material.Normal = ApplyNormalMap(texCoord.st);

	#if (DEF_TEXTURE_FLAGS & 0x1)
		material.Bright = texture2D(brighttexture, texCoord.st);
	#endif

	#if (DEF_TEXTURE_FLAGS & 0x2)
	{
		mediump vec4 Detail = texture2D(detailtexture, texCoord.st * uDetailParms.xy) * uDetailParms.z;
		material.Base *= Detail;
	}
	#endif

	#if (DEF_TEXTURE_FLAGS & 0x4)
	{
		material.Glow = texture2D(glowtexture, texCoord.st);
	}
	#endif

}

//===========================================================================
//
// Calculate light
//
// It is important to note that the light color is not desaturated
// due to ZDoom's implementation weirdness. Everything that's added
// on top of it, e.g. dynamic lights and glows are, though, because
// the objects emitting these lights are also.
//
// This is making this a bit more complicated than it needs to
// because we can't just desaturate the final fragment color.
//
//===========================================================================

mediump vec4 getLightColor(Material material, float fogdist, mediump float fogfactor)
{
	mediump vec4 color = vColor;

#if (DEF_USE_U_LIGHT_LEVEL == 1)
	{
		mediump float newlightlevel = 1.0 - R_DoomLightingEquation(uLightLevel);
		color.rgb *= newlightlevel;
	}
#else
	{

		#if (DEF_FOG_ENABLED == 1) && (DEF_FOG_COLOURED == 0)
		{
			// brightening around the player for light mode 2
			if (fogdist < uLightDist)
			{
				color.rgb *= uLightFactor - (fogdist / uLightDist) * (uLightFactor - 1.0);
			}

			//
			// apply light diminishing through fog equation
			//
			color.rgb = mix(vec3(0.0, 0.0, 0.0), color.rgb, fogfactor);
		}
		#endif
	}
#endif


	//
	// handle glowing walls
	//
#if (DEF_USE_GLOW_TOP_COLOR)
	if (glowdist.x < uGlowTopColor.a)
	{
		color.rgb += desaturate(uGlowTopColor * (1.0 - glowdist.x / uGlowTopColor.a)).rgb;
	}
#endif


#if (DEF_USE_GLOW_BOTTOM_COLOR)
	if (glowdist.y < uGlowBottomColor.a)
	{
		color.rgb += desaturate(uGlowBottomColor * (1.0 - glowdist.y / uGlowBottomColor.a)).rgb;
	}
#endif

	color = min(color, 1.0);

	// these cannot be safely applied by the legacy format where the implementation cannot guarantee that the values are set.
#ifndef LEGACY_USER_SHADER
	//
	// apply glow
	//
	color.rgb = mix(color.rgb, material.Glow.rgb, material.Glow.a);

	//
	// apply brightmaps
	//
	color.rgb = min(color.rgb + material.Bright.rgb, 1.0);
#endif

	//
	// apply other light manipulation by custom shaders, default is a NOP.
	//
	color = ProcessLight(material, color);

#ifdef LIGHTMAPS
	//
	// apply lightmaps
	//
	if (vLightmap.z >= 0.0)
	{
		color.rgb += LightmapColor(vLightmap);
	}
#endif

	//
	// apply dynamic lights
	//
	return vec4(ProcessMaterialLight(material, color.rgb), material.Base.a * vColor.a);
}

//===========================================================================
//
// Applies colored fog
//
//===========================================================================

mediump vec4 applyFog(mediump vec4 frag, mediump float fogfactor)
{
	return vec4(mix(uFogColor.rgb, frag.rgb, fogfactor), frag.a);
}

//===========================================================================
//
// Main shader routine
//
//===========================================================================

void main()
{

#ifndef LEGACY_USER_SHADER
	Material material;

	material.Base = vec4(0.0);
	material.Bright = vec4(0.0);
	material.Glow = vec4(0.0);
	material.Normal = vec3(0.0);
	material.Specular = vec3(0.0);
	material.Glossiness = 0.0;
	material.SpecularLevel = 0.0;
	material.Metallic = 0.0;
	material.Roughness = 0.0;
	material.AO = 0.0;
	SetupMaterial(material);
#else
	Material material = ProcessMaterial();
#endif
	mediump vec4 frag = material.Base;

#ifndef NO_ALPHATEST
	if (frag.a <= uAlphaThreshold) discard;
#endif

#ifdef DITHERTRANS
	// one pixel of each 2 x 2 (GLSL ES 1.00 has no integer %: mod of the floored position, the same for negative ones)
	if (mod(floor(pixelpos.x), 2.0) != 1.0 || mod(floor(pixelpos.y), 2.0) != 0.0) discard;
#endif

	#if defined(DIRECT_COPY)
		// the texel as it is (Selaco's lightmap composite: the base lightmaps and the light groups drawn
		// into the master lightmaps)
	#elif (DEF_FOG_2D == 0)	// check for special 2D 'fog' mode.
	{
		float fogdist = 0.0;
		mediump float fogfactor = 0.0;	// exp2 of the (highp) distance: 0..1

		//
		// calculate fog factor
		//
		#if (DEF_FOG_ENABLED == 1)
		{
			#if (DEF_FOG_RADIAL == 0)
				fogdist = max(16.0, pixelpos.w);
			#else
				fogdist = max(16.0, distance(pixelpos.xyz, uCameraPos.xyz));
			#endif

			if (uThickFogDistance > 0.0)
			{
				if (fogdist > uThickFogDistance)
				{
					fogdist = fogdist + uThickFogMultiplier * (fogdist - uThickFogDistance);
				}
			}
			fogfactor = exp2 (uFogDensity * fogdist);
		}
		#endif

		#if (DEF_TEXTURE_MODE != 7)
		{
			frag = getLightColor(material, fogdist, fogfactor);

			//
			// colored fog
			//
			#if (DEF_FOG_ENABLED == 1) && (DEF_FOG_COLOURED == 1)
			{
				frag = applyFog(frag, fogfactor);
			}
			#endif
		}
		#else
		{
			frag = vec4(uFogColor.rgb, (1.0 - fogfactor) * frag.a * 0.75 * vColor.a);
		}
		#endif
	}
	#else
	{
		#if (DEF_TEXTURE_MODE == 7)
		{
			mediump float gray = grayscale(frag);
			mediump vec4 cm = (uObjectColor + gray * (uAddColor - uObjectColor)) * 2.0;
			frag = vec4(clamp(cm.rgb, 0.0, 1.0), frag.a);
		}
		#endif

		frag = frag * ProcessLight(material, vColor);
		frag.rgb = frag.rgb + uFogColor.rgb;
	}
	#endif  // (DEF_2D_FOG == 0)

#if (DEF_USE_COLOR_MAP == 1) && !defined(DIRECT_COPY) // This mostly works but doesn't look great because of the blending.
	{
		frag.rgb = clamp(pow(frag.rgb, vec3(uFixedColormapStart.a)), 0.0, 1.0);
		if (uFixedColormapRange.a == 0.0)
		{
			float gray = (frag.r * 0.3 + frag.g * 0.56 + frag.b * 0.14);
			vec4 cm = uFixedColormapStart + gray * uFixedColormapRange;
			frag.rgb = clamp(cm.rgb, 0.0, 1.0);
		}
	}
#endif

	gl_FragColor = frag;

	//gl_FragColor = vec4(0.8, 0.2, 0.5, 1);

}
