/*
 * nes_test.c -- nes.h over the vendored Mesen2 core, driven by a program
 * assembled here by hand, so every expected value is the 6502's and the
 * 2C02's own rather than the core's word for it.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../nes/nes.h"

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

/*
 * NROM-128 (16 KiB PRG mirrored, 8 KiB CHR ROM): the program below at
 * $8000, an RTI at $8040, the vectors NMI $8040, RESET $8000, IRQ $8040.
 *
 *   8000 A9 42     LDA #$42        2 cycles
 *   8002 8D 00 03  STA $0300       4
 *   8005 2C 02 20  BIT $2002       wait out the PPU's warm-up:
 *   8008 10 FB     BPL $8005         two vblanks
 *   800A 2C 02 20  BIT $2002
 *   800D 10 FB     BPL $800A
 *   800F A9 3F     LDA #$3F        $3F00, the backdrop colour,
 *   8011 8D 06 20  STA $2006         through $2006/$2007
 *   8014 A9 00     LDA #$00
 *   8016 8D 06 20  STA $2006
 *   8019 A9 21     LDA #$21
 *   801B 8D 07 20  STA $2007
 *   801E A9 00     LDA #$00        v back to $0000: with rendering
 *   8020 8D 06 20  STA $2006         off and v in $3F00-$3FFF the 2C02
 *   8023 8D 06 20  STA $2006         shows the colour AT v instead
 *   8026 A9 80     LDA #$80        NMI on vblank
 *   8028 8D 00 20  STA $2000
 *   802B 4C 2B 80  JMP $802B
 */
static const uint8_t program[] = {
	0xa9, 0x42, 0x8d, 0x00, 0x03,
	0x2c, 0x02, 0x20, 0x10, 0xfb, 0x2c, 0x02, 0x20, 0x10, 0xfb,
	0xa9, 0x3f, 0x8d, 0x06, 0x20, 0xa9, 0x00, 0x8d, 0x06, 0x20,
	0xa9, 0x21, 0x8d, 0x07, 0x20,
	0xa9, 0x00, 0x8d, 0x06, 0x20, 0x8d, 0x06, 0x20,
	0xa9, 0x80, 0x8d, 0x00, 0x20,
	0x4c, 0x2b, 0x80
};

static size_t build_rom(uint8_t *rom)
{
	size_t len = 16u + 16384u + 8192u;
	uint8_t *prg = rom + 16;

	memset(rom, 0, len);
	memcpy(rom, "NES\x1a\x01\x01", 6);
	memcpy(prg, program, sizeof program);
	prg[0x40] = 0x40;                                   /* RTI */
	prg[0x3ffa] = 0x40; prg[0x3ffb] = 0x80;             /* NMI */
	prg[0x3ffc] = 0x00; prg[0x3ffd] = 0x80;             /* RESET */
	prg[0x3ffe] = 0x40; prg[0x3fff] = 0x80;             /* IRQ */
	return len;
}

int main(void)
{
	static uint8_t rom[16 + 16384 + 8192];
	static uint8_t ram[2048], ram2[2048], fb[256 * 240];
	uint8_t palette[32];
	size_t len = build_rom(rom);
	char why[256];
	nes_pins pins;
	nes_cpu_state cpu, cpu2;
	nes_ppu_state ppu;

	/* Refused: not an iNES image. */
	{
		uint8_t bad[32] = "not a rom";
		why[0] = 0;
		check(nes_new(bad, sizeof bad, NULL, why, sizeof why) == NULL, "a non-iNES image is refused");
		check(why[0] != 0, "the refusal says why");
	}

	nes *m = nes_new(rom, len, &pins, why, sizeof why);
	check(m != NULL, "the NROM image loads");
	if (!m) {
		printf("nes_new: %s\n", why);
		printf("nes_test: %d cases, %d failed\n", cases, failures + 1);
		return 1;
	}
	check(pins.ram_zero == 1, "RAM is pinned to zero");
	check(nes_header_of(m)->mapper == 0 && nes_header_of(m)->prg_banks == 1, "the header is hull's parse");
	check(strstr(nes_version(), "Mesen2") != NULL, "the version names the core");

	/* Power-on: the reset sequence has run (7 cycles), at the vector. */
	nes_cpu(m, &cpu);
	check(cpu.pc == 0x8000, "power-on PC is the reset vector");
	check(cpu.cycles == 7, "the reset sequence took 7 cycles");
	check(cpu.s == 0xfd, "power-on S is $FD");
	check((cpu.p & 0x04) != 0, "power-on I is set (the 6502 reset)");
	nes_cpu_ram(m, ram);
	{
		int zero = 1;
		for (size_t i = 0; i < sizeof ram; i++)
			zero &= ram[i] == 0;
		check(zero, "power-on RAM is all zero");
	}

	/* One instruction at a time, exact cycles. */
	check(nes_step(m, why, sizeof why) == 2, "LDA # takes 2 cycles");
	nes_cpu(m, &cpu);
	check(cpu.pc == 0x8002 && cpu.a == 0x42, "LDA #$42 landed");
	check(nes_step(m, why, sizeof why) == 4, "STA abs takes 4 cycles");
	nes_cpu_ram(m, ram);
	check(ram[0x300] == 0x42, "STA $0300 wrote RAM");
	check(nes_cycles(m) == 13, "cycles are absolute since power-on");

	/* To a named cycle: the first instruction boundary at or past it. */
	nes_run_to(m, 1000, why, sizeof why);
	check(nes_cycles(m) >= 1000 && nes_cycles(m) < 1000 + 7, "run_to stops at the first boundary past the target");

	/* A frame ends at the start of vblank: line 241, dot 1 or just past. */
	nes_frame(m, why, sizeof why);
	nes_ppu(m, &ppu);
	check(ppu.scanline == 241, "nes_frame stops in line 241");
	check(ppu.dot >= 1 && ppu.dot < 1 + 3 * 7 + 1, "nes_frame stops within an instruction of dot 1");
	{
		uint64_t at = nes_cycles(m);
		int ran = nes_frame(m, why, sizeof why);
		check(nes_cycles(m) == at + (uint64_t)ran, "nes_frame returns the cycles it ran");
		check(ran > 29770 && ran < 29790, "an NTSC frame is about 29780.5 cycles");
	}

	/* After the warm-up the program wrote the backdrop and turned NMI on. */
	for (int i = 0; i < 3; i++)
		nes_frame(m, why, sizeof why);
	nes_cpu(m, &cpu);
	check(cpu.pc == 0x802b || cpu.pc == 0x8040, "the program reached its loop");
	nes_palette(m, palette);
	check(palette[0] == 0x21, "$2007 wrote the backdrop colour");
	nes_ppu(m, &ppu);
	check((ppu.ctrl & 0x80) != 0, "$2000 bit 7 (NMI) reads back");
	nes_framebuffer(m, fb);
	{
		int backdrop = 1;
		for (size_t i = 0; i < sizeof fb; i++)
			backdrop &= fb[i] == 0x21;
		check(backdrop, "rendering off, the whole frame is the backdrop");
	}

	/* Rewind: a blob restores a machine that runs on bit-identically. */
	{
		size_t size = nes_state_size(m);
		check(size > 0 && size == nes_state_size(m), "the blob size is stable");
		void *blob = malloc(size);
		nes_save(m, blob);
		nes_frame(m, why, sizeof why);
		nes_frame(m, why, sizeof why);
		nes_cpu(m, &cpu);
		nes_cpu_ram(m, ram);
		check(nes_load(m, blob, size, why, sizeof why) == 0, "the blob loads");
		nes_frame(m, why, sizeof why);
		nes_frame(m, why, sizeof why);
		nes_cpu(m, &cpu2);
		nes_cpu_ram(m, ram2);
		check(memcmp(&cpu, &cpu2, sizeof cpu) == 0, "the CPU after a load runs on identically");
		check(memcmp(ram, ram2, sizeof ram) == 0, "the RAM after a load runs on identically");
		check(nes_load(m, "junk", 4, why, sizeof why) < 0, "a junk blob is refused");
		free(blob);
	}

	/* Two machines from one image are the same machine. */
	{
		nes *n = nes_new(rom, len, NULL, why, sizeof why);
		check(n != NULL, "a second machine loads");
		if (n) {
			nes_run_to(n, 200000, why, sizeof why);
			nes_cpu(n, &cpu2);
			nes *o = nes_new(rom, len, NULL, why, sizeof why);
			nes_run_to(o, 200000, why, sizeof why);
			nes_cpu(o, &cpu);
			check(memcmp(&cpu, &cpu2, sizeof cpu) == 0, "two machines are deterministic");
			nes_free(o);
			nes_free(n);
		}
	}

	nes_free(m);
	printf("nes_test: %d cases, %d failed\n", cases, failures);
	return failures != 0;
}
