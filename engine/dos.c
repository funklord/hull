/*
 * dos.c -- what the dos class's engines share. See dos.h.
 *
 * The machine's directory is drive C:, in place, or under (mutable
 * overlay) a copy of it in the engine's own directory, its writes thrown
 * away with the machine. Each engine writes a
 * batch of its own, HULL.BAT, into a directory of its own under the
 * user's runtime directory, which it gives the emulator as drive H:; the
 * batch runs the command by CALL, its DOS output redirected to
 * H:\OUT.TXT. A reader thread hands OUT.TXT on as it grows and once more
 * when the emulator has gone, then says the workload's end as the engine
 * reads it. A command the shell cannot find sets no ERRORLEVEL, so the
 * end is 127, as a shell's, where the output opens with the engine's
 * shell's word for one.
 *
 * The emulator runs as the user, its HOME the machine's directory so
 * that it writes no configuration into the user's, no_new_privs set, in
 * a session of its own, and killed with the core that started it.
 */

#define _GNU_SOURCE

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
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
#include "dos.h"
#include "iso.h"
#include "media.h"
#include "usage.h"

#define POLL_NS 100000000L

const hull_host_ops *hull_dos_host;

static hull_status fail(hull_error *error, hull_status code, const char *detail)
{
	if (error != NULL) {
		error->code           = code;
		error->detail         = detail;
		error->runtime_detail = NULL;
	}
	return code;
}

int hull_dos_plain(const char *text)
{
	return strpbrk(text, "<>|%\r\n\"") == NULL;
}

/* A path the engine may hand its emulator. */
static int usable(const hull_machine *m, const char *path)
{
	return hull_dos_plain(path) && (!m->engine->space_free || strchr(path, ' ') == NULL);
}

static void release(hull_machine *m)
{
	free(m->root);
	free(m->workdir);
	free(m->display);
	free(m->xauthority);
	free(m->line);
	if (m->line_fd >= 0)
		close(m->line_fd);
	if (m->line_listen >= 0)
		close(m->line_listen);
	free(m->segment);
	if (m->segment_fd >= 0)
		close(m->segment_fd);
	if (m->ipx_udp >= 0)
		close(m->ipx_udp);
	for (unsigned i = 0u; i < HULL_DOS_MAX_ARGS; i++)
		free(m->argv[i]);
	for (unsigned i = 0u; i < HULL_DOS_MAX_ENV; i++)
		free(m->envp[i]);
	for (unsigned i = 0u; i < HULL_DOS_MAX_VOLUMES; i++)
		free(m->volume_host[i]);
	for (unsigned i = 0u; i < HULL_DOS_MAX_MEDIA; i++) {
		free(m->media_host[i]);
		free(m->media_collection[i]);
		free(m->media_files[i]);
		free(m->media_volume[i]);
		for (unsigned t = 0u; t < HULL_DOS_MAX_TRACKS; t++)
			free(m->media_track[i][t]);
	}
	pthread_mutex_destroy(&m->lock);
	pthread_cond_destroy(&m->done_cond);
	free(m);
}

/* `path`, freed, as the host names it with nothing between: an emulator
 * that checks a path against a list, as dosemu2 does, compares it whole,
 * so `/a/./b` would not be `/a/b`. NULL where it is not there. */
static char *real(char *path)
{
	char *whole = path != NULL ? realpath(path, NULL) : NULL;

	free(path);
	return whole;
}

/* Whether `drive` is free for a medium: not hull's, not the emulator's,
 * and not a volume's or an earlier medium's. */
static int drive_free(const hull_machine *m, char drive)
{
	if (drive == 'H' || strchr(m->engine->reserved, drive) != NULL)
		return 0;
	for (unsigned k = 0u; k < m->volume_count; k++)
		if (m->volume_drive[k] == drive)
			return 0;
	for (unsigned k = 0u; k < m->media_count; k++)
		if (m->media_drive[k] == drive)
			return 0;
	return 1;
}

/*
 * A collection's media.conf, its TOC (section 3.10), read into medium `i`:
 *
 *     (disc (volume "GAME")
 *           (tracks (track (number 2) (audio "tracks/02.ogg")) ...))
 *
 * the data track the collection's files/, track 1, and each audio track
 * a file beside it, numbered from 2 without a gap, in order. NULL, or why
 * it cannot be: a collection with quirks/ among them, which no emulator
 * here replays, being read whole only by one that reads a disc raw.
 */
/* `(key VALUE)` of a readable record, a symbol or string decoded, as a C
 * string the caller frees, or NULL: hull_access_value reads a canonical
 * plan's atoms, and media.conf is written by hand. */
static char *disc_value(const hull_sexpr_doc *doc, const hull_sexpr_form *record, const char *key)
{
	hull_sexpr_form entry;
	hull_sexpr_form head;
	hull_sexpr_form value;
	char            text[4096];
	size_t          length = 0u;

	if (!hull_access_find(doc, record, key, &entry) || !hull_sexpr_child(doc, &entry, &head) ||
	    !hull_sexpr_next(doc, &head, &value) ||
	    hull_sexpr_value(doc, &value, (uint8_t *)text, sizeof text - 1u, &length) != HULL_SEXPR_OK ||
	    length >= sizeof text || memchr(text, '\0', length) != NULL)
		return NULL;
	text[length] = '\0';
	return strdup(text);
}

/* Whether quirks/ holds sectors/ and nothing else. */
static int quirks_are_sectors(const char *path)
{
	DIR           *quirks = opendir(path);
	struct dirent *entry;
	int            only = quirks != NULL;

	while (only && (entry = readdir(quirks)) != NULL)
		only = strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0 ||
		       strcmp(entry->d_name, "sectors") == 0;
	if (quirks != NULL)
		closedir(quirks);
	return only;
}

static const char *read_disc(hull_machine *m, unsigned i, const char *collection)
{
	static char     why[300];
	char            path[4200];
	uint8_t        *text;
	struct stat     st;
	hull_sexpr_doc  doc;
	hull_sexpr_form top;
	hull_sexpr_form entry;
	hull_sexpr_form track;
	int             fd;
	ssize_t         n;
	const char     *wrong = NULL;

	/* An imported collection's quirks/sectors are bytes of the disc, which
	 * an image holds; its other quirks, sectors meant to fail and a
	 * subchannel, nothing here replays. */
	m->media_exact[i] = hull_media_exact(collection);
	if (m->media_exact[i] && !m->engine->images)
		return "the disc is a collection of `hull media import`'s, whose layout dosemu2 cannot "
		       "keep, redirecting the disc's files alone: run it on DOSBox";
	snprintf(path, sizeof path, "%s/quirks", collection);
	if (stat(path, &st) == 0 && !(m->media_exact[i] && quirks_are_sectors(path)))
		return "the disc has quirks/, its copy protection, which neither DOSBox nor dosemu2 "
		       "replays, reading no disc raw: a check of it would fail rather than be passed";
	snprintf(path, sizeof path, "%s/media.conf", collection);
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return errno == ENOENT ? NULL : "the disc's media.conf cannot be read";
	if ((text = malloc(65536u)) == NULL || (n = read(fd, text, 65536u)) < 0 || n == 65536) {
		close(fd);
		free(text);
		return "the disc's media.conf cannot be read, or is past 64 KiB";
	}
	close(fd);
	if (hull_sexpr_open(&doc, text, (size_t)n, HULL_SEXPR_READABLE, NULL) != HULL_SEXPR_OK ||
	    !hull_sexpr_first(&doc, &top) || !hull_sexpr_child(&doc, &top, &entry) ||
	    !hull_sexpr_is(&doc, &entry, "disc")) {
		free(text);
		return "the disc's media.conf is not a (disc ...)";
	}
	m->media_volume[i] = disc_value(&doc, &top, "volume");
	if (m->media_volume[i] == NULL && (m->media_volume[i] = strdup("")) == NULL)
		wrong = "out of memory";
	if (wrong == NULL && hull_access_find(&doc, &top, "tracks", &entry)) {
		hull_sexpr_child(&doc, &entry, &track);
		while (wrong == NULL && hull_sexpr_next(&doc, &track, &track)) {
			char    *number = disc_value(&doc, &track, "number");
			char    *audio = disc_value(&doc, &track, "audio");
			unsigned t = m->media_track_count[i];

			if (number == NULL || audio == NULL || atoi(number) != (int)t + 2 ||
			    t + 2u > HULL_DOS_MAX_TRACKS) {
				snprintf(why, sizeof why, "the disc's tracks are numbered from 2, each "
				         "(track (number N) (audio FILE)), in order and at most %u",
				         HULL_DOS_MAX_TRACKS);
				wrong = why;
			} else {
				snprintf(path, sizeof path, "%s/%s", collection, audio);
				if ((m->media_track[i][t] = real(strdup(path))) == NULL ||
				    !hull_dos_plain(m->media_track[i][t]) ||
				    stat(m->media_track[i][t], &st) != 0 || !S_ISREG(st.st_mode)) {
					snprintf(why, sizeof why, "the disc's track %u is not a file there, or its "
					         "path holds what a cue sheet cannot", t + 2u);
					wrong = why;
				}
				m->media_track_count[i]++;
			}
			free(number);
			free(audio);
		}
	}
	free(text);
	if (wrong == NULL && m->media_track_count[i] != 0u && !m->engine->images)
		wrong = "the disc has audio tracks, which dosemu2 does not play, redirecting the disc's "
		        "files alone: run it on DOSBox";
	return wrong;
}

/*
 * `(media (medium (type cdrom) (source ...)))`, after the volumes: each
 * disc the first drive from D: nothing else holds, in order, as a DOS
 * PC's CD-ROM follows its disks. A `dir:` collection's `files/` is the
 * disc's tree (section 3.10); an `image:` an ISO the emulator mounts.
 */
static const char *read_media(hull_machine *m, const hull_sexpr_doc *doc,
                              const hull_sexpr_form *machine)
{
	static char     why[200];
	hull_sexpr_form entry;
	hull_sexpr_form item;

	if (!hull_access_find(doc, machine, "media", &entry))
		return NULL;
	hull_sexpr_child(doc, &entry, &item);
	while (hull_sexpr_next(doc, &item, &item)) {
		char    *type = hull_access_value(doc, &item, "type");
		char    *source = hull_access_value(doc, &item, "source");
		unsigned i = m->media_count;
		int      cdrom = type != NULL && strcmp(type, "cdrom") == 0;
		int      floppy = type != NULL && strcmp(type, "floppy") == 0;
		int      image = source != NULL && strncmp(source, "image:", 6u) == 0;
		int      dir = source != NULL && strncmp(source, "dir:", 4u) == 0;
		char     drive = floppy ? 'A' : 'D';
		struct stat st;

		free(type);
		if (i == HULL_DOS_MAX_MEDIA || !(cdrom || (floppy && m->engine->images)) ||
		    !(dir || (image && m->engine->images))) {
			free(source);
			return i == HULL_DOS_MAX_MEDIA ? "there are too many media" :
			       "a dos machine's medium is a cdrom, or a floppy where the engine mounts "
			       "images, from a dir: collection or, where it does, an image:";
		}
		m->media_floppy[i] = floppy;
		{
			char       *path = hull_access_path(doc, source + (image ? 6 : 4));
			char       *files = NULL;
			const char *wrong = NULL;

			if (path != NULL && dir && (files = malloc(strlen(path) + 7u)) != NULL)
				sprintf(files, "%s/files", path);
			m->media_host[i] = real(dir ? files : path);
			if (dir && path != NULL)
				wrong = read_disc(m, i, path);
			/* A floppy has only the image it was: nothing here makes a
			 * disk's filesystem from a tree. */
			if (wrong == NULL && dir && floppy && !m->media_exact[i])
				wrong = "a floppy's collection is one `hull media import` made of a disk";
			if (dir && m->media_exact[i])
				m->media_collection[i] = path;
			else if (dir)
				free(path);
			if (wrong != NULL) {
				free(source);
				m->media_count++;
				return wrong;
			}
		}
		free(source);
		m->media_image[i] = image;
		m->media_count++;
		while (drive <= 'Z' && !drive_free(m, drive))
			drive++;
		if (drive > (floppy ? 'B' : 'Z'))
			return floppy ? "no floppy drive is left for a medium" : "no drive is left for a medium";
		m->media_drive[i] = drive;
		if (m->media_host[i] == NULL || !usable(m, m->media_host[i]) ||
		    stat(m->media_host[i], &st) != 0 ||
		    !(image ? S_ISREG(st.st_mode) : S_ISDIR(st.st_mode))) {
			snprintf(why, sizeof why, "a medium is not there -- a dir: collection holds its "
			         "disc's tree in files/ -- or its path holds a character %s cannot be "
			         "given%s", m->engine->name,
			         m->engine->space_free ? ", a space among them" : "");
			return why;
		}
	}
	return NULL;
}

/* What the plan asks, read into `m`: NULL, or why it cannot be run. */
static const char *read_plan(hull_machine *m, const hull_sexpr_doc *doc,
                             const hull_sexpr_form *machine)
{
	static char     why[200];
	hull_sexpr_form entry;
	hull_sexpr_form item;
	char           *source = hull_access_value(doc, machine, "source");
	unsigned        n = 0u;
	size_t          line = 0u;

	if (source == NULL || strncmp(source, "dir:", 4u) != 0 || source[4] == '\0') {
		free(source);
		return "a dos machine runs only a dir source, as drive C:";
	}
	m->root = real(hull_access_path(doc, source + 4));
	free(source);
	m->workdir = hull_access_value(doc, machine, "workdir");
	/* (display window): the screen the run's frontend gave, its own
	 * DISPLAY, the core's being whoever started it. */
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
	/* J.1's memory, "16M" or bytes, in MiB, for an engine that sizes
	 * its machine's; the matrix refuses it to one that cannot. */
	{
		char *memory = hull_access_value(doc, machine, "memory");

		if (memory != NULL) {
			char         *end;
			unsigned long n = strtoul(memory, &end, 10);

			m->memory_mib = *end == 'G' || *end == 'g' ? n * 1024u :
			                *end == 'M' || *end == 'm' ? n :
			                *end == 'K' || *end == 'k' ? n / 1024u :
			                *end == '\0' ? n / (1024u * 1024u) : 0u;
			free(memory);
			if (m->memory_mib == 0u)
				return "memory is less than a MiB, which no DOS machine here is given";
			if (m->memory_mib > m->engine->memory_most) {
				snprintf(m->detail, sizeof m->detail, "%s gives a DOS machine at most %u MB "
				         "of memory", m->engine->name, m->engine->memory_most);
				return m->detail;
			}
		}
	}
	{
		char *mutability = hull_access_value(doc, machine, "mutable");

		m->overlay = mutability != NULL && strcmp(mutability, "overlay") == 0;
		free(mutability);
	}
	if (m->root == NULL || m->workdir == NULL)
		return "the plan is missing its source or workdir, or the source is not there";
	if (!usable(m, m->root) || !hull_dos_plain(m->workdir)) {
		snprintf(why, sizeof why, "the directory or the workdir holds a character %s cannot "
		         "be given%s", m->engine->name, m->engine->space_free ? ", a space among them" : "");
		return why;
	}
	if (!hull_access_find(doc, machine, "command", &entry))
		return "the machine names no command, so it needs (command ...)";
	hull_sexpr_child(doc, &entry, &item);
	while (hull_sexpr_next(doc, &item, &item)) {
		if (n == HULL_DOS_MAX_ARGS)
			return "the command has too many arguments";
		if ((m->argv[n] = hull_access_text(doc, &item)) == NULL)
			return "an argument holds a NUL byte";
		if (!hull_dos_plain(m->argv[n]))
			return "the command holds a character a DOS command line reads as syntax: < > | % or a quote";
		line += strlen(m->argv[n++]) + 1u;
	}
	if (n == 0u)
		return "the command is empty";
	if (line - 1u > HULL_DOS_COMMAND_CAP)
		return "the command is longer than the 126 characters a DOS command line holds";

	n = 0u;
	if (hull_access_find(doc, machine, "env", &entry)) {
		hull_sexpr_child(doc, &entry, &item);
		while (hull_sexpr_next(doc, &item, &item)) {
			hull_sexpr_form name;
			hull_sexpr_form value;
			char           *key;
			char           *text;

			if (n == HULL_DOS_MAX_ENV)
				return "env has too many names";
			hull_sexpr_child(doc, &item, &name);
			hull_sexpr_next(doc, &name, &value);
			key  = hull_access_text(doc, &name);
			text = hull_access_text(doc, &value);
			if (key != NULL && text != NULL && hull_dos_plain(key) && hull_dos_plain(text) &&
			    strchr(key, '=') == NULL &&
			    (m->envp[n] = malloc(strlen(key) + strlen(text) + 2u)) != NULL)
				sprintf(m->envp[n], "%s=%s", key, text);
			free(key);
			free(text);
			if (m->envp[n++] == NULL)
				return "an env name or value holds a character DOS reads as syntax";
		}
	}

	if (hull_access_find(doc, machine, "volumes", &entry)) {
		hull_sexpr_child(doc, &entry, &item);
		while (hull_sexpr_next(doc, &item, &item)) {
			char    *guest = hull_access_value(doc, &item, "guest");
			char    *host_path = hull_access_value(doc, &item, "host");
			char    *mode = hull_access_value(doc, &item, "mode");
			unsigned i = m->volume_count;
			char     drive = guest != NULL && guest[0] == '/' && guest[1] != '\0' &&
			                 guest[2] == '\0' ? (char)(guest[1] & ~0x20) : '\0';

			free(guest);
			if (m->volume_count == HULL_DOS_MAX_VOLUMES) {
				free(host_path);
				free(mode);
				return "there are too many volumes";
			}
			m->volume_host[i] = host_path != NULL ? real(hull_access_path(doc, host_path)) : NULL;
			m->volume_readonly[i] = mode != NULL && strcmp(mode, "ro") == 0;
			free(host_path);
			free(mode);
			m->volume_count++;
			if (drive < 'D' || drive > 'Z' || drive == 'H')
				return "a volume's guest path is its drive, /d to /z, but for /h, which is hull's";
			if (strchr(m->engine->reserved, drive) != NULL)
				return m->engine->reserved_why;
			for (unsigned k = 0u; k < i; k++)
				if (m->volume_drive[k] == drive)
					return "two volumes name one drive";
			m->volume_drive[i] = drive;
			if (m->volume_host[i] == NULL || !usable(m, m->volume_host[i])) {
				snprintf(why, sizeof why, "a volume's host path is not there, or holds a "
				         "character %s cannot be given%s", m->engine->name,
				         m->engine->space_free ? ", a space among them" : "");
				return why;
			}
		}
	}
	/* (lines ...): one, DOSBox inheriting one socket; COM1 unless the
	 * line names another, a DOS PC's console being its screen. */
	if (hull_access_find(doc, machine, "lines", &entry)) {
		char *port = NULL;

		hull_sexpr_child(doc, &entry, &item);
		if (!m->engine->lines)
			return "this engine puts no COM port on a serial line";
		if (!hull_sexpr_next(doc, &item, &item))
			return "(lines) names no line";
		if ((m->line = hull_access_segment_name(doc, &item)) == NULL)
			return "a line's name is not text";
		m->line_port = 1u;
		if (item.kind == HULL_SEXPR_LIST && (port = hull_access_value(doc, &item, "port")) != NULL) {
			m->line_port = (unsigned)strtoul(port, NULL, 10);
			free(port);
			if (m->line_port < 1u || m->line_port > 4u)
				return "a line's port is 1 to 4, COM1 to COM4";
		}
		if (hull_sexpr_next(doc, &item, &item))
			return "a dos machine is on one serial line: DOSBox is handed one socket";
	}
	/* (segments ...): one, its IPX's network, the machine's MAC drawn
	 * from its address as a vm's NIC's is. */
	if (hull_access_find(doc, machine, "segments", &entry)) {
		hull_sexpr_form top;
		char           *address;

		hull_sexpr_child(doc, &entry, &item);
		if (!m->engine->ipx)
			return "this engine puts no network on a segment";
		if (!hull_sexpr_next(doc, &item, &item))
			return "(segments) names no segment";
		if ((m->segment = hull_access_segment_name(doc, &item)) == NULL)
			return "a segment's name is not text";
		if (hull_sexpr_next(doc, &item, &item))
			return "a dos machine is on one segment: DOSBox has one IPX";
		if (!hull_sexpr_first(doc, &top) || (address = hull_access_value(doc, &top, "address")) == NULL)
			return "the plan gives its segment no address to draw a MAC from";
		hull_access_segment_mac(address, m->segment, 0u, m->mac);
		free(address);
	}
	return read_media(m, doc, machine);
}

int hull_dos_said(const hull_machine *m)
{
	char  said[16];
	FILE *file = NULL;
	int   fd = hull_dos_open(m, "STATUS.TXT");
	int   code = -1;

	if (fd >= 0 && (file = fdopen(fd, "r")) == NULL)
		close(fd);
	if (file == NULL)
		return -1;
	if (fgets(said, sizeof said, file) != NULL) {
		if (said[0] == 'S' && said[1] >= '0' && said[1] <= '9') {
			code = atoi(said + 1);
		} else if (said[0] == 'M' && said[1] >= 'A' && said[1] <= 'Z') {
			char message[160];
			int  n = snprintf(message, sizeof message, "%s did not mount drive %c:, so the "
			                  "command was not run\n", m->engine->name, said[1]);

			/* On the machine's stderr, where the run sees it, and in the log. */
			hull_dos_host->on_data(m->core, NULL, 2, (const uint8_t *)message, (size_t)n);
			message[n - 1] = '\0';
			hull_dos_host->log(m->core, 3, message);
			code = 125;
		}
	}
	fclose(file);
	return code;
}

int hull_dos_open(const hull_machine *m, const char *name)
{
	char path[4200];
	char lower[64];
	int  fd;
	size_t i;

	snprintf(path, sizeof path, "%s/%s", m->dir, name);
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) >= 0)
		return fd;
	for (i = 0u; name[i] != '\0' && i + 1u < sizeof lower; i++)
		lower[i] = (char)tolower((unsigned char)name[i]);
	lower[i] = '\0';
	snprintf(path, sizeof path, "%s/%s", m->dir, lower);
	return open(path, O_RDONLY | O_CLOEXEC);
}

/* An overlay's copy, `dir`/C, removed whole: a tree this engine made by
 * construction, so it may be cleared without naming its files, under
 * the machine's own directory and never anything else. */
static int remove_one(const char *path, const struct stat *st, int kind, struct FTW *at)
{
	(void)st;
	(void)at;
	return kind == FTW_DP ? rmdir(path) : unlink(path);
}

static void remove_copy(const hull_machine *m)
{
	char copy[4200];

	if (!m->overlay || m->dir[0] != '/')
		return;
	snprintf(copy, sizeof copy, "%s/C", m->dir);
	nftw(copy, remove_one, 16, FTW_DEPTH | FTW_PHYS | FTW_MOUNT);
}

/* The directory copied to `dir`/C for an overlay, owners and times kept,
 * and C: pointed at the copy: 0, or -1. */
static int make_copy(hull_machine *m)
{
	char  copy[4200];
	char *source = m->root;
	pid_t child;
	int   status = 0;

	snprintf(copy, sizeof copy, "%s/C", m->dir);
	child = fork();
	if (child == 0) {
		char *const argv[] = { "cp", "-a", "--", source, copy, NULL };
		char *const envp[] = { "PATH=/usr/local/bin:/usr/bin:/bin", NULL };
		int         null = open("/dev/null", O_RDWR);

		if (null >= 0) {
			dup2(null, 0);
			dup2(null, 1);
			dup2(null, 2);
		}
		hull_access_execute(argv, envp);
		_exit(127);
	}
	if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
	    WEXITSTATUS(status) != 0)
		return -1;
	if ((m->root = strdup(copy)) == NULL) {
		m->root = source;
		return -1;
	}
	free(source);
	return 0;
}

static void remove_dir(hull_machine *m)
{
	/* The batch's own in either case, as an emulator's redirector may
	 * make a file DOS names upper case lower case on the host, and what
	 * dosemu2 keeps under its HOME. */
	static const char *const files[] = { "HULL.BAT", "dosbox.conf", "OUT.TXT", "out.txt",
	                                     "STATUS.TXT", "status.txt", "emulator.log" };
	char path[4200];

	if (m->dir[0] == '\0')
		return;
	remove_copy(m);
	for (unsigned i = 0u; i < sizeof files / sizeof files[0]; i++) {
		snprintf(path, sizeof path, "%s/%s", m->dir, files[i]);
		unlink(path);
	}
	/* Each disc's projection, by its name. */
	for (unsigned i = 0u; i < HULL_DOS_MAX_MEDIA; i++) {
		snprintf(path, sizeof path, "%s/disc%u.iso", m->dir, i + 1u);
		unlink(path);
		snprintf(path, sizeof path, "%s/disc%u.cue", m->dir, i + 1u);
		unlink(path);
		snprintf(path, sizeof path, "%s/disc%u.img", m->dir, i + 1u);
		unlink(path);
	}
	/* What dosemu2 keeps under the HOME it is given, the machine's own
	 * directory: boot.log, and stderr.log.PID where it was killed, a name
	 * this engine cannot know, so the regular files of that one directory,
	 * which no one but the emulator this machine ran writes. */
	snprintf(path, sizeof path, "%s/.dosemu", m->dir);
	{
		int  fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
		DIR *dir = fd >= 0 ? fdopendir(fd) : NULL;

		for (struct dirent *e; dir != NULL && (e = readdir(dir)) != NULL;)
			if (e->d_type == DT_REG)
				unlinkat(dirfd(dir), e->d_name, 0);
		if (dir != NULL)
			closedir(dir);
		else if (fd >= 0)
			close(fd);
	}
	rmdir(path);
	snprintf(path, sizeof path, "%s/local", m->dir);
	rmdir(path);
	rmdir(m->dir);
	m->dir[0] = '\0';
}

/* The machine's directory, under the user's runtime directory. */
static const char *make_dir(hull_machine *m)
{
	const char     *runtime = getenv("XDG_RUNTIME_DIR");
	static unsigned counter;
	char            parent[3900];

	if (runtime == NULL || runtime[0] != '/')
		return "XDG_RUNTIME_DIR is not set";
	snprintf(parent, sizeof parent, "%s/hull", runtime);
	mkdir(parent, 0700);
	snprintf(m->dir, sizeof m->dir, "%s/%s-%ld-%u", parent, m->engine->name, (long)getpid(),
	         __atomic_add_fetch(&counter, 1u, __ATOMIC_RELAXED));
	if (mkdir(m->dir, 0700) != 0) {
		m->dir[0] = '\0';
		return "the machine's directory cannot be made";
	}
	return NULL;
}

/*
 * Each disc with a TOC projected, on an engine that mounts an image: its
 * files/ as an ISO image and a cue sheet naming it as track 1 and each
 * audio file as the next, in the machine's directory, the medium then
 * that cue sheet. The image is derived and disposable, made as the
 * machine starts and gone with it (section 3.10), so a large disc costs
 * its size once a run. NULL, or why not.
 */
static const char *project_media(hull_machine *m)
{
	static char why[700];

	for (unsigned i = 0u; i < m->media_count; i++) {
		char  image[4200];
		char  cue[4200];
		char  detail[512];
		FILE *sheet;
		int   fd;

		if (m->media_volume[i] == NULL || !m->engine->images)
			continue;
		snprintf(image, sizeof image, "%s/disc%u.%s", m->dir, i + 1u,
		         m->media_floppy[i] ? "img" : "iso");
		snprintf(cue, sizeof cue, "%s/disc%u.cue", m->dir, i + 1u);
		if ((fd = open(image, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600)) < 0)
			return "the disc's image cannot be made in the machine's directory";
		if ((m->media_exact[i] ? hull_media_write(m->media_collection[i], fd, detail, sizeof detail) :
		     hull_iso_write(m->media_host[i], m->media_volume[i], fd, detail, sizeof detail)) != 0 ||
		    close(fd) != 0) {
			snprintf(why, sizeof why, "the disc's image cannot be made: %s", detail);
			return why;
		}
		/* A floppy is mounted as the image it is. */
		if (m->media_floppy[i]) {
			m->media_files[i] = m->media_host[i];
			if ((m->media_host[i] = strdup(image)) == NULL)
				return "out of memory";
			m->media_image[i] = 1;
			continue;
		}
		if ((sheet = fopen(cue, "we")) == NULL)
			return "the disc's cue sheet cannot be written";
		fprintf(sheet, "FILE \"%s\" BINARY\n  TRACK 01 MODE1/2048\n    INDEX 01 00:00:00\n", image);
		for (unsigned t = 0u; t < m->media_track_count[i]; t++)
			fprintf(sheet, "FILE \"%s\" WAVE\n  TRACK %02u AUDIO\n%s    INDEX 01 00:00:00\n",
			        m->media_track[i][t], t + 2u, t == 0u ? "    PREGAP 00:02:00\n" : "");
		if (fclose(sheet) != 0)
			return "the disc's cue sheet cannot be written";
		m->media_files[i] = m->media_host[i];
		if ((m->media_host[i] = strdup(cue)) == NULL)
			return "out of memory";
		m->media_image[i] = 1;
	}
	return NULL;
}

/* The machine's serial line (section 8, Lines). DOSBox 0.74 takes a
 * socket it inherits (-socket) and sends on it, but receives nothing:
 * its log names a Unix socket "Connected to 255.127.0.0", its own copy
 * of SDL_net's socket record half filled, so it reads as a server's,
 * which may not receive. Measured 2026-12-14, a program reading COM2's
 * UART heard nothing in 20 s by the inherited socket and the line at
 * once by TCP. So the emulator is a client of a TCP port of 127.0.0.1
 * the engine listens on, and since any local user could connect to it,
 * a connection is taken only from a socket of the user's, by its owner
 * in /proc/net/tcp; others are closed. */
static int listen_line(hull_machine *m)
{
	struct sockaddr_in at = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t          size = sizeof at;

	m->line_listen = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (m->line_listen < 0 || bind(m->line_listen, (struct sockaddr *)&at, sizeof at) != 0 ||
	    listen(m->line_listen, 4) != 0 ||
	    getsockname(m->line_listen, (struct sockaddr *)&at, &size) != 0)
		return -1;
	m->line_tcp_port = ntohs(at.sin_port);
	return 0;
}

/* The owner of the socket at 127.0.0.1:`port` that `table`, /proc/net/tcp
 * or /proc/net/udp, lists, or -1: bound to 127.0.0.1, or to every
 * address, as DOSBox's IPX socket is (SDL_net's UDP open). */
static long socket_owner(const char *table, unsigned port)
{
	FILE    *f = fopen(table, "re");
	char     line[512];
	long     owner = -1;

	if (f == NULL)
		return -1;
	while (owner < 0 && fgets(line, sizeof line, f) != NULL) {
		unsigned address;
		unsigned local;
		unsigned uid;

		if (sscanf(line, " %*u: %8X:%4X %*8X:%*4X %*X %*X:%*X %*X:%*X %*X %u", &address, &local,
		           &uid) == 3 && local == port &&
		    (address == htonl(INADDR_LOOPBACK) || address == htonl(INADDR_ANY)))
			owner = (long)uid;
	}
	fclose(f);
	return owner;
}

/* An entry in the core's log, level 0 debug to 3 error. */
static void say_log(const hull_machine *m, int level, const char *format, ...)
{
	char    text[512];
	va_list args;

	va_start(args, format);
	vsnprintf(text, sizeof text, format, args);
	va_end(args);
	hull_dos_host->log(m->core, level, text);
}

/* All of `n` bytes to a socket, or -1. */
static int send_all(int fd, const uint8_t *data, size_t n)
{
	while (n > 0u) {
		ssize_t sent = send(fd, data, n, MSG_NOSIGNAL);

		if (sent < 0 && errno == EINTR)
			continue;
		if (sent <= 0)
			return -1;
		data += sent;
		n -= (size_t)sent;
	}
	return 0;
}

/* IPX on the machine's segment (section 8, IPX). DOSBox's IPXNET client
 * registers with an IPX header to socket 2 of node 0, and takes the node
 * and network the answer's destination names as its own: here the
 * machine's MAC on the segment and network 0, this one. A packet of its
 * after that goes on the segment as an Ethernet II frame of type 0x8137,
 * as a DOS PC's NIC with Novell's drivers sends IPX, to the node it
 * names; a frame of that type for the MAC, or for every node, comes
 * back to it. One client, the user's, by its owner in /proc/net/udp. */
static int open_ipx(hull_machine *m)
{
	struct sockaddr_in at = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t          size = sizeof at;

	m->ipx_udp = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (m->ipx_udp < 0 || bind(m->ipx_udp, (struct sockaddr *)&at, sizeof at) != 0 ||
	    getsockname(m->ipx_udp, (struct sockaddr *)&at, &size) != 0)
		return -1;
	m->ipx_udp_port = ntohs(at.sin_port);
	return 0;
}

#define IPX_HEADER 30u
#define ETHER_HEADER 14u

static void *relay_ipx(void *arg)
{
	static const uint8_t every[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	hull_machine        *m = arg;
	struct sockaddr_in   client = { 0 };
	int                  known = 0;
	uint8_t              packet[2048];
	uint8_t              frames[8192];
	size_t               have = 0u;

	for (;;) {
		struct pollfd p[2] = { { m->ipx_udp, POLLIN, 0 }, { m->segment_fd, POLLIN, 0 } };
		int           done;

		pthread_mutex_lock(&m->lock);
		done = m->done;
		pthread_mutex_unlock(&m->lock);
		if (done)
			break;
		if (poll(p, 2, 200) <= 0)
			continue;
		if (p[0].revents & POLLIN) {
			struct sockaddr_in from;
			socklen_t          size = sizeof from;
			ssize_t            n = recvfrom(m->ipx_udp, packet + 4u + ETHER_HEADER,
			                                sizeof packet - 4u - ETHER_HEADER, 0,
			                                (struct sockaddr *)&from, &size);
			uint8_t           *ipx = packet + 4u + ETHER_HEADER;
			int                ours = known && from.sin_port == client.sin_port &&
			                          from.sin_addr.s_addr == client.sin_addr.s_addr;
			static const uint8_t none[6] = { 0 };

			if (n < (ssize_t)IPX_HEADER)
				continue;
			if (ipx[16] == 0 && ipx[17] == 2 && memcmp(ipx + 10, none, 6u) == 0) {
				uint8_t answer[IPX_HEADER] = { 0xff, 0xff, 0, IPX_HEADER, 0, 0 };

				/* A registration: the first of the user's is the client. */
				if (!ours) {
					long owner = known ? -1 : socket_owner("/proc/net/udp", ntohs(from.sin_port));

					if (known || owner != (long)getuid()) {
						say_log(m, 2, "IPX on segment %s: a registration from 127.0.0.1:%u refused: %s",
						        m->segment, ntohs(from.sin_port),
						        known ? "the machine's emulator has registered already"
						              : "its owner is not the user");
						continue;
					}
					say_log(m, 1, "IPX on segment %s: the emulator registered from 127.0.0.1:%u, "
					        "its node %02x:%02x:%02x:%02x:%02x:%02x", m->segment, ntohs(from.sin_port),
					        m->mac[0], m->mac[1], m->mac[2], m->mac[3], m->mac[4], m->mac[5]);
				}
				client = from;
				known = 1;
				memcpy(answer + 10, m->mac, 6u);
				answer[17] = 2;
				answer[21] = 1;
				answer[29] = 2;
				sendto(m->ipx_udp, answer, sizeof answer, 0, (struct sockaddr *)&client, sizeof client);
				continue;
			}
			if (ours) {
				size_t   length = ETHER_HEADER + (size_t)n;
				uint8_t *frame = packet + 4u;

				memcpy(frame, ipx + 10, 6u);
				memcpy(frame + 6, m->mac, 6u);
				frame[12] = 0x81;
				frame[13] = 0x37;
				if (length < 60u) {
					memset(frame + length, 0, 60u - length);
					length = 60u;
				}
				packet[0] = (uint8_t)(length >> 24);
				packet[1] = (uint8_t)(length >> 16);
				packet[2] = (uint8_t)(length >> 8);
				packet[3] = (uint8_t)length;
				if (send_all(m->segment_fd, packet, 4u + length) != 0) {
					say_log(m, 2, "IPX on segment %s: the switch's port would not take a frame "
					        "(%s); IPX stops", m->segment, strerror(errno));
					break;
				}
			}
		}
		if (p[1].revents & (POLLIN | POLLHUP | POLLERR)) {
			ssize_t n = read(m->segment_fd, frames + have, sizeof frames - have);

			if (n <= 0) {
				say_log(m, 2, "IPX on segment %s: the switch's port ended (%s); IPX stops",
				        m->segment, n < 0 ? strerror(errno) : "closed");
				break;
			}
			have += (size_t)n;
			/* Each frame its length, four bytes big-endian, before it. */
			while (have >= 4u) {
				size_t         length = (size_t)frames[0] << 24 | (size_t)frames[1] << 16 |
				                        (size_t)frames[2] << 8 | frames[3];
				const uint8_t *frame = frames + 4u;

				if (length > sizeof frames - 4u) {
					say_log(m, 2, "IPX on segment %s: the switch framed %zu bytes, more than the "
					        "%zu a frame here holds; what was read is dropped", m->segment, length,
					        sizeof frames - 4u);
					have = 0u;
					break;
				}
				if (have < 4u + length)
					break;
				if (known && length >= ETHER_HEADER + IPX_HEADER && frame[12] == 0x81 &&
				    frame[13] == 0x37 && (memcmp(frame, m->mac, 6u) == 0 || memcmp(frame, every, 6u) == 0)) {
					size_t ipx_length = (size_t)frame[ETHER_HEADER + 2u] << 8 | frame[ETHER_HEADER + 3u];

					if (ipx_length >= IPX_HEADER && ipx_length <= length - ETHER_HEADER)
						sendto(m->ipx_udp, frame + ETHER_HEADER, ipx_length, 0,
						       (struct sockaddr *)&client, sizeof client);
				}
				memmove(frames, frames + 4u + length, have - 4u - length);
				have -= 4u + length;
			}
		}
	}
	return NULL;
}

/* The emulator's connection joined to the line, until the machine ends.
 * What the line carries while the emulator is not connected is lost, as
 * on a cable nobody has plugged in. */
static void *relay_line(void *arg)
{
	hull_machine *m = arg;
	int           tcp = -1;
	uint8_t       buffer[4096];

	for (;;) {
		struct pollfd p[2] = { { tcp >= 0 ? tcp : m->line_listen, POLLIN, 0 },
		                       { m->line_fd, POLLIN, 0 } };
		int           done;
		ssize_t       n;

		pthread_mutex_lock(&m->lock);
		done = m->done;
		pthread_mutex_unlock(&m->lock);
		if (done)
			break;
		if (poll(p, 2, 200) <= 0)
			continue;
		if (tcp < 0 && (p[0].revents & POLLIN)) {
			struct sockaddr_in peer;
			socklen_t          size = sizeof peer;
			int                c = accept4(m->line_listen, (struct sockaddr *)&peer, &size, SOCK_CLOEXEC);
			long               owner;

			if (c < 0)
				continue;
			owner = socket_owner("/proc/net/tcp", ntohs(peer.sin_port));
			if (owner == (long)getuid()) {
				tcp = c;
				say_log(m, 1, "serial line %s: the emulator's COM%u connected from 127.0.0.1:%u",
				        m->line, m->line_port, ntohs(peer.sin_port));
			} else {
				say_log(m, 2, "serial line %s: a connection to 127.0.0.1:%u refused, from "
				        "127.0.0.1:%u, whose owner is uid %ld, not the user's %ld",
				        m->line, m->line_tcp_port, ntohs(peer.sin_port), owner, (long)getuid());
				close(c);
			}
		} else if (tcp >= 0 && (p[0].revents & (POLLIN | POLLHUP | POLLERR))) {
			n = read(tcp, buffer, sizeof buffer);
			if (n <= 0 || send_all(m->line_fd, buffer, (size_t)n) != 0) {
				say_log(m, 1, "serial line %s: the emulator's connection ended (%s); its COM%u is "
				        "off the line until it connects again", m->line,
				        n < 0 ? strerror(errno) : n == 0 ? "closed" : "the line's port would not take it",
				        m->line_port);
				close(tcp);
				tcp = -1;
			}
		}
		if (p[1].revents & (POLLIN | POLLHUP | POLLERR)) {
			n = read(m->line_fd, buffer, sizeof buffer);
			if (n <= 0) {
				say_log(m, 2, "serial line %s: the core's port for it ended (%s); the machine is "
				        "off the line", m->line, n < 0 ? strerror(errno) : "closed");
				break;
			}
			if (tcp >= 0 && send_all(tcp, buffer, (size_t)n) != 0) {
				say_log(m, 1, "serial line %s: the emulator's connection would not take %zd bytes "
				        "(%s); closed", m->line, n, strerror(errno));
				close(tcp);
				tcp = -1;
			}
		}
	}
	if (tcp >= 0)
		close(tcp);
	return NULL;
}

hull_status hull_dos_create(const hull_dos_engine *engine, hull_core *core, hull_buf plan,
                            hull_machine **out, hull_error *error)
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
	m->engine = engine;
	m->core   = core;
	m->pid    = -1;
	m->line_fd = -1;
	m->line_listen = -1;
	m->segment_fd = -1;
	m->ipx_udp = -1;
	pthread_mutex_init(&m->lock, NULL);
	pthread_cond_init(&m->done_cond, NULL);
	if ((reason = read_plan(m, &doc, &machine)) == NULL &&
	    (reason = make_dir(m)) == NULL) {
		if (m->overlay && make_copy(m) != 0)
			reason = "the directory cannot be copied for the overlay";
		else if ((reason = project_media(m)) != NULL)
			;
		else if (m->line != NULL && listen_line(m) != 0)
			reason = "no TCP port of 127.0.0.1 could be had for the machine's serial line";
		else if (m->segment != NULL && open_ipx(m) != 0)
			reason = "no UDP port of 127.0.0.1 could be had for the machine's IPX";
		else if (engine->write_files(m) != 0)
			reason = "the machine's batch cannot be written";
	}
	if (reason != NULL) {
		/* The detail outlives the machine: the core reads it after. */
		snprintf(said, sizeof said, "%s", reason);
		remove_dir(m);
		release(m);
		return fail(error, HULL_ERR_RUNTIME, said);
	}
	*out = m;
	return HULL_OK;
}

/* What OUT.TXT holds past `*sent`, handed on as the machine's output. */
static void hand_on(hull_machine *m, off_t *sent)
{
	uint8_t buffer[65536];
	int     fd;
	ssize_t n;

	if ((fd = hull_dos_open(m, "OUT.TXT")) < 0)
		return;
	while ((n = pread(fd, buffer, sizeof buffer, *sent)) > 0) {
		hull_dos_host->on_data(m->core, NULL, 1, buffer, (size_t)n);
		*sent += n;
	}
	close(fd);
}

/* Whether the output opens with the shell's word for a command not there. */
static int not_found(const hull_machine *m)
{
	const char *said = m->engine->not_found;
	size_t      length = strlen(said);
	char        head[64];
	int         fd;
	ssize_t     n = 0;

	if (length > sizeof head)
		return 0;
	if ((fd = hull_dos_open(m, "OUT.TXT")) >= 0) {
		n = read(fd, head, length);
		close(fd);
	}
	return n == (ssize_t)length && memcmp(head, said, length) == 0;
}

/* The last line of the emulator's log, for one that ended without a word. */
static void last_line(const hull_machine *m, char *out, size_t cap)
{
	char  path[4200];
	char  line[512];
	FILE *log;

	out[0] = '\0';
	snprintf(path, sizeof path, "%s/emulator.log", m->dir);
	if ((log = fopen(path, "re")) == NULL)
		return;
	while (fgets(line, sizeof line, log) != NULL)
		if (line[0] != '\n' && line[0] != '\r')
			snprintf(out, cap, "%.*s", (int)strcspn(line, "\r\n"), line);
	fclose(log);
}

/* Whether C: holds `name`, in either case, as DOS would find it. */
static int holds(const hull_machine *m, const char *name)
{
	char        path[4200];
	struct stat st;
	size_t      at = (size_t)snprintf(path, sizeof path, "%s/", m->root);

	for (const char *c = name; *c != '\0' && at + 1u < sizeof path; c++)
		path[at++] = (char)toupper((unsigned char)*c);
	path[at] = '\0';
	if (lstat(path, &st) == 0)
		return 1;
	snprintf(path, sizeof path, "%s/%s", m->root, name);
	return lstat(path, &st) == 0;
}

/*
 * The directory the emulator makes in C: for itself -- dosemu2's FreeDOS
 * autoexec makes C:\TMP for its TEMP -- removed once it has gone, where C:
 * had none before and it is still empty: the user's directory is left as
 * the run found it but for what the command wrote. A command that makes
 * that directory itself and leaves it empty loses it the same way.
 */
static void unmake(const hull_machine *m)
{
	char path[4200];

	if (!m->unmade)
		return;
	snprintf(path, sizeof path, "%s/%s", m->root, m->engine->makes);
	rmdir(path);
}

/* Whether the file open at `fd` and the file at `path` hold the same bytes. */
static int files_equal(int fd, const char *path)
{
	static uint8_t a[65536], b[65536];
	int            other = open(path, O_RDONLY | O_CLOEXEC);
	struct stat    x, y;
	int            same;

	if (other < 0)
		return 0;
	same = fstat(fd, &x) == 0 && fstat(other, &y) == 0 && x.st_size == y.st_size;
	for (off_t at = 0; same && at < x.st_size; at += (off_t)sizeof a) {
		ssize_t n = pread(fd, a, sizeof a, at);

		same = n > 0 && pread(other, b, (size_t)n, at) == n && memcmp(a, b, (size_t)n) == 0;
	}
	close(other);
	return same;
}

/* A floppy given as a collection, under direct (a dos machine's default):
 * what DOS wrote to its image taken apart into the collection again when
 * the batch has ended, as the pc class does at power-off (section 5.0),
 * so a program saving to A: saves to the files. The image is compared with
 * the collection first, a floppy nobody wrote costing no taking; where the
 * taking fails the image is kept beside the collection, COLLECTION.unsaved.img.
 * What it did, on the machine's stderr. */
static void write_back(hull_machine *m)
{
	for (unsigned i = 0u; i < m->media_count; i++) {
		char              fresh[4300];
		char              said[4800];
		char              detail[4400] = "";
		char              again[4300];
		hull_media_report report;
		int               fd;
		int               same;

		if (m->overlay || !m->media_floppy[i] || m->media_collection[i] == NULL ||
		    m->media_host[i] == NULL)
			continue;
		snprintf(again, sizeof again, "%s/again%u.img", m->dir, i + 1u);
		if ((fd = open(again, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600)) < 0)
			continue;
		same = hull_media_write(m->media_collection[i], fd, detail, sizeof detail) == 0 &&
		       files_equal(fd, m->media_host[i]);
		close(fd);
		unlink(again);
		if (same)
			continue;
		snprintf(fresh, sizeof fresh, "%s.hull-new", m->media_collection[i]);
		if (hull_media_import(m->media_host[i], fresh, &report, detail, sizeof detail) == 0 &&
		    renameat2(AT_FDCWD, fresh, AT_FDCWD, m->media_collection[i], RENAME_EXCHANGE) == 0) {
			nftw(fresh, remove_one, 16, FTW_DEPTH | FTW_PHYS);
			snprintf(said, sizeof said, "hull: %s written back: %llu files, %llu bytes not "
			         "understood\n", m->media_collection[i], report.files, report.patch_bytes);
		} else {
			char unsaved[4400];

			if (access(fresh, F_OK) == 0)
				nftw(fresh, remove_one, 16, FTW_DEPTH | FTW_PHYS);
			snprintf(unsaved, sizeof unsaved, "%s.unsaved.img", m->media_collection[i]);
			snprintf(said, sizeof said, "hull: %s was not written back (%s): %s\n",
			         m->media_collection[i], detail[0] != '\0' ? detail : strerror(errno),
			         rename(m->media_host[i], unsaved) == 0 ?
			         "its writes are in the image beside it, .unsaved.img" : "and its writes are lost");
		}
		hull_dos_host->on_data(m->core, NULL, 2, (const uint8_t *)said, strlen(said));
	}
}

/* The emulator's output while it runs, and its end once it has gone. */
static void *read_workload(void *arg)
{
	hull_machine   *m = arg;
	struct timespec pause = { 0, POLL_NS };
	off_t           sent = 0;
	int             status = 0;
	int             code;

	for (;;) {
		pid_t got = waitpid(m->pid, &status, WNOHANG);

		hand_on(m, &sent);
		if (got == m->pid || (got < 0 && errno != EINTR))
			break;
		nanosleep(&pause, NULL);
	}
	hand_on(m, &sent);
	unmake(m);
	pthread_mutex_lock(&m->lock);
	m->done = 1;
	pthread_cond_broadcast(&m->done_cond);
	pthread_mutex_unlock(&m->lock);

	code = m->engine->end_code(m, status);
	if (code == 0 && not_found(m))
		code = 127;
	/* Ended with the batch's word: the run is over and its floppies' writes
	 * are kept; killed, or ended without it, they go with the machine. */
	if (code >= 0)
		write_back(m);
	if (code >= 0) {
		hull_dos_host->on_exit(m->core, m, NULL, code, 0);
	} else if (WIFSIGNALED(status)) {
		hull_dos_host->on_exit(m->core, m, NULL, -1, WTERMSIG(status));
	} else {
		char line[400];
		char message[512];

		last_line(m, line, sizeof line);
		snprintf(message, sizeof message, "%s ended without the batch's word: %s",
		         m->engine->name, line[0] != '\0' ? line : "its log is empty");
		hull_dos_host->log(m->core, 3, message);
		hull_dos_host->on_exit(m->core, m, NULL, -1, SIGKILL);
	}
	hull_dos_host->on_state(m->core, m, "stopped");
	return NULL;
}

hull_status hull_dos_start(hull_core *core, hull_machine *m, hull_error *error)
{
	char  log[4200];
	pid_t parent = getpid();

	(void)core;
	snprintf(log, sizeof log, "%s/emulator.log", m->dir);
	m->unmade = m->engine->makes != NULL && !holds(m, m->engine->makes);
	/* Its serial line's port, from the core's relay. */
	if (m->line != NULL) {
		static char detail[256];

		if (hull_dos_host->struct_size < offsetof(hull_host_ops, line) + sizeof hull_dos_host->line ||
		    hull_dos_host->line == NULL)
			return fail(error, HULL_ERR_RUNTIME, "the core has no serial lines");
		if ((m->line_fd = hull_dos_host->line(m->core, m->line, detail, sizeof detail)) < 0)
			return fail(error, HULL_ERR_RUNTIME, detail);
	}
	/* And its segment's, from the core's switch. */
	if (m->segment != NULL) {
		static char detail[256];

		if (hull_dos_host->struct_size < offsetof(hull_host_ops, segment) + sizeof hull_dos_host->segment ||
		    hull_dos_host->segment == NULL)
			return fail(error, HULL_ERR_RUNTIME, "the core has no switch for a segment");
		if ((m->segment_fd = hull_dos_host->segment(m->core, m->segment, detail, sizeof detail)) < 0)
			return fail(error, HULL_ERR_RUNTIME, detail);
	}
	m->pid = fork();
	if (m->pid < 0)
		return fail(error, HULL_ERR_RUNTIME, "the emulator could not be started");
	if (m->pid == 0) {
		int null = open("/dev/null", O_RDONLY);
		int out = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0600);

		if (null < 0 || out < 0 || dup2(null, 0) < 0 || dup2(out, 1) < 0 || dup2(out, 2) < 0 ||
		    setsid() < 0 || prctl(PR_SET_PDEATHSIG, SIGKILL, 0L, 0L, 0L) != 0 ||
		    getppid() != parent || prctl(PR_SET_NO_NEW_PRIVS, 1L, 0L, 0L, 0L) != 0)
			_exit(126);
		close_range(3u, ~0u, 0);
		m->engine->exec_child(m);
		dprintf(2, "%s, which a dos machine of that engine needs: %s\n", m->engine->name,
		        strerror(errno));
		_exit(127);
	}
	if (m->line_fd >= 0 && pthread_create(&m->line_relay, NULL, relay_line, m) == 0)
		m->line_relaying = 1;
	if (m->segment_fd >= 0 && pthread_create(&m->ipx_relay, NULL, relay_ipx, m) == 0)
		m->ipx_relaying = 1;
	if (pthread_create(&m->reader, NULL, read_workload, m) != 0) {
		kill(m->pid, SIGKILL);
		waitpid(m->pid, NULL, 0);
		return fail(error, HULL_ERR_INTERNAL, "the reader thread could not start");
	}
	m->reading = 1;
	hull_dos_host->on_state(m->core, m, "running");
	return HULL_OK;
}

/* Until the emulator is reaped or `ms` pass: 1 if it was. */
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

/* TERM, then KILL after `timeout_ms`. The reader reaps it, so the pid is
 * signalled only while it is not done, under the lock. */
hull_status hull_dos_stop(hull_core *core, hull_machine *m, int timeout_ms, hull_error *error)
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

hull_status hull_dos_destroy(hull_core *core, hull_machine *m, hull_error *error)
{
	if (m == NULL)
		return HULL_OK;
	if (m->reading) {
		hull_dos_stop(core, m, 0, error);
		pthread_join(m->reader, NULL);
	} else if (m->pid > 0) {
		kill(m->pid, SIGKILL);
		waitpid(m->pid, NULL, 0);
		pthread_mutex_lock(&m->lock);
		m->done = 1;
		pthread_mutex_unlock(&m->lock);
	}
	if (m->line_relaying)
		pthread_join(m->line_relay, NULL);
	if (m->ipx_relaying)
		pthread_join(m->ipx_relay, NULL);
	remove_dir(m);
	release(m);
	return HULL_OK;
}

hull_status hull_dos_signal(hull_core *core, hull_machine *m, hull_stream *stream, int signum,
                            hull_error *error)
{
	(void)core;
	if (stream != NULL)
		return fail(error, HULL_ERR_UNSUPPORTED, "a dos machine has no commands but its own");
	pthread_mutex_lock(&m->lock);
	if (!m->done && m->pid > 0)
		kill(m->pid, signum);
	pthread_mutex_unlock(&m->lock);
	return HULL_OK;
}

/* The emulator stopped where it is, emulated CPU and all, and let go on. */
hull_status hull_dos_pause(hull_core *core, hull_machine *m, int paused, hull_error *error)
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

hull_status hull_dos_stats(hull_core *core, hull_machine *m, hull_buf *out, hull_error *error)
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
