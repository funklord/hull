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
#include "NES/NesControlManager.h"
#include "NES/NesCpu.h"
#include "NES/BaseNesPpu.h"
#include "NES/NesMemoryManager.h"
#include "NES/NesTypes.h"
#include "NES/BaseMapper.h"
#include "NES/NesDefaultVideoFilter.h"
#include "NES/Input/NesController.h"
#include "Shared/Interfaces/IInputProvider.h"
#include "Shared/Interfaces/IAudioDevice.h"
#include "Shared/Audio/SoundMixer.h"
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

/* The core's mix, as Mesen hands it to an audio device once a frame:
 * kept for nes_audio_drain, a second at most. */
struct sound : IAudioDevice {
	std::vector<int16_t> samples;

	void PlayBuffer(int16_t *buffer, uint32_t count, uint32_t, bool stereo) override
	{
		size_t n = stereo ? (size_t)count * 2u : (size_t)count;
		samples.insert(samples.end(), buffer, buffer + n);
		if (samples.size() > 2u * 48000u)
			samples.erase(samples.begin(), samples.end() - 2 * 48000);
	}
	void Stop() override {}
	void Pause() override {}
	void ProcessEndOfFrame() override {}
	string GetAvailableDevices() override { return ""; }
	void SetAudioDevice(string) override {}
	AudioStatistics GetStatistics() override { return {}; }
};

/* The logs are bounded: a log left on and never drained stops growing at
 * this many entries rather than taking the machine's memory. */
enum { LOG_CAP = 1 << 22, APU_CAP = 1 << 20 };

struct nes {
	Emulator   *emu;
	NesConsole *console;
	NesCpu     *cpu;
	BaseNesPpu *ppu;
	NesMemoryManager *memory;
	nes_header  header;
	nes_pins    pins;
	uint64_t    dropped = 0;       /* accesses the full log could not take */
	pads        input;
	sound       audio;
	bool        audio_on = false;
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
	if (!machine->logging)
		return;
	if (machine->log.size() >= LOG_CAP) {
		machine->dropped++;
		return;
	}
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

extern "C" void nes_pins_default(nes_pins *out)
{
	memset(out, 0, sizeof *out);
	out->ram_fill = 0x00;
	out->no_open_bus = 1;
	out->refuse_undocumented = 1;
	out->refuse_decimal = 1;
	out->no_frame_irq = 1;
	out->bus_conflicts = 1;
}

/*
 * Mesen takes UxROM's and CNROM's bus conflicts from the NES 2.0
 * submapper (1 none, 2 ANDed with the ROM byte) and, for an iNES 1.0
 * image, defaults to none. So the image it is given says which was asked:
 * an iNES 1.0 header is restated as NES 2.0 with the same mapper,
 * mirroring, PRG RAM and CHR RAM. Mesen's game database, which could
 * overrule it, is not in the fresh home folder, so it is never consulted.
 */
static void set_bus_conflicts(std::vector<uint8_t> &image, const nes_header &header, int on)
{
	uint8_t sub = on ? 2 : 1;
	if (!header.nes2) {
		image[7] = (uint8_t)((image[7] & 0xf0) | 0x08);
		image[9] = 0;
		uint8_t ram = 0;
		for (unsigned bytes = header.prg_ram_bytes; bytes > 64; bytes >>= 1)
			ram++;
		image[10] = header.prg_ram_bytes ? (uint8_t)(header.battery ? ram << 4 : ram) : 0;
		image[11] = header.chr_banks ? 0 : 0x07;     /* 64 << 7 = 8 KiB CHR RAM */
		image[12] = image[13] = image[14] = image[15] = 0;
		image[8] = 0;
	}
	image[8] = (uint8_t)((image[8] & 0x0f) | sub << 4);
}

extern "C" nes *nes_new(const uint8_t *rom, size_t length, const nes_pins *want,
                        nes_pins *got, char *why, size_t cap)
{
	nes_header header;
	nes_pins asked;
	if (want)
		asked = *want;
	else
		nes_pins_default(&asked);
	if (asked.ram_fill != 0x00 && asked.ram_fill != 0xff) {
		say(why, cap, "the core holds RAM at 0x00 or 0xff at power-on, no other fill");
		return nullptr;
	}
	if (nes_ines_parse(rom, length, &header, why, cap) < 0)
		return nullptr;
	if (make_home(why, cap) < 0)
		return nullptr;

	std::vector<uint8_t> image(rom, rom + length);
	int conflicts = header.mapper == 2 || header.mapper == 3;
	if (conflicts)
		set_bus_conflicts(image, header, asked.bus_conflicts);

	nes *machine = new nes();
	machine->header = header;
	machine->emu = new Emulator();
	machine->emu->Initialize(false);
	EmuSettings *settings = machine->emu->GetSettings();
	settings->SetFlag(EmulationFlags::TestMode);
	/* No pace of the core's own: its limiter slept a frame's time inside
	 * every nes_frame, after taking the pads and before the picture was
	 * done. Not the MaximumSpeed flag, which loading a ROM clears (its
	 * rewind manager does): the speed itself, 0 for unlimited. Who plays
	 * paces its own loop. */
	settings->GetEmulationConfig().EmulationSpeed = 0;
	NesConfig &config = settings->GetNesConfig();
	config.RamPowerOnState = asked.ram_fill ? RamState::AllOnes : RamState::AllZeros;
	config.RandomizeMapperPowerOnState = false;
	config.RandomizeCpuPpuAlignment = false;
	config.Port1.Type = ControllerType::NesController;
	config.Port2.Type = ControllerType::NesController;

	if (!machine->emu->LoadRom(VirtualFile(image.data(), image.size(), "rom.nes"), VirtualFile(), false)) {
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
	machine->memory = machine->console->GetMemoryManager();
	machine->emu->RunOnCallerThread();
	machine->emu->RegisterInputProvider(&machine->input);
	live.push_back(machine);
	HullNesAccess = on_access;
	HullNesInterrupt = on_interrupt;

	/* What the machine does: the refusals are the shim's own, before each
	 * instruction; open bus and the frame IRQ are the core's, always. */
	nes_pins &pins = machine->pins;
	pins = asked;
	pins.no_open_bus = 0;
	pins.no_frame_irq = 0;
	if (!conflicts)
		pins.bus_conflicts = 0;
	snprintf(pins.note, sizeof pins.note,
	         "Mesen2 b9fa69dd: open bus and the APU frame IRQ are always modelled as the "
	         "hardware does%s", conflicts ? "" : "; bus conflicts apply to mappers 2 and 3 only");
	if (got)
		*got = pins;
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
	if (machine->audio_on)
		machine->emu->GetSoundMixer()->RegisterAudioDevice(nullptr);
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

/* The 6502's documented opcodes (151), its jams, and the opcodes that do
 * a decimal-mode add or subtract (ADC, SBC, and RRA, ISC, $EB, which do
 * one inside). */
static const char documented[] =
        "00 01 05 06 08 09 0A 0D 0E 10 11 15 16 18 19 1D 1E 20 21 24 25 26 28 29 2A 2C 2D 2E "
        "30 31 35 36 38 39 3D 3E 40 41 45 46 48 49 4A 4C 4D 4E 50 51 55 56 58 59 5D 5E "
        "60 61 65 66 68 69 6A 6C 6D 6E 70 71 75 76 78 79 7D 7E 81 84 85 86 88 8A 8C 8D 8E "
        "90 91 94 95 96 98 99 9A 9D A0 A1 A2 A4 A5 A6 A8 A9 AA AC AD AE B0 B1 B4 B5 B6 B8 "
        "B9 BA BC BD BE C0 C1 C4 C5 C6 C8 C9 CA CC CD CE D0 D1 D5 D6 D8 D9 DD DE E0 E1 E4 "
        "E5 E6 E8 E9 EA EC ED EE F0 F1 F5 F6 F8 F9 FD FE";
static const char jams[] = "02 12 22 32 42 52 62 72 92 B2 D2 F2";
static const char decimal_ops[] =
        "61 65 69 6D 71 75 79 7D E1 E5 E9 ED F1 F5 F9 FD EB "
        "63 67 6F 73 77 7B 7F E3 E7 EF F3 F7 FB FF";

static int in_list(const char *list, uint8_t opcode)
{
	char hex[4];
	snprintf(hex, sizeof hex, "%02X", opcode);
	for (const char *p = list; *p; p += 3)
		if (p[0] == hex[0] && p[1] == hex[1])
			return 1;
	return 0;
}

/* One instruction, unless the pins refuse it: then the machine is left
 * at it, unexecuted and readable, and why says what and where. */
static int exec(nes *machine, char *why, size_t cap)
{
	NesCpuState &state = machine->cpu->GetState();
	uint16_t pc = state.PC;
	uint8_t opcode = machine->memory->DebugRead(pc);
	const char *refused = nullptr;
	if (in_list(jams, opcode))
		refused = "jam";
	else if (machine->pins.refuse_undocumented && !in_list(documented, opcode))
		refused = "undocumented opcode";
	else if (machine->pins.refuse_decimal && (state.PS & 0x08) && in_list(decimal_ops, opcode))
		refused = "decimal-mode add or subtract";
	if (refused) {
		if (why && cap)
			snprintf(why, cap, "%s $%02X at $%04X", refused, opcode, pc);
		return -1;
	}
	machine->cpu->Exec();
	return 0;
}

extern "C" int nes_step(nes *machine, char *why, size_t cap)
{
	uint64_t before = nes_cycles(machine);
	if (exec(machine, why, cap) < 0)
		return -1;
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

extern "C" int nes_frame(nes *machine, char *why, size_t cap)
{
	uint64_t before = nes_cycles(machine);
	uint64_t taken = machine->nmi_total;
	int was = in_vblank(machine);
	for (;;) {
		taken = machine->nmi_total;
		if (exec(machine, why, cap) < 0)
			return -1;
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

extern "C" int nes_run_to(nes *machine, uint64_t target, char *why, size_t cap)
{
	uint64_t before = nes_cycles(machine);
	while (nes_cycles(machine) < target)
		if (exec(machine, why, cap) < 0)
			return -1;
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
	out->p = (uint8_t)(state.PS | 0x20);   /* bit 5 has no storage: it reads 1 */
	out->cycles = state.CycleCount;
}

extern "C" void nes_cpu_ram(const nes *machine, uint8_t out[2048])
{
	copy_memory(machine, MemoryType::NesInternalRam, out, 2048);
}

extern "C" size_t nes_save_ram(const nes *machine, uint8_t *out, size_t cap)
{
	if (!machine->header.battery)
		return 0;
	ConsoleMemoryInfo info = machine->emu->GetMemory(MemoryType::NesSaveRam);
	if (!info.Memory)
		return 0;
	memcpy(out, info.Memory, info.Size < cap ? info.Size : cap);
	return info.Size;
}

extern "C" int nes_set_save_ram(nes *machine, const uint8_t *data, size_t length)
{
	if (!machine->header.battery)
		return -1;
	ConsoleMemoryInfo info = machine->emu->GetMemory(MemoryType::NesSaveRam);
	if (!info.Memory || info.Size != length)
		return -1;
	memcpy(info.Memory, data, length);
	return 0;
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

/* The last COMPLETE frame. Mesen swaps its output buffers as the
 * pre-render line begins (NesPpu.cpp, ProcessScanlineFirstCycle), not at
 * 240, which only sends the frame: from line 240 through vblank the
 * finished picture is the current buffer, and only from the pre-render
 * line on, the next being drawn, is it the one Mesen calls previous.
 * Taking previous always answered a frame late after nes_frame, which
 * stops in vblank (respec, 2026-12-14). */
static uint16_t *finished_buffer(const nes *machine)
{
	NesPpuState state;

	machine->ppu->GetState(state);
	return machine->ppu->GetScreenBuffer(state.Scanline < 240);
}

/* The emphasis bits above the six-bit index are dropped. */
extern "C" void nes_framebuffer(const nes *machine, uint8_t out[256 * 240])
{
	uint16_t *buffer = finished_buffer(machine);
	for (size_t i = 0; i < 256 * 240; i++)
		out[i] = (uint8_t)(buffer[i] & 0x3f);
}

/* --- input, the logs, the mapper ---------------------------------------- */

extern "C" void nes_input(nes *machine, unsigned port, uint8_t buttons)
{
	if (port < 2)
		machine->input.buttons[port] = buttons;
}

extern "C" void nes_input_now(nes *machine, unsigned port, uint8_t buttons)
{
	if (port >= 2)
		return;
	machine->input.buttons[port] = buttons;
	machine->console->GetControlManager()->UpdateInputState();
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
	if (n == 0)
		machine->dropped = 0;
	std::copy(machine->log.begin(), machine->log.begin() + (long)n, out);
	machine->log.erase(machine->log.begin(), machine->log.begin() + (long)n);
	return n;
}

/* Kept until a drain finds the log already empty, so a caller draining in
 * chunks reads it after the last one. */
extern "C" uint64_t nes_log_dropped(const nes *machine)
{
	return machine->dropped;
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
	if (machine->header.mapper == 2 || machine->header.mapper == 3) {
		if (cap < 1)
			return 0;
		CartridgeState *state = new CartridgeState(machine->console->GetMapper()->GetState());
		if (machine->header.mapper == 2)
			out[0] = (uint8_t)(state->PrgMemoryOffset[0x80] / 16384);
		else
			out[0] = (uint8_t)(state->ChrMemoryOffset[0] / 8192);
		delete state;
		return 1;
	}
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

extern "C" void nes_palette_rgb(const nes *machine, uint32_t out[512])
{
	/* Mesen's own 2C02 colours where no user palette was given, as its UI
	 * would seed one (nes/mesen2/0003). */
	NesConfig config = machine->emu->GetSettings()->GetNesConfig();
	if (!config.IsFullColorPalette && config.UserPalette[0x30] == 0)
		NesDefaultVideoFilter::GetDefaultPalette(config.UserPalette);
	NesDefaultVideoFilter::GetFullPalette(out, config, machine->ppu->GetPpuModel());
	for (int i = 0; i < 512; i++)
		out[i] &= 0xffffff;
}

extern "C" void nes_picture(const nes *machine, uint32_t out[256 * 240])
{
	uint32_t palette[512];
	nes_palette_rgb(machine, palette);
	uint16_t *buffer = finished_buffer(machine);
	for (size_t i = 0; i < 256 * 240; i++)
		out[i] = palette[buffer[i] & 0x1ff];
}

extern "C" void nes_audio(nes *machine, int on)
{
	machine->audio_on = on != 0;
	machine->emu->GetSettings()->GetAudioConfig().SampleRate = 48000;
	machine->emu->GetSettings()->GetAudioConfig().DisableDynamicSampleRate = true;
	/* Mesen's NES channel volumes default to 0 -- its UI sets them to
	 * 100 -- so the mix was silence, a tone included, until set here.
	 * The mixer reads them each frame; nothing but the mix uses them. */
	for (uint32_t &volume : machine->emu->GetSettings()->GetNesConfig().ChannelVolumes)
		volume = 100;
	machine->emu->GetSoundMixer()->RegisterAudioDevice(on ? &machine->audio : nullptr);
	if (!on)
		machine->audio.samples.clear();
}

extern "C" size_t nes_audio_drain(nes *machine, int16_t *out, size_t cap)
{
	std::vector<int16_t> &samples = machine->audio.samples;
	size_t n = std::min(cap, samples.size());
	std::copy(samples.begin(), samples.begin() + (long)n, out);
	samples.erase(samples.begin(), samples.begin() + (long)n);
	return n;
}
