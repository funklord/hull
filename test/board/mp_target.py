"""mp_target.py -- an ESP32, C3, C6 or S3 as a device on another's I2C bus,
MicroPython its firmware (test/board_test.sh): a memory of eight bytes at
0x42, by machine.I2CTarget where the build has it, which is ESP-IDF's driver,
else by the controller's registers, and asked by `hull exec ID -- i2c`. An
ESP32 cannot hold the clock, so its bytes are in the FIFO before it is read,
and a start again in a transfer comes too soon for Python; the others hold it.
Usage: mp_target.py HULL ID OUTPUT CHIP, OUTPUT the run's, which the
console's answers are read from. Every wait ends."""
import re
import subprocess
import sys
import time

hull, machine, output, chip = sys.argv[1:5]
scl, sda = {"esp32": (22, 21), "esp32c3": (5, 4), "esp32c6": (23, 22), "esp32s3": (9, 8)}[chip]
SECONDS = 12
START = f"""import machine, time
from machine import Pin, mem32 as m
mem = bytearray(b'abcdefgh')
"""
# ESP-IDF's, by interrupts
DRIVER = f"""t = machine.I2CTarget(0, addr=0x42, mem=mem, scl=Pin({scl}), sda=Pin({sda}))
print('target ' + 'ready')
time.sleep({SECONDS})
"""
# CTR's MS_MODE off, SLAVE_ADDR, the FIFOs emptied, then polled
SET = f"""machine.I2C(0, scl=Pin({scl}), sda=Pin({sda}))
b = {dict(esp32=0x3ff53000, esp32c6=0x60004000).get(chip, 0x60013000)}
m[b + 0x28] = 0
m[b + 0x24] = -1
m[b + 0x10] = 0x42
m[b + 0x18] |= 3 << 12
m[b + 0x18] &= ~(3 << 12)
m[b + 4] &= ~0x10
at = 0
"""
# TRANS_COMPLETE: what was written, the first byte where, and the FIFO filled anew
FILLED = f"""def fill():
	m[b + 0x18] |= 1 << 13
	m[b + 0x18] &= ~(1 << 13)
	for k in range(8): m[0x6001301c] = mem[(at + k) % 8]

fill()
print('target ' + 'ready')
end = time.ticks_add(time.ticks_ms(), {SECONDS * 1000})
while time.ticks_diff(end, time.ticks_ms()) > 0:
	if m[b + 0x20] & 0x80:
		m[b + 0x24] = 0x80
		got = [m[b + 0x1c] & 255 for k in range(m[b + 8] >> 8 & 63)]
		if got: at = got[0]
		for byte in got[1:]:
			mem[at % 8] = byte
			at += 1
		fill()

"""
# DET_START and SLAVE_STRETCH: held at an address to be read and with nothing to send
HELD = f"""new = True
m[b + 0x84] = 1 << 10 | 1 << 11
m[b + 4] |= 1 << 11
print('target ' + 'ready')
end = time.ticks_add(time.ticks_ms(), {SECONDS * 1000})
while time.ticks_diff(end, time.ticks_ms()) > 0:
	raw = m[b + 0x20]
	m[b + 0x24] = raw
	if raw & 1 << 15: new = True
	while m[b + 8] >> 8 & 63:
		byte = m[b + 0x1c] & 255
		if new: at = byte
		else:
			mem[at % 8] = byte
			at += 1
		new = False
	if raw & 1 << 16:
		m[b + 0x1c] = mem[at % 8]
		at += 1
		m[b + 0x84] = 1 << 10 | 1 << 11

"""
console = subprocess.Popen([hull, "exec", machine, "--", "console"], stdin=subprocess.PIPE,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def paste(text):
	"""A script by MicroPython's paste mode, a line at a time."""
	for line in ["\x05"] + [line + "\r" for line in text.split("\n")] + ["\x04"]:
		console.stdin.write(line.encode())
		console.stdin.flush()
		time.sleep(0.05)


def wait(pattern, seconds):
	end = time.monotonic() + seconds
	while time.monotonic() < end:
		found = re.search(pattern, open(output, "rb").read())
		if found:
			return found.group(0).decode().strip()
		time.sleep(0.1)
	return "nothing"


def ask(*words):
	ran = subprocess.run([hull, "exec", machine, "--", "i2c", *words], capture_output=True, text=True, timeout=60)
	return (ran.stdout + ran.stderr).strip()


time.sleep(1)
paste("import machine; print('has', hasattr(machine, 'I2CTarget'))")
driver = wait(rb"\nhas (True|False)\r?\n", 20) == "has True"
paste(START + (DRIVER if driver else SET + (FILLED if chip == "esp32" else HELD)) + "print('memory', bytes(mem))")
print("by", "ESP-IDF" if driver else "registers", wait(rb"\ntarget ready", 30))
time.sleep(0.5)
print("read", ask("0x42", "w02"), ask("0x42", "r3"))
if chip != "esp32":
	print("again", ask("0x42", "w05", "r3"))
print("write", ask("0x42", "w0155aa"))
time.sleep(0.5)
print("elsewhere", ask("0x43", "r1"))
print(wait(rb"\nmemory [^\r\n]*", 40))
console.terminate()
console.wait()
