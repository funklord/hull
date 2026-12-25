"""air_ccmp_pcap.py -- what a capture of an air's frames (`hull segment
air-NAME capture all in FILE`) says of a WPA2 network on it, for
test/air_board_test.sh: each radio's frame is an Ethernet frame of type
0x88b5, its 802.11 frame 34 bytes in (agent/air.h). Counts the data frames
that carry data and are protected; those that carry data in the clear,
EAPOL's handshake aside, which goes in the clear before there are keys; and
the frames, of any kind, holding the pings' pattern "hull" three times
over. Prints `protected N clear-data N marker N`, and on a second line
`management protected N clear N`: the robust management frames to one
station -- disassociations, deauthentications and actions -- protected
(802.11w) and not, a forged one among the latter. Usage: air_ccmp_pcap.py
FILE [WLAN]: with WLAN, the 802.11 frames are written there too as a pcap
of their own link type (105), which Wireshark decrypts given the
network's password."""
import struct
import sys

AIR_TYPE = 0x88b5
AIR_HEAD = 34
EAPOL_LLC = bytes([0xaa, 0xaa, 0x03, 0, 0, 0, 0x88, 0x8e])
MARKER = b"hullhullhull"


def frames(path):
	with open(path, "rb") as f:
		data = f.read()
	if len(data) < 24:
		return
	endian = "<" if data[:4] == b"\xd4\xc3\xb2\xa1" or data[:4] == b"\x4d\x3c\xb2\xa1" else ">"
	at = 24
	while at + 16 <= len(data):
		_, _, length, _ = struct.unpack(endian + "IIII", data[at:at + 16])
		at += 16
		yield data[at:at + length]
		at += length


def header_length(frame):
	length = 24
	if (frame[1] & 3) == 3:
		length += 6
	if frame[0] & 0x80:
		length += 2
	return length


protected = clear = marker = 0
management_protected = management_clear = 0
wlan = open(sys.argv[2], "wb") if len(sys.argv) > 2 else None
if wlan:
	wlan.write(struct.pack("<IHHiIII", 0xa1b2c3d4, 2, 4, 0, 0, 65535, 105))
for packet in frames(sys.argv[1]):
	if len(packet) < AIR_HEAD + 24 or struct.unpack(">H", packet[12:14])[0] != AIR_TYPE or packet[14] != 1:
		continue
	frame = packet[AIR_HEAD:]
	if wlan:
		wlan.write(struct.pack("<IIII", 0, 0, len(frame), len(frame)) + frame)
	if MARKER in frame:
		marker += 1
	kind, subtype = (frame[0] >> 2) & 3, frame[0] >> 4
	if kind == 0 and subtype in (10, 12, 13) and not frame[4] & 1:
		if frame[1] & 0x40:
			management_protected += 1
		else:
			management_clear += 1
	# A data frame that carries data: not a null function, QoS's or not.
	if kind != 2 or subtype & 4:
		continue
	body = frame[header_length(frame):]
	if frame[1] & 0x40:
		protected += 1
	elif not body.startswith(EAPOL_LLC):
		clear += 1
if wlan:
	wlan.close()
print("protected %d clear-data %d marker %d" % (protected, clear, marker))
print("management protected %d clear %d" % (management_protected, management_clear))
