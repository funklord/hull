"""stm32_loader.py -- an STM32's serial boot loader asked by AN3155, under hull
(test/board_test.sh). Usage: stm32_loader.py HULL ID FIRMWARE f1|f103|l4. Asks what it is, erases and
writes FIRMWARE at 0x08000000, reads it back, is refused a write over it and
one with a wrong checksum, and starts it; a line each, and then what the
firmware, flash_stm32.c, says until its line `zero`, or 20 s. Every wait ends."""
import os
import re
import select
import subprocess
import sys
import time

console = subprocess.Popen([sys.argv[1], "exec", sys.argv[2], "--", "console"], stdin=subprocess.PIPE,
                           stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
to, of = console.stdin.fileno(), console.stdout.fileno()
image = open(sys.argv[3], "rb").read()
f1 = sys.argv[4] != "l4"
image += b"\xff" * (-len(image) % 8)
heard = b""


def get(n, seconds=10):
	global heard
	end = time.monotonic() + seconds
	while len(heard) < n and time.monotonic() < end:
		if select.select([of], [], [], 0.2)[0]:
			got = os.read(of, 4096)
			if not got:
				break
			heard += got
	got, heard = heard[:n], heard[n:]
	return got


def total(data):
	value = 0
	for byte in data:
		value ^= byte
	return bytes([value])


def ask(data):
	os.write(to, data)
	return {b"\x79": "ack", b"\x1f": "nack"}.get(get(1), "nothing")


def command(code):
	return ask(bytes([code, code ^ 0xff]))


def at(address):
	where = address.to_bytes(4, "big")
	return ask(where + total(where))


def write(address, data, spoil=0):
	said = [command(0x31), at(address)]
	body = bytes([len(data) - 1]) + data
	return (*said, ask(body + bytes([total(body)[0] ^ spoil])))


# Until its port is on, what it is sent is lost, so again until it answers.
for _ in range(20):
	os.write(to, b"\x7f")
	if get(1, 0.5) == b"\x79":
		print("sync ack")
		break
else:
	print("sync nothing")
	console.kill()
	sys.exit()
command(0x02)
print("id", get(4)[1:].hex())
command(0x00)
count = get(1)[0]
print("get", get(count + 1).hex(), get(1).hex())
command(0x43 if f1 else 0x44)
print("erase", ask(b"\xff\x00" if f1 else b"\xff\xff\x00"))
wrote = {write(0x08000000 + i, image[i:i + 256]) for i in range(0, len(image), 256)}
print("write", *sorted(wrote))
back = b""
for i in range(0, len(image), 256):
	n = len(image[i:i + 256])
	command(0x11)
	at(0x08000000 + i)
	ask(bytes([n - 1, (n - 1) ^ 0xff]))
	back += get(n)
print("read", back == image)
print("over", *write(0x08000000, b"\x55" * 8))
print("spoilt", *write(0x0800f000, b"\x55" * 8, 1))
print("outside", command(0x11), at(0x30000000))
print("go", command(0x21), at(0x08000000), flush=True)
end = time.monotonic() + 20
said = heard
while not re.search(rb"^zero \w+\r\n", said, re.M) and time.monotonic() < end:
	if select.select([of], [], [], 0.2)[0]:
		said += os.read(of, 4096)
print(said.replace(b"\r", b"").decode(errors="replace"))
console.kill()
console.wait()
