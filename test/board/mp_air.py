"""mp_air.py -- MicroPython on an ESP32 under hull, its WiFi on an air
(test/air_board_test.sh): over `hull exec -t ID -- console`, as a person at
its serial port would, the station started with an address of its own --
the air's access points run no DHCP -- the network joined, and then a line
a second of whether it is joined and at what signal. Usage: mp_air.py HULL
ID SSID ADDRESS SECONDS [WAIT [PASSWORD]]. Prints what the REPL said. Bounded: every wait
ends, the loop is the board's own of SECONDS, and the console is closed at
the end. The board's seconds are its own: under (icount 3) on a loaded
host they ran at half the host's or less, so the loop's end is waited
for, up to WAIT host seconds where a sixth argument gives it."""
import os
import pty
import select
import subprocess
import sys
import time

hull, machine, name, address, seconds = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4], int(sys.argv[5])
wait = int(sys.argv[6]) if len(sys.argv) > 6 else seconds * 3 + 10
password = sys.argv[7] if len(sys.argv) > 7 else None
gateway = address.rsplit(".", 1)[0] + ".1"
primary, secondary = pty.openpty()
child = subprocess.Popen([hull, "exec", "-t", machine, "--", "console"],
                         stdin=secondary, stdout=secondary, stderr=secondary)
os.close(secondary)
said = b""


def read(seconds, until=None):
	global said
	end = time.monotonic() + seconds
	while time.monotonic() < end and (until is None or until not in said):
		ready, _, _ = select.select([primary], [], [], 0.2)
		if ready:
			try:
				said += os.read(primary, 4096)
			except OSError:
				return


def type_line(text, seconds, until=None):
	for byte in (text + "\r").encode():
		os.write(primary, bytes([byte]))
		time.sleep(0.005)
	read(seconds, until)


read(1)
type_line("", 1)
type_line("import network, time", 1)
type_line("w = network.WLAN(network.STA_IF); w.active(True)", 6)
type_line("w.ifconfig((%r, '255.255.255.0', %r, %r))" % (address, gateway, gateway), 1)
type_line("w.connect(%r, %r)" % (name, password) if password else "w.connect(%r)" % name, 1)
# One line, the loop's block ended by the empty line after it.
type_line("for i in range(%d): print('t=%%d' %% i, 'wifi', w.isconnected(), w.status(), "
          "w.status('rssi') if w.isconnected() else 0); time.sleep(1)" % seconds, 0.5)
type_line("", 1)
type_line("print('loop', 'end')", wait, b"loop end")
child.terminate()
try:
	child.wait(5)
except subprocess.TimeoutExpired:
	child.kill()
sys.stdout.write(said.decode(errors="replace").replace("\r", ""))
