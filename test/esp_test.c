/*
 * esp_test.c -- which of hull's builds of Espressif's qemu a board runs on
 * (hull_esp_own_pick, engine/esp.h): HULL_ESP_LORA_QEMU's where it is set;
 * the user's cache's before the hull-esp-qemu package's only where it is no
 * older; the package's where the cache has none; and the reason said.
 * In a scratch directory of the caller's naming.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp.h"

static unsigned cases;
static unsigned failures;
static char     root[PATH_MAX];

static void make_dir(const char *path)
{
	char  copy[4200];
	char *at;

	snprintf(copy, sizeof copy, "%s", path);
	for (at = copy + 1; (at = strchr(at, '/')) != NULL; at++) {
		*at = '\0';
		if (mkdir(copy, 0755) != 0 && errno != EEXIST)
			perror(copy);
		*at = '/';
	}
	if (mkdir(copy, 0755) != 0 && errno != EEXIST)
		perror(copy);
}

/* An emulator `name` under TREE/hull/bin, and TREE/hull/stamp of `stamp`,
 * or none where NULL. */
static void tree(const char *dir, const char *name, const char *stamp)
{
	char  path[4200];
	FILE *out;

	snprintf(path, sizeof path, "%s/hull/bin", dir);
	make_dir(path);
	snprintf(path, sizeof path, "%s/hull/bin/%s", dir, name);
	if ((out = fopen(path, "w")) != NULL) {
		fputs("#!/bin/sh\n", out);
		fclose(out);
	}
	chmod(path, 0755);
	snprintf(path, sizeof path, "%s/hull/stamp", dir);
	unlink(path);
	if (stamp != NULL && (out = fopen(path, "w")) != NULL) {
		fputs(stamp, out);
		fclose(out);
	}
}

/* That `named`, `cache` and `package` pick `want`, a path under root or
 * none, with `said` in the reason. */
static void check(const char *what, const char *named, const char *cache, const char *package,
                  const char *want, const char *said)
{
	char cache_dir[2200];
	char package_dir[2200];
	char got[4200];
	char why[2600];
	char wanted[4200];
	int  found;

	snprintf(cache_dir, sizeof cache_dir, "%.1900s/%.200s", root, cache);
	snprintf(package_dir, sizeof package_dir, "%.1900s/%.200s", root, package);
	found = hull_esp_own_pick(named, cache_dir, package_dir, "qemu-system-xtensa", got, sizeof got,
	                          why, sizeof why) == 0;
	snprintf(wanted, sizeof wanted, "%s/%s", root, want != NULL ? want : "");
	cases++;
	if (want == NULL ? found : !found || strcmp(got, wanted) != 0 || strstr(why, said) == NULL) {
		failures++;
		printf("FAIL %s:\n  got  %s (%s)\n  want %s (%s)\n", what, found ? got : "none", why,
		       want != NULL ? wanted : "none", said);
	}
}

int main(int argc, char **argv)
{
	char named[2200];

	if (argc != 2) {
		fprintf(stderr, "usage: esp_test SCRATCH\n");
		return 2;
	}
	make_dir(argv[1]);
	if (realpath(argv[1], root) == NULL) {
		perror(argv[1]);
		return 2;
	}

	check("neither there", NULL, "none-cache", "none-package", NULL, "");

	tree((snprintf(named, sizeof named, "%.1900s/p1", root), named), "qemu-system-xtensa",
	     "hull 0.90-070\npatch aaaa\n");
	check("the package's, the cache having none", NULL, "c-none", "p1",
	      "p1/hull/bin/qemu-system-xtensa", "package's: the only one");

	/* The case hal9001 met: a cache build from before stamps, beside the
	 * package's, which has the WiFi air the old one lacks. */
	tree((snprintf(named, sizeof named, "%.1900s/c1", root), named), "qemu-system-xtensa", NULL);
	check("an unstamped cache build loses to a stamped package", NULL, "c1", "p1",
	      "p1/hull/bin/qemu-system-xtensa", "refused: it has no stamp");

	tree((snprintf(named, sizeof named, "%.1900s/c2", root), named), "qemu-system-xtensa",
	     "hull 0.90-064\npatch bbbb\n");
	check("an older cache build of another patch loses", NULL, "c2", "p1",
	      "p1/hull/bin/qemu-system-xtensa", "refused: it is older");

	tree((snprintf(named, sizeof named, "%.1900s/c3", root), named), "qemu-system-xtensa",
	     "hull 0.90-071\npatch cccc\n");
	check("a newer cache build wins: one's own", NULL, "c3", "p1",
	      "c3/hull/bin/qemu-system-xtensa", "own build wins");

	tree((snprintf(named, sizeof named, "%.1900s/c4", root), named), "qemu-system-xtensa",
	     "hull 0.90-064\npatch aaaa\n");
	check("an earlier version of the same patch is the same build", NULL, "c4", "p1",
	      "c4/hull/bin/qemu-system-xtensa", "own build wins");

	tree((snprintf(named, sizeof named, "%.1900s/p2", root), named), "qemu-system-xtensa", NULL);
	check("an unstamped package: the cache's, as before", NULL, "c1", "p2",
	      "c1/hull/bin/qemu-system-xtensa", "own build wins");

	tree((snprintf(named, sizeof named, "%.1900s/mine", root), named), "qemu-system-xtensa", NULL);
	snprintf(named, sizeof named, "%.1900s/mine/hull/bin/qemu-system-xtensa", root);
	check("HULL_ESP_LORA_QEMU wins over both", named, "c3", "p1",
	      "mine/hull/bin/qemu-system-xtensa", "HULL_ESP_LORA_QEMU names it");

	if (hull_esp_version_cmp("0.90-070", "0.90-071") >= 0 || hull_esp_version_cmp("0.91", "0.90-099") <= 0 ||
	    hull_esp_version_cmp("1.02", "1.02") != 0 || hull_esp_version_cmp("1.02-001", "1.02") <= 0) {
		failures++;
		printf("FAIL versions compared\n");
	}
	cases++;
	printf("esp: %u cases, %u failed\n", cases, failures);
	return failures != 0u;
}
