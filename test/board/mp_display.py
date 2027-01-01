"""mp_display.py -- MicroPython drives the colour display on its board's SPI, an
ST7789 or ILI9341 with a glass of 240 by 240, under hull (test/board_test.sh).
Usage: mp_display.py HULL ID OUTPUT PICTURE KIND TURN SPI SCK MOSI CS DC RESET
LIGHT SPARE: OUTPUT the run's, which the console's answers are read from, PICTURE a
file `hull screenshot` is to write, TURN 0 or 90, as the board is turned,
SPARE a pin nothing is on. A block in each of 16, 18 and 12 bits a pixel, and one
drawn turned a quarter, looked at where they are to be seen; the display before
it is on, inverted, scrolled and asleep. One line for each. Bounded: every wait
ends."""
import re
import struct
import subprocess
import sys
import time
import zlib

hull, machine, output, picture = sys.argv[1:5]
kind, turn, spi, sck, mosi, cs, dc, reset, light, spare = sys.argv[5:15]
# What each is written for a picture upright, and for one a quarter round, and
# the command its glass shows colours right after.
upright, across, right, wrong = (0x48, 0x28, 0x20, 0x21) if kind == "ili9341" else (0, 0x60, 0x21, 0x20)
console = subprocess.Popen([hull, "exec", machine, "--", "console"], stdin=subprocess.PIPE,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
time.sleep(1)


def heard():
	return open(output, "rb").read().replace(b"\r", b"")


def ask(text, seconds=40):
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
		if turn == "90":
			x, y = width - 1 - y, x
		pixel = y * (1 + 3 * width) + 1 + 3 * x
		seen.append(rows[pixel:pixel + 3].hex())
	return "%dx%d %s" % (width, height, " ".join(seen))


def state():
	return " ".join(subprocess.run([hull, "exec", machine, "--", "spi", "lcd"], capture_output=True, text=True,
	                               timeout=30).stdout.split())


# Again until it is heard: on a busy host the console is joined late.
any(ask("from machine import Pin,SPI,PWM;import time;print('=',1)", 10) == "1" for _ in range(6))
ask("s=SPI(%s,baudrate=20000000,sck=Pin(%s),mosi=Pin(%s));c=Pin(%s,Pin.OUT,value=1);d=Pin(%s,Pin.OUT);print('=',1)"
    % (spi, sck, mosi, cs, dc))
ask("r=Pin(%s,Pin.OUT,value=0);time.sleep_ms(1);r.value(1);time.sleep_ms(120);print('=',1)" % reset)
# A command, its parameters, and a block of one colour.
ask("def w(n,b=b''): c.value(0);d.value(0);s.write(bytes([n]));d.value(1);s.write(b) if b else None;c.value(1)\r\r\rprint('=',1)")
ask("def k(x,y,a,b,p): w(42,bytes([0,x,0,x+a-1]));w(43,bytes([0,y,0,y+b-1]));w(44,p)\r\r\rprint('=',1)")
print("held", state())
ask("w(0x11);time.sleep_ms(120);w(0x36,bytes([%d]));w(0x3a,b'\\x55');w(%d);print('=',1)" % (upright, right))
ask("z=bytes(14400);[k(0,y,240,30,z) for y in range(0,240,30)];k(0,0,40,20,b'\\xf8\\0'*800);print('=',1)")
print("off", state(), look((0, 0)))
ask("p=PWM(Pin(%s),freq=1000,duty_u16=16384);w(0x29);print('=',1)" % light)
print("red", state(), look((0, 0), (39, 19), (40, 19), (39, 20)))
# Turned as such a board's drivers turn it: what is drawn across goes down the right.
ask("w(0x36,bytes([%d]));k(0,0,40,20,b'\\x07\\xe0'*800);w(0x36,bytes([%d]));print('=',1)" % (across, upright))
print("turned", look((220, 0), (239, 39), (219, 39), (239, 40)))
ask("w(0x3a,b'\\x66');k(0,200,10,10,b'\\0\\0\\xfc'*100);w(0x3a,b'\\x53');k(100,100,2,1,b'\\xff\\x08\\x8f');print('=',1)")
print("bits", look((0, 200), (9, 209), (10, 209), (100, 100), (101, 100)))
ask("w(%d);print('=',1)" % wrong)
print("inverted", look((0, 0), (100, 0)))
ask("w(%d);w(0x33,bytes([0,0,1,64,0,0]));w(0x37,bytes([0,200]));print('=',1)" % right)
print("scrolled", look((0, 0), (0, 9), (0, 10), (0, 120)))
ask("w(0x37,bytes(2));w(0x10);print('=',1)")
print("asleep", state(), look((0, 0)))
ask("time.sleep_ms(120);w(0x11);p.deinit();Pin(%s,Pin.OUT,value=0);print('=',1)" % light)
print("dark", state(), look((0, 0)))
ask("Pin(%s,Pin.OUT,value=1);print('=',1)" % light)
print("kept", state(), look((0, 0)))
ask("s.init(mosi=Pin(%s));w(0x28);print('=',1)" % spare)
print("elsewhere", state())
ask("s.init(mosi=Pin(%s));w(0x28);print('=',1)" % mosi)
print("back", state())
console.kill()
