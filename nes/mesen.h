/*
 * mesen.h -- what hull's two programs over the vendored Mesen2 core share,
 * hull-nes's nes.cpp and hull-snes's snes.cpp: the core's home folder,
 * and the audio device its mix is kept in. C++, Mesen's headers first.
 */
#ifndef HULL_NES_MESEN_H
#define HULL_NES_MESEN_H

#include "Shared/Interfaces/IAudioDevice.h"

#include <cstddef>
#include <cstdint>
#include <vector>

/*
 * Mesen keeps a home folder (recent games, the debugger's CDL, battery
 * saves) and will not load a ROM without one. A battery save left there
 * by an earlier run would be loaded into the cartridge's RAM and break the
 * pinned power-on state, so the process gets a fresh one of its own, made
 * by mkdtemp as $TMPDIR/PROGRAM.XXXXXX and removed at exit -- that
 * directory and nothing else. 0, or -1 with why.
 */
int hull_mesen_home(const char *program, char *why, size_t cap);

/* The core's mix, as Mesen hands it to an audio device once a frame:
 * kept for draining, a second at most. */
struct hull_mesen_sound : IAudioDevice {
	std::vector<int16_t> samples;

	void PlayBuffer(int16_t *buffer, uint32_t count, uint32_t, bool stereo) override;
	void Stop() override {}
	void Pause() override {}
	void ProcessEndOfFrame() override {}
	string GetAvailableDevices() override { return ""; }
	void SetAudioDevice(string) override {}
	AudioStatistics GetStatistics() override { return {}; }
	size_t drain(int16_t *out, size_t cap);
};

#endif
