/*
 * snes.cpp -- snes.h over the vendored Mesen2 core's Super NES
 * (project.md #snes).
 *
 * Driven as nes.cpp drives the NES: the ROM loaded with stopRom=false,
 * which starts no emulation thread, Emulator::RunOnCallerThread (hull's
 * nes/mesen2/0001) doing what Run() would, and then the 65816 stepped by
 * SnesCpu::Exec on the caller's thread -- an instruction exact and
 * synchronous, a frame a loop of them. What the core does not say of
 * itself it tells through hull's hooks (nes/mesen2/0004): every access the
 * 65816 makes, every byte a DMA channel moves, and every frame the PPU
 * finishes.
 *
 * GPL-3, as the core is, so linked into hull-snes only.
 */
#include "pch.h"
#include "Shared/Emulator.h"
#include "Shared/EmuSettings.h"
#include "Shared/SettingTypes.h"
#include "Shared/MemoryType.h"
#include "Shared/MemoryOperationType.h"
#include "Shared/SaveStateManager.h"
#include "Shared/BaseControlManager.h"
#include "Shared/Audio/SoundMixer.h"
#include "Shared/Interfaces/IInputProvider.h"
#include "Debugger/AddressInfo.h"
#include "SNES/SnesConsole.h"
#include "SNES/SnesCpu.h"
#include "SNES/SnesPpu.h"
#include "SNES/SnesMemoryManager.h"
#include "SNES/SnesDmaController.h"
#include "SNES/DmaControllerTypes.h"
#include "SNES/MemoryMappings.h"
#include "SNES/BaseCartridge.h"
#include "SNES/CartTypes.h"
#include "SNES/Input/SnesController.h"
#include "Utilities/VirtualFile.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <vector>

#include "../nes/mesen.h"

extern "C" {
#include "snes.h"
}

/* The hooks hull's patch puts into the core (nes/mesen2/0004). */
extern void (*HullSnesAccess)(SnesCpu *cpu, uint32_t addr, uint8_t value, MemoryOperationType type);
extern void (*HullSnesDma)(SnesMemoryManager *memory, uint32_t addr, uint8_t value, bool read);
extern void (*HullSnesFrame)(SnesPpu *ppu, uint16_t *buffer, uint32_t width, uint32_t height,
                             bool overscan);

/* The controllers, as the console polls them at a frame's end: the
 * buttons snes_input last set, per port. */
struct pads : IInputProvider {
	uint16_t buttons[2] = {0, 0};

	bool SetInput(BaseControlDevice *device) override
	{
		SnesController *pad = dynamic_cast<SnesController *>(device);
		uint8_t port = device->GetPort();
		if (!pad || port > 1)
			return false;
		static const struct { int bit; uint16_t mask; } map[] = {
			{SnesController::Buttons::B, SNES_B}, {SnesController::Buttons::Y, SNES_Y},
			{SnesController::Buttons::Select, SNES_SELECT}, {SnesController::Buttons::Start, SNES_START},
			{SnesController::Buttons::Up, SNES_UP}, {SnesController::Buttons::Down, SNES_DOWN},
			{SnesController::Buttons::Left, SNES_LEFT}, {SnesController::Buttons::Right, SNES_RIGHT},
			{SnesController::Buttons::A, SNES_A}, {SnesController::Buttons::X, SNES_X},
			{SnesController::Buttons::L, SNES_L}, {SnesController::Buttons::R, SNES_R},
		};
		for (const auto &m : map)
			device->SetBitValue((uint8_t)m.bit, (buttons[port] & m.mask) != 0);
		return true;
	}
};

/* A log left on and never drained stops growing at this many entries. */
enum { LOG_CAP = 1 << 22 };

struct snes {
	Emulator          *emu;
	SnesConsole       *console;
	SnesCpu           *cpu;
	SnesPpu           *ppu;
	SnesMemoryManager *memory;
	SnesDmaController *dma;
	MemoryMappings    *mappings;
	pads               input;
	hull_mesen_sound   audio;
	bool               audio_on = false;
	uint32_t           pc = 0;          /* of the instruction under way */
	uint32_t           dma_pc = 0;      /* of the last write to $420B, which starts a DMA */
	bool               logging = false;
	bool               logging_reads = false;
	uint64_t           dropped = 0;
	std::vector<snes_access> log;
	std::vector<uint32_t> marks;        /* empty: not marking */
	std::vector<uint16_t> picture;      /* the last frame, as the PPU sent it */
	uint32_t           picture_width = 0, picture_height = 0;
	bool               picture_overscan = false;
};

static std::vector<snes *> live;

static void say(char *why, size_t cap, const char *text)
{
	if (why && cap)
		snprintf(why, cap, "%s", text);
}

/* The ROM's offset where the 65816 reads `address`, or -1 where it reads
 * no ROM there. */
static int64_t rom_offset(const snes *machine, uint32_t address)
{
	AddressInfo info = machine->mappings->GetAbsoluteAddress(address);
	if (info.Type != MemoryType::SnesPrgRom || info.Address < 0
	    || (size_t)info.Address >= machine->marks.size())
		return -1;
	return info.Address;
}

static void record(snes *machine, uint32_t address, uint8_t value, uint8_t kind)
{
	if (machine->log.size() >= LOG_CAP) {
		machine->dropped++;
		return;
	}
	machine->log.push_back({machine->pc, address & 0xffffff, machine->memory->GetMasterClock(),
	                        value, kind});
}

static void on_access(SnesCpu *cpu, uint32_t address, uint8_t value, MemoryOperationType type)
{
	snes *machine = nullptr;
	for (snes *m : live)
		if (m->cpu == cpu)
			machine = m;
	if (!machine)
		return;
	if (type == MemoryOperationType::ExecOpCode)
		machine->pc = address & 0xffffff;
	/* $420B in the banks that map the registers: a general-purpose DMA
	 * starts, a cycle or two later -- after the next opcode's fetch. */
	if (type == MemoryOperationType::Write && (address & 0xffff) == 0x420b && (address & 0x400000) == 0)
		machine->dma_pc = machine->pc;
	if (!machine->marks.empty()) {
		int64_t offset = rom_offset(machine, address);
		if (offset >= 0) {
			uint32_t &mark = machine->marks[(size_t)offset];
			if (type == MemoryOperationType::ExecOpCode || type == MemoryOperationType::ExecOperand)
				mark |= SNES_MARK_EXECUTED;
			else if (type == MemoryOperationType::Read)
				mark = (mark & SNES_MARK_EXECUTED) | SNES_MARK_READ | machine->pc;
		}
	}
	if (!machine->logging)
		return;
	switch (type) {
	case MemoryOperationType::Write:
		record(machine, address, value, SNES_WRITE);
		break;
	case MemoryOperationType::DummyWrite:
		record(machine, address, value, SNES_WRITE_DUMMY);
		break;
	case MemoryOperationType::Read:
		if (machine->logging_reads)
			record(machine, address, value, SNES_READ);
		break;
	default:
		break;
	}
}

static void on_dma(SnesMemoryManager *memory, uint32_t address, uint8_t value, bool read)
{
	snes *machine = nullptr;
	for (snes *m : live)
		if (m->memory == memory)
			machine = m;
	if (!machine)
		return;
	/* A general-purpose DMA's bytes are the instruction's that started it;
	 * an HDMA's, which runs on its own each line, the one it interrupts. */
	uint32_t pc = machine->pc;
	for (uint8_t channel = 0; channel < 8; channel++)
		if (machine->dma->GetChannelConfig(channel).DmaActive)
			pc = machine->dma_pc;
	if (read && !machine->marks.empty()) {
		int64_t offset = rom_offset(machine, address);
		if (offset >= 0) {
			uint32_t &mark = machine->marks[(size_t)offset];
			mark = (mark & SNES_MARK_EXECUTED) | SNES_MARK_DMA | pc;
		}
	}
	if (machine->logging && (!read || machine->logging_reads)) {
		uint32_t now = machine->pc;
		machine->pc = pc;
		record(machine, address, value, read ? SNES_DMA_READ : SNES_DMA_WRITE);
		machine->pc = now;
	}
}

static void on_frame(SnesPpu *ppu, uint16_t *buffer, uint32_t width, uint32_t height, bool overscan)
{
	for (snes *machine : live) {
		if (machine->ppu != ppu)
			continue;
		machine->picture.assign(buffer, buffer + (size_t)width * height);
		machine->picture_width = width;
		machine->picture_height = height;
		machine->picture_overscan = overscan;
	}
}

extern "C" snes *snes_new(const char *program, const uint8_t *rom, size_t length, int ram_fill,
                          char *why, size_t cap)
{
	if (ram_fill != 0x00 && ram_fill != 0xff && ram_fill != -1) {
		say(why, cap, "the core fills RAM with 0x00, 0xff or at random, no other fill");
		return nullptr;
	}
	if (length < 0x8000) {
		say(why, cap, "too short for a Super NES cartridge (32 KiB at least)");
		return nullptr;
	}
	if (hull_mesen_home(program, why, cap) < 0)
		return nullptr;

	snes *machine = new snes();
	machine->emu = new Emulator();
	machine->emu->Initialize(false);
	EmuSettings *settings = machine->emu->GetSettings();
	settings->SetFlag(EmulationFlags::TestMode);
	/* No pace of the core's own (nes.cpp says why), and so the PPU would
	 * skip drawing frames that come faster than every 10 ms: every frame
	 * drawn, for the picture is read after any of them. */
	settings->GetEmulationConfig().EmulationSpeed = 0;
	SnesConfig &config = settings->GetSnesConfig();
	config.DisableFrameSkipping = true;
	config.EnableRandomPowerOnState = false;
	config.RamPowerOnState = ram_fill == 0x00 ? RamState::AllZeros
	                       : ram_fill == 0xff ? RamState::AllOnes : RamState::Random;
	config.Port1.Type = ControllerType::SnesController;
	config.Port2.Type = ControllerType::SnesController;

	std::vector<uint8_t> image(rom, rom + length);
	if (!machine->emu->LoadRom(VirtualFile(image.data(), image.size(), "rom.sfc"), VirtualFile(), false)) {
		say(why, cap, "the core refused the image");
		machine->emu->Release();
		delete machine->emu;
		delete machine;
		return nullptr;
	}
	machine->console = dynamic_cast<SnesConsole *>(machine->emu->GetConsole().get());
	if (!machine->console) {
		say(why, cap, "the core did not load it as a Super NES cartridge");
		snes_free(machine);
		return nullptr;
	}
	machine->cpu = machine->console->GetCpu();
	machine->ppu = machine->console->GetPpu();
	machine->memory = machine->console->GetMemoryManager();
	machine->dma = machine->console->GetDmaController();
	machine->mappings = machine->memory->GetMemoryMappings();
	machine->emu->RunOnCallerThread();
	machine->emu->RegisterInputProvider(&machine->input);
	live.push_back(machine);
	HullSnesAccess = on_access;
	HullSnesDma = on_dma;
	HullSnesFrame = on_frame;
	machine->pc = snes_pc(machine);
	return machine;
}

extern "C" void snes_free(snes *machine)
{
	if (!machine)
		return;
	live.erase(std::remove(live.begin(), live.end(), machine), live.end());
	if (live.empty()) {
		HullSnesAccess = nullptr;
		HullSnesDma = nullptr;
		HullSnesFrame = nullptr;
	}
	if (machine->cpu)
		machine->emu->UnregisterInputProvider(&machine->input);
	if (machine->audio_on)
		machine->emu->GetSoundMixer()->RegisterAudioDevice(nullptr);
	machine->emu->Release();
	delete machine->emu;
	delete machine;
}

extern "C" void snes_cartridge_of(const snes *machine, snes_cartridge *out)
{
	BaseCartridge *cart = machine->console->GetCartridge();
	SnesCartInformation header = cart->GetHeader();
	size_t n = 0;

	memset(out, 0, sizeof *out);
	for (size_t i = 0; i < sizeof header.CartName && header.CartName[i]; i++)
		out->name[n++] = (header.CartName[i] >= 0x20 && header.CartName[i] < 0x7f) ? header.CartName[i] : '?';
	while (n > 0 && out->name[n - 1] == ' ')
		n--;
	out->name[n] = 0;
	out->map_mode = header.MapMode;
	out->rom_type = header.RomType;
	out->rom_size = cart->DebugGetPrgRomSize();
	out->sram_size = cart->DebugGetSaveRamSize();
	out->fps = machine->console->GetFps();
	out->pal = out->fps < 55.0;
}

extern "C" const char *snes_version(void)
{
	return "hull-snes " HULL_VERSION " (Mesen2 b9fa69dd)";
}

/* --- input -------------------------------------------------------------- */

extern "C" void snes_input(snes *machine, unsigned port, uint16_t buttons)
{
	if (port < 2)
		machine->input.buttons[port] = buttons;
}

extern "C" void snes_input_now(snes *machine, unsigned port, uint16_t buttons)
{
	if (port >= 2)
		return;
	machine->input.buttons[port] = buttons;
	machine->console->GetControlManager()->UpdateInputState();
}

/* --- advancing ---------------------------------------------------------- */

extern "C" void snes_step(snes *machine)
{
	machine->cpu->Exec();
}

extern "C" uint32_t snes_frames(const snes *machine)
{
	return machine->ppu->GetFrameCount();
}

extern "C" uint32_t snes_frame(snes *machine)
{
	uint32_t before = machine->ppu->GetFrameCount();
	while (machine->ppu->GetFrameCount() == before)
		machine->cpu->Exec();
	return machine->ppu->GetFrameCount();
}

extern "C" uint64_t snes_clock(const snes *machine)
{
	return machine->memory->GetMasterClock();
}

/* --- the CPU ------------------------------------------------------------ */

extern "C" void snes_cpu(const snes *machine, snes_cpu_state *out)
{
	SnesCpuState &state = machine->cpu->GetState();
	out->a = state.A;
	out->x = state.X;
	out->y = state.Y;
	out->s = state.SP;
	out->d = state.D;
	out->pc = state.PC;
	out->db = state.DBR;
	out->pb = state.K;
	out->p = state.PS;
	out->e = state.EmulationMode ? 1 : 0;
	out->stopped = state.StopState == SnesCpuStopState::WaitingForIrq ? 1
	             : state.StopState == SnesCpuStopState::Stopped ? 2 : 0;
	out->cycles = state.CycleCount;
}

extern "C" uint32_t snes_pc(const snes *machine)
{
	SnesCpuState &state = machine->cpu->GetState();
	return (uint32_t)state.K << 16 | state.PC;
}

/* What the chip does to a register a mode narrows: in emulation mode M
 * and X are set and the stack lives on page 1; with X set the index
 * registers' high bytes are zero. */
static void narrow(SnesCpuState &state)
{
	if (state.EmulationMode) {
		state.PS |= 0x30;
		state.SP = (uint16_t)(0x100 | (state.SP & 0xff));
	}
	if (state.PS & 0x10) {
		state.X &= 0xff;
		state.Y &= 0xff;
	}
}

extern "C" int snes_cpu_set(snes *machine, const char *name, uint32_t value)
{
	SnesCpuState &state = machine->cpu->GetState();
	if (!strcmp(name, "a"))
		state.A = (uint16_t)value;
	else if (!strcmp(name, "x"))
		state.X = (uint16_t)value;
	else if (!strcmp(name, "y"))
		state.Y = (uint16_t)value;
	else if (!strcmp(name, "s"))
		state.SP = (uint16_t)value;
	else if (!strcmp(name, "d"))
		state.D = (uint16_t)value;
	else if (!strcmp(name, "pc"))
		state.PC = (uint16_t)value;
	else if (!strcmp(name, "db"))
		state.DBR = (uint8_t)value;
	else if (!strcmp(name, "pb"))
		state.K = (uint8_t)value;
	else if (!strcmp(name, "p"))
		state.PS = (uint8_t)value;
	else if (!strcmp(name, "e"))
		state.EmulationMode = value != 0;
	else
		return -1;
	narrow(state);
	if (!strcmp(name, "pc") || !strcmp(name, "pb"))
		machine->pc = snes_pc(machine);
	return 0;
}

/* --- memory ------------------------------------------------------------- */

static MemoryType type_of(snes_space space)
{
	switch (space) {
	case SNES_WRAM:  return MemoryType::SnesWorkRam;
	case SNES_SRAM:  return MemoryType::SnesSaveRam;
	case SNES_ROM:   return MemoryType::SnesPrgRom;
	case SNES_VRAM:  return MemoryType::SnesVideoRam;
	case SNES_CGRAM: return MemoryType::SnesCgRam;
	case SNES_OAM:   return MemoryType::SnesSpriteRam;
	case SNES_ARAM:  return MemoryType::SpcRam;
	default:         return MemoryType::SnesMemory;
	}
}

extern "C" size_t snes_space_size(const snes *machine, snes_space space)
{
	if (space == SNES_BUS)
		return 1u << 24;
	ConsoleMemoryInfo info = machine->emu->GetMemory(type_of(space));
	return info.Memory ? info.Size : 0;
}

extern "C" int snes_read(const snes *machine, snes_space space, uint32_t at, uint8_t *out, size_t n)
{
	if ((size_t)at + n > snes_space_size(machine, space))
		return -1;
	if (space == SNES_BUS) {
		for (size_t i = 0; i < n; i++)
			out[i] = machine->memory->Peek((uint32_t)(at + i));
		return 0;
	}
	ConsoleMemoryInfo info = machine->emu->GetMemory(type_of(space));
	memcpy(out, (uint8_t *)info.Memory + at, n);
	return 0;
}

extern "C" int snes_poke(snes *machine, snes_space space, uint32_t at, const uint8_t *bytes, size_t n)
{
	if (space == SNES_BUS || (size_t)at + n > snes_space_size(machine, space))
		return -1;
	ConsoleMemoryInfo info = machine->emu->GetMemory(type_of(space));
	memcpy((uint8_t *)info.Memory + at, bytes, n);
	return 0;
}

/* --- the picture -------------------------------------------------------- */

/* The lines the PPU shows: without overscan, the 224 from its eighth
 * (Mesen blanks the 7 above and the 8 below); with it, all 239. */
extern "C" void snes_picture(const snes *machine, uint32_t *out, int *width, int *height)
{
	uint32_t w = machine->picture_width, h = machine->picture_height;
	bool     high = h > 300;
	uint32_t top = machine->picture_overscan ? 0 : (high ? 14 : 7);
	uint32_t shown = machine->picture_overscan ? h : (high ? 448 : 224);

	if (w == 0 || h < top + shown) {
		*width = *height = 0;
		return;
	}
	for (uint32_t y = 0; y < shown; y++) {
		for (uint32_t x = 0; x < w; x++) {
			uint16_t c = machine->picture[(size_t)(top + y) * w + x];
			uint32_t r = c & 0x1f, g = (c >> 5) & 0x1f, b = (c >> 10) & 0x1f;
			out[(size_t)y * w + x] = (r << 3 | r >> 2) << 16 | (g << 3 | g >> 2) << 8 | (b << 3 | b >> 2);
		}
	}
	*width = (int)w;
	*height = (int)shown;
}

/* --- the log ------------------------------------------------------------ */

extern "C" void snes_log(snes *machine, int on, int reads)
{
	machine->logging = on != 0;
	machine->logging_reads = on && reads;
}

extern "C" size_t snes_log_drain(snes *machine, snes_access *out, size_t cap)
{
	size_t n = std::min(cap, machine->log.size());
	if (n == 0)
		machine->dropped = 0;
	std::copy(machine->log.begin(), machine->log.begin() + (long)n, out);
	machine->log.erase(machine->log.begin(), machine->log.begin() + (long)n);
	return n;
}

extern "C" uint64_t snes_log_dropped(const snes *machine)
{
	return machine->dropped;
}

/* --- the marks ---------------------------------------------------------- */

extern "C" int snes_marks(snes *machine, int on, char *why, size_t cap)
{
	machine->marks.clear();
	machine->marks.shrink_to_fit();
	if (!on)
		return 0;
	uint32_t size = machine->console->GetCartridge()->DebugGetPrgRomSize();
	try {
		machine->marks.assign(size, 0);
	} catch (const std::bad_alloc &) {
		say(why, cap, "out of memory for the marks");
		return -1;
	}
	return 0;
}

extern "C" const uint32_t *snes_marks_of(const snes *machine, uint32_t *size)
{
	*size = (uint32_t)machine->marks.size();
	return machine->marks.empty() ? nullptr : machine->marks.data();
}

/* --- state -------------------------------------------------------------- */

/* Uncompressed, so a blob of a given machine is the same size each time. */
static std::string serialize(const snes *machine)
{
	std::ostringstream out;
	machine->emu->Serialize(out, false, 0);
	return out.str();
}

extern "C" size_t snes_state_size(const snes *machine)
{
	return serialize(machine).size();
}

extern "C" void snes_save(const snes *machine, void *buf)
{
	std::string blob = serialize(machine);
	memcpy(buf, blob.data(), blob.size());
}

extern "C" int snes_load(snes *machine, const void *blob, size_t length, char *why, size_t cap)
{
	std::istringstream in(std::string((const char *)blob, length));
	uint32_t format = SaveStateManager::FileFormatVersion;
	DeserializeResult result = machine->emu->Deserialize(in, format, false, std::nullopt, false);
	if (result != DeserializeResult::Success) {
		say(why, cap, "not a state blob of this core");
		return -1;
	}
	machine->pc = snes_pc(machine);
	return 0;
}

extern "C" size_t snes_save_ram(const snes *machine, uint8_t *out, size_t cap)
{
	ConsoleMemoryInfo info = machine->emu->GetMemory(MemoryType::SnesSaveRam);
	if (!info.Memory)
		return 0;
	memcpy(out, info.Memory, info.Size < cap ? info.Size : cap);
	return info.Size;
}

extern "C" int snes_set_save_ram(snes *machine, const uint8_t *data, size_t length)
{
	ConsoleMemoryInfo info = machine->emu->GetMemory(MemoryType::SnesSaveRam);
	if (!info.Memory || info.Size != length)
		return -1;
	memcpy(info.Memory, data, length);
	return 0;
}

/* --- sound -------------------------------------------------------------- */

extern "C" void snes_audio(snes *machine, int on)
{
	machine->audio_on = on != 0;
	machine->emu->GetSettings()->GetAudioConfig().SampleRate = 48000;
	machine->emu->GetSettings()->GetAudioConfig().DisableDynamicSampleRate = true;
	machine->emu->GetSoundMixer()->RegisterAudioDevice(on ? &machine->audio : nullptr);
	if (!on)
		machine->audio.samples.clear();
}

extern "C" size_t snes_audio_drain(snes *machine, int16_t *out, size_t cap)
{
	return machine->audio.drain(out, cap);
}
