/*
 * console.c -- the console class's engines: the NES, `(backend nes)`
 * (project.md section 5.0, nes), and the Mega Drive, `(backend genesis)`
 * (#genesis). A game played on a window, as the dos class plays DOSBox's;
 * one body, each console a description of its program, its flags and its
 * words.
 *
 * The machine's directory holds the game: (command "GAME.nes" FLAG...)
 * names its ROM there and any of the program's flags a machine may give
 * (--frames N and --screenshot NAME, written in the directory, among
 * them). The engine runs `hull-nes --window` or `hull-genesis --window`
 * as a child: each links a core under its own terms, GPL-3 or Genesis
 * Plus GX's, and hull never does, so the machine is a process, as DOSBox
 * is. Under (display window) its window is on the run's X display;
 * without one it runs under SDL's dummy video, a machine with no screen
 * that plays on until --frames or `hull stop`. Its sound is heard with
 * the window, on the user's sound server, and is none without one.
 *
 * The program is looked for on the core's PATH (`make install-nes`,
 * `make install-genesis` or their packages put it there).
 */

#define _GNU_SOURCE

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "access.h"
#include "audio_log.h"
#include "builtin.h"
#include "usage.h"

#define MAX_ARGS 24u
#define POLL_NS  100000000L

static const hull_host_ops *host;

/* What tells one console's engine from another's. */
typedef struct console {
	const char        *engine;      /* "nes": the backend, and the directory's prefix */
	const char        *program;     /* "hull-nes" */
	const char        *noun;        /* "a NES", for what is said */
	const char        *rom;         /* "GAME.nes", an example */
	const char        *install;     /* how the program comes to be on PATH */
	const char *const *bare;        /* the program's flags a machine may give */
	const char *const *valued;      /* and those that take a value */
	const char *const *named;       /* of those, the ones whose value names a file in the directory */
	const char        *bios;        /* a default directory under the user's data home, or NULL */
	/* A second program for some ROMs: the 32X's, hull-32x, for a .32x. */
	const char        *other_ending;
	const char        *other_program;
	const char        *other_bios;
	const char        *other_refuses; /* a flag the second program does not take */
	int                snapshots;   /* its programs take --control and --resume: hull snapshot */
} console;

struct hull_machine {
	const console   *kind;
	hull_core       *core;
	char             dir[4096];        /* the engine's own, under the runtime dir: its log */
	char            *root;             /* the game's directory */
	char            *display;          /* (display window): the run's X display, or NULL */
	char            *xauthority;
	char            *argv[MAX_ARGS];   /* the program's, from "--window" to the ROM */
	char             detail[512];
	char             snapshots[4400];  /* GAME.snapshots beside the ROM, or "" */
	pid_t            pid;
	pthread_t        reader;
	int              reading;
	pthread_mutex_t  lock;
	pthread_cond_t   done_cond;
	int              done;
	int              paused;
	char            *ssh_dir;          /* (ssh true): the core's material and the door's */
	char             sshd[64];
	/* (audio ...): its sound, tapped off its socket and logged. */
	int              audio_wanted;
	char            *audio_log;
	char            *audio_record;
	hull_audio_tap  *tap;
	hull_audio_log  *audio;
};

/* `hull exec ID -- view`: a connection to the program's view socket. */
struct hull_stream {
	hull_machine *machine;
	hull_core    *core;
	int           socket;
	pid_t         child;    /* a door's sshd, or 0 */
	pthread_t     thread;
};

static hull_status fail(hull_error *error, hull_status code, const char *detail)
{
	if (error != NULL) {
		error->code           = code;
		error->detail         = detail;
		error->runtime_detail = NULL;
	}
	return code;
}

static void release(hull_machine *m)
{
	free(m->root);
	free(m->display);
	free(m->xauthority);
	free(m->ssh_dir);
	free(m->audio_log);
	free(m->audio_record);
	for (unsigned i = 0u; i < MAX_ARGS; i++)
		free(m->argv[i]);
	pthread_mutex_destroy(&m->lock);
	pthread_cond_destroy(&m->done_cond);
	free(m);
}

/* A name within the game's directory: no slash at its start, no `..`. */
static int inside(const char *name)
{
	return name[0] != '\0' && name[0] != '/' && strstr(name, "..") == NULL;
}

/* The program's flags a machine may give, and whether each takes a value. */
static int flag_takes(const console *kind, const char *flag)
{
	for (unsigned i = 0u; kind->bare[i] != NULL; i++)
		if (strcmp(flag, kind->bare[i]) == 0)
			return 0;
	for (unsigned i = 0u; kind->valued[i] != NULL; i++)
		if (strcmp(flag, kind->valued[i]) == 0)
			return 1;
	return -1;
}

/* Whether a flag's value names something in the machine's directory. */
static int flag_names(const console *kind, const char *flag)
{
	for (unsigned i = 0u; kind->named[i] != NULL; i++)
		if (strcmp(flag, kind->named[i]) == 0)
			return 1;
	return 0;
}

/* Those flags, for a message: "--a, --b, ...". */
static void flags_said(const console *kind, char *out, size_t cap)
{
	size_t n = 0u;

	out[0] = '\0';
	for (int list = 0; list < 2; list++)
		for (const char *const *f = list == 0 ? kind->valued : kind->bare; *f != NULL && n < cap; f++)
			n += (size_t)snprintf(out + n, cap - n, "%s%s", n > 0u ? ", " : "", *f);
}

static const char *read_plan(hull_machine *m, const hull_sexpr_doc *doc,
                             const hull_sexpr_form *machine)
{
	hull_sexpr_form entry;
	hull_sexpr_form item;
	char           *source = hull_access_value(doc, machine, "source");
	char           *words[MAX_ARGS];
	unsigned        count = 0u;
	unsigned        n = 0u;

	if (source == NULL || strncmp(source, "dir:", 4u) != 0 || source[4] == '\0') {
		free(source);
		snprintf(m->detail, sizeof m->detail, "a %s machine runs a dir source, the directory its "
		         "game is in", m->kind->engine);
		return m->detail;
	}
	m->root = hull_access_path(doc, source + 4);
	free(source);
	/* (audio (log PATH) (record DIR)), each against the spec's directory. */
	if (hull_access_find(doc, machine, "audio", &entry)) {
		char *log = hull_access_value(doc, &entry, "log");
		char *record = hull_access_value(doc, &entry, "record");

		m->audio_wanted = 1;
		m->audio_log = log != NULL ? hull_access_path(doc, log) : NULL;
		m->audio_record = record != NULL ? hull_access_path(doc, record) : NULL;
		free(log);
		free(record);
		if ((log != NULL && m->audio_log == NULL) || (record != NULL && m->audio_record == NULL))
			return "the audio log's or recording's path cannot be read";
	}
	if (m->root == NULL)
		return "the plan's source is not there";
	{
		char           *display = hull_access_value(doc, machine, "display");
		hull_sexpr_form top;
		hull_sexpr_form screen;

		if (display != NULL && strcmp(display, "window") == 0) {
			if (!hull_sexpr_first(doc, &top) || !hull_access_find(doc, &top, "screen", &screen) ||
			    (m->display = hull_access_value(doc, &screen, "display")) == NULL) {
				free(display);
				return "(display window) needs an X display, and the run gave none: DISPLAY is "
				       "not set where hull ran";
			}
			m->xauthority = hull_access_value(doc, &screen, "xauthority");
		}
		free(display);
	}
	if (!hull_access_find(doc, machine, "command", &entry)) {
		snprintf(m->detail, sizeof m->detail, "a %s machine needs (command \"%s\"), its ROM in "
		         "the directory", m->kind->engine, m->kind->rom);
		return m->detail;
	}
	hull_sexpr_child(doc, &entry, &item);
	while (hull_sexpr_next(doc, &item, &item)) {
		if (count + 1u >= MAX_ARGS - 4u) {
			for (unsigned i = 0u; i < count; i++)
				free(words[i]);
			snprintf(m->detail, sizeof m->detail, "the command has more words than a %s machine "
			         "takes", m->kind->engine);
			return m->detail;
		}
		if ((words[count] = hull_access_text(doc, &item)) == NULL) {
			for (unsigned i = 0u; i < count; i++)
				free(words[i]);
			return "the command's words cannot be read";
		}
		count++;
	}
	const char *why = NULL;
	if (count == 0u || !inside(words[0]))
		why = "the command's first word is the ROM, a file in the machine's directory";
	for (unsigned i = 1u; why == NULL && i < count; i++) {
		int takes = flag_takes(m->kind, words[i]);

		if (takes < 0) {
			char flags[300];

			flags_said(m->kind, flags, sizeof flags);
			snprintf(m->detail, sizeof m->detail, "%s is not a flag %s takes from a machine: %s",
			         words[i], m->kind->program, flags);
			why = m->detail;
		} else if (takes && i + 1u >= count) {
			snprintf(m->detail, sizeof m->detail, "%s needs a value", words[i]);
			why = m->detail;
		} else if (takes && flag_names(m->kind, words[i]) && !inside(words[i + 1u])) {
			snprintf(m->detail, sizeof m->detail, "%s names a file in the machine's directory", words[i]);
			why = m->detail;
		} else if (takes) {
			i++;
		}
	}
	/* Its snapshots, `hull snapshot`'s, beside the ROM: GAME.snapshots,
	 * each NAME.state; hull-saved.state is `hull stop --save`'s, which the
	 * next start resumes from. */
	if (why == NULL && m->kind->snapshots) {
		const char *dot = strrchr(words[0], '.'), *slash = strrchr(words[0], '/');
		int         base = dot != NULL && (slash == NULL || dot > slash) ? (int)(dot - words[0])
		                                                                 : (int)strlen(words[0]);

		snprintf(m->snapshots, sizeof m->snapshots, "%s/%.*s.snapshots", m->root, base, words[0]);
	}
	/* Which program: a 32X cartridge is hull-32x's, PicoDrive's, the
	 * console's own core having no 32X. */
	const char *program = m->kind->program;
	const char *bios_dir = m->kind->bios;

	if (why == NULL && m->kind->other_ending != NULL) {
		size_t length = strlen(words[0]), ending = strlen(m->kind->other_ending);

		if (length > ending && strcasecmp(words[0] + length - ending, m->kind->other_ending) == 0) {
			program  = m->kind->other_program;
			bios_dir = m->kind->other_bios;
			for (unsigned i = 1u; i < count; i++)
				if (strcmp(words[i], m->kind->other_refuses) == 0) {
					snprintf(m->detail, sizeof m->detail, "%s is not %s's: a %s cartridge plays on it",
					         words[i], program, m->kind->other_ending);
					why = m->detail;
				}
			if (why == NULL)
				host->log(m->core, 1, "a 32X cartridge: played by hull-32x");
		}
	}
	if (why == NULL) {
		m->argv[n++] = strdup(program);
		m->argv[n++] = strdup("--window");
		int given_bios = 0;

		for (unsigned i = 1u; i < count; i++) {
			if (strcmp(words[i], "--bios") == 0)
				given_bios = 1;
			if (i > 1u && flag_names(m->kind, words[i - 1u])) {
				char path[8300];
				snprintf(path, sizeof path, "%s/%s", m->root, words[i]);
				m->argv[n++] = strdup(path);
			} else {
				m->argv[n++] = strdup(words[i]);
			}
		}
		/* A console that boots from the user's own BIOS (a Mega CD's)
		 * reads it from the user's data home when the machine names none:
		 * the program's HOME is the machine's directory, not the user's. */
		if (bios_dir != NULL && !given_bios) {
			const char *data = getenv("XDG_DATA_HOME");
			const char *home = getenv("HOME");
			char        dir[8300];

			if (data != NULL && data[0] == '/')
				snprintf(dir, sizeof dir, "%s/hull/%s", data, bios_dir);
			else if (home != NULL && home[0] == '/')
				snprintf(dir, sizeof dir, "%s/.local/share/hull/%s", home, bios_dir);
			else
				dir[0] = '\0';
			if (dir[0] != '\0') {
				m->argv[n++] = strdup("--bios");
				m->argv[n++] = strdup(dir);
				host->log(m->core, 1, "the console's BIOS directory is the user's own, the machine "
				          "naming none");
			}
		}
		if (m->snapshots[0] != '\0') {
			char saved[4500];

			snprintf(saved, sizeof saved, "%s/hull-saved.state", m->snapshots);
			if (access(saved, R_OK) == 0) {
				m->argv[n++] = strdup("--resume");
				m->argv[n++] = strdup(saved);
				host->log(m->core, 1, "the machine resumes from its saved state, hull-saved");
			}
		}
		{
			char path[8300];
			snprintf(path, sizeof path, "%s/%s", m->root, words[0]);
			m->argv[n++] = strdup(path);
		}
		for (unsigned i = 0u; i < n; i++)
			if (m->argv[i] == NULL)
				why = "out of memory";
	}
	for (unsigned i = 0u; i < count; i++)
		free(words[i]);
	return why;
}

static void remove_dir(hull_machine *m)
{
	char path[4200];

	if (m->dir[0] == '\0')
		return;
	snprintf(path, sizeof path, "%s/emulator.log", m->dir);
	unlink(path);
	snprintf(path, sizeof path, "%s/view.sock", m->dir);
	unlink(path);
	snprintf(path, sizeof path, "%s/sound.sock", m->dir);
	unlink(path);
	snprintf(path, sizeof path, "%s/control.sock", m->dir);
	unlink(path);
	rmdir(m->dir);
	m->dir[0] = '\0';
}

static const char *make_dir(hull_machine *m)
{
	const char     *runtime = getenv("XDG_RUNTIME_DIR");
	static unsigned counter;
	char            parent[3900];

	if (runtime == NULL || runtime[0] != '/')
		return "XDG_RUNTIME_DIR is not set";
	snprintf(parent, sizeof parent, "%s/hull", runtime);
	mkdir(parent, 0700);
	snprintf(m->dir, sizeof m->dir, "%s/%s-%ld-%u", parent, m->kind->engine, (long)getpid(),
	         __atomic_add_fetch(&counter, 1u, __ATOMIC_RELAXED));
	if (mkdir(m->dir, 0700) != 0) {
		m->dir[0] = '\0';
		return "the machine's directory cannot be made";
	}
	return NULL;
}

/* (ssh true): the host's OpenSSH found and door.conf written beside the
 * core's material, its one command hull-tui's view of the game, as a pc
 * machine's door is its serial console: NULL, or why not. */
static const char *read_door(hull_machine *m, const hull_sexpr_doc *doc)
{
	static const char *const places[] = { "/usr/sbin/sshd", "/usr/local/sbin/sshd", "/sbin/sshd",
	                                      NULL };
	hull_sexpr_form top;
	const char     *runtime = getenv("XDG_RUNTIME_DIR");
	const char     *id;
	char            self[4096];
	char            gui[4200];
	char            path[4400];
	ssize_t         n = readlink("/proc/self/exe", self, sizeof self - 1u);
	char           *slash;
	FILE           *conf;
	int             fd;

	if (!hull_sexpr_first(doc, &top) ||
	    (m->ssh_dir = hull_access_value(doc, &top, "ssh_dir")) == NULL)
		return NULL;
	for (const char *const *place = places; *place != NULL && m->sshd[0] == '\0'; place++)
		if (access(*place, X_OK) == 0)
			snprintf(m->sshd, sizeof m->sshd, "%s", *place);
	if (m->sshd[0] == '\0') {
		snprintf(m->detail, sizeof m->detail, "(ssh true) on a %s machine is the host's OpenSSH in "
		         "front of the game, and this host has no sshd: its openssh-server package gives "
		         "one", m->kind->engine);
		return m->detail;
	}
	if (n <= 0 || runtime == NULL || strpbrk(runtime, "\"\\\n") != NULL)
		return "(ssh true): the door's command cannot be written";
	self[n] = '\0';
	if (strpbrk(self, "\"\\\n") != NULL || (slash = strrchr(self, '/')) == NULL)
		return "(ssh true): hull's path cannot go in the door's command";
	/* hull-gui beside hull, as hull finds its other parts. */
	snprintf(gui, sizeof gui, "%.*s/hull-gui", (int)(slash - self), self);
	if (access(gui, X_OK) != 0) {
		snprintf(m->detail, sizeof m->detail, "(ssh true) on a %s machine opens hull-tui's view of "
		         "the game, and there is no hull-gui beside hull: the hull-gui package, or `make "
		         "gui`, gives one", m->kind->engine);
		return m->detail;
	}
	id = strrchr(m->ssh_dir, '/');
	id = id != NULL ? id + 1 : m->ssh_dir;
	snprintf(path, sizeof path, "%s/door.conf", m->ssh_dir);
	if ((fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0400)) < 0 ||
	    (conf = fdopen(fd, "w")) == NULL) {
		if (fd >= 0)
			close(fd);
		return "(ssh true): the door's configuration cannot be written";
	}
	/* The one command, with nothing else the host's sshd could give:
	 * this is a door to a game, not a login to the host. */
	fprintf(conf, "HostKey %s/host_key\n"
	        "AuthorizedKeysFile %s/authorized_keys\n"
	        "PidFile none\n"
	        "UsePAM no\n"
	        "StrictModes no\n"
	        "PubkeyAuthentication yes\n"
	        "PasswordAuthentication no\n"
	        "KbdInteractiveAuthentication no\n"
	        "AllowTcpForwarding no\n"
	        "AllowStreamLocalForwarding no\n"
	        "AllowAgentForwarding no\n"
	        "X11Forwarding no\n"
	        "PermitTunnel no\n"
	        "PermitUserRC no\n"
	        "PermitUserEnvironment no\n"
	        "ForceCommand exec env XDG_RUNTIME_DIR=\"%s\" \"%s\" --hull \"%s\" --tui --play %s\n",
	        m->ssh_dir, m->ssh_dir, runtime, gui, self, id);
	return fclose(conf) == 0 ? NULL : "(ssh true): the door's configuration cannot be written";
}

static hull_status create(const console *kind, hull_core *core, hull_buf plan, hull_machine **out,
                          hull_error *error)
{
	static char     said[512];
	hull_sexpr_doc  doc;
	hull_sexpr_form machine;
	hull_machine   *m;
	const char     *reason;

	*out = NULL;
	if (!hull_access_machine(&doc, plan.data, plan.len, &machine))
		return fail(error, HULL_ERR_UNSUPPORTED, "the plan is not canonical");
	if ((m = calloc(1u, sizeof *m)) == NULL)
		return fail(error, HULL_ERR_INTERNAL, "out of memory");
	m->kind = kind;
	m->core = core;
	m->pid  = -1;
	pthread_mutex_init(&m->lock, NULL);
	pthread_cond_init(&m->done_cond, NULL);
	if ((reason = read_plan(m, &doc, &machine)) == NULL && (reason = read_door(m, &doc)) == NULL)
		reason = make_dir(m);
	if (reason != NULL) {
		snprintf(said, sizeof said, "%s", reason);
		remove_dir(m);
		release(m);
		return fail(error, HULL_ERR_RUNTIME, said);
	}
	*out = m;
	return HULL_OK;
}

/* What the program wrote past `*sent`, handed on as the machine's output. */
static void hand_on(hull_machine *m, off_t *sent)
{
	uint8_t buffer[65536];
	char    path[4200];
	int     fd;
	ssize_t n;

	snprintf(path, sizeof path, "%s/emulator.log", m->dir);
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return;
	while ((n = pread(fd, buffer, sizeof buffer, *sent)) > 0) {
		host->on_data(m->core, NULL, 2, buffer, (size_t)n);
		*sent += n;
	}
	close(fd);
}

/* A line of the audio log, said in the machine's output as it comes. */
static void audio_said(void *context, const char *line)
{
	hull_machine *m = context;
	char          said[300];
	int           n = snprintf(said, sizeof said, "hull: audio: %s\n", line);

	if (n > 0)
		host->on_data(m->core, NULL, 2, (const uint8_t *)said, (size_t)n >= sizeof said ? sizeof said - 1u : (size_t)n);
}

/* Its sound tapped off its socket into its directory, and logged from there,
 * by the console's name. */
static void audio_begins(hull_machine *m)
{
	char        socket_path[4200];
	char        wav[4200];
	char        why[300];
	const char *names[1] = { m->kind->engine };
	const char *paths[1] = { wav };

	snprintf(socket_path, sizeof socket_path, "%s/sound.sock", m->dir);
	snprintf(wav, sizeof wav, "%s/sound.wav", m->dir);
	if ((m->tap = hull_audio_tap_start(socket_path, wav, why, sizeof why)) == NULL ||
	    (m->audio = hull_audio_log_start(names, paths, 1u, m->audio_log, m->audio_record, audio_said, m, why,
	                                     sizeof why)) == NULL)
		audio_said(m, why);
}

/* The last of it said, before the machine's end is. */
static void audio_ends(hull_machine *m)
{
	char wav[4200];

	hull_audio_tap_stop(m->tap);
	m->tap = NULL;
	hull_audio_log_stop(m->audio);
	m->audio = NULL;
	snprintf(wav, sizeof wav, "%s/sound.wav", m->dir);
	unlink(wav);
}

static void *read_workload(void *arg)
{
	hull_machine   *m = arg;
	struct timespec pause = { 0, POLL_NS };
	off_t           sent = 0;
	int             status = 0;

	for (;;) {
		pid_t got = waitpid(m->pid, &status, WNOHANG);

		hand_on(m, &sent);
		if (got == m->pid || (got < 0 && errno != EINTR))
			break;
		nanosleep(&pause, NULL);
	}
	hand_on(m, &sent);
	audio_ends(m);
	pthread_mutex_lock(&m->lock);
	m->done = 1;
	pthread_cond_broadcast(&m->done_cond);
	pthread_mutex_unlock(&m->lock);
	if (WIFEXITED(status))
		host->on_exit(m->core, m, NULL, WEXITSTATUS(status), 0);
	else
		host->on_exit(m->core, m, NULL, -1, WIFSIGNALED(status) ? WTERMSIG(status) : SIGKILL);
	host->on_state(m->core, m, "stopped");
	return NULL;
}

static void exec_child(const hull_machine *m)
{
	char        home[4200 + 8];
	char        path_entry[8200];
	char        display[300];
	char        xauthority[4200];
	char        runtime[4200];
	const char *path = getenv("PATH");
	const char *runtime_dir = getenv("XDG_RUNTIME_DIR");
	char       *envp[] = { home, path_entry, "SDL_VIDEODRIVER=dummy", "SDL_AUDIODRIVER=dummy",
	                       NULL, NULL, NULL, NULL };

	snprintf(home, sizeof home, "HOME=%s", m->dir);
	snprintf(path_entry, sizeof path_entry, "PATH=%s",
	         path != NULL ? path : "/usr/local/bin:/usr/bin:/bin");
	/* (display window): the run's display, and as for DOSBox no session
	 * bus or shader cache let start in the machine's directory. */
	if (m->display != NULL) {
		snprintf(display, sizeof display, "DISPLAY=%s", m->display);
		size_t next = 5u;

		envp[2] = display;
		envp[3] = "DBUS_SESSION_BUS_ADDRESS=disabled:";
		envp[4] = "MESA_SHADER_CACHE_DISABLE=true";
		/* Heard where it is seen, as a pc's card is: SDL picks the
		 * user's sound server from the core's runtime directory, ALSA
		 * without one, and plays on silent where none opens. */
		if (runtime_dir != NULL && runtime_dir[0] == '/') {
			snprintf(runtime, sizeof runtime, "XDG_RUNTIME_DIR=%s", runtime_dir);
			envp[next++] = runtime;
		}
		if (m->xauthority != NULL) {
			snprintf(xauthority, sizeof xauthority, "XAUTHORITY=%s", m->xauthority);
			envp[next++] = xauthority;
		}
	}
	/* --view and --sound: the game and its sound served to viewers,
	 * `hull exec ID -- view` and `-- sound`, on sockets in the engine's
	 * own directory. */
	{
		char  view[4200 + 16];
		char  sound[4200 + 16];
		char *args[MAX_ARGS + 5u];
		unsigned n = 0u;

		snprintf(view, sizeof view, "%s/view.sock", m->dir);
		snprintf(sound, sizeof sound, "%s/sound.sock", m->dir);
		args[n++] = m->argv[0];
		args[n++] = m->argv[1];
		args[n++] = "--view";
		args[n++] = view;
		args[n++] = "--sound";
		args[n++] = sound;
		char control[4200 + 16];

		if (m->snapshots[0] != '\0') {
			snprintf(control, sizeof control, "%s/control.sock", m->dir);
			args[n++] = "--control";
			args[n++] = control;
		}
		for (unsigned i = 2u; i < MAX_ARGS && m->argv[i] != NULL; i++)
			args[n++] = m->argv[i];
		args[n] = NULL;
		hull_access_execute(args, envp);
	}
}

static hull_status console_start(hull_core *core, hull_machine *m, hull_error *error)
{
	char  log[4200];
	pid_t parent = getpid();

	(void)core;
	snprintf(log, sizeof log, "%s/emulator.log", m->dir);
	m->pid = fork();
	if (m->pid < 0) {
		host->log(m->core, 3, "a console's program could not be forked");
		return fail(error, HULL_ERR_RUNTIME, "the console's program could not be started");
	}
	if (m->pid == 0) {
		int null = open("/dev/null", O_RDONLY);
		int out = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0600);

		if (null < 0 || out < 0 || dup2(null, 0) < 0 || dup2(out, 1) < 0 || dup2(out, 2) < 0 ||
		    setsid() < 0 || prctl(PR_SET_PDEATHSIG, SIGKILL, 0L, 0L, 0L) != 0 ||
		    getppid() != parent || prctl(PR_SET_NO_NEW_PRIVS, 1L, 0L, 0L, 0L) != 0)
			_exit(126);
		close_range(3u, ~0u, 0);
		exec_child(m);
		dprintf(2, "%s, which a %s machine needs (%s): %s\n", m->argv[0], m->kind->engine,
		        m->kind->install, strerror(errno));
		_exit(127);
	}
	if (pthread_create(&m->reader, NULL, read_workload, m) != 0) {
		kill(m->pid, SIGKILL);
		waitpid(m->pid, NULL, 0);
		return fail(error, HULL_ERR_INTERNAL, "the reader thread could not start");
	}
	m->reading = 1;
	if (m->audio_wanted)
		audio_begins(m);
	host->on_state(m->core, m, "running");
	return HULL_OK;
}

static int wait_done(hull_machine *m, int ms)
{
	struct timespec until;
	int             done;

	clock_gettime(CLOCK_REALTIME, &until);
	until.tv_sec  += ms / 1000;
	until.tv_nsec += (long)(ms % 1000) * 1000000L;
	if (until.tv_nsec >= 1000000000L) {
		until.tv_sec++;
		until.tv_nsec -= 1000000000L;
	}
	pthread_mutex_lock(&m->lock);
	while (!m->done && pthread_cond_timedwait(&m->done_cond, &m->lock, &until) == 0)
		;
	done = m->done;
	pthread_mutex_unlock(&m->lock);
	return done;
}

static hull_status console_stop(hull_core *core, hull_machine *m, int timeout_ms, hull_error *error)
{
	(void)core;
	(void)error;
	pthread_mutex_lock(&m->lock);
	if (!m->done && m->pid > 0) {
		if (m->paused)
			kill(m->pid, SIGCONT);
		kill(m->pid, SIGTERM);
	}
	pthread_mutex_unlock(&m->lock);
	if (!wait_done(m, timeout_ms > 0 ? timeout_ms : 1)) {
		pthread_mutex_lock(&m->lock);
		if (!m->done && m->pid > 0)
			kill(m->pid, SIGKILL);
		pthread_mutex_unlock(&m->lock);
		wait_done(m, 5000);
	}
	return HULL_OK;
}

static hull_status console_destroy(hull_core *core, hull_machine *m, hull_error *error)
{
	if (m == NULL)
		return HULL_OK;
	if (m->reading) {
		console_stop(core, m, 0, error);
		pthread_join(m->reader, NULL);
	} else if (m->pid > 0) {
		kill(m->pid, SIGKILL);
		waitpid(m->pid, NULL, 0);
	}
	remove_dir(m);
	release(m);
	return HULL_OK;
}

static hull_status console_signal(hull_core *core, hull_machine *m, hull_stream *stream, int signum,
                              hull_error *error)
{
	(void)core;
	(void)error;
	/* A signal to a stream -- a view, the door -- ends it; the game goes
	 * on, as a pc's does when its console is let go. */
	if (stream != NULL) {
		shutdown(stream->socket, SHUT_RDWR);
		return HULL_OK;
	}
	pthread_mutex_lock(&m->lock);
	if (!m->done && m->pid > 0)
		kill(m->pid, signum);
	pthread_mutex_unlock(&m->lock);
	return HULL_OK;
}

static hull_status console_pause(hull_core *core, hull_machine *m, int paused, hull_error *error)
{
	int gone;

	(void)core;
	pthread_mutex_lock(&m->lock);
	gone = m->done || m->pid <= 0 || kill(m->pid, paused ? SIGSTOP : SIGCONT) != 0;
	if (!gone)
		m->paused = paused;
	pthread_mutex_unlock(&m->lock);
	return gone ? fail(error, HULL_ERR_GONE, "the machine is not running") : HULL_OK;
}

static hull_status console_stats(hull_core *core, hull_machine *m, hull_buf *out, hull_error *error)
{
	static unsigned char encoded[128];
	hull_usage           usage;
	int                  ok;

	(void)core;
	memset(&usage, 0, sizeof usage);
	pthread_mutex_lock(&m->lock);
	ok = !m->done && m->pid > 0 && hull_usage_add(m->pid, &usage) == 0;
	pthread_mutex_unlock(&m->lock);
	if (!ok)
		return fail(error, HULL_ERR_GONE, "the machine is not running");
	out->data = encoded;
	out->len  = hull_usage_encode(&usage, encoded, sizeof encoded);
	return out->len == 0u ? fail(error, HULL_ERR_INTERNAL, "stats do not fit") : HULL_OK;
}

static const hull_cap_entry nes_entries[] = {
	{ "source.dir.direct",  HULL_SUP_NATIVE,   "the directory the game's ROM is in", NULL },
	{ "projection.bind",    HULL_SUP_NATIVE,   "the ROM read from the directory", NULL },
	{ "writeback.none",     HULL_SUP_NATIVE,   NULL, NULL },
	{ "command",            HULL_SUP_EMULATED,
	  "the ROM, a file in the directory, then any of hull-nes's flags: the pins, --frames N, "
	  "--screenshot NAME", NULL },
	{ "workdir",            HULL_SUP_EMULATED,
	  "a NES has no directories of its own: hull-nes runs in the machine's", NULL },
	{ "network.none",       HULL_SUP_NATIVE,   "a NES has no network", NULL },
	{ "audio.log",          HULL_SUP_NATIVE,
	  "its sound logged as it plays, from the socket it serves it on: tones, silence, levels, close to when", NULL },
	{ "audio.record",       HULL_SUP_NATIVE,   "its sound kept as a WAV", NULL },
	{ "ssh",                HULL_SUP_EMULATED,
	  "the host's OpenSSH in front of the game: `ssh NAME.hull` opens hull-tui's view of it on "
	  "the terminal, the keyboard pad 1; the machine's name and host key as on every engine, "
	  "the user logging in as the host's user; nothing else, no sftp, no forwarding. Refused "
	  "where the host has no sshd", NULL },
	{ "display.window",     HULL_SUP_NATIVE,
	  "hull-nes's window on the X display the run was given, the keyboard pad 1, its sound "
	  "on the user's sound server", NULL },
	{ "security.no_new_privs", HULL_SUP_NATIVE, "set on the hull-nes process", NULL },
	{ "on_disconnect.stop", HULL_SUP_NATIVE,   NULL, NULL },
	{ "on_disconnect.keep", HULL_SUP_EMULATED,
	  "held by the core past its frontend's end; not past the core's own, hull-nes being its child", NULL },
	{ "hostname",           HULL_SUP_REJECTED, "a NES has no hostname", NULL },
	{ NULL,                 HULL_SUP_NATIVE,   NULL, NULL },
};

static const char *const classes[] = { "console", NULL };

static void *deliver_view(void *arg)
{
	hull_stream *st = arg;
	uint8_t      buffer[65536];
	ssize_t      n;

	while ((n = read(st->socket, buffer, sizeof buffer)) > 0 || (n < 0 && errno == EINTR))
		if (n > 0)
			host->on_data(st->core, st, 1, buffer, (size_t)n);
	host->on_exit(st->core, st->machine, st, 0, 0);
	return NULL;
}

/* A snapshot's name: letters, digits, '.', '_' and '-', at most 64, as
 * the CLI's; never a path. */
static int snapshot_name(const char *name)
{
	size_t n = strlen(name);

	if (n == 0u || n > 64u || name[0] == '.')
		return 0;
	for (size_t i = 0u; i < n; i++)
		if (!isalnum((unsigned char)name[i]) && name[i] != '.' && name[i] != '_' && name[i] != '-')
			return 0;
	return 1;
}

/* One request to the program's control socket, its reply line into
 * `reply`: 0, or -1 with `reply` saying why. */
static int ask_program(const hull_machine *m, const char *request, char *reply, size_t cap)
{
	struct sockaddr_un at;
	struct timeval     wait = { 10, 0 };
	size_t             have = 0u;
	int                fd;

	memset(&at, 0, sizeof at);
	at.sun_family = AF_UNIX;
	if ((size_t)snprintf(at.sun_path, sizeof at.sun_path, "%s/control.sock", m->dir) >= sizeof at.sun_path ||
	    (fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0) {
		snprintf(reply, cap, "the program's control socket cannot be reached");
		return -1;
	}
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof wait);
	if (connect(fd, (struct sockaddr *)&at, sizeof at) != 0 ||
	    send(fd, request, strlen(request), MSG_NOSIGNAL) < 0) {
		snprintf(reply, cap, "%s takes no snapshot: its control socket answers nothing (%s)",
		         m->kind->program, strerror(errno));
		close(fd);
		return -1;
	}
	while (have < cap - 1u) {
		ssize_t got = read(fd, reply + have, cap - 1u - have);

		if (got <= 0)
			break;
		have += (size_t)got;
		if (memchr(reply, '\n', have) != NULL)
			break;
	}
	close(fd);
	reply[have] = '\0';
	if (strchr(reply, '\n') != NULL)
		*strchr(reply, '\n') = '\0';
	if (strcmp(reply, "(ok)") == 0)
		return 0;
	if (have == 0u)
		snprintf(reply, cap, "%s gave no answer within 10 s", m->kind->program);
	return -1;
}

/* A stream that has nothing to say and ends 0: a snapshot done. */
static hull_status finished(hull_core *core, hull_machine *m, hull_stream **out, hull_error *error)
{
	int          pair[2];
	hull_stream *st;

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0 ||
	    (st = calloc(1u, sizeof *st)) == NULL)
		return fail(error, HULL_ERR_INTERNAL, "out of memory");
	close(pair[1]);
	st->machine = m;
	st->core    = core;
	st->socket  = pair[0];
	if (pthread_create(&st->thread, NULL, deliver_view, st) != 0) {
		close(pair[0]);
		free(st);
		return fail(error, HULL_ERR_INTERNAL, "the snapshot's thread could not start");
	}
	*out = st;
	return HULL_OK;
}

/* `hull snapshot take|restore|delete ID NAME` of a running console: its
 * state written to GAME.snapshots/NAME.state by the program, read back
 * from it, or the file removed. */
static hull_status snapshot_running(hull_core *core, hull_machine *m, const char *verb,
                                    const char *name, hull_stream **out, hull_error *error)
{
	static char said[4800];
	char        path[4600];
	char        request[4700];
	char        reply[4400];

	if (m->snapshots[0] == '\0')
		return fail(error, HULL_ERR_UNSUPPORTED, "this console's program takes no snapshot");
	if (!snapshot_name(name))
		return fail(error, HULL_ERR_UNSUPPORTED, "a snapshot's name is letters, digits, '.', '_' "
		            "and '-', at most 64 of them");
	snprintf(path, sizeof path, "%s/%s.state", m->snapshots, name);
	if (strcmp(verb, "delete") == 0) {
		if (unlink(path) != 0) {
			snprintf(said, sizeof said, "no snapshot %s: %s", name, strerror(errno));
			return fail(error, HULL_ERR_RUNTIME, said);
		}
		host->log(m->core, 1, "a snapshot deleted from a running console");
		return finished(core, m, out, error);
	}
	if (strcmp(verb, "take") != 0 && strcmp(verb, "restore") != 0)
		return fail(error, HULL_ERR_UNSUPPORTED, "a snapshot is taken, restored or deleted");
	if (strcmp(verb, "take") == 0 && mkdir(m->snapshots, 0755) != 0 && errno != EEXIST) {
		snprintf(said, sizeof said, "%s cannot be made: %s", m->snapshots, strerror(errno));
		return fail(error, HULL_ERR_RUNTIME, said);
	}
	if (strcmp(verb, "restore") == 0 && access(path, R_OK) != 0) {
		snprintf(said, sizeof said, "no snapshot %s: %s has none", name, m->snapshots);
		return fail(error, HULL_ERR_RUNTIME, said);
	}
	snprintf(request, sizeof request, "(%s \"%s\")\n", verb[0] == 't' ? "save-to" : "load-from", path);
	if (ask_program(m, request, reply, sizeof reply) != 0) {
		snprintf(said, sizeof said, "the snapshot %s was not %s: %s", name,
		         verb[0] == 't' ? "taken" : "restored", reply);
		host->log(m->core, 3, said);
		return fail(error, HULL_ERR_RUNTIME, said);
	}
	return finished(core, m, out, error);
}

/* `view` or `sound` alone: nothing of hull's runs in a console to run a
 * command. The socket is the program's, made a moment after it starts,
 * so it is waited for a little. */
static hull_status console_exec(hull_core *core, hull_machine *m, hull_buf spec, hull_stream **out,
                            hull_error *error)
{
	hull_sexpr_doc     doc;
	hull_sexpr_form    message, argv, word;
	char              *words[3] = { NULL, NULL, NULL };
	unsigned           count = 0u;
	int                asked, fd = -1;
	struct sockaddr_un at;
	hull_stream       *st;

	if (hull_sexpr_open(&doc, spec.data, spec.len, HULL_SEXPR_CANONICAL, NULL) == HULL_SEXPR_OK &&
	    hull_sexpr_first(&doc, &message) && hull_access_find(&doc, &message, "argv", &argv)) {
		hull_sexpr_child(&doc, &argv, &word);
		while (count < 3u && hull_sexpr_next(&doc, &word, &word))
			words[count++] = hull_access_text(&doc, &word);
	}
	/* `hull snapshot VERB ID NAME`, and `hull stop --save`'s take of
	 * hull-saved: the program asked to write or read its state. */
	if (count == 3u && words[0] != NULL && strcmp(words[0], "snapshot") == 0) {
		hull_status done = snapshot_running(core, m, words[1], words[2], out, error);

		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		return done;
	}
	asked = count == 1u && words[0] != NULL ? strcmp(words[0], "view") == 0 ? 1 :
	        strcmp(words[0], "sound") == 0 ? 2 : 0 : 0;
	for (unsigned i = 0u; i < count; i++)
		free(words[i]);
	if (!asked) {
		static char said[256];

		snprintf(said, sizeof said, "nothing of hull's runs in %s to run a command: `view` is its "
		         "picture and pad 1, `sound` its sound", m->kind->noun);
		return fail(error, HULL_ERR_UNSUPPORTED, said);
	}
	memset(&at, 0, sizeof at);
	at.sun_family = AF_UNIX;
	pthread_mutex_lock(&m->lock);
	if (m->done || m->pid <= 0 ||
	    (size_t)snprintf(at.sun_path, sizeof at.sun_path, "%s/%s.sock", m->dir,
	                     asked == 1 ? "view" : "sound") >= sizeof at.sun_path) {
		int gone = m->done || m->pid <= 0;

		pthread_mutex_unlock(&m->lock);
		return fail(error, gone ? HULL_ERR_GONE : HULL_ERR_RUNTIME, gone ?
		            "the machine is not running" : "the view's socket path is too long");
	}
	pthread_mutex_unlock(&m->lock);
	for (int tries = 0; tries < 50; tries++) {
		struct timespec pause = { 0, POLL_NS };

		if ((fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0)
			break;
		if (connect(fd, (struct sockaddr *)&at, sizeof at) == 0)
			break;
		close(fd);
		fd = -1;
		nanosleep(&pause, NULL);
	}
	if (fd < 0) {
		static char said[256];

		snprintf(said, sizeof said, "%s serves no view or sound: it is not running, or too old",
		         m->kind->program);
		return fail(error, HULL_ERR_GONE, said);
	}
	if ((st = calloc(1u, sizeof *st)) == NULL) {
		close(fd);
		return fail(error, HULL_ERR_INTERNAL, "out of memory");
	}
	st->machine = m;
	st->core    = core;
	st->socket  = fd;
	if (pthread_create(&st->thread, NULL, deliver_view, st) != 0) {
		close(fd);
		free(st);
		return fail(error, HULL_ERR_INTERNAL, "the view's thread could not start");
	}
	*out = st;
	return HULL_OK;
}

/* The host's sshd on one end of a new socket, `sshd -i`, as inetd would
 * run it: the other end, or -1. The user's own, so it logs in the user
 * alone, and its configuration is the door's. */
static int open_door(const hull_machine *m, pid_t *child)
{
	int  pair[2];
	char conf[4400];

	snprintf(conf, sizeof conf, "%s/door.conf", m->ssh_dir);
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0)
		return -1;
	*child = fork();
	if (*child < 0) {
		close(pair[0]);
		close(pair[1]);
		return -1;
	}
	if (*child == 0) {
		int null = open("/dev/null", O_WRONLY);

		if (null < 0 || dup2(pair[1], 0) < 0 || dup2(pair[1], 1) < 0 || dup2(null, 2) < 0 ||
		    setsid() < 0)
			_exit(126);
		close_range(3u, ~0u, 0);
		execl(m->sshd, m->sshd, "-i", "-f", conf, (char *)NULL);
		_exit(127);
	}
	close(pair[1]);
	return pair[0];
}

/* Port 22, the door, where the machine has one: a console has no other port. */
static hull_status console_dial(hull_core *core, hull_machine *m, uint16_t port, hull_stream **out,
                            hull_error *error)
{
	hull_stream *st;
	pid_t        child = 0;
	int          fd;

	if (port != 22u || m->ssh_dir == NULL) {
		static char said[256];

		snprintf(said, sizeof said, "%s has no port but (ssh true)'s 22", m->kind->noun);
		return fail(error, HULL_ERR_GONE, port == 22u ? "this machine has no door: (ssh true)" : said);
	}
	if ((fd = open_door(m, &child)) < 0)
		return fail(error, HULL_ERR_RUNTIME, "the door's sshd could not be started");
	if ((st = calloc(1u, sizeof *st)) == NULL) {
		close(fd);
		kill(child, SIGKILL);
		waitpid(child, NULL, 0);
		return fail(error, HULL_ERR_INTERNAL, "out of memory");
	}
	st->machine = m;
	st->core    = core;
	st->socket  = fd;
	st->child   = child;
	if (pthread_create(&st->thread, NULL, deliver_view, st) != 0) {
		close(fd);
		kill(child, SIGKILL);
		waitpid(child, NULL, 0);
		free(st);
		return fail(error, HULL_ERR_INTERNAL, "the connection's thread could not start");
	}
	*out = st;
	return HULL_OK;
}

static hull_status console_stream_write(hull_core *core, hull_stream *st, const uint8_t *data,
                                    size_t length, hull_error *error)
{
	(void)core;
	while (length > 0u) {
		ssize_t n = send(st->socket, data, length, MSG_NOSIGNAL);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return fail(error, HULL_ERR_GONE, "the machine is not running");
		data += n;
		length -= (size_t)n;
	}
	return HULL_OK;
}

/* A viewer's input ending ends nothing: it may still be watching, and
 * the program takes a closed input for a viewer gone. A door's is sshd's. */
static hull_status console_stream_eof(hull_core *core, hull_stream *st, hull_error *error)
{
	(void)core;
	(void)error;
	if (st->child > 0)
		shutdown(st->socket, SHUT_WR);
	return HULL_OK;
}

static hull_status console_stream_close(hull_core *core, hull_stream *st, hull_error *error)
{
	(void)core;
	(void)error;
	shutdown(st->socket, SHUT_RDWR);
	pthread_join(st->thread, NULL);
	close(st->socket);
	if (st->child > 0) {
		kill(st->child, SIGTERM);
		waitpid(st->child, NULL, 0);
	}
	free(st);
	return HULL_OK;
}

static const hull_cap_entry genesis_entries[] = {
	{ "source.dir.direct",  HULL_SUP_NATIVE,   "the directory the game's ROM is in", NULL },
	{ "projection.bind",    HULL_SUP_NATIVE,   "the ROM read from the directory", NULL },
	{ "writeback.none",     HULL_SUP_NATIVE,   NULL, NULL },
	{ "command",            HULL_SUP_EMULATED,
	  "the ROM, a Mega CD disc (GAME.cue, GAME.iso) or a 32X cartridge (GAME.32x, played by "
	  "hull-32x), a file in the directory, then any of hull-genesis's flags: --region, --seed N "
	  "(not a 32X's), --frames N, --screenshot NAME, --bios DIR (a disc's BIOS or a 32X's, the "
	  "user's own dumps; by default the user's $XDG_DATA_HOME/hull/megacd-bios or 32x-bios)", NULL },
	{ "workdir",            HULL_SUP_EMULATED,
	  "a Mega Drive has no directories of its own: hull-genesis runs in the machine's", NULL },
	{ "network.none",       HULL_SUP_NATIVE,   "a Mega Drive here has no network", NULL },
	{ "ssh",                HULL_SUP_EMULATED,
	  "the host's OpenSSH in front of the game: `ssh NAME.hull` opens hull-tui's view of it on "
	  "the terminal, the keyboard pad 1; the machine's name and host key as on every engine, "
	  "the user logging in as the host's user; nothing else, no sftp, no forwarding. Refused "
	  "where the host has no sshd", NULL },
	{ "display.window",     HULL_SUP_NATIVE,
	  "hull-genesis's window on the X display the run was given, the keyboard pad 1, its sound "
	  "on the user's sound server", NULL },
	{ "security.no_new_privs", HULL_SUP_NATIVE, "set on the hull-genesis process", NULL },
	{ "on_disconnect.stop", HULL_SUP_NATIVE,   NULL, NULL },
	{ "on_disconnect.keep", HULL_SUP_EMULATED,
	  "held by the core past its frontend's end; not past the core's own, hull-genesis being its child",
	  NULL },
	{ "hostname",           HULL_SUP_REJECTED, "a Mega Drive has no hostname", NULL },
	{ NULL,                 HULL_SUP_NATIVE,   NULL, NULL },
};

static const char *const nes_bare[]     = { "--open-bus", "--undocumented", "--decimal",
                                            "--frame-irq", NULL };
static const char *const nes_valued[]   = { "--ram", "--bus-conflicts", "--frames", "--screenshot",
                                            NULL };
static const char *const genesis_bare[]   = { NULL };
static const char *const genesis_valued[] = { "--region", "--seed", "--frames", "--screenshot", "--bios",
                                              NULL };
static const char *const nes_named[]      = { "--screenshot", NULL };
static const char *const genesis_named[]  = { "--screenshot", "--bios", NULL };

static const console nes_console = {
	.engine  = "nes",
	.program = "hull-nes",
	.noun    = "a NES",
	.rom     = "GAME.nes",
	.install = "make install-nes, or make hull-nes and put it on PATH",
	.bare    = nes_bare,
	.valued  = nes_valued,
	.named   = nes_named,
	.snapshots = 1,
};

static const console genesis_console = {
	.engine  = "genesis",
	.program = "hull-genesis",
	.noun    = "a Mega Drive",
	.rom     = "GAME.md",
	.install = "make install-genesis, or make hull-genesis and put it on PATH",
	.bare    = genesis_bare,
	.valued  = genesis_valued,
	.named   = genesis_named,
	.bios    = "megacd-bios",
	.other_ending  = ".32x",
	.other_program = "hull-32x",
	.other_bios    = "32x-bios",
	.other_refuses = "--seed",
	.snapshots     = 1,
};

static hull_status nes_create(hull_core *core, hull_buf plan, hull_machine **out, hull_error *error)
{
	return create(&nes_console, core, plan, out, error);
}

static hull_status genesis_create(hull_core *core, hull_buf plan, hull_machine **out,
                                  hull_error *error)
{
	return create(&genesis_console, core, plan, out, error);
}

#define CAPS(name, table)                                \
	{                                                  \
		.struct_size    = sizeof (hull_capabilities),  \
		.engine_name    = name,                        \
		.engine_version = "0.1",                       \
		.classes        = classes,                     \
		.entries        = table,                       \
		.media_types    = NULL,                        \
		.migration      = HULL_MIG_PINNED,             \
		.arches         = NULL,                        \
		.requires_root  = 0,                           \
	}

static const hull_capabilities nes_caps     = CAPS("nes", nes_entries);
static const hull_capabilities genesis_caps = CAPS("genesis", genesis_entries);

#define OPS(make)                                     \
	{                                                 \
		.struct_size  = sizeof (hull_engine_ops),     \
		.create       = make,                         \
		.start        = console_start,                \
		.stop         = console_stop,                 \
		.destroy      = console_destroy,              \
		.signal       = console_signal,               \
		.stats        = console_stats,                \
		.pause        = console_pause,                \
		.exec         = console_exec,                 \
		.stream_write = console_stream_write,         \
		.stream_eof   = console_stream_eof,           \
		.stream_close = console_stream_close,         \
		.dial         = console_dial,                 \
	}

static const hull_engine_ops nes_ops     = OPS(nes_create);
static const hull_engine_ops genesis_ops = OPS(genesis_create);

static const hull_engine nes_engine = {
	.struct_size = sizeof (hull_engine),
	.abi_major   = HULL_ABI_MAJOR,
	.abi_minor   = HULL_ABI_MINOR,
	.caps        = &nes_caps,
	.ops         = &nes_ops,
};

static const hull_engine genesis_engine = {
	.struct_size = sizeof (hull_engine),
	.abi_major   = HULL_ABI_MAJOR,
	.abi_minor   = HULL_ABI_MINOR,
	.caps        = &genesis_caps,
	.ops         = &genesis_ops,
};

const hull_engine *hull_engine_nes(const hull_host_ops *host_ops)
{
	if (host_ops != NULL)
		host = host_ops;
	return &nes_engine;
}

const hull_engine *hull_engine_genesis(const hull_host_ops *host_ops)
{
	if (host_ops != NULL)
		host = host_ops;
	return &genesis_engine;
}
