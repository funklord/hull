# apple2_boot_disk.py -- writes the Apple II boot disk apple2_test.sh and
# apple2_machine_test.sh boot: a boot sector that prints HULL BOOT on the
# first line and puts each key it reads on the second, so no software is
# needed. Argument: the image to write, a 140 KiB DOS-order .dsk.
#
#   0800 01              one sector
#   0801 A2 00           LDX #0
#   0803 BD 20 08        LDA $0820,X     the message
#   0806 F0 06           BEQ $080E
#   0808 9D 00 04        STA $0400,X     the first line
#   080B E8              INX
#   080C D0 F5           BNE $0803
#   080E A2 00           LDX #0
#   0810 AD 00 C0        LDA $C000       a key?
#   0813 10 FB           BPL $0810
#   0815 8D 10 C0        STA $C010       taken
#   0818 9D 80 04        STA $0480,X     onto the second line
#   081B E8              INX
#   081C 4C 10 08        JMP $0810
#   0820 "HULL BOOT", high bit set, then 0
import sys

code = bytes([0x01, 0xA2, 0x00, 0xBD, 0x20, 0x08, 0xF0, 0x06, 0x9D, 0x00, 0x04, 0xE8,
              0xD0, 0xF5, 0xA2, 0x00, 0xAD, 0x00, 0xC0, 0x10, 0xFB, 0x8D, 0x10, 0xC0,
              0x9D, 0x80, 0x04, 0xE8, 0x4C, 0x10, 0x08])
message = bytes(c | 0x80 for c in b"HULL BOOT") + b"\0"
sector = code + bytes(0x20 - len(code)) + message
with open(sys.argv[1], "wb") as f:
	f.write(sector + bytes(143360 - len(sector)))
