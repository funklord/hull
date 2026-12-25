/*
 * window.c -- a console played on an SDL window (window.h), the loop
 * hull-nes and hull-snes share.
 */
#define _GNU_SOURCE
#include "window.h"
#include "request.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL.h>

/* --- the machine's state in a file: hull snapshot's ---------------------- */

int play_write_state(play_machine *p, const char *path, char *why, size_t cap)
{
	size_t   n = p->state_size(p->machine);
	uint8_t *blob = malloc(n);
	char     temporary[4400];
	FILE    *f;
	int      ok;

	if (blob == NULL || strlen(path) > sizeof temporary - 5) {
		snprintf(why, cap, blob == NULL ? "out of memory" : "the state's path is too long");
		free(blob);
		return -1;
	}
	p->save(p->machine, blob);
	snprintf(temporary, sizeof temporary, "%s.new", path);
	f  = fopen(temporary, "wb");
	ok = f && fwrite(blob, 1, n, f) == n;
	if (f && fclose(f) != 0)
		ok = 0;
	if (ok && rename(temporary, path) != 0)
		ok = 0;
	free(blob);
	if (!ok) {
		snprintf(why, cap, "%s cannot be written: %s", path, strerror(errno));
		remove(temporary);
		return -1;
	}
	fprintf(stderr, "%s: the machine's state written to %s, %zu bytes\n", p->program, path, n);
	return 0;
}

int play_read_state(play_machine *p, const char *path, char *why, size_t cap)
{
	size_t   n;
	uint8_t *blob = play_read_file(path, &n, (size_t)256 << 20);
	char     refused[256];

	if (!blob) {
		snprintf(why, cap, "%s cannot be read: %s", path, strerror(errno));
		return -1;
	}
	if (p->load(p->machine, blob, n, refused, sizeof refused) < 0) {
		snprintf(why, cap, "%s is not a state of this machine's: %s", path, refused);
		free(blob);
		return -1;
	}
	free(blob);
	fprintf(stderr, "%s: the machine's state read from %s, %zu bytes\n", p->program, path, n);
	return 0;
}

static void control_answer(void *context, const char *line, char *reply, size_t cap)
{
	play_machine *p = context;
	char          path[4200];
	char          why[4400];
	const char   *open = strchr(line, '"'), *close = open ? strchr(open + 1, '"') : NULL;
	int           save = !strncmp(line, "(save-to ", 9), load = !strncmp(line, "(load-from ", 11);

	if ((!save && !load) || !close || (size_t)(close - open - 1) >= sizeof path) {
		snprintf(reply, cap, "(error \"the requests are (save-to \\\"PATH\\\") and (load-from \\\"PATH\\\")\")");
		return;
	}
	snprintf(path, sizeof path, "%.*s", (int)(close - open - 1), open + 1);
	if ((save ? play_write_state(p, path, why, sizeof why)
	          : play_read_state(p, path, why, sizeof why)) == 0) {
		snprintf(reply, cap, "(ok)");
	} else {
		for (char *q = why; *q; q++)
			if (*q == '"' || *q == '\\')
				*q = '\'';
		snprintf(reply, cap, "(error \"%s\")", why);
		fprintf(stderr, "%s: %s\n", p->program, why);
	}
}

/* --- the window ---------------------------------------------------------- */

static int write_ppm(const char *path, const uint32_t *picture, int width, int height)
{
	FILE *f = fopen(path, "wb");
	if (!f)
		return -1;
	fprintf(f, "P6\n%d %d\n255\n", width, height);
	for (size_t i = 0; i < (size_t)width * (size_t)height; i++) {
		fputc((int)(picture[i] >> 16 & 0xff), f);
		fputc((int)(picture[i] >> 8 & 0xff), f);
		fputc((int)(picture[i] & 0xff), f);
	}
	return fclose(f) != 0 ? -1 : 0;
}

int play_window(play_machine *p, long frames, const char *screenshot, const char *view,
                const char *sound, const char *control)
{
	static play_control controls;
	static play_view    views;
	static play_sound   sounds;
	static int16_t      samples[2 * 48000];
	const size_t        pixels = (size_t)p->width * (size_t)p->height;
	const size_t        view_bytes = (size_t)p->view_width * (size_t)p->view_height * 3;
	uint32_t           *picture = calloc(pixels, sizeof *picture);
	uint8_t            *rgb = calloc(view_bytes, 1);
	uint64_t            played = 0;
	char                why[256];

	if (!picture || !rgb) {
		fprintf(stderr, "%s: out of memory for the picture\n", p->program);
		free(picture);
		free(rgb);
		return 1;
	}
	play_control_open(&controls, p->program, control);
	/* A socket that cannot be served costs the views, not the game. */
	play_sound_open(&sounds, p->program, sound, p->sound_header);
	play_view_open(&views, p->program, view, p->view_header, view_bytes);
	views.input = p->view_input;
	views.gone = p->view_gone;

	if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) {
		fprintf(stderr, "%s: no screen: %s\n", p->program, SDL_GetError());
		free(picture);
		free(rgb);
		return 1;
	}
	SDL_Window *window = SDL_CreateWindow(p->program, SDL_WINDOWPOS_UNDEFINED,
	                                      SDL_WINDOWPOS_UNDEFINED, p->width * p->scale,
	                                      p->height * p->scale, SDL_WINDOW_RESIZABLE);
	SDL_Renderer *renderer = window ? SDL_CreateRenderer(window, -1, 0) : NULL;
	SDL_Texture *texture = renderer ? SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888,
	                                                    SDL_TEXTUREACCESS_STREAMING, p->width,
	                                                    p->height)
	                                : NULL;
	if (!texture) {
		fprintf(stderr, "%s: no window: %s\n", p->program, SDL_GetError());
		SDL_Quit();
		free(picture);
		free(rgb);
		return 1;
	}
	SDL_RenderSetLogicalSize(renderer, p->width, p->height);
	/* Run unseen, as under a viewer, the window is SDL's dummy: nothing is
	 * drawn on it, which took half of each frame, and slept as a screen's
	 * refresh would, with the frame's keys already read. */
	const int seen = strcmp(SDL_GetCurrentVideoDriver(), "dummy") != 0;

	/* Sound where a device opens, the core's 48 kHz stereo mix queued a
	 * frame at a time; with none the game plays on silent. */
	SDL_AudioDeviceID speaker = 0;
	if (SDL_InitSubSystem(SDL_INIT_AUDIO) == 0) {
		SDL_AudioSpec want, have;
		SDL_zero(want);
		want.freq = 48000;
		want.format = AUDIO_S16SYS;
		want.channels = 2;
		want.samples = 1024;
		speaker = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
	}
	if (speaker || sounds.listener >= 0)
		p->audio(p->machine, 1);
	if (speaker)
		SDL_PauseAudioDevice(speaker, 0);
	else
		fprintf(stderr, "%s: no sound: %s\n", p->program, SDL_GetError());

	double frequency = (double)SDL_GetPerformanceFrequency();
	double next = (double)SDL_GetPerformanceCounter() / frequency;
	int status = 0;
	long count = 0;
	for (int running = 1; running && (frames <= 0 || count < frames); count++) {
		SDL_Event event;
		while (SDL_PollEvent(&event))
			if (event.type == SDL_QUIT)
				running = 0;
		p->input(p->machine, SDL_GetKeyboardState(NULL));
		play_control_poll(&controls, control_answer, p);
		if (p->frame(p->machine, why, sizeof why) < 0) {
			fprintf(stderr, "%s: the machine stopped: %s\n", p->program, why);
			status = 1;
			break;
		}
		p->picture(p->machine, picture);
		played++;      /* the streams' clock: a picture and its sound share it */
		if (views.listener >= 0) {
			if (p->view) {
				p->view(picture, rgb);
			} else {
				for (size_t i = 0; i < pixels; i++) {
					rgb[3 * i]     = (uint8_t)(picture[i] >> 16);
					rgb[3 * i + 1] = (uint8_t)(picture[i] >> 8);
					rgb[3 * i + 2] = (uint8_t)picture[i];
				}
			}
			play_view_frame(&views, rgb, played);
		}
		if (count % 300 == 299 && p->battery_write)       /* about five seconds */
			p->battery_write(p->machine);
		size_t n = 0;
		if (speaker || sounds.listener >= 0) {
			n = p->audio_drain(p->machine, samples, sizeof samples / sizeof samples[0]);
			play_sound_frame(&sounds, samples, n, played);
		}
		if (speaker) {
			/* Behind by more than a fifth of a second: drop, not lag. */
			if (SDL_GetQueuedAudioSize(speaker) < 48000u * 4u / 5u)
				SDL_QueueAudio(speaker, samples, (Uint32)(n * sizeof samples[0]));
		}
		if (seen) {
			SDL_UpdateTexture(texture, NULL, picture, p->width * (int)sizeof picture[0]);
			SDL_RenderClear(renderer);
			SDL_RenderCopy(renderer, texture, NULL, NULL);
			SDL_RenderPresent(renderer);
		}
		next += p->period;
		double now = (double)SDL_GetPerformanceCounter() / frequency;
		if (next > now)
			play_view_wait(&views, next - now);
		else if (now - next > 0.25)
			next = now;      /* fallen behind: start the pacing again */
	}
	if (p->battery_write && p->battery_write(p->machine) != 0)
		status = 1;
	play_view_close(&views);
	play_sound_close(&sounds);
	play_control_close(&controls);
	if (screenshot && write_ppm(screenshot, picture, p->width, p->height) != 0) {
		fprintf(stderr, "%s: cannot write %s\n", p->program, screenshot);
		status = 1;
	}
	if (speaker)
		SDL_CloseAudioDevice(speaker);
	SDL_DestroyTexture(texture);
	SDL_DestroyRenderer(renderer);
	SDL_DestroyWindow(window);
	SDL_Quit();
	free(picture);
	free(rgb);
	return status;
}
