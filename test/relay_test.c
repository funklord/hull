/*
 * relay_test.c -- two ends of relay/relay.c, a frontend's and a core's,
 * joined by calls that are lost, said twice and overtaken: every message
 * arrives once, whole and in order, whatever happens to the calls.
 */

#define _GNU_SOURCE

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../relay/relay.h"

static unsigned cases;
static unsigned failures;

#define CHECK(what, ...) do { \
	cases++; \
	if (!(what)) { \
		failures++; \
		printf("FAIL %s:%d: ", __FILE__, __LINE__); \
		printf(__VA_ARGS__); \
		printf("\n"); \
	} \
} while (0)

static const uint8_t id[HULL_RELAY_SESSION] = { 7 };

/* The letters an ask may take, and its answer: a text call's, or a binary
 * call's. */
static size_t ask_letters = HULL_RELAY_ASK_LETTERS;
static size_t answer_letters = HULL_RELAY_ANSWER_LETTERS;

typedef struct side {
	int            own;    /* the test's end of the descriptor */
	hull_relay_end end;
} side;

static void side_open(side *s)
{
	int pair[2];

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair) != 0 ||
	    hull_relay_end_open(&s->end, pair[1]) != 0) {
		printf("relay_test: no socket\n");
		exit(1);
	}
	s->own = pair[0];
}

static void side_close(side *s)
{
	close(s->own);
	close(s->end.fd);
	hull_relay_end_close(&s->end);
}

/* Message `n`, `size` bytes in its one atom, which compress or do not. */
static uint32_t message(uint8_t *out, unsigned n, uint32_t size, int noise)
{
	char     head[64];
	uint32_t h = (uint32_t)snprintf(head, sizeof head, "(4:data%u:", size);
	uint32_t length = h + size + 1u;
	uint32_t x = n * 2654435761u + 1u;

	out[0] = (uint8_t)(length >> 24);
	out[1] = (uint8_t)(length >> 16);
	out[2] = (uint8_t)(length >> 8);
	out[3] = (uint8_t)length;
	memcpy(out + 4, head, h);
	for (uint32_t i = 0u; i < size; i++) {
		x ^= x << 13;
		x ^= x >> 17;
		x ^= x << 5;
		out[4u + h + i] = noise ? (uint8_t)x : (uint8_t)n;
	}
	out[4u + h + size] = ')';
	return length + 4u;
}

/* Written as far as the socket takes it. */
static void feed(int fd, const uint8_t *data, size_t total, size_t *at)
{
	while (*at < total) {
		ssize_t n = write(fd, data + *at, total - *at);

		if (n <= 0)
			return;
		*at += (size_t)n;
	}
}

static void drain(int fd, uint8_t *data, size_t cap, size_t *at)
{
	while (*at < cap) {
		ssize_t n = read(fd, data + *at, cap - *at);

		if (n <= 0)
			return;
		*at += (size_t)n;
	}
}

/* The far end's answer to `letters`, as hull-fuzznet makes it. */
static int far_answers(side *far, const char *letters, char *out)
{
	hull_relay_asked asked;

	if (!hull_relay_read_ask(letters, strlen(letters), &asked))
		return 0;
	hull_relay_hear_ask(&far->end, &asked);
	hull_relay_end_read(&far->end);
	hull_relay_answer(&far->end, hull_relay_end_done(&far->end) ? HULL_RELAY_ENDED : HULL_RELAY_GOING,
	                  NULL, asked.room, out);
	return 1;
}

/* Messages both ways, one call in `lose` unheard there and one in `lose`
 * unheard here, each asked again; and each ask of old said once more. */
static void test_both_ways(unsigned lose, const char *name)
{
	static const uint32_t sizes[] = { 1, 10, 200, 300, 1000, 60000, 65536, 5, 900000, 3 };
	enum { COUNT = sizeof sizes / sizeof sizes[0] };
	size_t   cap = 4u << 20;
	uint8_t *up = malloc(cap), *down = malloc(cap), *got_up = malloc(cap), *got_down = malloc(cap);
	size_t   up_length = 0u, down_length = 0u, up_at = 0u, down_at = 0u, heard_up = 0u, heard_down = 0u;
	char     letters[HULL_RELAY_BINARY_LETTERS + 1u], old[HULL_RELAY_BINARY_LETTERS + 1u] = "";
	char     answer[HULL_RELAY_BINARY_LETTERS + 1u];
	side     near, far;
	unsigned calls = 0u;
	unsigned dice = 12345u;

	side_open(&near);
	side_open(&far);
	for (unsigned i = 0u; i < COUNT; i++) {
		up_length += message(up + up_length, i, sizes[i], (int)(i & 1u));
		down_length += message(down + down_length, i + 50u, sizes[COUNT - 1u - i], (int)(i & 1u));
	}
	for (; calls < 60000u && (heard_up < up_length || heard_down < down_length); calls++) {
		hull_relay_is is;
		size_t        n;

		feed(near.own, up, up_length, &up_at);
		feed(far.own, down, down_length, &down_at);
		hull_relay_end_read(&near.end);
		hull_relay_end_write(&near.end);
		n = hull_relay_ask(&near.end, HULL_RELAY_GO, id, ask_letters, answer_letters, letters);
		if (n == 0u || n > ask_letters) {
			CHECK(0, "%s: an ask of %zu letters", name, n);
			break;
		}
		dice = dice * 1103515245u + 12345u;
		if (lose > 0u && (dice >> 16) % lose == 0u)
			continue;
		if (!far_answers(&far, letters, answer)) {
			CHECK(0, "%s: an ask not read", name);
			break;
		}
		dice = dice * 1103515245u + 12345u;
		if (lose == 0u || (dice >> 16) % lose != 0u)
			hull_relay_hear_answer(&near.end, answer, strlen(answer), &is, NULL, 0u);
		/* An ask from before, come late: nothing is done twice for it. */
		if (lose > 0u && old[0] != '\0' && calls % 7u == 0u)
			far_answers(&far, old, answer);
		strcpy(old, letters);
		drain(far.own, got_up, cap, &heard_up);
		drain(near.own, got_down, cap, &heard_down);
		if (near.end.broken || far.end.broken)
			break;
	}
	CHECK(!near.end.broken && !far.end.broken, "%s: broken, near %d far %d, after %u calls", name,
	      near.end.broken, far.end.broken, calls);
	CHECK(heard_up == up_length && memcmp(up, got_up, up_length) == 0,
	      "%s: %zu of %zu bytes went up, or others", name, heard_up, up_length);
	CHECK(heard_down == down_length && memcmp(down, got_down, down_length) == 0,
	      "%s: %zu of %zu bytes came down, or others", name, heard_down, down_length);
	side_close(&near);
	side_close(&far);
	free(up);
	free(down);
	free(got_up);
	free(got_down);
}

/* The core says its last and closes: ended is said once that has arrived. */
static void test_last_words(void)
{
	uint8_t       said[256], got[256];
	size_t        length = message(said, 1u, 100u, 1), at = 0u, heard = 0u;
	char          letters[HULL_RELAY_BINARY_LETTERS + 1u], answer[HULL_RELAY_BINARY_LETTERS + 1u];
	side          near, far;
	hull_relay_is is = HULL_RELAY_GOING;
	unsigned      calls = 0u;

	side_open(&near);
	side_open(&far);
	feed(far.own, said, length, &at);
	shutdown(far.own, SHUT_WR);
	while (is == HULL_RELAY_GOING && calls++ < 10u) {
		hull_relay_ask(&near.end, HULL_RELAY_GO, id, ask_letters, answer_letters, letters);
		far_answers(&far, letters, answer);
		hull_relay_hear_answer(&near.end, answer, strlen(answer), &is, NULL, 0u);
	}
	drain(near.own, got, sizeof got, &heard);
	CHECK(is == HULL_RELAY_ENDED, "the core closed, and %u calls said %d", calls, (int)is);
	CHECK(heard == length && memcmp(said, got, length) == 0, "the last words came as %zu bytes of %zu",
	      heard, length);
	side_close(&near);
	side_close(&far);
}

/* The core has said its last and closed whole, with a message on its way to
 * it: what it said still arrives. */
static void test_last_words_crossed(void)
{
	uint8_t       said[256], crossing[256], got[256];
	size_t        length = message(said, 1u, 100u, 1), up = message(crossing, 2u, 50u, 1);
	size_t        at = 0u, sent = 0u, heard = 0u;
	char          letters[HULL_RELAY_BINARY_LETTERS + 1u], answer[HULL_RELAY_BINARY_LETTERS + 1u];
	side          near, far;
	hull_relay_is is = HULL_RELAY_GOING;
	unsigned      calls = 0u;

	side_open(&near);
	side_open(&far);
	feed(far.own, said, length, &at);
	close(far.own);
	feed(near.own, crossing, up, &sent);
	hull_relay_end_read(&near.end);
	while (is == HULL_RELAY_GOING && calls++ < 10u) {
		hull_relay_ask(&near.end, HULL_RELAY_GO, id, ask_letters, answer_letters, letters);
		far_answers(&far, letters, answer);
		hull_relay_hear_answer(&near.end, answer, strlen(answer), &is, NULL, 0u);
	}
	drain(near.own, got, sizeof got, &heard);
	CHECK(is == HULL_RELAY_ENDED && heard == length && memcmp(said, got, length) == 0,
	      "the last words crossed by a message came as %zu bytes of %zu, state %d", heard, length, (int)is);
	far.own = open("/dev/null", O_RDONLY);
	side_close(&near);
	side_close(&far);
}

/* A frontend that reads nothing holds its core back, one message here. */
static void test_slow_reader(void)
{
	size_t        cap = 8u << 20, length = 0u, at = 0u;
	uint8_t      *said = malloc(cap);
	char          letters[HULL_RELAY_BINARY_LETTERS + 1u], answer[HULL_RELAY_BINARY_LETTERS + 1u];
	side          near, far;
	hull_relay_is is;

	side_open(&near);
	side_open(&far);
	for (unsigned i = 0u; i < 6u; i++)
		length += message(said + length, i, 1000000u, 0);
	for (unsigned i = 0u; i < 3000u; i++) {
		feed(far.own, said, length, &at);
		hull_relay_ask(&near.end, HULL_RELAY_GO, id, ask_letters, answer_letters, letters);
		far_answers(&far, letters, answer);
		hull_relay_hear_answer(&near.end, answer, strlen(answer), &is, NULL, 0u);
	}
	CHECK(near.end.writing != NULL && near.end.coming_number == 2u,
	      "nobody read, and %u messages were taken", near.end.coming_number - 1u);
	side_close(&near);
	side_close(&far);
	free(said);
}

static void test_refused(void)
{
	static const char *const none[] = { "", "A", "====", "AQ", "AgEAAQIDBAUGBwgJCgsMDQ4PAAAAAQ" };
	char             answer[HULL_RELAY_BINARY_LETTERS + 1u];
	char             letters[HULL_RELAY_BINARY_LETTERS + 1u];
	char             words[64];
	char             name[900];
	hull_relay_asked asked;
	hull_relay_is    is = HULL_RELAY_GOING;
	side             near;
	uint8_t          bad[] = { 0, 0, 0, 3, 'n', 'o', '!' };

	for (unsigned i = 0u; i < sizeof none / sizeof none[0]; i++) {
		CHECK(!hull_relay_read_ask(none[i], strlen(none[i]), &asked), "taken for an ask: %s", none[i]);
		CHECK(!hull_relay_hear_answer(NULL, none[i], strlen(none[i]), &is, NULL, 0u),
		      "taken for an answer: %s", none[i]);
	}
	hull_relay_answer(NULL, HULL_RELAY_REFUSED, "no\033[2J core", answer_letters, answer);
	CHECK(hull_relay_hear_answer(NULL, answer, strlen(answer), &is, words, sizeof words) &&
	      is == HULL_RELAY_REFUSED && strcmp(words, "no.[2J core") == 0,
	      "refused in words came as %d, %s", (int)is, words);
	memset(name, 'n', sizeof name - 1u);
	name[sizeof name - 1u] = '\0';
	CHECK(hull_relay_answer(NULL, HULL_RELAY_NAMED, name, answer_letters, answer) <= HULL_RELAY_ANSWER_LETTERS &&
	      hull_relay_hear_answer(NULL, answer, strlen(answer), &is, words, sizeof words) &&
	      strlen(words) == sizeof words - 1u, "a long name came as %zu letters", strlen(words));
	/* What is no message of hull's goes no further. */
	side_open(&near);
	if (write(near.own, bad, sizeof bad) != (ssize_t)sizeof bad)
		CHECK(0, "the socket took nothing");
	hull_relay_end_read(&near.end);
	CHECK(near.end.broken && near.end.going == NULL, "three letters went as a message");
	hull_relay_ask(&near.end, HULL_RELAY_GO, id, ask_letters, answer_letters, letters);
	CHECK(hull_relay_read_ask(letters, strlen(letters), &asked) && asked.does == HULL_RELAY_GO,
	      "an ask with nothing in it is not read");
	side_close(&near);
}

int main(void)
{
	signal(SIGPIPE, SIG_IGN);
	test_both_ways(0u, "every call heard");
	test_both_ways(3u, "a third of the calls lost each way");
	ask_letters = answer_letters = HULL_RELAY_BINARY_LETTERS;
	test_both_ways(0u, "in binary calls");
	test_both_ways(3u, "in binary calls, a third lost each way");
	ask_letters = HULL_RELAY_ASK_LETTERS;
	answer_letters = HULL_RELAY_ANSWER_LETTERS;
	test_last_words();
	test_last_words_crossed();
	test_slow_reader();
	test_refused();
	printf("relay: %u cases, %u failed\n", cases, failures);
	return failures == 0u ? 0 : 1;
}
