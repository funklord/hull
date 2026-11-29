#!/bin/sh
# virtualbox_test.sh -- the virtualbox engine (project.md section 12,
# phase 2): a machine under VBoxHeadless inside a qemu vm, as the user.
# Not part of `make check`, which needs no KVM and fetches nothing:
# `make check-virtualbox` runs it, and it needs VirtualBox's pinned
# package fetched (`hull virtualbox fetch`, 110 MB) and the host's
# vboxdrv.ko for this kernel. It says so and exits 1 where they are not.
#
# Its arguments are build/hull and the static probe. Each machine takes
# over a minute, booting nested, so there are few of them. What it starts
# is under `timeout`, a machine goes with its `hull run`, and the core is
# the test's own, whose idle clock is a second.

set -u

hull=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
probe=$2
dir=${BUILD_DIR:?}/test/virtualbox
XDG_RUNTIME_DIR=$(cd "${BUILD_DIR:?}" && pwd)/test/run
export XDG_RUNTIME_DIR
export HULL_CORE_IDLE=1
mkdir -p "$XDG_RUNTIME_DIR" "$dir/rootfs/proc" "$dir/rootfs/dev" "$dir/rootfs/sys" \
	"$dir/rootfs/srv" "$dir/rootfs/etc" "$dir/rootfs/run"
chmod 700 "$XDG_RUNTIME_DIR"
root=$(cd "$dir" && pwd)
cp "$probe" "$root/rootfs/probe"
printf 'from the directory\n' > "$root/rootfs/etc/flip"
cases=0
failures=0
# A cache of the test's own, each of the user's fetched things linked into
# it but VirtualBox's runs: what the suite's machines leave there is its
# own to count, beside a VirtualBox machine of the user's running.
users_cache=${XDG_CACHE_HOME:-$HOME/.cache}
version=$(sed -n 's/^#define HULL_VBOX_VERSION "\(.*\)"/\1/p' engine/vbox.h)
rm -rf -- "${root:?}/cache"
mkdir -p "$root/cache/hull"
for entry in "$users_cache"/hull/*; do
	case $entry in
	*/virtualbox-"$version"-run|*/hull/\*) ;;
	*) ln -s "$entry" "$root/cache/hull/" ;;
	esac
done
XDG_CACHE_HOME=$root/cache
export XDG_CACHE_HOME
work=$XDG_CACHE_HOME/hull/virtualbox-$version

fail() {
	failures=$((failures + 1))
	printf 'FAIL: %s\n' "$1"
	printf '%s\n' "$2" | sed 's/^/    /'
}

if [ ! -x "$work/usr/lib/virtualbox/VBoxHeadless" ]; then
	printf 'virtualbox: nothing fetched: `hull virtualbox fetch` downloads it\n'
	exit 1
fi
if [ ! -r "/lib/modules/$(uname -r)/misc/vboxdrv.ko" ]; then
	printf 'virtualbox: no vboxdrv.ko for this kernel\n'
	exit 1
fi

# conf NAME ENTRIES...: a machine on the rootfs, its id NAME.
conf() {
	name=$1
	shift
	mkdir -p "$root/$name"
	printf '(machine (source "dir:%s/rootfs") (mutable overlay) %s)\n' "$root" "$*" \
		> "$root/$name/hull.conf"
}

# Nothing of a machine left: no helper, no outer vm, whose every process
# names the work directory, and no work directory.
left() {
	sleep 3
	ps -eo pid=,args= | grep -F "$work-run/" | grep -v grep
	ls -A "$work-run" 2>/dev/null
	ls -d "$XDG_RUNTIME_DIR"/vbox-pc-* 2>/dev/null
}

# --- at plan ---------------------------------------------------------------

conf keep '(backend virtualbox) (on_disconnect keep) (command "/probe" "say" "x")'
cases=$((cases + 1))
out=$("$hull" plan -f "$root/keep/hull.conf" 2>&1)
[ $? -ne 0 ] && printf '%s\n' "$out" | grep -q 'on_disconnect.keep: rejected: a UART' ||
	fail 'a kept machine was not refused at plan' "$out"

conf vol '(backend virtualbox) (volumes (volume (layers "dir:/tmp") (guest "/t")))' \
	'(command "/probe" "say" "x")'
cases=$((cases + 1))
out=$("$hull" plan -f "$root/vol/hull.conf" 2>&1)
[ $? -ne 0 ] && printf '%s\n' "$out" | grep -q 'volumes.layers: rejected' ||
	fail 'a layered volume was not refused at plan' "$out"

# Nothing fetched: refused at once, naming the command.
conf bare '(backend virtualbox) (network none) (command "/probe" "say" "x")'
cases=$((cases + 1))
mkdir -p "$root/nocache" "$root/noruntime"
chmod 700 "$root/noruntime"
out=$(XDG_RUNTIME_DIR=$root/noruntime XDG_CACHE_HOME=$root/nocache \
	timeout 30 "$hull" run -f "$root/bare/hull.conf" 2>&1)
got=$?
[ "$got" -ne 0 ] && [ "$got" -ne 124 ] && printf '%s\n' "$out" | grep -q 'hull virtualbox fetch' ||
	fail "with nothing fetched, a run exited $got" "$out"

# --- one file, two engines --------------------------------------------------

# The file names no backend: the machine's own lines are the same on
# qemu and on VirtualBox, and its exit status, and it reaches the host's
# network by VirtualBox's NAT through the outer vm's passt.
listen=$(hostname -I | cut -d' ' -f1)
port=$(python3 -c '
import socket
s = socket.socket()
s.bind(("127.0.0.1", 0))
print(s.getsockname()[1])')
timeout 200 python3 -c '
import socket, sys
s = socket.socket()
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind((sys.argv[1], int(sys.argv[2])))
s.listen(4)
while True:
	c, _ = s.accept()
	c.sendall(b"from the host\n")
	c.close()' "$listen" "$port" &
server=$!
mkdir -p "$root/data" "$root/seen"
printf 'from the host\n' > "$root/seen/in"
conf flip '(hostname "flip") (workdir "/srv") (env (WHO "flip")) (memory "256M")' \
	"(volumes (volume (host \"$root/data\") (guest \"/data\"))" \
	"(volume (host \"$root/seen\") (guest \"/seen\") (mode ro)))" \
	"(command \"/probe\" \"env\" \"WHO\" \"cwd\" \"host\" \"read\" \"/etc/flip\"" \
	'"write" "/srv/flipped" "read" "/srv/flipped" "write" "/data/out" "read" "/seen/in"' \
	'"write" "/seen/nope"' \
	"\"dial\" \"$listen\" \"$port\" \"exit\" \"7\")"
lines() {
	grep -v '^hull: \|: emulated: \|^\S*hull.conf' "$1" | sed "s/$listen:$port/HOST/"
}
for backend in vm virtualbox; do
	cases=$((cases + 1))
	rm -f "$root/data/out"
	(cd / && timeout -k 2 200 "$hull" run -f "$root/flip/hull.conf" --backend "$backend" \
		> "$root/$backend.out" 2>&1)
	got=$?
	[ "$got" = 7 ] || fail "$backend: the file exited $got" "$(cat "$root/$backend.out")"
	cases=$((cases + 1))
	[ -e "$root/data/out" ] && [ -O "$root/data/out" ] && [ ! -e "$root/seen/nope" ] ||
		fail "$backend: a volume's write did not land as the user's, or a read-only one took it" \
			"$(ls -la "$root/data" "$root/seen" 2>&1)"
done
kill "$server" 2>/dev/null
wait "$server" 2>/dev/null
cases=$((cases + 1))
lines "$root/vm.out" > "$root/vm.lines"
lines "$root/virtualbox.out" > "$root/virtualbox.lines"
[ -s "$root/vm.lines" ] && grep -q 'from the host' "$root/virtualbox.lines" &&
	cmp -s "$root/vm.lines" "$root/virtualbox.lines" ||
	fail 'the two engines said different things' \
		"$(diff "$root/vm.lines" "$root/virtualbox.lines" 2>&1; cat "$root/virtualbox.out")"

# --- a segment ----------------------------------------------------------------

# Appendix D's segments on VirtualBox: a virtio card after the NAT's,
# tunnelled to the core's switch through the outer vm. A qemu vm hears,
# a VirtualBox one shouts and is answered, its own MAC the source the
# hearer is given. The hearer listens over and over, VirtualBox's boot
# being a minute and more nested.
wire="vbwire-$$"
conf hearer "(backend vm) (hostname \"hearer\") (memory \"256M\") (segments \"$wire\")" \
	'(command "/probe" "link" "eth1" "hear" "eth1" "hear" "eth1" "hear" "eth1" "hear" "eth1"' \
	'"hear" "eth1" "hear" "eth1" "hear" "eth1" "hear" "eth1")'
conf shouter "(backend virtualbox) (hostname \"shouter\") (memory \"256M\") (segments \"$wire\")" \
	'(command "/probe" "list" "/sys/class/net" "read" "/sys/class/net/eth1/address" "link" "eth1"' \
	'"shout" "eth1" "over the wire")'
(cd / && exec timeout 300 "$hull" run -f "$root/hearer/hull.conf" > "$root/hearer.out" 2>&1) &
hearing=$!
(cd / && timeout -k 2 300 "$hull" run -f "$root/shouter/hull.conf" > "$root/shouter.out" 2>&1)
wait "$hearing"
shouter_mac=$(sed -n 's/^read=//p' "$root/shouter.out")
cases=$((cases + 1))
grep -q '^list= eth0 eth1 lo$' "$root/shouter.out" && grep -q '^shout=answered$' "$root/shouter.out" ||
	fail "a VirtualBox machine on a segment shouted unanswered, or its NICs were not eth0 and eth1" \
		"$(cat "$root/shouter.out")"
cases=$((cases + 1))
[ -n "$shouter_mac" ] && grep -q "^hear=over the wire from $shouter_mac\$" "$root/hearer.out" ||
	fail "a qemu vm on the segment did not hear the VirtualBox one from its own MAC" \
		"shouter ${shouter_mac:-none}: $(grep '^hear=' "$root/hearer.out" | tail -3)"
cases=$((cases + 1))
[ -z "$(left)" ] || fail 'a VirtualBox machine on a segment left something' "$(left)"

# (init PATH) on VirtualBox, the agent's doing as on qemu: PID 1 the
# image's init, here the probe as one, the workload not PID 1, and the
# image's /sbin/poweroff ending the machine.
mkdir -p "$root/initroot/sbin" "$root/initroot/proc" "$root/initroot/dev" "$root/initroot/sys" \
	"$root/initroot/run"
cp "$probe" "$root/initroot/probe"
cp "$probe" "$root/initroot/sbin/init"
cp "$probe" "$root/initroot/sbin/poweroff"
printf '(machine (source "dir:%s/initroot") (backend virtualbox) (mutable overlay) %s %s)\n' \
	"$root" '(init "/sbin/init") (memory "512M")' \
	'(command "/probe" "target" "/proc/1/exe" "pid")' > "$root/inited.conf"
out=$(cd / && timeout -k 2 300 "$hull" run -f "$root/inited.conf" 2>&1)
got=$?
cases=$((cases + 1))
[ "$got" -eq 0 ] && printf '%s\n' "$out" | grep -q '^target=/sbin/init$' &&
	printf '%s\n' "$out" | grep -Eq '^pid=([2-9]|[1-9][0-9]+)$' ||
	fail "VirtualBox's PID 1 was not the image's init, or the workload was" "exit $got; $out"

# --- a port, an exec and a stop ---------------------------------------------

address=$(python3 -c '
import sys
h = 2166136261
for b in sys.argv[1].encode():
	h = ((h ^ b) * 16777619) & 0xffffffff
h %= 256 * 254
print("127.107.%d.%d" % (h // 254, h % 254 + 1))' live)
conf live '(backend virtualbox) (hostname "live") (memory "256M")' \
	"(ports (port (host $port) (guest 8080)))" \
	'(command "/probe" "serve" "tcp" "8080" "sleep" "120")'
(cd / && exec timeout -k 2 240 "$hull" run -f "$root/live/hull.conf" > "$root/live.out" 2>&1) &
runner=$!
# The probe serves for 20 seconds and a boot takes most of a minute or
# more on a loaded host, so the client is trying from the start.
timeout 200 python3 -c '
import socket, sys, time
end = time.time() + 190
while time.time() < end:
	try:
		c = socket.create_connection((sys.argv[1], int(sys.argv[2])), timeout=30)
		line = c.makefile().readline()
		if line:
			c.sendall(b"from the host\n")
			print(line.strip())
			sys.exit(0)
		c.close()
	except OSError:
		pass
	time.sleep(0.25)
print("nobody greeted")' "$address" "$port" > "$root/heard" 2>&1 &
client=$!
cases=$((cases + 1))
# An exec is refused while the machine boots, then taken.
exec_out=
tries=0
while [ "$tries" -lt 90 ]; do
	exec_out=$(timeout 20 "$hull" exec live -- /probe say inside 2>&1) && break
	tries=$((tries + 1))
	sleep 2
done
printf '%s\n' "$exec_out" | grep -q '^inside$' ||
	fail 'an exec did not reach the machine' "$exec_out"
cases=$((cases + 1))
wait "$client"
heard=$(cat "$root/heard")
[ -n "$heard" ] && [ "$heard" != 'nobody greeted' ] ||
	fail "a client on the machine's address heard: $heard" "$(cat "$root/live.out")"
cases=$((cases + 1))
out=$(timeout 60 "$hull" stop --timeout 5 live 2>&1)
got=$?
wait "$runner"
[ "$got" = 0 ] || fail "a stop exited $got" "$out"
cases=$((cases + 1))
out=$(left)
[ -z "$out" ] || fail 'a stopped machine left something' "$out"

# --- killed outright ---------------------------------------------------------

# Its `hull run` killed, the machine goes, and the helper, the outer vm
# and its work with it: mid-boot, the case with no agent to tell.
conf dead '(backend virtualbox) (network none) (memory "256M")' '(command "/probe" "sleep" "120")'
cases=$((cases + 1))
(cd / && exec "$hull" run -f "$root/dead/hull.conf" > "$root/dead.out" 2>&1) &
runner=$!
sleep 20
kill -9 "$runner"
wait "$runner" 2>/dev/null
tries=0
while [ "$tries" -lt 20 ] && [ -n "$(left)" ]; do
	tries=$((tries + 1))
done
out=$(left)
[ -z "$out" ] || fail 'a killed run left something' "$out"

# --- ssh ---------------------------------------------------------------------

# Goal 7: the same login into the same machine on vm and on virtualbox,
# under one known_hosts with strict checking, so a key that moved with
# the backend would be refused. A project of busybox and its libraries, a
# passwd and no sshd: the dropbear `hull sshd fetch` keeps serves it, on a
# disk of its own here. A core of its own on a tmpfs, the key being
# private, with a HOME and data home of the test's.
busybox=$(command -v busybox 2>/dev/null)
sshrt=$(mktemp -d /dev/shm/hull-vboxssh.XXXXXX 2>/dev/null)
cache=${XDG_CACHE_HOME:-$HOME/.cache}
if [ -z "$busybox" ] || [ -z "$sshrt" ] || ! ls -d "$cache"/hull/dropbear-* > /dev/null 2>&1; then
	printf 'virtualbox: ssh not run: busybox %s, tmpfs %s, or no `hull sshd fetch`\n' \
		"${busybox:-absent}" "${sshrt:-absent}"
	[ -z "$sshrt" ] || rmdir "$sshrt"
else
	chmod 700 "$sshrt"
	ssh_env="XDG_RUNTIME_DIR=$sshrt HOME=$root/sshhome XDG_DATA_HOME=$root/sshdata XDG_CACHE_HOME=$cache"
	rm -rf -- "${root:?}/sshproject" "${root:?}/sshhome" "${root:?}/sshdata"
	mkdir -p "$root/sshhome/.ssh" "$root/sshdata"
	chmod 700 "$root/sshhome/.ssh"
	ssh-keygen -q -t ed25519 -N '' -C hull-vbox -f "$root/sshhome/.ssh/id_ed25519" < /dev/null
	r=$root/sshproject/rootfs
	mkdir -p "$r/bin" "$r/etc" "$r/run" "$r/tmp" "$r/proc" "$r/dev" "$r/sys" "$r/root"
	cp "$busybox" "$r/bin/busybox"
	for a in sh id hostname sleep cat; do
		ln -s busybox "$r/bin/$a"
	done
	for lib in $(ldd "$busybox" | sed -n 's/.*=> \(\/[^ ]*\) .*/\1/p; s/^[[:space:]]*\(\/[^ ]*\) .*/\1/p'); do
		mkdir -p "$r$(dirname "$lib")"
		cp -L "$lib" "$r$lib"
	done
	printf 'root:x:0:0:root:/root:/bin/sh\n' > "$r/etc/passwd"
	chgrp -R "$(id -g)" "$root/sshproject"
	chmod -R g-s,go-w "$root/sshproject"
	printf '%s\n' '(machine (source "dir:./rootfs") (mutable overlay) (hostname "vboxssh") (ssh true)' \
		'  (memory "256M") (command "/bin/sh" "-c" "echo ready; exec sleep 300"))' \
		> "$root/sshproject/hull.conf"
	{
		printf 'Host vboxssh.hull\n'
		printf '  ProxyCommand env XDG_RUNTIME_DIR=%s %s proxy-ssh %%h\n' "$sshrt" "$hull"
		printf '  User root\n  IdentityFile %s\n  IdentitiesOnly yes\n' "$root/sshhome/.ssh/id_ed25519"
		printf '  StrictHostKeyChecking yes\n  UserKnownHostsFile %s\n' "$root/vboxssh.known"
	} > "$root/vboxssh.ssh"
	rm -f "$root/vboxssh.known"
	for backend in vm virtualbox; do
		rm -f "$root/vboxssh-$backend.out"
		(cd / && exec env $ssh_env timeout -k 2 300 "$hull" run -f "$root/sshproject/hull.conf" \
			--backend "$backend" > "$root/vboxssh-$backend.out" 2>&1) &
		runner=$!
		tries=0
		until grep -q '^ready$' "$root/vboxssh-$backend.out" 2>/dev/null || [ "$tries" -ge 360 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		[ -f "$root/vboxssh.known" ] ||
			printf 'vboxssh.hull %s\n' "$(cut -d' ' -f1,2 "$root/sshdata/hull/machines/vboxssh/host_key.pub" 2>&1)" \
				> "$root/vboxssh.known"
		tries=0
		until timeout 20 ssh -F "$root/vboxssh.ssh" vboxssh.hull true < /dev/null 2>/dev/null ||
		      [ "$tries" -ge 40 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		said=$(timeout 20 ssh -F "$root/vboxssh.ssh" vboxssh.hull 'echo "$(id -u) on $(hostname)"' \
			< /dev/null 2>&1)
		env $ssh_env timeout 60 "$hull" stop vboxssh > /dev/null 2>&1
		wait "$runner"
		cases=$((cases + 1))
		[ "$said" = '0 on vboxssh' ] ||
			fail "$backend: ssh with the machine's key pinned did not log in" \
				"$said; $(cat "$root/vboxssh-$backend.out")"
	done
	rm -rf -- "${sshrt:?}" "${root:?}/sshhome/.ssh"
fi

# An appliance hull exported, `hull export --bootable -f FILE X.ova`, as
# VirtualBox's own VBoxManage imports it, then booted by VBoxHeadless in
# an outer vm of the host's tree, set up as the engine's own, its first
# serial port a file: the probe, its init, says it booted, and VirtualBox
# read the machine's memory, processors, BIOS, AHCI and E1000 from the
# OVF. Without Limine built from source no .ova is made, which is said
# and not counted.
mkdir -p "$root/ovaroot/sbin" "$root/ovaroot/etc" "$root/ovaroot/dev" "$root/ovaroot/proc" \
	"$root/ovaroot/sys" "$root/ovaroot/run" "$root/ovashare"
cp "$probe" "$root/ovaroot/sbin/booted"
printf '(machine (source "dir:./ovaroot") (hostname "hull-box") (memory "512M") (cpus 2) %s)\n' \
	'(init "/sbin/booted")' > "$root/ova.conf"
rm -f "$root/ovashare/box.ova" "$root/ovashare/console.log" "$root/ovashare/info.txt"
out=$(timeout 300 "$hull" export --bootable -f "$root/ova.conf" "$root/ovashare/box.ova" 2>&1)
if [ $? -ne 0 ] && printf '%s\n' "$out" | grep -q 'make limine'; then
	printf 'virtualbox: no .ova exported: %s\n' "$out"
else
	cases=$((cases + 1))
	[ -f "$root/ovashare/box.ova" ] || fail "the .ova was not exported" "$out"
	cat > "$root/ovashare/run.sh" <<'EOF'
#!/bin/sh
release=$(uname -r)
insmod /lib/modules/$release/misc/vboxdrv.ko || exit 1
cp -a /vbox/usr/lib/virtualbox /usr/lib/virtualbox.hull || exit 1
rm -rf /usr/lib/virtualbox
mv /usr/lib/virtualbox.hull /usr/lib/virtualbox || exit 1
chown -R 0:0 /usr/lib/virtualbox
chmod -R go-w /usr/lib/virtualbox
for f in VBoxHeadless VBoxNetDHCP VBoxNetNAT VBoxNetAdpCtl; do chmod 4511 /usr/lib/virtualbox/$f; done
chown 0:0 / /usr /usr/lib
chmod 755 / /usr /usr/lib
export HOME=/root VBOX_USER_HOME=/tmp/vbox
mkdir -p /root $VBOX_USER_HOME
manage=/usr/lib/virtualbox/VBoxManage
$manage import /share/box.ova --vsys 0 --vmname box --basefolder /tmp/vbox || exit 1
$manage showvminfo box --machinereadable > /share/info.txt
$manage modifyvm box --uart1 0x3f8 4 --uart-mode1 file /share/console.log --audio-driver none || exit 1
/usr/lib/virtualbox/VBoxHeadless --startvm box > /share/headless.log 2>&1 &
i=0
while [ $i -lt 180 ] && ! grep -q 'booted' /share/console.log 2>/dev/null; do
	sleep 1
	i=$((i + 1))
done
$manage controlvm box poweroff > /dev/null 2>&1
wait
EOF
	printf '(machine (backend vm) (source "dir:/") (mutable overlay) %s\n %s\n %s\n %s)\n' \
		'(tuning (vm (profile full))) (memory "2048M") (cpus 2)' \
		"(volumes (volume (host \"$work\") (guest \"/vbox\") (mode ro))" \
		"(volume (host \"$root/ovashare\") (guest \"/share\")))" \
		'(command "/bin/sh" "/share/run.sh")' > "$root/ovaouter.conf"
	out=$(cd / && timeout -k 10 400 "$hull" run -f "$root/ovaouter.conf" 2>&1)
	cases=$((cases + 1))
	grep -aq '^booted pid=1 root=ext4' "$root/ovashare/console.log" 2>/dev/null ||
		fail "VirtualBox did not boot the exported .ova" \
			"$out; $(cat "$root/ovashare/console.log" "$root/ovashare/headless.log" 2>&1 | tail -20)"
	cases=$((cases + 1))
	info=$(grep -E '^(memory|cpus|firmware|storagecontrollertype0|nictype1)=' \
		"$root/ovashare/info.txt" 2>/dev/null | sort | tr '\n' ' ')
	[ "$info" = 'cpus=2 firmware="BIOS" memory=512 nictype1="82545EM" storagecontrollertype0="IntelAhci" ' ] ||
		fail "VirtualBox read the .ova's machine otherwise" "$info"
fi

# --- a PC of its own media, virtualbox-pc -----------------------------------
#
# `(backend virtualbox)` with a PC's media is the virtualbox-pc engine's,
# as `(backend qemu)` with them is qemu-pc's: the boot sector of the pc
# suite, its COM1 the run's output, on a raw disk under overlay (by a VMDK
# descriptor, its writes dropped) and on a VDI under (mutable direct),
# whose write a second boot reads back. A qcow2 is refused, VirtualBox
# being unable to open qemu's. Nothing is left after each.
if command -v nasm > /dev/null; then
	nasm -f bin -o "$root/boot.bin" test/pc_boot.asm
	mkdir -p "$root/pcvb"
	truncate -s 1M "$root/pcvb/raw.img"
	dd if="$root/boot.bin" of="$root/pcvb/raw.img" conv=notrunc status=none
	qemu-img convert -f raw -O vdi "$root/pcvb/raw.img" "$root/pcvb/disk.vdi"
	qemu-img convert -f raw -O qcow2 "$root/pcvb/raw.img" "$root/pcvb/disk.qcow2"
	pcvb() { # DISK MUTABLE
		printf '(machine (backend virtualbox) (hostname "pcvb") (source "media:disk") %s %s)\n' \
			"(mutable $2) (stop_grace \"3s\")" \
			"(media (medium (type disk) (source \"image:./$1\")))" > "$root/pcvb/hull.conf"
	}
	pcvb raw.img overlay
	cases=$((cases + 1))
	out=$("$hull" plan -f "$root/pcvb/hull.conf" 2>&1)
	printf '%s\n' "$out" | grep -q 'machine on virtualbox-pc (pc): ok' ||
		fail 'a PC of media named virtualbox was not virtualbox-pc' "$out"
	cases=$((cases + 1))
	out=$("$hull" plan --backend qemu -f "$root/pcvb/hull.conf" 2>&1)
	printf '%s\n' "$out" | grep -q 'machine on qemu-pc (pc): ok' ||
		fail 'a PC of media named qemu was not qemu-pc' "$out"
	# boot: the machine run until its word is said, then stopped.
	boot() {
		: > "$root/pcvb/out"
		(cd "$root/pcvb" && exec timeout 300 "$hull" run -f hull.conf > out 2>&1) &
		pcvb_pid=$!
		tries=0
		until grep -q 'word:' "$root/pcvb/out" 2>/dev/null || [ "$tries" -ge 240 ]; do
			tries=$((tries + 1))
			sleep 1
		done
		timeout 60 "$hull" stop pcvb > /dev/null 2>&1
		wait "$pcvb_pid"
		out=$(cat "$root/pcvb/out")
	}
	boot
	cases=$((cases + 1))
	printf '%s\n' "$out" | grep -q 'booted from a drive' && printf '%s\n' "$out" | grep -q 'word: fresh' ||
		fail 'VirtualBox did not boot a raw disk, its COM1 the output' "$out"
	cases=$((cases + 1))
	[ -z "$(left)" ] || fail 'a VirtualBox PC left something' "$(left)"
	pcvb disk.vdi direct
	boot
	boot
	cases=$((cases + 1))
	printf '%s\n' "$out" | grep -q 'word: written' ||
		fail 'a VDI under (mutable direct) kept no write' "$out"
	# A collection, `hull media import`'s, reassembled for VirtualBox into
	# a named file it reaches by the outer vm's share: it boots, and under
	# (mutable direct) its write goes back into the collection when the
	# guest powers itself off -- by VirtualBox's ACPI, which pc_boot.asm
	# also tries -- so a second boot reads it. Nothing of the image left.
	# A fresh collection: an import into one already there is refused,
	# and a failed run before this one leaves its, already written.
	rm -rf "${root:?}/pcvb/coll"
	cases=$((cases + 1))
	out=$("$hull" media import "$root/pcvb/raw.img" "$root/pcvb/coll" 2>&1) ||
		fail 'the boot sector could not be imported as a collection' "$out"
	for want in fresh written; do
		printf '(machine (backend virtualbox) (hostname "pcvb") (source "media:disk") %s %s)\n' \
			'(mutable direct) (stop_grace "3s")' \
			'(media (medium (type disk) (source "dir:./coll")))' > "$root/pcvb/hull.conf"
		out=$(cd "$root/pcvb" && timeout 300 "$hull" run -f hull.conf 2>&1)
		got=$?
		cases=$((cases + 1))
		[ "$got" -eq 0 ] && printf '%s\n' "$out" | grep -q "word: $want" ||
			fail "a collection on VirtualBox did not boot to 'word: $want', or did not power off" \
				"exit $got; $(printf '%s\n' "$out" | tail -4)"
	done
	cases=$((cases + 1))
	[ -z "$(left)" ] && ! ls -d "$XDG_CACHE_HOME"/hull/vbox-medium-* > /dev/null 2>&1 ||
		fail "a collection's image for VirtualBox was left" \
			"$(left; ls -d "$XDG_CACHE_HOME"/hull/vbox-medium-* 2>&1)"
	# A screen for hull-gui, (display local): VirtualBox's window on X in
	# the outer vm, the outer vm's screen linked by this machine's address
	# as a pc's own is. An empty disk, whose BIOS says so on the screen:
	# taken by the display monitor the link names, it is lit.
	truncate -s 1M "$root/pcvb/empty.img"
	printf '(machine (backend virtualbox) (hostname "pcvb") (source "media:disk") %s %s)\n' \
		'(display local) (stop_grace "2s")' \
		'(media (medium (type disk) (source "image:./empty.img")))' > "$root/pcvb/hull.conf"
	(cd "$root/pcvb" && exec timeout 300 "$hull" run -f hull.conf > out 2>&1) &
	pcvb_pid=$!
	tries=0
	until ls "$XDG_RUNTIME_DIR"/hull/display/* > /dev/null 2>&1 || [ "$tries" -ge 240 ]; do
		tries=$((tries + 1))
		sleep 1
	done
	# Taken until it is lit, for two minutes: VirtualBox's window comes a
	# while after the link, longer on a loaded host.
	lit=0
	tries=0
	while [ "${lit:-0}" -le 1000 ] && [ "$tries" -lt 24 ]; do
		tries=$((tries + 1))
		sleep 5
		rm -f "$root/pcvb/screen.ppm"
		python3 -I - "$(ls "$XDG_RUNTIME_DIR"/hull/display/* 2>/dev/null | head -1)" \
			"$root/pcvb/screen.ppm" > /dev/null 2>&1 <<'PY'
import json, os, socket, sys
s = socket.socket(socket.AF_UNIX)
s.settimeout(30)
s.connect(os.path.realpath(sys.argv[1]))
f = s.makefile('rw')
f.readline()
for c in ({'execute': 'qmp_capabilities'},
          {'execute': 'screendump', 'arguments': {'filename': sys.argv[2]}}):
	f.write(json.dumps(c) + '\n')
	f.flush()
	f.readline()
PY
		lit=$(python3 -I -c 'import sys
d = open(sys.argv[1], "rb").read()
parts = d.split(b"\n", 3)
print(sum(1 for b in parts[3] if b > 128))' "$root/pcvb/screen.ppm" 2>/dev/null)
	done
	timeout 60 "$hull" stop pcvb > /dev/null 2>&1
	wait "$pcvb_pid"
	cases=$((cases + 1))
	[ "${lit:-0}" -gt 1000 ] ||
		fail "VirtualBox's screen was not shown by the machine's display link" \
			"lit=${lit:-none}; $(tail -5 "$root/pcvb/out")"
	cases=$((cases + 1))
	[ -z "$(left)" ] || fail 'a VirtualBox PC with a screen left something' "$(left)"
	# A USB stick beside the disk, on VirtualBox's USB storage behind an
	# xHCI, under overlay VirtualBox's immutable kind: the disk still
	# boots. And Secure Boot with a TPM on a q35 at plan.
	truncate -s 8M "$root/pcvb/stick.img"
	printf '(machine (backend virtualbox) (hostname "pcvb") (source "media:disk") %s %s)\n' \
		'(stop_grace "3s")' \
		'(media (medium (type disk) (source "image:./raw.img")) (medium (type usb) (source "image:./stick.img")))' \
		> "$root/pcvb/hull.conf"
	boot
	cases=$((cases + 1))
	printf '%s\n' "$out" | grep -q 'booted from a drive' ||
		fail 'a USB stick beside the disk kept it from booting' "$out"
	printf '(machine (backend virtualbox) (source "media:disk") (memory "4G") (cpus 2) %s %s)\n' \
		'(media (medium (type disk) (source "image:./raw.img")))' \
		'(tuning (pc (machine q35) (tpm true) (firmware uefi-secure) (boot_key 5)))' \
		> "$root/pcvb/secure.conf"
	cases=$((cases + 1))
	out=$("$hull" plan --explain -f "$root/pcvb/secure.conf" 2>&1)
	printf '%s\n' "$out" | grep -q 'pc.firmware.uefi-secure: native' &&
		printf '%s\n' "$out" | grep -q 'pc.boot_key: native' ||
		fail 'Secure Boot, a TPM and a boot key were not planned on virtualbox-pc' "$out"
	# Its display card: VBoxSVGA by (vga vbox), the card the Windows
	# Guest Additions' WDDM driver names, VirtualBox's alone; cirrus is
	# not one of VirtualBox's.
	printf '(machine (backend virtualbox) (source "media:disk") %s %s)\n' \
		'(media (medium (type disk) (source "image:./raw.img")))' \
		'(tuning (pc (vga vbox)))' > "$root/pcvb/vga.conf"
	cases=$((cases + 1))
	out=$("$hull" plan --explain -f "$root/pcvb/vga.conf" 2>&1)
	printf '%s\n' "$out" | grep -q 'pc.vga.vbox: native' ||
		fail '(vga vbox) was not planned on virtualbox-pc' "$out"
	cases=$((cases + 1))
	out=$("$hull" plan --backend qemu -f "$root/pcvb/vga.conf" 2>&1)
	printf '%s\n' "$out" | grep -q 'rejected' ||
		fail '(vga vbox) was not refused on qemu-pc' "$out"
	sed 's/(vga vbox)/(vga cirrus)/' "$root/pcvb/vga.conf" > "$root/pcvb/cirrus.conf"
	cases=$((cases + 1))
	out=$("$hull" plan -f "$root/pcvb/cirrus.conf" 2>&1)
	printf '%s\n' "$out" | grep -q 'rejected' ||
		fail '(vga cirrus) was not refused on virtualbox-pc' "$out"
	# `hull type`, `hull key` and `hull screenshot` on VirtualBox's own
	# keyboard and screen, by VBoxManage in the outer vm: a boot sector
	# reading keys by the BIOS says on COM1 what they spelled, shifted
	# and all, once Enter comes.
	nasm -f bin -o "$root/key.bin" test/key_boot.asm
	truncate -s 1M "$root/pcvb/key.img"
	dd if="$root/key.bin" of="$root/pcvb/key.img" conv=notrunc status=none
	printf '(machine (backend virtualbox) (hostname "pcvb") (source "media:disk") %s %s)\n' \
		'(stop_grace "2s")' \
		'(media (medium (type disk) (source "image:./key.img")))' > "$root/pcvb/hull.conf"
	: > "$root/pcvb/out"
	(cd "$root/pcvb" && exec timeout 300 "$hull" run -f hull.conf > out 2>&1) &
	pcvb_pid=$!
	tries=0
	until grep -q 'ready-to-type' "$root/pcvb/out" 2>/dev/null || [ "$tries" -ge 240 ]; do
		tries=$((tries + 1))
		sleep 1
	done
	rm -f "$root/pcvb/screen.png"
	cases=$((cases + 1))
	out=$("$hull" screenshot pcvb "$root/pcvb/screen.png" 2>&1)
	[ "$(od -An -tx1 -N4 "$root/pcvb/screen.png" 2>/dev/null | tr -d ' ')" = 89504e47 ] ||
		fail "VirtualBox's screen was not taken as a PNG" "$out; $(tail -3 "$root/pcvb/out")"
	cases=$((cases + 1))
	out=$("$hull" key pcvb no-such-key 2>&1)
	[ "$?" -eq 125 ] && printf '%s\n' "$out" | grep -q 'no key is named' ||
		fail 'a key with no name of qemu was not refused on virtualbox-pc' "$out"
	cases=$((cases + 1))
	out=$("$hull" type pcvb 'Hi, World!~' 2>&1) && out=$("$hull" key pcvb ret 2>&1) ||
		fail 'hull type or hull key failed on virtualbox-pc' "$out"
	# Then it powers itself off by VirtualBox's ACPI, which ends the run.
	tries=0
	while kill -0 "$pcvb_pid" 2> /dev/null && [ "$tries" -lt 90 ]; do
		tries=$((tries + 1))
		sleep 1
	done
	cases=$((cases + 1))
	if kill -0 "$pcvb_pid" 2> /dev/null; then
		fail "a VirtualBox PC's guest powering itself off did not end its run" \
			"$(tail -5 "$root/pcvb/out")"
		timeout 60 "$hull" stop pcvb > /dev/null 2>&1
	fi
	wait "$pcvb_pid"
	cases=$((cases + 1))
	grep -q 'typed=Hi, World!~' "$root/pcvb/out" ||
		fail "VirtualBox's guest did not read what was typed" "$(tail -5 "$root/pcvb/out")"
	cases=$((cases + 1))
	[ -z "$(left)" ] || fail 'a VirtualBox PC typed into left something' "$(left)"
	# A port at the machine's address, all the way: a busybox Linux,
	# exported bootable as the pc suite's, on VirtualBox's e1000 at its
	# NAT's 10.0.3.15, listening; the host's client reaches it through
	# hull's forward to the outer vm, the outer vm's to VirtualBox's NAT,
	# and VirtualBox's to the guest. VirtualBox's NAT on its default
	# 10.0.2.0/24, the outer vm's own, hung there.
	busybox=$(command -v busybox)
	module=$(ls "/lib/modules/$(uname -r)/kernel/drivers/net/ethernet/intel/e1000/"e1000.ko* 2>/dev/null)
	if [ -n "$busybox" ] && [ -n "$module" ]; then
		tree=$root/pcvb/tree
		mkdir -p "$tree/bin" "$tree/proc" "$tree/sys" "$tree/dev"
		cp "$busybox" "$tree/bin/busybox"
		for lib in $(ldd "$busybox" | grep -oE '/[^ ]+'); do
			mkdir -p "$tree$(dirname "$lib")"
			cp -L "$lib" "$tree$lib"
		done
		case $module in
		*.xz) xz -dc "$module" > "$tree/e1000.ko" ;;
		*) cp "$module" "$tree/e1000.ko" ;;
		esac
		cat > "$tree/init.sh" <<'INIT'
#!/bin/busybox sh
/bin/busybox mount -t proc proc /proc
/bin/busybox --install -s /bin
echo "a linux on virtualbox"
insmod /e1000.ko
ip link set eth0 up
ip addr add 10.0.3.15/24 dev eth0
ip route add default via 10.0.3.2
echo listening
nc -l -p 7000
echo served
poweroff -f
INIT
		chmod +x "$tree/init.sh"
		cases=$((cases + 1))
		out=$(timeout 120 "$hull" export --bootable "$tree" "$root/pcvb/linux.img" --init /init.sh 2>&1) ||
			fail 'a bootable export for VirtualBox failed' "$out"
		printf '(machine (backend virtualbox) (hostname "pcvb") (source "media:disk") %s %s %s)\n' \
			'(memory "512M") (network nat) (stop_grace "2s") (ports (port (host 7000) (guest 7000)))' \
			'(media (medium (type disk) (source "image:./linux.img")))' \
			'(tuning (pc (nic e1000) (firmware uefi)))' > "$root/pcvb/hull.conf"
		: > "$root/pcvb/out"
		(cd "$root/pcvb" && exec timeout 300 "$hull" run -f hull.conf > out 2>&1) &
		pcvb_pid=$!
		tries=0
		# Once its link is up -- VirtualBox's e1000 comes up five seconds
		# after the guest asks -- and not before: a connection tried
		# earlier is held by VirtualBox's NAT and handed to the guest when
		# the link comes, its client long gone, and nc -l serves that one
		# alone (measured: the suite's tries before the link, then nothing).
		until grep -qa 'Link is Up' "$root/pcvb/out" 2>/dev/null || [ "$tries" -ge 240 ]; do
			tries=$((tries + 1))
			sleep 1
		done
		sleep 2
		address=$("$hull" ps | awk '$1 == "pcvb" { print $2 }')
		printf 'from the host\n' | timeout 20 nc -w 3 "$address" 7000 > /dev/null 2>&1
		tries=0
		while kill -0 "$pcvb_pid" 2> /dev/null && [ "$tries" -lt 90 ]; do
			tries=$((tries + 1))
			sleep 1
		done
		kill -0 "$pcvb_pid" 2> /dev/null && timeout 60 "$hull" stop pcvb > /dev/null 2>&1
		wait "$pcvb_pid"
		cases=$((cases + 1))
		grep -qa 'from the host' "$root/pcvb/out" ||
			fail "a client at a VirtualBox PC's address did not reach its forwarded port" \
				"$(tail -8 "$root/pcvb/out")"
		cases=$((cases + 1))
		[ -z "$(left)" ] || fail 'a VirtualBox PC with a port left something' "$(left)"
		# On a wire of hull's with a machine of another engine: qemu-pc
		# listening, a VirtualBox PC pinging it and saying a line, each
		# setting its own address. VirtualBox's card is a UDP tunnel in
		# the outer vm, `hull-agent tunnel` joining it to the segment.
		cat > "$tree/init.sh" <<'INIT'
#!/bin/busybox sh
/bin/busybox mount -t proc proc /proc
/bin/busybox --install -s /bin
insmod /e1000.ko
ip link set eth0 up
ip addr add 10.77.0.1/24 dev eth0
nc -l -p 7001
echo served on the wire
poweroff -f
INIT
		cases=$((cases + 1))
		out=$(timeout 120 "$hull" export --bootable "$tree" "$root/pcvb/one.img" --init /init.sh 2>&1) ||
			fail 'a bootable export for the wire failed' "$out"
		cat > "$tree/init.sh" <<'INIT'
#!/bin/busybox sh
/bin/busybox mount -t proc proc /proc
/bin/busybox --install -s /bin
insmod /e1000.ko
ip link set eth0 up
ip addr add 10.77.0.2/24 dev eth0
n=0
until ping -c 1 -W 1 10.77.0.1 > /dev/null 2>&1 || [ "$n" = 60 ]; do n=$((n + 1)); done
sleep 2
echo over the vbox wire | nc -w 2 10.77.0.1 7001
poweroff -f
INIT
		cases=$((cases + 1))
		out=$(timeout 120 "$hull" export --bootable "$tree" "$root/pcvb/two.img" --init /init.sh 2>&1) ||
			fail 'a second bootable export for the wire failed' "$out"
		cat > "$root/pcvb/wire.conf" <<'CONF'
(machines
  (one (backend pc) (source "image:./one.img") (memory "512M") (segments "vbwire")
    (tuning (pc (nic e1000) (firmware uefi))))
  (two (backend virtualbox) (source "media:disk") (memory "512M") (segments "vbwire")
    (stop_grace "2s") (media (medium (type disk) (source "image:./two.img")))
    (tuning (pc (nic e1000) (firmware uefi)))))
CONF
		out=$(cd "$root/pcvb" && timeout 400 "$hull" run -f wire.conf 2>&1)
		got=$?
		cases=$((cases + 1))
		[ "$got" -eq 0 ] && printf '%s\n' "$out" | grep -q 'over the vbox wire' ||
			fail "a VirtualBox PC on a segment did not reach a qemu-pc one" \
				"exit $got; $(printf '%s\n' "$out" | tail -6)"
		cases=$((cases + 1))
		[ -z "$(left)" ] || fail 'VirtualBox PCs on a wire left something' "$(left)"
		# And its link cut by (impair ...), the core's switch's: nothing
		# of the VirtualBox PC's reaches the other, which hears nothing.
		sed '/(two (backend virtualbox)/s/(segments "vbwire")/(segments "vbwire") (impair (vbwire (out (down true))))/' \
			"$root/pcvb/wire.conf" > "$root/pcvb/cut.conf"
		(cd "$root/pcvb" && exec timeout 400 "$hull" run -f cut.conf > cut.out 2>&1) &
		cut_pid=$!
		tries=0
		until grep -qa '^two .*Power down' "$root/pcvb/cut.out" 2>/dev/null || [ "$tries" -ge 300 ]; do
			tries=$((tries + 1))
			sleep 1
		done
		timeout 60 "$hull" stop one > /dev/null 2>&1
		wait "$cut_pid"
		out=$(cat "$root/pcvb/cut.out")
		cases=$((cases + 1))
		grep -q 'impair (vbwire' "$root/pcvb/cut.conf" && ! printf '%s\n' "$out" | grep -q 'over the vbox wire' ||
			fail "a VirtualBox PC's cut link still carried its line" \
				"$(grep two "$root/pcvb/cut.conf"; printf '%s\n' "$out" | tail -4)"
		# The serial bridge: a shell on COM1, VirtualBox's relayed out of
		# its outer vm, driven through `hull exec ... console`; and under
		# (ssh true) the door, real ssh by `hull proxy-ssh` to the host's
		# OpenSSH in front of it, the machine's host key pinned strictly.
		cat > "$tree/init.sh" <<'INIT'
#!/bin/busybox sh
/bin/busybox mount -t proc proc /proc
/bin/busybox mount -t devtmpfs none /dev
/bin/busybox --install -s /bin
echo console-ready
while :; do sh < /dev/ttyS0 > /dev/ttyS0 2>&1; done
INIT
		cases=$((cases + 1))
		out=$(timeout 120 "$hull" export --bootable "$tree" "$root/pcvb/shell.img" --init /init.sh 2>&1) ||
			fail 'a bootable export with a shell on its serial port failed' "$out"
		shell_conf() { # EXTRA
			printf '(machine (backend virtualbox) (hostname "pcvb") (source "media:disk") %s %s %s)\n' \
				'(memory "512M") (stop_grace "3s")' "$1" \
				'(media (medium (type disk) (source "image:./shell.img"))) (tuning (pc (firmware uefi)))' \
				> "$root/pcvb/hull.conf"
		}
		# ready_shell OUT: the run started, until its shell says so.
		ready_shell() {
			(cd "$root/pcvb" && exec timeout 200 "$hull" run -f hull.conf > "$1" 2>&1) &
			pcvb_pid=$!
			tries=0
			until grep -qa console-ready "$1" 2>/dev/null || [ "$tries" -ge 150 ]; do
				tries=$((tries + 1))
				sleep 1
			done
		}
		shell_conf ''
		ready_shell "$root/pcvb/shell.out"
		out=$( { sleep 1; printf 'echo marker-$((40 + 2))\n'; sleep 3; printf 'poweroff -f\n'; sleep 20; } |
			timeout 40 "$hull" exec pcvb -- console 2>&1)
		wait "$pcvb_pid"
		got=$?
		cases=$((cases + 1))
		[ "$got" -eq 0 ] && printf '%s\n' "$out" | grep -q 'marker-42' ||
			fail "VirtualBox's serial console did not run what was typed, or its poweroff" \
				"exit $got; $(printf '%s\n' "$out" | tail -3)"
		if [ -x /usr/sbin/sshd ] && command -v ssh > /dev/null; then
			saved_run=$XDG_RUNTIME_DIR
			# The core keeps a host key in memory only, so a tmpfs of the
			# user's, and a home and data of the case's own.
			XDG_RUNTIME_DIR=$(mktemp -d /dev/shm/hull-vbox.XXXXXX)
			door_run=$XDG_RUNTIME_DIR
			mkdir -p "$root/doorhome/.ssh" "$root/doordata"
			chmod 700 "$root/doorhome" "$root/doorhome/.ssh"
			rm -f "$root/doorhome/.ssh/id_ed25519" "$root/doorhome/.ssh/id_ed25519.pub"
			ssh-keygen -q -t ed25519 -N '' -f "$root/doorhome/.ssh/id_ed25519" < /dev/null
			shell_conf '(ssh true)'
			saved_home=$HOME
			HOME=$root/doorhome
			XDG_DATA_HOME=$root/doordata
			export HOME XDG_DATA_HOME
			ready_shell "$root/pcvb/door.out"
			pub=$(find "$root/doordata/hull/machines/pcvb" -name host_key.pub 2> /dev/null)
			printf 'pcvb.hull %s\n' "$(cut -d' ' -f1,2 "$pub" 2> /dev/null)" > "$root/pcvb/known"
			out=$( { sleep 4; printf 'echo door-$((40 + 3))\n'; sleep 3; printf 'poweroff -f\n'; sleep 15; } |
				timeout 40 ssh -F /dev/null \
					-i "$root/doorhome/.ssh/id_ed25519" -o IdentitiesOnly=yes -o BatchMode=yes \
					-o StrictHostKeyChecking=yes -o UserKnownHostsFile="$root/pcvb/known" \
					-o ProxyCommand="$hull proxy-ssh %h" -tt "$(id -un)@pcvb.hull" 2>&1)
			wait "$pcvb_pid"
			got=$?
			cases=$((cases + 1))
			[ -n "$pub" ] && [ "$got" -eq 0 ] && printf '%s\n' "$out" | grep -q 'door-43' ||
				fail "ssh through a VirtualBox PC's door did not run what was typed" \
					"exit $got, key ${pub:-none}; $(printf '%s\n' "$out" | tail -3)"
			XDG_RUNTIME_DIR=$saved_run
			HOME=$saved_home
			unset XDG_DATA_HOME
			sleep 2
			rm -rf "${door_run:?}"
		fi
	fi
	# 3D: VirtualBox's VMSVGA 3D by its DXVK on the outer vm's Vulkan --
	# the host's GPU by Venus where the host gives Venus (/dev/udmabuf the
	# user's and virglrenderer's render server), else llvmpipe by virgl.
	# VirtualBox names its adapter in its log as the machine starts.
	gpu=virgl
	if [ -w /dev/udmabuf ] && { [ -x /usr/libexec/virgl_render_server ] ||
	                            [ -x /usr/local/libexec/virgl_render_server ]; }; then
		gpu=venus
	fi
	printf '(machine (backend virtualbox) (hostname "pcvb") (source "media:disk") %s %s %s)\n' \
		'(display local) (stop_grace "2s")' \
		'(media (medium (type disk) (source "image:./empty.img")))' \
		"(tuning (pc (gpu $gpu)))" > "$root/pcvb/hull.conf"
	(cd "$root/pcvb" && exec timeout 300 "$hull" run -f hull.conf > out 2>&1) &
	pcvb_pid=$!
	adapter=
	tries=0
	until [ -n "$adapter" ] || [ "$tries" -ge 240 ]; do
		tries=$((tries + 1))
		sleep 1
		adapter=$(cat "$work-run"/pc-*/share/vbox/hull/Logs/VBox.log 2>/dev/null |
			grep -a 'VMSVGA: Adapter' | head -1)
	done
	timeout 60 "$hull" stop pcvb > /dev/null 2>&1
	wait "$pcvb_pid"
	cases=$((cases + 1))
	case $gpu:$adapter in
	venus:*Venus*|virgl:*llvmpipe*) ;;
	*) fail "VirtualBox's 3D did not reach the outer vm's $gpu" "${adapter:-no adapter}; $(tail -5 "$root/pcvb/out")" ;;
	esac
	cases=$((cases + 1))
	[ -z "$(left)" ] || fail 'a VirtualBox PC with 3D left something' "$(left)"
	# Ports: TCP at the machine's address through the outer vm and
	# VirtualBox's NAT, at plan; UDP refused.
	printf '(machine (backend virtualbox) (source "media:disk") (network nat) %s %s)\n' \
		'(ports (port (host 2222) (guest 22)))' \
		'(media (medium (type disk) (source "image:./raw.img")))' > "$root/pcvb/ports.conf"
	cases=$((cases + 1))
	out=$("$hull" plan --explain -f "$root/pcvb/ports.conf" 2>&1)
	printf '%s\n' "$out" | grep -q 'ports: emulated' ||
		fail 'a TCP port was not planned on virtualbox-pc' "$out"
	sed 's/(guest 22)/(guest 22) (proto udp)/' "$root/pcvb/ports.conf" > "$root/pcvb/udp.conf"
	cases=$((cases + 1))
	out=$(timeout 60 "$hull" run -f "$root/pcvb/udp.conf" 2>&1)
	[ $? -ne 0 ] && printf '%s\n' "$out" | grep -q 'forwards TCP ports here, not UDP' ||
		fail 'a UDP port was not refused on virtualbox-pc' "$out"
	pcvb disk.qcow2 direct
	cases=$((cases + 1))
	out=$(timeout 60 "$hull" run -f "$root/pcvb/hull.conf" 2>&1)
	[ $? -ne 0 ] && printf '%s\n' "$out" | grep -q 'qemu-img convert -O vdi' ||
		fail 'a qcow2 was not refused, naming the conversion' "$out"
	cases=$((cases + 1))
	[ -z "$(left)" ] || fail 'a VirtualBox PC left something' "$(left)"
else
	printf 'virtualbox: no nasm, the PC of media not tried\n'
fi

printf 'virtualbox: %d cases, %d failures\n' "$cases" "$failures"
[ "$failures" -eq 0 ]
