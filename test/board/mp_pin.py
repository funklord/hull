"""mp_pin.py -- a button on an ESP32-C3 or C6 under hull, MicroPython its
firmware (test/board_test.sh): pin 4, or PIN, pulled up, pressed and released by
`hull exec ID -- pin`, its level read each time, then two presses counted by
its interrupt. Usage: mp_pin.py HULL ID OUTPUT [PIN], OUTPUT the run's,
which the console's answers are read from. Every wait ends."""
import re
import subprocess
import sys
import time

hull, machine, output = sys.argv[1:4]
number = sys.argv[4] if len(sys.argv) > 4 else "4"
console = subprocess.Popen([hull, "exec", machine, "--", "console"], stdin=subprocess.PIPE,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
asked = 0


def ask(expression):
	"""What the board makes of it, told apart from the echo by a number."""
	global asked
	asked += 1
	console.stdin.write(f"print('p{number}_%d' % {asked}, {expression})\r".encode())
	console.stdin.flush()
	end = time.monotonic() + 15
	while time.monotonic() < end:
		found = re.search(rb"\np%s_%d ([^\r\n]*)\r?\n" % (number.encode(), asked), open(output, "rb").read())
		if found:
			return found.group(1).decode()
		time.sleep(0.1)
	return "nothing"


def pin(level):
	subprocess.run([hull, "exec", machine, "--", "pin", number, level], check=True, timeout=20)


time.sleep(1)
console.stdin.write(f"from machine import Pin; b = Pin({number}, Pin.IN, Pin.PULL_UP); hits = []\r".encode())
console.stdin.flush()
levels = [ask("b.value()")]
for level in "0", "1":
	pin(level)
	levels.append(ask("b.value()"))
ask("b.irq(lambda p: hits.append(1), Pin.IRQ_FALLING)")
for _ in range(2):
	pin("0")
	ask("0")
	pin("1")
	ask("0")
print(f"pin {' '.join(levels)}, interrupts {ask('len(hits)')}")
console.terminate()
console.wait()
