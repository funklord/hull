"""uimage.py UIMAGE OUT -- the kernel in U-Boot's image, unpacked where it is
LZMA, as OpenWrt's of a router are, which qemu does not unpack."""
import lzma
import struct
import sys

image = open(sys.argv[1], "rb").read()
magic, _, _, size = struct.unpack(">4I", image[:16])
if magic != 0x27051956 or image[31] not in (0, 3):
	sys.exit("uimage: no image of U-Boot's that is plain or LZMA")
body = image[64:64 + size]
open(sys.argv[2], "wb").write(body if image[31] == 0 else
                              lzma.LZMADecompressor(lzma.FORMAT_ALONE).decompress(body))
