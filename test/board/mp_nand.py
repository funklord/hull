"""mp_nand.py -- MicroPython and an ESP32's W25N01GV SPI NAND on its SPI2,
under hull (test/board_test.sh). Usage: mp_nand.py HULL ID OUTPUT BAD
CORRECTED FAILED, OUTPUT the run's, which the console's answers are read
from: BAD a block the factory marked, CORRECTED one whose first page is
programmed and has lost one bit, FAILED one all programmed and many bits
lost. The chip worked as ESP-IDF's spi_nand_flash works it, a command a
transfer, its CS on GPIO 15. Prints a line each: its id and power-on
registers; an erase refused while every block is protected; the bad
block's marker; a page erased, programmed and read back; the corrected
page's ECC status and data; how many of FAILED's pages read uncorrectable
and how many corrected; the bad block's erase refused; the ECC turned off.
Bounded: every wait ends."""
import re
import subprocess
import sys
import time

hull, machine, output, bad, corrected, failed = sys.argv[1:7]
bad, corrected, failed = int(bad), int(corrected), int(failed)
console = subprocess.Popen([hull, "exec", machine, "--", "console"], stdin=subprocess.PIPE,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
time.sleep(1)


def heard():
	"""What the board printed, without the emulator's own lines, which may begin
	in the middle of one of the board's."""
	return re.sub(rb"qemu-system-\w+: info: .*\n", b"", open(output, "rb").read().replace(b"\r", b""))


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


ask("from machine import SPI, Pin; s = SPI(1, baudrate=10000000); cs = Pin(15, Pin.OUT, value=1); print('= spi')")
ask("exec('def x(tx, n=0):\\n b = bytearray(len(tx) + n)\\n cs(0)\\n s.write_readinto(bytes(tx) + bytes(n), b)"
    "\\n cs(1)\\n return b[len(tx):]'); print('= x')")
ask("exec('def st():\\n return x([0x0f, 0xc0], 1)[0]'); print('= st')")
ask("exec('def rd(n):\\n x([0x13, 0, n >> 8, n & 255])\\n return st()'); print('= rd')")
print("id", ask("print('=', x([0x9f, 0], 3).hex(), x([0x0f, 0xa0], 1)[0], x([0x0f, 0xb0], 1)[0])"))
print("locked", ask("x([6]); x([0xd8, 0, 1, 64]); print('=', st())"))
ask("x([0x1f, 0xa0, 0]); print('= unlocked')")
print("bad", ask(f"rd({bad * 64}); print('=', x([0x0b, 8, 0, 0], 2).hex())"))
print("written", ask("d = bytes(range(256)) * 8; x([6]); x([0xd8, 0, 1, 64]); e = st(); "
                     "x([6]); x([2, 0, 0] + list(d)); x([0x10, 0, 1, 64]); p = st(); "
                     "print('=', e, p, rd(320), x([0x0b, 0, 0, 0], 2048) == d)"))
print("corrected", ask(f"print('=', rd({corrected * 64}), x([0x0b, 0, 0, 0], 2048) == bytes(2048))"))
print("failed", ask(f"r = [rd({failed * 64} + i) for i in range(64)]; print('=', r.count(0x20), r.count(0x10))"))
print("bad erase", ask(f"x([6]); x([0xd8, 0, {bad * 64 >> 8}, {bad * 64 & 255}]); print('=', st() & 0x0c)"))
print("unchecked", ask(f"x([0x1f, 0xb0, 0x08]); t = rd({corrected * 64}); "
                       "print('=', t & 0x30, x([0x0b, 0, 0, 0], 2048) == bytes(2048))"))
console.terminate()
try:
	console.wait(5)
except subprocess.TimeoutExpired:
	console.kill()
