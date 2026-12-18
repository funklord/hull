"""mp_buses.py -- MicroPython and parts on a board's other I2C buses, under
hull (test/board_test.sh). Usage: mp_buses.py HULL ID OUTPUT SDA SCL [SECOND],
OUTPUT the run's, which the console's answers are read from. An SHT31 on a bus
on the pins SDA and SCL, worked by MicroPython's SoftI2C, is scanned and read
as hull has set it; with SECOND, the pins of the second controller as
"SDA,SCL", a BME280 there is scanned by I2C(1). One line for each. Bounded:
every wait ends."""
import re
import subprocess
import sys
import time

hull, machine, output, sda, scl = sys.argv[1:6]
second = sys.argv[6] if len(sys.argv) > 6 else None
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


def i2c(*words):
	return subprocess.run([hull, "exec", machine, "--", "i2c", *words], capture_output=True, text=True,
	                      timeout=20).stdout


print("pins", ask("from machine import Pin, I2C, SoftI2C; import time, struct; "
                  f"s = SoftI2C(sda=Pin({sda}), scl=Pin({scl})); print('=', [hex(a) for a in s.scan()])"))
i2c("sht31", "temperature", "33.5")
print("sht31", ask("s.writeto(0x44, b'\\x24\\x00'); time.sleep_ms(20); d = struct.unpack('>HbHb', s.readfrom(0x44, 6)); "
                   "print('=', round(-45 + 175 * d[0] / 65535, 1))"))
if second:
	data, clock = second.split(",")
	print("second", ask(f"h = I2C(1, sda=Pin({data}), scl=Pin({clock})); print('=', [hex(a) for a in h.scan()])"))
console.terminate()
try:
	console.wait(5)
except subprocess.TimeoutExpired:
	console.kill()
