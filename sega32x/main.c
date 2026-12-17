/*
 * main.c -- hull-32x: a Mega Drive with its 32X, by PicoDrive, out of
 * process (project.md #genesis, the 32X). Genesis Plus GX, hull-genesis's
 * core, has no 32X; PicoDrive has, under the same terms, and is its own
 * program because the two cores' 68000s would clash in one.
 *
 *   hull-32x [--region auto|usa|europe|japan] [--bios DIR] ROM
 *   hull-32x --window [--frames N] [--screenshot PATH] [--view SOCKET]
 *            [--sound SOCKET] [--control SOCKET] [--resume STATE]
 *            [the same flags] ROM
 *   hull-32x --version
 *
 * A 32X game runs without Sega's 32X BIOS: PicoDrive does what the BIOS
 * does. Where the user has dumps of their own, --bios DIR (by default
 * $XDG_DATA_HOME/hull/32x-bios) gives them, as 32X_G_BIOS.BIN (the
 * 68000's), 32X_M_BIOS.BIN and 32X_S_BIOS.BIN (the two SH-2s'), each used
 * where it is there.
 *
 * Requests, one a line on stdin, replies one a line on stdout, as
 * hull-genesis's:
 *
 *   (ready (version "...") (model "32x") (region R) (pal 0|1) (width W)
 *          (height H) (rom (size N) (name "...")))
 *   (frame) (frames N)        run one frame, or N; (ok FRAMES), from power-on
 *   (pad PORT BUTTON ...)     as hull-genesis's, its bits the same
 *   (cpu)                     the 68000's registers, as hull-genesis's (cpu),
 *                             (cycles N) its clocks from power-on
 *   (cpu master) (cpu slave)  an SH-2's: (cpu (r0 N) ... (r15 N) (pc N)
 *                             (pr N) (sr N) (gbr N) (vbr N) (mach N)
 *                             (macl N) (ppc N)), ppc its last fetch: at a
 *                             stop before one of its instructions, that
 *                             one's address
 *   (memory SPACE ADDR LEN)   rom, ram (the 68000's 64K), sdram (the SH-2s'
 *                             256K) or dram (the 32X's two frame buffers,
 *                             128K each, one after the other), big-endian
 *   (step [CPU] [N])          N instructions (1) of the 68000, or of CPU,
 *                             master or slave, the SH-2 named; stopped
 *                             inside a frame if it ends there; answered as
 *                             (cpu) or (cpu CPU), or (limit N) after 600
 *                             frames that ran none of them
 *   (until [CPU] PC [MAX])    the machine run until the 68000 (or CPU) is
 *   (until [CPU] (PC ...) [MAX])  about to execute an instruction at PC (or
 *                             at one of them), stopped there: (reached
 *                             CYCLES), the list form (reached PC CYCLES); or
 *                             after MAX frames (600) have ended, (limit MAX).
 *                             An SH-2's CYCLES are in the 68000's clocks
 *   (cpu set (REG N) ...)     the 68000's registers, d0-d7 a0-a7 pc sr
 *   (poke SPACE ADDR "HEX")   bytes into ram, sdram or dram, as (memory)
 *   (log on) (log off)        the 68000's writes kept, and the SH-2s', at
 *   (drain)                   most 2^18, then (writes (dropped N) (w PC ADDR
 *                             VALUE SIZE CYCLE) ...), and the log emptied:
 *                             w the 68000's, m and s the master's and the
 *                             slave's, CYCLE the 68000's clock (an SH-2's PC
 *                             0 for what PicoDrive writes in its name, the
 *                             BIOS's initial load)
 *   (save) (load "HEX")       the whole machine, its frame count with it, as
 *                             (state "HEX"): PicoDrive's state, eight bytes
 *                             of the count before it; a state it refuses is
 *                             said, the machine as it was
 *   (screenshot "PATH")       the picture the last frame drew, a PPM
 *
 * A stop is inside a frame (see run_on); (frames N) finishes one stopped
 * in, as its first, and (save) and (load) wait for its end.
 *   (version) (quit)
 *
 * --window plays it as hull-genesis's does: the keyboard pad 1, --view's
 * "hull-32x view 2 320 240 rgb" frames and the pad's two halves from a
 * viewer, --sound's "hull-32x sound 2 44100 2 s16le". A cartridge's save
 * RAM is kept beside its ROM, GAME.srm, written as it changes, at the
 * end and on TERM. Requests on stdin read and write none. --control and
 * --resume are hull-genesis's: (save-to "PATH") and (load-from "PATH")
 * from whoever connects, and a state to start from, removed once loaded --
 * `hull snapshot` and `hull stop --save`.
 *
 * What it does is said on stderr, `hull-32x: LEVEL: TEXT`; built with
 * -DHULL_NO_LOG it says nothing there.
 */
#include "pico/pico_int.h"
#include "pico/state.h"

#include <SDL.h>

#include "../play/serve.h"
#include "../play/until.h"

#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <stdarg.h>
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

	fprintf(stderr, "hull-32x: %s: ", level);
	va_start(ap, format);
	vfprintf(stderr, format, ap);
	va_end(ap);
	fputc('\n', stderr);
}
#endif

/* The replies' stream: the stdout hull-32x was given. PicoDrive writes
 * to stdout itself (its resampler's line as sound starts), so descriptor
 * 1 is pointed at stderr once the arguments are read, and the replies go
 * here alone. */
static FILE *out;

static void fputc_out(int c)
{
	fputc(c, out);
}

/* --- what PicoDrive asks of a frontend ---------------------------------- */

/* PicoDrive's own messages, at debug: they are its, not hull's. */
void lprintf(const char *fmt, ...)
{
#ifndef HULL_NO_LOG
	if (getenv("HULL_32X_CORE_LOG") != NULL) {
		va_list ap;

		va_start(ap, fmt);
		fputs("hull-32x: debug: core: ", stderr);
		vfprintf(stderr, fmt, ap);
		va_end(ap);
	}
#else
	(void)fmt;
#endif
}

/* A Mega CD's MP3 and Ogg tracks: hull-32x plays no disc. */
int  mp3_get_bitrate(void *f, int size) { (void)f; (void)size; return -1; }
void mp3_start_play(void *f, int pos) { (void)f; (void)pos; }
void mp3_update(s32 *buffer, int length, int stereo) { (void)buffer; (void)length; (void)stereo; }
int  ogg_get_length(void *f) { (void)f; return -1; }
void ogg_start_play(void *f, int sample_offset) { (void)f; (void)sample_offset; }
void ogg_stop_play(void) {}
void ogg_update(s32 *buffer, int length, int stereo) { (void)buffer; (void)length; (void)stereo; }

void cache_flush_d_inval_i(void *start_addr, void *end_addr) { (void)start_addr; (void)end_addr; }

void *plat_mmap(unsigned long addr, size_t size, int need_exec, int is_fixed)
{
	void *p = mmap((void *)addr, size, PROT_READ | PROT_WRITE | (need_exec ? PROT_EXEC : 0),
	               MAP_PRIVATE | MAP_ANONYMOUS | (is_fixed ? MAP_FIXED : 0), -1, 0);

	return p == MAP_FAILED ? NULL : p;
}

void *plat_mremap(void *ptr, size_t oldsize, size_t newsize)
{
	void *p = mremap(ptr, oldsize, newsize, MREMAP_MAYMOVE);

	return p == MAP_FAILED ? NULL : p;
}

void plat_munmap(void *ptr, size_t size)
{
	if (ptr != NULL)
		munmap(ptr, size);
}

void *plat_mem_get_for_drc(size_t size) { (void)size; return NULL; }
int   plat_mem_set_exec(void *ptr, size_t size) { (void)ptr; (void)size; return 0; }

/* The picture's place in the frame buffer, as the VDP's mode has it. */
static int vm_line = 8, vm_lines = 224, vm_col = 0, vm_cols = 320;

void emu_video_mode_change(int start_line, int line_count, int start_col, int col_count)
{
	vm_line = start_line, vm_lines = line_count, vm_col = start_col, vm_cols = col_count;
}

/* Called as the cartridge switches the 32X on, and as it is shut down. */
void emu_32x_startup(void)
{
	SAY("info", "the 32X is switched %s", PicoIn.AHW & PAHW_32X ? "on by the cartridge" : "off");
}

/* --- the machine -------------------------------------------------------- */

#define FB_W 320
#define FB_H 240

static uint16_t     framebuffer[FB_W * FB_H];
static uint16_t     pad_held[2];
static uint64_t     frames_done;
static int16_t      samples[2 * 4096];
static int          sample_count;
static void        *bios[3];

static void sound_out(int length)
{
	/* length is bytes of PicoIn.sndOut this frame */
	sample_count = length / 4;
}

/* The 68000's clocks from power-on. PicoDrive counts them in 32 bits,
 * which wrap in about nine minutes, so the count is carried on here at
 * every frame's end and every look. */
static uint64_t cycles_total;
static uint32_t cycles_seen;

static uint64_t cycles_now(void)
{
	uint32_t now = (uint32_t)SekCyclesDone();

	cycles_total += (uint32_t)(now - cycles_seen);
	cycles_seen = now;
	return cycles_total;
}

static void run_frame(void)
{
	PicoIn.pad[0] = pad_held[0];
	PicoIn.pad[1] = pad_held[1];
	sample_count = 0;
	PicoFrame();
	frames_done++;
	cycles_now();
}

/* --- the 68000's writes, (log on) and (drain) ---------------------------- */

typedef struct entry {
	char     who;       /* w the 68000, m and s the master and slave SH-2s */
	uint32_t pc;
	uint32_t address;
	uint32_t value;
	uint8_t  size;      /* bytes */
	uint64_t cycle;
} entry;

#define LOG_CAPACITY (1u << 18)

static entry   *log_entries;
static int      logging;
static size_t   log_count;
static uint64_t log_dropped;
static uint32_t at_pc;

/* PicoDrive's, from pico/memory.c, which no header of its declares. */
extern void (*pm68k_write_memory_8)(unsigned int address, unsigned char value);
extern void (*pm68k_write_memory_16)(unsigned int address, unsigned short value);
extern void (*pm68k_write_memory_32)(unsigned int address, unsigned int value);

static void (*real_write8)(unsigned int, unsigned char);
static void (*real_write16)(unsigned int, unsigned short);
static void (*real_write32)(unsigned int, unsigned int);

static void record(uint32_t address, uint32_t value, uint8_t size)
{
	entry *e;

	if (log_count == LOG_CAPACITY) {
		log_dropped++;
		return;
	}
	e = &log_entries[log_count++];
	e->who     = 'w';
	e->pc      = at_pc;
	e->address = address & 0xFFFFFFu;
	e->value   = value;
	e->size    = size;
	e->cycle   = cycles_now();
}

/* A clock in PicoDrive's 68000 reference clocks, 32 bits, as the 64-bit
 * count: the SH-2s run in slices about the 68000's time. */
static uint64_t clock_of(uint32_t reference)
{
	cycles_now();
	return cycles_total + (uint64_t)(int64_t)(int32_t)(reference - cycles_seen);
}

static void logged_write8(unsigned int address, unsigned char value)
{
	record(address, value, 1);
	real_write8(address, value);
}

static void logged_write16(unsigned int address, unsigned short value)
{
	record(address, value, 2);
	real_write16(address, value);
}

static void logged_write32(unsigned int address, unsigned int value)
{
	record(address, value, 4);
	real_write32(address, value);
}

/* PicoDrive sets its write handlers again when the memory map changes --
 * the 32X switched on among them -- so they are taken again whenever they
 * are not the log's. */
static void wrap_writes(void)
{
	if (pm68k_write_memory_8 != logged_write8) {
		real_write8 = pm68k_write_memory_8;
		pm68k_write_memory_8 = logged_write8;
	}
	if (pm68k_write_memory_16 != logged_write16) {
		real_write16 = pm68k_write_memory_16;
		pm68k_write_memory_16 = logged_write16;
	}
	if (pm68k_write_memory_32 != logged_write32) {
		real_write32 = pm68k_write_memory_32;
		pm68k_write_memory_32 = logged_write32;
	}
}

static void unwrap_writes(void)
{
	if (pm68k_write_memory_8 == logged_write8)
		pm68k_write_memory_8 = real_write8;
	if (pm68k_write_memory_16 == logged_write16)
		pm68k_write_memory_16 = real_write16;
	if (pm68k_write_memory_32 == logged_write32)
		pm68k_write_memory_32 = real_write32;
}

static void drain(void)
{
	fprintf(out, "(writes (dropped %llu)", (unsigned long long)log_dropped);
	for (size_t i = 0; i < log_count; i++) {
		const entry *e = &log_entries[i];

		fprintf(out, " (%c %u %u %u %u %llu)", e->who, e->pc, e->address, e->value, e->size,
		        (unsigned long long)e->cycle);
	}
	fprintf(out, ")\n");
	log_count   = 0;
	log_dropped = 0;
}

/* --- stopping inside a frame: (step) and (until) ------------------------- */

/* The frames run in a context of their own, on a stack of their own, so
 * that the 68000's instruction hook can stop the machine between two
 * instructions anywhere in a frame -- with its VDP, Z80 and SH-2s where
 * they are -- and the next request that runs it carry on from there.
 * Where a frame stands is in PicoDrive's frame loop's own locals, which no
 * state holds, so a frame stopped in is finished before (save) or (load).
 * --window and its frames run as they always did: nothing stops there. */
#define FRAMES_STACK (8u << 20)

static ucontext_t requests_context, frames_context;
static void      *frames_stack;
static int        in_frame;        /* stopped inside one */
static int        frame_ended;     /* the last switch back was at a frame's end */
static uint64_t   fired;           /* the hook's calls, one before each instruction */
static uint64_t   stop_at;         /* (step): the call to stop at; 0 none */
static until_list until;
static int        until_cpu;       /* 0 the 68000, 1 the master SH-2, 2 the slave */
static uint32_t   reached;
static int        stopped_cpu;     /* whose instruction the machine is stopped before */

static void frames_loop(void)
{
	for (;;) {
		run_frame();
		frame_ended = 1;
		swapcontext(&frames_context, &requests_context);
	}
}

/* Musashi's, before each instruction (the Makefile turns it on): where
 * the log's writes come from, and where a stop asked for is met. */
void hull_m68k_instruction_hook(void)
{
	uint32_t pc;
	int      stop = 0;

	fired++;
	if (!logging && !stop_at && (until.count == 0 || until_cpu != 0))
		return;
	pc = (uint32_t)SekPc & 0xFFFFFFu;
	if (logging) {
		at_pc = pc;
		wrap_writes();
	}
	if (stop_at != 0 && fired == stop_at)
		stop = 1;
	if (!stop && until_cpu == 0 && until_has(&until, pc)) {
		stop    = 1;
		reached = pc;
	}
	if (!stop || frames_stack == NULL)
		return;
	frame_ended = 0;
	stopped_cpu = 0;
	swapcontext(&frames_context, &requests_context);
}

/* The SH-2s, PicoDrive's interpreter: no hook of their own, so the link
 * wraps the reads and writes it makes through pico/32x/memory.c (the
 * Makefile's --wrap). An instruction is fetched by a 16-bit read at the
 * address the interpreter has just put in ppc, and that read is their
 * hook: a stop there is before the instruction, and on going on the
 * fetch reads what is there then. A fetch is told from a data read at the
 * same address by the interpreter's state: pc is the address for an
 * ordinary fetch, delay is for a delay slot's. MAME's BRA reads the word
 * at ppc again for its busy-loop hack, pc moved on and delay 0 -- which
 * this leaves out, and which counted as a fetch made a branch to itself
 * three instructions. */
u32 REGPARM(2) __real_p32x_sh2_read16(u32 a, SH2 *sh2);
void REGPARM(3) __real_p32x_sh2_write8(u32 a, u32 d, SH2 *sh2);
void REGPARM(3) __real_p32x_sh2_write16(u32 a, u32 d, SH2 *sh2);
void REGPARM(3) __real_p32x_sh2_write32(u32 a, u32 d, SH2 *sh2);
u32 REGPARM(2) __wrap_p32x_sh2_read16(u32 a, SH2 *sh2);
void REGPARM(3) __wrap_p32x_sh2_write8(u32 a, u32 d, SH2 *sh2);
void REGPARM(3) __wrap_p32x_sh2_write16(u32 a, u32 d, SH2 *sh2);
void REGPARM(3) __wrap_p32x_sh2_write32(u32 a, u32 d, SH2 *sh2);

static uint64_t sh2_fired[2];
static uint64_t sh2_stop_at[2];

u32 REGPARM(2) __wrap_p32x_sh2_read16(u32 a, SH2 *sh2)
{
	if (a == sh2->ppc && (a == sh2->pc || a == sh2->delay)) {
		int who = sh2->is_slave ? 1 : 0;
		int stop = 0;

		sh2_fired[who]++;
		if (sh2_stop_at[who] != 0 && sh2_fired[who] == sh2_stop_at[who])
			stop = 1;
		if (!stop && until_cpu == who + 1 && until_has(&until, a)) {
			stop    = 1;
			reached = a;
		}
		if (stop && frames_stack != NULL) {
			frame_ended = 0;
			stopped_cpu = who + 1;
			swapcontext(&frames_context, &requests_context);
		}
	}
	return __real_p32x_sh2_read16(a, sh2);
}

static void record_sh2(SH2 *sh2, u32 a, u32 d, uint8_t size)
{
	entry *e;

	if (!logging)
		return;
	if (log_count == LOG_CAPACITY) {
		log_dropped++;
		return;
	}
	e = &log_entries[log_count++];
	e->who     = sh2->is_slave ? 's' : 'm';
	e->pc      = sh2->ppc;
	e->address = a;
	e->value   = size == 4 ? d : size == 2 ? d & 0xFFFFu : d & 0xFFu;
	e->size    = size;
	e->cycle   = clock_of(sh2_cycles_done_m68k(sh2));
}

void REGPARM(3) __wrap_p32x_sh2_write8(u32 a, u32 d, SH2 *sh2)
{
	record_sh2(sh2, a, d, 1);
	__real_p32x_sh2_write8(a, d, sh2);
}

void REGPARM(3) __wrap_p32x_sh2_write16(u32 a, u32 d, SH2 *sh2)
{
	record_sh2(sh2, a, d, 2);
	__real_p32x_sh2_write16(a, d, sh2);
}

void REGPARM(3) __wrap_p32x_sh2_write32(u32 a, u32 d, SH2 *sh2)
{
	record_sh2(sh2, a, d, 4);
	__real_p32x_sh2_write32(a, d, sh2);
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
	frame_ended = 0;
	swapcontext(&requests_context, &frames_context);
	in_frame = !frame_ended;
	return frame_ended;
}

static void put_text(const char *text)
{
	fputc_out('"');
	for (; *text; text++) {
		if (*text == '"' || *text == '\\')
			fputc_out('\\');
		fputc_out(*text);
	}
	fputc_out('"');
}

static void reply_error(const char *why)
{
	fprintf(out, "(error ");
	put_text(why);
	fprintf(out, ")\n");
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

static const char *region_name(void)
{
	switch (Pico.m.hardware & 0xc0) {
	case 0x80:
		return "usa";
	case 0xc0:
		return "europe";
	default:
		return "japan";
	}
}

static void put_cpu(void)
{
	static const char *const names[] = { "d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7",
	                                     "a0", "a1", "a2", "a3", "a4", "a5", "a6", "a7" };

	fprintf(out, "(cpu");
	for (int i = 0; i < 16; i++)
		fprintf(out, " (%s %u)", names[i], (unsigned)SekDar(i));
	fprintf(out, " (pc %u) (sr %u) (cycles %llu))\n", (unsigned)SekPc, (unsigned)SekSr,
	        (unsigned long long)cycles_now());
}

static void put_sh2(const SH2 *sh2)
{
	fprintf(out, "(cpu");
	for (int i = 0; i < 16; i++)
		fprintf(out, " (r%d %u)", i, sh2->r[i]);
	/* ppc: the instruction last fetched -- at a stop before one of this
	 * SH-2's, that one's address, pc having moved on past it. */
	fprintf(out, " (pc %u) (pr %u) (sr %u) (gbr %u) (vbr %u) (mach %u) (macl %u) (ppc %u))\n", sh2->pc,
	       sh2->pr, sh2->sr, sh2->gbr, sh2->vbr, sh2->mach, sh2->macl, sh2->ppc);
}

/* A space's bytes, big-endian. PicoDrive keeps each a 16-bit word at a
 * time in the host's order, so byte A of the machine's is at A ^ 1. */
static void read_space(const char *name, unsigned long long address, unsigned long long length)
{
	const uint8_t     *base;
	unsigned long long size;
	static const char  digits[] = "0123456789abcdef";

	if (strcmp(name, "rom") == 0) {
		base = Pico.rom, size = Pico.romsize;
	} else if (strcmp(name, "ram") == 0) {
		if (address >= 0xE00000u && address <= 0xFFFFFFu)
			address &= 0xFFFFu;
		base = PicoMem.ram, size = sizeof PicoMem.ram;
	} else if (strcmp(name, "sdram") == 0 || strcmp(name, "dram") == 0) {
		if (Pico32xMem == NULL || !(PicoIn.AHW & PAHW_32X)) {
			reply_error("sdram and dram are a 32X's, and it is not switched on");
			return;
		}
		if (strcmp(name, "sdram") == 0)
			base = Pico32xMem->sdram, size = sizeof Pico32xMem->sdram;
		else
			base = (const uint8_t *)Pico32xMem->dram, size = sizeof Pico32xMem->dram;
	} else {
		reply_error("the spaces are rom, ram, sdram and dram");
		return;
	}
	if (address > size || length > size - address) {
		reply_error("that range is past the space's end");
		return;
	}
	fprintf(out, "(memory \"");
	for (unsigned long long i = 0; i < length; i++) {
		uint8_t b = base[(address + i) ^ 1u];

		fputc_out(digits[b >> 4]);
		fputc_out(digits[b & 15]);
	}
	fprintf(out, "\")\n");
}

/* (poke SPACE ADDR "HEX"): bytes written into ram, sdram or dram as
 * (memory) reads them, big-endian; the ROM is not written. */
static void poke_space(const char *name, unsigned long long address, const char *hex)
{
	uint8_t           *base;
	unsigned long long size;
	size_t             n = strlen(hex);

	if (strcmp(name, "ram") == 0) {
		if (address >= 0xE00000u && address <= 0xFFFFFFu)
			address &= 0xFFFFu;
		base = PicoMem.ram, size = sizeof PicoMem.ram;
	} else if (strcmp(name, "sdram") == 0 || strcmp(name, "dram") == 0) {
		if (Pico32xMem == NULL || !(PicoIn.AHW & PAHW_32X)) {
			reply_error("sdram and dram are a 32X's, and it is not switched on");
			return;
		}
		if (strcmp(name, "sdram") == 0)
			base = Pico32xMem->sdram, size = sizeof Pico32xMem->sdram;
		else
			base = (uint8_t *)Pico32xMem->dram, size = sizeof Pico32xMem->dram;
	} else {
		reply_error("the spaces written are ram, sdram and dram");
		return;
	}
	if (n == 0 || n % 2 != 0 || strspn(hex, "0123456789abcdefABCDEF") != n) {
		reply_error("(poke SPACE ADDR \"HEX\"), an even count of hex digits");
		return;
	}
	if (address > size || n / 2 > size - address) {
		reply_error("that range is past the space's end");
		return;
	}
	for (size_t i = 0; i < n / 2; i++) {
		char pair[3] = { hex[2 * i], hex[2 * i + 1], 0 };

		base[(address + i) ^ 1u] = (uint8_t)strtoul(pair, NULL, 16);
	}
	SAY("debug", "%zu bytes poked into %s at %llu", n / 2, name, address);
	fprintf(out, "(ok %zu)\n", n / 2);
}

/* The picture, at the size the VDP's mode gave it, centred in 320 x 240
 * on black, as RGB. */
static void compose(uint8_t *rgb)
{
	int w = vm_cols < FB_W ? vm_cols : FB_W, h = vm_lines < FB_H ? vm_lines : FB_H;
	int x0 = (FB_W - w) / 2, y0 = (FB_H - h) / 2;

	memset(rgb, 0, FB_W * FB_H * 3);
	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++) {
			int      sy = y + vm_line, sx = x + vm_col;
			uint16_t p = sy < FB_H && sx < FB_W ? framebuffer[sy * FB_W + sx] : 0;
			uint8_t *o = rgb + ((y + y0) * FB_W + x + x0) * 3;

			o[0] = (uint8_t)(((p >> 11) & 31u) * 255u / 31u);
			o[1] = (uint8_t)(((p >> 5) & 63u) * 255u / 63u);
			o[2] = (uint8_t)((p & 31u) * 255u / 31u);
		}
}

static int screenshot(const char *path)
{
	static uint8_t rgb[FB_W * FB_H * 3];
	FILE          *f = fopen(path, "wb");

	if (f == NULL)
		return -1;
	compose(rgb);
	fprintf(f, "P6\n%d %d\n255\n", FB_W, FB_H);
	fwrite(rgb, 1, sizeof rgb, f);
	return fclose(f);
}

/* --- the whole machine, saved and loaded --------------------------------- */

/* PicoDrive's state through a stdio stream: a memory one here. */
static size_t state_read(void *p, size_t size, size_t n, void *file) { return fread(p, size, n, file); }
static size_t state_write(void *p, size_t size, size_t n, void *file) { return fwrite(p, size, n, file); }
static size_t state_eof(void *file) { return (size_t)feof((FILE *)file); }
static int    state_seek(void *file, long offset, int whence) { return fseek(file, offset, whence); }

static void save_state(void)
{
	static const char digits[] = "0123456789abcdef";
	char             *data = NULL;
	size_t            length = 0;
	FILE             *f = open_memstream(&data, &length);
	uint8_t           count[8];
	int               ok;

	for (int i = 0; i < 8; i++)
		count[i] = (uint8_t)(frames_done >> (8 * i));
	ok = f != NULL && fwrite(count, 1, sizeof count, f) == sizeof count &&
	     PicoStateFP(f, 1, state_read, state_write, state_eof, state_seek) == 0;
	if (f != NULL && fclose(f) != 0)
		ok = 0;
	if (!ok) {
		SAY("error", "the machine's state could not be saved: PicoDrive refused, or memory ran out");
		reply_error("the state could not be saved");
		free(data);
		return;
	}
	SAY("debug", "a state saved, %zu bytes, at frame %llu", length, (unsigned long long)frames_done);
	fprintf(out, "(state \"");
	for (size_t i = 0; i < length; i++) {
		fputc(digits[(uint8_t)data[i] >> 4], out);
		fputc(digits[(uint8_t)data[i] & 15], out);
	}
	fprintf(out, "\")\n");
	free(data);
}

static void load_state(const char *hex)
{
	size_t   n = strlen(hex), length = n / 2;
	uint8_t *data;
	FILE    *f;
	uint64_t count = 0;
	int      ok;

	if (n % 2 != 0 || length < 9 || (data = malloc(length)) == NULL) {
		reply_error("(load \"HEX\"), a state (save) gave");
		return;
	}
	for (size_t i = 0; i < length; i++) {
		char pair[3] = { hex[2 * i], hex[2 * i + 1], 0 };

		if (!isxdigit((unsigned char)pair[0]) || !isxdigit((unsigned char)pair[1])) {
			free(data);
			reply_error("(load \"HEX\"), a state (save) gave");
			return;
		}
		data[i] = (uint8_t)strtoul(pair, NULL, 16);
	}
	for (int i = 0; i < 8; i++)
		count |= (uint64_t)data[i] << (8 * i);
	f  = fmemopen(data + 8, length - 8, "rb");
	ok = f != NULL && PicoStateFP(f, 0, state_read, state_write, state_eof, state_seek) == 0;
	if (f != NULL)
		fclose(f);
	free(data);
	if (!ok) {
		SAY("error", "a state of %zu bytes was refused by PicoDrive", length);
		reply_error("PicoDrive refused the state");
		return;
	}
	frames_done = count;
	SAY("debug", "a state loaded, %zu bytes, at frame %llu", length, (unsigned long long)frames_done);
	fprintf(out, "(ok)\n");
}

/* The machine's state in a file, as (save) gives it: hull snapshot's.
 * Written whole by a rename. 0, or -1 with `why`. */
static int write_state_file(const char *path, char *why, size_t cap)
{
	char     temporary[4400];
	FILE    *f;
	uint8_t  count[8];
	int      ok;

	if (strlen(path) > sizeof temporary - 5u) {
		snprintf(why, cap, "the state's path is too long");
		return -1;
	}
	for (int i = 0; i < 8; i++)
		count[i] = (uint8_t)(frames_done >> (8 * i));
	snprintf(temporary, sizeof temporary, "%s.new", path);
	f  = fopen(temporary, "wb");
	ok = f != NULL && fwrite(count, 1, sizeof count, f) == sizeof count &&
	     PicoStateFP(f, 1, state_read, state_write, state_eof, state_seek) == 0;
	if (f != NULL && fclose(f) != 0)
		ok = 0;
	if (ok && rename(temporary, path) != 0)
		ok = 0;
	if (!ok) {
		snprintf(why, cap, "%s cannot be written: %s", path, strerror(errno));
		remove(temporary);
		return -1;
	}
	SAY("info", "the machine's state written to %s", path);
	return 0;
}

static int read_state_file(const char *path, char *why, size_t cap)
{
	FILE    *f = fopen(path, "rb");
	uint8_t  count[8];
	uint64_t frames = 0;
	int      ok;

	if (f == NULL) {
		snprintf(why, cap, "%s cannot be read: %s", path, strerror(errno));
		return -1;
	}
	ok = fread(count, 1, sizeof count, f) == sizeof count &&
	     PicoStateFP(f, 0, state_read, state_write, state_eof, state_seek) == 0;
	fclose(f);
	if (!ok) {
		snprintf(why, cap, "%s is not a state of this machine's: PicoDrive refused it", path);
		return -1;
	}
	for (int i = 0; i < 8; i++)
		frames |= (uint64_t)count[i] << (8 * i);
	frames_done = frames;
	SAY("info", "the machine's state read from %s", path);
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

/* --- save RAM beside the ROM -------------------------------------------- */

typedef struct battery {
	char    *path;
	uint8_t *last;
} battery;

static void battery_open(const char *rom, battery *b)
{
	size_t      n = strlen(rom);
	const char *slash = strrchr(rom, '/'), *dot = strrchr(rom, '.');
	FILE       *f;

	b->path = NULL;
	if (Pico.sv.data == NULL || Pico.sv.size == 0)
		return;
	if (dot != NULL && (slash == NULL || dot > slash))
		n = (size_t)(dot - rom);
	if ((b->path = malloc(n + 5)) == NULL || (b->last = malloc(Pico.sv.size)) == NULL)
		return;
	memcpy(b->path, rom, n);
	memcpy(b->path + n, ".srm", 5);
	if ((f = fopen(b->path, "rb")) != NULL) {
		size_t got = fread(Pico.sv.data, 1, Pico.sv.size, f);

		fclose(f);
		SAY("info", "save RAM read from %s, %zu bytes", b->path, got);
	} else {
		SAY("info", "no save at %s yet: the cartridge's RAM as it powered on", b->path);
	}
	memcpy(b->last, Pico.sv.data, Pico.sv.size);
}

static int battery_write(battery *b)
{
	char  temporary[4200];
	FILE *f;
	int   ok;

	if (b->path == NULL || memcmp(Pico.sv.data, b->last, Pico.sv.size) == 0)
		return 0;
	snprintf(temporary, sizeof temporary, "%s.new", b->path);
	f  = fopen(temporary, "wb");
	ok = f != NULL && fwrite(Pico.sv.data, 1, Pico.sv.size, f) == Pico.sv.size;
	if (f != NULL && fclose(f) != 0)
		ok = 0;
	if (ok && rename(temporary, b->path) != 0)
		ok = 0;
	if (!ok) {
		SAY("error", "the save cannot be written to %s: %s; kept in memory, tried again", b->path,
		    strerror(errno));
		remove(temporary);
		return -1;
	}
	memcpy(b->last, Pico.sv.data, Pico.sv.size);
	return 0;
}

/* --- played on a window ------------------------------------------------- */

static const char view_header[]  = "hull-32x view 2 320 240 rgb\n";
static const char sound_header[] = "hull-32x sound 2 44100 2 s16le\n";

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
	static const uint16_t pairs[2] = { 0x003, 0x00C };
	uint16_t held = 0, tapped = viewers_tapped;

	for (int i = 0; i < PLAY_CLIENTS; i++)
		held |= (uint16_t)(viewers_low[i] | viewers_high[i] << 7);
	viewers_tapped = 0;
	return play_pad(held, tapped, pairs);
}

static void viewer_gone(void *context, int i)
{
	(void)context;
	viewers_low[i] = viewers_high[i] = 0;
}

static volatile sig_atomic_t terminated;

static void on_term(int signum)
{
	(void)signum;
	terminated = 1;
}

static int play(const char *rom, long frames, const char *shot, const char *view, const char *sound,
                const char *control)
{
	static play_control controls;
	uint64_t          played = 0;
	static uint8_t    rgb[FB_W * FB_H * 3];
	static uint32_t   picture[FB_W * FB_H];
	static play_view  views;
	static play_sound sounds;
	static battery    save;
	SDL_Window       *window;
	SDL_Renderer     *renderer;
	SDL_Texture      *texture;
	SDL_AudioDeviceID speaker = 0;
	int               status = 0;
	long              count = 0;
	struct sigaction  term;

	play_sound_open(&sounds, "hull-32x", sound, sound_header);
	play_view_open(&views, "hull-32x", view, view_header, sizeof rgb);
	views.input = viewer_input;
	views.gone  = viewer_gone;
	battery_open(rom, &save);
	play_control_open(&controls, "hull-32x", control);
	memset(&term, 0, sizeof term);
	term.sa_handler = on_term;
	sigaction(SIGTERM, &term, NULL);
	if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) {
		SAY("error", "no screen: %s", SDL_GetError());
		return 1;
	}
	window   = SDL_CreateWindow("hull-32x", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, FB_W * 3,
	                            FB_H * 3, SDL_WINDOW_RESIZABLE);
	renderer = window != NULL ? SDL_CreateRenderer(window, -1, 0) : NULL;
	texture  = renderer != NULL ? SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888,
	                                               SDL_TEXTUREACCESS_STREAMING, FB_W, FB_H) : NULL;
	if (texture == NULL) {
		SAY("error", "no window: %s", SDL_GetError());
		SDL_Quit();
		return 1;
	}
	SDL_RenderSetLogicalSize(renderer, FB_W, FB_H);
	/* Run unseen, as under a viewer, the window is SDL's dummy: nothing is
	 * drawn on it, which took half of each frame, and slept as a screen's
	 * refresh would, with the frame's keys already read. */
	const int seen = strcmp(SDL_GetCurrentVideoDriver(), "dummy") != 0;
	if (SDL_InitSubSystem(SDL_INIT_AUDIO) == 0) {
		SDL_AudioSpec want, have;

		SDL_zero(want);
		want.freq = 44100, want.format = AUDIO_S16SYS, want.channels = 2, want.samples = 1024;
		speaker = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
	}
	if (speaker)
		SDL_PauseAudioDevice(speaker, 0);
	else
		SAY("note", "no sound device, playing on silent: %s", SDL_GetError());
	{
		const double period = Pico.m.pal ? 1.0 / 49.701459 : 1.0 / 59.922743;
		const double frequency = (double)SDL_GetPerformanceFrequency();
		double       next = (double)SDL_GetPerformanceCounter() / frequency;

		SAY("info", "playing at %.2f frames a second%s%s", 1.0 / period, view ? ", viewed" : "",
		    sound ? ", heard by listeners" : "");
		for (int running = 1; running && (frames <= 0 || count < frames); count++) {
			SDL_Event    event;
			const Uint8 *keys;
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
			/* MXYZ SACB RLDU, hull-genesis's bits and keys. */
			pad_held[0] = (uint16_t)((keys[SDL_SCANCODE_UP] ? 0x001 : 0) | (keys[SDL_SCANCODE_DOWN] ? 0x002 : 0) |
			                         (keys[SDL_SCANCODE_LEFT] ? 0x004 : 0) | (keys[SDL_SCANCODE_RIGHT] ? 0x008 : 0) |
			                         (keys[SDL_SCANCODE_X] ? 0x010 : 0) | (keys[SDL_SCANCODE_C] ? 0x020 : 0) |
			                         (keys[SDL_SCANCODE_Z] ? 0x040 : 0) | (keys[SDL_SCANCODE_RETURN] ? 0x080 : 0) |
			                         (keys[SDL_SCANCODE_D] ? 0x100 : 0) | (keys[SDL_SCANCODE_S] ? 0x200 : 0) |
			                         (keys[SDL_SCANCODE_A] ? 0x400 : 0) |
			                         (keys[SDL_SCANCODE_LSHIFT] || keys[SDL_SCANCODE_RSHIFT] ? 0x800 : 0) | viewers_pad());
			play_control_poll(&controls, control_answer, NULL);
			run_frame();
			played++;      /* the streams' clock: a picture and its sound share it */
			compose(rgb);
			for (size_t i = 0; i < FB_W * FB_H; i++)
				picture[i] = (uint32_t)rgb[3 * i] << 16 | (uint32_t)rgb[3 * i + 1] << 8 | rgb[3 * i + 2];
			if (views.listener >= 0) {
				play_view_frame(&views, rgb, played);
			}
			if (sample_count > 0)
				play_sound_frame(&sounds, samples, (size_t)sample_count * 2u, played);
			if (speaker && sample_count > 0 && SDL_GetQueuedAudioSize(speaker) < 44100u * 4u / 5u)
				SDL_QueueAudio(speaker, samples, (Uint32)sample_count * 4u);
			if (seen) {
				SDL_UpdateTexture(texture, NULL, picture, FB_W * (int)sizeof picture[0]);
				SDL_RenderClear(renderer);
				SDL_RenderCopy(renderer, texture, NULL, NULL);
				SDL_RenderPresent(renderer);
			}
			next += period;
			now = (double)SDL_GetPerformanceCounter() / frequency;
			if (next > now)
				play_view_wait(&views, next - now);
			else if (now - next > 0.25)
				next = now;
		}
	}
	SAY("info", "stopped after %ld frames", count);
	if (battery_write(&save) != 0)
		status = 1;
	play_view_close(&views);
	play_sound_close(&sounds);
	play_control_close(&controls);
	if (shot != NULL && screenshot(shot) != 0) {
		SAY("error", "%s cannot be written: %s", shot, strerror(errno));
		status = 1;
	}
	if (speaker)
		SDL_CloseAudioDevice(speaker);
	SDL_DestroyTexture(texture);
	SDL_DestroyRenderer(renderer);
	SDL_DestroyWindow(window);
	SDL_Quit();
	return status;
}

/* --- requests ----------------------------------------------------------- */

/* A request's words, "(" and ")" left out, a quoted one unquoted. */
static int words(char *line, char **word, int cap)
{
	int   n = 0;
	char *p = line;

	while (*p) {
		while (*p == ' ' || *p == '\t' || *p == '(' || *p == ')')
			p++;
		if (!*p)
			break;
		if (n == cap)
			return -1;
		if (*p == '"') {
			word[n++] = ++p;
			while (*p && *p != '"')
				p++;
			if (*p != '"')
				return -1;
			*p++ = 0;
			continue;
		}
		word[n++] = p;
		while (*p && *p != ' ' && *p != '\t' && *p != '(' && *p != ')')
			p++;
		if (*p)
			*p++ = 0;
	}
	return n;
}

/* (cpu set REG N ...), the parentheses gone: every pair read before any
 * is set. */
static void cpu_set(char **w, int n)
{
	static const char *const names[] = { "d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7",
	                                     "a0", "a1", "a2", "a3", "a4", "a5", "a6", "a7", "pc", "sr" };
	int                regs[16];
	unsigned long long values[16];
	int                count = 0;

	for (int i = 2; i < n; i += 2) {
		int k = 0;

		while (k < 18 && strcmp(w[i], names[k]) != 0)
			k++;
		if (i + 1 >= n || k == 18 || count == 16 || number(w[i + 1], &values[count]) != 0 ||
		    values[count] > 0xFFFFFFFFull) {
			reply_error("(cpu set (REG N) ...), REG of d0-d7 a0-a7 pc sr");
			return;
		}
		regs[count++] = k;
	}
	for (int k = 0; k < count; k++)
		m68k_set_reg(regs[k] == 16 ? M68K_REG_PC : regs[k] == 17 ? M68K_REG_SR
		                                           : (m68k_register_t)(M68K_REG_D0 + regs[k]),
		             (unsigned)values[k]);
	SAY("debug", "%d of the 68000's registers set", count);
	put_cpu();
}

/* (until [master|slave] PC [MAX]) or, `listed`, (until [master|slave]
 * (PC ...) [MAX]): the machine run until the 68000 (or that SH-2) is
 * about to execute an instruction at one of them, or MAX frames (600 if
 * not given) have ended. `listed` is the index of the word after the
 * list, or 0. */
static void run_until(char **w, int n, int listed)
{
	unsigned long long value, max = 600, ended = 0;
	int                first = 1, last, cpu = 0;
	SH2               *sh2 = NULL;

	until.count = 0;
	if (n > 1 && (strcmp(w[1], "master") == 0 || strcmp(w[1], "slave") == 0)) {
		cpu   = w[1][0] == 'm' ? 1 : 2;
		sh2   = cpu == 1 ? &msh2 : &ssh2;
		first = 2;
		if (!(PicoIn.AHW & PAHW_32X)) {
			reply_error("the SH-2s are a 32X's, and it is not switched on");
			return;
		}
	}
	last = listed ? listed : first + 1;
	if (last > n || last <= first || (last < n && (last != n - 1 || number(w[last], &max) != 0 || max == 0))) {
		reply_error("(until [master|slave] PC [MAX]) or (until [master|slave] (PC ...) [MAX]), MAX frames from 1");
		return;
	}
	for (int i = first; i < last; i++) {
		if (number(w[i], &value) != 0 || value > (cpu ? 0xFFFFFFFFull : 0xFFFFFFull)) {
			reply_error("(until ...), of the CPU's addresses");
			until.count = 0;
			return;
		}
		if (until_add(&until, (uint32_t)value) != 0) {
			reply_error("(until ...): no memory for its addresses");
			until.count = 0;
			return;
		}
	}
	until_cpu   = cpu;
	stop_at     = 0;
	sh2_stop_at[0] = sh2_stop_at[1] = 0;
	for (;;) {
		int r = run_on();

		if (r < 0) {
			reply_error("the frames cannot be stopped inside: no stack for them");
			break;
		}
		if (r == 0) {
			uint64_t clock = sh2 != NULL ? clock_of(sh2_cycles_done_m68k(sh2)) : cycles_now();

			SAY("debug", "%s reached %u after %llu frames' ends", cpu == 0 ? "the 68000" :
			    cpu == 1 ? "the master SH-2" : "the slave SH-2", reached, ended);
			if (listed)
				fprintf(out, "(reached %u %llu)\n", reached, (unsigned long long)clock);
			else
				fprintf(out, "(reached %llu)\n", (unsigned long long)clock);
			break;
		}
		if (++ended == max) {
			SAY("debug", "no address of %d reached in %llu frames", until.count, max);
			fprintf(out, "(limit %llu)\n", ended);
			break;
		}
	}
	until.count = 0;
	until_cpu   = 0;
}

/* (step [master|slave] [N]): N of that CPU's instructions (1). From a stop
 * before one of its own, that one is the first; otherwise its next is.
 * 600 frames' ends running none -- a 68000 halted by STOP, an SH-2 asleep
 * -- is said. */
static void step(char **w, int n)
{
	unsigned long long a = 1, ended = 0;
	int                cpu = 0, first = 1, r;

	if (n > 1 && (strcmp(w[1], "master") == 0 || strcmp(w[1], "slave") == 0)) {
		cpu   = w[1][0] == 'm' ? 1 : 2;
		first = 2;
		if (!(PicoIn.AHW & PAHW_32X)) {
			reply_error("the SH-2s are a 32X's, and it is not switched on");
			return;
		}
	}
	if (n > first + 1 || (n == first + 1 && (number(w[first], &a) != 0 || a == 0))) {
		reply_error("(step [master|slave] [N]), N from 1");
		return;
	}
	{
		int from_own = in_frame && stopped_cpu == cpu;

		stop_at = sh2_stop_at[0] = sh2_stop_at[1] = 0;
		if (cpu == 0)
			stop_at = fired + a + (from_own ? 0 : 1);
		else
			sh2_stop_at[cpu - 1] = sh2_fired[cpu - 1] + a + (from_own ? 0 : 1);
	}
	until.count = 0;
	while ((r = run_on()) == 1 && ++ended < 600)
		;
	stop_at = sh2_stop_at[0] = sh2_stop_at[1] = 0;
	if (r < 0) {
		reply_error("the frames cannot be stopped inside: no stack for them");
		return;
	}
	if (r == 1) {
		SAY("warning", "(step %llu) ran 600 frames without the CPU running them", a);
		fprintf(out, "(limit %llu)\n", ended);
		return;
	}
	if (cpu == 0)
		put_cpu();
	else
		put_sh2(cpu == 1 ? &msh2 : &ssh2);
}

static int answer(char **w, int n, int listed)
{
	unsigned long long a = 0, b = 0;

	if (n == 0) {
		reply_error("a request is (WORD ...), one to a line");
	} else if (strcmp(w[0], "quit") == 0) {
		fprintf(out, "(ok)\n");
		return 1;
	} else if (strcmp(w[0], "version") == 0) {
		fprintf(out, "(version ");
		put_text("hull-32x " HULL_VERSION " (PicoDrive)");
		fprintf(out, ")\n");
	} else if (strcmp(w[0], "frame") == 0 || strcmp(w[0], "frames") == 0) {
		a = 1;
		if (strcmp(w[0], "frames") == 0 && (n != 2 || number(w[1], &a) != 0)) {
			reply_error("(frames N)");
			return 0;
		}
		/* A frame stopped in is finished, and is the first. */
		stop_at     = 0;
		until.count = 0;
		sh2_stop_at[0] = sh2_stop_at[1] = 0;
		for (unsigned long long i = 0; i < a; i++)
			if (run_on() < 0) {
				reply_error("the frames cannot be run: no stack for them");
				return 0;
			}
		fprintf(out, "(ok %llu)\n", (unsigned long long)frames_done);
	} else if (strcmp(w[0], "step") == 0) {
		step(w, n);
	} else if (strcmp(w[0], "until") == 0) {
		run_until(w, n, listed);
	} else if (strcmp(w[0], "cpu") == 0 && n >= 2 && strcmp(w[1], "set") == 0) {
		cpu_set(w, n);
	} else if (strcmp(w[0], "poke") == 0 && n == 4 && number(w[2], &a) == 0) {
		poke_space(w[1], a, w[3]);
	} else if (strcmp(w[0], "log") == 0 && n == 2 && strcmp(w[1], "on") == 0) {
		if (log_entries == NULL && (log_entries = calloc(LOG_CAPACITY, sizeof *log_entries)) == NULL) {
			reply_error("out of memory for the log");
			return 0;
		}
		logging = 1;
		wrap_writes();
		SAY("info", "logging the 68000's writes, at most %u held", LOG_CAPACITY);
		fprintf(out, "(ok)\n");
	} else if (strcmp(w[0], "log") == 0 && n == 2 && strcmp(w[1], "off") == 0) {
		logging = 0;
		unwrap_writes();
		fprintf(out, "(ok)\n");
	} else if (strcmp(w[0], "drain") == 0 && n == 1) {
		drain();
	} else if (strcmp(w[0], "pad") == 0) {
		static const struct { const char *name; uint16_t bit; } buttons[] = {
			{ "up", 0x001 }, { "down", 0x002 }, { "left", 0x004 }, { "right", 0x008 }, { "b", 0x010 },
			{ "c", 0x020 }, { "a", 0x040 }, { "start", 0x080 }, { "z", 0x100 }, { "y", 0x200 },
			{ "x", 0x400 }, { "mode", 0x800 },
		};
		uint16_t held = 0;

		if (n < 2 || number(w[1], &a) != 0 || a < 1 || a > 2) {
			reply_error("(pad PORT BUTTON ...), PORT 1 or 2");
			return 0;
		}
		if (n == 3 && number(w[2], &b) == 0) {
			held = (uint16_t)(b & 0xFFFu);
		} else {
			for (int i = 2; i < n; i++) {
				size_t k = 0;

				while (k < sizeof buttons / sizeof buttons[0] && strcmp(w[i], buttons[k].name) != 0)
					k++;
				if (k == sizeof buttons / sizeof buttons[0]) {
					reply_error("a button is up, down, left, right, a, b, c, start, x, y, z or mode");
					return 0;
				}
				held |= buttons[k].bit;
			}
		}
		pad_held[a - 1] = held;
		fprintf(out, "(ok %u)\n", held);
	} else if (strcmp(w[0], "cpu") == 0 && n == 1) {
		put_cpu();
	} else if (strcmp(w[0], "cpu") == 0 && n == 2 && (strcmp(w[1], "master") == 0 || strcmp(w[1], "slave") == 0)) {
		if (!(PicoIn.AHW & PAHW_32X))
			reply_error("the SH-2s are a 32X's, and it is not switched on");
		else
			put_sh2(strcmp(w[1], "master") == 0 ? &msh2 : &ssh2);
	} else if (strcmp(w[0], "memory") == 0 && n == 4 && number(w[2], &a) == 0 && number(w[3], &b) == 0) {
		read_space(w[1], a, b);
	} else if ((strcmp(w[0], "save") == 0 || strcmp(w[0], "load") == 0) && in_frame) {
		/* Where a frame stands is no state's: finished first. */
		reply_error("the machine is stopped inside a frame, which no state holds: (frames 1) ends it");
	} else if (strcmp(w[0], "save") == 0 && n == 1) {
		save_state();
	} else if (strcmp(w[0], "load") == 0 && n == 2) {
		load_state(w[1]);
		cycles_seen = (uint32_t)SekCyclesDone();
	} else if (strcmp(w[0], "screenshot") == 0 && n == 2) {
		if (screenshot(w[1]) != 0)
			reply_error(strerror(errno));
		else
			fprintf(out, "(ok)\n");
	} else {
		reply_error("not a request hull-32x takes");
	}
	return 0;
}

static void *read_bios(const char *dir, const char *name, size_t size)
{
	char  path[4400];
	FILE *f;
	void *data;

	snprintf(path, sizeof path, "%s/%s", dir, name);
	if ((f = fopen(path, "rb")) == NULL)
		return NULL;
	data = calloc(1, size);
	if (data != NULL && fread(data, 1, size, f) == 0) {
		free(data);
		data = NULL;
	}
	fclose(f);
	if (data != NULL)
		SAY("info", "the user's %s used", path);
	return data;
}

static int usage(void)
{
	fprintf(stderr, "usage: hull-32x [--region auto|usa|europe|japan] [--bios DIR] ROM\n"
	                "       hull-32x --window [--frames N] [--screenshot PATH] [--view SOCKET]\n"
	                "                [--sound SOCKET] [--control SOCKET] [--resume STATE]\n"
	                "                [the same flags] ROM\n"
	                "       hull-32x --version\n");
	return 2;
}

int main(int argc, char **argv)
{
	const char        *rom = NULL, *shot = NULL, *view = NULL, *sound = NULL, *control = NULL, *resume = NULL;
	char               dir[4096] = "";
	unsigned long long frames = 0;
	int                window = 0, region = 0;
	char              *line = NULL;
	size_t             cap = 0;
	enum media_type_e  media;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--version") == 0) {
			printf("hull-32x %s (PicoDrive)\n", HULL_VERSION);
			return 0;
		} else if (strcmp(argv[i], "--window") == 0) {
			window = 1;
		} else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
			if (number(argv[++i], &frames) != 0)
				return usage();
		} else if (strcmp(argv[i], "--screenshot") == 0 && i + 1 < argc) {
			shot = argv[++i];
		} else if (strcmp(argv[i], "--view") == 0 && i + 1 < argc) {
			view = argv[++i];
		} else if (strcmp(argv[i], "--sound") == 0 && i + 1 < argc) {
			sound = argv[++i];
		} else if (strcmp(argv[i], "--control") == 0 && i + 1 < argc) {
			control = argv[++i];
		} else if (strcmp(argv[i], "--resume") == 0 && i + 1 < argc) {
			resume = argv[++i];
		} else if (strcmp(argv[i], "--bios") == 0 && i + 1 < argc) {
			if (strlen(argv[++i]) >= sizeof dir)
				return usage();
			snprintf(dir, sizeof dir, "%s", argv[i]);
		} else if (strcmp(argv[i], "--region") == 0 && i + 1 < argc) {
			const char *r = argv[++i];

			/* PicoDrive's: 4 US, 8 Europe, 1 Japan NTSC, 0 auto. */
			region = strcmp(r, "auto") == 0 ? 0 : strcmp(r, "usa") == 0 ? 4 : strcmp(r, "europe") == 0 ? 8 :
			         strcmp(r, "japan") == 0 ? 1 : -1;
			if (region < 0)
				return usage();
		} else if (argv[i][0] == '-' || rom != NULL) {
			return usage();
		} else {
			rom = argv[i];
		}
	}
	if (rom == NULL || (!window && (frames || shot || view || sound || control || resume)))
		return usage();
	{
		int replies = dup(1);

		if (replies < 0 || dup2(2, 1) < 0 || (out = fdopen(replies, "w")) == NULL) {
			SAY("error", "the replies' stream cannot be kept apart: %s", strerror(errno));
			return 1;
		}
		setvbuf(out, NULL, _IOLBF, 0);
	}
	if (dir[0] == '\0') {
		const char *data = getenv("XDG_DATA_HOME"), *home = getenv("HOME");

		if (data != NULL && data[0] == '/')
			snprintf(dir, sizeof dir, "%s/hull/32x-bios", data);
		else if (home != NULL && home[0] == '/')
			snprintf(dir, sizeof dir, "%s/.local/share/hull/32x-bios", home);
	}
	if (dir[0] != '\0') {
		p32x_bios_g = bios[0] = read_bios(dir, "32X_G_BIOS.BIN", 0x100);
		p32x_bios_m = bios[1] = read_bios(dir, "32X_M_BIOS.BIN", 0x800);
		p32x_bios_s = bios[2] = read_bios(dir, "32X_S_BIOS.BIN", 0x400);
	}
	PicoIn.opt = POPT_EN_STEREO | POPT_EN_FM | POPT_EN_PSG | POPT_EN_Z80 | POPT_EN_32X | POPT_EN_PWM |
	             POPT_ACC_SPRITES | POPT_DIS_32C_BORDER;
	PicoIn.sndRate = 44100;
	PicoIn.autoRgnOrder = 0x184;
	PicoIn.regionOverride = (unsigned short)region;
	PicoInit();
	if (access(rom, R_OK) != 0) {
		SAY("error", "%s cannot be read: %s", rom, strerror(errno));
		reply_error("the ROM cannot be read");
		return 1;
	}
	media = PicoLoadMedia(rom, NULL, 0, NULL, NULL, NULL, NULL);
	if (media != PM_MD_CART) {
		SAY("error", "%s was not loaded as a Mega Drive or 32X cartridge (PicoDrive's %d)", rom, (int)media);
		reply_error("not a Mega Drive or 32X cartridge");
		return 1;
	}
	PicoLoopPrepare();
	PicoIn.writeSound = sound_out;
	PicoIn.sndOut = samples;
	PsndRerate(0);
	PicoDrawSetOutFormat(PDF_RGB555, 0);
	PicoDrawSetOutBuf(framebuffer, FB_W * 2);
	SAY("info", "%s: %u bytes, region %s%s, the 32X's BIOS %s", rom, (unsigned)Pico.romsize, region_name(),
	    Pico.m.pal ? " (PAL)" : "", bios[1] != NULL ? "the user's" : "PicoDrive's own work");
	if (window) {
		int status;

		if (resume != NULL) {
			char why[4400];

			if (read_state_file(resume, why, sizeof why) != 0) {
				SAY("error", "the saved state cannot be resumed: %s; `hull snapshot delete FILE "
				    "hull-saved` discards it", why);
				PicoExit();
				return 1;
			}
			if (unlink(resume) != 0)
				SAY("warning", "%s was resumed and cannot be removed: %s", resume, strerror(errno));
			else
				SAY("info", "resumed from %s, which is spent", resume);
		}
		status = play(rom, (long)frames, shot, view, sound, control);

		PicoExit();
		return status;
	}
	fprintf(out, "(ready (version ");
	put_text(HULL_VERSION);
	fprintf(out, ") (model \"32x\") (region \"%s\") (pal %d) (width %d) (height %d) (rom (size %u) (name ",
	       region_name(), Pico.m.pal ? 1 : 0, vm_cols, vm_lines, (unsigned)Pico.romsize);
	{
		char name[49];

		for (int i = 0; i < 48; i++) {
			uint8_t c = Pico.rom[(0x150 + i) ^ 1];

			name[i] = isprint(c) ? (char)c : ' ';
		}
		name[48] = 0;
		for (int end = 47; end >= 0 && name[end] == ' '; end--)
			name[end] = 0;
		put_text(name);
	}
	fprintf(out, ")))\n");
	for (;;) {
		char  **w;
		ssize_t got = getline(&line, &cap, stdin);
		int     n;

		if (got < 0)
			break;
		if (got > 0 && line[got - 1] == '\n')
			line[--got] = 0;
		if (got == 0)
			continue;
		/* (until [master|slave] (PC ...) [MAX]): where the list ends,
		 * which words() does not keep -- the index of the word after it,
		 * or 0. */
		int listed = 0;
		if (strncmp(line, "(until", 6) == 0) {
			int depth = 0, count = 0, in_word = 0;

			for (const char *p = line; *p && listed == 0; p++) {
				if (*p == '(' || *p == ')') {
					if (*p == ')' && depth == 2)
						listed = count;
					depth += *p == '(' ? 1 : -1;
					in_word = 0;
				} else if (*p == ' ' || *p == '\t') {
					in_word = 0;
				} else if (!in_word) {
					count++;
					in_word = 1;
				}
			}
		}
		/* No more words than characters. */
		if ((w = calloc((size_t)got + 1u, sizeof *w)) == NULL) {
			reply_error("no memory for a request this long");
			continue;
		}
		int done = 0;
		if ((n = words(line, w, (int)got)) < 0)
			reply_error("a request is (WORD ...), one to a line");
		else
			done = answer(w, n, listed);
		free(w);
		if (done)
			break;
	}
	free(line);
	PicoExit();
	return 0;
}
