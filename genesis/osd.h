/*
 * osd.h -- Genesis Plus GX's SDL port's osd.h, as hull-genesis's frontend
 * has it: the Mega CD's BIOS read from the user's own directory
 * (--bios DIR) rather than the working directory, its file names the
 * port's (bios_CD_U.bin, bios_CD_E.bin, bios_CD_J.bin). Found ahead of
 * the port's by the core's files, -Igenesis coming first.
 */
#ifndef HULL_GENESIS_OSD_H
#define HULL_GENESIS_OSD_H

#include "../genplus/sdl/osd.h"

#undef CD_BIOS_US
#undef CD_BIOS_EU
#undef CD_BIOS_JP

/* Each region's BIOS's path, set by main before a disc is loaded. */
extern char hull_cd_bios[3][4200];

#define CD_BIOS_US hull_cd_bios[0]
#define CD_BIOS_EU hull_cd_bios[1]
#define CD_BIOS_JP hull_cd_bios[2]

#endif
