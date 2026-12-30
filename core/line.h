/*
 * line.h -- serial lines (project.md section 8, Lines): what a segment is
 * to a NIC, a line is to a serial port. A relay in the core for each
 * line, named by the machines that join it: every byte a port sends is
 * given to every other port, so two ports are a null-modem cable and more
 * share the line as a bus does. Each line is also a Unix socket,
 * $XDG_RUNTIME_DIR/hull/lines/NAME.sock, where anything else -- `hull
 * line NAME`, a terminal program by socat, a host's own serial port by
 * socat -- connects as one more port. A line goes, and its socket, with
 * the last port on it, a machine's or a connection's.
 */

#ifndef HULL_LINE_H
#define HULL_LINE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A port on the line `name`, the line made where it is not yet: the
 * machine's end of a stream socket, which carries the line's bytes as
 * they are, unframed, and which the machine closes when it is done. The
 * fd, or -1 with the reason in `why`. */
int hull_line_port(const char *name, char *why, size_t cap);

/* `n` bytes given to every port of the line `name`, as from one more port
 * that hears nothing: how the core's GNSS receivers speak (section 8.2).
 * 0, or -1 where there is no such line yet. */
int hull_line_say(const char *name, const void *bytes, size_t n);

/* Where the lines log: `log(level, text)`, level 0 debug to 3 error, as
 * hull_host_ops' log. Unset, they say nothing. */
void hull_line_logger(void (*log)(int level, const char *text));

/* The path of the line's socket, for `name`, into `out`: 0, or -1 where
 * the name is not a line's or XDG_RUNTIME_DIR is unset. */
int hull_line_path(const char *name, char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
