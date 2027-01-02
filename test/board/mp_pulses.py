"""mp_pulses.py -- the PWM and the remote control of an ESP32, C3, C6 or S3
under hull, MicroPython its firmware (test/board_test.sh): a PWM's rate and
duty by `hull exec ID -- pin`, a fade of 50 ms by its registers, and by
`hull exec ID -- pulses` an infrared frame with its carrier, one that goes
round, and 150 lights' colours, a list ten times the peripheral's memory; and
the pins' pulls, and a frame put on a pin by `pulses N send`, as the RMT and as
the pin's interrupt hear it.
Usage: mp_pulses.py HULL ID OUTPUT CHIP PIN, OUTPUT the run's, which the
console's answers are read from, PIN and the one after it free. Every wait
ends."""
import re
import subprocess
import sys
import time

hull, machine, output, chip = sys.argv[1:5]
pin = int(sys.argv[5])
LIGHTS = 150
# LEDC's registers, INT_RAW among them and its bit for channel 0's fade
ledc, raw, bit = {"esp32": (0x3ff59000, 0x180, 8), "esp32c3": (0x60019000, 0xc0, 4),
                  "esp32s3": (0x60019000, 0xc0, 4), "esp32c6": (0x60007000, 0xc0, 4)}[chip]
console = subprocess.Popen([hull, "exec", machine, "--", "console"], stdin=subprocess.PIPE,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
asked = 0


def do(lines, seconds=20):
	"""The lines run, and what they gave `r`, told from the echo by a number."""
	global asked
	asked += 1
	for line in [b"\x05"] + [line.encode() + b"\r" for line in lines] + \
	            [b"print('u%s_%%d' %% %d, r)\r" % (str(pin).encode(), asked), b"\x04"]:
		console.stdin.write(line)
		console.stdin.flush()
		time.sleep(0.3)
	end = time.monotonic() + seconds
	while time.monotonic() < end:
		found = re.search(rb"\nu%d_%d ([^\r\n]*)\r?\n" % (pin, asked), open(output, "rb").read())
		if found:
			return found.group(1).decode()
		time.sleep(0.1)
	return "nothing"


def say(*words):
	return subprocess.run([hull, "exec", machine, "--", *words], capture_output=True, text=True,
	                      timeout=60).stdout.strip()


def colours(line):
	"""A frame's bytes: a bit is 1 where its high time is the longer."""
	highs = [int(word[2:]) for word in line.split() if word.startswith("1:")]
	return bytes(sum((ns > 600) << 7 - k for k, ns in enumerate(highs[i:i + 8]))
	             for i in range(0, len(highs) - 7, 8))


time.sleep(1)
do([f"import esp32, neopixel, time", "from machine import Pin, PWM, mem32 as m",
    f"p = PWM(Pin({pin}), freq=1000, duty_u16=16384)", "r = p.freq()"])
at = say("pin", str(pin)).split()
print("pwm", at[0] if at else at, "right" if len(at) == 3 and abs(float(at[1]) - 1000) < 5 and
      abs(float(at[2]) - 25) < 0.1 else at)

# Ten steps up of 100, five periods each, from nothing.
start = ["m[b + 260] = 0", "m[b + 256] = 1 | 5 << 1 | 100 << 11 | 10 << 21", "m[b + 384] = 1",
         "m[b + 12] = -0x80000000"] if chip == "esp32c6" else \
        ["m[b + 12] = -0x80000000 | 1 << 30 | 10 << 20 | 5 << 10 | 100"]
said = do([f"b, w = {ledc}, {ledc + raw}", f"m[w + 12] = {1 << bit}", "m[b + 8] = 0", *start,
           "m[b] = m[b] | 1 << 4; t = time.ticks_ms()", "time.sleep_ms(22)", "h = m[b + 16] >> 4",
           f"while not m[w] >> {bit} & 1 and time.ticks_diff(time.ticks_ms(), t) < 500: pass", "",
           "r = h, m[b + 16] >> 4, time.ticks_diff(time.ticks_ms(), t)"])
half, full, took = [int(n) for n in re.findall(r"\d+", said)] if said.count(",") == 2 else (0, 0, 0)
print("fade", "right" if 200 <= half <= 800 and full == 1000 and 45 <= took <= 80 else said)

say("pulses", str(pin + 1))
do([f"q = esp32.RMT(0, pin=Pin({pin + 1}), clock_div=80, tx_carrier=(38000, 33, 1))",
    "q.write_pulses((9000, 4500, 560, 560), 1)", "r = q.wait_done(timeout=500)"])
print("remote", say("pulses", str(pin + 1)))
do(["q.loop(True)", "q.write_pulses((50, 150), 1)", "time.sleep_ms(20); r = 1"])
print("round", say("pulses", str(pin + 1)), say("pin", str(pin + 1)))
do(["q.loop(False); r = q.wait_done(timeout=500); q.deinit()"])
print("idle", say("pin", str(pin + 1)))

do([f"n = neopixel.NeoPixel(Pin({pin + 1}), {LIGHTS})",
    f"for i in range({LIGHTS}): n[i] = (i * 3 & 255, i, 255 - i)", "", "n.write(); r = 1"])
frames = say("pulses", str(pin + 1)).split("\n")
want = bytes(v & 255 for i in range(LIGHTS) for v in (i, i * 3, 255 - i))
print("lights", "right" if len(frames) == 1 and colours(frames[0]) == want else
      f"{len(frames)} frames, {len(colours(frames[0]))} bytes: {frames[0][:200]}")

# A pin nothing drives rests where it is pulled: an ESP32's 4 by its RTC.
pulled = 4 if chip == "esp32" else pin + 1
said = do([f"r = [Pin(n, Pin.IN, pull).value() for n in ({pulled}, {pin + 1}) for pull in (Pin.PULL_UP, Pin.PULL_DOWN)]"])
print("pulls", "right" if said == "[1, 0, 1, 0]" else said)

# Levels put on the pin by `pulses N send`, heard by a receiver of the RMT's by
# its registers, in microseconds: where it is, its registers' CONF0, the words
# its channel writes, its interrupt's register and bit, and its signal's.
rmt, conf, words, raw, bit, signal = {
	"esp32": (0x3ff56000, 0x58, 0xf00, 0xa0, 22, 0x3ff44130 + 4 * 90),
	"esp32c3": (0x60016000, 0x18, 0x580, 0x38, 2, 0x60004154 + 4 * 51),
	"esp32s3": (0x60016000, 0x30, 0xb00, 0x70, 16, 0x60004154 + 4 * 81),
	"esp32c6": (0x60006000, 0x18, 0x580, 0x38, 2, 0x60091154 + 4 * 71)}[chip]
clock = {"esp32": "1", "esp32c3": f"m[{rmt + 0x68}] = 1 | 5 << 24", "esp32s3": f"m[{rmt + 0xc0}] = 1 | 5 << 24",
         "esp32c6": "m[0x60096030] = 5 << 20"}[chip]
block = 23 if chip in ("esp32c3", "esp32c6") else 24
# Its memory its own and from the start, then listening, what is under 200
# cycles of 80 MHz no pulse.
on = (1 << 17 | 1 << 5 | 1 << 2, 1 << 17 | 1 << 5 | 1 << 1 | 1 << 7 | 200 << 8) if chip == "esp32" else \
     (1 << 3 | 1 << 1, 1 << 15 | 1 << 3 | 1 | 1 << 4 | 200 << 5)
do([f"q = Pin({pin + 1}, Pin.IN, Pin.PULL_UP)", clock, f"m[{signal}] = {(1 << 6 if chip == 'esp32c3' else 1 << 7) | pin + 1}",
    f"m[{rmt + conf}] = 80 | 5000 << 8 | 1 << {block}", f"m[{rmt + conf + 4}] = {on[0]}", f"m[{rmt + raw + 12}] = {1 << bit}",
    f"m[{rmt + conf + 4}] = {on[1]}; r = 1"])
said = say("pulses", str(pin + 1), "send", "carrier 38000.0 33.0 1 1:2000000 0:1000000 1:560000 0:1000 1:300000\n")
said += do([f"t = time.ticks_ms()", f"while not m[{rmt + raw}] >> {bit} & 1 and time.ticks_diff(time.ticks_ms(), t) < 2000: pass",
            "", f"r = [(m[{rmt + words} + 4 * (i // 2)] >> 16 * (i % 2)) & 0xffff for i in range(4)], m[{rmt + raw}] >> {bit} & 1"])
heard = [int(n) for n in re.findall(r"\d+", said)]
print("heard", "right" if len(heard) == 5 and heard[4] == 1 and heard[3] == 0x8000 and
      all(abs(h - w) <= 1 for h, w in zip(heard, (2000, 0x8000 | 1000, 861))) else said)

# And by a firmware that times the edges itself, by the pin's interrupt.
do([f"m[{rmt + conf + 4}] = {on[0]}", "e = []", "q.irq(lambda _: e.append(time.ticks_us()), Pin.IRQ_FALLING | Pin.IRQ_RISING); r = 1"])
said = say("pulses", str(pin + 1), "send", "0:20000000 1:30000000 0:10000000")
said += do(["time.sleep_ms(200); q.irq(None); r = [time.ticks_diff(a, e[0]) // 1000 for a in e]"])
print("edges", "right" if re.fullmatch(r"\[0, (19|2\d), (49|5\d), (59|6\d)\]", said) else said)

# And a clock that goes on until it is stopped, its high time by the program.
do([f"import machine; c = Pin({pin + 1}, Pin.IN); r = 1"])
said = say("pulses", str(pin + 1), "clock", "50", "25")
said += do([f"r = sorted(machine.time_pulse_us(c, 1, 100000) for _ in range(5))[2]"])
stopped = say("pulses", str(pin + 1), "clock", "off") + do(["time.sleep_ms(50); r = machine.time_pulse_us(c, 1, 100000)"])
print("clock", "right" if re.fullmatch(r"\d+", said) and 4700 <= int(said) <= 5500 and stopped in ("-1", "-2") else
      (said, stopped))

# An ESP32's converter to a voltage, and its cosine, by SENS's registers.
if chip == "esp32":
	before = say("dac")
	do(["d = machine.DAC(Pin(25)); r = d.write(200)"])
	level = say("dac"), say("dac", "25")
	do(["m[0x3ff48898] = 1 << 16 | 8; m[0x3ff4889c] = 1 << 24 | 1 << 16 | 0xf0; r = 1"])
	print("dac", "right" if (before, *level, say("dac", "25")) ==
	      ("25=off 26=off", "25=200 26=off", "25=200", "25=cosine 976.6/2-16") else (before, *level, say("dac")))
console.terminate()
console.wait()
