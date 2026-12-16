/*
 * main.c -- hull-nes: the NES oracle out of process (project.md 5.0 nes).
 *
 *   hull-nes [--ram zero|ff] [--open-bus] [--undocumented] [--decimal]
 *            [--frame-irq] [--bus-conflicts on|off] ROM
 *
 * The flags ask for the hardware's behaviour in place of a pin (nes.h,
 * nes_pins); the defaults are nes_pins_default's. Reads one request per
 * line on stdin and writes one reply per line on stdout, both
 * s-expressions, so respec's PicoLisp host can (read) a reply as it
 * stands and its C host parse it in a few lines (the protocol agreed
 * with respec 2026-12-13). Numbers are decimal, byte blocks one hex
 * string. First, before any request:
 *
 *   (ready (version "...") (header ...) (pins ...))
 *
 * or, for an image refused, (error "why") and exit status 1. A request:
 *
 *   (step) (frame) (run-to N) (input PORT BITS) (frame-state)
 *   (cpu) (ram) (prg-ram) (ppu) (palette) (oam) (chr-ram)
 *   (nametables logical) (nametables physical) (framebuffer)
 *   (mapper) (prg-bank PC) (log on) (log off) (drain) (apu)
 *   (save) (load "HEX") (cycles) (nmi) (pins) (header) (version) (quit)
 *
 * A reply is (ok N), the block named as the request was, (refused "why"
 * (cycles N)) where the machine stopped at an instruction its pins refuse
 * -- its state still readable -- or (error "why") for a request at fault.
 * (drain) opens with (dropped N), the accesses the full log could not
 * take: non-zero means the log is not the whole run. (frame-state) is
 * what a lockstep compare reads each frame, the pictures left out. End
 * of input ends the program as (quit) does; it never forks.
 *
 *   hull-nes --window [--frames N] [--screenshot PATH] [--control SOCKET]
 *            [--resume STATE] [pin flags] ROM
 *
 * plays it instead: the picture on an SDL window, as the dos class's
 * DOSBox shows its own, at the NES's frame rate; the keyboard is pad 1
 * (arrows, X for A, Z for B, Enter Start, Right Shift Select), its sound
 * on the default audio device where one opens. Closing
 * the window ends it. --frames ends it after N frames and --screenshot
 * writes the last as a PPM, for a test under SDL's dummy video.
 *
 * --view SOCKET also serves the game to viewers (hull-gui's Play, over
 * `hull exec ID -- view`): a viewer that connects to the Unix socket
 * reads one line, "hull-nes view 2 256 240 rgb", then whole frames of
 * 256 x 240 x 3 bytes, each after its frame number (play/serve.h), a frame the same as the last sent not sent again
 * and a frame dropped rather than queued for a viewer still reading the
 * last. Each byte a viewer writes is pad 1's buttons as it holds them
 * (NES_A ... NES_RIGHT), held with the keyboard's and other viewers';
 * its buttons are let go when it disconnects.
 *
 * --control SOCKET takes, from whoever connects, one request a connection
 * between frames: (save-to "PATH") writes the whole machine's state to
 * PATH and (load-from "PATH") takes one back, (ok) or (error "why") --
 * how `hull snapshot` and `hull stop --save` reach a played NES.
 * --resume STATE starts from a state so written and removes the file once
 * it is loaded.
 *
 * --sound SOCKET serves the game's sound likewise (`hull exec ID --
 * sound`): a line, "hull-nes sound 2 48000 2 s16le", then each frame's
 * samples as it mixes them, stereo, 16-bit little-endian, a block after
 * the frame's number and its count of sample frames. A listener still
 * taking the last block misses this one whole, never part of a block. Nothing it writes is read.
 *
 * A separate program, because it links the GPL-3 core: hull itself never
 * does.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <SDL.h>

#include "nes.h"
#include "../play/serve.h"

/* A request: its word and up to two arguments, each a word, a number or
 * a string (the string kept in place, unescaped -- only hex is sent). */
typedef struct request {
	char  word[32];
	int   count;
	char *arg[2];
} request;

static int parse(char *line, request *out)
{
	char *p = line;
	int   n = 0;

	memset(out, 0, sizeof *out);
	while (isspace((unsigned char)*p))
		p++;
	if (*p++ != '(')
		return -1;
	while (*p && *p != ')') {
		while (isspace((unsigned char)*p))
			p++;
		if (*p == ')' || !*p)
			break;
		char *start = p;
		if (*p == '"') {
			start = ++p;
			while (*p && *p != '"')
				p++;
			if (*p != '"')
				return -1;
		} else {
			while (*p && !isspace((unsigned char)*p) && *p != ')')
				p++;
		}
		char end = *p;
		*p = 0;
		if (n == 0) {
			if (strlen(start) >= sizeof out->word)
				return -1;
			strcpy(out->word, start);
		} else if (n <= 2) {
			out->arg[n - 1] = start;
		} else {
			return -1;
		}
		n++;
		if (end == '"')
			p++;
		else if (end)
			p++;
		if (end == ')')
			break;
	}
	out->count = n - 1;
	return n > 0 ? 0 : -1;
}

static int number(const char *text, unsigned long long *out)
{
	char *end;

	if (!text || !isdigit((unsigned char)*text))
		return -1;
	*out = strtoull(text, &end, 10);
	return *end ? -1 : 0;
}

static void put_hex(const uint8_t *bytes, size_t length);

static void hex(const char *name, const uint8_t *bytes, size_t length)
{
	printf("(%s ", name);
	put_hex(bytes, length);
	printf(")\n");
}

static int unhex(const char *text, uint8_t **out, size_t *length)
{
	size_t n = strlen(text);

	if (n % 2)
		return -1;
	uint8_t *bytes = malloc(n / 2 + 1);
	if (!bytes)
		return -1;
	for (size_t i = 0; i < n / 2; i++) {
		int hi = isxdigit((unsigned char)text[2 * i]) ? 0 : -1;
		int lo = isxdigit((unsigned char)text[2 * i + 1]) ? 0 : -1;
		if (hi < 0 || lo < 0) {
			free(bytes);
			return -1;
		}
		char pair[3] = {text[2 * i], text[2 * i + 1], 0};
		bytes[i] = (uint8_t)strtoul(pair, NULL, 16);
	}
	*out = bytes;
	*length = n / 2;
	return 0;
}

/* An error reply: the reason with its quotes and backslashes made safe. */
static void put_text(const char *text);

static void error(const char *why)
{
	printf("(error ");
	put_text(why);
	printf(")\n");
}

/* The reply to an advance: (ok N), or (refused "why" (cycles N)). */
static void advanced(nes *m, int ran, const char *why)
{
	if (ran >= 0) {
		printf("(ok %d)\n", ran);
		return;
	}
	printf("(refused ");
	put_text(why);
	printf(" (cycles %llu))\n", (unsigned long long)nes_cycles(m));
}

static void put_cpu(nes *m)
{
	nes_cpu_state c;
	nes_cpu(m, &c);
	printf("(cpu (pc %u) (a %u) (x %u) (y %u) (s %u) (p %u) (cycles %llu))",
	       c.pc, c.a, c.x, c.y, c.s, c.p, (unsigned long long)c.cycles);
}

static void put_ppu(nes *m)
{
	nes_ppu_state p;
	nes_ppu(m, &p);
	printf("(ppu (ctrl %u) (mask %u) (status %u) (oam-addr %u) (v %u) (t %u) (x %u) (w %u)"
	       " (scanline %d) (dot %d))", p.ctrl, p.mask, p.status, p.oam_addr,
	       p.v, p.t, p.x, p.w, p.scanline, p.dot);
}

static void put_header(nes *m)
{
	const nes_header *h = nes_header_of(m);
	printf("(header (mapper %u) (prg-banks %u) (chr-banks %u) (prg-ram %u) (mirroring %d)"
	       " (battery %d) (trainer %d) (nes2 %d))", h->mapper, h->prg_banks,
	       h->chr_banks, h->prg_ram_bytes, h->mirroring, h->battery, h->trainer, h->nes2);
}

static void put_text(const char *text)
{
	putchar('"');
	for (const char *p = text; *p; p++) {
		if (*p == '"' || *p == '\\')
			putchar('\\');
		putchar(isprint((unsigned char)*p) ? *p : '?');
	}
	putchar('"');
}

static void put_pins(const nes_pins *pins)
{
	printf("(pins (ram-fill %d) (no-open-bus %d) (refuse-undocumented %d) (refuse-decimal %d)"
	       " (no-frame-irq %d) (bus-conflicts %d) (note ", pins->ram_fill, pins->no_open_bus,
	       pins->refuse_undocumented, pins->refuse_decimal, pins->no_frame_irq,
	       pins->bus_conflicts);
	put_text(pins->note);
	printf("))");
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

static const char *kind_name(uint8_t kind)
{
	switch (kind) {
	case NES_WRITE:       return "write";
	case NES_READ_DUMMY:  return "read-dummy";
	case NES_WRITE_DUMMY: return "write-dummy";
	default:              return "read";
	}
}

static uint8_t *read_file(const char *path, size_t *length)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	size_t cap = 1u << 16, n = 0;
	uint8_t *data = malloc(cap);
	while (data) {
		size_t got = fread(data + n, 1, cap - n, f);
		n += got;
		if (n < cap)
			break;
		if (cap >= (64u << 20)) {      /* no NES image is this large */
			free(data);
			data = NULL;
			break;
		}
		uint8_t *grown = realloc(data, cap * 2);
		if (!grown) {
			free(data);
			data = NULL;
			break;
		}
		data = grown;
		cap *= 2;
	}
	fclose(f);
	*length = n;
	return data;
}

static const nes_pins *pins_got;

/* One request answered; returns 1 to stop. */
static int answer(nes *m, request *r)
{
	char why[256] = "";
	unsigned long long a = 0, b = 0;
	static uint8_t block[256 * 240];

	if (!strcmp(r->word, "quit"))
		return 1;
	if (!strcmp(r->word, "step") || !strcmp(r->word, "frame")) {
		int ran = r->word[0] == 's' ? nes_step(m, why, sizeof why) : nes_frame(m, why, sizeof why);
		advanced(m, ran, why);
	} else if (!strcmp(r->word, "run-to")) {
		if (number(r->arg[0], &a) < 0)
			return error("run-to wants a cycle"), 0;
		advanced(m, nes_run_to(m, a, why, sizeof why), why);
	} else if (!strcmp(r->word, "frame-state")) {
		printf("(frame-state (cycles %llu) (nmi %s) ", (unsigned long long)nes_cycles(m),
		       nes_nmi_delivered(m) ? "T" : "NIL");
		put_cpu(m);
		nes_cpu_ram(m, block);
		printf(" (ram ");
		put_hex(block, 2048);
		nes_prg_ram(m, block);
		printf(") (prg-ram ");
		put_hex(block, 8192);
		printf(") ");
		put_ppu(m);
		printf(" (mapper ");
		put_hex(block, nes_mapper_regs(m, block, 64));
		printf("))\n");
	} else if (!strcmp(r->word, "input")) {
		if (number(r->arg[0], &a) < 0 || number(r->arg[1], &b) < 0 || a > 1 || b > 255)
			return error("input wants a port 0-1 and buttons 0-255"), 0;
		nes_input(m, (unsigned)a, (uint8_t)b);
		printf("(ok 0)\n");
	} else if (!strcmp(r->word, "cpu")) {
		put_cpu(m);
		putchar('\n');
	} else if (!strcmp(r->word, "ppu")) {
		put_ppu(m);
		putchar('\n');
	} else if (!strcmp(r->word, "ram")) {
		nes_cpu_ram(m, block);
		hex("ram", block, 2048);
	} else if (!strcmp(r->word, "prg-ram")) {
		nes_prg_ram(m, block);
		hex("prg-ram", block, 8192);
	} else if (!strcmp(r->word, "palette")) {
		nes_palette(m, block);
		hex("palette", block, 32);
	} else if (!strcmp(r->word, "oam")) {
		nes_oam(m, block);
		hex("oam", block, 256);
	} else if (!strcmp(r->word, "chr-ram")) {
		hex("chr-ram", block, nes_chr_ram(m, block, 8192));
	} else if (!strcmp(r->word, "framebuffer")) {
		nes_framebuffer(m, block);
		hex("framebuffer", block, 256 * 240);
	} else if (!strcmp(r->word, "nametables")) {
		if (r->arg[0] && !strcmp(r->arg[0], "logical")) {
			nes_nametables_logical(m, block);
			hex("nametables", block, 4096);
		} else if (r->arg[0] && !strcmp(r->arg[0], "physical")) {
			nes_nametables_physical(m, block);
			hex("nametables", block, 2048);
		} else {
			error("nametables wants logical or physical");
		}
	} else if (!strcmp(r->word, "mapper")) {
		hex("mapper", block, nes_mapper_regs(m, block, 64));
	} else if (!strcmp(r->word, "prg-bank")) {
		if (number(r->arg[0], &a) < 0 || a > 0xffff)
			return error("prg-bank wants an address 0-65535"), 0;
		unsigned bank = nes_prg_bank(m, (uint16_t)a);
		if (bank == NES_NO_BANK)
			printf("(prg-bank none)\n");
		else
			printf("(prg-bank %u)\n", bank);
	} else if (!strcmp(r->word, "log")) {
		int on = r->arg[0] && !strcmp(r->arg[0], "on");
		if (!on && !(r->arg[0] && !strcmp(r->arg[0], "off")))
			return error("log wants on or off"), 0;
		nes_log_accesses(m, on);
		printf("(ok 0)\n");
	} else if (!strcmp(r->word, "drain")) {
		static nes_access log[4096];
		size_t n;
		printf("(accesses (dropped %llu)", (unsigned long long)nes_log_dropped(m));
		while ((n = nes_log_drain(m, log, sizeof log / sizeof log[0])) > 0)
			for (size_t i = 0; i < n; i++)
				printf(" (%u %u %u %s)", log[i].pc, log[i].address, log[i].value,
				       kind_name(log[i].kind));
		printf(")\n");
	} else if (!strcmp(r->word, "apu")) {
		static nes_apu_write w[4096];
		size_t n;
		printf("(apu");
		while ((n = nes_apu_log(m, w, sizeof w / sizeof w[0])) > 0)
			for (size_t i = 0; i < n; i++)
				printf(" (%u %u)", w[i].reg, w[i].value);
		printf(")\n");
	} else if (!strcmp(r->word, "save")) {
		size_t n = nes_state_size(m);
		uint8_t *blob = malloc(n);
		if (!blob)
			return error("out of memory"), 0;
		nes_save(m, blob);
		hex("state", blob, n);
		free(blob);
	} else if (!strcmp(r->word, "load")) {
		uint8_t *blob;
		size_t n;
		if (!r->arg[0] || unhex(r->arg[0], &blob, &n) < 0)
			return error("load wants a hex string"), 0;
		if (nes_load(m, blob, n, why, sizeof why) < 0)
			error(why);
		else
			printf("(ok 0)\n");
		free(blob);
	} else if (!strcmp(r->word, "cycles")) {
		printf("(cycles %llu)\n", (unsigned long long)nes_cycles(m));
	} else if (!strcmp(r->word, "nmi")) {
		printf("(nmi %s)\n", nes_nmi_delivered(m) ? "T" : "NIL");
	} else if (!strcmp(r->word, "header")) {
		put_header(m);
		putchar('\n');
	} else if (!strcmp(r->word, "pins")) {
		put_pins(pins_got);
		putchar('\n');
	} else if (!strcmp(r->word, "version")) {
		printf("(version ");
		put_text(nes_version());
		printf(")\n");
	} else {
		error("unknown request");
	}
	return 0;
}

/* The game on a window until it is closed or `frames` have run (0: no
 * limit); the last picture written to `screenshot` where given. */
/*
 * A battery cartridge's save, when played: its save RAM kept in GAME.sav
 * beside GAME.nes, as emulators keep it, so a game saved in one run is
 * there in the next. Read at the start; written when it has changed, every
 * few seconds and at the end, through a temporary file renamed over it.
 * A file of another size is left alone and nothing is written over it.
 */
typedef struct battery {
	char    *path;              /* NULL: no battery, or not to be written */
	uint8_t  last[65536];
	size_t   length;
} battery;

static void battery_open(nes *m, const char *rom, battery *b)
{
	b->path = NULL;
	b->length = nes_save_ram(m, b->last, sizeof b->last);
	if (b->length == 0 || b->length > sizeof b->last)
		return;
	size_t n = strlen(rom);
	const char *slash = strrchr(rom, '/');
	const char *dot = strrchr(rom, '.');
	if (dot && (!slash || dot > slash))
		n = (size_t)(dot - rom);
	if (!(b->path = malloc(n + 5)))
		return;
	memcpy(b->path, rom, n);
	memcpy(b->path + n, ".sav", 5);

	size_t got;
	uint8_t *saved = read_file(b->path, &got);
	if (!saved)
		return;          /* none yet: the cartridge's RAM as it powered on */
	if (got != b->length || nes_set_save_ram(m, saved, got) != 0) {
		fprintf(stderr, "hull-nes: %s is %zu bytes, the cartridge keeps %zu: "
		        "not loaded, and not written over\n", b->path, got, b->length);
		free(b->path);
		b->path = NULL;
	} else {
		memcpy(b->last, saved, got);
	}
	free(saved);
}

static int battery_write(nes *m, battery *b)
{
	static uint8_t now[65536];
	if (!b->path || nes_save_ram(m, now, sizeof now) != b->length ||
	    !memcmp(now, b->last, b->length))
		return 0;
	size_t n = strlen(b->path);
	char *temporary = malloc(n + 5);
	if (!temporary)
		return -1;
	memcpy(temporary, b->path, n);
	memcpy(temporary + n, ".new", 5);
	FILE *f = fopen(temporary, "wb");
	int ok = f && fwrite(now, 1, b->length, f) == b->length;
	if (f && fclose(f) != 0)
		ok = 0;
	if (ok && rename(temporary, b->path) != 0)
		ok = 0;
	if (!ok) {
		fprintf(stderr, "hull-nes: cannot write %s\n", b->path);
		remove(temporary);
	} else {
		memcpy(b->last, now, b->length);
	}
	free(temporary);
	return ok ? 0 : -1;
}

/* --view and --sound (play/serve.h): a viewer's bytes are pad 1's
 * buttons as it holds them, the last byte the one that counts; a viewer
 * that goes lets go of its own. */
enum { FRAME_BYTES = 256 * 240 * 3 };

static const char view_header[] = "hull-nes view 2 256 240 rgb\n";
static const char sound_header[] = "hull-nes sound 2 48000 2 s16le\n";

static uint8_t viewers_held[PLAY_CLIENTS];
static uint8_t viewers_tapped;      /* pressed since the last frame, let go or not */

static void viewer_input(void *context, int i, const uint8_t *bytes, size_t length)
{
	(void)context;
	viewers_held[i] = bytes[length - 1];
	for (size_t k = 0; k < length; k++)
		viewers_tapped |= bytes[k];
}

/* Pad 1 for this frame, as the viewers have it. */
static uint8_t viewers_pad(void)
{
	static const uint16_t pairs[2] = { NES_UP | NES_DOWN, NES_LEFT | NES_RIGHT };
	uint16_t held = 0, tapped = viewers_tapped;

	for (int i = 0; i < PLAY_CLIENTS; i++)
		held |= viewers_held[i];
	viewers_tapped = 0;
	return (uint8_t)play_pad(held, tapped, pairs);
}

static void viewer_gone(void *context, int i)
{
	(void)context;
	viewers_held[i] = 0;
}

/* --- the machine's state in a file: hull snapshot's ----------------------- */

static nes *controlled;

/* Written whole by a rename: 0, or -1 with `why`. */
static int write_state_file(nes *m, const char *path, char *why, size_t cap)
{
	size_t   n = nes_state_size(m);
	uint8_t *blob = malloc(n);
	char     temporary[4400];
	FILE    *f;
	int      ok;

	if (blob == NULL || strlen(path) > sizeof temporary - 5) {
		snprintf(why, cap, blob == NULL ? "out of memory" : "the state's path is too long");
		free(blob);
		return -1;
	}
	nes_save(m, blob);
	snprintf(temporary, sizeof temporary, "%s.new", path);
	f  = fopen(temporary, "wb");
	ok = f && fwrite(blob, 1, n, f) == n;
	if (f && fclose(f) != 0)
		ok = 0;
	if (ok && rename(temporary, path) != 0)
		ok = 0;
	free(blob);
	if (!ok) {
		snprintf(why, cap, "%s cannot be written: %s", path, strerror(errno));
		remove(temporary);
		return -1;
	}
	fprintf(stderr, "hull-nes: the machine's state written to %s, %zu bytes\n", path, n);
	return 0;
}

static int read_state_file(nes *m, const char *path, char *why, size_t cap)
{
	size_t   n;
	uint8_t *blob = read_file(path, &n);
	char     refused[256];

	if (!blob) {
		snprintf(why, cap, "%s cannot be read: %s", path, strerror(errno));
		return -1;
	}
	if (nes_load(m, blob, n, refused, sizeof refused) < 0) {
		snprintf(why, cap, "%s is not a state of this machine's: %s", path, refused);
		free(blob);
		return -1;
	}
	free(blob);
	fprintf(stderr, "hull-nes: the machine's state read from %s, %zu bytes\n", path, n);
	return 0;
}

static void control_answer(void *context, const char *line, char *reply, size_t cap)
{
	char        path[4200];
	char        why[4400];
	const char *open = strchr(line, '"'), *close = open ? strchr(open + 1, '"') : NULL;
	int         save = !strncmp(line, "(save-to ", 9), load = !strncmp(line, "(load-from ", 11);

	(void)context;
	if ((!save && !load) || !close || (size_t)(close - open - 1) >= sizeof path) {
		snprintf(reply, cap, "(error \"the requests are (save-to \\\"PATH\\\") and (load-from \\\"PATH\\\")\")");
		return;
	}
	snprintf(path, sizeof path, "%.*s", (int)(close - open - 1), open + 1);
	if ((save ? write_state_file(controlled, path, why, sizeof why)
	          : read_state_file(controlled, path, why, sizeof why)) == 0) {
		snprintf(reply, cap, "(ok)");
	} else {
		for (char *q = why; *q; q++)
			if (*q == '"' || *q == '\\')
				*q = '\'';
		snprintf(reply, cap, "(error \"%s\")", why);
		fprintf(stderr, "hull-nes: %s\n", why);
	}
}

static int play(nes *m, long frames, const char *screenshot, battery *save, const char *view,
                const char *sound, const char *control)
{
	static play_control controls;
	uint64_t            played = 0;

	controlled = m;
	play_control_open(&controls, "hull-nes", control);
	static uint8_t rgb[FRAME_BYTES];
	static play_view  views;
	static play_sound sounds;

	/* A socket that cannot be served costs the views, not the game. */
	play_sound_open(&sounds, "hull-nes", sound, sound_header);
	play_view_open(&views, "hull-nes", view, view_header, FRAME_BYTES);
	views.input = viewer_input;
	views.gone = viewer_gone;
	static uint32_t picture[256 * 240];
	static int16_t  samples[2 * 48000];
	char why[256];

	if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) {
		fprintf(stderr, "hull-nes: no screen: %s\n", SDL_GetError());
		return 1;
	}
	SDL_Window *window = SDL_CreateWindow("hull-nes", SDL_WINDOWPOS_UNDEFINED,
	                                      SDL_WINDOWPOS_UNDEFINED, 256 * 3, 240 * 3,
	                                      SDL_WINDOW_RESIZABLE);
	SDL_Renderer *renderer = window ? SDL_CreateRenderer(window, -1, 0) : NULL;
	SDL_Texture *texture = renderer ? SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888,
	                                                    SDL_TEXTUREACCESS_STREAMING, 256, 240)
	                                : NULL;
	if (!texture) {
		fprintf(stderr, "hull-nes: no window: %s\n", SDL_GetError());
		SDL_Quit();
		return 1;
	}
	SDL_RenderSetLogicalSize(renderer, 256, 240);
	/* Run unseen, as under a viewer, the window is SDL's dummy: nothing is
	 * drawn on it, which took half of each frame, and slept as a screen's
	 * refresh would, with the frame's keys already read. */
	const int seen = strcmp(SDL_GetCurrentVideoDriver(), "dummy") != 0;

	/* Sound where a device opens, the core's 48 kHz stereo mix queued a
	 * frame at a time; with none the game plays on silent. */
	SDL_AudioDeviceID speaker = 0;
	if (SDL_InitSubSystem(SDL_INIT_AUDIO) == 0) {
		SDL_AudioSpec want, have;
		SDL_zero(want);
		want.freq = 48000;
		want.format = AUDIO_S16SYS;
		want.channels = 2;
		want.samples = 1024;
		speaker = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
	}
	if (speaker || sounds.listener >= 0)
		nes_audio(m, 1);
	if (speaker) {
		SDL_PauseAudioDevice(speaker, 0);
	} else {
		fprintf(stderr, "hull-nes: no sound: %s\n", SDL_GetError());
	}

	/* NTSC: 39,375,000 / 655,171 frames a second, about 60.0988. */
	const double period = 655171.0 / 39375000.0;
	double frequency = (double)SDL_GetPerformanceFrequency();
	double next = (double)SDL_GetPerformanceCounter() / frequency;
	int status = 0;
	long count = 0;
	for (int running = 1; running && (frames <= 0 || count < frames); count++) {
		SDL_Event event;
		while (SDL_PollEvent(&event))
			if (event.type == SDL_QUIT)
				running = 0;
		const Uint8 *keys = SDL_GetKeyboardState(NULL);
		uint8_t held = (uint8_t)((keys[SDL_SCANCODE_X] ? NES_A : 0) | (keys[SDL_SCANCODE_Z] ? NES_B : 0)
		                         | (keys[SDL_SCANCODE_RSHIFT] ? NES_SELECT : 0)
		                         | (keys[SDL_SCANCODE_RETURN] ? NES_START : 0)
		                         | (keys[SDL_SCANCODE_UP] ? NES_UP : 0)
		                         | (keys[SDL_SCANCODE_DOWN] ? NES_DOWN : 0)
		                         | (keys[SDL_SCANCODE_LEFT] ? NES_LEFT : 0)
		                         | (keys[SDL_SCANCODE_RIGHT] ? NES_RIGHT : 0));
		nes_input_now(m, 0, (uint8_t)(held | viewers_pad()));
		play_control_poll(&controls, control_answer, NULL);
		if (nes_frame(m, why, sizeof why) < 0) {
			fprintf(stderr, "hull-nes: the machine stopped: %s\n", why);
			status = 1;
			break;
		}
		nes_picture(m, picture);
		played++;      /* the streams' clock: a picture and its sound share it */
		if (views.listener >= 0) {
			for (size_t i = 0; i < 256 * 240; i++) {
				rgb[3 * i]     = (uint8_t)(picture[i] >> 16);
				rgb[3 * i + 1] = (uint8_t)(picture[i] >> 8);
				rgb[3 * i + 2] = (uint8_t)picture[i];
			}
			play_view_frame(&views, rgb, played);
		}
		if (count % 300 == 299)       /* about five seconds */
			battery_write(m, save);
		size_t n = 0;
		if (speaker || sounds.listener >= 0) {
			n = nes_audio_drain(m, samples, sizeof samples / sizeof samples[0]);
			play_sound_frame(&sounds, samples, n, played);
		}
		if (speaker) {
			/* Behind by more than a fifth of a second: drop, not lag. */
			if (SDL_GetQueuedAudioSize(speaker) < 48000u * 4u / 5u)
				SDL_QueueAudio(speaker, samples, (Uint32)(n * sizeof samples[0]));
		}
		if (seen) {
			SDL_UpdateTexture(texture, NULL, picture, 256 * (int)sizeof picture[0]);
			SDL_RenderClear(renderer);
			SDL_RenderCopy(renderer, texture, NULL, NULL);
			SDL_RenderPresent(renderer);
		}
		next += period;
		double now = (double)SDL_GetPerformanceCounter() / frequency;
		if (next > now)
			play_view_wait(&views, next - now);
		else if (now - next > 0.25)
			next = now;      /* fallen behind: start the pacing again */
	}
	if (battery_write(m, save) != 0)
		status = 1;
	play_view_close(&views);
	play_sound_close(&sounds);
	play_control_close(&controls);
	if (screenshot) {
		FILE *f = fopen(screenshot, "wb");
		if (!f) {
			fprintf(stderr, "hull-nes: cannot write %s\n", screenshot);
			status = 1;
		} else {
			fprintf(f, "P6\n256 240\n255\n");
			for (size_t i = 0; i < 256 * 240; i++) {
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
	fprintf(stderr, "usage: hull-nes [--ram zero|ff] [--open-bus] [--undocumented] [--decimal]\n"
	                "                [--frame-irq] [--bus-conflicts on|off] ROM\n"
	                "       hull-nes --window [--frames N] [--screenshot PATH] [--view SOCKET] [--sound SOCKET]\n"
	                "                [--control SOCKET] [--resume STATE]\n"
	                "                [flags] ROM\n"
	                "requests on stdin, one per line; see nes/main.c\n");
	return 2;
}

int main(int argc, char **argv)
{
	char why[256];
	nes_pins want, got;
	size_t length;
	int i;

	int window = 0;
	long frames = 0;
	const char *screenshot = NULL;
	const char *view = NULL;
	const char *sound = NULL;
	const char *control = NULL;
	const char *resume = NULL;

	nes_pins_default(&want);
	for (i = 1; i < argc && argv[i][0] == '-'; i++) {
		const char *flag = argv[i];
		if (!strcmp(flag, "--version")) {
			printf("%s\n", nes_version());
			return 0;
		} else if (!strcmp(flag, "--ram") && i + 1 < argc) {
			const char *fill = argv[++i];
			if (!strcmp(fill, "zero"))
				want.ram_fill = 0x00;
			else if (!strcmp(fill, "ff"))
				want.ram_fill = 0xff;
			else
				want.ram_fill = -1;      /* nes_new says why */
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
		} else if (!strcmp(flag, "--open-bus")) {
			want.no_open_bus = 0;
		} else if (!strcmp(flag, "--undocumented")) {
			want.refuse_undocumented = 0;
		} else if (!strcmp(flag, "--decimal")) {
			want.refuse_decimal = 0;
		} else if (!strcmp(flag, "--frame-irq")) {
			want.no_frame_irq = 0;
		} else if (!strcmp(flag, "--bus-conflicts") && i + 1 < argc) {
			const char *on = argv[++i];
			if (strcmp(on, "on") && strcmp(on, "off"))
				return usage();
			want.bus_conflicts = !strcmp(on, "on");
		} else {
			return usage();
		}
	}
	if (i != argc - 1)
		return usage();

	uint8_t *rom = read_file(argv[i], &length);
	if (!rom) {
		snprintf(why, sizeof why, "cannot read %s", argv[i]);
		error(why);
		return 1;
	}
	nes *m = nes_new(rom, length, &want, &got, why, sizeof why);
	free(rom);
	if (!m) {
		error(why);
		return 1;
	}
	if (window) {
		static battery save;
		battery_open(m, argv[i], &save);
		/* A state to start from, hull stop --save's: loaded, then gone. */
		if (resume) {
			if (read_state_file(m, resume, why, sizeof why) != 0) {
				fprintf(stderr, "hull-nes: the saved state cannot be resumed: %s; `hull snapshot "
				        "delete FILE hull-saved` discards it\n", why);
				nes_free(m);
				return 1;
			}
			if (unlink(resume) != 0)
				fprintf(stderr, "hull-nes: %s was resumed and cannot be removed: %s\n", resume,
				        strerror(errno));
			else
				fprintf(stderr, "hull-nes: resumed from %s, which is spent\n", resume);
		}
		int status = play(m, frames, screenshot, &save, view, sound, control);
		free(save.path);
		nes_free(m);
		return status;
	}
	pins_got = &got;
	printf("(ready (version ");
	put_text(nes_version());
	printf(") ");
	put_header(m);
	putchar(' ');
	put_pins(&got);
	printf(")\n");
	fflush(stdout);

	char  *line = NULL;
	size_t cap = 0;
	request r;
	while (getline(&line, &cap, stdin) > 0) {
		if (parse(line, &r) < 0)
			error("not a request");
		else if (answer(m, &r))
			break;
		fflush(stdout);
	}
	free(line);
	nes_free(m);
	return 0;
}
