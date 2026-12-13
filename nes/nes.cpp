/*
 * nes.cpp -- nes.h over the vendored Mesen2 core (project.md 5.0 nes).
 *
 * Mesen runs a console on an emulation thread of its own, paced by a
 * frame limiter, and steps it through its debugger. Neither suits an
 * oracle: a thread hop per instruction is slow, and a step that is
 * answered asynchronously has to be waited for. So this drives the core
 * on the CALLER's thread: the ROM is loaded with stopRom=false, which
 * starts no emulation thread, and Emulator::RunOnCallerThread (hull's
 * patch, nes/mesen2.patch) does the setup Run() would. nes_step is then
 * one NesCpu::Exec, synchronous and exact, and nes_frame a loop of them --
 * the same core serving the fine-grained test and the fast run.
 *
 * The core is GPL-3 (the holder's choice), so this file, linked to it,
 * is built into hull-nes only, never into hull itself; respec reaches it
 * out of process.
 */
#include "pch.h"
#include "Shared/Emulator.h"
#include "Shared/EmuSettings.h"
#include "Shared/SettingTypes.h"
#include "Shared/MemoryType.h"
#include "Shared/SaveStateManager.h"
#include "NES/NesConsole.h"
#include "NES/NesCpu.h"
#include "NES/BaseNesPpu.h"
#include "NES/NesTypes.h"
#include "NES/BaseMapper.h"
#include "NES/Input/NesController.h"
#include "Shared/Interfaces/IInputProvider.h"
#include "Shared/MemoryOperationType.h"
#include "Utilities/VirtualFile.h"
#include "Utilities/FolderUtilities.h"

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <sstream>
#include <vector>
#include <algorithm>
#include <ftw.h>
#include <unistd.h>

extern "C" {
#include "nes.h"
#include "ines.h"
}

/* The hooks hull's patch puts into NesCpu.cpp (nes/mesen2/0002). */
extern void (*HullNesAccess)(NesCpu *cpu, uint16_t addr, uint8_t value, MemoryOperationType type);
extern void (*HullNesInterrupt)(NesCpu *cpu, bool nmi);

/* The controllers, as Mesen polls them (line 241, NesConfig.InputScanline):
 * the buttons nes_input last set, per port. */
struct pads : IInputProvider {
	uint8_t buttons[2] = {0, 0};

	bool SetInput(BaseControlDevice *device) override
	{
		NesController *pad = dynamic_cast<NesController *>(device);
		uint8_t port = device->GetPort();
		if (!pad || port > 1)
			return false;
		uint8_t held = buttons[port];
		device->SetBitValue(NesController::Buttons::A, held & NES_A);
		device->SetBitValue(NesController::Buttons::B, held & NES_B);
		device->SetBitValue(NesController::Buttons::Select, held & NES_SELECT);
		device->SetBitValue(NesController::Buttons::Start, held & NES_START);
		device->SetBitValue(NesController::Buttons::Up, held & NES_UP);
		device->SetBitValue(NesController::Buttons::Down, held & NES_DOWN);
		device->SetBitValue(NesController::Buttons::Left, held & NES_LEFT);
		device->SetBitValue(NesController::Buttons::Right, held & NES_RIGHT);
		return true;
	}
};

/* The logs are bounded: a log left on and never drained stops growing at
 * this many entries rather than taking the machine's memory. */
enum { LOG_CAP = 1 << 22, APU_CAP = 1 << 20 };

struct nes {
	Emulator   *emu;
	NesConsole *console;
	NesCpu     *cpu;
	BaseNesPpu *ppu;
	nes_header  header;
	pads        input;
	bool        logging = false;
	uint16_t    instruction_pc = 0;
	std::vector<nes_access> log;
	std::vector<nes_apu_write> apu;
	uint64_t    nmi_total = 0;     /* NMIs taken since power-on */
	uint64_t    nmi_credited = 0;  /* of those (and one pending), given to frames */
	unsigned    nmi_last = 0;      /* given to the last nes_frame */
};

/* The machines alive, for the hooks to find theirs by CPU. */
static std::vector<nes *> live;

static nes *machine_of(NesCpu *cpu)
{
	for (nes *machine : live)
		if (machine->cpu == cpu)
			return machine;
	return nullptr;
}

static void on_access(NesCpu *cpu, uint16_t address, uint8_t value, MemoryOperationType type)
{
	nes *machine = machine_of(cpu);
	if (!machine)
		return;
	/* An opcode fetch starts an instruction: the accesses after it are
	 * that instruction's, the interrupt sequence it may end in included. */
	if (type == MemoryOperationType::ExecOpCode)
		machine->instruction_pc = address;
	if (type == MemoryOperationType::Write && address >= 0x4000 && address <= 0x4017
	    && address != 0x4014 && address != 0x4016 && machine->apu.size() < APU_CAP)
		machine->apu.push_back({(uint8_t)address, value});
	if (!machine->logging || machine->log.size() >= LOG_CAP)
		return;
	uint8_t kind;
	switch (type) {
	case MemoryOperationType::Write:      kind = NES_WRITE; break;
	case MemoryOperationType::DummyWrite: kind = NES_WRITE_DUMMY; break;
	case MemoryOperationType::DummyRead:  kind = NES_READ_DUMMY; break;
	default:                              kind = NES_READ; break;
	}
	machine->log.push_back({machine->instruction_pc, address, value, kind});
}

static void on_interrupt(NesCpu *cpu, bool nmi)
{
	nes *machine = machine_of(cpu);
	if (machine && nmi)
		machine->nmi_total++;
}

static void say(char *why, size_t cap, const char *text)
{
	if (why && cap)
		snprintf(why, cap, "%s", text);
}

/*
 * Mesen keeps a home folder (recent games, the debugger's CDL, battery
 * saves) and will not load a ROM without one. A battery save left there
 * by an earlier run would be loaded into PRG RAM and break the pinned
 * power-on state, so the process gets a fresh one of its own, made by
 * mkdtemp and removed at exit -- this directory and nothing else.
 */
static char home[64];

static int remove_entry(const char *path, const struct stat *, int, struct FTW *)
{
	return remove(path);
}

static void remove_home(void)
{
	if (home[0])
		nftw(home, remove_entry, 16, FTW_DEPTH | FTW_PHYS);
}

static int make_home(char *why, size_t cap)
{
	if (home[0])
		return 0;
	const char *base = getenv("TMPDIR");
	snprintf(home, sizeof home, "%s/hull-nes.XXXXXX",
	         base && *base && strlen(base) < 40 ? base : "/tmp");
	if (!mkdtemp(home)) {
		home[0] = 0;
		say(why, cap, "cannot make the core's home folder");
		return -1;
	}
	atexit(remove_home);
	FolderUtilities::SetHomeFolder(home);
	return 0;
}

extern "C" nes *nes_new(const uint8_t *rom, size_t length, nes_pins *pins,
                        char *why, size_t cap)
{
	nes_header header;
	if (nes_ines_parse(rom, length, &header, why, cap) < 0)
		return nullptr;
	if (make_home(why, cap) < 0)
		return nullptr;

	nes *machine = new nes();
	machine->header = header;
	machine->emu = new Emulator();
	machine->emu->Initialize(false);
	EmuSettings *settings = machine->emu->GetSettings();
	settings->SetFlag(EmulationFlags::TestMode);
	settings->SetFlag(EmulationFlags::MaximumSpeed);
	NesConfig &config = settings->GetNesConfig();
	config.RamPowerOnState = RamState::AllZeros;
	config.RandomizeMapperPowerOnState = false;
	config.RandomizeCpuPpuAlignment = false;
	config.Port1.Type = ControllerType::NesController;
	config.Port2.Type = ControllerType::NesController;

	if (!machine->emu->LoadRom(VirtualFile(rom, length, "rom.nes"), VirtualFile(), false)) {
		say(why, cap, "the core refused the image (mapper not carried?)");
		machine->emu->Release();
		delete machine->emu;
		delete machine;
		return nullptr;
	}
	machine->console = dynamic_cast<NesConsole *>(machine->emu->GetConsole().get());
	if (!machine->console) {
		say(why, cap, "the core did not load it as a NES");
		nes_free(machine);
		return nullptr;
	}
	machine->cpu = machine->console->GetCpu();
	machine->ppu = machine->console->GetPpu();
	machine->emu->RunOnCallerThread();
	machine->emu->RegisterInputProvider(&machine->input);
	live.push_back(machine);
	HullNesAccess = on_access;
	HullNesInterrupt = on_interrupt;

	if (pins) {
		memset(pins, 0, sizeof *pins);
		pins->ram_zero = 1;            /* RamState::AllZeros, asked above */
		pins->no_open_bus = 0;         /* Mesen models the open bus */
		pins->refuse_undocumented = 0; /* Mesen executes them */
		pins->refuse_decimal = 0;      /* ignores D, as the 2A03 does */
		pins->no_frame_irq = 0;        /* the frame counter IRQ is modelled */
		snprintf(pins->note, sizeof pins->note,
		         "Mesen2: open bus, undocumented opcodes and the frame IRQ "
		         "are modelled as hardware does; decimal mode is ignored, "
		         "not refused");
	}
	return machine;
}

extern "C" void nes_free(nes *machine)
{
	if (!machine)
		return;
	live.erase(std::remove(live.begin(), live.end(), machine), live.end());
	if (live.empty()) {
		HullNesAccess = nullptr;
		HullNesInterrupt = nullptr;
	}
	if (machine->cpu)
		machine->emu->UnregisterInputProvider(&machine->input);
	machine->emu->Release();
	delete machine->emu;
	delete machine;
}

extern "C" const nes_header *nes_header_of(const nes *machine)
{
	return &machine->header;
}

extern "C" const char *nes_version(void)
{
	return "hull-nes " HULL_VERSION " (Mesen2 b9fa69dd)";
}

/* --- advancing ---------------------------------------------------------- */

extern "C" uint64_t nes_cycles(const nes *machine)
{
	return machine->cpu->GetState().CycleCount;
}

extern "C" int nes_step(nes *machine, char *, size_t)
{
	uint64_t before = nes_cycles(machine);
	machine->cpu->Exec();
	return (int)(nes_cycles(machine) - before);
}

/* At or past the NMI scanline's dot 1 -- inside vblank, up to the end of
 * the last line before the pre-render one. */
static int in_vblank(nes *machine)
{
	NesPpuState state;
	machine->ppu->GetState(state);
	int nmi = (int)state.NmiScanline;
	return state.Scanline > nmi || (state.Scanline == nmi && state.Cycle >= 1);
}

extern "C" int nes_frame(nes *machine, char *, size_t)
{
	uint64_t before = nes_cycles(machine);
	uint64_t taken = machine->nmi_total;
	int was = in_vblank(machine);
	for (;;) {
		taken = machine->nmi_total;
		machine->cpu->Exec();
		int now = in_vblank(machine);
		if (now && !was)
			break;
		was = now;
	}
	/* vblank began in that last instruction. Its NMI was taken in it, or
	 * -- vblank having begun in the instruction's last cycle -- is latched
	 * and will be taken after the next one: credit it to this frame now,
	 * and not again when it is taken. */
	NesPpuState state;
	machine->ppu->GetState(state);
	uint64_t owed = machine->nmi_total;
	if (machine->nmi_total == taken && state.StatusFlags.VerticalBlank
	    && state.Control.NmiOnVerticalBlank)
		owed++;
	machine->nmi_last = (unsigned)(owed > machine->nmi_credited ? owed - machine->nmi_credited : 0);
	if (owed > machine->nmi_credited)
		machine->nmi_credited = owed;
	return (int)(nes_cycles(machine) - before);
}

extern "C" int nes_run_to(nes *machine, uint64_t target, char *, size_t)
{
	uint64_t before = nes_cycles(machine);
	while (nes_cycles(machine) < target)
		machine->cpu->Exec();
	return (int)(nes_cycles(machine) - before);
}

/* --- rewind ------------------------------------------------------------- */

/* Uncompressed, so a blob of a given machine is the same size each time.
 * The core's state, then one byte of the shim's own: whether an NMI was
 * credited to the last frame but not yet taken, so a restored machine
 * does not count it again when it is. */
static std::string serialize(const nes *machine)
{
	std::ostringstream out;
	machine->emu->Serialize(out, false, 0);
	out.put(machine->nmi_credited > machine->nmi_total ? 1 : 0);
	return out.str();
}

extern "C" size_t nes_state_size(const nes *machine)
{
	return serialize(machine).size();
}

extern "C" void nes_save(const nes *machine, void *buf)
{
	std::string blob = serialize(machine);
	memcpy(buf, blob.data(), blob.size());
}

extern "C" int nes_load(nes *machine, const void *blob, size_t length,
                        char *why, size_t cap)
{
	if (length < 2) {
		say(why, cap, "not a state blob of this core");
		return -1;
	}
	const char *bytes = (const char *)blob;
	std::istringstream in(std::string(bytes, length - 1));
	uint32_t format = SaveStateManager::FileFormatVersion;
	DeserializeResult result = machine->emu->Deserialize(in, format, false,
	                                                     std::nullopt, false);
	if (result != DeserializeResult::Success) {
		say(why, cap, "not a state blob of this core");
		return -1;
	}
	machine->nmi_total = 0;
	machine->nmi_credited = bytes[length - 1] ? 1 : 0;
	return 0;
}

/* --- the state blocks --------------------------------------------------- */

/* Copy a memory of the core's into `out` of `cap` bytes, zero-filling past
 * its end; the bytes the core had. */
static size_t copy_memory(const nes *machine, MemoryType type, uint8_t *out, size_t cap)
{
	ConsoleMemoryInfo info = machine->emu->GetMemory(type);
	size_t n = info.Memory ? info.Size : 0;
	if (n > cap)
		n = cap;
	if (n)
		memcpy(out, info.Memory, n);
	memset(out + n, 0, cap - n);
	return n;
}

extern "C" void nes_cpu(const nes *machine, nes_cpu_state *out)
{
	NesCpuState &state = machine->cpu->GetState();
	out->pc = state.PC;
	out->a = state.A;
	out->x = state.X;
	out->y = state.Y;
	out->s = state.SP;
	out->p = state.PS;
	out->cycles = state.CycleCount;
}

extern "C" void nes_cpu_ram(const nes *machine, uint8_t out[2048])
{
	copy_memory(machine, MemoryType::NesInternalRam, out, 2048);
}

/* Work RAM where the board has it, else its battery-backed RAM. */
extern "C" void nes_prg_ram(const nes *machine, uint8_t out[8192])
{
	if (!copy_memory(machine, MemoryType::NesWorkRam, out, 8192))
		copy_memory(machine, MemoryType::NesSaveRam, out, 8192);
}

extern "C" void nes_ppu(const nes *machine, nes_ppu_state *out)
{
	NesPpuState state;
	machine->ppu->GetState(state);
	const PpuControlFlags &c = state.Control;
	const PpuMaskFlags &m = state.Mask;
	/* $2000's nametable bits live in t (bits 10-11), as on hardware. */
	out->ctrl = (uint8_t)(((state.TmpVideoRamAddr >> 10) & 3)
	                      | (c.VerticalWrite ? 0x04 : 0)
	                      | (c.SpritePatternAddr ? 0x08 : 0)
	                      | (c.BackgroundPatternAddr ? 0x10 : 0)
	                      | (c.LargeSprites ? 0x20 : 0)
	                      | (c.SecondaryPpu ? 0x40 : 0)
	                      | (c.NmiOnVerticalBlank ? 0x80 : 0));
	out->mask = (uint8_t)((m.Grayscale ? 0x01 : 0)
	                      | (m.BackgroundMask ? 0x02 : 0)
	                      | (m.SpriteMask ? 0x04 : 0)
	                      | (m.BackgroundEnabled ? 0x08 : 0)
	                      | (m.SpritesEnabled ? 0x10 : 0)
	                      | (m.IntensifyRed ? 0x20 : 0)
	                      | (m.IntensifyGreen ? 0x40 : 0)
	                      | (m.IntensifyBlue ? 0x80 : 0));
	out->status = (uint8_t)((state.StatusFlags.SpriteOverflow ? 0x20 : 0)
	                        | (state.StatusFlags.Sprite0Hit ? 0x40 : 0)
	                        | (state.StatusFlags.VerticalBlank ? 0x80 : 0));
	out->oam_addr = state.SpriteRamAddr;
	out->v = state.VideoRamAddr;
	out->t = state.TmpVideoRamAddr;
	out->x = state.ScrollX;
	out->w = state.WriteToggle ? 1 : 0;
	out->scanline = state.Scanline;
	out->dot = (int)state.Cycle;
}

extern "C" void nes_nametables_physical(const nes *machine, uint8_t out[2048])
{
	copy_memory(machine, MemoryType::NesNametableRam, out, 2048);
}

extern "C" void nes_palette(const nes *machine, uint8_t out[32])
{
	copy_memory(machine, MemoryType::NesPaletteRam, out, 32);
}

extern "C" void nes_oam(const nes *machine, uint8_t out[256])
{
	copy_memory(machine, MemoryType::NesSpriteRam, out, 256);
}

extern "C" size_t nes_chr_ram(const nes *machine, uint8_t *out, size_t cap)
{
	if (!machine->header.chr_banks)
		return copy_memory(machine, MemoryType::NesChrRam, out, cap);
	return 0;
}

/* The last COMPLETE frame: Mesen swaps its output buffers at line 240, so
 * from vblank on the finished picture is the one it calls previous. The
 * emphasis bits above the six-bit index are dropped. */
extern "C" void nes_framebuffer(const nes *machine, uint8_t out[256 * 240])
{
	uint16_t *buffer = machine->ppu->GetScreenBuffer(true);
	for (size_t i = 0; i < 256 * 240; i++)
		out[i] = (uint8_t)(buffer[i] & 0x3f);
}

/* --- input, the logs, the mapper ---------------------------------------- */

extern "C" void nes_input(nes *machine, unsigned port, uint8_t buttons)
{
	if (port < 2)
		machine->input.buttons[port] = buttons;
}

extern "C" int nes_nmi_delivered(const nes *machine)
{
	return machine->nmi_last != 0;
}

extern "C" void nes_log_accesses(nes *machine, int on)
{
	machine->logging = on != 0;
}

extern "C" size_t nes_log_drain(nes *machine, nes_access *out, size_t cap)
{
	size_t n = std::min(cap, machine->log.size());
	std::copy(machine->log.begin(), machine->log.begin() + (long)n, out);
	machine->log.erase(machine->log.begin(), machine->log.begin() + (long)n);
	return n;
}

extern "C" size_t nes_apu_log(nes *machine, nes_apu_write *out, size_t cap)
{
	size_t n = std::min(cap, machine->apu.size());
	std::copy(machine->apu.begin(), machine->apu.begin() + (long)n, out);
	machine->apu.erase(machine->apu.begin(), machine->apu.begin() + (long)n);
	return n;
}

/* A register of the mapper's, by the name Mesen's debugger shows it under:
 * its byte value, or -1 where the mapper has none of that name. */
static int mapper_entry(const CartridgeState &state, const char *name)
{
	for (uint32_t i = 0; i < state.CustomEntryCount && i < 200; i++) {
		const MapperStateEntry &entry = state.CustomEntries[i];
		if (strcmp((const char *)entry.Name, name) != 0)
			continue;
		if (entry.Type == MapperStateValueType::String)
			return (int)(entry.RawValue & 0xff);
		return entry.Value[0];
	}
	return -1;
}

extern "C" size_t nes_mapper_regs(const nes *machine, uint8_t *out, size_t cap)
{
	if (machine->header.mapper != 1)
		return 0;
	CartridgeState *state = new CartridgeState(machine->console->GetMapper()->GetState());
	int field[6] = {
		mapper_entry(*state, "Write Count"),
		mapper_entry(*state, "Shift Register"),
		/* control: mirroring 0-1, PRG mode 2-3, CHR mode 4 */
		mapper_entry(*state, "Mirroring") | mapper_entry(*state, "PRG Mode") << 2
		                                  | mapper_entry(*state, "CHR Mode") << 4,
		mapper_entry(*state, "CHR Bank ($0000)"),
		mapper_entry(*state, "CHR Bank ($1000)"),
		/* prg: the bank 0-3, WRAM disabled 4 */
		mapper_entry(*state, "PRG Bank") | mapper_entry(*state, "WRAM Disabled") << 4,
	};
	delete state;
	size_t n = std::min(cap, (size_t)6);
	for (size_t i = 0; i < n; i++)
		out[i] = (uint8_t)field[i];
	return n;
}

/* The 16 KiB PRG ROM bank (the unit of nes_header.prg_banks) mapped at
 * `pc`, or NES_NO_BANK where `pc` is not in PRG ROM. */
extern "C" unsigned nes_prg_bank(const nes *machine, uint16_t pc)
{
	CartridgeState *state = new CartridgeState(machine->console->GetMapper()->GetState());
	unsigned page = pc >> 8;
	unsigned bank = NES_NO_BANK;
	if (state->PrgType[page] == PrgMemoryType::PrgRom && state->PrgMemoryOffset[page] >= 0)
		bank = (unsigned)state->PrgMemoryOffset[page] / 16384u;
	delete state;
	return bank;
}

/* The four logical nametables, $2000-$2FFF as the PPU addresses them
 * through the board's mirroring, read without side effects. */
extern "C" void nes_nametables_logical(const nes *machine, uint8_t out[4096])
{
	BaseMapper *mapper = machine->console->GetMapper();
	for (uint16_t i = 0; i < 4096; i++)
		out[i] = mapper->DebugReadVram((uint16_t)(0x2000 + i));
}
