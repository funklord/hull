"""mp_epaper.py -- MicroPython drives the e-paper on its board's SPI, an SSD1680
with a glass of 122 by 250, under hull (test/board_test.sh).
Usage: mp_epaper.py HULL ID OUTPUT PICTURE SPI SCK MOSI CS DC RESET BUSY:
as mp_display.py's. A whole refresh and one of what changed, each for as long as
BUSY says; the ghost of a block whose place in the memory of what shows was not
kept; a command lost while BUSY is high; deep sleep, which keeps the picture and
which a reset ends; and a refresh broken off. One line for each. Bounded: every
wait ends."""
import re
import struct
import subprocess
import sys
import time
import zlib

hull, machine, output, picture = sys.argv[1:5]
spi, sck, mosi, cs, dc, reset, busy = sys.argv[5:12]
console = subprocess.Popen([hull, "exec", machine, "--", "console"], stdin=subprocess.PIPE,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
time.sleep(1)


def heard():
	return open(output, "rb").read().replace(b"\r", b"")


def ask(text, seconds=90):
	"""The line the board's answer is on, begun by `= `, or nothing."""
	start = len(heard())
	line = text.encode() + b"\r"
	for at in range(0, len(line), 64):
		console.stdin.write(line[at:at + 64])
		console.stdin.flush()
		typed = time.monotonic() + 10
		while len(heard()) - start < min(at + 64, len(line)) and time.monotonic() < typed:
			time.sleep(0.02)
	end = time.monotonic() + seconds
	while time.monotonic() < end:
		time.sleep(0.2)
		found = re.search(rb"^= (.+)\n|^(\w*Error.*)\n", heard()[start:], re.M)
		if found:
			return (found.group(1) or found.group(2)).decode(errors="replace")
	return "no answer"


def look(*points):
	"""The colours at `points` of what hull says the display shows."""
	done = subprocess.run([hull, "screenshot", machine, picture], capture_output=True, text=True, timeout=30)
	if done.returncode != 0:
		return done.stderr.strip()
	data = open(picture, "rb").read()
	width, height = struct.unpack(">II", data[16:24])
	at, packed = 8, b""
	while at < len(data):
		length, name = struct.unpack(">I4s", data[at:at + 8])
		if zlib.crc32(data[at + 4:at + 8 + length]) != struct.unpack(">I", data[at + 8 + length:at + 12 + length])[0]:
			return "a chunk of the PNG has a wrong sum"
		if name == b"IDAT":
			packed += data[at + 8:at + 8 + length]
		at += 12 + length
	rows = zlib.decompress(packed)
	seen = []
	for x, y in points:
		pixel = y * (1 + 3 * width) + 1 + 3 * x
		seen.append(rows[pixel:pixel + 3].hex())
	return "%dx%d %s" % (width, height, " ".join(seen))


def state():
	return " ".join(subprocess.run([hull, "exec", machine, "--", "spi", "paper"], capture_output=True, text=True,
	                               timeout=30).stdout.split())


# Again until it is heard: on a busy host the console is joined late.
any(ask("from machine import Pin,SPI;import time;print('=',1)", 10) == "1" for _ in range(6))
ask("s=SPI(%s,baudrate=10000000,sck=Pin(%s),mosi=Pin(%s));c=Pin(%s,Pin.OUT,value=1);d=Pin(%s,Pin.OUT);print('=',1)"
    % (spi, sck, mosi, cs, dc))
ask("r=Pin(%s,Pin.OUT,value=1);q=Pin(%s,Pin.IN);print('=',1)" % (reset, busy))
print("new", state(), look((0, 0), (121, 249)))
# A command and its parameters; a wait for BUSY, in ms; a reset, and the glass's size.
ask("def w(n,b=b''): c.value(0);d.value(0);s.write(bytes([n]));d.value(1);s.write(b) if b else None;c.value(1)\r\r\rprint('=',1)")
ask("def i(): any(not q.value() or time.sleep_ms(1) for t in range(9000))\r\r\rprint('=',1)")
ask("def z(): r.value(0);time.sleep_ms(1);r.value(1);i();w(18);i();w(1,b'\\xf9\\0\\0');w(68,b'\\0\\x0f');w(69,b'\\0\\0\\xf9\\0');w(24,b'\\x80')\r\r\rprint('=',1)")
# A block of whole bytes in memory `m`: at byte x, row y, a bytes by b rows; and a refresh.
ask("def k(m,x,y,a,b,v): w(68,bytes([x,x+a-1]));w(69,bytes([y,0,y+b-1,0]));w(78,bytes([x]));w(79,bytes([y,0]));w(m,bytes([v])*(a*b))\r\r\rprint('=',1)")
ask("def u(m): w(34,bytes([m]));w(32);t=time.ticks_ms();i();return time.ticks_diff(time.ticks_ms(),t)\r\r\rprint('=',1)")
ask("z();[k(m,0,0,16,250,255) or k(m,1,10,2,10,0) for m in (36,38)];print('=',1)")
print("full", ask("t=u(0xf7);print('=',1900<t<2400,q.value())"), state(), look((7, 10), (8, 10), (23, 19), (24, 19), (121, 249)))
print("partial", ask("k(36,5,10,2,10,0);t=u(0xff);print('=',300<t<600)"), state(), look((8, 10), (40, 10), (55, 19), (56, 19)))
# 0x26 was not told of the second block: taken away, it stays.
print("ghost", ask("k(36,1,10,6,10,255);u(0xff);print('=',1)"), look((8, 10), (40, 10)))
print("cleared", ask("u(0xf7);print('=',1)"), look((8, 10), (40, 10)))
print("lost", ask("k(36,1,10,2,10,0);w(34,b'\\xf7');w(32);w(36,b'\\xff'*20);v=q.value();i();u(0xf7);print('=',v)"), look((8, 9), (8, 10), (8, 20)))
print("asleep", ask("i();w(16,b'\\1');w(36,bytes(99));print('=',q.value())"), state(), look((8, 10), (40, 10)))
print("woken", ask("z();k(38,0,0,16,250,255);k(36,5,10,2,10,0);u(0xff);print('=',q.value())"), look((8, 10), (40, 10), (0, 0)))
print("broken", ask("w(34,b'\\xf7');w(32);time.sleep_ms(500);z();print('=',q.value())"), state(), look((8, 10), (0, 0)))
console.kill()
