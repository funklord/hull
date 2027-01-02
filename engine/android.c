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
 *
 * Cuttlefish, AOSP's virtual device, and a phone that is one -- plugged in,
 * or reached over the network -- are engines of the class too, below, and
 * share the half that is adb's. Of a real phone hull starts only commands
 * and ends only those: it is not booted, stopped, reset or cleaned, and
 * the adb server is the user's own, which holds it and whose key it knows.
 */

#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <sched.h>
#include <arpa/inet.h>
#include <linux/if_tun.h>
#include <linux/vhost.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <linux/capability.h>
#include <sys/syscall.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "access.h"
#include "builtin.h"
#include "media.h"
#include "usage.h"
#include "tcg.h"

#define MAX_ARGS   64u
#define MAX_PORTS  16u
#define MAX_VOLUMES 16u
#define MAX_ENV    64u
#define SERIAL_MAX 160u  /* a paired phone's is its mDNS name */
/* Seconds for Android to say it booted: under a minute on an idle host, ten
 * minutes at a load of 110 (measured 2026-12-31). */
#define BOOT_LIMIT 1800

/* Where the emulator finds the phone's Bluetooth, in the machine's own
 * directory: its name short, a socket's path being 107 bytes at most. */
#define RADIO_SOCKET "radio"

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
	unsigned long   width;           /* (tuning (mobile (width ...) ...)): its screen, or 0 */
	unsigned long   height;
	unsigned long   density;
	unsigned long   fold_width;      /* (fold ...): its outer screen, or 0 */
	unsigned long   fold_height;
	char           *speaker;         /* a WAV file made of what it plays, or NULL */
	int             tone;            /* (microphone tone): it hears one, not silence */
	int             warm;            /* (start warm): from the state it had once booted */
	int             kept_fd;         /* that state's directory, locked while it is used; or -1 */
	char            kept[4100];      /* and its path, $XDG_CACHE_HOME/hull/phone-KEY, or "" */
	char           *heard;           /* (microphone FILE): a WAV file it hears, or NULL */
	char           *mic_dex;         /* hull-phone-mic.dex beside hull, which plays it there */
	char           *ble_air;         /* (bluetooth (air NAME)): its Bluetooth's air, or NULL */
	char           *wifi_air;        /* (wifi (air NAME)): its Wi-Fi's, or NULL */
	pid_t           radio;           /* what both are behind, engine/phone_radio.c; 0 where none is */
	pid_t           mic;             /* adb running that in the phone, 0 where none is */
	char           *camera;          /* (camera FILE): what its cameras see, or NULL */
	const char     *gpu;             /* the emulator's -gpu: auto, host, swiftshader_indirect */
	char           *state;           /* (mutable direct): the device, kept here; NULL a run's own */
	char           *display;         /* (display window): the run's X display */
	char           *xauthority;
	char           *gl_display;      /* otherwise the run's X display, for the host GPU alone */
	int             console_port;    /* the emulator's console; its adb is the next */
	int             server_port;     /* the adb server of this machine's own */
	int             port_claims[2];  /* that they are this machine's, while it is there; or -1 */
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
	int             saving;          /* a phone is booted to start warm from, not for this run's use */
	int             direct;          /* (mutable direct): its data kept in `state` */
	char            address[64];     /* the machine's, section 8.1 */
	char            screen_link[4300]; /* hull/phone/ADDRESS, linked to the frame, or "" */
	unsigned        port_count;
	unsigned        port_host[MAX_PORTS];
	unsigned        port_guest[MAX_PORTS];
	int             listener[MAX_PORTS];  /* on address:host, -1 none */
	unsigned        local[MAX_PORTS];     /* adb forward's port into the phone */
	int             door;            /* the ports' entry that is adb's door, -1 none */
	unsigned        volume_count;
	char           *volume_host[MAX_VOLUMES];   /* a directory or a file */
	char           *volume_guest[MAX_VOLUMES];
	int             volume_dir[MAX_VOLUMES];
	int             volume_rw[MAX_VOLUMES];
	pthread_t       acceptor;
	int             accepting;
	int             ending;          /* the machine's thread is ending it: ports close */
	char            adb_bin[4200];   /* the adb it is reached by */
	char            serial[SERIAL_MAX]; /* and the device's name to it */
	int             boot_limit;      /* seconds for Android to say it booted */
	/* A real phone: none of the rest is its. */
	int             device;
	int             held;            /* its lock, while this machine has it */
	int             silent;          /* seconds it has not answered */
	/* Cuttlefish (section 5.4): launch_cvd in namespaces of the machine's
	 * own, which `pid` is the first process of. */
	int             cuttlefish;
	int             arm64;           /* a Cuttlefish arm64 guest: qemu-system-aarch64 */
	int             foreign;         /* its arch not the host's: TCG, KVM refused */
	char            cvd[4096];       /* its host package and images, unpacked together */
	char            home[4300];      /* the device's working tree: dir/home, or the state */
	int             instance;        /* launch_cvd's; its vsock CID is this and 2 */
	char            instance_lock[4300];
	int             tcg;             /* qemu's TCG, not KVM: no /dev/kvm, or (accel tcg) */
	int             movbe;           /* KVM, MOVBE emulated by KVM on #UD: the host lacks it */
	int             nat;             /* (network nat): passt behind its ethernet */
	int             cut_off;         /* (network none) on the emulator: its networks switched off */
	pid_t           passt;
	int             relay_listener;  /* adb's way in: loopback here, to dir/adb.sock */
	int             relay_port;
	int             vnc;             /* (display vnc): qemu's VNC, by dir/vnc.sock */
	int             vnc_listener;    /* at the machine's address, port 5900 */
	pthread_t       relay_thread;
	int             relaying;
	char            netns[64];       /* its network namespace, as /proc names it */
	char            tmp[64];         /* launch_cvd's TMPDIR, /tmp/hull-cvd-PID-N */
};

/* `hull exec`'s command in the phone: adb's process, its input a pipe,
 * its output handed on by a thread of the stream's own. */
struct hull_stream {
	hull_machine *machine;
	hull_core    *core;
	pid_t         child;
	int           to;                /* its stdin, -1 once ended */
	int           out;
	int           err;               /* -1 with a terminal: its output is out's */
	int           tty;               /* a terminal's master, for its size; -1 none */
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
	for (unsigned i = 0u; i < 2u; i++)
		if (m->port_claims[i] >= 0)
			close(m->port_claims[i]);
	if (m->kept_fd >= 0)
		close(m->kept_fd);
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
	free(m->speaker);
	free(m->heard);
	free(m->mic_dex);
	free(m->camera);
	free(m->ble_air);
	free(m->wifi_air);
	free(m->display);
	free(m->xauthority);
	free(m->gl_display);
	pthread_mutex_destroy(&m->lock);
	pthread_cond_destroy(&m->done_cond);
	free(m);
}

/* The SDK: $ANDROID_SDK_ROOT, else $ANDROID_HOME, else ~/Android/Sdk, else
 * the one `hull android fetch` put in the cache -- of those holding an
 * emulator, the first with the system image `image`, else the first. 0,
 * or -1. */
static int find_sdk(hull_machine *m, const char *image)
{
	const char *home = getenv("HOME");
	const char *cache = getenv("XDG_CACHE_HOME");
	const char *tries[] = { getenv("ANDROID_SDK_ROOT"), getenv("ANDROID_HOME"), NULL, NULL };
	char        fallback[4096];
	char        fetched[4096];
	char        path[4800];
	int         first = -1;

	if (home != NULL) {
		snprintf(fallback, sizeof fallback, "%s/Android/Sdk", home);
		tries[2] = fallback;
	}
	if (cache != NULL && cache[0] == '/')
		snprintf(fetched, sizeof fetched, "%s/hull/android-sdk", cache);
	else if (home != NULL)
		snprintf(fetched, sizeof fetched, "%s/.cache/hull/android-sdk", home);
	else
		fetched[0] = '\0';
	tries[3] = fetched[0] != '\0' ? fetched : NULL;
	for (unsigned i = 0u; i < 4u; i++) {
		struct stat st;

		if (tries[i] == NULL || tries[i][0] != '/')
			continue;
		snprintf(path, sizeof path, "%s/emulator/emulator", tries[i]);
		if (access(path, X_OK) != 0)
			continue;
		if (first < 0)
			first = (int)i;
		snprintf(path, sizeof path, "%s/%s", tries[i], image);
		if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
			snprintf(m->sdk, sizeof m->sdk, "%s", tries[i]);
			return 0;
		}
	}
	if (first < 0)
		return -1;
	snprintf(m->sdk, sizeof m->sdk, "%s", tries[first]);
	return 0;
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
	if (find_sdk(m, m->image) != 0)
		return "no Android SDK with its emulator: `hull android fetch` downloads one, or set "
		       "ANDROID_SDK_ROOT";
	snprintf(m->adb_bin, sizeof m->adb_bin, "%s/platform-tools/adb", m->sdk);
	m->boot_limit = BOOT_LIMIT;
	snprintf(path, sizeof path, "%s/%s", m->sdk, m->image);
	if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) {
		snprintf(why, sizeof why, "no SDK here has %s: `hull android fetch` downloads Android 16's, API 36, "
		         "and `hull android fetch 35` and `29` those; any other by sdkmanager "
		         "\"system-images;android-%s;%s;%s\", or a set of its own in "
		         "~/.config/hull/sources.conf",
		         m->image, m->api, m->tag, abi + 1);
		return why;
	}
	return NULL;
}

/* Whether the CPU has MOVBE, which Cuttlefish's x86_64 builds take for
 * granted: their variant is silvermont (SSE4.2, POPCNT, MOVBE; no AVX), and
 * Android 17's init traps on MOVBE on a CPU without it, the device
 * boot-looping between its A and B slots -- measured 2026-12-01 on a Xeon
 * X5675. KVM emulates MOVBE where the host lacks it, so the guest is told
 * it has it. Read from /proc/cpuinfo's flags. */
static int has_movbe(void)
{
	static const char *const needed[] = { " movbe" };
	char  line[8192];
	FILE *in = fopen("/proc/cpuinfo", "re");
	int   found = 0;

	if (in == NULL)
		return 0;
	while (fgets(line, sizeof line, in) != NULL) {
		if (strncmp(line, "flags", 5u) != 0)
			continue;
		found = 1;
		for (unsigned i = 0u; i < sizeof needed / sizeof needed[0]; i++) {
			const char *at = strstr(line, needed[i]);
			size_t      n = strlen(needed[i]);

			if (at == NULL || (at[n] != ' ' && at[n] != '\n'))
				found = 0;
		}
		break;
	}
	fclose(in);
	return found;
}

/* A path the engine writes into a script, a mount's options or a socket:
 * nothing that would end or split one. */
static int plain_path(const char *s)
{
	return s[0] == '/' && strpbrk(s, "',:\\\n\"$`") == NULL;
}

/* Whether the file at `path` holds `text`, read in chunks that overlap
 * by its length; a file past 64 MiB is not read to its end. */
static int file_holds(const char *path, const char *text)
{
	size_t length = strlen(text);
	char   chunk[65536];
	int    fd = open(path, O_RDONLY | O_CLOEXEC);
	off_t  at = 0;
	int    found = 0;

	if (fd < 0 || length == 0u || length >= sizeof chunk) {
		if (fd >= 0)
			close(fd);
		return 0;
	}
	while (!found && at < (off_t)64 << 20) {
		ssize_t got = pread(fd, chunk, sizeof chunk, at);

		if (got < (ssize_t)length)
			break;
		found = memmem(chunk, (size_t)got, text, length) != NULL;
		at += got - (ssize_t)(length - 1u);
	}
	close(fd);
	return found;
}

/* The kind of kernel a Cuttlefish build's boot.img holds, read from its
 * header, version 3 or 4, whose kernel starts a 4 KiB page in: 0 x86's
 * bzImage ("HdrS" at 0x202), 1 arm64's Image ("ARMd" at 0x38), -1
 * neither. The guest's architecture, which launch_cvd takes the same way
 * and android-info.txt does not say. */
static int guest_kernel(const char *dir)
{
	char          path[4400];
	unsigned char page[4096 + 0x210];
	int           fd;
	ssize_t       got;

	snprintf(path, sizeof path, "%s/boot.img", dir);
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return -1;
	got = pread(fd, page, sizeof page, 0);
	close(fd);
	if (got != (ssize_t)sizeof page || memcmp(page, "ANDROID!", 8u) != 0)
		return -1;
	if (memcmp(page + 4096 + 0x202, "HdrS", 4u) == 0)
		return 0;
	if (memcmp(page + 4096 + 0x38, "ARMd", 4u) == 0)
		return 1;
	return -1;
}

/* The package's qemu that runs the phone, by the guest's architecture. */
static const char *cvd_qemu(const hull_machine *m)
{
	return m->arm64 ? "qemu-system-aarch64" : "qemu-system-x86_64";
}

/* `cuttlefish:DIR`: a Cuttlefish host package and its device's images,
 * unpacked into one directory as ci.android.com gives them -- bin/launch_cvd
 * beside super.img. Relative to the spec. Its adb is its own. */
static const char *read_cuttlefish(hull_machine *m, const hull_sexpr_doc *doc, const char *source)
{
	static const char *const needed[] = { "bin/launch_cvd", "bin/stop_cvd", "bin/adb" };
	char *dir = hull_access_path(doc, source + 11);
	char  path[4400];
	int   kind;

	if (dir == NULL || strlen(dir) >= sizeof m->cvd)
		return "a Cuttlefish source is cuttlefish:DIR, the directory its host package and images "
		       "were unpacked into";
	snprintf(m->cvd, sizeof m->cvd, "%s", dir);
	free(dir);
	if (!plain_path(m->cvd))
		return "a Cuttlefish directory's path holds none of ' , : \\ \" $ `, which the engine "
		       "writes into a mount's options and a script";
	for (unsigned i = 0u; i < sizeof needed / sizeof needed[0]; i++) {
		snprintf(path, sizeof path, "%s/%s", m->cvd, needed[i]);
		if (access(path, X_OK) != 0)
			return "the Cuttlefish directory has no bin/launch_cvd, bin/stop_cvd, bin/adb and its "
			       "qemu: `hull cuttlefish fetch` downloads one, or unpack cvd-host_package.tar.gz "
			       "into it";
	}
	snprintf(path, sizeof path, "%s/super.img", m->cvd);
	if (access(path, R_OK | W_OK) != 0)
		return "the Cuttlefish directory has no super.img it may write -- unzip the device's "
		       "*-img-*.zip into it; launch_cvd unpacks its sparse images there in place the first "
		       "time";
	/* A build after 16968706 carries its host tools as stubs that run only
	 * inside cuttlefish-base's installation, which hull does not use (the
	 * holder's word, 2026-12-04): its input devices' tool exits at once
	 * and qemu waits on them for ever. Said now rather than at the boot
	 * limit. */
	snprintf(path, sizeof path, "%s/bin/cf_vhost_user_input", m->cvd);
	if (file_holds(path, "Migrated executable"))
		return "this Cuttlefish build's host tools run only inside cuttlefish-base's own "
		       "installation, which hull does not use: `hull cuttlefish fetch` (or `fetch arm64`) "
		       "gives a build whose host package runs alone";
	if ((kind = guest_kernel(m->cvd)) < 0)
		return "the Cuttlefish directory's boot.img holds neither an x86 nor an arm64 kernel";
	m->arm64 = kind == 1;
#if !defined(__aarch64__)
	/* An arm64 phone on this host: emulated whole, by the package's
	 * qemu-system-aarch64 under TCG, measured 2026-12-04. */
	if (m->arm64) {
		snprintf(path, sizeof path, "%s/bin/x86_64-linux-gnu/qemu/qemu-system-aarch64", m->cvd);
		if (access(path, X_OK) != 0)
			return "the Cuttlefish host package has no qemu-system-aarch64 for its arm64 phone";
	}
#endif
	snprintf(path, sizeof path, "%s/bin/x86_64-linux-gnu/qemu/%s", m->cvd, cvd_qemu(m));
	if (access(path, X_OK) != 0)
		return "the Cuttlefish directory has no bin/launch_cvd, bin/stop_cvd, bin/adb and its "
		       "qemu: `hull cuttlefish fetch` downloads one, or unpack cvd-host_package.tar.gz "
		       "into it";
	snprintf(m->adb_bin, sizeof m->adb_bin, "%s/bin/adb", m->cvd);
	m->cuttlefish = 1;
#if defined(__aarch64__)
	m->foreign    = !m->arm64;
#else
	m->foreign    = m->arm64;
#endif
	m->tcg        = access("/dev/kvm", R_OK | W_OK) != 0 || m->foreign;
	m->movbe      = !m->tcg && !has_movbe();
	return NULL;
}

/* `phone:SERIAL`, a phone by the name adb has for it, as `adb devices`
 * lists it: a USB one's serial number, or ADDRESS:PORT for one reached
 * over the network, a lab's by its tunnel among them. The adb is the
 * user's own, the first on PATH, which is the one whose server runs: one
 * of another version would end that server and start its own. */
static const char *read_device(hull_machine *m, const char *source)
{
	const char *serial = source + 6;
	const char *path = getenv("PATH");

	if (serial[0] == '\0' || serial[0] == '-' || strlen(serial) >= sizeof m->serial)
		return "a phone's source is phone:SERIAL, its name as `adb devices` lists it";
	for (const char *c = serial; *c != '\0'; c++)
		if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') ||
		      strchr("._-:[]%() ", *c) != NULL))
			return "a phone's source is phone:SERIAL, its name as `adb devices` lists it";
	snprintf(m->serial, sizeof m->serial, "%s", serial);
	m->device = 1;
	m->boot_limit = BOOT_LIMIT;
	for (const char *at = path != NULL ? path : ""; *at != '\0';) {
		size_t length = strcspn(at, ":");

		snprintf(m->adb_bin, sizeof m->adb_bin, "%.*s/adb", (int)length, at);
		if (at[0] == '/' && access(m->adb_bin, X_OK) == 0)
			return NULL;
		at += length + (at[length] == ':');
	}
	if (find_sdk(m, "platform-tools") == 0) {
		snprintf(m->adb_bin, sizeof m->adb_bin, "%s/platform-tools/adb", m->sdk);
		if (access(m->adb_bin, X_OK) == 0)
			return NULL;
	}
	return "no adb to reach a phone by: Debian's adb package, or `hull android fetch`";
}

/* A program hull runs in a phone, NAME beside hull; free() it. NULL where
 * it was not built or hull's own path cannot be read. */
static char *phone_program(const char *name)
{
	char    self[PATH_MAX];
	ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1u);
	char   *slash;
	char   *path = NULL;

	if (n <= 0 || (size_t)n >= sizeof self - 1u)
		return NULL;
	self[n] = '\0';
	if ((slash = strrchr(self, '/')) == NULL)
		return NULL;
	*slash = '\0';
	if (asprintf(&path, "%s/%s", self, name) < 0)
		return NULL;
	if (access(path, R_OK) != 0) {
		free(path);
		return NULL;
	}
	return path;
}

/* What a phone is to hear, before one is booted for it: a WAV file the
 * player in the phone reads, agent/phone_mic.java, which refuses the same;
 * and that player, beside hull where it was built. */
static const char *read_heard(hull_machine *m)
{
	const char *why = hull_media_heard(m->heard);

	if (why != NULL)
		return why;
	if ((m->mic_dex = phone_program("hull-phone-mic.dex")) == NULL)
		return "(microphone FILE) is played in the phone by hull-phone-mic.dex, and there is none "
		       "beside hull: `make` builds it where javac and an Android SDK's build-tools are";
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
	why = strncmp(source, "cuttlefish:", 11u) == 0 ? read_cuttlefish(m, doc, source) :
	      strncmp(source, "phone:", 6u) == 0 ? read_device(m, source) : read_source(m, source);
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
	 * -- so auto is the host's GPU for a phone whose run has an X display,
	 * a window on it or not, on a host with a render node open to the
	 * user, else software; and host without a display is refused below. */
	int gpu_host = 0;

	m->gpu = "auto";
	{
		hull_sexpr_form tuning;
		hull_sexpr_form section;

		if (hull_access_find(doc, machine, "tuning", &tuning) &&
		    hull_access_find(doc, &tuning, "mobile", &section)) {
			char *gpu = hull_access_value(doc, &section, "gpu");
			char *accel = hull_access_value(doc, &section, "accel");

			char *state = hull_access_value(doc, &section, "state");
			char *width = hull_access_value(doc, &section, "width");
			char *height = hull_access_value(doc, &section, "height");
			char *density = hull_access_value(doc, &section, "density");

			m->width = width != NULL ? strtoul(width, NULL, 10) : 0u;
			m->height = height != NULL ? strtoul(height, NULL, 10) : 0u;
			m->density = density != NULL ? strtoul(density, NULL, 10) : 0u;
			free(width);
			free(height);
			free(density);

			if (state != NULL)
				m->state = hull_access_path(doc, state);
			free(state);
			{
				char           *played = hull_access_value(doc, &section, "speaker");
				char           *heard = hull_access_value(doc, &section, "microphone");
				char           *start = hull_access_value(doc, &section, "start");
				char           *seen = hull_access_value(doc, &section, "camera");
				hull_sexpr_form fold;

				m->warm = start != NULL && strcmp(start, "warm") == 0;
				free(start);
				if (played != NULL)
					m->speaker = hull_access_path(doc, played);
				free(played);
				m->tone = heard != NULL && strcmp(heard, "tone") == 0;
				/* Not one of its two words, it is a file: the plan's form
				 * keeps no quotes, and the spec refuses either word in them. */
				if (heard != NULL && !m->tone && strcmp(heard, "silence") != 0)
					m->heard = hull_access_path(doc, heard);
				free(heard);
				if (seen != NULL)
					m->camera = hull_access_path(doc, seen);
				free(seen);
				if (hull_access_find(doc, &section, "fold", &fold)) {
					char *w = hull_access_value(doc, &fold, "width");
					char *h = hull_access_value(doc, &fold, "height");

					m->fold_width = w != NULL ? strtoul(w, NULL, 10) : 0u;
					m->fold_height = h != NULL ? strtoul(h, NULL, 10) : 0u;
					free(w);
					free(h);
				}
			}
			if (gpu != NULL && strcmp(gpu, "host") == 0)
				m->gpu = "host";
			else if (gpu != NULL && strcmp(gpu, "software") == 0)
				m->gpu = "swiftshader_indirect";
			free(gpu);
			/* KVM where /dev/kvm is open to the user, MOVBE emulated
			 * where the host lacks it; (accel tcg) for qemu's own CPU,
			 * max less AVX, MOVBE among what it keeps (tcg.h). A build
			 * compiled for more than silvermont -- x86-64-v3 -- wants
			 * a host with AVX2 either way. */
			if (accel != NULL && strcmp(accel, "tcg") == 0) {
				m->tcg   = 1;
				m->movbe = 0;
			} else if (accel != NULL && strcmp(accel, "kvm") == 0 && m->foreign) {
				free(accel);
				return "(accel kvm): this phone's arch is not the host's, so it runs emulated";
			} else if (accel != NULL && strcmp(accel, "kvm") == 0 && m->tcg) {
				free(accel);
				return "(accel kvm) needs /dev/kvm open to the user, and it is not";
			}
			free(accel);
		}
	}
	if (m->heard != NULL) {
		const char *why = read_heard(m);

		if (why != NULL)
			return why;
	}
	if (m->camera != NULL && access(m->camera, R_OK) != 0)
		return "(camera FILE): there is no such image or video, or it cannot be read";
	/* Android's own boot, plus launch_cvd's 17 GB disk assembly; under TCG
	 * 13 minutes were measured, so an hour is the ceiling there. */
	if (!m->device)
		m->boot_limit = m->tcg ? 3600 : BOOT_LIMIT;
	gpu_host = strcmp(m->gpu, "host") == 0;
	if (m->direct && m->state == NULL && !m->device)
		return "a phone whose data is kept, (mutable direct), keeps it in a directory: "
		       "(tuning (mobile (state \"./phone\")))";
	if (m->warm && m->direct)
		return "(start warm) begins every run from one saved state, and (mutable direct) keeps "
		       "each run's own: one or the other";
	if ((m->width != 0u) != (m->height != 0u))
		return "a phone's screen is (width W) and (height H) together";
	if (m->width > 7680u || m->height > 7680u || (m->width != 0u && (m->width < 240u || m->height < 240u)) ||
	    m->density > 1000u || (m->density != 0u && m->density < 100u))
		return "a phone's screen is 240 to 7680 pixels a side, at 100 to 1000 dots per inch";
	if (m->fold_width != 0u) {
		if (m->width == 0u)
			return "a folding phone gives both its screens: (width W) and (height H) the inner "
			       "one's, and (fold (width W) (height H)) the outer one's";
		if (m->fold_width < 240u || m->fold_height < 240u || m->fold_width > 7680u ||
		    m->fold_height > 7680u)
			return "a folded phone's screen is 240 to 7680 pixels a side";
	}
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
		} else if (hull_sexpr_first(doc, &top) && hull_access_find(doc, &top, "screen", &screen)) {
			/* No window, but the run's X display: the host GPU renders
			 * through it, drawing nothing on it, and the frame goes to
			 * hull-gui as before -- where with no display at all the
			 * emulator finds no EGL display and a phone in hull-gui was
			 * drawn by SwiftShader on the CPU (measured 2026-12-08: an
			 * RTX 3060 by OpenGL ES 3.1, booted in 57 s against 71-95). */
			m->gl_display = hull_access_value(doc, &screen, "display");
			if (m->gl_display != NULL)
				m->xauthority = hull_access_value(doc, &screen, "xauthority");
		}
		free(display);
	}
	if (m->device) {
		/* Its GPU is its own. */
	} else if (m->cuttlefish) {
		/* launch_cvd's --gpu_mode: its own auto, which finds gfxstream or
		 * a guest's SwiftShader; (gpu host) the plan refuses here. */
		char *network = hull_access_value(doc, machine, "network");

		char *display = hull_access_value(doc, machine, "display");

		m->gpu = strcmp(m->gpu, "swiftshader_indirect") == 0 ? "guest_swiftshader" : "auto";
		m->nat = network == NULL || strcmp(network, "nat") == 0;
		m->vnc = display != NULL && strcmp(display, "vnc") == 0;
		free(network);
		free(display);
	} else if (strcmp(m->gpu, "auto") == 0)
		m->gpu = (m->display != NULL || m->gl_display != NULL) &&
		         access("/dev/dri/renderD128", R_OK | W_OK) == 0 ?
		         "host" : "swiftshader_indirect";
	else if (gpu_host && m->display == NULL && m->gl_display == NULL)
		return "(gpu host) renders through an X display, and this run has none: run it where "
		       "DISPLAY is set, or (gpu software) renders on the CPU";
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
	/* (bluetooth (air NAME)) and (wifi (air NAME)): hull's controller and
	 * medium in place of netsimd's, on the airs of the boards and the vms. */
	if (hull_access_find(doc, machine, "bluetooth", &entry) &&
	    (m->ble_air = hull_access_value(doc, &entry, "air")) == NULL)
		return "out of memory";
	if (hull_access_find(doc, machine, "wifi", &entry)) {
		char *radios = hull_access_value(doc, &entry, "radios");

		if ((m->wifi_air = hull_access_value(doc, &entry, "air")) == NULL) {
			free(radios);
			return "out of memory";
		}
		if (radios != NULL && strcmp(radios, "1") != 0) {
			free(radios);
			return "a phone has one Wi-Fi radio: (radios 1), or nothing said";
		}
		free(radios);
	}
	if (!m->device && !m->cuttlefish) {
		char *network = hull_access_value(doc, machine, "network");

		m->cut_off = network != NULL && strcmp(network, "none") == 0;
		free(network);
	}
	if (m->ble_air != NULL || m->wifi_air != NULL) {
		if ((m->ble_air != NULL && (strlen(m->ble_air) > 60u || strchr(m->ble_air, '/') != NULL)) ||
		    (m->wifi_air != NULL && (strlen(m->wifi_air) > 60u || strchr(m->wifi_air, '/') != NULL)))
			return "an air's name is at most 60 characters and has no /";
		if (m->address[0] == '\0')
			return "the plan gives the phone no address, which its radios' are made from";
		if (m->warm)
			return "(start warm) begins a phone whose radios are up already, on a medium that is not this "
			       "run's: (bluetooth (air NAME)) and (wifi (air NAME)) want it cold";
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
			    strpbrk(key, ".-") == NULL &&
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

/* What assemble_cvd asks of the cuttlefish-base package it expects at
 * /usr/lib/cuttlefish-common, which a user cannot install: the VM manager
 * and vsock it has. Exit status the count asked for and missing, the
 * names with no argument -- as the package's own answers. */
static const char capability_script[] = "#!/bin/sh\n"
                                        "# hull's answer for Cuttlefish's capability_query (project.md section 5.4)\n"
                                        "caps=\"capability_check qemu_cli vsock\"\n"
                                        "if [ $# -eq 0 ]; then\n"
                                        "\tfor c in $caps; do echo \"$c\"; done\n"
                                        "\texit 0\n"
                                        "fi\n"
                                        "missing=0\n"
                                        "for q in \"$@\"; do\n"
                                        "\tcase \" $caps \" in\n"
                                        "\t*\" $q \"*) ;;\n"
                                        "\t*) missing=$((missing + 1)) ;;\n"
                                        "\tesac\n"
                                        "done\n"
                                        "exit \"$missing\"\n";

/* qemu as launch_cvd runs it, given what this host needs: TCG under
 * (accel tcg) or without /dev/kvm, its CPU HULL_TCG_X86_CPU, qemu's max
 * less AVX (tcg.h: with all of max, Qt's AVX2 blending faulted in every
 * app start, measured 2026-12-03) -- MOVBE, which Cuttlefish's silvermont
 * builds need, among what it keeps; under KVM the host's CPU, told it has
 * MOVBE where KVM emulates it (-cpu host,+movbe; qemu checks the feature
 * against the host's, x-force-features overrides); its VNC -- launch_cvd's
 * 127.0.0.1:544, inside the phone's namespace -- moved to a socket in the
 * machine's directory under (display vnc), and the mobile tap swapped for
 * passt's socket under (network nat). The phone's way out is its cellular
 * data, the modem's call on that tap: its ethernet is a restricted network
 * Android's default request does not take, and its Wi-Fi's access point is
 * OpenWrt under crosvm alone, measured 2026-12-01. Bound over the
 * package's qemu in the machine's mount namespace, the real one beside. */
static void wrapper_script(const hull_machine *m, char *out, size_t cap)
{
	size_t at = 0u;

	at += (size_t)snprintf(out + at, cap - at,
	                       "#!/bin/sh\n"
	                       "# qemu for launch_cvd, by hull's cuttlefish engine (project.md 5.4)\n"
	                       "n=$#\nprev=\n"
	                       "while [ \"$n\" -gt 0 ]; do\n"
	                       "\ta=$1\n\tshift\n\tn=$((n - 1))\n\tb=$a\n"
	                       "\tcase \"$prev\" in\n");
	if (m->tcg)
		at += (size_t)snprintf(out + at, cap - at,
		                       "\t-accel) [ \"$a\" = kvm ] && b=tcg,thread=multi,tb-size=1024 ;;\n"
		                       "\t-cpu) [ \"$a\" = host ] && b=" HULL_TCG_X86_CPU " ;;\n");
	if (m->movbe)
		at += (size_t)snprintf(out + at, cap - at,
		                       "\t-cpu) [ \"$a\" = host ] && b=host,+movbe,x-force-features=on ;;\n");
	if (m->vnc)
		at += (size_t)snprintf(out + at, cap - at, "\t-vnc) b=unix:%s/vnc.sock ;;\n", m->dir);
	if (m->nat)
		at += (size_t)snprintf(out + at, cap - at,
		                       "\t-netdev)\n"
		                       "\t\tcase \"$a\" in\n"
		                       "\t\ttap,id=*,ifname=cvd-mtap-*)\n"
		                       "\t\t\tid=${a#tap,id=}\n\t\t\tid=${id%%%%,*}\n"
		                       "\t\t\tb=\"stream,id=$id,server=off,addr.type=unix,"
		                       "addr.path=%s/passt.sock\" ;;\n"
		                       "\t\tesac ;;\n",
		                       m->dir);
	snprintf(out + at, cap - at,
	         "\tesac\n\tset -- \"$@\" \"$b\"\n\tprev=$a\n"
	         "done\n"
	         "export LD_LIBRARY_PATH='%s/bin/x86_64-linux-gnu/qemu'\n"
	         "exec '%s/qemu-real' \"$@\"\n",
	         m->cvd, m->dir);
}

static int place_waiter(const hull_machine *m);

/* /etc/group as the machine sees it: the host's, and cvdnetwork -- the
 * group cuttlefish-base makes, which launch_cvd gives its files to -- the
 * user's own group. */
static const char *write_group(const hull_machine *m)
{
	char    path[4400];
	char    line[1024];
	FILE   *in = fopen("/etc/group", "re");
	FILE   *out;
	int     has = 0;

	snprintf(path, sizeof path, "%s/group", m->dir);
	if ((out = fopen(path, "we")) == NULL) {
		if (in != NULL)
			fclose(in);
		return "the machine's /etc/group cannot be written";
	}
	while (in != NULL && fgets(line, sizeof line, in) != NULL) {
		if (strncmp(line, "cvdnetwork:", 11u) == 0)
			has = 1;
		fputs(line, out);
	}
	if (in != NULL)
		fclose(in);
	if (!has)
		fprintf(out, "cvdnetwork:x:%ld:\n", (long)getgid());
	return fclose(out) == 0 ? NULL : "the machine's /etc/group cannot be written";
}

/* The cache directory a Cuttlefish machine's lives in: on disk, as
 * launch_cvd assembles a 17 GB disk for qemu in its working tree on every
 * launch, measured 2026-12-01 -- too large for the runtime directory's
 * memory. Made; NULL, or why not. */
static const char *cache_dir(char *out, size_t cap)
{
	const char *cache = getenv("XDG_CACHE_HOME");
	const char *home = getenv("HOME");
	char        parent[4000];

	if (cache != NULL && cache[0] == '/')
		snprintf(parent, sizeof parent, "%s", cache);
	else if (home != NULL && home[0] == '/')
		snprintf(parent, sizeof parent, "%s/.cache", home);
	else
		return "neither XDG_CACHE_HOME nor HOME names a place for the phone's disks";
	snprintf(out, cap, "%s/hull", parent);
	if ((mkdir(parent, 0700) != 0 && errno != EEXIST) || (mkdir(out, 0700) != 0 && errno != EEXIST))
		return "the cache directory for the phone's disks cannot be made";
	return NULL;
}

/* A Cuttlefish machine's directory, cvd-PID-N in the cache: home/ the
 * device's working tree (or the state), tmp/, the overlay for
 * /usr/lib/cuttlefish-common, /etc/group, and qemu's wrapper. */
static const char *make_cuttlefish_dir(hull_machine *m)
{
	static unsigned counter;
	char            parent[4000];
	char            path[4400];
	char            text[8192];
	const char     *why = cache_dir(parent, sizeof parent);

	if (why != NULL)
		return why;
	unsigned        number = __atomic_add_fetch(&counter, 1u, __ATOMIC_RELAXED);

	snprintf(m->dir, sizeof m->dir, "%s/cvd-%ld-%u", parent, (long)getpid(), number);
	if (!plain_path(m->dir) || strlen(m->dir) > 80u) {
		m->dir[0] = '\0';
		return "the cache directory's path is too long for the phone's sockets, or holds ' , : "
		       "\\ \" $ `";
	}
	if (mkdir(m->dir, 0700) != 0) {
		m->dir[0] = '\0';
		return "the machine's directory cannot be made";
	}
	/* The user's own group, not one a set-group-ID parent hands down: the
	 * phone's user namespace maps the user's group alone, and overlayfs
	 * there refuses an upper directory whose files would be another's,
	 * EACCES -- measured 2026-12-01 under a directory of group users. */
	if (chown(m->dir, (uid_t)-1, getgid()) != 0 || chmod(m->dir, 0700) != 0)
		return "the machine's directory cannot be given the user's own group";
	static const char *const subdirs[] = { "home", "tmp", "ovl", "ovl/upper",
	                                       "ovl/upper/cuttlefish-common",
	                                       "ovl/upper/cuttlefish-common/bin", "ovl/work" };
	for (unsigned i = 0u; i < sizeof subdirs / sizeof subdirs[0]; i++) {
		snprintf(path, sizeof path, "%s/%s", m->dir, subdirs[i]);
		if (mkdir(path, 0700) != 0)
			return "the machine's directory cannot be made";
	}
	/* launch_cvd's TMPDIR, short: its sockets are made there, as deep as
	 * cf_avd_UID/cvd-N/internal/confui_sign.sock, and a socket's path is
	 * 108 bytes at most -- a machine directory under a build tree passed
	 * it, measured 2026-12-01. Only sockets and small files are there. */
	snprintf(m->tmp, sizeof m->tmp, "/tmp/hull-cvd-%ld-%u", (long)getpid(), number);
	if (mkdir(m->tmp, 0700) != 0) {
		m->tmp[0] = '\0';
		return "the phone's directory in /tmp cannot be made";
	}
	snprintf(m->home, sizeof m->home, "%s/home", m->dir);
	if (m->direct) {
		struct stat st;

		if (mkdir(m->state, 0700) != 0 && errno != EEXIST)
			return "the phone's state directory cannot be made";
		if (stat(m->state, &st) != 0 || !S_ISDIR(st.st_mode))
			return "the phone's state is not a directory";
		if (!plain_path(m->state) || strlen(m->state) >= sizeof m->home)
			return "the phone's state directory's path holds ' , : \\ \" $ `";
		snprintf(m->home, sizeof m->home, "%s", m->state);
	}
	snprintf(path, sizeof path, "%s/ovl/upper/cuttlefish-common/bin/capability_query.py", m->dir);
	if (write_file(path, capability_script) != 0 || chmod(path, 0700) != 0)
		return "the machine's capability_query cannot be written";
	if ((why = write_group(m)) != NULL)
		return why;
	wrapper_script(m, text, sizeof text);
	snprintf(path, sizeof path, "%s/qemu-wrap", m->dir);
	if (write_file(path, text) != 0 || chmod(path, 0700) != 0)
		return "the machine's qemu wrapper cannot be written";
	snprintf(path, sizeof path, "%s/qemu-real", m->dir);
	if (write_file(path, "") != 0)
		return "the machine's qemu wrapper cannot be written";
	if (place_waiter(m) != 0)
		return "hull's own program cannot be placed beside the phone as cvd";
	return NULL;
}

/* The emulator's one display: a folding phone's is as wide and as tall as
 * the larger of its two screens, each shown as a part of it, a Galaxy Z
 * Fold's outer one being the taller and its inner one the wider. */
static unsigned long display_width(const hull_machine *m)
{
	unsigned long width = m->width != 0u ? m->width : 1080u;

	return m->fold_width > width ? m->fold_width : width;
}

static unsigned long display_height(const hull_machine *m)
{
	unsigned long height = m->height != 0u ? m->height : 2400u;

	return m->fold_height > height ? m->fold_height : height;
}

/* A folding phone's screen, shut or open, as `wm size` takes it: "reset"
 * where it is the whole display. Left beside the frame's link too, for
 * hull-gui, whose frame is the whole display's still. */
static void show_screen(const hull_machine *m, int shut, char *size, size_t cap)
{
	char beside[4400];
	int  whole = !shut && display_width(m) == m->width && display_height(m) == m->height;

	if (whole)
		snprintf(size, cap, "reset");
	else
		snprintf(size, cap, "%lux%lu", shut ? m->fold_width : m->width,
		         shut ? m->fold_height : m->height);
	if (m->screen_link[0] == '\0')
		return;
	snprintf(beside, sizeof beside, "%s.size", m->screen_link);
	if (whole)
		unlink(beside);
	else
		(void)!write_file(beside, size);
}

/* The device's config.ini: what it is, as the emulator reads it. */
static void write_config(const hull_machine *m, char *text, size_t cap)
{
	/* A phone's shape: a 1080x2400 screen at 420 dpi where (width ...)
	 * (height ...) (density ...) give none, its sensors and radios, as
	 * an emulator's default phone has them; 4 GiB and 4 cores where
	 * (memory ...) (cpus ...) give none, as a current phone has -- at 2
	 * and 2, Android 16's low-memory killer reaped cached apps under
	 * Chrome and its cold start took 2.97 s, against 1.84 s (2026-12-06). */
	snprintf(text, cap,
	         "abi.type=%s\nhw.cpu.arch=%s\nimage.sysdir.1=%s\ntag.id=%s\n"
	         "hw.lcd.width=%lu\nhw.lcd.height=%lu\nhw.lcd.density=%lu\n"
	         "hw.ramSize=%lu\nhw.cpu.ncore=%lu\nhw.keyboard=yes\nhw.mainKeys=no\n"
	         "hw.gpu.enabled=yes\nhw.gpu.mode=%s\n"
	         "disk.dataPartition.size=4G\nPlayStore.enabled=false\n"
	         "hw.accelerometer=yes\nhw.gyroscope=yes\nhw.sensors.orientation=yes\n"
	         "hw.sensors.proximity=yes\nhw.sensors.light=yes\nhw.sensors.magnetic_field=yes\n"
	         "hw.gps=yes\nhw.battery=yes\nhw.camera.back=emulated\nhw.camera.front=emulated\n"
	         "%s",
	         m->abi, m->abi, m->image, m->tag,
	         display_width(m), display_height(m),
	         m->density != 0u ? m->density : 420u,
	         m->memory_mib != 0u ? m->memory_mib : 4096u, m->cpus != 0u ? m->cpus : 4u, m->gpu,
	         m->warm ? "" : "fastboot.forceColdBoot=yes\n");
	if (m->fold_width != 0u) {
		size_t at = strlen(text);

		/* One vertical hinge down the middle, flat as it boots; folded,
		 * its first posture, the display is the outer screen's part. The
		 * console's `fold` and `unfold` move it. */
		snprintf(text + at, cap - at,
		         "hw.sensor.hinge=yes\nhw.sensor.hinge.count=1\nhw.sensor.hinge.type=1\n"
		         "hw.sensor.hinge.sub_type=1\nhw.sensor.hinge.ranges=0-180\n"
		         "hw.sensor.hinge.defaults=180\nhw.sensor.hinge.areas=%lu-0-1-%lu\n"
		         "hw.sensor.posture_list=1,2,3\n"
		         "hw.sensor.hinge_angles_posture_definitions=0-30, 30-150, 150-180\n"
		         "hw.sensor.hinge.fold_to_displayRegion.0.1_at_posture=1\n"
		         "hw.displayRegion.0.1.xOffset=0\nhw.displayRegion.0.1.yOffset=0\n"
		         "hw.displayRegion.0.1.width=%lu\nhw.displayRegion.0.1.height=%lu\n",
		         display_width(m) / 2u, display_height(m), m->fold_width, m->fold_height);
	}
}

/* The machine's directory under the user's runtime directory: home/,
 * tmp/ and the AVD, avd/hull.ini and avd/hull.avd/config.ini. */
static const char *make_dir(hull_machine *m)
{
	const char     *runtime = getenv("XDG_RUNTIME_DIR");
	static unsigned counter;
	char            path[4400];
	char            text[8192];

	if (m->cuttlefish)
		return make_cuttlefish_dir(m);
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
	if (m->device)
		return NULL;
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
	write_config(m, text, sizeof text);
	snprintf(path, sizeof path, "%s/config.ini", avd);
	if (write_file(path, text) != 0)
		return "the machine's device cannot be written";
	return NULL;
}

static int remove_one(const char *path, const struct stat *st, int kind, struct FTW *at)
{
	(void)st;
	(void)at;
	/* overlayfs leaves its workdir's work/ unreadable to its owner; it is
	 * empty once unmounted. */
	if (kind == FTW_DNR) {
		chmod(path, 0700);
		rmdir(path);
		return 0;
	}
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

	if (m->cuttlefish && strncmp(m->tmp, "/tmp/hull-cvd-", 14u) == 0 && strstr(m->tmp, "/..") == NULL) {
		nftw(m->tmp, remove_one, 16, FTW_DEPTH | FTW_PHYS);
		m->tmp[0] = '\0';
	}
	if (m->dir[0] == '\0')
		return;
	if (m->cuttlefish) {
		char parent[4100];

		if (cache_dir(parent, sizeof parent) == NULL) {
			snprintf(mine, sizeof mine, "%s/cvd-", parent);
			if (strncmp(m->dir, mine, strlen(mine)) == 0 && strstr(m->dir, "/..") == NULL)
				nftw(m->dir, remove_one, 16, FTW_DEPTH | FTW_PHYS);
		}
		m->dir[0] = '\0';
		return;
	}
	if (runtime == NULL || runtime[0] != '/')
		return;
	snprintf(mine, sizeof mine, "%s/hull/android-", runtime);
	if (strncmp(m->dir, mine, strlen(mine)) == 0 && strstr(m->dir, "/..") == NULL)
		nftw(m->dir, remove_one, 16, FTW_DEPTH | FTW_PHYS);
	m->dir[0] = '\0';
}

/* Whether the camera's file is a video, by its name: the emulator plays
 * one as videofile:, and shows anything else as an image, imagefile:. */
static int camera_is_video(const char *path)
{
	static const char *const video[] = { ".mp4", ".webm", ".mkv", ".mov", ".avi", ".3gp" };
	size_t                   length = strlen(path);

	for (size_t i = 0u; i < sizeof video / sizeof video[0]; i++) {
		size_t end = strlen(video[i]);

		if (length > end && strcasecmp(path + length - end, video[i]) == 0)
			return 1;
	}
	return 0;
}

/* A port nobody listens on, or a pair, claimed for as long as `*claim` is
 * open: -1 where there is none. An emulator or an adb server binds its own
 * seconds after it is told which, and another phone's start looks meanwhile:
 * two begun together were given one console, and both addresses reached the one
 * phone that got it. The claim is a socket of an abstract name, so of every
 * user's hull on the host, and gone with who holds it. */
static int free_port(int from, int to, int step, int pair, int *claim)
{
	*claim = -1;
	for (int port = from; port <= to; port += step) {
		struct sockaddr_un name = { .sun_family = AF_UNIX };
		int                length = snprintf(name.sun_path + 1, sizeof name.sun_path - 1u, "hull-port-%d", port);
		int                held = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
		int                ok = held >= 0 &&
		                        bind(held, (struct sockaddr *)&name, (socklen_t)(offsetof(struct sockaddr_un, sun_path) +
		                                                                         1u + (size_t)length)) == 0;

		for (int k = 0; k <= pair && ok; k++) {
			int                fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
			struct sockaddr_in at = { .sin_family = AF_INET,
			                          .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
			                          .sin_port = htons((uint16_t)(port + k)) };

			ok = fd >= 0 && bind(fd, (struct sockaddr *)&at, sizeof at) == 0;
			if (fd >= 0)
				close(fd);
		}
		if (ok) {
			*claim = held;
			return port;
		}
		if (held >= 0)
			close(held);
	}
	return -1;
}

/* The environment the emulator and adb run in: the machine's own HOME,
 * TMPDIR, AVD home and adb server, the SDK's; DISPLAY for a window. */
static void child_env(const hull_machine *m, char **envp, char store[9][4400])
{
	const char *path = getenv("PATH");
	unsigned    n = 0u;

	if (m->device) {
		/* The user's own: the key the phone knows is in their HOME, and
		 * the server that holds it where theirs is. */
		static const char *const names[] = { "HOME", "PATH", "TMPDIR", "ADB_VENDOR_KEYS",
			"ADB_SERVER_SOCKET", "ANDROID_ADB_SERVER_ADDRESS", "ANDROID_ADB_SERVER_PORT",
			"ADB_MDNS_OPENSCREEN" };

		for (unsigned i = 0u; i < sizeof names / sizeof names[0]; i++) {
			const char *value = getenv(names[i]);

			if (value == NULL)
				continue;
			snprintf(store[n], sizeof store[n], "%s=%s", names[i], value);
			envp[n] = store[n];
			n++;
		}
		envp[n] = NULL;
		return;
	}
	snprintf(store[0], sizeof store[0], "HOME=%s/home", m->dir);
	snprintf(store[1], sizeof store[1], "TMPDIR=%s/tmp", m->dir);
	snprintf(store[2], sizeof store[2], "ANDROID_AVD_HOME=%s/avd",
	         m->kept[0] != '\0' ? m->kept : m->dir);
	snprintf(store[3], sizeof store[3], "ANDROID_SDK_ROOT=%s", m->sdk);
	snprintf(store[4], sizeof store[4], "ANDROID_ADB_SERVER_PORT=%d", m->server_port);
	snprintf(store[5], sizeof store[5], "PATH=%s", path != NULL ? path : "/usr/bin:/bin");
	for (; n < 6u; n++)
		envp[n] = store[n];
	/* The emulator's own temporary files, a read-only phone's writes among
	 * them, which it keeps in /tmp/android-USER whatever TMPDIR says and
	 * leaves there when it is killed. */
	snprintf(store[8], sizeof store[8], "ANDROID_TMP=%s/tmp", m->dir);
	envp[n++] = store[8];
	if (m->display != NULL || m->gl_display != NULL) {
		snprintf(store[6], sizeof store[6], "DISPLAY=%s",
		         m->display != NULL ? m->display : m->gl_display);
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
	char        env_store[9][4400];
	char       *envp[12];
	char        bin[4200];
	char        serial[SERIAL_MAX];
	const char *argv[16];
	unsigned    n = 0u;
	int         pipe_fds[2];
	pid_t       pid;
	int         status;
	size_t      at = 0u;

	snprintf(bin, sizeof bin, "%s", m->adb_bin);
	snprintf(serial, sizeof serial, "%s", m->serial);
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
#define DEVICE_DIR "/data/local/tmp"   /* the shell user's own, on every phone */

static const char *pid_name(const hull_machine *m)
{
	const char *slash = strrchr(m->dir, '/');

	return slash != NULL ? slash + 1 : m->dir;
}

/* What the command started in a real phone ended with the run, as a
 * machine's end is the end of all in it, and the file that named it
 * removed: adbd gives each command a session, so its process group is it
 * and what it left in the background, told to end and, a second later,
 * made to. Asked until the phone
 * says so, five times at most, a second apart, as one that answers an adb
 * busy elsewhere with an error would otherwise keep both. */
static void end_command(const hull_machine *m)
{
	const struct timespec apart = { 1, 0 };
	char                  line[4300];
	char                  said[64];
	const char           *args[] = { "shell", line, NULL };

	snprintf(line, sizeof line,
	         "f=%s/%s; if [ -s $f ]; then p=$(cat $f); if kill -TERM -- -$p 2>/dev/null; then "
	         "sleep 1; kill -KILL -- -$p 2>/dev/null; fi; fi; rm -f $f; [ -f $f ] || echo ended",
	         DEVICE_DIR, pid_name(m));
	for (int i = 0; i < 5; i++) {
		if (adb(m, said, sizeof said, args) == 0 && strncmp(said, "ended", 5u) == 0)
			return;
		nanosleep(&apart, NULL);
	}
	host->log(m->core, 2, "the phone did not say the command has ended in it: it may run on there, and "
	          "a file of hull's be left in /data/local/tmp");
}

static void shell_line(const hull_machine *m, char *out, size_t cap)
{
	size_t at = 0u;

	out[0] = '\0';
	/* On a real phone its shell's pid, the command's own by the exec, is
	 * left where end_command() finds it: the phone outlives the run, and
	 * adb's end here is not the command's there. */
	if (m->device)
		at += (size_t)snprintf(out, cap, "echo $$ >%s/%s && ", DEVICE_DIR, pid_name(m));
	at += (size_t)snprintf(out + at, cap - at, "cd ");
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

	/* A real phone by whether it answers, which a cable moved or a network
	 * that stalls interrupts and does not end: ten seconds. */
	if (m->device) {
		const char *const state_args[] = { "get-state", NULL };
		char              said[32] = "";

		if (adb(m, said, sizeof said, state_args) == 0 && strncmp(said, "device", 6u) == 0)
			m->silent = 0;
		else
			m->silent++;
		return m->silent >= 10;
	}
	/* No pid is no process: waitpid(-1) would reap another machine's
	 * child, and a kill of -1 reach every process of the user. */
	if (m->reaped || m->pid <= 0)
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
	char        env_store[9][4400];
	char       *envp[12];
	char        bin[4200];
	char        serial[SERIAL_MAX];
	char        line[65536];
	int         out[2];
	int         err[2];
	int         status;
	pid_t       pid;

	snprintf(bin, sizeof bin, "%s", m->adb_bin);
	snprintf(serial, sizeof serial, "%s", m->serial);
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
/* A port on the core's segment of the air `name`, its descriptor in `*fd`
 * and the phone's address there in `text`. NULL, or why not. */
static const char *air_port(hull_machine *m, const char *name, int *fd, char text[18], char *why, size_t cap)
{
	char          segment[80];
	unsigned char mac[6];

	snprintf(segment, sizeof segment, "air-%s", name);
	hull_access_segment_mac(m->address, segment, 0u, mac);
	snprintf(text, 18u, "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
	return (*fd = host->segment(m->core, segment, why, (unsigned)cap)) < 0 ? why : NULL;
}

/* What the phone's radios are behind (engine/phone_radio.c), its log
 * radio.log in the machine's directory: this program again, given a socket
 * there that the emulator will call, and a port on the core's segment
 * air-NAME for each air, one where both are on one. NULL, or why not. */
static const char *start_radio(hull_machine *m)
{
	static char        why[256];
	struct sockaddr_un at = { .sun_family = AF_UNIX };
	char               log[4300];
	char               ble_mac[18] = "00:00:00:00:00:00";
	char               wifi_mac[18] = "00:00:00:00:00:00";
	pid_t              parent = getpid();
	int                listening;
	int                ble = -1;
	int                wifi = -1;
	int                one = m->ble_air != NULL && m->wifi_air != NULL && strcmp(m->ble_air, m->wifi_air) == 0;

	if (snprintf(at.sun_path, sizeof at.sun_path, "%s/" RADIO_SOCKET, m->dir) >= (int)sizeof at.sun_path)
		return "the machine's directory is too long a path for its radios' socket: a shorter XDG_RUNTIME_DIR";
	if (host->struct_size < offsetof(hull_host_ops, segment) + sizeof host->segment || host->segment == NULL)
		return "the core has no switch for an air";
	if ((listening = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0 ||
	    bind(listening, (struct sockaddr *)&at, sizeof at) != 0 || listen(listening, 2) != 0) {
		snprintf(why, sizeof why, "a socket for the phone's radios: %s", strerror(errno));
		if (listening >= 0)
			close(listening);
		return why;
	}
	if ((m->ble_air != NULL && air_port(m, m->ble_air, &ble, ble_mac, why, sizeof why) != NULL) ||
	    (m->wifi_air != NULL && !one && air_port(m, m->wifi_air, &wifi, wifi_mac, why, sizeof why) != NULL)) {
		if (ble >= 0)
			close(ble);
		close(listening);
		return why;
	}
	snprintf(log, sizeof log, "%s/radio.log", m->dir);
	if ((m->radio = fork()) == 0) {
		int null = open("/dev/null", O_RDWR);
		int out = open(log, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0600);

		/* Clear of 3 to 5 first, any of which may be any. */
		listening = fcntl(listening, F_DUPFD, 6);
		if (ble >= 0)
			ble = fcntl(ble, F_DUPFD, 6);
		if (wifi >= 0)
			wifi = fcntl(wifi, F_DUPFD, 6);
		if (null < 0 || out < 0 || listening < 0 || dup2(null, 0) < 0 || dup2(null, 1) < 0 ||
		    dup2(out, 2) < 0 || dup2(listening, 3) < 0 || dup2(ble >= 0 ? ble : null, 4) < 0 ||
		    dup2(wifi >= 0 ? wifi : null, 5) < 0 || setsid() < 0 ||
		    prctl(PR_SET_PDEATHSIG, SIGKILL, 0L, 0L, 0L) != 0 || getppid() != parent ||
		    prctl(PR_SET_NO_NEW_PRIVS, 1L, 0L, 0L, 0L) != 0)
			_exit(126);
		close_range(6u, ~0u, 0);
		execl("/proc/self/exe", "hull", "--hull-phone-radio", "3", ble >= 0 ? "4" : "-1", ble_mac,
		      one ? "4" : wifi >= 0 ? "5" : "-1", one ? ble_mac : wifi_mac, (char *)NULL);
		_exit(127);
	}
	close(listening);
	if (ble >= 0)
		close(ble);
	if (wifi >= 0)
		close(wifi);
	if (m->radio < 0) {
		m->radio = 0;
		return "what the phone's radios are behind could not be started";
	}
	return NULL;
}

static void end_radio(hull_machine *m)
{
	if (m->radio <= 0)
		return;
	kill(m->radio, SIGKILL);
	waitpid(m->radio, NULL, 0);
	m->radio = 0;
}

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
	if (m->pid > 0)
		kill(-m->pid, SIGKILL);
}

static void end_server(hull_machine *m)
{
	char        env_store[9][4400];
	char       *envp[12];
	char        bin[4200];
	pid_t       pid;

	snprintf(bin, sizeof bin, "%s", m->adb_bin);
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

/* One connection relayed both ways until both sides have closed. A side
 * that ends its stream has it passed on as a half-close -- the other
 * side's writing shut, its reading kept -- rather than the whole
 * connection closed at once: qemu's VNC server takes a hang-up before
 * reading what came with it, so a key typed just before a client left was
 * lost (check-cuttlefish's VNC key, now and then, 2026-12-04). */
typedef struct relay {
	int from;
	int to;
} relay;

static void *copy_both(void *arg)
{
	relay        *rl = arg;
	struct pollfd fds[2] = { { rl->from, POLLIN, 0 }, { rl->to, POLLIN, 0 } };
	int           ended = 0;
	uint8_t       buffer[16384];

	while (ended < 2) {
		if (poll(fds, 2, -1) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		for (int i = 0; i < 2; i++) {
			if (fds[i].fd < 0 || !(fds[i].revents & (POLLIN | POLLHUP | POLLERR)))
				continue;
			ssize_t got = read(fds[i].fd, buffer, sizeof buffer);
			int     other = i == 0 ? rl->to : rl->from;

			if (got < 0)
				goto done;
			if (got == 0) {
				shutdown(other, SHUT_WR);
				fds[i].fd = -1;
				ended++;
				continue;
			}
			for (ssize_t at = 0; at < got;) {
				ssize_t put = send(other, buffer + at, (size_t)(got - at), MSG_NOSIGNAL);

				if (put <= 0)
					goto done;
				at += put;
			}
		}
	}
done:
	close(rl->from);
	close(rl->to);
	free(rl);
	return NULL;
}

/* A connection to port `i`'s forward made anew, or -1: adb forgets a
 * phone's forwards when its link is lost, as it is where the phone's CPU
 * has slept or its adbd was started again. */
static int forward_again(hull_machine *m, unsigned i, const struct sockaddr_in *at)
{
	char              local[32];
	char              guest[32];
	char              line[120];
	const char *const args[] = { "forward", local, guest, NULL };
	int               phone;

	if ((int)i == m->door)
		return -1;
	snprintf(local, sizeof local, "tcp:%u", m->local[i]);
	snprintf(guest, sizeof guest, "tcp:%u", m->port_guest[i]);
	snprintf(line, sizeof line, "port %u: adb had lost its forward into the phone, made again", m->port_host[i]);
	if (adb(m, NULL, 0u, args) != 0)
		return -1;
	host->log(m->core, 2, line);
	if ((phone = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0)
		return -1;
	if (connect(phone, (const struct sockaddr *)at, sizeof *at) != 0) {
		close(phone);
		return -1;
	}
	return phone;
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
			if (phone >= 0 && connect(phone, (struct sockaddr *)&at, sizeof at) != 0) {
				close(phone);
				phone = forward_again(m, i, &at);
			}
			if (phone < 0 || (rl = malloc(sizeof *rl)) == NULL) {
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
		/* adb's door: no forward, the phone's own adb endpoint here --
		 * the emulator's port beside its console, which takes more than
		 * one adb server, or Cuttlefish's relay into its namespace. */
		if ((int)i == m->door)
			m->local[i] = m->cuttlefish ? (unsigned)m->relay_port : (unsigned)m->console_port + 1u;
		else if (adb(m, said, sizeof said, args) != 0 ||
		         (m->local[i] = (unsigned)strtoul(said, NULL, 10)) == 0u)
			return "adb could not forward a port into the phone";
		if (inet_pton(AF_INET, m->address, &at.sin_addr) != 1)
			return "the machine's address is not IPv4";
		m->listener[i] = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
		if (m->listener[i] < 0)
			return "a socket for a port could not be made";
		setsockopt(m->listener[i], SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
		if (bind(m->listener[i], (struct sockaddr *)&at, sizeof at) != 0 ||
		    listen(m->listener[i], 16) != 0) {
			/* The door is a convenience: a phone whose 5555 is taken
			 * still runs, saying so. */
			if ((int)i == m->door) {
				close(m->listener[i]);
				m->listener[i] = -1;
				snprintf(why, sizeof why, "adb's door, port 5555 at %s, is taken: the phone runs "
				         "without it", m->address);
				host->log(m->core, 2, why);
				continue;
			}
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

#define MIC_DEX  "/data/local/tmp/hull-phone-mic.dex"
#define MIC_FILE "/data/local/tmp/hull-phone-mic.wav"
#define MIC_LIMIT 300 /* seconds for Android to take the microphone's policy */

/* (microphone FILE): the file and its player pushed into the phone and
 * started there, its adb kept as the machine's child for as long as the
 * phone runs. Not the emulator's sound card: its virtio one loses what the
 * host is late with, and Android's side of it gives up for good at 100 ms
 * without a period (measured 2026-12-30: 1.4 s of 5 heard). 0 once an app
 * would hear it, -1 where none would. */
static int start_microphone(hull_machine *m)
{
	const char *const dex_args[] = { "push", m->mic_dex, MIC_DEX, NULL };
	const char *const wav_args[] = { "push", m->heard, MIC_FILE, NULL };
	const char *const rm_args[] = { "shell", "rm", "-f", MIC_DEX, MIC_FILE, NULL };
	char              env_store[9][4400];
	char             *envp[12];
	char              line[5000];
	char              said[300];
	size_t            at = 0u;
	int               out[2];
	int               ready = 0;
	pid_t             pid;
	pid_t             parent = getpid();

	if (adb(m, NULL, 0u, dex_args) != 0 || adb(m, NULL, 0u, wav_args) != 0) {
		host->log(m->core, 3, "what the phone is to hear could not be copied into it");
		return -1;
	}
	child_env(m, envp, env_store);
	if (pipe2(out, O_CLOEXEC) != 0)
		return -1;
	if ((pid = fork()) == 0) {
		int         null = open("/dev/null", O_RDWR);
		/* Android 10 gives the shell no say in where sound goes
		 * (MODIFY_AUDIO_ROUTING), which root has. */
		char *const argv[] = { "adb", "-s", m->serial, "shell", "-T",
			"CLASSPATH=" MIC_DEX " exec $([ $(getprop ro.build.version.sdk) -lt 30 ] && echo su 0) "
			"app_process / phone_mic " MIC_FILE, NULL };

		if (getppid() != parent)
			_exit(126);
		dup2(null, 0);
		dup2(out[1], 1);
		dup2(null, 2);
		execve(m->adb_bin, argv, envp);
		_exit(127);
	}
	close(out[1]);
	if (pid < 0) {
		close(out[0]);
		return -1;
	}
	for (int waited = 0; waited < MIC_LIMIT && !ready;) {
		struct pollfd in = { out[0], POLLIN, 0 };
		int           stopping;
		ssize_t       got;

		pthread_mutex_lock(&m->lock);
		stopping = m->stopping;
		pthread_mutex_unlock(&m->lock);
		if (stopping || emulator_gone(m))
			break;
		if (poll(&in, 1u, 1000) <= 0) {
			waited++;
			continue;
		}
		if (at + 1u >= sizeof said || (got = read(out[0], said + at, sizeof said - 1u - at)) <= 0)
			break;
		at += (size_t)got;
		said[at] = '\0';
		ready = strncmp(said, "ready", 5u) == 0;
	}
	close(out[0]);
	said[at] = '\0';
	said[strcspn(said, "\r\n")] = '\0';
	/* Both are open where they are needed: nothing is left in a kept phone. */
	adb(m, NULL, 0u, rm_args);
	if (!ready) {
		snprintf(line, sizeof line, "the phone does not hear %s: %s", m->heard,
		         at > 0u ? said : "its player did not start");
		host->log(m->core, 3, line);
		kill(pid, SIGKILL);
		waitpid(pid, NULL, 0);
		return -1;
	}
	m->mic = pid;
	snprintf(line, sizeof line, "an app that records in the phone hears %s", m->heard);
	host->log(m->core, 6, line);
	return 0;
}

/* Its player ended with the phone. One that ended before was Android's
 * doing, and what recorded since heard the sound card: said. */
static void end_microphone(hull_machine *m)
{
	if (m->mic == 0)
		return;
	if (waitpid(m->mic, NULL, WNOHANG) == m->mic) {
		host->log(m->core, 3, "the phone stopped hearing its (microphone FILE) before it ended");
	} else {
		kill(m->mic, SIGKILL);
		waitpid(m->mic, NULL, 0);
	}
	m->mic = 0;
}

/* The phone's network namespace, read once its first process has made
 * it: until then that process is in the core's. */
static void read_netns(hull_machine *m)
{
	char path[64];
	char mine[64] = "";
	char its[64] = "";

	/* A reaped pid may be somebody else's by now. */
	if (m->netns[0] != '\0' || m->pid <= 0 || m->reaped)
		return;
	snprintf(path, sizeof path, "/proc/%ld/ns/net", (long)m->pid);
	if (readlink("/proc/self/ns/net", mine, sizeof mine - 1u) > 0 &&
	    readlink(path, its, sizeof its - 1u) > 0 && strcmp(mine, its) != 0)
		snprintf(m->netns, sizeof m->netns, "%s", its);
}

/* Each process in the phone's network namespace -- launch_cvd, run_cvd,
 * secure_env, qemu and the rest, which no process group holds together --
 * given to `each`. The namespace is the phone's alone, so a process found
 * in it is one of the phone's at the moment it is read. */
static void each_in_namespace(const hull_machine *m, void (*each)(pid_t, void *), void *arg)
{
	DIR           *proc;
	struct dirent *entry;

	if (m->netns[0] == '\0' || (proc = opendir("/proc")) == NULL)
		return;
	while ((entry = readdir(proc)) != NULL) {
		char  path[300];
		char  its[64] = "";
		char *end;
		long  pid = strtol(entry->d_name, &end, 10);

		if (*end != '\0' || pid <= 0)
			continue;
		snprintf(path, sizeof path, "/proc/%ld/ns/net", pid);
		if (readlink(path, its, sizeof its - 1u) > 0 && strcmp(its, m->netns) == 0)
			each((pid_t)pid, arg);
	}
	closedir(proc);
}

static void signal_one(pid_t pid, void *arg)
{
	kill(pid, *(int *)arg);
}

static void count_one(pid_t pid, void *arg)
{
	hull_usage_add(pid, arg);
}

static void found_one(pid_t pid, void *arg)
{
	(void)pid;
	(*(int *)arg)++;
}

static void end_passt(hull_machine *m);

/* stop_cvd, which ends the device as launch_cvd's own stop does; then
 * TERM and KILL for what is left in the namespace. */
static void end_cuttlefish(hull_machine *m)
{
	struct timespec tick = { 0, 100000000L };
	pid_t           stopper;

	read_netns(m);
	if ((stopper = fork()) == 0) {
		char        home[4400];
		char        tmp[4400];
		char        bin[4200];
		const char *path_env = getenv("PATH");
		char        path[4200];
		char        host_out[4300];
		char       *envp[] = { home, tmp, path, host_out, NULL };
		char *const argv[] = { "stop_cvd", NULL };
		int         null = open("/dev/null", O_RDWR);

		snprintf(home, sizeof home, "HOME=%s", m->home);
		snprintf(tmp, sizeof tmp, "TMPDIR=%s", m->tmp);
		snprintf(path, sizeof path, "PATH=%s", path_env != NULL ? path_env : "/usr/bin:/bin");
		snprintf(bin, sizeof bin, "%s/bin/stop_cvd", m->cvd);
		snprintf(host_out, sizeof host_out, "ANDROID_HOST_OUT=%s", m->cvd);
		dup2(null, 0);
		dup2(null, 1);
		dup2(null, 2);
		close_range(3u, ~0u, 0);
		execve(bin, argv, envp);
		_exit(127);
	}
	for (int i = 0; stopper > 0 && i < 600; i++) {
		if (waitpid(stopper, NULL, WNOHANG) == stopper) {
			stopper = 0;
			break;
		}
		nanosleep(&tick, NULL);
	}
	if (stopper > 0) {
		kill(stopper, SIGKILL);
		waitpid(stopper, NULL, 0);
	}
	for (int i = 0; i < 300 && !emulator_gone(m); i++)
		nanosleep(&tick, NULL);
	for (int round = 0; round < 2; round++) {
		int sig = round == 0 ? SIGTERM : SIGKILL;
		int left = 0;

		each_in_namespace(m, found_one, &left);
		if (left == 0)
			break;
		each_in_namespace(m, signal_one, &sig);
		for (int i = 0; i < 50 && left > 0; i++) {
			nanosleep(&tick, NULL);
			emulator_gone(m);
			left = 0;
			each_in_namespace(m, found_one, &left);
		}
	}
	if (m->pid > 0 && !emulator_gone(m)) {
		kill(m->pid, SIGKILL);
		waitpid(m->pid, NULL, 0);
		m->reaped = 1;
	}
	end_passt(m);
	if (m->instance_lock[0] != '\0') {
		unlink(m->instance_lock);
		m->instance_lock[0] = '\0';
	}
}

/* The last lines of the machine's log into the run's, where a boot
 * failed: the directory holding the log goes with the machine. */
static void relay_log_tail(hull_machine *m, const char *name)
{
	char  path[4400];
	char  lines[12][340];
	char  line[300];
	FILE *in;
	unsigned n = 0u;

	snprintf(path, sizeof path, "%s/%s", m->dir, name);
	if ((in = fopen(path, "re")) == NULL)
		return;
	while (fgets(line, sizeof line, in) != NULL) {
		line[strcspn(line, "\n")] = '\0';
		if (line[0] == '\0')
			continue;
		snprintf(lines[n % 12u], sizeof lines[0], "%s: %s", name, line);
		n++;
	}
	fclose(in);
	for (unsigned i = n > 12u ? n - 12u : 0u; i < n; i++)
		host->log(m->core, 3, lines[i % 12u]);
}

#define NETWORK_LIMIT 300 /* seconds for a booted phone to have a network */

/* What kind a network is in its line of `dumpsys connectivity`, before the
 * kind's word, for grep: `ni{WIFI CONNECTED ...` since Android 11, and
 * `ni{[type: WIFI[], ...` before it, its `network{N}` after and not first. */
#define NETWORK_KIND "ni{\\(\\[type: \\)*"

/* Android says it has booted before its Wi-Fi and its modem are up: 150 s
 * before, on a host at load 90 (measured 2026-12-30), and an app started
 * in between finds no network, which a phone in a hand has by the time it
 * is unlocked. So the command waits for a default network; on an emulated
 * phone for its Wi-Fi's, where that is on, since mobile data may be first
 * and the change from one to the other cuts what is under way, and for the
 * host to answer by it. One whose Wi-Fi is on an air has mobile data until
 * it is told of an access point there, so that is waited for. Not where
 * the phone is in airplane mode, a kept one's to be, nor for a handset,
 * whose network is its owner's; and not for ever: after that it is said,
 * and the command runs. 1 where it has one or is to have none. */
static int wait_for_network(hull_machine *m)
{
	const char *const default_args[] = { "shell",
		"[ \"$(settings get global airplane_mode_on)\" = 1 ] && echo off || "
		"dumpsys connectivity 2>/dev/null | grep -m1 -o 'Active default network: [0-9]*'", NULL };
	const char *const joined_args[] = { "shell",
		"[ \"$(settings get global airplane_mode_on)\" = 1 ] && echo off && exit; "
		"d=$(dumpsys connectivity); "
		"n=$(echo \"$d\" | grep -m1 'Active default network: ' | tr -dc 0-9); "
		"[ -n \"$n\" ] && { [ \"$(settings get global wifi_on)\" = 0 ] || "
		"echo \"$d\" | grep 'NetworkAgentInfo{' | grep \"network{$n}\" | grep -q '" NETWORK_KIND "WIFI'; } && "
		"ping -c 1 -W 2 10.0.2.2 > /dev/null 2>&1 && echo $n", NULL };
	const char *const    *asked = m->cuttlefish || m->wifi_air != NULL ? default_args : joined_args;
	const struct timespec tick = { 1, 0 };
	struct timespec       started;
	struct timespec       now;
	char                  said[80];
	char                  line[200];

	if (m->device || (m->cuttlefish && !m->nat))
		return 1;
	clock_gettime(CLOCK_MONOTONIC, &started);
	for (;;) {
		pthread_mutex_lock(&m->lock);
		int stopping = m->stopping;
		pthread_mutex_unlock(&m->lock);

		if (stopping || emulator_gone(m))
			return 0;
		if (adb(m, said, sizeof said, asked) == 0) {
			if (strncmp(said, "off", 3u) == 0) {
				host->log(m->core, 6, "the phone is in airplane mode: its command does not wait for a network");
				return 1;
			}
			/* `none`, which the pattern leaves as the words alone. */
			if (strpbrk(said, "0123456789") != NULL)
				break;
		}
		clock_gettime(CLOCK_MONOTONIC, &now);
		if (now.tv_sec - started.tv_sec > NETWORK_LIMIT) {
			snprintf(line, sizeof line, "the phone has booted and has no network after %d s: it is not "
			         "waited for longer", NETWORK_LIMIT);
			host->log(m->core, 3, line);
			return 0;
		}
		nanosleep(&tick, NULL);
	}
	clock_gettime(CLOCK_MONOTONIC, &now);
	snprintf(line, sizeof line, "the phone had a network %ld s after it booted",
	         (long)(now.tv_sec - started.tv_sec));
	host->log(m->core, 6, line);
	return 1;
}

/* Until Android says it has booted: 1, or 0 where the machine is stopped,
 * the emulator ends or the time is up first. */
static int wait_for_boot(hull_machine *m)
{
	const char *const boot_args[] = { "shell", "getprop", "sys.boot_completed", NULL };
	struct timespec   started;
	struct timespec   now;
	struct timespec   tick = { 1, 0 };
	char              said[64];

	clock_gettime(CLOCK_MONOTONIC, &started);
	for (;;) {
		pthread_mutex_lock(&m->lock);
		int stopping = m->stopping;
		pthread_mutex_unlock(&m->lock);

		if (stopping || emulator_gone(m))
			break;
		if (m->cuttlefish) {
			const char *const connect_args[] = { "connect", m->serial, NULL };

			read_netns(m);
			adb(m, NULL, 0u, connect_args);
		}
		if (adb(m, said, sizeof said, boot_args) == 0 && said[0] == '1')
			return 1;
		clock_gettime(CLOCK_MONOTONIC, &now);
		if (now.tv_sec - started.tv_sec > m->boot_limit)
			break;
		nanosleep(&tick, NULL);
	}
	return 0;
}

/* Kept awake, its screensaver and its swipe lock off, and past the lock
 * screen it is showing. */
static void keep_awake(hull_machine *m)
{
	const char *const awake_args[] = { "shell",
		"settings put global stay_on_while_plugged_in 7; settings put secure screensaver_enabled 0; "
		"locksettings set-disabled true; "
		"input keyevent KEYCODE_WAKEUP; wm dismiss-keyguard", NULL };

	const char *const shown_args[] = { "shell",
		"dumpsys window policy | grep -A2 KeyguardServiceDelegate | grep -c showing=true", NULL };
	const char *const dismiss_args[] = { "shell",
		"input keyevent KEYCODE_WAKEUP; wm dismiss-keyguard", NULL };
	const struct timespec apart = { 3, 0 };
	char said[64];
	int  tries = 0;

	if (adb(m, NULL, 0u, awake_args) != 0)
		host->log(m->core, 2, "the phone could not be kept awake and unlocked: its screen may lock");
	/* Held until the window manager no longer shows the keyguard: just
	 * after boot SystemUI can put it up after the dismissal, and it
	 * then stays (check-cuttlefish, 1 run of 4, 2026-12-05). Bounded:
	 * a minute, 3 s apart, said if it outlasts that. */
	for (;;) {
		pthread_mutex_lock(&m->lock);
		int stopping = m->stopping;
		pthread_mutex_unlock(&m->lock);

		if (stopping || tries++ >= 20 || adb(m, said, sizeof said, shown_args) < 0 ||
		    said[0] == '\0' || said[0] == '0')
			break;
		nanosleep(&apart, NULL);
		adb(m, NULL, 0u, dismiss_args);
	}
	if (tries > 20)
		host->log(m->core, 2, "the phone's keyguard is still shown a minute after it was dismissed");
}

/* The modem's interface, `$modem` after: eth0 since Android 11, radio0
 * before it. */
#define MODEM "modem=eth0; ip link show radio0 > /dev/null 2>&1 && modem=radio0; "

#define WAS_ON "hull_network_was_on" /* of Android's global settings: a kept phone's, until it is given back */
#define NOT_SAID "[ \"$(settings get global " WAS_ON ")\" != null ] || " /* by a try before this one */
#define NO_NETWORK \
	"[ \"$(su 0 id -u 2> /dev/null)\" = 0 ] && for i in $shut; do for t in iptables ip6tables; do " \
	"su 0 $t -w -t mangle -I PREROUTING -i $i -j DROP && su 0 $t -w -t mangle -I OUTPUT -o $i -j DROP || exit; " \
	"done; done; " \
	"i=0; while [ $i -lt 30 ] && dumpsys connectivity | grep 'NetworkAgentInfo{' | grep -q \"$gone\"; do " \
	"sleep 1; i=$((i + 1)); done"

/* (network none) on the emulator, which has no such thing: mobile data
 * off, and Wi-Fi too unless it is on an air, where whom it reaches is the
 * spec's to say. As root, nothing crosses them either, whoever switches
 * them on again -- Android's own tables left alone, and the console's, in
 * which `emu gsm data home` takes its own rule away. What was on is written
 * first in the phone's settings, which a kept one has at its next run.
 * Android lets go of them some seconds on, which is waited for. A phone just
 * up has refused it once (API 36, a host at load 65, 2027-01-02), so it is
 * asked three times. 0, or -1 where the phone was not told, which is then
 * not the one asked for. */
static int no_network(hull_machine *m)
{
	const char *const args[] = { "shell",
		m->wifi_air != NULL ?
		"exec 2>&1; " NOT_SAID "settings put global " WAS_ON " d$(settings get global mobile_data); "
		"svc data disable || exit; " MODEM "shut=$modem; gone='" NETWORK_KIND "MOBILE'; " NO_NETWORK :
		"exec 2>&1; " NOT_SAID "settings put global " WAS_ON " d$(settings get global mobile_data)w$(settings get global wifi_on); "
		"svc data disable && svc wifi disable || exit; " MODEM "shut=\"$modem wlan0\"; gone='" NETWORK_KIND "[MW]'; " NO_NETWORK, NULL };

	const struct timespec apart = { 5, 0 };
	char said[300];
	char line[500];
	int  status;

	for (int tries = 1; (status = adb(m, said, sizeof said, args)) != 0; tries++) {
		said[strcspn(said, "\r\n")] = '\0';
		snprintf(line, sizeof line, "the phone's networks could not be shut off for (network none), try %d of 3: "
		         "%s (status %d)", tries, said[0] != '\0' ? said : "it said nothing", status);
		host->log(m->core, tries < 3 ? 2 : 3, line);
		if (tries == 3)
			return -1;
		nanosleep(&apart, NULL);
	}
	host->log(m->core, 6, m->wifi_air != NULL ? "the phone's mobile data is off, for (network none)" :
	                                            "the phone's Wi-Fi and mobile data are off, for (network none)");
	return 0;
}

/* A kept phone whose last run was (network none): what that switched off on
 * again, as its owner left it. This run may switch it off anew. */
static void give_network_back(hull_machine *m)
{
	static const char *const args[] = { "shell",
		"was=$(settings get global " WAS_ON "); [ \"$was\" != null ] || exit 0; "
		"case $was in *d1*) svc data enable || exit ;; esac; "
		"case $was in *w[12]*) svc wifi enable || exit ;; esac; "
		"settings delete global " WAS_ON, NULL };

	if (adb(m, NULL, 0u, args) != 0)
		host->log(m->core, 2, "the phone's networks, off since its last run's (network none), could not be "
		          "switched on again: svc data enable, and svc wifi enable, in the phone do it");
}

/* A phone's Wi-Fi chip goes on looking for the networks it knows with the
 * screen off; hwsim's radio cannot, and Android tries it five times and
 * never looks again, so a phone walked out of range in a pocket stays off
 * its network when it is back (2027-01-01, API 36). Android can look by
 * itself instead, its CPU woken for it, with a flag and a resource of its
 * own, both off: on for a phone whose Wi-Fi is on an air, where there is a
 * range to leave. Once the phone has its mobile data: the SIM's being read
 * has the Wi-Fi service forget the value it was told and read its resource
 * again, from a copy an overlay does not reach. */
static void look_with_screen_off(hull_machine *m)
{
	const char *const args[] = { "shell",
		"su 0 device_config put wifi software_pno_enabled true && "
		"su 0 cmd wifi force-overlay-config-value bool config_wifiSwPnoEnabled enabled true && "
		"dumpsys wifi | grep 'Name: config_wifiSwPnoEnabled,'", NULL };
	char said[200];

	if (adb(m, said, sizeof said, args) != 0 || strstr(said, "true") == NULL)
		host->log(m->core, 2, "the phone's Wi-Fi looks for its networks only while its screen is on: "
		          "this image does not let it otherwise");
}

/* How the emulator is started: a phone of its own that boots; one that
 * boots to have its state saved; or one that begins from that state, its
 * writes its own and the state's files read by as many as like. */
typedef enum launch_kind { COLD, SAVED, RESTORED } launch_kind;

#define SNAPSHOT "hull"

/* The emulator as a child of the thread that calls, which it does not
 * outlive: 0, or -1 where there is no process for it. */
static int launch_emulator(hull_machine *m, launch_kind how)
{
	char  log[4300];
	pid_t parent = getpid();
	pid_t pid;

	snprintf(log, sizeof log, "%s/emulator.log", m->dir);
	if ((pid = fork()) < 0)
		return -1;
	if (pid == 0) {
		char        env_store[9][4400];
		char        played[4400];
		char        seen[4400];
		char        endpoint[4400];
		char       *envp[16];
		char        bin[4200];
		char        ports[32];
		int         null = open("/dev/null", O_RDONLY);
		int         out = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0600);
		const char *argv[40];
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
		if (how == RESTORED) {
			argv[n++] = "-read-only";
			argv[n++] = "-snapshot";
			argv[n++] = SNAPSHOT;
			argv[n++] = "-no-snapshot-save";
		} else if (how == SAVED) {
			argv[n++] = "-no-snapshot-load";
			argv[n++] = "-no-snapshot-save";
		} else
			argv[n++] = "-no-snapshot";
		argv[n++] = "-no-boot-anim";
		/* Its sound: a file of what it plays, or a device that plays to
		 * nobody; either way one with a microphone, which hears silence.
		 * Not -no-audio, which leaves none, as no phone is. Or the phone's
		 * own sound driver makes a tone up, without end: its card
		 * stops half a second into any sound it is sent (5.4). */
		if (m->tone) {
			argv[n++] = "-append-userspace-opt";
			argv[n++] = "androidboot.audio.tinyalsa.simulate_input=1";
		}
		if (m->speaker == NULL) {
			argv[n++] = "-audio";
			argv[n++] = "none";
		}
		/* An endpoint takes every radio. Its Bluetooth is hull's
		 * controller's then, on an air or none; its Wi-Fi hull's too
		 * where it is on one, and else the emulator's own network, as
		 * before netsimd had it. */
		if (m->radio > 0) {
			snprintf(endpoint, sizeof endpoint, "unix:%s/" RADIO_SOCKET, m->dir);
			argv[n++] = "-feature";
			argv[n++] = "-NetsimWebUi";
			argv[n++] = "-feature";
			argv[n++] = m->wifi_air != NULL ? "WiFiPacketStream" : "-WiFiPacketStream";
			argv[n++] = "-packet-streamer-endpoint";
			argv[n++] = endpoint;
		}
		/* What its cameras see, back and front: a file's frames in place
		 * of the emulator's own animated room. */
		if (m->camera != NULL) {
			snprintf(seen, sizeof seen, "%s:%s",
			         camera_is_video(m->camera) ? "videofile" : "imagefile", m->camera);
			argv[n++] = "-camera-back";
			argv[n++] = seen;
			argv[n++] = "-camera-front";
			argv[n++] = seen;
		}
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
		if (m->speaker != NULL) {
			unsigned e = 0u;

			while (envp[e] != NULL)
				e++;
			snprintf(played, sizeof played, "QEMU_WAV_PATH=%s", m->speaker);
			envp[e++] = played;
			/* Its input, which the driver opens too: none. Left out it is
			 * qemu_in.wav, wherever the core was started. */
			envp[e++] = "QEMU_WAV_IN_PATH=/dev/null";
			/* The driver by its variable: -audio knows the host's alone,
			 * and took "wav" for PulseAudio's. */
			envp[e++] = "QEMU_AUDIO_DRV=wav";
			envp[e] = NULL;
		}
		execve(bin, (char *const *)argv, envp);
		dprintf(2, "the Android emulator, %s: %s\n", bin, strerror(errno));
		_exit(127);
	}
	pthread_mutex_lock(&m->lock);
	m->pid = pid;
	m->reaped = 0;
	pthread_mutex_unlock(&m->lock);
	return 0;
}

#define KEPT_DAYS  30  /* a saved phone nobody started from for so long goes */
#define SETTLE_LIMIT 300 /* seconds for a booted phone to be done with its boot */

/* What a saved state is good for, as text: the format of this, the device,
 * the emulator and the image by their files' stamps, and the processor,
 * which the state's own registers know. */
static void kept_key(const hull_machine *m, char *text, size_t cap)
{
	static const char *const files[] = { "system.img", "vendor.img", "ramdisk.img", "kernel-ranchu" };
	char        path[4900];
	char        line[2048];
	struct stat st;
	size_t      at;
	FILE       *in;

	snprintf(text, cap, "hull phone 1\n");
	at = strlen(text);
	write_config(m, text + at, cap - at);
	at = strlen(text);
	snprintf(path, sizeof path, "%s/emulator/emulator", m->sdk);
	if (stat(path, &st) != 0)
		memset(&st, 0, sizeof st);
	at += (size_t)snprintf(text + at, cap - at, "sdk %s\nemulator %lld %lld\nsound %d %d\n", m->sdk,
	                       (long long)st.st_size, (long long)st.st_mtime, m->tone, m->speaker != NULL);
	for (unsigned i = 0u; i < sizeof files / sizeof files[0] && at < cap; i++) {
		snprintf(path, sizeof path, "%s/%s/%s", m->sdk, m->image, files[i]);
		if (stat(path, &st) != 0)
			memset(&st, 0, sizeof st);
		at += (size_t)snprintf(text + at, cap - at, "%s %lld %lld\n", files[i],
		                       (long long)st.st_size, (long long)st.st_mtime);
	}
	/* A saved phone's cameras are as they were when it was saved. */
	if (m->camera != NULL && at < cap) {
		if (stat(m->camera, &st) != 0)
			memset(&st, 0, sizeof st);
		at += (size_t)snprintf(text + at, cap - at, "camera %s %lld %lld\n", m->camera,
		                       (long long)st.st_size, (long long)st.st_mtime);
	}
	if ((in = fopen("/proc/cpuinfo", "re")) == NULL)
		return;
	while (fgets(line, sizeof line, in) != NULL && at < cap)
		if (strncmp(line, "model name", 10u) == 0 || strncmp(line, "flags", 5u) == 0) {
			at += (size_t)snprintf(text + at, cap - at, "%s", line);
			if (line[0] == 'f')
				break;
		}
	fclose(in);
}

/* FNV-1a, 64 bits: a name for the directory, whose `key` has the text. */
static uint64_t kept_name(const char *text)
{
	uint64_t h = 14695981039346656037u;

	for (; *text != '\0'; text++)
		h = (h ^ (unsigned char)*text) * 1099511628211u;
	return h;
}

/* `from` as `to`, its mode 0600: 0 or -1. */
static int copy_small(const char *from, const char *to)
{
	char    data[8192];
	int     in = open(from, O_RDONLY | O_CLOEXEC);
	ssize_t n = in >= 0 ? read(in, data, sizeof data) : -1;
	int     out = n > 0 ? open(to, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600) : -1;
	int     ok = out >= 0 && write(out, data, (size_t)n) == n;

	if (in >= 0)
		close(in);
	if (out >= 0 && close(out) != 0)
		ok = 0;
	return ok ? 0 : -1;
}

/* Whether the state is whole: its last file, written once all else is. */
static int kept_ready(const hull_machine *m)
{
	char path[4400];

	snprintf(path, sizeof path, "%s/ready", m->kept);
	return access(path, F_OK) == 0;
}

/* Saved phones nobody started from for a month, and none is running from:
 * a changed image or emulator leaves the one it had, 2 GB of it. */
static void remove_old_kept(const hull_machine *m)
{
	char           parent[4000];
	char           path[4400];
	DIR           *dir;
	struct dirent *entry;

	if (cache_dir(parent, sizeof parent) != NULL || (dir = opendir(parent)) == NULL)
		return;
	while ((entry = readdir(dir)) != NULL) {
		struct stat st;
		int         fd;

		if (strlen(entry->d_name) != 22u || strncmp(entry->d_name, "phone-", 6u) != 0 ||
		    strspn(entry->d_name + 6, "0123456789abcdef") != 16u)
			continue;
		/* One whose making was ended has no such file, and goes by the
		 * directory's own time. */
		snprintf(path, sizeof path, "%s/%s/ready", parent, entry->d_name);
		if (stat(path, &st) != 0) {
			snprintf(path, sizeof path, "%s/%s", parent, entry->d_name);
			if (stat(path, &st) != 0)
				continue;
		}
		if (time(NULL) - st.st_mtime < (time_t)KEPT_DAYS * 86400)
			continue;
		snprintf(path, sizeof path, "%s/%s", parent, entry->d_name);
		if (strcmp(path, m->kept) == 0 ||
		    (fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW)) < 0)
			continue;
		if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
			char line[4500];

			snprintf(line, sizeof line, "%s, a saved phone nothing started from for %d days, is removed",
			         path, KEPT_DAYS);
			host->log(m->core, 6, line);
			nftw(path, remove_one, 16, FTW_DEPTH | FTW_PHYS);
		}
		close(fd);
	}
	closedir(dir);
}

static int warm_stopping(hull_machine *m)
{
	int stopping;

	pthread_mutex_lock(&m->lock);
	stopping = m->stopping;
	pthread_mutex_unlock(&m->lock);
	return stopping;
}

static void set_saving(hull_machine *m, int saving)
{
	pthread_mutex_lock(&m->lock);
	m->saving = saving;
	pthread_mutex_unlock(&m->lock);
}

/* The part of its processors' time a phone spent idle in five seconds, per
 * cent; -1 where it does not say. */
static int phone_idle(const hull_machine *m)
{
	const char *const args[] = { "shell",
		"head -n 1 /proc/stat; sleep 5; head -n 1 /proc/stat", NULL };
	char               said[1000];
	unsigned long long total[2] = { 0u, 0u };
	unsigned long long idle[2] = { 0u, 0u };
	const char        *at = said;

	if (adb(m, said, sizeof said, args) != 0)
		return -1;
	/* cpu USER NICE SYSTEM IDLE IOWAIT IRQ SOFTIRQ ..., twice. */
	for (unsigned k = 0u; k < 2u; k++) {
		if ((at = strstr(at, "cpu ")) == NULL)
			return -1;
		at += 4;
		for (unsigned i = 0u; i < 7u; i++) {
			char              *end;
			unsigned long long ticks = strtoull(at, &end, 10);

			if (end == at)
				return -1;
			at = end;
			total[k] += ticks;
			if (i == 3u)
				idle[k] = ticks;
		}
	}
	return total[1] > total[0] ? (int)((idle[1] - idle[0]) * 100u / (total[1] - total[0])) : -1;
}

/* Until a phone that has booted is done with what Android does then: every
 * run begins where this one is saved, and one saved in the middle of that
 * work would have each do it again. Three quarters idle, twice running. */
static void settle(hull_machine *m)
{
	struct timespec started;
	struct timespec now;
	char            line[200];
	int             quiet = 0;

	clock_gettime(CLOCK_MONOTONIC, &started);
	now = started;
	while (quiet < 2 && now.tv_sec - started.tv_sec < SETTLE_LIMIT && !warm_stopping(m) &&
	       !emulator_gone(m)) {
		const struct timespec tick = { 1, 0 };

		quiet = phone_idle(m) >= 75 ? quiet + 1 : 0;
		nanosleep(&tick, NULL);
		clock_gettime(CLOCK_MONOTONIC, &now);
	}
	snprintf(line, sizeof line, "the phone %s %ld s after it had booted",
	         quiet >= 2 ? "was done with its boot's work" : "is saved still busy with its boot's work,",
	         (long)(now.tv_sec - started.tv_sec));
	host->log(m->core, 6, line);
}

/* The state made: a phone booted, awake, with a network and done with what
 * Android does after a boot, saved and ended. NULL, or what failed. */
static const char *make_kept(hull_machine *m, const char *key)
{
	static const char *const subdirs[] = { "avd", "avd/hull.avd" };
	const char *const sync_args[] = { "shell", "sync", NULL };
	const char *const save_args[] = { "emu", "avd", "snapshot", "save", SNAPSHOT, NULL };
	char              path[4400];
	char              from[4400];
	char              text[8192];
	char              said[600];
	struct stat       st;
	int               fd;

	/* What a run that was ended half way left. */
	for (unsigned k = 0u; k < 2u; k++) {
		snprintf(path, sizeof path, "%s/%s", m->kept, k == 0u ? "ready" : "avd");
		nftw(path, remove_one, 16, FTW_DEPTH | FTW_PHYS);
	}
	for (unsigned k = 0u; k < 2u; k++) {
		snprintf(path, sizeof path, "%s/%s", m->kept, subdirs[k]);
		if (mkdir(path, 0700) != 0)
			return "its directory in the cache cannot be made";
	}
	snprintf(path, sizeof path, "%s/avd/hull.ini", m->kept);
	snprintf(text, sizeof text, "avd.ini.encoding=UTF-8\npath=%s/avd/hull.avd\ntarget=android-%s\n",
	         m->kept, m->api);
	if (write_file(path, text) != 0)
		return "its device cannot be written";
	snprintf(path, sizeof path, "%s/avd/hull.avd/config.ini", m->kept);
	write_config(m, text, sizeof text);
	if (write_file(path, text) != 0)
		return "its device cannot be written";
	if (launch_emulator(m, SAVED) != 0)
		return "the emulator could not be started";
	if (!wait_for_boot(m)) {
		if (!warm_stopping(m))
			relay_log_tail(m, "emulator.log");
		return "it did not boot within half an hour, or ended before it did";
	}
	keep_awake(m);
	/* A busy host's phone may take longer than a command is kept waiting,
	 * and what is saved without one every run would begin without. */
	for (int i = 0; !wait_for_network(m); i++)
		if (i == 3 || warm_stopping(m) || emulator_gone(m))
			return "it had no network twenty minutes after its boot, or ended";
	settle(m);
	if (warm_stopping(m))
		return "the machine was stopped";
	adb(m, NULL, 0u, sync_args);
	if (adb(m, said, sizeof said, save_args) != 0 || strstr(said, "KO") != NULL) {
		snprintf(text, sizeof text, "the emulator's answer to the save: %.500s", said);
		host->log(m->core, 3, text);
		return "the emulator did not save it";
	}
	end_emulator(m);
	snprintf(path, sizeof path, "%s/avd/hull.avd/snapshots/" SNAPSHOT "/ram.bin", m->kept);
	if (stat(path, &st) != 0 || st.st_size == 0)
		return "the emulator saved nothing";
	/* The adb key the phone took at its boot, which an image that asks for
	 * one, the Play Store's, knows no other than. */
	for (unsigned k = 0u; k < 2u; k++) {
		const char *name = k == 0u ? "adbkey" : "adbkey.pub";

		snprintf(from, sizeof from, "%s/home/.android/%s", m->dir, name);
		snprintf(path, sizeof path, "%s/%s", m->kept, name);
		if (copy_small(from, path) != 0)
			return "its adb key cannot be kept";
	}
	snprintf(path, sizeof path, "%s/key", m->kept);
	if (write_file(path, key) != 0 || syncfs(m->kept_fd) != 0)
		return "it cannot be written whole";
	snprintf(path, sizeof path, "%s/ready", m->kept);
	if ((fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0600)) < 0)
		return "it cannot be written whole";
	close(fd);
	return NULL;
}

/* (start warm): the emulator begun from the state a phone of this kind was
 * saved in, which the first to ask makes while others wait for it. The
 * directory is locked, shared by those that run from it and whole by who
 * makes or removes it. 0, or -1 with the reason logged. */
static int start_warm(hull_machine *m)
{
	const struct timespec tick = { 1, 0 };
	char        parent[4000];
	char        key[16384];
	char        have[16384];
	char        path[4400];
	char        from[4400];
	char        line[4600];
	const char *why = cache_dir(parent, sizeof parent);
	struct stat mine;
	struct stat named;
	int         waited = 0;

	if (why != NULL) {
		host->log(m->core, 3, why);
		return -1;
	}
	kept_key(m, key, sizeof key);
	snprintf(m->kept, sizeof m->kept, "%s/phone-%016llx", parent, (unsigned long long)kept_name(key));
	/* Bounded: whoever makes it has half an hour to boot it, and those
	 * who wait give up at an hour and a half. */
	for (; waited < 5400 && !warm_stopping(m); waited++) {
		int ready;

		if (m->kept_fd >= 0)
			close(m->kept_fd);
		if ((mkdir(m->kept, 0700) != 0 && errno != EEXIST) ||
		    (m->kept_fd = open(m->kept, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW)) < 0) {
			m->kept_fd = -1;
			host->log(m->core, 3, "the directory a warm phone is saved in cannot be made in the cache");
			return -1;
		}
		ready = kept_ready(m);
		if (flock(m->kept_fd, (ready ? LOCK_SH : LOCK_EX) | LOCK_NB) == 0 &&
		    fstat(m->kept_fd, &mine) == 0 && stat(m->kept, &named) == 0 && mine.st_ino == named.st_ino &&
		    kept_ready(m) == ready) {
			if (ready)
				break;
			host->log(m->core, 6, "no phone like this one is saved yet: one is booted, saved and ended "
			          "first, which later runs begin from");
			remove_old_kept(m);
			set_saving(m, 1);
			why = make_kept(m, key);
			set_saving(m, 0);
			if (why != NULL) {
				end_emulator(m);
				if (!warm_stopping(m)) {
					snprintf(line, sizeof line, "a phone to start warm from could not be saved: %s; "
					         "(start cold) boots one for each run", why);
					host->log(m->core, 3, line);
				}
				return -1;
			}
			snprintf(line, sizeof line, "the phone is saved in %s", m->kept);
			host->log(m->core, 6, line);
			continue;
		}
		if (waited == 0)
			host->log(m->core, 6, "another machine is saving the phone this one starts from: waiting");
		nanosleep(&tick, NULL);
	}
	if (warm_stopping(m))
		return -1;
	if (waited >= 5400) {
		host->log(m->core, 3, "the phone this one starts from was being saved for an hour and a half: given up");
		return -1;
	}
	snprintf(path, sizeof path, "%s/key", m->kept);
	{
		FILE  *in = fopen(path, "re");
		size_t n = in != NULL ? fread(have, 1u, sizeof have - 1u, in) : 0u;

		have[n] = '\0';
		if (in != NULL)
			fclose(in);
	}
	if (strcmp(have, key) != 0) {
		snprintf(line, sizeof line, "%s is not of this phone though its name says so: remove it", m->kept);
		host->log(m->core, 3, line);
		return -1;
	}
	snprintf(path, sizeof path, "%s/ready", m->kept);
	utimensat(AT_FDCWD, path, NULL, 0);
	snprintf(path, sizeof path, "%s/home/.android", m->dir);
	mkdir(path, 0700);
	for (unsigned k = 0u; k < 2u; k++) {
		const char *name = k == 0u ? "adbkey" : "adbkey.pub";

		snprintf(from, sizeof from, "%s/%s", m->kept, name);
		snprintf(path, sizeof path, "%s/home/.android/%s", m->dir, name);
		copy_small(from, path);
	}
	if (launch_emulator(m, RESTORED) != 0) {
		host->log(m->core, 3, "the emulator could not be started");
		return -1;
	}
	return 0;
}

/* The phone's clock is where it was saved: Android puts it right a minute
 * or so later, in the middle of what is run in it, so it is set first. */
static void set_clock(hull_machine *m)
{
	char              now[32];
	const char *const args[] = { "shell", "cmd", "alarm", "set-time", now, NULL };
	struct timespec   at;

	clock_gettime(CLOCK_REALTIME, &at);
	snprintf(now, sizeof now, "%lld", (long long)at.tv_sec * 1000 + at.tv_nsec / 1000000);
	if (adb(m, NULL, 0u, args) != 0)
		host->log(m->core, 2, "the phone's clock could not be set: it is behind by the time since it was saved");
}

/* The state is given up: the next to ask makes it anew. Those that run from
 * it have its files open, and hold the lock its maker waits for. */
static void forget_kept(hull_machine *m, const char *why)
{
	char path[4400];

	host->log(m->core, 3, why);
	snprintf(path, sizeof path, "%s/ready", m->kept);
	unlink(path);
}

/* The phone begun from its saved state, up: 1, or 0 with `told` set where
 * the reason is logged. A state the emulator cannot load ends it, or has it
 * boot the phone cold and say so in its log alone (both measured, a memory
 * file cut short and none): the first is made anew at once, the second is a
 * phone like any other, made ready as one. */
static int boot_warm(hull_machine *m, int *told)
{
	char  path[4400];
	char  line[600];
	FILE *in;
	int   loaded = 0;

	for (int again = 0; ; again = 1) {
		if (start_warm(m) != 0) {
			*told = 1;
			return 0;
		}
		if (wait_for_boot(m))
			break;
		if (warm_stopping(m) || !emulator_gone(m))
			return 0;
		relay_log_tail(m, "emulator.log");
		forget_kept(m, "the emulator ended as it loaded the saved phone, which goes");
		if (again)
			return 0;
	}
	snprintf(path, sizeof path, "%s/emulator.log", m->dir);
	if ((in = fopen(path, "re")) != NULL) {
		while (!loaded && fgets(line, sizeof line, in) != NULL)
			loaded = strstr(line, "Successfully loaded snapshot") != NULL;
		fclose(in);
	}
	set_clock(m);
	if (!loaded) {
		forget_kept(m, "the emulator did not load the saved phone and booted it cold: the next run saves "
		            "one anew");
		keep_awake(m);
	}
	return 1;
}

/* Boot, then the command, then the end: the machine's life on a thread
 * of its own. */
static void *run_machine(void *arg)
{
	hull_machine     *m = arg;
	struct timespec   tick = { 1, 0 };
	char              size[48];
	int               booted = 0;
	int               told = 0;   /* why it is not used, said where it failed */
	int               code = -1;

	/* The frame's link from the start, so that hull-gui shows the boot:
	 * made once booted, a phone that took a minute and a half to boot
	 * had been shown as one with no screen for all of it. The frame
	 * itself appears once the emulator draws; the link waits for it. */
	if (m->address[0] != '\0' && !m->cuttlefish && !m->device) {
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
	if (m->warm)
		booted = boot_warm(m, &told);
	else
		booted = wait_for_boot(m);
	if (booted) {
		/* Open as it boots, and that screen is not the whole display:
		 * said before anything runs in it. */
		if (m->fold_width != 0u) {
			const char *const size_args[] = { "shell", "wm", "size", size, NULL };

			show_screen(m, 0, size, sizeof size);
			adb(m, NULL, 0u, size_args);
		}
		pthread_mutex_lock(&m->lock);
		m->booted = 1;
		pthread_mutex_unlock(&m->lock);
	}
	/* adb's door (Goal 7): the phone's adb at its address, port 5555, the
	 * serial ADDRESS:5555 to any adb by `adb connect` -- unless a port of
	 * the user's own is 5555. */
	if (booted && m->address[0] != '\0' && m->port_count < MAX_PORTS && !m->device) {
		int taken = 0;

		for (unsigned i = 0u; i < m->port_count; i++)
			taken |= m->port_host[i] == 5555u;
		if (!taken) {
			m->door = (int)m->port_count;
			m->port_host[m->port_count]  = 5555u;
			m->port_guest[m->port_count] = 0u;
			m->port_count++;
		}
	}
	if (booted && m->port_count > 0u) {
		const char *why = open_ports(m);

		if (why != NULL) {
			host->log(m->core, 3, why);
			booted = 0;
		}
	}
	/* A phone for testing, awake and past its lock screen, set after the
	 * door -- a caller waiting on sys.boot_completed reaches for that next,
	 * and this takes seconds under TCG. Kept on while plugged in; its
	 * screensaver off, since kept on while charging it starts its clock
	 * dream over the keyguard once idle, and the keyguard then stays though
	 * dismissed (measured 2026-12-02, Android 17 under KVM: the window
	 * manager showing it, SystemUI calling it gone); the swipe keyguard off
	 * (a credential the test sets still locks it); woken. A Cuttlefish phone
	 * otherwise locks after a minute -- shorter than an app's install under
	 * TCG -- and the app runs behind the lock screen. A kept phone's
	 * settings are its owner's, so it is left as it is; a warm one was saved
	 * awake. */
	if (booted && !m->direct && !m->warm)
		keep_awake(m);
	if (booted && m->direct && !m->device && !m->cuttlefish)
		give_network_back(m);
	/* One on an air is waited for first: see look_with_screen_off. */
	if (booted && (!m->cut_off || m->wifi_air != NULL))
		(void)wait_for_network(m);
	if (booted && m->cut_off && no_network(m) != 0) {
		booted = 0;
		told = 1;
	}
	if (booted && m->wifi_air != NULL)
		look_with_screen_off(m);
	if (booted && (push_volumes(m) != 0 || (m->heard != NULL && start_microphone(m) != 0))) {
		booted = 0;
		told = 1;
	}
	if (booted) {
		if (m->argv[0] != NULL) {
			code = run_command(m);
			if (m->device)
				end_command(m);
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
	} else if (told) {
		/* What failed was said where it did. */
	} else if (!m->stopping && m->device) {
		host->log(m->core, 3, "the phone did not say it has booted, or went away before it did");
	} else if (!m->stopping && m->cuttlefish) {
		char line[300];

		snprintf(line, sizeof line, "the Cuttlefish phone did not boot within %d minutes, or ended "
		         "before it did; its log ends%s:",
		         m->boot_limit / 60,
		         m->tcg ? " (under TCG, qemu emulating the CPU)"
		                : m->movbe ? " (under KVM, MOVBE emulated: a build compiled for more than "
		                             "silvermont, x86-64-v3, wants a CPU with AVX2)" : "");
		host->log(m->core, 3, line);
		relay_log_tail(m, "cuttlefish.log");
	} else if (!m->stopping) {
		host->log(m->core, 3, "the Android emulator did not boot within half an hour, or ended "
		          "before it did; its log ends:");
		relay_log_tail(m, "emulator.log");
	}
	pthread_mutex_lock(&m->lock);
	m->ending = 1;
	pthread_mutex_unlock(&m->lock);
	end_microphone(m);
	close_ports(m);
	/* A kept phone's writes on its disk before the emulator goes: its end
	 * is a kill, and Android's cache would go with it. */
	if (m->direct && booted && !m->device) {
		const char *const sync_args[] = { "shell", "sync", NULL };

		adb(m, NULL, 0u, sync_args);
	}
	if (m->device) {
		/* What was started in its adb, and nothing else. */
		for (unsigned i = 0u; i < m->port_count; i++) {
			char              port[32];
			const char *const args[] = { "forward", "--remove", port, NULL };

			snprintf(port, sizeof port, "tcp:%u", m->local[i]);
			if (m->local[i] != 0u)
				adb(m, NULL, 0u, args);
		}
	} else if (m->cuttlefish)
		end_cuttlefish(m);
	else
		end_emulator(m);
	end_radio(m);
	if (!m->device)
		end_server(m);
	/* Its frame by its own name, which a killed emulator leaves, and the
	 * link to it. */
	{
		char frame[64];

		snprintf(frame, sizeof frame, "/dev/shm/videmulator%d", m->console_port);
		if (!m->cuttlefish && !m->device)
			unlink(frame);
		if (m->screen_link[0] != '\0') {
			char beside[4400];

			snprintf(beside, sizeof beside, "%s.size", m->screen_link);
			unlink(beside);
			unlink(m->screen_link);
		}
	}
	set_done(m);
	if (code >= 0)
		host->on_exit(m->core, m, NULL, code, 0);
	else
		host->on_exit(m->core, m, NULL, -1, m->stopping ? SIGTERM : SIGKILL);
	host->on_state(m->core, m, "stopped");
	return NULL;
}

/* The class's engines, which this file is all of. */
typedef enum engine_kind { EMULATOR, CUTTLEFISH, DEVICE } engine_kind;

static hull_status create_machine(hull_core *core, hull_buf plan, hull_machine **out,
                                  hull_error *error, engine_kind kind)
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
	m->door = -1;
	m->relay_listener = -1;
	m->vnc_listener = -1;
	m->port_claims[0] = m->port_claims[1] = -1;
	m->kept_fd = -1;
	for (unsigned i = 0u; i < MAX_PORTS; i++)
		m->listener[i] = -1;
	pthread_mutex_init(&m->lock, NULL);
	pthread_cond_init(&m->done_cond, NULL);
	m->held = -1;
	if ((reason = read_plan(m, &doc, &machine)) == NULL &&
	    kind != (m->cuttlefish ? CUTTLEFISH : m->device ? DEVICE : EMULATOR))
		reason = kind == CUTTLEFISH ? "the cuttlefish engine runs a cuttlefish:DIR source" :
		         kind == DEVICE ? "the android-device engine runs a phone:SERIAL source" :
		         "the android-emulator engine runs an android:API/TAG/ABI source";
	if (reason == NULL)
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

/* Whether a guest holds vsock CID `cid` now: vhost-vsock refuses a second
 * guest the same one, EADDRINUSE, and frees the probe's as it closes. */
static int cid_taken(int cid)
{
	int      fd = open("/dev/vhost-vsock", O_RDWR | O_CLOEXEC);
	uint64_t value = (uint64_t)cid;
	int      taken;

	if (fd < 0)
		return 0;
	taken = ioctl(fd, VHOST_SET_OWNER) == 0 && ioctl(fd, VHOST_VSOCK_SET_GUEST_CID, &value) != 0 &&
	        errno == EADDRINUSE;
	close(fd);
	return taken;
}

/* An instance number nobody on the host holds: vsock is not namespaced,
 * and launch_cvd's guest takes the CID instance + 2. A file per number
 * under the runtime directory names its holder's pid, one whose holder is
 * gone taken back; and a CID some other guest holds -- another user's, a
 * Cuttlefish hull did not start -- is passed over. 0, or -1. */
static int take_instance(hull_machine *m)
{
	const char *runtime = getenv("XDG_RUNTIME_DIR");
	char        text[32];

	if (runtime == NULL || runtime[0] != '/')
		return -1;
	snprintf(m->instance_lock, sizeof m->instance_lock, "%s/hull", runtime);
	mkdir(m->instance_lock, 0700);
	for (int n = 1; n <= 64; n++) {
		int fd;

		snprintf(m->instance_lock, sizeof m->instance_lock, "%s/hull/cvd-instance-%d", runtime, n);
		for (int attempt = 0; attempt < 2; attempt++) {
			fd = open(m->instance_lock, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
			if (fd >= 0)
				break;
			/* Held: by a live process, or a dead one's file to take back. */
			int  in = open(m->instance_lock, O_RDONLY | O_CLOEXEC);
			char held[32] = "";
			char proc[64];

			if (in >= 0) {
				if (read(in, held, sizeof held - 1u) < 0)
					held[0] = '\0';
				close(in);
			}
			snprintf(proc, sizeof proc, "/proc/%ld", strtol(held, NULL, 10));
			if (held[0] == '\0' || access(proc, F_OK) == 0)
				break;
			unlink(m->instance_lock);
		}
		if (fd < 0)
			continue;
		if (cid_taken(n + 2)) {
			close(fd);
			unlink(m->instance_lock);
			continue;
		}
		snprintf(text, sizeof text, "%ld\n", (long)getpid());
		if (write(fd, text, strlen(text)) < 0) {
			close(fd);
			unlink(m->instance_lock);
			continue;
		}
		close(fd);
		m->instance = n;
		return 0;
	}
	m->instance_lock[0] = '\0';
	return -1;
}

/* adb's way into the phone's namespace: each connection to the loopback
 * port relayed to the unix socket the helper inside listens on -- a path
 * on the filesystem, which a network namespace does not divide. */
static void *relay_adb(void *arg)
{
	hull_machine *m = arg;
	char          paths[2][4400];

	snprintf(paths[0], sizeof paths[0], "%s/adb.sock", m->dir);
	snprintf(paths[1], sizeof paths[1], "%s/vnc.sock", m->dir);
	for (;;) {
		struct pollfd      fds[2] = { { m->relay_listener, POLLIN, 0 }, { m->vnc_listener, POLLIN, 0 } };
		struct sockaddr_un at = { .sun_family = AF_UNIX };
		int                client = -1;
		int                phone;
		int                which = 0;
		relay             *rl;
		pthread_t          thread;

		/* Until the machine is done, not when it starts ending: a kept
		 * phone's sync goes this way after. */
		pthread_mutex_lock(&m->lock);
		int over = m->done;
		pthread_mutex_unlock(&m->lock);

		if (over)
			break;
		/* adb's, and under (display vnc) the screen's: a VNC client at
		 * the machine's address, to qemu's socket. */
		if (poll(fds, m->vnc_listener >= 0 ? 2 : 1, 200) <= 0)
			continue;
		for (int i = 0; i < 2 && client < 0; i++)
			if (fds[i].fd >= 0 && (fds[i].revents & POLLIN)) {
				which = i;
				client = accept4(fds[i].fd, NULL, NULL, SOCK_CLOEXEC);
			}
		if (client < 0)
			continue;
		snprintf(at.sun_path, sizeof at.sun_path, "%.98s", paths[which]);
		phone = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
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
	return NULL;
}

static int write_proc(const char *path, const char *text)
{
	int    fd = open(path, O_WRONLY | O_CLOEXEC);
	size_t n = strlen(text);
	int    ok = fd >= 0 && write(fd, text, n) == (ssize_t)n;

	if (fd >= 0)
		close(fd);
	return ok ? 0 : -1;
}

/* The mobile tap's /30, as Cuttlefish's own host package gives instance N
 * one: its gateway 192.168.97.(4N-3), the phone's modem the next address,
 * its broadcast the last. launch_cvd reads the tap's address and broadcast
 * for the modem's data call, and refuses a broadcast that is the gateway
 * -- "Gateway and Broadcast addresses are the same", measured 2026-12-01 --
 * leaving the phone no network. */
static void mobile_net(int instance, int last_octet_offset, char *out, size_t cap)
{
	snprintf(out, cap, "192.168.97.%d", 4 * instance - 3 + last_octet_offset);
}

static int set_address(int sock, const char *name, unsigned long request, const char *address)
{
	struct ifreq        ifr;
	struct sockaddr_in *at = (struct sockaddr_in *)&ifr.ifr_addr;

	memset(&ifr, 0, sizeof ifr);
	snprintf(ifr.ifr_name, sizeof ifr.ifr_name, "%s", name);
	at->sin_family = AF_INET;
	if (inet_pton(AF_INET, address, &at->sin_addr) != 1)
		return -1;
	return ioctl(sock, request, &ifr);
}

/* A persistent tap the user owns, up: launch_cvd asks for its three by
 * name, and qemu opens those it is not given another way for. The mobile
 * one is given its /30 (`instance` nonzero). */
static int make_tap(const char *name, int instance)
{
	struct ifreq ifr;
	int          fd = open("/dev/net/tun", O_RDWR | O_CLOEXEC);
	int          sock;
	int          ok;

	if (fd < 0)
		return -1;
	memset(&ifr, 0, sizeof ifr);
	snprintf(ifr.ifr_name, sizeof ifr.ifr_name, "%s", name);
	ifr.ifr_flags = IFF_TAP | IFF_NO_PI;
	ok = ioctl(fd, TUNSETIFF, &ifr) == 0 && ioctl(fd, TUNSETOWNER, 0L) == 0 &&
	     ioctl(fd, TUNSETPERSIST, 1L) == 0;
	close(fd);
	if (!ok || (sock = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) < 0)
		return -1;
	if (instance > 0) {
		char gateway[32];
		char broadcast[32];

		mobile_net(instance, 0, gateway, sizeof gateway);
		mobile_net(instance, 2, broadcast, sizeof broadcast);
		ok = set_address(sock, name, SIOCSIFADDR, gateway) == 0 &&
		     set_address(sock, name, SIOCSIFNETMASK, "255.255.255.252") == 0 &&
		     set_address(sock, name, SIOCSIFBRDADDR, broadcast) == 0;
	}
	memset(&ifr, 0, sizeof ifr);
	snprintf(ifr.ifr_name, sizeof ifr.ifr_name, "%s", name);
	ok = ok && ioctl(sock, SIOCGIFFLAGS, &ifr) == 0;
	ifr.ifr_flags |= IFF_UP;
	ok = ok && ioctl(sock, SIOCSIFFLAGS, &ifr) == 0;
	close(sock);
	return ok ? 0 : -1;
}

static int link_up(const char *name)
{
	struct ifreq ifr;
	int          sock = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	int          ok;

	if (sock < 0)
		return -1;
	memset(&ifr, 0, sizeof ifr);
	snprintf(ifr.ifr_name, sizeof ifr.ifr_name, "%s", name);
	ok = ioctl(sock, SIOCGIFFLAGS, &ifr) == 0;
	ifr.ifr_flags |= IFF_UP;
	ok = ok && ioctl(sock, SIOCSIFFLAGS, &ifr) == 0;
	close(sock);
	return ok ? 0 : -1;
}

/* Inside the phone's namespace: relayed from adb.sock to launch_cvd's adb
 * at 127.0.0.1:6520 and the instance, each connection a process of its
 * own, until the launcher this is a child of ends. */
static void serve_adb(int listener, int instance, pid_t launcher)
{
	signal(SIGCHLD, SIG_IGN);
	if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0L, 0L, 0L) != 0 || getppid() != launcher)
		_exit(0);
	for (;;) {
		int                client = accept4(listener, NULL, NULL, SOCK_CLOEXEC);
		struct sockaddr_in at = { .sin_family = AF_INET,
		                          .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
		                          .sin_port = htons((uint16_t)(6520 + instance - 1)) };
		pid_t              one;

		if (client < 0)
			continue;
		if ((one = fork()) == 0) {
			relay *rl = malloc(sizeof *rl);
			int    phone = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);

			close(listener);
			if (rl == NULL || phone < 0 || connect(phone, (struct sockaddr *)&at, sizeof at) != 0)
				_exit(1);
			rl->from = client;
			rl->to   = phone;
			copy_both(rl);
			_exit(0);
		}
		close(client);
	}
}

/* This program again, as `cvd` in the machine's directory: launch_cvd
 * runs only as the child of a program of that name (run_launcher says
 * why). A hard link where it can be one, else a copy. */
static int place_waiter(const hull_machine *m)
{
	char    self[4200];
	char    to[4400];
	ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1u);
	int     in, out, ok = 1;
	char    buffer[65536];

	snprintf(to, sizeof to, "%s/cvd", m->dir);
	unlink(to);
	if (n > 0) {
		self[n] = '\0';
		if (link(self, to) == 0)
			return 0;
	}
	if ((in = open("/proc/self/exe", O_RDONLY | O_CLOEXEC)) < 0)
		return -1;
	if ((out = open(to, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0700)) < 0) {
		close(in);
		return -1;
	}
	for (ssize_t got; ok && (got = read(in, buffer, sizeof buffer)) != 0;)
		ok = got > 0 && write(out, buffer, (size_t)got) == got;
	close(in);
	if (close(out) != 0 || !ok) {
		unlink(to);
		return -1;
	}
	return 0;
}

static pid_t launcher_pid;

static void pass_signal(int sig)
{
	if (launcher_pid > 0)
		kill(launcher_pid, sig);
}

/* `hull --hull-cuttlefish-waiter BIN ARGS...`, run as `cvd`: BIN as its
 * child, which dies with it, passed SIGTERM, SIGINT and SIGHUP, and this
 * process's status its. */
int hull_cuttlefish_waiter(char **argv)
{
	int status;

	if (argv[0] == NULL)
		return 2;
	if ((launcher_pid = fork()) == 0) {
		if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0L, 0L, 0L) != 0)
			_exit(126);
		execv(argv[0], argv + 1);
		_exit(127);
	}
	if (launcher_pid < 0)
		return 126;
	signal(SIGTERM, pass_signal);
	signal(SIGINT, pass_signal);
	signal(SIGHUP, pass_signal);
	while (waitpid(launcher_pid, &status, 0) < 0)
		if (errno != EINTR)
			return 126;
	return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

/* launch_cvd run by `cvd`, this program again from the machine's
 * directory. Newer builds' launch_cvd -- 17087704's, measured 2026-12-04
 * -- reads its parent's /proc/PID/exe and, unless that is named cvd,
 * hands over to a `cvd` program that cuttlefish-base installs and its host
 * package does not carry ("execv(cvd) failed"). And from inside a user
 * namespace a parent outside it cannot be read at all ("Readlink ...
 * Permission denied"): the capability check wants the same user
 * namespace, or CAP_SYS_PTRACE in the parent's. So the parent is a
 * process of the phone's own namespace, run as `cvd`, its capabilities
 * dropped first, since the check also wants them to be a subset of
 * launch_cvd's, which has none. */
static void run_launcher(const hull_machine *m, const char *bin, const char *const *argv, char *const *envp)
{
	struct __user_cap_header_struct header = { _LINUX_CAPABILITY_VERSION_3, 0 };
	struct __user_cap_data_struct   none[2];
	const char                     *waiter[32];
	char                            self[4400];
	unsigned                        n = 0u;

	memset(none, 0, sizeof none);
	if (syscall(SYS_capset, &header, none) != 0)
		return;
	snprintf(self, sizeof self, "%s/cvd", m->dir);
	waiter[n++] = "cvd";
	waiter[n++] = "--hull-cuttlefish-waiter";
	waiter[n++] = bin;
	for (unsigned i = 0u; argv[i] != NULL && n < 31u; i++)
		waiter[n++] = argv[i];
	waiter[n] = NULL;
	execve(self, (char *const *)waiter, envp);
}

/* The phone's first process, never returning: its own user, mount and
 * network namespaces; /usr/lib/cuttlefish-common, /etc/group and qemu as
 * launch_cvd needs them; the taps; adb's relay; then back to the user's
 * own uid in a user namespace inside, and launch_cvd in the foreground. */
static void cuttlefish_child(hull_machine *m)
{
	long        uid = (long)getuid();
	long        gid = (long)getgid();
	char        text[8800];
	char        from[4400];
	char        to[4400];
	char        bin[4200];
	char        name[IFNAMSIZ];
	static const char *const taps[] = { "cvd-etap-%02d", "cvd-mtap-%02d", "cvd-wtap-%02d" };
	pid_t       self = getpid();
	int         listener;

#define DIE(what) do { dprintf(2, "hull: %s: %s\n", what, strerror(errno)); _exit(126); } while (0)
	if (unshare(CLONE_NEWUSER | CLONE_NEWNS | CLONE_NEWNET) != 0)
		DIE("namespaces for the phone");
	snprintf(text, sizeof text, "0 %ld 1\n", uid);
	if (write_proc("/proc/self/setgroups", "deny") != 0 || write_proc("/proc/self/uid_map", text) != 0)
		DIE("the phone's user namespace");
	snprintf(text, sizeof text, "0 %ld 1\n", gid);
	if (write_proc("/proc/self/gid_map", text) != 0)
		DIE("the phone's user namespace");
	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0)
		DIE("the phone's mount namespace");
	snprintf(text, sizeof text, "lowerdir=/usr/lib,upperdir=%s/ovl/upper,workdir=%s/ovl/work",
	         m->dir, m->dir);
	if (mount("overlay", "/usr/lib", "overlay", 0, text) != 0)
		DIE("/usr/lib/cuttlefish-common");
	snprintf(from, sizeof from, "%s/group", m->dir);
	if (mount(from, "/etc/group", NULL, MS_BIND, NULL) != 0)
		DIE("the phone's /etc/group");
	snprintf(from, sizeof from, "%s/bin/x86_64-linux-gnu/qemu/%s", m->cvd, cvd_qemu(m));
	snprintf(to, sizeof to, "%s/qemu-real", m->dir);
	if (mount(from, to, NULL, MS_BIND, NULL) != 0)
		DIE("qemu, beside its wrapper");
	snprintf(to, sizeof to, "%s/qemu-wrap", m->dir);
	if (mount(to, from, NULL, MS_BIND, NULL) != 0)
		DIE("qemu's wrapper");
	if (link_up("lo") != 0)
		DIE("the phone's loopback");
	for (unsigned i = 0u; i < sizeof taps / sizeof taps[0]; i++) {
		snprintf(name, sizeof name, taps[i], m->instance);
		if (make_tap(name, i == 1u ? m->instance : 0) != 0)
			DIE("a tap for the phone");
	}
	{
		struct sockaddr_un at = { .sun_family = AF_UNIX };

		snprintf(at.sun_path, sizeof at.sun_path, "%.90s/adb.sock", m->dir);
		unlink(at.sun_path);
		listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
		if (listener < 0 || bind(listener, (struct sockaddr *)&at, sizeof at) != 0 ||
		    listen(listener, 16) != 0)
			DIE("adb's socket into the phone");
	}
	pid_t helper = fork();

	if (helper == 0)
		serve_adb(listener, m->instance, self);
	if (helper < 0)
		DIE("adb's relay into the phone");
	close(listener);
	if (unshare(CLONE_NEWUSER) != 0)
		DIE("the user's own uid in the phone's namespace");
	snprintf(text, sizeof text, "%ld 0 1\n", uid);
	if (write_proc("/proc/self/setgroups", "deny") != 0 || write_proc("/proc/self/uid_map", text) != 0)
		DIE("the user's own uid in the phone's namespace");
	snprintf(text, sizeof text, "%ld 0 1\n", gid);
	if (write_proc("/proc/self/gid_map", text) != 0)
		DIE("the user's own gid in the phone's namespace");
	if (chdir(m->cvd) != 0)
		DIE("the Cuttlefish directory");
	{
		char        home[4400];
		char        tmp[4400];
		char        path[4200];
		char        user[300];
		char        instance[48];
		char        images[4200];
		char        gpu[64];
		char        memory[48];
		char        cpus[48];
		const char *path_env = getenv("PATH");
		const char *user_env = getenv("USER");
		char        host_out[4300];
		/* ANDROID_HOST_OUT the package: launch_cvd finds its host files
		 * there, and in HOME without it. */
		char       *envp[] = { home, tmp, path, user, host_out, NULL };
		const char *argv[24];
		unsigned    n = 0u;

		snprintf(home, sizeof home, "HOME=%s", m->home);
		snprintf(tmp, sizeof tmp, "TMPDIR=%s", m->tmp);
		snprintf(path, sizeof path, "PATH=%s", path_env != NULL ? path_env : "/usr/bin:/bin");
		snprintf(user, sizeof user, "USER=%s", user_env != NULL ? user_env : "user");
		snprintf(host_out, sizeof host_out, "ANDROID_HOST_OUT=%s", m->cvd);
		snprintf(bin, sizeof bin, "%s/bin/launch_cvd", m->cvd);
		snprintf(instance, sizeof instance, "--base_instance_num=%d", m->instance);
		snprintf(images, sizeof images, "--system_image_dir=%s", m->cvd);
		snprintf(gpu, sizeof gpu, "--gpu_mode=%s", m->gpu);
		argv[n++] = "launch_cvd";
		argv[n++] = "--daemon=false";
		argv[n++] = "--vm_manager=qemu_cli";
		argv[n++] = "--report_anonymous_usage_stats=n";
		argv[n++] = "--start_webrtc=false";
		/* The security chip: KeyMint, Gatekeeper and the OEM lock on the
		 * TPM 2.0 secure_env simulates, ms-tpm-20-ref, where launch_cvd
		 * would put KeyMint and Gatekeeper in software. Neither can attest
		 * a key on build 16968706: its remotely provisioned component
		 * refuses every certificate request, "HAL info not available",
		 * whichever KeyMint is chosen (project.md section 5.4). */
		argv[n++] = "--secure_hals=keymint,gatekeeper,oemlock";
		argv[n++] = m->direct ? "--resume=true" : "--resume=false";
		/* Under TCG the guest's own boot check gives up on a slow service
		 * -- "Dependencies not ready after 10 checks: Bluetooth", measured
		 * 2026-12-01 -- and launch_cvd stops a boot that would finish; the
		 * engine's boot limit judges instead. */
		if (m->tcg)
			argv[n++] = "--fail_fast=false";
		argv[n++] = instance;
		argv[n++] = images;
		argv[n++] = gpu;
		if (m->memory_mib != 0u) {
			snprintf(memory, sizeof memory, "--memory_mb=%lu", m->memory_mib);
			argv[n++] = memory;
		}
		if (m->cpus != 0u) {
			snprintf(cpus, sizeof cpus, "--cpus=%lu", m->cpus);
			argv[n++] = cpus;
		}
		if (m->width != 0u) {
			static char xres[32];
			static char yres[32];

			snprintf(xres, sizeof xres, "--x_res=%lu", m->width);
			snprintf(yres, sizeof yres, "--y_res=%lu", m->height);
			argv[n++] = xres;
			argv[n++] = yres;
		}
		if (m->density != 0u) {
			static char dpi[32];

			snprintf(dpi, sizeof dpi, "--dpi=%lu", m->density);
			argv[n++] = dpi;
		}
		argv[n] = NULL;
		run_launcher(m, bin, argv, envp);
		DIE("launch_cvd");
	}
#undef DIE
}

/* passt behind the phone's mobile tap, for (network nat): in the host's
 * namespace, for the one qemu that connects; the phone's address and its
 * gateway the modem's, so passt's NAT and its map of the gateway to the
 * host's loopback are the phone's. 0, or -1. */
static int start_passt(hull_machine *m)
{
	char  sock[4400];
	char  log[4400];
	char  phone[32];
	char  gateway[32];
	pid_t parent = getpid();

	mobile_net(m->instance, 1, phone, sizeof phone);
	mobile_net(m->instance, 0, gateway, sizeof gateway);
	snprintf(sock, sizeof sock, "%s/passt.sock", m->dir);
	snprintf(log, sizeof log, "%s/passt.log", m->dir);
	m->passt = fork();
	if (m->passt < 0)
		return -1;
	if (m->passt == 0) {
		int         null = open("/dev/null", O_RDONLY);
		int         out = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0600);
		const char *argv[] = { "passt", "-f", "-1", "-q", "-s", sock, "-a", phone, "-n", "30",
		                       "-g", gateway, NULL };

		if (null < 0 || out < 0 || dup2(null, 0) < 0 || dup2(out, 1) < 0 || dup2(out, 2) < 0 ||
		    prctl(PR_SET_PDEATHSIG, SIGKILL, 0L, 0L, 0L) != 0 || getppid() != parent)
			_exit(126);
		close_range(3u, ~0u, 0);
		execvp("passt", (char *const *)argv);
		_exit(127);
	}
	for (int i = 0; i < 100; i++) {
		struct timespec tick = { 0, 50000000L };
		struct stat     st;

		if (stat(sock, &st) == 0 && S_ISSOCK(st.st_mode))
			return 0;
		if (waitpid(m->passt, NULL, WNOHANG) == m->passt) {
			m->passt = 0;
			return -1;
		}
		nanosleep(&tick, NULL);
	}
	return -1;
}

static void end_passt(hull_machine *m)
{
	if (m->passt > 0) {
		kill(m->passt, SIGTERM);
		waitpid(m->passt, NULL, 0);
		m->passt = 0;
	}
}

static hull_status cuttlefish_start(hull_core *core, hull_machine *m, hull_error *error)
{
	char               log[4400];
	pid_t              parent = getpid();
	struct sockaddr_in at = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t          length = sizeof at;

	(void)core;
	m->server_port = free_port(15037, 15999, 1, 0, &m->port_claims[1]);
	if (m->server_port < 0)
		return fail(error, HULL_ERR_RUNTIME, "no free port for the phone's adb");
	if (take_instance(m) != 0)
		return fail(error, HULL_ERR_RUNTIME, "no Cuttlefish instance number is free: 64 phones "
		            "run, or their files under the runtime directory say so");
	m->relay_listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (m->relay_listener < 0 || bind(m->relay_listener, (struct sockaddr *)&at, sizeof at) != 0 ||
	    listen(m->relay_listener, 16) != 0 ||
	    getsockname(m->relay_listener, (struct sockaddr *)&at, &length) != 0)
		return fail(error, HULL_ERR_RUNTIME, "no loopback port for adb's way into the phone");
	m->relay_port = ntohs(at.sin_port);
	snprintf(m->serial, sizeof m->serial, "127.0.0.1:%d", m->relay_port);
	/* (display vnc): the screen at the machine's address, port 5900, as
	 * every engine serves VNC. */
	if (m->vnc) {
		struct sockaddr_in screen = { .sin_family = AF_INET, .sin_port = htons(5900) };
		int                one = 1;

		if (m->address[0] == '\0' || inet_pton(AF_INET, m->address, &screen.sin_addr) != 1)
			return fail(error, HULL_ERR_RUNTIME, "the plan gives the phone's screen no IPv4 address "
			            "to serve it at");
		m->vnc_listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
		if (m->vnc_listener >= 0)
			setsockopt(m->vnc_listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
		if (m->vnc_listener < 0 || bind(m->vnc_listener, (struct sockaddr *)&screen, sizeof screen) != 0 ||
		    listen(m->vnc_listener, 4) != 0)
			return fail(error, HULL_ERR_RUNTIME, "port 5900 at the machine's address is taken");
	}
	if (m->nat && start_passt(m) != 0)
		return fail(error, HULL_ERR_RUNTIME, "passt, the phone's way out under (network nat), "
		            "could not be started: is it installed?");
	/* launch_cvd's notice, in its own words, before the device starts: it
	 * prints it to a stdout that is a file here, so it would reach its log
	 * only as launch_cvd exits. */
	host->log(m->core, 2, "Cuttlefish's launch_cvd says: By using this Android Virtual Device, "
	          "you agree to Google Terms of Service (https://policies.google.com/terms). The "
	          "Google Privacy Policy (https://policies.google.com/privacy) describes how Google "
	          "handles information generated as you use Google Services.");
	snprintf(log, sizeof log, "%s/cuttlefish.log", m->dir);
	m->pid = fork();
	if (m->pid < 0)
		return fail(error, HULL_ERR_RUNTIME, "the phone could not be started");
	if (m->pid == 0) {
		int null = open("/dev/null", O_RDONLY);
		int out = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0600);

		if (null < 0 || out < 0 || dup2(null, 0) < 0 || dup2(out, 1) < 0 || dup2(out, 2) < 0 ||
		    setsid() < 0 || prctl(PR_SET_PDEATHSIG, SIGKILL, 0L, 0L, 0L) != 0 ||
		    getppid() != parent || prctl(PR_SET_NO_NEW_PRIVS, 1L, 0L, 0L, 0L) != 0)
			_exit(126);
		close_range(3u, ~0u, 0);
		cuttlefish_child(m);
		_exit(126);
	}
	if (pthread_create(&m->relay_thread, NULL, relay_adb, m) != 0)
		return fail(error, HULL_ERR_INTERNAL, "adb's relay could not start");
	m->relaying = 1;
	if (pthread_create(&m->reader, NULL, run_machine, m) != 0)
		return fail(error, HULL_ERR_INTERNAL, "the machine's thread could not start");
	m->reading = 1;
	host->on_state(m->core, m, "running");
	return HULL_OK;
}

static hull_status android_create(hull_core *core, hull_buf plan, hull_machine **out,
                                  hull_error *error)
{
	return create_machine(core, plan, out, error, EMULATOR);
}

static hull_status cuttlefish_create(hull_core *core, hull_buf plan, hull_machine **out,
                                     hull_error *error)
{
	return create_machine(core, plan, out, error, CUTTLEFISH);
}

static hull_status device_create(hull_core *core, hull_buf plan, hull_machine **out,
                                 hull_error *error)
{
	return create_machine(core, plan, out, error, DEVICE);
}

/* The phone held for this machine alone, by a lock in the user's runtime
 * directory: two tests on one phone are neither's. Named by the phone's
 * kernel's boot id, as adb has a phone on a cable and on the network under
 * two names, and emulated ones share a serial number; by adb's name where
 * it gives none. NULL, or why not. */
static const char *hold_device(hull_machine *m)
{
	const char *const boot_args[] = { "shell", "cat /proc/sys/kernel/random/boot_id", NULL };
	const char       *runtime = getenv("XDG_RUNTIME_DIR");
	char              path[4600];
	char              boot[64] = "";
	size_t            at;

	if (adb(m, boot, sizeof boot, boot_args) != 0)
		boot[0] = '\0';
	boot[strspn(boot, "0123456789abcdef-")] = '\0';
	snprintf(path, sizeof path, "%s/hull/phone-lock", runtime != NULL ? runtime : "");
	mkdir(path, 0700);
	at = strlen(path);
	snprintf(path + at, sizeof path - at, "/%s", strlen(boot) == 36u ? boot : m->serial);
	if ((m->held = open(path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600)) < 0)
		return "the phone's lock cannot be made in XDG_RUNTIME_DIR";
	if (flock(m->held, LOCK_EX | LOCK_NB) != 0) {
		close(m->held);
		m->held = -1;
		return "another machine has this phone: one at a time";
	}
	return NULL;
}

/* Whether adb has the phone, and answers for it; else what to do. */
static const char *find_device(hull_machine *m)
{
	static char       why[1200];
	const char *const connect_args[] = { "connect", m->serial, NULL };
	const char *const list_args[] = { "devices", NULL };
	char              list[4096] = "";
	char              others[600] = "";
	char             *line;
	char             *rest = list;
	char              state[32] = "";

	/* ADDRESS:PORT is adb's to connect to, and stays so after, as
	 * `adb connect` leaves it. */
	if (strchr(m->serial, ':') != NULL)
		adb(m, NULL, 0u, connect_args);
	if (adb(m, list, sizeof list, list_args) != 0)
		return "adb did not answer: `adb devices` says why";
	while ((line = strsep(&rest, "\n")) != NULL) {
		char *tab = strchr(line, '\t');

		if (tab == NULL)
			continue;
		*tab = '\0';
		if (strcmp(line, m->serial) == 0)
			snprintf(state, sizeof state, "%s", tab + 1);
		else
			snprintf(others + strlen(others), sizeof others - strlen(others), "%s%s",
			         others[0] != '\0' ? ", " : "", line);
	}
	if (strcmp(state, "device") == 0)
		return NULL;
	if (strcmp(state, "unauthorized") == 0)
		return "the phone has not allowed this computer: unlock it and answer \"Allow USB "
		       "debugging?\" there";
	if (strncmp(state, "no permissions", 14u) == 0)
		return "the phone is plugged in and not the user's to open: Debian's "
		       "android-sdk-platform-tools-common has the udev rules, and the user's group is "
		       "plugdev";
	if (state[0] != '\0')
		snprintf(why, sizeof why, "adb has the phone as \"%s\": unplug it and plug it in again, or "
		         "restart it", state);
	else
		snprintf(why, sizeof why, "adb has no phone %s: USB debugging is on in its Developer "
		         "options and it is plugged in, or `adb pair` and `adb connect` reach it over "
		         "the network; it has %s", m->serial, others[0] != '\0' ? others : "none");
	return why;
}

static hull_status device_start(hull_core *core, hull_machine *m, hull_error *error)
{
	const char *why = find_device(m);

	(void)core;
	if (why == NULL)
		why = hold_device(m);
	if (why != NULL)
		return fail(error, HULL_ERR_RUNTIME, why);
	if (pthread_create(&m->reader, NULL, run_machine, m) != 0)
		return fail(error, HULL_ERR_INTERNAL, "the machine's thread could not start");
	m->reading = 1;
	host->on_state(m->core, m, "running");
	return HULL_OK;
}

static hull_status android_start(hull_core *core, hull_machine *m, hull_error *error)
{
	if (m->cuttlefish)
		return cuttlefish_start(core, m, error);
	if (m->device)
		return device_start(core, m, error);
	/* The console port even, its adb the next, in the emulator's range. */
	m->console_port = free_port(5554, 5682, 2, 1, &m->port_claims[0]);
	m->server_port  = free_port(15037, 15999, 1, 0, &m->port_claims[1]);
	if (m->console_port < 0 || m->server_port < 0)
		return fail(error, HULL_ERR_RUNTIME, "no free port for the emulator or its adb");
	snprintf(m->serial, sizeof m->serial, "emulator-%d", m->console_port);
	if (m->camera != NULL) {
		char line[4400];

		snprintf(line, sizeof line, "its cameras see %s, as %s", m->camera,
		         camera_is_video(m->camera) ? "a video, played round" : "an image");
		host->log(m->core, 6, line);
	}
	if (m->ble_air != NULL || m->wifi_air != NULL) {
		const char *why = start_radio(m);

		if (why != NULL)
			return fail(error, HULL_ERR_RUNTIME, why);
	}
	/* A warm one is started by the machine's thread, which may have to make
	 * the state it starts from first. */
	if (!m->warm && launch_emulator(m, COLD) != 0) {
		end_radio(m);
		return fail(error, HULL_ERR_RUNTIME, "the emulator could not be started");
	}
	if (pthread_create(&m->reader, NULL, run_machine, m) != 0) {
		if (m->pid > 0) {
			kill(m->pid, SIGKILL);
			waitpid(m->pid, NULL, 0);
		}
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
		if (m->paused && m->cuttlefish) {
			int sig = SIGCONT;

			each_in_namespace(m, signal_one, &sig);
		} else if (m->paused && m->pid > 0)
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
	} else if (m->cuttlefish && m->pid > 0) {
		end_cuttlefish(m);
	} else if (m->pid > 0) {
		kill(m->pid, SIGKILL);
		waitpid(m->pid, NULL, 0);
	}
	if (m->relaying) {
		set_done(m);
		pthread_join(m->relay_thread, NULL);
		m->relaying = 0;
	}
	end_radio(m);
	if (m->relay_listener >= 0)
		close(m->relay_listener);
	if (m->vnc_listener >= 0)
		close(m->vnc_listener);
	end_passt(m);
	if (m->instance_lock[0] != '\0')
		unlink(m->instance_lock);
	if (m->held >= 0)
		close(m->held);
	remove_dir(m);
	release(m);
	return HULL_OK;
}

static void signal_stream(pid_t pid, int signum);

static hull_status android_signal(hull_core *core, hull_machine *m, hull_stream *stream,
                                  int signum, hull_error *error)
{
	(void)core;
	(void)error;
	if (stream != NULL) {
		signal_stream(stream->child, signum);
		return HULL_OK;
	}
	/* The command's, while one runs; else the phone's own -- the
	 * emulator, or each of Cuttlefish's processes -- as a PC's goes to
	 * its emulator: hull-gui's Power Off of a phone with no command had
	 * been told done and left it running. */
	pthread_mutex_lock(&m->lock);
	if (!m->done && m->shell > 0) {
		kill(m->shell, signum);
	} else if (!m->done && m->cuttlefish && m->netns[0] != '\0') {
		int sig = signum;

		each_in_namespace(m, signal_one, &sig);
	} else if (!m->done && m->pid > 0) {
		kill(m->pid, signum);
	} else if (!m->done && m->device) {
		m->stopping = 1;   /* no process is a real phone: the machine ends */
	}
	pthread_mutex_unlock(&m->lock);
	return HULL_OK;
}

/* The emulator stopped where it is, and let go on. */
static hull_status android_pause(hull_core *core, hull_machine *m, int paused, hull_error *error)
{
	int gone;

	(void)core;
	if (m->device)
		return fail(error, HULL_ERR_UNSUPPORTED, "a real phone is not paused");
	pthread_mutex_lock(&m->lock);
	if (m->cuttlefish && !m->done && m->netns[0] != '\0') {
		int sig = paused ? SIGSTOP : SIGCONT;

		each_in_namespace(m, signal_one, &sig);
		m->paused = paused;
		pthread_mutex_unlock(&m->lock);
		return HULL_OK;
	}
	gone = m->done || m->pid <= 0 || kill(m->pid, paused ? SIGSTOP : SIGCONT) != 0;
	if (!gone)
		m->paused = paused;
	pthread_mutex_unlock(&m->lock);
	return gone ? fail(error, HULL_ERR_GONE, "the machine is not running") : HULL_OK;
}

/* The stream's processes told: its child, which began a group of its own,
 * and what that started, a script of hull's own having adbs. A pid is a
 * moment, so it is seen to be a child of this process still, right before,
 * the thread reaping it on its own time. */
static void signal_stream(pid_t pid, int signum)
{
	char  path[64];
	char  line[512] = "";
	char *after;
	int   parent = 0;
	int   fd;

	snprintf(path, sizeof path, "/proc/%ld/stat", (long)pid);
	if (pid <= 0 || (fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return;
	if (read(fd, line, sizeof line - 1u) < 0)
		line[0] = '\0';
	close(fd);
	/* PID (NAME) STATE PARENT, a name being anything. */
	if ((after = strrchr(line, ')')) == NULL || sscanf(after + 1, " %*c %d", &parent) != 1 ||
	    parent != (int)getpid())
		return;
	kill(-pid, signum);
}

/* Both pipes handed on as they fill, then the command's status: the
 * stream's life. */
static void *deliver(void *arg)
{
	hull_stream *st = arg;
	int          fds[2] = { st->out, st->err };
	int          open_fds = st->err >= 0 ? 2 : 1;
	int          status = 0;

	for (int i = 0; i < 2; i++)
		if (fds[i] >= 0)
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
			} else if (got == 0 || (errno != EAGAIN && errno != EINTR)) {
				/* A terminal's master ends with EIO, its other side
				 * closed, where a pipe reads 0. */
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
 * on the screen is the phone's own `input tap X Y` and `input swipe`.
 * `widget [PACKAGE[/CLASS] [WxH]]` lists the apps' widgets, or stands one
 * on a home screen of hull's own till the next, or till `widget off`
 * gives the phone its launcher back. */
#define WIDGET "se.vibes.hull.widget"
#define WIDGET_LIMIT "90"       /* seconds for the widget's app to draw it */

/* Run on the host, as $1 adb, $2 the phone, $3 hull's home screen for it
 * (agent/phone_widget.java) and then the phone's shell with what it is to
 * run. The app comes with each asking, since a kept phone may have one of
 * another build, whose signature is another. */
static const char widget_host[] = {
	"adb=$1 phone=$2 apk=$3; shift 3; "
	"{ \"$adb\" -s \"$phone\" install -r \"$apk\" > /dev/null 2>&1 || "
	"{ \"$adb\" -s \"$phone\" uninstall " WIDGET " > /dev/null 2>&1; "
	"\"$adb\" -s \"$phone\" install \"$apk\" >&2; } || exit 1; }; "
	"exec \"$adb\" -s \"$phone\" \"$@\""
};

/* And in the phone, its words before it. The launcher there was is the
 * home again once hull's is gone, being the only one left, or by name
 * where there are several. */
static const char widget_script[] = {
	"was=/data/local/tmp/hull-widget.home; user=$(am get-current-user); "
	"if [ $# -eq 0 ]; then "
	"am broadcast --include-stopped-packages -n '" WIDGET "/.phone_widget$list' | "
	"sed -n 's/.*data=\"\\(.*\\)\"$/\\1/p' | tr ' ' '\\n'; "
	/* Unless it stands: with two launchers and none chosen Android asks. */
	"[ -e $was ] || pm uninstall " WIDGET " > /dev/null; exit; fi; "
	"off() { pm uninstall " WIDGET " > /dev/null; "
	"[ -s $was ] && cmd package set-home-activity --user $user \"$(cat $was)\" > /dev/null; "
	"rm -f $was; input keyevent HOME; }; "
	"[ \"$1\" = off ] && { off; exit; }; "
	"stands=; [ -e $was ] && stands=1; "
	"appwidget grantbind --package " WIDGET " --user $user; "
	"now=$(cmd package resolve-activity --brief --user $user -a android.intent.action.MAIN "
	"-c android.intent.category.HOME | tail -n 1); "
	"case $now in " WIDGET "/*) ;; android/*) : > $was ;; *) echo \"$now\" > $was ;; esac; "
	"cmd package set-home-activity --user $user '" WIDGET "/.phone_widget$home' > /dev/null; "
	"ask=$$-$(date +%s); "
	"am start -n '" WIDGET "/.phone_widget$home' --es widget \"$1\" ${2:+--es size \"$2\"} --es ask $ask "
	"> /dev/null 2>&1; n=0; said=; "
	"while [ $n -lt " WIDGET_LIMIT " ]; do "
	/* What it waits for is no answer yet, and the reason where none comes. */
	"said=$(logcat -d -v raw -s hull-widget | grep \"^$ask \" | tail -n 1); "
	"case $said in ''|*' waits: '*) ;; *) break ;; esac; sleep 1; n=$((n + 1)); done; "
	"case $said in *' ready '*) echo \"${said#* }\"; exit 0 ;; "
	"'') echo 'failed: the widget'\\''s app drew nothing in " WIDGET_LIMIT " s' >&2 ;; "
	"*) echo \"${said#* }\" >&2 ;; esac; [ \"$stands\" ] || off; exit 1"
};

/* `hull exec ID -- hotspot NAME [PASSWORD]` and `hotspot off`: the switch of
 * that name in the phone's Settings, by agent/phone_hotspot.java, pushed
 * with each asking. On the host, as $1 adb, $2 the phone, $3 the program and
 * then adb's shell with what it is to run. */
#define HOTSPOT "/data/local/tmp/hull-phone-hotspot.dex"
static const char hotspot_host[] = {
	"adb=$1 phone=$2 dex=$3; shift 3; "
	"said=$(\"$adb\" -s \"$phone\" push \"$dex\" " HOTSPOT " 2>&1) || { echo \"$said\" >&2; exit 1; }; "
	"exec \"$adb\" -s \"$phone\" \"$@\""
};

/* Why `hotspot` cannot be, or NULL. */
static const char *hotspot_refused(const hull_machine *m, char *const *words, unsigned count)
{
	size_t name = count > 1u ? strlen(words[1]) : 0u;
	size_t password = count > 2u ? strlen(words[2]) : 8u;
	long   api = strtol(m->api, NULL, 10); /* 0 for one without a number yet */

	if (m->device)
		return "a real phone's hotspot is its owner's: switch it on by hand";
	if (m->cuttlefish)
		return "a Cuttlefish phone's Wi-Fi is on no air of hull's, where nobody could join its hotspot: use "
		       "the Android emulator, (backend android-emulator)";
	if (api > 0 && api < 31)
		return "an Android before 12 has no switch for its hotspot that hull can reach: use an image of "
		       "android:31 or later";
	if (count < 2u || count > 3u || name < 1u || name > 32u || password < 8u || password > 63u)
		return "hotspot is `hotspot NAME PASSWORD`, WPA2 with 8 to 63 characters, `hotspot NAME`, open to all, "
		       "or `hotspot off`; a name has at most 32 bytes";
	return NULL;
}

/* `hull exec ID -- asleep SECONDS [doze]`: the phone laid down, its screen
 * off and off its charger, and its CPU asleep whenever Android lets it, by
 * the agent's program in it (agent/asleep.c), which holds the emulator's
 * wake lock but for that while. Then awake as it was. As root, which
 * Google's Play images do not give. */
#define ASLEEP "/data/local/tmp/hull-asleep"
#define ASLEEP_MARGIN "120"     /* seconds past the sleep for adb to be back */

/* In the phone, as $1 the seconds and $2 doze or nothing. By a program of
 * its own cgroup, since adbd's are all ended with it: adb's link is the
 * emulator's vsock, which a sleep of more than some seconds leaves dead at
 * its other end, so the device is let go and taken up again and adbd
 * started anew. After the sleep only: the phone's sensors are on it too,
 * and system_server, waiting for them, is ended by its watchdog. Its Wi-Fi's
 * radio likewise, whose driver takes up its queues nowhere but where it
 * begins, so it would hear nothing more; it joins its network again within
 * some seconds, which are waited for. What held the CPU awake is asked as
 * the sleep ends, before the screen is on. */
static const char asleep_script[] = {
	"for g in /sys/fs/cgroup /acct; do echo $$ > $g/cgroup.procs; done 2> /dev/null; "
	"w=/sys/class/net/wlan0/operstate; radio=$(cat $w); "
	"dumpsys battery unplug; input keyevent SLEEP; sleep 1; "
	"[ \"$2\" ] && dumpsys deviceidle force-idle deep; "
	"said=$(" ASLEEP " asleep $1 2>&1); code=$?; "
	/* A name may be a whole path of calls, as Google's apps give theirs. */
	"held=$(dumpsys power | sed -n \"s/^  PARTIAL_WAKE_LOCK *'\\([^']*\\)'.*/held awake by \\1/p\" | "
	"cut -c1-100 | sort -u); "
	"for d in mac80211_hwsim vmw_vsock_virtio_transport; do d=/sys/bus/virtio/drivers/$d; "
	"for v in $d/virtio*; do [ -e $v ] && { echo ${v##*/} > $d/unbind; echo ${v##*/} > $d/bind; }; done; done; "
	"setprop ctl.restart adbd; "
	"[ \"$2\" ] && dumpsys deviceidle unforce; "
	"dumpsys battery reset; input keyevent WAKEUP; wm dismiss-keyguard; "
	"n=0; while [ \"$radio\" = up ] && [ \"$(cat $w)\" != up ] && [ $n -lt 30 ]; do "
	"[ $((n % 5)) = 0 ] && cmd wifi start-scan; sleep 1; n=$((n + 1)); done; "
	"{ echo \"$code $said\"; [ \"$held\" ] && echo \"$held\"; } > " ASLEEP ".new; "
	"chmod 644 " ASLEEP ".new; mv " ASLEEP ".new " ASLEEP ".said"
};

/* `emu gsm data WORD` tells Android what its carrier says of mobile data,
 * and no more: the packets cross still, and roaming is not told an app,
 * Android taking a network of the SIM's own name for home. So in the phone,
 * as root, after the console's word: where data is barred nothing crosses
 * the modem's interface, and where it roams the carrier's own
 * configuration names the network one to be roamed on. $1 barred or not,
 * $2 roaming or not. */
static const char data_script[] = {
	"[ \"$(su 0 id -u 2> /dev/null)\" = 0 ] || { echo \"hull: this image gives no root: Android is told, "
	"and no more: what is sent still crosses, and roaming is not said\" >&2; exit 0; }; "
	"su 0 sh -c '" MODEM "for t in iptables ip6tables; do "
	"while $t -w -t raw -D PREROUTING -i $modem -j DROP; do :; done; "
	"while $t -w -t raw -D OUTPUT -o $modem -j DROP; do :; done; "
	"[ \"$1\" = barred ] || continue; "
	"$t -w -t raw -I PREROUTING -i $modem -j DROP; $t -w -t raw -I OUTPUT -o $modem -j DROP; "
	"done > /dev/null 2>&1; "
	"key=gsm_roaming_networks_string_array; "
	"net=$(getprop gsm.operator.numeric); net=${net%%,*}; "
	"[ \"$net\" ] || net=$(getprop gsm.sim.operator.numeric); net=${net%%,*}; "
	"now=$(cmd phone cc get-value $key); "
	"if [ \"$2\" = roaming ]; then cmd phone cc set-value $key \"$net\" > /dev/null; "
	"else case $now in *\"$net\"*) cmd phone cc set-value $key > /dev/null ;; esac; fi' "
	"sh \"$1\" \"$2\""
};

/* `emu network speed` and `emu network delay` say OK and keep the numbers,
 * which `emu network status` gives, and the packets go as before. So they are
 * put in force in the phone, as root, on its mobile data and its Wi-Fi: what
 * it sends delayed and at that rate by netem on each, and what it receives
 * through one interface of its own, at the other. $1 and $2 the bits a second
 * down and up, $3 and $4 the least and most milliseconds, 0 each for none. */
static const char slow_script[] = {
	"[ \"$(su 0 id -u 2> /dev/null)\" = 0 ] || { echo \"hull: this image gives no root, which the network's "
	"speed and delay are put in force by: they are only noted\" >&2; exit 0; }; "
	"su 0 sh -c 'down=$1 up=$2 least=$3 most=$4; " MODEM
	"for i in $modem wlan0; do tc filter del dev $i ingress prio 9; tc qdisc del dev $i root; done 2> /dev/null; "
	"ip link del hull-down 2> /dev/null; "
	"[ $((down + up + most)) -gt 0 ] || exit 0; "
	"[ $up -gt 0 ] || up=10000000000; "
	"set -e; "
	/* An Android 10's kernel has no such interface. */
	"if [ $down -gt 0 ] && ! ip link add hull-down type ifb 2> /dev/null; then down=0; "
	"echo \"hull: the kernel of this phone has nothing to slow what it receives by: what it sends alone is slowed\" "
	">&2; fi; "
	"if [ $down -gt 0 ]; then ip link set hull-down up; "
	"tc qdisc add dev hull-down root netem rate ${down}bit limit 200; fi; "
	"for i in $modem wlan0; do "
	"tc qdisc add dev $i root netem limit 200 delay $(((least + most) / 2))ms $(((most - least) / 2))ms rate ${up}bit; "
	"[ $down -gt 0 ] || continue; "
	"tc qdisc add dev $i clsact 2> /dev/null || true; "
	"tc filter add dev $i ingress prio 9 protocol all matchall action mirred egress redirect dev hull-down; "
	"done' sh \"$1\" \"$2\" \"$3\" \"$4\""
};

/* On the host, as $1 adb, $2 the phone, $3 the script above, and the
 * console's words: its own numbers, whatever they were said as. */
static const char slow_host[] = {
	"adb=$1 phone=$2 then=$3; shift 3; \"$adb\" -s \"$phone\" emu \"$@\" || exit; "
	"is=$(\"$adb\" -s \"$phone\" emu network status | tr -d \"\\r\" | "
	"sed -n \"s/.*\\(speed\\|latency\\): *\\([0-9][0-9]*\\) .*/\\2/p\" | tr \"\\n\" \" \"); "
	"set -- $is; [ $# -eq 4 ] || { echo \"hull: the console did not say the network's speed and delay\" >&2; exit 1; }; "
	"exec \"$adb\" -s \"$phone\" shell \"set -- $1 $2 $3 $4; $then\""
};

/* On the host, as $1 adb, $2 the phone, $3 the agent, $4 the script above,
 * $5 the seconds and $6 doze or nothing. adb forgets hull's forwards with
 * the link; accept_all makes them again. */
static const char asleep_host[] = {
	"adb=$1 phone=$2 agent=$3 script=$4 seconds=$5 doze=$6; "
	"on() { \"$adb\" -s \"$phone\" \"$@\" < /dev/null; }; "
	"[ \"$(on shell su 0 id -u 2> /dev/null)\" = 0 ] || { "
	"echo 'asleep: a phone is put to sleep as root, which this image gives nobody: Google'\\''s with Play "
	"do not, those without do' >&2; exit 1; }; "
	"said=$(on push \"$agent\" " ASLEEP " 2>&1) || { echo \"$said\" >&2; exit 1; }; "
	"printf '%s\\n' \"$script\" | \"$adb\" -s \"$phone\" shell 'cat > " ASLEEP ".sh' || exit 1; "
	"on shell \"chmod 755 " ASLEEP "; rm -f " ASLEEP ".said; "
	"su 0 setsid sh " ASLEEP ".sh $seconds $doze > /dev/null 2>&1 < /dev/null &\" || exit 1; "
	"sleep \"$seconds\"; n=0; said=; "
	"while [ $n -lt " ASLEEP_MARGIN " ]; do "
	"said=$(timeout --foreground 5 \"$adb\" -s \"$phone\" shell cat " ASLEEP ".said < /dev/null 2> /dev/null) && "
	"[ -n \"$said\" ] && break; said=; sleep 1; n=$((n + 1)); done; "
	"[ -n \"$said\" ] || { echo 'asleep: the phone did not answer adb within " ASLEEP_MARGIN " s of its "
	"sleep' >&2; exit 1; }; "
	"on shell rm -f " ASLEEP " " ASLEEP ".sh " ASLEEP ".said; "
	"echo \"${said#* }\"; exit \"${said%% *}\""
};

/* Why `asleep` cannot be, or NULL. */
static const char *asleep_refused(hull_machine *m, char *const *words, unsigned count)
{
	long  seconds = 0;
	char *end = NULL;
	int   runs;

	if (m->device)
		return "a real phone sleeps of itself: lay it down, off its cable";
	if (m->cuttlefish)
		return "a Cuttlefish phone's CPU is not put to sleep: use the Android emulator, "
		       "(backend android-emulator)";
	if (count >= 2u)
		seconds = strtol(words[1], &end, 10);
	if (count < 2u || count > 3u || end == words[1] || *end != '\0' || seconds < 1 || seconds > 86400 ||
	    (count == 3u && strcmp(words[2], "doze") != 0))
		return "asleep is `asleep SECONDS`, 1 to 86400, or `asleep SECONDS doze`, for Android's deep Doze";
	pthread_mutex_lock(&m->lock);
	runs = m->shell != 0;
	pthread_mutex_unlock(&m->lock);
	if (runs)
		return "the machine's command runs by the adb the sleep starts anew, and would end with it: "
		       "leave (command) out and run it by `hull exec`";
	if (m->heard != NULL)
		return "what (microphone FILE) plays into the phone would end with its sleep: leave it out";
	return NULL;
}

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
	char            env_store[9][4400];
	char           *envp[12];
	char            bin[4200];
	char            serial[SERIAL_MAX];
	const char     *argv[MAX_ARGS + 12u];
	unsigned        n = 0u;
	char            size[48];        /* `wm size`'s, as the phone folds */
	int             in[2];
	int             outp[2];
	int             errp[2];
	char           *widget = NULL;   /* hull-phone-widget.apk */
	char           *agent = NULL;    /* hull-agent, for `asleep` */
	char           *hotspot = NULL;  /* hull-phone-hotspot.dex */
	int             booted;
	int             saving;
	int             cols = 0;
	int             rows = 0;
	int             master = -1;
	int             slave = -1;

	/* `hull commit`'s (tree true): a phone's system is its images', not
	 * a tree of hull's to read, so it is refused for what it is rather
	 * than as an exec of nothing. */
	if (hull_sexpr_open(&doc, spec.data, spec.len, HULL_SEXPR_CANONICAL, NULL) == HULL_SEXPR_OK &&
	    hull_sexpr_first(&doc, &message) && hull_access_true(&doc, &message, "tree"))
		return fail(error, HULL_ERR_UNSUPPORTED,
		            "a phone's system is its images, not a tree hull commits: keep one with "
		            "(mutable direct), and put an app on it with pm install");
	if (hull_sexpr_open(&doc, spec.data, spec.len, HULL_SEXPR_CANONICAL, NULL) == HULL_SEXPR_OK &&
	    hull_sexpr_first(&doc, &message) && hull_access_find(&doc, &message, "argv", &argv_form)) {
		hull_access_terminal(&doc, &message, &cols, &rows);
		hull_sexpr_child(&doc, &argv_form, &word);
		while (count < MAX_ARGS && hull_sexpr_next(&doc, &word, &word))
			words[count++] = hull_access_text(&doc, &word);
	}
	pthread_mutex_lock(&m->lock);
	booted = m->booted && !m->done;
	saving = m->saving;
	pthread_mutex_unlock(&m->lock);
	if (count == 0u || !booted) {
		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		return count == 0u ? fail(error, HULL_ERR_UNSUPPORTED, "nothing was given to run") :
		       fail(error, HULL_ERR_BUSY, saving ? "the phone that runs like this one start warm from is "
		                                           "booted and saved first" : "the phone has not finished booting");
	}
	if (strcmp(words[0], "widget") == 0 && m->device) {
		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		return fail(error, HULL_ERR_UNSUPPORTED, "a real phone's home screen is its owner's: "
		            "put the widget there by hand");
	}
	if (strcmp(words[0], "widget") == 0 &&
	    (widget = phone_program("hull-phone-widget.apk")) == NULL) {
		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		return fail(error, HULL_ERR_UNSUPPORTED, "a widget is shown by hull-phone-widget.apk, and there "
		            "is none beside hull: `make` builds it where javac and an Android SDK's build-tools are");
	}
	if (strcmp(words[0], "hotspot") == 0) {
		const char *why = hotspot_refused(m, words, count);

		if (why == NULL && (hotspot = phone_program("hull-phone-hotspot.dex")) == NULL)
			why = "a phone's hotspot is switched by hull-phone-hotspot.dex, and there is none beside hull: "
			      "`make` builds it where javac and an Android SDK's build-tools are";
		if (why != NULL) {
			for (unsigned i = 0u; i < count; i++)
				free(words[i]);
			return fail(error, HULL_ERR_UNSUPPORTED, why);
		}
	}
	if (strcmp(words[0], "asleep") == 0) {
		const char *why = asleep_refused(m, words, count);

		if (why == NULL && (agent = phone_program("hull-agent")) == NULL)
			why = "a phone is put to sleep by hull-agent, and there is none beside hull";
		if (why != NULL) {
			for (unsigned i = 0u; i < count; i++)
				free(words[i]);
			return fail(error, HULL_ERR_UNSUPPORTED, why);
		}
	}
	snprintf(bin, sizeof bin, "%s", m->adb_bin);
	snprintf(serial, sizeof serial, "%s", m->serial);
	argv[n++] = "adb";
	argv[n++] = "-s";
	argv[n++] = serial;
	if (strcmp(words[0], "emu") == 0 && (m->cuttlefish || m->device)) {
		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		return fail(error, HULL_ERR_UNSUPPORTED, "`emu` is the Android emulator's console, which "
		            "only its phones have");
	}
	if (strcmp(words[0], "emu") == 0) {
		int shut = count > 1u && (strcmp(words[1], "fold") == 0 ||
		                          (count > 2u && strcmp(words[1], "posture") == 0 &&
		                           strcmp(words[2], "1") == 0));
		int data = count == 4u && strcmp(words[1], "gsm") == 0 && strcmp(words[2], "data") == 0;
		int carried = data && (strcmp(words[3], "home") == 0 || strcmp(words[3], "on") == 0 ||
		                       strcmp(words[3], "roaming") == 0);
		int barred = data && (strcmp(words[3], "denied") == 0 || strcmp(words[3], "off") == 0 ||
		                      strcmp(words[3], "unregistered") == 0 || strcmp(words[3], "searching") == 0);
		int moves = count > 1u && (strcmp(words[1], "fold") == 0 || strcmp(words[1], "unfold") == 0 ||
		                           strcmp(words[1], "posture") == 0);

		/* The hinge moved, Android is told its posture; the display is
		 * then the outer screen's size or the inner one's, which the
		 * emulator leaves to its window, and this has none. */
		if (moves && m->fold_width != 0u) {
			show_screen(m, shut, size, sizeof size);
			snprintf(bin, sizeof bin, "/bin/sh");
			n = 0u;
			argv[n++] = "sh";
			argv[n++] = "-c";
			argv[n++] = "adb=$1 phone=$2 size=$3; shift 3; \"$adb\" -s \"$phone\" emu \"$@\" && "
			            "exec \"$adb\" -s \"$phone\" shell wm size \"$size\"";
			argv[n++] = "sh";
			argv[n++] = m->adb_bin;
			argv[n++] = serial;
			argv[n++] = size;
		} else if (carried || barred) {
			if ((line = malloc(sizeof data_script + 64u)) == NULL) {
				for (unsigned i = 0u; i < count; i++)
					free(words[i]);
				free(widget);
				free(agent);
				free(hotspot);
				return fail(error, HULL_ERR_INTERNAL, "out of memory");
			}
			snprintf(line, sizeof data_script + 64u, "set -- %s %s; %s", carried ? "carried" : "barred",
			         strcmp(words[3], "roaming") == 0 ? "roaming" : "home", data_script);
			snprintf(bin, sizeof bin, "/bin/sh");
			n = 0u;
			argv[n++] = "sh";
			argv[n++] = "-c";
			argv[n++] = "adb=$1 phone=$2 then=$3; shift 3; \"$adb\" -s \"$phone\" emu \"$@\" && "
			            "exec \"$adb\" -s \"$phone\" shell \"$then\"";
			argv[n++] = "sh";
			argv[n++] = m->adb_bin;
			argv[n++] = serial;
			argv[n++] = line;
		} else if (count == 4u && strcmp(words[1], "network") == 0 &&
		           (strcmp(words[2], "speed") == 0 || strcmp(words[2], "delay") == 0)) {
			snprintf(bin, sizeof bin, "/bin/sh");
			n = 0u;
			argv[n++] = "sh";
			argv[n++] = "-c";
			argv[n++] = slow_host;
			argv[n++] = "sh";
			argv[n++] = m->adb_bin;
			argv[n++] = serial;
			argv[n++] = slow_script;
		} else {
			argv[n++] = "emu";
		}
		for (unsigned i = 1u; i < count; i++)
			argv[n++] = words[i];
	} else if (agent != NULL) {
		snprintf(bin, sizeof bin, "/bin/sh");
		n = 0u;
		argv[n++] = "sh";
		argv[n++] = "-c";
		argv[n++] = asleep_host;
		argv[n++] = "sh";
		argv[n++] = m->adb_bin;
		argv[n++] = serial;
		argv[n++] = agent;
		argv[n++] = asleep_script;
		argv[n++] = words[1];
		argv[n++] = count > 2u ? words[2] : "";
	} else {
		size_t at = 0u;

		if ((line = malloc(65536u)) == NULL) {
			for (unsigned i = 0u; i < count; i++)
				free(words[i]);
			free(widget);
			free(agent);
			free(hotspot);
			return fail(error, HULL_ERR_INTERNAL, "out of memory");
		}
		line[0] = '\0';
		if (widget != NULL)
			at += (size_t)snprintf(line, 65536u, "set --");
		/* Android 13 to 15 refuse it to the shell, whose package holds
		 * the permission all the same, and not to root. */
		if (hotspot != NULL)
			at += (size_t)snprintf(line, 65536u, "CLASSPATH=" HOTSPOT " exec "
			                       "$([ $(getprop ro.build.version.sdk) -lt 36 ] && "
			                       "[ \"$(su 0 id -u 2> /dev/null)\" = 0 ] && echo su 0) "
			                       "app_process / phone_hotspot%s",
			                       count == 2u && strcmp(words[1], "off") == 0 ? "" : " on");
		for (unsigned i = widget != NULL || hotspot != NULL ? 1u : 0u; i < count; i++) {
			if (at > 0u && at + 1u < 65536u)
				line[at++] = ' ';
			quote(line, 65536u, &at, words[i]);
		}
		if (widget != NULL && at + sizeof widget_script + 2u < 65536u)
			snprintf(line + at, 65536u - at, "; %s", widget_script);
		if (widget != NULL || hotspot != NULL) {
			snprintf(bin, sizeof bin, "/bin/sh");
			n = 0u;
			argv[n++] = "sh";
			argv[n++] = "-c";
			argv[n++] = widget != NULL ? widget_host : hotspot_host;
			argv[n++] = "sh";
			argv[n++] = m->adb_bin;
			argv[n++] = serial;
			argv[n++] = widget != NULL ? widget : hotspot;
		}
		/* With a terminal asked for, `hull exec -t` and the door's
		 * shell, the phone's own: adb's -t, adb on a terminal here. */
		argv[n++] = "shell";
		argv[n++] = cols > 0 ? "-t" : "-T";
		argv[n++] = "--";
		argv[n++] = line;
	}
	argv[n] = NULL;
	if ((st = calloc(1u, sizeof *st)) == NULL) {
		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		free(line);
		free(widget);
		free(agent);
		free(hotspot);
		return fail(error, HULL_ERR_INTERNAL, "out of memory");
	}
	st->machine = m;
	st->core    = core;
	st->tty = -1;
	if (cols > 0) {
		/* A terminal: adb's stdin, stdout and stderr its other side, its
		 * controlling terminal, so adb gives the phone's shell one of the
		 * same size and passes on a change of it. */
		struct winsize size = { .ws_row = (unsigned short)rows, .ws_col = (unsigned short)cols };
		char           name[64];

		master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
		if (master < 0 || grantpt(master) != 0 || unlockpt(master) != 0 ||
		    ptsname_r(master, name, sizeof name) != 0 ||
		    (slave = open(name, O_RDWR | O_NOCTTY | O_CLOEXEC)) < 0 ||
		    ioctl(master, TIOCSWINSZ, &size) != 0 || (in[1] = fcntl(master, F_DUPFD_CLOEXEC, 0)) < 0) {
			if (slave >= 0)
				close(slave);
			if (master >= 0)
				close(master);
			for (unsigned i = 0u; i < count; i++)
				free(words[i]);
			free(line);
			free(widget);
			free(agent);
			free(hotspot);
			free(st);
			return fail(error, HULL_ERR_RUNTIME, "a terminal for the command could not be made");
		}
	} else if (pipe2(in, O_CLOEXEC) != 0 || pipe2(outp, O_CLOEXEC) != 0 ||
	           pipe2(errp, O_CLOEXEC) != 0) {
		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		free(line);
		free(widget);
		free(agent);
		free(hotspot);
		free(st);
		return fail(error, HULL_ERR_RUNTIME, "pipes for the command could not be made");
	}
	child_env(m, envp, env_store);
	st->child = fork();
	if (st->child == 0) {
		if (slave >= 0) {
			if (setsid() < 0 || ioctl(slave, TIOCSCTTY, 0) != 0)
				_exit(126);
			dup2(slave, 0);
			dup2(slave, 1);
			dup2(slave, 2);
		} else {
			setpgid(0, 0);
			dup2(in[0], 0);
			dup2(outp[1], 1);
			dup2(errp[1], 2);
		}
		execve(bin, (char *const *)argv, envp);
		_exit(127);
	}
	/* Here too, or a close right after would find no group to end. */
	if (st->child > 0 && slave < 0)
		setpgid(st->child, st->child);
	for (unsigned i = 0u; i < count; i++)
		free(words[i]);
	free(line);
	free(widget);
	free(agent);
	free(hotspot);
	if (slave >= 0) {
		close(slave);
		st->to  = in[1];
		st->out = master;
		st->err = -1;
		st->tty = master;
	} else {
		close(in[0]);
		close(outp[1]);
		close(errp[1]);
		st->to  = in[1];
		st->out = outp[0];
		st->err = errp[0];
	}
	if (st->child < 0 || pthread_create(&st->thread, NULL, deliver, st) != 0) {
		if (st->child > 0) {
			kill(st->child, SIGKILL);
			waitpid(st->child, NULL, 0);
		}
		close(st->to);
		close(st->out);
		if (st->err >= 0)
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

/* A terminal's new size, which adb passes to the phone's: the master's,
 * read by adb as its controlling terminal's, SIGWINCH telling it. */
static hull_status android_resize(hull_core *core, hull_stream *st, int rows, int cols,
                                  hull_error *error)
{
	struct winsize size = { .ws_row = (unsigned short)rows, .ws_col = (unsigned short)cols };

	(void)core;
	if (st == NULL || st->tty < 0)
		return fail(error, HULL_ERR_UNSUPPORTED, "the command has no terminal");
	if (ioctl(st->tty, TIOCSWINSZ, &size) != 0)
		return fail(error, HULL_ERR_GONE, "the command has ended");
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
	signal_stream(st->child, SIGTERM);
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
	if (m->device)
		return fail(error, HULL_ERR_UNSUPPORTED, "a real phone's processes are not this host's: "
		            "`hull exec ID -- dumpsys cpuinfo`, or meminfo, has its own");
	memset(&usage, 0, sizeof usage);
	pthread_mutex_lock(&m->lock);
	if (m->cuttlefish && !m->done && m->netns[0] != '\0') {
		each_in_namespace(m, count_one, &usage);
		ok = 1;
	} else {
		ok = !m->done && m->pid > 0 && hull_usage_add(m->pid, &usage) != 0;
	}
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
	{ "memory",             HULL_SUP_NATIVE,   "the device's RAM, hw.ramSize, at least 1G; 4G where not given", NULL },
	{ "cpus",               HULL_SUP_NATIVE,   "the device's cores, hw.cpu.ncore; 4 where not given", NULL },
	{ "mobile.gpu.auto",    HULL_SUP_NATIVE,
	  "the host's GPU where the run has an X display and a render node is open to the user, "
	  "else software", NULL },
	{ "mobile.gpu.host",    HULL_SUP_NATIVE,
	  "the host's GPU, by the emulator's OpenGL ES and Vulkan translators, through the "
	  "run's X display, no window drawn on it unless (display window): refused where DISPLAY "
	  "is not set", NULL },
	{ "mobile.gpu.software", HULL_SUP_NATIVE, "SwiftShader, on the host's CPU", NULL },
	{ "mobile.accel.auto",  HULL_SUP_NATIVE,   "KVM, which the emulator needs", NULL },
	{ "mobile.accel.kvm",   HULL_SUP_NATIVE,   "KVM, which the emulator needs", NULL },
	{ "mobile.accel.tcg",   HULL_SUP_REJECTED, "the emulator runs x86_64 images under KVM only", NULL },
	{ "mobile.state.path",  HULL_SUP_NATIVE,
	  "the device's own directory, its data kept there under (mutable direct)", NULL },
	{ "mobile.width",       HULL_SUP_NATIVE, "the screen's, hw.lcd.width; 1080 where not given", NULL },
	{ "mobile.height",      HULL_SUP_NATIVE, "the screen's, hw.lcd.height; 2400 where not given", NULL },
	{ "mobile.density",     HULL_SUP_NATIVE, "the screen's dots per inch, hw.lcd.density; 420", NULL },
	{ "mobile.fold",        HULL_SUP_EMULATED,
	  "a hinge and its postures, the outer screen a part of the one display: `hull exec ID -- "
	  "emu fold` and `emu unfold`", NULL },
	{ "mobile.microphone.silence", HULL_SUP_NATIVE, "a microphone that hears nothing", NULL },
	{ "mobile.microphone.tone", HULL_SUP_NATIVE,
	  "a steady one without end, 200 to 300 Hz, made by the phone's sound driver", NULL },
	{ "mobile.start.cold", HULL_SUP_NATIVE, "each run boots Android", NULL },
	{ "mobile.start.warm", HULL_SUP_NATIVE,
	  "the first run boots a phone and saves it; it and every later one of the same image, "
	  "emulator and settings begin from there, by the emulator's own snapshot, each run's writes its "
	  "own", NULL },
	{ "mobile.microphone.path", HULL_SUP_EMULATED,
	  "a WAV file, 16-bit and mono or stereo, from its beginning at each recording and played "
	  "round: given by Android's audio policy to every app that records, in place of the sound "
	  "card's input, whose route an app sees as a remote submix", NULL },
	{ "mobile.camera.path", HULL_SUP_NATIVE,
	  "an image, or a video played round, as both cameras' frames: the emulator's imagefile: "
	  "and videofile:", NULL },
	{ "mobile.speaker.path", HULL_SUP_NATIVE,
	  "a WAV file of what the phone played, 44.1 kHz stereo, silence while it plays nothing left "
	  "out", NULL },
	{ "volumes",            HULL_SUP_EMULATED,
	  "copies, not shares: pushed into the phone once it has booted, a rw volume's guest "
	  "pulled back over its host when the command ends; nothing deleted in either", NULL },
	{ "ports",              HULL_SUP_EMULATED,
	  "TCP at the machine's address, relayed to adb's forward into the phone once it has "
	  "booted; UDP refused", NULL },
	{ "network.nat",        HULL_SUP_NATIVE,
	  "the emulator's own user network: the phone reaches out, the host is 10.0.2.2", NULL },
	{ "network.none",       HULL_SUP_EMULATED,
	  "its mobile data off, and its Wi-Fi unless that is on an air, once it has booted, which it does with a "
	  "network; as root nothing crosses them, in an image that has one", NULL },
	{ "bluetooth.air",      HULL_SUP_EMULATED,
	  "the phone's Bluetooth LE by hull's controller in place of the emulator's netsimd, on the named air with "
	  "the vms' and the boards': advertising, scanning, connections and pairing, heard by the air's table; "
	  "classic Bluetooth hears nobody", NULL },
	{ "wifi.air",           HULL_SUP_EMULATED,
	  "the phone's Wi-Fi on the named air with the vms' and the boards' in place of the emulator's own access "
	  "point, each frame heard at the signal the air's table gives; its mobile data is its way out until it joins one",
	  NULL },
	{ "wifi.radios",        HULL_SUP_NATIVE, "1, as a phone has", NULL },
	{ "place",              HULL_SUP_NATIVE,
	  "where the phone begins on its radios' airs, and how it walks", NULL },
	{ "display.window",     HULL_SUP_NATIVE,
	  "the emulator's own window on the run's X display, its touch the mouse's", NULL },
	{ "security.no_new_privs", HULL_SUP_NATIVE, "set on the emulator", NULL },
	{ "on_disconnect.stop", HULL_SUP_NATIVE,   NULL, NULL },
	{ "on_disconnect.keep", HULL_SUP_EMULATED,
	  "held by the core past its frontend's end; not past the core's own, the emulator being its child", NULL },
	{ "hostname",           HULL_SUP_EMULATED, "the machine's name to hull; the phone's own is its "
	  "build's", NULL },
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
	.resize      = android_resize,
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

/* Cuttlefish, AOSP's virtual device: the mobile class's second engine. */
static const hull_cap_entry cuttlefish_entries[] = {
	{ "source.cuttlefish.overlay", HULL_SUP_NATIVE,
	  "a Cuttlefish host package and its device's images unpacked into one directory, "
	  "cuttlefish:DIR; the phone's data is its machine's, gone with it", NULL },
	{ "source.cuttlefish.direct",  HULL_SUP_NATIVE,
	  "the phone's data kept between runs in (tuning (mobile (state DIR))), launch_cvd's "
	  "working tree, resumed", NULL },
	{ "projection.bind",    HULL_SUP_NATIVE,   "nothing projected: the images are the source's",
	  NULL },
	{ "writeback.none",     HULL_SUP_NATIVE,   NULL, NULL },
	{ "command",            HULL_SUP_NATIVE,
	  "by adb shell once Android has booted, its stdout and stderr the run's, its exit status "
	  "the run's end; with none, the phone runs until it is stopped", NULL },
	{ "workdir",            HULL_SUP_EMULATED, "a cd in the shell line, as adb shell starts in /",
	  NULL },
	{ "env",                HULL_SUP_EMULATED, "NAME=value before the command in the shell line",
	  NULL },
	{ "memory",             HULL_SUP_NATIVE,   "launch_cvd's --memory_mb, at least 1G", NULL },
	{ "cpus",               HULL_SUP_NATIVE,   "launch_cvd's --cpus", NULL },
	{ "mobile.gpu.auto",    HULL_SUP_NATIVE,   "launch_cvd's own --gpu_mode=auto", NULL },
	{ "mobile.gpu.host",    HULL_SUP_REJECTED,
	  "not yet: Cuttlefish's host GPU modes draw for its WebRTC display, which hull does not "
	  "show", NULL },
	{ "mobile.gpu.software", HULL_SUP_NATIVE,  "SwiftShader in the guest, --gpu_mode=guest_swiftshader",
	  NULL },
	{ "mobile.accel.auto",  HULL_SUP_NATIVE,
	  "KVM where /dev/kvm is open to the user, MOVBE emulated by KVM where the host lacks it; "
	  "else TCG", NULL },
	{ "mobile.accel.kvm",   HULL_SUP_NATIVE,   "KVM: refused without /dev/kvm", NULL },
	{ "mobile.accel.tcg",   HULL_SUP_NATIVE,
	  "qemu's TCG, its max CPU less AVX (tcg.h): MOVBE kept, at a tenth the speed",
	  NULL },
	{ "mobile.state.path",  HULL_SUP_NATIVE,
	  "launch_cvd's working tree, its data kept there under (mutable direct)", NULL },
	{ "mobile.width",       HULL_SUP_NATIVE, "launch_cvd's --x_res; its 720 where not given", NULL },
	{ "mobile.height",      HULL_SUP_NATIVE, "launch_cvd's --y_res; its 1280 where not given", NULL },
	{ "mobile.density",     HULL_SUP_NATIVE, "launch_cvd's --dpi; its 320 where not given", NULL },
	{ "mobile.fold",        HULL_SUP_REJECTED, "not yet: the android-emulator engine's phones fold",
	  NULL },
	{ "mobile.start.cold", HULL_SUP_NATIVE, "each run boots Android", NULL },
	{ "mobile.start.warm", HULL_SUP_REJECTED,
	  "not yet: the android-emulator engine's phones start so", NULL },
	{ "mobile.speaker.path", HULL_SUP_REJECTED,
	  "not yet: the android-emulator engine's phones play to a file", NULL },
	{ "mobile.microphone.silence", HULL_SUP_REJECTED, "not yet: its sound is launch_cvd's", NULL },
	{ "mobile.microphone.tone", HULL_SUP_REJECTED,
	  "not yet: the android-emulator engine's phones hear one", NULL },
	{ "mobile.microphone.path", HULL_SUP_EMULATED,
	  "as the android-emulator engine's: given by Android's audio policy in place of its sound "
	  "card's input", NULL },
	{ "mobile.camera.path", HULL_SUP_REJECTED,
	  "not yet: the android-emulator engine's phones see a file", NULL },
	{ "volumes",            HULL_SUP_EMULATED,
	  "copies, not shares: pushed into the phone once it has booted, a rw volume's guest "
	  "pulled back over its host when the command ends; nothing deleted in either", NULL },
	{ "ports",              HULL_SUP_EMULATED,
	  "TCP at the machine's address, relayed to adb's forward into the phone once it has "
	  "booted; UDP refused", NULL },
	{ "network.nat",        HULL_SUP_NATIVE,
	  "passt behind the phone's cellular data, the modem's call on its mobile tap; the gateway "
	  "is the host's loopback", NULL },
	{ "network.none",       HULL_SUP_NATIVE,
	  "its taps in a network namespace of its own, leading nowhere", NULL },
	{ "display.vnc",        HULL_SUP_NATIVE,
	  "qemu's VNC of the phone's virtio-gpu screen, its mouse and keyboard the phone's, at the "
	  "machine's address, port 5900", NULL },
	{ "security.no_new_privs", HULL_SUP_NATIVE, "set on launch_cvd", NULL },
	{ "on_disconnect.stop", HULL_SUP_NATIVE,   NULL, NULL },
	{ "on_disconnect.keep", HULL_SUP_EMULATED,
	  "held by the core past its frontend's end; not past the core's own, launch_cvd being its child", NULL },
	{ "hostname",           HULL_SUP_EMULATED, "the machine's name to hull; the phone's own is its "
	  "build's", NULL },
	{ NULL,                 HULL_SUP_NATIVE,   NULL, NULL },
};

static const hull_capabilities cuttlefish_caps = {
	.struct_size    = sizeof (hull_capabilities),
	.engine_name    = "cuttlefish",
	.engine_version = "0.1",
	.classes        = classes,
	.entries        = cuttlefish_entries,
	.media_types    = NULL,
	.migration      = HULL_MIG_PINNED,
	.arches         = arches,
	.requires_root  = 0,
};

static const hull_engine_ops cuttlefish_ops = {
	.struct_size = sizeof (hull_engine_ops),
	.create      = cuttlefish_create,
	.start       = android_start,
	.stop        = android_stop,
	.destroy     = android_destroy,
	.signal      = android_signal,
	.exec        = android_exec,
	.stream_write = android_stream_write,
	.stream_eof  = android_stream_eof,
	.stream_close = android_stream_close,
	.resize      = android_resize,
	.stats       = android_stats,
	.pause       = android_pause,
};

static const hull_engine cuttlefish_engine = {
	.struct_size = sizeof (hull_engine),
	.abi_major   = HULL_ABI_MAJOR,
	.abi_minor   = HULL_ABI_MINOR,
	.caps        = &cuttlefish_caps,
	.ops         = &cuttlefish_ops,
};

const hull_engine *hull_engine_cuttlefish(const hull_host_ops *host_ops)
{
	if (host_ops != NULL)
		host = host_ops;
	return &cuttlefish_engine;
}

/* A phone that is one: the mobile class's third engine. */
static const hull_cap_entry device_entries[] = {
	{ "source.phone.direct", HULL_SUP_NATIVE,
	  "a phone plugged in or on the network, phone:SERIAL as `adb devices` has it; what is done "
	  "to it stays done", NULL },
	{ "source.phone.overlay", HULL_SUP_REJECTED,
	  "a real phone keeps what is done to it, and hull cannot put it back: the file says so, "
	  "(mutable direct)", NULL },
	{ "projection.bind",    HULL_SUP_NATIVE,   "nothing projected: the phone is as it is", NULL },
	{ "writeback.none",     HULL_SUP_NATIVE,   NULL, NULL },
	{ "command",            HULL_SUP_NATIVE,
	  "by adb shell, its stdout and stderr the run's, its exit status the run's end, and ended "
	  "in the phone if the run is stopped; with none, the phone is held until the run is stopped",
	  NULL },
	{ "workdir",            HULL_SUP_EMULATED, "a cd in the shell line, as adb shell starts in /",
	  NULL },
	{ "env",                HULL_SUP_EMULATED, "NAME=value before the command in the shell line",
	  NULL },
	{ "mobile.gpu.auto",    HULL_SUP_NATIVE,   "the phone's own", NULL },
	{ "mobile.gpu.host",    HULL_SUP_REJECTED, "the phone has a GPU of its own", NULL },
	{ "mobile.gpu.software", HULL_SUP_REJECTED, "the phone has a GPU of its own", NULL },
	{ "mobile.accel.auto",  HULL_SUP_NATIVE,   "nothing is emulated", NULL },
	{ "mobile.accel.kvm",   HULL_SUP_REJECTED, "nothing is emulated", NULL },
	{ "mobile.accel.tcg",   HULL_SUP_REJECTED, "nothing is emulated", NULL },
	{ "mobile.state.path",  HULL_SUP_REJECTED, "the phone's data is in the phone", NULL },
	{ "mobile.width",       HULL_SUP_REJECTED, "the phone's screen is what it is", NULL },
	{ "mobile.height",      HULL_SUP_REJECTED, "the phone's screen is what it is", NULL },
	{ "mobile.density",     HULL_SUP_REJECTED, "the phone's screen is what it is", NULL },
	{ "mobile.fold",        HULL_SUP_REJECTED, "a phone folds in the hand", NULL },
	{ "mobile.start.cold", HULL_SUP_NATIVE, "the phone is on as it is", NULL },
	{ "mobile.start.warm", HULL_SUP_REJECTED, "the phone is on as it is: nothing of it is saved", NULL },
	{ "mobile.speaker.path", HULL_SUP_REJECTED, "the phone plays to the room it is in", NULL },
	{ "mobile.microphone.silence", HULL_SUP_REJECTED, "the phone hears the room it is in", NULL },
	{ "mobile.microphone.tone", HULL_SUP_REJECTED, "the phone hears the room it is in", NULL },
	{ "mobile.microphone.path", HULL_SUP_REJECTED, "the phone hears the room it is in", NULL },
	{ "mobile.camera.path", HULL_SUP_REJECTED, "the phone sees what is before it", NULL },
	{ "memory",             HULL_SUP_REJECTED, "the phone has the memory it has", NULL },
	{ "cpus",               HULL_SUP_REJECTED, "the phone has the cores it has", NULL },
	{ "volumes",            HULL_SUP_EMULATED,
	  "copies, not shares: pushed into the phone, a rw volume's guest pulled back over its host "
	  "when the command ends; nothing deleted in either, so what is pushed stays in the phone",
	  NULL },
	{ "ports",              HULL_SUP_EMULATED,
	  "TCP at the machine's address, relayed to adb's forward into the phone; UDP refused", NULL },
	{ "network.nat",        HULL_SUP_NATIVE,   "the phone's own network, as it is", NULL },
	{ "network.none",       HULL_SUP_REJECTED, "the phone's network is its owner's", NULL },
	{ "security.no_new_privs", HULL_SUP_EMULATED,
	  "nothing of the machine runs on this host but adb; in the phone, as Android has it", NULL },
	{ "on_disconnect.stop", HULL_SUP_NATIVE,   NULL, NULL },
	{ "on_disconnect.keep", HULL_SUP_REJECTED, "not yet", NULL },
	{ "hostname",           HULL_SUP_EMULATED, "the machine's name to hull; the phone's own is its "
	  "owner's", NULL },
	{ NULL,                 HULL_SUP_NATIVE,   NULL, NULL },
};

static const hull_capabilities device_caps = {
	.struct_size    = sizeof (hull_capabilities),
	.engine_name    = "android-device",
	.engine_version = "0.1",
	.classes        = classes,
	.entries        = device_entries,
	.media_types    = NULL,
	.migration      = HULL_MIG_PINNED,
	.arches         = arches,
	.requires_root  = 0,
};

static const hull_engine_ops device_ops = {
	.struct_size = sizeof (hull_engine_ops),
	.create      = device_create,
	.start       = android_start,
	.stop        = android_stop,
	.destroy     = android_destroy,
	.signal      = android_signal,
	.exec        = android_exec,
	.stream_write = android_stream_write,
	.stream_eof  = android_stream_eof,
	.stream_close = android_stream_close,
	.resize      = android_resize,
	.stats       = android_stats,
	.pause       = android_pause,
};

static const hull_engine device_engine = {
	.struct_size = sizeof (hull_engine),
	.abi_major   = HULL_ABI_MAJOR,
	.abi_minor   = HULL_ABI_MINOR,
	.caps        = &device_caps,
	.ops         = &device_ops,
};

const hull_engine *hull_engine_android_device(const hull_host_ops *host_ops)
{
	if (host_ops != NULL)
		host = host_ops;
	return &device_engine;
}
