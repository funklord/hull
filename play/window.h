/*
 * window.h -- a console played on an SDL window, as hull-nes and
 * hull-snes play theirs (--window): the picture scaled to the window, the
 * keyboard as pad 1, the sound on the default device where one opens,
 * paced at the console's frame rate; and beside it the views, sound and
 * control sockets of play/serve.h, and the machine's state in a file (`hull
 * snapshot`, `hull stop --save`, --resume). Everything console-specific is
 * the play_machine's.
 */
#ifndef HULL_PLAY_WINDOW_H
#define HULL_PLAY_WINDOW_H

#include <stddef.h>
#include <stdint.h>

#include "serve.h"

typedef struct play_machine {
	const char *program;        /* "hull-nes": the window's title, the messages' */
	void       *machine;
	double      period;         /* seconds a frame */
	int         width, height;  /* the picture's, as picture() writes it */
	int         scale;          /* the window's first size, in pictures */
	const char *view_header;    /* the view socket's line, its frames
	                               view_width x view_height x 3 bytes */
	int         view_width, view_height;
	const char *sound_header;

	/* One frame: >= 0, or < 0 with why where the machine stops. */
	int    (*frame)(void *machine, char *why, size_t cap);
	/* The last frame's picture, width x height of 0xRRGGBB. */
	void   (*picture)(void *machine, uint32_t *out);
	/* The view's frame from the picture, RGB; NULL where they are one size. */
	void   (*view)(const uint32_t *picture, uint8_t *rgb);
	/* Pad 1 now: the keyboard's (SDL's state array) and the viewers'. */
	void   (*input)(void *machine, const uint8_t *keyboard);
	/* A viewer's bytes, and a viewer gone (play_view's callbacks). */
	void   (*view_input)(void *context, int i, const uint8_t *bytes, size_t length);
	void   (*view_gone)(void *context, int i);
	void   (*audio)(void *machine, int on);
	size_t (*audio_drain)(void *machine, int16_t *out, size_t cap);   /* 48 kHz stereo */
	/* The battery's save written where it changed: 0, or -1. NULL: none. */
	int    (*battery_write)(void *machine);
	/* The whole machine as a blob, for the state files. */
	size_t (*state_size)(void *machine);
	void   (*save)(void *machine, void *blob);
	int    (*load)(void *machine, const void *blob, size_t length, char *why, size_t cap);
} play_machine;

/* Played until the window closes or `frames` have run (0: no limit); the
 * last picture written to `screenshot` as a PPM where given. The exit
 * status: 0, or 1 where the machine stopped or a file could not be
 * written. */
int play_window(play_machine *p, long frames, const char *screenshot, const char *view,
                const char *sound, const char *control);

/* The machine's state written to `path` whole (by a rename), or read
 * back from it: 0, or -1 with why. */
int play_write_state(play_machine *p, const char *path, char *why, size_t cap);
int play_read_state(play_machine *p, const char *path, char *why, size_t cap);

#endif
