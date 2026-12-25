/*
 * main.c -- hull-snes: a Super NES, by the vendored Mesen2 core, out of
 * process (project.md #snes), hull-nes's shape with the other console.
 *
 *   hull-snes [--ram zero|ff|random] ROM
 *   hull-snes --version
 *
 * ROM is a cartridge's image, .sfc or .smc, a copier's 512-byte header
 * skipped; Mesen2 finds its mapping (LoROM, HiROM, ExHiROM, SA-1, ...)
 * from its header. --ram is what the work RAM, the save RAM and the sound
 * CPU's RAM hold at power-on: zero (the default) or ff, the same each
 * start, or random, Mesen's own, not.
 *
 * Reads one request per line on stdin and writes one reply per line on
 * stdout, both s-expressions, as hull-nes and hull-genesis do. Numbers are
 * decimal, byte blocks one hex string, addresses the 65816's 24-bit ones
 * (bank << 16 | offset). First:
 *
 *   (ready (version "...") (cartridge (name "...") (map-mode N) (rom-type N)
 *          (rom-size N) (sram-size N) (pal 0|1)) (ram-fill N|random))
 *
 * or (error "why") and exit status 1, then requests:
 *
 *   (frame) (frames N)       run to the end of the frame under way, or
 *                            of N: the PPU's vblank begun, the pads taken;
 *                            (ok CLOCK), the master clock (21.477 MHz, or
 *                            21.281 PAL) from power-on
 *   (step) (step N)          one instruction of the 65816's, or N, the rest
 *                            of the machine running beside it (in WAI, or
 *                            after STP, an idle cycle); answers as (cpu)
 *   (until PC [MAX])         run until the 65816 is about to fetch an
 *   (until (PC ...) [MAX])   instruction at PC (or one of them) -- the
 *                            instruction under way first finished -- and
 *                            stop there, inside the frame: (reached CLOCK),
 *                            the list form (reached PC CLOCK); or, MAX
 *                            frames (600) ended first, (limit MAX)
 *   (input PORT BITS)        PORT 0 or 1 holds BITS, as the 65816 reads
 *   (input PORT BUTTON ...)  them from $4218-$4219: B 32768, Y 16384,
 *                            select 8192, start 4096, up 2048, down 1024,
 *                            left 512, right 256, A 128, X 64, L 32, R 16;
 *                            or the buttons named (b y select start up
 *                            down left right a x l r); none lets go. Taken
 *                            at the next frame's end, as the console polls
 *                            them. (pad 1|2 ...) is the same, its ports
 *                            counted from 1 as hull-genesis counts them
 *   (cpu)                    (cpu (a N) (x N) (y N) (s N) (d N) (pc N) (db N)
 *                            (pb N) (p N) (e 0|1) (stopped 0|1|2) (cycles N)
 *                            (clock N) (frame N)): stopped 1 in WAI, 2
 *                            after STP; cycles the CPU's from power-on,
 *                            clock the master clock, frame the frames
 *                            finished
 *   (cpu set (REG N) ...)    REG of a x y s d pc db pb p e; e and p's X flag
 *                            narrow what they narrow on the chip
 *   (memory SPACE ADDR LEN)  (memory "HEX"): SPACE wram (128 KiB; ADDR its
 *   (memory ADDR LEN)        offset or its address, $7E0000-$7FFFFF), sram
 *                            (the cartridge's save RAM), rom (by the
 *                            image's offset, its copier header left out),
 *                            vram, cgram, oam, aram (the sound CPU's 64
 *                            KiB) or bus (the 65816's address space, read
 *                            as a debugger would, without side effects).
 *                            Without SPACE, wram
 *   (poke SPACE ADDR "HEX")  (ok N): written into any of them but bus,
 *   (poke ADDR "HEX")        directly, without the cycles the 65816 would
 *                            spend
 *   (log on) (log on reads)  record every write the 65816 and the DMA
 *   (log off)                channels make (and with reads, their reads)
 *   (drain)                  (writes (dropped N) ENTRY ...), oldest first, the
 *                            log emptied: an ENTRY (KIND PC ADDR VALUE
 *                            CLOCK), KIND w, w-dummy (an emulation-mode
 *                            read-modify-write's first), r, dma (a DMA or
 *                            HDMA channel's write) or dma-r; PC the
 *                            instruction's (a DMA's, the instruction under
 *                            way as it ran -- the write to $420B that
 *                            started it), CLOCK the master clock after it
 *   (marks on) (marks off)   keep, afresh, or stop keeping a mark for each
 *                            byte of the cartridge's ROM, by its offset as
 *                            the mapping reads it: whether the 65816 has
 *                            fetched it as an opcode or operand, and the PC
 *                            of the instruction that last read it -- by
 *                            its own read, or a DMA's it started
 *   (marks)                  (marks (size N) (executed (START LEN) ...)
 *                            (read (START LEN PC) ...) (dma (START LEN PC)
 *                            ...)): runs of the ROM's bytes alike
 *   (save) (load "HEX")      the whole machine, (state "HEX") and (ok); a
 *                            state may be taken inside a frame
 *   (picture)                the last frame the PPU finished, (picture
 *                            (width W) (height H) "RGB..."), 3 bytes a
 *                            pixel: 256 x 224, 512 x 448 high-resolution or
 *                            interlaced, 239 or 478 lines with overscan
 *   (screenshot "PATH")      the same, as a PPM file
 *   (cartridge) (version) (quit)
 *
 * A reply is the block named as the request was, (ok ...), or (error
 * "why"). End of input ends it as (quit) does; it never forks.
 *
 *   hull-snes --window [--frames N] [--screenshot PATH] [--view SOCKET]
 *             [--sound SOCKET] [--control SOCKET] [--resume STATE]
 *             [--ram zero|ff|random] ROM
 *
 * plays it instead, on an SDL window at the console's frame rate, as
 * hull-nes --window plays a NES (play/window.h): the keyboard is pad 1 --
 * the arrows, X for A, Z for B, S for X, A for Y, Q and W for L and R,
 * Enter Start, Right Shift Select -- its sound on the default device. The
 * picture is 512 x 448, a low-resolution frame doubled. --view SOCKET
 * serves it to viewers: the line "hull-snes view 1 256 224 rgb", then 256
 * x 224 frames, a high-resolution one halved; each byte a viewer writes is
 * half of pad 1: one under $80 its up, down, left, right, B, A and Y (bits
 * 1 to 64), one from $80 its X, L, R, Start and Select (bits 1 to 16).
 * --sound SOCKET serves the sound, "hull-snes sound 2 48000 2 s16le".
 * --control and --resume are hull-nes's. A cartridge with save RAM keeps
 * it beside the ROM, GAME.srm for GAME.sfc: read at the start, written
 * when it has changed every 300 frames and at the end.
 *
 * What it does is said on stderr, `hull-snes: LEVEL: TEXT`; built with
 * -DHULL_NO_LOG it says nothing there.
 *
 * A separate program, because it links the GPL-3 core: hull itself never
 * does.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include <SDL.h>

#include "snes.h"
#include "../play/request.h"
#include "../play/serve.h"
#include "../play/until.h"
#include "../play/window.h"

#ifdef HULL_NO_LOG
#define SAY(level, ...) ((void)0)
#else
#define SAY(level, ...) say(level, __VA_ARGS__)
static void say(const char *level, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void say(const char *level, const char *format, ...)
{
	va_list ap;

	fprintf(stderr, "hull-snes: %s: ", level);
	va_start(ap, format);
	vfprintf(stderr, format, ap);
	va_end(ap);
	fputc('\n', stderr);
}
#endif

/* The largest picture: 512 x 478, interlaced with overscan. */
enum { PICTURE_MOST = 512 * 478 };

static int ram_fill = 0x00;

/* --- replies ------------------------------------------------------------- */

static void put_cpu(snes *m)
{
	snes_cpu_state c;

	snes_cpu(m, &c);
	printf("(cpu (a %u) (x %u) (y %u) (s %u) (d %u) (pc %u) (db %u) (pb %u) (p %u) (e %u)"
	       " (stopped %u) (cycles %llu) (clock %llu) (frame %u))\n", c.a, c.x, c.y, c.s, c.d,
	       c.pc, c.db, c.pb, c.p, c.e, c.stopped, (unsigned long long)c.cycles,
	       (unsigned long long)snes_clock(m), snes_frames(m));
}

static void put_cartridge(snes *m)
{
	snes_cartridge c;

	snes_cartridge_of(m, &c);
	printf("(cartridge (name ");
	play_put_text(c.name);
	printf(") (map-mode %u) (rom-type %u) (rom-size %u) (sram-size %u) (pal %d))", c.map_mode,
	       c.rom_type, c.rom_size, c.sram_size, c.pal);
}

static void put_ok_clock(snes *m)
{
	printf("(ok %llu)\n", (unsigned long long)snes_clock(m));
}

static const char *kind_name(uint8_t kind)
{
	switch (kind) {
	case SNES_WRITE:       return "w";
	case SNES_WRITE_DUMMY: return "w-dummy";
	case SNES_READ:        return "r";
	case SNES_DMA_WRITE:   return "dma";
	default:               return "dma-r";
	}
}

/* Runs of the ROM's bytes alike: last read the way `kind` says, by one
 * instruction. */
static void put_reads(const uint32_t *marks, uint32_t size, uint32_t kind)
{
	const uint32_t how = SNES_MARK_READ | SNES_MARK_DMA;

	for (uint32_t i = 0; i < size;) {
		uint32_t j = i + 1, pc = marks[i] & SNES_MARK_PC;

		if ((marks[i] & how) != kind) {
			i++;
			continue;
		}
		while (j < size && (marks[j] & how) == kind && (marks[j] & SNES_MARK_PC) == pc)
			j++;
		printf(" (%u %u %u)", i, j - i, pc);
		i = j;
	}
}

static void put_marks(const uint32_t *marks, uint32_t size)
{
	printf("(marks (size %u) (executed", size);
	for (uint32_t i = 0; i < size;) {
		uint32_t j = i + 1;

		if (!(marks[i] & SNES_MARK_EXECUTED)) {
			i++;
			continue;
		}
		while (j < size && (marks[j] & SNES_MARK_EXECUTED))
			j++;
		printf(" (%u %u)", i, j - i);
		i = j;
	}
	printf(") (read");
	put_reads(marks, size, SNES_MARK_READ);
	printf(") (dma");
	put_reads(marks, size, SNES_MARK_DMA);
	printf("))\n");
}

/* --- the arguments ------------------------------------------------------- */

static const struct { const char *name; snes_space space; } spaces[] = {
	{"wram", SNES_WRAM}, {"sram", SNES_SRAM}, {"rom", SNES_ROM}, {"vram", SNES_VRAM},
	{"cgram", SNES_CGRAM}, {"oam", SNES_OAM}, {"aram", SNES_ARAM}, {"bus", SNES_BUS},
};

/* SPACE's place in `spaces`, or -1. */
static int space_named(const char *name)
{
	for (size_t i = 0; i < sizeof spaces / sizeof spaces[0]; i++)
		if (!strcmp(name, spaces[i].name))
			return (int)i;
	return -1;
}

/* The work RAM by its offset or by its address. */
static uint32_t space_address(snes_space space, unsigned long long address)
{
	if (space == SNES_WRAM && address >= 0x7E0000ull && address <= 0x7FFFFFull)
		return (uint32_t)(address - 0x7E0000ull);
	return (uint32_t)address;
}

static const struct { const char *name; uint16_t bit; } buttons[] = {
	{"b", SNES_B}, {"y", SNES_Y}, {"select", SNES_SELECT}, {"start", SNES_START},
	{"up", SNES_UP}, {"down", SNES_DOWN}, {"left", SNES_LEFT}, {"right", SNES_RIGHT},
	{"a", SNES_A}, {"x", SNES_X}, {"l", SNES_L}, {"r", SNES_R},
};

/* The buttons the arguments from `from` hold: 0, or -1. */
static int held_of(const play_request *r, int from, uint16_t *out)
{
	unsigned long long n;

	*out = 0;
	if (r->count == from + 1 && play_number(r->arg[from], &n) == 0) {
		if (n > 0xffff)
			return -1;
		*out = (uint16_t)n;
		return 0;
	}
	for (int i = from; i < r->count; i++) {
		size_t k;

		if (r->list[i])
			return -1;
		for (k = 0; k < sizeof buttons / sizeof buttons[0]; k++)
			if (!strcasecmp(r->arg[i], buttons[k].name))
				break;
		if (k == sizeof buttons / sizeof buttons[0])
			return -1;
		*out |= buttons[k].bit;
	}
	return 0;
}

/* --- the requests -------------------------------------------------------- */

static until_list until;

/* (until ...): run on until the 65816 is about to fetch an instruction
 * at one of `until`'s addresses, the one under way first; 1 reached, 0
 * after `max` frames' ends. */
static int run_until(snes *m, unsigned long long max, unsigned long long *ended)
{
	uint32_t frame = snes_frames(m);

	*ended = 0;
	for (;;) {
		snes_step(m);
		if (snes_frames(m) != frame) {
			frame = snes_frames(m);
			if (++*ended >= max)
				return 0;
		}
		snes_cpu_state c;
		snes_cpu(m, &c);
		if (c.stopped == 0 && until_has(&until, snes_pc(m)))
			return 1;
	}
}

static void picture_rgb(snes *m, uint8_t **rgb, int *width, int *height)
{
	static uint32_t picture[PICTURE_MOST];
	static uint8_t  bytes[PICTURE_MOST * 3];

	snes_picture(m, picture, width, height);
	for (size_t i = 0; i < (size_t)*width * (size_t)*height; i++) {
		bytes[3 * i]     = (uint8_t)(picture[i] >> 16);
		bytes[3 * i + 1] = (uint8_t)(picture[i] >> 8);
		bytes[3 * i + 2] = (uint8_t)picture[i];
	}
	*rgb = bytes;
}

static void answer_memory(snes *m, const play_request *r, int poke)
{
	unsigned long long address, length = 0;
	int                named = r->count >= 1 && !r->list[0] && space_named(r->arg[0]) >= 0;
	int                at = named ? 1 : 0;
	snes_space         space = named ? spaces[space_named(r->arg[0])].space : SNES_WRAM;
	uint8_t           *bytes = NULL;
	size_t             n = 0;

	if (r->count != at + 2 || play_number(r->arg[at], &address) < 0 || address > 0xFFFFFFull
	    || (poke ? play_unhex(r->arg[at + 1], &bytes, &n) < 0
	             : play_number(r->arg[at + 1], &length) < 0 || length > (1u << 24))) {
		play_error(poke ? "(poke [SPACE] ADDR \"HEX\"), SPACE wram sram rom vram cgram oam aram"
		                : "(memory [SPACE] ADDR LEN), SPACE wram sram rom vram cgram oam aram bus");
		return;
	}
	uint32_t from = space_address(space, address);
	if (poke) {
		if (snes_poke(m, space, from, bytes, n) < 0) {
			play_error(space == SNES_BUS ? "the bus is read, not poked: poke the memory behind it"
			                             : "past the end of that memory");
		} else {
			SAY("debug", "%zu bytes poked into %s at %u", n, named ? r->arg[0] : "wram", from);
			printf("(ok %zu)\n", n);
		}
		free(bytes);
		return;
	}
	if ((bytes = malloc(length ? length : 1)) == NULL) {
		play_error("out of memory");
		return;
	}
	if (snes_read(m, space, from, bytes, length) < 0)
		play_error("past the end of that memory");
	else
		play_hex_reply("memory", bytes, length);
	free(bytes);
}

static void answer_cpu_set(snes *m, const play_request *r)
{
	snes_cpu_state before;

	snes_cpu(m, &before);
	for (int i = 1; i < r->count; i++) {
		char               name[8];
		unsigned long long value;
		char              *text = r->arg[i];

		if (!r->list[i] || sscanf(text, " %7s %llu", name, &value) != 2 || value > 0xFFFFFFull
		    || snes_cpu_set(m, name, (uint32_t)value) < 0) {
			play_error("(cpu set (REG N) ...), REG of a x y s d pc db pb p e");
			return;
		}
	}
	put_cpu(m);
}

/* One request answered; returns 1 to stop. */
static int answer(snes *m, play_request *r)
{
	char               why[256] = "";
	unsigned long long a = 0;

	if (!strcmp(r->word, "quit"))
		return 1;
	if (!strcmp(r->word, "frame") || !strcmp(r->word, "frames")) {
		a = 1;
		if (!strcmp(r->word, "frames") && (r->count != 1 || play_number(r->arg[0], &a) < 0)) {
			play_error("(frames N)");
			return 0;
		}
		for (unsigned long long i = 0; i < a; i++)
			snes_frame(m);
		put_ok_clock(m);
	} else if (!strcmp(r->word, "step")) {
		a = 1;
		if (r->count > 1 || (r->count == 1 && play_number(r->arg[0], &a) < 0)) {
			play_error("(step) or (step N)");
			return 0;
		}
		for (unsigned long long i = 0; i < a; i++)
			snes_step(m);
		put_cpu(m);
	} else if (!strcmp(r->word, "until")) {
		unsigned long long max = 600, ended;
		int                listed = r->count >= 1 && r->list[0];
		int                bad = r->count < 1 || r->count > 2
		                         || (r->count == 2 && (play_number(r->arg[1], &max) < 0 || max == 0));

		until.count = 0;
		if (!bad && listed) {
			char *p = r->arg[0];
			while (!bad && *p) {
				char *end;
				while (isspace((unsigned char)*p))
					p++;
				if (!*p)
					break;
				a = strtoull(p, &end, 10);
				if (end == p || a > 0xFFFFFFull || until_add(&until, (uint32_t)a) != 0)
					bad = 1;
				p = end;
			}
		} else if (!bad) {
			bad = play_number(r->arg[0], &a) < 0 || a > 0xFFFFFFull || until_add(&until, (uint32_t)a) != 0;
		}
		if (bad || until.count == 0) {
			until.count = 0;
			play_error("(until PC [MAX]) or (until (PC ...) [MAX]), 24-bit addresses, MAX frames from 1");
			return 0;
		}
		if (!run_until(m, max, &ended)) {
			SAY("debug", "no address reached in %llu frames", ended);
			printf("(limit %llu)\n", ended);
		} else if (listed) {
			printf("(reached %u %llu)\n", snes_pc(m), (unsigned long long)snes_clock(m));
		} else {
			printf("(reached %llu)\n", (unsigned long long)snes_clock(m));
		}
		until.count = 0;
	} else if (!strcmp(r->word, "input") || !strcmp(r->word, "pad")) {
		uint16_t held;
		int      pad = r->word[0] == 'p';
		if (r->count < 1 || play_number(r->arg[0], &a) < 0 || (pad ? a < 1 || a > 2 : a > 1)
		    || held_of(r, 1, &held) < 0) {
			play_error(pad ? "(pad 1|2 BUTTON ...) or (pad 1|2 BITS), of b y select start up down left right a x l r"
			               : "(input 0|1 BUTTON ...) or (input 0|1 BITS), of b y select start up down left right a x l r");
			return 0;
		}
		snes_input(m, (unsigned)(pad ? a - 1 : a), held);
		printf("(ok %u)\n", held);
	} else if (!strcmp(r->word, "cpu") && r->count == 0) {
		put_cpu(m);
	} else if (!strcmp(r->word, "cpu") && r->count >= 2 && !r->list[0] && !strcmp(r->arg[0], "set")) {
		answer_cpu_set(m, r);
	} else if (!strcmp(r->word, "memory")) {
		answer_memory(m, r, 0);
	} else if (!strcmp(r->word, "poke")) {
		answer_memory(m, r, 1);
	} else if (!strcmp(r->word, "log")) {
		int on = r->count >= 1 && !strcmp(r->arg[0], "on");
		int reads = r->count == 2 && on && !strcmp(r->arg[1], "reads");
		if (!(r->count == 1 && (on || !strcmp(r->arg[0], "off"))) && !reads) {
			play_error("(log on), (log on reads) or (log off)");
			return 0;
		}
		snes_log(m, on, reads);
		SAY("debug", "the log %s%s", on ? "on" : "off", reads ? ", reads too" : "");
		printf("(ok)\n");
	} else if (!strcmp(r->word, "drain")) {
		static snes_access log[4096];
		size_t             n;
		printf("(writes (dropped %llu)", (unsigned long long)snes_log_dropped(m));
		while ((n = snes_log_drain(m, log, sizeof log / sizeof log[0])) > 0)
			for (size_t i = 0; i < n; i++)
				printf(" (%s %u %u %u %llu)", kind_name(log[i].kind), log[i].pc, log[i].address,
				       log[i].value, (unsigned long long)log[i].clock);
		printf(")\n");
	} else if (!strcmp(r->word, "marks")) {
		uint32_t        size;
		const uint32_t *marks = snes_marks_of(m, &size);
		if (r->count == 1 && (!strcmp(r->arg[0], "on") || !strcmp(r->arg[0], "off"))) {
			int on = r->arg[0][1] == 'n';
			if (snes_marks(m, on, why, sizeof why) < 0) {
				play_error(why);
				return 0;
			}
			snes_marks_of(m, &size);
			if (on)
				SAY("info", "marking the ROM's %u bytes: executed, and the last read's PC", size);
			printf("(ok)\n");
		} else if (r->count == 0 && marks) {
			put_marks(marks, size);
		} else {
			play_error(r->count == 0 ? "no marks: (marks on) first" : "(marks on), (marks off) or (marks)");
		}
	} else if (!strcmp(r->word, "save")) {
		size_t   n = snes_state_size(m);
		uint8_t *blob = malloc(n);
		if (!blob) {
			play_error("out of memory");
			return 0;
		}
		snes_save(m, blob);
		play_hex_reply("state", blob, n);
		free(blob);
	} else if (!strcmp(r->word, "load")) {
		uint8_t *blob;
		size_t   n;
		if (r->count != 1 || play_unhex(r->arg[0], &blob, &n) < 0) {
			play_error("(load \"HEX\")");
			return 0;
		}
		if (snes_load(m, blob, n, why, sizeof why) < 0)
			play_error(why);
		else
			printf("(ok)\n");
		free(blob);
	} else if (!strcmp(r->word, "picture") || !strcmp(r->word, "screenshot")) {
		uint8_t *rgb;
		int      width, height;
		if (r->word[0] == 's' && r->count != 1) {
			play_error("(screenshot \"PATH\")");
			return 0;
		}
		picture_rgb(m, &rgb, &width, &height);
		if (r->word[0] == 'p') {
			printf("(picture (width %d) (height %d) ", width, height);
			play_put_hex(rgb, (size_t)width * (size_t)height * 3);
			printf(")\n");
			return 0;
		}
		FILE *f = fopen(r->arg[0], "wb");
		int   ok = f != NULL;
		if (f) {
			fprintf(f, "P6\n%d %d\n255\n", width, height);
			ok = fwrite(rgb, 3, (size_t)width * (size_t)height, f) == (size_t)width * (size_t)height;
			if (fclose(f) != 0)
				ok = 0;
		}
		if (!ok) {
			snprintf(why, sizeof why, "%s cannot be written: %s", r->arg[0], strerror(errno));
			play_error(why);
		} else {
			printf("(ok)\n");
		}
	} else if (!strcmp(r->word, "cartridge")) {
		put_cartridge(m);
		putchar('\n');
	} else if (!strcmp(r->word, "version")) {
		printf("(version ");
		play_put_text(snes_version());
		printf(")\n");
	} else {
		play_error("unknown request");
	}
	return 0;
}

/* --- played: play/window.h's machine ------------------------------------- */

/*
 * A cartridge's save RAM, when played: kept in GAME.srm beside GAME.sfc,
 * as emulators keep it. Read at the start; written when it has changed,
 * through a temporary file renamed over it. A file of another size is left
 * alone and nothing is written over it.
 */
static char    *battery_path;
static uint8_t *battery_last;
static size_t   battery_length;

static void battery_open(snes *m, const char *rom)
{
	uint8_t probe[1];
	size_t  n = strlen(rom), got;

	battery_length = snes_save_ram(m, probe, 0);
	if (battery_length == 0 || (battery_last = malloc(battery_length)) == NULL)
		return;
	snes_save_ram(m, battery_last, battery_length);
	const char *slash = strrchr(rom, '/'), *dot = strrchr(rom, '.');
	if (dot && (!slash || dot > slash))
		n = (size_t)(dot - rom);
	if (!(battery_path = malloc(n + 5)))
		return;
	memcpy(battery_path, rom, n);
	memcpy(battery_path + n, ".srm", 5);
	uint8_t *saved = play_read_file(battery_path, &got, (size_t)16 << 20);
	if (!saved) {
		SAY("info", "no %s: the cartridge's RAM as it powered on", battery_path);
		return;
	}
	if (got != battery_length || snes_set_save_ram(m, saved, got) != 0) {
		SAY("warning", "%s is %zu bytes, the cartridge keeps %zu: not loaded, and not written over",
		    battery_path, got, battery_length);
		free(battery_path);
		battery_path = NULL;
	} else {
		memcpy(battery_last, saved, got);
		SAY("info", "the cartridge's RAM read from %s", battery_path);
	}
	free(saved);
}

static int machine_battery_write(void *machine)
{
	static uint8_t *now;

	if (!battery_path || (!now && (now = malloc(battery_length)) == NULL))
		return 0;
	if (snes_save_ram(machine, now, battery_length) != battery_length || !memcmp(now, battery_last, battery_length))
		return 0;
	size_t n = strlen(battery_path);
	char  *temporary = malloc(n + 5);
	if (!temporary)
		return -1;
	memcpy(temporary, battery_path, n);
	memcpy(temporary + n, ".new", 5);
	FILE *f = fopen(temporary, "wb");
	int   ok = f && fwrite(now, 1, battery_length, f) == battery_length;
	if (f && fclose(f) != 0)
		ok = 0;
	if (ok && rename(temporary, battery_path) != 0)
		ok = 0;
	if (!ok) {
		SAY("error", "cannot write %s: %s", battery_path, strerror(errno));
		remove(temporary);
	} else {
		memcpy(battery_last, now, battery_length);
		SAY("debug", "the cartridge's RAM written to %s", battery_path);
	}
	free(temporary);
	return ok ? 0 : -1;
}

/* Each viewer's pad 1, its two halves, as the head says. */
static uint8_t  viewers_low[PLAY_CLIENTS];
static uint8_t  viewers_high[PLAY_CLIENTS];
static uint16_t viewers_tapped;     /* pressed since the last frame, let go or not */

static void viewer_input(void *context, int i, const uint8_t *bytes, size_t length)
{
	(void)context;
	for (size_t k = 0; k < length; k++) {
		if (bytes[k] & 0x80u)
			viewers_high[i] = bytes[k] & 0x1Fu;
		else
			viewers_low[i] = bytes[k] & 0x7Fu;
		viewers_tapped |= (uint16_t)(viewers_low[i] | viewers_high[i] << 7);
	}
}

static void viewer_gone(void *context, int i)
{
	(void)context;
	viewers_low[i] = viewers_high[i] = 0;
}

/* The viewers' twelve bits, up 1 down 2 left 4 right 8 B 16 A 32 Y 64,
 * then X L R Start Select, as the SNES reads them. */
static uint16_t viewers_pad(void)
{
	static const uint16_t bits[12] = { SNES_UP, SNES_DOWN, SNES_LEFT, SNES_RIGHT, SNES_B, SNES_A,
	                                   SNES_Y, SNES_X, SNES_L, SNES_R, SNES_START, SNES_SELECT };
	static const uint16_t pairs[2] = { 1 | 2, 4 | 8 };
	uint16_t held = 0, pad = 0;

	for (int i = 0; i < PLAY_CLIENTS; i++)
		held |= (uint16_t)(viewers_low[i] | viewers_high[i] << 7);
	held = play_pad(held, viewers_tapped, pairs);
	viewers_tapped = 0;
	for (int k = 0; k < 12; k++)
		if (held & (1u << k))
			pad |= bits[k];
	return pad;
}

static void machine_input(void *machine, const uint8_t *keys)
{
	uint16_t held = (uint16_t)((keys[SDL_SCANCODE_X] ? SNES_A : 0) | (keys[SDL_SCANCODE_Z] ? SNES_B : 0)
	                           | (keys[SDL_SCANCODE_S] ? SNES_X : 0) | (keys[SDL_SCANCODE_A] ? SNES_Y : 0)
	                           | (keys[SDL_SCANCODE_Q] ? SNES_L : 0) | (keys[SDL_SCANCODE_W] ? SNES_R : 0)
	                           | (keys[SDL_SCANCODE_RSHIFT] ? SNES_SELECT : 0)
	                           | (keys[SDL_SCANCODE_RETURN] ? SNES_START : 0)
	                           | (keys[SDL_SCANCODE_UP] ? SNES_UP : 0)
	                           | (keys[SDL_SCANCODE_DOWN] ? SNES_DOWN : 0)
	                           | (keys[SDL_SCANCODE_LEFT] ? SNES_LEFT : 0)
	                           | (keys[SDL_SCANCODE_RIGHT] ? SNES_RIGHT : 0));
	snes_input_now(machine, 0, (uint16_t)(held | viewers_pad()));
}

static int machine_frame(void *machine, char *why, size_t cap)
{
	(void)why;
	(void)cap;
	snes_frame(machine);
	return 0;
}

/* 512 x 448: a low-resolution frame doubled, the lines past 448 (an
 * overscan frame's) left out. */
static void machine_picture(void *machine, uint32_t *out)
{
	static uint32_t picture[PICTURE_MOST];
	int             width, height;

	snes_picture(machine, picture, &width, &height);
	if (width == 0) {
		memset(out, 0, 512 * 448 * sizeof *out);
		return;
	}
	int doubled = width < 512;
	for (int y = 0; y < 448; y++) {
		int from = doubled ? y / 2 : y;
		for (int x = 0; x < 512; x++)
			out[y * 512 + x] = from < height ? picture[from * width + (doubled ? x / 2 : x)] : 0;
	}
}

/* The view's 256 x 224 from the window's 512 x 448: every other pixel of
 * every other line. */
static void machine_view(const uint32_t *picture, uint8_t *rgb)
{
	for (int y = 0; y < 224; y++) {
		for (int x = 0; x < 256; x++) {
			uint32_t c = picture[(2 * y) * 512 + 2 * x];
			uint8_t *o = rgb + 3 * (y * 256 + x);
			o[0] = (uint8_t)(c >> 16);
			o[1] = (uint8_t)(c >> 8);
			o[2] = (uint8_t)c;
		}
	}
}

static void machine_audio(void *machine, int on)
{
	snes_audio(machine, on);
}

static size_t machine_audio_drain(void *machine, int16_t *out, size_t cap)
{
	return snes_audio_drain(machine, out, cap);
}

static size_t machine_state_size(void *machine)
{
	return snes_state_size(machine);
}

static void machine_save(void *machine, void *blob)
{
	snes_save(machine, blob);
}

static int machine_load(void *machine, const void *blob, size_t length, char *why, size_t cap)
{
	return snes_load(machine, blob, length, why, cap);
}

static play_machine played = {
	.program = "hull-snes", .width = 512, .height = 448, .scale = 2,
	.view_header = "hull-snes view 1 256 224 rgb\n", .view_width = 256, .view_height = 224,
	.sound_header = "hull-snes sound 2 48000 2 s16le\n",
	.frame = machine_frame, .picture = machine_picture, .view = machine_view, .input = machine_input,
	.view_input = viewer_input, .view_gone = viewer_gone, .audio = machine_audio,
	.audio_drain = machine_audio_drain, .battery_write = machine_battery_write,
	.state_size = machine_state_size, .save = machine_save, .load = machine_load,
};

static int usage(void)
{
	fprintf(stderr, "usage: hull-snes [--ram zero|ff|random] ROM\n"
	                "       hull-snes --window [--frames N] [--screenshot PATH] [--view SOCKET] [--sound SOCKET]\n"
	                "                 [--control SOCKET] [--resume STATE] [--ram zero|ff|random] ROM\n"
	                "       hull-snes --version\n"
	                "requests on stdin, one per line; see snes/main.c\n");
	return 2;
}

int main(int argc, char **argv)
{
	char        why[256];
	size_t      length;
	int         i;
	int         window = 0;
	long        frames = 0;
	const char *screenshot = NULL, *view = NULL, *sound = NULL, *control = NULL, *resume = NULL;

	for (i = 1; i < argc && argv[i][0] == '-'; i++) {
		const char *flag = argv[i];
		if (!strcmp(flag, "--version")) {
			printf("%s\n", snes_version());
			return 0;
		} else if (!strcmp(flag, "--ram") && i + 1 < argc) {
			const char *fill = argv[++i];
			if (!strcmp(fill, "zero"))
				ram_fill = 0x00;
			else if (!strcmp(fill, "ff"))
				ram_fill = 0xff;
			else if (!strcmp(fill, "random"))
				ram_fill = -1;
			else
				return usage();
		} else if (!strcmp(flag, "--window")) {
			window = 1;
		} else if (!strcmp(flag, "--frames") && i + 1 < argc) {
			frames = strtol(argv[++i], NULL, 10);
			if (frames <= 0)
				return usage();
		} else if (!strcmp(flag, "--screenshot") && i + 1 < argc) {
			screenshot = argv[++i];
		} else if (!strcmp(flag, "--view") && i + 1 < argc) {
			view = argv[++i];
		} else if (!strcmp(flag, "--sound") && i + 1 < argc) {
			sound = argv[++i];
		} else if (!strcmp(flag, "--control") && i + 1 < argc) {
			control = argv[++i];
		} else if (!strcmp(flag, "--resume") && i + 1 < argc) {
			resume = argv[++i];
		} else {
			return usage();
		}
	}
	if (i != argc - 1)
		return usage();

	uint8_t *rom = play_read_file(argv[i], &length, (size_t)64 << 20);
	if (!rom) {
		snprintf(why, sizeof why, "cannot read %s", argv[i]);
		play_error(why);
		return 1;
	}
	snes *m = snes_new("hull-snes", rom, length, ram_fill, why, sizeof why);
	free(rom);
	if (!m) {
		SAY("error", "%s refused: %s", argv[i], why);
		play_error(why);
		return 1;
	}
	snes_cartridge cart;
	snes_cartridge_of(m, &cart);
	SAY("info", "%s: \"%s\", map mode $%02X, %u bytes of ROM, %u of save RAM, %.4f frames a second",
	    argv[i], cart.name, cart.map_mode, cart.rom_size, cart.sram_size, cart.fps);
	if (window) {
		played.machine = m;
		played.period = 1.0 / cart.fps;
		battery_open(m, argv[i]);
		/* A state to start from, hull stop --save's: loaded, then gone. */
		if (resume) {
			if (play_read_state(&played, resume, why, sizeof why) != 0) {
				SAY("error", "the saved state cannot be resumed: %s; `hull snapshot delete FILE "
				    "hull-saved` discards it", why);
				snes_free(m);
				return 1;
			}
			if (unlink(resume) != 0)
				SAY("warning", "%s was resumed and cannot be removed: %s", resume, strerror(errno));
			else
				SAY("info", "resumed from %s, which is spent", resume);
		}
		int status = play_window(&played, frames, screenshot, view, sound, control);
		free(battery_path);
		free(battery_last);
		snes_free(m);
		return status;
	}
	printf("(ready (version ");
	play_put_text(snes_version());
	printf(") ");
	put_cartridge(m);
	if (ram_fill < 0)
		printf(" (ram-fill random))\n");
	else
		printf(" (ram-fill %d))\n", ram_fill);
	fflush(stdout);

	char        *line = NULL;
	size_t       cap = 0;
	play_request r;
	while (getline(&line, &cap, stdin) > 0) {
		if (play_parse(line, &r) < 0)
			play_error("not a request");
		else if (answer(m, &r))
			break;
		fflush(stdout);
	}
	free(line);
	free(until.pc);
	snes_free(m);
	return 0;
}
