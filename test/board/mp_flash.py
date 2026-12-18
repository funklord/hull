"""mp_flash.py -- MicroPython on a board whose flash hull has damaged, under
hull (test/board_test.sh). Usage: mp_flash.py HULL ID OUTPUT FLIPPED WORN GOOD,
OUTPUT the run's, which the console's answers are read from, and FLIPPED,
WORN and GOOD 4K sectors: the first all zeros in the image and given lost
bits, the second worn out, the third sound. Prints how many bits came up set
in FLIPPED, how many of WORN's bytes an erase left erased and a write left
right, and how many of GOOD's a write left right; then, the chip made to run
away 20 pages from a page written at the start of a sector, how many of that
sector's pages hold its bytes and how many bytes of the next were written, a
line each. Bounded:
every wait ends."""
import re
import subprocess
import sys
import time

hull, machine, output, flipped, worn, good = sys.argv[1:7]
console = subprocess.Popen([hull, "exec", machine, "--", "console"], stdin=subprocess.PIPE,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
time.sleep(1)


def heard():
	return open(output, "rb").read().replace(b"\r", b"")


def ask(text, seconds=40):
	"""The line the board's answer is on, begun by `= `, or nothing."""
	start = len(heard())
	console.stdin.write(text.encode() + b"\r")
	console.stdin.flush()
	end = time.monotonic() + seconds
	while time.monotonic() < end:
		time.sleep(0.2)
		found = re.search(rb"^= (.+)\n|^(\w*Error.*)\n", heard()[start:], re.M)
		if found:
			return (found.group(1) or found.group(2)).decode(errors="replace")
	return "nothing"


print("flipped", ask(f"import esp; b = bytearray(4096); esp.flash_read({flipped} * 4096, b); "
                     "print('=', sum(bin(x).count('1') for x in b))"))
print("worn erased", ask(f"esp.flash_erase({worn}); esp.flash_read({worn} * 4096, b); "
                         "print('=', sum(1 for x in b if x == 0xff))"))
print("worn written", ask(f"esp.flash_write({worn} * 4096, bytes(range(256)) * 16); "
                          f"esp.flash_read({worn} * 4096, b); "
                          "print('=', sum(1 for i, x in enumerate(b) if x == i % 256))"))
print("good written", ask(f"esp.flash_erase({good}); esp.flash_write({good} * 4096, bytes(range(256)) * 16); "
                          f"esp.flash_read({good} * 4096, b); "
                          "print('=', sum(1 for i, x in enumerate(b) if x == i % 256))"))
# A brownout the reset did not catch: one page written at the start of a
# sector, then the chip run away 20 pages, which fill that sector with its
# bytes and cross into the next by 4.
run = int(good) + 10
ask(f"esp.flash_erase({run}); esp.flash_erase({run + 1}); esp.flash_write({run} * 4096, bytes([0x5a]) * 256); "
    "print('= set')")
ran = subprocess.run([hull, "exec", machine, "--", "flash", "runaway", "20"], capture_output=True, text=True,
                     timeout=20)
print("runaway", ran.returncode, ask(f"esp.flash_read({run} * 4096, b); "
                                     "n = sum(1 for p in range(16) if b[p * 256:p * 256 + 256] == bytes([0x5a]) * 256); "
                                     f"esp.flash_read({run + 1} * 4096, b); "
                                     "print('=', n, sum(1 for x in b if x != 0xff))"))
console.terminate()
try:
	console.wait(5)
except subprocess.TimeoutExpired:
	console.kill()
