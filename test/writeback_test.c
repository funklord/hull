/*
 * writeback_test.c -- a tree dumped out of an image and made a directory's
 * again (engine/writeback.c, project.md section 3.9's rule 2), without a
 * machine: what may take a file from the user's own directory, and what
 * may not. The dump is held to a debugfs of the test's own, a script that
 * says what the real one says when its disk is full and exits 0 as it does,
 * and to the real one where e2fsprogs is there. It writes only under
 * $BUILD_DIR/test/writeback, cleared at its start and its end, and ends by
 * an alarm where a step hangs.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "writeback.h"

static int cases;
static int failures;

static void check(const char *name, int ok, const char *detail)
{
	cases++;
	if (ok)
		return;
	failures++;
	printf("FAIL: %s%s%s\n", name, detail[0] != '\0' ? ": " : "", detail);
}

static void put(const char *path, const char *text, mode_t mode)
{
	FILE *f = fopen(path, "w");

	if (f == NULL || fputs(text, f) < 0 || fclose(f) != 0 || chmod(path, mode) != 0) {
		printf("writeback_test: %s: %s\n", path, strerror(errno));
		exit(2);
	}
}

static int holds(const char *path, const char *text)
{
	char    found[64] = "";
	int     fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW);
	ssize_t n = fd >= 0 ? read(fd, found, sizeof found - 1u) : -1;

	if (fd >= 0)
		close(fd);
	return n >= 0 && strcmp(found, text) == 0;
}

int main(void)
{
	const char *build = getenv("BUILD_DIR");
	const char *mke2fs = access("/usr/sbin/mke2fs", X_OK) == 0 ? "/usr/sbin/mke2fs" :
	                     access("/sbin/mke2fs", X_OK) == 0 ? "/sbin/mke2fs" : NULL;
	const char *debugfs = access("/usr/sbin/debugfs", X_OK) == 0 ? "/usr/sbin/debugfs" :
	                      access("/sbin/debugfs", X_OK) == 0 ? "/sbin/debugfs" : NULL;
	char        why[600] = "";
	char        fake[PATH_MAX];
	int         test;

	if (build == NULL || (test = open(build, O_RDONLY | O_DIRECTORY)) < 0 || fchdir(test) != 0 ||
	    (mkdir("test", 0755) != 0 && errno != EEXIST) || chdir("test") != 0) {
		printf("writeback_test: BUILD_DIR names no directory\n");
		return 2;
	}
	close(test);
	test = open(".", O_RDONLY | O_DIRECTORY);
	hull_writeback_remove(test, "writeback");
	if (mkdir("writeback", 0755) != 0 || chdir("writeback") != 0 || mkdir("stage", 0755) != 0 ||
	    mkdir("dir", 0755) != 0 || mkdir("machine", 0755) != 0 ||
	    mkdir("machine/writeback", 0755) != 0) {
		printf("writeback_test: its directory could not be made: %s\n", strerror(errno));
		return 2;
	}
	alarm(60);

	/* Files the guest made where the directory has a FIFO and a symlink. */
	put("stage/pipe", "a file now\n", 0644);
	put("stage/link", "a file too\n", 0644);
	put("stage/same", "same\n", 0644);
	put("outside", "outside\n", 0644);
	put("dir/same", "same\n", 0644);
	put("dir/gone", "gone\n", 0644);
	check("the directory could be filled", mkfifo("dir/pipe", 0644) == 0 &&
	      mkfifo("dir/kept", 0644) == 0 && symlink("../outside", "dir/link") == 0, "");
	check("a tree over a directory with a FIFO in it",
	      hull_writeback_mirror("stage", "dir", why, sizeof why) == 0, why);
	check("the FIFO is the guest's file", holds("dir/pipe", "a file now\n"), "");
	check("the symlink is the guest's file", holds("dir/link", "a file too\n"), "");
	check("what it named is as it was", holds("outside", "outside\n"), "");
	check("a file the guest removed is gone", access("dir/gone", F_OK) != 0, "");
	check("a FIFO the dump does not carry stays", access("dir/kept", F_OK) == 0, "");

	/* A dump cut short by a full disk, which debugfs ends with 0. */
	put("fake", "#!/bin/sh\necho 'debugfs 1.47.2 (1-Jan-2025)' >&2\n"
	    "echo 'rdump: Operation not permitted while changing ownership of writeback/a' >&2\n"
	    "[ ! -e full ] || echo 'rdump: No space left on device while writing file' >&2\n", 0755);
	if (realpath("fake", fake) == NULL)
		return 2;
	why[0] = '\0';
	check("an owner not given is no failure",
	      hull_writeback_dump(fake, "machine", why, sizeof why) == 0, why);
	put("machine/full", "", 0644);
	check("a dump cut short is one",
	      hull_writeback_dump(fake, "machine", why, sizeof why) != 0 &&
	      strstr(why, "No space left on device") != NULL, why);
	unlink("machine/full");
	check("no debugfs is one",
	      hull_writeback_dump("/nonexistent", "machine", why, sizeof why) != 0, "");

	if (mke2fs != NULL && debugfs != NULL) {
		char command[PATH_MAX];

		snprintf(command, sizeof command, "%s -q -t ext4 -d stage machine/root.img 4M "
		         "> /dev/null 2>&1", mke2fs);
		why[0] = '\0';
		check("an image made", system(command) == 0, "");
		check("an image dumped whole",
		      hull_writeback_dump(debugfs, "machine", why, sizeof why) == 0 &&
		      holds("machine/writeback/pipe", "a file now\n"), why);
	} else {
		printf("writeback: the real debugfs not tried: no e2fsprogs\n");
	}

	check("the test's directory could be removed",
	      chdir("..") == 0 && hull_writeback_remove(test, "writeback") == 0, strerror(errno));
	close(test);
	printf("writeback: %d cases, %d failed\n", cases, failures);
	return failures != 0;
}
