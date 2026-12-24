/*
 * main.cpp -- hull-apple2: an Apple II, by AppleWin, out of process
 * (project.md #apple2).
 *
 *   hull-apple2 [machine flags] [--disk1 IMAGE] [--disk2 IMAGE] [--hdd IMAGE]
 *   hull-apple2 --version
 *
 * The machine flags:
 *
 *   --roms DIR          the user's own ROM dumps, by AppleWin's file names
 *                       (Apple2e_Enhanced.rom, DISK2.rom, ...): hull ships
 *                       none. The model's ROM must be there; a card's
 *                       missing ROM leaves the card without it.
 *   --model M           apple2, apple2-plus, apple2e, apple2e-enhanced (the
 *                       default)
 *   --slot N=CARD       slot 3: empty, videohd; 4: empty, mockingboard (the
 *                       default), mouse, phasor; 5: empty, z80, mockingboard,
 *                       phasor, sam; 7: empty, hdd. Slot 6 is the Disk II.
 *   --seed N            the power-on RAM's pattern and the Monitor's seed
 *                       from N (1 by default), so every start is the same;
 *                       `time` takes them from the clock, as AppleWin does
 *   --saves DIR         where a disk that is written is kept: the core
 *                       writes to a copy there, never to the image given.
 *                       Without it the disks are write-protected.
 *
 * Reads one request per line on stdin and writes one reply per line on
 * stdout, both s-expressions, as hull-nes does:
 *
 *   (ready (version "...") (model "...") (width W) (height H))
 *
 * or (error "why") and exit status 1, then requests:
 *
 *   (frame) (frames N)        run one frame, or N; (ok CYCLES); a frame
 *                             stopped in is finished, as the first
 *   (step) (step N)           N of the 6502's instructions (1), stopped
 *                             inside the frame; answered as (cpu), or (limit
 *                             N) after 600 frames that ran none
 *   (until PC [MAX])          the machine run until the 6502 is about to
 *   (until (PC ...) [MAX])    execute an instruction at PC (or at one of
 *                             them), stopped there: (reached CYCLES), the list
 *                             form (reached PC CYCLES); or after MAX frames
 *                             (600) have ended, (limit MAX). (save) and
 *                             (load) wait for the frame's end
 *   (type "TEXT")             queued into the keyboard, a key each time
 *                             the program takes one; \n is Return
 *   (key N)                   one key as typed, N the Apple II's code
 *   (stick N)                 the joystick held: N's bits 1 and 2 the
 *                             buttons (the Open and Solid Apple keys), 4 8
 *                             16 32 the stick at its left, right, top and
 *                             bottom; 0 lets go
 *   (cpu)                     (cpu (pc N) (a N) (x N) (y N) (p N) (s N) (cycles N))
 *   (memory ADDR LENGTH)      main RAM, hex
 *   (memory SPACE ADDR LENGTH)  main or aux, each its 64K as the machine
 *                             keeps it (the $D000 card's bank 1 at $C000),
 *                             or cpu, what the 6502 reads now
 *   (log on) (log off)        record every write the 6502 makes
 *   (log on regs)             and the registers as its instruction began
 *   (marks on) (marks off)    keep, afresh, or stop keeping a mark for each
 *                             of the 6502's 64K addresses: whether an
 *                             instruction's bytes were taken from it, and
 *                             the PC of the instruction that last read it
 *                             as data (stack and pointer reads included)
 *   (marks)                   (marks (size 65536) (executed (START LEN) ...)
 *                             (read (START LEN PC) ...)): runs of addresses
 *                             alike, as the 6502 addresses them -- main RAM,
 *                             or whatever the soft switches map there
 *   (drain)                   (writes (dropped N) (PC ADDR VALUE CYCLE) ...),
 *                             oldest first, the log emptied; PC the
 *                             instruction's, CYCLE counted from power-on;
 *                             under (log on regs), (PC ADDR VALUE CYCLE A X
 *                             Y P S), P as PHP would push it
 *   (text)                    the 40-column text screen, page 1, as 24 strings
 *   (insert DRIVE "IMAGE")    DRIVE 1 or 2; an image not a floppy's goes to
 *                             the hard disk
 *   (eject DRIVE)
 *   (screenshot "PATH")       the picture as it stands, a PPM
 *   (save) (load "HEX")       the whole machine
 *   (version) (quit)
 *
 * A reply is (ok ...), the block named as the request was, or (error
 * "why"). End of input ends it as (quit) does.
 *
 *   hull-apple2 --window [--frames N] [--screenshot PATH] [--view SOCKET]
 *               [--sound SOCKET] [--control SOCKET] [machine flags] [disks]
 *
 * plays it on an SDL window at 60 frames a second, the keyboard the
 * Apple II's, its sound on the default device where one opens. --view
 * and --sound serve the picture and sound as hull-nes's do
 * (play/serve.h), the header "hull-apple2 view 2 W H rgb" and
 * "hull-apple2 sound 2 44100 2 s16le"; each byte a viewer writes below
 * $80 is a key typed, and from $80 the joystick as it holds it, the low
 * bits (stick N)'s. On the window the Alt keys are the Apple keys and
 * the keypad, with Num Lock off, the stick. --control SOCKET takes the requests above from whoever
 * connects, between frames -- how `hull type` and `hull media change`
 * reach a running machine.
 *
 * A separate program, because it links the GPL-2-or-later core: hull
 * itself never does.
 */
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <csignal>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <ucontext.h>
#include <unistd.h>

#include <SDL.h>

#include "libretro.h"

#include "../play/serve.h"

/* hull's calls into the core (apple2/applewin/0002-hull-calls.patch). */
extern "C" {
void hull_apple2_type(const char *text);
void hull_apple2_key(unsigned char key);
void hull_apple2_cpu(unsigned short *pc, unsigned char *a, unsigned char *x, unsigned char *y,
                     unsigned char *p, unsigned char *s, unsigned long long *cycles);
bool hull_apple2_insert(int drive, const char *path);
bool hull_apple2_eject(int drive);
void hull_apple2_seed(unsigned int seed);
bool hull_apple2_read(int space, unsigned int addr, unsigned char *out, unsigned int length);
extern void (*hull_apple2_write_hook)(unsigned short pc, unsigned short addr, unsigned char value,
                                      unsigned long long cycle);
extern int hull_apple2_regs_wanted;
extern unsigned char hull_apple2_opcode_regs[5];
extern void (*hull_apple2_step_hook)(unsigned short pc, unsigned long long cycle);   /* 0005 */
extern unsigned int *hull_apple2_marks;
}

namespace {

/* --- the marks ------------------------------------------------------------ */

/* A word for each of the 6502's addresses while (marks on) asks: the top
 * bit once an instruction's bytes were taken from there, the next once it
 * was read as data, the reading instruction's PC in the low 16. */
const uint32_t MARK_EXECUTED = 0x80000000u, MARK_READ = 0x40000000u, MARK_PC = 0xFFFFu;
std::vector<uint32_t> marks;

/* (marks (size 65536) (executed (START LEN) ...) (read (START LEN PC) ...)):
 * runs of addresses alike -- taken as instructions; or read, last by the
 * instruction at PC. */
std::string put_marks()
{
	std::string out = "(marks (size " + std::to_string(marks.size()) + ") (executed";
	for (size_t i = 0, j; i < marks.size(); i = j) {
		for (j = i + 1; j < marks.size() && ((marks[j] ^ marks[i]) & MARK_EXECUTED) == 0; j++)
			;
		if (marks[i] & MARK_EXECUTED)
			out += " (" + std::to_string(i) + " " + std::to_string(j - i) + ")";
	}
	out += ") (read";
	for (size_t i = 0, j; i < marks.size(); i = j) {
		const uint32_t read = marks[i] & (MARK_READ | MARK_PC);
		for (j = i + 1; j < marks.size() && (marks[j] & (MARK_READ | MARK_PC)) == read; j++)
			;
		if (read & MARK_READ)
			out += " (" + std::to_string(i) + " " + std::to_string(j - i) + " " +
			       std::to_string(read & MARK_PC) + ")";
	}
	return out + "))";
}

/* --- the machine asked for ---------------------------------------------- */

struct model_name {
	const char *name;
	const char *option;     /* AppleWin's value for applewin_machine */
	const char *rom;        /* the file it needs */
};

const model_name models[] = {
	{ "apple2", "Apple II (original)", "Apple2.rom" },
	{ "apple2-plus", "Apple II Plus", "Apple2_Plus.rom" },
	{ "apple2e", "Apple //e (original)", "Apple2e.rom" },
	{ "apple2e-enhanced", "Apple //e (enhanced)", "Apple2e_Enhanced.rom" },
};

struct card_name {
	int         slot;
	const char *name;
	const char *option;
};

const card_name cards[] = {
	{ 3, "empty", "Empty" },       { 3, "videohd", "Video HD" },
	{ 4, "empty", "Empty" },       { 4, "mockingboard", "Mockingboard C" },
	{ 4, "mouse", "Mouse Card" },  { 4, "phasor", "Phasor" },
	{ 5, "empty", "Empty" },       { 5, "z80", "Z80 SoftCard" },
	{ 5, "mockingboard", "Mockingboard C" },
	{ 5, "phasor", "Phasor" },     { 5, "sam", "SAM" },
	{ 7, "empty", "Empty" },       { 7, "hdd", "Hard Disk Controller" },
};

struct settings {
	const model_name *model = &models[3];
	const char       *slot[8] = {};  /* AppleWin's values; NULL: its default */
	std::string       saves;
};

settings asked;

/* --- the libretro host -------------------------------------------------- */

std::vector<uint32_t> picture;      /* XRGB8888, width x height */
unsigned              width, height;
std::vector<int16_t>  samples;      /* this frame's, stereo */
bool                  verbose = getenv("HULL_APPLE2_LOG") != nullptr;

void log_line(enum retro_log_level level, const char *format, ...)
{
	if (level < RETRO_LOG_WARN && !verbose)
		return;
	va_list args;
	va_start(args, format);
	fputs("hull-apple2: ", stderr);
	vfprintf(stderr, format, args);
	va_end(args);
}

bool environment(unsigned command, void *data)
{
	switch (command) {
	case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
		static_cast<retro_log_callback *>(data)->log = log_line;
		return true;
	case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
		return *static_cast<const retro_pixel_format *>(data) == RETRO_PIXEL_FORMAT_XRGB8888;
	case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
		if (asked.saves.empty())
			return false;
		*static_cast<const char **>(data) = asked.saves.c_str();
		return true;
	case RETRO_ENVIRONMENT_GET_VARIABLE: {
		retro_variable *v = static_cast<retro_variable *>(data);
		v->value = nullptr;
		if (!strcmp(v->key, "applewin_machine"))
			v->value = asked.model->option;
		else if (!strncmp(v->key, "applewin_slot", 13) && v->key[13] >= '0' && v->key[13] <= '7'
		         && !v->key[14])
			v->value = asked.slot[v->key[13] - '0'];
		else if (!strcmp(v->key, "applewin_floppy_write_protect"))
			v->value = asked.saves.empty() ? "Enabled" : "Disabled";
		return v->value != nullptr;
	}
	case RETRO_ENVIRONMENT_SET_VARIABLES:
	case RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS:
	case RETRO_ENVIRONMENT_SET_CONTROLLER_INFO:
	case RETRO_ENVIRONMENT_SET_KEYBOARD_CALLBACK:
	case RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME:
	case RETRO_ENVIRONMENT_SET_MEMORY_MAPS:
	case RETRO_ENVIRONMENT_SET_SUPPORT_ACHIEVEMENTS:
		return true;
	case RETRO_ENVIRONMENT_SET_MESSAGE:
		if (verbose)
			fprintf(stderr, "hull-apple2: %s\n", static_cast<const retro_message *>(data)->msg);
		return true;
	default:
		return false;
	}
}

void video(const void *data, unsigned w, unsigned h, size_t pitch)
{
	if (!data)
		return;     /* the same frame again */
	if (w != width || h != height) {
		width = w;
		height = h;
		picture.assign(size_t(w) * h, 0);
	}
	for (unsigned y = 0; y < h; y++)
		memcpy(&picture[size_t(y) * w], static_cast<const uint8_t *>(data) + y * pitch, w * 4u);
}

size_t audio_batch(const int16_t *data, size_t frames)
{
	samples.insert(samples.end(), data, data + frames * 2);
	return frames;
}

void audio_sample(int16_t left, int16_t right)
{
	samples.push_back(left);
	samples.push_back(right);
}

void input_poll() {}

/* The joystick: its two buttons -- the Open and Solid Apple keys -- and
 * its stick pushed to an edge, as STICK_ bits; what the window's keys, a
 * (stick N) request and each viewer hold, joined. AppleWin reads it as a
 * libretro joypad on port 0: A and B the buttons, the pad the stick. */
enum {
	STICK_BUTTON0 = 1, STICK_BUTTON1 = 2, STICK_LEFT = 4, STICK_RIGHT = 8, STICK_UP = 16,
	STICK_DOWN = 32, STICK_ALL = 63
};
uint8_t stick_keys, stick_asked, stick_viewers[PLAY_CLIENTS];

uint8_t stick_now()
{
	uint8_t held = uint8_t(stick_keys | stick_asked);
	for (uint8_t v : stick_viewers)
		held = uint8_t(held | v);
	return held;
}

int16_t input_state(unsigned port, unsigned device, unsigned, unsigned id)
{
	if (port != 0 || device != RETRO_DEVICE_JOYPAD)
		return 0;
	const uint8_t held = stick_now();
	switch (id) {
	case RETRO_DEVICE_ID_JOYPAD_A:     return (held & STICK_BUTTON0) != 0;
	case RETRO_DEVICE_ID_JOYPAD_B:     return (held & STICK_BUTTON1) != 0;
	case RETRO_DEVICE_ID_JOYPAD_LEFT:  return (held & STICK_LEFT) != 0;
	case RETRO_DEVICE_ID_JOYPAD_RIGHT: return (held & STICK_RIGHT) != 0;
	case RETRO_DEVICE_ID_JOYPAD_UP:    return (held & STICK_UP) != 0;
	case RETRO_DEVICE_ID_JOYPAD_DOWN:  return (held & STICK_DOWN) != 0;
	default:                           return 0;
	}
}

/* --- requests ----------------------------------------------------------- */

/* A request: its word and up to two arguments, each a number or a string. */
struct request {
	std::string word;
	std::vector<std::string> args;
	std::vector<bool> quoted;
};

bool parse(const std::string &line, request &out, std::string &why)
{
	size_t i = 0;
	auto   skip = [&] { while (i < line.size() && isspace((unsigned char)line[i])) i++; };

	out = request();
	skip();
	if (i >= line.size() || line[i] != '(') {
		why = "a request is a list";
		return false;
	}
	i++;
	skip();
	while (i < line.size() && line[i] != ')' && !isspace((unsigned char)line[i]))
		out.word += line[i++];
	for (;;) {
		skip();
		if (i >= line.size()) {
			why = "the list is not closed";
			return false;
		}
		if (line[i] == ')')
			break;
		std::string arg;
		if (line[i] == '"') {
			for (i++; i < line.size() && line[i] != '"'; i++) {
				if (line[i] == '\\' && i + 1 < line.size()) {
					char c = line[++i];
					arg += c == 'n' ? '\n' : c == 'r' ? '\r' : c == 't' ? '\t' : c;
				} else {
					arg += line[i];
				}
			}
			if (i >= line.size()) {
				why = "a string is not closed";
				return false;
			}
			i++;
			out.quoted.push_back(true);
		} else if (line[i] == '(') {
			/* A list inside, as (until (PC ...)): one argument, its
			 * brackets kept; no deeper. */
			while (i < line.size() && line[i] != ')')
				arg += line[i++];
			if (i >= line.size()) {
				why = "the list is not closed";
				return false;
			}
			arg += line[i++];
			out.quoted.push_back(false);
		} else {
			while (i < line.size() && line[i] != ')' && !isspace((unsigned char)line[i]))
				arg += line[i++];
			out.quoted.push_back(false);
		}
		out.args.push_back(arg);
	}
	return !out.word.empty() || (why = "a request has a word", false);
}

std::string quote(const std::string &text)
{
	std::string out = "\"";
	for (unsigned char c : text) {
		if (c == '"' || c == '\\')
			out += '\\', out += char(c);
		else if (c == '\n')
			out += "\\n";
		else if (c < 0x20 || c > 0x7e)
			out += '?';
		else
			out += char(c);
	}
	return out + "\"";
}

bool number(const std::string &text, unsigned long long &out)
{
	char *end;
	errno = 0;
	out = strtoull(text.c_str(), &end, 0);
	return !text.empty() && !*end && errno == 0;
}

std::string hex(const uint8_t *bytes, size_t length)
{
	static const char digits[] = "0123456789abcdef";
	std::string out;
	out.reserve(length * 2);
	for (size_t i = 0; i < length; i++) {
		out += digits[bytes[i] >> 4];
		out += digits[bytes[i] & 15];
	}
	return out;
}

bool unhex(const std::string &text, std::vector<uint8_t> &out)
{
	if (text.size() % 2)
		return false;
	out.clear();
	for (size_t i = 0; i < text.size(); i += 2) {
		int high = isxdigit((unsigned char)text[i]) ? (text[i] <= '9' ? text[i] - '0' : (text[i] | 32) - 'a' + 10) : -1;
		int low = isxdigit((unsigned char)text[i + 1])
		              ? (text[i + 1] <= '9' ? text[i + 1] - '0' : (text[i + 1] | 32) - 'a' + 10) : -1;
		if (high < 0 || low < 0)
			return false;
		out.push_back(uint8_t(high << 4 | low));
	}
	return true;
}

unsigned long long cycles_now()
{
	unsigned short     pc;
	unsigned char      a, x, y, p, s;
	unsigned long long cycles;
	hull_apple2_cpu(&pc, &a, &x, &y, &p, &s, &cycles);
	return cycles;
}

/* The write log, (log on) to (drain): every write the 6502 makes, as
 * hull-nes's access log is respec's -- its instruction's PC, the address,
 * the value and the cycle. A million at most between drains, the rest
 * counted as dropped. */
struct logged_write {
	unsigned short     pc, address;
	unsigned char      value;
	unsigned long long cycle;
	unsigned char      regs[5];   /* A X Y P S, under (log on regs) */
};
std::vector<logged_write> write_log;
unsigned long long        write_log_dropped;

void log_write(unsigned short pc, unsigned short address, unsigned char value, unsigned long long cycle)
{
	if (write_log.size() >= 1000000) {
		write_log_dropped++;
		return;
	}
	write_log.push_back({ pc, address, value, cycle, {} });
	if (hull_apple2_regs_wanted)
		memcpy(write_log.back().regs, hull_apple2_opcode_regs, sizeof write_log.back().regs);
}

/* One character of the text screen: the Apple II's screen code, normal,
 * inverse or flashing, as the ASCII it shows. */
char screen_char(uint8_t code)
{
	uint8_t c = code & 0x7f;
	if (code < 0x80)
		c = code & 0x3f;            /* inverse and flashing: upper case only */
	if (c < 0x20)
		c = uint8_t(c + 0x40);
	return c == 0x7f ? ' ' : char(c);
}

/* --- stopping inside a frame: (step) and (until) ------------------------- */

/* As hull-genesis's and hull-32x's: the frames run in a context of their
 * own, on a stack of their own, and the core's step hook (0005), called
 * before each instruction while one is asked for, switches back to the
 * requests when a stop is met, between two of the 6502's instructions
 * with the rest of the machine where it is. The next request that runs
 * the machine switches back in. Where a frame stands is the core's loop's
 * locals, which no state holds, so (save) and (load) wait for its end.
 * An interrupt's entry is a pass through the hook with no instruction of
 * the program's, and counts as one. --window runs as it always did. */
constexpr size_t frames_stack_size = 8u << 20;

ucontext_t             requests_context, frames_context;
void                  *frames_stack;
bool                   in_frame;           /* stopped inside one */
bool                   frame_ended;
unsigned long long     fired;              /* the hook's calls while it is set */
unsigned long long     stop_at;            /* (step): the call to stop at; 0 none */
std::vector<unsigned>  until_pcs;          /* ascending, for step_hook */
unsigned               reached;
unsigned short         stop_pc;            /* the 6502 at the stop: its PC, */
unsigned long long     stop_cycle;         /* the cycle from power-on, */
unsigned char          stop_regs[5];       /* A X Y P S, P from the loop's flags */

void step_hook(unsigned short pc, unsigned long long cycle)
{
	bool stop = false;

	fired++;
	if (stop_at != 0 && fired == stop_at)
		stop = true;
	if (!stop && std::binary_search(until_pcs.begin(), until_pcs.end(), pc)) {
		stop    = true;
		reached = pc;
	}
	if (!stop || frames_stack == nullptr)
		return;
	stop_pc    = pc;
	stop_cycle = cycle;
	memcpy(stop_regs, hull_apple2_opcode_regs, sizeof stop_regs);
	frame_ended = false;
	swapcontext(&frames_context, &requests_context);
}

void frames_loop()
{
	for (;;) {
		samples.clear();
		retro_run();
		frame_ended = true;
		swapcontext(&frames_context, &requests_context);
	}
}

/* The machine run until the frame under way ends, 1, or a stop is met
 * inside it, 0; -1 where the frames' stack cannot be had. The hook is set
 * only while a stop is asked for. */
int run_on()
{
	if (frames_stack == nullptr) {
		void *stack = mmap(nullptr, frames_stack_size, PROT_READ | PROT_WRITE,
		                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
		if (stack == MAP_FAILED) {
			fprintf(stderr, "hull-apple2: no stack of %zu bytes for the frames: %s\n", frames_stack_size,
			        strerror(errno));
			return -1;
		}
		getcontext(&frames_context);
		frames_context.uc_stack.ss_sp   = stack;
		frames_context.uc_stack.ss_size = frames_stack_size;
		frames_context.uc_link          = nullptr;
		makecontext(&frames_context, frames_loop, 0);
		frames_stack = stack;
	}
	hull_apple2_step_hook = stop_at != 0 || !until_pcs.empty() ? step_hook : nullptr;
	frame_ended = false;
	swapcontext(&requests_context, &frames_context);
	in_frame = !frame_ended;
	return frame_ended ? 1 : 0;
}

/* (cpu): at a stop, the 6502 as the hook saw it, the core's own registers
 * then holding the flags in its loop's locals; else the core's. */
std::string put_cpu()
{
	unsigned short     pc;
	unsigned char      ra, x, y, p, s;
	unsigned long long cycles;
	if (in_frame) {
		pc = stop_pc, ra = stop_regs[0], x = stop_regs[1], y = stop_regs[2], p = stop_regs[3];
		s = stop_regs[4], cycles = stop_cycle;
	} else {
		hull_apple2_cpu(&pc, &ra, &x, &y, &p, &s, &cycles);
	}
	char out[160];
	snprintf(out, sizeof out, "(cpu (pc %u) (a %u) (x %u) (y %u) (p %u) (s %u) (cycles %llu))", pc, ra, x,
	         y, p, s, cycles);
	return out;
}

/* The reply to one request, or "" for (quit). */
/* The whole machine's state in a file, hull snapshot's: written whole by
 * a rename. */
static bool save_state_file(const std::string &path, std::string &why)
{
	std::vector<uint8_t> blob(retro_serialize_size());
	if (blob.empty() || !retro_serialize(blob.data(), blob.size())) {
		why = "the machine cannot be saved";
		return false;
	}
	const std::string temporary = path + ".new";
	FILE             *f = fopen(temporary.c_str(), "wb");
	bool              ok = f && fwrite(blob.data(), 1, blob.size(), f) == blob.size();
	if (f && fclose(f) != 0)
		ok = false;
	if (ok && rename(temporary.c_str(), path.c_str()) != 0)
		ok = false;
	if (!ok) {
		why = path + " cannot be written: " + strerror(errno);
		remove(temporary.c_str());
		return false;
	}
	fprintf(stderr, "hull-apple2: the machine's state written to %s, %zu bytes\n", path.c_str(),
	        blob.size());
	return true;
}

static bool load_state_file(const std::string &path, std::string &why)
{
	FILE *f = fopen(path.c_str(), "rb");
	if (!f) {
		why = path + " cannot be read: " + strerror(errno);
		return false;
	}
	std::vector<uint8_t> blob;
	uint8_t              chunk[65536];
	size_t               got;
	while ((got = fread(chunk, 1, sizeof chunk, f)) > 0)
		blob.insert(blob.end(), chunk, chunk + got);
	fclose(f);
	if (blob.empty() || !retro_unserialize(blob.data(), blob.size())) {
		why = path + " is not a state of this machine's: the core refused it";
		return false;
	}
	fprintf(stderr, "hull-apple2: the machine's state read from %s, %zu bytes\n", path.c_str(),
	        blob.size());
	return true;
}

std::string answer(const request &r, bool &quit)
{
	unsigned long long n, m;
	const std::vector<std::string> &a = r.args;

	quit = false;
	if (r.word == "quit") {
		quit = true;
		return "(ok)";
	}
	if (r.word == "version") {
		retro_system_info info;
		retro_get_system_info(&info);
		return "(version " + quote(std::string("hull-apple2 ") + HULL_VERSION + ", AppleWin "
		                           + info.library_version) + ")";
	}
	if (r.word == "frame" || r.word == "frames") {
		n = 1;
		if (r.word == "frames" && (a.size() != 1 || !number(a[0], n) || n == 0 || n > 36000))
			return "(error \"(frames N): N from 1 to 36000\")";
		/* A frame stopped in is finished, and is the first. */
		unsigned long long before = in_frame ? stop_cycle : cycles_now();
		stop_at = 0;
		until_pcs.clear();
		for (unsigned long long i = 0; i < n; i++)
			if (run_on() < 0)
				return "(error \"the frames cannot be run: no stack for them\")";
		return "(ok " + std::to_string(cycles_now() - before) + ")";
	}
	if (r.word == "step") {
		/* (step [N]): N of the 6502's instructions (1); from a stop the
		 * one there is the first. 600 frames' ends running none is said. */
		n = 1;
		if (a.size() > 1 || (a.size() == 1 && (!number(a[0], n) || n == 0)))
			return "(error \"(step [N]), N from 1\")";
		stop_at = fired + n + (in_frame ? 0 : 1);
		until_pcs.clear();
		int got;
		unsigned long long ended = 0;
		while ((got = run_on()) == 1 && ++ended < 600)
			;
		stop_at = 0;
		hull_apple2_step_hook = nullptr;
		if (got < 0)
			return "(error \"the frames cannot be stopped inside: no stack for them\")";
		if (got == 1) {
			fprintf(stderr, "hull-apple2: (step %llu) ran 600 frames without the 6502 running them\n", n);
			return "(limit " + std::to_string(ended) + ")";
		}
		return put_cpu();
	}
	if (r.word == "until") {
		/* (until PC [MAX]) or (until (PC ...) [MAX]): the machine run until
		 * the 6502 is about to execute an instruction at one of them,
		 * stopped there, or MAX frames (600) have ended. */
		const bool listed = !a.empty() && !a[0].empty() && a[0][0] == '(';
		unsigned long long max = 600, ended = 0, pc;
		until_pcs.clear();
		if (a.empty() || a.size() > 2 || (a.size() == 2 && (!number(a[1], max) || max == 0)))
			return "(error \"(until PC [MAX]) or (until (PC ...) [MAX]), MAX frames from 1\")";
		std::vector<std::string> pcs;
		if (listed) {
			std::string inner = a[0].substr(1, a[0].size() - 2), word;
			for (char c : inner + " ") {
				if (isspace((unsigned char)c)) {
					if (!word.empty())
						pcs.push_back(word);
					word.clear();
				} else {
					word += c;
				}
			}
		} else {
			pcs.push_back(a[0]);
		}
		for (const std::string &text : pcs) {
			if (!number(text, pc) || pc > 0xFFFF) {
				until_pcs.clear();
				return "(error \"(until ...), of the 6502's addresses\")";
			}
			until_pcs.push_back(unsigned(pc));
		}
		if (until_pcs.empty())
			return "(error \"(until PC [MAX]) or (until (PC ...) [MAX])\")";
		std::sort(until_pcs.begin(), until_pcs.end());
		stop_at = 0;
		int got;
		while ((got = run_on()) == 1 && ++ended < max)
			;
		until_pcs.clear();
		hull_apple2_step_hook = nullptr;
		if (got < 0)
			return "(error \"the frames cannot be stopped inside: no stack for them\")";
		if (got == 1)
			return "(limit " + std::to_string(ended) + ")";
		return listed ? "(reached " + std::to_string(reached) + " " + std::to_string(stop_cycle) + ")"
		              : "(reached " + std::to_string(stop_cycle) + ")";
	}
	if (r.word == "type") {
		if (a.size() != 1 || !r.quoted[0])
			return "(error \"(type \\\"TEXT\\\")\")";
		hull_apple2_type(a[0].c_str());
		return "(ok)";
	}
	if (r.word == "stick") {
		if (a.size() != 1 || !number(a[0], n) || n > STICK_ALL)
			return "(error \"(stick N): N the bits held, 1 and 2 the buttons, 4 8 16 32 left right "
			       "up down\")";
		stick_asked = uint8_t(n);
		return "(ok)";
	}
	if (r.word == "key") {
		if (a.size() != 1 || !number(a[0], n) || n > 0x7f)
			return "(error \"(key N): N from 0 to 127\")";
		hull_apple2_key(static_cast<unsigned char>(n));
		return "(ok)";
	}
	if (r.word == "cpu")
		return put_cpu();
	if ((r.word == "save" || r.word == "load" || r.word == "save-to" || r.word == "load-from") && in_frame)
		/* Where a frame stands is no state's: finished first. */
		return "(error \"the machine is stopped inside a frame, which no state holds: (frames 1) ends it\")";
	if (r.word == "memory") {
		/* (memory ADDR LENGTH) is main RAM; (memory SPACE ADDR LENGTH)
		 * names it: main or aux, each 64K as the machine keeps it -- the
		 * $D000 card's bank 1 at $C000..$CFFF, its bank 2 and the high
		 * RAM at $D000 on -- or cpu, what the 6502 reads now. */
		int         space = 0;
		size_t      at = 0;
		if (a.size() == 3) {
			space = a[0] == "main" ? 0 : a[0] == "aux" ? 1 : a[0] == "cpu" ? 2 : -1;
			at = 1;
		}
		if ((a.size() != 2 && a.size() != 3) || space < 0 || !number(a[at], n) || !number(a[at + 1], m) ||
		    n > 0x10000 || m > 0x10000 - n)
			return "(error \"(memory [main|aux|cpu] ADDR LENGTH): within 64K\")";
		std::vector<uint8_t> bytes(m);
		if (!hull_apple2_read(space, unsigned(n), bytes.data(), unsigned(m)))
			return "(error \"no such memory: aux is a //e's\")";
		return "(memory \"" + hex(bytes.data(), m) + "\")";
	}
	if (r.word == "log") {
		if (a.empty() || a.size() > 2 || (a[0] != "on" && a[0] != "off") ||
		    (a.size() == 2 && (a[0] != "on" || a[1] != "regs")))
			return "(error \"(log on), (log on regs) or (log off)\")";
		hull_apple2_regs_wanted = a.size() == 2;
		hull_apple2_write_hook = a[0] == "on" ? log_write : nullptr;
		return "(ok)";
	}
	if (r.word == "marks") {
		/* (marks on) keeps, afresh, a mark for each of the 6502's 64K
		 * addresses, which the core sets (apple2/applewin/0004); (marks
		 * off) stops setting them and keeps what was set. */
		if (a.size() == 1 && a[0] == "on") {
			marks.assign(0x10000, 0);
			hull_apple2_marks = marks.data();
			fprintf(stderr, "hull-apple2: marking the 6502's 64K: executed, and the last read's PC\n");
			return "(ok)";
		}
		if (a.size() == 1 && a[0] == "off") {
			hull_apple2_marks = nullptr;
			return "(ok)";
		}
		if (!a.empty())
			return "(error \"(marks on), (marks off) or (marks)\")";
		if (marks.empty())
			return "(error \"no marks: (marks on) first\")";
		return put_marks();
	}
	if (r.word == "drain") {
		std::string out = "(writes (dropped " + std::to_string(write_log_dropped) + ")";
		for (const logged_write &w : write_log)
			out += " (" + std::to_string(w.pc) + " " + std::to_string(w.address) + " " +
			       std::to_string(w.value) + " " + std::to_string(w.cycle) +
			       (hull_apple2_regs_wanted ? " " + std::to_string(w.regs[0]) + " " + std::to_string(w.regs[1]) +
			        " " + std::to_string(w.regs[2]) + " " + std::to_string(w.regs[3]) + " " +
			        std::to_string(w.regs[4]) : std::string()) + ")";
		write_log.clear();
		write_log_dropped = 0;
		return out + ")";
	}
	if (r.word == "text") {
		const uint8_t *ram = static_cast<const uint8_t *>(retro_get_memory_data(RETRO_MEMORY_SYSTEM_RAM));
		std::string out = "(text";
		for (int row = 0; row < 24; row++) {
			const uint8_t *line = ram + 0x400 + 0x80 * (row % 8) + 0x28 * (row / 8);
			std::string    text;
			for (int col = 0; col < 40; col++)
				text += screen_char(line[col]);
			out += " " + quote(text);
		}
		return out + ")";
	}
	if (r.word == "insert") {
		if (a.size() != 2 || !number(a[0], n) || (n != 1 && n != 2) || !r.quoted[1])
			return "(error \"(insert DRIVE \\\"IMAGE\\\"): DRIVE 1 or 2\")";
		if (!hull_apple2_insert(int(n - 1), a[1].c_str()))
			return "(error " + quote("cannot insert " + a[1]) + ")";
		return "(ok)";
	}
	if (r.word == "eject") {
		if (a.size() != 1 || !number(a[0], n) || (n != 1 && n != 2))
			return "(error \"(eject DRIVE): DRIVE 1 or 2\")";
		if (!hull_apple2_eject(int(n - 1)))
			return "(error \"no Disk II to eject from\")";
		return "(ok)";
	}
	if (r.word == "screenshot") {
		if (a.size() != 1 || !r.quoted[0] || a[0].empty())
			return "(error \"(screenshot \\\"PATH\\\")\")";
		FILE *f = fopen(a[0].c_str(), "wb");
		if (!f)
			return "(error " + quote("cannot write " + a[0] + ": " + strerror(errno)) + ")";
		fprintf(f, "P6\n%u %u\n255\n", width, height);
		for (uint32_t pixel : picture) {
			fputc(int(pixel >> 16 & 0xff), f);
			fputc(int(pixel >> 8 & 0xff), f);
			fputc(int(pixel & 0xff), f);
		}
		if (fclose(f) != 0)
			return "(error " + quote("cannot write " + a[0]) + ")";
		return "(ok)";
	}
	/* hull snapshot's, over --control: the state to a file and back. */
	if (r.word == "save-to" || r.word == "load-from") {
		if (a.size() != 1)
			return "(error \"(save-to \\\"PATH\\\") or (load-from \\\"PATH\\\")\")";
		std::string why;
		if (r.word == "save-to" ? !save_state_file(a[0], why) : !load_state_file(a[0], why))
			return "(error " + quote(why) + ")";
		return "(ok)";
	}
	if (r.word == "save") {
		std::vector<uint8_t> blob(retro_serialize_size());
		if (blob.empty() || !retro_serialize(blob.data(), blob.size()))
			return "(error \"the machine cannot be saved\")";
		return "(save \"" + hex(blob.data(), blob.size()) + "\")";
	}
	if (r.word == "load") {
		std::vector<uint8_t> blob;
		if (a.size() != 1 || !unhex(a[0], blob))
			return "(error \"(load \\\"HEX\\\")\")";
		if (!retro_unserialize(blob.data(), blob.size()))
			return "(error \"the blob is refused\")";
		return "(ok)";
	}
	return "(error " + quote("unknown request (" + r.word + ")") + ")";
}

std::string serve_line(const std::string &line, bool &quit)
{
	request     r;
	std::string why;
	quit = false;
	if (!parse(line, r, why))
		return "(error " + quote(why) + ")";
	return answer(r, quit);
}

/* --- --control ------------------------------------------------------- */

/* One client at a time, its requests answered between frames; the next
 * waits in the listener's backlog until it is done, so requests made one
 * after another -- `hull key`'s, each a connection -- are all answered. */
struct control {
	int         listener = -1;
	int         fd = -1;
	std::string in, out;
	const char *path = nullptr;
};

/* The client's requests read and answered; it is closed once it is gone
 * and has had its answers. */
void control_client(control &c)
{
	char    buffer[4096];
	ssize_t n;
	bool    gone = false;
	while ((n = read(c.fd, buffer, sizeof buffer)) > 0)
		c.in.append(buffer, size_t(n));
	if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR))
		gone = true;
	size_t end;
	while ((end = c.in.find('\n')) != std::string::npos) {
		bool quit;
		c.out += serve_line(c.in.substr(0, end), quit) + "\n";
		c.in.erase(0, end + 1);
		if (quit)
			gone = true;
	}
	while (!c.out.empty()) {
		n = send(c.fd, c.out.data(), c.out.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
		if (n > 0)
			c.out.erase(0, size_t(n));
		else if (n < 0 && errno != EAGAIN && errno != EINTR)
			c.out.clear(), gone = true;
		else
			break;
	}
	if (gone && c.out.empty()) {
		close(c.fd);
		c.fd = -1;
	}
}

void control_serve(control &c)
{
	/* A few clients a frame at most, so a stream of them cannot stall it. */
	for (int round = 0; round < 8 && c.listener >= 0; round++) {
		if (c.fd < 0) {
			int fd = accept4(c.listener, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
			if (fd < 0)
				return;
			c.fd = fd;
			c.in.clear();
			c.out.clear();
		}
		control_client(c);
		if (c.fd >= 0)
			return;
	}
}

/* --- --window ------------------------------------------------------- */

/* Asked to stop -- the engine's stop, a test's kill -- the window ends as
 * if closed, its sockets removed. */
volatile sig_atomic_t stopping;

void stop(int) { stopping = 1; }

static const char sound_header[] = "hull-apple2 sound 2 44100 2 s16le\n";

/* A viewer's bytes: below $80 a key typed; from $80 the joystick as it
 * holds it, the low six bits STICK_ bits. A viewer that goes lets go. */
void viewer_typed(void *, int i, const uint8_t *bytes, size_t length)
{
	for (size_t at = 0; at < length; at++) {
		if (bytes[at] < 0x80)
			hull_apple2_key(bytes[at]);
		else
			stick_viewers[i] = uint8_t(bytes[at] & STICK_ALL);
	}
}

void viewer_gone(void *, int i)
{
	stick_viewers[i] = 0;
}

/* A key from the window's keyboard, as the Apple II's code; 0 for none. */
unsigned char apple_key(const SDL_KeyboardEvent &k)
{
	switch (k.keysym.sym) {
	case SDLK_RETURN: case SDLK_KP_ENTER: return 0x0d;
	case SDLK_BACKSPACE: case SDLK_LEFT: return 0x08;
	case SDLK_RIGHT: return 0x15;
	case SDLK_UP: return 0x0b;
	case SDLK_DOWN: return 0x0a;
	case SDLK_ESCAPE: return 0x1b;
	case SDLK_TAB: return 0x09;
	case SDLK_DELETE: return 0x7f;
	default: break;
	}
	if ((k.keysym.mod & KMOD_CTRL) && k.keysym.sym >= SDLK_a && k.keysym.sym <= SDLK_z)
		return static_cast<unsigned char>(k.keysym.sym - SDLK_a + 1);
	return 0;
}

int play(long frames, const char *screenshot, const char *view, const char *sound,
         const char *control_path)
{
	uint64_t   played = 0;
	play_view  views;
	play_sound sounds;
	control    ctl;

	std::string view_header = "hull-apple2 view 2 " + std::to_string(width) + " "
	                          + std::to_string(height) + " rgb\n";
	play_sound_open(&sounds, "hull-apple2", sound, sound_header);
	play_view_open(&views, "hull-apple2", view, view_header.c_str(), size_t(width) * height * 3);
	views.input = viewer_typed;
	views.gone = viewer_gone;
	if (control_path) {
		ctl.listener = play_listen("hull-apple2", control_path);
		ctl.path = ctl.listener >= 0 ? control_path : nullptr;
	}

	if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) {
		fprintf(stderr, "hull-apple2: no screen: %s\n", SDL_GetError());
		return 1;
	}
	SDL_Window   *window = SDL_CreateWindow("hull-apple2", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
	                                        int(width) * 2, int(height) * 2, SDL_WINDOW_RESIZABLE);
	SDL_Renderer *renderer = window ? SDL_CreateRenderer(window, -1, 0) : nullptr;
	SDL_Texture  *texture = renderer ? SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888,
	                                                     SDL_TEXTUREACCESS_STREAMING, int(width), int(height))
	                                 : nullptr;
	if (!texture) {
		fprintf(stderr, "hull-apple2: no window: %s\n", SDL_GetError());
		SDL_Quit();
		return 1;
	}
	SDL_RenderSetLogicalSize(renderer, int(width), int(height));
	/* Run unseen, as under a viewer, the window is SDL's dummy: nothing is
	 * drawn on it, which took half of each frame, and slept as a screen's
	 * refresh would, with the frame's keys already read. */
	const bool seen = strcmp(SDL_GetCurrentVideoDriver(), "dummy") != 0;
	SDL_StartTextInput();

	SDL_AudioDeviceID speaker = 0;
	if (SDL_InitSubSystem(SDL_INIT_AUDIO) == 0) {
		SDL_AudioSpec want, have;
		SDL_zero(want);
		want.freq = 44100;
		want.format = AUDIO_S16SYS;
		want.channels = 2;
		want.samples = 1024;
		speaker = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
	}
	if (speaker)
		SDL_PauseAudioDevice(speaker, 0);
	else
		fprintf(stderr, "hull-apple2: no sound: %s\n", SDL_GetError());

	std::vector<uint8_t> rgb(size_t(width) * height * 3);
	const double period = 1.0 / 60.0;
	double       frequency = double(SDL_GetPerformanceFrequency());
	double       next = double(SDL_GetPerformanceCounter()) / frequency;
	long         count = 0;
	struct sigaction ask = {};
	ask.sa_handler = stop;
	sigaction(SIGTERM, &ask, nullptr);
	sigaction(SIGINT, &ask, nullptr);
	for (bool running = true; running && !stopping && (frames <= 0 || count < frames); count++) {
		SDL_Event event;
		while (SDL_PollEvent(&event)) {
			if (event.type == SDL_QUIT) {
				running = false;
			} else if (event.type == SDL_TEXTINPUT) {
				for (const char *t = event.text.text; *t; t++)
					if ((unsigned char)*t >= 0x20 && (unsigned char)*t < 0x7f)
						hull_apple2_key(static_cast<unsigned char>(*t));
			} else if (event.type == SDL_KEYDOWN) {
				unsigned char key = apple_key(event.key);
				if (key)
					hull_apple2_key(key);
			}
		}
		/* The Alt keys are the Apple keys, as on AppleWin's own window;
		 * the keypad, with Num Lock off so it types nothing, the stick. */
		{
			const Uint8 *down = SDL_GetKeyboardState(nullptr);
			const bool   pad = !(SDL_GetModState() & KMOD_NUM);
			stick_keys = uint8_t((down[SDL_SCANCODE_LALT] ? STICK_BUTTON0 : 0) |
			                     (down[SDL_SCANCODE_RALT] ? STICK_BUTTON1 : 0) |
			                     (pad && down[SDL_SCANCODE_KP_4] ? STICK_LEFT : 0) |
			                     (pad && down[SDL_SCANCODE_KP_6] ? STICK_RIGHT : 0) |
			                     (pad && down[SDL_SCANCODE_KP_8] ? STICK_UP : 0) |
			                     (pad && down[SDL_SCANCODE_KP_2] ? STICK_DOWN : 0));
		}
		control_serve(ctl);
		samples.clear();
		retro_run();
		played++;      // the streams' clock: a picture and its sound share it
		if (views.listener >= 0 && picture.size() == size_t(width) * height) {
			for (size_t i = 0; i < picture.size(); i++) {
				rgb[3 * i] = uint8_t(picture[i] >> 16);
				rgb[3 * i + 1] = uint8_t(picture[i] >> 8);
				rgb[3 * i + 2] = uint8_t(picture[i]);
			}
			play_view_frame(&views, rgb.data(), played);
		}
		play_sound_frame(&sounds, samples.data(), samples.size(), played);
		if (speaker && SDL_GetQueuedAudioSize(speaker) < 44100u * 4u / 5u)
			SDL_QueueAudio(speaker, samples.data(), Uint32(samples.size() * sizeof samples[0]));
		if (seen) {
			SDL_UpdateTexture(texture, nullptr, picture.data(), int(width * 4));
			SDL_RenderClear(renderer);
			SDL_RenderCopy(renderer, texture, nullptr, nullptr);
			SDL_RenderPresent(renderer);
		}
		next += period;
		double now = double(SDL_GetPerformanceCounter()) / frequency;
		if (next > now)
			play_view_wait(&views, next - now);
		else if (now - next > 0.25)
			next = now;
	}
	int status = 0;
	play_view_close(&views);
	play_sound_close(&sounds);
	if (ctl.fd >= 0)
		close(ctl.fd);
	if (ctl.listener >= 0) {
		close(ctl.listener);
		unlink(ctl.path);
	}
	if (screenshot) {
		FILE *f = fopen(screenshot, "wb");
		if (!f) {
			fprintf(stderr, "hull-apple2: cannot write %s\n", screenshot);
			status = 1;
		} else {
			fprintf(f, "P6\n%u %u\n255\n", width, height);
			for (uint32_t pixel : picture) {
				fputc(int(pixel >> 16 & 0xff), f);
				fputc(int(pixel >> 8 & 0xff), f);
				fputc(int(pixel & 0xff), f);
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

int usage()
{
	fprintf(stderr,
	        "usage: hull-apple2 [--roms DIR] [--model M] [--slot N=CARD]... [--saves DIR] [--seed N|time]\n"
	        "                   [--disk1 IMAGE] [--disk2 IMAGE] [--hdd IMAGE]\n"
	        "       hull-apple2 --window [--frames N] [--screenshot PATH] [--view SOCKET]\n"
	        "                   [--sound SOCKET] [--control SOCKET] [the same]\n"
	        "       hull-apple2 --version\n"
	        "requests on stdin, one per line; see apple2/main.cpp\n");
	return 2;
}

} // namespace

int main(int argc, char **argv)
{
	const char *roms = nullptr, *disk1 = nullptr, *disk2 = nullptr, *hdd = nullptr;
	const char *screenshot = nullptr, *view = nullptr, *sound = nullptr, *control_path = nullptr;
	const char *resume = nullptr;
	bool        window = false;
	long        frames = 0;
	unsigned    seed = 1;
	bool        seed_from_clock = false;

	for (int i = 1; i < argc; i++) {
		std::string flag = argv[i];
		const char *value = i + 1 < argc ? argv[i + 1] : nullptr;
		if (flag == "--version") {
			retro_system_info info;
			retro_set_environment(environment);  /* its log is hull-apple2's, quiet */
			retro_get_system_info(&info);
			printf("hull-apple2 %s (AppleWin %s)\n", HULL_VERSION, info.library_version);
			return 0;
		}
		if (flag == "--window") {
			window = true;
			continue;
		}
		if (!value)
			return usage();
		i++;
		if (flag == "--roms") {
			roms = value;
		} else if (flag == "--model") {
			asked.model = nullptr;
			for (const model_name &m : models)
				if (!strcmp(m.name, value))
					asked.model = &m;
			if (!asked.model) {
				fprintf(stderr, "hull-apple2: no model %s: apple2, apple2-plus, apple2e, apple2e-enhanced\n",
				        value);
				return 2;
			}
		} else if (flag == "--slot") {
			const char *card = strchr(value, '=');
			int         slot = value[0] - '0';
			bool        found = false;
			for (const card_name &c : cards)
				if (card && card == value + 1 && c.slot == slot && !strcmp(c.name, card + 1)) {
					asked.slot[slot] = c.option;
					found = true;
				}
			if (!found) {
				fprintf(stderr, "hull-apple2: no card %s: slot 3 empty|videohd, 4 empty|mockingboard|mouse|"
				                "phasor, 5 empty|z80|mockingboard|phasor|sam, 7 empty|hdd\n", value);
				return 2;
			}
		} else if (flag == "--saves") {
			asked.saves = value;
		} else if (flag == "--disk1") {
			disk1 = value;
		} else if (flag == "--disk2") {
			disk2 = value;
		} else if (flag == "--seed") {
			/* The power-on RAM and the Monitor's seed from N, the same at
			 * every start; `time`, from the clock, as AppleWin has it. */
			if (!strcmp(value, "time"))
				seed_from_clock = true;
			else
				seed = unsigned(strtoul(value, nullptr, 0));
		} else if (flag == "--hdd") {
			hdd = value;
		} else if (flag == "--frames") {
			frames = atol(value);
		} else if (flag == "--screenshot") {
			screenshot = value;
		} else if (flag == "--view") {
			view = value;
		} else if (flag == "--sound") {
			sound = value;
		} else if (flag == "--control") {
			control_path = value;
		} else if (flag == "--resume") {
			resume = value;
		} else {
			return usage();
		}
	}
	if (hdd && !asked.slot[7])
		asked.slot[7] = "Hard Disk Controller";

	/* The model's own ROM is checked here, so a missing one is said
	 * plainly; the core would end the process on it. */
	std::string rom_dir = roms ? roms : "";
	if (rom_dir.empty()) {
		const char *data = getenv("XDG_DATA_HOME");
		const char *home = getenv("HOME");
		if (data && *data)
			rom_dir = std::string(data) + "/hull/apple2-roms";
		else if (home)
			rom_dir = std::string(home) + "/.local/share/hull/apple2-roms";
	}
	std::string model_rom = rom_dir + "/" + asked.model->rom;
	if (access(model_rom.c_str(), R_OK) != 0) {
		std::string why = "no " + std::string(asked.model->rom) + " in " + rom_dir
		                  + ": hull ships none of Apple's ROMs; put your own dumps there, or name"
		                    " their directory with --roms";
		if (window)
			fprintf(stderr, "hull-apple2: %s\n", why.c_str());
		else
			printf("(error %s)\n", quote(why).c_str());
		return 1;
	}
	setenv("HULL_APPLE2_ROMS", rom_dir.c_str(), 1);

	if (!seed_from_clock)
		hull_apple2_seed(seed);
	retro_set_environment(environment);
	retro_set_video_refresh(video);
	retro_set_audio_sample(audio_sample);
	retro_set_audio_sample_batch(audio_batch);
	retro_set_input_poll(input_poll);
	retro_set_input_state(input_state);
	retro_init();

	retro_game_info game = {};
	game.path = disk1;
	if (!retro_load_game(disk1 ? &game : nullptr)) {
		std::string why = disk1 ? std::string("cannot start with ") + disk1 : "the machine does not start";
		if (window)
			fprintf(stderr, "hull-apple2: %s\n", why.c_str());
		else
			printf("(error %s)\n", quote(why).c_str());
		return 1;
	}
	bool ok = true;
	if (disk2 && !hull_apple2_insert(1, disk2)) {
		fprintf(stderr, "hull-apple2: cannot insert %s\n", disk2);
		ok = false;
	}
	if (hdd && !hull_apple2_insert(0, hdd)) {
		fprintf(stderr, "hull-apple2: cannot insert %s\n", hdd);
		ok = false;
	}
	retro_system_av_info av;
	retro_get_system_av_info(&av);
	/* The joystick on port 0, centred until something holds it. */
	retro_set_controller_port_device(0, RETRO_DEVICE_JOYPAD);
	width = av.geometry.base_width;
	height = av.geometry.base_height;
	picture.assign(size_t(width) * height, 0);

	int status = 0;
	if (!ok) {
		status = 1;
	} else if (window) {
		/* A state to start from, hull stop --save's: loaded, then gone. */
		std::string why;
		if (resume && !load_state_file(resume, why)) {
			fprintf(stderr, "hull-apple2: the saved state cannot be resumed: %s; `hull snapshot "
			        "delete FILE hull-saved` discards it\n", why.c_str());
			status = 1;
		} else {
			if (resume && unlink(resume) != 0)
				fprintf(stderr, "hull-apple2: %s was resumed and cannot be removed: %s\n", resume,
				        strerror(errno));
			else if (resume)
				fprintf(stderr, "hull-apple2: resumed from %s, which is spent\n", resume);
			status = play(frames, screenshot, view, sound, control_path);
		}
	} else {
		printf("(ready (version %s) (model %s) (width %u) (height %u))\n",
		       quote(std::string("hull-apple2 ") + HULL_VERSION).c_str(), quote(asked.model->name).c_str(),
		       width, height);
		fflush(stdout);
		std::string line;
		int         c;
		bool        quit = false;
		while (!quit && (c = getchar()) != EOF) {
			if (c != '\n') {
				line += char(c);
				continue;
			}
			std::string reply = serve_line(line, quit);
			line.clear();
			puts(reply.c_str());
			fflush(stdout);
		}
	}
	retro_unload_game();
	retro_deinit();
	return status;
}
