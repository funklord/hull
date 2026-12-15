/*
 * chd_shim.h -- what the copy of libchdr in Genesis Plus GX's tree
 * (core/cd_hw/libchdr, the one its cdd.h names) takes for granted and
 * does not define: the core's INLINE, and core_fsize, which its chd.c
 * calls and only a later libchdr's coretypes.h declares. Forced into
 * libchdr's own files by the Makefile (-include), so that the core is
 * built unmodified.
 */
#ifndef HULL_GENESIS_CHD_SHIM_H
#define HULL_GENESIS_CHD_SHIM_H

#include <stdint.h>
#include <stdio.h>

#ifndef INLINE
#define INLINE static __inline__
#endif

/* A stream's length, its position kept: a CHD's stream is a FILE here
 * (the core's macros.h, cdStream). */
static __inline__ uint64_t core_fsize(FILE *f)
{
	long at = ftell(f);
	long size;

	fseek(f, 0, SEEK_END);
	size = ftell(f);
	fseek(f, at, SEEK_SET);
	return size < 0 ? 0u : (uint64_t)size;
}

#endif
