"""ble_pair.py -- pair a vm's kernel with a Bluetooth LE peer by itself, with
no bluetoothd (test/ble_test.sh): over the management socket, as btmgmt does,
but answering the confirmation btmgmt asks a person for. Usage:
	ble_pair.py pair ADDRESS   the pairing asked for, its result printed
	ble_pair.py answer SECONDS any peer's pairing confirmed as it asks
Prints `paired STATUS` with the kernel's status, 0 being success, `confirmed
ADDRESS` for each answer, and `key ENCRYPTED` where a new long term key came.
Bounded: 60 seconds, or those given."""
import ctypes
import os
import select
import socket
import struct
import sys
import time

READ_INFO, SET_IO, SET_SECURE, PAIR, CONFIRM = 0x0004, 0x0018, 0x002d, 0x0019, 0x001c
DONE, STATUS, NEW_KEY, ASKED = 0x0001, 0x0002, 0x000a, 0x000f

libc = ctypes.CDLL(None, use_errno=True)
fd = libc.socket(31, socket.SOCK_RAW | socket.SOCK_CLOEXEC, 1)   # AF_BLUETOOTH, BTPROTO_HCI
address = struct.pack("<HHH", 31, 0xffff, 3)                     # HCI_DEV_NONE, HCI_CHANNEL_CONTROL
if fd < 0 or libc.bind(fd, address, len(address)) != 0:
	sys.exit("the management socket: " + os.strerror(ctypes.get_errno()))


def command(op, body=b""):
	os.write(fd, struct.pack("<HHH", op, 0, len(body)) + body)


command(SET_IO, b"\x03")       # NoInputNoOutput: the just-works way
seconds = 60.0
if sys.argv[1] == "pair":
	peer = bytes(int(part, 16) for part in reversed(sys.argv[2].split(":")))
	command(PAIR, peer + b"\x01\x03")
else:
	seconds = float(sys.argv[2])
end = time.monotonic() + seconds
while time.monotonic() < end:
	if not select.select([fd], [], [], 0.5)[0]:
		continue
	message = os.read(fd, 1024)
	event, _, _ = struct.unpack_from("<HHH", message)
	body = message[6:]
	if event == ASKED:
		command(CONFIRM, body[:7])
		print("confirmed", ":".join("%02X" % byte for byte in reversed(body[:6])), flush=True)
	elif event == NEW_KEY:
		print("key", len(body), flush=True)
	elif event in (DONE, STATUS) and struct.unpack_from("<H", body)[0] == PAIR:
		print("paired", body[2], flush=True)
		break
