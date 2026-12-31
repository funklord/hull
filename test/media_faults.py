#!/usr/bin/env python3
"""media_faults.py CASE OUT: a disk image nobody's tool would make.

table    a protective MBR whose GPT header says 4 billion entries of no size
extents  an ext filesystem with a file whose extent tree is one node a level,
         named by every entry of the one above it
space    an ext filesystem with a file whose name begins with a space
"""

import struct
import sys

BLOCK = 1024


def put(image, at, layout, *values):
	struct.pack_into("<" + layout, image, at, *values)


def table():
	image = bytearray(1 << 20)
	image[446 + 4] = 0xEE
	put(image, 446 + 8, "II", 1, 2047)
	image[510:512] = b"\x55\xAA"
	image[512:520] = b"EFI PART"
	put(image, 512 + 72, "QII", 2, 0xFFFFFFFF, 0)
	return image


def ext(name, inode):
	"""Sixty-four blocks of 1 KiB, a group of sixteen inodes: the root and,
	its twelfth, `name`, whose last 88 bytes of inode are `inode`."""
	image = bytearray(64 * BLOCK)
	put(image, 1024, "II", 16, 64)
	put(image, 1024 + 20, "II", 1, 0)
	put(image, 1024 + 32, "I", 8192)
	put(image, 1024 + 40, "I", 16)
	put(image, 1024 + 56, "H", 0xEF53)
	put(image, 1024 + 76, "I", 1)
	put(image, 1024 + 88, "H", 128)
	put(image, 2 * BLOCK + 8, "I", 5)
	root = 5 * BLOCK + 128
	put(image, root, "HHI", 0x41ED, 0, BLOCK)
	put(image, root + 40, "I", 10)
	first = 8 + (len(name) + 3) // 4 * 4
	put(image, 10 * BLOCK, "IHBB", 12, first, len(name), 1)
	image[10 * BLOCK + 8:10 * BLOCK + 8 + len(name)] = name
	put(image, 10 * BLOCK + first, "IHBB", 0, BLOCK - first, 0, 0)
	at = 5 * BLOCK + 11 * 128
	image[at:at + len(inode)] = inode
	return image


def space():
	inode = bytearray(128)
	put(inode, 0, "HHI", 0x81A4, 0, 5)
	put(inode, 40, "I", 20)
	image = ext(b" lead", inode)
	image[20 * BLOCK:20 * BLOCK + 5] = b"hello"
	return image


def extents():
	inode = bytearray(128)
	put(inode, 0, "HHI", 0x81A4, 0, 5)
	put(inode, 32, "I", 0x80000)
	put(inode, 40, "HHHHI", 0xF30A, 4, 4, 5, 0)
	for i in range(4):
		put(inode, 52 + 12 * i, "IIHH", 0, 34, 0, 0)
	image = ext(b"deep", inode)
	each = (BLOCK - 12) // 12
	for level in range(4, -1, -1):
		at = (30 + level) * BLOCK
		put(image, at, "HHHHI", 0xF30A, each, each, level, 0)
		for i in range(each):
			if level:
				put(image, at + 12 + 12 * i, "IIHH", 0, 29 + level, 0, 0)
			else:
				# Allocated and not written: a hole.
				put(image, at + 12 + 12 * i, "IHHI", 0, 32769, 0, 20)
	return image


with open(sys.argv[2], "wb") as out:
	out.write({"table": table, "extents": extents, "space": space}[sys.argv[1]]())
