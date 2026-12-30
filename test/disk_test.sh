#!/bin/sh
# disk_test.sh -- `hull disk write` (project.md section 3.13): a (disk ...)
# written to an image file, read by readers that share no code with hull --
# disk_table.py for the table, e2fsprogs' debugfs and mtools for the trees,
# SeaBIOS for the boot -- and the refusals. Its argument is build/hull. It
# writes only under $BUILD_DIR/test/disk, removed at its start and its
# end, its store there too, and each command is under `timeout`. The
# drive case, which needs a block device and so root, is device_test's,
# in a vm (`make check-disk`).

set -u

hull=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
dir=${BUILD_DIR:?}/test/disk
case $dir in
*/test/disk) ;;
*) printf 'disk: refusing to clear %s\n' "$dir"; exit 1 ;;
esac
rm -rf "$dir"
mkdir -p "$dir"
dir=$(cd "$dir" && pwd)
here=$(cd "$(dirname "$0")" && pwd)
XDG_DATA_HOME=$dir/data
export XDG_DATA_HOME
PATH=$PATH:/usr/sbin:/sbin
cases=0
failures=0

check() { # NAME STATUS WANTED OUTPUT
	cases=$((cases + 1))
	[ "$2" = "$3" ] && return
	failures=$((failures + 1))
	printf 'FAIL: %s: got %s, wanted %s\n' "$1" "$2" "$3"
	printf '%s\n' "$4" | sed 's/^/    /'
}

# Minutes, not seconds: SYSLINUX syncs every filesystem of the host.
write() { # CONF TARGET
	out=$(timeout 300 "$hull" disk write "$1" "$2" 2>&1)
	got=$?
}

table() {
	python3 -I "$here/disk_table.py" "$1"
}

# The trees: an ext one with a link and a nested file, a FAT one.
mkdir -p "$dir/tree/etc" "$dir/tree/boot/sub" "$dir/fat/EFI" "$dir/syslinux"
printf 'hello from the tree\n' > "$dir/tree/etc/motd"
printf 'deep\n' > "$dir/tree/boot/sub/file"
ln -s ../etc/motd "$dir/tree/boot/link"
printf 'efi\n' > "$dir/fat/EFI/x.txt"
mkdir -p "$dir/big"
head -c 3145728 /dev/urandom > "$dir/big/blob"
head -c 440 /dev/urandom > "$dir/code.bin"

cat > "$dir/dos.conf" <<'EOF'
(disk
  (label dos)
  (boot "code.bin")
  (partitions
    (partition (size "64M") (type fat) (volume "BOOT") (source "dir:./fat"))
    (partition (size "rest") (active true) (filesystem ext4)
               (features "^64bit" "^metadata_csum") (volume "RESCUE") (source "dir:./tree"))))
EOF

# A dos disk sized by what it holds: its table as written, the boot code
# and the flag where they were asked for.
write "$dir/dos.conf" "$dir/dos.img"
check 'a dos disk written and read back' "$got" 0 "$out"
t=$(table "$dir/dos.img")
want=$(printf 'dos 1 0e 0 2048 131072\ndos 2 83 1 133120 133120')
check 'its table, by a reader of its own' "$(printf '%s\n' "$t" | sed 1d)" "$want" "$t"
cmp -s -n 440 "$dir/dos.img" "$dir/code.bin"
check 'the boot code in its first 440 bytes' $? 0 ''
# Each tree, read by tools that are not hull's: debugfs at the offset,
# mtools at the other's.
got=$(debugfs -R 'cat /etc/motd' "$dir/dos.img?offset=$((133120 * 512))" 2> /dev/null)
check 'the ext tree read by debugfs' "$got" 'hello from the tree' ''
got=$(debugfs -R 'stat /boot/link' "$dir/dos.img?offset=$((133120 * 512))" 2> /dev/null |
	sed -n 's/.*Fast link dest: "\(.*\)"/\1/p')
check 'its link a link' "$got" '../etc/motd' ''
got=$(debugfs -R features "$dir/dos.img?offset=$((133120 * 512))" 2> /dev/null)
case $got in *64bit* | *metadata_csum*) r=on ;; *) r=off ;; esac
check 'the features turned off' "$r" off "$got"
got=$(debugfs -R stats "$dir/dos.img?offset=$((133120 * 512))" 2> /dev/null |
	sed -n 's/^Filesystem volume name: *//p')
check 'its volume name' "$got" RESCUE ''
got=$(MTOOLSRC=/dev/null mtype -i "$dir/dos.img@@1048576" ::/EFI/x.txt 2>&1)
check 'the FAT tree read by mtools' "$got" efi ''

# One description, one disk: written again, the same bytes.
write "$dir/dos.conf" "$dir/again.img"
cmp -s "$dir/dos.img" "$dir/again.img"
check 'written twice, the same bytes' $? 0 "$out"

# GPT at a size of its own: both headers and arrays, their CRCs, the
# rest to the end less the copy's room, the flag as legacy BIOS bootable.
sed 's/(label dos)/(label gpt)/; s/(boot "code.bin")/(size "300M")/' "$dir/dos.conf" > "$dir/gpt.conf"
write "$dir/gpt.conf" "$dir/gpt.img"
check 'a gpt disk written and read back' "$got" 0 "$out"
t=$(table "$dir/gpt.img")
want=$(printf 'gpt ok\ngpt 1 EBD0A0A2-B9E5-4433-87C0-68B6B72699C7 0 2048 133119 -\ngpt 2 0FC63DAF-8483-4772-8E79-3D69D8477DE4 4 133120 612351 -')
check 'its table, by a reader of its own' "$t" "$want" "$t"
got=$(stat -c %s "$dir/gpt.img")
check 'the size it was given' "$got" $((300 * 1024 * 1024)) ''

# Refused, each naming why, and nothing left behind.
refuse() { # NAME CONF-BODY WORD
	printf '%s\n' "$2" > "$dir/bad.conf"
	write "$dir/bad.conf" "$dir/bad.img"
	r=fine
	[ "$got" != 0 ] && printf '%s\n' "$out" | grep -q "$3" && [ ! -e "$dir/bad.img" ] && r=refused
	check "$1" "$r" refused "$out"
}
refuse 'rest before the last' '(disk (label dos) (partitions (partition (size "rest")) (partition (size "1M"))))' 'only the last'
refuse 'a tree with no filesystem' '(disk (label dos) (partitions (partition (size "8M") (filesystem none) (source "dir:./fat"))))' 'no filesystem'
refuse 'compression but on btrfs' '(disk (label dos) (partitions (partition (size "8M") (compress "zstd"))))' "is btrfs's"
refuse 'a level zstd has not' '(disk (label dos) (partitions (partition (size "8M") (filesystem btrfs) (compress "zstd:16"))))' 'must be zstd'
refuse 'EXTLINUX on btrfs' '(disk (label dos) (partitions (partition (size "200M") (filesystem btrfs) (loader extlinux))))' 'reads no zstd'
refuse 'a subtree that is not there' '(disk (label dos) (partitions (partition (size "8M") (source "dir:./tree") (subtree "/srv"))))' 'no directory of the tree'
refuse 'a path left out that is not there' '(disk (label dos) (partitions (partition (size "8M") (source "dir:./tree") (without "/srv"))))' 'not in the tree'
refuse 'a subtree of no source' '(disk (label dos) (partitions (partition (size "8M") (subtree "/boot"))))' 'it has none'
refuse 'features on FAT' '(disk (label dos) (partitions (partition (size "8M") (type fat) (features "^64bit"))))' "mke2fs's"
refuse 'SYSLINUX on ext' '(disk (label dos) (partitions (partition (size "8M") (loader syslinux))))' 'EXTLINUX'
refuse 'a BIOS boot partition on dos' '(disk (label dos) (partitions (partition (size "1M") (type bios))))' "GPT's"
refuse 'too small a disk' '(disk (label dos) (size "4M") (partitions (partition (size "8M"))))' 'need'
refuse 'a tree larger than its partition' '(disk (label dos) (partitions (partition (size "1M") (source "dir:./big"))))' 'could not be made'
refuse 'boot code of the wrong size' '(disk (label dos) (boot "dos.conf") (partitions (partition (size "8M"))))' '440'
refuse 'an image as a tree' '(disk (label dos) (partitions (partition (size "8M") (source "image:./x"))))' 'an image is none'
mkdir -p "$dir/case"
printf 'lower\n' > "$dir/case/x"
printf 'upper\n' > "$dir/case/X"
refuse 'names FAT folds into one' '(disk (label dos) (partitions (partition (size "8M") (type fat) (source "dir:./case"))))' 'folds'
refuse 'a feature with a comma' '(disk (label dos) (partitions (partition (size "8M") (features "a,b"))))' 'feature'

# A file that is there is written over; one that the write refuses is
# left as it was, a refusal before the write touching nothing.
printf 'keep\n' > "$dir/keep.img"
printf '(disk (label dos) (partitions (partition (size "8M") (filesystem none) (source "dir:./fat"))))\n' > "$dir/bad.conf"
write "$dir/bad.conf" "$dir/keep.img"
check 'a refused write leaves a file alone' "$(cat "$dir/keep.img")" keep "$out"

# One that fails half way, here on a tree its partition cannot hold, leaves
# the image that was there, and nothing beside it.
printf '(disk (label dos) (partitions (partition (size "1M") (source "dir:./big"))))\n' > "$dir/bad.conf"
write "$dir/bad.conf" "$dir/keep.img"
check 'a write that fails leaves the last image' "$got $(cat "$dir/keep.img")" '1 keep' "$out"
got=$(cd "$dir" && for f in keep.img?*; do [ ! -e "$f" ] || echo "$f"; done)
check 'and no part of the new one' "$got" '' ''

# A link to an image stays a link, the image it leads to being the new one.
ln -s again.img "$dir/link.img"
printf 'old\n' > "$dir/again.img"
write "$dir/dos.conf" "$dir/link.img"
check 'a link written through' "$got $(readlink "$dir/link.img") $(cmp "$dir/dos.img" "$dir/again.img" && echo same)" \
	'0 again.img same' "$out"

# An appliance whose name has a `:` in it is a file here, not a tar's on
# another host; one that cannot be made leaves the last.
if command -v qemu-img > /dev/null; then
	printf '(machine (backend pc) (hostname "app") (source "media:disk") (media (medium (type disk) (source "image:./blob.img"))))\n' > "$dir/app.conf"
	cp "$dir/dos.img" "$dir/blob.img"
	out=$(cd "$dir" && timeout 300 "$hull" export --bootable -f app.conf a:b.ova 2>&1)
	got=$?
	check 'an .ova with a colon in its name' "$got $(cd "$dir" && tar --force-local -tf a:b.ova | wc -l)" '0 2' "$out"
fi

# It boots: SeaBIOS reads the MBR's code, which chains to the active
# partition, where SYSLINUX finds its configuration in the tree.
if command -v qemu-system-x86_64 > /dev/null && command -v syslinux > /dev/null &&
   [ -r /usr/lib/syslinux/mbr/mbr.bin ]; then
	printf 'SERIAL 0 115200\nPROMPT 0\nDEFAULT none\nLABEL none\n  KERNEL /hull-disk-booted\n' \
		> "$dir/syslinux/syslinux.cfg"
	cat > "$dir/boot.conf" <<'EOF'
(disk
  (label dos)
  (boot "/usr/lib/syslinux/mbr/mbr.bin")
  (partitions
    (partition (size "rest") (type fat) (active true) (loader syslinux) (volume "HULLBOOT")
               (source "dir:./syslinux"))))
EOF
	write "$dir/boot.conf" "$dir/boot.img"
	check 'a SYSLINUX disk written and read back' "$got" 0 "$out"
	accel=tcg
	[ -r /dev/kvm ] && [ -w /dev/kvm ] && accel=kvm
	timeout 20 qemu-system-x86_64 -nodefaults -no-user-config -machine "pc,accel=$accel" -m 128 \
		-drive "file=$dir/boot.img,format=raw,snapshot=on" -serial "file:$dir/serial.log" \
		-display none > /dev/null 2>&1
	grep -aq 'Loading /hull-disk-booted' "$dir/serial.log"
	check 'it boots under SeaBIOS to its own configuration' $? 0 "$(cat -v "$dir/serial.log")"
	# The same disk imported as files, described by the import, and
	# written again at another size: it boots as it did.
	timeout 60 "$hull" media import "$dir/boot.img" "$dir/boot-files" > /dev/null 2>&1
	sed 's/(label dos)/(label dos) (size "200M")/' "$dir/boot-files/disk.conf" > "$dir/boot-files/big.conf"
	write "$dir/boot-files/big.conf" "$dir/boot-big.img"
	check 'an imported SYSLINUX disk written at 200M' "$got" 0 "$out
$(cat "$dir/boot-files/disk.conf")"
	rm -f "$dir/serial.log"
	timeout 20 qemu-system-x86_64 -nodefaults -no-user-config -machine "pc,accel=$accel" -m 128 \
		-drive "file=$dir/boot-big.img,format=raw,snapshot=on" -serial "file:$dir/serial.log" \
		-display none > /dev/null 2>&1
	grep -aq 'Loading /hull-disk-booted' "$dir/serial.log"
	check 'it boots at its new size' $? 0 "$(cat -v "$dir/serial.log")"
else
	printf 'disk: no qemu-system-x86_64, syslinux or its mbr.bin: the boot is not tried\n'
fi

# EXTLINUX on ext4, the rescue stick's layout: installed by a hull vm's
# root, the partition copied whole and grown to the rest of a 256M disk,
# and booted by SeaBIOS through the MBR's code to EXTLINUX reading its
# configuration from the tree.
if [ -r /dev/kvm ] && [ -w /dev/kvm ] && command -v extlinux > /dev/null &&
   command -v qemu-system-x86_64 > /dev/null && [ -r /usr/lib/EXTLINUX/mbr.bin ]; then
	XDG_RUNTIME_DIR=$dir/run HULL_CORE_IDLE=1
	export XDG_RUNTIME_DIR HULL_CORE_IDLE
	mkdir -p "$XDG_RUNTIME_DIR" "$dir/ext/boot/extlinux"
	chmod 700 "$XDG_RUNTIME_DIR"
	printf 'SERIAL 0 115200\nPROMPT 0\nDEFAULT none\nLABEL none\n  KERNEL /hull-ext-booted\n' \
		> "$dir/ext/boot/extlinux/extlinux.conf"
	cat > "$dir/ext.conf" <<'EOF'
(disk
  (label dos)
  (size "256M")
  (boot "/usr/lib/EXTLINUX/mbr.bin")
  (partitions
    (partition (size "rest") (active true) (filesystem ext4) (loader extlinux)
               (features "^64bit" "^metadata_csum") (volume "RESCUE") (source "dir:./ext"))))
EOF
	out=$(timeout 300 "$hull" disk write "$dir/ext.conf" "$dir/ext.img" 2>&1)
	got=$?
	check 'an EXTLINUX disk written by a vm and read back' "$got" 0 "$out"
	got=$(debugfs -R 'ls /boot/extlinux' "$dir/ext.img?offset=1048576" 2> /dev/null | tr -s ' \n' ' ')
	case $got in *ldlinux.sys*) r=installed ;; *) r=absent ;; esac
	check 'EXTLINUX in the tree' "$r" installed "$got"
	got=$(debugfs -R stats "$dir/ext.img?offset=1048576" 2> /dev/null |
		sed -n 's/^Block count: *//p')
	check 'its filesystem grown to the partition' "$got" 65280 ''
	# The file whole: Linux refuses a filesystem past its device's end,
	# which SeaBIOS and EXTLINUX do not notice.
	got=$(stat -c %s "$dir/ext.img")
	check 'the disk the size it was given' "$got" $((256 * 1024 * 1024)) ''
	rm -f "$dir/serial.log"
	timeout 20 qemu-system-x86_64 -nodefaults -no-user-config -machine pc,accel=kvm -m 128 \
		-drive "file=$dir/ext.img,format=raw,snapshot=on" -serial "file:$dir/serial.log" \
		-display none > /dev/null 2>&1
	grep -aq 'Loading /hull-ext-booted' "$dir/serial.log"
	check 'it boots under SeaBIOS to EXTLINUX and its configuration' $? 0 \
		"$(cat -v "$dir/serial.log")"
	# Behind another partition, on a GPT whose copy is at the disk's end:
	# growing it touches neither.
	cat > "$dir/behind.conf" <<'EOF'
(disk
  (label gpt)
  (size "400M")
  (partitions
    (partition (size "200M") (source "dir:./tree"))
    (partition (size "rest") (active true) (loader extlinux) (source "dir:./ext"))))
EOF
	out=$(timeout 300 "$hull" disk write "$dir/behind.conf" "$dir/behind.img" 2>&1)
	got=$?
	check 'an EXTLINUX partition behind another' "$got" 0 "$out"
	got=$(stat -c %s "$dir/behind.img" 2> /dev/null)
	check 'its disk the size it was given' "$got" $((400 * 1024 * 1024)) ''
	t=$(table "$dir/behind.img" | sed -n 1p)
	check 'both its tables whole' "$t" 'gpt ok' "$(table "$dir/behind.img" 2>&1)"
	got=$(debugfs -R 'cat /etc/motd' "$dir/behind.img?offset=1048576" 2> /dev/null)
	check 'the partition before it whole' "$got" 'hello from the tree' ''
else
	printf 'disk: no KVM, extlinux, qemu or its mbr.bin: EXTLINUX is not tried\n'
fi

# One tree over two partitions, its /boot on its own and the rest in
# btrfs, compressed, with the owners and modes its tar gives: read by
# btrfs-progs, which want a range of the user's for the owners. A tar of
# the test's own, so that no file of another owner is on disk here.
mkdir -p "$dir/whole/boot/extlinux" "$dir/whole/usr/bin" "$dir/whole/etc"
printf 'kernel\n' > "$dir/whole/boot/vmlinuz"
printf 'SERIAL 0 115200\nPROMPT 0\nDEFAULT none\nLABEL none\n  KERNEL /hull-part-booted\n' \
	> "$dir/whole/boot/extlinux/extlinux.conf"
printf 'a tool\n' > "$dir/whole/usr/bin/tool"
chmod 6755 "$dir/whole/usr/bin/tool"
ln -s ../usr/bin/tool "$dir/whole/etc/link"
awk 'BEGIN { for (i = 0; i < 200000; i++) print "the same line again" }' > "$dir/whole/etc/long"
(cd "$dir/whole" && tar --owner=0 --group=0 --numeric-owner -cf "$dir/whole.tar" boot etc &&
	tar --owner=5 --group=42 --numeric-owner -rf "$dir/whole.tar" usr)
python3 -I - "$dir/whole.tar" <<'EOF'
import io, sys, tarfile
t = tarfile.open(sys.argv[1], "a", format=tarfile.PAX_FORMAT)
i = tarfile.TarInfo("usr/bin/capable"); i.mode, i.size = 0o755, 3
i.pax_headers = {"SCHILY.xattr.security.capability":
                 bytes.fromhex("0100000200040000000000000000000000000000").decode()}
t.addfile(i, io.BytesIO(b"yo\n"))
t.close()
EOF
cat > "$dir/parts.conf" <<'EOF'
(disk
  (label dos)
  (size "700M")
  (partitions
    (partition (size "64M") (source "tar:./whole.tar") (subtree "/boot"))
    (partition (size "rest") (filesystem btrfs) (compress "zstd:3") (volume "ROOT")
               (source "tar:./whole.tar") (without "/boot" "/etc/link"))))
EOF
me=$(id -un)
if command -v mkfs.btrfs > /dev/null && mkfs.btrfs --help 2>&1 | grep -q -e --compress &&
   grep -q "^$me:" /etc/subuid && grep -q "^$me:" /etc/subgid && [ -u /usr/bin/newuidmap ]; then
	write "$dir/parts.conf" "$dir/parts.img"
	check 'a tree over ext4 and btrfs' "$got" 0 "$out"
	got=$(debugfs -R 'cat /vmlinuz' "$dir/parts.img?offset=1048576" 2> /dev/null)
	check 'its /boot at the root of the first' "$got" kernel ''
	dd if="$dir/parts.img" of="$dir/root.btrfs" bs=1M skip=65 conv=sparse status=none
	tree=$(btrfs inspect-internal dump-tree "$dir/root.btrfs" 2>&1)
	got=$(btrfs filesystem label "$dir/root.btrfs" 2>&1)
	check 'the btrfs labelled' "$got" ROOT ''
	printf '%s\n' "$tree" | grep -q 'mode 106755 links 1 uid 5 gid 42 '
	check 'a file with its owner, its group and its setuid bits' $? 0 ''
	printf '%s\n' "$tree" | grep -q 'name: security.capability'
	check 'a file with its capabilities' $? 0 ''
	printf '%s\n' "$tree" | grep -q 'compression 3 (zstd)'
	check 'a file compressed' $? 0 ''
	mkdir "$dir/out"
	btrfs restore -S "$dir/root.btrfs" "$dir/out" > /dev/null 2>&1
	got=$(cd "$dir/out" && find . | sort | tr '\n' ' ')
	check 'the rest of the tree in it, /boot a place to mount' "$got" \
		'. ./boot ./etc ./etc/long ./usr ./usr/bin ./usr/bin/capable ./usr/bin/tool ' ''
	cmp -s "$dir/out/etc/long" "$dir/whole/etc/long"
	check 'its file read back' $? 0 ''
	# A partition smaller than its tree uncompressed, where mkfs.btrfs alone
	# makes a filesystem larger than what it is given: as large as the
	# partition; and one its tree cannot fit even so, refused with both
	# sizes.
	mkdir -p "$dir/dense"
	awk 'BEGIN { for (i = 0; i < 5200000; i++) print "the same line again, and again, and again, as before" }' \
		> "$dir/dense/long"
	cat > "$dir/dense.conf" <<'EOF'
(disk
  (label dos)
  (partitions
    (partition (size "220M") (filesystem btrfs) (compress "zstd:3") (source "dir:./dense"))))
EOF
	write "$dir/dense.conf" "$dir/dense.img"
	check 'a tree in a btrfs smaller than itself' "$got" 0 "$out"
	dd if="$dir/dense.img" of="$dir/dense.btrfs" bs=1M skip=1 conv=sparse status=none
	got=$(btrfs inspect-internal dump-super "$dir/dense.btrfs" 2>&1 |
		sed -n 's/^\(dev_item.\)\{0,1\}total_bytes[^0-9]*//p' | tr '\n' ' ')
	check 'the filesystem the size of its partition' "$got" '230686720 230686720 ' ''
	btrfs check --readonly "$dir/dense.btrfs" > /dev/null 2>&1
	check 'and clean' $? 0 ''
	sed 's/220M/24M/' "$dir/dense.conf" > "$dir/bad.conf"
	write "$dir/bad.conf" "$dir/bad.img"
	case $out in *"as btrfs, compressed, and the partition has 24"*) r=said ;; *) r=unsaid ;; esac
	check 'one that does not fit refused, with its sizes' "$got $r" '1 said' "$out"
	if [ -n "${XDG_RUNTIME_DIR:-}" ] && [ "$XDG_RUNTIME_DIR" = "$dir/run" ]; then
		sed 's/(size "64M")/(size "64M") (active true) (loader extlinux)\
		               (features "^64bit" "^metadata_csum")/
		     s,(size "700M"),(size "700M") (boot "/usr/lib/EXTLINUX/mbr.bin"),' \
			"$dir/parts.conf" > "$dir/bootpart.conf"
		out=$(timeout 300 "$hull" disk write "$dir/bootpart.conf" "$dir/bootpart.img" 2>&1)
		check 'EXTLINUX in a /boot of its own' $? 0 "$out"
		rm -f "$dir/serial.log"
		timeout 20 qemu-system-x86_64 -nodefaults -no-user-config -machine pc,accel=kvm -m 128 \
			-drive "file=$dir/bootpart.img,format=raw,snapshot=on" \
			-serial "file:$dir/serial.log" -display none > /dev/null 2>&1
		grep -aq 'Loading /hull-part-booted' "$dir/serial.log"
		check 'it boots' $? 0 "$(cat -v "$dir/serial.log")"
		got=$(debugfs -R 'ls /extlinux' "$dir/bootpart.img?offset=1048576" 2> /dev/null)
		case $got in *ldlinux.sys*) r=there ;; *) r=absent ;; esac
		check 'and is in its /extlinux' "$r" there "$got"
		# A kernel with blocks of zeros, which mke2fs leaves out and
		# EXTLINUX cannot read past: each of its 24 blocks is there. Its
		# tree is a /boot's contents, with no /boot in it.
		python3 -I -c '
import os, sys
open(sys.argv[1], "wb").write(os.urandom(20000) + bytes(40960) + os.urandom(37000))' \
			"$dir/whole/boot/vmlinuz"
		sed 's,(source "tar:./whole.tar") (subtree "/boot"),(source "dir:./whole/boot"),
		     s/(without [^)]*)//' "$dir/bootpart.conf" > "$dir/holes.conf"
		out=$(timeout 300 "$hull" disk write "$dir/holes.conf" "$dir/holes.img" 2>&1)
		check "a /boot's contents as a partition" $? 0 "$out"
		got=$(debugfs -R 'blocks /vmlinuz' "$dir/holes.img?offset=1048576" 2> /dev/null | wc -w)
		check 'its kernel with no hole' "$got" 24 ''
		got=$(debugfs -R 'ls /extlinux' "$dir/holes.img?offset=1048576" 2> /dev/null)
		case $got in *ldlinux.sys*) r=there ;; *) r=absent ;; esac
		check 'EXTLINUX beside its configuration' "$r" there "$got"
	fi
else
	printf 'disk: no mkfs.btrfs with --compress, or no subordinate ids: btrfs is not tried\n'
fi

# A disk imported by `hull media import` is described beside its files:
# written from that description at another size, its table is the same
# kinds, flags and labels, its ext features the same, and its trees the
# same; the exact disk stays `media export`'s.
timeout 60 "$hull" media import "$dir/dos.img" "$dir/dos-files" > /dev/null 2>&1
check 'the disk imported' $? 0 ''
[ -f "$dir/dos-files/disk.conf" ] && cmp -s -n 440 "$dir/dos-files/boot.bin" "$dir/code.bin"
check 'described, its boot code beside it' $? 0 "$(cat "$dir/dos-files/disk.conf" 2>&1)"
sed 's/(label dos)/(label dos) (size "512M")/' "$dir/dos-files/disk.conf" > "$dir/dos-files/big.conf"
write "$dir/dos-files/big.conf" "$dir/big.img"
check 'written from its description at 512M' "$got" 0 "$out
$(cat "$dir/dos-files/disk.conf")"
t=$(table "$dir/big.img")
want=$(printf 'dos 1 0e 0 2048 131072\ndos 2 83 1 133120 915456')
check 'its table, the rest grown' "$(printf '%s\n' "$t" | sed 1d)" "$want" "$t"
a=$(debugfs -R features "$dir/dos.img?offset=$((133120 * 512))" 2> /dev/null)
b=$(debugfs -R features "$dir/big.img?offset=$((133120 * 512))" 2> /dev/null)
check 'its ext features the same' "$b" "$a" "$(cat "$dir/dos-files/disk.conf")"
a=$(debugfs -R stats "$dir/big.img?offset=$((133120 * 512))" 2> /dev/null |
	sed -n 's/^Filesystem volume name: *//p')
check 'its label the same' "$a" RESCUE ''
got=$(debugfs -R 'cat /boot/sub/file' "$dir/big.img?offset=$((133120 * 512))" 2> /dev/null)
check 'its tree the same' "$got" deep ''
got=$(MTOOLSRC=/dev/null mtype -i "$dir/big.img@@1048576" ::/EFI/x.txt 2>&1)
check 'its FAT tree the same' "$got" efi ''

# An imported Linux disk remade is one a system runs from: each owner, a
# directory's mode, a file the user could not write, and a device, none of
# which the tree on the user's disk has, from the lists beside it.
python3 -I - "$dir/system.tar" <<'EOF'
import io, sys, tarfile
t = tarfile.open(sys.argv[1], "w", format=tarfile.PAX_FORMAT)
def add(name, kind, mode, uid=0, gid=0, data=b""):
	i = tarfile.TarInfo(name)
	i.type, i.mode, i.uid, i.gid, i.size = kind, mode, uid, gid, len(data)
	if kind == tarfile.CHRTYPE:
		i.devmajor, i.devminor = 1, 3
	t.addfile(i, io.BytesIO(data) if kind == tarfile.REGTYPE else None)
add("dev", tarfile.DIRTYPE, 0o755)
add("dev/null", tarfile.CHRTYPE, 0o666)
add("etc", tarfile.DIRTYPE, 0o755)
add("etc/shadow", tarfile.REGTYPE, 0o000, 0, 42, b"x\n")
add("home", tarfile.DIRTYPE, 0o755)
add("home/user", tarfile.DIRTYPE, 0o700, 1001, 1001)
add("home/user/note", tarfile.REGTYPE, 0o640, 1001, 1001, b"mine\n")
add("tmp", tarfile.DIRTYPE, 0o1777)
t.close()
EOF
printf '(disk (label dos) (partitions (partition (size "64M") (source "tar:./system.tar"))))\n' > "$dir/system.conf"
write "$dir/system.conf" "$dir/system.img"
check 'a Linux disk written' "$got" 0 "$out"
timeout 60 "$hull" media import "$dir/system.img" "$dir/system-files" > /dev/null 2>&1
write "$dir/system-files/disk.conf" "$dir/remade.img"
check 'imported, and written from its description' "$got" 0 "$out
$(cat "$dir/system-files/disk.conf")"
entries() { # IMAGE: each entry's mode, owner and name
	for path in /dev/null /etc/shadow /home/user /home/user/note /tmp; do
		debugfs -R "stat $path" "$1?offset=1048576" 2> /dev/null |
			sed -n "s/^Inode: .*Type: \([a-z ]*\)  *Mode:  *\([0-7]*\).*/\1 \2/p;
			        s/^User:  *\([0-9]*\)  *Group:  *\([0-9]*\).*/\1:\2/p;
			        s/^Device major.*number: *\([0-9:]*\).*/dev \1/p" | tr -s ' \n' '  '
		printf '%s\n' "$path"
	done
}
want='character special 0666 0:0 dev 01:03 /dev/null
regular 0000 0:42 /etc/shadow
directory 0700 1001:1001 /home/user
regular 0640 1001:1001 /home/user/note
directory 01777 0:0 /tmp'
check 'the first with its owners, modes and device' "$(entries "$dir/system.img")" "$want" ''
check 'the remade one with the same' "$(entries "$dir/remade.img")" "$want" \
	"$(cat "$dir/system-files/disk.conf"; ls "$dir/system-files")"

case $dir in
*/test/disk) rm -rf -- "$dir" ;;
esac

printf 'disk: %u cases, %u failed\n' "$cases" "$failures"
[ "$failures" -eq 0 ]
