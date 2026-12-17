"""mp_sleep.py -- MicroPython on an ESP32 board under hull, asleep and woken
(test/board_test.sh): over `hull exec -t ID -- console`, light sleep for two
seconds, deep sleep for three with the RTC's memory kept, then deep sleep
that a pin ends, driven by `hull exec ID -- pin`. One line for each, what
was asked and what came. Usage: mp_sleep.py HULL ID [timer], the last for a
chip whose MicroPython arms no pin, a C3's. Bounded: every wait
ends, and the console is closed at the end."""
import os
import pty
import re
import select
import subprocess
import sys
import time

hull, machine = sys.argv[1], sys.argv[2]
primary, secondary = pty.openpty()
child = subprocess.Popen([hull, "exec", "-t", machine, "--", "console"],
                         stdin=secondary, stdout=secondary, stderr=secondary)
os.close(secondary)
said = b""


def until(mark, seconds):
	"""Whether `mark`, a pattern, comes within `seconds`, and what came."""
	global said
	start = len(said)
	end = time.monotonic() + seconds
	while time.monotonic() < end and not re.search(mark, said[start:]):
		ready, _, _ = select.select([primary], [], [], 0.2)
		if ready:
			try:
				said += os.read(primary, 4096)
			except OSError:
				break
	found = re.search(mark, said[start:])
	return found.group(0).decode(errors="replace") if found else ""


def ask(text, mark, seconds):
	for byte in (text + "\r").encode():
		os.write(primary, bytes([byte]))
		time.sleep(0.005)
	return until(mark, seconds)


def again():
	"""Booted from deep sleep, and at its prompt."""
	until(rb"MicroPython v", 40)
	until(rb">>> ", 10)
	ask("import machine, time, esp32; from machine import Pin, RTC", rb">>> ", 10)


def pin(number, level):
	subprocess.run([hull, "exec", machine, "--", "pin", str(number), level], check=True, timeout=20)


time.sleep(1)
ask("", rb">>> ", 10)
ask("import machine, time, esp32; from machine import Pin, RTC", rb">>> ", 10)
ask("t = time.ticks_ms(); machine.lightsleep(2000); t = time.ticks_diff(time.ticks_ms(), t)", rb">>> ", 20)
print("light", ask("print('is', 2000 <= t < 2600, machine.wake_reason() == machine.TIMER_WAKE)",
                   rb"is (True|False) (True|False)", 10))
ask("RTC().memory(b'kept')", rb">>> ", 10)
began = time.monotonic()
reset = ask("machine.deepsleep(3000)", rb"DEEPSLEEP_RESET|DSLEEP", 30)
took = time.monotonic() - began
again()
print("deep", reset, 2.9 < took < 15,
      ask("print('is', machine.reset_cause() == machine.DEEPSLEEP_RESET, machine.wake_reason() == machine.TIMER_WAKE, "
          "RTC().memory())", rb"is (True|False) (True|False) b'\w*'", 10))
if len(sys.argv) < 4:
	pin(33, "1")
	ask("esp32.wake_on_ext0(Pin(33, Pin.IN), esp32.WAKEUP_ALL_LOW)", rb">>> ", 10)
	print("pin held", repr(ask("machine.deepsleep()", rb"DEEPSLEEP_RESET|DSLEEP", 4)))
	pin(33, "0")
	reset = until(rb"DEEPSLEEP_RESET|DSLEEP", 10)
	again()
	print("pin", reset, ask("print('is', machine.wake_reason() == machine.PIN_WAKE, Pin(33).value())",
	                        rb"is (True|False) \d", 10))
child.terminate()
try:
	child.wait(5)
except subprocess.TimeoutExpired:
	child.kill()
sys.stdout.flush()
sys.stderr.write("\n" + said.decode(errors="replace").replace("\r", ""))
