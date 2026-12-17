/* runs.c -- each machine run's record; see runs.h. */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "access.h"
#include "runs.h"

#define KEPT        500u
#define FILE_MOST   (8 << 20)      /* what is read of the file, from its end */
#define COMMAND_MOST 4096u         /* bytes of a command or of labels kept */
#define MESSAGE_MOST 900000u       /* of the mebibyte a message may be */

typedef struct run {
	long long number;              /* 0: an empty place */
	char      id[64];
	char      engine[32];
	char      class_name[8];
	uint8_t  *command;             /* (command W ...) and (labels ...), canonical, */
	uint32_t  command_length;      /* or NULL */
	uint8_t  *labels;
	uint32_t  labels_length;
	long      asker;               /* the pid that asked, or 0 */
	long long started, ended;      /* seconds since 1970; 0: it runs */
	int       code, signal;
	long long cpu, memory, peak;   /* microseconds, bytes now, bytes at most; 0 unmeasured */
	long long disk, disk_of;       /* bytes of its scratch at most, and its size; 0 none */
	long long looked;              /* when that was, seconds since 1970 */
	const char *pool;              /* whose line it waits in, or NULL: hull_runs_waiting() */
	char      why[40];
} run;

static run       runs[KEPT];       /* a ring: a run's place is its number's */
static long long last_run;
static char      runs_path[4300];

static run *place(long long number)
{
	return &runs[number % (long long)KEPT];
}

static run *next_run(void)
{
	run *r = place(++last_run);

	free(r->command);
	free(r->labels);
	memset(r, 0, sizeof *r);
	r->number = last_run;
	return r;
}

/* The entry `key` of `list` as its bytes, NULL where there is none or it
 * is longer than is kept. */
static uint8_t *entry_bytes(const hull_sexpr_doc *doc, const hull_sexpr_form *list, const char *key,
                            uint32_t *length)
{
	hull_sexpr_form entry;
	uint8_t        *copy;

	if (!hull_access_find(doc, list, key, &entry) || entry.extent > COMMAND_MOST ||
	    (copy = malloc(entry.extent)) == NULL)
		return NULL;
	memcpy(copy, doc->data + entry.offset, entry.extent);
	*length = entry.extent;
	return copy;
}

static void add_number(hull_msg *m, const char *before, long long n)
{
	hull_msg_raw(m, before);
	hull_msg_number(m, n);
	hull_msg_raw(m, ")");
}

static void add_word(hull_msg *m, const char *before, const char *text)
{
	hull_msg_raw(m, before);
	hull_msg_text(m, text);
	hull_msg_raw(m, ")");
}

/* In the keys' order, what is not known yet left out. */
static void write_run(hull_msg *m, const run *r)
{
	hull_msg_raw(m, "(3:run");
	add_number(m, "(5:asker", r->asker);
	add_word(m, "(5:class", r->class_name);
	if (r->ended != 0)
		add_number(m, "(4:code", r->code);
	if (r->command != NULL)
		hull_msg_bytes(m, r->command, r->command_length);
	if (r->cpu != 0)
		add_number(m, "(3:cpu", r->cpu);
	if (r->disk_of != 0) {
		add_number(m, "(4:disk", r->disk);
		add_number(m, "(7:disk_of", r->disk_of);
	}
	if (r->ended != 0)
		add_number(m, "(5:ended", r->ended);
	add_word(m, "(6:engine", r->engine);
	add_word(m, "(2:id", r->id);
	if (r->labels != NULL)
		hull_msg_bytes(m, r->labels, r->labels_length);
	if (r->memory != 0 && r->ended == 0)
		add_number(m, "(6:memory", r->memory);
	add_number(m, "(6:number", r->number);
	if (r->peak != 0)
		add_number(m, "(4:peak", r->peak);
	if (r->pool != NULL)
		add_word(m, "(4:pool", r->pool);
	if (r->ended != 0)
		add_number(m, "(6:signal", r->signal);
	add_number(m, "(7:started", r->started);
	if (r->ended != 0)
		add_word(m, "(3:why", r->why);
	hull_msg_raw(m, ")");
}

/* A record as write_run() wrote it, read into a place of its own. */
static void read_run(const uint8_t *data, size_t length)
{
	hull_sexpr_doc  doc;
	hull_sexpr_form list;
	run            *r;
	char           *text;

	if (hull_sexpr_open(&doc, data, length, HULL_SEXPR_CANONICAL, NULL) != HULL_SEXPR_OK ||
	    !hull_sexpr_first(&doc, &list) || (text = hull_access_value(&doc, &list, "id")) == NULL)
		return;
	r = next_run();
	snprintf(r->id, sizeof r->id, "%s", text);
	free(text);
	if ((text = hull_access_value(&doc, &list, "engine")) != NULL)
		snprintf(r->engine, sizeof r->engine, "%s", text);
	free(text);
	if ((text = hull_access_value(&doc, &list, "class")) != NULL)
		snprintf(r->class_name, sizeof r->class_name, "%s", text);
	free(text);
	if ((text = hull_access_value(&doc, &list, "why")) != NULL)
		snprintf(r->why, sizeof r->why, "%s", text);
	free(text);
	{
		static const char *const keys[] = { "asker", "started", "ended", "code", "signal", "cpu", "peak",
		                                    "disk", "disk_of" };
		long long                values[9] = { 0 };

		for (unsigned i = 0u; i < 9u; i++) {
			text = hull_access_value(&doc, &list, keys[i]);
			values[i] = text != NULL ? strtoll(text, NULL, 10) : 0;
			free(text);
		}
		r->asker   = (long)values[0];
		r->started = values[1];
		r->ended   = values[2];
		r->code    = (int)values[3];
		r->signal  = (int)values[4];
		r->cpu     = values[5];
		r->peak    = values[6];
		r->disk    = values[7];
		r->disk_of = values[8];
	}
	r->command = entry_bytes(&doc, &list, "command", &r->command_length);
	r->labels  = entry_bytes(&doc, &list, "labels", &r->labels_length);
}

/* One ended run to the file: its length, a space, it and a newline, in one
 * write, so that a core killed half way leaves at most a torn last one. */
static int append(int fd, const run *r)
{
	hull_msg m = { 0 };
	hull_msg line = { 0 };
	char     length[24];
	int      written;

	write_run(&m, r);
	snprintf(length, sizeof length, "%u ", (unsigned)m.length);
	hull_msg_raw(&line, length);
	hull_msg_bytes(&line, m.data, m.length);
	hull_msg_raw(&line, "\n");
	written = !m.failed && !line.failed && write(fd, line.data, line.length) == (ssize_t)line.length;
	hull_msg_free(&m);
	hull_msg_free(&line);
	return written;
}

void hull_runs_open(const char *dir)
{
	char     fresh[4400];
	uint8_t *data;
	off_t    size;
	ssize_t  got;
	size_t   at = 0u;
	int      fd;

	snprintf(runs_path, sizeof runs_path, "%s/runs", dir);
	if ((fd = open(runs_path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW)) < 0)
		return;
	size = lseek(fd, 0, SEEK_END);
	if (size <= 0 || size > FILE_MOST || (data = malloc((size_t)size + 1u)) == NULL) {
		/* Larger than a core ever leaves it: not one of its. */
		if (size > FILE_MOST)
			fprintf(stderr, "hull core %ld: %s is not read, %lld bytes; runs are recorded anew\n",
			        (long)getpid(), runs_path, (long long)size);
		close(fd);
		if (size > FILE_MOST)
			unlink(runs_path);
		return;
	}
	got = pread(fd, data, (size_t)size, 0);
	close(fd);
	data[got > 0 ? got : 0] = '\0';
	while (got > 0 && at < (size_t)got) {
		char              *end;
		unsigned long long length = strtoull((const char *)data + at, &end, 10);
		size_t             from = (size_t)((const uint8_t *)end - data) + 1u;

		if (*end != ' ' || length == 0ull || length > (size_t)got - at || from + length >= (size_t)got ||
		    data[from + length] != '\n')
			break;
		read_run(data + from, (size_t)length);
		at = from + (size_t)length + 1u;
	}
	free(data);
	/* Written again with what is kept, so that it does not grow for ever:
	 * the old file whole until the new one is. */
	snprintf(fresh, sizeof fresh, "%s.new", runs_path);
	if ((fd = open(fresh, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600)) < 0)
		return;
	{
		long long first = last_run > (long long)KEPT ? last_run - (long long)KEPT + 1 : 1;
		int       whole = 1;

		for (long long n = first; n <= last_run && whole; n++)
			whole = append(fd, place(n));
		close(fd);
		if (!whole || rename(fresh, runs_path) != 0)
			unlink(fresh);
	}
}

long long hull_runs_begin(const char *id, const char *engine, const char *class_name,
                          const hull_sexpr_doc *plan, const hull_sexpr_form *machine, long asker)
{
	run *r = next_run();

	snprintf(r->id, sizeof r->id, "%s", id);
	snprintf(r->engine, sizeof r->engine, "%s", engine);
	snprintf(r->class_name, sizeof r->class_name, "%s", class_name);
	r->asker   = asker;
	r->started = (long long)time(NULL);
	if (plan != NULL) {
		r->command = entry_bytes(plan, machine, "command", &r->command_length);
		r->labels  = entry_bytes(plan, machine, "labels", &r->labels_length);
	}
	return r->number;
}

void hull_runs_usage(long long number, long long cpu, long long memory, long long disk, long long disk_of)
{
	run *r = place(number);

	if (number <= 0 || r->number != number)
		return;
	r->cpu    = cpu;
	r->memory = memory;
	r->looked = (long long)time(NULL);
	if (memory > r->peak)
		r->peak = memory;
	if (disk > r->disk)
		r->disk = disk;
	r->disk_of = disk_of;
}

void hull_runs_waiting(hull_msg *m, const char *id, const char *pool, const hull_sexpr_doc *plan,
                       const hull_sexpr_form *machine, long asker, long long since)
{
	run r = { .asker = asker, .started = since, .pool = pool };

	snprintf(r.id, sizeof r.id, "%s", id);
	r.command = entry_bytes(plan, machine, "command", &r.command_length);
	r.labels  = entry_bytes(plan, machine, "labels", &r.labels_length);
	write_run(m, &r);
	free(r.command);
	free(r.labels);
}

void hull_runs_end(long long number, int code, int signal, const char *why)
{
	run *r = place(number);
	int  fd;

	/* Five hundred more have begun since: its place is another's. */
	if (number <= 0 || r->number != number)
		return;
	r->ended  = (long long)time(NULL);
	r->code   = code;
	r->signal = signal;
	/* Its CPU as last seen is what it took only where that was near its
	 * end: a short run's would be a figure of its first second. */
	if ((r->ended - r->looked) * 10 > r->ended - r->started)
		r->cpu = 0;
	snprintf(r->why, sizeof r->why, "%s", why);
	if (runs_path[0] == '\0')
		return;
	fd = open(runs_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0 || !append(fd, r))
		fprintf(stderr, "hull core %ld: the run of %s is not recorded in %s: %s\n", (long)getpid(),
		        r->id, runs_path, strerror(errno));
	if (fd >= 0)
		close(fd);
}

void hull_runs_write(hull_msg *m)
{
	for (long long n = last_run; n > 0 && n > last_run - (long long)KEPT && m->length < MESSAGE_MOST; n--)
		write_run(m, place(n));
}
