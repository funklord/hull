/*
 * apple2.c -- the micro class's Apple II engine, `(backend apple2)`
 * (project.md #apple2): a home computer of the 8-bit era, its ROMs, its
 * disks, its keyboard and screen.
 *
 *   (machine (backend apple2) (source "dir:./apple")
 *            (media (medium (type floppy) (source "image:./GAME.dsk"))
 *                   (medium (type floppy) (source "image:./DATA.dsk"))
 *                   (medium (type disk) (source "image:./HARD.hdv")))
 *            (tuning (apple2 (model apple2e-enhanced) (slot4 mockingboard)
 *                            (roms "./roms") (state "./state")))
 *            (display window))
 *
 * The directory is the machine's: hull-apple2 runs in it, and a
 * --screenshot NAME is written there. The floppies go in drives 1 and 2 of
 * the Disk II in slot 6, in order; a disk is the hard disk in slot 7.
 * (roms DIR) names the user's own ROM dumps -- hull ships none of Apple's
 * -- and is $XDG_DATA_HOME/hull/apple2-roms without it. (state DIR) is
 * where a disk the machine writes is kept, a copy of it, so the images
 * given never change; without it the disks are write-protected.
 * (command FLAG...) may give hull-apple2's --frames N and --screenshot NAME.
 *
 * The engine runs `hull-apple2 --window` as a child: it links the
 * GPL-2-or-later core and hull never does, so the machine is a process,
 * as a nes machine's hull-nes is. Under (display window) its window is on
 * the run's X display; without one it runs under SDL's dummy video, a
 * machine with no screen. Its picture and sound are served to viewers
 * (`hull exec ID -- view`, `-- sound`), and its control socket takes
 * `hull type`, `hull key`, `hull media change` and `hull screenshot`
 * while it runs.
 *
 * hull-apple2 is looked for on the core's PATH (`make install-apple2`).
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

#define MAX_ARGS 32u
#define POLL_NS  100000000L

static const hull_host_ops *host;

struct hull_machine {
	hull_core       *core;
	char             dir[4096];        /* the engine's own, under the runtime dir: log, sockets */
	char            *root;             /* the machine's directory */
	char            *display;          /* (display window): the run's X display, or NULL */
	char            *xauthority;
	char            *argv[MAX_ARGS];   /* hull-apple2's, from "--window" on */
	char             detail[512];
	pid_t            pid;
	pthread_t        reader;
	int              reading;
	pthread_mutex_t  lock;
	pthread_cond_t   done_cond;
	int              done;
	int              paused;
	pthread_mutex_t  asking;           /* one request on the control socket at a time */
	char            *ssh_dir;          /* (ssh true): the core's material and the door's */
	char             sshd[64];
	/* (audio ...): its speaker, tapped off its sound socket and logged. */
	int              audio_wanted;
	char            *audio_log;
	char            *audio_record;
	hull_audio_tap  *tap;
	hull_audio_log  *audio;
};

/* `hull exec ID -- view` or `-- sound`: a connection to one of
 * hull-apple2's sockets; or an answer already given. */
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
	pthread_mutex_destroy(&m->asking);
	pthread_cond_destroy(&m->done_cond);
	free(m);
}

/* A name within the machine's directory: no slash at its start, no `..`. */
static int inside(const char *name)
{
	return name[0] != '\0' && name[0] != '/' && strstr(name, "..") == NULL;
}

/* One more of hull-apple2's words, or 0 where they are full. */
static int add(hull_machine *m, unsigned *n, const char *word)
{
	if (*n + 1u >= MAX_ARGS || (m->argv[*n] = strdup(word)) == NULL)
		return 0;
	(*n)++;
	return 1;
}

/* The floppies and the hard disk: an image: each, a file. */
static const char *read_media(hull_machine *m, const hull_sexpr_doc *doc,
                              const hull_sexpr_form *machine, unsigned *n)
{
	hull_sexpr_form entry;
	hull_sexpr_form item;
	unsigned        floppies = 0u;
	int             disks = 0;

	if (!hull_access_find(doc, machine, "media", &entry))
		return NULL;
	hull_sexpr_child(doc, &entry, &item);
	while (hull_sexpr_next(doc, &item, &item)) {
		char       *type = hull_access_value(doc, &item, "type");
		char       *source = hull_access_value(doc, &item, "source");
		int         floppy = type != NULL && strcmp(type, "floppy") == 0;
		int         disk = type != NULL && strcmp(type, "disk") == 0;
		char       *path = NULL;
		const char *flag;
		struct stat st;

		free(type);
		if (source == NULL || strncmp(source, "image:", 6u) != 0 || !(floppy || disk)) {
			free(source);
			return "an Apple II's medium is a floppy or a disk, from an image: file";
		}
		path = hull_access_path(doc, source + 6);
		free(source);
		if (path == NULL || stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
			free(path);
			return "a medium's image is not there, or is not a file";
		}
		if (floppy && floppies == 2u) {
			free(path);
			return "an Apple II's Disk II has two drives: at most two floppies";
		}
		if (disk && disks) {
			free(path);
			return "one hard disk, in slot 7";
		}
		flag = floppy ? (floppies++ == 0u ? "--disk1" : "--disk2") : "--hdd";
		disks |= disk;
		if (!add(m, n, flag) || !add(m, n, path)) {
			free(path);
			return "the machine has more words than hull-apple2 takes";
		}
		free(path);
	}
	return NULL;
}

/* (tuning (apple2 ...)): the model, the cards, the ROMs and the state. */
static const char *read_tuning(hull_machine *m, const hull_sexpr_doc *doc,
                               const hull_sexpr_form *machine, unsigned *n)
{
	static const char *const slots[] = { "slot3", "slot4", "slot5", "slot7" };
	hull_sexpr_form          entry;
	hull_sexpr_form          apple2;
	const char              *why = NULL;

	if (!hull_access_find(doc, machine, "tuning", &entry) ||
	    !hull_access_find(doc, &entry, "apple2", &apple2))
		return NULL;
	{
		char *model = hull_access_value(doc, &apple2, "model");

		if (model != NULL && (!add(m, n, "--model") || !add(m, n, model)))
			why = "the machine has more words than hull-apple2 takes";
		free(model);
	}
	for (unsigned i = 0u; why == NULL && i < sizeof slots / sizeof slots[0]; i++) {
		char *card = hull_access_value(doc, &apple2, slots[i]);
		char  word[64];

		if (card == NULL)
			continue;
		snprintf(word, sizeof word, "%c=%s", slots[i][4], card);
		free(card);
		if (!add(m, n, "--slot") || !add(m, n, word))
			why = "the machine has more words than hull-apple2 takes";
	}
	for (int which = 0; why == NULL && which < 2; which++) {
		char       *text = hull_access_value(doc, &apple2, which == 0 ? "roms" : "state");
		char       *path;
		struct stat st;

		if (text == NULL)
			continue;
		path = hull_access_path(doc, text);
		free(text);
		if (path == NULL || stat(path, &st) != 0 || !S_ISDIR(st.st_mode))
			why = which == 0 ? "apple2's roms is a directory of the user's ROM dumps, and is not "
			                   "there" :
			                   "apple2's state is the directory written disks are kept in, and is "
			                   "not there";
		else if (!add(m, n, which == 0 ? "--roms" : "--saves") || !add(m, n, path))
			why = "the machine has more words than hull-apple2 takes";
		free(path);
	}
	return why;
}

/* (command FLAG...): --frames N and --screenshot NAME, a file in the
 * machine's directory. */
static const char *read_command(hull_machine *m, const hull_sexpr_doc *doc,
                                const hull_sexpr_form *machine, unsigned *n)
{
	hull_sexpr_form entry;
	hull_sexpr_form item;
	char           *words[MAX_ARGS];
	unsigned        count = 0u;
	const char     *why = NULL;

	if (!hull_access_find(doc, machine, "command", &entry))
		return NULL;
	hull_sexpr_child(doc, &entry, &item);
	while (why == NULL && hull_sexpr_next(doc, &item, &item)) {
		if (count + 1u >= MAX_ARGS)
			why = "the command has more words than an Apple II machine takes";
		else if ((words[count] = hull_access_text(doc, &item)) == NULL)
			why = "the command's words cannot be read";
		else
			count++;
	}
	for (unsigned i = 0u; why == NULL && i < count; i += 2u) {
		int frames = strcmp(words[i], "--frames") == 0;
		int shot = strcmp(words[i], "--screenshot") == 0;

		if (!frames && !shot) {
			snprintf(m->detail, sizeof m->detail, "%s is not a flag hull-apple2 takes from a "
			         "machine: --frames N, --screenshot NAME", words[i]);
			why = m->detail;
		} else if (i + 1u >= count) {
			snprintf(m->detail, sizeof m->detail, "%s needs a value", words[i]);
			why = m->detail;
		} else if (shot && !inside(words[i + 1u])) {
			why = "--screenshot names a file in the machine's directory";
		} else {
			char path[8300];

			snprintf(path, sizeof path, "%s/%s", m->root, words[i + 1u]);
			if (!add(m, n, words[i]) || !add(m, n, shot ? path : words[i + 1u]))
				why = "the command has more words than an Apple II machine takes";
		}
	}
	for (unsigned i = 0u; i < count; i++)
		free(words[i]);
	return why;
}

static const char *read_plan(hull_machine *m, const hull_sexpr_doc *doc,
                             const hull_sexpr_form *machine)
{
	char       *source = hull_access_value(doc, machine, "source");
	unsigned    n = 0u;
	const char *why;

	if (source == NULL || strncmp(source, "dir:", 4u) != 0 || source[4] == '\0') {
		free(source);
		return "an Apple II machine runs a dir source, its own directory";
	}
	m->root = hull_access_path(doc, source + 4);
	free(source);
	if (m->root == NULL)
		return "the plan's source is not there";
	/* (audio (log PATH) (record DIR)), each against the spec's directory. */
	{
		hull_sexpr_form audio;

		if (hull_access_find(doc, machine, "audio", &audio)) {
			char *log = hull_access_value(doc, &audio, "log");
			char *record = hull_access_value(doc, &audio, "record");

			m->audio_wanted = 1;
			m->audio_log = log != NULL ? hull_access_path(doc, log) : NULL;
			m->audio_record = record != NULL ? hull_access_path(doc, record) : NULL;
			free(log);
			free(record);
			if ((log != NULL && m->audio_log == NULL) || (record != NULL && m->audio_record == NULL))
				return "the audio log's or recording's path cannot be read";
		}
	}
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
	if (!add(m, &n, "hull-apple2") || !add(m, &n, "--window"))
		return "out of memory";
	if ((why = read_media(m, doc, machine, &n)) != NULL ||
	    (why = read_tuning(m, doc, machine, &n)) != NULL ||
	    (why = read_command(m, doc, machine, &n)) != NULL)
		return why;
	return NULL;
}

static void remove_dir(hull_machine *m)
{
	static const char *const names[] = { "emulator.log", "view.sock", "sound.sock", "control.sock" };
	char path[4200];

	if (m->dir[0] == '\0')
		return;
	for (unsigned i = 0u; i < sizeof names / sizeof names[0]; i++) {
		snprintf(path, sizeof path, "%s/%s", m->dir, names[i]);
		unlink(path);
	}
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
	snprintf(m->dir, sizeof m->dir, "%s/apple2-%ld-%u", parent, (long)getpid(),
	         __atomic_add_fetch(&counter, 1u, __ATOMIC_RELAXED));
	if (mkdir(m->dir, 0700) != 0) {
		m->dir[0] = '\0';
		return "the machine's directory cannot be made";
	}
	return NULL;
}

/* (ssh true): the host's OpenSSH found and door.conf written beside the
 * core's material, its one command hull-tui's view of the machine, as a pc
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
	if (m->sshd[0] == '\0')
		return "(ssh true) on an Apple II machine is the host's OpenSSH in front of it, and this "
		       "host has no sshd: its openssh-server package gives one";
	if (n <= 0 || runtime == NULL || strpbrk(runtime, "\"\\\n") != NULL)
		return "(ssh true): the door's command cannot be written";
	self[n] = '\0';
	if (strpbrk(self, "\"\\\n") != NULL || (slash = strrchr(self, '/')) == NULL)
		return "(ssh true): hull's path cannot go in the door's command";
	/* hull-gui beside hull, as hull finds its other parts. */
	snprintf(gui, sizeof gui, "%.*s/hull-gui", (int)(slash - self), self);
	if (access(gui, X_OK) != 0)
		return "(ssh true) on an Apple II machine opens hull-tui's view of it, and there is no "
		       "hull-gui beside hull: the hull-gui package, or `make gui`, gives one";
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
	 * this is a door to the machine, not a login to the host. */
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

static hull_status apple2_create(hull_core *core, hull_buf plan, hull_machine **out,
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
	m->core = core;
	m->pid  = -1;
	pthread_mutex_init(&m->lock, NULL);
	pthread_mutex_init(&m->asking, NULL);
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

/* What hull-apple2 wrote past `*sent`, handed on as the machine's output. */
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

/* Its speaker -- the Apple II's one sound, a click a toggle -- tapped off
 * its sound socket into its directory, and logged from there. */
static void audio_begins(hull_machine *m)
{
	char        socket_path[4200];
	char        wav[4200];
	char        why[300];
	const char *names[1] = { "speaker" };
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
	const char *data_dir = getenv("XDG_DATA_HOME");
	char        data[4200];
	char       *envp[] = { home, path_entry, "SDL_VIDEODRIVER=dummy", "SDL_AUDIODRIVER=dummy",
	                       NULL, NULL, NULL, NULL, NULL };
	size_t      next = 4u;

	/* HOME is the engine's directory, so nothing writes into the user's;
	 * the default ROM directory is still the user's, so it is named. */
	snprintf(home, sizeof home, "HOME=%s", m->dir);
	snprintf(path_entry, sizeof path_entry, "PATH=%s",
	         path != NULL ? path : "/usr/local/bin:/usr/bin:/bin");
	if (data_dir != NULL && data_dir[0] == '/')
		snprintf(data, sizeof data, "XDG_DATA_HOME=%s", data_dir);
	else
		snprintf(data, sizeof data, "XDG_DATA_HOME=%s/.local/share",
		         getenv("HOME") != NULL ? getenv("HOME") : "/nonexistent");
	envp[next++] = data;
	if (m->display != NULL) {
		snprintf(display, sizeof display, "DISPLAY=%s", m->display);
		envp[2] = display;
		envp[3] = "DBUS_SESSION_BUS_ADDRESS=disabled:";
		envp[next++] = "MESA_SHADER_CACHE_DISABLE=true";
		if (runtime_dir != NULL && runtime_dir[0] == '/') {
			snprintf(runtime, sizeof runtime, "XDG_RUNTIME_DIR=%s", runtime_dir);
			envp[next++] = runtime;
		}
		if (m->xauthority != NULL) {
			snprintf(xauthority, sizeof xauthority, "XAUTHORITY=%s", m->xauthority);
			envp[next++] = xauthority;
		}
	}
	{
		char  view[4200 + 16];
		char  sound[4200 + 16];
		char  control[4200 + 16];
		char  saved[8300];
		char *args[MAX_ARGS + 9u];
		unsigned n = 0u;

		snprintf(view, sizeof view, "%s/view.sock", m->dir);
		snprintf(sound, sizeof sound, "%s/sound.sock", m->dir);
		snprintf(control, sizeof control, "%s/control.sock", m->dir);
		args[n++] = m->argv[0];
		args[n++] = m->argv[1];
		args[n++] = "--view";
		args[n++] = view;
		args[n++] = "--sound";
		args[n++] = sound;
		args[n++] = "--control";
		args[n++] = control;
		/* `hull stop --save`'s state: the start resumes from it, and
		 * hull-apple2 removes it once loaded. */
		snprintf(saved, sizeof saved, "%s/apple2.snapshots/hull-saved.state", m->root);
		if (access(saved, R_OK) == 0) {
			args[n++] = "--resume";
			args[n++] = saved;
		}
		for (unsigned i = 2u; i < MAX_ARGS && m->argv[i] != NULL; i++)
			args[n++] = m->argv[i];
		args[n] = NULL;
		if (chdir(m->root) != 0)
			return;
		hull_access_execute(args, envp);
	}
}

static hull_status apple2_start(hull_core *core, hull_machine *m, hull_error *error)
{
	char  log[4200];
	pid_t parent = getpid();

	(void)core;
	snprintf(log, sizeof log, "%s/emulator.log", m->dir);
	m->pid = fork();
	if (m->pid < 0)
		return fail(error, HULL_ERR_RUNTIME, "hull-apple2 could not be started");
	if (m->pid == 0) {
		int null = open("/dev/null", O_RDONLY);
		int out = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0600);

		if (null < 0 || out < 0 || dup2(null, 0) < 0 || dup2(out, 1) < 0 || dup2(out, 2) < 0 ||
		    setsid() < 0 || prctl(PR_SET_PDEATHSIG, SIGKILL, 0L, 0L, 0L) != 0 ||
		    getppid() != parent || prctl(PR_SET_NO_NEW_PRIVS, 1L, 0L, 0L, 0L) != 0)
			_exit(126);
		close_range(3u, ~0u, 0);
		exec_child(m);
		dprintf(2, "hull-apple2, which an Apple II machine needs (make install-apple2, or make "
		        "hull-apple2 and put it on PATH): %s\n", strerror(errno));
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

static hull_status apple2_stop(hull_core *core, hull_machine *m, int timeout_ms, hull_error *error)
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

static hull_status apple2_destroy(hull_core *core, hull_machine *m, hull_error *error)
{
	if (m == NULL)
		return HULL_OK;
	if (m->reading) {
		apple2_stop(core, m, 0, error);
		pthread_join(m->reader, NULL);
	} else if (m->pid > 0) {
		kill(m->pid, SIGKILL);
		waitpid(m->pid, NULL, 0);
	}
	remove_dir(m);
	release(m);
	return HULL_OK;
}

static hull_status apple2_signal(hull_core *core, hull_machine *m, hull_stream *stream, int signum,
                                 hull_error *error)
{
	(void)core;
	(void)error;
	/* A signal to a stream -- a view -- ends it; the machine goes on. */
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

static hull_status apple2_pause(hull_core *core, hull_machine *m, int paused, hull_error *error)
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

static hull_status apple2_stats(hull_core *core, hull_machine *m, hull_buf *out, hull_error *error)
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

static const hull_cap_entry entries[] = {
	{ "source.dir.direct",  HULL_SUP_NATIVE,   "the machine's directory, where it runs", NULL },
	{ "projection.bind",    HULL_SUP_NATIVE,   "the directory used where it is", NULL },
	{ "writeback.none",     HULL_SUP_NATIVE,
	  "the images are never written: a disk written is a copy in (tuning (apple2 (state DIR)))",
	  NULL },
	{ "media",              HULL_SUP_NATIVE,   NULL, NULL },
	{ "media.image",        HULL_SUP_NATIVE,
	  "a floppy (.dsk, .do, .po, .nib, .woz) in drives 1 and 2 of the Disk II in slot 6, in "
	  "order; a disk (.hdv, .2mg) on the hard disk card in slot 7", NULL },
	{ "media.dir",          HULL_SUP_REJECTED, "an Apple II's disks are images", NULL },
	{ "command",            HULL_SUP_EMULATED,
	  "hull-apple2's --frames N and --screenshot NAME; nothing of hull's runs in an Apple II",
	  NULL },
	{ "workdir",            HULL_SUP_EMULATED,
	  "an Apple II has no directories of hull's: hull-apple2 runs in the machine's", NULL },
	{ "network.none",       HULL_SUP_NATIVE,   "AppleWin's network card is not built", NULL },
	{ "audio.log",          HULL_SUP_NATIVE,
	  "its speaker logged as it plays, from the socket it serves its sound on: tones, silence, levels", NULL },
	{ "audio.record",       HULL_SUP_NATIVE,   "its sound kept as a WAV", NULL },
	{ "display.window",     HULL_SUP_NATIVE,
	  "hull-apple2's window on the X display the run was given, the keyboard the Apple II's, "
	  "its sound on the user's sound server", NULL },
	{ "apple2.model.apple2",           HULL_SUP_NATIVE, "the Apple ][", NULL },
	{ "apple2.model.apple2-plus",      HULL_SUP_NATIVE, "the Apple ][ plus", NULL },
	{ "apple2.model.apple2e",          HULL_SUP_NATIVE, "the Apple //e", NULL },
	{ "apple2.model.apple2e-enhanced", HULL_SUP_NATIVE, "the enhanced Apple //e, the default",
	  NULL },
	{ "apple2.slot3.empty",        HULL_SUP_NATIVE, NULL, NULL },
	{ "apple2.slot3.videohd",      HULL_SUP_NATIVE, "a Video HD card", NULL },
	{ "apple2.slot4.empty",        HULL_SUP_NATIVE, NULL, NULL },
	{ "apple2.slot4.mockingboard", HULL_SUP_NATIVE, "a Mockingboard C, the default", NULL },
	{ "apple2.slot4.mouse",        HULL_SUP_NATIVE, "a mouse card", NULL },
	{ "apple2.slot4.phasor",       HULL_SUP_NATIVE, "a Phasor", NULL },
	{ "apple2.slot5.empty",        HULL_SUP_NATIVE, NULL, NULL },
	{ "apple2.slot5.z80",          HULL_SUP_NATIVE, "a Z80 SoftCard, for CP/M", NULL },
	{ "apple2.slot5.mockingboard", HULL_SUP_NATIVE, "a second Mockingboard C", NULL },
	{ "apple2.slot5.phasor",       HULL_SUP_NATIVE, "a Phasor", NULL },
	{ "apple2.slot5.sam",          HULL_SUP_NATIVE, "a SAM speech card", NULL },
	{ "apple2.slot7.empty",        HULL_SUP_NATIVE, NULL, NULL },
	{ "apple2.slot7.hdd",          HULL_SUP_NATIVE, "the hard disk card; a (type disk) medium puts "
	  "one there", NULL },
	{ "apple2.roms.path",          HULL_SUP_NATIVE, "the user's own ROM dumps, by AppleWin's file "
	  "names; hull ships none of Apple's", NULL },
	{ "apple2.state.path",         HULL_SUP_NATIVE, "where a disk written is kept, a copy, so the "
	  "image never changes; without it the disks are write-protected", NULL },
	{ "security.no_new_privs", HULL_SUP_NATIVE, "set on the hull-apple2 process", NULL },
	{ "on_disconnect.stop", HULL_SUP_NATIVE,   NULL, NULL },
	{ "on_disconnect.keep", HULL_SUP_EMULATED,
	  "held by the core past its frontend's end; not past the core's own, hull-apple2 being its child", NULL },
	{ "ssh",                HULL_SUP_EMULATED,
	  "the host's OpenSSH in front of the machine: `ssh NAME.hull` opens hull-tui's view of it "
	  "on the terminal, the keyboard the Apple II's, F12 to leave; the machine's name and host "
	  "key as on every engine, the user logging in as the host's user; nothing else, no sftp, "
	  "no forwarding. Refused where the host has no sshd", NULL },
	{ "hostname",           HULL_SUP_REJECTED, "an Apple II has no hostname", NULL },
	{ NULL,                 HULL_SUP_NATIVE,   NULL, NULL },
};

static const char *const classes[] = { "micro", NULL };
static const char *const media[]   = { "floppy", "disk", NULL };

static void *deliver(void *arg)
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

/* A connection to hull-apple2's socket `name`, made a moment after it
 * starts, so waited for a little: an fd, or -1 with `why` set. */
static int connect_to(hull_machine *m, const char *name, const char **why, hull_status *code)
{
	struct sockaddr_un at;
	int                fd = -1;

	memset(&at, 0, sizeof at);
	at.sun_family = AF_UNIX;
	pthread_mutex_lock(&m->lock);
	if (m->done || m->pid <= 0 ||
	    (size_t)snprintf(at.sun_path, sizeof at.sun_path, "%s/%s.sock", m->dir, name) >=
	    sizeof at.sun_path) {
		int gone = m->done || m->pid <= 0;

		pthread_mutex_unlock(&m->lock);
		*code = gone ? HULL_ERR_GONE : HULL_ERR_RUNTIME;
		*why = gone ? "the machine is not running" : "the socket's path is too long";
		return -1;
	}
	pthread_mutex_unlock(&m->lock);
	for (int tries = 0; tries < 50; tries++) {
		struct timespec pause = { 0, POLL_NS };

		if ((fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0)
			break;
		if (connect(fd, (struct sockaddr *)&at, sizeof at) == 0)
			return fd;
		close(fd);
		fd = -1;
		nanosleep(&pause, NULL);
	}
	*code = HULL_ERR_GONE;
	*why = "hull-apple2 does not answer: it is not running, or too old";
	return -1;
}

/* `text` as an s-expression string, into `out`: 0, or -1 where it does
 * not fit or holds a character the Apple II's keyboard has no key for. */
static int quoted(const char *text, char *out, size_t cap)
{
	size_t at = 0u;

	if (cap < 3u)
		return -1;
	out[at++] = '"';
	for (; *text != '\0'; text++) {
		unsigned char c = (unsigned char)*text;

		if (at + 4u >= cap || (c >= 0x7fu || (c < 0x20u && c != '\n')))
			return -1;
		if (c == '"' || c == '\\')
			out[at++] = '\\';
		if (c == '\n') {
			out[at++] = '\\';
			c = 'n';
		}
		out[at++] = (char)c;
	}
	out[at++] = '"';
	out[at] = '\0';
	return 0;
}

/* One request on the control socket, its answer read: HULL_OK where it
 * is (ok...), else the error with hull-apple2's words in m->detail. */
static hull_status ask(hull_machine *m, const char *request, hull_error *error)
{
	const char *why = NULL;
	hull_status code = HULL_OK;
	char        reply[512];
	size_t      got = 0u;
	int         fd;

	pthread_mutex_lock(&m->asking);
	if ((fd = connect_to(m, "control", &why, &code)) < 0) {
		pthread_mutex_unlock(&m->asking);
		return fail(error, code, why);
	}
	{
		struct timeval patience = { 10, 0 };

		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &patience, sizeof patience);
	}
	if (send(fd, request, strlen(request), MSG_NOSIGNAL) != (ssize_t)strlen(request) ||
	    send(fd, "\n", 1u, MSG_NOSIGNAL) != 1) {
		close(fd);
		pthread_mutex_unlock(&m->asking);
		return fail(error, HULL_ERR_GONE, "the machine is not running");
	}
	while (got + 1u < sizeof reply) {
		ssize_t n = read(fd, reply + got, sizeof reply - 1u - got);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		got += (size_t)n;
		if (memchr(reply, '\n', got) != NULL)
			break;
	}
	close(fd);
	pthread_mutex_unlock(&m->asking);
	reply[got] = '\0';
	reply[strcspn(reply, "\n")] = '\0';
	if (strncmp(reply, "(ok", 3u) == 0)
		return HULL_OK;
	if (got == 0u)
		return fail(error, HULL_ERR_GONE, "hull-apple2 gave no answer");
	snprintf(m->detail, sizeof m->detail, "hull-apple2: %.480s", reply);
	return fail(error, HULL_ERR_RUNTIME, m->detail);
}

/* A key's name, as `hull key` gives it, as the Apple II's code: -1 for
 * one it has not. One character is itself; ctrl-X its control code. */
static int key_code(const char *name)
{
	static const struct { const char *name; int code; } named[] = {
		{ "ret", 0x0d }, { "return", 0x0d }, { "esc", 0x1b }, { "tab", 0x09 },
		{ "left", 0x08 }, { "right", 0x15 }, { "up", 0x0b }, { "down", 0x0a },
		{ "delete", 0x7f }, { "spc", 0x20 }, { "space", 0x20 },
	};

	for (unsigned i = 0u; i < sizeof named / sizeof named[0]; i++)
		if (strcmp(name, named[i].name) == 0)
			return named[i].code;
	if (strncmp(name, "ctrl-", 5u) == 0 && name[5] != '\0' && name[6] == '\0' &&
	    ((name[5] >= 'a' && name[5] <= 'z') || (name[5] >= 'A' && name[5] <= 'Z')))
		return (name[5] | 0x20) - 'a' + 1;
	if (name[0] >= 0x20 && name[0] < 0x7f && name[1] == '\0')
		return name[0];
	return -1;
}

/* `hull type`, `hull key`, `hull media change` and `hull screenshot`, as
 * requests to hull-apple2; HULL_OK where each was done. */
static hull_status control(hull_machine *m, char **words, unsigned count, hull_error *error)
{
	char request[8400];
	char text[8200];

	if (strcmp(words[0], "type") == 0) {
		if (count != 2u || quoted(words[1], text, sizeof text) != 0)
			return fail(error, HULL_ERR_RUNTIME, "an Apple II types printable ASCII and newlines, "
			            "8 KiB at most at once");
		snprintf(request, sizeof request, "(type %s)", text);
		return ask(m, request, error);
	}
	if (strcmp(words[0], "key") == 0) {
		char *names = count == 2u ? words[1] : NULL;
		char *save = NULL;
		int   codes[256];
		int   n = 0;

		/* Every name checked before any key is pressed. */
		for (char *name = names != NULL ? strtok_r(names, " ", &save) : NULL; name != NULL;
		     name = strtok_r(NULL, " ", &save)) {
			if (n == 256 || (codes[n] = key_code(name)) < 0) {
				snprintf(m->detail, sizeof m->detail, "an Apple II has no key `%s`: one "
				         "character, ret, esc, tab, left, right, up, down, delete, spc, or "
				         "ctrl-A to ctrl-Z", name);
				return fail(error, HULL_ERR_RUNTIME, m->detail);
			}
			n++;
		}
		for (int i = 0; i < n; i++) {
			hull_status done;

			snprintf(request, sizeof request, "(key %d)", codes[i]);
			if ((done = ask(m, request, error)) != HULL_OK)
				return done;
		}
		return n > 0 ? HULL_OK : fail(error, HULL_ERR_RUNTIME, "nothing was given to press");
	}
	if (strcmp(words[0], "change") == 0) {
		int drive = count >= 2u ? strcmp(words[1], "floppy") == 0 ? 1 :
		            strcmp(words[1], "floppy2") == 0 ? 2 : 0 : 0;

		if (drive == 0)
			return fail(error, HULL_ERR_RUNTIME, "an Apple II's drives whose disks change are "
			            "floppy and floppy2, drives 1 and 2 of its Disk II");
		if (count == 2u) {
			snprintf(request, sizeof request, "(eject %d)", drive);
			return ask(m, request, error);
		}
		if (quoted(words[2], text, sizeof text) != 0)
			return fail(error, HULL_ERR_RUNTIME, "the image's path cannot be given to hull-apple2");
		snprintf(request, sizeof request, "(insert %d %s)", drive, text);
		return ask(m, request, error);
	}
	/* screen */
	if (count != 2u || quoted(words[1], text, sizeof text) != 0)
		return fail(error, HULL_ERR_RUNTIME, "a screenshot's path cannot be given to hull-apple2");
	snprintf(request, sizeof request, "(screenshot %s)", text);
	return ask(m, request, error);
}

/* `hull snapshot take|restore|delete ID NAME`: the machine's state,
 * hull-apple2's, in apple2.snapshots/NAME.state in its directory, as a
 * console's are beside its ROM (engine/console.c). */
static hull_status snapshot(hull_machine *m, const char *verb, const char *name, hull_error *error)
{
	char   dir[4200];
	char   path[4400];
	char   text[8800];
	char   request[9000];
	size_t n = strlen(name);

	if (n == 0u || n > 64u || name[0] == '.' || strspn(name, "abcdefghijklmnopqrstuvwxyz"
	                                                         "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") != n)
		return fail(error, HULL_ERR_RUNTIME, "a snapshot's name is letters, digits, '.', '_' and "
		            "'-', at most 64 of them");
	snprintf(dir, sizeof dir, "%s/apple2.snapshots", m->root);
	snprintf(path, sizeof path, "%s/%s.state", dir, name);
	if (strcmp(verb, "delete") == 0) {
		if (unlink(path) == 0)
			return HULL_OK;
		snprintf(m->detail, sizeof m->detail, "no snapshot %s: %s", name, strerror(errno));
		return fail(error, HULL_ERR_RUNTIME, m->detail);
	}
	if (strcmp(verb, "take") == 0 && mkdir(dir, 0755) != 0 && errno != EEXIST) {
		snprintf(m->detail, sizeof m->detail, "%.200s cannot be made: %s", dir, strerror(errno));
		return fail(error, HULL_ERR_RUNTIME, m->detail);
	}
	if (strcmp(verb, "restore") == 0 && access(path, R_OK) != 0) {
		snprintf(m->detail, sizeof m->detail, "no snapshot %s in %.200s", name, dir);
		return fail(error, HULL_ERR_RUNTIME, m->detail);
	}
	if ((strcmp(verb, "take") != 0 && strcmp(verb, "restore") != 0) ||
	    quoted(path, text, sizeof text) != 0)
		return fail(error, HULL_ERR_RUNTIME, "a snapshot is taken, restored or deleted");
	snprintf(request, sizeof request, "(%s %s)", verb[0] == 't' ? "save-to" : "load-from", text);
	return ask(m, request, error);
}

/* An answer already given: a stream that ends at once. */
static hull_status finished_stream(hull_core *core, hull_machine *m, hull_stream **out,
                                   hull_error *error)
{
	hull_stream *st = calloc(1u, sizeof *st);
	int          ends[2];

	if (st == NULL)
		return fail(error, HULL_ERR_INTERNAL, "out of memory");
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) != 0) {
		free(st);
		return fail(error, HULL_ERR_RUNTIME, "a socket for the answer could not be made");
	}
	close(ends[1]);
	st->machine = m;
	st->core    = core;
	st->socket  = ends[0];
	if (pthread_create(&st->thread, NULL, deliver, st) != 0) {
		close(ends[0]);
		free(st);
		return fail(error, HULL_ERR_INTERNAL, "the answer's thread could not start");
	}
	*out = st;
	return HULL_OK;
}

/* `view` and `sound`, served by hull-apple2; `type`, `key`, `change` and
 * `screen`, hull's own words, asked of it. Nothing of hull's runs in an
 * Apple II to run a command. */
static hull_status apple2_exec(hull_core *core, hull_machine *m, hull_buf spec, hull_stream **out,
                               hull_error *error)
{
	hull_sexpr_doc  doc;
	hull_sexpr_form message, argv, word;
	char           *words[3] = { NULL, NULL, NULL };
	unsigned        count = 0u;
	const char     *stream = NULL;
	hull_status     done;
	hull_stream    *st;
	int             fd;

	if (hull_sexpr_open(&doc, spec.data, spec.len, HULL_SEXPR_CANONICAL, NULL) == HULL_SEXPR_OK &&
	    hull_sexpr_first(&doc, &message) && hull_access_find(&doc, &message, "argv", &argv)) {
		hull_sexpr_child(&doc, &argv, &word);
		while (count < 3u && hull_sexpr_next(&doc, &word, &word))
			words[count++] = hull_access_text(&doc, &word);
	}
	if (count == 1u && words[0] != NULL && (strcmp(words[0], "view") == 0 ||
	                                        strcmp(words[0], "sound") == 0))
		stream = words[0];
	if (stream == NULL) {
		int ours = count > 0u && words[0] != NULL &&
		           (strcmp(words[0], "type") == 0 || strcmp(words[0], "key") == 0 ||
		            strcmp(words[0], "change") == 0 || strcmp(words[0], "screen") == 0);
		int snapshotting = count == 3u && words[0] != NULL && strcmp(words[0], "snapshot") == 0;

		done = snapshotting ? snapshot(m, words[1], words[2], error) :
		       ours ? control(m, words, count, error) :
		       fail(error, HULL_ERR_UNSUPPORTED, "nothing of hull's runs in an Apple II to run a "
		            "command: `view` is its picture and keyboard, `sound` its sound");
		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		return done == HULL_OK ? finished_stream(core, m, out, error) : done;
	}
	{
		const char *why = NULL;
		hull_status code = HULL_OK;

		fd = connect_to(m, stream, &why, &code);
		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		if (fd < 0)
			return fail(error, code, why);
	}
	if ((st = calloc(1u, sizeof *st)) == NULL) {
		close(fd);
		return fail(error, HULL_ERR_INTERNAL, "out of memory");
	}
	st->machine = m;
	st->core    = core;
	st->socket  = fd;
	if (pthread_create(&st->thread, NULL, deliver, st) != 0) {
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

/* Port 22, the door, where the machine has one: an Apple II has no other port. */
static hull_status apple2_dial(hull_core *core, hull_machine *m, uint16_t port, hull_stream **out,
                            hull_error *error)
{
	hull_stream *st;
	pid_t        child = 0;
	int          fd;

	if (port != 22u || m->ssh_dir == NULL)
		return fail(error, HULL_ERR_GONE, port == 22u ? "this machine has no door: (ssh true)" :
		            "an Apple II has no port but (ssh true)'s 22");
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
	if (pthread_create(&st->thread, NULL, deliver, st) != 0) {
		close(fd);
		kill(child, SIGKILL);
		waitpid(child, NULL, 0);
		free(st);
		return fail(error, HULL_ERR_INTERNAL, "the connection's thread could not start");
	}
	*out = st;
	return HULL_OK;
}

static hull_status apple2_stream_write(hull_core *core, hull_stream *st, const uint8_t *data,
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

/* A viewer's input ending ends nothing: it may still be watching. A
 * door's is sshd's. */
static hull_status apple2_stream_eof(hull_core *core, hull_stream *st, hull_error *error)
{
	(void)core;
	(void)error;
	if (st->child > 0)
		shutdown(st->socket, SHUT_WR);
	return HULL_OK;
}

static hull_status apple2_stream_close(hull_core *core, hull_stream *st, hull_error *error)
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

static const hull_capabilities caps = {
	.struct_size    = sizeof (hull_capabilities),
	.engine_name    = "apple2",
	.engine_version = "0.1",
	.classes        = classes,
	.entries        = entries,
	.media_types    = media,
	.migration      = HULL_MIG_PINNED,
	.arches         = NULL,
	.requires_root  = 0,
};

static const hull_engine_ops ops = {
	.struct_size  = sizeof (hull_engine_ops),
	.create       = apple2_create,
	.start        = apple2_start,
	.stop         = apple2_stop,
	.destroy      = apple2_destroy,
	.signal       = apple2_signal,
	.stats        = apple2_stats,
	.pause        = apple2_pause,
	.exec         = apple2_exec,
	.stream_write = apple2_stream_write,
	.stream_eof   = apple2_stream_eof,
	.stream_close = apple2_stream_close,
	.dial         = apple2_dial,
};

static const hull_engine engine = {
	.struct_size = sizeof (hull_engine),
	.abi_major   = HULL_ABI_MAJOR,
	.abi_minor   = HULL_ABI_MINOR,
	.caps        = &caps,
	.ops         = &ops,
};

const hull_engine *hull_engine_apple2(const hull_host_ops *host_ops)
{
	if (host_ops != NULL)
		host = host_ops;
	return &engine;
}
