#!/usr/bin/env python3
# modem_mbim.py -- MBIM 1.0 by hand on a cdc-wdm node, in a vm's guest
# (test/modem_test.sh): open, the device's caps, the SIM, the radio on,
# registration, attach, a bearer on APN "internet" and its IP configuration,
# and one on "refused", which the network turns down by cause 33. A line a
# step, `name=value`. Every read is bounded by a 5 s poll, so it ends.

import os
import select
import struct
import sys

BASIC = bytes([0xa2, 0x89, 0xcc, 0x33, 0xbc, 0xbb, 0x8b, 0x4f,
               0xb6, 0xb0, 0x13, 0x3e, 0xc2, 0xaa, 0xe6, 0xdf])
INTERNET = bytes([0x7e, 0x5e, 0x2a, 0x7e, 0x4e, 0x6f, 0x72, 0x72,
                  0x73, 0x6b, 0x65, 0x6e, 0x7e, 0x5e, 0x2a, 0x7e])

fd = os.open(sys.argv[1] if len(sys.argv) > 1 else "/dev/cdc-wdm0", os.O_RDWR)
transaction = 0


def exchange(message_type, body):
	global transaction
	transaction += 1
	os.write(fd, struct.pack("<III", message_type, 12 + len(body), transaction) + body)
	while True:
		ready, _, _ = select.select([fd], [], [], 5.0)
		if not ready:
			print("timeout=%d" % transaction)
			sys.exit(1)
		answer = os.read(fd, 4096)
		kind, length, tid = struct.unpack_from("<III", answer)
		if tid == transaction:
			return kind, answer


def command(cid, set_, buffer=b""):
	body = struct.pack("<II", 1, 0) + BASIC + struct.pack("<III", cid, 1 if set_ else 0, len(buffer)) + buffer
	kind, answer = exchange(3, body)
	status, length = struct.unpack_from("<II", answer, 40)
	return status, answer[48:48 + length]


def text(buffer, pair):
	at, n = struct.unpack_from("<II", buffer, pair)
	return buffer[at:at + n].decode("utf-16-le")


kind, answer = exchange(1, struct.pack("<I", 4096))
print("open=%x %d" % (kind, struct.unpack_from("<I", answer, 12)[0]))
status, caps = command(1, False)
print("caps=%d %s" % (status, text(caps, 40)))
status, ready = command(2, False)
print("sim=%d %d %s" % (status, struct.unpack_from("<I", ready, 0)[0], text(ready, 4)))
status, radio = command(3, True, struct.pack("<I", 1))
print("radio=%d %d" % (status, struct.unpack_from("<I", radio, 4)[0]))
status, register = command(9, False)
print("register=%d %d %s %s" % (status, struct.unpack_from("<I", register, 4)[0], text(register, 20), text(register, 28)))
status, packet = command(10, True, struct.pack("<I", 0))
print("attach=%d %d" % (status, struct.unpack_from("<I", packet, 4)[0]))


def connect(apn):
	name = apn.encode("utf-16-le")
	fixed = 60
	buffer = struct.pack("<II", 0, 1) + struct.pack("<II", fixed, len(name)) + struct.pack("<IIII", 0, 0, 0, 0)
	buffer += struct.pack("<III", 0, 0, 1) + INTERNET + name + b"\0" * ((4 - len(name) % 4) % 4)
	return command(12, True, buffer)


status, state = connect("internet")
print("connect=%d %d" % (status, struct.unpack_from("<I", state, 4)[0]))
status, ip = command(15, False, struct.pack("<I", 0) + b"\0" * 56)
available, = struct.unpack_from("<I", ip, 4)
address_at, = struct.unpack_from("<I", ip, 16)
prefix, = struct.unpack_from("<I", ip, address_at)
address = ".".join(str(b) for b in ip[address_at + 4:address_at + 8])
gateway_at, = struct.unpack_from("<I", ip, 28)
gateway = ".".join(str(b) for b in ip[gateway_at:gateway_at + 4])
mtu, = struct.unpack_from("<I", ip, 52)
print("ip=%d %x %s/%d via %s mtu %d" % (status, available, address, prefix, gateway, mtu))
status, state = connect("refused")
print("refused=%d %d cause %d" % (status, struct.unpack_from("<I", state, 4)[0], struct.unpack_from("<I", state, 32)[0]))
