"""say.py -- a board's firmware talked to over `hull exec ID -- console`
(test/board_test.sh). Usage: say.py HULL ID OUTPUT SECONDS LINE PATTERN ...,
OUTPUT the run's, which its answers are read from: each LINE is typed, or
nothing where it is empty, and what then comes that PATTERN, a regular
expression of one line, matches is printed, or `nothing`. Every wait ends at
SECONDS, and the console is closed at the end."""
import re
import subprocess
import sys
import time

hull, machine, output, seconds = sys.argv[1:5]
pairs = sys.argv[5:]


def heard():
	return open(output, "rb").read().replace(b"\r", b"")


def whole(found, text):
	"""`found`, but for a word at the very end of `text`, which may go on."""
	return None if found and found.end() == len(text) and text[-1:].isalnum() else found


console = subprocess.Popen([hull, "exec", machine, "--", "console"], stdin=subprocess.PIPE,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
time.sleep(1)
for line, pattern in zip(pairs[::2], pairs[1::2]):
	start = len(heard()) if line else 0
	if line:
		console.stdin.write(line.encode() + b"\r\n")
		console.stdin.flush()
	end = time.monotonic() + float(seconds)
	found = None
	while found is None and time.monotonic() < end:
		time.sleep(0.3)
		text = heard()[start:]
		found = whole(re.search(pattern.encode(), text, re.M), text)
	print(found.group(0).decode(errors="replace") if found else "nothing", flush=True)
console.terminate()
try:
	console.wait(5)
except subprocess.TimeoutExpired:
	console.kill()
