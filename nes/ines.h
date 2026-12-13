/*
 * ines.h -- hull parses the iNES / NES 2.0 header itself (respec's ask),
 * so a machine's header is hull's reading, not the vendored core's. The
 * parsed fields fill nes_header (nes.h); the core is handed the ROM and
 * plays it, but the header a run reports is this one's.
 */

#ifndef HULL_NES_INES_H
#define HULL_NES_INES_H

#include <stddef.h>
#include <stdint.h>

#include "nes.h"

/*
 * The 16-byte iNES header (and the NES 2.0 extensions where present) of
 * the ROM image `rom` of `length` bytes, into `out`. 0, or -1 with a
 * one-line reason in `why`: a bad magic, a header that NES 2.0 marks but
 * malforms, or a length short of the header, trainer, PRG and CHR the
 * header declares.
 */
int nes_ines_parse(const uint8_t *rom, size_t length, nes_header *out,
                   char *why, size_t cap);

#endif /* HULL_NES_INES_H */
