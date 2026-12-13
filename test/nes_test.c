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
		nes *k = nes_new(mmc1, mlen, NULL, why, sizeof why);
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
	printf("nes_test: %d cases, %d failed\n", cases, failures);
	return failures != 0;
}
