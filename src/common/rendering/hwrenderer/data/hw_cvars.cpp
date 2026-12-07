/*
** hw_cvars.cpp
**
** most of the hardware renderer's CVARs.
**
**---------------------------------------------------------------------------
**
** Copyright 2005-2020 Christoph Oelckers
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

#include "c_cvars.h"
#include "c_dispatch.h"
#include "v_video.h"
#include "hw_cvars.h"
#include "menu.h"
#include "printf.h"
#include "selaco.h"
#include <algorithm>

CUSTOM_CVAR(Int, gl_fogmode, 2, CVAR_ARCHIVE | CVAR_NOINITCALL)
{
	if (self > 2) self = 2;
	if (self < 0) self = 0;
}

// @Cockatrice - Toggle background texture fetching when supported
CVAR(Bool, gl_texture_thread, true, CVAR_GLOBALCONFIG | CVAR_ARCHIVE)

// @Cockatrice - Enable upload inside the texture thread (when available), or force upload to happen in main thread (debugging, old hardware etc)
CVAR(Bool, gl_texture_thread_upload, true, CVAR_GLOBALCONFIG | CVAR_ARCHIVE)

// @Cockatrice - Controls how many background loaded textures are re-integrated every tick
// Especially on cards that have to create mipmaps in the main thread, this number can't be too high
// or we get choppy when too many things are loading at once
// Keeping this number too low will result in visible sprite popping
CUSTOM_CVAR(Int, gl_background_flush_count, 100, CVAR_GLOBALCONFIG | CVAR_ARCHIVE) {
	if (self < 25) self = 25;
}

// OpenGL stuff moved here
// GL related CVARs
CVAR(Bool, gl_portals, true, 0)
CVAR(Bool,gl_mirrors,true,0)	// This is for debugging only!
CVAR(Bool,gl_mirror_envmap, true, CVAR_GLOBALCONFIG|CVAR_ARCHIVE)
CVAR(Bool, gl_seamless, true, CVAR_ARCHIVE|CVAR_GLOBALCONFIG)

CUSTOM_CVAR(Int, r_portal_recursions, 4, CVAR_ARCHIVE)
{
	if (self > 16) self = 16;
	if (self < 0) self = 0;
}

bool gl_plane_reflection_i;	// This is needed in a header that cannot include the CVAR stuff...
CUSTOM_CVAR(Bool, gl_plane_reflection, true, CVAR_GLOBALCONFIG|CVAR_ARCHIVE)
{
	gl_plane_reflection_i = self;
}

constexpr float GAMMA_DEFAULT = 2.2f;
constexpr float GAMMA_HIGH = 3.0f;
constexpr float GAMMA_LOW = 0.1f;

constexpr float GAMMA_LOW_FIX = (GAMMA_LOW-GAMMA_DEFAULT) / (GAMMA_HIGH-GAMMA_DEFAULT);

CUSTOM_CVARD(Float, vid_gamma, GAMMA_DEFAULT, 0, "(internal) target output gamma")
{
	if (self < GAMMA_LOW) self = GAMMA_LOW;
}

CUSTOM_CVARD(Float, vid_fixgamma, 0.0f, CVAR_ARCHIVE | CVAR_GLOBALCONFIG, "adjusts gamma component of gamma ramp")
{
	if (self < GAMMA_LOW_FIX) self = GAMMA_LOW_FIX;
	else vid_gamma = self*(GAMMA_HIGH-GAMMA_DEFAULT) + GAMMA_DEFAULT;
}

CUSTOM_CVARD(Float, vid_contrast, 1.f, CVAR_ARCHIVE | CVAR_GLOBALCONFIG, "adjusts contrast component of gamma ramp")
{
	if (self < 0) self = 0;
	else if (self > 5) self = 5;
}

CUSTOM_CVARD(Float, vid_saturation, 1.f, CVAR_ARCHIVE | CVAR_GLOBALCONFIG, "adjusts saturation component of gamma ramp")
{
	if (self < -3) self = -3;
	else if (self > 3) self = 3;
}

#ifndef BW_GAP
#define BW_GAP 0.2f
#endif

CVAR(Float, vid_i_blackpoint, 1.f, CVAR_VIRTUAL | CVAR_NOINITCALL | CVAR_SYSTEM_ONLY);
CVAR(Float, vid_i_whitepoint, 1.f, CVAR_VIRTUAL | CVAR_NOINITCALL | CVAR_SYSTEM_ONLY);

CUSTOM_CVARD(Float, vid_blackpoint, 0.f, CVAR_ARCHIVE | CVAR_GLOBALCONFIG, "adjusts what the engine outputs as black")
{
	if (self < 0) self = 0;
	if (self > 1) self = 1;

	float value = self*self;
	float bound = 1 - BW_GAP;
	float buffer = vid_i_whitepoint - BW_GAP;

	vid_i_blackpoint = min(min(buffer, value), bound);
}

CUSTOM_CVARD(Float, vid_whitepoint, 0.f, CVAR_ARCHIVE | CVAR_GLOBALCONFIG, "adjusts what the engine outputs as white")
{
	if (self < -1) self = -1;
	if (self > 2) self = 2;

	float value = self + 1;
	float bound = 0 + BW_GAP;
	float buffer = vid_i_blackpoint + BW_GAP;
	value = (value*value*value+1)/2;

	vid_i_whitepoint = max(max(buffer, value), bound);
}

#undef BW_GAP

CVAR(Int, gl_satformula, 2, CVAR_ARCHIVE|CVAR_GLOBALCONFIG);

//==========================================================================
//
// Texture CVARs
//
//==========================================================================
CUSTOM_CVARD(Float, gl_texture_filter_anisotropic, 2.f, CVAR_ARCHIVE | CVAR_GLOBALCONFIG | CVAR_NOINITCALL, "changes the OpenGL texture anisotropy setting")
{
	screen->SetTextureFilterMode();
}

CUSTOM_CVARD(Int, gl_texture_filter, 6, CVAR_ARCHIVE|CVAR_GLOBALCONFIG|CVAR_NOINITCALL, "changes the texture filtering settings")
{
	if (self < 0 || self > 6) self=6;
	screen->SetTextureFilterMode();
}

CVAR(Bool, gl_precache, false, CVAR_ARCHIVE)
#ifdef __ANDROID__
// The textures of the level (walls, flats, sky, the sprites of its actors) are loaded with the level
// instead of when they are first seen: a first step into a new room or a first shot decoded and
// uploaded them in the middle of a frame (with material layers: several textures each). A new name,
// so that the gl_precache = false every existing config holds does not turn it off.
CVAR(Bool, gl_precache_level, true, CVAR_ARCHIVE)
#else
CVAR(Bool, gl_precache_level, false, CVAR_ARCHIVE)
#endif

extern void hw_unloadQualitySprites();
CUSTOM_CVARD(Int, gl_texture_quality, 0, CVAR_ARCHIVE | CVAR_GLOBALCONFIG | CVAR_NOINITCALL, "changes texture quality. 0 = full, 2 = low")
{
	if (self < 0 || self > 4) self = 0;
	hw_unloadQualitySprites();
	screen->SetTextureFilterMode();	// For Vulkan, rebuild descriptors
}

CVAR(Bool, gl_precache_actors, true, CVAR_ARCHIVE)

// The largest size of a world texture (walls, flats, sprites, model skins: the mipmapped ones; not 2D graphics),
// larger ones are uploaded at half the size until they fit (0: no limit). 1024 on 32-bit builds: the textures, the GPU
// driver's mappings, the Java heap and the libraries share 4 GB of address space there, and Selaco's 2048 x 2048
// textures ran out of it on its first level. Not saved (the config file is shared with the 64-bit build); takes effect
// for the textures loaded after the change.
CUSTOM_CVARD(Int, gl_texture_maxsize, sizeof(void *) == 4 ? 1024 : 0, CVAR_GLOBALCONFIG | CVAR_NOINITCALL,
	"largest world texture size (0 = no limit), larger ones are uploaded at half the size until they fit")
{
	if (self < 0) self = 0;
	else if (self > 0 && self < 64) self = 64;
}

int hw_TextureQuality()
{
	int quality = gl_texture_quality;
	if (sizeof(void *) == 4 && g_SelacoMode && quality < 1)
		quality = 1;
	return quality;
}

int hw_TextureSkipLevels(int w, int h, int levels, bool reduceQuality, bool world)
{
	if (levels <= 1)
		return 0;
	int skip = reduceQuality ? hw_TextureQuality() : 0;
	const int maxSize = gl_texture_maxsize;
	if (world && maxSize > 0)
	{
		while (skip < levels - 1 && std::max(w >> skip, h >> skip) > maxSize)
			skip++;
	}
	return std::clamp(skip, 0, levels - 1);
}

CUSTOM_CVAR(Int, gl_shadowmap_filter, 1, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
{
	if (self < 0 || self > 8) self = 1;
}

CVAR(Bool, gl_strict_gldefs_errors, false, CVAR_GLOBALCONFIG | CVAR_ARCHIVE)

CVARD(Int, gl_model_light_optimization_radius, 16, CVAR_ARCHIVE|CVAR_GLOBALCONFIG, "maximum radius for skipping model radius light gather (and just grab current subsector lights instead)")
