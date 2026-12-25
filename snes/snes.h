/*
 * snes.h -- hull's wrapper around the vendored Mesen2 core's Super NES,
 * for hull-snes (project.md #snes), as nes.h is for the NES.
 *
 * respec proves rules it reads out of cartridges against machines it did
 * not write; for a Super NES game that machine is this one, Mesen2's
 * reading of the hardware, out of process. The core is GPL-3, so this
 * file's implementation, snes.cpp, is linked into hull-snes only.
 *
 * Errors follow hull's convention: a function that can fail takes `why`
 * and `cap`, writes a one-line ASCII reason there, and returns < 0 or
 * NULL.
 */
#ifndef HULL_SNES_H
#define HULL_SNES_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The controller, as the 65816 reads it from $4218-$4219 by auto-read:
 * JOY1H in the high byte, JOY1L in the low. */
enum {
	SNES_B = 0x8000, SNES_Y = 0x4000, SNES_SELECT = 0x2000, SNES_START = 0x1000,
	SNES_UP = 0x0800, SNES_DOWN = 0x0400, SNES_LEFT = 0x0200, SNES_RIGHT = 0x0100,
	SNES_A = 0x0080, SNES_X = 0x0040, SNES_L = 0x0020, SNES_R = 0x0010
};

/* The memories, by the names the requests give them. */
typedef enum snes_space {
	SNES_WRAM,      /* the 128 KiB of work RAM, $7E0000-$7FFFFF */
	SNES_SRAM,      /* the cartridge's save RAM, battery-backed or not */
	SNES_ROM,       /* the cartridge's ROM, by its offset in the image less any copier header */
	SNES_VRAM,      /* the PPU's 64 KiB */
	SNES_CGRAM,     /* its 512 bytes of palette, BGR555 little-endian */
	SNES_OAM,       /* its 544 bytes of sprites */
	SNES_ARAM,      /* the sound CPU's 64 KiB */
	SNES_BUS,       /* the 65816's 24-bit address space, read without side effects */
	SNES_SPACES
} snes_space;

/* The cartridge, as its header and the core read it. */
typedef struct snes_cartridge {
	char     name[22];      /* the header's title, its spaces trimmed */
	uint8_t  map_mode;      /* $FFD5: $20 LoROM, $21 HiROM, ... */
	uint8_t  rom_type;      /* $FFD6: the chips beside the ROM */
	uint32_t rom_size;      /* bytes, as the core holds it */
	uint32_t sram_size;     /* bytes; 0 for none */
	int      pal;           /* 1 where the core runs it at 50 Hz */
	double   fps;
} snes_cartridge;

typedef struct snes snes;

/*
 * A machine from the cartridge image `rom` (a .sfc or .smc, a copier
 * header skipped), reset to its power-on state with its RAM, the work
 * RAM, save RAM and the sound CPU's, holding `ram_fill` (0x00 or 0xff;
 * -1 the core's own random fill, not the same twice). `program` names its
 * home folder (mesen.h).
 */
snes *snes_new(const char *program, const uint8_t *rom, size_t length, int ram_fill,
               char *why, size_t cap);
void snes_free(snes *machine);
void snes_cartridge_of(const snes *machine, snes_cartridge *out);
const char *snes_version(void);

/* The buttons held on controller `port` (0 or 1), taken at the next
 * frame's end, as the console polls them; _now takes them at once, for
 * playing. */
void snes_input(snes *machine, unsigned port, uint16_t buttons);
void snes_input_now(snes *machine, unsigned port, uint16_t buttons);

/* --- advancing ----------------------------------------------------------- */

/* One instruction of the 65816's (in WAI or after STP, one of its idle
 * cycles), and whatever ran beside it. */
void snes_step(snes *machine);
/* To the end of the frame under way: the PPU's vblank begun, the pads
 * taken. Returns the frames the PPU has finished since power-on. */
uint32_t snes_frame(snes *machine);
uint32_t snes_frames(const snes *machine);     /* frames finished since power-on */
uint64_t snes_clock(const snes *machine);      /* master clocks since power-on */

/* --- the CPU ------------------------------------------------------------- */

typedef struct snes_cpu_state {
	uint16_t a, x, y, s, d, pc;
	uint8_t  db, pb, p;
	uint8_t  e;           /* the emulation flag */
	uint8_t  stopped;     /* 0 running, 1 in WAI, 2 stopped by STP */
	uint64_t cycles;      /* the CPU's cycles since power-on */
} snes_cpu_state;

void snes_cpu(const snes *machine, snes_cpu_state *out);
/* A register set by its name, of a x y s d pc db pb p e: 0, or -1 for
 * no such register. Setting e or p's X flag narrows what they narrow on
 * the chip (the stack's high byte, X's and Y's). */
int  snes_cpu_set(snes *machine, const char *name, uint32_t value);
/* The 24-bit address the next instruction is fetched from. */
uint32_t snes_pc(const snes *machine);

/* --- memory -------------------------------------------------------------- */

/* The bytes a space has (SNES_BUS: 16 MiB). */
size_t snes_space_size(const snes *machine, snes_space space);
/* `n` bytes from `at` copied out, or poked in (SNES_BUS cannot be poked):
 * 0, or -1 where they run past the space's end. */
int snes_read(const snes *machine, snes_space space, uint32_t at, uint8_t *out, size_t n);
int snes_poke(snes *machine, snes_space space, uint32_t at, const uint8_t *bytes, size_t n);

/* --- the picture --------------------------------------------------------- */

/* The last frame the PPU finished, as 0xRRGGBB, the lines it shows: 256
 * x 224 (239 with overscan), or 512 x 448 (478) in a high-resolution or
 * interlaced mode. `out` holds 512 x 478; the size is written. 0 x 0
 * before the first frame. */
void snes_picture(const snes *machine, uint32_t *out, int *width, int *height);

/* --- the write log ------------------------------------------------------- */

enum {
	SNES_WRITE,         /* the 65816's */
	SNES_WRITE_DUMMY,   /* a read-modify-write's first write in emulation mode */
	SNES_READ,          /* the 65816's data reads, under snes_log(.., 1, 1) */
	SNES_DMA_WRITE,     /* a DMA or HDMA channel's */
	SNES_DMA_READ       /* its reads, under snes_log(.., 1, 1) */
};

/* Each entry carries the 24-bit PC of the instruction that made it (a
 * DMA's, the instruction under way as it ran: the write to $420B that
 * started it) and the master clock after it. A log left on and never
 * drained stops growing at about four million entries. */
typedef struct snes_access {
	uint32_t pc;
	uint32_t address;
	uint64_t clock;
	uint8_t  value;
	uint8_t  kind;      /* a SNES_ above */
} snes_access;

void     snes_log(snes *machine, int on, int reads);
size_t   snes_log_drain(snes *machine, snes_access *out, size_t cap);
uint64_t snes_log_dropped(const snes *machine);   /* since the log last emptied */

/* --- the marks ----------------------------------------------------------- */

/* A word for each byte of the cartridge's ROM, by its offset: executed
 * once the 65816 has fetched it as an opcode or an operand; read or dma
 * as the last read of it was the 65816's data read or a DMA channel's,
 * with the PC of the instruction that made it (that started the DMA). */
#define SNES_MARK_EXECUTED 0x80000000u
#define SNES_MARK_READ     0x40000000u
#define SNES_MARK_DMA      0x20000000u
#define SNES_MARK_PC       0x00FFFFFFu

/* On: kept afresh from now; off: kept no longer, those kept forgotten. */
int snes_marks(snes *machine, int on, char *why, size_t cap);
/* The marks kept, and how many (the ROM's size); NULL when none are. */
const uint32_t *snes_marks_of(const snes *machine, uint32_t *size);

/* --- state --------------------------------------------------------------- */

size_t snes_state_size(const snes *machine);
void   snes_save(const snes *machine, void *buf);
int    snes_load(snes *machine, const void *blob, size_t length, char *why, size_t cap);

/* The cartridge's save RAM, for playing: copied out (its size returned,
 * 0 for none), or put back whole (-1 for another size). */
size_t snes_save_ram(const snes *machine, uint8_t *out, size_t cap);
int    snes_set_save_ram(snes *machine, const uint8_t *data, size_t length);

/* Sound, off until asked: 48 kHz stereo interleaved 16-bit, a second at
 * most kept. */
void   snes_audio(snes *machine, int on);
size_t snes_audio_drain(snes *machine, int16_t *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
