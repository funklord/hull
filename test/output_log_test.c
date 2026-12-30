/*
 * output_log_test.c -- core/output_log.c: what a machine writes, kept and
 * read back by its offsets, each byte a function of its own, so that one
 * out of place shows: pieces of a few bytes joined, two streams apart,
 * readers at their own pace, one lapped, and one whose record has gone.
 * A full log of the smallest records is read in a moment; walked from its
 * front for each, it took minutes, and a limit on processor time ends that.
 */
#define _DEFAULT_SOURCE

#include "output_log.h"

#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

#define MOST (1u << 20)

static unsigned cases;
static unsigned failures;

static void check(const char *what, int right, const char *detail)
{
	cases++;
	if (right)
		return;
	failures++;
	printf("FAIL %s: %s\n", what, detail);
}

static uint8_t byte_at(uint64_t offset)
{
	return (uint8_t)(offset * 7u + (offset >> 8) * 13u + (offset >> 16));
}

/* `length` bytes more on `fd`, each what its offset makes it. */
static void write_on(hull_output_log *log, int fd, size_t length)
{
	static uint8_t bytes[70000];

	for (size_t i = 0u; i < length; i++)
		bytes[i] = byte_at(log->end + i);
	hull_log_keep(log, fd, bytes, length, MOST);
}

/* All `place` has to read before `until`, `most` a piece: how many bytes,
 * and `*pieces`; `*wrong` where a byte is not its offset's. */
static uint64_t read_on(const hull_output_log *log, hull_log_place *place, uint64_t until, size_t most,
                        unsigned long *pieces, int *wrong)
{
	const uint8_t *bytes;
	uint64_t       total = 0u;
	size_t         n;
	int            fd;

	*pieces = 0u;
	for (uint64_t at = place->at; (n = hull_log_next(log, place, until, most, &fd, &bytes)) != 0u; at = place->at) {
		for (size_t i = 0u; i < n; i++)
			*wrong |= bytes[i] != byte_at(at + i);
		*wrong |= place->at != at + n || n > most;
		total += n;
		++*pieces;
	}
	return total;
}

static void too_long(int signal_number)
{
	static const char text[] = "FAIL a full log of small records: not read in 10 s of processor time\n";

	(void)signal_number;
	(void)!write(1, text, sizeof text - 1u);
	_exit(1);
}

int main(void)
{
	hull_output_log log = { 0 };
	hull_log_place  place = { 0 }, behind = { 0 };
	unsigned long   pieces;
	uint64_t        n;
	int             wrong = 0, fd = 0;
	const uint8_t  *bytes;
	char            detail[120];
	/* Processor time, not the clock's: a loaded host takes long over little. */
	const struct itimerval most = { { 0, 0 }, { 10, 0 } };

	signal(SIGPROF, too_long);
	setitimer(ITIMER_PROF, &most, NULL);

	/* A line of a boot loader's, a few bytes at a time, on one stream. */
	for (unsigned i = 0u; i < 100000u; i++)
		write_on(&log, 1, 3u);
	n = read_on(&log, &place, UINT64_MAX, 65536u, &pieces, &wrong);
	snprintf(detail, sizeof detail, "%llu bytes in %lu pieces%s", (unsigned long long)n, pieces,
	         wrong ? ", some wrong" : "");
	check("300,000 bytes, three at a time", n == 300000u && !wrong && pieces < 200u, detail);

	/* Read as it is written: each piece, though it joined the last. */
	for (unsigned i = 0u; i < 1000u; i++) {
		write_on(&log, 1, 5u);
		n = read_on(&log, &place, UINT64_MAX, 65536u, &pieces, &wrong);
		wrong |= n != 5u;
	}
	check("a reader at the end, each piece as it comes", !wrong, "not the piece written");

	/* Two streams by turns: kept apart, in order. */
	{
		int right = 1;

		for (unsigned i = 0u; i < 6u; i++)
			write_on(&log, i % 2u == 0u ? 1 : 2, 4u);
		for (unsigned i = 0u; i < 6u; i++)
			right &= hull_log_next(&log, &place, UINT64_MAX, 65536u, &fd, &bytes) == 4u &&
			         fd == (i % 2u == 0u ? 1 : 2);
		check("two streams by turns", right, "a piece of the other stream, or of both");
	}

	/* `until` holds a reader, and `most` a piece. */
	behind.at = log.end;
	write_on(&log, 1, 1000u);
	n = read_on(&log, &behind, log.end - 300u, 64u, &pieces, &wrong);
	snprintf(detail, sizeof detail, "%llu bytes in %lu pieces", (unsigned long long)n, pieces);
	check("to an offset, in pieces", n == 700u && pieces == 11u && !wrong, detail);

	/* Lapped: its record gone, it loses what went and reads on. */
	{
		uint64_t from = behind.at, lost;

		for (unsigned i = 0u; i < 40u; i++)
			write_on(&log, 1, 60000u);
		check("a lapped reader is given nothing", hull_log_next(&log, &behind, UINT64_MAX, 64u, &fd, &bytes) == 0u,
		      "some bytes");
		lost = hull_log_lost(&log, &behind);
		n = read_on(&log, &behind, UINT64_MAX, 65536u, &pieces, &wrong);
		snprintf(detail, sizeof detail, "lost %llu, read %llu", (unsigned long long)lost, (unsigned long long)n);
		check("and reads on, what it lost counted", from + lost + n == log.end && n == log.size && n <= MOST &&
		      n > MOST - 60000u && !wrong, detail);
	}

	/* The worst: a full log a byte to a record, read through, while it
	 * goes on being written. */
	for (unsigned i = 0u; i < MOST; i++)
		write_on(&log, 1 + (int)(i % 2u), 1u);
	place = (hull_log_place){ .at = log.start };
	n = 0u;
	for (unsigned i = 0u; i < MOST; i++) {
		n += hull_log_next(&log, &place, UINT64_MAX, 65536u, &fd, &bytes);
		if (i % 4u == 0u)
			write_on(&log, 1 + (int)(i / 4u % 2u), 1u);
	}
	snprintf(detail, sizeof detail, "%llu bytes", (unsigned long long)n);
	check("a full log of small records", n == MOST, detail);

	/* Dropped, as its slot is used again: a place in it finds nothing,
	 * and then what comes after. */
	hull_log_drop(&log);
	check("a dropped log", hull_log_next(&log, &place, UINT64_MAX, 64u, &fd, &bytes) == 0u && log.start == log.end,
	      "something was read of it");
	(void)hull_log_lost(&log, &place);
	write_on(&log, 1, 10u);
	n = read_on(&log, &place, UINT64_MAX, 64u, &pieces, &wrong);
	check("and what is written after", n == 10u && !wrong, "not read");
	hull_log_drop(&log);
	printf("output log: %u cases, %u failed\n", cases, failures);
	return failures == 0u ? 0 : 1;
}
