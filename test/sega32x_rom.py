# sega32x_rom.py -- a 32X cartridge of the tests' own, every byte known,
# for genesis_test.sh's 32X cases. No BIOS is needed: PicoDrive does the
# 32X BIOS's work itself, copying the initial data the header names and
# starting the master SH-2 at the header's address.
#
#   python3 sega32x_rom.py PATH
#
# The 68000, at $200: move.b #1,$A15101, the 32X's adapter enable, then
# move.b #3,$A15101, its SH-2s let out of reset, as a cartridge's boot
# code does it, one after the other; then bra.s to itself. The header at $3D4: the SH-2 code at ROM $400, 20
# bytes, loaded to SDRAM $06000000; the master starts there, the slave
# at its loop. The SH-2 code:
#   06000000 mov.l @(8,pc),r1      ; $06001000
#   06000002 mov.l @(12,pc),r2     ; $CAFEF00D
#   06000004 mov.l r2,@r1
#   06000006 bra 06000006
#   06000008 nop
import struct, sys

rom = bytearray(0x8000)
struct.pack_into(">II", rom, 0, 0x00FFFE00, 0x200)
for v in range(2, 64):
	struct.pack_into(">I", rom, 4 * v, 0x300)
rom[0x100:0x110] = b"SEGA 32X        "
rom[0x110:0x120] = b"(C)HULL 2026.DEC"
rom[0x120:0x150] = b"HULL 32X TEST".ljust(48)
rom[0x150:0x180] = b"HULL 32X TEST".ljust(48)
rom[0x180:0x18E] = b"GM 00000000-00"
struct.pack_into(">IIII", rom, 0x1A0, 0, 0x7FFF, 0xFF0000, 0xFFFFFF)
rom[0x1F0:0x200] = b"JUE".ljust(16)
rom[0x200:0x212] = bytes.fromhex("13FC000100A15101" "13FC000300A15101" "60FE")
rom[0x300:0x302] = bytes.fromhex("4E73")
rom[0x3C0:0x3D0] = b"MARS CHECK MODE "
struct.pack_into(">IIIIIII", rom, 0x3D4, 0x400, 0, 20, 0x06000000, 0x06000006, 0x06000000, 0x06000000)
rom[0x400:0x414] = bytes.fromhex("D102D203" "2122AFFE" "00090009" "06001000" "CAFEF00D")
open(sys.argv[1], "wb").write(rom)
