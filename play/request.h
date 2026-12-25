/*
 * request.h -- the requests and replies of hull's machines on stdio,
 * hull-nes's and hull-snes's: one s-expression a line each way, numbers
 * decimal, byte blocks one hex string, text quoted with its quotes and
 * backslashes escaped. Console-agnostic; each program answers its own
 * words.
 */
#ifndef HULL_PLAY_REQUEST_H
#define HULL_PLAY_REQUEST_H

#include <stddef.h>
#include <stdint.h>

enum { PLAY_ARGS = 16 };

/* A request: its word and up to PLAY_ARGS arguments, each a word, a
 * number, a string (kept in place, unescaped -- only hex and paths are
 * sent) or a parenthesised list, given as the text inside it with
 * `list` set. The line is cut up in place. */
typedef struct play_request {
	char  word[32];
	int   count;
	char *arg[PLAY_ARGS];
	char  list[PLAY_ARGS];
} play_request;

int play_parse(char *line, play_request *out);

/* A decimal number, the whole of `text`: 0, or -1. */
int play_number(const char *text, unsigned long long *out);

/* Hex in a string to bytes, malloc'd: 0, or -1 for odd or not hex. */
int play_unhex(const char *text, uint8_t **out, size_t *length);

void play_put_text(const char *text);                  /* "..." */
void play_put_hex(const uint8_t *bytes, size_t length); /* "0a1b..." */
void play_hex_reply(const char *name, const uint8_t *bytes, size_t length); /* (NAME "..")\n */
void play_error(const char *why);                      /* (error "why")\n */

/* A whole file, malloc'd, of at most `most` bytes: NULL where it cannot
 * be read or is larger. */
uint8_t *play_read_file(const char *path, size_t *length, size_t most);

#endif
