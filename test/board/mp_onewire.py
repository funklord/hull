"""mp_onewire.py -- three thermometers on one 1-Wire line of an ESP32's, C3's,
C6's, S3's or ESP8266's under hull, MicroPython its firmware
(test/board_test.sh) and its own onewire and ds18x20 what finds and reads them.
Usage: mp_onewire.py HULL ID OUTPUT PIN, OUTPUT the run's. The machine has on
PIN a ds18b20, a ds18s20 called boiler and a ds1822 numbered 22-0123456789ab.
Every wait ends."""
import re
import subprocess
import sys
import time

hull, machine, output, pin = sys.argv[1:5]
console = subprocess.Popen([hull, "exec", machine, "--", "console"], stdin=subprocess.PIPE,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
asked = 0


def do(lines, seconds=20):
	"""The lines run, and what they gave `r`, told from the echo by a number."""
	global asked
	asked += 1
	for line in [b"\x05"] + [line.encode() + b"\r" for line in lines] + \
	            [b"print('w%%d' %% %d, r)\r" % asked, b"\x04"]:
		console.stdin.write(line)
		console.stdin.flush()
		time.sleep(0.3)
	end = time.monotonic() + seconds
	while time.monotonic() < end:
		found = re.search(rb"\nw%d ([^\r\n]*)\r?\n" % asked, open(output, "rb").read())
		if found:
			return found.group(1).decode()
		time.sleep(0.1)
	return "nothing"


def part(*words):
	return subprocess.run([hull, "exec", machine, "--", "onewire", *words], capture_output=True, text=True,
	                      timeout=60).stdout.strip()


def check(what, got, wanted):
	print(what, "right" if got == wanted else f"{got!r}, and {wanted!r} was wanted")


check("listed", part().split("\n")[1:], [f"boiler ds18s20 {pin} 10-48554c4c0002", f"ds1822 ds1822 {pin} 22-0123456789ab"])
do(["import onewire, ds18x20, time", "from machine import Pin", f"d = ds18x20.DS18X20(onewire.OneWire(Pin({pin})))",
    "s = lambda: sorted(d.scan())", "t = lambda: [d.read_temp(x) for x in s()]", "r = 0"])
check("found", do(["r = [bytes(x).hex()[:14] for x in s()]"]),
      "['1002004c4c5548', '22ab8967452301', '2801004c4c5548']")
check("before", do(["r = t()"]), "[85.0, 85.0, 85.0]")
part("boiler", "temperature", "61.3125")
part("ds1822", "temperature", "-10.125")
part("ds18b20", "temperature", "21.57")
check("measured", do(["d.convert_temp(); time.sleep_ms(760); r = t()"]), "[61.3125, -10.125, 21.5625]")
# Nine bits, in an eighth of the time; the ds18s20 has the one.
said = do(["d.ow.reset(); d.ow.writebyte(0xcc); d.ow.write(b'\\x4e\\0\\0\\x1f')", "x = [x for x in s() if x[0] == 0x28][0]",
           "d.ow.reset(); d.ow.select_rom(x); d.ow.writebyte(0x44); a = time.ticks_us()", "while not d.ow.readbit(): pass", "",
           "r = time.ticks_diff(time.ticks_us(), a) // 1000, d.read_temp(x)"])
took = re.fullmatch(r"\((\d+), 21\.5\)", said)
check("coarse", said if not took or not 92 <= int(took.group(1)) <= 97 else "94 ms", "94 ms")
part("ds18b20", "off")
check("unplugged", do(["r = len(s())"]), "2")
part("ds18b20", "on")
check("plugged", do(["r = t()[2]"]), "85.0")
console.terminate()
console.wait()
