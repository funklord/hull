"""mp_card.py -- MicroPython and an SD card on its SPI, under hull
(test/board_test.sh). Usage: mp_card.py HULL ID OUTPUT CARD ARGUMENTS, CARD the
card's name to hull and ARGUMENTS those of machine.SDCard, ESP-IDF's sdspi
or sdmmc beneath it: a FAT made on the card, a file written and read back from it, the
card pulled out and put back in where it is on an SPI. Prints a line each. Bounded: every wait ends."""
import re
import subprocess
import sys
import time

hull, machine, output, card, arguments = sys.argv[1:6]
console = subprocess.Popen([hull, "exec", machine, "--", "console"], stdin=subprocess.PIPE,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
time.sleep(1)


def heard():
	"""What the board printed, without the emulator's own lines, which may begin
	in the middle of one of the board's."""
	return re.sub(rb"qemu-system-\w+: info: .*\n", b"", open(output, "rb").read().replace(b"\r", b""))


def ask(text, seconds=60):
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


def told(*words):
	return subprocess.run([hull, "exec", machine, "--", "spi", card, *words], stdin=subprocess.DEVNULL,
	                      capture_output=True, text=True, timeout=30).stdout.split("\n")[:-1]


print("before", told())
print("info", ask(f"import machine, os; c = machine.SDCard({arguments}); print('=', c.info())"))
print("fat", ask("os.VfsFat.mkfs(c); os.mount(c, '/c'); print('=', os.listdir('/c'))"))
print("file", ask("f = open('/c/hull.txt', 'w'); n = f.write('a card of hull\\n' * 2000); f.close(); "
                  "g = open('/c/hull.txt').read(); print('=', n, g == 'a card of hull\\n' * 2000, os.statvfs('/c')[0])"))
print("after", told())
if not any(line.startswith("state") for line in told()):
	sys.exit()
told("out")
print("out", told()[1:2], ask("os.umount('/c'); b = bytearray(512); print('=', c.readblocks(0, b))"))
told("in")
print("in", ask(f"c.deinit(); c = machine.SDCard({arguments}); os.mount(c, '/c'); print('=', os.listdir('/c'))"))
console.terminate()
