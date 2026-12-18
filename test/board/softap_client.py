"""softap_client.py QEMU FIRMWARE [ROMS] -- the host side as a client of a guest's
SoftAP (project.md section 5.0): an ESP32-C6 running MicroPython, its WiFi
NIC on a UDP socket netdev, makes an open access point; this script is the
station that joins it, the model's host station, by speaking Ethernet with
that station's MAC: a DHCP lease from the guest's server, then an ARP and
a ping of the guest at the address it gave.

qemu is run bare, its serial port on a loopback TCP port for typing (a Unix
socket's path would be too long under a deep TMPDIR), and killed
however this ends. Every wait has an end, and the whole has one: SIGALRM at
LIMIT seconds. Prints `lease ADDRESS` and `ping ADDRESS ok`, or what went
wrong, and exits 0 only where both came. ROMS is qemu's -L, the chip's boot
ROM's directory: by default qemu/share/qemu of the tree QEMU is in, as hull
installs Espressif's.
"""

import os
import random
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time

LIMIT = 240
STATION = bytes.fromhex("025336300002")   # the model's host station on a SoftAP
BROADCAST = b"\xff" * 6


def checksum(data):
	if len(data) % 2:
		data += b"\0"
	total = sum(struct.unpack("!%dH" % (len(data) // 2), data))
	while total >> 16:
		total = (total & 0xffff) + (total >> 16)
	return ~total & 0xffff


def ipv4(source, destination, protocol, payload):
	header = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(payload), random.randrange(65536), 0, 64,
	                     protocol, 0, source, destination)
	return header[:10] + struct.pack("!H", checksum(header)) + header[12:] + payload


def dhcp(kind, xid, requested=None, server=None):
	options = b"\x63\x82\x53\x63" + bytes([53, 1, kind])
	if requested:
		options += bytes([50, 4]) + requested
	if server:
		options += bytes([54, 4]) + server
	options += b"\xff"
	bootp = struct.pack("!BBBBIHH4s4s4s4s16s64s128s", 1, 1, 6, 0, xid, 0, 0x8000, b"\0" * 4, b"\0" * 4,
	                    b"\0" * 4, b"\0" * 4, STATION + b"\0" * 10, b"", b"") + options
	udp = struct.pack("!HHHH", 68, 67, 8 + len(bootp), 0) + bootp
	return BROADCAST + STATION + b"\x08\x00" + ipv4(b"\0" * 4, b"\xff" * 4, 17, udp)


def dhcp_answer(frame, xid):
	"""(kind, yiaddr, server) of a DHCP answer to `xid`, or None."""
	if len(frame) < 14 + 20 + 8 + 240 or frame[12:14] != b"\x08\x00" or frame[23] != 17:
		return None
	ip = frame[14:]
	length = (ip[0] & 15) * 4
	udp = ip[length:]
	if struct.unpack("!H", udp[2:4])[0] != 68:
		return None
	bootp = udp[8:]
	if struct.unpack("!I", bootp[4:8])[0] != xid or bootp[236:240] != b"\x63\x82\x53\x63":
		return None
	yiaddr, kind, server, at = bootp[16:20], None, None, 240
	while at < len(bootp) and bootp[at] != 255:
		if bootp[at] == 0:
			at += 1
			continue
		code, size = bootp[at], bootp[at + 1]
		value = bootp[at + 2:at + 2 + size]
		if code == 53:
			kind = value[0]
		elif code == 54:
			server = value
		at += 2 + size
	return kind, yiaddr, server


class link:
	"""The NIC's netdev: qemu's socket netdev, UDP to and from it."""

	def __init__(self):
		self.ours = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
		self.ours.bind(("127.0.0.1", 0))
		probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
		probe.bind(("127.0.0.1", 0))
		self.theirs = probe.getsockname()[1]
		probe.close()

	def send(self, frame):
		self.ours.sendto(frame, ("127.0.0.1", self.theirs))

	def frames(self, seconds):
		end = time.monotonic() + seconds
		while time.monotonic() < end:
			self.ours.settimeout(max(0.05, end - time.monotonic()))
			try:
				data, _ = self.ours.recvfrom(4096)
			except socket.timeout:
				continue
			yield data


def main():
	qemu, firmware = sys.argv[1], sys.argv[2]
	roms = sys.argv[3] if len(sys.argv) > 3 else os.path.join(
		os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(qemu)))), "qemu", "share", "qemu")
	signal.signal(signal.SIGALRM, lambda *_: sys.exit("softap_client: no end in %d s" % LIMIT))
	signal.alarm(LIMIT)
	with tempfile.TemporaryDirectory() as work:
		flash = os.path.join(work, "flash.bin")
		with open(firmware, "rb") as source, open(flash, "wb") as copy:
			copy.write(source.read())
		probe = socket.socket()
		probe.bind(("127.0.0.1", 0))
		serial_port = probe.getsockname()[1]
		probe.close()
		net = link()
		log = open(os.path.join(work, "qemu.log"), "w+b")
		emulator = subprocess.Popen(
			[qemu, "-nodefaults", "-no-user-config", "-machine", "esp32c6", "-display", "none",
			 "-icount", "shift=3", "-serial", "tcp:127.0.0.1:%d,server=on,wait=off" % serial_port,
			 "-drive", "file=%s,if=mtd,format=raw" % flash, "-L", roms,
			 "-nic", "socket,model=esp32c6_wifi,udp=127.0.0.1:%d,localaddr=127.0.0.1:%d" %
			 (net.ours.getsockname()[1], net.theirs)],
			stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
		try:
			return run(emulator, serial_port, net, log)
		finally:
			emulator.kill()
			emulator.wait()


def run(emulator, serial_port, net, log):
	console = socket.socket()
	for _ in range(100):
		try:
			console.connect(("127.0.0.1", serial_port))
			break
		except OSError:
			time.sleep(0.1)
	else:
		log.seek(0)
		print("softap_client: qemu's serial port never answered:", log.read()[-300:])
		return 1
	console.settimeout(0.2)
	said = b""

	def wait_for(text, seconds):
		nonlocal said
		end = time.monotonic() + seconds
		while text not in said and time.monotonic() < end and emulator.poll() is None:
			try:
				said += console.recv(4096)
			except socket.timeout:
				pass
		return text in said

	# What it said before this connected is gone: a prompt asked for.
	for _ in range(30):
		console.sendall(b"\r\n")
		if wait_for(b">>> ", 2):
			break
	if b">>> " not in said:
		print("softap_client: no MicroPython prompt:", said[-300:])
		return 1
	for line in ("import network",
	             "ap = network.WLAN(network.AP_IF)",
	             "ap.config(essid='hullap', authmode=0)",
	             "ap.active(True)",
	             "print('ap', ap.ifconfig()[0])"):
		said = b""
		console.sendall(line.encode() + b"\r\n")
		wait_for(b">>> ", 30)
	# The host station joins once the SoftAP beacons; asked until a lease.
	xid = random.randrange(1 << 32)
	lease = server = None
	end = time.monotonic() + 90
	while lease is None and time.monotonic() < end:
		net.send(dhcp(1, xid))
		for frame in net.frames(2):
			answer = dhcp_answer(frame, xid)
			if answer and answer[0] == 2:
				offered, server = answer[1], answer[2]
				net.send(dhcp(3, xid, offered, server))
			elif answer and answer[0] == 5:
				lease = answer[1]
				break
	if lease is None:
		log.seek(0)
		print("softap_client: no lease; qemu said:",
		      [l for l in log.read().decode(errors="replace").splitlines() if "esp32_wifi" in l][-5:])
		return 1
	guest = server or bytes([192, 168, 4, 1])
	print("lease %s" % socket.inet_ntoa(lease))
	# The guest's MAC by ARP, then an echo to it.
	arp = struct.pack("!HHBBH6s4s6s4s", 1, 0x0800, 6, 4, 1, STATION, lease, b"\0" * 6, guest)
	net.send(BROADCAST + STATION + b"\x08\x06" + arp)
	mac = None
	for frame in net.frames(10):
		if frame[12:14] == b"\x08\x06" and frame[20:22] == b"\x00\x02" and frame[28:32] == guest:
			mac = frame[22:28]
			break
	if mac is None:
		print("softap_client: no ARP answer from %s" % socket.inet_ntoa(guest))
		return 1
	icmp = struct.pack("!BBHHH", 8, 0, 0, 0x4855, 1) + b"hull" * 8
	icmp = icmp[:2] + struct.pack("!H", checksum(icmp)) + icmp[4:]
	net.send(mac + STATION + b"\x08\x00" + ipv4(lease, guest, 1, icmp))
	for frame in net.frames(10):
		if frame[12:14] == b"\x08\x00" and frame[23] == 1 and frame[26:30] == guest and \
		   frame[14 + (frame[14] & 15) * 4] == 0:
			print("ping %s ok" % socket.inet_ntoa(guest))
			return 0
	print("softap_client: no echo from %s" % socket.inet_ntoa(guest))
	return 1


if __name__ == "__main__":
	sys.exit(main())
