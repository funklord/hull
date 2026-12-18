/*
 * pool_edit.h -- pools.conf changed by hull itself (project.md section
 * 4.12): a host put in a pool or changed, a member or a pool taken out,
 * for `hull pool host` and `hull pool remove` and the GUI's Pools window.
 */

#ifndef HULL_POOL_EDIT_H
#define HULL_POOL_EDIT_H

#include <stddef.h>

/* (host "NAME" (address "ADDRESS") (capacity N)) in POOL's (members ...),
 * in place of a host of that name there, the pool and its members made
 * where there are none; capacity 1 is left unsaid. 0, or -1 and why. */
int hull_pool_edit_host(const char *pool, const char *name, const char *address, long capacity,
                        char *why, size_t cap);

/* The member NAME of POOL taken out, whatever its kind, or with NAME NULL
 * the pool. 0, or -1 and why. */
int hull_pool_edit_remove(const char *pool, const char *name, char *why, size_t cap);

#endif
