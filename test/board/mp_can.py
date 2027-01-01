"""mp_can.py -- CAN between emulated ESP32s on hull's buses, by the registers
of their own controllers (test/board_test.sh): MicroPython on an ESP32 `ca`, a
C3 `cc` and a C6 `cx`, all three on the bus `body`, the C6's second controller
alone on `trunk`, with `hull can` as one more on either. Prints a line for
each thing that is right, or what was met instead, and at last `can N right
of M`. Usage: mp_can.py HULL. Every wait ends."""
import re
import select
import subprocess
import sys
import time

hull = sys.argv[1]
BASE = {"ca": 0x3FF6B000, "cc": 0x6002B000, "cx": 0x6000B000}
CLOCK = {"ca": 80000000, "cc": 80000000, "cx": 40000000}

# A SJA1000's registers, a word each: 0 the mode, 1 commands, 2 status, 3
# interrupts, 6 and 7 the timing, 13 the error limit, 14 the errors receiving, 15
# sending, 16 to 28 the frame, of which 16 to 23 are the filter in reset mode, 29 the
# frames waiting, 31 the divider.
PROGRAM = """from machine import mem32
import time
class C:
    def __init__(s, base, clock):
        s.b = base
        s.c = clock
    def r(s, n):
        return mem32[s.b + 4 * n] & 0xffffffff
    def w(s, n, v):
        mem32[s.b + 4 * n] = v
    def on(s, kbit, mode=8):
        s.w(0, 1)
        s.w(31, 0x80)
        s.w(4, 0)
        s.w(6, s.c // (40000 * kbit) - 1)
        s.w(7, 0x2f)
        for i in range(4):
            s.w(16 + i, 0)
            s.w(20 + i, 255)
        s.w(14, 0)
        s.w(15, 0)
        s.w(0, mode | 1)
        s.w(0, mode)
    def send(s, t, cmd=1):
        a, d = t.split('#')
        rtr = d[:1] == 'R'
        v = int(a, 16)
        n = int(d[1:]) if rtr else len(d) // 2
        x = len(a) == 8
        f = [(0x80 if x else 0) | (0x40 if rtr else 0) | n]
        f += [(v >> 21) & 255, (v >> 13) & 255, (v >> 5) & 255, (v << 3) & 255] if x else [v >> 3, (v << 5) & 255]
        if not rtr:
            f += [int(d[2 * i:2 * i + 2], 16) for i in range(n)]
        for i, e in enumerate(f):
            s.w(16 + i, e)
        s.w(1, cmd)
    def sent(s, ms=300):
        e = time.ticks_add(time.ticks_ms(), ms)
        while time.ticks_diff(e, time.ticks_ms()) > 0:
            if s.r(2) & 0xc == 0xc:
                return 'sent'
        return 'waiting'
    def heard(s):
        o = []
        while s.r(29):
            if s.r(2) & 0x100:
                o.append('missed')
                s.w(1, 4)
                continue
            i = s.r(16)
            x = i & 0x80
            p = 5 if x else 3
            v = (s.r(17) << 21 | s.r(18) << 13 | s.r(19) << 5 | s.r(20) >> 3) if x else (s.r(17) << 3 | s.r(18) >> 5)
            n = i & 15
            d = 'R%d' % n if i & 0x40 else ''.join('%02X' % s.r(16 + p + k) for k in range(n))
            o.append(('%08X#' if x else '%03X#') % v + d)
            s.w(1, 4)
        return ' '.join(o)
    def st(s):
        return s.r(2) & 0xff, s.r(15), s.r(14)
"""
right = asked = 0


def check(what, got, want):
	global right, asked
	asked += 1
	good = re.fullmatch(want, got) is not None
	right += good
	print(f"{what}: right" if good else f"{what}: {got!r} where {want} was wanted", flush=True)


class Console:
	def __init__(self, machine):
		self.machine = machine
		self.seen = b""
		self.proc = subprocess.Popen([hull, "exec", machine, "--", "console"], stdin=subprocess.PIPE,
		                             stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)

	def type(self, text):
		for byte in text.encode():
			self.proc.stdin.write(bytes([byte]))
			self.proc.stdin.flush()
			time.sleep(0.008)

	def until(self, mark, seconds=60):
		end = time.monotonic() + seconds
		while time.monotonic() < end:
			found = re.search(mark, self.seen)
			if found:
				self.seen = self.seen[found.end():]
				return found
			if select.select([self.proc.stdout], [], [], 0.2)[0]:
				more = self.proc.stdout.read1(4096)
				if not more:
					return None
				self.seen += more.replace(b"\r", b"")
		return None

	def ask(self, expression):
		"""What an expression comes to, as text."""
		self.seen = b""
		self.type(f"print('is' + ' <' + str({expression}) + '>')\r")
		found = self.until(rb"\nis <([^\n]*)>\n")
		return found.group(1).decode() if found else "no answer"

	def do(self, statement):
		self.ask(f"({statement}, 1)[1]")

	def start(self):
		self.type("\r")
		self.type("\x05" + PROGRAM.replace("\n", "\r") + "\x04")
		self.until(rb">>> ", 30)
		self.type(f"c = C({BASE[self.machine]}, {CLOCK[self.machine]})\r")

	def close(self):
		self.proc.terminate()
		self.proc.wait()


def can(machine, *words):
	done = subprocess.run([hull, "exec", machine, "--", *(words or ("can",))], capture_output=True, text=True, timeout=30)
	return (done.stdout + done.stderr).strip()


def bus(name, frames, wait="2"):
	"""`hull can` sending these, and the frames it heard."""
	done = subprocess.run([hull, "can", name, "--wait", wait], input="".join(f + "\n" for f in frames),
	                      capture_output=True, text=True, timeout=60)
	return " ".join([line.split()[-1] for line in done.stdout.splitlines()] + [f"({done.returncode})"])


boards = {name: Console(name) for name in BASE}
ca, cc, cx = boards.values()
for b in boards.values():
	b.start()
check("nobody on the bus yet, a frame stays unsent", bus("body", ["100#00"], "1"), r"\(1\)")

# Alone, a controller sends for ever and is error passive, not off the bus.
ca.do("c.on(500)")
check("alone, the ESP32 sends for ever", ca.ask("(c.send('123#00'), c.sent(), c.st())[1:]"),
      r"\('waiting', \(\d+, 128, 0\)\)")
check("and hull says so", can("ca"), r"passive 500000 bit/s, sending errors 128, .*")
cc.do("c.on(500)")
check("joined, its frame is heard", cc.ask("(time.sleep_ms(300), c.heard())[1]"), "123#00")
check("and its count goes down", ca.ask("c.st()"), r"\(76, 127, 0\)")
cx.do("c.on(500)")
ca.do("c.on(500)")

# What hull can sends, all three hear whole and in order: a request for data
# that names a length keeps none of it, and nothing after it is upset.
frames = ["123#R4", "7FF#DEADBEEF", "15A3C7E1#0102030405060708", "1FFFFFFF#R8", "000#", "124#0102"]
check("hull can sends", bus("body", frames), r"\(0\)")
for b in boards.values():
	check(f"{b.machine} hears hull can", b.ask("c.heard()"), re.escape(" ".join(frames)))

# What one sends, the others hear, and it does not, unless it asked to.
look = subprocess.Popen([hull, "can", "body", "--listen"], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
time.sleep(0.5)
for b in boards.values():
	check(f"{b.machine} sends", b.ask("(c.send('0A5#55AA'), c.sent())[1]"), "sent")
	others = [o.ask("c.heard()") for o in boards.values() if o is not b]
	check(f"the others hear {b.machine}", " ".join(others + ["/", b.ask("c.heard()")]), "0A5#55AA 0A5#55AA / ")
	for o in boards.values():
		o.do("c.heard()")
	check(f"{b.machine} receives its own request", b.ask("(c.send('0A6#01', 16), c.sent(), c.heard())[1:]"),
	      r"\('sent', '0A6#01'\)")
	for o in boards.values():
		o.do("c.heard()")
look.terminate()
log = look.communicate()[0].decode().splitlines()
check("hull can --listen logs them as candump does", " ".join(" ".join(line.split()[1:]) for line in log),
      " ".join(["body 0A5#55AA body 0A6#01"] * 3))
check("each with its time", " ".join(line.split()[0] for line in log), r"(\(\d{10}\.\d{6}\) ?){6}")
for b in boards.values():
	b.do("c.heard()")

# More than 64 bytes of frames: what did not fit is counted, and said.
bus("body", [f"{n:03X}#{n:02X}" for n in range(20)], "1")
check("the C3 says which frames it missed", cc.ask("c.heard()"),
      " ".join(f"{n:03X}#{n:02X}" for n in range(16)) + " missed" * 4)
ca.do("c.on(500)")
cx.do("c.on(500)")
cc.do("c.on(500)")

# Errors on the wire: 8 for each to its sender, 1 to who listens, less one
# for the frame that came through.
check("three errors to come", can("ca", "can", "errors", "3"), "")
check("the ESP32 sends through them", ca.ask("(c.send('200#11'), c.sent(), c.st())[1:]"),
      r"\('sent', \(12, 23, 0\)\)")
check("the C3 counted them too", cc.ask("(c.heard(), c.st()[1:])"), r"\('200#11', \(0, 2\)\)")

# Its wires held together: off the bus by 32 errors, and back when its
# driver lets it and the bus has been quiet.
can("cc", "can", "short", "on")
check("shorted, the C3 goes off the bus", cc.ask("(c.send('201#22'), c.sent(), c.st()[0] & 0xc0, c.st()[1], c.r(0) & 1)[1:]"),
      r"\('waiting', 192, 127, 1\)|\('sent', 192, 127, 1\)")
check("and hull says so", can("cc"), r"bus-off 500000 bit/s, .*shorted")
can("cc", "can", "short", "off")
check("let go, it comes back", cc.ask("(c.w(0, 8), time.sleep_ms(50), c.st())[2]"), r"\(4, 0, 0\)")
check("and sends", cc.ask("(c.send('202#33'), c.sent())[1]"), "sent")
check("heard", ca.ask("c.heard()"), "202#33")

# One at half the rate: nobody's frames get through while it counts itself
# active, and no frame at the wrong rate is heard.
cx.do("(c.heard(), c.on(250))")
cc.do("c.heard()")
check("another at half the rate puts the ESP32 off the bus", ca.ask("(c.on(500), c.send('203#44'), c.sent(), c.st()[0] & 0x80)[2:]"),
      r"\('\w+', 128\)")
check("nobody heard its frame", cc.ask("c.heard()") + "/" + cx.ask("c.heard()"), "/")
cx.do("c.on(500)")
ca.do("c.on(500)")
cc.do("c.on(500)")
check("at one rate again they hear each other", ca.ask("(c.send('204#55'), c.sent())[1]") + " " + cx.ask("c.heard()"),
      "sent 204#55")

# The C6's second controller, on its own bus.
cx.type("d = C(0x6000D000, 40000000)\r")
cx.do("d.on(125)")
check("the C6's second hears its own bus", bus("trunk", ["301#77"]) + " " + cx.ask("(d.heard(), c.heard())"),
      r"\(0\) \('301#77', ''\)")
check("and says its rate", can("cx", "can2"), r"active 125000 bit/s, .*")
# Linux's own CAN joined to the bus, a virtual interface in a network
# namespace, where the kernel gives one: a frame each way.
JOINED = """import socket, struct, subprocess, sys
for c in (["add", "vcan0", "type", "vcan"], ["set", "vcan0", "up"]):
    if subprocess.run(["ip", "link", *c], capture_output=True).returncode:
        sys.exit("no vcan")
s = socket.socket(socket.AF_CAN, socket.SOCK_RAW, socket.CAN_RAW)
s.bind(("vcan0",))
s.settimeout(40)
j = subprocess.Popen([sys.argv[1], "can", "body", "--join", "vcan0"])
try:
    import time
    time.sleep(1)
    s.send(struct.pack("=IB3x8s", 0x321 | 0x40000000, 2, b""))
    i, n, d = struct.unpack("=IB3x8s", s.recv(16))
    print("%08X %d %s" % (i, n, d[:n].hex()), flush=True)
finally:
    j.terminate()
    j.wait()
"""
ca.do("c.heard()")
linux = subprocess.Popen(["unshare", "-rn", sys.executable, "-I", "-c", JOINED, hull], stdout=subprocess.PIPE,
                         stderr=subprocess.PIPE, text=True)
time.sleep(3)
if linux.poll() is not None and "no vcan" in linux.stderr.read():
	print("no virtual CAN interface here: --join not tried")
else:
	check("a board hears Linux", ca.ask("c.heard()"), "321#R2")
	ca.do("c.send('15A3C7E1#0102')")
	try:
		check("and Linux the board", linux.communicate(timeout=60)[0].strip(), "95A3C7E1 2 0102")
	except subprocess.TimeoutExpired:
		linux.kill()
		check("and Linux the board", "nothing", "a frame")
check("a word can does not have", can("ca", "can", "loud"), r".*`can errors N`.*")
for b in boards.values():
	b.close()
print(f"can {right} right of {asked}")
