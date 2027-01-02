"""mp_count.py -- the pulse counter of an ESP32, S3 or C6 under hull,
MicroPython 1.30 its firmware (test/board_test.sh): an encoder on pins 4 and 5
turned from outside by `hull exec ID -- pin`, three detents on and one back;
what the firmware's own pin 6 or 18 does, counted up, down by a second signal
and held, to a limit at which it starts again and a threshold, each with its
interrupt; and a PWM of 20 kHz for 250 ms of its own clock.
Usage: mp_count.py HULL ID OUTPUT, OUTPUT the run's, which the console's
answers are read from. Every wait ends."""
import re
import subprocess
import sys
import time

hull, machine, output = sys.argv[1:4]
console = subprocess.Popen([hull, "exec", machine, "--", "console"], stdin=subprocess.PIPE,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
asked = 0


def say(line):
	console.stdin.write(line.encode() + b"\r")
	console.stdin.flush()


def ask(expression):
	"""What the board makes of it, told apart from the echo by a number."""
	global asked
	asked += 1
	say(f"print('count_%d' % {asked}, {expression})")
	end = time.monotonic() + 20
	while time.monotonic() < end:
		found = re.search(rb"\ncount_%d ([^\r\n]*)\r?\n" % asked, open(output, "rb").read())
		if found:
			return found.group(1).decode()
		time.sleep(0.1)
	return "nothing"


def do(line):
	"""And waited for: what is typed at a board at work is lost past its FIFO."""
	say(line)
	ask("0")


def pin(number, level):
	subprocess.run([hull, "exec", machine, "--", "pin", str(number), str(level)], check=True, timeout=20)


time.sleep(1)
pin(4, 0)
pin(5, 0)
do("import time; from machine import Pin, PWM, Encoder; from esp32 import PCNT as P")
do("e = Encoder(0, Pin(4, Pin.IN), Pin(5, Pin.IN), phases=4)")
start = ask("e.value()")
for _ in range(3):
	for number, level in (4, 1), (5, 1), (4, 0), (5, 0):
		pin(number, level)
turned = ask("e.value()")
for number, level in (5, 1), (4, 1), (5, 0), (4, 0):
	pin(number, level)
print(f"encoder {start} {turned} {ask('e.value()')}")

do("e.deinit(); a = Pin(18, Pin.OUT, value=0); d = Pin(19, Pin.OUT, value=1)")
do("t = lambda n: [a((i + 1) & 1) for i in range(2 * n)] and None")
do("p = P(0, pin=a, rising=P.INCREMENT, mode_pin=d, mode_low=P.REVERSE); p.start(); t(7)")
up = ask("p.value()")
do("d(0); t(3)")
down = ask("p.value()")
do("p.init(mode_low=P.HOLD); t(5)")
print(f"signal {up} {down} {ask('p.value()')}")

do("p.deinit(); f = []; p = P(0, pin=a, rising=P.INCREMENT, max=20, min=-20, threshold0=12)")
do("p.irq(lambda u: f.append(u.irq().flags()), P.IRQ_MAX | P.IRQ_THRESHOLD0); p.start(); t(15); time.sleep_ms(30); t(30)")
print(f"limit {ask('(time.sleep_ms(50), p.value(), f)[1:]')}")

do("p.deinit(); w = PWM(a, freq=20000, duty_u16=32768); p = P(0, pin=a, rising=P.INCREMENT, falling=P.INCREMENT); p.start()")
counted = ask("(p.value(0), time.sleep_ms(250), p.value())[2]")
print("pwm", "right" if counted.isdigit() and 9990 <= int(counted) <= 10100 else counted)
console.terminate()
console.wait()
