/*
 * dosbox.c -- a dos class engine: a machine run by DOSBox, for software
 * written for DOS (project.md section 5.0). What the dos engines share is
 * dos.c; this is DOSBox's own.
 *
 * DOSBox's autoexec mounts the machine's directory as C:, the engine's
 * own as H: and each volume at its letter, and runs H:\HULL.BAT: SET for
 * each env entry, C: and the workdir, the command by CALL with what it
 * writes through DOS redirected to H:\OUT.TXT, then its ERRORLEVEL
 * written to H:\STATUS.TXT by a cascade of IF ERRORLEVEL, since DOSBox's
 * own exit says nothing of it, and EXIT. CALL is what lets a batch for a
 * command return to HULL.BAT; DOS does not redirect a batch's own lines,
 * so only what a program writes through DOS is the machine's output,
 * never what it draws on the screen.
 *
 * DOSBox runs with SDL's dummy video and audio, no window and no sound,
 * unless (display window) gives it both.
 */

#define _GNU_SOURCE

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "access.h"
#include "builtin.h"
#include "dos.h"

/* `text` written whole to `path`, made for the user alone. */
static int write_file(const char *path, const char *text)
{
	int    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	size_t length = strlen(text);
	int    ok = fd >= 0 && write(fd, text, length) == (ssize_t)length;

	if (fd >= 0 && close(fd) != 0)
		ok = 0;
	return ok ? 0 : -1;
}

/* HULL.BAT and dosbox.conf in the machine's directory: 0, or -1. */
static int write_files(const hull_machine *m)
{
	char   path[4200];
	char  *text = malloc(64u * 1024u);
	size_t at = 0u;
	int    ok;

#define ADD(...) at += (size_t)snprintf(text + at, 64u * 1024u - at, __VA_ARGS__)
	if (text == NULL)
		return -1;
	ADD("@echo off\r\n");
	/* DOSBox's mount sets no ERRORLEVEL, so each drive is asked after. */
	for (unsigned i = 0u; i < m->volume_count; i++)
		ADD("if not exist %c:\\NUL goto m%c\r\n", m->volume_drive[i], m->volume_drive[i]);
	for (unsigned i = 0u; i < m->media_count; i++)
		ADD("if not exist %c:\\NUL goto m%c\r\n", m->media_drive[i], m->media_drive[i]);
	for (unsigned i = 0u; i < HULL_DOS_MAX_ENV && m->envp[i] != NULL; i++)
		ADD("set %s\r\n", m->envp[i]);
	ADD("C:\r\ncd \\");
	for (const char *c = m->workdir + (m->workdir[0] == '/'); *c != '\0'; c++)
		ADD("%c", *c == '/' ? '\\' : *c);
	ADD("\r\ncall");
	for (unsigned i = 0u; i < HULL_DOS_MAX_ARGS && m->argv[i] != NULL; i++)
		ADD(" %s", m->argv[i]);
	ADD(" > H:\\OUT.TXT\r\n");
	/* ERRORLEVEL n is true from n up, so asked from the top down. */
	for (unsigned n = 255u; n > 0u; n--)
		ADD("if errorlevel %u goto s%u\r\n", n, n);
	ADD("echo S0>H:\\STATUS.TXT\r\ngoto end\r\n");
	for (unsigned n = 255u; n > 0u; n--)
		ADD(":s%u\r\necho S%u>H:\\STATUS.TXT\r\ngoto end\r\n", n, n);
	for (unsigned i = 0u; i < m->volume_count; i++)
		ADD(":m%c\r\necho M%c>H:\\STATUS.TXT\r\ngoto end\r\n", m->volume_drive[i],
		    m->volume_drive[i]);
	for (unsigned i = 0u; i < m->media_count; i++)
		ADD(":m%c\r\necho M%c>H:\\STATUS.TXT\r\ngoto end\r\n", m->media_drive[i],
		    m->media_drive[i]);
	ADD(":end\r\nexit\r\n");
	snprintf(path, sizeof path, "%s/HULL.BAT", m->dir);
	ok = write_file(path, text) == 0;

	at = 0u;
	/* (memory ...): DOSBox's memsize, its megabytes of RAM. */
	if (m->memory_mib != 0u)
		ADD("[dosbox]\nmemsize=%lu\n\n", m->memory_mib);
	/* Its serial line: DOSBox's null modem, a client of the engine's
	 * port (dos.c, listen_line, says why not the socket DOSBox could
	 * inherit), transparent, so the bytes are the UART's and nothing of
	 * DOSBox's own framing, which only another DOSBox would read. */
	if (m->line != NULL)
		ADD("[serial]\nserial%u=nullmodem server:127.0.0.1 port:%u transparent:1\n\n",
		    m->line_port, m->line_tcp_port);
	/* Its IPX, on the segment by the engine's relay (dos.c, relay_ipx). */
	if (m->segment != NULL)
		ADD("[ipx]\nipx=true\n\n");
	ADD("[autoexec]\nmount c \"%s\"\nmount h \"%s\"\n", m->root, m->dir);
	if (m->segment != NULL)
		ADD("ipxnet connect 127.0.0.1 %u\n", m->ipx_udp_port);
	for (unsigned i = 0u; i < m->volume_count; i++)
		ADD("mount %c \"%s\"\n", m->volume_drive[i], m->volume_host[i]);
	for (unsigned i = 0u; i < m->media_count; i++)
		ADD(m->media_floppy[i] ? "imgmount %c \"%s\" -t floppy\n" :
		    m->media_image[i] ? "imgmount %c \"%s\" -t iso\n" : "mount %c \"%s\" -t cdrom\n",
		    m->media_drive[i], m->media_host[i]);
	ADD("h:\\hull.bat\n");
	snprintf(path, sizeof path, "%s/dosbox.conf", m->dir);
	ok = ok && write_file(path, text) == 0;
#undef ADD
	free(text);
	return ok ? 0 : -1;
}

static void exec_child(const hull_machine *m)
{
	char        conf[4200];
	char        home[4200 + 8];
	char        path_entry[8200];
	const char *path = getenv("PATH");

	snprintf(conf, sizeof conf, "%s/dosbox.conf", m->dir);
	snprintf(home, sizeof home, "HOME=%s", m->dir);
	snprintf(path_entry, sizeof path_entry, "PATH=%s",
	         path != NULL ? path : "/usr/local/bin:/usr/bin:/bin");
	{
		char        display[300];
		char        xauthority[4200];
		char        runtime[4200];
		const char *runtime_dir = getenv("XDG_RUNTIME_DIR");
		char *const argv[] = { "dosbox", "-conf", conf, NULL };
		char       *envp[] = { home, path_entry, "SDL_VIDEODRIVER=dummy", "SDL_AUDIODRIVER=dummy",
		                       NULL, NULL, NULL, NULL };

		/* (display window): its screen a window on the run's display,
		 * and its sound heard, as a pc's card is where its screen is:
		 * SDL finds the user's sound server in the core's runtime
		 * directory, ALSA without one, and DOSBox plays on silent where
		 * none opens. Measured, X11 had SDL ask for a session bus,
		 * D-Bus making .dbus/ in its HOME, the machine's directory, to
		 * autolaunch one, and Mesa wrote its shader cache there: the
		 * directory was left behind. Neither is wanted, so neither is
		 * let start. */
		if (m->display != NULL) {
			size_t next = 5u;

			snprintf(display, sizeof display, "DISPLAY=%s", m->display);
			envp[2] = display;
			envp[3] = "DBUS_SESSION_BUS_ADDRESS=disabled:";
			envp[4] = "MESA_SHADER_CACHE_DISABLE=true";
			if (runtime_dir != NULL && runtime_dir[0] == '/') {
				snprintf(runtime, sizeof runtime, "XDG_RUNTIME_DIR=%s", runtime_dir);
				envp[next++] = runtime;
			}
			if (m->xauthority != NULL) {
				snprintf(xauthority, sizeof xauthority, "XAUTHORITY=%s", m->xauthority);
				envp[next++] = xauthority;
			}
		}
		hull_access_execute(argv, envp);
	}
}

/* The batch's word in STATUS.TXT; DOSBox's own exit says nothing of it. */
static int end_code(const hull_machine *m, int wstatus)
{
	(void)wstatus;
	return hull_dos_said(m);
}

static const hull_dos_engine flavour = {
	.name         = "dosbox",
	.reserved     = "",
	.reserved_why = "",
	.not_found    = "Illegal command: ",
	.space_free   = 0,
	.images       = 1,
	.memory_most  = 63,
	.write_files  = write_files,
	.exec_child   = exec_child,
	.lines        = 1,
	.ipx          = 1,
	.end_code     = end_code,
};

static hull_status dosbox_create(hull_core *core, hull_buf plan, hull_machine **out,
                                 hull_error *error)
{
	return hull_dos_create(&flavour, core, plan, out, error);
}

static const hull_cap_entry entries[] = {
	/* The directory is drive C:, written in place, as a DOS PC's disk is. */
	{ "source.dir.direct",  HULL_SUP_NATIVE,   "the directory is drive C:", NULL },
	{ "source.dir.overlay", HULL_SUP_EMULATED,
	  "a copy of the tree in the machine's directory, made as it starts, its writes thrown "
	  "away with it", NULL },
	/* A stored tree reaches the plan as a dir, checked out by the
	 * frontend; an image ref reaches it only where the store has none. */
	{ "source.ref.overlay", HULL_SUP_REJECTED,
	  "an image runs from the store, checked out to a directory, and this one is not in it: "
	  "`hull pull` it first", NULL },
	{ "projection.bind",    HULL_SUP_NATIVE,   "the directory mounted as a drive", NULL },
	{ "writeback.none",     HULL_SUP_NATIVE,   NULL, NULL },

	{ "command",            HULL_SUP_EMULATED,
	  "a DOS command line, run by CALL from a batch of hull's: what a program writes through "
	  "DOS is its output, redirected, not what it draws on the screen, and a batch's own lines "
	  "are not, DOS redirecting none; a command not found ends 127", NULL },
	{ "workdir",            HULL_SUP_NATIVE,   "a directory of C:", NULL },
	{ "env",                HULL_SUP_NATIVE,   "SET in the batch; DOS makes the names upper case",
	  NULL },
	{ "volumes",            HULL_SUP_NATIVE,
	  "a drive each, its guest path the letter: /d is D:, and /h is hull's", NULL },
	{ "media",              HULL_SUP_NATIVE,
	  "a CD-ROM drive each, by DOSBox's own MSCDEX, at the first drive from D: no volume "
	  "holds; a floppy at A: or B:", NULL },
	{ "media.dir",          HULL_SUP_EMULATED,
	  "the collection's files/ as the disc's tree, mounted as a CD-ROM; with a media.conf, "
	  "projected: files/ an ISO image hull makes, its audio tracks by a cue sheet; one with "
	  "quirks/ refused, DOSBox reading no disc raw", NULL },
	{ "media.image",        HULL_SUP_NATIVE,   "an ISO or floppy image, by imgmount", NULL },
	{ "media.tar",          HULL_SUP_EMULATED,
	  "committed to the store as a tar: source is, its checkout taken as a dir: collection", NULL },
	{ "media.pack",         HULL_SUP_EMULATED,
	  "read into the store as a pack: source is, its checkout taken as a dir: collection", NULL },
	{ "network.none",       HULL_SUP_NATIVE,   "a DOS machine here has no network", NULL },
	{ "display.window",     HULL_SUP_NATIVE,
	  "DOSBox's own window on the X display the run was given, DISPLAY where hull ran; "
	  "its sound on the user's sound server", NULL },
	{ "memory",             HULL_SUP_NATIVE,
	  "DOSBox's memsize, its RAM, 1 to 63 MB; cpus has no DOSBox equivalent, cycles being "
	  "its speed", NULL },
	{ "security.no_new_privs", HULL_SUP_NATIVE, "set on the DOSBox process", NULL },
	{ "on_disconnect.stop", HULL_SUP_NATIVE,   NULL, NULL },
	{ "on_disconnect.keep", HULL_SUP_EMULATED,
	  "held by the core past its frontend's end; not past the core's own, DOSBox being its child", NULL },
	{ "hostname",           HULL_SUP_REJECTED, "DOS has no hostname", NULL },
	{ "segments",           HULL_SUP_EMULATED,
	  "one, by IPX alone: DOSBox's IPX, its node the machine's MAC, its packets on the "
	  "segment as Ethernet II frames of type 0x8137, as a DOS PC's NIC with Novell's drivers "
	  "sends them; DOSBox has no Ethernet card, so nothing of IP, and a subnet gives the "
	  "machine no address", NULL },
	{ "lines",              HULL_SUP_NATIVE,
	  "one, a COM port (COM1 unless (port N)) as DOSBox's null modem, by a TCP port of "
	  "127.0.0.1 taking the user's connection alone: two machines on a line are a cable, "
	  "and anything else joins by the line's socket (hull line NAME)", NULL },

	{ NULL,                 HULL_SUP_NATIVE,   NULL, NULL },
};

static const char *const classes[] = { "dos", NULL };
static const char *const media[]   = { "cdrom", "floppy", NULL };

static const hull_capabilities caps = {
	.struct_size    = sizeof (hull_capabilities),
	.engine_name    = "dosbox",
	.engine_version = "0.1",
	.classes        = classes,
	.entries        = entries,
	.media_types    = media,
	.migration      = HULL_MIG_PINNED,
	.arches         = NULL,
	.requires_root  = 0,
};

static const hull_engine_ops ops = {
	.struct_size = sizeof (hull_engine_ops),
	.create      = dosbox_create,
	.start       = hull_dos_start,
	.stop        = hull_dos_stop,
	.destroy     = hull_dos_destroy,
	.signal      = hull_dos_signal,
	.stats       = hull_dos_stats,
	.pause       = hull_dos_pause,
};

static const hull_engine engine = {
	.struct_size = sizeof (hull_engine),
	.abi_major   = HULL_ABI_MAJOR,
	.abi_minor   = HULL_ABI_MINOR,
	.caps        = &caps,
	.ops         = &ops,
};

const hull_engine *hull_engine_dosbox(const hull_host_ops *host_ops)
{
	if (host_ops != NULL)
		hull_dos_host = host_ops;
	return &engine;
}
