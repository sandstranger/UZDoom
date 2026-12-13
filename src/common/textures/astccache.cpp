/*
** astccache.cpp
** The ASTC chains of the BC images (transcoded) and of the uncompressed images (forced): a RAM LRU and a disk cache, so
** that an image is compressed with the app's astc-encoder only once. A cache file: CacheFileHeader, then the data.
**
** The state lives on the heap and is never destroyed: the writer thread may still wait on its condition variable
** when the process exits (destroying it, or a joinable std::thread, at exit is undefined / std::terminate).
*/

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <list>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "astccache.h"
#include "filesystem.h"
#include "bctranscode.h"
#include "c_cvars.h"
#include "i_specialpaths.h"
#include "printf.h"
#ifdef UZDOOM_ASTC
#include "AstcTextures.h"
#endif

namespace
{
	// The stats (TakeStats): counters any thread adds to
	struct StatCounters
	{
		std::atomic<uint32_t> ramHits{ 0 }, diskHits{ 0 }, misses{ 0 }, transcodes{ 0 }, folderFiles{ 0 };
		std::atomic<uint32_t> sourceHits{ 0 }, sourceMisses{ 0 }, sourcePuts{ 0 };
		std::atomic<uint64_t> hashBytes{ 0 }, readBytes{ 0 }, hashNS{ 0 }, readNS{ 0 }, transcodeNS{ 0 }, folderNS{ 0 };
	};
	StatCounters &Counters = *new StatCounters;	// (never destroyed, like the state below)

	uint64_t StatNow()
	{
		return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
	}

	// (the loader threads read the settings: atomics the CVARs publish)
	std::atomic<bool> CacheOn{ true };
	std::atomic<int> DiskLimitMB{ 4096 }, RamLimitMB{ sizeof(void *) == 4 ? 16 : 128 };
}

// The BC images (DDS): 0: kept where the GPU takes their format, transcoded to ASTC where not; 1: always transcoded to
// ASTC, whatever the GPU takes (Android's default, the launcher's choice); 2: the GLES renderer decodes them (its
// OpenGL ES 2 path)
#ifdef __ANDROID__
CVAR(Int, gl_texture_astc_transcode, 1, 0)
#else
CVAR(Int, gl_texture_astc_transcode, 0, 0)
#endif

CUSTOM_CVAR(Bool, gl_texture_astc_cache, true, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
{
	CacheOn.store(self, std::memory_order_relaxed);
}
// (MB) the disk cache's limit, the RAM cache's (0: no RAM copies)
CUSTOM_CVAR(Int, gl_texture_astc_cache_mb, 4096, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
{
	if (self < 64) self = 64;
	else DiskLimitMB.store(self, std::memory_order_relaxed);
}
CUSTOM_CVAR(Int, gl_texture_astc_ramcache_mb, sizeof(void *) == 4 ? 16 : 128, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
{
	if (self < 0) self = 0;
	else RamLimitMB.store(self, std::memory_order_relaxed);
}

namespace
{
	namespace fs = std::filesystem;

	struct CacheFileHeader
	{
		char magic[4];		// "UZA1"
		uint32_t version;
		uint64_t hash;
		uint64_t size;		// of the data that follows
	};
	static_assert(sizeof(CacheFileHeader) == 24, "no padding in the header");
	const uint32_t CacheVersion = 1;
	// (a source record: "UZSR". Bump when what an upload by source makes changes in a way its key does not tell.
	// 3: the chains are ASTC; 2: ETC2 keyed on etcpak's revision; 1: ETC2 as etcpak made it)
	const uint32_t SourceVersion = 3;
	// The encoder's revision and settings (astc-encoder's version, AstcTextures' revision, the launcher's quality and
	// footprint): part of every chain's hash, another encoder or setting makes other keys and the old chains are
	// evicted unused
	uint32_t EncoderRevision()
	{
#ifdef UZDOOM_ASTC
		return astctex::EncoderRevision();
#else
		return 0;
#endif
	}
	const size_t MaxQueuedJobs = 64;
	// (each queued write holds a copy of its texture: a level's worth of chains must not pile up in memory while the
	// writer catches up - a 2048 x 2048 4x4 chain is 5.3 MB)
	const size_t MaxQueuedBytes = sizeof(void *) == 4 ? (size_t(32) << 20) : (size_t(128) << 20);

	// launcher settings (Android, JNA from its own thread): published atomically, the folder never freed
	std::atomic<int> LauncherEnable{ -1 };	// -1: not given (the CVAR decides)
	std::atomic<bool> ForceASTC{ false };
	std::atomic<const char *> LauncherDir{ nullptr };

	struct RamEntry
	{
		uint64_t hash;
		std::vector<uint8_t> data;
	};

	struct WriteJob
	{
		uint64_t hash;
		std::vector<uint8_t> data;
		bool record = false;	// a source record (its key in hash)
	};

	struct CacheState
	{
		// RAM
		std::mutex ramMutex;
		std::list<RamEntry> ramList;	// front: most recently used
		std::unordered_map<uint64_t, std::list<RamEntry>::iterator> ramIndex;
		size_t ramBytes = 0;

		// disk: the folder, its size, the write queue
		std::mutex diskMutex;
		std::condition_variable diskCV;
		std::deque<WriteJob> jobs;
		size_t jobBytes = 0;
		std::thread *writer = nullptr;
		bool diskReady = false, stopping = false;
		std::string dir;
		uint64_t diskBytes = 0;
	};
	CacheState &S = *new CacheState;

	std::string FilePath(const std::string &dir, uint64_t hash)
	{
		char name[32];
		snprintf(name, sizeof(name), "%016llx.astc", (unsigned long long)hash);
		return dir + "/" + name;
	}

	// (a folder of their own: the cache folder's walk and eviction see only the chains)
	std::string SourcePath(const std::string &dir, uint64_t key)
	{
		char name[48];
		snprintf(name, sizeof(name), "/source/%016llx.src", (unsigned long long)key);
		return dir + name;
	}

	// The source records read or written in this run, the keys found to have none, the archives' size and time
	struct SourceState
	{
		std::mutex mutex;
		std::unordered_map<uint64_t, ASTCCache::SourceRecord> records;
		std::unordered_set<uint64_t> missing;
		std::unordered_map<std::string, std::pair<int64_t, int64_t>> stamps;	// (-1: not a file)
	};
	SourceState &Src = *new SourceState;	// (never destroyed, like the state above)

	bool SourceRecordValid(const ASTCCache::SourceRecord &rec)
	{
		return rec.chainSize > 0 && rec.chainSize <= (uint64_t(256) << 20) && rec.w > 0 && rec.w <= 16384 && rec.h > 0 &&
			rec.h <= 16384 && rec.levels > 0 && rec.levels <= 16 && rec.stateSize <= sizeof(rec.state);
	}

	uint64_t SourceHashBytes(uint64_t hash, const void *data, size_t size)
	{
		const uint8_t *p = (const uint8_t *)data;
		for (size_t i = 0; i < size; i++)
		{
			hash ^= p[i];
			hash *= 1099511628211ULL;
		}
		return hash;
	}

	// The folder, created, and the size of its files; unfinished writes of an earlier run removed (diskMutex held)
	void StartDisk()
	{
		if (S.diskReady)
			return;
		const uint64_t startNS = StatNow();
		uint32_t files = 0;
		const char *launcherDir = LauncherDir.load(std::memory_order_acquire);
		if (launcherDir != nullptr && *launcherDir)
			S.dir = launcherDir;
		else
			S.dir = (M_GetCachePath(true) + "/astccache").GetChars();
		std::error_code ec;
		fs::create_directories(S.dir, ec);
		fs::create_directories(S.dir + "/source", ec);
		S.diskBytes = 0;
		for (fs::directory_iterator it(S.dir, ec), end; !ec && it != end; it.increment(ec))
		{
			std::error_code ec2;
			// (.etc2: the ETC2 chains of the builds before ASTC, never read again)
			if (it->path().extension() == ".tmp" || it->path().extension() == ".etc2")
				fs::remove(it->path(), ec2);
			else if (it->path().extension() == ".astc")
			{
				auto size = it->file_size(ec2);
				if (!ec2) S.diskBytes += size;
				files++;
			}
		}
		S.diskReady = true;
		Counters.folderFiles += files;
		Counters.folderNS += StatNow() - startNS;
		Printf("ASTC texture cache: %s, %llu MB\n", S.dir.c_str(), (unsigned long long)(S.diskBytes >> 20));
#ifdef UZDOOM_ASTC
		Printf("%s\n", astctex::Describe());
#endif
	}

	// Over the limit: the least recently used fifth of the files goes (writer thread)
	void EvictDisk()
	{
		struct FileInfo { fs::path path; fs::file_time_type time; uint64_t size; };
		std::vector<FileInfo> files;
		std::string dir;
		{
			std::lock_guard<std::mutex> lock(S.diskMutex);
			if (S.diskBytes <= ((uint64_t)DiskLimitMB.load(std::memory_order_relaxed) << 20))
				return;
			dir = S.dir;
		}
		std::error_code ec;
		for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
		{
			if (it->path().extension() != ".astc") continue;
			std::error_code ec2, ec3;
			auto time = it->last_write_time(ec2);
			auto size = it->file_size(ec3);
			if (!ec2 && !ec3) files.push_back({ it->path(), time, size });
		}
		if (files.empty()) return;
		const size_t count = std::max<size_t>(1, files.size() / 5);
		std::nth_element(files.begin(), files.begin() + (count - 1), files.end(),
			[](const FileInfo &a, const FileInfo &b) { return a.time < b.time; });
		uint64_t freed = 0;
		for (size_t i = 0; i < count; i++)
		{
			std::error_code ec2;
			if (fs::remove(files[i].path, ec2)) freed += files[i].size;
		}
		std::lock_guard<std::mutex> lock(S.diskMutex);
		S.diskBytes -= std::min(S.diskBytes, freed);
	}

	void WriteFile(const WriteJob &job, const std::string &path)
	{
		const std::string tmp = path + ".tmp";
		FILE *f = fopen(tmp.c_str(), "wb");
		if (f == nullptr) return;
		CacheFileHeader h;
		memcpy(h.magic, job.record ? "UZSR" : "UZA1", 4);
		h.version = job.record ? SourceVersion : CacheVersion;
		h.hash = job.hash;
		h.size = job.data.size();
		bool ok = fwrite(&h, sizeof(h), 1, f) == 1 && fwrite(job.data.data(), 1, job.data.size(), f) == job.data.size();
		ok = (fclose(f) == 0) && ok;
		std::error_code ec;
		if (ok) fs::rename(tmp, path, ec);
		if (!ok || ec)
		{
			fs::remove(tmp, ec);
			return;
		}
		if (job.record)
			return;	// (not counted: a record is a hundred bytes)
		{
			std::lock_guard<std::mutex> lock(S.diskMutex);
			S.diskBytes += sizeof(h) + job.data.size();
		}
		EvictDisk();
	}

	void WriterThread()
	{
		std::unique_lock<std::mutex> lock(S.diskMutex);
		for (;;)
		{
			S.diskCV.wait(lock, [] { return S.stopping || !S.jobs.empty(); });
			if (S.jobs.empty())
				return;	// stopping, nothing left to write
			WriteJob job = std::move(S.jobs.front());
			S.jobs.pop_front();
			S.jobBytes -= job.data.size();
			const std::string path = job.record ? SourcePath(S.dir, job.hash) : FilePath(S.dir, job.hash);
			lock.unlock();
			WriteFile(job, path);
			lock.lock();
		}
	}

	void PutRam(uint64_t hash, const void *data, size_t size)
	{
		const size_t limit = (size_t)RamLimitMB.load(std::memory_order_relaxed) << 20;
		if (size == 0 || size > limit) return;
		std::lock_guard<std::mutex> lock(S.ramMutex);
		if (S.ramIndex.count(hash)) return;
		S.ramList.push_front({ hash, std::vector<uint8_t>((const uint8_t *)data, (const uint8_t *)data + size) });
		S.ramIndex[hash] = S.ramList.begin();
		S.ramBytes += size;
		while (S.ramBytes > limit && !S.ramList.empty())
		{
			S.ramBytes -= S.ramList.back().data.size();
			S.ramIndex.erase(S.ramList.back().hash);
			S.ramList.pop_back();
		}
	}
}

bool ASTCCache::Enabled()
{
	const int launcher = LauncherEnable.load(std::memory_order_acquire);
	return launcher >= 0 ? launcher != 0 : CacheOn.load(std::memory_order_relaxed);
}

uint64_t ASTCCache::Hash(const void *data, size_t size, int w, int h, int format, int mips, int astcFormat)
{
	const uint64_t startNS = StatNow();
	struct Count
	{
		uint64_t startNS, size;
		~Count() { Counters.hashBytes += size; Counters.hashNS += StatNow() - startNS; }
	} count{ startNS, size };
	// FNV-1a over the data, then the description
	const uint8_t *p = (const uint8_t *)data;
	uint64_t hash = 14695981039346656037ULL;
	for (size_t i = 0; i < size; i++)
	{
		hash ^= p[i];
		hash *= 1099511628211ULL;
	}
	const int32_t desc[6] = { w, h, format, mips, astcFormat, (int32_t)EncoderRevision() };
	const uint8_t *d = (const uint8_t *)desc;
	for (size_t i = 0; i < sizeof(desc); i++)
	{
		hash ^= d[i];
		hash *= 1099511628211ULL;
	}
	return hash ^ (uint64_t)size;
}

bool ASTCCache::Get(uint64_t hash, void *out, size_t size)
{
	const uint64_t startNS = StatNow();
	{
		std::lock_guard<std::mutex> lock(S.ramMutex);
		auto it = S.ramIndex.find(hash);
		if (it != S.ramIndex.end() && it->second->data.size() == size)
		{
			S.ramList.splice(S.ramList.begin(), S.ramList, it->second);
			memcpy(out, it->second->data.data(), size);
			Counters.ramHits++;
			Counters.readNS += StatNow() - startNS;
			return true;
		}
	}
	// (the folder's first walk is counted on its own)
	const uint64_t folderNS = Counters.folderNS.load();

	std::string path;
	{
		std::lock_guard<std::mutex> lock(S.diskMutex);
		StartDisk();
		path = FilePath(S.dir, hash);
	}
	FILE *f = fopen(path.c_str(), "rb");
	if (f == nullptr)
	{
		Counters.misses++;
		Counters.readNS += StatNow() - startNS - (Counters.folderNS.load() - folderNS);
		return false;
	}
	CacheFileHeader h;
	bool ok = fread(&h, sizeof(h), 1, f) == 1 && memcmp(h.magic, "UZA1", 4) == 0 && h.version == CacheVersion &&
		h.hash == hash && h.size == size && fread(out, 1, size, f) == size;
	fclose(f);
	std::error_code ec;
	if (!ok)
	{
		fs::remove(path, ec);	// broken, or another image's: made again
		Counters.misses++;
		Counters.readNS += StatNow() - startNS - (Counters.folderNS.load() - folderNS);
		return false;
	}
	fs::last_write_time(path, fs::file_time_type::clock::now(), ec);	// (recently used: evicted last)
	PutRam(hash, out, size);
	Counters.diskHits++;
	Counters.readBytes += size;
	Counters.readNS += StatNow() - startNS - (Counters.folderNS.load() - folderNS);
	return true;
}

void ASTCCache::Put(uint64_t hash, const void *astc, size_t size)
{
	PutRam(hash, astc, size);

	std::lock_guard<std::mutex> lock(S.diskMutex);
	StartDisk();
	if (S.stopping || S.jobs.size() >= MaxQueuedJobs || (S.jobBytes > 0 && S.jobBytes + size > MaxQueuedBytes))
		return;	// (a full queue: this one is transcoded again next time)
	if (S.writer == nullptr)
		S.writer = new std::thread(WriterThread);	// (never destroyed, see above)
	S.jobs.push_back({ hash, std::vector<uint8_t>((const uint8_t *)astc, (const uint8_t *)astc + size) });
	S.jobBytes += size;
	S.diskCV.notify_one();
}

bool ASTCCache::ForceAll()
{
	return ForceASTC.load(std::memory_order_relaxed);
}

// (the BGRA images' hash: 'format' says what the data is, an uncompressed BGRA image)
static const int BGRAImageFormat = 0x80E1;	// GL_BGRA

bool ASTCCache::EncodeBGRA(const uint8_t *bgra, int w, int h, int levels, int astcFormat, std::vector<uint8_t> &out, uint64_t *chainHash)
{
	if (chainHash) *chainHash = 0;
	const size_t size = BCT_ChainSize(astcFormat, w, h, levels);
	if (bgra == nullptr || size == 0)
	{
		out.clear();
		return false;
	}
	out.resize(size);
	const bool cached = Enabled();
	uint64_t hash = 0;
	if (cached)
	{
		hash = Hash(bgra, (size_t)w * h * 4, w, h, BGRAImageFormat, levels, astcFormat);
		if (Get(hash, out.data(), size))
		{
			if (chainHash) *chainHash = hash;
			return true;
		}
	}
	const uint64_t startNS = StatNow();
	const bool ok = BCT_EncodeBGRAToASTC(bgra, w, h, levels, astcFormat, out.data());
	Counters.transcodes++;
	Counters.transcodeNS += StatNow() - startNS;
	if (!ok)
	{
		out.clear();
		return false;
	}
	if (cached)
	{
		Put(hash, out.data(), size);
		if (chainHash) *chainHash = hash;
	}
	return true;
}

// The levels of a BC chain its data holds whole (BCT_TranscodeToASTC's walk): what its transcode will have
static int BCLevelsIn(size_t totalSize, int w, int h, int numMips, int bcFormat)
{
	size_t pos = 0;
	int levels = 0;
	for (int level = 0; level < std::max(numMips, 1); level++)
	{
		const size_t bytes = BCT_LevelSize(bcFormat, w, h);
		if (bytes == 0 || totalSize < pos || totalSize - pos < bytes)
			break;
		pos += bytes;
		levels++;
		w = std::max(1, w >> 1);
		h = std::max(1, h >> 1);
	}
	return levels;
}

int ASTCCache::TranscodeBC(const uint8_t *data, size_t size, int w, int h, int numMips, int bcFormat, int astcFormat,
	std::vector<uint8_t> &out, uint64_t *chainHash)
{
	if (chainHash) *chainHash = 0;
	const int levels = BCLevelsIn(size, w, h, numMips, bcFormat);
	const size_t chainSize = BCT_ChainSize(astcFormat, w, h, levels);
	if (data == nullptr || levels == 0 || chainSize == 0)
	{
		out.clear();
		return 0;
	}
	const bool cached = Enabled();
	uint64_t hash = 0;
	if (cached)
	{
		hash = Hash(data, size, w, h, bcFormat, numMips, astcFormat);
		out.resize(chainSize);
		if (Get(hash, out.data(), chainSize))
		{
			if (chainHash) *chainHash = hash;
			return levels;
		}
	}
	const uint64_t startNS = StatNow();
	const int made = BCT_TranscodeToASTC(data, size, w, h, numMips, bcFormat, astcFormat, out);
	Counters.transcodes++;
	Counters.transcodeNS += StatNow() - startNS;
	if (made != levels || out.size() != chainSize)
	{
		out.clear();	// (the encoder failed on a level: not uploaded as ASTC)
		return 0;
	}
	if (cached)
	{
		Put(hash, out.data(), chainSize);
		if (chainHash) *chainHash = hash;
	}
	return levels;
}

uint64_t ASTCCache::SourceKey(int lump, const void *params, size_t size)
{
	if (!Enabled() || lump < 0 || lump >= fileSystem.GetNumEntries())
		return 0;
	const char *archive = fileSystem.GetResourceFileFullName(fileSystem.GetFileContainer(lump));
	const char *entry = fileSystem.GetFileFullName(lump, false);
	if (archive == nullptr || *archive == 0 || entry == nullptr)
		return 0;
	std::pair<int64_t, int64_t> stamp;
	{
		std::lock_guard<std::mutex> lock(Src.mutex);
		auto it = Src.stamps.find(archive);
		if (it != Src.stamps.end())
			stamp = it->second;
		else
		{
			// (a folder's time does not change with its files: only archive files)
			struct stat st;
			stamp = stat(archive, &st) == 0 && S_ISREG(st.st_mode) ? std::make_pair((int64_t)st.st_size, (int64_t)st.st_mtime) :
				std::make_pair((int64_t)-1, (int64_t)-1);
			Src.stamps.emplace(archive, stamp);
		}
	}
	if (stamp.first < 0)
		return 0;
	const int64_t length = fileSystem.FileLength(lump);
	uint64_t key = 14695981039346656037ULL;
	key = SourceHashBytes(key, &SourceVersion, sizeof(SourceVersion));
	const uint32_t encoderRevision = EncoderRevision();	// (another encoder or setting: other chains, other records)
	key = SourceHashBytes(key, &encoderRevision, sizeof(encoderRevision));
	key = SourceHashBytes(key, archive, strlen(archive) + 1);
	key = SourceHashBytes(key, &stamp.first, sizeof(stamp.first));
	key = SourceHashBytes(key, &stamp.second, sizeof(stamp.second));
	key = SourceHashBytes(key, entry, strlen(entry) + 1);
	key = SourceHashBytes(key, &length, sizeof(length));
	key = SourceHashBytes(key, params, size);
	return key != 0 ? key : 1;
}

namespace
{
	// The record of key: this run's, else from the disk
	bool FindSourceRecord(uint64_t key, ASTCCache::SourceRecord &rec)
	{
		if (key == 0 || !ASTCCache::Enabled())
			return false;
		{
			std::lock_guard<std::mutex> lock(Src.mutex);
			auto it = Src.records.find(key);
			if (it != Src.records.end())
			{
				rec = it->second;
				return true;
			}
			if (Src.missing.count(key))
				return false;
		}
		std::string path;
		{
			std::lock_guard<std::mutex> lock(S.diskMutex);
			StartDisk();
			path = SourcePath(S.dir, key);
		}
		bool ok = false;
		if (FILE *f = fopen(path.c_str(), "rb"))
		{
			CacheFileHeader h;
			ok = fread(&h, sizeof(h), 1, f) == 1 && memcmp(h.magic, "UZSR", 4) == 0 && h.version == SourceVersion && h.hash == key &&
				h.size == sizeof(rec) && fread(&rec, sizeof(rec), 1, f) == 1 && SourceRecordValid(rec);
			fclose(f);
		}
		std::lock_guard<std::mutex> lock(Src.mutex);
		if (ok) Src.records[key] = rec;
		else Src.missing.insert(key);
		return ok;
	}
}

bool ASTCCache::SourceHas(uint64_t key)
{
	SourceRecord rec;
	return FindSourceRecord(key, rec);
}

bool ASTCCache::SourceGet(uint64_t key, SourceRecord &rec, std::vector<uint8_t> &chain)
{
	if (!FindSourceRecord(key, rec))
	{
		if (key != 0) Counters.sourceMisses++;
		return false;
	}
	chain.resize((size_t)rec.chainSize);
	if (!Get(rec.chainHash, chain.data(), chain.size()))
	{
		// its chain is gone (evicted): made again, and recorded again
		std::lock_guard<std::mutex> lock(Src.mutex);
		Src.records.erase(key);
		Src.missing.insert(key);
		Counters.sourceMisses++;
		return false;
	}
	Counters.sourceHits++;
	return true;
}

void ASTCCache::SourcePut(uint64_t key, const SourceRecord &rec)
{
	if (key == 0 || rec.chainHash == 0 || !SourceRecordValid(rec) || !Enabled())
		return;
	{
		std::lock_guard<std::mutex> lock(Src.mutex);
		if (Src.records.count(key))
			return;	// (the same key makes the same upload)
		Src.records[key] = rec;
		Src.missing.erase(key);
	}
	std::lock_guard<std::mutex> lock(S.diskMutex);
	StartDisk();
	if (S.stopping || S.jobs.size() >= MaxQueuedJobs)
		return;	// (recorded again next time)
	if (S.writer == nullptr)
		S.writer = new std::thread(WriterThread);	// (never destroyed, see above)
	WriteJob job{ key, std::vector<uint8_t>((const uint8_t *)&rec, (const uint8_t *)&rec + sizeof(rec)), true };
	S.jobBytes += job.data.size();
	S.jobs.push_back(std::move(job));
	S.diskCV.notify_one();
	Counters.sourcePuts++;
}

ASTCCache::Stats ASTCCache::TakeStats()
{
	Stats s;
	s.ramHits = Counters.ramHits.exchange(0);
	s.diskHits = Counters.diskHits.exchange(0);
	s.misses = Counters.misses.exchange(0);
	s.transcodes = Counters.transcodes.exchange(0);
	s.folderFiles = Counters.folderFiles.exchange(0);
	s.sourceHits = Counters.sourceHits.exchange(0);
	s.sourceMisses = Counters.sourceMisses.exchange(0);
	s.sourcePuts = Counters.sourcePuts.exchange(0);
	s.hashBytes = Counters.hashBytes.exchange(0);
	s.readBytes = Counters.readBytes.exchange(0);
	s.hashMs = Counters.hashNS.exchange(0) / 1e6;
	s.readMs = Counters.readNS.exchange(0) / 1e6;
	s.transcodeMs = Counters.transcodeNS.exchange(0) / 1e6;
	s.folderMs = Counters.folderNS.exchange(0) / 1e6;
	return s;
}

bool ASTCCache::TryClearRam()
{
#ifdef UZDOOM_ASTC
	astctex::ReleaseMemory();	// (the encoder's idle contexts, ~10 MB each)
#endif
	std::unique_lock<std::mutex> lock(S.ramMutex, std::try_to_lock);
	if (!lock.owns_lock() || S.ramList.empty())
		return false;
	S.ramList.clear();
	S.ramIndex.clear();
	S.ramBytes = 0;
	return true;
}

void ASTCCache::Shutdown()
{
	{
		std::lock_guard<std::mutex> lock(S.diskMutex);
		S.stopping = true;
		S.diskCV.notify_all();
	}
	if (S.writer != nullptr && S.writer->joinable())
		S.writer->join();	// (it writes what is queued first)
}

#ifdef __ANDROID__
// JNA (the launcher's thread): the uncompressed textures forced to ASTC (the launcher's footprint and quality) on the
// OpenGL ES renderers - the GL renderer and the GLES renderer's GLES 3.2 path - or not. The BC images (DDS) are not
// concerned: they are always transcoded to ASTC (gl_texture_astc_transcode).
extern "C" __attribute__((used)) __attribute__((visibility("default")))
void setForceASTCTextures(const int enable)
{
	ForceASTC.store(enable != 0, std::memory_order_relaxed);
}

// JNA (the launcher's thread): the cache on or off, and its folder (null or empty: the engine's cache folder). The
// folder is taken at the first cached texture.
extern "C" __attribute__((used)) __attribute__((visibility("default")))
void setTextureCacheData(const int enableTextureCache, const char *pathToTextureCacheDir)
{
	if (pathToTextureCacheDir != nullptr)
		LauncherDir.store(strdup(pathToTextureCacheDir), std::memory_order_release);	// (never freed)
	LauncherEnable.store(enableTextureCache != 0 ? 1 : 0, std::memory_order_release);
}
#endif
