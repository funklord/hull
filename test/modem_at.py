#!/usr/bin/env python3
# modem_at.py -- AT commands on a cdc_acm tty and the bearer on cdc_ether, in
# a vm's guest (test/modem_test.sh, (modem at)): what netcfgd-modem-at sends
# -- the SIM, its ICCID, registration, attach, a context on APN "internet"
# activated and its dynamic parameters -- then usb0's carrier up, its address
# by DHCP from the module, a DNS question over the bearer, and a context on
# "refused" turned down with its cause. A line a step, `name=value`. Every
# read is bounded by a poll, so it ends.

import os
import select
import socket
import struct
import subprocess
import sys
import termios
import time

tty = sys.argv[1] if len(sys.argv) > 1 else "/dev/ttyACM0"
fd = os.open(tty, os.O_RDWR | os.O_NOCTTY)
mode = termios.tcgetattr(fd)
mode[0] = 0                                  # iflag: raw
mode[1] = 0                                  # oflag
mode[3] = 0                                  # lflag: no echo, no lines
termios.tcsetattr(fd, termios.TCSANOW, mode)


def at(command):
	"""The modem's answer to `command`, up to its final result, its lines
	joined by `|`, the command's own echo left out."""
	os.write(fd, (command + "\r").encode())
	heard = b""
	end = time.monotonic() + 5.0
	while time.monotonic() < end:
		ready, _, _ = select.select([fd], [], [], 0.5)
		if ready:
			heard += os.read(fd, 4096)
			lines = [x for x in heard.decode(errors="replace").replace("\r", "\n").split("\n") if x]
			if lines and (lines[-1] in ("OK", "ERROR") or lines[-1].startswith("+CME ERROR")):
				return "|".join(x for x in lines if x != command)
	return "nothing: %r" % heard


print("echo=%s" % at("AT"))
print("quiet=%s" % at("ATE0"))
print("cmee=%s" % at("AT+CMEE=2"))
print("pin=%s" % at("AT+CPIN?"))
print("pinr=%s" % at("AT+CPINR=\"SIM PIN\""))
print("iccid=%s" % at("AT+QCCID"))
print("cgreg=%s" % at("AT+CGREG?"))
print("cgatt=%s" % at("AT+CGATT?"))
print("define=%s" % at("AT+CGDCONT=1,\"IP\",\"internet\""))
print("defined=%s" % at("AT+CGDCONT?"))
print("activate=%s" % at("AT+CGACT=1,1"))
print("params=%s" % at("AT+CGCONTRDP=1"))
# The bearer's data: usb0's carrier up by ECM's notice, its address by DHCP
# from the module, then a DNS question to the gateway, which the module's
# network forwards to the host's resolver.
subprocess.run(["ip", "link", "set", "usb0", "up"], check=False)
time.sleep(1)
carrier = open("/sys/class/net/usb0/carrier").read().strip() if os.path.exists("/sys/class/net/usb0") else "none"
print("carrier=%s" % carrier)
# The lease's resolvers and search domain, by udhcpc's script: the module's,
# never the host's.
with open("/tmp/lease.sh", "w") as script:
	script.write('#!/bin/sh\n[ "$1" = bound ] && echo "lease_dns=$dns domain=$domain"\nexit 0\n')
os.chmod("/tmp/lease.sh", 0o755)
lease = subprocess.run(["busybox", "udhcpc", "-i", "usb0", "-n", "-q", "-t", "5", "-T", "1", "-s", "/tmp/lease.sh"],
                       capture_output=True, text=True, timeout=20)
print(([x for x in lease.stdout.split("\n") if x.startswith("lease_dns=")] or ["lease_dns=none"])[0])
offered = [x for x in (lease.stdout + lease.stderr).split("\n") if "obtained" in x]
print("dhcp=%s" % (offered[0].split("lease of ")[1].split()[0] if offered and "lease of " in offered[0] else "none"))
subprocess.run(["ip", "addr", "add", "10.64.64.2/24", "dev", "usb0"], check=False)
question = struct.pack(">HHHHHH", 0x4343, 0x0100, 1, 0, 0, 0) + b"\x09localhost\x00" + struct.pack(">HH", 1, 1)
asker = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
asker.settimeout(2.0)
answer = None
for attempt in range(5):
	try:
		asker.sendto(question, ("10.64.64.1", 53))
		answer, _ = asker.recvfrom(512)
		break
	except (socket.timeout, OSError):
		time.sleep(0.5)
		continue
print("dns=%s" % ("answered rcode %d" % (answer[3] & 15) if answer is not None and answer[:2] == b"\x43\x43" else "none"))
print("deactivate=%s" % at("AT+CGACT=0,1"))
time.sleep(1)
print("carrier_after=%s" % open("/sys/class/net/usb0/carrier").read().strip())
print("refuse=%s" % at("AT+CGDCONT=1,\"IP\",\"refused\";+CGACT=1,1"))
print("ceer=%s" % at("AT+CEER"))
# A bearer the network takes down: on APN "drop", 3 s after it came up,
# +CGEV told (AT+CGEREP=1), usb0's carrier gone, AT+CEER's cause.
print("cgerep=%s" % at("AT+CGEREP=1"))
print("drop_up=%s" % at("AT+CGDCONT=1,\"IP\",\"drop\";+CGACT=1,1"))
heard = b""
deadline = time.monotonic() + 8.0
while b"+CGEV" not in heard and time.monotonic() < deadline:
	ready, _, _ = select.select([fd], [], [], 0.5)
	if ready:
		heard += os.read(fd, 4096)
print("cgev=%s" % ([x for x in heard.decode(errors="replace").replace("\r", "\n").split("\n") if x.startswith("+CGEV")] or ["none"])[0])
time.sleep(1)
print("carrier_dropped=%s" % open("/sys/class/net/usb0/carrier").read().strip())
print("ceer_dropped=%s" % at("AT+CEER"))
