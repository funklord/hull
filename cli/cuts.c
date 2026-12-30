/*
 * cuts.c -- `hull cuts`: a board's power cut in each of its flash
 * operations in turn, and what it boots after each.
 *
 * An update tool or a boot stage is proved against a power cut by cutting
 * at every step it takes, not at a moment: a cut at a time finds a step by
 * luck and not twice, and a sweep in steps of five once passed a file torn
 * at cuts 32 and 33 of 47 (project.md, NAND). So the machine of FILE is run
 * once for each N from 1, with (power_cut N) in its (tuning (pc ...)) --
 * the power going half way through its Nth program or erase, the board
 * starting again from its reset -- and what it prints after the cut is
 * read for what it booted: the first of the --boots patterns to match
 * names it, and none within --after seconds is `nothing`. The loop ends at
 * the first run that has no Nth operation, which is how it learns how many
 * the update had.
 *
 * Each run's spec is written beside FILE, as FILE's paths are its
 * directory's, under a name of this process's, and removed. Each run is
 * hull's own `run`, ended by SIGTERM, which stops its machine.
 */

#define _GNU_SOURCE
#include "cuts.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <regex.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "sexpr.h"

#define BOOTS_MAX 16u
/* What the emulator says as the power goes in a flash operation
 * (hw/core/flash_cut.c). */
#define CUT_SAID "the power goes in the middle of a flash operation"

typedef struct boot {
	const char *name;
	regex_t     pattern;
} boot;

static long long now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int number_of(const char *text, long low, long high, long *out)
{
	char *end = NULL;
	long  value;

	errno = 0;
	value = strtol(text, &end, 10);
	if (errno != 0 || end == text || *end != '\0' || value < low || value > high)
		return 0;
	*out = value;
	return 1;
}

/* A serial line idles as NULs across a reset, and one would hide what
 * follows it from every search of a line. */
size_t hull_cuts_text(char *text, size_t length)
{
	size_t kept = 0u;

	for (size_t i = 0u; i < length; i++)
		if (text[i] != '\0')
			text[kept++] = text[i];
	text[kept] = '\0';
	return kept;
}

/* FILE's text with (KEY N) in its first machine's (tuning (pc ...)), in
 * place of one already there, or a (tuning (pc (KEY N))) of its own where
 * it has none; NULL with `why` where FILE has no machine or is no board's.
 * `key` is power_cut or seed. */
char *hull_cuts_spec_with(const uint8_t *data, size_t length, const char *key_name, long n, char *why, size_t cap)
{
	hull_sexpr_doc   doc;
	hull_sexpr_form  form, head, item, inner, inner_head;
	hull_sexpr_error error;
	size_t           at = 0u;
	size_t           drop = 0u;            /* bytes from `at` replaced: a (KEY ...) already there */
	char             insert[96];
	char            *out;
	int              found = 0;

	if (hull_sexpr_open(&doc, data, length, HULL_SEXPR_READABLE, &error) != HULL_SEXPR_OK) {
		snprintf(why, cap, "line %u: %s", error.line, error.reason != NULL ? error.reason : "not read");
		return NULL;
	}
	for (int more = hull_sexpr_first(&doc, &form); more && !found; more = hull_sexpr_next(&doc, &form, &form)) {
		if (form.kind != HULL_SEXPR_LIST || !hull_sexpr_child(&doc, &form, &head) ||
		    !hull_sexpr_is(&doc, &head, "machine"))
			continue;
		found = 1;
		/* A board's: the pc backend's (tuning (pc (power_cut N))), which
		 * starts it again. A vm's NAND or NOR cut is its medium's own and
		 * ends the run. */
		{
			hull_sexpr_form key, value;
			int             board = 0;

			for (int k = hull_sexpr_next(&doc, &head, &key); k; k = hull_sexpr_next(&doc, &key, &key))
				if (key.kind == HULL_SEXPR_LIST && hull_sexpr_child(&doc, &key, &value) &&
				    hull_sexpr_is(&doc, &value, "backend") && hull_sexpr_next(&doc, &value, &value) &&
				    hull_sexpr_is(&doc, &value, "pc"))
					board = 1;
			if (!board) {
				snprintf(why, cap, "its machine is not (backend pc): the power is cut in each operation of a "
				         "board's flash, (tuning (pc ...)); a vm's NAND or NOR takes (power_cut N) on its medium");
				return NULL;
			}
		}
		at = form.offset + form.extent - 1u;
		snprintf(insert, sizeof insert, " (tuning (pc (%s %ld)))", key_name, n);
		for (int m = hull_sexpr_next(&doc, &head, &item); m; m = hull_sexpr_next(&doc, &item, &item)) {
			hull_sexpr_form name;

			if (item.kind != HULL_SEXPR_LIST || !hull_sexpr_child(&doc, &item, &name) ||
			    !hull_sexpr_is(&doc, &name, "tuning"))
				continue;
			at = item.offset + item.extent - 1u;
			snprintf(insert, sizeof insert, " (pc (%s %ld))", key_name, n);
			for (int t = hull_sexpr_next(&doc, &name, &inner); t; t = hull_sexpr_next(&doc, &inner, &inner)) {
				hull_sexpr_form entry, entry_head;

				if (inner.kind != HULL_SEXPR_LIST || !hull_sexpr_child(&doc, &inner, &inner_head) ||
				    !hull_sexpr_is(&doc, &inner_head, "pc"))
					continue;
				at = inner.offset + inner.extent - 1u;
				snprintf(insert, sizeof insert, " (%s %ld)", key_name, n);
				for (int e = hull_sexpr_next(&doc, &inner_head, &entry); e; e = hull_sexpr_next(&doc, &entry, &entry))
					if (entry.kind == HULL_SEXPR_LIST && hull_sexpr_child(&doc, &entry, &entry_head) &&
					    hull_sexpr_is(&doc, &entry_head, key_name)) {
						at = entry.offset;
						drop = entry.extent;
						snprintf(insert, sizeof insert, "(%s %ld)", key_name, n);
					}
			}
		}
	}
	if (!found) {
		snprintf(why, cap, "it has no (machine ...)");
		return NULL;
	}
	if ((out = malloc(length + strlen(insert) + 2u)) == NULL) {
		snprintf(why, cap, "out of memory");
		return NULL;
	}
	memcpy(out, data, at);
	memcpy(out + at, insert, strlen(insert));
	memcpy(out + at + strlen(insert), data + at + drop, length - at - drop);
	out[length - drop + strlen(insert)] = '\0';
	return out;
}

/* A signal to stop, SIGTERM, SIGINT or SIGHUP, its number: the run under
 * way is stopped as any other, by SIGTERM, so its machine stops, and its
 * spec is removed, rather than both left behind (hull-gui's Stop). */
static volatile sig_atomic_t stop_signal;

static void note_stop(int sig)
{
	stop_signal = sig;
}

/* One run, the power cut in its Nth operation: 1 with what it booted
 * named in `booted` (or "nothing"), 0 where it had no Nth operation by
 * --before, -1 where it could not be run, -2 where it ended by itself
 * before any cut, its status in `booted`, -3 where a signal stopped it. Its output goes to `log` where
 * one is open. */
static int one_run(const char *self, const char *conf, const boot *boots, unsigned boot_count,
                   long before_s, long after_s, FILE *log, char *booted, size_t cap)
{
	int       pipe_fds[2];
	pid_t     child;
	char      line[4096];
	size_t    used = 0u;
	int       cut = 0;
	int       ended_itself = 0;
	int       result = -1;
	long long started = now_ms();
	long long cut_ms = 0;
	int       status;

	snprintf(booted, cap, "nothing within %ld s", after_s);
	if (pipe2(pipe_fds, O_CLOEXEC) != 0)
		return -1;
	if ((child = fork()) < 0) {
		close(pipe_fds[0]);
		close(pipe_fds[1]);
		return -1;
	}
	if (child == 0) {
		dup2(pipe_fds[1], 1);
		dup2(pipe_fds[1], 2);
		execl(self, "hull", "run", "-f", conf, (char *)NULL);
		_exit(127);
	}
	close(pipe_fds[1]);
	for (;;) {
		long long     at = now_ms();
		long long     deadline = cut ? cut_ms + after_s * 1000 : started + before_s * 1000;
		struct pollfd p = { pipe_fds[0], POLLIN, 0 };
		ssize_t       got;

		if (stop_signal != 0) {
			result = -3;
			break;
		}
		if (at >= deadline) {
			result = cut ? 1 : 0;
			break;
		}
		if (poll(&p, 1, (int)(deadline - at)) <= 0)
			continue;
		if ((got = read(pipe_fds[0], line + used, sizeof line - 1u - used)) <= 0) {
			/* The run ended by itself: after a cut, nothing named was
			 * booted; before one, it never got as far, which is not the
			 * board having fewer operations -- a run that could not start
			 * ends so too. */
			ended_itself = !cut;
			result = cut ? 1 : -2;
			break;
		}
		if (log != NULL)
			fwrite(line + used, 1u, (size_t)got, log);
		used += hull_cuts_text(line + used, (size_t)got);
		for (char *nl; (nl = strchr(line, '\n')) != NULL || used == sizeof line - 1u;) {
			size_t taken = nl != NULL ? (size_t)(nl - line) + 1u : used;

			if (nl != NULL)
				*nl = '\0';
			if (!cut && strstr(line, CUT_SAID) != NULL) {
				cut = 1;
				cut_ms = now_ms();
			} else if (cut) {
				for (unsigned i = 0u; i < boot_count; i++)
					if (regexec(&boots[i].pattern, line, 0, NULL, 0) == 0) {
						snprintf(booted, cap, "%s", boots[i].name);
						result = 1;
						break;
					}
			}
			memmove(line, line + taken, used - taken);
			used -= taken;
			line[used] = '\0';
			if (result == 1)
				break;
		}
		if (result == 1)
			break;
	}
	kill(child, SIGTERM);
	/* The run stops its machine on SIGTERM; read on until it has, so it
	 * never blocks on a full pipe, and bound that too. */
	{
		long long give_up = now_ms() + 60000;

		for (;;) {
			struct pollfd p = { pipe_fds[0], POLLIN, 0 };
			char          drain[4096];
			ssize_t       got;

			if (now_ms() >= give_up) {
				kill(child, SIGKILL);
				break;
			}
			if (poll(&p, 1, 1000) <= 0)
				continue;
			if ((got = read(pipe_fds[0], drain, sizeof drain)) <= 0)
				break;
			if (log != NULL)
				fwrite(drain, 1u, (size_t)got, log);
		}
	}
	close(pipe_fds[0]);
	while (waitpid(child, &status, 0) < 0 && errno == EINTR)
		;
	if (ended_itself)
		snprintf(booted, cap, "%s %d", WIFEXITED(status) ? "status" : "signal",
		         WIFEXITED(status) ? WEXITSTATUS(status) : WIFSIGNALED(status) ? WTERMSIG(status) : -1);
	return result;
}

/* FILE's text with its first machine's (hostname "NAME"), in place of one
 * already there: a run's own name, by which `hull exec` reaches it. */
char *hull_cuts_spec_named(const char *text, const char *name, char *why, size_t cap)
{
	hull_sexpr_doc   doc;
	hull_sexpr_form  form, head, item, item_head;
	hull_sexpr_error error;
	size_t           length = strlen(text);
	size_t           at = 0u, drop = 0u;
	char             insert[200];
	char            *out;
	int              found = 0;

	if (hull_sexpr_open(&doc, (const uint8_t *)text, length, HULL_SEXPR_READABLE, &error) != HULL_SEXPR_OK) {
		snprintf(why, cap, "line %u: %s", error.line, error.reason != NULL ? error.reason : "not read");
		return NULL;
	}
	for (int more = hull_sexpr_first(&doc, &form); more && !found; more = hull_sexpr_next(&doc, &form, &form)) {
		if (form.kind != HULL_SEXPR_LIST || !hull_sexpr_child(&doc, &form, &head) ||
		    !hull_sexpr_is(&doc, &head, "machine"))
			continue;
		found = 1;
		at = form.offset + form.extent - 1u;
		snprintf(insert, sizeof insert, " (hostname \"%s\")", name);
		for (int m = hull_sexpr_next(&doc, &head, &item); m; m = hull_sexpr_next(&doc, &item, &item))
			if (item.kind == HULL_SEXPR_LIST && hull_sexpr_child(&doc, &item, &item_head) &&
			    hull_sexpr_is(&doc, &item_head, "hostname")) {
				at = item.offset;
				drop = item.extent;
				snprintf(insert, sizeof insert, "(hostname \"%s\")", name);
			}
	}
	if (!found) {
		snprintf(why, cap, "it has no (machine ...)");
		return NULL;
	}
	if ((out = malloc(length - drop + strlen(insert) + 1u)) == NULL) {
		snprintf(why, cap, "out of memory");
		return NULL;
	}
	memcpy(out, text, at);
	memcpy(out + at, insert, strlen(insert));
	memcpy(out + at + strlen(insert), text + at + drop, length - at - drop);
	out[length - drop + strlen(insert)] = '\0';
	return out;
}

uint8_t *hull_cuts_read(const char *file, size_t *length, char *why, size_t cap)
{
	uint8_t *data = NULL;
	FILE    *in;

	*length = 0u;
	if ((in = fopen(file, "re")) == NULL) {
		snprintf(why, cap, "%s: %s", file, strerror(errno));
		return NULL;
	}
	for (char chunk[8192];;) {
		size_t   got = fread(chunk, 1u, sizeof chunk, in);
		uint8_t *grown;

		if (got == 0u)
			break;
		if ((grown = realloc(data, *length + got)) == NULL) {
			free(data);
			fclose(in);
			snprintf(why, cap, "%s: out of memory", file);
			return NULL;
		}
		data = grown;
		memcpy(data + *length, chunk, got);
		*length += got;
	}
	fclose(in);
	if (data == NULL)
		snprintf(why, cap, "%s is empty", file);
	return data;
}

int hull_cuts(int argc, char **argv)
{
	const char *file = "hull.conf";
	const char *logs = NULL;
	long        from = 1, to = 1000000000L, every = 1, before_s = 300, after_s = 60;
	boot        boots[BOOTS_MAX];
	unsigned    boot_count = 0u;
	char        self[4096];
	ssize_t     n;
	uint8_t    *data = NULL;
	size_t      length = 0u;
	char        conf[4400];
	char        why[300];
	unsigned    counts[BOOTS_MAX + 1u] = { 0 };
	long        last = 0;
	int         status = 0;

	for (int i = 2; i < argc; i++) {
		const char *a = argv[i];
		int         has = i + 1 < argc;

		if (strcmp(a, "-f") == 0 && has)
			file = argv[++i];
		else if (strcmp(a, "--from") == 0 && has && number_of(argv[i + 1], 1, 1000000000L, &from))
			i++;
		else if (strcmp(a, "--to") == 0 && has && number_of(argv[i + 1], 1, 1000000000L, &to))
			i++;
		else if (strcmp(a, "--every") == 0 && has && number_of(argv[i + 1], 1, 1000000000L, &every))
			i++;
		else if (strcmp(a, "--before") == 0 && has && number_of(argv[i + 1], 1, 86400, &before_s))
			i++;
		else if (strcmp(a, "--after") == 0 && has && number_of(argv[i + 1], 1, 86400, &after_s))
			i++;
		else if (strcmp(a, "--logs") == 0 && has)
			logs = argv[++i];
		else if (strcmp(a, "--boots") == 0 && i + 2 < argc && boot_count < BOOTS_MAX) {
			if (regcomp(&boots[boot_count].pattern, argv[i + 2], REG_EXTENDED | REG_NOSUB) != 0) {
				fprintf(stderr, "hull cuts: --boots %s: the pattern %s is not an extended regular expression\n",
				        argv[i + 1], argv[i + 2]);
				return 2;
			}
			boots[boot_count++].name = argv[i + 1];
			i += 2;
		} else {
			fprintf(stderr, "hull cuts: %s: usage: hull cuts [-f FILE] --boots NAME PATTERN... [--from N] "
			        "[--to N] [--every N] [--before SECONDS] [--after SECONDS] [--logs DIR]\n", a);
			return 2;
		}
	}
	if (boot_count == 0u) {
		fprintf(stderr, "hull cuts: what a board boots is told by --boots NAME PATTERN, its output's after "
		        "the cut, at least one\n");
		return 2;
	}
	if ((n = readlink("/proc/self/exe", self, sizeof self - 1u)) <= 0) {
		fprintf(stderr, "hull cuts: hull's own path cannot be read: %s\n", strerror(errno));
		return 125;
	}
	self[n] = '\0';
	if ((data = hull_cuts_read(file, &length, why, sizeof why)) == NULL) {
		fprintf(stderr, "hull cuts: %s\n", why);
		return 125;
	}
	if (logs != NULL && mkdir(logs, 0777) != 0 && errno != EEXIST) {
		fprintf(stderr, "hull cuts: %s: %s\n", logs, strerror(errno));
		free(data);
		return 125;
	}
	{
		const char *slash = strrchr(file, '/');

		snprintf(conf, sizeof conf, "%.*s.%s.cut-%ld.conf", slash != NULL ? (int)(slash - file + 1) : 0, file,
		         slash != NULL ? slash + 1 : file, (long)getpid());
	}
	{
		struct sigaction stop;

		/* Not restarted: a wait in poll() ends, and the run is stopped. */
		memset(&stop, 0, sizeof stop);
		stop.sa_handler = note_stop;
		sigaction(SIGTERM, &stop, NULL);
		sigaction(SIGINT, &stop, NULL);
		sigaction(SIGHUP, &stop, NULL);
	}
	for (long cut_at = from; cut_at <= to; cut_at += every) {
		char *text = hull_cuts_spec_with(data, length, "power_cut", cut_at, why, sizeof why);
		char  booted[200];
		FILE *out;
		FILE *log = NULL;
		int   got;

		if (text == NULL) {
			fprintf(stderr, "hull cuts: %s: %s\n", file, why);
			status = 125;
			break;
		}
		if ((out = fopen(conf, "wxe")) == NULL || fputs(text, out) < 0 || fclose(out) != 0) {
			fprintf(stderr, "hull cuts: %s could not be written: %s\n", conf, strerror(errno));
			free(text);
			status = 125;
			break;
		}
		free(text);
		if (logs != NULL) {
			char path[4400];

			snprintf(path, sizeof path, "%s/cut-%ld.log", logs, cut_at);
			log = fopen(path, "we");
		}
		got = one_run(self, conf, boots, boot_count, before_s, after_s, log, booted, sizeof booted);
		if (log != NULL)
			fclose(log);
		unlink(conf);
		if (got == -3 || stop_signal != 0) {
			fprintf(stderr, "hull cuts: stopped by signal %d at cut %ld, its run stopped\n", (int)stop_signal,
			        cut_at);
			status = 128 + (int)stop_signal;
			break;
		}
		if (got == -2) {
			fprintf(stderr, "hull cuts: cut %ld: the run ended by itself, %s, before its power was cut: %s\n",
			        cut_at, booted, logs != NULL ? "its output is in --logs" : "--logs keeps its output");
			status = 125;
			break;
		}
		if (got < 0) {
			fprintf(stderr, "hull cuts: the run of %s could not be started: %s\n", conf, strerror(errno));
			status = 125;
			break;
		}
		if (got == 0) {
			/* Every cut from 1 to here was made, one by one: the count is
			 * known exactly. */
			if (from == 1 && every == 1)
				printf("cut %ld: no such operation within %ld s: the board had %ld\n", cut_at, before_s, cut_at - 1);
			else
				printf("cut %ld: no such operation within %ld s: the board had fewer\n", cut_at, before_s);
			break;
		}
		last = cut_at;
		{
			unsigned which = boot_count;

			for (unsigned i = 0u; i < boot_count; i++)
				if (strcmp(booted, boots[i].name) == 0)
					which = i;
			counts[which]++;
			if (which == boot_count)
				status = 1;
		}
		printf("cut %ld: %s\n", cut_at, booted);
		fflush(stdout);
	}
	free(data);
	if (last > 0) {
		printf("hull cuts: %ld to %ld:", from, last);
		for (unsigned i = 0u; i < boot_count; i++)
			printf(" %s %u,", boots[i].name, counts[i]);
		printf(" nothing %u\n", counts[boot_count]);
	}
	for (unsigned i = 0u; i < boot_count; i++)
		regfree(&boots[i].pattern);
	return status;
}
