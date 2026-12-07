/*
** hw_precache.cpp
**
** Texture precaching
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

#include "c_cvars.h"
#include "filesystem.h"
#include "r_data/r_translate.h"
#include "c_dispatch.h"
#include "r_state.h"
#include "actor.h"
#include "models.h"
#include "skyboxtexture.h"
#include "hw_material.h"
#include "image.h"
#include "v_video.h"
#include "v_font.h"
#include "texturemanager.h"
#include "modelrenderer.h"
#include "hw_models.h"
#include "d_main.h"
#include "selaco.h"
#include "i_time.h"
#include "etc2cache.h"

EXTERN_CVAR(Bool, gl_precache)
EXTERN_CVAR(Bool, gl_precache_level)
EXTERN_CVAR(Bool, gl_precache_actors)
EXTERN_CVAR(Bool, gl_texture_thread)
EXTERN_CVAR(Bool, debug_precache_actor)

//==========================================================================
//
// DFrameBuffer :: PrecacheTexture
//
//==========================================================================

static void PrecacheTexture(FGameTexture *tex, int cache)
{
	if (cache & (FTextureManager::HIT_Wall | FTextureManager::HIT_Flat | FTextureManager::HIT_Sky))
	{
		int scaleflags = 0;
		if (shouldUpscale(tex, UF_Texture)) scaleflags |= CTF_Upscale;

		FMaterial * gltex = FMaterial::ValidateTexture(tex, scaleflags);
		//if (gltex) screen->BackgroundCacheMaterial(gltex, 0);
		//if(gltex && gltex->Source()) Printf("Precaching texture: %s\n", gltex->Source()->GetName().GetChars());
		if (gltex) screen->PrecacheMaterial(gltex, 0);
	}
}

//===========================================================================
//
//
//
//===========================================================================
static void PrecacheList(FMaterial *gltex, SpriteHits& translations)
{
	SpriteHits::Iterator it(translations);
	SpriteHits::Pair* pair;
	//while (it.NextPair(pair)) screen->BackgroundCacheMaterial(gltex, pair->Key);
	while (it.NextPair(pair)) {
		//if (gltex && gltex->Source()) Printf("Precaching sprite tex: %s\n", gltex->Source()->GetName().GetChars());
		//screen->PrecacheMaterial(gltex, pair->Key);
		if(screen->SupportsBackgroundCache()) {
			screen->PrequeueMaterial(gltex, pair->Key);
		} else {
			screen->PrecacheMaterial(gltex, pair->Key);
		}
	}
}

//==========================================================================
//
// DFrameBuffer :: PrecacheSprite
//
//==========================================================================

static void PrecacheSprite(FGameTexture *tex, SpriteHits &hits, uint64_t *materialNS = nullptr, uint64_t *queueNS = nullptr)
{
	int scaleflags = CTF_Expand;
	if (shouldUpscale(tex, UF_Sprite)) scaleflags |= CTF_Upscale;

	const uint64_t t0 = I_nsTime();
	FMaterial * gltex = FMaterial::ValidateTexture(tex, scaleflags);
	const uint64_t t1 = I_nsTime();
	if (gltex) PrecacheList(gltex, hits);
	if (materialNS) *materialNS += t1 - t0;
	if (queueNS) *queueNS += I_nsTime() - t1;

	auto useType = tex->GetUseType();
	if (useType == ETextureType::Any ||
		useType == ETextureType::Sprite ||
		useType == ETextureType::Decal ||
		useType == ETextureType::SkinSprite) {
		//tex->GetSpritePositioning(1);		// @Cockatrice Precalc sprite positioning so we aren't loading images at play time as often
		// TODO: Improve this, since we end up reading the texture from disk multiple times!! Maybe generate the necessary data the first time the image is actually loaded from disk
		// Currently this is noticably increasing load times because of the double-disk reads for texture data
	}
}


// @Cockatrice - Used to unload sprites after texture quality has changed
void hw_unloadQualitySprites() {
	screen->FlushBackground();

	for (int i = 1; i < TexMan.NumTextures(); i++)
	{
		auto gametex = TexMan.GameByIndex(i);
		if (gametex && gametex->isValid() &&
			gametex->GetTexture()->GetImage() && 
			shouldScaleQuality(gametex))
		{
			TArray<FTexture*> layers;
			gametex->GetLayers(layers);

			for (auto layer : layers) {
				if (layer->GetImage() && layer->GetImage()->IsGPUOnly()) {
					layer->CleanHardwareTextures();
				}
			}
		}
	}
}


void hw_unloadTexture(FGameTexture* tex) {
	if (tex && tex->isValid()) {

		if (tex->IsHardwareCacheQueued(0))
		{
			screen->CancelBackgroundCache(tex);
		}

		TArray<FTexture*> layers;
		tex->GetLayers(layers);

		for (auto layer : layers) {
			if (layer->GetImage()) {
				layer->CleanHardwareTextures();
			}
		}

		for (int x = 0; x < 5; x++) {
			FMaterial* mat = tex->GetMaterial(x);
			if (mat) mat->DeleteDescriptors();
		}
	}
}


//==========================================================================
//
// DFrameBuffer :: Precache
//
//==========================================================================

void hw_PrecacheTexture(uint8_t *texhitlist, TMap<PClassActor*, bool> &actorhitlist)
{
	// (Selaco mode: the steps' times and the ETC2 cache's work, printed at the end)
	const uint64_t startNS = I_nsTime();
	uint64_t collectNS = 0, actorsNS = 0, markNS = 0, registerNS = 0, texturesNS = 0, endNS = 0;
	unsigned precachedTextures = 0, precachedSprites = 0, builtModels = 0;
	uint64_t texturePartNS = 0, spriteMaterialNS = 0, spriteQueueNS = 0;
	FImageSource::DecodeAheadStats decodeAheadStats;
	if (g_SelacoMode)
	{
		// (what came before is not this precache's)
		ETC2Cache::TakeStats();
		unsigned c; double m;
		FTexture::TakeTexBufferStats(c, m);
	}
	TMap<FTexture*, bool> allTextures;
	TArray<FTexture*> layers;

	// First collect the potential max. texture set
	for (int i = 1; i < TexMan.NumTextures(); i++)
	{
		auto gametex = TexMan.GameByIndex(i);
		if (gametex && gametex->isValid() &&
			gametex->GetTexture()->GetImage() &&	// only image textures are subject to precaching
			gametex->GetUseType() != ETextureType::FontChar &&	// We do not want to delete font characters here as they are very likely to be needed constantly.
			gametex->GetUseType() < ETextureType::Special)		// Any texture marked as 'special' is also out.
		{
			gametex->GetLayers(layers);
			for (auto layer : layers)
			{
				allTextures.Insert(layer, true);
				layer->CleanPrecacheMarker();
			}
		}

		// Mark the faces of a skybox as used.
		// This isn't done by the main code so it needs to be done here.
		// MBF sky transfers are being checked by the calling code to add HIT_Sky for them.
		if (texhitlist[i] & (FTextureManager::HIT_Sky))
		{
			auto tex = TexMan.GameByIndex(i);
			auto sb = dynamic_cast<FSkyBox*>(tex->GetTexture());
			if (sb)
			{
				for (int i = 0; i < 6; i++)
				{
					if (sb->faces[i])
					{
						int index = sb->faces[i]->GetID().GetIndex();
						texhitlist[index] |= FTextureManager::HIT_Flat;
					}
				}
			}
		}
	}

	collectNS = I_nsTime();
	SpriteHits *spritelist = new SpriteHits[sprites.Size()];
	SpriteHits **spritehitlist = new SpriteHits*[TexMan.NumTextures()];
	TMap<PClassActor*, bool>::Iterator it(actorhitlist);
	TMap<PClassActor*, bool>::Pair *pair;
	uint8_t *modellist = new uint8_t[Models.Size()];
	memset(modellist, 0, Models.Size());
	memset(spritehitlist, 0, sizeof(SpriteHits**) * TexMan.NumTextures());

	// Check all used actors.
	// 1. mark all sprites associated with its states
	// 2. mark all model data and skins associated with its states
	while (it.NextPair(pair))
	{
		PClassActor *cls = pair->Key;
		auto remap = GPalette.TranslationToTable(GetDefaultByType(cls)->Translation.index());
		int gltrans = remap == nullptr ? 0 : remap->Index;

		// @Cockatrice - If the texture thread is enabled, and the sprite has a PRECACHE state, only load frames from that state
		// (Selaco only: the other games precache all states of their actors)
		FState *precacheState = g_SelacoMode ? cls->FindStateByString("precache", true) : nullptr;
		if (!precacheState || !gl_texture_thread || debug_precache_actor) {
			for (unsigned i = 0; i < cls->GetStateCount(); i++)
			{
				auto &state = cls->GetStates()[i];
				spritelist[state.sprite].Insert(gltrans, true);
				FSpriteModelFrame * smf = FindModelFrame(cls, state.sprite, state.Frame, false);
				if (smf != NULL)
				{
					for (int i = 0; i < smf->modelsAmount; i++)
					{
						if (smf->skinIDs[i].isValid())
						{
							texhitlist[smf->skinIDs[i].GetIndex()] |= FTextureManager::HIT_Flat;
						}
						else if (smf->modelIDs[i] != -1)
						{
							Models[smf->modelIDs[i]]->AddSkins(texhitlist, (unsigned)(i * MD3_MAX_SURFACES) < smf->surfaceskinIDs.Size()? &smf->surfaceskinIDs[i * MD3_MAX_SURFACES] : nullptr);
						}
						if (smf->modelIDs[i] != -1)
						{
							modellist[smf->modelIDs[i]] = 1;
						}
					}
				}
			}
		}
	}

	// mark all sprite textures belonging to the marked sprites.
	for (int i = (int)(sprites.Size() - 1); i >= 0; i--)
	{
		if (spritelist[i].CountUsed())
		{
			int j, k;
			for (j = 0; j < sprites[i].numframes; j++)
			{
				const spriteframe_t *frame = &SpriteFrames[sprites[i].spriteframes + j];

				for (k = 0; k < 16; k++)
				{
					FTextureID pic = frame->Texture[k];
					if (pic.isValid())
					{
						spritehitlist[pic.GetIndex()] = &spritelist[i];
					}
				}
			}
		}
	}

	it.Reset();
	while (it.NextPair(pair)) {
		PClassActor *cls = pair->Key;
		auto remap = GPalette.TranslationToTable(GetDefaultByType(cls)->Translation.index());
		int gltrans = remap == nullptr ? 0 : remap->Index;
		FState *precacheState = g_SelacoMode ? cls->FindStateByString("precache", true) : nullptr;	// (Selaco only)

		// Now use the precache state to generate more single-frame hits. 
		// This must be done after collecting full sprite frame lists above so we don't add every single frame of a sprite here
		if (precacheState && gl_texture_thread && !(precacheState->sprite == 0 && precacheState->GetNextState() == nullptr)) {
			if (precacheState->sprite == 0) {
				precacheState = precacheState->GetNextState();
				continue;
			}

			//Printf("%s found precache state: %s\n", cls->GetDisplayName().GetChars(), FState::StaticGetStateName(precacheState, cls).GetChars());
			int failsafeCounter = 0;		// If someone forgot to add a stop; to the Precache state, we don't want to loop endlessly

			while (precacheState && failsafeCounter < 1000) {
				//Printf("   Precaching sprite: %s frame: %d State: %s \n", sprites[precacheState->sprite].name, precacheState->Frame, FState::StaticGetStateName(precacheState, cls).GetChars());

				spritelist[precacheState->sprite].Insert(gltrans, true);

				// Just in case the frame indexes are not verified when building the states...
				if (precacheState->Frame < sprites[precacheState->sprite].numframes) {
					const spriteframe_t *frame = &SpriteFrames[sprites[precacheState->sprite].spriteframes + precacheState->Frame];

					for (int k = 0; k < 16; k++) {
						FTextureID pic = frame->Texture[k];
						if (pic.isValid()) {
							spritehitlist[pic.GetIndex()] = &spritelist[precacheState->sprite];
						}
					}
				}

				// If these are model frames we still want to cache them
				FSpriteModelFrame * smf = FindModelFrame(cls, precacheState->sprite, precacheState->Frame, false);
					//FindModelFrame(cls, precacheState->sprite, precacheState->Frame, false);
				if (smf != NULL)
				{
					for (int i = 0; i < smf->modelsAmount; i++)
					{
						if (smf->skinIDs[i].isValid())
						{
							texhitlist[smf->skinIDs[i].GetIndex()] |= FTextureManager::HIT_Flat;
						}
						else if (smf->modelIDs[i] != -1)
						{
							//Models[smf->modelIDs[i]]->PushSpriteMDLFrame(smf, i);
							Models[smf->modelIDs[i]]->AddSkins(texhitlist, (unsigned)(i* MD3_MAX_SURFACES) < smf->surfaceskinIDs.Size() ? &smf->surfaceskinIDs[i * MD3_MAX_SURFACES] : nullptr);
						}
						if (smf->modelIDs[i] != -1)
						{
							modellist[smf->modelIDs[i]] = 1;
						}
					}
				}

				precacheState = precacheState->GetNextState();
				failsafeCounter++;
			}

			if (failsafeCounter >= 999) {
				Printf(TEXTCOLOR_RED"Pre-Cache error: 1000+ states encountered in %s!\n", cls->GetDisplayName().GetChars());
			}
		}

	}

	
	actorsNS = I_nsTime();
	// delete everything unused before creating any new resources to avoid memory usage peaks.

	// delete unused models
	for (unsigned i = 0; i < Models.Size(); i++)
	{
		if (!modellist[i]) Models[i]->DestroyVertexBuffer();
	}

	TMap<FTexture *, bool> usedTextures, usedSprites;

	screen->StartPrecaching();
	int cnt = TexMan.NumTextures();

	// prepare the textures for precaching. First mark all used layer textures so that we know which ones should not be deleted.
	for (int i = cnt - 1; i >= 0; i--)
	{
		auto tex = TexMan.GameByIndex(i);
		if (tex != nullptr)
		{
			if (texhitlist[i] & (FTextureManager::HIT_Wall | FTextureManager::HIT_Flat | FTextureManager::HIT_Sky))
			{
				int scaleflags = 0;
				if (shouldUpscale(tex, UF_Texture)) scaleflags |= CTF_Upscale;

				FMaterial* mat = FMaterial::ValidateTexture(tex, scaleflags, true);
				if (mat != nullptr)
				{
					for (auto &layer : mat->GetLayerArray())
					{
						if (layer.layerTexture) layer.layerTexture->MarkForPrecache(0, layer.scaleFlags);
					}
				}
			}
			if (spritehitlist[i] != nullptr && (*spritehitlist[i]).CountUsed() > 0)
			{
				int scaleflags = CTF_Expand;
				if (shouldUpscale(tex, UF_Sprite)) scaleflags |= CTF_Upscale;
				if (shouldScaleQuality(tex)) scaleflags |= CTF_ReduceQuality;

				FMaterial *mat = FMaterial::ValidateTexture(tex, true, true);
				if (mat != nullptr)
				{
					SpriteHits::Iterator it(*spritehitlist[i]);
					SpriteHits::Pair* pair;
					while (it.NextPair(pair))
					{
						for (auto& layer : mat->GetLayerArray())
						{
							if (layer.layerTexture) layer.layerTexture->MarkForPrecache(pair->Key, layer.scaleFlags);
						}
					}
				}
			}
		}
	}

	// delete unused hardware textures (i.e. those which didn't get referenced by any material in the cache list.)
	decltype(allTextures)::Iterator ita(allTextures);
	decltype(allTextures)::Pair* paira;
	while (ita.NextPair(paira))
	{
		paira->Key->CleanUnused();
	}

	markNS = I_nsTime();
	if (gl_precache || gl_precache_level)
	{
		cycle_t precache;
		precache.Reset();
		precache.Clock();

		// The images the loop below decodes to upload the textures now (each material layer without a hardware
		// texture, as PrecacheMaterial goes through them), decoded ahead on worker threads in the loop's order. (Before
		// the images are registered: that makes the base layers' hardware textures.)
		{
			TArray<FImageSource *> decodeList;
			for (int i = cnt - 1; i >= 0; i--)
			{
				auto gtex = TexMan.GameByIndex(i);
				if (gtex == nullptr || !(texhitlist[i] & (FTextureManager::HIT_Wall | FTextureManager::HIT_Flat | FTextureManager::HIT_Sky))) continue;
				if (gtex->GetUseType() == ETextureType::SWCanvas) continue;
				int scaleflags = 0;
				if (shouldUpscale(gtex, UF_Texture)) scaleflags |= CTF_Upscale;
				FMaterial *mat = FMaterial::ValidateTexture(gtex, scaleflags);
				if (mat == nullptr || (mat->GetScaleFlags() & CTF_Indexed)) continue;
				for (auto &layer : mat->GetLayerArray())
				{
					auto layerTex = dynamic_cast<FImageTexture *>(layer.layerTexture);
					if (layerTex == nullptr || layerTex->GetNoRemap0() || layerTex->isHardwareCanvas()) continue;
					if (layerTex->HasHardwareTexture(0, layer.scaleFlags)) continue;	// (uploaded before)
					if (screen->UploadsBySource(layerTex, 0, layer.scaleFlags, gtex->GetNoMipmaps())) continue;	// (its ETC2 chain by source)
					decodeList.Push(layerTex->GetImage());
				}
			}
			FImageSource::BeginDecodeAhead(decodeList);
		}

		FImageSource::BeginPrecaching();

		// cache all used images
		for (int i = cnt - 1; i >= 0; i--)
		{
			auto gtex = TexMan.GameByIndex(i);
			auto tex = gtex->GetTexture();
			if (tex != nullptr && tex->GetImage() != nullptr)
			{
				if (texhitlist[i] & (FTextureManager::HIT_Wall | FTextureManager::HIT_Flat | FTextureManager::HIT_Sky))
				{
					int flags = shouldUpscale(gtex, UF_Texture);
					if (tex->GetImage() && tex->GetHardwareTexture(0, flags) == nullptr)
					{
						FImageSource::RegisterForPrecache(tex->GetImage(), V_IsTrueColor());
					}
				}

				// Only register untranslated sprite images. Translated ones are very unlikely to require data that can be reused so they can just be created on demand.
				if (spritehitlist[i] != nullptr && (*spritehitlist[i]).CheckKey(0))
				{
					FImageSource::RegisterForPrecache(tex->GetImage(), V_IsTrueColor());
				}
			}
		}

		registerNS = I_nsTime();
		// cache all used textures
		for (int i = cnt - 1; i >= 0; i--)
		{
			auto gtex = TexMan.GameByIndex(i);
			if (gtex != nullptr)
			{
				const uint64_t t0 = I_nsTime();
				PrecacheTexture(gtex, texhitlist[i]);
				texturePartNS += I_nsTime() - t0;
				if (texhitlist[i] & (FTextureManager::HIT_Wall | FTextureManager::HIT_Flat | FTextureManager::HIT_Sky)) precachedTextures++;
				if (spritehitlist[i] != nullptr && (*spritehitlist[i]).CountUsed() > 0)
				{
					PrecacheSprite(gtex, *spritehitlist[i], &spriteMaterialNS, &spriteQueueNS);
					precachedSprites++;
				}
			}
		}

		texturesNS = I_nsTime();
		decodeAheadStats = FImageSource::EndDecodeAhead();
		FImageSource::EndPrecaching();
		endNS = I_nsTime();
		

		// cache all used models
		FModelRenderer* renderer = new FHWModelRenderer(nullptr, *screen->RenderState(), -1);
		for (unsigned i = 0; i < Models.Size(); i++)
		{
			if (modellist[i])
			{
				Models[i]->BuildVertexBuffer(renderer);
				builtModels++;
			}
		}
		delete renderer;

		precache.Unclock();
		DPrintf(DMSG_NOTIFY, "Textures precached in %.3f ms\n", precache.TimeMS());
	}

	delete[] spritehitlist;
	delete[] spritelist;
	delete[] modellist;

	if (g_SelacoMode)
	{
		const uint64_t doneNS = I_nsTime();
		auto ms = [](uint64_t from, uint64_t to) { return from != 0 && to >= from ? (to - from) / 1e6 : 0.; };
		Printf("  texture precache: all textures listed %.0f ms, actors %.0f ms, marked and unused freed %.0f ms, images registered %.0f ms, "
			"%u textures and %u sprites %.0f ms, precache end %.0f ms, %u models %.0f ms\n",
			ms(startNS, collectNS), ms(collectNS, actorsNS), ms(actorsNS, markNS), ms(markNS, registerNS),
			precachedTextures, precachedSprites, ms(registerNS, texturesNS), ms(texturesNS, endNS), builtModels, ms(endNS != 0 ? endNS : markNS, doneNS));
		unsigned decoded = 0;
		double decodedMs = 0;
		FTexture::TakeTexBufferStats(decoded, decodedMs);
		Printf("  texture precache: the textures %.0f ms, the sprites' materials %.0f ms and queueing %.0f ms (%s), %u images decoded for the GPU %.0f ms\n",
			texturePartNS / 1e6, spriteMaterialNS / 1e6, spriteQueueNS / 1e6,
			screen->SupportsBackgroundCache() ? "queued for the texture thread" : "uploaded now", decoded, decodedMs);
		const auto &da = decodeAheadStats;
		Printf("  texture precache: %u images decoded ahead on %u threads (%u listed) %.0f ms of decoding, %u taken, "
			"%u waited for %.0f ms\n", da.decoded, da.threads, da.listed, da.decodeMs, da.taken, da.waited, da.waitMs);
		const ETC2Cache::Stats st = ETC2Cache::TakeStats();
		Printf("  ETC2 cache: %u from RAM, %u from disk (%.1f MB) and %u missed %.0f ms, %.1f MB hashed %.0f ms, %u transcoded %.0f ms, "
			"cache folder walked (%u files) %.0f ms; by source %u taken, %u not, %u recorded\n",
			st.ramHits, st.diskHits, st.readBytes / 1048576.0, st.misses, st.readMs, st.hashBytes / 1048576.0, st.hashMs,
			st.transcodes, st.transcodeMs, st.folderFiles, st.folderMs, st.sourceHits, st.sourceMisses, st.sourcePuts);
	}
}
