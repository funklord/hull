/*
 * disk.c -- `hull disk write` (section 3.13): a (disk ...) written to an
 * image file or straight to a drive, then read back.
 *
 * The table is written here, as `hull export --bootable` writes its own,
 * so that one description gives one layout; each filesystem is made in
 * place by its own tool at the partition's offset -- mke2fs -E offset=,
 * mkfs.vfat --offset -- and filled by it from the tree, mke2fs reading the
 * tree as the tar a push would send, mtools copying a materialized one.
 * Two are made in an image of their own and copied: EXTLINUX's, for its
 * install, and btrfs, whose mkfs takes no offset. So
 * a drive is never the copy of an image: it is built where it is, at its
 * own size, and a filesystem made on the device zeroes what it needs the
 * way it does on any device. All as the user, no mount: a drive has to be
 * the user's to write, which is the administrator's (a group, a udev rule)
 * and nothing hull does.
 *
 * Read back: the page cache dropped first, so what is read is the drive's;
 * then the table compared with what was written, each ext filesystem
 * checked by e2fsck and a btrfs one compared with its checked image, and
 * each partition's tree dumped by debugfs, mtools or btrfs restore
 * and compared with the tree it was filled from, by diff. What the
 * comparison cannot see as the user -- owners, a device node -- e2fsck
 * holds to the filesystem's own consistency only.
 */
#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <linux/fs.h>
#include <sched.h>
#include <sys/mount.h>
#include <sys/wait.h>
#include <zlib.h>

#include "disk.h"
#include "hostnet.h"
#include "idmap.h"
#include "sha256.h"
#include "stack.h"

#define SECTOR  ((uint64_t)512u)
#define MIB     ((uint64_t)1024u * 1024u)
#define ENTRIES 128u        /* GPT's partition entries, 128 bytes each */
#define FAT_TIME "946684800" /* 2000-01-01, what mtools gives what it copies */

typedef struct work {
	hull_store *store;
	char        dir[4200];
	char        why_tool[300];
} work;

/* --- little helpers -------------------------------------------------------- */

static void put16(uint8_t *p, unsigned v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
	for (unsigned i = 0u; i < 4u; i++)
		p[i] = (uint8_t)(v >> (8u * i));
}

static void put64(uint8_t *p, uint64_t v)
{
	for (unsigned i = 0u; i < 8u; i++)
		p[i] = (uint8_t)(v >> (8u * i));
}

static uint64_t round_mib(uint64_t bytes)
{
	return (bytes + MIB - 1u) / MIB * MIB;
}

/* The first of the usual places that holds `name` as a program. */
static const char *tool(const char *name, char *out, size_t cap)
{
	static const char *const dirs[] = { "/usr/sbin", "/sbin", "/usr/bin", "/bin" };

	for (unsigned i = 0u; i < sizeof dirs / sizeof dirs[0]; i++) {
		snprintf(out, cap, "%s/%s", dirs[i], name);
		if (access(out, X_OK) == 0)
			return out;
	}
	return NULL;
}

static int run(const char *const *argv, const char *what, char *why, size_t cap)
{
	char said[600];

	if (hull_hostnet_run(argv, said, sizeof said) == 0)
		return 0;
	said[strcspn(said, "\n")] = '\0';
	snprintf(why, cap, "%s: %s", what, said);
	return -1;
}

static int need(const char *name, const char *package, char *out, size_t size, char *why,
                size_t cap)
{
	if (tool(name, out, size) != NULL)
		return 0;
	snprintf(why, cap, "%s is not installed (%s)", name, package);
	return -1;
}

/* A digest's first 16 bytes as a version 4 GUID's shape. */
static void guid_of(uint8_t out[16], const uint8_t digest[32])
{
	memcpy(out, digest, 16u);
	out[7] = (uint8_t)((out[7] & 0x0fu) | 0x40u);
	out[8] = (uint8_t)((out[8] & 0x3fu) | 0x80u);
}

/* The same as text, the way mke2fs -U takes a UUID. */
static void uuid_text(char out[37], const uint8_t digest[32])
{
	uint8_t g[16];

	guid_of(g, digest);
	snprintf(out, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
	         g[0], g[1], g[2], g[3], g[4], g[5], g[6], g[7], g[8], g[9], g[10], g[11], g[12],
	         g[13], g[14], g[15]);
}

/* A GUID from its text, as GPT holds it: the first three fields little
 * endian, the rest as written. */
static void guid_from_text(uint8_t out[16], const char *text)
{
	static const unsigned order[16] = { 3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15 };
	uint8_t               bytes[16] = { 0 };
	unsigned              n = 0u;

	for (const char *p = text; p[0] != '\0' && p[1] != '\0' && n < 16u; p++) {
		unsigned value;

		if (*p == '-')
			continue;
		sscanf(p, "%2x", &value);
		bytes[n++] = (uint8_t)value;
		p++;
	}
	for (unsigned i = 0u; i < 16u; i++)
		out[i] = bytes[order[i]];
}

/* --- the layout ------------------------------------------------------------ */

typedef struct layout {
	uint64_t bytes;
	uint64_t first[HULL_DISK_PARTITIONS];
	uint64_t length[HULL_DISK_PARTITIONS];
	uint8_t  digest[32];                    /* the disk's identity: its GUIDs, its signature */
	uint8_t  part_digest[HULL_DISK_PARTITIONS][32];
	uint64_t tree[HULL_DISK_PARTITIONS];    /* each tree's tar, in bytes; 0 for none */
} layout;

/* What a partition of `tree` bytes needs: the tree and a quarter again,
 * and 64 MiB beside it; 64 MiB with none. */
static uint64_t needs(uint64_t tree)
{
	return round_mib(tree + tree / 4u + 64u * MIB);
}

/* btrfs keeps its metadata twice and allocates it in large pieces, so it
 * wants more beside the tree than ext does. */
static uint64_t needs_on(hull_disk_fs fs, uint64_t tree)
{
	return needs(tree) + (fs == HULL_DISK_BTRFS ? 448u * MIB : 0u);
}

/* Where each partition goes on a disk of `total` bytes, or 0 for the
 * size it needs, which is then set. */
static int lay_out(const hull_disk *disk, layout *l, uint64_t total, char *why, size_t cap)
{
	uint64_t end_room = disk->gpt ? MIB : 0u;   /* GPT's copy at the end */
	uint64_t fixed = MIB + end_room;
	int      rest = -1;

	for (unsigned i = 0u; i < disk->count; i++) {
		if (disk->partition[i].bytes == 0u) {
			if (rest >= 0 || i + 1u != disk->count) {
				snprintf(why, cap, "partition %u: only the last partition may be \"rest\"", i + 1u);
				return -1;
			}
			rest = (int)i;
		} else {
			fixed += round_mib(disk->partition[i].bytes);
		}
	}
	if (total == 0u)
		total = fixed + (rest >= 0 ? needs_on(disk->partition[rest].fs, l->tree[rest]) : 0u);
	if (total < fixed + (rest >= 0 ? MIB : 0u)) {
		snprintf(why, cap, "the partitions need %" PRIu64 " MiB and the disk has %" PRIu64,
		         (fixed + (rest >= 0 ? MIB : 0u)) / MIB, total / MIB);
		return -1;
	}
	if (!disk->gpt && total / SECTOR > 0xffffffffull) {
		snprintf(why, cap, "a dos label reaches 2 TiB, and the disk is larger: (label gpt)");
		return -1;
	}
	l->bytes = total;
	{
		uint64_t at = MIB;

		for (unsigned i = 0u; i < disk->count; i++) {
			l->first[i]  = at;
			l->length[i] = disk->partition[i].bytes != 0u ? round_mib(disk->partition[i].bytes) :
			               (total - end_room - at) / MIB * MIB;
			at += l->length[i];
		}
	}
	/* Not of btrfs, which may hold the tree compressed: mkfs.btrfs says. */
	if (rest >= 0 && disk->partition[rest].fs != HULL_DISK_BTRFS && l->tree[rest] != 0u && l->length[rest] < needs(l->tree[rest]) - 64u * MIB) {
		snprintf(why, cap, "partition %d's tree needs about %" PRIu64 " MiB and the disk leaves "
		         "it %" PRIu64, rest + 1, (needs(l->tree[rest]) - 64u * MIB) / MIB,
		         l->length[rest] / MIB);
		return -1;
	}
	return 0;
}

/* The disk's identity: what it is described as, its trees and its size,
 * so that one description written to one size gives one disk. */
static void identify(const hull_disk *disk, layout *l)
{
	hull_sha256 hash;
	char        text[1400];

	hull_sha256_init(&hash);
	snprintf(text, sizeof text, "hull-disk 1 %s %" PRIu64 "\n", disk->gpt ? "gpt" : "dos",
	         l->bytes);
	hull_sha256_update(&hash, (const uint8_t *)text, strlen(text));
	for (unsigned i = 0u; i < disk->count; i++) {
		const hull_disk_partition *p = &disk->partition[i];

		snprintf(text, sizeof text, "%u %s %" PRIu64 " %d %d %d %s %s %s\n", i, p->name,
		         l->length[i], (int)p->type, p->active, (int)p->fs, p->features, p->volume,
		         p->ref);
		hull_sha256_update(&hash, (const uint8_t *)text, strlen(text));
		if (p->compress[0] != '\0')
			hull_sha256_update(&hash, (const uint8_t *)p->compress, strlen(p->compress));
	}
	hull_sha256_final(&hash, l->digest);
	for (unsigned i = 0u; i < disk->count; i++) {
		uint8_t index = (uint8_t)i;

		hull_sha256_init(&hash);
		hull_sha256_update(&hash, l->digest, 32u);
		hull_sha256_update(&hash, &index, 1u);
		hull_sha256_final(&hash, l->part_digest[i]);
	}
}

/* --- the table ------------------------------------------------------------- */

/* A CHS address of `lba`, as a 255-head, 63-sector BIOS reads it; the
 * largest where it is past what CHS can say. */
static void chs(uint8_t out[3], uint64_t lba)
{
	uint64_t cylinder = lba / (255u * 63u);
	unsigned head = (unsigned)(lba / 63u % 255u);
	unsigned sector = (unsigned)(lba % 63u + 1u);

	if (cylinder > 1023u) {
		out[0] = 0xfeu, out[1] = 0xffu, out[2] = 0xffu;
		return;
	}
	out[0] = (uint8_t)head;
	out[1] = (uint8_t)(sector | (cylinder >> 2 & 0xc0u));
	out[2] = (uint8_t)cylinder;
}

/* FAT32 from 512 MiB, FAT16 below, as make_vfat makes it. */
static int fat32(uint64_t length)
{
	return length >= 512u * MIB;
}

static uint8_t dos_type(hull_disk_type type, uint64_t length)
{
	switch (type) {
	case HULL_DISK_EFI:  return 0xefu;
	case HULL_DISK_FAT:  return fat32(length) ? 0x0cu : 0x0eu;  /* FAT32 or FAT16, by LBA */
	case HULL_DISK_SWAP: return 0x82u;
	default:             return 0x83u;
	}
}

static const char *gpt_type(hull_disk_type type)
{
	switch (type) {
	case HULL_DISK_EFI:  return "C12A7328-F81F-11D2-BA4B-00A0C93EC93B";
	case HULL_DISK_FAT:  return "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7";
	case HULL_DISK_BIOS: return "21686148-6449-6E6F-744E-656564454649";
	case HULL_DISK_SWAP: return "0657FD6D-A4AB-43C4-84E5-0933C84B4F4F";
	default:             return "0FC63DAF-8483-4772-8E79-3D69D8477DE4";
	}
}

/* The boot code, the first 440 bytes of `path`, into `mbr`. */
static int boot_code(const char *path, uint8_t *mbr, char *why, size_t cap)
{
	struct stat is;
	int         fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t     got;

	if (fd < 0 || fstat(fd, &is) != 0) {
		snprintf(why, cap, "the boot code, %s: %s", path, strerror(errno));
		if (fd >= 0)
			close(fd);
		return -1;
	}
	/* 440 bytes of code; 446 or 512 is a whole first sector's worth,
	 * mbr.bin's or a dump's, its code first. */
	if (is.st_size != 440 && is.st_size != 446 && is.st_size != 512) {
		close(fd);
		snprintf(why, cap, "the boot code, %s, is %lld bytes, and a first sector's code is 440 "
		         "(or 446 or 512, of which the first 440)", path, (long long)is.st_size);
		return -1;
	}
	got = pread(fd, mbr, 440u, 0);
	close(fd);
	if (got != 440) {
		snprintf(why, cap, "the boot code, %s, could not be read", path);
		return -1;
	}
	return 0;
}

/* The table's sectors: the first, and for GPT its header and entries at
 * both ends. Each region into `regions`, to be written and read back. */
typedef struct region {
	uint64_t at;
	size_t   length;
	uint8_t *data;
} region;

typedef struct table {
	uint8_t mbr[SECTOR];
	uint8_t primary[SECTOR];
	uint8_t backup[SECTOR];
	uint8_t entries[ENTRIES * 128u];
	region  region[5];
	unsigned count;
} table;

static void gpt_header(uint8_t *h, uint64_t self, uint64_t other, uint64_t entries,
                       uint64_t last_usable, const uint8_t disk[16], uint32_t entries_crc)
{
	memset(h, 0, SECTOR);
	memcpy(h, "EFI PART", 8u);
	put32(h + 8, 0x00010000u);
	put32(h + 12, 92u);
	put64(h + 24, self);
	put64(h + 32, other);
	put64(h + 40, 34u);
	put64(h + 48, last_usable);
	memcpy(h + 56, disk, 16u);
	put64(h + 72, entries);
	put32(h + 80, ENTRIES);
	put32(h + 84, 128u);
	put32(h + 88, entries_crc);
	put32(h + 16, (uint32_t)crc32(0L, h, 92u));
}

static int make_table(const hull_disk *disk, const layout *l, table *t, char *why, size_t cap)
{
	uint64_t sectors = l->bytes / SECTOR;

	memset(t, 0, sizeof *t);
	if (disk->boot[0] != '\0' && boot_code(disk->boot, t->mbr, why, cap) != 0)
		return -1;
	t->mbr[510] = 0x55u, t->mbr[511] = 0xaau;
	if (!disk->gpt) {
		/* The disk's signature, from its identity. */
		memcpy(t->mbr + 440, l->digest, 4u);
		for (unsigned i = 0u; i < disk->count; i++) {
			uint8_t *e = t->mbr + 446 + 16u * i;
			uint64_t first = l->first[i] / SECTOR;
			uint64_t count = l->length[i] / SECTOR;

			e[0] = disk->partition[i].active ? 0x80u : 0x00u;
			chs(e + 1, first);
			e[4] = dos_type(disk->partition[i].type, l->length[i]);
			chs(e + 5, first + count - 1u);
			put32(e + 8, (uint32_t)first);
			put32(e + 12, (uint32_t)count);
		}
		t->region[t->count++] = (region){ 0u, SECTOR, t->mbr };
		return 0;
	}
	{
		uint8_t  disk_guid[16];
		uint32_t crc;
		uint64_t last = sectors - 1u;

		guid_of(disk_guid, l->digest);
		for (unsigned i = 0u; i < disk->count; i++) {
			uint8_t *e = t->entries + 128u * i;
			uint8_t  own[16];

			guid_from_text(e, gpt_type(disk->partition[i].type));
			guid_of(own, l->part_digest[i]);
			memcpy(e + 16, own, 16u);
			put64(e + 32, l->first[i] / SECTOR);
			put64(e + 40, (l->first[i] + l->length[i]) / SECTOR - 1u);
			/* Bit 2, legacy BIOS bootable: what gptmbr.bin looks for. */
			put64(e + 48, disk->partition[i].active ? 4u : 0u);
			for (unsigned k = 0u; disk->partition[i].name[k] != '\0' && k < 36u; k++)
				put16(e + 56 + 2u * k, (unsigned char)disk->partition[i].name[k]);
		}
		crc = (uint32_t)crc32(0L, t->entries, sizeof t->entries);
		/* The protective MBR: one partition of type 0xEE over the disk,
		 * the boot code before it. */
		t->mbr[446 + 1] = 0x00u, t->mbr[446 + 2] = 0x02u, t->mbr[446 + 3] = 0x00u;
		t->mbr[446 + 4] = 0xeeu;
		t->mbr[446 + 5] = 0xffu, t->mbr[446 + 6] = 0xffu, t->mbr[446 + 7] = 0xffu;
		put32(t->mbr + 446 + 8, 1u);
		put32(t->mbr + 446 + 12, last > 0xffffffffull ? 0xffffffffu : (uint32_t)last);
		gpt_header(t->primary, 1u, last, 2u, sectors - 34u, disk_guid, crc);
		gpt_header(t->backup, last, 1u, sectors - 33u, sectors - 34u, disk_guid, crc);
		t->region[t->count++] = (region){ 0u, SECTOR, t->mbr };
		t->region[t->count++] = (region){ SECTOR, SECTOR, t->primary };
		t->region[t->count++] = (region){ 2u * SECTOR, sizeof t->entries, t->entries };
		t->region[t->count++] = (region){ (sectors - 33u) * SECTOR, sizeof t->entries,
		                                  t->entries };
		t->region[t->count++] = (region){ last * SECTOR, SECTOR, t->backup };
	}
	return 0;
}

static int write_at(int fd, const void *data, size_t n, uint64_t at)
{
	for (size_t done = 0u; done < n;) {
		ssize_t wrote = pwrite(fd, (const uint8_t *)data + done, n - done, (off_t)(at + done));

		if (wrote < 0 && errno == EINTR)
			continue;
		if (wrote <= 0)
			return -1;
		done += (size_t)wrote;
	}
	return 0;
}

/* Zeros over `n` bytes at `at`: what an earlier table or filesystem left
 * there, which a tool reading this disk might otherwise believe. */
static int zero(int fd, uint64_t at, uint64_t n)
{
	static const uint8_t zeros[65536];

	while (n > 0u) {
		size_t piece = n < sizeof zeros ? (size_t)n : sizeof zeros;

		if (write_at(fd, zeros, piece, at) != 0)
			return -1;
		at += piece;
		n -= piece;
	}
	return 0;
}

/* --- the target ------------------------------------------------------------ */

/* Whether the block device `dev`, or a partition of it, is mounted or a
 * swap: by its numbers, in mountinfo, and by name in /proc/swaps. */
static int in_use(dev_t dev, const char *target, char *why, size_t cap)
{
	char   line[8192];
	char   base[256];
	char   path[600];
	dev_t  devs[64];
	char   names[64][256];
	unsigned count = 0u;
	FILE  *file;
	DIR   *dir;
	struct dirent *each;

	devs[count] = dev;
	snprintf(names[count++], sizeof names[0], "%s", target);
	snprintf(path, sizeof path, "/sys/dev/block/%u:%u", major(dev), minor(dev));
	/* A partition of the disk is a directory of its own under it, with
	 * a `partition` file and its numbers in `dev`. */
	if ((dir = opendir(path)) != NULL) {
		while ((each = readdir(dir)) != NULL && count < 64u) {
			char     file_path[900];
			unsigned maj, min;
			FILE    *f;

			snprintf(file_path, sizeof file_path, "%s/%s/partition", path, each->d_name);
			if (each->d_name[0] == '.' || access(file_path, F_OK) != 0)
				continue;
			snprintf(file_path, sizeof file_path, "%s/%s/dev", path, each->d_name);
			if ((f = fopen(file_path, "re")) == NULL)
				continue;
			if (fscanf(f, "%u:%u", &maj, &min) == 2) {
				devs[count] = makedev(maj, min);
				snprintf(names[count++], sizeof names[0], "/dev/%.240s", each->d_name);
			}
			fclose(f);
		}
		closedir(dir);
	}
	if ((file = fopen("/proc/self/mountinfo", "re")) != NULL) {
		while (fgets(line, sizeof line, file) != NULL) {
			unsigned maj, min;

			if (sscanf(line, "%*s %*s %u:%u", &maj, &min) != 2)
				continue;
			for (unsigned i = 0u; i < count; i++)
				if (devs[i] == makedev(maj, min)) {
					fclose(file);
					snprintf(why, cap, "%s is mounted: unmount it first", names[i]);
					return 1;
				}
		}
		fclose(file);
	}
	if ((file = fopen("/proc/swaps", "re")) != NULL) {
		while (fgets(line, sizeof line, file) != NULL) {
			if (sscanf(line, "%255s", base) != 1)
				continue;
			for (unsigned i = 0u; i < count; i++)
				if (strcmp(base, names[i]) == 0) {
					fclose(file);
					snprintf(why, cap, "%s is a swap in use", names[i]);
					return 1;
				}
		}
		fclose(file);
	}
	return 0;
}

int hull_file_beside(const char *target, char *real, char *part, size_t cap, char *why, size_t why_cap)
{
	struct stat is;
	int         there = stat(target, &is) == 0;
	int         fd;

	if (there && !S_ISREG(is.st_mode)) {
		snprintf(why, why_cap, "%s is not a file", target);
		return -1;
	}
	if ((there && realpath(target, real) == NULL) ||
	    (!there && snprintf(real, PATH_MAX, "%s", target) >= PATH_MAX) ||
	    (size_t)snprintf(part, cap, "%s.part-%ld", real, (long)getpid()) >= cap) {
		snprintf(why, why_cap, "%s: %s", target, there ? strerror(errno) : "its path is too long");
		return -1;
	}
	if (there && access(real, W_OK) != 0) {
		snprintf(why, why_cap, "%s: %s", target, strerror(errno));
		return -1;
	}
	if ((fd = open(part, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644)) < 0) {
		snprintf(why, why_cap, "%s: %s", part, strerror(errno));
		return -1;
	}
	if (there && fchmod(fd, is.st_mode & 0777u) != 0) {
		snprintf(why, why_cap, "%s: %s", part, strerror(errno));
		close(fd);
		unlink(part);
		return -1;
	}
	return fd;
}

/* The target open to write: a block device, held to be free and sized;
 * or a file, made anew at `part`, beside the one at `real` it is to be. Its
 * size into `*bytes`, 0 for a file. */
static int open_target(const char *target, char *real, char *part, size_t part_cap, int *device,
                       uint64_t *bytes, char *why, size_t cap)
{
	struct stat is;
	int         fd;

	*device = 0;
	*bytes = 0u;
	if (stat(target, &is) == 0 && S_ISBLK(is.st_mode)) {
		*device = 1;
		if (in_use(is.st_rdev, target, why, cap) != 0)
			return -1;
		/* O_EXCL on a block device: refused while anything holds it --
		 * a mount, a device mapper, another writer -- and checked here
		 * then let go, each tool opening it after. */
		if ((fd = open(target, O_RDWR | O_EXCL | O_CLOEXEC)) < 0) {
			snprintf(why, cap, errno == EACCES || errno == EPERM ?
			         "%s is not the user's to write: a group such as disk, or a udev rule, is "
			         "the administrator's to give" : "%s: %s", target, strerror(errno));
			return -1;
		}
		if (ioctl(fd, BLKGETSIZE64, bytes) != 0 || *bytes < 4u * MIB) {
			snprintf(why, cap, "%s: its size cannot be read, or it is under 4 MiB", target);
			close(fd);
			return -1;
		}
		*bytes = *bytes / MIB * MIB;
		return fd;
	}
	if (stat(target, &is) == 0 && !S_ISREG(is.st_mode)) {
		snprintf(why, cap, "%s is neither a block device nor a file", target);
		return -1;
	}
	return hull_file_beside(target, real, part, part_cap, why, cap);
}

/* --- the trees ------------------------------------------------------------- */

static int tar_sink(void *context, const uint8_t *data, size_t n)
{
	return write_at(*(int *)context, data, n, (uint64_t)lseek(*(int *)context, 0, SEEK_CUR)) ==
	       0 && lseek(*(int *)context, (off_t)n, SEEK_CUR) >= 0 ? 0 : -1;
}

/* Partition `i`'s tree as a tar, `pN.tar` in the work, its size into
 * `*bytes`. */
static int tree_tar(work *w, const hull_disk_partition *p, unsigned i, uint64_t *bytes, char *why,
                    size_t cap)
{
	char        path[4300];
	char        arch[64];
	struct stat is;
	int         fd;

	snprintf(path, sizeof path, "%s/p%u.tar", w->dir, i + 1u);
	if ((fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600)) < 0) {
		snprintf(why, cap, "%s: %s", path, strerror(errno));
		return -1;
	}
	if (hull_store_layer(w->store, p->ref, tar_sink, &fd, arch, why, cap) != 0) {
		close(fd);
		return -1;
	}
	if (fstat(fd, &is) != 0 || close(fd) != 0) {
		snprintf(why, cap, "%s: %s", path, strerror(errno));
		return -1;
	}
	*bytes = (uint64_t)is.st_size;
	return 0;
}

/* --- the filesystems -------------------------------------------------------- */

/* `bytes` of the file `image` at `at` of `target`, and onto the disk: every
 * byte, zeros too, or with `sparse`, for a target just made and so zeros
 * already, only what the image holds. 0, or -1 with errno. */
static int copy_in(const char *image, const char *target, uint64_t at, uint64_t bytes, int sparse)
{
	static uint8_t buffer[1u << 20];
	int            from = open(image, O_RDONLY | O_CLOEXEC);
	int            to = open(target, O_WRONLY | O_CLOEXEC);
	uint64_t       done = 0u;
	int            failed = from < 0 || to < 0;
	int            saved;

	while (!failed && done < bytes) {
		size_t  want = bytes - done < sizeof buffer ? (size_t)(bytes - done) : sizeof buffer;
		ssize_t got;

		if (sparse) {
			off_t data = lseek(from, (off_t)done, SEEK_DATA);

			if (data < 0 && errno == ENXIO)
				break;   /* a hole to its end */
			if (data < 0) {
				failed = 1;
				break;
			}
			if ((uint64_t)data != done) {
				done = (uint64_t)data;
				continue;
			}
		}
		got = pread(from, buffer, want, (off_t)done);
		if (got == 0)
			errno = EIO;
		if (got <= 0 || write_at(to, buffer, (size_t)got, at + done) != 0)
			failed = 1;
		else
			done += (uint64_t)got;
	}
	if (!failed && fsync(to) != 0)
		failed = 1;
	saved = errno;
	if (from >= 0)
		close(from);
	if (to >= 0)
		close(to);
	errno = saved;
	return failed ? -1 : 0;
}

/* The ext filesystem `at`, a file or a drive's `PATH?offset=N`, grown to
 * `bytes`. */
static int grow_ext(const char *e2fsck, const char *resize2fs, const char *at, uint64_t bytes,
                    unsigned i, char *why, size_t cap)
{
	char        size[32];
	char        what[80];
	const char *check[] = { e2fsck, "-f", "-y", at, NULL };
	const char *grow[] = { resize2fs, at, size, NULL };
	char        said[600];

	snprintf(size, sizeof size, "%" PRIu64 "k", bytes / 1024u);
	hull_hostnet_run(check, said, sizeof said);  /* resize2fs asks for a check first */
	snprintf(what, sizeof what, "partition %u could not be grown to its size", i + 1u);
	return run(grow, what, why, cap);
}

/* EXTLINUX for partition `i`, in its directory `place`. The files it may
 * load, those beside that directory, are written over themselves first:
 * mke2fs leaves a block of zeros out, and EXTLINUX reads a file with a hole
 * as an I/O error -- Debian's kernel has such blocks (2026-12-10). Its
 * install wants the filesystem mounted
 * (it finds ldlinux.sys's blocks by FIBMAP), which as the user only a
 * guest's root can do. So the partition is made as an image of its own,
 * at what its tree needs, given to a hull vm as a volume whose guest runs
 * `extlinux --install`, and is copied to its place -- on a drive zeros
 * too, so nothing it held before is read as its inode tables -- and grown
 * to the partition by resize2fs, which moves no file and so keeps the
 * sectors EXTLINUX recorded. */
static int install_extlinux(work *w, const char *target, unsigned i, const layout *l,
                            const char *place, const char *image, uint64_t bytes, char *why, size_t cap)
{
	char        self[4096];
	char        conf[4300];
	char        what[80];
	char        e2fsck[300], resize2fs[300], extlinux[300];
	FILE       *file;
	struct stat st;
	ssize_t     n = readlink("/proc/self/exe", self, sizeof self - 1u);
	int         written;

	if (n <= 0) {
		snprintf(why, cap, "hull cannot find itself to start the vm EXTLINUX installs in");
		return -1;
	}
	self[n] = '\0';
	if (need("extlinux", "extlinux", extlinux, sizeof extlinux, why, cap) != 0 ||
	    need("e2fsck", "e2fsprogs", e2fsck, sizeof e2fsck, why, cap) != 0 ||
	    need("resize2fs", "e2fsprogs", resize2fs, sizeof resize2fs, why, cap) != 0)
		return -1;
	snprintf(conf, sizeof conf, "%s/extlinux.conf", w->dir);
	if ((file = fopen(conf, "we")) == NULL) {
		snprintf(why, cap, "%s: %s", conf, strerror(errno));
		return -1;
	}
	/* The host's tree is the guest's, so its extlinux is the host's. */
	written = fprintf(file, "(machine (source \"dir:/\") (backend vm) (mutable overlay) "
	                  "(network none) (memory \"512M\") (volumes (volume (block \"%s\") "
	                  "(guest \"/disk\"))) (command \"/bin/sh\" \"-c\" \"mkdir -p "
	                  "/disk%s && find /disk%s/.. -type f -size +0 -exec /bin/sh -c 'for f do dd "
	                  "if=\\\"$f\\\" of=\\\"$f\\\" bs=1M conv=notrunc status=none || exit 1; done' "
	                  "sh {} + && %s --install /disk%s\"))\n", image, place, place, extlinux,
	                  place) > 0;
	if ((fclose(file) != 0) | !written) {
		snprintf(why, cap, "%s could not be written", conf);
		return -1;
	}
	{
		const char *run_vm[] = { self, "run", "-f", conf, NULL };

		snprintf(what, sizeof what, "EXTLINUX could not be installed in partition %u's vm",
		         i + 1u);
		if (run(run_vm, what, why, cap) != 0)
			return -1;
	}
	/* An image file's filesystem is grown before it is copied: resize2fs
	 * cuts a regular file to the filesystem's own size with no regard to
	 * an offset, which left a disk short by what stood before the
	 * partition, or without the partitions before it. A drive is not cut,
	 * so there it is grown in place, after. */
	if (stat(target, &st) != 0) {
		snprintf(why, cap, "%s: %s", target, strerror(errno));
		return -1;
	}
	if (S_ISREG(st.st_mode) && l->length[i] > bytes) {
		if (grow_ext(e2fsck, resize2fs, image, l->length[i], i, why, cap) != 0)
			return -1;
		bytes = l->length[i];
	}
	if (copy_in(image, target, l->first[i], bytes, S_ISREG(st.st_mode)) != 0) {
		snprintf(why, cap, "partition %u could not be written: %s", i + 1u, strerror(errno));
		return -1;
	}
	if (l->length[i] > bytes) {
		char at[4400];

		snprintf(at, sizeof at, "%s?offset=%" PRIu64, target, l->first[i]);
		return grow_ext(e2fsck, resize2fs, at, l->length[i], i, why, cap);
	}
	return 0;
}

static int make_ext(work *w, const char *target, const hull_disk_partition *p, unsigned i,
                    const layout *l, char *why, size_t cap)
{
	char        mke2fs[300];
	char        uuid[37];
	char        options[200];
	char        size[32];
	char        tar[4300];
	char        image[4300] = "";
	char        what[80];
	const char *argv[24];
	unsigned    n = 0u;
	uint64_t    part_bytes = 0u;

	if (need("mke2fs", "e2fsprogs", mke2fs, sizeof mke2fs, why, cap) != 0)
		return -1;
	uuid_text(uuid, l->part_digest[i]);
	/* For EXTLINUX, an image of its own at what the tree needs; else at
	 * the partition's place. */
	if (p->extlinux) {
		uint64_t bytes = needs(l->tree[i]);

		if (bytes > l->length[i])
			bytes = l->length[i];
		snprintf(image, sizeof image, "%s/p%u.img", w->dir, i + 1u);
		snprintf(options, sizeof options, "hash_seed=%s,root_owner=0:0", uuid);
		snprintf(size, sizeof size, "%" PRIu64 "k", bytes / 1024u);
		part_bytes = bytes;
	} else {
		snprintf(options, sizeof options, "hash_seed=%s,root_owner=0:0,offset=%" PRIu64, uuid,
		         l->first[i]);
		snprintf(size, sizeof size, "%" PRIu64 "k", l->length[i] / 1024u);
	}
	snprintf(tar, sizeof tar, "%s/p%u.tar", w->dir, i + 1u);
	argv[n++] = "env";
	argv[n++] = "E2FSPROGS_FAKE_TIME=1";
	argv[n++] = mke2fs;
	argv[n++] = "-q";
	argv[n++] = "-F";
	argv[n++] = "-t";
	argv[n++] = p->fs == HULL_DISK_EXT2 ? "ext2" : p->fs == HULL_DISK_EXT3 ? "ext3" : "ext4";
	argv[n++] = "-U";
	argv[n++] = uuid;
	argv[n++] = "-E";
	argv[n++] = options;
	if (p->features[0] != '\0') {
		argv[n++] = "-O";
		argv[n++] = p->features;
	}
	if (p->extlinux) {
		/* Not the 1 KiB a small filesystem is given: as few of the
		 * loader's reads as a large one's. */
		argv[n++] = "-b";
		argv[n++] = "4096";
	}
	if (p->volume[0] != '\0') {
		argv[n++] = "-L";
		argv[n++] = p->volume;
	}
	if (p->ref[0] != '\0') {
		argv[n++] = "-d";
		argv[n++] = tar;
	}
	argv[n++] = p->extlinux ? image : target;
	argv[n++] = size;
	argv[n] = NULL;
	snprintf(what, sizeof what, "partition %u's filesystem could not be made", i + 1u);
	if (run(argv, what, why, cap) != 0)
		return -1;
	if (!p->extlinux)
		return 0;
	{
		char hex[65];
		char none[600];
		int  boot = p->boot_tree;

		/* A tree with no /boot is one's contents, as the /boot of another
		 * that (subtree "/boot") takes: the loader goes in its /extlinux. */
		if (!boot && p->ref[0] != '\0')
			boot = hull_store_part(w->store, p->ref, "/boot", NULL, hex, none, sizeof none) != 0;
		return install_extlinux(w, target, i, l, boot ? "/extlinux" : "/boot/extlinux", image,
		                        part_bytes, why, cap);
	}
}

/* An mtools configuration of the work's own: no ~/.mtoolsrc read, and no
 * check of a FAT just made. */
static int mtools_rc(work *w, char *setting, size_t size, char *why, size_t cap)
{
	char  path[4300];
	FILE *file;
	int   written;

	snprintf(path, sizeof path, "%s/mtoolsrc", w->dir);
	if ((file = fopen(path, "we")) == NULL) {
		snprintf(why, cap, "%s: %s", path, strerror(errno));
		return -1;
	}
	written = fputs("mtools_skip_check=1\n", file) >= 0;
	if ((fclose(file) != 0) | !written) {
		snprintf(why, cap, "%s could not be written", path);
		return -1;
	}
	snprintf(setting, size, "MTOOLSRC=%s", path);
	return 0;
}

/* Partition `i`'s tree materialized at `sN` in the work; with `gives`, the
 * filesystem has the owners and capabilities this copy cannot hold. */
static int materialize(work *w, const hull_disk_partition *p, unsigned i, int gives, char *dir,
                       size_t size, char *why, size_t cap)
{
	uint64_t skipped = 0u;

	w->store->gives = gives;
	snprintf(dir, size, "%s/s%u", w->dir, i + 1u);
	return hull_store_materialize(w->store, p->ref, dir, &skipped, why, cap);
}

/* Two names in one directory of `dir`, or below, that differ only in
 * case: FAT folds case, so they would be one name on the disk and the tree
 * could not be what it read back as. The first such pair into `first` and
 * `second`, 1; 0 for none; -1 where the tree cannot be read. */
static int case_collision(const char *dir, char *first, char *second, size_t cap)
{
	DIR           *d = opendir(dir);
	struct dirent *e;
	char         **names = NULL;
	size_t         count = 0u, room = 0u;
	int            found = 0;

	if (d == NULL)
		return -1;
	while ((e = readdir(d)) != NULL) {
		if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
			continue;
		if (count == room) {
			char **grown = realloc(names, (room = room != 0u ? 2u * room : 64u) * sizeof *grown);

			if (grown == NULL) {
				found = -1;
				break;
			}
			names = grown;
		}
		if ((names[count] = strdup(e->d_name)) == NULL) {
			found = -1;
			break;
		}
		count++;
	}
	closedir(d);
	for (size_t i = 0u; found == 0 && i < count; i++)
		for (size_t k = i + 1u; found == 0 && k < count; k++)
			if (strcasecmp(names[i], names[k]) == 0) {
				snprintf(first, cap, "%s/%s", dir, names[i]);
				snprintf(second, cap, "%s/%s", dir, names[k]);
				found = 1;
			}
	for (size_t i = 0u; found == 0 && i < count; i++) {
		char        path[PATH_MAX];
		struct stat is;

		snprintf(path, sizeof path, "%s/%s", dir, names[i]);
		if (lstat(path, &is) == 0 && S_ISDIR(is.st_mode))
			found = case_collision(path, first, second, cap);
	}
	for (size_t i = 0u; i < count; i++)
		free(names[i]);
	free(names);
	return found;
}

/* `text` to /proc/self/`name`, for this process's id maps. */
static int proc_self(const char *name, const char *text)
{
	char path[64];
	int  fd;
	int  ok;

	snprintf(path, sizeof path, "/proc/self/%s", name);
	if ((fd = open(path, O_WRONLY | O_CLOEXEC)) < 0)
		return -1;
	ok = write(fd, text, strlen(text)) == (ssize_t)strlen(text);
	close(fd);
	return ok ? 0 : -1;
}

/* In a child of run_owned(), its ids mapped: the tree at `source` under an
 * overlay in `stage`, its owners given there, and `argv` run on it. 0, or
 * -1 with `why`. */
static int owned(const char *const *argv, const char *source, const char *stage, int owners,
                 char *why, size_t cap)
{
	hull_stack  stack = { .layer = { (char *)source }, .count = 1u };
	char        prefix[4400];
	const char *failed;

	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0) {
		snprintf(why, cap, "making mounts private: %s", strerror(errno));
		return -1;
	}
	if ((failed = hull_stack_stage(&stack, stage)) != NULL) {
		snprintf(why, cap, "the tree's overlay: %s: %s", failed, strerror(errno));
		return -1;
	}
	snprintf(prefix, sizeof prefix, "%s/merged/", stage);
	if (hull_give_owners(owners, prefix, 2) != 0u) {
		snprintf(why, cap, "the tree has owners that could not be given: an id outside the "
		         "user's range in /etc/subuid or /etc/subgid, or no memory for their files");
		return -1;
	}
	return hull_hostnet_run(argv, why, cap);
}

/* `argv` run as root of a user namespace, as the user, where the tree at
 * `source` -- `p`'s, materialized, every file of it the user's -- is seen
 * at `stage`/merged with its own owners: what a mkfs that reads a directory
 * records is what is on disk, and no file of another owner is put there.
 * 0, or -1 with `why`. */
static int run_owned(work *w, const char *const *argv, const hull_disk_partition *p,
                     unsigned i, const char *source, const char *stage, char *why, size_t cap)
{
	char     path[4300];
	uint64_t count = 0u;
	int      owners;
	int      ready[2], decide[2], said[2];
	int      status = 0;
	char     answer = 0;
	ssize_t  got = 0;
	pid_t    pid;

	snprintf(path, sizeof path, "%s/o%u", w->dir, i + 1u);
	if (mkdir(stage, 0700) != 0 ||
	    (owners = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600)) < 0) {
		snprintf(why, cap, "%.600s: %s", path, strerror(errno));
		return -1;
	}
	if (hull_store_owners(w->store, p->ref, owners, &count, why, cap) != 0 ||
	    lseek(owners, 0, SEEK_SET) != 0) {
		close(owners);
		return -1;
	}
	if (pipe2(ready, O_CLOEXEC) != 0) {
		snprintf(why, cap, "%s", strerror(errno));
		close(owners);
		return -1;
	}
	if (pipe2(decide, O_CLOEXEC) != 0) {
		snprintf(why, cap, "%s", strerror(errno));
		close(ready[0]), close(ready[1]), close(owners);
		return -1;
	}
	if (pipe2(said, O_CLOEXEC) != 0) {
		snprintf(why, cap, "%s", strerror(errno));
		close(ready[0]), close(ready[1]), close(decide[0]), close(decide[1]), close(owners);
		return -1;
	}
	pid = fork();
	if (pid == 0) {
		char  words[900] = "";
		char  ids[64];
		uid_t uid = getuid();
		gid_t gid = getgid();
		int   result = -1;

		close(ready[0]), close(decide[1]), close(said[0]);
		/* Mapped from outside where the user has a range; else its one
		 * id, which is enough where the tree is all root's. */
		if (unshare(CLONE_NEWUSER | CLONE_NEWNS) != 0) {
			snprintf(words, sizeof words, "a user namespace: %s", strerror(errno));
		} else if (write(ready[1], "r", 1u) != 1 || read(decide[0], &answer, 1u) != 1) {
			snprintf(words, sizeof words, "its user namespace was not mapped");
		} else {
			int mapped = answer == 'M';

			if (!mapped && count != 0u) {
				snprintf(words, sizeof words, "its tree has owners other than root, or "
				         "files with capabilities, which want a "
				         "range of the user's in /etc/subuid and /etc/subgid, and newuidmap "
				         "(uidmap)");
			} else if (!mapped) {
				snprintf(ids, sizeof ids, "0 %u 1", (unsigned)uid);
				mapped = proc_self("uid_map", ids) == 0 && proc_self("setgroups", "deny") == 0;
				snprintf(ids, sizeof ids, "0 %u 1", (unsigned)gid);
				if (!(mapped = mapped && proc_self("gid_map", ids) == 0))
					snprintf(words, sizeof words, "mapping its ids: %s", strerror(errno));
			}
			if (mapped)
				result = owned(argv, source, stage, owners, words, sizeof words);
		}
		if (result != 0 && write(said[1], words, strlen(words)) < 0)
			_exit(2);
		_exit(result == 0 ? 0 : 1);
	}
	close(ready[1]), close(decide[0]), close(said[1]), close(owners);
	if (pid > 0 && read(ready[0], &answer, 1u) == 1) {
		answer = hull_map_many(pid, getuid(), getgid()) ? 'M' : 'S';
		if (write(decide[1], &answer, 1u) != 1) {
			/* the child reads its end closed, and says so */
		}
	}
	close(ready[0]), close(decide[1]);
	while (pid > 0 && got < (ssize_t)cap - 1) {
		ssize_t n = read(said[0], why + got, cap - 1u - (size_t)got);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		got += n;
	}
	close(said[0]);
	why[got] = '\0';
	while (pid > 0 && waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
	if (pid > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0)
		return 0;
	if (got == 0)
		snprintf(why, cap, "%s did not run", argv[0]);
	return -1;
}

/* --- btrfs's size --- */

static uint64_t get64(const uint8_t *p)
{
	uint64_t v = 0u;

	for (unsigned i = 0u; i < 8u; i++)
		v |= (uint64_t)p[i] << (8u * i);
	return v;
}

static uint32_t get32(const uint8_t *p)
{
	return (uint32_t)get64((const uint8_t[8]){ p[0], p[1], p[2], p[3] });
}

/* A btrfs block's checksum, crc32c of all after it, in its first bytes. */
static void btrfs_sum(uint8_t *block, size_t length)
{
	uint32_t sum = 0xffffffffu;

	for (size_t i = 32u; i < length; i++) {
		sum ^= block[i];
		for (unsigned k = 0u; k < 8u; k++)
			sum = (sum >> 1) ^ ((sum & 1u) != 0u ? 0x82f63b78u : 0u);
	}
	put32(block, ~sum);
}

#define BTRFS_SUPER     65536u   /* the first superblock's place, and a superblock's fields, */
#define BTRFS_ROOT      88u      /* by its on-disk format: the chunk tree's root */
#define BTRFS_TOTAL     112u     /* total_bytes */
#define BTRFS_NODE      148u     /* nodesize */
#define BTRFS_ARRAY     160u     /* sys_chunk_array's length */
#define BTRFS_SUM_TYPE  196u     /* 0, crc32c */
#define BTRFS_LEVEL     199u     /* the chunk tree's root's level */
#define BTRFS_DEVICE    201u     /* its device's item, the total at 8 in it */
#define BTRFS_CHUNKS    811u     /* sys_chunk_array */
#define BTRFS_HEADER    101u     /* a node's header, its count at 96, level at 100 */
#define BTRFS_DEV_ITEM  216u     /* a device item's key type */

/* Where the logical `at` is on the device, by the system chunks the
 * superblock lists: up to two copies. How many. */
static unsigned btrfs_places(const uint8_t *super, uint64_t at, uint64_t place[2])
{
	uint32_t length = get32(super + BTRFS_ARRAY);
	unsigned found = 0u;

	for (uint32_t i = 0u; length <= 2048u && i + 17u + 48u <= length;) {
		const uint8_t *key = super + BTRFS_CHUNKS + i;
		const uint8_t *chunk = key + 17;
		uint64_t       start = get64(key + 9);
		unsigned       stripes = (unsigned)chunk[44] | (unsigned)chunk[45] << 8;

		if (i + 17u + 48u + 32u * stripes > length)
			break;
		if (at >= start && at - start < get64(chunk))
			for (unsigned k = 0u; k < stripes && found < 2u; k++)
				place[found++] = get64(chunk + 48u + 32u * k + 8u) + (at - start);
		i += 17u + 48u + 32u * stripes;
	}
	return found;
}

/* The btrfs in the file `image` made `bytes` large, which only adds room
 * past what it holds: the kernel does this mounted, as `btrfs filesystem
 * resize`, and btrfs-progs not at all. Its size is in each superblock and
 * in its one device's item in the chunk tree, and nowhere else; the space
 * past what is allocated is nothing's. 0, or -1 with `why`; what it makes
 * is held to `btrfs check` as any is. */
static int grow_btrfs(const char *image, uint64_t bytes, char *why, size_t cap)
{
	static const uint64_t mirror[] = { BTRFS_SUPER, 64u * MIB, (uint64_t)256u << 30 };
	static uint8_t        node[65536];
	uint8_t               super[4096];
	uint64_t              place[2];
	uint64_t              at;
	uint32_t              size;
	unsigned              places = 0u;
	int                   grown = 0;
	int                   fd = open(image, O_RDWR | O_CLOEXEC);
	const char           *wrong = NULL;

	if (fd < 0 || ftruncate(fd, (off_t)bytes) != 0 ||
	    pread(fd, super, sizeof super, BTRFS_SUPER) != (ssize_t)sizeof super) {
		snprintf(why, cap, "%s: %s", image, strerror(errno));
		if (fd >= 0)
			close(fd);
		return -1;
	}
	size = get32(super + BTRFS_NODE);
	at = get64(super + BTRFS_ROOT);
	if (memcmp(super + 64, "_BHRfS_M", 8u) != 0 || super[BTRFS_SUM_TYPE] != 0u ||
	    super[BTRFS_SUM_TYPE + 1u] != 0u || size < 4096u || size > sizeof node)
		wrong = "not a btrfs of crc32c sums";
	/* Down the chunk tree's first branch: a device's item is its first. */
	for (unsigned level = super[BTRFS_LEVEL]; wrong == NULL && !grown; level--) {
		if ((places = btrfs_places(super, at, place)) == 0u ||
		    pread(fd, node, size, (off_t)place[0]) != (ssize_t)size || get64(node + 48) != at ||
		    node[100] != level || get32(node + 96) == 0u) {
			wrong = "its chunk tree is not where it says";
		} else if (level > 0u) {
			at = get64(node + BTRFS_HEADER + 17u);
		} else {
			uint32_t data = BTRFS_HEADER + get32(node + BTRFS_HEADER + 17u);

			if (node[BTRFS_HEADER + 8u] != BTRFS_DEV_ITEM || data + 16u > size) {
				wrong = "its chunk tree does not begin with its device";
			} else {
				put64(node + data + 8u, bytes);
				btrfs_sum(node, size);
				for (unsigned k = 0u; k < places; k++)
					if (write_at(fd, node, size, place[k]) != 0)
						wrong = strerror(errno);
				grown = 1;
			}
		}
		if (level == 0u)
			break;
	}
	put64(super + BTRFS_TOTAL, bytes);
	put64(super + BTRFS_DEVICE + 8u, bytes);
	for (unsigned k = 0u; wrong == NULL && k < 3u && mirror[k] + sizeof super <= bytes; k++) {
		put64(super + 48, mirror[k]);
		btrfs_sum(super, sizeof super);
		if (write_at(fd, super, sizeof super, mirror[k]) != 0)
			wrong = strerror(errno);
	}
	if (close(fd) != 0 && wrong == NULL)
		wrong = strerror(errno);
	if (wrong != NULL)
		snprintf(why, cap, "%s: %s", image, wrong);
	return wrong == NULL ? 0 : -1;
}

/* btrfs, made as the user by mkfs.btrfs from the tree, compressed there if
 * asked. It takes no offset, so it is made in a sparse image at the
 * partition's whole size and what that holds is copied to its place: btrfs
 * reads nothing it did not write, so what a drive had between is nothing
 * to it.
 *
 * mkfs.btrfs reckons what a tree needs uncompressed, compressing or not,
 * and in a file that is smaller makes the filesystem larger than the file
 * and says nothing (6.14). Then it is made again with `--shrink`, as large
 * as what it holds, and grown to the partition, or refused if that is
 * smaller still. */
static int make_btrfs(work *w, const char *target, const hull_disk_partition *p, unsigned i,
                      const layout *l, char *why, size_t cap)
{
	char        mkfs[300];
	char        uuid[37];
	char        image[4300], source[4300], stage[4300], merged[4400];
	char        what[80];
	char        said[1000] = "";
	const char *argv[24];
	unsigned    n = 0u;
	int         fd;
	int         made;

	if (need("mkfs.btrfs", "btrfs-progs", mkfs, sizeof mkfs, why, cap) != 0)
		return -1;
	uuid_text(uuid, l->part_digest[i]);
	snprintf(image, sizeof image, "%s/p%u.img", w->dir, i + 1u);
	snprintf(source, sizeof source, "%s/s%u", w->dir, i + 1u);
	snprintf(stage, sizeof stage, "%s/t%u", w->dir, i + 1u);
	snprintf(merged, sizeof merged, "%s/merged", stage);
	fd = open(image, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	made = fd >= 0 && ftruncate(fd, (off_t)l->length[i]) == 0;
	if (!made)
		snprintf(why, cap, "%s: %s", image, strerror(errno));
	if (fd >= 0)
		close(fd);
	if (!made)
		return -1;
	argv[n++] = mkfs;
	argv[n++] = "-q";
	argv[n++] = "-U";
	argv[n++] = uuid;
	if (p->features[0] != '\0') {
		argv[n++] = "-O";
		argv[n++] = p->features;
	}
	if (p->volume[0] != '\0') {
		argv[n++] = "-L";
		argv[n++] = p->volume;
	}
	if (p->ref[0] != '\0') {
		argv[n++] = "--rootdir";
		argv[n++] = merged;
		if (p->compress[0] != '\0') {
			argv[n++] = "--compress";
			argv[n++] = p->compress;
		}
	}
	argv[n++] = image;
	argv[n] = NULL;
	snprintf(what, sizeof what, "partition %u's filesystem could not be made", i + 1u);
	if (p->ref[0] == '\0') {
		if (run(argv, what, why, cap) != 0)
			return -1;
	} else {
		if (materialize(w, p, i, 1, source, sizeof source, why, cap) != 0)
			return -1;
		for (int again = 0;; again = 1) {
			char        list[4300];
			struct stat st;

			if (run_owned(w, argv, p, i, source, stage, said, sizeof said) != 0) {
				said[strcspn(said, "\n")] = '\0';
				snprintf(why, cap, "%s: %s", what, said);
				return -1;
			}
			if (stat(image, &st) != 0) {
				snprintf(why, cap, "%s: %s", image, strerror(errno));
				return -1;
			}
			if (again && (uint64_t)st.st_size > l->length[i]) {
				snprintf(why, cap, "partition %u's tree needs %" PRIu64 " MiB as btrfs%s and the "
				         "partition has %" PRIu64, i + 1u,
				         ((uint64_t)st.st_size + MIB - 1u) / MIB,
				         p->compress[0] != '\0' ? ", compressed," : "", l->length[i] / MIB);
				return -1;
			}
			if (again && grow_btrfs(image, l->length[i], why, cap) != 0)
				return -1;
			if (again || (uint64_t)st.st_size <= l->length[i])
				break;
			/* Once more, where nothing of the first is left. */
			snprintf(list, sizeof list, "%s/o%u", w->dir, i + 1u);
			hull_stack_unstage(stage);
			if (unlink(list) != 0 || truncate(image, 0) != 0 || truncate(image, st.st_size) != 0) {
				snprintf(why, cap, "%s: %s", image, strerror(errno));
				return -1;
			}
			argv[n - 1u] = "--shrink";
			argv[n++] = image;
			argv[n] = NULL;
		}
	}
	if (copy_in(image, target, l->first[i], l->length[i], 1) != 0) {
		snprintf(why, cap, "partition %u could not be written: %s", i + 1u, strerror(errno));
		return -1;
	}
	return 0;
}

static int make_vfat(work *w, const char *target, const hull_disk_partition *p, unsigned i,
                     const layout *l, char *why, size_t cap)
{
	char        mkfs[300], mcopy[300];
	char        offset[32], blocks[32], serial[16];
	char        image[4400];
	char        setting[4400];
	char        source[4300];
	char        what[80];
	const char *argv[24];
	unsigned    n = 0u;

	if (need("mkfs.vfat", "dosfstools", mkfs, sizeof mkfs, why, cap) != 0)
		return -1;
	snprintf(offset, sizeof offset, "%" PRIu64, l->first[i] / SECTOR);
	snprintf(blocks, sizeof blocks, "%" PRIu64, l->length[i] / 1024u);
	snprintf(serial, sizeof serial, "%02x%02x%02x%02x", l->part_digest[i][0],
	         l->part_digest[i][1], l->part_digest[i][2], l->part_digest[i][3]);
	argv[n++] = mkfs;
	argv[n++] = "--invariant";
	argv[n++] = "-I";             /* a whole disk is the target: the offset is the partition */
	argv[n++] = "--offset";
	argv[n++] = offset;
	argv[n++] = "-i";
	argv[n++] = serial;
	if (p->type == HULL_DISK_FAT || p->type == HULL_DISK_EFI) {
		argv[n++] = "-F";
		argv[n++] = fat32(l->length[i]) ? "32" : "16";
	}
	if (p->volume[0] != '\0') {
		argv[n++] = "-n";
		argv[n++] = p->volume;
	}
	argv[n++] = target;
	argv[n++] = blocks;
	argv[n] = NULL;
	snprintf(what, sizeof what, "partition %u's filesystem could not be made", i + 1u);
	if (run(argv, what, why, cap) != 0)
		return -1;
	/* SYSLINUX: its boot sector in the filesystem's and ldlinux.sys
	 * beside the tree, written through mtools at the offset, as the
	 * user; the MBR's code that chains to it is (boot ...)'s. */
	if (p->syslinux) {
		char        syslinux[300];
		char        bytes[32];
		const char *install[] = { syslinux, "--offset", bytes, "--install", target, NULL };

		if (need("syslinux", "syslinux", syslinux, sizeof syslinux, why, cap) != 0)
			return -1;
		snprintf(bytes, sizeof bytes, "%" PRIu64, l->first[i]);
		snprintf(what, sizeof what, "SYSLINUX could not be installed in partition %u", i + 1u);
		if (run(install, what, why, cap) != 0)
			return -1;
	}
	if (p->ref[0] == '\0')
		return 0;
	/* Its tree, materialized and checked before anything was written. */
	snprintf(source, sizeof source, "%s/s%u", w->dir, i + 1u);
	if (need("mcopy", "mtools", mcopy, sizeof mcopy, why, cap) != 0 ||
	    mtools_rc(w, setting, sizeof setting, why, cap) != 0)
		return -1;
	snprintf(image, sizeof image, "%s@@%" PRIu64, target, l->first[i]);
	{
		DIR           *dir = opendir(source);
		struct dirent *each;
		int            status = 0;

		if (dir == NULL) {
			snprintf(why, cap, "%s: %s", source, strerror(errno));
			return -1;
		}
		/* Each top-level entry, sorted by the directory's own order:
		 * mtools copies a directory with -s, and a FAT keeps entries in
		 * the order they came. */
		while (status == 0 && (each = readdir(dir)) != NULL) {
			char        from[4600];
			const char *copy[] = { "env", setting, "SOURCE_DATE_EPOCH=" FAT_TIME, mcopy, "-s",
			                       "-Q", "-i", image, from, "::/", NULL };

			if (strcmp(each->d_name, ".") == 0 || strcmp(each->d_name, "..") == 0)
				continue;
			/* SYSLINUX's own two files are its install's, not the tree's:
			 * a disk imported with them carries them in its files. */
			if (p->syslinux && (strcasecmp(each->d_name, "ldlinux.sys") == 0 ||
			                    strcasecmp(each->d_name, "ldlinux.c32") == 0))
				continue;
			snprintf(from, sizeof from, "%s/%s", source, each->d_name);
			snprintf(what, sizeof what, "partition %u's tree could not be copied in", i + 1u);
			status = run(copy, what, why, cap);
		}
		closedir(dir);
		return status;
	}
}

/* --- reading back ------------------------------------------------------------ */

/* Each file and directory of `dir` given to its owner to read: a tree's
 * own modes may not, /etc/shadow's 0000 on Fedora's, say, which the diff
 * below would take for a difference. */
static void readable(const char *dir)
{
	DIR           *d;
	struct dirent *e;
	struct stat    is;

	(void)!chmod(dir, 0700);
	if ((d = opendir(dir)) == NULL)
		return;
	while ((e = readdir(d)) != NULL) {
		char path[PATH_MAX];

		if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0 ||
		    (size_t)snprintf(path, sizeof path, "%s/%s", dir, e->d_name) >= sizeof path ||
		    lstat(path, &is) != 0)
			continue;
		if (S_ISDIR(is.st_mode))
			readable(path);
		else if (S_ISREG(is.st_mode) && (is.st_mode & 0400u) == 0u)
			(void)!chmod(path, is.st_mode | 0400u);
	}
	closedir(d);
}

/* `made`, read back, against `source`: each file's bytes, each link's
 * target. What the filesystem's tools add -- ext's lost+found, SYSLINUX's
 * own two files where `loader` -- is no part of the tree. */
static int compare_trees(const char *made, const char *source, unsigned i, int loader, char *why,
                         size_t cap)
{
	char        diff[300];
	char        said[600];
	const char *argv[] = { diff, "-r", "-q", "--no-dereference", "-x", "lost+found",
	                       "-x", loader ? "ldlinux.sys" : "lost+found",
	                       "-x", loader ? "ldlinux.c32" : "lost+found",
	                       "-x", loader ? "LDLINUX.SYS" : "lost+found",
	                       "-x", loader ? "LDLINUX.C32" : "lost+found", source, made, NULL };

	if (need("diff", "diffutils", diff, sizeof diff, why, cap) != 0)
		return -1;
	readable(made);
	readable(source);
	if (hull_hostnet_run(argv, said, sizeof said) == 0)
		return 0;
	said[strcspn(said, "\n")] = '\0';
	snprintf(why, cap, "partition %u read back differs from its tree: %s", i + 1u, said);
	return -1;
}

static int verify_ext(work *w, const char *target, const hull_disk_partition *p, unsigned i,
                      const layout *l, char *why, size_t cap)
{
	char        e2fsck[300], debugfs[300];
	char        at[4400];
	char        out[4300], command[4400], source[4300];
	char        what[80];
	const char *check[] = { e2fsck, "-f", "-n", at, NULL };

	if (need("e2fsck", "e2fsprogs", e2fsck, sizeof e2fsck, why, cap) != 0 ||
	    need("debugfs", "e2fsprogs", debugfs, sizeof debugfs, why, cap) != 0)
		return -1;
	snprintf(at, sizeof at, "%s?offset=%" PRIu64, target, l->first[i]);
	snprintf(what, sizeof what, "partition %u is not a clean filesystem read back", i + 1u);
	if (run(check, what, why, cap) != 0)
		return -1;
	if (p->ref[0] == '\0')
		return 0;
	snprintf(out, sizeof out, "%s/r%u", w->dir, i + 1u);
	if (mkdir(out, 0700) != 0) {
		snprintf(why, cap, "%s: %s", out, strerror(errno));
		return -1;
	}
	/* rdump of / writes the root's entries into `out`, as the user: what
	 * a user cannot make -- a device -- it says, and the diff does not
	 * see it either, materialize leaving it out the same way. */
	snprintf(command, sizeof command, "rdump / %s", out);
	{
		const char *dump[] = { debugfs, "-R", command, at, NULL };
		char        said[600];

		hull_hostnet_run(dump, said, sizeof said);
	}
	if (materialize(w, p, i, 1, source, sizeof source, why, cap) != 0)
		return -1;
	return compare_trees(out, source, i, p->extlinux, why, cap);
}

/* What the file `image` holds, against `target` at `at`, where it was
 * copied. 0 where they are the same. */
static int same_in(const char *image, const char *target, uint64_t at, uint64_t bytes)
{
	static uint8_t wanted[1u << 20], found[1u << 20];
	int            from = open(image, O_RDONLY | O_CLOEXEC);
	int            to = open(target, O_RDONLY | O_CLOEXEC);
	uint64_t       done = 0u;
	int            same = from >= 0 && to >= 0;

	while (same && done < bytes) {
		off_t   data = lseek(from, (off_t)done, SEEK_DATA);
		size_t  want;
		ssize_t got;

		if (data < 0) {
			same = errno == ENXIO;   /* a hole to its end */
			break;
		}
		done = (uint64_t)data;
		want = bytes - done < sizeof wanted ? (size_t)(bytes - done) : sizeof wanted;
		got = pread(from, wanted, want, (off_t)done);
		same = got > 0 && pread(to, found, (size_t)got, (off_t)(at + done)) == got &&
		       memcmp(wanted, found, (size_t)got) == 0;
		done += got > 0 ? (uint64_t)got : 0u;
	}
	if (from >= 0)
		close(from);
	if (to >= 0)
		close(to);
	return same ? 0 : -1;
}

/* btrfs-progs read no offset, so the disk is held to the image, byte for
 * byte, and the image to the checker and the tree. */
static int verify_btrfs(work *w, const char *target, const hull_disk_partition *p, unsigned i,
                        const layout *l, char *why, size_t cap)
{
	char        btrfs[300];
	char        image[4300], out[4300], source[4300];
	char        what[80];
	const char *check[] = { btrfs, "check", "--readonly", image, NULL };
	const char *dump[] = { btrfs, "restore", "-S", image, out, NULL };

	if (need("btrfs", "btrfs-progs", btrfs, sizeof btrfs, why, cap) != 0)
		return -1;
	snprintf(image, sizeof image, "%s/p%u.img", w->dir, i + 1u);
	if (same_in(image, target, l->first[i], l->length[i]) != 0) {
		snprintf(why, cap, "partition %u read back is not what was written", i + 1u);
		return -1;
	}
	snprintf(what, sizeof what, "partition %u is not a clean filesystem read back", i + 1u);
	if (run(check, what, why, cap) != 0)
		return -1;
	if (p->ref[0] == '\0')
		return 0;
	snprintf(out, sizeof out, "%s/r%u", w->dir, i + 1u);
	if (mkdir(out, 0700) != 0) {
		snprintf(why, cap, "%s: %s", out, strerror(errno));
		return -1;
	}
	snprintf(what, sizeof what, "partition %u could not be read back", i + 1u);
	if (run(dump, what, why, cap) != 0)
		return -1;
	snprintf(source, sizeof source, "%s/s%u", w->dir, i + 1u);
	return compare_trees(out, source, i, 0, why, cap);
}

static int verify_vfat(work *w, const char *target, const hull_disk_partition *p, unsigned i,
                       const layout *l, char *why, size_t cap)
{
	char        mcopy[300];
	char        setting[4400];
	char        image[4400];
	char        out[4300], source[4300];
	char        what[80];
	struct stat is;

	if (p->ref[0] == '\0')
		return 0;
	if (need("mcopy", "mtools", mcopy, sizeof mcopy, why, cap) != 0 ||
	    mtools_rc(w, setting, sizeof setting, why, cap) != 0)
		return -1;
	snprintf(image, sizeof image, "%s@@%" PRIu64, target, l->first[i]);
	snprintf(out, sizeof out, "%s/r%u", w->dir, i + 1u);
	if (mkdir(out, 0700) != 0) {
		snprintf(why, cap, "%s: %s", out, strerror(errno));
		return -1;
	}
	{
		const char *copy[] = { "env", setting, mcopy, "-s", "-n", "-Q", "-i", image, "::*", out,
		                       NULL };

		snprintf(what, sizeof what, "partition %u could not be read back", i + 1u);
		if (run(copy, what, why, cap) != 0)
			return -1;
	}
	snprintf(source, sizeof source, "%s/s%u", w->dir, i + 1u);
	if (stat(source, &is) != 0 && materialize(w, p, i, 0, source, sizeof source, why, cap) != 0)
		return -1;
	return compare_trees(out, source, i, p->syslinux, why, cap);
}

/* --- the whole --------------------------------------------------------------- */

static void clean(work *w)
{
	char *slash = strrchr(w->dir, '/');
	int   parent;

	if (w->dir[0] == '\0' || slash == NULL)
		return;
	*slash = '\0';
	parent = open(w->dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (parent >= 0) {
		hull_store_remove_tree(parent, slash + 1);
		close(parent);
	}
	*slash = '/';
}

int hull_disk_write(hull_store *store, const hull_disk *disk, const char *target,
                    hull_disk_report *report, char *why, size_t cap)
{
	static layout l;
	static table  t;
	work          w = { .store = store };
	uint64_t      bytes;
	int           fd = -1;
	int           device = 0;
	char          real[PATH_MAX];
	char          part[PATH_MAX + 32];
	int           made = 0;      /* a file the write made, to take away should it fail */
	int           status = -1;

	memset(report, 0, sizeof *report);
	memset(&l, 0, sizeof l);
	if (disk->count == 0u || disk->count > (disk->gpt ? HULL_DISK_PARTITIONS : 4u)) {
		snprintf(why, cap, disk->gpt ? "a disk has 1 to 16 partitions here" :
		         "a dos label has 1 to 4 partitions, all primary");
		return -1;
	}
	for (unsigned i = 0u; i < disk->count; i++) {
		const hull_disk_partition *p = &disk->partition[i];

		if (p->ref[0] != '\0' && p->fs == HULL_DISK_NONE) {
			snprintf(why, cap, "partition %u has a source and no filesystem to hold it", i + 1u);
			return -1;
		}
		if (p->features[0] != '\0' && p->fs != HULL_DISK_EXT2 && p->fs != HULL_DISK_EXT3 &&
		    p->fs != HULL_DISK_EXT4 && p->fs != HULL_DISK_BTRFS) {
			snprintf(why, cap, "partition %u: (features ...) are mke2fs's and mkfs.btrfs's, for "
			         "an ext or btrfs filesystem", i + 1u);
			return -1;
		}
		if (p->compress[0] != '\0' && p->fs != HULL_DISK_BTRFS) {
			snprintf(why, cap, "partition %u: (compress ...) is btrfs's", i + 1u);
			return -1;
		}
		if (p->extlinux && p->fs == HULL_DISK_BTRFS) {
			snprintf(why, cap, "partition %u: EXTLINUX is installed in ext here, and reads no "
			         "zstd: give it an ext4 partition of the tree's /boot, (subtree \"/boot\")",
			         i + 1u);
			return -1;
		}
		if (p->extlinux && p->fs != HULL_DISK_EXT2 && p->fs != HULL_DISK_EXT3 &&
		    p->fs != HULL_DISK_EXT4) {
			snprintf(why, cap, "partition %u: EXTLINUX boots from ext; on FAT it is SYSLINUX",
			         i + 1u);
			return -1;
		}
		if (p->syslinux && p->fs != HULL_DISK_VFAT) {
			snprintf(why, cap, "partition %u: SYSLINUX boots from FAT; on ext it is EXTLINUX, "
			         "(loader extlinux)", i + 1u);
			return -1;
		}
		if (p->type == HULL_DISK_BIOS && !disk->gpt) {
			snprintf(why, cap, "partition %u: a BIOS boot partition is GPT's", i + 1u);
			return -1;
		}
	}
	snprintf(w.dir, sizeof w.dir, "%s/tmp/disk-XXXXXX", store->root);
	if (mkdtemp(w.dir) == NULL) {
		snprintf(why, cap, "%s: %s", w.dir, strerror(errno));
		w.dir[0] = '\0';
		return -1;
	}
	/* The trees first, as tars: their sizes size the disk, and a tree
	 * that cannot be read costs nothing written. */
	for (unsigned i = 0u; i < disk->count; i++)
		if (disk->partition[i].ref[0] != '\0' &&
		    tree_tar(&w, &disk->partition[i], i, &l.tree[i], why, cap) != 0)
			goto done;
	/* A FAT partition's tree, materialized and held to FAT's names
	 * before anything is written: a refusal touches nothing. */
	for (unsigned i = 0u; i < disk->count; i++) {
		const hull_disk_partition *p = &disk->partition[i];
		char                       source[4300], first[PATH_MAX], second[PATH_MAX];

		if (p->fs != HULL_DISK_VFAT || p->ref[0] == '\0')
			continue;
		if (materialize(&w, p, i, 0, source, sizeof source, why, cap) != 0)
			goto done;
		if (case_collision(source, first, second, sizeof first) == 1) {
			snprintf(why, cap, "partition %u's tree has %s and %s, one name on FAT, which folds "
			         "case", i + 1u, first + strlen(source) + 1u, second + strlen(source) + 1u);
			goto done;
		}
	}
	if ((fd = open_target(target, real, part, sizeof part, &device, &bytes, why, cap)) < 0)
		goto done;
	/* A file is written beside the one it replaces and takes its name once it
	 * is whole and checked: a write that fails leaves the last good image. */
	made = !device;
	if (made)
		target = part;
	if (device && disk->bytes != 0u && disk->bytes > bytes) {
		snprintf(why, cap, "the disk is described as %" PRIu64 " MiB and %s has %" PRIu64,
		         disk->bytes / MIB, target, bytes / MIB);
		goto done;
	}
	/* A drive's own size; a file's as described, or what it needs. */
	if (lay_out(disk, &l, device ? bytes : disk->bytes != 0u ? round_mib(disk->bytes) : 0u, why,
	            cap) != 0)
		goto done;
	identify(disk, &l);
	if (make_table(disk, &l, &t, why, cap) != 0)
		goto done;
	if (!device && ftruncate(fd, (off_t)l.bytes) != 0) {
		snprintf(why, cap, "%s: %s", target, strerror(errno));
		goto done;
	}
	/* On a drive, what was there before at either end -- a table, its
	 * GPT copy -- goes, and each partition's first MiB, where an old
	 * filesystem's signature would be read before the new one's. */
	if (device && (zero(fd, 0u, MIB) != 0 || zero(fd, l.bytes - MIB, MIB) != 0)) {
		snprintf(why, cap, "%s could not be written: %s", target, strerror(errno));
		goto done;
	}
	for (unsigned i = 0u; device && i < disk->count; i++)
		if (zero(fd, l.first[i], MIB) != 0) {
			snprintf(why, cap, "%s could not be written: %s", target, strerror(errno));
			goto done;
		}
	for (unsigned i = 0u; i < t.count; i++)
		if (write_at(fd, t.region[i].data, t.region[i].length, t.region[i].at) != 0) {
			snprintf(why, cap, "%s could not be written: %s", target, strerror(errno));
			goto done;
		}
	if (fsync(fd) != 0) {
		snprintf(why, cap, "%s: %s", target, strerror(errno));
		goto done;
	}
	/* Let go, so each tool may open the drive for itself. */
	close(fd);
	fd = -1;
	for (unsigned i = 0u; i < disk->count; i++) {
		const hull_disk_partition *p = &disk->partition[i];

		if ((p->fs == HULL_DISK_EXT2 || p->fs == HULL_DISK_EXT3 || p->fs == HULL_DISK_EXT4) &&
		    make_ext(&w, target, p, i, &l, why, cap) != 0)
			goto done;
		if (p->fs == HULL_DISK_VFAT && make_vfat(&w, target, p, i, &l, why, cap) != 0)
			goto done;
		if (p->fs == HULL_DISK_BTRFS && make_btrfs(&w, target, p, i, &l, why, cap) != 0)
			goto done;
	}

	/* Read back: the cache dropped, so the drive is what answers. */
	if ((fd = open(target, O_RDWR | O_CLOEXEC)) < 0 || fsync(fd) != 0) {
		snprintf(why, cap, "%s: %s", target, strerror(errno));
		goto done;
	}
	posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
	for (unsigned i = 0u; i < t.count; i++) {
		static uint8_t back[ENTRIES * 128u];

		if (pread(fd, back, t.region[i].length, (off_t)t.region[i].at) !=
		    (ssize_t)t.region[i].length ||
		    memcmp(back, t.region[i].data, t.region[i].length) != 0) {
			snprintf(why, cap, "%s read back does not hold the table written at byte %" PRIu64,
			         target, t.region[i].at);
			goto done;
		}
	}
	for (unsigned i = 0u; i < disk->count; i++) {
		const hull_disk_partition *p = &disk->partition[i];

		if ((p->fs == HULL_DISK_EXT2 || p->fs == HULL_DISK_EXT3 || p->fs == HULL_DISK_EXT4) &&
		    verify_ext(&w, target, p, i, &l, why, cap) != 0)
			goto done;
		if (p->fs == HULL_DISK_VFAT && verify_vfat(&w, target, p, i, &l, why, cap) != 0)
			goto done;
		if (p->fs == HULL_DISK_BTRFS && verify_btrfs(&w, target, p, i, &l, why, cap) != 0)
			goto done;
	}
	/* The kernel told the table changed, where it may be: a drive whose
	 * partitions it already knew. Refused while one is open, which is
	 * nothing the write needs. */
	if (device && ioctl(fd, BLKRRPART) != 0)
		snprintf(report->note, sizeof report->note, "the kernel was not told of the new table "
		         "(%s; re-reading one is root's): it reads it when the drive is next attached, "
		         "or at `blockdev --rereadpt`", strerror(errno));
	report->bytes = l.bytes;
	report->device = device;
	report->verified = 1;
	for (unsigned i = 0u; i < disk->count; i++) {
		report->first[i] = l.first[i];
		report->length[i] = l.length[i];
	}
	if (made && rename(part, real) != 0) {
		snprintf(why, cap, "%s: %s", real, strerror(errno));
		goto done;
	}
	status = 0;
done:
	if (fd >= 0)
		close(fd);
	if (status != 0 && made)
		unlink(part);
	clean(&w);
	return status;
}
