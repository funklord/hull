/*
 * snes_rom.c -- writes the Super NES cartridge check-snes runs hull-snes
 * on: 32 KiB of LoROM, a valid header and checksum, 2 KiB of save RAM,
 * and a program of hull's own written as bytes, so no game is needed.
 *
 *   snes_rom PATH
 *
 * The program (addresses are the 65816's, bank 0; the image's offset is
 * the address less $8000):
 *
 *   $8000 reset   native mode, 16-bit index; colour 0 red ($001F); VRAM
 *                 by words; DMA channel 0 to $2118/$2119 from bank 0;
 *                 the screen on, full brightness; NMI and the pads'
 *                 auto-read on
 *   $8032 loop    WAI; LDA $0020; STA $0022 ($8036); BRA loop
 *   $8060 NMI     the frame count, a 16-bit word at $0010, counted; the
 *                 pad, $4218, kept at $0012 once the auto-read is done;
 *                 the table's byte $8110 read by LDA long ($807B) into
 *                 $0014; 16 bytes of the table, $8100, by DMA to VRAM 0,
 *                 started at $8090; RTI ($8093)
 *   $8100 table   32 bytes, 3n + 1
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum { SIZE = 0x8000 };

static uint8_t rom[SIZE];

static void put(uint16_t address, const uint8_t *bytes, size_t n)
{
	memcpy(rom + (address - 0x8000), bytes, n);
}

int main(int argc, char **argv)
{
	static const uint8_t reset[] = {
		0x78,                   /* 8000 SEI */
		0x18,                   /* 8001 CLC */
		0xFB,                   /* 8002 XCE */
		0xC2, 0x30,             /* 8003 REP #$30 */
		0xA2, 0xFF, 0x1F,       /* 8005 LDX #$1FFF */
		0x9A,                   /* 8008 TXS */
		0xE2, 0x20,             /* 8009 SEP #$20 */
		0x9C, 0x21, 0x21,       /* 800B STZ $2121 */
		0xA9, 0x1F,             /* 800E LDA #$1F */
		0x8D, 0x22, 0x21,       /* 8010 STA $2122 */
		0x9C, 0x22, 0x21,       /* 8013 STZ $2122 */
		0xA9, 0x80,             /* 8016 LDA #$80 */
		0x8D, 0x15, 0x21,       /* 8018 STA $2115 */
		0xA9, 0x01,             /* 801B LDA #$01 */
		0x8D, 0x00, 0x43,       /* 801D STA $4300 */
		0xA9, 0x18,             /* 8020 LDA #$18 */
		0x8D, 0x01, 0x43,       /* 8022 STA $4301 */
		0x9C, 0x04, 0x43,       /* 8025 STZ $4304 */
		0xA9, 0x0F,             /* 8028 LDA #$0F */
		0x8D, 0x00, 0x21,       /* 802A STA $2100 */
		0xA9, 0x81,             /* 802D LDA #$81 */
		0x8D, 0x00, 0x42,       /* 802F STA $4200 */
		0xCB,                   /* 8032 WAI */
		0xAD, 0x20, 0x00,       /* 8033 LDA $0020 */
		0x8D, 0x22, 0x00,       /* 8036 STA $0022 */
		0x80, 0xF7,             /* 8039 BRA $8032 */
	};
	static const uint8_t nmi[] = {
		0xC2, 0x20,             /* 8060 REP #$20 */
		0xEE, 0x10, 0x00,       /* 8062 INC $0010 */
		0xAD, 0x12, 0x42,       /* 8065 LDA $4212 */
		0x29, 0x01, 0x00,       /* 8068 AND #$0001: the pads' auto-read */
		0xD0, 0xF8,             /* 806B BNE $8065   under way */
		0xAD, 0x18, 0x42,       /* 806D LDA $4218 */
		0x8D, 0x12, 0x00,       /* 8070 STA $0012 */
		0x9C, 0x16, 0x21,       /* 8073 STZ $2116 */
		0xE2, 0x20,             /* 8076 SEP #$20 */
		0xAD, 0x10, 0x42,       /* 8078 LDA $4210 */
		0xAF, 0x10, 0x81, 0x00, /* 807B LDA $008110 */
		0x8D, 0x14, 0x00,       /* 807F STA $0014 */
		0xA2, 0x00, 0x81,       /* 8082 LDX #$8100 */
		0x8E, 0x02, 0x43,       /* 8085 STX $4302 */
		0xA2, 0x10, 0x00,       /* 8088 LDX #$0010 */
		0x8E, 0x05, 0x43,       /* 808B STX $4305 */
		0xA9, 0x01,             /* 808E LDA #$01 */
		0x8D, 0x0B, 0x42,       /* 8090 STA $420B */
		0x40,                   /* 8093 RTI */
	};
	static const char title[] = "HULL SNES TEST       ";
	uint8_t table[32];
	FILE   *f;

	if (argc != 2) {
		fprintf(stderr, "usage: snes_rom PATH\n");
		return 2;
	}
	put(0x8000, reset, sizeof reset);
	put(0x8060, nmi, sizeof nmi);
	for (int i = 0; i < 32; i++)
		table[i] = (uint8_t)(3 * i + 1);
	put(0x8100, table, sizeof table);

	/* The header, $FFC0: the title, LoROM, ROM and save RAM with a
	 * battery, 32 KiB of ROM, 2 KiB of RAM, North America. */
	memcpy(rom + 0x7FC0, title, 21);
	rom[0x7FD5] = 0x20;
	rom[0x7FD6] = 0x02;
	rom[0x7FD7] = 0x05;
	rom[0x7FD8] = 0x01;
	rom[0x7FD9] = 0x01;
	/* The vectors: native NMI $8060, the rest at the RTI; emulation
	 * RESET $8000. */
	for (int v = 0x7FE4; v < 0x8000; v += 2) {
		rom[v] = 0x93;
		rom[v + 1] = 0x80;
	}
	rom[0x7FEA] = 0x60;
	rom[0x7FFC] = 0x00;
	/* The checksum: the bytes' sum, the checksum and its complement
	 * counted as $0000 and $FFFF. */
	rom[0x7FDC] = rom[0x7FDD] = 0xFF;
	rom[0x7FDE] = rom[0x7FDF] = 0x00;
	uint16_t sum = 0;
	for (int i = 0; i < SIZE; i++)
		sum = (uint16_t)(sum + rom[i]);
	rom[0x7FDE] = (uint8_t)sum;
	rom[0x7FDF] = (uint8_t)(sum >> 8);
	rom[0x7FDC] = (uint8_t)~sum;
	rom[0x7FDD] = (uint8_t)(~sum >> 8);

	if ((f = fopen(argv[1], "wb")) == NULL || fwrite(rom, 1, SIZE, f) != SIZE || fclose(f) != 0) {
		fprintf(stderr, "snes_rom: cannot write %s\n", argv[1]);
		return 1;
	}
	return 0;
}
