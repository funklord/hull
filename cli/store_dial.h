/*
 * store_dial.h -- the far end of `-H fuzznet://HOST` for the far host's
 * store (project.md section 4.10, #fuzznet-hosts): what goes over ssh as a
 * command line, `hull images` or `hull build` run there, goes here as the
 * exec of a machine with no name, in the frontend protocol.
 */

#ifndef HULL_STORE_DIAL_H
#define HULL_STORE_DIAL_H

/* `hull store-dial`: one such exec answered on stdin and stdout. A process
 * status. */
int hull_store_dial(void);

/* `hull far-build ARGV...`: a build's directory read from stdin as a tar
 * into one made for it, `hull build ARGV...` run in that, and it removed. */
int hull_far_build(int argc, char **argv);

#endif
