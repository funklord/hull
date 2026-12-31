"""mp_air_ap.py -- two boards' MicroPython under hull, their WiFi on one air
(test/air_board_test.sh): the first an open access point as its driver makes
one, 40 MHz wide on channel 1, the second a station that scans for it, joins
it and is given an address by its DHCP server. Usage: mp_air_ap.py HULL AP
STATION, both up. Prints what the station said: "scan [CHANNEL]", then
"joined True ADDRESS", and "echoed True" for each of eight the access point has
answered by UDP, a frame to one station, where DHCP's are to all; then of ESP-NOW,
by the access point's radio and the station's, "now True" each, told of its
ACK, "heard TEXT" each, and "nobody 1 1 1" for one to a MAC nobody has, sent,
told of and failed. Every wait ends."""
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
# A task's wait on the socket would hold the access point's prompt, so its
# answers are made by hand: whatever has come is sent back.
ap.wait(rb"\nbound\n", 20, "import socket; s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); "
        "s.bind(('0.0.0.0', 7)); s.settimeout(3); print('bound')")
sta.wait(rb"\nready\n", 20, "import socket; s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); "
         "s.settimeout(3); print('ready')")
ap.wait(rb"\ndefined\n", 20, "exec('def back():\\n try:\\n  s.sendto(*s.recvfrom(64)); return True\\n except OSError: return False'); "
        "print('defined')")
sta.wait(rb"\ndefined\n", 20, "exec('def heard():\\n try:\\n  return s.recv(64) == b\"hull\"\\n except OSError: return False'); "
         "print('defined')")
# More than one: the station's driver agrees on a block ack with the first,
# and what follows is held for order by the access point's.
for _ in range(8):
	sta.wait(rb"\nsent\n", 20, "x = s.sendto(b'hull', ('192.168.4.1', 7)); print('sent')")
	ap.wait(rb"\nback \w+\n", 20, "print('back', back())")
	sta.wait(rb"\nechoed \w+\n", 20, "print('echoed', heard())")
# ESP-NOW, a frame to a MAC with no network: each to the other, told of its
# ACK, and the access point's to nobody, told there was none.
macs = []
for board, interface in ((ap, "a"), (sta, "w")):
	board.wait(rb"\nmac \w+\n", 20, "import espnow; e = espnow.ESPNow(); e.active(True); "
	           "print('mac', %s.config('mac').hex())" % interface)
	found = re.findall(rb"\nmac (\w+)", board.said.replace(b"\r", b""))
	macs.append(found[-1].decode() if found else "020000000001")
ap.wait(rb"\npeers\n", 20, "p = bytes.fromhex('%s'); q = bytes.fromhex('0200000000aa'); "
        "e.add_peer(p, ifidx=network.AP_IF); e.add_peer(q, ifidx=network.AP_IF); print('peers')" % macs[1])
sta.wait(rb"\npeers\n", 20, "p = bytes.fromhex('%s'); e.add_peer(p); print('peers')" % macs[0])
ap.wait(rb"\nnow \w+\n", 30, "print('now', e.send(p, b'from the point'))")
sta.wait(rb"\nheard [^\n]*\n", 30, "print('heard', e.recv(5000)[1])")
sta.wait(rb"\nnow \w+\n", 30, "print('now', e.send(p, b'from the station'))")
ap.wait(rb"\nheard [^\n]*\n", 30, "print('heard', e.recv(5000)[1])")
# Not by send()'s own wait, 100 ms, which 32 tries may outlast.
ap.wait(rb"\nnobody [^\n]*\n", 40, "import time; b = e.stats(); e.send(q, b'to nobody', False); time.sleep(3); "
        "print('nobody', *[n - o for n, o in zip(e.stats()[:3], b)])")
ap.close()
sta.close()
sys.stdout.write((ap.said + sta.said).decode(errors="replace").replace("\r", ""))
