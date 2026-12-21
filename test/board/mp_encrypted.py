"""mp_encrypted.py -- a C3, C6 or S3 whose flash is encrypted, under MicroPython
and hull (test/board_test.sh). Espressif's scheme is worked here by another
hand than the emulator's, Python's cryptography: AES-XTS over units of 128
bytes, their bytes reversed, the tweak the unit's address, the key in an eFuse
block of purpose 4, reversed too.

    mp_encrypted.py make CHIP FIRMWARE FLASH EFUSE BITS    a whole flash of FIRMWARE
        with a second program partition, encrypted where BITS, how many of
        SPI_BOOT_CRYPT_CNT are set, is odd, and the eFuses that say so
    mp_encrypted.py run HULL ID OUTPUT CHIP FIRMWARE    has the board, of
        which OUTPUT is what it said, write that partition, a sector at once
        and then a few bytes in lines of 16 and more, and read it back; then
        drop one line of its cache, a part of what is decrypted at a time,
        from under its own constants: `reads True True True`
    mp_encrypted.py look FLASH    what the flash then holds: `holds
        encrypted` or `holds plain` where it is what was written, else
        `holds neither`

Exits 77 where there is no cryptography. Every wait ends."""
import hashlib
import re
import struct
import subprocess
import sys
import time

KEY = bytes(range(7, 39))
SECOND = 0x300000                      # the partition's address, and the sector of it written
SECTOR = 13
SMALL = ((48, 16), (1040, 160))        # where in the sector after, and how many bytes


def crypt(data, at, decrypt=False):
	try:
		from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
	except ImportError:
		sys.exit(77)
	out = b""
	for i in range(0, len(data), 128):
		unit = Cipher(algorithms.AES(KEY), modes.XTS(struct.pack("<I", at + i) + bytes(12)))
		unit = unit.decryptor() if decrypt else unit.encryptor()
		out += unit.update(data[i:i + 128][::-1])[::-1]
	return out


def make(chip, firmware, flash_file, efuse_file, bits):
	image = open(firmware, "rb").read()
	flash = bytearray(b"\xff" * (8 << 20 if chip == "s3" else 4 << 20))
	flash[:len(image)] = image
	end = (len(image) + 4095) // 4096 * 4096
	# ESP-IDF writes no partition it runs from, so another; the filesystem goes.
	table = [bytes(flash[0x8000 + i * 32:0x8020 + i * 32]) for i in range(20)]
	table = [e for e in table if e[:2] == b"\xaa\x50" and (e[2] == 0 or e[3] in (1, 2))]
	table.append(struct.pack("<2sBBII16sI", b"\xaa\x50", 0, 0x10, SECOND, 0x10000, b"second", 0))
	table = b"".join(table)
	table += b"\xeb\xeb" + b"\xff" * 14 + hashlib.md5(table).digest()
	flash[0x8000:0x9000] = table.ljust(4096, b"\xff")
	if bits % 2:
		flash[:end] = crypt(bytes(flash[:end]), 0)
		flash[0x9000:0x10000] = b"\xff" * 0x7000
	open(flash_file, "wb").write(flash)
	efuse = bytearray(336)
	efuse[8:12] = struct.pack("<I", ((1 << bits) - 1) << 18 | 4 << 24)
	efuse[112:144] = KEY[::-1]
	open(efuse_file, "wb").write(efuse)


# The registers a cache's line is dropped by: its address, size and beginning.
DROP = {"c3": (0x600C402C, 0x600C4030, 0x600C4028), "s3": (0x600C402C, 0x600C4030, 0x600C4028),
        "c6": (0x600C80A0, 0x600C80A4, 0x600C8098)}


def run(hull, machine, output, chip, firmware):
	def heard():
		return open(output, "rb").read().replace(b"\r", b"")

	def ask(line, pattern):
		start = len(heard())
		console.stdin.write(line.encode() + b"\r")
		console.stdin.flush()
		end = time.monotonic() + 40
		while time.monotonic() < end:
			time.sleep(0.1)
			found = re.search(pattern + rb"\n", heard()[start:], re.M)
			if found:
				return found.group(1).decode()
		return "nothing: %r" % heard()[-300:]

	console = subprocess.Popen([hull, "exec", machine, "--", "console"], stdin=subprocess.PIPE,
	                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
	time.sleep(1)
	print("encrypted", ask("import esp32;P=esp32.Partition;q=P.find(P.TYPE_APP,label='second')[0];print('= is',q.info()[5])",
	                       rb"^= is (\w+)"))
	whole = ask("b=bytearray(4096);w=bytes((i*7+i//256)&255 for i in range(4096));q.writeblocks(%d,w);"
	            "q.readblocks(%d,b);print('= whole',b==w)" % (SECTOR, SECTOR), rb"^= whole (\w+)")
	small = ask("n=%d;q.ioctl(6,n);[q.writeblocks(n,bytes(range(z)),a) for a,z in %r];q.readblocks(n,b);"
	            "print('= small',all(b[a:a+z]==bytes(range(z)) for a,z in %r))" % (SECTOR + 1, SMALL, SMALL),
	            rb"^= small (\w+)")
	# The program's first segment is its constants, mapped where it says.
	constants = struct.unpack("<I", open(firmware, "rb").read()[0x10018:0x1001C])[0]
	line = (constants + 0x1000) & ~127 | 32
	address, size, begin = DROP[chip]
	# Not range() of the addresses: MicroPython's ends below 2^30.
	around = "[m[%d+a] for a in range(0,256,4)]" % (line - 32)
	dropped = ask("from machine import mem32 as m;l=%s;m[%d]=%d;m[%d]=32;m[%d]=1;print('= dropped',l==%s and len(set(l))>4)" %
	              (around, address, line, size, begin, around), rb"^= dropped (\w+)")
	print("reads", whole, small, dropped)
	console.stdin.close()
	console.terminate()
	console.wait(timeout=10)


def look(flash_file):
	at = SECOND + SECTOR * 4096
	raw = open(flash_file, "rb").read()[at:at + 8192]
	for name, data in (("plain", raw), ("encrypted", crypt(raw, at, True))):
		if data[:4096] == bytes((i * 7 + i // 256) & 255 for i in range(4096)) and \
		   all(data[4096 + a:4096 + a + z] == bytes(range(z)) for a, z in SMALL):
			print("holds", name)
			return
	print("holds neither")


if sys.argv[1] == "make":
	make(*sys.argv[2:6], int(sys.argv[6]))
elif sys.argv[1] == "run":
	run(*sys.argv[2:7])
else:
	look(sys.argv[2])
