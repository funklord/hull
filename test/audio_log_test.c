/*
 * audio_log_test.c -- engine/audio_log.c against a capture written as qemu's
 * wavcapture writes one, as it plays: a header, then 16-bit stereo in 10 ms
 * pieces in real time -- 0.5 s of a 1000 Hz square at half scale, 150 ms of
 * nothing written, 0.25 s of 2000 Hz at a quarter -- and the lines said
 * checked: each stream begun and ended, its tone and level, its length, and
 * the second's start 0.65 s after the first's give or take the 10 ms look.
 * Usage: audio_log_test DIR, a directory of its own to write in. Bounded:
 * about two seconds.
 */

#define _GNU_SOURCE

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "audio_log.h"

static int  cases;
static int  failures;
static char said[16][200];
static int  lines;

static void check(int ok, const char *what)
{
	cases++;
	if (!ok) {
		failures++;
		printf("FAIL: %s\n", what);
		for (int i = 0; i < lines; i++)
			printf("    %s\n", said[i]);
	}
}

static void hear(void *context, const char *line)
{
	(void)context;
	if (lines < 16)
		snprintf(said[lines++], sizeof said[0], "%s", line);
}

static void pause_ms(long ms)
{
	struct timespec t = { ms / 1000, (ms % 1000) * 1000000L };

	nanosleep(&t, NULL);
}

/* `ms` of a square of `hz` at `amplitude`, written in real time. */
static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void play(FILE *out, unsigned hz, int amplitude, unsigned ms)
{
	static unsigned long long n;
	int16_t frame[2 * 441];

	for (unsigned piece = 0u; piece < ms / 10u; piece++) {
		for (unsigned i = 0u; i < 441u; i++, n++) {
			int16_t v = (int16_t)(((n * hz * 2u / 44100u) & 1u) ? -amplitude : amplitude);

			frame[2u * i] = frame[2u * i + 1u] = v;
		}
		fwrite(frame, sizeof frame[0], 2u * 441u, out);
		fflush(out);
		pause_ms(10);
	}
}

static const char *line_with(const char *text)
{
	for (int i = 0; i < lines; i++)
		if (strstr(said[i], text) != NULL)
			return said[i];
	return NULL;
}

int main(int argc, char **argv)
{
	char            path[4096];
	char            why[300];
	const char     *names[] = { "speaker" };
	const char     *paths[] = { path };
	uint8_t         header[44] = "RIFF\0\0\0\0WAVEfmt \x10\0\0\0\x01\0\x02\0\x44\xac\0\0\x10\xb1\x02\0\x04\0\x10\0data";
	hull_audio_log *log;
	FILE           *out;
	double          first = -1.0;
	double          second = -1.0;
	double          began[2];
	const char     *line;

	if (argc != 2) {
		fprintf(stderr, "usage: audio_log_test DIR\n");
		return 2;
	}
	snprintf(path, sizeof path, "%s/speaker.wav", argv[1]);
	unlink(path);
	if ((log = hull_audio_log_start(names, paths, 1u, NULL, NULL, hear, NULL, why, sizeof why)) == NULL) {
		printf("FAIL: %s\n", why);
		return 1;
	}
	if ((out = fopen(path, "we")) == NULL) {
		perror(path);
		return 1;
	}
	fwrite(header, 1u, sizeof header, out);
	fflush(out);
	pause_ms(50);
	began[0] = now();
	play(out, 1000u, 16384, 500u);
	pause_ms(150);
	began[1] = now();
	play(out, 2000u, 8192, 250u);
	pause_ms(150);
	fclose(out);
	hull_audio_log_stop(log);
	unlink(path);

	check(lines == 6, "two streams, each begun, said and ended");
	line = line_with("a tone of 1000 Hz, -6 dBFS");
	check(line != NULL, "the first a tone of 1000 Hz at half scale, -6 dBFS");
	line = line_with("a tone of 2000 Hz, -12 dBFS");
	check(line != NULL, "the second a tone of 2000 Hz at a quarter, -12 dBFS");
	/* Against the gap the writer had, about 0.65 s: on a loaded host its
	 * sleeps stretch, and a fixed 0.65 failed at load 92 (2026-12-25). */
	check(lines >= 4 && sscanf(said[0], "%lf speaker: begins", &first) == 1 &&
	      sscanf(said[3], "%lf speaker: begins", &second) == 1 && (second - first) - (began[1] - began[0]) > -0.05 &&
	      (second - first) - (began[1] - began[0]) < 0.05,
	      "the second begins as long after the first as it was written, give or take the 10 ms look");
	check(line_with("ends, 0.500 s") != NULL && line_with("ends, 0.250 s") != NULL,
	      "each stream's length its samples'");
	printf("audio_log: %d cases, %d failed\n", cases, failures);
	return failures == 0 ? 0 : 1;
}
