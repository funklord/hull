/* sources_fetch.h -- `hull android fetch` and `hull cuttlefish fetch`;
 * see sources_fetch.c. */

#ifndef HULL_CLI_SOURCES_FETCH_H
#define HULL_CLI_SOURCES_FETCH_H

#include <stddef.h>

/* The set `name` of sources.conf -- the user's ~/.config/hull/sources.conf
 * where it names one, else the one compiled in -- downloaded, each file
 * held to its sha256, and unpacked into its directory under the cache,
 * that directory printed: 0, or -1 with `why`. Nothing is done where the
 * set is there already, as these sha256s made it. */
int hull_sources_fetch(const char *name, char *why, size_t cap);

#endif
