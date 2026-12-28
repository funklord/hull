/*
 * esp.h -- the qemu Espressif's ESP32 boards run on (project.md section
 * 5.0): Espressif's own fork, which carries the esp32 and esp32s3 machines
 * in its qemu-system-xtensa and the RISC-V ones, esp32c3 and the rest, in
 * its qemu-system-riscv32, each with the chip's mask ROM. qemu proper has
 * none of them, and the fork's binaries share qemu's names, so they are
 * never looked for on PATH: `hull esp fetch` downloads Espressif's release
 * builds for the host, pinned by sha256, into the user's cache, and a
 * board runs them from there.
 */
#ifndef HULL_ENGINE_ESP_H
#define HULL_ENGINE_ESP_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define HULL_ESP_VERSION "9.2.2-20261109"
#define HULL_ESP_RELEASE "esp_develop_9.2.2_20261109"
/* The ESP8266's boot ROM, Espressif's, the public copy read off a chip by
 * the maintainer of its qemu port; `hull esp fetch` puts it where the pc
 * engine looks, on the holder's word (2026-12-17: "hull fetches anything a
 * user needs"). */
#define HULL_ESP8266_ROM_URL    "https://raw.githubusercontent.com/jcmvbkbc/esp-elf-rom/master/bootrom.bin"
#define HULL_ESP8266_ROM_SHA256 "32f199bf10da9a08c6c4e1b556b29c7606656b8a6d04e4f17d5afa74e5d98c68"
#define HULL_ESP_URL     "https://github.com/espressif/qemu/releases/download/esp-develop-9.2.2-20261109/"
/* MicroPython's published images for the chips hull runs it on, a firmware
 * a board can be made with by somebody who has none of their own, as hull
 * fetches the rest a user needs; their sha256 those test/board_test.sh has
 * checked since 2026-12-17, the ESP32's since 2026-11-14. */
#define HULL_MICROPYTHON_VERSION "1.25.0"
#define HULL_MICROPYTHON_URL     "https://micropython.org/resources/firmware/"
static const struct hull_micropython_image {
	const char *chip;     /* the board's chip, as `hull esp fetch micropython` takes it */
	const char *file;     /* MicroPython's name for it */
	const char *sha256;
	unsigned    offset;   /* where in flash it goes: the ESP32's bootloader is at 0x1000 */
} hull_micropython_images[] = {
	{ "esp32", "ESP32_GENERIC-20250415-v1.25.0.bin",
	  "1eb1a88473e32aa6a4d45dc1b5b6ad40bc1f06128e7aa8548e438cfa4633da1b", 0x1000u },
	{ "esp32s3", "ESP32_GENERIC_S3-20250415-v1.25.0.bin",
	  "3f25a6c4f6fa6d68c8959152c9fa0962c90ef2dab5cccc984e42b5bc5c63fea3", 0u },
	{ "esp32c3", "ESP32_GENERIC_C3-20250415-v1.25.0.bin",
	  "4dd82c4bc8b90d4a8f303eedc1bf2b87ace1827daad3a855c6ce3209482f46f3", 0u },
	{ "esp32c6", "ESP32_GENERIC_C6-20250415-v1.25.0.bin",
	  "6b5c2898dd07f7a6a7372715808613f5b3244a2e871ece37ed9b5a9ed3ae4878", 0u },
};

/* A release tarball for one host and one emulator, its sha256 the one
 * GitHub's release lists for it, checked 2026-11-13. */
typedef struct hull_esp_pin {
	const char *host;      /* uname's machine */
	const char *file;      /* under HULL_ESP_URL */
	const char *sha256;
} hull_esp_pin;

static const hull_esp_pin hull_esp_pins[] = {
	{ "x86_64", "qemu-xtensa-softmmu-" HULL_ESP_RELEASE "-x86_64-linux-gnu.tar.xz",
	  "fbc3bffa9fa71192847969a627a584aabe2e86d85bed4902a096ff06c2b8a815" },
	{ "x86_64", "qemu-riscv32-softmmu-" HULL_ESP_RELEASE "-x86_64-linux-gnu.tar.xz",
	  "afa59465495295b8aa4f804768983fa30b0bbf33d0f68a047f9caa436b9164c0" },
	{ "aarch64", "qemu-xtensa-softmmu-" HULL_ESP_RELEASE "-aarch64-linux-gnu.tar.xz",
	  "dad4a8f44b5649b1f110963d479a77edb0ad2484cde79403e3a19c50efdd5281" },
	{ "aarch64", "qemu-riscv32-softmmu-" HULL_ESP_RELEASE "-aarch64-linux-gnu.tar.xz",
	  "4038e03d6e312b2372106516855a2c72eda02b49f6480917c55e56e04d958781" },
};

/* Where it is kept, $XDG_CACHE_HOME/hull/esp-qemu-VERSION, into `out`;
 * the emulators are its qemu/bin/. 0, or -1 where no cache is named. */
static inline int hull_esp_dir(char *out, size_t cap)
{
	const char *cache = getenv("XDG_CACHE_HOME");
	const char *home = getenv("HOME");

	if (cache != NULL && cache[0] == '/')
		snprintf(out, cap, "%s/hull/esp-qemu-%s", cache, HULL_ESP_VERSION);
	else if (home != NULL && home[0] == '/')
		snprintf(out, cap, "%s/.cache/hull/esp-qemu-%s", home, HULL_ESP_VERSION);
	else
		return -1;
	return 0;
}

/* A file of the emulator's, RELATIVE to its directory -- qemu/bin/X, the
 * release's; qemu/share/qemu, the chips' ROMs -- into `out`: the user's
 * cache first, where `hull esp fetch` puts them; else
 * beside hull itself, esp-qemu/, where the hull-esp-qemu package puts the
 * same tree. 0, or -1 where neither has it. */
static inline int hull_esp_file(const char *relative, char *out, size_t cap)
{
	char    dir[4096];
	char    self[4096];
	ssize_t n;
	char   *slash;

	if (hull_esp_dir(dir, sizeof dir) == 0) {
		snprintf(out, cap, "%.4096s/%s", dir, relative);
		if (access(out, F_OK) == 0)
			return 0;
	}
	if ((n = readlink("/proc/self/exe", self, sizeof self - 1u)) <= 0)
		return -1;
	self[n] = '\0';
	if ((slash = strrchr(self, '/')) == NULL)
		return -1;
	*slash = '\0';
	snprintf(out, cap, "%.4096s/esp-qemu/%s", self, relative);
	return access(out, F_OK);
}

/* The tree the hull-esp-qemu package installs beside hull itself,
 * esp-qemu/, into `out`. 0, or -1. */
static inline int hull_esp_package_dir(char *out, size_t cap)
{
	char    self[4096];
	ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1u);
	char   *slash;

	if (n <= 0)
		return -1;
	self[n] = '\0';
	if ((slash = strrchr(self, '/')) == NULL)
		return -1;
	*slash = '\0';
	/* A directory that does not fit is none: cut short, it names another. */
	n = snprintf(out, cap, "%s/esp-qemu", self);
	return n >= 0 && (size_t)n < cap ? 0 : -1;
}

/* What hull/stamp says of a build of hull's: the hull version that
 * installed it, `hull 0.90-070`, and the sha256 of engine/esp-lora.patch it
 * was built from, `patch HEX`, each on a line; written by `make install-esp`
 * (the package) and `make install-esp-qemu` (the cache). A build with none
 * predates them. */
typedef struct hull_esp_stamp {
	int  present;
	char version[32];
	char patch[72];
} hull_esp_stamp;

static inline void hull_esp_read_stamp(const char *dir, hull_esp_stamp *stamp)
{
	char  path[4200];
	char  line[128];
	FILE *in;

	memset(stamp, 0, sizeof *stamp);
	snprintf(path, sizeof path, "%.4096s/hull/stamp", dir);
	if ((in = fopen(path, "r")) == NULL)
		return;
	while (fgets(line, sizeof line, in) != NULL) {
		line[strcspn(line, "\r\n")] = '\0';
		if (strncmp(line, "hull ", 5u) == 0)
			snprintf(stamp->version, sizeof stamp->version, "%.31s", line + 5);
		else if (strncmp(line, "patch ", 6u) == 0)
			snprintf(stamp->patch, sizeof stamp->patch, "%.71s", line + 6);
	}
	fclose(in);
	stamp->present = stamp->version[0] != '\0';
}

/* Two of hull's versions, 0.90-070, compared number by number: <0, 0, >0. */
static inline int hull_esp_version_cmp(const char *a, const char *b)
{
	while (*a != '\0' || *b != '\0') {
		char         *end_a;
		char         *end_b;
		unsigned long x;
		unsigned long y;

		while (*a != '\0' && (*a < '0' || *a > '9'))
			a++;
		while (*b != '\0' && (*b < '0' || *b > '9'))
			b++;
		x = *a != '\0' ? strtoul(a, &end_a, 10) : 0ul;
		y = *b != '\0' ? strtoul(b, &end_b, 10) : 0ul;
		if (x != y)
			return x < y ? -1 : 1;
		if (*a != '\0')
			a = end_a;
		if (*b != '\0')
			b = end_b;
	}
	return 0;
}

/*
 * hull's own build of Espressif's qemu, its emulator `name` (qemu-system-
 * xtensa, -riscv32, ...), into `out`, and why that one into `why`:
 *
 *   1. beside the qemu-system-xtensa `named` names (HULL_ESP_LORA_QEMU),
 *      where it is set -- the one you are working on;
 *   2. the user's cache, `cache`/hull/bin, where `make install-esp-qemu`
 *      puts one's own build, so that it wins -- unless it is older than the
 *      package's: unstamped beside a stamped package, or stamped with an
 *      older hull and another patch. A cache build left from before the
 *      package was installed or updated had no WiFi air hal9001's boards
 *      needed ("Property 'esp32_wifi.air' not found", 2026-12-28);
 *   3. the hull-esp-qemu package's, `package`/hull/bin, which the installed
 *      hull was built with.
 *
 * 0, or -1 where none is there.
 */
static inline int hull_esp_own_pick(const char *named, const char *cache, const char *package,
                                    const char *name, char *out, size_t cap, char *why, size_t why_cap)
{
	char           cached[4200];
	char           packaged[4200];
	hull_esp_stamp from_cache;
	hull_esp_stamp from_package;
	int            have_cache;
	int            have_package;

	if (why != NULL && why_cap > 0u)
		why[0] = '\0';
	if (named != NULL && named[0] == '/') {
		const char *slash = strrchr(named, '/');

		snprintf(out, cap, "%.*s/%s", (int)(slash - named), named, name);
		if (why != NULL)
			snprintf(why, why_cap, "%.2000s chosen: HULL_ESP_LORA_QEMU names it", out);
		return access(out, X_OK);
	}
	snprintf(cached, sizeof cached, "%.4096s/hull/bin/%.64s", cache != NULL ? cache : "", name);
	snprintf(packaged, sizeof packaged, "%.4096s/hull/bin/%.64s", package != NULL ? package : "", name);
	have_cache = cache != NULL && access(cached, X_OK) == 0;
	have_package = package != NULL && access(packaged, X_OK) == 0;
	if (have_cache && have_package) {
		const char *older = NULL;

		hull_esp_read_stamp(cache, &from_cache);
		hull_esp_read_stamp(package, &from_package);
		if (from_package.present && !from_cache.present)
			older = "it has no stamp, so predates the package's";
		else if (from_package.present && strcmp(from_cache.patch, from_package.patch) != 0 &&
		         hull_esp_version_cmp(from_cache.version, from_package.version) < 0)
			older = "it is older";
		if (older != NULL) {
			snprintf(out, cap, "%s", packaged);
			if (why != NULL)
				snprintf(why, why_cap, "%.1000s chosen, the hull-esp-qemu package's (hull %s): the "
				         "cache's build, %.1000s (hull %s), refused: %s -- `make esp-qemu-lora "
				         "install-esp-qemu` builds it again", packaged, from_package.version,
				         cached, from_cache.present ? from_cache.version : "unknown", older);
			return 0;
		}
		snprintf(out, cap, "%s", cached);
		if (why != NULL)
			snprintf(why, why_cap, "%.1000s chosen, the cache's (hull %s), before the package's "
			         "(hull %s): one's own build wins where it is no older", cached,
			         from_cache.present ? from_cache.version : "unknown",
			         from_package.present ? from_package.version : "unknown");
		return 0;
	}
	if (have_cache || have_package) {
		snprintf(out, cap, "%s", have_cache ? cached : packaged);
		if (why != NULL)
			snprintf(why, why_cap, "%.2000s chosen, the %s: the only one here", out,
			         have_cache ? "cache's (make install-esp-qemu)" : "hull-esp-qemu package's");
		return 0;
	}
	snprintf(out, cap, "%s", packaged);
	return -1;
}

/* The same, where hull looks: HULL_ESP_LORA_QEMU, the user's cache and
 * beside hull. */
static inline int hull_esp_own(const char *name, char *out, size_t cap, char *why, size_t why_cap)
{
	char cache[4096];
	char package[4096];
	int  has_cache = hull_esp_dir(cache, sizeof cache) == 0;
	int  has_package = hull_esp_package_dir(package, sizeof package) == 0;

	return hull_esp_own_pick(getenv("HULL_ESP_LORA_QEMU"), has_cache ? cache : NULL,
	                         has_package ? package : NULL, name, out, cap, why, why_cap);
}

/* The ESP8266's boot ROM the package carries, beside hull: esp-qemu/
 * esp8266-rom.bin. 0, or -1. */
static inline int hull_esp8266_packaged_rom(char *out, size_t cap)
{
	char    self[4096];
	ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1u);
	char   *slash;

	if (n <= 0)
		return -1;
	self[n] = '\0';
	if ((slash = strrchr(self, '/')) == NULL)
		return -1;
	*slash = '\0';
	snprintf(out, cap, "%.4096s/esp-qemu/esp8266-rom.bin", self);
	return access(out, R_OK);
}

#endif /* HULL_ENGINE_ESP_H */
