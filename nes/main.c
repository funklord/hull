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
 *   hull-nes --window [--frames N] [--screenshot PATH] [pin flags] ROM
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
 * reads one line, "hull-nes view 1 256 240 rgb", then whole frames of
 * 256 x 240 x 3 bytes, a frame the same as the last sent not sent again
 * and a frame dropped rather than queued for a viewer still reading the
 * last. Each byte a viewer writes is pad 1's buttons as it holds them
 * (NES_A ... NES_RIGHT), held with the keyboard's and other viewers';
 * its buttons are let go when it disconnects.
 *
 * --sound SOCKET serves the game's sound likewise (`hull exec ID --
 * sound`): a line, "hull-nes sound 1 48000 2 s16le", then the samples as
 * each frame mixes them, stereo, 16-bit little-endian. A listener still
 * taking the last frame's misses this one's whole, never part of a
 * sample. Nothing it writes is read.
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

/* --view's viewers. */
enum { VIEWERS = 8, FRAME_BYTES = 256 * 240 * 3 };

typedef struct viewer {
	int     fd;                 /* -1: a free slot */
	uint8_t held;               /* its pad 1 buttons */
	size_t  sent;               /* of the frame under way; FRAME_BYTES: none */
	size_t  header;             /* of the header line, still to send */
} viewer;

static const char view_header[] = "hull-nes view 1 256 240 rgb\n";

static int view_listen(const char *path)
{
	struct sockaddr_un at;
	struct stat        st;
	int                fd;

	if (strlen(path) >= sizeof at.sun_path) {
		fprintf(stderr, "hull-nes: %s is too long for a socket's path\n", path);
		return -1;
	}
	/* A socket left by a run that was killed; nothing else is removed. */
	if (lstat(path, &st) == 0 && S_ISSOCK(st.st_mode))
		unlink(path);
	memset(&at, 0, sizeof at);
	at.sun_family = AF_UNIX;
	memcpy(at.sun_path, path, strlen(path) + 1);
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0 || bind(fd, (struct sockaddr *)&at, sizeof at) != 0 || listen(fd, VIEWERS) != 0) {
		fprintf(stderr, "hull-nes: cannot serve views at %s: %s\n", path, strerror(errno));
		if (fd >= 0)
			close(fd);
		return -1;
	}
	return fd;
}

/* New viewers taken, what each holds read, and the frame sent on to
 * those that have finished the last. Returns the buttons they hold. */
static uint8_t view_serve(int listener, viewer *v, const uint8_t *rgb, int changed)
{
	uint8_t held = 0;
	int     fd;

	while (listener >= 0 && (fd = accept4(listener, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC)) >= 0) {
		int i = 0;
		while (i < VIEWERS && v[i].fd >= 0)
			i++;
		if (i == VIEWERS) {
			close(fd);
			continue;
		}
		v[i] = (viewer){ fd, 0, 0, sizeof view_header - 1 };
	}
	for (int i = 0; i < VIEWERS; i++) {
		uint8_t in[64];
		ssize_t n;
		int     gone = 0;

		if (v[i].fd < 0)
			continue;
		while ((n = read(v[i].fd, in, sizeof in)) > 0)
			v[i].held = in[n - 1];
		if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR))
			gone = 1;
		while (!gone && v[i].header > 0) {
			n = send(v[i].fd, view_header + sizeof view_header - 1 - v[i].header, v[i].header,
			         MSG_NOSIGNAL);
			if (n > 0)
				v[i].header -= (size_t)n;
			else if (n < 0 && errno != EAGAIN && errno != EINTR)
				gone = 1;
			else
				break;
		}
		/* A new viewer is sent the frame as it stands, changed or not. */
		if (!gone && v[i].header == 0 && v[i].sent == FRAME_BYTES && changed)
			v[i].sent = 0;
		while (!gone && v[i].header == 0 && v[i].sent < FRAME_BYTES) {
			n = send(v[i].fd, rgb + v[i].sent, FRAME_BYTES - v[i].sent, MSG_NOSIGNAL);
			if (n > 0)
				v[i].sent += (size_t)n;
			else if (n < 0 && errno != EAGAIN && errno != EINTR)
				gone = 1;
			else
				break;
		}
		if (gone) {
			close(v[i].fd);
			v[i].fd = -1;
			continue;
		}
		held |= v[i].held;
	}
	return held;
}

/* --sound's listeners: what of a frame's samples one could not take yet. */
typedef struct listener {
	int     fd;                 /* -1: a free slot */
	size_t  header;             /* of the header line, still to send */
	uint8_t rest[8192];
	size_t  resting;
} listener;

static const char sound_header[] = "hull-nes sound 1 48000 2 s16le\n";

static int send_some(int fd, const void *data, size_t length, size_t *sent)
{
	ssize_t n = send(fd, data, length, MSG_NOSIGNAL | MSG_DONTWAIT);

	if (n >= 0) {
		*sent = (size_t)n;
		return 0;
	}
	*sent = 0;
	return errno == EAGAIN || errno == EINTR ? 0 : -1;
}

static void sound_serve(int sounds, listener *l, const int16_t *samples, size_t count)
{
	const uint8_t *bytes = (const uint8_t *)samples;
	const size_t   length = count * sizeof samples[0];
	int            fd;

	while (sounds >= 0 && (fd = accept4(sounds, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC)) >= 0) {
		int i = 0;
		while (i < VIEWERS && l[i].fd >= 0)
			i++;
		if (i == VIEWERS) {
			close(fd);
			continue;
		}
		l[i].fd = fd;
		l[i].header = sizeof sound_header - 1;
		l[i].resting = 0;
	}
	for (int i = 0; i < VIEWERS; i++) {
		size_t sent;
		int    gone = 0;

		if (l[i].fd < 0)
			continue;
		if (l[i].header > 0) {
			gone = send_some(l[i].fd, sound_header + sizeof sound_header - 1 - l[i].header,
			                 l[i].header, &sent) != 0;
			l[i].header -= sent;
		}
		if (!gone && l[i].header == 0 && l[i].resting > 0) {
			gone = send_some(l[i].fd, l[i].rest, l[i].resting, &sent) != 0;
			memmove(l[i].rest, l[i].rest + sent, l[i].resting - sent);
			l[i].resting -= sent;
		}
		/* This frame's, whole, only to one with nothing left over. */
		if (!gone && l[i].header == 0 && l[i].resting == 0 && length > 0) {
			gone = send_some(l[i].fd, bytes, length, &sent) != 0;
			if (!gone && sent < length && length - sent <= sizeof l[i].rest) {
				memcpy(l[i].rest, bytes + sent, length - sent);
				l[i].resting = length - sent;
			} else if (!gone && sent < length) {
				gone = 1;      /* cannot keep the sample whole */
			}
		}
		if (gone) {
			close(l[i].fd);
			l[i].fd = -1;
		}
	}
}

static int play(nes *m, long frames, const char *screenshot, battery *save, const char *view,
                const char *sound)
{
	static uint8_t rgb[FRAME_BYTES], last[FRAME_BYTES];
	static listener hearers[VIEWERS];
	viewer viewers[VIEWERS];
	int    listener = -1;
	int    sounds = -1;

	for (int i = 0; i < VIEWERS; i++) {
		viewers[i].fd = -1;
		hearers[i].fd = -1;
	}
	if (sound && (sounds = view_listen(sound)) < 0)
		sound = NULL;
	/* A socket that cannot be served costs the views, not the game. */
	if (view && (listener = view_listen(view)) < 0)
		view = NULL;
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
	if (speaker || sounds >= 0)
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
	uint8_t viewed = 0;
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
		nes_input(m, 0, (uint8_t)(held | viewed));
		if (nes_frame(m, why, sizeof why) < 0) {
			fprintf(stderr, "hull-nes: the machine stopped: %s\n", why);
			status = 1;
			break;
		}
		nes_picture(m, picture);
		if (listener >= 0) {
			int busy = 0, changed;
			for (size_t i = 0; i < 256 * 240; i++) {
				rgb[3 * i]     = (uint8_t)(picture[i] >> 16);
				rgb[3 * i + 1] = (uint8_t)(picture[i] >> 8);
				rgb[3 * i + 2] = (uint8_t)picture[i];
			}
			/* `last` is what viewers are sent from, so it is not
			 * changed under one still part-way through it: that frame
			 * is dropped and the next compared again. */
			for (int i = 0; i < VIEWERS; i++)
				busy |= viewers[i].fd >= 0 && viewers[i].sent > 0 && viewers[i].sent < FRAME_BYTES;
			changed = !busy && memcmp(rgb, last, sizeof rgb) != 0;
			if (changed)
				memcpy(last, rgb, sizeof rgb);
			viewed = view_serve(listener, viewers, last, changed);
		}
		if (count % 300 == 299)       /* about five seconds */
			battery_write(m, save);
		size_t n = 0;
		if (speaker || sounds >= 0) {
			n = nes_audio_drain(m, samples, sizeof samples / sizeof samples[0]);
			sound_serve(sounds, hearers, samples, n);
		}
		if (speaker) {
			/* Behind by more than a fifth of a second: drop, not lag. */
			if (SDL_GetQueuedAudioSize(speaker) < 48000u * 4u / 5u)
				SDL_QueueAudio(speaker, samples, (Uint32)(n * sizeof samples[0]));
		}
		SDL_UpdateTexture(texture, NULL, picture, 256 * (int)sizeof picture[0]);
		SDL_RenderClear(renderer);
		SDL_RenderCopy(renderer, texture, NULL, NULL);
		SDL_RenderPresent(renderer);
		next += period;
		double now = (double)SDL_GetPerformanceCounter() / frequency;
		if (next > now)
			SDL_Delay((Uint32)((next - now) * 1000.0));
		else if (now - next > 0.25)
			next = now;      /* fallen behind: start the pacing again */
	}
	if (battery_write(m, save) != 0)
		status = 1;
	for (int i = 0; i < VIEWERS; i++)
		if (viewers[i].fd >= 0)
			close(viewers[i].fd);
	if (listener >= 0) {
		close(listener);
		unlink(view);
	}
	for (int i = 0; i < VIEWERS; i++)
		if (hearers[i].fd >= 0)
			close(hearers[i].fd);
	if (sounds >= 0) {
		close(sounds);
		unlink(sound);
	}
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
		int status = play(m, frames, screenshot, &save, view, sound);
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
