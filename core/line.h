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
 *
 * A CAN bus is the same with frames for bytes: each a record of 16 bytes,
 * Linux's struct can_frame in the host's own order, on a socket that keeps
 * records apart (SOCK_SEQPACKET), $XDG_RUNTIME_DIR/hull/can/NAME.sock. A
 * record with the error flag in its id is not a frame. From a port its data
 * says, in byte 0 whether anybody there acknowledges the frames of others, in
 * byte 1 whether they spoil those at another bit rate (not yet error
 * passive), in bytes 4 to 7 their bit rate, 0 any. To a port: in byte 0
 * whether anybody else acknowledges its frames, without which a CAN
 * controller cannot send, in byte 1 whether one at another rate spoils them.
 * Byte 2 set, either way, is only that a frame was spoilt, for the others'
 * error counts. Frames go to ports at their sender's rate alone. A machine's
 * port acknowledges nothing until it says so; a connection to the socket
 * does until it says not.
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

/* A port on the CAN bus `name`, as hull_line_port()'s on a line. */
int hull_can_port(const char *name, char *why, size_t cap);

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

/* The same of a CAN bus's. */
int hull_can_path(const char *name, char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
