/*
 * relay.h -- one end of a connection between a frontend and a core on two
 * hosts, its messages carried by calls between them (project.md section
 * 4.10, #fuzznet-hosts).
 *
 * An end sits on a descriptor that speaks hull's framed messages -- the
 * frontend's at one host, the core's at the other -- and knows nothing of
 * what carries them between. The asker writes an ask with
 * hull_relay_ask(), the answerer reads it with hull_relay_hear_ask() and
 * writes hull_relay_answer(), and the asker reads that with
 * hull_relay_hear_answer(). Each message is numbered, and each end says
 * which it wants next and from where, so a call made twice, or whose
 * answer was lost, changes nothing.
 *
 * One message is held each way at a time, so neither host stores more
 * than a message for a peer that is slow, and the core's credit (B.2)
 * holds back whoever writes.
 */

#ifndef HULL_RELAY_H
#define HULL_RELAY_H

#include <stddef.h>
#include <stdint.h>

#include "framing.h"

#define HULL_RELAY_SESSION 16u

/* The letters an ask and an answer are at most, ended. In text fuzznet
 * takes a line of 512 bytes with the procedure's and the host's names in it,
 * and the name of who asked beside them, and brings back 1020
 * (FZN_REQUEST_MAX, FZN_DAEMON_CALL_ESCAPED_MAX); none of these letters is
 * escaped there. Its binary call takes 4096 each way (its sec 1901). */
#define HULL_RELAY_ASK_LETTERS    400u
#define HULL_RELAY_ANSWER_LETTERS 1012u
#define HULL_RELAY_BINARY_LETTERS 4096u

typedef enum hull_relay_does {
	HULL_RELAY_NAME = 1,
	HULL_RELAY_OPEN = 2,
	HULL_RELAY_GO = 3,
	HULL_RELAY_GONE = 4,
	HULL_RELAY_STORE = 5,
} hull_relay_does;

typedef enum hull_relay_is {
	HULL_RELAY_GOING = 0,
	HULL_RELAY_ENDED = 1,
	HULL_RELAY_UNKNOWN = 2,
	HULL_RELAY_REFUSED = 3,
	HULL_RELAY_NAMED = 4,
	HULL_RELAY_CLOSED = 5,
} hull_relay_is;

typedef struct hull_relay_end {
	int                fd;       /* the frontend's or the core's, not blocking */
	int                at_end;   /* it has closed, and nothing more is read */
	int                broken;   /* what it said, or the peer, was no message */

	/* Read from the descriptor, and the message on its way to the peer. */
	hull_agent_reader  reader;
	uint8_t           *room;
	uint8_t           *going;    /* packed, or NULL for none */
	uint32_t           going_length, going_size, going_at;
	int                going_zlib;
	uint32_t           going_number;

	/* The message on its way from the peer, and one to be written. */
	uint8_t           *coming;
	uint32_t           coming_length, coming_size, coming_at;
	int                coming_zlib;
	uint32_t           coming_number;
	uint8_t           *writing;
	uint32_t           writing_length, writing_at;

	uint64_t           moved;    /* parts that arrived, either way: busy from idle */
} hull_relay_end;

/* An ask as it was heard. */
typedef struct hull_relay_asked {
	hull_relay_does does;
	uint8_t         session[HULL_RELAY_SESSION];
	size_t          room;      /* the letters its answer may take */
	uint8_t         packet[HULL_RELAY_BINARY_LETTERS];
	uint32_t        length;
} hull_relay_asked;

/* 0, or -1 where memory ran out. `fd` is the caller's still. */
int  hull_relay_end_open(hull_relay_end *end, int fd);
void hull_relay_end_close(hull_relay_end *end);

/* Whether there is room to read the descriptor, and one read of it. */
int  hull_relay_end_wants(const hull_relay_end *end);
void hull_relay_end_read(hull_relay_end *end);

/* What there is to write to the descriptor, as much as it takes. */
void hull_relay_end_write(hull_relay_end *end);

/* Everything the descriptor said has reached the peer, and it has closed. */
int  hull_relay_end_done(const hull_relay_end *end);

/* The next ask, in `letters` at most, ended, its answer to take `room`;
 * `end` is NULL but to relay. */
size_t hull_relay_ask(hull_relay_end *end, hull_relay_does does,
                      const uint8_t session[HULL_RELAY_SESSION], size_t letters, size_t room,
                      char out[HULL_RELAY_BINARY_LETTERS + 1u]);
/* An ask read: 1, or 0 for what is none. */
int hull_relay_read_ask(const char *letters, size_t length, hull_relay_asked *out);
/* Its parts taken by the session's end. */
void hull_relay_hear_ask(hull_relay_end *end, const hull_relay_asked *asked);

/* The answer, of `end`, or of words alone where that is NULL, in `letters`
 * at most. */
size_t hull_relay_answer(hull_relay_end *end, hull_relay_is is, const char *words, size_t letters,
                         char out[HULL_RELAY_BINARY_LETTERS + 1u]);
/* An answer heard, its part taken by `end`, or its words written into
 * `words`: 1, or 0 for what is none. */
int hull_relay_hear_answer(hull_relay_end *end, const char *letters, size_t length, hull_relay_is *is,
                           char *words, size_t cap);

#endif
