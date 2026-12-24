/*
** v_video.h
**
**
**
**---------------------------------------------------------------------------
**
** Copyright 1998-2016 Marisa Heit
** Copyright 2007-2016 Christoph Oelckers
** Copyright 2017-2025 GZDoom Maintainers and Contributors
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
** Code written prior to 2026 is also licensed under:
**
** SPDX-License-Identifier: BSD-3-Clause
**
**---------------------------------------------------------------------------
**
*/

#pragma once

#include <functional>

#include "basics.h"
#include "buffers.h"
#include "c_cvars.h"
#include "hw_levelmesh.h"
#include "hw_shadowmap.h"
#include "intrect.h"
#include "m_png.h"
#include "v_2ddrawer.h"
#include "vectors.h"

struct FPortalSceneState;
class FSkyVertexBuffer;
class IIndexBuffer;
class IVertexBuffer;
class IDataBuffer;
class FFlatVertexBuffer;
class HWViewpointBuffer;
class FLightBuffer;
struct HWDrawInfo;
class FMaterial;
class FGameTexture;
class FRenderState;
class BoneBuffer;
class FModel;

enum EHWCaps
{
	// [BB] Added texture compression flags.
	RFL_TEXTURE_COMPRESSION = 1,
	RFL_TEXTURE_COMPRESSION_S3TC = 2,

	RFL_SHADER_STORAGE_BUFFER = 4,
	RFL_BUFFER_STORAGE = 8,

	RFL_NO_CLIP_PLANES = 32,

	RFL_INVALIDATE_BUFFER = 64,
	RFL_DEBUG = 128,
	RFL_ATI_MEM = 256,
	RFL_NV_MEM = 512,
};

enum {
	BACKEND_OPENGL,
	BACKEND_VULKAN,
	BACKEND_OPENGLES,
	NUM_BACKEND,

#if defined(VID_BACKEND)
	BACKEND_DEFAULT = VID_BACKEND,
#elif defined(HAVE_VULKAN) and not defined(__APPLE__)
	BACKEND_DEFAULT = BACKEND_VULKAN,
#else
	BACKEND_DEFAULT = BACKEND_OPENGL,
#endif
};

extern int DisplayWidth, DisplayHeight;

void V_UpdateModeSize (int width, int height);
void V_OutputResized (int width, int height);

EXTERN_CVAR(Bool, vid_fullscreen)
EXTERN_CVAR(Int, win_x)
EXTERN_CVAR(Int, win_y)
EXTERN_CVAR(Int, win_w)
EXTERN_CVAR(Int, win_h)
EXTERN_CVAR(Bool, win_maximized)

struct FColormap;
enum FTextureFormat : uint32_t;
class FModelRenderer;
struct SamplerUniform;

//
// VIDEO
//
//
class DCanvas
{
public:
	DCanvas (int width, int height, bool bgra);
	~DCanvas ();
	void Resize(int width, int height, bool optimizepitch = true);

	// Member variable access
	inline uint8_t *GetPixels () const { return Pixels.Data(); }
	inline int GetWidth () const { return Width; }
	inline int GetHeight () const { return Height; }
	inline int GetPitch () const { return Pitch; }
	inline bool IsBgra() const { return Bgra; }

protected:
	TArray<uint8_t> Pixels;
	int Width;
	int Height;
	int Pitch;
	bool Bgra;
};

class IHardwareTexture;
class FTexture;


class DFrameBuffer
{
private:
	int Width = 0;
	int Height = 0;

public:
	// Hardware render state that needs to be exposed to the API independent part of the renderer. For ease of access this is stored in the base class.
	int hwcaps = 0;								// Capability flags
	float glslversion = 0;						// This is here so that the differences between old OpenGL and new OpenGL/Vulkan can be handled by platform independent code.
	int instack[2] = { 0,0 };					// this is globally maintained state for portal recursion avoidance.
	int stencilValue = 0;						// Global stencil test value
	unsigned int uniformblockalignment = 256;	// Hardware dependent uniform buffer alignment.
	unsigned int maxuniformblock = 65536;
	const char *vendorstring;					// We have to account for some issues with particular vendors.
	FSkyVertexBuffer *mSkyData = nullptr;		// the sky vertex buffer
	FFlatVertexBuffer *mVertexData = nullptr;	// Global vertex data
	HWViewpointBuffer *mViewpoints = nullptr;	// Viewpoint render data.
	FLightBuffer *mLights = nullptr;			// Dynamic lights
	BoneBuffer* mBones = nullptr;				// Model bones
	unsigned int mBoneCacheGeneration = 0;		// prevent bone caches from going stale, reuse across portals
	                                       
	IShadowMap mShadowMap;

	int mGameScreenWidth = 0;
	int mGameScreenHeight = 0;
	IntRect mScreenViewport;
	IntRect mSceneViewport;
	IntRect mOutputLetterbox;
	float mSceneClearColor[4]{ 0,0,0,255 };

	int mPipelineNbr = 1;						// Number of HW buffers to pipeline
	int mPipelineType = 0;

public:
	DFrameBuffer (int width=1, int height=1);
	virtual ~DFrameBuffer();
	virtual void InitializeState() = 0;	// For stuff that needs 'screen' set.
	virtual bool IsVulkan() { return false; }
	virtual bool IsPoly() { return false; }
	virtual void OnApplicationActivated(bool active) {};
	virtual bool CanDisplay(bool active) { return true; }
	virtual int GetShaderCount();
	virtual bool CompileNextShader() { return true; }
	virtual bool HasNVidiaVRAMExt() { return false; }
	virtual bool HasATIVRAMExt() { return false; }
	virtual bool HasVulkanVRAMExt() { return false; }
	void SetAABBTree(hwrenderer::LevelAABBTree * tree)
	{
		mShadowMap.SetAABBTree(tree);
	}
	virtual void SetLevelMesh(hwrenderer::LevelMesh *mesh) { }
	bool allowSSBO() const
	{
#ifndef HW_BLOCK_SSBO
		return true;
#else
		return mPipelineType == 0;
#endif
	}

	// SSBOs have quite worse performance for read only data, so keep this around only as long as Vulkan has not been adapted yet.
	bool useSSBO()
	{
		return IsVulkan();
	}

	virtual DCanvas* GetCanvas() { return nullptr; }

	void SetSize(int width, int height);
	void SetVirtualSize(int width, int height)
	{
		Width = width;
		Height = height;
	}
	inline int GetWidth() const { return Width; }
	inline int GetHeight() const { return Height; }

	FVector2 SceneScale() const
	{
		return { mSceneViewport.width / (float)mScreenViewport.width, mSceneViewport.height / (float)mScreenViewport.height };
	}

	FVector2 SceneOffset() const
	{
		return { mSceneViewport.left / (float)mScreenViewport.width, mSceneViewport.top / (float)mScreenViewport.height };
	}

	// Make the surface visible.
	virtual void Update ();

	// Stores the palette with flash blended in into 256 dwords
	// Mark the palette as changed. It will be updated on the next Update().
	virtual void UpdatePalette() {}

	// Returns true if running fullscreen.
	virtual bool IsFullscreen () = 0;
	virtual void ToggleFullscreen(bool yes) {}

	// Changes the vsync setting, if supported by the device.
	virtual void SetVSync (bool vsync);

	// Delete any resources that need to be deleted after restarting with a different IWAD
	virtual void SetTextureFilterMode() {}
	virtual IHardwareTexture *CreateHardwareTexture(int numchannels) { return nullptr; }
	virtual void PrecacheMaterial(FMaterial *mat, int translation) {}
	virtual void PrequeueMaterial(FMaterial *mat, int translation) {}
	// Whether PrecacheMaterial uploads this layer from its ASTC source record, its image not decoded (forced ASTC)
	virtual bool UploadsBySource(FTexture *tex, int translation, int scaleflags, bool noMips) { return false; }

	virtual void PauseBackgroundCache(bool block = false) {};
	virtual void ResumeBackgroundCache() {};
	virtual bool BackgroundCachePaused() { return false; }

	virtual void CancelBackgroundCache(FGameTexture* tex) {};
	virtual bool BackgroundCacheMaterial(FMaterial *mat, FTranslationID translation, bool makeSPI = false, bool secondary = false) { PrecacheMaterial(mat, translation.index()); return true; }	// @Cockatrice - Default implementation for now. DOES NOT BG CACHE 
	virtual bool BackgroundCacheTextureMaterial(FGameTexture *tex, FTranslationID translation, int scaleFlags, bool makeSPI = false) { return false; }
	virtual bool BackgroundLoadModel(FModel* model) { return false; }
	virtual bool CachingActive() { return false; }																	// Is background cache currently running?
	virtual float CacheProgress() { return 0; }																		// Current progress of background cache op
	virtual bool SupportsBackgroundCache() { return false; }
	virtual void UpdateBackgroundCache(bool flush = false) { }
	virtual void StopBackgroundCache() { }
	// Wait for all background loads to finish, then update background cache
	virtual void FlushBackground() { }	
	
	virtual FMaterial* CreateMaterial(FGameTexture* tex, int scaleflags);
	virtual void BeginFrame() {}
	virtual void SetWindowSize(int w, int h) {}
	virtual void StartPrecaching() {}
	virtual FRenderState* RenderState() { return nullptr; }

	virtual int GetClientWidth() = 0;
	virtual int GetClientHeight() = 0;
	virtual void BlurScene(float amount, bool force = false) {}

	virtual void InitLightmap(IVector2 LMTextureSize, int LMTextureCount, TArray<uint8_t>& LMTextureData, bool LMCompressed) {}
	virtual void InitLightmap(int LMTextureSize, int LMTextureCount, TArray<uint16_t>& LMTextureData) {}	// (UZDoom's RGB16F lightmaps)
	virtual void BlitLightmap(IHardwareTexture* lightmap, int lightmapIndex) {}

	// Interface to hardware rendering resources
	virtual IVertexBuffer *CreateVertexBuffer() { return nullptr; }
	virtual IIndexBuffer *CreateIndexBuffer() { return nullptr; }
	virtual IDataBuffer *CreateDataBuffer(int bindingpoint, bool ssbo, bool needsresize) { return nullptr; }
	bool BuffersArePersistent() { return !!(hwcaps & RFL_BUFFER_STORAGE); }

	// This is overridable in case Vulkan does it differently.
	virtual bool RenderTextureIsFlipped() const
	{
		return true;
	}

	// Report a game restart
	void SetClearColor(int color);
	void SetClearColorPal(PalEntry pe);
	virtual int Backend() { return 0; }
	virtual const char* DeviceName() const { return "Unknown"; }
	virtual void AmbientOccludeScene(float m5) {}
	// the scene leaves its G-buffer with the last ambient occlusion pass (a tiler would load and store all of it again)
	virtual bool GBufferEndsWithSSAO() { return false; }
	// True when SSAO reads multisampled scene textures (sampler2DMS shader variants).
	virtual bool SceneDataMultisampled();
	// Sample count of the scene buffers actually rendered to (1 without MSAA).
	virtual int SceneSampleCount();
	virtual void FirstEye() {}
	virtual void NextEye(int eyecount) {}
	virtual void SetSceneRenderTarget(bool useSSAO) {}
	virtual void UpdateShadowMap() {}
	// UpdateShadowMap runs after the main view's scene was made, before anything is drawn into its target (cleared only
	// then): its lights are only those reaching a sector the scene sees (gl_shadowmap_cull)
	virtual bool ShadowMapAfterScene() { return false; }
	// dynamic light shadow maps: the storage buffer path by default; the GL renderer on GLES 3.2 and the GLES renderer
	// have a texture path of their own
	virtual bool ShadowMapsSupported() { return allowSSBO() && (hwcaps & RFL_SHADER_STORAGE_BUFFER); }
	virtual void WaitForCommands(bool finish) {}
	virtual void SetSaveBuffers(bool yes) {}
	virtual void ImageTransitionScene(bool unknown) {}
	virtual void CopyScreenToBuffer(int width, int height, uint8_t* buffer)	{ memset(buffer, 0, width* height); }
	virtual bool FlipSavePic() const { return false; }
	// depthStencil: a depth/stencil buffer for the view (a camera's 3D view; a 2D canvas only when its drawing uses
	// the stencil)
	virtual void RenderTextureView(FCanvasTexture* tex, std::function<void(IntRect&)> renderFunc, bool depthStencil = true) {}
	virtual void RenderLightmapSlice(int slice, std::function<void(IntRect&)> renderFunc) {};
	virtual void SetActiveRenderTarget() {}

	// Screen wiping
	virtual FTexture *WipeStartScreen();
	virtual FTexture *WipeEndScreen();
	// A frame drawn straight into the window (its MSAA is the window's: one render pass) is gone with its swap, and the
	// wipes read the last frame. LastFrameInWindow: it was such a frame. KeepNextFrame: the next one is not (one whose
	// image a wipe reads). KeepAllFrames: none from now on.
	virtual bool LastFrameInWindow() { return false; }
	virtual void KeepNextFrame() {}
	virtual void KeepAllFrames() {}

	virtual void PostProcessScene(bool swscene, int fixedcm, float flash, const std::function<void()> &afterBloomDrawEndScene2D) { if (afterBloomDrawEndScene2D) afterBloomDrawEndScene2D(); }

	void ScaleCoordsFromWindow(int16_t &x, int16_t &y);

	virtual void Draw2D() {}

	virtual void SetViewportRects(IntRect *bounds);
	int ScreenToWindowX(int x);
	int ScreenToWindowY(int y);

	void FPSLimit();

	// Retrieves a buffer containing image data for a screenshot.
	// Hint: Pitch can be negative for upside-down images, in which case buffer
	// points to the last row in the buffer, which will be the first row output.
	virtual TArray<uint8_t> GetScreenshotBuffer(int &pitch, ESSType &color_type, float &gamma) { return TArray<uint8_t>(); }

	static float GetZNear() { return 5.f; }
	static float GetZFar() { return 65536.f; }

	// The original size of the framebuffer as selected in the video menu.
	uint64_t FrameTime = 0;

private:
	uint64_t fpsLimitTime = 0;

	bool isIn2D = false;
};

// This is the screen updated by I_FinishUpdate.
extern DFrameBuffer *screen;

#define SCREENWIDTH (screen->GetWidth ())
#define SCREENHEIGHT (screen->GetHeight ())

EXTERN_CVAR (Float, vid_gamma)
EXTERN_CVAR (Int, vid_preferbackend)

// Allocates buffer screens, call before R_Init.
void V_InitScreenSize();
void V_InitScreen();

// Initializes graphics mode for the first time.
void V_Init2 ();

// MSAA: the sample count rendered for a request - the request clamped to the renderer's limit and
// rounded down to a power of two, 0 when that leaves no multisampling.
int V_MultisampleCount(int requested, int limit);
// Publishes the highest sample count the active renderer can render the scene with: the
// "Multisample" menu only offers counts up to it and gl_multisample is clamped to it.
void V_SetMultisampleLimit(int limit, const char *path);

void V_Shutdown ();

inline bool IsRatioWidescreen(int ratio) { return (ratio & 3) != 0; }
extern bool setsizeneeded, setmodeneeded;
