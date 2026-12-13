/*
 * nes_ines_test.c -- nes_ines_parse over hand-built headers, the two
 * games hull targets among them, and the images it must refuse.
 */

#include <stdio.h>
#include <string.h>

#include "../nes/ines.h"

static int cases;
static int failures;

static void check(int cond, const char *what)
{
	cases++;
	if (!cond) {
		failures++;
		printf("FAIL: %s\n", what);
	}
}

/* A header with `prg` 16 KiB banks, `chr` 8 KiB banks, flags6 and flags7,
 * into `buf` (16 bytes of header, then zeroed PRG and CHR so the length
 * is enough), returning the total length. */
static size_t header(uint8_t *buf, size_t cap, unsigned prg, unsigned chr,
                     uint8_t flags6, uint8_t flags7, uint8_t byte8, uint8_t byte10)
{
	size_t len = 16u + (size_t)prg * 16384u + (size_t)chr * 8192u;

	if (len > cap)
		return 0;
	memset(buf, 0, len);
	memcpy(buf, "NES\x1a", 4);
	buf[4] = (uint8_t)prg;
	buf[5] = (uint8_t)chr;
	buf[6] = flags6;
	buf[7] = flags7;
	buf[8] = byte8;
	buf[10] = byte10;
	return len;
}

int main(void)
{
	static uint8_t buf[1u << 20];
	nes_header     h;
	char           why[256];
	size_t         len;

	/* Bomberman: NROM (mapper 0), 2 PRG, 1 CHR, horizontal mirroring. */
	len = header(buf, sizeof buf, 2u, 1u, 0x00u, 0x00u, 0u, 0u);
	check(len != 0 && nes_ines_parse(buf, len, &h, why, sizeof why) == 0, "NROM parses");
	check(h.mapper == 0u, "NROM mapper 0");
	check(h.prg_banks == 2u && h.chr_banks == 1u, "NROM 2 PRG, 1 CHR");
	check(h.mirroring == NES_MIRROR_HORIZONTAL, "NROM horizontal");
	check(!h.battery && !h.trainer && !h.nes2, "NROM no battery, trainer or nes2");

	/* Dragon Warrior: MMC1 (mapper 1), 4 PRG, 2 CHR, battery, vertical. */
	len = header(buf, sizeof buf, 4u, 2u, (uint8_t)(0x10u | 0x02u | 0x01u), 0x00u, 0u, 0u);
	check(nes_ines_parse(buf, len, &h, why, sizeof why) == 0, "MMC1 parses");
	check(h.mapper == 1u, "MMC1 mapper 1");
	check(h.prg_banks == 4u && h.chr_banks == 2u, "MMC1 4 PRG, 2 CHR");
	check(h.battery, "MMC1 battery");
	check(h.mirroring == NES_MIRROR_VERTICAL, "MMC1 vertical");

	/* A trainer (flags6 bit 2): the length must allow the extra 512. */
	len = header(buf, sizeof buf, 1u, 0u, 0x04u, 0x00u, 0u, 0u);
	check(nes_ines_parse(buf, len, &h, why, sizeof why) != 0, "a header claiming a trainer needs the 512 bytes");
	len = header(buf + 512, sizeof buf - 512u, 1u, 0u, 0x04u, 0x00u, 0u, 0u) + 512u;
	memmove(buf, buf + 512, len - 512u);           /* room for the trainer before PRG */
	memcpy(buf, "NES\x1a", 4);
	check(nes_ines_parse(buf, len, &h, why, sizeof why) == 0 && h.trainer, "with the trainer bytes it parses");

	/* CHR 0 banks is CHR RAM: no CHR bytes needed in the image. */
	len = header(buf, sizeof buf, 1u, 0u, 0x00u, 0x00u, 0u, 0u);
	check(nes_ines_parse(buf, len, &h, why, sizeof why) == 0 && h.chr_banks == 0u, "CHR RAM is 0 banks");

	/* A high mapper nibble in flags7: mapper 0x21 = 33. */
	len = header(buf, sizeof buf, 1u, 1u, 0x00u, 0x20u, 0u, 0u);
	check(nes_ines_parse(buf, len, &h, why, sizeof why) == 0 && h.mapper == 0x20u, "flags7 high mapper nibble");

	/* NES 2.0 (flags7 bits 2-3 == 2): the third mapper nibble from byte 8,
	 * and PRG-RAM from byte 10's shift. mapper 0x100 = 256. */
	len = header(buf, sizeof buf, 1u, 1u, 0x00u, 0x08u, 0x01u, 0x07u);
	check(nes_ines_parse(buf, len, &h, why, sizeof why) == 0, "NES 2.0 parses");
	check(h.nes2, "NES 2.0 detected");
	check(h.mapper == 0x100u, "NES 2.0 third mapper nibble");
	check(h.prg_ram_bytes == (64u << 7), "NES 2.0 PRG-RAM shift");

	/* Refused: a bad magic, and a length short of the declared banks. */
	memcpy(buf, "NOPE", 4);
	check(nes_ines_parse(buf, 16u, &h, why, sizeof why) != 0, "a bad magic is refused");
	len = header(buf, sizeof buf, 2u, 0u, 0x00u, 0x00u, 0u, 0u);
	check(nes_ines_parse(buf, len - 1u, &h, why, sizeof why) != 0, "a short image is refused");
	check(nes_ines_parse(buf, 8u, &h, why, sizeof why) != 0, "a stub shorter than a header is refused");

	printf("nes_ines: %d cases, %d failed\n", cases, failures);
	return failures == 0 ? 0 : 1;
}
