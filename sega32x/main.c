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
 *   (cpu)                     the 68000's registers, as hull-genesis's (cpu)
 *                             without its clocks
 *   (cpu master) (cpu slave)  an SH-2's: (cpu (r0 N) ... (r15 N) (pc N)
 *                             (pr N) (sr N) (gbr N) (vbr N) (mach N)
 *                             (macl N))
 *   (memory SPACE ADDR LEN)   rom, ram (the 68000's 64K), sdram (the SH-2s'
 *                             256K) or dram (the 32X's two frame buffers,
 *                             128K each, one after the other), big-endian
 *   (save) (load "HEX")       the whole machine, its frame count with it, as
 *                             (state "HEX"): PicoDrive's state, eight bytes
 *                             of the count before it; a state it refuses is
 *                             said, the machine as it was
 *   (screenshot "PATH")       the picture the last frame drew, a PPM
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

static void run_frame(void)
{
	PicoIn.pad[0] = pad_held[0];
	PicoIn.pad[1] = pad_held[1];
	sample_count = 0;
	PicoFrame();
	frames_done++;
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
	fprintf(out, " (pc %u) (sr %u))\n", (unsigned)SekPc, (unsigned)SekSr);
}

static void put_sh2(const SH2 *sh2)
{
	fprintf(out, "(cpu");
	for (int i = 0; i < 16; i++)
		fprintf(out, " (r%d %u)", i, sh2->r[i]);
	fprintf(out, " (pc %u) (pr %u) (sr %u) (gbr %u) (vbr %u) (mach %u) (macl %u))\n", sh2->pc, sh2->pr,
	       sh2->sr, sh2->gbr, sh2->vbr, sh2->mach, sh2->macl);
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

static void viewer_input(void *context, int i, const uint8_t *bytes, size_t length)
{
	(void)context;
	for (size_t k = 0; k < length; k++) {
		if (bytes[k] & 0x80u)
			viewers_high[i] = bytes[k] & 0x1Fu;
		else
			viewers_low[i] = bytes[k] & 0x7Fu;
	}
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
	uint16_t          viewed = 0;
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
			                         (keys[SDL_SCANCODE_LSHIFT] || keys[SDL_SCANCODE_RSHIFT] ? 0x800 : 0) | viewed);
			play_control_poll(&controls, control_answer, NULL);
			run_frame();
			played++;      /* the streams' clock: a picture and its sound share it */
			compose(rgb);
			for (size_t i = 0; i < FB_W * FB_H; i++)
				picture[i] = (uint32_t)rgb[3 * i] << 16 | (uint32_t)rgb[3 * i + 1] << 8 | rgb[3 * i + 2];
			if (views.listener >= 0) {
				play_view_frame(&views, rgb, played);
				viewed = 0;
				for (int i = 0; i < PLAY_CLIENTS; i++)
					viewed |= (uint16_t)(viewers_low[i] | viewers_high[i] << 7);
			}
			if (sample_count > 0)
				play_sound_frame(&sounds, samples, (size_t)sample_count * 2u, played);
			if (speaker && sample_count > 0 && SDL_GetQueuedAudioSize(speaker) < 44100u * 4u / 5u)
				SDL_QueueAudio(speaker, samples, (Uint32)sample_count * 4u);
			SDL_UpdateTexture(texture, NULL, picture, FB_W * (int)sizeof picture[0]);
			SDL_RenderClear(renderer);
			SDL_RenderCopy(renderer, texture, NULL, NULL);
			SDL_RenderPresent(renderer);
			next += period;
			now = (double)SDL_GetPerformanceCounter() / frequency;
			if (next > now)
				SDL_Delay((Uint32)((next - now) * 1000.0));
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

static int answer(char **w, int n)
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
		for (unsigned long long i = 0; i < a; i++)
			run_frame();
		fprintf(out, "(ok %llu)\n", (unsigned long long)frames_done);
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
	} else if (strcmp(w[0], "save") == 0 && n == 1) {
		save_state();
	} else if (strcmp(w[0], "load") == 0 && n == 2) {
		load_state(w[1]);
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
		char   *w[16];
		ssize_t got = getline(&line, &cap, stdin);
		int     n;

		if (got < 0)
			break;
		if (got > 0 && line[got - 1] == '\n')
			line[--got] = 0;
		if (got == 0)
			continue;
		n = words(line, w, 16);
		if (n < 0) {
			reply_error("a request is (WORD ...), one to a line");
			continue;
		}
		if (answer(w, n))
			break;
	}
	free(line);
	PicoExit();
	return 0;
}
