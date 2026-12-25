/*
 * mesen.cpp -- the Mesen2 glue hull-nes and hull-snes share (mesen.h).
 */
#include "pch.h"
#include "Utilities/FolderUtilities.h"

#include "mesen.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ftw.h>

static char home[64];

static int remove_entry(const char *path, const struct stat *, int, struct FTW *)
{
	return remove(path);
}

static void remove_home(void)
{
	if (home[0])
		nftw(home, remove_entry, 16, FTW_DEPTH | FTW_PHYS);
}

int hull_mesen_home(const char *program, char *why, size_t cap)
{
	if (home[0])
		return 0;
	const char *base = getenv("TMPDIR");
	snprintf(home, sizeof home, "%s/%s.XXXXXX",
	         base && *base && strlen(base) < 40 ? base : "/tmp", program);
	if (!mkdtemp(home)) {
		home[0] = 0;
		if (why && cap)
			snprintf(why, cap, "cannot make the core's home folder");
		return -1;
	}
	atexit(remove_home);
	FolderUtilities::SetHomeFolder(home);
	return 0;
}

void hull_mesen_sound::PlayBuffer(int16_t *buffer, uint32_t count, uint32_t, bool stereo)
{
	size_t n = stereo ? (size_t)count * 2u : (size_t)count;
	samples.insert(samples.end(), buffer, buffer + n);
	if (samples.size() > 2u * 48000u)
		samples.erase(samples.begin(), samples.end() - 2 * 48000);
}

size_t hull_mesen_sound::drain(int16_t *out, size_t cap)
{
	size_t n = std::min(cap, samples.size());
	std::copy(samples.begin(), samples.begin() + (long)n, out);
	samples.erase(samples.begin(), samples.begin() + (long)n);
	return n;
}
