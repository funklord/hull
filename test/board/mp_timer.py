"""mp_timer.py -- MicroPython on an ESP32-C6 under hull, its system timer
read in a loop that does little else, as hal9001's delay_us() reads it
(test/board_test.sh). Under icount a tick, 62.5 ns, is a few instructions,
and the emulator began each read from the last with what of a tick had
passed thrown away: such a loop read the counter standing still, for good
where the loop was tight enough (vscp, 2026-12-20), and slow where not.
One line: the ticks the loop saw, the microseconds the firmware's own clock
said passed meanwhile, and the ratio of the two, which is 1.

Usage: mp_timer.py HULL ID. Bounded: every wait ends, and the console is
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


def ask(text, mark=rb">>> ", seconds=30):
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


# The counter's UPDATE asked for, VALID waited for, its low word read: as
# native code, so that a read is a few instructions and not hundreds.
SPIN = [
	"@micropython.viper",
	"def spin(n: int) -> int:",
	" t = ptr32(0x6000a000)",
	" first = int(0)",
	" last = int(0)",
	" i = 0",
	" while i < n:",
	"  t[1] = int(0x40000000)",
	"  while (t[1] & int(0x20000000)) == 0:",
	"   pass",
	"  last = t[17]",
	"  if i == 0:",
	"   first = last",
	"  i += 1",
	" return last - first",
]

time.sleep(1)
ask("")
ask("\x05", rb"=== ")
for line in SPIN:
	ask(line, rb"=== ")
ask("\x04")
ask("import time; b = time.ticks_us(); n = spin(20000); e = time.ticks_diff(time.ticks_us(), b)", seconds=120)
print("systimer", ask("print('moved', n, e, round(n / 16 / e, 3))", rb"moved -?\d+ -?\d+ [\d.]+\r", 30).strip())
child.terminate()
try:
	child.wait(5)
except subprocess.TimeoutExpired:
	child.kill()
sys.stdout.flush()
sys.stderr.write("\n" + said.decode(errors="replace").replace("\r", ""))
