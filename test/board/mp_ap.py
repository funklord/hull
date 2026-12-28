"""mp_ap.py -- MicroPython's own access point on an ESP32 or ESP8266 under hull, WPA2
(test/board_test.sh): made over `hull exec ID -- console`, a server on it at
the address hull's NAT forwards to, and a client here that is sent 30000
bytes and says hello. Usage: mp_ap.py HULL ID OUTPUT PORT PASSWORD [hidden],
OUTPUT the run's, which the console's answers are read from; hidden, the
access point's name left out of its beacons. Every wait ends."""
import re
import socket
import subprocess
import sys
import time

hull, machine, output, port, password = sys.argv[1:6]
hidden = ", hidden=True" if sys.argv[6:7] == ["hidden"] else ""


def whole(found, text):
	"""`found`, but for a word at the very end of `text`, which may go on."""
	return None if found and found.end() == len(text) and text[-1:].isalnum() else found


def wait(mark, seconds):
	end = time.monotonic() + seconds
	while time.monotonic() < end:
		text = open(output, "rb").read().replace(b"\r", b"")
		found = whole(re.search(mark, text), text)
		if found:
			return found
		time.sleep(0.3)
	return None


wait(rb"MicroPython v", 90)
time.sleep(2)
console = subprocess.Popen([hull, "exec", machine, "--", "console"], stdin=subprocess.PIPE,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
time.sleep(1)
for line, mark in (
		("import network, socket; a = network.WLAN(network.AP_IF); print('up', a.active(True))", rb"\nup (True|None)"),
		(f"print('set', a.config(essid='board', password={password!r}, authmode=network.AUTH_WPA2_PSK{hidden}))",
		 rb"\nset None"),
		("a.ifconfig(('10.0.2.15', '255.255.255.0', '10.0.2.15', '10.0.2.3')); s = socket.socket(); "
		 "s.bind(('0.0.0.0', 80)); s.listen(2); print('listens')", rb"\nlistens")):
	console.stdin.write(line.encode() + b"\r")
	console.stdin.flush()
	if not wait(mark, 40):
		print("no", mark)
# An ESP8266's a.status('stations') is of those its DHCP server knows.
if not wait(rb"station has the keys of the guest's access point", 40):
	print("no station joined")
console.stdin.write(b"c, w = s.accept(); c.write(b'x' * 30000); print('heard', c.recv(40)); c.close()\r")
console.stdin.flush()
address = re.search(r"(?m)^" + re.escape(machine) + r"\s+(127\.107\.\d+\.\d+)", subprocess.run([hull, "ps"], capture_output=True, text=True).stdout)
got = 0
# The keys come a moment after the station does.
time.sleep(3)
try:
	with socket.create_connection((address.group(1) if address else "127.0.0.1", int(port)), 20) as client:
		client.settimeout(20)
		client.sendall(b"hello board")
		while got < 30000:
			piece = client.recv(65536)
			if not piece:
				break
			got += len(piece)
except OSError as error:
	print("client:", error)
heard = wait(rb"\nheard (b'[^\n]*')", 10)
print(f"got {got}, heard {heard.group(1).decode() if heard else None}")
console.terminate()
console.wait()
if got != 30000:
	print(open(output, "rb").read().decode(errors="replace")[-1500:])
