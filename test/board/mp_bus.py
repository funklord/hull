"""mp_bus.py -- MicroPython on an ESP32-S3, C3 or C6 board under hull, at its
buses (test/board_test.sh): over `hull exec -t ID -- console`, its clock set
and set back, an I2C bus with nothing on it scanned; with "radio" the sync word of a Heltec V3's SX1262 read
over SPI2, which ESP-IDF moves by DMA; with "dma" a C6's access protection
switched on, refusing that DMA, and opened; with "wifi" a C6's WiFi started,
which finds nothing, there being no radio; with "watchdog" the first timer group's
watchdog left to bite. One line for each. Usage: mp_bus.py HULL ID
[radio|dma|wifi|watchdog]... Bounded: every wait ends, and the console is closed."""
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


def ask(text, mark, seconds):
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


time.sleep(1)
ask("", rb">>> ", 10)
ask("import machine; from machine import I2C, SPI, Pin, mem32", rb">>> ", 10)
print("clock", ask("machine.freq(80000000); f = machine.freq(); machine.freq(160000000); print('is', f, machine.freq())",
                   rb"is \d+ \d+\r", 40).strip())
print("i2c", ask("print('found', I2C(0, scl=Pin(6), sda=Pin(7)).scan())", rb"found \[.*\]", 40))
if "dma" in sys.argv[3:]:
	ask("s = SPI(1, 1000000, sck=Pin(4), mosi=Pin(5), miso=Pin(2)); m = 0x60099000; h = lambda a: '%08x' % (mem32[a] & 0xffffffff)",
	    rb">>> ", 10)
	ask("c = h(m + 0xc4); mem32[m + 0xc4] = 15; s.write(b'1234'); a = h(m + 0xd8) + ' ' + h(m + 0xe0)", rb">>> ", 10)
	ask("mem32[m + 0xdc] = 1; mem32[m + 0xc] = 0x600; s.write(b'1234')", rb">>> ", 10)
	print("dma", ask("print('is', c, a, h(m + 0xd8)); mem32[m + 0xc4] = 0", rb"is( [0-9a-f]{8}){4}", 10))
if "wifi" in sys.argv[3:]:
	ask("import network; w = network.WLAN(network.STA_IF); w.active(True)", rb">>> ", 60)
	print("wifi", ask("print('is', w.active(), w.scan())", rb"is \w+ \[.*\]", 60), said.count(b"pll_cal"))
if "radio" in sys.argv[3:]:
	ask("s = SPI(1, 1000000, sck=Pin(9), mosi=Pin(10), miso=Pin(11)); n = Pin(8, Pin.OUT, value=1); b = bytearray(6)",
	    rb">>> ", 10)
	ask("n(0); s.write_readinto(bytes([0x1d, 7, 0x40, 0, 0, 0]), b); n(1)", rb">>> ", 10)
	print("radio", ask("print('is', b[4:].hex())", rb"is [0-9a-f]{4}", 10))
	# The same register by the controller's own phases, as ESP-IDF's
	# drivers use them: the command, then a 16-bit address, which it keeps
	# at the top of SPI_ADDR, addr << 16; then the status and two bytes.
	# MicroPython's DMA off, so that they land in W0.
	ask("w = 0x60024000; mem32[w + 0x18] = 7 << 28 | 0x1d; mem32[w + 0x14] = 15 << 27; "
	    "mem32[w + 0x04] = 0x0740 << 16; mem32[w + 0x1c] = 23; mem32[w + 0x10] = 1 << 31 | 1 << 30 | 1 << 28; "
	    "mem32[w + 0x30] = mem32[w + 0x30] & ~(3 << 27)", rb">>> ", 10)
	print("address", ask("import time; n(0); mem32[w] = 1 << 24; time.sleep_ms(5); n(1); print('is', hex(mem32[w + 0x98] >> 8))",
	                     rb"is 0x[0-9a-f]+", 10))
	# And its status byte as eight dummy cycles, which a part ignores, as
	# a fast read's are: the two bytes alone.
	print("dummy", ask("mem32[w + 0x14] = 15 << 27 | 7; mem32[w + 0x1c] = 15; mem32[w + 0x10] = 1 << 31 | 1 << 30 | 1 << 29 | 1 << 28; "
	                   "n(0); mem32[w] = 1 << 24; time.sleep_ms(5); n(1); print('is', hex(mem32[w + 0x98] & 0xffff))",
	                   rb"is 0x[0-9a-f]+", 10))
if "watchdog" in sys.argv[3:]:
	# As ESP-IDF and hal9001 set it: the S3 has no CONF_UPDATE_EN, bit 22,
	# and a write takes effect as it is made.
	ask("w = 0x6001f000; mem32[w + 0x64] = 0x50d83aa1; mem32[w + 0x48] = 0; mem32[w + 0x4c] = 80000 << 16; "
	    "mem32[w + 0x50] = 500; mem32[w + 0x60] = 1", rb">>> ", 10)
	print("watchdog", ask("mem32[w + 0x48] = 0x80000000 | 3 << 29 | 7 << 18 | 7 << 15", rb"rst:0x\w+ \(\w+\)", 20))
child.terminate()
try:
	child.wait(5)
except subprocess.TimeoutExpired:
	child.kill()
sys.stdout.flush()
sys.stderr.write("\n" + said.decode(errors="replace").replace("\r", ""))
