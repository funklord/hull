/*
 * nes_conformance_test.c -- nes.h over the vendored core, held to the
 * community's test ROMs rather than to programs written here:
 *
 *   nes_conformance_test nestest ROM LOG
 *       kevtris's nestest in its automated mode (the reset vector pointed
 *       at $C000, as its documentation says to start it), compared with
 *       its reference log instruction by instruction: PC, A, X, Y, P, S
 *       and the cycle count, which the log starts at 7 as nes.h does.
 *   nes_conformance_test blargg ROM
 *       one of blargg's ROMs, which report at $6000: $80 while running,
 *       then the result, 0 for a pass, with text from $6004. Bounded at
 *       sixty emulated seconds.
 *
 * Both run with undocumented opcodes and decimal mode allowed: the
 * question is the core's conformance, not the shim's refusals.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../nes/nes.h"

static uint8_t *read_file(const char *path, size_t *length)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	if (fseek(f, 0, SEEK_END) != 0) {
		fclose(f);
		return NULL;
	}
	long n = ftell(f);
	rewind(f);
	uint8_t *data = n > 0 && n < (16L << 20) ? malloc((size_t)n + 1) : NULL;
	if (data && fread(data, 1, (size_t)n, f) != (size_t)n) {
		free(data);
		data = NULL;
	}
	fclose(f);
	if (data) {
		data[n] = 0;
		*length = (size_t)n;
	}
	return data;
}

static nes *open_machine(const uint8_t *rom, size_t length)
{
	char why[256];
	nes_pins want;

	nes_pins_default(&want);
	want.refuse_undocumented = 0;
	want.refuse_decimal = 0;
	nes *m = nes_new(rom, length, &want, NULL, why, sizeof why);
	if (!m)
		printf("FAIL: the image does not load: %s\n", why);
	return m;
}

/* A field of a nestest.log line, "A:" and the like, as hex; -1 absent. */
static long field(const char *line, const char *name, int base)
{
	const char *at = strstr(line, name);
	if (!at)
		return -1;
	return strtol(at + strlen(name), NULL, base);
}

static int nestest(const char *rom_path, const char *log_path)
{
	size_t length, log_length;
	uint8_t *rom = read_file(rom_path, &length);
	char *log = (char *)read_file(log_path, &log_length);
	char why[256];
	int lines = 0;

	if (!rom || !log || length < 16 + 16384) {
		printf("FAIL: cannot read %s or %s\n", rom_path, log_path);
		return 1;
	}
	/* NROM-128: $FFFC is PRG offset $3FFC. */
	rom[16 + 0x3ffc] = 0x00;
	rom[16 + 0x3ffd] = 0xc0;
	nes *m = open_machine(rom, length);
	free(rom);
	if (!m)
		return 1;

	for (char *line = strtok(log, "\n"); line; line = strtok(NULL, "\n")) {
		nes_cpu_state c;
		long want[7] = {
			strtol(line, NULL, 16), field(line, "A:", 16), field(line, "X:", 16),
			field(line, "Y:", 16), field(line, "P:", 16), field(line, "SP:", 16),
			field(line, "CYC:", 10)
		};
		nes_cpu(m, &c);
		long got[7] = {c.pc, c.a, c.x, c.y, c.p, c.s, (long)c.cycles};
		if (memcmp(want, got, sizeof want) != 0) {
			printf("FAIL: nestest diverges at log line %d:\n    want %s\n"
			       "    got  %04lX A:%02lX X:%02lX Y:%02lX P:%02lX SP:%02lX CYC:%ld\n",
			       lines + 1, line, got[0], got[1], got[2], got[3], got[4], got[5], got[6]);
			nes_free(m);
			free(log);
			return 1;
		}
		lines++;
		if (nes_step(m, why, sizeof why) < 0) {
			printf("FAIL: nestest stopped after line %d: %s\n", lines, why);
			nes_free(m);
			free(log);
			return 1;
		}
	}
	/* nestest leaves its error codes at $02 (official) and $03 (others). */
	uint8_t ram[2048];
	nes_cpu_ram(m, ram);
	nes_free(m);
	free(log);
	if (ram[2] || ram[3]) {
		printf("FAIL: nestest reports $02=%02X $03=%02X\n", ram[2], ram[3]);
		return 1;
	}
	printf("nestest: %d instructions match the log, $02 and $03 clear\n", lines);
	return 0;
}

static int blargg(const char *rom_path)
{
	size_t length;
	uint8_t *rom = read_file(rom_path, &length);
	static uint8_t ram[8192];
	char why[256];
	const char *name = strrchr(rom_path, '/') ? strrchr(rom_path, '/') + 1 : rom_path;

	if (!rom) {
		printf("FAIL: cannot read %s\n", rom_path);
		return 1;
	}
	nes *m = open_machine(rom, length);
	free(rom);
	if (!m)
		return 1;
	int frame, status = -1;
	for (frame = 0; frame < 60 * 60; frame++) {
		if (nes_frame(m, why, sizeof why) < 0) {
			printf("FAIL: %s stopped: %s\n", name, why);
			nes_free(m);
			return 1;
		}
		nes_prg_ram(m, ram);
		if (ram[1] == 0xde && ram[2] == 0xb0 && ram[3] == 0x61 && ram[0] < 0x80) {
			status = ram[0];
			break;
		}
	}
	nes_prg_ram(m, ram);
	nes_free(m);
	ram[sizeof ram - 1] = 0;
	char *text = (char *)ram + 4;
	for (char *p = text; *p; p++)
		if (*p == '\n')
			*p = ' ';
	if (status != 0) {
		printf("FAIL: %s %s after %d frames (status %d): %s\n", name,
		       status < 0 ? "did not finish" : "failed", frame, status, text);
		return 1;
	}
	printf("%s: passed in %d frames: %s\n", name, frame, text);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc == 4 && !strcmp(argv[1], "nestest"))
		return nestest(argv[2], argv[3]);
	if (argc == 3 && !strcmp(argv[1], "blargg"))
		return blargg(argv[2]);
	fprintf(stderr, "usage: nes_conformance_test nestest ROM LOG | blargg ROM\n");
	return 2;
}
