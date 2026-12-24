/*
** v_framebuffer.cpp
**
** The base framebuffer class
**
**---------------------------------------------------------------------------
**
** Copyright 1999-2016 Marisa Heit
** Copyright 2005-2018 Christoph Oelckers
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

#include <cstdio>


#include "v_video.h"

#include "c_dispatch.h"
#include "hardware.h"
#include "r_videoscale.h"
#include "i_time.h"
#include "v_font.h"
#include "v_draw.h"
#include "i_time.h"
#include "v_2ddrawer.h"
#include "vm.h"
#include "i_interface.h"
#include "flatvertices.h"
#include "version.h"
#include "hw_material.h"
#include "menu.h"
#include "printf.h"
#include "menustate.h"
#include "selaco.h"

#include <chrono>
#include <thread>

#ifdef ANDROID
#include <atomic>
// (atomic: the launcher sets it through JNA from its own thread)
static std::atomic<int> gTargetFps{60};

extern "C"{
__attribute__((used)) __attribute__((visibility("default")))
void setTargetFPS (const int targetFPS){
	gTargetFps.store(targetFPS, std::memory_order_relaxed);
}
}

#endif

CVAR(Bool, gl_scale_viewport, true, CVAR_ARCHIVE);
EXTERN_CVAR(Int, gl_multisample)

// The MSAA samples the window itself was made for, 0 none; the driver may have rounded them up (sdlglvideo.cpp, Android)
int WindowSamples = 0;

bool DFrameBuffer::SceneDataMultisampled()
{
	return gl_multisample > 1;
}

int DFrameBuffer::SceneSampleCount()
{
	return gl_multisample > 1 ? (int)gl_multisample : 1;
}

//==========================================================================
//
// MSAA sample counts
//
//==========================================================================

int V_MultisampleCount(int requested, int limit)
{
	int n = std::min(requested, limit);
	if (n < 2) return 0;
	int samples = 2;
	while (samples * 2 <= n) samples *= 2;
	return samples;
}

void V_SetMultisampleLimit(int limit, const char *path)
{
	// The full list as MENUDEF defined it is kept, so a renderer restart with another limit
	// (or a menu reparse, which creates a new list) starts from all choices again.
	static TArray<FOptionValues::Pair> allChoices;
	static FOptionValues *filtered = nullptr;
	FOptionValues **opt = OptionValues.CheckKey("Multisample");
	if (opt != nullptr && *opt != nullptr)
	{
		TArray<FOptionValues::Pair> &vals = (*opt)->mValues;
		if (*opt != filtered)
		{
			allChoices = vals;
			filtered = *opt;
		}
		vals.Clear();
		for (auto &choice : allChoices)
		{
			// 'Off' always stays; a count is listed only when it is rendered as such
			if (choice.Value < 2 || (choice.Value <= limit && V_MultisampleCount((int)choice.Value, limit) == (int)choice.Value))
				vals.Push(choice);
		}
	}

	if (gl_multisample > 1)
	{
		int samples = V_MultisampleCount(gl_multisample, limit);
		if (samples != gl_multisample)
		{
			if (samples > 1) Printf("MSAA: %dx is not available on this device, using %dx\n", (int)gl_multisample, samples);
			else Printf("MSAA: %dx is not available on this device, MSAA off\n", (int)gl_multisample);
			gl_multisample = samples > 1 ? samples : 1;
		}
	}
	if (limit >= 2) Printf("MSAA: up to %dx (%s)\n", V_MultisampleCount(limit, limit), path);
	else Printf("MSAA: not available (%s)\n", path);
}

EXTERN_CVAR(Int, vid_maxfps)
CVAR(Bool, cl_capfps, false, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
EXTERN_CVAR(Int, screenblocks)

//==========================================================================
//
// DFrameBuffer Constructor
//
// A frame buffer canvas is the most common and represents the image that
// gets drawn to the screen.
//
//==========================================================================

DFrameBuffer::DFrameBuffer (int width, int height)
{
	SetSize(width, height);
}

DFrameBuffer::~DFrameBuffer()
{
}

void DFrameBuffer::SetSize(int width, int height)
{
	Width = ViewportScaledWidth(width, height);
	Height = ViewportScaledHeight(width, height);
}

//==========================================================================
//
// Palette stuff.
//
//==========================================================================

void DFrameBuffer::Update()
{
	int initialWidth = GetClientWidth();
	int initialHeight = GetClientHeight();
	int clientWidth = ViewportScaledWidth(initialWidth, initialHeight);
	int clientHeight = ViewportScaledHeight(initialWidth, initialHeight);
	if (clientWidth < VID_MIN_WIDTH) clientWidth = VID_MIN_WIDTH;
	if (clientHeight < VID_MIN_HEIGHT) clientHeight = VID_MIN_HEIGHT;
	if (clientWidth > 0 && clientHeight > 0 && (GetWidth() != clientWidth || GetHeight() != clientHeight))
	{
		SetVirtualSize(clientWidth, clientHeight);
		V_OutputResized(clientWidth, clientHeight);
		mVertexData->OutputResized(clientWidth, clientHeight);
	}
}

void DFrameBuffer::SetClearColor(int color)
{
	PalEntry pe = GPalette.BaseColors[color];
	mSceneClearColor[0] = pe.r / 255.f;
	mSceneClearColor[1] = pe.g / 255.f;
	mSceneClearColor[2] = pe.b / 255.f;
	mSceneClearColor[3] = 1.f;
}

void DFrameBuffer::SetClearColorPal(PalEntry pe)
{
	float factor = 1.0f / 255.f;
	mSceneClearColor[0] = pe.r * factor;
	mSceneClearColor[1] = pe.g * factor;
	mSceneClearColor[2] = pe.b * factor;
	mSceneClearColor[3] = 1.f;
}

//==========================================================================
//
// DFrameBuffer :: SetVSync
//
// Turns vertical sync on and off, if supported.
//
//==========================================================================

void DFrameBuffer::SetVSync (bool vsync)
{
}

//==========================================================================
//
// DFrameBuffer :: WipeStartScreen
//
// Grabs a copy of the screen currently displayed to serve as the initial
// frame of a screen wipe. Also determines which screenwipe will be
// performed.
//
//==========================================================================

FTexture *DFrameBuffer::WipeStartScreen()
{
	return nullptr;
}

//==========================================================================
//
// DFrameBuffer :: WipeEndScreen
//
// Grabs a copy of the most-recently drawn, but not yet displayed, screen
// to serve as the final frame of a screen wipe.
//
//==========================================================================

FTexture *DFrameBuffer::WipeEndScreen()
{
	return nullptr;
}

//==========================================================================
//
// Calculates the viewport values needed for 2D and 3D operations
//
//==========================================================================

void DFrameBuffer::SetViewportRects(IntRect *bounds)
{
	if (bounds)
	{
		mSceneViewport = *bounds;
		mScreenViewport = *bounds;
		mOutputLetterbox = *bounds;
		mGameScreenWidth = mScreenViewport.width;
		mGameScreenHeight = mScreenViewport.height;
		return;
	}

	// Back buffer letterbox for the final output
	int clientWidth = GetClientWidth();
	int clientHeight = GetClientHeight();
	if (clientWidth == 0 || clientHeight == 0)
	{
		// When window is minimized there may not be any client area.
		// Pretend to the rest of the render code that we just have a very small window.
		clientWidth = 160;
		clientHeight = 120;
	}
	int screenWidth = GetWidth();
	int screenHeight = GetHeight();
	float scaleX, scaleY;
	scaleX = min(clientWidth / (float)screenWidth, clientHeight / ((float)screenHeight * ViewportPixelAspect()));
	scaleY = scaleX * ViewportPixelAspect();
	mOutputLetterbox.width = (int)round(screenWidth * scaleX);
	mOutputLetterbox.height = (int)round(screenHeight * scaleY);
	mOutputLetterbox.left = (clientWidth - mOutputLetterbox.width) / 2;
	mOutputLetterbox.top = (clientHeight - mOutputLetterbox.height) / 2;

	// The entire renderable area, including the 2D HUD
	mScreenViewport.left = 0;
	mScreenViewport.top = 0;
	mScreenViewport.width = screenWidth;
	mScreenViewport.height = screenHeight;

	// Viewport for the 3D scene
	if (sysCallbacks.GetSceneRect) mSceneViewport = sysCallbacks.GetSceneRect();
	else mSceneViewport = mScreenViewport;

	// Scale viewports to fit letterbox
	bool notScaled = ((mScreenViewport.width == ViewportScaledWidth(mScreenViewport.width, mScreenViewport.height)) &&
		(mScreenViewport.width == ViewportScaledHeight(mScreenViewport.width, mScreenViewport.height)) &&
		(ViewportPixelAspect() == 1.0));
	if (gl_scale_viewport && !IsFullscreen() && notScaled)
	{
		mScreenViewport.width = mOutputLetterbox.width;
		mScreenViewport.height = mOutputLetterbox.height;
		mSceneViewport.left = (int)round(mSceneViewport.left * scaleX);
		mSceneViewport.top = (int)round(mSceneViewport.top * scaleY);
		mSceneViewport.width = (int)round(mSceneViewport.width * scaleX);
		mSceneViewport.height = (int)round(mSceneViewport.height * scaleY);
	}

	mGameScreenWidth = GetWidth();
	mGameScreenHeight = GetHeight();
}

//===========================================================================
//
// Calculates the OpenGL window coordinates for a zdoom screen position
//
//===========================================================================

int DFrameBuffer::ScreenToWindowX(int x)
{
	return mScreenViewport.left + (int)round(x * mScreenViewport.width / (float)mGameScreenWidth);
}

int DFrameBuffer::ScreenToWindowY(int y)
{
	return mScreenViewport.top + mScreenViewport.height - (int)round(y * mScreenViewport.height / (float)mGameScreenHeight);
}

void DFrameBuffer::ScaleCoordsFromWindow(int16_t &x, int16_t &y)
{
	int letterboxX = mOutputLetterbox.left;
	int letterboxY = mOutputLetterbox.top;
	int letterboxWidth = mOutputLetterbox.width;
	int letterboxHeight = mOutputLetterbox.height;

	x = int16_t((x - letterboxX) * Width / letterboxWidth);
	y = int16_t((y - letterboxY) * Height / letterboxHeight);
}

void DFrameBuffer::FPSLimit()
{
	using namespace std::chrono;
	using namespace std::this_thread;

#ifndef ANDROID
	int maxfps = vid_maxfps;

	// (Selaco: the menus are limited to 200 fps regardless of the setting, animated menus go nuts otherwise)
	if (g_SelacoMode && menuactive == MENU_On)
	{
		maxfps = maxfps <= 0 ? 200 : std::min(maxfps, 200);
	}
	else if (vid_maxfps <= 0 || cl_capfps)
		return;
#else
	if (cl_capfps)
		return;

	// (read once: 0 or less means no limit - it divided by zero)
	int maxfps = gTargetFps.load(std::memory_order_relaxed);
	if (maxfps <= 0)
		return;
#endif

	uint64_t targetWakeTime = fpsLimitTime + 1'000'000 / maxfps;

	while (true)
	{
		fpsLimitTime = duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
		int64_t timeToWait = targetWakeTime - fpsLimitTime;

		if (timeToWait > 1'000'000 || timeToWait <= 0)
		{
			break;
		}

		if (timeToWait <= 2'000)
		{
			// We are too close to the deadline. OS sleep is not precise enough to wake us before it elapses.
			// Yield execution and check time again.
			sleep_for(nanoseconds(0));
		}
		else
		{
			// Sleep, but try to wake before deadline.
			sleep_for(microseconds(timeToWait - 2'000));
		}
	}
}

FMaterial* DFrameBuffer::CreateMaterial(FGameTexture* tex, int scaleflags)
{
	return new FMaterial(tex, scaleflags);
}


//==========================================================================
//
// ZScript wrappers for inlines
//
//==========================================================================

static int ScreenGetWidth() { return twod->GetWidth(); }
static int ScreenGetHeight() { return twod->GetHeight(); }
static int ScreenGetWindowWidth() { return screen->GetClientWidth(); }
static int ScreenGetWindowHeight() { return screen->GetClientHeight(); }

DEFINE_ACTION_FUNCTION_NATIVE(_Screen, GetWidth, ScreenGetWidth)
{
	PARAM_PROLOGUE;
	ACTION_RETURN_INT(twod->GetWidth());
}

DEFINE_ACTION_FUNCTION_NATIVE(_Screen, GetHeight, ScreenGetHeight)
{
	PARAM_PROLOGUE;
	ACTION_RETURN_INT(twod->GetHeight());
}

DEFINE_ACTION_FUNCTION_NATIVE(_Screen, GetWindowWidth, ScreenGetWindowWidth)
{
	PARAM_PROLOGUE;
	ACTION_RETURN_INT(screen->GetClientWidth());
}

DEFINE_ACTION_FUNCTION_NATIVE(_Screen, GetWindowHeight, ScreenGetWindowHeight)
{
	PARAM_PROLOGUE;
	ACTION_RETURN_INT(screen->GetClientHeight());
}

DEFINE_ACTION_FUNCTION(_Screen, PaletteColor)
{
	PARAM_PROLOGUE;
	PARAM_INT(index);
	if (index < 0 || index > 255) index = 0;
	else index = GPalette.BaseColors[index];
	ACTION_RETURN_INT(index);
}
