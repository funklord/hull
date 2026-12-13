/*
 * ines.c -- the iNES and NES 2.0 header, parsed (ines.h). The layout is
 * NESdev's: a 16-byte header beginning "NES\x1a", then an optional
 * 512-byte trainer, then PRG ROM and CHR ROM. NES 2.0 is the same first
 * bytes with byte 7's bits 2-3 equal to 2, and widens the mapper and the
 * sizes.
 */

#include <stdio.h>
#include <string.h>

#include "ines.h"

static int fail(char *why, size_t cap, const char *reason)
{
	if (cap > 0u)
		snprintf(why, cap, "%s", reason);
	return -1;
}

int nes_ines_parse(const uint8_t *rom, size_t length, nes_header *out, char *why, size_t cap)
{
	static const uint8_t magic[4] = { 'N', 'E', 'S', 0x1au };
	unsigned             prg, chr, mapper;
	size_t               need;

	memset(out, 0, sizeof *out);
	if (length < 16u || memcmp(rom, magic, 4u) != 0)
		return fail(why, cap, "not an iNES image: it does not begin \"NES\\x1a\"");

	out->nes2 = ((rom[7] >> 2) & 0x3u) == 2u;
	/* The mapper: the low nibble in byte 6, the high nibble in byte 7,
	 * and four more bits in byte 8's low nibble under NES 2.0. */
	mapper = (unsigned)(rom[6] >> 4) | ((unsigned)(rom[7] & 0xf0u));
	if (out->nes2)
		mapper |= (unsigned)(rom[8] & 0x0fu) << 8;
	out->mapper = mapper;

	/* PRG in 16 KiB banks, CHR in 8 KiB banks; NES 2.0 adds four high
	 * bits each from byte 9 (its 0xf exponent form is not handled -- no
	 * cartridge here uses it). */
	prg = rom[4];
	chr = rom[5];
	if (out->nes2) {
		if ((rom[9] & 0x0fu) == 0x0fu || (rom[9] >> 4) == 0x0fu)
			return fail(why, cap, "this NES 2.0 image states a ROM size in exponent form, "
			            "which hull does not carry");
		prg |= (unsigned)(rom[9] & 0x0fu) << 8;
		chr |= (unsigned)(rom[9] >> 4) << 8;
	}
	out->prg_banks = prg;
	out->chr_banks = chr;

	out->battery = (rom[6] & 0x02u) != 0;
	out->trainer = (rom[6] & 0x04u) != 0;
	if (rom[6] & 0x08u)
		out->mirroring = NES_MIRROR_FOUR;
	else
		out->mirroring = (rom[6] & 0x01u) ? NES_MIRROR_VERTICAL : NES_MIRROR_HORIZONTAL;

	/* PRG RAM: iNES byte 8 in 8 KiB units, 0 meaning one bank for the
	 * cartridges that leave it 0; NES 2.0 byte 10's low nibble is a
	 * shift, 64 << n bytes, 0 meaning none. */
	if (out->nes2) {
		unsigned shift = rom[10] & 0x0fu;

		out->prg_ram_bytes = shift != 0u ? (64u << shift) : 0u;
		if (out->battery && out->prg_ram_bytes == 0u) {
			shift = rom[10] >> 4;   /* battery-backed PRG-RAM is the high nibble */
			out->prg_ram_bytes = shift != 0u ? (64u << shift) : 0u;
		}
	} else {
		out->prg_ram_bytes = rom[8] != 0u ? (unsigned)rom[8] * 8192u : 8192u;
	}

	/* The image must hold what the header declares, header and trainer
	 * first. CHR of 0 banks is CHR RAM, no bytes in the image. */
	need = 16u + (out->trainer ? 512u : 0u) + (size_t)prg * 16384u + (size_t)chr * 8192u;
	if (length < need) {
		char reason[160];

		snprintf(reason, sizeof reason, "the image is %zu bytes, short of the %zu its header "
		         "declares (%u PRG and %u CHR banks)", length, need, prg, chr);
		return fail(why, cap, reason);
	}
	return 0;
}
