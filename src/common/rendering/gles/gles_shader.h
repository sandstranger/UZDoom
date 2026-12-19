/*
** gles_shader.h
**
**
**
**---------------------------------------------------------------------------
**
** Copyright 2004-2016 Christoph Oelckers
** Copyright 2017-2025 GZDoom Maintainers and Contributors
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
*/

#ifndef __GL_SHADERS_H__
#define __GL_SHADERS_H__

#include <map>

#include "gles_renderstate.h"
#include "name.h"

extern bool gl_shaderactive;

struct HWViewpointUniforms;

namespace OpenGLESRenderer
{
	class FShaderCollection;

//==========================================================================
//
//
//==========================================================================

class FUniform1i
{
	int mIndex;

public:
	void Init(GLuint hShader, const GLchar *name)
	{
		mIndex = glGetUniformLocation(hShader, name);
	}

	void Set(int newvalue)
	{
		glUniform1i(mIndex, newvalue);
	}
};

class FBufferedUniform1i
{
	int mBuffer;
	int mIndex;

public:
	void Init(GLuint hShader, const GLchar *name)
	{
		mIndex = glGetUniformLocation(hShader, name);
		mBuffer = 0;
	}

	void Set(int newvalue)
	{
		if (newvalue != mBuffer)
		{
			mBuffer = newvalue;
			glUniform1i(mIndex, newvalue);
		}
	}
};

class FBufferedUniform4i
{
	int mBuffer[4];
	int mIndex;

public:
	void Init(GLuint hShader, const GLchar *name)
	{
		mIndex = glGetUniformLocation(hShader, name);
		memset(mBuffer, 0, sizeof(mBuffer));
	}

	void Set(const int *newvalue)
	{
		if (memcmp(newvalue, mBuffer, sizeof(mBuffer)))
		{
			memcpy(mBuffer, newvalue, sizeof(mBuffer));
			glUniform4iv(mIndex, 1, newvalue);
		}
	}
};

class FBufferedUniform1f
{
	float mBuffer;
	int mIndex;

public:
	void Init(GLuint hShader, const GLchar *name)
	{
		mIndex = glGetUniformLocation(hShader, name);
		mBuffer = 0;
	}

	void Set(float newvalue)
	{
		if (newvalue != mBuffer)
		{
			mBuffer = newvalue;
			glUniform1f(mIndex, newvalue);
		}
	}
};

class FBufferedUniform2f
{
	float mBuffer[2];
	int mIndex;

public:
	void Init(GLuint hShader, const GLchar *name)
	{
		mIndex = glGetUniformLocation(hShader, name);
		memset(mBuffer, 0, sizeof(mBuffer));
	}

	void Set(const float *newvalue)
	{
		if (memcmp(newvalue, mBuffer, sizeof(mBuffer)))
		{
			memcpy(mBuffer, newvalue, sizeof(mBuffer));
			glUniform2fv(mIndex, 1, newvalue);
		}
	}

	void Set(float f1, float f2)
	{
		if (mBuffer[0] != f1 || mBuffer[1] != f2)
		{
			mBuffer[0] = f1;
			mBuffer[1] = f2;
			glUniform2fv(mIndex, 1, mBuffer);
		}
	}

};

class FBufferedUniform4f
{
	float mBuffer[4];
	int mIndex;

public:
	void Init(GLuint hShader, const GLchar *name)
	{
		mIndex = glGetUniformLocation(hShader, name);
		memset(mBuffer, 0, sizeof(mBuffer));
	}

	void Set(const float *newvalue)
	{
		if (memcmp(newvalue, mBuffer, sizeof(mBuffer)))
		{
			memcpy(mBuffer, newvalue, sizeof(mBuffer));
			glUniform4fv(mIndex, 1, newvalue);
		}
	}
};

// Its last value kept, as the buffered ones (zeros: what linking gives a uniform): the camera position, clip line and
// detail parameters went out with every draw, unchanged (2026-12-18)
class FUniform4f
{
	float mBuffer[4];
	int mIndex;

public:
	void Init(GLuint hShader, const GLchar *name)
	{
		mIndex = glGetUniformLocation(hShader, name);
		memset(mBuffer, 0, sizeof(mBuffer));
	}

	void Set(const float *newvalue)
	{
		if (memcmp(newvalue, mBuffer, sizeof(mBuffer)))
		{
			memcpy(mBuffer, newvalue, sizeof(mBuffer));
			glUniform4fv(mIndex, 1, newvalue);
		}
	}

	void Set(float a, float b, float c, float d)
	{
		const float v[4] = { a, b, c, d };
		Set(v);
	}

	void Set(PalEntry newvalue)
	{
		Set(newvalue.r / 255.f, newvalue.g / 255.f, newvalue.b / 255.f, newvalue.a / 255.f);
	}

};

class FBufferedUniformPE
{
	FVector4PalEntry mBuffer;
	int mIndex;

public:
	void Init(GLuint hShader, const GLchar *name)
	{
		mIndex = glGetUniformLocation(hShader, name);
		mBuffer = 0;
	}

	void Set(const FVector4PalEntry &newvalue)
	{
		if (newvalue != mBuffer)
		{
			mBuffer = newvalue;
			glUniform4f(mIndex, newvalue.r, newvalue.g, newvalue.b, newvalue.a);
		}
	}
};

class FBufferedUniformMat4fv
{
	VSMatrix mBuffer;
	int mIndex;

public:
	void Init(GLuint hShader, const GLchar* name)
	{
		mIndex = glGetUniformLocation(hShader, name);
		// zeros, what linking gives the uniform: 'mBuffer = 0' made it the identity (VSMatrix(int)), and the first
		// identity matrix set was then never sent - the reason the comparison once broke the 2D menu
		memset((void*)&mBuffer, 0, sizeof(mBuffer));
	}

	void Set(const VSMatrix* newvalue)
	{
		// the projection, view and normal view matrices went out with every draw, unchanged (2026-12-18)
		if (memcmp(newvalue, &mBuffer, sizeof(mBuffer)))
		{
			mBuffer = *newvalue;
			glUniformMatrix4fv(mIndex, 1, false, (float*)newvalue);
		}
	}
};

class ShaderFlavourData
{
public:
	int textureMode;
	int texFlags;
	int blendFlags;
	bool twoDFog;
	bool fogEnabled;
	bool fogEquationRadial;
	bool colouredFog;
	bool doDesaturate;
	bool dynLightsMod;
	bool dynLightsSub;
	bool dynLightsAdd;
	bool useULightLevel;
	bool useObjectColor2;
	bool useGlowTopColor;
	bool useGlowBottomColor;
	bool useColorMap;

	bool buildLighting;
	bool bandedSwLight;

#ifdef NPOT_EMULATION
	bool npotEmulation;
#endif

	bool hasSpotLight;
	bool paletteInterpolate;
	int instancing = 0;	// 0 regular, 1 instanced sprite quads, 2 instanced models, 3 instanced walls (GLES3 only)

	// As compile-time flags, so the defaults cost nothing: the GL renderer has them as uniforms.
	int lightBlendMode = 0;			// MAPINFO lightblendmode: 0 clamped, 1 color-correct clamping, 2 unclamped
	bool vanillaLighting = false;	// software lighting with vanilla Doom's colormap equations (light mode 16)
	bool lightmaps = false;			// Selaco's lightmaps (the level has them, not while they are composited)
	bool lightGrid = false;			// many lights on the surface: each pixel's from the grid after them (FDynLightData::BuildGrid)
};

class FShader
{
	friend class FShaderCollection;
	friend class FGLRenderState;

	FName mName;

	FString mVertProg;
	FString mFragProg;
	FString mFragProg2;
	FString mLightProg;
	FString mDefinesBase;
	int mPassType = 0;

	// A mod's material shader (GLDEFS, GLES 3.2 mode): built from GLSL ES 3.20 sources like the
	// built-in shaders, or converted by NG-GL4ES if the driver refuses them (see FShader::Load). If
	// neither works, the built-in shader of its material type (the fallback) takes its place.
	bool mUserShader = false;
	FString mFallbackFragProg2;
	FString mFallbackDefines;

	/////
public: class ShaderVariantData
	{
	public:

		unsigned int hShader = 0;
		unsigned int hVertProg = 0;
		unsigned int hFragProg = 0;

		//int ProjectionMatrix_index = 0;
		//int ViewMatrix_index = 0;
		//int NormalViewMatrix_index = 0;

		FBufferedUniformMat4fv muProjectionMatrix;
		FBufferedUniformMat4fv muViewMatrix;
		FBufferedUniformMat4fv muNormalViewMatrix;

		FUniform4f muCameraPos;
		FUniform4f muClipLine;

		FBufferedUniform1f muGlobVis;
		FBufferedUniform1i muPalLightLevels;
		FBufferedUniform1i muViewHeight;
		FBufferedUniform1f muClipHeight;
		FBufferedUniform1f muClipHeightDirection;
		FBufferedUniform1i muShadowmapFilter;

		FBufferedUniform1f muThickFogDistance;
		FBufferedUniform1f muThickFogMultiplier;
		/////

		FBufferedUniform1f muDesaturation;
		FBufferedUniform1i muFogEnabled;
		FBufferedUniform1i muTextureMode;
		FBufferedUniform4f muLightParms;
		FBufferedUniform2f muClipSplit;
		FBufferedUniform1i muBoneIndexBase;
		FBufferedUniform4i muLightRange;
		FBufferedUniformPE muFogColor;
		FBufferedUniform4f muDynLightColor;
		FBufferedUniform4f muLightProbeColor;
		FBufferedUniformPE muObjectColor;
		FBufferedUniformPE muObjectColor2;
		FBufferedUniformPE muAddColor;
		FBufferedUniformPE muTextureBlendColor;
		FBufferedUniformPE muTextureModulateColor;
		FBufferedUniformPE muTextureAddColor;
		FUniform4f muGlowBottomColor;
		FUniform4f muGlowTopColor;
		FUniform4f muGlowBottomPlane;
		FUniform4f muGlowTopPlane;
		FUniform4f muGradientBottomPlane;
		FUniform4f muGradientTopPlane;
		FUniform4f muSplitBottomPlane;
		FUniform4f muSplitTopPlane;
		FUniform4f muDetailParms;
		FBufferedUniform1f muInterpolationFactor;
		FBufferedUniform1f muAlphaThreshold;
		FBufferedUniform2f muSpecularMaterial;
		FBufferedUniform1f muTimer;
#ifdef NPOT_EMULATION
		FBufferedUniform2f muNpotEmulation;
#endif
		FUniform4f muFixedColormapStart;
		FUniform4f muFixedColormapRange;


		int lights_index = 0;
		int bones_index = 0;
		int modelmatrix_index = 0;
		int normalmodelmatrix_index = 0;
		int texturematrix_index = 0;

		int currentglowstate = 0;
		int currentgradientstate = 0;
		int currentsplitstate = 0;
		int currentcliplinestate = 0;
		int currentfixedcolormap = 0;
		bool currentTextureMatrixState = true;// by setting the matrix state to 'true' it is guaranteed to be set the first time the render state gets applied.
		bool currentModelMatrixState = true;

		unsigned int GetHandle() const { return hShader; }
	};

	std::map<uint64_t, ShaderVariantData*> variants;

	ShaderVariantData* cur = 0;

public:
	FShader(const char *name)
		: mName(name)
	{

	}

	~FShader();

	bool Load(const char * name, const char * vert_prog_lump, const char * fragprog, const char * fragprog2, const char * light_fragprog, const char *defines);
	bool Configure(const char* name, const char* vert_prog_lump, const char* fragprog, const char* fragprog2, const char* light_fragprog, const char* defines);

	void LoadVariant();


	uint64_t CreateShaderTag(ShaderFlavourData &flavour)
	{
		// Every field has bits of its own: blendFlags (3 bits from bit 6) used to overlap
		// twoDFog and fogEnabled, so different variants could share one compiled program.
		uint64_t tag = 0;
		tag |= (flavour.textureMode & 0x7);

		tag |= (flavour.texFlags & 7) << 3;

		tag |= (flavour.blendFlags & 7) << 6;

		tag |= (flavour.twoDFog & 1) << 9;
		tag |= (flavour.fogEnabled & 1) << 10;
		tag |= (flavour.fogEquationRadial & 1) << 11;
		tag |= (flavour.colouredFog & 1) << 12;

		tag |= (flavour.doDesaturate & 1) << 13;

		tag |= (flavour.dynLightsMod & 1) << 14;
		tag |= (flavour.dynLightsSub & 1) << 15;
		tag |= (flavour.dynLightsAdd & 1) << 16;
		tag |= (flavour.useULightLevel & 1) << 17;
		tag |= (flavour.useObjectColor2 & 1) << 18;
		tag |= (flavour.useGlowTopColor & 1) << 19;
		tag |= (flavour.useGlowBottomColor & 1) << 20;
		tag |= (flavour.useColorMap & 1) << 21;
		tag |= (flavour.buildLighting & 1) << 22;
		tag |= (flavour.bandedSwLight & 1) << 23;

#ifdef NPOT_EMULATION
		tag |= (flavour.npotEmulation & 1) << 24;
#endif
		tag |= (flavour.hasSpotLight & 1) << 25;
		tag |= (flavour.paletteInterpolate & 1) << 26;
		tag |= (flavour.instancing & 3) << 27;
		tag |= uint64_t((flavour.instancing >> 2) & 1) << 33;	// 4: the multi draws' (their own geometry)
		tag |= uint32_t(flavour.lightBlendMode & 3) << 29;
		tag |= uint32_t(flavour.vanillaLighting ? 1 : 0) << 31;
		tag |= uint64_t(flavour.lightmaps ? 1 : 0) << 32;
		tag |= uint64_t(flavour.lightGrid ? 1 : 0) << 34;

		return tag;
	}

	bool Bind(ShaderFlavourData& flavour);

	// Every flavour is a program of its own, built the first time something is drawn with it. The
	// flavours used are recorded next to the program binaries; the next start loads them from the
	// binary cache (PrewarmVariants) instead of a frame in the game compiling or loading them.
	static bool sCacheOnly;		// Load: looked up in the binary cache only, nothing compiled (the prewarm)
	static bool sStartupDone;	// from now on a program compiled from source is logged (a frame waited for it)

	FString VariantPrefix() const;
	ShaderVariantData *BuildVariant(const ShaderFlavourData &flavour);	// nullptr: sCacheOnly and not in the cache
	void RecordVariantUse(const ShaderFlavourData &flavour) const;
	int PrewarmVariants(const TArray<FString> &recorded);
};

//==========================================================================
//
// The global shader manager
//
//==========================================================================
class FShaderManager
{
public:
	FShaderManager();
	~FShaderManager();

	FShader *BindEffect(int effect, EPassType passType, ShaderFlavourData& flavour);
	FShader *Get(unsigned int eff, bool alphateston, EPassType passType);

	void SetActiveShader(FShader::ShaderVariantData *sh);
	void PrewarmVariants();
private:

	FShader::ShaderVariantData *mActiveShader = nullptr;
	TArray<FShaderCollection*> mPassShaders;

	friend class FShader;
};

class FShaderCollection
{
	TArray<FShader*> mMaterialShaders;
	TArray<FShader*> mMaterialShadersNAT;
	FShader *mEffectShaders[MAX_EFFECTS];
	EPassType mPassType;

	void Clean();
	void CompileShaders(EPassType passType);
	void AddUserShaders();

public:
	FShaderCollection(EPassType passType);
	~FShaderCollection();
	FShader *Compile(const char *ShaderName, const char *ShaderPath, const char *LightModePath, const char *shaderdefines, bool usediscard, EPassType passType);
	int Find(const char *mame);
	FShader *BindEffect(int effect, ShaderFlavourData& flavour);
	int PrewarmVariants(const TArray<FString> &recorded);

	FShader *Get(unsigned int eff, bool alphateston)
	{
		// indices 0-2 match the warping modes, 3 no texture, the following are custom
		if (!alphateston && eff <= 2)
		{
			return mMaterialShadersNAT[eff];	// Non-alphatest shaders are only created for default, warp1+2 and brightmap. The rest won't get used anyway
		}
		// Mods' material shaders: GLDEFS is read after this renderer has started, they join on their first use
		if (eff >= mMaterialShaders.Size()) AddUserShaders();
		if (eff < mMaterialShaders.Size())
		{
			return mMaterialShaders[eff];
		}
		else // This can happen if we try and active a user shader which is not loaded, so return default shader so it does not crash
		{
			return mMaterialShaders[0];
		}
	}
};

}
#endif
