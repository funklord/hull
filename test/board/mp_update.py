"""mp_update.py -- an ESP32's MicroPython flash that updates itself at each
boot, for `hull cuts` (test/board_test.sh): IMAGE copied to OUT, and in its
file system a `version` reading old and a main.py that prints `booted` and
the version it finds, and where that is old writes the new one beside it and
renames it over the old -- an update that leaves one or the other whole,
which is what littlefs promises -- then writes a file `done`, so a cut
after the rename boots the new. With `fleet` after OUT, for `hull fleet`,
main.py instead turns the chip's brown-out reset off, as a battery unit's
firmware might, and prints `up`: a dip then runs the flash away unseen. Written by the bare emulator QEMU, typed
into MicroPython's prompt a line at a time. Usage: mp_update.py QEMU IMAGE
OUT [fleet]. Every wait ends."""
import os
import shutil
import socket
import subprocess
import sys
import time

qemu, image, out = sys.argv[1:4]
fleet = sys.argv[4:5] == ["fleet"]
main = """import os
try:
    v = open('version').read()[:3]
except OSError:
    v = 'gone'
print('booted', v)
if v == 'old':
    f = open('version.new', 'w')
    f.write('new' + 'n' * 6000)
    f.close()
    os.rename('version.new', 'version')
    f = open('done', 'w')
    f.write('updated')
    f.close()
    print('updated')
"""
if fleet:
	main = """import machine
machine.mem32[0x3ff480d4] = 0
print('up')
"""
shutil.copyfile(image, out)
listening = socket.socket()
listening.bind(("127.0.0.1", 0))
port = listening.getsockname()[1]
listening.close()
roms = os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(qemu))), "qemu", "share", "qemu")
emulator = subprocess.Popen([qemu, "-nodefaults", "-no-user-config", "-machine", "esp32", "-display", "none",
                             "-icount", "shift=3", "-serial", "tcp:127.0.0.1:%d,server=on,wait=off" % port,
                             "-drive", "file=%s,if=mtd,format=raw" % out, "-L", roms],
                            stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
try:
	time.sleep(0.5)
	line = socket.create_connection(("127.0.0.1", port), timeout=10)
	line.settimeout(0.2)
	said = b""

	def wait(token, seconds):
		global said
		end = time.monotonic() + seconds
		while time.monotonic() < end and token not in said:
			try:
				said += line.recv(4096)
			except socket.timeout:
				pass
		return token in said

	# MicroPython boots under -icount in virtual time: at host load 150 its
	# prompt took 78 s, and 195 on hull-esp-qemu 0.90-067 (2026-12-24).
	if not wait(b">>> ", 300):
		sys.exit("mp_update: no prompt")
	# Each file closed: littlefs keeps what a file held at its close.
	for typed in (b"f = open('version', 'w'); f.write('old' + 'o' * 6000); f.close()",
	              b"f = open('main.py', 'w'); f.write(" + repr(main).encode() + b"); f.close()",
	              b"import os; print('sizes', [os.stat(n)[6] for n in ('main.py', 'version')])"):
		said = b""
		# A piece at a time, each once the last is echoed: MicroPython holds
		# 260 characters it has not read, and drops the rest, as on a board.
		for at in range(0, len(typed), 64):
			line.sendall(typed[at:at + 64])
			if not wait(typed[:at + 64], 180):
				sys.exit("mp_update: not echoed: " + typed[at:at + 40].decode())
		line.sendall(b"\r\n")
		# As the prompt above: 60 s were too few at load 145 (2026-12-30).
		if not wait(b"\r\n>>> ", 180):
			sys.exit("mp_update: no answer to " + typed.decode()[:40])
	if b"sizes [" not in said or b", 6003]" not in said:
		sys.exit("mp_update: the files are not there: " + said.decode(errors="replace")[-200:])
finally:
	emulator.kill()
	emulator.wait()
