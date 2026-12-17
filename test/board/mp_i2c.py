"""mp_i2c.py -- MicroPython and the parts on its board's I2C bus, an SHT31, a
BME280, an AT24C256 and an SSD1306, under hull (test/board_test.sh). Usage:
mp_i2c.py HULL ID OUTPUT SCL SDA, OUTPUT the run's, which the console's answers
are read from. The bus is scanned, the EEPROM written and read, the SHT31 read
as hull has set it, the BME280 read by its datasheet's formulas on the board's
own calibration, and a word drawn on the display, which `i2c ssd1306` is to
show. One line for each. Bounded: every wait ends."""
import re
import subprocess
import sys
import time

hull, machine, output, scl, sda = sys.argv[1:6]
console = subprocess.Popen([hull, "exec", machine, "--", "console"], stdin=subprocess.PIPE,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
time.sleep(1)


def heard():
	return open(output, "rb").read().replace(b"\r", b"")


def ask(text, seconds=30):
	"""The line the board's answer is on, begun by `= `, or nothing."""
	start = len(heard())
	line = text.encode() + b"\r"
	# No faster than it is echoed: the ESP8266's MicroPython has 256 bytes
	# for what is typed, and loses what comes on top.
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
	return "nothing"


def i2c(*words):
	return subprocess.run([hull, "exec", machine, "--", "i2c", *words], capture_output=True, text=True,
	                      timeout=20).stdout


print("scan", ask("from machine import Pin, I2C, SoftI2C; import time, struct, framebuf; "
                  f"i = I2C({'' if scl == '5' else '0, '}scl=Pin({scl}), sda=Pin({sda})); "
                  "print('=', [hex(a) for a in i.scan()])"))
print("eeprom", ask("i.writeto_mem(0x50, 0x1234, b'kept', addrsize=16); time.sleep_ms(6); "
                    "print('=', i.readfrom_mem(0x50, 0x1234, 4, addrsize=16))"))
i2c("sht31", "temperature", "-12.5")
i2c("sht31", "humidity", "87.5")
print("sht31", ask("i.writeto(0x44, b'\\x24\\x00'); d = struct.unpack('>HbHb', i.readfrom(0x44, 6)); "
                   "print('=', round(-45 + 175 * d[0] / 65535, 1), round(100 * d[2] / 65535, 1))"))
i2c("bme280", "temperature", "31.25")
i2c("bme280", "pressure", "987.5")
for line in ("r = lambda a, n: i.readfrom_mem(0x76, a, n); c = struct.unpack('<HhhHhhhhhhhh', r(0x88, 24)); "
             "i.writeto_mem(0x76, 0xf4, b'\\x25'); time.sleep_ms(20); d = r(0xf7, 6); print('= set')",
             "t = d[3] << 12 | d[4] << 4 | d[5] >> 4; p = d[0] << 12 | d[1] << 4 | d[2] >> 4; "
             "b = t / 131072 - c[0] / 8192; f = (t / 16384 - c[0] / 1024) * c[1] + b * b * c[2]; x = f / 2 - 64000; "
             "y = (x * x * c[8] / 32768 + x * c[7] * 2) / 4 + c[6] * 65536; print('= set')"):
	ask(line)
print("bme280", ask("x = (1 + (c[5] * x * x / 524288 + c[4] * x) / 524288 / 32768) * c[3]; "
                    "q = (1048576 - p - y / 4096) * 6250 / x; "
                    "q += (c[11] * q * q / 2147483648 + q * c[10] / 32768 + c[9]) / 16; "
                    "print('=', round(f / 5120, 1), round(q / 100, 1))"))
ask("o = lambda *c: i.writeto(0x3c, bytes((0,) + c)); o(0xae, 0x20, 0, 0x40, 0xa1, 0xa8, 63, 0xc8, 0xd3, 0, 0x8d, 0x14, "
    "0xaf); o(0x21, 0, 127); o(0x22, 0, 7); print('= set')")
ask("b = bytearray(1024); g = framebuf.FrameBuffer(b, 128, 64, framebuf.MONO_VLSB); g.text('hull', 0, 0); "
    "g.hline(0, 63, 128, 1); [i.writeto(0x3c, b'\\x40' + b[n:n + 64]) for n in range(0, 1024, 64)]; print('= set')", 60)
shown = i2c("ssd1306").split("\n")
print("display", len(shown) - 1, repr(shown[0].rstrip()), set(shown[-2]))
console.terminate()
try:
	console.wait(5)
except subprocess.TimeoutExpired:
	console.kill()
