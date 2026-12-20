#!/usr/bin/env python3
"""A core reached over fuzznet: two hosts of one person's on this one.

usage: fuzznet_test.py HULL HULL_FUZZNET PROBE FACE

NEAR and FAR have a home, a runtime directory, a fuzznet store, a node and a
core each, so a machine that ran at FAR cannot have run at NEAR. FAR's node
is at first another program's, FACE, which hull-fuzznet follows, as it does
where the user runs one; and then hull-fuzznet's own. Everything
is under $BUILD_DIR/test/fuzznet or one directory in /dev/shm, every command
is under a timeout, and every process started is ended and waited for.
Nothing of the user's own node or core is read or asked. Not part of `make
check`, as check-remote is not: `make check-fuzznet` runs it.
"""

from __future__ import annotations

import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HULL, RELAY, PROBE, FACE = (str(Path(p).resolve()) for p in sys.argv[1:5])
cases = failures = 0
started: list[subprocess.Popen] = []


def check(what, words: str) -> bool:
	global cases, failures
	cases += 1
	if not what:
		failures += 1
		print(f"FAIL: {words}", flush=True)
	return bool(what)


def framed(*bodies: bytes) -> bytes:
	return b"".join(len(b).to_bytes(4, "big") + b for b in bodies)


def until(what, seconds: float):
	end = time.monotonic() + seconds
	while True:
		got = what()
		if got or time.monotonic() > end:
			return got
		time.sleep(.2)


class Host:
	def __init__(self, top: Path, name: str):
		self.name = name
		self.top = top / name
		for d in ("home", "run", "data", "state", "tmp", "site/tree/proc", "site/tree/dev", "site/tree/sys"):
			(self.top / d).mkdir(parents=True, mode=0o700)
		self.env = {
			"HOME": f"{self.top}/home", "USER": os.environ.get("USER", "user"), "PATH": os.environ["PATH"],
			"XDG_RUNTIME_DIR": f"{self.top}/run", "XDG_DATA_HOME": f"{self.top}/data",
			"XDG_STATE_HOME": f"{self.top}/state", "XDG_CACHE_HOME": f"{self.top}/cache",
			"TMPDIR": f"{self.top}/tmp", "HULL_CORE_IDLE": "1", "HULL_REMOTE_HULL": HULL, "HULL_FUZZNET": RELAY,
		}
		shutil.copy(PROBE, self.top / "site/tree/probe")
		self.node = None

	def choose_port(self):
		with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
			s.bind(("127.0.0.1", 0))
			self.port = s.getsockname()[1]

	def start(self, *argv):
		with open(self.top / "node.log", "ab") as log:
			p = subprocess.Popen([*argv, f"--udp-port={self.port}"], env=self.env, cwd=self.top,
			                     stdin=subprocess.DEVNULL, stdout=log, stderr=log, start_new_session=True)
		started.append(p)
		return p

	def serve(self):
		self.node = self.start(RELAY, "serve")

	def ask(self, line: str) -> str:
		try:
			with socket.socket(socket.AF_UNIX) as s:
				s.settimeout(10)
				s.connect(f"{self.top}/run/fuzznet/fuzznetd.sock")
				s.sendall(line.encode() + b"\n")
				reply = b""
				while not reply.endswith(b"\n"):
					got = s.recv(4096)
					if not got:
						break
					reply += got
				return reply.decode().strip()
		except OSError as error:
			return f"({error})"

	def run(self, *argv, seconds=60, given: bytes = b""):
		r = subprocess.run([str(a) for a in argv], env=self.env, cwd=self.top / "site", input=given,
		                   capture_output=True, timeout=seconds)
		return r.returncode, r.stdout, r.stderr.decode(errors="replace")

	def relay(self, *words):
		code, out, err = self.run(RELAY, *words)
		return code, out.decode() + err


def stop_everything(hosts):
	for p in started:
		if p.poll() is None:
			p.send_signal(signal.SIGTERM)
	for p in started:
		try:
			p.wait(15)
		except subprocess.TimeoutExpired:
			os.killpg(p.pid, signal.SIGKILL)
			p.wait(10)
			check(False, f"a node had to be killed: pid {p.pid}")
	# A core with nothing to hold goes by itself, in a second here.
	tops = [str(h.top).encode() for h in hosts]
	def left():
		out = []
		for pid in filter(str.isdigit, os.listdir("/proc")):
			try:
				env = Path(f"/proc/{pid}/environ").read_bytes()
				args = Path(f"/proc/{pid}/cmdline").read_bytes()
			except OSError:
				continue
			if int(pid) != os.getpid() and args and any(b"XDG_RUNTIME_DIR=" + t + b"/run" in env for t in tops):
				out.append((int(pid), args.replace(b"\0", b" ").decode(errors="replace")))
		return out
	until(lambda: not left(), 20)
	for pid, args in left():
		check(False, f"left running: {pid} {args}")
		os.kill(pid, signal.SIGKILL)


def test(near: Host, far: Host):
	for h in (near, far):
		h.choose_port()
	near.serve()
	face = far.start(FACE, "--fuzznet-service=1", "--fuzznet-product=6")
	for h in (near, far):
		if not check(until(lambda: h.ask("get prekey").startswith("ok "), 60), f"{h.name}'s node does not answer"):
			return
		# A host that has not said where it is invites nobody.
		code, said = h.relay("invite")
		check(code == 1 and "hull-fuzznet address" in said, f"{h.name} invites with no address: {code} {said}")
		code, said = h.relay("address", "127.0.0.1", str(h.port))
		check(code == 0, f"{h.name}'s address is not set: {said}")
		check(h.relay("address", "127.0.0.1", "0")[0] == 2, "port 0 was taken")
	far.serve()
	check(until(lambda: (far.top / "data/fuzznet/procedure/hull").exists(), 20),
	      "hull-fuzznet does not follow the node that is there")
	far_key = far.ask("get prekey").split()[1][4:68]
	url = f"fuzznet://{far_key[:16]}{far.top}/site"

	# Alone, there is nobody to reach.
	code, _, err = near.run(HULL, "-H", url, "ps")
	check(code == 2 and "has no other host" in err, f"alone: {code} {err}")

	code, said = far.relay("invite")
	if not check(code == 0 and said.startswith("FZI1:"), f"invite: {code} {said}"):
		return
	code, said = near.relay("join", said.split()[0])
	check(code == 0, f"join: {code} {said}")
	if not check(until(lambda: far_key in near.relay("hosts")[1] and socket.gethostname() in near.relay("hosts")[1],
	                   90), f"near does not reach far: {near.relay('hosts')}"):
		return

	# A host that was let into the estate is not let into its hulls.
	code, said = near.relay("hosts")
	check("lets no host use its hull" in said, f"hosts, not permitted: {said}")
	code, _, err = near.run(HULL, "-H", url, "ps")
	check(code == 2 and "lets no other host use its hull" in err, f"not permitted: {code} {err}")
	code, said = far.relay("permit", "member")
	check(code == 0, f"permit: {code} {said}")
	check(until(lambda: "lets hosts use its hull" in near.relay("hosts")[1], 15), "permitted, and closed still")

	code, out, err = near.run(HULL, "-H", url, "ps")
	check(code == 0, f"ps: {code} {out} {err}")

	def conf(name, *words):
		(near.top / f"site/{name}.conf").write_text(
			'(machine (source "dir:./tree") (mutable overlay) (command %s))\n' % " ".join(f'"{w}"' for w in words))
		return f"{name}.conf"

	# The file is near's, the tree far's: near has none to run.
	shutil.rmtree(near.top / "site/tree")
	(far.top / "site/tree/where").write_text("from the far side\n")
	code, out, err = near.run(HULL, "-H", url, "run", "-f", conf("read", "/probe", "read", "/where"))
	check(code == 0 and b"from the far side" in out, f"run: {code} {out[:300]} {err}")
	code, out, err = near.run(HULL, "-H", url, "run", "-f", conf("seven", "/probe", "exit", "7"))
	check(code == 7, f"run, its status: {code} {out[:300]} {err}")
	check((far.top / "run/hull/core.sock").exists(), "no core was started at far")
	check(not (near.top / "run/hull/core.sock").exists(), "a core was started at near")
	# By its name too.
	by_name = f"fuzznet://{socket.gethostname()}{far.top}/site"
	code, _, err = near.run(HULL, "-H", by_name, "ps")
	check(code == 0, f"by name: {code} {err}")

	# Much output, of which none is lost or moved; noise and not.
	began = time.monotonic()
	code, out, err = near.run(HULL, "-H", url, "run", "-f", conf("spew", "/probe", "spew", "3000000"), seconds=120)
	here = subprocess.run([PROBE, "spew", "3000000"], capture_output=True, timeout=60).stdout
	check(code == 0 and out == here, f"3 MB: {code}, {len(out)} bytes of {len(here)} {err}")
	print(f"fuzznet: {len(out)} bytes of output in {time.monotonic() - began:.1f} s", flush=True)

	# A running machine, by exec: its input, its output and its latency.
	def running(want=True):
		_, out, _ = near.run(HULL, "-H", url, "ps")
		ids = [line.split()[0].decode() for line in out.splitlines() if line.split()[-1:] == [b"running"]]
		return (ids[0] if ids else "") if want else not ids
	idle = [HULL, "-H", url, "run", "-f", conf("idle", "/probe", "sleep", "300")]
	p = subprocess.Popen(idle, env=near.env, cwd=near.top / "site", stdin=subprocess.DEVNULL,
	                     stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
	machine = until(running, 20)
	if check(machine, "the idle machine does not run"):
		noise = os.urandom(1000000)
		began = time.monotonic()
		code, out, err = near.run(HULL, "-H", url, "exec", machine, "--", "/probe", "count", given=noise, seconds=120)
		check(code == 0 and b"1000000" in out, f"exec, 1000000 bytes in: {code} {out[:200]} {err}")
		check("no binary call" not in err, f"the calls fell back to text: {err}")
		print(f"fuzznet: 1 MB of noise in in {time.monotonic() - began:.1f} s", flush=True)
		began = time.monotonic()
		for _ in range(5):
			code, out, err = near.run(HULL, "-H", url, "exec", machine, "--", "/probe", "read", "/where")
			check(code == 0 and b"from the far side" in out, f"exec: {code} {out[:200]} {err}")
		print(f"fuzznet: a command in {(time.monotonic() - began) / 5:.2f} s", flush=True)

		# Near's node gone for a while and back: what stands goes on.
		near.node.send_signal(signal.SIGSTOP)
		time.sleep(6)
		near.node.send_signal(signal.SIGCONT)
		check(until(running, 30) == machine and p.poll() is None, "a node that paused lost the machine")
		code, _, err = near.run(HULL, "-H", url, "stop", "--timeout", "1", machine)
		check(code == 0, f"stop: {code} {err}")
	try:
		_, err = p.communicate(timeout=20)
	except subprocess.TimeoutExpired:
		p.kill()
		_, err = p.communicate()
		check(False, f"run goes on after its machine stopped: {err}")

	# A frontend killed takes its machine with it, as one over ssh does.
	p = subprocess.Popen(idle, env=near.env, cwd=near.top / "site", stdin=subprocess.DEVNULL,
	                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
	check(until(running, 20), "the second idle machine does not run")
	p.kill()
	p.wait(10)
	check(until(lambda: running(False), 20), "a killed frontend left its far machine running")

	settled = lambda: all(line.split()[-1:] == [b"exited"] for line in near.run(HULL, "-H", url, "ps")[1].splitlines()[1:])
	check(until(settled, 20), "a machine is stopping still")

	# The far host's store: a tree committed there listed, tagged and run
	# from here, and a build whose base and files are near's alone.
	store = lambda host: (host.top / "data/hull").exists()
	code, out, err = far.run(HULL, "commit", "tree", "far/where")
	check(code == 0, f"commit at far: {code} {out} {err}")
	code, out, err = near.run(HULL, "-H", url, "images")
	check(code == 0 and b"far/where" in out, f"images: {code} {out} {err}")
	code, out, err = near.run(HULL, "-H", url, "tag", "far/where", "far/too")
	check(code == 0 and b"far/too" in far.run(HULL, "images")[1], f"tag: {code} {out} {err}")
	code, out, err = near.run(HULL, "-H", url, "diff", "far/where", "far/none")
	check(code not in (0, 1) and err, f"diff of a ref that is not there: {code} {err}")
	(near.top / "site/ref.conf").write_text(
		'(machine (source "far/where") (mutable overlay) (command "/probe" "read" "/where"))\n')
	code, out, err = near.run(HULL, "-H", url, "run", "-f", "ref.conf")
	check(code == 0 and b"from the far side" in out, f"a ref: {code} {out} {err}")
	(near.top / "site/base/sub").mkdir(parents=True)
	shutil.copy(PROBE, near.top / "site/base/probe")
	(near.top / "site/base/sub/noise").write_bytes(os.urandom(400000))
	(near.top / "site/built.conf").write_text(
		'(build (base "dir:./base") (steps (step (name "copy") (copy (path (from "./said") (to "/said"))))))\n')
	(near.top / "site/said").write_text("built from near\n")
	code, out, err = near.run(HULL, "-H", url, "build", "-f", "built.conf", "near/built", seconds=120)
	check(code == 0 and b"near/built" in far.run(HULL, "images")[1], f"build: {code} {out} {err}")
	check(not store(near), "the near host has a store")
	check(not list(Path(far.env["TMPDIR"]).iterdir()), "a build left its files at far")
	(near.top / "site/ran.conf").write_text(
		'(machine (source "near/built") (mutable overlay) (command "/probe" "read" "/said"))\n')
	code, out, err = near.run(HULL, "-H", url, "run", "-f", "ran.conf")
	check(code == 0 and b"built from near" in out, f"what was built: {code} {out} {err}")
	# And nothing else of hull's, nor a shell.
	ours, theirs = socket.socketpair()
	p = subprocess.Popen([RELAY, "dial", far_key, "store"], env=near.env, stdin=theirs, stdout=theirs,
	                     stderr=subprocess.DEVNULL)
	theirs.close()
	ours.settimeout(20)
	ours.sendall(framed(b"(5:hello(2:ch1:0)(5:proto1:1))",
	                     b"(4:exec(4:argv6:doctor)(2:ch1:1)(7:machine0:)(3:tty5:false))"))
	out = b""
	try:
		while got := ours.recv(4096):
			out += got
	except OSError as error:
		out += str(error).encode()
	ours.close()
	p.wait(20)
	check(b"no command of the store's" in out, f"a command of no store: {out}")
	code, _, err = near.run(HULL, "-H", "fuzznet://me@host", "ps")
	check(code == 2 and "no user or port" in err, f"a user: {code} {err}")
	code, _, err = near.run(HULL, "-H", "fuzznet://nobody", "ps")
	check(code == 2 and "is called that" in err, f"nobody: {code} {err}")

	# Let in by name alone, and then not.
	near_key = near.ask("get prekey").split()[1][4:68]
	code, said = far.relay("permit", near_key[:16])
	check(code == 0 and f"host:{near_key}" in far.ask("get setting host remote/permit/hull").replace("%3a", ":"),
	      f"permit HOST: {code} {said} {far.ask('get setting host remote/permit/hull')}")
	check(near.run(HULL, "-H", url, "ps")[0] == 0, "the one host let in is not")
	check(far.relay("permit", "none")[0] == 0, "permit none")
	code, _, err = near.run(HULL, "-H", url, "ps")
	check(code == 2, f"let in by none: {code} {err}")
	far.relay("permit", "member")

	# The other program gone, hull-fuzznet has the node itself.
	face.send_signal(signal.SIGTERM)
	face.wait(15)
	check(until(lambda: near.run(HULL, "-H", url, "ps")[0] == 0, 90),
	      f"the node's program ended, and hull-fuzznet did not take over: {near.run(HULL, '-H', url, 'ps')}")
	code, out, err = near.run(HULL, "-H", url, "run", "-f", "read.conf")
	check(code == 0 and b"from the far side" in out, f"run, the node its own: {code} {out[:300]} {err}")

	# Far's node gone: 69, and soon.
	far.node.send_signal(signal.SIGTERM)
	far.node.wait(15)
	began = time.monotonic()
	code, _, err = near.run(HULL, "-H", url, "run", "-f", "read.conf")
	check(code == 69 and time.monotonic() - began < 25, f"far is off: {code} in {time.monotonic() - began:.0f} s {err}")


def main():
	base = Path(os.environ["BUILD_DIR"]).resolve() / "test/fuzznet"
	base.mkdir(parents=True, exist_ok=True)
	# Keys in memory only, and a socket's path short: in /dev/shm.
	with tempfile.TemporaryDirectory(prefix="hull-fuzznet-", dir="/dev/shm") as top:
		hosts = [Host(Path(top), "near"), Host(Path(top), "far")]
		try:
			test(*hosts)
		except subprocess.TimeoutExpired as error:
			check(False, f"timed out: {error}")
		finally:
			stop_everything(hosts)
			for h in hosts:
				if (h.top / "node.log").exists():
					shutil.copy(h.top / "node.log", base / f"{h.name}.log")
	print(f"fuzznet: {cases} cases, {failures} failed")
	return 1 if failures else 0


if __name__ == "__main__":
	sys.exit(main())
