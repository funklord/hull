/*
 * nes.h -- hull's wrapper around a vendored NES core, for respec's oracle.
 *
 * respec (the sibling that lifts intent from old game binaries) has two
 * NES hosts of its own, a PicoLisp one and a compiled C one, written by
 * the same hand and held only to each other: nothing checks them against
 * real hardware. hull provides an independent third to hold them to. The
 * independence is by construction -- hull wraps an existing, separately
 * written NES core (the holder chooses which; see project.md) rather than
 * writing one, so a divergence it reports is a divergence from a different
 * author's reading of the hardware, not from respec's own model.
 *
 * This header is hull's internal contract over whichever core is vendored:
 * `nes/nes.cpp` drives the core through it, and hull exposes these same
 * capabilities to respec OUT OF PROCESS (over `hull exec` or a trace
 * socket), since respec steps finely only across the one frame a
 * differential compare flagged, so a transport cost per frame is cheap.
 * The core therefore stays inside hull and is never linked into respec --
 * which is also why a copyleft core does not reach respec's tree.
 *
 * Errors follow hull's convention: a function that can fail takes `why`
 * and `cap`, writes a one-line ASCII reason there on failure, and returns
 * < 0 or NULL.
 *
 * Determinism: respec's hosts pin a definite power-on state so a
 * differential run tells a divergence from a choice apart from one from a
 * bug. nes_new asks the core for those pins (RAM zero, no open bus,
 * undocumented and decimal refused) and REPORTS, in nes_pins, what the
 * core actually does -- a core hull cannot make match is not failed, it is
 * described, so respec can account for the difference rather than mistake
 * it for a fault. Known differences to account for, not to resolve:
 *   - hull leaves the I (interrupt-disable) flag SET at reset, which is
 *     the 6502's reset behaviour; respec's hosts start with all flags
 *     clear. A finding against respec, recorded here, not changed here.
 *   - OAM DMA stall cycles (513 or 514 by parity) are charged AFTER the
 *     instruction that wrote $4014, as respec charges them, so nes_cycles
 *     advances past the write by the DMA length.
 *   - PPU scanlines here are numbered -1 (pre-render) .. 260; respec
 *     numbers them 0 .. 261 with 261 the pre-render line. The same lines.
 */

#ifndef HULL_NES_H
#define HULL_NES_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* --- the cartridge, as its iNES/NES 2.0 header gives it (hull parses) ---- */

enum {
	NES_MIRROR_HORIZONTAL,
	NES_MIRROR_VERTICAL,
	NES_MIRROR_SINGLE_LOW,
	NES_MIRROR_SINGLE_HIGH,
	NES_MIRROR_FOUR
};

typedef struct nes_header {
	unsigned mapper;
	unsigned prg_banks;      /* 16 KiB each */
	unsigned chr_banks;      /* 8 KiB each; 0 means CHR RAM */
	unsigned prg_ram_bytes;
	int      mirroring;      /* a NES_MIRROR_ at reset */
	int      battery;
	int      trainer;
	int      nes2;
} nes_header;

/* --- the controller ------------------------------------------------------ */

enum {
	NES_A = 0x01, NES_B = 0x02, NES_SELECT = 0x04, NES_START = 0x08,
	NES_UP = 0x10, NES_DOWN = 0x20, NES_LEFT = 0x40, NES_RIGHT = 0x80
};

/* --- the pins: asked of nes_new, and what the core actually honours ----- */

/* Each flag: 1 the pinned (reproducible) answer, 0 the hardware's own
 * behaviour. nes_new is asked for a set (NULL: nes_pins_default's) and
 * reports the set it got; where the core cannot do what was asked it says
 * so there, and respec accounts for it rather than reading it as a fault. */
typedef struct nes_pins {
	int ram_fill;          /* the byte CPU RAM and PRG RAM hold at power-on, 0x00
	                          or 0xff; -1 where it is not reproducible */
	int no_open_bus;       /* an unmapped read returns 0, not the last bus value */
	int refuse_undocumented; /* an undocumented opcode stops the run */
	int refuse_decimal;    /* a decimal-mode ADC/SBC stops the run (the 2A03 has no BCD) */
	int no_frame_irq;      /* the APU frame counter raises no IRQ */
	int bus_conflicts;     /* UxROM/CNROM: a register write is ANDed with the ROM
	                          byte at its address, as most such boards do (1) */
	char note[256];        /* anything else worth respec's knowing, or "" */
} nes_pins;

/* The pins nes_new asks for when given none: RAM zero, no open bus,
 * undocumented and decimal refused, no frame IRQ, bus conflicts on. A jam
 * (KIL) opcode stops the run whatever is asked. */
void nes_pins_default(nes_pins *out);

/* --- the machine --------------------------------------------------------- */

typedef struct nes nes;

/*
 * A machine from the iNES image `rom`: its header parsed (nes_header_of),
 * the core reset to its power-on state with the pins `want` asks for
 * (NULL: the defaults), and `got` (where not NULL) filled with what that
 * state actually is. A mapper the vendored core does not carry, a pin it
 * cannot honour in a way that matters (a RAM fill it has not), or a
 * malformed image, is refused with `why`.
 */
nes *nes_new(const uint8_t *rom, size_t length, const nes_pins *want,
             nes_pins *got, char *why, size_t cap);
void nes_free(nes *machine);

const nes_header *nes_header_of(const nes *machine);

/* The buttons held on controller `port` (0 or 1), applied at the next
 * frame boundary: respec's input is a frame-keyed script. */
void nes_input(nes *machine, unsigned port, uint8_t buttons);
/* The same, applied now: for playing (hull-nes --window), where the
 * boundary nes_frame stops at has just taken the buttons of the frame to
 * come, and nes_input's would be a frame late. */
void nes_input_now(nes *machine, unsigned port, uint8_t buttons);

/* --- advancing: by instruction, by frame, or to an absolute cycle -------- */

/*
 * Each returns the CPU cycles actually advanced (>= 0), or < 0 with `why`
 * where the run stops (a refused opcode, a jam, a mapper write the core
 * cannot honour).
 *
 * nes_step        one instruction.
 * nes_frame       to the start of the next vblank (line 241 dot 1), where
 *                 nes_input is taken and the per-frame blocks are read.
 *                 respec counts a frame only when an NMI is DELIVERED (the
 *                 first instruction boundary after vblank with $2000 bit 7
 *                 set); nes_nmi_delivered says whether one was, so respec
 *                 can line its frames up with hull's. An NMI is taken at
 *                 the end of the instruction during which vblank began,
 *                 or of the next one when it began in that instruction's
 *                 last cycle (the 6502 polls a cycle early); nes_frame
 *                 counts that one as this frame's too, latched but not yet
 *                 taken, so each vblank's NMI is counted once, by its own
 *                 frame.
 * nes_run_to      to cycle `target` (absolute, since power-on): it stops
 *                 at the first instruction boundary at or past `target`,
 *                 and nes_cycles then says where it landed (an instruction
 *                 cannot be split, and a DMA stall overshoots further).
 *                 respec's host counts cycles the same documented way, so
 *                 both meet at a named cycle.
 */
int      nes_step(nes *machine, char *why, size_t cap);
int      nes_frame(nes *machine, char *why, size_t cap);
int      nes_run_to(nes *machine, uint64_t target, char *why, size_t cap);

uint64_t nes_cycles(const nes *machine);        /* CPU cycles since power-on */
int      nes_nmi_delivered(const nes *machine); /* was an NMI taken in the last nes_frame */

/* --- short rewind: a snapshot and its restore ---------------------------- */

/*
 * The whole machine state as an opaque blob, for respec's rewind ring (it
 * keeps about one a frame for the last few dozen frames, itself). The blob
 * is this core's and this library version's -- not portable, not an
 * interchange format. A machine loaded from a blob traces bit-identically
 * to the one it was saved from, from that point.
 */
size_t nes_state_size(const nes *machine);          /* bytes a blob takes */
void   nes_save(const nes *machine, void *buf);     /* buf is nes_state_size bytes */
int    nes_load(nes *machine, const void *blob, size_t length,
                char *why, size_t cap);

/* --- the per-instruction access log (the out-of-process trace) ----------- */

/*
 * respec's bisection, having rewound to the frame before a divergence,
 * runs that frame once with the log on and reads the accesses out, to find
 * the first write that differs -- its address, value and PC. In process a
 * hook would do; out of process a drainable log is the form.
 *
 * Every bus access is logged, reads among them: respec uses reads to catch
 * a routine escaping its declared slots. A read-modify-write's dummy write
 * (the OLD value, which a mapper still counts) and the dummy reads the
 * 6502 makes (an abs,X page-cross re-read, STA abs,X's read, a $2007 read's
 * buffer) are marked rather than dropped, so respec can filter the ones it
 * does not model and learn which ones matter.
 *
 * Each access carries the PC of the opcode fetch that began its
 * instruction; an interrupt sequence's accesses carry that of the
 * instruction it followed. A log left on and never drained stops growing
 * at about four million entries (the APU log at a million) rather than
 * taking the machine's memory.
 */
enum {
	NES_READ,
	NES_WRITE,
	NES_READ_DUMMY,    /* a 6502 dummy read */
	NES_WRITE_DUMMY    /* an RMW's first write, the old value */
};

typedef struct nes_access {
	uint16_t pc;       /* of the instruction that made the access */
	uint16_t address;
	uint8_t  value;
	uint8_t  kind;     /* a NES_ above */
} nes_access;

void   nes_log_accesses(nes *machine, int on);  /* start or stop recording */
size_t nes_log_drain(nes *machine, nes_access *out, size_t cap);  /* oldest first; clears */
/* Accesses not recorded because the log was full, since it last emptied:
 * a drain that empties it starts the count again. Non-zero means the
 * drained log is NOT the whole of what ran. */
uint64_t nes_log_dropped(const nes *machine);

/* --- the state blocks (read at a frame boundary, or after a fine step) --- */

/* p as the 6502 pushes it with PHP less B: bit 5, which has no storage,
 * reads 1, as in nestest's log and respec's traces. */
typedef struct nes_cpu_state {
	uint16_t pc;
	uint8_t  a, x, y, s, p;
	uint64_t cycles;
} nes_cpu_state;

void nes_cpu(const nes *machine, nes_cpu_state *out);

void   nes_cpu_ram(const nes *machine, uint8_t out[2048]);
void   nes_prg_ram(const nes *machine, uint8_t out[8192]);
/* A battery cartridge's save RAM, what a game keeps across power-off:
 * nes_save_ram copies at most `cap` bytes and returns its size, 0 for a
 * cartridge with no battery; nes_set_save_ram puts back exactly that many
 * bytes, -1 for another size or no battery. For playing (hull-nes
 * --window); the oracle never loads one, so its power-on stays pinned. */
size_t nes_save_ram(const nes *machine, uint8_t *out, size_t cap);
int    nes_set_save_ram(nes *machine, const uint8_t *data, size_t length);
/* The mapper's registers, its own layout, newest-written order; the count
 * written, at most `cap`. The layout is per mapper and fixed:
 *   MMC1 (1): shift_count, shift_value, control, chr0, chr1, prg -- the
 *             shift register's own count and value included, so a write
 *             mid-sequence (five $8000-$FFFF writes make one load) is not
 *             invisible.
 *   UxROM (2): prg -- the 16 KiB bank selected at $8000.
 *   CNROM (3): chr -- the 8 KiB CHR bank.
 *   NROM (0): none.
 */
size_t nes_mapper_regs(const nes *machine, uint8_t *out, size_t cap);
/* The 16 KiB PRG ROM bank (nes_header's unit) mapped at `pc`, or
 * NES_NO_BANK where `pc` is not in PRG ROM (RAM, PRG RAM, registers). */
#define NES_NO_BANK 0xffffffffu
unsigned nes_prg_bank(const nes *machine, uint16_t pc);

typedef struct nes_ppu_state {
	uint8_t  ctrl, mask, status, oam_addr;
	uint16_t v, t;     /* current and temporary VRAM address */
	uint8_t  x, w;     /* fine x scroll, write toggle */
	int      scanline; /* -1 .. 260 */
	int      dot;      /* 0 .. 340 */
} nes_ppu_state;

void nes_ppu(const nes *machine, nes_ppu_state *out);
void nes_nametables_logical(const nes *machine, uint8_t out[4096]);
void nes_nametables_physical(const nes *machine, uint8_t out[2048]);
void nes_palette(const nes *machine, uint8_t out[32]);
void nes_oam(const nes *machine, uint8_t out[256]);
size_t nes_chr_ram(const nes *machine, uint8_t *out, size_t cap);  /* 0 for CHR ROM */
void nes_framebuffer(const nes *machine, uint8_t out[256 * 240]);  /* palette indices, not RGB */

/* The colours the core gives the 2C02's 512 -- 64, under each of the 8
 * emphasis settings, index (emphasis << 6) | colour -- as 0xRRGGBB, and
 * the last complete frame in them, emphasis applied: for a screen, not
 * for comparing, which nes_framebuffer's indices are. */
void nes_palette_rgb(const nes *machine, uint32_t out[512]);

/* Sound, off until asked: the core's mix at 48 kHz, stereo, interleaved
 * 16-bit samples, kept from nes_audio(machine, 1) on and drained oldest
 * first; at most a second is kept, older samples dropped. */
void   nes_audio(nes *machine, int on);
size_t nes_audio_drain(nes *machine, int16_t *out, size_t cap);   /* samples, not frames */
void nes_picture(const nes *machine, uint32_t out[256 * 240]);

/* The APU register writes since the last call, (reg,value), reg the low
 * byte of the $40xx address: respec has its own sound, so a log is enough. */
typedef struct nes_apu_write { uint8_t reg, value; } nes_apu_write;
size_t nes_apu_log(nes *machine, nes_apu_write *out, size_t cap);

/* The library and the vendored core it wraps, for respec to record which
 * oracle a run used, e.g. "hull-nes 1 (quicknes X.Y)". */
const char *nes_version(void);

#ifdef __cplusplus
}
#endif

#endif /* HULL_NES_H */
