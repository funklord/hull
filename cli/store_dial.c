/*
 * store_dial.c -- see store_dial.h.
 *
 * The answering side is a core's of one exec and nothing else: it says
 * hello, takes one `exec` whose machine is the empty name, and answers
 * `started`, `data`, `credit` and `exited` as a core does, so that the
 * frontend is `hull exec`'s own. Only the store's commands are run, each
 * this program again: whoever reaches here may run any machine as this
 * user already, and is still given no shell by it.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "store_dial.h"
#include "wire.h"

#define WORDS_MAX 64u
#define WINDOW    65536u   /* a core's: output unasked, and stdin held */

static const char *const allowed[] = {
	"images", "pull", "push", "tag", "diff", "gc", "remote-sources", "far-build", NULL,
};

static int send_text(const char *message)
{
	hull_msg m = { 0 };
	int      done;

	hull_msg_raw(&m, message);
	done = hull_wire_send(1, &m);
	hull_msg_free(&m);
	return done;
}

static int send_error(const char *reason)
{
	hull_msg m = { 0 };

	hull_msg_raw(&m, "(5:error(2:ch1:1)(6:reason");
	hull_msg_text(&m, reason);
	hull_msg_raw(&m, "))");
	hull_wire_send(1, &m);
	hull_msg_free(&m);
	return 125;
}

static int send_credit(size_t bytes)
{
	hull_msg m = { 0 };
	int      done;

	hull_msg_raw(&m, "(6:credit(5:bytes");
	hull_msg_number(&m, (long long)bytes);
	hull_msg_raw(&m, ")(2:ch1:1))");
	done = hull_wire_send(1, &m);
	hull_msg_free(&m);
	return done;
}

/* The words of an `exec`, each allocated, after the program's name; 0, or
 * why they are not to be run. */
static const char *command_words(const hull_sexpr_doc *body, char **words)
{
	hull_sexpr_form word;
	hull_sexpr_form machine;
	unsigned        n = 0u;
	int             more;

	if (!hull_msg_is(body, "exec") || !hull_msg_find(body, "machine", &machine) ||
	    machine.content_length != 0u)
		return "this is the host's store: it runs its commands, and no machine's";
	if (!hull_msg_find(body, "argv", &word))
		return "no command";
	words[n++] = strdup("hull");
	for (more = 1; more && n < WORDS_MAX; more = hull_sexpr_next(body, &word, &word)) {
		if (memchr(body->data + word.content, '\0', word.content_length) != NULL)
			return "a word of the command holds a NUL";
		words[n] = strndup((const char *)body->data + word.content, word.content_length);
		if (words[n++] == NULL)
			return "out of memory";
	}
	if (more)
		return "the command has too many words";
	for (const char *const *a = allowed; *a != NULL; a++)
		if (strcmp(words[1], *a) == 0)
			return NULL;
	return "that is no command of the store's";
}

/* The next message: 1, or 0 where the frontend has gone. */
static int next_message(hull_wire *wire, hull_sexpr_doc *body)
{
	hull_wire_status status;

	while ((status = hull_wire_read(wire, body)) == HULL_WIRE_WAIT)
		;
	return status == HULL_WIRE_OK;
}

typedef struct running {
	pid_t   child;
	int     in;               /* the command's stdin, or -1 */
	int     out[2];           /* its stdout and stderr, each -1 once ended */
	uint8_t held[WINDOW];     /* stdin not taken by it yet */
	size_t  held_length;
	int     eof;
	size_t  credit;           /* output the frontend will take */
} running;

static int start(running *r, char **words)
{
	int in[2], out[2], err[2];

	if (pipe2(in, O_CLOEXEC) != 0 || pipe2(out, O_CLOEXEC) != 0 || pipe2(err, O_CLOEXEC) != 0)
		return -1;
	r->child = fork();
	if (r->child == 0) {
		setpgid(0, 0);
		dup2(in[0], 0);
		dup2(out[1], 1);
		dup2(err[1], 2);
		signal(SIGPIPE, SIG_DFL);
		execv("/proc/self/exe", words);
		fprintf(stderr, "hull: %s\n", strerror(errno));
		_exit(127);
	}
	close(in[0]);
	close(out[1]);
	close(err[1]);
	r->in = in[1];
	r->out[0] = out[0];
	r->out[1] = err[0];
	r->credit = WINDOW;
	fcntl(r->in, F_SETFL, O_NONBLOCK);
	return r->child < 0 ? -1 : 0;
}

/* What is held of stdin, as much as the command takes; its room given back
 * to the frontend. 0, or -1 where the frontend has gone. */
static int feed(running *r)
{
	while (r->held_length > 0u && r->in >= 0) {
		ssize_t n = write(r->in, r->held, r->held_length);

		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && errno == EAGAIN)
			return 0;
		if (n < 0) {
			/* It reads no more, as `hull diff` given a file: the rest is
			 * nobody's, and the frontend is not held up by it. */
			close(r->in);
			r->in = -1;
			break;
		}
		memmove(r->held, r->held + n, r->held_length - (size_t)n);
		r->held_length -= (size_t)n;
		if (send_credit((size_t)n) != 0)
			return -1;
	}
	if (r->in < 0 && r->held_length > 0u) {
		size_t n = r->held_length;

		r->held_length = 0u;
		return send_credit(n);
	}
	if (r->eof && r->held_length == 0u && r->in >= 0) {
		close(r->in);
		r->in = -1;
	}
	return 0;
}

static int forward(running *r, unsigned which)
{
	uint8_t  chunk[16384];
	hull_msg m = { 0 };
	int      done;
	ssize_t  n = read(r->out[which], chunk, r->credit < sizeof chunk ? r->credit : sizeof chunk);

	if (n < 0 && errno == EINTR)
		return 0;
	if (n <= 0) {
		close(r->out[which]);
		r->out[which] = -1;
		return 0;
	}
	r->credit -= (size_t)n;
	hull_msg_raw(&m, "(4:data(3:buf");
	hull_msg_atom(&m, chunk, (size_t)n);
	hull_msg_raw(&m, which == 0u ? ")(2:ch1:1)(2:fd1:1))" : ")(2:ch1:1)(2:fd1:2))");
	done = hull_wire_send(1, &m);
	hull_msg_free(&m);
	return done;
}

/* A message of the frontend's while the command runs: 0, or -1 for one
 * that breaks the credit it was given. */
static int heard(running *r, const hull_sexpr_doc *body)
{
	hull_sexpr_form value;
	long long       number = 0;
	char            name[16];

	if (hull_msg_is(body, "data") && hull_msg_find(body, "buf", &value)) {
		if (value.content_length > sizeof r->held - r->held_length)
			return -1;
		memcpy(r->held + r->held_length, body->data + value.content, value.content_length);
		r->held_length += value.content_length;
	} else if (hull_msg_is(body, "eof")) {
		r->eof = 1;
	} else if (hull_msg_is(body, "credit")) {
		if (hull_msg_find(body, "bytes", &value) && hull_msg_long(body, &value, &number) && number > 0)
			r->credit += (size_t)number;
	} else if (hull_msg_is(body, "signal")) {
		if (hull_msg_find(body, "signal", &value) && hull_msg_string(body, &value, name, sizeof name))
			kill(-r->child, strcmp(name, "INT") == 0 ? SIGINT : strcmp(name, "HUP") == 0 ? SIGHUP :
			     strcmp(name, "QUIT") == 0 ? SIGQUIT : SIGTERM);
	}
	return 0;
}

/* The command run to its end: its wait status, or -1 where the frontend
 * went first, which ends it. */
static int run(running *r, hull_wire *wire)
{
	int status = 0;

	while (r->out[0] >= 0 || r->out[1] >= 0) {
		struct pollfd    fds[4] = { { 0, POLLIN, 0 }, { -1, POLLIN, 0 }, { -1, POLLIN, 0 }, { -1, POLLOUT, 0 } };
		hull_sexpr_doc   body;
		hull_wire_status got;

		if (r->credit > 0u) {
			fds[1].fd = r->out[0];
			fds[2].fd = r->out[1];
		}
		if (r->held_length > 0u)
			fds[3].fd = r->in;
		if (poll(fds, 4u, -1) < 0 && errno != EINTR)
			break;
		if (fds[0].revents != 0) {
			got = hull_wire_fill(wire);
			while (got == HULL_WIRE_OK && (got = hull_wire_next(wire, &body)) == HULL_WIRE_OK)
				if (heard(r, &body) != 0)
					got = HULL_WIRE_BROKEN;
			if (got != HULL_WIRE_WAIT)
				goto gone;
		}
		if (feed(r) != 0)
			goto gone;
		for (unsigned i = 0u; i < 2u; i++)
			if (fds[1u + i].fd >= 0 && fds[1u + i].revents != 0 && forward(r, i) != 0)
				goto gone;
	}
	while (waitpid(r->child, &status, 0) < 0 && errno == EINTR)
		;
	return status;
gone:
	kill(-r->child, SIGTERM);
	while (waitpid(r->child, &status, 0) < 0 && errno == EINTR)
		;
	return -1;
}

int hull_store_dial(void)
{
	static running r;
	char          *words[WORDS_MAX + 1u] = { NULL };
	hull_wire      wire;
	hull_sexpr_doc body;
	hull_msg       m = { 0 };
	const char    *why;
	int            status;

	signal(SIGPIPE, SIG_IGN);
	if (hull_wire_open(&wire, 0, HULL_WIRE_FROM_CLIENT) != 0)
		return 125;
	if (!next_message(&wire, &body) || !hull_msg_is(&body, "hello"))
		return 125;
	hull_msg_raw(&m, "(5:hello(2:ch1:0)(12:core_version");
	hull_msg_text(&m, HULL_VERSION);
	hull_msg_raw(&m, ")(5:proto1:1))");
	if (hull_wire_send(1, &m) != 0 || !next_message(&wire, &body))
		return 125;
	hull_msg_free(&m);
	if ((why = command_words(&body, words)) != NULL)
		return send_error(why);
	if (start(&r, words) != 0)
		return send_error(strerror(errno));
	if (send_text("(7:started(2:ch1:1)(7:machine0:))") != 0 || send_credit(WINDOW) != 0)
		return 125;
	status = run(&r, &wire);
	if (status < 0)
		return 125;
	memset(&m, 0, sizeof m);
	hull_msg_raw(&m, "(6:exited(2:ch1:1)(4:code");
	hull_msg_number(&m, WIFEXITED(status) ? WEXITSTATUS(status) : 0);
	hull_msg_raw(&m, ")(6:signal");
	hull_msg_number(&m, WIFSIGNALED(status) ? WTERMSIG(status) : 0);
	hull_msg_raw(&m, "))");
	hull_wire_send(1, &m);
	hull_msg_free(&m);
	return 0;
}

/* `argv` run, in `dir` where that is given: its status as a shell's. */
static int run_in(const char *dir, const char *program, char *const *argv)
{
	int   status = 0;
	pid_t child = fork();

	if (child == 0) {
		signal(SIGTERM, SIG_DFL);
		signal(SIGINT, SIG_DFL);
		signal(SIGHUP, SIG_DFL);
		if (dir != NULL && chdir(dir) != 0)
			_exit(127);
		execvp(program, argv);
		fprintf(stderr, "hull: %s: %s\n", argv[0], strerror(errno));
		_exit(127);
	}
	while (child > 0 && waitpid(child, &status, 0) < 0 && errno == EINTR)
		;
	return child < 0 ? 125 : WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

int hull_far_build(int argc, char **argv)
{
	const char *tmp = getenv("TMPDIR");
	char        dir[4096];
	char       *unpack[] = { "tar", "-xf", "-", NULL };
	char       *sweep[] = { "rm", "-rf", "--", dir, NULL };
	char       *build[16] = { "hull", "build", NULL };
	int         status;

	if (argc > 12)
		return 2;
	for (int i = 0; i < argc; i++)
		build[2 + i] = argv[i];
	/* A signal here is the frontend's or its going: the directory is
	 * removed all the same, what runs in it having had the signal too. */
	signal(SIGTERM, SIG_IGN);
	signal(SIGINT, SIG_IGN);
	signal(SIGHUP, SIG_IGN);
	if (snprintf(dir, sizeof dir, "%s/hull-build.XXXXXX", tmp != NULL && tmp[0] == '/' ? tmp : "/tmp") >=
	    (int)sizeof dir || mkdtemp(dir) == NULL) {
		fprintf(stderr, "hull: build: no directory for its files: %s\n", strerror(errno));
		return 125;
	}
	status = run_in(dir, "tar", unpack);
	if (status == 0)
		status = run_in(dir, "/proc/self/exe", build);
	run_in(NULL, "rm", sweep);
	return status;
}
