"""enc_avr.py -- an Arduino Uno's ENC28J60 talked to over its segment
(test/board_test.sh), test/board/enc_avr.c on it. Usage: enc_avr.py HULL
SEGMENT MACHINE OUTPUT PCAP: OUTPUT is the machine's UART, as `hull run`
writes it; PCAP is where the capture of its way out goes, a name in the
current directory. Frames are put toward it by `hull segment inject` and
what it sends is read from the capture. Prints a line of each:
  arp True          an ARP request for 10.9.9.15 answered, rightly
  ping 3            echo requests answered with their data and right sums
  pktif LINE        what the firmware said of PKTIF (erratum 6)
  rdpt LINE         and of an even ERXRDPT (erratum 14)
  abort LINE ...    and of a frame aborted and the next (errata 12, 13)
  sent A T          frames "after abort" and "after txrst" seen on the wire
  link 0 1          the link pulled and put back, as INT told it
  again 1           a ping answered after all that
Every wait ends."""
import os
import re
import struct
import subprocess
import sys
import time

hull, segment, machine, output, pcap = sys.argv[1:6]
asker_mac = bytes.fromhex("020000000002")
own_mac = bytes.fromhex("020000000015")
asker_ip, own_ip = bytes([10, 9, 9, 2]), bytes([10, 9, 9, 15])


def run(*words):
	return subprocess.run([hull, *words], capture_output=True, text=True, timeout=30)


def inject(frame, count=1):
	run("segment", segment, "inject", machine, "frame=" + frame.hex(), "count=%d" % count, "every=100")


def lines():
	try:
		with open(output, "rb") as said:
			text = said.read().decode("ascii", "replace").replace("\r", "")
			# The emulator's warnings share the file, and fall within a
			# line of the board's as it is being written.
			return re.sub(r"qemu-system-avr: warning: [^\n]*\n", "", text).split("\n")
	except OSError:
		return []


def said(start, seconds=20, after=0):
	"""The first line from `after` on beginning with `start`, and where."""
	until = time.monotonic() + seconds
	while time.monotonic() < until:
		got = lines()
		for i in range(after, len(got) - 1):
			if got[i].startswith(start):
				return got[i], i + 1
		time.sleep(0.2)
	return None, after


def frames():
	try:
		data = open(pcap, "rb").read()
	except OSError:
		return []
	at, got = 24, []
	while at + 16 <= len(data):
		size = struct.unpack("<IIII", data[at:at + 16])[2]
		got.append(data[at + 16:at + 16 + size])
		at += 16 + size
	return got


def checksum(data):
	if len(data) & 1:
		data += b"\0"
	total = sum(struct.unpack("!%dH" % (len(data) // 2), data))
	while total >> 16:
		total = (total & 0xffff) + (total >> 16)
	return ~total & 0xffff


def echo_request(sequence, data):
	icmp = struct.pack("!BBHHH", 8, 0, 0, 0x4242, sequence) + data
	icmp = icmp[:2] + struct.pack("!H", checksum(icmp)) + icmp[4:]
	ip = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(icmp), sequence, 0, 64, 1, 0, asker_ip, own_ip)
	ip = ip[:10] + struct.pack("!H", checksum(ip)) + ip[12:]
	return own_mac + asker_mac + b"\x08\x00" + ip + icmp


def replies(sequence, data):
	"""Echo replies seen for `sequence` whose sums and data are right."""
	right = 0
	for f in frames():
		if len(f) < 42 or f[12:14] != b"\x08\x00" or f[:6] != asker_mac or f[6:12] != own_mac:
			continue
		ip, icmp = f[14:34], f[34:14 + struct.unpack("!H", f[16:18])[0]]
		right += (ip[9] == 1 and ip[12:16] == own_ip and ip[16:20] == asker_ip and checksum(ip) == 0 and
		          icmp[0] == 0 and checksum(icmp) == 0 and struct.unpack("!HH", icmp[4:8]) == (0x4242, sequence) and
		          icmp[8:] == data)
	return right


def ping(sequence):
	data = bytes(range(sequence, sequence + 32))
	for _ in range(3):
		inject(echo_request(sequence, data))
		until = time.monotonic() + 5
		while time.monotonic() < until:
			if replies(sequence, data):
				return 1
			time.sleep(0.2)
	return 0


def command(letter):
	return b"\xff" * 6 + asker_mac + b"\x88\xb5" + letter.encode() + bytes(45)


filler = b"\xff" * 6 + asker_mac + b"\x88\xb5" + b"x" + bytes(45)

# The capture first, its file made by the core.
for _ in range(40):
	if run("segment", segment, "capture", machine, "out", pcap).returncode == 0:
		break
	time.sleep(0.25)

arp = b"\xff" * 6 + asker_mac + b"\x08\x06" + struct.pack("!HHBBH", 1, 0x0800, 6, 4, 1) + \
	asker_mac + asker_ip + bytes(6) + own_ip
answered = False
for _ in range(3):
	inject(arp)
	until = time.monotonic() + 5
	while not answered and time.monotonic() < until:
		answered = any(f[:6] == asker_mac and f[12:14] == b"\x08\x06" and f[20:22] == b"\x00\x02" and
		               f[22:28] == own_mac and f[28:32] == own_ip and f[32:38] == asker_mac and f[38:42] == asker_ip
		               for f in frames())
		time.sleep(0.2)
	if answered:
		break
print("arp", answered)
print("ping", sum(ping(n) for n in (1, 2, 3)))

line, at = said("up")
for letter, name in (("p", "pktif"), ("r", "rdpt")):
	inject(command(letter))
	line, at = said(name + " wait", after=at)
	inject(filler, 2)
	line, at = said(name + " ", after=at)
	print(name, line)
line, at = said("recovered", after=at)

inject(command("t"))
told = []
for start in ("abort", "stuck", "txrst sent"):
	line, at = said(start, after=at)
	told.append(line)
print("abort", " / ".join(str(t) for t in told))
time.sleep(0.5)
print("sent", sum(b"after abort" in f for f in frames()), sum(b"after txrst" in f for f in frames()))

states = []
for state in ("down", "up"):
	run("exec", machine, "--", "link", state)
	line, at = said("link ", after=at)
	states.append(line[5:] if line else "none")
print("link", " ".join(states))
print("again", ping(9))
run("segment", segment, "capture", "stop")
