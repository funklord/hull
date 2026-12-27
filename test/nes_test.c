/*
 * nes_test.c -- nes.h over the vendored Mesen2 core, driven by a program
 * assembled here by hand, so every expected value is the 6502's and the
 * 2C02's own rather than the core's word for it.
 */

#define _GNU_SOURCE /* RUSAGE_THREAD */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>

#include "../nes/nes.h"
#include "../play/serve.h"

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
 * NROM-128 (16 KiB PRG mirrored, 8 KiB CHR ROM, horizontal mirroring):
 * the program below at $8000, an NMI handler at $8040, the vectors NMI
 * $8040, RESET $8000, IRQ $805D (its RTI).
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
 *   801E A9 24     LDA #$24        $2400 = $55: horizontal mirroring
 *   8020 8D 06 20  STA $2006         makes it the first physical
 *   8023 A9 00     LDA #$00          table's byte 0, seen at $2000 too
 *   8025 8D 06 20  STA $2006
 *   8028 A9 55     LDA #$55
 *   802A 8D 07 20  STA $2007
 *   802D A9 00     LDA #$00        v back to $0000: with rendering
 *   802F 8D 06 20  STA $2006         off and v in $3F00-$3FFF the 2C02
 *   8032 8D 06 20  STA $2006         shows the colour AT v instead
 *   8035 A9 80     LDA #$80        NMI on vblank
 *   8037 8D 00 20  STA $2000
 *   803A 4C 3A 80  JMP $803A
 *
 *   8040 EE 01 03  INC $0301       NMI: count it (a read-modify-write)
 *   8043 A9 01     LDA #$01        strobe pad 1
 *   8045 8D 16 40  STA $4016
 *   8048 A9 00     LDA #$00
 *   804A 8D 16 40  STA $4016
 *   804D AD 16 40  LDA $4016       its first bit, A
 *   8050 8D 02 03  STA $0302
 *   8053 A9 0F     LDA #$0F        an APU write
 *   8055 8D 15 40  STA $4015
 *   8058 A2 FF     LDX #$FF        $0301,X crosses into $0400, so the
 *   805A BD 01 03  LDA $0301,X       6502 first reads $0300 (dummy)
 *   805D 40        RTI
 */
static const uint8_t program[] = {
	0xa9, 0x42, 0x8d, 0x00, 0x03,
	0x2c, 0x02, 0x20, 0x10, 0xfb, 0x2c, 0x02, 0x20, 0x10, 0xfb,
	0xa9, 0x3f, 0x8d, 0x06, 0x20, 0xa9, 0x00, 0x8d, 0x06, 0x20,
	0xa9, 0x21, 0x8d, 0x07, 0x20,
	0xa9, 0x24, 0x8d, 0x06, 0x20, 0xa9, 0x00, 0x8d, 0x06, 0x20,
	0xa9, 0x55, 0x8d, 0x07, 0x20,
	0xa9, 0x00, 0x8d, 0x06, 0x20, 0x8d, 0x06, 0x20,
	0xa9, 0x80, 0x8d, 0x00, 0x20,
	0x4c, 0x3a, 0x80
};

static const uint8_t handler[] = {
	0xee, 0x01, 0x03,
	0xa9, 0x01, 0x8d, 0x16, 0x40, 0xa9, 0x00, 0x8d, 0x16, 0x40,
	0xad, 0x16, 0x40, 0x8d, 0x02, 0x03,
	0xa9, 0x0f, 0x8d, 0x15, 0x40,
	0xa2, 0xff, 0xbd, 0x01, 0x03,
	0x40
};

static size_t build_rom(uint8_t *rom)
{
	size_t len = 16u + 16384u + 8192u;
	uint8_t *prg = rom + 16;

	memset(rom, 0, len);
	memcpy(rom, "NES\x1a\x01\x01", 6);
	memcpy(prg, program, sizeof program);
	memcpy(prg + 0x40, handler, sizeof handler);
	prg[0x3ffa] = 0x40; prg[0x3ffb] = 0x80;             /* NMI */
	prg[0x3ffc] = 0x00; prg[0x3ffd] = 0x80;             /* RESET */
	prg[0x3ffe] = 0x5d; prg[0x3fff] = 0x80;             /* IRQ */
	return len;
}

/*
 * MMC1 (mapper 1), two 16 KiB PRG banks, CHR RAM. At power-on the last
 * bank is fixed at $C000, so the program lives there:
 *
 *   C000 A9 80     LDA #$80        reset the shift register
 *   C002 8D 00 80  STA $8000         (and set PRG mode 3)
 *   C005 A9 01     LDA #$01
 *   C007 8D 00 E0  STA $E000       bit 1 of 5: count 1, value $10
 *   C00A A9 00     LDA #$00
 *   C00C 8D 00 E0  STA $E000       count 2, value $08
 *   C00F 8D 00 E0  STA $E000
 *   C012 8D 00 E0  STA $E000
 *   C015 8D 00 E0  STA $E000       the fifth: PRG bank 1 at $8000
 *   C018 4C 18 C0  JMP $C018
 */
static const uint8_t mmc1_program[] = {
	0xa9, 0x80, 0x8d, 0x00, 0x80,
	0xa9, 0x01, 0x8d, 0x00, 0xe0,
	0xa9, 0x00, 0x8d, 0x00, 0xe0, 0x8d, 0x00, 0xe0, 0x8d, 0x00, 0xe0, 0x8d, 0x00, 0xe0,
	0x4c, 0x18, 0xc0
};

static size_t build_mmc1(uint8_t *rom)
{
	size_t len = 16u + 2u * 16384u;
	uint8_t *last = rom + 16 + 16384;

	memset(rom, 0, len);
	memcpy(rom, "NES\x1a\x02\x00\x10", 7);
	memcpy(last, mmc1_program, sizeof mmc1_program);
	last[0x3ffa] = 0x18; last[0x3ffb] = 0xc0;
	last[0x3ffc] = 0x00; last[0x3ffd] = 0xc0;
	last[0x3ffe] = 0x18; last[0x3fff] = 0xc0;
	return len;
}

/*
 * MMC1 with a battery, for hull-nes's GAME.sav: each power-on adds one to
 * the save RAM's first byte, so a run that loaded the last run's save
 * leaves one more there.
 *
 *   C000 EE 00 60  INC $6000
 *   C003 4C 03 C0  JMP $C003
 */
static size_t build_battery(uint8_t *rom)
{
	static const uint8_t code[] = {0xee, 0x00, 0x60, 0x4c, 0x03, 0xc0};
	size_t len = 16u + 2u * 16384u;
	uint8_t *last = rom + 16 + 16384;

	memset(rom, 0, len);
	memcpy(rom, "NES\x1a\x02\x00\x12", 7);
	memcpy(last, code, sizeof code);
	for (int v = 0x3ffa; v < 0x4000; v += 2) {
		last[v] = 0x00;
		last[v + 1] = 0xc0;
	}
	return len;
}

/*
 * NROM whose backdrop shows pad 1's A, for hull-nes --view: each vblank
 * it reads the pad and writes $3F00 -- $16 while A is held, $21 when not.
 *
 *   8000 2C 02 20 10 FB      BIT $2002 / BPL, twice: the PPU warms up
 *   800A 2C 02 20 10 FB      loop: wait for vblank
 *   800F A9 01 8D 16 40 A9 00 8D 16 40   strobe the pad
 *   8019 AD 16 40 29 01      LDA $4016 / AND #1: A
 *   801E F0 04 A2 16 D0 02 A2 21          X = A ? $16 : $21
 *   8026 A9 3F 8D 06 20 A9 00 8D 06 20   $2006 = $3F00
 *   8030 8E 07 20            STX $2007
 *   8033 A9 00 8D 06 20 8D 06 20         $2006 = 0, the backdrop shown
 *   803B 4C 0A 80            JMP loop
 */
static const uint8_t pad_program[] = {
	0x2c, 0x02, 0x20, 0x10, 0xfb, 0x2c, 0x02, 0x20, 0x10, 0xfb,
	0x2c, 0x02, 0x20, 0x10, 0xfb,
	0xa9, 0x01, 0x8d, 0x16, 0x40, 0xa9, 0x00, 0x8d, 0x16, 0x40,
	0xad, 0x16, 0x40, 0x29, 0x01,
	0xf0, 0x04, 0xa2, 0x16, 0xd0, 0x02, 0xa2, 0x21,
	0xa9, 0x3f, 0x8d, 0x06, 0x20, 0xa9, 0x00, 0x8d, 0x06, 0x20,
	0x8e, 0x07, 0x20,
	0xa9, 0x00, 0x8d, 0x06, 0x20, 0x8d, 0x06, 0x20,
	0x4c, 0x0a, 0x80
};

/*
 * NROM that sounds a tone for --sound: pulse 1 on, duty 75%, constant
 * volume 15, period $0FD (about 440 Hz), then a loop.
 *
 *   8000 A9 01 8D 15 40      $4015 = 1, pulse 1 on
 *   8005 A9 BF 8D 00 40      $4000 = $BF
 *   800A A9 FD 8D 02 40      $4002 = $FD, period low
 *   800F A9 00 8D 03 40      $4003 = 0, period high and the length loaded
 *   8014 4C 14 80            JMP $8014
 */
static const uint8_t tone_program[] = {
	0xa9, 0x01, 0x8d, 0x15, 0x40, 0xa9, 0xbf, 0x8d, 0x00, 0x40,
	0xa9, 0xfd, 0x8d, 0x02, 0x40, 0xa9, 0x00, 0x8d, 0x03, 0x40,
	0x4c, 0x14, 0x80
};

/* A one-bank NROM image with `code` at $8000 and every vector there. */
static size_t build_nrom(uint8_t *rom, const uint8_t *code, size_t n)
{
	size_t len = 16u + 16384u + 8192u;
	uint8_t *prg = rom + 16;

	memset(rom, 0, len);
	memcpy(rom, "NES\x1a\x01\x01", 6);
	memcpy(prg, code, n);
	for (int v = 0x3ffa; v < 0x4000; v += 2) {
		prg[v] = 0x00;
		prg[v + 1] = 0x80;
	}
	return len;
}

/*
 * The refusals: SED; ADC #1 (decimal); $1A (an undocumented NOP); $02
 * (a jam).
 */
static void test_refusals(void)
{
	static uint8_t rom[16 + 16384 + 8192];
	static const uint8_t code[] = {0xf8, 0x69, 0x01, 0x1a, 0x02};
	size_t len = build_nrom(rom, code, sizeof code);
	char why[256];
	nes_pins want, got;
	nes_cpu_state cpu;

	nes *m = nes_new(rom, len, NULL, NULL, why, sizeof why);
	check(m != NULL, "the refusal image loads");
	if (!m)
		return;
	check(nes_step(m, why, sizeof why) == 2, "SED runs");
	uint64_t at = nes_cycles(m);
	check(nes_step(m, why, sizeof why) < 0, "a decimal-mode ADC is refused");
	check(strstr(why, "decimal") != NULL && strstr(why, "$8001") != NULL, "the refusal says what and where");
	nes_cpu(m, &cpu);
	check(cpu.pc == 0x8001 && nes_cycles(m) == at, "a refused instruction is not executed");
	check(nes_frame(m, why, sizeof why) < 0, "nes_frame stops at a refusal too");
	nes_free(m);

	nes_pins_default(&want);
	want.refuse_decimal = 0;
	m = nes_new(rom, len, &want, &got, why, sizeof why);
	check(m != NULL && !got.refuse_decimal, "decimal allowed when asked");
	if (m) {
		nes_step(m, why, sizeof why);
		check(nes_step(m, why, sizeof why) == 2, "ADC runs when decimal is allowed");
		check(nes_step(m, why, sizeof why) < 0 && strstr(why, "undocumented") != NULL,
		      "an undocumented opcode is refused");
		nes_free(m);
	}

	want.refuse_undocumented = 0;
	m = nes_new(rom, len, &want, &got, why, sizeof why);
	if (m) {
		for (int i = 0; i < 3; i++)
			nes_step(m, why, sizeof why);
		nes_cpu(m, &cpu);
		check(cpu.pc == 0x8004, "the undocumented NOP runs when allowed");
		check(nes_step(m, why, sizeof why) < 0 && strstr(why, "jam") != NULL,
		      "a jam is refused whatever is asked");
		nes_free(m);
	}

	nes_pins_default(&want);
	want.ram_fill = 0xff;
	m = nes_new(rom, len, &want, &got, why, sizeof why);
	check(m != NULL && got.ram_fill == 0xff, "RAM can be pinned to $FF");
	if (m) {
		static uint8_t ram[2048];
		nes_cpu_ram(m, ram);
		check(ram[0] == 0xff && ram[2047] == 0xff, "and is");
		nes_free(m);
	}
	want.ram_fill = 0x55;
	check(nes_new(rom, len, &want, &got, why, sizeof why) == NULL, "a RAM fill the core has not is refused");
}

/*
 * UxROM (mapper 2), two banks, the program in the fixed last one:
 *   C000 A9 01     LDA #$01
 *   C002 8D 08 C0  STA $C008       the ROM holds $00 there
 *   C005 4C 05 C0  JMP $C005
 * With bus conflicts the write is ANDed to bank 0; without, bank 1.
 * CNROM (mapper 3): STA $8008 of 1 where the ROM holds $FF: CHR bank 1.
 */
static void test_discrete(void)
{
	static uint8_t rom[16 + 2 * 16384 + 2 * 8192];
	static const uint8_t uxrom[] = {0xa9, 0x01, 0x8d, 0x08, 0xc0, 0x4c, 0x05, 0xc0, 0x00};
	static const uint8_t cnrom[] = {0xa9, 0x01, 0x8d, 0x08, 0x80, 0x4c, 0x05, 0x80, 0xff};
	char why[256];
	nes_pins want, got;
	uint8_t regs[4];

	for (int on = 0; on <= 1; on++) {
		size_t len = 16u + 2u * 16384u;
		uint8_t *last = rom + 16 + 16384;
		memset(rom, 0, len);
		memcpy(rom, "NES\x1a\x02\x00\x20", 7);
		memcpy(last, uxrom, sizeof uxrom);
		for (int v = 0x3ffa; v < 0x4000; v += 2) {
			last[v] = 0x00;
			last[v + 1] = 0xc0;
		}
		nes_pins_default(&want);
		want.bus_conflicts = on;
		nes *m = nes_new(rom, len, &want, &got, why, sizeof why);
		check(m != NULL, "the UxROM image loads");
		if (!m)
			continue;
		check(got.bus_conflicts == on, "UxROM reports the bus conflicts asked");
		for (int i = 0; i < 2; i++)
			nes_step(m, why, sizeof why);
		check(nes_mapper_regs(m, regs, 4) == 1, "UxROM has one register byte");
		check(regs[0] == (on ? 0 : 1), on ? "with bus conflicts the write is ANDed with the ROM"
		                                   : "without bus conflicts the write selects bank 1");
		check(nes_prg_bank(m, 0x8000) == (on ? 0u : 1u), "and $8000 maps that bank");
		nes_free(m);
	}

	size_t len = 16u + 16384u + 2u * 8192u;
	memset(rom, 0, len);
	memcpy(rom, "NES\x1a\x01\x02\x30", 7);
	memcpy(rom + 16, cnrom, sizeof cnrom);
	for (int v = 0x3ffa; v < 0x4000; v += 2) {
		rom[16 + v] = 0x00;
		rom[16 + v + 1] = 0x80;
	}
	nes *m = nes_new(rom, len, NULL, &got, why, sizeof why);
	check(m != NULL && got.bus_conflicts, "the CNROM image loads, bus conflicts on");
	if (m) {
		nes_mapper_regs(m, regs, 4);
		check(regs[0] == 0, "CNROM starts at CHR bank 0");
		for (int i = 0; i < 2; i++)
			nes_step(m, why, sizeof why);
		check(nes_mapper_regs(m, regs, 4) == 1 && regs[0] == 1, "CNROM selects CHR bank 1");
		nes_free(m);
	}
}

int main(int argc, char **argv)
{
	static uint8_t rom[16 + 16384 + 8192];
	static uint8_t ram[2048], ram2[2048], fb[256 * 240];
	uint8_t palette[32];
	size_t len = build_rom(rom);

	/* `nes_test --write-rom PATH`: the program, for the wire test;
	 * --write-battery-rom PATH the battery cartridge, --write-pad-rom
	 * PATH the one whose backdrop shows pad 1's A, --write-tone-rom PATH
	 * one sounding a tone. */
	if (argc == 3 && (!strcmp(argv[1], "--write-rom") || !strcmp(argv[1], "--write-battery-rom") ||
	                  !strcmp(argv[1], "--write-pad-rom") || !strcmp(argv[1], "--write-tone-rom"))) {
		static uint8_t battery[16 + 2 * 16384];
		const uint8_t *image = rom;
		if (!strcmp(argv[1], "--write-battery-rom"))
			len = build_battery(battery), image = battery;
		if (!strcmp(argv[1], "--write-pad-rom"))
			len = build_nrom(rom, pad_program, sizeof pad_program);
		if (!strcmp(argv[1], "--write-tone-rom"))
			len = build_nrom(rom, tone_program, sizeof tone_program);
		FILE *f = fopen(argv[2], "wb");
		if (!f || fwrite(image, 1, len, f) != len || fclose(f) != 0)
			return 1;
		return 0;
	}
	char why[256];
	nes_pins pins;
	nes_cpu_state cpu, cpu2;
	nes_ppu_state ppu;

	/* Refused: not an iNES image. */
	{
		uint8_t bad[32] = "not a rom";
		why[0] = 0;
		check(nes_new(bad, sizeof bad, NULL, NULL, why, sizeof why) == NULL, "a non-iNES image is refused");
		check(why[0] != 0, "the refusal says why");
	}

	nes *m = nes_new(rom, len, NULL, &pins, why, sizeof why);
	check(m != NULL, "the NROM image loads");
	if (!m) {
		printf("nes_new: %s\n", why);
		printf("nes_test: %d cases, %d failed\n", cases, failures + 1);
		return 1;
	}
	check(pins.ram_fill == 0, "RAM is pinned to zero");
	check(pins.refuse_undocumented && pins.refuse_decimal, "undocumented and decimal are refused by default");
	check(!pins.no_open_bus && !pins.no_frame_irq, "open bus and the frame IRQ are reported as modelled");
	check(!pins.bus_conflicts, "bus conflicts are reported off for NROM");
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
	check(!nes_nmi_delivered(m), "with $2000 bit 7 clear no NMI is delivered");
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
	check(cpu.pc == 0x803a || (cpu.pc >= 0x8040 && cpu.pc <= 0x805d), "the program reached its loop or handler");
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

	/* Sound: off until asked, then the core's mix at 48 kHz stereo. Sixty
	 * frames are 60 / 60.0988 s, so about 47,900 frames, twice as many
	 * samples. */
	{
		static int16_t pcm[4 * 48000];
		check(nes_audio_drain(m, pcm, sizeof pcm / sizeof pcm[0]) == 0, "no sound kept until asked");
		nes_audio(m, 1);
		for (int i = 0; i < 60; i++)
			nes_frame(m, why, sizeof why);
		size_t n = nes_audio_drain(m, pcm, sizeof pcm / sizeof pcm[0]);
		check(n > 2 * 47000 && n < 2 * 48900 && n % 2 == 0, "sixty frames give a second of stereo samples");
		check(nes_audio_drain(m, pcm, 16) == 0, "a drain empties it");
		nes_audio(m, 0);
		nes_frame(m, why, sizeof why);
		check(nes_audio_drain(m, pcm, 16) == 0, "off again, nothing is kept");
	}

	/* And it is heard: the tone ROM's pulse 1 at period $0FD, 1.79 MHz /
	 * (16 x 254) = 440 Hz, about 880 crossings of its mean a second.
	 * Mesen's channel volumes default to 0, which gave silence. */
	{
		static uint8_t tone[16 + 16384 + 8192];
		static int16_t pcm[4 * 48000];
		size_t         tlen = build_nrom(tone, tone_program, sizeof tone_program);
		nes           *t = nes_new(tone, tlen, NULL, NULL, why, sizeof why);

		check(t != NULL, "the tone ROM loads");
		if (t) {
			nes_audio(t, 1);
			for (int i = 0; i < 60; i++)
				nes_frame(t, why, sizeof why);
			size_t n = nes_audio_drain(t, pcm, sizeof pcm / sizeof pcm[0]);
			long   sum = 0;
			int    low = 0, high = 0, crossings = 0;
			for (size_t i = 0; i < n; i += 2) {
				sum += pcm[i];
				low = pcm[i] < low ? pcm[i] : low;
				high = pcm[i] > high ? pcm[i] : high;
			}
			long mean = n ? sum / (long)(n / 2) : 0;
			for (size_t i = 2; i < n; i += 2)
				crossings += (pcm[i - 2] - mean) * (pcm[i] - mean) < 0;
			check(high - low > 1000, "a tone is heard, not silence");
			check(crossings > 820 && crossings < 940, "at its pitch, 440 Hz");
			nes_free(t);
		}
	}

	/* The picture after a frame is that frame's, not the one before it.
	 * The pad program writes the backdrop in vblank, so a colour read
	 * after frame k was there for all of frame k's lines: its picture
	 * must be in it at k. Mesen swaps its buffers at the pre-render
	 * line, not at 240, and "previous" answered a frame late (respec,
	 * 2026-12-14). */
	{
		static uint8_t  pad_rom[16 + 16384 + 8192];
		static uint8_t  shown[256 * 240];
		static uint32_t rgb[256 * 240];
		uint32_t        colours[512];
		size_t          plen = build_nrom(pad_rom, pad_program, sizeof pad_program);
		nes            *p = nes_new(pad_rom, plen, NULL, NULL, why, sizeof why);
		int             lagged = 0, compared = 0, changed = 0;

		check(p != NULL, "the pad ROM loads");
		if (p) {
			nes_palette_rgb(p, colours);
			for (int i = 0; i < 12; i++) {
				nes_input(p, 0, i >= 5 && i < 8 ? 0x01 : 0x00);
				nes_frame(p, why, sizeof why);
				uint8_t was = palette[0];
				nes_palette(p, palette);
				changed += i > 0 && palette[0] != was;
				nes_framebuffer(p, shown);
				nes_picture(p, rgb);
				if (i >= 4) {
					compared++;
					lagged += shown[0] != palette[0] || shown[256 * 240 - 1] != palette[0]
					          || rgb[0] != colours[palette[0]];
				}
			}
			check(changed >= 2, "pressing and letting go of A changed the backdrop");
			check(compared && !lagged, "the picture after a frame is that frame's own");
			nes_free(p);
		}
	}

	/* Playing: a button pressed now is in the very next frame (the pad
	 * program's backdrop turns red while A is held), where nes_input's
	 * waits for the boundary after it. And the core keeps no pace of its
	 * own. Its limiter paces by sleeping inside nes_frame, so that is
	 * what is counted: the thread's voluntary switches over 180 frames,
	 * none without it and 43 with it at load 250 (it sleeps only when a
	 * frame comes early, so never where it would not have paced). Wall
	 * time cannot tell on a loaded host: at load 250 sixty frames took 2
	 * to 3 s for 0.43 s on the CPU, with the limiter or without.
	 * Sixty frames still take under their second of the thread's own
	 * CPU time, best of three. */
	{
		static uint8_t  pad_rom[16 + 16384 + 8192];
		static uint32_t rgb[256 * 240];
		size_t          plen = build_nrom(pad_rom, pad_program, sizeof pad_program);
		nes            *p = nes_new(pad_rom, plen, NULL, NULL, why, sizeof why);
		double          best = 1e9, best_wall = 1e9;
		long            slept = 0;

		check(p != NULL, "the pad ROM loads to be played");
		if (p) {
			for (int i = 0; i < 10; i++)
				nes_frame(p, why, sizeof why);
			nes_picture(p, rgb);
			const uint32_t before = rgb[0];
			nes_input_now(p, 0, NES_A);
			nes_frame(p, why, sizeof why);
			nes_picture(p, rgb);
			check(rgb[0] != before, "a button pressed now shows in the next frame");
			nes_input_now(p, 0, 0);
			nes_frame(p, why, sizeof why);
			nes_picture(p, rgb);
			check(rgb[0] == before, "and let go now, in the one after");
			for (int run = 0; run < 3; run++) {
				struct timespec a, b, wa, wb;
				struct rusage   ua, ub;
				getrusage(RUSAGE_THREAD, &ua);
				clock_gettime(CLOCK_MONOTONIC, &wa);
				clock_gettime(CLOCK_THREAD_CPUTIME_ID, &a);
				for (int i = 0; i < 60; i++)
					nes_frame(p, why, sizeof why);
				clock_gettime(CLOCK_THREAD_CPUTIME_ID, &b);
				clock_gettime(CLOCK_MONOTONIC, &wb);
				getrusage(RUSAGE_THREAD, &ub);
				const double took = (double)(b.tv_sec - a.tv_sec) + (double)(b.tv_nsec - a.tv_nsec) / 1e9;
				const double wall = (double)(wb.tv_sec - wa.tv_sec) + (double)(wb.tv_nsec - wa.tv_nsec) / 1e9;
				if (took < best)
					best = took;
				if (wall < best_wall)
					best_wall = wall;
				slept += ub.ru_nvcsw - ua.ru_nvcsw;
			}
			printf("sixty frames: best %.3f s of CPU, %.3f s of wall time; slept %ld times in 180\n",
			       best, best_wall, slept);
			check(slept < 3, "the core does not sleep in a frame: no pace of its own");
			check(best < 0.8, "sixty frames take less than their second of CPU time");
			nes_free(p);
		}
	}

	/* A viewer's pad for one frame: a tap counts, and of two opposite
	 * directions the one held wins over the one tapped. */
	{
		static const uint16_t pairs[2] = { NES_UP | NES_DOWN, NES_LEFT | NES_RIGHT };

		check(play_pad(0, NES_A, pairs) == NES_A, "a tap let go within the frame is a press");
		check(play_pad(NES_RIGHT, NES_RIGHT | NES_LEFT, pairs) == NES_RIGHT, "left let go for right is right alone");
		check(play_pad(NES_RIGHT, NES_A, pairs) == (NES_RIGHT | NES_A), "a tap adds to what is held");
	}

	/* Two machines from one image are the same machine. */
	{
		nes *n = nes_new(rom, len, NULL, NULL, why, sizeof why);
		check(n != NULL, "a second machine loads");
		if (n) {
			nes_run_to(n, 200000, why, sizeof why);
			nes_cpu(n, &cpu2);
			nes *o = nes_new(rom, len, NULL, NULL, why, sizeof why);
			nes_run_to(o, 200000, why, sizeof why);
			nes_cpu(o, &cpu);
			check(memcmp(&cpu, &cpu2, sizeof cpu) == 0, "two machines are deterministic");
			nes_free(o);
			nes_free(n);
		}
	}

	/* Logical nametables: $2400 wrote physical table 0, seen at $2000. */
	{
		static uint8_t logical[4096], physical[2048];
		nes_nametables_logical(m, logical);
		nes_nametables_physical(m, physical);
		check(physical[0] == 0x55, "$2400 wrote the first physical table");
		check(logical[0x000] == 0x55 && logical[0x400] == 0x55, "horizontal: $2000 and $2400 are one table");
		check(logical[0x800] == physical[0x400] && logical[0xc00] == physical[0x400], "horizontal: $2800 and $2C00 the other");
	}

	/* NMI: the handler counts each one at $0301, one per frame. */
	{
		nes_cpu_ram(m, ram);
		uint8_t before = ram[0x301];
		int delivered = 0;
		for (int i = 0; i < 10; i++) {
			nes_frame(m, why, sizeof why);
			delivered += nes_nmi_delivered(m);
		}
		nes_cpu_ram(m, ram);
		int counted = (uint8_t)(ram[0x301] - before);
		check(counted >= 9 && counted <= 11, "ten frames take about ten NMIs");
		check(delivered == 10, "nes_nmi_delivered counts each vblank's NMI once, in its own frame");
	}

	/* Input: the handler strobes pad 1 and keeps the A bit at $0302. */
	nes_input(m, 0, NES_A);
	nes_frame(m, why, sizeof why);
	nes_frame(m, why, sizeof why);
	nes_cpu_ram(m, ram);
	check((ram[0x302] & 1) == 1, "A held reads back from $4016");
	nes_input(m, 0, 0);
	nes_frame(m, why, sizeof why);
	nes_frame(m, why, sizeof why);
	nes_cpu_ram(m, ram);
	check((ram[0x302] & 1) == 0, "A released reads back from $4016");

	/* The access log across a frame with the handler in it. */
	{
		static nes_access log[200000];
		nes_apu_write apu[256];
		nes_apu_log(m, apu, 256);               /* drain what came before */
		nes_log_accesses(m, 1);
		nes_frame(m, why, sizeof why);
		nes_frame(m, why, sizeof why);
		nes_log_accesses(m, 0);
		size_t n = nes_log_drain(m, log, sizeof log / sizeof log[0]);
		check(n > 1000, "a frame logs its accesses");
		int rmw = 0, page = 0, apu_write = 0, fetch = 0;
		for (size_t i = 0; i < n; i++) {
			if (log[i].pc == 0x8040 && log[i].address == 0x0301 && log[i].kind == NES_WRITE_DUMMY
			    && i + 1 < n && log[i + 1].kind == NES_WRITE && log[i + 1].address == 0x0301
			    && log[i + 1].value == (uint8_t)(log[i].value + 1))
				rmw++;
			if (log[i].pc == 0x805a && log[i].address == 0x0300 && log[i].kind == NES_READ_DUMMY)
				page++;
			if (log[i].pc == 0x8055 && log[i].address == 0x4015 && log[i].kind == NES_WRITE
			    && log[i].value == 0x0f)
				apu_write++;
			if (log[i].pc == 0x803a && log[i].address == 0x803a && log[i].kind == NES_READ)
				fetch++;
		}
		check(rmw >= 1, "INC logs its dummy write of the old value, then the new");
		check(page >= 1, "a page-crossing abs,X logs its dummy read");
		check(apu_write >= 1, "a write logs with its instruction's PC");
		check(fetch >= 1, "an opcode fetch logs as a read at its own PC");
		check(nes_log_drain(m, log, 10) == 0, "a drain empties the log");
		check(nes_log_dropped(m) == 0, "a log under its cap drops nothing");
		size_t a = nes_apu_log(m, apu, 256);
		int seen = 0;
		for (size_t i = 0; i < a; i++)
			seen |= apu[i].reg == 0x15 && apu[i].value == 0x0f;
		check(seen, "the APU log has the $4015 write");
		nes_frame(m, why, sizeof why);
		check(nes_log_drain(m, log, 10) == 0, "with the log off nothing is logged");
	}
	check(nes_prg_bank(m, 0x8000) == 0 && nes_prg_bank(m, 0xc000) == 0, "NROM-128 maps bank 0 twice");
	check(nes_prg_bank(m, 0x0300) == NES_NO_BANK, "RAM is no PRG bank");
	check(nes_mapper_regs(m, ram, 6) == 0, "NROM has no mapper registers");

	/* MMC1: the serial load, register by register. */
	{
		static uint8_t mmc1[16 + 2 * 16384];
		uint8_t regs[6];
		size_t mlen = build_mmc1(mmc1);
		nes *k = nes_new(mmc1, mlen, NULL, NULL, why, sizeof why);
		check(k != NULL, "the MMC1 image loads");
		if (k) {
			nes_cpu(k, &cpu);
			check(cpu.pc == 0xc000, "MMC1 powers on with the last bank at $C000");
			check(nes_prg_bank(k, 0xc000) == 1, "the last bank is fixed at $C000");
			for (int i = 0; i < 4; i++)
				nes_step(k, why, sizeof why);
			check(nes_mapper_regs(k, regs, 6) == 6, "MMC1 has six register bytes");
			check(regs[0] == 1 && regs[1] == 0x10, "one write in: count 1, value $10");
			check((regs[2] & 0x0c) == 0x0c, "the reset write set PRG mode 3");
			nes_step(k, why, sizeof why);
			nes_step(k, why, sizeof why);
			nes_mapper_regs(k, regs, 6);
			check(regs[0] == 2 && regs[1] == 0x08, "two writes in: count 2, value $08");
			check(nes_prg_bank(k, 0x8000) == 0, "before the load $8000 is bank 0");
			for (int i = 0; i < 3; i++)
				nes_step(k, why, sizeof why);
			nes_mapper_regs(k, regs, 6);
			check(regs[0] == 0 && (regs[5] & 0x0f) == 1, "the fifth write loads PRG 1 and resets the count");
			check(nes_prg_bank(k, 0x8000) == 1, "after the load $8000 is bank 1");
			static uint8_t chr[8192];
			check(nes_chr_ram(k, chr, sizeof chr) == 8192, "CHR RAM reads out");
			nes_free(k);
		}
	}

	nes_free(m);
	test_refusals();
	test_discrete();
	printf("nes_test: %d cases, %d failed\n", cases, failures);
	return failures != 0;
}
