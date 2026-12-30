"""mp_air_ap.py -- two boards' MicroPython under hull, their WiFi on one air
(test/air_board_test.sh): the first an open access point as its driver makes
one, 40 MHz wide on channel 1, the second a station that scans for it, joins
it and is given an address by its DHCP server. Usage: mp_air_ap.py HULL AP
STATION, both up. Prints what the station said: "scan [CHANNEL]", then
"joined True ADDRESS". Every wait ends."""
import os
import pty
import re
import select
import subprocess
import sys
import time

hull, point, station = sys.argv[1:4]


class Repl:
	"""A board's prompt, over `hull exec -t ID -- console`."""

	def __init__(self, machine):
		self.primary, secondary = pty.openpty()
		self.child = subprocess.Popen([hull, "exec", "-t", machine, "--", "console"],
		                              stdin=secondary, stdout=secondary, stderr=secondary)
		os.close(secondary)
		self.said = b""
		self.wait(rb"\n>>> $", 5, "")

	def wait(self, mark, seconds, line):
		"""LINE typed, and MARK awaited in what is said after it."""
		start = len(self.said)
		for byte in (line + "\r").encode():
			os.write(self.primary, bytes([byte]))
			time.sleep(0.005)
		end = time.monotonic() + seconds
		while time.monotonic() < end and not re.search(mark, self.said[start:].replace(b"\r", b"")):
			if select.select([self.primary], [], [], 0.2)[0]:
				try:
					self.said += os.read(self.primary, 4096)
				except OSError:
					return

	def close(self):
		self.child.terminate()
		try:
			self.child.wait(5)
		except subprocess.TimeoutExpired:
			self.child.kill()


ap, sta = Repl(point), Repl(station)
ap.wait(rb"\nup [^\n]*\n", 60, "import network; a = network.WLAN(network.AP_IF); a.active(True); "
        "a.config(essid='wide-air', authmode=0); print('up', a.config('channel'))")
sta.wait(rb"\non \w+\n", 60, "import network, time; w = network.WLAN(network.STA_IF); print('on', w.active(True))")
# A scan of the board's takes some 2 s of its own; the access point's beacons
# may begin during the first.
for _ in range(3):
	sta.wait(rb"\nscan [^\n]*\n", 60, "print('scan', [x[2] for x in w.scan() if x[0] == b'wide-air'])")
	if re.search(rb"\nscan \[\d", sta.said):
		break
sta.wait(rb"\nasked\n", 20, "w.connect('wide-air'); print('asked')")
for _ in range(10):
	sta.wait(rb"\njoined [^\n]*\n", 30, "time.sleep(2); print('joined', w.isconnected(), w.ifconfig()[0])")
	if b"\njoined True" in sta.said:
		break
ap.close()
sta.close()
sys.stdout.write((ap.said + sta.said).decode(errors="replace").replace("\r", ""))
