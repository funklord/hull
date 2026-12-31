"""air_frames_pcap.py -- what a capture of an air's frames (`hull segment
air-NAME capture all in FILE`) says of how its data went, for
test/air_board_test.sh: prints `data N again N odd N` -- the data frames to
one station that carry data, those among them marked as sent before, and the
frames that are no 802.11 frame at all, their version other than 0. An
aggregate put on the air whole is the last; one whose block ack never came is
the second. Usage: air_frames_pcap.py FILE."""
import struct
import sys

AIR_TYPE = 0x88b5
AIR_HEAD = 34

with open(sys.argv[1], "rb") as f:
	capture = f.read()
endian = "<" if capture[:4] in (b"\xd4\xc3\xb2\xa1", b"\x4d\x3c\xb2\xa1") else ">"
data = again = odd = 0
at = 24
while at + 16 <= len(capture):
	length = struct.unpack(endian + "IIII", capture[at:at + 16])[2]
	packet = capture[at + 16:at + 16 + length]
	at += 16 + length
	if len(packet) < AIR_HEAD + 10 or struct.unpack(">H", packet[12:14])[0] != AIR_TYPE or packet[14] != 1:
		continue
	frame = packet[AIR_HEAD:]
	if frame[0] & 3:
		odd += 1
	elif frame[0] & 0x4c == 0x08 and not frame[4] & 1:
		data += 1
		again += frame[1] >> 3 & 1
print(f"data {data} again {again} odd {odd}")
