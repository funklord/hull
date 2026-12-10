/*
 * tree.h -- a directory as a tar stream, the same bytes for the same
 * tree, for the docker adapter's import (project.md section 4.9).
 *
 * POSIX ustar, with a pax header for a name, link, owner or size that
 * does not fit one. Entries come in bytewise order of their names, each
 * directory before what it holds, and carry the mode, owner and mtime on
 * disk and nothing else, so two writes of a tree that has not changed
 * are the same bytes, whatever order the filesystem lists it in.
 *
 * What it holds: directories, regular files, symlinks and fifos. A
 * hardlink is written as a file of its own. A socket is left out, being
 * no file's content; a device node is refused, since a root daemon
 * extracting it would make the node. Nothing is followed: every entry is
 * opened from its directory's descriptor, never by a path that a symlink
 * could redirect.
 */

#ifndef HULL_TREE_H
#define HULL_TREE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Takes each piece of the stream in order; returns 0 to go on. */
typedef int (*hull_tree_sink)(void *context, const uint8_t *data, size_t n);

/*
 * Write the tree under `root` to `sink`. Returns 0, or -1 with why in
 * `detail`, naming the entry: one that cannot be read, a device node, a
 * file whose size changed while it was read, or the sink refusing.
 */
int hull_tree_tar(const char *root, hull_tree_sink sink, void *context, char *detail,
                  size_t detail_cap);

/* The same, and with `one_fs` only what is on `root`'s own filesystem: a
 * directory on another, a mount point, is written as itself and empty,
 * and anything else on another, a file bound over one, is left out, so a
 * machine's tree comes without its /proc, /sys, /dev and volumes. */
int hull_tree_tar_fs(const char *root, int one_fs, hull_tree_sink sink, void *context,
                     char *detail, size_t detail_cap);

/* An owner given over the disk's, for hull_tree_tar_owned: a path of the
 * tree as (owners PATH) lists it, no leading or trailing slash, and its
 * ids, and a file's capabilities, which the user's disk cannot hold. */
typedef struct hull_tree_owner {
	const char        *path;
	unsigned long long uid;
	unsigned long long gid;
	uint8_t            capability[24];     /* a file's, as its xattr is */
	size_t             capability_length;  /* 0 for none */
} hull_tree_owner;

/* hull_tree_tar, each entry `owners` names given that owner in its
 * header in place of the disk's: a stored tree's, whose checkout is all
 * the user's, as the docker adapter imports it. `owners`, `count` of
 * them, sorted bytewise by path. */
int hull_tree_tar_owned(const char *root, const hull_tree_owner *owners, size_t count,
                        hull_tree_sink sink, void *context, char *detail, size_t detail_cap);

/* hull_tree_tar_owned, `root` an overlay's layer or upper: a whiteout,
 * a character device 0/0, written as docker's `.wh.NAME`, an empty file,
 * and an opaque directory, user.overlay.opaque y as userxattr marks it,
 * given docker's `.wh..wh..opq` first in it; user.overlay.* xattrs left
 * out. What docker's union reads a layer's whiteouts as. */
int hull_tree_tar_layer(const char *root, const hull_tree_owner *owners, size_t count,
                        hull_tree_sink sink, void *context, char *detail, size_t detail_cap);

/* hull_tree_tar_owned, the tree as a rootless machine sees it: an entry
 * of the running user's uid or gid written as root's, 0, before `owners`
 * gives its own. What a block projection's image is made from, so its
 * files are root's in the guest as a shared tree's are. */
int hull_tree_tar_rooted(const char *root, const hull_tree_owner *owners, size_t count,
                         hull_tree_sink sink, void *context, char *detail, size_t detail_cap);

/* (owners PATH)'s list -- UID, GID and a path, each ended by a NUL --
 * into `*list`, sorted by path for the writers above, its text held in
 * `*data`; both freed by the caller. NULL, or why not. */
const char *hull_tree_owners_read(const char *path, char **data, hull_tree_owner **list,
                                  size_t *count);

/* A directory above a tree written beneath a prefix: its metadata. */
typedef struct hull_tree_dir {
	unsigned           mode;
	unsigned long long uid;
	unsigned long long gid;
	unsigned long long mtime;
} hull_tree_dir;

/* hull_tree_tar_layer, the tree written beneath `prefix`, "srv/data",
 * as a volume's stack is laid into a machine's image: each directory of
 * the prefix above it first, `parents` giving each's metadata, one fewer
 * than its components; then the prefix itself, the tree's root; with
 * `opaque`, docker's .wh..wh..opq in it, so that what lies below at the
 * prefix is hidden as a mount hides it; then what the tree holds. */
int hull_tree_tar_under(const char *root, const char *prefix, const hull_tree_dir *parents,
                        int opaque, hull_tree_sink sink, void *context, char *detail,
                        size_t detail_cap);

/* One entry of such a stream, for a writer that has no directory to walk,
 * as `hull push` writes a layer from a manifest: its name as the stream
 * holds it, a directory's ending in `/`; its type, '0' a file, '2' a
 * symlink, '3' and '4' a character and a block device, '5' a directory,
 * '6' a fifo; and its xattrs, as pax's SCHILY.xattr records. */
typedef struct hull_tar_entry {
	const char            *name;
	char                   type;
	unsigned               mode;
	unsigned long long     uid;
	unsigned long long     gid;
	unsigned long long     mtime;
	unsigned long long     size;
	const char            *link;
	unsigned               major;
	unsigned               minor;
	const char *const     *xattr_names;
	const uint8_t *const  *xattr_values;
	const size_t          *xattr_lengths;
	size_t                 xattr_count;
} hull_tar_entry;

/* The entry's header, a pax one before it where a field does not fit
 * ustar's or an xattr is given. A file's `size` bytes follow, then
 * hull_tar_pad(). 0, or -1 with `detail`. */
int hull_tar_header(hull_tree_sink sink, void *context, const hull_tar_entry *e, char *detail,
                    size_t detail_cap);

/* The zeroes after `n` bytes of a file, to the end of its block. */
int hull_tar_pad(hull_tree_sink sink, void *context, unsigned long long n, char *detail,
                 size_t detail_cap);

/* The stream's end, two blocks of zeroes. */
int hull_tar_end(hull_tree_sink sink, void *context, char *detail, size_t detail_cap);

#ifdef __cplusplus
}
#endif

#endif /* HULL_TREE_H */
