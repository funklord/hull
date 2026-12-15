# genesis_mcd.py -- a Mega CD BIOS and discs of the tests' own, every byte
# known, for genesis_test.sh and genesis_machine_test.sh. Sega's BIOS is
# the user's to dump and no test may need it: a BIOS is only the main
# 68000's program at address 0 while a disc is in, so this one is a few
# instructions, assembled here by hand.
#
#   python3 genesis_mcd.py DIR
#
# writes DIR/bios/bios_CD_U.bin, the BIOS, 128K:
#   $200 move.w #$8004,$C00004 / #$8144 / #$8F02 / #$8700
#                               full colour, display, increment, backdrop
#   $220 move.b #$02,$A12001    the sub 68000's bus asked for
#   $228 move.w #$CAFE,$020000  PRG-RAM written through the main CPU's window
#   $230 move.l #$C0000000,$C00004
#   $23A move.w #$00E0,$C00000  the backdrop green
#   $242 bra.s $242
# DIR/disc.iso, a cooked data track of 150 sectors (the BIOS's two
# seconds) whose header is a Mega CD's, "HULL TEST DISC", region U; and
# DIR/tracks.cue, the same data track as DIR/data.iso and an audio track
# of two seconds' silence, DIR/audio.bin, as a dump's cue sheet lays them
# out. Not disc.cue: Genesis Plus GX mounts an image's same-named cue
# sheet in its place. DIR/disc.chd holds the same two tracks as a CHD,
# version 5 and uncompressed, as MAME's chdman lays one out: its header,
# a map of 32-bit hunk numbers, a CHT2 metadata entry for each track, and
# the hunks, eight 2448-byte frames each, each track padded to four
# frames.
import struct, sys

d = sys.argv[1]
bios = bytearray(0x20000)
struct.pack_into(">II", bios, 0, 0x00FFFE00, 0x200)
for v in range(2, 64):
	struct.pack_into(">I", bios, 4 * v, 0x300)
bios[0x100:0x110] = b"SEGA MEGA DRIVE "
bios[0x120:0x130] = b"HULL TEST BIOS  "
code = bytes.fromhex(
	"33FC800400C00004" "33FC814400C00004" "33FC8F0200C00004" "33FC870000C00004"
	"13FC000200A12001"
	"33FCCAFE00020000"
	"23FCC000000000C00004" "33FC00E000C00000"
	"60FE")
bios[0x200:0x200 + len(code)] = code
bios[0x300:0x302] = bytes.fromhex("4E73")
open(d + "/bios/bios_CD_U.bin", "wb").write(bios)

disc = bytearray(150 * 2048)
disc[0:16] = b"SEGADISCSYSTEM  "
disc[0x10:0x20] = b"HULL-TEST-DISC  "
disc[0x100:0x110] = b"SEGA MEGA DRIVE "
disc[0x120:0x150] = b"HULL TEST DISC".ljust(48)
disc[0x150:0x180] = b"HULL TEST DISC".ljust(48)
disc[0x1F0:0x200] = b"U".ljust(16)
open(d + "/disc.iso", "wb").write(disc)
open(d + "/data.iso", "wb").write(disc)
open(d + "/audio.bin", "wb").write(bytes(2352 * 150))
open(d + "/tracks.cue", "w").write(
	'FILE "data.iso" BINARY\n  TRACK 01 MODE1/2048\n    INDEX 01 00:00:00\n'
	'FILE "audio.bin" BINARY\n  TRACK 02 AUDIO\n    INDEX 01 00:00:00\n')

FRAME = 2448
PAD = 4
tracks = [("MODE1", 150, disc), ("AUDIO", 150, bytes(2352 * 150))]
frames = []
for kind, count, data in tracks:
	size = 2048 if kind == "MODE1" else 2352
	for i in range(count):
		frames.append(data[i * size:(i + 1) * size].ljust(FRAME, b"\0"))
	while len(frames) % PAD:
		frames.append(bytes(FRAME))
hunkbytes = FRAME * 8
while len(frames) % 8:
	frames.append(bytes(FRAME))
hunks = len(frames) // 8
meta = []
for n, (kind, count, _) in enumerate(tracks, 1):
	text = ("TRACK:%d TYPE:%s SUBTYPE:NONE FRAMES:%d PREGAP:0 PGTYPE:%s PGSUB:NONE POSTGAP:0"
	        % (n, kind, count, kind)).encode() + b"\0"
	meta.append(text)
mapoffset = 124
metaoffset = mapoffset + 4 * hunks
entries = bytearray()
at = metaoffset
for i, text in enumerate(meta):
	following = at + 16 + len(text) if i + 1 < len(meta) else 0
	entries += b"CHT2" + bytes([1]) + len(text).to_bytes(3, "big") + following.to_bytes(8, "big") + text
	at = following
first = (metaoffset + len(entries) + hunkbytes - 1) // hunkbytes
chd = bytearray(b"MComprHD")
chd += struct.pack(">II", 124, 5) + bytes(16)
chd += struct.pack(">QQQII", len(frames) * FRAME, mapoffset, metaoffset, hunkbytes, FRAME)
chd += bytes(60)
for i in range(hunks):
	chd += struct.pack(">I", first + i)
chd += entries
chd = chd.ljust(first * hunkbytes, b"\0") + b"".join(frames)
open(d + "/disc.chd", "wb").write(chd)
