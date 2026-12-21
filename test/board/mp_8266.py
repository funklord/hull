"""mp_8266.py -- MicroPython on an ESP8266 under hull (test/board_test.sh):
over `hull exec -t ID -- console`, a file written to its flash, the ADC told
512, pin 4 pressed and let go, and a deep sleep of two seconds that its timer
ends, the RTC's memory and the file there after. One line for each. Usage:
mp_8266.py HULL ID. Bounded: every wait ends, and the console is closed."""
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


def came(mark, start):
	"""What `mark` matches of what came since `start`, but for a word at the
	very end, which may not be all of it: 0x2 was 0x2414 half read."""
	found = re.search(mark, said[start:])
	return None if found and start + found.end() == len(said) and said[-1:].isalnum() else found


def ask(text, mark, seconds):
	"""What came that `mark`, a pattern, matches, having typed `text`. A prompt
	may be the last command's, come late: what must be done prints a word."""
	global said
	start = len(said)
	for byte in (text + "\r").encode():
		os.write(primary, bytes([byte]))
		time.sleep(0.005)
	end = time.monotonic() + seconds
	while time.monotonic() < end and not came(mark, start):
		ready, _, _ = select.select([primary], [], [], 0.2)
		if ready:
			try:
				said += os.read(primary, 4096)
			except OSError:
				break
	found = came(mark, start)
	return found.group(0).decode(errors="replace").strip() if found else "nothing"


def board(*words):
	subprocess.run([hull, "exec", machine, "--", *words], check=True, timeout=20)


time.sleep(1)
ask("", rb">>> ", 10)
ask("import machine, esp; from machine import Pin, ADC, RTC; f = open('a', 'w'); f.write('kept'); f.close()", rb">>> ", 20)
print("file", ask("print('is', esp.flash_size(), open('a').read())", rb"is \d+ \w+\r", 10))
board("adc", "0", "512")
print("adc", ask("print('is', ADC(0).read())", rb"is \d+\r", 10))
board("pin", "4", "1")
ask("h = []; p = Pin(4, Pin.IN); p.irq(lambda q: h.append(1), Pin.IRQ_FALLING); print('is set')", rb"is set\r", 10)
board("pin", "4", "0")
ask("low = p.value(); print('is low')", rb"is low\r", 10)
board("pin", "4", "1")
print("pin", ask("print('is', low, p.value(), len(h))", rb"is \d \d \d+\r", 10))
ask("r = RTC(); r.memory(b'kept'); r.irq(trigger=r.ALARM0, wake=machine.DEEPSLEEP); r.alarm(r.ALARM0, 2000); print('is armed')", rb"is armed\r", 10)
ask("machine.deepsleep()", rb"MicroPython v", 60)
ask("import machine", rb">>> ", 10)
print("deep", ask("print('is', machine.reset_cause() == machine.DEEPSLEEP_RESET, machine.RTC().memory(), open('a').read())",
                  rb"is \w+ b'\w*' \w+\r", 10))
child.terminate()
try:
	child.wait(5)
except subprocess.TimeoutExpired:
	child.kill()
sys.stdout.flush()
sys.stderr.write("\n" + said.decode(errors="replace").replace("\r", ""))
