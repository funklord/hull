/*
 * held_state.h -- the file a change of the host's is recorded in before it
 * is made, so that whatever ends the process that made it, a later one
 * puts it back (hold.c, iocost.c). Root's, in /run, a line a change.
 *
 * It is locked by flock while it is read and written, and replaced or
 * removed at the end, by name: so a caller that waited for the lock may be
 * given a file no name leads to any more, and what it recorded there would
 * be lost. Such a one is let go and the name opened again.
 */
#ifndef HULL_HELD_STATE_H
#define HULL_HELD_STATE_H

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

/* The file at `path`, locked, for reading and appending: its fd, or -1
 * with errno; made where `make` is, else ENOENT where there is none. */
static inline int held_open(const char *path, int make)
{
	/* Each turn round is another caller's end; not for ever. */
	for (unsigned turn = 0u; turn < 1000u; turn++) {
		int         fd = open(path, O_RDWR | O_APPEND | O_NOFOLLOW | O_CLOEXEC | (make ? O_CREAT : 0), 0600);
		struct stat st;
		int         locked;
		int         saved;

		if (fd < 0)
			return -1;
		while ((locked = flock(fd, LOCK_EX)) != 0 && errno == EINTR)
			;
		if (locked == 0 && fstat(fd, &st) == 0) {
			if (st.st_nlink != 0u)
				return fd;
			close(fd);
			continue;
		}
		saved = errno;
		close(fd);
		errno = saved;
		return -1;
	}
	errno = EBUSY;
	return -1;
}

/* `line` recorded, before what it records is done: where it starts, for
 * held_forget, or -1 with errno, and then it is not to be done. */
static inline off_t held_record(int fd, const char *line)
{
	off_t   at = lseek(fd, 0, SEEK_END);
	size_t  length = strlen(line);
	ssize_t wrote = at < 0 ? -1 : write(fd, line, length);

	if (wrote == (ssize_t)length)
		return at;
	if (wrote >= 0) {
		if (ftruncate(fd, at) != 0)
			return -1;
		errno = ENOSPC;
	}
	return -1;
}

/* The line at `at`, the last, taken back: what it records was not done. */
static inline void held_forget(int fd, off_t at)
{
	/* Left where this fails: putting back what was not changed is harmless. */
	(void)!ftruncate(fd, at);
}

/* `text` in the file's place, or no file where it is empty, whole or not
 * at all; the lock's end too, so the last thing done with `fd`. */
static inline void held_replace(const char *path, int fd, const char *text, size_t length)
{
	char next[200];
	int  made;

	if (length == 0u) {
		(void)unlink(path);
	} else if ((size_t)snprintf(next, sizeof next, "%s.next", path) < sizeof next &&
	           (made = open(next, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600)) >= 0) {
		int whole = write(made, text, length) == (ssize_t)length;

		close(made);
		/* The old file is the more careful one where this fails. */
		if (!whole || rename(next, path) != 0)
			(void)unlink(next);
	}
	close(fd);
}

/* `text` into the kernel's file at `path`: 0, or -1 with errno. */
static inline int held_write(const char *path, const char *text)
{
	int     fd = open(path, O_WRONLY | O_NOFOLLOW | O_CLOEXEC);
	ssize_t wrote;
	int     saved;

	if (fd < 0)
		return -1;
	wrote = write(fd, text, strlen(text));
	saved = wrote < 0 ? errno : EIO;
	close(fd);
	errno = saved;
	return wrote == (ssize_t)strlen(text) ? 0 : -1;
}

/* What cpuset.cpus.partition says, a partition that stands: a name alone,
 * "root invalid (...)" being one the kernel no longer gives. */
static inline int held_partition(const char *text)
{
	size_t n = strcspn(text, "\n");

	return (n == 4u && memcmp(text, "root", 4u) == 0) || (n == 8u && memcmp(text, "isolated", 8u) == 0);
}

#endif
