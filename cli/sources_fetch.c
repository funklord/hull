/*
 * sources_fetch.c -- a set of sources.conf (project.md section 5.4): the
 * files a phone needs, downloaded and unpacked into the user's cache.
 *
 * The set is read from ~/.config/hull/sources.conf where that names it,
 * else from the tree's sources.conf compiled in, so the file a user keeps
 * holds only the sets they chose to change. Each file is downloaded into
 * a staging directory beside the set's, held to its sha256 as it comes
 * (kernel_fetch.c), its members' names checked -- none absolute, none
 * through `..` -- and unpacked by the host's unzip or tar; the archive
 * then goes, the SDK's alone being 2 GB. A record of the sha256s, and a
 * rename, finish it: a set half fetched is never where a machine looks,
 * and one fetched from other sha256s is refused rather than overwritten.
 * A set that says (within SET) goes into that one's directory, fetched
 * first where it is not there: another Android for the SDK's emulator.
 */

#define _GNU_SOURCE

#include "sources_fetch.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "access.h"
#include "kernel_fetch.h"
#include "sexpr.h"
#include "sources_conf.h"

#define MAX_FILES 16u

typedef struct source_file {
	char url[1024];
	char sha256[65];
	char into[256];
} source_file;

typedef struct source_set {
	char        directory[256];
	char        within[64];      /* the set whose directory holds it, or "" */
	source_file file[MAX_FILES];
	unsigned    count;
} source_set;

/* A path of the set's own: relative, no `..`, nothing to split a command
 * or an option on. */
static int plain_relative(const char *s)
{
	return s[0] != '/' && strstr(s, "..") == NULL && strpbrk(s, "'\"\\$`\n") == NULL;
}

/* Whether `form` is a list whose first word is `word`. */
static int named_list(const hull_sexpr_doc *doc, const hull_sexpr_form *form, const char *word)
{
	hull_sexpr_form head;

	return form->kind == HULL_SEXPR_LIST && hull_sexpr_child(doc, form, &head) &&
	       hull_sexpr_is(doc, &head, word);
}

/* `(key value)`'s value in `record`, by hull_sexpr_value, which reads a
 * readable document's strings as hull_access_text, a canonical one's
 * reader, does not. */
static int text_of(const hull_sexpr_doc *doc, const hull_sexpr_form *record, const char *key,
                   char *out, size_t cap)
{
	hull_sexpr_form entry;
	hull_sexpr_form head;
	hull_sexpr_form value;
	size_t          length = 0u;

	if (!hull_access_find(doc, record, key, &entry) || !hull_sexpr_child(doc, &entry, &head) ||
	    !hull_sexpr_next(doc, &head, &value) ||
	    hull_sexpr_value(doc, &value, (uint8_t *)out, cap - 1u, &length) != HULL_SEXPR_OK)
		return 0;
	out[length] = '\0';
	return 1;
}

/* The set `name` from `text`: 1 found and read, 0 not named, -1 named
 * and wrong, with `why`. */
static int read_set(const char *text, size_t length, const char *name, source_set *set,
                    char *why, size_t cap)
{
	hull_sexpr_doc  doc;
	hull_sexpr_form top;
	hull_sexpr_form record;
	hull_sexpr_form item;
	int             more;

	if (hull_sexpr_open(&doc, (const uint8_t *)text, length, HULL_SEXPR_READABLE, NULL) !=
	    HULL_SEXPR_OK || !hull_sexpr_first(&doc, &top) || !named_list(&doc, &top, "sources")) {
		snprintf(why, cap, "sources.conf is not one (sources ...)");
		return -1;
	}
	if (!hull_access_find(&doc, &top, name, &record))
		return 0;
	memset(set, 0, sizeof *set);
	if (!text_of(&doc, &record, "within", set->within, sizeof set->within))
		set->within[0] = '\0';
	if (!text_of(&doc, &record, "directory", set->directory, sizeof set->directory) ||
	    !plain_relative(set->directory) || set->directory[0] == '\0' ||
	    (set->within[0] == '\0' && strchr(set->directory, '/') != NULL)) {
		snprintf(why, cap, "sources.conf's %s names no (directory \"NAME\") of one word", name);
		return -1;
	}
	hull_sexpr_child(&doc, &record, &item);
	for (more = hull_sexpr_next(&doc, &item, &item); more;
	     more = hull_sexpr_next(&doc, &item, &item)) {
		source_file *f;

		if (!named_list(&doc, &item, "file"))
			continue;
		if (set->count == MAX_FILES) {
			snprintf(why, cap, "sources.conf's %s has too many files", name);
			return -1;
		}
		f = &set->file[set->count++];
		if (!text_of(&doc, &item, "url", f->url, sizeof f->url) || strncmp(f->url, "https://", 8u) != 0 ||
		    !text_of(&doc, &item, "sha256", f->sha256, sizeof f->sha256) || strlen(f->sha256) != 64u ||
		    strspn(f->sha256, "0123456789abcdef") != 64u ||
		    !text_of(&doc, &item, "into", f->into, sizeof f->into) || !plain_relative(f->into)) {
			snprintf(why, cap, "sources.conf's %s has a (file ...) without an https (url ...), a "
			         "(sha256 ...) of 64 hex digits, or a relative (into ...)", name);
			return -1;
		}
	}
	if (set->count == 0u) {
		snprintf(why, cap, "sources.conf's %s has no (file ...)", name);
		return -1;
	}
	return 1;
}

/* The user's sources.conf, whole, or NULL. */
static char *user_conf(size_t *length)
{
	const char *config = getenv("XDG_CONFIG_HOME");
	const char *home = getenv("HOME");
	char        path[4200];
	char       *text;
	FILE       *in;

	if (config != NULL && config[0] == '/')
		snprintf(path, sizeof path, "%s/hull/sources.conf", config);
	else if (home != NULL && home[0] == '/')
		snprintf(path, sizeof path, "%s/.config/hull/sources.conf", home);
	else
		return NULL;
	if ((in = fopen(path, "re")) == NULL || (text = malloc(262144u)) == NULL) {
		if (in != NULL)
			fclose(in);
		return NULL;
	}
	*length = fread(text, 1u, 262144u, in);
	fclose(in);
	return text;
}

/* `argv` run, its stdout into `out` where given; its exit status, or -1. */
static int run(const char *const *argv, FILE *out)
{
	pid_t pid = fork();
	int   status;

	if (pid < 0)
		return -1;
	if (pid == 0) {
		int null = open("/dev/null", O_RDWR | O_CLOEXEC);

		dup2(null, 0);
		dup2(out != NULL ? fileno(out) : null, 1);
		execvp(argv[0], (char *const *)argv);
		_exit(127);
	}
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/* An archive's members, listed by `list`: none absolute, none through
 * `..`. 0, or -1. */
static int members_inside(const char *const *list)
{
	FILE *names = tmpfile();
	char  line[4200];
	int   ok;

	if (names == NULL)
		return -1;
	ok = run(list, names) == 0;
	rewind(names);
	while (ok && fgets(line, sizeof line, names) != NULL) {
		line[strcspn(line, "\n")] = '\0';
		if (line[0] == '/' || strcmp(line, "..") == 0 || strncmp(line, "../", 3u) == 0 ||
		    strstr(line, "/../") != NULL || (strlen(line) >= 3u && strcmp(line + strlen(line) - 3u, "/..") == 0))
			ok = 0;
	}
	fclose(names);
	return ok ? 0 : -1;
}

/* `archive` unpacked into `dir`, by what its name says it is. 0, or -1
 * with `why`. */
static int unpack(const char *archive, const char *dir, char *why, size_t cap)
{
	size_t n = strlen(archive);
	int    zip = n > 4u && strcmp(archive + n - 4u, ".zip") == 0;
	int    tgz = n > 7u && strcmp(archive + n - 7u, ".tar.gz") == 0;

	if (zip) {
		const char *list[] = { "unzip", "-Z1", archive, NULL };
		const char *argv[] = { "unzip", "-q", "-o", archive, "-d", dir, NULL };

		if (members_inside(list) != 0) {
			snprintf(why, cap, "%s could not be listed by unzip, or names a path outside it: is "
			         "unzip installed?", archive);
			return -1;
		}
		if (run(argv, NULL) != 0) {
			snprintf(why, cap, "unzip could not unpack %s", archive);
			return -1;
		}
		return 0;
	}
	if (tgz) {
		const char *list[] = { "tar", "-tzf", archive, NULL };
		const char *argv[] = { "tar", "-xzf", archive, "-C", dir, "--no-same-owner", NULL };

		if (members_inside(list) != 0) {
			snprintf(why, cap, "%s could not be listed by tar, or names a path outside it", archive);
			return -1;
		}
		if (run(argv, NULL) != 0) {
			snprintf(why, cap, "tar could not unpack %s", archive);
			return -1;
		}
		return 0;
	}
	snprintf(why, cap, "%s is neither a .zip nor a .tar.gz", archive);
	return -1;
}

/* `path` made with its parents, as mkdir -p does. 0, or -1. */
static int make_path(char *path)
{
	for (char *at = path + 1; *at != '\0'; at++)
		if (*at == '/') {
			*at = '\0';
			if (mkdir(path, 0755) != 0 && errno != EEXIST) {
				*at = '/';
				return -1;
			}
			*at = '/';
		}
	return mkdir(path, 0755) != 0 && errno != EEXIST ? -1 : 0;
}

static int remove_one(const char *path, const struct stat *st, int kind, struct FTW *at)
{
	(void)st;
	(void)at;
	if (kind == FTW_DNR)
		chmod(path, 0700);
	return kind == FTW_DP || kind == FTW_DNR ? rmdir(path) : unlink(path);
}

/* What fetches of the set `name` that were killed or interrupted left in
 * `base`, NAME.part-PID, removed: gigabytes that nothing else finds. One
 * still going holds its own locked, and its process is there. */
static void sweep(const char *base, const char *name)
{
	DIR   *all = opendir(base);
	size_t length = strlen(name);

	for (struct dirent *e; all != NULL && (e = readdir(all)) != NULL;) {
		const char *pid = e->d_name + length + 6u;
		char        path[4500];
		long        value;
		char       *end;
		int         fd;

		if (strncmp(e->d_name, name, length) != 0 || strncmp(e->d_name + length, ".part-", 6u) != 0)
			continue;
		value = strtol(pid, &end, 10);
		if (end == pid || *end != '\0' || value <= 0 || (kill((pid_t)value, 0) == 0 || errno == EPERM))
			continue;
		if ((size_t)snprintf(path, sizeof path, "%s/%s", base, e->d_name) >= sizeof path ||
		    (fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0)
			continue;
		if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
			fprintf(stderr, "hull: %s fetch: removing %s, which one that ended half way left\n", name, path);
			nftw(path, remove_one, 16, FTW_DEPTH | FTW_PHYS);
		}
		close(fd);
	}
	if (all != NULL)
		closedir(all);
}

/* The record of what a set was fetched from: its sha256s, a line each. */
static void record_of(const source_set *set, char *out, size_t cap)
{
	size_t at = 0u;

	out[0] = '\0';
	for (unsigned i = 0u; i < set->count && at < cap; i++)
		at += (size_t)snprintf(out + at, cap - at, "%s\n", set->file[i].sha256);
}

/* The set `name` of the user's sources.conf, else of the one compiled in:
 * 0, or -1 with `why`. */
static int find_set(const char *name, source_set *set, char *why, size_t cap)
{
	size_t length = 0u;
	char  *text = user_conf(&length);
	int    got = text != NULL ? read_set(text, length, name, set, why, cap) : 0;

	free(text);
	if (got < 0)
		return -1;
	if (got == 0 && read_set(hull_sources_conf, strlen(hull_sources_conf), name, set, why, cap) != 1) {
		if (why[0] == '\0')
			snprintf(why, cap, "sources.conf names no set %s", name);
		return -1;
	}
	return 0;
}

static int fetch_set(const char *name, int shown, char *why, size_t cap);

int hull_sources_fetch(const char *name, char *why, size_t cap)
{
	return fetch_set(name, 1, why, cap);
}

/* hull_sources_fetch, its directory printed only where `shown`: not for a
 * set fetched for another to go into. */
static int fetch_set(const char *name, int shown, char *why, size_t cap)
{
	const char *cache = getenv("XDG_CACHE_HOME");
	const char *home = getenv("HOME");
	char        parent[4000];
	char        base[4100];
	char        final[4700];
	char        staging[4500];
	char        path[4800];
	char        record[MAX_FILES * 66u + 1u];
	char        found[MAX_FILES * 66u + 1u];
	source_set  set;
	source_set  outer;
	struct stat st;
	FILE       *in;
	int         held;

	if (find_set(name, &set, why, cap) != 0)
		return -1;
	if (set.within[0] != '\0') {
		if (find_set(set.within, &outer, why, cap) != 0)
			return -1;
		if (outer.within[0] != '\0') {
			snprintf(why, cap, "sources.conf's %s is within %s, which is within another", name,
			         set.within);
			return -1;
		}
		if (fetch_set(set.within, 0, why, cap) != 0)
			return -1;
	}
	if (cache != NULL && cache[0] == '/')
		snprintf(parent, sizeof parent, "%s", cache);
	else if (home != NULL && home[0] == '/')
		snprintf(parent, sizeof parent, "%s/.cache", home);
	else {
		snprintf(why, cap, "neither XDG_CACHE_HOME nor HOME names a cache to fetch into");
		return -1;
	}
	snprintf(base, sizeof base, "%s/hull", parent);
	if ((mkdir(parent, 0700) != 0 && errno != EEXIST) || (mkdir(base, 0700) != 0 && errno != EEXIST)) {
		snprintf(why, cap, "%s cannot be made: %s", base, strerror(errno));
		return -1;
	}
	if (set.within[0] != '\0')
		snprintf(final, sizeof final, "%s/%s/%s", base, outer.directory, set.directory);
	else
		snprintf(final, sizeof final, "%s/%s", base, set.directory);
	record_of(&set, record, sizeof record);
	/* There already: as these sha256s made it, or someone else's. */
	snprintf(path, sizeof path, "%s/.hull-fetched", final);
	if (stat(final, &st) == 0) {
		size_t n = 0u;

		if ((in = fopen(path, "re")) != NULL) {
			n = fread(found, 1u, sizeof found - 1u, in);
			fclose(in);
		}
		found[n] = '\0';
		if (n > 0u && strcmp(found, record) == 0) {
			if (shown)
				printf("%s\n", final);
			return 0;
		}
		snprintf(why, cap, "%s is there and was not fetched from these sha256s: remove it, or name "
		         "another (directory ...)", final);
		return -1;
	}
	/* Beside the sets, not within one: what is there half fetched is no
	 * part of it. */
	sweep(base, name);
	snprintf(staging, sizeof staging, "%s/%s.part-%ld", base, name, (long)getpid());
	if (mkdir(staging, 0700) != 0 ||
	    (held = open(staging, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) {
		snprintf(why, cap, "%s cannot be made: %s", staging, strerror(errno));
		return -1;
	}
	flock(held, LOCK_EX);    /* until it is done with, for a sweep to see */
	for (unsigned i = 0u; i < set.count; i++) {
		const source_file *f = &set.file[i];
		const char        *leaf = strrchr(f->url, '/') + 1;
		char               into[4800];
		char               archive[4800];

		snprintf(archive, sizeof archive, "%s/%s", staging, leaf);
		snprintf(into, sizeof into, "%s/%s", staging, f->into);
		/* Where it goes, first: a path that cannot be made fails before
		 * gigabytes are fetched for it. */
		if (make_path(into) != 0) {
			snprintf(why, cap, "%s cannot be made: %s", into, strerror(errno));
			goto failed;
		}
		fprintf(stderr, "hull: %s fetch: %s\n", name, f->url);
		if (hull_fetch_file(f->url, f->sha256, archive, why, cap) != 0)
			goto failed;
		if (unpack(archive, into, why, cap) != 0)
			goto failed;
		unlink(archive);
	}
	snprintf(path, sizeof path, "%s/.hull-fetched", staging);
	if (set.within[0] != '\0') {
		char *slash;

		snprintf(path, sizeof path, "%s", final);
		if ((slash = strrchr(path, '/')) != NULL)
			*slash = '\0';
		if (make_path(path) != 0) {
			snprintf(why, cap, "%s cannot be made: %s", path, strerror(errno));
			goto failed;
		}
		snprintf(path, sizeof path, "%s/.hull-fetched", staging);
	}
	if ((in = fopen(path, "we")) == NULL || fputs(record, in) < 0 || fclose(in) != 0 ||
	    rename(staging, final) != 0) {
		snprintf(why, cap, "%s could not be finished: %s", final, strerror(errno));
		goto failed;
	}
	close(held);
	if (shown)
		printf("%s\n", final);
	return 0;
failed:
	/* The staging directory is this run's, named for its pid. */
	nftw(staging, remove_one, 16, FTW_DEPTH | FTW_PHYS);
	close(held);
	return -1;
}
