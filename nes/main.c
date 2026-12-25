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
#include "../play/request.h"
#include "../play/serve.h"
#include "../play/window.h"

/* The reply to an advance: (ok N), or (refused "why" (cycles N)). */
static void advanced(nes *m, int ran, const char *why)
{
	if (ran >= 0) {
		printf("(ok %d)\n", ran);
		return;
	}
	printf("(refused ");
	play_put_text(why);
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

static void put_pins(const nes_pins *pins)
{
	printf("(pins (ram-fill %d) (no-open-bus %d) (refuse-undocumented %d) (refuse-decimal %d)"
	       " (no-frame-irq %d) (bus-conflicts %d) (note ", pins->ram_fill, pins->no_open_bus,
	       pins->refuse_undocumented, pins->refuse_decimal, pins->no_frame_irq,
	       pins->bus_conflicts);
	play_put_text(pins->note);
	printf("))");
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

static const nes_pins *pins_got;

/* One request answered; returns 1 to stop. */
static int answer(nes *m, play_request *r)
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
		if (play_number(r->arg[0], &a) < 0)
			return play_error("run-to wants a cycle"), 0;
		advanced(m, nes_run_to(m, a, why, sizeof why), why);
	} else if (!strcmp(r->word, "frame-state")) {
		printf("(frame-state (cycles %llu) (nmi %s) ", (unsigned long long)nes_cycles(m),
		       nes_nmi_delivered(m) ? "T" : "NIL");
		put_cpu(m);
		nes_cpu_ram(m, block);
		printf(" (ram ");
		play_put_hex(block, 2048);
		nes_prg_ram(m, block);
		printf(") (prg-ram ");
		play_put_hex(block, 8192);
		printf(") ");
		put_ppu(m);
		printf(" (mapper ");
		play_put_hex(block, nes_mapper_regs(m, block, 64));
		printf("))\n");
	} else if (!strcmp(r->word, "input")) {
		if (play_number(r->arg[0], &a) < 0 || play_number(r->arg[1], &b) < 0 || a > 1 || b > 255)
			return play_error("input wants a port 0-1 and buttons 0-255"), 0;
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
		play_hex_reply("ram", block, 2048);
	} else if (!strcmp(r->word, "prg-ram")) {
		nes_prg_ram(m, block);
		play_hex_reply("prg-ram", block, 8192);
	} else if (!strcmp(r->word, "palette")) {
		nes_palette(m, block);
		play_hex_reply("palette", block, 32);
	} else if (!strcmp(r->word, "oam")) {
		nes_oam(m, block);
		play_hex_reply("oam", block, 256);
	} else if (!strcmp(r->word, "chr-ram")) {
		play_hex_reply("chr-ram", block, nes_chr_ram(m, block, 8192));
	} else if (!strcmp(r->word, "framebuffer")) {
		nes_framebuffer(m, block);
		play_hex_reply("framebuffer", block, 256 * 240);
	} else if (!strcmp(r->word, "nametables")) {
		if (r->arg[0] && !strcmp(r->arg[0], "logical")) {
			nes_nametables_logical(m, block);
			play_hex_reply("nametables", block, 4096);
		} else if (r->arg[0] && !strcmp(r->arg[0], "physical")) {
			nes_nametables_physical(m, block);
			play_hex_reply("nametables", block, 2048);
		} else {
			play_error("nametables wants logical or physical");
		}
	} else if (!strcmp(r->word, "mapper")) {
		play_hex_reply("mapper", block, nes_mapper_regs(m, block, 64));
	} else if (!strcmp(r->word, "prg-bank")) {
		if (play_number(r->arg[0], &a) < 0 || a > 0xffff)
			return play_error("prg-bank wants an address 0-65535"), 0;
		unsigned bank = nes_prg_bank(m, (uint16_t)a);
		if (bank == NES_NO_BANK)
			printf("(prg-bank none)\n");
		else
			printf("(prg-bank %u)\n", bank);
	} else if (!strcmp(r->word, "log")) {
		int on = r->arg[0] && !strcmp(r->arg[0], "on");
		if (!on && !(r->arg[0] && !strcmp(r->arg[0], "off")))
			return play_error("log wants on or off"), 0;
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
			return play_error("out of memory"), 0;
		nes_save(m, blob);
		play_hex_reply("state", blob, n);
		free(blob);
	} else if (!strcmp(r->word, "load")) {
		uint8_t *blob;
		size_t n;
		if (!r->arg[0] || play_unhex(r->arg[0], &blob, &n) < 0)
			return play_error("load wants a hex string"), 0;
		if (nes_load(m, blob, n, why, sizeof why) < 0)
			play_error(why);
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
		play_put_text(nes_version());
		printf(")\n");
	} else {
		play_error("unknown request");
	}
	return 0;
}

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
	uint8_t *saved = play_read_file(b->path, &got, (size_t)64 << 20);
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

/* --- played: play/window.h's machine ------------------------------------ */

static battery *played_battery;

static int machine_frame(void *machine, char *why, size_t cap)
{
	return nes_frame(machine, why, cap);
}

static void machine_picture(void *machine, uint32_t *out)
{
	nes_picture(machine, out);
}

/* Pad 1: the keyboard's -- the arrows, X for A, Z for B, Enter Start,
 * Right Shift Select -- held with the viewers'. */
static void machine_input(void *machine, const uint8_t *keys)
{
	uint8_t held = (uint8_t)((keys[SDL_SCANCODE_X] ? NES_A : 0) | (keys[SDL_SCANCODE_Z] ? NES_B : 0)
	                         | (keys[SDL_SCANCODE_RSHIFT] ? NES_SELECT : 0)
	                         | (keys[SDL_SCANCODE_RETURN] ? NES_START : 0)
	                         | (keys[SDL_SCANCODE_UP] ? NES_UP : 0)
	                         | (keys[SDL_SCANCODE_DOWN] ? NES_DOWN : 0)
	                         | (keys[SDL_SCANCODE_LEFT] ? NES_LEFT : 0)
	                         | (keys[SDL_SCANCODE_RIGHT] ? NES_RIGHT : 0));
	nes_input_now(machine, 0, (uint8_t)(held | viewers_pad()));
}

static void machine_audio(void *machine, int on)
{
	nes_audio(machine, on);
}

static size_t machine_audio_drain(void *machine, int16_t *out, size_t cap)
{
	return nes_audio_drain(machine, out, cap);
}

static int machine_battery_write(void *machine)
{
	return battery_write(machine, played_battery);
}

static size_t machine_state_size(void *machine)
{
	return nes_state_size(machine);
}

static void machine_save(void *machine, void *blob)
{
	nes_save(machine, blob);
}

static int machine_load(void *machine, const void *blob, size_t length, char *why, size_t cap)
{
	return nes_load(machine, blob, length, why, cap);
}

/* NTSC: 39,375,000 / 655,171 frames a second, about 60.0988. */
static play_machine played = {
	.program = "hull-nes", .period = 655171.0 / 39375000.0, .width = 256, .height = 240, .scale = 3,
	.view_header = view_header, .view_width = 256, .view_height = 240, .sound_header = sound_header,
	.frame = machine_frame, .picture = machine_picture, .input = machine_input,
	.view_input = viewer_input, .view_gone = viewer_gone, .audio = machine_audio,
	.audio_drain = machine_audio_drain, .battery_write = machine_battery_write,
	.state_size = machine_state_size, .save = machine_save, .load = machine_load,
};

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

	uint8_t *rom = play_read_file(argv[i], &length, (size_t)64 << 20);
	if (!rom) {
		snprintf(why, sizeof why, "cannot read %s", argv[i]);
		play_error(why);
		return 1;
	}
	nes *m = nes_new(rom, length, &want, &got, why, sizeof why);
	free(rom);
	if (!m) {
		play_error(why);
		return 1;
	}
	if (window) {
		static battery save;
		played.machine = m;
		battery_open(m, argv[i], &save);
		/* A state to start from, hull stop --save's: loaded, then gone. */
		if (resume) {
			if (play_read_state(&played, resume, why, sizeof why) != 0) {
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
		played_battery = &save;
		int status = play_window(&played, frames, screenshot, view, sound, control);
		free(save.path);
		nes_free(m);
		return status;
	}
	pins_got = &got;
	printf("(ready (version ");
	play_put_text(nes_version());
	printf(") ");
	put_header(m);
	putchar(' ');
	put_pins(&got);
	printf(")\n");
	fflush(stdout);

	char  *line = NULL;
	size_t cap = 0;
	play_request r;
	while (getline(&line, &cap, stdin) > 0) {
		/* hull-nes's requests take two arguments at most, none a list. */
		if (play_parse(line, &r) < 0 || r.count > 2 || r.list[0] || r.list[1])
			play_error("not a request");
		else if (answer(m, &r))
			break;
		fflush(stdout);
	}
	free(line);
	nes_free(m);
	return 0;
}
