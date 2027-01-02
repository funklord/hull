#!/bin/sh
# qemu_test.sh -- build/hull run on the qemu engine, as the user, booting
# the default kernel: hull's own where `make kernel` built it beside hull,
# else the host's; (profile full) for the host's wherever a case needs its
# modules. Not part of `make check`, which needs no KVM:
# `make check-qemu` runs it.
#
# Each machine is booted once and every line it prints is checked, since
# a boot is two seconds; the emu case, under TCG, is about twenty. Every
# command runs under `timeout`, and the one loop, waiting for a machine
# to run, gives up after 40 tries. The files it writes are named in
# FILES, in $BUILD_DIR/test/qemu. The last cases require that no qemu of
# this suite's, no passt and none of its machine directories are left.

set -u

hull=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
probe=$2
dir=${BUILD_DIR:?}/test/qemu
# A core of the test's own, as in cli_test.sh.
XDG_RUNTIME_DIR=$(cd "${BUILD_DIR:?}" && pwd)/test/run
export XDG_RUNTIME_DIR
# A data home of the test's own too, never the account's: (ssh true) keeps a
# persistent per-machine host key under it (section 8.1 item 2).
XDG_DATA_HOME=$(cd "${BUILD_DIR:?}" && pwd)/test/qemu/data
export XDG_DATA_HOME
export HULL_CORE_IDLE=1
# A BUILD_DIR another account has run this suite in holds its files, which
# this user can neither clear nor write: a case's run directory left by
# them failed later as "the core did not start", an hour to trace
# (2026-11-13). Said at once instead.
if [ -d "$dir" ] && other=$(find "$dir" "$XDG_RUNTIME_DIR" ! -user "$(id -u)" -print -quit 2> /dev/null) &&
   [ -n "$other" ]; then
	printf 'qemu: %s is not this user'"'"'s, left by another account'"'"'s run: use a BUILD_DIR of your own\n' \
		"$other"
	exit 1
fi
mkdir -p "$XDG_RUNTIME_DIR" "$dir/rootfs/proc" "$dir/rootfs/dev" "$dir/rootfs/sys" \
	"$dir/rootfs/srv" "$dir/rootfs/etc" "$dir/rootfs/scratch" "$dir/data"
chmod 700 "$XDG_RUNTIME_DIR"
cp "$probe" "$dir/rootfs/probe"
# A resolver no machine can reach, which the agent's must cover.
printf 'nameserver 127.0.0.53\n' > "$dir/rootfs/etc/resolv.conf"
root=$(cd "$dir" && pwd)
# A HOME of the test's own, never the account's: the core reads the user's
# ~/.ssh public keys for (ssh true)'s authorized_keys, and it must read a
# fixture rather than the real ones. Exported so the core, started by the
# first hull call below, has it. The ssh-config case below already used
# this HOME per command.
# The user's own cache, before HOME is the suite's: where `make qemu-ppc`
# unpacked qemu-system-ppc64.
user_cache=${XDG_CACHE_HOME:-$HOME/.cache}
export HOME="$root/home"
mkdir -p "$root/home/.ssh"
chmod 700 "$root/home/.ssh"
printf 'ssh-ed25519 AAAAC3NzaC1lZDI1NTE5hulltestkey hull-test\n' > "$root/home/.ssh/id_ed25519.pub"
# The engine's passt, by the arguments only it gives.
passt='^passt --quiet --fd 3 --ipv4-only --address 10\.0\.2\.15 '
# passts_new OTHERS: the engine's passts now, less those in OTHERS, as
# `others=$(passts_now)` took them before the machine a check is about.
# Those arguments are every hull vm's, and passt runs non-dumpable, so
# neither its environment nor its descriptors say whose it is: another
# session's hull vm on the host is told apart by having been there first,
# and one started within a check's own window by its qemu, which names its
# runtime directory, one passt less for each such vm still running.
foreign_vms() {
	pgrep -af '^qemu-system-x86_64 ' | grep '/hull/qemu-' |
		grep -Fv "$XDG_RUNTIME_DIR/hull/qemu-" | cut -d' ' -f1
}
passts_now() {
	{ pgrep -f "$passt"; foreign_vms; } | tr '\n' ' '
}
passts_new() {
	foreign=0
	for p in $(foreign_vms); do
		case " $1 " in
		*" $p "*) ;;
		*) foreign=$((foreign + 1)) ;;
		esac
	done
	for p in $(pgrep -f "$passt"); do
		case " $1 " in
		*" $p "*) ;;
		*) printf '%s\n' "$p" ;;
		esac
	done | tail -n "+$((foreign + 1))"
}
others_at_start=$(passts_now)
cases=0
failures=0

fail() {
	failures=$((failures + 1))
	printf 'FAIL: %s\n' "$1"
	printf '%s\n' "$2" | sed 's/^/    /'
}

# The agent answers --version as what it is and no more: it ships with
# hull, whose --version names the version both are, and no commit goes
# into either since 0.90.
cases=$((cases + 1))
agent_version=$(timeout 5 "$(dirname "$hull")/hull-agent" --version 2>&1)
[ "$agent_version" = 'hull agent' ] ||
	fail "hull-agent --version did not say what it is" "$agent_version"

conf() { # NAME ENTRIES...
	name=$1
	shift
	printf '(machine (source "dir:./rootfs") %s)\n' "$*" > "$root/$name.conf"
}

# boot NAME [SECONDS]: run it once, from /, as the files' paths are their
# own; its output is in $out and its status in $got.
boot() {
	out=$(cd / && timeout "${2:-60}" "$hull" run -f "$root/$1.conf" 2>&1)
	got=$?
}

# has STATUS PATTERN: the last boot exited STATUS and printed a line
# matching PATTERN.
has() {
	cases=$((cases + 1))
	if [ "$got" != "$1" ]; then
		fail "$name exited $got, wanted $1" "$out"
	elif ! printf '%s\n' "$out" | grep -Eq -- "$2"; then
		fail "$name: no line matches /$2/" "$out"
	fi
}

# refute_out PATTERN: no line of the last boot's matches it.
refute_out() {
	cases=$((cases + 1))
	! printf '%s\n' "$out" | grep -Eq -- "$1" || fail "$name: a line matches /$1/" "$out"
}

# address_of ID: section 8.1's address, worked here rather than taken
# from the core: FNV-1a of the id, modulo 256 * 254, as x * 254 + y - 1.
xcase() { # STATUS PATTERN COMMAND...: an exec, as has() checks a boot
	want=$1
	pattern=$2
	shift 2
	name="exec $*"
	out=$(timeout 30 "$@" 2>&1)
	got=$?
	has "$want" "$pattern"
}

address_of() {
	python3 -c '
import sys
h = 2166136261
for b in sys.argv[1].encode():
	h = ((h ^ b) * 16777619) & 0xffffffff
h %= 256 * 254
print("127.107.%d.%d" % (h // 254, h % 254 + 1))' "$1"
}

# await ID: until the machine ID is listed running, 40 tries at most.
await() { # ID
	tries=0
	until "$hull" ps 2>/dev/null | grep -q "^$1 .*running\$" || [ "$tries" -ge 40 ]; do
		tries=$((tries + 1))
		sleep 0.5
	done
}

if [ ! -w /dev/kvm ] || [ ! -w /dev/vhost-vsock ]; then
	printf 'qemu: /dev/kvm or /dev/vhost-vsock is not open to this user\n'
	exit 1
fi
printf 'from the host\n' > "$root/data/in"
rm -f "$root/data/out" "$root/rootfs/written"

# Output, status, and what the machine looks like from inside, all
# applied by the agent from the spec.
conf run '(backend vm) (hostname "qtest") (workdir "/srv") (env (GREETING "hi")) (memory "256M") (cpus 2)' \
	'(command "/probe" "say" "out" "err" "to stderr" "env" "GREETING" "cwd" "host" "uid" "nnp"' \
	'"session" "read" "/sys/devices/system/cpu/online" "read" "/proc/meminfo"' \
	'"read" "/sys/devices/system/clocksource/clocksource0/available_clocksource"' \
	'"read" "/sys/class/misc/hw_random/rng_current" "exit" "3")'
name=run
boot run
has 3 '^out$'
has 3 '^to stderr$'
has 3 '^GREETING=hi$'
has 3 '^cwd=/srv$'
has 3 '^host=qtest$'
has 3 '^uid=0$'
has 3 '^nnp=1$'
has 3 '^leader=1$'
has 3 '^read=0-1$'
# 256 MiB, less what the kernel keeps for itself.
has 3 '^read=MemTotal: +(1[5-9][0-9]|2[0-6][0-9])[0-9]{3} kB$'
has 3 'vm\.kernel\.bundled: emulated: hull.s own kernel, as \(kernel hull\), where'
# Accelerated: KVM gives the guest its clock.
has 3 '^read=kvm-clock'
# The host's randomness, by virtio-rng: without it a guest on a processor
# with no RDRAND had no crng a minute in, and an sshd waited on it.
has 3 '^read=virtio_rng\.0$'
cases=$((cases + 1))
if (cd / && timeout 60 "$hull" run -f "$root/run.conf" 2>/dev/null) | grep -q '^to stderr$'; then
	fail "stderr reached stdout" ""
fi

# How a workload ends, exactly: a signal, and a command not there.
conf die '(backend vm) (command "/probe" "die")'
name=die
boot die
has 143 ''
conf nope '(backend vm) (command "/nope")'
name=nope
boot nope
has 127 '/nope: No such file or directory'
# A bare command is searched for in the machine's PATH, as docker does.
conf searched '(backend vm) (command "probe" "say" "searched") (env (PATH "/nowhere:/"))'
name=searched
boot searched
has 0 '^searched$'

# (network none): no NIC, so the host's gateway is unreachable, and lo up,
# so a dial to a port nothing holds there is refused; ports with it are
# refused, having no network to be on.
conf netnone '(backend vm) (network none) (command "/probe" "dial" "127.0.0.1" "9" "dial" "10.0.2.2" "9")'
name=netnone
boot netnone
has 0 '^dial 127\.0\.0\.1:9=Connection refused$'
has 0 '^dial 10\.0\.2\.2:9=Network is unreachable$'
conf netports '(backend vm) (network none) (ports (port (host 8080) (guest 80))) (command "/probe")'
name=netports
boot netports
has 125 'ports need the machine.s network, which \(network none\) has not'

# The directory in place, as the user's, and read-only when asked.
conf write '(backend vm) (command "/probe" "write" "/written")'
name=write
boot write
has 0 '^write=ok$'
cases=$((cases + 1))
[ -f "$root/rootfs/written" ] && [ "$(stat -c %u "$root/rootfs/written")" = "$(id -u)" ] ||
	fail "a write in the machine did not land in its directory as the user's" \
		"$(ls -ln "$root/rootfs" 2>&1)"
conf readonly '(backend vm) (security (readonly_root true))' \
	'(command "/probe" "write" "/again" "write" "/etc/resolv.conf")'
name=readonly
boot readonly
has 0 '^write=Read-only file system$'
# Its resolv.conf, the agent's, read-only too.
cases=$((cases + 1))
[ "$(printf '%s\n' "$out" | grep -c '^write=Read-only file system$')" = 2 ] ||
	fail "a read-only machine's resolv.conf could be written" "$out"

# An overlay: the directory read-only beneath, what the machine writes
# held in its memory above. / keeps the directory's owner and mode, as
# in place, setgid included, so a file the machine's root writes there
# takes the directory's group when / has the bit. A file written is the
# machine's and not the directory's, and one removed is gone inside and
# still on the host. The upper layer is a tmpfs of half the machine's
# memory, so 200 MiB into 256 stops short.
printf 'kept\n' > "$root/rootfs/srv/kept"
conf overlay '(backend vm) (mutable overlay) (memory "256M")' \
	'(command "/probe" "owner" "/" "write" "/layered" "owner" "/layered"' \
	'"remove" "/srv/kept" "read" "/srv/kept" "fill" "/big" "200")'
name=overlay
boot overlay
has 0 'source\.dir\.overlay: emulated: an overlayfs in the guest'
# Ids as the guest sees them through qemu's user namespace, where the
# user's are 0 and any other is nobody's, as on chroot.
guest_id() { # HOST-ID USER-ID
	if [ "$1" = "$2" ]; then echo 0; else echo 65534; fi
}
top=$(guest_id "$(stat -c %u "$root/rootfs")" "$(id -u)"):$(guest_id "$(stat -c %g "$root/rootfs")" "$(id -g)")
group=0
[ -g "$root/rootfs" ] && group=$(guest_id "$(stat -c %g "$root/rootfs")" "$(id -g)")
has 0 "^owner=$top $(printf '%04d' "$(stat -c %a "$root/rootfs")")\$"
has 0 '^write=ok$'
has 0 "^owner=0:$group 0644\$"
has 0 '^remove=ok$'
has 0 '^read=No such file or directory$'
has 0 '^filled=(9[0-9]|1[01][0-9]|12[0-7])$'
cases=$((cases + 1))
[ ! -e "$root/rootfs/layered" ] && [ ! -e "$root/rootfs/big" ] &&
	[ "$(cat "$root/rootfs/srv/kept" 2>&1)" = kept ] ||
	fail "an overlay's writes reached the directory" "$(ls -l "$root/rootfs" "$root/rootfs/srv" 2>&1)"
# A setuid file of the user's is setuid root in the guest, as it is on
# chroot: qemu runs in a user namespace where the user is root, so its 9p
# server shows the user's files as root's. Outside one, root running it
# ran as the user, uid 1000 say, and mount, su and sudo with it.
cp "$probe" "$root/rootfs/suid"
chmod 4755 "$root/rootfs/suid"
# (user ...): the agent becomes it, on either class, by the guest's files.
for class in vm emu; do
	conf "user$class" "(backend $class) (command \"/probe\" \"uid\") (user \"4321:4322\")"
	name="user$class"
	boot "user$class" 120
	has 0 '^uid=4321$'
	conf "tmpfs$class" "(backend $class) (command \"/probe\" \"write\" \"/scratch/x\" \"fsflags\" \"/scratch\")" \
		'(tmpfs "/scratch:size=3M") (security (readonly_root true))'
	name="tmpfs$class"
	boot "tmpfs$class" 120
	has 0 '^write=ok$'
	has 0 '^fsflags=.* size=3$'
done

# (scratch ...): two places of one size together, as on chroot.
conf scratchvm '(backend vm) (command "/probe" "fsflags" "/a" "fsflags" "/b/c" "write" "/b/c/x") (mutable overlay)' \
	'(scratch (size "3M") (paths "/a" "/b/c"))'
name=scratchvm
boot scratchvm 120
has 0 '^fsflags=.* size=3$'
has 0 '^write=ok$'
cases=$((cases + 1))
[ "$(printf '%s\n' "$out" | grep -c ' size=3$')" = 2 ] || fail "scratchvm: not both places of the one size" "$out"

# What a container has made for it and devtmpfs does not: the links scripts
# write to, shared memory, and for a user its own stdio by path.
conf devlinks '(backend vm) (mutable overlay) (user "4321") (command "/probe" "write" "/dev/stderr" "write" "/dev/stdout" "write" "/dev/shm/x")'
name=devlinks
boot devlinks 120
has 0 '^write=ok$'
refute_out '^write=[^o]'

# (hosts ...), (dns ...), (sysctls ...) from inside the guest.
conf namesvm '(backend vm) (mutable overlay) (hosts "db.internal:10.0.0.5") (dns "9.9.9.9")' \
	'(sysctls "kernel.pid_max=70000") (command "/probe" "read" "/etc/resolv.conf" "read" "/proc/sys/kernel/pid_max")'
name=namesvm
boot namesvm 120
has 0 '^read=nameserver 9.9.9.9$'
has 0 '^read=70000$'

# A NOR flash, (media (medium (type nor))) (project.md section 3.15): the
# image the guest's /dev/mtd0, flash0, its stores in the host file at once,
# so a qemu killed mid-run -- a power cut -- keeps what was written.
truncate -s 0 "$root/nor.img"
truncate -s 16M "$root/nor.img"
conf norvm '(backend vm) (mutable overlay) (hostname "norvm") (media (medium (type nor) (source "image:./nor.img")))' \
	'(command "/probe" "read" "/sys/class/mtd/mtd0/name" "read" "/sys/class/mtd/mtd0/size"' \
	'"tell" "/dev/mtd0" "flash-kept-this" "ticks" "3000")'
name=norvm
(cd / && timeout 120 "$hull" run -f "$root/norvm.conf" > "$root/norvm.out" 2>&1) &
tries=0
until head -c 64 "$root/nor.img" | grep -aq flash-kept-this || [ "$tries" -ge 90 ]; do
	tries=$((tries + 1))
	sleep 1
done
out=$(cat "$root/norvm.out")
cases=$((cases + 1))
printf '%s\n' "$out" | grep -q '^read=flash0$' && printf '%s\n' "$out" | grep -q '^read=16777216$' ||
	fail "norvm: the guest's mtd0 is not flash0 of 16 MiB" "$out"
# The power cut, hull stop --power-cut: qemu killed, the guest told
# nothing, the machine ended at once.
out=$(timeout 30 "$hull" stop --power-cut norvm 2>&1)
got=$?
has 0 ''
wait
cases=$((cases + 1))
head -c 64 "$root/nor.img" | grep -aq '^flash-kept-this$' ||
	fail "norvm: a line told the flash is not in the image after its power cut" "$(od -c -N 32 "$root/nor.img")"
cases=$((cases + 1))
timeout 10 "$hull" ps 2>/dev/null | grep -Eq '^norvm .* exited$' ||
	fail "norvm: not ended by its power cut" "$(timeout 10 "$hull" ps 2>&1)"
# An eMMC (section 3.15), where `make qemu-emmc` has built the qemu that
# has one: mmcblk0 with its two 1 MiB boot partitions, the image holding
# them before the user area, a line told the user area there after a
# power cut, cache=directsync keeping what was written.
if [ -x "$(dirname "$hull")/qemu-emmc/build/qemu-system-x86_64" ]; then
	truncate -s 0 "$root/emmc.img"
	truncate -s $((16 * 1048576 + 2 * 1048576)) "$root/emmc.img"
	conf emmcvm '(backend vm) (mutable overlay) (hostname "emmcvm")' \
		'(media (medium (type emmc) (source "image:./emmc.img") (boot "1M")))' \
		'(command "/probe" "read" "/sys/block/mmcblk0boot0/size" "read" "/sys/block/mmcblk0/size"' \
		'"tell" "/dev/mmcblk0" "emmc-kept-this" "ticks" "3000")'
	name=emmcvm
	(cd / && timeout 120 "$hull" run -f "$root/emmcvm.conf" > "$root/emmcvm.out" 2>&1) &
	tries=0
	until dd if="$root/emmc.img" bs=1048576 skip=2 count=1 2>/dev/null | head -c 64 | grep -aq emmc-kept-this ||
	      [ "$tries" -ge 90 ]; do
		tries=$((tries + 1))
		sleep 1
	done
	out=$(timeout 30 "$hull" stop --power-cut emmcvm 2>&1)
	got=$?
	has 0 ''
	wait
	out=$(cat "$root/emmcvm.out")
	got=0
	has 0 '^read=2048$'
	has 0 '^read=32768$'
	cases=$((cases + 1))
	dd if="$root/emmc.img" bs=1048576 skip=2 count=1 2>/dev/null | head -c 64 | grep -aq '^emmc-kept-this$' ||
		fail "emmcvm: the line told the user area is not past the boot partitions after a cut" \
			"$(od -c -N 32 -j 2097152 "$root/emmc.img")"
	conf emmcbad '(backend vm) (media (medium (type emmc) (source "image:./emmcvm.conf")))'
	boot emmcbad
	name=emmcbad
	has 125 'power of two'
else
	printf 'qemu: an eMMC not tried: `make qemu-emmc` has not built its qemu\n'
fi
conf norbad '(backend vm) (media (medium (type nor) (source "image:./norvm.conf")))'
boot norbad
name=norbad
has 125 'power of two in size'
# A NAND, (type nand), and a power cut at a given operation, (power_cut N),
# on hull's own kernel, whose phram models both (kernel/phram-flash.patch):
# 16 blocks of 4 pages of 512 bytes would be under the least image, so 1 MiB
# in blocks of 16K, 64 of them, pages of 2K.
conf nandfull '(backend vm) (media (medium (type nand) (source "image:./nand.img"))) (tuning (vm (profile full)))'
truncate -s 0 "$root/nand.img"
truncate -s 1M "$root/nand.img"
rm -f "$root/nand.img.bad"
boot nandfull
name=nandfull
has 125 "is hull's own kernel's"
conf nandpast '(backend vm) (media (medium (type nand) (source "image:./nand.img") (block "16K") (bad 64)))'
boot nandpast
name=nandpast
has 125 "names a block past its image's last"
conf norpage '(backend vm) (media (medium (type nor) (source "image:./nand.img") (page "2K")))'
boot norpage
name=norpage
has 125 'a NOR flash has no pages'
conf cdrombad '(backend vm) (media (medium (type emmc) (source "image:./nand.img") (bad 1)))'
boot cdrombad
name=emmcbadblock
has 125 "media.bad: rejected: a raw flash's"
if [ -r "$(dirname "$hull")/vmlinuz-hull" ]; then
	nand='(type nand) (source "image:./nand.img") (block "16K") (bad 3) (worn 5)'
	conf nand "(backend vm) (mutable overlay) (media (medium $nand))" \
		'(command "/probe" "read" "/sys/class/mtd/mtd0/type" "read" "/sys/class/mtd/mtd0/writesize"' \
		'"read" "/sys/class/mtd/mtd0/erasesize" "flash" "/dev/mtd0" "erase:1"' \
		'"flash" "/dev/mtd0" "byte:16384" "flash" "/dev/mtd0" "fill:16384:a5"' \
		'"flash" "/dev/mtd0" "fill:16384:5f" "flash" "/dev/mtd0" "byte:16384"' \
		'"flash" "/dev/mtd0" "bad:3" "flash" "/dev/mtd0" "bad:4" "flash" "/dev/mtd0" "mark:4"' \
		'"flash" "/dev/mtd0" "erase:5" "exit" "7")'
	name=nand
	boot nand 120
	has 7 '^read=nand$'
	has 7 '^read=2048$'
	has 7 '^read=16384$'
	has 7 '^flash=erase:1 0$'
	has 7 '^flash=byte:16384 ff$'
	has 7 '^flash=fill:16384:5f 0$'
	# A program clears bits and sets none: a5 and 5f are 05.
	has 7 '^flash=byte:16384 5$'
	has 7 '^flash=bad:3 1$'
	has 7 '^flash=bad:4 0$'
	has 7 '^flash=mark:4 0$'
	has 7 '^flash=erase:5 Input/output error$'
	# The block marked bad is bad in the next run; the one the spec named
	# and no longer does is not.
	conf nandkept '(backend vm) (mutable overlay) (media (medium (type nand) (source "image:./nand.img") (block "16K")' \
		'(power_cut 99)))' \
		'(command "/probe" "flash" "/dev/mtd0" "bad:4" "flash" "/dev/mtd0" "bad:3" "flash" "/dev/mtd0" "erase:5")'
	name=nandkept
	boot nandkept 120
	has 0 '^flash=bad:4 1$'
	has 0 '^flash=bad:3 0$'
	has 0 '^flash=erase:5 0$'
	has 0 '^hull: flash0: 1 operations, its power cut at 99 not reached$'
	# The third operation torn: the erase and the first page done, the
	# second page's first half, its rest erased, and nothing after it.
	conf nandcut '(backend vm) (mutable overlay) (media (medium (type nand) (source "image:./nand.img") (block "16K")' \
		'(power_cut 3)))' \
		'(command "/probe" "flash" "/dev/mtd0" "erase:8" "flash" "/dev/mtd0" "fill:131072:11"' \
		'"flash" "/dev/mtd0" "fill:133120:22" "say" "past the cut" "flash" "/dev/mtd0" "fill:135168:33")'
	name=nandcut
	boot nandcut 120
	has 137 '^hull: flash0: power cut at operation 3, half way through the program at 0x20800, block 8$'
	refute_out 'past the cut'
	cases=$((cases + 1))
	out=$(od -An -v -tx1 -w1024 -j 131072 -N 6144 "$root/nand.img" | cut -c2-3 | tr '\n' ' ')
	[ "$out" = '11 11 22 ff ff ff ' ] || fail "nandcut: the flash is not as the cut left it" "$out"
	# The torn page is an ECC error, counted beside its bytes, until its
	# block is erased.
	conf nandtorn '(backend vm) (mutable overlay) (media (medium (type nand) (source "image:./nand.img") (block "16K")))' \
		'(command "/probe" "flash" "/dev/mtd0" "byte:131072" "flash" "/dev/mtd0" "byte:133120"' \
		'"flash" "/dev/mtd0" "erase:8" "flash" "/dev/mtd0" "byte:133121")'
	name=nandtorn
	boot nandtorn 120
	has 0 '^flash=byte:131072 11$'
	has 0 '^flash=byte:133120 122$'
	has 0 '^flash=byte:133121 ff$'
	# A block that flips bits (bitflips N): each read of it mended by the
	# ECC at its threshold, counted beside its bytes (0x200), which UBI
	# takes for a block to scrub; its neighbour not; erased, it holds.
	conf nandflip '(backend vm) (mutable overlay) (media (medium (type nand) (source "image:./nand.img") (block "16K")' \
		'(bitflips 9)))' \
		'(command "/probe" "flash" "/dev/mtd0" "byte:147456" "flash" "/dev/mtd0" "byte:163840"' \
		'"flash" "/dev/mtd0" "erase:9" "flash" "/dev/mtd0" "byte:147456")'
	name=nandflip
	boot nandflip 120
	# Whatever earlier cases left in them: the flag is the point.
	has 0 '^flash=byte:147456 2[0-9a-f]{2}$'
	has 0 '^flash=byte:163840 [0-9a-f]{1,2}$'
	has 0 '^flash=erase:9 0$'
	has 0 '^flash=byte:147456 ff$'
	conf norflip '(backend vm) (media (medium (type nor) (source "image:./nand.img") (bitflips 1)))'
	boot norflip
	name=norflip
	has 125 'a NOR flash has no ECC to mend bit flips'
	# A NOR's erase torn: its first half erased, the rest as it was.
	head -c 1048576 /dev/zero > "$root/norcut.img"
	conf norcut '(backend vm) (mutable overlay) (media (medium (type nor) (source "image:./norcut.img") (power_cut 1)))' \
		'(command "/probe" "flash" "/dev/mtd0" "erase:0" "say" "past the cut")'
	name=norcut
	boot norcut 120
	has 137 '^hull: flash0: power cut at operation 1, half way through the erase at 0x0, block 0$'
	cases=$((cases + 1))
	out=$(od -An -v -tx1 -w65536 -N 131072 "$root/norcut.img" | cut -c2-3 | tr '\n' ' ')
	[ "$out" = 'ff 00 ' ] || fail "norcut: the flash is not as the cut left it" "$out"
else
	printf 'qemu: a NAND and a power cut not tried: `make kernel` has not built hull'"'"'s kernel\n'
fi

# (stop_signal ...): what the agent sends a workload that a stop ends.
conf stopq '(backend vm) (command "/probe" "say" "up" "trap") (stop_signal "SIGQUIT") (hostname "stopq")'
(cd / && timeout 90 "$hull" run -f "$root/stopq.conf" > "$root/stopq.out" 2>&1) &
pid=$!
n=0
while [ "$n" -lt 60 ] && ! grep -q '^ready' "$root/stopq.out" 2> /dev/null; do
	sleep 1
	n=$((n + 1))
done
said=$("$hull" stop stopq 2>&1)
said="hull stop exit $? after $n s of waiting: $said"
wait "$pid"
said="$said
hull run exit $?"
cases=$((cases + 1))
grep -q '^signal=3$' "$root/stopq.out" || fail 'a vm stopped by (stop_signal ...)' "$(tail -3 "$root/stopq.out")
$said"

conf suid '(backend vm) (command "/suid" "uid" "euid" "owner" "/suid")'
name=suid
boot suid
has 0 '^uid=0$'
has 0 '^euid=0$'
has 0 '^owner=0:[0-9]+ 4755$'
rm -f "$root/rootfs/suid"
# Read-only as well, it is the share itself, read-only.
conf overro '(backend vm) (mutable overlay) (security (readonly_root true))' \
	'(command "/probe" "write" "/again")'
name=overro
boot overro
has 0 '^write=Read-only file system$'
# The host's modules, which are the guest kernel's under (profile full),
# the escape hatch for a module outside hull's set: where modprobe looks,
# read-only, and loadable, as a test of network software loads
# mac80211_hwsim and gets two radios. Its dependencies are loaded first,
# the last listed first, as modprobe does. Above an overlay their place is
# made; in a directory used in place, which has none, none is made.
release=$(uname -r)
hwsim=$(grep '/mac80211_hwsim\.ko[^:]*:' "/lib/modules/$release/modules.dep")
if [ -z "$hwsim" ]; then
	printf 'qemu: the host has no mac80211_hwsim, so its case is skipped\n'
else
	loads=
	for module in $(printf '%s\n' "${hwsim#*:}" | tr ' ' '\n' | sed '/^$/d' | tac) "${hwsim%%:*}"; do
		loads="$loads \"load\" \"$module\""
	done
	conf modules '(backend vm) (mutable overlay) (tuning (vm (profile full)))' \
		"(command \"/probe\" $loads \"list\" \"/sys/class/ieee80211\"" \
		"\"write\" \"/lib/modules/$release/written\")"
	name=modules
	boot modules
	has 0 '^load=ok$'
	has 0 '^list= phy0 phy1$'
	has 0 '^write=Read-only file system$'
	refute_out '^load=[^o]'
fi
conf inplace '(backend vm)' '(command "/probe" "say" "booted")'
name=inplace
boot inplace
has 0 '^booted$'
cases=$((cases + 1))
[ ! -e "$root/rootfs/lib" ] || fail "a modules place was made in a directory used in place" \
	"$(ls -la "$root/rootfs" 2>&1)"
# (kernel "path:FILE"): a bring-your-own kernel, booted as given from any
# path, not /boot. Proven with the host's own kernel copied elsewhere: the
# engine reads the release from the image's boot header and shares that
# release's modules, so a load succeeds and the booted osrelease is the
# copy's. A native vector, so unlike bundled it prints no emulated line.
# netcfgd's own kernels, built CONFIG_MODULES=n with drivers built in, are
# the no-modules half (section 7), which the host cannot boot and it runs.
cp "/boot/vmlinuz-$release" "$root/mykernel"
if [ -n "$hwsim" ]; then
	# The release for a grep -E pattern: . and + are its metacharacters.
	release_re=$(printf '%s' "$release" | sed 's/[][\\.^$*+?(){}|]/\\&/g')
	printf '(machine (source "dir:./rootfs") (backend vm) (mutable overlay) %s %s)\n' \
		"(tuning (vm (kernel \"path:$root/mykernel\")))" \
		"(command \"/probe\" $loads \"list\" \"/sys/class/ieee80211\" \"read\" \"/proc/sys/kernel/osrelease\")" \
		> "$root/vkernel.conf"
	name=vkernel
	boot vkernel
	has 0 '^load=ok$'
	has 0 '^list= phy0 phy1$'
	has 0 "^read=$release_re\$"
	refute_out 'vm\.kernel\.bundled: emulated'
fi
# A kernel path that is not there is refused to the host, before any boot.
printf '(machine (source "dir:./rootfs") (backend vm) %s %s)\n' \
	"(tuning (vm (kernel \"path:$root/nokernel\")))" \
	'(command "/probe" "say" "no")' > "$root/vkernelno.conf"
name=vkernelno
boot vkernelno
has 125 'the kernel at .kernel .*cannot be read'
# A readable file that is not a kernel is given to qemu as it stands, which
# refuses it: it reaches qemu rather than falling back to the host's, where a
# bundled boot would have run the command and said "booted". It carries no
# release, so write_initramfs makes a module-free initramfs for it (the
# no-modules branch) before qemu rejects the image.
head -c 4096 /dev/urandom > "$root/badkernel"
printf '(machine (source "dir:./rootfs") (backend vm) %s %s)\n' \
	"(tuning (vm (kernel \"path:$root/badkernel\")))" \
	'(command "/probe" "say" "booted")' > "$root/vkernelbad.conf"
name=vkernelbad
boot vkernelbad
cases=$((cases + 1))
[ "$got" != 0 ] || fail "vkernelbad booted a non-kernel (a bundled fallback?)" "$out"
cases=$((cases + 1))
! printf '%s\n' "$out" | grep -q '^booted$' ||
	fail "vkernelbad ran the command, so qemu did not get the given file" "$out"
# (kernel image): the image's own /hull/kernel, booted as given -- a
# different kernel version per machine, which Docker cannot do. Proven, as
# the path case is, with the host's own kernel put in the image tree: it
# boots from there, its release read and its modules loaded, and no bundled
# emulated line. A tree with no /hull/kernel is refused, and a /hull/kernel
# that is not a kernel reaches qemu rather than falling back to the host's.
rm -rf "${root:?}/vkimg"
mkdir -p "$root/vkimg/proc" "$root/vkimg/dev" "$root/vkimg/sys" "$root/vkimg/hull"
cp "$probe" "$root/vkimg/probe"
cp "/boot/vmlinuz-$release" "$root/vkimg/hull/kernel"
if [ -n "$hwsim" ]; then
	printf '(machine (source "dir:%s/vkimg") (backend vm) (mutable overlay) %s %s)\n' "$root" \
		'(tuning (vm (kernel image)))' \
		"(command \"/probe\" $loads \"list\" \"/sys/class/ieee80211\" \"read\" \"/proc/sys/kernel/osrelease\")" \
		> "$root/vkimage.conf"
	name=vkimage
	boot vkimage
	has 0 '^load=ok$'
	has 0 '^list= phy0 phy1$'
	has 0 "^read=$release_re\$"
	refute_out 'vm\.kernel\.bundled: emulated'
fi
# No /hull/kernel in the tree: refused before any boot.
printf '(machine (source "dir:./rootfs") (backend vm) %s %s)\n' \
	'(tuning (vm (kernel image)))' '(command "/probe" "say" "no")' > "$root/vkimageno.conf"
name=vkimageno
boot vkimageno
has 125 'kernel image.*/hull/kernel.*has none'
# A /hull/kernel that is not a kernel reaches qemu, not a bundled fallback.
head -c 4096 /dev/urandom > "$root/vkimg/hull/kernel"
printf '(machine (source "dir:%s/vkimg") (backend vm) %s %s)\n' "$root" \
	'(tuning (vm (kernel image)))' '(command "/probe" "say" "booted")' > "$root/vkimagebad.conf"
name=vkimagebad
boot vkimagebad
cases=$((cases + 1))
[ "$got" != 0 ] || fail "vkimagebad booted a non-kernel (a bundled fallback?)" "$out"
cases=$((cases + 1))
! printf '%s\n' "$out" | grep -q '^booted$' ||
	fail "vkimagebad ran the command, so qemu did not get the image's /hull/kernel" "$out"
rm -rf "${root:?}/vkimg"
# Appendix D's segments: a NIC each, after passt's, on the core's switch,
# with no address given, as a test of network software sets its own.
# Two vms on one hear each other in raw frames, the shouter's own MAC
# the source the hearer is given, and are answered; a third, on another
# segment at the same time, hears nothing. The name is this run's, so
# two runs at once are not on one wire.
wire="wire-$$"
conf hearer "(backend vm) (mutable overlay) (hostname \"hearer\") (segments \"$wire\")" \
	'(command "/probe" "list" "/sys/class/net" "read" "/sys/class/net/eth1/address"' \
	'"link" "eth1" "hear" "eth1")'
conf shouter "(backend vm) (mutable overlay) (hostname \"shouter\") (segments \"$wire\")" \
	'(command "/probe" "read" "/sys/class/net/eth1/address" "link" "eth1"' \
	'"shout" "eth1" "over the wire")'
conf loner "(backend vm) (mutable overlay) (hostname \"loner\") (segments \"elsewhere-$$\")" \
	'(command "/probe" "link" "eth1" "hear" "eth1")'
# The core's descriptors, counted before and after: each port goes once
# its qemu has, which it does only if the core keeps no end of its own.
# Given 20 s to settle, a qemu's end being slow to be reaped on a loaded
# host; a count that does not, lists what the core holds. The anchor is on
# a segment of its own, so that the core's switch, whose thread and wake
# pipe last as long as the core, is running before the first count: a
# core new since the last segment case, which a loaded host's idle-out
# gives, otherwise counted the switch's pipe as kept.
# A chroot machine that waits holds the core meanwhile, which would
# otherwise leave a second after the last machine, and be counted gone.
# Its ceiling is well above the cases' own: at a load of 212 they outlived
# its 120 s, and the core idled out before its descriptors were counted.
# It sleeps to just under that ceiling, killed when the cases are done:
# the probe's `wait` ends at 20 s whatever the ceiling, which at a load of
# 80 the segment cases outlived, the core counted gone again.
conf anchor "(backend chroot) (hostname \"anchor\") (segments \"anchor-$$\")" \
	'(command "/probe" "say" "ready" "sleep" "280")'
(cd / && exec timeout 300 "$hull" run -f "$root/anchor.conf" > "$root/anchor.out" 2>&1) &
anchored=$!
tries=0
until grep -q '^ready$' "$root/anchor.out" 2>/dev/null || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
core=$(head -1 "$XDG_RUNTIME_DIR/hull/core.lock" 2>/dev/null)
fds_before=$(ls "/proc/$core/fd" 2>/dev/null | wc -l)
(cd / && exec timeout 90 "$hull" run -f "$root/hearer.conf" > "$root/hearer.out" 2>&1) &
heard=$!
(cd / && exec timeout 90 "$hull" run -f "$root/loner.conf" > "$root/loner.out" 2>&1) &
lone=$!
name=shouter
boot shouter 90
wait "$heard"
heard_status=$?
wait "$lone"
has 0 '^link=up$'
has 0 '^shout=answered$'
shouter_mac=$(printf '%s\n' "$out" | sed -n 's/^read=//p')
out=$(cat "$root/hearer.out")
got=$heard_status
name=hearer
has 0 '^list= eth0 eth1 lo$'
hearer_mac=$(printf '%s\n' "$out" | sed -n 's/^read=//p')
has 0 "^hear=over the wire from $shouter_mac\$"
cases=$((cases + 1))
[ -n "$shouter_mac" ] && [ "$shouter_mac" != "$hearer_mac" ] ||
	fail "two machines on a segment share a MAC, or have none" "shouter $shouter_mac, hearer $hearer_mac"
out=$(cat "$root/loner.out")
got=0
name=loner
has 0 '^hear=nothing$'
tries=0
fds_after=$(ls "/proc/$core/fd" 2>/dev/null | wc -l)
while [ "$fds_after" -ne "$fds_before" ] && [ "$tries" -lt 80 ]; do
	tries=$((tries + 1))
	sleep 0.25
	fds_after=$(ls "/proc/$core/fd" 2>/dev/null | wc -l)
done
cases=$((cases + 1))
[ -n "$core" ] && [ -d "/proc/$core" ] && [ "$fds_before" -gt 0 ] &&
	[ "$fds_after" -eq "$fds_before" ] ||
	fail "the core kept descriptors of a segment's machines" \
		"core ${core:-none}: $fds_before before, $fds_after after
$(ls -l "/proc/$core/fd" 2>&1)"
# A chroot machine and a vm on one segment: the chroot's tap and the
# vm's NIC frame alike on the core's switch, so the chroot hears the vm
# from the vm's own MAC; and the core keeps no end of the chroot's port.
conf mixhear "(backend chroot) (hostname \"mixhear\") (network none) (segments \"$wire\")" \
	'(command "/probe" "link" "eth0" "hear" "eth0")'
(cd / && exec timeout 90 "$hull" run -f "$root/mixhear.conf" > "$root/mixhear.out" 2>&1) &
mixheard=$!
name=shouter
boot shouter 90
wait "$mixheard"
has 0 '^shout=answered$'
shouter_mac=$(printf '%s\n' "$out" | sed -n 's/^read=//p')
cases=$((cases + 1))
[ -n "$shouter_mac" ] && grep -q "^hear=over the wire from $shouter_mac\$" "$root/mixhear.out" ||
	fail "a chroot machine did not hear a vm on its segment" "vm $shouter_mac: $(cat "$root/mixhear.out")"
tries=0
fds_after=$(ls "/proc/$core/fd" 2>/dev/null | wc -l)
while [ "$fds_after" -ne "$fds_before" ] && [ "$tries" -lt 80 ]; do
	tries=$((tries + 1))
	sleep 0.25
	fds_after=$(ls "/proc/$core/fd" 2>/dev/null | wc -l)
done
cases=$((cases + 1))
[ -d "/proc/$core" ] && [ "$fds_after" -eq "$fds_before" ] ||
	fail "the core kept descriptors of a chroot machine's segment" \
		"core ${core:-none}: $fds_before before, $fds_after after
$(ls -l "/proc/$core/fd" 2>&1)"
# (devices (serial ...)): a host serial port behind the guest's ttyS0. A
# pty stands in for the port, its far end held here: the guest's line
# reaches it through qemu, as a board's console would. And a device no
# host has, refused before qemu starts.
cat > "$root/serialpty.py" <<'PY'
import os, pty, select, sys, time
master, slave = pty.openpty()
with open(sys.argv[1], "w") as f:
    f.write(os.ttyname(slave) + "\n")
heard = b""
end = time.time() + float(sys.argv[3])
while time.time() < end and b"hello from ttyS0" not in heard:
    r, _, _ = select.select([master], [], [], 0.5)
    if r:
        try:
            heard += os.read(master, 1024)
        except OSError:
            break
with open(sys.argv[2], "wb") as f:
    f.write(heard)
PY
rm -f "$root/serialpty.name" "$root/serialpty.heard"
timeout 100 python3 "$root/serialpty.py" "$root/serialpty.name" "$root/serialpty.heard" 90 &
serial_pid=$!
tries=0
until [ -s "$root/serialpty.name" ] || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
conf vmserial "(backend vm) (devices (serial \"$(cat "$root/serialpty.name" 2>/dev/null)\")) (command \"/probe\" \"tell\" \"/dev/ttyS0\" \"hello from ttyS0\")"
boot vmserial 90
has 0 '^tell=ok$'
wait "$serial_pid"
cases=$((cases + 1))
grep -q 'hello from ttyS0' "$root/serialpty.heard" 2>/dev/null ||
	fail "a vm's ttyS0 did not reach the host's serial port" "$(cat "$root/serialpty.heard" 2>&1)"
rm -f "$root/serialpty.name" "$root/serialpty.heard" "$root/serialpty.py"
conf vmusb '(backend vm) (devices (usb (device (vendor "ffff") (product "fffe")))) (command "/probe")'
boot vmusb
has 125 'no USB device ffff:fffe is plugged in'

# (network bridge) on a vm: a tap on a host bridge, which only root may
# put there, so only a core run as root takes it, or root mode, whose
# token the refusal names (check-root runs that); as this user, refused.
# As root in a user namespace of its own, unshare -rmn, whose network is
# its own: a vm on hull0 given its drawn address, the gateway and an
# address beyond the bridge reached by its route out, and a chroot
# machine's port on the same bridge reached, vm and chroot on one wire; a
# vm on a bridge of its owner's naming, eth0 up and unaddressed; and its
# tap, persistent, removed with each machine.
printf '(machine (source "dir:./rootfs") (backend vm) (mutable overlay) (network bridge) (command "/probe"))\n' \
	> "$root/vbridged.conf"
cases=$((cases + 1))
out=$(cd / && timeout 60 "$hull" run -f "$root/vbridged.conf" 2>&1)
printf '%s\n' "$out" | grep -q 'network.bridge: rejected: .*whose tap goes with qemu (--accept root:sha256:[0-9a-f]* honours it)' ||
	fail "a vm on a bridge was not refused to a core not run as root" "$out"
vcdb_at=$(python3 -c '
import sys
h = 2166136261
for b in sys.argv[1].encode():
	h = ((h ^ b) * 16777619) & 0xffffffff
h %= 256 * 254
print("172.30.%d.%d" % (h // 254, h % 254 + 1))' vcdb)
printf '(machines (vbweb %s) (vcdb %s))\n' \
	"(source \"dir:./rootfs\") (backend vm) (mutable overlay) (network bridge) (after vcdb) (command \"/probe\" \"addr\" \"eth0\" \"dial\" \"172.31.0.1\" \"9\" \"dial\" \"10.200.0.1\" \"8081\" \"dial\" \"$vcdb_at\" \"80\" \"read\" \"/etc/resolv.conf\" \"dns\" \"anything.example\" \"dnstcp\" \"anything.example\")" \
	"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (network bridge) (ready (command \"/probe\" \"listening\" \"80\") (interval \"1s\") (timeout \"60s\")) (command \"/probe\" \"serve\" \"tcp\" \"80\")" \
	> "$root/vbridge2.conf"
printf '(machine (source "dir:./rootfs") (backend vm) (mutable overlay) (network bridge) (bridge "brtest") (command "/probe" "addr" "eth0"))\n' \
	> "$root/vbrnamed.conf"
# A resolver of the test's own on the namespace's loopback, which is all a
# host with systemd-resolved gives: hull0's relay is what reaches it. It
# answers every question with one A, 192.0.2.7, over UDP and over TCP.
printf 'nameserver 127.0.0.53\n' > "$root/relay-resolv.conf"
cat > "$root/fakedns.py" <<'PY'
import socket, sys, threading
def answer(q):
    end = 12
    while q[end] != 0:
        end += 1 + q[end]
    end += 5
    r = q[:2] + b"\x81\x80" + q[4:6] + b"\x00\x01\x00\x00\x00\x00" + q[12:end]
    return r + b"\xc0\x0c\x00\x01\x00\x01\x00\x00\x00\x05\x00\x04" + bytes([192, 0, 2, 7])
def stream(c):
    c.settimeout(10)
    try:
        while True:
            n = c.recv(2, socket.MSG_WAITALL)
            if len(n) < 2:
                break
            q = c.recv(int.from_bytes(n, "big"), socket.MSG_WAITALL)
            r = answer(q)
            c.sendall(len(r).to_bytes(2, "big") + r)
    except OSError:
        pass
    c.close()
def tcp():
    t = socket.socket()
    t.bind(("127.0.0.53", 53))
    t.listen(4)
    while True:
        c, _ = t.accept()
        threading.Thread(target=stream, args=(c,), daemon=True).start()
threading.Thread(target=tcp, daemon=True).start()
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.bind(("127.0.0.53", 53))
s.settimeout(float(sys.argv[1]))
while True:
    try:
        q, a = s.recvfrom(4096)
    except socket.timeout:
        break
    s.sendto(answer(q), a)
PY
rm -rf "${root:?}/vbrrun"
mkdir -p "$root/vbrrun"
chmod 700 "$root/vbrrun"
cases=$((cases + 1))
vbridge_out=$(timeout 300 unshare -rmn --kill-child sh -c '
export XDG_RUNTIME_DIR="$2/vbrrun" HULL_CORE_IDLE=1
ip=/usr/sbin/ip
[ -x "$ip" ] || ip=/sbin/ip
mount --bind "$2/relay-resolv.conf" /etc/resolv.conf
# lo first: see the same lines of test/cli_test.sh.
"$ip" link set lo up
timeout 260 python3 "$2/fakedns.py" 250 &
"$ip" addr add 10.200.0.1/32 dev lo
timeout 200 python3 -c "
import socket
s = socket.socket()
s.bind((\"10.200.0.1\", 8081))
s.listen(1)
s.settimeout(190)
c, _ = s.accept()
c.sendall(b\"hello from beyond the bridge\\n\")
c.close()
" &
cd /
echo "== pair"; timeout 150 "$1" run -f "$2/vbridge2.conf" 2>&1
echo "== taps $("$ip" -br link | grep -c "^hv")"
"$ip" link add brtest type bridge && "$ip" link set brtest up
echo "== named"; timeout 100 "$1" run -f "$2/vbrnamed.conf" 2>&1
echo "== taps $("$ip" -br link | grep -c "^hv")"
' sh "$hull" "$root" 2>&1)
rm -rf "${root:?}/vbrrun"
vbweb_at=$(python3 -c '
import sys
h = 2166136261
for b in sys.argv[1].encode():
	h = ((h ^ b) * 16777619) & 0xffffffff
h %= 256 * 254
print("172.30.%d.%d" % (h // 254, h % 254 + 1))' vbweb)
printf '%s\n' "$vbridge_out" | grep -q "^vbweb *| addr=eth0 $(printf '%s' "$vbweb_at" | sed 's/\./\\./g')/15 up\$" &&
	printf '%s\n' "$vbridge_out" | grep -q '^vbweb *| dial 172\.31\.0\.1:9=Connection refused$' &&
	printf '%s\n' "$vbridge_out" | grep -q '^vbweb *| dial 10\.200\.0\.1:8081=hello from beyond the bridge$' &&
	printf '%s\n' "$vbridge_out" | grep -q '^vbweb *| read=nameserver 172\.31\.0\.1$' &&
	printf '%s\n' "$vbridge_out" | grep -q '^vbweb *| dns=anything\.example 192\.0\.2\.7$' &&
	printf '%s\n' "$vbridge_out" | grep -q '^vbweb *| dnstcp=anything\.example 192\.0\.2\.7$' &&
	printf '%s\n' "$vbridge_out" | grep -q "^vbweb *| dial $(printf '%s' "$vcdb_at" | sed 's/\./\\./g'):80=hello from the machine\$" ||
	fail "a vm on hull0, as root, was not addressed, routed out and on one wire with a chroot machine" "$vbridge_out"
cases=$((cases + 1))
printf '%s\n' "$vbridge_out" | grep -q '^addr=eth0 none/0 up$' &&
	[ "$(printf '%s\n' "$vbridge_out" | grep -c '^== taps 0$')" -eq 2 ] ||
	fail "a vm on a named bridge was not up and unaddressed, or its tap was left" "$vbridge_out"
# Appendix D's sibling names on a vm: a segment given a subnet is hull's
# to address, the agent setting the drawn address on the segment's NIC,
# eth1 after passt's, and binding every sibling's name over /etc/hosts; a
# datagram sent by name is answered by the sibling's own hostname.
vnamed="vnamed-$$"
printf '(machines (vweb %s) (vdb %s))\n' \
	"(source \"dir:./rootfs\") (backend vm) (mutable overlay) (segments ($vnamed (subnet \"10.86.0.0/24\"))) (command \"/probe\" \"addr\" \"eth1\" \"hosts\" \"vdb\" \"read\" \"/etc/resolv.conf\" \"ask\" \"vdb\" \"7000\" \"dns\" \"vdb\" \"dns\" \"hull-test.invalid\")" \
	"(source \"dir:./rootfs\") (backend vm) (mutable overlay) (segments ($vnamed (subnet \"10.86.0.0/24\"))) (command \"/probe\" \"addr\" \"eth1\" \"answer\" \"7000\")" \
	> "$root/vnamed.conf"
name=vnamed
boot vnamed 150
has 0 '^vweb +\| ask=vdb at 10\.86\.0\.[0-9]+: vdb$'
vdb_at=$(printf '%s\n' "$out" | sed -n 's#^vdb *| addr=eth1 \(10\.86\.0\.[0-9]*\)/24 up$#\1#p')
cases=$((cases + 1))
[ -n "$vdb_at" ] && printf '%s\n' "$out" | grep -q "^vweb *| hosts=vdb $vdb_at\$" ||
	fail "a vm was not named to its sibling at the sibling's own address" "$out"
# With passt too the vm asks hull at .1, which names its sibling and asks
# the host's resolvers the rest: a name outside answered, not REFUSED.
cases=$((cases + 1))
printf '%s\n' "$out" | grep -q '^vweb *| read=nameserver 10\.86\.0\.1$' &&
	printf '%s\n' "$out" | grep -q "^vweb *| dns=vdb $vdb_at\$" &&
	printf '%s\n' "$out" | grep -Eq '^vweb +\| dns=hull-test\.invalid rcode [0-4]$' ||
	fail "a vm with passt did not ask .1, for its sibling and, asked on, for a name outside" "$out"
# A chroot machine and a vm, both of (network none), so the vm's eth0 is
# its segment's and not passt's: each named to the other across the
# core's switch, and the chroot's datagram answered by the vm. A third, a
# vm of (network none) on a bare segment, has its eth0 left as the
# workload's: no address, not passt's, which the agent gave every eth0
# before the engine said on the command line whether passt's was there.
mixed="mixed-$$"
printf '(machines (cweb %s) (vdb %s) (vraw %s))\n' \
	"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (network none) (segments ($mixed (subnet \"10.87.0.0/24\") (subnet6 \"fd42:87::/64\"))) (command \"/probe\" \"addr\" \"eth0\" \"addr6\" \"eth0\" \"ask\" \"vdb\" \"7000\")" \
	"(source \"dir:./rootfs\") (backend vm) (mutable overlay) (network none) (segments ($mixed (subnet \"10.87.0.0/24\") (subnet6 \"fd42:87::/64\"))) (command \"/probe\" \"addr\" \"eth0\" \"addr6\" \"eth0\" \"hosts\" \"cweb\" \"read\" \"/etc/resolv.conf\" \"dns\" \"cweb\" \"dns6\" \"cweb\" \"ptr\" \"10.87.0.0\" \"ping6\" \"cweb\" \"answer\" \"7000\")" \
	"(source \"dir:./rootfs\") (backend vm) (mutable overlay) (network none) (segments \"vraw-$$\") (command \"/probe\" \"addr\" \"eth0\")" \
	> "$root/mixed.conf"
name=mixed
boot mixed 150
has 0 '^cweb +\| ask=vdb at 10\.87\.0\.[0-9]+: vdb$'
has 0 '^vdb +\| addr=eth0 10\.87\.0\.[0-9]+/24 up$'
has 0 '^vraw +\| addr=eth0 none/0 down$'
cweb_at=$(printf '%s\n' "$out" | sed -n 's#^cweb *| addr=eth0 \(10\.87\.0\.[0-9]*\)/24 up$#\1#p')
cases=$((cases + 1))
[ -n "$cweb_at" ] && printf '%s\n' "$out" | grep -q "^vdb *| hosts=cweb $cweb_at\$" &&
	printf '%s\n' "$out" | grep -q "^vdb *| answer=from $cweb_at\$" ||
	fail "a vm and a chroot machine were not named to each other across the switch" "$out"
# A vm of (network none) asks hull at its segment's .1, which names the
# chroot machine there; a reverse lookup of the subnet's own network is
# a name hull has not.
cases=$((cases + 1))
printf '%s\n' "$out" | grep -q '^vdb *| read=nameserver 10\.87\.0\.1$' &&
	printf '%s\n' "$out" | grep -q "^vdb *| dns=cweb $cweb_at\$" &&
	printf '%s\n' "$out" | grep -q '^vdb *| ptr=10\.87\.0\.0 rcode 3$' ||
	fail "a vm of (network none) was not named its sibling by hull at .1" "$out"
# The segment's IPv6 network as well: each given its IPv6 address on its
# NIC, the vm asking hull at .1 for the chroot machine's AAAA, which is
# that address, and reaching it over IPv6 across the switch.
cweb6=$(printf '%s\n' "$out" | sed -n 's#^cweb *| addr6=eth0 \(fd42:87:[0-9a-f:]*\)/64$#\1#p')
cases=$((cases + 1))
[ -n "$cweb6" ] && printf '%s\n' "$out" | grep -q '^vdb *| addr6=eth0 fd42:87:[0-9a-f:]*/64$' &&
	printf '%s\n' "$out" | grep -q "^vdb *| dns6=cweb $cweb6\$" &&
	printf '%s\n' "$out" | grep -q "^vdb *| ping=$cweb6 ok\$" ||
	fail "a vm and a chroot machine did not reach each other over IPv6" "$out"
# A segment of IPv6 alone: the vm's NIC up with its IPv6 address and no
# IPv4 one, hull at its network's ::1 its nameserver, asked there over UDP
# and TCP for the chroot machine's AAAA, which it then reaches; ::1 itself
# answering ping.
only6="only6-$$"
printf '(machines (c6 %s) (v6 %s))\n' \
	"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (network none) (segments ($only6 (subnet6 \"fd42:85::/64\"))) (command \"/probe\" \"addr6\" \"eth0\" \"sleep\" \"50\")" \
	"(source \"dir:./rootfs\") (backend vm) (mutable overlay) (network none) (segments ($only6 (subnet6 \"fd42:85::/64\"))) (command \"/probe\" \"addr6\" \"eth0\" \"read\" \"/etc/resolv.conf\" \"dns6\" \"c6\" \"dnstcp6\" \"c6\" \"ping6\" \"c6\" \"ping\" \"fd42:85::1\")" \
	> "$root/only6.conf"
name=only6
boot only6 150
has 0 '^v6 +\| read=nameserver fd42:85::1$'
c6at=$(printf '%s\n' "$out" | sed -n 's#^c6 *| addr6=eth0 \(fd42:85:[0-9a-f:]*\)/64$#\1#p')
cases=$((cases + 1))
[ -n "$c6at" ] && printf '%s\n' "$out" | grep -q '^v6 *| addr6=eth0 fd42:85:[0-9a-f:]*/64$' &&
	printf '%s\n' "$out" | grep -q "^v6 *| dns6=c6 $c6at\$" &&
	printf '%s\n' "$out" | grep -q "^v6 *| dnstcp6=c6 $c6at\$" &&
	printf '%s\n' "$out" | grep -q "^v6 *| ping=$c6at ok\$" &&
	printf '%s\n' "$out" | grep -q '^v6 *| ping=fd42:85::1 ok$' ||
	fail "a vm on a segment of IPv6 alone was not named and reached by hull at ::1" "$out"
timeout 10 "$hull" kill -s TERM anchor > /dev/null 2>&1
wait "$anchored"
# (init PATH): PID 1 is the image's init, here the probe as one, which
# reaps for ever, and the agent goes on beside it; the workload is not
# PID 1, and when it ends the image's /sbin/poweroff, the probe as one,
# ends the machine. Without one the kernel's power-off follows the grace.
mkdir -p "$dir/initroot/sbin" "$dir/initroot/proc" "$dir/initroot/dev" "$dir/initroot/sys" "$dir/initroot/run" \
	"$dir/initbare/sbin" "$dir/initbare/proc" "$dir/initbare/dev" "$dir/initbare/sys"
for d in initroot initbare; do
	cp "$probe" "$dir/$d/probe"
	cp "$probe" "$dir/$d/sbin/init"
done
cp "$probe" "$dir/initroot/sbin/poweroff"
printf '(machine (source "dir:./initroot") (backend vm) (mutable overlay) (init "/sbin/init") %s)\n' \
	'(memory "512M") (command "/probe" "target" "/proc/1/exe" "pid" "fsflags" "/run" "addr" "lo")' > "$root/inited.conf"
name=inited
started=$(date +%s)
boot inited
took=$(( $(date +%s) - started ))
has 0 '^target=/sbin/init$'
has 0 '^pid=([2-9]|[1-9][0-9]+)$'
# /run as a distribution's initramfs leaves it for its init: nosuid,
# nodev and noexec, a tenth of memory, which a unit's exec restriction
# rests on.
has 0 '^fsflags=nosuid,nodev,noexec size=(4[0-9]|5[0-9])$'
# lo as a kernel boots it, down and without an address: the agent raised
# it before it knew of the init, and the init's own boot raises it or not
# (netcfgd's 10.988 was hidden by its being up).
has 0 '^addr=lo none/0 down$'
cases=$((cases + 1))
[ "$took" -lt 15 ] || fail "a machine handed to its init took ${took}s to end, its poweroff unused" "$out"
# Through an exec, which the agent beside the init serves, and a stop.
printf '(machine (source "dir:./initroot") (backend vm) (mutable overlay) (init "/sbin/init") %s)\n' \
	'(hostname "initexec") (command "/probe" "say" "ready" "wait")' > "$root/initexec.conf"
rm -f "$root/initexec.out"
(cd / && exec timeout 60 "$hull" run -f "$root/initexec.conf" > "$root/initexec.out" 2>&1) &
initexec=$!
tries=0
until grep -q '^ready$' "$root/initexec.out" 2>/dev/null || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
xcase 0 '^target=/sbin/init$' "$hull" exec initexec /probe target /proc/1/exe
timeout 30 "$hull" stop initexec > /dev/null 2>&1
wait "$initexec"
# A stop the agent does not answer presses the power button, and hull's
# kernel powers off on it: the agent beside the init stopped by its
# workload (the probe's freeze_parent), the stop's second gone and the
# engine's five more, then system_powerdown, which the guest acts on
# through its /sbin/poweroff in well under the 20 s before qemu is killed.
if [ -r "$(dirname "$hull")/vmlinuz-hull" ]; then
	printf '(machine (source "dir:./initroot") (backend vm) (mutable overlay) (init "/sbin/init") %s)\n' \
		'(hostname "deaf") (command "/probe" "say" "ready" "sleep" "2" "freeze_parent" "sleep" "300")' \
		> "$root/deaf.conf"
	rm -f "$root/deaf.out"
	pressed=$(grep -c 'its power button is pressed' "$XDG_RUNTIME_DIR/hull/core.log" 2> /dev/null)
	acted=$(grep -c 'a machine powered off on its power button' "$XDG_RUNTIME_DIR/hull/core.log" 2> /dev/null)
	(cd / && exec timeout 90 "$hull" run -f "$root/deaf.conf" > "$root/deaf.out" 2>&1) &
	deaf=$!
	tries=0
	until grep -q '^ready$' "$root/deaf.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
		tries=$((tries + 1))
		sleep 0.25
	done
	sleep 4
	began=$(date +%s%N)
	timeout 60 "$hull" stop --timeout 1 deaf > /dev/null 2>&1
	took=$(( ($(date +%s%N) - began) / 1000000 ))
	wait "$deaf"
	cases=$((cases + 1))
	{ [ "$(grep -c 'its power button is pressed' "$XDG_RUNTIME_DIR/hull/core.log")" -gt "${pressed:-0}" ] &&
	  [ "$(grep -c 'a machine powered off on its power button' "$XDG_RUNTIME_DIR/hull/core.log")" -gt "${acted:-0}" ] &&
	  [ "$took" -ge 6000 ] && [ "$took" -lt 26000 ]; } ||
		fail "a vm whose agent did not answer its stop was not powered off by its power button, in ${took} ms" \
			"$(cat "$root/deaf.out"; tail -4 "$XDG_RUNTIME_DIR/hull/core.log")"
else
	printf 'qemu: the power button on a stop the agent does not answer not tried: no vmlinuz-hull\n'
fi
# hull stats --guest: the machine's own view from inside (section 4.10,
# B.3's (sub (what stats))), against the host's whole cost. The agent reads
# the guest's /proc: cpu the guest kernel's busy time, memory the used, io 0
# since a 9p root has no block device. Both positive, and the guest's used
# memory below the host's whole qemu.
printf '(machine (source "dir:./rootfs") (backend vm) (hostname "vstats") %s)\n' \
	'(command "/probe" "addr" "lo" "say" "ready" "wait")' > "$root/vstats.conf"
rm -f "$root/vstats.out"
(cd / && exec timeout 60 "$hull" run -f "$root/vstats.conf" > "$root/vstats.out" 2>&1) &
vstats=$!
tries=0
until grep -q '^ready$' "$root/vstats.out" 2>/dev/null || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
host_mem=$(timeout 30 "$hull" stats vstats 2>/dev/null | sed -n 's/^memory *\([0-9][0-9]*\) bytes$/\1/p')
guest_out=$(timeout 30 "$hull" stats --guest vstats 2>&1)
guest_mem=$(printf '%s\n' "$guest_out" | sed -n 's/^memory *\([0-9][0-9]*\) bytes$/\1/p')
cases=$((cases + 1))
printf '%s\n' "$guest_out" | grep -q '^cpu ' || fail "a guest's stats have no cpu line" "$guest_out"
cases=$((cases + 1))
{ [ -n "$guest_mem" ] && [ "$guest_mem" -gt 0 ]; } ||
	fail "a guest's used memory is not a positive figure" "$guest_out"
cases=$((cases + 1))
{ [ -n "$host_mem" ] && [ "$guest_mem" -lt "$host_mem" ]; } ||
	fail "a guest's used memory is not below the host's whole qemu" "guest=$guest_mem host=$host_mem"
timeout 30 "$hull" stop vstats > /dev/null 2>&1
wait "$vstats"
cases=$((cases + 1))
grep -q '^ready$' "$root/initexec.out" || fail "a machine handed to its init did not run" \
	"$(cat "$root/initexec.out")"
# Without an init the agent's lo stays up, 127.0.0.1 on it.
cases=$((cases + 1))
grep -q '^addr=lo 127.0.0.1/8 up$' "$root/vstats.out" || fail "a vm's lo was not up without an init" \
	"$(cat "$root/vstats.out")"
# No /sbin/poweroff: the kernel's, after the grace.
printf '(machine (source "dir:./initbare") (backend vm) (mutable overlay) (init "/sbin/init") %s)\n' \
	'(command "/probe" "say" "bare")' > "$root/initbare.conf"
name=initbare
started=$(date +%s)
boot initbare 90
took=$(( $(date +%s) - started ))
has 0 '^bare$'
cases=$((cases + 1))
[ "$took" -ge 18 ] && [ "$took" -lt 60 ] ||
	fail "a machine with no poweroff ended in ${took}s, not after the grace" "$out"
# An init that is not there is refused, and said.
printf '(machine (source "dir:./initroot") (backend vm) (mutable overlay) (init "/sbin/nothing") %s)\n' \
	'(command "/probe" "say" "never")' > "$root/noinit.conf"
name=noinit
boot noinit
has 125 'no init it can run'
# (layers ...) and (upper PATH) on a vm: the overlay is mounted host-side,
# in the user and mount namespace qemu runs in, and the guest's share is
# its merged tree. The layer wins, a write lands in the upper and a
# removal there as a whiteout, the template untouched, and a second
# machine sees what the first left.
rm -rf "${root:?}/vtemplate" "${root:?}/vsite" "${root:?}/vdata" "${root:?}/.vdata.hull-work"
mkdir -p "$root/vtemplate/proc" "$root/vtemplate/dev" "$root/vtemplate/sys" "$root/vsite" "$root/vdata"
cp "$probe" "$root/vtemplate/probe"
printf 'template\n' > "$root/vtemplate/a"
printf 'site\n' > "$root/vsite/a"
printf 'b\n' > "$root/vsite/b"
printf 'c\n' > "$root/vdata/c"
printf '(machine (source "dir:%s/vtemplate") (backend vm) (mutable overlay) %s %s)\n' "$root" \
	"(layers \"dir:$root/vsite\") (upper \"$root/vdata\")" \
	'(command "/probe" "read" "/proc/mounts" "read" "/a" "read" "/c" "write" "/d" "remove" "/b")' \
	> "$root/vlayered.conf"
name=vlayered
boot vlayered
# A kept (upper PATH) wants its writes on the host's disk, so the guest does
# not lay a tmpfs overlay of its own: its root is the merged 9p share written
# through to the host-side overlay's kept upper, not an overlayfs. Were it a
# guest overlay, /d below would land in a tmpfs and not in vdata. Its root,
# /proc/mounts' first line, is the share, 9p and not overlay.
has 0 '^read=root / (9p|virtiofs)'
has 0 '^read=site$'
has 0 '^read=c$'
has 0 '^remove=ok$'
cases=$((cases + 1))
[ "$(cat "$root/vtemplate/a")" = template ] && [ -e "$root/vsite/b" ] && [ -e "$root/vdata/d" ] &&
	[ -c "$root/vdata/b" ] ||
	fail "a layered vm's writes did not land in its upper alone" \
		"$(ls -la "$root/vtemplate" "$root/vsite" "$root/vdata" 2>&1)"
printf '(machine (source "dir:%s/vtemplate") (backend vm) (mutable overlay) %s %s)\n' "$root" \
	"(layers \"dir:$root/vsite\") (upper \"$root/vdata\")" \
	'(command "/probe" "read" "/b" "read" "/d")' > "$root/vrelayered.conf"
name=vrelayered
boot vrelayered
has 0 '^read=No such file or directory$'
cases=$((cases + 1))
printf '%s\n' "$out" | grep -q '^read=No such file' && printf '%s\n' "$out" | grep -qv '^read=d' ||
	fail "a second layered vm did not see what the first left" "$out"
# (owners PATH) on a vm: a stored tree's owners given back in the overlay
# qemu mounts host-side, before the guest boots, where the user's
# subordinate range is mapped into qemu's namespace from outside by
# newuidmap. Owners ask for that host-side overlay themselves, as layers
# and an upper do, so (mutable overlay) alone is enough -- no layers. A
# file the checkout holds as the user's is the manifest's owner, 101:102,
# in the guest, and still the user's on the host's disk: the chown copies
# it up into the overlay's tmpfs, so no disk keeps the given owner. Where
# the host gives the user no range it stays root's, as on chroot, the
# refusal said on qemu's log. bbq-predictor found a package's uid 997
# root's in a guest before this.
rm -rf "${root:?}/vowntmpl"
mkdir -p "$root/vowntmpl/proc" "$root/vowntmpl/dev" "$root/vowntmpl/sys"
cp "$probe" "$root/vowntmpl/probe"
printf 'given\n' > "$root/vowntmpl/given"
printf 'capable\n' > "$root/vowntmpl/capable"
chgrp "$(id -g)" "$root/vowntmpl/given" "$root/vowntmpl/capable"
printf '101\000102\000given\000' > "$root/vowners.list"
# And a file's capabilities, after its uid, which go the same ways.
printf '0,0100000200040000000000000000000000000000\0000\000capable\000' >> "$root/vowners.list"
me=$(id -un)
if grep -q "^$me:" /etc/subuid 2>/dev/null && grep -q "^$me:" /etc/subgid 2>/dev/null &&
	[ -u /usr/bin/newuidmap ] && [ -u /usr/bin/newgidmap ]; then
	vowned_owner='^owner=101:102 0[0-7]{3}$'
else
	vowned_owner='^owner=0:0 0[0-7]{3}$'
fi
printf '(machine (source "dir:%s/vowntmpl") (backend vm) (mutable overlay) %s %s)\n' "$root" \
	"(owners \"$root/vowners.list\")" \
	'(command "/probe" "owner" "/given" "read" "/proc/mounts" "cap" "/capable")' > "$root/vowned.conf"
name=vowned
boot vowned
has 0 "$vowned_owner"
# By virtiofs: qemu's 9p server refuses every security.* xattr.
if [ -n "$(command -v virtiofsd)" ] || [ -x /usr/libexec/virtiofsd ]; then
	has 0 '^cap=0100000200040000000000000000000000000000$'
fi
# And by 9p said to be lost.
sed 's/(backend vm)/(backend vm) (tuning (qemu (share 9p)))/' "$root/vowned.conf" > "$root/vowned9p.conf"
name=vowned9p
boot vowned9p
has 0 'goes by 9p, which carries none'
# The host-side overlay owners force is a read-only lower the guest overlays
# itself, so its root is an overlayfs with a tmpfs upper, not the merged 9p
# share written through: writes are fast and in the guest's memory, and the
# module place can be made. /proc/mounts' first line is that root.
has 0 '^read=overlay / overlay'
cases=$((cases + 1))
[ "$(stat -c %u "$root/vowntmpl/given")" = "$(id -u)" ] ||
	fail "an owner given in a vm reached the user's disk" "$(ls -ln "$root/vowntmpl/given")"
# Refused in place, where an owner would be one on the user's own disk and
# there is no overlay tmpfs to hold it.
printf '(machine (source "dir:%s/vowntmpl") (backend vm) %s)\n' "$root" \
	"(owners \"$root/vowners.list\") (command \"/probe\" \"say\" \"no\")" > "$root/vownedno.conf"
name=vownedno
boot vownedno
has 125 "owners are given in the overlay.s tmpfs"
# Under (projection block) the owners go into the root's image, which
# mke2fs makes from a tar of the tree as the machine sees it, so they need
# no range of the host's: given 101:102 on any host, the rest root's, and
# still the user's on disk. A stored image's owners come this way, which
# (sleep true) needs (netcfgd, cc-inbox 2026-11-11).
printf '(machine (source "dir:%s/vowntmpl") (backend vm) (mutable overlay) (projection block) %s %s)\n' \
	"$root" "(owners \"$root/vowners.list\")" \
	'(command "/probe" "owner" "/given" "owner" "/probe" "cap" "/capable")' > "$root/vownblock.conf"
name=vownblock
boot vownblock
has 0 '^cap=0100000200040000000000000000000000000000$'
has 0 '^owner=101:102 0[0-7]{3}$'
has 0 '^owner=0:0 0[0-7]{3}$'
cases=$((cases + 1))
[ "$(stat -c %u "$root/vowntmpl/given")" = "$(id -u)" ] ||
	fail "an owner given in a block root reached the user's disk" "$(ls -ln "$root/vowntmpl/given")"
rm -rf "${root:?}/vowntmpl"
# (export PATH) on a vm, by a build whose steps run on one: each step an
# overlay qemu mounts host-side, the guest writing through to it, its tree
# taken there as a tar once the step ends -- so an owner a step gives is
# kept in the manifest, as on chroot, and given back to the next step on
# a vm, with no file of it on the user's disk. Where the host gives the
# user no range there is none to keep, as for owners above.
rm -rf "${root:?}/vbase"
mkdir -p "$root/vbase/bin" "$root/vbase/proc" "$root/vbase/dev" "$root/vbase/sys" \
	"$root/vbase/tmp"
cp "$probe" "$root/vbase/bin/sh"
# Named for this run, so that the store a suite before it left does not
# hand back both steps cached and the second never runs to look.
cat > "$root/vbuilt.conf" <<BUILD
(build (base "dir:./vbase")
  (steps (step (name "give-$$") (backend vm) (run "probe write /given chown /given 101"))
         (step (name "look-$$") (backend vm) (run "probe owner /given"))
         (step (name "ask-$$") (backend vm) (network true) (run "probe read /etc/resolv.conf"))))
BUILD
if [ "$vowned_owner" = '^owner=101:102 0[0-7]{3}$' ]; then
	cases=$((cases + 1))
	out=$(cd "$root" && timeout 300 "$hull" build -f vbuilt.conf app/vbuilt 2>&1)
	got=$?
	[ "$got" = 0 ] && printf '%s\n' "$out" | grep -q '^owner=101:101 ' ||
		fail "a vm step's owner was not kept for the next" "$out"
	cases=$((cases + 1))
	printf '%s\n' "$out" | grep -q '^read=nameserver 10\.0\.2\.3$' ||
		fail "a networked vm step on a tree with no resolv.conf has none to ask" "$out"
	cases=$((cases + 1))
	out=$(timeout 30 "$hull" manifest show app/vbuilt 2>&1)
	printf '%s\n' "$out" | grep -q '(owner (gid 101) (uid 101)) (path "given")' ||
		fail "a vm step's owner is not in the manifest" "$out"
	# And the resolver made for the networked step is not in the image.
	cases=$((cases + 1))
	printf '%s\n' "$out" | grep -q '(path "etc' &&
		fail "the resolv.conf made for a vm step is in its image" "$out"
else
	printf 'qemu: this user has no subordinate range, so the vm export case is skipped\n'
fi
# A volume's files given to another user of the guest's, as a database
# gives its data: kept on the host under the user's range, by virtiofs and
# by 9p, and given back here so that the suite can remove them.
if [ "$vowned_owner" = '^owner=101:102 0[0-7]{3}$' ]; then
	mkdir -p "$root/vgiven"
	# Not in this tree's group by its directory's setgid bit, a group the
	# user's range need not map, whose files nobody in it may give away.
	chmod g-s "$root/vgiven" && chgrp "$(id -g)" "$root/vgiven"
	for share in auto 9p; do
		conf vgiven '(backend vm) (mutable overlay)' "(tuning (qemu (share $share)))" \
			"(volumes (volume (host \"$root/vgiven\") (guest \"/given\")))" \
			'(command "/probe" "write" "/given/f" "chown" "/given/f" "101" "owner" "/given/f" "chown" "/given/f" "0" "owner" "/given/f")'
		name="vgiven by $share"
		boot vgiven
		has 0 '^owner=101:101 '
		has 0 '^owner=0:0 '
	done
	rm -f "$root/vgiven/f"
	cases=$((cases + 1))
	rmdir "$root/vgiven" || fail "a vm's volume was left with files not the user's" "$(ls -lan "$root/vgiven")"
fi
rm -rf "${root:?}/vbase"
# A volume that is a file, as a container's configuration mostly is: over
# one the tree has and where it has none, read-only and written through to
# the host's, with nothing beside it shared; and with it what a program
# finds in any machine, HOME, its own name's address, a low port.
printf 'given\n' > "$root/one.txt"
conf vfile '(backend vm) (mutable overlay) (hostname "vfile")' \
	"(volumes (volume (host \"$root/one.txt\") (guest \"/etc/resolv.conf\") (mode ro)) (volume (host \"$root/one.txt\") (guest \"/opt/new/one.txt\")))" \
	'(command "/probe" "read" "/etc/resolv.conf" "read" "/opt/new/one.txt" "write" "/etc/resolv.conf" "list" "/opt/new" "env" "HOME" "hosts" "vfile" "read" "/proc/sys/net/ipv4/ip_unprivileged_port_start" "write" "/opt/new/one.txt")'
name=vfile
boot vfile
has 0 '^read=given$'
has 0 '^write=Read-only file system$'
has 0 '^HOME=/'
has 0 '^hosts=vfile 10\.0\.2\.15$'
has 0 '^read=0$'
cases=$((cases + 1))
[ "$(grep -c given "$root/one.txt")" = 0 ] && [ -f "$root/one.txt" ] && [ ! -e "$root/rootfs/opt" ] ||
	fail "a vm's file volume was not written through to the host's file alone" "$out
$(cat "$root/one.txt")"
rm -f "$root/one.txt"
# A volume that is a stack of its own, at /stk, staged host-side as the
# root's is and shared: the layer wins, writes and a whiteout in its upper
# alone; with no upper its writes are memory; read-only, it is written to
# by nothing.
rm -rf "${root:?}/vdata" "${root:?}/.vdata.hull-work"
mkdir -p "$root/vdata"
printf 'c\n' > "$root/vdata/c"
conf vstack '(backend vm) (mutable overlay)' \
	"(volumes (volume (guest \"/stk\") (layers \"dir:$root/vtemplate\" \"dir:$root/vsite\") (upper \"$root/vdata\")))" \
	'(command "/probe" "read" "/stk/a" "read" "/stk/c" "write" "/stk/d" "remove" "/stk/b")'
name=vstack
boot vstack
has 0 '^read=site$'
has 0 '^read=c$'
has 0 '^remove=ok$'
cases=$((cases + 1))
[ "$(cat "$root/vtemplate/a")" = template ] && [ -e "$root/vsite/b" ] && [ -e "$root/vdata/d" ] &&
	[ -c "$root/vdata/b" ] && [ ! -e "$root/rootfs/stk" ] ||
	fail "a vm's stacked volume's writes did not land in its upper alone" \
		"$(ls -la "$root/vtemplate" "$root/vsite" "$root/vdata" 2>&1)"
# What overlayfs left in the work directory beside the upper, mode 000,
# is given back to the user, who could not otherwise remove it.
cases=$((cases + 1))
[ -x "$root/.vdata.hull-work/work" ] ||
	fail "a kept upper's work directory was left unremovable" "$(ls -la "$root/.vdata.hull-work" 2>&1)"
conf vstackmem '(backend vm) (mutable overlay)' \
	"(volumes (volume (guest \"/stk\") (layers \"dir:$root/vtemplate\" \"dir:$root/vsite\")))" \
	'(command "/probe" "write" "/stk/e" "read" "/stk/a")'
name=vstackmem
boot vstackmem
has 0 '^write=ok$'
has 0 '^read=site$'
cases=$((cases + 1))
[ ! -e "$root/vtemplate/e" ] && [ ! -e "$root/vsite/e" ] && [ ! -e "$root/vdata/e" ] ||
	fail "a vm's stacked volume's write in memory reached a disk" ""
conf vstackro '(backend vm) (mutable overlay)' \
	"(volumes (volume (guest \"/stk\") (layers \"dir:$root/vtemplate\" \"dir:$root/vsite\") (mode ro)))" \
	'(command "/probe" "read" "/stk/a" "write" "/stk/f")'
name=vstackro
boot vstackro
has 0 '^read=site$'
has 0 '^write=Read-only file system$'
rm -rf "${root:?}/vtemplate" "${root:?}/vsite" "${root:?}/vdata" "${root:?}/.vdata.hull-work"
# A segment's port is the core's, so a machine on one cannot outlive it.
conf keptseg "(backend vm) (on_disconnect keep) (segments \"$wire\")" '(command "/probe" "say" "no")'
name=keptseg
boot keptseg
has 125 'cannot outlive the core'
rm -f "$root/rootfs/srv/kept"

# Volumes, each a share of its own, read-write and read-only.
conf vol '(backend vm) (volumes (volume (host "./data") (guest "/data")))' \
	'(command "/probe" "read" "/data/in" "write" "/data/out")'
name=vol
boot vol
has 0 '^read=from the host$'
has 0 '^write=ok$'
cases=$((cases + 1))
[ -f "$root/data/out" ] || fail "a write through a volume did not reach the host" ""
conf volro '(backend vm) (volumes (volume (host "./data") (guest "/data") (mode ro)))' \
	'(command "/probe" "write" "/data/again")'
name=volro
boot volro
has 0 '^write=Read-only file system$'

# A volume that is a filesystem image, made by mke2fs -d as the user: a
# virtio disk the agent finds by its serial and mounts, read and written
# in place and left clean; read-only, refused a write; and an image of no
# filesystem refused before any machine is made.
rm -f "$root/vol.img" "$root/junk.img"
mkdir -p "$root/imgseed"
printf 'from the image\n' > "$root/imgseed/in"
cases=$((cases + 1))
/usr/sbin/mke2fs -q -t ext4 -d "$root/imgseed" "$root/vol.img" 8M > /dev/null 2>&1 ||
	fail "mke2fs could not make the image" ""
conf volblk "(backend vm) (volumes (volume (block \"$root/vol.img\") (guest \"/img\")))" \
	'(command "/probe" "read" "/img/in" "write" "/img/out")'
name=volblk
boot volblk
has 0 '^read=from the image$'
has 0 '^write=ok$'
cases=$((cases + 1))
/usr/sbin/debugfs -R 'stat /out' "$root/vol.img" 2>&1 | grep -q 'Type: regular' ||
	fail "a write in an image volume did not reach the image" \
		"$(/usr/sbin/debugfs -R 'ls -l /' "$root/vol.img" 2>&1)"
# Unmounted as the machine ended, so its journal needs no recovery, which
# the read-only mount below could not give it.
cases=$((cases + 1))
/usr/sbin/dumpe2fs -h "$root/vol.img" 2>/dev/null | grep '^Filesystem features:' | grep -q needs_recovery &&
	fail "an image volume was left needing recovery" \
		"$(/usr/sbin/dumpe2fs -h "$root/vol.img" 2>&1 | grep -E 'features|state')"
conf volblkro "(backend vm) (volumes (volume (block \"$root/vol.img\") (guest \"/img\") (mode ro)))" \
	'(command "/probe" "read" "/img/in" "write" "/img/again")'
name=volblkro
boot volblkro
has 0 '^read=from the image$'
has 0 '^write=Read-only file system$'
head -c 1048576 /dev/zero > "$root/junk.img"
conf volblkjunk "(backend vm) (volumes (volume (block \"$root/junk.img\") (guest \"/img\")))" \
	'(command "/probe" "say" "no")'
name=volblkjunk
boot volblkjunk
has 125 'not an image of a filesystem the guest mounts'
rm -f "$root/vol.img" "$root/junk.img" "$root/imgseed/in"
rmdir "$root/imgseed"

# hull commit of a running vm: its root as it is now, a tar the agent
# writes in the guest, the workload's write in its overlay's memory there.
rm -f "$root/vlive.out"
conf vlive '(backend vm) (mutable overlay) (hostname "vlive")' \
	'(command "/probe" "write" "/made-in-vm" "say" "ready" "sleep" "60")'
(cd / && exec timeout -k 2 120 "$hull" run -f "$root/vlive.conf" > "$root/vlive.out" 2>&1) &
vlive=$!
tries=0
until grep -q '^ready$' "$root/vlive.out" 2>/dev/null || [ "$tries" -ge 240 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
vid=$(timeout 10 "$hull" ps | awk '$3 == "qemu" && $5 == "running" {print $1; exit}')
cases=$((cases + 1))
committed=$(timeout 90 "$hull" commit "${vid:-none}" vlive/1 2>&1)
shown=$(timeout 30 "$hull" manifest show vlive/1 2>&1)
printf '%s\n' "$committed" | grep -Eq '^vlive/1 sha256:[0-9a-f]{64}$' &&
	printf '%s\n' "$shown" | grep -q '(path "made-in-vm")' ||
	fail "a running vm was not committed with its own write" "$vid $committed $shown"
timeout 30 "$hull" stop "${vid:-none}" > /dev/null 2>&1
wait "$vlive"

# (projection block), section 3.9: the root an ext4 image of the
# directory, built by mke2fs -d as the machine starts, a virtio disk the
# agent mounts; the machine's write the image's, and not the directory's.
# (mutable direct) under it, with no writeback, refused at plan.
conf vblock '(backend vm) (mutable overlay) (projection block)' \
	'(command "/probe" "write" "/made-on-block" "read" "/proc/mounts" "owner" "/probe")'
name=vblock
boot vblock 120
has 0 '^read=/dev/vda / ext4 rw'
# The user's files root's in the image, as a shared tree shows them, where
# mke2fs -d of the directory had kept the user's uid.
has 0 '^owner=0:0 0[0-7]{3}$'
has 0 '^write=ok$'
cases=$((cases + 1))
[ ! -e "$root/rootfs/made-on-block" ] ||
	fail "a block projection's write reached the directory" ""
printf '(machine (source "dir:./rootfs") (backend vm) (mutable direct) (projection block) (command "/probe"))\n' \
	> "$root/vblockdirect.conf"
cases=$((cases + 1))
out=$(cd / && timeout 20 "$hull" plan -f "$root/vblockdirect.conf" 2>&1)
[ $? = 1 ] && printf '%s\n' "$out" | grep -q 'writeback: rejected: (mutable direct) under a block projection needs' ||
	fail "(mutable direct) under a block projection was not refused" "$out"
# (writeback sync-on-stop), section 3.9's rule 2: the image's tree made
# the directory's once the guest has powered off clean -- a file stamped,
# a directory and a file made, a file and a directory removed -- with a
# file the run did not touch left as it was, its inode the same, and a
# FIFO, which the dump cannot carry, kept; nothing the agent would make
# in a scratch root (lost+found, /etc) made in the user's tree. Without
# a block projection, refused at start.
rm -rf "$root/wbroot"
mkdir -p "$root/wbroot/proc" "$root/wbroot/dev" "$root/wbroot/sys" "$root/wbroot/olddir"
cp "$probe" "$root/wbroot/probe"
printf 'keep\n' > "$root/wbroot/keep.txt"
printf 'gone\n' > "$root/wbroot/gone.txt"
printf 'in\n' > "$root/wbroot/olddir/inner"
mkfifo "$root/wbroot/fifo"
wbinode=$(ls -i "$root/wbroot/keep.txt" | cut -d' ' -f1)
printf '(machine (source "dir:./wbroot") (backend vm) (projection block) (mutable direct) %s %s)\n' \
	'(writeback sync-on-stop)' \
	'(command "/probe" "stamp" "/stamped" "mkdir" "/newdir" "write" "/newdir/empty" "remove" "/gone.txt" "remove" "/olddir/inner" "rmdir" "/olddir")' \
	> "$root/vwriteback.conf"
name=vwriteback
boot vwriteback 120
has 0 '^rmdir=ok$'
cases=$((cases + 1))
[ -s "$root/wbroot/stamped" ] && [ -f "$root/wbroot/newdir/empty" ] &&
	[ ! -e "$root/wbroot/gone.txt" ] && [ ! -e "$root/wbroot/olddir" ] ||
	fail "the run's writes did not reach the directory" "$(ls -lR "$root/wbroot" 2>&1)"
cases=$((cases + 1))
[ "$(cat "$root/wbroot/keep.txt")" = keep ] &&
	[ "$(ls -i "$root/wbroot/keep.txt" | cut -d' ' -f1)" = "$wbinode" ] && [ -p "$root/wbroot/fifo" ] &&
	[ ! -e "$root/wbroot/lost+found" ] && [ ! -e "$root/wbroot/etc" ] ||
	fail "writeback touched what the run did not" "$(ls -liR "$root/wbroot" 2>&1)"
printf '(machine (source "dir:./wbroot") (backend vm) (mutable direct) (writeback sync-on-stop) (command "/probe"))\n' \
	> "$root/vwbshare.conf"
name='(writeback sync-on-stop) without a block projection'
boot vwbshare 60
has 125 'needs \(projection block\) and \(mutable direct\)'
rm -rf "$root/wbroot"

# (sleep true): the guest's own suspend to RAM, ACPI S3 on q35, woken by
# its RTC's alarm. CLOCK_BOOTTIME runs ahead of CLOCK_MONOTONIC only across
# a real suspend, which a vm paused by its host would not show; and the
# machine goes on after, its block root and its agent's port back. Its
# conditions refused at start, each saying why: a shared root, which
# Linux's 9p and virtiofs cannot carry across a suspend, and a vsock.
conf vsleep '(backend vm) (mutable overlay) (projection block) (sleep true)' \
	'(command "/probe" "suspend" "mem" "4" "write" "/after-sleep")'
name=vsleep
boot vsleep 120
has 0 '^asleep=[2-9]$'
has 0 '^write=ok$'
for refused in 'share:(mutable overlay) (sleep true):wants (projection block)' \
	'vsock:(mutable overlay) (projection block) (sleep true) (tuning (qemu (transport vsock))):a vsock is reset by a suspend'; do
	conf vsleepno "(backend vm) $(printf '%s' "$refused" | cut -d: -f2)" '(command "/probe")'
	cases=$((cases + 1))
	out=$(cd / && timeout 60 "$hull" run -f "$root/vsleepno.conf" 2>&1)
	[ $? != 0 ] && printf '%s\n' "$out" | grep -q "$(printf '%s' "$refused" | cut -d: -f3)" ||
		fail "(sleep true) with a ${refused%%:*} was not refused saying why" "$out"
done
# Hibernation, S4: the guest writes its image to the swap hull gives a
# sleeping machine and powers off; hull sees the image there, starts a new
# qemu on the same disks, and the guest's kernel restores it, the probe
# that hibernated going on in the same process, its boot clock ahead.
printf '(machine (source "dir:./rootfs") (backend vm) (mutable overlay) (projection block) (sleep true) (memory "256M") (command "/probe" "write" "/before" "suspend" "disk" "1" "say" "resumed"))\n' \
	> "$root/vs4.conf"
cases=$((cases + 1))
out=$(cd / && timeout 240 "$hull" run -f "$root/vs4.conf" 2>&1)
got=$?
[ "$got" = 0 ] && printf '%s\n' "$out" | grep -q '^asleep=[1-9]' &&
	printf '%s\n' "$out" | grep -q '^resumed$' &&
	grep -q 'a machine hibernated, and its qemu is started again' "$XDG_RUNTIME_DIR/hull/core.log" ||
	fail "a hibernated machine was not resumed by a new qemu" "$got $out
$(tail -3 "$XDG_RUNTIME_DIR/hull/core.log")"
# `hull wake ID`: the guest asleep for ten minutes by its alarm, woken by
# the host instead, as a lid opened, once qemu says it is suspended; a
# wake in the three seconds before it sleeps refused, saying the guest is
# not asleep.
printf '(machine (hostname "vlid") (source "dir:./rootfs") (backend vm) (mutable overlay) (projection block) (sleep true) (command "/probe" "sleep" "3" "suspend" "mem" "600" "say" "woken"))\n' \
	> "$root/vlid.conf"
(cd / && exec timeout -k 2 120 "$hull" run -f "$root/vlid.conf" > "$root/vlid.out" 2>&1) &
vlid=$!
tries=0
until timeout 10 "$hull" ps 2>/dev/null | grep -q '^vlid .*running' || [ "$tries" -ge 60 ]; do
	tries=$((tries + 1))
	sleep 0.5
done
early=$(timeout 10 "$hull" wake vlid 2>&1)
tries=0
until timeout 10 "$hull" wake vlid > /dev/null 2>&1 || [ "$tries" -ge 60 ]; do
	tries=$((tries + 1))
	sleep 0.5
done
wait "$vlid"
cases=$((cases + 1))
printf '%s\n' "$early" | grep -q 'not asleep' && grep -q '^asleep=' "$root/vlid.out" &&
	grep -q '^woken$' "$root/vlid.out" ||
	fail "hull wake did not wake a sleeping guest, or woke one not asleep" \
		"$early $(cat "$root/vlid.out")"

# Twice to RAM: the second is a sleep as the first was, and the guest
# powers off at once after, which on a q35 is hull's ACPI table's doing
# (engine/wake.asl): without it SeaBIOS leaves the power management ports
# unmapped, the second returns in a moment, and the end takes the 10 s
# after which qemu is killed.
conf vtwice '(backend vm) (mutable overlay) (projection block) (sleep true)' \
	'(command "/probe" "suspend" "mem" "4" "suspend" "mem" "4" "say" "resumed")'
cases=$((cases + 1))
out=$(cd / && timeout 120 "$hull" run -f "$root/vtwice.conf" 2>&1)
[ "$(printf '%s\n' "$out" | grep -c '^asleep=[2-9]$')" = 2 ] && printf '%s\n' "$out" | grep -q '^resumed$' ||
	fail "a guest did not suspend to RAM twice" "$out"
# To idle, `freeze`: woken by its clock's alarm, twice over, and by `hull
# wake` from one ten minutes on. The kernel's own count of its sleeps says
# they were sleeps: its clocks do not, a guest's idle being too shallow
# for Linux to stop them.
conf vfreeze '(backend vm) (mutable overlay) (projection block) (sleep true)' \
	'(command "/probe" "suspend" "freeze" "5" "suspend" "freeze" "5" "read" "/sys/power/suspend_stats/success")'
cases=$((cases + 1))
began=$(date +%s)
out=$(cd / && timeout 60 "$hull" run -f "$root/vfreeze.conf" 2>&1)
took=$(($(date +%s) - began))
printf '%s\n' "$out" | grep -q '^read=2$' && [ "$took" -ge 10 ] &&
	grep -q "a machine asleep to idle is woken by its clock's alarm" "$XDG_RUNTIME_DIR/hull/core.log" ||
	fail "a guest asleep to idle was not woken by its clock" "$took s: $out
$(tail -3 "$XDG_RUNTIME_DIR/hull/core.log")"
printf '(machine (hostname "vnap") (source "dir:./rootfs") (backend vm) (mutable overlay) (projection block) (sleep true) (command "/probe" "suspend" "freeze" "600" "say" "woken"))\n' \
	> "$root/vnap.conf"
(cd / && exec timeout -k 2 90 "$hull" run -f "$root/vnap.conf" > "$root/vnap.out" 2>&1) &
vnap=$!
tries=0
until timeout 10 "$hull" wake vnap > /dev/null 2>&1 || [ "$tries" -ge 60 ]; do
	tries=$((tries + 1))
	sleep 0.5
done
wait "$vnap"
cases=$((cases + 1))
grep -q '^woken$' "$root/vnap.out" ||
	fail "hull wake did not wake a guest asleep to idle" "$(cat "$root/vnap.out")"

# Every sleep after a hibernation, at once, its agent given no moment to
# speak between them: to RAM, and to idle, each woken by its clock.
conf vsleeps '(backend vm) (mutable overlay) (projection block) (sleep true)' \
	'(command "/probe" "suspend" "freeze" "3" "suspend" "disk" "3" "suspend" "mem" "3" "suspend" "freeze" "3" "say" "resumed")'
cases=$((cases + 1))
out=$(cd / && timeout 120 "$hull" run -f "$root/vsleeps.conf" 2>&1)
[ "$(printf '%s\n' "$out" | grep -c '^asleep=')" = 4 ] && printf '%s\n' "$out" | grep -q '^resumed$' ||
	fail "a guest did not sleep each way after the other" "$out"

# (wake lan rtc), for fuzznet's hostup (holder, 2026-12-13): a machine
# whose guest powers off is held, `off`, not ended, and powered on again
# -- a fresh boot, its command run again from the spec -- by `hull wake`,
# by a Wake-on-LAN magic packet for its NIC that a peer sends on its
# segment, or by its clock's alarm, as a PC's firmware powers on for one.
# A magic packet for another MAC wakes nothing, and a stop while off ends
# it with its last boot's status.
wakewire="wakewire-$$"
# off_after NAME BOOTS: wait until NAME has booted BOOTS times and is off.
off_after() {
	tries=0
	until [ "$(grep -c '^booted$' "$root/$1.out" 2>/dev/null)" -ge "$2" ] &&
	      timeout 10 "$hull" ps 2>/dev/null | grep -q "^$1 .* off" || [ "$tries" -ge 240 ]; do
		tries=$((tries + 1))
		sleep 0.5
	done
}
conf vwol "(backend vm) (mutable overlay) (hostname \"vwol\") (segments \"$wakewire\") (wake lan)" \
	'(command "/probe" "read" "/sys/class/net/eth1/address" "say" "booted")'
(cd / && exec timeout -k 2 300 "$hull" run -f "$root/vwol.conf" > "$root/vwol.out" 2>&1) &
vwol=$!
off_after vwol 1
cases=$((cases + 1))
timeout 10 "$hull" ps 2>/dev/null | grep -q '^vwol .* off' ||
	fail "a machine that wakes by LAN was not off once its guest powered off" \
		"$(timeout 10 "$hull" ps 2>&1) $(cat "$root/vwol.out")"
wol_mac=$(sed -n 's/^read=//p' "$root/vwol.out" | head -1)
cases=$((cases + 1))
said=$(timeout 30 "$hull" wake vwol 2>&1) || fail "hull wake refused a machine that was off" "$said"
off_after vwol 2
cases=$((cases + 1))
[ "$(grep -c '^booted$' "$root/vwol.out")" = 2 ] ||
	fail "hull wake did not power on a machine that was off" "$(cat "$root/vwol.out")"
conf vwolpeer "(backend vm) (mutable overlay) (hostname \"vwolpeer\") (segments \"$wakewire\")" \
	"(command \"/probe\" \"link\" \"eth1\" \"magic\" \"eth1\" \"02:00:00:00:00:01\" \"sleep\" \"3\" \"magic\" \"eth1\" \"$wol_mac\")"
name=vwolpeer
boot vwolpeer 90
has 0 '^magic=sent$'
off_after vwol 3
cases=$((cases + 1))
[ "$(grep -c '^booted$' "$root/vwol.out")" = 3 ] &&
	grep -q 'woke by a magic packet' "$XDG_RUNTIME_DIR/hull/core.log" ||
	fail "a magic packet for its MAC did not power on a machine that was off, or another did" \
		"$(cat "$root/vwol.out") $(grep -i magic "$XDG_RUNTIME_DIR/hull/core.log" | tail -3)"
cases=$((cases + 1))
[ "$(grep -c 'woke by a magic packet' "$XDG_RUNTIME_DIR/hull/core.log")" = 1 ] ||
	fail "a magic packet for another MAC woke the machine too" \
		"$(grep -i magic "$XDG_RUNTIME_DIR/hull/core.log")"
timeout 60 "$hull" stop vwol > /dev/null 2>&1
wait "$vwol"
vwol_status=$?
cases=$((cases + 1))
[ "$vwol_status" = 0 ] || fail "a machine stopped while off did not end with its last boot's status" \
	"$vwol_status $(cat "$root/vwol.out")"
# A guest that powers itself off, as `poweroff -f` does, with no word
# from its agent -- fuzznet's --switch-off: qemu holds its port open, so
# the engine asks qemu, and the machine is off all the same.
conf vpoff "(backend vm) (mutable overlay) (hostname \"vpoff\") (segments \"$wakewire\") (wake lan)" \
	'(command "/probe" "say" "booted" "poweroff" "sleep" "60" "say" "not off")'
(cd / && exec timeout -k 2 300 "$hull" run -f "$root/vpoff.conf" > "$root/vpoff.out" 2>&1) &
vpoff=$!
off_after vpoff 1
cases=$((cases + 1))
timeout 10 "$hull" ps 2>/dev/null | grep -q '^vpoff .* off' && ! grep -q '^not off$' "$root/vpoff.out" ||
	fail "a guest that powered itself off was not off" "$(timeout 10 "$hull" ps 2>&1) $(cat "$root/vpoff.out")"
timeout 60 "$hull" stop vpoff > /dev/null 2>&1
wait "$vpoff"
# Its clock's alarm, set by the guest before it powers off as `rtcwake -m
# no` sets it: off for those seconds, then on -- on hull's kernel, a
# microvm given its clock, and on the host's under (profile full), q35's.
for profile in '' '(tuning (vm (profile full)))'; do
	conf vrtc '(backend vm) (mutable overlay) (hostname "vrtc") (wake rtc)' "$profile" \
		'(command "/probe" "say" "booted" "wakealarm" "6")'
	: > "$root/vrtc.out"
	(cd / && exec timeout -k 2 300 "$hull" run -f "$root/vrtc.conf" > "$root/vrtc.out" 2>&1) &
	vrtc=$!
	off_after vrtc 1
	rtc_off=$(date +%s)
	off_after vrtc 2
	rtc_on=$(date +%s)
	cases=$((cases + 1))
	grep -q '^wakealarm=ok$' "$root/vrtc.out" && [ "$(grep -c '^booted$' "$root/vrtc.out")" -ge 2 ] &&
		[ $((rtc_on - rtc_off)) -ge 2 ] ||
		fail "a machine off was not powered on by its clock's alarm${profile:+ under $profile}" \
			"$((rtc_on - rtc_off)) s; $(cat "$root/vrtc.out") $(grep 'machine is off' "$XDG_RUNTIME_DIR/hull/core.log" | tail -2)"
	timeout 30 "$hull" stop vrtc > /dev/null 2>&1
	wait "$vrtc"
done
# A sleeping machine that wakes by LAN: asleep in S3 with ten minutes on
# its alarm, woken by a peer's magic packet, as a NIC armed for it wakes
# a PC; and hibernated, S4, off until a magic packet rather than resumed
# at once, then resumed, the same probe going on.
conf vs3wol "(backend vm) (mutable overlay) (projection block) (sleep true) (hostname \"vs3wol\") (segments \"$wakewire\") (wake lan)" \
	'(command "/probe" "read" "/sys/class/net/eth1/address" "say" "sleeping" "suspend" "mem" "600" "say" "woken")'
(cd / && exec timeout -k 2 200 "$hull" run -f "$root/vs3wol.conf" > "$root/vs3wol.out" 2>&1) &
vs3wol=$!
tries=0
until grep -q '^sleeping$' "$root/vs3wol.out" 2>/dev/null || [ "$tries" -ge 120 ]; do
	tries=$((tries + 1))
	sleep 0.5
done
sleep 6
conf vwolpeer "(backend vm) (mutable overlay) (hostname \"vwolpeer\") (segments \"$wakewire\")" \
	"(command \"/probe\" \"link\" \"eth1\" \"magic\" \"eth1\" \"$(sed -n 's/^read=//p' "$root/vs3wol.out" | head -1)\")"
name=vwolpeer
boot vwolpeer 90
has 0 '^magic=sent$'
# It ends its command and powers off, and is held `off` for a wake.
off=0
until { grep -q '^woken$' "$root/vs3wol.out" && timeout 10 "$hull" ps 2>/dev/null | grep -q '^vs3wol .* off'; } ||
      [ "$off" -ge 60 ]; do
	off=$((off + 1))
	sleep 0.5
done
timeout 30 "$hull" stop vs3wol > /dev/null 2>&1
wait "$vs3wol"
cases=$((cases + 1))
grep -q '^asleep=' "$root/vs3wol.out" && grep -q '^woken$' "$root/vs3wol.out" &&
	grep -q 'asleep woke by a magic packet' "$XDG_RUNTIME_DIR/hull/core.log" ||
	fail "a magic packet did not wake a guest asleep in S3" "$(cat "$root/vs3wol.out")"
conf vs4wol "(backend vm) (mutable overlay) (projection block) (sleep true) (memory \"256M\") (hostname \"vs4wol\") (segments \"$wakewire\") (wake lan)" \
	'(command "/probe" "read" "/sys/class/net/eth1/address" "say" "hibernating" "suspend" "disk" "1" "say" "resumed")'
(cd / && exec timeout -k 2 300 "$hull" run -f "$root/vs4wol.conf" > "$root/vs4wol.out" 2>&1) &
vs4wol=$!
tries=0
until timeout 10 "$hull" ps 2>/dev/null | grep -q '^vs4wol .* off' || [ "$tries" -ge 240 ]; do
	tries=$((tries + 1))
	sleep 0.5
done
sleep 4
cases=$((cases + 1))
! grep -q '^resumed$' "$root/vs4wol.out" ||
	fail "a hibernated machine that wakes was resumed before a wake" "$(cat "$root/vs4wol.out")"
conf vwolpeer "(backend vm) (mutable overlay) (hostname \"vwolpeer\") (segments \"$wakewire\")" \
	"(command \"/probe\" \"link\" \"eth1\" \"magic\" \"eth1\" \"$(sed -n 's/^read=//p' "$root/vs4wol.out" | head -1)\")"
name=vwolpeer
boot vwolpeer 90
tries=0
until grep -q '^resumed$' "$root/vs4wol.out" || [ "$tries" -ge 120 ]; do
	tries=$((tries + 1))
	sleep 0.5
done
cases=$((cases + 1))
grep -q '^asleep=' "$root/vs4wol.out" && grep -q '^resumed$' "$root/vs4wol.out" &&
	[ "$(grep -c '^hibernating$' "$root/vs4wol.out")" = 1 ] ||
	fail "a hibernated machine was not resumed by a magic packet, in the same process" \
		"$(cat "$root/vs4wol.out")"
timeout 60 "$hull" stop vs4wol > /dev/null 2>&1
wait "$vs4wol"

# The network, out, through passt as the user: the machine's own lo, the
# host's DNS, and the host's address; but not the host's loopback. Two
# listeners on the host, each taking one connection within 15 seconds,
# say their ports first and then who came.
hostaddr=$(ip -4 route get 1.1.1.1 2>/dev/null | sed -n 's/.* src \([0-9.]*\).*/\1/p')
[ -n "$hostaddr" ] || hostaddr=$(hostname -I 2>/dev/null | tr ' ' '\n' | grep -m1 -E '^[0-9.]+$')
rm -f "$root/listen.out"
timeout 20 python3 -c '
import socket, sys, threading
def listen(address):
    s = socket.socket()
    s.bind((address, 0))
    s.listen()
    s.settimeout(15)
    return s
def take(s, greeting, name):
    try:
        c, _ = s.accept()
        c.sendall(greeting)
        c.close()
        print(name, "came", flush=True)
    except OSError:
        pass
outside = listen(sys.argv[1] or "127.0.0.1")
inside = listen("127.0.0.1")
print(outside.getsockname()[1], inside.getsockname()[1], flush=True)
threads = [threading.Thread(target=take, args=(outside, b"hello from the host\n", "host")),
           threading.Thread(target=take, args=(inside, b"the host loopback\n", "loopback"))]
[t.start() for t in threads]
[t.join() for t in threads]' "$hostaddr" > "$root/listen.out" 2>&1 &
listener=$!
tries=0
until [ -s "$root/listen.out" ] || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.1
done
read -r outside inside < "$root/listen.out"
conf net '(backend vm) (command "/probe" "read" "/etc/resolv.conf" "dial" "127.0.0.1" "9"' \
	"\"dial\" \"10.0.2.2\" \"$inside\" \"dial\" \"${hostaddr:-127.0.0.1}\" \"$outside\"" \
	'"resolve" "10.0.2.3" "hull-test.invalid")'
name=net
boot net
has 0 '^read=nameserver 10\.0\.2\.3$'
net_out=$out
net_got=$got
# A tree with none, as most container images are, and one where it is a
# link that leads nowhere here, as systemd-resolved's host has it.
rm -rf "${root:?}/noresolv"
mkdir -p "$root/noresolv/proc" "$root/noresolv/dev" "$root/noresolv/sys" "$root/noresolv/tmp"
cp "$probe" "$root/noresolv/probe"
for resolver in none link; do
	[ "$resolver" = none ] || { mkdir "$root/noresolv/etc" &&
		ln -s ../run/systemd/resolve/stub-resolv.conf "$root/noresolv/etc/resolv.conf"; }
	printf '(machine (source "dir:./noresolv") (backend vm) (mutable overlay) (command "/probe" "read" "/etc/resolv.conf"))\n' \
		> "$root/noresolv.conf"
	name="noresolv $resolver"
	boot noresolv
	has 0 '^read=nameserver 10\.0\.2\.3$'
done
rm -rf "${root:?}/noresolv"
name=net
out=$net_out
got=$net_got
# lo is up: nothing listens, where with lo down the dial times out.
has 0 '^dial 127\.0\.0\.1:9=Connection refused$'
# Any answer: the host's resolver need not reach anything further.
has 0 '^resolve=rcode [0-9]+ answers [0-9]+$'
if [ -n "$hostaddr" ]; then
	has 0 "^dial ${hostaddr}:${outside}=hello from the host\$"
else
	printf 'qemu: the host has no address but loopback; the dial out is not tried\n'
fi
cases=$((cases + 1))
if printf '%s\n' "$out" | grep -q '=the host loopback$'; then
	fail "a machine reached the host's loopback through its gateway" "$out"
fi
# The machine has ended, so nothing more can come.
kill "$listener" 2>/dev/null
wait "$listener" 2>/dev/null
cases=$((cases + 1))
if grep -q '^loopback came' "$root/listen.out"; then
	fail "the host's loopback listener was reached" "$(cat "$root/listen.out")"
fi
# (gateway true): a vm of (network none), its eth0 its segment's, has
# the segment's .1 as its way out, a passt of its own behind it (Appendix
# D): the host's own address reached through it, and .1 asking on for it
# a name outside, which it refuses a machine with no way out.
if [ -n "$hostaddr" ]; then
	rm -f "$root/gwlisten.out"
	timeout 60 python3 -c '
import socket, sys
s = socket.socket()
s.bind((sys.argv[1], 0))
s.listen(1)
s.settimeout(50)
print(s.getsockname()[1], flush=True)
c, _ = s.accept()
c.sendall(b"out through .1\n")
c.close()' "$hostaddr" > "$root/gwlisten.out" 2>&1 &
	gw_listener=$!
	tries=0
	until [ -s "$root/gwlisten.out" ] || [ "$tries" -ge 40 ]; do
		tries=$((tries + 1))
		sleep 0.1
	done
	gw_port=$(head -1 "$root/gwlisten.out")
	conf vgateway "(backend vm) (mutable overlay) (network none) (segments (vgw-$$ (subnet \"10.91.0.0/24\") (gateway true))) (command \"/probe\" \"dial\" \"$hostaddr\" \"$gw_port\" \"resolve\" \"10.91.0.1\" \"hull-test.invalid\")"
	name=vgateway
	boot vgateway
	has 0 "^dial $hostaddr:$gw_port=out through \\.1\$"
	has 0 '^resolve=rcode [0-4] '
	kill "$gw_listener" 2>/dev/null
	wait "$gw_listener" 2>/dev/null
else
	printf 'qemu: the host has no address but loopback; the way out through .1 is not tried\n'
fi
# (gateway true) at ::1, by IPv6, in a namespace whose host side has
# IPv6 (test/gateway_net.sh): a vm of a segment of IPv6 alone and one of
# both families reaching the host's addresses through the agent's routes.
mkdir -p "$root/gw6run"
chmod 700 "$root/gw6run"
printf '(machines (v6-only %s) (v6-both %s))\n' \
	"(source \"dir:./rootfs\") (backend vm) (mutable overlay) (network none) (segments (v6only-$$ (subnet6 \"fd42:92::/64\") (gateway true))) (command \"/probe\" \"dial\" \"2001:db8:7::10\" \"7777\")" \
	"(source \"dir:./rootfs\") (backend vm) (mutable overlay) (network none) (segments (v6both-$$ (subnet \"10.90.0.0/24\") (subnet6 \"fd42:90::/64\") (gateway true))) (command \"/probe\" \"dial\" \"2001:db8:7::10\" \"7777\" \"dial\" \"192.0.2.10\" \"7778\")" \
	> "$root/vgateway6.conf"
name=vgateway6
out=$(timeout 150 unshare -rn sh "$(dirname "$0")/gateway_net.sh" "$hull" "$root/vgateway6.conf" \
	"$root/gw6run" 2>&1)
got=$?
has 0 '^v6-only +\| dial 2001:db8:7::10:7777=out through ::1$'
has 0 '^v6-both +\| dial 2001:db8:7::10:7777=out through ::1$'
has 0 '^v6-both +\| dial 192\.0\.2\.10:7778=out through \.1$'
sleep 3
rm -rf "${root:?}/gw6run"

# Ports, from the machine's address, each connection an agent channel to the
# machine's own address. Six free ports; the machine serves five in
# turn, and nothing holds the fourth's guest port. The client takes them
# in the same order and tries each again until the probe is listening,
# since a connection the agent is refused reaches the client as a close.
# The fifth's client goes after 100 kB of 20 MB, which the machine must
# hear; the sixth's holds its connection unread while the machine is
# stopped, which must end it.
at=$(address_of qports)
set -- $(python3 -c '
import socket, sys
held = [socket.socket() for _ in range(6)]
for s in held:
    s.bind((sys.argv[1], 0))
print(*[s.getsockname()[1] for s in held])' "$at")
greet=$1 pour=$2 drink=$3 nobody=$4 abort=$5 hold=$6
conf ports "(backend vm) (hostname \"qports\")" \
	"(ports (port (host $greet) (guest 80)) (port (host $pour) (guest 81))" \
	"(port (host $drink) (guest 82)) (port (host $nobody) (guest 9))" \
	"(port (host $abort) (guest 83)) (port (host $hold) (guest 84)))" \
	'(command "/probe" "serve" "tcp" "80" "pour" "81" "3000000" "drink" "82"' \
	'"pour" "83" "20000000" "pour" "84" "20000000")'
rm -f "$root/client.out"
# A machine of its own keeps the core running, so that what the ports
# machine leaves when it ends is not ended by the core's own exit.
conf keep '(backend vm) (hostname "qkeep") (command "/probe" "sleep" "80")'
(cd / && exec timeout -k 2 90 "$hull" run -f "$root/keep.conf" > /dev/null 2>&1) &
keeper=$!
await qkeep
(cd / && exec timeout 60 "$hull" run -f "$root/ports.conf" > "$root/ports.out" 2>&1) &
runner=$!
timeout 50 python3 -c '
import socket, sys, time
greet, pour, drink, nobody, abort, hold = map(int, sys.argv[1:7])
at = sys.argv[7]
def fnv(data):
    h = 2166136261
    for b in data:
        h = ((h ^ b) * 16777619) & 0xffffffff
    return "bytes=%d fnv=%08x" % (len(data), h)
def until_answered(port, talk, window=0):
    deadline = time.time() + 30
    while time.time() < deadline:
        try:
            s = socket.socket()
            if window:
                s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, window)
            s.settimeout(10)
            s.connect((at, port))
            s.settimeout(10)
            got = talk(s)
            s.close()
            if got:
                return got
        except OSError:
            pass
        time.sleep(0.2)
    return "never answered"
def everything(s):
    data = b""
    while True:
        piece = s.recv(65536)
        if not piece:
            return data
        data += piece
def greeting(s):
    line = s.recv(100)
    if not line:
        return None
    s.sendall(b"hi from the host\n")
    return "greeted=" + line.decode().strip() + (" then closed" if not everything(s) else " then more")
def poured(s):
    time.sleep(1)
    data = everything(s)
    return data and "poured " + fnv(data)
sent = bytes((i * 7 + i // 251) & 0xff for i in range(3000000))
def drunk(s):
    try:
        s.sendall(sent)
        s.shutdown(socket.SHUT_WR)
    except OSError:
        return None
    reply = everything(s).decode().strip()
    return reply and "drunk " + reply + (" whole" if reply == fnv(sent) else " NOT " + fnv(sent))
print(until_answered(greet, greeting), flush=True)
s = socket.create_connection((at, nobody), timeout=10)
s.settimeout(10)
print("nobody=" + ("closed" if not everything(s) else "answered"), flush=True)
print(until_answered(pour, poured), flush=True)
print(until_answered(drink, drunk), flush=True)
def leave(s):
    got = 0
    while got < 100000:
        piece = s.recv(65536)
        if not piece:
            return None
        got += len(piece)
    return "left"
print(until_answered(abort, leave), flush=True)
def held(s):
    if not s.recv(1):
        return None
    print("holding", flush=True)
    time.sleep(16)
    s.settimeout(15)
    try:
        everything(s)
        return "held then ended"
    except socket.timeout:
        return "held and still open"
    except OSError:
        return "held then ended"
# A small window, so that the engine is soon blocked writing to it.
print(until_answered(hold, held, 4096), flush=True)
' "$greet" "$pour" "$drink" "$nobody" "$abort" "$hold" "$at" > "$root/client.out" 2>&1 &
client=$!
tries=0
until grep -q '^holding$' "$root/client.out" 2>/dev/null || [ "$tries" -ge 160 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
# Time for what the machine pours to fill all there is to hold it.
sleep 4
timeout 30 "$hull" stop qports > /dev/null 2>&1
# Its listeners close once the core has destroyed it, which a client
# holding a connection unread must not prevent: looked at before that
# client reads again, since its reading would free what it held.
cases=$((cases + 1))
tries=0
while python3 -c '
import socket, sys
socket.create_connection((sys.argv[2], int(sys.argv[1])), timeout=2)' "$greet" "$at" 2>/dev/null &&
	[ "$tries" -lt 16 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
[ "$tries" -lt 16 ] || fail "a client holding a connection unread held its stopped machine" ""
wait "$client"
wait "$runner"
got=$?
out=$(cat "$root/ports.out" "$root/client.out")
name=ports
has 143 '^greeted=hello from the machine then closed$'
has 143 '^served=hi from the host$'
has 143 '^nobody=closed$'
want=$("$probe" spew 3000000 | "$probe" count)
has 143 "^poured $want\$"
has 143 '^drunk bytes=3000000 fnv=[0-9a-f]{8} whole$'
has 143 '^drank bytes=3000000 '
# The client that left: the machine's writes then fail, short of 20 MB.
has 143 '^left$'
has 143 '^poured=(Broken pipe|Connection reset by peer)$'
has 143 '^held then ended$'
has 143 'ports: emulated: tcp and udp, forwarded over vsock'
# The machine gone, its listeners are closed, while the core runs on.
cases=$((cases + 1))
if python3 -c '
import socket, sys
socket.create_connection((sys.argv[2], int(sys.argv[1])), timeout=5)' "$greet" "$at" 2>/dev/null; then
	fail "a port was still listened on after its machine ended" ""
fi
timeout 30 "$hull" stop qkeep > /dev/null 2>&1
wait "$keeper"
# A server that ends as soon as it has answered: what it said is its
# client's, although the client reads it late and the machine is gone.
at=$(address_of qlast)
conf last "(backend vm) (hostname \"qlast\") (ports (port (host $greet) (guest 80)))" \
	'(command "/probe" "pour" "80" "1000000")'
(cd / && exec timeout 60 "$hull" run -f "$root/last.conf" > "$root/last.out" 2>&1) &
runner=$!
out=$(timeout 50 python3 -c '
import socket, sys, time
deadline = time.time() + 40
while time.time() < deadline:
    got = 0
    try:
        s = socket.create_connection((sys.argv[1], int(sys.argv[2])), 2)
        s.settimeout(20)
        got = len(s.recv(1))
        time.sleep(1)
        while got:
            piece = s.recv(65536)
            if not piece:
                break
            got += len(piece)
    except OSError:
        pass
    if got:
        print("the last word: %d bytes" % got)
        break
    time.sleep(0.2)
' "$at" "$greet")
wait "$runner"
got=$?
name=last
has 0 '^the last word: 1000000 bytes$'
# A port taken on another address leaves the machine its own; taken on
# the machine's address, it refuses the start.
hold_port() { # ADDRESS PORT
	timeout 30 python3 -c '
import socket, sys, time
s = socket.socket()
# The port may be in TIME_WAIT from the case above.
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind((sys.argv[1], int(sys.argv[2])))
s.listen()
time.sleep(25)' "$1" "$2" &
	holder=$!
	sleep 0.5
}
conf taken "(backend vm) (hostname \"qtaken\") (ports (port (host $greet) (guest 80)))" \
	'(command "/probe" "say" "ran")'
at=$(address_of qtaken)
hold_port 127.0.0.1 "$greet"
name=taken
boot taken
has 0 '^ran$'
kill "$holder" 2>/dev/null
wait "$holder" 2>/dev/null
hold_port "$at" "$greet"
boot taken
has 125 "port $greet on $(printf '%s' "$at" | sed 's/\./\\./g'): Address already in use"
kill "$holder" 2>/dev/null
wait "$holder" 2>/dev/null
# A host port below the lowest a user may bind is refused before the
# machine boots, naming the setting and the way round.
lowest=$(cat /proc/sys/net/ipv4/ip_unprivileged_port_start 2>/dev/null)
if [ "${lowest:-0}" -gt 80 ]; then
	conf lowport '(backend vm) (ports (port (host 80) (guest 80))) (command "/probe" "say" "never")'
	name=lowport
	boot lowport
	has 125 "port 80 on .*: below $lowest, the lowest a user may bind .*: give a host port of $lowest or more"
fi

# hull proxy-ssh: the machine's own port 22, declared nowhere, reached as
# ssh's ProxyCommand would, by name with or without .hull. Nothing on a
# port is a refusal, 125 with its reason: dialled in the three seconds
# before the probe listens.
conf dial '(backend vm) (hostname "qdial") (command "/probe" "say" "up" "sleep" "3" "serve" "tcp" "22")'
cases=$((cases + 1))
rm -f "$root/dial.out"
(cd / && exec timeout -k 2 60 "$hull" run -f "$root/dial.conf" > "$root/dial.out" 2>&1) &
runner=$!
tries=0
until grep -q '^up$' "$root/dial.out" 2>/dev/null || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
refused=$(cd / && timeout 20 "$hull" proxy-ssh qdial < /dev/null 2>&1)
refused_got=$?
tries=0
until grep -q '^serving$' "$root/dial.out" 2>/dev/null || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
heard=$(printf 'hi from ssh\n' | (cd / && timeout 20 "$hull" proxy-ssh qdial.hull. 2>&1))
got=$?
wait "$runner"
[ "$got" = 0 ] && [ "$heard" = "hello from the machine" ] &&
	grep -q '^served=hi from ssh$' "$root/dial.out" ||
	fail "proxy-ssh did not carry the machine's port 22 both ways: $got" \
		"$heard; $(cat "$root/dial.out")"
cases=$((cases + 1))
[ "$refused_got" = 125 ] && [ "$refused" = "hull: port 22: Connection refused" ] ||
	fail "proxy-ssh to a port nothing listens on was not refused: $refused_got" "$refused"
# And ssh itself, through the block ssh-config writes: the probe on port
# 22 speaks no SSH, so the login fails, but the line it reads is ssh's own
# identification, which came by ssh, hull proxy-ssh and the agent.
conf sshed '(backend vm) (hostname "qsshed") (command "/probe" "serve" "tcp" "22")'
mkdir -p "$root/home"
rm -f "$root/home/.ssh/config"
HOME="$root/home" timeout 10 "$hull" ssh-config > /dev/null 2>&1
cases=$((cases + 1))
rm -f "$root/sshed.out"
(cd / && exec timeout -k 2 60 "$hull" run -f "$root/sshed.conf" > "$root/sshed.out" 2>&1) &
runner=$!
tries=0
until grep -q '^serving$' "$root/sshed.out" 2>/dev/null || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
said=$(timeout 30 ssh -F "$root/home/.ssh/config" -o BatchMode=yes -o ConnectTimeout=10 \
	-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null qsshed.hull true < /dev/null 2>&1)
wait "$runner"
grep -q '^served=SSH-2\.0-' "$root/sshed.out" ||
	fail "ssh through ssh-config's block did not reach the machine's port 22" \
		"$said; $(cat "$root/sshed.out")"
# (ssh true): the agent supervises the image's own sshd on the guest's port
# 22. A root of its own carries a stand-in sshd (the probe run as sshd,
# which records how hull invoked it in /sshd.stub and answers the SSH
# banner), so this checks hull's whole job -- generate a host key, write the
# user's authorized_keys and a config, find the image's sshd and start it on
# 22 -- without a real OpenSSH in the guest. proxy-ssh reaches the banner;
# the machine carries the three files the agent placed; the stub was started
# with the host key.
# The host key is private, so the core keeps the ssh material in memory and
# refuses a runtime directory that is not a tmpfs, as it does for secrets.
# $BUILD_DIR is on disk here, so these cases run a core of their own under a
# tmpfs in /dev/shm, as cli_test's secrets cases do. Both roots carry /run
# for the material's tmpfs and proc/dev/sys as mountpoints.
sshrt=$(mktemp -d /dev/shm/hull-qssh.XXXXXX 2>/dev/null)
if [ -z "$sshrt" ]; then
	printf 'qemu: ssh cases not tried: no tmpfs under /dev/shm for the ssh material\n'
else
	chmod 700 "$sshrt"
	rm -rf "$root/sshroot" "$root/nosshroot"
	for d in sshroot nosshroot; do
		mkdir -p "$root/$d/run" "$root/$d/proc" "$root/$d/dev" "$root/$d/sys"
		cp "$probe" "$root/$d/probe"
	done
	mkdir -p "$root/sshroot/usr/sbin"
	cp "$probe" "$root/sshroot/usr/sbin/sshd"
	printf '(machine (source "dir:./sshroot") (backend vm) (hostname "qssh") (ssh true) %s)\n' \
		'(command "/probe" "say" "ready" "wait")' > "$root/qssh.conf"
	rm -f "$root/qssh.out"
	(cd / && exec env XDG_RUNTIME_DIR="$sshrt" timeout -k 2 90 "$hull" run -f "$root/qssh.conf" \
		> "$root/qssh.out" 2>&1) &
	runner=$!
	tries=0
	until grep -q '^ready$' "$root/qssh.out" 2>/dev/null || [ "$tries" -ge 60 ]; do
		tries=$((tries + 1))
		sleep 0.25
	done
	banner=$(cd / && XDG_RUNTIME_DIR="$sshrt" timeout 20 "$hull" proxy-ssh qssh < /dev/null 2>&1 | head -1)
	akeys=$(XDG_RUNTIME_DIR="$sshrt" timeout 20 "$hull" exec qssh /probe read /run/hull/ssh/authorized_keys 2>&1)
	invoked=$(XDG_RUNTIME_DIR="$sshrt" timeout 20 "$hull" exec qssh /probe read /sshd.stub 2>&1)
	# hull ssh prefers the machine's own sshd where (ssh true) gave it one:
	# on a terminal of its own (script), it reaches the stub over proxy-ssh
	# rather than giving the agent's exec shell. The stub speaks the banner
	# and closes, so the ssh client reports the connection, not a shell --
	# in whichever words the race between that close and the client's next
	# write gives: a closed connection, or, on a loaded host, its write's
	# broken pipe.
	sshout=$(HULL="$hull" XDG_RUNTIME_DIR="$sshrt" timeout 30 \
		script -qec '"$HULL" ssh qssh' /dev/null 2>&1 < /dev/null | tr -d '\r')
	XDG_RUNTIME_DIR="$sshrt" timeout 30 "$hull" stop qssh > /dev/null 2>&1
	wait "$runner"
	cases=$((cases + 1))
	case $banner in
	SSH-2.0-hull-stub*) ;;
	*) fail "(ssh true) did not start the image's sshd on the guest's port 22" \
		"$banner; $(cat "$root/qssh.out")" ;;
	esac
	cases=$((cases + 1))
	case $akeys in
	*hulltestkey*) ;;
	*) fail "(ssh true) did not write the user's authorized_keys into the machine" "$akeys" ;;
	esac
	cases=$((cases + 1))
	case $invoked in
	*host_key*) ;;
	*) fail "the agent did not start the image's sshd with the host key" "$invoked" ;;
	esac
	cases=$((cases + 1))
	case $sshout in
	*SSH-2.0-hull-stub*|*"Connection closed"*|*kex_exchange_identification*|\
	*"ssh_dispatch_run_fatal: Connection to UNKNOWN port 65535: Broken pipe"*) ;;
	*) fail "hull ssh did not use the machine's own sshd for an (ssh true) machine" "$sshout" ;;
	esac
	# The host key is machine state: a second run reuses the one kept under
	# the data home, so repeated ssh does not trip known_hosts (8.1 item 2).
	keyfile="$root/data/hull/machines/qssh/host_key"
	cases=$((cases + 1))
	if [ -f "$keyfile" ]; then
		key1=$(sha256sum "$keyfile" | cut -d' ' -f1)
		rm -f "$root/qssh.out"
		(cd / && exec env XDG_RUNTIME_DIR="$sshrt" timeout -k 2 90 "$hull" run -f "$root/qssh.conf" \
			> "$root/qssh.out" 2>&1) &
		runner=$!
		tries=0
		until grep -q '^ready$' "$root/qssh.out" 2>/dev/null || [ "$tries" -ge 60 ]; do
			tries=$((tries + 1))
			sleep 0.25
		done
		key2=$(sha256sum "$keyfile" | cut -d' ' -f1)
		XDG_RUNTIME_DIR="$sshrt" timeout 30 "$hull" stop qssh > /dev/null 2>&1
		wait "$runner"
		[ "$key1" = "$key2" ] ||
			fail "(ssh true) did not reuse the machine's host key on a second run" \
				"run1 $key1, run2 $key2"
	else
		fail "(ssh true) kept no persistent host key for the machine" "$keyfile"
	fi
	# hull ssh also finds an image's OWN sshd, with no (ssh true) and so no
	# persistent key: a machine whose workload is the stub sshd serving :22.
	# hull ssh probes the port, finds it, and runs ssh (unpinned, the user's
	# own known_hosts) rather than the exec shell. The stub speaks the banner
	# and closes, so the ssh client reports the connection.
	printf '(machine (source "dir:./sshroot") (backend vm) (hostname "qimg") %s)\n' \
		'(command "/usr/sbin/sshd")' > "$root/qimg.conf"
	rm -f "$root/qimg.out"
	(cd / && exec env XDG_RUNTIME_DIR="$sshrt" timeout -k 2 90 "$hull" run -f "$root/qimg.conf" \
		> "$root/qimg.out" 2>&1) &
	runner=$!
	tries=0
	until XDG_RUNTIME_DIR="$sshrt" timeout 20 "$hull" exec qimg /probe kind /sshd.stub 2>/dev/null |
	      grep -q '^kind=file$' || [ "$tries" -ge 60 ]; do
		tries=$((tries + 1))
		sleep 0.25
	done
	imgout=$(HULL="$hull" XDG_RUNTIME_DIR="$sshrt" timeout 30 \
		script -qec '"$HULL" ssh qimg' /dev/null 2>&1 < /dev/null | tr -d '\r')
	XDG_RUNTIME_DIR="$sshrt" timeout 30 "$hull" stop qimg > /dev/null 2>&1
	wait "$runner"
	cases=$((cases + 1))
	case $imgout in
	*SSH-2.0-hull-stub*|*"Connection "*|*kex_exchange_identification*|*ssh_dispatch_run_fatal*) ;;
	*) fail "hull ssh did not find an image's own sshd with no (ssh true)" "$imgout" ;;
	esac
	# And refused when the image has no sshd: (ssh true) must fail at start,
	# not run the machine silently without one (section 6). nosshroot has
	# /run, so the material is placed and the refusal is for the sshd alone.
	printf '(machine (source "dir:./nosshroot") (backend vm) (hostname "qnossh") (ssh true) %s)\n' \
		'(command "/probe" "say" "ready")' > "$root/qnossh.conf"
	noout=$(cd / && XDG_RUNTIME_DIR="$sshrt" timeout -k 2 90 "$hull" run -f "$root/qnossh.conf" 2>&1)
	nocode=$?
	cases=$((cases + 1))
	{ [ "$nocode" != 0 ] && printf '%s\n' "$noout" | grep -q 'has no sshd'; } ||
		fail "(ssh true) on an image with no sshd was not refused at start" "$nocode: $noout"
	cases=$((cases + 1))
	printf '%s\n' "$noout" | grep -q 'none has been fetched: `hull sshd fetch`' ||
		fail "(ssh true) with no sshd anywhere did not name hull sshd fetch" "$noout"
	rm -rf "$sshrt"
fi
# The fetched sshd (section 8.1 item 3): `hull sshd fetch` puts Debian's
# dropbear, what it links and OpenSSH's sftp-server in the cache, and a vm
# whose image has no sshd is given it. Its root is busybox and the C
# library it links, copied from the host, a passwd naming root and no sshd:
# real ssh logs in as root by a key of the test's, scp goes both ways (scp
# is sftp since OpenSSH 9) and sftp lists, against the machine's own host
# key pinned, each session ending as its command does. A core of its own,
# since the engine finds the cache by the core's environment; its runtime
# a tmpfs, the host key being private.
dbrt=$(mktemp -d /dev/shm/hull-qdb.XXXXXX 2>/dev/null)
busybox=$(command -v busybox 2>/dev/null)
if [ -z "$dbrt" ] || [ -z "$busybox" ]; then
	printf 'qemu: fetched sshd cases not tried: no tmpfs under /dev/shm, or no busybox\n'
	[ -z "$dbrt" ] || rmdir "$dbrt"
else
	chmod 700 "$dbrt"
	cases=$((cases + 1))
	fetched=$(XDG_CACHE_HOME="$root/cache" timeout 120 "$hull" sshd fetch 2>&1)
	code=$?
	{ [ "$code" = 0 ] && [ -x "$(printf '%s\n' "$fetched" | tail -1)/usr/sbin/dropbear" ]; } ||
		fail "hull sshd fetch did not put dropbear in the cache" "$code: $fetched"
	again=$(XDG_CACHE_HOME="$root/cache" timeout 20 "$hull" sshd fetch 2>&1)
	cases=$((cases + 1))
	case $again in
	*fetching*) fail "a second hull sshd fetch fetched again" "$again" ;;
	esac
	rm -rf "$root/dbroot"
	mkdir -p "$root/dbroot/bin" "$root/dbroot/etc" "$root/dbroot/run" "$root/dbroot/tmp" \
		"$root/dbroot/proc" "$root/dbroot/dev" "$root/dbroot/sys" "$root/dbroot/root"
	cp "$busybox" "$root/dbroot/bin/busybox"
	for a in sh cat id sleep; do
		ln -s busybox "$root/dbroot/bin/$a"
	done
	# What busybox links, at the paths the host's loader gave.
	for lib in $(ldd "$busybox" | sed -n 's/.*=> \(\/[^ ]*\) .*/\1/p; s/^[[:space:]]*\(\/[^ ]*\) .*/\1/p'); do
		mkdir -p "$root/dbroot$(dirname "$lib")"
		cp -L "$lib" "$root/dbroot$lib"
	done
	printf 'root:x:0:0:root:/root:/bin/sh\n' > "$root/dbroot/etc/passwd"
	chmod 755 "$root/dbroot"
	rm -f "$root/home/.ssh/dbkey" "$root/home/.ssh/dbkey.pub"
	ssh-keygen -q -t ed25519 -N '' -C hull-test-db -f "$root/home/.ssh/dbkey"
	printf '(machine (source "dir:./dbroot") (backend vm) (mutable overlay) (hostname "qdb") %s %s)\n' \
		'(ssh true)' '(command "/bin/sh" "-c" "echo ready; exec sleep 300")' > "$root/qdb.conf"
	{
		printf 'Host qdb.hull\n'
		printf '  ProxyCommand env XDG_RUNTIME_DIR=%s %s proxy-ssh %%h\n' "$dbrt" "$hull"
		printf '  User root\n  IdentityFile %s\n  IdentitiesOnly yes\n' "$root/home/.ssh/dbkey"
		printf '  BatchMode yes\n  ConnectTimeout 10\n  LogLevel error\n'
		printf '  StrictHostKeyChecking yes\n  UserKnownHostsFile %s\n' "$root/qdb.known"
	} > "$root/qdb.ssh"
	rm -f "$root/qdb.out" "$root/qdb.known" "$root/qdb.sent" "$root/qdb.back"
	(cd / && exec env XDG_RUNTIME_DIR="$dbrt" XDG_CACHE_HOME="$root/cache" timeout -k 2 300 \
		"$hull" run -f "$root/qdb.conf" > "$root/qdb.out" 2>&1) &
	runner=$!
	tries=0
	until grep -q '^ready$' "$root/qdb.out" 2>/dev/null || [ "$tries" -ge 60 ]; do
		tries=$((tries + 1))
		sleep 0.25
	done
	# The machine's host key, kept under the data home, is the one known:
	# a login that succeeds is one whose key matched it.
	printf 'qdb.hull %s\n' "$(cut -d' ' -f1,2 "$root/data/hull/machines/qdb/host_key.pub" 2>&1)" \
		> "$root/qdb.known"
	# dropbear converts the key and starts once the guest's kernel has its
	# randomness, a few seconds after the workload is ready.
	tries=0
	until timeout 10 ssh -F "$root/qdb.ssh" qdb.hull true < /dev/null 2>/dev/null ||
	      [ "$tries" -ge 40 ]; do
		tries=$((tries + 1))
		sleep 0.5
	done
	who=$(timeout 10 ssh -F "$root/qdb.ssh" qdb.hull 'id -u; echo "[$LD_LIBRARY_PATH]"' < /dev/null 2>&1)
	printf 'sent by scp\n' > "$root/qdb.sent"
	timeout 10 scp -F "$root/qdb.ssh" "$root/qdb.sent" qdb.hull:/tmp/sent < /dev/null > /dev/null 2>&1
	landed=$(timeout 10 ssh -F "$root/qdb.ssh" qdb.hull cat /tmp/sent < /dev/null 2>&1)
	listed=$(printf 'ls /tmp\n' | timeout 10 sftp -F "$root/qdb.ssh" -b - qdb.hull 2>&1)
	timeout 10 scp -F "$root/qdb.ssh" qdb.hull:/etc/passwd "$root/qdb.back" < /dev/null > /dev/null 2>&1
	XDG_RUNTIME_DIR="$dbrt" timeout 30 "$hull" stop qdb > /dev/null 2>&1
	wait "$runner"
	cases=$((cases + 1))
	[ "$who" = "$(printf '0\n[]')" ] ||
		fail "ssh did not log in as root through the fetched dropbear, its loader's path unseen" \
			"$who; $(cat "$root/qdb.out")"
	cases=$((cases + 1))
	[ "$landed" = 'sent by scp' ] || fail "scp to the fetched dropbear did not land" "$landed"
	cases=$((cases + 1))
	printf '%s\n' "$listed" | grep -q '/tmp/sent' || fail "sftp to the fetched dropbear did not list" "$listed"
	cases=$((cases + 1))
	cmp -s "$root/qdb.back" "$root/dbroot/etc/passwd" ||
		fail "scp from the fetched dropbear did not bring the file back" "$(cat "$root/qdb.back" 2>&1)"
	# Refused at start, saying why, where dropbear would take no key: a /
	# that others may write.
	chmod 775 "$root/dbroot"
	cases=$((cases + 1))
	out=$(cd / && XDG_RUNTIME_DIR="$dbrt" timeout -k 2 60 "$hull" run -f "$root/qdb.conf" 2>&1)
	code=$?
	{ [ "$code" != 0 ] && printf '%s\n' "$out" | grep -q 'chmod go-w'; } ||
		fail "(ssh true) under dropbear on a / others may write was not refused" "$code: $out"
	chmod 755 "$root/dbroot"
	# A root with no C library at all, the static probe its /bin/sh, which
	# runs `sh -c "probe ..."` as dropbear runs a command: the host key is
	# converted through the fetched loader, where dropbearconvert's own
	# interpreter names the image's, which such an image has not.
	rm -rf "$root/dbstatic"
	mkdir -p "$root/dbstatic/bin" "$root/dbstatic/etc" "$root/dbstatic/run" "$root/dbstatic/tmp" \
		"$root/dbstatic/proc" "$root/dbstatic/dev" "$root/dbstatic/sys" "$root/dbstatic/root"
	cp "$probe" "$root/dbstatic/bin/sh"
	printf 'root:x:0:0:root:/root:/bin/sh\n' > "$root/dbstatic/etc/passwd"
	chmod 755 "$root/dbstatic"
	printf '(machine (source "dir:./dbstatic") (backend vm) (mutable overlay) (hostname "qdbs") %s %s)\n' \
		'(ssh true)' '(command "/bin/sh" "-c" "probe say ready sleep 300")' > "$root/qdbs.conf"
	sed 's/qdb\.hull/qdbs.hull/; s/qdb\.known/qdbs.known/' "$root/qdb.ssh" > "$root/qdbs.ssh"
	rm -f "$root/qdbs.out" "$root/qdbs.known"
	(cd / && exec env XDG_RUNTIME_DIR="$dbrt" XDG_CACHE_HOME="$root/cache" timeout -k 2 300 \
		"$hull" run -f "$root/qdbs.conf" > "$root/qdbs.out" 2>&1) &
	runner=$!
	tries=0
	until grep -q '^ready$' "$root/qdbs.out" 2>/dev/null || [ "$tries" -ge 60 ]; do
		tries=$((tries + 1))
		sleep 0.25
	done
	printf 'qdbs.hull %s\n' "$(cut -d' ' -f1,2 "$root/data/hull/machines/qdbs/host_key.pub" 2>&1)" \
		> "$root/qdbs.known"
	tries=0
	until timeout 10 ssh -F "$root/qdbs.ssh" qdbs.hull 'probe say up' < /dev/null 2>/dev/null |
	      grep -q '^up$' || [ "$tries" -ge 40 ]; do
		tries=$((tries + 1))
		sleep 0.5
	done
	who=$(timeout 10 ssh -F "$root/qdbs.ssh" qdbs.hull 'probe uid host' < /dev/null 2>&1)
	XDG_RUNTIME_DIR="$dbrt" timeout 30 "$hull" stop qdbs > /dev/null 2>&1
	wait "$runner"
	cases=$((cases + 1))
	[ "$who" = "$(printf 'uid=0\nhost=qdbs')" ] ||
		fail "ssh did not log in through the fetched dropbear to a root with no C library" \
			"$who; $(cat "$root/qdbs.out")"
	rm -rf "$root/dbstatic"
	rm -f "$root/home/.ssh/dbkey" "$root/home/.ssh/dbkey.pub"
	rm -rf "$dbrt"
fi
# A stored tree as a composefs image (section 3.2): `hull manifest
# composefs` writes the EROFS image, and in a vm, whose root may mount
# what a user cannot, the image mounted and an overlay laid over it with
# the store's objects as its data-only lower layer gives back the tree:
# every file's bytes, mode, type and size the same as the directory it
# was committed from, its symlink followed, its fifo a fifo, and a
# program run from it. The root is busybox and the C library it links,
# and the modules erofs and a loop device need, uncompressed for
# busybox's insmod, from the host's, which the guest runs.
busybox=$(command -v busybox 2>/dev/null)
modules=/lib/modules/$(uname -r)/kernel
if [ -z "$busybox" ] || [ ! -r "$modules/fs/erofs/erofs.ko.xz" ] || ! command -v xz > /dev/null; then
	printf 'qemu: composefs not tried: no busybox, xz or erofs module here\n'
else
	rm -rf "$root/cfs"
	mkdir -p "$root/cfs/tree/etc" "$root/cfs/tree/a/deep" "$root/cfs/tree/bin" "$root/cfs/image" \
		"$root/cfs/store"
	printf 'hello composefs\n' > "$root/cfs/tree/etc/greeting"
	head -c 100000 /dev/urandom > "$root/cfs/tree/a/big.bin"
	: > "$root/cfs/tree/a/empty"
	ln -s ../etc/greeting "$root/cfs/tree/a/link"
	mkfifo "$root/cfs/tree/a/fifo"
	chmod 600 "$root/cfs/tree/etc/greeting"
	for i in $(seq 1 300); do printf '%s' "$i" > "$root/cfs/tree/a/deep/a-longish-name-$i"; done
	cp "$busybox" "$root/cfs/tree/bin/busybox"
	r=$root/cfs/root
	mkdir -p "$r/bin" "$r/proc" "$r/dev" "$r/sys" "$r/m" "$r/t" "$r/cfs" "$r/objects" "$r/mods"
	cp "$busybox" "$r/bin/busybox"
	for a in sh mount insmod find sha256sum sort stat cat; do ln -s busybox "$r/bin/$a"; done
	for lib in $(ldd "$busybox" | sed -n 's/.*=> \(\/[^ ]*\) .*/\1/p; s/^[[:space:]]*\(\/[^ ]*\) .*/\1/p'); do
		mkdir -p "$r$(dirname "$lib")"
		cp -L "$lib" "$r$lib"
	done
	for m in crypto/crc32c_generic lib/libcrc32c fs/erofs/erofs drivers/block/loop; do
		xz -dc "$modules/$m.ko.xz" > "$r/mods/$(basename "$m").ko"
	done
	cat > "$r/check.sh" <<'CHECK'
for m in crc32c_generic libcrc32c erofs loop; do insmod /mods/$m.ko || echo "insmod $m failed"; done
mount -t erofs -o ro /cfs/tree.erofs /m || exit 3
mount -t overlay overlay -o ro,lowerdir=/m::/objects,metacopy=on,redirect_dir=on /t || exit 4
cd /t
find . -type f -exec sha256sum {} + | sort
find . ! -type d -exec stat -c '%n %a %f %s' {} + | sort
find . -mindepth 1 -type d -exec stat -c '%n %a' {} + | sort
echo "link=$(cat /t/a/link)"
/t/bin/busybox echo ran from the overlay
CHECK
	cases=$((cases + 1))
	made=$(XDG_DATA_HOME="$root/cfs/store" timeout 60 "$hull" commit "$root/cfs/tree" cfs/tree:1 2>&1 &&
		XDG_DATA_HOME="$root/cfs/store" timeout 60 "$hull" manifest composefs cfs/tree:1 \
			"$root/cfs/image/tree.erofs" 2>&1)
	[ -s "$root/cfs/image/tree.erofs" ] || fail "hull manifest composefs made no image" "$made"
	# Sorted bytewise, as busybox sorts in the machine.
	want=$(cd "$root/cfs/tree" && export LC_ALL=C && { find . -type f -exec sha256sum {} + | sort
		find . ! -type d -exec stat -c '%n %a %f %s' {} + | sort
		find . -mindepth 1 -type d -exec stat -c '%n %a' {} + | sort; })
	printf '(machine (source "dir:./cfs/root") (backend vm) (mutable overlay) %s %s %s)\n' \
		'(volumes (volume (host "./cfs/image") (guest "/cfs") (mode ro))' \
		'(volume (host "./cfs/store/hull/store/objects/sha256") (guest "/objects") (mode ro)))' \
		'(tuning (vm (profile full))) (command "/bin/sh" "/check.sh")' > "$root/cfs.conf"
	out=$(cd / && timeout 90 "$hull" run -f "$root/cfs.conf" 2>&1 | grep -v ': machine on ')
	got=$(printf '%s\n' "$out" | grep -v '^link=\|^ran from\|insmod')
	# A directory's size is its filesystem's own, so directories are held
	# by their paths and modes alone.
	cases=$((cases + 1))
	printf '%s\n' "$want" > "$root/cfs/want"
	printf '%s\n' "$got" > "$root/cfs/got"
	cmp -s "$root/cfs/want" "$root/cfs/got" ||
		fail "the composefs mount did not give back the tree" \
			"$(diff "$root/cfs/want" "$root/cfs/got" 2>&1 | head -20)"
	cases=$((cases + 1))
	printf '%s\n' "$out" | grep -q '^link=hello composefs$' &&
		printf '%s\n' "$out" | grep -q '^ran from the overlay$' ||
		fail "a symlink or a program through the composefs mount" "$out"
	# A stored tree run by its ref on a vm is mounted so by hull itself,
	# no checkout made: the frontend writes the image to the store's
	# mounts/ and names it as the source, the engine shares it and the
	# objects, and the agent mounts both, a tmpfs above for the writes.
	# On chroot the same file is a checkout as before, and gc takes the
	# image with the ref.
	printf 'VERITYMARK guarded\n' > "$r/guarded"
	XDG_DATA_HOME="$root/cfs/store" timeout 60 "$hull" commit "$r" cfs/root:1 > /dev/null 2>&1
	printf '(machine (source "cfs/root:1") (backend vm) %s)\n' \
		'(command "/bin/sh" "-c" "cat /proc/mounts; echo written > /w; cat /w")' > "$root/cfsref.conf"
	cases=$((cases + 1))
	out=$(XDG_DATA_HOME="$root/cfs/store" timeout 30 "$hull" plan --explain -f "$root/cfsref.conf" 2>&1)
	printf '%s\n' "$out" | grep -q 'source\.composefs\.overlay: native' ||
		fail "a stored source on vm was not planned as composefs" "$out"
	cases=$((cases + 1))
	out=$(XDG_DATA_HOME="$root/cfs/store" timeout 30 "$hull" plan --explain -f "$root/cfsref.conf" \
		--backend chroot 2>&1)
	# chroot serves the same tree by FUSE where /dev/fuse opens, its
	# checkout where not (engine/storefs.c).
	if [ -r /dev/fuse ] && [ -w /dev/fuse ]; then
		printf '%s\n' "$out" | grep -q 'source\.composefs\.overlay: emulated' ||
			fail "a stored source on chroot was not served by FUSE" "$out"
	else
		printf '%s\n' "$out" | grep -q 'source\.dir\.overlay' ||
			fail "a stored source on chroot was not a checkout" "$out"
	fi
	out=$(cd / && XDG_DATA_HOME="$root/cfs/store" timeout 90 "$hull" run -f "$root/cfsref.conf" 2>&1)
	cases=$((cases + 1))
	printf '%s\n' "$out" | grep -q '^overlay / overlay .*lowerdir=/hull/meta::/hull/objects' &&
		printf '%s\n' "$out" | grep -q '^written$' ||
		fail "a stored tree on vm did not run on its composefs image" "$out"
	cases=$((cases + 1))
	[ -n "$(ls "$root/cfs/store/hull/store/mounts/" 2>/dev/null)" ] &&
		[ ! -e "$root/cfs/store/hull/store/checkouts" ] ||
		fail "a composefs run made no image, or made a checkout" \
			"$(ls -R "$root/cfs/store/hull/store" 2>&1 | head)"
	# fs-verity (section 3.2): (security (verity true)) on the same tree,
	# its objects on an ext4 disk with the verity feature the frontend
	# makes beside the image, verity enabled by the agent on each and
	# required by the overlay against the digests the image pins. A file
	# reads as committed, on the host's kernel and on hull's own where
	# it is built; then the disk's copy of it changed by a byte, which
	# the guest refuses to read, where without verity it would read the
	# changed byte. Planned on qemu alone, and refused on a dir source.
	printf '(machine (source "cfs/root:1") (backend vm) (security (verity true)) %s %s)\n' \
		'(command "/bin/sh" "-c" "cat /proc/mounts; cat /guarded; echo status=$?")' \
		'(tuning (vm (kernel KERNEL)))' > "$root/cfsverity.in"
	for kernel in host hull; do
		if [ "$kernel" = hull ] && [ ! -r "$(dirname "$hull")/vmlinuz-hull" ]; then
			printf 'qemu: fs-verity on hull'"'"'s own kernel not tried: no vmlinuz-hull\n'
			continue
		fi
		case $kernel in
		host) tuning='bundled) (profile full' ;;
		*) tuning=hull ;;
		esac
		sed "s/KERNEL/$tuning/" "$root/cfsverity.in" > "$root/cfsverity.conf"
		out=$(cd / && XDG_DATA_HOME="$root/cfs/store" timeout 90 "$hull" run -f "$root/cfsverity.conf" 2>&1)
		cases=$((cases + 1))
		printf '%s\n' "$out" | grep -q '^overlay / overlay .*verity=require' &&
			printf '%s\n' "$out" | grep -q '^VERITYMARK guarded$' &&
			printf '%s\n' "$out" | grep -q '^status=0$' ||
			fail "a stored tree with (verity true) on (kernel $kernel) did not read as committed" "$out"
	done
	# And on emu: the same engine and agent, under TCG.
	sed 's/(backend vm)/(backend emu)/; s/(tuning (vm (kernel KERNEL)))//' "$root/cfsverity.in" > "$root/cfsverity.conf"
	out=$(cd / && XDG_DATA_HOME="$root/cfs/store" timeout 240 "$hull" run -f "$root/cfsverity.conf" 2>&1)
	cases=$((cases + 1))
	printf '%s\n' "$out" | grep -q '^overlay / overlay .*verity=require' &&
		printf '%s\n' "$out" | grep -q '^VERITYMARK guarded$' &&
		printf '%s\n' "$out" | grep -q '^status=0$' ||
		fail "a stored tree with (verity true) on emu did not read as committed" "$out"
	disk=$(ls "$root/cfs/store/hull/store/mounts/"*.objects.ext4 2>/dev/null)
	cases=$((cases + 1))
	if [ -z "$disk" ] || ! python3 -I -c '
import sys
b = bytearray(open(sys.argv[1], "rb").read())
i = b.find(b"VERITYMARK guarded")
if i < 0:
    sys.exit(1)
b[i] = ord("X")
open(sys.argv[1], "wb").write(b)
' "$disk"; then
		fail "no objects disk holding the guarded file" "$(ls "$root/cfs/store/hull/store/mounts/")"
	else
		sed "s/KERNEL/bundled/" "$root/cfsverity.in" > "$root/cfsverity.conf"
		out=$(cd / && XDG_DATA_HOME="$root/cfs/store" timeout 90 "$hull" run -f "$root/cfsverity.conf" 2>&1)
		printf '%s\n' "$out" | grep -q "guarded.*Input/output error" &&
			printf '%s\n' "$out" | grep -q '^status=1$' &&
			! printf '%s\n' "$out" | grep -q 'XERITYMARK' ||
			fail "a changed object read under (verity true)" "$out"
	fi
	cases=$((cases + 1))
	# docker's daemon keeps its own storage, with nothing to check a file
	# by; chroot's FUSE server checks it, held in cli_test.sh.
	out=$(XDG_DATA_HOME="$root/cfs/store" timeout 30 "$hull" plan -f "$root/cfsverity.conf" \
		--backend docker 2>&1)
	[ $? -ne 0 ] && printf '%s\n' "$out" | grep -q 'security\.verity' ||
		fail "(verity true) was planned on docker" "$out"
	cases=$((cases + 1))
	printf '(machine (source "dir:%s") (backend vm) (security (verity true)) %s)\n' "$r" \
		'(command "/bin/true")' > "$root/dirverity.conf"
	out=$(cd / && timeout 60 "$hull" run -f "$root/dirverity.conf" 2>&1)
	[ $? -ne 0 ] && printf '%s\n' "$out" | grep -q 'checks a stored tree' ||
		fail "(verity true) on a dir source was not refused" "$out"
	rm -f "$root/cfsverity.in" "$root/cfsverity.conf" "$root/dirverity.conf"
	XDG_DATA_HOME="$root/cfs/store" timeout 30 "$hull" tag -d cfs/root:1 > /dev/null 2>&1
	XDG_DATA_HOME="$root/cfs/store" timeout 30 "$hull" tag -d cfs/tree:1 > /dev/null 2>&1
	XDG_DATA_HOME="$root/cfs/store" timeout 60 "$hull" gc > /dev/null 2>&1
	cases=$((cases + 1))
	[ -z "$(ls "$root/cfs/store/hull/store/mounts/" 2>/dev/null)" ] ||
		fail "gc left the image of a tree no ref reaches" "$(ls "$root/cfs/store/hull/store/mounts/")"
fi

# A udp port: each client its own flow, each datagram whole, an empty one
# too, and the machine's replies to the client that sent. A datagram the
# machine is not yet listening for is dropped, as udp's are, and the
# client sends again, 360 times a quarter of a second apart at most. The
# refusal that datagram meets in the machine does not end its flow: once
# the probe listens again, the client comes from the port it came from.
conf udp "(backend vm) (hostname \"qudp\") (ports (port (host $greet) (guest 53) (proto udp)))" \
	'(command "/probe" "echo" "53" "sleep" "2" "echo" "53")'
at=$(address_of qudp)
cases=$((cases + 1))
rm -f "$root/udp.out"
(cd / && exec timeout -k 2 60 "$hull" run -f "$root/udp.conf" > "$root/udp.out" 2>&1) &
runner=$!
heard=$(timeout 120 python3 -u -c '
import socket, sys, time
at = (sys.argv[1], int(sys.argv[2]))
def ask(s, data):
    for _ in range(360):
        s.sendto(data, at)
        s.settimeout(0.25)
        try:
            while True:
                reply = s.recv(65536)
                if reply == data:
                    return True
        except socket.timeout:
            pass
    return False
a = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
b = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
print("a=%s b=%s" % (ask(a, b"from a"), ask(b, b"from b")))
for n in (0, 1, 1400, 65000):
    print("%d=%s" % (n, ask(a, bytes((i * 7) & 0xff for i in range(n)))))
print("end=%s" % ask(b, b"end"))
# Into the gap, then until the second echo answers.
time.sleep(0.5)
a.sendto(b"refused", at)
time.sleep(0.5)
print("again=%s" % ask(a, b"again"))
print("end=%s" % ask(a, b"end"))' "$at" "$greet" 2>&1)
wait "$runner"
got=$?
[ "$got" = 0 ] && [ "$heard" = "a=True b=True
0=True
1=True
1400=True
65000=True
end=True
again=True
end=True" ] && [ "$(grep -c '^echoed from' "$root/udp.out")" = 2 ] &&
	grep -q '^echoed from 2$' "$root/udp.out" && grep -q '^echoed from 1$' "$root/udp.out" &&
	[ "$(grep '^from ' "$root/udp.out" | sed -n 1p)" = "$(grep '^from ' "$root/udp.out" | sed -n 3p)" ] ||
	fail "a udp port's datagrams were not each client's, whole: $got" \
		"$heard; $(cat "$root/udp.out")"
cases=$((cases + 1))
grep -q 'ports: emulated: tcp and udp, forwarded over vsock' "$root/udp.out" ||
	fail "the udp machine did not say how its ports are forwarded" "$(cat "$root/udp.out")"

# A running machine: listed, signalled through the agent, and stopped by
# SIGTERM to its frontend.
conf trap '(backend vm) (hostname "qtrap") (command "/probe" "trap" "say" "after")'
cases=$((cases + 1))
rm -f "$root/trap.out"
others=$(passts_now)
(cd / && exec timeout -k 2 60 "$hull" run -f "$root/trap.conf" > "$root/trap.out" 2>&1) &
runner=$!
await qtrap
# A machine booted and ended under the same core, which this one keeps
# running: its passt ends with it, and this one's is the one left.
conf brief '(backend vm) (command "/probe" "say" "brief")'
name=brief
boot brief
has 0 '^brief$'
cases=$((cases + 1))
left=$(passts_new "$others")
[ "$(printf '%s\n' "$left" | grep -c .)" = 1 ] ||
	fail "a passt outlived its machine, or the running one has none" "$left"
listed=$("$hull" ps 2>&1)
printf '%s\n' "$listed" | grep -Eq "^qtrap +$(address_of qtrap | sed 's/\./\\./g') +qemu +vm +running\$" ||
	fail "a running vm is not listed" "$listed"
cases=$((cases + 1))
tries=0
until grep -q '^ready$' "$root/trap.out" 2>/dev/null || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
timeout 10 "$hull" kill -s TERM qtrap > /dev/null 2>&1
wait "$runner"
got=$?
[ "$got" = 0 ] && grep -q '^signal=15$' "$root/trap.out" && grep -q '^after$' "$root/trap.out" ||
	fail "a TERM through the agent was not the workload's to catch: $got" \
		"$(cat "$root/trap.out"); core.log: $(cat "$XDG_RUNTIME_DIR/hull/core.log" 2>&1)"

conf wait '(backend vm) (hostname "qwait") (command "/probe" "say" "up" "wait")'
cases=$((cases + 1))
(cd / && exec timeout -k 2 60 "$hull" run -f "$root/wait.conf" > /dev/null 2>&1) &
runner=$!
await qwait
started=$(date +%s)
kill -TERM "$runner"
wait "$runner"
got=$?
took=$(($(date +%s) - started))
[ "$got" = 143 ] && [ "$took" -lt 10 ] ||
	fail "SIGTERM to hull run ended a vm with $got after ${took}s, wanted 143" ""

# exec: commands in a running machine, each on a channel of the agent's.
# The machine sleeps rather than waits, since these take longer than
# wait's twenty seconds.
# (stdin true): the run's stdin is the command's, through the agent, whole
# and ended; more than any buffer between holds, so it goes on credit.
head -c 3000000 /dev/urandom > "$root/noise"
whole=$(/bin/sh -c 'exec "$0" count < "$1"' "$root/rootfs/probe" "$root/noise")
conf fed '(backend vm) (hostname "fed") (stdin true) (command "/probe" "count")'
cases=$((cases + 2))
out=$(cd / && timeout 120 "$hull" run -f "$root/fed.conf" < "$root/noise" 2>&1)
printf '%s\n' "$out" | tr -d '\r' | grep -qxF -- "${whole:-nothing}" || fail "3 MB of a vm's run's stdin, wanted '$whole'" "$out"
out=$(cd / && timeout 120 "$hull" run -f "$root/fed.conf" < /dev/null 2>&1)
printf '%s\n' "$out" | grep -q '^bytes=0 ' || fail "a vm's run's empty stdin" "$out"
rm -f "$root/noise"

conf execd '(backend vm) (hostname "qexec") (env (GREETING "hi")) (command "/probe" "sleep" "120")'
(cd / && exec timeout -k 2 140 "$hull" run -f "$root/execd.conf" > /dev/null 2>&1) &
execer=$!
await qexec
xcase 4 '^hello$' "$hull" exec qexec /probe say hello env GREETING host exit 4
xcase 4 '^GREETING=hi$' "$hull" exec qexec /probe say hello env GREETING host exit 4
xcase 4 '^host=qexec$' "$hull" exec qexec /probe say hello env GREETING host exit 4
xcase 127 '/nope: No such file or directory' "$hull" exec qexec /nope
xcase 0 '^stdin=\(none\)$' sh -c '"$0" exec qexec /probe stdin < /dev/null' "$hull"

# stdin on the agent's credit: whole and in order, and to a command that
# does not read for six seconds.
want=$(seq 1 200000 | python3 -c 'import sys
h = 2166136261
data = sys.stdin.buffer.read()
for b in data:
	h = ((h ^ b) * 16777619) & 0xffffffff
print("bytes=%d fnv=%08x" % (len(data), h))')
xcase 0 "^$want\$" sh -c 'seq 1 200000 | "$0" exec qexec /probe count' "$hull"
xcase 0 '^bytes=300000 ' sh -c 'head -c 300000 /dev/zero | "$0" exec qexec /probe sleep 6 count' "$hull"
# Many times the agent's 64 KiB, to a command not reading: held on the
# agent's credit, none of it refused.
xcase 0 '^bytes=3000000 ' sh -c 'head -c 3000000 /dev/zero | "$0" exec qexec /probe sleep 3 count' "$hull"

# Output on the host's credit: 3 MB whole, as the same probe on the host
# writes it; 20 MB to a reader seven seconds behind, whole, while the
# machine goes on serving another exec.
want=$("$probe" spew 3000000 | "$probe" count)
xcase 0 "^$want\$" sh -c '"$0" exec qexec /probe spew 3000000 | "$1" count' "$hull" "$probe"
# Held, not read into the host: two seconds in, the machine counts one
# process more, the command still writing.
cases=$((cases + 1))
before=$(timeout 10 "$hull" exec qexec /probe procs 2>&1)
(timeout -k 2 30 "$hull" exec qexec /probe spew 20000000 | (sleep 7; wc -c) > "$root/held.out" 2>&1) &
held=$!
sleep 2
during=$(timeout 10 "$hull" exec qexec /probe procs 2>&1)
started=$(date +%s)
out=$(timeout 10 "$hull" exec qexec /probe say free 2>&1)
took=$(($(date +%s) - started))
[ "${during#procs=}" = "$((${before#procs=} + 1))" ] && [ "$out" = free ] && [ "$took" -lt 3 ] ||
	fail "a command whose reader is behind was not held, or the machine with it" \
		"$before, then $during; $out after ${took}s"
wait "$held"
name="held"
out=$(cat "$root/held.out")
got=0
has 0 '^20000000$'

# The workload's own output on the same credit, since 2026-10-29: a run
# read seven seconds late gets all 8 MB, eight times the log, with
# nothing said lost, where it had lost all but the last MiB or so; and
# while a run is held, the machine answers an exec, the agent reading
# every other channel, and a stop ends it at once.
conf vheld '(backend vm) (mutable overlay) (network none) (command "/probe" "spew" "8000000")'
want=$("$probe" spew 8000000 | "$probe" count)
cases=$((cases + 1))
got_held=$(timeout -k 2 120 "$hull" run -f "$root/vheld.conf" 2> "$root/vheld.err" |
	(sleep 7; "$probe" count))
[ "$got_held" = "$want" ] && ! grep -q 'output lost' "$root/vheld.err" ||
	fail "a vm's run read late lost its output" "$got_held, not $want: $(cat "$root/vheld.err")"
conf vstuck '(backend vm) (mutable overlay) (network none) (hostname "vstuck") (command "/probe" "spew" "50000000")'
# Into a fifo opened here and never read, then closed: the run's next
# write fails, and it ends then, rather than when a reader would.
rm -f "$root/vstuck.fifo"
mkfifo "$root/vstuck.fifo"
(timeout -k 2 90 "$hull" run -f "$root/vstuck.conf" > "$root/vstuck.fifo" 2> /dev/null) &
vstuckrun=$!
exec 8< "$root/vstuck.fifo"
tries=0
until "$hull" ps 2>/dev/null | grep -q '^vstuck .*running$' || [ "$tries" -ge 120 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
sleep 2
cases=$((cases + 1))
started=$(date +%s)
out=$(timeout 20 "$hull" exec vstuck /probe say answered 2>&1)
took=$(($(date +%s) - started))
[ "$out" = answered ] && [ "$took" -lt 5 ] ||
	fail "a vm whose run was held did not answer an exec" "$out after ${took}s"
cases=$((cases + 1))
started=$(date +%s)
"$hull" stop --timeout 5 vstuck > /dev/null 2>&1
took=$(($(date +%s) - started))
[ "$took" -lt 4 ] && ! "$hull" ps 2>/dev/null | grep -q '^vstuck .*running$' ||
	fail "a vm held by a run that never read was not stopped at once" "${took}s"
exec 8<&-
wait "$vstuckrun" 2> /dev/null
rm -f "$root/vstuck.fifo"

# A terminal of the size asked, resized; spoken by hand, as a frontend not
# ours might, so that the sizes are the test's own.
cases=$((cases + 1))
out=$(timeout 20 python3 -c '
import os, socket, struct, sys, time
s = socket.socket(socket.AF_UNIX)
s.settimeout(15)
d = os.open(os.environ["XDG_RUNTIME_DIR"] + "/hull", os.O_PATH)
s.connect("/proc/self/fd/%d/core.sock" % d)
got = b""
def say(m):
	s.sendall(struct.pack(">I", len(m)) + m)
def hear(text):
	global got
	while text not in got:
		chunk = s.recv(4096)
		if not chunk:
			break
		got += chunk
say(b"(5:hello(2:ch1:0)(5:proto1:1))")
say(b"(4:exec(4:argv6:/probe3:tty5:winch)(2:ch1:1)(7:machine5:qexec)(3:tty(4:cols3:100)(4:rows2:30)))")
hear(b"ready")
say(b"(5:winch(2:ch1:1)(4:cols3:120)(4:rows2:40))")
hear(b"6:exited")
print(got.decode("latin-1"))
' 2>&1)
printf '%s\n' "$out" | grep -q 'tty=yes' && printf '%s\n' "$out" | grep -q 'size=100x30' &&
	printf '%s\n' "$out" | grep -q 'controlling=yes' && printf '%s\n' "$out" | grep -q 'size=120x40' ||
	fail "a terminal was not of the size asked, or not resized" "$out"

# ssh: the machine's /bin/sh, here the probe saying what it was given,
# on a terminal, with the frontend's TERM as its argument.
mkdir -p "$dir/rootfs/bin"
cp "$probe" "$dir/rootfs/bin/sh"
cases=$((cases + 1))
out=$(HULL=$hull SHELL=/bin/sh timeout 30 script -qec 'TERM=xterm-hull "$HULL" ssh qexec' \
	/dev/null 2>&1 | tr -d '\r')
printf '%s\n' "$out" | grep -q '^sh 4=xterm-hull$' && printf '%s\n' "$out" | grep -q '^tty=yes$' ||
	fail "ssh gave no shell on a terminal with the frontend's TERM" "$out"

# A TERM to hull exec is the command's, which catches it and goes on.
cases=$((cases + 1))
rm -f "$root/xtrap.out"
(timeout -k 2 30 "$hull" exec qexec /probe trap say after > "$root/xtrap.out" 2>&1) &
trapper=$!
tries=0
until grep -q '^ready$' "$root/xtrap.out" 2>/dev/null || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
kill -TERM "$trapper"
wait "$trapper"
got=$?
[ "$got" = 0 ] && grep -q '^signal=15$' "$root/xtrap.out" && grep -q '^after$' "$root/xtrap.out" ||
	fail "a TERM to hull exec was not the command's to catch: $got" "$(cat "$root/xtrap.out")"

# A frontend killed takes its command with it: the machine counts as many
# processes after as before.
cases=$((cases + 1))
before=$(timeout 10 "$hull" exec qexec /probe procs 2>&1)
head -c 2000000 /dev/zero | timeout -s KILL 2 "$hull" exec qexec /probe sleep 30 > /dev/null 2>&1
sleep 1
after=$(timeout 10 "$hull" exec qexec /probe procs 2>&1)
[ -n "$before" ] && [ "$before" = "$after" ] ||
	fail "a command outlived its killed frontend" "before $before, after $after"

# A vm paused: qemu stopped whole, so a command in the guest ticks no
# more while it is and goes on after; the machine is shown paused.
(timeout 60 "$hull" exec qexec /probe ticks 300 > "$root/qticks.out" 2>&1) &
ticker=$!
qticks() { grep -c '^tick=' "$root/qticks.out"; }
tries=0
until [ "$(qticks)" -ge 3 ] || [ "$tries" -ge 80 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
xcase 0 '' "$hull" pause qexec
xcase 0 '^qexec +127\.107\.[0-9.]+ +qemu +vm +paused$' "$hull" ps
sleep 0.5
before=$(qticks)
sleep 1.5
cases=$((cases + 1))
[ "$(qticks)" = "$before" ] || fail "a paused vm went on ticking" "$before, then $(qticks)"
xcase 0 '' "$hull" unpause qexec
sleep 1.5
cases=$((cases + 1))
[ "$(qticks)" -ge $((before + 5)) ] || fail "an unpaused vm did not go on" "$before, then $(qticks)"
kill "$ticker" 2>/dev/null
wait "$ticker" 2>/dev/null

# What the host spends on a vm: qemu's own CPU time, io and memory, which
# hold the guest's. An exec's 300 ms of CPU, 300 more in a child it
# reaps, and 4 MiB written through 9p show in qemu's figures.
figure() { # NAME STATS: one figure of hull stats, the cpu in microseconds
	printf '%s\n' "$2" | awk -v name="$1" '$1 == name { gsub(/\./, "", $2); print $2 + 0 }'
}
first=$(timeout 10 "$hull" stats qexec 2>&1)
xcase 0 '^filled=4$' "$hull" exec qexec /probe spin 300 reap 300 fill /written 4
second=$(timeout 10 "$hull" stats qexec 2>&1)
rm -f "$root/rootfs/written"
# The guest's 300 ms are by its own clock, which on a loaded host runs on
# while its CPU is another's: spun again until the host has spent them,
# ten times at most, which an idle guest's housekeeping does not reach.
tries=0
until [ "$(figure cpu "$second")" -ge $(($(figure cpu "$first") + 590000)) ] 2>/dev/null ||
      [ "$tries" -ge 10 ]; do
	tries=$((tries + 1))
	timeout 30 "$hull" exec qexec /probe spin 300 reap 300 > /dev/null 2>&1
	second=$(timeout 10 "$hull" stats qexec 2>&1)
done
cases=$((cases + 1))
[ "$(figure cpu "$second")" -ge $(($(figure cpu "$first") + 590000)) ] 2>/dev/null ||
	fail "stats: a vm's cpu, wanted the exec's 0.6 s more" "$first
$second"
cases=$((cases + 1))
[ "$(figure io "$second")" -ge $(($(figure io "$first") + 4194304)) ] 2>/dev/null ||
	fail "stats: a vm's io, wanted the exec's 4 MiB more" "$first
$second"
cases=$((cases + 1))
[ "$(figure memory "$second")" -ge 33554432 ] 2>/dev/null ||
	fail "stats: a vm's memory, wanted at least 32 MiB" "$second"

# A machine that stops takes its commands, and their frontends hear it at
# once, 137.
cases=$((cases + 1))
(timeout -k 2 30 "$hull" exec qexec /probe sleep 30 > /dev/null 2>&1; echo $? > "$root/xstop.out") &
waiter=$!
sleep 1
started=$(date +%s)
timeout 20 "$hull" stop qexec > /dev/null 2>&1
wait "$waiter"
got=$(cat "$root/xstop.out")
took=$(($(date +%s) - started))
[ "$got" = 137 ] && [ "$took" -lt 8 ] ||
	fail "an exec in a stopped machine ended $got after ${took}s, wanted 137 at once" ""
wait "$execer" 2>/dev/null
xcase 1 'the machine is not running' "$hull" stats qexec

# A machine not kept dies with its core: nothing could manage it after.
conf kept '(backend vm) (hostname "qkept") (command "/probe" "wait")'
cases=$((cases + 1))
others=$(passts_now)
(cd / && exec timeout -k 2 60 "$hull" run -f "$root/kept.conf" > /dev/null 2>&1) &
runner=$!
await qkept
core=$(head -1 "$XDG_RUNTIME_DIR/hull/core.lock" 2>/dev/null)
if [ -z "$core" ]; then
	fail "no core to kill" ""
else
	kill -KILL "$core"
	sleep 1
	left=$(pgrep -f "^qemu-system-x86_64 .*$XDG_RUNTIME_DIR/hull/qemu-")
	[ -z "$left" ] || fail "a vm outlived its core" "$(ps -o pid,args -p "$left")"
	cases=$((cases + 1))
	left=$(passts_new "$others")
	[ -z "$left" ] || fail "a vm's passt outlived its core" "$(ps -o pid,args -p "$left")"
fi
wait "$runner" 2>/dev/null
# Its directory is left, the core gone: the next core's first machine
# removes it, which the last case requires.

# A kept one outlives a core killed outright, and the core `hull ps`
# starts takes it back: what the workload wrote while no core held it, an
# exec, its port forwarded again, and its exit; then nothing left. Before
# that, a host that cannot give the token is not believed, and the agent
# listens on for the real one. The workload writes `during` two seconds
# in, while no core holds it, as the test waits four after the kill; it
# then waits up to 20 s to be served on its port, and 12 s more, for an
# exec and a second machine's boot. It has a screen, whose link the core
# that takes it back removes at its end.
conf adopt '(backend vm) (hostname "qadopt") (on_disconnect keep) (display vnc)' \
	'(ports (port (host 18097) (guest 97)))' \
	'(command "/probe" "say" "before" "sleep" "2" "say" "during" "serve" "tcp" "97" "say" "after" "sleep" "12" "exit" "5")'
(cd / && exec timeout -k 2 90 "$hull" run -f "$root/adopt.conf" > /dev/null 2>&1) &
runner=$!
await qadopt
cases=$((cases + 1))
kept_file=$XDG_RUNTIME_DIR/hull/machines/qadopt
[ -f "$kept_file" ] || fail "a kept vm has no file for the next core" "$(ls "$XDG_RUNTIME_DIR/hull")"
kill -KILL "$(head -1 "$XDG_RUNTIME_DIR/hull/core.lock")" 2> /dev/null
wait "$runner" 2>/dev/null
sleep 4
cases=$((cases + 1))
left=$(pgrep -f "^qemu-system-x86_64 .*$XDG_RUNTIME_DIR/hull/qemu-")
[ -n "$left" ] || fail "a kept vm died with its core" ""
cid=$(grep -ao 'cid [0-9]*' "$kept_file" | cut -d' ' -f2)
cases=$((cases + 1))
out=$(timeout 20 python3 -c '
import socket, struct, sys
s = socket.socket(socket.AF_VSOCK, socket.SOCK_STREAM)
s.settimeout(10)
s.connect((int(sys.argv[1]), 1))
def say(m):
	s.sendall(struct.pack(">I", len(m)) + m)
# The agent may close as soon as it has read the false token, before the
# exec is sent: a closed connection, whenever it closes, is the answer.
try:
	say(b"(5:hello(2:ch1:0)(8:features)(5:proto1:1))")
	say(b"(6:resume(2:ch1:0)(5:token32:" + b"x" * 32 + b"))")
	say(b"(4:exec(4:argv6:/probe)(2:ch1:7)(3:tty5:false))")
except (BrokenPipeError, ConnectionResetError):
	pass
got = b""
while True:
	try:
		piece = s.recv(4096)
	except ConnectionResetError:
		break
	if not piece:
		break
	got += piece
# Told nothing but hello: not started, nothing the workload wrote, no exit.
leaked = any(word in got for word in (b"started", b"data", b"exited"))
print("believed" if leaked else "closed", repr(got[:200]))
' "$cid" 2>&1)
printf '%s\n' "$out" | grep -q '^closed ' || fail "a host without the token was believed" "$out"
cases=$((cases + 1))
out=$(timeout 60 "$hull" ps 2>&1)
printf '%s\n' "$out" | grep -q '^qadopt .*running$' &&
	grep -q '^hull core: machine qadopt is taken back$' "$XDG_RUNTIME_DIR/hull/core.log" ||
	fail "the next core did not take the kept vm back" "$out
$(cat "$XDG_RUNTIME_DIR/hull/core.log")"
at=$(address_of qadopt)
out=$(timeout 30 python3 -c '
import socket, sys, time
deadline = time.time() + 20
while time.time() < deadline:
	# Until the machine greets: before its serve listens, the forwarded
	# connection is refused inside, and the host side just closes.
	try:
		s = socket.create_connection((sys.argv[1], 18097), timeout=5)
		if s.recv(100).startswith(b"hello from the machine"):
			s.sendall(b"hi again\n")
			s.close()
			print("sent")
			break
		s.close()
	except OSError:
		pass
	time.sleep(0.2)
' "$at" 2>&1)
sent=$out
cases=$((cases + 1))
out=$(timeout 30 "$hull" exec qadopt /probe say "in it" 2>&1)
[ "$out" = "in it" ] || fail "an exec in a taken-back vm said '$out'" ""
# A machine started meanwhile sweeps dead cores' directories, and the
# one the taken-back machine uses, named for the core that went, is not
# one of them.
conf brief2 '(backend vm) (command "/probe" "say" "brief")'
name=brief2
boot brief2
has 0 '^brief$'
cases=$((cases + 1))
adopted_dir=$(grep -a '^dir ' "$kept_file" | cut -d' ' -f2-)
[ -f "$adopted_dir/console.log" ] ||
	fail "a taken-back vm's directory was swept" "$adopted_dir: $(ls "$adopted_dir" 2>&1)"
cases=$((cases + 1))
logs=$(timeout 30 "$hull" logs -f qadopt 2>&1)
[ "$sent" = sent ] && printf '%s\n' "$logs" | grep -q '^during$' &&
	printf '%s\n' "$logs" | grep -q '^served=hi again$' && printf '%s\n' "$logs" | grep -q '^after$' ||
	fail "a taken-back vm's port or what it wrote meanwhile was lost" "$sent; $logs"
cases=$((cases + 1))
out=$(timeout 30 "$hull" attach qadopt 2>&1)
got=$?
[ "$got" = 5 ] || fail "a taken-back vm's exit was $got, wanted 5" "$out"
cases=$((cases + 1))
sleep 2
left=$(pgrep -f "^qemu-system-x86_64 .*$XDG_RUNTIME_DIR/hull/qemu-")
[ ! -e "$kept_file" ] && [ -z "$left" ] ||
	fail "a taken-back vm's file or qemu is left" "$(ls "$XDG_RUNTIME_DIR/hull/machines") $left"
# Its screen's link, made by the core that started it, removed by the one
# that took it back.
cases=$((cases + 1))
[ -n "$at" ] && [ ! -L "$XDG_RUNTIME_DIR/hull/display/$at" ] ||
	fail "a taken-back vm's display link is left" "$(ls -l "$XDG_RUNTIME_DIR/hull/display" 2>&1)"
# The same over (transport serial), the agent's channel a virtio-serial
# port behind agent.sock in the machine's directory, as where vhost-vsock
# is not open to the user: a kept vm outliving its core; a host on the
# socket with a false token, whose exec sent after it must not reach the
# next host's stream, a port having no boundary between hosts as a vsock
# connection does; then the next core taking it back, an exec, what it
# wrote meanwhile, and its exit.
conf sadopt '(backend vm) (hostname "qsadopt") (on_disconnect keep) (tuning (qemu (transport serial)))' \
	'(command "/probe" "say" "before" "sleep" "2" "say" "during" "sleep" "12" "exit" "5")'
(cd / && exec timeout -k 2 90 "$hull" run -f "$root/sadopt.conf" > /dev/null 2>&1) &
runner=$!
await qsadopt
kept_file=$XDG_RUNTIME_DIR/hull/machines/qsadopt
kill -KILL "$(head -1 "$XDG_RUNTIME_DIR/hull/core.lock")" 2> /dev/null
wait "$runner" 2>/dev/null
sleep 4
sock=$(grep -a '^dir ' "$kept_file" 2>/dev/null | cut -d' ' -f2-)/agent.sock
cases=$((cases + 1))
out=$(timeout 20 python3 -c '
import socket, struct, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.settimeout(3)
s.connect(sys.argv[1])
def say(m):
	s.sendall(struct.pack(">I", len(m)) + m)
say(b"(5:hello(2:ch1:0)(8:features)(5:proto1:1))")
say(b"(6:resume(2:ch1:0)(5:token32:" + b"x" * 32 + b"))")
say(b"(4:exec(4:argv6:/probe)(2:ch1:7)(3:tty5:false))")
got = b""
while True:
	try:
		piece = s.recv(4096)
	except (socket.timeout, ConnectionResetError):
		break
	if not piece:
		break
	got += piece
leaked = any(word in got for word in (b"started", b"data", b"exited"))
print("believed" if leaked else "closed", repr(got[:200]))
' "$sock" 2>&1)
printf '%s\n' "$out" | grep -q '^closed ' || fail "a host without the token was believed over serial" "$out"
cases=$((cases + 1))
out=$(timeout 60 "$hull" ps 2>&1)
printf '%s\n' "$out" | grep -q '^qsadopt .*running$' ||
	fail "the next core did not take the kept serial vm back" "$out
$(tail -5 "$XDG_RUNTIME_DIR/hull/core.log")"
cases=$((cases + 1))
out=$(timeout 30 "$hull" exec qsadopt /probe say "in it" 2>&1)
[ "$out" = "in it" ] || fail "an exec in a taken-back serial vm said '$out'" ""
cases=$((cases + 1))
logs=$(timeout 30 "$hull" logs -f qsadopt 2>&1)
printf '%s\n' "$logs" | grep -q '^during$' ||
	fail "what a taken-back serial vm wrote meanwhile was lost" "$logs"
cases=$((cases + 1))
out=$(timeout 30 "$hull" attach qsadopt 2>&1)
got=$?
[ "$got" = 5 ] || fail "a taken-back serial vm's exit was $got, wanted 5" "$out"
# (transport uart): the agent over a 16550 UART, as a machine with no
# virtio-serial has it -- VirtualBox's. An 8250's open clears its FIFO,
# so the host waits for the agent's ready line before it sends; without
# that the hello was lost and the run ended "did not answer". A run, an
# exec in it, its exit; and keep refused, a UART never saying its host
# has gone.
conf uart '(backend vm) (hostname "quart") (tuning (qemu (transport uart)))' \
	'(command "/probe" "say" "over a uart" "sleep" "6" "exit" "4")'
(cd / && exec timeout -k 2 60 "$hull" run -f "$root/uart.conf" > "$root/uart.out" 2>&1) &
runner=$!
await quart
cases=$((cases + 1))
out=$(timeout 20 "$hull" exec quart /probe say "exec in it" 2>&1)
[ "$out" = "exec in it" ] || fail "an exec over a uart said '$out'" ""
wait "$runner"
got=$?
out=$(cat "$root/uart.out")
name='a run over a uart'
has 4 '^over a uart$'
conf uartkeep '(backend vm) (on_disconnect keep) (tuning (qemu (transport uart)))' \
	'(command "/probe" "say" "no")'
name='(on_disconnect keep) over a uart'
boot uartkeep
has 125 'says when its host goes'
rm -f "$root/uart.out"
# A kept vm whose workload ends while no core holds it waits for the next
# core, and its exit is that core's to report: 7 here, a second after its
# core is killed.
conf ended '(backend vm) (hostname "qended") (on_disconnect keep)' \
	'(command "/probe" "say" "up" "sleep" "2" "exit" "7")'
(cd / && exec timeout -k 2 60 "$hull" run -f "$root/ended.conf" > /dev/null 2>&1) &
runner=$!
await qended
kill -KILL "$(head -1 "$XDG_RUNTIME_DIR/hull/core.lock")" 2> /dev/null
wait "$runner" 2>/dev/null
sleep 4
cases=$((cases + 1))
out=$(timeout 60 "$hull" attach qended 2>&1)
got=$?
[ "$got" = 7 ] || fail "a kept vm that ended with no core exited $got, wanted 7" "$out
$(cat "$XDG_RUNTIME_DIR/hull/core.log")"
cases=$((cases + 1))
sleep 2
left=$(pgrep -f "^qemu-system-x86_64 .*$XDG_RUNTIME_DIR/hull/qemu-")
[ -z "$left" ] && [ ! -e "$XDG_RUNTIME_DIR/hull/machines/qended" ] ||
	fail "a kept vm that ended with no core was left" "$left"

# A kept file whose pid is not its machine's qemu, as after the pid has
# been given to another process, is forgotten, and that process is let
# be: here a sleep of the test's own, read by a core that starts once the
# last has left, 10 s at most.
tries=0
while [ -S "$XDG_RUNTIME_DIR/hull/core.sock" ] && [ "$tries" -lt 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
sleep 30 &
stranger=$!
state=$(printf 'pid %s\ncid 3\npasst 0\ndir %s/hull/qemu-1-1\ntoken %064d\n' \
	"$stranger" "$XDG_RUNTIME_DIR" 0)
printf '(4:kept(7:machine6:qfaked)(6:engine4:qemu)(5:class2:vm)(5:state%d:%s))' \
	"${#state}" "$state" > "$XDG_RUNTIME_DIR/hull/machines/qfaked"
cases=$((cases + 1))
out=$(timeout 30 "$hull" ps 2>&1)
! printf '%s\n' "$out" | grep -q '^qfaked ' &&
	grep -q '^hull core: machine qfaked is forgotten: its qemu is gone$' "$XDG_RUNTIME_DIR/hull/core.log" &&
	kill -0 "$stranger" 2> /dev/null ||
	fail "a kept file naming another process was believed, or it was harmed" "$out
$(cat "$XDG_RUNTIME_DIR/hull/core.log")"
kill "$stranger" 2> /dev/null
wait "$stranger" 2> /dev/null

# The emu class: the same machine under TCG.
conf emu '(backend emu) (mutable overlay) (command "/probe" "say" "under tcg" "read"' \
	'"/sys/devices/system/clocksource/clocksource0/available_clocksource" "write" "/emulated" "cpu")'
name=emu
boot emu 120
has 0 '^under tcg$'
# qemu's max less AVX, as for every x86_64 guest whose libc does not need
# x86-64-v3 -- this one has none: TCG's masked loads fault on lanes the
# mask leaves out (project.md section 5.3). MOVBE, which max has, stays.
has 0 '^cpu=avx=0 avx2=0 fma=0 movbe=1$'
# An overlay under TCG too, its write the machine's.
has 0 '^write=ok$'
cases=$((cases + 1))
[ ! -e "$root/rootfs/emulated" ] || fail "an emu overlay's write reached the directory" ""
# Emulated: no KVM clock, which the vm case above has.
cases=$((cases + 1))
if printf '%s\n' "$out" | grep -q 'kvm-clock'; then
	fail "the emu class ran with KVM" "$out"
fi

# A guest whose libc was built for x86-64-v3 keeps AVX and AVX2, which it
# needs to start at all: the rootfs again, with a libc.so.6 marked so where
# Fedora and RHEL keep theirs -- the engine reads its GNU property note.
if printf 'int marker;\n' | cc -x c -shared -Wl,-z,x86-64-v3 -o "$root/v3marker.so" - 2> /dev/null &&
   LC_ALL=C readelf -n "$root/v3marker.so" 2> /dev/null | grep -q 'x86 ISA needed: x86-64-v3'; then
	cp -a "$root/rootfs" "$root/v3root"
	mkdir -p "$root/v3root/usr/lib64"
	cp "$root/v3marker.so" "$root/v3root/usr/lib64/libc.so.6"
	printf '(machine (source "dir:./v3root") (backend emu) (mutable overlay) (command "/probe" "cpu"))\n' \
		> "$root/emuv3.conf"
	name=emuv3
	boot emuv3 120
	has 0 '^cpu=avx=1 avx2=1 fma=1 movbe=1$'
else
	printf 'qemu: the x86-64-v3 guest not tried: cc cannot mark a library -z x86-64-v3\n'
fi

# Secrets (J.3), placed by the agent: the core that writes them on the
# host needs a tmpfs, so they run in a runtime directory of their own,
# made under /dev/shm and removed once that core has left. A dir of their
# own too, as the agent needs /run, which rootfs/ has not, for that case.
shm=$(mktemp -d /dev/shm/hull-qemu-test.XXXXXX)
mkdir -p "$root/secret/run" "$root/secret/proc" "$root/secret/dev" "$root/secret/sys"
cp "$probe" "$root/secret/probe"
printf 'from a file\n' > "$root/pw.txt"
printf '(machine (source "dir:./secret") (backend vm) (command %s) (secrets %s))\n' \
	'"/probe" "list" "/run/hull/secrets" "read" "/run/hull/secrets/pw" "owner" "/run/hull/secrets/pw" "env" "made" "write" "/run/hull/secrets/new"' \
	'(pw (source "file:pw.txt")) (made (source "exec:printf made") (expose env))' > "$root/secret.conf"
name=secret
out=$(cd / && XDG_RUNTIME_DIR=$shm timeout 60 "$hull" run -f "$root/secret.conf" 2>&1)
got=$?
has 0 '^list= made pw$'
has 0 '^read=from a file$'
has 0 '^owner=0:0 0400$'
has 0 '^made=made$'
has 0 '^write=Read-only file system$'
printf '(machine (source "dir:./rootfs") (backend vm) (command "/probe" "say" "ran") %s)\n' \
	'(secrets (pw (source "file:pw.txt")))' > "$root/norun.conf"
name=norun
out=$(cd / && XDG_RUNTIME_DIR=$shm timeout 60 "$hull" run -f "$root/norun.conf" 2>&1)
got=$?
has 125 'no /run for its secrets'
tries=0
while [ -S "$shm/hull/core.sock" ] && [ "$tries" -lt 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
cases=$((cases + 1))
left=$(ls -A "$shm/hull/secrets" 2>&1; ls -d "$shm"/hull/qemu-* 2>/dev/null)
[ -z "$left" ] || fail "a vm's secrets or its directory were left" "$left"
rm -rf "${shm:?}"

# Appendix F's fetched kernel: where the host's kernel cannot be read, as
# Ubuntu keeps /boot/vmlinuz root's alone, a vm boots the Debian kernel
# `hull kernel fetch` put in the user's cache, with its own modules.
# HULL_BOOT_DIR stands for an unreadable /boot, so each machine here gets
# a core of its own, started with it and its cache: a core outlives the
# run that started it, and a second run would otherwise reach the first's.
# The kernel is fetched once into the suite's cache, kept between runs;
# offline, the case says so.
nokernel=$(mktemp -d "$root/run-nokernel.XXXXXX")
fetchedrun=$(mktemp -d "$root/run-fetched.XXXXXX")
cloudfetched=$(mktemp -d "$root/run-cloudf.XXXXXX")
chosenrun=$(mktemp -d "$root/run-chosen.XXXXXX")
mkdir -p "$root/cache-empty"
krelease=$(sed -n 's/^#define HULL_KERNEL_RELEASE "\(.*\)"$/\1/p' engine/kernel.h)
printf '(machine (source "dir:./rootfs") (backend vm) (mutable overlay) %s %s)\n' \
	'(tuning (vm (profile full)))' \
	"(command \"/probe\" \"say\" \"fetched\" \"list\" \"/lib/modules/$krelease\")" \
	> "$root/vfetched.conf"
name='a vm with no kernel to read'
out=$(cd / && XDG_RUNTIME_DIR=$nokernel XDG_CACHE_HOME="$root/cache-empty" \
	HULL_BOOT_DIR=/nonexistent timeout 60 "$hull" run -f "$root/vfetched.conf" 2>&1)
got=$?
has 125 'no kernel has been fetched: `hull kernel fetch`'
# A host kernel built without a module every vm needs, as Debian's cloud
# kernel has no 9p: HULL_MODULES_DIR stands for its /lib/modules, empty.
# With nothing fetched, the refusal names the module and the fetch.
cloudmods=$(mktemp -d "$root/cloudmods.XXXXXX")
: > "$cloudmods/modules.dep"
: > "$cloudmods/modules.builtin"
cloudrun=$(mktemp -d "$root/run-cloud.XXXXXX")
name='a vm on a host kernel lacking a module, none fetched'
out=$(cd / && XDG_RUNTIME_DIR=$cloudrun XDG_CACHE_HOME="$root/cache-empty" \
	HULL_MODULES_DIR=$cloudmods timeout 60 "$hull" run -f "$root/vfetched.conf" 2>&1)
got=$?
has 125 "has no [a-z0-9_]* module, which every vm of hull's needs, .*\`hull kernel fetch\`"
name='kernel fetch'
out=$(XDG_CACHE_HOME="$root/cache" timeout 300 "$hull" kernel fetch 2>&1)
got=$?
if [ "$got" -ne 0 ] && printf '%s\n' "$out" | grep -q 'answered\|could not\|resolve\|connect'; then
	printf 'qemu: the fetched kernel not tried: %s\n' "$out"
else
	has 0 "^$root/cache/hull/kernel-[0-9]"
	# Its modules are its own: Debian's package has no build or source
	# link in its module directory, where the host's install has both.
	name='a vm on the fetched kernel'
	out=$(cd / && XDG_RUNTIME_DIR=$fetchedrun XDG_CACHE_HOME="$root/cache" \
		HULL_BOOT_DIR=/nonexistent timeout 60 "$hull" run -f "$root/vfetched.conf" 2>&1)
	got=$?
	has 0 '^fetched$'
	has 0 '^list= kernel modules\.alias '
	refute_out '^list=.* (build|source)( |$)'
	# The host's kernel readable but lacking a module: the fetched one
	# boots in its place, unasked.
	name='a vm on a host kernel lacking a module, one fetched'
	out=$(cd / && XDG_RUNTIME_DIR=$cloudfetched XDG_CACHE_HOME="$root/cache" \
		HULL_MODULES_DIR=$cloudmods timeout 60 "$hull" run -f "$root/vfetched.conf" 2>&1)
	got=$?
	has 0 '^fetched$'
	has 0 '^list= kernel modules\.alias '
	# (kernel fetched): that kernel by choice, where the host's can be
	# read, on a core of its own started with the host's /boot; native,
	# so no emulated line.
	printf '(machine (source "dir:./rootfs") (backend vm) (mutable overlay) %s %s)\n' \
		'(tuning (vm (kernel fetched)))' \
		"(command \"/probe\" \"say\" \"chosen\" \"list\" \"/lib/modules/$krelease\")" \
		> "$root/vchosen.conf"
	name='(kernel fetched)'
	out=$(cd / && XDG_RUNTIME_DIR=$chosenrun XDG_CACHE_HOME="$root/cache" timeout 60 \
		"$hull" run -f "$root/vchosen.conf" 2>&1)
	got=$?
	has 0 '^chosen$'
	refute_out '^list=.* (build|source)( |$)'
	refute_out 'vm\.kernel\.(bundled|fetched): emulated'
	# Fetched again, at once: it is there.
	name='kernel fetch, again'
	out=$(XDG_CACHE_HOME="$root/cache" timeout 30 "$hull" kernel fetch 2>&1)
	got=$?
	has 0 "^$root/cache/hull/kernel-[0-9]"
	refute_out 'fetching'
fi
for run in "$nokernel" "$fetchedrun" "$chosenrun" "$cloudrun" "$cloudfetched"; do
	tries=0
	while [ -S "$run/hull/core.sock" ] && [ "$tries" -lt 40 ]; do
		tries=$((tries + 1))
		sleep 0.25
	done
done
rm -rf "${nokernel:?}" "${fetchedrun:?}" "${chosenrun:?}" "${cloudrun:?}" "${cloudfetched:?}" "${cloudmods:?}"

# hull's own kernel (Appendix F): `make kernel` builds vmlinuz-hull beside
# hull, Linux with every driver a hull vm uses built in, and (kernel hull)
# boots it, with no modules. Where it is not built, a hull with no kernel
# beside it is refused naming the target; where it is, a machine runs on
# it to its end -- which needed ACPI, the guest otherwise halting and
# qemu running on -- and its /proc/version is not Debian's.
rm -rf "$root/nokernelbin"
mkdir -p "$root/nokernelbin"
cp "$hull" "$(dirname "$hull")/hull-agent" "$root/nokernelbin/"
printf '(machine (source "dir:./rootfs") (backend vm) (mutable overlay) %s %s)\n' \
	'(tuning (vm (kernel hull)))' '(command "/probe" "say" "own kernel" "read" "/proc/version" "exit" "4")' \
	> "$root/vhull.conf"
khnone=$(mktemp -d "$root/run-khnone.XXXXXX")
name='(kernel hull) with no vmlinuz-hull beside hull'
out=$(cd / && XDG_RUNTIME_DIR=$khnone timeout 60 "$root/nokernelbin/hull" run -f "$root/vhull.conf" 2>&1)
got=$?
has 125 '`make kernel` builds it'
if [ -r "$(dirname "$hull")/vmlinuz-hull" ]; then
	khrun=$(mktemp -d "$root/run-kh.XXXXXX")
	name='a vm on hull'"'"'s own kernel'
	out=$(cd / && XDG_RUNTIME_DIR=$khrun timeout 60 "$hull" run -f "$root/vhull.conf" 2>&1)
	got=$?
	has 4 '^own kernel$'
	has 4 '^read=Linux version '
	refute_out '^read=Linux version .*deb13'
	runs="$khnone $khrun"
	# Its own modules, which `make kernel` built beside it, where modprobe
	# looks: mac80211_hwsim and what its modules.dep says it needs, the
	# host's being of another build and never loadable into this one.
	kmodules=$(dirname "$hull")/modules-hull/lib/modules
	khwsim=$(grep -h '/mac80211_hwsim\.ko:' "$kmodules"/*/modules.dep 2>/dev/null)
	if [ -n "$khwsim" ]; then
		loads=
		for module in $(printf '%s\n' "${khwsim#*:}" | tr ' ' '\n' | sed '/^$/d' | tac) "${khwsim%%:*}"; do
			loads="$loads \"load\" \"$module\""
		done
		printf '(machine (source "dir:./rootfs") (backend vm) (mutable overlay) %s %s)\n' \
			'(tuning (vm (kernel hull)))' \
			"(command \"/probe\" $loads \"list\" \"/sys/class/ieee80211\" \"exit\" \"4\")" \
			> "$root/khmodules.conf"
		name='hull'"'"'s own kernel loads its own modules'
		out=$(cd / && XDG_RUNTIME_DIR=$khrun timeout 60 "$hull" run -f "$root/khmodules.conf" 2>&1)
		got=$?
		has 4 '^load=ok$'
		has 4 '^list= phy0 phy1$'
		refute_out '^load=[^o]'
		# And by themselves as they are asked for: the kernel's ciphers for
		# a program, AF_ALG, by the host's own modprobe and python3.
		if [ -x /usr/sbin/modprobe ] || [ -x /sbin/modprobe ]; then
			cat > "$root/alg.py" <<'EOF'
import hashlib, socket
s = socket.socket(socket.AF_ALG, socket.SOCK_SEQPACKET)
s.bind(("hash", "hmac(md5)"))
s.setsockopt(socket.SOL_ALG, socket.ALG_SET_KEY, b"key")
s = socket.socket(socket.AF_ALG, socket.SOCK_SEQPACKET)
s.bind(("skcipher", "cbc(aes)"))
s = socket.socket(socket.AF_ALG, socket.SOCK_SEQPACKET)
s.bind(("hash", "sha1"))
asked, _ = s.accept()
asked.sendall(b"hull")
print("alg", asked.recv(20) == hashlib.sha1(b"hull").digest())
EOF
			printf '(machine (source "dir:/") (backend vm) (mutable overlay) (network none) %s (command "python3" "-I" "%s"))\n' \
				'(tuning (vm (kernel hull)))' "$(cd "$root" && pwd)/alg.py" > "$root/khalg.conf"
			name='hull'"'"'s own kernel gives a program its ciphers, AF_ALG'
			out=$(cd / && XDG_RUNTIME_DIR=$khrun timeout 60 "$hull" run -f "$root/khalg.conf" 2>&1)
			got=$?
			has 0 '^alg True$'
		fi
	else
		printf 'qemu: hull'"'"'s own modules not tried: `make kernel` built none\n'
	fi
	# A volume over the modules hull shares for its kernel is said as the
	# machine starts (netcfgd's veth, inbox 20261124T1905Z): the host's
	# /lib/modules at /usr/lib/modules, and at /lib, each named; one at
	# /srv, and the same volume on the host's kernel, whose modules it is,
	# say nothing.
	for at in /usr/lib/modules /lib /srv; do
		printf '(machine (source "dir:./rootfs") (backend vm) (mutable overlay) %s %s %s)\n' \
			'(tuning (vm (kernel hull)))' \
			"(volumes (volume (host \"/lib/modules\") (guest \"$at\") (mode ro)))" \
			'(command "/probe" "say" "covered" "exit" "4")' > "$root/khcover.conf"
		name="a volume at $at on hull's own kernel"
		out=$(cd / && XDG_RUNTIME_DIR=$khrun timeout 60 "$hull" run -f "$root/khcover.conf" 2>&1)
		got=$?
		if [ "$at" = /srv ]; then
			has 4 '^covered$'
			refute_out 'covers the modules'
		else
			has 4 "^hull: the volume at $at covers the modules of the kernel this machine boots"
		fi
	done
	sed 's|(kernel hull)|(profile full)|' "$root/khcover.conf" | sed 's|"/srv"|"/usr/lib/modules"|' \
		> "$root/khfull.conf"
	name='a volume over /usr/lib/modules on the host'"'"'s kernel'
	out=$(cd / && XDG_RUNTIME_DIR=$khrun timeout 60 "$hull" run -f "$root/khfull.conf" 2>&1)
	got=$?
	has 4 '^covered$'
	refute_out 'covers the modules'
	# The micro profile (section 5.2): on hull's kernel a machine is a
	# microvm, its devices on virtio-mmio and its PCI bus empty; a pin, TCG,
	# no ELF of the kernel, or more volumes than there are slots, is q35, and
	# each still runs.
	if [ -r "$(dirname "$hull")/vmlinux-hull" ]; then
		micro_conf() { # FILE BACKEND TUNING VOLUMES
			printf '(machine (source "dir:./rootfs") (backend %s) (mutable overlay) %s %s %s)\n' \
				"$2" "(tuning (vm (kernel hull) $3))" "${4:+(volumes $4)}" \
				'(command "/probe" "list" "/sys/bus/pci/devices" "exit" "6")' > "$1"
		}
		micro_run() { # NAME FILE
			name=$1
			out=$(cd / && XDG_RUNTIME_DIR=$khrun timeout 120 "${3:-$hull}" run -f "$2" 2>&1)
			got=$?
		}
		micro_conf "$root/micro.conf" vm '' ''
		micro_run 'a vm on hull'"'"'s own kernel is a microvm' "$root/micro.conf"
		has 6 '^list= *$'
		# The default, (kernel bundled), is hull's own where it is built:
		# a microvm, not the host's; (profile full) keeps the host's.
		printf '(machine (source "dir:./rootfs") (backend vm) (mutable overlay) %s)\n' \
			'(command "/probe" "list" "/sys/bus/pci/devices" "read" "/proc/version" "exit" "6")' \
			> "$root/default.conf"
		micro_run 'a vm with no kernel named boots hull'"'"'s own' "$root/default.conf"
		has 6 '^list= *$'
		has 6 '^read=Linux version .*(hull@hull)'
		printf '(machine (source "dir:./rootfs") (backend vm) (mutable overlay) %s %s)\n' \
			'(tuning (vm (profile full)))' \
			'(command "/probe" "read" "/proc/version" "exit" "6")' > "$root/defaultfull.conf"
		micro_run '(profile full) with no kernel named boots the host'"'"'s' "$root/defaultfull.conf"
		has 6 "^read=Linux version $release "
		micro_conf "$root/full.conf" vm '(profile full)' ''
		micro_run '(profile full) on hull'"'"'s own kernel is q35' "$root/full.conf"
		has 6 '^list= 0000:'
		# The agent's port by name, which virtio-console announces after
		# init has started on a machine this quick.
		printf '(machine (source "dir:./rootfs") (backend vm) (mutable overlay) %s %s)\n' \
			'(tuning (vm (kernel hull)) (qemu (transport serial)))' \
			'(command "/probe" "list" "/sys/bus/pci/devices" "exit" "6")' > "$root/microserial.conf"
		micro_run 'a microvm over a serial port' "$root/microserial.conf"
		has 6 '^list= *$'
		printf '(machine (source "dir:./rootfs") (backend vm) (mutable overlay) %s %s)\n' \
			'(tuning (vm (kernel hull)) (qemu (transport uart)))' \
			'(command "/probe" "list" "/sys/bus/pci/devices" "exit" "6")' > "$root/microuart.conf"
		micro_run '(transport uart) on hull'"'"'s own kernel is q35' "$root/microuart.conf"
		has 6 '^list= 0000:'
		# Its NICs in the order q35 gives them: passt's eth0 and each segment
		# next, which the agent and every wire rest on.
		for profile in micro full; do
			printf '(machine (source "dir:./rootfs") (backend vm) (hostname "nics") (mutable overlay) %s %s %s)\n' \
				'(segments "mwa" "mwb" "mwc")' "(tuning (vm (kernel hull) (profile $profile)))" \
				'(command "/probe" "read" "/sys/class/net/eth0/address" "read" "/sys/class/net/eth1/address" "read" "/sys/class/net/eth2/address" "read" "/sys/class/net/eth3/address" "exit" "6")' \
				> "$root/nics-$profile.conf"
		done
		micro_run 'a microvm of four NICs' "$root/nics-micro.conf"
		has 6 '^read=52:54:00:12:34:56$'
		nics_micro=$(printf '%s\n' "$out" | grep '^read=')
		micro_run 'q35 of four NICs' "$root/nics-full.conf"
		has 6 '^read=52:54:00:12:34:56$'
		name='a microvm'"'"'s NICs in q35'"'"'s order'
		cases=$((cases + 1))
		[ "$(printf '%s\n' "$out" | grep '^read=')" = "$nics_micro" ] && [ "$(printf '%s\n' "$nics_micro" | wc -l)" = 4 ] ||
			fail "$name" "$nics_micro
$out"
		micro_conf "$root/microemu.conf" emu '' ''
		micro_run 'hull'"'"'s own kernel under emu is q35' "$root/microemu.conf"
		has 6 '^list= 0000:'
		rm -rf "$root/noelfbin"
		mkdir -p "$root/noelfbin"
		cp "$hull" "$(dirname "$hull")/hull-agent" "$(dirname "$hull")/vmlinuz-hull" "$root/noelfbin/"
		noelf=$(mktemp -d "$root/run-noelf.XXXXXX")
		name='no vmlinux-hull beside hull is q35'
		out=$(cd / && XDG_RUNTIME_DIR=$noelf timeout 120 "$root/noelfbin/hull" run -f "$root/micro.conf" 2>&1)
		got=$?
		has 6 '^list= 0000:'
		runs="$runs $noelf"
		volumes=
		i=0
		while [ "$i" -lt 15 ]; do
			i=$((i + 1))
			mkdir -p "$root/mv$i"
			volumes="$volumes (volume (host \"$root/mv$i\") (guest \"/mv$i\"))"
		done
		micro_conf "$root/micro16.conf" vm '' "$volumes"
		micro_run 'fifteen volumes fill a microvm' "$root/micro16.conf"
		has 6 '^list= *$'
		mkdir -p "$root/mv17"
		micro_conf "$root/micro17.conf" vm '' "$volumes (volume (host \"$root/mv17\") (guest \"/mv17\"))"
		micro_run 'sixteen volumes are q35' "$root/micro17.conf"
		has 6 '^list= 0000:'
		# Whatever the agent's length: qemu puts the initramfs at the top
		# of low memory, and a microvm's tables there grew into its tail,
		# so that fifteen volumes never answered for half the lengths an
		# agent can have, measured; the tail is zeros now. A copy of the
		# agent made longer, a kilobyte at a time across a page, on a core
		# of the copy's, which reads the agent beside it at each start.
		rm -rf "$root/padbin"
		mkdir -p "$root/padbin"
		cp "$hull" "$(dirname "$hull")/vmlinuz-hull" "$(dirname "$hull")/vmlinux-hull" "$root/padbin/"
		padrun=$(mktemp -d "$root/run-pad.XXXXXX")
		for pad in 0 1024 2048 3072; do
			cp "$(dirname "$hull")/hull-agent" "$root/padbin/hull-agent"
			head -c "$pad" /dev/zero >> "$root/padbin/hull-agent"
			name="fifteen volumes on a microvm, the agent $pad bytes longer"
			out=$(cd / && XDG_RUNTIME_DIR=$padrun timeout 120 "$root/padbin/hull" run -f "$root/micro16.conf" 2>&1)
			got=$?
			has 6 '^list= *$'
		done
		runs="$runs $padrun"
	else
		printf 'qemu: a microvm not tried: `make kernel` has not built vmlinux-hull\n'
	fi
	# hal9001's PC firmware in SeaBIOS's place (section 5.2): a q35
	# machine on hull's kernel, entered by PVH where vmlinux-hull is,
	# under TCG and KVM, a command run on it, the core saying it
	# entered by PVH. Each boot's time, the run's whole, beside the
	# default's -- SeaBIOS's q35 under TCG, a microvm under KVM -- three
	# each; and a stop at once after the start.
	hrom=${HAL9001_ROM:-/usr/share/hal9001/hal9001-pc.rom}
	if [ -r "$hrom" ]; then
		hrun=$(mktemp -d "$root/run-hal.XXXXXX")
		runs="$runs $hrun"
		for backend in emu vm; do
			for firmware in bios hal9001; do
				printf '(machine (source "dir:./rootfs") (backend %s) (mutable overlay) %s %s)\n' "$backend" \
					"(tuning (vm (kernel hull) (firmware $firmware)))" \
					'(command "/probe" "say" "on its firmware" "exit" "5")' \
					> "$root/hal-$backend-$firmware.conf"
				times=
				for i in 1 2 3; do
					name="a $backend on $firmware, run $i"
					began=$(date +%s%N)
					out=$(cd / && HULL_HAL9001_ROM_PATH=$hrom XDG_RUNTIME_DIR=$hrun timeout 120 \
						"$hull" run -f "$root/hal-$backend-$firmware.conf" 2>&1)
					got=$?
					times="$times $(( ($(date +%s%N) - began) / 1000000 ))"
					has 5 '^on its firmware$'
				done
				printf 'qemu: a %s on %s ran in%s ms\n' "$backend" "$firmware" "$times"
			done
		done
		cases=$((cases + 1))
		grep -q 'a vm on hal9001.s firmware boots hull.s kernel unpacked, by PVH' "$hrun/hull/core.log" ||
			fail 'a vm on hal9001'"'"'s firmware not entered by PVH' "$(tail -5 "$hrun/hull/core.log")"
		# A stop as it starts: it does not reach the engine until the
		# start is done (section 5.2's power button), so it ends with the
		# boot, the firmware's share of which is too short to press a
		# button in -- measured here, and the run ending by it.
		for firmware in bios hal9001; do
			printf '(machine (source "dir:./rootfs") (backend emu) (mutable overlay) (hostname "stop%s") %s %s)\n' \
				"$firmware" "(tuning (vm (kernel hull) (firmware $firmware)))" '(command "/probe" "say" "up" "trap")' \
				> "$root/halstop.conf"
			began=$(date +%s%N)
			(cd / && HULL_HAL9001_ROM_PATH=$hrom XDG_RUNTIME_DIR=$hrun timeout 120 \
				"$hull" run -f "$root/halstop.conf" > "$root/halstop.out" 2>&1) &
			pid=$!
			tries=0
			until XDG_RUNTIME_DIR=$hrun "$hull" ps 2>/dev/null | grep -q "^stop$firmware " || [ "$tries" -ge 200 ]; do
				tries=$((tries + 1))
				sleep 0.05
			done
			asked=$(( ($(date +%s%N) - began) / 1000000 ))
			XDG_RUNTIME_DIR=$hrun timeout 60 "$hull" stop "stop$firmware" > /dev/null 2>&1
			stopped=$(( ($(date +%s%N) - began) / 1000000 ))
			wait "$pid"
			got=$?
			cases=$((cases + 1))
			[ "$got" != 124 ] || fail "a stop as an emu on $firmware starts did not end it" "$(tail -3 "$root/halstop.out")"
			printf 'qemu: a stop %s ms into an emu'"'"'s start on %s returned at %s ms\n' "$asked" "$firmware" "$stopped"
		done
		# Refused at plan where the ROM is not, the run then 125.
		name='(firmware hal9001) with no ROM'
		out=$(cd / && HULL_HAL9001_ROM_PATH=$root/no-hal9001.rom XDG_RUNTIME_DIR=$hrun timeout 30 \
			"$hull" run -f "$root/hal-vm-hal9001.conf" 2>&1)
		got=$?
		has 125 'vm\.firmware\.hal9001: rejected: .*emerge -n hal9001-pc-rom'
	else
		printf 'qemu: hal9001'"'"'s firmware not tried: no %s\n' "$hrom"
	fi
else
	printf 'qemu: hull'"'"'s own kernel not tried: `make kernel` has not built vmlinuz-hull\n'
	runs=$khnone
fi
for run in $runs; do
	tries=0
	while [ -S "$run/hull/core.sock" ] && [ "$tries" -lt 40 ]; do
		tries=$((tries + 1))
		sleep 0.25
	done
	rm -rf "${run:?}"
done
rm -rf "${root:?}/nokernelbin" "${root:?}/noelfbin" "${root:?}/padbin"

# Phase 2's exit, its ARM half (section 12): an arm64 directory rootfs on
# x86 under emu, qemu-system-aarch64's virt machine booting Debian's arm64
# kernel, which `hull kernel fetch --arch arm64` puts in the cache, with
# the agent built for arm64 beside hull. Each run on a core of its own,
# the engine reading the cache from the core's environment. Where qemu's
# aarch64 system emulator, the cross-built agent or the arm64 probe is
# missing, or the archive cannot be reached, it is said and not run.
arm64_probe=${BUILD_DIR:?}/test/arm64/rootfs/probe
if ! command -v qemu-system-aarch64 > /dev/null || [ ! -x "$(dirname "$hull")/hull-agent-arm64" ] ||
   [ ! -x "$arm64_probe" ]; then
	printf 'qemu: arm64 under emu not tried: no qemu-system-aarch64, hull-agent-arm64 or arm64 probe\n'
else
	rm -rf "$root/a64root"
	mkdir -p "$root/a64root/proc" "$root/a64root/dev" "$root/a64root/sys"
	cp "$arm64_probe" "$root/a64root/probe"
	printf '(machine (source "dir:./a64root") (backend emu) (arch arm64) (hostname "qa64") %s %s)\n' \
		'(tuning (vm (profile full)))' \
		'(command "/probe" "say" "from arm64" "host" "read" "/proc/sys/kernel/arch" "direct" "/probe" "exit" "5")' \
		> "$root/a64.conf"
	a64none=$(mktemp -d "$root/run-a64none.XXXXXX")
	a64run=$(mktemp -d "$root/run-a64.XXXXXX")
	name='an arm64 machine with no arm64 kernel fetched'
	out=$(cd / && XDG_RUNTIME_DIR=$a64none XDG_CACHE_HOME="$root/cache-empty" timeout 60 \
		"$hull" run -f "$root/a64.conf" 2>&1)
	got=$?
	has 125 '`hull kernel fetch --arch arm64` downloads it'
	name='kernel fetch --arch arm64'
	out=$(XDG_CACHE_HOME="$root/cache" timeout 300 "$hull" kernel fetch --arch arm64 2>&1)
	got=$?
	if [ "$got" -ne 0 ] && printf '%s\n' "$out" | grep -q 'answered\|could not\|resolve\|connect'; then
		printf 'qemu: arm64 under emu not tried: %s\n' "$out"
	else
		has 0 "^$root/cache/hull/kernel-arm64-[0-9]"
		name='an arm64 machine under emu'
		out=$(cd / && XDG_RUNTIME_DIR=$a64run XDG_CACHE_HOME="$root/cache" timeout 300 \
			"$hull" run -f "$root/a64.conf" 2>&1)
		got=$?
		has 5 '^from arm64$'
		has 5 '^host=qa64$'
		has 5 '^read=aarch64$'
		# An O_DIRECT open, a database's: arm64's O_DIRECT is amd64's
		# O_DIRECTORY, so by virtiofs, which hands the guest's flags to the
		# host as they are, it failed `Not a directory`; auto takes 9p,
		# whose flags the guest translates, and a pin is refused.
		has 5 '^direct=yes$'
		sed 's|(profile full))|(profile full)) (qemu (share virtiofs))|' "$root/a64.conf" > "$root/a64v.conf"
		name='(share virtiofs) on arm64 under emu'
		out=$(cd / && XDG_RUNTIME_DIR=$a64run XDG_CACHE_HOME="$root/cache" timeout 60 \
			"$hull" run -f "$root/a64v.conf" 2>&1)
		got=$?
		has 125 'this guest.s arch encodes them otherwise'
		# (ssh true) on an arm64 machine whose image has no sshd (section
		# 8.1 item 3): arm64's dropbear, `hull sshd fetch --arch arm64`'s,
		# where amd64's, which an arm64 guest cannot run, had been shared.
		# Its root the arm64 probe as /bin/sh, which runs `sh -c "probe
		# ..."` as dropbear runs a command, a passwd naming root, and no
		# sshd. Refused at start naming the command where the cache has
		# amd64's alone; fetched, real ssh logs in as root by a key of the
		# test's against the machine's own host key, pinned. Runtimes on a
		# tmpfs, the host key being private; each a core of its own, the
		# engine reading the cache from the core's environment.
		a64nossh=$(mktemp -d /dev/shm/hull-qa64n.XXXXXX 2>/dev/null)
		a64dbrt=$(mktemp -d /dev/shm/hull-qa64d.XXXXXX 2>/dev/null)
		if [ -z "$a64nossh" ] || [ -z "$a64dbrt" ]; then
			printf 'qemu: the arm64 fetched sshd not tried: no tmpfs under /dev/shm\n'
		else
			chmod 700 "$a64nossh" "$a64dbrt"
			rm -rf "$root/a64db" "$root/cache-a64nossh"
			mkdir -p "$root/a64db/bin" "$root/a64db/etc" "$root/a64db/run" "$root/a64db/tmp" \
				"$root/a64db/proc" "$root/a64db/dev" "$root/a64db/sys" "$root/a64db/root" \
				"$root/cache-a64nossh/hull"
			cp "$arm64_probe" "$root/a64db/bin/sh"
			printf 'root:x:0:0:root:/root:/bin/sh\n' > "$root/a64db/etc/passwd"
			chmod 755 "$root/a64db"
			# The arm64 kernel and amd64's sshd, not arm64's.
			for d in "$root"/cache/hull/kernel-arm64-* "$root"/cache/hull/dropbear-2*; do
				[ -d "$d" ] && ln -s "$d" "$root/cache-a64nossh/hull/$(basename "$d")"
			done
			printf '(machine (source "dir:./a64db") (backend emu) (arch arm64) %s %s %s)\n' \
				'(mutable overlay) (hostname "qa64db") (ssh true)' \
				'(tuning (vm (profile full)))' \
				'(command "/bin/sh" "-c" "probe say ready sleep 600")' > "$root/a64db.conf"
			name='(ssh true) on arm64 with only amd64'"'"'s sshd fetched'
			out=$(cd / && XDG_RUNTIME_DIR=$a64nossh XDG_CACHE_HOME="$root/cache-a64nossh" \
				timeout -k 2 300 "$hull" run -f "$root/a64db.conf" 2>&1)
			got=$?
			cases=$((cases + 1))
			{ [ "$got" != 0 ] && printf '%s\n' "$out" | grep -q '`hull sshd fetch --arch arm64`'; } ||
				fail "$name was not refused naming hull sshd fetch --arch arm64" "$got: $out"
			name='hull sshd fetch --arch arm64'
			out=$(XDG_CACHE_HOME="$root/cache" timeout 120 "$hull" sshd fetch --arch arm64 2>&1)
			got=$?
			has 0 'dropbear-arm64-'
			cases=$((cases + 1))
			[ -x "$(printf '%s\n' "$out" | tail -1)/usr/sbin/dropbear" ] ||
				fail "hull sshd fetch --arch arm64 put no dropbear in the cache" "$out"
			rm -f "$root/home/.ssh/a64key" "$root/home/.ssh/a64key.pub"
			ssh-keygen -q -t ed25519 -N '' -C hull-test-a64 -f "$root/home/.ssh/a64key"
			{
				printf 'Host qa64db.hull\n'
				printf '  ProxyCommand env XDG_RUNTIME_DIR=%s %s proxy-ssh %%h\n' "$a64dbrt" "$hull"
				printf '  User root\n  IdentityFile %s\n  IdentitiesOnly yes\n' "$root/home/.ssh/a64key"
				printf '  BatchMode yes\n  ConnectTimeout 20\n  LogLevel error\n'
				printf '  StrictHostKeyChecking yes\n  UserKnownHostsFile %s\n' "$root/a64db.known"
			} > "$root/a64db.ssh"
			rm -f "$root/a64db.out" "$root/a64db.known"
			(cd / && exec env XDG_RUNTIME_DIR="$a64dbrt" XDG_CACHE_HOME="$root/cache" timeout -k 2 400 \
				"$hull" run -f "$root/a64db.conf" > "$root/a64db.out" 2>&1) &
			runner=$!
			tries=0
			until grep -q '^ready$' "$root/a64db.out" 2>/dev/null || [ "$tries" -ge 240 ]; do
				tries=$((tries + 1))
				sleep 0.5
			done
			printf 'qa64db.hull %s\n' \
				"$(cut -d' ' -f1,2 "$root/data/hull/machines/qa64db/host_key.pub" 2>&1)" \
				> "$root/a64db.known"
			# dropbear starts once the emulated guest's kernel has its
			# randomness and the key is converted, slower under TCG.
			tries=0
			until timeout 20 ssh -F "$root/a64db.ssh" qa64db.hull 'probe say up' < /dev/null 2>/dev/null |
			      grep -q '^up$' || [ "$tries" -ge 60 ]; do
				tries=$((tries + 1))
				sleep 1
			done
			who=$(timeout 20 ssh -F "$root/a64db.ssh" qa64db.hull 'probe uid host' < /dev/null 2>&1)
			XDG_RUNTIME_DIR="$a64dbrt" timeout 30 "$hull" stop qa64db > /dev/null 2>&1
			wait "$runner"
			cases=$((cases + 1))
			[ "$who" = "$(printf 'uid=0\nhost=qa64db')" ] ||
				fail "ssh did not log in as root to an arm64 machine through arm64's dropbear" \
					"$who; $(cat "$root/a64db.out")"
			rm -f "$root/home/.ssh/a64key" "$root/home/.ssh/a64key.pub"
		fi
		for run in "$a64nossh" "$a64dbrt"; do
			[ -n "$run" ] || continue
			tries=0
			while [ -S "$run/hull/core.sock" ] && [ "$tries" -lt 40 ]; do
				tries=$((tries + 1))
				sleep 0.25
			done
			rm -rf "${run:?}"
		done
		rm -rf "${root:?}/a64db" "${root:?}/cache-a64nossh"
	fi
	# riscv64 the same way, 2026-11-12: qemu-system-riscv64's virt booting
	# OpenSBI and Debian's riscv64 kernel, a vmlinux and not a vmlinuz,
	# with the agent cross-built. hull builds no riscv64 kernel of its own,
	# so (kernel hull) is refused, naming the fetch.
	riscv64_probe=${BUILD_DIR:?}/test/riscv64/rootfs/probe
	if ! command -v qemu-system-riscv64 > /dev/null ||
	   [ ! -x "$(dirname "$hull")/hull-agent-riscv64" ] || [ ! -x "$riscv64_probe" ]; then
		printf 'qemu: riscv64 under emu not tried: no qemu-system-riscv64, hull-agent-riscv64 or riscv64 probe\n'
	else
		rm -rf "$root/rvroot"
		mkdir -p "$root/rvroot/proc" "$root/rvroot/dev" "$root/rvroot/sys"
		cp "$riscv64_probe" "$root/rvroot/probe"
		printf '(machine (source "dir:./rvroot") (backend emu) (arch riscv64) (hostname "qrv") %s)\n' \
			'(command "/probe" "say" "from riscv64" "host" "read" "/proc/sys/kernel/arch" "exit" "5")' \
			> "$root/rv.conf"
		printf '(machine (source "dir:./rvroot") (backend emu) (arch riscv64) %s %s)\n' \
			'(tuning (vm (kernel hull)))' '(command "/probe")' > "$root/rvhull.conf"
		rvnone=$(mktemp -d "$root/run-rvnone.XXXXXX")
		rvrun=$(mktemp -d "$root/run-rv.XXXXXX")
		name='a riscv64 machine with no riscv64 kernel fetched'
		out=$(cd / && XDG_RUNTIME_DIR=$rvnone XDG_CACHE_HOME="$root/cache-empty" timeout 60 \
			"$hull" run -f "$root/rv.conf" 2>&1)
		got=$?
		has 125 '`hull kernel fetch --arch riscv64` downloads it'
		name='(kernel hull) on riscv64'
		out=$(cd / && XDG_RUNTIME_DIR=$rvnone XDG_CACHE_HOME="$root/cache-empty" timeout 60 \
			"$hull" run -f "$root/rvhull.conf" 2>&1)
		got=$?
		has 125 'is built for amd64 and arm64'
		name='kernel fetch --arch riscv64'
		out=$(XDG_CACHE_HOME="$root/cache" timeout 300 "$hull" kernel fetch --arch riscv64 2>&1)
		got=$?
		if [ "$got" -ne 0 ] && printf '%s\n' "$out" | grep -q 'answered\|could not\|resolve\|connect'; then
			printf 'qemu: riscv64 under emu not tried: %s\n' "$out"
		else
			has 0 "^$root/cache/hull/kernel-riscv64-[0-9]"
			name='a riscv64 machine under emu'
			out=$(cd / && XDG_RUNTIME_DIR=$rvrun XDG_CACHE_HOME="$root/cache" timeout 300 \
				"$hull" run -f "$root/rv.conf" 2>&1)
			got=$?
			has 5 '^from riscv64$'
			has 5 '^host=qrv$'
			has 5 '^read=riscv64$'
			# (ssh true) with no sshd in the image: riscv64's dropbear,
			# `hull sshd fetch --arch riscv64`'s, logged into by real ssh as
			# root against the machine's own host key, as arm64's above.
			name='hull sshd fetch --arch riscv64'
			out=$(XDG_CACHE_HOME="$root/cache" timeout 120 "$hull" sshd fetch --arch riscv64 2>&1)
			got=$?
			has 0 'dropbear-riscv64-'
			rvdbrt=$(mktemp -d /dev/shm/hull-qrvd.XXXXXX 2>/dev/null)
			if [ "$got" = 0 ] && [ -n "$rvdbrt" ]; then
				chmod 700 "$rvdbrt"
				rm -rf "$root/rvdb"
				mkdir -p "$root/rvdb/bin" "$root/rvdb/etc" "$root/rvdb/run" "$root/rvdb/tmp" \
					"$root/rvdb/proc" "$root/rvdb/dev" "$root/rvdb/sys" "$root/rvdb/root"
				cp "$riscv64_probe" "$root/rvdb/bin/sh"
				printf 'root:x:0:0:root:/root:/bin/sh\n' > "$root/rvdb/etc/passwd"
				chmod 755 "$root/rvdb"
				printf '(machine (source "dir:./rvdb") (backend emu) (arch riscv64) %s %s)\n' \
					'(mutable overlay) (hostname "qrvdb") (ssh true)' \
					'(command "/bin/sh" "-c" "probe say ready sleep 600")' > "$root/rvdb.conf"
				rm -f "$root/home/.ssh/rvkey" "$root/home/.ssh/rvkey.pub"
				ssh-keygen -q -t ed25519 -N '' -C hull-test-rv -f "$root/home/.ssh/rvkey"
				{
					printf 'Host qrvdb.hull\n'
					printf '  ProxyCommand env XDG_RUNTIME_DIR=%s %s proxy-ssh %%h\n' "$rvdbrt" "$hull"
					printf '  User root\n  IdentityFile %s\n  IdentitiesOnly yes\n' "$root/home/.ssh/rvkey"
					printf '  BatchMode yes\n  ConnectTimeout 20\n  LogLevel error\n'
					printf '  StrictHostKeyChecking yes\n  UserKnownHostsFile %s\n' "$root/rvdb.known"
				} > "$root/rvdb.ssh"
				rm -f "$root/rvdb.out" "$root/rvdb.known"
				(cd / && exec env XDG_RUNTIME_DIR="$rvdbrt" XDG_CACHE_HOME="$root/cache" timeout -k 2 400 \
					"$hull" run -f "$root/rvdb.conf" > "$root/rvdb.out" 2>&1) &
				runner=$!
				tries=0
				until grep -q '^ready$' "$root/rvdb.out" 2>/dev/null || [ "$tries" -ge 240 ]; do
					tries=$((tries + 1))
					sleep 0.5
				done
				printf 'qrvdb.hull %s\n' \
					"$(cut -d' ' -f1,2 "$root/data/hull/machines/qrvdb/host_key.pub" 2>&1)" \
					> "$root/rvdb.known"
				tries=0
				until timeout 20 ssh -F "$root/rvdb.ssh" qrvdb.hull 'probe say up' < /dev/null 2>/dev/null |
				      grep -q '^up$' || [ "$tries" -ge 60 ]; do
					tries=$((tries + 1))
					sleep 1
				done
				who=$(timeout 20 ssh -F "$root/rvdb.ssh" qrvdb.hull 'probe uid host' < /dev/null 2>&1)
				XDG_RUNTIME_DIR="$rvdbrt" timeout 30 "$hull" stop qrvdb > /dev/null 2>&1
				wait "$runner"
				cases=$((cases + 1))
				[ "$who" = "$(printf 'uid=0\nhost=qrvdb')" ] ||
					fail "ssh did not log in as root to a riscv64 machine through riscv64's dropbear" \
						"$who; $(cat "$root/rvdb.out")"
				rm -f "$root/home/.ssh/rvkey" "$root/home/.ssh/rvkey.pub"
				rm -rf "${root:?}/rvdb"
			fi
			if [ -n "$rvdbrt" ]; then
				tries=0
				while [ -S "$rvdbrt/hull/core.sock" ] && [ "$tries" -lt 40 ]; do
					tries=$((tries + 1))
					sleep 0.25
				done
				rm -rf "${rvdbrt:?}"
			fi
		fi
		# Each core gone by its idle second before its directory is.
		for run in "$rvnone" "$rvrun"; do
			tries=0
			while [ -S "$run/hull/core.sock" ] && [ "$tries" -lt 40 ]; do
				tries=$((tries + 1))
				sleep 0.25
			done
			rm -rf "${run:?}"
		done
		rm -rf "${root:?}/rvroot"
	fi
	# s390x the same way, 2026-11-13, a big-endian machine: qemu-system-
	# s390x's s390-ccw-virtio booting Debian's s390x kernel, its root by
	# 9p, virtiofs speaking FUSE in the guest's byte order; and the PC's
	# UART refused. Its dropbear's loader, /lib/ld64.so.1, is too short for
	# the tree's path, so it names /run/hull/ld, a link the agent makes.
	s390x_probe=${BUILD_DIR:?}/test/s390x/rootfs/probe
	if ! command -v qemu-system-s390x > /dev/null ||
	   [ ! -x "$(dirname "$hull")/hull-agent-s390x" ] || [ ! -x "$s390x_probe" ]; then
		printf 'qemu: s390x under emu not tried: no qemu-system-s390x, hull-agent-s390x or s390x probe\n'
	else
		rm -rf "$root/szroot"
		mkdir -p "$root/szroot/proc" "$root/szroot/dev" "$root/szroot/sys"
		cp "$s390x_probe" "$root/szroot/probe"
		printf '(machine (source "dir:./szroot") (backend emu) (arch s390x) (hostname "qsz") %s)\n' \
			'(command "/probe" "say" "from s390x" "host" "read" "/proc/sys/kernel/arch" "exit" "5")' \
			> "$root/sz.conf"
		printf '(machine (source "dir:./szroot") (backend emu) (arch s390x) %s %s)\n' \
			'(tuning (qemu (transport uart)))' '(command "/probe")' > "$root/szuart.conf"
		sznone=$(mktemp -d "$root/run-sznone.XXXXXX")
		szrun=$(mktemp -d "$root/run-sz.XXXXXX")
		name='an s390x machine with no s390x kernel fetched'
		out=$(cd / && XDG_RUNTIME_DIR=$sznone XDG_CACHE_HOME="$root/cache-empty" timeout 60 \
			"$hull" run -f "$root/sz.conf" 2>&1)
		got=$?
		has 125 '`hull kernel fetch --arch s390x` downloads it'
		name='(transport uart) on s390x'
		out=$(cd / && XDG_RUNTIME_DIR=$sznone XDG_CACHE_HOME="$root/cache-empty" timeout 60 \
			"$hull" run -f "$root/szuart.conf" 2>&1)
		got=$?
		has 125 'is a PC.s ISA serial port'
		name='kernel fetch --arch s390x'
		out=$(XDG_CACHE_HOME="$root/cache" timeout 300 "$hull" kernel fetch --arch s390x 2>&1)
		got=$?
		if [ "$got" -ne 0 ] && printf '%s\n' "$out" | grep -q 'answered\|could not\|resolve\|connect'; then
			printf 'qemu: s390x under emu not tried: %s\n' "$out"
		else
			has 0 "^$root/cache/hull/kernel-s390x-[0-9]"
			name='an s390x machine under emu'
			out=$(cd / && XDG_RUNTIME_DIR=$szrun XDG_CACHE_HOME="$root/cache" timeout 300 \
				"$hull" run -f "$root/sz.conf" 2>&1)
			got=$?
			has 5 '^from s390x$'
			has 5 '^host=qsz$'
			has 5 '^read=s390x$'
			# (ssh true) with no sshd in the image: s390x's dropbear, real ssh
			# logging in as root against the machine's own host key.
			name='hull sshd fetch --arch s390x'
			out=$(XDG_CACHE_HOME="$root/cache" timeout 120 "$hull" sshd fetch --arch s390x 2>&1)
			got=$?
			has 0 'dropbear-s390x-'
			szdbrt=$(mktemp -d /dev/shm/hull-qszd.XXXXXX 2>/dev/null)
			if [ "$got" = 0 ] && [ -n "$szdbrt" ]; then
				chmod 700 "$szdbrt"
				rm -rf "$root/szdb"
				mkdir -p "$root/szdb/bin" "$root/szdb/etc" "$root/szdb/run" "$root/szdb/tmp" \
					"$root/szdb/proc" "$root/szdb/dev" "$root/szdb/sys" "$root/szdb/root"
				cp "$s390x_probe" "$root/szdb/bin/sh"
				printf 'root:x:0:0:root:/root:/bin/sh\n' > "$root/szdb/etc/passwd"
				chmod 755 "$root/szdb"
				printf '(machine (source "dir:./szdb") (backend emu) (arch s390x) %s %s)\n' \
					'(mutable overlay) (hostname "qszdb") (ssh true)' \
					'(command "/bin/sh" "-c" "probe say ready sleep 600")' > "$root/szdb.conf"
				rm -f "$root/home/.ssh/szkey" "$root/home/.ssh/szkey.pub"
				ssh-keygen -q -t ed25519 -N '' -C hull-test-sz -f "$root/home/.ssh/szkey"
				{
					printf 'Host qszdb.hull\n'
					printf '  ProxyCommand env XDG_RUNTIME_DIR=%s %s proxy-ssh %%h\n' "$szdbrt" "$hull"
					printf '  User root\n  IdentityFile %s\n  IdentitiesOnly yes\n' "$root/home/.ssh/szkey"
					printf '  BatchMode yes\n  ConnectTimeout 20\n  LogLevel error\n'
					printf '  StrictHostKeyChecking yes\n  UserKnownHostsFile %s\n' "$root/szdb.known"
				} > "$root/szdb.ssh"
				rm -f "$root/szdb.out" "$root/szdb.known"
				(cd / && exec env XDG_RUNTIME_DIR="$szdbrt" XDG_CACHE_HOME="$root/cache" timeout -k 2 400 \
					"$hull" run -f "$root/szdb.conf" > "$root/szdb.out" 2>&1) &
				runner=$!
				tries=0
				until grep -q '^ready$' "$root/szdb.out" 2>/dev/null || [ "$tries" -ge 240 ]; do
					tries=$((tries + 1))
					sleep 0.5
				done
				printf 'qszdb.hull %s\n' \
					"$(cut -d' ' -f1,2 "$root/data/hull/machines/qszdb/host_key.pub" 2>&1)" \
					> "$root/szdb.known"
				tries=0
				until timeout 20 ssh -F "$root/szdb.ssh" qszdb.hull 'probe say up' < /dev/null 2>/dev/null |
				      grep -q '^up$' || [ "$tries" -ge 60 ]; do
					tries=$((tries + 1))
					sleep 1
				done
				who=$(timeout 20 ssh -F "$root/szdb.ssh" qszdb.hull 'probe uid host' < /dev/null 2>&1)
				XDG_RUNTIME_DIR="$szdbrt" timeout 30 "$hull" stop qszdb > /dev/null 2>&1
				wait "$runner"
				cases=$((cases + 1))
				[ "$who" = "$(printf 'uid=0\nhost=qszdb')" ] ||
					fail "ssh did not log in as root to an s390x machine through s390x's dropbear" \
						"$who; $(cat "$root/szdb.out")"
				rm -f "$root/home/.ssh/szkey" "$root/home/.ssh/szkey.pub"
				rm -rf "${root:?}/szdb"
			fi
			if [ -n "$szdbrt" ]; then
				tries=0
				while [ -S "$szdbrt/hull/core.sock" ] && [ "$tries" -lt 40 ]; do
					tries=$((tries + 1))
					sleep 0.25
				done
				rm -rf "${szdbrt:?}"
			fi
		fi
		for run in "$sznone" "$szrun"; do
			tries=0
			while [ -S "$run/hull/core.sock" ] && [ "$tries" -lt 40 ]; do
				tries=$((tries + 1))
				sleep 0.25
			done
			rm -rf "${run:?}"
		done
		rm -rf "${root:?}/szroot"
	fi
	# 64-bit little-endian POWER, 2026-11-18: qemu-system-ppc64's pseries
	# booting Debian's powerpc64le kernel, the agent cross-built -- by clang
	# where Debian's cross gcc is not installed -- and qemu-system-ppc64
	# Debian's, installed or unpacked into the cache by `make qemu-ppc`.
	ppc_probe=${BUILD_DIR:?}/test/ppc64le/rootfs/probe
	ppc_qemu=$(command -v qemu-system-ppc64 2> /dev/null)
	[ -n "$ppc_qemu" ] || [ ! -x "$user_cache/hull/qemu-system-ppc/usr/bin/qemu-system-ppc64" ] ||
		ppc_qemu=cache
	if [ -z "$ppc_qemu" ] || [ ! -x "$(dirname "$hull")/hull-agent-ppc64le" ] || [ ! -x "$ppc_probe" ]; then
		printf 'qemu: ppc64le under emu not tried: no qemu-system-ppc64, hull-agent-ppc64le or ppc64le probe\n'
	else
		rm -rf "$root/p64root"
		mkdir -p "$root/p64root/proc" "$root/p64root/dev" "$root/p64root/sys"
		cp "$ppc_probe" "$root/p64root/probe"
		printf '(machine (source "dir:./p64root") (backend emu) (arch ppc64le) (hostname "qp64") %s)\n' \
			'(command "/probe" "say" "from ppc64le" "host" "read" "/proc/sys/kernel/arch" "exit" "5")' \
			> "$root/p64.conf"
		printf '(machine (source "dir:./p64root") (backend emu) (arch ppc64le) %s %s)\n' \
			'(tuning (vm (kernel hull)))' '(command "/probe")' > "$root/p64hull.conf"
		p64none=$(mktemp -d "$root/run-p64none.XXXXXX")
		p64run=$(mktemp -d "$root/run-p64.XXXXXX")
		# The runs' caches are the test's own, for the kernel fetch; a qemu
		# unpacked into the user's cache is linked into each.
		for c in "$root/cache-empty" "$root/cache"; do
			mkdir -p "$c/hull"
			[ "$ppc_qemu" != cache ] || [ -e "$c/hull/qemu-system-ppc" ] ||
				ln -s "$user_cache/hull/qemu-system-ppc" "$c/hull/qemu-system-ppc"
		done
		name='a ppc64le machine with no ppc64le kernel fetched'
		out=$(cd / && XDG_RUNTIME_DIR=$p64none XDG_CACHE_HOME="$root/cache-empty" timeout 60 \
			"$hull" run -f "$root/p64.conf" 2>&1)
		got=$?
		has 125 '`hull kernel fetch --arch ppc64le` downloads it'
		name='(kernel hull) on ppc64le'
		out=$(cd / && XDG_RUNTIME_DIR=$p64none XDG_CACHE_HOME="$root/cache-empty" timeout 60 \
			"$hull" run -f "$root/p64hull.conf" 2>&1)
		got=$?
		has 125 'is built for amd64 and arm64'
		name='kernel fetch --arch ppc64le'
		out=$(XDG_CACHE_HOME="$root/cache" timeout 300 "$hull" kernel fetch --arch ppc64le 2>&1)
		got=$?
		if [ "$got" -ne 0 ] && printf '%s\n' "$out" | grep -q 'answered\|could not\|resolve\|connect'; then
			printf 'qemu: ppc64le under emu not tried: %s\n' "$out"
		else
			has 0 "^$root/cache/hull/kernel-ppc64le-[0-9]"
			name='a ppc64le machine under emu'
			out=$(cd / && XDG_RUNTIME_DIR=$p64run XDG_CACHE_HOME="$root/cache" timeout 400 \
				"$hull" run -f "$root/p64.conf" 2>&1)
			got=$?
			has 5 '^from ppc64le$'
			has 5 '^host=qp64$'
			has 5 '^read=ppc64le$'
			# (ssh true) with no sshd in the image: ppc64le's dropbear, real ssh
			# logging in as root against the machine's own host key.
			name='hull sshd fetch --arch ppc64le'
			out=$(XDG_CACHE_HOME="$root/cache" timeout 120 "$hull" sshd fetch --arch ppc64le 2>&1)
			got=$?
			has 0 'dropbear-ppc64le-'
			p64dbrt=$(mktemp -d /dev/shm/hull-qp64d.XXXXXX 2>/dev/null)
			if [ "$got" = 0 ] && [ -n "$p64dbrt" ]; then
				chmod 700 "$p64dbrt"
				rm -rf "$root/p64db"
				mkdir -p "$root/p64db/bin" "$root/p64db/etc" "$root/p64db/run" "$root/p64db/tmp" \
					"$root/p64db/proc" "$root/p64db/dev" "$root/p64db/sys" "$root/p64db/root"
				cp "$ppc_probe" "$root/p64db/bin/sh"
				printf 'root:x:0:0:root:/root:/bin/sh\n' > "$root/p64db/etc/passwd"
				chmod 755 "$root/p64db"
				printf '(machine (source "dir:./p64db") (backend emu) (arch ppc64le) %s %s)\n' \
					'(mutable overlay) (hostname "qp64db") (ssh true)' \
					'(command "/bin/sh" "-c" "probe say ready sleep 600")' > "$root/p64db.conf"
				rm -f "$root/home/.ssh/p64key" "$root/home/.ssh/p64key.pub"
				ssh-keygen -q -t ed25519 -N '' -C hull-test-p64 -f "$root/home/.ssh/p64key"
				{
					printf 'Host qp64db.hull\n'
					printf '  ProxyCommand env XDG_RUNTIME_DIR=%s %s proxy-ssh %%h\n' "$p64dbrt" "$hull"
					printf '  User root\n  IdentityFile %s\n  IdentitiesOnly yes\n' "$root/home/.ssh/p64key"
					printf '  BatchMode yes\n  ConnectTimeout 20\n  LogLevel error\n'
					printf '  StrictHostKeyChecking yes\n  UserKnownHostsFile %s\n' "$root/p64db.known"
				} > "$root/p64db.ssh"
				rm -f "$root/p64db.out" "$root/p64db.known"
				(cd / && exec env XDG_RUNTIME_DIR="$p64dbrt" XDG_CACHE_HOME="$root/cache" timeout -k 2 400 \
					"$hull" run -f "$root/p64db.conf" > "$root/p64db.out" 2>&1) &
				runner=$!
				tries=0
				until grep -q '^ready$' "$root/p64db.out" 2>/dev/null || [ "$tries" -ge 240 ]; do
					tries=$((tries + 1))
					sleep 0.5
				done
				printf 'qp64db.hull %s\n' \
					"$(cut -d' ' -f1,2 "$root/data/hull/machines/qp64db/host_key.pub" 2>&1)" \
					> "$root/p64db.known"
				tries=0
				until timeout 20 ssh -F "$root/p64db.ssh" qp64db.hull 'probe say up' < /dev/null 2>/dev/null |
				      grep -q '^up$' || [ "$tries" -ge 60 ]; do
					tries=$((tries + 1))
					sleep 1
				done
				who=$(timeout 20 ssh -F "$root/p64db.ssh" qp64db.hull 'probe uid host' < /dev/null 2>&1)
				XDG_RUNTIME_DIR="$p64dbrt" timeout 30 "$hull" stop qp64db > /dev/null 2>&1
				wait "$runner"
				cases=$((cases + 1))
				[ "$who" = "$(printf 'uid=0\nhost=qp64db')" ] ||
					fail "ssh did not log in as root to a ppc64le machine through ppc64le's dropbear" \
						"$who; $(cat "$root/p64db.out")"
				rm -f "$root/home/.ssh/p64key" "$root/home/.ssh/p64key.pub"
				rm -rf "${root:?}/p64db"
			fi
			if [ -n "$p64dbrt" ]; then
				tries=0
				while [ -S "$p64dbrt/hull/core.sock" ] && [ "$tries" -lt 40 ]; do
					tries=$((tries + 1))
					sleep 0.25
				done
				rm -rf "${p64dbrt:?}"
			fi
		fi
		for run in "$p64none" "$p64run"; do
			tries=0
			while [ -S "$run/hull/core.sock" ] && [ "$tries" -lt 40 ]; do
				tries=$((tries + 1))
				sleep 0.25
			done
			rm -rf "${run:?}"
		done
		rm -rf "${root:?}/p64root"
	fi

	# 32-bit arm, armhf, the same way, 2026-11-13: qemu-system-arm's virt
	# below 4 GiB booting Debian's armmp kernel, the agent cross-built.
	# hull builds no arm kernel of its own, so (kernel hull) is refused,
	# naming the fetch. Its dropbear, armhf's, is fetched as the others'.
	arm_probe=${BUILD_DIR:?}/test/arm/rootfs/probe
	if ! command -v qemu-system-arm > /dev/null ||
	   [ ! -x "$(dirname "$hull")/hull-agent-arm" ] || [ ! -x "$arm_probe" ]; then
		printf 'qemu: arm under emu not tried: no qemu-system-arm, hull-agent-arm or arm probe\n'
	else
		rm -rf "$root/a32root"
		mkdir -p "$root/a32root/proc" "$root/a32root/dev" "$root/a32root/sys"
		cp "$arm_probe" "$root/a32root/probe"
		printf '(machine (source "dir:./a32root") (backend emu) (arch arm) (hostname "qa32") %s)\n' \
			'(command "/probe" "say" "from arm" "host" "read" "/proc/sys/kernel/arch" "exit" "5")' \
			> "$root/a32.conf"
		printf '(machine (source "dir:./a32root") (backend emu) (arch arm) %s %s)\n' \
			'(tuning (vm (kernel hull)))' '(command "/probe")' > "$root/a32hull.conf"
		a32none=$(mktemp -d "$root/run-a32none.XXXXXX")
		a32run=$(mktemp -d "$root/run-a32.XXXXXX")
		name='an arm machine with no arm kernel fetched'
		out=$(cd / && XDG_RUNTIME_DIR=$a32none XDG_CACHE_HOME="$root/cache-empty" timeout 60 \
			"$hull" run -f "$root/a32.conf" 2>&1)
		got=$?
		has 125 '`hull kernel fetch --arch arm` downloads it'
		name='(kernel hull) on arm'
		out=$(cd / && XDG_RUNTIME_DIR=$a32none XDG_CACHE_HOME="$root/cache-empty" timeout 60 \
			"$hull" run -f "$root/a32hull.conf" 2>&1)
		got=$?
		has 125 'is built for amd64 and arm64'
		name='kernel fetch --arch arm'
		out=$(XDG_CACHE_HOME="$root/cache" timeout 300 "$hull" kernel fetch --arch arm 2>&1)
		got=$?
		if [ "$got" -ne 0 ] && printf '%s\n' "$out" | grep -q 'answered\|could not\|resolve\|connect'; then
			printf 'qemu: arm under emu not tried: %s\n' "$out"
		else
			has 0 "^$root/cache/hull/kernel-arm-[0-9]"
			name='an arm machine under emu'
			out=$(cd / && XDG_RUNTIME_DIR=$a32run XDG_CACHE_HOME="$root/cache" timeout 300 \
				"$hull" run -f "$root/a32.conf" 2>&1)
			got=$?
			has 5 '^from arm$'
			has 5 '^host=qa32$'
			has 5 '^read=armv7l$'
			# (ssh true) with no sshd in the image: arm's dropbear, real ssh
			# logging in as root against the machine's own host key.
			name='hull sshd fetch --arch arm'
			out=$(XDG_CACHE_HOME="$root/cache" timeout 120 "$hull" sshd fetch --arch arm 2>&1)
			got=$?
			has 0 'dropbear-arm-'
			a32dbrt=$(mktemp -d /dev/shm/hull-qa32d.XXXXXX 2>/dev/null)
			if [ "$got" = 0 ] && [ -n "$a32dbrt" ]; then
				chmod 700 "$a32dbrt"
				rm -rf "$root/a32db"
				mkdir -p "$root/a32db/bin" "$root/a32db/etc" "$root/a32db/run" "$root/a32db/tmp" \
					"$root/a32db/proc" "$root/a32db/dev" "$root/a32db/sys" "$root/a32db/root"
				cp "$arm_probe" "$root/a32db/bin/sh"
				printf 'root:x:0:0:root:/root:/bin/sh\n' > "$root/a32db/etc/passwd"
				chmod 755 "$root/a32db"
				printf '(machine (source "dir:./a32db") (backend emu) (arch arm) %s %s)\n' \
					'(mutable overlay) (hostname "qa32db") (ssh true)' \
					'(command "/bin/sh" "-c" "probe say ready sleep 600")' > "$root/a32db.conf"
				rm -f "$root/home/.ssh/a32key" "$root/home/.ssh/a32key.pub"
				ssh-keygen -q -t ed25519 -N '' -C hull-test-a32 -f "$root/home/.ssh/a32key"
				{
					printf 'Host qa32db.hull\n'
					printf '  ProxyCommand env XDG_RUNTIME_DIR=%s %s proxy-ssh %%h\n' "$a32dbrt" "$hull"
					printf '  User root\n  IdentityFile %s\n  IdentitiesOnly yes\n' "$root/home/.ssh/a32key"
					printf '  BatchMode yes\n  ConnectTimeout 20\n  LogLevel error\n'
					printf '  StrictHostKeyChecking yes\n  UserKnownHostsFile %s\n' "$root/a32db.known"
				} > "$root/a32db.ssh"
				rm -f "$root/a32db.out" "$root/a32db.known"
				(cd / && exec env XDG_RUNTIME_DIR="$a32dbrt" XDG_CACHE_HOME="$root/cache" timeout -k 2 400 \
					"$hull" run -f "$root/a32db.conf" > "$root/a32db.out" 2>&1) &
				runner=$!
				tries=0
				until grep -q '^ready$' "$root/a32db.out" 2>/dev/null || [ "$tries" -ge 240 ]; do
					tries=$((tries + 1))
					sleep 0.5
				done
				printf 'qa32db.hull %s\n' \
					"$(cut -d' ' -f1,2 "$root/data/hull/machines/qa32db/host_key.pub" 2>&1)" \
					> "$root/a32db.known"
				tries=0
				until timeout 20 ssh -F "$root/a32db.ssh" qa32db.hull 'probe say up' < /dev/null 2>/dev/null |
				      grep -q '^up$' || [ "$tries" -ge 60 ]; do
					tries=$((tries + 1))
					sleep 1
				done
				who=$(timeout 20 ssh -F "$root/a32db.ssh" qa32db.hull 'probe uid host' < /dev/null 2>&1)
				XDG_RUNTIME_DIR="$a32dbrt" timeout 30 "$hull" stop qa32db > /dev/null 2>&1
				wait "$runner"
				cases=$((cases + 1))
				[ "$who" = "$(printf 'uid=0\nhost=qa32db')" ] ||
					fail "ssh did not log in as root to an arm machine through arm's dropbear" \
						"$who; $(cat "$root/a32db.out")"
				rm -f "$root/home/.ssh/a32key" "$root/home/.ssh/a32key.pub"
				rm -rf "${root:?}/a32db"
			fi
			if [ -n "$a32dbrt" ]; then
				tries=0
				while [ -S "$a32dbrt/hull/core.sock" ] && [ "$tries" -lt 40 ]; do
					tries=$((tries + 1))
					sleep 0.25
				done
				rm -rf "${a32dbrt:?}"
			fi
		fi
		for run in "$a32none" "$a32run"; do
			tries=0
			while [ -S "$run/hull/core.sock" ] && [ "$tries" -lt 40 ]; do
				tries=$((tries + 1))
				sleep 0.25
			done
			rm -rf "${run:?}"
		done
		rm -rf "${root:?}/a32root"
	fi
	# A screen on a vm, 2026-11-13: (display vnc) a virtio GPU, keyboard
	# and tablet, the guest's own drivers -- its DRM output read from the
	# guest as connected -- and VNC answering at the machine's address;
	# (display window) qemu's SDL window on a private Xvfb, and refused
	# where the run gives no X display.
	printf '(machine (source "dir:./rootfs") (backend vm) (hostname "qvd") (display vnc) %s)\n' \
		'(command "/probe" "read" "/sys/class/drm/card0-Virtual-1/status" "say" "shown" "sleep" "6")' \
		> "$root/vdisp.conf"
	rm -f "$root/vdisp.out"
	(cd / && exec timeout -k 2 120 "$hull" run -f "$root/vdisp.conf" > "$root/vdisp.out" 2>&1) &
	runner=$!
	tries=0
	until grep -q '^shown$' "$root/vdisp.out" 2> /dev/null || [ "$tries" -ge 200 ]; do
		tries=$((tries + 1))
		sleep 0.25
	done
	vdat=$("$hull" ps | awk '$1 == "qvd" {print $2}')
	banner=$(timeout 10 python3 -c '
import socket, sys
s = socket.create_connection((sys.argv[1], 5900), 5)
print(s.recv(12).decode(errors="replace").strip())' "${vdat:-127.0.0.1}" 2>&1)
	wait "$runner"
	cases=$((cases + 1))
	grep -q '^read=connected$' "$root/vdisp.out" ||
		fail "a vm with (display vnc) had no virtio GPU output of its own" "$(cat "$root/vdisp.out")"
	cases=$((cases + 1))
	[ "$banner" = "RFB 003.008" ] ||
		fail "a vm with (display vnc) answered no VNC at its address" "$banner"
	printf '(machine (source "dir:./rootfs") (backend vm) (display window) (command "/probe"))\n' \
		> "$root/vwin.conf"
	name='(display window) with no X display'
	out=$(cd / && env -u DISPLAY timeout 60 "$hull" run -f "$root/vwin.conf" 2>&1)
	got=$?
	has 125 'needs an X display'
	winx=""
	for n in $(seq 140 199); do
		[ -e "/tmp/.X$n-lock" ] || [ -e "/tmp/.X11-unix/X$n" ] || { winx=$n; break; }
	done
	if command -v Xvfb > /dev/null 2>&1 && command -v xwininfo > /dev/null 2>&1 &&
	   [ -n "$winx" ]; then
		timeout 120 Xvfb ":$winx" -ac -nolisten tcp > /dev/null 2>&1 &
		xvfb=$!
		sleep 2
		printf '(machine (source "dir:./rootfs") (backend vm) (hostname "qvw") (display window) %s)\n' \
			'(command "/probe" "say" "up" "sleep" "8")' > "$root/vwin.conf"
		(cd / && DISPLAY=":$winx" exec timeout -k 2 120 "$hull" run -f "$root/vwin.conf" \
			> /dev/null 2>&1) &
		winrun=$!
		tries=0
		until xwininfo -display ":$winx" -root -tree 2>/dev/null | grep -qi 'qemu' ||
		      [ "$tries" -ge 120 ]; do
			tries=$((tries + 1))
			sleep 0.25
		done
		cases=$((cases + 1))
		xwininfo -display ":$winx" -root -tree 2>/dev/null | grep -qi 'qemu' ||
			fail "(display window) gave a vm no window on the run's display" \
				"$(xwininfo -display ":$winx" -root -tree 2>&1 | head -20)"
		wait "$winrun" 2>/dev/null
		kill "$xvfb" 2>/dev/null
		wait "$xvfb" 2>/dev/null
	else
		printf 'qemu: a vm'"'"'s (display window) not measured: no Xvfb or xwininfo, or no free display\n'
	fi
	# Only emu runs another arch: on vm, refused at plan.
	printf '(machine (source "dir:./a64root") (backend vm) (arch arm64) (command "/probe"))\n' \
		> "$root/a64vm.conf"
	name='(arch arm64) on vm'
	out=$(timeout 30 "$hull" plan -f "$root/a64vm.conf" 2>&1)
	got=$?
	has 1 'only the emu and pc classes run an arch other than the host'
	# hull's own kernel on arm64 (Appendix F): vmlinuz-hull-arm64 beside
	# hull, `make kernel`'s where the cross compiler is, with modules of
	# its own; refused naming the target where it is not built, where it
	# had booted the x86 kernel and waited out the agent.
	printf '(machine (source "dir:./a64root") (backend emu) (arch arm64) %s %s)\n' \
		'(tuning (vm (kernel hull)))' \
		'(command "/probe" "say" "own arm64" "read" "/proc/version" "exit" "5")' > "$root/a64hull.conf"
	a64khnone=$(mktemp -d "$root/run-a64khnone.XXXXXX")
	rm -rf "$root/a64nokernel"
	mkdir -p "$root/a64nokernel"
	cp "$hull" "$(dirname "$hull")/hull-agent" "$(dirname "$hull")/hull-agent-arm64" "$root/a64nokernel/"
	name='(kernel hull) on arm64 with no vmlinuz-hull-arm64 beside hull'
	out=$(cd / && XDG_RUNTIME_DIR=$a64khnone timeout 60 "$root/a64nokernel/hull" run -f "$root/a64hull.conf" 2>&1)
	got=$?
	has 125 'boots vmlinuz-hull-arm64 beside hull'
	if [ -r "$(dirname "$hull")/vmlinuz-hull-arm64" ]; then
		name='an arm64 machine on hull'"'"'s own kernel'
		out=$(cd / && XDG_RUNTIME_DIR=$a64run timeout 300 "$hull" run -f "$root/a64hull.conf" 2>&1)
		got=$?
		has 5 '^own arm64$'
		has 5 '^read=Linux version '
		refute_out '^read=Linux version .*deb'
		a64modules=$(dirname "$hull")/modules-hull-arm64/lib/modules
		a64hwsim=$(grep -h '/mac80211_hwsim\.ko:' "$a64modules"/*/modules.dep 2>/dev/null)
		if [ -n "$a64hwsim" ]; then
			loads=
			for module in $(printf '%s\n' "${a64hwsim#*:}" | tr ' ' '\n' | sed '/^$/d' | tac) \
			              "${a64hwsim%%:*}"; do
				loads="$loads \"load\" \"$module\""
			done
			printf '(machine (source "dir:./a64root") (backend emu) (arch arm64) (mutable overlay) %s %s)\n' \
				'(tuning (vm (kernel hull)))' \
				"(command \"/probe\" $loads \"list\" \"/sys/class/ieee80211\" \"exit\" \"4\")" \
				> "$root/a64modules.conf"
			name='hull'"'"'s own arm64 kernel loads its own modules'
			out=$(cd / && XDG_RUNTIME_DIR=$a64run timeout 300 "$hull" run -f "$root/a64modules.conf" 2>&1)
			got=$?
			has 4 '^load=ok$'
			has 4 '^list= phy0 phy1$'
			refute_out '^load=[^o]'
		else
			printf 'qemu: hull'"'"'s own arm64 modules not tried: `make kernel` built none\n'
		fi
		# A NOR flash on arm64's virt, as on q35 (section 3.15): the
		# guest's mtd0 flash0, phram over the shared image.
		truncate -s 0 "$root/a64nor.img"
		truncate -s 8M "$root/a64nor.img"
		printf '(machine (source "dir:./a64root") (backend emu) (arch arm64) (mutable overlay) %s %s %s)\n' \
			'(media (medium (type nor) (source "image:./a64nor.img")))' \
			'(command "/probe" "read" "/sys/class/mtd/mtd0/name" "read" "/sys/class/mtd/mtd0/size"' \
			'"tell" "/dev/mtd0" "arm64-flash" "exit" "6")' > "$root/a64nor.conf"
		name='a NOR flash on an arm64 machine'
		out=$(cd / && XDG_RUNTIME_DIR=$a64run timeout 300 "$hull" run -f "$root/a64nor.conf" 2>&1)
		got=$?
		has 6 '^read=flash0$'
		has 6 '^read=8388608$'
		cases=$((cases + 1))
		head -c 16 "$root/a64nor.img" | grep -aq '^arm64-flash$' ||
			fail "the arm64 flash: the line told it is not in the image" "$(od -c -N 16 "$root/a64nor.img")"
	else
		printf 'qemu: hull'"'"'s own arm64 kernel not tried: `make kernel` has not built it\n'
	fi
	for run in "$a64none" "$a64run" "$a64khnone"; do
		tries=0
		while [ -S "$run/hull/core.sock" ] && [ "$tries" -lt 40 ]; do
			tries=$((tries + 1))
			sleep 0.25
		done
	done
	rm -rf "${a64none:?}" "${a64run:?}" "${a64khnone:?}"
fi

# hull export --bootable (section 3.13): a tree as a disk image that boots
# by itself under UEFI, here qemu with OVMF and no hull: Limine, the host's
# kernel, the agent as the initramfs's init, which mounts the tree's
# partition and hands it to the tree's own init, the probe as `booted`,
# which says what it booted into and powers off. Limine is fetched once
# into a cache of the suite's, kept between runs; offline, or without
# OVMF, the case says so and is not counted.
ovmf=
for f in /usr/share/ovmf/OVMF.fd /usr/share/qemu/OVMF.fd; do
	[ -r "$f" ] && ovmf=$f && break
done
mkdir -p "$root/bootroot/sbin" "$root/bootroot/etc" "$root/bootroot/dev" "$root/bootroot/proc" \
	"$root/bootroot/sys" "$root/bootroot/run"
cp "$probe" "$root/bootroot/probe"
cp "$probe" "$root/bootroot/sbin/booted"
printf 'owned\n' > "$root/bootroot/etc/owned"
export XDG_CACHE_HOME="$root/cache"
name=export
out=$(cd "$root" && timeout 120 "$hull" export --bootable ./bootroot boot.img --init /sbin/booted 2>&1)
got=$?
if [ -z "$ovmf" ]; then
	printf 'qemu: a bootable export not booted: no OVMF firmware\n'
elif [ "$got" -ne 0 ] && printf '%s\n' "$out" | grep -q "Limine's loader"; then
	printf 'qemu: a bootable export not made: %s\n' "$out"
else
	has 0 'boot\.img$'
	# One tree, one image: the second export is the first's bytes,
	# compared before the first is booted, which writes to it -- with
	# the built Limine's files touched between, so a source's mtime
	# reaching the ESP shows, as `make limine`'s did.
	[ -d "$(dirname "$hull")/limine" ] && touch "$(dirname "$hull")/limine/"*
	name='export, again'
	out=$(cd "$root" && timeout 120 "$hull" export --bootable ./bootroot boot2.img \
		--init /sbin/booted 2>&1)
	got=$?
	has 0 'boot2\.img$'
	cases=$((cases + 1))
	cmp -s "$root/boot.img" "$root/boot2.img" ||
		fail "two exports of one tree differ" "$(cmp "$root/boot.img" "$root/boot2.img" 2>&1)"
	# From a spec: the machine's own source and init, a dir: relative to
	# the file, the same tree and init, so the same bytes; and a member
	# of (machines ...) by its name.
	printf '(machine (source "dir:./bootroot") (init "/sbin/booted"))\n' > "$root/bootspec.conf"
	printf '(machines (other (source "dir:./rootfs")) %s)\n' \
		'(bootme (source "dir:./bootroot") (init "/sbin/booted"))' > "$root/bootset.conf"
	for spec in "bootspec.conf" "bootset.conf bootme"; do
		name="export -f $spec"
		# shellcheck disable=SC2086
		out=$(cd / && timeout 120 "$hull" export --bootable -f "$root/"$spec "$root/boot2.img" 2>&1)
		got=$?
		has 0 'boot2\.img$'
		cases=$((cases + 1))
		cmp -s "$root/boot.img" "$root/boot2.img" ||
			fail "$name: not the image of its tree and init" "$(cmp "$root/boot.img" "$root/boot2.img" 2>&1)"
	done
	name='export -f, no name for a set'
	out=$(cd / && timeout 30 "$hull" export --bootable -f "$root/bootset.conf" "$root/boot2.img" 2>&1)
	got=$?
	has 125 'no such machine'
	# Booted, with nothing of hull's: what the tree's init saw, its root
	# the tree's partition, writable, root's files root's.
	rm -f "$root/boot.serial"
	timeout 90 qemu-system-x86_64 -machine q35 -m 512 -enable-kvm -bios "$ovmf" \
		-drive "file=$root/boot.img,format=raw,if=virtio" -display none -net none \
		-serial "file:$root/boot.serial" -no-reboot >/dev/null 2>&1
	got=$?
	out=$(tr -d '\r' < "$root/boot.serial" 2>&1 | grep -a -E 'booted|hull agent|Kernel panic')
	name='export, booted'
	has 0 '^booted pid=1 root=ext4 writable=yes owned=0:0 probe=0:0$'
	# The same image under a BIOS, qemu's SeaBIOS, where `make limine`
	# has built Limine 12 beside hull: its MBR code and its second stage
	# in the BIOS boot partition. The fetched 11.x boots UEFI alone, so
	# without the build the case says so and is not counted.
	if [ -x "$(dirname "$hull")/limine/limine" ]; then
		rm -f "$root/boot.serial"
		timeout 90 qemu-system-x86_64 -machine q35 -m 512 -enable-kvm \
			-drive "file=$root/boot.img,format=raw,if=virtio" -display none -net none \
			-serial "file:$root/boot.serial" -no-reboot >/dev/null 2>&1
		got=$?
		out=$(tr -d '\r' < "$root/boot.serial" 2>&1 | grep -a -E 'booted|hull agent|Kernel panic')
		name='export, booted by a BIOS'
		has 0 '^booted pid=1 root=ext4 writable=yes owned=0:0 probe=0:0$'
	else
		printf 'qemu: a bootable export not booted by a BIOS: no make limine\n'
	fi
	# On a SATA disk, as VirtualBox and most PCs give one, not virtio:
	# the initramfs carries the AHCI and SCSI disk drivers for it.
	# Without them the agent finds no partition, measured under
	# VirtualBox before they were added. q35's own AHCI controller, and
	# an image no OVMF has booted: OVMF with no variable store writes
	# NvVars to the ESP, naming the disk it booted, and a later boot from
	# another controller follows it to its shell, measured.
	(cd "$root" && timeout 120 "$hull" export --bootable ./bootroot boot3.img \
		--init /sbin/booted > /dev/null 2>&1)
	rm -f "$root/boot.serial"
	timeout 90 qemu-system-x86_64 -machine q35 -m 512 -enable-kvm -bios "$ovmf" \
		-drive "file=$root/boot3.img,format=raw,if=none,id=sata" \
		-device ide-hd,drive=sata,bus=ide.0 -display none -net none \
		-serial "file:$root/boot.serial" -no-reboot >/dev/null 2>&1
	got=$?
	rm -f "$root/boot3.img"
	out=$(tr -d '\r' < "$root/boot.serial" 2>&1 | grep -a -E 'booted|hull agent|Kernel panic')
	name='export, booted from a SATA disk'
	has 0 '^booted pid=1 root=ext4 writable=yes owned=0:0 probe=0:0$'
	# The hosted form (--host ttyS0), the virtualbox engine's disk: no
	# /hull/boot, so its agent waits for a host on the first UART, and says
	# it is ready there once the line is raw -- after the firmware's own
	# writes to the same port, which the engine reads past.
	name='export, hosted, its agent ready on the UART'
	out=$(cd "$root" && timeout 120 "$hull" export --bootable ./bootroot boot3.img --host ttyS0 2>&1)
	got=$?
	has 0 'boot3\.img$'
	rm -f "$root/hosted.sock"
	timeout 60 qemu-system-x86_64 -machine q35 -m 512 -enable-kvm -bios "$ovmf" \
		-drive "file=$root/boot3.img,format=raw,if=none,id=sata" \
		-device ide-hd,drive=sata,bus=ide.0 -display none -net none \
		-chardev "socket,id=agent,path=$root/hosted.sock,server=on,wait=off" \
		-serial chardev:agent -no-reboot >/dev/null 2>&1 &
	hosted=$!
	out=$(timeout 45 python3 -I -c '
import socket, sys, time
deadline = time.time() + 10
while True:
	try:
		s = socket.socket(socket.AF_UNIX)
		s.connect(sys.argv[1])
		break
	except OSError:
		if time.time() > deadline:
			raise
		time.sleep(0.2)
s.settimeout(40)
got = b""
while b"hull-agent ready\n" not in got:
	piece = s.recv(256)
	if not piece:
		break
	got += piece
print("ready" if b"hull-agent ready\n" in got else "not ready: " + repr(got[-200:]))
' "$root/hosted.sock" 2>&1)
	got=$?
	kill "$hosted" 2>/dev/null
	wait "$hosted" 2>/dev/null
	has 0 '^ready$'
	rm -f "$root/boot3.img" "$root/hosted.sock"
	# A stored tree's explicit owners, as its manifest has them: the
	# view edited to give etc/owned to 101:102 and compiled back.
	timeout 30 "$hull" commit "$root/bootroot" boot/tree:1 >/dev/null 2>&1
	timeout 30 "$hull" manifest show boot/tree:1 2>/dev/null |
		sed 's|(owner root) (path "etc/owned")|(owner (gid 102) (uid 101)) (path "etc/owned")|' \
		> "$root/bootowned.view"
	timeout 30 "$hull" manifest compile boot/tree:2 < "$root/bootowned.view" >/dev/null 2>&1
	name='export, owners'
	out=$(cd "$root" && timeout 120 "$hull" export --bootable boot/tree:2 boot2.img \
		--init /sbin/booted 2>&1)
	got=$?
	has 0 'boot2\.img$'
	rm -f "$root/boot.serial"
	timeout 90 qemu-system-x86_64 -machine q35 -m 512 -enable-kvm -bios "$ovmf" \
		-drive "file=$root/boot2.img,format=raw,if=virtio" -display none -net none \
		-serial "file:$root/boot.serial" -no-reboot >/dev/null 2>&1
	got=$?
	out=$(tr -d '\r' < "$root/boot.serial" 2>&1 | grep -a -E 'booted|hull agent|Kernel panic')
	has 0 '^booted pid=1 root=ext4 writable=yes owned=101:102 probe=0:0$'
	# Where the host's kernel cannot be read, as on Ubuntu, the export
	# takes the kernel `hull kernel fetch` put in the cache, as a vm does,
	# and boots; with none fetched either, it is refused naming the
	# command. HULL_BOOT_DIR stands for the unreadable /boot.
	name='export, the fetched kernel'
	out=$(cd "$root" && HULL_BOOT_DIR=/nonexistent timeout 120 "$hull" export --bootable ./bootroot \
		boot2.img --init /sbin/booted 2>&1)
	got=$?
	if [ -r "$root/cache/hull/kernel-$(sed -n 's/^#define HULL_KERNEL_VERSION "\(.*\)"$/\1/p' engine/kernel.h)/boot/vmlinuz-$krelease" ]; then
		has 0 'boot2\.img$'
		rm -f "$root/boot.serial"
		timeout 90 qemu-system-x86_64 -machine q35 -m 512 -enable-kvm -bios "$ovmf" \
			-drive "file=$root/boot2.img,format=raw,if=virtio" -display none -net none \
			-serial "file:$root/boot.serial" -no-reboot >/dev/null 2>&1
		got=$?
		out=$(tr -d '\r' < "$root/boot.serial" 2>&1 | grep -a -E 'booted|hull agent|Kernel panic|Linux version')
		has 0 '^booted pid=1 root=ext4 writable=yes'
		has 0 'Linux version .*deb13'
	else
		printf 'qemu: an export on the fetched kernel not tried: none fetched\n'
	fi
	name='export, no kernel to read and none fetched'
	out=$(cd "$root" && HULL_BOOT_DIR=/nonexistent XDG_CACHE_HOME="$root/cache-empty" timeout 60 \
		"$hull" export --bootable ./bootroot boot2.img --init /sbin/booted 2>&1)
	got=$?
	has 1 'no kernel has been fetched: `hull kernel fetch`'
	# An init the tree does not have: refused at its exec in the guest,
	# said, and the machine off rather than the kernel panicking.
	name='export, no init'
	out=$(cd "$root" && timeout 120 "$hull" export --bootable ./bootroot boot2.img \
		--init /sbin/nothing 2>&1)
	got=$?
	has 0 'boot2\.img$'
	rm -f "$root/boot.serial"
	timeout 90 qemu-system-x86_64 -machine q35 -m 512 -enable-kvm -bios "$ovmf" \
		-drive "file=$root/boot2.img,format=raw,if=virtio" -display none -net none \
		-serial "file:$root/boot.serial" -no-reboot >/dev/null 2>&1
	got=$?
	out=$(tr -d '\r' < "$root/boot.serial" 2>&1 | grep -a -E 'booted|hull agent|Kernel panic')
	has 0 'hull agent: boot: the tree has no init it can run'
	name='export, relative init'
	out=$(cd "$root" && timeout 30 "$hull" export --bootable ./bootroot boot2.img \
		--init sbin/booted 2>&1)
	got=$?
	has 1 'not an absolute path'
fi
rm -f "$root/boot.img" "$root/boot2.img" "$root/boot.serial"

# A pool's budget, of what plans declare (section 4.12), on vms, whose memory
# is a hard allocation: past it a run is told 75 or waits, by memory or by
# cpus; one that fits goes past; a lease's machine is held to it as it runs.
pools_dir=${XDG_CONFIG_HOME:-$HOME/.config}/hull
mkdir -p "$pools_dir"
printf '(pools (tb (capacity 4) (memory "1G") (cpus 3)))\n' > "$pools_dir/pools.conf"
conf vbig '(backend vm) (pool "tb") (hostname "vbig") (memory "768M") (cpus 1)' \
	'(command "/probe" "say" "ready" "sleep" "20")'
conf vover '(backend vm) (pool "tb") (hostname "vover") (memory "512M") (cpus 1) (command "/probe" "say" "ran")'
conf vcpus '(backend vm) (pool "tb") (hostname "vcpus") (memory "64M") (cpus 3) (command "/probe" "say" "ran")'
conf vfits '(backend vm) (pool "tb") (hostname "vfits") (memory "128M") (cpus 1) (command "/probe" "say" "ran")'
rm -f "$root/vbig.out"
(cd / && exec timeout -k 2 80 "$hull" run -f "$root/vbig.conf" > "$root/vbig.out" 2>&1) &
vbig=$!
tries=0
until grep -q '^ready$' "$root/vbig.out" 2>/dev/null || [ "$tries" -ge 120 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
name='a budget spent, by memory'
out=$(cd / && timeout 30 "$hull" run --no-wait -f "$root/vover.conf" 2>&1)
got=$?
has 75 'no slot of pool tb: 768M of its 1024M of memory declared, and this asks 512M'
name='a budget spent, by cpus'
out=$(cd / && timeout 30 "$hull" run --no-wait -f "$root/vcpus.conf" 2>&1)
got=$?
has 75 'no slot of pool tb: 1 of its 3 cpus declared, and this asks 3'
name='what fits the budget goes past'
out=$(cd / && timeout 60 "$hull" run --no-wait -f "$root/vfits.conf" 2>&1)
got=$?
has 0 '^ran$'
name='a budget spent, under a lease'
held=$(timeout 20 "$hull" reserve tb)
out=$(cd / && timeout 30 "$hull" run --lease "$held" -f "$root/vover.conf" 2>&1)
got=$?
has 75 'no slot of pool tb: 768M of its 1024M'
timeout 20 "$hull" release "$held"
name='a run waits for the budget'
boot vover 90
has 0 '^ran$'
cases=$((cases + 1))
printf '%s\n' "$out" | grep -q 'waiting for a slot of pool tb: 768M of its 1024M' ||
	fail 'a run past the budget did not say it waits' "$out"
wait "$vbig" 2>/dev/null
rm -f "$pools_dir/pools.conf"

# Its sound logged, (audio (log ...) (record ...)): a virtio sound card
# played to nothing, its output captured by qemu, the guest playing one
# second of 440 Hz with sox and aplay, the host's, its root being the
# guest's. On hull's kernel it is a microvm, whose virtio-mmio is then made
# modern: virtio_snd binds a virtio 1 device alone.
if command -v sox > /dev/null && command -v aplay > /dev/null; then
	printf '(machine (source "dir:/") (backend vm) (mutable overlay) (network none) (memory "512M") (audio (log "tone.log") (record "sounds")) (command "/bin/sh" "-c" "sox -q -n -r 48000 -c 2 -b 16 -t wav - synth 1 sine 440 2> /dev/null | aplay -q -D plughw:0,0 -; echo played $?"))\n' \
		> "$dir/tone.conf"
	out=$(timeout 120 "$hull" run -f "$dir/tone.conf" 2>&1)
	cases=$((cases + 1))
	{ printf '%s\n' "$out" | grep -q '^played 0$' &&
	  grep -Eq 'card: a tone of 4(3[5-9]|4[0-5]) Hz' "$dir/tone.log" &&
	  grep -q 'card: silence$' "$dir/tone.log" &&
	  printf '%s\n' "$out" | grep -Eq '^hull: audio: [0-9.]+ card: begins$' &&
	  ls "$dir/sounds" | grep -q '^card-001-'; } ||
		fail "a vm's sound, logged as a tone of about 440 Hz, said and kept" "$(cat "$dir/tone.log" 2>&1) $out"
	rm -rf "${dir:?}/sounds"
	rm -f "$dir/tone.conf" "$dir/tone.log"
else
	echo 'qemu: no sox or aplay here, a vm'"'"'s sound not tried'
fi

# Nothing left: no qemu of this suite's, no passt, no machine directory.
cases=$((cases + 1))
sleep 2
left=$(pgrep -f "^qemu-system-x86_64 .*$XDG_RUNTIME_DIR/hull/qemu-")
left=$left$(passts_new "$others_at_start")
dirs=$(ls -d "$XDG_RUNTIME_DIR"/hull/qemu-* 2>/dev/null)
[ -z "$left" ] && [ -z "$dirs" ] || fail "a vm or its directory was left" "$left $dirs"

printf 'qemu: %u cases, %u failed\n' "$cases" "$failures"
[ "$failures" -eq 0 ]
