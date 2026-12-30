"""mp_cut.py -- a board whose power goes in the middle of a flash operation,
by MicroPython writing files (test/board_test.sh): `power_cut 40`, files
written until the board starts again, and every file there then either whole or
empty, which is what its file system promises. Then, with `reset` after
OUTPUT, the C6's own software reset, by its register. One line for each.
Usage: mp_cut.py HULL ID OUTPUT [reset], OUTPUT the run's. Every wait ends."""
import re
import subprocess
import sys
import time

hull, machine, output = sys.argv[1:4]
console = subprocess.Popen([hull, "exec", machine, "--", "console"], stdin=subprocess.PIPE,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
time.sleep(1)


def heard():
	return open(output, "rb").read().replace(b"\r", b"")


def say(text):
	start = len(heard())
	console.stdin.write(text.encode() + b"\r")
	console.stdin.flush()
	return start


def whole(found, text):
	"""`found`, but for a word at the very end of `text`, which may go on."""
	return None if found and found.end() == len(text) and text[-1:].isalnum() else found


def wait(mark, start, seconds):
	end = time.monotonic() + seconds
	while time.monotonic() < end:
		text = heard()[start:]
		found = whole(re.search(mark, text, re.M), text)
		if found:
			return found.group(0).decode(errors="replace")
		time.sleep(0.2)
	return "nothing"


subprocess.run([hull, "exec", machine, "--", "power_cut", "40"], check=True, timeout=20)
first = say("exec('for x in range(99):\\n f = open(\"t%d\" % x, \"w\"); f.write(\"hello\" * 200); f.close()')")
print("cut", wait(rb"^MicroPython v", first, 90))
# The prompt after the banner, however long the busy host takes to it: what
# is typed before it is lost.
wait(rb"^MicroPython v[^\n]*\n(?:[^\n]*\n)*?>>> ", first, 90)
start = say("import os; n = [len(open(x).read()) for x in os.listdir() if x[0] == 't']; "
            "print('files', 0 < len(n) < 99, set(n) <= {0, 1000})")
print(wait(rb"^files \w+ \w+$", start, 90))
if "reset" in sys.argv[4:]:
	start = say("import machine; machine.mem32[0x600B1034] = 1 << 31")
	print("reset", wait(rb"^rst:0x3 \(\w+\)", start, 30), wait(rb"^MicroPython v", start, 60))
console.terminate()
try:
	console.wait(5)
except subprocess.TimeoutExpired:
	console.kill()
