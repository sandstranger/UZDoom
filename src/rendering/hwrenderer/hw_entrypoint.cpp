/*
** hw_entrypoint.cpp
**
** manages the rendering of the player's view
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

#include "gi.h"
#include "a_dynlight.h"
#include "m_png.h"
#include "doomstat.h"
#include "r_data/r_interpolate.h"
#include "r_utility.h"
#include "d_player.h"
#include "i_time.h"
#include "swrenderer/r_swscene.h"
#include "swrenderer/r_renderer.h"
#include "hw_dynlightdata.h"
#include "hw_clock.h"
#include "flatvertices.h"
#include "v_palette.h"
#include "d_main.h"
#include "g_cvars.h"
#include "v_draw.h"

#include "hw_lightbuffer.h"
#include "hw_bonebuffer.h"
#include "hw_cvars.h"
#include "hwrenderer/data/hw_viewpointbuffer.h"
#include "hwrenderer/scene/hw_fakeflat.h"
#include "hwrenderer/scene/hw_clipper.h"
#include "hwrenderer/scene/hw_portal.h"
#include "selaco.h"
#include "hw_vrmodes.h"
#include "hwrenderer/scene/hw_culling.h"

EXTERN_CVAR(Bool, cl_capfps)
extern bool NoInterpolateView;

static SWSceneDrawer *swdrawer;

void CleanSWDrawer()
{
	if (swdrawer) delete swdrawer;
	swdrawer = nullptr;
}

#include "g_levellocals.h"
#include "a_dynlight.h"
#include "a_lightgroup.h"


// The sectors the main view's scene processed (a subsector of them passed the clipper, the frustum and the occlusion
// culling), set while the shadow map is updated after that scene was made (HWDrawInfo::DrawScene). Not set: there is
// no such scene (the backend updates before it, ShadowMapAfterScene) or it has portals that draw scenes of their own
// (mirrors, line portals, sky boxes, stacked sectors), whose lights are not known yet.
static TArray<uint8_t> shadowSectorSeen;
static bool shadowSectorsKnown;

void HW_SetShadowMapVisibility(HWDrawInfo *di)
{
	shadowSectorsKnown = false;
	if (di == nullptr || !gl_shadowmap_cull) return;
	for (auto portal : di->Portals)
	{
		const int type = portal->GetHWPortalType();
		if (type != HWP_SKY && type != HWP_HORIZON) return;
	}
	auto Level = di->Level;
	shadowSectorSeen.Resize(Level->sectors.Size());
	memset(shadowSectorSeen.Data(), 0, shadowSectorSeen.Size());
	for (unsigned i = 0; i < Level->subsectors.Size() && i < di->ss_renderflags.Size(); i++)
	{
		if (di->ss_renderflags[i] & SSRF_PROCESSED)
		{
			const subsector_t &sub = Level->subsectors[i];
			if (sub.sector) shadowSectorSeen[sub.sector->Index()] = 1;
			if (sub.render_sector) shadowSectorSeen[sub.render_sector->Index()] = 1;
		}
	}
	shadowSectorsKnown = true;
}

// A light reaches a sector the main view's scene processed: its own, one of the sections it touches (flats, the things
// standing on them) or the sector of a side it touches (walls)
static bool LightReachesSeenSector(const FDynamicLight *light)
{
	if (light->Sector && shadowSectorSeen[light->Sector->Index()]) return true;
	for (auto section : light->touchlists.flat_tlist)
	{
		if (section && section->sector && shadowSectorSeen[section->sector->Index()]) return true;
	}
	for (auto side : light->touchlists.wall_tlist)
	{
		if (side && side->sector && shadowSectorSeen[side->sector->Index()]) return true;
	}
	return false;
}

// The lights that get a row of the shadow map: those whose sphere is in the main view's frustum (when there is one) and
// that reach a sector its scene sees (when that is known: gl_shadowmap_cull), the nearest first (IShadowMap::EndLights).
// The others light without shadows (row index 1024): no surface the view draws is lit by a culled one.
void CollectLights(FLevelLocals* Level, double ticFrac, const HWFrustum *frustum, const DVector3 &viewpos)
{
	IShadowMap* sm = &screen->mShadowMap;
	static TArray<FDynamicLight *> candidates;
	candidates.Clear();
	sm->BeginLights();

	for (auto light = Level->lights; light; light = light->next)
	{
		IShadowMap::LightsProcessed++;
		light->mShadowmapIndex = 1024;
		if (!light->IsShadowMapped() || !light->IsActive()) continue;
		float radius = light->GetRadius();
		if (radius <= 0.f) continue;
		// Where the surfaces' light lists have it (AddLightToList): its shadows start at the light. Only Selaco's lights
		// move between the tics; the others' rows would be traced again in every frame for a place they do not light from.
		const DVector3 pos = (g_SelacoMode && light->Sector) ? light->PosRelative(light->Sector->PortalGroup, ticFrac) : light->Pos;
		// (64: room for the eyes' shift in stereo modes)
		if (frustum && !frustum->SphereVisible((float)pos.X, (float)pos.Y, (float)pos.Z, radius + 64.f)) continue;
		if (shadowSectorsKnown && !LightReachesSeenSector(light))
		{
			IShadowMap::LightsCulled++;
			continue;
		}
		candidates.Push(light);
		sm->AddLightCandidate(light, (float)pos.X, (float)pos.Y, (float)pos.Z, radius, (float)(pos - viewpos).LengthSquared());
	}

	sm->EndLights();
	for (unsigned i = 0; i < candidates.Size(); i++)
	{
		int row = sm->CandidateRow(i);
		if (row >= 0) candidates[i]->mShadowmapIndex = row;
	}
}


//-----------------------------------------------------------------------------
//
// Renders one viewpoint in a scene
//
//-----------------------------------------------------------------------------

sector_t* RenderViewpoint(FRenderViewpoint& mainvp, AActor* camera, IntRect* bounds, float fov, float ratio, float fovratio, bool mainview, bool toscreen, bool isSavePic)
{
	auto& RenderState = *screen->RenderState();
	bool shadowMapAfterScene = false;

	R_SetupFrame(mainvp, r_viewwindow, camera);

	if (mainview && (toscreen || isSavePic) && !(camera->Level->flags3 & LEVEL3_NOSHADOWMAP) && camera->Level->HasDynamicLights && gl_light_shadowmap && screen->ShadowMapsSupported())
	{
		// the main view's frustum, as the eyes' scenes will have it (HWDrawInfo::SetupView): only the lights it sees
		// get shadows
		HWFrustum frustum;
		bool iso_ortho = (camera->ViewPos != NULL) && (camera->ViewPos->Flags & VPSF_ORTHOGRAPHIC);
		if (!iso_ortho)
		{
			FRenderViewpoint vp = mainvp;
			vp.SetViewAngle(r_viewwindow);
			float ps = camera->Level->info->pixelstretch;
			VSMatrix view;
			view.loadIdentity();
			view.rotate(vp.HWAngles.Roll.Degrees(), 0.0f, 0.0f, 1.0f);
			view.rotate(vp.HWAngles.Pitch.Degrees(), 1.0f, 0.0f, 0.0f);
			view.rotate(vp.HWAngles.Yaw.Degrees(), 0.0f, 1.0f, 0.0f);
			view.translate((float)vp.Pos.X, (float)-vp.Pos.Z * ps, (float)-vp.Pos.Y);
			view.scale(-1.0f, ps, 1.0f);
			frustum.Setup(VRMode::GetVRMode(mainview && toscreen)->mEyes[0].GetProjection(fov, ratio, fovratio, false), view);
		}
		DVector3 viewpos = mainvp.Pos;
		screen->SetAABBTree(camera->Level->aabbTree);
		screen->mShadowMap.SetCollectLights([=] {	// (the frustum is the closure's copy)
			CollectLights(camera->Level, mainvp.TicFrac, frustum.valid ? &frustum : nullptr, viewpos);
		});
		// GL and GLES update it after the main view's scene was made (HWDrawInfo::DrawScene): only the lights reaching
		// what it sees are traced
		// (stereo eyes see from other places than the first one's scene: frustum only, before the scenes)
		if (screen->ShadowMapAfterScene() && VRMode::GetVRMode(mainview && toscreen)->mEyeCount == 1) shadowMapAfterScene = true;
		else screen->UpdateShadowMap();
	}
	else
	{
		// null all references to the level if we do not need a shadowmap. This will shortcut all internal calculations without further checks.
		screen->SetAABBTree(nullptr);
		screen->mShadowMap.SetCollectLights(nullptr);
	}

	screen->SetLevelMesh(camera->Level->levelMesh);

	// Update the attenuation flag of all light defaults for each viewpoint.
	// This function will only do something if the setting differs.
	FLightDefaults::SetAttenuationForLevel(!!(camera->Level->flags3 & LEVEL3_ATTENUATE));

	// Render (potentially) multiple views for stereo 3d
	// Fixme. The view offsetting should be done with a static table and not require setup of the entire render state for the mode.
	auto vrmode = VRMode::GetVRMode(mainview && toscreen);
	const int eyeCount = vrmode->mEyeCount;
	screen->FirstEye();
	for (int eye_ix = 0; eye_ix < eyeCount; ++eye_ix)
	{
		const auto& eye = vrmode->mEyes[eye_ix];
		screen->SetViewportRects(bounds);

		if (mainview) // Bind the scene frame buffer and turn on draw buffers used by ssao
		{
			bool useSSAO = (gl_ssao != 0);
			screen->SetSceneRenderTarget(useSSAO);
			RenderState.SetPassType(useSSAO ? GBUFFER_PASS : NORMAL_PASS);
			RenderState.EnableDrawBuffers(RenderState.GetPassDrawBufferCount(), true);
		}

		auto di = HWDrawInfo::StartDrawInfo(mainvp.ViewLevel, nullptr, mainvp, nullptr);
		auto& vp = di->Viewpoint;

		// (the first eye's scene updates the shadow map first and clears its target after it)
		di->shadowMapPending = shadowMapAfterScene;
		di->Set3DViewport(RenderState, !shadowMapAfterScene);
		shadowMapAfterScene = false;
		di->SetViewArea();
		auto cm = di->SetFullbrightFlags(mainview ? vp.camera->player : nullptr);
		float flash = 1.f;

		// Only used by the GLES2 renderer
		RenderState.SetSpecialColormap(cm, flash);

		di->Viewpoint.FieldOfView = DAngle::fromDeg(fov);	// Set the real FOV for the current scene (it's not necessarily the same as the global setting in r_viewpoint)

		// Stereo mode specific perspective projection
		float inv_iso_dist = 1.0f;
		bool iso_ortho = (camera->ViewPos != NULL) && (camera->ViewPos->Flags & VPSF_ORTHOGRAPHIC);
		if (iso_ortho && (camera->ViewPos->Offset.Length() > 0)) inv_iso_dist = 1.0/camera->ViewPos->Offset.Length();
		di->VPUniforms.ProjectionMatrix = eye.GetProjection(fov, ratio, fovratio * inv_iso_dist, iso_ortho);
		di->ProjectionMatrix2 = eye.GetProjection(fov, ratio, fovratio, false); // Regular ol' perspective projection matrix

		// Stereo mode specific viewpoint adjustment
		vp.Pos += eye.GetViewShift(vp.HWAngles.Yaw.Degrees());
		di->SetupView(RenderState, vp.Pos.X, vp.Pos.Y, vp.Pos.Z, false, false);

		di->ProcessScene(toscreen, toscreen || isSavePic);

		if (mainview)
		{
			PostProcess.Clock();
			if (toscreen || isSavePic) di->EndDrawScene(mainvp.sector, RenderState); // do not call this for camera textures.

			if (RenderState.GetPassType() == GBUFFER_PASS) // Turn off ssao draw buffers
			{
				RenderState.SetPassType(NORMAL_PASS);
				RenderState.EnableDrawBuffers(1);
			}

			screen->PostProcessScene(false, cm, flash, [&]() { di->DrawEndScene2D(mainvp.sector, RenderState); });
			PostProcess.Unclock();
		}
		// Reset colormap so 2D drawing isn't affected
		RenderState.SetSpecialColormap(CM_DEFAULT, 1);

		di->EndDrawInfo();
		if (eyeCount - eye_ix > 1)
			screen->NextEye(eyeCount);
	}

	return mainvp.sector;
}

void DoWriteSavePic(FileWriter* file, ESSType ssformat, uint8_t* scr, int width, int height, sector_t* viewsector, bool upsidedown)
{
	PalEntry palette[256];
	PalEntry modulateColor;
	auto blend = V_CalcBlend(viewsector, &modulateColor);
	int pixelsize = 1;
	// Apply the screen blend, because the renderer does not provide this.
	if (ssformat == SS_RGB)
	{
		int numbytes = width * height * 3;
		pixelsize = 3;
		if (modulateColor != 0xffffffff)
		{
			float r = modulateColor.r / 255.f;
			float g = modulateColor.g / 255.f;
			float b = modulateColor.b / 255.f;
			for (int i = 0; i < numbytes; i += 3)
			{
				scr[i] = uint8_t(scr[i] * r);
				scr[i + 1] = uint8_t(scr[i + 1] * g);
				scr[i + 2] = uint8_t(scr[i + 2] * b);
			}
		}
		float iblendfac = 1.f - blend.W;
		blend.X *= blend.W;
		blend.Y *= blend.W;
		blend.Z *= blend.W;
		for (int i = 0; i < numbytes; i += 3)
		{
			scr[i] = uint8_t(scr[i] * iblendfac + blend.X);
			scr[i + 1] = uint8_t(scr[i + 1] * iblendfac + blend.Y);
			scr[i + 2] = uint8_t(scr[i + 2] * iblendfac + blend.Z);
		}
	}
	else
	{
		// Apply the screen blend to the palette. The colormap related parts get skipped here because these are already part of the image.
		DoBlending(GPalette.BaseColors, palette, 256, uint8_t(blend.X), uint8_t(blend.Y), uint8_t(blend.Z), uint8_t(blend.W * 255));
	}

	int pitch = width * pixelsize;
	if (upsidedown)
	{
		scr += ((height - 1) * width * pixelsize);
		pitch *= -1;
	}

	M_CreatePNG(file, scr, ssformat == SS_PAL ? palette : nullptr, ssformat, width, height, pitch, vid_gamma);
}

//===========================================================================
//
// Render the view to a savegame picture
//
//===========================================================================

void WriteSavePic(player_t* player, FileWriter* file, int width, int height)
{
	if (!V_IsHardwareRenderer())
	{
		SWRenderer->WriteSavePic(player, file, width, height);
	}
	else
	{
		IntRect bounds;
		bounds.left = 0;
		bounds.top = 0;
		bounds.width = width;
		bounds.height = height;
		auto& RenderState = *screen->RenderState();

		// we must be sure the GPU finished reading from the buffer before we fill it with new data.
		screen->WaitForCommands(false);

		// Switch to render buffers dimensioned for the savepic
		screen->SetSaveBuffers(true);
		screen->ImageTransitionScene(true);

		hw_postprocess.SetTonemapMode(level.info ? level.info->tonemap : ETonemapMode::None);
		hw_ClearFakeFlat();
		screen->mVertexData->Reset();
		RenderState.SetVertexBuffer(screen->mVertexData);
		screen->mLights->Clear();
		screen->mBones->Clear();
		screen->mViewpoints->Clear();

		// This shouldn't overwrite the global viewpoint even for a short time.
		FRenderViewpoint savevp;
		sector_t* viewsector = RenderViewpoint(savevp, players[consoleplayer].camera, &bounds, r_viewpoint.FieldOfView.Degrees(), 1.6f, 1.6f, true, false, true);
		RenderState.EnableStencil(false);
		RenderState.SetNoSoftLightLevel();
		
		TArray<uint8_t> scr(width * height * 3, true);
		screen->CopyScreenToBuffer(width, height, scr.Data());

		DoWriteSavePic(file, SS_RGB, scr.Data(), width, height, viewsector, screen->FlipSavePic());

		// Switch back the screen render buffers
		screen->SetViewportRects(nullptr);
		screen->SetSaveBuffers(false);
	}
}

//===========================================================================
//
// Renders the main view
//
//===========================================================================

static void CheckTimer(FRenderState &state, uint64_t ShaderStartTime)
{
	// if firstFrame is not yet initialized, initialize it to current time
	// if we're going to overflow a float (after ~4.6 hours, or 24 bits), re-init to regain precision
	if ((state.firstFrame == 0) || (screen->FrameTime - state.firstFrame >= 1 << 24) || ShaderStartTime >= state.firstFrame)
		state.firstFrame = screen->FrameTime - 1;
}



//===========================================================================
//
// The canvases that changed. A canvas drawn again with the same untextured commands (fills and lines: no texture,
// shape or stencil, so nothing but these commands decides its pixels) into the hardware texture its last such
// draw went to already has those pixels: not rendered. Mods feed their shaders through 1x1 canvases cleared with a
// CVar's colour every tick (Doom CE: FilterDummyCanvas, LightBoostDummyCanvas, LightRadiusDummyCanvas): three render
// passes a frame, each loading the canvas and a depth buffer, for pixels that did not change. A canvas whose drawing
// uses no stencil gets no depth/stencil buffer (2D never tests depth).
//
//===========================================================================

static bool HW_CanvasDrawIsSolid(const F2DDrawer &drawer, TArray<uint8_t> &out)
{
	out.Clear();
	auto put = [&](const void *data, size_t size)
	{
		const unsigned at = out.Reserve((unsigned)size);
		if (size) memcpy(&out[at], data, size);
	};
	for (const auto &cmd : drawer.mData)
	{
		if (cmd.mTexture != nullptr || cmd.isSpecial != SpecialDrawCommand::NotSpecial || cmd.shape2DBufInfo != nullptr || cmd.stencilOn)
			return false;
		// field by field: the copies of a command leave its padding undefined
		put(&cmd.mType, sizeof(cmd.mType)); put(&cmd.mVertIndex, sizeof(cmd.mVertIndex)); put(&cmd.mVertCount, sizeof(cmd.mVertCount));
		put(&cmd.mIndexIndex, sizeof(cmd.mIndexIndex)); put(&cmd.mIndexCount, sizeof(cmd.mIndexCount));
		put(&cmd.mTranslationId, sizeof(cmd.mTranslationId)); put(cmd.mSpecialColormap, sizeof(cmd.mSpecialColormap));
		put(cmd.mScissor, sizeof(cmd.mScissor)); put(&cmd.mDesaturate, sizeof(cmd.mDesaturate));
		put(&cmd.mRenderStyle.AsDWORD, sizeof(cmd.mRenderStyle.AsDWORD)); put(&cmd.mColor1, sizeof(cmd.mColor1));
		put(&cmd.mDrawMode, sizeof(cmd.mDrawMode)); put(&cmd.mLightLevel, sizeof(cmd.mLightLevel)); put(&cmd.mFlags, sizeof(cmd.mFlags));
		put(&cmd.mScreenFade, sizeof(cmd.mScreenFade)); put(&cmd.useTransform, sizeof(cmd.useTransform));
		if (cmd.useTransform) put(&cmd.transform, sizeof(cmd.transform));
	}
	if (drawer.mVertices.Size()) put(&drawer.mVertices[0], drawer.mVertices.Size() * sizeof(drawer.mVertices[0]));
	if (drawer.mIndices.Size()) put(&drawer.mIndices[0], drawer.mIndices.Size() * sizeof(drawer.mIndices[0]));
	put(&drawer.screenFade, sizeof(drawer.screenFade));
	return true;
}

static bool HW_CanvasDrawUsesStencil(const F2DDrawer &drawer)
{
	for (const auto &cmd : drawer.mData)
		if (cmd.stencilOn || cmd.isSpecial != SpecialDrawCommand::NotSpecial) return true;
	return false;
}

// The draw's first command overwrites every pixel of the canvas: an untextured quad of opaque vertices covering
// it, blended so that an opaque source replaces what is there (Canvas.Clear and ClearScreen), no scissor or
// stencil. What the canvas held is not needed: its pass clears it instead of loading it.
static bool HW_CanvasDrawCoversAll(const F2DDrawer &drawer, int width, int height)
{
	if (drawer.mData.Size() == 0) return false;
	const auto &cmd = drawer.mData[0];
	if (cmd.mTexture != nullptr || cmd.isSpecial != SpecialDrawCommand::NotSpecial || cmd.shape2DBufInfo != nullptr || cmd.stencilOn ||
		cmd.mType != F2DDrawer::DrawTypeTriangles || cmd.mVertCount < 4 || cmd.mIndexCount < 6 || cmd.mFlags != 0 || cmd.mScreenFade != 1.f ||
		cmd.mScissor[0] != 0 || cmd.mScissor[1] != 0 || cmd.mScissor[2] != 0 || cmd.mScissor[3] != 0)
		return false;
	if (!(cmd.mRenderStyle == LegacyRenderStyles[STYLE_Translucent]) && !(cmd.mRenderStyle == LegacyRenderStyles[STYLE_Normal]) &&
		!(cmd.mRenderStyle == LegacyRenderStyles[STYLE_Source]))
		return false;
	if ((unsigned)cmd.mVertIndex + 4 > drawer.mVertices.Size() || (unsigned)cmd.mIndexIndex + 6 > drawer.mIndices.Size()) return false;
	// its first primitive is AddColorOnlyQuad's box (compatible quads merge into one command: several ticks' clears in
	// one frame after a load); what the command draws after it is over a canvas it has overwritten already
	static const int quad[6] = { 0, 1, 2, 1, 3, 2 };
	for (int i = 0; i < 6; i++)
		if (drawer.mIndices[cmd.mIndexIndex + i] != cmd.mVertIndex + quad[i]) return false;
	if (cmd.useTransform && (cmd.transform.Cells[0][1] != 0 || cmd.transform.Cells[1][0] != 0)) return false;	// turned: not a box
	double minx = 1e30, miny = 1e30, maxx = -1e30, maxy = -1e30;
	for (int i = 0; i < 4; i++)
	{
		const auto &v = drawer.mVertices[cmd.mVertIndex + i];
		if (v.color0.a != 255) return false;
		double x = v.x, y = v.y;
		if (cmd.useTransform)
		{
			x = cmd.transform.Cells[0][0] * v.x + cmd.transform.Cells[0][2];
			y = cmd.transform.Cells[1][1] * v.y + cmd.transform.Cells[1][2];
		}
		minx = min(minx, x); maxx = max(maxx, x); miny = min(miny, y); maxy = max(maxy, y);
	}
	return minx <= 0 && miny <= 0 && maxx >= width && maxy >= height;
}

static void HW_UpdateCanvases()
{
	static uint64_t lastMark;
	static TArray<uint8_t> draw;
	for (FCanvas* canvas : AllCanvases)
	{
		if (!canvas->Tex || !canvas->Tex->CheckNeedsUpdate()) continue;

		const bool solid = HW_CanvasDrawIsSolid(canvas->Drawer, draw);
		IHardwareTexture *hw = canvas->Tex->SystemTextures.GetHardwareTexture(0, 0);	// (only looks)
		if (solid && canvas->LastSolidMark != 0 && hw && hw->canvasContentMark == canvas->LastSolidMark &&
			draw.Size() == canvas->LastSolidDraw.Size() && !memcmp(draw.Data(), canvas->LastSolidDraw.Data(), draw.Size()))
		{
			canvas->Drawer.Clear();
			canvas->Tex->SetUpdated(true);
			continue;
		}

		// a draw that overwrites the whole canvas first starts its pass with a clear (RenderTextureView: a texture not
		// written by a view is cleared): Doom CE's cvar canvases, drawn again with several ticks' clears after a load
		if (hw && HW_CanvasDrawCoversAll(canvas->Drawer, canvas->Tex->GetWidth(), canvas->Tex->GetHeight()))
			hw->viewContentWritten = false;

		screen->RenderTextureView(canvas->Tex, [=](IntRect& bounds)
			{
				screen->SetViewportRects(&bounds);
				Draw2D(&canvas->Drawer, *screen->RenderState(), 0, 0, canvas->Tex->GetWidth(), canvas->Tex->GetHeight());
				canvas->Drawer.Clear();
			}, HW_CanvasDrawUsesStencil(canvas->Drawer));
		canvas->Tex->SetUpdated(true);

		hw = canvas->Tex->SystemTextures.GetHardwareTexture(0, 0);
		if (solid && hw)
		{
			hw->canvasContentMark = canvas->LastSolidMark = ++lastMark;
			canvas->LastSolidDraw = draw;
		}
		else
		{
			canvas->LastSolidMark = 0;
			canvas->LastSolidDraw.Clear();
		}
	}
}

sector_t* RenderView(player_t* player)
{
	auto RenderState = screen->RenderState();
	RenderState->SetVertexBuffer(screen->mVertexData);
	screen->mVertexData->Reset();
	hw_postprocess.SetTonemapMode(level.info ? level.info->tonemap : ETonemapMode::None);

	if (level.flags3 & LEVEL3_NOAMBIENTOCCLUSION)
	{
		hw_postprocess.SetNoAmbientOcclusion();
	}

	sector_t* retsec;
	if (!V_IsHardwareRenderer())
	{
		screen->SetActiveRenderTarget();	// only relevant for Vulkan

		if (!swdrawer) swdrawer = new SWSceneDrawer;
		retsec = swdrawer->RenderView(player);
	}
	else
	{
		hw_ClearFakeFlat();

		iter_dlightf = iter_dlight = draw_dlight = draw_dlightf = 0;

		checkBenchActive();

		// reset statistics counters
		ResetProfilingData();

		// Get this before everything else
		if (cl_capfps || r_NoInterpolate) r_viewpoint.TicFrac = 1.;
		else r_viewpoint.TicFrac = I_GetTimeFrac();

		screen->mLights->Clear();
		screen->mBones->Clear();
		screen->mViewpoints->Clear();
		screen->mBoneCacheGeneration++;

		// NoInterpolateView should have no bearing on camera textures, but needs to be preserved for the main view below.
		bool saved_niv = NoInterpolateView;
		NoInterpolateView = false;

		// Shader start time does not need to be handled per level. Just use the one from the camera to render from.
		if (player->camera)
			CheckTimer(*RenderState, player->camera->Level->ShaderStartTime);

		// Draw all lightmaps
		for (auto Level : AllLevels())
		{
			if (Level->MasterLightmaps.size() > 0)
			{
				P_RenderLightGroups(Level);
			}
		}

		HW_UpdateCanvases();

		// prepare all camera textures that have been used in the last frame.
		// This must be done for all levels, not just the primary one!
		for (auto Level : AllLevels())
		{
			Level->canvasTextureInfo.UpdateAll([&](AActor* camera, FCanvasTexture* camtex, double fov)
				{
					screen->RenderTextureView(camtex, [=](IntRect& bounds)
						{
							FRenderViewpoint texvp;
							float ratio = camtex->aspectRatio / Level->info->pixelstretch;
							RenderViewpoint(texvp, camera, &bounds, fov, ratio, ratio, false, false);
						});
					if (camtex->Canvas) camtex->Canvas->LastSolidMark = 0;	// a camera view over the canvas' pixels
				});
		}
		NoInterpolateView = saved_niv;

		// now render the main view
		float fovratio;
		float ratio = r_viewwindow.WidescreenRatio;
		if (r_viewwindow.WidescreenRatio >= 1.3f)
		{
			fovratio = 1.333333f;
		}
		else
		{
			fovratio = ratio;
		}

		screen->ImageTransitionScene(true); // Only relevant for Vulkan.

		retsec = RenderViewpoint(r_viewpoint, player->camera, NULL, r_viewpoint.FieldOfView.Degrees(), ratio, fovratio, true, true);
	}
	All.Unclock();
	return retsec;
}
