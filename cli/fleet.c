/*
 * fleet.c -- `hull fleet`: many units of one board, each its own chance,
 * and how many end unable to boot: the field figure.
 *
 * A board whose supply dips at random, `(supply (dip_every "30s")
 * (runaway_percent 5))`, or whose flash fails by chance, is one unit of a
 * product; whether its firmware survives is a fraction of a fleet, not a
 * yes or no (the holder: a couple of battery PIC16Fs in a hundred
 * eventually need reflashing). So FILE's board is run --units times, each
 * with `(seed S)` in its (tuning (pc ...)) -- S from --first on, so a unit
 * that died is made again by its seed -- for a life of --for seconds, and
 * then its supply is cycled, `hull exec NAME -- supply cycle`, as a battery
 * changed: a dip that ran its flash away without resetting it leaves damage
 * that shows only at the next power-on. A unit up again within --after --
 * a line matching --alive after the reset (an ESP32's ROM's `rst:` by
 * default, --reset) -- is alive; one that is not is dead, bricked in the
 * field. Its resets and its flash's runaways in its life are counted too.
 *
 * Each run is hull's own `run` of a spec written beside FILE, as
 * hull cuts writes its own (cuts.c), and ended by SIGTERM.
 */

#define _GNU_SOURCE
#include "fleet.h"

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

#include "cuts.h"

typedef enum unit_end { UNIT_ALIVE, UNIT_DEAD } unit_end;

typedef struct unit {
	unsigned  resets;            /* in its life, before the cycle */
	unsigned  dips_run_away;     /* dips that ran its flash away */
	int       answered;          /* --alive seen since the last reset */
	int       cycled;            /* its supply cycled: the verdict's phase */
	long long up_ms;             /* after the cycle, how long until it was up */
	unit_end  end;
} unit;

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

/* One line of a unit's output read for a reset, a boot, or its flash
 * running away (hw/core/flash_fault.c's words). */
static void read_line(unit *u, const char *line, const regex_t *reset, const regex_t *alive)
{
	if (regexec(reset, line, 0, NULL, 0) == 0) {
		if (!u->cycled)
			u->resets++;
		u->answered = 0;
	} else if (regexec(alive, line, 0, NULL, 0) == 0) {
		u->answered = 1;
	} else if (strstr(line, "the flash runs away") != NULL) {
		u->dips_run_away++;
	}
}

/* A unit's output read until `until_ms`, or until it is up again once
 * cycled: 1, or 0 where the run ended by itself. */
/* A signal to stop, SIGTERM, SIGINT or SIGHUP, its number: the unit under
 * way is stopped as any other, by SIGTERM, so its machine stops, and its
 * spec is removed, rather than both left behind (hull-gui's Stop). */
static volatile sig_atomic_t stop_signal;

static void note_stop(int sig)
{
	stop_signal = sig;
}

static int read_until(int fd, long long until_ms, char *line, size_t cap, size_t *used, FILE *log, unit *u,
                      const regex_t *reset, const regex_t *alive)
{
	for (;;) {
		long long     left = until_ms - now_ms();
		struct pollfd p = { fd, POLLIN, 0 };
		ssize_t       got;

		if (stop_signal != 0)
			return 2;
		if (left <= 0 || (u->cycled && u->answered))
			return 1;
		if (poll(&p, 1, (int)left) <= 0)
			continue;
		if ((got = read(fd, line + *used, cap - 1u - *used)) <= 0)
			return 0;
		if (log != NULL)
			fwrite(line + *used, 1u, (size_t)got, log);
		*used += hull_cuts_text(line + *used, (size_t)got);
		for (char *nl; (nl = strchr(line, '\n')) != NULL || *used == cap - 1u;) {
			size_t taken = nl != NULL ? (size_t)(nl - line) + 1u : *used;

			if (nl != NULL)
				*nl = '\0';
			read_line(u, line, reset, alive);
			memmove(line, line + taken, *used - taken);
			*used -= taken;
			line[*used] = '\0';
		}
	}
}

/* `hull exec NAME -- supply cycle`, bounded: 1 where it was done. */
static int cycle(const char *self, const char *name)
{
	pid_t     child = fork();
	long long give_up = now_ms() + 30000;
	int       status;

	if (child < 0)
		return 0;
	if (child == 0) {
		int null = open("/dev/null", O_RDWR | O_CLOEXEC);

		if (null >= 0) {
			dup2(null, 0);
			dup2(null, 1);
			dup2(null, 2);
		}
		execl(self, "hull", "exec", name, "--", "supply", "cycle", (char *)NULL);
		_exit(127);
	}
	for (;;) {
		pid_t done = waitpid(child, &status, WNOHANG);

		if (done == child)
			return WIFEXITED(status) && WEXITSTATUS(status) == 0;
		if (done < 0 && errno != EINTR)
			return 0;
		if (now_ms() >= give_up) {
			kill(child, SIGKILL);
			waitpid(child, NULL, 0);
			return 0;
		}
		usleep(50000);
	}
}

/* One unit, CONF, named NAME: its life of `for_s` seconds, then its supply
 * cycled and `after_s` for it to be up again. 0 with `u` filled, -1 where
 * it could not be run, -2 where it ended by itself, -3 where it could not
 * be cycled, -4 where a signal stopped it; what happened in `why`. */
static int one_unit(const char *self, const char *conf, const char *name, const regex_t *reset,
                    const regex_t *alive, long for_s, long after_s, FILE *log, unit *u, char *why, size_t cap)
{
	int       pipe_fds[2];
	pid_t     child;
	char      line[4096];
	size_t    used = 0u;
	long long cycled_at;
	int       result = 0;
	int       status;

	memset(u, 0, sizeof *u);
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
	switch (read_until(pipe_fds[0], now_ms() + for_s * 1000, line, sizeof line, &used, log, u, reset, alive)) {
	case 0:
		result = -2;
		break;
	case 2:
		result = -4;
		break;
	default:
		result = 1;
		break;
	}
	/* Ended, or stopped: nothing to cycle. */
	if (result == 1 && !cycle(self, name)) {
		snprintf(why, cap, "`hull exec %s -- supply cycle` failed", name);
		result = -3;
	} else if (result == 1) {
		int after;

		u->cycled = 1;
		u->answered = 0;
		cycled_at = now_ms();
		result = 0;
		after = read_until(pipe_fds[0], cycled_at + after_s * 1000, line, sizeof line, &used, log, u, reset, alive);
		if (after == 0)
			result = -2;
		else if (after == 2)
			result = -4;
		u->up_ms = now_ms() - cycled_at;
		u->end = u->answered ? UNIT_ALIVE : UNIT_DEAD;
	}
	kill(child, SIGTERM);
	/* Read on until the run has stopped its machine, so it never blocks on
	 * a full pipe; bounded. */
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
	if (result == -2)
		snprintf(why, cap, "%s %d", WIFEXITED(status) ? "status" : "signal",
		         WIFEXITED(status) ? WEXITSTATUS(status) : WIFSIGNALED(status) ? WTERMSIG(status) : -1);
	return result;
}

int hull_fleet(int argc, char **argv)
{
	const char *file = "hull.conf";
	const char *logs = NULL;
	const char *reset_text = "rst:";
	const char *alive_text = NULL;
	long        units = 0, first = 1, for_s = 0, after_s = 60;
	regex_t     reset, alive;
	char        self[4096];
	ssize_t     n;
	uint8_t    *data;
	size_t      length;
	char        conf[4400];
	char        why[300];
	unsigned    counts[2] = { 0 };
	unsigned    total_resets = 0u;
	unsigned    total_run_away = 0u;
	long        done = 0;
	int         status = 0;

	for (int i = 2; i < argc; i++) {
		const char *a = argv[i];
		int         has = i + 1 < argc;

		if (strcmp(a, "-f") == 0 && has)
			file = argv[++i];
		else if (strcmp(a, "--units") == 0 && has && number_of(argv[i + 1], 1, 100000, &units))
			i++;
		else if (strcmp(a, "--first") == 0 && has && number_of(argv[i + 1], 1, 4000000000L, &first))
			i++;
		else if (strcmp(a, "--for") == 0 && has && number_of(argv[i + 1], 1, 86400 * 30, &for_s))
			i++;
		else if (strcmp(a, "--after") == 0 && has && number_of(argv[i + 1], 1, 86400, &after_s))
			i++;
		else if (strcmp(a, "--alive") == 0 && has)
			alive_text = argv[++i];
		else if (strcmp(a, "--reset") == 0 && has)
			reset_text = argv[++i];
		else if (strcmp(a, "--logs") == 0 && has)
			logs = argv[++i];
		else {
			fprintf(stderr, "hull fleet: %s: usage: hull fleet [-f FILE] --units N --for SECONDS --alive PATTERN "
			        "[--reset PATTERN] [--first SEED] [--after SECONDS] [--logs DIR]\n", a);
			return 2;
		}
	}
	if (units == 0 || for_s == 0 || alive_text == NULL) {
		fprintf(stderr, "hull fleet: --units N, --for SECONDS and --alive PATTERN are needed: how many units, "
		        "how long each runs, and what its firmware prints once it is up\n");
		return 2;
	}
	if (regcomp(&reset, reset_text, REG_EXTENDED | REG_NOSUB) != 0) {
		fprintf(stderr, "hull fleet: --reset %s is not an extended regular expression\n", reset_text);
		return 2;
	}
	if (regcomp(&alive, alive_text, REG_EXTENDED | REG_NOSUB) != 0) {
		regfree(&reset);
		fprintf(stderr, "hull fleet: --alive %s is not an extended regular expression\n", alive_text);
		return 2;
	}
	if ((n = readlink("/proc/self/exe", self, sizeof self - 1u)) <= 0 ||
	    (data = hull_cuts_read(file, &length, why, sizeof why)) == NULL) {
		fprintf(stderr, "hull fleet: %s\n", n <= 0 ? "hull's own path cannot be read" : why);
		regfree(&reset);
		regfree(&alive);
		return 125;
	}
	self[n] = '\0';
	if (logs != NULL && mkdir(logs, 0777) != 0 && errno != EEXIST) {
		fprintf(stderr, "hull fleet: %s: %s\n", logs, strerror(errno));
		free(data);
		regfree(&reset);
		regfree(&alive);
		return 125;
	}
	{
		const char *slash = strrchr(file, '/');

		snprintf(conf, sizeof conf, "%.*s.%s.unit-%ld.conf", slash != NULL ? (int)(slash - file + 1) : 0, file,
		         slash != NULL ? slash + 1 : file, (long)getpid());
	}
	{
		struct sigaction stop;

		/* Not restarted: a wait in poll() ends, and the unit is stopped. */
		memset(&stop, 0, sizeof stop);
		stop.sa_handler = note_stop;
		sigaction(SIGTERM, &stop, NULL);
		sigaction(SIGINT, &stop, NULL);
		sigaction(SIGHUP, &stop, NULL);
	}
	for (long seed = first; seed < first + units; seed++) {
		char *seeded = hull_cuts_spec_with(data, length, "seed", seed, why, sizeof why);
		char *text = NULL;
		char  name[64];
		FILE *out;
		FILE *log = NULL;
		unit  u;
		int   got;

		/* Its own name, which `supply cycle` reaches it by. */
		snprintf(name, sizeof name, "fleet-%ld-%ld", (long)getpid(), seed);
		if (seeded != NULL)
			text = hull_cuts_spec_named(seeded, name, why, sizeof why);
		free(seeded);
		if (text == NULL) {
			fprintf(stderr, "hull fleet: %s: %s\n", file, why);
			status = 125;
			break;
		}
		if ((out = fopen(conf, "wxe")) == NULL || fputs(text, out) < 0 || fclose(out) != 0) {
			fprintf(stderr, "hull fleet: %s could not be written: %s\n", conf, strerror(errno));
			free(text);
			status = 125;
			break;
		}
		free(text);
		if (logs != NULL) {
			char path[4400];

			snprintf(path, sizeof path, "%s/unit-%ld.log", logs, seed);
			log = fopen(path, "we");
		}
		got = one_unit(self, conf, name, &reset, &alive, for_s, after_s, log, &u, why, sizeof why);
		if (log != NULL)
			fclose(log);
		unlink(conf);
		if (got == -4 || stop_signal != 0) {
			fprintf(stderr, "hull fleet: stopped by signal %d at unit %ld, its run stopped\n", (int)stop_signal,
			        seed);
			status = 128 + (int)stop_signal;
			break;
		}
		if (got == -2) {
			fprintf(stderr, "hull fleet: unit %ld: the run ended by itself, %s, before its %ld s: %s\n", seed,
			        why, for_s, logs != NULL ? "its output is in --logs" : "--logs keeps its output");
			status = 125;
			break;
		}
		if (got == -3) {
			fprintf(stderr, "hull fleet: unit %ld: %s\n", seed, why);
			status = 125;
			break;
		}
		if (got < 0) {
			fprintf(stderr, "hull fleet: the run of %s could not be started: %s\n", conf, strerror(errno));
			status = 125;
			break;
		}
		done++;
		counts[u.end]++;
		total_resets += u.resets;
		total_run_away += u.dips_run_away;
		if (u.end == UNIT_ALIVE)
			printf("unit %ld: alive, up %.1f s after its supply cycled; %u resets, its flash run away %u times\n",
			       seed, (double)u.up_ms / 1000.0, u.resets, u.dips_run_away);
		else
			printf("unit %ld: dead, not up %ld s after its supply cycled; %u resets, its flash run away %u "
			       "times: (seed %ld) makes it again\n", seed, after_s, u.resets, u.dips_run_away, seed);
		fflush(stdout);
	}
	free(data);
	regfree(&reset);
	regfree(&alive);
	if (done > 0)
		printf("hull fleet: %u of %ld units dead after %ld s each and a power cycle; %u resets, %u runaways in "
		       "all\n", counts[UNIT_DEAD], done, for_s, total_resets, total_run_away);
	if (status == 0 && counts[UNIT_DEAD] > 0)
		status = 1;
	return status;
}
