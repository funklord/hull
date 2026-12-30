/*
 * bootdriver.c -- `hull media boot-driver IMAGE ahci|ide
 * [--discard-windows-state]`: a Windows guest's disk made to start the
 * drivers of the controller hull gives it, at boot.
 *
 * A Windows starts at boot only the storage drivers of the controller it
 * was installed on; moved to another -- a VMware machine's LSI or NVMe
 * disk, which hull gives as SATA (AHCI), say -- it cannot read its own
 * disk and stops with 0x7B, INACCESSIBLE_BOOT_DEVICE. The repair is the
 * Start value of the new controller's drivers, 0, and the StartOverride
 * key Windows 8 and later keep beside it gone, in the SYSTEM hive of the
 * guest's disk. That is a write into the user's disk, so it is a command
 * of its own and never a side effect of a run (project.md section 3.2).
 *
 * The disk is reached by libguestfs's own appliance, rootless
 * (LIBGUESTFS_BACKEND=direct unless the user chose one), the hive edited
 * here with hivexregedit and put back, then read back from the disk.
 *
 * What Windows left unfinished is refused unless --discard-windows-state
 * says to drop it: a volume left hibernated -- Fast Startup's shutdown --
 * whose hibernation file Windows would resume from with the old hive in
 * mind (removed, so it boots cold), and a volume not cleanly unmounted --
 * the state of one a failed boot on the new controller has already been
 * tried on, measured -- whose NTFS journal ntfs-3g resets. A hive with
 * changes still in its transaction logs is refused either way: Windows
 * replays them over it at boot, and nothing here can.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "bootdriver.h"

#define OUT_CAP 65536u

/* `argv` run with `input` on its stdin, its stdout into `out`, its stderr
 * the user's: its exit status, or -1 where it did not run. */
static int run_capture(const char *const *argv, const char *input, char *out, size_t cap)
{
	int    in_pipe[2];
	int    out_pipe[2];
	pid_t  pid;
	int    status;
	size_t at = 0u;

	if (pipe2(in_pipe, O_CLOEXEC) != 0)
		return -1;
	if (pipe2(out_pipe, O_CLOEXEC) != 0) {
		close(in_pipe[0]);
		close(in_pipe[1]);
		return -1;
	}
	if ((pid = fork()) == 0) {
		dup2(in_pipe[0], 0);
		dup2(out_pipe[1], 1);
		if (getenv("LIBGUESTFS_BACKEND") == NULL)
			setenv("LIBGUESTFS_BACKEND", "direct", 1);
		execvp(argv[0], (char *const *)argv);
		_exit(127);
	}
	close(in_pipe[0]);
	close(out_pipe[1]);
	if (pid < 0) {
		close(in_pipe[1]);
		close(out_pipe[0]);
		return -1;
	}
	if (input != NULL) {
		/* One that is not there has gone before it is written to: that
		 * is its exit status's to say, not the end of hull. */
		void (*was)(int) = signal(SIGPIPE, SIG_IGN);
		size_t length = strlen(input);

		for (size_t put = 0u; put < length;) {
			ssize_t n = write(in_pipe[1], input + put, length - put);

			if (n <= 0)
				break;
			put += (size_t)n;
		}
		signal(SIGPIPE, was);
	}
	close(in_pipe[1]);
	for (ssize_t n; at + 1u < cap && (n = read(out_pipe[0], out + at, cap - 1u - at)) > 0;)
		at += (size_t)n;
	out[at] = '\0';
	close(out_pipe[0]);
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/* Whether `path` may stand in a guestfish script between quotes. */
static int plain(const char *path)
{
	return strpbrk(path, "\"\\\n\r") == NULL;
}

/* A file's whole text, or NULL. */
static char *read_text(const char *path)
{
	FILE  *in = fopen(path, "re");
	char  *text = NULL;
	size_t length = 0u;

	if (in == NULL)
		return NULL;
	if (getdelim(&text, &length, '\0', in) < 0) {
		free(text);
		text = NULL;
	}
	fclose(in);
	return text;
}

/* The key `key` of the SYSTEM hive at `hive`, exported as .reg text into
 * `out`: 0, or -1 where hivexregedit could not. */
static int export_key(const char *hive, const char *key, char *out, size_t cap)
{
	/* Strings printed as they are: Windows 11's hive holds strings
	 * hivexregedit cannot decode, and only DWORDs are read from this. */
	const char *const argv[] = { "hivexregedit", "--unsafe-printable-strings", "--export", "--prefix",
		                     "HKEY_LOCAL_MACHINE\\SYSTEM", hive, key, NULL };

	return run_capture(argv, NULL, out, cap) == 0 ? 0 : -1;
}

/* A DWORD value `name` of the export `text`'s first key: 0 with `*value`,
 * or -1 where it has none. */
static int dword_of(const char *text, const char *name, unsigned long *value)
{
	char        want[64];
	const char *at;

	snprintf(want, sizeof want, "\"%s\"=dword:", name);
	if ((at = strstr(text, want)) == NULL)
		return -1;
	*value = strtoul(at + strlen(want), NULL, 16);
	return 0;
}

int hull_boot_driver(const char *image, const char *kind, int discard_state, char *why, size_t cap)
{
	static const char *const ahci[] = { "storahci", "msahci", NULL };
	static const char *const ide[] = { "intelide", "pciide", "atapi", NULL };
	const char *const       *drivers;
	char                     dir[] = "/tmp/hull-boot-driver-XXXXXX";
	char                     hive[64], reg[64], script[2048], device[64] = "";
	char                    *out = NULL;
	char                    *text = NULL;
	int                      probe = -1, result = -1, found = 0;
	unsigned long            current = 0u;

	why[0] = '\0';
	if (strcmp(kind, "ahci") == 0)
		drivers = ahci;
	else if (strcmp(kind, "ide") == 0)
		drivers = ide;
	else
		return snprintf(why, cap, "the controller is ahci, q35's SATA, or ide, a pc machine's"), -1;
	if ((out = malloc(OUT_CAP)) == NULL)
		return snprintf(why, cap, "out of memory"), -1;
	if (access(image, R_OK | W_OK) != 0 || !plain(image)) {
		free(out);
		return snprintf(why, cap, "%s cannot be read and written, or its name holds a quote", image), -1;
	}
	if (mkdtemp(dir) == NULL) {
		free(out);
		return snprintf(why, cap, "a scratch directory cannot be made: %s", strerror(errno)), -1;
	}
	snprintf(hive, sizeof hive, "%s/SYSTEM", dir);
	snprintf(reg, sizeof reg, "%s/boot.reg", dir);

	/* Which NTFS volume holds Windows, and how Windows left it. */
	{
		const char *const argv[] = { "guestfish", "--ro", "-a", image, NULL };

		if (run_capture(argv, "run\nlist-filesystems\n", out, OUT_CAP) != 0) {
			snprintf(why, cap, "guestfish could not read %s: is libguestfs-tools installed, and the "
			         "machine stopped?", image);
			goto done;
		}
	}
	for (char *line = strtok(out, "\n"); line != NULL && !found; line = strtok(NULL, "\n")) {
		char  candidate[64];
		char  answer[256];
		char *colon = strstr(line, ": ntfs");

		if (colon == NULL || (size_t)(colon - line) >= sizeof candidate)
			continue;
		snprintf(candidate, sizeof candidate, "%.*s", (int)(colon - line), line);
		snprintf(script, sizeof script,
		         "run\nntfs-3g-probe true %s\nmount-ro %s /\nis-file /Windows/System32/config/SYSTEM\n"
		         "-download /Windows/System32/config/SYSTEM \"%s\"\n",
		         candidate, candidate, hive);
		{
			const char *const argv[] = { "guestfish", "--ro", "-a", image, NULL };

			if (run_capture(argv, script, answer, sizeof answer) != 0)
				continue;
		}
		if (strstr(answer, "true") != NULL && access(hive, R_OK) == 0) {
			snprintf(device, sizeof device, "%s", candidate);
			probe = atoi(answer);
			found = 1;
		}
	}
	if (!found) {
		snprintf(why, cap, "no NTFS volume of %s holds Windows' SYSTEM hive", image);
		goto done;
	}
	if (probe == 14 && !discard_state) {
		snprintf(why, cap, "Windows left %s on %s hibernated (Fast Startup): written to, it would "
		         "resume over the change. Shut it down fully where it last ran (shutdown /s /f /t 0), "
		         "or add --discard-windows-state, which removes the hibernation file so that it boots "
		         "cold", device, image);
		goto done;
	}
	if (probe == 15 && !discard_state) {
		snprintf(why, cap, "Windows' volume %s on %s was not cleanly unmounted -- as after a boot "
		         "that stopped with 0x7B: add --discard-windows-state, which has ntfs-3g reset its "
		         "journal, or let chkdsk run where it last booted", device, image);
		goto done;
	}
	if (probe != 0 && probe != 14 && probe != 15) {
		snprintf(why, cap, "Windows' volume %s on %s cannot be written (ntfs-3g.probe %d)", device,
		         image, probe);
		goto done;
	}

	/* A hive whose two sequence numbers differ has changes in its
	 * transaction logs (SYSTEM.LOG1, .LOG2) that Windows replays over it
	 * at its next boot, which hivex does not: an edit could be undone or
	 * worse. A full shutdown leaves the hive clean. */
	{
		unsigned char head[12];
		int           fd = open(hive, O_RDONLY | O_CLOEXEC);
		int           got = fd >= 0 && read(fd, head, sizeof head) == (ssize_t)sizeof head;

		if (fd >= 0)
			close(fd);
		if (!got || memcmp(head, "regf", 4u) != 0) {
			snprintf(why, cap, "the SYSTEM hive on %s is not a registry hive", image);
			goto done;
		}
		if (memcmp(head + 4, head + 8, 4u) != 0) {
			snprintf(why, cap, "the SYSTEM hive on %s has changes Windows has not yet written into it "
			         "(its sequence numbers differ), which it would replay over this one: shut Windows "
			         "down fully where it last ran (shutdown /s /f /t 0), not by Fast Startup", image);
			goto done;
		}
	}

	/* The current control set, and the drivers' keys in it. */
	if (export_key(hive, "\\Select", out, OUT_CAP) != 0 || dword_of(out, "Current", &current) != 0 ||
	    current == 0u || current > 999u) {
		snprintf(why, cap, "the SYSTEM hive on %s says no current control set", image);
		goto done;
	}
	{
		FILE *file = fopen(reg, "we");
		int   any = 0;

		if (file == NULL) {
			snprintf(why, cap, "%s cannot be written", reg);
			goto done;
		}
		fprintf(file, "Windows Registry Editor Version 5.00\n\n");
		for (unsigned i = 0u; drivers[i] != NULL; i++) {
			char key[160];

			snprintf(key, sizeof key, "\\ControlSet%03lu\\Services\\%s", current, drivers[i]);
			if (export_key(hive, key, out, OUT_CAP) != 0)
				continue;
			any = 1;
			fprintf(file, "[HKEY_LOCAL_MACHINE\\SYSTEM%s]\n\"Start\"=dword:00000000\n\n", key);
			if (strstr(out, "\\StartOverride]") != NULL)
				fprintf(file, "[-HKEY_LOCAL_MACHINE\\SYSTEM%s\\StartOverride]\n\n", key);
			printf("%s: %s starts at boot\n", image, drivers[i]);
			/* Windows 7's AHCI driver is msahci, 8's on storahci. */
			if (drivers == ahci)
				break;
		}
		fclose(file);
		if (!any) {
			snprintf(why, cap, "this Windows has no %s driver to start (%s): give its disk %s",
			         kind, drivers[0], drivers == ahci ? "(machine pc), IDE" : "(machine q35), SATA");
			goto done;
		}
	}
	{
		const char *const argv[] = { "hivexregedit", "--merge", "--prefix", "HKEY_LOCAL_MACHINE\\SYSTEM",
			                     hive, reg, NULL };

		if (run_capture(argv, NULL, out, OUT_CAP) != 0) {
			snprintf(why, cap, "hivexregedit could not change the hive");
			goto done;
		}
	}

	/* Put back, and read back from the disk. */
	snprintf(script, sizeof script, "run\nmount-options \"%s\" %s /\nupload \"%s\" "
	         "/Windows/System32/config/SYSTEM\numount-all\n",
	         probe == 14 ? "remove_hiberfile" : "", device, hive);
	{
		const char *const argv[] = { "guestfish", "-a", image, NULL };

		if (run_capture(argv, script, out, OUT_CAP) != 0) {
			snprintf(why, cap, "the changed hive could not be written back to %s", image);
			goto done;
		}
	}
	unlink(hive);
	snprintf(script, sizeof script, "run\nmount-ro %s /\ndownload /Windows/System32/config/SYSTEM \"%s\"\n",
	         device, hive);
	{
		const char *const argv[] = { "guestfish", "--ro", "-a", image, NULL };
		unsigned long     start = 99u;
		char              key[160];

		snprintf(key, sizeof key, "\\ControlSet%03lu\\Services\\%s", current,
		         drivers == ahci && (text = read_text(reg)) != NULL && strstr(text, "msahci]") != NULL ?
		         "msahci" : drivers[0]);
		if (drivers == ahci)
			free(text);
		if (run_capture(argv, script, out, OUT_CAP) != 0 || export_key(hive, key, out, OUT_CAP) != 0 ||
		    dword_of(out, "Start", &start) != 0 || start != 0u) {
			snprintf(why, cap, "%s did not read back as starting at boot", key);
			goto done;
		}
	}
	if (probe == 14)
		printf("%s: Windows' hibernation discarded: it boots cold\n", image);
	if (probe == 15)
		printf("%s: the volume's unfinished NTFS journal discarded\n", image);
	result = 0;
done:
	unlink(hive);
	unlink(reg);
	rmdir(dir);
	free(out);
	return result;
}
