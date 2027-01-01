"""mp_sound.py -- the I2S of an ESP32, C3, C6 or S3 under hull, MicroPython
its firmware (test/board_test.sh): what it plays by the WAV file of (speaker
FILE), what it hears by what it was given to hear, and `hull exec ID --
sound`; and what else a board tells of itself: its timer's rate, its UART's,
its own number and its temperature. The C6, whose MicroPython has no I2S, by
its registers. `mp_sound.py heard FILE` writes the file to hear.
Usage: mp_sound.py HULL ID OUTPUT CHIP PLAYED CLOCK SELECT DATA, OUTPUT the
run's, which the console's answers are read from. Every wait ends."""
import re
import struct
import subprocess
import sys
import time
import wave

if sys.argv[1] == "heard":
	with wave.open(sys.argv[2], "wb") as file:
		file.setnchannels(2)
		file.setsampwidth(2)
		file.setframerate(16000)
		file.writeframes(b"".join(struct.pack("<hh", i, -i) for i in range(16000)))
	sys.exit()

hull, machine, output, chip, played = sys.argv[1:6]
clock, select, data = map(int, sys.argv[6:9])
console = subprocess.Popen([hull, "exec", machine, "--", "console"], stdin=subprocess.PIPE,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
asked = 0


def do(lines, seconds=20):
	"""The lines run, and what they gave `r`, told from the echo by a number."""
	global asked
	asked += 1
	for line in [b"\x05"] + [line.encode() + b"\r" for line in lines] + \
	            [b"print('s_%%d' %% %d, r)\r" % asked, b"\x04"]:
		console.stdin.write(line)
		console.stdin.flush()
		time.sleep(0.3)
	end = time.monotonic() + seconds
	while time.monotonic() < end:
		found = re.search(rb"\ns_%d ([^\r\n]*)\r?\n" % asked, open(output, "rb").read())
		if found:
			return found.group(1).decode()
		time.sleep(0.1)
	return "nothing"


def say(*words):
	return subprocess.run([hull, "exec", machine, "--", *words], capture_output=True, text=True,
	                      timeout=60).stdout.strip()


def frames(path, rate):
	"""A stereo file's frames, those before the first sound left out."""
	try:
		with wave.open(path) as file:
			if (file.getnchannels(), file.getsampwidth(), file.getframerate()) != (2, 2, rate):
				return []
			got = list(struct.iter_unpack("<hh", file.readframes(file.getnframes())))
	except (OSError, EOFError, wave.Error):
		return []
	while got and got[0] == (0, 0):
		got.pop(0)
	return got


time.sleep(1)
# A period of 100 ms; the C6's MicroPython reckons with half its timer's clock.
said = do(["import time, machine, esp32", "from machine import Timer, UART, Pin", "n = []",
           "t = Timer(0, period=100, callback=lambda t: n.append(time.ticks_ms()))",
           "while len(n) < 5: pass", "", "t.deinit()", "r = (n[4] - n[1]) // 3"])
wanted = 50 if chip == "esp32c6" else 100
print("timer right" if said.isdigit() and abs(int(said) - wanted) <= 5 else "timer " + said)
said = re.search(r"baudrate=(\d+)", do(["r = UART(1, 115200)"]))
print("uart right" if said and abs(int(said.group(1)) - 115200) < 600 else "uart", said and said.group(1))
if chip == "esp32":
	# The radio's own clock, the access point's, which its beacons are reckoned by.
	said = do(["from machine import mem32 as m", "def beacon():", "    m[0x3ff75010] = 2", "    return m[0x3ff75054]", "",
	           "t = time.ticks_us(); a = beacon(); time.sleep_ms(50); b = beacon()",
	           "r = b - a, time.ticks_diff(time.ticks_us(), t)"])
	# By the board's own clock, not by 50 ms: a loaded host may wake it late.
	went = re.fullmatch(r"\((\d+), (\d+)\)", said)
	print("radio clock right" if went and int(went.group(1)) >= 50000 and
	      0 <= int(went.group(2)) - int(went.group(1)) < 2000 else "radio clock " + said)
print("number", do(["r = machine.unique_id().hex()"]))
if chip != "esp32":
	print("temperature", do(["r = esp32.mcu_temperature()"]))


def counted():
	"""What the touch pad on GPIO 4 reads, and `r` of it."""
	return int(do(["r = t.read()"]) or 0)


if chip in ("esp32", "esp32s3"):
	do(["from machine import TouchPad", "t = TouchPad(Pin(4)); r = 0"])
	reads = [counted()]
	for state in "on", "off":
		say("touch", "4", state)
		reads.append(counted())
	alone, finger, after = reads
	print("touch right" if alone == after and (finger < alone / 2 if chip == "esp32" else finger > alone * 1.3) and
	      alone else f"touch {reads}")
	# An empty card slot on its second general-purpose bus.
	said = do(["r = 'a card'", "try: machine.SDCard(slot=2, width=1, sck=%d, miso=%d, mosi=%d, cs=%d).info()" %
	           ((18, 19, 23, 5) if chip == "esp32" else (12, 13, 11, 10)),
	           "except OSError as e: r = 'no card', e.errno == 116", ""], 30)
	print("slot", said)

if chip == "esp32c6":
	# A ring of 500 frames sent again and again, 480 received, both at 160 MHz / 26 / 2 / 64.
	rate, first = 48077, [(i, -i) for i in range(1, 501)] * 4
	said = do(["import struct, uctypes", "from machine import mem32 as m", "at = uctypes.addressof",
	           "p = bytearray(b''.join(struct.pack('<hh', i, -i) for i in range(1, 501)))", "h = bytearray(3840)",
	           "d = bytearray(12); e = bytearray(12)", "own = 0xc0000000",
	           "struct.pack_into('<III', d, 0, own | 2000 << 12 | 2000, at(p), at(d))",
	           "struct.pack_into('<III', e, 0, 1 << 31 | 3840, at(h), 0)",
	           "g = 0x60080000; i = 0x6000c000; c = 0x60096000", "m[c + 0x6c] = 1; m[c + 0xbc] = 1",
	           "m[c + 0x70] = m[c + 0x78] = 1 << 22 | 2 << 20 | 26 << 12; m[c + 0x74] = m[c + 0x7c] = 0",
	           f"for pin, signal in ({clock}, 13), ({select}, 14), ({data}, 15):",
	           "    Pin(pin, Pin.OUT); m[0x60091554 + 4 * pin] = signal", "",
	           f"m[0x60091154 + 4 * 15] = 1 << 7 | {data + 1}",
	           "m[g + 0x100 + 0xc0] = m[g + 0xa0 + 0xc0] = 3",
	           "w = 1 << 29 | 31 << 24 | 31 << 18 | 1 << 7", "m[i + 0x2c] = w | 15 << 13; m[i + 0x28] = w | 15 << 13",
	           "m[i + 0x50] = m[i + 0x54] = 1 << 16 | 3; m[i + 0x64] = 3840",
	           "m[g + 0xe0 + 0xc0] = 1 << 21 | at(d) & 0xfffff; m[g + 0x80 + 0xc0] = 1 << 22 | at(e) & 0xfffff",
	           "f = 1 << 15 | 1 << 19", "m[i + 0x24] = f | 1 << 8; m[i + 0x20] = f | 1 << 3 | 1 << 8",
	           "m[i + 0x24] = f | 4; m[i + 0x20] = f | 1 << 3 | 4", "time.sleep_ms(200)",
	           "r = m[g + 0x10] >> 1 & 1, struct.unpack('<6h', h[1920:1932])"])
	# The left slot's sample at 16 kHz where the 48 kHz one falls.
	at = 480 * 16000 / (160e6 / 26 / 2 / 64)
	hears = "(1, (%s))" % ", ".join(f"{n}, {-n}" for n in (round(at + k * 0.3328) for k in range(3)))
	print("heard right" if said == hears else f"heard {said} for {hears}")
	print(say("sound"))
	print("pins", say("pin", str(clock)), say("pin", str(select)), say("pin", str(data)))
	do(["m[i + 0x24] = f; m[i + 0x20] = f; r = 0"])
	last = "sent"
else:
	rate, first = 16000, [(i, -i) for i in range(1, 1001)] * 4
	wires = f"sck=Pin({clock}), ws=Pin({select}), sd=Pin({data}), ibuf=8000"
	do(["import struct", "from machine import I2S",
	    "p = bytearray(b''.join(struct.pack('<hh', i, -i) for i in range(1, 1001)))",
	    f"o = I2S(0, {wires}, mode=I2S.TX, bits=16, format=I2S.STEREO, rate=16000)",
	    "r = sum(o.write(p) for _ in range(4))"])
	print(say("sound"))
	print("pins", say("pin", str(clock)), say("pin", str(select)), say("pin", str(data)))
	said = do(["time.sleep_ms(400); o.deinit(); h = bytearray(4000)",
	           f"o = I2S(0, {wires}, mode=I2S.RX, bits=16, format=I2S.STEREO, rate=16000)",
	           "o.readinto(h); o.readinto(h); o.deinit()",
	           "v = struct.unpack('<2000h', h); r = v[1], v[2] - v[0], v[1998] - v[0], v[0] + v[1]"])
	print("heard right" if re.fullmatch(r"\(-\d+, 1, 999, 0\)", said) else "heard " + said)
	last = "received"
got = frames(played, rate)
print("played right" if got[:len(first)] == first else f"played {len(got)} {got[:6]}")
print("after", " ".join(line for line in say("sound").split("\n") if f" {last} " in line).split(",")[0])
console.kill()
