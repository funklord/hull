/*
 * dial.h -- a core on another host, reached over ssh (project.md
 * section 4.10): `hull -H ssh://[USER@]HOST[:PORT][/DIR] COMMAND`; or over
 * fuzznet, `-H fuzznet://HOST[/DIR]` (#fuzznet-hosts).
 */

#ifndef HULL_DIAL_H
#define HULL_DIAL_H

#include <stddef.h>
#include <sys/types.h>

typedef struct hull_dial_target {
	int  fuzznet;            /* a host of the user's fuzznet estate */
	char destination[320];   /* USER@HOST, as ssh takes it, or that host */
	char port[8];            /* or "" */
	char dir[1024];          /* what relative paths in a plan mean there, or "" */
} hull_dial_target;

/* `url` read into `out`: 0, or -1 with why in `why`. */
int hull_dial_parse(const char *url, hull_dial_target *out, char *why, size_t cap);

/* Whether `remote` takes a command line, as ssh does and fuzznet does not:
 * `what` needs one, which is said where it cannot have it. */
int hull_dial_by_ssh(const hull_dial_target *remote, const char *what);

/* As hull_dial_host(), for a fuzznet host: a socket that answers one of its
 * store's commands (store_dial.h). */
int hull_dial_store(const hull_dial_target *remote);

/* A socket that is the remote core's, by `ssh DESTINATION hull dial`:
 * a descriptor, or -1. ssh's own messages go to this stderr, and it ends
 * when the socket does, this process's end closing with it. */
int hull_dial_host(const hull_dial_target *remote);

/* As hull_dial_host(), ssh's pid into `ssh_child` for a long-lived caller
 * to reap. The dials of a host share connections, ssh's ControlMaster,
 * eight to each, a socket and a file of seats in the runtime directory,
 * kept 60 s past the last; or one where HULL_SSH_CONTROL says (empty:
 * none). The pid is this program's, which holds the seat while ssh, its
 * child, runs, and ends as it does. */
int hull_dial_host_child(const hull_dial_target *remote, pid_t *ssh_child);

/* As hull_dial_host_child(), for a host asked in the background: nothing
 * prompts, and what ssh says goes to `said`, a descriptor to read. */
int hull_dial_host_quiet(const hull_dial_target *remote, pid_t *ssh_child, int *said);

/* `hull ARGV...` run on the far host, by ssh, in place of this process:
 * its output and status are the far command's. For the store commands,
 * whose arguments are refs and not files of this side. Returns only
 * where ssh cannot be run, with a status. */
int hull_dial_exec(const hull_dial_target *remote, int argc, char **argv);

/* As hull_dial_exec(), a whole far command line given: for a script. */
int hull_dial_exec_command(const hull_dial_target *remote, const char *command);

/* `word` single-quoted for a shell into `out` (`cap` bytes, ended): the
 * length the whole would take, which may be more than `cap`. */
size_t hull_dial_quote(char *out, size_t cap, const char *word);

/* A broker on another host (section 4.12): `hull broker-dial` there. As
 * hull_dial_host(), but for a script: nothing prompts, and a dead link
 * ends the connection rather than hanging it. */
int hull_dial_broker(const hull_dial_target *remote);

/* `hull dial`'s body: stdin and stdout joined to `fd`, until the core or
 * the far end closes. A process status. */
int hull_dial_pump(int fd);

#endif
