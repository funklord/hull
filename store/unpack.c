/*
 * unpack.c -- OCI layers applied into a tree, as `hull pull` builds one to
 * commit (section 3.5). Each layer is a tar, read through zlib, which
 * passes one that is not compressed through as it is. See store.h.
 *
 * Every parent is opened with openat2() and RESOLVE_IN_ROOT, so that a
 * symlink a layer made, `/lib` to `usr/lib` say, is followed as the tree's
 * own and an absolute or `..` one cannot leave it; the entry itself is
 * made with the *at calls, following nothing.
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
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <unistd.h>
#include <zlib.h>
#include <zstd.h>

#include "store.h"

#define BLOCK   512u
#define MAX_PAX (1u << 20)

typedef struct dir_mode {
	char  *path;
	mode_t mode;
} dir_mode;

/* Paths found by their text, each with a number, its place in an array: a
 * layer may hold a hundred thousand, and one looked for by walking them
 * all is a walk for each. The text is the caller's, and outlives this. */
typedef struct path_slot {
	const char *path;   /* NULL for an empty slot */
	size_t      at;
} path_slot;

typedef struct path_index {
	path_slot *slots;
	size_t     cap;     /* a power of two, or 0 */
	size_t     count;
} path_index;

static path_slot *slot_of(const path_index *x, const char *path, size_t length)
{
	uint64_t h = 1469598103934665603ull;

	for (size_t i = 0u; i < length; i++)
		h = (h ^ (uint8_t)path[i]) * 1099511628211ull;
	for (size_t i = (size_t)(h ^ h >> 32) & (x->cap - 1u);; i = (i + 1u) & (x->cap - 1u)) {
		path_slot *s = &x->slots[i];

		if (s->path == NULL || (strncmp(s->path, path, length) == 0 && s->path[length] == '\0'))
			return s;
	}
}

/* The slot of the first `length` bytes of `path`, or NULL. */
static path_slot *index_find(const path_index *x, const char *path, size_t length)
{
	path_slot *s = x->cap != 0u ? slot_of(x, path, length) : NULL;

	return s != NULL && s->path != NULL ? s : NULL;
}

/* `path`, not there yet, put in as `at`. 0, or -1 out of memory. */
static int index_put(path_index *x, const char *path, size_t at)
{
	if (2u * (x->count + 1u) > x->cap) {
		path_index grown = { .cap = x->cap != 0u ? 2u * x->cap : 1024u, .count = x->count };

		if ((grown.slots = calloc(grown.cap, sizeof *grown.slots)) == NULL)
			return -1;
		for (size_t i = 0u; i < x->cap; i++)
			if (x->slots[i].path != NULL)
				*slot_of(&grown, x->slots[i].path, strlen(x->slots[i].path)) = x->slots[i];
		free(x->slots);
		*x = grown;
	}
	*slot_of(x, path, strlen(path)) = (path_slot){ path, at };
	x->count++;
	return 0;
}

static void index_clear(path_index *x)
{
	free(x->slots);
	*x = (path_index){ 0 };
}

struct hull_unpack {
	int       root;
	char     *top;        /* the root's own path, as /proc says it, or NULL */
	dir_mode *dirs;
	size_t    dir_count;
	size_t    dir_cap;
	path_index dir_index;
	char    **made;       /* paths this layer made, and each directory above one, */
	size_t    made_count; /* for an opaque whiteout */
	size_t    made_cap;
	path_index made_index;
	hull_owner *owners;   /* each path's owner, by the last layer to make it; root's */
	size_t      owner_count;  /* with no capabilities a row given back to root */
	size_t      owner_cap;
	path_index  owner_index;
	dir_mode   *shut;     /* files whose own mode does not let their owner read them */
	size_t      shut_count;
	size_t      shut_cap;
	path_index  shut_index;
};

static hull_owner *owner_row(hull_unpack *u, const char *path)
{
	const path_slot *s = index_find(&u->owner_index, path, strlen(path));

	return s != NULL ? &u->owners[s->at] : NULL;
}

/* `path`'s owner and capabilities, NULL for none, by the layer that made it
 * last: root's with none makes no row. A path a whiteout took keeps its
 * row, which no tree's path then matches. 0, or -1 out of memory. */
static int owner_set(hull_unpack *u, const char *path, unsigned long long uid,
                     unsigned long long gid, const uint8_t *capability, size_t length)
{
	hull_owner *row = owner_row(u, path);
	uint8_t    *held = NULL;

	if (capability != NULL) {
		if ((held = malloc(length + 1u)) == NULL)
			return -1;
		memcpy(held, capability, length);
	}
	if (uid == 0u && gid == 0u && held == NULL && row == NULL)
		return 0;
	if (row == NULL) {
		if (u->owner_count == u->owner_cap) {
			size_t      cap = u->owner_cap != 0u ? 2u * u->owner_cap : 64u;
			hull_owner *grown = realloc(u->owners, cap * sizeof *grown);

			if (grown == NULL) {
				free(held);
				return -1;
			}
			u->owners = grown;
			u->owner_cap = cap;
		}
		row = &u->owners[u->owner_count];
		memset(row, 0, sizeof *row);
		if ((row->path = strdup(path)) == NULL ||
		    index_put(&u->owner_index, row->path, u->owner_count) != 0) {
			free(row->path);
			free(held);
			return -1;
		}
		u->owner_count++;
	}
	row->uid = uid;
	row->gid = gid;
	free(row->capability);
	row->capability = held;
	row->capability_length = held != NULL ? length : 0u;
	return 0;
}

static int owner_order(const void *a, const void *b)
{
	return strcmp(((const hull_owner *)a)->path, ((const hull_owner *)b)->path);
}

void hull_unpack_owners(hull_unpack *u, hull_owner **owners, size_t *count)
{
	*owners = NULL;
	*count = 0u;
	if (u == NULL)
		return;
	index_clear(&u->owner_index);
	/* Those a later layer gave back to root, taken out. */
	for (size_t i = 0u, all = u->owner_count; i < all; i++) {
		if (i == 0u)
			u->owner_count = 0u;
		if (u->owners[i].uid == 0u && u->owners[i].gid == 0u && u->owners[i].capability == NULL)
			free(u->owners[i].path);
		else
			u->owners[u->owner_count++] = u->owners[i];
	}
	if (u->owner_count > 1u)   /* none, the usual image, is no array at all */
		qsort(u->owners, u->owner_count, sizeof u->owners[0], owner_order);
	*owners = u->owners;
	*count = u->owner_count;
	u->owners = NULL;
	u->owner_count = u->owner_cap = 0u;
}

void hull_owners_free(hull_owner *owners, size_t count)
{
	for (size_t i = 0u; i < count; i++) {
		free(owners[i].path);
		free(owners[i].capability);
	}
	free(owners);
}

static int say(char *why, size_t cap, const char *what, const char *detail)
{
	if (detail != NULL)
		snprintf(why, cap, "%s: %s", what, detail);
	else
		snprintf(why, cap, "%s", what);
	return -1;
}

/* The path an open directory has now, or NULL. */
static char *path_of(int fd)
{
	char    link[64];
	char    path[PATH_MAX];
	ssize_t n;

	snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
	n = readlink(link, path, sizeof path - 1u);
	if (n <= 0 || path[0] != '/')
		return NULL;
	path[n] = '\0';
	return strdup(path);
}

hull_unpack *hull_unpack_begin(const char *dir, char *why, size_t cap)
{
	hull_unpack *u = calloc(1u, sizeof *u);

	if (u == NULL) {
		say(why, cap, "out of memory", NULL);
		return NULL;
	}
	if ((u->root = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) {
		say(why, cap, dir, strerror(errno));
		free(u);
		return NULL;
	}
	u->top = path_of(u->root);
	return u;
}

/* --- the tree's paths --------------------------------------------------- */

static int open_how_in(const hull_unpack *u, const char *dir, int flags, uint64_t resolve)
{
	struct open_how how = { .flags = (uint64_t)(unsigned)(flags | O_DIRECTORY | O_CLOEXEC),
	                        .resolve = resolve };

	return (int)syscall(SYS_openat2, u->root, dir[0] != '\0' ? dir : ".", &how, sizeof how);
}

/* `dir`, a path in the tree or "" for its root, opened as a directory the
 * tree's symlinks resolve in. */
static int open_in(const hull_unpack *u, const char *dir, int flags)
{
	return open_how_in(u, dir, flags, RESOLVE_IN_ROOT | RESOLVE_NO_MAGICLINKS);
}

/* The path `leaf` has in the tree in the open directory `dir`: `given`'s
 * own, but that a layer may name a file through a symlink, lib/x where lib
 * is usr/lib, and the tree then holds usr/lib/x, which is what an owner and
 * a mode are kept by. `given` again where /proc cannot say. */
static char *real_path(const hull_unpack *u, int dir, const char *leaf, const char *given)
{
	char  *above = u->top != NULL ? path_of(dir) : NULL;
	size_t n = u->top != NULL ? strlen(u->top) : 0u;
	char  *path = NULL;

	if (above != NULL && strncmp(above, u->top, n) == 0 && (above[n] == '\0' || above[n] == '/')) {
		const char *within = above[n] == '/' ? above + n + 1u : "";
		size_t      cap = strlen(within) + strlen(leaf) + 2u;

		if ((path = malloc(cap)) != NULL)
			snprintf(path, cap, "%s%s%s", within, within[0] != '\0' ? "/" : "", leaf);
	} else {
		path = strdup(given);
	}
	free(above);
	return path;
}

/* A tar's name as a path in the tree: `./` and `/` off its front, `/` off
 * its end; NULL for one with a `.` or `..` part, or the root itself. */
static char *tree_path(const char *name)
{
	char  *path;
	size_t n;

	while (name[0] == '/' || (name[0] == '.' && name[1] == '/'))
		name += name[0] == '/' ? 1 : 2;
	path = strdup(name);
	if (path == NULL)
		return NULL;
	n = strlen(path);
	while (n > 0u && path[n - 1u] == '/')
		path[--n] = '\0';
	for (char *part = path; n > 0u; ) {
		char  *slash = strchr(part, '/');
		size_t length = slash != NULL ? (size_t)(slash - part) : strlen(part);

		if (length == 0u || (length == 1u && part[0] == '.') ||
		    (length == 2u && part[0] == '.' && part[1] == '.'))
			break;
		if (slash == NULL)
			return path;
		part = slash + 1;
	}
	free(path);
	return NULL;
}

/* `path`, a file or what came in its place, has `mode` now. One its owner
 * may not read, /etc/shadow's 0000, is kept so here alone, since the
 * commit that follows reads it, and it is the user's. 0, or -1 out of
 * memory. */
static int note_shut(hull_unpack *u, const char *path, mode_t mode)
{
	const path_slot *s = index_find(&u->shut_index, path, strlen(path));

	if (s != NULL) {
		u->shut[s->at].mode = mode;
		return 0;
	}
	if ((mode & 0400) != 0)
		return 0;
	if (u->shut_count == u->shut_cap) {
		size_t    cap = u->shut_cap != 0u ? 2u * u->shut_cap : 16u;
		dir_mode *grown = realloc(u->shut, cap * sizeof *grown);

		if (grown == NULL)
			return -1;
		u->shut = grown;
		u->shut_cap = cap;
	}
	if ((u->shut[u->shut_count].path = strdup(path)) == NULL)
		return -1;
	if (index_put(&u->shut_index, u->shut[u->shut_count].path, u->shut_count) != 0) {
		free(u->shut[u->shut_count].path);
		return -1;
	}
	u->shut[u->shut_count++].mode = mode;
	return 0;
}

int hull_unpack_nodes(const hull_unpack *u, hull_node **nodes, size_t *count)
{
	size_t n = 0u;

	*count = 0u;
	if ((*nodes = calloc(u->shut_count + u->dir_count + 1u, sizeof **nodes)) == NULL)
		return -1;
	for (size_t i = 0u; i < u->shut_count + u->dir_count; i++) {
		const dir_mode *one = i < u->shut_count ? &u->shut[i] : &u->dirs[i - u->shut_count];

		/* One made readable since has its mode on disk. */
		if (i < u->shut_count ? (one->mode & 0400) != 0 : (one->mode & 0500) == 0500)
			continue;
		if (((*nodes)[n].path = strdup(one->path)) == NULL) {
			hull_nodes_free(*nodes, n);
			*nodes = NULL;
			return -1;
		}
		(*nodes)[n++].mode = one->mode;
	}
	*count = n;
	return 0;
}

void hull_nodes_free(hull_node *nodes, size_t count)
{
	for (size_t i = 0u; i < count; i++)
		free(nodes[i].path);
	free(nodes);
}

static void set_mode(hull_unpack *u, const char *path, mode_t mode)
{
	const path_slot *s = index_find(&u->dir_index, path, strlen(path));

	if (s != NULL) {
		u->dirs[s->at].mode = mode;
		return;
	}
	if (u->dir_count == u->dir_cap) {
		size_t    cap = u->dir_cap != 0u ? 2u * u->dir_cap : 64u;
		dir_mode *grown = realloc(u->dirs, cap * sizeof *grown);

		if (grown == NULL)
			return;
		u->dirs = grown;
		u->dir_cap = cap;
	}
	if ((u->dirs[u->dir_count].path = strdup(path)) == NULL)
		return;
	if (index_put(&u->dir_index, u->dirs[u->dir_count].path, u->dir_count) != 0) {
		free(u->dirs[u->dir_count].path);
		return;
	}
	u->dirs[u->dir_count++].mode = mode;
}

/* `path` made by this layer, and every directory above it holding what it
 * made, up to one known to already. */
static void note_made(hull_unpack *u, const char *path)
{
	size_t n = strlen(path);

	while (n > 0u && index_find(&u->made_index, path, n) == NULL) {
		char *one;

		if (u->made_count == u->made_cap) {
			size_t cap = u->made_cap != 0u ? 2u * u->made_cap : 64u;
			char **grown = realloc(u->made, cap * sizeof *grown);

			if (grown == NULL)
				return;
			u->made = grown;
			u->made_cap = cap;
		}
		if ((one = strndup(path, n)) == NULL)
			return;
		if (index_put(&u->made_index, one, 0u) != 0) {
			free(one);
			return;
		}
		u->made[u->made_count++] = one;
		while (n > 0u && path[n - 1u] != '/')
			n--;
		if (n > 0u)
			n--;
	}
}

/* Whether this layer made `path` or anything beneath it. */
static int made_here(const hull_unpack *u, const char *path)
{
	return index_find(&u->made_index, path, strlen(path)) != NULL;
}

/* The parent of `path` opened, made, with its own parents, where a layer
 * names a path before its directory, as a layer may. */
static int parent(hull_unpack *u, char *path, const char **leaf, char *why, size_t cap)
{
	char *slash = strrchr(path, '/');
	int   fd;

	if (slash == NULL) {
		*leaf = path;
		return open_in(u, "", O_PATH);
	}
	*slash = '\0';
	*leaf = slash + 1;
	if ((fd = open_in(u, path, O_PATH)) < 0 && errno == ENOENT) {
		/* Each missing directory made in turn, from the root down: `path`
		 * cut at each slash is the next one, made in the one above it. */
		for (char *at = path + 1;; at++) {
			char        saved;
			char       *last;
			const char *name = path;
			int         above;

			if (*at != '/' && *at != '\0')
				continue;
			saved = *at;
			*at = '\0';
			last = strrchr(path, '/');
			if (last != NULL) {
				*last = '\0';
				above = open_in(u, path, O_PATH);
				*last = '/';
				name = last + 1;
			} else {
				above = open_in(u, "", O_PATH);
			}
			if (above >= 0) {
				if (mkdirat(above, name, 0700) == 0) {
					char *real = real_path(u, above, name, path);

					if (real != NULL) {
						set_mode(u, real, 0755);
						note_made(u, real);
					}
					free(real);
				}
				close(above);
			}
			*at = saved;
			if (saved == '\0')
				break;
		}
		fd = open_in(u, path, O_PATH);
	}
	if (fd < 0)
		say(why, cap, path, errno == ENOTDIR ? "a layer makes a path beneath a file" :
		                                       strerror(errno));
	*slash = '/';
	return fd;
}

/* Whatever is at `leaf` taken away, a directory with all it holds, unless
 * `keep_dir` and it is one. */
static void clear(int dir, const char *leaf, int keep_dir)
{
	struct stat st;

	if (fstatat(dir, leaf, &st, AT_SYMLINK_NOFOLLOW) != 0)
		return;
	if (S_ISDIR(st.st_mode)) {
		if (!keep_dir)
			hull_store_remove_tree(dir, leaf);
	} else {
		unlinkat(dir, leaf, 0);
	}
}

/* --- reading the tar ---------------------------------------------------- */

typedef struct entry {
	char              *name;      /* the whole of it, pax's or GNU's where given */
	char              *link;
	unsigned long long size;
	int                has_size;  /* pax gave the size */
	unsigned long long uid;
	unsigned long long gid;
	int                has_uid;   /* pax gave them */
	int                has_gid;
	char               type;
	mode_t             mode;
	char             **xattr_names;
	uint8_t          **xattr_values;
	size_t            *xattr_lengths;
	size_t             xattr_count;
	int                sparse;    /* pax's GNU.sparse.*: the data is a map, then pieces */
} entry;

static void free_entry(entry *e)
{
	free(e->name);
	free(e->link);
	for (size_t i = 0u; i < e->xattr_count; i++) {
		free(e->xattr_names[i]);
		free(e->xattr_values[i]);
	}
	free(e->xattr_names);
	free(e->xattr_values);
	free(e->xattr_lengths);
	memset(e, 0, sizeof *e);
}

/* A layer as it is read: gzip or plain by zlib, which passes plain through,
 * or zstd, an OCI layer's other compression, by its frame's magic. */
typedef struct layer_in {
	gzFile         gz;
	ZSTD_DCtx     *zstd;
	int            fd;
	uint8_t       *buffer;  /* compressed bytes read and not yet used */
	ZSTD_inBuffer  in;
	int            ended;   /* the file is read to its end */
	const char    *error;   /* why a read failed, or NULL */
} layer_in;

#define LAYER_IN_BUFFER (1u << 17)

/* Up to `n` bytes of the layer into `out`: how many, 0 at its end, -1. */
static ssize_t zstd_read(layer_in *in, uint8_t *out, size_t n)
{
	ZSTD_outBuffer to = { out, n, 0u };

	while (to.pos == 0u) {
		int    starved = in->in.pos == in->in.size;
		size_t left;

		if (starved && !in->ended) {
			ssize_t got = read(in->fd, in->buffer, LAYER_IN_BUFFER);

			if (got < 0 && errno == EINTR)
				continue;
			if (got < 0) {
				in->error = strerror(errno);
				return -1;
			}
			in->in.src  = in->buffer;
			in->in.size = (size_t)got;
			in->in.pos  = 0u;
			in->ended   = got == 0;
			continue;
		}
		/* Starved at the end, it is asked once more, for what it holds. */
		left = ZSTD_decompressStream(in->zstd, &to, &in->in);
		if (ZSTD_isError(left)) {
			in->error = ZSTD_getErrorName(left);
			return -1;
		}
		if (to.pos == 0u && starved)
			return 0;
	}
	return (ssize_t)to.pos;
}

static int read_exact(layer_in *in, void *out, size_t n)
{
	uint8_t *at = out;

	while (n > 0u) {
		size_t  take = n > (1u << 30) ? 1u << 30 : n;
		ssize_t got;

		if (in->zstd != NULL)
			got = zstd_read(in, at, take);
		else
			got = gzread(in->gz, at, (unsigned)take);
		if (got <= 0)
			return -1;
		at += got;
		n -= (size_t)got;
	}
	return 0;
}

/* Why the last read failed, beyond the archive ending: or NULL. */
static const char *layer_error(layer_in *in)
{
	int         code = Z_OK;
	const char *text;

	if (in->zstd != NULL)
		return in->error;
	text = gzerror(in->gz, &code);
	return code != Z_OK ? text : NULL;
}

static int skip(layer_in *gz, unsigned long long n)
{
	uint8_t buffer[16384];

	while (n > 0u) {
		size_t take = n > sizeof buffer ? sizeof buffer : (size_t)n;

		if (read_exact(gz, buffer, take) != 0)
			return -1;
		n -= take;
	}
	return 0;
}

static unsigned long long padding(unsigned long long n)
{
	return (BLOCK - n % BLOCK) % BLOCK;
}

long long hull_tar_number(const uint8_t *field, size_t n)
{
	unsigned long long value = 0u;
	size_t             i = 0u;

	if (field[0] & 0x80u) {
		value = field[0] & 0x7fu;
		for (i = 1u; i < n; i++) {
			if (value >> 55)
				return -1;
			value = value << 8 | field[i];
		}
		return (long long)value;
	}
	while (i < n && field[i] == ' ')
		i++;
	for (; i < n && field[i] >= '0' && field[i] <= '7'; i++) {
		if (value >> 60)
			return -1;
		value = value * 8u + (unsigned)(field[i] - '0');
	}
	if (i < n && field[i] != '\0' && field[i] != ' ')
		return -1;
	return (long long)value;
}

static char *field_text(const uint8_t *field, size_t n)
{
	size_t length = 0u;
	char  *text;

	while (length < n && field[length] != '\0')
		length++;
	if ((text = malloc(length + 1u)) != NULL) {
		memcpy(text, field, length);
		text[length] = '\0';
	}
	return text;
}

/* A pax header's records, `LENGTH KEY=VALUE\n` each, into `e`. A length is
 * held to what is left, not added to where it starts, which a length near
 * 2^64 brings round to a record already read. */
static int read_pax(const uint8_t *data, size_t n, entry *e)
{
	size_t at = 0u;

	while (at < n) {
		size_t      length = 0u;
		size_t      start = at;
		const char *key;
		const char *equals;
		size_t      key_length;
		size_t      value_length;

		while (at < n && data[at] >= '0' && data[at] <= '9')
			length = length * 10u + (size_t)(data[at++] - '0');
		if (at >= n || data[at] != ' ' || length == 0u || length > n - start ||
		    data[start + length - 1u] != '\n')
			return -1;
		key = (const char *)data + at + 1u;
		equals = memchr(key, '=', start + length - (at + 1u));
		if (equals == NULL)
			return -1;
		key_length = (size_t)(equals - key);
		value_length = start + length - 1u - (size_t)(equals + 1 - (const char *)data);
		if (key_length > 11u && memcmp(key, "GNU.sparse.", 11u) == 0) {
			e->sparse = 1;
		} else if (key_length == 4u && memcmp(key, "path", 4u) == 0) {
			free(e->name);
			e->name = strndup(equals + 1, value_length);
		} else if (key_length == 8u && memcmp(key, "linkpath", 8u) == 0) {
			free(e->link);
			e->link = strndup(equals + 1, value_length);
		} else if (key_length == 4u && memcmp(key, "size", 4u) == 0) {
			char text[32];

			if (value_length == 0u || value_length >= sizeof text)
				return -1;
			memcpy(text, equals + 1, value_length);
			text[value_length] = '\0';
			if (strspn(text, "0123456789") != value_length)
				return -1;
			e->size = strtoull(text, NULL, 10);
			e->has_size = 1;
		} else if ((key_length == 3u && memcmp(key, "uid", 3u) == 0) ||
		           (key_length == 3u && memcmp(key, "gid", 3u) == 0)) {
			char text[32];

			if (value_length == 0u || value_length >= sizeof text)
				return -1;
			memcpy(text, equals + 1, value_length);
			text[value_length] = '\0';
			if (strspn(text, "0123456789") != value_length)
				return -1;
			if (key[0] == 'u') {
				e->uid = strtoull(text, NULL, 10);
				e->has_uid = 1;
			} else {
				e->gid = strtoull(text, NULL, 10);
				e->has_gid = 1;
			}
		} else if (key_length > 12u && memcmp(key, "SCHILY.xattr.", 13u) == 0) {
			size_t    i = e->xattr_count;
			char    **names = realloc(e->xattr_names, (i + 1u) * sizeof *names);
			uint8_t **values = realloc(e->xattr_values, (i + 1u) * sizeof *values);
			size_t   *lengths = realloc(e->xattr_lengths, (i + 1u) * sizeof *lengths);

			if (names != NULL)
				e->xattr_names = names;
			if (values != NULL)
				e->xattr_values = values;
			if (lengths != NULL)
				e->xattr_lengths = lengths;
			if (names == NULL || values == NULL || lengths == NULL)
				return -1;
			names[i] = strndup(key + 13, key_length - 13u);
			values[i] = malloc(value_length + 1u);
			if (names[i] == NULL || values[i] == NULL) {
				free(names[i]);
				free(values[i]);
				return -1;
			}
			memcpy(values[i], equals + 1, value_length);
			lengths[i] = value_length;
			e->xattr_count++;
		}
		at = start + length;
	}
	return 0;
}

/* The next entry's header, with any pax or GNU long-name header before it
 * read into it: 1, 0 at the archive's end, or -1 with `why`. */
static int next_entry(layer_in *gz, entry *e, char *why, size_t cap)
{
	uint8_t  block[BLOCK];
	char    *long_name = NULL;
	char    *long_link = NULL;
	int      found = 0;

	free_entry(e);
	for (;;) {
		unsigned long sum = 0u;
		long long     size;
		long long     given;
		char          type;
		int           zero = 1;

		if (read_exact(gz, block, BLOCK) != 0) {
			const char *text = layer_error(gz);

			free(long_name);
			free(long_link);
			return say(why, cap, "the layer ends inside its archive", text);
		}
		for (unsigned i = 0u; i < BLOCK; i++)
			zero &= block[i] == 0u;
		if (zero) {
			free(long_name);
			free(long_link);
			return 0;
		}
		for (unsigned i = 0u; i < BLOCK; i++)
			sum += i >= 148u && i < 156u ? ' ' : block[i];
		given = hull_tar_number(block + 148, 8u);
		size = hull_tar_number(block + 124, 12u);
		if (given < 0 || (unsigned long)given != sum || size < 0) {
			free(long_name);
			free(long_link);
			return say(why, cap, "a layer's tar header is not one", NULL);
		}
		type = (char)block[156];
		if (type == 'x' || type == 'g' || type == 'L' || type == 'K') {
			uint8_t *data = NULL;

			if ((unsigned long long)size > MAX_PAX || (data = malloc((size_t)size + 1u)) == NULL ||
			    read_exact(gz, data, (size_t)size) != 0 || skip(gz, padding((unsigned long long)size)) != 0) {
				free(data);   /* had for a header the layer cut short */
				free(long_name);
				free(long_link);
				return say(why, cap, "a layer's extended header could not be read", NULL);
			}
			data[size] = 0u;
			if (type == 'x' && read_pax(data, (size_t)size, e) != 0) {
				free(data);
				free(long_name);
				free(long_link);
				return say(why, cap, "a layer's pax header is not one", NULL);
			}
			if (type == 'L') {
				free(long_name);
				long_name = strdup((const char *)data);
			} else if (type == 'K') {
				free(long_link);
				long_link = strdup((const char *)data);
			}
			free(data);
			continue;  /* a 'g' header is the archive's, and says nothing here */
		}
		found = 1;
		e->type = type == '\0' || type == '7' ? '0' : type;
		e->mode = (mode_t)(hull_tar_number(block + 100, 8u) & 07777);
		if (!e->has_uid)
			e->uid = (unsigned long long)hull_tar_number(block + 108, 8u);
		if (!e->has_gid)
			e->gid = (unsigned long long)hull_tar_number(block + 116, 8u);
		/* Neither misread as something more: -1 is every bit of a mode. */
		if (hull_tar_number(block + 100, 8u) < 0 || e->uid > UINT32_MAX || e->gid > UINT32_MAX) {
			free(long_name);
			free(long_link);
			return say(why, cap, "a layer: an entry has an owner or a mode that is not a number",
			           NULL);
		}
		if (!e->has_size)
			e->size = (unsigned long long)size;
		if (e->name == NULL) {
			if (long_name != NULL) {
				e->name = long_name;
				long_name = NULL;
			} else {
				/* The prefix in POSIX's header alone, "ustar\0": GNU's,
				 * "ustar  ", keeps an incremental archive's times there. */
				char *name = field_text(block, 100u);
				char *prefix = memcmp(block + 257, "ustar", 6u) == 0 ? field_text(block + 345, 155u) :
				                                                    strdup("");

				if (name != NULL && prefix != NULL &&
				    (e->name = malloc(strlen(prefix) + strlen(name) + 2u)) != NULL)
					sprintf(e->name, "%s%s%s", prefix, prefix[0] != '\0' ? "/" : "", name);
				free(name);
				free(prefix);
			}
		}
		if (e->link == NULL) {
			if (long_link != NULL) {
				e->link = long_link;
				long_link = NULL;
			} else {
				e->link = field_text(block + 157, 100u);
			}
		}
		free(long_name);
		free(long_link);
		if (e->name == NULL || e->link == NULL)
			return say(why, cap, "out of memory", NULL);
		return found;
	}
}

/* --- applying it -------------------------------------------------------- */

/* A file's content from the layer into `fd`. */
static int copy_out(layer_in *gz, int fd, unsigned long long n)
{
	uint8_t buffer[65536];

	while (n > 0u) {
		size_t   take = n > sizeof buffer ? sizeof buffer : (size_t)n;
		uint8_t *at = buffer;
		size_t   left = take;

		if (read_exact(gz, buffer, take) != 0)
			return -1;
		while (left > 0u) {
			ssize_t wrote = write(fd, at, left);

			if (wrote < 0 && errno == EINTR)
				continue;
			if (wrote <= 0)
				return -2;
			at += wrote;
			left -= (size_t)wrote;
		}
		n -= take;
	}
	return 0;
}

static void apply_xattrs(int dir, const char *leaf, const char *path, const entry *e,
                         uint64_t *skipped)
{
	char at[64];
	int  fd;

	if (e->xattr_count == 0u || (fd = openat(dir, leaf, O_PATH | O_NOFOLLOW | O_CLOEXEC)) < 0)
		return;
	snprintf(at, sizeof at, "/proc/self/fd/%d", fd);
	for (size_t i = 0u; i < e->xattr_count; i++) {
		if (strcmp(e->xattr_names[i], "security.capability") == 0 &&
		    (e->type == '0' || e->type == '1'))
			continue;   /* kept beside the tree, with its owners */
		if (strncmp(e->xattr_names[i], "user.", 5u) != 0 ||
		    setxattr(at, e->xattr_names[i], e->xattr_values[i], e->xattr_lengths[i], 0) != 0) {
			fprintf(stderr, "hull: pull: %s: xattr %s, which the user cannot set, left out\n",
			        path, e->xattr_names[i]);
			(*skipped)++;
		}
	}
	close(fd);
}

/* An opaque whiteout in `dir`: what it holds that this layer did not make
 * goes, being the lower layers'. */
static void opaque(hull_unpack *u, const char *dir)
{
	int            fd = open_in(u, dir, O_RDONLY);
	DIR           *list;
	struct dirent *item;

	/* What this layer made is known by where it is, `dir` maybe a name of
	 * it through a symlink. */
	if (fd < 0 || (list = fdopendir(fd)) == NULL) {
		if (fd >= 0)
			close(fd);
		return;
	}
	while ((item = readdir(list)) != NULL) {
		char  given[PATH_MAX];
		char *path;

		if (strcmp(item->d_name, ".") == 0 || strcmp(item->d_name, "..") == 0)
			continue;
		snprintf(given, sizeof given, "%s%s%s", dir, dir[0] != '\0' ? "/" : "", item->d_name);
		path = real_path(u, dirfd(list), item->d_name, given);
		if (path != NULL && !made_here(u, path))
			hull_store_remove_tree(dirfd(list), item->d_name);
		free(path);
	}
	closedir(list);
}

static int apply(hull_unpack *u, layer_in *gz, entry *e, uint64_t *skipped, char *why, size_t cap)
{
	char       *path = tree_path(e->name);
	char       *linked_to = NULL;   /* a hardlink's file, by its own path */
	const char *leaf;
	const char *base;
	int         dir = -1;
	int         result = -1;

	if (path == NULL) {
		/* The root itself, `./`, says only its mode, which a tree's root
		 * does not keep; anything else nameless is not a path. */
		if (strspn(e->name, "./") == strlen(e->name) && e->type == '5')
			return skip(gz, e->size + padding(e->size)) == 0 ? 0 :
			       say(why, cap, "the layer ends inside an entry", NULL);
		return say(why, cap, e->name, "a layer's path with `.` or `..` in it, refused");
	}
	/* A sparse file, GNU's 'S' or pax's GNU.sparse.*: its data is a map
	 * and the pieces it places, another file read as its bytes. */
	if (e->type == 'S' || e->sparse) {
		say(why, cap, path, "a sparse file, which hull does not read");
		free(path);
		return -1;
	}
	base = strrchr(path, '/');
	base = base != NULL ? base + 1 : path;
	if (strncmp(base, ".wh.", 4u) == 0) {
		char *slash = strrchr(path, '/');

		/* `.wh...` would hide `..`, the directory the tree is in. */
		if (strcmp(base + 4, "") == 0 || strcmp(base + 4, ".") == 0 || strcmp(base + 4, "..") == 0) {
			say(why, cap, path, "a layer's whiteout of `.`, `..` or nothing, refused");
			goto done;
		}
		if (slash != NULL)
			*slash = '\0';
		if (strcmp(base, ".wh..wh..opq") == 0) {
			opaque(u, slash != NULL ? path : "");
		} else if ((dir = open_in(u, slash != NULL ? path : "", O_PATH)) >= 0) {
			hull_store_remove_tree(dir, base + 4);
		}
		result = skip(gz, e->size + padding(e->size)) == 0 ? 0 :
		         say(why, cap, "the layer ends inside an entry", NULL);
		goto done;
	}
	if ((dir = parent(u, path, &leaf, why, cap)) < 0)
		goto done;
	{
		char *real = real_path(u, dir, leaf, path);

		if (real == NULL) {
			say(why, cap, "out of memory", NULL);
			goto done;
		}
		free(path);
		path = real;
		leaf = strrchr(path, '/');
		leaf = leaf != NULL ? leaf + 1 : path;
	}
	clear(dir, leaf, e->type == '5');
	switch (e->type) {
	case '0': {
		int fd = openat(dir, leaf, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
		int copied;

		if (fd < 0) {
			say(why, cap, path, strerror(errno));
			goto done;
		}
		copied = copy_out(gz, fd, e->size);
		if (copied != 0 || fchmod(fd, e->mode | 0400) != 0) {
			say(why, cap, path, copied == -1 ? "the layer ends inside the file" : strerror(errno));
			close(fd);
			goto done;
		}
		close(fd);
		if (skip(gz, padding(e->size)) != 0) {
			say(why, cap, "the layer ends inside an entry", NULL);
			goto done;
		}
		break;
	}
	case '5':
		if (mkdirat(dir, leaf, 0700) != 0 && errno != EEXIST) {
			say(why, cap, path, strerror(errno));
			goto done;
		}
		set_mode(u, path, e->mode);
		break;
	case '2':
		if (symlinkat(e->link, dir, leaf) != 0) {
			say(why, cap, path, strerror(errno));
			goto done;
		}
		break;
	case '1': {
		char       *target = tree_path(e->link);
		const char *target_leaf;
		int         target_dir = target != NULL ? parent(u, target, &target_leaf, why, cap) : -1;
		int         linked = target_dir >= 0 && linkat(target_dir, target_leaf, dir, leaf, 0) == 0;

		if (linked)
			linked_to = real_path(u, target_dir, target_leaf, target);
		if (target_dir >= 0)
			close(target_dir);
		free(target);
		if (!linked) {
			say(why, cap, path, "a hardlink to nothing the layers have made, refused");
			goto done;
		}
		break;
	}
	case '6':
		if (mkfifoat(dir, leaf, e->mode) != 0) {
			say(why, cap, path, strerror(errno));
			goto done;
		}
		break;
	case '3':
	case '4':
		fprintf(stderr, "hull: pull: %s: a device, which is not made rootless, left out\n", path);
		(*skipped)++;
		break;
	default:
		fprintf(stderr, "hull: pull: %s: a tar entry of type %c, left out\n", path, e->type);
		(*skipped)++;
		break;
	}
	/* Its mode where it is not one the disk has: a directory's is a row of
	 * its own, and a hardlink's is its file's. */
	{
		const path_slot *file = linked_to != NULL ?
		                        index_find(&u->shut_index, linked_to, strlen(linked_to)) : NULL;

		if (note_shut(u, path, file != NULL ? u->shut[file->at].mode :
		              e->type == '0' ? e->mode : 0777) != 0) {
			say(why, cap, "out of memory", NULL);
			goto done;
		}
	}
	if (e->type != '3' && e->type != '4') {
		apply_xattrs(dir, leaf, path, e, skipped);
		{
			const uint8_t *capability = NULL;
			size_t         length = 0u;

			for (size_t i = 0u; i < e->xattr_count; i++)
				if ((e->type == '0' || e->type == '1') &&
				    strcmp(e->xattr_names[i], "security.capability") == 0) {
					capability = e->xattr_values[i];
					length = e->xattr_lengths[i];
				}
			/* A hardlink is its target's file, whose capabilities its own
			 * entry need not repeat. */
			if (e->type == '1' && capability == NULL) {
				hull_owner *row = linked_to != NULL ? owner_row(u, linked_to) : NULL;

				if (row != NULL) {
					capability = row->capability;
					length = row->capability_length;
				}
			}
			if (owner_set(u, path, e->uid, e->gid, capability, length) != 0) {
				say(why, cap, "out of memory", NULL);
				goto done;
			}
		}
	}
	note_made(u, path);
	result = 0;
	/* A file read its own data; any other entry's, a hardlink's say, is
	 * nothing it uses. */
	if (e->type != '0' && skip(gz, e->size + padding(e->size)) != 0)
		result = say(why, cap, "the layer ends inside an entry", NULL);
done:
	if (dir >= 0)
		close(dir);
	free(path);
	free(linked_to);
	return result;
}

int hull_unpack_layer(hull_unpack *u, int fd, uint64_t *skipped, char *why, size_t cap)
{
	static const uint8_t zstd_magic[4] = { 0x28u, 0xb5u, 0x2fu, 0xfdu };
	layer_in in = { 0 };
	uint8_t  head[4] = { 0 };
	entry    e = { 0 };
	int      status;
	int      copy = dup(fd);

	/* By the first frame's magic, as zlib tells gzip from plain. */
	if (copy < 0 || pread(copy, head, sizeof head, 0) < 0 || lseek(copy, 0, SEEK_SET) != 0) {
		if (copy >= 0)
			close(copy);
		return say(why, cap, "the layer could not be read", NULL);
	}
	if (memcmp(head, zstd_magic, sizeof head) == 0) {
		in.fd     = copy;
		in.zstd   = ZSTD_createDCtx();
		in.buffer = malloc(LAYER_IN_BUFFER);
		if (in.zstd == NULL || in.buffer == NULL) {
			ZSTD_freeDCtx(in.zstd);
			free(in.buffer);
			close(copy);
			return say(why, cap, "out of memory for a zstd layer", NULL);
		}
	} else if ((in.gz = gzdopen(copy, "rb")) == NULL) {
		close(copy);
		return say(why, cap, "the layer could not be read", NULL);
	} else {
		gzbuffer(in.gz, 1u << 17);
	}
	for (size_t i = 0u; i < u->made_count; i++)
		free(u->made[i]);
	u->made_count = 0u;
	index_clear(&u->made_index);
	while ((status = next_entry(&in, &e, why, cap)) == 1)
		if (apply(u, &in, &e, skipped, why, cap) != 0) {
			status = -1;
			break;
		}
	free_entry(&e);
	if (in.zstd != NULL) {
		ZSTD_freeDCtx(in.zstd);
		free(in.buffer);
		close(copy);
	} else {
		gzclose_r(in.gz);
	}
	return status < 0 ? -1 : 0;
}

static int depth_order(const void *a, const void *b)
{
	const char *pa = ((const dir_mode *)a)->path;
	const char *pb = ((const dir_mode *)b)->path;
	size_t      da = 0u;
	size_t      db = 0u;

	for (; *pa != '\0'; pa++)
		da += *pa == '/';
	for (; *pb != '\0'; pb++)
		db += *pb == '/';
	return da < db ? 1 : da > db ? -1 : 0;
}

int hull_unpack_end(hull_unpack *u, char *why, size_t cap)
{
	int result = 0;

	if (u == NULL)
		return 0;
	/* Deepest first, so that no directory's mode stops one beneath it. A
	 * directory a later layer took away, or made something else, is
	 * passed over: each by the path it was made at, through no symlink. One
	 * its owner may not read stays open to them, as note_shut() has it. */
	if (u->dir_count > 1u)
		qsort(u->dirs, u->dir_count, sizeof u->dirs[0], depth_order);
	for (size_t i = 0u; i < u->dir_count; i++) {
		int fd = open_how_in(u, u->dirs[i].path, O_RDONLY,
		                     RESOLVE_IN_ROOT | RESOLVE_NO_SYMLINKS);

		if (fd >= 0) {
			if (fchmod(fd, u->dirs[i].mode | 0500) != 0 && result == 0)
				result = say(why, cap, u->dirs[i].path, strerror(errno));
			close(fd);
		}
		free(u->dirs[i].path);
	}
	for (size_t i = 0u; i < u->made_count; i++)
		free(u->made[i]);
	for (size_t i = 0u; i < u->shut_count; i++)
		free(u->shut[i].path);
	free(u->shut);
	index_clear(&u->shut_index);
	free(u->dirs);
	free(u->made);
	index_clear(&u->dir_index);
	index_clear(&u->made_index);
	index_clear(&u->owner_index);
	hull_owners_free(u->owners, u->owner_count);
	close(u->root);
	free(u->top);
	free(u);
	return result;
}
