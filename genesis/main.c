/*
 * main.c -- hull-genesis: a Mega Drive (Genesis), by Genesis Plus GX, out
 * of process (project.md #genesis).
 *
 *   hull-genesis [--region auto|usa|europe|japan] [--seed N] [--bios DIR] ROM
 *   hull-genesis --version
 *
 * ROM is a cartridge's image, or a Mega CD disc's: GAME.cue with its
 * tracks beside it, or a cooked GAME.iso. A disc boots from the Mega
 * CD's BIOS, the user's own dump -- hull carries none -- read from
 * --bios DIR, by default $XDG_DATA_HOME/hull/megacd-bios, under the
 * names Genesis Plus GX's SDL port gives them: bios_CD_U.bin (USA),
 * bios_CD_E.bin (Europe), bios_CD_J.bin (Japan), the disc's region
 * choosing.
 *
 * --seed N fills the 68000's and the Z80's RAM at power-on from N, as a
 * real console's come up holding whatever they hold; without it (or with
 * 0) they come up zeroed, as the core has them. Either way every start
 * of one ROM with one seed is the same.
 *
 * Reads one request per line on stdin and writes one reply per line on
 * stdout, both s-expressions, as hull-apple2 does. Numbers are decimal,
 * byte blocks one hex string, memory in the machine's own byte order
 * (big-endian, CRAM as the 68000 writes it, BBB0GGG0RRR0). First:
 *
 *   (ready (version "...") (model "genesis"|"mega-cd") (region R) (pal 0|1)
 *          (width W) (height H) (rom (size N) (name "...")))
 *
 * a disc's (disc (tracks N) (name "...")) in place of (rom ...), N the
 * tracks the image holds;
 *
 * W and H the picture's at power-on, the VDP's mode 4, until a program
 * sets its own mode;
 *
 * or (error "why") and exit status 1, then requests:
 *
 *   (frame) (frames N)       run one frame, or N, the whole machine;
 *                            (ok CYCLES), the 68000's clocks from power-on;
 *                            a frame stopped in by (until) is finished, as
 *                            the first
 *   (step) (step N)          run the 68000 alone for N instructions (1),
 *                            against the bus as it stands, the VDP and the
 *                            Z80 waiting; answers as (cpu) does. Stopped
 *                            inside a frame by (until), it runs on inside
 *                            it, the whole machine with it; (limit N)
 *                            after 600 frames that ran none of them
 *   (until PC [MAX])         run the whole machine until the 68000 is about
 *   (until (PC ...) [MAX])   to execute an instruction at PC (or at one
 *                            of them), stopped there inside the frame, where
 *                            (cpu), (cpu set), (memory) and (poke) act and
 *                            (frames) or (until) carry on: (reached
 *                            CYCLES), the list form (reached PC CYCLES); or
 *                            after MAX frames (600) have ended, (limit
 *                            MAX). (save) and (load) wait for the frame's
 *                            end, which no state holds
 *   (pad PORT BUTTON ...)    PORT 1 or 2 holds those buttons, of up down
 *                            left right a b c start x y z mode; none lets
 *                            go. (pad PORT N) holds N's bits, up 1 down 2
 *                            left 4 right 8 b 16 c 32 a 64 start 128 z 256
 *                            y 512 x 1024 mode 2048
 *   (cpu)                    (cpu (d0 N) ... (d7 N) (a0 N) ... (a7 N) (pc N)
 *                            (sr N) (usp N) (ssp N) (stopped 0|1)
 *                            (cycles N) (last N)), cycles the 68000's
 *                            clocks from power-on and last the clocks the
 *                            last (step)'s last instruction took (0 when
 *                            no step has run)
 *   (cpu set (REG N) ...)    REG of d0-d7 a0-a7 pc sr usp ssp
 *   (cpu sub)                a Mega CD's second 68000, its registers as
 *                            (cpu)'s, read only, with no clocks
 *   (memory SPACE ADDR LEN)  SPACE rom, ram, vram, cram, vsram or z80, and a
 *                            Mega CD's prg (its 512K PRG-RAM), wram (its
 *                            word RAM as 2M mode lays it out) and bram (its
 *                            8K backup RAM); ram's ADDR is its offset or its
 *                            68000 address, from $E00000 (mirrored) or
 *                            $FF0000. (memory ADDR LEN) is ram's
 *   (poke SPACE ADDR "HEX")  written into rom, ram or z80; the VDP's
 *   (poke ADDR "HEX")        memories are written through the VDP's ports,
 *                            whose caches a poke would leave stale
 *   (log on) (log off)       record every write the 68000 makes, and every
 *                            write to the VDP's memories with the address it
 *                            lands at
 *   (log on regs)            and the 68000's registers as each instruction
 *                            began
 *   (marks on) (marks off)   keep, afresh, or stop keeping a mark for each
 *                            byte of the cartridge's ROM: whether the
 *                            68000 has taken it as part of an instruction,
 *                            and the PC of the instruction that last read
 *                            it -- the 68000's reads, PC-relative ones
 *                            included, and the VDP's DMA from the ROM, filed
 *                            under the instruction that started it
 *   (marks)                  (marks (size N) (executed (START LEN) ...)
 *                            (read (START LEN PC) ...) (dma (START LEN PC)
 *                            ...)): runs of the ROM's bytes alike, by
 *                            their offsets in it; a byte is in read or dma
 *                            as its last read was the 68000's or a DMA's
 *   (drain)                  (writes (dropped N) ENTRY ...), oldest first,
 *                            the log emptied; an ENTRY is (w PC ADDR VALUE
 *                            SIZE CYCLE) for the 68000's, SIZE in bytes, or
 *                            (vram|cram|vsram PC ADDR VALUE CYCLE) for the
 *                            VDP's; PC and CYCLE the instruction's start,
 *                            CYCLE in 68000 clocks from power-on. Under (log
 *                            on regs) a 68000 entry ends with D0-D7 A0-A7 SR
 *   (save) (load "HEX")      the whole machine, its clock count with it
 *   (screenshot "PATH")      the picture the last frame drew, a PPM, at the
 *                            size the VDP's mode gave it
 *   (version) (quit)
 *
 * A reply is (ok ...), the block named as the request was, or (error
 * "why"). End of input ends it as (quit) does. A write the 68000 makes
 * while taking an exception is filed under the instruction it interrupted.
 *
 * What it does is said on stderr, `hull-genesis: LEVEL: TEXT`; built with
 * -DHULL_NO_LOG it says nothing there.
 *
 *   hull-genesis --window [--frames N] [--screenshot PATH] [--view SOCKET]
 *                [--sound SOCKET] [--control SOCKET] [--resume STATE]
 *                [--region R] [--seed N] ROM
 *
 * plays it instead, on an SDL window at the console's frame rate, its
 * sound on the default device where one opens. The keyboard is pad 1:
 * the arrows, Z X C for A B C, Enter Start, A S D for X Y Z, Shift Mode.
 * --frames ends it after N frames and --screenshot writes the last as a
 * PPM, for a test under SDL's dummy video. --view SOCKET serves the
 * picture as hull-nes's does (play/serve.h): the line "hull-genesis view
 * 1 320 240 rgb", then 320 x 240 frames, the VDP's picture centred in
 * them whatever its mode. Each byte a viewer writes is half of pad 1 as
 * it holds it: one under $80 its up, down, left, right, B, C and A (bits
 * 1 to 64), one from $80 its Start, Z, Y, X and Mode (bits 1 to 16); its
 * buttons are let go when it goes. --sound SOCKET serves the sound,
 * "hull-genesis sound 2 44100 2 s16le" and then each frame's samples as a
 * block after its number (play/serve.h), the pictures numbered the same.
 * It serves a stepped machine's too, without --window: a block as each
 * frame ends, however the requests ran it, numbered from 1; a listener
 * that does not keep up misses blocks, and the stepping never waits.
 * A cartridge
 * with save RAM keeps it beside the ROM, GAME.srm for GAME.md, and a
 * Mega CD its backup RAM beside the disc, GAME.brm for GAME.cue (formatted
 * empty where there is none yet): read as it starts, written when it has
 * changed every 300 frames (five seconds) and as it ends, a TERM -- `hull
 * stop` -- ending it so. Requests on stdin read and write none, so each
 * start of a test is the same.
 *
 * --control SOCKET takes, from whoever connects, one request a connection,
 * between frames: (save-to "PATH") writes the whole machine's state to
 * PATH, as (save) gives it, and (load-from "PATH") takes one back;
 * (ok) or (error "why"). It is how `hull snapshot` and `hull stop --save`
 * reach a played machine. --resume STATE starts from a state so written,
 * and removes the file once it is loaded: `hull stop --save`'s hull-saved.
 *
 * A separate program, because it links Genesis Plus GX, whose licence is
 * its own: hull itself never does.
 */
#define _GNU_SOURCE
#include "shared.h"
#include "debug/cpuhook.h"
#include "m68k.h"
#include "md_ntsc.h"
#include "sms_ntsc.h"

#include <SDL.h>

#include "../play/serve.h"
#include "../play/until.h"

#include <ctype.h>
#include <stdarg.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

#ifndef HULL_VERSION
#define HULL_VERSION "unknown"
#endif

#ifdef HULL_NO_LOG
#define SAY(level, ...) ((void)0)
#else
#define SAY(level, ...) say(level, __VA_ARGS__)
static void say(const char *level, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void say(const char *level, const char *format, ...)
{
	va_list ap;

	fprintf(stderr, "hull-genesis: %s: ", level);
	va_start(ap, format);
	vfprintf(stderr, format, ap);
	va_end(ap);
	fputc('\n', stderr);
}
#endif

/* What the SDL port's frontend files ask of main (genesis/main.h), and
 * what the core asks of any frontend: no NTSC filter, and no Mega CD
 * RAM cartridge, this being a cartridge's machine. */
int         debug_on;
int         log_error;
md_ntsc_t  *md_ntsc;
sms_ntsc_t *sms_ntsc;
uint8_t     cart_size;

/* The Mega CD's BIOS for each region, genesis/osd.h's CD_BIOS_*. */
char hull_cd_bios[3][4200];

/* The 68000 runs on the master clock, seven to its own. */
#define MASTER_PER_CPU 7u

static uint16_t pad_held[2];
static uint64_t frames_master;   /* master clocks of the frames finished */
static unsigned last_took;       /* the last step's last instruction, CPU clocks */
static uint16_t *screen;

int sdl_input_update(void)
{
	input.pad[0] = pad_held[0];
	input.pad[4] = pad_held[1];
	return 1;
}

static uint64_t master_now(void)
{
	return frames_master + (uint64_t)(int64_t)m68k.cycles;
}

/* --- the write log ------------------------------------------------------ */

typedef struct entry {
	char     kind;      /* w, v (vram), c (cram), s (vsram) */
	uint8_t  size;
	uint32_t pc;
	uint32_t address;
	uint32_t value;
	uint64_t cycle;     /* master clocks */
	uint32_t regs[17];  /* d0-d7 a0-a7 sr, under (log on regs) */
} entry;

#define LOG_CAPACITY (1u << 18)

static entry   *log_entries;
static int      logging;    /* (log on): the hook is set for stops too, so it asks */
static size_t   log_count;
static uint64_t log_dropped;
static int      log_regs;
static uint32_t at_pc;
static uint64_t at_cycle;
static uint32_t at_regs[17];

static void record(char kind, int width, unsigned address, unsigned value)
{
	entry *e;

	if (!logging)
		return;
	if (log_count == LOG_CAPACITY) {
		log_dropped++;
		return;
	}
	e = &log_entries[log_count++];
	e->kind    = kind;
	e->size    = (uint8_t)width;
	e->pc      = at_pc;
	e->address = address;
	e->value   = value;
	e->cycle   = at_cycle;
	if (log_regs && kind == 'w')
		memcpy(e->regs, at_regs, sizeof e->regs);
}

/* --- the marks ----------------------------------------------------------- */

/* (marks on): a word for each byte of the cartridge's ROM, by its offset
 * in the ROM -- MARK_EXECUTED once the 68000 has taken it as part of an
 * instruction, MARK_READ or MARK_DMA as the last read of it was the
 * 68000's own or the VDP's DMA, and the PC of the instruction that made
 * that read (the one that started the DMA) beside them. The PC-relative
 * reads come from the core's m68kcpu.h copy (the Makefile's GENPLUS_GEN),
 * the other reads and the instructions from the hook. */
#define MARK_EXECUTED 0x80000000u
#define MARK_READ     0x40000000u
#define MARK_DMA      0x20000000u
#define MARK_PC       0x00FFFFFFu

unsigned char   hull_genesis_marking;   /* read by the core's copy, before each call */
static uint32_t *marks;
static uint32_t  marks_size;
static int       dma_watched;           /* a write to the VDP's ports: was it a DMA's start? */
static uint32_t  dma_watch_end;
static uint32_t  dma_watch_pc;
static uint8_t   dma_watch_reg[5];      /* reg[19] to reg[23], its length and source */
static int       code_open;             /* an instruction begun, its words not yet marked */
static uint32_t  code_from;             /* its PC */
static int       code_cycles;           /* the 68000's clock as it began */

/* The ROM's offset where ADDRESS reads the cartridge's ROM, as the
 * 68000's map has it now (a mapper's banks included); 0 where it does
 * not. A read through a handler reads no ROM by the map's base. */
static int rom_offset(unsigned address, int handled, uint32_t *offset)
{
	const cpu_memory_map *map = &m68k.memory_map[(address >> 16) & 0xFFu];

	if (handled || map->base < cart.rom || map->base >= cart.rom + marks_size)
		return 0;
	*offset = (uint32_t)(map->base - cart.rom) + (address & 0xFFFFu);
	return *offset < marks_size;
}

/* An instruction's words are those it took from its PC on, so they end
 * where Musashi's prefetch stands once it has run -- after a jump too,
 * which moves the PC and not the prefetch. Ten bytes at most; anything
 * else (a state loaded between) is not an instruction's. */
static void code_close(void)
{
	uint32_t to = m68k.pref_addr & 0xFFFFFFu, offset;

	code_open = 0;
	if (to <= code_from || to - code_from > 10)
		return;
	for (uint32_t a = code_from; a < to; a++)
		if (rom_offset(a, 0, &offset))
			marks[offset] |= MARK_EXECUTED;
}

/* At each instruction's start: the one before it marked, this one held
 * open. Before the stop's swap, so one stopped at is left open. */
static void code_begin(unsigned address)
{
	if (code_open)
		code_close();
	code_open   = 1;
	code_from   = address & 0xFFFFFFu;
	code_cycles = (int)m68k.cycles;
}

/* For (marks) and (marks off): the instruction held open has run once
 * the clock has moved -- not where a stop holds it unrun. */
static void code_settle(void)
{
	if (code_open && (int)m68k.cycles != code_cycles)
		code_close();
}

static void mark_read_as(unsigned address, int width, int handled, uint32_t kind, uint32_t pc)
{
	uint32_t offset;

	for (int i = 0; i < width; i++)
		if (rom_offset(address + (unsigned)i, handled, &offset))
			marks[offset] = (marks[offset] & MARK_EXECUTED) | kind | (pc & MARK_PC);
}

void hull_genesis_mark_read(unsigned int address, int width)
{
	mark_read_as(address, width, 0, MARK_READ, at_pc);
}

/* After a write to the VDP's ports: a DMA from the 68000's bus started by
 * it has moved the core's DMA end and left a DMA of that kind. Its source
 * and length are the registers as they stood before the write, the
 * source counting up within its 128K. */
static void dma_check(void)
{
	uint32_t length, source;

	dma_watched = 0;
	if (dma_endCycles == dma_watch_end || dma_type >= 2)
		return;
	length = ((uint32_t)dma_watch_reg[1] << 8) | dma_watch_reg[0];
	if (length == 0)
		length = 0x10000u;
	source = ((uint32_t)(dma_watch_reg[4] & 0x7Fu) << 17) | ((uint32_t)dma_watch_reg[3] << 9) |
	         ((uint32_t)dma_watch_reg[2] << 1);
	for (uint32_t i = 0; i < length; i++)
		mark_read_as((source & 0xFE0000u) | ((source + 2u * i) & 0x1FFFFu), 2,
		             m68k.memory_map[(source >> 16) & 0xFFu].read16 != NULL, MARK_DMA, dma_watch_pc);
}

static void dma_watch(unsigned address)
{
	if ((address & 0xE00000u) != 0xC00000u)
		return;
	dma_watched   = 1;
	dma_watch_end = dma_endCycles;
	dma_watch_pc  = at_pc;
	memcpy(dma_watch_reg, &reg[19], sizeof dma_watch_reg);
}

static void stop_here(unsigned address);

static void hook(hook_type_t type, int width, unsigned int address, unsigned int value)
{
	if (dma_watched)
		dma_check();
	switch (type) {
	case HOOK_M68K_E:
		if (hull_genesis_marking)
			code_begin(address);
		stop_here(address);
		at_pc = address;
		if (!logging)
			break;
		at_cycle = master_now();
		if (log_regs) {
			for (int i = 0; i < 16; i++)
				at_regs[i] = m68k_get_reg((m68k_register_t)(M68K_REG_D0 + i));
			at_regs[16] = m68k_get_reg(M68K_REG_SR);
		}
		break;
	case HOOK_M68K_R:
		if (hull_genesis_marking) {
			const cpu_memory_map *map = &m68k.memory_map[(address >> 16) & 0xFFu];

			mark_read_as(address & 0xFFFFFFu, width, (width == 1 ? map->read8 != NULL : map->read16 != NULL),
			             MARK_READ, at_pc);
		}
		break;
	case HOOK_M68K_W:
		if (hull_genesis_marking)
			dma_watch(address & 0xFFFFFFu);
		record('w', width, address & 0xFFFFFFu, value);
		break;
	case HOOK_VRAM_W:
		record('v', width, address, value);
		break;
	case HOOK_CRAM_W:
		/* Told packed, BBBGGGRRR: logged as the 68000 wrote it. */
		record('c', width, address,
		       ((value & 0x1C0u) << 3) | ((value & 0x038u) << 2) | ((value & 0x007u) << 1));
		break;
	case HOOK_VSRAM_W:
		record('s', width, address, value);
		break;
	default:
		break;
	}
}

/* --- the protocol's pieces ---------------------------------------------- */

static void put_text(const char *text)
{
	putchar('"');
	for (; *text; text++) {
		if (*text == '"' || *text == '\\')
			putchar('\\');
		putchar(*text);
	}
	putchar('"');
}

static void reply_error(const char *why)
{
	printf("(error ");
	put_text(why);
	printf(")\n");
}

static void put_hex(const uint8_t *bytes, size_t length)
{
	static const char digits[] = "0123456789abcdef";

	putchar('"');
	for (size_t i = 0; i < length; i++) {
		putchar(digits[bytes[i] >> 4]);
		putchar(digits[bytes[i] & 15]);
	}
	putchar('"');
}

static int unhex(const char *text, uint8_t **out, size_t *length)
{
	size_t   n = strlen(text);
	uint8_t *bytes;

	if (n % 2)
		return -1;
	if ((bytes = malloc(n / 2 + 1)) == NULL)
		return -1;
	for (size_t i = 0; i < n / 2; i++) {
		char pair[3] = { text[2 * i], text[2 * i + 1], 0 };

		if (!isxdigit((unsigned char)pair[0]) || !isxdigit((unsigned char)pair[1])) {
			free(bytes);
			return -1;
		}
		bytes[i] = (uint8_t)strtoul(pair, NULL, 16);
	}
	*out    = bytes;
	*length = n / 2;
	return 0;
}

/* A request as tokens: "(" and ")" as themselves, a string with its
 * quotes taken off (only hex and paths are sent, so nothing in one is
 * escaped), everything else a word; each copied, NUL-ended, into the
 * request's own buffer. */

typedef struct request {
	int    count;
	char **token;
	char  *quoted;
	char  *text;
} request;

static int tokens(const char *line, request *r)
{
	const char *p = line;
	char       *out;
	int         depth = 0;

	memset(r, 0, sizeof *r);
	/* Each token at most its own length and a NUL; a bracket is two. */
	r->text   = out = malloc(2u * strlen(line) + 2u);
	r->token  = calloc(strlen(line) + 1u, sizeof *r->token);
	r->quoted = calloc(strlen(line) + 1u, 1u);
	if (r->text == NULL || r->token == NULL || r->quoted == NULL)
		return -1;
	while (*p) {
		const char *start;
		size_t      length;

		if (isspace((unsigned char)*p)) {
			p++;
			continue;
		}
		if (*p == '(' || *p == ')') {
			depth += *p == '(' ? 1 : -1;
			if (depth < 0)
				return -1;
			start = p++, length = 1;
		} else if (*p == '"') {
			start = ++p;
			while (*p && *p != '"')
				p++;
			if (*p != '"')
				return -1;
			length = (size_t)(p++ - start);
			r->quoted[r->count] = 1;
		} else {
			start = p;
			while (*p && !isspace((unsigned char)*p) && *p != '(' && *p != ')' && *p != '"')
				p++;
			length = (size_t)(p - start);
		}
		memcpy(out, start, length);
		out[length] = 0;
		r->token[r->count++] = out;
		out += length + 1u;
	}
	if (depth != 0 || r->count < 3 || strcmp(r->token[0], "(") != 0 || r->quoted[0] ||
	    strcmp(r->token[r->count - 1], ")") != 0)
		return -1;
	return 0;
}

static void release(request *r)
{
	free(r->text);
	free(r->token);
	free(r->quoted);
	memset(r, 0, sizeof *r);
}

static int number(const char *text, unsigned long long *out)
{
	char *end;

	if (text == NULL || !isdigit((unsigned char)*text))
		return -1;
	errno = 0;
	*out = strtoull(text, &end, 10);
	return *end || errno ? -1 : 0;
}

/* --- the machine -------------------------------------------------------- */

static const char *region_name(void)
{
	switch (region_code) {
	case REGION_USA:
		return "usa";
	case REGION_EUROPE:
		return "europe";
	case REGION_JAPAN_NTSC:
	case REGION_JAPAN_PAL:
		return "japan";
	default:
		return "unknown";
	}
}

/* The disc's own tracks: those with a file behind them. Genesis Plus GX
 * fills out the TOC of a disc with no audio tracks with silent ones, as
 * some games will not start without them, and those are not counted. */
static int disc_tracks(void)
{
	int n = 0;

	for (int i = 0; i < cdd.toc.last; i++)
		n += cdd.toc.tracks[i].fd != NULL;
	return n;
}

/* --sound without --window: a stepped machine's sound, a block as each
 * frame ends, numbered from the first run. */
static play_sound stepped_sound;

static void run_frame(void)
{
	static int16_t  samples[2 * 4096];
	static uint64_t stepped;
	int             n;

	system_frame_gen(0);
	frames_master += mcycles_vdp;
	n = audio_update(samples);
	stepped++;
	if (n > 0)
		play_sound_frame(&stepped_sound, samples, (size_t)n * 2u, stepped);
}

/* --- stopping inside a frame: (until) ------------------------------------ */

/* As hull-32x's (sega32x/main.c): the frames run in a context of their
 * own, on a stack of their own, so the 68000's execution hook can stop
 * the machine between two instructions anywhere in a frame and the next
 * request that runs it carry on from there. Where a frame stands is in
 * Genesis Plus GX's frame function's locals, which no state holds, so a
 * frame stopped in is finished before (save) or (load). --window runs as
 * it did. (step) from a frame's end runs the instruction outside any
 * frame, as it always has, respec's traces being made so; from a stop it
 * goes on inside the frame. */
#define FRAMES_STACK (8u << 20)

static ucontext_t requests_context, frames_context;
static void      *frames_stack;
static int        in_frame;        /* stopped inside one */
static int        frame_ended;
static uint64_t   fired;           /* the hook's calls, one before each instruction */
static uint64_t   stop_at;         /* (step) from a stop: the call to stop at; 0 none */
static uint64_t   fired_master;    /* the master clock at the last call */
static until_list until;
static unsigned   reached;

/* The hook is set while something needs it: the log, or a stop. */
static void hook_needed(void)
{
	set_cpu_hook(logging || hull_genesis_marking || stop_at != 0 || until.count > 0 ? hook : NULL);
}

static void stop_here(unsigned address)
{
	unsigned pc = address & 0xFFFFFFu;
	uint64_t now = master_now();
	int      stop = 0;

	fired++;
	if (stop_at != 0 && fired == stop_at) {
		stop      = 1;
		last_took = (unsigned)((now - fired_master) / MASTER_PER_CPU);
	}
	fired_master = now;
	if (!stop && until_has(&until, pc)) {
		stop    = 1;
		reached = pc;
	}
	if (!stop || frames_stack == NULL)
		return;
	frame_ended = 0;
	swapcontext(&frames_context, &requests_context);
}

static void frames_loop(void)
{
	for (;;) {
		run_frame();
		frame_ended = 1;
		swapcontext(&frames_context, &requests_context);
	}
}

/* The machine run until the frame under way ends, 1, or a stop is met
 * inside it, 0; -1 where the frames' stack cannot be had. */
static int run_on(void)
{
	if (frames_stack == NULL) {
		void *stack = mmap(NULL, FRAMES_STACK, PROT_READ | PROT_WRITE,
		                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);

		if (stack == MAP_FAILED) {
			SAY("error", "no stack of %u bytes for the frames: %s", FRAMES_STACK, strerror(errno));
			return -1;
		}
		getcontext(&frames_context);
		frames_context.uc_stack.ss_sp   = stack;
		frames_context.uc_stack.ss_size = FRAMES_STACK;
		frames_context.uc_link          = NULL;
		makecontext(&frames_context, frames_loop, 0);
		frames_stack = stack;
	}
	hook_needed();
	frame_ended = 0;
	swapcontext(&requests_context, &frames_context);
	in_frame = !frame_ended;
	return frame_ended;
}

/* N frames; a frame stopped in is finished, as the first. 0, or -1. */
static int run_frames(unsigned long long n)
{
	stop_at     = 0;
	until.count = 0;
	for (unsigned long long i = 0; i < n; i++)
		if (run_on() < 0)
			return -1;
	return 0;
}

static const char *const reg_names[] = { "d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7",
                                         "a0", "a1", "a2", "a3", "a4", "a5", "a6", "a7" };

static void put_cpu(void)
{
	printf("(cpu");
	for (int i = 0; i < 16; i++)
		printf(" (%s %u)", reg_names[i], m68k_get_reg((m68k_register_t)(M68K_REG_D0 + i)));
	printf(" (pc %u) (sr %u) (usp %u) (ssp %u) (stopped %d) (cycles %llu) (last %u))\n",
	       m68k_get_reg(M68K_REG_PC), m68k_get_reg(M68K_REG_SR), m68k_get_reg(M68K_REG_USP),
	       m68k_get_reg(M68K_REG_ISP), m68k.stopped ? 1 : 0,
	       (unsigned long long)(master_now() / MASTER_PER_CPU), last_took);
}

/* A Mega CD's second 68000: its registers, as Musashi's second core has
 * them; its clock is the CD's, not counted here. */
static void put_sub_cpu(void)
{
	printf("(cpu");
	for (int i = 0; i < 16; i++)
		printf(" (%s %u)", reg_names[i], s68k_get_reg((m68k_register_t)(M68K_REG_D0 + i)));
	printf(" (pc %u) (sr %u) (usp %u) (ssp %u) (stopped %d))\n", s68k_get_reg(M68K_REG_PC),
	       s68k_get_reg(M68K_REG_SR), s68k_get_reg(M68K_REG_USP), s68k_get_reg(M68K_REG_ISP),
	       s68k.stopped ? 1 : 0);
}

static int reg_named(const char *name, m68k_register_t *out)
{
	for (int i = 0; i < 16; i++)
		if (strcmp(name, reg_names[i]) == 0) {
			*out = (m68k_register_t)(M68K_REG_D0 + i);
			return 0;
		}
	if (strcmp(name, "pc") == 0)
		*out = M68K_REG_PC;
	else if (strcmp(name, "sr") == 0)
		*out = M68K_REG_SR;
	else if (strcmp(name, "usp") == 0)
		*out = M68K_REG_USP;
	else if (strcmp(name, "ssp") == 0)
		*out = M68K_REG_ISP;
	else
		return -1;
	return 0;
}

/* A space's bytes as the machine has them, `address` its own; NULL where
 * the range is not in it. `swapped` where the core keeps it a 16-bit
 * word at a time in the host's order, so that byte A is at A ^ 1. */
static uint8_t *space(const char *name, unsigned long long *address, unsigned long long length,
                      int *swapped, const char **why)
{
	uint8_t           *base;
	unsigned long long size;

	*swapped = 0;
	if (strcmp(name, "ram") == 0) {
		if (*address >= 0xE00000u && *address <= 0xFFFFFFu)
			*address &= 0xFFFFu;
		base = work_ram, size = sizeof work_ram, *swapped = 1;
	} else if (strcmp(name, "rom") == 0) {
		base = cart.rom, size = cart.romsize, *swapped = 1;
	} else if (strcmp(name, "vram") == 0) {
		base = vram, size = 0x10000u, *swapped = 1;
	} else if (strcmp(name, "cram") == 0) {
		base = cram, size = 0x80u;
	} else if (strcmp(name, "vsram") == 0) {
		base = vsram, size = 0x50u;
	} else if (strcmp(name, "z80") == 0) {
		base = zram, size = sizeof zram;
	} else if (strcmp(name, "prg") == 0 || strcmp(name, "wram") == 0 || strcmp(name, "bram") == 0) {
		if (system_hw != SYSTEM_MCD) {
			*why = "prg, wram and bram are a Mega CD's, and this machine has none";
			return NULL;
		}
		if (strcmp(name, "prg") == 0)
			base = scd.prg_ram, size = sizeof scd.prg_ram, *swapped = 1;
		else if (strcmp(name, "wram") == 0)
			base = scd.word_ram_2M, size = sizeof scd.word_ram_2M, *swapped = 1;
		else
			base = scd.bram, size = sizeof scd.bram;
	} else {
		*why = "the spaces are rom, ram, vram, cram, vsram and z80, and a Mega CD's prg, wram and bram";
		return NULL;
	}
	if (*address > size || length > size - *address) {
		*why = "that range is past the space's end";
		return NULL;
	}
	return base;
}

static int read_space(const char *name, unsigned long long address, unsigned long long length)
{
	const char *why = NULL;
	int         swapped;
	uint8_t    *base = space(name, &address, length, &swapped, &why);
	uint8_t    *out;

	if (base == NULL) {
		reply_error(why);
		return 0;
	}
	if ((out = malloc(length + 1u)) == NULL) {
		reply_error("out of memory");
		return 0;
	}
	for (unsigned long long i = 0; i < length; i++) {
		unsigned long long a = address + i;

		if (strcmp(name, "cram") == 0) {
			/* The core packs a colour into 9 bits, BBBGGGRRR: given back
			 * as the 68000 wrote it, a big-endian word BBB0GGG0RRR0. */
			uint16_t packed = *(uint16_t *)&cram[a & 0x7Eu];
			uint16_t word = (uint16_t)(((packed & 0x1C0u) << 3) | ((packed & 0x038u) << 2) |
			                           ((packed & 0x007u) << 1));

			out[i] = (uint8_t)(a & 1u ? word : word >> 8);
		} else if (strcmp(name, "vsram") == 0) {
			uint16_t word = *(uint16_t *)&vsram[a & 0x7Eu];

			out[i] = (uint8_t)(a & 1u ? word : word >> 8);
		} else {
			out[i] = base[swapped ? a ^ 1u : a];
		}
	}
	printf("(memory ");
	put_hex(out, length);
	printf(")\n");
	free(out);
	return 0;
}

static int poke_space(const char *name, unsigned long long address, const char *hex)
{
	const char *why = NULL;
	uint8_t    *bytes;
	size_t      length;
	int         swapped;
	uint8_t    *base;

	if (strcmp(name, "ram") != 0 && strcmp(name, "rom") != 0 && strcmp(name, "z80") != 0) {
		reply_error("a poke goes into rom, ram or z80: the VDP's memories are written through "
		            "its ports, whose caches a poke would leave stale");
		return 0;
	}
	if (unhex(hex, &bytes, &length) != 0) {
		reply_error("the bytes are not hex");
		return 0;
	}
	if ((base = space(name, &address, length, &swapped, &why)) == NULL) {
		free(bytes);
		reply_error(why);
		return 0;
	}
	for (size_t i = 0; i < length; i++)
		base[swapped ? (address + i) ^ 1u : address + i] = bytes[i];
	free(bytes);
	printf("(ok %zu)\n", length);
	return 0;
}

static int screenshot(const char *path)
{
	FILE *f = fopen(path, "wb");
	int   w = bitmap.viewport.w, h = bitmap.viewport.h;

	if (f == NULL) {
		reply_error(strerror(errno));
		return 0;
	}
	fprintf(f, "P6\n%d %d\n255\n", w, h);
	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++) {
			uint16_t p = screen[(y + bitmap.viewport.y) * bitmap.width + x + bitmap.viewport.x];
			uint8_t  rgb[3] = { (uint8_t)(((p >> 11) & 31u) * 255u / 31u),
			                    (uint8_t)(((p >> 5) & 63u) * 255u / 63u),
			                    (uint8_t)((p & 31u) * 255u / 31u) };

			fwrite(rgb, 1, 3, f);
		}
	if (fclose(f) != 0) {
		reply_error(strerror(errno));
		return 0;
	}
	printf("(ok)\n");
	return 0;
}

static void drain(void)
{
	static const char *const vdp[] = { ['v'] = "vram", ['c'] = "cram", ['s'] = "vsram" };

	printf("(writes (dropped %llu)", (unsigned long long)log_dropped);
	for (size_t i = 0; i < log_count; i++) {
		const entry *e = &log_entries[i];

		if (e->kind == 'w') {
			printf(" (w %u %u %u %u %llu", e->pc, e->address, e->value, e->size,
			       (unsigned long long)(e->cycle / MASTER_PER_CPU));
			if (log_regs)
				for (int r = 0; r < 17; r++)
					printf(" %u", e->regs[r]);
			putchar(')');
		} else {
			printf(" (%s %u %u %u %llu)", vdp[(unsigned char)e->kind], e->pc, e->address, e->value,
			       (unsigned long long)(e->cycle / MASTER_PER_CPU));
		}
	}
	printf(")\n");
	log_count   = 0;
	log_dropped = 0;
}

/* (marks): (marks (size N) (executed (START LEN) ...) (read (START LEN PC)
 * ...) (dma (START LEN PC) ...)), each a run of the ROM's bytes alike, by
 * their offsets -- taken as instructions; or last read by the 68000, and
 * by which instruction; or last read by a DMA, and which instruction
 * started it. A byte never read is in neither of the last two. */
static void put_reads(uint32_t kind)
{
	for (uint32_t i = 0; i < marks_size;) {
		uint32_t j = i + 1, pc = marks[i] & MARK_PC;

		if ((marks[i] & (MARK_READ | MARK_DMA)) != kind) {
			i++;
			continue;
		}
		while (j < marks_size && (marks[j] & (MARK_READ | MARK_DMA)) == kind && (marks[j] & MARK_PC) == pc)
			j++;
		printf(" (%u %u %u)", i, j - i, pc);
		i = j;
	}
}

static void put_marks(void)
{
	if (dma_watched)
		dma_check();
	if (hull_genesis_marking)
		code_settle();
	printf("(marks (size %u) (executed", marks_size);
	for (uint32_t i = 0; i < marks_size;) {
		uint32_t j = i + 1;

		if (!(marks[i] & MARK_EXECUTED)) {
			i++;
			continue;
		}
		while (j < marks_size && (marks[j] & MARK_EXECUTED))
			j++;
		printf(" (%u %u)", i, j - i);
		i = j;
	}
	printf(") (read");
	put_reads(MARK_READ);
	printf(") (dma");
	put_reads(MARK_DMA);
	printf("))\n");
}

static void power_on_ram(unsigned long long seed)
{
	uint64_t x = seed;

	if (seed == 0)
		return;
	/* xorshift64: the same bytes for the same seed. */
	for (size_t i = 0; i < sizeof work_ram + sizeof zram; i++) {
		x ^= x << 13;
		x ^= x >> 7;
		x ^= x << 17;
		if (i < sizeof work_ram)
			work_ram[i] = (uint8_t)x;
		else
			zram[i - sizeof work_ram] = (uint8_t)x;
	}
}

/* A request answered: 1 to end. */
static int answer(request *r)
{
	const char *word = r->token[1];
	int         n    = r->count - 3;     /* arguments, between word and ")" */
	char      **arg  = r->token + 2;
	unsigned long long a = 0, b = 0;

	if (r->quoted[1]) {
		reply_error("a request is (WORD ...)");
		return 0;
	}
	if (strcmp(word, "quit") == 0) {
		printf("(ok)\n");
		return 1;
	}
	if (strcmp(word, "version") == 0) {
		printf("(version ");
		put_text("hull-genesis " HULL_VERSION " (Genesis Plus GX)");
		printf(")\n");
	} else if (strcmp(word, "frame") == 0 || strcmp(word, "frames") == 0) {
		a = 1;
		if (strcmp(word, "frames") == 0 && (n != 1 || number(arg[0], &a) != 0)) {
			reply_error("(frames N)");
			return 0;
		}
		if (run_frames(a) != 0) {
			reply_error("the frames cannot be run: no stack for them");
			return 0;
		}
		printf("(ok %llu)\n", (unsigned long long)(master_now() / MASTER_PER_CPU));
	} else if (strcmp(word, "step") == 0) {
		a = 1;
		if (n > 1 || (n == 1 && number(arg[0], &a) != 0)) {
			reply_error("(step) or (step N)");
			return 0;
		}
		if (in_frame) {
			/* From a stop, inside the frame: the instruction there is the
			 * first; 600 frames' ends running none of them is said. */
			unsigned long long ended = 0;
			int                got;

			stop_at     = fired + a;
			until.count = 0;
			while ((got = run_on()) == 1 && ++ended < 600)
				;
			stop_at = 0;
			hook_needed();
			if (got == 1) {
				SAY("warning", "(step %llu) ran 600 frames without the 68000 running them", a);
				printf("(limit %llu)\n", ended);
				return 0;
			}
		} else {
			for (unsigned long long i = 0; i < a; i++) {
				uint64_t before = master_now();

				m68k_run((unsigned)m68k.cycles + 1u);
				last_took = (unsigned)((master_now() - before) / MASTER_PER_CPU);
			}
		}
		put_cpu();
	} else if (strcmp(word, "until") == 0) {
		/* (until PC [MAX]) or (until (PC ...) [MAX]): run until the 68000
		 * is about to execute an instruction at one of them, stopped there
		 * inside the frame, or MAX frames (600) have ended. */
		unsigned long long max = 600, ended = 0;
		int                listed = n >= 1 && strcmp(arg[0], "(") == 0;
		int                i = listed ? 1 : 0;
		int                got;

		until.count = 0;
		while (i < n && strcmp(arg[i], ")") != 0 && (listed || i == 0)) {
			if (number(arg[i], &a) != 0 || a > 0xFFFFFFull) {
				until.count = 0;
				reply_error("(until PC [MAX]) or (until (PC ...) [MAX]), of the 68000's addresses");
				return 0;
			}
			if (until_add(&until, (uint32_t)a) != 0) {
				until.count = 0;
				reply_error("(until ...): no memory for its addresses");
				return 0;
			}
			i++;
		}
		if (listed && (i >= n || strcmp(arg[i], ")") != 0))
			until.count = 0;
		i += listed;
		if (until.count > 0 && i < n && (i != n - 1 || number(arg[i], &max) != 0 || max == 0))
			until.count = 0;
		if (until.count == 0) {
			reply_error("(until PC [MAX]) or (until (PC ...) [MAX]), MAX frames from 1");
			return 0;
		}
		stop_at = 0;
		while ((got = run_on()) == 1 && ++ended < max)
			;
		until.count = 0;
		hook_needed();
		if (got < 0) {
			reply_error("the frames cannot be stopped inside: no stack for them");
		} else if (got == 1) {
			SAY("debug", "no address reached in %llu frames", ended);
			printf("(limit %llu)\n", ended);
		} else {
			SAY("debug", "the 68000 reached %u after %llu frames' ends", reached, ended);
			if (listed)
				printf("(reached %u %llu)\n", reached, (unsigned long long)(master_now() / MASTER_PER_CPU));
			else
				printf("(reached %llu)\n", (unsigned long long)(master_now() / MASTER_PER_CPU));
		}
	} else if ((strcmp(word, "save") == 0 || strcmp(word, "load") == 0) && in_frame) {
		/* Where a frame stands is no state's: finished first. */
		reply_error("the machine is stopped inside a frame, which no state holds: (frames 1) ends it");
	} else if (strcmp(word, "cpu") == 0 && n == 0) {
		put_cpu();
	} else if (strcmp(word, "cpu") == 0 && n == 1 && strcmp(arg[0], "sub") == 0) {
		if (system_hw != SYSTEM_MCD) {
			reply_error("(cpu sub) is a Mega CD's second 68000, and this machine has none");
			return 0;
		}
		put_sub_cpu();
	} else if (strcmp(word, "cpu") == 0 && strcmp(arg[0], "set") == 0) {
		int i = 1;

		/* (cpu set (REG N) ...): every pair read before any is set. */
		m68k_register_t regs[32];
		unsigned        values[32];
		int             count = 0;

		while (i < n) {
			if (i + 3 >= n + 1 || strcmp(arg[i], "(") != 0 || count == 32 ||
			    reg_named(arg[i + 1], &regs[count]) != 0 || number(arg[i + 2], &a) != 0 ||
			    a > 0xFFFFFFFFull || strcmp(arg[i + 3], ")") != 0) {
				reply_error("(cpu set (REG N) ...), REG of d0-d7 a0-a7 pc sr usp ssp");
				return 0;
			}
			values[count++] = (unsigned)a;
			i += 4;
		}
		for (int k = 0; k < count; k++)
			m68k_set_reg(regs[k], values[k]);
		put_cpu();
	} else if (strcmp(word, "pad") == 0) {
		uint16_t held = 0;

		if (n < 1 || number(arg[0], &a) != 0 || a < 1 || a > 2) {
			reply_error("(pad PORT BUTTON ...), PORT 1 or 2");
			return 0;
		}
		if (n == 2 && number(arg[1], &b) == 0) {
			held = (uint16_t)(b & 0xFFFu);
		} else {
			static const struct { const char *name; uint16_t bit; } buttons[] = {
				{ "up", INPUT_UP }, { "down", INPUT_DOWN }, { "left", INPUT_LEFT },
				{ "right", INPUT_RIGHT }, { "a", INPUT_A }, { "b", INPUT_B }, { "c", INPUT_C },
				{ "start", INPUT_START }, { "x", INPUT_X }, { "y", INPUT_Y }, { "z", INPUT_Z },
				{ "mode", INPUT_MODE },
			};

			for (int i = 1; i < n; i++) {
				size_t k = 0;

				while (k < sizeof buttons / sizeof buttons[0] && strcmp(arg[i], buttons[k].name) != 0)
					k++;
				if (k == sizeof buttons / sizeof buttons[0]) {
					reply_error("a button is up, down, left, right, a, b, c, start, x, y, z or mode");
					return 0;
				}
				held |= buttons[k].bit;
			}
		}
		pad_held[a - 1] = held;
		printf("(ok %u)\n", held);
	} else if (strcmp(word, "memory") == 0) {
		if (n == 2 && number(arg[0], &a) == 0 && number(arg[1], &b) == 0)
			return read_space("ram", a, b);
		if (n == 3 && number(arg[1], &a) == 0 && number(arg[2], &b) == 0)
			return read_space(arg[0], a, b);
		reply_error("(memory [SPACE] ADDR LEN)");
	} else if (strcmp(word, "poke") == 0) {
		if (n == 2 && number(arg[0], &a) == 0 && r->quoted[3])
			return poke_space("ram", a, arg[1]);
		if (n == 3 && number(arg[1], &a) == 0 && r->quoted[4])
			return poke_space(arg[0], a, arg[2]);
		reply_error("(poke [SPACE] ADDR \"HEX\")");
	} else if (strcmp(word, "log") == 0) {
		if (n >= 1 && strcmp(arg[0], "on") == 0 && (n == 1 || (n == 2 && strcmp(arg[1], "regs") == 0))) {
			log_regs = n == 2;
			if (log_entries == NULL && (log_entries = calloc(LOG_CAPACITY, sizeof *log_entries)) == NULL) {
				reply_error("out of memory for the log");
				return 0;
			}
			logging = 1;
			hook_needed();
			SAY("info", "logging writes%s, at most %u held", log_regs ? " and registers" : "",
			    LOG_CAPACITY);
		} else if (n == 1 && strcmp(arg[0], "off") == 0) {
			logging = 0;
			hook_needed();
		} else {
			reply_error("(log on), (log on regs) or (log off)");
			return 0;
		}
		printf("(ok)\n");
	} else if (strcmp(word, "marks") == 0) {
		if (n == 1 && strcmp(arg[0], "on") == 0) {
			if (system_hw == SYSTEM_MCD) {
				reply_error("marks are kept for a cartridge's ROM, and a disc has none");
				return 0;
			}
			hull_genesis_marking = 0;
			free(marks);
			marks_size = cart.romsize;
			if ((marks = calloc(marks_size, sizeof *marks)) == NULL) {
				reply_error("out of memory for the marks");
				marks_size = 0;
				return 0;
			}
			dma_watched          = 0;
			code_open            = 0;
			hull_genesis_marking = 1;
			hook_needed();
			SAY("info", "marking the ROM's %u bytes: executed, and the last read's PC", marks_size);
		} else if (n == 1 && strcmp(arg[0], "off") == 0) {
			if (dma_watched)
				dma_check();
			if (hull_genesis_marking)
				code_settle();
			code_open            = 0;
			hull_genesis_marking = 0;
			hook_needed();
		} else if (n == 0 && marks != NULL) {
			put_marks();
			return 0;
		} else {
			reply_error(n == 0 ? "no marks: (marks on) first" : "(marks on), (marks off) or (marks)");
			return 0;
		}
		printf("(ok)\n");
	} else if (strcmp(word, "drain") == 0) {
		drain();
	} else if (strcmp(word, "save") == 0) {
		uint8_t *state = malloc(STATE_SIZE + 8u);
		int      size;

		if (state == NULL) {
			reply_error("out of memory");
			return 0;
		}
		for (int i = 0; i < 8; i++)
			state[i] = (uint8_t)(frames_master >> (8 * i));
		size = state_save(state + 8);
		printf("(state ");
		put_hex(state, (size_t)size + 8u);
		printf(")\n");
		free(state);
	} else if (strcmp(word, "load") == 0) {
		uint8_t *state;
		size_t   length;

		if (n != 1 || !r->quoted[2] || unhex(arg[0], &state, &length) != 0 || length < 9u ||
		    length > STATE_SIZE + 8u) {
			reply_error("(load \"HEX\"), a state (save) gave");
			return 0;
		}
		{
			/* The core reads a state's sections and not its length, so a
			 * short one is padded rather than read past. */
			uint8_t *padded = calloc(1, STATE_SIZE + 8u);

			if (padded == NULL) {
				free(state);
				reply_error("out of memory");
				return 0;
			}
			memcpy(padded, state, length);
			free(state);
			if (state_load(padded + 8) <= 0) {
				free(padded);
				reply_error("the core refused the state");
				return 0;
			}
			frames_master = 0;
			for (int i = 0; i < 8; i++)
				frames_master |= (uint64_t)padded[i] << (8 * i);
			free(padded);
		}
		printf("(ok)\n");
	} else if (strcmp(word, "screenshot") == 0) {
		if (n != 1 || !r->quoted[2]) {
			reply_error("(screenshot \"PATH\")");
			return 0;
		}
		return screenshot(arg[0]);
	} else {
		reply_error("not a request hull-genesis takes");
	}
	return 0;
}

/* --- the machine's state in a file: hull snapshot's ----------------------- */

/* Written whole by a rename, so a snapshot is never half one: 0, or -1
 * with `why`. */
static int write_state_file(const char *path, char *why, size_t cap)
{
	uint8_t *state;
	char     temporary[4400];
	FILE    *f;
	int      size, ok;

	if (strlen(path) > sizeof temporary - 5u) {
		snprintf(why, cap, "the state's path is too long");
		return -1;
	}
	if ((state = malloc(STATE_SIZE + 8u)) == NULL) {
		snprintf(why, cap, "out of memory");
		return -1;
	}
	for (int i = 0; i < 8; i++)
		state[i] = (uint8_t)(frames_master >> (8 * i));
	size = state_save(state + 8);
	snprintf(temporary, sizeof temporary, "%s.new", path);
	f  = fopen(temporary, "wb");
	ok = f != NULL && fwrite(state, 1, (size_t)size + 8u, f) == (size_t)size + 8u;
	if (f != NULL && fclose(f) != 0)
		ok = 0;
	if (ok && rename(temporary, path) != 0)
		ok = 0;
	free(state);
	if (!ok) {
		snprintf(why, cap, "%s cannot be written: %s", path, strerror(errno));
		remove(temporary);
		return -1;
	}
	SAY("info", "the machine's state written to %s, %d bytes", path, size + 8);
	return 0;
}

static int read_state_file(const char *path, char *why, size_t cap)
{
	uint8_t *state = calloc(1, STATE_SIZE + 8u);
	FILE    *f = fopen(path, "rb");
	size_t   got = 0;
	uint64_t count = 0;

	if (state == NULL || f == NULL) {
		snprintf(why, cap, "%s cannot be read: %s", path, state == NULL ? "out of memory" : strerror(errno));
		free(state);
		if (f != NULL)
			fclose(f);
		return -1;
	}
	got = fread(state, 1, STATE_SIZE + 8u, f);
	fclose(f);
	for (int i = 0; i < 8; i++)
		count |= (uint64_t)state[i] << (8 * i);
	/* The core reads a state's sections and not its length, so a short
	 * one is padded (calloc) rather than read past. */
	if (got < 9u || state_load(state + 8) <= 0) {
		snprintf(why, cap, "%s is not a state of this machine's: the core refused it", path);
		free(state);
		return -1;
	}
	free(state);
	frames_master = count;
	SAY("info", "the machine's state read from %s, %zu bytes", path, got);
	return 0;
}

/* --control's requests: (save-to "PATH") and (load-from "PATH"). */
static void control_answer(void *context, const char *line, char *reply, size_t cap)
{
	char        path[4200];
	char        why[4400];
	const char *open = strchr(line, '"'), *close = open != NULL ? strchr(open + 1, '"') : NULL;
	int         save = strncmp(line, "(save-to ", 9) == 0, load = strncmp(line, "(load-from ", 11) == 0;

	(void)context;
	if ((!save && !load) || close == NULL || (size_t)(close - open - 1) >= sizeof path) {
		snprintf(reply, cap, "(error \"the requests are (save-to \\\"PATH\\\") and (load-from \\\"PATH\\\")\")");
		return;
	}
	snprintf(path, sizeof path, "%.*s", (int)(close - open - 1), open + 1);
	if ((save ? write_state_file(path, why, sizeof why) : read_state_file(path, why, sizeof why)) == 0) {
		snprintf(reply, cap, "(ok)");
	} else {
		for (char *q = why; *q; q++)
			if (*q == '"' || *q == '\\')
				*q = '\'';
		snprintf(reply, cap, "(error \"%s\")", why);
		SAY("error", "%s", why);
	}
}

/* --- played on a window ------------------------------------------------ */

/* A cartridge's save RAM or a Mega CD's backup RAM, kept in a file
 * beside its image. */
typedef struct battery {
	char    *path;                /* NULL: nothing to keep */
	uint8_t *data;
	size_t   size;
	uint8_t  last[0x10000];
} battery;

/* A Mega CD's backup RAM, formatted and empty: its last 64 bytes, as
 * Genesis Plus GX's SDL port writes them for a RAM never used. */
static void format_backup_ram(void)
{
	static const uint8_t format[0x40] = {
		0x5f, 0x5f, 0x5f, 0x5f, 0x5f, 0x5f, 0x5f, 0x5f, 0x5f, 0x5f, 0x5f, 0x00, 0x00, 0x00, 0x00, 0x40,
		0x00, 0x7d, 0x00, 0x7d, 0x00, 0x7d, 0x00, 0x7d, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x53, 0x45, 0x47, 0x41, 0x5f, 0x43, 0x44, 0x5f, 0x52, 0x4f, 0x4d, 0x00, 0x01, 0x00, 0x00, 0x00,
		0x52, 0x41, 0x4d, 0x5f, 0x43, 0x41, 0x52, 0x54, 0x52, 0x49, 0x44, 0x47, 0x45, 0x5f, 0x5f, 0x5f,
	};

	memset(scd.bram, 0, sizeof scd.bram - sizeof format);
	memcpy(scd.bram + sizeof scd.bram - sizeof format, format, sizeof format);
}

static void battery_open(const char *rom, battery *b)
{
	size_t      n = strlen(rom);
	const char *slash = strrchr(rom, '/');
	const char *dot = strrchr(rom, '.');
	const char *ending = system_hw == SYSTEM_MCD ? ".brm" : ".srm";
	FILE       *f;

	b->path = NULL;
	if (system_hw == SYSTEM_MCD)
		b->data = scd.bram, b->size = sizeof scd.bram;
	else if (sram.on)
		b->data = sram.sram, b->size = sizeof sram.sram;
	else
		return;
	if (dot != NULL && (slash == NULL || dot > slash))
		n = (size_t)(dot - rom);
	if ((b->path = malloc(n + 5)) == NULL)
		return;
	memcpy(b->path, rom, n);
	memcpy(b->path + n, ending, 5);
	if ((f = fopen(b->path, "rb")) == NULL) {
		/* None yet: the cartridge's RAM as it powered on, a Mega CD's
		 * formatted and empty, as a new console's is. */
		if (system_hw == SYSTEM_MCD)
			format_backup_ram();
		SAY("info", "no save at %s yet: %s", b->path,
		    system_hw == SYSTEM_MCD ? "the backup RAM formatted and empty"
		                            : "the cartridge's RAM as it powered on");
	} else {
		size_t got = fread(b->data, 1, b->size, f);

		fclose(f);
		SAY("info", "%s read from %s, %zu bytes", system_hw == SYSTEM_MCD ? "backup RAM" : "save RAM",
		    b->path, got);
	}
	memcpy(b->last, b->data, b->size);
}

/* Written where it changed, by a rename: 0, or -1 said. */
static int battery_write(battery *b)
{
	char  temporary[4200];
	FILE *f;
	int   ok;

	if (b->path == NULL || memcmp(b->data, b->last, b->size) == 0)
		return 0;
	snprintf(temporary, sizeof temporary, "%s.new", b->path);
	f  = fopen(temporary, "wb");
	ok = f != NULL && fwrite(b->data, 1, b->size, f) == b->size;
	if (f != NULL && fclose(f) != 0)
		ok = 0;
	if (ok && rename(temporary, b->path) != 0)
		ok = 0;
	if (!ok) {
		SAY("error", "the save cannot be written to %s: %s; kept in memory, tried again",
		    b->path, strerror(errno));
		remove(temporary);
		return -1;
	}
	memcpy(b->last, b->data, b->size);
	return 0;
}

static volatile sig_atomic_t terminated;

static void on_term(int signum)
{
	(void)signum;
	terminated = 1;
}

#define VIEW_W 320
#define VIEW_H 240

static const char view_header[]  = "hull-genesis view 2 320 240 rgb\n";
static const char sound_header[] = "hull-genesis sound 2 44100 2 s16le\n";

/* Each viewer's pad 1, its two halves (genesis/main.c's head). */
static uint8_t viewers_low[PLAY_CLIENTS];
static uint8_t viewers_high[PLAY_CLIENTS];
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

/* Pad 1 for this frame, as the viewers have it. */
static uint16_t viewers_pad(void)
{
	static const uint16_t pairs[2] = { INPUT_UP | INPUT_DOWN, INPUT_LEFT | INPUT_RIGHT };
	uint16_t held = 0, tapped = viewers_tapped;

	for (int i = 0; i < PLAY_CLIENTS; i++)
		held |= (uint16_t)(viewers_low[i] | viewers_high[i] << 7);
	viewers_tapped = 0;
	return play_pad(held, tapped, pairs);
}

static void viewer_gone(void *context, int i)
{
	(void)context;
	viewers_low[i]  = 0;
	viewers_high[i] = 0;
}

/* The VDP's picture, at whatever size its mode gives it, centred in the
 * view's 320 x 240 on black. */
static void compose(uint32_t *out)
{
	int w = bitmap.viewport.w < VIEW_W ? bitmap.viewport.w : VIEW_W;
	int h = bitmap.viewport.h < VIEW_H ? bitmap.viewport.h : VIEW_H;
	int x0 = (VIEW_W - w) / 2, y0 = (VIEW_H - h) / 2;

	memset(out, 0, VIEW_W * VIEW_H * sizeof *out);
	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++) {
			uint16_t p = screen[(y + bitmap.viewport.y) * bitmap.width + x + bitmap.viewport.x];

			out[(y + y0) * VIEW_W + x + x0] = (uint32_t)(((p >> 11) & 31u) * 255u / 31u) << 16 |
			                                  (uint32_t)(((p >> 5) & 63u) * 255u / 63u) << 8 |
			                                  (uint32_t)((p & 31u) * 255u / 31u);
		}
}

static int play(const char *rom, long frames, const char *screenshot, const char *view,
                const char *sound, const char *control)
{
	static battery      save;
	static play_control controls;
	uint64_t            played = 0;
	static uint32_t   picture[VIEW_W * VIEW_H];
	static uint8_t    rgb[VIEW_W * VIEW_H * 3];
	static int16_t    samples[2 * 4096];
	static play_view  views;
	static play_sound sounds;
	SDL_Window       *window;
	SDL_Renderer     *renderer;
	SDL_Texture      *texture;
	SDL_AudioDeviceID speaker = 0;
	int               status = 0;
	long              count = 0;

	/* A socket that cannot be served costs the views, not the game. */
	play_sound_open(&sounds, "hull-genesis", sound, sound_header);
	play_view_open(&views, "hull-genesis", view, view_header, sizeof rgb);
	views.input = viewer_input;
	views.gone  = viewer_gone;
	battery_open(rom, &save);
	play_control_open(&controls, "hull-genesis", control);
	{
		struct sigaction term;

		memset(&term, 0, sizeof term);
		term.sa_handler = on_term;
		sigaction(SIGTERM, &term, NULL);
	}
	if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) {
		SAY("error", "no screen: %s", SDL_GetError());
		return 1;
	}
	window   = SDL_CreateWindow("hull-genesis", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
	                            VIEW_W * 3, VIEW_H * 3, SDL_WINDOW_RESIZABLE);
	renderer = window != NULL ? SDL_CreateRenderer(window, -1, 0) : NULL;
	texture  = renderer != NULL ? SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888,
	                                               SDL_TEXTUREACCESS_STREAMING, VIEW_W, VIEW_H) : NULL;
	if (texture == NULL) {
		SAY("error", "no window: %s", SDL_GetError());
		SDL_Quit();
		return 1;
	}
	SDL_RenderSetLogicalSize(renderer, VIEW_W, VIEW_H);
	/* Run unseen, as under a viewer, the window is SDL's dummy: nothing is
	 * drawn on it, which took half of each frame, and slept as a screen's
	 * refresh would, with the frame's keys already read. */
	const int seen = strcmp(SDL_GetCurrentVideoDriver(), "dummy") != 0;
	/* Sound where a device opens, the core's 44.1 kHz stereo mix queued a
	 * frame at a time; with none the game plays on silent. */
	if (SDL_InitSubSystem(SDL_INIT_AUDIO) == 0) {
		SDL_AudioSpec want, have;

		SDL_zero(want);
		want.freq     = 44100;
		want.format   = AUDIO_S16SYS;
		want.channels = 2;
		want.samples  = 1024;
		speaker = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
	}
	if (speaker)
		SDL_PauseAudioDevice(speaker, 0);
	else
		SAY("note", "no sound device, playing on silent: %s", SDL_GetError());
	{
		/* The console's own rate: NTSC's 59.92 or PAL's 49.70 a second. */
		const double period = vdp_pal ? 1.0 / 49.701459 : 1.0 / 59.922743;
		const double frequency = (double)SDL_GetPerformanceFrequency();
		double       next = (double)SDL_GetPerformanceCounter() / frequency;

		SAY("info", "playing at %.2f frames a second%s%s", 1.0 / period, view ? ", viewed" : "",
		    sound ? ", heard by listeners" : "");
		for (int running = 1; running && (frames <= 0 || count < frames); count++) {
			SDL_Event    event;
			const Uint8 *keys;
			uint16_t     held;
			int          n;
			double       now;

			while (SDL_PollEvent(&event))
				if (event.type == SDL_QUIT)
					running = 0;
			if (terminated) {
				SAY("info", "asked to end (TERM)");
				break;
			}
			if (count % 300 == 299)
				battery_write(&save);
			keys = SDL_GetKeyboardState(NULL);
			held = (uint16_t)((keys[SDL_SCANCODE_UP] ? INPUT_UP : 0) |
			                  (keys[SDL_SCANCODE_DOWN] ? INPUT_DOWN : 0) |
			                  (keys[SDL_SCANCODE_LEFT] ? INPUT_LEFT : 0) |
			                  (keys[SDL_SCANCODE_RIGHT] ? INPUT_RIGHT : 0) |
			                  (keys[SDL_SCANCODE_Z] ? INPUT_A : 0) | (keys[SDL_SCANCODE_X] ? INPUT_B : 0) |
			                  (keys[SDL_SCANCODE_C] ? INPUT_C : 0) |
			                  (keys[SDL_SCANCODE_RETURN] ? INPUT_START : 0) |
			                  (keys[SDL_SCANCODE_A] ? INPUT_X : 0) | (keys[SDL_SCANCODE_S] ? INPUT_Y : 0) |
			                  (keys[SDL_SCANCODE_D] ? INPUT_Z : 0) |
			                  (keys[SDL_SCANCODE_LSHIFT] || keys[SDL_SCANCODE_RSHIFT] ? INPUT_MODE : 0));
			pad_held[0] = (uint16_t)(held | viewers_pad());
			play_control_poll(&controls, control_answer, NULL);
			system_frame_gen(0);
			frames_master += mcycles_vdp;
			n = audio_update(samples);
			played++;      /* the streams' clock: a picture and its sound share it */
			compose(picture);
			if (views.listener >= 0) {
				for (size_t i = 0; i < VIEW_W * VIEW_H; i++) {
					rgb[3 * i]     = (uint8_t)(picture[i] >> 16);
					rgb[3 * i + 1] = (uint8_t)(picture[i] >> 8);
					rgb[3 * i + 2] = (uint8_t)picture[i];
				}
				play_view_frame(&views, rgb, played);
			}
			if (n > 0)
				play_sound_frame(&sounds, samples, (size_t)n * 2u, played);
			/* Behind by more than a fifth of a second: drop, not lag. */
			if (speaker && n > 0 && SDL_GetQueuedAudioSize(speaker) < 44100u * 4u / 5u)
				SDL_QueueAudio(speaker, samples, (Uint32)((size_t)n * 4u));
			if (seen) {
				SDL_UpdateTexture(texture, NULL, picture, VIEW_W * (int)sizeof picture[0]);
				SDL_RenderClear(renderer);
				SDL_RenderCopy(renderer, texture, NULL, NULL);
				SDL_RenderPresent(renderer);
			}
			next += period;
			now = (double)SDL_GetPerformanceCounter() / frequency;
			if (next > now)
				play_view_wait(&views, next - now);
			else if (now - next > 0.25)
				next = now;      /* fallen behind: the pacing starts again */
		}
	}
	SAY("info", "stopped after %ld frames", count);
	if (battery_write(&save) != 0)
		status = 1;
	play_view_close(&views);
	play_sound_close(&sounds);
	play_control_close(&controls);
	if (screenshot != NULL) {
		FILE *f = fopen(screenshot, "wb");

		if (f == NULL) {
			SAY("error", "%s cannot be written: %s", screenshot, strerror(errno));
			status = 1;
		} else {
			fprintf(f, "P6\n%d %d\n255\n", VIEW_W, VIEW_H);
			for (size_t i = 0; i < VIEW_W * VIEW_H; i++) {
				fputc((int)(picture[i] >> 16 & 0xff), f);
				fputc((int)(picture[i] >> 8 & 0xff), f);
				fputc((int)(picture[i] & 0xff), f);
			}
			if (fclose(f) != 0)
				status = 1;
		}
	}
	if (speaker)
		SDL_CloseAudioDevice(speaker);
	SDL_DestroyTexture(texture);
	SDL_DestroyRenderer(renderer);
	SDL_DestroyWindow(window);
	SDL_Quit();
	return status;
}

static int usage(void)
{
	fprintf(stderr, "usage: hull-genesis [--region auto|usa|europe|japan] [--seed N] [--bios DIR]\n"
	                "                    [--sound SOCKET] ROM\n"
	                "       hull-genesis --window [--frames N] [--screenshot PATH] [--view SOCKET]\n"
	                "                    [--sound SOCKET] [--control SOCKET] [--resume STATE]\n"
	                "                    [--region R] [--seed N] ROM\n"
	                "       hull-genesis --version\n");
	return 2;
}

int main(int argc, char **argv)
{
	const char        *rom = NULL;
	unsigned long long seed = 0;
	int                region = 0;
	char              *line = NULL;
	size_t             cap = 0;
	int                window = 0;
	unsigned long long frames = 0;
	const char        *screenshot = NULL, *view = NULL, *sound = NULL, *control = NULL, *resume = NULL;
	char               bios[4096] = "";

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--window") == 0) {
			window = 1;
		} else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
			if (number(argv[++i], &frames) != 0)
				return usage();
		} else if (strcmp(argv[i], "--screenshot") == 0 && i + 1 < argc) {
			screenshot = argv[++i];
		} else if (strcmp(argv[i], "--bios") == 0 && i + 1 < argc) {
			if (strlen(argv[++i]) >= sizeof bios)
				return usage();
			snprintf(bios, sizeof bios, "%s", argv[i]);
		} else if (strcmp(argv[i], "--view") == 0 && i + 1 < argc) {
			view = argv[++i];
		} else if (strcmp(argv[i], "--sound") == 0 && i + 1 < argc) {
			sound = argv[++i];
		} else if (strcmp(argv[i], "--control") == 0 && i + 1 < argc) {
			control = argv[++i];
		} else if (strcmp(argv[i], "--resume") == 0 && i + 1 < argc) {
			resume = argv[++i];
		} else if (strcmp(argv[i], "--version") == 0) {
			printf("hull-genesis %s (Genesis Plus GX)\n", HULL_VERSION);
			return 0;
		} else if (strcmp(argv[i], "--seed") == 0 && i + 1 < argc) {
			if (number(argv[++i], &seed) != 0)
				return usage();
		} else if (strcmp(argv[i], "--region") == 0 && i + 1 < argc) {
			const char *r = argv[++i];

			region = strcmp(r, "auto") == 0 ? 0 : strcmp(r, "usa") == 0 ? 1 :
			         strcmp(r, "europe") == 0 ? 2 : strcmp(r, "japan") == 0 ? 3 : -1;
			if (region < 0)
				return usage();
		} else if (argv[i][0] == '-' || rom != NULL) {
			return usage();
		} else {
			rom = argv[i];
		}
	}
	if (rom == NULL || (!window && (frames || screenshot || view || control || resume)))
		return usage();
	setvbuf(stdout, NULL, _IOLBF, 0);
	error_init();
	set_config_defaults();
	config.region_detect = (uint8)region;
	system_bios = 0;
	memset(boot_rom, 0xFF, sizeof boot_rom);
	if ((screen = calloc(720u * 576u, sizeof *screen)) == NULL) {
		reply_error("out of memory");
		return 1;
	}
	memset(&bitmap, 0, sizeof bitmap);
	bitmap.width  = 720;
	bitmap.height = 576;
	bitmap.pitch  = 720 * 2;
	bitmap.data   = (uint8 *)screen;
	bitmap.viewport.changed = 3;
	/* The Mega CD's BIOS: the user's own directory, or its default. */
	if (bios[0] == '\0') {
		const char *data = getenv("XDG_DATA_HOME");
		const char *home = getenv("HOME");

		if (data != NULL && data[0] == '/')
			snprintf(bios, sizeof bios, "%s/hull/megacd-bios", data);
		else if (home != NULL && home[0] == '/')
			snprintf(bios, sizeof bios, "%s/.local/share/hull/megacd-bios", home);
	}
	snprintf(hull_cd_bios[0], sizeof hull_cd_bios[0], "%s/bios_CD_U.bin", bios);
	snprintf(hull_cd_bios[1], sizeof hull_cd_bios[1], "%s/bios_CD_E.bin", bios);
	snprintf(hull_cd_bios[2], sizeof hull_cd_bios[2], "%s/bios_CD_J.bin", bios);
	if (!load_rom((char *)rom)) {
		const char *dot = strrchr(rom, '.');
		int         disc = dot != NULL && (strcasecmp(dot, ".cue") == 0 || strcasecmp(dot, ".iso") == 0 ||
		                                   strcasecmp(dot, ".bin") == 0 || strcasecmp(dot, ".chd") == 0);
		int         any = access(hull_cd_bios[0], R_OK) == 0 || access(hull_cd_bios[1], R_OK) == 0 ||
		                  access(hull_cd_bios[2], R_OK) == 0;
		static char why[4400];

		if (access(rom, R_OK) != 0)
			snprintf(why, sizeof why, "%s cannot be read: %s", rom, strerror(errno));
		else if (disc && !any)
			snprintf(why, sizeof why, "a Mega CD disc boots from the console's BIOS, and %s has "
			         "none: the user's own dump, as bios_CD_U.bin (USA), bios_CD_E.bin (Europe) or "
			         "bios_CD_J.bin (Japan)", bios[0] ? bios : "no BIOS directory was given and");
		else if (disc)
			snprintf(why, sizeof why, "the disc could not be loaded, or its region's BIOS in %s "
			         "(bios_CD_U.bin, bios_CD_E.bin, bios_CD_J.bin) is not there", bios);
		else
			snprintf(why, sizeof why, "the ROM could not be loaded");
		SAY("error", "%s was not loaded: %s", rom, why);
		reply_error(why);
		return 1;
	}
	if (system_hw != SYSTEM_MD && system_hw != SYSTEM_PICO && system_hw != SYSTEM_MCD) {
		SAY("error", "%s is a system %#x cartridge, not a Mega Drive's", rom, (unsigned)system_hw);
		reply_error("not a Mega Drive cartridge");
		return 1;
	}
	audio_init(44100, 0);
	system_init();
	system_reset();
	power_on_ram(seed);
	if (system_hw == SYSTEM_MCD)
		SAY("info", "%s: a Mega CD disc of %d tracks%s, region %s%s, its BIOS from %s", rom, disc_tracks(),
		    disc_tracks() < cdd.toc.last ? ", silent ones in its TOC after them" : "",
		    region_name(), vdp_pal ? " (PAL)" : "", bios);
	else
		SAY("info", "%s: %u bytes, region %s%s, power-on RAM %s", rom, (unsigned)cart.romsize,
		    region_name(), vdp_pal ? " (PAL)" : "", seed ? "from the seed" : "zeroed");
	if (window) {
		int status;

		/* A state to start from, hull stop --save's: loaded, then gone,
		 * so the next start powers on unless saved again. */
		if (resume != NULL) {
			char why[4400];

			if (read_state_file(resume, why, sizeof why) != 0) {
				SAY("error", "the saved state cannot be resumed: %s; `hull snapshot delete FILE "
				    "hull-saved` discards it", why);
				return 1;
			}
			if (unlink(resume) != 0)
				SAY("warning", "%s was resumed and cannot be removed: %s", resume, strerror(errno));
			else
				SAY("info", "resumed from %s, which is spent", resume);
		}
		status = play(rom, (long)frames, screenshot, view, sound, control);

		audio_shutdown();
		error_shutdown();
		return status;
	}
	/* Served before (ready ...), so one who waits for that can connect. */
	if (play_sound_open(&stepped_sound, "hull-genesis", sound, sound_header) != 0) {
		reply_error("the --sound socket could not be made");
		return 1;
	}
	printf("(ready (version ");
	put_text(HULL_VERSION);
	printf(") (model \"%s\") (region \"%s\") (pal %d) (width %d) (height %d) ",
	       system_hw == SYSTEM_MCD ? "mega-cd" : "genesis", region_name(), vdp_pal ? 1 : 0,
	       bitmap.viewport.w, bitmap.viewport.h);
	/* A cartridge's size and name, or a disc's tracks and name: its
	 * header is the disc's own, read from its first sector. */
	if (system_hw == SYSTEM_MCD)
		printf("(disc (tracks %d) (name ", disc_tracks());
	else
		printf("(rom (size %u) (name ", (unsigned)cart.romsize);
	{
		char name[49];
		int  end;

		memcpy(name, rominfo.international[0] != ' ' ? rominfo.international : rominfo.domestic, 48);
		name[48] = 0;
		for (end = 47; end >= 0 && (name[end] == ' ' || name[end] == 0); end--)
			name[end] = 0;
		for (int i = 0; name[i]; i++)
			if (!isprint((unsigned char)name[i]))
				name[i] = '?';
		put_text(name);
	}
	printf(")))\n");
	for (;;) {
		request r;
		ssize_t got = getline(&line, &cap, stdin);
		int     done;

		if (got < 0)
			break;
		if (got > 0 && line[got - 1] == '\n')
			line[--got] = 0;
		if (got == 0)
			continue;
		if (tokens(line, &r) != 0) {
			release(&r);
			reply_error("a request is (WORD ...), one to a line");
			continue;
		}
		done = answer(&r);
		release(&r);
		if (done)
			break;
	}
	free(line);
	play_sound_close(&stepped_sound);
	audio_shutdown();
	error_shutdown();
	return 0;
}
