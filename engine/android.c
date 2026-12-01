/*
 * android.c -- the mobile class's first engine: an Android phone run by
 * Google's emulator from the user's own SDK (project.md section 5.4).
 *
 * The machine's directory, under the user's runtime directory, holds an
 * AVD hull writes itself -- a config.ini naming the SDK's system image --
 * and the HOME and TMPDIR the emulator and adb are given, so nothing of
 * the user's ~/.android is read or written. The emulator runs headless
 * (or in its own window under (display window)); an adb server of the
 * machine's own, on a port of its own, reaches it, since the server on
 * 5037 is whoever else's on the host. Once Android says
 * sys.boot_completed, the command runs by `adb shell`: its stdout and
 * stderr are the machine's, its exit status the machine's end. With no
 * command the phone runs until it is stopped.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "access.h"
#include "builtin.h"
#include "usage.h"

#define MAX_ARGS   64u
#define MAX_PORTS  16u
#define MAX_VOLUMES 16u
#define MAX_ENV    64u
#define BOOT_LIMIT 300   /* seconds for Android to say it booted */

static const hull_host_ops *host;

struct hull_machine {
	hull_core      *core;
	char            dir[4096];       /* the machine's own, made here */
	char            sdk[4096];       /* the user's SDK */
	char            image[600];      /* system-images/android-API/TAG/ABI/, under sdk */
	char            api[16];
	char            tag[64];
	char            abi[16];
	char           *argv[MAX_ARGS + 1u];   /* the command; none: a phone kept running */
	char           *envp[MAX_ENV + 1u];
	char           *workdir;
	unsigned long   memory_mib;
	unsigned long   cpus;
	const char     *gpu;             /* the emulator's -gpu: auto, host, swiftshader_indirect */
	char           *state;           /* (mutable direct): the device, kept here; NULL a run's own */
	char           *display;         /* (display window): the run's X display */
	char           *xauthority;
	int             console_port;    /* the emulator's console; its adb is the next */
	int             server_port;     /* the adb server of this machine's own */
	pid_t           pid;             /* the emulator */
	int             reaped;          /* and it has been waited for */
	pid_t           shell;           /* `adb shell`, while the command runs */
	pthread_t       reader;
	int             reading;
	pthread_mutex_t lock;
	pthread_cond_t  done_cond;
	int             done;
	int             stopping;
	int             paused;
	int             booted;          /* Android said sys.boot_completed */
	int             direct;          /* (mutable direct): its data kept in `state` */
	char            address[64];     /* the machine's, section 8.1 */
	char            screen_link[4300]; /* hull/phone/ADDRESS, linked to the frame, or "" */
	unsigned        port_count;
	unsigned        port_host[MAX_PORTS];
	unsigned        port_guest[MAX_PORTS];
	int             listener[MAX_PORTS];  /* on address:host, -1 none */
	unsigned        local[MAX_PORTS];     /* adb forward's port into the phone */
	unsigned        volume_count;
	char           *volume_host[MAX_VOLUMES];   /* a directory or a file */
	char           *volume_guest[MAX_VOLUMES];
	int             volume_dir[MAX_VOLUMES];
	int             volume_rw[MAX_VOLUMES];
	pthread_t       acceptor;
	int             accepting;
	int             ending;          /* the machine's thread is ending it: ports close */
};

/* `hull exec`'s command in the phone: adb's process, its input a pipe,
 * its output handed on by a thread of the stream's own. */
struct hull_stream {
	hull_machine *machine;
	hull_core    *core;
	pid_t         child;
	int           to;                /* its stdin, -1 once ended */
	int           out;
	int           err;
	pthread_t     thread;
};

static hull_status fail(hull_error *error, hull_status code, const char *detail)
{
	if (error != NULL) {
		error->code   = code;
		error->detail = detail;
	}
	return code;
}

static void release(hull_machine *m)
{
	for (unsigned i = 0u; i < MAX_ARGS && m->argv[i] != NULL; i++)
		free(m->argv[i]);
	for (unsigned i = 0u; i < MAX_ENV && m->envp[i] != NULL; i++)
		free(m->envp[i]);
	for (unsigned i = 0u; i < m->volume_count; i++) {
		free(m->volume_host[i]);
		free(m->volume_guest[i]);
	}
	free(m->workdir);
	free(m->state);
	free(m->display);
	free(m->xauthority);
	pthread_mutex_destroy(&m->lock);
	pthread_cond_destroy(&m->done_cond);
	free(m);
}

/* The user's SDK: $ANDROID_SDK_ROOT, else $ANDROID_HOME, else ~/Android/Sdk,
 * the first that holds an emulator. 0, or -1. */
static int find_sdk(hull_machine *m)
{
	const char *home = getenv("HOME");
	const char *tries[] = { getenv("ANDROID_SDK_ROOT"), getenv("ANDROID_HOME"), NULL };
	char        fallback[4096];
	char        emulator[4200];

	if (home != NULL) {
		snprintf(fallback, sizeof fallback, "%s/Android/Sdk", home);
		tries[2] = fallback;
	}
	for (unsigned i = 0u; i < 3u; i++) {
		if (tries[i] == NULL || tries[i][0] != '/')
			continue;
		snprintf(emulator, sizeof emulator, "%s/emulator/emulator", tries[i]);
		if (access(emulator, X_OK) == 0) {
			snprintf(m->sdk, sizeof m->sdk, "%s", tries[i]);
			return 0;
		}
	}
	return -1;
}

/* A word of the source: letters, digits, '_' and '-' alone, so it names a
 * directory of the SDK and nothing above it. */
static int plain_word(const char *s, size_t n)
{
	if (n == 0u)
		return 0;
	for (size_t i = 0u; i < n; i++)
		if (!((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z') ||
		      (s[i] >= '0' && s[i] <= '9') || s[i] == '_' || s[i] == '-' || s[i] == '.'))
			return 0;
	return s[0] != '.';
}

/* `android:API/TAG/ABI`, the SDK's system-images/android-API/TAG/ABI. */
static const char *read_source(hull_machine *m, const char *source)
{
	static char why[1024];
	const char *api = source + 8;
	const char *tag = strchr(api, '/');
	const char *abi = tag != NULL ? strchr(tag + 1, '/') : NULL;
	char        path[4800];
	struct stat st;

	if (strncmp(source, "android:", 8u) != 0 || tag == NULL || abi == NULL ||
	    !plain_word(api, (size_t)(tag - api)) || !plain_word(tag + 1, (size_t)(abi - tag - 1)) ||
	    !plain_word(abi + 1, strlen(abi + 1)) || (size_t)(tag - api) >= sizeof m->api ||
	    (size_t)(abi - tag - 1) >= sizeof m->tag)
		return "an Android source is android:API/TAG/ABI, as android:36/google_apis/x86_64";
	if (strcmp(abi + 1, "x86_64") != 0 && strcmp(abi + 1, "x86") != 0)
		return "the emulator runs an x86_64 or x86 system image on this host; an arm64 one it "
		       "refuses, and an x86_64 image runs an app's ARM code itself";
	memcpy(m->api, api, (size_t)(tag - api));
	memcpy(m->tag, tag + 1, (size_t)(abi - tag - 1));
	snprintf(m->abi, sizeof m->abi, "%s", abi + 1);
	snprintf(m->image, sizeof m->image, "system-images/android-%s/%s/%s/", m->api, m->tag, abi + 1);
	if (find_sdk(m) != 0)
		return "no Android SDK with its emulator: set ANDROID_SDK_ROOT, or install it in "
		       "~/Android/Sdk (hull fetches none, its licence being yours to accept)";
	snprintf(path, sizeof path, "%s/%s", m->sdk, m->image);
	if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) {
		snprintf(why, sizeof why, "the SDK has no %s: sdkmanager \"system-images;android-%s;%s;%s\"",
		         m->image, m->api, m->tag, abi + 1);
		return why;
	}
	return NULL;
}

static const char *read_plan(hull_machine *m, const hull_sexpr_doc *doc,
                             const hull_sexpr_form *machine)
{
	hull_sexpr_form entry;
	hull_sexpr_form item;
	char           *source = hull_access_value(doc, machine, "source");
	const char     *why;
	unsigned        n = 0u;

	if (source == NULL)
		return "the plan names no source";
	why = read_source(m, source);
	free(source);
	if (why != NULL)
		return why;
	m->workdir = hull_access_value(doc, machine, "workdir");
	{
		char *mutability = hull_access_value(doc, machine, "mutable");
		int   direct = mutability != NULL && strcmp(mutability, "direct") == 0;

		free(mutability);
		m->direct = direct;
	}
	/* (tuning (mobile (gpu ...))): the plan writes auto in where it is
	 * left out. The emulator's host GPU renders through an X display --
	 * with none it fails, "Could not start renderer", measured 2026-12-01
	 * -- so auto is the host's GPU for a phone with (display window) on a
	 * host with a render node open to the user, else software; and host
	 * without a display is refused below. */
	int gpu_host = 0;

	m->gpu = "auto";
	{
		hull_sexpr_form tuning;
		hull_sexpr_form section;

		if (hull_access_find(doc, machine, "tuning", &tuning) &&
		    hull_access_find(doc, &tuning, "mobile", &section)) {
			char *gpu = hull_access_value(doc, &section, "gpu");

			char *state = hull_access_value(doc, &section, "state");

			if (state != NULL)
				m->state = hull_access_path(doc, state);
			free(state);
			if (gpu != NULL && strcmp(gpu, "host") == 0)
				m->gpu = "host";
			else if (gpu != NULL && strcmp(gpu, "software") == 0)
				m->gpu = "swiftshader_indirect";
			free(gpu);
		}
	}
	gpu_host = strcmp(m->gpu, "host") == 0;
	if (m->direct && m->state == NULL)
		return "a phone whose data is kept, (mutable direct), keeps it in a directory: "
		       "(tuning (mobile (state \"./phone\")))";
	if (!m->direct && m->state != NULL)
		return "(tuning (mobile (state ...))) keeps a phone's data, which (mutable direct) asks "
		       "for; under overlay its data goes with the run";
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
	if (strcmp(m->gpu, "auto") == 0)
		m->gpu = m->display != NULL && access("/dev/dri/renderD128", R_OK | W_OK) == 0 ?
		         "host" : "swiftshader_indirect";
	else if (gpu_host && m->display == NULL)
		return "(gpu host) renders through an X display, and this phone has none: "
		       "(display window) gives one, or (gpu software) renders on the CPU";
	{
		char *memory = hull_access_value(doc, machine, "memory");

		if (memory != NULL) {
			char         *end;
			unsigned long v = strtoul(memory, &end, 10);

			m->memory_mib = *end == 'G' || *end == 'g' ? v * 1024u :
			                *end == 'M' || *end == 'm' ? v :
			                *end == '\0' ? v / (1024u * 1024u) : 0u;
			free(memory);
			if (m->memory_mib < 1024u)
				return "an Android phone here is given at least 1G of memory";
		}
	}
	{
		char *cpus = hull_access_value(doc, machine, "cpus");

		if (cpus != NULL) {
			m->cpus = strtoul(cpus, NULL, 10);
			free(cpus);
		}
	}
	if (hull_access_find(doc, machine, "command", &entry)) {
		hull_sexpr_child(doc, &entry, &item);
		while (hull_sexpr_next(doc, &item, &item)) {
			if (n == MAX_ARGS)
				return "the command has too many arguments";
			if ((m->argv[n++] = hull_access_text(doc, &item)) == NULL)
				return "an argument holds a NUL byte";
		}
	}
	/* (ports ...): TCP from the machine's address, relayed to adb's
	 * forward into the phone. */
	{
		hull_sexpr_form top;
		char           *address = NULL;

		if (hull_sexpr_first(doc, &top))
			address = hull_access_value(doc, &top, "address");
		if (address != NULL && strlen(address) < sizeof m->address &&
		    strchr(address, '/') == NULL)
			strcpy(m->address, address);
		free(address);
	}
	if (hull_access_find(doc, machine, "ports", &entry)) {
		if (m->address[0] == '\0')
			return "the plan gives its ports no address";
		hull_sexpr_child(doc, &entry, &item);
		while (hull_sexpr_next(doc, &item, &item)) {
			char         *host_port = hull_access_value(doc, &item, "host");
			char         *guest     = hull_access_value(doc, &item, "guest");
			char         *proto     = hull_access_value(doc, &item, "proto");
			unsigned long h = host_port != NULL ? strtoul(host_port, NULL, 10) : 0u;
			unsigned long g = guest != NULL ? strtoul(guest, NULL, 10) : 0u;
			int           udp = proto != NULL && strcmp(proto, "udp") == 0;

			free(host_port);
			free(guest);
			free(proto);
			if (udp)
				return "a phone's ports are TCP: adb forwards no UDP";
			if (m->port_count == MAX_PORTS)
				return "there are too many ports";
			if (h == 0u || h > 65535u || g == 0u || g > 65535u)
				return "a port is a number from 1 to 65535";
			m->port_host[m->port_count]    = (unsigned)h;
			m->port_guest[m->port_count++] = (unsigned)g;
		}
	}
	/* (volumes ...): copies, not shares -- pushed in once Android has
	 * booted, a rw one's guest pulled back over its host when the
	 * command ends. */
	if (hull_access_find(doc, machine, "volumes", &entry)) {
		hull_sexpr_child(doc, &entry, &item);
		while (hull_sexpr_next(doc, &item, &item)) {
			char       *host_path = hull_access_value(doc, &item, "host");
			char       *guest     = hull_access_value(doc, &item, "guest");
			char       *mode      = hull_access_value(doc, &item, "mode");
			unsigned    i = m->volume_count;
			struct stat st;

			if (i == MAX_VOLUMES) {
				free(host_path);
				free(guest);
				free(mode);
				return "there are too many volumes";
			}
			m->volume_host[i]  = host_path != NULL ? hull_access_path(doc, host_path) : NULL;
			m->volume_guest[i] = guest;
			m->volume_rw[i]    = mode == NULL || strcmp(mode, "ro") != 0;
			m->volume_count++;
			free(host_path);
			free(mode);
			if (m->volume_host[i] == NULL || stat(m->volume_host[i], &st) != 0)
				return "a volume's host path is not there";
			if (guest == NULL || guest[0] != '/')
				return "a volume's guest path is a path in the phone, from /";
			m->volume_dir[i] = S_ISDIR(st.st_mode);
		}
	}
	n = 0u;
	if (hull_access_find(doc, machine, "env", &entry)) {
		hull_sexpr_child(doc, &entry, &item);
		while (hull_sexpr_next(doc, &item, &item)) {
			hull_sexpr_form name;
			hull_sexpr_form value;
			char           *key;
			char           *text;

			if (n == MAX_ENV)
				return "env has too many names";
			hull_sexpr_child(doc, &item, &name);
			hull_sexpr_next(doc, &name, &value);
			key  = hull_access_text(doc, &name);
			text = hull_access_text(doc, &value);
			if (key != NULL && text != NULL && plain_word(key, strlen(key)) &&
			    strchr(key, '.') == NULL &&
			    (m->envp[n] = malloc(strlen(key) + strlen(text) + 2u)) != NULL)
				sprintf(m->envp[n], "%s=%s", key, text);
			free(key);
			free(text);
			if (m->envp[n++] == NULL)
				return "an env name is not a shell variable's name";
		}
	}
	return NULL;
}

static int write_file(const char *path, const char *text)
{
	int    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	size_t length = strlen(text);
	int    ok = fd >= 0 && write(fd, text, length) == (ssize_t)length;

	if (fd >= 0 && close(fd) != 0)
		ok = 0;
	return ok ? 0 : -1;
}

/* The machine's directory under the user's runtime directory: home/,
 * tmp/ and the AVD, avd/hull.ini and avd/hull.avd/config.ini. */
static const char *make_dir(hull_machine *m)
{
	const char     *runtime = getenv("XDG_RUNTIME_DIR");
	static unsigned counter;
	char            path[4400];
	char            text[8192];

	if (runtime == NULL || runtime[0] != '/')
		return "XDG_RUNTIME_DIR is not set";
	snprintf(path, sizeof path, "%s/hull", runtime);
	mkdir(path, 0700);
	snprintf(m->dir, sizeof m->dir, "%s/hull/android-%ld-%u", runtime, (long)getpid(),
	         __atomic_add_fetch(&counter, 1u, __ATOMIC_RELAXED));
	if (mkdir(m->dir, 0700) != 0) {
		m->dir[0] = '\0';
		return "the machine's directory cannot be made";
	}
	static const char *const subdirs[] = { "home", "tmp", "avd", "avd/hull.avd" };
	for (unsigned i = 0u; i < sizeof subdirs / sizeof subdirs[0]; i++) {
		snprintf(path, sizeof path, "%s/%s", m->dir, subdirs[i]);
		if (mkdir(path, 0700) != 0)
			return "the machine's directory cannot be made";
	}
	/* The device itself: a run's own, or under (mutable direct) the
	 * state directory, where its data stays between runs. */
	char avd[4300];

	snprintf(avd, sizeof avd, "%s/avd/hull.avd", m->dir);
	if (m->direct) {
		struct stat st;

		if (mkdir(m->state, 0700) != 0 && errno != EEXIST)
			return "the phone's state directory cannot be made";
		if (stat(m->state, &st) != 0 || !S_ISDIR(st.st_mode))
			return "the phone's state is not a directory";
		snprintf(avd, sizeof avd, "%s", m->state);
	}
	snprintf(path, sizeof path, "%s/avd/hull.ini", m->dir);
	snprintf(text, sizeof text, "avd.ini.encoding=UTF-8\npath=%s\ntarget=android-%s\n",
	         avd, m->api);
	if (write_file(path, text) != 0)
		return "the machine's device cannot be written";
	/* A phone's shape: a 1080x2400 screen at 420 dpi, its sensors and
	 * radios, as an emulator's default phone has them. */
	snprintf(text, sizeof text,
	         "abi.type=%s\nhw.cpu.arch=%s\nimage.sysdir.1=%s\ntag.id=%s\n"
	         "hw.lcd.width=1080\nhw.lcd.height=2400\nhw.lcd.density=420\n"
	         "hw.ramSize=%lu\nhw.cpu.ncore=%lu\nhw.keyboard=yes\nhw.mainKeys=no\n"
	         "hw.gpu.enabled=yes\nhw.gpu.mode=%s\n"
	         "disk.dataPartition.size=4G\nPlayStore.enabled=false\n"
	         "hw.accelerometer=yes\nhw.gyroscope=yes\nhw.sensors.orientation=yes\n"
	         "hw.sensors.proximity=yes\nhw.sensors.light=yes\nhw.sensors.magnetic_field=yes\n"
	         "hw.gps=yes\nhw.battery=yes\nhw.camera.back=emulated\nhw.camera.front=emulated\n"
	         "fastboot.forceColdBoot=yes\n",
	         m->abi, m->abi, m->image, m->tag,
	         m->memory_mib != 0u ? m->memory_mib : 2048u, m->cpus != 0u ? m->cpus : 2u, m->gpu);
	snprintf(path, sizeof path, "%s/config.ini", avd);
	if (write_file(path, text) != 0)
		return "the machine's device cannot be written";
	return NULL;
}

static int remove_one(const char *path, const struct stat *st, int kind, struct FTW *at)
{
	(void)st;
	(void)at;
	return kind == FTW_DP ? rmdir(path) : unlink(path);
}

/* The directory this engine made, whole: the emulator writes files there
 * (its data, its caches, its locks) whose names no one lists, so the
 * directory is vouched for instead -- made here, under the runtime
 * directory, its name this engine's. */
static void remove_dir(hull_machine *m)
{
	const char *runtime = getenv("XDG_RUNTIME_DIR");
	char        mine[4200];

	if (m->dir[0] == '\0' || runtime == NULL || runtime[0] != '/')
		return;
	snprintf(mine, sizeof mine, "%s/hull/android-", runtime);
	if (strncmp(m->dir, mine, strlen(mine)) == 0 && strstr(m->dir, "/..") == NULL)
		nftw(m->dir, remove_one, 16, FTW_DEPTH | FTW_PHYS);
	m->dir[0] = '\0';
}

/* A local TCP port nobody holds now, from `from` up, stepping `step`. */
static int free_port(int from, int to, int step, int pair)
{
	for (int port = from; port <= to; port += step) {
		int ok = 1;

		for (int k = 0; k <= pair && ok; k++) {
			int                fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
			struct sockaddr_in at = { .sin_family = AF_INET,
			                          .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
			                          .sin_port = htons((uint16_t)(port + k)) };

			ok = fd >= 0 && bind(fd, (struct sockaddr *)&at, sizeof at) == 0;
			if (fd >= 0)
				close(fd);
		}
		if (ok)
			return port;
	}
	return -1;
}

/* The environment the emulator and adb run in: the machine's own HOME,
 * TMPDIR, AVD home and adb server, the SDK's; DISPLAY for a window. */
static void child_env(const hull_machine *m, char **envp, char store[8][4400])
{
	const char *path = getenv("PATH");
	unsigned    n = 0u;

	snprintf(store[0], sizeof store[0], "HOME=%s/home", m->dir);
	snprintf(store[1], sizeof store[1], "TMPDIR=%s/tmp", m->dir);
	snprintf(store[2], sizeof store[2], "ANDROID_AVD_HOME=%s/avd", m->dir);
	snprintf(store[3], sizeof store[3], "ANDROID_SDK_ROOT=%s", m->sdk);
	snprintf(store[4], sizeof store[4], "ANDROID_ADB_SERVER_PORT=%d", m->server_port);
	snprintf(store[5], sizeof store[5], "PATH=%s", path != NULL ? path : "/usr/bin:/bin");
	for (; n < 6u; n++)
		envp[n] = store[n];
	if (m->display != NULL) {
		snprintf(store[6], sizeof store[6], "DISPLAY=%s", m->display);
		envp[n++] = store[6];
		if (m->xauthority != NULL) {
			snprintf(store[7], sizeof store[7], "XAUTHORITY=%s", m->xauthority);
			envp[n++] = store[7];
		}
	}
	envp[n] = NULL;
}

/* adb with the machine's server and device, argv after the serial; its
 * stdout into `out` (NULL: discarded). Its exit status, or -1. */
static int adb(const hull_machine *m, char *out, size_t cap, const char *const *args)
{
	char        env_store[8][4400];
	char       *envp[10];
	char        bin[4200];
	char        serial[40];
	const char *argv[16];
	unsigned    n = 0u;
	int         pipe_fds[2];
	pid_t       pid;
	int         status;
	size_t      at = 0u;

	snprintf(bin, sizeof bin, "%s/platform-tools/adb", m->sdk);
	snprintf(serial, sizeof serial, "emulator-%d", m->console_port);
	argv[n++] = "adb";
	argv[n++] = "-s";
	argv[n++] = serial;
	for (; *args != NULL && n < 15u; args++)
		argv[n++] = *args;
	argv[n] = NULL;
	child_env(m, envp, env_store);
	if (pipe2(pipe_fds, O_CLOEXEC) != 0)
		return -1;
	if ((pid = fork()) == 0) {
		int null = open("/dev/null", O_RDWR);

		dup2(null, 0);
		dup2(out != NULL ? pipe_fds[1] : null, 1);
		dup2(null, 2);
		execve(bin, (char *const *)argv, envp);
		_exit(127);
	}
	close(pipe_fds[1]);
	if (pid < 0) {
		close(pipe_fds[0]);
		return -1;
	}
	for (ssize_t got; out != NULL && at + 1u < cap &&
	                  (got = read(pipe_fds[0], out + at, cap - 1u - at)) > 0;)
		at += (size_t)got;
	if (out != NULL)
		out[at] = '\0';
	close(pipe_fds[0]);
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/* `s` single-quoted for Android's shell. */
static void quote(char *out, size_t cap, size_t *at, const char *s)
{
	if (*at + 1u < cap)
		out[(*at)++] = '\'';
	for (; *s != '\0' && *at + 5u < cap; s++) {
		if (*s == '\'') {
			memcpy(out + *at, "'\\''", 4u);
			*at += 4u;
		} else {
			out[(*at)++] = *s;
		}
	}
	if (*at + 1u < cap)
		out[(*at)++] = '\'';
	out[*at] = '\0';
}

/* The command as one line of Android's shell: cd to the workdir, the env,
 * the words each quoted. */
static void shell_line(const hull_machine *m, char *out, size_t cap)
{
	size_t at = 0u;

	out[0] = '\0';
	at += (size_t)snprintf(out, cap, "cd ");
	quote(out, cap, &at, m->workdir != NULL ? m->workdir : "/");
	at += (size_t)snprintf(out + at, cap - at, " && ");
	for (unsigned i = 0u; i < MAX_ENV && m->envp[i] != NULL; i++) {
		const char *eq = strchr(m->envp[i], '=');

		at += (size_t)snprintf(out + at, cap - at, "%.*s=", (int)(eq - m->envp[i]), m->envp[i]);
		quote(out, cap, &at, eq + 1);
		at += (size_t)snprintf(out + at, cap - at, " ");
	}
	at += (size_t)snprintf(out + at, cap - at, "exec ");
	for (unsigned i = 0u; i < MAX_ARGS && m->argv[i] != NULL; i++) {
		if (i > 0u && at + 1u < cap)
			out[at++] = ' ';
		quote(out, cap, &at, m->argv[i]);
	}
}

static void set_done(hull_machine *m)
{
	pthread_mutex_lock(&m->lock);
	m->done = 1;
	pthread_cond_broadcast(&m->done_cond);
	pthread_mutex_unlock(&m->lock);
}

/* Whether the emulator has ended, reaping it once: a pid waited for is
 * not asked again, nor signalled. */
static int emulator_gone(hull_machine *m)
{
	int   status;
	pid_t got;

	if (m->reaped)
		return 1;
	got = waitpid(m->pid, &status, WNOHANG);
	if (got == m->pid || (got < 0 && errno == ECHILD))
		m->reaped = 1;
	return m->reaped;
}

/* The command by `adb shell`, its stdout and stderr handed on as the
 * machine's. Its exit status, or -1. */
static int run_command(hull_machine *m)
{
	char        env_store[8][4400];
	char       *envp[10];
	char        bin[4200];
	char        serial[40];
	char        line[65536];
	int         out[2];
	int         err[2];
	int         status;
	pid_t       pid;

	snprintf(bin, sizeof bin, "%s/platform-tools/adb", m->sdk);
	snprintf(serial, sizeof serial, "emulator-%d", m->console_port);
	shell_line(m, line, sizeof line);
	child_env(m, envp, env_store);
	if (pipe2(out, O_CLOEXEC) != 0)
		return -1;
	if (pipe2(err, O_CLOEXEC) != 0) {
		close(out[0]);
		close(out[1]);
		return -1;
	}
	pid = fork();
	if (pid == 0) {
		int null = open("/dev/null", O_RDONLY);
		char *const argv[] = { "adb", "-s", serial, "shell", "-T", "--", line, NULL };

		dup2(null, 0);
		dup2(out[1], 1);
		dup2(err[1], 2);
		execve(bin, argv, envp);
		_exit(127);
	}
	close(out[1]);
	close(err[1]);
	if (pid < 0) {
		close(out[0]);
		close(err[0]);
		return -1;
	}
	pthread_mutex_lock(&m->lock);
	m->shell = pid;
	pthread_mutex_unlock(&m->lock);
	/* Both pipes drained as they fill, by poll-free alternation: each read
	 * is a pipe's whole buffer or nothing waiting, so neither fills. */
	{
		int open_fds = 2;
		int fds[2] = { out[0], err[0] };

		for (int i = 0; i < 2; i++)
			fcntl(fds[i], F_SETFL, O_NONBLOCK);
		while (open_fds > 0) {
			int any = 0;

			for (int i = 0; i < 2; i++) {
				uint8_t buffer[16384];
				ssize_t got;

				if (fds[i] < 0)
					continue;
				got = read(fds[i], buffer, sizeof buffer);
				if (got > 0) {
					host->on_data(m->core, NULL, i + 1, buffer, (size_t)got);
					any = 1;
				} else if (got == 0) {
					close(fds[i]);
					fds[i] = -1;
					open_fds--;
				}
			}
			if (!any && open_fds > 0) {
				struct timespec pause = { 0, 20000000L };

				nanosleep(&pause, NULL);
			}
		}
	}
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
	pthread_mutex_lock(&m->lock);
	m->shell = 0;
	pthread_mutex_unlock(&m->lock);
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/* The emulator ended by the console's kill, else TERM, else KILL. */
static void end_emulator(hull_machine *m)
{
	const char *const kill_args[] = { "emu", "kill", NULL };
	struct timespec   tick = { 0, 100000000L };

	adb(m, NULL, 0u, kill_args);
	for (int i = 0; i < 100 && !emulator_gone(m); i++)
		nanosleep(&tick, NULL);
	if (!emulator_gone(m)) {
		kill(m->pid, SIGTERM);
		for (int i = 0; i < 50 && !emulator_gone(m); i++)
			nanosleep(&tick, NULL);
		if (!emulator_gone(m)) {
			kill(m->pid, SIGKILL);
			waitpid(m->pid, NULL, 0);
			m->reaped = 1;
		}
	}
	/* What it left in its process group, its own since its setsid: the
	 * watchdog it starts, `emulator -kill PID -sleep 20`, outlived it by
	 * a second, measured 2026-12-01. A group's id is not reused while a
	 * member lives, so this reaches this machine's processes alone. */
	kill(-m->pid, SIGKILL);
}

static void end_server(hull_machine *m)
{
	char        env_store[8][4400];
	char       *envp[10];
	char        bin[4200];
	pid_t       pid;

	snprintf(bin, sizeof bin, "%s/platform-tools/adb", m->sdk);
	child_env(m, envp, env_store);
	if ((pid = fork()) == 0) {
		char *const argv[] = { "adb", "kill-server", NULL };
		int         null = open("/dev/null", O_RDWR);

		dup2(null, 0);
		dup2(null, 1);
		dup2(null, 2);
		execve(bin, argv, envp);
		_exit(127);
	}
	if (pid > 0)
		waitpid(pid, NULL, 0);
}

/* One connection relayed both ways until either side closes. */
typedef struct relay {
	int from;
	int to;
} relay;

static void *copy_both(void *arg)
{
	relay        *rl = arg;
	struct pollfd fds[2] = { { rl->from, POLLIN, 0 }, { rl->to, POLLIN, 0 } };
	uint8_t       buffer[16384];

	for (;;) {
		if (poll(fds, 2, -1) < 0 && errno != EINTR)
			break;
		for (int i = 0; i < 2; i++) {
			if (fds[i].revents & (POLLIN | POLLHUP | POLLERR)) {
				ssize_t got = read(fds[i].fd, buffer, sizeof buffer);
				int     other = fds[1 - i].fd;

				if (got <= 0)
					goto done;
				for (ssize_t at = 0; at < got;) {
					ssize_t put = send(other, buffer + at, (size_t)(got - at), MSG_NOSIGNAL);

					if (put <= 0)
						goto done;
					at += put;
				}
			}
		}
	}
done:
	close(rl->from);
	close(rl->to);
	free(rl);
	return NULL;
}

/* Each listener's connections, each relayed to its forward into the
 * phone, until the machine is done. */
static void *accept_all(void *arg)
{
	hull_machine *m = arg;
	struct pollfd fds[MAX_PORTS];

	for (unsigned i = 0u; i < m->port_count; i++)
		fds[i] = (struct pollfd){ m->listener[i], POLLIN, 0 };
	for (;;) {
		pthread_mutex_lock(&m->lock);
		int over = m->done || m->stopping || m->ending;
		pthread_mutex_unlock(&m->lock);

		if (over)
			break;
		if (poll(fds, m->port_count, 200) <= 0)
			continue;
		for (unsigned i = 0u; i < m->port_count; i++) {
			int                client;
			int                phone;
			struct sockaddr_in at = { .sin_family = AF_INET,
			                          .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
			                          .sin_port = htons((uint16_t)m->local[i]) };
			relay             *rl;
			pthread_t          thread;

			if (!(fds[i].revents & POLLIN))
				continue;
			if ((client = accept4(m->listener[i], NULL, NULL, SOCK_CLOEXEC)) < 0)
				continue;
			phone = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
			if (phone < 0 || connect(phone, (struct sockaddr *)&at, sizeof at) != 0 ||
			    (rl = malloc(sizeof *rl)) == NULL) {
				close(client);
				if (phone >= 0)
					close(phone);
				continue;
			}
			rl->from = client;
			rl->to   = phone;
			if (pthread_create(&thread, NULL, copy_both, rl) != 0) {
				close(client);
				close(phone);
				free(rl);
				continue;
			}
			pthread_detach(thread);
		}
	}
	return NULL;
}

/* Each port: adb forward's local port into the phone, and a listener on
 * the machine's address. NULL, or why not. */
static const char *open_ports(hull_machine *m)
{
	static char why[200];

	for (unsigned i = 0u; i < m->port_count; i++) {
		char               guest[32];
		char               said[64] = "";
		const char        *args[] = { "forward", "tcp:0", guest, NULL };
		struct sockaddr_in at = { .sin_family = AF_INET,
		                          .sin_port = htons((uint16_t)m->port_host[i]) };
		int                one = 1;

		snprintf(guest, sizeof guest, "tcp:%u", m->port_guest[i]);
		if (adb(m, said, sizeof said, args) != 0 || (m->local[i] = (unsigned)strtoul(said, NULL, 10)) == 0u)
			return "adb could not forward a port into the phone";
		if (inet_pton(AF_INET, m->address, &at.sin_addr) != 1)
			return "the machine's address is not IPv4";
		m->listener[i] = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
		if (m->listener[i] < 0)
			return "a socket for a port could not be made";
		setsockopt(m->listener[i], SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
		if (bind(m->listener[i], (struct sockaddr *)&at, sizeof at) != 0 ||
		    listen(m->listener[i], 16) != 0) {
			snprintf(why, sizeof why, "port %u at %s is taken", m->port_host[i], m->address);
			return why;
		}
	}
	if (m->port_count > 0u) {
		if (pthread_create(&m->acceptor, NULL, accept_all, m) != 0)
			return "the ports' thread could not start";
		m->accepting = 1;
	}
	return NULL;
}

static void close_ports(hull_machine *m)
{
	if (m->accepting) {
		pthread_join(m->acceptor, NULL);
		m->accepting = 0;
	}
	for (unsigned i = 0u; i < m->port_count; i++)
		if (m->listener[i] >= 0) {
			close(m->listener[i]);
			m->listener[i] = -1;
		}
}

/* Each volume's host pushed to its guest path: a directory's contents
 * into it, made where missing. 0, or -1 having logged which. */
static int push_volumes(hull_machine *m)
{
	for (unsigned i = 0u; i < m->volume_count; i++) {
		char        from[4200];
		char        line[600];
		const char *mkdir_args[] = { "shell", "mkdir", "-p", m->volume_guest[i], NULL };
		const char *args[] = { "push", from, m->volume_guest[i], NULL };

		snprintf(from, sizeof from, "%s%s", m->volume_host[i], m->volume_dir[i] ? "/." : "");
		if ((m->volume_dir[i] && adb(m, NULL, 0u, mkdir_args) != 0) ||
		    adb(m, NULL, 0u, args) != 0) {
			snprintf(line, sizeof line, "a volume could not be copied into the phone at %s",
			         m->volume_guest[i]);
			host->log(m->core, 3, line);
			return -1;
		}
	}
	return 0;
}

/* Each rw volume's guest pulled back over its host. */
static void pull_volumes(hull_machine *m)
{
	for (unsigned i = 0u; i < m->volume_count; i++) {
		char        from[600];
		char        line[700];
		const char *args[] = { "pull", from, m->volume_host[i], NULL };

		if (!m->volume_rw[i])
			continue;
		snprintf(from, sizeof from, "%s%s", m->volume_guest[i], m->volume_dir[i] ? "/." : "");
		if (adb(m, NULL, 0u, args) != 0) {
			snprintf(line, sizeof line, "a volume's %s could not be copied back from the phone",
			         m->volume_guest[i]);
			host->log(m->core, 3, line);
		}
	}
}

/* Boot, then the command, then the end: the machine's life on a thread
 * of its own. */
static void *run_machine(void *arg)
{
	hull_machine     *m = arg;
	const char *const boot_args[] = { "shell", "getprop", "sys.boot_completed", NULL };
	struct timespec   started;
	struct timespec   now;
	struct timespec   tick = { 1, 0 };
	char              said[64];
	int               booted = 0;
	int               code = -1;

	clock_gettime(CLOCK_MONOTONIC, &started);
	for (;;) {
		pthread_mutex_lock(&m->lock);
		int stopping = m->stopping;
		pthread_mutex_unlock(&m->lock);

		if (stopping || emulator_gone(m))
			break;
		if (adb(m, said, sizeof said, boot_args) == 0 && said[0] == '1') {
			booted = 1;
			pthread_mutex_lock(&m->lock);
			m->booted = 1;
			pthread_mutex_unlock(&m->lock);
			break;
		}
		clock_gettime(CLOCK_MONOTONIC, &now);
		if (now.tv_sec - started.tv_sec > BOOT_LIMIT)
			break;
		nanosleep(&tick, NULL);
	}
	if (booted && m->address[0] != '\0') {
		const char *runtime = getenv("XDG_RUNTIME_DIR");
		char        frame[64];
		char        parent[4200];

		snprintf(frame, sizeof frame, "/dev/shm/videmulator%d", m->console_port);
		if (runtime != NULL && runtime[0] == '/') {
			snprintf(parent, sizeof parent, "%s/hull/phone", runtime);
			mkdir(parent, 0700);
			snprintf(m->screen_link, sizeof m->screen_link, "%s/%s", parent, m->address);
			unlink(m->screen_link);
			if (symlink(frame, m->screen_link) != 0)
				m->screen_link[0] = '\0';
		}
	}
	if (booted && m->port_count > 0u) {
		const char *why = open_ports(m);

		if (why != NULL) {
			host->log(m->core, 3, why);
			booted = 0;
		}
	}
	if (booted && push_volumes(m) != 0)
		booted = 0;
	if (booted) {
		if (m->argv[0] != NULL) {
			code = run_command(m);
			if (code >= 0)
				pull_volumes(m);
		} else {
			/* A phone kept running: until it is stopped or ends. */
			for (;;) {
				pthread_mutex_lock(&m->lock);
				int stopping = m->stopping;
				pthread_mutex_unlock(&m->lock);

				if (stopping || emulator_gone(m))
					break;
				nanosleep(&tick, NULL);
			}
			code = 0;
		}
	} else if (!m->stopping) {
		host->log(m->core, 3, "the Android emulator did not boot within five minutes, or ended "
		          "before it did: its log is emulator.log in the machine's directory");
	}
	pthread_mutex_lock(&m->lock);
	m->ending = 1;
	pthread_mutex_unlock(&m->lock);
	close_ports(m);
	/* A kept phone's writes on its disk before the emulator goes: its end
	 * is a kill, and Android's cache would go with it. */
	if (m->direct && booted) {
		const char *const sync_args[] = { "shell", "sync", NULL };

		adb(m, NULL, 0u, sync_args);
	}
	end_emulator(m);
	end_server(m);
	/* Its frame by its own name, which a killed emulator leaves, and the
	 * link to it. */
	{
		char frame[64];

		snprintf(frame, sizeof frame, "/dev/shm/videmulator%d", m->console_port);
		unlink(frame);
		if (m->screen_link[0] != '\0')
			unlink(m->screen_link);
	}
	set_done(m);
	if (code >= 0)
		host->on_exit(m->core, m, NULL, code, 0);
	else
		host->on_exit(m->core, m, NULL, -1, m->stopping ? SIGTERM : SIGKILL);
	host->on_state(m->core, m, "stopped");
	return NULL;
}

static hull_status android_create(hull_core *core, hull_buf plan, hull_machine **out,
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
	for (unsigned i = 0u; i < MAX_PORTS; i++)
		m->listener[i] = -1;
	pthread_mutex_init(&m->lock, NULL);
	pthread_cond_init(&m->done_cond, NULL);
	if ((reason = read_plan(m, &doc, &machine)) == NULL)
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

static hull_status android_start(hull_core *core, hull_machine *m, hull_error *error)
{
	char  log[4300];
	pid_t parent = getpid();

	(void)core;
	/* The console port even, its adb the next, in the emulator's range. */
	m->console_port = free_port(5554, 5682, 2, 1);
	m->server_port  = free_port(15037, 15999, 1, 0);
	if (m->console_port < 0 || m->server_port < 0)
		return fail(error, HULL_ERR_RUNTIME, "no free port for the emulator or its adb");
	snprintf(log, sizeof log, "%s/emulator.log", m->dir);
	m->pid = fork();
	if (m->pid < 0)
		return fail(error, HULL_ERR_RUNTIME, "the emulator could not be started");
	if (m->pid == 0) {
		char        env_store[8][4400];
		char       *envp[10];
		char        bin[4200];
		char        ports[32];
		int         null = open("/dev/null", O_RDONLY);
		int         out = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0600);
		const char *argv[24];
		unsigned    n = 0u;

		if (null < 0 || out < 0 || dup2(null, 0) < 0 || dup2(out, 1) < 0 || dup2(out, 2) < 0 ||
		    setsid() < 0 || prctl(PR_SET_PDEATHSIG, SIGKILL, 0L, 0L, 0L) != 0 ||
		    getppid() != parent || prctl(PR_SET_NO_NEW_PRIVS, 1L, 0L, 0L, 0L) != 0)
			_exit(126);
		close_range(3u, ~0u, 0);
		snprintf(bin, sizeof bin, "%s/emulator/emulator", m->sdk);
		snprintf(ports, sizeof ports, "%d,%d", m->console_port, m->console_port + 1);
		argv[n++] = "emulator";
		argv[n++] = "-avd";
		argv[n++] = "hull";
		argv[n++] = "-ports";
		argv[n++] = ports;
		argv[n++] = "-no-snapshot";
		argv[n++] = "-no-boot-anim";
		argv[n++] = "-no-audio";
		/* Its screen in shared memory, /dev/shm/videmulatorPORT -- a
		 * header of 24 bytes, the width and height first, then RGBA --
		 * which hull-gui reads through hull/phone/ADDRESS. */
		argv[n++] = "-share-vid";
		argv[n++] = "-gpu";
		argv[n++] = m->gpu;
		if (m->display == NULL)
			argv[n++] = "-no-window";
		argv[n] = NULL;
		child_env(m, envp, env_store);
		execve(bin, (char *const *)argv, envp);
		dprintf(2, "the Android emulator, %s: %s\n", bin, strerror(errno));
		_exit(127);
	}
	if (pthread_create(&m->reader, NULL, run_machine, m) != 0) {
		kill(m->pid, SIGKILL);
		waitpid(m->pid, NULL, 0);
		return fail(error, HULL_ERR_INTERNAL, "the machine's thread could not start");
	}
	m->reading = 1;
	host->on_state(m->core, m, "running");
	return HULL_OK;
}

/* Until the machine's thread is done or `ms` pass: 1 if it was. */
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

/* The command's shell ended, then the thread ends the emulator; KILL if
 * that has not happened within `timeout_ms`. */
static hull_status android_stop(hull_core *core, hull_machine *m, int timeout_ms,
                                hull_error *error)
{
	(void)core;
	(void)error;
	pthread_mutex_lock(&m->lock);
	m->stopping = 1;
	if (!m->done) {
		if (m->paused && m->pid > 0)
			kill(m->pid, SIGCONT);
		if (m->shell > 0)
			kill(m->shell, SIGTERM);
	}
	pthread_mutex_unlock(&m->lock);
	if (!wait_done(m, timeout_ms > 0 ? timeout_ms + 20000 : 20000)) {
		pthread_mutex_lock(&m->lock);
		if (!m->done && m->pid > 0)
			kill(m->pid, SIGKILL);
		pthread_mutex_unlock(&m->lock);
		wait_done(m, 10000);
	}
	return HULL_OK;
}

static hull_status android_destroy(hull_core *core, hull_machine *m, hull_error *error)
{
	if (m == NULL)
		return HULL_OK;
	if (m->reading) {
		android_stop(core, m, 0, error);
		pthread_join(m->reader, NULL);
	} else if (m->pid > 0) {
		kill(m->pid, SIGKILL);
		waitpid(m->pid, NULL, 0);
	}
	remove_dir(m);
	release(m);
	return HULL_OK;
}

static int is_adb(pid_t pid);

static hull_status android_signal(hull_core *core, hull_machine *m, hull_stream *stream,
                                  int signum, hull_error *error)
{
	(void)core;
	(void)error;
	if (stream != NULL) {
		if (is_adb(stream->child))
			kill(stream->child, signum);
		return HULL_OK;
	}
	pthread_mutex_lock(&m->lock);
	if (!m->done && m->shell > 0)
		kill(m->shell, signum);
	pthread_mutex_unlock(&m->lock);
	return HULL_OK;
}

/* The emulator stopped where it is, and let go on. */
static hull_status android_pause(hull_core *core, hull_machine *m, int paused, hull_error *error)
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

/* Whether `pid` is still the stream's adb: a pid is a moment, so it is
 * read again right before it is signalled, the thread reaping it on its
 * own time. */
static int is_adb(pid_t pid)
{
	char path[64];
	char name[32] = "";
	int  fd;

	snprintf(path, sizeof path, "/proc/%ld/comm", (long)pid);
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return 0;
	if (read(fd, name, sizeof name - 1u) < 0)
		name[0] = '\0';
	close(fd);
	return strncmp(name, "adb", 3u) == 0;
}

/* Both pipes handed on as they fill, then the command's status: the
 * stream's life. */
static void *deliver(void *arg)
{
	hull_stream *st = arg;
	int          fds[2] = { st->out, st->err };
	int          open_fds = 2;
	int          status = 0;

	for (int i = 0; i < 2; i++)
		fcntl(fds[i], F_SETFL, O_NONBLOCK);
	while (open_fds > 0) {
		int any = 0;

		for (int i = 0; i < 2; i++) {
			uint8_t buffer[16384];
			ssize_t got;

			if (fds[i] < 0)
				continue;
			got = read(fds[i], buffer, sizeof buffer);
			if (got > 0) {
				host->on_data(st->core, st, i + 1, buffer, (size_t)got);
				any = 1;
			} else if (got == 0) {
				close(fds[i]);
				fds[i] = -1;
				open_fds--;
			}
		}
		if (!any && open_fds > 0) {
			struct timespec pause = { 0, 20000000L };

			nanosleep(&pause, NULL);
		}
	}
	while (waitpid(st->child, &status, 0) < 0 && errno == EINTR)
		;
	if (WIFSIGNALED(status))
		host->on_exit(st->core, st->machine, st, -1, WTERMSIG(status));
	else
		host->on_exit(st->core, st->machine, st, WEXITSTATUS(status), 0);
	return NULL;
}

/* `hull exec ID -- CMD ...`: CMD by adb shell in the phone, as the
 * machine's own command is; `emu ...` to the emulator's console instead,
 * by `adb emu` -- its sensors, battery, GPS, SMS, calls, fingerprint
 * (`emu finger touch 1`), as the emulator's console names them. A touch
 * on the screen is the phone's own `input tap X Y` and `input swipe`. */
static hull_status android_exec(hull_core *core, hull_machine *m, hull_buf spec,
                                hull_stream **out, hull_error *error)
{
	char           *line = NULL;
	hull_sexpr_doc  doc;
	hull_sexpr_form message;
	hull_sexpr_form argv_form;
	hull_sexpr_form word;
	hull_stream    *st;
	char           *words[MAX_ARGS + 1u] = { NULL };
	unsigned        count = 0u;
	char            env_store[8][4400];
	char           *envp[10];
	char            bin[4200];
	char            serial[40];
	const char     *argv[MAX_ARGS + 8u];
	unsigned        n = 0u;
	int             in[2];
	int             outp[2];
	int             errp[2];
	int             booted;

	if (hull_sexpr_open(&doc, spec.data, spec.len, HULL_SEXPR_CANONICAL, NULL) == HULL_SEXPR_OK &&
	    hull_sexpr_first(&doc, &message) && hull_access_find(&doc, &message, "argv", &argv_form)) {
		hull_sexpr_child(&doc, &argv_form, &word);
		while (count < MAX_ARGS && hull_sexpr_next(&doc, &word, &word))
			words[count++] = hull_access_text(&doc, &word);
	}
	pthread_mutex_lock(&m->lock);
	booted = m->booted && !m->done;
	pthread_mutex_unlock(&m->lock);
	if (count == 0u || !booted) {
		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		return count == 0u ? fail(error, HULL_ERR_UNSUPPORTED, "nothing was given to run") :
		       fail(error, HULL_ERR_BUSY, "the phone has not finished booting");
	}
	snprintf(bin, sizeof bin, "%s/platform-tools/adb", m->sdk);
	snprintf(serial, sizeof serial, "emulator-%d", m->console_port);
	argv[n++] = "adb";
	argv[n++] = "-s";
	argv[n++] = serial;
	if (strcmp(words[0], "emu") == 0) {
		argv[n++] = "emu";
		for (unsigned i = 1u; i < count; i++)
			argv[n++] = words[i];
	} else {
		size_t at = 0u;

		if ((line = malloc(65536u)) == NULL) {
			for (unsigned i = 0u; i < count; i++)
				free(words[i]);
			return fail(error, HULL_ERR_INTERNAL, "out of memory");
		}
		line[0] = '\0';
		for (unsigned i = 0u; i < count; i++) {
			if (i > 0u && at + 1u < 65536u)
				line[at++] = ' ';
			quote(line, 65536u, &at, words[i]);
		}
		argv[n++] = "shell";
		argv[n++] = "-T";
		argv[n++] = "--";
		argv[n++] = line;
	}
	argv[n] = NULL;
	if ((st = calloc(1u, sizeof *st)) == NULL) {
		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		free(line);
		return fail(error, HULL_ERR_INTERNAL, "out of memory");
	}
	st->machine = m;
	st->core    = core;
	if (pipe2(in, O_CLOEXEC) != 0 || pipe2(outp, O_CLOEXEC) != 0 || pipe2(errp, O_CLOEXEC) != 0) {
		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		free(line);
		free(st);
		return fail(error, HULL_ERR_RUNTIME, "pipes for the command could not be made");
	}
	child_env(m, envp, env_store);
	st->child = fork();
	if (st->child == 0) {
		dup2(in[0], 0);
		dup2(outp[1], 1);
		dup2(errp[1], 2);
		execve(bin, (char *const *)argv, envp);
		_exit(127);
	}
	for (unsigned i = 0u; i < count; i++)
		free(words[i]);
	free(line);
	close(in[0]);
	close(outp[1]);
	close(errp[1]);
	st->to  = in[1];
	st->out = outp[0];
	st->err = errp[0];
	if (st->child < 0 || pthread_create(&st->thread, NULL, deliver, st) != 0) {
		if (st->child > 0) {
			kill(st->child, SIGKILL);
			waitpid(st->child, NULL, 0);
		}
		close(st->to);
		close(st->out);
		close(st->err);
		free(st);
		return fail(error, HULL_ERR_RUNTIME, "adb could not be started for the command");
	}
	*out = st;
	return HULL_OK;
}

static hull_status android_stream_write(hull_core *core, hull_stream *st, const uint8_t *data,
                                        size_t length, hull_error *error)
{
	(void)core;
	while (length > 0u) {
		ssize_t n = st->to >= 0 ? write(st->to, data, length) : -1;

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return fail(error, HULL_ERR_GONE, "the command has ended");
		data += n;
		length -= (size_t)n;
	}
	return HULL_OK;
}

static hull_status android_stream_eof(hull_core *core, hull_stream *st, hull_error *error)
{
	(void)core;
	(void)error;
	if (st->to >= 0) {
		close(st->to);
		st->to = -1;
	}
	return HULL_OK;
}

static hull_status android_stream_close(hull_core *core, hull_stream *st, hull_error *error)
{
	(void)core;
	(void)error;
	if (st->to >= 0) {
		close(st->to);
		st->to = -1;
	}
	if (is_adb(st->child))
		kill(st->child, SIGTERM);
	pthread_join(st->thread, NULL);
	free(st);
	return HULL_OK;
}

static hull_status android_stats(hull_core *core, hull_machine *m, hull_buf *out,
                                 hull_error *error)
{
	static unsigned char encoded[128];
	hull_usage           usage;
	int                  ok;

	(void)core;
	memset(&usage, 0, sizeof usage);
	pthread_mutex_lock(&m->lock);
	ok = !m->done && m->pid > 0 && hull_usage_add(m->pid, &usage) != 0;
	pthread_mutex_unlock(&m->lock);
	if (!ok)
		return fail(error, HULL_ERR_GONE, "the machine is not running");
	out->data = encoded;
	out->len  = hull_usage_encode(&usage, encoded, sizeof encoded);
	return out->len == 0u ? fail(error, HULL_ERR_INTERNAL, "stats do not fit") : HULL_OK;
}

static const hull_cap_entry entries[] = {
	{ "source.android.overlay", HULL_SUP_NATIVE,
	  "a system image of the user's own SDK, android:API/TAG/ABI; the phone's data is its "
	  "machine's, gone with it", NULL },
	{ "source.android.direct",  HULL_SUP_NATIVE,
	  "the phone's data kept between runs in (tuning (mobile (state DIR))), the device's "
	  "own directory", NULL },
	{ "projection.bind",    HULL_SUP_NATIVE,   "nothing projected: the image is the SDK's", NULL },
	{ "writeback.none",     HULL_SUP_NATIVE,   NULL, NULL },
	{ "command",            HULL_SUP_NATIVE,
	  "by adb shell once Android has booted, its stdout and stderr the run's, its exit status "
	  "the run's end; with none, the phone runs until it is stopped", NULL },
	{ "workdir",            HULL_SUP_EMULATED, "a cd in the shell line, as adb shell starts in /",
	  NULL },
	{ "env",                HULL_SUP_EMULATED, "NAME=value before the command in the shell line",
	  NULL },
	{ "memory",             HULL_SUP_NATIVE,   "the device's RAM, hw.ramSize, at least 1G", NULL },
	{ "cpus",               HULL_SUP_NATIVE,   "the device's cores, hw.cpu.ncore", NULL },
	{ "mobile.gpu.auto",    HULL_SUP_NATIVE,
	  "the host's GPU for a phone with (display window) where a render node is open to the "
	  "user, else software", NULL },
	{ "mobile.gpu.host",    HULL_SUP_NATIVE,
	  "the host's GPU, by the emulator's OpenGL ES and Vulkan translators, through the "
	  "window's X display: refused without (display window)", NULL },
	{ "mobile.gpu.software", HULL_SUP_NATIVE, "SwiftShader, on the host's CPU", NULL },
	{ "mobile.state.path",  HULL_SUP_NATIVE,
	  "the device's own directory, its data kept there under (mutable direct)", NULL },
	{ "volumes",            HULL_SUP_EMULATED,
	  "copies, not shares: pushed into the phone once it has booted, a rw volume's guest "
	  "pulled back over its host when the command ends; nothing deleted in either", NULL },
	{ "ports",              HULL_SUP_EMULATED,
	  "TCP at the machine's address, relayed to adb's forward into the phone once it has "
	  "booted; UDP refused", NULL },
	{ "network.nat",        HULL_SUP_NATIVE,
	  "the emulator's own user network: the phone reaches out, the host is 10.0.2.2", NULL },
	{ "display.window",     HULL_SUP_NATIVE,
	  "the emulator's own window on the run's X display, its touch the mouse's", NULL },
	{ "security.no_new_privs", HULL_SUP_NATIVE, "set on the emulator", NULL },
	{ "on_disconnect.stop", HULL_SUP_NATIVE,   NULL, NULL },
	{ "on_disconnect.keep", HULL_SUP_REJECTED,
	  "not yet: the emulator is a child of the core, and dies with it", NULL },
	{ "hostname",           HULL_SUP_REJECTED, "a phone's name is its build's", NULL },
	{ NULL,                 HULL_SUP_NATIVE,   NULL, NULL },
};

static const char *const classes[] = { "mobile", NULL };
static const char *const arches[]  = { "amd64", NULL };

static const hull_capabilities caps = {
	.struct_size    = sizeof (hull_capabilities),
	.engine_name    = "android-emulator",
	.engine_version = "0.1",
	.classes        = classes,
	.entries        = entries,
	.media_types    = NULL,
	.migration      = HULL_MIG_PINNED,
	.arches         = arches,
	.requires_root  = 0,
};

static const hull_engine_ops ops = {
	.struct_size = sizeof (hull_engine_ops),
	.create      = android_create,
	.start       = android_start,
	.stop        = android_stop,
	.destroy     = android_destroy,
	.signal      = android_signal,
	.exec        = android_exec,
	.stream_write = android_stream_write,
	.stream_eof  = android_stream_eof,
	.stream_close = android_stream_close,
	.stats       = android_stats,
	.pause       = android_pause,
};

static const hull_engine engine = {
	.struct_size = sizeof (hull_engine),
	.abi_major   = HULL_ABI_MAJOR,
	.abi_minor   = HULL_ABI_MINOR,
	.caps        = &caps,
	.ops         = &ops,
};

const hull_engine *hull_engine_android_emulator(const hull_host_ops *host_ops)
{
	if (host_ops != NULL)
		host = host_ops;
	return &engine;
}
