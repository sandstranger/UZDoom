/*
** image.cpp
**
** The base texture class
**
**---------------------------------------------------------------------------
**
** Copyright 2004-2016 Marisa Heit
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

#include <climits>
#include <cstring>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include "basics.h"
#include "bitmap.h"
#include "cmdlib.h"
#include "files.h"
#include "filesystem.h"
#include "fs_files.h"
#include "fs_filesystem.h"
#include "image.h"
#include "palettecontainer.h"
#include "printf.h"
#include "files.h"
#include "resourcefile.h"

struct PalEntry;

FMemArena ImageArena(32768);
TArray<FImageSource *>FImageSource::ImageForLump;
int FImageSource::NextID;
static PrecacheInfo precacheInfo;

struct PrecacheDataPaletted
{
	PalettedPixels Pixels;
	int RefCount;
	int ImageID;
	int Frame;
};

struct PrecacheDataRgba
{
	FBitmap Pixels;
	int TransInfo;
	int RefCount;
	int ImageID;
	int Frame;
};

// TMap doesn't handle this kind of data well.  std::map neither. The linear search is still faster, even for a few 100 entries because it doesn't have to access the heap as often..
TArray<PrecacheDataPaletted> precacheDataPaletted;
TArray<PrecacheDataRgba> precacheDataRgba;

//===========================================================================
//
// Decode ahead (FImageSource::BeginDecodeAhead): worker threads decode the listed images in their order, as far
// ahead of the main thread as the memory budget lets them; GetCachedBitmap (on the thread that began it) takes them.
// Every state change is under the lock.
//
//===========================================================================

namespace
{
	uint64_t DecodeAheadNow()
	{
		return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
	}

	struct DecodeAheadItem
	{
		enum { Waiting, Decoding, Decoded, Failed, Done };
		FImageSource *image = nullptr;
		int uses = 0;			// (GetCachedBitmap calls still to serve)
		int state = Waiting;
		FBitmap pixels;
		int trans = 0;
	};

	struct DecodeAhead
	{
		std::unique_ptr<DecodeAheadItem[]> items;
		unsigned count = 0;
		std::unordered_map<int, unsigned> index;	// image ID -> item (not changed while the workers run)
		std::vector<std::thread> threads;
		std::thread::id owner;
		std::mutex lock;
		std::condition_variable changed;
		unsigned next = 0;			// the first item no worker took yet
		size_t heldBytes = 0;		// decoded and not taken + being decoded (with the PNG's raw rows)
		size_t budget = 0;
		bool stop = false;
		FImageSource::DecodeAheadStats stats;
		uint64_t decodeNS = 0, waitNS = 0;

		static size_t DecodingBytes(const DecodeAheadItem &it) { return (size_t)it.image->GetWidth() * it.image->GetHeight() * 8; }
		static size_t DecodedBytes(const DecodeAheadItem &it) { return (size_t)it.image->GetWidth() * it.image->GetHeight() * 4; }

		void Worker()
		{
			for (;;)
			{
				DecodeAheadItem *it = nullptr;
				{
					std::unique_lock<std::mutex> l(lock);
					for (;;)
					{
						while (next < count && items[next].state != DecodeAheadItem::Waiting) next++;
						if (stop || next >= count) return;
						// (always one at a time when nothing is held, however large)
						if (heldBytes == 0 || heldBytes + DecodingBytes(items[next]) <= budget) break;
						changed.wait(l);
					}
					it = &items[next++];
					it->state = DecodeAheadItem::Decoding;
					heldBytes += DecodingBytes(*it);
				}
				const uint64_t t0 = DecodeAheadNow();
				FBitmap bmp;
				int trans = 0;
				bool ok = true;
				try
				{
					bmp.Create(it->image->GetWidth(), it->image->GetHeight());
					trans = it->image->CopyPixels(&bmp, FImageSource::normal, 0);
				}
				catch (...)
				{
					ok = false;	// (the main thread decodes it itself and gets the error there, as without this)
				}
				const uint64_t t1 = DecodeAheadNow();
				{
					std::lock_guard<std::mutex> l(lock);
					heldBytes -= DecodingBytes(*it);
					decodeNS += t1 - t0;
					if (ok)
					{
						it->pixels = std::move(bmp);
						it->trans = trans;
						it->state = DecodeAheadItem::Decoded;
						heldBytes += DecodedBytes(*it);
						stats.decoded++;
					}
					else it->state = DecodeAheadItem::Failed;
				}
				changed.notify_all();
			}
		}

		// GetCachedBitmap's (normal, frame 0) for image: true with its pixels, false: decode it as usual
		bool Take(FImageSource *image, FBitmap &ret, int &trans)
		{
			if (std::this_thread::get_id() != owner) return false;
			auto found = index.find(image->GetId());
			if (found == index.end()) return false;
			DecodeAheadItem &it = items[found->second];
			std::unique_lock<std::mutex> l(lock);
			if (it.state == DecodeAheadItem::Waiting)
			{
				// no worker got to it yet: the caller decodes it (the further uses are not served either)
				it.state = DecodeAheadItem::Done;
				return false;
			}
			if (it.state == DecodeAheadItem::Decoding)
			{
				const uint64_t t0 = DecodeAheadNow();
				changed.wait(l, [&] { return it.state != DecodeAheadItem::Decoding; });
				waitNS += DecodeAheadNow() - t0;
				stats.waited++;
			}
			if (it.state != DecodeAheadItem::Decoded) return false;
			trans = it.trans;
			stats.taken++;
			if (--it.uses > 0)
			{
				ret.Copy(it.pixels, true);	// (an own copy for every use, as a decode gives)
			}
			else
			{
				ret = std::move(it.pixels);
				it.state = DecodeAheadItem::Done;
				heldBytes -= DecodedBytes(it);
				l.unlock();
				changed.notify_all();
			}
			return true;
		}
	};

	DecodeAhead *decodeAhead;
}

void FImageSource::BeginDecodeAhead(const TArray<FImageSource *> &images)
{
	EndDecodeAhead();
	auto da = std::make_unique<DecodeAhead>();
	std::vector<FImageSource *> order;
	for (auto image : images)
	{
		if (image == nullptr || !image->CopiesPixelsOnAnyThread() || image->IsGPUOnly() || image->NumOfFrames != 1 ||
			image->Width <= 0 || image->Height <= 0) continue;
		auto ins = da->index.emplace(image->ImageID, (unsigned)order.size());
		if (ins.second) order.push_back(image);
	}
	da->stats.listed = (unsigned)order.size();
	if (order.empty()) return;
	da->count = (unsigned)order.size();
	da->items.reset(new DecodeAheadItem[da->count]);
	for (unsigned i = 0; i < da->count; i++) da->items[i].image = order[i];
	for (auto image : images)
	{
		auto found = image != nullptr ? da->index.find(image->ImageID) : da->index.end();
		if (found != da->index.end()) da->items[found->second].uses++;
	}
	// (32-bit: the whole process lives in 4 GB of address space)
	da->budget = sizeof(void *) == 4 ? (size_t)96 << 20 : (size_t)256 << 20;
	da->owner = std::this_thread::get_id();
	const unsigned cores = std::max(1u, std::thread::hardware_concurrency());
	const unsigned threads = std::min({ da->count, std::max(1u, cores - 1), 6u });
	da->stats.threads = threads;
	decodeAhead = da.release();
	for (unsigned i = 0; i < threads; i++) decodeAhead->threads.emplace_back([] { decodeAhead->Worker(); });
}

FImageSource::DecodeAheadStats FImageSource::EndDecodeAhead()
{
	DecodeAheadStats stats;
	if (decodeAhead == nullptr) return stats;
	std::unique_ptr<DecodeAhead> da(decodeAhead);
	{
		std::lock_guard<std::mutex> l(da->lock);
		da->stop = true;
	}
	da->changed.notify_all();
	for (auto &t : da->threads) t.join();
	decodeAhead = nullptr;
	stats = da->stats;
	stats.decodeMs = da->decodeNS / 1e6;
	stats.waitMs = da->waitNS / 1e6;
	return stats;
}

//===========================================================================
//
// the default just returns an empty texture.
//
//===========================================================================

PalettedPixels FImageSource::CreatePalettedPixels(int conversion, int frame)
{
	PalettedPixels Pixels(Width * Height);
	memset(Pixels.Data(), 0, Width * Height);
	return Pixels;
}

PalettedPixels FImageSource::GetCachedPalettedPixels(int conversion, int frame)
{
	PalettedPixels ret;

	auto imageID = ImageID;

	// Do we have this image in the cache?
	unsigned index = conversion != normal? UINT_MAX : precacheDataPaletted.FindEx([=](PrecacheDataPaletted &entry) { return entry.ImageID == imageID && entry.Frame == frame; });
	if (index < precacheDataPaletted.Size())
	{
		auto cache = &precacheDataPaletted[index];

		if (cache->RefCount > 1)
		{
			ret.Pixels.Set(cache->Pixels.Data(), cache->Pixels.Size());
			cache->RefCount--;
		}
		else if (cache->Pixels.Size() > 0)
		{
			ret = std::move(cache->Pixels);
			precacheDataPaletted.Delete(index);
		}
		else
		{
			//Printf("something bad happened for %s, refcount = %d\n", name.GetChars(), cache->RefCount);
		}
	}
	else
	{
		// The image wasn't cached. Now there's two possibilities:
		auto info = precacheInfo.CheckKey(ImageID);
		if (!info || info->second <= 1 || conversion != normal)
		{
			// This is either the only copy needed or some access outside the caching block. In these cases create a new one and directly return it.
			return CreatePalettedPixels(conversion, frame);
		}
		else
		{
			// This is the first time it gets accessed and needs to be placed in the cache.
			PrecacheDataPaletted *pdp = &precacheDataPaletted[precacheDataPaletted.Reserve(1)];

			pdp->ImageID = imageID;
			pdp->RefCount = info->second - 1;
			info->second = 0;
			pdp->Pixels = CreatePalettedPixels(normal, frame);
			ret.Pixels.Set(pdp->Pixels.Data(), pdp->Pixels.Size());
		}
	}
	return ret;
}

TArray<uint8_t> FImageSource::GetPalettedPixels(int conversion, int frame)
{
	auto pix = GetCachedPalettedPixels(conversion, frame);
	if (pix.ownsPixels())
	{
		// return the pixel store of the returned data directly if this was the last reference.
		auto array = std::move(pix.PixelStore);
		return array;
	}
	else
	{
		// If there are pending references, make a copy.
		TArray<uint8_t> array(pix.Pixels.Size(), true);
		memcpy(array.Data(), pix.Pixels.Data(), array.Size());
		return array;
	}
}



//===========================================================================
//
// FImageSource::CopyPixels
//
// this is the generic case that can handle
// any properly implemented texture for software rendering.
// Its drawback is that it is limited to the base palette which is
// why all classes that handle different palettes should subclass this
// method
//
//===========================================================================

int FImageSource::CopyPixels(FBitmap *bmp, int conversion, int frame)
{
	if (conversion == luminance) conversion = normal;	// luminance images have no use as an RGB source.
	PalEntry *palette = GPalette.BaseColors;

	auto ppix = CreatePalettedPixels(conversion, frame);
	bmp->CopyPixelData(0, 0, ppix.Data(), Width, Height, Height, 1, FBitmap::Transform::NONE, palette, nullptr);
	return 0;
}

int FImageSource::CopyTranslatedPixels(FBitmap *bmp, const PalEntry *remap, int frame)
{
	auto ppix = CreatePalettedPixels(normal, frame);
	bmp->CopyPixelData(0, 0, ppix.Data(), Width, Height, Height, 1, FBitmap::Transform::NONE, remap, nullptr);
	return 0;
}

// @Cockatrice: Thread safe(ish) version of CopyPixels. 
// Default does not do much
int FImageSource::ReadPixels(FImageLoadParams *params, FBitmap *bmp)
{
	/*if (conversion == luminance) conversion = normal;	// luminance images have no use as an RGB source.
	PalEntry *palette = GPalette.BaseColors;
	auto ppix = CreatePalettedPixels(conversion);
	bmp->CopyPixelData(0, 0, ppix.Data(), Width, Height, Height, 1, 0, palette, nullptr);*/

	return 0;
}

int FImageSource::ReadPixels(FileReader *reader, FBitmap *bmp, int conversion) {
	return 0;
}

// @Cockatrice: Thread safe(ish) version of CopyTranslatedPixels
int FImageSource::ReadTranslatedPixels(FileReader *reader, FBitmap *bmp, const PalEntry *remap, int conversion)
{
	// TODO: It
	return 0;
}

// @Cockatrice: This should only ever be used for textures that are in a GPU readable compressed format
int FImageSource::ReadCompressedPixels(FileReader* reader, unsigned char** data, size_t& size, size_t& unitSize, int& mipLevels) {
	FString lumpname = fileSystem.GetFileFullName(SourceLump);
	I_FatalError("FImageSource::ReadCompressedPixels() was called on an image source that does not support it! (%s)", lumpname.GetChars());
	return 0;
}

// Call this on the main thread to prepare params for a background thread load
// convoluted I know, but some formats require more information than others
// Default version should work for some formats like PNG
FImageLoadParams *FImageSource::NewLoaderParams(int conversion, int translation, FRemapTable *remap) {
	FImageLoadParams *il = new FImageLoadParams();
	il->lump = SourceLump;
	il->conversion = conversion;
	il->translation = translation;
	il->remap = remap;

	return il;
}


bool FImageSource::SerializeForTextureDef(FILE* fp, FString& name, int useType, FGameTexture* gameTex) {
	const char* fullName = fileSystem.GetFileFullName(SourceLump, false);
	fprintf(fp, "%d:%s:%s:%d:%dx%d:%dx%d\n", 999, name.GetChars(), fullName != NULL ? fullName : "-", useType, Width, Height, LeftOffset, TopOffset);
	return true;
}

int FImageSource::DeSerializeFromTextureDef(FileReader &fr) {
	int fileType = 0, useType = 0;
	char id[9], path[1024];
	char str[1800];

	if (fr.Gets(str, 1800)) {
		int count = sscanf(str,
			"%d:%8[^:]:%1023[^:]:%d:%dx%d:%dx%d",
			&fileType, id, path, &useType, &Width, &Height, &LeftOffset, &TopOffset
		);

		return (int)(count == 8);
	}

	return 0;
}


//==========================================================================
//
//
//
//==========================================================================

FBitmap FImageSource::GetCachedBitmap(const PalEntry *remap, int conversion, int *ptrans, int frame)
{
	FBitmap ret;

	int trans = -1;
	auto imageID = ImageID;

	if (NumOfFrames == 1 && frame == 1)
	{
		frame = 0;
	}

	if (remap != nullptr)
	{
		// Remapped images are never run through the cache because they would complicate matters too much for very little gain.
		// Translated images are normally sprites which normally just consist of a single image and use no composition.
		// Additionally, since translation requires the base palette, the really time consuming stuff will never be subjected to it.
		ret.Create(Width, Height);
		trans = CopyTranslatedPixels(&ret, remap, frame);
	}
	else
	{
		if (conversion == luminance) conversion = normal;	// luminance has no meaning for true color.
		if (decodeAhead != nullptr && conversion == normal && frame == 0 && decodeAhead->Take(this, ret, trans))
		{
			if (ptrans) *ptrans = trans;
			return ret;
		}
		// Do we have this image in the cache?
		unsigned index = conversion != normal? UINT_MAX : precacheDataRgba.FindEx([=](PrecacheDataRgba &entry) { return entry.ImageID == imageID && entry.Frame == frame; });
		if (index < precacheDataRgba.Size())
		{
			auto cache = &precacheDataRgba[index];

			trans = cache->TransInfo;
			if (cache->RefCount > 1)
			{
				//Printf("returning reference to %s, refcount = %d\n", name.GetChars(), cache->RefCount);
				ret.Copy(cache->Pixels, false);
				cache->RefCount--;
			}
			else if (cache->Pixels.GetPixels())
			{
				//Printf("returning contents of %s, refcount = %d\n", name.GetChars(), cache->RefCount);
				ret = std::move(cache->Pixels);
				precacheDataRgba.Delete(index);
			}
			else
			{
				// This should never happen if the function is implemented correctly
				//Printf("something bad happened for %s, refcount = %d\n", name.GetChars(), cache->RefCount);
				ret.Create(Width, Height);
				trans = CopyPixels(&ret, normal, frame);
			}
		}
		else
		{
			// The image wasn't cached. Now there's two possibilities:
			auto info = precacheInfo.CheckKey(ImageID);
			if (!info || info->first <= 1 || conversion != normal)
			{
				// This is either the only copy needed or some access outside the caching block. In these cases create a new one and directly return it.
				//Printf("returning fresh copy of %s\n", name.GetChars());
				ret.Create(Width, Height);
				trans = CopyPixels(&ret, conversion, frame);
			}
			else
			{
				//Printf("creating cached entry for %s, refcount = %d\n", name.GetChars(), info->first);
				// This is the first time it gets accessed and needs to be placed in the cache.
				PrecacheDataRgba *pdr = &precacheDataRgba[precacheDataRgba.Reserve(1)];

				pdr->ImageID = imageID;
				pdr->Frame = frame;
				pdr->RefCount = info->first - 1;
				info->first = 0;
				pdr->Pixels.Create(Width, Height);
				trans = pdr->TransInfo = CopyPixels(&pdr->Pixels, normal, frame);
				ret.Copy(pdr->Pixels, false);
			}
		}
	}
	if (ptrans) *ptrans = trans;
	return ret;
}

//==========================================================================
//
//
//
//==========================================================================

void FImageSource::CollectForPrecache(PrecacheInfo &info, bool requiretruecolor)
{
	auto val = info.CheckKey(ImageID);
	bool tc = requiretruecolor;
	if (val)
	{
		val->first += tc;
		val->second += !tc;
	}
	else
	{
		auto pair = std::make_pair(tc, !tc);
		info.Insert(ImageID, pair);
	}
}

void FImageSource::BeginPrecaching()
{
	precacheInfo.Clear();
}

void FImageSource::EndPrecaching()
{
	precacheDataPaletted.Clear();
	precacheDataRgba.Clear();
}

void FImageSource::RegisterForPrecache(FImageSource *img, bool requiretruecolor)
{
	if (img)
		img->CollectForPrecache(precacheInfo, requiretruecolor);
}

//==========================================================================
//
//
//
//==========================================================================

typedef FImageSource* (*CreateFunc)(FileReader & file, int lumpnum);
typedef FImageSource* (*MakeFunc)(FileReader& fr, int lumpnum, bool* hasExtraInfo);

struct TexCreateInfo
{
	CreateFunc TryCreate;
	bool checkflat;
};

FImageSource *IMGZImage_TryCreate(FileReader &, int lumpnum);
FImageSource *PNGImage_TryCreate(FileReader &, int lumpnum);
FImageSource *DDSImage_TryCreate(FileReader &, int lumpnum);
FImageSource *PCXImage_TryCreate(FileReader &, int lumpnum);
FImageSource *TGAImage_TryCreate(FileReader &, int lumpnum);
FImageSource *StbImage_TryCreate(FileReader &, int lumpnum);
FImageSource *QOIImage_TryCreate(FileReader &, int lumpnum);
FImageSource *WebPImage_TryCreate(FileReader &, int lumpnum);
FImageSource *AnmImage_TryCreate(FileReader &, int lumpnum);
FImageSource *RawPageImage_TryCreate(FileReader &, int lumpnum);
FImageSource *FlatImage_TryCreate(FileReader &, int lumpnum);
FImageSource *PatchImage_TryCreate(FileReader &, int lumpnum);
FImageSource *EmptyImage_TryCreate(FileReader &, int lumpnum);
FImageSource *AutomapImage_TryCreate(FileReader &, int lumpnum);
FImageSource *StartupPageImage_TryCreate(FileReader &, int lumpnum);


FImageSource* PNGImage_TryMake(FileReader& fr, int lumpnum, bool* hasExtraInfo);
//FImageSource* JPEGImage_TryMake(FileReader& fr, int lumpnum, bool* hasExtraInfo);
FImageSource* DDSImage_TryMake(FileReader& fr, int lumpnum, bool* hasExtraInfo);
//FImageSource* DDSImage_TryMake(const char* str, int lumpnum);
//FImageSource* PCXImage_TryMake(const char* str, int lumpnum);
//FImageSource* TGAImage_TryMake(const char* str, int lumpnum);
//FImageSource* FlatImage_TryMake(const char* str, int lumpnum);
//FImageSource* PatchImage_TryMake(const char* str, int lumpnum);
//FImageSource* EmptyImage_TryMake(const char* str, int lumpnum);
//FImageSource* StartupPageImage_TryMake(const char* str, int lumpnum);
//FImageSource* AutomapImage_TryMake(const char* str, int lumpnum);


// Examines the lump contents to decide what type of texture to create,
// and creates the texture.
FImageSource * FImageSource::GetImage(int lumpnum, bool isflat)
{
	static TexCreateInfo CreateInfo[] = {
		//{ IMGZImage_TryCreate,			false },
		{ PNGImage_TryCreate,			false },
		{ DDSImage_TryCreate,			false },
		//{ PCXImage_TryCreate,			false },
		//{ StbImage_TryCreate,			false },
		{ QOIImage_TryCreate, 			false },
		{ WebPImage_TryCreate,			false },
		{ TGAImage_TryCreate,			false },
		//{ AnmImage_TryCreate,			false },
		{ StartupPageImage_TryCreate,	false },
		//{ RawPageImage_TryCreate,		false },
		{ FlatImage_TryCreate,			true },	// flat detection is not reliable, so only consider this for real flats.
		{ PatchImage_TryCreate,			false },
		{ EmptyImage_TryCreate,			false },
		{ AutomapImage_TryCreate,		false },
	};

	if (lumpnum == -1) return nullptr;

	unsigned size = ImageForLump.Size();
	if (size <= (unsigned)lumpnum)
	{
		// Hires textures can be added dynamically to the end of the lump array, so this must be checked each time.
		ImageForLump.Resize(lumpnum + 1);
		for (; size < ImageForLump.Size(); size++) ImageForLump[size] = nullptr;
	}
	// An image for this lump already exists. We do not need another one.
	if (ImageForLump[lumpnum] != nullptr) return ImageForLump[lumpnum];

	// (a PNG or DDS image, the same as the one below, from the first bytes of the lump kept from an earlier start)
	if (HeaderCacheLookup != nullptr)
	{
		if (FImageSource *image = HeaderCacheLookup(lumpnum))
		{
			ImageForLump[lumpnum] = image;
			return image;
		}
	}

	auto data = fileSystem.OpenFileReader(lumpnum);
	if (!data.isOpen())
		return nullptr;

	for (size_t i = 0; i < countof(CreateInfo); i++)
	{
		if (!CreateInfo[i].checkflat || isflat)
		{
			auto image = CreateInfo[i].TryCreate(data, lumpnum);
			if (image != nullptr)
			{
				ImageForLump[lumpnum] = image;
				if (ScanCaptureHook != nullptr) ScanCaptureHook(image, data, lumpnum);
				return image;
			}
		}
	}
	return nullptr;
}


void (*FImageSource::ScanCaptureHook)(FImageSource *image, FileReader &data, int lumpnum) = nullptr;
FImageSource *(*FImageSource::HeaderCacheLookup)(int lumpnum) = nullptr;

// (see ScanCacheType; null when the bytes do not make that type of image)
FImageSource *FImageSource::MakeFromScanCache(int lumpnum, int type, const uint8_t *header, size_t size)
{
	if (lumpnum < 0 || header == nullptr || size == 0) return nullptr;
	FileReader data;
	if (!data.OpenMemory(header, (FileReader::Size)size)) return nullptr;
	FImageSource *image = type == 1 ? PNGImage_TryCreate(data, lumpnum) : type == 2 ? DDSImage_TryCreate(data, lumpnum) : nullptr;
	return image != nullptr && image->ScanCacheType() == type ? image : nullptr;
}

// (registered for the lump as GetImage does)
FImageSource *FImageSource::CreateFromScanCache(int lumpnum, int type, const uint8_t *header, size_t size)
{
	if (lumpnum < 0 || header == nullptr || size == 0) return nullptr;

	unsigned count = ImageForLump.Size();
	if (count <= (unsigned)lumpnum)
	{
		ImageForLump.Resize(lumpnum + 1);
		for (; count < ImageForLump.Size(); count++) ImageForLump[count] = nullptr;
	}
	if (ImageForLump[lumpnum] != nullptr) return ImageForLump[lumpnum];

	FImageSource *image = MakeFromScanCache(lumpnum, type, header, size);
	if (image == nullptr) return nullptr;
	ImageForLump[lumpnum] = image;
	return image;
}


FImageSource* FImageSource::CreateImageFromDef(FileReader& fr, int filetype, int lumpnum, bool *hasExtraInfo)
{
	static MakeFunc MakeInfo[] = {
		//IMGZImage_TryMake
		PNGImage_TryMake,
		//JPEGImage_TryMake,
		DDSImage_TryMake,
		//DDSImage_TryMake,
		//PCXImage_TryMake,
		//StbImage_TryMake,
		//TGAImage_TryMake,
		//AnmImage_TryMake,
		//StartupPageImage_TryMake,
		//RawPageImage_TryMake,
		//FlatImage_TryMake,
		//PatchImage_TryMake,
		//EmptyImage_TryMake,
		//AutomapImage_TryMake
	};

	if (lumpnum == -1) 
		return nullptr;

	unsigned size = ImageForLump.Size();
	if (size <= (unsigned)lumpnum)
	{
		// Hires textures can be added dynamically to the end of the lump array, so this must be checked each time.
		ImageForLump.Resize(lumpnum + 1);
		for (; size < ImageForLump.Size(); size++) ImageForLump[size] = nullptr;
	}

	// An image for this lump already exists. We do not need another one.
	if (ImageForLump[lumpnum] != nullptr) {
		// Skip the next line
		char buf[1800];
		fr.Gets(buf, 1800);	// Ignore results
		return ImageForLump[lumpnum];
	}

	// Use the specified type to create an empty image of that type
	auto image = MakeInfo[filetype](fr, lumpnum, hasExtraInfo);

	if (image != nullptr) {
		ImageForLump[lumpnum] = image;
	}

	return image;
}