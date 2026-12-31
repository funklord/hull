#!/bin/sh
# gui_test.sh -- hull-gui against a core of its own: the window drawn by
# qtty as text (--tui --snapshot) with no core and with machines, and
# core_link, the GUI's side of the protocol, driven through each request
# against a running machine.
#
# Arguments: hull, hull-gui, core_link_test, the static probe,
# machine_list_test. Everything
# is under $BUILD_DIR/test/gui: the machines' rootfs, the core's runtime
# directory, and the configuration directory the GUI saves its list in,
# so that the account's own list is never read or written. Every command
# runs under `timeout`; the one run in the background is two 150-second
# probes, stopped by the test and killed at the exit by its pid.

set -u

hull=$1
gui=$2
link_test=$3
probe=$4
list_test=$5
dir=$(mkdir -p "${BUILD_DIR:?}/test/gui" && cd "${BUILD_DIR:?}/test/gui" && pwd)
case $dir in
*/test/gui) ;;
*) echo "gui_test: $dir is not a test/gui directory" >&2; exit 2 ;;
esac

XDG_RUNTIME_DIR=$dir/run
XDG_CONFIG_HOME=$dir/config
XDG_DATA_HOME=$dir/data
export XDG_RUNTIME_DIR XDG_CONFIG_HOME XDG_DATA_HOME
export HULL_CORE_IDLE=1
DOCKER_HOST=unix://$XDG_RUNTIME_DIR/no-docker.sock
export DOCKER_HOST
rm -rf "${dir:?}/config" "${dir:?}/rootfs" "${dir:?}/data" "${dir:?}/newm" "${dir:?}/home"
mkdir -p "$XDG_RUNTIME_DIR" "$XDG_CONFIG_HOME" "$dir/rootfs"
chmod 700 "$XDG_RUNTIME_DIR"
cp "$probe" "$dir/rootfs/probe"
# A shell for Terminal (F7), busybox's with the libraries it links, as
# flip_test.sh gives its ssh machine one; without busybox that case is
# said and skipped.
busybox=$(command -v busybox 2>/dev/null)
shell_files=
if [ -n "$busybox" ]; then
	mkdir -p "$dir/rootfs/bin"
	cp "$busybox" "$dir/rootfs/bin/busybox"
	ln -s busybox "$dir/rootfs/bin/sh"
	shell_files="$dir/rootfs/bin/busybox $dir/rootfs/bin/sh"
	for lib in $(ldd "$busybox" | sed -n 's/.*=> \(\/[^ ]*\) .*/\1/p; s/^[[:space:]]*\(\/[^ ]*\) .*/\1/p'); do
		mkdir -p "$dir/rootfs$(dirname "$lib")"
		cp -L "$lib" "$dir/rootfs$lib"
		shell_files="$shell_files $dir/rootfs$lib"
	done
fi
printf '%s\n' '(machine (hostname "gui-a") (source "dir:./rootfs") (command "/probe" "ticks" "600"))' \
	> "$dir/a.conf"
printf '%s\n' '(machine (hostname "gui-b") (source "dir:./rootfs") (command "/probe" "say" "gui-hello" "ticks" "600"))' \
	> "$dir/b.conf"

# Refused on a vm unless --accept: one machine, though plan names it on
# the refused field's line as well as on its own.
printf '%s\n' '(machines' \
	'  (gui-da (source "dir:./rootfs") (segments "gui-wire") (command "/probe" "ticks" "4000"))' \
	'  (gui-db (source "dir:./rootfs") (segments "gui-wire") (command "/probe" "ticks" "4000")))' \
	> "$dir/d.conf"
printf '%s\n' '(machine (hostname "gui-c") (backend vm) (source "dir:./rootfs") (fidelity inotify))' \
	> "$dir/c.conf"

cases=0
failures=0
run_pid=

finish() {
	if [ -n "$run_pid" ] && [ -d "/proc/$run_pid" ]; then
		kill "$run_pid" 2>/dev/null
		wait "$run_pid" 2>/dev/null
	fi
}
trap finish EXIT

fail() {
	failures=$((failures + 1))
	printf 'FAIL: %s\n' "$1"
	printf '%s\n' "$2" | sed 's/^/    /'
}

# has TEXT PATTERN WHAT: some line of TEXT matches PATTERN (grep -E).
has() {
	cases=$((cases + 1))
	if ! printf '%s\n' "$1" | grep -Eq -- "$2"; then
		fail "$3: no line matches /$2/" "$1"
	fi
}

here=$(cd "$(dirname "$0")" && pwd)

# keys WORKDIR KEY... [-- FILE...]: the window on a terminal of its own,
# sent the keys, its screen's text in $out.
keys() {
	work=$1
	shift
	# A home of the test's own: New writes under ~/hull, the user's
	# machines, which a run here once did.
	HOME=$dir/home timeout 90 python3 -I "$here/gui_keys.py" "$gui" "$hull" "$work" "$dir/screen.txt" "$@" \
		> /dev/null 2>&1
	out=$(tr -s ' ' < "$dir/screen.txt")
}

# HOME the test's, as for keys: the window lists ~/hull's machines, and
# the user's own would be rows of every snapshot.
snapshot() {
	mkdir -p "$dir/home"
	(cd "$dir" && HOME=$dir/home timeout 60 "$gui" --hull "$hull" --tui --snapshot 110x26 "$@" \
		2>/dev/null)
}

# A core of an earlier run gone first, as it goes a second after its
# last machine and client, unlinking its socket as it does.
tries=0
while [ -S "$XDG_RUNTIME_DIR/hull/core.sock" ] && [ "$tries" -lt 100 ]; do
	tries=$((tries + 1))
	sleep 0.1
done

out=$(timeout 10 "$gui" --version 2>&1)
has "$out" '^hull-gui [0-9]' "--version"

# No core: the added machine, stopped, its backend from its plan.
out=$(snapshot a.conf)
has "$out" 'gui-a +stopped +chroot \(ns\)' "no core: the added machine"
has "$out" 'core: not running' "no core: the status"
has "$out" 'on_disconnect.stop: native' "no core: the plan in the details"
has "$out" 'Engine +chroot \(ns\)' "no core: the details' General, from the plan"
has "$out" 'Command +/probe ticks 600' "no core: the details' System, from the spec"

# refute TEXT PATTERN WHAT: no line of TEXT matches PATTERN.
refute() {
	cases=$((cases + 1))
	if printf '%s\n' "$1" | grep -Eq -- "$2"; then
		fail "$3: a line matches /$2/" "$1"
	fi
}

# A refused one-machine file is one row, named for its machine.
out=$(snapshot c.conf)
has "$out" 'gui-c +stopped +qemu \(vm\)' "a refused machine added"
refute "$out" '^.{0,3}machine +stopped' "a refused machine added once"

# A compose file added is a row per service, the CLI reading it as a
# (machines ...) form, as hull up does; saved in a list of its own, so
# the rows the cases below count are not changed.
mkdir -p "$dir/compose"
printf '%s\n' 'services:' '  gui-web:' '    image: dir:../rootfs' '    command: ["/probe"]' \
	'  gui-db:' '    image: dir:../rootfs' '    command: ["/probe"]' > "$dir/compose/compose.yaml"
out=$(XDG_CONFIG_HOME=$dir/compose/config snapshot compose/compose.yaml)
has "$out" 'gui-web +stopped +chroot' "a compose file's first service added"
has "$out" 'gui-db +stopped +chroot' "and its second"
rm -rf "${dir:?}/compose"

# Settings (F3): Memory moved from Default down to 512M and written into
# the file on a line of its own, the comment kept; moved back to Default,
# the file byte for byte as it was; OK on a form nobody touched writing
# nothing. A list of its own, so the file is the only row and selected.
mkdir -p "$dir/settings/config"
printf '; kept\n(machine (hostname "gui-set") (source "dir:./rootfs")\n  (command "/probe"))\n' \
	> "$dir/settings.conf"
cp "$dir/settings.conf" "$dir/settings/orig.conf"
config_saved=$XDG_CONFIG_HOME
XDG_CONFIG_HOME=$dir/settings/config
keys "$dir" "b'\\x1bOR'" "b'\\x1b[B'" "b'\\x1b[B'" "b'\\r'" -- "$dir/settings.conf"
has "$(cat "$dir/settings.conf")" '^  \(memory "512M"\)\)$' "Settings wrote the memory chosen"
has "$(cat "$dir/settings.conf")" '^; kept$' "and kept the file's comment"
keys "$dir" "b'\\x1bOR'" "b'\\x1b[A'" "b'\\x1b[A'" "b'\\r'"
cases=$((cases + 1))
cmp -s "$dir/settings.conf" "$dir/settings/orig.conf" ||
	fail "Settings back to Default did not give the file back" "$(cat "$dir/settings.conf")"
touch -d '2020-01-01' "$dir/settings.conf"
keys "$dir" "b'\\x1bOR'" "b'\\r'"
cases=$((cases + 1))
[ "$(stat -c %Y "$dir/settings.conf")" = "$(date -d '2020-01-01' +%s)" ] ||
	fail "Settings untouched wrote the file" "$(cat "$dir/settings.conf")"
# Command, the System page's third field, shown as a shell line: Up from
# /probe to sleep infinity, written as the spec's strings; Up again to
# Default, the image's own, the form taken out. The file then put back.
keys "$dir" "b'\\x1bOR'" "b'\\t'" "b'\\t'" "b'\\x1b[A'" "b'\\r'"
has "$(cat "$dir/settings.conf")" '^  \(command "sleep" "infinity"\)\)$' "Settings wrote the command chosen, as strings"
keys "$dir" "b'\\x1bOR'" "b'\\t'" "b'\\t'" "b'\\x1b[A'" "b'\\r'"
refute "$(cat "$dir/settings.conf")" '\(command' "Settings' Default command takes the form out"
cp "$dir/settings/orig.conf" "$dir/settings.conf"
# A screen for the container -- Display, its first field, Down once to
# window -- refused by the planner on OK, said there, the file untouched.
keys "$dir" "b'\\x1bOR'" "b'\\x1b[Z'" "b'\\x1b[C'" "b'\\t'" "b'\\x1b[B'" "b'\\r'"
has "$out" 'engine does not take this' "Settings says what the engine refuses"
cases=$((cases + 1))
cmp -s "$dir/settings.conf" "$dir/settings/orig.conf" ||
	fail "Settings wrote what the engine refuses" "$(cat "$dir/settings.conf")"
# And a pc's disks and discs, on the Storage page -- Shift+Tab to the
# page tabs, Right twice -- the first record selected as the page opens,
# removed by Tab to Remove and Space, then Tab to OK, the disc kept.
printf '(machine (backend pc) (hostname "gui-media") (source "media:disk")\n  (media\n    (medium (type disk) (source "image:./a.img"))\n    (medium (type cdrom) (source "image:./b.iso"))))\n' \
	> "$dir/settings.conf"
rm -rf "${dir:?}/settings/config"
mkdir -p "$dir/settings/config"
truncate -s 1M "$dir/settings/a.img" "$dir/settings/b.iso"
ln -sf settings/a.img "$dir/a.img"
ln -sf settings/b.iso "$dir/b.iso"
keys "$dir" "b'\\x1bOR'" "b'\\x1b[Z'" "b'\\x1b[C'" "b'\\x1b[C'" "b'\\t'" "b'\\t'" "b'\\t'" "b'\\t'" "b'\\t'" "b' '" "b'\\t'" "b' '" -- "$dir/settings.conf"
has "$(cat "$dir/settings.conf")" '^  \(media \(medium \(type cdrom\) \(source "image:\./b\.iso"\)\)\)\)$' \
	"Settings removed a disk and kept the disc"
# A PC's firmware, VirtualBox's Enable EFI: the fourth Tab from Memory,
# Down past Default and bios to uefi, written into its (tuning (pc ...)).
printf '(machine (backend pc) (hostname "gui-efi") (source "media:disk")\n  (media (medium (type disk) (source "image:./a.img"))))\n' \
	> "$dir/settings.conf"
rm -rf "${dir:?}/settings/config"
mkdir -p "$dir/settings/config"
keys "$dir" "b'\\x1bOR'" "b'\\t'" "b'\\t'" "b'\\t'" "b'\\t'" "b'\\x1b[B'" "b'\\x1b[B'" "b'\\r'" -- "$dir/settings.conf"
has "$(cat "$dir/settings.conf")" '\(tuning \(pc \(firmware uefi\)\)\)' "Settings set a PC's firmware"
# The same form for a PC on VirtualBox, (backend virtualbox), its class
# read from its plan's lines rather than from the backend's name.
printf '(machine (backend virtualbox) (hostname "gui-vbs") (source "media:disk")\n  (media (medium (type disk) (source "image:./a.img"))))\n' \
	> "$dir/settings.conf"
rm -rf "${dir:?}/settings/config"
mkdir -p "$dir/settings/config"
keys "$dir" "b'\\x1bOR'" "b'\\t'" "b'\\t'" "b'\\t'" "b'\\t'" "b'\\x1b[B'" "b'\\x1b[B'" "b'\\r'" -- "$dir/settings.conf"
has "$(cat "$dir/settings.conf")" '\(tuning \(pc \(firmware uefi\)\)\)' "Settings set a VirtualBox PC's firmware"
printf '(machine (backend pc) (hostname "gui-efi") (source "media:disk")\n  (media (medium (type disk) (source "image:./a.img"))) (tuning (pc (firmware uefi))))\n' \
	> "$dir/settings.conf"
# Boot from, VirtualBox's Boot Order, the sixth Tab on System: the installer's
# disc chosen with Down, written as the machine's source.
keys "$dir" "b'\\x1bOR'" "b'\\t'" "b'\\t'" "b'\\t'" "b'\\t'" "b'\\t'" "b'\\t'" "b'\\x1b[B'" "b'\\r'" -- "$dir/settings.conf"
has "$(cat "$dir/settings.conf")" '\(source "media:cdrom"\)' "Settings set what a PC boots from"
# Resize, VirtualBox's Media Manager's size: on the Storage page, the disk
# row the first Tab, Resize three more, Up from 1 GiB to 2, Enter; then
# past Remove to OK, which grows the qcow2.
if command -v qemu-img > /dev/null; then
	qemu-img create -q -f qcow2 "$dir/settings/grow.qcow2" 1G
	printf '(machine (backend pc) (hostname "gui-grow") (source "media:disk")\n  (media (medium (type disk) (source "image:./settings/grow.qcow2"))))\n' \
		> "$dir/settings.conf"
	rm -rf "${dir:?}/settings/config"
	mkdir -p "$dir/settings/config"
	keys "$dir" "b'\\x1bOR'" "b'\\x1b[Z'" "b'\\x1b[C'" "b'\\x1b[C'" "b'\\t'" "b'\\t'" "b'\\t'" "b'\\t'" "b' '" "b'\\x1b[A'" "b'\\r'" "b'\\t'" "b'\\t'" "b' '" -- "$dir/settings.conf"
	has "$(qemu-img info "$dir/settings/grow.qcow2" 2>&1)" '^virtual size: 2 GiB' "Settings grew the disk"
fi
# Every class's ports and shared folders: on a chroot machine's Network
# page, the second after System and Display, the port's Remove the fourth
# Tab, OK the fourth past it -- over the networks' list, its Add and its Remove
# -- the folder kept.
printf '(machine (hostname "gui-ports") (source "dir:./rootfs")\n  (ports (port (host 8080) (guest 80)))\n  (volumes (volume (host "./rootfs") (guest "/data") (mode ro))))\n' \
	> "$dir/settings.conf"
rm -rf "${dir:?}/settings/config"
mkdir -p "$dir/settings/config"
keys "$dir" "b'\\x1bOR'" "b'\\x1b[Z'" "b'\\x1b[C'" "b'\\x1b[C'" "b'\\t'" "b'\\t'" "b'\\t'" "b'\\t'" "b' '" "b'\\t'" "b'\\t'" "b'\\t'" "b'\\t'" "b' '" -- "$dir/settings.conf"
cases=$((cases + 1))
if grep -q '(ports' "$dir/settings.conf" || ! grep -q '(volume (host "./rootfs") (guest "/data") (mode ro))' \
	"$dir/settings.conf"; then
	fail "Settings did not remove the port and keep the folder" "$(cat "$dir/settings.conf")"
fi
# The Display page, the second: Screen moved from Default down to
# window, written as the machine's (display window) -- a vm's, whose
# engine has one, the planner refusing a container's.
printf '(machine (hostname "gui-disp") (backend vm) (source "dir:./rootfs"))\n' > "$dir/settings.conf"
rm -rf "${dir:?}/settings/config"
mkdir -p "$dir/settings/config"
keys "$dir" "b'\\x1bOR'" "b'\\x1b[Z'" "b'\\x1b[C'" "b'\\t'" "b'\\x1b[B'" "b'\\r'" -- "$dir/settings.conf"
has "$(cat "$dir/settings.conf")" '\(display window\)' "Settings' Display page writes the screen"
# Export Appliance (Ctrl+X): a pc machine's disk as ~/NAME.ova, the path
# offered taken with Enter, its descriptor first.
printf '(machine (backend pc) (hostname "gui-export") (source "media:disk")\n  (media (medium (type disk) (source "image:./a.img"))))\n' \
	> "$dir/settings.conf"
rm -rf "${dir:?}/settings/config"
mkdir -p "$dir/settings/config"
keys "$dir" "b'\\x18'" "b'\\r'" -- "$dir/settings.conf"
has "$(tar tf "$dir/home/gui-export.ova" 2>&1)" '^gui-export\.ovf$' "Export Appliance wrote the .ova"
has "$(tar tf "$dir/home/gui-export.ova" 2>&1)" '^gui-export-disk1\.vmdk$' "with the machine's disk"
# Quitting (Ctrl+Q) while one is being written asks first: it would end
# with the window, half done. The hull here takes its time over an export.
printf '#!/bin/sh\n[ "$1" != export ] || exec sleep 30\nexec "%s" "$@"\n' "$hull" > "$dir/slow-hull"
chmod +x "$dir/slow-hull"
fast=$hull
hull=$dir/slow-hull
mv "$dir/home/gui-export.ova" "$dir/home/kept.ova"
keys "$dir" "b'\\x18'" "b'\\r'" "b'\\x11'" -- "$dir/settings.conf"
has "$out" 'Not finished: the export to gui-' "quitting during an export asks"
mv "$dir/home/kept.ova" "$dir/home/gui-export.ova"
hull=$fast
rm -f "$dir/slow-hull"
# Import, VirtualBox's Import Appliance, of that .ova: by the menu bar
# (F10, Machine, the fourth item down: New, Play a Game, Add, Import),
# Ctrl+I being Tab on a terminal; the path typed, its folder in ~/hull
# offered and taken. hull import converts the disk to qcow2 there, and the
# machine is added.
keys "$dir" "b'\\x1b[21~'" "b'\\x1b[B'" "b'\\x1b[B'" "b'\\x1b[B'" "b'\\x1b[B'" "b'\\r'" \
	"b'$dir/home/gui-export.ova'" "b'\\r'" "b'\\r'" -- "$dir/settings.conf"
has "$out" 'imported into .*/hull/gui-export' "Import brings the appliance into ~/hull"
has "$(ls "$dir/home/hull/gui-export" 2>&1)" '^gui-export-disk1\.qcow2$' "its disk converted"
# Gone again, so the cases after find ~/hull as they did: empty, their
# own file the list's one row.
rm -rf "${dir:?}/home/hull/gui-export"
rm -f "$dir/home/gui-export.ova"
# Snapshots (F2) on a pc machine of a qcow2: Tab to Take, Space, the
# name offered taken with Enter, and `hull snapshot ls` then lists it.
if command -v qemu-img > /dev/null; then
	qemu-img create -q -f qcow2 "$dir/settings/snap.qcow2" 1M
	printf '(machine (backend pc) (hostname "gui-snap") (source "media:disk")\n  (media (medium (type disk) (source "image:./settings/snap.qcow2"))))\n' \
		> "$dir/settings.conf"
	rm -rf "${dir:?}/settings/config"
	mkdir -p "$dir/settings/config"
	keys "$dir" "b'\\x1bOQ'" "b'\\t'" "b' '" "b'\\r'" "b'\\x1b'" -- "$dir/settings.conf"
	has "$("$hull" snapshot ls "$dir/settings.conf" 2>&1)" '^[0-9]{4}-[0-9]{2}-[0-9]{2}-[0-9]{4}	' \
		"Snapshots took one, named by the time"
fi
# Snapshots (F2) on a stopped Mega Drive machine, one state beside its
# ROM: Take is off, a stopped console holding only its power-on, so Tab
# reaches Restore; Space, Yes with Enter, and the state is the one its
# next start resumes from, hull-saved.
mkdir -p "$dir/played/game/pad.snapshots"
head -c 32768 /dev/zero > "$dir/played/game/pad.md"
printf 'state' > "$dir/played/game/pad.snapshots/kept.state"
printf '(machine (backend genesis) (hostname "gui-played") (source "dir:./game") (command "pad.md"))\n' \
	> "$dir/played/hull.conf"
keys "$dir" "b'\\x1bOQ'" "b'\\t'" "b' '" "b'\\r'" "b'\\x1b'" -- "$dir/played/hull.conf"
has "$(ls "$dir/played/game/pad.snapshots" 2>&1 | tr '\n' ' ')" '^hull-saved.state kept.state $' \
	"Snapshots of a stopped console make one its next start's"
rm -rf "${dir:?}/played"
# A phone's own settings, (tuning (mobile ...)): its acceleration the
# third field of System, Down past Default, auto and kvm to tcg; and its
# screen's width on Display, the second field there -- Shift+Tab to the
# page tabs, Right, Tab twice -- Down to 720.
printf '(machine (backend mobile) (hostname "gui-phone") (source "cuttlefish:./cf"))\n' \
	> "$dir/settings.conf"
rm -rf "${dir:?}/settings/config"
mkdir -p "$dir/settings/config"
keys "$dir" "b'\\x1bOR'" "b'\\t'" "b'\\t'" "b'\\x1b[B'" "b'\\x1b[B'" "b'\\x1b[B'" "b'\\r'" -- "$dir/settings.conf"
has "$(cat "$dir/settings.conf")" '\(tuning \(mobile \(accel tcg\)\)\)' "Settings wrote a phone's acceleration"
keys "$dir" "b'\\x1bOR'" "b'\\x1b[Z'" "b'\\x1b[C'" "b'\\t'" "b'\\t'" "b'\\x1b[B'" "b'\\r'" -- "$dir/settings.conf"
has "$(cat "$dir/settings.conf")" '\(width 720\)' "and its screen's width"
# Its Screen, the Display page's first field, offers only the one a
# Cuttlefish draws: Down three times stays on vnc.
keys "$dir" "b'\\x1bOR'" "b'\\x1b[Z'" "b'\\x1b[C'" "b'\\t'" "b'\\x1b[B'" "b'\\x1b[B'" "b'\\x1b[B'" "b'\\r'" -- "$dir/settings.conf"
has "$(cat "$dir/settings.conf")" '\(display vnc\)' "a phone's Settings offer the screen its engine draws"
# A vm's Storage page (section 3.15): Add Flash, the two Tabs from the
# page tabs, 32 MiB taken, then Shift+Tab back to the tabs and Enter for
# OK -- the medium written and its image made in the machine's folder; and
# Add eMMC, a Tab further, its 64 MiB user area and two 4 MiB boot
# partitions, 72 MiB.
printf '(machine (hostname "gui-vmflash") (backend vm) (source "dir:./rootfs"))\n' > "$dir/settings.conf"
rm -rf "${dir:?}/settings/config" "${dir:?}/flash.img" "${dir:?}/emmc.img"
mkdir -p "$dir/settings/config"
keys "$dir" "b'\\x1bOR'" "b'\\x1b[Z'" "b'\\x1b[C'" "b'\\x1b[C'" "b'\\t'" "b'\\t'" "b' '" "b'\\r'" \
	"b'\\x1b[Z'" "b'\\x1b[Z'" "b'\\r'" -- "$dir/settings.conf"
has "$(cat "$dir/settings.conf")" '\(medium \(type nor\) \(source "image:\./flash\.img"\)\)' \
	"Settings added a vm's NOR flash"
has "$(stat -c %s "$dir/flash.img" 2>&1)" '^33554432$' "and made its image, 32 MiB"
keys "$dir" "b'\\x1bOR'" "b'\\x1b[Z'" "b'\\x1b[C'" "b'\\x1b[C'" "b'\\t'" "b'\\t'" "b'\\t'" "b' '" "b'\\r'" \
	"b'\\x1b[Z'" "b'\\x1b[Z'" "b'\\x1b[Z'" "b'\\r'" -- "$dir/settings.conf"
has "$(cat "$dir/settings.conf")" '\(medium \(type emmc\) \(source "image:\./emmc\.img"\)\)' \
	"and an eMMC"
has "$(stat -c %s "$dir/emmc.img" 2>&1)" '^75497472$' "its image its user area and boot partitions"
rm -f "$dir/flash.img" "$dir/emmc.img"
XDG_CONFIG_HOME=$config_saved
rm -rf "${dir:?}/settings" "${dir:?}/settings.conf" "${dir:?}/a.img" "${dir:?}/b.iso"

# Start on it offers the token that would honour the refusal; Esc
# declines, and nothing runs.
keys "$dir" "b'\\x1b[B'" "b'\\x13'" "b'\\x1b'"
has "$out" 'vm:inotify-poll\?' "Start offers --accept"
cases=$((cases + 1))
if timeout 10 "$hull" ps 2>/dev/null | grep -q gui-c; then
	fail "declined, gui-c ran" "$(timeout 10 "$hull" ps 2>&1)"
fi

# New: a name and a command typed, Enter, and the file written, in the
# machine's own folder under ~/hull, named as it was typed, and listed.
mkdir -p "$dir/home/hull/gui-n/rootfs" "$dir/newm"
keys "$dir/newm" "b'\\x0e'" "b'gui-n'" "b'\\t\\t\\t\\t/probe say made-by-new'" "b'\\r'"
cases=$((cases + 1))
if ! grep -q '(command "/probe" "say" "made-by-new")' "$dir/home/hull/gui-n/hull.conf" 2>/dev/null; then
	fail "New wrote no such command in ~/hull/gui-n" "$(ls -R "$dir/home" "$dir/newm" 2>&1)"
fi
has "$out" 'gui-n' "New's machine listed"
# Clone, from the list's own menu (Shift+F10), the fourth action down
# past Start, Settings and Edit: gui-n's folder copied whole beside it as
# gui-n-clone, the name offered taken with Enter. Then Remove, the fifth,
# Enter taking Remove Only: the clone off the list and remembered so,
# its folder kept, as VirtualBox's Remove asks.
keys "$dir/newm" "b'gui-n'" "b'\\x1b[21;2~'" "b'\\x1b[B'" "b'\\x1b[B'" "b'\\x1b[B'" "b'\\x1b[B'" "b'\\r'" "b'\\r'"
has "$out" 'cloned into .*/hull/gui-n-clone' "Clone copies the machine's folder"
keys "$dir/newm" "b'gui-n-clone'" "b'\\x1b[21;2~'" "b'\\x1b[B'" "b'\\x1b[B'" "b'\\x1b[B'" "b'\\x1b[B'" "b'\\x1b[B'" "b'\\r'" "b'\\r'"
has "$(cat "$XDG_CONFIG_HOME/hull/hull-gui.conf" 2>&1)" '^removed=.*/gui-n-clone/hull\.conf' \
	"Remove takes the clone off the list"
cases=$((cases + 1))
[ -f "$dir/home/hull/gui-n-clone/hull.conf" ] ||
	fail "Remove Only deleted the clone's folder" "$(ls "$dir/home/hull" 2>&1)"
# Delete All Files on a machine that has run and exited, which the core
# still lists: started by Ctrl+S, its command ending at once, then Remove
# from the list's menu, Tab to Delete All Files and Space. Its folder goes
# to the trash; it had been refused as running, with Stop greyed.
mkdir -p "$dir/home/hull/gui-x/rootfs"
cp "$probe" "$dir/home/hull/gui-x/rootfs/probe"
printf '%s\n' '(machine (hostname "gui-x") (source "dir:./rootfs") (command "/probe" "say" "x"))' \
	> "$dir/home/hull/gui-x/hull.conf"
keys "$dir/newm" "b'gui-x'" "b'\\x13'" "b'\\x1b[21;2~'" "b'\\x1b[B'" "b'\\x1b[B'" "b'\\x1b[B'" "b'\\x1b[B'" "b'\\x1b[B'" "b'\\r'" "b'\\t'" "b' '"
refute "$out" 'is running: stop it' "Delete All Files takes an exited machine"
cases=$((cases + 1))
[ ! -e "$dir/home/hull/gui-x" ] ||
	fail "Delete All Files left an exited machine's folder" "$(ls "$dir/home/hull" 2>&1)"
# A secret's passphrase, asked in the window: a run here has no terminal,
# and under qtty the window's own must not be written over, so hull asks
# hull-gui (HULL_ASKPASS), which shows a dialog; typed there and Enter, the
# machine reads what the command made of it. In a runtime directory in
# memory, as secrets need, with a core of its own.
shm=$(mktemp -d /dev/shm/hull-gui-test.XXXXXX)
mkdir -p "$dir/home/hull/gui-s/rootfs/run"
cp "$probe" "$dir/home/hull/gui-s/rootfs/probe"
cat > "$dir/home/hull/gui-s/asker.sh" <<'ASK'
set -e
printf 'Passphrase for vault: ' > /dev/tty
stty -echo < /dev/tty
read -r p < /dev/tty
stty echo < /dev/tty
printf 'opened with %s' "$p"
ASK
printf '%s\n' '(machine (hostname "gui-s") (source "dir:./rootfs") (command "/probe" "read" "/run/hull/secrets/vault")' \
	'  (secrets (vault (source "exec:sh ./asker.sh"))))' > "$dir/home/hull/gui-s/hull.conf"
kept_runtime=$XDG_RUNTIME_DIR
XDG_RUNTIME_DIR=$shm
keys "$dir/newm" "b'gui-s'" "b'\\x13'" "b'hunter2'" "b'\\r'" "b''"
has "$out" 'read=opened with hunter2' "a secret's passphrase is asked in the window"
refute "$out" 'its passphrase was not given' "and given"
# Cancel: the run refused, nothing read.
keys "$dir/newm" "b'gui-s'" "b'\\x13'" "b'\\x1b'" "b''"
has "$out" 'secret vault: its passphrase was not given' "Cancel refuses the run"
tries=0
while [ -S "$shm/hull/core.sock" ] && [ "$tries" -lt 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
XDG_RUNTIME_DIR=$kept_runtime
rm -rf "${shm:?}"
# Add (Ctrl+O): on a terminal a path asked for, the file then listed.
printf '%s\n' '(machine (hostname "gui-add") (source "dir:./rootfs") (command "/probe" "say" "added"))' \
	> "$dir/add.conf"
keys "$dir" "b'\\x0f'" "b'$dir/add.conf'" "b'\\r'"
has "$out" 'gui-add +stopped' "Add lists the file given"
# New for a pc, as VirtualBox's New: the backend moved down to pc, which
# offers a new disk of 32 GiB and a screen here; Enter makes the disk
# beside the file it writes.
if command -v qemu-img > /dev/null; then
	keys "$dir/newm" "b'\\x0e'" "b'gui-npc'" "b'\\t\\t\\t'" "b'\\x1b[B'" "b'\\x1b[B'" "b'\\x1b[B'" \
		"b'\\x1b[B'" "b'\\r'"
	has "$(cat "$dir/home/hull/gui-npc/hull.conf" 2>&1)" '^    \(medium \(type disk\) \(source "image:\./disk\.qcow2"\)\)\)\)$' \
		"New wrote a pc of a new disk"
	has "$(qemu-img info "$dir/home/hull/gui-npc/disk.qcow2" 2>&1)" '^virtual size: 32 GiB' \
		"and made the disk"
	# And on VirtualBox, the backend moved to virtualbox, the ninth below
	# the default: its disk a VDI, which VirtualBox opens where a qcow2 it
	# cannot.
	keys "$dir/newm" "b'\\x0e'" "b'gui-nvb'" "b'\\t\\t\\t'" "b'\\x1b[B'" "b'\\x1b[B'" "b'\\x1b[B'" \
		"b'\\x1b[B'" "b'\\x1b[B'" "b'\\x1b[B'" "b'\\x1b[B'" "b'\\x1b[B'" "b'\\x1b[B'" "b'\\r'"
	has "$(cat "$dir/home/hull/gui-nvb/hull.conf" 2>&1)" '^  \(backend virtualbox\)$' \
		"New wrote a VirtualBox PC"
	has "$(qemu-img info "$dir/home/hull/gui-nvb/disk.vdi" 2>&1)" '^file format: vdi' \
		"and made its disk a VDI"
fi
# New for Windows, unattended: a disc with Microsoft's label (a stand-in,
# its label alone) makes Guest Windows and offers Unattended, checked;
# Enter runs `hull setup windows`, which makes the folder, the answer
# stick, the disk and both specs, the machine named for the folder, and
# the window starts the install at once. It cannot install here: it is
# stopped, and what was made read.
if command -v qemu-img > /dev/null && command -v mformat > /dev/null && command -v mcopy > /dev/null; then
	python3 -c '
import sys
s = bytearray(17 * 2048)
s[16 * 2048 + 40:16 * 2048 + 72] = b"CENA_X64FREE_EN-US_DV9".ljust(32)
open(sys.argv[1], "wb").write(s)' "$dir/win.iso"
	keys "$dir/newm" "b'\\x0e'" "b'gui-nwin'" "b'\\t\\t\\t'" "b'\\x1b[B'" "b'\\x1b[B'" "b'\\x1b[B'" \
		"b'\\x1b[B'" "b'\\t'" "b'$dir/win.iso'" "b'\\r'" "b''" "b''"
	has "$out" 'Installing Windows unattended' "New's unattended Windows starts its install"
	cases=$((cases + 1))
	for made in install.conf machine.conf answer.img disk.qcow2 password; do
		[ -e "$dir/home/hull/gui-nwin/$made" ] ||
			fail "hull setup windows made no $made for New" "$(ls -la "$dir/home/hull/gui-nwin" 2>&1)"
	done
	has "$(cat "$dir/home/hull/gui-nwin/install.conf" 2>&1)" '^  \(hostname "gui-nwin"\)$' \
		"the install is the machine named in New"
	# On a terminal there is no desktop for a window on it.
	refute "$(cat "$dir/home/hull/gui-nwin/install.conf" 2>&1)" '\(display' \
		"under qtty the install has no screen"
	timeout 30 "$hull" kill gui-nwin > /dev/null 2>&1
	tries=0
	while timeout 10 "$hull" ps 2> /dev/null | grep -Eq '^gui-nwin .*(starting|running|stopping)$' && [ "$tries" -lt 40 ]; do
		tries=$((tries + 1))
		sleep 0.5
	done
fi
# And ReactOS's CD, by its label under a plain PC's Guest: Unattended
# offered with no account or drivers, Enter running `hull setup reactos`,
# the install started at once and stopped here as Windows' is.
python3 -I "$(dirname "$0")/reactos_disc.py" write "$dir/ros.iso"
keys "$dir/newm" "b'\\x0e'" "b'gui-nros'" "b'\\t\\t\\t'" "b'\\x1b[B'" "b'\\x1b[B'" "b'\\x1b[B'" \
	"b'\\x1b[B'" "b'\\t'" "b'$dir/ros.iso'" "b'\\r'" "b''" "b''"
has "$out" 'Installing ReactOS unattended' "New's unattended ReactOS starts its install"
cases=$((cases + 1))
for made in install.conf machine.conf setup.iso disk.img; do
	[ -e "$dir/home/hull/gui-nros/$made" ] ||
		fail "hull setup reactos made no $made for New" "$(ls -la "$dir/home/hull/gui-nros" 2>&1)"
done
has "$(cat "$dir/home/hull/gui-nros/machine.conf" 2>&1)" '^  \(hostname "gui-nros"\)$' \
	"the ReactOS machine is named in New"
timeout 30 "$hull" kill gui-nros > /dev/null 2>&1
tries=0
while timeout 10 "$hull" ps 2> /dev/null | grep -Eq '^gui-nros .*(starting|running|stopping)$' && [ "$tries" -lt 40 ]; do
	tries=$((tries + 1))
	sleep 0.5
done
# New for a phone: the backend moved to mobile, the tenth below the
# default, and the sources become the phones this host has -- an SDK's
# system image, then a fetched Cuttlefish, both fixtures here.
mkdir -p "$dir/sdk/system-images/android-36/google_apis/x86_64" "$dir/cache/hull/cuttlefish-1/cf/bin"
printf '#!/bin/sh\n' > "$dir/cache/hull/cuttlefish-1/cf/bin/launch_cvd"
chmod 755 "$dir/cache/hull/cuttlefish-1/cf/bin/launch_cvd"
ANDROID_SDK_ROOT=$dir/sdk
XDG_CACHE_HOME=$dir/cache
export ANDROID_SDK_ROOT XDG_CACHE_HOME
mobile_down="b'\\x1b[B'"
for i in 2 3 4 5 6 7 8 9 10; do
	mobile_down="$mobile_down b'\\x1b[B'"
done
# shellcheck disable=SC2086 # the keys are words of their own
keys "$dir/newm" "b'\\x0e'" "b'gui-nphone'" "b'\\t\\t\\t'" $mobile_down "b'\\r'"
has "$(cat "$dir/home/hull/gui-nphone/hull.conf" 2>&1)" \
	'^  \(source "android:36/google_apis/x86_64"\)\)$' "New wrote a phone of the SDK's image"
has "$(cat "$dir/home/hull/gui-nphone/hull.conf" 2>&1)" '^  \(backend mobile\)$' "on the mobile backend"
# The second source, the Cuttlefish: its screen moved to VNC, the one it
# draws.
# shellcheck disable=SC2086
keys "$dir/newm" "b'\\x0e'" "b'gui-ncf'" "b'\\t\\t\\t'" $mobile_down "b'\\x1b[Z'" "b'\\x1b[B'" "b'\\r'"
has "$(cat "$dir/home/hull/gui-ncf/hull.conf" 2>&1)" \
	"^  \\(source \"cuttlefish:$dir/cache/hull/cuttlefish-1/cf\"\\)\$" "New wrote a Cuttlefish phone"
has "$(cat "$dir/home/hull/gui-ncf/hull.conf" 2>&1)" '^  \(display vnc\)\)$' "shown by VNC"
# The third, a phone on a cable, as an adb of this test's lists it, the
# emulator of the user's beside it not: its file says what is done to it
# stays.
mkdir -p "$dir/adb-bin"
printf '#!/bin/sh\nprintf "List of devices attached\\nemulator-5554\\tdevice\\nR5CT1234567\\tdevice\\n\\n"\n' \
	> "$dir/adb-bin/adb"
chmod 755 "$dir/adb-bin/adb"
before_adb=$PATH
PATH=$dir/adb-bin:$PATH
# shellcheck disable=SC2086
keys "$dir/newm" "b'\\x0e'" "b'gui-nreal'" "b'\\t\\t\\t'" $mobile_down "b'\\x1b[Z'" "b'\\x1b[B'" "b'\\x1b[B'" "b'\\r'"
PATH=$before_adb
has "$(cat "$dir/home/hull/gui-nreal/hull.conf" 2>&1)" '^  \(source "phone:R5CT1234567"\)$' \
	"New wrote a phone that is plugged in"
has "$(cat "$dir/home/hull/gui-nreal/hull.conf" 2>&1)" '^  \(mutable direct\)\)$' "which keeps what is done to it"
# The emulator's screen: Down from none past the screens it does not
# draw, offered but not chosen, to its own window -- Tab four times from
# the backend, past Command, Memory and CPUs.
# shellcheck disable=SC2086
keys "$dir/newm" "b'\\x0e'" "b'gui-nphw'" "b'\\t\\t\\t'" $mobile_down "b'\\t\\t\\t\\t'" "b'\\x1b[B'" "b'\\r'"
has "$(cat "$dir/home/hull/gui-nphw/hull.conf" 2>&1)" '^  \(display window\)\)$' \
	"a phone's screen offered as its engine draws it"
# A choice the engine does not have -- a screen in hull-gui for the
# default backend's container, Tab seven times from the name, Down once
# -- refused by the planner before the file is kept, and said there.
keys "$dir/newm" "b'\\x0e'" "b'gui-nbad'" "b'\\t\\t\\t\\t\\t\\t\\t'" "b'\\x1b[B'" "b'\\r'"
has "$out" 'engine does not take this' "New says what the engine refuses"
cases=$((cases + 1))
[ ! -e "$dir/home/hull/gui-nbad" ] ||
	fail "New kept a machine its engine refuses" "$(ls -la "$dir/home/hull/gui-nbad" 2>&1)"
# And each phone New wrote is one the planner takes, every field.
for phone in gui-nphone gui-ncf gui-nphw; do
	has "$(timeout 30 "$hull" plan -f "$dir/home/hull/$phone/hull.conf" 2>&1)" ': ok$' \
		"New's $phone plans"
done
unset ANDROID_SDK_ROOT XDG_CACHE_HOME

# Images: one of two refs removed through Store > Images: the menu opened,
# Down onto its item, Enter; Alt+R, which clicks Remove, and Enter for Yes.
timeout 30 "$hull" commit "$dir/rootfs" gui/one > /dev/null 2>&1
timeout 30 "$hull" commit "$dir/rootfs" gui/two > /dev/null 2>&1
keys "$dir" "b'\\x1bs'" "b'\\x1b[B'" "b'\\r'" "b'\\x1br'" "b'\\r'"
has "$out" 'hull tag -d gui/one' "Images ran the removal"
out=$(timeout 10 "$hull" images 2>&1)
refute "$out" 'gui/one' "Images removed the ref"
has "$out" 'gui/two' "Images kept the other"
# Push: the ref left, by Alt+U, to an address no registry answers at.
# The command is the one formed, and its refusal is shown, not lost.
keys "$dir" "b'\\x1bs'" "b'\\x1b[B'" "b'\\r'" "b'\\x1bu'" "b'127.0.0.1:1/gui/two:1'" "b'\\r'"
has "$out" 'hull push gui/two 127\.0\.0\.1:1/gui/two:1' "Push ran hull push REF IMAGE"
has "$out" 'exited [1-9]' "Push showed the refusal"
# Pull (Alt+P), to an address no registry answers at: the command formed
# and its refusal shown, as Push's.
keys "$dir" "b'\\x1bs'" "b'\\x1b[B'" "b'\\r'" "b'\\x1bp'" "b'127.0.0.1:1/gui/three:1'" "b'\\r'"
has "$out" 'hull pull 127\.0\.0\.1:1/gui/three:1' "Pull ran hull pull IMAGE"
# New Machine (Alt+N) on the ref left: New opened with the ref as its
# source, a name typed and Enter, the file written in ~/hull.
keys "$dir" "b'\\x1bs'" "b'\\x1b[B'" "b'\\r'" "b'\\x1bn'" "b'gui-fromimg'" "b'\\r'"
has "$(cat "$dir/home/hull/gui-fromimg/hull.conf" 2>&1)" '\(source "gui/two"\)' \
	"New Machine on an image makes a machine of it"

# Edit: $EDITOR on the window's terminal, the file planned again after.
# The editor is a script that renames the machine.
printf '%s\n' '(machine (hostname "gui-e0") (source "dir:./rootfs") (command "/probe"))' \
	> "$dir/e.conf"
printf '%s\n' 'sed -i s/gui-e0/gui-e1/ "$1"' > "$dir/edit.sh"
EDITOR="sh $dir/edit.sh"
export EDITOR
keys "$dir" "b'gui-e0'" "b'\\x1bOS'" -- e.conf
unset EDITOR
cases=$((cases + 1))
if ! grep -q gui-e1 "$dir/e.conf"; then
	fail "Edit ran no editor on the file" "$(cat "$dir/e.conf")"
fi
has "$out" 'gui-e1' "Edit planned the file again"

# Pools: a lease reserved in a pool of pools.conf, then released, each by
# its button's Alt+letter.
mkdir -p "$XDG_CONFIG_HOME/hull"
printf '%s\n' '(pools (gui-pool (capacity 2)))' > "$XDG_CONFIG_HOME/hull/pools.conf"
keys "$dir" "b'\\x1bp'" "b'\\x1b[B'" "b'\\r'" "b'\\x1br'"
has "$out" 'hull reserve: lease-' "Pools reserved a lease"
out=$(timeout 10 "$hull" lease ls 2>&1)
has "$out" '^lease-.* gui-pool +1 ' "the lease held in the pool"
keys "$dir" "b'\\x1bp'" "b'\\x1b[B'" "b'\\r'" "b'\\x1bl'"
out=$(timeout 10 "$hull" lease ls 2>&1)
refute "$out" 'gui-pool' "Pools released it"

# A board marked broken listed so, and put back by Fix, as hull board fix
# does it.
printf '%s\n' '(pools (gui-boards (members (board "gui-gb" (address "127.0.0.1")))))' \
	> "$XDG_CONFIG_HOME/hull/pools.conf"
mkdir -p "$XDG_DATA_HOME/hull/boards"
echo 'no answer' > "$XDG_DATA_HOME/hull/boards/gui-gb.broken"
keys "$dir" "b'\\x1bp'" "b'\\x1b[B'" "b'\\r'" "b'\\x1bf'"
has "$out" 'gui-gb +board +0 +broken' "Pools lists the broken board"
out=$(timeout 10 "$hull" board ls gui-boards 2>&1)
has "$out" '^gui-gb .* up$' "Fix put the board back"
# A pool of hosts: each place of each host listed, as hull pool ls has it.
printf '%s\n' '(pools (gui-hosts (members (host "gui-h" (address "local") (capacity 2)))))' \
	> "$XDG_CONFIG_HOME/hull/pools.conf"
keys "$dir" "b'\\x1bp'" "b'\\x1b[B'" "b'\\r'"
has "$out" 'gui-h\.1 +host +0 +free' "Pools lists a host's first place"
has "$out" 'gui-h\.2 +host +0 +free' "Pools lists a host's second place"
# Add Host and Remove change pools.conf as hull pool host and hull pool
# remove do, the rest of the file as it was: a host beside gui-h, then
# gui-h taken out by its first place, the first member listed.
keys "$dir" "b'\\x1bp'" "b'\\x1b[B'" "b'\\r'" "b'\\x1bh'" "b'gui-n'" "b'\\t'" "b'local'" "b'\\r'"
cases=$((cases + 1))
grep -q '(host "gui-n" (address "local"))' "$XDG_CONFIG_HOME/hull/pools.conf" &&
	grep -q '(host "gui-h" (address "local") (capacity 2))' "$XDG_CONFIG_HOME/hull/pools.conf" ||
	fail "Add Host did not put a host in pools.conf beside the other" \
	     "$(cat "$XDG_CONFIG_HOME/hull/pools.conf")"
keys "$dir" "b'\\x1bp'" "b'\\x1b[B'" "b'\\r'" "b'\\x1bm'" "b'\\r'"
cases=$((cases + 1))
grep -q '(host "gui-n" (address "local"))' "$XDG_CONFIG_HOME/hull/pools.conf" &&
	! grep -q '"gui-h"' "$XDG_CONFIG_HOME/hull/pools.conf" ||
	fail "Remove did not take out the host of the place chosen, and that alone" \
	     "$(cat "$XDG_CONFIG_HOME/hull/pools.conf")"
rm -f "$XDG_CONFIG_HOME/hull/pools.conf"

# Saved: the list again, with no file given.
out=$(snapshot)
has "$out" 'gui-a +stopped' "the added machine kept"

# A machine the core holds, started by the CLI and never added: listed
# beside the added one, running.
(cd "$dir" && exec timeout 120 "$hull" run -f b.conf > "$dir/run.out" 2>&1) &
run_pid=$!
tries=0
until timeout 10 "$hull" ps 2>/dev/null | grep -q 'gui-b .*running'; do
	tries=$((tries + 1))
	if [ "$tries" -gt 100 ]; then
		break
	fi
	sleep 0.1
done
out=$(snapshot)
has "$out" 'gui-b +running +chroot \(ns\)' "a core's machine listed"
has "$out" 'gui-a +stopped' "the added machine beside it"
has "$out" 'core: 1 machine' "the status counts the core's"

# Screen on a machine with none: said, from its address.
keys "$dir" "b'gui-b'" "b'\\x1b[19~'"
has "$out" 'gui-b shows no screen at 127' "Screen on a machine with none"

# Each request the window makes, against that machine.
out=$(timeout 60 "$link_test" gui-b gui-hello 2>&1)
status=$?
cases=$((cases + 1))
if [ "$status" != 0 ]; then
	fail "core_link_test exited $status" "$out"
fi
wait "$run_pid" 2>/dev/null
run_pid=

# The id rule, the spec New writes read back by hull plan, the writer's
# refusals, and the saved list.
rm -rf "${dir:?}/new"
out=$(timeout 60 "$list_test" "$hull" "$dir/new" 2>&1)
status=$?
cases=$((cases + 1))
if [ "$status" != 0 ]; then
	fail "machine_list_test exited $status" "$out"
fi

# Two machines on a wire of hull's: the Network tab lists the wire's
# ports, and Link Down sets the selected machine's link, as hull segment
# does.
(cd "$dir" && exec timeout 500 "$hull" run -f d.conf > "$dir/wire.out" 2>&1) &
run_pid=$!
tries=0
until [ "$(timeout 10 "$hull" ps 2>/dev/null | grep -c 'gui-d. .*running')" = 2 ]; do
	tries=$((tries + 1))
	if [ "$tries" -gt 100 ]; then
		break
	fi
	sleep 0.1
done
# The row is chosen by typing its name, the list's own search.
keys "$dir" "b'gui-db'" "b'\\x1bn'" "b'\\x1bw'" -- d.conf
has "$out" 'gui-wire gui-da out' "the Network tab lists the wire's ports"
has "$out" "gui-db on gui-wire: impair done" "Link Down sets the link"
# Capture gui-db's way in, inject three frames of the switch's own toward
# it, and stop the capture: the file holds them as pcap, and the port
# counts them injected. Each verb is chosen by typing its name's start
# into the Action box, "inj" as "i" finds impair first.
rm -f "${dir:?}/wire.pcap"
keys "$dir" "b'gui-db'" "b'\x1bn'" "b'\x1bt'" "b'c'" "b'\x1by'" "b'i'" \
	"b'\x1br'" "b'wire.pcap'" "b'\x1ba'" \
	"b'\x1bt'" "b'inj'" "b'\x1br'" "b'size=60 count=3'" "b'\x1ba'" \
	"b'\x1bt'" "b'c'" "b'\x1bl'" -- d.conf
has "$out" "gui-db on gui-wire: capture done" "Apply starts a capture"
cases=$((cases + 1))
magic=$(od -An -tx1 -N4 "$dir/wire.pcap" 2>/dev/null | tr -d ' ')
frames=$(($(wc -c < "$dir/wire.pcap" 2>/dev/null || echo 0)))
if [ "$magic" != "4d3cb2a1" ] || [ "$frames" -lt $((24 + 3 * (16 + 60))) ]; then
	fail "the capture holds the three injected frames" "magic $magic, $frames bytes"
fi
out=$(timeout 10 "$hull" segment gui-wire 2>&1)
has "$out" 'gui-db +in .*injected=3' "inject puts three frames toward gui-db"
# Tamper, typed into the Action box as the others: its words, a rule
# dropping every frame, set on gui-db's way as hull segment tamper does.
keys "$dir" "b'gui-db'" "b'\\x1bn'" "b'\\x1bt'" "b't'" "b'\\x1br'" "b'drop=1'" "b'\\x1ba'" -- d.conf
has "$out" "gui-db on gui-wire: tamper done" "Apply sets a tamper rule"

# Commit to Image: F6 on gui-da and Enter on the ref offered, its name
# and the time; the store then holds gui-da's tree under it.
keys "$dir" "b'gui-da'" "b'\\x1b[17~'" "b'\\r'" -- d.conf
has "$out" 'gui-da committed as gui-da/[0-9]{8}-[0-9]{6}' "F6 commits the machine"
out=$(timeout 10 "$hull" images 2>&1)
has "$out" 'gui-da/[0-9]{8}-[0-9]{6}' "the store holds the commit"
# The run actions on a running machine, by keys, as VirtualBox's Pause
# and Resume: Ctrl+P pauses gui-da, which the core then lists paused;
# Ctrl+R resumes it.
keys "$dir" "b'gui-da'" "b'\\x10'" -- d.conf
has "$out" 'gui-da paused' "Ctrl+P pauses the machine"
has "$(timeout 10 "$hull" ps 2>&1)" 'gui-da .*paused' "the core holds it paused"
keys "$dir" "b'gui-da'" "b'\\x12'" -- d.conf
has "$out" 'gui-da resumed' "Ctrl+R resumes it"
has "$(timeout 10 "$hull" ps 2>&1)" 'gui-da .*running' "the core runs it again"
# Usage (Alt+U): its CPU time and resident memory, from the core's stats.
keys "$dir" "b'gui-da'" "b'\\x1bu'" -- d.conf
has "$out" 'CPU +[0-9]+\.[0-9]+ s' "the Usage tab says the CPU time"
has "$out" 'Memory +[0-9.]+ [KMGT]?i?B \([0-9]+ bytes\) resident' "and the memory, readable and exact"
# Output (Alt+O): the core's log of a machine started outside the window,
# followed.
keys "$dir" "b'gui-da'" "b'\\x1bo'" -- d.conf
has "$out" 'tick=[0-9]+' "the Output tab follows the machine's log"
# The list's own menu by key, Shift+F10: the selected machine's actions,
# Clone among them, which no other menu open here shows.
keys "$dir" "b'gui-da'" "b'\\x1b[21;2~'" -- d.conf
has "$out" 'Clone\.\.\.' "the list's menu holds the machine's actions"
# Terminal (F7): a shell in the machine on the window's own terminal,
# the window back when it exits.
if [ -n "$busybox" ]; then
	keys "$dir" "b'gui-da'" "b'\\x1b[18~'" "b'echo inside-\$((6*7))\\r'" "b'exit\\r'" -- d.conf
	has "$out" 'inside-42' "F7 opens a shell in the machine"
else
	printf 'gui: Terminal not tried: no busybox for the shell\n'
fi
# Power Off from the list's menu, the second action enabled on a
# running chroot machine, after Stop: the core told to kill gui-db.
keys "$dir" "b'gui-db'" "b'\\x1b[21;2~'" "b'\\x1b[B'" "b'\\x1b[B'" "b'\\r'" -- d.conf
has "$out" 'gui-db powered off' "Power Off kills the machine"
timeout 30 "$hull" stop gui-da > /dev/null 2>&1
timeout 30 "$hull" stop gui-db > /dev/null 2>&1
wait "$run_pid" 2>/dev/null
run_pid=

# Change Medium on a pc machine, where qemu is here: a floppy of one
# sector that spins, F9, the drive offered (floppy), and a second image;
# then F9 again with no image, taking it out.
if command -v qemu-system-i386 > /dev/null 2>&1; then
	for img in spin.img swap.img; do
		truncate -s 0 "$dir/$img"
		truncate -s 1440K "$dir/$img"
		printf '\353\376' | dd of="$dir/$img" conv=notrunc status=none
		printf '\125\252' | dd of="$dir/$img" bs=1 seek=510 conv=notrunc status=none
	done
	printf '%s\n' '(machine (hostname "gui-pc") (backend pc) (source "media:floppy") (stop_grace "60s")' \
		'  (media (medium (type floppy) (source "image:./spin.img"))))' > "$dir/pc.conf"
	(cd "$dir" && exec timeout 120 "$hull" run -f pc.conf > "$dir/pc.out" 2>&1) &
	run_pid=$!
	tries=0
	until timeout 10 "$hull" ps 2>/dev/null | grep -q 'gui-pc .*running'; do
		tries=$((tries + 1))
		if [ "$tries" -gt 100 ]; then
			break
		fi
		sleep 0.1
	done
	keys "$dir" "b'gui-pc'" "b'\\x1b[20~'" "b'\\r'" "b'swap.img'" "b'\\r'" -- pc.conf
	has "$out" "gui-pc's floppy holds $dir/swap.img" "F9 swaps the floppy"
	keys "$dir" "b'gui-pc'" "b'\\x1b[20~'" "b'\\r'" "b'\\r'" -- pc.conf
	has "$out" "gui-pc's floppy taken out" "F9 with no image takes it out"
	# F12, its screen kept: the name offered taken, a PNG made.
	keys "$dir" "b'gui-pc'" "b'\\x1b[24~'" "b'\\r'" -- pc.conf
	has "$out" "gui-pc's screen is in $dir/gui-pc-screen.png" "F12 takes a screenshot"
	cases=$((cases + 1))
	[ "$(od -An -tx1 -N4 "$dir/gui-pc-screen.png" 2>/dev/null | tr -d ' ')" = 89504e47 ] ||
		fail "F12's screenshot is not a PNG"
	# Insert Ctrl-Alt-Del (Ctrl+Alt+End, as VirtualBox's Host+Del): the
	# chord sent to the PC by hull key, said once qemu took it.
	keys "$dir" "b'gui-pc'" "b'\\x1b[1;7F'" -- pc.conf
	has "$out" 'Ctrl-Alt-Del pressed on gui-pc' "Ctrl+Alt+End presses Ctrl-Alt-Del"
	# Stop (Ctrl+T) on a guest spinning in its boot sector, which never
	# acts on the power button: after a moment the window says it is
	# still stopping and offers Power Off, which Enter takes -- the
	# machine stopped well inside its minute's grace, which only Power Off
	# could do.
	keys "$dir" "b'gui-pc'" "b'\\x14'" "b''" "b'\\r'" -- pc.conf
	has "$out" 'is still stopping: its guest has' "Stop says it waits on the guest"
	has "$out" 'gui-pc +(stopped|exited) +qemu-pc' "and Power Off, offered, ends it"
	timeout 70 "$hull" stop gui-pc > /dev/null 2>&1
	wait "$run_pid" 2>/dev/null
	run_pid=
else
	printf 'gui_test: no qemu-system-i386, Change Medium not tried\n'
fi

# Snapshots (F2) of a running pc, its memory with its disk: a boot sector
# spinning on a qcow2 under (mutable direct), its row chosen by typing,
# Tab to Take, Space and Enter; its file then lists the snapshot.
if command -v qemu-system-x86_64 > /dev/null && command -v qemu-img > /dev/null; then
	truncate -s 1M "$dir/live.img"
	printf '\353\376' | dd of="$dir/live.img" conv=notrunc status=none
	printf '\125\252' | dd of="$dir/live.img" bs=1 seek=510 conv=notrunc status=none
	qemu-img convert -O qcow2 "$dir/live.img" "$dir/live.qcow2"
	printf '%s\n' '(machine (hostname "gui-live") (backend pc) (source "media:disk") (mutable direct)' \
		'  (stop_grace "1s") (media (medium (type disk) (source "image:./live.qcow2"))))' > "$dir/live.conf"
	(cd "$dir" && exec timeout 120 "$hull" run -f live.conf > "$dir/live.out" 2>&1) &
	run_pid=$!
	tries=0
	until timeout 10 "$hull" ps 2>/dev/null | grep -q 'gui-live .*running'; do
		tries=$((tries + 1))
		if [ "$tries" -gt 100 ]; then
			break
		fi
		sleep 0.1
	done
	keys "$dir" "b'gui-live'" "b'\\x1bOQ'" "b'\\t'" "b' '" "b'\\r'" "b'\\x1b'" -- live.conf
	has "$("$hull" snapshot ls "$dir/live.conf" 2>&1)" '^[0-9]{4}-[0-9]{2}-[0-9]{2}-[0-9]{4}	' \
		"Snapshots took one of the running machine"
	# Save State (F11): its memory kept as hull-saved, the machine off.
	keys "$dir" "b'gui-live'" "b'\\x1b[23~'" "b''" -- live.conf
	has "$("$hull" snapshot ls "$dir/live.conf" 2>&1)" '^hull-saved	' "Save State kept the machine's state"
	has "$out" 'gui-live saved' "and said so"
	timeout 30 "$hull" stop gui-live > /dev/null 2>&1
	wait "$run_pid" 2>/dev/null
	# Its row then saved, as VirtualBox lists a saved machine, until
	# Start resumes it.
	keys "$dir" "b''" -- live.conf
	has "$out" 'gui-live +saved +' "a saved machine listed so"
	# and its Settings not offered: its state resumes into the hardware it
	# was saved from. F3 opens nothing, the file as it was.
	cp "$dir/live.conf" "$dir/live.orig"
	keys "$dir" "b''" "b'\\x1bOR'" "b'\\x1b[B'" "b'\\r'" -- live.conf
	cases=$((cases + 1))
	cmp -s "$dir/live.conf" "$dir/live.orig" || fail "Settings changed a saved machine" "$(cat "$dir/live.conf")"
	rm -f "$dir/live.orig"
	run_pid=
	rm -f "$dir/live.img" "$dir/live.qcow2" "$dir/live.conf" "$dir/live.out"
fi

# A machine put in a folder of ~/hull by hand -- copied, or imported by
# the CLI -- is listed when the window opens, nobody having added it.
mkdir -p "$dir/home/hull/gui-found"
printf '%s\n' '(machine (hostname "gui-found") (source "dir:../../../rootfs") (command "/probe"))' \
	> "$dir/home/hull/gui-found/hull.conf"
out=$(snapshot)
has "$out" 'gui-found +stopped +chroot' "a machine in ~/hull listed unasked"

# The Screen tab, pictured on a real X server, Xvfb's: a pc of (display
# local) booting a blank disk, SeaBIOS's text in it -- the grey of VGA
# text, which Qt's minimal platform painted white -- its row the only one,
# the list and home being the case's own and the row chosen by its id,
# the core still listing earlier cases' machines.
if command -v xvfb-run > /dev/null && command -v qemu-system-x86_64 > /dev/null &&
   python3 -I -c 'import PIL' 2> /dev/null; then
	truncate -s 1M "$dir/blank.img"
	printf '(machine (hostname "gui-scr") (backend pc) (source "media:disk") (display local) %s)\n' \
		'(media (medium (type disk) (source "image:./blank.img")))' > "$dir/scr.conf"
	(cd "$dir" && exec timeout 120 "$hull" run -f scr.conf > "$dir/scr.out" 2>&1) &
	scr_pid=$!
	tries=0
	until timeout 10 "$hull" ps 2>/dev/null | grep -q 'gui-scr .*running' || [ "$tries" -ge 30 ]; do
		tries=$((tries + 1))
		sleep 1
	done
	sleep 6
	mkdir -p "$dir/scr-config" "$dir/scr-home"
	(cd "$dir" && HOME=$dir/scr-home XDG_CONFIG_HOME=$dir/scr-config timeout 60 \
		xvfb-run -a -s '-screen 0 1280x800x24' env QT_QPA_PLATFORM=xcb \
		"$gui" --hull "$hull" --gui --select gui-scr --tab Screen --picture "$dir/scr.png" \
		> /dev/null 2>&1)
	grey=$(python3 -I -c 'import sys
from PIL import Image
print(sum(1 for p in Image.open(sys.argv[1]).convert("RGB").getdata() if p == (168, 168, 168)))' \
		"$dir/scr.png" 2>&1)
	cases=$((cases + 1))
	[ "$grey" -gt 200 ] 2>/dev/null ||
		fail "the Screen tab under Xvfb shows no SeaBIOS text (grey pixels: $grey)" "$(cat "$dir/scr.out")"
	timeout 30 "$hull" stop gui-scr > /dev/null 2>&1
	wait "$scr_pid" 2>/dev/null
	rm -rf "${dir:?}/scr-config" "${dir:?}/scr-home" "${dir:?}/blank.img" "${dir:?}/scr.conf" \
		"${dir:?}/scr.out" "${dir:?}/scr.png"
	# A screen by VNC alone, as a Cuttlefish phone's is: the same pc
	# under (display vnc), its D-Bus display's link taken away, drawn in
	# the Screen tab by hull-gui's own VNC client.
	truncate -s 1M "$dir/blank.img"
	printf '(machine (hostname "gui-vnc") (backend pc) (source "media:disk") (display vnc) %s)\n' \
		'(media (medium (type disk) (source "image:./blank.img")))' > "$dir/vnc.conf"
	(cd "$dir" && exec timeout 120 "$hull" run -f vnc.conf > "$dir/vnc.out" 2>&1) &
	vnc_pid=$!
	tries=0
	until timeout 10 "$hull" ps 2>/dev/null | grep -q 'gui-vnc .*running' || [ "$tries" -ge 30 ]; do
		tries=$((tries + 1))
		sleep 1
	done
	sleep 6
	vnc_address=$(timeout 10 "$hull" ps 2>/dev/null | awk '$1 == "gui-vnc" { print $2 }')
	rm -f "$XDG_RUNTIME_DIR/hull/display/$vnc_address"
	mkdir -p "$dir/scr-config" "$dir/scr-home"
	(cd "$dir" && HOME=$dir/scr-home XDG_CONFIG_HOME=$dir/scr-config timeout 60 \
		xvfb-run -a -s '-screen 0 1280x800x24' env QT_QPA_PLATFORM=xcb \
		"$gui" --hull "$hull" --gui --select gui-vnc --tab Screen --picture "$dir/vnc.png" \
		> /dev/null 2>&1)
	grey=$(python3 -I -c 'import sys
from PIL import Image
print(sum(1 for p in Image.open(sys.argv[1]).convert("RGB").getdata() if p == (168, 168, 168)))' \
		"$dir/vnc.png" 2>&1)
	cases=$((cases + 1))
	[ "$grey" -gt 200 ] 2>/dev/null ||
		fail "the Screen tab by VNC shows no SeaBIOS text (grey pixels: $grey)" "$(cat "$dir/vnc.out")"
	timeout 30 "$hull" stop gui-vnc > /dev/null 2>&1
	wait "$vnc_pid" 2>/dev/null
	rm -rf "${dir:?}/scr-config" "${dir:?}/scr-home" "${dir:?}/blank.img" "${dir:?}/vnc.conf" \
		"${dir:?}/vnc.out" "${dir:?}/vnc.png"
else
	printf 'gui_test: no xvfb-run, qemu-system-x86_64 or PIL, the Screen tab not pictured\n'
fi

# On a desktop, the paths qtty never takes (test/gui_desktop.sh): a
# double-click and a right-click on the row by xdotool's mouse, Terminal
# starting $TERMINAL, Edit handing the file to xdg-open, Add by the
# desktop's file dialog -- each line of its output a case.
if command -v xvfb-run > /dev/null && command -v xdotool > /dev/null &&
   command -v import > /dev/null && python3 -I -c 'import PIL' 2> /dev/null; then
	printf '%s\n' '(machine (hostname "gui-dsk") (source "dir:./rootfs") (command "/probe" "ticks" "3000"))' \
		> "$dir/dsk.conf"
	timeout 300 xvfb-run -a -s '-screen 0 1280x800x24' \
		sh "$here/gui_desktop.sh" "$hull" "$gui" "$dir" gui-dsk "$dir/dsk.conf" "$dir/dsk.out" \
		> /dev/null 2>&1
	# Each line a driver wrote a case, and a driver that wrote none one too.
	count_lines() {
		cases=$((cases + 1))
		[ -s "$1" ] || fail "$2 said nothing" ""
		while IFS= read -r line; do
			case $line in
			ok\ *) cases=$((cases + 1)) ;;
			*) cases=$((cases + 1)); fail "desktop: ${line#FAIL }" "" ;;
			esac
		done < "$1"
	}
	count_lines "$dir/dsk.out" gui_desktop.sh
	rm -f "$dir/dsk.conf" "$dir/dsk.out"
	# The Screen tab and its window (test/gui_screen.sh): a pc of (display
	# local) booting test/key_boot.asm, which spells on COM1 the keys it
	# was typed -- so whether a key was the guest's or the manager's is
	# read from the guest, Right Ctrl, a captured Ctrl+P and Detach among
	# them.
	if command -v nasm > /dev/null && command -v qemu-system-i386 > /dev/null; then
		nasm -f bin -o "$dir/key.bin" "$here/key_boot.asm" && truncate -s 1440K "$dir/key.bin"
		printf '%s\n' '(machine (hostname "gui-key") (backend pc) (source "media:floppy") (display local)' \
			'  (stop_grace "1s") (media (medium (type floppy) (source "image:./key.bin"))))' \
			> "$dir/key.conf"
		(cd "$dir" && exec timeout 300 "$hull" run -f key.conf > "$dir/key.out" 2>&1) &
		key_pid=$!
		tries=0
		until grep -q ready-to-type "$dir/key.out" 2> /dev/null || [ "$tries" -ge 60 ]; do
			tries=$((tries + 1))
			sleep 1
		done
		timeout 300 xvfb-run -a -s '-screen 0 1280x800x24' \
			sh "$here/gui_screen.sh" "$hull" "$gui" "$dir" gui-key "$dir/key.conf" "$dir/key.out" \
			"$dir/key.res" > /dev/null 2>&1
		count_lines "$dir/key.res" gui_screen.sh
		# A failure says what the machine's run said, its COM1 among it.
		if grep -q '^FAIL' "$dir/key.res" 2> /dev/null; then
			printf 'gui_test: gui-key ran as: %s\n' "$(timeout 10 "$hull" ps 2>&1 | grep gui-key)"
			sed 's/^/    gui-key: /' "$dir/key.out"
		fi
		timeout 30 "$hull" stop gui-key > /dev/null 2>&1
		wait "$key_pid" 2> /dev/null
		rm -f "$dir/key.conf" "$dir/key.out" "$dir/key.res"
		# Keys by VNC: the same guest under (display vnc), its D-Bus
		# display's link taken away, typed into hull-gui's VNC view after a
		# click gives it the keyboard; COM1 says what the guest read.
		printf '%s\n' '(machine (hostname "gui-vkey") (backend pc) (source "media:floppy") (display vnc)' \
			'  (stop_grace "1s") (media (medium (type floppy) (source "image:./key.bin"))))' \
			> "$dir/vkey.conf"
		(cd "$dir" && exec timeout 300 "$hull" run -f vkey.conf > "$dir/vkey.out" 2>&1) &
		vkey_pid=$!
		tries=0
		until grep -q ready-to-type "$dir/vkey.out" 2> /dev/null || [ "$tries" -ge 60 ]; do
			tries=$((tries + 1))
			sleep 1
		done
		vkey_address=$(timeout 10 "$hull" ps 2>/dev/null | awk '$1 == "gui-vkey" { print $2 }')
		rm -f "$XDG_RUNTIME_DIR/hull/display/$vkey_address"
		cat > "$dir/vkey.sh" <<'VKEY'
#!/bin/sh
# inside xvfb-run: the Screen tab by VNC, a click in it, "hi" and Enter.
gui=$1 hull=$2 dir=$3
export HOME="$dir/vkey-home" XDG_CONFIG_HOME="$dir/vkey-config" QT_QPA_PLATFORM=xcb
mkdir -p "$HOME" "$XDG_CONFIG_HOME"
timeout 90 "$gui" --hull "$hull" --gui --select gui-vkey --tab Screen > "$dir/vkey-gui.log" 2>&1 &
pid=$!
sleep 6
w=$(xdotool search --sync --limit 1 --name '^hull$')
xdotool windowmove "$w" 0 0 windowsize "$w" 900 560
sleep 3
xdotool mousemove 560 330 click 1
sleep 1
xdotool type --delay 120 'hi'
xdotool key Return
sleep 4
kill "$pid"
VKEY
		timeout 150 xvfb-run -a -s '-screen 0 1280x800x24' sh "$dir/vkey.sh" "$gui" "$hull" "$dir" \
			> /dev/null 2>&1
		cases=$((cases + 1))
		grep -q 'typed=hi' "$dir/vkey.out" 2> /dev/null ||
			fail "keys typed in the Screen tab by VNC reach the guest" \
				"$(grep typed= "$dir/vkey.out" | cat -v; cat "$dir/vkey-gui.log" 2>/dev/null)"
		timeout 30 "$hull" stop gui-vkey > /dev/null 2>&1
		wait "$vkey_pid" 2> /dev/null
		rm -rf "${dir:?}/key.bin" "${dir:?}/vkey.conf" "${dir:?}/vkey.out" "${dir:?}/vkey.sh" \
			"${dir:?}/vkey-gui.log" "${dir:?}/vkey-home" "${dir:?}/vkey-config"
	else
		printf 'gui_test: no nasm or qemu-system-i386, the Screen tab not tried on a desktop\n'
	fi
	# The mouse in the Screen tab (test/gui_mouse.sh): relative, a pc of
	# (pointer ps2) booting test/mouse_boot.asm, each PS/2 packet on its
	# COM1; absolute, a vm's virtio tablet read from its /dev/input --
	# what each guest received, not what the window meant to send.
	if command -v nasm > /dev/null && command -v qemu-system-i386 > /dev/null; then
		nasm -f bin -o "$dir/mouse.bin" "$here/mouse_boot.asm" && truncate -s 1440K "$dir/mouse.bin"
		printf '%s\n' '(machine (hostname "gui-mouse") (backend pc) (source "media:floppy") (display local)' \
			'  (stop_grace "1s") (media (medium (type floppy) (source "image:./mouse.bin")))' \
			'  (tuning (pc (pointer ps2))))' > "$dir/mouse.conf"
		(cd "$dir" && exec timeout 300 "$hull" run -f mouse.conf > "$dir/mouse.out" 2>&1) &
		mouse_pid=$!
		vm_args=
		if [ -n "$busybox" ] && [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
			# A root of its own: busybox, the libraries it links, and the
			# directories a vm's agent mounts /proc and the rest on --
			# the shared rootfs has none, and its /proc read nothing.
			rm -rf "${dir:?}/tablet-root"
			mkdir -p "$dir/tablet-root/bin" "$dir/tablet-root/proc" "$dir/tablet-root/sys" \
				"$dir/tablet-root/dev" "$dir/tablet-root/tmp"
			cp "$busybox" "$dir/tablet-root/bin/busybox"
			ln -s busybox "$dir/tablet-root/bin/sh"
			for lib in $(ldd "$busybox" | sed -n 's/.*=> \(\/[^ ]*\) .*/\1/p; s/^[[:space:]]*\(\/[^ ]*\) .*/\1/p'); do
				mkdir -p "$dir/tablet-root$(dirname "$lib")"
				cp -L "$lib" "$dir/tablet-root$lib"
			done
			printf '%s\n' '(machine (hostname "gui-tablet") (backend vm) (source "dir:./tablet-root")' \
				'  (mutable overlay) (display local) (command "/bin/busybox" "sleep" "300"))' \
				> "$dir/tablet.conf"
			(cd "$dir" && exec timeout 300 "$hull" run -f tablet.conf > "$dir/tablet.out" 2>&1) &
			tablet_pid=$!
			vm_args="gui-tablet $dir/tablet.conf"
		else
			printf 'gui_test: no busybox or /dev/kvm, the tablet not tried\n'
		fi
		tries=0
		until { grep -q mouse-ready "$dir/mouse.out" 2> /dev/null &&
		        { [ -z "$vm_args" ] || timeout 10 "$hull" ps 2> /dev/null | grep -q 'gui-tablet .*running'; }; } ||
		      [ "$tries" -ge 90 ]; do
			tries=$((tries + 1))
			sleep 1
		done
		# The vm's agent and its input devices a moment after it runs.
		sleep 5
		# shellcheck disable=SC2086 # vm_args is two words or none
		timeout 300 xvfb-run -a -s '-screen 0 1280x800x24' \
			sh "$here/gui_mouse.sh" "$hull" "$gui" "$dir" "$dir/mouse.res" \
			gui-mouse "$dir/mouse.conf" "$dir/mouse.out" $vm_args > /dev/null 2>&1
		count_lines "$dir/mouse.res" gui_mouse.sh
		if grep -q '^FAIL' "$dir/mouse.res" 2> /dev/null; then
			sed 's/^/    gui-mouse: /' "$dir/mouse.out"
			[ -n "$vm_args" ] && sed 's/^/    gui-tablet: /' "$dir/tablet.out"
		fi
		timeout 30 "$hull" stop gui-mouse > /dev/null 2>&1
		wait "$mouse_pid" 2> /dev/null
		if [ -n "$vm_args" ]; then
			timeout 30 "$hull" stop gui-tablet > /dev/null 2>&1
			wait "$tablet_pid" 2> /dev/null
		fi
		rm -f "$dir/mouse.bin" "$dir/mouse.conf" "$dir/mouse.out" "$dir/mouse.res" \
			"$dir/tablet.conf" "$dir/tablet.out"
		rm -rf "${dir:?}/tablet-root"
	fi
	# The icon theme TDE's kdeglobals names, which Qt does not read: a home
	# naming oxygen draws a toolbar unlike one with no kdeglobals, whose
	# icons come from crystalsvg, the first installed that draws.
	if [ -d /usr/share/icons/oxygen ] && [ -d /opt/trinity/share/icons/crystalsvg ]; then
		mkdir -p "$dir/ic-a/.trinity/share/config" "$dir/ic-b"
		printf '[Icons]\nTheme=oxygen\n' > "$dir/ic-a/.trinity/share/config/kdeglobals"
		for h in ic-a ic-b; do
			HOME=$dir/$h TDEHOME=$dir/$h/.trinity XDG_CONFIG_HOME=$dir/$h/config XDG_CURRENT_DESKTOP=TDE HULL_THEME=light \
				timeout 60 xvfb-run -a -s '-screen 0 1280x800x24' env QT_QPA_PLATFORM=xcb \
				"$gui" --hull "$hull" --gui --picture "$dir/$h.png" > /dev/null 2>&1
		done
		differ=$(python3 -I -c 'import sys
from PIL import Image, ImageChops
a, b = (Image.open(f).convert("RGB").crop((0, 22, 470, 82)) for f in sys.argv[1:3])
print(sum(1 for p in ImageChops.difference(a, b).getdata() if p != (0, 0, 0)))' \
			"$dir/ic-a.png" "$dir/ic-b.png" 2>&1)
		cases=$((cases + 1))
		[ "$differ" -gt 500 ] 2> /dev/null ||
			fail "the icon theme kdeglobals names is not followed (pixels differing: $differ)" ""
		rm -rf "${dir:?}/ic-a" "${dir:?}/ic-b" "${dir:?}/ic-a.png" "${dir:?}/ic-b.png"
	fi
else
	printf 'gui_test: no xvfb-run, xdotool, import or PIL, the desktop not tried\n'
fi

rm -rf "${dir:?}/config" "${dir:?}/new" "${dir:?}/newm" "${dir:?}/data" "${dir:?}/screen.txt" \
	"${dir:?}/wire.pcap" "${dir:?}/spin.img" "${dir:?}/swap.img" "${dir:?}/pc.conf" \
	"${dir:?}/pc.out" "${dir:?}/gui-pc-screen.png" "${dir:?}/add.conf" "${dir:?}/dsk-home"
# The shell's files by the names copied; their directories after, each
# only where it is empty.
for f in $shell_files; do
	rm -f "$f"
	rmdir -p --ignore-fail-on-non-empty "$(dirname "$f")" 2> /dev/null
done
printf 'gui_test: %d cases, %d failed\n' "$((cases))" "$failures"
[ "$failures" = 0 ]
