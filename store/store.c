/*
 * store.c -- section 3's store: committing a directory to objects and a
 * manifest, materializing a manifest back to a directory, refs, and the
 * reachability gc of 3.4.
 *
 * A manifest is Appendix A's canonical s-expression, written here byte for
 * byte as manifest/manifest.situ states it: entries sorted by path,
 * bytewise, each entry's keys in canonical order, no mtimes. Its identity
 * is the sha256 of those bytes, which is its file's name, so a manifest
 * read back is checked against its name, and an object against its own.
 *
 * What a commit decides that Appendix A leaves open, recorded in
 * project.md section 3.1:
 * - owner: a file the invoking user owns is `root`, as a dir source's
 *   files are inside its machine (4.8, 4.11); any other is explicit.
 * - a hardlink set is committed as `reg` entries, one per path, sharing
 *   their object: A.2's `hardlink` kind has a group and no object, and
 *   which member carries the content is not settled.
 * - stats: file_count is the entries, object_count the distinct objects,
 *   total_size the sum of the regular files' sizes.
 *
 * Materializing makes each path under the target with every parent
 * resolved beneath it and through no symlink (openat2), so no manifest
 * can write outside it.
 */

#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/openat2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/xattr.h>
#include <unistd.h>

#include "sexpr.h"
#include "sha256.h"
#include "store.h"
#include "tree.h"
#include "verity.h"

/* --- a growing buffer ------------------------------------------------------ */

typedef struct buf {
	uint8_t *data;
	size_t   length;
	size_t   cap;
	int      failed;
} buf;

static void put(buf *b, const void *bytes, size_t n)
{
	if (b->failed)
		return;
	if (b->length + n > b->cap) {
		size_t   cap = b->cap != 0u ? b->cap : 4096u;
		uint8_t *grown;

		while (cap < b->length + n)
			cap *= 2u;
		if ((grown = realloc(b->data, cap)) == NULL) {
			b->failed = 1;
			return;
		}
		b->data = grown;
		b->cap  = cap;
	}
	memcpy(b->data + b->length, bytes, n);
	b->length += n;
}

static void put_text(buf *b, const char *text)
{
	put(b, text, strlen(text));
}

static void put_atom(buf *b, const void *bytes, size_t n)
{
	char prefix[24];

	snprintf(prefix, sizeof prefix, "%zu:", n);
	put_text(b, prefix);
	put(b, bytes, n);
}

static void put_number(buf *b, unsigned long long n)
{
	char digits[24];

	snprintf(digits, sizeof digits, "%llu", n);
	put_atom(b, digits, strlen(digits));
}

/* --- small things ---------------------------------------------------------- */

static int say(char *why, size_t cap, const char *what, const char *detail)
{
	snprintf(why, cap, "%s%s%s", what, detail != NULL ? ": " : "", detail != NULL ? detail : "");
	return -1;
}

static int make_dirs(const char *path)
{
	char  copy[4096];
	char *at;

	snprintf(copy, sizeof copy, "%s", path);
	for (at = copy + 1; *at != '\0'; at++)
		if (*at == '/') {
			*at = '\0';
			if (mkdir(copy, 0700) != 0 && errno != EEXIST)
				return -1;
			*at = '/';
		}
	return mkdir(copy, 0700) != 0 && errno != EEXIST ? -1 : 0;
}

static void hex_of(const uint8_t digest[32], char out[65])
{
	hull_sha256_hex(digest, out);
}

static int is_relative(const char *path);

/* Valid UTF-8, as A.2 has a path be. Normalization to NFC is not checked. */
static int is_utf8(const char *text)
{
	const unsigned char *p = (const unsigned char *)text;

	while (*p != '\0') {
		unsigned extra = *p < 0x80u ? 0u : (*p >> 5) == 6u ? 1u : (*p >> 4) == 14u ? 2u :
		                 (*p >> 3) == 30u ? 3u : 4u;

		if (extra == 4u)
			return 0;
		for (unsigned i = 1u; i <= extra; i++)
			if ((p[i] & 0xc0u) != 0x80u)
				return 0;
		p += 1u + extra;
	}
	return 1;
}

/* A ref names a file under refs/: components of letters, digits and
 * `._-:@`, none `.` or `..`, joined by `/`. */
static int is_ref(const char *ref)
{
	const char *start = ref;

	/* A manifest is named sha256:HEX where a ref is, so no ref is. */
	if (ref[0] == '\0' || strlen(ref) > 255u || strncmp(ref, "sha256:", 7u) == 0)
		return 0;
	for (const char *p = ref;; p++) {
		if (*p == '/' || *p == '\0') {
			size_t n = (size_t)(p - start);

			if (n == 0u || (n == 1u && start[0] == '.') ||
			    (n == 2u && start[0] == '.' && start[1] == '.'))
				return 0;
			if (*p == '\0')
				return 1;
			start = p + 1;
		} else if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
		             (*p >= '0' && *p <= '9') || strchr("._-:@", *p) != NULL)) {
			return 0;
		}
	}
}

/* --- opening -------------------------------------------------------------- */

int hull_store_open(hull_store *store, int create, char *why, size_t cap)
{
	const char *data = getenv("XDG_DATA_HOME");
	const char *home = getenv("HOME");
	char        path[4200];
	static const char *const parts[] = { "objects/sha256", "manifests/sha256", "refs", "tmp" };

	store->gives = 0;
	store->lock = -1;
	if (data != NULL && data[0] == '/')
		snprintf(store->root, sizeof store->root, "%s/hull/store", data);
	else if (home != NULL && home[0] == '/')
		snprintf(store->root, sizeof store->root, "%s/.local/share/hull/store", home);
	else
		return say(why, cap, "neither XDG_DATA_HOME nor HOME says where the store is", NULL);
	if (!create && access(store->root, F_OK) != 0)
		return 1;
	for (unsigned i = 0u; i < sizeof parts / sizeof parts[0]; i++) {
		snprintf(path, sizeof path, "%s/%s", store->root, parts[i]);
		if (make_dirs(path) != 0)
			return say(why, cap, path, strerror(errno));
	}
	snprintf(path, sizeof path, "%s/lock", store->root);
	store->lock = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (store->lock < 0)
		return say(why, cap, path, strerror(errno));
	return 0;
}

void hull_store_close(hull_store *store)
{
	if (store->lock >= 0)
		close(store->lock);
	store->lock = -1;
}

/* --- committing ---------------------------------------------------------- */

typedef struct item {
	char        *path;
	struct stat  st;
	char        *target;      /* a symlink's */
	uint8_t      digest[32];  /* a regular file's object */
	buf          xattrs;      /* `(6:xattrs ...)`, or empty */
	int          root;        /* the class root's, whatever st_uid says */
	char        *hardlink;    /* a tar's hard link: the path it names, until resolved */
	size_t       order;       /* where the walk met it: a tar's later entry wins */
} item;

typedef struct walk {
	item   *items;
	size_t  count;
	size_t  cap;
	uint64_t skipped;
	int     failed;
	char   *why;
	size_t  why_cap;
	int     user_root;    /* a tar's entries of the user's uid are root's */
	unsigned depth;       /* a directory's walk: how many are open */
} walk;

static item *add_item(walk *w)
{
	if (w->count == w->cap) {
		size_t cap   = w->cap != 0u ? 2u * w->cap : 256u;
		item  *grown = realloc(w->items, cap * sizeof *grown);

		if (grown == NULL)
			return NULL;
		w->items = grown;
		w->cap   = cap;
	}
	memset(&w->items[w->count], 0, sizeof w->items[0]);
	w->items[w->count].order = w->count;
	return &w->items[w->count++];
}

/* user.* and security.* only, sorted by name, as A.2 has them. */
static int name_order(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

/* Not inlined: its 70 KB of the stack would be each level's of a walk. */
__attribute__((noinline))
static void read_xattrs(int dir, const char *name, buf *out)
{
	char    list[65536];
	char   *names[512];
	char    path[64];
	ssize_t n;
	unsigned count = 0u;
	int     fd = openat(dir, name, O_PATH | O_NOFOLLOW | O_CLOEXEC);

	if (fd < 0)
		return;
	snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
	/* Through the descriptor's magic link, which the l- calls would take
	 * as the link itself; it leads to the file, a symlink included. */
	n = listxattr(path, list, sizeof list);
	for (ssize_t at = 0; n > 0 && at < n && count < 512u; at += (ssize_t)strlen(list + at) + 1)
		if (strncmp(list + at, "user.", 5u) == 0 || strncmp(list + at, "security.", 9u) == 0)
			names[count++] = list + at;
	qsort(names, count, sizeof names[0], name_order);
	for (unsigned i = 0u; i < count; i++) {
		static uint8_t value[65536];
		ssize_t        v = getxattr(path, names[i], value, sizeof value);

		if (v < 0)
			continue;
		if (out->length == 0u)
			put_text(out, "(6:xattrs");
		put_text(out, "(");
		put_atom(out, names[i], strlen(names[i]));
		put_atom(out, value, (size_t)v);
		put_text(out, ")");
	}
	if (out->length != 0u)
		put_text(out, ")");
	close(fd);
}

/* `xattrs`, as read_xattrs() makes them, with security.capability as given,
 * in its place by name, unless one is there already. */
static void add_capability(buf *xattrs, const uint8_t *value, size_t length)
{
	static const char name[] = "security.capability";
	hull_sexpr_doc    doc;
	hull_sexpr_form   top;
	hull_sexpr_form   pair;
	buf               out = { 0 };
	int               placed = 0;
	int               more = 0;

	if (xattrs->length != 0u &&
	    (hull_sexpr_open(&doc, xattrs->data, xattrs->length, HULL_SEXPR_CANONICAL, NULL) !=
	     HULL_SEXPR_OK || !hull_sexpr_first(&doc, &top)))
		return;
	put_text(&out, "(6:xattrs");
	if (xattrs->length != 0u && hull_sexpr_child(&doc, &top, &pair))
		more = hull_sexpr_next(&doc, &pair, &pair);
	for (;; more = hull_sexpr_next(&doc, &pair, &pair)) {
		hull_sexpr_form key;
		int             order = 1;

		if (more && hull_sexpr_child(&doc, &pair, &key)) {
			size_t n = key.content_length < sizeof name - 1u ? key.content_length : sizeof name - 1u;

			order = memcmp(doc.data + key.content, name, n);
			if (order == 0)
				order = key.content_length == sizeof name - 1u ? 0 :
				        key.content_length > sizeof name - 1u ? 1 : -1;
			if (order == 0) {
				free(out.data);
				return;
			}
		}
		if (!placed && order > 0) {
			put_text(&out, "(");
			put_atom(&out, name, sizeof name - 1u);
			put_atom(&out, value, length);
			put_text(&out, ")");
			placed = 1;
		}
		if (!more)
			break;
		put(&out, xattrs->data + pair.offset, pair.extent);
	}
	put_text(&out, ")");
	if (out.failed) {
		xattrs->failed = 1;
		free(out.data);
		return;
	}
	free(xattrs->data);
	*xattrs = out;
}

/* `temp`, `size` bytes just written, given the name `final`, its digest's,
 * unless the store has it; gone either way. One there of another size is
 * no such file but what a power cut left of it, the name on the disk
 * before the bytes, and is replaced. 0 there already, 1 made, or -1. */
static int put_in_place(const char *temp, const char *final, uint64_t size)
{
	struct stat st;
	int         made = 0;
	int         failed;

	if (link(temp, final) == 0) {
		made = 1;
	} else if (errno == EEXIST && lstat(final, &st) == 0 && (uint64_t)st.st_size != size) {
		fprintf(stderr, "hull: store: %s held %llu bytes and not its %llu, written anew\n", final,
		        (unsigned long long)st.st_size, (unsigned long long)size);
		if (rename(temp, final) == 0)
			return 1;
		made = -1;
	} else if (errno != EEXIST) {
		made = -1;
	}
	failed = errno;
	unlink(temp);
	errno = failed;
	return made;
}

/* The next `limit` bytes of `fd`, or all of it where `limit` is UINT64_MAX,
 * into the objects: hashed while copied to tmp/, then linked in under its
 * name, unless the store has it. `size`, where not NULL, is how many. */
static int store_object_of(hull_store *store, int fd, uint64_t limit, const struct stat *st,
                           uint8_t digest[32], uint64_t *size, int *made, char *why, size_t cap)
{
	static uint8_t chunk[1 << 16];
	hull_sha256    h;
	char           temp[4300];
	char           final[4300];
	char           hex[65];
	int            out;
	int            failed = 0;
	ssize_t        n = 0;
	uint64_t       left = limit;
	uint64_t       copied = 0u;

	snprintf(temp, sizeof temp, "%s/tmp/object.XXXXXX", store->root);
	out = mkostemp(temp, O_CLOEXEC);
	if (out < 0)
		return say(why, cap, temp, strerror(errno));
	hull_sha256_init(&h);
	while (left > 0u &&
	       (n = read(fd, chunk, left < sizeof chunk ? (size_t)left : sizeof chunk)) > 0) {
		hull_sha256_update(&h, chunk, (size_t)n);
		errno = ENOSPC;   /* what a write cut short is, and says nothing of */
		if (write(out, chunk, (size_t)n) != n) {
			n = -1;
			break;
		}
		copied += (uint64_t)n;
		if (limit != UINT64_MAX)
			left -= (uint64_t)n;
	}
	if (size != NULL)
		*size = copied;
	/* A limit is the size the tar gave: one that ends short is cut. */
	if (limit != UINT64_MAX && left != 0u && n >= 0) {
		n = -1;
		errno = ENODATA;
	}
	if (n < 0)
		failed = errno;
	hull_sha256_final(&h, digest);
	if (failed == 0 && fchmod(out, (st->st_mode & 0111) != 0 ? 0555 : 0444) != 0)
		failed = errno;
	if (close(out) != 0 && failed == 0)
		failed = errno;
	if (failed != 0) {
		unlink(temp);
		return say(why, cap, "an object could not be written",
		           failed == ENODATA ? "it ends before its size" : strerror(failed));
	}
	hex_of(digest, hex);
	snprintf(final, sizeof final, "%s/objects/sha256/%.2s", store->root, hex);
	mkdir(final, 0700);
	snprintf(final, sizeof final, "%s/objects/sha256/%.2s/%s", store->root, hex, hex);
	*made = put_in_place(temp, final, copied);
	return *made >= 0 ? 0 : say(why, cap, final, strerror(errno));
}

/* The file's content into the objects, the whole of it, and `st`'s size
 * made what that is: a log written to meanwhile is longer than its stat
 * said, and an entry's size is its object's. */
static int store_object(hull_store *store, int fd, struct stat *st, uint8_t digest[32], int *made,
                        char *why, size_t cap)
{
	uint64_t size;

	if (store_object_of(store, fd, UINT64_MAX, st, digest, &size, made, why, cap) != 0)
		return -1;
	st->st_size = (off_t)size;
	return 0;
}

#define WALK_DEPTH 500u

static int walk_dir(hull_store *store, walk *w, int dir, const char *prefix, hull_commit *out);

static void walk_item(hull_store *store, walk *w, int dir, const char *prefix, const char *name,
                      hull_commit *out)
{
	char        path[PATH_MAX];
	struct stat st;
	item       *it;

	if ((size_t)snprintf(path, sizeof path, "%s%s%s", prefix, prefix[0] != '\0' ? "/" : "",
	                     name) >= sizeof path) {
		say(w->why, w->why_cap, prefix, "an entry of it has a path longer than a path may be");
		w->failed = 1;
		return;
	}
	if (fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
		fprintf(stderr, "hull: commit: %s: %s, left out\n", path, strerror(errno));
		w->skipped++;
		return;
	}
	if (!is_utf8(path) || S_ISSOCK(st.st_mode)) {
		fprintf(stderr, "hull: commit: %s: %s, left out\n", path,
		        S_ISSOCK(st.st_mode) ? "a socket, which a manifest cannot hold" :
		                               "not UTF-8, which a manifest's path must be");
		w->skipped++;
		return;
	}
	if ((it = add_item(w)) == NULL || (it->path = strdup(path)) == NULL) {
		w->failed = 1;
		return;
	}
	it->st = st;
	/* The user's own file is the class root's, as a rootless machine's
	 * root is the user. */
	it->root = st.st_uid == getuid();
	read_xattrs(dir, name, &it->xattrs);
	if (S_ISLNK(st.st_mode)) {
		char    target[PATH_MAX];
		ssize_t n = readlinkat(dir, name, target, sizeof target - 1u);

		if (n < 0) {
			w->failed = 1;
			return;
		}
		target[n] = '\0';
		it->target = strdup(target);
	} else if (S_ISREG(st.st_mode)) {
		int fd = openat(dir, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
		int made = 0;

		if (fd < 0 || store_object(store, fd, &it->st, it->digest, &made, w->why, w->why_cap) != 0) {
			if (fd < 0)
				say(w->why, w->why_cap, path, strerror(errno));
			if (fd >= 0)
				close(fd);
			w->failed = 1;
			return;
		}
		close(fd);
		out->new_objects += (uint64_t)made;
	} else if (S_ISDIR(st.st_mode)) {
		int sub;

		/* Each level is a descriptor and some 9 KB of the stack. */
		if (w->depth == WALK_DEPTH) {
			say(w->why, w->why_cap, name, "its tree is more than 500 directories deep");
			w->failed = 1;
			return;
		}
		sub = openat(dir, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
		if (sub < 0) {
			say(w->why, w->why_cap, path, strerror(errno));
			w->failed = 1;
			return;
		}
		w->depth++;
		walk_dir(store, w, sub, path, out);
		w->depth--;
	}
}

/* Each entry of `dir`, which this closes. */
static int walk_dir(hull_store *store, walk *w, int dir, const char *prefix, hull_commit *out)
{
	DIR           *list = fdopendir(dir);
	struct dirent *entry;

	if (list == NULL) {
		close(dir);
		w->failed = 1;
		return -1;
	}
	while (!w->failed) {
		errno = 0;
		if ((entry = readdir(list)) == NULL) {
			if (errno != 0) {
				say(w->why, w->why_cap, prefix, strerror(errno));
				w->failed = 1;
			}
			break;
		}
		if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0)
			walk_item(store, w, dirfd(list), prefix, entry->d_name, out);
	}
	closedir(list);
	return w->failed ? -1 : 0;
}

static int owner_order(const void *a, const void *b)
{
	return strcmp(((const hull_owner *)a)->path, ((const hull_owner *)b)->path);
}

static int path_order(const void *a, const void *b)
{
	return strcmp(((const item *)a)->path, ((const item *)b)->path);
}

/* By path, and a path given twice by the order it was met in. */
static int path_then_order(const void *a, const void *b)
{
	const item *x = a;
	const item *y = b;
	int         by_path = strcmp(x->path, y->path);

	return by_path != 0 ? by_path : (x->order > y->order) - (x->order < y->order);
}

static int pointed_path_order(const void *a, const void *b)
{
	return strcmp((*(item *const *)a)->path, (*(item *const *)b)->path);
}

static void free_item(item *it)
{
	free(it->path);
	free(it->target);
	free(it->xattrs.data);
	free(it->hardlink);
}

static int digest_order(const void *a, const void *b)
{
	return memcmp(a, b, 32u);
}

/* One entry's canonical bytes, its keys in A.2's order. */
static void put_entry(buf *b, const item *it)
{
	mode_t type = it->st.st_mode & S_IFMT;

	put_text(b, "(5:entry");
	if (type == S_IFCHR || type == S_IFBLK) {
		put_text(b, "(3:dev(5:major");
		put_number(b, major(it->st.st_rdev));
		put_text(b, ")(5:minor");
		put_number(b, minor(it->st.st_rdev));
		put_text(b, type == S_IFCHR ? ")(4:type1:c))" : ")(4:type1:b))");
	}
	put_text(b, "(4:kind");
	put_text(b, type == S_IFREG ? "3:reg" : type == S_IFDIR ? "3:dir" : type == S_IFLNK ? "7:symlink" :
	            type == S_IFIFO ? "4:fifo" : "3:dev");
	put_text(b, ")(4:mode");
	put_number(b, it->st.st_mode & 07777);
	put_text(b, ")");
	if (type == S_IFREG) {
		put_text(b, "(6:object");
		put_atom(b, it->digest, 32u);
		put_text(b, ")");
	}
	put_text(b, "(5:owner");
	if (it->root) {
		put_text(b, "4:root");
	} else {
		put_text(b, "(3:gid");
		put_number(b, it->st.st_gid);
		put_text(b, ")(3:uid");
		put_number(b, it->st.st_uid);
		put_text(b, ")");
	}
	put_text(b, ")(4:path");
	put_atom(b, it->path, strlen(it->path));
	put_text(b, ")");
	if (type == S_IFREG) {
		put_text(b, "(4:size");
		put_number(b, (unsigned long long)it->st.st_size);
		put_text(b, ")");
	}
	if (type == S_IFLNK) {
		put_text(b, "(6:target");
		put_atom(b, it->target, strlen(it->target));
		put_text(b, ")");
	}
	if (it->xattrs.length != 0u)
		put(b, it->xattrs.data, it->xattrs.length);
	put_text(b, ")");
}

/* `data` under manifests/, by its sha256, unless the store has it. */
static int store_manifest(hull_store *store, const buf *data, char hex[65], char *why, size_t cap)
{
	hull_sha256 h;
	uint8_t     digest[32];
	char        temp[4300];
	char        final[4300];
	int         fd;

	hull_sha256_init(&h);
	hull_sha256_update(&h, data->data, data->length);
	hull_sha256_final(&h, digest);
	hex_of(digest, hex);
	snprintf(final, sizeof final, "%s/manifests/sha256/%s", store->root, hex);
	snprintf(temp, sizeof temp, "%s/tmp/manifest.XXXXXX", store->root);
	if ((fd = mkostemp(temp, O_CLOEXEC)) < 0)
		return say(why, cap, temp, strerror(errno));
	if (write(fd, data->data, data->length) != (ssize_t)data->length || fchmod(fd, 0444) != 0 ||
	    close(fd) != 0) {
		unlink(temp);
		return say(why, cap, final, strerror(errno));
	}
	return put_in_place(temp, final, data->length) >= 0 ? 0 : say(why, cap, final, strerror(errno));
}

/* The directory `path` under refs/, and those in it, removed where no ref
 * is beneath: what untagging team/app leaves of team. One with a ref in it
 * stays, rmdir() taking none that is not empty. */
static void prune_refs(const char *path)
{
	DIR           *dir = opendir(path);
	struct dirent *entry;

	while (dir != NULL && (entry = readdir(dir)) != NULL) {
		char        sub[4700];
		struct stat st;

		if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0 ||
		    fstatat(dirfd(dir), entry->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0 ||
		    !S_ISDIR(st.st_mode) ||
		    snprintf(sub, sizeof sub, "%s/%s", path, entry->d_name) >= (int)sizeof sub)
			continue;
		prune_refs(sub);
	}
	if (dir != NULL)
		closedir(dir);
	rmdir(path);
}

/* refs/REF as a symlink to the manifest, replaced whole by a rename. */
static int set_ref(hull_store *store, const char *ref, const char *hex, char *why, size_t cap)
{
	char path[4400];
	char temp[4500];
	char target[4400];
	int  depth = 0;

	for (const char *p = ref; *p != '\0'; p++)
		depth += *p == '/';
	snprintf(path, sizeof path, "%s/refs/%s", store->root, ref);
	{
		char *slash = strrchr(path, '/');

		*slash = '\0';
		if (make_dirs(path) != 0)
			return say(why, cap, path, strerror(errno));
		*slash = '/';
	}
	target[0] = '\0';
	for (int i = 0; i <= depth; i++)
		strcat(target, "../");
	strcat(target, "manifests/sha256/");
	strcat(target, hex);
	/* What it reaches is on the disk before it: a ref a power cut left with
	 * no objects would be a tree lost with nothing said. */
	if (syncfs(store->lock) != 0)
		return say(why, cap, store->root, strerror(errno));
	/* Made in tmp/, under a name nobody else has while it is there: beside
	 * the ref any name may be a ref's own, and two hulls that set one ref
	 * would take each other's away. */
	for (unsigned n = 0u;; n++) {
		snprintf(temp, sizeof temp, "%s/tmp/ref-%ld-%u", store->root, (long)getpid(), n);
		if (symlink(target, temp) == 0)
			break;
		if (errno != EEXIST)
			return say(why, cap, temp, strerror(errno));
	}
	if (rename(temp, path) != 0) {
		int failed = errno;

		if (failed == EISDIR) {
			prune_refs(path);
			if (rename(temp, path) == 0)
				return 0;
		}
		unlink(temp);
		return failed == EISDIR ? say(why, cap, ref, "other refs are beneath it, REF/NAME, so it "
		                              "cannot be one itself") : say(why, cap, path, strerror(failed));
	}
	return 0;
}

/* --- committing a tar ------------------------------------------------------ */

/* `name`, a tar's, made the path a manifest has for it, in place: no
 * leading slash, which tar takes off, nor a `.` or an empty part; "" for
 * the root itself. -1 where a part is `..`, which a tree cannot hold. */
static int tar_name(char *name)
{
	const char *from = name;
	char       *to = name;

	while (*from != '\0') {
		size_t n = strcspn(from, "/");

		if (n == 2u && from[0] == '.' && from[1] == '.')
			return -1;
		if (n != 0u && !(n == 1u && from[0] == '.')) {
			if (to != name)
				*to++ = '/';
			memmove(to, from, n);
			to += n;
		}
		from += n;
		from += *from == '/';
	}
	*to = '\0';
	return 0;
}

/* All of `n` bytes from `fd`. 0, or -1. */
static int read_all(int fd, uint8_t *data, size_t n)
{
	while (n > 0u) {
		ssize_t got = read(fd, data, n);

		if (got <= 0)
			return -1;
		data += got;
		n -= (size_t)got;
	}
	return 0;
}

/* `n` bytes of `fd` passed over. 0, or -1. */
static int skip_bytes(int fd, unsigned long long n)
{
	uint8_t chunk[4096];

	while (n > 0u) {
		size_t want = n < sizeof chunk ? (size_t)n : sizeof chunk;

		if (read_all(fd, chunk, want) != 0)
			return -1;
		n -= want;
	}
	return 0;
}

/* What a pax header says of the entry after it. */
typedef struct pax_said {
	char              *path;
	char              *link;
	int                has_size;
	unsigned long long size;
	int                has_uid;
	unsigned long long uid;
	int                has_gid;
	unsigned long long gid;
	char              *xattr_name[512];
	uint8_t           *xattr_value[512];
	size_t             xattr_length[512];
	unsigned           xattr_count;
	int                sparse;      /* GNU.sparse.*: the data is a map, then pieces */
} pax_said;

static void pax_clear(pax_said *p)
{
	free(p->path);
	free(p->link);
	for (unsigned i = 0u; i < p->xattr_count; i++) {
		free(p->xattr_name[i]);
		free(p->xattr_value[i]);
	}
	memset(p, 0, sizeof *p);
}

/* pax's records, `length key=value\n` each, into `p`. 0, or -1. */
static int pax_read(const uint8_t *data, size_t n, pax_said *p)
{
	size_t at = 0u;

	while (at < n) {
		size_t         length = 0u;
		size_t         i = at;
		const uint8_t *key;
		const uint8_t *equals;
		const uint8_t *end;

		while (i < n && data[i] >= '0' && data[i] <= '9')
			length = length * 10u + (size_t)(data[i++] - '0');
		if (i >= n || data[i] != ' ' || length == 0u || length > n - at || data[at + length - 1u] != '\n')
			return -1;
		key = data + i + 1u;
		end = data + at + length - 1u;
		equals = memchr(key, '=', (size_t)(end - key));
		if (equals == NULL)
			return -1;
		{
			size_t         key_length = (size_t)(equals - key);
			const uint8_t *value = equals + 1;
			size_t         value_length = (size_t)(end - value);

#define KEY_IS(k) (key_length == sizeof k - 1u && memcmp(key, k, key_length) == 0)
			if (KEY_IS("path") || KEY_IS("linkpath")) {
				char **to = KEY_IS("path") ? &p->path : &p->link;

				free(*to);
				if ((*to = strndup((const char *)value, value_length)) == NULL)
					return -1;
			} else if (KEY_IS("size") || KEY_IS("uid") || KEY_IS("gid")) {
				unsigned long long number = strtoull((const char *)value, NULL, 10);

				if (KEY_IS("size")) {
					p->has_size = 1;
					p->size = number;
				} else if (KEY_IS("uid")) {
					p->has_uid = 1;
					p->uid = number;
				} else {
					p->has_gid = 1;
					p->gid = number;
				}
			} else if (key_length > 11u && memcmp(key, "GNU.sparse.", 11u) == 0) {
				p->sparse = 1;
			} else if (key_length > 13u && memcmp(key, "SCHILY.xattr.", 13u) == 0 &&
			           p->xattr_count < 512u) {
				unsigned x = p->xattr_count;

				p->xattr_name[x] = strndup((const char *)key + 13, key_length - 13u);
				p->xattr_value[x] = malloc(value_length + 1u);
				if (p->xattr_name[x] == NULL || p->xattr_value[x] == NULL)
					return -1;
				memcpy(p->xattr_value[x], value, value_length);
				p->xattr_length[x] = value_length;
				p->xattr_count++;
			}
#undef KEY_IS
		}
		at += length;
	}
	return 0;
}

/* Whether `path`, a tree's relative path, is one `drop` leaves out: a name
 * there, or under it; one ending in `/` leaves out only what is under it,
 * as /tmp's contents and not /tmp. */
static int dropped(const char *path, const char *const *drop)
{
	for (size_t i = 0u; drop != NULL && drop[i] != NULL; i++) {
		const char *d = drop[i][0] == '/' ? drop[i] + 1 : drop[i];
		size_t      n = strlen(d);
		int         contents = n > 0u && d[n - 1u] == '/';

		if (contents) {
			if (strncmp(path, d, n) == 0 && path[n] != '\0')
				return 1;
		} else if (n > 0u && strncmp(path, d, n) == 0 && (path[n] == '\0' || path[n] == '/')) {
			return 1;
		}
	}
	return 0;
}

/* The xattrs a pax header gave, as read_xattrs() writes them: user.* and
 * security.* only, by name. */
static void pax_xattrs(const pax_said *p, buf *out)
{
	unsigned order[512];
	unsigned count = 0u;

	for (unsigned i = 0u; i < p->xattr_count; i++)
		if (strncmp(p->xattr_name[i], "user.", 5u) == 0 ||
		    strncmp(p->xattr_name[i], "security.", 9u) == 0)
			order[count++] = i;
	for (unsigned i = 1u; i < count; i++)
		for (unsigned j = i; j > 0u && strcmp(p->xattr_name[order[j - 1u]],
		                                      p->xattr_name[order[j]]) > 0; j--) {
			unsigned swap = order[j];

			order[j] = order[j - 1u];
			order[j - 1u] = swap;
		}
	for (unsigned k = 0u; k < count; k++) {
		unsigned i = order[k];

		if (out->length == 0u)
			put_text(out, "(6:xattrs");
		put_text(out, "(");
		put_atom(out, p->xattr_name[i], strlen(p->xattr_name[i]));
		put_atom(out, p->xattr_value[i], p->xattr_length[i]);
		put_text(out, ")");
	}
	if (out->length != 0u)
		put_text(out, ")");
}

/* A tar's hard links, each the file it names: its object, mode, owner and
 * xattrs, as extracting the tar makes it one inode with two names. One
 * whose file the tar does not hold refuses the commit, a system missing
 * a program being a fault found only when it runs -- unless `drop` left
 * that file out, when the link is left out too, and said. 0, or -1 with
 * `w->why`. */
static int resolve_hardlinks(walk *w, const char *const *drop)
{
	item **files = NULL;
	size_t file_count = 0u;
	size_t kept = 0u;
	int    any = 0;

	for (size_t i = 0u; i < w->count && !any; i++)
		any = w->items[i].hardlink != NULL;
	if (!any)
		return 0;
	if ((files = malloc(w->count * sizeof *files)) == NULL) {
		say(w->why, w->why_cap, "out of memory", NULL);
		w->failed = 1;
		return -1;
	}
	for (size_t i = 0u; i < w->count; i++)
		if (w->items[i].hardlink == NULL)
			files[file_count++] = &w->items[i];
	qsort(files, file_count, sizeof *files, pointed_path_order);
	for (size_t i = 0u; i < w->count; i++) {
		item  *it = &w->items[i];
		item   key = { .path = it->hardlink };
		item  *keyed = &key;
		item **found;

		if (it->hardlink == NULL)
			continue;
		found = bsearch(&keyed, files, file_count, sizeof *files, pointed_path_order);
		if (found == NULL || !S_ISREG((*found)->st.st_mode)) {
			if (found == NULL && dropped(it->hardlink, drop)) {
				fprintf(stderr, "hull: commit: %s: a hard link to %s, which is left out, "
				        "left out\n", it->path, it->hardlink);
				it->path[0] = '\0';
				continue;
			}
			say(w->why, w->why_cap, it->path,
			    found == NULL ? "a hard link to a file the tar does not hold"
			                  : "a hard link to what is not a regular file");
			free(files);
			w->failed = 1;
			return -1;
		}
		it->st = (*found)->st;
		it->root = (*found)->root;
		memcpy(it->digest, (*found)->digest, 32u);
		it->xattrs.length = 0u;
		if ((*found)->xattrs.length != 0u)
			put(&it->xattrs, (*found)->xattrs.data, (*found)->xattrs.length);
		if (it->xattrs.failed) {
			say(w->why, w->why_cap, "out of memory", NULL);
			free(files);
			w->failed = 1;
			return -1;
		}
		free(it->hardlink);
		it->hardlink = NULL;
	}
	free(files);
	/* Those left out, taken out. */
	for (size_t i = 0u; i < w->count; i++) {
		if (w->items[i].path[0] == '\0') {
			free_item(&w->items[i]);
			continue;
		}
		w->items[kept++] = w->items[i];
	}
	w->count = kept;
	return 0;
}

/* The tar on `fd`, engine/tree.c's, into `w`'s items: its files into the
 * objects, each entry's owner as the tar gives it, 0 being root's. 0, or
 * -1 with `w->why`. */
static int read_tar(hull_store *store, walk *w, int fd, const char *const *drop, hull_commit *out)
{
	uint8_t  block[512];
	pax_said pax = { 0 };
	int      zeroes = 0;

	while (read_all(fd, block, sizeof block) == 0) {
		char               name[PATH_MAX];
		char               link[PATH_MAX];
		unsigned long long size;
		unsigned long long uid;
		unsigned long long gid;
		long long          said[4];  /* the header's size, owner, group and mode */
		char               type = (char)block[156];
		int                empty = 1;
		item              *it;
		size_t             length;

		for (size_t i = 0u; i < sizeof block && empty; i++)
			empty = block[i] == 0u;
		if (empty) {
			if (++zeroes == 2)
				break;
			continue;
		}
		zeroes = 0;
		said[0] = hull_tar_number(block + 124, 12u);
		said[1] = hull_tar_number(block + 108, 8u);
		said[2] = hull_tar_number(block + 116, 8u);
		said[3] = hull_tar_number(block + 100, 8u);
		size = pax.has_size ? pax.size : (unsigned long long)said[0];
		if (size > (unsigned long long)LLONG_MAX - 1024u) {
			say(w->why, w->why_cap, "the tree's tar", "an entry's size is not a number");
			goto fail;
		}
		if (type == 'x') {
			uint8_t *records = size <= (16u << 20) ? malloc((size_t)size) : NULL;
			int      ok = records != NULL && read_all(fd, records, (size_t)size) == 0 &&
			         skip_bytes(fd, (512u - size % 512u) % 512u) == 0 &&
			         pax_read(records, (size_t)size, &pax) == 0;

			free(records);
			if (!ok) {
				say(w->why, w->why_cap, "the tree's tar", "a pax header could not be read");
				goto fail;
			}
			continue;
		}
		/* GNU tar's own long name and long link, its default past 100
		 * bytes: the next entry's, as a pax header's path and linkpath. */
		if (type == 'L' || type == 'K') {
			char *text = size < PATH_MAX ? malloc((size_t)size + 1u) : NULL;
			int   ok = text != NULL && read_all(fd, (uint8_t *)text, (size_t)size) == 0 &&
			         skip_bytes(fd, (512u - size % 512u) % 512u) == 0;

			if (!ok) {
				free(text);
				say(w->why, w->why_cap, "the tree's tar", "a GNU long name could not be read");
				goto fail;
			}
			text[size] = '\0';
			if (type == 'L') {
				free(pax.path);
				pax.path = text;
			} else {
				free(pax.link);
				pax.link = text;
			}
			continue;
		}
		/* pax's global header, `git archive`'s commit id among others:
		 * defaults for the entries after it, none of which a manifest
		 * keeps (times, a comment), so read past and not said. */
		if (type == 'g') {
			if (skip_bytes(fd, size + (512u - size % 512u) % 512u) != 0)
				goto cut;
			continue;
		}
		/* A regular file by v7 tar's '\0' and POSIX's contiguous '7',
		 * which POSIX says to extract as a regular file. */
		if (type == '\0' || type == '7')
			type = '0';
		if ((pax.path != NULL && strlen(pax.path) >= sizeof name) ||
		    (pax.link != NULL && strlen(pax.link) >= sizeof link)) {
			say(w->why, w->why_cap, "the tree's tar", "a path of it is longer than a path may be");
			goto fail;
		}
		snprintf(name, sizeof name, "%s", pax.path != NULL ? pax.path : "");
		/* ustar's name, after its prefix where it has one: a path past
		 * 100 bytes split at a slash, as POSIX writers split it. Only in
		 * POSIX's header, "ustar\0": GNU's, "ustar  ", keeps times there. */
		if (pax.path == NULL) {
			char base[101];

			memcpy(base, block, 100u);
			base[100] = '\0';
			if (block[345] != 0 && memcmp(block + 257, "ustar", 6u) == 0)
				snprintf(name, sizeof name, "%.155s/%s", (const char *)block + 345, base);
			else
				snprintf(name, sizeof name, "%s", base);
		}
		/* A tree tarred as `tar -C DIR -cf X .` names everything from ./,
		 * and the root itself ./: the root is the manifest's, not an
		 * entry of it, and the rest are named from it. */
		if (tar_name(name) != 0) {
			say(w->why, w->why_cap, name, "an entry of the tar outside its tree");
			goto fail;
		}
		snprintf(link, sizeof link, "%s", pax.link != NULL ? pax.link : "");
		if (pax.link == NULL) {
			memcpy(link, block + 157, 100u);
			link[100] = '\0';
		}
		uid = pax.has_uid ? pax.uid : (unsigned long long)said[1];
		gid = pax.has_gid ? pax.gid : (unsigned long long)said[2];
		length = strlen(name);
		/* A sparse file, GNU's old 'S' or pax's GNU.sparse.*: its data
		 * is a map and the pieces it places, which read as the file's
		 * bytes would be another file. Refused rather than left out, a
		 * system missing a file being a fault found only later. */
		if ((type == 'S' || (type == '0' && pax.sparse)) && !dropped(name, drop)) {
			say(w->why, w->why_cap, name,
			    "a sparse file, which hull does not read: tar the tree without --sparse");
			goto fail;
		}
		if (length == 0u || dropped(name, drop) || !is_utf8(name) ||
		    !(type == '0' || type == '5' || type == '2' || type == '6' || type == '3' ||
		      type == '4' || type == '1')) {
			if (length != 0u && !dropped(name, drop))
				fprintf(stderr, "hull: commit: %s: %s, left out\n", name,
				        !is_utf8(name) ? "not UTF-8, which a manifest's path must be" :
				                         "a kind a manifest is not given here");
			/* Its data read past, whatever its kind: an entry of a
			 * kind not given here may still carry bytes. Not a link,
			 * a directory or a device, whose size field is no data. */
			if (type != '1' && type != '2' && type != '3' && type != '4' && type != '5' &&
			    type != '6' && skip_bytes(fd, size + (512u - size % 512u) % 512u) != 0)
				goto cut;
			pax_clear(&pax);
			continue;
		}
		/* An owner misread is root's, and what it may not write it may. */
		if (uid > UINT32_MAX || gid > UINT32_MAX || said[3] < 0) {
			say(w->why, w->why_cap, name, "its owner or its mode in the tar is not a number");
			goto fail;
		}
		if ((it = add_item(w)) == NULL || (it->path = strdup(name)) == NULL) {
			say(w->why, w->why_cap, "out of memory", NULL);
			goto fail;
		}
		it->st.st_mode = (mode_t)(said[3] & 07777) |
		                 (type == '5' ? S_IFDIR : type == '2' ? S_IFLNK : type == '6' ? S_IFIFO :
		                  type == '3' ? S_IFCHR : type == '4' ? S_IFBLK : S_IFREG);
		if (type == '3' || type == '4')
			it->st.st_rdev = makedev((unsigned)hull_tar_number(block + 329, 8u),
			                         (unsigned)hull_tar_number(block + 337, 8u));
		/* Root inside the machine is the class root, as the user's own file
		 * is in a directory's commit; any other owner is its ids, the
		 * user's own uid among them: a machine's uid 1000 is not the
		 * host's user of uid 1000. Only a tree whose workload ran as the
		 * user, docker's, says that the user's uid is root's. Root is
		 * 0:0, as an OCI layer's is (unpack.c): a file of root's in
		 * another group -- /etc/shadow's shadow -- keeps its ids, where
		 * the class root dropped its group. */
		it->root = (uid == 0u && gid == 0u) || (w->user_root && uid == (uint64_t)getuid());
		it->st.st_uid = (uid_t)uid;
		it->st.st_gid = (gid_t)gid;
		it->st.st_size = (off_t)(type == '0' ? size : 0u);
		pax_xattrs(&pax, &it->xattrs);
		if (type == '2' && (it->target = strdup(link)) == NULL) {
			say(w->why, w->why_cap, "out of memory", NULL);
			goto fail;
		}
		/* A hard link: the file it names, an entry before it, once the
		 * whole tar is read (resolve_hardlinks). */
		if (type == '1') {
			if (tar_name(link) != 0) {
				say(w->why, w->why_cap, name, "a hard link to a file outside the tar's tree");
				goto fail;
			}
			if ((it->hardlink = strdup(link)) == NULL) {
				say(w->why, w->why_cap, "out of memory", NULL);
				goto fail;
			}
		}
		if (type == '0') {
			int made = 0;

			if (store_object_of(store, fd, size, &it->st, it->digest, NULL, &made, w->why,
			                    w->why_cap) != 0 ||
			    skip_bytes(fd, (512u - size % 512u) % 512u) != 0)
				goto cut;
			out->new_objects += (uint64_t)made;
		}
		pax_clear(&pax);
	}
	pax_clear(&pax);
	if (zeroes == 2)
		return resolve_hardlinks(w, drop);
cut:
	if (w->why[0] == '\0')
		say(w->why, w->why_cap, "the tree's tar", "it ends before its end");
fail:
	pax_clear(&pax);
	w->failed = 1;
	return -1;
}

/* The directories above an entry which a tar does not hold, `tar -cf X a/b/f`
 * having no a/b: made up as extracting makes them, root's and 0755, since a
 * tree is made and mounted from the entries alone. The items are in their
 * paths' order, so whatever is beneath one directory is together. An entry
 * beneath a file or a symlink has no place, and is refused. 0, or -1. */
static int add_parents(walk *w)
{
	size_t given = w->count;

	for (size_t i = 0u; i < given; i++) {
		char  *path = w->items[i].path;
		size_t n = strlen(path);

		while (n > 0u) {
			const char *before = i > 0u ? w->items[i - 1u].path : "";
			item        key = { 0 };
			const item *found;
			item       *made;

			while (n > 0u && path[n - 1u] != '/')
				n--;
			if (n == 0u || strncmp(before, path, n) == 0)
				break;
			if ((key.path = strndup(path, --n)) == NULL) {
				say(w->why, w->why_cap, "out of memory", NULL);
				return -1;
			}
			found = bsearch(&key, w->items, given, sizeof w->items[0], path_order);
			if (found != NULL) {
				int is_dir = S_ISDIR(found->st.st_mode);

				free(key.path);
				if (is_dir)
					break;
				say(w->why, w->why_cap, path, "it lies beneath what is not a directory");
				return -1;
			}
			fprintf(stderr, "hull: commit: %s: a directory the tar does not hold, made root's "
			        "and 0755\n", key.path);
			if ((made = add_item(w)) == NULL) {
				free(key.path);
				say(w->why, w->why_cap, "out of memory", NULL);
				return -1;
			}
			path = w->items[i].path;
			made->path = key.path;
			made->st.st_mode = S_IFDIR | 0755;
			made->root = 1;
		}
	}
	if (w->count != given)
		qsort(w->items, w->count, sizeof w->items[0], path_order);
	return 0;
}

/* `w`'s items as a manifest of `arch`, stored and named `ref`, with
 * `extra`; then the items freed. 0, or -1 with `why`. */
static int finish_commit(hull_store *store, walk *wp, const char *arch, const char *ref,
                         const hull_commit_extra *extra, hull_commit *out, char *why, size_t cap)
{
	walk     w = *wp;
	buf      manifest = { 0 };
	uint8_t *digests;
	int      result = -1;

	/* A tree not read whole is no tree to name. */
	if (w.failed)
		goto done;
	if (w.count > 1u)
		qsort(w.items, w.count, sizeof w.items[0], path_then_order);
	/* A path given twice -- a tar of `.` and `./boot` names boot's tree
	 * twice -- is one entry, the later, as extracting the tar leaves it;
	 * said, with the first such path. A directory's walk gives none. */
	{
		size_t kept = 0u;
		size_t twice = 0u;  /* paths, not entries: one given three times is one */
		size_t first = 0u;
		size_t last = SIZE_MAX;

		for (size_t i = 0u; i < w.count; i++) {
			if (kept > 0u && strcmp(w.items[kept - 1u].path, w.items[i].path) == 0) {
				free_item(&w.items[kept - 1u]);
				w.items[kept - 1u] = w.items[i];
				if (last != kept - 1u && twice++ == 0u)
					first = kept - 1u;
				last = kept - 1u;
				continue;
			}
			w.items[kept++] = w.items[i];
		}
		w.count = kept;
		if (twice != 0u)
			fprintf(stderr, "hull: commit: %s: given twice, the later kept, as extracting "
			        "the tar does%s\n", w.items[first].path,
			        twice > 1u ? "; and other paths the same" : "");
	}
	if (add_parents(&w) != 0)
		goto done;
	if (extra != NULL && extra->node_count != 0u) {
		size_t on_disk = w.count;

		for (size_t i = 0u; i < extra->node_count; i++) {
			const hull_node *node = &extra->nodes[i];
			item             key = { .path = node->path };
			item            *found = bsearch(&key, w.items, on_disk, sizeof w.items[0],
			                                 path_order);

			if (found != NULL) {
				if (!S_ISLNK(found->st.st_mode))
					found->st.st_mode = (found->st.st_mode & S_IFMT) | (node->mode & 07777u);
				continue;
			}
			if ((node->mode & S_IFMT) != S_IFCHR && (node->mode & S_IFMT) != S_IFBLK &&
			    (node->mode & S_IFMT) != S_IFIFO)
				continue;
			if (!is_relative(node->path) || !is_utf8(node->path))
				continue;
			if ((found = add_item(&w)) == NULL || (found->path = strdup(node->path)) == NULL) {
				say(why, cap, "out of memory", NULL);
				goto done;
			}
			found->st.st_mode = node->mode;
			found->st.st_rdev = makedev(node->major, node->minor);
			found->root = 1;
		}
		if (w.count > 1u)
			qsort(w.items, w.count, sizeof w.items[0], path_order);
	}
	digests = malloc(32u * (w.count + 1u));
	if (digests == NULL)
		goto done;
	for (size_t i = 0u; i < w.count; i++)
		if (S_ISREG(w.items[i].st.st_mode)) {
			memcpy(digests + 32u * out->objects++, w.items[i].digest, 32u);
			out->total_size += (uint64_t)w.items[i].st.st_size;
		}
	qsort(digests, out->objects, 32u, digest_order);
	{
		uint64_t distinct = 0u;

		for (uint64_t i = 0u; i < out->objects; i++)
			distinct += i == 0u || memcmp(digests + 32u * i, digests + 32u * (i - 1u), 32u) != 0;
		out->objects = distinct;
	}
	free(digests);
	out->entries = w.count;
	out->skipped = w.skipped;
	put_text(&manifest, "(8:manifest(4:arch");
	put_atom(&manifest, arch, strlen(arch));
	put_text(&manifest, ")(7:entries");
	for (size_t i = 0u; i < w.count; i++) {
		/* An owner the disk cannot say, a pulled layer's, over the disk's:
		 * 0:0 is root's, as the user's own file is. */
		if (extra != NULL && extra->owners != NULL) {
			hull_owner        key = { .path = w.items[i].path };
			const hull_owner *found = bsearch(&key, extra->owners, extra->owner_count,
			                                  sizeof extra->owners[0], owner_order);

			if (found != NULL) {
				w.items[i].root = found->uid == 0u && found->gid == 0u;
				w.items[i].st.st_uid = (uid_t)found->uid;
				w.items[i].st.st_gid = (gid_t)found->gid;
				if (found->capability != NULL && S_ISREG(w.items[i].st.st_mode) &&
				    (!found->has_object ||
				     memcmp(found->object, w.items[i].digest, 32u) == 0))
					add_capability(&w.items[i].xattrs, found->capability,
					               found->capability_length);
			}
		}
		put_entry(&manifest, &w.items[i]);
	}
	put_text(&manifest, ")");
	/* In A.2's order, after the entries and before the schema. */
	if (extra != NULL && extra->provenance != NULL)
		put(&manifest, extra->provenance, extra->provenance_length);
	if (extra != NULL && extra->runtime != NULL)
		put(&manifest, extra->runtime, extra->runtime_length);
	put_text(&manifest, "(6:schema1:1)(5:stats(10:file_count");
	put_number(&manifest, out->entries);
	put_text(&manifest, ")(12:object_count");
	put_number(&manifest, out->objects);
	put_text(&manifest, ")(10:total_size");
	put_number(&manifest, out->total_size);
	put_text(&manifest, ")))");
	if (manifest.failed) {
		say(why, cap, "out of memory", NULL);
		goto done;
	}
	if (store_manifest(store, &manifest, out->manifest, why, cap) == 0 &&
	    (ref == NULL || set_ref(store, ref, out->manifest, why, cap) == 0))
		result = 0;
done:
	for (size_t i = 0u; i < w.count; i++)
		free_item(&w.items[i]);
	free(w.items);
	free(manifest.data);
	return result;
}

int hull_store_commit(hull_store *store, const char *dir, const char *arch, const char *ref,
                      const hull_commit_extra *extra, hull_commit *out, char *why, size_t cap)
{
	walk w = { .why = why, .why_cap = cap };
	int  top;
	int  result;

	memset(out, 0, sizeof *out);
	if (ref != NULL && !is_ref(ref))
		return say(why, cap, "a ref is names of letters, digits and ._-:@, joined by /", NULL);
	if ((top = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		return say(why, cap, dir, strerror(errno));
	/* Shared: commits may run together, but not beside a gc, which could
	 * take an object before the ref that reaches it is written. */
	flock(store->lock, LOCK_SH);
	if (walk_dir(store, &w, top, "", out) != 0 && why[0] == '\0')
		say(why, cap, dir, "it could not be read whole");
	result = finish_commit(store, &w, arch, ref, extra, out, why, cap);
	flock(store->lock, LOCK_UN);
	return result;
}

int hull_store_commit_tar(hull_store *store, int fd, const char *arch, const char *ref,
                          const char *const *drop, const hull_commit_extra *extra,
                          hull_commit *out, char *why, size_t cap)
{
	walk w = { .why = why, .why_cap = cap, .user_root = extra != NULL && extra->user_root };
	int  result;

	memset(out, 0, sizeof *out);
	if (ref != NULL && !is_ref(ref))
		return say(why, cap, "a ref is names of letters, digits and ._-:@, joined by /", NULL);
	flock(store->lock, LOCK_SH);
	read_tar(store, &w, fd, drop, out);
	result = finish_commit(store, &w, arch, ref, extra, out, why, cap);
	flock(store->lock, LOCK_UN);
	return result;
}

/* --- reading a manifest ----------------------------------------------------- */

/* The manifest `hex` names, checked against its name. Freed by the caller. */
static uint8_t *read_manifest(hull_store *store, const char *hex, size_t *length, char *why,
                              size_t cap)
{
	char        path[4300];
	struct stat st;
	uint8_t    *data;
	hull_sha256 h;
	uint8_t     digest[32];
	char        found[65];
	int         fd;

	snprintf(path, sizeof path, "%s/manifests/sha256/%s", store->root, hex);
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0 || fstat(fd, &st) != 0 ||
	    st.st_size > (off_t)(256u << 20) || (data = malloc((size_t)st.st_size + 1u)) == NULL) {
		say(why, cap, path, strerror(errno));
		if (fd >= 0)
			close(fd);
		return NULL;
	}
	*length = (size_t)st.st_size;
	if (read(fd, data, *length) != (ssize_t)*length) {
		close(fd);
		free(data);
		say(why, cap, path, "it could not be read");
		return NULL;
	}
	close(fd);
	hull_sha256_init(&h);
	hull_sha256_update(&h, data, *length);
	hull_sha256_final(&h, digest);
	hex_of(digest, found);
	if (strcmp(found, hex) != 0) {
		free(data);
		say(why, cap, path, "its bytes are not the manifest its name says");
		return NULL;
	}
	return data;
}

/* An image's other names, as docker reads them: postgres, postgres:latest
 * and docker.io/library/postgres:latest are one image, so one pulled by
 * any of them is there by the rest. Asked only where the ref itself is not
 * there. Its link's target as readlink() gives it, or -1 with ENOENT. */
static ssize_t other_spelling(hull_store *store, const char *ref, char *target, size_t cap)
{
	static const char *const heads[] = { "docker.io/library/", "docker.io/", "library/", "" };
	const char *bare = ref;
	const char *slash;
	const char *tag;
	char        name[300];
	char        path[4400];
	int         by_digest = strchr(ref, '@') != NULL;

	for (unsigned i = 0u; i < 3u; i++)
		if (strncmp(bare, heads[i], strlen(heads[i])) == 0) {
			bare += strlen(heads[i]);
			break;
		}
	/* Another registry's: its first part has a dot or a colon, or is
	 * localhost, and it has the one spelling, but for :latest. */
	slash = strchr(bare, '/');
	snprintf(name, sizeof name, "%s", bare);
	tag = strrchr(name, ':');
	if (tag != NULL && strchr(tag, '/') != NULL)
		tag = NULL;
	if (tag != NULL && strcmp(tag, ":latest") == 0)
		name[tag - name] = '\0';
	else if (tag != NULL)
		by_digest = 1;      /* a tag of its own: spelled with it alone */
	for (unsigned i = 0u; i < sizeof heads / sizeof heads[0]; i++) {
		int elsewhere = slash != NULL && (memchr(bare, '.', (size_t)(slash - bare)) != NULL ||
		                                  memchr(bare, ':', (size_t)(slash - bare)) != NULL ||
		                                  strncmp(bare, "localhost/", 10u) == 0);

		/* library/ is for a name of one part, and the other way round. */
		if ((elsewhere && heads[i][0] != '\0') ||
		    (slash != NULL && strstr(heads[i], "library/") != NULL) ||
		    (slash == NULL && strcmp(heads[i], "docker.io/") == 0))
			continue;
		for (unsigned latest = 0u; latest < (by_digest ? 1u : 2u); latest++) {
			ssize_t n;

			if ((size_t)snprintf(path, sizeof path, "%s/refs/%s%s%s", store->root, heads[i], name,
			                     latest != 0u ? ":latest" : "") < sizeof path &&
			    (n = readlink(path, target, cap)) >= 0)
				return n;
		}
	}
	errno = ENOENT;
	return -1;
}

/* The manifest a ref names, as its hex. */
static int ref_manifest(hull_store *store, const char *ref, char hex[65], char *why, size_t cap)
{
	char    path[4400];
	char    target[4400];
	ssize_t n;
	char   *name;

	if (!is_ref(ref))
		return say(why, cap, "a ref is names of letters, digits and ._-:@, joined by /", NULL);
	snprintf(path, sizeof path, "%s/refs/%s", store->root, ref);
	n = readlink(path, target, sizeof target - 1u);
	if (n < 0 && errno == ENOENT)
		n = other_spelling(store, ref, target, sizeof target - 1u);
	if (n < 0)
		return say(why, cap, ref, errno == ENOENT ? "no such ref" : strerror(errno));
	target[n] = '\0';
	name = strrchr(target, '/');
	name = name != NULL ? name + 1 : target;
	if (strlen(name) != 64u || strspn(name, "0123456789abcdef") != 64u)
		return say(why, cap, ref, "it names no manifest");
	snprintf(hex, 65, "%.64s", name);
	return 0;
}

/* What names a manifest: a ref, or sha256:HEX for the manifest itself. */
static int name_manifest(hull_store *store, const char *name, char hex[65], char *why,
                         size_t cap)
{
	const char *given = name + 7;

	if (strncmp(name, "sha256:", 7u) != 0)
		return ref_manifest(store, name, hex, why, cap);
	if (strlen(given) != 64u || strspn(given, "0123456789abcdef") != 64u)
		return say(why, cap, name, "a manifest is sha256: and 64 lowercase hex digits");
	memcpy(hex, given, 65u);
	return 0;
}

/* `(key ...)` in a record: the list. */
static int find(const hull_sexpr_doc *doc, const hull_sexpr_form *record, const char *key,
                hull_sexpr_form *found)
{
	hull_sexpr_form item;
	hull_sexpr_form name;
	int             more;

	hull_sexpr_child(doc, record, &item);
	for (more = hull_sexpr_next(doc, &item, &item); more; more = hull_sexpr_next(doc, &item, &item))
		if (item.kind == HULL_SEXPR_LIST && hull_sexpr_child(doc, &item, &name) &&
		    hull_sexpr_is(doc, &name, key)) {
			*found = item;
			return 1;
		}
	return 0;
}

/* `(key value ...)` in a record: its first value. */
static int field(const hull_sexpr_doc *doc, const hull_sexpr_form *record, const char *key,
                 hull_sexpr_form *value)
{
	hull_sexpr_form item;
	hull_sexpr_form name;

	return find(doc, record, key, &item) && hull_sexpr_child(doc, &item, &name) &&
	       hull_sexpr_next(doc, &name, value);
}

static unsigned long long number(const hull_sexpr_doc *doc, const hull_sexpr_form *value)
{
	char text[24];

	if (value->kind != HULL_SEXPR_ATOM || value->content_length >= sizeof text)
		return 0u;
	memcpy(text, doc->data + value->content, value->content_length);
	text[value->content_length] = '\0';
	return strtoull(text, NULL, 10);
}

/* The manifest's `(7:entries ...)`, opened: its elements after the first
 * are the entries. */
static int open_entries(hull_sexpr_doc *doc, const uint8_t *data, size_t length,
                        hull_sexpr_form *entries)
{
	hull_sexpr_form top;
	hull_sexpr_form head;

	return hull_sexpr_open(doc, data, length, HULL_SEXPR_CANONICAL, NULL) == HULL_SEXPR_OK &&
	       hull_sexpr_first(doc, &top) && hull_sexpr_child(doc, &top, &head) &&
	       hull_sexpr_is(doc, &head, "manifest") && find(doc, &top, "entries", entries);
}

/* --- materializing ------------------------------------------------------ */

/* A relative path a manifest may hold: no `/` at either end, no empty,
 * `.` or `..` component. */
static int is_relative(const char *path)
{
	const char *start = path;

	if (path[0] == '\0')
		return 0;
	for (const char *p = path;; p++)
		if (*p == '/' || *p == '\0') {
			size_t n = (size_t)(p - start);

			if (n == 0u || (n == 1u && start[0] == '.') ||
			    (n == 2u && start[0] == '.' && start[1] == '.'))
				return 0;
			if (*p == '\0')
				return 1;
			start = p + 1;
		}
}

/* The directory a path's leaf is made in, resolved beneath `root` and
 * through no symlink; `leaf` points into `path`. */
static int parent_of(int root, char *path, const char **leaf)
{
	struct open_how how = { .flags = O_PATH | O_DIRECTORY | O_CLOEXEC,
	                        .resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS };
	char           *slash = strrchr(path, '/');
	int             fd;

	if (slash == NULL) {
		*leaf = path;
		return dup(root);
	}
	*slash = '\0';
	fd = (int)syscall(SYS_openat2, root, path, &how, sizeof how);
	*slash = '/';
	*leaf = slash + 1;
	return fd;
}

/* An object's content into a new file, checked against its name. */
static int copy_object(hull_store *store, const uint8_t digest[32], int dir, const char *leaf,
                       mode_t mode, char *why, size_t cap)
{
	static uint8_t chunk[1 << 16];
	char           hex[65];
	char           path[4300];
	hull_sha256    h;
	uint8_t        found[32];
	ssize_t        n;
	int            in;
	int            out;

	hex_of(digest, hex);
	snprintf(path, sizeof path, "%s/objects/sha256/%.2s/%s", store->root, hex, hex);
	if ((in = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return say(why, cap, path, strerror(errno));
	out = openat(dir, leaf, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (out < 0) {
		close(in);
		return say(why, cap, leaf, strerror(errno));
	}
	hull_sha256_init(&h);
	while ((n = read(in, chunk, sizeof chunk)) > 0) {
		hull_sha256_update(&h, chunk, (size_t)n);
		if (write(out, chunk, (size_t)n) != n) {
			n = -1;
			break;
		}
	}
	hull_sha256_final(&h, found);
	close(in);
	if (n < 0 || fchmod(out, mode) != 0 || close(out) != 0)
		return say(why, cap, leaf, strerror(errno));
	if (memcmp(found, digest, 32u) != 0)
		return say(why, cap, path, "its content is not the object its name says");
	return 0;
}

/* As hull_store_materialize(), under a lock the caller holds. */
static int materialize_locked(hull_store *store, const char *ref, const char *under,
                              const char *dir, uint64_t *skipped, char *why, size_t cap)
{
	size_t          under_length = under != NULL ? strlen(under) : 0u;
	char            hex[65];
	uint8_t        *data;
	size_t          length;
	hull_sexpr_doc  doc;
	hull_sexpr_form entries;
	hull_sexpr_form entry;
	char          **dirs = NULL;
	mode_t         *dir_modes = NULL;
	size_t          dir_count = 0u;
	int             root;
	int             more;
	int             result = -1;
	uint64_t        kept = 0u;       /* owners the user's file stands for */
	char            first_kept[4096] = "";
	uint64_t        capable = 0u;    /* files whose capabilities were left out */
	char            first_capable[4096] = "";
	static const struct timespec epoch[2] = { { 0, 0 }, { 0, 0 } };

	*skipped = 0u;
	if (name_manifest(store, ref, hex, why, cap) != 0 ||
	    (data = read_manifest(store, hex, &length, why, cap)) == NULL)
		return -1;
	if (!open_entries(&doc, data, length, &entries)) {
		free(data);
		return say(why, cap, ref, "its manifest is not one");
	}
	if (mkdir(dir, 0700) != 0 && errno != EEXIST) {
		free(data);
		return say(why, cap, dir, strerror(errno));
	}
	if ((root = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) {
		free(data);
		return say(why, cap, dir, strerror(errno));
	}
	{
		DIR           *list = fdopendir(dup(root));
		struct dirent *item;
		int            empty = 1;

		while (list != NULL && (item = readdir(list)) != NULL)
			empty &= strcmp(item->d_name, ".") == 0 || strcmp(item->d_name, "..") == 0;
		if (list != NULL)
			closedir(list);
		if (!empty) {
			close(root);
			free(data);
			return say(why, cap, dir, "it is not empty");
		}
	}
	more = hull_sexpr_child(&doc, &entries, &entry);
	for (more = more && hull_sexpr_next(&doc, &entry, &entry); more;
	     more = hull_sexpr_next(&doc, &entry, &entry)) {
		hull_sexpr_form value;
		char            path[PATH_MAX];
		char            kind[16] = "";
		const char     *leaf;
		mode_t          mode;
		int             parent;
		int             made = 0;

		if (!field(&doc, &entry, "path", &value) || value.content_length >= sizeof path)
			goto bad;
		memcpy(path, doc.data + value.content, value.content_length);
		path[value.content_length] = '\0';
		if (!is_relative(path) || memchr(path, '\0', value.content_length) != NULL)
			goto bad;
		/* Only what lies beneath `under`, made relative to it: the
		 * directory itself is `dir`. */
		if (under_length > 0u) {
			if (strncmp(path, under, under_length) != 0 || path[under_length] != '/')
				continue;
			memmove(path, path + under_length + 1u, strlen(path + under_length + 1u) + 1u);
		}
		if (field(&doc, &entry, "kind", &value) && value.content_length < sizeof kind)
			memcpy(kind, doc.data + value.content, value.content_length);
		mode = field(&doc, &entry, "mode", &value) ? (mode_t)(number(&doc, &value) & 07777) : 0644;
		if ((parent = parent_of(root, path, &leaf)) < 0) {
			say(why, cap, path, "its directory is not one beneath the target, through no symlink");
			goto done;
		}
		if (strcmp(kind, "dir") == 0) {
			char **grown = realloc(dirs, (dir_count + 1u) * sizeof *dirs);
			mode_t *modes = realloc(dir_modes, (dir_count + 1u) * sizeof *dir_modes);

			if (grown != NULL)
				dirs = grown;
			if (modes != NULL)
				dir_modes = modes;
			/* 0700 until every entry is in: the manifest's mode, which
			 * may not let the user write, is set last. */
			made = grown != NULL && modes != NULL && mkdirat(parent, leaf, 0700) == 0;
			if (made) {
				dirs[dir_count] = strdup(path);
				dir_modes[dir_count++] = mode;
			}
		} else if (strcmp(kind, "reg") == 0) {
			if (!field(&doc, &entry, "object", &value) || value.content_length != 32u) {
				close(parent);
				goto bad;
			}
			if (copy_object(store, doc.data + value.content, parent, leaf, 0600, why, cap) != 0) {
				close(parent);
				goto done;
			}
			made = 1;
		} else if (strcmp(kind, "symlink") == 0) {
			char target[PATH_MAX];

			if (field(&doc, &entry, "target", &value) && value.content_length < sizeof target) {
				memcpy(target, doc.data + value.content, value.content_length);
				target[value.content_length] = '\0';
				made = symlinkat(target, parent, leaf) == 0;
			}
		} else if (strcmp(kind, "fifo") == 0) {
			made = mkfifoat(parent, leaf, mode) == 0;
		} else if (strcmp(kind, "dev") == 0 || strcmp(kind, "hardlink") == 0) {
			fprintf(stderr, "hull: materialize: %s: a %s, which is not made here, left out\n",
			        path, kind);
			(*skipped)++;
			close(parent);
			continue;
		} else {
			close(parent);
			goto bad;
		}
		if (!made) {
			say(why, cap, path, strerror(errno));
			close(parent);
			goto done;
		}
		/* The user's, group too: what is made in a setgid directory takes
		 * the directory's group, which a machine's user namespace, mapping
		 * the user's own alone, cannot write under. */
		if (fchownat(parent, leaf, (uid_t)-1, getgid(), AT_SYMLINK_NOFOLLOW) != 0) {
			say(why, cap, path, strerror(errno));
			close(parent);
			goto done;
		}
		/* An owner other than root and the user cannot be given rootless:
		 * the user's file stands for both. */
		if (field(&doc, &entry, "owner", &value) && value.kind == HULL_SEXPR_LIST) {
			/* Said once, at the end: a tree of a distribution's
			 * files is every entry of it. */
			if (kept++ == 0u)
				snprintf(first_kept, sizeof first_kept, "%s", path);
			(*skipped)++;
		}
		if (field(&doc, &entry, "xattrs", &value)) {
			hull_sexpr_form pair = value;
			char            at[64];
			int             fd = openat(parent, leaf, O_PATH | O_NOFOLLOW | O_CLOEXEC);
			int             go;

			snprintf(at, sizeof at, "/proc/self/fd/%d", fd);
			for (go = 1; fd >= 0 && go; go = hull_sexpr_next(&doc, &pair, &pair)) {
				hull_sexpr_form name;
				hull_sexpr_form bytes;
				char            key[256];

				if (pair.kind != HULL_SEXPR_LIST || !hull_sexpr_child(&doc, &pair, &name) ||
				    !hull_sexpr_next(&doc, &name, &bytes) || name.content_length >= sizeof key)
					continue;
				memcpy(key, doc.data + name.content, name.content_length);
				key[name.content_length] = '\0';
				/* Root's to set, on a disk: said once, at the end. */
				if (strcmp(key, "security.capability") == 0 && geteuid() != 0) {
					if (capable++ == 0u)
						snprintf(first_capable, sizeof first_capable, "%s", path);
					(*skipped)++;
					continue;
				}
				if (setxattr(at, key, doc.data + bytes.content, bytes.content_length, 0) != 0) {
					fprintf(stderr, "hull: materialize: %s: xattr %s: %s, left out\n", path, key,
					        strerror(errno));
					(*skipped)++;
				}
			}
			if (fd >= 0)
				close(fd);
		}
		/* A file's mode, 0600 until here: a chown may clear its setuid and
		 * setgid bits, and an xattr is not set on one its owner may not
		 * write. Directories are given theirs last. */
		if ((strcmp(kind, "reg") == 0 || strcmp(kind, "fifo") == 0) &&
		    fchmodat(parent, leaf, mode, 0) != 0) {
			say(why, cap, path, strerror(errno));
			close(parent);
			goto done;
		}
		/* The stored tree's mtime, epoch 0 (Appendix A.2), and not the
		 * moment of its checkout: apt asks deb.debian.org for an
		 * InRelease If-Modified-Since its list's mtime, so an image's
		 * lists stamped "now" were answered 304 and kept, and a build
		 * step's apt-get update on a debian:13 a week old failed on
		 * their expired Valid-Until. A directory's is given last,
		 * once nothing more is made in it. */
		if (strcmp(kind, "dir") != 0 &&
		    utimensat(parent, leaf, epoch, AT_SYMLINK_NOFOLLOW) != 0) {
			say(why, cap, path, strerror(errno));
			close(parent);
			goto done;
		}
		close(parent);
	}
	/* Deepest first, so a directory's mode never stops its own. */
	for (size_t i = dir_count; i > 0u; i--)
		if (fchmodat(root, dirs[i - 1u], dir_modes[i - 1u], 0) != 0 ||
		    utimensat(root, dirs[i - 1u], epoch, AT_SYMLINK_NOFOLLOW) != 0) {
			say(why, cap, dirs[i - 1u], strerror(errno));
			goto done;
		}
	/* The tree's own root last: a machine's / is a directory anyone may
	 * enter, as a dir source's is, and a non-root uid in a build step --
	 * apt's _apt, a maintainer script dropping privilege -- cannot
	 * traverse a 0700 one, EACCES on execve of a 0755 binary beneath it. A
	 * commit records the tree's contents, not the root, so there is no
	 * mode to read; 0755 is the root every image ships. Made 0700 while it
	 * fills, so a half-built checkout is not entered.
	 */
	if (fchmod(root, 0755) != 0 || futimens(root, epoch) != 0) {
		say(why, cap, dir, strerror(errno));
		goto done;
	}
	result = 0;
	goto done;
bad:
	say(why, cap, ref, "its manifest has an entry that is not one");
done:
	if (capable > 0u && !store->gives)
		fprintf(stderr, "hull: materialize: %llu file%s capabilities left out, %s's among them: "
		        "only root may set them on a disk\n", (unsigned long long)capable,
		        capable == 1u ? "'s" : "s'", first_capable);
	if (kept > 0u && !store->gives)
		fprintf(stderr, "hull: materialize: %llu %s owner kept as the user's, %s's among them: "
		        "another owner is not given rootless\n", (unsigned long long)kept,
		        kept == 1u ? "entry's" : "entries'", first_kept);
	for (size_t i = 0u; i < dir_count; i++)
		free(dirs[i]);
	free(dirs);
	free(dir_modes);
	close(root);
	free(data);
	return result;
}

/* Shared, so that gc, which takes the lock alone, cannot take an object
 * between the manifest's read and its copy. */
int hull_store_materialize(hull_store *store, const char *ref, const char *dir,
                           uint64_t *skipped, char *why, size_t cap)
{
	int result;

	flock(store->lock, LOCK_SH);
	result = materialize_locked(store, ref, NULL, dir, skipped, why, cap);
	flock(store->lock, LOCK_UN);
	return result;
}

int hull_store_materialize_under(hull_store *store, const char *ref, const char *under,
                                 const char *dir, uint64_t *skipped, char *why, size_t cap)
{
	int result;

	if (under[0] == '\0' || under[0] == '/' || under[strlen(under) - 1u] == '/')
		return say(why, cap, under, "is not a path within the tree");
	flock(store->lock, LOCK_SH);
	result = materialize_locked(store, ref, under, dir, skipped, why, cap);
	flock(store->lock, LOCK_UN);
	return result;
}

/* --- checkouts ------------------------------------------------------------ */

/* See store.h. */
/* How deep a tree is gone into with a directory open at each level: one
 * deeper than this is moved to its tree's top and taken apart there, since
 * a process has some thousand descriptors and a path room for two thousand
 * directories. */
#define REMOVE_DEPTH 100u

/* hull_store_remove_tree() of `name`, `depth` directories down from the one
 * open at `top`, -1 for the tree's own. */
static int remove_beneath(int parent, const char *name, int top, unsigned depth, int *moved)
{
	int            fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	DIR           *dir;
	struct dirent *entry;
	int            result;
	int            again;

	/* A directory of mode 0000, the user's own, opens once it is theirs to
	 * read; a symlink is no directory, and fails otherwise. */
	if (fd < 0 && errno == EACCES && fchmodat(parent, name, 0700, 0) == 0)
		fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return unlinkat(parent, name, 0) == 0 || errno == ENOENT ? 0 : -1;
	fchmod(fd, 0700);
	if (depth == REMOVE_DEPTH) {
		static _Atomic unsigned number;
		char                    aside[40];

		close(fd);
		do {
			snprintf(aside, sizeof aside, ".hull-removed-%u", number++);
			result = renameat(parent, name, top, aside);
		} while (result != 0 && (errno == EEXIST || errno == ENOTEMPTY || errno == ENOTDIR));
		*moved |= result == 0;
		return result;
	}
	if ((dir = fdopendir(fd)) == NULL) {
		close(fd);
		return -1;
	}
	do {
		again = 0;
		result = 0;
		rewinddir(dir);
		while ((entry = readdir(dir)) != NULL)
			if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0 &&
			    remove_beneath(dirfd(dir), entry->d_name, top < 0 ? dirfd(dir) : top,
			                   depth + 1u, top < 0 ? &again : moved) != 0)
				result = -1;
	} while (again);
	closedir(dir);
	return unlinkat(parent, name, AT_REMOVEDIR) == 0 ? result : -1;
}

int hull_store_remove_tree(int parent, const char *name)
{
	/* Never a directory above, whoever's name this is. */
	if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
		errno = EINVAL;
		return -1;
	}
	return remove_beneath(parent, name, -1, 0u, NULL);
}

int hull_store_checkout(hull_store *store, const char *name, int create, char *path,
                        size_t path_cap, uint64_t *skipped, char *why, size_t cap)
{
	char        hex[65];
	char        named[72];
	char        made[4400];
	struct stat st;
	int         result = -1;

	*skipped = 0u;
	if (name_manifest(store, name, hex, why, cap) != 0)
		return -1;
	if ((size_t)snprintf(path, path_cap, "%s/checkouts/sha256/%s", store->root, hex) >= path_cap)
		return say(why, cap, store->root, "a checkout's path would be too long");
	if (!create)
		return 0;
	flock(store->lock, LOCK_SH);
	if (lstat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
		flock(store->lock, LOCK_UN);
		return 0;
	}
	/* Made whole under tmp/ and renamed in, so that a checkout is the tree
	 * or absent; tmp/ is gc's to empty only under the lock alone. */
	snprintf(made, sizeof made, "%s/checkouts/sha256", store->root);
	if (make_dirs(made) != 0) {
		say(why, cap, made, strerror(errno));
		goto done;
	}
	snprintf(made, sizeof made, "%s/tmp/checkout-XXXXXX", store->root);
	if (mkdtemp(made) == NULL) {
		say(why, cap, made, strerror(errno));
		goto done;
	}
	snprintf(named, sizeof named, "sha256:%s", hex);
	if (materialize_locked(store, named, NULL, made, skipped, why, cap) != 0) {
		hull_store_remove_tree(AT_FDCWD, made);
		goto done;
	}
	/* Its / is 0755 already, materialize_locked having made the tree root
	 * a directory anyone may enter. Its files' bytes are on the disk before
	 * its name, which is all a later run asks after. */
	if (syncfs(store->lock) != 0) {
		say(why, cap, made, strerror(errno));
		hull_store_remove_tree(AT_FDCWD, made);
		goto done;
	}
	if (rename(made, path) != 0) {
		int taken = errno == EEXIST || errno == ENOTEMPTY;

		if (!taken)
			say(why, cap, path, strerror(errno));
		hull_store_remove_tree(AT_FDCWD, made);
		if (!taken)
			goto done;
	}
	result = 0;
done:
	flock(store->lock, LOCK_UN);
	return result;
}

/* --- diffing -------------------------------------------------------------- */

/* One side of a diff: its manifest, opened, and where its walk is. */
typedef struct side {
	uint8_t        *data;
	hull_sexpr_doc  doc;
	hull_sexpr_form top;
	hull_sexpr_form entry;
	int             more;
	const uint8_t  *path;          /* the entry's */
	size_t          path_length;
	const uint8_t  *last;          /* the entry's before it, or NULL */
	size_t          last_length;
} side;

static int open_side(hull_store *store, const char *name, side *s, char *why, size_t cap)
{
	char            hex[65];
	size_t          length;
	hull_sexpr_form entries;

	memset(s, 0, sizeof *s);
	if (name_manifest(store, name, hex, why, cap) != 0 ||
	    (s->data = read_manifest(store, hex, &length, why, cap)) == NULL)
		return -1;
	if (!open_entries(&s->doc, s->data, length, &entries) || !hull_sexpr_first(&s->doc, &s->top)) {
		free(s->data);
		s->data = NULL;
		return say(why, cap, name, "its manifest is not one");
	}
	s->more = hull_sexpr_child(&s->doc, &entries, &s->entry) &&
	          hull_sexpr_next(&s->doc, &s->entry, &s->entry);
	return 0;
}

/* The side's next entry's path, or 0 at its end; -1 for an entry with
 * none, or one out of order, which no manifest of ours holds. */
static int side_path(side *s)
{
	hull_sexpr_form value;

	if (!s->more)
		return 0;
	if (!field(&s->doc, &s->entry, "path", &value) || value.kind != HULL_SEXPR_ATOM)
		return -1;
	s->path = s->doc.data + value.content;
	s->path_length = value.content_length;
	if (s->last != NULL) {
		size_t n = s->last_length < s->path_length ? s->last_length : s->path_length;
		int    order = memcmp(s->last, s->path, n);

		if (order > 0 || (order == 0 && s->last_length >= s->path_length))
			return -1;
	}
	return 1;
}

static void side_next(side *s)
{
	s->last = s->path;
	s->last_length = s->path_length;
	s->more = hull_sexpr_next(&s->doc, &s->entry, &s->entry);
}

/* `key`'s whole form in each record, the same bytes or both absent. */
static int same_field(const hull_sexpr_doc *a, const hull_sexpr_form *ra, const hull_sexpr_doc *b,
                      const hull_sexpr_form *rb, const char *key)
{
	hull_sexpr_form fa;
	hull_sexpr_form fb;
	int             in_a = find(a, ra, key, &fa);
	int             in_b = find(b, rb, key, &fb);

	if (in_a != in_b)
		return 0;
	return !in_a || (fa.extent == fb.extent &&
	                 memcmp(a->data + fa.offset, b->data + fb.offset, fa.extent) == 0);
}

/* A field's value as text: an atom's bytes, or for an owner given by ids,
 * uid:gid. */
static void field_text(const hull_sexpr_doc *doc, const hull_sexpr_form *record, const char *key,
                       char *out, size_t cap)
{
	hull_sexpr_form value;

	snprintf(out, cap, "none");
	if (!field(doc, record, key, &value))
		return;
	if (value.kind == HULL_SEXPR_ATOM) {
		snprintf(out, cap, "%.*s", (int)value.content_length, doc->data + value.content);
	} else if (strcmp(key, "owner") == 0) {
		hull_sexpr_form owner;
		hull_sexpr_form id;

		if (find(doc, record, "owner", &owner)) {
			unsigned long long uid = 0u;
			unsigned long long gid = 0u;

			if (field(doc, &owner, "uid", &id))
				uid = number(doc, &id);
			if (field(doc, &owner, "gid", &id))
				gid = number(doc, &id);
			snprintf(out, cap, "%llu:%llu", uid, gid);
		}
	}
}

/* What differs between two entries of one path, said as `kind reg -> dir,
 * mode 0644 -> 0755, content`. A kind that changed is said alone with the
 * mode and owner, since its other fields belong to the kinds. */
static void entry_changes(const side *a, const side *b, char *out, size_t cap)
{
	char   from[300];
	char   to[300];
	size_t at = 0u;
	int    kind = !same_field(&a->doc, &a->entry, &b->doc, &b->entry, "kind");

	out[0] = '\0';
#define SAY(...) do { \
		int n_ = snprintf(out + at, cap - at, "%s", at > 0u ? ", " : ""); \
		if (n_ > 0 && (size_t)n_ < cap - at) at += (size_t)n_; \
		n_ = snprintf(out + at, cap - at, __VA_ARGS__); \
		if (n_ > 0 && (size_t)n_ < cap - at) at += (size_t)n_; \
	} while (0)
	if (kind) {
		field_text(&a->doc, &a->entry, "kind", from, sizeof from);
		field_text(&b->doc, &b->entry, "kind", to, sizeof to);
		SAY("kind %s -> %s", from, to);
	}
	if (!same_field(&a->doc, &a->entry, &b->doc, &b->entry, "mode")) {
		hull_sexpr_form value;
		unsigned long long old_mode = 0u;
		unsigned long long new_mode = 0u;

		if (field(&a->doc, &a->entry, "mode", &value))
			old_mode = number(&a->doc, &value);
		if (field(&b->doc, &b->entry, "mode", &value))
			new_mode = number(&b->doc, &value);
		SAY("mode %04llo -> %04llo", old_mode, new_mode);
	}
	if (!same_field(&a->doc, &a->entry, &b->doc, &b->entry, "owner")) {
		field_text(&a->doc, &a->entry, "owner", from, sizeof from);
		field_text(&b->doc, &b->entry, "owner", to, sizeof to);
		SAY("owner %s -> %s", from, to);
	}
	if (!kind) {
		if (!same_field(&a->doc, &a->entry, &b->doc, &b->entry, "object") ||
		    !same_field(&a->doc, &a->entry, &b->doc, &b->entry, "size"))
			SAY("content");
		if (!same_field(&a->doc, &a->entry, &b->doc, &b->entry, "target")) {
			field_text(&a->doc, &a->entry, "target", from, sizeof from);
			field_text(&b->doc, &b->entry, "target", to, sizeof to);
			SAY("target %s -> %s", from, to);
		}
		if (!same_field(&a->doc, &a->entry, &b->doc, &b->entry, "dev"))
			SAY("device");
	}
	if (!same_field(&a->doc, &a->entry, &b->doc, &b->entry, "xattrs"))
		SAY("xattrs");
	/* A field no manifest of this version writes, which differs. */
	if (at == 0u)
		SAY("other");
#undef SAY
}

int hull_store_diff(hull_store *store, const char *from, const char *to,
                    void (*each)(void *context, char change, const char *path, const char *what),
                    void *context, char *why, size_t cap)
{
	side  a;
	side  b;
	int   result = -1;
	int   differ = 0;
	char  path[PATH_MAX];
	char  what[2048];

	flock(store->lock, LOCK_SH);
	if (open_side(store, from, &a, why, cap) != 0) {
		flock(store->lock, LOCK_UN);
		return -1;
	}
	if (open_side(store, to, &b, why, cap) != 0) {
		flock(store->lock, LOCK_UN);
		free(a.data);
		return -1;
	}
	flock(store->lock, LOCK_UN);
	if (!same_field(&a.doc, &a.top, &b.doc, &b.top, "arch")) {
		char old_arch[64];
		char new_arch[64];

		field_text(&a.doc, &a.top, "arch", old_arch, sizeof old_arch);
		field_text(&b.doc, &b.top, "arch", new_arch, sizeof new_arch);
		snprintf(what, sizeof what, "arch %s -> %s", old_arch, new_arch);
		each(context, '~', NULL, what);
		differ = 1;
	}
	/* A.4's defaults, said by the keys that differ, and A.5's record of
	 * where a tree came from, said whole. */
	if (!same_field(&a.doc, &a.top, &b.doc, &b.top, "runtime")) {
		static const char *const keys[] = { "cmd", "entrypoint", "env", "ports",
		                                    "stop_signal", "user", "volumes", "workdir" };
		hull_sexpr_form ra = { 0 };
		hull_sexpr_form rb = { 0 };
		size_t          at;
		int             in_a = find(&a.doc, &a.top, "runtime", &ra);
		int             in_b = find(&b.doc, &b.top, "runtime", &rb);

		at = (size_t)snprintf(what, sizeof what, "runtime %s",
		                      !in_a ? "added" : !in_b ? "removed" : "changed:");
		for (unsigned i = 0u; in_a && in_b && i < sizeof keys / sizeof keys[0]; i++)
			if (!same_field(&a.doc, &ra, &b.doc, &rb, keys[i]) && at < sizeof what)
				at += (size_t)snprintf(what + at, sizeof what - at, " %s", keys[i]);
		each(context, '~', NULL, what);
		differ = 1;
	}
	if (!same_field(&a.doc, &a.top, &b.doc, &b.top, "provenance")) {
		each(context, '~', NULL, "provenance");
		differ = 1;
	}
	for (;;) {
		int in_a = side_path(&a);
		int in_b = side_path(&b);
		int order;

		if (in_a < 0 || in_b < 0) {
			say(why, cap, in_a < 0 ? from : to,
			    "its manifest has an entry with no path, or out of order");
			goto done;
		}
		if (!in_a && !in_b)
			break;
		if (!in_a) {
			order = 1;
		} else if (!in_b) {
			order = -1;
		} else {
			size_t n = a.path_length < b.path_length ? a.path_length : b.path_length;

			order = memcmp(a.path, b.path, n);
			if (order == 0)
				order = a.path_length < b.path_length ? -1 : a.path_length > b.path_length;
		}
		if (order < 0) {
			snprintf(path, sizeof path, "%.*s", (int)a.path_length, a.path);
			each(context, '-', path, "");
			differ = 1;
			side_next(&a);
		} else if (order > 0) {
			snprintf(path, sizeof path, "%.*s", (int)b.path_length, b.path);
			each(context, '+', path, "");
			differ = 1;
			side_next(&b);
		} else {
			if (a.entry.extent != b.entry.extent ||
			    memcmp(a.doc.data + a.entry.offset, b.doc.data + b.entry.offset,
			           a.entry.extent) != 0) {
				snprintf(path, sizeof path, "%.*s", (int)a.path_length, a.path);
				entry_changes(&a, &b, what, sizeof what);
				each(context, '~', path, what);
				differ = 1;
			}
			side_next(&a);
			side_next(&b);
		}
	}
	result = differ;
done:
	free(a.data);
	free(b.data);
	return result;
}

/* --- tags and the readable view ------------------------------------------- */

int hull_store_tag(hull_store *store, const char *from, const char *ref, char hex[65], char *why,
                   size_t cap)
{
	uint8_t *data;
	size_t   length;
	int      result = -1;

	if (!is_ref(ref))
		return say(why, cap, "a ref is names of letters, digits and ._-:@, joined by /", NULL);
	/* Shared, so that gc cannot take the manifest between its read here
	 * and the ref that then reaches it. */
	flock(store->lock, LOCK_SH);
	if (name_manifest(store, from, hex, why, cap) == 0 &&
	    (data = read_manifest(store, hex, &length, why, cap)) != NULL) {
		free(data);
		result = set_ref(store, ref, hex, why, cap);
	}
	flock(store->lock, LOCK_UN);
	return result;
}

int hull_store_untag(hull_store *store, const char *ref, char *why, size_t cap)
{
	char        path[4400];
	struct stat st;

	if (!is_ref(ref))
		return say(why, cap, "a ref is names of letters, digits and ._-:@, joined by /", NULL);
	snprintf(path, sizeof path, "%s/refs/%s", store->root, ref);
	if (lstat(path, &st) != 0 || !S_ISLNK(st.st_mode))
		return say(why, cap, ref, "no such ref");
	if (unlink(path) != 0)
		return say(why, cap, ref, strerror(errno));
	return 0;
}

/* A bare token the reader takes back as these bytes: a symbol, or a number,
 * which is a symbol's digits. */
static int is_token(const uint8_t *bytes, size_t n)
{
	if (n == 0u)
		return 0;
	for (size_t i = 0u; i < n; i++)
		if (!((bytes[i] >= 'a' && bytes[i] <= 'z') || (bytes[i] >= 'A' && bytes[i] <= 'Z') ||
		      (bytes[i] >= '0' && bytes[i] <= '9') || strchr("_-.:/+@", bytes[i]) != NULL))
			return 0;
	return 1;
}

/* Text a string can hold: UTF-8 with no control byte but a newline or a
 * tab, which are escaped. */
static int is_text(const uint8_t *bytes, size_t n)
{
	char copy[4096];

	if (n >= sizeof copy)
		return 0;
	for (size_t i = 0u; i < n; i++)
		if ((bytes[i] < 0x20u && bytes[i] != '\n' && bytes[i] != '\t') || bytes[i] == 0x7fu)
			return 0;
	memcpy(copy, bytes, n);
	copy[n] = '\0';
	return is_utf8(copy);
}

/* One atom: a string where A.2 makes the field a string, a token where it
 * can be one, else a string where it is text, else #hex#; each parses back
 * to the same bytes. */
static void show_atom(FILE *out, const uint8_t *bytes, size_t n, int string)
{
	if (!string && is_token(bytes, n)) {
		fwrite(bytes, 1u, n, out);
	} else if (is_text(bytes, n)) {
		fputc('"', out);
		for (size_t i = 0u; i < n; i++) {
			if (bytes[i] == '"' || bytes[i] == '\\')
				fprintf(out, "\\%c", bytes[i]);
			else if (bytes[i] == '\n')
				fputs("\\n", out);
			else if (bytes[i] == '\t')
				fputs("\\t", out);
			else
				fputc(bytes[i], out);
		}
		fputc('"', out);
	} else {
		fputc('#', out);
		for (size_t i = 0u; i < n; i++)
			fprintf(out, "%02x", bytes[i]);
		fputc('#', out);
	}
}

/* A list on one line, or with its elements each on a line of their own
 * where it is the manifest or its entries, so that a diff of two views is
 * a line per entry. */
static void show_form(FILE *out, const hull_sexpr_doc *doc, const hull_sexpr_form *form, int depth)
{
	hull_sexpr_form item;
	hull_sexpr_form head;
	int             more;
	int             broken;
	int             string;

	if (form->kind != HULL_SEXPR_LIST) {
		show_atom(out, doc->data + form->content, form->content_length, 0);
		return;
	}
	more = hull_sexpr_child(doc, form, &head);
	broken = more && (hull_sexpr_is(doc, &head, "manifest") || hull_sexpr_is(doc, &head, "entries"));
	string = more && (hull_sexpr_is(doc, &head, "path") || hull_sexpr_is(doc, &head, "target"));
	fputc('(', out);
	for (item = head; more; more = hull_sexpr_next(doc, &item, &item)) {
		if (item.offset != head.offset && broken)
			fprintf(out, "\n%*s", 2 * (depth + 1), "");
		else if (item.offset != head.offset)
			fputc(' ', out);
		if (item.kind == HULL_SEXPR_LIST)
			show_form(out, doc, &item, depth + 1);
		else
			show_atom(out, doc->data + item.content, item.content_length,
			          string && item.offset != head.offset);
	}
	fputc(')', out);
}

/* --- for a pack (store/pack.c) --------------------------------------------- */

int hull_store_manifest_of(hull_store *store, const char *name, char hex[65], uint8_t **data,
                           size_t *length, char *why, size_t cap)
{
	flock(store->lock, LOCK_SH);
	*data = name_manifest(store, name, hex, why, cap) == 0 ?
	        read_manifest(store, hex, length, why, cap) : NULL;
	flock(store->lock, LOCK_UN);
	return *data != NULL ? 0 : -1;
}

/* sha256 of nothing. */
#define EMPTY_OBJECT "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"

int hull_store_object_open(hull_store *store, const uint8_t digest[32], int *executable)
{
	char        hex[65];
	char        path[4300];
	struct stat st;
	int         fd;

	hex_of(digest, hex);
	snprintf(path, sizeof path, "%s/objects/sha256/%.2s/%s", store->root, hex, hex);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	/* One of no bytes under another's name than nothing's is what a power
	 * cut left, and no object: a pull fetches it. */
	if (fd >= 0 && (fstat(fd, &st) != 0 || (st.st_size == 0 && strcmp(hex, EMPTY_OBJECT) != 0))) {
		close(fd);
		errno = ENOENT;
		return -1;
	}
	if (fd >= 0 && executable != NULL)
		*executable = (st.st_mode & 0111) != 0;
	return fd;
}

int hull_store_object_put(hull_store *store, int fd, uint64_t size, int executable,
                          const uint8_t digest[32], char *why, size_t cap)
{
	struct stat st = { .st_mode = executable ? 0755 : 0644 };
	uint8_t     got[32];
	int         made;

	if (store_object_of(store, fd, size, &st, got, NULL, &made, why, cap) != 0)
		return -1;
	if (memcmp(got, digest, 32u) != 0) {
		char hex[65];

		hex_of(digest, hex);
		return say(why, cap, hex, "the object's bytes are not the object its name says");
	}
	return 0;
}

int hull_store_manifest_put(hull_store *store, const uint8_t *data, size_t length,
                            const char *ref, char hex[65], char *why, size_t cap)
{
	buf  b = { .data = (uint8_t *)data, .length = length, .cap = length };
	int  result;

	if (ref != NULL && !is_ref(ref))
		return say(why, cap, "a ref is names of letters, digits and ._-:@, joined by /", NULL);
	/* Shared, as a commit's is: a caller may hold it shared already, by
	 * another descriptor, and would wait for itself. */
	flock(store->lock, LOCK_SH);
	result = store_manifest(store, &b, hex, why, cap) == 0 &&
	         (ref == NULL || set_ref(store, ref, hex, why, cap) == 0) ? 0 : -1;
	flock(store->lock, LOCK_UN);
	return result;
}

int hull_store_resolve(hull_store *store, const char *name, char hex[65], char *why, size_t cap)
{
	uint8_t *data;
	size_t   length;

	flock(store->lock, LOCK_SH);
	data = name_manifest(store, name, hex, why, cap) == 0 ?
	       read_manifest(store, hex, &length, why, cap) : NULL;
	flock(store->lock, LOCK_UN);
	free(data);
	return data != NULL ? 0 : -1;
}

int hull_store_with_runtime(hull_store *store, const char *name, const uint8_t *runtime,
                            size_t runtime_length, char hex[65], char *why, size_t cap)
{
	char            from[65];
	uint8_t        *data;
	size_t          length;
	hull_sexpr_doc  doc;
	hull_sexpr_form top;
	hull_sexpr_form found;
	buf             out = { 0 };
	size_t          cut_at;
	size_t          cut_length = 0u;
	int             result = -1;

	flock(store->lock, LOCK_SH);
	data = name_manifest(store, name, from, why, cap) == 0 ?
	       read_manifest(store, from, &length, why, cap) : NULL;
	if (data == NULL)
		goto done;
	if (hull_sexpr_open(&doc, data, length, HULL_SEXPR_CANONICAL, NULL) != HULL_SEXPR_OK ||
	    !hull_sexpr_first(&doc, &top)) {
		say(why, cap, name, "its manifest is not one");
		goto done;
	}
	/* In the runtime's place, or where it goes, before the schema. */
	if (find(&doc, &top, "runtime", &found)) {
		cut_at = found.offset;
		cut_length = found.extent;
	} else if (find(&doc, &top, "schema", &found)) {
		cut_at = found.offset;
	} else {
		say(why, cap, name, "its manifest is not one");
		goto done;
	}
	put(&out, data, cut_at);
	put(&out, runtime, runtime_length);
	put(&out, data + cut_at + cut_length, length - cut_at - cut_length);
	if (out.failed) {
		say(why, cap, "out of memory", NULL);
		goto done;
	}
	result = store_manifest(store, &out, hex, why, cap);
done:
	flock(store->lock, LOCK_UN);
	free(data);
	free(out.data);
	return result;
}

/* A tree's path as a spec names one, `/boot/`, into `out` as a manifest
 * has it, `boot`. Whether it is one. */
static int tree_path(const char *given, char *out, size_t cap)
{
	size_t length;

	while (*given == '/')
		given++;
	length = strlen(given);
	while (length > 0u && given[length - 1u] == '/')
		length--;
	if (length == 0u || length >= cap)
		return 0;
	memcpy(out, given, length);
	out[length] = '\0';
	return is_relative(out);
}

int hull_store_part(hull_store *store, const char *name, const char *under,
                    const char *const *without, char hex[65], char *why, size_t cap)
{
	char            from[65];
	char            top_dir[PATH_MAX] = "";
	char          (*left)[PATH_MAX] = NULL;   /* what `without` names, and whether it was met */
	int            *met = NULL;
	size_t          left_count = 0u;
	size_t          top_length;
	int             top_met = under[0] == '\0';
	uint8_t        *data = NULL;
	size_t          length;
	hull_sexpr_doc  doc;
	hull_sexpr_form top;
	hull_sexpr_form entries;
	hull_sexpr_form entry;
	hull_sexpr_form value;
	buf             out = { 0 };
	uint8_t        *digests = NULL;
	size_t          digest_count = 0u, digest_room = 0u;
	uint64_t        files = 0u, total = 0u, distinct = 0u;
	int             more;
	int             result = -1;

	while (without != NULL && without[left_count] != NULL)
		left_count++;
	if (under[0] != '\0' && !tree_path(under, top_dir, sizeof top_dir))
		return say(why, cap, under, "not a path beneath the tree's root");
	top_length = strlen(top_dir);
	if (left_count != 0u && ((left = calloc(left_count, sizeof *left)) == NULL ||
	                         (met = calloc(left_count, sizeof *met)) == NULL)) {
		free(left);
		return say(why, cap, "out of memory", NULL);
	}
	for (size_t i = 0u; i < left_count; i++)
		if (!tree_path(without[i], left[i], sizeof left[i])) {
			say(why, cap, without[i], "not a path beneath the tree's root");
			free(left);
			free(met);
			return -1;
		}
	flock(store->lock, LOCK_SH);
	data = name_manifest(store, name, from, why, cap) == 0 ?
	       read_manifest(store, from, &length, why, cap) : NULL;
	if (data == NULL)
		goto done;
	if (!open_entries(&doc, data, length, &entries) || !hull_sexpr_first(&doc, &top) ||
	    !find(&doc, &top, "schema", &value)) {
		say(why, cap, name, "its manifest is not one");
		goto done;
	}
	put(&out, data, entries.offset);
	put_text(&out, "(7:entries");
	more = hull_sexpr_child(&doc, &entries, &entry);
	for (more = more && hull_sexpr_next(&doc, &entry, &entry); more;
	     more = hull_sexpr_next(&doc, &entry, &entry)) {
		char            path[PATH_MAX];
		hull_sexpr_form kind, digest, size;
		int             directory;
		int             skip = 0;

		if (!field(&doc, &entry, "path", &value) || value.content_length >= sizeof path ||
		    !field(&doc, &entry, "kind", &kind)) {
			say(why, cap, name, "an entry of its manifest has no path or no kind");
			goto done;
		}
		memcpy(path, doc.data + value.content, value.content_length);
		path[value.content_length] = '\0';
		directory = hull_sexpr_is(&doc, &kind, "dir");
		for (size_t i = 0u; i < left_count; i++) {
			size_t n = strlen(left[i]);

			if (strcmp(path, left[i]) == 0) {
				met[i] = 1;
				skip |= !directory;
			} else if (strncmp(path, left[i], n) == 0 && path[n] == '/') {
				skip = 1;
			}
		}
		if (top_length != 0u) {
			if (strcmp(path, top_dir) == 0)
				top_met = directory;
			if (strncmp(path, top_dir, top_length) != 0 || path[top_length] != '/')
				continue;
		}
		if (skip)
			continue;
		/* The entry as it is, its path beneath `under` alone, which keeps
		 * their order: every path here loses the same beginning. */
		put(&out, data + entry.offset, value.offset - entry.offset);
		put_atom(&out, path + (top_length != 0u ? top_length + 1u : 0u),
		         strlen(path) - (top_length != 0u ? top_length + 1u : 0u));
		put(&out, data + value.offset + value.extent,
		    entry.offset + entry.extent - value.offset - value.extent);
		files++;
		if (!field(&doc, &entry, "object", &digest) || digest.content_length != 32u)
			continue;
		if (digest_count == digest_room) {
			uint8_t *grown = realloc(digests, 32u * (digest_room = digest_room != 0u ?
			                                         2u * digest_room : 256u));

			if (grown == NULL) {
				say(why, cap, "out of memory", NULL);
				goto done;
			}
			digests = grown;
		}
		memcpy(digests + 32u * digest_count++, doc.data + digest.content, 32u);
		if (field(&doc, &entry, "size", &size))
			total += number(&doc, &size);
	}
	if (!top_met) {
		say(why, cap, under, "no directory of the tree");
		goto done;
	}
	for (size_t i = 0u; i < left_count; i++)
		if (!met[i]) {
			say(why, cap, without[i], "not in the tree");
			goto done;
		}
	if (digest_count > 1u)
		qsort(digests, digest_count, 32u, digest_order);
	for (size_t i = 0u; i < digest_count; i++)
		distinct += i == 0u || memcmp(digests + 32u * i, digests + 32u * (i - 1u), 32u) != 0;
	put_text(&out, ")(6:schema1:1)(5:stats(10:file_count");
	put_number(&out, files);
	put_text(&out, ")(12:object_count");
	put_number(&out, distinct);
	put_text(&out, ")(10:total_size");
	put_number(&out, total);
	put_text(&out, ")))");
	if (out.failed) {
		say(why, cap, "out of memory", NULL);
		goto done;
	}
	result = store_manifest(store, &out, hex, why, cap);
done:
	flock(store->lock, LOCK_UN);
	free(data);
	free(out.data);
	free(digests);
	free(left);
	free(met);
	return result;
}

int hull_store_hold(hull_store *store, char *why, size_t cap)
{
	char path[4200];
	int  fd;

	snprintf(path, sizeof path, "%s/lock", store->root);
	if ((fd = open(path, O_RDWR | O_CLOEXEC)) < 0 || flock(fd, LOCK_SH) != 0) {
		say(why, cap, path, strerror(errno));
		if (fd >= 0)
			close(fd);
		return -1;
	}
	return fd;
}

void hull_store_release(int held)
{
	if (held >= 0)
		close(held);
}

int hull_store_runtime(hull_store *store, const char *name, uint8_t **out, size_t *length,
                       char *why, size_t cap)
{
	char            hex[65];
	uint8_t        *data;
	size_t          size;
	hull_sexpr_doc  doc;
	hull_sexpr_form top;
	hull_sexpr_form runtime;

	*out = NULL;
	*length = 0u;
	flock(store->lock, LOCK_SH);
	data = name_manifest(store, name, hex, why, cap) == 0 ?
	       read_manifest(store, hex, &size, why, cap) : NULL;
	flock(store->lock, LOCK_UN);
	if (data == NULL)
		return -1;
	if (hull_sexpr_open(&doc, data, size, HULL_SEXPR_CANONICAL, NULL) != HULL_SEXPR_OK ||
	    !hull_sexpr_first(&doc, &top)) {
		free(data);
		return say(why, cap, name, "its manifest is not one");
	}
	if (find(&doc, &top, "runtime", &runtime)) {
		if ((*out = malloc(runtime.extent)) == NULL) {
			free(data);
			return say(why, cap, "out of memory", NULL);
		}
		memcpy(*out, data + runtime.offset, runtime.extent);
		*length = runtime.extent;
	}
	free(data);
	return 0;
}

int hull_manifest_print(const uint8_t *data, size_t length, FILE *out)
{
	hull_sexpr_doc  doc;
	hull_sexpr_form top;

	if (hull_sexpr_open(&doc, data, length, HULL_SEXPR_CANONICAL, NULL) != HULL_SEXPR_OK ||
	    !hull_sexpr_first(&doc, &top))
		return -1;
	show_form(out, &doc, &top, 0);
	fputc('\n', out);
	return 0;
}

int hull_store_show(hull_store *store, const char *name, FILE *out, char *why, size_t cap)
{
	char            hex[65];
	uint8_t        *data;
	size_t          length;
	hull_sexpr_doc  doc;
	hull_sexpr_form top;

	flock(store->lock, LOCK_SH);
	data = name_manifest(store, name, hex, why, cap) == 0 ?
	       read_manifest(store, hex, &length, why, cap) : NULL;
	flock(store->lock, LOCK_UN);
	if (data == NULL)
		return -1;
	if (hull_sexpr_open(&doc, data, length, HULL_SEXPR_CANONICAL, NULL) != HULL_SEXPR_OK ||
	    !hull_sexpr_first(&doc, &top)) {
		free(data);
		return say(why, cap, name, "its manifest is not one");
	}
	show_form(out, &doc, &top, 0);
	fputc('\n', out);
	free(data);
	return 0;
}

int hull_store_compile(hull_store *store, const uint8_t *view, size_t length, const char *ref,
                       char hex[65], char *why, size_t cap)
{
	hull_sexpr_doc  doc;
	hull_sexpr_form top;
	hull_sexpr_form head;
	uint8_t        *out;
	uint8_t        *scratch;
	uint32_t        out_cap;
	uint32_t        scratch_cap;
	uint32_t        at = 0u;
	buf             made;
	int             status = -1;

	/* The canonical form is about the readable's size, smaller for octets;
	 * twice it plus a margin is ample, and the writer wants about twice its
	 * result as scratch. */
	out_cap     = (uint32_t)(length * 2u + 256u);
	scratch_cap = (uint32_t)(length * 4u + 512u);
	if (hull_sexpr_open(&doc, view, length, HULL_SEXPR_READABLE, NULL) != HULL_SEXPR_OK ||
	    !hull_sexpr_first(&doc, &top))
		return say(why, cap, "manifest compile", "the view is not a readable s-expression");
	if (top.kind != HULL_SEXPR_LIST || !hull_sexpr_child(&doc, &top, &head) ||
	    !hull_sexpr_is(&doc, &head, "manifest"))
		return say(why, cap, "manifest compile", "the view is not a (manifest ...)");
	out     = malloc(out_cap);
	scratch = malloc(scratch_cap);
	if (out == NULL || scratch == NULL) {
		free(out);
		free(scratch);
		return say(why, cap, "manifest compile", "out of memory");
	}
	if (hull_sexpr_to_canonical(&doc, &top, out, out_cap, &at, scratch, scratch_cap) !=
	    HULL_SEXPR_OK) {
		free(out);
		free(scratch);
		return say(why, cap, "manifest compile", "the view could not be made canonical");
	}
	made.data   = out;
	made.length = at;
	made.cap    = out_cap;
	made.failed = 0;
	flock(store->lock, LOCK_SH);
	if (store_manifest(store, &made, hex, why, cap) == 0 &&
	    (ref == NULL || set_ref(store, ref, hex, why, cap) == 0))
		status = 0;
	flock(store->lock, LOCK_UN);
	free(out);
	free(scratch);
	return status;
}

/* --- a layer ------------------------------------------------------------- */

static unsigned long long id_of(const hull_sexpr_doc *doc, const hull_sexpr_form *owner,
                                const char *key)
{
	hull_sexpr_form value;

	return field(doc, owner, key, &value) ? number(doc, &value) : 0u;
}

/* --- composefs: a manifest as an EROFS image (section 3.2) --------------- */

/*
 * The tree a manifest names as an EROFS image in the composefs form: its
 * directories, symlinks, devices and fifos whole, and each regular file
 * as its size, mode and owner with no data of its own -- a chunk-based
 * inode whose one chunk is a hole -- and overlayfs's metacopy and a
 * redirect to its object, `/ab/abcdef...` beneath objects/sha256. An
 * overlay with that directory as a data-only lower layer, `lowerdir=
 * IMAGE::OBJECTS` with metacopy=on and redirect_dir=on, then serves each
 * file's bytes from the store, every machine of the same image sharing
 * one copy. Written here because no composefs tool is packaged for the
 * hosts hull targets; the layout is the kernel's (fs/erofs/erofs_fs.h).
 * Every inode extended, 64 bytes, its xattrs inline after it; each kept
 * within one block; directories and symlink targets in plain blocks
 * after the inodes. Timestamps are 0, as a manifest has none.
 */
#define EROFS_BLOCK          4096u
#define EROFS_MAGIC          0xE0F5E1E2u
#define EROFS_CHUNKED_FILE   0x00000004u   /* feature_incompat */
#define EROFS_FLAT_PLAIN     0u
#define EROFS_CHUNK_BASED    4u
#define EROFS_NULL_ADDR      0xFFFFFFFFu
#define EROFS_XATTR_USER     1u
#define EROFS_XATTR_TRUSTED  4u
#define EROFS_XATTR_SECURITY 6u

typedef struct erofs_xattr {
	uint8_t        index;
	const uint8_t *name;     /* after its prefix */
	size_t         name_len;
	const uint8_t *value;
	size_t         value_len;
} erofs_xattr;

typedef struct erofs_node {
	const uint8_t *path;     /* in the manifest */
	size_t         path_len;
	const uint8_t *leaf;
	size_t         leaf_len;
	uint32_t       mode;     /* type and permission bits */
	uint32_t       uid;
	uint32_t       gid;
	uint64_t       size;
	uint32_t       rdev;
	char           redirect[72];   /* "/ab/<hex>" for a regular file with bytes */
	uint8_t        metacopy[36];   /* overlayfs's, with the object's fs-verity digest */
	const uint8_t *target;
	size_t         target_len;
	erofs_xattr    xattrs[16];
	unsigned       xattr_count;
	size_t         parent;
	size_t         children;  /* its subdirectories, for nlink */
	size_t         first;     /* a directory's first entry, 0 none: the root is nobody's */
	size_t         next;      /* the next in its directory */
	size_t         entries;   /* how many a directory has */
	uint64_t       record;    /* offset of its inode */
	uint32_t       nid;
	uint32_t       record_size;
	uint32_t       xattr_size;
	uint32_t       block;     /* its data's first block, directories and symlinks */
	uint64_t       data_size;
} erofs_node;

static void le16(uint8_t *at, uint32_t v) { at[0] = (uint8_t)v; at[1] = (uint8_t)(v >> 8); }
static void le32(uint8_t *at, uint32_t v) { le16(at, v); le16(at + 2, v >> 16); }
static void le64(uint8_t *at, uint64_t v) { le32(at, (uint32_t)v); le32(at + 4, (uint32_t)(v >> 32)); }

static int erofs_path_order(const void *a, const void *b)
{
	const erofs_node *x = a;
	const erofs_node *y = b;
	size_t            n = x->path_len < y->path_len ? x->path_len : y->path_len;
	int               c = memcmp(x->path, y->path, n);

	return c != 0 ? c : (x->path_len > y->path_len) - (x->path_len < y->path_len);
}

/* A directory's entry, for its sorted listing. */
typedef struct erofs_dirent {
	const uint8_t *name;
	size_t         name_len;
	size_t         node;
} erofs_dirent;

static int erofs_name_order(const void *a, const void *b)
{
	const erofs_dirent *x = a;
	const erofs_dirent *y = b;
	size_t              n = x->name_len < y->name_len ? x->name_len : y->name_len;
	int                 c = memcmp(x->name, y->name, n);

	return c != 0 ? c : (x->name_len > y->name_len) - (x->name_len < y->name_len);
}

static uint8_t erofs_file_type(uint32_t mode)
{
	switch (mode & S_IFMT) {
	case S_IFREG: return 1u;
	case S_IFDIR: return 2u;
	case S_IFCHR: return 3u;
	case S_IFBLK: return 4u;
	case S_IFIFO: return 5u;
	case S_IFSOCK: return 6u;
	case S_IFLNK: return 7u;
	default: return 0u;
	}
}

/* A directory's listing, ".", ".." and its children, sorted. NULL where
 * memory runs out. */
static erofs_dirent *erofs_listing(const erofs_node *nodes, size_t dir, size_t *n)
{
	erofs_dirent *list = malloc((nodes[dir].entries + 2u) * sizeof *list);
	size_t        k = 0u;

	if (list == NULL)
		return NULL;
	list[k++] = (erofs_dirent){ (const uint8_t *)".", 1u, dir };
	list[k++] = (erofs_dirent){ (const uint8_t *)"..", 2u, nodes[dir].parent };
	for (size_t i = nodes[dir].first; i != 0u; i = nodes[i].next)
		list[k++] = (erofs_dirent){ nodes[i].leaf, nodes[i].leaf_len, i };
	qsort(list, k, sizeof *list, erofs_name_order);
	*n = k;
	return list;
}

/* A directory's data size: its entries packed into blocks, a block
 * started where the next would not fit. */
static uint64_t erofs_dir_size(const erofs_dirent *list, size_t n)
{
	uint64_t whole = 0u;
	size_t   used = 0u;

	for (size_t i = 0u; i < n; i++) {
		size_t cost = 12u + list[i].name_len;

		if (used + cost > EROFS_BLOCK) {
			whole += EROFS_BLOCK;
			used = 0u;
		}
		used += cost;
	}
	return whole + used;
}

/* overlayfs's metacopy value for an object (struct ovl_metacopy): version
 * 0, its length, no flags, SHA-256 (1), then the object's fs-verity digest,
 * the object read whole for it, its bytes checked against its name and its
 * size against the manifest's -- so what the image pins is what the tree
 * holds, and a mount with verity=require refuses any other bytes. 0, or -1
 * with `why`. */
static int object_metacopy(hull_store *store, const char *hex, uint64_t size, uint8_t value[36],
                           char *why, size_t cap)
{
	static uint8_t buffer[1 << 16];
	char           path[4200];
	hull_verity   *v = malloc(sizeof *v);
	hull_sha256    h;
	uint8_t        digest[32];
	char           named[65];
	uint64_t       read_ = 0u;
	ssize_t        got;
	int            fd;

	snprintf(path, sizeof path, "%s/objects/sha256/%.2s/%s", store->root, hex, hex);
	if (v == NULL)
		return say(why, cap, hex, "out of memory");
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0) {
		free(v);
		return say(why, cap, path, strerror(errno));
	}
	hull_sha256_init(&h);
	hull_verity_init(v, size);
	while ((got = read(fd, buffer, sizeof buffer)) != 0) {
		if (got < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		hull_sha256_update(&h, buffer, (size_t)got);
		hull_verity_update(v, buffer, (size_t)got);
		read_ += (uint64_t)got;
	}
	close(fd);
	hull_sha256_final(&h, digest);
	hull_sha256_hex(digest, named);
	if (got < 0 || read_ != size || strcmp(named, hex) != 0 || hull_verity_final(v, value + 4) != 0) {
		free(v);
		return say(why, cap, path, got < 0 ? strerror(errno) : "the object does not hold its bytes");
	}
	free(v);
	value[0] = 0u;
	value[1] = 36u;
	value[2] = 0u;
	value[3] = 1u;
	return 0;
}

int hull_store_composefs(hull_store *store, const char *name, int out, char *why, size_t cap)
{
	char            hex[65];
	uint8_t        *data = NULL;
	size_t          length;
	hull_sexpr_doc  doc;
	hull_sexpr_form entries;
	hull_sexpr_form entry;
	erofs_node     *nodes = NULL;
	size_t          count = 1u;     /* the root, which no entry names */
	size_t          room = 0u;
	uint8_t        *image = NULL;
	uint64_t        at;
	uint32_t        meta_blocks;
	uint32_t        next_block;
	int             more;
	int             result = -1;

	flock(store->lock, LOCK_SH);
	if (name_manifest(store, name, hex, why, cap) != 0 ||
	    (data = read_manifest(store, hex, &length, why, cap)) == NULL)
		goto done;
	if (!open_entries(&doc, data, length, &entries)) {
		say(why, cap, name, "its manifest is not one");
		goto done;
	}
	/* The nodes: the root first, then every entry. */
	more = hull_sexpr_child(&doc, &entries, &entry);
	for (more = more && hull_sexpr_next(&doc, &entry, &entry); more;
	     more = hull_sexpr_next(&doc, &entry, &entry))
		room++;
	if ((nodes = calloc(room + 1u, sizeof *nodes)) == NULL) {
		say(why, cap, name, "out of memory");
		goto done;
	}
	nodes[0].mode = S_IFDIR | 0755u;
	nodes[0].path = (const uint8_t *)"";
	more = hull_sexpr_child(&doc, &entries, &entry);
	for (more = more && hull_sexpr_next(&doc, &entry, &entry); more;
	     more = hull_sexpr_next(&doc, &entry, &entry)) {
		erofs_node     *n = &nodes[count];
		hull_sexpr_form value;
		hull_sexpr_form owner;
		hull_sexpr_form xattrs;
		char            kind[16] = "";
		uint32_t        perm;

		memset(n, 0, sizeof *n);   /* a kind not written leaves its node to the next */

		if (!field(&doc, &entry, "path", &value) || value.content_length == 0u ||
		    memchr(doc.data + value.content, '\0', value.content_length) != NULL) {
			say(why, cap, name, "an entry has no path");
			goto done;
		}
		n->path = doc.data + value.content;
		n->path_len = value.content_length;
		{
			char path[PATH_MAX];

			if (n->path_len < sizeof path) {
				memcpy(path, n->path, n->path_len);
				path[n->path_len] = '\0';
			}
			if (n->path_len >= sizeof path || !is_relative(path)) {
				say(why, cap, name, "an entry's path is not one beneath the tree");
				goto done;
			}
		}
		if (field(&doc, &entry, "kind", &value) && value.content_length < sizeof kind)
			memcpy(kind, doc.data + value.content, value.content_length);
		perm = field(&doc, &entry, "mode", &value) ? (uint32_t)(number(&doc, &value) & 07777u) : 0644u;
		if (find(&doc, &entry, "owner", &owner)) {
			hull_sexpr_form who;

			if (hull_sexpr_child(&doc, &owner, &who) && hull_sexpr_next(&doc, &who, &who) &&
			    who.kind == HULL_SEXPR_LIST) {
				n->uid = (uint32_t)id_of(&doc, &owner, "uid");
				n->gid = (uint32_t)id_of(&doc, &owner, "gid");
			}
		}
		if (strcmp(kind, "dir") == 0) {
			n->mode = S_IFDIR | perm;
		} else if (strcmp(kind, "reg") == 0) {
			n->mode = S_IFREG | perm;
			n->size = field(&doc, &entry, "size", &value) ? number(&doc, &value) : 0u;
			if (n->size > 0u) {
				char object[65];

				if (!field(&doc, &entry, "object", &value) || value.content_length != 32u) {
					say(why, cap, name, "a regular file has no object");
					goto done;
				}
				hex_of(doc.data + value.content, object);
				snprintf(n->redirect, sizeof n->redirect, "/%.2s/%s", object, object);
				if (object_metacopy(store, object, n->size, n->metacopy, why, cap) != 0)
					goto done;
			}
		} else if (strcmp(kind, "symlink") == 0) {
			n->mode = S_IFLNK | 0777u;
			if (field(&doc, &entry, "target", &value)) {
				n->target = doc.data + value.content;
				n->target_len = value.content_length;
			}
		} else if (strcmp(kind, "fifo") == 0) {
			n->mode = S_IFIFO | perm;
		} else if (strcmp(kind, "dev") == 0) {
			hull_sexpr_form dev;
			unsigned        major_ = 0u;
			unsigned        minor_ = 0u;
			int             block_ = 0;

			if (find(&doc, &entry, "dev", &dev)) {
				major_ = (unsigned)id_of(&doc, &dev, "major");
				minor_ = (unsigned)id_of(&doc, &dev, "minor");
				block_ = field(&doc, &dev, "type", &value) && hull_sexpr_is(&doc, &value, "b");
			}
			n->mode = (block_ ? S_IFBLK : S_IFCHR) | perm;
			/* The kernel's new_encode_dev(). */
			n->rdev = (minor_ & 0xffu) | (major_ << 8) | ((minor_ & ~0xffu) << 12);
		} else {
			continue;  /* a kind this version does not write */
		}
		/* Its xattrs, user.* and security.*, as the manifest keeps them. */
		if (find(&doc, &entry, "xattrs", &xattrs)) {
			hull_sexpr_form pair;
			int             more_x = hull_sexpr_child(&doc, &xattrs, &pair);

			for (more_x = more_x && hull_sexpr_next(&doc, &pair, &pair); more_x;
			     more_x = hull_sexpr_next(&doc, &pair, &pair)) {
				hull_sexpr_form key;
				hull_sexpr_form val;
				erofs_xattr    *x = &n->xattrs[n->xattr_count];
				const uint8_t  *k;

				if (!hull_sexpr_child(&doc, &pair, &key) || !hull_sexpr_next(&doc, &key, &val))
					continue;
				k = doc.data + key.content;
				if (key.content_length > 5u && memcmp(k, "user.", 5u) == 0)
					*x = (erofs_xattr){ EROFS_XATTR_USER, k + 5, key.content_length - 5u,
					                    doc.data + val.content, val.content_length };
				else if (key.content_length > 9u && memcmp(k, "security.", 9u) == 0)
					*x = (erofs_xattr){ EROFS_XATTR_SECURITY, k + 9, key.content_length - 9u,
					                    doc.data + val.content, val.content_length };
				else
					continue;
				/* Fourteen beside overlayfs's two, which a block holds. */
				if (n->xattr_count == 14u || x->name_len > 255u || x->value_len > 65535u) {
					fprintf(stderr, "hull: composefs: %.*s: xattr %.*s: more than the image "
					        "holds, left out\n", (int)n->path_len, (const char *)n->path,
					        (int)key.content_length, (const char *)k);
					continue;
				}
				n->xattr_count++;
			}
		}
		count++;
	}
	/* Each node's parent, by its path's directory, which sorts before it
	 * in the manifest's bytewise order. */
	qsort(nodes + 1, count - 1u, sizeof *nodes, erofs_path_order);
	for (size_t i = 1u; i < count; i++) {
		erofs_node    *n = &nodes[i];
		const uint8_t *slash = NULL;

		for (size_t k = n->path_len; k > 0u && slash == NULL; k--)
			if (n->path[k - 1u] == '/')
				slash = n->path + k - 1u;
		n->leaf = slash != NULL ? slash + 1 : n->path;
		n->leaf_len = n->path_len - (size_t)(n->leaf - n->path);
		if (slash == NULL) {
			n->parent = 0u;
		} else {
			erofs_node  key = { 0 };
			erofs_node *found;

			key.path = n->path;
			key.path_len = (size_t)(slash - n->path);
			found = bsearch(&key, nodes + 1, count - 1u, sizeof *nodes, erofs_path_order);
			if (found == NULL || (found->mode & S_IFMT) != S_IFDIR) {
				say(why, cap, name, "an entry's directory is not in the manifest");
				goto done;
			}
			n->parent = (size_t)(found - nodes);
		}
		if (n->leaf_len > NAME_MAX) {
			say(why, cap, name, "an entry's name is longer than a name may be");
			goto done;
		}
		if ((n->mode & S_IFMT) == S_IFDIR)
			nodes[n->parent].children++;
		n->next = nodes[n->parent].first;
		nodes[n->parent].first = i;
		nodes[n->parent].entries++;
		/* overlayfs's own two, in the node itself, where the sort put it. */
		if (n->redirect[0] != '\0') {
			n->xattrs[n->xattr_count++] = (erofs_xattr){ EROFS_XATTR_TRUSTED,
				(const uint8_t *)"overlay.metacopy", 16u, n->metacopy, sizeof n->metacopy };
			n->xattrs[n->xattr_count++] = (erofs_xattr){ EROFS_XATTR_TRUSTED,
				(const uint8_t *)"overlay.redirect", 16u, (const uint8_t *)n->redirect,
				strlen(n->redirect) };
		}
	}
	/* The inodes' places: from block 1, each record its inode, xattrs and
	 * a regular file's one chunk address, in 32-byte units, never across a
	 * block. */
	at = EROFS_BLOCK;
	for (size_t i = 0u; i < count; i++) {
		erofs_node *n = &nodes[i];
		uint32_t    size = 64u;

		if (n->xattr_count > 0u) {
			n->xattr_size = 12u;
			for (unsigned x = 0u; x < n->xattr_count; x++)
				n->xattr_size += (uint32_t)((4u + n->xattrs[x].name_len + n->xattrs[x].value_len + 3u) & ~3u);
		}
		size += n->xattr_size;
		if (n->redirect[0] != '\0')
			size += 4u;
		size = (size + 31u) & ~31u;
		if (size > EROFS_BLOCK) {
			say(why, cap, name, "an entry's xattrs do not fit a block");
			goto done;
		}
		if (at % EROFS_BLOCK + size > EROFS_BLOCK)
			at = (at / EROFS_BLOCK + 1u) * EROFS_BLOCK;
		n->record = at;
		n->record_size = size;
		n->nid = (uint32_t)((at - EROFS_BLOCK) / 32u);
		at += size;
	}
	if (nodes[0].nid != 0u || (at - EROFS_BLOCK) / 32u > UINT32_MAX) {
		say(why, cap, name, "the tree has too many entries for one image");
		goto done;
	}
	meta_blocks = (uint32_t)((at + EROFS_BLOCK - 1u) / EROFS_BLOCK);
	/* The data blocks: each directory's listing, each symlink's target. */
	next_block = meta_blocks;
	for (size_t i = 0u; i < count; i++) {
		erofs_node *n = &nodes[i];

		if ((n->mode & S_IFMT) == S_IFDIR) {
			size_t        k;
			erofs_dirent *list = erofs_listing(nodes, i, &k);

			if (list == NULL) {
				say(why, cap, name, "out of memory");
				goto done;
			}
			n->data_size = erofs_dir_size(list, k);
			free(list);
		} else if ((n->mode & S_IFMT) == S_IFLNK) {
			n->data_size = n->target_len;
		} else {
			continue;
		}
		n->block = next_block;
		next_block += (uint32_t)((n->data_size + EROFS_BLOCK - 1u) / EROFS_BLOCK);
	}
	if ((image = calloc(next_block, EROFS_BLOCK)) == NULL) {
		say(why, cap, name, "out of memory");
		goto done;
	}
	/* The superblock, at 1024. */
	{
		uint8_t *sb = image + 1024;

		le32(sb + 0, EROFS_MAGIC);
		sb[12] = 12u;                         /* blkszbits */
		le16(sb + 14, nodes[0].nid);          /* root_nid */
		le64(sb + 16, count);                 /* inos */
		le32(sb + 36, next_block);            /* blocks */
		le32(sb + 40, 1u);                    /* meta_blkaddr */
		le32(sb + 80, EROFS_CHUNKED_FILE);    /* feature_incompat */
		memcpy(sb + 64, "hull", 4u);          /* volume_name */
	}
	for (size_t i = 0u; i < count; i++) {
		erofs_node *n = &nodes[i];
		uint8_t    *r = image + n->record;
		uint32_t    layout = EROFS_FLAT_PLAIN;
		uint32_t    nlink = (n->mode & S_IFMT) == S_IFDIR ? 2u + (uint32_t)n->children : 1u;

		if (n->redirect[0] != '\0')
			layout = EROFS_CHUNK_BASED;
		le16(r + 0, 1u | (layout << 1));     /* extended */
		le16(r + 2, n->xattr_size > 0u ? 1u + (n->xattr_size - 12u) / 4u : 0u);
		le16(r + 4, n->mode);
		le64(r + 8, (n->mode & S_IFMT) == S_IFREG ? n->size : n->data_size);
		if (layout == EROFS_CHUNK_BASED) {
			unsigned bits = 0u;

			while (bits < 31u && ((uint64_t)EROFS_BLOCK << bits) < n->size)
				bits++;
			le16(r + 16, bits);                /* one chunk covers the file */
		} else if ((n->mode & S_IFMT) == S_IFCHR || (n->mode & S_IFMT) == S_IFBLK) {
			le32(r + 16, n->rdev);
		} else if (n->data_size > 0u) {
			le32(r + 16, n->block);
		}
		le32(r + 20, n->nid);                  /* i_ino */
		le32(r + 24, n->uid);
		le32(r + 28, n->gid);
		le32(r + 44, nlink);
		if (n->xattr_size > 0u) {
			uint8_t *x = r + 64 + 12;          /* after the 12-byte header */

			for (unsigned k = 0u; k < n->xattr_count; k++) {
				const erofs_xattr *e = &n->xattrs[k];

				x[0] = (uint8_t)e->name_len;
				x[1] = e->index;
				le16(x + 2, (uint32_t)e->value_len);
				memcpy(x + 4, e->name, e->name_len);
				memcpy(x + 4 + e->name_len, e->value, e->value_len);
				x += (4u + e->name_len + e->value_len + 3u) & ~3u;
			}
		}
		if (layout == EROFS_CHUNK_BASED)
			le32(r + 64 + n->xattr_size, EROFS_NULL_ADDR);   /* its one chunk, a hole */
		if ((n->mode & S_IFMT) == S_IFLNK && n->target_len > 0u)
			memcpy(image + (uint64_t)n->block * EROFS_BLOCK, n->target, n->target_len);
		if ((n->mode & S_IFMT) == S_IFDIR) {
			size_t        k;
			erofs_dirent *list = erofs_listing(nodes, i, &k);
			uint8_t      *block = image + (uint64_t)n->block * EROFS_BLOCK;
			size_t        first = 0u;

			if (list == NULL) {
				say(why, cap, name, "out of memory");
				goto done;
			}
			/* Block by block: the dirents, then the names after them. */
			while (first < k) {
				size_t last = first;
				size_t used = 0u;
				size_t name_at;

				while (last < k && used + 12u + list[last].name_len <= EROFS_BLOCK)
					used += 12u + list[last++].name_len;
				name_at = (last - first) * 12u;
				for (size_t d = first; d < last; d++) {
					uint8_t *de = block + (d - first) * 12u;

					le64(de, nodes[list[d].node].nid);
					le16(de + 8, (uint32_t)name_at);
					de[10] = erofs_file_type(nodes[list[d].node].mode);
					memcpy(block + name_at, list[d].name, list[d].name_len);
					name_at += list[d].name_len;
				}
				first = last;
				block += EROFS_BLOCK;
			}
			free(list);
		}
	}
	{
		size_t total = (size_t)next_block * EROFS_BLOCK;

		for (size_t done_ = 0u; done_ < total;) {
			ssize_t wrote = write(out, image + done_, total - done_);

			if (wrote < 0 && errno == EINTR)
				continue;
			if (wrote <= 0) {
				say(why, cap, "the image", strerror(errno));
				goto done;
			}
			done_ += (size_t)wrote;
		}
	}
	result = 0;
done:
	flock(store->lock, LOCK_UN);
	free(image);
	free(nodes);
	free(data);
	return result;
}

int hull_store_composefs_objects(hull_store *store, const char *name, const char *dir,
                                 uint64_t *count, uint64_t *bytes, char *why, size_t cap)
{
	char            hex[65];
	uint8_t        *data = NULL;
	size_t          length;
	hull_sexpr_doc  doc;
	hull_sexpr_form entries;
	hull_sexpr_form entry;
	int             more;
	int             result = -1;

	*count = 0u;
	*bytes = 0u;
	if (mkdir(dir, 0755) != 0)
		return say(why, cap, dir, strerror(errno));
	/* Shared, so no gc takes an object between its listing and its link. */
	flock(store->lock, LOCK_SH);
	if (name_manifest(store, name, hex, why, cap) != 0 ||
	    (data = read_manifest(store, hex, &length, why, cap)) == NULL)
		goto done;
	if (!open_entries(&doc, data, length, &entries)) {
		say(why, cap, name, "its manifest is not one");
		goto done;
	}
	more = hull_sexpr_child(&doc, &entries, &entry);
	for (more = more && hull_sexpr_next(&doc, &entry, &entry); more;
	     more = hull_sexpr_next(&doc, &entry, &entry)) {
		hull_sexpr_form value;
		char            object[65];
		char            from[4200];
		char            to[4200];
		uint64_t        size;

		if (!field(&doc, &entry, "kind", &value) || !hull_sexpr_is(&doc, &value, "reg") ||
		    (size = field(&doc, &entry, "size", &value) ? number(&doc, &value) : 0u) == 0u)
			continue;
		if (!field(&doc, &entry, "object", &value) || value.content_length != 32u) {
			say(why, cap, name, "a regular file has no object");
			goto done;
		}
		hex_of(doc.data + value.content, object);
		snprintf(from, sizeof from, "%s/objects/sha256/%.2s/%s", store->root, object, object);
		snprintf(to, sizeof to, "%s/%.2s", dir, object);
		if (mkdir(to, 0755) != 0 && errno != EEXIST) {
			say(why, cap, to, strerror(errno));
			goto done;
		}
		snprintf(to, sizeof to, "%s/%.2s/%s", dir, object, object);
		if (link(from, to) != 0) {
			if (errno == EEXIST)
				continue;   /* two files of one content */
			say(why, cap, from, strerror(errno));
			goto done;
		}
		(*count)++;
		*bytes += size;
	}
	result = 0;
done:
	flock(store->lock, LOCK_UN);
	free(data);
	if (result != 0) {
		char        parent[4200];
		const char *slash = strrchr(dir, '/');
		int         fd;

		snprintf(parent, sizeof parent, "%.*s", slash != NULL ? (int)(slash - dir) : 1,
		         slash != NULL ? dir : ".");
		if ((fd = open(slash == dir ? "/" : parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) >= 0) {
			hull_store_remove_tree(fd, slash != NULL ? slash + 1 : dir);
			close(fd);
		}
	}
	return result;
}

int hull_store_composefs_image(hull_store *store, const char *name, int create, char *path,
                               size_t path_cap, char *why, size_t cap)
{
	char hex[65];
	char dir[4200];
	char temporary[4300];
	int  held;
	int  fd;
	int  result = -1;

	flock(store->lock, LOCK_SH);
	if (name_manifest(store, name, hex, why, cap) != 0) {
		flock(store->lock, LOCK_UN);
		return -1;
	}
	flock(store->lock, LOCK_UN);
	snprintf(dir, sizeof dir, "%s/mounts", store->root);
	/* Format 2, whose metacopy carries the fs-verity digest: an image of
	 * the first, written before 2026-11-03 without one, is not taken for
	 * it, and gc sweeps it as it sweeps any image of mounts/. */
	if (snprintf(path, path_cap, "%s/%s.2.erofs", dir, hex) >= (int)path_cap)
		return say(why, cap, name, "the store's path is too long");
	if (!create || access(path, R_OK) == 0)
		return 0;
	if (mkdir(dir, 0755) != 0 && errno != EEXIST)
		return say(why, cap, dir, strerror(errno));
	/* Made in tmp/ and renamed in, so it is whole or absent; another run
	 * making it meanwhile makes the same bytes. The lock is held until it
	 * is in its place, tmp/ being gc's to empty. */
	if ((held = hull_store_hold(store, why, cap)) < 0)
		return -1;
	snprintf(temporary, sizeof temporary, "%s/tmp/image-XXXXXX", store->root);
	if ((fd = mkostemp(temporary, O_CLOEXEC)) < 0) {
		say(why, cap, temporary, strerror(errno));
		close(held);
		return -1;
	}
	why[0] = '\0';
	if (hull_store_composefs(store, name, fd, why, cap) == 0 && fchmod(fd, 0644) == 0 &&
	    fdatasync(fd) == 0 && rename(temporary, path) == 0)
		result = 0;
	else if (why[0] == '\0')
		say(why, cap, path, strerror(errno));
	close(fd);
	if (result != 0)
		unlink(temporary);
	close(held);
	return result;
}

int hull_store_layer(hull_store *store, const char *name,
                     int (*sink)(void *context, const uint8_t *data, size_t n), void *context,
                     char arch[64], char *why, size_t cap)
{
	static uint8_t  chunk[1 << 16];
	char            hex[65];
	uint8_t        *data;
	size_t          length;
	hull_sexpr_doc  doc;
	hull_sexpr_form top;
	hull_sexpr_form entries;
	hull_sexpr_form entry;
	hull_sexpr_form value;
	int             more;
	int             result = -1;

	flock(store->lock, LOCK_SH);
	if (name_manifest(store, name, hex, why, cap) != 0 ||
	    (data = read_manifest(store, hex, &length, why, cap)) == NULL) {
		flock(store->lock, LOCK_UN);
		return -1;
	}
	if (!open_entries(&doc, data, length, &entries) || !hull_sexpr_first(&doc, &top)) {
		say(why, cap, name, "its manifest is not one");
		goto done;
	}
	arch[0] = '\0';
	if (field(&doc, &top, "arch", &value) && value.content_length < 64u) {
		memcpy(arch, doc.data + value.content, value.content_length);
		arch[value.content_length] = '\0';
	}
	more = hull_sexpr_child(&doc, &entries, &entry);
	for (more = more && hull_sexpr_next(&doc, &entry, &entry); more;
	     more = hull_sexpr_next(&doc, &entry, &entry)) {
		hull_tar_entry  e = { 0 };
		hull_sexpr_form owner;
		hull_sexpr_form xattrs;
		char            path[PATH_MAX + 2];
		char            kind[16] = "";
		char            target[PATH_MAX];
		const char     *names[64];
		const uint8_t  *values[64];
		size_t          lengths[64];
		char            name_text[64][256];
		size_t          count = 0u;

		if (!field(&doc, &entry, "path", &value) || value.content_length >= PATH_MAX)
			goto bad;
		memcpy(path, doc.data + value.content, value.content_length);
		path[value.content_length] = '\0';
		if (!field(&doc, &entry, "kind", &value) || value.content_length >= sizeof kind)
			goto bad;
		memcpy(kind, doc.data + value.content, value.content_length);
		e.mode = field(&doc, &entry, "mode", &value) ? (unsigned)(number(&doc, &value) & 07777) : 0644u;
		if (find(&doc, &entry, "owner", &owner)) {
			hull_sexpr_form head;
			hull_sexpr_form class;

			hull_sexpr_child(&doc, &owner, &head);
			hull_sexpr_next(&doc, &head, &class);
			/* The record itself, (owner (gid N) (uid N)), holds the ids:
			 * read from its first sibling, every id was 0, root's. */
			if (class.kind == HULL_SEXPR_LIST) {
				e.uid = id_of(&doc, &owner, "uid");
				e.gid = id_of(&doc, &owner, "gid");
			} else if (!hull_sexpr_is(&doc, &class, "root")) {
				say(why, cap, path, "an owner of class user, which has no number in an image");
				goto done;
			}
		}
		if (find(&doc, &entry, "xattrs", &xattrs)) {
			hull_sexpr_form pair;
			int             go;

			hull_sexpr_child(&doc, &xattrs, &pair);
			for (go = hull_sexpr_next(&doc, &pair, &pair); go;
			     go = hull_sexpr_next(&doc, &pair, &pair)) {
				hull_sexpr_form key;
				hull_sexpr_form bytes;

				if (count == 64u) {
					say(why, cap, path, "more than 64 xattrs, which a layer is not written with here");
					goto done;
				}

				if (!hull_sexpr_child(&doc, &pair, &key) || !hull_sexpr_next(&doc, &key, &bytes) ||
				    key.content_length >= sizeof name_text[0])
					goto bad;
				memcpy(name_text[count], doc.data + key.content, key.content_length);
				name_text[count][key.content_length] = '\0';
				names[count] = name_text[count];
				values[count] = doc.data + bytes.content;
				lengths[count++] = bytes.content_length;
			}
			e.xattr_names = names;
			e.xattr_values = values;
			e.xattr_lengths = lengths;
			e.xattr_count = count;
		}
		e.name = path;
		if (strcmp(kind, "dir") == 0) {
			strcat(path, "/");
			e.type = '5';
		} else if (strcmp(kind, "symlink") == 0) {
			if (!field(&doc, &entry, "target", &value) || value.content_length >= sizeof target)
				goto bad;
			memcpy(target, doc.data + value.content, value.content_length);
			target[value.content_length] = '\0';
			e.type = '2';
			e.link = target;
		} else if (strcmp(kind, "fifo") == 0) {
			e.type = '6';
		} else if (strcmp(kind, "dev") == 0) {
			hull_sexpr_form dev;

			if (!find(&doc, &entry, "dev", &dev))
				goto bad;
			e.major = (unsigned)id_of(&doc, &dev, "major");
			e.minor = (unsigned)id_of(&doc, &dev, "minor");
			e.type = field(&doc, &dev, "type", &value) && hull_sexpr_is(&doc, &value, "b") ? '4' : '3';
		} else if (strcmp(kind, "reg") == 0) {
			char        object[4300];
			char        found_hex[65];
			uint8_t     found[32];
			hull_sha256 h;
			struct stat st;
			ssize_t     n;
			int         in;

			if (!field(&doc, &entry, "object", &value) || value.content_length != 32u)
				goto bad;
			hex_of(doc.data + value.content, found_hex);
			snprintf(object, sizeof object, "%s/objects/sha256/%.2s/%s", store->root, found_hex,
			         found_hex);
			if ((in = open(object, O_RDONLY | O_CLOEXEC)) < 0 || fstat(in, &st) != 0) {
				say(why, cap, object, strerror(errno));
				if (in >= 0)
					close(in);
				goto done;
			}
			e.type = '0';
			e.size = (unsigned long long)st.st_size;
			if (hull_tar_header(sink, context, &e, why, cap) != 0) {
				close(in);
				goto done;
			}
			hull_sha256_init(&h);
			while ((n = read(in, chunk, sizeof chunk)) > 0) {
				hull_sha256_update(&h, chunk, (size_t)n);
				if (sink(context, chunk, (size_t)n) != 0) {
					n = -1;
					break;
				}
			}
			close(in);
			hull_sha256_final(&h, found);
			if (n < 0) {
				say(why, cap, path, "it could not be read, or was refused");
				goto done;
			}
			if (memcmp(found, doc.data + value.content, 32u) != 0) {
				say(why, cap, object, "its content is not the object its name says");
				goto done;
			}
			if (hull_tar_pad(sink, context, e.size, why, cap) != 0)
				goto done;
			continue;
		} else {
			say(why, cap, path, "a kind an image's layer is not written with here");
			goto done;
		}
		if (hull_tar_header(sink, context, &e, why, cap) != 0)
			goto done;
	}
	result = hull_tar_end(sink, context, why, cap);
	goto done;
bad:
	say(why, cap, name, "its manifest has an entry that is not one");
done:
	flock(store->lock, LOCK_UN);
	free(data);
	return result;
}

/* --- refs and gc ------------------------------------------------------- */

typedef struct found_ref {
	char ref[300];
	char manifest[65];
} found_ref;

typedef struct ref_list {
	found_ref *items;
	size_t     count;
} ref_list;

/* Every ref under `prefix` that names a manifest, into `list`. 0, or -1
 * with `why` where one could not be read: what a gc takes for no ref's is
 * gone. */
static int find_refs(hull_store *store, const char *prefix, ref_list *list, char *why, size_t cap)
{
	char           path[4500];
	DIR           *dir;
	struct dirent *entry;
	int            result = 0;

	snprintf(path, sizeof path, "%s/refs%s%s", store->root, prefix[0] != '\0' ? "/" : "", prefix);
	if ((dir = opendir(path)) == NULL)
		return errno == ENOENT ? 0 : say(why, cap, path, strerror(errno));
	while (result == 0) {
		char        ref[300];
		struct stat st;
		char        hex[65];
		char        ignored[64];

		errno = 0;
		if ((entry = readdir(dir)) == NULL) {
			if (errno != 0)
				result = say(why, cap, path, strerror(errno));
			break;
		}
		/* Whatever is_ref() lets a ref be called is one: gc takes what a
		 * ref left out here reaches. */
		if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
			continue;
		snprintf(ref, sizeof ref, "%s%s%s", prefix, prefix[0] != '\0' ? "/" : "", entry->d_name);
		if (fstatat(dirfd(dir), entry->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
			if (errno != ENOENT)
				result = say(why, cap, ref, strerror(errno));
		} else if (S_ISDIR(st.st_mode)) {
			result = find_refs(store, ref, list, why, cap);
		} else if (S_ISLNK(st.st_mode) &&
		           ref_manifest(store, ref, hex, ignored, sizeof ignored) == 0) {
			found_ref *grown = realloc(list->items, (list->count + 1u) * sizeof *grown);

			if (grown == NULL) {
				result = say(why, cap, ref, "out of memory");
				break;
			}
			list->items = grown;
			snprintf(list->items[list->count].ref, sizeof list->items[0].ref, "%s", ref);
			snprintf(list->items[list->count].manifest, 65, "%s", hex);
			list->count++;
		}
	}
	closedir(dir);
	return result;
}

static int ref_order(const void *a, const void *b)
{
	return strcmp(((const found_ref *)a)->ref, ((const found_ref *)b)->ref);
}

int hull_store_list(hull_store *store, void (*each)(void *context, const char *ref,
                                                    const char *manifest),
                    void *context, char *why, size_t cap)
{
	ref_list list = { 0 };

	if (find_refs(store, "", &list, why, cap) != 0) {
		free(list.items);
		return -1;
	}
	if (list.count > 1u)
		qsort(list.items, list.count, sizeof list.items[0], ref_order);
	for (size_t i = 0u; i < list.count; i++)
		each(context, list.items[i].ref, list.items[i].manifest);
	free(list.items);
	return 0;
}

/* A sorted set of digests, as hex. */
typedef struct hex_set {
	char  (*items)[65];
	size_t count;
	size_t cap;
} hex_set;

static int set_add(hex_set *set, const char *hex)
{
	if (set->count == set->cap) {
		size_t cap = set->cap != 0u ? 2u * set->cap : 1024u;
		char (*grown)[65] = realloc(set->items, cap * sizeof *grown);

		if (grown == NULL)
			return -1;
		set->items = grown;
		set->cap   = cap;
	}
	snprintf(set->items[set->count++], 65, "%s", hex);
	return 0;
}

static int hex_order(const void *a, const void *b)
{
	return strcmp(a, b);
}

static int set_has(const hex_set *set, const char *hex)
{
	return set->count != 0u &&
	       bsearch(hex, set->items, set->count, sizeof set->items[0], hex_order) != NULL;
}

/* The checkout `hex` in the open directory `dir` removed: into tmp/ first
 * and there taken apart, since one that is there is taken for the whole
 * tree, and a gc may end half way. 0, or -1. */
static int take_checkout(hull_store *store, int dir, const char *hex)
{
	char path[4400];

	snprintf(path, sizeof path, "%s/tmp/gc-%.64s", store->root, hex);
	hull_store_remove_tree(AT_FDCWD, path);
	/* A directory its owner may not write does not change its parent. */
	if (renameat(dir, hex, AT_FDCWD, path) != 0 &&
	    (errno != EACCES || fchmodat(dir, hex, 0700, 0) != 0 ||
	     renameat(dir, hex, AT_FDCWD, path) != 0))
		return -1;
	return hull_store_remove_tree(AT_FDCWD, path);
}

int hull_store_gc(hull_store *store, uint64_t *manifests, uint64_t *objects,
                  uint64_t *checkouts, char *why, size_t cap)
{
	ref_list       list = { 0 };
	hex_set        kept_manifests = { 0 };
	hex_set        kept_objects = { 0 };
	char           path[4400];
	DIR           *dir;
	struct dirent *entry;
	int            result = -1;

	*manifests = *objects = *checkouts = 0u;
	if (flock(store->lock, LOCK_EX) != 0)
		return say(why, cap, "the store's lock", strerror(errno));
	/* A ref that cannot be read is no ref that is gone: nothing is taken
	 * then, since what it reaches would be. */
	if (find_refs(store, "", &list, why, cap) != 0)
		goto done;
	for (size_t i = 0u; i < list.count; i++) {
		uint8_t        *data;
		size_t          length;
		hull_sexpr_doc  doc;
		hull_sexpr_form entries;
		hull_sexpr_form item;
		int             more;

		if (set_add(&kept_manifests, list.items[i].manifest) != 0)
			goto done;
		/* A ref whose manifest is unreadable keeps nothing it cannot
		 * name; gc refuses to go on, rather than take its objects. */
		if ((data = read_manifest(store, list.items[i].manifest, &length, why, cap)) == NULL)
			goto done;
		if (!open_entries(&doc, data, length, &entries)) {
			free(data);
			say(why, cap, list.items[i].ref, "its manifest is not one");
			goto done;
		}
		more = hull_sexpr_child(&doc, &entries, &item);
		for (more = more && hull_sexpr_next(&doc, &item, &item); more;
		     more = hull_sexpr_next(&doc, &item, &item)) {
			hull_sexpr_form value;
			char            hex[65];

			if (field(&doc, &item, "object", &value) && value.content_length == 32u) {
				hex_of(doc.data + value.content, hex);
				if (set_add(&kept_objects, hex) != 0) {
					free(data);
					goto done;
				}
			}
		}
		free(data);
	}
	/* Only with two or more: an empty list's items are NULL, which qsort
	 * may not be given. */
	if (kept_manifests.count > 1u)
		qsort(kept_manifests.items, kept_manifests.count, sizeof kept_manifests.items[0],
		      hex_order);
	if (kept_objects.count > 1u)
		qsort(kept_objects.items, kept_objects.count, sizeof kept_objects.items[0], hex_order);
	snprintf(path, sizeof path, "%s/manifests/sha256", store->root);
	if ((dir = opendir(path)) != NULL) {
		while ((entry = readdir(dir)) != NULL)
			if (strlen(entry->d_name) == 64u && !set_has(&kept_manifests, entry->d_name) &&
			    unlinkat(dirfd(dir), entry->d_name, 0) == 0)
				(*manifests)++;
		closedir(dir);
	}
	for (unsigned top = 0u; top < 256u; top++) {
		char sub[4500];

		snprintf(sub, sizeof sub, "%s/objects/sha256/%02x", store->root, top);
		if ((dir = opendir(sub)) == NULL)
			continue;
		while ((entry = readdir(dir)) != NULL)
			if (strlen(entry->d_name) == 64u && !set_has(&kept_objects, entry->d_name) &&
			    unlinkat(dirfd(dir), entry->d_name, 0) == 0)
				(*objects)++;
		closedir(dir);
		rmdir(sub);
	}
	/* A checkout of a manifest no ref reaches. One a machine still runs
	 * on goes too: the store does not know its machines. */
	snprintf(path, sizeof path, "%s/checkouts/sha256", store->root);
	if ((dir = opendir(path)) != NULL) {
		while ((entry = readdir(dir)) != NULL)
			if (strlen(entry->d_name) == 64u && !set_has(&kept_manifests, entry->d_name) &&
			    take_checkout(store, dirfd(dir), entry->d_name) == 0)
				(*checkouts)++;
		closedir(dir);
	}
	/* A composefs image (section 3.2) of a manifest no ref reaches, and
	 * anything else made from one there, `HEX.` and a suffix -- its objects
	 * disk, an image of an older format -- by the same rule as a
	 * checkout's: a machine still running on it reads its objects, which
	 * this gc has taken already if no ref reaches them. Disposable, made
	 * again from the manifest; not counted, gc's report being of the
	 * store's own. */
	snprintf(path, sizeof path, "%s/mounts", store->root);
	if ((dir = opendir(path)) != NULL) {
		while ((entry = readdir(dir)) != NULL) {
			char hex[65];

			/* One half made by a hull before 0.90-072, which made it here. */
			if (entry->d_name[0] == '.' && strlen(entry->d_name) == 72u) {
				unlinkat(dirfd(dir), entry->d_name, 0);
				continue;
			}
			if (strlen(entry->d_name) < 66u || entry->d_name[64] != '.' ||
			    strspn(entry->d_name, "0123456789abcdef") != 64u)
				continue;
			memcpy(hex, entry->d_name, 64u);
			hex[64] = '\0';
			if (!set_has(&kept_manifests, hex))
				unlinkat(dirfd(dir), entry->d_name, 0);
		}
		closedir(dir);
	}
	/* What a commit or a checkout that went left in tmp/: none is under
	 * way, the lock being this one's alone. */
	snprintf(path, sizeof path, "%s/tmp", store->root);
	if ((dir = opendir(path)) != NULL) {
		while ((entry = readdir(dir)) != NULL)
			if (entry->d_name[0] != '.')
				hull_store_remove_tree(dirfd(dir), entry->d_name);
		closedir(dir);
	}
	result = 0;
done:
	flock(store->lock, LOCK_UN);
	free(list.items);
	free(kept_manifests.items);
	free(kept_objects.items);
	return result;
}

/* --- owners ------------------------------------------------------------------ */

int hull_store_given(hull_store *store, const char *name, hull_owner **out, size_t *count,
                     char *why, size_t cap)
{
	char            hex[65];
	uint8_t        *data;
	size_t          length;
	size_t          room = 0u;
	hull_sexpr_doc  doc;
	hull_sexpr_form entries;
	hull_sexpr_form entry;
	hull_sexpr_form value;
	int             more;
	int             result = -1;

	*out = NULL;
	*count = 0u;
	flock(store->lock, LOCK_SH);
	if (name_manifest(store, name, hex, why, cap) != 0 ||
	    (data = read_manifest(store, hex, &length, why, cap)) == NULL) {
		flock(store->lock, LOCK_UN);
		return -1;
	}
	if (!open_entries(&doc, data, length, &entries)) {
		say(why, cap, name, "its manifest is not one");
		goto done;
	}
	more = hull_sexpr_child(&doc, &entries, &entry);
	for (more = more && hull_sexpr_next(&doc, &entry, &entry); more;
	     more = hull_sexpr_next(&doc, &entry, &entry)) {
		hull_sexpr_form owner;
		hull_sexpr_form head;
		hull_sexpr_form class;
		hull_sexpr_form bytes = { 0 };
		hull_sexpr_form pair;
		hull_owner     *row;
		int             ids = 0;

		/* An owner only where it is ids: (owner root) is what the user's
		 * own files are in a machine already. */
		if (find(&doc, &entry, "owner", &owner)) {
			hull_sexpr_child(&doc, &owner, &head);
			ids = hull_sexpr_next(&doc, &head, &class) && class.kind == HULL_SEXPR_LIST;
		}
		if (field(&doc, &entry, "xattrs", &pair)) {
			int go;

			for (go = 1; go; go = hull_sexpr_next(&doc, &pair, &pair)) {
				hull_sexpr_form key;
				hull_sexpr_form held;

				if (pair.kind == HULL_SEXPR_LIST && hull_sexpr_child(&doc, &pair, &key) &&
				    hull_sexpr_is(&doc, &key, "security.capability") &&
				    hull_sexpr_next(&doc, &key, &held))
					bytes = held;
			}
		}
		if (!ids && bytes.extent == 0u)
			continue;
		if (!field(&doc, &entry, "path", &value)) {
			say(why, cap, name, "an entry of its manifest has no path");
			goto done;
		}
		if (*count == room) {
			hull_owner *grown = realloc(*out, (room = room != 0u ? 2u * room : 64u) * sizeof *grown);

			if (grown == NULL)
				goto memory;
			*out = grown;
		}
		row = &(*out)[*count];
		memset(row, 0, sizeof *row);
		if ((row->path = strndup((const char *)doc.data + value.content,
		                         value.content_length)) == NULL)
			goto memory;
		(*count)++;
		/* The record itself, (owner (gid N) (uid N)), holds the ids. */
		if (ids) {
			row->uid = id_of(&doc, &owner, "uid");
			row->gid = id_of(&doc, &owner, "gid");
		}
		if (bytes.extent != 0u) {
			if ((row->capability = malloc(bytes.content_length + 1u)) == NULL)
				goto memory;
			memcpy(row->capability, doc.data + bytes.content, bytes.content_length);
			row->capability_length = bytes.content_length;
		}
		if (field(&doc, &entry, "object", &value) && value.content_length == 32u) {
			memcpy(row->object, doc.data + value.content, 32u);
			row->has_object = 1;
		}
	}
	result = 0;
	goto done;
memory:
	say(why, cap, "out of memory", NULL);
done:
	flock(store->lock, LOCK_UN);
	free(data);
	if (result != 0) {
		hull_owners_free(*out, *count);
		*out = NULL;
		*count = 0u;
	}
	return result;
}

int hull_owners_write(int fd, const hull_owner *owners, size_t count)
{
	buf    list = { 0 };
	size_t at = 0u;

	for (size_t i = 0u; i < count; i++) {
		char number[48];

		snprintf(number, sizeof number, "%llu%s", owners[i].uid,
		         owners[i].capability != NULL ? "," : "");
		put_text(&list, number);
		for (size_t k = 0u; owners[i].capability != NULL && k < owners[i].capability_length; k++) {
			snprintf(number, sizeof number, "%02x", owners[i].capability[k]);
			put_text(&list, number);
		}
		put(&list, "", 1u);
		snprintf(number, sizeof number, "%llu", owners[i].gid);
		put(&list, number, strlen(number) + 1u);
		put(&list, owners[i].path, strlen(owners[i].path) + 1u);
	}
	if (list.failed)
		errno = ENOMEM;
	while (!list.failed && at < list.length) {
		ssize_t n = write(fd, list.data + at, list.length - at);

		if (n <= 0)
			break;
		at += (size_t)n;
	}
	free(list.data);
	return !list.failed && at == list.length ? 0 : -1;
}

int hull_store_owners(hull_store *store, const char *name, int fd, uint64_t *count, char *why,
                      size_t cap)
{
	hull_owner *owners;
	size_t      found;
	int         result;

	*count = 0u;
	if (hull_store_given(store, name, &owners, &found, why, cap) != 0)
		return -1;
	*count = found;
	if ((result = hull_owners_write(fd, owners, found)) != 0)
		say(why, cap, "the owners' list", strerror(errno));
	hull_owners_free(owners, found);
	return result;
}

int hull_store_arch(hull_store *store, const char *name, char arch[64], char *why, size_t cap)
{
	char            hex[65];
	uint8_t        *data;
	size_t          size;
	hull_sexpr_doc  doc;
	hull_sexpr_form top;

	flock(store->lock, LOCK_SH);
	data = name_manifest(store, name, hex, why, cap) == 0 ?
	       read_manifest(store, hex, &size, why, cap) : NULL;
	flock(store->lock, LOCK_UN);
	if (data == NULL)
		return -1;
	if (hull_sexpr_open(&doc, data, size, HULL_SEXPR_CANONICAL, NULL) != HULL_SEXPR_OK ||
	    !hull_sexpr_first(&doc, &top)) {
		free(data);
		return say(why, cap, name, "its manifest is not one");
	}
	field_text(&doc, &top, "arch", arch, 64u);
	free(data);
	return 0;
}
