/*
 * hull_fuzznet.c -- hull's hosts over fuzznet (project.md section 4.10,
 * #fuzznet-hosts), a program of its own, so that hull links none of it.
 *
 *     hull-fuzznet serve [OPTION...]   this host's end: fuzznet's node, with
 *                                      one procedure more, `hull`
 *     hull-fuzznet dial HOST           stdin and stdout joined to HOST's
 *                                      core, which `hull -H fuzznet://HOST`
 *                                      runs as it runs `ssh HOST hull dial`
 *
 * and `hosts`, `permit`, `invite` and `join`, which set that up.
 *
 * Both ends are calls of a procedure. fuzznet has words said in a session
 * too, which would carry more, but only in the one process of a user's that
 * serves the node: another program of theirs often is that one, and this
 * one then follows it, where a call reaches it and a word does not.
 *
 * The near end asks and the far end only answers, since a procedure runs
 * inside the node and must not wait. So the far core's output is fetched:
 * at once while anything moves, and less often the longer nothing does.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "chain/service.h"
#include "flog.h"
#include "flog_output_stdio.h"
#include "local/client.h"
#include "local/escape.h"
#include "local/vocabulary.h"
#include "node/daemon.h"

#include "relay.h"

#define PROCEDURE  "hull"
#define PERMIT_KEY "remote/permit/" PROCEDURE

/* Connections other hosts hold here at once. */
#define SESSIONS   64u
/* One whose host has asked nothing for this long is given up, and a host
 * that has been answered nothing for less gives its own up. */
#define KEPT_MS    60000u
#define TRYING_MS  45000u
#define OPENING_MS 10000u
/* How long the near end waits before it asks again, nothing moving. */
#define SOONEST_MS 4
#define LATEST_MS  500

#ifdef HULL_RELAY_NO_LOG
#define RELAY_LOG(subsystem, level, ...) ((void)0)
#else
#define RELAY_LOG(subsystem, level, ...) flog_printf(log_to, subsystem, level, 0, __VA_ARGS__)
#endif
static flog_t *log_to;

static uint64_t now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

/* hull beside this program, or on PATH; HULL_REMOTE_HULL names another. */
static const char *hull_program(char *out, size_t cap)
{
	const char *given = getenv("HULL_REMOTE_HULL");
	ssize_t     n;
	char       *slash;

	if (given != NULL && given[0] != '\0')
		return given;
	n = readlink("/proc/self/exe", out, cap - 1u);
	if (n > 0) {
		out[n] = '\0';
		slash = strrchr(out, '/');
		if (slash != NULL && (size_t)(slash - out) + sizeof "/hull" <= cap) {
			strcpy(slash, "/hull");
			if (access(out, X_OK) == 0)
				return out;
		}
	}
	return "hull";
}

/* --- this host's end ------------------------------------------------------ */

typedef struct session {
	int            used;
	uint8_t        host[FZN_PUBKEY_LEN];
	uint8_t        id[HULL_RELAY_SESSION];
	hull_relay_end end;
	uint64_t       heard;
} session;

static session  sessions[SESSIONS];
static int      permitted;      /* a rule on this host says who may call */
static uint64_t permit_next;

static void host_words(const uint8_t host[FZN_PUBKEY_LEN], char out[17])
{
	for (unsigned i = 0u; i < 8u; i++)
		snprintf(out + 2u * i, 3u, "%02x", host[i]);
}

/* This user's core on a socket: `hull dial`, which starts one where none
 * runs; or a command of their store's, `hull store-dial`. Its parent ends at once, so that it is init's to reap and not
 * fuzznet's, whose process this is; it ends when the socket does. */
static int core_socket(const char *dial)
{
	char        room[PATH_MAX];
	const char *program = hull_program(room, sizeof room);
	int         pair[2];
	pid_t       child;

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0)
		return -1;
	child = fork();
	if (child == 0) {
		sigset_t none;

		if (fork() != 0)
			_exit(0);
		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);
		signal(SIGPIPE, SIG_DFL);
		signal(SIGTERM, SIG_DFL);
		signal(SIGINT, SIG_DFL);
		if (dup2(pair[1], 0) < 0 || dup2(pair[1], 1) < 0)
			_exit(126);
		/* The node's sockets and its claim on the store are not the core's
		 * to hold, which may outlive this process by days. */
		close_range(3u, ~0u, 0);
		setsid();
		execlp(program, "hull", dial, (char *)NULL);
		_exit(127);
	}
	close(pair[1]);
	if (child < 0) {
		close(pair[0]);
		return -1;
	}
	while (waitpid(child, NULL, 0) < 0 && errno == EINTR)
		;
	fcntl(pair[0], F_SETFL, O_NONBLOCK);
	return pair[0];
}

static void end_session(session *s, const char *why)
{
	char host[17];

	host_words(s->host, host);
	RELAY_LOG("session", FLOG_INFO, "the connection of host %s to this user's core is closed: %s", host,
	          why);
	close(s->end.fd);
	hull_relay_end_close(&s->end);
	s->used = 0;
}

static session *session_of(const uint8_t *host, const uint8_t *id)
{
	for (unsigned i = 0u; i < SESSIONS; i++)
		if (sessions[i].used && memcmp(sessions[i].host, host, FZN_PUBKEY_LEN) == 0 &&
		    memcmp(sessions[i].id, id, HULL_RELAY_SESSION) == 0)
			return &sessions[i];
	return NULL;
}

/* A session begun, or the one an ask heard twice began; NULL with why. */
static session *open_session(const uint8_t *host, const uint8_t *id, const char *dial, const char **why)
{
	session    *s = session_of(host, id);
	const char *user = fzn_daemon_call_claimed_user();
	char        name[17];
	int         fd;

	if (s != NULL)
		return s;
	for (unsigned i = 0u; i < SESSIONS && s == NULL; i++)
		if (!sessions[i].used)
			s = &sessions[i];
	host_words(host, name);
	if (s == NULL) {
		RELAY_LOG("session", FLOG_WARNING, "host %s refused a connection to this user's core: "
		          "%u are held, the most there may be", name, SESSIONS);
		*why = "it holds as many connections as it may";
		return NULL;
	}
	fd = core_socket(dial);
	if (fd < 0 || hull_relay_end_open(&s->end, fd) != 0) {
		RELAY_LOG("session", FLOG_ERROR, "no connection to this user's core for host %s: %s", name,
		          strerror(errno));
		if (fd >= 0)
			close(fd);
		*why = "it could not start `hull dial`";
		return NULL;
	}
	s->used = 1;
	memcpy(s->host, host, FZN_PUBKEY_LEN);
	memcpy(s->id, id, HULL_RELAY_SESSION);
	RELAY_LOG("session", FLOG_INFO, "host %s, for its user %s, is connected to this user's %s", name,
	          user != NULL ? user : "(not said)", strcmp(dial, "dial") == 0 ? "core" : "store");
	return s;
}

static size_t answer_asked(const uint8_t *caller, const hull_relay_asked *asked, size_t letters,
                           char out[HULL_RELAY_BINARY_LETTERS + 1u])
{
	const char *why = "";
	session    *s;
	char        name[256] = "";

	if (asked->does == HULL_RELAY_NAME) {
		gethostname(name, sizeof name - 1u);
		return hull_relay_answer(NULL, permitted ? HULL_RELAY_NAMED : HULL_RELAY_CLOSED, name, letters, out);
	}
	/* A follower's procedure is open to every host of the estate where no
	 * rule is set, whatever it asks for itself (fuzznet's call_remote), so
	 * that there is a rule is asked here: the node holds callers to it. */
	if (!permitted)
		return hull_relay_answer(NULL, HULL_RELAY_REFUSED,
		                         "it lets no other host use its hull: there, `hull-fuzznet permit member`, "
		                         "or `permit HOST` for one", letters, out);
	if (asked->does == HULL_RELAY_OPEN || asked->does == HULL_RELAY_STORE) {
		s = open_session(caller, asked->session, asked->does == HULL_RELAY_OPEN ? "dial" : "store-dial",
		                 &why);
		if (s == NULL)
			return hull_relay_answer(NULL, HULL_RELAY_REFUSED, why, letters, out);
		s->heard = now_ms();
		return hull_relay_answer(NULL, HULL_RELAY_GOING, NULL, letters, out);
	}
	s = session_of(caller, asked->session);
	if (s == NULL)
		return hull_relay_answer(NULL, HULL_RELAY_UNKNOWN, NULL, letters, out);
	s->heard = now_ms();
	if (asked->does == HULL_RELAY_GONE) {
		end_session(s, "its frontend has ended");
		return hull_relay_answer(NULL, HULL_RELAY_UNKNOWN, NULL, letters, out);
	}
	hull_relay_hear_ask(&s->end, asked);
	/* As much as is there, a message's end being needed to send any. */
	for (uint32_t had = ~0u; hull_relay_end_wants(&s->end) && had != s->end.reader.frames.have;) {
		had = s->end.reader.frames.have;
		hull_relay_end_read(&s->end);
	}
	if (s->end.broken) {
		end_session(s, "what was said on it was no message of hull's, or memory ran out");
		return hull_relay_answer(NULL, HULL_RELAY_UNKNOWN, NULL, letters, out);
	}
	return hull_relay_answer(&s->end, hull_relay_end_done(&s->end) ? HULL_RELAY_ENDED : HULL_RELAY_GOING,
	                         NULL, letters, out);
}

static size_t called(void *ctx, const uint8_t *caller, const fzn_peer_t *peer, const uint8_t *args,
                     size_t length, uint8_t *answer, size_t cap)
{
	char             out[HULL_RELAY_BINARY_LETTERS + 1u];
	hull_relay_asked asked;
	size_t           n;

	(void)ctx;
	(void)peer;
	size_t           letters = cap < HULL_RELAY_ANSWER_LETTERS ? cap : HULL_RELAY_ANSWER_LETTERS;

	if (caller == NULL)
		n = hull_relay_answer(NULL, HULL_RELAY_REFUSED,
		                      "this host's own users have hull, and a visitor has none of its user's", letters, out);
	else if (!hull_relay_read_ask((const char *)args, length, &asked))
		n = hull_relay_answer(NULL, HULL_RELAY_REFUSED, "that is no call this hull-fuzznet knows", letters, out);
	else
		n = answer_asked(caller, &asked, asked.room < cap ? asked.room : cap, out);
	if (n > cap)
		return 0u;
	memcpy(answer, out, n);
	return n;
}

static void tick(void *ctx, uint64_t wall)
{
	uint64_t now = now_ms();

	(void)ctx;
	(void)wall;
	for (unsigned i = 0u; i < SESSIONS; i++) {
		if (!sessions[i].used)
			continue;
		hull_relay_end_write(&sessions[i].end);
		if (now - sessions[i].heard > KEPT_MS)
			end_session(&sessions[i], "its host has asked nothing for a minute");
	}
	if (now >= permit_next) {
		uint8_t value[512];
		size_t  length = 0u;
		int     found = fzn_daemon_setting_here((const uint8_t *)PERMIT_KEY, sizeof PERMIT_KEY - 1u,
		                                        value, sizeof value, &length);
		int     is = found == 1 && length > 0u && !(length == 4u && memcmp(value, "none", 4u) == 0);

		permit_next = now + 2000u;
		/* Not answered is not changed: the node is busy, and the hosts it
		 * let in were let in by a rule it holds still. */
		if (found >= 0 && is != permitted) {
			permitted = is;
			RELAY_LOG("permit", FLOG_NOTE, is ? "hosts may use this user's hull, as "
			          PERMIT_KEY " says: %.*s" : "no host may use this user's hull any more%.*s",
			          is ? (int)length : 0, (const char *)value);
		}
	}
}

static int serve(int argc, char **argv)
{
	static const fzn_daemon_procedure_t procedures[] = {
		{ .name = PROCEDURE, .call = called, .rule = NULL },
	};
	static fzn_daemon_ext_t ext = { .procedures = procedures, .n_procedures = 1u, .tick = tick };
	static char             service[48], product[48];
	static flog_t           output;
	static flog_t           own;
	static flog_connection_t joined;
	char                  **handed = calloc((size_t)argc + 4u, sizeof *handed);
	int                     n = 0;

	if (handed == NULL)
		return 1;
	init_flog_output_stderr(&output, NULL, FLOG_ACCEPT_INFO);
	init_flog_t(&own);
	own.name = (char *)"hull-fuzznet";
	own.accepted_msg_type = FLOG_ACCEPT_ALL;
	flog_connect(&own, &joined, &output, FLOG_ACCEPT_ALL);
	log_to = &own;
	/* The estate and the store are this user's, shared with their other
	 * programs of fuzznet's, whichever of them starts first; so what is
	 * said here is what those say (fuzznet's #one-pairing). */
	snprintf(service, sizeof service, "--fuzznet-service=%u", (unsigned)FZN_SERVICE_NODE);
	snprintf(product, sizeof product, "--fuzznet-product=%u", (unsigned)FZN_PRODUCT_HOST);
	handed[n++] = argv[0];
	handed[n++] = service;
	handed[n++] = product;
	for (int i = 2; i < argc; i++)
		handed[n++] = argv[i];
	if (argc == 2)
		handed[n++] = (char *)"--udp-port=span";
	ext.restart_argv = argv;
	signal(SIGPIPE, SIG_IGN);
	return fzn_daemon_main(n, handed, &ext);
}

/* --- asking the node ------------------------------------------------------ */

/* One line to this user's node: 1 with what it said after `ok `, or 0 with
 * why not, in `out`. */
static int ask_node(const char *verb, const char *words, char *out, size_t cap)
{
	const char       *given = getenv("HULL_FUZZNET_SOCKET");
	uint8_t           reply[FZN_REPLY_MAX + 1u];
	size_t            length = 0u;
	int               fd = -1;
	fzn_client_err_t  said;

	said = given != NULL && given[0] != '\0' ? fzn_client_connect(given, &fd) :
	       fzn_client_connect_default(&fd);
	if (said != FZN_CLIENT_OK) {
		snprintf(out, cap, "no fuzznet node of yours runs here (%s): start one, `hull-fuzznet serve`",
		         fzn_client_err_str(said));
		return 0;
	}
	said = fzn_client_send(fd, (const uint8_t *)verb, strlen(verb), (const uint8_t *)words,
	                       strlen(words));
	if (said == FZN_CLIENT_OK)
		said = fzn_client_recv(fd, reply, sizeof reply, &length, 15000u);
	fzn_client_close(fd);
	if (said != FZN_CLIENT_OK) {
		snprintf(out, cap, "the fuzznet node here did not answer: %s", fzn_client_err_str(said));
		return 0;
	}
	if (length == 2u && memcmp(reply, "ok", 2u) == 0) {
		out[0] = '\0';
		return 1;
	}
	if (length > 3u && memcmp(reply, "ok ", 3u) == 0) {
		snprintf(out, cap, "%.*s", (int)(length - 3u), (const char *)reply + 3);
		return 1;
	}
	snprintf(out, cap, "%.*s", (int)length, (const char *)reply);
	return 0;
}

/* One call of `host`'s procedure. */
static int call(const char *host, const char *letters, char *out, size_t cap)
{
	char words[FZN_REQUEST_MAX];

	if ((size_t)snprintf(words, sizeof words, PROCEDURE " at %s %s", host, letters) >= sizeof words) {
		snprintf(out, cap, "the call is too long");
		return 0;
	}
	return ask_node("rrpc", words, out, cap);
}

typedef struct far_host {
	char          key[2u * FZN_PUBKEY_LEN + 1u];
	char          name[256];
	hull_relay_is is;
	int           answered;
	char          why[256];
} far_host;

/* What `host` calls itself. */
static void ask_name(far_host *host)
{
	static const uint8_t nobody[HULL_RELAY_SESSION];
	char                 letters[HULL_RELAY_BINARY_LETTERS + 1u];
	char                 said[FZN_REPLY_MAX + 1u];

	hull_relay_ask(NULL, HULL_RELAY_NAME, nobody, HULL_RELAY_ASK_LETTERS, HULL_RELAY_ANSWER_LETTERS, letters);
	host->answered = call(host->key, letters, said, sizeof said);
	if (host->answered && !hull_relay_hear_answer(NULL, said, strlen(said), &host->is, host->name,
	                                              sizeof host->name)) {
		host->answered = 0;
		snprintf(said, sizeof said, "its hull-fuzznet speaks another version");
	}
	if (!host->answered)
		snprintf(host->why, sizeof host->why, "%.*s", (int)sizeof host->why - 1, said);
}

/* The estate's other hosts, each given to `each` until it returns 0. 1, or
 * 0 having said why they cannot be listed. */
static int each_host(int (*each)(void *ctx, far_host *host), void *ctx)
{
	unsigned long from = 0u;

	for (unsigned page = 0u; page < 256u; page++) {
		char          words[64];
		char          said[FZN_REPLY_MAX + 1u];
		char         *rest = NULL;
		unsigned long total, rows = 0u;
		unsigned      field = 0u;

		snprintf(words, sizeof words, "sibling %lu", from);
		if (!ask_node("list", words, said, sizeof said)) {
			fprintf(stderr, "hull-fuzznet: %s\n", said);
			return 0;
		}
		/* `TOTAL FROM KEY,... KEY,...` */
		total = strtoul(said, NULL, 10);
		for (char *word = strtok_r(said, " ", &rest); word != NULL; word = strtok_r(NULL, " ", &rest)) {
			far_host host = { .answered = 0 };

			if (field++ < 2u || strspn(word, "0123456789abcdef") != 2u * FZN_PUBKEY_LEN)
				continue;
			rows++;
			memcpy(host.key, word, 2u * FZN_PUBKEY_LEN);
			if (!each(ctx, &host))
				return 1;
		}
		from += rows;
		if (rows == 0u || from >= total)
			break;
	}
	return 1;
}

static int print_host(void *ctx, far_host *host)
{
	*(unsigned *)ctx += 1u;
	ask_name(host);
	printf("%s\t%s\t%s\n", host->key, host->answered ? host->name : "-",
	       !host->answered ? host->why : host->is == HULL_RELAY_NAMED ? "lets hosts use its hull" :
	       "lets no host use its hull");
	fflush(stdout);
	return 1;
}

typedef struct sought {
	const char *name;
	int         by_key;
	unsigned    found;
	unsigned    looked;
	unsigned    silent;   /* which did not answer, so may be it */
	char        why[256]; /* the last of those's */
	char        key[2u * FZN_PUBKEY_LEN + 1u];
} sought;

static int seek(void *ctx, far_host *host)
{
	sought *want = ctx;
	int     is;

	want->looked++;
	if (!want->by_key)
		ask_name(host);
	is = want->by_key ? strncmp(host->key, want->name, strlen(want->name)) == 0 :
	     host->answered && strcasecmp(host->name, want->name) == 0;
	if (is && want->found++ == 0u)
		strcpy(want->key, host->key);
	if (!want->by_key && !host->answered) {
		want->silent++;
		strcpy(want->why, host->why);
	}
	return 1;
}

static void pause_ms(long ms)
{
	struct timespec t = { ms / 1000, ms % 1000 * 1000000L };

	nanosleep(&t, NULL);
}

/* Every host asked whether it is called that; and asked again for a while
 * where none is and one did not answer. A node that missed one answer may
 * refuse the next calls at once, and a name asked for once was then no
 * host's, though the host was there. */
static int seek_named(sought *want)
{
	const uint64_t began = now_ms();

	for (;;) {
		want->looked = want->silent = 0u;
		if (!each_host(seek, want))
			return 0;
		if (want->found != 0u || want->silent == 0u || now_ms() - began > OPENING_MS)
			return 1;
		RELAY_LOG("name", FLOG_INFO, "no host that answers is called %s, and %u did not answer (%s): asked again",
		          want->name, want->silent, want->why);
		pause_ms(200);
	}
}

/* Why the estate has no other host. A join is asked for again and again
 * and says nothing by itself: where the other end's firewall drops it, that
 * is all this end ever sees. */
static void say_alone(void)
{
	char said[FZN_REPLY_MAX + 1u];

	fputs(ask_node("get", "join", said, sizeof said) && strcmp(said, "asking") == 0 ?
	      "this host's `join` has had no answer yet, and is asked again: the host that invited it has to run its "
	      "node, be found at the address and port it gave `hull-fuzznet address`, and have a firewall that lets "
	      "that UDP port in\n" :
	      "this host's fuzznet estate has no other host: `hull-fuzznet invite` on one and `join` on the other "
	      "make it\n", stderr);
}

/* The key of the host `name` means: its name, or 8 letters of its key or
 * more. 1, or 0 having said why. */
static int find_host(const char *name, char key[2u * FZN_PUBKEY_LEN + 1u])
{
	sought want = { .name = name };
	size_t length = strlen(name);

	want.by_key = length >= 8u && length <= 2u * FZN_PUBKEY_LEN &&
	              strspn(name, "0123456789abcdef") == length;
	if (want.by_key ? !each_host(seek, &want) : !seek_named(&want))
		return 0;
	/* A machine may be called what a key could begin with. */
	if (want.by_key && want.found == 0u && length < 64u) {
		want.by_key = 0;
		if (!seek_named(&want))
			return 0;
	}
	if (want.found == 0u && want.looked == 0u) {
		fprintf(stderr, "hull-fuzznet: %s: ", name);
		say_alone();
	} else if (want.found == 0u && want.silent != 0u)
		fprintf(stderr, "hull-fuzznet: %s: no host of the estate that answers is called that, and %u did not "
		        "answer: %s; `hull-fuzznet hosts` lists them\n", name, want.silent, want.why);
	else if (want.found == 0u)
		fprintf(stderr, "hull-fuzznet: %s: no host of the estate that answers is called that: `hull-fuzznet "
		        "hosts` lists them\n", name);
	else if (want.found > 1u)
		fprintf(stderr, "hull-fuzznet: %s: %u hosts are that: give more of its key, which "
		        "`hull-fuzznet hosts` lists\n", name, want.found);
	if (want.found != 1u)
		return 0;
	strcpy(key, want.key);
	return 1;
}

/* --- the asking end ------------------------------------------------------- */

/* Whether the node's refusal will be the same the next time. */
static int is_final(const char *why)
{
	return strncmp(why, "denied", 6u) == 0 || strncmp(why, "malformed", 9u) == 0 ||
	       strstr(why, "no procedure") != NULL || strstr(why, "not one this node reaches") != NULL ||
	       strncmp(why, "no fuzznet node", 15u) == 0;
}

/* One exchange, asked again while it goes unanswered, `trying` ms at most:
 * 1 with what the far end says it is, or 0 having said why. */
/* A node here or there that takes no binary call, one of fuzznet's from
 * before its sec 1901: the text call from then on, of a part a tenth the size. */
static int binary_lost;

/* One call of `key`'s procedure in binary, 4096 bytes each way: 1 with the
 * answer in `out`, ended, or 0. fuzznet's local binary call (its
 * node/rrpc_local.situ), spoken here, as its typed client is not in the
 * node's library: `call_at`, CMD 16 and op 130, the host and the name and
 * the arguments, each message after two bytes of its length; answered by
 * `part`s, op 129, and a STATUS, CMD 19, its code 0 for ok. Anything else is
 * a node that takes no such call. */
static int call_binary(const char *key, const char *letters, char *out, size_t cap)
{
	static uint8_t   buffer[2u * 8192u + 4u];
	const char      *given = getenv("HULL_FUZZNET_SOCKET");
	size_t           name = sizeof PROCEDURE - 1u;
	size_t           length = strlen(letters);
	size_t           have = 0u, got = 0u;
	uint8_t         *message = buffer + 2;
	int              fd = -1;
	int              ok = 0;

	if (length > HULL_RELAY_BINARY_LETTERS || cap == 0u)
		return 0;
	message[0] = 16u;
	message[1] = 130u;
	for (unsigned i = 0u; i < FZN_PUBKEY_LEN; i++) {
		unsigned byte;

		if (sscanf(key + 2u * i, "%2x", &byte) != 1)
			return 0;
		message[2u + i] = (uint8_t)byte;
	}
	message[2u + FZN_PUBKEY_LEN] = (uint8_t)name;
	memcpy(message + 3u + FZN_PUBKEY_LEN, PROCEDURE, name);
	memcpy(message + 3u + FZN_PUBKEY_LEN + name, letters, length);
	length += 3u + FZN_PUBKEY_LEN + name;
	buffer[0] = (uint8_t)(length >> 8);
	buffer[1] = (uint8_t)length;
	if ((given != NULL && given[0] != '\0' ? fzn_client_connect(given, &fd) : fzn_client_connect_default(&fd)) !=
	    FZN_CLIENT_OK)
		return 0;
	if (send(fd, buffer, length + 2u, MSG_NOSIGNAL) != (ssize_t)(length + 2u)) {
		fzn_client_close(fd);
		return 0;
	}
	for (;;) {
		struct pollfd ready = { fd, POLLIN, 0 };
		ssize_t       n;
		size_t        used = 0u;

		if (poll(&ready, 1u, 15000) <= 0)
			break;
		n = recv(fd, buffer + have, sizeof buffer - have, 0);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		have += (size_t)n;
		while (have - used >= 2u) {
			size_t         one = (size_t)buffer[used] << 8 | buffer[used + 1u];
			const uint8_t *m = buffer + used + 2u;

			if (have - used - 2u < one)
				break;
			if (one >= 2u && m[0] == 16u && m[1] == 129u && one - 2u <= cap - 1u - got) {
				memcpy(out + got, m + 2, one - 2u);
				got += one - 2u;
			} else if (one >= 2u && m[0] == 19u) {
				ok = m[1] == 0u;
				goto done;
			} else {
				goto done;
			}
			used += 2u + one;
		}
		memmove(buffer, buffer + used, have - used);
		have -= used;
	}
done:
	fzn_client_close(fd);
	if (!ok)
		return 0;
	out[got] = '\0';
	return 1;
}

static int exchange(const char *name, const char *key, hull_relay_end *end, hull_relay_does does,
                    const uint8_t *id, unsigned trying, hull_relay_is *is, char *words, size_t cap)
{
	uint64_t    began = now_ms();
	static char letters[HULL_RELAY_BINARY_LETTERS + 1u];
	static char said[HULL_RELAY_BINARY_LETTERS + 1u];

	/* The parts of a connection in binary, where both nodes take it; what
	 * opens one, in text, whose refusals say what was refused. */
	if (end != NULL && !binary_lost) {
		hull_relay_ask(end, does, id, HULL_RELAY_BINARY_LETTERS, HULL_RELAY_BINARY_LETTERS, letters);
		if (call_binary(key, letters, said, sizeof said)) {
			if (hull_relay_hear_answer(end, said, strlen(said), is, words, cap))
				return 1;
			fprintf(stderr, "hull-fuzznet: %s: its hull-fuzznet speaks another version\n", name);
			return 0;
		}
		binary_lost = 1;
		fprintf(stderr, "hull-fuzznet: %s: a node here or there takes no binary call: parts a tenth the "
		        "size from here on, in text\n", name);
	}
	hull_relay_ask(end, does, id, HULL_RELAY_ASK_LETTERS, HULL_RELAY_ANSWER_LETTERS, letters);
	for (;;) {
		if (call(key, letters, said, sizeof said)) {
			if (hull_relay_hear_answer(end, said, strlen(said), is, words, cap))
				return 1;
			fprintf(stderr, "hull-fuzznet: %s: its hull-fuzznet speaks another version\n", name);
			return 0;
		}
		if (is_final(said) || now_ms() - began > trying) {
			fprintf(stderr, "hull-fuzznet: %s: %s%s\n", name, said,
			        strstr(said, "no procedure") != NULL ? " (is `hull-fuzznet serve` running there?)" : "");
			return 0;
		}
		pause_ms(200);
	}
}

static int dial(const char *name, hull_relay_does what)
{
	char           key[2u * FZN_PUBKEY_LEN + 1u];
	char           words[256];
	uint8_t        id[HULL_RELAY_SESSION];
	hull_relay_end in, *end = &in;
	hull_relay_is  is;
	int            wait = 0;
	int            status = 0;

	if (!find_host(name, key))
		return 1;
	if (getrandom(id, sizeof id, 0) != (ssize_t)sizeof id)
		return 1;
	if (!exchange(name, key, NULL, what, id, OPENING_MS, &is, words, sizeof words))
		return 1;
	if (is != HULL_RELAY_GOING) {
		fprintf(stderr, "hull-fuzznet: %s: %s\n", name, words[0] != '\0' ? words : "it opened no connection");
		return 1;
	}
	signal(SIGPIPE, SIG_IGN);
	/* stdin and stdout are one socket, the frontend's other end, but for a
	 * person who types this: one descriptor is read and the other written. */
	if (hull_relay_end_open(end, 0) != 0)
		return 1;
	fcntl(0, F_SETFL, fcntl(0, F_GETFL) | O_NONBLOCK);
	for (;;) {
		uint64_t      before = end->moved;
		struct pollfd fds[1] = { { 0, 0, 0 } };

		if (hull_relay_end_wants(end))
			fds[0].events |= POLLIN;
		if (end->writing != NULL)
			fds[0].events |= POLLOUT;
		if (poll(fds, 1u, wait) < 0 && errno != EINTR)
			break;
		if (fds[0].revents != 0) {
			hull_relay_end_write(end);
			hull_relay_end_read(end);
			/* A hang-up is told at every poll, while what the frontend said
			 * before it is still on its way: no pause would be waited. */
			if ((fds[0].revents & (POLLHUP | POLLERR)) && !hull_relay_end_wants(end) && wait > 0)
				pause_ms(wait);
		}
		if (end->broken) {
			fprintf(stderr, "hull-fuzznet: %s: what was said was no message of hull's\n", name);
			status = 1;
			break;
		}
		if (hull_relay_end_done(end))
			break;
		if (!exchange(name, key, end, HULL_RELAY_GO, id, TRYING_MS, &is, words, sizeof words)) {
			status = 1;
			break;
		}
		if (is == HULL_RELAY_ENDED && end->writing == NULL) {
			hull_relay_end_close(end);
			return 0;
		}
		if (is != HULL_RELAY_GOING && is != HULL_RELAY_ENDED) {
			fprintf(stderr, "hull-fuzznet: %s: the connection is lost%s%s\n", name,
			        words[0] != '\0' ? ": " : "", words);
			return 1;
		}
		wait = end->moved != before ? 0 : wait == 0 ? SOONEST_MS : wait * 3 / 2;
		wait = wait < LATEST_MS ? wait : LATEST_MS;
	}
	exchange(name, key, NULL, HULL_RELAY_GONE, id, 0u, &is, words, sizeof words);
	hull_relay_end_close(end);
	return status;
}

/* --- setting it up -------------------------------------------------------- */

static int say_or_fail(const char *verb, const char *words)
{
	char said[FZN_REPLY_MAX + 1u];

	if (!ask_node(verb, words, said, sizeof said)) {
		fprintf(stderr, "hull-fuzznet: %s\n", said);
		return 1;
	}
	if (said[0] != '\0')
		printf("%s\n", said);
	return 0;
}

/* `hosts`: each of them, or why there is none. */
static int hosts(void)
{
	unsigned count = 0u;

	if (!each_host(print_host, &count))
		return 1;
	if (count == 0u) {
		fputs("hull-fuzznet: ", stderr);
		say_alone();
	}
	return 0;
}

/* The UDP port this user's node serves on, or 0: `get node` answers in
 * pairs of words, `udp PORT` one of them. */
static long node_port(void)
{
	char  said[FZN_REPLY_MAX + 1u];
	char *rest = NULL;

	if (!ask_node("get", "node", said, sizeof said))
		return 0;
	for (char *word = strtok_r(said, " ", &rest); word != NULL; word = strtok_r(NULL, " ", &rest)) {
		const char *value = strtok_r(NULL, " ", &rest);

		if (value != NULL && strcmp(word, "udp") == 0)
			return strtol(value, NULL, 10);
	}
	return 0;
}

/* `address ADDRESS [PORT]`: where other hosts find this one's node. fuzznet
 * leaves saying it to a person or their program, and a host that has not
 * said it is found by nobody. The port is the node's own where none is
 * given; another is taken, as a router may forward it, and said, as a wrong
 * one shows only as a join nobody answers. */
static int address(const char *where, const char *port)
{
	char       words[256];
	char       said[FZN_REPLY_MAX + 1u];
	char       own[24];
	const long serves = node_port();
	long       number;

	if (port == NULL) {
		if (serves == 0) {
			fprintf(stderr, "hull-fuzznet: %s\n", ask_node("get", "node", said, sizeof said) ?
			        "this user's node serves on no UDP port, so no other host can reach it" : said);
			return 1;
		}
		snprintf(own, sizeof own, "%ld", serves);
		port = own;
	}
	number = strtol(port, NULL, 10);
	if (where[0] == '\0' || strspn(where, "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ.:-") !=
	    strlen(where) || strlen(where) > 128u || strspn(port, "0123456789") != strlen(port) || number < 1 ||
	    number > 65535) {
		fprintf(stderr, "hull-fuzznet: address ADDRESS [PORT]: this host's own, and its node's UDP port\n");
		return 2;
	}
	snprintf(words, sizeof words, "setting host net/address %s%%20%ld", where, number);
	if (!ask_node("set", words, said, sizeof said)) {
		fprintf(stderr, "hull-fuzznet: %s\n", said);
		return 1;
	}
	if (serves != 0 && number != serves)
		fprintf(stderr, "hull-fuzznet: this user's node serves on UDP port %ld, not %ld: right only where a "
		        "router passes the one on to the other\n", serves, number);
	return 0;
}

/* `invite`: a code good for one host, on any machine; delegable, as a host
 * takes only a grant it can act for the estate by (fuzznet's join). */
static int invite(void)
{
	char said[FZN_REPLY_MAX + 1u];

	if (ask_node("add", "invite delegable", said, sizeof said)) {
		printf("%s\n", said);
		return 0;
	}
	fprintf(stderr, strstr(said, "no net/address") != NULL ?
	        "hull-fuzznet: this host has not said where it is found: `hull-fuzznet address ADDRESS`, its "
	        "own; its firewall has to let its node's UDP port in, 6280 unless that was taken\n" :
	        "hull-fuzznet: %s\n", said);
	return 1;
}

/* `permit member|none|HOST`: who may use this user's hull, as a setting of
 * this host's that no other may write. */
static int permit(const char *who)
{
	char key[2u * FZN_PUBKEY_LEN + 1u];
	char words[256];
	char said[FZN_REPLY_MAX + 1u];

	if (strcmp(who, "member") == 0 || strcmp(who, "none") == 0) {
		snprintf(words, sizeof words, "setting host " PERMIT_KEY " %s", who);
	} else {
		if (!find_host(who, key))
			return 1;
		snprintf(words, sizeof words, "setting host " PERMIT_KEY " host:%s", key);
	}
	if (!ask_node("set", words, said, sizeof said)) {
		fprintf(stderr, "hull-fuzznet: %s\n", said);
		return 1;
	}
	return 0;
}

static int usage(FILE *out)
{
	fputs("hull-fuzznet -- hull's hosts over fuzznet, for `hull -H fuzznet://HOST COMMAND`\n"
	      "\n"
	      "  serve [OPTION...]    run this user's end, with fuzznetd's options\n"
	      "  address ADDRESS [PORT]\n"
	      "                       where other hosts find this one: its own address, and its\n"
	      "                       node's UDP port, where a router passes another on to it\n"
	      "  invite               a code that lets one host into this user's estate; this\n"
	      "                       host's firewall has to let its node's UDP port in\n"
	      "  join CODE            this host into the estate the code is of\n"
	      "  permit WHO           who may use this user's hull, as this user: member (every\n"
	      "                       host of the estate), one HOST, or none, as it is at first\n"
	      "  hosts                the estate's other hosts, and whether each lets hosts in\n"
	      "  dial HOST [store]    HOST's core on stdin and stdout, or a command of its store's;\n"
	      "                       hull runs this itself\n"
	      "\n"
	      "HOST is a machine's name, or 8 letters of its key or more.\n", out);
	return out == stdout ? 0 : 2;
}

int main(int argc, char **argv)
{
	const char *command = argc > 1 ? argv[1] : "";

	if (strcmp(command, "serve") == 0) {
		/* First, before anything is opened: it may run this program again. */
		fzn_daemon_refuse_huge_pages(argv);
		return serve(argc, argv);
	}
	if (strcmp(command, "dial") == 0 && (argc == 3 || (argc == 4 && strcmp(argv[3], "core") == 0)))
		return dial(argv[2], HULL_RELAY_OPEN);
	if (strcmp(command, "dial") == 0 && argc == 4 && strcmp(argv[3], "store") == 0)
		return dial(argv[2], HULL_RELAY_STORE);
	if (strcmp(command, "hosts") == 0 && argc == 2)
		return hosts();
	if (strcmp(command, "permit") == 0 && argc == 3)
		return permit(argv[2]);
	if (strcmp(command, "invite") == 0 && argc == 2)
		return invite();
	if (strcmp(command, "address") == 0 && (argc == 3 || argc == 4))
		return address(argv[2], argc == 4 ? argv[3] : NULL);
	if (strcmp(command, "join") == 0 && argc == 3) {
		char words[FZN_REQUEST_MAX];

		if ((size_t)snprintf(words, sizeof words, "join %s", argv[2]) >= sizeof words)
			return usage(stderr);
		return say_or_fail("add", words);
	}
	if (strcmp(command, "--version") == 0) {
		printf("hull-fuzznet %s\nCopyright (C) 2026 Nabeel Sowan\n", HULL_VERSION);
		return 0;
	}
	if (strcmp(command, "--help") == 0 || strcmp(command, "help") == 0)
		return usage(stdout);
	return usage(stderr);
}
