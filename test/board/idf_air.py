"""idf_air.py -- test/board/idf_sta's ESP-IDF station under hull, its WiFi on
an air (test/air_board_test.sh): over `hull exec -t ID -- console`, as a
person at its serial port would, it waits for the firmware's "idf_sta:
ready", types the line it asks for -- MODE SECONDS SSID [PASSWORD] -- and
prints what the console said until "loop end". Usage: idf_air.py HULL ID
MODE SECONDS SSID WAIT [PASSWORD]. Bounded: a minute for the firmware to be
ready, WAIT host seconds for its loop, and the console closed at the end."""
import os
import pty
import select
import subprocess
import sys
import time

hull, machine, mode, seconds, name, wait = sys.argv[1:7]
password = sys.argv[7] if len(sys.argv) > 7 else ""
primary, secondary = pty.openpty()
child = subprocess.Popen([hull, "exec", "-t", machine, "--", "console"],
                         stdin=secondary, stdout=secondary, stderr=secondary)
os.close(secondary)
said = b""


def read(seconds, until):
	global said
	end = time.monotonic() + seconds
	while time.monotonic() < end and until not in said:
		ready, _, _ = select.select([primary], [], [], 0.2)
		if ready:
			try:
				said += os.read(primary, 4096)
			except OSError:
				return


read(60, b"idf_sta: ready")
for byte in ("%s %s %s %s\r" % (mode, seconds, name, password)).encode():
	os.write(primary, bytes([byte]))
	time.sleep(0.005)
read(int(wait), b"loop end")
child.terminate()
try:
	child.wait(5)
except subprocess.TimeoutExpired:
	child.kill()
sys.stdout.write(said.decode(errors="replace").replace("\r", ""))
