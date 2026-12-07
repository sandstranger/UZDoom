/*
** model.cpp
**
** General model handling code
**
**---------------------------------------------------------------------------
**
** Copyright 2005-2016 Christoph Oelckers
** Copyright 2017-2025 GZDoom Maintainers and Contributors
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
*/

#include <stddef.h> // offsetof() macro.

#include "filesystem.h"
#include "cmdlib.h"
#include "sc_man.h"
#include "m_crc32.h"
#include "printf.h"
#include "model_ue1.h"
#include "model_obj.h"
#include "model_md2.h"
#include "model_md3.h"
#include "model_kvx.h"
#include "model_iqm.h"
#include "i_time.h"
#include "voxels.h"
#include "texturemanager.h"
#include "modelrenderer.h"
#include "selaco.h"
#include "c_cvars.h"
#include "i_specialpaths.h"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <string>
#include <system_error>
#include <unordered_map>
#include <vector>

TDeletingArray<FModel*> Models;
TArray<FSpriteModelFrame> SpriteModelFrames;
TMap<const PClass*, FSpriteModelFrame> BaseSpriteModelFrames;


/////////////////////////////////////////////////////////////////////////////

void FlushModels()
{
	for (int i = Models.Size() - 1; i >= 0; i--)
	{
		Models[i]->DestroyVertexBuffer();
	}
}

/////////////////////////////////////////////////////////////////////////////

FModel::FModel()
{
	for (int i = 0; i < NumModelRendererTypes; i++)
		mVBuf[i] = nullptr;
}

FModel::~FModel()
{
	DestroyVertexBuffer();
}

void FModel::DestroyVertexBuffer()
{
	for (int i = 0; i < NumModelRendererTypes; i++)
	{
		delete mVBuf[i];
		mVBuf[i] = nullptr;
	}
	loadState = NONE;
}

void FModel::LoadGeometry(FileSys::FileData* lumpData) {
	I_FatalError("LoadGeometry(FileData) is not implemented for: %s\n", mFileName.GetChars());
}

//===========================================================================
//
// FindGFXFile
//
//===========================================================================

static int FindGFXFile(FString & fn)
{
	int lump = fileSystem.CheckNumForFullName(fn.GetChars());	// if we find something that matches the name plus the extension, return it and do not enter the substitution logic below.
	if (lump != -1) return lump;

	int best = -1;
	auto dot = fn.LastIndexOf('.');
	auto slash = fn.LastIndexOf('/');
	if (dot > slash) fn.Truncate(dot);

	static const char * extensions[] = { ".png", ".jpg", ".tga", ".pcx", nullptr };

	for (const char ** extp=extensions; *extp; extp++)
	{
		lump = fileSystem.CheckNumForFullName((fn + *extp).GetChars());
		if (lump >= best)  best = lump;
	}
	return best;
}


//===========================================================================
//
// LoadSkin
//
//===========================================================================

FTextureID LoadSkin(const char * path, const char * fn)
{
	FString buffer;

	buffer.Format("%s%s", path, fn);

	int texlump = FindGFXFile(buffer);
	const char * const texname = texlump < 0 ? fn : fileSystem.GetFileFullName(texlump);
	return TexMan.CheckForTexture(texname, ETextureType::Any, FTextureManager::TEXMAN_TryAny | FTextureManager::TEXMAN_ForceLookup);
}

//===========================================================================
//
// ModelFrameHash
//
//===========================================================================

int ModelFrameHash(FSpriteModelFrame * smf)
{
	return crc32(0, (const unsigned char *)(&smf->type), offsetof(FSpriteModelFrame, hashnext) - offsetof(FSpriteModelFrame, type));
}

//===========================================================================
//
// FindModel
//
//===========================================================================


//===========================================================================
//
// FindModel's name index: FindModel runs for every model statement of MODELDEF (Selaco: thousands) and searched
// all the models loaded so far by name. Models only grows between InitModels' clears (ResetModelIndex); an
// entry is checked against the model it names before it is used.
//
//===========================================================================

static std::unordered_map<std::string, unsigned> ModelIndex;	// lowercase file name -> Models index
static unsigned ModelIndexCount = 0;							// the models indexed so far

static std::string ModelIndexKey(const FString &name)
{
	std::string key(name.GetChars(), name.Len());
	for (auto &c : key) c = (char)tolower((unsigned char)c);
	return key;
}

void ResetModelIndex()
{
	ModelIndex.clear();
	ModelIndexCount = 0;
}

static int FindLoadedModel(const FString &fullname)
{
	for (int pass = 0; pass < 2; pass++)
	{
		if (ModelIndexCount > Models.Size()) ResetModelIndex();
		for (; ModelIndexCount < Models.Size(); ModelIndexCount++)
		{
			FModel *m = Models[ModelIndexCount];
			if (m != nullptr && m->mFileName.IsNotEmpty())
				ModelIndex.emplace(ModelIndexKey(m->mFileName), ModelIndexCount);	// (the first one, as the search found)
		}
		auto it = ModelIndex.find(ModelIndexKey(fullname));
		if (it == ModelIndex.end()) return -1;
		if (it->second < Models.Size() && Models[it->second] != nullptr && Models[it->second]->mFileName.CompareNoCase(fullname) == 0)
			return (int)it->second;
		ResetModelIndex();	// (stale: index again)
	}
	return -1;
}

//===========================================================================
//
// OBJ model scan cache
//
// An OBJ model is text: all of it was read and parsed at every start (Selaco: ~600 files) to keep its surfaces
// and their skins; the geometry is parsed again for the vertex buffer. What Load keeps (the usemtl names in
// order, the surfaces) is cached per load order (ResourceFilesKey) in <cache>/modelscan; a model found there is
// made from it, its skins looked up in the same order as Parse does. One cache file.
//
//===========================================================================

CVAR(Bool, r_modelscancache, true, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)

namespace
{
	constexpr uint32_t ModelCacheMagic = 0x434D5A55;	// "UZMC"
	constexpr uint32_t ModelCacheVersion = 1;

	struct ModelScanState
	{
		bool active = false;
		FString path;
		std::unordered_map<int, OBJScanRecord> records;
		unsigned calls = 0, known = 0, objCached = 0, objParsed = 0, otherLoaded = 0;
		double cachedMs = 0, parsedMs = 0, otherMs = 0, startMs = 0;
	} ModelScan;

	double ModelScanMs()
	{
		return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
	}

	bool LoadModelScanCache(const FString &path, std::unordered_map<int, OBJScanRecord> &out)
	{
		FILE *f = fopen(path.GetChars(), "rb");
		if (f == nullptr) return false;
		std::vector<uint8_t> data;
		if (fseek(f, 0, SEEK_END) == 0)
		{
			const long size = ftell(f);
			if (size > 0 && fseek(f, 0, SEEK_SET) == 0)
			{
				data.resize((size_t)size);
				if (fread(data.data(), 1, data.size(), f) != data.size()) data.clear();
			}
		}
		fclose(f);

		size_t pos = 0;
		auto get = [&](void *dst, size_t n)
		{
			if (n > data.size() - pos) return false;
			memcpy(dst, data.data() + pos, n);
			pos += n;
			return true;
		};
		auto getString = [&](FString &s)
		{
			uint16_t len = 0;
			if (!get(&len, 2)) return false;
			std::string str(len, '\0');
			if (len > 0 && !get(&str[0], len)) return false;
			s = str.c_str();
			return true;
		};
		uint32_t magic = 0, version = 0, count = 0;
		if (!get(&magic, 4) || !get(&version, 4) || !get(&count, 4) || magic != ModelCacheMagic || version != ModelCacheVersion) return false;
		for (uint32_t i = 0; i < count; i++)
		{
			int32_t lump = -1;
			uint8_t smooth = 0;
			uint16_t names = 0, surfaces = 0;
			OBJScanRecord rec;
			if (!get(&lump, 4) || !get(&smooth, 1) || !get(&names, 2)) return false;
			if (lump < 0 || lump >= fileSystem.GetNumEntries()) return false;
			for (unsigned k = 0; k < names; k++)
			{
				FString name;
				if (!getString(name)) return false;
				rec.mtlNames.Push(name);
			}
			if (!get(&surfaces, 2)) return false;
			for (unsigned k = 0; k < surfaces; k++)
			{
				int32_t mtl = 0;
				uint32_t faces = 0, start = 0;
				if (!get(&mtl, 4) || !get(&faces, 4) || !get(&start, 4)) return false;
				if (mtl != -2 && (mtl < 0 || mtl >= (int)names)) return false;
				rec.surfaceMtl.Push(mtl);
				rec.numFaces.Push(faces);
				rec.faceStart.Push(start);
			}
			rec.hasSmoothGroups = smooth != 0;
			out[lump] = std::move(rec);
		}
		return pos == data.size();
	}

	bool WriteModelScanCache(const FString &path)
	{
		std::vector<uint8_t> data;
		auto put = [&](const void *src, size_t n) { data.insert(data.end(), (const uint8_t *)src, (const uint8_t *)src + n); };
		auto putString = [&](const FString &s)
		{
			const uint16_t len = (uint16_t)std::min<size_t>(s.Len(), 0xffff);
			put(&len, 2);
			put(s.GetChars(), len);
		};
		uint32_t count = 0;
		std::vector<uint8_t> body;
		std::swap(data, body);
		for (unsigned i = 0; i < Models.Size(); i++)
		{
			auto obj = dynamic_cast<FOBJModel *>(Models[i]);
			OBJScanRecord rec;
			if (obj == nullptr || !obj->GetScanRecord(rec) || obj->mFileName.IsEmpty()) continue;
			const int32_t lump = fileSystem.CheckNumForFullName(obj->mFileName.GetChars());
			if (lump < 0 || rec.mtlNames.Size() > 0xffff || rec.surfaceMtl.Size() > 0xffff) continue;
			const uint8_t smooth = rec.hasSmoothGroups ? 1 : 0;
			const uint16_t names = (uint16_t)rec.mtlNames.Size(), surfaces = (uint16_t)rec.surfaceMtl.Size();
			put(&lump, 4);
			put(&smooth, 1);
			put(&names, 2);
			for (auto &name : rec.mtlNames) putString(name);
			put(&surfaces, 2);
			for (unsigned k = 0; k < surfaces; k++)
			{
				const int32_t mtl = rec.surfaceMtl[k];
				const uint32_t faces = rec.numFaces[k], start = rec.faceStart[k];
				put(&mtl, 4);
				put(&faces, 4);
				put(&start, 4);
			}
			count++;
		}
		std::swap(data, body);
		const uint32_t magic = ModelCacheMagic, version = ModelCacheVersion;
		put(&magic, 4);
		put(&version, 4);
		put(&count, 4);
		data.insert(data.end(), body.begin(), body.end());

		// One cache: the files of other load orders go
		const std::filesystem::path file(path.GetChars());
		std::error_code ec;
		std::filesystem::create_directories(file.parent_path(), ec);
		for (std::filesystem::directory_iterator it(file.parent_path(), ec), end; !ec && it != end; it.increment(ec))
		{
			if (it->path().filename() != file.filename())
			{
				std::error_code ec2;
				std::filesystem::remove(it->path(), ec2);
			}
		}
		const FString tmp = path + ".tmp";
		FILE *f = fopen(tmp.GetChars(), "wb");
		if (f == nullptr) return false;
		bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
		ok = fclose(f) == 0 && ok;
		if (ok)
		{
			remove(path.GetChars());
			ok = rename(tmp.GetChars(), path.GetChars()) == 0;
		}
		if (!ok) remove(tmp.GetChars());
		return ok;
	}
}

void BeginModelScanCache()
{
	ModelScan = ModelScanState();
	ModelScan.startMs = ModelScanMs();
	if (!r_modelscancache) return;
	ModelScan.active = true;
	ModelScan.path = M_GetCachePath(true) + "/modelscan/" + ResourceFilesKey(ModelCacheVersion) + ".bin";
	if (!LoadModelScanCache(ModelScan.path, ModelScan.records))
		ModelScan.records.clear();
}

void EndModelScanCache()
{
	const char *state = !ModelScan.active ? "off" : ModelScan.objParsed == 0 ? "used" : WriteModelScanCache(ModelScan.path) ? "written" : "not written";
	if (g_SelacoMode)
	{
		const double other = ModelScanMs() - ModelScan.startMs - ModelScan.cachedMs - ModelScan.parsedMs - ModelScan.otherMs;
		Printf(TEXTCOLOR_GOLD "  models: %u FindModel calls (%u already loaded), OBJ %u from the scan cache %.0f ms, %u parsed %.0f ms, other formats %u %.0f ms, MODELDEF and the rest %.0f ms, scan cache %s\n",
			ModelScan.calls, ModelScan.known, ModelScan.objCached, ModelScan.cachedMs, ModelScan.objParsed, ModelScan.parsedMs,
			ModelScan.otherLoaded, ModelScan.otherMs, other, state);
	}
	ModelScan.active = false;
	ModelScan.records.clear();
}

unsigned FindModel(const char * path, const char * modelfile, bool silent)
{
	FModel * model = nullptr;
	FString fullname;

	if (path) fullname.Format("%s%s", path, modelfile);
	else fullname = modelfile;
	int lump = fileSystem.CheckNumForFullName(fullname.GetChars());

	if (lump<0)
	{
		Printf(PRINT_HIGH, "FindModel: '%s' not found\n", fullname.GetChars());
		return -1;
	}

	ModelScan.calls++;
	const int loaded = FindLoadedModel(fullname);
	if (loaded >= 0)
	{
		ModelScan.known++;
		return loaded;
	}

	auto len = fileSystem.FileLength(lump);
	if (len >= 0x80000000ll)
	{
		Printf(PRINT_HIGH, "LoadModel: File to large: '%s'\n", fullname.GetChars());
		return -1;
	}

	// An OBJ model in the scan cache: made from it without reading the file (see above)
	const bool isObj = (size_t)fullname.LastIndexOf(".obj") == fullname.Len() - 4 &&
		(size_t)fullname.LastIndexOf("_d.3d") != fullname.Len() - 5 && (size_t)fullname.LastIndexOf("_a.3d") != fullname.Len() - 5;
	const double loadStart = ModelScanMs();
	if (isObj && ModelScan.active)
	{
		auto cached = ModelScan.records.find(lump);
		if (cached != ModelScan.records.end())
		{
			auto obj = new FOBJModel;
			obj->LoadFromScanRecord(path, lump, cached->second);
			obj->mFileName = fullname;
			obj->mFilePath = {path, modelfile};
			ModelScan.objCached++;
			ModelScan.cachedMs += ModelScanMs() - loadStart;
			return Models.Push(obj);
		}
	}

	auto lumpd = fileSystem.ReadFile(lump);
	const char * buffer = lumpd.string();

	if ( (size_t)fullname.LastIndexOf("_d.3d") == fullname.Len()-5 )
	{
		FString anivfile = fullname.GetChars();
		anivfile.Substitute("_d.3d","_a.3d");
		if ( fileSystem.CheckNumForFullName(anivfile.GetChars()) > 0 )
		{
			model = new FUE1Model;
		}
	}
	else if ( (size_t)fullname.LastIndexOf("_a.3d") == fullname.Len()-5 )
	{
		FString datafile = fullname.GetChars();
		datafile.Substitute("_a.3d","_d.3d");
		if ( fileSystem.CheckNumForFullName(datafile.GetChars()) > 0 )
		{
			model = new FUE1Model;
		}
	}
	else if ( (size_t)fullname.LastIndexOf(".obj") == fullname.Len() - 4 )
	{
		model = new FOBJModel;
	}
	else if (!memcmp(buffer, "DMDM", 4))
	{
		model = new FDMDModel;
	}
	else if (!memcmp(buffer, "IDP2", 4))
	{
		model = new FMD2Model;
	}
	else if (!memcmp(buffer, "IDP3", 4))
	{
		model = new FMD3Model;
	}
	else if (!memcmp(buffer, "INTERQUAKEMODEL\0", 16))
	{
		model = new IQMModel;
	}

	if (model != nullptr)
	{
		if (!model->Load(path, lump, buffer, (int)len))
		{
			delete model;
			return -1;
		}
		if (isObj)
		{
			ModelScan.objParsed++;
			ModelScan.parsedMs += ModelScanMs() - loadStart;
		}
		else
		{
			ModelScan.otherLoaded++;
			ModelScan.otherMs += ModelScanMs() - loadStart;
		}
	}
	else
	{
		// try loading as a voxel
		FVoxel *voxel = R_LoadKVX(lump);
		if (voxel != nullptr)
		{
			model = new FVoxelModel(voxel, true);
		}
		else
		{
			Printf(PRINT_HIGH, "LoadModel: Unknown model format in '%s'\n", fullname.GetChars());
			return -1;
		}
	}
	// The vertex buffer cannot be initialized here because this gets called before OpenGL is initialized
	model->mFileName = fullname;
	model->mFilePath = {path, modelfile};
	return Models.Push(model);
}
