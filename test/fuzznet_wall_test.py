#!/usr/bin/env python3
"""A core reached over fuzznet between two hosts, each behind a firewall.

usage: fuzznet_wall_test.py HULL HULL_FUZZNET PROBE

What test/fuzznet_test.py cannot show, both its hosts being this one. NEAR
and FAR are chroot machines here with a network of their own each, on a
segment hull switches, 5 ms each way. Each has an nftables firewall that
drops what is not asked for or answered, as the hosts of the 2026-12-20 trial
have, and hull-fuzznet's own node on port 6280, and runs machines of its own
inside it. Two estates at once: the one firewall opened is the inviting
host's, which is enough for either to use the other's hull, or the joining
one's, which is not. Nothing of this host's firewall or network is read or
changed.

Everything is under one directory in /dev/shm, every command is under a
timeout, each host has a time_limit, and the core they are in goes with them.
Not part of `make check`; `make check-fuzznet` runs it. Wants nft here, and
is skipped, saying so, without it.
"""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

HULL, RELAY, PROBE = (str(Path(p).resolve()) for p in sys.argv[1:4])
PORT = 6280
NFT = next((p for p in ("/usr/sbin/nft", "/sbin/nft") if os.path.exists(p)), None)
lock = threading.Lock()
cases = failures = 0

HOST = """set -e
{nft} -f - <<'RULES'
table inet wall {{
	chain input {{
		type filter hook input priority 0; policy drop;
		ct state established,related accept
		iif lo accept
		{rule}
		counter comment "dropped"
	}}
}}
RULES
mkdir -p /tmp/home /tmp/run /tmp/site
chmod 700 /tmp/home /tmp/run
cp -r /mnt/tree /tmp/site/tree
exec {relay} serve --udp-port={port}
"""


def check(what, words: str) -> bool:
	global cases, failures
	with lock:
		cases += 1
		if not what:
			failures += 1
			print(f"FAIL: {words}", flush=True)
	return bool(what)


def until(what, seconds: float):
	end = time.monotonic() + seconds
	while True:
		got = what()
		if got or time.monotonic() > end:
			return got
		time.sleep(.3)


class Estate:
	"""Two hosts, NEAR's and FAR's firewalls open to fuzznet or not."""

	def __init__(self, top: Path, name: str, near: bool, far: bool):
		self.name, self.top = name, top / name
		self.env = {**os.environ, "XDG_RUNTIME_DIR": str(top / "run"), "XDG_STATE_HOME": str(top / "state"),
		            "HULL_CORE_IDLE": "1", "HULL_KEEPER": ""}
		(self.top / "mnt/tree").mkdir(parents=True)
		for d in ("proc", "dev", "sys"):
			(self.top / "mnt/tree" / d).mkdir()
		shutil.copy(PROBE, self.top / "mnt/tree/probe")
		seen = " ".join(f'(volume (host "{p}") (guest "{p}") (mode ro))'
		                for p in sorted({os.path.dirname(HULL), os.path.dirname(RELAY)}))
		hosts = []
		for host, is_open in (("near", near), ("far", far)):
			(self.top / f"mnt/{host}.sh").write_text(HOST.format(
				nft=NFT, relay=RELAY, port=PORT, rule=f"udp dport {PORT} accept" if is_open else ""))
			hosts.append(f"""({name}-{host} (source "dir:/") (backend chroot) (network none) (hostname "{name}-{host}")
  (security (readonly_root true)) (time_limit "4m") (stop_grace "2s")
  (scratch (size "256M") (paths "/tmp" "/home" "/mnt" "/dev/shm"))
  (volumes (volume (host "{self.top}/mnt") (guest "/mnt") (mode ro)) {seen})
  (env (HOME "/tmp/home") (USER "user") (XDG_RUNTIME_DIR "/tmp/run") (HULL_KEEPER "") (HULL_CORE_IDLE "1")
       (HULL_REMOTE_HULL "{HULL}") (HULL_FUZZNET "{RELAY}"))
  (segments ({name} (subnet "10.99.0.0/24")))
  (impair ({name} (out (delay 5))))
  (command "/bin/sh" "/mnt/{host}.sh"))""")
		(self.top / "hull.conf").write_text("(machines\n" + "\n".join(hosts) + ")\n")
		self.log = open(self.top / "log", "wb")
		self.hulls = subprocess.Popen([HULL, "run", "-f", self.top / "hull.conf"], env=self.env,
		                              stdin=subprocess.DEVNULL, stdout=self.log, stderr=self.log)

	def at(self, host: str, *argv, seconds=60, given: bytes = b""):
		"""A command at a host: its status and what it said."""
		r = subprocess.run([HULL, "exec", f"{self.name}-{host}", "--", *argv], env=self.env, input=given,
		                   capture_output=True, timeout=seconds)
		return r.returncode, r.stdout.decode(errors="replace") + r.stderr.decode(errors="replace")

	def meet(self, inviter: str, joiner: str) -> bool:
		"""INVITER invites, JOINER joins, each lets the other use its hull."""
		for host in ("near", "far"):
			if not check(until(lambda: self.at(host, RELAY, "permit", "none")[0] == 0, 60),
			             f"{self.name}: {host}'s node does not answer: {(self.top / 'log').read_text()[-600:]}"):
				return False
			address = self.at(host, "sh", "-c", f"getent hosts {self.name}-{host}")[1].split()[0]
			code, said = self.at(host, RELAY, "address", address, "6281")
			check(code == 0 and f"serves on UDP port {PORT}, not 6281" in said,
			      f"{self.name}: {host}'s address, a port not its node's: {code} {said}")
			# The node's own port, which nobody has to know.
			code, said = self.at(host, RELAY, "address", address)
			check(code == 0 and said == "", f"{self.name}: {host}'s address: {code} {said}")
			code, said = self.at(host, RELAY, "permit", "member")
			check(code == 0, f"{self.name}: {host}'s permit: {said}")
		code, said = self.at(inviter, RELAY, "invite")
		if not check(code == 0 and said.startswith("FZI1:"), f"{self.name}: invite: {said}"):
			return False
		code, said = self.at(joiner, RELAY, "join", said.split()[0])
		return check(code == 0, f"{self.name}: join: {said}")

	def reached(self, seconds: float, here: str, there: str):
		"""How long until a machine THERE runs says so HERE, or None."""
		began = time.monotonic()
		conf = '(machine (source "dir:./tree") (mutable overlay) (command "/probe" "exit" "7"))'
		url = f"fuzznet://{self.name}-{there}/tmp/site"

		def seven():
			self.last = self.at(here, "sh", "-c",
			                    f"cd /tmp/site && echo '{conf}' > m.conf && {HULL} -H {url} run -f m.conf")
			return self.last[0] == 7
		return time.monotonic() - began if until(seven, seconds) else None

	def link(self, *words):
		"""The wire of FAR's, as `hull segment` changes it."""
		r = subprocess.run([HULL, "segment", self.name, "impair", f"{self.name}-far", "out", *words],
		                   env=self.env, capture_output=True, timeout=20)
		check(r.returncode == 0, f"{self.name}: the wire: {r.stderr}")

	def end(self):
		self.hulls.terminate()
		try:
			self.hulls.wait(20)
		except subprocess.TimeoutExpired:
			self.hulls.kill()
			check(False, f"{self.name}: its hosts had to be killed")
		self.log.close()


def dropped(estate: Estate, host: str) -> int:
	"""The packets HOST's firewall let nobody have."""
	said = estate.at(host, NFT, "list", "chain", "inet", "wall", "input")[1]
	return int(said.split("counter packets ")[1].split()[0])


def inviter_open(estate: Estate):
	if not estate.meet("far", "near"):
		return
	for here, there in (("near", "far"), ("far", "near")):
		took = estate.reached(30, here, there)
		if check(took is not None, f"{there}'s hull from {here}, far's firewall open: {estate.last}"):
			print(f"fuzznet_wall: far's firewall open, a machine of {there}'s from {here} after {took:.1f} s",
			      flush=True)
	# The wire cut as the name is asked for, and back: not a host that is gone.
	estate.link("down")
	mended = threading.Timer(5, estate.link, ["delay=5"])
	mended.start()
	estate.reached(0, "near", "far")
	mended.join()
	check(estate.last[0] == 7, f"a wire cut for 5 s: {estate.last}")


def joiner_open(estate: Estate):
	if not estate.meet("far", "near"):
		return
	check(estate.reached(15, "near", "far") is None, "far was reached through a firewall that lets nothing in")
	check(dropped(estate, "far") > 0, "far's firewall dropped nothing, so what kept near out is not known")
	why = "`join` has had no answer yet"
	check(estate.last[0] == 69 and why in estate.last[1], f"why far is not reached: {estate.last}")
	code, said = estate.at("near", RELAY, "hosts")
	check(code == 0 and why in said, f"hosts, a join not answered: {code} {said}")
	code, said = estate.at("far", RELAY, "hosts")
	check(code == 0 and "has no other host" in said, f"hosts, none asked: {code} {said}")


def one(top: Path, name: str, near: bool, far: bool, does):
	estate = Estate(top, name, near, far)
	try:
		does(estate)
	except (subprocess.TimeoutExpired, LookupError, ValueError) as error:
		check(False, f"{name}: {type(error).__name__}: {error}")
	finally:
		estate.end()


def left(top: str) -> list:
	"""Processes with this run's directory in their environment."""
	out = []
	for pid in filter(str.isdigit, os.listdir("/proc")):
		try:
			if f"XDG_RUNTIME_DIR={top}/".encode() in Path(f"/proc/{pid}/environ").read_bytes():
				out.append((int(pid), Path(f"/proc/{pid}/cmdline").read_bytes().replace(b"\0", b" ").decode()))
		except OSError:
			continue
	return out


def main():
	if NFT is None:
		print("fuzznet_wall: skipped: it wants nft (apt install nftables)")
		return 0
	with tempfile.TemporaryDirectory(prefix="hull-wall-", dir="/dev/shm") as top:
		(Path(top) / "run").mkdir(mode=0o700)
		runs = [threading.Thread(target=one, args=(Path(top), *estate))
		        for estate in (("inviter", False, True, inviter_open), ("joiner", True, False, joiner_open))]
		for r in runs:
			r.start()
		for r in runs:
			r.join()
		# The core they were in has nothing to hold, and goes in a second.
		check(until(lambda: not left(top), 15), f"left running: {left(top)}")
	print(f"fuzznet_wall: {cases} cases, {failures} failed")
	return 1 if failures else 0


if __name__ == "__main__":
	sys.exit(main())
