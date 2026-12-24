/*
 * firmware.h -- hal9001's PC firmware (project.md section 5.2's
 * firmware, and the pc class's), a ROM for qemu's -bios on its i440FX and
 * Q35 in SeaBIOS's place: it boots -kernel, a vmlinux by PVH too, or the
 * first virtio disk's EFI system partition by its limine.conf, as a
 * bootable export writes it; a press of the power button before Linux
 * runs turns the machine off at once. Debian's package hal9001-pc-rom,
 * from the holder's repository, puts it where HULL_HAL9001_ROM says. The
 * qemu and pc engines both offer it.
 */

#ifndef HULL_ENGINE_FIRMWARE_H
#define HULL_ENGINE_FIRMWARE_H

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "hull_engine.h"

#define HULL_HAL9001_ROM "/usr/share/hal9001/hal9001-pc.rom"

/* Why (firmware hal9001) cannot be had here, the plan's refusal and the
 * start's. */
#define HULL_HAL9001_MISSING \
	"hal9001's PC firmware, " HULL_HAL9001_ROM ", is not installed: its package is " \
	"hal9001-pc-rom, `emerge -n hal9001-pc-rom` or `apt-get install hal9001-pc-rom`"

/* The ROM's path: HULL_HAL9001_ROM_PATH where the environment names an
 * absolute one, as the suites do for a ROM built and not installed, else
 * the package's. */
static inline const char *hull_hal9001_rom(void)
{
	const char *named = getenv("HULL_HAL9001_ROM_PATH");

	return named != NULL && named[0] == '/' ? named : HULL_HAL9001_ROM;
}

/* Whether the ROM is there to be read. */
static inline int hull_hal9001_present(void)
{
	return access(hull_hal9001_rom(), R_OK) == 0;
}

/* `field` in an engine's `table` as this host has it: `native`, or
 * refused at plan naming the package where the ROM is not installed.
 * Looked at each time the engine is asked for, so a command run after the
 * package's install plans with it; a core started before refuses it at
 * the start instead. */
static inline void hull_hal9001_entry(hull_cap_entry *table, const char *field, const char *native)
{
	for (hull_cap_entry *entry = table; entry->field != NULL; entry++)
		if (strcmp(entry->field, field) == 0) {
			int present = hull_hal9001_present();

			entry->support = present ? HULL_SUP_NATIVE : HULL_SUP_REJECTED;
			entry->note    = present ? native : HULL_HAL9001_MISSING;
			return;
		}
}

#endif
