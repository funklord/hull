/*
 * audio_log.c -- what a machine's sound sources play, logged as it plays;
 * see the header.
 *
 * Cheap, as it runs beside the machine: each 20 ms window of a source's
 * samples is its level and its zero crossings, and nothing more. A tone's
 * frequency is half its crossings a second, which holds for a beep, a
 * square or a sine, and only roughly for anything richer, which is said as
 * "sound around" a frequency. A line is said when a source begins, when two
 * windows running agree on something other than what was said last -- a
 * tone's frequency moved by more than 3%, its level by more than 6 dB,
 * sound to silence -- and when it stops: qemu writes a capture only while
 * the source plays, so 60 ms with nothing written is its end. A stream's
 * times are its first sample's, as near as a 10 ms look finds it, and its
 * parts' are counted in samples from that.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "audio_log.h"

#define LOOK_NS     10000000L   /* how often a capture is looked at */
#define QUIET_MS    60          /* nothing written for this long: the stream ended */
#define SILENT_DB   (-55.0)     /* a window this quiet is silence */
#define WAV_HEADER  44u

typedef struct source {
	char      name[32];
	char      path[4200];
	int       fd;
	int       header_read;
	unsigned  rate;
	unsigned  channels;
	uint8_t   partial[8];       /* a frame's bytes, split across reads */
	unsigned  partial_length;
	int       active;
	long long began_ms;         /* the stream's first look, from the log's start */
	long long last_data_ms;
	unsigned long long frames;  /* in this stream */
	/* The window being filled. */
	double    sum_squares;
	unsigned  crossings;
	unsigned  window_frames;
	unsigned  first_crossing;   /* the window's frames at its first and last */
	unsigned  last_crossing;
	int       last_sign;
	/* What was said last, and what two windows running have said since. */
	int       said_kind;        /* 0 nothing yet, 1 silence, 2 sound */
	double    said_frequency;
	double    said_db;
	int       pending_kind;
	double    pending_frequency;
	double    pending_db;
	double    pending_first_frequency;
	unsigned long long pending_at;   /* its first window's first frame */
	unsigned  pending_windows;
	unsigned  streams;
	FILE     *record;
	unsigned long long recorded;
	long long hush_at;          /* the capture's size when hushed, -1 not */
	long long read_to;          /* how far it has been read */
} source;

struct hull_audio_log {
	source          sources[HULL_AUDIO_SOURCES];
	unsigned        count;
	FILE           *log;
	char            record_dir[4200];
	hull_audio_say *say;
	void           *context;
	long long       start_ms;
	pthread_t       thread;
	int             stopping;
	pthread_mutex_t lock;
};

static long long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void say_line(hull_audio_log *l, const char *line)
{
	if (l->log != NULL) {
		fprintf(l->log, "%s\n", line);
		fflush(l->log);
	}
	if (l->say != NULL)
		l->say(l->context, line);
}

/* Seconds since the log began, of frame `frame` of `s`'s stream. */
static double at_seconds(const source *s, unsigned long long frame)
{
	return (double)(s->began_ms) / 1000.0 + (double)frame / (double)(s->rate ? s->rate : 44100u);
}

static void put_le(uint8_t *at, uint32_t value, unsigned bytes)
{
	for (unsigned i = 0u; i < bytes; i++)
		at[i] = (uint8_t)(value >> (8u * i));
}

static void wav_header(uint8_t *h, unsigned rate, unsigned channels, uint32_t data)
{
	memcpy(h, "RIFF", 4u);
	put_le(h + 4, 36u + data, 4u);
	memcpy(h + 8, "WAVEfmt ", 8u);
	put_le(h + 16, 16u, 4u);
	put_le(h + 20, 1u, 2u);
	put_le(h + 22, channels, 2u);
	put_le(h + 24, rate, 4u);
	put_le(h + 28, rate * channels * 2u, 4u);
	put_le(h + 32, channels * 2u, 2u);
	put_le(h + 34, 16u, 2u);
	memcpy(h + 36, "data", 4u);
	put_le(h + 40, data, 4u);
}

/* The stream's file closed, its header saying how long it is. */
static void record_end(source *s)
{
	uint8_t h[WAV_HEADER];

	if (s->record == NULL)
		return;
	wav_header(h, s->rate, s->channels, (uint32_t)s->recorded);
	if (fseek(s->record, 0L, SEEK_SET) == 0)
		fwrite(h, 1u, sizeof h, s->record);
	fclose(s->record);
	s->record = NULL;
}

static void stream_begins(hull_audio_log *l, source *s, long long now)
{
	char line[200];

	s->active = 1;
	s->began_ms = now - l->start_ms;
	s->frames = 0u;
	s->said_kind = 0;
	s->pending_windows = 0u;
	s->window_frames = 0u;
	s->sum_squares = 0.0;
	s->crossings = 0u;
	s->streams++;
	snprintf(line, sizeof line, "%.3f %s: begins", (double)s->began_ms / 1000.0, s->name);
	say_line(l, line);
	if (l->record_dir[0] != '\0') {
		char    path[4400];
		uint8_t h[WAV_HEADER] = { 0 };

		snprintf(path, sizeof path, "%s/%s-%03u-%.3f.wav", l->record_dir, s->name, s->streams,
		         (double)s->began_ms / 1000.0);
		if ((s->record = fopen(path, "we")) != NULL) {
			fwrite(h, 1u, sizeof h, s->record);
			s->recorded = 0u;
		} else {
			snprintf(line, sizeof line, "%.3f %s: not recorded: %s", (double)s->began_ms / 1000.0, s->name,
			         strerror(errno));
			say_line(l, line);
		}
	}
}

static void stream_ends(hull_audio_log *l, source *s)
{
	char line[200];

	snprintf(line, sizeof line, "%.3f %s: ends, %.3f s", at_seconds(s, s->frames), s->name,
	         (double)s->frames / (double)(s->rate ? s->rate : 44100u));
	say_line(l, line);
	record_end(s);
	s->active = 0;
}

/* A 20 ms window done: said where two running differ from what was said. */
static void window_done(hull_audio_log *l, source *s)
{
	double rms = sqrt(s->sum_squares / (double)(s->window_frames ? s->window_frames : 1u));
	double db = rms > 0.0 ? 20.0 * log10(rms / 32768.0) : -120.0;
	int    kind = db < SILENT_DB ? 1 : 2;
	/* Half a cycle between each crossing and the next: measured from the
	 * window's first to its last, which is as fine as a sample, where a
	 * count of them alone would be 25 Hz coarse. */
	double frequency = s->crossings >= 2u && s->last_crossing > s->first_crossing ?
	                   (double)(s->crossings - 1u) * (double)s->rate /
	                       (2.0 * (double)(s->last_crossing - s->first_crossing)) :
	                   (double)s->crossings * (double)s->rate / (2.0 * (double)s->window_frames);
	int    like_said = kind == s->said_kind &&
	                   (kind == 1 || (fabs(frequency - s->said_frequency) <= 0.03 * s->said_frequency + 2.0 &&
	                                  fabs(db - s->said_db) <= 6.0));
	unsigned long long first = s->frames - s->window_frames;

	if (like_said) {
		s->pending_windows = 0u;
	} else if (s->pending_windows > 0u && kind == s->pending_kind &&
	           (kind == 1 || (fabs(frequency - s->pending_frequency) <= 0.03 * s->pending_frequency + 2.0 &&
	                          fabs(db - s->pending_db) <= 6.0))) {
		char line[200];

		/* Two windows agree: said, from the first of them. */
		if (kind == 1)
			snprintf(line, sizeof line, "%.3f %s: silence", at_seconds(s, s->pending_at), s->name);
		/* A tone where the two agree within 1% and a crossing, a window's
		 * first sample having none before it at a stream's start. */
		else if (fabs(frequency - s->pending_first_frequency) <=
		         0.01 * frequency + (double)s->rate / (2.0 * (double)(s->rate / 50u)))
			snprintf(line, sizeof line, "%.3f %s: a tone of %.0f Hz, %.0f dBFS", at_seconds(s, s->pending_at),
			         s->name, frequency, db);
		else
			snprintf(line, sizeof line, "%.3f %s: sound around %.0f Hz, %.0f dBFS",
			         at_seconds(s, s->pending_at), s->name, frequency, db);
		say_line(l, line);
		s->said_kind = kind;
		s->said_frequency = frequency;
		s->said_db = db;
		s->pending_windows = 0u;
	} else {
		s->pending_kind = kind;
		s->pending_frequency = frequency;
		s->pending_first_frequency = frequency;
		s->pending_db = db;
		s->pending_at = first;
		s->pending_windows = 1u;
	}
	s->window_frames = 0u;
	s->sum_squares = 0.0;
	s->crossings = 0u;
}

/* One frame's samples, 16-bit little-endian, mixed to one channel. */
static void frame(hull_audio_log *l, source *s, const uint8_t *bytes)
{
	long   sum = 0;
	double v;
	int    sign;

	for (unsigned c = 0u; c < s->channels; c++)
		sum += (int16_t)(bytes[2u * c] | bytes[2u * c + 1u] << 8);
	v = (double)sum / (double)s->channels;
	s->sum_squares += v * v;
	sign = v >= 0.0 ? 1 : -1;
	/* Across windows too: only a stream's first sample has none before it. */
	if (s->frames > 0u && sign != s->last_sign) {
		if (s->crossings == 0u)
			s->first_crossing = s->window_frames;
		s->last_crossing = s->window_frames;
		s->crossings++;
	}
	s->last_sign = sign;
	s->window_frames++;
	s->frames++;
	if (s->window_frames >= s->rate / 50u)
		window_done(l, s);
}

/* What has been written to `s`'s capture since the last look. */
static void look(hull_audio_log *l, source *s, long long now)
{
	uint8_t buffer[65536];
	ssize_t got;
	size_t  frame_bytes;

	if (s->fd < 0 && (s->fd = open(s->path, O_RDONLY | O_CLOEXEC)) < 0)
		return;
	if (!s->header_read) {
		uint8_t h[WAV_HEADER];

		if (pread(s->fd, h, sizeof h, 0) != (ssize_t)sizeof h)
			return;
		s->channels = (unsigned)(h[22] | h[23] << 8);
		s->rate = (unsigned)(h[24] | h[25] << 8 | h[26] << 16 | (unsigned)h[27] << 24);
		if (s->channels == 0u || s->channels > 2u || s->rate < 1000u || s->rate > 192000u) {
			s->channels = 2u;
			s->rate = 44100u;
		}
		if (lseek(s->fd, WAV_HEADER, SEEK_SET) < 0)
			return;
		s->header_read = 1;
		s->read_to = WAV_HEADER;
	}
	frame_bytes = 2u * s->channels;
	for (;;) {
		size_t at = 0u;
		size_t want = sizeof buffer;

		pthread_mutex_lock(&l->lock);
		if (s->hush_at >= 0 && s->read_to + (long long)want > s->hush_at)
			want = s->hush_at > s->read_to ? (size_t)(s->hush_at - s->read_to) : 0u;
		pthread_mutex_unlock(&l->lock);
		if (want == 0u || (got = read(s->fd, buffer, want)) <= 0)
			break;
		s->read_to += got;

		if (!s->active)
			stream_begins(l, s, now);
		s->last_data_ms = now;
		if (s->record != NULL) {
			fwrite(buffer, 1u, (size_t)got, s->record);
			s->recorded += (unsigned long long)got;
		}
		while (s->partial_length > 0u && at < (size_t)got) {
			s->partial[s->partial_length++] = buffer[at++];
			if (s->partial_length == frame_bytes) {
				frame(l, s, s->partial);
				s->partial_length = 0u;
			}
		}
		for (; at + frame_bytes <= (size_t)got; at += frame_bytes)
			frame(l, s, buffer + at);
		while (at < (size_t)got)
			s->partial[s->partial_length++] = buffer[at++];
	}
	if (s->active && now - s->last_data_ms >= QUIET_MS)
		stream_ends(l, s);
}

static void *watch(void *opaque)
{
	hull_audio_log *l = opaque;
	struct timespec pause = { 0, LOOK_NS };

	for (;;) {
		long long now = now_ms();
		int       stop;

		pthread_mutex_lock(&l->lock);
		stop = l->stopping;
		pthread_mutex_unlock(&l->lock);
		for (unsigned i = 0u; i < l->count; i++)
			look(l, &l->sources[i], now);
		if (stop)
			break;
		nanosleep(&pause, NULL);
	}
	for (unsigned i = 0u; i < l->count; i++)
		if (l->sources[i].active)
			stream_ends(l, &l->sources[i]);
	return NULL;
}

hull_audio_log *hull_audio_log_start(const char *const *names, const char *const *paths, unsigned count,
                                     const char *log_path, const char *record_dir, hull_audio_say *say,
                                     void *context, char *why, size_t cap)
{
	hull_audio_log *l;

	if (count == 0u || count > HULL_AUDIO_SOURCES) {
		snprintf(why, cap, "a machine's sound is logged from 1 to %u sources", HULL_AUDIO_SOURCES);
		return NULL;
	}
	if ((l = calloc(1u, sizeof *l)) == NULL) {
		snprintf(why, cap, "out of memory");
		return NULL;
	}
	l->count = count;
	for (unsigned i = 0u; i < count; i++) {
		snprintf(l->sources[i].name, sizeof l->sources[i].name, "%s", names[i]);
		snprintf(l->sources[i].path, sizeof l->sources[i].path, "%s", paths[i]);
		l->sources[i].fd = -1;
		l->sources[i].hush_at = -1;
	}
	if (log_path != NULL && (l->log = fopen(log_path, "ae")) == NULL) {
		snprintf(why, cap, "%s: %s", log_path, strerror(errno));
		free(l);
		return NULL;
	}
	if (record_dir != NULL) {
		snprintf(l->record_dir, sizeof l->record_dir, "%s", record_dir);
		if (mkdir(record_dir, 0755) != 0 && errno != EEXIST) {
			snprintf(why, cap, "%s: %s", record_dir, strerror(errno));
			if (l->log != NULL)
				fclose(l->log);
			free(l);
			return NULL;
		}
	}
	l->say = say;
	l->context = context;
	l->start_ms = now_ms();
	pthread_mutex_init(&l->lock, NULL);
	if (pthread_create(&l->thread, NULL, watch, l) != 0) {
		snprintf(why, cap, "the audio log's thread could not be started");
		if (l->log != NULL)
			fclose(l->log);
		free(l);
		return NULL;
	}
	return l;
}

void hull_audio_log_hush(hull_audio_log *l)
{
	if (l == NULL)
		return;
	pthread_mutex_lock(&l->lock);
	for (unsigned i = 0u; i < l->count; i++) {
		struct stat st;

		l->sources[i].hush_at = stat(l->sources[i].path, &st) == 0 ? (long long)st.st_size : 0;
	}
	pthread_mutex_unlock(&l->lock);
}

void hull_audio_log_stop(hull_audio_log *l)
{
	if (l == NULL)
		return;
	pthread_mutex_lock(&l->lock);
	l->stopping = 1;
	pthread_mutex_unlock(&l->lock);
	pthread_join(l->thread, NULL);
	for (unsigned i = 0u; i < l->count; i++)
		if (l->sources[i].fd >= 0)
			close(l->sources[i].fd);
	if (l->log != NULL)
		fclose(l->log);
	pthread_mutex_destroy(&l->lock);
	free(l);
}
