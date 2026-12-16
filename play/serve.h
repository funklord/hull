/*
 * serve.h -- a played machine's picture and sound, served to whoever
 * connects: hull-gui's Screen tab, its F8 window and `--play`, over
 * `hull exec ID -- view` and `-- sound`. Shared by hull-nes and
 * hull-apple2, which link it; hull itself does not.
 *
 * A view socket: a viewer reads one line, the program's header (as
 * "hull-nes view 2 256 240 rgb"), then whole frames of the size given,
 * each after its frame number (eight bytes, little-endian, counted from
 * the program's start), a frame the same as the last sent not sent again
 * and a frame dropped rather than queued for a viewer still reading the
 * last. What a viewer
 * writes is handed to the program as it arrives, and the program is told
 * when that viewer goes, so it can let go of what it held.
 *
 * A sound socket: a line (as "hull-nes sound 2 48000 2 s16le"), then
 * each frame's samples as it mixes them, a block: its frame number (eight
 * bytes), the count of its sample frames (four bytes, both little-endian),
 * then the samples. A listener still taking the last block misses this
 * one whole, never part of a block. Nothing it writes is read. The frame
 * numbers are the two streams' common clock: a player holds a picture
 * until the sound of its frame is heard (gui/src/play_view.cpp).
 */
#ifndef HULL_PLAY_SERVE_H
#define HULL_PLAY_SERVE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { PLAY_CLIENTS = 8 };

typedef struct play_viewer {
	int    fd;                  /* -1: a free slot */
	size_t sent;                /* of the frame under way; frame_bytes: none */
	size_t header;              /* of the header line, still to send */
} play_viewer;

typedef struct play_view {
	int          listener;      /* -1: not serving */
	const char  *path;
	const char  *header;        /* the line, newline included */
	size_t       frame_bytes;
	uint8_t     *last;          /* what viewers are sent from: the number, then the frame */
	play_viewer  viewers[PLAY_CLIENTS];
	/* Bytes viewer `i` wrote, and that it is gone. Either may be NULL. */
	void       (*input)(void *context, int i, const uint8_t *bytes, size_t length);
	void       (*gone)(void *context, int i);
	void        *context;
	const char  *program;       /* for messages: "hull-nes" */
} play_view;

typedef struct play_listener {
	int     fd;                 /* -1: a free slot */
	size_t  header;
	uint8_t rest[16384 + 12];
	size_t  resting;
} play_listener;

typedef struct play_sound {
	int           listener;     /* -1: not serving */
	const char   *path;
	const char   *header;
	play_listener listeners[PLAY_CLIENTS];
	const char   *program;
} play_sound;

/* A listening Unix socket at `path`, a socket a killed run left there
 * replaced; -1, said on stderr, where it cannot be. */
int play_listen(const char *program, const char *path);

/* Serving from `path` (NULL: not), frames of `frame_bytes`. 0, or -1
 * where the socket cannot be made -- which costs the views, not the
 * game: the view is then left off. */
int play_view_open(play_view *v, const char *program, const char *path, const char *header,
                   size_t frame_bytes);
/* This frame offered: viewers taken, what they wrote handed on, and the
 * frame sent to those that have finished the last, if it changed. */
void play_view_frame(play_view *v, const uint8_t *frame, uint64_t number);
/* The rest of a frame's time, `seconds`, waited out with the viewers in
 * hand rather than asleep: what they write handed on as it comes, so the
 * next frame has the newest, and what is left of a frame, where a socket
 * did not take it whole, sent as soon as it does. */
void play_view_wait(play_view *v, double seconds);
/* A pad for one frame: the buttons held, and those `tapped`, pressed and
 * let go since the last, so a tap shorter than a frame, or one whose two
 * bytes came together over ssh, is still a press. `pairs`: the two pairs
 * of opposite directions, of which a tap gives way to what is held. */
uint16_t play_pad(uint16_t held, uint16_t tapped, const uint16_t pairs[2]);
void play_view_close(play_view *v);

/* A control socket: one request a connection, a line, answered with a
 * line by `answer` between frames -- how the engine asks a played machine
 * to save or load its state (`hull snapshot`). A client that sends no
 * line within a second is let go. */
typedef struct play_control {
	int         listener;       /* -1: not serving */
	const char *path;
	const char *program;
} play_control;

int  play_control_open(play_control *c, const char *program, const char *path);
/* Each waiting request answered: `answer` writes its reply, a line
 * without its newline, into `reply` of `cap` bytes. */
void play_control_poll(play_control *c, void (*answer)(void *context, const char *line,
                                                       char *reply, size_t cap),
                       void *context);
void play_control_close(play_control *c);

int  play_sound_open(play_sound *s, const char *program, const char *path, const char *header);
void play_sound_frame(play_sound *s, const int16_t *samples, size_t count, uint64_t number);
void play_sound_close(play_sound *s);

#ifdef __cplusplus
}
#endif

#endif
