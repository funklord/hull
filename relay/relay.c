/*
 * relay.c -- messages carried part by part, each way. See relay.h.
 */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <zlib.h>

#include "relay_call.h"
#include "relay.h"

/* The packets' heads, and what is left of the letters for a part's bytes. */
#define ASK_HEAD    45u
#define ANSWER_HEAD 27u
#define PACKET(letters) ((uint32_t)((letters) / 4u * 3u))

static const char letters64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

/* base64url with no padding: three bytes in four letters, none of which
 * fuzznet escapes. */
static size_t to_letters(const uint8_t *bytes, size_t n, char *out)
{
	size_t at = 0u;

	for (size_t i = 0u; i < n; i += 3u) {
		size_t   left = n - i;
		uint32_t three = (uint32_t)bytes[i] << 16 | (left > 1u ? (uint32_t)bytes[i + 1u] << 8 : 0u) |
		                 (left > 2u ? (uint32_t)bytes[i + 2u] : 0u);

		out[at++] = letters64[three >> 18];
		out[at++] = letters64[three >> 12 & 63u];
		if (left > 1u)
			out[at++] = letters64[three >> 6 & 63u];
		if (left > 2u)
			out[at++] = letters64[three & 63u];
	}
	out[at] = '\0';
	return at;
}

/* The bytes of `n` letters into `out`, `cap` of them, or 0. */
static uint32_t from_letters(const char *in, size_t n, uint8_t *out, size_t cap)
{
	uint32_t held = 0u;
	unsigned bits = 0u;
	uint32_t at = 0u;

	for (size_t i = 0u; i < n; i++) {
		const char *found = in[i] != '\0' ? strchr(letters64, in[i]) : NULL;

		if (found == NULL)
			return 0u;
		held = held << 6 | (uint32_t)(found - letters64);
		bits += 6u;
		if (bits >= 8u) {
			bits -= 8u;
			if (at == cap)
				return 0u;
			out[at++] = (uint8_t)(held >> bits);
		}
	}
	return at;
}

int hull_relay_end_open(hull_relay_end *end, int fd)
{
	memset(end, 0, sizeof *end);
	end->fd = fd;
	end->coming_number = 1u;
	end->room = malloc(HULL_AGENT_READER_SIZE);
	if (end->room == NULL)
		return -1;
	hull_agent_reader_init(&end->reader, end->room, HULL_AGENT_READER_SIZE);
	return 0;
}

void hull_relay_end_close(hull_relay_end *end)
{
	free(end->room);
	free(end->going);
	free(end->coming);
	free(end->writing);
	memset(end, 0, sizeof *end);
	end->fd = -1;
}

/* The next whole message read, packed and numbered, where none is going. */
static void load(hull_relay_end *end)
{
	hull_sexpr_doc    body;
	hull_agent_status status;
	uLongf            packed;

	if (end->going != NULL || end->broken)
		return;
	status = hull_agent_reader_next(&end->reader, &body, NULL);
	if (status == HULL_AGENT_WAIT)
		return;
	if (status != HULL_AGENT_OK) {
		end->broken = 1;
		return;
	}
	packed = compressBound(body.length);
	end->going = malloc(packed);
	if (end->going == NULL) {
		end->broken = 1;
		return;
	}
	end->going_zlib = compress2(end->going, &packed, body.data, body.length, 6) == Z_OK &&
	                  packed < body.length;
	if (!end->going_zlib) {
		packed = body.length;
		memcpy(end->going, body.data, body.length);
	}
	end->going_length = (uint32_t)packed;
	end->going_size = body.length;
	end->going_at = 0u;
	end->going_number++;
}

int hull_relay_end_wants(const hull_relay_end *end)
{
	return end->going == NULL && !end->at_end && !end->broken;
}

void hull_relay_end_read(hull_relay_end *end)
{
	uint8_t chunk[16384];
	size_t  space = HULL_AGENT_READER_SIZE - end->reader.frames.have;
	ssize_t n;

	if (!hull_relay_end_wants(end))
		return;
	n = read(end->fd, chunk, space < sizeof chunk ? space : sizeof chunk);
	if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
		return;
	if (n <= 0) {
		end->at_end = 1;
		return;
	}
	if (hull_agent_reader_push(&end->reader, chunk, (uint32_t)n) != HULL_AGENT_OK)
		end->broken = 1;
	load(end);
}

void hull_relay_end_write(hull_relay_end *end)
{
	while (end->writing != NULL) {
		ssize_t n = write(end->fd, end->writing + end->writing_at,
		                  end->writing_length - end->writing_at);

		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			return;
		if (n <= 0) {
			/* Nobody reads it any more, and what they said last may be
			 * unread here still: it is for the read to say they went. */
			n = (ssize_t)(end->writing_length - end->writing_at);
		}
		end->writing_at += (uint32_t)n;
		if (end->writing_at == end->writing_length) {
			free(end->writing);
			end->writing = NULL;
		}
	}
}

int hull_relay_end_done(const hull_relay_end *end)
{
	return end->broken || (end->at_end && end->going == NULL);
}

/* What the peer wants next of the messages going to it: the one after this
 * says this has arrived. One before is an ask overtaken by a later, and
 * one past that is no state the peer can be in. */
static void wanted(hull_relay_end *end, uint32_t number, uint32_t at)
{
	if (number < end->going_number || (number == end->going_number && end->going == NULL))
		return;
	if (number == end->going_number && at <= end->going_length) {
		end->moved += at != end->going_at ? 1u : 0u;
		end->going_at = at;
	} else if (number == end->going_number + 1u && at == 0u) {
		end->moved += end->going != NULL ? 1u : 0u;
		free(end->going);
		end->going = NULL;
		load(end);
	} else {
		end->broken = 1;
	}
}

/* A part come from the peer: one not next is one heard before, and one
 * that comes while the last message is still being written is asked for
 * again, as the number wanted has not moved. */
static void take(hull_relay_end *end, situ_view_t part)
{
	uint32_t n = hull_call_part_bytes_len(part);
	uint32_t packed = hull_call_part_packed_get(part);
	uint32_t size = hull_call_part_size_get(part);
	int      zlib = hull_call_part_how_get(part) == HULL_CALL_PACKING_ZLIB;
	uint8_t *body;
	uint32_t wrote;
	uLongf   got = size;

	if (n == 0u || end->broken || end->writing != NULL ||
	    hull_call_part_number_get(part) != end->coming_number ||
	    hull_call_part_at_get(part) != end->coming_at)
		return;
	if (end->coming == NULL) {
		end->coming_length = packed;
		end->coming_size = size;
		end->coming_zlib = zlib;
		end->coming = malloc(packed > 0u ? packed : 1u);
	}
	if (end->coming == NULL || packed != end->coming_length || size != end->coming_size ||
	    zlib != end->coming_zlib || (!zlib && packed != size) || n > packed - end->coming_at) {
		end->broken = 1;
		return;
	}
	memcpy(end->coming + end->coming_at, hull_call_part_bytes_ptr(part), n);
	end->coming_at += n;
	end->moved++;
	if (end->coming_at < packed)
		return;
	body = end->coming;
	if (zlib) {
		body = malloc(size > 0u ? size : 1u);
		if (body == NULL || uncompress(body, &got, end->coming, packed) != Z_OK || got != size) {
			free(body);
			end->broken = 1;
			return;
		}
	}
	end->writing = malloc((size_t)size + HULL_AGENT_LENGTH_SIZE);
	if (end->writing == NULL ||
	    hull_agent_frame(end->writing, size + HULL_AGENT_LENGTH_SIZE, body, size, &wrote) !=
	    HULL_AGENT_OK) {
		free(end->writing);
		end->writing = NULL;
		end->broken = 1;
	} else {
		end->writing_length = wrote;
		end->writing_at = 0u;
	}
	if (zlib)
		free(body);
	free(end->coming);
	end->coming = NULL;
	end->coming_at = 0u;
	end->coming_number++;
	hull_relay_end_write(end);
}

/* The next part of what is going, `cap` bytes at most, into the packet at
 * the part's view; its length. The place moves when the peer says so. */
static uint32_t put(hull_relay_end *end, situ_view_t part, uint8_t *bytes, uint32_t cap)
{
	uint32_t n;

	if (end != NULL)
		load(end);
	if (end == NULL || end->going == NULL)
		return 0u;
	n = end->going_length - end->going_at;
	n = n < cap ? n : cap;
	hull_call_part_number_set(part, end->going_number);
	hull_call_part_at_set(part, end->going_at);
	hull_call_part_packed_set(part, end->going_length);
	hull_call_part_size_set(part, end->going_size);
	hull_call_part_how_set(part, end->going_zlib ? HULL_CALL_PACKING_ZLIB :
	                        HULL_CALL_PACKING_PLAIN);
	memcpy(bytes, end->going + end->going_at, n);
	return n;
}

size_t hull_relay_ask(hull_relay_end *end, hull_relay_does does,
                      const uint8_t session[HULL_RELAY_SESSION], size_t letters, size_t room,
                      char out[HULL_RELAY_BINARY_LETTERS + 1u])
{
	uint8_t     packet[PACKET(HULL_RELAY_BINARY_LETTERS)] = { 0 };
	uint32_t    length = PACKET(letters < HULL_RELAY_BINARY_LETTERS ? letters : HULL_RELAY_BINARY_LETTERS);
	situ_msg_t  msg;
	situ_view_t ask, up;
	uint32_t    n = 0u;

	situ_msg_init(&msg, packet, length);
	if (hull_call_ask_view(&msg, 0u, length, &ask) != SITU_OK ||
	    hull_call_ask_up_view(ask, &up) != SITU_OK)
		return 0u;
	hull_call_ask_version_set(ask, 1u);
	hull_call_ask_op_set(ask, (hull_call_op_t)does);
	memcpy(hull_call_ask_session_ptr(ask), session, HULL_RELAY_SESSION);
	hull_call_ask_room_set(ask, (uint16_t)(room < HULL_RELAY_BINARY_LETTERS ? room : HULL_RELAY_BINARY_LETTERS));
	if (end != NULL) {
		hull_call_ask_want_number_set(ask, end->coming_number);
		hull_call_ask_want_at_set(ask, end->coming_at);
		n = put(end, up, packet + ASK_HEAD, length - ASK_HEAD);
	}
	return to_letters(packet, ASK_HEAD + n, out);
}

/* `length` bytes of an ask as a view, or 0. */
static int view_ask(uint8_t *packet, uint32_t length, situ_msg_t *msg, situ_view_t *ask, situ_view_t *up)
{
	situ_msg_init(msg, packet, length);
	return hull_call_ask_view(msg, 0u, length, ask) == SITU_OK &&
	       hull_call_ask_validate(*ask) == SITU_OK && hull_call_ask_up_view(*ask, up) == SITU_OK;
}

int hull_relay_read_ask(const char *letters, size_t length, hull_relay_asked *out)
{
	situ_msg_t  msg;
	situ_view_t ask, up;

	out->length = from_letters(letters, length, out->packet, sizeof out->packet);
	if (!view_ask(out->packet, out->length, &msg, &ask, &up))
		return 0;
	out->does = (hull_relay_does)hull_call_ask_op_get(ask);
	out->room = hull_call_ask_room_get(ask);
	memcpy(out->session, hull_call_ask_session_ptr(ask), HULL_RELAY_SESSION);
	return 1;
}

void hull_relay_hear_ask(hull_relay_end *end, const hull_relay_asked *asked)
{
	uint8_t     packet[sizeof asked->packet];
	situ_msg_t  msg;
	situ_view_t ask, up;

	memcpy(packet, asked->packet, asked->length);
	if (!view_ask(packet, asked->length, &msg, &ask, &up))
		return;
	hull_relay_end_write(end);
	wanted(end, hull_call_ask_want_number_get(ask), hull_call_ask_want_at_get(ask));
	take(end, up);
}

size_t hull_relay_answer(hull_relay_end *end, hull_relay_is is, const char *words, size_t letters,
                         char out[HULL_RELAY_BINARY_LETTERS + 1u])
{
	uint8_t     packet[PACKET(HULL_RELAY_BINARY_LETTERS)] = { 0 };
	uint32_t    length = PACKET(letters < HULL_RELAY_BINARY_LETTERS ? letters : HULL_RELAY_BINARY_LETTERS);
	situ_msg_t  msg;
	situ_view_t answer, down;
	uint32_t    n = 0u;

	situ_msg_init(&msg, packet, length);
	if (hull_call_answer_view(&msg, 0u, length, &answer) != SITU_OK ||
	    hull_call_answer_down_view(answer, &down) != SITU_OK)
		return 0u;
	hull_call_answer_version_set(answer, 1u);
	hull_call_answer_state_set(answer, (hull_call_state_t)is);
	if (end != NULL) {
		hull_call_answer_want_number_set(answer, end->coming_number);
		hull_call_answer_want_at_set(answer, end->coming_at);
		n = put(end, down, packet + ANSWER_HEAD, length - ANSWER_HEAD);
	} else if (words != NULL) {
		size_t said = strlen(words);

		n = said < length - ANSWER_HEAD ? (uint32_t)said : length - ANSWER_HEAD;
		memcpy(packet + ANSWER_HEAD, words, n);
	}
	return to_letters(packet, ANSWER_HEAD + n, out);
}

int hull_relay_hear_answer(hull_relay_end *end, const char *letters, size_t length, hull_relay_is *is,
                           char *words, size_t cap)
{
	uint8_t     packet[PACKET(HULL_RELAY_BINARY_LETTERS)];
	situ_msg_t  msg;
	situ_view_t answer, down;
	uint32_t    n = from_letters(letters, length, packet, sizeof packet);
	uint32_t    said;

	situ_msg_init(&msg, packet, n);
	if (hull_call_answer_view(&msg, 0u, n, &answer) != SITU_OK ||
	    hull_call_answer_validate(answer) != SITU_OK ||
	    hull_call_answer_down_view(answer, &down) != SITU_OK)
		return 0;
	*is = (hull_relay_is)hull_call_answer_state_get(answer);
	if (cap > 0u)
		words[0] = '\0';
	if (hull_call_part_number_get(down) == 0u && cap > 0u) {
		said = hull_call_part_bytes_len(down);
		said = said < cap ? said : (uint32_t)cap - 1u;
		/* Another host's words, shown on a terminal: printable or a dot. */
		for (uint32_t i = 0u; i < said; i++) {
			uint8_t c = hull_call_part_bytes_ptr(down)[i];

			words[i] = c >= 0x20u && c < 0x7fu ? (char)c : '.';
		}
		words[said] = '\0';
	}
	if (end != NULL && (*is == HULL_RELAY_GOING || *is == HULL_RELAY_ENDED)) {
		wanted(end, hull_call_answer_want_number_get(answer),
		       hull_call_answer_want_at_get(answer));
		take(end, down);
	}
	return 1;
}
