"""mp_adc.py -- MicroPython on an ESP32-C6 under hull, its ADC sampling
steadily by its own timer and the general DMA (test/board_test.sh): the
registers written as hal9001's adc_stream.h writes them, input 3 driven by
`hull exec ID -- adc`. Over `hull exec -t ID -- console`, four lines:

  ring     a ring of four blocks of 64 samples of a counter, gone round more
           than once: whether each block's samples follow one another, the
           words are of input 3, each block is closed as a frame of 256 bytes,
           and the DMA is in the ring
  rate     the samples the part took in 100 ms at 20 kHz, by the counter
  sine     the lowest, the highest and the times a sine of 500 Hz between
           1000 and 3000 rises through its middle in 10 ms
  end      a list that ends: descriptors filled, and the DMA's empty and
           end-of-frame flags

Usage: mp_adc.py HULL ID. Bounded: every wait ends, and the console is
closed."""
import os
import pty
import re
import select
import subprocess
import sys
import time

hull, machine = sys.argv[1], sys.argv[2]
primary, secondary = pty.openpty()
child = subprocess.Popen([hull, "exec", "-t", machine, "--", "console"],
                         stdin=secondary, stdout=secondary, stderr=secondary)
os.close(secondary)
said = b""


def came(mark, start):
	"""What `mark` matches of what came since `start`, but for a word at the
	very end, which may not be all of it: 0x2 was 0x2414 half read."""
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


def drive(*words):
	done = subprocess.run([hull, "exec", machine, "--", "adc", "3", *words], capture_output=True, text=True, timeout=20)
	if done.returncode != 0:
		print("drive", words, done.stderr.strip())


# One paste: what hal9001's adc_stream_start() and _stop() write.
SETUP = r"""
import array, time
from machine import mem32
from uctypes import addressof
A = 0x6000e000
D = 0x60080000
def stream(div, block, blocks, ring=True):
 global d, b, desc
 stop()
 b = array.array('I', [0] * (block * blocks)); desc = array.array('I', [0] * (3 * blocks)); d = addressof(desc)
 for i in range(blocks):
  desc[3 * i] = 1 << 31 | 4 * block; desc[3 * i + 1] = addressof(b) + 4 * block * i
  desc[3 * i + 2] = d + 12 * ((i + 1) % blocks) if ring or i + 1 < blocks else 0
 mem32[0x60096084] = 1 << 22 | 7 << 12; mem32[A + 0x20] = 0
 mem32[A] = 3 << 27 | 1 << 6; mem32[A] |= 1 << 23; mem32[A] &= ~(1 << 23)
 mem32[A + 0x18] = (3 << 2 | 3) << 18; mem32[A + 4] = div << 12
 mem32[0x600960bc] = (mem32[0x600960bc] | 1) & ~2
 mem32[D + 0x70] = 1; mem32[D + 0x70] = 0; mem32[D + 0x74] = 0; mem32[D + 0xa0] = 8; mem32[D + 0xc] = 0xffffffff
 mem32[A + 0x50] = 1 << 30 | block; mem32[A + 0x50] = block
 mem32[D + 0x80] = d & 0xfffff; mem32[D + 0x80] |= 1 << 22
 mem32[A + 0x50] |= 1 << 31; mem32[A + 4] |= 1 << 24
def stop():
 mem32[A + 4] &= ~(1 << 24); mem32[A + 0x50] &= ~(1 << 31); mem32[D + 0x80] |= 1 << 21
def follow(s):
 return all((s[i + 1] - s[i]) & 4095 == 1 for i in range(len(s) - 1))
"""

time.sleep(1)
ask("")
ask("\x05", rb"=== ")
for line in SETUP.strip().split("\n"):
	ask(line, rb"=== ")
ask("\x04")
# The clock the controller counts is 40 MHz over 8, 5 MHz, half of it timed.
drive("count")
ask("stream(125, 64, 4); time.sleep_ms(30); stop(); w = [b[64 * i:64 * i + 64] for i in range(4)]")
print("ring", ask("print('is', [follow([v & 4095 for v in s]) for s in w], all(v >> 13 == 3 for v in b), "
                  "[hex(desc[i]) for i in range(0, len(desc), 3)], (mem32[D + 0x88] - d) % 12 == 0 and 0 <= mem32[D + 0x88] - d < 48)",
                  rb"is \[[^]]*\] \w+ \[[^]]*\] \w+\r").strip())
ask("stream(125, 16, 3); x = mem32[A + 0x2c] & 4095; t = time.ticks_us(); time.sleep_ms(100); y = mem32[A + 0x2c] & 4095; "
    "t = time.ticks_us() - t; stop()")
print("rate", ask("n = (y - x) & 4095; print('is', abs(n - t / 50) < 4, 1990 < n < 2300, n, t)", rb"is \w+ \w+ \d+ \d+\r").strip())
drive("sine", "500", "1000", "3000")
ask("stream(125, 200, 3); time.sleep_ms(50); stop(); s = [v & 4095 for v in b[:200]]")
print("sine", ask("print('is', min(s), max(s), sum(s[i] < 2000 <= s[i + 1] for i in range(199)))", rb"is \d+ \d+ \d+\r").strip())
drive("count")
ask("stream(125, 32, 2, False); time.sleep_ms(20); stop()")
print("end", ask("print('is', [hex(desc[i]) for i in range(0, len(desc), 3)], hex(mem32[D] & 0x3a), (mem32[D + 0x88] - d) == 12)",
                 rb"is \[[^]]*\] 0x\w+ \w+\r").strip())
drive("2048")
child.terminate()
try:
	child.wait(5)
except subprocess.TimeoutExpired:
	child.kill()
sys.stdout.flush()
sys.stderr.write("\n" + said.decode(errors="replace").replace("\r", ""))
