/*
 * media.c -- a disc as plain files and back (media.h, project.md section
 * 3.10). What is read here is somebody else's disc, so every offset in it
 * is checked against the image, a name becomes a path only if it is a
 * plain one, and what cannot be trusted is left for the diff to carry:
 * nothing about the image can make the result inexact, only larger.
 *
 * ISO9660's records are read by hand rather than by engine/disc.situ's
 * views, which hold the shape hull's own images have -- no extended
 * attributes, no interleave -- where a foreign disc may differ and is
 * still a disc.
 */

#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <fcntl.h>
#include <ftw.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "media.h"
#include "sha256.h"

#define SECTOR      2048u
#define DISK_UNIT   512u      /* a layout's sector on a disk, whatever its filesystem's */
#define MAX_DEPTH   32u
#define MAX_FILES   200000u
#define MAX_DIRS    50000u
#define COPY_BYTES  (1u << 20)
/* A region of the disk, hashed alone (regions.conf), and the unit a taking
 * redoes: what the guest wrote costs a region's read, not the disk's. A
 * MiB, so an 8 GB disk is 8192 lines, a 64 GB one 5 MB of them. */
#define REGION      COPY_BYTES

typedef struct placed {
	uint64_t sector;
	uint64_t size;
	uint64_t offset;   /* of this piece in its file, a fragmented one's */
	uint64_t total;    /* the file's size */
	char    *path;     /* under files/ */
} placed;

/* A region's digest, regions.conf's line: an all-zero region has none. */
typedef struct region {
	uint64_t at;
	char     sha[65];
} region;

typedef struct regions {
	region *list;
	size_t  count;
	size_t  room;
} regions;

/* The collection a taking starts from (hull_media_take): its layout, by
 * path, and its regions, and which bytes the guest wrote since. */
typedef struct prior {
	const char *dir;
	placed     *lines;     /* layout.conf's, its pieces of no bytes left out */
	size_t      count;
	placed    **by_path;   /* the same, by path then offset */
	regions     digests;
	unsigned    unit;
	const hull_media_changes *changes;
} prior;

typedef struct walk {
	int      image;           /* the image, where no reader is given */
	const hull_media_reader *reader;  /* or the disk read through this, no file of it */
	uint64_t bytes;
	char     root[4200];      /* DIR/files */
	placed  *files;
	size_t   count;
	size_t   cap;
	unsigned dirs;
	uint64_t dir_extents[MAX_DIRS];
	const char *extra;        /* more of media.conf, a raw dump's */
	unsigned unit;            /* the bytes a sector of the layout is */
	int      sparse;          /* its digest is hash_sparse's */
	int      owners;          /* the open owners list of the tree being read, or -1 */
	int      devices;         /* the open devices list of the tree being read, or -1 */
	int      modes;           /* the open list of modes the tree cannot have, or -1 */
	uint64_t tree_blocks;     /* an ext filesystem's extent and indirect blocks still to read */
	const prior *prior;       /* a taking's, whose unchanged files are linked, not copied */
} walk;

static int fail(char *detail, size_t cap, const char *what, const char *why)
{
	snprintf(detail, cap, "%s%s%s", what, why != NULL ? ": " : "", why != NULL ? why : "");
	return -1;
}

static uint32_t le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static int image_read(const walk *w, void *to, size_t n, uint64_t at);
static uint64_t image_data(const walk *w, uint64_t at);

static int read_all(int fd, void *to, size_t n, uint64_t at)
{
	uint8_t *p = to;

	while (n > 0u) {
		ssize_t got = pread(fd, p, n, (off_t)at);

		if (got <= 0)
			return -1;
		p += got;
		at += (uint64_t)got;
		n -= (size_t)got;
	}
	return 0;
}

static int write_all(int fd, const void *from, size_t n, uint64_t at)
{
	const uint8_t *p = from;

	while (n > 0u) {
		ssize_t put = pwrite(fd, p, n, (off_t)at);

		if (put <= 0)
			return -1;
		p += put;
		at += (uint64_t)put;
		n -= (size_t)put;
	}
	return 0;
}

/* A path of plain names under files/, as a collection may hold it: nothing
 * that leaves the directory, whoever wrote layout.conf. */
static int plain_path(const char *path)
{
	const char *name = path;

	if (path[0] == '\0' || path[0] == '/')
		return 0;
	for (;;) {
		const char *end = strchr(name, '/');
		size_t      n = end != NULL ? (size_t)(end - name) : strlen(name);

		if (n == 0u || (n == 1u && name[0] == '.') ||
		    (n == 2u && name[0] == '.' && name[1] == '.'))
			return 0;
		if (end == NULL)
			return 1;
		name = end + 1;
	}
}

/* An identifier off the disc as a file's name: its `;1` and a bare trailing
 * dot gone, into `out`. 0 where it is not a plain name, whose bytes the
 * diff then carries. */
static int disc_name(const uint8_t *id, size_t length, char *out, size_t cap)
{
	size_t n = 0u;

	while (n < length && id[n] != ';')
		n++;
	if (n > 0u && id[n - 1u] == '.')
		n--;
	if (n == 0u || n >= cap)
		return 0;
	for (size_t i = 0u; i < n; i++) {
		char c = (char)id[i];

		if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
		      c == '_' || c == '-' || c == '.' || c == '~' || c == '$' || c == '!'))
			return 0;
		out[i] = c;
	}
	out[n] = '\0';
	return strcmp(out, ".") != 0 && strcmp(out, "..") != 0;
}

static int place_piece(walk *w, uint64_t sector, uint64_t size, uint64_t offset, uint64_t total,
                       const char *relative)
{
	if (w->count == w->cap) {
		size_t  cap = w->cap != 0u ? w->cap * 2u : 256u;
		placed *grown = realloc(w->files, cap * sizeof *grown);

		if (grown == NULL)
			return -1;
		w->files = grown;
		w->cap   = cap;
	}
	if ((w->files[w->count].path = strdup(relative)) == NULL)
		return -1;
	w->files[w->count].sector = sector;
	w->files[w->count].size   = size;
	w->files[w->count].offset = offset;
	w->files[w->count].total  = total;
	w->count++;
	return 0;
}

static int place(walk *w, uint64_t sector, uint64_t size, const char *relative)
{
	return place_piece(w, sector, size, 0u, size, relative);
}

/* Whether the file `relative`, its pieces w->files[first..], is the
 * prior's: the same pieces at the same places, and none of their bytes
 * written since. */
static int unchanged(const walk *w, const char *relative, size_t first)
{
	const prior *p = w->prior;
	size_t       k = w->count - first;
	size_t       low = 0u, high;

	if (p == NULL || k == 0u || k > 4096u || p->unit != w->unit || w->files[first].total == 0u)
		return 0;
	high = p->count;
	while (low < high) {
		size_t mid = low + (high - low) / 2u;

		if (strcmp(p->by_path[mid]->path, relative) < 0)
			low = mid + 1u;
		else
			high = mid;
	}
	if (low + k > p->count ||
	    (low + k < p->count && strcmp(p->by_path[low + k]->path, relative) == 0))
		return 0;
	for (size_t i = 0u; i < k; i++) {
		const placed *old = p->by_path[low + i];
		int           found = 0;

		if (strcmp(old->path, relative) != 0)
			return 0;
		for (size_t j = first; j < w->count && !found; j++) {
			const placed *now = &w->files[j];

			found = now->sector == old->sector && now->size == old->size &&
			        now->offset == old->offset && now->total == old->total;
		}
		if (!found || p->changes->written(p->changes->context, old->sector * w->unit, old->size))
			return 0;
	}
	return 1;
}

/* The file at `path`, `relative` under files/, `total` bytes long, made
 * of its pieces w->files[first..]: linked from the prior collection where
 * it is unchanged there, else copied from the disk; `mode`, where not -1,
 * set last, as a write clears a setuid bit. 0 made; 1 not, a read failing,
 * and its pieces taken back, so nothing names a file that is not there;
 * -1 where the walk cannot go on. */
static int fill_file(walk *w, const char *path, const char *relative, size_t first, uint64_t total,
                     int mode)
{
	static uint8_t buffer[COPY_BYTES];
	int            fd;

	if (unchanged(w, relative, first)) {
		char from[8800];

		snprintf(from, sizeof from, "%s/files/%s", w->prior->dir, relative);
		if (link(from, path) == 0) {
			if (mode != -1)
				(void)!chmod(path, (mode_t)mode);
			return 0;
		}
	}
	if ((fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0644)) < 0)
		goto drop;
	if (ftruncate(fd, (off_t)total) != 0)
		goto unmade;
	for (size_t j = first; j < w->count; j++) {
		const placed *piece = &w->files[j];

		for (uint64_t done = 0u; done < piece->size;) {
			size_t n = piece->size - done < sizeof buffer ? (size_t)(piece->size - done) :
			           sizeof buffer;

			if (image_read(w, buffer, n, piece->sector * w->unit + done) != 0 ||
			    write_all(fd, buffer, n, piece->offset + done) != 0)
				goto unmade;
			done += n;
		}
	}
	if (mode != -1)
		(void)!fchmod(fd, (mode_t)mode);
	return close(fd);
unmade:
	close(fd);
	unlink(path);
drop:
	for (size_t j = first; j < w->count; j++)
		free(w->files[j].path);
	w->count = first;
	return 1;
}

/*
 * A file's owner, where it is not root's, recorded for (owners PATH):
 * the tree is the user's, which a machine sees as root's, so a file root
 * owned needs no record and any other one does. The list is the
 * collection's, beside the tree it names -- `owners`, or `owners.SUFFIX`
 * for a disk's partition, `owners.pN` -- its paths the tree's own, each
 * entry UID, GID and path, NUL-ended, as hull_give_owners reads it.
 * Opened on the first owner and closed with the tree.
 */
static int owner_record(walk *w, const char *suffix, unsigned long uid, unsigned long gid,
                        const char *path)
{
	char entry[4200];
	int  n;

	if (uid == 0u && gid == 0u)
		return 0;
	if (w->owners < 0) {
		char   list[4400];
		size_t length = strlen(w->root);

		/* w->root is the collection's files/, the list beside it. */
		snprintf(list, sizeof list, "%.*s/owners%s%s", (int)(length - 6u), w->root,
		         suffix[0] != '\0' ? "." : "", suffix);
		if ((w->owners = open(list, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644)) < 0)
			return -1;
	}
	n = snprintf(entry, sizeof entry, "%lu%c%lu%c%s%c", uid, '\0', gid, '\0', path, '\0');
	if (n < 0 || (size_t)n >= sizeof entry)
		return 0;
	return write_all(w->owners, entry, (size_t)n, (uint64_t)lseek(w->owners, 0, SEEK_END));
}

/*
 * A record's owner from Rock Ridge (IEEE P1282), where the disc has it:
 * the System Use entries after the name, padded to an even length, each
 * a signature, its length and a version, and among them PX, POSIX's
 * attributes, its uid at 20 and gid at 28, each both-endian and read
 * little. Recorded as an ext file's owner is (owner_record); a disc
 * without Rock Ridge, or an entry that does not fit its record, gives
 * none. The names stay the volume's plain ones, as files/ shows them.
 */
static int rock_ridge_owner(walk *w, const uint8_t *record, size_t length, const char *relative)
{
	size_t at = 33u + record[32] + (record[32] % 2u == 0u ? 1u : 0u);

	while (at + 4u <= length) {
		size_t size = record[at + 2u];

		if (size < 4u || at + size > length)
			break;
		if (record[at] == 'P' && record[at + 1u] == 'X' && size >= 36u)
			return owner_record(w, "", (unsigned long)le32(record + at + 20u),
			                    (unsigned long)le32(record + at + 28u), relative);
		at += size;
	}
	return 0;
}

/* The directory of `size` bytes at `sector`, `relative` its path under
 * files/ ("" for the root). A record that does not make sense is passed
 * over and left to the diff. -1 only where this host fails. */
static int read_directory(walk *w, uint64_t sector, uint64_t size, const char *relative,
                          unsigned depth)
{
	uint8_t *bytes;
	int      status = 0;

	if (depth > MAX_DEPTH || w->dirs == MAX_DIRS || size == 0u || size > (64u << 20) ||
	    sector * SECTOR + size > w->bytes)
		return 0;
	/* A directory that names one above it would be walked for ever. */
	for (unsigned i = 0u; i < w->dirs; i++)
		if (w->dir_extents[i] == sector)
			return 0;
	w->dir_extents[w->dirs++] = sector;
	if ((bytes = malloc((size_t)size)) == NULL)
		return -1;
	if (image_read(w, bytes, (size_t)size, sector * SECTOR) != 0) {
		free(bytes);
		return -1;
	}
	for (uint64_t at = 0u; at < size && status == 0;) {
		const uint8_t *record = bytes + at;
		size_t         length = record[0];
		uint64_t       extent;
		uint64_t       bytes_of;
		size_t         id_length;
		unsigned       flags;
		char           name[256];
		char           next[4096];
		char           path[8400];

		/* A record does not cross a sector: zero to the sector's end. */
		if (length == 0u) {
			at = (at / SECTOR + 1u) * SECTOR;
			continue;
		}
		if (length < 34u || at + length > size)
			break;
		at += length;
		id_length = record[32];
		if (33u + id_length > length)
			continue;
		extent   = (uint64_t)le32(record + 2) + record[1];
		bytes_of = le32(record + 10);
		flags    = record[25];
		if (id_length == 1u && record[33] <= 1u)
			continue;   /* . and .. */
		/* Interleaved or in several extents: not one run of bytes. */
		if ((flags & 0x80u) != 0u || record[26] != 0u || record[27] != 0u)
			continue;
		if (!disc_name(record + 33, id_length, name, sizeof name) ||
		    (size_t)snprintf(next, sizeof next, "%s%s%s", relative, relative[0] != '\0' ? "/" : "",
		                     name) >= sizeof next)
			continue;
		snprintf(path, sizeof path, "%s/%s", w->root, next);
		if ((flags & 0x02u) != 0u) {
			if (mkdir(path, 0755) == 0 && (status = rock_ridge_owner(w, record, length, next)) == 0)
				status = read_directory(w, extent, bytes_of, next, depth + 1u);
			continue;
		}
		if (w->count >= MAX_FILES || extent * SECTOR + bytes_of > w->bytes)
			continue;
		{
			size_t first = w->count;
			int    made;

			if ((status = place(w, extent, bytes_of, next)) != 0)
				break;
			if ((made = fill_file(w, path, next, first, bytes_of, -1)) < 0)
				status = -1;
			else if (made == 0)
				status = rock_ridge_owner(w, record, length, next);
		}
	}
	free(bytes);
	return status;
}

/* The primary volume descriptor's tree into w->files, its label into
 * `volume`. An image with none has no files, and that is not a failure. */
static int read_iso(walk *w, char *volume, size_t cap)
{
	uint8_t pvd[SECTOR];
	size_t  n = 32u;

	if (w->bytes < 17u * SECTOR || image_read(w, pvd, sizeof pvd, 16u * SECTOR) != 0 ||
	    pvd[0] != 1u || memcmp(pvd + 1, "CD001", 5u) != 0)
		return 0;
	while (n > 0u && pvd[40u + n - 1u] == ' ')
		n--;
	for (size_t i = 0u; i < n && i + 1u < cap; i++) {
		char c = (char)pvd[40u + i];

		/* media.conf's own punctuation kept out of it: a label of
		 * `(bytes ` read as that field, which the fuzzer found. What the
		 * label was is in the patch. */
		volume[i]     = c >= ' ' && c <= '~' && strchr("\"\\()", c) == NULL ? c : '_';
		volume[i + 1] = '\0';
	}
	{
		int status = read_directory(w, (uint64_t)le32(pvd + 156 + 2) + pvd[156 + 1],
		                            le32(pvd + 156 + 10), "", 0u);

		if (w->owners >= 0 && close(w->owners) != 0 && status == 0)
			status = -1;
		w->owners = -1;
		return status;
	}
}

/* --- FAT ------------------------------------------------------------------ */

/*
 * A floppy, or a volume with no partition table: what the boot sector's
 * parameters say, each checked, then the directories from the root.
 * Cluster chains may go anywhere, so a file is a piece a run of adjacent
 * clusters; a chain that loops, ends early or leaves the disk is not a
 * file, and its bytes are the diff's. Long names are the diff's too, the
 * short name being the one DOS software asks for.
 */
typedef struct fat {
	uint64_t bytes_per_sector;
	uint64_t sectors_per_cluster;
	uint64_t first_data;      /* in sectors, from the disk's start */
	uint64_t clusters;
	unsigned bits;            /* 12, 16 or 32 */
	uint8_t *table;
	size_t   table_bytes;
} fat;

static uint16_t le16(const uint8_t *p)
{
	return (uint16_t)(p[0] | p[1] << 8);
}

/* The cluster after `cluster`, or 0 where the chain ends or is not one. */
static uint32_t fat_next(const fat *f, uint32_t cluster)
{
	uint64_t at;
	uint32_t next;

	if (f->bits == 12u) {
		at = (uint64_t)cluster * 3u / 2u;
		if (at + 2u > f->table_bytes)
			return 0u;
		next = le16(f->table + at);
		next = (cluster & 1u) != 0u ? next >> 4 : next & 0xFFFu;
		return next >= 0xFF7u ? 0u : next;
	}
	if (f->bits == 16u) {
		at = (uint64_t)cluster * 2u;
		if (at + 2u > f->table_bytes)
			return 0u;
		next = le16(f->table + at);
		return next >= 0xFFF7u ? 0u : next;
	}
	at = (uint64_t)cluster * 4u;
	if (at + 4u > f->table_bytes)
		return 0u;
	next = le32(f->table + at) & 0x0FFFFFFFu;
	return next >= 0x0FFFFFF7u ? 0u : next;
}

static int fat_valid(const fat *f, uint32_t cluster)
{
	return cluster >= 2u && cluster - 2u < f->clusters;
}

static uint64_t fat_sector(const fat *f, uint32_t cluster)
{
	return f->first_data + (uint64_t)(cluster - 2u) * f->sectors_per_cluster;
}

/* The directory of the chain from `cluster` into a buffer of its own,
 * its length in `*length`; NULL where it is no chain. */
static uint8_t *fat_chain(walk *w, const fat *f, uint32_t cluster, size_t *length)
{
	uint64_t bytes = f->sectors_per_cluster * f->bytes_per_sector;
	size_t   used = 0u;
	uint8_t *all = NULL;

	for (uint64_t steps = 0u; fat_valid(f, cluster); cluster = fat_next(f, cluster)) {
		uint8_t *grown;

		if (steps++ > f->clusters || used + bytes > (16u << 20) ||
		    (grown = realloc(all, used + (size_t)bytes)) == NULL) {
			free(all);
			return NULL;
		}
		all = grown;
		if (image_read(w, all + used, (size_t)bytes,
		             fat_sector(f, cluster) * f->bytes_per_sector) != 0) {
			free(all);
			return NULL;
		}
		used += (size_t)bytes;
	}
	*length = used;
	return all;
}

/* The file of `size` bytes from `cluster` to `path`, each run of adjacent
 * clusters a piece. Nothing is left where its chain is not whole. */
static int fat_file(walk *w, const fat *f, uint32_t cluster, uint64_t size, const char *path,
                    const char *relative)
{
	uint64_t cluster_bytes = f->sectors_per_cluster * f->bytes_per_sector;
	size_t   first = w->count;
	uint64_t done = 0u;
	uint64_t steps = 0u;

	if (size == 0u)
		return close(open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644)) == 0 ?
		       place(w, 0u, 0u, relative) : 0;
	/* The chain walked first: all of it, or none of it is a file. */
	for (uint32_t c = cluster; done < size; c = fat_next(f, c)) {
		if (!fat_valid(f, c) || steps++ > f->clusters)
			return 0;
		done += cluster_bytes;
	}
	done = 0u;
	while (done < size) {
		uint32_t start = cluster;
		uint64_t run = cluster_bytes;
		uint32_t next = fat_next(f, cluster);
		uint64_t piece;

		while (done + run < size && next == cluster + 1u) {
			cluster = next;
			next = fat_next(f, cluster);
			run += cluster_bytes;
		}
		piece = run < size - done ? run : size - done;
		if (place_piece(w, fat_sector(f, start) * f->bytes_per_sector / DISK_UNIT, piece, done, size,
		                relative) != 0)
			return -1;
		done += piece;
		cluster = next;
	}
	return fill_file(w, path, relative, first, size, -1) < 0 ? -1 : 0;
}

static int fat_directory(walk *w, const fat *f, const uint8_t *entries, size_t length,
                         const char *relative, unsigned depth, char *volume, size_t volume_cap)
{
	int status = 0;

	for (size_t at = 0u; at + 32u <= length && status == 0; at += 32u) {
		const uint8_t *e = entries + at;
		unsigned       attributes = e[11];
		uint32_t       cluster = le16(e + 26);
		uint64_t       size = le32(e + 28);
		uint8_t        id[12];
		size_t         n = 0u;
		char           name[16];
		char           next[4096];
		char           path[8400];

		if (e[0] == 0u)
			break;
		if (e[0] == 0xE5u || (attributes & 0x0Fu) == 0x0Fu)
			continue;
		if (f->bits == 32u)
			cluster |= (uint32_t)le16(e + 20) << 16;
		if ((attributes & 0x08u) != 0u) {
			if (depth == 0u && volume[0] == '\0') {
				size_t l = 11u;

				while (l > 0u && e[l - 1u] == ' ')
					l--;
				for (size_t i = 0u; i < l && i + 1u < volume_cap; i++) {
					char c = (char)e[i];

					volume[i]     = c > ' ' && c <= '~' && strchr("\"\\()", c) == NULL ? c : '_';
					volume[i + 1] = '\0';
				}
			}
			continue;
		}
		for (size_t i = 0u; i < 8u && e[i] != ' '; i++)
			id[n++] = e[i];
		if (e[8] != ' ')
			id[n++] = '.';
		for (size_t i = 8u; i < 11u && e[i] != ' '; i++)
			id[n++] = e[i];
		if (!disc_name(id, n, name, sizeof name) ||
		    (size_t)snprintf(next, sizeof next, "%s%s%s", relative, relative[0] != '\0' ? "/" : "",
		                     name) >= sizeof next)
			continue;
		snprintf(path, sizeof path, "%s/%s", w->root, next);
		if ((attributes & 0x10u) != 0u) {
			size_t   sub_length = 0u;
			uint8_t *sub;
			unsigned seen = 0u;

			if (depth >= MAX_DEPTH || w->dirs == MAX_DIRS || !fat_valid(f, cluster))
				continue;
			for (unsigned i = 0u; i < w->dirs; i++)
				seen |= w->dir_extents[i] == cluster;
			if (seen || mkdir(path, 0755) != 0)
				continue;
			w->dir_extents[w->dirs++] = cluster;
			if ((sub = fat_chain(w, f, cluster, &sub_length)) != NULL) {
				status = fat_directory(w, f, sub, sub_length, next, depth + 1u, volume, volume_cap);
				free(sub);
			}
			continue;
		}
		if (w->count < MAX_FILES)
			status = fat_file(w, f, cluster, size, path, next);
	}
	return status;
}

/* A FAT volume's tree into w->files, the volume `base` bytes into the
 * image and its files under `prefix` of files/. Sets *found where it was
 * one; nothing is done where it is not. */
static int read_fat(walk *w, uint64_t base, const char *prefix, int *found, char *volume, size_t cap)
{
	uint8_t  boot[512];
	fat      f;
	uint64_t reserved;
	uint64_t fats;
	uint64_t root_entries;
	uint64_t total;
	uint64_t table_sectors;
	uint64_t root_sectors;
	int      status = 0;

	memset(&f, 0, sizeof f);
	if (w->bytes < base + sizeof boot || image_read(w, boot, sizeof boot, base) != 0)
		return 0;
	f.bytes_per_sector    = le16(boot + 11);
	f.sectors_per_cluster = boot[13];
	reserved              = le16(boot + 14);
	fats                  = boot[16];
	root_entries          = le16(boot + 17);
	total                 = le16(boot + 19) != 0u ? le16(boot + 19) : le32(boot + 32);
	table_sectors         = le16(boot + 22) != 0u ? le16(boot + 22) : le32(boot + 36);
	if ((f.bytes_per_sector != 512u && f.bytes_per_sector != 1024u && f.bytes_per_sector != 2048u &&
	     f.bytes_per_sector != 4096u) ||
	    f.sectors_per_cluster == 0u || (f.sectors_per_cluster & (f.sectors_per_cluster - 1u)) != 0u ||
	    reserved == 0u || fats == 0u || fats > 2u || boot[21] < 0xF0u || total == 0u ||
	    table_sectors == 0u || base % f.bytes_per_sector != 0u ||
	    base + total * f.bytes_per_sector > w->bytes)
		return 0;
	root_sectors = (root_entries * 32u + f.bytes_per_sector - 1u) / f.bytes_per_sector;
	f.first_data = reserved + fats * table_sectors + root_sectors;
	if (f.first_data >= total)
		return 0;
	f.clusters = (total - f.first_data) / f.sectors_per_cluster;
	f.first_data += base / f.bytes_per_sector;
	f.bits = f.clusters < 4085u ? 12u : f.clusters < 65525u ? 16u : 32u;
	if ((f.bits == 32u) != (root_entries == 0u) ||
	    (f.table_bytes = (size_t)(table_sectors * f.bytes_per_sector)) > (256u << 20) ||
	    (f.table = malloc(f.table_bytes)) == NULL ||
	    image_read(w, f.table, f.table_bytes, base + reserved * f.bytes_per_sector) != 0) {
		free(f.table);
		return 0;
	}
	w->unit = DISK_UNIT;
	*found = 1;
	/* Each volume's clusters are its own. */
	w->dirs = 0u;
	if (f.bits == 32u) {
		size_t   length = 0u;
		uint8_t *root = fat_chain(w, &f, le32(boot + 44), &length);

		if (root != NULL)
			status = fat_directory(w, &f, root, length, prefix, 0u, volume, cap);
		free(root);
	} else {
		size_t   length = (size_t)root_entries * 32u;
		uint8_t *root = malloc(length);

		if (root != NULL && image_read(w, root, length, base + (reserved + fats * table_sectors) *
		                             f.bytes_per_sector) == 0)
			status = fat_directory(w, &f, root, length, prefix, 0u, volume, cap);
		free(root);
	}
	free(f.table);
	return status;
}

/* --- ext2, ext3, ext4 --------------------------------------------------------- */

/*
 * A Linux filesystem's tree, read-only: a file's blocks found by its
 * extents or its indirect blocks, each run a piece, as FAT's clusters. Every
 * block number is checked against the filesystem, a directory is walked
 * once, and what cannot be read is the diff's. A file keeps its mode, and a
 * symbolic link is one, whose target no layout places, so that the tree
 * runs as a machine; a device has no bytes of its own and an owner no place
 * in a tree the user owns, and both are in the patch with the inode they
 * are. A file's mode gains the owner's read and write, which reassembling
 * it needs.
 */
#define EXT_MAX_RUNS  65536u
#define EXT_MAX_DIR   (16u << 20)

typedef struct ext_run {
	uint64_t logical;     /* in the file, in blocks */
	uint64_t physical;
	uint64_t count;
} ext_run;

typedef struct ext {
	uint64_t base;
	uint64_t block;       /* its size */
	uint64_t blocks;
	uint64_t inodes;
	uint64_t inodes_per_group;
	uint64_t inode_size;
	uint64_t descriptors;  /* where the group descriptors are, in bytes */
	uint64_t descriptor_size;
	uint64_t groups;
	int      wide;         /* 64bit */
	const char *prefix;    /* the tree's place under files/: "", or pN */
} ext;

static int ext_read_block(walk *w, const ext *e, uint64_t number, uint8_t *to)
{
	if (number == 0u || number >= e->blocks)
		return -1;
	return image_read(w, to, (size_t)e->block, e->base + number * e->block);
}

/* A block of a file's extents or indirect blocks. A filesystem has each of
 * its once, but one that names the same block from every entry of the one
 * above it has more than could ever be read: past `tree_blocks`, what is
 * left is the diff's. */
static int ext_tree_block(walk *w, const ext *e, uint64_t number, uint8_t *to)
{
	if (w->tree_blocks == 0u)
		return -1;
	w->tree_blocks--;
	return ext_read_block(w, e, number, to);
}

static int ext_add(ext_run *runs, size_t *count, uint64_t logical, uint64_t physical, uint64_t n,
                   const ext *e)
{
	if (n == 0u || physical == 0u || physical >= e->blocks || n > e->blocks - physical ||
	    *count == EXT_MAX_RUNS)
		return -1;
	if (*count > 0u) {
		ext_run *last = &runs[*count - 1u];

		if (last->logical + last->count == logical && last->physical + last->count == physical) {
			last->count += n;
			return 0;
		}
	}
	runs[*count].logical  = logical;
	runs[*count].physical = physical;
	runs[*count].count    = n;
	(*count)++;
	return 0;
}

/* An extent tree's node, `depth` levels at most above its leaves. */
static int ext_extents(walk *w, const ext *e, const uint8_t *node, size_t bytes, unsigned depth,
                       ext_run *runs, size_t *count)
{
	unsigned entries;
	unsigned level;

	if (bytes < 12u || le16(node) != 0xF30Au)
		return -1;
	entries = le16(node + 2);
	level   = le16(node + 6);
	if (level > depth || 12u + (size_t)entries * 12u > bytes)
		return -1;
	for (unsigned i = 0u; i < entries; i++) {
		const uint8_t *entry = node + 12u + (size_t)i * 12u;

		if (level == 0u) {
			unsigned length = le16(entry + 4);
			uint64_t start = (uint64_t)le16(entry + 6) << 32 | le32(entry + 8);

			/* Past 32768, allocated and not written: it reads as zeros,
			 * a hole, the diff's only if the disk says otherwise. */
			if (length > 32768u)
				continue;
			if (ext_add(runs, count, le32(entry), start, length, e) != 0)
				return -1;
		} else {
			uint64_t child = (uint64_t)le16(entry + 8) << 32 | le32(entry + 4);
			uint8_t *next = malloc((size_t)e->block);
			int      status;

			if (next == NULL)
				return -1;
			status = ext_tree_block(w, e, child, next) != 0 ? -1 :
			         ext_extents(w, e, next, (size_t)e->block, level - 1u, runs, count);
			free(next);
			if (status != 0)
				return -1;
		}
	}
	return 0;
}

/* An indirect block's pointers, `levels` above the data, from `logical`. */
static int ext_indirect(walk *w, const ext *e, uint64_t number, unsigned levels, uint64_t *logical,
                        uint64_t limit, ext_run *runs, size_t *count)
{
	uint64_t per = e->block / 4u;
	uint8_t *block = malloc((size_t)e->block);
	int      status = 0;

	if (block == NULL)
		return -1;
	if (number == 0u) {
		/* A hole: its span passed over. */
		uint64_t span = 1u;

		for (unsigned i = 0u; i < levels; i++)
			span *= per;
		*logical += span;
		free(block);
		return 0;
	}
	if (ext_tree_block(w, e, number, block) != 0) {
		free(block);
		return -1;
	}
	for (uint64_t i = 0u; i < per && *logical < limit && status == 0; i++) {
		uint64_t next = le32(block + 4u * i);

		if (levels > 1u) {
			status = ext_indirect(w, e, next, levels - 1u, logical, limit, runs, count);
		} else {
			if (next != 0u)
				status = ext_add(runs, count, *logical, next, 1u, e);
			(*logical)++;
		}
	}
	free(block);
	return status;
}

/* The inode `number` into `inode`, 128 bytes of it. */
static int ext_inode(walk *w, const ext *e, uint64_t number, uint8_t inode[128])
{
	uint8_t  descriptor[64];
	uint64_t group;
	uint64_t index;
	uint64_t table;

	if (number == 0u || number > e->inodes)
		return -1;
	group = (number - 1u) / e->inodes_per_group;
	index = (number - 1u) % e->inodes_per_group;
	if (group >= e->groups ||
	    image_read(w, descriptor, (size_t)(e->descriptor_size < 64u ? e->descriptor_size : 64u),
	             e->base + e->descriptors + group * e->descriptor_size) != 0)
		return -1;
	table = le32(descriptor + 8);
	if (e->wide && e->descriptor_size >= 64u)
		table |= (uint64_t)le32(descriptor + 40) << 32;
	if (table == 0u || table >= e->blocks)
		return -1;
	return image_read(w, inode, 128u, e->base + table * e->block + index * e->inode_size);
}

/* The inode's blocks as runs, its size in *size. -1 where they are not to
 * be trusted, or its data sits in the inode, which is the diff's. */
static int ext_runs(walk *w, const ext *e, const uint8_t inode[128], uint64_t *size, ext_run *runs,
                    size_t *count)
{
	uint32_t flags = le32(inode + 32);

	*size  = (uint64_t)le32(inode + 108) << 32 | le32(inode + 4);
	*count = 0u;
	if ((flags & 0x10000000u) != 0u)
		return -1;
	if ((flags & 0x80000u) != 0u)
		return ext_extents(w, e, inode + 40, 60u, 5u, runs, count);
	{
		uint64_t blocks = (*size + e->block - 1u) / e->block;
		uint64_t logical = 0u;

		for (unsigned i = 0u; i < 12u && logical < blocks; i++, logical++) {
			uint64_t number = le32(inode + 40 + 4u * i);

			if (number != 0u && ext_add(runs, count, logical, number, 1u, e) != 0)
				return -1;
		}
		for (unsigned level = 1u; level <= 3u && logical < blocks; level++)
			if (ext_indirect(w, e, le32(inode + 40 + 48 + 4u * (level - 1u)), level, &logical,
			                 blocks, runs, count) != 0)
				return -1;
	}
	return 0;
}

/* A filesystem's name for a file as a path of one: anything but what a
 * layout line or a path cannot hold. */
static int ext_name(const uint8_t *id, size_t length, char *out, size_t cap)
{
	if (length == 0u || length >= cap || id[0] == '@')
		return 0;
	for (size_t i = 0u; i < length; i++) {
		if (id[i] < 0x20u || id[i] == '/' || id[i] == 0x7Fu)
			return 0;
		out[i] = (char)id[i];
	}
	out[length] = '\0';
	return strcmp(out, ".") != 0 && strcmp(out, "..") != 0;
}

/* The symbolic link of the inode at `path`: its target in the inode where
 * it is short, else its first block. A link is not followed here and
 * places nothing, so a target that leaves the tree is the machine's own
 * business, as it was on the disk. */
static void ext_link(walk *w, const ext *e, const uint8_t inode[128], ext_run *runs,
                     const char *path)
{
	uint64_t size = (uint64_t)le32(inode + 108) << 32 | le32(inode + 4);
	uint32_t flags = le32(inode + 32);
	char     target[4097];
	size_t   count;

	if (size == 0u || size >= sizeof target)
		return;
	if (size < 60u && (flags & 0x80000u) == 0u) {
		memcpy(target, inode + 40, (size_t)size);
	} else {
		uint64_t n;

		if (ext_runs(w, e, inode, &n, runs, &count) != 0 || count == 0u || runs[0].logical != 0u ||
		    image_read(w, target, (size_t)size, e->base + runs[0].physical * e->block) != 0)
			return;
	}
	target[size] = '\0';
	if (strlen(target) == size)
		(void)!symlink(target, path);
}

/* The regular file of the inode to `path`, a piece a run. */
static int ext_file(walk *w, const ext *e, const uint8_t inode[128], ext_run *runs,
                    const char *path, const char *relative)
{
	size_t   count;
	uint64_t size;
	size_t   first = w->count;
	int      mode = (int)((le16(inode) & 07777u) | 0600u);

	/* Past the image's size it is a hole or a lie, and either way not
	 * something to make on this disk. */
	if (ext_runs(w, e, inode, &size, runs, &count) != 0 || size > w->bytes)
		return 0;
	if (size == 0u) {
		int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0644);

		if (fd < 0)
			return 0;
		(void)!fchmod(fd, (mode_t)mode);
		close(fd);
		return place(w, 0u, 0u, relative);
	}
	for (size_t i = 0u; i < count; i++) {
		uint64_t offset = runs[i].logical * e->block;
		uint64_t at = e->base + runs[i].physical * e->block;
		uint64_t piece = runs[i].count * e->block;

		if (offset >= size)
			break;
		if (piece > size - offset)
			piece = size - offset;
		if (place_piece(w, at / DISK_UNIT, piece, offset, size, relative) != 0)
			return -1;
	}
	if (w->count == first) {
		/* All holes: a file of its size and no piece. */
		int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0644);

		if (fd < 0)
			return 0;
		if (ftruncate(fd, (off_t)size) != 0) {
			close(fd);
			unlink(path);
			return 0;
		}
		(void)!fchmod(fd, (mode_t)mode);
		return close(fd);
	}
	return fill_file(w, path, relative, first, size, mode) < 0 ? -1 : 0;
}

/*
 * An ext device, FIFO or socket, which a tree the user owns cannot hold,
 * listed as text beside the tree for a person to read (goal 1), the
 * patch carrying its bytes on the disk: `devices`, or `devices.pN` for a
 * partition, a line each, its kind -- c, b, p or s -- its major:minor,
 * its mode in octal and its path. A device's number is i_block's, the old
 * 16-bit form in its first word or the new in its second, as the kernel
 * reads it.
 */
static int ext_device(walk *w, const ext *e, const uint8_t inode[128], const char *relative)
{
	unsigned kind = le16(inode) & 0xF000u;
	size_t   skip = e->prefix[0] != '\0' ? strlen(e->prefix) + 1u : 0u;
	uint32_t old = le32(inode + 40);
	uint32_t now = le32(inode + 44);
	unsigned major = old != 0u ? (old >> 8) & 0xFFu : (now & 0xFFF00u) >> 8;
	unsigned minor = old != 0u ? old & 0xFFu : (now & 0xFFu) | ((now >> 12) & 0xFFF00u);
	char     line[4300];
	int      n;

	if (w->devices < 0) {
		char   list[4400];
		size_t length = strlen(w->root);

		snprintf(list, sizeof list, "%.*s/devices%s%s", (int)(length - 6u), w->root,
		         e->prefix[0] != '\0' ? "." : "", e->prefix);
		if ((w->devices = open(list, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644)) < 0)
			return -1;
	}
	n = snprintf(line, sizeof line, "%c %u:%u %04o %s\n",
	             kind == 0x2000u ? 'c' : kind == 0x6000u ? 'b' : kind == 0x1000u ? 'p' : 's',
	             kind == 0x2000u || kind == 0x6000u ? major : 0u,
	             kind == 0x2000u || kind == 0x6000u ? minor : 0u, le16(inode) & 07777u,
	             relative + skip);
	if (n < 0 || (size_t)n >= sizeof line)
		return 0;
	return write_all(w->devices, line, (size_t)n, (uint64_t)lseek(w->devices, 0, SEEK_END));
}

/*
 * The mode of an ext directory or file the tree does not have as it is, a
 * directory there being 0755 and a file writable by the user, listed as
 * devices are: `modes`, or `modes.pN`, a line each, the mode in octal and
 * the path.
 */
static int ext_mode(walk *w, const ext *e, const uint8_t inode[128], const char *relative)
{
	unsigned kind = le16(inode) & 0xF000u;
	unsigned mode = le16(inode) & 07777u;
	size_t   skip = e->prefix[0] != '\0' ? strlen(e->prefix) + 1u : 0u;
	char     line[4300];
	int      n;

	if (!(kind == 0x4000u && mode != 0755u) && !(kind == 0x8000u && (mode & 0600u) != 0600u))
		return 0;
	if (w->modes < 0) {
		char   list[4400];
		size_t length = strlen(w->root);

		snprintf(list, sizeof list, "%.*s/modes%s%s", (int)(length - 6u), w->root,
		         e->prefix[0] != '\0' ? "." : "", e->prefix);
		if ((w->modes = open(list, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644)) < 0)
			return -1;
	}
	n = snprintf(line, sizeof line, "%04o %s\n", mode, relative + skip);
	if (n < 0 || (size_t)n >= sizeof line)
		return 0;
	return write_all(w->modes, line, (size_t)n, (uint64_t)lseek(w->modes, 0, SEEK_END));
}

/* An ext file's owner, its inode's, for owner_record. */
static int ext_owner(walk *w, const ext *e, const uint8_t inode[128], const char *relative)
{
	unsigned long uid = (unsigned long)le16(inode + 2) | (unsigned long)le16(inode + 120) << 16;
	unsigned long gid = (unsigned long)le16(inode + 24) | (unsigned long)le16(inode + 122) << 16;
	size_t        skip = e->prefix[0] != '\0' ? strlen(e->prefix) + 1u : 0u;

	return owner_record(w, e->prefix, uid, gid, relative + skip);
}

static int ext_directory(walk *w, const ext *e, uint64_t number, const char *relative,
                         unsigned depth, ext_run *runs)
{
	uint8_t  inode[128];
	uint64_t size;
	size_t   count;
	uint8_t *bytes;
	int      status = 0;

	if (depth > MAX_DEPTH || w->dirs == MAX_DIRS || ext_inode(w, e, number, inode) != 0 ||
	    (le16(inode) & 0xF000u) != 0x4000u || ext_runs(w, e, inode, &size, runs, &count) != 0 ||
	    size > EXT_MAX_DIR)
		return 0;
	for (unsigned i = 0u; i < w->dirs; i++)
		if (w->dir_extents[i] == number)
			return 0;
	w->dir_extents[w->dirs++] = number;
	if ((bytes = calloc(1u, (size_t)size + 1u)) == NULL)
		return -1;
	for (size_t i = 0u; i < count; i++) {
		uint64_t offset = runs[i].logical * e->block;
		uint64_t n = runs[i].count * e->block;

		if (offset >= size)
			continue;
		if (n > size - offset)
			n = size - offset;
		if (image_read(w, bytes + offset, (size_t)n, e->base + runs[i].physical * e->block) != 0) {
			free(bytes);
			return 0;
		}
	}
	for (uint64_t at = 0u; at + 8u <= size && status == 0;) {
		uint64_t entry = le32(bytes + at);
		unsigned length = le16(bytes + at + 4);
		size_t   name_length = bytes[at + 6];
		uint8_t  child[128];
		char     name[256];
		char     next[4096];
		char     path[8400];

		if (length < 8u || (length & 3u) != 0u || at + length > size)
			break;
		if (entry != 0u && 8u + name_length <= length &&
		    ext_name(bytes + at + 8, name_length, name, sizeof name) &&
		    /* A line's path is what follows its spaces. */
		    (name[0] != ' ' || relative[0] != '\0') &&
		    (size_t)snprintf(next, sizeof next, "%s%s%s", relative, relative[0] != '\0' ? "/" : "",
		                     name) < sizeof next &&
		    ext_inode(w, e, entry, child) == 0) {
			unsigned kind = le16(child) & 0xF000u;

			struct stat made;

			snprintf(path, sizeof path, "%s/%s", w->root, next);
			if (kind == 0x4000u) {
				if (mkdir(path, 0755) == 0)
					status = ext_directory(w, e, entry, next, depth + 1u, runs);
			} else if (kind == 0x8000u && w->count < MAX_FILES) {
				status = ext_file(w, e, child, runs, path, next);
			} else if (kind == 0xA000u) {
				ext_link(w, e, child, runs, path);
			} else if (kind == 0x2000u || kind == 0x6000u || kind == 0x1000u ||
			           kind == 0xC000u) {
				status = ext_device(w, e, child, next);
			}
			/* A device's too, though it is not in the tree: its list says
			 * what it is, this whose. */
			if (status == 0 && (lstat(path, &made) == 0 || (kind != 0x4000u && kind != 0x8000u &&
			                                               kind != 0xA000u)) &&
			    (ext_owner(w, e, child, next) != 0 || ext_mode(w, e, child, next) != 0))
				status = -1;
		}
		at += length;
	}
	free(bytes);
	return status;
}

/* A filesystem's tree, as read_fat. */
static int read_ext(walk *w, uint64_t base, const char *prefix, int *found, char *volume, size_t cap)
{
	uint8_t  super[1024];
	ext      e;
	uint64_t per_group;
	ext_run *runs;
	int      status;

	memset(&e, 0, sizeof e);
	if (w->bytes < base + 2048u || image_read(w, super, sizeof super, base + 1024u) != 0 ||
	    le16(super + 56) != 0xEF53u || le32(super + 24) > 6u)
		return 0;
	e.base             = base;
	e.block            = 1024u << le32(super + 24);
	e.wide             = (le32(super + 96) & 0x80u) != 0u;
	e.blocks           = le32(super + 4) | (e.wide ? (uint64_t)le32(super + 0x150) << 32 : 0u);
	e.inodes           = le32(super);
	e.inodes_per_group = le32(super + 40);
	e.inode_size       = le32(super + 76) >= 1u ? le16(super + 88) : 128u;
	e.descriptor_size  = e.wide && le16(super + 254) >= 32u ? le16(super + 254) : 32u;
	per_group          = le32(super + 32);
	if (e.inodes_per_group == 0u || per_group == 0u || e.inode_size < 128u || e.blocks == 0u ||
	    base % DISK_UNIT != 0u || e.blocks > (w->bytes - base) / e.block)
		return 0;
	e.groups      = (e.blocks + per_group - 1u) / per_group;
	e.descriptors = ((uint64_t)le32(super + 20) + 1u) * e.block;
	if ((runs = malloc(EXT_MAX_RUNS * sizeof *runs)) == NULL)
		return -1;
	w->unit = DISK_UNIT;
	*found = 1;
	w->dirs = 0u;
	/* Many times its blocks, for a tree of many links to the same files. */
	w->tree_blocks = 16u * e.blocks + (1u << 20);
	if (volume[0] == '\0')
		for (size_t i = 0u; i < 16u && super[120 + i] != 0u && i + 1u < cap; i++) {
			char c = (char)super[120 + i];

			volume[i]     = c >= ' ' && c <= '~' && strchr("\"\\()", c) == NULL ? c : '_';
			volume[i + 1] = '\0';
		}
	e.prefix = prefix;
	status = ext_directory(w, &e, 2u, prefix, 0u, runs);
	free(runs);
	if (w->owners >= 0 && close(w->owners) != 0)
		status = -1;
	w->owners = -1;
	if (w->devices >= 0 && close(w->devices) != 0)
		status = -1;
	if (w->modes >= 0 && close(w->modes) != 0)
		status = -1;
	w->devices = -1;
	w->modes = -1;
	return status;
}

/* --- partitions ------------------------------------------------------------ */

#define MAX_PARTITIONS 128u

/* The first sector of each partition a table in the image names, GPT's or
 * failing that MBR's, into `first`, each checked against the image; how
 * many. Their sectors are 512 bytes, as a table's are on these disks. */
static unsigned read_table(walk *w, uint64_t first[MAX_PARTITIONS])
{
	uint8_t  sector[512];
	unsigned count = 0u;

	if (w->bytes < 1024u || image_read(w, sector, sizeof sector, 0u) != 0 ||
	    sector[510] != 0x55u || sector[511] != 0xAAu)
		return 0u;
	if (sector[446 + 4] == 0xEEu) {
		uint8_t  header[512];
		uint64_t entries;
		uint32_t number;
		uint32_t size;

		if (image_read(w, header, sizeof header, 512u) != 0 ||
		    memcmp(header, "EFI PART", 8u) != 0)
			return 0u;
		entries = (uint64_t)le32(header + 72) | (uint64_t)le32(header + 76) << 32;
		number = le32(header + 80);
		size = le32(header + 84);
		if (size < 128u || size > 4096u || number > 4096u ||
		    entries > w->bytes / 512u || entries * 512u + (uint64_t)number * size > w->bytes)
			return 0u;
		for (uint32_t i = 0u; i < number && count < MAX_PARTITIONS; i++) {
			uint8_t  entry[128];
			uint64_t start;
			static const uint8_t none[16];

			if (image_read(w, entry, sizeof entry, entries * 512u + (uint64_t)i * size) != 0)
				break;
			if (memcmp(entry, none, sizeof none) == 0)
				continue;
			start = (uint64_t)le32(entry + 32) | (uint64_t)le32(entry + 36) << 32;
			if (start != 0u && start < w->bytes / 512u)
				first[count++] = start;
		}
		return count;
	}
	for (unsigned i = 0u; i < 4u; i++) {
		const uint8_t *entry = sector + 446 + 16u * i;
		uint64_t       start = le32(entry + 8);

		if (entry[4] != 0u && start != 0u && start < w->bytes / 512u)
			first[count++] = start;
	}
	return count;
}

/* Each FAT partition's tree, under pN of files/, N its place in the table.
 * What is in a partition this cannot read is the diff's, like the table. */
static int read_partitions(walk *w, char *volume, size_t cap)
{
	uint64_t first[MAX_PARTITIONS];
	unsigned count = read_table(w, first);

	for (unsigned i = 0u; i < count; i++) {
		char prefix[16];
		char path[4300];
		int  found = 0;

		snprintf(prefix, sizeof prefix, "p%u", i + 1u);
		snprintf(path, sizeof path, "%s/%s", w->root, prefix);
		if (mkdir(path, 0755) != 0)
			return -1;
		if (read_fat(w, first[i] * 512u, prefix, &found, volume, cap) != 0 ||
		    (!found && read_ext(w, first[i] * 512u, prefix, &found, volume, cap) != 0))
			return -1;
		if (!found)
			rmdir(path);
	}
	return 0;
}

/* --- the disk, described ---------------------------------------------------- */

/* An ext superblock's feature bits, by mke2fs's names: what `-O` takes.
 * Bits that say a state rather than a choice -- needs_recovery, a journal
 * device, orphan_present -- are no part of a description. */
typedef struct ext_feature {
	unsigned    word;   /* 0 compat, 1 incompat, 2 ro_compat */
	uint32_t    bit;
	const char *name;
} ext_feature;

static const ext_feature ext_features[] = {
	{ 0, 0x0001u, "dir_prealloc" }, { 0, 0x0002u, "imagic_inodes" },
	{ 0, 0x0004u, "has_journal" }, { 0, 0x0008u, "ext_attr" },
	{ 0, 0x0010u, "resize_inode" }, { 0, 0x0020u, "dir_index" },
	{ 0, 0x0200u, "sparse_super2" }, { 0, 0x0400u, "fast_commit" },
	{ 0, 0x0800u, "stable_inodes" }, { 0, 0x1000u, "orphan_file" },
	{ 1, 0x0002u, "filetype" }, { 1, 0x0010u, "meta_bg" }, { 1, 0x0040u, "extent" },
	{ 1, 0x0080u, "64bit" }, { 1, 0x0100u, "mmp" }, { 1, 0x0200u, "flex_bg" },
	{ 1, 0x0400u, "ea_inode" }, { 1, 0x2000u, "metadata_csum_seed" },
	{ 1, 0x4000u, "large_dir" }, { 1, 0x8000u, "inline_data" }, { 1, 0x10000u, "encrypt" },
	{ 1, 0x20000u, "casefold" },
	{ 2, 0x0001u, "sparse_super" }, { 2, 0x0002u, "large_file" }, { 2, 0x0008u, "huge_file" },
	{ 2, 0x0010u, "uninit_bg" }, { 2, 0x0020u, "dir_nlink" }, { 2, 0x0040u, "extra_isize" },
	{ 2, 0x0100u, "quota" }, { 2, 0x0200u, "bigalloc" }, { 2, 0x0400u, "metadata_csum" },
	{ 2, 0x2000u, "project" }, { 2, 0x8000u, "verity" },
};

/* A label of `n` bytes as a spec's string: its trailing spaces and NULs
 * gone, and "" where anything in it is not plain printable ASCII or a
 * quote, which a description cannot carry. */
static void plain_label(const uint8_t *from, size_t n, char *out, size_t cap)
{
	size_t length = n;

	while (length > 0u && (from[length - 1u] == ' ' || from[length - 1u] == '\0'))
		length--;
	out[0] = '\0';
	if (length >= cap)
		return;
	for (size_t i = 0u; i < length; i++)
		if (from[i] < 0x20u || from[i] > 0x7eu || from[i] == '"' || from[i] == '\\')
			return;
	memcpy(out, from, length);
	out[length] = '\0';
}

typedef struct described {
	uint64_t first;     /* sector */
	uint64_t sectors;
	char     type[8];   /* the spec's word */
	int      active;
	char     name[37];
} described;

static const char *type_of_dos(uint8_t code)
{
	switch (code) {
	case 0xefu: return "efi";
	case 0x01u: case 0x04u: case 0x06u: case 0x0bu: case 0x0cu: case 0x0eu: return "fat";
	case 0x82u: return "swap";
	default:    return "linux";
	}
}

static const char *type_of_gpt(const uint8_t g[16])
{
	/* Each GUID as GPT holds it, the first three fields little endian. */
	static const struct { uint8_t guid[16]; const char *type; } known[] = {
		{ { 0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11, 0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b }, "efi" },
		{ { 0xa2, 0xa0, 0xd0, 0xeb, 0xe5, 0xb9, 0x33, 0x44, 0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7 }, "fat" },
		{ { 0x48, 0x61, 0x68, 0x21, 0x49, 0x64, 0x6f, 0x6e, 0x74, 0x4e, 0x65, 0x65, 0x64, 0x45, 0x46, 0x49 }, "bios" },
		{ { 0x6d, 0xfd, 0x57, 0x06, 0xab, 0xa4, 0xc4, 0x43, 0x84, 0xe5, 0x09, 0x33, 0xc8, 0x4b, 0x4f, 0x4f }, "swap" },
	};

	for (unsigned i = 0u; i < sizeof known / sizeof known[0]; i++)
		if (memcmp(g, known[i].guid, 16u) == 0)
			return known[i].type;
	return "linux";
}

/* The table again, as a description wants it: each partition read_table
 * counted, in its order, so its N is files/pN's. */
static unsigned describe_table(walk *w, described *out, int *gpt, uint8_t code[440])
{
	uint8_t  sector[512];
	unsigned count = 0u;

	*gpt = 0;
	if (image_read(w, sector, sizeof sector, 0u) != 0)
		return 0u;
	memcpy(code, sector, 440u);
	if (sector[446 + 4] == 0xEEu) {
		uint8_t  header[512];
		uint64_t entries;
		uint32_t number, size;

		*gpt = 1;
		if (image_read(w, header, sizeof header, 512u) != 0)
			return 0u;
		entries = (uint64_t)le32(header + 72) | (uint64_t)le32(header + 76) << 32;
		number = le32(header + 80);
		size = le32(header + 84);
		for (uint32_t i = 0u; i < number && count < MAX_PARTITIONS; i++) {
			uint8_t              entry[128];
			static const uint8_t none[16];
			uint64_t             start, last;
			described           *d = &out[count];

			if (image_read(w, entry, sizeof entry, entries * 512u + (uint64_t)i * size) != 0)
				break;
			if (memcmp(entry, none, sizeof none) == 0)
				continue;
			start = (uint64_t)le32(entry + 32) | (uint64_t)le32(entry + 36) << 32;
			last = (uint64_t)le32(entry + 40) | (uint64_t)le32(entry + 44) << 32;
			if (start == 0u || start >= w->bytes / 512u)
				continue;
			d->first = start;
			d->sectors = last >= start ? last - start + 1u : 0u;
			snprintf(d->type, sizeof d->type, "%s", type_of_gpt(entry));
			d->active = (entry[48] & 0x04u) != 0u;
			for (unsigned k = 0u; k < 36u; k++) {
				unsigned c = entry[56 + 2u * k] | (unsigned)entry[57 + 2u * k] << 8;

				d->name[k] = c >= 0x20u && c < 0x7fu && c != '"' && c != '\\' ? (char)c : '\0';
				if (c == 0u || d->name[k] == '\0')
					break;
			}
			count++;
		}
		return count;
	}
	for (unsigned i = 0u; i < 4u; i++) {
		const uint8_t *entry = sector + 446 + 16u * i;
		uint64_t       start = le32(entry + 8);
		described     *d = &out[count];

		if (entry[4] == 0u || start == 0u || start >= w->bytes / 512u)
			continue;
		d->first = start;
		d->sectors = le32(entry + 12);
		snprintf(d->type, sizeof d->type, "%s", type_of_dos(entry[4]));
		d->active = entry[0] == 0x80u;
		count++;
	}
	return count;
}

/* `disk.conf` beside a partitioned disk's collection: a (disk ...) that
 * `hull disk write` projects at any size -- its table's kind, each
 * partition's type, flag, name and filesystem, an ext one's features and
 * a label, the tree files/pN, the first sector's code as boot.bin -- so
 * the files are a disk again on a drive of another size. Equivalent, not
 * exact: the exact disk is `hull media export`'s. A partition this could
 * not read is described empty, and says so. */
static int describe_disk(walk *w, const char *dir, char *detail, size_t cap)
{
	static described parts[MAX_PARTITIONS];
	uint64_t         first[MAX_PARTITIONS];
	uint8_t          code[440];
	static const uint8_t no_code[440];
	char             path[4400];
	unsigned         count;
	int              gpt;
	FILE            *file;

	/* The table's own checks are read_table's: a header it refuses may name
	 * billions of entries. */
	if (read_table(w, first) == 0u)
		return 0;
	memset(parts, 0, sizeof parts);   /* the disk described before this one's */
	count = describe_table(w, parts, &gpt, code);
	if (count == 0u || count > (gpt ? 16u : 4u))
		return 0;
	if (memcmp(code, no_code, sizeof code) != 0) {
		int fd;

		snprintf(path, sizeof path, "%s/boot.bin", dir);
		if ((fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644)) < 0 ||
		    write_all(fd, code, sizeof code, 0u) != 0) {
			if (fd >= 0)
				close(fd);
			return fail(detail, cap, path, strerror(errno));
		}
		close(fd);
	}
	snprintf(path, sizeof path, "%s/disk.conf", dir);
	if ((file = fopen(path, "we")) == NULL)
		return fail(detail, cap, path, strerror(errno));
	fprintf(file, "; This disk described, for `hull disk write disk.conf DRIVE` at any size.\n"
	        "; The exact disk is `hull media export` of this directory.\n"
	        "(disk\n  (label %s)\n", gpt ? "gpt" : "dos");
	if (memcmp(code, no_code, sizeof code) != 0)
		fprintf(file, "  (boot \"boot.bin\")\n");
	fprintf(file, "  (partitions");
	for (unsigned i = 0u; i < count; i++) {
		const described *d = &parts[i];
		uint8_t          super[1024];
		char             label[40] = "";
		char             tree[64];
		struct stat      st;
		int              read_tree;
		int              ext = 0;

		snprintf(tree, sizeof tree, "files/p%u", i + 1u);
		snprintf(path, sizeof path, "%s/%s", dir, tree);
		read_tree = stat(path, &st) == 0 && S_ISDIR(st.st_mode);
		if (image_read(w, super, sizeof super, d->first * 512u + 1024u) == 0 &&
		    super[56] == 0x53u && super[57] == 0xefu)
			ext = 1;
		if (!read_tree)
			fprintf(file, "\n    ; partition %u's filesystem was not read: written empty", i + 1u);
		fprintf(file, "\n    (partition");
		if (d->name[0] != '\0')
			fprintf(file, " (name \"%s\")", d->name);
		if (i + 1u == count)
			fprintf(file, " (size \"rest\")");
		else
			fprintf(file, " (size \"%" PRIu64 "K\")", (d->sectors * 512u + 1023u) / 1024u);
		fprintf(file, " (type %s)", d->type);
		if (d->active)
			fprintf(file, " (active true)");
		if (ext && read_tree) {
			uint32_t word[3] = { le32(super + 0x5c), le32(super + 0x60), le32(super + 0x64) };
			int      journal = (word[0] & 0x4u) != 0u;
			int      four = (word[1] & 0x2c0u) != 0u || (word[2] & 0x400u) != 0u;

			fprintf(file, "\n               (filesystem %s) (features \"none\"",
			        four ? "ext4" : journal ? "ext3" : "ext2");
			for (unsigned k = 0u; k < sizeof ext_features / sizeof ext_features[0]; k++)
				if (word[ext_features[k].word] & ext_features[k].bit)
					fprintf(file, " \"%s\"", ext_features[k].name);
			fprintf(file, ")");
			plain_label(super + 0x78, 16u, label, sizeof label);
		} else if (read_tree) {
			uint8_t boot[512];

			fprintf(file, "\n               (filesystem vfat)");
			if (image_read(w, boot, sizeof boot, d->first * 512u) == 0)
				plain_label(memcmp(boot + 0x52, "FAT32", 5u) == 0 ? boot + 0x47 : boot + 0x2b, 11u,
				            label, sizeof label);
			if (strcmp(label, "NO NAME") == 0)
				label[0] = '\0';
			snprintf(path, sizeof path, "%s/%s/LDLINUX.SYS", dir, tree);
			if (access(path, F_OK) == 0)
				fprintf(file, " (loader syslinux)");
			else if (snprintf(path, sizeof path, "%s/%s/ldlinux.sys", dir, tree) > 0 &&
			         access(path, F_OK) == 0)
				fprintf(file, " (loader syslinux)");
		} else {
			fprintf(file, " (filesystem none)");
		}
		if (label[0] != '\0')
			fprintf(file, " (volume \"%s\")", label);
		if (read_tree)
			fprintf(file, " (source \"dir:./%s\")", tree);
		/* What the tree on disk cannot say, where there is any. */
		for (unsigned k = 0u; read_tree && ext && k < 3u; k++) {
			static const char *const lists[] = { "owners", "modes", "devices" };

			snprintf(path, sizeof path, "%s/%s.p%u", dir, lists[k], i + 1u);
			if (access(path, F_OK) == 0)
				fprintf(file, "\n               (%s \"%s.p%u\")", lists[k], lists[k], i + 1u);
		}
		fprintf(file, ")");
	}
	fprintf(file, "))\n");
	if (fclose(file) != 0)
		return fail(detail, cap, path, strerror(errno));
	return 0;
}

/* --- reassembly ----------------------------------------------------------- */

/* media.conf's bytes, sha256 and regions digest, by the text this file
 * wrote and any readable form as near it as a hand might: (bytes N),
 * (sha256 "H"), (regions "H"). Either digest may be absent, `sha` or
 * `regions` then "", not both. */
static int read_conf(const char *dir, uint64_t *bytes, char sha[65], unsigned *unit, int *sparse,
                     char regions[65])
{
	char    path[4300];
	static char text[65536];
	int     fd;
	ssize_t got;
	const char *at;

	snprintf(path, sizeof path, "%s/media.conf", dir);
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return -1;
	got = read(fd, text, sizeof text - 1u);
	close(fd);
	if (got <= 0)
		return -1;
	text[got] = '\0';
	/* A raw dump's entry comes last, and in it are its files' names, which
	 * may hold any of the words looked for here. */
	if ((at = strstr(text, "(raw ")) != NULL)
		text[at - text] = '\0';
	if ((at = strstr(text, "(bytes ")) == NULL || sscanf(at, "(bytes %" SCNu64 ")", bytes) != 1)
		return -1;
	sha[0] = regions[0] = '\0';
	if ((at = strstr(text, "(sha256 \"")) != NULL &&
	    (sscanf(at, "(sha256 \"%64[0-9a-f]\")", sha) != 1 || strlen(sha) != 64u))
		return -1;
	if ((at = strstr(text, "(regions \"")) != NULL &&
	    (sscanf(at, "(regions \"%64[0-9a-f]\")", regions) != 1 || strlen(regions) != 64u))
		return -1;
	/* (region N), the bytes a region is: this file's alone, so far. */
	if ((at = strstr(text, "(region ")) != NULL) {
		uint64_t size;

		if (sscanf(at, "(region %" SCNu64 ")", &size) != 1 || size != REGION)
			return -1;
	}
	*sparse = strstr(text, "(sparse true)") != NULL;
	*unit = SECTOR;
	if ((at = strstr(text, "(unit ")) != NULL &&
	    (sscanf(at, "(unit %u)", unit) != 1 || *unit == 0u || *unit > SECTOR * 2u))
		return -1;
	return sha[0] != '\0' || regions[0] != '\0' ? 0 : -1;
}

/* A line of layout.conf, `SECTOR SIZE [@OFFSET/TOTAL] PATH`, read in
 * place into `out`, its path pointing into `line`: 0, or -1 where it is no
 * file of a disc `bytes` long in sectors of `unit`. */
static int layout_line(char *line, uint64_t bytes, unsigned unit, placed *out)
{
	size_t n = strlen(line);
	int    used = 0;
	int    more = 0;

	if (n > 0u && line[n - 1u] == '\n')
		line[n - 1u] = '\0';
	out->offset = 0u;
	if (sscanf(line, "%" SCNu64 " %" SCNu64 " %n", &out->sector, &out->size, &used) != 2 || used == 0)
		return -1;
	out->total = out->size;
	/* A piece of a fragmented file: @OFFSET/TOTAL before its path. */
	if (line[used] == '@') {
		if (sscanf(line + used, "@%" SCNu64 "/%" SCNu64 " %n", &out->offset, &out->total, &more) != 2 ||
		    more == 0 || out->offset + out->size > out->total)
			return -1;
		used += more;
	}
	if (!plain_path(line + used) || out->sector > bytes / unit || out->sector * unit + out->size > bytes)
		return -1;
	out->path = line + used;
	return 0;
}

/* layout.conf's files placed on `fd`, already `bytes` long and empty. */
static int place_files(const char *dir, int fd, uint64_t bytes, unsigned unit, char *detail,
                       size_t cap)
{
	static uint8_t buffer[COPY_BYTES];
	char           path[4300];
	char           line[4400];
	FILE          *layout;
	int            status = 0;

	snprintf(path, sizeof path, "%s/layout.conf", dir);
	if ((layout = fopen(path, "re")) == NULL)
		return fail(detail, cap, "the collection's layout.conf cannot be read", strerror(errno));
	while (status == 0 && fgets(line, sizeof line, layout) != NULL) {
		placed   piece;
		uint64_t sector, size, offset, total;
		char     file[8800];
		int      in;
		uint64_t done = 0u;
		struct stat st;

		if (layout_line(line, bytes, unit, &piece) != 0) {
			status = fail(detail, cap, "a line of layout.conf is not a file on this disc", line);
			break;
		}
		sector = piece.sector;
		size = piece.size;
		offset = piece.offset;
		total = piece.total;
		snprintf(file, sizeof file, "%s/files/%s", dir, piece.path);
		if ((in = open(file, O_RDONLY | O_CLOEXEC | O_NOFOLLOW)) < 0) {
			status = fail(detail, cap, file, strerror(errno));
			break;
		}
		/* Longer would pass the hash, its tail never read, and an edit
		 * nothing reassembles should not read as an intact disc. */
		if (fstat(in, &st) != 0 || (uint64_t)st.st_size != total) {
			status = fail(detail, cap, "a file is not the size the layout says", file);
			close(in);
			break;
		}
		while (done < size && status == 0) {
			size_t n2 = size - done < sizeof buffer ? (size_t)(size - done) : sizeof buffer;

			if (read_all(in, buffer, n2, offset + done) != 0 ||
			    write_all(fd, buffer, n2, sector * unit + done) != 0)
				status = fail(detail, cap, "a file is shorter than the layout says", file);
			done += n2;
		}
		close(in);
	}
	fclose(layout);
	return status;
}

/* quirks/sectors/ laid over what the files gave. */
static int apply_quirks(const char *dir, int fd, uint64_t bytes, unsigned unit, char *detail,
                        size_t cap)
{
	static uint8_t buffer[COPY_BYTES];
	char           path[4300];
	DIR           *runs;
	struct dirent *entry;
	int            status = 0;

	snprintf(path, sizeof path, "%s/quirks/sectors", dir);
	if ((runs = opendir(path)) == NULL)
		return errno == ENOENT ? 0 : fail(detail, cap, path, strerror(errno));
	while (status == 0 && (entry = readdir(runs)) != NULL) {
		uint64_t sector;
		int      used = 0;
		char     file[4700];
		int      in;
		uint64_t at;
		ssize_t  got;

		if (entry->d_name[0] == '.')
			continue;
		if (sscanf(entry->d_name, "0x%" SCNx64 ".raw%n", &sector, &used) != 1 ||
		    entry->d_name[used] != '\0' || sector > bytes / unit) {
			status = fail(detail, cap, "a file in quirks/sectors is no run of this disc",
			              entry->d_name);
			break;
		}
		snprintf(file, sizeof file, "%s/%s", path, entry->d_name);
		if ((in = open(file, O_RDONLY | O_CLOEXEC | O_NOFOLLOW)) < 0) {
			status = fail(detail, cap, file, strerror(errno));
			break;
		}
		at = sector * unit;
		while (status == 0 && (got = read(in, buffer, sizeof buffer)) > 0) {
			if (at + (uint64_t)got > bytes || write_all(fd, buffer, (size_t)got, at) != 0)
				status = fail(detail, cap, "a run in quirks/sectors passes the disc's end",
				              entry->d_name);
			at += (uint64_t)got;
		}
		close(in);
	}
	closedir(runs);
	return status;
}

static int hash_fd(int fd, uint64_t bytes, char out[65])
{
	static uint8_t buffer[COPY_BYTES];
	hull_sha256    h;
	uint8_t        digest[32];
	uint64_t       done = 0u;

	hull_sha256_init(&h);
	while (done < bytes) {
		size_t n = bytes - done < sizeof buffer ? (size_t)(bytes - done) : sizeof buffer;

		if (read_all(fd, buffer, n, done) != 0)
			return -1;
		hull_sha256_update(&h, buffer, n);
		done += n;
	}
	hull_sha256_final(&h, digest);
	hull_sha256_hex(digest, out);
	return 0;
}

/*
 * A virtual machine's disk is mostly holes: 128 GiB holding 100 MB is
 * usual, and a SHA-256 of it reads every zero. So a sparse image's digest
 * is over what it holds: each non-zero block of SPARSE_BLOCK bytes with its
 * offset, then the size. That is the same whether the zeros are holes or
 * were written, so reassembly gives the same digest however it lays them
 * out, and it is no plain sha256, which media.conf's (sparse true) says.
 */
#define SPARSE_BLOCK 4096u

static void le64_of(uint64_t value, uint8_t out[8])
{
	for (unsigned i = 0u; i < 8u; i++)
		out[i] = (uint8_t)(value >> (8u * i));
}

/* The next offset from `at` where `fd` may hold data, or `bytes` if none.
 * A filesystem without SEEK_DATA says everything is data, which is right. */
static uint64_t next_data(int fd, uint64_t at, uint64_t bytes)
{
	off_t found = lseek(fd, (off_t)at, SEEK_DATA);

	return found < 0 ? (errno == ENXIO ? bytes : at) : (uint64_t)found;
}

/* The disk being taken apart, from its file or through its reader. */
static int image_read(const walk *w, void *to, size_t n, uint64_t at)
{
	return w->reader != NULL ? w->reader->read(w->reader->context, to, n, at) :
	       read_all(w->image, to, n, at);
}

static uint64_t image_data(const walk *w, uint64_t at)
{
	return w->reader != NULL ? w->reader->data(w->reader->context, at, w->bytes) :
	       next_data(w->image, at, w->bytes);
}

/* --- regions: the disk's digest by the MiB (format 2) --------------------- */

/*
 * One sha256 of a whole disk is a read of the whole disk, and so is
 * checking it: a taking that redoes only what the guest wrote could never
 * say the new collection's. So the disk is hashed by the region as well:
 * regions.conf a line for each region that is not all zeros, its offset
 * and its bytes' sha256, and media.conf's (regions H) that file's sha256
 * -- each line checkable with dd and sha256sum, and a taking rehashing the
 * regions it rewrote and keeping the other lines. All zeros is no line,
 * whether holes or written, so a sparse disk's file is as short as its
 * data.
 */
static int regions_add(regions *r, uint64_t at, const char sha[65])
{
	if (r->count == r->room) {
		size_t  room = r->room != 0u ? 2u * r->room : 256u;
		region *grown = realloc(r->list, room * sizeof *grown);

		if (grown == NULL)
			return -1;
		r->list = grown;
		r->room = room;
	}
	r->list[r->count].at = at;
	memcpy(r->list[r->count].sha, sha, 65u);
	r->count++;
	return 0;
}

static void regions_free(regions *r)
{
	free(r->list);
	memset(r, 0, sizeof *r);
}

/* A reader of a disk for region_digests: read `n` at `at`, and the next
 * offset from `at` that may hold anything but zeros. */
typedef struct disk_reader {
	int      (*read)(void *context, void *to, size_t n, uint64_t at);
	uint64_t (*data)(void *context, uint64_t at, uint64_t bytes);
	void      *context;
} disk_reader;

/* The region at `at`, `n` bytes, hashed into `sha`; "" where all zeros. */
static int region_digest(const disk_reader *d, uint8_t *buffer, uint64_t at, size_t n, char sha[65])
{
	static const uint8_t zero[SPARSE_BLOCK];
	hull_sha256          h;
	uint8_t              digest[32];
	size_t               i;

	if (d->read(d->context, buffer, n, at) != 0)
		return -1;
	for (i = 0u; i < n; i += SPARSE_BLOCK)
		if (memcmp(buffer + i, zero, n - i < SPARSE_BLOCK ? n - i : SPARSE_BLOCK) != 0)
			break;
	sha[0] = '\0';
	if (i >= n)
		return 0;
	hull_sha256_init(&h);
	hull_sha256_update(&h, buffer, n);
	hull_sha256_final(&h, digest);
	hull_sha256_hex(digest, sha);
	return 0;
}

/* A disk's digests in one read: its whole one into `sha` where not NULL --
 * a plain sha256, or hash_sparse()'s where `sparse` -- and its regions
 * into `out` where not NULL. Only what `d` says may hold data is read
 * where the whole digest does not need every byte. */
static int disk_digests(const disk_reader *d, uint64_t bytes, int sparse, char sha[65], regions *out)
{
	static const uint8_t zero[SPARSE_BLOCK];
	uint8_t             *buffer = malloc(REGION);
	hull_sha256          h;
	uint8_t              digest[32];
	uint8_t              offset[8];
	uint64_t             at = 0u;
	int                  every = sha != NULL && !sparse;

	if (buffer == NULL)
		return -1;
	hull_sha256_init(&h);
	for (;;) {
		size_t n;
		char   region_sha[65];

		if (!every)
			at = d->data(d->context, at, bytes);
		if (at >= bytes)
			break;
		at -= at % REGION;
		n = bytes - at < REGION ? (size_t)(bytes - at) : REGION;
		if (d->read(d->context, buffer, n, at) != 0) {
			free(buffer);
			return -1;
		}
		if (every) {
			hull_sha256_update(&h, buffer, n);
		} else if (sha != NULL) {
			for (size_t i = 0u; i < n; i += SPARSE_BLOCK) {
				size_t piece = n - i < SPARSE_BLOCK ? n - i : SPARSE_BLOCK;

				if (memcmp(buffer + i, zero, piece) != 0) {
					le64_of(at + i, offset);
					hull_sha256_update(&h, offset, sizeof offset);
					hull_sha256_update(&h, buffer + i, piece);
				}
			}
		}
		if (out != NULL) {
			size_t i;

			for (i = 0u; i < n; i += SPARSE_BLOCK)
				if (memcmp(buffer + i, zero, n - i < SPARSE_BLOCK ? n - i : SPARSE_BLOCK) != 0)
					break;
			if (i < n) {
				hull_sha256 r;

				hull_sha256_init(&r);
				hull_sha256_update(&r, buffer, n);
				hull_sha256_final(&r, digest);
				hull_sha256_hex(digest, region_sha);
				if (regions_add(out, at, region_sha) != 0) {
					free(buffer);
					return -1;
				}
			}
		}
		at += n;
	}
	free(buffer);
	if (sha != NULL) {
		if (sparse) {
			le64_of(bytes, offset);
			hull_sha256_update(&h, offset, sizeof offset);
		}
		hull_sha256_final(&h, digest);
		hull_sha256_hex(digest, sha);
	}
	return 0;
}

/* regions.conf's text of `r`, and its sha256 into `top`. */
static char *regions_text(const regions *r, size_t *length, char top[65])
{
	size_t      room = r->count * 84u + 1u;
	char       *text = malloc(room);
	size_t      used = 0u;
	hull_sha256 h;
	uint8_t     digest[32];

	if (text == NULL)
		return NULL;
	for (size_t i = 0u; i < r->count; i++)
		used += (size_t)snprintf(text + used, room - used, "0x%" PRIX64 " %s\n", r->list[i].at,
		                         r->list[i].sha);
	hull_sha256_init(&h);
	hull_sha256_update(&h, (const uint8_t *)text, used);
	hull_sha256_final(&h, digest);
	hull_sha256_hex(digest, top);
	*length = used;
	return text;
}

static int regions_write(const char *dir, const regions *r, char top[65])
{
	char   path[4300];
	size_t length;
	char  *text = regions_text(r, &length, top);
	int    fd;
	int    status;

	if (text == NULL)
		return -1;
	snprintf(path, sizeof path, "%s/regions.conf", dir);
	if ((fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644)) < 0) {
		free(text);
		return -1;
	}
	status = write_all(fd, text, length, 0u);
	free(text);
	return close(fd) == 0 ? status : -1;
}

/* regions.conf read into `out`, held to `top` first: a line a taking keeps
 * is trusted, so the file is the one media.conf names or nothing. */
static int regions_read(const char *dir, const char top[65], uint64_t bytes, regions *out)
{
	char        path[4300];
	struct stat st;
	char       *text;
	int         fd;
	hull_sha256 h;
	uint8_t     digest[32];
	char        got[65];
	char       *line;
	uint64_t    last = 0u;

	snprintf(path, sizeof path, "%s/regions.conf", dir);
	if ((fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW)) < 0)
		return -1;
	if (fstat(fd, &st) != 0 || st.st_size > (off_t)(bytes / REGION + 1u) * 84 ||
	    (text = malloc((size_t)st.st_size + 1u)) == NULL) {
		close(fd);
		return -1;
	}
	if (st.st_size != 0 && read_all(fd, text, (size_t)st.st_size, 0u) != 0) {
		close(fd);
		free(text);
		return -1;
	}
	close(fd);
	text[st.st_size] = '\0';
	hull_sha256_init(&h);
	hull_sha256_update(&h, (const uint8_t *)text, (size_t)st.st_size);
	hull_sha256_final(&h, digest);
	hull_sha256_hex(digest, got);
	if (strcmp(got, top) != 0) {
		free(text);
		return -1;
	}
	for (line = text; *line != '\0';) {
		char    *end = strchr(line, '\n');
		uint64_t at;
		char     sha[65];
		int      used = 0;

		if (end == NULL)
			break;
		*end = '\0';
		if (sscanf(line, "0x%" SCNx64 " %64[0-9a-f]%n", &at, sha, &used) != 2 ||
		    line[used] != '\0' || strlen(sha) != 64u || at % REGION != 0u || at >= bytes ||
		    (out->count != 0u && at <= last) || regions_add(out, at, sha) != 0) {
			free(text);
			return -1;
		}
		last = at;
		line = end + 1;
	}
	{
		int whole = *line == '\0';

		free(text);
		return whole ? 0 : -1;
	}
}

/* The disk `d` hashed by the region and held to `top`, and in the same
 * read to `whole`, its whole digest (sparse where `sparse`), where not
 * NULL: 0, or -1 with why. */
static int regions_check(const disk_reader *d, uint64_t bytes, const char top[65], const char *whole,
                         int sparse, const regions *listed, char *detail, size_t cap)
{
	regions r = { 0 };
	char    got[65];
	char    sha[65];
	size_t  length;
	char   *text;

	if (disk_digests(d, bytes, sparse, whole != NULL ? sha : NULL, &r) != 0) {
		regions_free(&r);
		return fail(detail, cap, "the disc cannot be read back", strerror(errno));
	}
	text = regions_text(&r, &length, got);
	if (text == NULL) {
		regions_free(&r);
		return fail(detail, cap, "out of memory", NULL);
	}
	free(text);
	if (strcmp(got, top) != 0) {
		/* Where, by regions.conf: the first region the two disagree on,
		 * for dd and sha256sum to look at. */
		size_t i = 0u, j = 0u;

		while (listed != NULL && (i < r.count || j < listed->count)) {
			const region *a = i < r.count ? &r.list[i] : NULL;
			const region *b = j < listed->count ? &listed->list[j] : NULL;

			if (a != NULL && b != NULL && a->at == b->at && strcmp(a->sha, b->sha) == 0) {
				i++;
				j++;
				continue;
			}
			if (b == NULL || (a != NULL && a->at < b->at))
				snprintf(detail, cap, "the collection no longer gives its disc: its region at "
				         "0x%" PRIX64 " is not all zeros, as regions.conf has it", a->at);
			else if (a == NULL || b->at < a->at)
				snprintf(detail, cap, "the collection no longer gives its disc: its region at "
				         "0x%" PRIX64 " is all zeros, where regions.conf has %s", b->at, b->sha);
			else
				snprintf(detail, cap, "the collection no longer gives its disc: its region at "
				         "0x%" PRIX64 " hashes to %s, where regions.conf has %s", a->at, a->sha,
				         b->sha);
			regions_free(&r);
			return -1;
		}
		regions_free(&r);
		snprintf(detail, cap, "the collection no longer gives its disc: its regions hash to %s, "
		         "and %s was taken", got, top);
		return -1;
	}
	regions_free(&r);
	if (whole != NULL && strcmp(sha, whole) != 0) {
		snprintf(detail, cap, "the collection no longer gives its disc: sha256 %s, and %s was "
		         "imported", sha, whole);
		return -1;
	}
	return 0;
}

static int fd_read(void *context, void *to, size_t n, uint64_t at)
{
	return read_all(*(const int *)context, to, n, at);
}

static uint64_t fd_data(void *context, uint64_t at, uint64_t bytes)
{
	return next_data(*(const int *)context, at, bytes);
}

static int walk_read(void *context, void *to, size_t n, uint64_t at)
{
	return image_read(context, to, n, at);
}

static uint64_t walk_data(void *context, uint64_t at, uint64_t bytes)
{
	(void)bytes;
	return image_data(context, at);
}

/* --- a raw dump ------------------------------------------------------------ */

/*
 * A CD's data sector, Mode 1, is 2352 bytes around its 2048 (ECMA-130):
 * twelve of sync, a header of its address, the data, an EDC over those,
 * eight zeros, and the Reed-Solomon P and Q parity of annex A. All of it
 * but the data follows from the data and the address, so none of it need
 * be kept where it is what it should be.
 */
#define RAW_SECTOR 2352u
#define RAW_DATA   16u
#define MSF_LEAD   150u   /* sector 0 is 00:02:00 */

#define MAX_TRACKS 99u

typedef struct raw_track {
	unsigned number;
	unsigned part;    /* the sheet's file it is in */
	uint64_t at;      /* in the dump, its INDEX 01 */
	uint64_t bytes;
	int      audio;
} raw_track;

/* A sheet of several files, a track each as a Redump set has them, is one
 * dump of them end to end, each file a part of it. */
typedef struct raw_part {
	char     name[256];
	uint64_t bytes;
} raw_part;

typedef struct raw_disc {
	uint64_t  bytes;
	uint64_t  data_sectors;
	char      sha[65];
	raw_track tracks[MAX_TRACKS];
	unsigned  count;
	raw_part  parts[MAX_TRACKS];
	unsigned  part_count;
} raw_disc;

static uint32_t edc_table[256];
static uint8_t  gf_forward[256];
static uint8_t  gf_backward[256];

static void tables(void)
{
	for (unsigned i = 0u; i < 256u; i++) {
		uint32_t edc = i;
		unsigned next = (i << 1) ^ ((i & 0x80u) != 0u ? 0x11Du : 0u);

		for (unsigned bit = 0u; bit < 8u; bit++)
			edc = (edc >> 1) ^ ((edc & 1u) != 0u ? 0xD8018001u : 0u);
		edc_table[i]   = edc;
		gf_forward[i]  = (uint8_t)next;
		gf_backward[i ^ (next & 0xFFu)] = (uint8_t)i;
	}
}

static void ecc_block(const uint8_t *from, unsigned major_count, unsigned minor_count,
                      unsigned major_mult, unsigned minor_step, uint8_t *to)
{
	unsigned size = major_count * minor_count;

	for (unsigned major = 0u; major < major_count; major++) {
		unsigned index = (major >> 1) * major_mult + (major & 1u);
		uint8_t  a = 0u;
		uint8_t  b = 0u;

		for (unsigned minor = 0u; minor < minor_count; minor++) {
			uint8_t byte = from[index];

			index += minor_step;
			if (index >= size)
				index -= size;
			a = (uint8_t)(a ^ byte);
			b = (uint8_t)(b ^ byte);
			a = gf_forward[a];
		}
		a = gf_backward[gf_forward[a] ^ b];
		to[major] = a;
		to[major + major_count] = (uint8_t)(a ^ b);
	}
}

/* The Mode 1 sector `sector` around its 2048 bytes of `data`. */
static void make_sector(uint8_t *raw, const uint8_t *data, uint64_t sector)
{
	uint64_t address = sector + MSF_LEAD;
	unsigned minute = (unsigned)(address / 4500u);
	unsigned second = (unsigned)(address / 75u % 60u);
	unsigned frame  = (unsigned)(address % 75u);
	uint32_t edc = 0u;

	memset(raw, 0, RAW_SECTOR);
	memset(raw + 1, 0xFF, 10u);
	raw[12] = (uint8_t)(minute / 10u << 4 | minute % 10u);
	raw[13] = (uint8_t)(second / 10u << 4 | second % 10u);
	raw[14] = (uint8_t)(frame / 10u << 4 | frame % 10u);
	raw[15] = 1u;
	memcpy(raw + RAW_DATA, data, SECTOR);
	for (unsigned i = 0u; i < 2064u; i++)
		edc = (edc >> 8) ^ edc_table[(edc ^ raw[i]) & 0xFFu];
	raw[2064] = (uint8_t)edc;
	raw[2065] = (uint8_t)(edc >> 8);
	raw[2066] = (uint8_t)(edc >> 16);
	raw[2067] = (uint8_t)(edc >> 24);
	ecc_block(raw + 12, 86u, 24u, 2u, 86u, raw + 2076);
	ecc_block(raw + 12, 52u, 43u, 86u, 88u, raw + 2248);
}

/* MM:SS:FF as bytes of a raw dump. */
static int cue_time(const char *text, uint64_t *at)
{
	unsigned minute;
	unsigned second;
	unsigned frame;

	if (sscanf(text, "%u:%u:%u", &minute, &second, &frame) != 3 || second > 59u || frame > 74u)
		return -1;
	*at = ((uint64_t)minute * 4500u + second * 75u + frame) * RAW_SECTOR;
	return 0;
}

/* The cue sheet at `path`: its files and tracks, each track's place its
 * time in its own file so far. A sheet of another shape says why it is
 * not read in `detail`. */
static int read_cue(const char *path, raw_disc *disc, char *detail, size_t cap)
{
	char  line[1024];
	FILE *cue = fopen(path, "re");

	if (cue == NULL)
		return fail(detail, cap, path, strerror(errno));
	while (fgets(line, sizeof line, cue) != NULL) {
		char     mode[32];
		char     when[32];
		char     name[512];
		unsigned number;
		unsigned index;

		if (sscanf(line, " FILE \"%511[^\"]\"", name) == 1) {
			if (disc->part_count == MAX_TRACKS || strchr(name, '/') != NULL ||
			    strlen(name) >= sizeof disc->parts[0].name) {
				fclose(cue);
				return fail(detail, cap, "a file in another directory is not read", name);
			}
			memcpy(disc->parts[disc->part_count++].name, name, strlen(name) + 1u);
		} else if (sscanf(line, " TRACK %u %31s", &number, mode) == 2) {
			if (disc->count == MAX_TRACKS || disc->part_count == 0u ||
			    (disc->count == 0u && strcmp(mode, "MODE1/2352") != 0) ||
			    (disc->count != 0u && strcmp(mode, "AUDIO") != 0)) {
				fclose(cue);
				return fail(detail, cap, "only a Mode 1 data track and audio after it are read "
				            "yet, and this track is", mode);
			}
			disc->tracks[disc->count].number = number;
			disc->tracks[disc->count].part = disc->part_count - 1u;
			disc->tracks[disc->count].audio = strcmp(mode, "AUDIO") == 0;
			disc->count++;
		} else if (sscanf(line, " INDEX %u %31s", &index, when) == 2 && index == 1u &&
		           disc->count != 0u) {
			if (cue_time(when, &disc->tracks[disc->count - 1u].at) != 0) {
				fclose(cue);
				return fail(detail, cap, "a time in the sheet cannot be read", when);
			}
		}
	}
	fclose(cue);
	if (disc->part_count == 0u || disc->count == 0u)
		return fail(detail, cap, "the sheet names no binary file or no track", NULL);
	return 0;
}

/* A WAV file a microphone is to give, read before anything is started for it:
 * NULL, or why it will not do. */
const char *hull_media_heard(const char *path)
{
	uint8_t  head[12];
	uint8_t  chunk[24];
	unsigned channels = 0u;
	off_t    at = sizeof head;
	int      fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		return "(microphone FILE): there is no such file, or it cannot be read";
	if (pread(fd, head, sizeof head, 0) != (ssize_t)sizeof head || memcmp(head, "RIFF", 4u) != 0 ||
	    memcmp(head + 8, "WAVE", 4u) != 0) {
		close(fd);
		return "(microphone FILE) is not a WAV file";
	}
	/* Its chunks, up to the samples: each moves on by eight bytes or more,
	 * so a file's end ends it. */
	for (;;) {
		ssize_t  got = pread(fd, chunk, sizeof chunk, at);
		uint32_t size;

		if (got <= 8) {
			close(fd);
			return "(microphone FILE) is a WAV file with no samples";
		}
		size = (uint32_t)chunk[4] | (uint32_t)chunk[5] << 8 | (uint32_t)chunk[6] << 16 |
		       (uint32_t)chunk[7] << 24;
		if (memcmp(chunk, "data", 4u) == 0)
			break;
		if (memcmp(chunk, "fmt ", 4u) == 0 && got == (ssize_t)sizeof chunk) {
			unsigned format = (unsigned)chunk[8] | (unsigned)chunk[9] << 8;
			uint32_t rate = (uint32_t)chunk[12] | (uint32_t)chunk[13] << 8 |
			                (uint32_t)chunk[14] << 16 | (uint32_t)chunk[15] << 24;

			channels = (unsigned)chunk[10] | (unsigned)chunk[11] << 8;
			/* 0xfffe is the extensible header, PCM in it here. */
			if ((format != 1u && format != 0xfffeu) || chunk[22] != 16u || chunk[23] != 0u ||
			    channels == 0u || channels > 2u || rate < 8000u || rate > 48000u) {
				close(fd);
				return "(microphone FILE) is not 16-bit PCM, mono or stereo, at 8000 to 48000 Hz: "
				       "ffmpeg -i FILE -c:a pcm_s16le -ac 1 -ar 48000 heard.wav makes one";
			}
		}
		at += 8 + (off_t)size + (off_t)(size & 1u);
	}
	close(fd);
	if (channels == 0u)
		return "(microphone FILE) is a WAV file that does not say its format";
	return NULL;
}

/* Bytes of the dump to `out`, as a RIFF WAVE of CD audio. */
static int write_wav(int dump, uint64_t at, uint64_t bytes, const char *path)
{
	static uint8_t buffer[COPY_BYTES];
	uint8_t        head[44];
	int            fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
	uint32_t       data = (uint32_t)bytes;
	uint32_t       riff = data + 36u;
	static const uint8_t format[] = { 16, 0, 0, 0, 1, 0, 2, 0, 0x44, 0xAC, 0, 0, 0x10, 0xB1, 2, 0,
	                                  4, 0, 16, 0 };
	uint64_t       done = 0u;

	if (fd < 0)
		return -1;
	memcpy(head, "RIFF", 4u);
	for (unsigned i = 0u; i < 4u; i++) {
		head[4u + i]  = (uint8_t)(riff >> (8u * i));
		head[40u + i] = (uint8_t)(data >> (8u * i));
	}
	memcpy(head + 8, "WAVEfmt ", 8u);
	memcpy(head + 16, format, sizeof format);
	memcpy(head + 36, "data", 4u);
	if (write_all(fd, head, sizeof head, 0u) != 0) {
		close(fd);
		return -1;
	}
	while (done < bytes) {
		size_t n = bytes - done < sizeof buffer ? (size_t)(bytes - done) : sizeof buffer;

		if (read_all(dump, buffer, n, at + done) != 0 ||
		    write_all(fd, buffer, n, sizeof head + done) != 0) {
			close(fd);
			return -1;
		}
		done += n;
	}
	return close(fd);
}

/* media.conf's raw dump, what hull_media_write_raw and verify read. 0, or
 * 1 where the collection has none. */
static int read_raw(const char *dir, raw_disc *disc)
{
	static char text[65536];
	char        path[4300];
	int         fd;
	ssize_t     got;
	const char *at;
	const char *rest;   /* past the entries read: a name is not looked in */
	int         used;

	snprintf(path, sizeof path, "%s/media.conf", dir);
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return -1;
	got = read(fd, text, sizeof text - 1u);
	close(fd);
	if (got <= 0)
		return -1;
	text[got] = '\0';
	memset(disc, 0, sizeof *disc);
	if ((at = strstr(text, "(raw (bytes ")) == NULL)
		return 1;
	if (sscanf(at, "(raw (bytes %" SCNu64 ") (sha256 \"%64[0-9a-f]\") (sectors %" SCNu64 "))",
	           &disc->bytes, disc->sha, &disc->data_sectors) != 3)
		return -1;
	rest = at + 1;
	for (at = strstr(rest, "(part "); at != NULL; at = strstr(rest, "(part ")) {
		raw_part *part = &disc->parts[disc->part_count];

		used = 0;
		if (disc->part_count == MAX_TRACKS ||
		    sscanf(at, "(part \"%255[^\"]\" %" SCNu64 ")%n", part->name, &part->bytes, &used) != 2 ||
		    used == 0 ||
		    !plain_path(part->name) || strchr(part->name, '/') != NULL)
			return -1;
		disc->part_count++;
		rest = at + used;
	}
	for (at = strstr(rest, "(track "); at != NULL; at = strstr(at + 1, "(track ")) {
		raw_track *t = &disc->tracks[disc->count];
		char       file[64];

		if (disc->count == MAX_TRACKS ||
		    sscanf(at, "(track (number %u) (audio \"%63[^\"]\") (at %" SCNu64 ") (bytes %" SCNu64 "))",
		           &t->number, file, &t->at, &t->bytes) != 4)
			return -1;
		t->audio = 1;
		disc->count++;
	}
	return 0;
}

/* The dump as data and audio alone give it, on `fd`, `disc->bytes` long
 * and empty: every data sector made from the disc reassembled in `cooked`,
 * and each track's samples from tracks/. */
static int project_raw(const char *dir, const raw_disc *disc, int cooked, int fd, char *detail,
                       size_t cap)
{
	static uint8_t buffer[COPY_BYTES];
	uint8_t        data[SECTOR];
	uint8_t        raw[RAW_SECTOR];

	tables();
	for (uint64_t s = 0u; s < disc->data_sectors; s++) {
		if (read_all(cooked, data, SECTOR, s * SECTOR) != 0)
			return fail(detail, cap, "the data track cannot be read back", NULL);
		make_sector(raw, data, s);
		if (write_all(fd, raw, RAW_SECTOR, s * RAW_SECTOR) != 0)
			return fail(detail, cap, "the dump cannot be written", strerror(errno));
	}
	for (unsigned i = 0u; i < disc->count; i++) {
		char     path[4400];
		int      in;
		uint64_t done = 0u;

		if (!disc->tracks[i].audio)
			continue;
		snprintf(path, sizeof path, "%s/tracks/%02u.wav", dir, disc->tracks[i].number);
		if ((in = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW)) < 0)
			return fail(detail, cap, path, strerror(errno));
		while (done < disc->tracks[i].bytes) {
			uint64_t left = disc->tracks[i].bytes - done;
			size_t   n = left < sizeof buffer ? (size_t)left : sizeof buffer;

			if (disc->tracks[i].at + done + n > disc->bytes ||
			    read_all(in, buffer, n, 44u + done) != 0 ||
			    write_all(fd, buffer, n, disc->tracks[i].at + done) != 0) {
				close(in);
				return fail(detail, cap, "an audio track is not the size media.conf says", path);
			}
			done += n;
		}
		close(in);
	}
	return 0;
}

/* quirks/raw/ over the projected dump. */
static int apply_raw_quirks(const char *dir, int fd, uint64_t bytes, char *detail, size_t cap)
{
	static uint8_t buffer[COPY_BYTES];
	char           path[4300];
	DIR           *runs;
	struct dirent *entry;
	int            status = 0;

	snprintf(path, sizeof path, "%s/quirks/raw", dir);
	if ((runs = opendir(path)) == NULL)
		return errno == ENOENT ? 0 : fail(detail, cap, path, strerror(errno));
	while (status == 0 && (entry = readdir(runs)) != NULL) {
		uint64_t sector;
		int      used = 0;
		char     file[4700];
		int      in;
		uint64_t at;
		ssize_t  got;

		if (entry->d_name[0] == '.')
			continue;
		if (sscanf(entry->d_name, "0x%" SCNx64 ".raw%n", &sector, &used) != 1 ||
		    entry->d_name[used] != '\0' || sector > bytes / RAW_SECTOR) {
			status = fail(detail, cap, "a file in quirks/raw is no run of this dump",
			              entry->d_name);
			break;
		}
		snprintf(file, sizeof file, "%s/%s", path, entry->d_name);
		if ((in = open(file, O_RDONLY | O_CLOEXEC | O_NOFOLLOW)) < 0) {
			status = fail(detail, cap, file, strerror(errno));
			break;
		}
		at = sector * RAW_SECTOR;
		while (status == 0 && (got = read(in, buffer, sizeof buffer)) > 0) {
			if (at + (uint64_t)got > bytes || write_all(fd, buffer, (size_t)got, at) != 0)
				status = fail(detail, cap, "a run in quirks/raw passes the dump's end",
				              entry->d_name);
			at += (uint64_t)got;
		}
		close(in);
	}
	closedir(runs);
	return status;
}

static int media_write_raw_locked(const char *dir, int fd, char *detail, size_t cap)
{
	raw_disc *disc = malloc(sizeof *disc);
	char      path[4300];
	char      got[65];
	int       cooked = -1;
	int       kind;
	int       status = -1;

	if (disc == NULL)
		return fail(detail, cap, "out of memory", NULL);
	kind = read_raw(dir, disc);
	if (kind != 0) {
		free(disc);
		return kind > 0 ? 1 : fail(detail, cap, "media.conf's (raw ...) cannot be read", NULL);
	}
	snprintf(path, sizeof path, "%s/.cooked-XXXXXX", dir);
	if ((cooked = mkostemp(path, O_CLOEXEC)) < 0) {
		fail(detail, cap, path, strerror(errno));
		goto done;
	}
	unlink(path);
	if (hull_media_write(dir, cooked, detail, cap) != 0)
		goto done;
	if (ftruncate(fd, (off_t)disc->bytes) != 0) {
		fail(detail, cap, "the dump cannot be sized", strerror(errno));
		goto done;
	}
	if (project_raw(dir, disc, cooked, fd, detail, cap) != 0 ||
	    apply_raw_quirks(dir, fd, disc->bytes, detail, cap) != 0)
		goto done;
	if (hash_fd(fd, disc->bytes, got) != 0) {
		fail(detail, cap, "the dump cannot be read back", strerror(errno));
		goto done;
	}
	if (strcmp(got, disc->sha) != 0) {
		snprintf(detail, cap, "the collection no longer gives its dump: sha256 %s, and %s was "
		         "imported", got, disc->sha);
		goto done;
	}
	status = 0;
done:
	if (cooked >= 0)
		close(cooked);
	free(disc);
	return status;
}

int hull_media_exact(const char *dir)
{
	char path[4300];

	snprintf(path, sizeof path, "%s/layout.conf", dir);
	return access(path, R_OK) == 0;
}

static int media_write_locked(const char *dir, int fd, char *detail, size_t cap)
{
	uint64_t bytes;
	unsigned unit;
	int      sparse;
	char     want[65];
	char     got[65];
	char     top[65];

	if (read_conf(dir, &bytes, want, &unit, &sparse, top) != 0)
		return fail(detail, cap, "the collection's media.conf gives no bytes and digest", NULL);
	if (ftruncate(fd, (off_t)bytes) != 0)
		return fail(detail, cap, "the disc's image cannot be sized", strerror(errno));
	if (place_files(dir, fd, bytes, unit, detail, cap) != 0 ||
	    apply_quirks(dir, fd, bytes, unit, detail, cap) != 0)
		return -1;
	if (top[0] != '\0') {
		disk_reader d = { fd_read, fd_data, &fd };
		regions     listed = { 0 };
		int         status;

		if (regions_read(dir, top, bytes, &listed) != 0) {
			regions_free(&listed);
			return fail(detail, cap, "the collection's regions.conf is not the one its media.conf "
			            "names", NULL);
		}
		status = regions_check(&d, bytes, top, want[0] != '\0' ? want : NULL, sparse, &listed,
		                       detail, cap);
		regions_free(&listed);
		return status;
	}
	{
		disk_reader d = { fd_read, fd_data, &fd };

		if (disk_digests(&d, bytes, sparse, got, NULL) != 0)
			return fail(detail, cap, "the disc's image cannot be read back", strerror(errno));
	}
	if (strcmp(want, got) != 0) {
		snprintf(detail, cap, "the collection no longer gives its disc: sha256 %s, and %s was "
		         "imported", got, want);
		return -1;
	}
	return 0;
}

static int media_export_locked(const char *dir, const char *out, char *detail, size_t cap)
{
	raw_disc *disc = malloc(sizeof *disc);
	int       kind = -1;
	int       fd = -1;
	int       status = -1;
	char      path[8800];

	if (disc == NULL)
		return fail(detail, cap, "out of memory", NULL);
	kind = read_raw(dir, disc);
	if (kind < 0) {
		fail(detail, cap, "media.conf's (raw ...) cannot be read", NULL);
		goto done;
	}
	if (kind != 0 || disc->part_count < 2u) {
		/* One file: the dump, or the image. */
		if ((fd = open(out, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644)) < 0) {
			fail(detail, cap, out, strerror(errno));
			goto done;
		}
		status = hull_media_write_raw(dir, fd, detail, cap);
		if (status == 1)
			status = hull_media_write(dir, fd, detail, cap);
		close(fd);
		fd = -1;
		if (status != 0)
			unlink(out);
		goto done;
	}
	/* Several: `out` a directory of them and the sheet, as they came. */
	if (mkdir(out, 0755) != 0) {
		fail(detail, cap, out, strerror(errno));
		goto done;
	}
	snprintf(path, sizeof path, "%s/.dump-XXXXXX", out);
	if ((fd = mkostemp(path, O_CLOEXEC)) < 0) {
		fail(detail, cap, path, strerror(errno));
		goto done;
	}
	unlink(path);
	if (hull_media_write_raw(dir, fd, detail, cap) != 0)
		goto done;
	{
		static uint8_t buffer[COPY_BYTES];
		uint64_t       at = 0u;
		char           sheet[4400];

		for (unsigned i = 0u; i < disc->part_count; i++) {
			int part;

			snprintf(path, sizeof path, "%s/%s", out, disc->parts[i].name);
			if ((part = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644)) < 0) {
				fail(detail, cap, path, strerror(errno));
				goto done;
			}
			for (uint64_t done = 0u; done < disc->parts[i].bytes;) {
				uint64_t left = disc->parts[i].bytes - done;
				size_t   n = left < sizeof buffer ? (size_t)left : sizeof buffer;

				if (read_all(fd, buffer, n, at + done) != 0 || write_all(part, buffer, n, done) != 0) {
					close(part);
					fail(detail, cap, path, strerror(errno));
					goto done;
				}
				done += n;
			}
			close(part);
			at += disc->parts[i].bytes;
		}
		snprintf(sheet, sizeof sheet, "%s/disc.cue", dir);
		snprintf(path, sizeof path, "%s/disc.cue", out);
		{
			int     in = open(sheet, O_RDONLY | O_CLOEXEC);
			int     to = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
			ssize_t got = in >= 0 ? read(in, buffer, sizeof buffer) : -1;

			if (got < 0 || to < 0 || write_all(to, buffer, (size_t)got, 0u) != 0) {
				if (in >= 0)
					close(in);
				if (to >= 0)
					close(to);
				fail(detail, cap, "the cue sheet cannot be written", path);
				goto done;
			}
			close(in);
			close(to);
		}
	}
	status = 0;
done:
	if (fd >= 0)
		close(fd);
	free(disc);
	return status;
}

/* --- import --------------------------------------------------------------- */

static int remove_entry(const char *path, const struct stat *file, int kind, struct FTW *where)
{
	(void)file;
	(void)kind;
	(void)where;
	remove(path);
	return 0;
}

static int by_sector(const void *a, const void *b)
{
	const placed *x = a;
	const placed *y = b;

	return x->sector < y->sector ? -1 : x->sector > y->sector;
}

/* The bytes of the image that the placed files do not give, each run a
 * file. `naive` is the image with the files alone. */
static int write_quirks(const walk *w, int naive, const char *dir, hull_media_report *report,
                        char *detail, size_t cap)
{
	static uint8_t ours[COPY_BYTES];
	static uint8_t theirs[COPY_BYTES];
	char           path[4400];
	int            run = -1;
	uint64_t       run_at = 0u;

	for (uint64_t at = 0u; at < w->bytes;) {
		size_t   n;
		uint64_t next = image_data(w, at);
		uint64_t other = next_data(naive, at, w->bytes);

		/* Where both are holes, they agree. */
		if (other < next)
			next = other;
		if (next > at) {
			if (run >= 0) {
				close(run);
				run = -1;
			}
			if (next >= w->bytes)
				break;
			at = next - next % w->unit;
		}
		n = w->bytes - at < sizeof ours ? (size_t)(w->bytes - at) : sizeof ours;
		if (image_read(w, theirs, n, at) != 0 || read_all(naive, ours, n, at) != 0)
			return fail(detail, cap, "the image cannot be read", strerror(errno));
		for (size_t i = 0u; i < n; i += w->unit) {
			size_t piece = n - i < w->unit ? n - i : w->unit;

			/* A run ends at a region's end, so a region's quirks are its
			 * own, redone with it by a taking. */
			if ((at + i) % REGION == 0u && run >= 0) {
				close(run);
				run = -1;
			}
			if (memcmp(ours + i, theirs + i, piece) == 0) {
				if (run >= 0) {
					close(run);
					run = -1;
				}
				continue;
			}
			if (run < 0) {
				snprintf(path, sizeof path, "%s/quirks/sectors/0x%" PRIX64 ".raw", dir,
				         (at + i) / w->unit);
				run_at = at + i;
				if ((run = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644)) < 0)
					return fail(detail, cap, path, strerror(errno));
			}
			if (write_all(run, theirs + i, piece, at + i - run_at) != 0) {
				close(run);
				return fail(detail, cap, path, strerror(errno));
			}
			report->patch_bytes += piece;
		}
		at += n;
	}
	if (run >= 0)
		close(run);
	return 0;
}

static int take_regions(walk *w, regions *out);
static int take_quirks(walk *w, const char *dir, hull_media_report *report, char *detail,
                       size_t cap);

static int import_into(walk *w, const char *dir, hull_media_report *report, char *detail,
                       size_t cap)
{
	char        volume[33] = "";
	char        path[4400];
	char        sha[65] = "";
	char        sha_entry[90] = "";
	char        top[65];
	regions     digests = { 0 };
	FILE       *file;
	int         naive = -1;
	int         status = -1;

	snprintf(path, sizeof path, "%s/quirks", dir);
	if (mkdir(w->root, 0755) != 0 || mkdir(path, 0755) != 0)
		return fail(detail, cap, "the collection's directories cannot be made", strerror(errno));
	snprintf(path, sizeof path, "%s/quirks/sectors", dir);
	if (mkdir(path, 0755) != 0)
		return fail(detail, cap, "the collection's directories cannot be made", strerror(errno));
	w->unit = SECTOR;
	if (read_iso(w, volume, sizeof volume) != 0)
		return fail(detail, cap, "the disc's files cannot be written", strerror(errno));
	if (w->count == 0u && w->dirs == 0u) {
		int found = 0;

		if (read_fat(w, 0u, "", &found, volume, sizeof volume) != 0 ||
		    (!found && read_ext(w, 0u, "", &found, volume, sizeof volume) != 0) ||
		    (!found && read_partitions(w, volume, sizeof volume) != 0))
			return fail(detail, cap, "the disk's files cannot be written", strerror(errno));
	}
	/* A taking whose filesystem changed its sector meanwhile is a whole
	 * one: no line of the prior's means the same. */
	if (w->prior != NULL && w->prior->unit != w->unit)
		w->prior = NULL;
	if (w->prior == NULL) {
		disk_reader d = { walk_read, walk_data, w };

		if (disk_digests(&d, w->bytes, w->sparse, sha, &digests) != 0) {
			regions_free(&digests);
			return fail(detail, cap, "the image cannot be read", strerror(errno));
		}
		snprintf(sha_entry, sizeof sha_entry, " (sha256 \"%s\")", sha);
	} else if (take_regions(w, &digests) != 0) {
		regions_free(&digests);
		return fail(detail, cap, "the disk cannot be read", strerror(errno));
	}
	if (regions_write(dir, &digests, top) != 0) {
		regions_free(&digests);
		return fail(detail, cap, "the collection's regions.conf cannot be written", strerror(errno));
	}
	regions_free(&digests);
	if (w->count != 0u)
		qsort(w->files, w->count, sizeof w->files[0], by_sector);

	snprintf(path, sizeof path, "%s/media.conf", dir);
	if ((file = fopen(path, "we")) == NULL)
		return fail(detail, cap, path, strerror(errno));
	fprintf(file, "(disc (volume \"%s\") (bytes %" PRIu64 ")%s (unit %u)%s (region %u) (regions "
	        "\"%s\")%s)\n", volume, w->bytes, sha_entry, w->unit, w->sparse ? " (sparse true)" : "",
	        REGION, top, w->extra != NULL ? w->extra : "");
	if (fclose(file) != 0)
		return fail(detail, cap, path, strerror(errno));
	snprintf(path, sizeof path, "%s/layout.conf", dir);
	if ((file = fopen(path, "we")) == NULL)
		return fail(detail, cap, path, strerror(errno));
	for (size_t i = 0u; i < w->count; i++) {
		const placed *f = &w->files[i];

		if (f->size == f->total)
			fprintf(file, "%" PRIu64 " %" PRIu64 " %s\n", f->sector, f->size, f->path);
		else
			fprintf(file, "%" PRIu64 " %" PRIu64 " @%" PRIu64 "/%" PRIu64 " %s\n", f->sector,
			        f->size, f->offset, f->total, f->path);
	}
	if (fclose(file) != 0)
		return fail(detail, cap, path, strerror(errno));

	if (w->prior != NULL) {
		if (take_quirks(w, dir, report, detail, cap) != 0 || describe_disk(w, dir, detail, cap) != 0)
			return -1;
		for (size_t i = 0u; i < w->count; i++)
			report->files += w->files[i].offset == 0u;
		report->bytes = w->bytes;
		return 0;
	}
	/* Project, diff, and reassemble: the last is the proof, by the same
	 * function a machine's disc is made with. */
	snprintf(path, sizeof path, "%s/.projected", dir);
	if ((naive = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600)) < 0)
		return fail(detail, cap, path, strerror(errno));
	unlink(path);
	if (ftruncate(naive, (off_t)w->bytes) != 0 ||
	    place_files(dir, naive, w->bytes, w->unit, detail, cap) != 0 ||
	    write_quirks(w, naive, dir, report, detail, cap) != 0)
		goto done;
	close(naive);
	snprintf(path, sizeof path, "%s/.projected", dir);
	if ((naive = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600)) < 0) {
		fail(detail, cap, path, strerror(errno));
		goto done;
	}
	unlink(path);
	if (hull_media_write(dir, naive, detail, cap) != 0 || describe_disk(w, dir, detail, cap) != 0)
		goto done;
	for (size_t i = 0u; i < w->count; i++)
		report->files += w->files[i].offset == 0u;
	report->bytes = w->bytes;
	status = 0;
done:
	if (naive >= 0)
		close(naive);
	return status;
}

/* The raw dump's bytes that its projection does not give, each run a file
 * of quirks/raw. As write_quirks, a raw sector at a time. */
static int write_raw_quirks(int dump, int naive, uint64_t bytes, const char *dir,
                            hull_media_report *report, char *detail, size_t cap)
{
	uint8_t  ours[RAW_SECTOR];
	uint8_t  theirs[RAW_SECTOR];
	char     path[4400];
	int      run = -1;
	uint64_t run_at = 0u;

	for (uint64_t at = 0u; at < bytes; at += RAW_SECTOR) {
		size_t n = bytes - at < RAW_SECTOR ? (size_t)(bytes - at) : RAW_SECTOR;

		if (read_all(dump, theirs, n, at) != 0 || read_all(naive, ours, n, at) != 0)
			return fail(detail, cap, "the dump cannot be read", strerror(errno));
		if (memcmp(ours, theirs, n) == 0) {
			if (run >= 0) {
				close(run);
				run = -1;
			}
			continue;
		}
		if (run < 0) {
			snprintf(path, sizeof path, "%s/quirks/raw/0x%" PRIX64 ".raw", dir, at / RAW_SECTOR);
			run_at = at;
			if ((run = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644)) < 0)
				return fail(detail, cap, path, strerror(errno));
		}
		if (write_all(run, theirs, n, at - run_at) != 0) {
			close(run);
			return fail(detail, cap, path, strerror(errno));
		}
		report->patch_bytes += n;
	}
	if (run >= 0)
		close(run);
	return 0;
}

/* `hull media import X.cue`: the data track's 2048 bytes a sector taken out
 * and imported as a disc, the audio to tracks/, and the dump's remainder
 * found by regenerating it. */
static int import_cue(const char *cue, const char *dir, hull_media_report *report, char *detail,
                      size_t cap)
{
	static uint8_t raw[RAW_SECTOR];
	raw_disc      *disc = calloc(1u, sizeof *disc);
	char          *extra = malloc(MAX_TRACKS * (96u + 300u) + 256u);
	char           path[4400];
	char           cooked_path[4400];
	char           dump_path[4400] = "";
	const char    *slash = strrchr(cue, '/');
	struct stat    st;
	int            dump = -1;
	int            cooked = -1;
	int            naive = -1;
	int            status = -1;
	size_t         used = 0u;
	walk          *w = NULL;
	uint64_t       patch_cooked;

	if (disc == NULL || extra == NULL) {
		fail(detail, cap, "out of memory", NULL);
		goto done;
	}
	if (read_cue(cue, disc, detail, cap) != 0)
		goto done;
	if (mkdir(dir, 0755) != 0) {
		fail(detail, cap, dir, strerror(errno));
		goto done;
	}
	/* The dump: its one file, or its several end to end. */
	for (unsigned i = 0u; i < disc->part_count; i++) {
		snprintf(path, sizeof path, "%.*s%s", slash != NULL ? (int)(slash + 1 - cue) : 0, cue,
		         disc->parts[i].name);
		if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
			fail(detail, cap, path, "not a file");
			goto done;
		}
		disc->parts[i].bytes = (uint64_t)st.st_size;
		for (unsigned t = 0u; t < disc->count; t++)
			if (disc->tracks[t].part == i)
				disc->tracks[t].at += disc->bytes;
		disc->bytes += (uint64_t)st.st_size;
	}
	if (disc->part_count == 1u) {
		dump = open(path, O_RDONLY | O_CLOEXEC);
	} else {
		static uint8_t buffer[COPY_BYTES];
		uint64_t       at = 0u;

		snprintf(dump_path, sizeof dump_path, "%s/.dump", dir);
		dump = open(dump_path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
		for (unsigned i = 0u; dump >= 0 && i < disc->part_count; i++) {
			int     in;
			ssize_t got;

			snprintf(path, sizeof path, "%.*s%s", slash != NULL ? (int)(slash + 1 - cue) : 0, cue,
			         disc->parts[i].name);
			if ((in = open(path, O_RDONLY | O_CLOEXEC)) < 0) {
				fail(detail, cap, path, strerror(errno));
				goto done;
			}
			while ((got = read(in, buffer, sizeof buffer)) > 0) {
				if (write_all(dump, buffer, (size_t)got, at) != 0) {
					close(in);
					fail(detail, cap, dump_path, strerror(errno));
					goto done;
				}
				at += (uint64_t)got;
			}
			close(in);
		}
	}
	if (dump < 0) {
		fail(detail, cap, path, strerror(errno));
		goto done;
	}
	for (unsigned i = 0u; i < disc->count; i++) {
		uint64_t end = i + 1u < disc->count ? disc->tracks[i + 1u].at : disc->bytes;

		if (disc->tracks[i].at > end || end > disc->bytes) {
			fail(detail, cap, "the sheet's tracks are not in order within the dump", NULL);
			goto done;
		}
		disc->tracks[i].bytes = end - disc->tracks[i].at;
	}
	if (disc->tracks[0].at != 0u) {
		fail(detail, cap, "the data track does not start the dump", NULL);
		goto done;
	}
	disc->data_sectors = disc->tracks[0].bytes / RAW_SECTOR;
	if (hash_fd(dump, disc->bytes, disc->sha) != 0) {
		fail(detail, cap, "the dump cannot be read", strerror(errno));
		goto done;
	}

	/* The data track as a disc. */
	snprintf(cooked_path, sizeof cooked_path, "%s/.cooked", dir);
	if ((cooked = open(cooked_path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600)) < 0) {
		fail(detail, cap, cooked_path, strerror(errno));
		goto done;
	}
	for (uint64_t s = 0u; s < disc->data_sectors; s++) {
		if (read_all(dump, raw, RAW_SECTOR, s * RAW_SECTOR) != 0 ||
		    write_all(cooked, raw + RAW_DATA, SECTOR, s * SECTOR) != 0) {
			fail(detail, cap, "the data track cannot be read", strerror(errno));
			goto done;
		}
	}
	used = (size_t)snprintf(extra, 256u, " (raw (bytes %" PRIu64 ") (sha256 \"%s\") (sectors %" PRIu64
	                        "))", disc->bytes, disc->sha, disc->data_sectors);
	if (disc->part_count > 1u) {
		used += (size_t)sprintf(extra + used, " (parts");
		for (unsigned i = 0u; i < disc->part_count; i++)
			used += (size_t)sprintf(extra + used, " (part \"%s\" %" PRIu64 ")", disc->parts[i].name,
			                        disc->parts[i].bytes);
		used += (size_t)sprintf(extra + used, ")");
	}
	if (disc->count > 1u) {
		used += (size_t)sprintf(extra + used, " (tracks");
		for (unsigned i = 1u; i < disc->count; i++)
			used += (size_t)sprintf(extra + used, " (track (number %u) (audio \"tracks/%02u.wav\") "
			                        "(at %" PRIu64 ") (bytes %" PRIu64 "))", disc->tracks[i].number,
			                        disc->tracks[i].number, disc->tracks[i].at,
			                        disc->tracks[i].bytes);
		sprintf(extra + used, ")");
	}
	if ((w = calloc(1u, sizeof *w)) == NULL) {
		fail(detail, cap, "out of memory", NULL);
		goto done;
	}
	w->owners = -1;
	w->devices = -1;
	w->modes = -1;
	w->image = cooked;
	w->bytes = disc->data_sectors * SECTOR;
	w->extra = extra;
	snprintf(w->root, sizeof w->root, "%s/files", dir);
	if (import_into(w, dir, report, detail, cap) != 0)
		goto done;
	patch_cooked = report->patch_bytes;

	/* The audio. */
	snprintf(path, sizeof path, "%s/tracks", dir);
	if (disc->count > 1u && mkdir(path, 0755) != 0) {
		fail(detail, cap, path, strerror(errno));
		goto done;
	}
	for (unsigned i = 1u; i < disc->count; i++) {
		snprintf(path, sizeof path, "%s/tracks/%02u.wav", dir, disc->tracks[i].number);
		disc->tracks[i].audio = 1;
		if (write_wav(dump, disc->tracks[i].at, disc->tracks[i].bytes, path) != 0) {
			fail(detail, cap, path, strerror(errno));
			goto done;
		}
	}
	disc->tracks[0].audio = 0;

	/* The sheet, as it came. */
	snprintf(path, sizeof path, "%s/disc.cue", dir);
	{
		static uint8_t text[65536];
		int            in = open(cue, O_RDONLY | O_CLOEXEC);
		ssize_t        got = in >= 0 ? read(in, text, sizeof text) : -1;
		int            out = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);

		if (in >= 0)
			close(in);
		if (got < 0 || got == (ssize_t)sizeof text || out < 0 ||
		    write_all(out, text, (size_t)got, 0u) != 0) {
			if (out >= 0)
				close(out);
			fail(detail, cap, "the cue sheet cannot be kept", strerror(errno));
			goto done;
		}
		close(out);
	}

	/* What regenerating the dump does not give. */
	snprintf(path, sizeof path, "%s/quirks/raw", dir);
	if (mkdir(path, 0755) != 0) {
		fail(detail, cap, path, strerror(errno));
		goto done;
	}
	snprintf(path, sizeof path, "%s/.naive", dir);
	if ((naive = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600)) < 0) {
		fail(detail, cap, path, strerror(errno));
		goto done;
	}
	unlink(path);
	if (ftruncate(naive, (off_t)disc->bytes) != 0 ||
	    project_raw(dir, disc, cooked, naive, detail, cap) != 0 ||
	    write_raw_quirks(dump, naive, disc->bytes, dir, report, detail, cap) != 0)
		goto done;
	close(naive);
	naive = -1;
	/* Nothing left is a disc that is what its data says: a machine may
	 * run it, nothing being lost by reading it as files. */
	snprintf(path, sizeof path, "%s/quirks/raw", dir);
	rmdir(path);
	snprintf(path, sizeof path, "%s/.naive", dir);
	if ((naive = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600)) < 0) {
		fail(detail, cap, path, strerror(errno));
		goto done;
	}
	unlink(path);
	if (hull_media_write_raw(dir, naive, detail, cap) != 0)
		goto done;
	report->bytes = disc->bytes;
	(void)patch_cooked;
	status = 0;
done:
	if (cooked >= 0) {
		close(cooked);
		unlink(cooked_path);
	}
	if (naive >= 0)
		close(naive);
	if (dump >= 0)
		close(dump);
	if (dump_path[0] != '\0')
		unlink(dump_path);
	if (w != NULL) {
		for (size_t i = 0u; i < w->count; i++)
			free(w->files[i].path);
		free(w->files);
		free(w);
	}
	free(extra);
	free(disc);
	if (status != 0)
		nftw(dir, remove_entry, 16, FTW_DEPTH | FTW_PHYS);
	return status;
}

static int media_import_locked(const char *image, const char *dir, hull_media_report *report,
                               char *detail, size_t cap)
{
	size_t      length = strlen(image);
	walk       *w;
	struct stat st;
	int         status = -1;

	memset(report, 0, sizeof *report);
	if (length > 4u && strcasecmp(image + length - 4u, ".cue") == 0) {
		if (access(dir, F_OK) == 0)
			return fail(detail, cap, dir, strerror(EEXIST));
		return import_cue(image, dir, report, detail, cap);
	}
	w = calloc(1u, sizeof *w);
	if (w == NULL)
		return fail(detail, cap, "out of memory", NULL);
	w->owners = -1;
	w->devices = -1;
	w->modes = -1;
	if ((w->image = open(image, O_RDONLY | O_CLOEXEC)) < 0 || fstat(w->image, &st) != 0 ||
	    !S_ISREG(st.st_mode)) {
		fail(detail, cap, image, w->image < 0 ? strerror(errno) : "not a file");
		goto done;
	}
	w->bytes = (uint64_t)st.st_size;
	/* Mostly holes. */
	w->sparse = (uint64_t)st.st_blocks * 512u < w->bytes / 2u;
	if (mkdir(dir, 0755) != 0) {
		fail(detail, cap, dir, strerror(errno));
		goto done;
	}
	snprintf(w->root, sizeof w->root, "%s/files", dir);
	status = import_into(w, dir, report, detail, cap);
	if (status != 0)
		nftw(dir, remove_entry, 16, FTW_DEPTH | FTW_PHYS);
done:
	if (w->image >= 0)
		close(w->image);
	for (size_t i = 0u; i < w->count; i++)
		free(w->files[i].path);
	free(w->files);
	free(w);
	return status;
}

/*
 * The public calls, one at a time: their copies go through static buffers
 * of a MiB each, and a pc machine reassembles its collections on its own
 * thread, so two machines starting together wrote through each other's
 * buffers. Recursive, as a raw dump's write and an export call the
 * plain write within.
 */
/* --- read in place ---------------------------------------------------------- */

/*
 * A collection's disc read where it lies, with no image made: what
 * media_write_locked() writes, at any offset -- zeros, each layout line's
 * file bytes at its sector in the order the lines come, each run of
 * quirks/sectors over those -- so a machine's drive can be served from the
 * files themselves (the pc class's NBD server, engine/pc.c). Each layer is
 * sorted by where it starts, and a read finds the pieces it crosses by
 * bisection. The files are opened as they are read, so a map holds no
 * descriptors between reads.
 */
typedef struct map_piece {
	uint64_t at;       /* on the disc */
	uint64_t length;
	uint64_t from;     /* in the file */
	unsigned order;    /* its layer's, a later one laid over an earlier */
	char    *path;
} map_piece;

struct hull_media_map {
	uint64_t   bytes;
	unsigned   unit;
	int        sparse;
	char       sha[65];
	char       regions[65];
	regions    listed;   /* regions.conf, held to `regions` at open */
	map_piece *files;
	size_t     file_count;
	map_piece *quirks;
	size_t     quirk_count;
	uint64_t   longest;  /* the longest file piece, bounding the bisection's look back */
	uint64_t   longest_quirk;
};

static int by_at(const void *a, const void *b)
{
	const map_piece *x = a, *y = b;

	return x->at < y->at ? -1 : x->at > y->at ? 1 : x->order < y->order ? -1 : x->order > y->order;
}

static int map_add(map_piece **list, size_t *count, size_t *room, uint64_t at, uint64_t length,
                   uint64_t from, const char *path)
{
	if (*count == *room) {
		size_t     grown = *room != 0u ? 2u * *room : 256u;
		map_piece *more = realloc(*list, grown * sizeof *more);

		if (more == NULL)
			return -1;
		*list = more;
		*room = grown;
	}
	(*list)[*count] = (map_piece){ at, length, from, (unsigned)*count, strdup(path) };
	if ((*list)[*count].path == NULL)
		return -1;
	(*count)++;
	return 0;
}

void hull_media_map_close(hull_media_map *map)
{
	if (map == NULL)
		return;
	for (size_t i = 0u; i < map->file_count; i++)
		free(map->files[i].path);
	for (size_t i = 0u; i < map->quirk_count; i++)
		free(map->quirks[i].path);
	free(map->files);
	free(map->quirks);
	regions_free(&map->listed);
	free(map);
}

hull_media_map *hull_media_map_open(const char *dir, uint64_t *bytes, char *detail, size_t cap)
{
	hull_media_map *map = calloc(1u, sizeof *map);
	size_t          file_room = 0u, quirk_room = 0u;
	char            path[4300];
	char            line[4400];
	FILE           *layout;
	DIR            *runs;
	struct dirent  *entry;

	if (map == NULL) {
		fail(detail, cap, "out of memory", NULL);
		return NULL;
	}
	if (read_conf(dir, &map->bytes, map->sha, &map->unit, &map->sparse, map->regions) != 0) {
		fail(detail, cap, "the collection's media.conf gives no bytes and digest", NULL);
		goto fail;
	}
	snprintf(path, sizeof path, "%s/layout.conf", dir);
	if ((layout = fopen(path, "re")) == NULL) {
		fail(detail, cap, "the collection's layout.conf cannot be read", strerror(errno));
		goto fail;
	}
	/* As place_files() reads it, each line checked the same way. */
	while (fgets(line, sizeof line, layout) != NULL) {
		placed      piece;
		uint64_t    sector, size, offset, total;
		char        file[8800];
		struct stat st;

		if (layout_line(line, map->bytes, map->unit, &piece) != 0) {
			/* Refused here, not by the loop's end: a last line with no
			 * newline leaves the file at its end, and the map served the
			 * disc without the line that place_files() refuses. */
			fclose(layout);
			fail(detail, cap, "a line of layout.conf is not a file on this disc", line);
			goto fail;
		}
		sector = piece.sector;
		size = piece.size;
		offset = piece.offset;
		total = piece.total;
		snprintf(file, sizeof file, "%s/files/%s", dir, piece.path);
		if (lstat(file, &st) != 0 || !S_ISREG(st.st_mode) || (uint64_t)st.st_size != total) {
			fclose(layout);
			fail(detail, cap, "a file is not the size the layout says", file);
			goto fail;
		}
		if (size != 0u &&
		    map_add(&map->files, &map->file_count, &file_room, sector * map->unit, size, offset,
		            file) != 0) {
			fclose(layout);
			fail(detail, cap, "out of memory", NULL);
			goto fail;
		}
		if (size > map->longest)
			map->longest = size;
	}
	if (!feof(layout)) {
		fclose(layout);
		fail(detail, cap, "a line of layout.conf is not a file on this disc", line);
		goto fail;
	}
	fclose(layout);
	snprintf(path, sizeof path, "%s/quirks/sectors", dir);
	if ((runs = opendir(path)) != NULL) {
		while ((entry = readdir(runs)) != NULL) {
			uint64_t    sector;
			int         used = 0;
			char        file[4700];
			struct stat st;

			if (entry->d_name[0] == '.')
				continue;
			snprintf(file, sizeof file, "%s/%s", path, entry->d_name);
			if (sscanf(entry->d_name, "0x%" SCNx64 ".raw%n", &sector, &used) != 1 ||
			    entry->d_name[used] != '\0' || sector > map->bytes / map->unit ||
			    lstat(file, &st) != 0 || !S_ISREG(st.st_mode) ||
			    sector * map->unit + (uint64_t)st.st_size > map->bytes) {
				/* Said before the directory closes: the name is its. */
				fail(detail, cap, "a file in quirks/sectors is no run of this disc", entry->d_name);
				closedir(runs);
				goto fail;
			}
			if (st.st_size != 0 &&
			    map_add(&map->quirks, &map->quirk_count, &quirk_room, sector * map->unit,
			            (uint64_t)st.st_size, 0u, file) != 0) {
				closedir(runs);
				fail(detail, cap, "out of memory", NULL);
				goto fail;
			}
			if ((uint64_t)st.st_size > map->longest_quirk)
				map->longest_quirk = (uint64_t)st.st_size;
		}
		closedir(runs);
	} else if (errno != ENOENT) {
		fail(detail, cap, path, strerror(errno));
		goto fail;
	}
	/* Runs never overlap one another, each a stretch the diff found; the
	 * files are laid in their lines' order, kept by `order` on a tie. */
	if (map->regions[0] != '\0') {
		if (regions_read(dir, map->regions, map->bytes, &map->listed) != 0) {
			fail(detail, cap, "the collection's regions.conf is not the one its media.conf names",
			     NULL);
			goto fail;
		}
	}
	if (map->file_count != 0u)
		qsort(map->files, map->file_count, sizeof map->files[0], by_at);
	if (map->quirk_count != 0u)
		qsort(map->quirks, map->quirk_count, sizeof map->quirks[0], by_at);
	*bytes = map->bytes;
	return map;
fail:
	hull_media_map_close(map);
	return NULL;
}

/* The pieces of `list` crossing [at, at + n) laid onto `out`, which is
 * the disc from `at`. `longest` bounds how far back a crossing piece can
 * start. */
static int map_layer(const map_piece *list, size_t count, uint64_t longest, uint64_t at,
                     uint8_t *out, size_t n)
{
	size_t   low = 0u, high = count;
	uint64_t from = at > longest ? at - longest : 0u;

	/* The first piece that starts at or after `from`. */
	while (low < high) {
		size_t mid = low + (high - low) / 2u;

		if (list[mid].at < from)
			low = mid + 1u;
		else
			high = mid;
	}
	for (size_t i = low; i < count && list[i].at < at + n; i++) {
		const map_piece *p = &list[i];
		uint64_t         start = p->at > at ? p->at : at;
		uint64_t         end = p->at + p->length < at + n ? p->at + p->length : at + n;
		int              fd;

		if (end <= start)
			continue;
		if ((fd = open(p->path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW)) < 0)
			return -1;
		if (read_all(fd, out + (start - at), (size_t)(end - start), p->from + (start - p->at)) != 0) {
			close(fd);
			return -1;
		}
		close(fd);
	}
	return 0;
}

uint64_t hull_media_map_size(const hull_media_map *map)
{
	return map->bytes;
}

int hull_media_map_sparse(const hull_media_map *map)
{
	return map->sparse;
}

int hull_media_map_read(hull_media_map *map, uint64_t at, void *out, size_t n)
{
	if (at > map->bytes || n > map->bytes - at)
		return -1;
	memset(out, 0, n);
	return map_layer(map->files, map->file_count, map->longest, at, out, n) == 0 &&
	       map_layer(map->quirks, map->quirk_count, map->longest_quirk, at, out, n) == 0 ? 0 : -1;
}

/* The first offset from `at` that a piece of `list` covers, or UINT64_MAX. */
static uint64_t layer_next(const map_piece *list, size_t count, uint64_t longest, uint64_t at)
{
	size_t   low = 0u, high = count;
	uint64_t from = at > longest ? at - longest : 0u;

	while (low < high) {
		size_t mid = low + (high - low) / 2u;

		if (list[mid].at < from)
			low = mid + 1u;
		else
			high = mid;
	}
	for (size_t i = low; i < count; i++) {
		if (list[i].at >= at)
			return list[i].at;
		if (list[i].at + list[i].length > at)
			return at;
	}
	return UINT64_MAX;
}

static int map_disk_read(void *context, void *to, size_t n, uint64_t at)
{
	return hull_media_map_read(context, at, to, n);
}

/* Nothing but zeros where no piece of either layer reaches. */
static uint64_t map_disk_data(void *context, uint64_t at, uint64_t bytes)
{
	const hull_media_map *map = context;
	uint64_t              file = layer_next(map->files, map->file_count, map->longest, at);
	uint64_t              quirk = layer_next(map->quirks, map->quirk_count, map->longest_quirk, at);
	uint64_t              next = file < quirk ? file : quirk;

	return next < bytes ? next : bytes;
}

int hull_media_map_verify(hull_media_map *map, char *detail, size_t cap)
{
	/* One read of the disc as the map gives it, every digest it has
	 * taken from that read; a block no piece reaches is zero, so where
	 * the whole digest needs no zeros, only what the pieces cover is
	 * read. */
	disk_reader d = { map_disk_read, map_disk_data, map };
	char        got[65];

	if (map->regions[0] != '\0')
		return regions_check(&d, map->bytes, map->regions, map->sha[0] != '\0' ? map->sha : NULL,
		                     map->sparse, &map->listed, detail, cap);
	if (disk_digests(&d, map->bytes, map->sparse, got, NULL) != 0)
		return fail(detail, cap, "the collection's files cannot be read", strerror(errno));
	if (strcmp(map->sha, got) != 0) {
		snprintf(detail, cap, "the collection no longer gives its disc: sha256 %s, and %s was "
		         "imported", got, map->sha);
		return -1;
	}
	return 0;
}

/* --- a taking: only what changed redone ------------------------------------ */

static int by_line(const void *a, const void *b)
{
	const placed *x = *(placed *const *)a;
	const placed *y = *(placed *const *)b;

	if (x->sector != y->sector)
		return x->sector < y->sector ? -1 : 1;
	if (x->size != y->size)
		return x->size < y->size ? -1 : 1;
	if (x->offset != y->offset)
		return x->offset < y->offset ? -1 : 1;
	if (x->total != y->total)
		return x->total < y->total ? -1 : 1;
	return strcmp(x->path, y->path);
}

static int by_path(const void *a, const void *b)
{
	const placed *x = *(placed *const *)a;
	const placed *y = *(placed *const *)b;
	int           c = strcmp(x->path, y->path);

	return c != 0 ? c : x->offset < y->offset ? -1 : x->offset > y->offset;
}

static void prior_free(prior *p)
{
	for (size_t i = 0u; i < p->count; i++)
		free(p->lines[i].path);
	free(p->lines);
	free(p->by_path);
	regions_free(&p->digests);
	memset(p, 0, sizeof *p);
}

/* The collection `dir` as a taking's start: 0, or -1 where it cannot be
 * one -- no regions, another size, a file not as media.conf names it --
 * and the whole disk is taken. */
static int prior_open(const char *dir, uint64_t bytes, const hull_media_changes *changes, prior *p)
{
	uint64_t had;
	char     sha[65];
	char     top[65];
	int      sparse;
	char     path[4300];
	char     line[4400];
	FILE    *layout;
	size_t   room = 0u;

	memset(p, 0, sizeof *p);
	if (read_conf(dir, &had, sha, &p->unit, &sparse, top) != 0 || top[0] == '\0' || had != bytes ||
	    regions_read(dir, top, bytes, &p->digests) != 0)
		goto fail;
	snprintf(path, sizeof path, "%s/layout.conf", dir);
	if ((layout = fopen(path, "re")) == NULL)
		goto fail;
	while (fgets(line, sizeof line, layout) != NULL) {
		placed piece;

		if (layout_line(line, bytes, p->unit, &piece) != 0) {
			fclose(layout);
			goto fail;
		}
		if (piece.size == 0u)
			continue;
		if (p->count == room) {
			size_t  grown = room != 0u ? 2u * room : 256u;
			placed *more = realloc(p->lines, grown * sizeof *more);

			if (more == NULL) {
				fclose(layout);
				goto fail;
			}
			p->lines = more;
			room = grown;
		}
		if ((piece.path = strdup(piece.path)) == NULL) {
			fclose(layout);
			goto fail;
		}
		p->lines[p->count++] = piece;
	}
	fclose(layout);
	if ((p->by_path = malloc((p->count != 0u ? p->count : 1u) * sizeof *p->by_path)) == NULL)
		goto fail;
	for (size_t i = 0u; i < p->count; i++)
		p->by_path[i] = &p->lines[i];
	qsort(p->by_path, p->count, sizeof *p->by_path, by_path);
	p->dir = dir;
	p->changes = changes;
	return 0;
fail:
	prior_free(p);
	return -1;
}

static int written(const prior *p, uint64_t at, uint64_t n)
{
	return p->changes->written(p->changes->context, at, n);
}

/* Each region's digest: rehashed where written, else the prior's line. */
static int take_regions(walk *w, regions *out)
{
	const regions *had = &w->prior->digests;
	uint8_t       *buffer = malloc(REGION);
	size_t         k = 0u;
	disk_reader    d = { walk_read, walk_data, w };

	if (buffer == NULL)
		return -1;
	for (uint64_t at = 0u; at < w->bytes; at += REGION) {
		size_t n = w->bytes - at < REGION ? (size_t)(w->bytes - at) : REGION;
		char   sha[65];

		while (k < had->count && had->list[k].at < at)
			k++;
		if (written(w->prior, at, n)) {
			if (region_digest(&d, buffer, at, n, sha) != 0) {
				free(buffer);
				return -1;
			}
		} else if (k < had->count && had->list[k].at == at) {
			memcpy(sha, had->list[k].sha, sizeof sha);
		} else {
			sha[0] = '\0';
		}
		if (sha[0] != '\0' && regions_add(out, at, sha) != 0) {
			free(buffer);
			return -1;
		}
	}
	free(buffer);
	return 0;
}

static void mark(uint8_t *affected, uint64_t at, uint64_t n)
{
	for (uint64_t r = at / REGION; r * REGION < at + n; r++)
		affected[r / 8u] |= (uint8_t)(1u << (r % 8u));
}

static int is_marked(const uint8_t *affected, uint64_t r)
{
	return (affected[r / 8u] >> (r % 8u)) & 1u;
}

/* The bytes of region [at, at + n) that the walk's files do not give, as
 * write_quirks() finds them over the whole disk, `longest` bounding how
 * far back a piece crossing it starts. */
static int region_quirks(walk *w, const char *dir, uint64_t at, size_t n, uint64_t longest,
                         uint8_t *ours, uint8_t *theirs, hull_media_report *report)
{
	size_t   low = 0u, high = w->count;
	uint64_t from = at > longest ? at - longest : 0u;
	int      run = -1;
	uint64_t run_at = 0u;
	char     path[4400];

	memset(ours, 0, n);
	while (low < high) {
		size_t mid = low + (high - low) / 2u;

		if (w->files[mid].sector * w->unit < from)
			low = mid + 1u;
		else
			high = mid;
	}
	for (size_t i = low; i < w->count && w->files[i].sector * w->unit < at + n; i++) {
		const placed *p = &w->files[i];
		uint64_t      begin = p->sector * w->unit;
		uint64_t      start = begin > at ? begin : at;
		uint64_t      end = begin + p->size < at + n ? begin + p->size : at + n;
		char          file[8800];
		int           fd;

		if (end <= start)
			continue;
		snprintf(file, sizeof file, "%s/%s", w->root, p->path);
		if ((fd = open(file, O_RDONLY | O_CLOEXEC | O_NOFOLLOW)) < 0)
			return -1;
		if (read_all(fd, ours + (start - at), (size_t)(end - start), p->offset + (start - begin)) != 0) {
			close(fd);
			return -1;
		}
		close(fd);
	}
	if (image_read(w, theirs, n, at) != 0)
		return -1;
	for (size_t i = 0u; i < n; i += w->unit) {
		size_t piece = n - i < w->unit ? n - i : w->unit;

		if (memcmp(ours + i, theirs + i, piece) == 0) {
			if (run >= 0) {
				close(run);
				run = -1;
			}
			continue;
		}
		if (run < 0) {
			snprintf(path, sizeof path, "%s/quirks/sectors/0x%" PRIX64 ".raw", dir,
			         (at + i) / w->unit);
			run_at = at + i;
			if ((run = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644)) < 0)
				return -1;
		}
		if (write_all(run, theirs + i, piece, at + i - run_at) != 0) {
			close(run);
			return -1;
		}
		report->patch_bytes += piece;
	}
	if (run >= 0)
		close(run);
	return 0;
}

/*
 * The quirks of a taking: a region is redone where the guest wrote in it,
 * or a layout line there differs from the prior's -- a file moved, gone or
 * new, whose bytes there change what the files give -- and every other
 * region's runs are the prior's, linked. Then each region redone is held
 * to the disk: the new collection read there as a machine reads it, byte
 * for byte the disk. A region not redone is the prior's files and runs
 * over bytes nobody wrote, and the prior gave those.
 */
static int take_quirks(walk *w, const char *dir, hull_media_report *report, char *detail,
                       size_t cap)
{
	const prior    *p = w->prior;
	uint64_t        count = (w->bytes + REGION - 1u) / REGION;
	uint8_t        *affected = calloc((size_t)(count + 7u) / 8u + 1u, 1u);
	placed        **now = malloc((w->count != 0u ? w->count : 1u) * sizeof *now);
	placed        **then = malloc((p->count != 0u ? p->count : 1u) * sizeof *then);
	uint8_t        *ours = malloc(REGION);
	uint8_t        *theirs = malloc(REGION);
	size_t          now_count = 0u;
	size_t          i = 0u, j = 0u;
	uint64_t        longest = 0u;
	char            path[4300];
	DIR            *runs = NULL;
	struct dirent  *entry;
	hull_media_map *map = NULL;
	uint64_t        bytes;
	int             status = -1;

	if (affected == NULL || now == NULL || then == NULL || ours == NULL || theirs == NULL) {
		fail(detail, cap, "out of memory", NULL);
		goto done;
	}
	for (uint64_t r = 0u; r < count; r++)
		if (written(p, r * REGION, w->bytes - r * REGION < REGION ? w->bytes - r * REGION : REGION))
			mark(affected, r * REGION, 1u);
	/* The lines either side has and the other does not. */
	for (size_t k = 0u; k < w->count; k++) {
		if (w->files[k].size > longest)
			longest = w->files[k].size;
		if (w->files[k].size != 0u)
			now[now_count++] = &w->files[k];
	}
	for (size_t k = 0u; k < p->count; k++)
		then[k] = &p->lines[k];
	qsort(now, now_count, sizeof *now, by_line);
	qsort(then, p->count, sizeof *then, by_line);
	while (i < now_count || j < p->count) {
		int c = i == now_count ? 1 : j == p->count ? -1 : by_line(&now[i], &then[j]);

		if (c == 0) {
			i++;
			j++;
		} else if (c < 0) {
			mark(affected, now[i]->sector * w->unit, now[i]->size);
			i++;
		} else {
			mark(affected, then[j]->sector * p->unit, then[j]->size);
			j++;
		}
	}
	/* The prior's runs, each its region's; one crossing into another
	 * region, which this file never writes, has both redone. */
	snprintf(path, sizeof path, "%s/quirks/sectors", p->dir);
	if ((runs = opendir(path)) == NULL && errno != ENOENT) {
		fail(detail, cap, path, strerror(errno));
		goto done;
	}
	for (int pass = 0; runs != NULL && pass < 2; pass++) {
		rewinddir(runs);
		while ((entry = readdir(runs)) != NULL) {
			uint64_t    sector;
			int         used = 0;
			char        from[4700];
			char        to[4700];
			struct stat st;
			uint64_t    at;

			if (entry->d_name[0] == '.')
				continue;
			snprintf(from, sizeof from, "%s/%s", path, entry->d_name);
			if (sscanf(entry->d_name, "0x%" SCNx64 ".raw%n", &sector, &used) != 1 ||
			    entry->d_name[used] != '\0' || lstat(from, &st) != 0 || !S_ISREG(st.st_mode)) {
				fail(detail, cap, "a file in quirks/sectors is no run of this disc", entry->d_name);
				goto done;
			}
			at = sector * p->unit;
			if (pass == 0) {
				if (st.st_size != 0 && at / REGION != (at + (uint64_t)st.st_size - 1u) / REGION)
					mark(affected, at, (uint64_t)st.st_size);
				continue;
			}
			if (at >= w->bytes || is_marked(affected, at / REGION))
				continue;
			snprintf(to, sizeof to, "%s/quirks/sectors/%s", dir, entry->d_name);
			if (link(from, to) != 0) {
				fail(detail, cap, to, strerror(errno));
				goto done;
			}
			report->patch_bytes += (uint64_t)st.st_size;
		}
	}
	for (uint64_t r = 0u; r < count; r++) {
		uint64_t at = r * REGION;
		size_t   n = w->bytes - at < REGION ? (size_t)(w->bytes - at) : REGION;

		if (is_marked(affected, r) &&
		    region_quirks(w, dir, at, n, longest, ours, theirs, report) != 0) {
			fail(detail, cap, "a region's quirks cannot be written", strerror(errno));
			goto done;
		}
	}
	/* The proof, region by region. */
	if ((map = hull_media_map_open(dir, &bytes, detail, cap)) == NULL)
		goto done;
	for (uint64_t r = 0u; r < count; r++) {
		uint64_t at = r * REGION;
		size_t   n = w->bytes - at < REGION ? (size_t)(w->bytes - at) : REGION;

		if (!is_marked(affected, r))
			continue;
		if (hull_media_map_read(map, at, ours, n) != 0 || image_read(w, theirs, n, at) != 0) {
			fail(detail, cap, "a region cannot be read back", strerror(errno));
			goto done;
		}
		if (memcmp(ours, theirs, n) != 0) {
			snprintf(detail, cap, "the taking does not give the disk at 0x%" PRIX64, at);
			goto done;
		}
	}
	status = 0;
done:
	hull_media_map_close(map);
	if (runs != NULL)
		closedir(runs);
	free(affected);
	free(now);
	free(then);
	free(ours);
	free(theirs);
	return status;
}

static pthread_mutex_t media_lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;

int hull_media_write(const char *dir, int fd, char *detail, size_t cap)
{
	int status;

	pthread_mutex_lock(&media_lock);
	status = media_write_locked(dir, fd, detail, cap);
	pthread_mutex_unlock(&media_lock);
	return status;
}

int hull_media_write_raw(const char *dir, int fd, char *detail, size_t cap)
{
	int status;

	pthread_mutex_lock(&media_lock);
	status = media_write_raw_locked(dir, fd, detail, cap);
	pthread_mutex_unlock(&media_lock);
	return status;
}

int hull_media_export(const char *dir, const char *out, char *detail, size_t cap)
{
	int status;

	pthread_mutex_lock(&media_lock);
	status = media_export_locked(dir, out, detail, cap);
	pthread_mutex_unlock(&media_lock);
	return status;
}

int hull_media_import_from(const hull_media_reader *reader, uint64_t bytes, int sparse,
                           const char *dir, hull_media_report *report, char *detail, size_t cap)
{
	return hull_media_take(reader, bytes, sparse, NULL, NULL, dir, report, detail, cap);
}

int hull_media_take(const hull_media_reader *reader, uint64_t bytes, int sparse, const char *from,
                    const hull_media_changes *changes, const char *dir, hull_media_report *report,
                    char *detail, size_t cap)
{
	walk *w;
	int   status;
	prior had;
	int   incremental;

	memset(report, 0, sizeof *report);
	pthread_mutex_lock(&media_lock);
	if ((w = calloc(1u, sizeof *w)) == NULL) {
		pthread_mutex_unlock(&media_lock);
		return fail(detail, cap, "out of memory", NULL);
	}
	w->image = -1;
	w->reader = reader;
	w->owners = -1;
	w->devices = -1;
	w->modes = -1;
	w->bytes = bytes;
	w->sparse = sparse;
	incremental = from != NULL && changes != NULL && prior_open(from, bytes, changes, &had) == 0;
	if (incremental)
		w->prior = &had;
	if (mkdir(dir, 0755) != 0) {
		status = fail(detail, cap, dir, strerror(errno));
	} else {
		snprintf(w->root, sizeof w->root, "%s/files", dir);
		status = import_into(w, dir, report, detail, cap);
		if (status != 0)
			nftw(dir, remove_entry, 16, FTW_DEPTH | FTW_PHYS);
	}
	if (incremental)
		prior_free(&had);
	for (size_t i = 0u; i < w->count; i++)
		free(w->files[i].path);
	free(w->files);
	free(w);
	pthread_mutex_unlock(&media_lock);
	return status;
}

int hull_media_import(const char *image, const char *dir, hull_media_report *report, char *detail,
                      size_t cap)
{
	int status;

	pthread_mutex_lock(&media_lock);
	status = media_import_locked(image, dir, report, detail, cap);
	pthread_mutex_unlock(&media_lock);
	return status;
}
