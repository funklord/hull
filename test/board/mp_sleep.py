"""mp_sleep.py -- MicroPython on an ESP32 board under hull, asleep and woken
(test/board_test.sh): over `hull exec -t ID -- console`, light sleep for two
seconds, deep sleep for three with the RTC's memory kept, then deep sleep
that a pin ends, driven by `hull exec ID -- pin`. One line for each, what
was asked and what came. Usage: mp_sleep.py HULL ID [timer|ext1]: which
pins wake it, EXT0's where not said, EXT1's on a C6, and none on a C3, whose
MicroPython arms none. Bounded: every wait
ends, and the console is closed at the end."""
import os
import pty
import re
import select
import subprocess
import sys
import time

hull, machine = sys.argv[1], sys.argv[2]
how = sys.argv[3] if len(sys.argv) > 3 else "ext0"
asleep_reset = rb"DEEPSLEEP_RESET|DSLEEP|SLEEP_WAKEUP"
primary, secondary = pty.openpty()
child = subprocess.Popen([hull, "exec", "-t", machine, "--", "console"],
                         stdin=secondary, stdout=secondary, stderr=secondary)
os.close(secondary)
said = b""


def came(mark, start):
	"""What `mark` matches of what came since `start`, but for a word at the
	very end, which may not be all of it: 0x2 was 0x2414 half read."""
	found = re.search(mark, said[start:])
	return None if found and start + found.end() == len(said) and said[-1:].isalnum() else found


def until(mark, seconds):
	"""Whether `mark`, a pattern, comes within `seconds`, and what came."""
	global said
	start = len(said)
	end = time.monotonic() + seconds
	while time.monotonic() < end and not came(mark, start):
		ready, _, _ = select.select([primary], [], [], 0.2)
		if ready:
			try:
				said += os.read(primary, 4096)
			except OSError:
				break
	found = came(mark, start)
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
print("light", ask("print('is', 1990 <= t < 2600, machine.wake_reason() == machine.TIMER_WAKE)",
                   rb"is (True|False) (True|False)", 10))
ask("RTC().memory(b'kept')", rb">>> ", 10)
began = time.monotonic()
reset = ask("machine.deepsleep(3000)", asleep_reset, 30)
took = time.monotonic() - began
again()
print("deep", reset, 2.9 < took < 15,
      ask("print('is', machine.reset_cause() == machine.DEEPSLEEP_RESET, machine.wake_reason() == machine.TIMER_WAKE, "
          "RTC().memory())", rb"is (True|False) (True|False) b'\w*'", 10))
if how != "timer":
	number = 33 if how == "ext0" else 4
	pins, reason = (f"Pin({number}, Pin.IN)", "PIN_WAKE") if how == "ext0" else (f"[Pin({number}, Pin.IN)]", "EXT1_WAKE")
	pin(number, "1")
	ask(f"esp32.wake_on_{how}({pins}, esp32.WAKEUP_ALL_LOW)", rb">>> ", 10)
	print("pin held", repr(ask("machine.deepsleep()", asleep_reset, 4)))
	pin(number, "0")
	reset = until(asleep_reset, 40)
	again()
	print("pin", reset, ask(f"print('is', machine.wake_reason() == machine.{reason}, Pin({number}).value())",
	                        rb"is (True|False) \d", 10))
child.terminate()
try:
	child.wait(5)
except subprocess.TimeoutExpired:
	child.kill()
sys.stdout.flush()
sys.stderr.write("\n" + said.decode(errors="replace").replace("\r", ""))
