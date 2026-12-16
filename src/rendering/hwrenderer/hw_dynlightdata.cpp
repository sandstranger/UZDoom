/*
** hw_dynlightdata.cpp
**
** dynamic light application
**
**---------------------------------------------------------------------------
**
** Copyright 2002-2018 Christoph Oelckers
** Copyright 2017-2025 GZDoom Maintainers and Contributors
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
*/

#include "actorinlines.h"
#include "a_dynlight.h"
#include "hw_dynlightdata.h"
#include"hw_cvars.h"
#include "v_video.h"
#include "hwrenderer/scene/hw_drawstructs.h"
#include "r_utility.h"	// For R_GetLookYaw/Pitch()
#include "selaco.h"

// If we want to share the array to avoid constant allocations it needs to be thread local unless it'd be littered with expensive synchronization.
thread_local FDynLightData lightdata;

//==========================================================================
//
// Light related CVARs
//
//==========================================================================

// These shouldn't be called 'gl...' anymore...
CVAR (Bool, gl_light_sprites, true, CVAR_ARCHIVE | CVAR_GLOBALCONFIG);
CVAR (Bool, gl_light_particles, true, CVAR_ARCHIVE | CVAR_GLOBALCONFIG);


//==========================================================================
//
// The direction a spot light comes from (against its beam), x, height, y
//
//==========================================================================
static FVector3 SpotDirection(FDynamicLight *light, double ticFrac)
{
	DAngle negPitch = -light->Pitch;
	DAngle Angle = light->Yaw;

	if (g_SelacoMode && light->target)
	{
		// (Selaco)
		// @Cockatrice - If this light is attached to the current player, instead of interpolating the light we will use the direct view values of the player
		if (light->target->player && light->target->player == &players[consoleplayer]) {
			Angle = r_viewpoint.Angles.Yaw;
			negPitch = -r_viewpoint.Angles.Pitch;
		}
		// @Cockatrice - Hack alert, this is a special case for spotlights attached to actors parented to the player
		// This is to prevent "laggy" flashlights that don't follow the camera perfectly
		else if (light->target->master && light->target->master->player == &players[consoleplayer]) {
			Angle = r_viewpoint.Angles.Yaw;
			negPitch = -r_viewpoint.Angles.Pitch;
		}
		else {
			Angle = light->target->PrevAngles.Yaw + deltaangle(light->target->PrevAngles.Yaw, light->target->Angles.Yaw) * ticFrac;
			// @Cockatrice - Interpolate pitch if the pitch is the same as the actors
			// This could sometimes result in a jitter if the sprite is rotating and passes through the exact explicit value that is set
			// but frequency should be rare
			negPitch = light->Pitch == light->target->Angles.Pitch ? -(light->target->PrevAngles.Pitch + deltaangle(light->target->PrevAngles.Pitch, light->target->Angles.Pitch) * ticFrac)
				: (-light->Pitch);
		}
	}

	double xzLen = negPitch.FastCos();
	return FVector3(float(-Angle.FastCos() * xzLen), float(-negPitch.FastSin()), float(-Angle.FastSin() * xzLen));
}

//==========================================================================
//
// Whether a light reaches a rectangle that holds a surface (a wall's from its lowest to its highest point, a level flat's
// section): the lights' loop runs for every pixel of the surface, so each light on its list that reaches none of them
// costs a read of its data and a test in all of them, more than anything else here does.
//
// origin: a corner, du and dv: the unit directions along the sides (x, height, y), from 0 to ulen and from vmin to vmax.
// The sphere against the rectangle exactly; a spot's cone against the sphere around the part its radius reaches.
//
//==========================================================================
bool LightReachesRect(FDynamicLight *light, int group, double ticFrac, const FVector3 &origin, const FVector3 &du, float ulen, const FVector3 &dv, float vmin, float vmax)
{
	// (Selaco: light positions are interpolated, as in AddLightToList)
	const DVector3 p = g_SelacoMode ? light->PosRelative(group, ticFrac) : light->PosRelative(group);
	const FVector3 pos((float)p.X, (float)p.Z, (float)p.Y);
	const float radius = light->GetRadius() + 0.1f;	// (room for rounding)

	const FVector3 rel = pos - origin;
	const float u = rel | du, v = rel | dv;
	const float dist = rel | (du ^ dv);
	const float outu = max(max(-u, u - ulen), 0.f), outv = max(max(vmin - v, v - vmax), 0.f);
	const float reach2 = radius * radius - dist * dist;
	if (outu * outu + outv * outv > reach2) return false;

	if (light->IsSpot())
	{
		const float cosOuter = (float)light->pSpotOuterAngle->FastCos();
		if (cosOuter > 0.01f)
		{
			const float reach = sqrtf(reach2);
			const float u0 = max(0.f, u - reach), u1 = min(ulen, u + reach);
			const float v0 = max(vmin, v - reach), v1 = min(vmax, v + reach);
			const float hu = (u1 - u0) * 0.5f, hv = (v1 - v0) * 0.5f;
			const float around = sqrtf(hu * hu + hv * hv) + 1.f;
			const FVector3 middle = origin + du * (u0 + hu) + dv * (v0 + hv) - pos;
			const float along = -(middle | SpotDirection(light, ticFrac));
			const float aside = sqrtf(max((middle | middle) - along * along, 0.f));
			const float sinOuter = sqrtf(max(1.f - cosOuter * cosOuter, 0.f));
			if (aside * cosOuter - along * sinOuter > around || along < -around) return false;
		}
	}
	return true;
}

//==========================================================================
//
// Sets up the parameters to render one dynamic light onto one plane
//
//==========================================================================
bool GetLight(FDynLightData& dld, int group, Plane & p, FDynamicLight * light, bool checkside, double ticFrac = 1.0)
{
	DVector3 pos = light->PosRelative(group);
	float radius = (light->GetRadius());

	auto dist = fabs(p.DistToPoint((float)pos.X, (float)pos.Z, (float)pos.Y));

	if (radius <= 0.f) return false;
	if (dist > radius) return false;
	if (checkside && p.PointOnSide((float)pos.X, (float)pos.Z, (float)pos.Y))
	{
		return false;
	}

	AddLightToList(dld, group, light, false, ticFrac);
	return true;
}

//==========================================================================
//
// Add one dynamic light to the light data list
//
//==========================================================================
void AddLightToList(FDynLightData &dld, int group, FDynamicLight * light, bool forceAttenuate, double ticFrac = 1.0)
{
	int i = 0;

	// (Selaco: light positions are interpolated)
	DVector3 pos = g_SelacoMode ? light->PosRelative(group, ticFrac) : light->PosRelative(group);
	float radius = light->GetRadius();

	float cs;
	if (light->IsAdditive())
	{
		cs = 0.2f;
		i = 2;
	}
	else
	{
		cs = 1.0f;
	}

	if (light->target && (light->target->renderflags2 & RF2_LIGHTMULTALPHA))
		cs *= (float)light->target->Alpha;

	// Multiply intensity from GLDEFS
	cs *= (float)light->GetLightDefIntensity();

	float r = light->GetRed() / 255.0f * cs;
	float g = light->GetGreen() / 255.0f * cs;
	float b = light->GetBlue() / 255.0f * cs;

	if (light->IsSubtractive())
	{
		DVector3 v(r, g, b);
		float length = (float)v.Length();

		r = length - r;
		g = length - g;
		b = length - b;
		i = 1;
	}

	float shadowIndex;
	if (screen->mShadowMap.Enabled()) // note: with shadowmaps switched off, we cannot rely on properly set indices anymore.
	{
		shadowIndex = light->mShadowmapIndex + 1.0f;
	}
	else shadowIndex = 1025.f;
	// Store attenuate flag in the sign bit of the float.
	if (light->IsAttenuated() || forceAttenuate) shadowIndex = -shadowIndex;

	float lightType = 0.0f;
	float spotInnerAngle = 0.0f;
	float spotOuterAngle = 0.0f;
	float spotDirX = 0.0f;
	float spotDirY = 0.0f;
	float spotDirZ = 0.0f;
	if (light->IsSpot())
	{
		lightType = 1.0f;
		spotInnerAngle = (float)light->pSpotInnerAngle->FastCos();
		spotOuterAngle = (float)light->pSpotOuterAngle->FastCos();

		const FVector3 dir = SpotDirection(light, ticFrac);
		spotDirX = dir.X;
		spotDirY = dir.Y;
		spotDirZ = dir.Z;
	}

	float *data = &dld.arrays[i][dld.arrays[i].Reserve(16)];
	data[0] = float(pos.X);
	data[1] = float(pos.Z);
	data[2] = float(pos.Y);
	data[3] = radius;
	data[4] = r;
	data[5] = g;
	data[6] = b;
	data[7] = shadowIndex;
	data[8] = spotDirX;
	data[9] = spotDirY;
	data[10] = spotDirZ;
	data[11] = lightType;
	data[12] = spotInnerAngle;
	data[13] = spotOuterAngle;
	data[14] = 0.0f; // unused
	data[15] = 0.0f; // unused
}
