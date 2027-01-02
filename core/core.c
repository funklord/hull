/*
 * core.c -- the per-user core (project.md section 4.10).
 *
 * One process per user, holding the engines and every machine they run,
 * reached by frontends on $XDG_RUNTIME_DIR/hull/core.sock. One thread
 * runs everything that touches the machine table: a poll() over the
 * socket, the clients and a wake pipe. What engines report from their own
 * threads -- output, an exit, a state -- is queued and the wake pipe
 * written, so the table has one writer.
 *
 * Each machine gets a hull_core of its own to hand its engine, because
 * on_data says which core it is for and not which machine: the core
 * pointer is how an event finds its machine.
 *
 * A stop is carried out on a thread of its own, since an engine's stop()
 * blocks for up to its timeout and the loop must go on serving.
 *
 * Nothing the loop does waits on a frontend. What is sent to one is
 * queued, and written as its socket takes it; a machine's output is not
 * queued at all, but read from the machine's log by each follower at the
 * pace its socket drains, so one that falls behind holds back neither
 * the core nor the machine. It loses only what leaves the log before it
 * is read, and is told how much.
 *
 * Nobody is left to stop the core: it exits once it has had no client
 * and no running machine for HULL_CORE_IDLE seconds, 30 unless the
 * environment says otherwise.
 */

#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <pwd.h>
#include <time.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <linux/magic.h>

#include "access.h"
#include "hw.h"
#include "builtin.h"
#include "core.h"
#include "registry.h"
#include "rootmode.h"
#include "places.h"
#include "segment.h"
#include "cgroup.h"
#include "line.h"
#include "output_log.h"
#include "runs.h"
#include "groups.h"
#include "wire.h"

/* The version this core was built as, with its executable, so a frontend
 * of another build can see the skew: the core runs the engine, and a core
 * left from an older build serves its old engine to a newer frontend. No
 * commit goes into the program (`git log -- VERSION` names it). */
#ifndef HULL_VERSION
#define HULL_VERSION "unknown"
#endif

/* More than any line can fill: each request waiting in line is a client, and
 * the word that frees what they wait for has to be able to get in. At 32,
 * under MAX_WAITING's 64, a full line turned a holder's release away at the
 * door, so nothing could ever come back. */
#define SAMPLE_MS        10000LL /* between looks at what a machine uses (sample_usage) */
#define MAX_CLIENTS      256u
#define MAX_MACHINES     512u   /* the user's, every file's together */
#define MAX_ATTACHED     16u
#define MAX_STOPS        16u
#define MAX_EXECS        64u
#define LOG_LIMIT        (1u << 20)
#define DATA_CHUNK       65536u
#define INPUT_WINDOW     65536u  /* an exec's stdin the core holds, at most */
#define OUTPUT_WINDOW    65536u  /* an exec's output a frontend has unasked */
#define RUN_WINDOW       262144u /* a machine's output its own run has not been sent */
#define FEED_LOW         65536u  /* a follower is fed while less than this waits */
#define FLUSH_TURN       262144u /* written to one frontend in a turn of the loop, about */
#define OUTBOX_LIMIT     (8u << 20)  /* answers a frontend leaves unread, at most */
#define FOLLOW_ON        UINT64_MAX

/* --- the table ----------------------------------------------------------- */

typedef struct client {
	int        used;
	hull_wire  wire;
	int        dead;  /* a send failed: closed at the end of this turn */
	char       holder[64];  /* a broker's: who it speaks for, the peer's account or its --as */
	int        owner;       /* a broker's: the peer is the account it runs as */
	pid_t      pid;         /* the peer's, as it connected */
	int        spoke;       /* a broker's: it has said something, so is past identifying */
	int        closing;     /* a broker's: gone once what it was told has been written */
	long long  since;       /* a broker's: when it connected */

	/* Framed messages not yet written; the socket does not block, and
	 * poll() says when it takes more. */
	uint8_t   *out;
	size_t     out_length;
	size_t     out_cap;
	size_t     out_sent;
} client;

/* Someone reading a machine's output, by where it is in the log: offsets
 * count every byte the machine has written. `until` ends a `logs` that
 * does not follow; FOLLOW_ON follows to the exit. */
typedef struct follower {
	client   *client;
	uint32_t  ch;
	hull_log_place place;
	uint64_t  until;
	int       holds;  /* the run that started the machine: it holds it back */
} follower;

typedef struct slot slot;

struct hull_core {
	slot     *slot;
	unsigned  generation;  /* the slot's, when this machine was made */
};

struct slot {
	int              stop_ms;     /* a stop's grace where the caller names none */
	long long        ends_at;     /* (time_limit ...): when it is stopped, 0 never */
	int              timed_out;   /* it was: its exit is 124 */
	long long        run;         /* its record (runs.h) */
	long long        sampled;     /* when its usage was last looked at, and what that took */
	long long        sample_cost;
	unsigned         used_mib;    /* its memory then, as host_spare() counts it */
	const char      *stopped_by;  /* why it was told to stop, or NULL */
	unsigned         stops_live;  /* stop threads holding its handle, under stop_lock */
	int                used;
	unsigned           generation;  /* counts the machines this slot has held */
	char               id[64];
	char               address[16]; /* section 8.1's, from the id */
	unsigned           plan_segments; /* the plan's (segments ...): an air's NIC is the next */
	const hull_engine *engine;
	char               class_name[8];
	char               arch[16];       /* the plan's (arch ...), or "" for the host's */
	char               pool[64];       /* the plan's (pool ...), or "" for none (4.12) */
	char               lease[24];      /* the lease it runs under, or "" */
	char               member[64];     /* the pool's entry it holds, or "" for an unnamed slot */
	int                lease_ended;    /* its lease ended under it: status 79, section 4.12 */
	unsigned           memory_mib;     /* what its plan declares, against its pool's budget */
	unsigned           cpus;
	char               broker_lease[24];  /* the broker's lease it is under, or "" */
	long long          broker_end;     /* when that lease ends, monotonic ms, or 0 */
	hull_core          core;
	hull_machine      *handle;
	char               state[16];
	int                keep;        /* (on_disconnect keep) */
	int                kept;        /* hull/machines/ID is written for it */
	int                secrets;     /* hull/secrets/ID is written for it */
	int                ssh;         /* hull/ssh/ID is written for it, (ssh true) */
	client            *owner;       /* the frontend that ran it */
	int                paused;      /* hull pause, and no unpause since */
	char               root_hash[72];  /* root mode's, granted by hull-root; "" for none */
	/* The plan's (impair ...): each segment's link, given its port
	 * as the machine joins it. */
	struct {
		char            segment[64];
		int             given[2];
		hull_impairment way[2];
		int             tampered[2];
		hull_tamper     fault[2];
	}                  links[8];
	unsigned           link_count;
	/* The plan's (names ...): hull's address for it on each segment it
	 * addresses, so that the switch can refuse another file's machine
	 * drawing the same (Appendix D). */
	struct {
		char     segment[64];
		uint32_t address;
		unsigned prefix;          /* 0 where the segment has IPv6 alone */
		uint8_t  address6[16];
		unsigned prefix6;         /* 0 where it has no IPv6 network */
		int      advertise;       /* hull advertises the IPv6 network there */
		unsigned every;           /* and unasked every this many seconds; 0, only asked */
		unsigned lifetime;        /* its prefix's lifetimes, seconds; 0 for ever */
		int      gateway;         /* .1 its way out, where it has none of its own */
		hull_segment_host *hosts;   /* the plan's, every machine it names there */
		unsigned           host_count;
	}                  named[8];
	unsigned           named_count;
	/* A network out besides its segments, so that hull at .1 forwards
	 * what it does not hold to the host's resolvers: not (network none),
	 * whose machine must reach nothing beyond the segment, DNS included,
	 * but where a segment's gateway is its way out. */
	int                forwards;
	int                table_unsent; /* it has been told its air's table does not reach it */
	int                exited;
	int                code;
	int                signal;
	follower           followers[MAX_ATTACHED];
	unsigned           follower_count;
	follower           stops[MAX_STOPS];  /* answered `done` at the exit */
	unsigned           stop_count;
	/* The run that started the machine holds it back, as a pipe holds the
	 * command writing into it (section 4.10): under flow_lock, the output
	 * the machine has made and how much of it that run has been sent,
	 * and whether it still holds -- until it is gone, the machine is
	 * stopped, or the core goes. */
	uint64_t           made;
	uint64_t           hold_at;
	int                holding;
	hull_output_log    log;
};

/* A command a frontend runs in a machine, on one of its channels. The
 * engine knows it only by its stream pointer, which is what its events
 * carry; an entry lasts until the stream's exit has been seen, and the
 * queue is drained to the end before any client is served again, so a
 * pointer freed by stream_close() is never mistaken for a new one. */
typedef struct exec_entry {
	int          used;
	int          workload; /* no command: the stdin of its machine's workload, on the run's
	                          channel, whose output and end are the machine's to say */
	int          closed;  /* stream_close() done; waiting for the exit */
	int          tell;    /* closed by its machine's end: the exit is still the
	                         frontend's to hear */
	client      *client;
	uint32_t     ch;
	slot        *machine;
	hull_stream *stream;

	/* stdin. The engine's stream_write() blocks while the command does
	 * not read, so a thread of the exec's own makes it, from a ring the
	 * loop fills. The frontend sends only what it has credit for, and
	 * credit is given back as bytes reach the command, so the ring never
	 * holds more than INPUT_WINDOW. */
	size_t          credit;       /* the frontend's: the loop's alone */
	int             told_closed;  /* the frontend has heard its input closed */
	pthread_t       writer;
	pthread_mutex_t lock;         /* what follows, shared with the writer */
	pthread_cond_t  more;
	uint8_t        *input;
	size_t          head;
	size_t          queued;
	size_t          written;      /* written, and not yet given back */
	int             input_ended;  /* the frontend's eof */
	int             input_closed; /* a write failed: what comes is dropped */
	int             stopping;

	/* Its output, on B.2's credit the other way. The engine's reader
	 * waits in on_data() while the frontend has not taken what it was
	 * sent, so a frontend that falls behind holds its command back, as
	 * a pipe would, rather than stalling the core. These, and `used`
	 * and `stream`, are under flow_lock, being the reader's to read. */
	size_t          held;         /* read, and not yet credited back */
	int             output_open;  /* the reader may wait */
} exec_entry;

static client        clients[MAX_CLIENTS];
/* Bumped as each client takes its place, which a disconnect clears: an
 * answer made off the loop, gc's, reaches only the client that asked. */
static unsigned      client_generation[MAX_CLIENTS];
static slot          machines[MAX_MACHINES];
static exec_entry    execs[MAX_EXECS];
static hull_registry registry;

/* An engine's reader can report a stream's first output before exec()
 * has returned it. The loop makes one exec() at a time, so a stream no
 * entry knows is the one under way, which `adopting` is. */
static pthread_mutex_t flow_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  flow_room = PTHREAD_COND_INITIALIZER;

/* The machine `s` no longer held back by its run: woken if it waits. */
static void release_hold(slot *s)
{
	pthread_mutex_lock(&flow_lock);
	s->holding = 0;
	pthread_cond_broadcast(&flow_room);
	pthread_mutex_unlock(&flow_lock);
}
static exec_entry     *adopting;

static exec_entry *exec_of(hull_stream *stream);

/* --- events from engine threads ------------------------------------------ */

typedef enum event_kind {
	EVENT_DATA, EVENT_SAID, EVENT_EXIT, EVENT_STATE, EVENT_GC, EVENT_GC_DONE, EVENT_MAGIC
} event_kind;

typedef struct event {
	event_kind     kind;
	slot          *slot;
	unsigned       generation;
	hull_stream   *stream;  /* an exec's, or NULL for the machine's own */
	int            fd;
	int            code;
	int            signal;
	char           state[16];
	unsigned       client;     /* gc's: the client's place, its generation, */
	unsigned       client_generation;
	uint32_t       ch;         /* and the channel it asked on */
	size_t         length;
	struct event  *next;
	uint8_t        bytes[];
} event;

static pthread_mutex_t queue_lock = PTHREAD_MUTEX_INITIALIZER;
static event          *queue_head;
static event          *queue_tail;
static int             wake[2] = { -1, -1 };

static void enqueue(event *e)
{
	char byte = 0;

	pthread_mutex_lock(&queue_lock);
	if (queue_tail != NULL)
		queue_tail->next = e;
	else
		queue_head = e;
	queue_tail = e;
	pthread_mutex_unlock(&queue_lock);
	if (write(wake[1], &byte, 1u) < 0) {
		/* The pipe is full, so a wakeup is already waiting. */
	}
}

static event *new_event(event_kind kind, hull_core *core, size_t length)
{
	event *e = calloc(1u, sizeof *e + length);

	if (e != NULL) {
		e->kind       = kind;
		e->slot       = core != NULL ? core->slot : NULL;
		e->generation = core != NULL ? core->generation : 0u;
		e->length     = length;
	}
	return e;
}

static void on_data(hull_core *core, hull_stream *stream, int fd, const uint8_t *data, size_t n)
{
	event *e = new_event(EVENT_DATA, core, n);

	if (e == NULL || e->slot == NULL) {
		free(e);
		return;
	}
	if (stream != NULL) {
		exec_entry *x;

		pthread_mutex_lock(&flow_lock);
		x = exec_of(stream);
		if (x == NULL && adopting != NULL) {
			x = adopting;
			x->stream = stream;
		}
		while (x != NULL && x->output_open && x->held + n > OUTPUT_WINDOW)
			pthread_cond_wait(&flow_room, &flow_lock);
		if (x != NULL)
			x->held += n;
		pthread_mutex_unlock(&flow_lock);
	}
	/* The machine's own output waits while its run is a window behind,
	 * so a run read slowly holds the machine back as a pipe would, and is
	 * never lapped by the log: the engine's reader stops reading, and the
	 * workload blocks writing. */
	if (stream == NULL && e->generation == e->slot->generation) {
		slot *s = e->slot;

		pthread_mutex_lock(&flow_lock);
		while (s->holding && s->made + n - s->hold_at > RUN_WINDOW)
			pthread_cond_wait(&flow_room, &flow_lock);
		s->made += n;
		pthread_mutex_unlock(&flow_lock);
	}
	e->stream = stream;
	e->fd = fd;
	memcpy(e->bytes, data, n);
	enqueue(e);
}

static void on_eof(hull_core *core, hull_stream *stream, int fd)
{
	(void)core;
	(void)stream;
	(void)fd;
}

static void on_exit_status(hull_core *core, hull_machine *machine, hull_stream *stream,
                           int code, int signal)
{
	event *e = new_event(EVENT_EXIT, core, 0u);

	(void)machine;
	if (e == NULL || e->slot == NULL) {
		free(e);
		return;
	}
	e->stream = stream;
	e->code   = code;
	e->signal = signal;
	enqueue(e);
}

static void on_state(hull_core *core, hull_machine *machine, const char *state)
{
	event *e = new_event(EVENT_STATE, core, 0u);

	(void)machine;
	if (e == NULL || e->slot == NULL) {
		free(e);
		return;
	}
	snprintf(e->state, sizeof e->state, "%s", state);
	enqueue(e);
}

/* A Wake-on-LAN magic packet the switch saw, on its thread: the MAC, to
 * the loop, which owns the machine table. */
static void on_magic(const unsigned char mac[6])
{
	event *e = new_event(EVENT_MAGIC, NULL, 6u);

	if (e == NULL)
		return;
	memcpy(e->bytes, mac, 6u);
	enqueue(e);
}

/* Each machine told of it, its engine judging whether the MAC is its
 * NIC's and whether it wakes by LAN -- off, or its guest asleep, which
 * the core does not know of. */
static void magic_seen(const unsigned char mac[6])
{
	for (unsigned i = 0u; i < MAX_MACHINES; i++) {
		slot                  *s = &machines[i];
		const hull_engine_ops *ops;

		if (!s->used || s->exited || s->handle == NULL)
			continue;
		ops = s->engine->ops;
		if (ops->struct_size >= offsetof(hull_engine_ops, magic) + sizeof ops->magic &&
		    ops->magic != NULL)
			ops->magic(&s->core, s->handle, mac);
	}
}

/* An engine's word on a machine. What went wrong is told to whoever runs it
 * too, on the machine's stderr: in this log alone, a phone that never came up
 * was a run that exited 137 and said nothing (few-biz, 2027-01-02). */
static void on_log(hull_core *core, int level, const char *message)
{
	static const char who[] = "hull: ";
	size_t            length = strlen(message);
	event            *e;

	if (level >= 2)
		fprintf(stderr, "hull core: %s\n", message);
	if (level != 3 || core == NULL || core->slot == NULL ||
	    (e = new_event(EVENT_SAID, core, sizeof who - 1u + length + 1u)) == NULL)
		return;
	memcpy(e->bytes, who, sizeof who - 1u);
	memcpy(e->bytes + sizeof who - 1u, message, length);
	e->bytes[e->length - 1u] = '\n';
	enqueue(e);
}

/* The serial lines' log, the engines'. */
static void on_line_log(int level, const char *message)
{
	on_log(NULL, level, message);
}

/* The port is labelled with its machine's id, which `hull segment` names
 * it by and an impairment is asked for. */
static int on_segment(hull_core *core, const char *key, char *why, size_t cap)
{
	const slot              *s          = core->slot;
	uint32_t                 address    = 0u;
	unsigned                 prefix     = 0u;
	const uint8_t           *address6   = NULL;
	unsigned                 prefix6    = 0u;
	int                      advertise  = 0;
	unsigned                 every      = 0u;
	unsigned                 lifetime   = 0u;
	int                      gateway    = 0;
	const hull_segment_host *hosts      = NULL;
	unsigned                 host_count = 0u;
	int                      fd;

	for (unsigned i = 0u; i < s->named_count; i++) {
		if (strcmp(s->named[i].segment, key) == 0) {
			address    = s->named[i].address;
			prefix     = s->named[i].prefix;
			address6   = s->named[i].address6;
			prefix6    = s->named[i].prefix6;
			advertise  = s->named[i].advertise;
			every      = s->named[i].every;
			lifetime   = s->named[i].lifetime;
			gateway    = s->named[i].gateway;
			hosts      = s->named[i].hosts;
			host_count = s->named[i].host_count;
		}
	}
	/* .1 the way out of a machine with none of its own: one with its own
	 * keeps it, as its default route is that one's. */
	gateway = gateway && !s->forwards;
	fd = hull_segment_port_named(key, s->id, address, prefix, address6, prefix6, advertise,
	                             gateway, s->forwards || gateway, hosts, host_count, why, cap);
	if (fd >= 0 && advertise && every != 0u)
		hull_segment_advertise_every(key, every);
	if (fd >= 0 && advertise && lifetime != 0u)
		hull_segment_advertise_lifetime(key, lifetime);

	/* Before the machine runs, so that its first frame meets its link. */
	for (unsigned i = 0u; fd >= 0 && i < s->link_count; i++) {
		if (strcmp(s->links[i].segment, key) != 0)
			continue;
		for (int direction = 0; direction < 2; direction++) {
			if ((s->links[i].given[direction] &&
			     hull_segment_impair(key, s->id, direction, &s->links[i].way[direction], why,
			                         cap) != 0) ||
			    (s->links[i].tampered[direction] &&
			     hull_segment_tamper(key, s->id, direction, &s->links[i].fault[direction], why,
			                         cap) != 0)) {
				close(fd);
				return -1;
			}
		}
	}
	return fd;
}

/* A port on a serial line, the line made in the core where it is not yet. */
static int on_line(hull_core *core, const char *name, char *why, size_t cap)
{
	(void)core;
	hull_line_logger(on_line_log);
	return hull_line_port(name, why, cap);
}

/* A port on a CAN bus, made in the core where it is not yet. */
static int on_can(hull_core *core, const char *name, char *why, size_t cap)
{
	(void)core;
	hull_line_logger(on_line_log);
	return hull_can_port(name, why, cap);
}

/*
 * GNSS receivers (section 8.2): each machine's that asked for one, on the
 * serial line gnss-ID, which its engine joins as a port; the core says
 * NMEA into it once a second from where the machine stands on its air.
 * Registered from an engine's thread, said from the loop's.
 */
#define MAX_GNSS 64

static struct {
	char id[64];
	char air[80];
	char line[48];
}                      gnss[MAX_GNSS];
static unsigned        gnss_count;
static pthread_mutex_t gnss_lock = PTHREAD_MUTEX_INITIALIZER;

static int on_gnss(hull_core *core, const char *air, char *why, size_t cap)
{
	const slot *s = core->slot;
	char        name[48];
	unsigned    i;
	int         fd;

	if (strlen(s->id) > 35u) {
		snprintf(why, cap, "a machine with a GNSS receiver is named in 35 characters at most, its line being "
		         "gnss-NAME");
		return -1;
	}
	if (strlen(air) >= sizeof gnss[0].air) {
		snprintf(why, cap, "a GNSS receiver's air is named in %zu characters at most", sizeof gnss[0].air - 1u);
		return -1;
	}
	snprintf(name, sizeof name, "gnss-%.35s", s->id);
	hull_line_logger(on_line_log);
	if ((fd = hull_line_port(name, why, cap)) < 0)
		return -1;
	pthread_mutex_lock(&gnss_lock);
	for (i = 0u; i < gnss_count && strcmp(gnss[i].id, s->id) != 0; i++)
		;
	if (i == MAX_GNSS) {
		pthread_mutex_unlock(&gnss_lock);
		close(fd);
		snprintf(why, cap, "the core has %d GNSS receivers already, the most", MAX_GNSS);
		return -1;
	}
	if (i == gnss_count)
		gnss_count++;
	snprintf(gnss[i].id, sizeof gnss[i].id, "%s", s->id);
	snprintf(gnss[i].air, sizeof gnss[i].air, "%s", air);
	snprintf(gnss[i].line, sizeof gnss[i].line, "%s", name);
	pthread_mutex_unlock(&gnss_lock);
	fprintf(stderr, "hull core: %s: a GNSS receiver on air %s, its NMEA on serial line %s\n", s->id, air, name);
	return fd;
}

/* The machine's receiver gone, as it has ended. */
static void gnss_forget(const char *id)
{
	pthread_mutex_lock(&gnss_lock);
	for (unsigned i = 0u; i < gnss_count; i++)
		if (strcmp(gnss[i].id, id) == 0) {
			gnss[i] = gnss[--gnss_count];
			break;
		}
	pthread_mutex_unlock(&gnss_lock);
}

static const hull_host_ops host_ops = {
	.struct_size = sizeof (hull_host_ops),
	.on_data     = on_data,
	.on_eof      = on_eof,
	.on_exit     = on_exit_status,
	.on_state    = on_state,
	.log         = on_log,
	.segment     = on_segment,
	.line        = on_line,
	.gnss        = on_gnss,
	.can         = on_can,
};

/* --- answering ----------------------------------------------------------- */

/* Queue `m` for `c`. A frontend that leaves OUTBOX_LIMIT of its answers
 * unread is dropped: what is bounded otherwise -- an exec's output by its
 * credit, a machine's by its log -- cannot fill it. */
static void send_to(client *c, hull_msg *m)
{
	size_t   need = (size_t)m->length + HULL_AGENT_LENGTH_SIZE;
	uint32_t wrote = 0u;

	if (!c->used || c->dead) {
		hull_msg_free(m);
		return;
	}
	if (m->failed || m->data == NULL || c->out_length - c->out_sent + need > OUTBOX_LIMIT) {
		c->dead = 1;
		hull_msg_free(m);
		return;
	}
	if (c->out_sent > 0u) {
		memmove(c->out, c->out + c->out_sent, c->out_length - c->out_sent);
		c->out_length -= c->out_sent;
		c->out_sent = 0u;
	}
	if (c->out_length + need > c->out_cap) {
		size_t   cap  = c->out_cap > 0u ? c->out_cap : 65536u;
		uint8_t *grown;

		while (cap < c->out_length + need)
			cap *= 2u;
		grown = realloc(c->out, cap);
		if (grown == NULL) {
			c->dead = 1;
			hull_msg_free(m);
			return;
		}
		c->out     = grown;
		c->out_cap = cap;
	}
	if (hull_agent_frame(c->out + c->out_length, (uint32_t)(c->out_cap - c->out_length), m->data,
	                     m->length, &wrote) != HULL_AGENT_OK)
		c->dead = 1;
	else
		c->out_length += wrote;
	hull_msg_free(m);
}

static void send_error(client *c, uint32_t ch, const char *reason)
{
	hull_msg m = { 0 };

	hull_msg_raw(&m, "(5:error");
	hull_msg_channel(&m, ch);
	hull_msg_raw(&m, "(6:reason");
	hull_msg_text(&m, reason);
	hull_msg_raw(&m, "))");
	send_to(c, &m);
}

static void send_simple(client *c, const char *type, uint32_t ch)
{
	hull_msg m = { 0 };

	hull_msg_raw(&m, type);
	hull_msg_channel(&m, ch);
	hull_msg_raw(&m, ")");
	send_to(c, &m);
}

static void send_data(client *c, uint32_t ch, int fd, const uint8_t *bytes, size_t length)
{
	while (length > 0u) {
		size_t   n = length < DATA_CHUNK ? length : DATA_CHUNK;
		hull_msg m = { 0 };

		hull_msg_raw(&m, "(4:data(3:buf");
		hull_msg_atom(&m, bytes, n);
		hull_msg_raw(&m, ")");
		hull_msg_channel(&m, ch);
		hull_msg_raw(&m, fd == 2 ? "(2:fd1:2))" : "(2:fd1:1))");
		send_to(c, &m);
		bytes += n;
		length -= n;
	}
}

static void send_status(client *c, uint32_t ch, int code, int signal)
{
	hull_msg m = { 0 };

	hull_msg_raw(&m, "(6:exited");
	hull_msg_channel(&m, ch);
	hull_msg_raw(&m, "(4:code");
	hull_msg_number(&m, code);
	hull_msg_raw(&m, ")(6:signal");
	hull_msg_number(&m, signal);
	hull_msg_raw(&m, "))");
	send_to(c, &m);
}

static void send_exited(client *c, uint32_t ch, const slot *s)
{
	send_status(c, ch, s->code, s->signal);
}

/* A follower fell so far behind that `bytes` of the machine's output left
 * the log before it was read. */
static void send_lost(client *c, uint32_t ch, uint64_t bytes)
{
	hull_msg m = { 0 };

	hull_msg_raw(&m, "(4:lost(5:bytes");
	hull_msg_number(&m, (long long)bytes);
	hull_msg_raw(&m, ")");
	hull_msg_channel(&m, ch);
	hull_msg_raw(&m, ")");
	send_to(c, &m);
}

static void send_credit(client *c, uint32_t ch, size_t bytes)
{
	hull_msg m = { 0 };

	hull_msg_raw(&m, "(6:credit(5:bytes");
	hull_msg_number(&m, (long long)bytes);
	hull_msg_raw(&m, ")");
	hull_msg_channel(&m, ch);
	hull_msg_raw(&m, ")");
	send_to(c, &m);
}

/* --- execs --------------------------------------------------------------- */

static exec_entry *exec_of(hull_stream *stream)
{
	for (unsigned i = 0u; i < MAX_EXECS; i++)
		if (execs[i].used && execs[i].stream == stream)
			return &execs[i];
	return NULL;
}

static exec_entry *exec_on(const client *c, uint32_t ch)
{
	for (unsigned i = 0u; i < MAX_EXECS; i++)
		if (execs[i].used && !execs[i].closed && execs[i].client == c && execs[i].ch == ch)
			return &execs[i];
	return NULL;
}

/* End the command; its exit is still to come, and frees the entry. */
static void close_exec(exec_entry *x)
{
	hull_error             error = { .struct_size = sizeof error };
	const hull_engine_ops *ops = x->machine->engine->ops;

	if (x->closed)
		return;
	x->closed = 1;
	/* A reader waiting for credit is let go: what it reads now is
	 * dropped, and stream_close() waits for it. */
	pthread_mutex_lock(&flow_lock);
	x->output_open = 0;
	pthread_cond_broadcast(&flow_room);
	pthread_mutex_unlock(&flow_lock);
	/* The writer first: a write under way is ended by stream_eof(), and
	 * stream_close() comes only once none is. */
	pthread_mutex_lock(&x->lock);
	x->stopping = 1;
	pthread_cond_signal(&x->more);
	pthread_mutex_unlock(&x->lock);
	ops->stream_eof(&x->machine->core, x->stream, &error);
	pthread_join(x->writer, NULL);
	ops->stream_close(&x->machine->core, x->stream, &error);
	pthread_cond_destroy(&x->more);
	pthread_mutex_destroy(&x->lock);
	free(x->input);
	x->input = NULL;
	/* No exit of its own is to come. */
	if (x->workload) {
		pthread_mutex_lock(&flow_lock);
		x->used = 0;
		pthread_mutex_unlock(&flow_lock);
	}
}

/* The writer: the ring to the command, then its end. */
static void *write_input(void *arg)
{
	exec_entry            *x = arg;
	const hull_engine_ops *ops = x->machine->engine->ops;
	hull_error             error = { .struct_size = sizeof error };
	char                   byte = 0;

	pthread_mutex_lock(&x->lock);
	for (;;) {
		size_t      n;
		hull_status status;

		while (!x->stopping && x->queued == 0u && !x->input_ended)
			pthread_cond_wait(&x->more, &x->lock);
		if (x->stopping)
			break;
		if (x->queued == 0u) {
			pthread_mutex_unlock(&x->lock);
			ops->stream_eof(&x->machine->core, x->stream, &error);
			pthread_mutex_lock(&x->lock);
			break;
		}
		/* Only this thread moves the head, and the loop writes only
		 * past the queued bytes, so these are the writer's to read. */
		n = x->queued < INPUT_WINDOW - x->head ? x->queued : INPUT_WINDOW - x->head;
		pthread_mutex_unlock(&x->lock);
		status = ops->stream_write(&x->machine->core, x->stream, x->input + x->head, n,
		                           &error);
		pthread_mutex_lock(&x->lock);
		x->head = (x->head + n) % INPUT_WINDOW;
		x->queued -= n;
		x->written += n;
		if (status != HULL_OK) {
			x->input_closed = 1;
			x->written += x->queued;
			x->queued = 0u;
		}
		if (write(wake[1], &byte, 1u) < 0) {
			/* The pipe is full, so a wakeup is already waiting. */
		}
		if (status != HULL_OK)
			break;
	}
	pthread_mutex_unlock(&x->lock);
	return NULL;
}

/* --- machines ------------------------------------------------------------ */

/* The thread that writes what comes for the entry's stream; 0, or -1 with
 * the stream closed and the entry free. */
static int begin_input(exec_entry *x)
{
	hull_error error = { .struct_size = sizeof error };

	x->credit = INPUT_WINDOW;
	x->input  = malloc(INPUT_WINDOW);
	pthread_mutex_init(&x->lock, NULL);
	pthread_cond_init(&x->more, NULL);
	if (x->input != NULL && pthread_create(&x->writer, NULL, write_input, x) == 0)
		return 0;
	/* A reader waiting for credit is let go first, as close_exec()
	 * lets it, since stream_close() waits for it. */
	pthread_mutex_lock(&flow_lock);
	x->output_open = 0;
	pthread_cond_broadcast(&flow_room);
	pthread_mutex_unlock(&flow_lock);
	x->machine->engine->ops->stream_close(&x->machine->core, x->stream, &error);
	pthread_cond_destroy(&x->more);
	pthread_mutex_destroy(&x->lock);
	free(x->input);
	pthread_mutex_lock(&flow_lock);
	*x = (exec_entry){ 0 };
	pthread_mutex_unlock(&flow_lock);
	return -1;
}

static int takes_input(const hull_engine_ops *ops)
{
	return ops->struct_size >= offsetof(hull_engine_ops, workload_input) + sizeof ops->workload_input &&
	       ops->workload_input != NULL && ops->stream_write != NULL && ops->stream_eof != NULL &&
	       ops->stream_close != NULL;
}

/* A run's own stdin for its machine, where its spec says (stdin true): an
 * entry on the run's channel, which takes `data` and `eof` as an exec's
 * does. NULL, or why not: the machine runs on, its input ended. */
static const char *open_workload(client *c, uint32_t ch, slot *s)
{
	static char why[300];
	hull_error  error = { .struct_size = sizeof error };
	exec_entry *x = NULL;

	for (unsigned i = 0u; i < MAX_EXECS && x == NULL; i++)
		if (!execs[i].used)
			x = &execs[i];
	if (x == NULL)
		return "the core runs as many commands as it can";
	pthread_mutex_lock(&flow_lock);
	*x = (exec_entry){ .used = 1, .workload = 1, .client = c, .ch = ch, .machine = s };
	pthread_mutex_unlock(&flow_lock);
	if (s->engine->ops->workload_input(&s->core, s->handle, &x->stream, &error) != HULL_OK) {
		snprintf(why, sizeof why, "%s", error.detail != NULL ? error.detail : "it was refused");
		pthread_mutex_lock(&flow_lock);
		*x = (exec_entry){ 0 };
		pthread_mutex_unlock(&flow_lock);
		return why;
	}
	return begin_input(x) == 0 ? NULL : "the core cannot take it";
}

/* When places.c wants to be stepped again: -1 for never. */
static long long places_due = -1;

static slot *find_machine(const char *id)
{
	for (unsigned i = 0u; i < MAX_MACHINES; i++)
		if (machines[i].used && strcmp(machines[i].id, id) == 0)
			return &machines[i];
	return NULL;
}

/* The newest LOG_LIMIT bytes of the machine's output, this among them. */
static void keep_log(slot *s, int fd, const uint8_t *bytes, size_t length)
{
	hull_log_keep(&s->log, fd, bytes, length, LOG_LIMIT);
}

/* The core's own line, in the machine's stderr where its run reads it. Counted
 * as the machine's: a run that had read more than its machine was known to
 * have written stood as far behind as a number can, and the machine waited
 * for it for ever at its next word, unless it was being stopped. */
static void say_in_log(slot *s, const char *line, size_t length)
{
	pthread_mutex_lock(&flow_lock);
	s->made += length;
	pthread_mutex_unlock(&flow_lock);
	keep_log(s, 2, (const uint8_t *)line, length);
}

static void add_follower(slot *s, client *c, uint32_t ch, uint64_t at, uint64_t until)
{
	if (s->follower_count < MAX_ATTACHED)
		s->followers[s->follower_count++] = (follower){ c, ch, { .at = at }, until, 0 };
	else
		send_error(c, ch, "the machine has as many followers as it can");
}

/* Give `f` the next of what it has to hear, if anything: what it lost, a
 * piece of the log, or its end. 1 if a message was queued; `*done` once
 * the follower has heard all it will. */
static int feed_one(slot *s, follower *f, int *done)
{
	const uint8_t *bytes;
	uint64_t       lost;
	size_t         n;
	int            fd;

	*done = 0;
	if ((lost = hull_log_lost(&s->log, &f->place)) != 0u) {
		send_lost(f->client, f->ch, lost);
		return 1;
	}
	if ((n = hull_log_next(&s->log, &f->place, f->until, DATA_CHUNK, &fd, &bytes)) != 0u) {
		send_data(f->client, f->ch, fd, bytes, n);
		if (f->holds) {
			pthread_mutex_lock(&flow_lock);
			s->hold_at = f->place.at;
			pthread_cond_broadcast(&flow_room);
			pthread_mutex_unlock(&flow_lock);
		}
		return 1;
	}
	if (f->until != FOLLOW_ON) {
		send_simple(f->client, "(3:eof", f->ch);
		*done = 1;
		return 1;
	}
	if (s->exited) {
		send_exited(f->client, f->ch, s);
		*done = 1;
		return 1;
	}
	return 0;
}

/* Feed `c`'s followers while little of its output waits: 1 if any was. */
static int feed(client *c)
{
	int fed = 0;

	for (unsigned i = 0u; i < MAX_MACHINES; i++) {
		slot    *s = &machines[i];
		unsigned kept = 0u;

		if (!s->used)
			continue;
		for (unsigned f = 0u; f < s->follower_count; f++) {
			follower *one  = &s->followers[f];
			int       done = 0;

			if (one->client == c)
				while (!c->dead && c->out_length - c->out_sent < FEED_LOW &&
				       feed_one(s, one, &done) && !done)
					fed = 1;
			fed |= done;
			if (!done)
				s->followers[kept++] = *one;
			else if (one->holds)
				release_hold(s);
		}
		s->follower_count = kept;
	}
	return fed;
}

/* Write what `c` has waiting, as far as its socket takes it, feeding its
 * followers as it empties, until `most` bytes or more have gone: what is
 * left then has the loop's poll come back at once, the others' requests and
 * the signals having had their turn. */
static void flush(client *c, size_t most)
{
	size_t written = 0u;

	while (c->used && !c->dead) {
		while (c->out_sent < c->out_length) {
			ssize_t n = write(c->wire.fd, c->out + c->out_sent, c->out_length - c->out_sent);

			if (n < 0 && errno == EINTR)
				continue;
			if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
				return;
			if (n <= 0) {
				c->dead = 1;
				return;
			}
			c->out_sent += (size_t)n;
			written     += (size_t)n;
		}
		c->out_sent = c->out_length = 0u;
		/* Fed before the turn ends, so that something waits for POLLOUT. */
		if (!feed(c) || written >= most)
			return;
	}
}

/* A stop on a thread of its own: an engine's stop() may block for its
 * whole timeout. */
typedef struct stop_job {
	const hull_engine *engine;
	hull_core         *core;
	hull_machine      *handle;
	int                timeout_ms;
	char               root_hash[72];  /* root mode's, its stop recorded first */
	slot              *slot;
} stop_job;

/* A stop runs on a thread of its own, holding the engine's handle, and the
 * machine's end -- often that very stop's doing -- is the loop's, which
 * destroys the handle: the loop waits for every stop thread of the slot to
 * let go first. Without it ThreadSanitizer saw the handle freed under a
 * stop still in the engine's stop, 2026-11-13. */
static pthread_mutex_t stop_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  stop_done = PTHREAD_COND_INITIALIZER;

static int root_helper(const char *op, const char *hash, char *const *fields, unsigned count,
                       char *why, size_t cap);

static void *run_stop(void *arg)
{
	stop_job  *job   = arg;
	hull_error error = { .struct_size = sizeof error };
	char       why[1024];

	/* A root machine's stop is recorded; one that cannot be is still
	 * stopped, since leaving root running is the worse of the two, and
	 * the core's log says so. */
	if (job->root_hash[0] != '\0' && root_helper("stop", job->root_hash, NULL, 0u, why,
	                                               sizeof why) != 0)
		fprintf(stderr, "hull core: a root machine's stop was not recorded: %s\n", why);
	job->engine->ops->stop(job->core, job->handle, job->timeout_ms, &error);
	pthread_mutex_lock(&stop_lock);
	job->slot->stops_live--;
	pthread_cond_broadcast(&stop_done);
	pthread_mutex_unlock(&stop_lock);
	free(job);
	return NULL;
}

/* A paused machine let go on, so that it can hear what is asked of it
 * next: a stopped process acts on no signal but SIGKILL. */
static void wake_machine(slot *s)
{
	hull_error error = { .struct_size = sizeof error };

	if (!s->paused || s->handle == NULL)
		return;
	s->engine->ops->pause(&s->core, s->handle, 0, &error);
	s->paused = 0;
	snprintf(s->state, sizeof s->state, "running");
}

/* A plan's (stop_grace ...) in milliseconds, or its class's default: a
 * minute for a PC, whose guest's own shutdown -- Windows' above all --
 * takes longer than compose's 10 seconds, which everything else gets
 * (the holder's word, 2026-12-08). At most the ten minutes a stop may
 * ask. The spec has checked its form: digits and one of s, m, h, d or w. */
static long long duration_ms(const char *text)
{
	char     *end;
	long long n = strtoll(text, &end, 10);

	if (n > 100000000ll)
		n = 100000000ll;
	return n * 1000 * (*end == 'm' ? 60 : *end == 'h' ? 3600 : *end == 'd' ? 86400 :
	                   *end == 'w' ? 604800 : 1);
}

static int stop_grace(hull_buf plan)
{
	hull_sexpr_doc  doc;
	hull_sexpr_form top;
	hull_sexpr_form machine;
	char           *text;
	long long       ms = 10000;

	if (hull_sexpr_open(&doc, plan.data, plan.len, HULL_SEXPR_CANONICAL, NULL) == HULL_SEXPR_OK &&
	    hull_sexpr_first(&doc, &top)) {
		char *class_name = hull_access_value(&doc, &top, "class");

		if (class_name != NULL && strcmp(class_name, "pc") == 0)
			ms = 60000;
		free(class_name);
	}
	if (hull_sexpr_open(&doc, plan.data, plan.len, HULL_SEXPR_CANONICAL, NULL) == HULL_SEXPR_OK &&
	    hull_sexpr_first(&doc, &machine) && hull_access_find(&doc, &machine, "machine", &machine) &&
	    (text = hull_access_value(&doc, &machine, "stop_grace")) != NULL) {
		ms = duration_ms(text);
		free(text);
	}
	return ms > 600000 ? 600000 : (int)ms;
}

/* A plan's (time_limit ...) in milliseconds, 0 for none. */
static long long time_limit(hull_buf plan)
{
	hull_sexpr_doc  doc;
	hull_sexpr_form machine;
	char           *text;
	long long       ms = 0;

	if (hull_sexpr_open(&doc, plan.data, plan.len, HULL_SEXPR_CANONICAL, NULL) == HULL_SEXPR_OK &&
	    hull_sexpr_first(&doc, &machine) && hull_access_find(&doc, &machine, "machine", &machine) &&
	    (text = hull_access_value(&doc, &machine, "time_limit")) != NULL) {
		ms = duration_ms(text);
		free(text);
	}
	return ms;
}

static void stop_machine(slot *s, int timeout_ms)
{
	stop_job *job = malloc(sizeof *job);
	pthread_t thread;

	/* A stop is not held up by a run that is not reading: the engine's
	 * reader takes the rest, so the machine can end. */
	release_hold(s);

	wake_machine(s);

	if (job == NULL || s->exited || s->handle == NULL) {
		free(job);
		return;
	}
	*job = (stop_job){ s->engine, &s->core, s->handle, timeout_ms, "", s };
	snprintf(job->root_hash, sizeof job->root_hash, "%s", s->root_hash);
	pthread_mutex_lock(&stop_lock);
	s->stops_live++;
	pthread_mutex_unlock(&stop_lock);
	if (pthread_create(&thread, NULL, run_stop, job) != 0) {
		pthread_mutex_lock(&stop_lock);
		s->stops_live--;
		pthread_mutex_unlock(&stop_lock);
		free(job);
		return;
	}
	pthread_detach(thread);
	/* Stopping from now, whichever engine: a PC's, a phone's or a DOS
	 * machine's stop never said so, and a PC given its grace to act on
	 * its power button was listed running for all of it -- hull-gui's
	 * Stop still offered, its Start refused when tried. */
	snprintf(s->state, sizeof s->state, "stopping");
}

/* stop_machine() for a reason its record gives, the first it had. */
static void stop_for(slot *s, int timeout_ms, const char *why)
{
	if (s->stopped_by == NULL)
		s->stopped_by = why;
	stop_machine(s, timeout_ms);
}

static void forget_machine(slot *s);
static void forget_secrets(slot *s);
static void forget_ssh(slot *s);

/* The machine has ended: tell whoever is waiting, and let the engine go. */
static void machine_exited(slot *s, int code, int signal)
{
	hull_error error = { .struct_size = sizeof error };

	forget_machine(s);
	s->exited = 1;
	s->code   = s->timed_out ? 124 : s->lease_ended ? 79 : code;
	s->signal = s->timed_out || s->lease_ended ? 0 : signal;
	snprintf(s->state, sizeof s->state, "exited");
	/* Its followers hear the exit once they have read to the end. */
	for (unsigned i = 0u; i < s->stop_count; i++)
		send_simple(s->stops[i].client, "(4:done", s->stops[i].ch);
	s->stop_count     = 0u;
	s->owner          = NULL;
	/* Its commands end with it; their exits are queued, and seen before
	 * this drain is over. */
	for (unsigned i = 0u; i < MAX_EXECS; i++)
		if (execs[i].used && execs[i].machine == s) {
			execs[i].tell |= !execs[i].closed;
			close_exec(&execs[i]);
		}
	if (s->handle != NULL) {
		/* Its stop threads first, each returning now that it has ended. */
		pthread_mutex_lock(&stop_lock);
		while (s->stops_live > 0u)
			pthread_cond_wait(&stop_done, &stop_lock);
		pthread_mutex_unlock(&stop_lock);
		/* An end that left something on the host is no clean one, and is
		 * said: a run that ended well otherwise is 125. */
		if (s->engine->ops->destroy(&s->core, s->handle, &error) != HULL_OK) {
			char line[700];
			int  n = snprintf(line, sizeof line, "hull: %s\n", error.detail != NULL ? error.detail :
			                  "the engine could not remove all of the machine");

			say_in_log(s, line, n < (int)sizeof line ? (size_t)n : sizeof line - 1u);
			if (s->code == 0 && s->signal == 0)
				s->code = 125;
			s->stopped_by = "left behind";
		}
		s->handle = NULL;
	}
	hull_runs_end(s->run, s->code, s->signal, s->stopped_by != NULL ? s->stopped_by : "ended");
	s->run = 0;
	forget_secrets(s);
	forget_ssh(s);
}

static void drain_list(event *e);
static void give_credit(void);

/* An event about one of a machine's commands. */
static void exec_event(const event *e)
{
	exec_entry *x = exec_of(e->stream);

	if (x == NULL)
		return;
	if (e->kind == EVENT_DATA && !x->closed) {
		send_data(x->client, x->ch, e->fd, e->bytes, e->length);
	} else if (e->kind == EVENT_EXIT) {
		/* A frontend that has gone hears nothing; one whose command went
		 * with its machine hears how it ended. */
		if (!x->closed || x->tell)
			send_status(x->client, x->ch, e->code, e->signal);
		close_exec(x);
		pthread_mutex_lock(&flow_lock);
		x->used = 0;
		pthread_mutex_unlock(&flow_lock);
	}
}

static long long monotonic_ms(void);

/* Everything queued now, and `to_the_end` what is queued while that is
 * handled too, which a machine that writes without a pause can make go on;
 * what comes after this has the loop's poll woken for it. */
static void drain_events(int to_the_end)
{
	char bytes[64];

	while (read(wake[0], bytes, sizeof bytes) > 0)
		;
	for (;;) {
		event *e;

		pthread_mutex_lock(&queue_lock);
		e = queue_head;
		queue_head = queue_tail = NULL;
		pthread_mutex_unlock(&queue_lock);
		if (e == NULL) {
			give_credit();
			return;
		}
		drain_list(e);
		if (!to_the_end) {
			give_credit();
			return;
		}
	}
}

static void drain_list(event *e)
{
	while (e != NULL) {
		event *next = e->next;
		slot  *s    = e->slot;

		if (e->kind == EVENT_MAGIC) {
			magic_seen(e->bytes);
			free(e);
			e = next;
			continue;
		}
		if (e->kind == EVENT_GC || e->kind == EVENT_GC_DONE) {
			client *c = &clients[e->client];

			if (c->used && client_generation[e->client] == e->client_generation) {
				if (e->kind == EVENT_GC)
					send_data(c, e->ch, e->fd, e->bytes, e->length);
				else
					send_simple(c, "(4:done", e->ch);
			}
			free(e);
			e = next;
			continue;
		}
		if (e->stream != NULL) {
			exec_event(e);
			free(e);
			e = next;
			continue;
		}

		/* An engine's thread can report a last state after the exit, by
		 * when the slot may hold another machine: that is not news. */
		if (s->generation != e->generation) {
			free(e);
			e = next;
			continue;
		}
		switch (e->kind) {
		case EVENT_DATA:
			keep_log(s, e->fd, e->bytes, e->length);  /* its followers read it there */
			break;
		case EVENT_SAID:
			/* One told to stop ends as it was told, whatever its
			 * engine has to say of that. */
			if (!s->exited && s->stopped_by == NULL)
				say_in_log(s, (const char *)e->bytes, e->length);
			break;
		case EVENT_EXIT:
			machine_exited(s, e->code, e->signal);
			break;
		case EVENT_STATE: {
			int stopping;

			pthread_mutex_lock(&stop_lock);
			stopping = s->stops_live > 0u;
			pthread_mutex_unlock(&stop_lock);
			/* A stop under way is not undone by a state the engine
			 * reported from before it, a boot's running among them. */
			if (!s->exited && !(stopping && strcmp(e->state, "stopping") != 0 &&
			                    strcmp(e->state, "stopped") != 0))
				snprintf(s->state, sizeof s->state, "%s", e->state);
			/* Its radios on the air now, a placed machine's own table
			 * again: told as it was made, it found no port to go to. */
			if (strcmp(e->state, "running") == 0 && hull_places_retell_machine(s->id))
				places_due = 0;
			/* And its plan's walk begins: the legs count from now. */
			if (strcmp(e->state, "running") == 0 && hull_places_begin(s->id, monotonic_ms()) != 0) {
				fprintf(stderr, "hull core: %s: its walk on its airs begun as it runs\n", s->id);
				places_due = 0;
			}
			break;
		}
		case EVENT_GC:
		case EVENT_GC_DONE:
		case EVENT_MAGIC:
			break;  /* answered above */
		}
		free(e);
		e = next;
	}
}

/* --- requests ------------------------------------------------------------ */

/* A machine id is a DNS label (section 4.10), as names are (J.1). */
static int is_label(const char *id)
{
	size_t n = strlen(id);

	if (n == 0u || n > 63u || id[0] == '-' || id[n - 1u] == '-')
		return 0;
	for (size_t i = 0u; i < n; i++)
		if (!(id[i] >= 'a' && id[i] <= 'z') && !(id[i] >= '0' && id[i] <= '9') && id[i] != '-')
			return 0;
	return 1;
}

/* A run's machine, or an exec's command, is running: what the frontend
 * is refused after this is a resize or a signal, not the request. */
static void send_started(client *c, uint32_t ch, const slot *s)
{
	hull_msg m = { 0 };

	hull_msg_raw(&m, "(7:started");
	hull_msg_channel(&m, ch);
	hull_msg_raw(&m, "(7:machine");
	hull_msg_text(&m, s->id);
	hull_msg_raw(&m, "))");
	send_to(c, &m);
}

/*
 * A machine's stable address (section 8.1): 127.107.x.y from its id
 * alone, so it is the same on every start and every engine. FNV-1a of
 * the id's bytes, taken modulo 256 * 254, is x * 254 + y - 1, which keeps
 * y from 1 to 254. Changing this changes every machine's address.
 */
#define ADDRESSES (256u * 254u)

static uint32_t address_slot(const char *id)
{
	uint32_t h = 2166136261u;

	for (const unsigned char *p = (const unsigned char *)id; *p != '\0'; p++)
		h = (h ^ *p) * 16777619u;
	return h % ADDRESSES;
}

static void address_at(uint32_t slot_number, char out[16])
{
	snprintf(out, 16, "127.107.%u.%u", slot_number / 254u, slot_number % 254u + 1u);
}

/* The address `id` is given when it starts or is adopted: the one kept
 * for it, then its own, and else the next free after its own, kept so
 * that it has it again. */
static void address_of(const char *id, char out[16]);

/*
 * The plan the engine gets is the frontend's with the address added. It
 * sorts before every other entry of a plan, so it goes first. A plan that
 * names one already is refused: the address is the core's to give.
 */
static uint8_t *with_address(const hull_buf *plan, const char *address, size_t *length)
{
	static const char opening[] = "(4:plan";
	size_t            n = strlen(address);
	char              entry[40];
	int               written;
	uint8_t          *out;

	if (plan->len < sizeof opening - 1u || memcmp(plan->data, opening, sizeof opening - 1u) != 0)
		return NULL;
	written = snprintf(entry, sizeof entry, "(7:address%zu:%s)", n, address);
	if (written < 0 || (size_t)written >= sizeof entry)
		return NULL;
	*length = plan->len + (size_t)written;
	out = malloc(*length);
	if (out == NULL)
		return NULL;
	memcpy(out, opening, sizeof opening - 1u);
	memcpy(out + sizeof opening - 1u, entry, (size_t)written);
	memcpy(out + sizeof opening - 1u + (size_t)written, plan->data + sizeof opening - 1u,
	       plan->len - (sizeof opening - 1u));
	return out;
}

/*
 * The plan with `(member NAME)` added, the board the core chose: an entry
 * of the plan's in its sorted place, which is after the keys below it and
 * before the first above.
 */
static uint8_t *with_member(const hull_buf *plan, const char *member, size_t *length)
{
	hull_sexpr_doc  doc;
	hull_sexpr_form top;
	hull_sexpr_form item;
	char            entry[96];
	size_t          at = plan->len - 1u;
	int             written = snprintf(entry, sizeof entry, "(6:member%zu:%s)", strlen(member),
	                                   member);
	uint8_t        *out;

	if (written < 0 || (size_t)written >= sizeof entry || plan->len == 0u ||
	    hull_sexpr_open(&doc, plan->data, plan->len, HULL_SEXPR_CANONICAL, NULL) != HULL_SEXPR_OK ||
	    !hull_sexpr_first(&doc, &top) || !hull_sexpr_child(&doc, &top, &item))
		return NULL;
	while (hull_sexpr_next(&doc, &item, &item)) {
		hull_sexpr_form key;
		size_t          n;
		int             order;

		if (item.kind != HULL_SEXPR_LIST || !hull_sexpr_child(&doc, &item, &key))
			continue;
		n = key.content_length < 6u ? key.content_length : 6u;
		order = memcmp(doc.data + key.content, "member", n);
		if (order > 0 || (order == 0 && key.content_length > 6u)) {
			at = item.offset;
			break;
		}
	}
	*length = plan->len + (size_t)written;
	if ((out = malloc(*length)) == NULL)
		return NULL;
	memcpy(out, plan->data, at);
	memcpy(out + at, entry, (size_t)written);
	memcpy(out + at + (size_t)written, plan->data + at, plan->len - at);
	return out;
}

/* --- secrets ------------------------------------------------------------- */

/*
 * J.3's secrets, as the frontend resolved them: a file each, mode 0400,
 * in hull/secrets/ID beside the socket, whose path the engine is given as
 * the plan's `(secrets DIR)` and binds read-only at /run/hull/secrets.
 * They are kept in memory only, so that directory must be on a tmpfs or a
 * ramfs, or the run is refused. They go with the machine's exit, and a
 * core that starts removes those of every machine it does not hold.
 */
static char secrets_root[4200];

static int secrets_path(const char *id, char *out, size_t cap)
{
	int n = snprintf(out, cap, "%s/%s", secrets_root, id);

	return secrets_root[0] != '\0' && n > 0 && (size_t)n < cap;
}

/* The directory of `id`'s secrets, and each file in it: the core made it,
 * so what is in it is the core's. */
static void remove_secrets(const char *id)
{
	char           path[4300];
	DIR           *dir;
	struct dirent *entry;

	if (!secrets_path(id, path, sizeof path) || (dir = opendir(path)) == NULL)
		return;
	while ((entry = readdir(dir)) != NULL)
		if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0)
			unlinkat(dirfd(dir), entry->d_name, 0);
	closedir(dir);
	rmdir(path);
}

/* The secrets the plan's machine names, from the values in the run: each
 * one given, once, and no other. Written to a fresh directory, whose path
 * is put in `dir`. NULL, or why not. */
static const char *write_secrets(const char *id, const hull_sexpr_doc *plan_doc,
                                 const hull_sexpr_form *wanted, const hull_sexpr_doc *body,
                                 char *dir, size_t cap)
{
	hull_sexpr_form given;
	hull_sexpr_form item;
	hull_sexpr_form name;
	hull_sexpr_form value;
	struct statfs   where;
	unsigned        named = 0u;
	unsigned        sent  = 0u;
	int             more;
	int             at;

	/* The entry, `(secrets (NAME VALUE) ...)`, and its first pair. */
	if (!hull_msg_find(body, "secrets", &given) || !hull_sexpr_child(body, &given, &item) ||
	    !hull_sexpr_next(body, &item, &given))
		return "the run has none of its secrets' values";
	item = given;
	for (more = 1; more; more = hull_sexpr_next(body, &item, &item))
		sent++;
	if (statfs(secrets_root, &where) != 0 ||
	    (where.f_type != TMPFS_MAGIC && where.f_type != RAMFS_MAGIC))
		return "secrets are kept in memory only, and the runtime directory is not a tmpfs";
	if (!secrets_path(id, dir, cap))
		return "the secrets' directory's path is too long";
	remove_secrets(id);
	if (mkdir(dir, 0700) != 0 || (at = open(dir, O_PATH | O_DIRECTORY | O_CLOEXEC)) < 0)
		return "the secrets' directory cannot be made";
	hull_sexpr_child(plan_doc, wanted, &item);
	for (more = hull_sexpr_next(plan_doc, &item, &item); more;
	     more = hull_sexpr_next(plan_doc, &item, &item)) {
		hull_sexpr_form candidate = given;
		hull_sexpr_form key;
		const char     *why = "a secret the plan names has no value";
		char            file[256];
		int             found = 0;
		int             fd;

		named++;
		if (!hull_sexpr_child(plan_doc, &item, &name) || name.kind != HULL_SEXPR_ATOM ||
		    name.content_length >= sizeof file) {
			why = "the plan's secrets are not a plan's";
			found = -1;
		}
		do {
			if (found >= 0 && candidate.kind == HULL_SEXPR_LIST &&
			    hull_sexpr_child(body, &candidate, &key) && key.kind == HULL_SEXPR_ATOM &&
			    key.content_length == name.content_length &&
			    memcmp(body->data + key.content, plan_doc->data + name.content,
			           name.content_length) == 0 &&
			    hull_sexpr_next(body, &key, &value) && value.kind == HULL_SEXPR_ATOM)
				found++;
		} while (hull_sexpr_next(body, &candidate, &candidate));
		if (found == 1) {
			/* The name passed the spec's check: letters, digits, `_` and
			 * `-`, at most 255, so it is one file in the directory. */
			memcpy(file, plan_doc->data + name.content, name.content_length);
			file[name.content_length] = '\0';
			fd = openat(at, file, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0400);
			if (fd >= 0 && write(fd, body->data + value.content, value.content_length) ==
			                   (ssize_t)value.content_length)
				why = NULL;
			else
				why = "a secret cannot be written";
			if (fd >= 0 && close(fd) != 0)
				why = "a secret cannot be written";
		} else if (found > 1) {
			why = "a secret's value is given twice";
		}
		if (why != NULL) {
			close(at);
			remove_secrets(id);
			return why;
		}
	}
	close(at);
	if (named != sent) {
		remove_secrets(id);
		return "the run gives a secret the plan does not name";
	}
	return NULL;
}

/* The plan with `(secrets DIR)` added: "secrets" sorts after every key a
 * plan has, so it goes last. */
static uint8_t *with_secrets(const hull_buf *plan, const char *dir, size_t *length)
{
	char     entry[4400];
	int      written = snprintf(entry, sizeof entry, "(7:secrets%zu:%s)", strlen(dir), dir);
	uint8_t *out;

	if (written < 0 || (size_t)written >= sizeof entry || plan->len == 0u ||
	    plan->data[plan->len - 1u] != ')')
		return NULL;
	*length = plan->len + (size_t)written;
	out = malloc(*length);
	if (out == NULL)
		return NULL;
	memcpy(out, plan->data, plan->len - 1u);
	memcpy(out + plan->len - 1u, entry, (size_t)written);
	out[*length - 1u] = ')';
	return out;
}

static void forget_secrets(slot *s)
{
	if (s->secrets)
		remove_secrets(s->id);
	s->secrets = 0;
}

/* --- (ssh true) provisioning --------------------------------------------- */

/*
 * Section 8.1's item 3, the image's own sshd: for a machine with (ssh true),
 * the core generates a host key, reads the user's public keys as the
 * authorized_keys, and writes a minimal sshd_config, into hull/ssh/ID beside
 * the socket. The engine is given that path as the plan's `(ssh_dir DIR)`
 * and the agent places the three files on a tmpfs the image's sshd reads by
 * absolute path. The host key is private, so this directory is a tmpfs like
 * secrets', and goes with the machine. The host key itself is machine state,
 * generated once per id under hull/machines and reused, so a machine's SSH
 * identity is stable across runs (write_host_key); only ephemeral where no
 * data home says where to keep it.
 */
static char ssh_root[4200];

/* `path` and the directories above it, each 0700 where it is made: 0, or
 * -1 where one cannot be. */
static int make_dirs(const char *path)
{
	char  copy[4096];
	char *at;

	if ((size_t)snprintf(copy, sizeof copy, "%s", path) >= sizeof copy)
		return -1;
	for (at = copy + 1; *at != '\0'; at++)
		if (*at == '/') {
			*at = '\0';
			if (mkdir(copy, 0700) != 0 && errno != EEXIST)
				return -1;
			*at = '/';
		}
	return mkdir(copy, 0700) != 0 && errno != EEXIST ? -1 : 0;
}

/* The persistent per-machine host keys live here, keyed by the stable id,
 * so a machine's SSH identity survives a restart and (once more than qemu
 * provisions) a backend switch, as section 8.1 item 2 asks. Empty when no
 * data home is set, and then the host key is ephemeral, generated per run. */
static char host_key_root[4200];

static int ssh_path(const char *id, char *out, size_t cap)
{
	int n = snprintf(out, cap, "%s/%s", ssh_root, id);

	return ssh_root[0] != '\0' && n > 0 && (size_t)n < cap;
}

static void remove_ssh(const char *id)
{
	char           path[4300];
	DIR           *dir;
	struct dirent *entry;

	if (!ssh_path(id, path, sizeof path) || (dir = opendir(path)) == NULL)
		return;
	while ((entry = readdir(dir)) != NULL)
		if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0)
			unlinkat(dirfd(dir), entry->d_name, 0);
	closedir(dir);
	rmdir(path);
}

/* The user's public keys, concatenated, as the machine's authorized_keys:
 * every `.pub` in ~/.ssh, so the key a `hull ssh` or plain ssh offers is
 * authorized. Written to `at`/authorized_keys, 0400. NULL, or why not. */
static const char *write_authorized_keys(int at)
{
	const char    *home = getenv("HOME");
	char           dir[4096];
	DIR           *d;
	struct dirent *entry;
	int            out;
	int            wrote = 0;

	if (home == NULL || home[0] != '/')
		return "(ssh true): HOME is not set, so there is no public key to authorize";
	if ((size_t)snprintf(dir, sizeof dir, "%s/.ssh", home) >= sizeof dir)
		return "(ssh true): the path to ~/.ssh is too long";
	out = openat(at, "authorized_keys", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0400);
	if (out < 0)
		return "(ssh true): the authorized_keys file cannot be made";
	if ((d = opendir(dir)) != NULL) {
		int dfd = dirfd(d);

		while ((entry = readdir(d)) != NULL) {
			size_t len = strlen(entry->d_name);
			char   buf[8192];
			int    in;
			ssize_t n;

			if (len < 4u || strcmp(entry->d_name + len - 4u, ".pub") != 0)
				continue;
			if ((in = openat(dfd, entry->d_name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW)) < 0)
				continue;
			while ((n = read(in, buf, sizeof buf)) > 0)
				if (write(out, buf, (size_t)n) == n)
					wrote = 1;
			close(in);
		}
		closedir(d);
	}
	close(out);
	if (!wrote)
		return "(ssh true): no public key in ~/.ssh to authorize; make one with ssh-keygen";
	return NULL;
}

/* An ephemeral ed25519 host key, by the host's own ssh-keygen, into
 * `at`/host_key. NULL, or why not. */
/* An ed25519 key pair by the host's own ssh-keygen, into `path`. */
static const char *keygen(const char *path)
{
	pid_t child = fork();
	int   status;

	if (child < 0)
		return "(ssh true): the host key could not be generated";
	if (child == 0) {
		int null = open("/dev/null", O_WRONLY);

		if (null >= 0) {
			dup2(null, 1);
			dup2(null, 2);
		}
		execlp("ssh-keygen", "ssh-keygen", "-q", "-t", "ed25519", "-f", path, "-N", "",
		       "-C", "hull", (char *)NULL);
		_exit(127);
	}
	if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
		return "(ssh true): ssh-keygen could not generate a host key; is it installed?";
	return NULL;
}

/* Copy the private key bytes from `from` to `to`, mode 0400. */
static const char *copy_key(const char *from, const char *to)
{
	char    buf[8192];
	ssize_t n;
	int     in = open(from, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	int     out = -1;

	if (in >= 0)
		out = open(to, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0400);
	if (in < 0 || out < 0) {
		if (in >= 0)
			close(in);
		return "(ssh true): the host key could not be read back";
	}
	while ((n = read(in, buf, sizeof buf)) > 0)
		if (write(out, buf, (size_t)n) != n)
			n = -1;
	close(in);
	if (close(out) != 0 || n < 0)
		return "(ssh true): the host key could not be read back";
	return NULL;
}

/* The host key for `id`, into `dir`/host_key for delivery. Where a data
 * home is known it is machine state: generated once into
 * hull/machines/ID/host_key and reused, so the machine's SSH identity is
 * stable across runs; the private key is 0600 there and copied 0400 into
 * the per-run tmpfs. Without a data home it is ephemeral, generated per
 * run straight into `dir`. */
static const char *write_host_key(const char *id, const char *dir)
{
	char per_run[4300];
	char persist_dir[4200];
	char persist[4300];

	if ((size_t)snprintf(per_run, sizeof per_run, "%s/host_key", dir) >= sizeof per_run)
		return "(ssh true): the host key's path is too long";
	if (host_key_root[0] == '\0')
		return keygen(per_run);
	if ((size_t)snprintf(persist_dir, sizeof persist_dir, "%s/%s", host_key_root, id) >=
	        sizeof persist_dir ||
	    (size_t)snprintf(persist, sizeof persist, "%s/host_key", persist_dir) >= sizeof persist)
		return "(ssh true): the host key's path is too long";
	if (access(persist, F_OK) != 0) {
		const char *why;

		if ((mkdir(host_key_root, 0700) != 0 && errno != EEXIST) ||
		    (mkdir(persist_dir, 0700) != 0 && errno != EEXIST))
			return "(ssh true): the machine's key directory cannot be made";
		if ((why = keygen(persist)) != NULL)
			return why;
	}
	return copy_key(persist, per_run);
}

/* The ssh material for `id`, into a fresh hull/ssh/ID: a host key, the
 * user's authorized_keys, and a config that points the image's sshd at
 * both. Its path is put in `dir`. NULL, or why not. */
static const char *write_ssh(const char *id, char *dir, size_t cap)
{
	static const char config[] =
	    "Port 22\n"
	    "HostKey /run/hull/ssh/host_key\n"
	    "AuthorizedKeysFile /run/hull/ssh/authorized_keys\n"
	    "PasswordAuthentication no\n"
	    "PermitRootLogin prohibit-password\n"
	    "UsePAM no\n";
	struct statfs where;
	const char   *why;
	int           at;
	int           fd;

	if (ssh_root[0] == '\0')
		return "(ssh true): the runtime directory has no place for ssh material";
	if (statfs(ssh_root, &where) != 0 ||
	    (where.f_type != TMPFS_MAGIC && where.f_type != RAMFS_MAGIC))
		return "(ssh true): the host key is kept in memory only, and the runtime directory is "
		       "not a tmpfs";
	if (!ssh_path(id, dir, cap))
		return "(ssh true): the ssh directory's path is too long";
	remove_ssh(id);
	if (mkdir(dir, 0700) != 0 || (at = open(dir, O_PATH | O_DIRECTORY | O_CLOEXEC)) < 0)
		return "(ssh true): the ssh directory cannot be made";
	why = write_host_key(id, dir);
	if (why == NULL)
		why = write_authorized_keys(at);
	if (why == NULL) {
		fd = openat(at, "config", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0400);
		if (fd < 0 || write(fd, config, sizeof config - 1u) != (ssize_t)(sizeof config - 1u))
			why = "(ssh true): the sshd config cannot be written";
		if (fd >= 0)
			close(fd);
	}
	close(at);
	if (why != NULL)
		remove_ssh(id);
	return why;
}

/* The plan with `(ssh_dir DIR)` added: "ssh_dir" sorts after "secrets" and
 * every other key a plan has, so it goes last, as with_secrets' does. */
static uint8_t *with_ssh(const hull_buf *plan, const char *dir, size_t *length)
{
	char     entry[4400];
	int      written = snprintf(entry, sizeof entry, "(7:ssh_dir%zu:%s)", strlen(dir), dir);
	uint8_t *out;

	if (written < 0 || (size_t)written >= sizeof entry || plan->len == 0u ||
	    plan->data[plan->len - 1u] != ')')
		return NULL;
	*length = plan->len + (size_t)written;
	out = malloc(*length);
	if (out == NULL)
		return NULL;
	memcpy(out, plan->data, plan->len - 1u);
	memcpy(out + plan->len - 1u, entry, (size_t)written);
	out[*length - 1u] = ')';
	return out;
}

static void forget_ssh(slot *s)
{
	if (s->ssh)
		remove_ssh(s->id);
	s->ssh = 0;
}

/* --- what a broker gave -------------------------------------------------- */

/*
 * hull/held/MACHINE.LEASE, one line each, what a broker gave this user's
 * machine: written before the run can be refused, so that what was given
 * goes back however the run ends, and a core that dies leaves the record
 * for the next. Each second a machine not running under it is settled by
 * `hull broker-settle FILE` in a process of its own, the far end being a
 * network away, which removes the file once the broker has it and leaves
 * it for the next try otherwise. So a broker out of reach frees nothing
 * and loses nothing: the entry stays held until the word arrives, which
 * can leave an entry idle, and can never give it to two.
 */
#define SETTLE_EVERY_MS 30000LL

static long long monotonic_ms(void);

static char      held_dir[4200];
static int       held_pending;
static long long held_tried;

static void hold_note(const char *id, const char *url, const char *lease_id, const char *member,
                      int own)
{
	char  path[4400];
	FILE *file;

	if (held_dir[0] == '\0')
		return;
	snprintf(path, sizeof path, "%s/%s.%s", held_dir, id, lease_id);
	if ((file = fopen(path, "we")) != NULL) {
		fprintf(file, "%s\n%s\n%s\n%d\n", url, lease_id, member, own);
		fclose(file);
	}
	held_tried = 0;
}

static void settle_held(void)
{
	DIR           *dir;
	struct dirent *entry;
	long long      now = monotonic_ms();
	int            pending = 0;

	/* No directory is no record, so nothing owed: left set, the core stayed. */
	if (held_dir[0] == '\0' || (dir = opendir(held_dir)) == NULL) {
		held_pending = 0;
		return;
	}
	while ((entry = readdir(dir)) != NULL) {
		char        id[300];
		char       *dot;
		const slot *s;

		if (entry->d_name[0] == '.')
			continue;
		snprintf(id, sizeof id, "%s", entry->d_name);
		if ((dot = strchr(id, '.')) == NULL)
			continue;
		*dot = '\0';
		s = find_machine(id);
		if (s != NULL && !s->exited && strcmp(s->broker_lease, dot + 1) == 0)
			continue;
		pending = 1;
		if (held_tried != 0 && now - held_tried < SETTLE_EVERY_MS)
			continue;
		{
			char  path[4600];
			pid_t child;

			snprintf(path, sizeof path, "%s/%s", held_dir, entry->d_name);
			/* Twice forked, so that nothing here waits for it. */
			if ((child = fork()) == 0) {
				if (fork() == 0) {
					execl("/proc/self/exe", "hull", "broker-settle", path, (char *)NULL);
					_exit(127);
				}
				_exit(0);
			}
			if (child > 0)
				waitpid(child, NULL, 0);
		}
	}
	closedir(dir);
	if (pending && (held_tried == 0 || now - held_tried >= SETTLE_EVERY_MS))
		held_tried = now;
	if (!pending)
		held_tried = 0;
	held_pending = pending;
}

/* --- machines that outlive the core -------------------------------------- */

/*
 * hull/machines/ID, for each machine under (on_disconnect keep) whose
 * engine can take one back: what a core that comes after this one needs,
 * should this one go without stopping it, killed or crashed.
 *
 *     (4:kept (7:machine ID) (6:engine NAME) (5:class CLASS) (5:lease L)
 *             (6:member M) (4:cpus N) (6:memory MIB) (4:pool P) (5:state S))
 *
 * canonical, S the engine's persist(). It is written whole, by a rename,
 * once the machine has started, and removed once it has exited. A core
 * reads them all as it starts, holding the lock, and adopts each machine;
 * one its engine says is gone, or is not one, is forgotten, and one it
 * could not reach for now is left for the next core.
 */
#define KEPT_LIMIT 65536u

static char kept_dir[4200];

static int kept_path(const char *id, char *out, size_t cap, const char *suffix)
{
	int n = snprintf(out, cap, "%s/%s%s", kept_dir, id, suffix);

	return kept_dir[0] != '\0' && n > 0 && (size_t)n < cap;
}

static void keep_machine(slot *s)
{
	hull_msg   m = { 0 };
	hull_buf   state = { 0 };
	hull_error error = { .struct_size = sizeof error };
	char       path[4300];
	char       fresh[4300];
	int        fd;

	if (!s->keep || s->engine->ops->adopt == NULL || s->engine->ops->persist == NULL ||
	    !kept_path(s->id, path, sizeof path, "") || !kept_path(s->id, fresh, sizeof fresh, ".new") ||
	    s->engine->ops->persist(&s->core, s->handle, &state, &error) != HULL_OK)
		return;
	hull_msg_raw(&m, "(4:kept(7:machine");
	hull_msg_text(&m, s->id);
	hull_msg_raw(&m, ")(6:engine");
	hull_msg_text(&m, s->engine->caps->engine_name);
	hull_msg_raw(&m, ")(5:class");
	hull_msg_text(&m, s->class_name);
	/* What it holds of a pool, which the next core has to go on counting. */
	hull_msg_raw(&m, ")(5:lease");
	hull_msg_text(&m, s->lease);
	hull_msg_raw(&m, ")(6:member");
	hull_msg_text(&m, s->member);
	hull_msg_raw(&m, ")(10:broker_end");
	hull_msg_number(&m, s->broker_end);
	hull_msg_raw(&m, ")(12:broker_lease");
	hull_msg_text(&m, s->broker_lease);
	hull_msg_raw(&m, ")(4:cpus");
	hull_msg_number(&m, s->cpus);
	hull_msg_raw(&m, ")(7:ends_at");
	hull_msg_number(&m, s->ends_at);
	hull_msg_raw(&m, ")(6:memory");
	hull_msg_number(&m, s->memory_mib);
	hull_msg_raw(&m, ")(4:pool");
	hull_msg_text(&m, s->pool);
	hull_msg_raw(&m, ")(5:state");
	hull_msg_atom(&m, state.data, state.len);
	hull_msg_raw(&m, "))");
	fd = m.failed ? -1 : open(fresh, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd >= 0 && write(fd, m.data, m.length) == (ssize_t)m.length && close(fd) == 0 &&
	    rename(fresh, path) == 0) {
		s->kept = 1;
	} else {
		if (fd >= 0)
			close(fd);
		unlink(fresh);
		fprintf(stderr, "hull core: %s cannot be kept for the next core\n", path);
	}
	hull_msg_free(&m);
}

/*
 * The plan's (place (x X) (y Y) [(tx DBM)] [(walk (to (x X) (y Y) (seconds
 * S))...)]) (section 8.2): `s` put there on every air it is on -- its (wifi
 * (air NAME)), and a board's (tuning (pc (lora NAME))) or (cc1101 NAME) -- as it is made,
 * before it runs, so that nothing it sends first is heard unplaced; its
 * walk, the legs in order, waits until it runs (hull_places_begin). `hull
 * air NAME place` later moves it as it would any. 0, or -1 with why;
 * nothing placed where it fails.
 */
static int walk_from_plan(const hull_sexpr_doc *doc, const hull_sexpr_form *place, double *legs,
                          unsigned *count, char *why, size_t cap)
{
	hull_sexpr_form walk;
	hull_sexpr_form leg;

	*count = 0u;
	if (!hull_access_find(doc, place, "walk", &walk))
		return 0;
	hull_sexpr_child(doc, &walk, &leg);
	while (hull_sexpr_next(doc, &leg, &leg)) {
		char *x = hull_access_value(doc, &leg, "x");
		char *y = hull_access_value(doc, &leg, "y");
		char *seconds = hull_access_value(doc, &leg, "seconds");
		int   whole = x != NULL && y != NULL && seconds != NULL;

		if (whole && *count < 17u) {
			legs[3u * *count] = strtod(x, NULL);
			legs[3u * *count + 1u] = strtod(y, NULL);
			legs[3u * *count + 2u] = strtod(seconds, NULL);
		}
		free(x);
		free(y);
		free(seconds);
		if (!whole) {
			snprintf(why, cap, "a walk's leg is (to (x X) (y Y) (seconds S))");
			return -1;
		}
		if (++*count > 17u) {
			snprintf(why, cap, "a walk is 17 legs at most");
			return -1;
		}
	}
	return 0;
}

static int place_from_plan(const slot *s, const hull_sexpr_doc *doc, const hull_sexpr_form *machine,
                           char *why, size_t cap)
{
	hull_sexpr_form place;
	hull_sexpr_form entry;
	hull_sexpr_form pc;
	char           *airs[5] = { NULL, NULL, NULL, NULL, NULL };
	char           *x_text;
	char           *y_text;
	char           *tx_text;
	double          x, y, tx = 20.0;
	double          legs[3 * 17];
	unsigned        leg_count = 0u;
	int             failed = 0;

	if (!hull_access_find(doc, machine, "place", &place))
		return 0;
	if (walk_from_plan(doc, &place, legs, &leg_count, why, cap) != 0)
		return -1;
	x_text  = hull_access_value(doc, &place, "x");
	y_text  = hull_access_value(doc, &place, "y");
	tx_text = hull_access_value(doc, &place, "tx");
	if (x_text == NULL || y_text == NULL) {
		snprintf(why, cap, "a place is (x X) (y Y), in metres");
		failed = -1;
	} else {
		/* The spec has held each to a decimal of either sign. */
		x = strtod(x_text, NULL);
		y = strtod(y_text, NULL);
		if (tx_text != NULL)
			tx = strtod(tx_text, NULL);
		if (hull_access_find(doc, machine, "wifi", &entry))
			airs[0] = hull_access_value(doc, &entry, "air");
		if (hull_access_find(doc, machine, "tuning", &entry) && hull_access_find(doc, &entry, "pc", &pc)) {
			airs[1] = hull_access_value(doc, &pc, "lora");
			if (airs[1] == NULL)
				airs[1] = hull_access_value(doc, &pc, "cc1101");
			airs[4] = hull_access_value(doc, &pc, "nrf24");
			/* A board's WiFi is its tuning's. */
			if (airs[0] == NULL && hull_access_find(doc, &pc, "wifi", &entry))
				airs[0] = hull_access_value(doc, &entry, "air");
		}
		if (hull_access_find(doc, machine, "bluetooth", &entry))
			airs[2] = hull_access_value(doc, &entry, "air");
		if (hull_access_find(doc, machine, "wpan", &entry))
			airs[3] = hull_access_value(doc, &entry, "air");
		if (airs[0] == NULL && airs[1] == NULL && airs[2] == NULL && airs[3] == NULL && airs[4] == NULL) {
			/* The planner refuses it; a plan written by hand may not. */
			fprintf(stderr, "hull core: %s: its place is on no air, (wifi (air NAME)), (bluetooth (air NAME)), (wpan (air NAME)), (lora NAME), (cc1101 NAME) nor (nrf24 NAME): "
			        "nothing placed\n", s->id);
		}
		for (unsigned i = 0u; i < 5u && failed == 0; i++) {
			int again = 0;

			/* An air named twice -- wifi, bluetooth and wpan on one -- is placed once. */
			for (unsigned j = 0u; j < i; j++)
				if (airs[i] != NULL && airs[j] != NULL && strcmp(airs[i], airs[j]) == 0)
					again = 1;
			if (airs[i] == NULL || again)
				continue;
			if (hull_places_set(airs[i], s->id, x, y, tx, why, (unsigned)cap) != 0) {
				failed = -1;
				break;
			}
			fprintf(stderr, "hull core: air %s: %s placed at %.1f %.1f, sending at %.0f dBm, by its plan\n",
			        airs[i], s->id, x, y, tx);
			if (leg_count != 0u) {
				if (hull_places_walk_later(airs[i], s->id, legs, leg_count, why, (unsigned)cap) != 0) {
					failed = -1;
					break;
				}
				fprintf(stderr, "hull core: air %s: %s walks %u legs as it runs, by its plan\n", airs[i], s->id,
				        leg_count);
			}
		}
		if (failed != 0)
			hull_places_forget(s->id);
	}
	free(x_text);
	free(y_text);
	free(tx_text);
	free(airs[0]);
	free(airs[1]);
	free(airs[2]);
	free(airs[3]);
	free(airs[4]);
	return failed;
}
/* When the GNSS receivers speak again: -1 for none. */
static long long gnss_due = -1;

/* What the core keeps for a machine as it is made: gone from its air's
 * places, the others' tables again without it, its own no longer sent, and
 * its GNSS receiver silent. */
static void forget_air(const slot *s)
{
	hull_places_forget(s->id);
	hull_segment_forget(s->id);
	gnss_forget(s->id);
	places_due = 0;
}

static void forget_machine(slot *s)
{
	char path[4300];

	forget_air(s);
	if (s->kept && kept_path(s->id, path, sizeof path, ""))
		unlink(path);
	s->kept = 0;
}

/* The engine named, if this core has it and it can adopt. */
static const hull_engine *adopter(const char *name)
{
	for (uint32_t i = 0u; i < registry.count; i++)
		if (strcmp(registry.engines[i]->caps->engine_name, name) == 0)
			return registry.engines[i]->ops->adopt != NULL ? registry.engines[i] : NULL;
	return NULL;
}

/* Take back the machine kept as `id`: 1 if it is held now. */
static int adopt_one(const char *id)
{
	static uint8_t     data[KEPT_LIMIT];
	char               path[4300];
	char               engine_name[32];
	char               class_name[sizeof machines[0].class_name];
	char               named[64];
	const char        *why = NULL;
	const hull_engine *engine = NULL;
	hull_sexpr_doc     doc;
	hull_sexpr_form    value;
	hull_error         error = { .struct_size = sizeof error };
	hull_buf           state;
	hull_status        status;
	slot              *s = NULL;
	ssize_t            n;
	int                fd;

	if (!kept_path(id, path, sizeof path, ""))
		return 0;
	fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	n  = fd >= 0 ? read(fd, data, sizeof data) : -1;
	if (fd >= 0)
		close(fd);
	if (n <= 0 || (size_t)n == sizeof data ||
	    hull_sexpr_open(&doc, data, (size_t)n, HULL_SEXPR_CANONICAL, NULL) != HULL_SEXPR_OK ||
	    !hull_msg_is(&doc, "kept") || !hull_msg_find(&doc, "machine", &value) ||
	    !hull_msg_string(&doc, &value, named, sizeof named) || strcmp(named, id) != 0 ||
	    !hull_msg_find(&doc, "engine", &value) ||
	    !hull_msg_string(&doc, &value, engine_name, sizeof engine_name) ||
	    !hull_msg_find(&doc, "class", &value) ||
	    !hull_msg_string(&doc, &value, class_name, sizeof class_name) ||
	    !hull_msg_find(&doc, "state", &value) || value.kind != HULL_SEXPR_ATOM)
		why = "it is not what a core writes";
	else if ((engine = adopter(engine_name)) == NULL)
		why = "its engine cannot take it back";
	for (unsigned i = 0u; why == NULL && i < MAX_MACHINES && s == NULL; i++)
		if (!machines[i].used)
			s = &machines[i];
	if (why == NULL && s == NULL) {
		fprintf(stderr, "hull core: %s: the core holds as many machines as it can\n", id);
		return 0;
	}
	if (why != NULL) {
		fprintf(stderr, "hull core: machine %s is forgotten: %s\n", id, why);
		unlink(path);
		return 0;
	}
	state.data = data + value.content;
	state.len  = value.content_length;
	s->used            = 1;
	s->generation++;
	s->engine          = engine;
	s->core.slot       = s;
	s->core.generation = s->generation;
	s->keep            = 1;
	s->kept            = 1;
	s->stop_ms         = 10000;   /* its plan is not kept, so not its grace */
	snprintf(s->id, sizeof s->id, "%.63s", id);  /* a label, so whole */
	address_of(id, s->address);
	snprintf(s->class_name, sizeof s->class_name, "%s", class_name);
	snprintf(s->state, sizeof s->state, "adopting");
	{
		hull_sexpr_form held;
		long long       number = 0;

		if (hull_msg_find(&doc, "pool", &held))
			hull_msg_string(&doc, &held, s->pool, sizeof s->pool);
		if (hull_msg_find(&doc, "lease", &held))
			hull_msg_string(&doc, &held, s->lease, sizeof s->lease);
		if (hull_msg_find(&doc, "member", &held))
			hull_msg_string(&doc, &held, s->member, sizeof s->member);
		if (hull_msg_find(&doc, "broker_lease", &held))
			hull_msg_string(&doc, &held, s->broker_lease, sizeof s->broker_lease);
		/* Monotonic, which a core after this one on this boot reads alike. */
		if (hull_msg_find(&doc, "broker_end", &held) && hull_msg_long(&doc, &held, &number))
			s->broker_end = number;
		if (hull_msg_find(&doc, "ends_at", &held) && hull_msg_long(&doc, &held, &number))
			s->ends_at = number;
		if (hull_msg_find(&doc, "memory", &held) && hull_msg_long(&doc, &held, &number))
			s->memory_mib = (unsigned)number;
		if (hull_msg_find(&doc, "cpus", &held) && hull_msg_long(&doc, &held, &number))
			s->cpus = (unsigned)number;
	}
	status = engine->ops->adopt(&s->core, state, &s->handle, &error);
	if (status == HULL_OK) {
		char dir[4300];

		/* Its secrets are still bound, and go with it as they would have. */
		s->secrets = secrets_path(id, dir, sizeof dir) && access(dir, F_OK) == 0;
		fprintf(stderr, "hull core: machine %s is taken back\n", id);
		return 1;
	}
	why = error.detail != NULL ? error.detail : "adopt failed";
	s->used = 0;
	s->kept = 0;
	s->handle = NULL;
	s->pool[0] = s->lease[0] = s->member[0] = '\0';
	s->memory_mib = s->cpus = s->used_mib = 0u;
	if (status == HULL_ERR_GONE || status == HULL_ERR_UNSUPPORTED) {
		fprintf(stderr, "hull core: machine %s is forgotten: %s\n", id, why);
		unlink(path);
	} else {
		fprintf(stderr, "hull core: machine %s is left for the next core: %s\n", id, why);
	}
	return 0;
}

/* The secrets of machines a core that went held and this one does not:
 * one that died with it, or one not taken back. */
static void remove_stale_secrets(void)
{
	DIR           *dir = opendir(secrets_root);
	struct dirent *entry;

	while (dir != NULL && (entry = readdir(dir)) != NULL)
		if (is_label(entry->d_name) && find_machine(entry->d_name) == NULL)
			remove_secrets(entry->d_name);
	if (dir != NULL)
		closedir(dir);
}

static void adopt_kept(void)
{
	DIR           *dir = opendir(kept_dir);
	struct dirent *entry;

	/* An id is a label, which neither `.`, `..` nor a half-written
	 * ID.new is; that is a core's that went while writing, and this one
	 * holds the lock, so it is removed. */
	while (dir != NULL && (entry = readdir(dir)) != NULL) {
		size_t n = strlen(entry->d_name);

		if (is_label(entry->d_name))
			adopt_one(entry->d_name);
		else if (n > 4u && strcmp(entry->d_name + n - 4u, ".new") == 0)
			unlinkat(dirfd(dir), entry->d_name, 0);
	}
	if (dir != NULL)
		closedir(dir);
}

static const char *impairment_of(const hull_sexpr_doc *body, const hull_sexpr_form *entry,
                                 hull_impairment *m);
static const char *tamper_of(const hull_sexpr_doc *body, const hull_sexpr_form *entry,
                             hull_tamper *t);

/* The plan's (impair ...) and (tamper ...) into `s`: NULL, or why it
 * cannot be. A segment the machine is not on is refused. */
static const char *links_of(slot *s, const hull_sexpr_doc *doc, const hull_sexpr_form *machine)
{
	static const char *const which[2] = { "impair", "tamper" };
	hull_sexpr_form          segments;
	int                      has_segments = hull_access_find(doc, machine, "segments", &segments);

	for (int kind = 0; kind < 2; kind++) {
		hull_sexpr_form group;
		hull_sexpr_form link;

		if (!hull_access_find(doc, machine, which[kind], &group))
			continue;
		hull_sexpr_child(doc, &group, &link);
		while (hull_sexpr_next(doc, &link, &link)) {
			hull_sexpr_form name;
			hull_sexpr_form way;
			hull_sexpr_form joined;
			char            segment[64];
			unsigned        at;
			int             on = 0;
			size_t          length;

			if (link.kind != HULL_SEXPR_LIST || !hull_sexpr_child(doc, &link, &name) ||
			    hull_sexpr_value(doc, &name, (uint8_t *)segment, sizeof segment - 1u,
			                     &length) != HULL_SEXPR_OK)
				return "impair and tamper are (SEGMENT (out ...) (in ...))";
			segment[length] = '\0';
			if (has_segments) {
				hull_sexpr_child(doc, &segments, &joined);
				while (!on && hull_sexpr_next(doc, &joined, &joined)) {
					hull_sexpr_form named = joined;

					/* A segment hull addresses is (NAME (subnet ...)). */
					if (joined.kind == HULL_SEXPR_LIST)
						hull_sexpr_child(doc, &joined, &named);
					on = hull_sexpr_is(doc, &named, segment);
				}
			}
			if (!on)
				return kind == 0 ? "impair names a segment the machine is not on"
				                 : "tamper names a segment the machine is not on";
			/* One slot per segment, shared by its impair and tamper. */
			for (at = 0u; at < s->link_count && strcmp(s->links[at].segment, segment) != 0; at++)
				;
			if (at == s->link_count) {
				if (s->link_count == sizeof s->links / sizeof s->links[0])
					return "more segments impaired than a machine joins";
				snprintf(s->links[at].segment, sizeof s->links[at].segment, "%s", segment);
				s->link_count++;
			}
			for (way = name; hull_sexpr_next(doc, &way, &way);) {
				hull_sexpr_form head;
				const char     *wrong;
				int             direction;

				if (way.kind != HULL_SEXPR_LIST || !hull_sexpr_child(doc, &way, &head))
					return "impair and tamper are (SEGMENT (out ...) (in ...))";
				direction = hull_sexpr_is(doc, &head, "in") ? HULL_SEGMENT_IN : HULL_SEGMENT_OUT;
				if (kind == 0) {
					if ((wrong = impairment_of(doc, &way, &s->links[at].way[direction])) != NULL)
						return wrong;
					s->links[at].given[direction] = 1;
				} else {
					if ((wrong = tamper_of(doc, &way, &s->links[at].fault[direction])) != NULL)
						return wrong;
					s->links[at].tampered[direction] = 1;
				}
			}
		}
	}
	return NULL;
}

/* The `(hosts (ID A) ...)` the plan's `names` gives `segment`, onto the
 * heap: 0, or -1 where one cannot be read or memory ran out. */
static int hosts_of(const hull_sexpr_doc *doc, const hull_sexpr_form *names, const char *segment,
                    hull_segment_host **out, unsigned *count)
{
	hull_sexpr_form entry;
	unsigned        n = 0u;
	int             found = 0;

	*out   = NULL;
	*count = 0u;
	hull_sexpr_child(doc, names, &entry);
	while (!found && hull_sexpr_next(doc, &entry, &entry)) {
		hull_sexpr_form head;
		char           *name;

		hull_sexpr_child(doc, &entry, &head);
		name = hull_access_text(doc, &head);
		found = name != NULL && strcmp(name, segment) == 0;
		free(name);
	}
	if (!found)
		return 0;
	/* As many as both families name, at most: a machine named by both is
	 * one host. */
	for (unsigned family = 0u; family < 2u; family++) {
		hull_sexpr_form hosts;
		hull_sexpr_form host;

		if (hull_access_find(doc, &entry, family == 0u ? "hosts" : "hosts6", &hosts) &&
		    hull_sexpr_child(doc, &hosts, &host))
			while (hull_sexpr_next(doc, &host, &host))
				n++;
	}
	if (n == 0u || (*out = calloc(n, sizeof **out)) == NULL)
		return n == 0u ? 0 : -1;
	/* Each one's IPv4 address, then its IPv6 one where the segment has an
	 * IPv6 network, matched by its id, or a host of its own where the
	 * segment has IPv6 alone. */
	for (unsigned family = 0u; family < 2u; family++) {
		hull_sexpr_form hosts;
		hull_sexpr_form host;

		if (!hull_access_find(doc, &entry, family == 0u ? "hosts" : "hosts6", &hosts) ||
		    !hull_sexpr_child(doc, &hosts, &host))
			continue;
		while (hull_sexpr_next(doc, &host, &host)) {
			hull_sexpr_form    id_form;
			hull_sexpr_form    address_form;
			char              *id = NULL;
			char              *address = NULL;
			struct in_addr     parsed;
			struct in6_addr    parsed6;
			hull_segment_host *h = NULL;
			int                ok;

			if (hull_sexpr_child(doc, &host, &id_form) &&
			    hull_sexpr_next(doc, &id_form, &address_form)) {
				id      = hull_access_text(doc, &id_form);
				address = hull_access_text(doc, &address_form);
			}
			ok = id != NULL && address != NULL && strlen(id) < sizeof (*out)->id &&
			     (family == 0u ? inet_pton(AF_INET, address, &parsed) == 1 :
			                     inet_pton(AF_INET6, address, &parsed6) == 1);
			for (unsigned k = 0u; ok && family == 1u && k < *count && h == NULL; k++)
				if (strcmp((*out)[k].id, id) == 0)
					h = &(*out)[k];
			if (ok && h == NULL) {
				h = &(*out)[(*count)++];
				snprintf(h->id, sizeof h->id, "%s", id);
			}
			if (ok && family == 0u) {
				h->address = ntohl(parsed.s_addr);
			} else if (ok) {
				h->has6 = 1;
				memcpy(h->address6, &parsed6, 16u);
			}
			free(id);
			free(address);
			if (!ok)
				return -1;
		}
	}
	return 0;
}

/* The plan's (names ...) into `s`, for each segment the machine is on:
 * NULL, or why it cannot be read. */
static const char *named_of(slot *s, const hull_sexpr_doc *doc, const hull_sexpr_form *machine)
{
	hull_sexpr_form top;
	hull_sexpr_form names;
	hull_sexpr_form segments;
	hull_sexpr_form item;
	char           *network = hull_access_value(doc, machine, "network");

	s->forwards = network == NULL || strcmp(network, "none") != 0;
	free(network);
	s->plan_segments = 0u;
	if (hull_access_find(doc, machine, "segments", &segments)) {
		hull_sexpr_child(doc, &segments, &item);
		while (hull_sexpr_next(doc, &item, &item))
			s->plan_segments++;
	}
	hull_sexpr_first(doc, &top);
	if (!hull_access_find(doc, &top, "names", &names) ||
	    !hull_access_find(doc, machine, "segments", &segments))
		return NULL;
	hull_sexpr_child(doc, &segments, &item);
	while (hull_sexpr_next(doc, &item, &item)) {
		char           *segment = hull_access_segment_name(doc, &item);
		char            address[16];
		char            address6[46];
		unsigned        prefix = 0u;
		unsigned        prefix6 = 0u;
		struct in_addr  parsed;
		struct in6_addr parsed6;
		int             has4;
		int             has6;

		if (segment == NULL)
			return "a segment is a name";
		has4 = hull_access_named(doc, &names, segment, address, &prefix);
		has6 = hull_access_named6(doc, &names, segment, address6, &prefix6);
		if (!has4 && !has6) {
			free(segment);
			continue;
		}
		if (s->named_count == sizeof s->named / sizeof s->named[0] ||
		    strlen(segment) >= sizeof s->named[0].segment ||
		    (has4 && (inet_pton(AF_INET, address, &parsed) != 1 || prefix == 0u || prefix > 32u)) ||
		    (has6 && (inet_pton(AF_INET6, address6, &parsed6) != 1 || prefix6 == 0u ||
		              prefix6 > 128u))) {
			free(segment);
			return "the plan's names cannot be read";
		}
		snprintf(s->named[s->named_count].segment, sizeof s->named[0].segment, "%s", segment);
		s->named[s->named_count].address = has4 ? ntohl(parsed.s_addr) : 0u;
		s->named[s->named_count].prefix  = has4 ? prefix : 0u;
		if (has6)
			memcpy(s->named[s->named_count].address6, &parsed6, 16u);
		s->named[s->named_count].prefix6 = has6 ? prefix6 : 0u;
		{
			hull_sexpr_form record;
			char           *flag = hull_access_find(doc, &names, segment, &record) ?
			                       hull_access_value(doc, &record, "advertise") : NULL;

			s->named[s->named_count].advertise = has6 && flag != NULL && strcmp(flag, "true") == 0;
			free(flag);
			flag = hull_access_find(doc, &names, segment, &record) ?
			       hull_access_value(doc, &record, "advertise_every") : NULL;
			s->named[s->named_count].every = flag != NULL ? (unsigned)strtoul(flag, NULL, 10) : 0u;
			free(flag);
			flag = hull_access_find(doc, &names, segment, &record) ?
			       hull_access_value(doc, &record, "advertise_lifetime") : NULL;
			s->named[s->named_count].lifetime = flag != NULL ? (unsigned)strtoul(flag, NULL, 10) : 0u;
			free(flag);
			flag = hull_access_find(doc, &names, segment, &record) ?
			       hull_access_value(doc, &record, "gateway") : NULL;
			s->named[s->named_count].gateway = flag != NULL && strcmp(flag, "true") == 0;
			free(flag);
		}
		if (hosts_of(doc, &names, segment, &s->named[s->named_count].hosts,
		             &s->named[s->named_count].host_count) != 0) {
			free(s->named[s->named_count].hosts);
			free(segment);
			return "the plan's names cannot be read";
		}
		s->named_count++;
		free(segment);
	}
	return NULL;
}

/* Where `id`'s address is kept when a clash moved it: hull/machines/ID/
 * address, beside its host key. 0 where no data home says where. */
static int address_path(const char *id, char *out, size_t cap)
{
	return host_key_root[0] != '\0' &&
	       (size_t)snprintf(out, cap, "%s/%s/address", host_key_root, id) < cap;
}

/* The address kept for `id`, into `out`: 1, or 0 where none is. */
static int address_kept(const char *id, char out[16])
{
	char     path[4300];
	char     text[32] = "";
	unsigned x;
	unsigned y;
	char     tail;
	FILE    *file;

	if (!address_path(id, path, sizeof path) || (file = fopen(path, "re")) == NULL)
		return 0;
	if (fgets(text, sizeof text, file) == NULL)
		text[0] = '\0';
	fclose(file);
	if (sscanf(text, "127.107.%u.%u%c", &x, &y, &tail) < 2 || x > 255u || y < 1u || y > 254u)
		return 0;
	snprintf(out, 16, "127.107.%u.%u", x, y);
	return 1;
}

/* Whether a live machine of another id has `address`: who, or NULL. */
static const slot *holding(const char *id, const char *address)
{
	for (unsigned i = 0u; i < MAX_MACHINES; i++) {
		const slot *other = &machines[i];

		if (other->used && !other->exited && strcmp(other->id, id) != 0 &&
		    strcmp(other->address, address) == 0)
			return other;
	}
	return NULL;
}

/*
 * Two ids may come to one address -- FNV-1a's modulus maps ids that
 * differ regularly onto each other, as a89 and b55 -- and the second
 * takes the next address free after its own, decided by the holder
 * 2026-10-29 over refusing it, which a network of hundreds met. So that
 * the moved address is as stable as an id's own, it is kept in
 * hull/machines/ID/address and taken first while free, and the file goes
 * once the id's own address is what it gets. Into `out`; `moved_from` is
 * the machine whose address it would have had, or "".
 */
static void address_choose(const char *id, char out[16], char moved_from[64])
{
	uint32_t own = address_slot(id);
	char     path[4300];
	char     kept[16];

	moved_from[0] = '\0';
	if (address_kept(id, kept) && holding(id, kept) == NULL) {
		snprintf(out, 16, "%s", kept);
		return;
	}
	for (uint32_t step = 0u; step < ADDRESSES; step++) {
		const slot *other;

		address_at((own + step) % ADDRESSES, out);
		if ((other = holding(id, out)) == NULL)
			break;
		if (step == 0u)
			snprintf(moved_from, 64, "%s", other->id);
	}
	if (!address_path(id, path, sizeof path))
		return;
	if (moved_from[0] == '\0') {
		unlink(path);
	} else {
		char  dir[4300];
		FILE *file;

		snprintf(dir, sizeof dir, "%s/%s", host_key_root, id);
		if ((mkdir(dir, 0700) == 0 || errno == EEXIST) && (file = fopen(path, "we")) != NULL) {
			fprintf(file, "%s\n", out);
			fclose(file);
		}
	}
}

static void address_of(const char *id, char out[16])
{
	if (!address_kept(id, out))
		address_at(address_slot(id), out);
}

/* hull-root `op` for a machine of root mode: `start` with the plan's hash
 * and its fields, which it grants only where the host's listing does, or
 * `exec` or `stop`, which it records; every call written to the host's
 * audit log before anything is done. 0, or -1 with what it said in `why`. */
static int root_helper(const char *op, const char *hash, char *const *fields, unsigned count,
                       char *why, size_t cap)
{
	const char *args[40];
	unsigned    n = 0u;

	/* A core run as root is root already, and asks no helper. */
	if (geteuid() == 0)
		return 0;
	args[n++] = op;
	args[n++] = hash;
	for (unsigned i = 0u; i < count && n < 39u; i++)
		args[n++] = fields[i];
	args[n] = NULL;
	return hull_root_call(args, NULL, 0u, NULL, 0u, why, cap);
}

/* The plan's (root (fields F ...) (hash H)), into `hash` and `fields`,
 * `*count` of them, the plan's own text: 1 where it has one. */
static int root_of(const hull_sexpr_doc *doc, char *hash, size_t hash_cap, char **fields,
                   unsigned *count)
{
	hull_sexpr_form top;
	hull_sexpr_form root;
	hull_sexpr_form list;
	hull_sexpr_form item;
	char           *given;

	*count = 0u;
	if (!hull_sexpr_first(doc, &top) || !hull_access_find(doc, &top, "root", &root))
		return 0;
	given = hull_access_value(doc, &root, "hash");
	snprintf(hash, hash_cap, "%s", given != NULL ? given : "");
	free(given);
	if (hull_access_find(doc, &root, "fields", &list)) {
		hull_sexpr_child(doc, &list, &item);
		for (int more = hull_sexpr_next(doc, &item, &item); more && *count < 32u;
		     more = hull_sexpr_next(doc, &item, &item))
			if ((fields[*count] = hull_access_text(doc, &item)) != NULL)
				(*count)++;
	}
	return 1;
}

/* --- pools (section 4.12) ------------------------------------------------ */

/* A run waiting for a slot of its pool, first come first served: its
 * request whole, its frontend's, and how long it waits. */
#define MAX_WAITING 64u
_Static_assert(MAX_WAITING * 2u <= MAX_CLIENTS, "a line must leave room for what ends it");
#define NOTICE_MS   60000LL

/* What a run or a lease asks of a pool: `count` entries, the `named` of
 * them by name and the rest whichever fills first, of the kind asked. */
enum { WANT_ANY, WANT_SOFTWARE, WANT_BOARD, WANT_HOST };

/* A member's kind as pools.conf and a lease's file say it. */
static const char *kind_name(int kind)
{
	return kind == HULL_BOARD ? "board" : kind == HULL_HOST ? "host" : "slot";
}

typedef struct want {
	int      kind;
	unsigned count;
	unsigned named;
	int      is_run;      /* a run, not a lease */
	char     names[HULL_POOL_MEMBERS][64];
	unsigned memory_mib;  /* a run's, as its plan declares, against the pool's budget */
	unsigned cpus;
	char     arch[72];    /* a hw run's: its machine's arch, which a board of (arch ...) must be */
} want;

typedef struct waiting {
	int       used;
	unsigned  client;
	unsigned  generation;
	uint32_t  ch;
	uint8_t  *body;
	size_t    length;
	char      pool[64];
	long long since;
	long long until;      /* when it gives up, or 0 for never */
	long long noticed;    /* when it last said it waits */
	want      asked;
} waiting;

static int broker_mode;   /* this is `hull broker`: no machines, its leases for others */

/* What a broker gives a machine past its lease's end to stop in. */
#define BROKER_GRACE_S 120
/* A grant nobody has said they heard goes back after this long. */
#define BROKER_HOLD_MS 30000LL
/* A connection that has said nothing by now is not a client. */
#define BROKER_SILENT_MS 15000LL

/* An entry of a pool by name, held by a lease. */
typedef struct held_member {
	char name[64];
	int  kind;    /* HULL_SLOT, HULL_BOARD or HULL_HOST */
} held_member;

/* A lease (section 4.12): `count` slots of `pool`, held until released,
 * each a machine run with `--lease ID` while it runs: the `held_count`
 * entries named, and the rest of its count unnamed slots. Kept as a file
 * each under hull/leases/, so that a core that comes after agrees. */
#define MAX_LEASES 64u

typedef struct lease {
	int      used;
	char     id[24];
	char     pool[64];
	unsigned count;
	long long until;     /* when it ends, seconds since the epoch, or 0 for its release */
	unsigned    held_count;
	held_member held[HULL_POOL_MEMBERS];
	char        holder[64];     /* a broker's: who it is held for, the only one who may end it */
	unsigned    memory_mib;     /* a broker's run's: what its plan declares */
	unsigned    cpus;
	int         run;            /* a broker's: made for one run */
	uint8_t     claimed[HULL_POOL_MEMBERS];  /* a broker's: the held in use by a run */
	unsigned    unnamed_claimed;
	/* A broker's grant not yet held (section 4.12): when it goes back, and
	 * who was told. 0 is held. On no disk, so that a broker that dies gives
	 * back what nobody has acted on. */
	long long   unheld_until;
	const void *told;
	/* A run's own, `run` 1 asked of a user's core: its place on a host
	 * (section 4.12), held while the frontend that asked is connected, and
	 * on no disk, so that a frontend however it ends gives it back. */
	const void *bound;
} lease;

static lease leases[MAX_LEASES];
static char  lease_dir[4200];

static waiting   waiters[MAX_WAITING];
static long long admitting;   /* when what admit_waiting calls began to wait, or 0 */
static long long monotonic_ms(void);
static void      handle_run(client *c, uint32_t ch, const hull_sexpr_doc *body);
static void      handle_lease_ask(client *c, uint32_t ch, const hull_sexpr_doc *body);
static int       over_quota(const char *holder);
static int       over_connections(client *c, uint32_t ch);

/* Who holds the entry `name`: a lease, `*leased` set, or a machine, or
 * NULL for nobody. An entry is one thing by its name, so a board listed in
 * two pools is held in both. */
static const char *holder_of(const char *name, int *leased)
{
	*leased = 1;
	for (unsigned i = 0u; i < MAX_LEASES; i++)
		for (unsigned k = 0u; leases[i].used && k < leases[i].held_count; k++)
			if (strcmp(leases[i].held[k].name, name) == 0)
				return leases[i].id;
	*leased = 0;
	for (unsigned i = 0u; i < MAX_MACHINES; i++)
		if (machines[i].used && !machines[i].exited && strcmp(machines[i].member, name) == 0)
			return machines[i].id;
	return NULL;
}

static int is_held(const char *name)
{
	int leased;

	return holder_of(name, &leased) != NULL;
}

/* The unnamed slots of `pool` held now: each machine run in it on no
 * entry and under no lease, and what of each lease's count is unnamed. */
static unsigned unnamed_held(const char *pool)
{
	unsigned n = 0u;

	for (unsigned i = 0u; i < MAX_MACHINES; i++)
		n += machines[i].used && !machines[i].exited && machines[i].lease[0] == '\0' &&
		     machines[i].member[0] == '\0' && strcmp(machines[i].pool, pool) == 0;
	for (unsigned i = 0u; i < MAX_LEASES; i++)
		if (leases[i].used && strcmp(leases[i].pool, pool) == 0)
			n += leases[i].count - leases[i].held_count;
	return n;
}

/* What the machines of `pool` declare, running now. */
/* A pool as pools.conf says, and what a guaranteed one is without saying:
 * slots for as many machines as run here, and the CPUs the user may be
 * guaranteed, /etc/init.d/hull's ceiling, as its budget. */
static int pool_read(const char *name, hull_pool *p)
{
	char base[4200];

	if (hull_pool_read(name, p) != 0)
		return -1;
	if (p->guaranteed && p->capacity == 0 && p->count == 0u)
		p->capacity = MAX_MACHINES;
	if (p->guaranteed && p->cpus == 0u && hull_cgroup_own(base, sizeof base) == 0)
		p->cpus = hull_cgroup_ceiling(base);
	return 0;
}

static void declared_in(const char *pool, unsigned *memory_mib, unsigned *cpus)
{
	*memory_mib = *cpus = 0u;
	for (unsigned i = 0u; i < MAX_MACHINES; i++)
		if (machines[i].used && !machines[i].exited && strcmp(machines[i].pool, pool) == 0) {
			*memory_mib += machines[i].memory_mib;
			*cpus       += machines[i].cpus;
		}
	/* A broker holds no machine: a run's lease says what it declared. */
	for (unsigned i = 0u; i < MAX_LEASES; i++)
		if (leases[i].used && strcmp(leases[i].pool, pool) == 0) {
			*memory_mib += leases[i].memory_mib;
			*cpus       += leases[i].cpus;
		}
}

/* What the host has of memory, `*total`, and what of it a further run may
 * take, in MiB: what the kernel calls available, less what the machines
 * here have declared and not yet taken, as two runs asking together would
 * each see the memory of the other free. 0, or -1 where it cannot be read. */
static int host_spare(unsigned *total, unsigned *spare)
{
	FILE              *f = fopen("/proc/meminfo", "re");
	char               line[128];
	unsigned long long all = 0u, available = 0u, promised = 0u;

	if (f == NULL)
		return -1;
	while (fgets(line, sizeof line, f) != NULL) {
		if (sscanf(line, "MemTotal: %llu", &all) != 1)
			(void)sscanf(line, "MemAvailable: %llu", &available);
	}
	fclose(f);
	if (all == 0u || available == 0u)
		return -1;
	for (unsigned i = 0u; i < MAX_MACHINES; i++)
		if (machines[i].used && !machines[i].exited && machines[i].memory_mib > machines[i].used_mib &&
		    strcmp(machines[i].class_name, "hw") != 0)
			promised += machines[i].memory_mib - machines[i].used_mib;
	available /= 1024u;
	*total = (unsigned)(all / 1024u);
	*spare = available > promised ? (unsigned)(available - promised) : 0u;
	return 0;
}

/* Whether a run's declared memory and cpus fit what the pool's budget has
 * left, and what the host has, past the pool's (spare ...): 0 where a line for a person is written, in `text` if it is given. */
static int within_budget(const char *pool, const hull_pool *p, const want *w, char *text, size_t cap)
{
	unsigned memory_mib;
	unsigned cpus;

	declared_in(pool, &memory_mib, &cpus);
	if (p->memory_mib != 0u && memory_mib + w->memory_mib > p->memory_mib) {
		if (text != NULL)
			snprintf(text, cap, "%uM of its %uM of memory declared, and this asks %uM",
			         memory_mib, p->memory_mib, w->memory_mib);
		return 0;
	}
	if (p->cpus != 0u && cpus + w->cpus > p->cpus) {
		if (text != NULL)
			snprintf(text, cap, "%u of its %u cpus declared, and this asks %u", cpus, p->cpus,
			         w->cpus);
		return 0;
	}
	if (p->spare_mib != 0u && w->is_run && (w->kind == WANT_SOFTWARE || w->kind == WANT_ANY)) {
		unsigned total;
		unsigned spare;

		if (host_spare(&total, &spare) != 0) {
			if (text != NULL)
				snprintf(text, cap, "what memory the host has cannot be read");
			return 0;
		}
		if (spare < (unsigned long long)w->memory_mib + p->spare_mib) {
			if (text != NULL)
				snprintf(text, cap, "the host has %uM of memory to give, %uM of it to spare, "
				         "and this asks %uM", spare, p->spare_mib, w->memory_mib);
			return 0;
		}
	}
	return 1;
}

/* A pool with neither a capacity nor members is the limit of nothing. */
static int is_unlimited(const hull_pool *p)
{
	return p->capacity == 0 && p->count == 0u;
}

/* A hw machine's arch: its (arch ...), or the host's as on every engine,
 * which a board saying one must be. */
static void machine_arch(const hull_sexpr_doc *doc, const hull_sexpr_form *machine, char *out,
                         size_t cap)
{
	char          *arch = hull_access_value(doc, machine, "arch");
	struct utsname host;

	out[0] = '\0';
	if (arch != NULL && strcmp(arch, "host") != 0)
		snprintf(out, cap, "%s", arch);
	else if (uname(&host) == 0)
		snprintf(out, cap, "%s", strcmp(host.machine, "x86_64") == 0 ? "amd64" :
		         strcmp(host.machine, "aarch64") == 0 ? "arm64" : host.machine);
	free(arch);
}

/* Of `kind`, and of `arch` where both it and a board say one. */
static int member_fits(const hull_member *m, int kind, const char *arch)
{
	int wanted = kind == WANT_BOARD ? HULL_BOARD : kind == WANT_HOST ? HULL_HOST : HULL_SLOT;

	return (kind == WANT_ANY || m->kind == wanted) &&
	       (arch == NULL || arch[0] == '\0' || m->arch[0] == '\0' || strcmp(m->arch, arch) == 0);
}

/* What of `kind` the pool has now, not counting a board broken, and how
 * much of that is held; with `open` only what is given without a name. */
static void tally(const char *pool, const hull_pool *p, int kind, const char *arch, int open,
                  unsigned *used, unsigned *total)
{
	*used = *total = 0u;
	if (kind == WANT_SOFTWARE || kind == WANT_ANY) {
		*total = (unsigned)p->capacity;
		*used  = unnamed_held(pool);
	}
	for (unsigned i = 0u; i < p->count; i++)
		if (member_fits(&p->members[i], kind, arch) && !p->members[i].broken &&
		    !(open && p->members[i].by_name)) {
			(*total)++;
			*used += is_held(p->members[i].name) ? 1u : 0u;
		}
}

static const hull_member *member_of(const hull_pool *p, const char *name)
{
	for (unsigned i = 0u; i < p->count; i++)
		if (strcmp(p->members[i].name, name) == 0)
			return &p->members[i];
	return NULL;
}

/* Whether a run can never be held to the pool's budget. A budget is of
 * what plans declare, all there is at admission, so a machine declaring
 * nothing could not be. A lease holds places and no budget: its machines
 * are held to it as they run. */
static int over_budget(const char *pool, const hull_pool *p, const want *w, char *why, size_t cap)
{
	if ((p->memory_mib != 0u && w->memory_mib == 0u) || (p->cpus != 0u && w->cpus == 0u)) {
		snprintf(why, cap, "pool %s has a budget of what machines declare: the machine needs "
		         "its (memory ...) and (cpus ...)", pool);
		return 1;
	}
	if ((p->memory_mib != 0u && w->memory_mib > p->memory_mib) ||
	    (p->cpus != 0u && w->cpus > p->cpus)) {
		snprintf(why, cap, "pool %s's budget is less than the machine declares", pool);
		return 1;
	}
	if (p->spare_mib != 0u) {
		unsigned total;
		unsigned spare;

		if (broker_mode) {
			snprintf(why, cap, "pool %s's (spare ...) is of the host that runs the machine, and a "
			         "broker runs none", pool);
			return 1;
		}
		if (w->memory_mib == 0u) {
			snprintf(why, cap, "pool %s keeps memory of the host to spare: the machine needs its "
			         "(memory ...)", pool);
			return 1;
		}
		if (host_spare(&total, &spare) == 0 && total < (unsigned long long)w->memory_mib + p->spare_mib) {
			snprintf(why, cap, "the host's whole memory, %uM, is less than the machine's %uM with "
			         "pool %s's %uM to spare", total, w->memory_mib, pool, p->spare_mib);
			return 1;
		}
	}
	return 0;
}

/* Whether `w` can never be had of the pool, whatever is released: said
 * in `why`, so that nothing waits for what will not come. A machine the
 * pool has nothing for is one of these: its spec chooses what it is, and
 * the pool only what it draws on (section 4.12). A want all by name of
 * one kind becomes that kind, so that it stands in that kind's line. */
static int refused(const char *pool, const hull_pool *p, want *w, const char *class_name,
                   char *why, size_t cap)
{
	unsigned used;
	unsigned total;
	unsigned every;
	unsigned boards = 0u;
	unsigned slots = 0u;
	unsigned hosts = 0u;
	unsigned kept = 0u;   /* of those named, what only a name is given */

	if (p->wrong[0] != '\0') {
		snprintf(why, cap, "pool %s in pools.conf: %s", pool, p->wrong);
		return 1;
	}
	for (unsigned i = 0u; i < w->named; i++) {
		const hull_member *m = member_of(p, w->names[i]);

		if (m == NULL) {
			snprintf(why, cap, "pool %s has no member %s", pool, w->names[i]);
			return 1;
		}
		if (m->broken) {
			snprintf(why, cap, "member %s of pool %s is broken: `hull board ls %s`", m->name,
			         pool, pool);
			return 1;
		}
		if (!member_fits(m, w->kind, NULL)) {
			snprintf(why, cap, "member %s of pool %s is a %s", m->name, pool, kind_name(m->kind));
			return 1;
		}
		if (!member_fits(m, w->kind, w->arch)) {
			snprintf(why, cap, "board %s of pool %s is %s, and the machine %s", m->name, pool,
			         m->arch, w->arch);
			return 1;
		}
		for (unsigned k = 0u; k < i; k++)
			if (strcmp(w->names[k], w->names[i]) == 0) {
				snprintf(why, cap, "member %s is named twice", m->name);
				return 1;
			}
		boards += m->kind == HULL_BOARD ? 1u : 0u;
		slots  += m->kind == HULL_SLOT ? 1u : 0u;
		hosts  += m->kind == HULL_HOST ? 1u : 0u;
		kept   += m->by_name ? 1u : 0u;
	}
	/* Named, and all of one kind: a lease of that kind. */
	if (w->kind == WANT_ANY && w->named == w->count && w->named > 0u &&
	    (boards == w->named || slots == w->named || hosts == w->named))
		w->kind = boards == w->named ? WANT_BOARD : hosts == w->named ? WANT_HOST : WANT_SOFTWARE;
	if (w->is_run && w->kind == WANT_SOFTWARE && over_budget(pool, p, w, why, cap))
		return 1;
	if (is_unlimited(p) && w->kind == WANT_HOST) {
		snprintf(why, cap, "pool %s has no hosts to send a run to: (members (host \"NAME\" "
		         "(address \"ssh://HOST\"))) in pools.conf", pool);
		return 1;
	}
	if (is_unlimited(p)) {
		if (w->kind != WANT_BOARD)
			return 0;
		snprintf(why, cap, "pool %s has no boards for a hw machine: (members (board ...)) in "
		         "pools.conf", pool);
		return 1;
	}
	boards = hosts = 0u;
	for (unsigned i = 0u; i < p->count; i++) {
		boards += p->members[i].kind == HULL_BOARD ? 1u : 0u;
		hosts  += p->members[i].kind == HULL_HOST ? 1u : 0u;
	}
	tally(pool, p, w->kind, w->arch, 0, &used, &every);
	tally(pool, p, w->kind, w->arch, 1, &used, &total);
	total += kept;
	if (total == 0u && every > 0u) {
		snprintf(why, cap, "pool %s gives what this asks only by name: `hull reserve %s --member "
		         "NAME`, the names in `hull pool ls %s`", pool, pool, pool);
		return 1;
	}
	if (total == 0u && w->kind == WANT_SOFTWARE && hosts > 0u) {
		snprintf(why, cap, "pool %s is of hosts, and a run is sent to one by `hull run`, a file "
		         "of machines whole where each names that pool", pool);
		return 1;
	}
	if (total == 0u && w->kind == WANT_SOFTWARE) {
		snprintf(why, cap, "pool %s has nothing for a %s machine, only boards: a (capacity N) or "
		         "a (slot ...) of its members in pools.conf", pool,
		         class_name != NULL ? class_name : "software");
		return 1;
	}
	if (total == 0u && w->kind == WANT_HOST) {
		snprintf(why, cap, hosts == 0u ?
		         "pool %s has no hosts to send a run to: (members (host \"NAME\" (address \"ssh://HOST\"))) "
		         "in pools.conf" : "pool %s gives its hosts only by name", pool);
		return 1;
	}
	if (total == 0u && boards == 0u) {
		snprintf(why, cap, "pool %s has no boards for a hw machine: (members (board ...)) in "
		         "pools.conf", pool);
		return 1;
	}
	if (total == 0u && w->arch[0] != '\0') {
		unsigned of_arch = 0u;

		tally(pool, p, w->kind, w->arch, 0, &used, &of_arch);
		for (unsigned i = 0u; i < p->count; i++)
			of_arch += p->members[i].broken && member_fits(&p->members[i], WANT_BOARD, w->arch);
		if (of_arch == 0u) {
			snprintf(why, cap, "pool %s has no board of arch %s: (arch %s) on a (board ...) in "
			         "pools.conf", pool, w->arch, w->arch);
			return 1;
		}
	}
	if (total == 0u) {
		snprintf(why, cap, "every board of pool %s is broken: `hull board ls %s`", pool, pool);
		return 1;
	}
	if (w->count > total) {
		snprintf(why, cap, "pool %s has %u slots, and the lease asks %u", pool, total, w->count);
		return 1;
	}
	return 0;
}

/* Whether a request that came later has to stand behind `first`. Strictly
 * so for what it could take from it; but a request by name wants only
 * that entry, so what asks for another goes past it, and a special entry
 * that is long held does not stop its pool. */
static int competes(const want *first, const want *later)
{
	for (unsigned i = 0u; i < first->named; i++)
		for (unsigned k = 0u; k < later->named; k++)
			if (strcmp(first->names[i], later->names[k]) == 0)
				return 1;
	return first->count > first->named &&
	       (first->kind == WANT_ANY || later->kind == WANT_ANY || first->kind == later->kind);
}

/* How many of `pool`'s requests older than `since` stand before `w`. */
static unsigned ahead_of(const char *pool, const want *w, long long since)
{
	unsigned n = 0u;

	for (unsigned i = 0u; i < MAX_WAITING; i++)
		n += waiters[i].used && strcmp(waiters[i].pool, pool) == 0 && waiters[i].since < since &&
		     competes(&waiters[i].asked, w);
	return n;
}

/* Whether a request older than `since` waits for `name` by name. */
static int named_ahead(const char *pool, const char *name, long long since)
{
	for (unsigned i = 0u; i < MAX_WAITING; i++)
		for (unsigned k = 0u; waiters[i].used && k < waiters[i].asked.named; k++)
			if (waiters[i].since < since && strcmp(waiters[i].pool, pool) == 0 &&
			    strcmp(waiters[i].asked.names[k], name) == 0)
				return 1;
	return 0;
}

/* What `w` takes of the pool now, in `out`: those it names, then the rest
 * in the order the pool fills, the higher priorities first, the unnamed
 * capacity at 0 before a member of 0, so that a member given a lower
 * priority is what is left last. 1, or 0 where the pool cannot. */
static int pick(const char *pool, const hull_pool *p, const want *w, long long since,
                held_member *out, unsigned *out_count)
{
	unsigned needed = w->count - w->named;
	unsigned unnamed = 0u;
	unsigned taken = 0u;
	int      unnamed_done = w->kind == WANT_BOARD || w->kind == WANT_HOST;

	if (!within_budget(pool, p, w, NULL, 0u))
		return 0;
	if (w->kind == WANT_SOFTWARE || w->kind == WANT_ANY) {
		unsigned held = unnamed_held(pool);

		unnamed = is_unlimited(p) ? needed :
		          held < (unsigned)p->capacity ? (unsigned)p->capacity - held : 0u;
	}
	for (unsigned i = 0u; i < w->named; i++) {
		const hull_member *m = member_of(p, w->names[i]);

		if (m == NULL || m->broken || is_held(m->name))
			return 0;
		snprintf(out[taken].name, sizeof out[taken].name, "%s", m->name);
		out[taken++].kind = m->kind;
	}
	for (unsigned i = 0u; needed > 0u && i <= p->count; i++) {
		const hull_member *m = i < p->count ? &p->members[i] : NULL;
		int                by_name = 0;

		if (!unnamed_done && (m == NULL || m->priority <= 0)) {
			unsigned some = unnamed < needed ? unnamed : needed;

			needed -= some;
			unnamed_done = 1;
		}
		if (m == NULL || needed == 0u)
			break;
		for (unsigned k = 0u; k < w->named; k++)
			by_name |= strcmp(w->names[k], m->name) == 0;
		if (by_name || m->by_name || !member_fits(m, w->kind, w->arch) || m->broken ||
		    is_held(m->name) || named_ahead(pool, m->name, since))
			continue;
		snprintf(out[taken].name, sizeof out[taken].name, "%s", m->name);
		out[taken++].kind = m->kind;
		needed--;
	}
	*out_count = taken;
	return needed == 0u;
}

/* What stops `w`, for a person: the entry it names, or the pool's count. */
static void in_use(const char *pool, const hull_pool *p, const want *w, char *text, size_t cap)
{
	unsigned used;
	unsigned total;

	for (unsigned i = 0u; i < w->named; i++)
		if (is_held(w->names[i])) {
			snprintf(text, cap, "%s is held", w->names[i]);
			return;
		}
	tally(pool, p, w->kind, w->arch, 1, &used, &total);
	if ((used < total || is_unlimited(p)) && !within_budget(pool, p, w, text, cap))
		return;
	snprintf(text, cap, "%u of %u in use", used, total);
}

static lease *find_lease(const char *id)
{
	for (unsigned i = 0u; i < MAX_LEASES; i++)
		if (leases[i].used && strcmp(leases[i].id, id) == 0)
			return &leases[i];
	return NULL;
}

/* The machines running under `id`. */
static unsigned under_lease(const char *id)
{
	unsigned n = 0u;

	for (unsigned i = 0u; i < MAX_MACHINES; i++)
		n += machines[i].used && !machines[i].exited && strcmp(machines[i].lease, id) == 0;
	return n;
}

/* The entry of `l` a machine takes, in `member`, "" for an unnamed slot:
 * 1, or 0 where it holds none of that kind no machine of it is on. */
static int lease_entry(const lease *l, int board, char *member, size_t cap)
{
	unsigned unnamed = 0u;

	for (unsigned k = 0u; k < l->held_count; k++) {
		int taken = l->held[k].kind != (board ? HULL_BOARD : HULL_SLOT);

		for (unsigned i = 0u; i < MAX_MACHINES && !taken; i++)
			taken = machines[i].used && !machines[i].exited &&
			        strcmp(machines[i].lease, l->id) == 0 &&
			        strcmp(machines[i].member, l->held[k].name) == 0;
		if (!taken) {
			snprintf(member, cap, "%s", l->held[k].name);
			return 1;
		}
	}
	if (board)
		return 0;
	for (unsigned i = 0u; i < MAX_MACHINES; i++)
		unnamed += machines[i].used && !machines[i].exited &&
		           strcmp(machines[i].lease, l->id) == 0 && machines[i].member[0] == '\0';
	member[0] = '\0';
	return unnamed < l->count - l->held_count;
}

/* A lease's file, written whole and then put in its place. 0, or -1. */
static int save_lease(const lease *l)
{
	char  path[4300];
	char  made[4310];
	FILE *file;
	int   ok;

	if (lease_dir[0] == '\0')
		return -1;
	snprintf(path, sizeof path, "%s/%s", lease_dir, l->id);
	snprintf(made, sizeof made, "%s.new", path);
	if ((file = fopen(made, "we")) == NULL)
		return -1;
	ok = fprintf(file, "pool %s\ncount %u\nuntil %lld\n", l->pool, l->count, l->until) > 0;
	if (l->holder[0] != '\0')
		ok = ok && fprintf(file, "holder %s\nmemory %u\ncpus %u\nrun %d\nclaims %u\n", l->holder,
		                   l->memory_mib, l->cpus, l->run, l->unnamed_claimed) > 0;
	for (unsigned i = 0u; ok && i < l->held_count; i++)
		ok = fprintf(file, "member %s %s %d\n", kind_name(l->held[i].kind),
		             l->held[i].name, l->claimed[i]) > 0;
	ok = fclose(file) == 0 && ok;
	if (!ok || rename(made, path) != 0) {
		unlink(made);
		return -1;
	}
	return 0;
}

/* The leases a core before this one made, from their files. */
static void load_leases(void)
{
	DIR           *dir = lease_dir[0] != '\0' ? opendir(lease_dir) : NULL;
	struct dirent *entry;
	unsigned       n = 0u;

	while (dir != NULL && n < MAX_LEASES && (entry = readdir(dir)) != NULL) {
		char   path[4500];
		char   kind[8];
		FILE  *file;
		lease  l = { 0 };
		size_t length = strlen(entry->d_name);

		if (strncmp(entry->d_name, "lease-", 6u) != 0 || strchr(entry->d_name, '.') != NULL ||
		    length >= sizeof l.id)
			continue;
		snprintf(path, sizeof path, "%s/%s", lease_dir, entry->d_name);
		if ((file = fopen(path, "re")) == NULL)
			continue;
		if (fscanf(file, "pool %63s count %u", l.pool, &l.count) == 2 && l.count > 0u) {
			l.used = 1;
			memcpy(l.id, entry->d_name, length + 1u);
			if (fscanf(file, " until %lld", &l.until) != 1)
				l.until = 0;
			if (fscanf(file, " holder %63s memory %u cpus %u run %d claims %u", l.holder,
			           &l.memory_mib, &l.cpus, &l.run, &l.unnamed_claimed) != 5)
				l.holder[0] = '\0';
			for (int claimed = 0; l.held_count < HULL_POOL_MEMBERS &&
			     fscanf(file, " member %7s %63s %d", kind, l.held[l.held_count].name, &claimed) == 3;
			     l.held_count++) {
				l.held[l.held_count].kind = strcmp(kind, "board") == 0 ? HULL_BOARD :
				                            strcmp(kind, "host") == 0 ? HULL_HOST : HULL_SLOT;
				l.claimed[l.held_count] = claimed != 0;
			}
			leases[n++] = l;
		}
		fclose(file);
	}
	if (dir != NULL)
		closedir(dir);
}

/* Whether a run of `pool` waits already, so that one coming later waits
 * behind it rather than taking a slot that freed for it. */
static unsigned waiting_in(const char *pool)
{
	unsigned n = 0u;

	for (unsigned i = 0u; i < MAX_WAITING; i++)
		n += waiters[i].used && strcmp(waiters[i].pool, pool) == 0;
	return n;
}

/* A waiting run's place in its pool's line, from 1: behind what it could
 * take from, and past what it could not. */
static unsigned place_of(const waiting *w)
{
	return 1u + ahead_of(w->pool, &w->asked, w->since);
}

/* What a wait says on the run's stderr, where a log shows it: the pool,
 * its slots, the run's place, and how long it has waited. */
static void say_waiting(waiting *w)
{
	static hull_pool p;
	char             busy[160] = "";
	char             line[300];
	int              n;

	if (pool_read(w->pool, &p) == 0)
		in_use(w->pool, &p, &w->asked, busy, sizeof busy);
	n = snprintf(line, sizeof line, "hull: waiting for a slot of pool %s: %s, place %u in line, "
	             "waited %llds\n", w->pool, busy, place_of(w),
	             (monotonic_ms() - w->since) / 1000);
	if (n > 0)
		send_data(&clients[w->client], w->ch, 2, (const uint8_t *)line, (size_t)n);
	w->noticed = monotonic_ms();
}

/* A request in its pool's line, `needed` slots, given up after `wait`
 * seconds, or -1 for never: said at once, as each minute after. */
static void wait_in_line(client *c, uint32_t ch, const hull_sexpr_doc *body, const char *pool,
                         const want *asked, long long wait)
{
	waiting *w = NULL;

	for (unsigned i = 0u; i < MAX_WAITING && w == NULL; i++)
		if (!waiters[i].used)
			w = &waiters[i];
	if (w == NULL || (w->body = malloc(body->length)) == NULL) {
		send_error(c, ch, "the core keeps as many requests waiting as it can");
		return;
	}
	memcpy(w->body, body->data, body->length);
	w->used       = 1;
	w->length     = body->length;
	w->client     = (unsigned)(c - clients);
	w->generation = client_generation[w->client];
	w->ch         = ch;
	w->since      = monotonic_ms();
	w->until      = wait > 0 ? w->since + wait * 1000 : 0;
	w->asked      = *asked;
	snprintf(w->pool, sizeof w->pool, "%s", pool);
	say_waiting(w);
}

/* Each request with nothing before it: run where its pool has what it
 * asks, or where that can no longer come, which its handler then refuses;
 * given up where its wait has ended, and said again each minute; and any
 * whose frontend has gone let go of. Again while anything moved, since a
 * run that went may be followed by the next in its line. */
static void admit_waiting(void)
{
	int moved = 1;

	while (moved) {
		long long now = monotonic_ms();

		moved = 0;
		/* Each, wherever it is in its line: gone with its frontend,
		 * given up at its end, or told again that it waits. */
		for (unsigned i = 0u; i < MAX_WAITING; i++) {
			waiting *w = &waiters[i];

			if (!w->used)
				continue;
			if (!clients[w->client].used || client_generation[w->client] != w->generation) {
				free(w->body);
				*w = (waiting){ 0 };
			} else if (w->until != 0 && now >= w->until) {
				char why[200];

				snprintf(why, sizeof why, "no slot of pool %s within %llds", w->pool,
				         (w->until - w->since) / 1000);
				send_error(&clients[w->client], w->ch, why);
				free(w->body);
				*w = (waiting){ 0 };
			} else if (now - w->noticed >= NOTICE_MS) {
				say_waiting(w);
			}
		}
		/* The first in each line, where its pool has a slot now. */
		for (unsigned i = 0u; i < MAX_WAITING && !moved; i++) {
			static hull_pool p;
			static held_member picked[HULL_POOL_MEMBERS];
			waiting          *w = &waiters[i];
			unsigned          count = 0u;
			char              why[300];

			if (!w->used || place_of(w) != 1u)
				continue;
			if (pool_read(w->pool, &p) != 0 ||
			    refused(w->pool, &p, &w->asked, NULL, why, sizeof why) ||
			    pick(w->pool, &p, &w->asked, w->since, picked, &count)) {
				waiting        taken = *w;
				hull_sexpr_doc doc;

				*w = (waiting){ 0 };
				if (hull_sexpr_open(&doc, taken.body, taken.length, HULL_SEXPR_CANONICAL,
				                    NULL) == HULL_SEXPR_OK) {
					admitting = taken.since;
					if (hull_msg_is(&doc, "lease"))
						handle_lease_ask(&clients[taken.client], taken.ch, &doc);
					else
						handle_run(&clients[taken.client], taken.ch, &doc);
					admitting = 0;
				}
				free(taken.body);
				moved = 1;
				/* Put back in its line by what it was handed to, the two
				 * judging its pool apart: looked at again next turn, not
				 * at once, or the core would spin on it for ever. */
				for (unsigned k = 0u; k < MAX_WAITING && moved; k++)
					if (waiters[k].used && waiters[k].client == taken.client &&
					    waiters[k].ch == taken.ch && waiters[k].since == taken.since) {
						fprintf(stderr, "hull core: a run of pool %s was let in and waits again; "
						        "looked at again later\n", taken.pool);
						moved = 0;
					}
			}
		}
	}
}

static void handle_run(client *c, uint32_t ch, const hull_sexpr_doc *body)
{
	hull_sexpr_form    value;
	hull_sexpr_form    plan_form;
	hull_sexpr_doc     plan_doc;
	hull_sexpr_form    machine;
	hull_error         error = { .struct_size = sizeof error };
	const hull_engine *engine = NULL;
	char               id[64];
	char               address[16];
	char               moved_from[64];
	char              *engine_name;
	char              *class_name;
	char              *given;
	char              *dir_given;
	char              *member_given;
	char              *on_disconnect;
	unsigned           generation;
	slot              *s;
	hull_buf           plan;
	hull_sexpr_form    secrets;
	uint8_t           *addressed;
	size_t             addressed_length;
	hull_status        created;
	char               granted_root[72];
	char               pool_name[64];
	char               lease_id[24];
	char               member[64] = "";
	char               broker_lease[24] = "";
	long long          broker_left = 0;
	int                on_board;
	unsigned           memory_mib = 0u;
	unsigned           cpus = 0u;
	unsigned           guaranteed_cpus = 0u;  /* (guaranteed (cpus N)), or 0 */
	int                wants_input;   /* (stdin true) */

	if (!hull_msg_find(body, "machine", &value) || !hull_msg_string(body, &value, id, sizeof id) ||
	    !is_label(id)) {
		send_error(c, ch, "a machine id is a DNS label");
		return;
	}
	s = find_machine(id);
	if (s != NULL && !s->exited) {
		/* One still stopping is said to be: a PC's guest given its grace
		 * takes a while, and "running" sent its user looking for a
		 * machine that was going. */
		send_error(c, ch, strcmp(s->state, "stopping") == 0
		                      ? "a machine of that name is still stopping: start it again "
		                        "once it has stopped"
		                      : "a machine of that name is running");
		return;
	}
	if (!hull_msg_find(body, "plan", &plan_form)) {
		send_error(c, ch, "the run has no plan");
		return;
	}
	plan.data = body->data + plan_form.offset;
	plan.len  = plan_form.extent;
	if (!hull_access_machine(&plan_doc, plan.data, plan.len, &machine)) {
		send_error(c, ch, "the plan is not a plan");
		return;
	}
	wants_input = hull_access_true(&plan_doc, &machine, "stdin");
	/* Its pool's slot, or its place in the pool's line (section 4.12):
	 * before root mode is asked, so that a run that waits is granted and
	 * recorded only once its turn comes. */
	pool_name[0] = '\0';
	lease_id[0]  = '\0';
	{
		hull_sexpr_form top;
		char           *name;

		hull_sexpr_first(&plan_doc, &top);
		name = hull_access_value(&plan_doc, &top, "engine");
		on_board = name != NULL && strcmp(name, "board") == 0;
		free(name);
		if ((name = hull_access_value(&plan_doc, &machine, "memory")) != NULL)
			memory_mib = hull_size_mib(name);
		free(name);
		if ((name = hull_access_value(&plan_doc, &machine, "cpus")) != NULL)
			cpus = (unsigned)strtoul(name, NULL, 10);
		free(name);
		/* What it is guaranteed counts against a pool as what it declares:
		 * the CPUs are its alone while it runs. */
		{
			hull_sexpr_form given;

			if (hull_access_find(&plan_doc, &machine, "guaranteed", &given)) {
				if ((name = hull_access_value(&plan_doc, &given, "cpus")) != NULL)
					guaranteed_cpus = (unsigned)strtoul(name, NULL, 10);
				free(name);
				if ((name = hull_access_value(&plan_doc, &given, "memory")) != NULL &&
				    hull_size_mib(name) > memory_mib)
					memory_mib = hull_size_mib(name);
				free(name);
				if (guaranteed_cpus > cpus)
					cpus = guaranteed_cpus;
			}
		}
	}
	/* What the host lacks no wait brings: said before a pool is asked. */
	{
		char lacks[1000];

		if (hull_access_needs(&plan_doc, &machine, lacks, sizeof lacks) != 0) {
			fprintf(stderr, "hull core: a run is refused: %s\n", lacks);
			send_error(c, ch, lacks);
			return;
		}
	}
	/* Given by a broker, the plan's (under_broker ...): the frontend asked
	 * it, waiting there, so this core neither counts nor waits. Written
	 * down before anything can refuse the run, so that what the broker
	 * gave goes back however this ends. */
	{
		hull_sexpr_form top;
		hull_sexpr_form given_by;

		hull_sexpr_first(&plan_doc, &top);
		if (hull_access_find(&plan_doc, &top, "under_broker", &given_by)) {
			char *url   = hull_access_value(&plan_doc, &given_by, "broker");
			char *lid   = hull_access_value(&plan_doc, &given_by, "id");
			char *left  = hull_access_value(&plan_doc, &given_by, "left");
			char *entry = hull_access_value(&plan_doc, &given_by, "member");
			char *own   = hull_access_value(&plan_doc, &given_by, "own");
			char *pool  = hull_access_value(&plan_doc, &machine, "pool");
			int   fine  = url != NULL && lid != NULL && left != NULL && entry != NULL &&
			              own != NULL && pool != NULL && strlen(lid) < sizeof broker_lease &&
			              strncmp(lid, "lease-", 6u) == 0 && strchr(lid, '/') == NULL &&
			              strlen(entry) < sizeof member;

			if (fine) {
				snprintf(broker_lease, sizeof broker_lease, "%s", lid);
				snprintf(member, sizeof member, "%s", entry);
				snprintf(pool_name, sizeof pool_name, "%s", pool);
				broker_left = strtoll(left, NULL, 10);
				hold_note(id, url, lid, entry, strcmp(own, "1") == 0);
			}
			free(url);
			free(lid);
			free(left);
			free(entry);
			free(own);
			free(pool);
			if (!fine) {
				send_error(c, ch, "the plan's (under_broker ...) is not one");
				return;
			}
		}
	}
	/* Under a lease, `hull run --lease ID`, the plan's (under ID): a slot
	 * of the lease's, its pool's already held, so it neither waits nor
	 * takes another. */
	{
		hull_sexpr_form top;
		char           *id_given;

		hull_sexpr_first(&plan_doc, &top);
		if ((id_given = hull_access_value(&plan_doc, &top, "under")) != NULL) {
			const lease *l    = find_lease(id_given);
			char        *pool = hull_access_value(&plan_doc, &machine, "pool");
			char         why[300] = "";

			if (l == NULL)
				snprintf(why, sizeof why, "no lease %s is held", id_given);
			else if (pool != NULL && strcmp(pool, l->pool) != 0)
				snprintf(why, sizeof why, "lease %s is of pool %s, and the machine names %s",
				         l->id, l->pool, pool);
			else if (under_lease(l->id) >= l->count)
				snprintf(why, sizeof why, "lease %s's %u slots are in use", l->id, l->count);
			else if (!lease_entry(l, on_board, member, sizeof member))
				snprintf(why, sizeof why, "lease %s holds no %s free", l->id,
				         on_board ? "board" : "slot for a software machine");
			else if (on_board) {
				static hull_pool   p;
				const hull_member *board;
				char               arch[72];

				machine_arch(&plan_doc, &machine, arch, sizeof arch);
				if (pool_read(l->pool, &p) == 0 &&
				    (board = member_of(&p, member)) != NULL &&
				    !member_fits(board, WANT_BOARD, arch))
					snprintf(why, sizeof why, "board %s of lease %s is %s, and the machine %s",
					         member, l->id, board->arch, arch);
			} else {
				static hull_pool p;
				want             asked = { .kind = WANT_SOFTWARE, .count = 1u, .is_run = 1,
				                           .memory_mib = memory_mib, .cpus = cpus };
				char             busy[160];

				/* It has its place and neither waits nor takes another, so
				 * a budget spent stops it here: a run past it would spend
				 * what the host does not have. */
				if (pool_read(l->pool, &p) == 0 &&
				    !over_budget(l->pool, &p, &asked, why, sizeof why) &&
				    !within_budget(l->pool, &p, &asked, busy, sizeof busy))
					snprintf(why, sizeof why, "no slot of pool %s: %s", l->pool, busy);
			}
			free(pool);
			free(id_given);
			if (why[0] != '\0') {
				send_error(c, ch, why);
				return;
			}
			snprintf(lease_id, sizeof lease_id, "%s", l->id);
			snprintf(pool_name, sizeof pool_name, "%s", l->pool);
		}
	}
	if (lease_id[0] == '\0' && broker_lease[0] == '\0') {
		char *pool = hull_access_value(&plan_doc, &machine, "pool");

		/* A machine naming no pool is in the user's default, a pool like
		 * any where the file names `default`, and the limit of nothing
		 * where it does not, so what ran before waits for nothing. */
		if (pool == NULL && !on_board) {
			static hull_pool p;

			if (pool_read("default", &p) == 0)
				pool = strdup("default");
		}
		if (pool != NULL) {
			static hull_pool   p;
			static held_member picked[HULL_POOL_MEMBERS];
			want               asked = { .kind = on_board ? WANT_BOARD : WANT_SOFTWARE,
			                             .count = 1u, .is_run = 1 };
			long long          since = admitting != 0 ? admitting : monotonic_ms() + 1;
			unsigned           count = 0u;
			char               why[300];

			snprintf(pool_name, sizeof pool_name, "%s", pool);
			free(pool);
			asked.memory_mib = memory_mib;
			asked.cpus       = cpus;
			if (on_board)
				machine_arch(&plan_doc, &machine, asked.arch, sizeof asked.arch);
			if (pool_read(pool_name, &p) != 0) {
				snprintf(why, sizeof why, "pool %s is not one the user's pools.conf names: "
				         "(pools (%s (capacity N))) in ~/.config/hull/pools.conf",
				         pool_name, pool_name);
				send_error(c, ch, why);
				return;
			}
			if (p.broker[0] != '\0') {
				snprintf(why, sizeof why, "pool %s is a broker's, and this run brought nothing "
				         "of it: `hull run` asks it from where pools.conf says so", pool_name);
				send_error(c, ch, why);
				return;
			}
			/* A guaranteed pool: its runs are, and wait for the user's
			 * CPUs to guarantee, the ceiling /etc/init.d/hull gave them,
			 * where the pool names no (cpus N) of its own. */
			if (p.guaranteed && guaranteed_cpus == 0u && !on_board) {
				snprintf(why, sizeof why, "pool %s is guaranteed: a run in it asks (guaranteed "
				         "(cpus N)), CPUs its own while it runs", pool_name);
				send_error(c, ch, why);
				return;
			}
			if (p.guaranteed && p.cpus == 0u) {
				{
					snprintf(why, sizeof why, "pool %s is guaranteed, and this host gives the user "
					         "no CPUs to guarantee: cpus=N after their name in /etc/hull/users",
					         pool_name);
					send_error(c, ch, why);
					return;
				}
			}
			{
				hull_sexpr_form top;
				char           *class_given;
				int             no;

				hull_sexpr_first(&plan_doc, &top);
				class_given = hull_access_value(&plan_doc, &top, "class");
				no = refused(pool_name, &p, &asked, class_given, why, sizeof why);
				free(class_given);
				if (no) {
					send_error(c, ch, why);
					return;
				}
			}
			if (ahead_of(pool_name, &asked, since) > 0u ||
			    !pick(pool_name, &p, &asked, since, picked, &count)) {
				hull_sexpr_form top;
				char           *text;
				long long       wait = -1;

				hull_sexpr_first(&plan_doc, &top);
				if ((text = hull_access_value(&plan_doc, &top, "wait")) != NULL)
					wait = strtoll(text, NULL, 10);
				free(text);
				if (wait == 0) {
					char busy[160];

					in_use(pool_name, &p, &asked, busy, sizeof busy);
					snprintf(why, sizeof why, "no slot of pool %s: %s, and the run does not "
					         "wait", pool_name, busy);
					send_error(c, ch, why);
					return;
				}
				wait_in_line(c, ch, body, pool_name, &asked, wait);
				return;
			}
			if (count > 0u)
				snprintf(member, sizeof member, "%s", picked[0].name);
		}
	}
	/* Root mode's machine: hull-root grants it, the host's owner having
	 * listed this user, this plan and these fields, and records it, or it
	 * is not run (section 7). */
	{
		char     root_hash[72];
		char    *fields[32];
		unsigned field_count = 0u;
		char     why[1024];
		int      refused = 0;

		if (root_of(&plan_doc, root_hash, sizeof root_hash, fields, &field_count)) {
			char *kept = hull_access_value(&plan_doc, &machine, "on_disconnect");

			/* A root machine ends with its run: kept, a later core would
			 * take it back with no root mode of its own to record its
			 * stop. Refused before hull-root is asked, so nothing is
			 * granted for a run that does not happen. */
			if (kept != NULL && strcmp(kept, "keep") == 0) {
				refused = 1;
				snprintf(why, sizeof why, "a root machine is not kept past its run: "
				         "(on_disconnect keep) and root mode do not go together");
			} else if (root_hash[0] == '\0') {
				refused = 1;
				snprintf(why, sizeof why, "the plan's root mode names no hash");
			} else {
				refused = root_helper("start", root_hash, fields, field_count, why,
				                      sizeof why) != 0;
			}
			free(kept);
		} else {
			root_hash[0] = '\0';
		}
		for (unsigned i = 0u; i < field_count; i++)
			free(fields[i]);
		if (refused) {
			send_error(c, ch, why);
			return;
		}
		snprintf(granted_root, sizeof granted_root, "%s", root_hash);
	}
	{
		hull_sexpr_form top;

		hull_sexpr_first(&plan_doc, &top);
		engine_name = hull_access_value(&plan_doc, &top, "engine");
		class_name  = hull_access_value(&plan_doc, &top, "class");
		given       = hull_access_value(&plan_doc, &top, "address");
		dir_given   = hull_access_value(&plan_doc, &top, "secrets");
		member_given = hull_access_value(&plan_doc, &top, "member");
	}
	if (given != NULL || dir_given != NULL || member_given != NULL) {
		send_error(c, ch, given != NULL ? "a plan's address is the core's to give" :
		                  dir_given != NULL ? "a plan's secrets' directory is the core's to give" :
		                                      "a plan's member is the core's to give");
		free(given);
		free(dir_given);
		free(member_given);
		free(engine_name);
		free(class_name);
		return;
	}
	address_choose(id, address, moved_from);
	for (uint32_t i = 0u; engine_name != NULL && i < registry.count; i++)
		if (strcmp(registry.engines[i]->caps->engine_name, engine_name) == 0)
			engine = registry.engines[i];
	free(engine_name);
	if (engine == NULL || class_name == NULL || strlen(class_name) >= sizeof s->class_name) {
		free(class_name);
		send_error(c, ch, "the plan names no engine this core has");
		return;
	}
	if (engine->ops->create == NULL || engine->ops->start == NULL || engine->ops->stop == NULL ||
	    engine->ops->destroy == NULL) {
		free(class_name);
		send_error(c, ch, "that engine cannot run a machine yet");
		return;
	}

	if (s == NULL) {
		for (unsigned i = 0u; i < MAX_MACHINES && s == NULL; i++)
			if (!machines[i].used)
				s = &machines[i];
		/* Full of live machines, or room made by forgetting one that
		 * has exited. */
		for (unsigned i = 0u; i < MAX_MACHINES && s == NULL; i++)
			if (machines[i].exited)
				s = &machines[i];
		if (s == NULL) {
			free(class_name);
			send_error(c, ch, "the core holds as many machines as it can");
			return;
		}
	}
	/* Followers still reading the machine that held the slot hear what
	 * they had not read as lost, and its exit. */
	for (unsigned i = 0u; s->used && i < s->follower_count; i++) {
		follower *f = &s->followers[i];

		if (f->place.at < s->log.end)
			send_lost(f->client, f->ch, s->log.end - f->place.at);
		if (f->until != FOLLOW_ON)
			send_simple(f->client, "(3:eof", f->ch);
		else
			send_exited(f->client, f->ch, s);
	}
	hull_log_drop(&s->log);
	for (unsigned i = 0u; i < s->named_count; i++)
		free(s->named[i].hosts);
	generation = s->generation + 1u;
	memset(s, 0, sizeof *s);
	s->used            = 1;
	s->generation      = generation;
	s->engine          = engine;
	s->core.slot       = s;
	s->core.generation = generation;
	s->owner     = c;
	snprintf(s->id, sizeof s->id, "%s", id);
	snprintf(s->address, sizeof s->address, "%s", address);
	snprintf(s->class_name, sizeof s->class_name, "%s", class_name);
	snprintf(s->state, sizeof s->state, "creating");
	snprintf(s->pool, sizeof s->pool, "%s", pool_name);
	snprintf(s->lease, sizeof s->lease, "%s", lease_id);
	snprintf(s->member, sizeof s->member, "%s", member);
	snprintf(s->broker_lease, sizeof s->broker_lease, "%s", broker_lease);
	s->broker_end = broker_left > 0 ? monotonic_ms() + broker_left * 1000 : 0;
	/* What a broker gave counts there, and not in this core's own pool. */
	s->memory_mib = broker_lease[0] != '\0' ? 0u : memory_mib;
	s->used_mib   = 0u;
	s->cpus       = broker_lease[0] != '\0' ? 0u : cpus;
	free(class_name);
	/* Its arch, for what is committed of it while it runs; the host's is
	 * said by saying none. */
	{
		char *arch = hull_access_value(&plan_doc, &machine, "arch");

		if (arch != NULL && strcmp(arch, "host") != 0)
			snprintf(s->arch, sizeof s->arch, "%s", arch);
		free(arch);
	}
	on_disconnect = hull_access_value(&plan_doc, &machine, "on_disconnect");
	s->keep = on_disconnect != NULL && strcmp(on_disconnect, "keep") == 0;
	free(on_disconnect);
	{
		const char *wrong = links_of(s, &plan_doc, &machine);

		if (wrong == NULL)
			wrong = named_of(s, &plan_doc, &machine);

		if (wrong != NULL) {
			send_error(c, ch, wrong);
			s->used = 0;
			return;
		}
	}

	addressed = with_address(&plan, address, &addressed_length);
	if (addressed == NULL) {
		send_error(c, ch, "the plan is not a plan");
		s->used = 0;
		return;
	}
	plan.data = addressed;
	plan.len  = addressed_length;
	if (on_board) {
		uint8_t *with = with_member(&plan, member, &addressed_length);

		free(addressed);
		if (with == NULL) {
			send_error(c, ch, "the plan is not a plan");
			s->used = 0;
			return;
		}
		addressed = with;
		plan.data = addressed;
		plan.len  = addressed_length;
	}
	if (hull_access_find(&plan_doc, &machine, "secrets", &secrets)) {
		char        dir[4300];
		const char *why = write_secrets(id, &plan_doc, &secrets, body, dir, sizeof dir);
		uint8_t    *with = why == NULL ? with_secrets(&plan, dir, &addressed_length) : NULL;

		if (why == NULL && with == NULL) {
			why = "the plan is not a plan";
			remove_secrets(id);
		}
		free(addressed);
		if (why != NULL) {
			send_error(c, ch, why);
			s->used = 0;
			return;
		}
		s->secrets = 1;
		addressed = with;
		plan.data = with;
		plan.len  = addressed_length;
	} else if (hull_msg_find(body, "secrets", &value)) {
		free(addressed);
		send_error(c, ch, "the run gives a secret the plan does not name");
		s->used = 0;
		return;
	}
	/* A board's sshd and its key are its own, the holder's word: there is
	 * nothing of the machine's to make for it (section 8.1). */
	if (hull_access_ssh(&plan_doc, &machine) != 0 &&
	    strcmp(engine->caps->engine_name, "board") != 0) {
		char        dir[4300];
		const char *why = write_ssh(id, dir, sizeof dir);
		uint8_t    *with = why == NULL ? with_ssh(&plan, dir, &addressed_length) : NULL;

		if (why == NULL && with == NULL) {
			why = "the plan is not a plan";
			remove_ssh(id);
		}
		free(addressed);
		if (why != NULL) {
			send_error(c, ch, why);
			forget_secrets(s);
			s->used = 0;
			return;
		}
		s->ssh    = 1;
		addressed = with;
		plan.data = with;
		plan.len  = addressed_length;
	}
	snprintf(s->root_hash, sizeof s->root_hash, "%s", granted_root);
	s->stop_ms = stop_grace(plan);
	s->ends_at = time_limit(plan);
	if (s->ends_at != 0)
		s->ends_at += monotonic_ms();
	s->timed_out = 0;
	created = engine->ops->create(&s->core, plan, &s->handle, &error);
	free(addressed);
	if (created != HULL_OK) {
		send_error(c, ch, error.detail != NULL ? error.detail : "create failed");
		forget_air(s);
		forget_secrets(s);
		forget_ssh(s);
		s->used = 0;
		return;
	}
	{
		char why[256];

		if (place_from_plan(s, &plan_doc, &machine, why, sizeof why) != 0) {
			send_error(c, ch, why);
			engine->ops->destroy(&s->core, s->handle, &error);
			forget_air(s);
			forget_secrets(s);
			forget_ssh(s);
			s->handle = NULL;
			s->used   = 0;
			return;
		}
		places_due = 0;           /* the others' tables with it, at once */
	}
	add_follower(s, c, ch, 0u, FOLLOW_ON);
	if (s->follower_count != 0u && s->followers[s->follower_count - 1u].client == c) {
		s->followers[s->follower_count - 1u].holds = 1;
		pthread_mutex_lock(&flow_lock);
		s->made    = 0u;
		s->hold_at = 0u;
		s->holding = 1;
		pthread_mutex_unlock(&flow_lock);
	}
	if (engine->ops->start(&s->core, s->handle, &error) != HULL_OK) {
		send_error(c, ch, error.detail != NULL ? error.detail : "start failed");
		engine->ops->destroy(&s->core, s->handle, &error);
		forget_air(s);
		forget_secrets(s);
		forget_ssh(s);
		s->handle         = NULL;
		s->used           = 0;
		s->follower_count = 0u;
		return;
	}
	keep_machine(s);
	s->stopped_by = NULL;
	s->sampled = monotonic_ms() - SAMPLE_MS + 1000;   /* first a second from now */
	s->sample_cost = 0;
	s->run = hull_runs_begin(s->id, engine->caps->engine_name, s->class_name, &plan_doc, &machine,
	                         (long)c->pid);
	send_started(c, ch, s);
	if (wants_input && takes_input(engine->ops)) {
		const char *why = open_workload(c, ch, s);

		if (why == NULL)
			send_credit(c, ch, INPUT_WINDOW);
		else
			on_log(NULL, 3, why);
	}
	if (moved_from[0] != '\0') {
		char notice[200];
		int  n = snprintf(notice, sizeof notice, "hull: %s's address is machine %s's, so it "
		                  "takes %s, and keeps it\n", s->id, moved_from, s->address);

		/* On the run's stderr, said once, and in the log. */
		send_data(c, ch, 2, (const uint8_t *)notice, (size_t)n);
		notice[n - 1] = '\0';
		on_log(NULL, 2, notice + 6);
	}
}

static slot *named(client *c, uint32_t ch, const hull_sexpr_doc *body)
{
	hull_sexpr_form value;
	char            id[64];
	slot           *s;

	if (!hull_msg_find(body, "machine", &value) || !hull_msg_string(body, &value, id, sizeof id) ||
	    (s = find_machine(id)) == NULL) {
		send_error(c, ch, "no such machine");
		return NULL;
	}
	return s;
}

static void handle_attach(client *c, uint32_t ch, const hull_sexpr_doc *body)
{
	slot *s = named(c, ch, body);

	if (s == NULL)
		return;
	if (s->exited)
		send_exited(c, ch, s);
	else
		add_follower(s, c, ch, s->log.end, FOLLOW_ON);
}

static void handle_logs(client *c, uint32_t ch, const hull_sexpr_doc *body)
{
	hull_sexpr_form value;
	slot           *s = named(c, ch, body);
	int             follow;

	if (s == NULL)
		return;
	follow = hull_msg_find(body, "follow", &value) && hull_sexpr_is(body, &value, "true");
	/* What the log holds, read as a follower reads it; to its end now,
	 * or on to the exit. */
	add_follower(s, c, ch, s->log.start, follow ? FOLLOW_ON : s->log.end);
}

/* A run of `c`'s own of the machine a stop names, still in its pool's line,
 * taken out of it: left there it would start once a slot came, after it was
 * told to stop. Whether there was one; the stop is refused, the run ended. */
static int stop_waiting(client *c, uint32_t ch, const hull_sexpr_doc *body)
{
	hull_sexpr_form value;
	char            id[64];

	if (!hull_msg_find(body, "machine", &value) || !hull_msg_string(body, &value, id, sizeof id))
		return 0;
	for (unsigned i = 0u; i < MAX_WAITING; i++) {
		waiting       *w = &waiters[i];
		hull_sexpr_doc doc;
		char           waits[64];
		uint32_t       run;

		if (!w->used || &clients[w->client] != c || client_generation[w->client] != w->generation ||
		    hull_sexpr_open(&doc, w->body, w->length, HULL_SEXPR_CANONICAL, NULL) != HULL_SEXPR_OK ||
		    !hull_msg_is(&doc, "run") || !hull_msg_find(&doc, "machine", &value) ||
		    !hull_msg_string(&doc, &value, waits, sizeof waits) || strcmp(waits, id) != 0)
			continue;
		run = w->ch;
		free(w->body);
		*w = (waiting){ 0 };
		fprintf(stderr, "hull core: %s: stopped while it waited for a slot of its pool\n", id);
		send_error(c, ch, "it waits for a slot of its pool, and waits no more");
		send_error(c, run, "stopped while waiting for a slot of its pool");
		return 1;
	}
	return 0;
}

static void handle_stop(client *c, uint32_t ch, const hull_sexpr_doc *body)
{
	hull_sexpr_form value;
	long long       timeout;
	slot           *s;

	if (stop_waiting(c, ch, body) || (s = named(c, ch, body)) == NULL)
		return;
	timeout = -1;
	if (hull_msg_find(body, "timeout_ms", &value) && !hull_msg_long(body, &value, &timeout)) {
		send_error(c, ch, "timeout_ms is a number");
		return;
	}
	/* -1, as a caller that named none says: the machine's own grace. */
	if (timeout < 0)
		timeout = s->stop_ms;
	if (s->exited) {
		send_simple(c, "(4:done", ch);
		return;
	}
	if (s->stop_count < MAX_STOPS)
		s->stops[s->stop_count++] = (follower){ .client = c, .ch = ch };
	stop_for(s, timeout > 600000 ? 600000 : (int)timeout, "stopped");
}

/* A command in a running machine; the request itself is the engine's
 * exec_spec, being canonical already. */
/* `(key n)` of `record`, as a size: 1 to 65535, minimal decimal. */
static int dimension(const hull_sexpr_doc *body, const hull_sexpr_form *record, const char *key,
                     long long *out)
{
	hull_sexpr_form entry;
	hull_sexpr_form name;
	hull_sexpr_form value;

	return hull_access_find(body, record, key, &entry) &&
	       hull_sexpr_child(body, &entry, &name) && hull_sexpr_next(body, &name, &value) &&
	       hull_msg_long(body, &value, out) && *out >= 1 && *out <= 65535;
}

/* An exec's `(tty false)`, or a terminal of a size it can be. */
static int terminal_ok(const hull_sexpr_doc *body)
{
	hull_sexpr_form tty;
	long long       n;

	if (!hull_msg_find(body, "tty", &tty))
		return 0;
	return tty.kind == HULL_SEXPR_ATOM ||
	       (dimension(body, &tty, "cols", &n) && dimension(body, &tty, "rows", &n));
}

/* An exec, or with `dial` a connection to one of the machine's ports,
 * which is a stream as an exec is: from here on the two are one. */
static void handle_exec(client *c, uint32_t ch, const hull_sexpr_doc *body, int dial)
{
	hull_error             error = { .struct_size = sizeof error };
	hull_stream           *stream = NULL;
	exec_entry            *x = NULL;
	slot                  *s = named(c, ch, body);
	const hull_engine_ops *ops;
	hull_sexpr_form        value;
	long long              port = 0;
	hull_buf               spec;
	hull_status            status;

	if (s == NULL)
		return;
	ops = s->engine->ops;
	/* Into a root machine, recorded first, or not at all (section 7). */
	if (s->root_hash[0] != '\0' && !s->exited) {
		char why[1024];

		if (root_helper("exec", s->root_hash, NULL, 0u, why, sizeof why) != 0) {
			send_error(c, ch, why);
			return;
		}
	}
	if (s->exited || s->handle == NULL) {
		send_error(c, ch, "the machine is not running");
		return;
	}
	if (!dial && !terminal_ok(body)) {
		send_error(c, ch, "a window is 1 to 65535 in each direction");
		return;
	}
	if (dial && (!hull_msg_find(body, "port", &value) || !hull_msg_long(body, &value, &port) ||
	             port < 1 || port > 65535)) {
		send_error(c, ch, "a port is 1 to 65535");
		return;
	}
	if (dial && (ops->struct_size < offsetof(hull_engine_ops, dial) + sizeof ops->dial ||
	             ops->dial == NULL)) {
		send_error(c, ch, "that engine's machines have no ports of their own");
		return;
	}
	if ((!dial && ops->exec == NULL) || ops->stream_write == NULL || ops->stream_eof == NULL ||
	    ops->stream_close == NULL) {
		send_error(c, ch, "that engine cannot exec yet");
		return;
	}
	if (exec_on(c, ch) != NULL) {
		send_error(c, ch, "that channel is in use");
		return;
	}
	for (unsigned i = 0u; i < MAX_EXECS && x == NULL; i++)
		if (!execs[i].used)
			x = &execs[i];
	if (x == NULL) {
		send_error(c, ch, "the core runs as many commands as it can");
		return;
	}
	spec.data = body->data;
	spec.len  = body->length;
	pthread_mutex_lock(&flow_lock);
	*x = (exec_entry){ .used = 1, .client = c, .ch = ch, .machine = s };
	adopting = x;
	pthread_mutex_unlock(&flow_lock);
	if (dial)
		status = ops->dial(&s->core, s->handle, (uint16_t)port, &stream, &error);
	else
		status = ops->exec(&s->core, s->handle, spec, &stream, &error);
	pthread_mutex_lock(&flow_lock);
	adopting = NULL;
	/* Held to the window from here, as the exec is had: opened only
	 * once its input's writer ran, what the reader read in between was
	 * never held back, 167936 bytes on 65536 of credit at a load of 199.
	 * Not during exec() itself, where a reader held for credit would be
	 * one a failing engine joins. */
	if (status == HULL_OK) {
		x->stream      = stream;
		x->output_open = 1;
	} else
		*x = (exec_entry){ 0 };
	pthread_mutex_unlock(&flow_lock);
	if (status != HULL_OK) {
		send_error(c, ch, error.detail != NULL ? error.detail : "exec failed");
		return;
	}
	if (begin_input(x) != 0) {
		send_error(c, ch, "the core cannot take the command's input");
		return;
	}
	send_started(c, ch, s);
	send_credit(c, ch, INPUT_WINDOW);
}

/* An exec's stdin, and its end, for the writer. More than the frontend
 * has credit for is refused; once the command's input has closed, what
 * comes is dropped and its credit given straight back. */
static void handle_input(client *c, uint32_t ch, const hull_sexpr_doc *body, int eof)
{
	hull_sexpr_form buf;
	exec_entry     *x = exec_on(c, ch);
	const char     *refusal = NULL;
	size_t          n;

	if (x == NULL) {
		/* The end of an input crossing the command's own is no fault, and
		 * an error said after `exited` was taken for the command's: a
		 * ready command that had answered was said not to have run. */
		if (!eof)
			send_error(c, ch, "no command on that channel");
		return;
	}
	if (!eof && !hull_msg_find(body, "buf", &buf))
		return;
	n = eof ? 0u : buf.content_length;
	if (n > x->credit) {
		send_error(c, ch, "more input than its credit");
		return;
	}
	x->credit -= n;
	pthread_mutex_lock(&x->lock);
	if (x->input_ended) {
		refusal = "input after its end";
	} else if (eof) {
		x->input_ended = 1;
	} else if (x->input_closed) {
		x->written += n;
	} else {
		for (size_t i = 0u, at = (x->head + x->queued) % INPUT_WINDOW; i < n; i++) {
			x->input[at] = body->data[buf.content + i];
			at = at + 1u == INPUT_WINDOW ? 0u : at + 1u;
		}
		x->queued += n;
	}
	pthread_cond_signal(&x->more);
	pthread_mutex_unlock(&x->lock);
	if (refusal != NULL)
		send_error(c, ch, refusal);
}

/* More of an exec's output the frontend will take. Credit for a command
 * that has ended is not news: it crossed the exit on its way. */
static void handle_credit(client *c, uint32_t ch, const hull_sexpr_doc *body)
{
	hull_sexpr_form value;
	exec_entry     *x = exec_on(c, ch);
	long long       n = 0;
	int             over = 0;

	if (!hull_msg_find(body, "bytes", &value) || !hull_msg_long(body, &value, &n) || n <= 0) {
		send_error(c, ch, "credit is a number of bytes");
		return;
	}
	if (x == NULL)
		return;
	pthread_mutex_lock(&flow_lock);
	if ((unsigned long long)n > x->held) {
		over = 1;
	} else {
		x->held -= (size_t)n;
		pthread_cond_broadcast(&flow_room);
	}
	pthread_mutex_unlock(&flow_lock);
	if (over)
		send_error(c, ch, "more credit than it was sent");
}

/* Credit for what the writers have written, and word of an input that
 * has closed, once. */
static void give_credit(void)
{
	for (unsigned i = 0u; i < MAX_EXECS; i++) {
		exec_entry *x = &execs[i];
		size_t      n;
		int         input_closed;

		if (!x->used || x->closed)
			continue;
		pthread_mutex_lock(&x->lock);
		n = x->written;
		x->written = 0u;
		input_closed = x->input_closed;
		pthread_mutex_unlock(&x->lock);
		/* A workload's closed stdin is its own affair, as a pipe's: an error
		 * on a run's channel is the run's end. */
		if (input_closed && !x->told_closed && !x->workload) {
			x->told_closed = 1;
			send_error(x->client, x->ch, "the command's input has closed");
		}
		if (n > 0u) {
			x->credit += n;
			send_credit(x->client, x->ch, n);
		}
	}
}

/* The signals a frontend may forward, by the names B.3 uses. */
static const struct {
	const char *name;
	int         number;
} forwardable[] = {
	{ "HUP", SIGHUP }, { "INT", SIGINT }, { "QUIT", SIGQUIT }, { "TERM", SIGTERM },
	{ "USR1", SIGUSR1 }, { "USR2", SIGUSR2 }, { "KILL", SIGKILL },
};

/* The `(signal NAME)` of a request as a number, or 0 for one the core
 * does not forward. */
static int signal_number(const hull_sexpr_doc *body)
{
	hull_sexpr_form value;

	if (hull_msg_find(body, "signal", &value))
		for (unsigned i = 0u; i < sizeof forwardable / sizeof forwardable[0]; i++)
			if (hull_sexpr_is(body, &value, forwardable[i].name))
				return forwardable[i].number;
	return 0;
}

/* An exec's terminal resized, or a signal for it. Neither is answered
 * unless it is refused. */
static void handle_control(client *c, uint32_t ch, const hull_sexpr_doc *body, int winch)
{
	hull_error      error = { .struct_size = sizeof error };
	hull_sexpr_form value;
	exec_entry     *x = exec_on(c, ch);
	const hull_engine_ops *ops;
	hull_status     status;

	if (x == NULL || x->workload) {
		send_error(c, ch, "no command on that channel");
		return;
	}
	ops = x->machine->engine->ops;
	if (winch) {
		long long cols = 0;
		long long rows = 0;

		if (!hull_msg_find(body, "cols", &value) || !hull_msg_long(body, &value, &cols) ||
		    !hull_msg_find(body, "rows", &value) || !hull_msg_long(body, &value, &rows) ||
		    cols < 1 || cols > 65535 || rows < 1 || rows > 65535) {
			send_error(c, ch, "a window is 1 to 65535 in each direction");
			return;
		}
		if (ops->resize == NULL) {
			send_error(c, ch, "that engine cannot resize a terminal");
			return;
		}
		status = ops->resize(&x->machine->core, x->stream, (int)rows, (int)cols, &error);
	} else {
		int number = signal_number(body);

		if (number == 0) {
			send_error(c, ch, "not a signal the core forwards");
			return;
		}
		if (ops->signal == NULL) {
			send_error(c, ch, "that engine cannot signal a command");
			return;
		}
		status = ops->signal(&x->machine->core, x->machine->handle, x->stream, number, &error);
	}
	if (status != HULL_OK)
		send_error(c, ch, error.detail != NULL ? error.detail : "refused");
}

/* A signal for a machine's workload, through its engine; `done` once it
 * is sent. What the workload does with it is the workload's, and an exit
 * reaches whoever follows the machine, as any exit does. */
static void handle_kill(client *c, uint32_t ch, const hull_sexpr_doc *body)
{
	hull_error error = { .struct_size = sizeof error };
	slot      *s = named(c, ch, body);
	int        number;

	if (s == NULL)
		return;
	number = signal_number(body);
	if (number == 0) {
		send_error(c, ch, "not a signal the core forwards");
	} else if (s->exited || s->handle == NULL) {
		send_error(c, ch, "the machine is not running");
	} else if (s->engine->ops->signal == NULL) {
		send_error(c, ch, "that engine cannot signal a machine");
	} else if (wake_machine(s), s->engine->ops->signal(&s->core, s->handle, NULL, number,
	                                                   &error) != HULL_OK) {
		send_error(c, ch, error.detail != NULL ? error.detail : "refused");
	} else {
		send_simple(c, "(4:done", ch);
	}
}

/* `hull pause` and `hull unpause`: every process of a running machine
 * stopped where it is, or let go on; answered `done`. */
static void handle_pause(client *c, uint32_t ch, const hull_sexpr_doc *body, int paused)
{
	hull_error             error = { .struct_size = sizeof error };
	slot                  *s = named(c, ch, body);
	const hull_engine_ops *ops;

	if (s == NULL)
		return;
	ops = s->engine->ops;
	if (s->exited || s->handle == NULL) {
		send_error(c, ch, "the machine is not running");
	} else if (ops->struct_size < offsetof(hull_engine_ops, pause) + sizeof ops->pause ||
	           ops->pause == NULL) {
		send_error(c, ch, "that engine cannot pause a machine");
	} else if (s->paused == paused) {
		send_error(c, ch, paused ? "the machine is paused already" : "the machine is not paused");
	} else if (ops->pause(&s->core, s->handle, paused, &error) != HULL_OK) {
		send_error(c, ch, error.detail != NULL ? error.detail : "refused");
	} else {
		s->paused = paused;
		snprintf(s->state, sizeof s->state, "%s", paused ? "paused" : "running");
		send_simple(c, "(4:done", ch);
	}
}

/* A machine's power cut by its engine, its guest told nothing: `hull
 * stop --power-cut` (project.md section 3.15). Its end is reported as any
 * machine's. */
static void handle_power_cut(client *c, uint32_t ch, const hull_sexpr_doc *body)
{
	hull_error             error = { .struct_size = sizeof error };
	slot                  *s = named(c, ch, body);
	const hull_engine_ops *ops;

	if (s == NULL)
		return;
	ops = s->engine->ops;
	if (s->exited || s->handle == NULL)
		send_error(c, ch, "the machine is not running");
	else if (ops->struct_size < offsetof(hull_engine_ops, power_cut) + sizeof ops->power_cut ||
	         ops->power_cut == NULL)
		send_error(c, ch, "that engine has no power to cut: hull stop ends it");
	else if (ops->power_cut(&s->core, s->handle, &error) != HULL_OK)
		send_error(c, ch, error.detail != NULL ? error.detail : "refused");
	else {
		s->stopped_by = "power cut";   /* its end is an event, seen after this */
		send_simple(c, "(4:done", ch);
	}
}

/* A sleeping machine's guest woken by its engine. */
static void handle_wake(client *c, uint32_t ch, const hull_sexpr_doc *body)
{
	hull_error             error = { .struct_size = sizeof error };
	slot                  *s = named(c, ch, body);
	const hull_engine_ops *ops;

	if (s == NULL)
		return;
	ops = s->engine->ops;
	if (s->exited || s->handle == NULL)
		send_error(c, ch, "the machine is not running");
	else if (ops->struct_size < offsetof(hull_engine_ops, wake) + sizeof ops->wake ||
	         ops->wake == NULL)
		send_error(c, ch, "that engine has no guest that sleeps");
	else if (ops->wake(&s->core, s->handle, &error) != HULL_OK)
		send_error(c, ch, error.detail != NULL ? error.detail : "refused");
	else
		send_simple(c, "(4:done", ch);
}

/* What the host spends on a machine, or with `guest` what it spends inside:
 * CPU, storage io and memory, as its engine measures them. NULL, or why
 * not. */
static const char *measure_machine(slot *s, int guest, long long values[5])
{
	static const char *const keys[] = { "cpu", "io", "memory" };
	static hull_error error;
	hull_buf          out = { NULL, 0u };
	hull_sexpr_doc    stats;
	hull_status     (*measure)(hull_core *, hull_machine *, hull_buf *, hull_error *);

	error = (hull_error){ .struct_size = sizeof error };
	if (s->exited || s->handle == NULL)
		return "the machine is not running";
	measure = guest ? s->engine->ops->guest_stats : s->engine->ops->stats;
	if (measure == NULL)
		return guest ? "that engine has no view of a machine from inside" :
		               "that engine does not measure a machine";
	if (measure(&s->core, s->handle, &out, &error) != HULL_OK)
		return error.detail != NULL ? error.detail : "refused";
	if (hull_sexpr_open(&stats, out.data, out.len, HULL_SEXPR_CANONICAL, NULL) != HULL_SEXPR_OK ||
	    !hull_msg_is(&stats, "stats"))
		return "the engine's stats are not (stats ...)";
	for (unsigned i = 0u; i < 3u; i++) {
		hull_sexpr_form value;

		if (!hull_msg_find(&stats, keys[i], &value) || !hull_msg_long(&stats, &value, &values[i]))
			return "the engine's stats lack a figure";
	}
	values[3] = values[4] = 0;
	{
		hull_sexpr_form value;

		if (hull_msg_find(&stats, "disk", &value))
			(void)hull_msg_long(&stats, &value, &values[3]);
		if (hull_msg_find(&stats, "disk_of", &value))
			(void)hull_msg_long(&stats, &value, &values[4]);
	}
	return NULL;
}

/* Each running machine's usage into its run's record, where it was last
 * measured `age` ms ago: the core's own look every SAMPLE_MS, for the
 * highest an ended one had, and a fresher one for who asks. What a look
 * costs is spaced a hundred times as far, so that a machine of thousands
 * of processes does not take the core with it. */
static void sample_usage(long long age)
{
	for (unsigned i = 0u; i < MAX_MACHINES; i++) {
		slot     *s = &machines[i];
		long long values[5];
		long long began = monotonic_ms();

		if (!s->used || s->exited || s->run == 0 ||
		    began - s->sampled < (s->sample_cost * 100 > age ? s->sample_cost * 100 : age))
			continue;
		if (measure_machine(s, 0, values) == NULL) {
			hull_runs_usage(s->run, values[0], values[2], values[3], values[4]);
			/* Its scratch is memory too. */
			s->used_mib = (unsigned)((values[2] + values[3]) >> 20);
		}
		s->sampled = monotonic_ms();
		s->sample_cost = s->sampled - began;
	}
}

/* What the host spends on a running machine, as its engine measures it:
 * the engine's `(stats (cpu n) (io n) (memory n))`, on this channel. */
static void handle_stats(client *c, uint32_t ch, const hull_sexpr_doc *body)
{
	static const char *const opens[] = { "(3:cpu", ")(2:io", ")(6:memory" };
	slot           *s = named(c, ch, body);
	hull_sexpr_form value;
	hull_msg        m = { 0 };
	long long       values[5];
	const char     *why;

	if (s == NULL)
		return;
	why = measure_machine(s, hull_msg_find(body, "guest", &value) && hull_sexpr_is(body, &value, "true"),
	                      values);
	if (why != NULL) {
		send_error(c, ch, why);
		return;
	}
	hull_msg_raw(&m, "(5:stats");
	hull_msg_channel(&m, ch);
	for (unsigned i = 0u; i < 3u; i++) {
		hull_msg_raw(&m, opens[i]);
		hull_msg_number(&m, values[i]);
	}
	hull_msg_raw(&m, "))");
	send_to(c, &m);
}

/* --- segments (Appendix D) ---------------------------------------------------- */

/* A probability, 0 to 1, as a decimal atom. */
static int probability(const hull_sexpr_doc *body, const hull_sexpr_form *value, double *out)
{
	char  text[32];
	char *end;

	if (!hull_msg_string(body, value, text, sizeof text) || text[0] < '0' || text[0] > '9')
		return 0;
	errno = 0;
	*out = strtod(text, &end);
	return errno == 0 && *end == '\0' && *out >= 0.0 && *out <= 1.0;
}

/* A count from 0 to `most`, as a minimal decimal atom. */
static int whole_count(const hull_sexpr_doc *body, const hull_sexpr_form *value, long long most,
                 uint64_t *out)
{
	long long n;

	if (!hull_msg_long(body, value, &n) || n < 0 || n > most)
		return 0;
	*out = (uint64_t)n;
	return 1;
}

/* `impair`'s `(impairment ...)` entry as the switch takes it: NULL, or
 * what is wrong with it. */
static const char *impairment_of(const hull_sexpr_doc *body, const hull_sexpr_form *entry,
                                 hull_impairment *m)
{
	hull_sexpr_form item;
	int             more;

	memset(m, 0, sizeof *m);
	if (entry->kind != HULL_SEXPR_LIST || !hull_sexpr_child(body, entry, &item))
		return "an impairment is a list";
	for (more = hull_sexpr_next(body, &item, &item); more;
	     more = hull_sexpr_next(body, &item, &item)) {
		hull_sexpr_form key;
		hull_sexpr_form value;
		uint64_t        n = 0u;
		char            name[16];

		if (item.kind != HULL_SEXPR_LIST || !hull_sexpr_child(body, &item, &key) ||
		    !hull_msg_string(body, &key, name, sizeof name) ||
		    !hull_sexpr_next(body, &key, &value))
			return "an impairment's entry is (key value)";
		if (strcmp(name, "down") == 0) {
			if (!hull_sexpr_is(body, &value, "true"))
				return "down is true";
			m->down = 1;
		} else if (strcmp(name, "loss") == 0 || strcmp(name, "duplicate") == 0 ||
		           strcmp(name, "corrupt") == 0 || strcmp(name, "reorder") == 0) {
			double *to = name[0] == 'l' ? &m->loss : name[0] == 'd' ? &m->duplicate :
			             name[0] == 'c' ? &m->corrupt : &m->reorder;

			if (!probability(body, &value, to))
				return "a probability is from 0 to 1";
		} else if (strcmp(name, "correlation") == 0) {
			if (!probability(body, &value, &m->correlation) || m->correlation >= 1.0)
				return "a correlation is from 0 to below 1";
		} else if (strcmp(name, "distribution") == 0) {
			if (hull_sexpr_is(body, &value, "normal"))
				m->distribution = HULL_DELAY_NORMAL;
			else if (hull_sexpr_is(body, &value, "pareto"))
				m->distribution = HULL_DELAY_PARETO;
			else if (hull_sexpr_is(body, &value, "uniform"))
				m->distribution = HULL_DELAY_UNIFORM;
			else
				return "a distribution is uniform, normal or pareto";
		} else if (strcmp(name, "gemodel") == 0) {
			/* (gemodel (bad_loss 1-h)? (good_loss 1-k)? (p p) (r r)?),
			 * with netem's defaults: r is 1-p, 1-h is 1, 1-k is 0. */
			static const char *const parts[] = { "bad_loss", "good_loss", "p", "r" };
			double *to[4] = { &m->bad_loss, &m->good_loss, &m->p, &m->r };
			int     given[4] = { 0, 0, 0, 0 };

			for (int go = 1; go; go = hull_sexpr_next(body, &value, &value)) {
				hull_sexpr_form part;
				hull_sexpr_form number;
				unsigned        k;

				if (value.kind != HULL_SEXPR_LIST || !hull_sexpr_child(body, &value, &part) ||
				    !hull_sexpr_next(body, &part, &number))
					return "gemodel is (p n) and maybe (r n), (bad_loss n) and (good_loss n)";
				for (k = 0u; k < 4u && !hull_sexpr_is(body, &part, parts[k]); k++)
					;
				if (k == 4u || given[k] || !probability(body, &number, to[k]))
					return "gemodel is (p n) and maybe (r n), (bad_loss n) and (good_loss n), "
					       "each from 0 to 1";
				given[k] = 1;
			}
			if (!given[2])
				return "gemodel needs its p";
			if (!given[0])
				m->bad_loss = 1.0;
			if (!given[3])
				m->r = 1.0 - m->p;
			m->gemodel = 1;
		} else if (strcmp(name, "delay") == 0 || strcmp(name, "jitter") == 0 ||
		           strcmp(name, "mtu") == 0 || strcmp(name, "limit") == 0) {
			/* A minute's delay, a jumbo frame, netem's own bound. */
			long long most = name[0] == 'm' ? 65535 : name[0] == 'l' ? 65536 : 60000;

			if (!whole_count(body, &value, most, &n))
				return name[0] == 'm' ? "an mtu is at most 65535" :
				       name[0] == 'l' ? "a limit is at most 65536 frames" :
				                        "a delay or a jitter is at most 60000 ms";
			if (name[0] == 'd')
				m->delay_ms = (unsigned)n;
			else if (name[0] == 'j')
				m->jitter_ms = (unsigned)n;
			else if (name[0] == 'm')
				m->mtu = (unsigned)n;
			else
				m->limit = (unsigned)n;
		} else if (strcmp(name, "rate") == 0 || strcmp(name, "seed") == 0) {
			if (!whole_count(body, &value, LLONG_MAX, name[0] == 'r' ? &m->rate : &m->seed))
				return "a rate in bits a second, or a seed, is a whole number";
		} else {
			return "an impairment has no such key";
		}
		if (hull_sexpr_next(body, &value, &value) && strcmp(name, "gemodel") != 0)
			return "an impairment's entry is (key value)";
	}
	if (m->jitter_ms > m->delay_ms)
		return "a jitter is at most its delay";
	return NULL;
}

/* "OFFSET:HEX" into an offset and bytes: a byte offset from 0 to 65535,
 * a colon, and an even run of hex. NULL, or what is wrong. */
static const char *offset_hex(const char *text, unsigned *offset, unsigned char *out,
                              unsigned *len)
{
	const char *colon = strchr(text, ':');
	char       *end;
	long        off;
	size_t      n;
	size_t      k;

	if (colon == NULL)
		return "match and set are \"OFFSET:HEX\"";
	off = strtol(text, &end, 10);
	if (end != colon || off < 0 || off > 65535)
		return "match and set offsets are 0 to 65535";
	n = strlen(colon + 1);
	if (n == 0u || n % 2u != 0u || n / 2u > 32u)
		return "match and set take 1 to 32 bytes of hex";
	for (k = 0u; k < n; k++)
		if (!isxdigit((unsigned char)colon[1 + k]))
			return "match and set hex is hex digits";
	for (k = 0u; k < n; k += 2u) {
		unsigned byte;

		sscanf(colon + 1 + k, "%2x", &byte);
		out[k / 2u] = (unsigned char)byte;
	}
	*offset = (unsigned)off;
	*len    = (unsigned)(n / 2u);
	return NULL;
}

/* `tamper`'s `(fault ...)` entry as the switch takes it: NULL, or what
 * is wrong with it. Every value is one atom; match and set are
 * "OFFSET:HEX". */
static const char *tamper_of(const hull_sexpr_doc *body, const hull_sexpr_form *entry,
                             hull_tamper *t)
{
	hull_sexpr_form item;
	int             more;

	memset(t, 0, sizeof *t);
	if (entry->kind != HULL_SEXPR_LIST || !hull_sexpr_child(body, entry, &item))
		return "a fault is a list";
	for (more = hull_sexpr_next(body, &item, &item); more;
	     more = hull_sexpr_next(body, &item, &item)) {
		hull_sexpr_form key;
		hull_sexpr_form value;
		uint64_t        n = 0u;
		char            name[12];

		if (item.kind != HULL_SEXPR_LIST || !hull_sexpr_child(body, &item, &key) ||
		    !hull_msg_string(body, &key, name, sizeof name) ||
		    !hull_sexpr_next(body, &key, &value))
			return "a fault's entry is (key value)";
		if (strcmp(name, "match") == 0 || strcmp(name, "set") == 0) {
			char        text[80];
			const char *wrong;

			if (!hull_msg_string(body, &value, text, sizeof text))
				return "match and set are \"OFFSET:HEX\"";
			wrong = name[0] == 'm' ? offset_hex(text, &t->match_offset, t->match, &t->match_length)
			                       : offset_hex(text, &t->set_offset, t->set, &t->set_length);
			if (wrong != NULL)
				return wrong;
		} else if (strcmp(name, "drop") == 0 || strcmp(name, "rewrite") == 0 ||
		           strcmp(name, "flip") == 0 || strcmp(name, "replay") == 0) {
			double *to = name[0] == 'd' ? &t->drop : name[0] == 'r' && name[1] == 'e' &&
			             name[2] == 'w' ? &t->rewrite : name[0] == 'f' ? &t->flip : &t->replay;

			if (!probability(body, &value, to))
				return "a probability is from 0 to 1";
		} else if (strcmp(name, "copies") == 0 || strcmp(name, "every") == 0) {
			if (!whole_count(body, &value, name[0] == 'c' ? 1000 : 60000, &n))
				return "copies is at most 1000, every at most 60000 ms";
			if (name[0] == 'c')
				t->copies = (unsigned)n;
			else
				t->every_ms = (unsigned)n;
		} else {
			return "a fault has no such key";
		}
		if (hull_sexpr_next(body, &value, &value))
			return "a fault's entry is (key value)";
	}
	if (t->set_length != 0u && t->rewrite == 0.0)
		return "a set needs a rewrite probability";
	return NULL;
}

static void handle_impair(client *c, uint32_t ch, const hull_sexpr_doc *body)
{
	hull_sexpr_form value;
	hull_impairment impairment;
	const char     *wrong = NULL;
	char            name[512];
	char            machine[64];
	char            direction[8];
	char            why[256];

	if (!hull_msg_find(body, "name", &value) || !hull_msg_string(body, &value, name, sizeof name) ||
	    !hull_msg_find(body, "machine", &value) ||
	    !hull_msg_string(body, &value, machine, sizeof machine) ||
	    (strcmp(machine, "*") != 0 && !is_label(machine)) ||
	    !hull_msg_find(body, "direction", &value) ||
	    !hull_msg_string(body, &value, direction, sizeof direction) ||
	    (strcmp(direction, "in") != 0 && strcmp(direction, "out") != 0)) {
		send_error(c, ch, "impair names a segment, a machine or *, and in or out");
		return;
	}
	if (!hull_msg_find(body, "impairment", &value) ||
	    (wrong = impairment_of(body, &value, &impairment)) != NULL) {
		send_error(c, ch, wrong != NULL ? wrong : "impair carries an impairment");
		return;
	}
	if (hull_segment_impair(name, strcmp(machine, "*") == 0 ? NULL : machine,
	                        strcmp(direction, "in") == 0 ? HULL_SEGMENT_IN : HULL_SEGMENT_OUT,
	                        &impairment, why, sizeof why) != 0) {
		send_error(c, ch, why);
		return;
	}
	send_simple(c, "(4:done", ch);
}

static void handle_tamper(client *c, uint32_t ch, const hull_sexpr_doc *body)
{
	hull_sexpr_form value;
	hull_tamper     fault;
	const char     *wrong = NULL;
	char            name[512];
	char            machine[64];
	char            direction[8];
	char            why[256];

	if (!hull_msg_find(body, "name", &value) || !hull_msg_string(body, &value, name, sizeof name) ||
	    !hull_msg_find(body, "machine", &value) ||
	    !hull_msg_string(body, &value, machine, sizeof machine) ||
	    (strcmp(machine, "*") != 0 && !is_label(machine)) ||
	    !hull_msg_find(body, "direction", &value) ||
	    !hull_msg_string(body, &value, direction, sizeof direction) ||
	    (strcmp(direction, "in") != 0 && strcmp(direction, "out") != 0)) {
		send_error(c, ch, "tamper names a segment, a machine or *, and in or out");
		return;
	}
	if (!hull_msg_find(body, "fault", &value) ||
	    (wrong = tamper_of(body, &value, &fault)) != NULL) {
		send_error(c, ch, wrong != NULL ? wrong : "tamper carries a fault");
		return;
	}
	if (hull_segment_tamper(name, strcmp(machine, "*") == 0 ? NULL : machine,
	                        strcmp(direction, "in") == 0 ? HULL_SEGMENT_IN : HULL_SEGMENT_OUT,
	                        &fault, why, sizeof why) != 0) {
		send_error(c, ch, why);
		return;
	}
	send_simple(c, "(4:done", ch);
}

static void handle_inject(client *c, uint32_t ch, const hull_sexpr_doc *body)
{
	hull_sexpr_form value;
	unsigned char   frame[65600];
	char            name[512];
	char            machine[64];
	char            hex[131200];
	long long       count = 1;
	long long       every = 0;
	long long       size = 0;
	long long       seed = 0;
	size_t          length = 0u;
	int             randomize;
	char            why[256];

	if (!hull_msg_find(body, "name", &value) || !hull_msg_string(body, &value, name, sizeof name)) {
		send_error(c, ch, "inject names a segment");
		return;
	}
	machine[0] = '*';
	machine[1] = '\0';
	if (hull_msg_find(body, "machine", &value) &&
	    (!hull_msg_string(body, &value, machine, sizeof machine) ||
	     (strcmp(machine, "*") != 0 && !is_label(machine)))) {
		send_error(c, ch, "inject names a machine or *");
		return;
	}
	if ((hull_msg_find(body, "count", &value) && !hull_msg_long(body, &value, &count)) ||
	    (hull_msg_find(body, "every", &value) && !hull_msg_long(body, &value, &every)) ||
	    (hull_msg_find(body, "seed", &value) && !hull_msg_long(body, &value, &seed)) ||
	    count < 0 || count > 1000000000 || every < 0 || every > 60000) {
		send_error(c, ch, "inject's count, every and seed are whole numbers");
		return;
	}
	randomize = hull_msg_find(body, "size", &value);
	if (randomize) {
		if (!hull_msg_long(body, &value, &size) || size < 14 || size > 65600) {
			send_error(c, ch, "a flood's size is 14 to 65600 bytes");
			return;
		}
	} else if (count != 0 && hull_msg_find(body, "frame", &value)) {
		size_t n;
		size_t k;

		if (!hull_msg_string(body, &value, hex, sizeof hex) || (n = strlen(hex)) < 28u ||
		    n % 2u != 0u || n / 2u > sizeof frame) {
			send_error(c, ch, "a frame is 14 to 65600 bytes of hex");
			return;
		}
		for (k = 0u; k < n; k++)
			if (!isxdigit((unsigned char)hex[k])) {
				send_error(c, ch, "a frame is hex digits");
				return;
			}
		for (k = 0u; k < n; k += 2u) {
			unsigned byte;

			sscanf(hex + k, "%2x", &byte);
			frame[k / 2u] = (unsigned char)byte;
		}
		length = n / 2u;
	} else if (count != 0) {
		send_error(c, ch, "inject takes a frame of hex, or a size for random bytes");
		return;
	}
	if (hull_segment_inject(name, strcmp(machine, "*") == 0 ? NULL : machine, frame, length,
	                        randomize, (unsigned)size, (uint64_t)count, (unsigned)every,
	                        (uint64_t)seed, why, sizeof why) != 0) {
		send_error(c, ch, why);
		return;
	}
	send_simple(c, "(4:done", ch);
}

/*
 * What the radios of machine RX hear on air NAME (section 8, Airs): `signals`
 * is `TX[/N]=DBM ...`, each a machine on the air, or its radio N, at DBM, -127
 * to 0. Sent as one air frame toward RX's port, again each second for an
 * agent that missed it, replacing what RX was told before. The transmitter's
 * NIC is named by the address the engine gave it, drawn from its plan as
 * the engine draws it: its address, air-NAME, and its place after the plan's
 * segments.
 */
static int send_signals(const char *name, const char *machine, char *signals, char *why, size_t cap)
{
	char            segment[90];
	unsigned char   frame[15 + 8u * 64u];
	size_t          length = 15u;
	char           *save = NULL;

	snprintf(segment, sizeof segment, "air-%s", name);
	memset(frame, 0xff, 6u);
	memset(frame + 6, 0, 6u);
	frame[12] = 0x88u;  /* HULL_AIR_ETHERTYPE, agent/air.h */
	frame[13] = 0xb5u;
	frame[14] = 2u;     /* HULL_AIR_SIGNAL */
	for (char *word = strtok_r(signals, " ", &save); word != NULL; word = strtok_r(NULL, " ", &save)) {
		char       *equals = strchr(word, '=');
		char       *slash;
		char       *end;
		long        dbm;
		unsigned    index = 255u;
		slot       *tx;

		if (equals == NULL || length + 8u > sizeof frame) {
			snprintf(why, cap, equals == NULL ? "air's signals are TX[/N]=DBM" : "air names 64 radios at most");
			return -1;
		}
		*equals = '\0';
		dbm = strtol(equals + 1, &end, 10);
		if (*end != '\0' || dbm < -127 || dbm > 0) {
			snprintf(why, cap, "a signal is -127 to 0 dBm");
			return -1;
		}
		if ((slash = strchr(word, '/')) != NULL) {
			*slash = '\0';
			index = (unsigned)strtoul(slash + 1, &end, 10);
			if (*end != '\0' || index > 7u) {
				snprintf(why, cap, "a machine's radio is 0 to 7");
				return -1;
			}
		}
		if ((tx = find_machine(word)) != NULL)
			hull_access_segment_mac(tx->address, segment, tx->plan_segments, frame + length);
		else {
			snprintf(why, cap, "no machine %.64s is running", word);
			return -1;
		}
		frame[length + 6u] = (unsigned char)index;
		frame[length + 7u] = (unsigned char)(signed char)dbm;
		length += 8u;
	}
	/* Ethernet's shortest, an entry's worth of zeros being no radio. */
	if (length < 60u) {
		memset(frame + length, 0, 60u - length);
		length = 60u;
	}
	/* What it was told before goes, then this, now and each second. */
	if (hull_segment_inject(segment, machine, NULL, 0u, 0, 0u, 0u, 0u, 0u, why, cap) != 0 ||
	    hull_segment_inject(segment, machine, frame, length, 0, 0u, 1000000000u, 1000u, 0u, why, cap) != 0)
		return -1;
	return 0;
}

/*
 * A record of an air (`hull air NAME record FILE [lines=N]`, section 8.2):
 * each table the places send, a line each, `MS RX X Y TX=DBM...` -- the
 * milliseconds since the record began, the receiver, where it stood, what
 * it heard -- so that a test reads after a run where a station roamed, not
 * only that it did. Lines of other kinds begin with their kind's word, so
 * that a reader of the tables alone, which takes lines beginning with a
 * digit, reads them as before: `step MS UTC [late=MS]` before each step's
 * lines, its wall-clock time and how late it ran; `link MS RX TX ...`
 * after each table, each link's parts; `mark MS UTC TEXT`, a test's own;
 * `wall MS X1 Y1 X2 Y2 DB` and `walls MS none`. The core writes the file,
 * as the user, by its whole path; `lines` of it, a hundred thousand where
 * none is given.
 */
#define MAX_RECORDS      8
#define RECORD_LINES     100000ull
#define RECORD_LINES_MAX 10000000ull

typedef struct {
	char               air[80];
	char               path[4096];
	FILE              *file;
	long long          began_ms;
	unsigned long long left;
	int                stepped;   /* this step's `step` line written */
} air_record;

static air_record records[MAX_RECORDS];

static air_record *record_of(const char *air)
{
	for (unsigned i = 0u; i < MAX_RECORDS; i++)
		if (records[i].file != NULL && strcmp(records[i].air, air) == 0)
			return &records[i];
	return NULL;
}

static void end_record(air_record *r, const char *why)
{
	if (fclose(r->file) != 0)
		fprintf(stderr, "hull core: air %s: its record %s did not close: %s\n", r->air, r->path, strerror(errno));
	else if (why != NULL)
		fprintf(stderr, "hull core: air %s: its record %s ended: %s\n", r->air, r->path, why);
	r->file = NULL;
}

/* The wall clock, UTC to the millisecond: 2026-12-24T01:02:03.456Z. */
static void utc_now(char *text, size_t cap)
{
	struct timespec now;
	struct tm       parts;

	size_t          at;

	clock_gettime(CLOCK_REALTIME, &now);
	gmtime_r(&now.tv_sec, &parts);
	at = strftime(text, cap, "%Y-%m-%dT%H:%M:%S", &parts);
	snprintf(text + at, cap - at, ".%03dZ", (int)(now.tv_nsec / 1000000L));
}

/* One line into `r`, as the count of its lines allows. */
static void record_write(air_record *r, const char *line)
{
	if (fputs(line, r->file) < 0 || fflush(r->file) != 0) {
		end_record(r, strerror(errno));
		return;
	}
	if (--r->left == 0u)
		end_record(r, "its lines were written");
}

/* How late the step being taken ran, past when it was due. */
static long long step_late_ms;

/* `step MS UTC [late=MS]`, once in a step, before its first line. */
static void record_step(air_record *r, long long now)
{
	char line[128];
	char utc[40];
	int  at;

	if (r->stepped)
		return;
	r->stepped = 1;
	utc_now(utc, sizeof utc);
	at = snprintf(line, sizeof line, "step %lld %s", now - r->began_ms, utc);
	if (step_late_ms > 100)
		snprintf(line + at, sizeof line - (size_t)at, " late=%lld", step_late_ms);
	strcat(line, "\n");
	record_write(r, line);
}

static void record_line(const char *name, const char *machine, const char *signals)
{
	air_record      *r = record_of(name);
	hull_places_link links[64];
	double           x = 0.0, y = 0.0;
	long long        now = monotonic_ms();
	char             line[HULL_PLACES_TABLE + 160];   /* its time, name and place before the table */
	int              n;

	if (r == NULL)
		return;
	if (hull_places_where(name, machine, now, &x, &y) != 0)
		return;
	record_step(r, now);
	if ((r = record_of(name)) == NULL)
		return;
	snprintf(line, sizeof line, "%lld %s %.1f %.1f %s\n", now - r->began_ms, machine, x, y, signals);
	record_write(r, line);
	/* Each link's parts at the place just written, unrounded. */
	n = hull_places_links(name, machine, now, links, 64u);
	for (int i = 0; i < n && (r = record_of(name)) != NULL; i++) {
		snprintf(line, sizeof line, "link %lld %s %s d=%.1f tx=%.0f loss=%.1f shadow=%+.1f walls=%.1f "
		         "fading=%+.1f dbm=%.1f\n", now - r->began_ms, machine, links[i].tx, links[i].distance_m,
		         links[i].tx_dbm, links[i].loss_db, links[i].shadow_db, links[i].walls_db, links[i].fading_db,
		         links[i].dbm);
		record_write(r, line);
	}
}

/* A step that ran late, said on the core's log at most every ten seconds
 * with how many were since: at a load of 150 it may be every step. */
static void places_late(long long now)
{
	static long long said_ms = -10000;
	static unsigned  since;

	since++;
	if (now - said_ms < 10000)
		return;
	fprintf(stderr, "hull core: the places' step ran %lld ms past due, %u late since this was last said\n",
	        step_late_ms, since);
	said_ms = now;
	since = 0u;
}

/* A step of the places beginning: no record's `step` line written yet. */
static void places_stepping(long long now)
{
	(void)now;
	for (unsigned i = 0u; i < MAX_RECORDS; i++)
		records[i].stepped = 0;
}

/* And ended: a step that ran late says so in every record, though it
 * changed no table. */
static void places_stepped(long long now)
{
	if (step_late_ms <= 100)
		return;
	for (unsigned i = 0u; i < MAX_RECORDS; i++)
		if (records[i].file != NULL)
			record_step(&records[i], now);
}

/* `wall MS X1 Y1 X2 Y2 DB`, or `walls MS none` where `wall` is NULL. */
static void record_wall(const char *name, const double *wall)
{
	air_record *r = record_of(name);
	char        line[256];

	if (r == NULL)
		return;
	if (wall == NULL)
		snprintf(line, sizeof line, "walls %lld none\n", monotonic_ms() - r->began_ms);
	else
		snprintf(line, sizeof line, "wall %lld %.2f %.2f %.2f %.2f %.1f\n", monotonic_ms() - r->began_ms,
		         wall[0], wall[1], wall[2], wall[3], wall[4]);
	record_write(r, line);
}

/* `record PATH LINES` begins one, an empty path ends it. */
static int air_record_command(const char *name, const char *path, const char *lines, char *why, size_t cap)
{
	air_record        *r = record_of(name);
	unsigned long long n = RECORD_LINES;
	char              *end;
	int                fd;

	if (path[0] == '\0') {
		if (r == NULL) {
			snprintf(why, cap, "air %.64s has no record", name);
			return -1;
		}
		end_record(r, NULL);
		return 0;
	}
	if (path[0] != '/') {
		snprintf(why, cap, "a record is named by its whole path");
		return -1;
	}
	if (lines[0] != '\0' && ((n = strtoull(lines, &end, 10)) == 0u || *end != '\0' || n > RECORD_LINES_MAX)) {
		snprintf(why, cap, "a record's lines are 1 to %llu", RECORD_LINES_MAX);
		return -1;
	}
	if (r != NULL) {
		snprintf(why, cap, "air %.64s is recorded already, into %.120s", name, r->path);
		return -1;
	}
	for (unsigned i = 0u; i < MAX_RECORDS && r == NULL; i++)
		if (records[i].file == NULL)
			r = &records[i];
	if (r == NULL) {
		snprintf(why, cap, "%d airs are recorded already, the most at once", MAX_RECORDS);
		return -1;
	}
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0644);
	if (fd < 0 || (r->file = fdopen(fd, "w")) == NULL) {
		snprintf(why, cap, "%.200s: %s", path, strerror(errno));
		if (fd >= 0)
			close(fd);
		return -1;
	}
	snprintf(r->air, sizeof r->air, "%s", name);
	snprintf(r->path, sizeof r->path, "%s", path);
	r->began_ms = monotonic_ms();
	r->left = n;
	r->stepped = 0;
	{
		double   walls[64][5];
		unsigned count = hull_places_walls(name, walls, 64u);
		char     utc[40];

		utc_now(utc, sizeof utc);
		fprintf(r->file, "# hull air %s: MS RX X Y TX=DBM...\n"
		        "# began %s; MS counts from then, on the core's monotonic clock\n"
		        "# step MS UTC [late=MS]: a step of the places, its wall-clock time, and late= where it ran\n"
		        "#   more than 100 ms past due; the tables and links after it are that step's\n"
		        "# link MS RX TX d=M tx=DBM loss=DB shadow=DB walls=DB fading=DB dbm=DBM: after RX's table,\n"
		        "#   each link's parts, dbm = tx - loss + shadow - walls + fading, before rounding\n"
		        "# mark MS UTC TEXT: hull air %s mark TEXT\n"
		        "# wall MS X1 Y1 X2 Y2 DB: a wall placed; walls MS none: all taken away\n", name, utc, name);
		for (unsigned i = 0u; i < count && i < 64u; i++)
			record_wall(name, walls[i]);
	}
	fprintf(stderr, "hull core: air %s: recorded into %s, %llu lines at most\n", name, path, n);
	hull_places_retell(name);
	return 0;
}

/* `mark MS UTC TEXT` into air `name`'s record. 0, or -1 with why. */
static int air_mark(const char *name, const char *text, char *why, size_t cap)
{
	air_record *r = record_of(name);
	char        line[1200];
	char        utc[40];

	if (r == NULL) {
		snprintf(why, cap, "air %.64s has no record to mark", name);
		return -1;
	}
	for (const char *at = text; *at != '\0'; at++)
		if ((unsigned char)*at < ' ' || *at == 0x7f) {
			snprintf(why, cap, "a mark is one line of text");
			return -1;
		}
	utc_now(utc, sizeof utc);
	snprintf(line, sizeof line, "mark %lld %s %s\n", monotonic_ms() - r->began_ms, utc, text);
	record_write(r, line);
	return 0;
}

/*
 * `hull air NAME where MACHINE`: where it stands now and the leg it is on,
 * then each link it is in, either way, weighed from where each stands at
 * that same moment with the last step's fading -- the record's `link`
 * lines without their time -- into `text`.
 */
static int air_where(const char *name, const char *machine, char *text, size_t cap, char *why, size_t why_cap)
{
	hull_places_spot spot;
	hull_places_link links[64];
	long long        now = monotonic_ms();
	size_t           at;
	int              n;

	if (hull_places_spot_of(name, machine, now, &spot) != 0) {
		snprintf(why, why_cap, "%.64s is not placed on air %.64s", machine, name);
		return -1;
	}
	at = (size_t)snprintf(text, cap, "place %s %.1f %.1f tx=%.0f", machine, spot.x, spot.y, spot.tx_dbm);
	if (spot.left_s > 0.0)
		at += (size_t)snprintf(text + at, cap - at, " to %.1f %.1f in=%.1f legs=%u", spot.to_x, spot.to_y,
		                       spot.left_s, spot.legs_after);
	else if (spot.walk_waiting != 0u)
		at += (size_t)snprintf(text + at, cap - at, " walk=%u", spot.walk_waiting);
	at += (size_t)snprintf(text + at, cap - at, "\n");
	/* What it hears, then what each other hears of it. */
	n = hull_places_links(name, machine, now, links, 64u);
	for (int i = 0; i < n && at + 256u < cap; i++)
		at += (size_t)snprintf(text + at, cap - at, "link %s %s d=%.1f tx=%.0f loss=%.1f shadow=%+.1f "
		                       "walls=%.1f fading=%+.1f dbm=%.1f\n", machine, links[i].tx, links[i].distance_m,
		                       links[i].tx_dbm, links[i].loss_db, links[i].shadow_db, links[i].walls_db,
		                       links[i].fading_db, links[i].dbm);
	{
		const char *others[64];
		unsigned    count = 0u;

		for (int i = 0; i < n && count < 64u; i++)
			others[count++] = links[i].tx;
		for (unsigned k = 0u; k < count; k++) {
			hull_places_link back[64];
			int              m = hull_places_links(name, others[k], now, back, 64u);

			for (int i = 0; i < m && at + 256u < cap; i++)
				if (strcmp(back[i].tx, machine) == 0)
					at += (size_t)snprintf(text + at, cap - at, "link %s %s d=%.1f tx=%.0f loss=%.1f "
					                       "shadow=%+.1f walls=%.1f fading=%+.1f dbm=%.1f\n", others[k],
					                       machine, back[i].distance_m, back[i].tx_dbm, back[i].loss_db,
					                       back[i].shadow_db, back[i].walls_db, back[i].fading_db,
					                       back[i].dbm);
		}
	}
	return 0;
}

/* Whether `machine` has a port on segment `key`. */
static int has_port(const char *key, const char *machine)
{
	hull_segment_counts ports[64];
	int                 count = hull_segment_counts_of(key, ports, 64u);

	for (int i = 0; i < count && i < 64; i++)
		if (!ports[i].gone && strcmp(ports[i].machine, machine) == 0)
			return 1;
	return 0;
}

/* A placed machine's table, worked out by places.c: sent as `signal` is,
 * into the air's record as it is. One refused is tried again (-1), as what
 * refused it may go: a machine it names has ended, or the segment holds the
 * most injectors it can. That is said once, in the core's log and to the
 * machine's user on its stderr, since its radios hear everyone at -50 dBm,
 * a room away, until a table comes. 0 where it is done with. */
static int tell_places(const char *name, const char *machine, const char *signals, int last)
{
	char table[HULL_PLACES_TABLE];
	char why[256];
	char lora[90];
	slot *s = find_machine(machine);

	snprintf(table, sizeof table, "%s", signals);
	if (send_signals(name, machine, table, why, sizeof why) == 0) {
		if (s != NULL)
			s->table_unsent = 0;
		record_line(name, machine, signals);
		return 0;
	}
	/* Its port on air-NAME not there: a machine whose WiFi has not joined
	 * yet, tried again at the next step (places.c) -- unless it is a LoRa
	 * board on lora-NAME, which has no WiFi segment to be told on and whose
	 * frames are weighed as they cross lora-NAME (core/segment.c). */
	if (strcmp(why, "no machine is on that segment") == 0 || strcmp(why, "that machine is not on the segment") == 0) {
		snprintf(lora, sizeof lora, "lora-%s", name);
		if (has_port(lora, machine)) {
			record_line(name, machine, signals);
			return 0;
		}
		if (!last)
			return -1;
		fprintf(stderr, "hull core: air %s: %s's table from places not sent in 30 s, given up until it "
		        "changes: %s\n", name, machine, why);
		record_line(name, machine, signals);
		return -1;
	}
	if (s != NULL && !s->table_unsent) {
		char line[500];
		int  n = snprintf(line, sizeof line, "hull: air %s: the signals by its place do not reach this machine, "
		                  "whose radios hear every other at -50 dBm meanwhile: %s\n", name, why);

		s->table_unsent = 1;
		say_in_log(s, line, n < (int)sizeof line ? (size_t)n : sizeof line - 1u);
		fprintf(stderr, "hull core: air %s: %s's table from places not sent, tried again for 30 s: %s\n", name,
		        machine, why);
	}
	if (!last)
		return -1;
	fprintf(stderr, "hull core: air %s: %s's table from places not sent in 30 s, given up until it changes: %s\n",
	        name, machine, why);
	record_line(name, machine, signals);
	return -1;
}

/*
 * Each GNSS receiver's second (section 8.2): its NMEA said into its line,
 * a fix where its machine is placed on its air and status V where it is
 * not, the time the host's UTC. When it should be called again: at the
 * next whole second of the host's clock, or -1 where there are none.
 */
static long long gnss_step(void)
{
	static long long said;    /* the second said last */
	struct timespec  now;
	long long        utc_ms, wait;
	int              due;

	clock_gettime(CLOCK_REALTIME, &now);
	utc_ms = (long long)now.tv_sec * 1000ll + now.tv_nsec / 1000000;
	due = hull_gnss_second(utc_ms, &said, &wait);
	pthread_mutex_lock(&gnss_lock);
	for (unsigned i = 0u; due && i < gnss_count; i++) {
		hull_gnss_fix fix;
		char          text[1024];
		size_t        n;

		/* Where it was at the second the fix is stamped with, though the
		 * loop came to it late. */
		(void)hull_places_gnss(gnss[i].air, gnss[i].id, monotonic_ms() - utc_ms % 1000ll, &fix);
		fix.utc_ms = utc_ms / 1000ll * 1000ll;
		if ((n = hull_gnss_sentences(&fix, text, sizeof text)) != 0u &&
		    hull_line_say(gnss[i].line, text, n) != 0)
			fprintf(stderr, "hull core: %s: its GNSS receiver's line %s is gone; its NMEA is not said\n",
			        gnss[i].id, gnss[i].line);
	}
	if (gnss_count == 0u)
		wait = -1;
	pthread_mutex_unlock(&gnss_lock);
	return wait < 0 ? -1 : monotonic_ms() + wait;
}

/*
 * `hull air NAME signal RX ...`, `place MACHINE X Y [tx=DBM]`, `move
 * MACHINE X Y SECONDS` and `model [exponent=N] [loss=DB]` (section 8.2):
 * by hand, or by where the machines are; `wall X1 Y1 X2 Y2 DB` and `walls`
 * (none) between them; `record`, `mark TEXT` into it, and `where MACHINE`,
 * answered `air` with the text.
 */
/* `hull air NAME channels` (section 8.2, air time): each channel the air's
 * radios have sent on, by frequency, with the frames it carried, the air
 * time they took and waited for it, and those it dropped, full. */
static void air_channels(client *c, uint32_t ch, const char *name)
{
	static const char *const names[] = { "busy_us", "dropped", "frames", "freq", "waited_us" };
	hull_air_channel channels[16];
	hull_msg         m = { 0 };
	char             segment[90];
	int              n;

	snprintf(segment, sizeof segment, "air-%s", name);
	n = hull_segment_air_channels(segment, channels, sizeof channels / sizeof channels[0]);
	if (n < 0) {
		send_error(c, ch, "no machine is on that air");
		return;
	}
	hull_msg_raw(&m, "(8:channels");
	hull_msg_channel(&m, ch);
	for (int i = 0; i < n; i++) {
		uint64_t of[5] = { channels[i].busy_us, channels[i].dropped, channels[i].frames,
		                   channels[i].freq, channels[i].waited_us };

		hull_msg_raw(&m, "(7:channel");
		for (unsigned k = 0u; k < 5u; k++) {
			hull_msg_raw(&m, "(");
			hull_msg_text(&m, names[k]);
			hull_msg_number(&m, (long long)of[k]);
			hull_msg_raw(&m, ")");
		}
		hull_msg_raw(&m, ")");
	}
	hull_msg_raw(&m, ")");
	send_to(c, &m);
}

static void handle_air(client *c, uint32_t ch, const hull_sexpr_doc *body)
{
	hull_sexpr_form value;
	char            name[80];
	char            machine[64] = "";
	char            signals[HULL_PLACES_TABLE] = "";
	char            how[16] = "signal";
	char            numbers[1024] = "";
	char            why[256];
	double          a = 0.0, b = 0.0, d = 0.0;
	int             n;

	if (!hull_msg_find(body, "name", &value) || !hull_msg_string(body, &value, name, sizeof name) ||
	    !is_label(name)) {
		send_error(c, ch, "air names an air");
		return;
	}
	if (hull_msg_find(body, "how", &value) && !hull_msg_string(body, &value, how, sizeof how)) {
		send_error(c, ch, "air's how is signal, place, move, model, record, channels, origin, where, mark, wall or walls");
		return;
	}
	if (hull_msg_find(body, "numbers", &value) && !hull_msg_string(body, &value, numbers, sizeof numbers)) {
		send_error(c, ch, "air's numbers are text");
		return;
	}
	if (strcmp(how, "channels") == 0) {
		air_channels(c, ch, name);
		return;
	}
	if (strcmp(how, "model") != 0 && strcmp(how, "record") != 0 && strcmp(how, "origin") != 0 &&
	    strcmp(how, "mark") != 0 && strcmp(how, "wall") != 0 && strcmp(how, "walls") != 0 &&
	    (!hull_msg_find(body, "machine", &value) || !hull_msg_string(body, &value, machine, sizeof machine) ||
	     !is_label(machine))) {
		send_error(c, ch, "air names the machine");
		return;
	}
	if (strcmp(how, "where") == 0) {
		static char text[HULL_PLACES_WHERE];
		hull_msg    m = { 0 };

		if (air_where(name, machine, text, sizeof text, why, sizeof why) != 0) {
			send_error(c, ch, why);
			return;
		}
		hull_msg_raw(&m, "(3:air");
		hull_msg_channel(&m, ch);
		hull_msg_raw(&m, "(4:text");
		hull_msg_text(&m, text);
		hull_msg_raw(&m, "))");
		send_to(c, &m);
		return;
	}
	if (strcmp(how, "mark") == 0) {
		char text[1024] = "";

		if (!hull_msg_find(body, "text", &value) || !hull_msg_string(body, &value, text, sizeof text)) {
			send_error(c, ch, "air's mark is a line of text, 1000 bytes at most");
			return;
		}
		if (air_mark(name, text, why, sizeof why) != 0) {
			send_error(c, ch, why);
			return;
		}
		send_simple(c, "(4:done", ch);
		return;
	}
	if (strcmp(how, "wall") == 0 || strcmp(how, "walls") == 0) {
		double wall[5];

		if (strcmp(how, "walls") == 0) {
			hull_places_walls_clear(name);
			record_wall(name, NULL);
			fprintf(stderr, "hull core: air %s: its walls taken away\n", name);
		} else if (sscanf(numbers, "%lf %lf %lf %lf %lf", &wall[0], &wall[1], &wall[2], &wall[3], &wall[4]) != 5) {
			send_error(c, ch, "wall is X1 Y1 X2 Y2 DB");
			return;
		} else if (hull_places_wall(name, wall[0], wall[1], wall[2], wall[3], wall[4], why, sizeof why) != 0) {
			send_error(c, ch, why);
			return;
		} else {
			record_wall(name, wall);
			fprintf(stderr, "hull core: air %s: a wall from %.2f %.2f to %.2f %.2f, %.1f dB\n", name, wall[0],
			        wall[1], wall[2], wall[3], wall[4]);
		}
		places_due = 0;           /* every link weighed again, at once */
		send_simple(c, "(4:done", ch);
		return;
	}
	if (strcmp(how, "record") == 0) {
		char path[4096] = "";
		char lines[32] = "";

		if ((hull_msg_find(body, "path", &value) && !hull_msg_string(body, &value, path, sizeof path)) ||
		    (hull_msg_find(body, "lines", &value) && !hull_msg_string(body, &value, lines, sizeof lines))) {
			send_error(c, ch, "air's record is a path and a count of lines");
			return;
		}
		if (air_record_command(name, path, lines, why, sizeof why) != 0) {
			send_error(c, ch, why);
			return;
		}
		places_due = 0;           /* every table at once, into the record */
		send_simple(c, "(4:done", ch);
		return;
	}
	if (strcmp(how, "origin") == 0) {
		double lat = 0.0, lon = 0.0, alt = 0.0;

		if (sscanf(numbers, "%lf %lf %lf", &lat, &lon, &alt) < 2) {
			send_error(c, ch, "origin is LAT LON [ALT]");
			return;
		}
		if (hull_places_origin(name, lat, lon, alt, why, sizeof why) != 0) {
			send_error(c, ch, why);
			return;
		}
		fprintf(stderr, "hull core: air %s: its origin at %.7f %.7f, %.1f m\n", name, lat, lon, alt);
		send_simple(c, "(4:done", ch);
		return;
	}
	if (strcmp(how, "place") == 0 || strcmp(how, "move") == 0 || strcmp(how, "model") == 0) {
		int failed;

		n = sscanf(numbers, "%lf %lf %lf", &a, &b, &d);
		if (strcmp(how, "place") == 0) {
			if (find_machine(machine) == NULL) {
				snprintf(why, sizeof why, "no machine %.64s is running", machine);
				send_error(c, ch, why);
				return;
			}
			failed = n < 2 ? (snprintf(why, sizeof why, "place is X Y [TX_DBM]"), -1)
			               : hull_places_set(name, machine, a, b, n == 3 ? d : 20.0, why, sizeof why);
		} else if (strcmp(how, "move") == 0) {
			/* Legs, X Y SECONDS each, one after another. */
			double   legs[3 * 17];
			unsigned count = 0u;
			char    *at = numbers;
			char    *end;

			while (count < 3u * 17u) {
				double v = strtod(at, &end);

				if (end == at)
					break;
				legs[count++] = v;
				at = end;
			}
			at += strspn(at, " ");
			failed = count == 0u || count % 3u != 0u || *at != '\0'
			         ? (snprintf(why, sizeof why, "move is X Y SECONDS, a leg each, 17 at most"), -1)
			         : hull_places_move(name, machine, legs, count / 3u, monotonic_ms(), why, sizeof why);
		} else {
			double             shadow = 0.0, fading = 0.0;
			unsigned long long seed = 1ull;

			n = sscanf(numbers, "%lf %lf %lf %lf %llu", &a, &b, &shadow, &fading, &seed);
			failed = n < 2 ? (snprintf(why, sizeof why, "model is EXPONENT LOSS_DB [SHADOW FADING SEED]"), -1)
			               : hull_places_model(name, a, b, shadow, fading, seed, why, sizeof why);
		}
		if (failed != 0) {
			send_error(c, ch, why);
			return;
		}
		places_due = 0;           /* stepped at once */
		send_simple(c, "(4:done", ch);
		return;
	}
	if (hull_msg_find(body, "signals", &value) && !hull_msg_string(body, &value, signals, sizeof signals)) {
		send_error(c, ch, "air's signals are TX[/N]=DBM, a space between");
		return;
	}
	if (send_signals(name, machine, signals, why, sizeof why) != 0) {
		send_error(c, ch, why);
		return;
	}
	send_simple(c, "(4:done", ch);
}

/* A capture of a segment's frames into a pcap file the core writes, as
 * the user, by its whole path (Appendix D): `frames` of them, at most a
 * million, ten thousand where none is given, and 0 to end one. */
static void handle_capture(client *c, uint32_t ch, const hull_sexpr_doc *body)
{
	hull_sexpr_form value;
	char            name[512];
	char            machine[64] = "*";
	char            way[8] = "out";
	char            path[4096] = "";
	long long       frames = 10000;
	char            why[300];

	if (!hull_msg_find(body, "name", &value) || !hull_msg_string(body, &value, name, sizeof name)) {
		send_error(c, ch, "capture names a segment");
		return;
	}
	if ((hull_msg_find(body, "machine", &value) &&
	     (!hull_msg_string(body, &value, machine, sizeof machine) ||
	      (strcmp(machine, "*") != 0 && !is_label(machine)))) ||
	    (hull_msg_find(body, "way", &value) &&
	     (!hull_msg_string(body, &value, way, sizeof way) ||
	      (strcmp(way, "in") != 0 && strcmp(way, "out") != 0)))) {
		send_error(c, ch, "capture names a machine or *, and in or out");
		return;
	}
	if ((hull_msg_find(body, "frames", &value) && !hull_msg_long(body, &value, &frames)) ||
	    frames < 0 || frames > 1000000) {
		send_error(c, ch, "a capture's frames are 0 to 1000000");
		return;
	}
	if (frames != 0 && (!hull_msg_find(body, "path", &value) ||
	                    !hull_msg_string(body, &value, path, sizeof path))) {
		send_error(c, ch, "a capture names its file");
		return;
	}
	if (hull_segment_capture(name, strcmp(machine, "*") == 0 ? NULL : machine,
	                         strcmp(way, "in") == 0 ? HULL_SEGMENT_IN : HULL_SEGMENT_OUT,
	                         frames != 0 ? path : NULL, (uint64_t)frames, why, sizeof why) != 0) {
		send_error(c, ch, why);
		return;
	}
	send_simple(c, "(4:done", ch);
}

static void handle_segment(client *c, uint32_t ch, const hull_sexpr_doc *body)
{
	static const char *const names[] = { "bytes", "collided", "corrupted", "duplicated", "frames", "full",
	                                     "injected", "lost", "matched", "overflow", "passed",
	                                     "passed_bytes", "replayed", "tampered", "too_big" };
	static hull_segment_counts counts[512];
	hull_sexpr_form value;
	hull_msg        m = { 0 };
	char            name[512];
	int             n;

	if (!hull_msg_find(body, "name", &value) ||
	    !hull_msg_string(body, &value, name, sizeof name)) {
		send_error(c, ch, "segment names a segment");
		return;
	}
	n = hull_segment_counts_of(name, counts, sizeof counts / sizeof counts[0]);
	if (n < 0) {
		send_error(c, ch, "no machine is on that segment");
		return;
	}
	hull_msg_raw(&m, "(5:ports");
	hull_msg_channel(&m, ch);
	for (int i = 0; i < n; i++) {
		/* Sorted as A.1 sorts: in, machine, out, and each way's
		 * counts by name. */
		for (int part = 0; part < 3; part++) {
			const hull_segment_count *w;
			uint64_t                  of[15];

			if (part == 0) {
				hull_msg_raw(&m, "(4:port");
				if (counts[i].gone)
					hull_msg_raw(&m, "(4:gone4:true)");
			}
			if (part == 1) {
				hull_msg_raw(&m, "(7:machine");
				hull_msg_text(&m, counts[i].machine);
				hull_msg_raw(&m, ")");
				continue;
			}
			w = &counts[i].way[part == 0 ? HULL_SEGMENT_IN : HULL_SEGMENT_OUT];
			of[0] = w->bytes;
			of[1] = w->collided;
			of[2] = w->corrupted;
			of[3] = w->duplicated;
			of[4] = w->frames;
			of[5] = w->full;
			of[6] = w->injected;
			of[7] = w->lost;
			of[8] = w->matched;
			of[9] = w->overflow;
			of[10] = w->passed;
			of[11] = w->passed_bytes;
			of[12] = w->replayed;
			of[13] = w->tampered;
			of[14] = w->too_big;
			hull_msg_raw(&m, part == 0 ? "(2:in" : "(3:out");
			for (unsigned k = 0u; k < 15u; k++) {
				hull_msg_raw(&m, "(");
				hull_msg_text(&m, names[k]);
				hull_msg_number(&m, (long long)of[k]);
				hull_msg_raw(&m, ")");
			}
			hull_msg_raw(&m, ")");
		}
		hull_msg_raw(&m, ")");
	}
	hull_msg_raw(&m, ")");
	send_to(c, &m);
}

static void handle_list(client *c, uint32_t ch)
{
	hull_msg m = { 0 };

	hull_msg_raw(&m, "(8:machines");
	hull_msg_channel(&m, ch);
	for (unsigned i = 0u; i < MAX_MACHINES; i++) {
		const slot *s = &machines[i];
		char        login[320];

		if (!s->used)
			continue;
		hull_msg_raw(&m, "(7:machine(7:address");
		hull_msg_text(&m, s->address);
		if (s->arch[0] != '\0') {
			hull_msg_raw(&m, ")(4:arch");
			hull_msg_text(&m, s->arch);
		}
		if (s->handle != NULL &&
		    s->engine->ops->struct_size >= offsetof(hull_engine_ops, login) + sizeof s->engine->ops->login &&
		    s->engine->ops->login != NULL && s->engine->ops->login(s->handle, login, sizeof login) == 0) {
			hull_msg_raw(&m, ")(5:board");
			hull_msg_text(&m, login);
		}
		hull_msg_raw(&m, ")(5:class");
		hull_msg_text(&m, s->class_name);
		hull_msg_raw(&m, ")(6:engine");
		hull_msg_text(&m, s->engine->caps->engine_name);
		hull_msg_raw(&m, ")(2:id");
		hull_msg_text(&m, s->id);
		hull_msg_raw(&m, ")");
		if (s->root_hash[0] != '\0')
			hull_msg_raw(&m, "(4:root4:true)");
		hull_msg_raw(&m, "(5:state");
		hull_msg_text(&m, s->state);
		hull_msg_raw(&m, "))");
	}
	hull_msg_raw(&m, ")");
	send_to(c, &m);
}

/* gc, on a thread of its own, since an engine's may take a while: each
 * engine that keeps anything is asked in turn, its report sent as data and
 * its failure on fd 2, then done. One at a time, an engine's report being
 * its own until it is next asked. */
typedef struct gc_job {
	unsigned client;
	unsigned generation;
	uint32_t ch;
} gc_job;

static pthread_mutex_t gc_lock = PTHREAD_MUTEX_INITIALIZER;

static void gc_said(const gc_job *job, event_kind kind, int fd, const void *bytes, size_t n)
{
	event *e = new_event(kind, NULL, n);

	if (e == NULL)
		return;
	e->client            = job->client;
	e->client_generation = job->generation;
	e->ch                = job->ch;
	e->fd                = fd;
	if (n > 0u)
		memcpy(e->bytes, bytes, n);
	enqueue(e);
}

static void *run_gc(void *arg)
{
	gc_job *job = arg;

	pthread_mutex_lock(&gc_lock);
	for (uint32_t i = 0u; i < registry.count; i++) {
		const hull_engine_ops *ops = registry.engines[i]->ops;
		hull_error             error = { .struct_size = sizeof error };
		hull_buf               report = { NULL, 0u };
		char                   line[600];

		if (ops->struct_size < offsetof(hull_engine_ops, gc) + sizeof ops->gc || ops->gc == NULL)
			continue;
		if (ops->gc(NULL, &report, &error) == HULL_OK) {
			if (report.len > 0u)
				gc_said(job, EVENT_GC, 1, report.data, report.len);
		} else {
			snprintf(line, sizeof line, "%s: %s\n", registry.engines[i]->caps->engine_name,
			         error.detail != NULL ? error.detail : "refused");
			gc_said(job, EVENT_GC, 2, line, strlen(line));
		}
	}
	pthread_mutex_unlock(&gc_lock);
	gc_said(job, EVENT_GC_DONE, 0, NULL, 0u);
	free(job);
	return NULL;
}

static void handle_gc(client *c, uint32_t ch)
{
	gc_job   *job = malloc(sizeof *job);
	pthread_t thread;

	if (job == NULL) {
		send_error(c, ch, "out of memory");
		return;
	}
	job->client     = (unsigned)(c - clients);
	job->generation = client_generation[job->client];
	job->ch         = ch;
	if (pthread_create(&thread, NULL, run_gc, job) != 0) {
		free(job);
		send_error(c, ch, "no thread for gc");
		return;
	}
	pthread_detach(thread);
}

/* `(lease (ch n) (count N) (for S) (kind K) (members NAMES) (pool P)
 * (wait S)?)`: N slots of P held as a lease, those NAMES lists, comma
 * between them, and the rest what fills first, of kind K, any, board or
 * slot; answered with its id, or waited for in P's line as a run waits
 * (section 4.12). It ends S seconds after it is given, or with S 0 at its
 * release alone. */
static void handle_lease_ask(client *c, uint32_t ch, const hull_sexpr_doc *body)
{
	static hull_pool   p;
	static held_member picked[HULL_POOL_MEMBERS];
	static want        asked;
	hull_sexpr_form    value;
	char               pool[64];
	char               kind[8];
	char               names[HULL_POOL_MEMBERS * 64u];
	long long          count = 0;
	long long          lasts = 0;
	long long          memory = 0;
	long long          cpus = 0;
	long long          run = 0;
	long long          wait = -1;
	long long          since = admitting != 0 ? admitting : monotonic_ms() + 1;
	unsigned           picked_count = 0u;
	char               why[300];
	lease             *l = NULL;

	if (!hull_msg_find(body, "pool", &value) || !hull_msg_string(body, &value, pool, sizeof pool) ||
	    !is_label(pool) || !hull_msg_find(body, "count", &value) ||
	    !hull_msg_long(body, &value, &count) || count < 1 || count > 65535 ||
	    !hull_msg_find(body, "for", &value) || !hull_msg_long(body, &value, &lasts) || lasts < 0 ||
	    !hull_msg_find(body, "kind", &value) || !hull_msg_string(body, &value, kind, sizeof kind) ||
	    !hull_msg_find(body, "members", &value) ||
	    !hull_msg_string(body, &value, names, sizeof names) ||
	    !hull_msg_find(body, "memory", &value) || !hull_msg_long(body, &value, &memory) ||
	    memory < 0 || memory > 0x7fffffff || !hull_msg_find(body, "cpus", &value) ||
	    !hull_msg_long(body, &value, &cpus) || cpus < 0 || cpus > 0xffff ||
	    !hull_msg_find(body, "run", &value) || !hull_msg_long(body, &value, &run)) {
		send_error(c, ch, "a lease is of a pool, by its name, and of 1 slot or more");
		return;
	}
	if (pool_read(pool, &p) == 0 && p.broker[0] != '\0') {
		snprintf(why, sizeof why, "pool %s is a broker's: `hull reserve` asks it from here", pool);
		send_error(c, ch, why);
		return;
	}
	if (broker_mode && !admitting && over_quota(c->holder)) {
		snprintf(why, sizeof why, "%s holds or waits for as much as one holder may", c->holder);
		send_error(c, ch, why);
		return;
	}
	memset(&asked, 0, sizeof asked);
	asked.count = (unsigned)count;
	asked.is_run = broker_mode && run != 0;
	asked.memory_mib = (unsigned)memory;
	asked.cpus = (unsigned)cpus;
	asked.kind  = strcmp(kind, "board") == 0 ? WANT_BOARD :
	              strcmp(kind, "host") == 0  ? WANT_HOST :
	              strcmp(kind, "slot") == 0  ? WANT_SOFTWARE : WANT_ANY;
	/* A run's arch, which a board saying one must be (section 4.12). */
	if (hull_msg_find(body, "arch", &value) &&
	    (!hull_msg_string(body, &value, asked.arch, sizeof asked.arch) ||
	     strpbrk(asked.arch, " \t\r\n,") != NULL)) {
		send_error(c, ch, "a lease's arch is one word");
		return;
	}
	for (char *name = strtok(names, ","); name != NULL; name = strtok(NULL, ",")) {
		if (asked.named == HULL_POOL_MEMBERS || strlen(name) >= sizeof asked.names[0]) {
			send_error(c, ch, "a lease names too many members, or one too long");
			return;
		}
		snprintf(asked.names[asked.named++], sizeof asked.names[0], "%s", name);
	}
	if (asked.named > asked.count) {
		snprintf(why, sizeof why, "a lease of %u names %u members", asked.count, asked.named);
		send_error(c, ch, why);
		return;
	}
	if (hull_msg_find(body, "wait", &value))
		hull_msg_long(body, &value, &wait);
	if (pool_read(pool, &p) != 0) {
		snprintf(why, sizeof why, "pool %s is not one the user's pools.conf names: "
		         "(pools (%s (capacity N))) in ~/.config/hull/pools.conf", pool, pool);
		send_error(c, ch, why);
		return;
	}
	if (refused(pool, &p, &asked, NULL, why, sizeof why)) {
		send_error(c, ch, why);
		return;
	}
	if (ahead_of(pool, &asked, since) > 0u ||
	    !pick(pool, &p, &asked, since, picked, &picked_count)) {
		if (wait == 0) {
			char busy[160];

			in_use(pool, &p, &asked, busy, sizeof busy);
			snprintf(why, sizeof why, "no slot of pool %s: %s, and the lease does not wait",
			         pool, busy);
			send_error(c, ch, why);
			return;
		}
		wait_in_line(c, ch, body, pool, &asked, wait);
		return;
	}
	for (unsigned i = 0u; i < MAX_LEASES && l == NULL; i++)
		if (!leases[i].used)
			l = &leases[i];
	if (l == NULL) {
		send_error(c, ch, "the core holds as many leases as it can");
		return;
	}
	{
		uint32_t   random_id = 0u;
		hull_msg   m = { 0 };

		if (getrandom(&random_id, sizeof random_id, 0) != (ssize_t)sizeof random_id)
			random_id = (uint32_t)getpid() ^ (uint32_t)monotonic_ms();
		*l = (lease){ .used = 1, .count = (unsigned)count, .held_count = picked_count };
		memcpy(l->held, picked, picked_count * sizeof picked[0]);
		l->until = lasts > 0 ? (long long)time(NULL) + lasts : 0;
		if (broker_mode) {
			snprintf(l->holder, sizeof l->holder, "%s", c->holder);
			l->run = run != 0;
			if (l->run) {
				/* A run's own: it is in use from now, and what it declares counts. */
				l->memory_mib = asked.memory_mib;
				l->cpus       = asked.cpus;
				if (l->held_count > 0u)
					l->claimed[0] = 1;
				else
					l->unnamed_claimed = 1u;
			}
		}
		snprintf(l->id, sizeof l->id, "lease-%08x", random_id);
		snprintf(l->pool, sizeof l->pool, "%s", pool);
		if (broker_mode) {
			l->unheld_until = monotonic_ms() + BROKER_HOLD_MS;
			l->told         = c;
		}
		if (!broker_mode && run != 0)
			l->bound = c;
		if (!broker_mode && run == 0 && save_lease(l) != 0) {
			*l = (lease){ 0 };
			send_error(c, ch, "the lease could not be kept in hull/leases");
			return;
		}
		hull_msg_raw(&m, "(5:lease");
		hull_msg_channel(&m, ch);
		hull_msg_raw(&m, "(2:id");
		hull_msg_text(&m, l->id);
		hull_msg_raw(&m, ")(4:left");
		hull_msg_number(&m, lasts);
		hull_msg_raw(&m, ")(6:member");
		hull_msg_text(&m, l->held_count > 0u ? l->held[0].name : "");
		hull_msg_raw(&m, "))");
		send_to(c, &m);
		if (broker_mode)
			fprintf(stderr, "hull broker: %s holds %s of %s, %u of it\n", l->holder, l->id, l->pool,
			        l->count);
	}
}

/* Whether `holder` may be given no more: what a network reaches is not
 * one person's to fill, so one holder has at most a quarter of what the
 * broker can keep, leases and requests waiting alike. */
static int over_quota(const char *holder)
{
	unsigned leased = 0u;
	unsigned waits = 0u;

	for (unsigned i = 0u; i < MAX_LEASES; i++)
		leased += leases[i].used && strcmp(leases[i].holder, holder) == 0;
	for (unsigned i = 0u; i < MAX_WAITING; i++)
		waits += waiters[i].used && strcmp(clients[waiters[i].client].holder, holder) == 0;
	return leased >= MAX_LEASES / 4u || waits >= MAX_WAITING / 4u;
}

/* Whether `c` is one more connection than its holder may have: a quarter of
 * the table, as of leases, so that one holder, or one stolen key, cannot take
 * every way in. The broker's own account is who clears up, so is not held to
 * it. Told, and gone. */
static int over_connections(client *c, uint32_t ch)
{
	unsigned held = 0u;

	if (c->owner)
		return 0;
	for (unsigned i = 0u; i < MAX_CLIENTS; i++)
		held += clients[i].used && !clients[i].closing && clients[i].spoke &&
		        strcmp(clients[i].holder, c->holder) == 0;
	if (held <= MAX_CLIENTS / 4u)
		return 0;
	fprintf(stderr, "hull broker: %s has as many connections as one holder may\n", c->holder);
	send_error(c, ch, "this holder has as many connections as one may");
	c->closing = 1;
	return 1;
}

/* Whether `c` may act on `l`: its holder, or the account the broker runs
 * as, who is who clears what a holder cannot come back for. */
static int may_touch(const client *c, const lease *l)
{
	return strcmp(c->holder, l->holder) == 0 || c->owner;
}

static void end_lease(lease *l, const char *why);

/* `(hold (ch n) (id ID))`: the answer to a broker's `lease` heard. Only from
 * here does a lost link free nothing, and a client acts on nothing before
 * its `done`: a grant goes down a wire that may have nobody at the end of
 * it, as a request in line for hours has every chance of, and an entry
 * given to that would stay held by one who never heard of it. So the rule
 * is not bent. An unheld grant is one nobody can be using. */
static void handle_hold(client *c, uint32_t ch, const hull_sexpr_doc *body)
{
	hull_sexpr_form value;
	char            id[24];
	lease          *l;

	if (!hull_msg_find(body, "id", &value) || !hull_msg_string(body, &value, id, sizeof id) ||
	    (l = find_lease(id)) == NULL || l->told != c) {
		send_error(c, ch, "no such lease is held");
		return;
	}
	if (save_lease(l) != 0) {
		end_lease(l, "it could not be kept");
		send_error(c, ch, "the lease could not be kept in hull/leases");
		return;
	}
	l->unheld_until = 0;
	l->told         = NULL;
	send_simple(c, "(4:done", ch);
}

/* The leases that were `c`'s run's own, now that it has gone. */
static void bound_back(const client *c)
{
	for (unsigned i = 0u; i < MAX_LEASES; i++)
		if (leases[i].used && leases[i].bound == c)
			end_lease(&leases[i], "the run it was for ended");
}

/* What `c` was told and has not held, now that it has gone. */
static void unheld_back(const client *c)
{
	for (unsigned i = 0u; i < MAX_LEASES; i++)
		if (leases[i].used && leases[i].told == c) {
			fprintf(stderr, "hull broker: %s never held %s\n", leases[i].holder, leases[i].id);
			end_lease(&leases[i], "its holder never heard of it");
		}
}

/* `(claim (ch n) (id ID) (kind K))`: an entry of a broker's lease for a
 * run under it, K board or slot, answered with it and the seconds left. */
static void handle_claim(client *c, uint32_t ch, const hull_sexpr_doc *body)
{
	static hull_pool p;
	const hull_pool *pool = NULL;
	hull_sexpr_form value;
	char            id[24];
	char            kind[8];
	char            arch[72] = "";
	lease          *l;
	hull_msg        m = { 0 };
	const char     *member = NULL;
	int             board;

	if (!hull_msg_find(body, "id", &value) || !hull_msg_string(body, &value, id, sizeof id) ||
	    !hull_msg_find(body, "kind", &value) || !hull_msg_string(body, &value, kind, sizeof kind) ||
	    (l = find_lease(id)) == NULL || !may_touch(c, l)) {
		send_error(c, ch, "no such lease is held");
		return;
	}
	board = strcmp(kind, "board") == 0;
	/* A run's arch, where it says one: a held board of it, a board's
	 * (arch ...) being what machines it runs (section 4.12). */
	if (hull_msg_find(body, "arch", &value) &&
	    (!hull_msg_string(body, &value, arch, sizeof arch) || strpbrk(arch, " \t\r\n,") != NULL)) {
		send_error(c, ch, "a claim's arch is one word");
		return;
	}
	if (board && arch[0] != '\0' && pool_read(l->pool, &p) == 0)
		pool = &p;
	for (unsigned i = 0u; i < l->held_count && member == NULL; i++) {
		const hull_member *held = pool != NULL ? member_of(pool, l->held[i].name) : NULL;

		if (l->held[i].kind == (board ? HULL_BOARD : HULL_SLOT) && !l->claimed[i] &&
		    (held == NULL || member_fits(held, WANT_BOARD, arch))) {
			l->claimed[i] = 1;
			member = l->held[i].name;
		}
	}
	if (member == NULL && !board && l->unnamed_claimed < l->count - l->held_count) {
		l->unnamed_claimed++;
		member = "";
	}
	if (member == NULL) {
		char why[200];

		if (pool != NULL)
			snprintf(why, sizeof why, "lease %s holds no board of arch %s free", l->id, arch);
		else
			snprintf(why, sizeof why, "lease %s holds no %s free", l->id,
			         board ? "board" : "slot for a software machine");
		send_error(c, ch, why);
		return;
	}
	save_lease(l);
	hull_msg_raw(&m, "(5:claim");
	hull_msg_channel(&m, ch);
	hull_msg_raw(&m, "(4:left");
	hull_msg_number(&m, l->until != 0 ? l->until - (long long)time(NULL) : 0);
	hull_msg_raw(&m, ")(6:member");
	hull_msg_text(&m, member);
	hull_msg_raw(&m, "))");
	send_to(c, &m);
}

/* `(broken (ch n) (id ID) (member M))`: a board of a lease its holder has
 * found broken: out of the pool for everybody, which `hull board fix`
 * with this directory for its data undoes. Only of a board it holds. */
static void handle_broken(client *c, uint32_t ch, const hull_sexpr_doc *body)
{
	hull_sexpr_form value;
	char            id[24];
	char            member[64];
	const lease    *l;
	int             held = 0;

	if (hull_msg_find(body, "id", &value) && hull_msg_string(body, &value, id, sizeof id) &&
	    hull_msg_find(body, "member", &value) &&
	    hull_msg_string(body, &value, member, sizeof member) &&
	    (l = find_lease(id)) != NULL && may_touch(c, l))
		for (unsigned i = 0u; i < l->held_count; i++)
			held |= l->held[i].kind == HULL_BOARD && strcmp(l->held[i].name, member) == 0;
	if (!held) {
		send_error(c, ch, "no such lease is held");
		return;
	}
	fprintf(stderr, "hull broker: %s found board %s broken\n", c->holder, member);
	hull_hw_mark(member, "its holder found it broken");
	send_simple(c, "(4:done", ch);
}

/* `(settle (ch n) (id ID) (member M))`: a run under a broker's lease over,
 * its entry back in the lease. A lease gone is settled already: a core
 * retries this until it lands, so it may land twice. */
static void handle_settle(client *c, uint32_t ch, const hull_sexpr_doc *body)
{
	hull_sexpr_form value;
	char            id[24];
	char            member[64];
	lease          *l;

	if (!hull_msg_find(body, "id", &value) || !hull_msg_string(body, &value, id, sizeof id) ||
	    !hull_msg_find(body, "member", &value) ||
	    !hull_msg_string(body, &value, member, sizeof member)) {
		send_error(c, ch, "a settle names its lease and its entry");
		return;
	}
	if ((l = find_lease(id)) != NULL) {
		if (!may_touch(c, l)) {
			send_error(c, ch, "no such lease is held");
			return;
		}
		if (member[0] == '\0' && l->unnamed_claimed > 0u)
			l->unnamed_claimed--;
		for (unsigned i = 0u; member[0] != '\0' && i < l->held_count; i++)
			if (strcmp(l->held[i].name, member) == 0)
				l->claimed[i] = 0;
		save_lease(l);
	}
	send_simple(c, "(4:done", ch);
}

/* A lease over, by its holder or its time: its machines stopped, each
 * counted against its pool until it has gone, told why on its stderr and
 * ending 79, which a pipeline can tell from its workload's (section 4.12). */
static void end_lease(lease *l, const char *why)
{
	char path[4300];

	for (unsigned i = 0u; i < MAX_MACHINES; i++) {
		slot *s = &machines[i];

		if (s->used && strcmp(s->lease, l->id) == 0) {
			s->lease[0] = '\0';
			if (!s->exited) {
				char line[120];
				int  n = snprintf(line, sizeof line, "hull: lease %s ended: %s\n", l->id, why);

				if (n > 0)
					say_in_log(s, line, (size_t)n);  /* its followers read it there */
				s->lease_ended = 1;
				stop_for(s, s->stop_ms, "lease ended");
			}
		}
	}
	snprintf(path, sizeof path, "%s/%s", lease_dir, l->id);
	unlink(path);
	*l = (lease){ 0 };
}

/* Each lease whose time has come. */
static void end_leases_due(void)
{
	long long now = (long long)time(NULL);

	for (unsigned i = 0u; broker_mode && i < MAX_CLIENTS; i++)
		if (clients[i].used && !clients[i].spoke && monotonic_ms() - clients[i].since >= BROKER_SILENT_MS)
			clients[i].dead = 1;
	for (unsigned i = 0u; i < MAX_LEASES; i++) {
		const lease *l = &leases[i];
		int          claimed = l->unnamed_claimed > 0u;

		if (l->used && l->unheld_until != 0 && monotonic_ms() >= l->unheld_until) {
			fprintf(stderr, "hull broker: %s never held %s\n", l->holder, l->id);
			end_lease(&leases[i], "its holder never heard of it");
			continue;
		}

		for (unsigned k = 0u; k < l->held_count; k++)
			claimed |= l->claimed[k];
		/* A broker's machines are elsewhere, stopped by their cores at
		 * this end: what is in use is given them to stop in. */
		if (l->used && l->until != 0 && now >= l->until + (claimed ? BROKER_GRACE_S : 0))
			end_lease(&leases[i], "its time ran out");
	}
	/* And the other half: a machine under a broker's lease that is ending. */
	for (unsigned i = 0u; i < MAX_MACHINES; i++) {
		slot *s = &machines[i];

		if (s->used && !s->exited && s->broker_end != 0 && monotonic_ms() >= s->broker_end) {
			static const char line[] = "hull: its broker's lease ended: its time ran out\n";

			s->broker_end = 0;
			say_in_log(s, line, sizeof line - 1u);
			s->lease_ended = 1;
			stop_for(s, s->stop_ms, "lease ended");
		}
		if (s->used && !s->exited && s->ends_at != 0 && monotonic_ms() >= s->ends_at) {
			static const char line[] = "hull: its time limit is up, (time_limit ...): stopped\n";

			s->ends_at = 0;
			say_in_log(s, line, sizeof line - 1u);
			s->timed_out = 1;
			stop_for(s, s->stop_ms, "time limit");
		}
	}
}

/* `(free (ch n) (id ID))`: the lease ended by its holder. */
static void handle_free(client *c, uint32_t ch, const hull_sexpr_doc *body)
{
	hull_sexpr_form value;
	char            id[24];
	lease          *l;

	if (!hull_msg_find(body, "id", &value) || !hull_msg_string(body, &value, id, sizeof id) ||
	    (l = find_lease(id)) == NULL || (broker_mode && !may_touch(c, l))) {
		send_error(c, ch, "no such lease is held");
		return;
	}
	if (broker_mode)
		fprintf(stderr, "hull broker: %s ends %s, %s's\n", c->holder, l->id, l->holder);
	end_lease(l, "released");
	send_simple(c, "(4:done", ch);
}

/* `(leases (ch n))`: each lease, `(lease (count N) (ends T) (id ID) (machines N)
 * (pool P))`. */
/* `(runs (ch n))`: each run's record, the newest first (runs.h). */
static void handle_runs(client *c, uint32_t ch)
{
	hull_msg m = { 0 };

	sample_usage(2000);
	hull_msg_raw(&m, "(4:runs");
	hull_msg_channel(&m, ch);
	/* What waits in a pool's line, first: it is nobody's slot yet. */
	for (unsigned i = 0u; i < MAX_WAITING && !broker_mode; i++) {
		const waiting  *w = &waiters[i];
		hull_sexpr_doc  body;
		hull_sexpr_form value;
		hull_sexpr_doc  plan;
		hull_sexpr_form machine;
		char            id[64];

		if (w->used && hull_sexpr_open(&body, w->body, w->length, HULL_SEXPR_CANONICAL, NULL) == HULL_SEXPR_OK &&
		    hull_msg_is(&body, "run") && hull_msg_find(&body, "machine", &value) &&
		    hull_msg_string(&body, &value, id, sizeof id) && hull_msg_find(&body, "plan", &value) &&
		    hull_access_machine(&plan, body.data + value.offset, value.extent, &machine))
			hull_runs_waiting(&m, id, w->pool, &plan, &machine, (long)clients[w->client].pid,
			                  (long long)time(NULL) - (monotonic_ms() - w->since) / 1000);
	}
	hull_runs_write(&m);
	hull_msg_raw(&m, ")");
	send_to(c, &m);
}

static void handle_leases(client *c, uint32_t ch)
{
	hull_msg m = { 0 };

	hull_msg_raw(&m, "(6:leases");
	hull_msg_channel(&m, ch);
	for (unsigned i = 0u; i < MAX_LEASES; i++) {
		if (!leases[i].used)
			continue;
		hull_msg_raw(&m, "(5:lease(5:count");
		hull_msg_number(&m, leases[i].count);
		hull_msg_raw(&m, ")(4:ends");
		hull_msg_number(&m, leases[i].until);
		hull_msg_raw(&m, ")(6:holder");
		hull_msg_text(&m, leases[i].holder);
		hull_msg_raw(&m, ")(2:id");
		hull_msg_text(&m, leases[i].id);
		hull_msg_raw(&m, ")(8:machines");
		hull_msg_number(&m, under_lease(leases[i].id));
		hull_msg_raw(&m, ")(4:pool");
		hull_msg_text(&m, leases[i].pool);
		hull_msg_raw(&m, "))");
	}
	hull_msg_raw(&m, ")");
	send_to(c, &m);
}

/* `(pools (ch n))`: each pool the user's pools.conf names, `(pool
 * (capacity N) (held N) (name P) (waiting N))`, its capacity 0 where it
 * has none. */
static void handle_pools(client *c, uint32_t ch)
{
	char            path[4200] = "";
	uint8_t        *text = malloc(65536u);
	size_t          length = 0u;
	FILE           *file = NULL;
	hull_sexpr_doc  doc;
	hull_sexpr_form top;
	hull_sexpr_form item;
	hull_msg        m = { 0 };

	if (text != NULL && hull_pool_path(path, sizeof path) != NULL &&
	    (file = fopen(path, "re")) != NULL) {
		length = fread(text, 1u, 65536u, file);
		fclose(file);
	}
	hull_msg_raw(&m, "(5:slots");
	hull_msg_channel(&m, ch);
	if (text != NULL && length > 0u &&
	    hull_sexpr_open(&doc, text, length, HULL_SEXPR_READABLE, NULL) == HULL_SEXPR_OK &&
	    hull_sexpr_first(&doc, &top) && hull_sexpr_child(&doc, &top, &item)) {
		while (hull_sexpr_next(&doc, &item, &item)) {
			hull_sexpr_form name;
			uint8_t         pool[64];
			size_t          pool_length = 0u;

			if (item.kind != HULL_SEXPR_LIST || !hull_sexpr_child(&doc, &item, &name) ||
			    hull_sexpr_value(&doc, &name, pool, sizeof pool - 1u, &pool_length) !=
			        HULL_SEXPR_OK)
				continue;
			pool[pool_length] = '\0';
			static hull_pool p;
			unsigned         used = 0u;
			unsigned         total = 0u;

			if (pool_read((const char *)pool, &p) == 0 && p.broker[0] != '\0')
				continue;  /* the frontend asks it */
			if (p.wrong[0] == '\0' || !broker_mode)
				tally((const char *)pool, &p, WANT_ANY, NULL, 0, &used, &total);
			hull_msg_raw(&m, "(4:pool(8:capacity");
			hull_msg_number(&m, total);
			hull_msg_raw(&m, ")(4:held");
			hull_msg_number(&m, used);
			hull_msg_raw(&m, ")(4:name");
			hull_msg_text(&m, (const char *)pool);
			hull_msg_raw(&m, ")(7:waiting");
			hull_msg_number(&m, waiting_in((const char *)pool));
			hull_msg_raw(&m, "))");
		}
	}
	free(text);
	hull_msg_raw(&m, ")");
	send_to(c, &m);
}

/* `(members (ch n) (pool P))`: each entry of P in the order it fills,
 * `(member (holder H) (kind K) (name N) (priority R) (state S))`, S free,
 * running, leased or broken, H who holds it or "", R `by-name` where only
 * a name is given it. */
static void handle_members(client *c, uint32_t ch, const hull_sexpr_doc *body)
{
	static hull_pool p;
	hull_sexpr_form  value;
	char             pool[64];
	char             why[300];
	hull_msg         m = { 0 };

	if (!hull_msg_find(body, "pool", &value) || !hull_msg_string(body, &value, pool, sizeof pool) ||
	    pool_read(pool, &p) != 0) {
		snprintf(why, sizeof why, "no pool of that name in the user's pools.conf");
		send_error(c, ch, why);
		return;
	}
	hull_msg_raw(&m, "(7:members");
	hull_msg_channel(&m, ch);
	for (unsigned i = 0u; i < p.count; i++) {
		const hull_member *entry = &p.members[i];
		int                leased = 0;
		const char        *holder = holder_of(entry->name, &leased);
		char               priority[16];

		if (entry->by_name)
			snprintf(priority, sizeof priority, "by-name");
		else
			snprintf(priority, sizeof priority, "%d", entry->priority);
		/* A board's arch, which machines it is given (section 4.12), ""
		 * where it says none; first, its key sorting first. */
		hull_msg_raw(&m, "(6:member(4:arch");
		hull_msg_text(&m, entry->arch);
		hull_msg_raw(&m, ")(6:holder");
		hull_msg_text(&m, holder != NULL ? holder : "");
		hull_msg_raw(&m, ")(4:kind");
		hull_msg_text(&m, kind_name(entry->kind));
		hull_msg_raw(&m, ")(4:name");
		hull_msg_text(&m, entry->name);
		hull_msg_raw(&m, ")(8:priority");
		hull_msg_text(&m, priority);
		hull_msg_raw(&m, ")(5:state");
		hull_msg_text(&m, entry->broken ? "broken" : holder == NULL ? "free" :
		                  leased ? "leased" : "running");
		hull_msg_raw(&m, "))");
	}
	hull_msg_raw(&m, ")");
	send_to(c, &m);
}

/* A holder's name, which goes into a lease's file and a broker's log. */
static int is_holder(const char *name)
{
	if (name[0] == '\0' || name[0] == '-')
		return 0;
	for (; *name != '\0'; name++)
		if (!(*name >= 'a' && *name <= 'z') && !(*name >= 'A' && *name <= 'Z') &&
		    !(*name >= '0' && *name <= '9') && *name != '-' && *name != '_' && *name != '.' &&
		    *name != '@')
			return 0;
	return 1;
}

/* A core's peer: whether it is the user's, and its pid, whose groups a
 * hello compares with the core's own. */
static void own_peer(client *c, int fd)
{
	struct ucred peer;
	socklen_t    length = sizeof peer;

	c->owner = 0;
	c->pid   = 0;
	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &length) == 0) {
		c->owner = peer.uid == getuid();
		c->pid   = peer.pid;
	}
}

/* Who is on `fd`, as the kernel says: a broker's holders are accounts. */
static void name_peer(client *c, int fd)
{
	struct ucred   peer;
	socklen_t      length = sizeof peer;
	struct passwd  entry;
	struct passwd *found = NULL;
	char           text[1024];

	c->holder[0] = '\0';
	c->spoke     = 0;
	c->closing   = 0;
	c->since     = monotonic_ms();
	c->owner     = 0;
	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &length) != 0) {
		c->dead = 1;
		return;
	}
	c->owner = peer.uid == getuid();
	c->pid   = peer.pid;
	if (getpwuid_r(peer.uid, &entry, text, sizeof text, &found) == 0 && found != NULL)
		snprintf(c->holder, sizeof c->holder, "%s", found->pw_name);
	else
		snprintf(c->holder, sizeof c->holder, "uid-%lu", (unsigned long)peer.uid);
}

/* How long the listener is left when no descriptor is to be had. */
#define ACCEPT_PAUSE_MS 200LL
static long long accept_after;

/* 512 machines and 256 clients do not fit a session's usual soft limit of
 * 1024, so a core takes what the hard limit allows, to a bound: what it
 * starts inherits this, and some programs walk every descriptor up to it. */
#define CORE_NOFILE 16384u
static void raise_nofile(void)
{
	struct rlimit limit;

	if (getrlimit(RLIMIT_NOFILE, &limit) != 0 || limit.rlim_cur >= CORE_NOFILE)
		return;
	limit.rlim_cur = limit.rlim_max == RLIM_INFINITY || limit.rlim_max > CORE_NOFILE ?
	                 CORE_NOFILE : limit.rlim_max;
	setrlimit(RLIMIT_NOFILE, &limit);
}

/* Set by a signal, or by a hello this core goes for: the loop's last. */
static volatile sig_atomic_t ending;
/* This core's executable as it started (hull_wire_exe), before a rebuild
 * could write over it. */
static char                  core_exe[64];

static unsigned clients_but(const client *c);
static int any_machines(void);
static int running_machines(void);

static void handle(client *c, const hull_sexpr_doc *body)
{
	hull_sexpr_form value;
	long long       ch = 0;

	if (!hull_msg_find(body, "ch", &value) || !hull_msg_long(body, &value, &ch) || ch < 0 ||
	    ch > 0xFFFFFFFFll) {
		send_error(c, 0u, "a message carries its channel");
		return;
	}
	if (c->closing)
		return;
	/* A broker answers for pools alone, to more than its own user. */
	if (broker_mode) {
		static const char *const allowed[] = { "hello", "lease", "free", "leases", "pools",
		                                       "members", "claim", "hold", "settle",
		                                       "identify", "broken" };
		int                      fine = 0;

		for (unsigned i = 0u; i < sizeof allowed / sizeof allowed[0]; i++)
			fine |= hull_msg_is(body, allowed[i]);
		if (!fine) {
			send_error(c, (uint32_t)ch, "a broker runs no machines");
			return;
		}
		if (hull_msg_is(body, "identify")) {
			char name[64];

			/* Its forced command's word, so only from the account that
			 * runs one, and before anything the frontend behind it says. */
			if (!c->owner || c->spoke || !hull_msg_find(body, "as", &value) ||
			    !hull_msg_string(body, &value, name, sizeof name) || !is_holder(name)) {
				send_error(c, (uint32_t)ch, "this connection cannot say who it is");
				return;
			}
			snprintf(c->holder, sizeof c->holder, "%s", name);
			c->owner = 0;
			c->spoke = 1;
			over_connections(c, (uint32_t)ch);
			return;
		}
		if (!c->spoke) {
			c->spoke = 1;
			if (over_connections(c, (uint32_t)ch))
				return;
		}
	}
	if (hull_msg_is(body, "hello")) {
		hull_msg m = { 0 };
		char     commit[128] = "";
		char     exe[64] = "";
		char     group[64];
		int      replaced = 0;

		/* A frontend of another build, a core of this one idle for it --
		 * no machine held, no frontend but it -- goes, and the frontend
		 * starts its own build's: what a rebuilt hull meets otherwise is
		 * its old engine, a new feature planned and doing nothing. */
		if (hull_msg_find(body, "commit", &value) &&
		    hull_msg_string(body, &value, commit, sizeof commit) &&
		    hull_msg_find(body, "exe", &value) && hull_msg_string(body, &value, exe, sizeof exe) &&
		    !hull_wire_same_build(HULL_VERSION, core_exe, commit, exe) && !any_machines() &&
		    clients_but(c) == 0u && !broker_mode) {
			replaced = 1;
			ending = 1;
			fprintf(stderr, "hull core %ld: a frontend of %s is another build, and none of "
			        "this one's is here; going for it\n", (long)getpid(), commit);
		}
		/* And one from before the user was given a group: /dev/kvm,
		 * opened to the user since, is not to this process. Exited
		 * machines do not hold it, as they do not past the idle time:
		 * a user who typed on after one ended would be refused the
		 * group's device by every command. */
		if (!replaced && c->owner && hull_group_beyond(c->pid, group, sizeof group) &&
		    !running_machines() && clients_but(c) == 0u && !broker_mode) {
			replaced = 1;
			ending = 1;
			fprintf(stderr, "hull core %ld: the user is in group %s since this began; going "
			        "for a core that is\n", (long)getpid(), group);
		}
		hull_msg_raw(&m, "(5:hello(2:ch1:0)(12:core_version");
		hull_msg_text(&m, HULL_VERSION);
		hull_msg_raw(&m, ")");
		if (core_exe[0] != '\0') {
			hull_msg_raw(&m, "(3:exe");
			hull_msg_text(&m, core_exe);
			hull_msg_raw(&m, ")");
		}
		hull_msg_raw(&m, replaced ? "(5:proto1:1)(8:replaced4:true))" : "(5:proto1:1))");
		send_to(c, &m);
	} else if (ch == 0) {
		send_error(c, 0u, "channel 0 is for hello");
	} else if (hull_msg_is(body, "run")) {
		handle_run(c, (uint32_t)ch, body);
	} else if (hull_msg_is(body, "attach")) {
		handle_attach(c, (uint32_t)ch, body);
	} else if (hull_msg_is(body, "logs")) {
		handle_logs(c, (uint32_t)ch, body);
	} else if (hull_msg_is(body, "stop")) {
		handle_stop(c, (uint32_t)ch, body);
	} else if (hull_msg_is(body, "runs")) {
		handle_runs(c, (uint32_t)ch);
	} else if (hull_msg_is(body, "list")) {
		handle_list(c, (uint32_t)ch);
	} else if (hull_msg_is(body, "exec")) {
		handle_exec(c, (uint32_t)ch, body, 0);
	} else if (hull_msg_is(body, "dial")) {
		handle_exec(c, (uint32_t)ch, body, 1);
	} else if (hull_msg_is(body, "data")) {
		handle_input(c, (uint32_t)ch, body, 0);
	} else if (hull_msg_is(body, "eof")) {
		handle_input(c, (uint32_t)ch, body, 1);
	} else if (hull_msg_is(body, "credit")) {
		handle_credit(c, (uint32_t)ch, body);
	} else if (hull_msg_is(body, "winch")) {
		handle_control(c, (uint32_t)ch, body, 1);
	} else if (hull_msg_is(body, "signal")) {
		handle_control(c, (uint32_t)ch, body, 0);
	} else if (hull_msg_is(body, "kill")) {
		handle_kill(c, (uint32_t)ch, body);
	} else if (hull_msg_is(body, "pause")) {
		handle_pause(c, (uint32_t)ch, body, 1);
	} else if (hull_msg_is(body, "unpause")) {
		handle_pause(c, (uint32_t)ch, body, 0);
	} else if (hull_msg_is(body, "wake")) {
		handle_wake(c, (uint32_t)ch, body);
	} else if (hull_msg_is(body, "cut")) {
		handle_power_cut(c, (uint32_t)ch, body);
	} else if (hull_msg_is(body, "segment")) {
		handle_segment(c, (uint32_t)ch, body);
	} else if (hull_msg_is(body, "tamper")) {
		handle_tamper(c, (uint32_t)ch, body);
	} else if (hull_msg_is(body, "inject")) {
		handle_inject(c, (uint32_t)ch, body);
	} else if (hull_msg_is(body, "air")) {
		handle_air(c, (uint32_t)ch, body);
	} else if (hull_msg_is(body, "capture")) {
		handle_capture(c, (uint32_t)ch, body);
	} else if (hull_msg_is(body, "impair")) {
		handle_impair(c, (uint32_t)ch, body);
	} else if (hull_msg_is(body, "stats")) {
		handle_stats(c, (uint32_t)ch, body);
	} else if (hull_msg_is(body, "gc")) {
		handle_gc(c, (uint32_t)ch);
	} else if (hull_msg_is(body, "lease")) {
		handle_lease_ask(c, (uint32_t)ch, body);
	} else if (hull_msg_is(body, "free")) {
		handle_free(c, (uint32_t)ch, body);
	} else if (hull_msg_is(body, "leases")) {
		handle_leases(c, (uint32_t)ch);
	} else if (hull_msg_is(body, "members")) {
		handle_members(c, (uint32_t)ch, body);
	} else if (hull_msg_is(body, "claim")) {
		handle_claim(c, (uint32_t)ch, body);
	} else if (hull_msg_is(body, "hold")) {
		handle_hold(c, (uint32_t)ch, body);
	} else if (hull_msg_is(body, "settle")) {
		handle_settle(c, (uint32_t)ch, body);
	} else if (hull_msg_is(body, "broken")) {
		handle_broken(c, (uint32_t)ch, body);
	} else if (hull_msg_is(body, "pools")) {
		handle_pools(c, (uint32_t)ch);
	} else {
		send_error(c, (uint32_t)ch, "unsupported");
	}
}

/* A frontend has gone: its commands with it, and its machines unless
 * they keep. */
static void disconnect(client *c)
{
	for (unsigned i = 0u; i < MAX_EXECS; i++)
		if (execs[i].used && execs[i].client == c)
			close_exec(&execs[i]);
	for (unsigned i = 0u; i < MAX_MACHINES; i++) {
		slot    *s = &machines[i];
		unsigned kept = 0u;

		if (!s->used)
			continue;
		for (unsigned f = 0u; f < s->follower_count; f++) {
			if (s->followers[f].client != c)
				s->followers[kept++] = s->followers[f];
			else if (s->followers[f].holds)
				release_hold(s);
		}
		s->follower_count = kept;
		kept = 0u;
		for (unsigned f = 0u; f < s->stop_count; f++)
			if (s->stops[f].client != c)
				s->stops[kept++] = s->stops[f];
		s->stop_count = kept;
		if (s->owner == c) {
			s->owner = NULL;
			if (!s->keep) {
				stop_for(s, s->stop_ms, "asker gone");
			} else if (!s->exited) {
				char line[200];

				snprintf(line, sizeof line, "%s's frontend has gone; the machine runs on, as "
				         "(on_disconnect keep) says, %s", s->id,
				         s->kept ? "and a core after this one takes it back"
				                 : "until this core ends");
				on_log(NULL, 2, line);
			}
		}
	}
	hull_wire_close(&c->wire);
	free(c->out);
	memset(c, 0, sizeof *c);
	/* The closed commands' exits are queued: seen now, before any new
	 * stream could be given a freed one's pointer. */
	drain_events(1);
}

/* --- the loop ------------------------------------------------------------ */

/* Write what every frontend has waiting, and let go of those that went. */
static void flush_all(void)
{
	for (unsigned i = 0u; i < MAX_CLIENTS; i++)
		if (clients[i].used)
			flush(&clients[i], FLUSH_TURN);
	for (unsigned i = 0u; i < MAX_CLIENTS; i++)
		if (clients[i].used && (clients[i].dead || clients[i].closing)) {
			unheld_back(&clients[i]);
			bound_back(&clients[i]);
			disconnect(&clients[i]);
		}
}


static void end(int signal)
{
	(void)signal;
	ending = 1;
}

static int running_machines(void)
{
	for (unsigned i = 0u; i < MAX_MACHINES; i++)
		if (machines[i].used && !machines[i].exited)
			return 1;
	return 0;
}

static int any_clients(void)
{
	for (unsigned i = 0u; i < MAX_CLIENTS; i++)
		if (clients[i].used)
			return 1;
	return 0;
}

/* How many frontends there are besides `c`. */
static unsigned clients_but(const client *c)
{
	unsigned n = 0u;

	for (unsigned i = 0u; i < MAX_CLIENTS; i++)
		if (clients[i].used && &clients[i] != c)
			n++;
	return n;
}

/* Whether the core holds any machine, running, exited and not yet let
 * go of, or kept. */
static int any_machines(void)
{
	for (unsigned i = 0u; i < MAX_MACHINES; i++)
		if (machines[i].used)
			return 1;
	return 0;
}

/* hull/hosts, section 8.1's names for nss/nss_hull.c: a line per machine
 * the core holds, `ID ADDRESS`, as `ps` lists them. Rewritten whole, by a
 * rename, whenever the listing has changed, so a reader never sees half of
 * one; written only by the core that holds the lock, and removed by it as
 * it goes, before the lock is free. */
static char hosts_path[4200];
static char hosts_written[MAX_MACHINES * 96u];
static int  hosts_current;

static void sync_hosts(void)
{
	char   listing[sizeof hosts_written];
	char   fresh[sizeof hosts_path + 8u];
	size_t n = 0u;
	int    fd;

	listing[0] = '\0';
	for (unsigned i = 0u; i < MAX_MACHINES; i++) {
		const slot *s = &machines[i];

		if (s->used && s->address[0] != '\0')
			n += (size_t)snprintf(listing + n, sizeof listing - n, "%s %s\n", s->id, s->address);
	}
	if (hosts_path[0] == '\0' || (hosts_current && strcmp(listing, hosts_written) == 0))
		return;
	snprintf(fresh, sizeof fresh, "%s.new", hosts_path);
	fd = open(fresh, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0)
		return;
	if (write(fd, listing, n) != (ssize_t)n || close(fd) != 0 || rename(fresh, hosts_path) != 0) {
		unlink(fresh);
		return;  /* tried again the next time round */
	}
	snprintf(hosts_written, sizeof hosts_written, "%s", listing);
	hosts_current = 1;
}

/* The idle clock's: in whole seconds, an idle time begun at x.999 would be
 * over at the next tick, a millisecond later. */
static long long monotonic_ms(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (long long)now.tv_sec * 1000LL + now.tv_nsec / 1000000L;
}

/* The socket a frontend dials, `path` in `dir`, listened on: the fd, or
 * -1 with errno. A socket's path has 108 bytes, and a runtime directory
 * can be deeper: then it is named through a descriptor on its directory,
 * which the frontend does too. */
static int listen_at(const char *dir, const char *path)
{
	struct sockaddr_un address;
	int                listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	int                at = -1;
	int                saved;

	memset(&address, 0, sizeof address);
	address.sun_family = AF_UNIX;
	if (strlen(path) < sizeof address.sun_path) {
		strcpy(address.sun_path, path);
	} else if ((at = open(dir, O_PATH | O_DIRECTORY | O_CLOEXEC)) >= 0) {
		snprintf(address.sun_path, sizeof address.sun_path, "/proc/self/fd/%d/core.sock", at);
	}
	if (listener >= 0 && address.sun_path[0] != '\0' &&
	    bind(listener, (struct sockaddr *)&address, sizeof address) == 0 &&
	    chmod(path, 0600) == 0 && listen(listener, 16) == 0) {
		if (at >= 0)
			close(at);
		return listener;
	}
	saved = errno;
	if (listener >= 0)
		close(listener);
	if (at >= 0)
		close(at);
	errno = saved;
	return -1;
}

/*
 * Whether this core still holds its place, checked about once a second:
 * one core per user rests on the lock file being the one this core
 * locked, and on the socket path naming this core's socket. Something
 * outside that removes either -- a cleanup, a test, a hand -- lets a
 * second core start beside this one, or leaves this one running its
 * machines where no frontend can reach them; seen once, 2026-10-29, as a
 * machine ticking in one core while `ps` and `pause` reached another.
 * Each is said once in core.log, with this core's pid. A socket removed
 * while the lock is still this core's is bound again, since no other core
 * can hold that lock; a lock file replaced is only said, since another
 * core may by now hold the new one, and two cannot both rebind.
 */
#define PLACE_CHECK_MS 1000LL

/* What a going core gives its machines past their own grace, the engine's
 * KILL after it and its tidying among it. */
#define LAST_STOP_MS 60000LL

static struct stat place_lock;
static struct stat place_socket;
static int         place_said_lock;
static int         place_said_socket;

static int same_file(const struct stat *a, const struct stat *b)
{
	return a->st_dev == b->st_dev && a->st_ino == b->st_ino;
}

static void check_place(const char *dir, const char *path, const char *lock_path, int *listener)
{
	struct stat now;
	int         lock_ours = stat(lock_path, &now) == 0 && same_file(&now, &place_lock);

	if (!lock_ours && !place_said_lock) {
		fprintf(stderr, "hull core %ld: core.lock is no longer the file this core locked: "
		        "another core can start beside this one\n", (long)getpid());
		place_said_lock = 1;
	}
	if (stat(path, &now) == 0) {
		if (!same_file(&now, &place_socket) && !place_said_socket) {
			fprintf(stderr, "hull core %ld: core.sock is no longer this core's socket: "
			        "frontends reach another core\n", (long)getpid());
			place_said_socket = 1;
		}
		return;
	}
	if (errno != ENOENT)
		return;
	if (lock_ours) {
		int fresh = listen_at(dir, path);

		if (fresh >= 0 && stat(path, &place_socket) == 0) {
			close(*listener);
			*listener = fresh;
			fprintf(stderr, "hull core %ld: core.sock was removed while this core ran; "
			        "bound again\n", (long)getpid());
			place_said_socket = 0;
			return;
		}
		if (fresh >= 0)
			close(fresh);
	}
	if (!place_said_socket) {
		fprintf(stderr, "hull core %ld: core.sock was removed while this core ran, and "
		        "cannot be bound again: no frontend can reach this core\n", (long)getpid());
		place_said_socket = 1;
	}
}

static int core_loop(const char *host_arch, const char *broker_dir)
{
	char               dir[4096];
	char               path[4200];
	char               lock_path[4200];
	struct sigaction   action;
	const char        *runtime = getenv("XDG_RUNTIME_DIR");
	const char        *idle_text = getenv("HULL_CORE_IDLE");
	long long          idle = (idle_text != NULL ? strtol(idle_text, NULL, 10) : 30) * 1000LL;
	long long          idle_since = monotonic_ms();
	const char        *reason = NULL;
	int                lock;
	int                listener;
	int                logged = 0;
	long long          going_until;
	long long          place_checked = monotonic_ms();

	/* Which build this is, before anything could replace its file. */
	hull_wire_exe(core_exe, sizeof core_exe);

	/* A started core's log, named by the frontend that started it, which
	 * leaves its own output at /dev/null: appended to until this core
	 * holds the lock, so that a core that gives way, or one that fails
	 * before it, adds its line after the live core's rather than erasing
	 * them, as truncating it on opening once did. */
	{
		const char *log_path = getenv("HULL_CORE_LOG");
		int         log = log_path != NULL ?
		                  open(log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600) : -1;

		if (log >= 0) {
			dup2(log, 1);
			dup2(log, 2);
			close(log);
			logged = 1;
		}
		unsetenv("HULL_CORE_LOG");
	}

	if (broker_dir == NULL && (runtime == NULL || runtime[0] != '/')) {
		fprintf(stderr, "hull core: XDG_RUNTIME_DIR is not set\n");
		return 1;
	}
	if (broker_dir != NULL)
		snprintf(dir, sizeof dir, "%s", broker_dir);
	else
		snprintf(dir, sizeof dir, "%s/hull", runtime);
	if (broker_dir == NULL && mkdir(dir, 0700) != 0 && errno != EEXIST) {
		fprintf(stderr, "hull core: %s: %s\n", dir, strerror(errno));
		return 1;
	}
	/* One core per user: the lock is held for the core's life. A core
	 * that is going removes its socket before anything else, so a
	 * frontend that comes meanwhile starts this one. While the lock is
	 * held and there is no socket, this one waits for the lock, a
	 * minute at most, rather than leave that frontend with no core. A
	 * core with its socket is the one wanted, and this one gives way. */
	snprintf(path, sizeof path, "%s/core.sock", dir);
	snprintf(lock_path, sizeof lock_path, "%s/core.lock", dir);
	lock = open(lock_path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	for (int tries = 0; lock >= 0 && flock(lock, LOCK_EX | LOCK_NB) != 0; tries++) {
		struct timespec pause = { 0, 50000000L };

		if ((errno != EWOULDBLOCK && errno != EINTR) || tries == 1200 ||
		    access(path, F_OK) == 0) {
			close(lock);
			lock = -1;
			break;
		}
		nanosleep(&pause, NULL);
	}
	if (lock < 0) {
		fprintf(stderr, "hull core %ld: another core holds the lock; giving way\n",
		        (long)getpid());
		return 0;  /* another core has it, which is what was wanted */
	}
	/* The log is this core's from here: what one before it said is gone. */
	if (logged && ftruncate(2, 0) != 0) {
		/* Appended to, then, which loses nothing. */
	}
	fprintf(stderr, "hull core %ld: started\n", (long)getpid());
	if (ftruncate(lock, 0) == 0) {
		char pid[24];
		int  n = snprintf(pid, sizeof pid, "%ld\n", (long)getpid());

		if (write(lock, pid, (size_t)n) != n) {
			/* The pid is a convenience; the lock is what counts. */
		}
	}

	unlink(path);  /* a socket left by a core that died; the lock is ours */
	snprintf(hosts_path, sizeof hosts_path, "%s/hosts", dir);
	if ((listener = listen_at(dir, path)) < 0 || fstat(lock, &place_lock) != 0 ||
	    stat(path, &place_socket) != 0) {
		fprintf(stderr, "hull core: %s: %s\n", path, strerror(errno));
		return 1;
	}
	raise_nofile();
	if (pipe2(wake, O_CLOEXEC | O_NONBLOCK) != 0)
		return 1;
	hull_segment_on_magic(on_magic);
	/* A broker's socket is its group's, as the directory it was given is:
	 * the kernel's permission on it is the gate, not anything said here. */
	if (broker_mode) {
		struct stat is;

		if (stat(dir, &is) != 0 || chown(path, (uid_t)-1, is.st_gid) != 0 ||
		    chmod(path, 0660) != 0) {
			fprintf(stderr, "hull broker: %s: %s\n", path, strerror(errno));
			return 1;
		}
	}

	hull_registry_init(&registry, host_arch);
	if (broker_mode) {
		/* No engine: nothing here can start a machine. */
	} else if (hull_registry_add(&registry, hull_engine_docker(&host_ops), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_add(&registry, hull_engine_qemu(&host_ops), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_add(&registry, hull_engine_virtualbox(&host_ops), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_add(&registry, hull_engine_chroot(&host_ops), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_add(&registry, hull_engine_dosbox(&host_ops), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_add(&registry, hull_engine_nes(&host_ops), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_add(&registry, hull_engine_genesis(&host_ops), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_add(&registry, hull_engine_apple2(&host_ops), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_add(&registry, hull_engine_dosemu(&host_ops), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_add(&registry, hull_engine_hw(&host_ops), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_add(&registry, hull_engine_qemu_pc(&host_ops), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_add(&registry, hull_engine_86box(&host_ops), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_add(&registry, hull_engine_virtualbox_pc(&host_ops), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_add(&registry, hull_engine_android_emulator(&host_ops), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_add(&registry, hull_engine_cuttlefish(&host_ops), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_add(&registry, hull_engine_android_device(&host_ops), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_set_default(&registry, "ns", "chroot") != HULL_REGISTRY_OK ||
	    hull_registry_set_default(&registry, "pc", "qemu-pc") != HULL_REGISTRY_OK) {
		fprintf(stderr, "hull core: a built-in engine is refused: %s\n", reason);
		return 1;
	}
	snprintf(lease_dir, sizeof lease_dir, "%s/leases", dir);
	if (!broker_mode)
		hull_runs_open(dir);
	if (mkdir(lease_dir, 0700) != 0 && errno != EEXIST)
		lease_dir[0] = '\0';  /* no lease can be kept, so none is given */
	else
		load_leases();
	snprintf(held_dir, sizeof held_dir, "%s/held", dir);
	if (!broker_mode && mkdir(held_dir, 0700) != 0 && errno != EEXIST)
		held_dir[0] = '\0';
	snprintf(kept_dir, sizeof kept_dir, "%s/machines", dir);
	if (broker_mode || (mkdir(kept_dir, 0700) != 0 && errno != EEXIST))
		kept_dir[0] = '\0';  /* nothing is kept, and nothing taken back */
	else
		adopt_kept();
	snprintf(secrets_root, sizeof secrets_root, "%s/secrets", dir);
	if (broker_mode || (mkdir(secrets_root, 0700) != 0 && errno != EEXIST))
		secrets_root[0] = '\0';  /* no machine with secrets can run */
	else
		remove_stale_secrets();
	snprintf(ssh_root, sizeof ssh_root, "%s/ssh", dir);
	if (broker_mode || (mkdir(ssh_root, 0700) != 0 && errno != EEXIST))
		ssh_root[0] = '\0';  /* no machine with (ssh true) can run */
	if (!broker_mode) {
		/* The persistent per-machine host keys, where the store is, so
		 * they outlive a core and a reboot as machine state (section 8.1
		 * item 2): $XDG_DATA_HOME/hull/machines or ~/.local/share's. Empty
		 * if neither says where, and then a host key is ephemeral. */
		const char *data = getenv("XDG_DATA_HOME");
		const char *home = getenv("HOME");
		char        base[4100];

		base[0] = '\0';
		if (data != NULL && data[0] == '/')
			snprintf(base, sizeof base, "%s/hull", data);
		else if (home != NULL && home[0] == '/')
			snprintf(base, sizeof base, "%s/.local/share/hull", home);
		/* The data home and its machines directory, made whole, the data
		 * home's parents too, as the XDG spec has a program do where they
		 * are not there yet; empty host_key_root means ephemeral host keys
		 * and moved addresses kept for the run only. */
		if (base[0] == '\0' || make_dirs(base) != 0)
			host_key_root[0] = '\0';
		else {
			snprintf(host_key_root, sizeof host_key_root, "%s/machines", base);
			if (mkdir(host_key_root, 0700) != 0 && errno != EEXIST)
				host_key_root[0] = '\0';
		}
	}

	memset(&action, 0, sizeof action);
	action.sa_handler = end;
	sigaction(SIGINT, &action, NULL);
	sigaction(SIGTERM, &action, NULL);
	action.sa_handler = SIG_IGN;
	sigaction(SIGPIPE, &action, NULL);
	sigaction(SIGHUP, &action, NULL);

	/* Idle from now, when a frontend can reach it: a core that waited
	 * for the lock has a frontend coming, which an idle clock started
	 * before the wait would have it leave before it could arrive. */
	idle_since = monotonic_ms();
	while (!ending) {
		struct pollfd fds[2u + MAX_CLIENTS];
		client       *owners[2u + MAX_CLIENTS];
		nfds_t        n = 0u;
		int           timeout = -1;
		int           busy;

		/* Before each wait, so that the first, before any request, replaces
		 * what a core that died left, which is not true. */
		sync_hosts();
		fds[n++] = (struct pollfd){ listener, POLLIN, 0 };
		fds[n++] = (struct pollfd){ wake[0], POLLIN, 0 };
		for (unsigned i = 0u; i < MAX_CLIENTS; i++) {
			if (clients[i].used) {
				short events = POLLIN;

				if (clients[i].out_sent < clients[i].out_length)
					events |= POLLOUT;
				owners[n] = &clients[i];
				fds[n++]  = (struct pollfd){ clients[i].wire.fd, events, 0 };
			}
		}
		end_leases_due();
		/* Machines placed on airs: their tables again while one moves. */
		if (places_due >= 0 && monotonic_ms() >= places_due) {
			long long now = monotonic_ms();
			long      next;

			/* A step asked for at once (0) is never late; one due by
			 * the clock is, by however far past it the loop came. */
			step_late_ms = places_due > 0 ? now - places_due : 0;
			if (step_late_ms > 100)
				places_late(now);
			places_stepping(now);
			next = hull_places_step(now, tell_places);
			places_stepped(now);
			places_due = next < 0 ? -1 : monotonic_ms() + next;
		}
		/* GNSS receivers: their NMEA at each second of the host's clock. */
		if (gnss_due < 0 && gnss_count != 0u)
			gnss_due = 0;
		if (gnss_due >= 0 && monotonic_ms() >= gnss_due)
			gnss_due = gnss_step();
		sample_usage(SAMPLE_MS);
		admit_waiting();
		if (!broker_mode)
			settle_held();
		/* A core stays for what it owes a broker; a broker stays. */
		busy = any_clients() || running_machines() || held_pending || broker_mode;
		if (!busy) {
			long long waited = monotonic_ms() - idle_since;

			if (waited >= idle)
				break;
			timeout = (int)(idle - waited);
		}
		/* Woken at least once a second to see that its place is its. */
		if (monotonic_ms() - place_checked >= PLACE_CHECK_MS) {
			check_place(dir, path, lock_path, &listener);
			fds[0].fd     = listener;
			place_checked = monotonic_ms();
		}
		if (timeout < 0 || timeout > (int)PLACE_CHECK_MS)
			timeout = (int)PLACE_CHECK_MS;
		if (places_due >= 0) {
			long long wait = places_due - monotonic_ms();

			if (wait < (long long)timeout)
				timeout = wait < 0 ? 0 : (int)wait;
		}
		if (gnss_due >= 0) {
			long long wait = gnss_due - monotonic_ms();

			if (wait < (long long)timeout)
				timeout = wait < 0 ? 0 : (int)wait;
		}
		fds[0].events = POLLIN;
		if (monotonic_ms() < accept_after) {
			fds[0].events = 0;
			if (timeout > (int)ACCEPT_PAUSE_MS)
				timeout = (int)ACCEPT_PAUSE_MS;
		}
		if (poll(fds, n, timeout) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		/* Idle from the end of the wait that was busy, not its start: a
		 * client quiet before it left, or a machine before it ended, is
		 * not idle time. */
		if (busy)
			idle_since = monotonic_ms();
		if (fds[1].revents != 0)
			drain_events(0);
		if (fds[0].revents & POLLIN) {
			/* Non-blocking, so that a frontend that stops reading
			 * stalls nothing: what it is sent waits in its queue. */
			int fd = accept4(listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);

			/* Out of descriptors the listener stays readable, and the loop
			 * would spin on it: measured, a whole CPU. */
			if (fd < 0 && (errno == EMFILE || errno == ENFILE))
				accept_after = monotonic_ms() + ACCEPT_PAUSE_MS;
			for (unsigned i = 0u; fd >= 0 && i < MAX_CLIENTS; i++) {
				if (!clients[i].used) {
					if (hull_wire_open(&clients[i].wire, fd, HULL_WIRE_FROM_CLIENT) == 0) {
						clients[i].used = 1;
						client_generation[i]++;
						if (broker_mode)
							name_peer(&clients[i], fd);
						else
							own_peer(&clients[i], fd);
						fd = -1;
					}
				}
			}
			if (fd >= 0)
				close(fd);
		}
		for (nfds_t i = 2u; i < n; i++) {
			client          *c = owners[i];
			hull_wire_status status;
			hull_sexpr_doc   body;

			if ((fds[i].revents & (POLLIN | POLLHUP | POLLERR)) == 0 || !c->used)
				continue;
			status = hull_wire_fill(&c->wire);
			while (status == HULL_WIRE_OK &&
			       (status = hull_wire_next(&c->wire, &body)) == HULL_WIRE_OK)
				handle(c, &body);
			if (status == HULL_WIRE_CLOSED || status == HULL_WIRE_BROKEN)
				c->dead = 1;
		}
		flush_all();
	}

	fprintf(stderr, "hull core %ld: going\n", (long)getpid());
	/* Going. A frontend that comes now must not reach a core that will
	 * never answer it, so this one stops listening at once; one that
	 * comes starts a core of its own, which waits for the lock. */
	unlink(path);
	close(listener);

	/* Every machine still running is stopped, and waited for: let go of
	 * first, since no run will read what they write now. */
	for (unsigned i = 0u; i < MAX_MACHINES; i++)
		if (machines[i].used)
			release_hold(&machines[i]);
	/* Every machine still running is stopped, and waited for. */
	for (unsigned i = 0u; i < MAX_MACHINES; i++)
		if (machines[i].used && !machines[i].exited)
			stop_for(&machines[i], machines[i].stop_ms, "core going");
	going_until = monotonic_ms() + LAST_STOP_MS;
	for (unsigned i = 0u; i < MAX_MACHINES; i++)
		if (machines[i].used && !machines[i].exited &&
		    going_until < monotonic_ms() + machines[i].stop_ms + LAST_STOP_MS)
			going_until = monotonic_ms() + machines[i].stop_ms + LAST_STOP_MS;
	/* Each given its own grace and the engine's KILL after it. A second
	 * signal ends the wait for the machines' ends, not the machines: it
	 * had the core leave, and their frontends say it went away. */
	while (running_machines()) {
		struct pollfd fd = { wake[0], POLLIN, 0 };
		long long     left = going_until - monotonic_ms();

		if (left <= 0) {
			fprintf(stderr, "hull core %ld: a machine told to stop has not ended in its time; "
			        "leaving it\n", (long)getpid());
			break;
		}
		if (poll(&fd, 1u, left < 1000 ? (int)left : 1000) <= 0)
			continue;
		drain_events(1);
		flush_all();
	}
	/* What the machines' ends left to say, given a second a frontend. */
	for (unsigned i = 0u; i < MAX_CLIENTS; i++) {
		struct timeval patience = { 1, 0 };
		int            flags;

		if (!clients[i].used)
			continue;
		flags = fcntl(clients[i].wire.fd, F_GETFL);
		fcntl(clients[i].wire.fd, F_SETFL, flags & ~O_NONBLOCK);
		setsockopt(clients[i].wire.fd, SOL_SOCKET, SO_SNDTIMEO, &patience, sizeof patience);
		flush(&clients[i], SIZE_MAX);
	}
	unlink(hosts_path);
	close(lock);
	return 0;
}

int hull_core_run(const char *host_arch)
{
	return core_loop(host_arch, NULL);
}

/* What the group may ask is one thing and what it may write another: a
 * member who can write DIR or pools.conf sets its own capacity and removes
 * another's lease, whatever the socket's permission says. So, as sshd will
 * not take an authorized_keys its owner alone cannot write, a broker will
 * not start on them: measured, a pools.conf under an ordinary umask of
 * 0002 was rewritten by a member. */
static int broker_private(const char *path)
{
	struct stat is;

	if (stat(path, &is) != 0)
		return errno == ENOENT ? 0 : -1;
	if (is.st_uid != getuid() || (is.st_mode & 022) != 0) {
		fprintf(stderr, "hull broker: %s is writable by others, who could then hold what they like; "
		        "it must be this account's, and mode 750 or less\n", path);
		return -1;
	}
	return 0;
}

/* `hull broker DIR` (section 4.12): this core's leases, queue and pools
 * with no engine, for every user who can reach DIR/core.sock, as the
 * group of DIR says. Its pools are DIR/pools.conf and its marks of a
 * broken board DIR/hull/boards, what a holder said being in DIR's log. */
int hull_broker_run(const char *dir)
{
	char config[4200];

	broker_mode = 1;
	snprintf(config, sizeof config, "%s/pools.conf", dir);
	if (broker_private(dir) != 0 || broker_private(config) != 0)
		return 1;
	hull_pool_config(config);
	setenv("XDG_DATA_HOME", dir, 1);
	return core_loop("none", dir);
}
