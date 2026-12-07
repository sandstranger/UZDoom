/*
** memstats.cpp
** The memory of the process (address space, resident) and of the textures and sounds, for out of memory problems
**
**---------------------------------------------------------------------------
**
** Copyright 2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
*/

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif
#include "memstats.h"
#include "c_dispatch.h"
#include "printf.h"

std::atomic<int64_t> StatTextureBytes{ 0 };
std::atomic<int64_t> StatSoundBytes{ 0 };
std::atomic<int64_t> StatJitBytes{ 0 };

// A "Name:   1234 kB" line of /proc/self/status in MB, -1 if missing
static long StatusMB(const char *status, const char *name)
{
	const char *p = strstr(status, name);
	if (p == nullptr)
		return -1;
	p += strlen(name);
	while (*p == ' ' || *p == '\t' || *p == ':')
		p++;
	return strtol(p, nullptr, 10) / 1024;
}

const char *I_MemoryStats(char *buf, size_t size)
{
	long vmSize = -1, vmPeak = -1, vmRSS = -1;
#ifndef _WIN32
	char status[4096];
	int fd = open("/proc/self/status", O_RDONLY);
	if (fd >= 0)
	{
		ssize_t len = read(fd, status, sizeof(status) - 1);
		close(fd);
		if (len > 0)
		{
			status[len] = 0;
			vmSize = StatusMB(status, "\nVmSize");
			vmPeak = StatusMB(status, "\nVmPeak");
			vmRSS = StatusMB(status, "\nVmRSS");
		}
	}
#endif
	snprintf(buf, size, "Memory: address space %ld MB (peak %ld MB, of %s), resident %ld MB, textures %lld MB, sounds %lld MB, JIT code %lld MB",
		vmSize, vmPeak, sizeof(void *) == 4 ? "4096 MB" : "64-bit", vmRSS,
		(long long)(StatTextureBytes.load(std::memory_order_relaxed) >> 20),
		(long long)(StatSoundBytes.load(std::memory_order_relaxed) >> 20),
		(long long)(StatJitBytes.load(std::memory_order_relaxed) >> 20));
	return buf;
}

CCMD(memstats)
{
	char buf[256];
	Printf("%s\n", I_MemoryStats(buf, sizeof(buf)));
}
