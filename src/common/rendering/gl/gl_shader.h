/*
** gl_shader.h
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

#include "gl_renderstate.h"
#include "name.h"
#include "shaderuniforms.h"

extern bool gl_shaderactive;

struct HWViewpointUniforms;

namespace OpenGLRenderer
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

class FUniform4x4f
{
	int mIndex;

public:
	void Init(GLuint hShader, const GLchar* name)
	{
		mIndex = glGetUniformLocation(hShader, name);
	}

	void Set(const float* newvalue)
	{
		glUniformMatrix4fv(mIndex, 1, 0, newvalue);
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

class FShader
{
	friend class FShaderCollection;
	friend class FGLRenderState;

public:
	static int sLivePrograms;	// linked programs alive (the memory report)

private:

	unsigned int hShader;
	unsigned int hVertProg;
	unsigned int hFragProg;
	FName mName;

	FBufferedUniform1f muDesaturation;
	FBufferedUniform1i muFogEnabled;
	FBufferedUniform1i muTextureMode;
	FBufferedUniform4f muLightParms;
	FBufferedUniform2f muClipSplit;
	FBufferedUniform1i muLightIndex;
	FBufferedUniform1i muBoneIndexBase;
	FBufferedUniformPE muFogColor;
	FBufferedUniform4f muSunDirection;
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

	FBufferedUniform1i muHeavyProbeSampleCount;
	FUniform4x4f muHeavyProbeSampleColors;
	FUniform4x4f muHeavyProbeSampleDirs;

	int lights_index;
	int modelmatrix_index;
	int normalmodelmatrix_index;
	int texturematrix_index;

	int currentglowstate = 0;
	int currentgradientstate = 0;
	int currentsplitstate = 0;
	int currentcliplinestate = 0;
	int currentfixedcolormap = 0;
	bool currentTextureMatrixState = true;// by setting the matrix state to 'true' it is guaranteed to be set the first time the render state gets applied.
	bool currentModelMatrixState = true;

	// What Load() was called with, so that instanced variants can be built on first use.
	FString mVertLump, mFragLump, mProcLump, mLightLump, mDefines;
	bool mHasProc = false, mHasLight = false, mIsGBuffer = false, mParamsStored = false;
	AllShaderIndex mType = MATSHADER_Default;
	FShader *mInstanced[4] = {};		// INSTANCED_QUADS, INSTANCED_MODELS, INSTANCED_WALLS, the draws' own geometry (multi draw)
	bool mInstancedFailed[4] = {};
	FShader *mClipVariant = nullptr;	// CLIP_EMULATION
	bool mClipVariantFailed = false;
	bool mIsClipVariant = false;
	FShader *mParent = nullptr;		// the shader a clip variant was built from
	FShader *mLightBlendVariant[2] = {};	// LIGHT_BLEND_MODE 1, 2
	bool mLightBlendFailed[2] = {};
	int mLightBlendMode = 0;			// of this shader: a light blend variant has it compiled in

	FString VariantId(const char *kind) const;
	void RecordVariantUse(const char *kind) const;

	FShader *BuildVariant(const FString &extraDefines, const char *what);

#ifdef ANDROID
	// FShaderCollection::PrefetchSources: Load() only starts converting the sources.
	static bool sPrefetchOnly;
#endif

public:
	FShader(const char *name)
		: mName(name)
	{
		hShader = hVertProg = hFragProg = 0;
	}

	~FShader();

	bool Load(const char * name, const char * vert_prog_lump, const char * fragprog, const char * fragprog2, const char * light_fragprog, const char *defines, bool isGBuffer, AllShaderIndex type);

	// While set, variants are only looked up in the program binary cache: nothing is compiled
	// (the startup prewarm of the variants recorded in earlier runs).
	static bool sCacheOnly;
	// The startup programs are done: a program compiled from now on is logged (a frame waited for it).
	static bool sStartupDone;

	// Loads the variants of this shader that earlier runs used (recorded) from the binary cache.
	int PrewarmVariants(const TArray<FString> &recorded);

	// variant 1: instanced sprite quads, 2: instanced models, 3: instanced walls. Built on first use;
	// nullptr if it cannot be built (the caller then draws without instancing).
	FShader *GetInstancedVariant(int variant);
	// OpenGL ES has no gl_ClipDistance: the variant that emulates the clip planes with a discard,
	// used only while a portal/mirror plane or a translucency split is active. Built on first
	// use; the shader itself if it cannot be built (drawn unclipped then).
	FShader *GetClipVariant();
	// The level's light blend mode (MAPINFO lightblendmode) compiled in: 1 color-correct clamping,
	// 2 unclamped. Only for the normal and specular material light models (they apply it); built on
	// first use; the shader itself for mode 0 or if it cannot be built. Its clip and instanced
	// variants are built from it.
	FShader *GetLightBlendVariant(int mode);

	bool Bind();
	unsigned int GetHandle() const { return hShader; }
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

	FShader *BindEffect(int effect, EPassType passType);
	FShader *Get(unsigned int eff, bool alphateston, EPassType passType);
	FShader *GetInstanced(unsigned int eff, bool alphateston, EPassType passType, int variant, bool clip, int lightBlendMode)
	{
		FShader *base = Get(eff, alphateston, passType);
		if (base && lightBlendMode) base = base->GetLightBlendVariant(lightBlendMode);
		if (base && clip) base = base->GetClipVariant();
		return base ? base->GetInstancedVariant(variant) : nullptr;
	}

	void SetActiveShader(FShader *sh);
	bool CompileNextShader();
	// Programs CompileNextShader builds at startup (the G-buffer pass only with SSAO).
	int StartupProgramCount() const;
private:
	// The collection of a pass, compiled first if it was left out at startup.
	FShaderCollection *CompiledCollection(EPassType passType);

	FShader *mActiveShader = nullptr;
	TArray<FShaderCollection*> mPassShaders;
	int mCompilePass = 0;

	friend class FShader;
};

class FShaderCollection
{
	TArray<FShader*> mMaterialShaders;
	TArray<FShader*> mMaterialShadersNAT;
	FShader *mEffectShaders[MAX_EFFECTS];
	int mCompileState = 0, mCompileIndex = 0;
	EPassType mPassType;

	void Clean();

public:
	FShaderCollection(EPassType passType);
	~FShaderCollection();
	FShader *Compile(const char *ShaderName, const char *ShaderPath, const char *LightModePath, const char *shaderdefines, bool usediscard, EPassType passType, AllShaderIndex type);
	int Find(const char *mame);
	bool CompileNextShader();
	bool IsCompiled() const { return mCompileState == -1; }
	int ProgramCount() const;
#ifdef ANDROID
	// Starts converting the sources of all programs of the collection on worker threads.
	void PrefetchSources();
#endif
	FShader *BindEffect(int effect);
	int PrewarmVariants(const TArray<FString> &recorded);

	FShader *Get(unsigned int eff, bool alphateston)
	{
		// indices 0-2 match the warping modes, 3 no texture, the following are custom
		if (!alphateston && eff < SHADER_NoTexture && mCompileState == -1)
		{
			return mMaterialShadersNAT[eff];	// Non-alphatest shaders are only created for default, warp1+2 and brightmap. The rest won't get used anyway
		}
		if (eff < mMaterialShaders.Size())
		{
			return mMaterialShaders[eff];
		}
		return NULL;
	}
};

}
#endif
