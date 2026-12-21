"""mp_cache.py -- the flash cache of a C3, C6 or S3 under MicroPython, under
hull (test/board_test.sh). Usage: mp_cache.py HULL ID OUTPUT CHIP, OUTPUT the
run's, which the console's answers are read from. A page of the cache's window
is mapped to the filesystem's first sector, and what the window reads is
printed as the sector is written: `cache 0x11111111 0x11111111 0x22222222
0x33333333` where a write shows only once its lines are invalidated, by their
address and then all of them. Then a sector is erased with the cache left on,
from under the interpreter, which runs from that flash: `erase reset` where
the board stops there until its watchdog starts it again, `erase ran on` where
it does not. Every wait ends."""
import re
import subprocess
import sys
import time

hull, machine, output, chip = sys.argv[1:5]
# The cache's registers, the window's page, where an invalidation's address,
# size and beginning are said and its end read, and SPI1.
C3 = ("0x600C4000", 0x3C000000, 120, "0x2C", "0x30", "0x28", 2, "0x60002000")
parts = {
	"c3": C3,
	"s3": (C3[0], C3[1], 500, *C3[3:6], 8, C3[7]),
	"c6": ("0x600C8000", 0x42000000, 250, "0xA0", "0xA4", "0x98", 16, "0x60003000"),
}[chip]
registers, base, page, at, size, begin, done, spi = parts
window = base + page * 65536
if chip == "c6":
	maps = ["m[0x60002380]=%d" % page, "m[0x6000237C]=a>>16|512"]
else:
	maps = ["m[0x600C5000+4*%d]=a>>16" % page]


def heard():
	return open(output, "rb").read().replace(b"\r", b"")


def whole(found, text):
	"""`found`, but for a word at the very end of `text`, which may go on."""
	return None if found and found.end() == len(text) and text[-1:].isalnum() else found


def ask(line, pattern, seconds=20):
	"""What the board says matching `pattern` after `line`, or nothing."""
	start = len(heard())
	console.stdin.write(line.encode() + b"\r")
	console.stdin.flush()
	end = time.monotonic() + seconds
	while time.monotonic() < end:
		time.sleep(0.1)
		text = heard()[start:]
		found = whole(re.search(pattern, text, re.M), text)
		if found:
			return found.group(0).decode(errors="replace")
	return "nothing"


console = subprocess.Popen([hull, "exec", machine, "--", "console"], stdin=subprocess.PIPE,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
time.sleep(1)
invalidate = "m[X+%s]=%%s;m[X+%s]=%%s;m[X+%s]=1;print('= off',m[X+%s]&%d)" % (at, size, begin, begin, done)
some = invalidate % (window, 4096)
every = invalidate % (0, 0)
for line in ["import esp32;from machine import mem32 as m;X=%s" % registers,
             "p=esp32.Partition.find(1,label='vfs')[0];a=p.info()[2]",
             "r=lambda:print('= '+hex(m[%d]))" % window]:
	ask(line, rb"^>>> $", 5)
# The slow oscillator: its counter's rate and what calibrating it says, in Hz;
# a C6's counter is elsewhere, and its calibration is printed for both.
C, G = ("0", "0x6000A000") if chip == "c6" else ("0x60008000", "0x6001F000")
G = "0x60008000" if chip == "c6" else G
for line in ["import time;C=%s;G=%s" % (C, G),
             "def t():",
             " m[C+12]=1<<31;return m[C+16]",
             ""]:
	ask(line, rb"^(>>>|\.\.\.) $", 5)
ask("m[G+0x68]=0;m[G+0x68]=1<<31|1024<<16;time.sleep_ms(20)", rb"^>>> $", 5)
measured = ask("print('= '+str(round(40000000*1024/(m[G+0x6c]>>7),-2)))", rb"^= \d+")[2:]
counts = measured
if chip != "c6":
	ask("i=t();j=time.ticks_us();time.sleep_ms(400);k=t();l=time.ticks_us()", rb"^>>> $", 5)
	counts = ask("print('= '+str(round((k-i)*1000000/(l-j),-2)))", rb"^= \d+")[2:]
print("slow", counts, measured, flush=True)
# A timer of the second group's, by 80, as the CPU's clock and the bus's with it
# go from the PLL to the crystal, whole and halved.
if chip != "c6":
	for line in ["import machine;D=0x60020000;m[D]=1<<31|1<<30|80<<13",
	             "def u():",
	             " m[D+12]=1<<31;return m[D+4]",
	             "",
	             "def f(h):",
	             " machine.freq(h);i=u();j=time.ticks_us();time.sleep_ms(200)",
	             " k=u();l=time.ticks_us();return str(round((k-i)/(l-j),2))",
	             ""]:
		ask(line, rb"^(>>>|\.\.\.) $", 5)
	print("bus", ask("print('= '+f(80000000)+' '+f(40000000)+' '+f(20000000))", rb"^= .+\n").strip()[2:], flush=True)
	ask("machine.freq(160000000)", rb"^>>> $", 5)
seen = []


def write(byte):
	ask("p.writeblocks(0,b'\\x%s'*4096);print('= put')" % byte, rb"^= put$")


def read():
	seen.append(ask("r()", rb"^= 0x[0-9a-f]+$").replace("= ", ""))


write("11")
for line in maps:
	ask(line, rb"^>>> $", 5)
ask(some, rb"^= off \d+$")
read()
write("22")
read()
ask(some, rb"^= off \d+$")
read()
write("33")
ask(every, rb"^= off \d+$")
read()
print("cache", *seen, flush=True)
# Write enable, then a sector's erase, of the filesystem's second.
ask("m[%s]=1<<30;m[%s+4]=a+4096" % (spi, spi), rb"^>>> $", 5)
ends = ask("m[%s]=1<<24;print('= on')" % spi, rb"^= on$|^rst:0x\w+", 30)
print("erase", "ran on" if ends == "= on" else "reset" if ends.startswith("rst:") else ends)
console.terminate()
try:
	console.wait(5)
except subprocess.TimeoutExpired:
	console.kill()
