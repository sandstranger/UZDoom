/*
** gl_framebuffer.cpp
**
** Implementation of non-hardware specific parts of the OpenGL frame buffer
**
**---------------------------------------------------------------------------
**
** Copyright 2010-2020 Christoph Oelckers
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

#ifdef WIN32
// (Selaco: the auxiliary context accessors of win32glvideo.h, included below, need the Windows types)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#endif

#include "gl_system.h"
#include "v_video.h"
#include "m_png.h"

#include "i_time.h"

#include "gl_interface.h"
#include "gl_framebuffer.h"
#include "gl_renderer.h"
#include "gl_renderbuffers.h"
#include "gl_samplers.h"
#include "hw_clock.h"
#include "hw_vrmodes.h"
#include "hw_skydome.h"
#include "hw_viewpointbuffer.h"
#include "hw_lightbuffer.h"
#include "hw_bonebuffer.h"
#include "gl_shaderprogram.h"
#include "gl_debug.h"
#include "r_videoscale.h"
#include "gl_buffers.h"
#include "gl_postprocessstate.h"
#include "v_draw.h"
#include "printf.h"
#include "gl_hwtexture.h"
#include "model.h"

#include "flatvertices.h"
#include "hw_cvars.h"
#include "bctranscode.h"
#include "hw_batching.h"
#include "hw_passtrace.h"
#include "gl_shader.h"
#include "hw_shadowmap_texpath.h"
#include "hwrenderer/postprocessing/hw_postprocess_cvars.h"
#ifdef __ANDROID__
#include <malloc.h>
#include <unistd.h>
#include <cstdio>
#include <cstring>
#endif
#include "hw_programcache.h"
#include "gl_renderbuffers.h"

#include "filesystem.h"
#include "c_dispatch.h"
#include "selaco.h"

EXTERN_CVAR (Bool, vid_vsync)
EXTERN_CVAR(Int, gl_tonemap)
EXTERN_CVAR(Bool, cl_capfps)
EXTERN_CVAR(Int, gl_pipeline_depth)
EXTERN_CVAR(Bool, gl_texture_thread)
EXTERN_CVAR(Int, gl_max_transfer_threads)
EXTERN_CVAR(Int, gl_background_flush_count)
EXTERN_CVAR(Bool, gl_texture_thread_upload)

void gl_LoadExtensions();
void gl_PrintStartupLog();

extern bool vid_hdr_active;


#ifdef WIN32
#include "hardware.h"
#include "win32glvideo.h"
#define gl_createAUXContext() static_cast<Win32GLVideo*>(Video)->createAuxContext()
#define gl_setAUXContext(a) static_cast<Win32GLVideo*>(Video)->setAuxContext(a)
#define gl_setMainContext() static_cast<Win32GLVideo*>(Video)->setMainContext()
#define gl_numAUXContexts() static_cast<Win32GLVideo*>(Video)->numAuxContexts()
#define gl_setNULLContext() static_cast<Win32GLVideo*>(Video)->setNULLContext()
#define gl_auxContextsSupported() (true)
#endif

#ifdef __POSIX_SDL_GL_SYSFB_H__
#include "hardware.h"
#define gl_createAUXContext() static_cast<OpenGLFrameBuffer*>(screen)->createAuxContext()
#define gl_setAUXContext(a) static_cast<OpenGLFrameBuffer*>(screen)->setAuxContext(a)
#define gl_setMainContext() static_cast<OpenGLFrameBuffer*>(screen)->setMainContext()
#define gl_numAUXContexts() static_cast<OpenGLFrameBuffer*>(screen)->numAuxContexts()
#define gl_setNULLContext() static_cast<OpenGLFrameBuffer*>(screen)->setNULLContext()
// (GLX only: with EGL - Android, Wayland, the offscreen driver - the window surface cannot be current in two threads)
#define gl_auxContextsSupported() (SDL_GetCurrentVideoDriver() != nullptr && strcmp(SDL_GetCurrentVideoDriver(), "x11") == 0)
#endif

#ifndef gl_setNULLContext
// Platforms without auxiliary contexts (e.g. the Cocoa backend): the texture threads only read from disk
#define gl_createAUXContext() (-1)
#define gl_setAUXContext(a) (false)
#define gl_setMainContext() (true)
#define gl_numAUXContexts() (0)
#define gl_setNULLContext() ((void)0)
#define gl_auxContextsSupported() (false)
#endif


ADD_STAT(glloader)
{
	static int maxQueue = 0, maxSecondaryQueue = 0, queue, secQueue, total, collisions, outSize, models, errors;
	static double minLoad = 0, maxLoad = 0, avgLoad = 0;
	static double minFG = 0, maxFG = 0, avgFG = 0;

	auto sc = dynamic_cast<OpenGLRenderer::OpenGLFrameBuffer*>(screen);

	if (sc) {
		if (!sc->SupportsBackgroundCache()) {
			return FString("OpenGL Texture Thread Disabled");
		}
		sc->GetBGQueueSize(queue, secQueue, collisions, maxQueue, maxSecondaryQueue, total, outSize, models, errors);
		sc->GetBGStats(minLoad, maxLoad, avgLoad);
		sc->GetBGStats2(minFG, maxFG, avgFG);

		FString out;
		out.AppendFormat(
			"[%d Threads] Queued: %3.3d - %3.3d Out: %3.3d  Col: %d  Err: %d\nMax: %3.3d Max Sec: %3.3d Tot: %d\n"
			"Models: %d\n"
			"Min: %.3fms  FG: %.3fms\n"
			"Max: %.3fms  FG: %.3fms\n"
			"Avg: %.3fms  FG: %.3fms\n",
			sc->GetNumThreads(), queue, secQueue, outSize, collisions, errors, maxQueue, maxSecondaryQueue, total, models, minLoad, minFG, maxLoad, maxFG, avgLoad, avgFG
		);
		return out;
	}

	return "No OpenGL Device";
}

CCMD(gl_rstbgstats) {
	auto sc = dynamic_cast<OpenGLRenderer::OpenGLFrameBuffer*>(screen);
	if (sc) sc->ResetBGStats();
}


namespace OpenGLRenderer
{
	// Dynamic light shadow maps without storage buffers (hw_shadowmap_texpath.h): OpenGL ES 3.2, desktop GL without
	// GL 4.3 storage buffers, or gl_shadowmap_textures.
CVAR(Bool, gl_shadowmap_textures, false, CVAR_ARCHIVE | CVAR_GLOBALCONFIG | CVAR_NOINITCALL)

	static HWShadowMapTexPath shadowTexPath;
	// [1]: the dirty rows in one instanced draw (RowsVertexShader), [0]: a scissored screen quad per run of rows
	static FShaderProgram *shadowTexShader[2] = { nullptr, nullptr };
	static GLint shadowTexQualityLoc[2] = { -1, -1 }, shadowTexNodesLoc[2] = { -1, -1 };

	FGLRenderer *GLRenderer;

// @Cockatrice - Background Loader Stuff ===========================================
// =================================================================================
void GlTexLoadThread::bgproc() {
	if (auxContext >= 0) {
		auxContext = gl_createAUXContext();
		if (auxContext == -1 || !gl_setAUXContext(auxContext)) {
			startup.store(-1);
		}
		else {
			startup.store(1);
		}
	}
	else {
		startup.store(1);
	}
	ResourceLoader2::bgproc();
	if (auxContext >= 0) gl_setNULLContext();
}

void GlTexLoadThread::prepareLoad() {
	//gl_setAUXContext(auxContext);
}

bool GlTexLoadThread::loadResource(GlTexLoadIn & input, GlTexLoadOut & output) {
	FImageLoadParams* params = input.params;

	output.conversion = params->conversion;
	output.imgSource = input.imgSource;
	output.translation = params->translation;
	output.tex = input.tex;
	output.spi.generateSpi = input.spi.generateSpi;
	output.spi.notrimming = input.spi.notrimming;
	output.spi.shouldExpand = input.spi.shouldExpand;
	output.gtex = input.gtex;
	output.mipLevels = -1;
	output.texUnit = input.texUnit;
	output.flags = input.flags;
	output.error = GL_TEXLOAD_ERR_NONE;
	output.lump = params->lump;
	output.uploadFence = NULL;

	auto* src = input.imgSource;
	FBitmap pixels;

	const bool uploadPossible = auxContext >= 0;
	const bool allowMips = input.flags.AllowMips;
	const bool indexed = false;	// TODO: Determine this properly
	bool mipmap = !indexed && allowMips;
	const bool gpu = src->IsGPUOnly();
	const int exx = input.spi.shouldExpand && !gpu;
	const int srcWidth = src->GetWidth();
	const int srcHeight = src->GetHeight();
	const int buffWidth = src->GetWidth() + 2 * exx;
	const int buffHeight = src->GetHeight() + 2 * exx;
	unsigned char* pixelData = nullptr;
	size_t pixelDataSize = 0;
	int uploadWidth = buffWidth, uploadHeight = buffHeight;	// (a compressed image without its levels left out)
	
	// TODO: Add memory checks

	// For testing, introduce an artificial delay
	// TODO: Comment out for production
	//std::this_thread::sleep_for(std::chrono::milliseconds(50));

	if (exx && !gpu) {
		pixelDataSize = 4u * (size_t)buffWidth * (size_t)buffHeight;
		pixelData = (unsigned char*)malloc(pixelDataSize);
		memset(pixelData, 0, pixelDataSize);
		
		FBitmap pixels(pixelData, buffWidth * 4, buffWidth, buffHeight);

		// This is incredibly wasteful, but necessary for now since we can't read the bitmap with an offset into a larger buffer
		// Read into a buffer and blit 
		FBitmap srcBitmap;
		srcBitmap.Create(srcWidth, srcHeight);
		output.flags.OutputIsTranslucent = src->ReadPixels(params, &srcBitmap);
		pixels.Blit(exx, exx, srcBitmap);

		// If we need sprite positioning info, generate it here and assign it in the main thread later
		if (input.spi.generateSpi) {
			FGameTexture::GenerateInitialSpriteData(output.spi.info, &srcBitmap, input.spi.shouldExpand, input.spi.notrimming);
		}

		output.totalDataSize = pixelDataSize;
	}
	else {
		if (gpu) {
			int numMipLevels;
			FileReader reader;
			
			try { reader = fileSystem.OpenFileReader(params->lump, FileSys::EReaderType::READER_NEW, FileSys::EReaderType::READERFLAG_SEEKABLE); }
			catch (std::exception &e) {
				output.error = GL_TEXLOAD_ERR_FILE;
				return true;
			}

			// Verify file reader
			if (!reader.isOpen() || reader.GetLength() <= 0) {
				output.error = GL_TEXLOAD_ERR_FILE;
				return true;
			}

			output.flags.OutputIsTranslucent = src->ReadCompressedPixels(&reader, &pixelData, output.totalDataSize, pixelDataSize, numMipLevels);
			output.mipLevels = numMipLevels;
			reader.Close();

			// Verify pixel data
			if (pixelData == nullptr) {
				output.error = GL_TEXLOAD_ERR_FORMAT;
				return true;
			}

			// Without an upload context the main thread uploads: a transcode the GPU needs is done here
			// (the upload functions do it otherwise)
			output.glFormat = src->getGLFormat();
			if (!uploadPossible)
			{
				// The levels left out (gl_texture_quality, gl_texture_maxsize) go before the transcode: the main
				// thread uploads the rest as it is
				unsigned char *chain = pixelData;
				size_t chainSize = output.totalDataSize;
				if (SkipCompressedLevels(chain, chainSize, uploadWidth, uploadHeight, numMipLevels, output.glFormat,
					hw_TextureSkipLevels(uploadWidth, uploadHeight, numMipLevels, input.flags.AllowQualityReduction, mipmap)) > 0)
				{
					memmove(pixelData, chain, chainSize);
					output.totalDataSize = chainSize;
					pixelDataSize = std::min(chainSize, BCT_LevelSize(output.glFormat, uploadWidth, uploadHeight));
					output.mipLevels = numMipLevels;
				}
				// The ASTC transcode (a chain of its own sizes) takes the BC data's place, the main thread uploads it as
				// it is; the world's footprint for a mipmapped texture
				std::vector<uint8_t> astcChain;
				unsigned char *upload = pixelData;
				size_t uploadSize = output.totalDataSize;
				const int uploadFormat = PrepareCompressedUpload(upload, uploadSize, uploadWidth, uploadHeight, numMipLevels,
					output.glFormat, mipmap && numMipLevels > 1, astcChain);
				if (uploadFormat != output.glFormat)
				{
					unsigned char *astcData = (unsigned char*)malloc(uploadSize);
					if (astcData != nullptr)
					{
						memcpy(astcData, upload, uploadSize);
						free(pixelData);
						pixelData = astcData;
						output.totalDataSize = uploadSize;
						pixelDataSize = BCT_LevelSize(uploadFormat, uploadWidth, uploadHeight);
						output.mipLevels = numMipLevels;
						output.glFormat = uploadFormat;
					}
				}
			}

			if (uploadPossible) {
				if (output.tex->BackgroundCreateCompressedTexture(&output.uploadFence, pixelData, (uint32_t)pixelDataSize, (uint32_t)output.totalDataSize, buffWidth, buffHeight, src->getGLFormat(), input.texUnit, numMipLevels, "GlTexLoadThread::loadResource(Compressed)", !allowMips, input.flags.AllowQualityReduction) <= 0) {
					output.error = GL_TEXLOAD_ERR_UPLOAD;
					return true;
				}
			}

			if (input.spi.generateSpi) {
				FGameTexture::GenerateEmptySpriteData(output.spi.info, buffWidth, buffHeight);
			}
		}
		else {
			pixelDataSize = 4u * (size_t)buffWidth * (size_t)buffHeight;
			pixelData = (unsigned char*)malloc(pixelDataSize);
			memset(pixelData, 0, pixelDataSize);

			FBitmap pixels(pixelData, buffWidth * 4, buffWidth, buffHeight);

			output.flags.OutputIsTranslucent = src->ReadPixels(params, &pixels);
			output.totalDataSize = pixelDataSize;

			if (input.spi.generateSpi) {
				FGameTexture::GenerateInitialSpriteData(output.spi.info, &pixels, input.spi.shouldExpand, input.spi.notrimming);
			}
		}
	}

	delete input.params;

	output.pixelsSize = pixelDataSize;
	output.pixelW = uploadWidth;
	output.pixelH = uploadHeight;
	output.flags.CreateMips = mipmap && allowMips;

	if (!uploadPossible) {
		output.flags.CreateMips = mipmap;
		output.pixels = pixelData;
	}
	else {
		output.flags.CreateMips = mipmap;
		output.pixels = nullptr;

		if (!gpu) {
			if (output.tex->BackgroundCreateTexture(&output.uploadFence, pixelData, buffWidth, buffHeight, input.texUnit, mipmap, indexed, "GlTexLoadThread::loadResource()", !allowMips) <= 0) {
				output.error = GL_TEXLOAD_ERR_UPLOAD;
			}
		}

		free(pixelData);
	}

	
	// TODO: Mark failed images as unloadable so they don't keep coming back to the queue
	return true;
}


bool GLModelLoadThread::loadResource(GLModelLoadIn& input, GLModelLoadOut& output) {
	FileReader reader = fileSystem.OpenFileReader(input.lump, FileSys::EReaderType::READER_NEW, 0);
	output.data = reader.Read();
	reader.Close();

	output.lump = input.lump;
	output.model = input.model;

	return true;
}



// @Cockatrice - Background loader management =======================================
// ==================================================================================
void OpenGLFrameBuffer::GetBGQueueSize(int& current, int &secCurrent, int& collisions, int& max, int& maxSec, int& total, int &outSize, int &models, int &errs) {
	max = maxSec = total = 0;
	current = primaryTexQueue.size();
	secCurrent = secondaryTexQueue.size();
	max = statMaxQueued;
	maxSec = statMaxQueuedSecondary;
	collisions = statCollisions;
	outSize = outputTexQueue.size();
	models = statModelsLoaded;
	errs = statErrors;

	for (auto& tfr : bgTransferThreads) {
		total += tfr->statTotalLoaded();
	}
}

void OpenGLFrameBuffer::GetBGStats(double& min, double& max, double& avg) {
	min = 99999998;
	max = avg = 0;

	for (auto& tfr : bgTransferThreads) {
		min = std::min(tfr->statMinLoadTime(), min);
		max = std::max(tfr->statMaxLoadTime(), max);
		avg += tfr->statAvgLoadTime();
	}

	avg /= (double)bgTransferThreads.size();
}

void OpenGLFrameBuffer::GetBGStats2(double& min, double& max, double& avg) {
	min = 99999998;
	max = avg = 0;

	min = fgMin;
	max = fgMax;
	avg = fgTotalTime / fgTotalCount;
}

void OpenGLFrameBuffer::ResetBGStats() {
	statMaxQueued = statMaxQueuedSecondary = 0;
	for (auto& tfr : bgTransferThreads) tfr->resetStats();
	statCollisions = 0;
	fgTotalTime = fgTotalCount = fgMin = fgMax = 0;
	statModelsLoaded = 0;
	statErrors = 0;
}

void OpenGLFrameBuffer::PrequeueMaterial(FMaterial * mat, int translation)
{
	BackgroundCacheMaterial(mat, FTranslationID::fromInt(translation), true, true);
}


bool OpenGLFrameBuffer::BackgroundLoadModel(FModel* model) {
	if (!model || model->GetLoadState() == FModel::READY || model->GetLumpNum() <= 0)
		return false;
	if (model->GetLoadState() == FModel::LOADING)
		return true;

	model->SetLoadState(FModel::LOADING);

	GLModelLoadIn modelLoad;
	modelLoad.model = model;
	modelLoad.lump = model->GetLumpNum();
	modelInQueue.queue(modelLoad);

	return true;
}



// @Cockatrice - This will cancel any current queued instance of the specified texture
// This will cancel ALL instances of the texture being loaded if there are more than one
// This will cancel all layers of a material if it exists, but will not unload anything
// Will potentially block until the current threads have completed loading, so use this with care!
void OpenGLFrameBuffer::CancelBackgroundCache(FGameTexture* tex) {
	if (!tex || !tex->isValid()) return;

	bool iPaused = !BackgroundCachePaused();
	if (iPaused) PauseBackgroundCache(true);

	// Wait on the tex threads
	for (auto& t : bgTransferThreads) {
		t->waitForRun();
	}

	// Remove the texture from primary and secondary queues
	// This probably needs a faster method than repeatedly dequeing
	GlTexLoadIn in;
	while (secondaryTexQueue.dequeueSearch(in, tex,
		[](void* a, GlTexLoadIn& b)
		{ return (FGameTexture*)a == b.gtex; })) {

		if (in.tex != nullptr) {
			in.tex->SetHardwareState(IHardwareTexture::HardwareState::NONE, 0);
		}
	}

	while (primaryTexQueue.dequeueSearch(in, tex,
		[](void* a, GlTexLoadIn& b)
		{ return (FGameTexture*)a == b.gtex; })) {

		if (in.tex != nullptr) {
			in.tex->SetHardwareState(IHardwareTexture::HardwareState::NONE, 0);
		}
	}

	// Search queued patches
	QueuedPatch qp;
	while (patchQueue.dequeueSearch(qp, tex,
		[](void* a, QueuedPatch& b)
		{ return (FGameTexture*)a == b.tex; })) {

		// Check for a hardware texture and set state correctly
		// There probably ISN'T a material or hardware textures yet, which is why this tex was in the queued patches to begin with!
		FMaterial* mat = FMaterial::ValidateTexture(tex, qp.scaleFlags, false);
		if (mat != nullptr) {
			const int numLayers = mat->NumLayers();
			for (int i = 0; i < numLayers; i++) {
				MaterialLayerInfo* layer;
				auto hwtex = static_cast<FHardwareTexture*>(mat->GetLayer(i, qp.translation.index(), &layer));
				if (hwtex->GetState(i) != IHardwareTexture::HardwareState::READY) {
					hwtex->SetHardwareState(IHardwareTexture::HardwareState::NONE, i);
				}
			}
		}
	}

	// Finalize any matching textures in the loaded queue
	UpdateBackgroundCache(true);

	if (iPaused) ResumeBackgroundCache();
}


// @Cockatrice - Cache a texture material, intended for use outside of the main thread
bool OpenGLFrameBuffer::BackgroundCacheTextureMaterial(FGameTexture* tex, FTranslationID translation, int scaleFlags, bool makeSPI) {
	if (!tex || !tex->isValid() || tex->GetID().GetIndex() == 0) return false;

	QueuedPatch qp = {
		tex, translation, scaleFlags, makeSPI
	};

	patchQueue.queue(qp);

	return true;
}


// @Cockatrice - Submit each texture in the material to the background loader
// Call from main thread only!
bool OpenGLFrameBuffer::BackgroundCacheMaterial(FMaterial* mat, FTranslationID translation, bool makeSPI, bool secondary) {
	if (mat->Source()->GetUseType() == ETextureType::SWCanvas) return false;

	MaterialLayerInfo* layer;

	auto systex = static_cast<FHardwareTexture*>(mat->GetLayer(0, translation.index(), &layer));
	auto remap = !translation.isvalid() || IsLuminosityTranslation(translation) ? nullptr : GPalette.TranslationToTable(translation);
	if (remap && remap->Inactive) remap = nullptr;

	// Submit each layer to the background loader
	int lump = layer->layerTexture->GetSourceLump();
	bool lumpExists = fileSystem.FileLength(lump) >= 0;
	FImageLoadParams* params = nullptr;
	GlTexLoadSpi spi = {};
	bool shouldExpand = mat->sourcetex->ShouldExpandSprite() && (layer->scaleFlags & CTF_Expand);
	//bool allowMipmaps = !mat->sourcetex->GetNoMipmaps();
	GLTexLoadField flags = {0};

	flags.AllowMips = !mat->sourcetex->GetNoMipmaps();;
	flags.AllowQualityReduction = (layer->scaleFlags & CTF_ReduceQuality);

	// If the texture is already submitted to the cache, find it and move it to the normal queue to reprioritize it
	if (lumpExists && !secondary && systex->GetState(0) == IHardwareTexture::HardwareState::CACHING) {
		GlTexLoadIn in;
		if (secondaryTexQueue.dequeueSearch(in, systex,
			[](void* a, GlTexLoadIn& b)
		{ return (FHardwareTexture*)a == b.tex; })) {
			systex->SetHardwareState(IHardwareTexture::HardwareState::LOADING, 0);
			primaryTexQueue.queue(in);
			return true;
		}
	}
	else if (lumpExists && systex->GetState(0) == IHardwareTexture::HardwareState::NONE) {
		if(systex->GetTextureHandle() != 0) {
			// We already have a texture handle, keep it
			systex->SetHardwareState(IHardwareTexture::HardwareState::READY, 0);
		} else {
			systex->SetHardwareState(secondary ? IHardwareTexture::HardwareState::CACHING : IHardwareTexture::HardwareState::LOADING, 0);
			
			FImageTexture* fLayerTexture = dynamic_cast<FImageTexture*>(layer->layerTexture);
			params = layer->layerTexture->GetImage()->NewLoaderParams(
				fLayerTexture ? (fLayerTexture->GetNoRemap0() ? FImageSource::noremap0 : FImageSource::normal) : FImageSource::normal,
				translation.index(),
				remap
			);

			if (params != nullptr) {
				// Only generate SPI if it's not already there
				spi.generateSpi = makeSPI && !mat->sourcetex->HasSpritePositioning();
				spi.notrimming = mat->sourcetex->GetNoTrimming();
				spi.shouldExpand = shouldExpand;

				GlTexLoadIn in = {
					layer->layerTexture->GetImage(),
					params,
					spi,
					systex,
					mat->sourcetex,
					0,
					flags
				};

				if (secondary) secondaryTexQueue.queue(in);
				else primaryTexQueue.queue(in);
			}
			else {
				systex->SetHardwareState(IHardwareTexture::HardwareState::READY, 0); // TODO: Set state to a special "unloadable" state
				return false;
			}
		}
	}


	const int numLayers = mat->NumLayers();
	for (int i = 1; i < numLayers; i++)
	{
		assert(layer->layerTexture);

		FImageLoadParams* params = nullptr;
		auto syslayer = static_cast<FHardwareTexture*>(mat->GetLayer(i, 0, &layer));
		lump = layer->layerTexture->GetSourceLump();
		bool lumpExists = fileSystem.FileLength(lump) >= 0;

		if (lump == 0) {
			// Unloadable
			syslayer->SetHardwareState(IHardwareTexture::HardwareState::READY, i);
			continue;
		}

		if (lumpExists && !secondary && syslayer->GetState(i) == IHardwareTexture::HardwareState::CACHING) {
			GlTexLoadIn in;
			if (secondaryTexQueue.dequeueSearch(in, syslayer,
				[](void* a, GlTexLoadIn& b)
			{ return (FHardwareTexture*)a == b.tex; })) {
				syslayer->SetHardwareState(IHardwareTexture::HardwareState::LOADING, i);
				primaryTexQueue.queue(in);
				return true;
			}
		}
		else if (lumpExists && syslayer->GetState(i) == IHardwareTexture::HardwareState::NONE) {
			if(syslayer->GetTextureHandle() != 0) {
				// We already have a texture handle, keep it
				syslayer->SetHardwareState(IHardwareTexture::HardwareState::READY, i);
				continue;
			}

			syslayer->SetHardwareState(secondary ? IHardwareTexture::HardwareState::CACHING : IHardwareTexture::HardwareState::LOADING, i);

			FImageTexture* fLayerTexture = dynamic_cast<FImageTexture*>(layer->layerTexture);
			params = layer->layerTexture->GetImage()->NewLoaderParams(
				fLayerTexture ? (fLayerTexture->GetNoRemap0() ? FImageSource::noremap0 : FImageSource::normal) : FImageSource::normal,
				0, // translation
				nullptr// remap
			);

			if (params != nullptr) {
				GlTexLoadIn in = {
					layer->layerTexture->GetImage(),
					params,
					{
						false, shouldExpand, true
					},
					syslayer,
					nullptr,
					i,
					flags
				};

				if (secondary) secondaryTexQueue.queue(in);
				else primaryTexQueue.queue(in);
			}
			else {
				syslayer->SetHardwareState(IHardwareTexture::HardwareState::READY, i); // TODO: Set state to a special "unloadable" state
			}
		}
	}

	statMaxQueued = max(statMaxQueued, primaryTexQueue.size());
	statMaxQueuedSecondary = max(statMaxQueuedSecondary, secondaryTexQueue.size());

	return true;
}


void OpenGLFrameBuffer::StopBackgroundCache() {
	primaryTexQueue.clear();
	secondaryTexQueue.clear();
	patchQueue.clear();
	modelInQueue.clear();

	for (auto& tfr : bgTransferThreads) {
		tfr->stop();
	}

	modelThread->stop();
	modelOutQueue.clear();
	outputTexQueue.clear();
}


void OpenGLFrameBuffer::FlushBackground() {
	if (!SupportsBackgroundCache()) return;	// no transfer threads (not Selaco, or gl_texture_thread off): nothing was queued

	ResumeBackgroundCache();	// Force resume background cache, since it has to finish up!

	int nq = primaryTexQueue.size() + secondaryTexQueue.size();
	bool active = nq;

	if (!active)
		for (auto& tfr : bgTransferThreads) active = active || tfr->isActive();

	Printf(TEXTCOLOR_GREEN"OpenGLFrameBuffer[%s]: Flushing [%d + %d] = %d texture load ops\n", active ? "active" : "inactive", nq, patchQueue.size(), nq + patchQueue.size());
	Printf(TEXTCOLOR_GREEN"\tFlushing %d - %d Model Reads\n", modelInQueue.size(), modelOutQueue.size());

	// Make sure active is marked if we have patches waiting
	active = active || patchQueue.size() > 0;

	// Finish anything queued, and send anything that needs to be loaded from the patch queue
	UpdateBackgroundCache(true);

	// Wait for everything to load, kinda cheating here but this shouldn't be called in the game loop only at teardown
	cycle_t check = cycle_t();
	check.Clock();

	while (active) {
		std::this_thread::sleep_for(std::chrono::milliseconds(50));

		UpdateBackgroundCache(true);

		active = false;
		for (auto& tfr : bgTransferThreads)
			active = active || tfr->isActive();
		active = active || modelThread->isActive();
	}

	// Finish anything that was loaded
	UpdateBackgroundCache(true);

	check.Unclock();
	Printf(TEXTCOLOR_GOLD"\tOpenGLFrameBuffer::FlushBackground() took %f ms\n", check.TimeMS());
}


void OpenGLFrameBuffer::UpdateBackgroundCache(bool flush) {
	// Check for completed cache items and link textures to the data
	static TArray<GlTexLoadOut> recycle;
	GlTexLoadOut loaded;
	int dequeueCount = 0;
	size_t dataLoaded = 0;
	bool processed = 0;
	cycle_t timer = cycle_t();
	timer.Clock();


	while (outputTexQueue.size() > 0 && (flush || (dequeueCount < gl_background_flush_count && dataLoaded < 20971520))) {
		if (!outputTexQueue.dequeue(loaded)) break;

		processed = true;

		// Abort and log errors
		if (loaded.error != GL_TEXLOAD_ERR_NONE) {
			const char* name = loaded.gtex ? loaded.gtex->GetName().GetChars() : "[unknown]";
			const char* err;
			switch (loaded.error) {
			case GL_TEXLOAD_ERR_FILE:
				err = "File access Error";
				break;
			case GL_TEXLOAD_ERR_FORMAT:
				err = "Texture format or load error";
				break;
			case GL_TEXLOAD_ERR_UPLOAD:
				err = "Error uploading texture";
				break;
			case GL_TEXLOAD_ERR_MEM:
				err = "Out of memory";
				break;
			default:
				err = "Unknown Error";
				break;
			}

			Printf(TEXTCOLOR_RED "OpenGLFrameBuffer: Error loading texture %s (%s)\n", name, err);
			if (loaded.lump) {
				Printf(TEXTCOLOR_RED "\t%s\n", fileSystem.GetFileFullPath(loaded.lump).c_str());
			}
			statErrors++;
		}

		// Set the sprite positioning if we loaded it and it hasn't already been applied
		if (loaded.spi.generateSpi && loaded.gtex && !loaded.gtex->HasSpritePositioning()) {
			SpritePositioningInfo* spi = (SpritePositioningInfo*)ImageArena.Alloc(2 * sizeof(SpritePositioningInfo));
			memcpy(spi, loaded.spi.info, 2 * sizeof(SpritePositioningInfo));
			loaded.gtex->SetSpriteRect(spi);
		}
		
		if (loaded.tex->GetState(loaded.texUnit) == IHardwareTexture::HardwareState::READY || loaded.tex->GetTextureHandle() > 0) {
			// If we already have a texture in place here, destroy the loaded texture
			// This can happen because the engine has already loaded the texture on the main thread
			// Or somehow multiple requests to load this texture were made
			statCollisions++;
			loaded.tex->DestroyLoadedImage();

			if (loaded.pixels) {
				free(loaded.pixels);
			}
		}
		else {
			// Clean up if this is a failure
			if (loaded.error != GL_TEXLOAD_ERR_NONE) {
				if (loaded.pixels) free(loaded.pixels);

				// Assign a generic texture so we know this was an error visually
				loaded.tex->CreateInvalid(loaded.texUnit);
				
				// TODO: Set error state once that is handled correctly
				loaded.tex->SetHardwareState(IHardwareTexture::HardwareState::READY, loaded.texUnit);
			}
			else {
				// If we have pixels to upload, upload them here: on this, the drawing context, which orders the upload before
				// every later draw. No fence, no flush, no wait: the texture is ready now (each upload here used to flush the
				// context, and a flushing call such as a level's precache then blocked on the GPU for every one of them)
				if (loaded.pixels) {
					unsigned int uploaded;
					if (loaded.imgSource->IsGPUOnly()) {
						uploaded = loaded.tex->BackgroundCreateCompressedTexture(nullptr, loaded.pixels, loaded.pixelsSize, loaded.totalDataSize, loaded.pixelW, loaded.pixelH, loaded.glFormat ? loaded.glFormat : loaded.imgSource->getGLFormat(), loaded.texUnit, loaded.mipLevels, "OpenGLFrameBuffer::UpdateBackgroundCache()", !loaded.flags.CreateMips, false, false);	// (the loader left the levels out)
					}
					else {
						uploaded = loaded.tex->BackgroundCreateTexture(nullptr, loaded.pixels, loaded.pixelW, loaded.pixelH, loaded.texUnit, loaded.flags.CreateMips, false, "OpenGLFrameBuffer::UpdateBackgroundCache()", !loaded.flags.CreateMips);
					}

					dataLoaded += loaded.totalDataSize;
					free(loaded.pixels);
					loaded.pixels = nullptr;

					if (uploaded > 0 && loaded.tex->SwapToLoadedImage()) {
						loaded.tex->SetHardwareState(IHardwareTexture::HardwareState::READY, loaded.texUnit);
						if (loaded.gtex && loaded.texUnit == 0) loaded.gtex->SetTranslucent(loaded.flags.OutputIsTranslucent);
					}
					else {
						loaded.tex->DestroyLoadedImage();
						loaded.tex->CreateInvalid(loaded.texUnit);
						loaded.tex->SetHardwareState(IHardwareTexture::HardwareState::READY, loaded.texUnit);
						Printf(TEXTCOLOR_YELLOW"glFrameBuffer: A texture failed to upload. (%s)\n", fileSystem.GetFileFullPath(loaded.lump).c_str());
					}
				}
#ifndef __ANDROID__
				// An auxiliary context's upload (the loader threads, GLX/WGL): ready once its fence says so. If it isn't
				// yet, we need to recycle this object into the queue and check again next frame
				else if (loaded.uploadFence != GL_NONE) {
					if(!glIsSync(loaded.uploadFence)) {
						Printf(TEXTCOLOR_YELLOW"glFrameBuffer: A sync object has degraded.\n");
					}
					
					GLenum res = flush ? glClientWaitSync(loaded.uploadFence, GL_SYNC_FLUSH_COMMANDS_BIT, GL_TIMEOUT_IGNORED) : glClientWaitSync(loaded.uploadFence, 0, 0);
					if (res == GL_ALREADY_SIGNALED || res == GL_CONDITION_SATISFIED) {
						glDeleteSync(loaded.uploadFence);

						// Resource should be available, swap to loaded image
						bool swapped = loaded.tex->SwapToLoadedImage();
						assert(swapped);

						loaded.tex->SetHardwareState(IHardwareTexture::HardwareState::READY, loaded.texUnit);
						if (loaded.gtex && loaded.texUnit == 0) loaded.gtex->SetTranslucent(loaded.flags.OutputIsTranslucent);
					}
					else if(res == GL_TIMEOUT_EXPIRED) {
						// Recycle this texture into the queue at the end of this function
						assert(!flush);
						loaded.spi.generateSpi = false;		// We don't need to create SPI again
						recycle.push_back(loaded);
					} else {
						// Something went wrong, mark the texture as failed
						loaded.tex->CreateInvalid(loaded.texUnit);

						// TODO: Set error state once that is handled correctly
						loaded.tex->SetHardwareState(IHardwareTexture::HardwareState::READY, loaded.texUnit);
						if(res == GL_WAIT_FAILED) {
							GLenum err = glGetError();
							Printf(TEXTCOLOR_YELLOW"glFrameBuffer: A texture fence failed to wait [glerr:%d]. (%s)\n", err, fileSystem.GetFileFullPath(loaded.lump).c_str() );
						} else {
							Printf(TEXTCOLOR_YELLOW"glFrameBuffer: A texture failed to synchronize. (%s)\n", fileSystem.GetFileFullPath(loaded.lump).c_str() );
						}
					}
				}
				else {
					assert(0);
					Printf(TEXTCOLOR_YELLOW"glFrameBuffer: A texture failed to create a fence. (%s)\n", fileSystem.GetFileFullPath(loaded.lump).c_str());
				}
#else
				// (no auxiliary contexts on Android: the loader threads leave every texture's pixels to this one)
				else {
					assert(0);
					Printf(TEXTCOLOR_YELLOW"glFrameBuffer: A texture came without its pixels. (%s)\n", fileSystem.GetFileFullPath(loaded.lump).c_str());
				}
#endif
			}
		}
	}

	// Submit all of the patches that need to be loaded
	QueuedPatch qp;
	while (patchQueue.dequeue(qp)) {
		FMaterial* gltex = FMaterial::ValidateTexture(qp.tex, qp.scaleFlags, true);
		if (gltex && !gltex->IsHardwareCached(qp.translation.index())) {
			BackgroundCacheMaterial(gltex, qp.translation, qp.generateSPI);
		}
	}

	// Process any loaded models
	GLModelLoadOut modelOut;
	while (modelOutQueue.dequeue(modelOut)) {
		assert(modelOut.model);

		if (modelOut.model->GetLoadState() != FModel::LOADING) {
			statCollisions++;
			modelOut.data.clear();
			continue;
		}

		modelOut.model->LoadGeometry(&modelOut.data);
		modelOut.model->SetLoadState(FModel::READY);
		modelOut.data.clear();
		statModelsLoaded++;
	}

	// Move recycled objects back to the top of the queue
	for (auto& i : recycle) {
		outputTexQueue.push_back(i);
	}
	recycle.clear();

	if (!flush && processed) {
		timer.Unclock();
		auto fgCurTime = timer.TimeMS();

		fgTotalTime += fgCurTime;
		fgTotalCount += 1;
		fgMin = std::min(fgMin, fgCurTime);
		fgMax = std::max(fgMax, fgCurTime);
	}
}

//==========================================================================
//
//
//
//==========================================================================

OpenGLFrameBuffer::OpenGLFrameBuffer(void *hMonitor, bool fullscreen) :
	Super(hMonitor, fullscreen)
{
	// SetVSync needs to be at the very top to workaround a bug in Nvidia's OpenGL driver.
	// If wglSwapIntervalEXT is called after glBindFramebuffer in a frame the setting is not changed!
	Super::SetVSync(vid_vsync);
	FHardwareTexture::InitGlobalState();

	// Make sure all global variables tracking OpenGL context state are reset..
	gl_RenderState.Reset();

	GLRenderer = nullptr;
}

OpenGLFrameBuffer::~OpenGLFrameBuffer()
{
	PPResource::ResetAll();
	gl_RenderState.ReleaseBatchResources();
	GLRenderTargetPool::Trim(true);

	bgTransferThreads.clear();

	if (mVertexData != nullptr) delete mVertexData;
	if (mSkyData != nullptr) delete mSkyData;
	if (mViewpoints != nullptr) delete mViewpoints;
	if (mLights != nullptr) delete mLights;
	if (mBones != nullptr) delete mBones;
	mShadowMap.Reset();
	shadowTexPath.Destroy();
	for (auto &program : shadowTexShader)
	{
		delete program;
		program = nullptr;
	}

	if (GLRenderer)
	{
		delete GLRenderer;
		GLRenderer = nullptr;
	}
}

//==========================================================================
//
// Initializes the GL renderer
//
//==========================================================================
static const bool glIsArc() {
	const char* vendor = (const char*)glGetString(GL_VENDOR);
	const char* renderer = (const char*)glGetString(GL_RENDERER);
	if (!vendor || !renderer) return false;

	FString v(vendor);
	FString r(renderer);
	v.ToLower();
	r.ToLower();

	if (v.IndexOf("intel") < 0)
		return false;

	if (r.IndexOf("arc") >= 0)
		return true;

	return false;
}


void OpenGLFrameBuffer::InitializeState()
{
	static bool first=true;

	if (first)
	{
		if (ogl_LoadFunctions() == ogl_LOAD_FAILED)
		{
			I_FatalError("Failed to load OpenGL functions.");
		}
	}

	gl_LoadExtensions();

#ifdef __ANDROID__
	// Swap() doesn't glFinish() here, so the buffers must always be pipelined and guarded by fences.
	// Otherwise a depth of 0 makes every frame rewrite the vertex and light data the GPU is still reading.
	mPipelineNbr = gl_pipeline_depth < 1 ? HW_MAX_PIPELINE_BUFFERS : clamp(*gl_pipeline_depth, 1, HW_MAX_PIPELINE_BUFFERS);
	mPipelineType = 1;
#else
	mPipelineNbr = clamp(*gl_pipeline_depth, 1, HW_MAX_PIPELINE_BUFFERS);
	mPipelineType = gl_pipeline_depth > 0;
#endif

	// Move some state to the framebuffer object for easier access.
	hwcaps = gl.flags;
	glslversion = gl.glslversion;
	uniformblockalignment = gl.uniformblockalignment;
	maxuniformblock = gl.maxuniformblock;
	vendorstring = gl.vendorstring;
	isArc = glIsArc();

	if (first)
	{
		first=false;
		gl_PrintStartupLog();
		if (isArc) {
			Printf(TEXTCOLOR_YELLOW"ARC GPU DETECTED\n");
		}
	}

	// The MSAA menu only offers the sample counts this device renders the scene with.
	V_SetMultisampleLimit(FGLRenderBuffers::MultisampleLimit(), FGLRenderBuffers::MultisamplePath());

	glDepthFunc(GL_LESS);

	glEnable(GL_DITHER);
	glDisable(GL_CULL_FACE);
	glDisable(GL_POLYGON_OFFSET_FILL);
	if (gl.esversion == 0) glEnable(GL_POLYGON_OFFSET_LINE);	// no polygon modes in OpenGL ES (GL_INVALID_ENUM)
	glEnable(GL_BLEND);
	if (gl.esversion == 0) glEnable(GL_DEPTH_CLAMP);
	glDisable(GL_DEPTH_TEST);
	if (gl.esversion == 0) glDisable(GL_LINE_SMOOTH);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

	glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
	glClearDepth(1.0f);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

	SetViewportRects(nullptr);

	mVertexData = new FFlatVertexBuffer(GetWidth(), GetHeight(), screen->mPipelineNbr);
	mSkyData = new FSkyVertexBuffer;
	mViewpoints = new HWViewpointBuffer(screen->mPipelineNbr);
	mLights = new FLightBuffer(screen->mPipelineNbr);
	mBones = new BoneBuffer(screen->mPipelineNbr);
	const uint64_t rendererNS = I_nsTime();
	GLRenderer = new FGLRenderer(this);
	GLRenderer->Initialize(GetWidth(), GetHeight());
	if (g_SelacoMode) Printf("  renderer set up (shader manager, buffers) %.0f ms\n", (I_nsTime() - rendererNS) / 1e6);

	static_cast<GLDataBuffer*>(mLights->GetBuffer())->BindBase();
	static_cast<GLDataBuffer*>(mBones->GetBuffer())->BindBase();

#ifdef __ANDROID__ 	// This is needed to stop Ardeno 530 from crashing on the first drawer
	static_cast<GLDataBuffer*>(mLights->GetBuffer())->Map();
	static_cast<GLDataBuffer*>(mLights->GetBuffer())->Unmap();

	static_cast<GLDataBuffer*>(mBones->GetBuffer())->Map();
	static_cast<GLDataBuffer*>(mBones->GetBuffer())->Unmap();
#endif

	mDebug = std::make_unique<FGLDebug>();
	mDebug->Update();

	bgTransferThreads.clear();

	// (Selaco: background texture loading.) Only for Selaco: the other games keep loading their textures
	// on the main thread, and no auxiliary contexts are created for them (Android among others).
	// Without transfer threads SupportsBackgroundCache() is false and all users fall back to that.
	if (gl_texture_thread && g_SelacoMode) {
		// Uploading threads need auxiliary contexts sharing the window (WGL, GLX). Without them the threads only read
		// and decode, the main thread uploads - and the main context is never released.
		const bool auxContexts = gl_auxContextsSupported();
		if (auxContexts) gl_setNULLContext();	// Clear context before creating additional threads

		int numThreads = 1;
		bool canUpload = gl_texture_thread_upload && auxContexts;

		if (canUpload)
			numThreads = gl_max_transfer_threads;

		Printf(TEXTCOLOR_GREEN "OpenGLFrameBuffer: Creating %d transfer threads...\n", numThreads);
		
		for (int x = 0; x < numThreads; x++) {
			std::unique_ptr<GlTexLoadThread> ptr(new GlTexLoadThread(this, canUpload ? 1 : -1, &primaryTexQueue, &secondaryTexQueue, &outputTexQueue));
			ptr->start();
			
			int status = 0;
			while (status == 0) {
				status = ptr->startupStatus();
			}

			if (status < 0 && canUpload) {
				ptr->stop();
				Printf(TEXTCOLOR_RED "OpenGL Error:: Failed to create background thread %d!\n", x);
			}
			else {
				bgTransferThreads.push_back(std::move(ptr));
			}			
		}

		// If we failed to assign any contexts, make sure there is at least one non-uploading thread created
		if (numThreads > 0 && bgTransferThreads.size() == 0) {
			Printf(TEXTCOLOR_YELLOW "OpenGL Warning:: No aux contexts could be assigned. Creating a single background thread with upload disabled.\n");
			std::unique_ptr<GlTexLoadThread> ptr(new GlTexLoadThread(this, -1, &primaryTexQueue, &secondaryTexQueue, &outputTexQueue));
			ptr->start();
			bgTransferThreads.push_back(std::move(ptr));
		}

		// Assign context again to do work on the main thread
		if(auxContexts && !gl_setMainContext()) {
			I_FatalError("OpenGLFrameBuffer::Couldn't configure main context!");
		}
	}

	modelThread.reset(new GLModelLoadThread(&modelInQueue, &modelOutQueue));
	if (g_SelacoMode) modelThread->start();	// (only Selaco loads models in the background, see above)
}

//==========================================================================
//
// Updates the screen
//
//==========================================================================

void OpenGLFrameBuffer::Update()
{
	twoD.Reset();
	Flush3D.Reset();

	Flush3D.Clock();
	GLRenderer->Flush();
	Flush3D.Unclock();

	Swap();
	Super::Update();
}
#ifdef ANDROID
uint8_t * gles_convertRGB(uint8_t* src, uint8_t * dst, int width, int height)
{
	for (int i=0; i<width*height; i++) {
		for (int j=0; j<3; j++)
			*(dst++) = *(src++);
		src++;
	}

	return dst;
}
#endif
void OpenGLFrameBuffer::CopyScreenToBuffer(int width, int height, uint8_t* scr)
{
	IntRect bounds;
	bounds.left = 0;
	bounds.top = 0;
	bounds.width = width;
	bounds.height = height;
	GLRenderer->CopyToBackbuffer(&bounds, true);

	// strictly speaking not needed as the glReadPixels should block until the scene is rendered, but this is to safeguard against shitty drivers
#ifndef ANDROID
	glFinish();
#endif	
#ifdef ANDROID
	uint8_t* tmp = (uint8_t *)M_Malloc(width * height * 4);
	glReadPixels(0, 0, width, height, GL_RGBA,GL_UNSIGNED_BYTE, tmp);
	gles_convertRGB( tmp, scr, width, height);
	M_Free(tmp);
#else
	glReadPixels(0, 0, width, height, GL_RGB, GL_UNSIGNED_BYTE, scr);
#endif
}

//===========================================================================
//
// Camera texture rendering
//
//===========================================================================

// The first view into a canvas or camera texture: the texture holds nothing defined yet, so its pass starts with a
// clear to transparent black (what drivers give a new texture) instead of loading it. Doom CE's three 1x1 shader canvases
// loaded their new textures after every level start (the title loop's demos: 3 colour loads in the frame).
// the bound frame buffer's colour cleared to transparent black: whole, whatever the scissor, mask and clear colour
static void ClearBoundColor()
{
	GLboolean scissor, mask[4];
	GLfloat color[4];
	glGetBooleanv(GL_SCISSOR_TEST, &scissor);
	glGetBooleanv(GL_COLOR_WRITEMASK, mask);
	glGetFloatv(GL_COLOR_CLEAR_VALUE, color);
	glDisable(GL_SCISSOR_TEST);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	glClearColor(0, 0, 0, 0);
	glClear(GL_COLOR_BUFFER_BIT);
	glClearColor(color[0], color[1], color[2], color[3]);
	glColorMask(mask[0], mask[1], mask[2], mask[3]);
	if (scissor) glEnable(GL_SCISSOR_TEST);
}

static void ClearNewViewTexture(FCanvasTexture* tex)
{
	auto hw = tex->SystemTextures.GetHardwareTexture(0, 0);
	if (!hw || hw->viewContentWritten) return;
	hw->viewContentWritten = true;
	ClearBoundColor();
}

void OpenGLFrameBuffer::RenderTextureView(FCanvasTexture* tex, std::function<void(IntRect &)> renderFunc, bool depthStencil)
{
	GLRenderer->StartOffscreen();
	GLRenderer->BindToFrameBuffer(tex, depthStencil);
	ClearNewViewTexture(tex);

	IntRect bounds;
	bounds.left = bounds.top = 0;
	bounds.width = FHardwareTexture::GetTexDimension(tex->GetWidth());
	bounds.height = FHardwareTexture::GetTexDimension(tex->GetHeight());

	renderFunc(bounds);
	GLRenderer->EndOffscreen();

	tex->SetUpdated(true);
	static_cast<OpenGLFrameBuffer*>(screen)->camtexcount++;
}

//===========================================================================
//
// Lightmap slice rendering
//
//===========================================================================

void OpenGLFrameBuffer::RenderLightmapSlice(int slice, std::function<void(IntRect&)> renderFunc)
{
	GLRenderer->StartOffscreen();

	gl_RenderState.ClearLastMaterial();
	glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GLRenderer->mLightMapID, 0, slice);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, 0);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, 0);

	IntRect bounds;
	bounds.left = bounds.top = 0;
	bounds.width = GLRenderer->mLightMapWidth;
	bounds.height = GLRenderer->mLightMapHeight;

	renderFunc(bounds);

	GLRenderer->EndOffscreen();
}

//===========================================================================
//
//
//
//===========================================================================

const char* OpenGLFrameBuffer::DeviceName() const
{
	return gl.modelstring;
}

//==========================================================================
//
// Swap the buffers
//
//==========================================================================

CVAR(Bool, gl_finishbeforeswap, false, CVAR_ARCHIVE|CVAR_GLOBALCONFIG);

#ifdef __ANDROID__
//==========================================================================
//
// Memory report (Android): every gl_mem_report seconds one line in the log with the
// process memory, what this renderer holds and, under ANGLE, ANGLE's own caches
// (GL_AMD_performance_monitor exposes its Vulkan counters). Two lines a minute apart
// show which of them grows.
//
//==========================================================================

CVAR(Int, gl_mem_report, 0, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)	// seconds, 0: off

namespace
{
	typedef void (APIENTRY *PFN_BeginPerfMonitorAMD)(GLuint monitor);
	typedef void (APIENTRY *PFN_GetPerfMonitorCountersAMD)(GLuint group, GLint *numCounters, GLint *maxActiveCounters, GLsizei counterSize, GLuint *counters);
	typedef void (APIENTRY *PFN_GetPerfMonitorCounterStringAMD)(GLuint group, GLuint counter, GLsizei bufSize, GLsizei *length, GLchar *counterString);
	typedef void (APIENTRY *PFN_GetPerfMonitorCounterDataAMD)(GLuint monitor, GLenum pname, GLsizei dataSize, GLuint *data, GLint *bytesWritten);

	const GLenum PERFMON_RESULT_SIZE_AMD = 0x8BC5;
	const GLenum PERFMON_RESULT_AMD = 0x8BC6;

	// ANGLE's Vulkan counters (ANGLE_VK_PERF_COUNTERS_X): the ones that are sizes are shown as they
	// are, of all others only those that changed since the last line, with the change
	const char *const AngleGauges[] = { "descriptorSetCacheTotalSize", "framebufferCacheSize", "pendingSubmissionGarbageObjects" };

	struct Mappings
	{
		unsigned maliCount = 0;
		uint64_t maliBytes = 0;
		uint64_t total = 0;
	};

	struct MemReportState
	{
		bool initialized = false;
		PFN_GetPerfMonitorCounterDataAMD getData = nullptr;
		uint64_t lastTime = 0;
		uint64_t lastRss = 0;
		Mappings lastMappings;
		size_t lastHeap = 0, lastTextures = 0, lastBuffers = 0, lastUploads = 0;
		unsigned lastRtCreated = 0, lastRtDeleted = 0;
		TArray<FString> names;
		TArray<uint64_t> last;
		TArray<uint8_t> results;
	};
	MemReportState MemReport;

	long long MB(uint64_t bytes)
	{
		return (long long)(bytes / (1024 * 1024));
	}

	// 64 bits: on Mali the driver counts the GPU memory of the process in its RSS, beyond 4 GB on ARMv7
	uint64_t ProcessRss()
	{
		unsigned long pages = 0, resident = 0;
		if (FILE *f = fopen("/proc/self/statm", "r"))
		{
			if (fscanf(f, "%lu %lu", &pages, &resident) != 2) resident = 0;
			fclose(f);
		}
		return uint64_t(resident) * uint64_t(sysconf(_SC_PAGESIZE));
	}

	// The address space of the process and what of it the Mali driver mapped (/dev/mali0): GPU memory
	// the CPU can reach (host visible buffers, staging, mapped images). GPU memory that grows while
	// these stay flat is GPU-only (images, pipelines, command memory).
	Mappings ProcessMappings()
	{
		Mappings m;
		FILE *f = fopen("/proc/self/maps", "r");
		if (!f) return m;
		char line[512];
		while (fgets(line, sizeof(line), f))
		{
			unsigned long long lo = 0, hi = 0;
			if (sscanf(line, "%llx-%llx", &lo, &hi) != 2 || hi < lo) continue;
			m.total += hi - lo;
			if (strstr(line, "mali") != nullptr)
			{
				m.maliCount++;
				m.maliBytes += hi - lo;
			}
		}
		fclose(f);
		return m;
	}

	// MediaTek's Mali driver lists the GPU memory of each process; not readable everywhere
	FString MaliProcessMemory()
	{
		static bool denied = false;
		FString result;
		if (denied) return result;
		FILE *f = fopen("/proc/mtk_mali/gpu_memory", "r");
		if (!f)
		{
			denied = true;
			return result;
		}
		char line[256];
		char pid[16];
		snprintf(pid, sizeof(pid), "%d", (int)getpid());
		const size_t pidLength = strlen(pid);
		while (fgets(line, sizeof(line), f))
		{
			// the line with our pid as a word of its own
			for (char *p = strstr(line, pid); p != nullptr; p = strstr(p + 1, pid))
			{
				const bool start = p == line || p[-1] == ' ' || p[-1] == '\t';
				const char end = p[pidLength];
				if (start && (end == ' ' || end == '\t' || end == '\n' || end == '\0'))
				{
					result = line;
					result.StripLeftRight();
					break;
				}
			}
			if (result.IsNotEmpty()) break;
		}
		fclose(f);
		return result;
	}

	void InitAngleCounters()
	{
		if (!gl.modelstring || strstr(gl.modelstring, "ANGLE") == nullptr) return;
		auto begin = (PFN_BeginPerfMonitorAMD)gl_GetESProcAddress("glBeginPerfMonitorAMD");
		auto counters = (PFN_GetPerfMonitorCountersAMD)gl_GetESProcAddress("glGetPerfMonitorCountersAMD");
		auto counterString = (PFN_GetPerfMonitorCounterStringAMD)gl_GetESProcAddress("glGetPerfMonitorCounterStringAMD");
		auto getData = (PFN_GetPerfMonitorCounterDataAMD)gl_GetESProcAddress("glGetPerfMonitorCounterDataAMD");
		if (!begin || !counters || !counterString || !getData) return;

		// ANGLE: one group ("vulkan"), monitor 0 only; while a monitor is begun the counters are kept up to date
		GLint numCounters = 0, maxActive = 0;
		counters(0, &numCounters, &maxActive, 0, nullptr);
		if (numCounters <= 0 || numCounters > 1024) return;
		for (GLint i = 0; i < numCounters; i++)
		{
			char name[96] = {};
			GLsizei length = 0;
			counterString(0, (GLuint)i, (GLsizei)sizeof(name) - 1, &length, name);
			MemReport.names.Push(name);
			MemReport.last.Push(0);
		}
		begin(0);
		while (glGetError() != GL_NO_ERROR) {}
		MemReport.getData = getData;
	}

	FString AngleCountersText()
	{
		FString gauges, changed;
		if (!MemReport.getData) return gauges;
		GLuint size = 0;
		GLint written = 0;
		MemReport.getData(0, PERFMON_RESULT_SIZE_AMD, (GLsizei)sizeof(size), &size, &written);
		if (size == 0 || size > (1u << 20)) return gauges;
		MemReport.results.Resize(size);
		written = 0;
		MemReport.getData(0, PERFMON_RESULT_AMD, (GLsizei)size, (GLuint *)MemReport.results.Data(), &written);
		struct Triplet { uint32_t group, counter; uint64_t value; };
		const Triplet *t = (const Triplet *)MemReport.results.Data();
		const int count = written > 0 ? int(size_t(written) / sizeof(Triplet)) : 0;
		for (int i = 0; i < count; i++)
		{
			const unsigned index = t[i].counter;
			if (t[i].group != 0 || index >= MemReport.names.Size()) continue;
			const uint64_t v = t[i].value;
			const long long delta = (long long)(v - MemReport.last[index]);
			MemReport.last[index] = v;
			const char *name = MemReport.names[index].GetChars();
			bool gauge = false;
			for (const char *g : AngleGauges) gauge |= strcmp(g, name) == 0;
			char item[128];
			if (gauge)
			{
				snprintf(item, sizeof(item), "%s%s %llu (%+lld)", gauges.IsEmpty() ? "" : ", ", name, (unsigned long long)v, delta);
				gauges += item;
			}
			else if (delta != 0)
			{
				snprintf(item, sizeof(item), "%s%s %+lld", changed.IsEmpty() ? "" : ", ", name, delta);
				changed += item;
			}
		}
		while (glGetError() != GL_NO_ERROR) {}
		if (changed.IsNotEmpty())
		{
			gauges += " | changed: ";
			gauges += changed;
		}
		return gauges;
	}
}


static void ReportMemory()
{
	if (gl_mem_report <= 0) return;
	if (!MemReport.initialized)
	{
		MemReport.initialized = true;
		InitAngleCounters();
	}
	const uint64_t now = I_msTime();
	if (MemReport.lastTime != 0 && now - MemReport.lastTime < uint64_t(gl_mem_report) * 1000) return;
	MemReport.lastTime = now;

	const uint64_t rss = ProcessRss();
	const size_t heap = mallinfo().uordblks;
	const size_t textures = FHardwareTexture::sTextureBytes;
	const size_t buffers = GLBuffer::sBufferBytes;

	char text[512];
	snprintf(text, sizeof(text), "Memory: RSS %lld MB (%+lld), native heap %lld MB (%+lld)",
		MB(rss), MB(rss) - MB(MemReport.lastRss), MB(heap), MB(heap) - MB(MemReport.lastHeap));
	FString line = text;
	const Mappings maps = ProcessMappings();
	snprintf(text, sizeof(text), ", address space %lld MB (%+lld), mali mappings %u (%+d), %lld MB (%+lld)",
		MB(maps.total), MB(maps.total) - MB(MemReport.lastMappings.total),
		maps.maliCount, int(maps.maliCount) - int(MemReport.lastMappings.maliCount),
		MB(maps.maliBytes), MB(maps.maliBytes) - MB(MemReport.lastMappings.maliBytes));
	line += text;
	FString mali = MaliProcessMemory();
	if (mali.IsNotEmpty())
	{
		line += ", GPU [";
		line += mali;
		line += "]";
	}
	snprintf(text, sizeof(text), " | textures %llu, %lld MB (%+lld), uploads %+lld, buffers %llu, %lld MB (%+lld), programs %d, render targets %lld MB (pooled %lld MB), created %+d, deleted %+d",
		(unsigned long long)FHardwareTexture::sLiveTextures, MB(textures), MB(textures) - MB(MemReport.lastTextures),
		(long long)(FHardwareTexture::sTextureUploads - MemReport.lastUploads),
		(unsigned long long)GLBuffer::sLiveBuffers, MB(buffers), MB(buffers) - MB(MemReport.lastBuffers),
		FShader::sLivePrograms, MB(rtStatsGL.bytes), MB(rtStatsGL.pooledFreeBytes),
		int(rtStatsGL.created - MemReport.lastRtCreated), int(rtStatsGL.deleted - MemReport.lastRtDeleted));
	line += text;
	FString angle = AngleCountersText();
	if (angle.IsNotEmpty())
	{
		line += " | ANGLE: ";
		line += angle;
	}
	Printf("%s\n", line.GetChars());

	MemReport.lastRss = rss;
	MemReport.lastMappings = maps;
	MemReport.lastHeap = heap;
	MemReport.lastTextures = textures;
	MemReport.lastBuffers = buffers;
	MemReport.lastUploads = FHardwareTexture::sTextureUploads;
	MemReport.lastRtCreated = rtStatsGL.created;
	MemReport.lastRtDeleted = rtStatsGL.deleted;
}
#endif

void OpenGLFrameBuffer::Swap()
{
	BatchStatsEndFrame();
	// pipeline depth/stencil buffers no longer used (HUD models gone) go back to the render target pool
	if (GLRenderer)
	{
		if (GLRenderer->mScreenBuffers) GLRenderer->mScreenBuffers->ReleaseIdlePipelineDepth();
		if (GLRenderer->mSaveBuffers) GLRenderer->mSaveBuffers->ReleaseIdlePipelineDepth();
	}
	GLRenderTargetPool::FrameEnd();
	ProgramBinaryCache::ProcessPendingTrim();
#ifdef ANDROID
	if (gl.flags & RFL_INVALIDATE_BUFFER)
	{
		// The window's depth/stencil are never read: don't let a tiler write them back.
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		static const GLenum attachments[] = { GL_DEPTH, GL_STENCIL };
		glInvalidateFramebuffer(GL_FRAMEBUFFER, 2, attachments);
	}
#endif
	// gl_passtrace: the render passes a tiler runs for the frame (hw_passtrace.h), hooked and unhooked between frames
	if (gl.esversion > 0)
	{
		if (PassTrace::Installed()) PassTrace::EndFrame();
		if (PassTrace::Wanted() != PassTrace::Installed())
		{
			if (PassTrace::Installed()) PassTrace::Unhook();
			else
			{
				PassTrace::Begin(gl_GetESProcAddress);
				PassTrace::HookLoader();
				PassTrace::Hook("glFramebufferTexture2DMultisampleEXT", &gl.pFramebufferTexture2DMultisample);
				PassTrace::Hook("glMultiDrawArraysIndirectEXT", &gl.pMultiDrawArraysIndirect);
				PassTrace::Hook("glMultiDrawElementsIndirectEXT", &gl.pMultiDrawElementsIndirect);
			}
		}
	}
	bool swapbefore = gl_finishbeforeswap && camtexcount == 0;
	Finish.Reset();
	Finish.Clock();
	gl_RenderState.EndStreamFrame();	// fence of the instance/index stream region this frame wrote
	if (!mPipelineType)	// not the live cvar: the buffers were set up for the value at startup
	{
#ifndef ANDROID		
		if (swapbefore) glFinish();
#endif		
		FPSLimit();
		SwapBuffers();
#ifndef ANDROID		
		if (!swapbefore) glFinish();
#endif		
	}
	else
	{
		mVertexData->DropSync();
		FPSLimit();
		SwapBuffers();

		mVertexData->NextPipelineBuffer();
		mVertexData->WaitSync();
	}
	gl_RenderState.BeginStreamFrame();

#ifdef ANDROID
	GLRenderer->mShaderManager->SetActiveShader(0);
#endif


	Finish.Unclock();
	camtexcount = 0;
	FHardwareTexture::UnbindAll();
	gl_RenderState.ClearLastMaterial();
	mDebug->Update();
#ifdef __ANDROID__
	ReportMemory();
#endif
}

//==========================================================================
//
// Enable/disable vertical sync
//
//==========================================================================

void OpenGLFrameBuffer::SetVSync(bool vsync)
{
	// Switch to the default frame buffer because some drivers associate the vsync state with the bound FB object.
	GLint oldDrawFramebufferBinding = 0, oldReadFramebufferBinding = 0;
	glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &oldDrawFramebufferBinding);
	glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &oldReadFramebufferBinding);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);

	Super::SetVSync(vsync);

	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, oldDrawFramebufferBinding);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, oldReadFramebufferBinding);
}

//===========================================================================
//
//
//===========================================================================

void OpenGLFrameBuffer::SetTextureFilterMode()
{
	if (GLRenderer != nullptr && GLRenderer->mSamplerManager != nullptr) GLRenderer->mSamplerManager->SetTextureFilterMode();
}

IHardwareTexture *OpenGLFrameBuffer::CreateHardwareTexture(int numchannels)
{
	return new FHardwareTexture(numchannels);
}

bool OpenGLFrameBuffer::UploadsBySource(FTexture *tex, int translation, int scaleflags, bool noMips)
{
	return FHardwareTexture::HasASTCSource(tex, translation, scaleflags, noMips);
}

void OpenGLFrameBuffer::PrecacheMaterial(FMaterial *mat, int translation)
{
	if (mat->Source()->GetUseType() == ETextureType::SWCanvas) return;

	int numLayers = mat->NumLayers();
	MaterialLayerInfo* layer;
	auto base = static_cast<FHardwareTexture*>(mat->GetLayer(0, translation, &layer));

	if (base->BindOrCreate(layer->layerTexture, 0, CLAMP_NONE, translation, layer->scaleFlags, mat->sourcetex->GetNoMipmaps()))
	{
		for (int i = 1; i < numLayers; i++)
		{
			auto systex = static_cast<FHardwareTexture*>(mat->GetLayer(i, 0, &layer));
			systex->BindOrCreate(layer->layerTexture, i, CLAMP_NONE, 0, layer->scaleFlags, mat->sourcetex->GetNoMipmaps());
		}
	}
	// unbind everything.
	FHardwareTexture::UnbindAll();
	gl_RenderState.ClearLastMaterial();
}

IVertexBuffer *OpenGLFrameBuffer::CreateVertexBuffer()
{
	return new GLVertexBuffer;
}

IIndexBuffer *OpenGLFrameBuffer::CreateIndexBuffer()
{
	return new GLIndexBuffer;
}

IDataBuffer *OpenGLFrameBuffer::CreateDataBuffer(int bindingpoint, bool ssbo, bool needsresize)
{
	return new GLDataBuffer(bindingpoint, ssbo);
}

void OpenGLFrameBuffer::BlurScene(float amount, bool force)
{
	GLRenderer->BlurScene(amount, force);
}

void OpenGLFrameBuffer::InitLightmap(IVector2 LMTextureSize, int LMTextureCount, TArray<uint8_t>& LMTextureData, bool LMCompressed)
{
	if (LMTextureData.Size() > 0)
	{
		GLint activeTex = 0;
		glGetIntegerv(GL_ACTIVE_TEXTURE, &activeTex);
		glActiveTexture(GL_TEXTURE0 + 17);

		if (GLRenderer->mLightMapID == 0)
			glGenTextures(1, (GLuint*)&GLRenderer->mLightMapID);

		glBindTexture(GL_TEXTURE_2D_ARRAY, GLRenderer->mLightMapID);
		glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA, LMTextureSize.X, LMTextureSize.Y, LMTextureCount, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
		glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

		glActiveTexture(activeTex);

		GLRenderer->mLightMapWidth = LMTextureSize.X;
		GLRenderer->mLightMapHeight = LMTextureSize.Y;

		LMTextureData.Reset(); // We no longer need this, release the memory
	}
}

// UZDoom's (GZDoom's) lightmap lumps: the texels are uploaded directly as RGB16F.
// (Selaco's lightmaps above only allocate the array; their light groups are composited into it.)
void OpenGLFrameBuffer::InitLightmap(int LMTextureSize, int LMTextureCount, TArray<uint16_t>& LMTextureData)
{
	if (LMTextureData.Size() > 0)
	{
		GLint activeTex = 0;
		glGetIntegerv(GL_ACTIVE_TEXTURE, &activeTex);
		glActiveTexture(GL_TEXTURE0 + 17);

		if (GLRenderer->mLightMapID == 0)
			glGenTextures(1, (GLuint*)&GLRenderer->mLightMapID);

		glBindTexture(GL_TEXTURE_2D_ARRAY, GLRenderer->mLightMapID);
		glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGB16F, LMTextureSize, LMTextureSize, LMTextureCount, 0, GL_RGB, GL_HALF_FLOAT, &LMTextureData[0]);
		glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glGenerateMipmap(GL_TEXTURE_2D_ARRAY);

		glActiveTexture(activeTex);

		GLRenderer->mLightMapWidth = LMTextureSize;
		GLRenderer->mLightMapHeight = LMTextureSize;

		LMTextureData.Reset(); // We no longer need this, release the memory
	}
}

void OpenGLFrameBuffer::SetViewportRects(IntRect *bounds)
{
	Super::SetViewportRects(bounds);
	if (!bounds)
	{
		auto vrmode = VRMode::GetVRMode(true);
		vrmode->AdjustViewport(this);
	}
}

void OpenGLFrameBuffer::UpdatePalette()
{
	if (GLRenderer)
		GLRenderer->ClearTonemapPalette();
}

FRenderState* OpenGLFrameBuffer::RenderState()
{
	return &gl_RenderState;
}

bool OpenGLFrameBuffer::GBufferEndsWithSSAO()
{
	return gl.esversion > 0 && gl_tilepost;
}

void OpenGLFrameBuffer::AmbientOccludeScene(float m5)
{
	// (the pass type is the normal one already when no portal needs the G-buffer any more, HWDrawInfo::DrawScene: the rest
	// of the scene goes into the frame buffer without it, on a tiler in the same render pass as the occlusion's blend)
	const bool gbuffer = gl_RenderState.GetPassType() == GBUFFER_PASS;
	gl_RenderState.EnableDrawBuffers(1);
	GLRenderer->AmbientOccludeScene(m5, !gbuffer);
	glViewport(screen->mSceneViewport.left, mSceneViewport.top, mSceneViewport.width, mSceneViewport.height);
	GLRenderer->mBuffers->BindSceneFB(gbuffer);
	gl_RenderState.EnableDrawBuffers(gl_RenderState.GetPassDrawBufferCount());
	gl_RenderState.Apply();
}

void OpenGLFrameBuffer::FirstEye()
{
	GLRenderer->mBuffers->CurrentEye() = 0;  // always begin at zero, in case eye count changed
}

void OpenGLFrameBuffer::NextEye(int eyecount)
{
	GLRenderer->mBuffers->NextEye(eyecount);
}

void OpenGLFrameBuffer::SetSceneRenderTarget(bool useSSAO)
{
	GLRenderer->mBuffers->StartScene();
	GLRenderer->mBuffers->BindSceneFB(useSSAO);
}

bool OpenGLFrameBuffer::ShadowMapTextures()
{
	return gl.esversion != 0 || gl_shadowmap_textures || !allowSSBO() || !(gl.flags & RFL_SHADER_STORAGE_BUFFER);
}

int OpenGLFrameBuffer::ShadowMapUnit()
{
	return gl.esversion != 0 ? 15 : 16;	// OpenGL ES guarantees 16 units: 0-14 hold the material's layers
}

bool OpenGLFrameBuffer::ShadowMapsSupported()
{
	return true;	// storage buffers or textures
}

void OpenGLFrameBuffer::UpdateShadowMapTextures()
{
	mShadowMap.SetStorageBuffers(false);
	mShadowMap.SetRows(HWShadowMapTexPath::ROWS);

	// the rows are picked on the CPU; GL work (and the state guard's queries) only in a frame that changes something
	const bool fresh = shadowTexPath.shadowTex == 0 || shadowTexPath.width != gl_shadowmap_quality;
	if (fresh) mShadowMap.InvalidateRows();
	if (mShadowMap.PerformUpdate())
	{
		const bool treeUpload = mShadowMap.TreeChanged() || shadowTexPath.nodesTex == 0;
		auto &dirty = mShadowMap.DirtyRows();
		if (fresh || treeUpload || dirty.Size() > 0)
		{
			FGLDebug::PushGroup("ShadowMap");
			FGLPostProcessState savedState;
			savedState.SaveTextureBindings(3);
			if (fresh) shadowTexPath.Prepare(gl_shadowmap_quality);
			if (treeUpload) shadowTexPath.UploadTree(mShadowMap.Tree());
			if (dirty.Size() > 0)
			{
				shadowTexPath.UploadLights(mShadowMap.LightData());
				const int instanced = gl_shadowmap_instancing && HWShadowMapTexPath::InstancingAvailable() ? 1 : 0;
				if (!shadowTexShader[instanced])
				{
					auto shader = shadowTexShader[instanced] = new FShaderProgram();
					if (instanced) shader->Compile(FShaderProgram::Vertex, "shadowmap_rows.vp", HWShadowMapTexPath::RowsVertexShader, "", 330);
					else shader->Compile(FShaderProgram::Vertex, "shaders/pp/screenquad.vp", "", 330);
					shader->Compile(FShaderProgram::Fragment, "shaders/pp/shadowmap_tex.fp", "", 330);
					shader->Link(instanced ? "shaders/glsl/shadowmap_tex_rows" : "shaders/glsl/shadowmap_tex");
					GLuint program = shader->Handle();
					glUseProgram(program);
					glUniform1i(glGetUniformLocation(program, "NodesTex"), 0);
					glUniform1i(glGetUniformLocation(program, "LinesTex"), 1);
					glUniform1i(glGetUniformLocation(program, "LightsTex"), 2);
					shadowTexQualityLoc[instanced] = glGetUniformLocation(program, "ShadowmapQuality");
					shadowTexNodesLoc[instanced] = glGetUniformLocation(program, "NodesCount");
				}
				shadowTexShader[instanced]->Bind();
				glUniform1f(shadowTexQualityLoc[instanced], (float)gl_shadowmap_quality);
				glUniform1i(shadowTexNodesLoc[instanced], shadowTexPath.nodesCount);
				glActiveTexture(GL_TEXTURE0);
				glBindTexture(GL_TEXTURE_2D, shadowTexPath.nodesTex);
				glActiveTexture(GL_TEXTURE1);
				glBindTexture(GL_TEXTURE_2D, shadowTexPath.linesTex);
				glActiveTexture(GL_TEXTURE2);
				glBindTexture(GL_TEXTURE_2D, shadowTexPath.lightsTex);
				glActiveTexture(GL_TEXTURE0);

				shadowTexPath.DrawRows(dirty, dirty.Size() == (unsigned)IShadowMap::LightsShadowmapped, instanced != 0, GLRenderer->mVAOID,
					[] { GLRenderer->RenderScreenQuad(); });
				IShadowMap::Draws = shadowTexPath.draws;

				const auto& viewport = screen->mScreenViewport;
				glViewport(viewport.left, viewport.top, viewport.width, viewport.height);
			}
			FGLDebug::PopGroup();
		}
		mShadowMap.FinishUpdate();
	}
	glActiveTexture(GL_TEXTURE0 + ShadowMapUnit());
	glBindTexture(GL_TEXTURE_2D, shadowTexPath.shadowTex);
	glActiveTexture(GL_TEXTURE0);
}

void OpenGLFrameBuffer::UpdateShadowMap()
{
	// desktop GL can switch between the paths (gl_shadowmap_textures): neither knows what the other traced and uploaded
	static int lastPath = -1;
	const int path = ShadowMapTextures() ? 1 : 0;
	if (path != lastPath)
	{
		mShadowMap.InvalidateRows();
		mShadowMap.InvalidateTree();
		lastPath = path;
	}
	if (path)
	{
		UpdateShadowMapTextures();
		return;
	}
	mShadowMap.SetStorageBuffers(true);
	mShadowMap.SetRows(1024);
	if (mShadowMap.PerformUpdate())
	{
		FGLDebug::PushGroup("ShadowMap");

		FGLPostProcessState savedState;

		static_cast<GLDataBuffer*>(screen->mShadowMap.mLightList)->BindBase();
		static_cast<GLDataBuffer*>(screen->mShadowMap.mNodesBuffer)->BindBase();
		static_cast<GLDataBuffer*>(screen->mShadowMap.mLinesBuffer)->BindBase();

		GLRenderer->mBuffers->BindShadowMapFB();

		GLRenderer->mShadowMapShader->Bind();
		GLRenderer->mShadowMapShader->Uniforms->ShadowmapQuality = gl_shadowmap_quality;
		GLRenderer->mShadowMapShader->Uniforms->NodesCount = screen->mShadowMap.NodesCount();
		GLRenderer->mShadowMapShader->Uniforms.SetData();
		static_cast<GLDataBuffer*>(GLRenderer->mShadowMapShader->Uniforms.GetBuffer())->BindBase();

		glViewport(0, 0, gl_shadowmap_quality, 1024);
		GLRenderer->RenderScreenQuad();

		const auto& viewport = screen->mScreenViewport;
		glViewport(viewport.left, viewport.top, viewport.width, viewport.height);

		GLRenderer->mBuffers->BindShadowMapTexture(16);
		FGLDebug::PopGroup();
		screen->mShadowMap.FinishUpdate();
	}
}

void OpenGLFrameBuffer::WaitForCommands(bool finish)
{
#ifdef __ANDROID__
	// No glFinish on the phone: it ends the tile pass and waits for the whole GPU. The callers (a level's geometry
	// copied into every pipeline buffer, the save picture) rewrite the buffers of frames still drawing; those frames'
	// fences went to the GPU with their swaps, so waiting on them flushes nothing. The light, bone and viewpoint
	// buffers turn with the same frames.
	if (mVertexData) mVertexData->WaitAllSyncs();
#else
	glFinish();
#endif
}

void OpenGLFrameBuffer::SetSaveBuffers(bool yes)
{
	if (!GLRenderer) return;
	if (yes)
	{
		// Created only for the savegame picture and released right after it.
		GLRenderer->mSaveBuffers->Setup(SAVEPICWIDTH, SAVEPICHEIGHT, SAVEPICWIDTH, SAVEPICHEIGHT);
		GLRenderer->mBuffers = GLRenderer->mSaveBuffers;
	}
	else
	{
		GLRenderer->mBuffers = GLRenderer->mScreenBuffers;
		delete GLRenderer->mSaveBuffers;
		GLRenderer->mSaveBuffers = new FGLRenderBuffers();
	}
}

bool OpenGLFrameBuffer::SceneDataMultisampled()
{
	return GLRenderer && GLRenderer->mBuffers ? GLRenderer->mBuffers->SceneDataMultisampled() : DFrameBuffer::SceneDataMultisampled();
}

int OpenGLFrameBuffer::SceneSampleCount()
{
	return GLRenderer && GLRenderer->mBuffers ? GLRenderer->mBuffers->GetSceneSamples() : DFrameBuffer::SceneSampleCount();
}

//===========================================================================
//
//
//
//===========================================================================

void OpenGLFrameBuffer::BeginFrame()
{
	SetViewportRects(nullptr);
	mViewpoints->Clear();
	
	UpdateBackgroundCache();

	if (GLRenderer != nullptr)
		GLRenderer->BeginFrame();
}

//===========================================================================
//
//	Takes a screenshot
//
//===========================================================================

TArray<uint8_t> OpenGLFrameBuffer::GetScreenshotBuffer(int &pitch, ESSType &color_type, float &gamma)
{
	const auto &viewport = mOutputLetterbox;

	// Grab what is in the back buffer.
	// We cannot rely on SCREENWIDTH/HEIGHT here because the output may have been scaled.
	// OpenGL ES reads GL_RGBA/GL_UNSIGNED_BYTE only (GL_RGB is an error there and left the buffer as it was)
	const int bpp = gl.esversion != 0 ? 4 : 3;
	TArray<uint8_t> pixels;
	pixels.Resize(viewport.width * viewport.height * bpp);
	glPixelStorei(GL_PACK_ALIGNMENT, 1);
	glReadPixels(viewport.left, viewport.top, viewport.width, viewport.height, bpp == 4 ? GL_RGBA : GL_RGB, GL_UNSIGNED_BYTE, &pixels[0]);
	glPixelStorei(GL_PACK_ALIGNMENT, 4);

	// Copy to screenshot buffer:
	int w = SCREENWIDTH;
	int h = SCREENHEIGHT;

	TArray<uint8_t> ScreenshotBuffer(w * h * 3, true);

	float rcpWidth = 1.0f / w;
	float rcpHeight = 1.0f / h;
	for (int y = 0; y < h; y++)
	{
		for (int x = 0; x < w; x++)
		{
			float u = (x + 0.5f) * rcpWidth;
			float v = (y + 0.5f) * rcpHeight;
			int sx = u * viewport.width;
			int sy = v * viewport.height;
			int sindex = (sx + sy * viewport.width) * bpp;
			int dindex = (x + (h - y - 1) * w) * 3;
			ScreenshotBuffer[dindex] = pixels[sindex];
			ScreenshotBuffer[dindex + 1] = pixels[sindex + 1];
			ScreenshotBuffer[dindex + 2] = pixels[sindex + 2];
		}
	}

	pitch = w * 3;
	color_type = SS_RGB;

	// Screenshot should not use gamma correction if it was already applied to rendered image
	gamma = 1;
	if (vid_hdr_active && vid_fullscreen)
		gamma *= 2.2f;
	return ScreenshotBuffer;
}

//===========================================================================
//
// 2D drawing
//
//===========================================================================

void OpenGLFrameBuffer::Draw2D()
{
	if (GLRenderer != nullptr)
	{
		GLRenderer->mBuffers->BindCurrentFB();
		if (GLRenderer->mNext2DCoversScreen)
		{
			// a wipe's frame: drawn over its target's last image, which every frame of the wipe loaded whole
			GLRenderer->mNext2DCoversScreen = false;
			ClearBoundColor();
		}
		::Draw2D(twod, gl_RenderState);
	}
}

void OpenGLFrameBuffer::PostProcessScene(bool swscene, int fixedcm, float flash, const std::function<void()> &afterBloomDrawEndScene2D)
{
	if (!swscene) GLRenderer->mBuffers->BlitSceneToTexture(); // Copy the resulting scene to the current post process texture
	GLRenderer->PostProcessScene(fixedcm, flash, afterBloomDrawEndScene2D);
}

bool OpenGLFrameBuffer::CompileNextShader()
{
	return GLRenderer->mShaderManager->CompileNextShader();
}

int OpenGLFrameBuffer::GetShaderCount()
{
	return GLRenderer && GLRenderer->mShaderManager ? GLRenderer->mShaderManager->StartupProgramCount() : 0;
}

//==========================================================================
//
// OpenGLFrameBuffer :: WipeStartScreen
//
// Called before the current screen has started rendering. This needs to
// save what was drawn the previous frame so that it can be animated into
// what gets drawn this frame.
//
//==========================================================================

FTexture *OpenGLFrameBuffer::WipeStartScreen()
{
	// the frame the wipe starts in goes through the pipeline: WipeEndScreen reads it (a window frame's image is gone
	// with the swap). The start screen itself is the pipeline's last image (FGLRenderer::WindowOutputWanted).
	if (GLRenderer != nullptr) GLRenderer->mForceFrameTarget = true;
	const auto &viewport = screen->mScreenViewport;

	auto tex = new FWrapperTexture(viewport.width, viewport.height, 1);
	tex->GetSystemTexture()->CreateTexture(nullptr, viewport.width, viewport.height, 0, false, "WipeStartScreen");
#ifndef ANDROID
	glFinish();
#endif
	static_cast<FHardwareTexture*>(tex->GetSystemTexture())->Bind(0, false);

	GLRenderer->mBuffers->BindImageFB();	// (not the window of a window frame)
	PassTrace::Mark("WipeStartScreen");
	glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, viewport.left, viewport.top, viewport.width, viewport.height);
	return tex;
}

//==========================================================================
//
// OpenGLFrameBuffer :: WipeEndScreen
//
// The screen we want to animate to has just been drawn.
//
//==========================================================================

void OpenGLFrameBuffer::NextFrameCoversScreen()
{
	if (GLRenderer != nullptr) GLRenderer->mNext2DCoversScreen = true;
}

FTexture *OpenGLFrameBuffer::WipeEndScreen()
{
	GLRenderer->FinishFrameInPipeline();
	const auto &viewport = screen->mScreenViewport;
	auto tex = new FWrapperTexture(viewport.width, viewport.height, 1);
	tex->GetSystemTexture()->CreateTexture(NULL, viewport.width, viewport.height, 0, false, "WipeEndScreen");
#ifndef ANDROID	
	glFinish();
#endif
	static_cast<FHardwareTexture*>(tex->GetSystemTexture())->Bind(0, false);
	GLRenderer->mBuffers->BindImageFB();
	PassTrace::Mark("WipeEndScreen");
	glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, viewport.left, viewport.top, viewport.width, viewport.height);
	return tex;
}

bool OpenGLFrameBuffer::HasNVidiaVRAMExt() { return gl.flags & RFL_NV_MEM; }
bool OpenGLFrameBuffer::HasATIVRAMExt() { return gl.flags & RFL_ATI_MEM; }

}
