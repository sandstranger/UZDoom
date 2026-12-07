#pragma once

#include <stddef.h>
#include <stdint.h>
#include <atomic>

// The memory of the process and of the large consumers: printed after a level's precaching, by the console command
// memstats and with the out of memory error (32-bit builds have 4 GB of address space for everything).

// (bytes; the GLES renderer's textures, OpenAL's sound buffers)
extern std::atomic<int64_t> StatTextureBytes;
extern std::atomic<int64_t> StatSoundBytes;
extern std::atomic<int64_t> StatJitBytes;		// (the code memory of the ZScript JIT, where it counts it)

// One line into buf, without allocating (safe in the out of memory handler). Returns buf.
const char *I_MemoryStats(char *buf, size_t size);
