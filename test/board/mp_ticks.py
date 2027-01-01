"""mp_ticks.py -- whether a board asleep under (icount N) is given each of its
timer's ticks by a host that is late (test/board_test.sh): MicroPython on an
ESP32 takes the time at each of a 20 ms timer's interrupts while it sleeps
five seconds, and hull holds the emulator 200 ms in each 600, as a loaded host
does. Prints `ticks right`, or how many came and the longest between two.
Usage: mp_ticks.py HULL ID OUTPUT, OUTPUT the run's, which the console's
answers are read from. Every wait ends."""
import re
import subprocess
import sys
import time

hull, machine, output = sys.argv[1:4]
PROGRAM = """import time
from machine import Timer
L = []
def cb(t):
    L.append(time.ticks_us())
def go():
    print('be' + 'gin')
    t = Timer(0, period=20, callback=cb)
    time.sleep(5)
    t.deinit()
    d = [time.ticks_diff(b, a) for a, b in zip(L, L[1:])]
    print('longest', max(d), 'of', len(d))
"""


def wait(mark, seconds):
	end = time.monotonic() + seconds
	while time.monotonic() < end:
		with open(output, "rb") as file:
			found = re.search(mark, file.read().replace(b"\r", b""))
		if found:
			return found
		time.sleep(0.1)
	return None


wait(rb"MicroPython v", 90)
time.sleep(2)
console = subprocess.Popen([hull, "exec", machine, "--", "console"], stdin=subprocess.PIPE,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
time.sleep(1)
# At a typist's pace: its receive buffer holds 260 bytes.
for byte in ("\x05" + PROGRAM.replace("\n", "\r") + "\x04go()\r").encode():
	console.stdin.write(bytes([byte]))
	console.stdin.flush()
	time.sleep(0.008)
held = 0
if wait(rb"\nbegin", 30):
	end = time.monotonic() + 60
	while time.monotonic() < end and not wait(rb"\nlongest \d+ of \d+", 0.3):
		subprocess.run([hull, "pause", machine], capture_output=True, timeout=20)
		time.sleep(0.2)
		subprocess.run([hull, "unpause", machine], capture_output=True, timeout=20)
		held += 1
found = wait(rb"\nlongest (\d+) of (\d+)", 1)
console.terminate()
console.wait()
if not found:
	print("ticks: no answer, held", held)
elif held >= 3 and int(found.group(1)) < 21000 and int(found.group(2)) >= 247:
	print("ticks right")
else:
	print(f"ticks: {found.group(2).decode()} came, {found.group(1).decode()} us the longest between two, held {held} times")
