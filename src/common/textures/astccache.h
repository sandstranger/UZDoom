#pragma once

#include <stddef.h>
#include <stdint.h>
#include <vector>

// The ASTC chains (bctranscode.cpp: BC images transcoded, uncompressed images compressed) kept so that an image is
// compressed once: in RAM (LRU) and on disk (the cache folder, <hash>.astc, written by a thread). Thread safe (the
// texture loader threads use it).
namespace ASTCCache
{
	// Whether the cache is on (gl_texture_astc_cache; the Android launcher: setTextureCacheData)
	bool Enabled();
	// The key of an image's ASTC chain: its data (a whole BC mip chain or the BGRA pixels), size, format and levels,
	// the ASTC format made of it (it names the footprint) and the encoder's revision and settings
	uint64_t Hash(const void *data, size_t size, int w, int h, int format, int mips, int astcFormat);
	// The cached chain (RAM first, then disk - put in RAM then): size bytes copied to out
	bool Get(uint64_t hash, void *out, size_t size);
	// A new chain: kept in RAM and queued for the disk
	void Put(uint64_t hash, const void *astc, size_t size);
	// Forced ASTC for the uncompressed textures on OpenGL ES (the launcher: setForceASTCTextures; off by default)
	bool ForceAll();
	// The chain (levels) of astcFormat of a BGRA image: from the cache, or compressed (bctranscode) and cached;
	// chainHash: the chain's key in the cache (0: the cache is off). False: nothing to upload (out empty).
	bool EncodeBGRA(const uint8_t *bgra, int w, int h, int levels, int astcFormat, std::vector<uint8_t> &out, uint64_t *chainHash = nullptr);
	// The ASTC chain of astcFormat of a BC chain (the DDS layout, numMips levels): from the cache, or transcoded
	// (bctranscode) and cached. Returns the levels the chain has (0: none, out empty); chainHash as above.
	int TranscodeBC(const uint8_t *data, size_t size, int w, int h, int numMips, int bcFormat, int astcFormat,
		std::vector<uint8_t> &out, uint64_t *chainHash = nullptr);

	// By source: an upload made from one archive entry (a PNG's ASTC chain, a DDS's transcode) recorded under a key
	// of the entry - the archive's path, size and time, the entry's name and size - and of all else the upload
	// depends on (params), as a small record naming its chain in the cache (<folder>/source/<key>.src). The next
	// upload takes the chain without reading the entry, let alone decoding or hashing it.
	struct SourceRecord
	{
		uint64_t chainHash = 0, chainSize = 0;			// the chain (Get)
		int32_t w = 0, h = 0, levels = 0, format = 0;	// level 0's size, the levels, the GL format (ASTC)
		uint32_t stateSize = 0;
		uint8_t state[64] = {};							// the caller's (FTexture::SaveBufferState)
	};
	// The key of lump's source with params; 0: none (the cache is off, the lump is not in an archive file)
	uint64_t SourceKey(int lump, const void *params, size_t size);
	// The record of key and its chain; false: none, or its chain is gone
	bool SourceGet(uint64_t key, SourceRecord &rec, std::vector<uint8_t> &chain);
	// Whether key has a record (its chain not read)
	bool SourceHas(uint64_t key);
	void SourcePut(uint64_t key, const SourceRecord &rec);
	// Low memory (any thread): drops the RAM copies, unless another thread is using them right now, and the encoder's
	// idle contexts
	bool TryClearRam();
	// Waits for the queued disk writes and stops the writer (the engine's shutdown)
	void Shutdown();

	// What the cache did since the last call (any thread counts): the level precache prints it
	struct Stats
	{
		uint32_t ramHits = 0, diskHits = 0, misses = 0, transcodes = 0, folderFiles = 0;
		uint32_t sourceHits = 0, sourceMisses = 0, sourcePuts = 0;
		uint64_t hashBytes = 0, readBytes = 0;
		double hashMs = 0, readMs = 0, transcodeMs = 0, folderMs = 0;
	};
	Stats TakeStats();
}
