"""mp_wifi.py -- MicroPython on an ESP32 board under hull, its WiFi joined
(test/board_test.sh): over `hull exec -t ID -- console`, as a person at
its serial port would, the station started, PICSimLabWifi -- the open
access point hull's patched qemu models -- joined, and its address asked.
Prints what the REPL said. Usage: mp_wifi.py HULL ID. Bounded: every wait
ends, and the console is closed at the end. With NAME PASSWORD after ID,
that network, and the station's status where it did not join; with ADDRESS,
twelve hex digits, after those, the station has that one."""
import os
import pty
import select
import subprocess
import sys
import time

hull, machine = sys.argv[1], sys.argv[2]
name, password = sys.argv[3:5] if len(sys.argv) > 4 else ("PICSimLabWifi", "")
primary, secondary = pty.openpty()
child = subprocess.Popen([hull, "exec", "-t", machine, "--", "console"],
                         stdin=secondary, stdout=secondary, stderr=secondary)
os.close(secondary)
said = b""


def read(seconds):
	global said
	end = time.monotonic() + seconds
	while time.monotonic() < end:
		ready, _, _ = select.select([primary], [], [], 0.2)
		if ready:
			try:
				said += os.read(primary, 4096)
			except OSError:
				return


def type_line(text, seconds):
	"""The line typed, then what comes until the REPL prompts again -- the
	line done -- or `seconds` pass: a loaded host slows the board in
	-icount's time, w.active(True) on an S3 taking a minute at load 150."""
	prompts = said.count(b">>> ")
	for byte in (text + "\r").encode():
		os.write(primary, bytes([byte]))
		time.sleep(0.005)
	end = time.monotonic() + seconds
	while time.monotonic() < end and said.count(b">>> ") <= prompts:
		read(0.2)


read(1)
type_line("", 10)
type_line("import network", 30)
type_line("w = network.WLAN(network.STA_IF); w.active(True)", 120)
# One trying yet, with a password refused before, takes no other.
type_line("w.disconnect()", 30)
if len(sys.argv) > 5:
	type_line("w.config(mac=bytes.fromhex(%r)); print('address', w.config('mac').hex())" % sys.argv[5], 30)
type_line("w.connect(%r, %r)" % (name, password), 30)
asked = time.monotonic() + 120
while time.monotonic() < asked:
	type_line("print('wifi', w.isconnected(), w.ifconfig()[0], w.status())", 30)
	read(1)
	# 202 is its WRONG_PASSWORD, for which it goes on trying.
	if b"wifi True" in said or b"0.0.0.0 202" in said:
		break
child.terminate()
try:
	child.wait(5)
except subprocess.TimeoutExpired:
	child.kill()
sys.stdout.write(said.decode(errors="replace").replace("\r", ""))
