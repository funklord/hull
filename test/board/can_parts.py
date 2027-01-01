"""can_parts.py -- an Arduino's MCP2515 and an STM32L475's bxCAN on one of
hull's CAN buses (test/board_test.sh): the machines `cu` with can_avr.c and
`cl` with can_l4.c on the bus `parts`, where `hull can` is a third, and `cv`
as `cu` with half the crystal, alone on another. Prints a
line for each thing that is right, or what was met instead, and at last `can N
right of M`. Usage: can_parts.py HULL OUTPUT, the second what `hull run` of
both writes. Every wait ends."""
import re
import subprocess
import sys
import threading
import time

hull, output = sys.argv[1:3]
right = asked = 0


def check(what, met, wanted):
	global right, asked
	asked += 1
	if re.fullmatch(wanted, met, re.S):
		right += 1
		print(f"{what}: {met}")
	else:
		print(f"{what}: {met!r} where {wanted!r} was wanted")


def run(*words, given=None):
	done = subprocess.run([hull, *words], input=given, capture_output=True, text=True, timeout=60,
	                      stdin=subprocess.DEVNULL if given is None else None)
	return (done.stdout + done.stderr).strip()


heard = []
listener = subprocess.Popen([hull, "can", "parts"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True, bufsize=1)
threading.Thread(target=lambda: heard.extend(iter(listener.stdout.readline, "")), daemon=True).start()


def bus(wanted, *frames, seconds=30):
	"""What is heard once the frames are sent, in the order of their ids, when
	it is as wanted or at last: a loaded host's boards are slow to answer."""
	since = len(heard)
	for frame in frames:
		listener.stdin.write(frame + "\n")
	listener.stdin.flush()
	end = time.monotonic() + seconds
	while True:
		met = " ".join(sorted(line.split()[-1] for line in heard[since:]))
		if (wanted and re.fullmatch(wanted, met)) or time.monotonic() > end:
			return met
		time.sleep(0.2)


def answered(what, wanted, *frames):
	check(what, bus(wanted, *frames), wanted)


def lines(name):
	with open(output, encoding="utf-8", errors="replace") as f:
		return [line.split("|", 1)[1].strip() for line in f if re.match(name + r"\s*\|", line)]


def says(name, wanted, since=0, seconds=20):
	"""The first line of a machine's that is as wanted, or all since."""
	end = time.monotonic() + seconds
	while True:
		met = lines(name)[since:]
		for line in met:
			if re.fullmatch(wanted, line):
				return line
		if time.monotonic() > end:
			return " / ".join(met)
		time.sleep(0.2)


for name, chip, reset, up in (("cu", "MCP2515", "80", "00"), ("cl", "bxCAN", "0C02", "0C00")):
	check(f"the {chip} on the bus", says(name, "up .*", seconds=60), f"up {up}")
	check(f"the {chip} after its reset", says(name, "reset .*"), f"reset {reset}")
	check(f"the {chip}'s filter, in loopback", says(name, "filter .*"), "filter 1")
	check(f"the {chip}'s rate", run("exec", name, "--", "can"), "active 500000 bit/s, sending errors 0, receiving errors 0.*")

def counts(name, wanted):
	"""What hull says of the controller, once it is as wanted or at last."""
	end = time.monotonic() + 20
	while True:
		met = run("exec", name, "--", "can")
		if re.fullmatch(wanted, met) or time.monotonic() > end:
			return met
		time.sleep(0.2)


def count(what, name, wanted):
	check(what, counts(name, wanted), wanted)


count("half the crystal, half the rate", "cv", "active 250000 bit/s, .*")
answered("a standard frame, both answering", "121#DEADBEEF 122#DEADBEEF", "120#DEADBEEF")
answered("an extended one", "15A3C7E1#0102030405060708 15A3C7E2#0102030405060708", "15A3C7E0#0102030405060708")
answered("one with no data", "131# 132#", "130#")
answered("a request", "141#R4 142#R4", "140#R4")
answered("an extended request", "1ABCDEF1#R8 1ABCDEF2#R8", "1ABCDEF0#R8")

# Neither reading for half a second: two buffers and three are what they have.
bus("", "7E0#01", "201#01", "202#02", "203#03", "204#04", "205#05", seconds=2)
check("the MCP2515 holds two frames", says("cu", "deaf .*"), "deaf 2 over 80")
check("the bxCAN three", says("cl", "deaf .*"), "deaf 3 over 1B")
answered("both hear on after it", "151#AA 152#AA", "150#AA")


consoles = {name: subprocess.Popen([hull, "exec", name, "--", "console"], stdin=subprocess.PIPE,
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) for name in ("cu", "cl")}


def sends(name):
	"""The machine's own frame asked for, by a byte on its console."""
	consoles[name].stdin.write(b"s")
	consoles[name].stdin.flush()
	time.sleep(0.3)


# 8 to the sender for each error, less one for the frame that got through,
# and as it was after as many frames more; one each for who only listened.
for name, other, chip in (("cu", "cl", "MCP2515"), ("cl", "cu", "bxCAN")):
	check(f"two errors to come to the {chip}", run("exec", name, "--", "can", "errors", "2"), "")
	sends(name)
	count(f"the {chip} counted them", name, "active 500000 bit/s, sending errors 15, receiving errors 0, 0 to spoil")
	count("and who listened", other, "active 500000 bit/s, sending errors 0, receiving errors 1, 0 to spoil")
	for _ in range(15):
		sends(name)
	count(f"the {chip}'s frames took its count down", name,
	      "active 500000 bit/s, sending errors 0, receiving errors 0, 0 to spoil")

# Wires held together: off the bus by 32 errors, and back once let go.
for name, chip, flags in (("cu", "MCP2515", "flags 3[0-9A-F]"), ("cl", "bxCAN", "flags 07")):
	since = len(lines(name))
	run("exec", name, "--", "can", "short", "on")
	sends(name)
	check(f"shorted, the {chip} goes off the bus", says(name, flags, since), flags)
	count("and hull says so", name, ".*, shorted")
	run("exec", name, "--", "can", "short", "off")
	check("let go, it comes back", says(name, "flags 00", since), "flags 00")
	answered("and answers", "191#DD 192#DD( 30[12]#55)?", "190#DD")
for process in (*consoles.values(), listener):
	process.terminate()
	process.wait()
print(f"can {right} right of {asked}")
