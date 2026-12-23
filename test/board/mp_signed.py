"""mp_signed.py -- an ESP32's secure boot v2, in its own ROM, under MicroPython
and hull (test/board_test.sh). espsecure signs and digests, as on a chip.

    mp_signed.py make FIRMWARE DIR    in DIR two RSA-3072 keys, and the
        flashes and eFuse files of four boards of FIRMWARE, MicroPython's
        image from the bootloader's place: `good`, its bootloader signed by
        the key whose digest is in BLOCK2; `wrong`, signed by the other;
        `plain`, not signed; `off`, as wrong with ABS_DONE_1 not burned.
        Each burns the chip revision 3, which secure boot v2 needs.

Exits 77 where there is no espsecure. Every call ends: espsecure's."""
import os
import shutil
import struct
import subprocess
import sys


def espsecure(*args):
	subprocess.run(["espsecure", *args], check=True, stdout=subprocess.DEVNULL, timeout=60)


def make(firmware, out):
	if shutil.which("espsecure") is None:
		sys.exit(77)
	image = open(firmware, "rb").read()
	# The bootloader: its header, segments, checksum to 16 and SHA-256.
	count, hashed = image[1], image[23]
	end = 24
	for _ in range(count):
		end += 8 + struct.unpack("<I", image[end + 4:end + 8])[0]
	end = (end + 16) // 16 * 16 + (32 if hashed else 0)
	boot = os.path.join(out, "boot.bin")
	open(boot, "wb").write(image[:end])
	for key in ("trusted", "other"):
		espsecure("generate_signing_key", "--version", "2", "--scheme", "rsa3072", os.path.join(out, key + ".pem"))
		espsecure("sign_data", "--version", "2", "--keyfile", os.path.join(out, key + ".pem"),
		          "--output", os.path.join(out, key + ".bin"), boot)
	espsecure("digest_sbv2_public_key", "--keyfile", os.path.join(out, "trusted.pem"),
	          "--output", os.path.join(out, "digest.bin"))
	digest = open(os.path.join(out, "digest.bin"), "rb").read()
	for name, signed, burned in (("good", "trusted.bin", True), ("wrong", "other.bin", True),
	                             ("plain", "boot.bin", True), ("off", "other.bin", False)):
		loader = open(os.path.join(out, signed), "rb").read()
		# Signed, it is padded to 4 KiB and its signature's sector follows,
		# up to the partition table at 0x8000.
		assert len(loader) <= 0x7000, len(loader)
		flash = bytearray(b"\xff" * 0x1000 + image)
		flash[0x1000:0x8000] = loader.ljust(0x7000, b"\xff")
		flash += b"\xff" * ((4 << 20) - len(flash))
		open(os.path.join(out, name + ".flash"), "wb").write(flash)
		efuse = bytearray(124)
		efuse[12:16] = struct.pack("<I", 1 << 15)                   # BLK0 word 3: CHIP_VER_REV1
		efuse[20:24] = struct.pack("<I", 1 << 20)                   # word 5: CHIP_VER_REV2
		efuse[24:28] = struct.pack("<I", (1 << 5) if burned else 0)  # word 6: ABS_DONE_1
		efuse[60:92] = digest                                       # BLOCK2, as espefuse burns it
		open(os.path.join(out, name + ".efuse"), "wb").write(efuse)


if __name__ == "__main__" and len(sys.argv) == 4 and sys.argv[1] == "make":
	make(sys.argv[2], sys.argv[3])
else:
	sys.exit(__doc__)
