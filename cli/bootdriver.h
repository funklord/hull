/* bootdriver.h -- `hull media boot-driver IMAGE ahci|ide`; see
 * bootdriver.c. */

#ifndef HULL_CLI_BOOTDRIVER_H
#define HULL_CLI_BOOTDRIVER_H

#include <stddef.h>

/* A Windows guest's disk at `image` made to start the drivers of the
 * controller `kind` ("ahci" or "ide") at boot, so that it finds its own
 * disk on that controller rather than stopping with 0x7B; a hibernated or
 * uncleanly unmounted volume refused unless `discard_state`. What was
 * written is said on stdout. 0, or -1 with `why`. */
int hull_boot_driver(const char *image, const char *kind, int discard_state, char *why, size_t cap);

#endif
