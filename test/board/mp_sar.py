"""mp_sar.py -- MicroPython on an ESP32-C3, C6 or S3 under hull, its SARs
with an offset that differs by attenuation (test/board_test.sh). `hull exec
ID -- adc offset 1 40,60,80,100` (and ADC2's 30,50,70,90 where there is one),
then a reset, so that ESP-IDF's self-calibration searches each attenuation
again as the firmware starts. Over `hull exec -t ID -- console`:

  atten    ADC1's input 2 driven at 1234 and read by MicroPython at 0, 2.5,
           6 and 11 dB, each reading and the initial code then on the
           analog bus (block 69h's registers 1 and 0): 1234 at each, the code
           the offset at its attenuation
  ground   a one-time conversion of each SAR's padless channel (ADC1's Fh,
           the C3's ADC2 9; the S3's empty EN_PAD) with its input tied to its
           ground (block 69h's register 7, ENCAL_GND) and initial code 0, at
           each attenuation: the offset there, whatever a pad is driven at --
           the C3's input "2.9" is driven at 1000, which it is not
  open     the same with the ground open: a floating input, 2048 plus the
           offset

The bus and the registers are put back as they were. Usage: mp_sar.py HULL
ID c3|c6|s3. Bounded: every wait ends, and the console is closed."""
import os
import pty
import re
import select
import subprocess
import sys
import time

hull, machine, chip = sys.argv[1], sys.argv[2], sys.argv[3]
units = [1] if chip == "c6" else [1, 2]
offsets = {1: "40,60,80,100", 2: "30,50,70,90"}


def adc(*words):
	done = subprocess.run([hull, "exec", machine, "--", "adc", *words], capture_output=True, text=True, timeout=20)
	if done.returncode != 0:
		print("adc", words, done.stderr.strip())


for unit in units:
	adc("offset", str(unit), offsets[unit])
adc("2", "1234")
if chip == "c3":
	adc("2.9", "1000")

primary, secondary = pty.openpty()
child = subprocess.Popen([hull, "exec", "-t", machine, "--", "console"],
                         stdin=secondary, stdout=secondary, stderr=secondary)
os.close(secondary)
said = b""


def came(mark, start):
	"""What `mark` matches of what came since `start`, but for a word at the
	very end, which may not be all of it."""
	found = re.search(mark, said[start:])
	return None if found and start + found.end() == len(said) and said[-1:].isalnum() else found


def ask(text, mark=rb">>> ", seconds=20):
	"""What came that `mark`, a pattern, matches, having typed `text`."""
	global said
	start = len(said)
	for byte in (text + "\r").encode():
		os.write(primary, bytes([byte]))
		time.sleep(0.005)
	end = time.monotonic() + seconds
	while time.monotonic() < end and not came(mark, start):
		ready, _, _ = select.select([primary], [], [], 0.2)
		if ready:
			try:
				said += os.read(primary, 4096)
			except OSError:
				break
	found = came(mark, start)
	return found.group(0).decode(errors="replace") if found else "nothing"


# The analog bus' master, the SAR's registers, and ADC1's input 2's pin.
BUS = {"c3": 0x6000E000, "c6": 0x600AF800, "s3": 0x6000E000}[chip]
SETUP = r"""
from machine import mem32, ADC, Pin
M = %#x
def g(r):
 mem32[M] = 0x69 | r << 8
 return mem32[M] >> 16 & 255
def p(r, v):
 mem32[M] = 0x69 | r << 8 | v << 16 | 1 << 24
def code():
 return (g(1) & 15) << 8 | g(0)
def onetime(a, u, k):
 w = 1 << (31 - u) | (9 if u else 15) << 25 | k << 23
 mem32[a + 0x20] = w
 mem32[a + 0x20] = w | 1 << 29
 return mem32[a + (0x30 if u else 0x2c)] & 4095
def sens(a, u, k):
 r = a + (0x30 if u else 0x0c)
 t = a + (0x38 if u else 0x14)
 was, at = mem32[r], mem32[t]
 mem32[t] = k
 mem32[r] = 0
 mem32[r] = 1 << 17
 v = mem32[r] & 0xffff
 mem32[r], mem32[t] = was, at
 return v
def padless(u, ground):
 kept = [g(r) for r in range(8)]
 p(0, 0); p(1, kept[1] & ~15); p(3, 0); p(4, kept[4] & ~15)
 p(7, kept[7] | 0xa0 if ground else kept[7] & ~0xa0)
 v = [CONV(u, k) for k in range(4)]
 for r in (0, 1, 3, 4, 7):
  p(r, kept[r])
 return v
""" % BUS
CONV = {"c3": "lambda u, k: onetime(0x60040000, u, k)", "c6": "lambda u, k: onetime(0x6000E000, u, k)",
        "s3": "lambda u, k: sens(0x60008800, u, k)"}[chip]

time.sleep(1)
ask("", rb">>> ", 10)
ask("import machine; machine.reset()", rb"MicroPython v[^\r]*\r", 90)
ask("", rb">>> ", 20)
ask("\x05", rb"=== ")
for line in SETUP.replace("CONV(", "conv(").strip().split("\n"):
	ask(line, rb"=== ")
ask("\x04")
ask("conv = " + CONV)
pin = 3 if chip == "s3" else 2
ask("a = []")
for k in range(4):
	ask("a += [ADC(Pin(%d), atten=%d).read_u16() >> 4, code()]" % (pin, k))
print("atten", ask("print('is', *a)", rb"is( \d+){8}\r").strip())
for unit in units:
	print("ground", unit, ask("print('is', *padless(%d, True))" % (unit - 1), rb"is( \d+){4}\r").strip())
	print("open", unit, ask("print('is', *padless(%d, False))" % (unit - 1), rb"is( \d+){4}\r").strip())
for unit in units:
	adc("offset", str(unit), "0")
child.terminate()
try:
	child.wait(5)
except subprocess.TimeoutExpired:
	child.kill()
sys.stdout.flush()
sys.stderr.write("\n" + said.decode(errors="replace").replace("\r", ""))
