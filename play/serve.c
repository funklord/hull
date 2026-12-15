/*
 * serve.c -- a played machine's picture and sound to its viewers and
 * listeners (serve.h). Moved here from hull-nes when hull-apple2 came to
 * need the same.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include "serve.h"

int play_listen(const char *program, const char *path)
{
	struct sockaddr_un at;
	struct stat        st;
	int                fd;

	if (strlen(path) >= sizeof at.sun_path) {
		fprintf(stderr, "%s: %s is too long for a socket's path\n", program, path);
		return -1;
	}
	/* A socket left by a run that was killed; nothing else is removed. */
	if (lstat(path, &st) == 0 && S_ISSOCK(st.st_mode))
		unlink(path);
	memset(&at, 0, sizeof at);
	at.sun_family = AF_UNIX;
	memcpy(at.sun_path, path, strlen(path) + 1);
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0 || bind(fd, (struct sockaddr *)&at, sizeof at) != 0
	    || listen(fd, PLAY_CLIENTS) != 0) {
		fprintf(stderr, "%s: cannot serve at %s: %s\n", program, path, strerror(errno));
		if (fd >= 0)
			close(fd);
		return -1;
	}
	return fd;
}

/* --- the control socket -------------------------------------------------- */

int play_control_open(play_control *c, const char *program, const char *path)
{
	c->program  = program;
	c->path     = path;
	c->listener = path != NULL ? play_listen(program, path) : -1;
	return path == NULL || c->listener >= 0 ? 0 : -1;
}

void play_control_poll(play_control *c, void (*answer)(void *context, const char *line,
                                                       char *reply, size_t cap),
                       void *context)
{
	/* A few a frame at most, so a stream of them cannot stall the game. */
	for (int round = 0; round < 4 && c->listener >= 0; round++) {
		struct timeval wait = { 1, 0 };
		char           line[8192];
		char           reply[8192];
		size_t         have = 0;
		int            fd = accept4(c->listener, NULL, NULL, SOCK_CLOEXEC);

		if (fd < 0)
			return;
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof wait);
		while (have < sizeof line - 1) {
			ssize_t n = read(fd, line + have, sizeof line - 1 - have);

			if (n <= 0)
				break;
			have += (size_t)n;
			if (memchr(line, '\n', have) != NULL)
				break;
		}
		line[have] = 0;
		if (strchr(line, '\n') != NULL) {
			*strchr(line, '\n') = 0;
			reply[0] = 0;
			answer(context, line, reply, sizeof reply - 1);
			strcat(reply, "\n");
			if (send(fd, reply, strlen(reply), MSG_NOSIGNAL) < 0)
				fprintf(stderr, "%s: a control client went before its answer: %s\n", c->program,
				        strerror(errno));
		} else {
			fprintf(stderr, "%s: a control client sent no request\n", c->program);
		}
		close(fd);
	}
}

void play_control_close(play_control *c)
{
	if (c->listener >= 0) {
		close(c->listener);
		unlink(c->path);
	}
	c->listener = -1;
}

/* --- the picture --------------------------------------------------------- */

int play_view_open(play_view *v, const char *program, const char *path, const char *header,
                   size_t frame_bytes)
{
	v->listener = -1;
	v->path = path;
	v->header = header;
	v->frame_bytes = frame_bytes;
	v->last = NULL;
	v->program = program;
	for (int i = 0; i < PLAY_CLIENTS; i++)
		v->viewers[i].fd = -1;
	if (!path)
		return 0;
	v->last = calloc(1, 8u + frame_bytes);
	if (!v->last || (v->listener = play_listen(program, path)) < 0) {
		free(v->last);
		v->last = NULL;
		v->path = NULL;
		return -1;
	}
	return 0;
}

static void viewer_gone(play_view *v, int i)
{
	close(v->viewers[i].fd);
	v->viewers[i].fd = -1;
	if (v->gone)
		v->gone(v->context, i);
}

static void put_le(uint8_t *at, uint64_t value, int bytes)
{
	for (int i = 0; i < bytes; i++)
		at[i] = (uint8_t)(value >> (8 * i));
}

void play_view_frame(play_view *v, const uint8_t *frame, uint64_t number)
{
	const size_t whole = 8u + v->frame_bytes;
	const size_t header = strlen(v->header);
	int          busy = 0, changed, fd;

	if (v->listener < 0)
		return;
	/* `last` is what viewers are sent from, so it is not changed under
	 * one still part-way through it: that frame is dropped and the next
	 * compared again. */
	for (int i = 0; i < PLAY_CLIENTS; i++)
		busy |= v->viewers[i].fd >= 0 && v->viewers[i].sent > 0 && v->viewers[i].sent < whole;
	changed = !busy && memcmp(frame, v->last + 8, v->frame_bytes) != 0;
	if (changed) {
		put_le(v->last, number, 8);
		memcpy(v->last + 8, frame, v->frame_bytes);
	}

	while ((fd = accept4(v->listener, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC)) >= 0) {
		int i = 0;
		while (i < PLAY_CLIENTS && v->viewers[i].fd >= 0)
			i++;
		if (i == PLAY_CLIENTS) {
			close(fd);
			continue;
		}
		v->viewers[i] = (play_viewer){ fd, 0, header };
	}
	for (int i = 0; i < PLAY_CLIENTS; i++) {
		play_viewer *c = &v->viewers[i];
		uint8_t      in[256];
		ssize_t      n;
		int          gone = 0;

		if (c->fd < 0)
			continue;
		while ((n = read(c->fd, in, sizeof in)) > 0)
			if (v->input)
				v->input(v->context, i, in, (size_t)n);
		if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR))
			gone = 1;
		while (!gone && c->header > 0) {
			n = send(c->fd, v->header + header - c->header, c->header, MSG_NOSIGNAL);
			if (n > 0)
				c->header -= (size_t)n;
			else if (n < 0 && errno != EAGAIN && errno != EINTR)
				gone = 1;
			else
				break;
		}
		/* A new viewer starts on the frame as it stands, changed or not;
		 * one that has the last is sent this one if it changed. */
		if (!gone && c->header == 0 && c->sent == whole && changed)
			c->sent = 0;
		while (!gone && c->header == 0 && c->sent < whole) {
			n = send(c->fd, v->last + c->sent, whole - c->sent, MSG_NOSIGNAL);
			if (n > 0)
				c->sent += (size_t)n;
			else if (n < 0 && errno != EAGAIN && errno != EINTR)
				gone = 1;
			else
				break;
		}
		if (gone)
			viewer_gone(v, i);
	}
}

void play_view_close(play_view *v)
{
	for (int i = 0; i < PLAY_CLIENTS; i++)
		if (v->viewers[i].fd >= 0)
			close(v->viewers[i].fd);
	if (v->listener >= 0) {
		close(v->listener);
		unlink(v->path);
		v->listener = -1;
	}
	free(v->last);
	v->last = NULL;
}

/* --- the sound ----------------------------------------------------------- */

int play_sound_open(play_sound *s, const char *program, const char *path, const char *header)
{
	s->listener = -1;
	s->path = path;
	s->header = header;
	s->program = program;
	for (int i = 0; i < PLAY_CLIENTS; i++)
		s->listeners[i].fd = -1;
	if (!path)
		return 0;
	if ((s->listener = play_listen(program, path)) < 0) {
		s->path = NULL;
		return -1;
	}
	return 0;
}

static int send_some(int fd, const void *data, size_t length, size_t *sent)
{
	ssize_t n = send(fd, data, length, MSG_NOSIGNAL | MSG_DONTWAIT);

	if (n >= 0) {
		*sent = (size_t)n;
		return 0;
	}
	*sent = 0;
	return errno == EAGAIN || errno == EINTR ? 0 : -1;
}

void play_sound_frame(play_sound *s, const int16_t *samples, size_t count, uint64_t number)
{
	static uint8_t block[12u + 16384u];
	const uint8_t *bytes = block;
	size_t         length = 12u + count * sizeof samples[0];
	const size_t   header = strlen(s->header);
	int            fd;

	if (s->listener < 0)
		return;
	/* The block whole: its frame, its sample frames (two channels), the
	 * samples. One larger than a block can be is not sent. */
	if (length > sizeof block) {
		length = 0;
	} else {
		put_le(block, number, 8);
		put_le(block + 8, count / 2u, 4);
		memcpy(block + 12, samples, count * sizeof samples[0]);
	}
	while ((fd = accept4(s->listener, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC)) >= 0) {
		int i = 0;
		while (i < PLAY_CLIENTS && s->listeners[i].fd >= 0)
			i++;
		if (i == PLAY_CLIENTS) {
			close(fd);
			continue;
		}
		s->listeners[i].fd = fd;
		s->listeners[i].header = header;
		s->listeners[i].resting = 0;
	}
	for (int i = 0; i < PLAY_CLIENTS; i++) {
		play_listener *l = &s->listeners[i];
		size_t         sent;
		int            gone = 0;

		if (l->fd < 0)
			continue;
		if (l->header > 0) {
			gone = send_some(l->fd, s->header + header - l->header, l->header, &sent) != 0;
			l->header -= sent;
		}
		if (!gone && l->header == 0 && l->resting > 0) {
			gone = send_some(l->fd, l->rest, l->resting, &sent) != 0;
			memmove(l->rest, l->rest + sent, l->resting - sent);
			l->resting -= sent;
		}
		/* This frame's, whole, only to one with nothing left over. */
		if (!gone && l->header == 0 && l->resting == 0 && length > 0 && count > 0) {
			gone = send_some(l->fd, bytes, length, &sent) != 0;
			if (!gone && sent < length && length - sent <= sizeof l->rest) {
				memcpy(l->rest, bytes + sent, length - sent);
				l->resting = length - sent;
			} else if (!gone && sent < length) {
				gone = 1;      /* cannot keep the sample whole */
			}
		}
		if (gone) {
			close(l->fd);
			l->fd = -1;
		}
	}
}

void play_sound_close(play_sound *s)
{
	for (int i = 0; i < PLAY_CLIENTS; i++)
		if (s->listeners[i].fd >= 0)
			close(s->listeners[i].fd);
	if (s->listener >= 0) {
		close(s->listener);
		unlink(s->path);
		s->listener = -1;
	}
}
