#!/bin/sh
# rootvm_test.sh -- root mode's native grants (project.md section 7), with
# hull-root really setuid root: inside a vm of hull's own, whose guest
# kernel's root is the only root this needs, so nothing on the host is
# given root. Not part of `make check`, which needs no KVM: `make
# check-root` runs it.
#
# Its arguments are build/hull, build/hull-root and the static probe. A
# rootfs is made in $BUILD_DIR/test/rootvm from the host's own binaries --
# hull, hull-root, a shell and the few tools the guest's script uses -- and
# the libraries ldd names for each; the vm boots it with no_new_privs off,
# so that a setuid bit means what it says. In the guest, as its root, the
# script installs hull-root setuid on a tmpfs, makes /etc/hull and
# /var/log/hull root's alone, and then as the user `tester` asks for a
# chroot machine on hull0 by root mode, and calls hull-root directly with
# what it must refuse; then a vm nested in it on hull0, by the host's own
# qemu, its firmware and kernel shared read-only. Every line the guest
# prints is checked here.
#
# The vm runs under `timeout`; the guest's script has no loop but the one
# over /proc, which ends with the list. It leaves vm.conf, named in FILES,
# in $BUILD_DIR/test/rootvm, its rootfs removed.

set -u

hull=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
helper=$(cd "$(dirname "$2")" && pwd)/$(basename "$2")
probe=$3
dir=${BUILD_DIR:?}/test/rootvm
mkdir -p "$dir"
root=$(cd "$dir" && pwd)
# A core of the test's own, as in cli_test.sh.
XDG_RUNTIME_DIR=$(cd "${BUILD_DIR:?}" && pwd)/test/run
export XDG_RUNTIME_DIR
export HULL_CORE_IDLE=1
mkdir -p "$XDG_RUNTIME_DIR"
chmod 700 "$XDG_RUNTIME_DIR"
cases=0
failures=0

fail() {
	failures=$((failures + 1))
	printf 'FAIL: %s\n' "$1"
	printf '%s\n' "$2" | sed 's/^/    /'
}

if [ ! -r /dev/kvm ] || [ ! -w /dev/kvm ] || [ ! -w /dev/vhost-vsock ]; then
	printf 'rootvm: needs /dev/kvm and /dev/vhost-vsock open to this user\n'
	exit 1
fi

# The rootfs: each binary at the path the guest looks for it, and the
# libraries it links, where ldd says they are. Made anew, and removed at
# the end: what is in it is whatever ldd named, which nothing could list
# beforehand, and it is this suite's own directory, under its BUILD_DIR.
rootfs=$root/rootfs
case $rootfs in
*/test/rootvm/rootfs) rm -rf -- "$rootfs" ;;
*) printf 'rootvm: %s is not this suite'"'"'s rootfs\n' "$rootfs"; exit 1 ;;
esac
mkdir -p "$rootfs/bin" "$rootfs/sbin" "$rootfs/usr/sbin" "$rootfs/etc" "$rootfs/tmp" "$rootfs/run" "$rootfs/srv/disk" \
	"$rootfs/proc" "$rootfs/sys" "$rootfs/dev" "$rootfs/srv/mroot/proc" "$rootfs/srv/mroot/dev" \
	"$rootfs/srv/mroot/sys" "$rootfs/srv/mroot/etc"
place() { # FROM TO: a binary, and every library it links
	cp -L "$1" "$rootfs$2" || return 1
	for lib in $(ldd "$1" 2> /dev/null | grep -oE '/[^ ]+\.so[^ ]*'); do
		mkdir -p "$rootfs$(dirname "$lib")"
		[ -e "$rootfs$lib" ] || cp -L "$lib" "$rootfs$lib"
	done
}
missing=""
for tool in sh cp chown chmod mkdir mknod cat sed mount setpriv ip env unshare sleep tr head grep \
	qemu-system-x86_64 id pgrep setsid tail find rmdir seq sort paste awk wc ls basename pasta; do
	at=$(command -v "$tool" 2> /dev/null || ls /usr/sbin/$tool /sbin/$tool 2> /dev/null | head -1)
	case $at in
	/*) place "$at" "/bin/$tool" ;;
	*) missing="$missing $tool" ;;
	esac
done
for tool in nft modprobe; do
	at=$(ls /usr/sbin/$tool /sbin/$tool 2> /dev/null | head -1)
	[ -n "$at" ] && place "$(readlink -f "$at")" "/usr/sbin/$tool" ||
		missing="$missing $tool"
done
if [ -n "$missing" ]; then
	printf 'rootvm: the host has none of:%s, which the guest needs\n' "$missing"
	exit 1
fi
cp "$rootfs/usr/sbin/modprobe" "$rootfs/sbin/modprobe"
place "$hull" /bin/hull
place "$helper" /bin/hull-root
place "$(dirname "$hull")/hull-agent" /bin/hull-agent
# hull's own kernel and modules beside it, for the vm nested in it: the
# guest's kernel is hull's, whose release no /boot of the host's names.
if [ -r "$(dirname "$hull")/vmlinuz-hull" ]; then
	cp "$(dirname "$hull")/vmlinuz-hull" "$rootfs/bin/vmlinuz-hull"
	cp -r "$(dirname "$hull")/modules-hull" "$rootfs/bin/modules-hull"
fi
# The boot script as the package installs it, its hull where it looks.
mkdir -p "$rootfs/usr/libexec/hull" "$rootfs/etc/init.d"
place "$hull" /usr/libexec/hull/hull
cp debian/hull.init "$rootfs/etc/init.d/hull"
# runuser, which wants PAM's configuration, as setpriv: the user's ids
# and groups, which is what the script asks of it.
printf '#!/bin/sh\n[ "$1" = -u ] || exit 2\nwho=$2\nshift 3\nexec setpriv --reuid "$who" --regid "$who" --init-groups "$@"\n' \
	> "$rootfs/bin/runuser"
chmod 755 "$rootfs/bin/runuser"
cp "$probe" "$rootfs/srv/mroot/probe"
printf 'root:x:0:0::/root:/bin/sh\ntester:x:1000:1000::/tmp:/bin/sh\n' > "$rootfs/etc/passwd"
printf 'root:x:0:\ntester:x:1000:\n' > "$rootfs/etc/group"

# A plan of hand: a machine on a bridge the host has not, and its root
# hash as hull's planner and hull-root work it out, for the cases that
# call hull-root directly.
handmade='(4:plan(5:class2:ns)(6:engine6:chroot)(7:machine(6:bridge6:nosuch)(7:network6:bridge)))'
handmade_hash=sha256:$(printf 'hull root 1\nchroot\000ns\000(7:machine(6:bridge6:nosuch)(7:network6:bridge))' |
	sha256sum | cut -c1-64)
printf '%s' "$handmade" > "$rootfs/srv/handmade.plan"
cores='(4:plan(5:class2:ns)(6:engine6:chroot)(7:machine(10:guaranteed(4:cpus1:2))))'
cores_hash=sha256:$(printf 'hull root 1\nchroot\000ns\000(7:machine(10:guaranteed(4:cpus1:2)))' |
	sha256sum | cut -c1-64)
printf '%s' "$cores" > "$rootfs/srv/cores.plan"
star='(4:plan(5:class2:ns)(6:engine6:chroot)(7:machine(6:bridge7:starred)(7:network6:bridge)))'
star_hash=sha256:$(printf 'hull root 1\nchroot\000ns\000(7:machine(6:bridge7:starred)(7:network6:bridge))' |
	sha256sum | cut -c1-64)
printf '%s' "$star" > "$rootfs/srv/star.plan"

cat > "$rootfs/srv/run.sh" <<EOF
modprobe -a bridge veth nf_tables nft_chain_nat nft_masq && echo modules=ok
mkdir -p /opt /run/t /etc/hull /var/log/hull
mount -t tmpfs none /opt
cp /bin/hull-root /opt/hull-root && chown 0:0 /opt/hull-root && chmod 4755 /opt/hull-root
chown 0:0 /etc/hull /var/log/hull && chmod 755 /etc/hull && chmod 700 /var/log/hull
: > /etc/hull/root.conf
chmod 644 /etc/hull/root.conf
printf 'nameserver 10.0.2.3\n' > /etc/resolv.conf
chown 1000:1000 /run/t && chmod 700 /run/t
cp -r /srv/mroot /tmp/mroot && chown -R 1000:1000 /tmp/mroot
printf '(machine (source "dir:/tmp/mroot") (backend chroot) (mutable overlay) (network bridge) (command "/probe" "addr" "eth0" "ping" "172.31.0.1"))\n' > /tmp/b.conf
chown 1000:1000 /tmp/b.conf
as() { setpriv --reuid 1000 --regid 1000 --clear-groups env XDG_RUNTIME_DIR=/run/t HULL_CORE_IDLE=1 HULL_ROOT_HELPER=/opt/hull-root "\$@"; }
cd /
token=\$(as /bin/hull plan --root-hash -f /tmp/b.conf 2> /dev/null | sed -n 's/.*: --accept //p')
echo "token=\$token"
echo "== unlisted"
as /bin/hull run --accept "\$token" -f /tmp/b.conf 2>&1
echo "status=\$?"
printf 'tester %s network.bridge\n' "\${token#root:}" > /etc/hull/root.conf
# As a hull-root ended half way left them: hull0 down and with no address,
# its table with no rule. Finished by the next, and not taken as they are.
ip link add hull0 type bridge && nft add table ip hull && echo half=made
echo "== listed"
as /bin/hull run --accept "\$token" -f /tmp/b.conf 2>&1
echo "status=\$?"
echo "== rule=\$(nft list chain ip hull post 2>&1 | grep -c masquerade)"
echo "== left=\$(ip -br link | sed -n 's/^\(hb[0-9]*\) .*/\1/p' | head -1)"
# A process of the user's in network and user namespaces of its own, as a
# machine's init is, for hull-root to be asked about directly.
as unshare -rn sleep 20 &
sleep 1
target=""
for p in /proc/[0-9]*; do
	case \$(cat \$p/cmdline 2> /dev/null | tr '\000' ' ') in
	"sleep 20 ") target=\${p#/proc/} ;;
	esac
done
echo "target=\$target"
printf 'tester %s network.bridge\n' "$handmade_hash" >> /etc/hull/root.conf
echo "== another plan's bytes"
printf '(4:plan(5:class2:ns)(6:engine6:chroot)(7:machine(7:network6:bridge)))' | as /opt/hull-root bridge "$handmade_hash" "\$target" 2>&1
echo "status=\$?"
echo "== not the user's"
as /opt/hull-root bridge "$handmade_hash" "\$\$" < /srv/handmade.plan 2>&1
echo "status=\$?"
echo "== no such bridge"
as /opt/hull-root bridge "$handmade_hash" "\$target" < /srv/handmade.plan 2>&1
echo "status=\$?"
# hull0's DNS relay, the host's resolvers all its loopback as
# systemd-resolved's are: hull-root binds its port 53 and hands the
# sockets to the user's core, whose relay asks the resolver -- here a
# probe echoing each question back, an answer of no records -- for the
# machine.
printf 'nameserver 127.0.0.53\n' > /etc/resolv.conf
cp /srv/mroot/probe /bin/probe
/bin/probe echo 127.0.0.53:53 > /tmp/echo.out 2>&1 &
sleep 1
printf '(machine (source "dir:/tmp/mroot") (backend chroot) (mutable overlay) (network bridge) (command "/probe" "read" "/etc/resolv.conf" "dns" "anything.example"))\n' > /tmp/r.conf
chown 1000:1000 /tmp/r.conf
relayed=\$(as /bin/hull plan --root-hash -f /tmp/r.conf 2> /dev/null | sed -n 's/.*: --accept //p')
printf 'tester %s network.bridge\n' "\${relayed#root:}" >> /etc/hull/root.conf
echo "== relayed"
as /bin/hull run --accept "\$relayed" -f /tmp/r.conf 2>&1
echo "status=\$?"
printf 'nameserver 10.0.2.3\n' > /etc/resolv.conf
# A device the user may not open, /dev/zero's number in a node root's
# alone: refused rootless naming its owner, refused unlisted in root
# mode, and listed, made again as the user's by hull-root and bound in,
# the machine writing it; its node gone with the machine.
mknod /dev/hullzero c 1 5 && chmod 600 /dev/hullzero
printf '(machine (source "dir:/tmp/mroot") (backend chroot) (mutable overlay) (network none) (devices (node "/dev/hullzero")) (command "/probe" "write" "/dev/hullzero"))\n' > /tmp/n.conf
printf '(machine (source "dir:/tmp/mroot") (backend chroot) (mutable overlay) (network none) (devices (root (node "/dev/hullzero"))) (command "/probe" "kind" "/dev/hullzero" "write" "/dev/hullzero"))\n' > /tmp/d.conf
chown 1000:1000 /tmp/n.conf /tmp/d.conf
echo "== rootless device"
as /bin/hull run -f /tmp/n.conf 2>&1
echo "status=\$?"
dtoken=\$(as /bin/hull plan --root-hash -f /tmp/d.conf 2> /dev/null | sed -n 's/.*: --accept //p')
echo "dtoken=\$dtoken"
echo "== device unlisted"
as /bin/hull run --accept "\$dtoken" -f /tmp/d.conf 2>&1
echo "status=\$?"
printf 'tester %s devices.root\n' "\${dtoken#root:}" >> /etc/hull/root.conf
echo "== device listed"
as /bin/hull run --accept "\$dtoken" -f /tmp/d.conf 2>&1
echo "status=\$?"
echo "== nodes=\$(cd /run/hull-root/1000 2> /dev/null && echo *)"
echo "== listing not root's"
chown 1000:1000 /etc/hull/root.conf
as /bin/hull run --accept "\$token" -f /tmp/b.conf 2>&1
echo "status=\$?"
# A vm on hull0, nested in this one, its tap hull-root's, made from the
# plan it checks and handed over, not persistent: gone with its qemu. The
# listing root's alone again, after the case above.
chown 0:0 /etc/hull/root.conf
modprobe kvm_intel 2> /dev/null || modprobe kvm_amd 2> /dev/null
modprobe -a tun vhost_vsock && chmod 666 /dev/kvm /dev/vhost-vsock /dev/net/tun && echo kvm=ok
printf '(machine (source "dir:/tmp/mroot") (backend vm) (mutable overlay) (network bridge) (command "/probe" "addr" "eth0" "ping" "172.31.0.1"))\n' > /tmp/v.conf
chown 1000:1000 /tmp/v.conf
vtoken=\$(as /bin/hull plan --root-hash -f /tmp/v.conf 2> /dev/null | sed -n 's/.*: --accept //p')
echo "vtoken=\$vtoken"
printf 'tester %s network.bridge\n' "\${vtoken#root:}" >> /etc/hull/root.conf
echo "== vm"
as /bin/hull run --accept "\$vtoken" -f /tmp/v.conf 2>&1
echo "status=\$?"
echo "== taps=\$(ip -br link | sed -n 's/^\(hullt[0-9]*\)[ @].*/\1/p' | head -1)"
# A serial port the user may not open, /dev/null's number in a node root's
# alone, given to the nested vm's ttyS0 by root mode: unlisted refused,
# listed written by the guest at the host's path, its node gone after.
mknod /dev/hullserial c 1 3 && chmod 600 /dev/hullserial
printf '(machine (source "dir:/tmp/mroot") (backend vm) (mutable overlay) (network none) (devices (root (serial "/dev/hullserial"))) (command "/probe" "tell" "/dev/hullserial" "hello"))\n' > /tmp/s.conf
chown 1000:1000 /tmp/s.conf
stoken=\$(as /bin/hull plan --root-hash -f /tmp/s.conf 2> /dev/null | sed -n 's/.*: --accept //p')
echo "stoken=\$stoken"
echo "== serial unlisted"
as /bin/hull run --accept "\$stoken" -f /tmp/s.conf 2>&1
echo "status=\$?"
printf 'tester %s devices.root\n' "\${stoken#root:}" >> /etc/hull/root.conf
echo "== serial listed"
as /bin/hull run --accept "\$stoken" -f /tmp/s.conf 2>&1
echo "status=\$?"
echo "== snodes=\$(cd /run/hull-root/1000 2> /dev/null && echo *)"
# Cores and memory guaranteed (guaranteed ...): the boot script gives
# tester a ceiling of two CPUs and 512M, which takes nothing from anyone;
# a machine asking for them unlisted is refused, listed runs on its two
# alone while every other process has the rest, and they are the host's
# again when it has gone. More than the ceiling is refused, and hull-root
# asked directly does nothing to another's cgroup.
mount | grep -q ' /sys/fs/cgroup ' || mount -t cgroup2 none /sys/fs/cgroup
# The cores before it gone, idle a second, so that the next is the keeper's.
sleep 2
modprobe tun && chmod 666 /dev/net/tun
printf 'tester 100 cpus=2 memory=512M\n' > /etc/hull/users
sh /etc/init.d/hull start; echo "init=\$?"
echo "ceiling=\$(cat /sys/fs/cgroup/hull-1000/cpuset.cpus.exclusive) \$(cat /sys/fs/cgroup/hull-1000/memory.min)"
echo "host=\$(cat /sys/fs/cgroup/cpuset.cpus.effective)"
printf '(machine (source "dir:/tmp/mroot") (backend chroot) (mutable overlay) (network nat) (guaranteed (cpus 2) (memory "32M")) (command "/probe" "affinity" "sleep" "8" "affinity"))\n' > /tmp/g.conf
printf '(machine (source "dir:/tmp/mroot") (backend chroot) (mutable overlay) (network none) (guaranteed (cpus 3)) (command "/probe" "affinity"))\n' > /tmp/g3.conf
printf '(machine (source "dir:/tmp/mroot") (backend chroot) (mutable overlay) (network none) (guaranteed (memory "1G")) (command "/probe" "affinity"))\n' > /tmp/gm.conf
chown 1000:1000 /tmp/g.conf /tmp/g3.conf /tmp/gm.conf
# No --accept: the field asks none of the user, only hull-root's listing,
# which grants it for any plan of tester's by a star, a field root bounds.
echo "== cores unlisted"
as /bin/hull run -f /tmp/g.conf 2>&1
echo "status=\$?"
printf 'tester * guaranteed.cpus\n' >> /etc/hull/root.conf
echo "== cores listed"
as /bin/hull run -f /tmp/g.conf > /tmp/g.out 2>&1 &
# Once its command runs, all is given it, its pasta there too: two seconds,
# what this was, came before that on a busy host.
tries=0
until grep -q '^affinity=' /tmp/g.out || [ "\$tries" -ge 200 ]; do
	tries=\$((tries + 1))
	sleep 0.2
done
echo "during=\$(cat /sys/fs/cgroup/cpuset.cpus.effective) \$(cat /sys/fs/cgroup/hull-1000/core-*/hull-*/memory.min 2> /dev/null)"
echo "io=\$(grep -c ' enable=1 ' /sys/fs/cgroup/io.cost.qos) \$(head -n 1 /sys/fs/cgroup/hull-1000/io.weight) \$(head -q -n 1 /sys/fs/cgroup/hull-1000/core-*/io.weight /sys/fs/cgroup/hull-1000/core-*/hull-[0-9]*/io.weight 2> /dev/null | tr '\n' ' ')"
for p in /proc/[0-9]*; do
	case \$(cat \$p/comm 2> /dev/null) in
	pasta*) echo "pasta=\$(sed -n 's/^Cpus_allowed_list:[[:space:]]*//p' \$p/status)" ;;
	esac
done
wait \$!
echo "status=\$?"
cat /tmp/g.out
sleep 1
echo "after=\$(cat /sys/fs/cgroup/cpuset.cpus.effective) [\$(cat /sys/fs/cgroup/hull-1000/core-*/cpuset.cpus.exclusive 2> /dev/null | tr -d '\n')]"
echo "ioafter=\$(grep -c ' enable=1 ' /sys/fs/cgroup/io.cost.qos) \$(head -n 1 /sys/fs/cgroup/hull-1000/io.weight) [\$(cat /run/hull-io 2> /dev/null)] \$(grep -o 'enable=[01] ctrl=[a-z]*' /sys/fs/cgroup/io.cost.qos)"
# A benchmark, listed for benchmark.cpus too: its CPUs held quiet while it
# runs -- their idle states with a latency off, the interrupts that may
# move routed off them -- and as they were after.
printf 'tester * benchmark.cpus\n' >> /etc/hull/root.conf
printf '(machine (source "dir:/tmp/mroot") (backend chroot) (mutable overlay) (network none) (benchmark (cpus 2)) (command "/probe" "sleep" "3"))\n' > /tmp/gb.conf
chown 1000:1000 /tmp/gb.conf
held() { cat /sys/devices/system/cpu/cpu*/cpuidle/state*/disable /proc/irq/*/smp_affinity_list 2> /dev/null | tr '\n' ' '; }
before=\$(held)
echo "== benchmark"
as /bin/hull run -f /tmp/gb.conf > /tmp/gb.out 2>&1 &
sleep 2
echo "holding=\$(grep -c '^irq ' /run/hull-hold 2> /dev/null)"
# Asked to put back by a caller with too few descriptors to read a cgroup:
# the hold stands, and its record.
before_few=\$(held)
as sh -c 'ulimit -n 5; exec /opt/hull-root io off' 2>&1
echo "few=\$(grep -c '^irq ' /run/hull-hold 2> /dev/null)"
[ "\$(held)" = "\$before_few" ] && echo "fewheld=same" || echo "fewheld=changed"
wait \$!
echo "status=\$?"
grep '^hull: benchmark' /tmp/gb.out
grep -c ' benchmark.cpus granted' /var/log/hull/root.log | sed 's/^/granted=/'
sleep 1
[ "\$(held)" = "\$before" ] && echo "held=back" || echo "held=not back"
echo "holdafter=[\$(cat /run/hull-hold 2> /dev/null)]"
echo "pmu=\$(ls /sys/bus/event_source/devices/ 2> /dev/null | grep -cx cpu)"
echo "== cores too many"
as /bin/hull run -f /tmp/g3.conf 2>&1
echo "status=\$?"
echo "== memory too much"
as /bin/hull run -f /tmp/gm.conf 2>&1
echo "status=\$?"
printf 'tester %s guaranteed.cpus\n' "$cores_hash" >> /etc/hull/root.conf
mkdir /sys/fs/cgroup/other
echo "== cores of another's"
as /opt/hull-root cpus "$cores_hash" /sys/fs/cgroup/other < /srv/cores.plan 2>&1
echo "status=\$?"
echo "== cores climbing"
as /opt/hull-root cpus "$cores_hash" /sys/fs/cgroup/hull-1000/../other < /srv/cores.plan 2>&1
echo "status=\$?"
mkdir /sys/fs/cgroup/hull-1000/rootmade && echo 2 > /sys/fs/cgroup/hull-1000/rootmade/cpuset.cpus.exclusive
echo "== cores root's own"
as /opt/hull-root cpus "$cores_hash" /sys/fs/cgroup/hull-1000/rootmade < /srv/cores.plan 2>&1
echo "status=\$?"
rmdir /sys/fs/cgroup/other /sys/fs/cgroup/hull-1000/rootmade
# A star grants no field root does not bound: a bridge's tap, a device.
printf 'tester * network.bridge devices.root\n' >> /etc/hull/root.conf
echo "== star for a bridge"
as /opt/hull-root tap "$star_hash" < /srv/star.plan 2>&1
echo "status=\$?"
# The same for a vm nested here: qemu, the guest's CPUs and memory, in a
# partition of its own.
printf '(machine (source "dir:/tmp/mroot") (backend vm) (mutable overlay) (network none) (memory "256M") (guaranteed (cpus 2) (memory "256M")) (command "/probe" "sleep" "6" "say" "slept"))\n' > /tmp/gv.conf
chown 1000:1000 /tmp/gv.conf
# The host's owner's own io.cost, on before: left on after.
echo "\$(cat /sys/block/vd*/dev | head -n 1) enable=1" > /sys/fs/cgroup/io.cost.qos
echo "== vm cores"
as /bin/hull run -f /tmp/gv.conf > /tmp/gv.out 2>&1 &
sleep 4
echo "vmduring=\$(cat /sys/fs/cgroup/cpuset.cpus.effective) \$(cat /sys/fs/cgroup/hull-1000/core-*/hull-*/memory.min 2> /dev/null)"
for p in /proc/[0-9]*; do
	case \$(cat \$p/comm 2> /dev/null) in
	qemu-system*) echo "qemu=\$(sed -n 's/^Cpus_allowed_list:[[:space:]]*//p' \$p/status)" ;;
	esac
done
wait \$!
echo "status=\$?"
cat /tmp/gv.out
sleep 1
echo "vmafter=\$(cat /sys/fs/cgroup/cpuset.cpus.effective)"
echo "vmio=\$(grep -c ' enable=1 ' /sys/fs/cgroup/io.cost.qos) [\$(cat /run/hull-io 2> /dev/null)]"
echo "== log"
cat /var/log/hull/root.log
EOF

# The host's qemu firmware and kernel, read-only, for the vm nested in it.
# A disk of its own, for io.cost to price: the vm's root is shared, not
# a block device.
rm -f -- "$root/io.img"
truncate -s 32M "$root/io.img" && /sbin/mkfs.ext4 -q -F "$root/io.img" ||
	{ printf 'rootvm: no ext4 image could be made for the I/O case\n'; exit 1; }
printf '(machine (source "dir:./rootfs") (backend vm) (mutable overlay) (memory "2G") (cpus 4) (security (no_new_privs false)) (volumes (volume (block "./io.img") (guest "/srv/disk") (mode rw)) (volume (host "/usr/share/qemu") (guest "/usr/share/qemu") (mode ro)) (volume (host "/usr/share/seabios") (guest "/usr/share/seabios") (mode ro)) (volume (host "/boot") (guest "/boot") (mode ro))) (command "/bin/sh" "/srv/run.sh"))\n' \
	> "$root/vm.conf"
out=$(cd / && timeout -k 2 400 "$hull" run -f "$root/vm.conf" 2>&1)
got=$?
token=$(printf '%s\n' "$out" | sed -n 's/^token=root://p')

cases=$((cases + 1))
[ "$got" = 0 ] && printf '%s\n' "$out" | grep -q '^modules=ok$' &&
	printf '%s\n' "$token" | grep -Eq '^sha256:[0-9a-f]{64}$' ||
	fail "the guest did not run its script, or had no token" "exit $got
$out"
# Unlisted, refused before anything is done, with the line that lists it.
cases=$((cases + 1))
printf '%s\n' "$out" | sed -n '/^== unlisted/,/^status=/p' | grep -qx "tester $token network.bridge" &&
	printf '%s\n' "$out" | sed -n '/^== unlisted/,/^status=/p' | grep -qx 'status=125' ||
	fail "an unlisted root machine was not refused with its listing line" "$out"
# Listed, the user's chroot machine on hull0, its gateway answering; and
# nothing of its left on the host's side when it has gone.
cases=$((cases + 1))
listed=$(printf '%s\n' "$out" | sed -n '/^== listed/,/^status=/p')
printf '%s\n' "$listed" | grep -Eq '^addr=eth0 172\.(30|31)\.[0-9]+\.[0-9]+/15 up$' &&
	printf '%s\n' "$listed" | grep -qx 'ping=172.31.0.1 ok' &&
	printf '%s\n' "$listed" | grep -qx 'status=0' &&
	printf '%s\n' "$out" | grep -qx 'half=made' &&
	printf '%s\n' "$out" | grep -qx '== rule=1' &&
	printf '%s\n' "$out" | grep -qx '== left=' ||
	fail "a listed root machine was not put on hull0, or its veth was left" "$out"
# hull-root, asked directly: the bytes of another plan than the hash
# listed, a process not a machine of the user's, and a bridge the host
# has not are each refused; the listing not root's alone, too.
cases=$((cases + 1))
printf '%s\n' "$out" | grep -Eq '^target=[0-9]+$' &&
	printf '%s\n' "$out" | sed -n "/^== another plan's bytes/,/^status=/p" | grep -q 'the plan on stdin is not the plan asked for' &&
	printf '%s\n' "$out" | sed -n "/^== not the user's/,/^status=/p" | grep -q 'not a machine of this user.s' &&
	printf '%s\n' "$out" | sed -n '/^== no such bridge/,/^status=/p' | grep -q 'names no bridge on the host' &&
	printf '%s\n' "$out" | sed -n '/^== listing not root/,/^status=/p' | grep -q 'is not root.s alone' ||
	fail "hull-root did what it must refuse" "$out"
# hull0's relay on a host whose resolvers are its loopback: the machine
# told to ask the gateway, and its question answered through it.
cases=$((cases + 1))
relayed=$(printf '%s\n' "$out" | sed -n '/^== relayed/,/^status=/p')
printf '%s\n' "$relayed" | grep -qx 'read=nameserver 172.31.0.1' &&
	printf '%s\n' "$relayed" | grep -qx 'dns=anything.example rcode 0' &&
	printf '%s\n' "$relayed" | grep -qx 'status=0' ||
	fail "a root mode machine on hull0 was not answered through the relay" "$relayed"
# A device the user may not open: refused rootless with its owner, and
# in root mode unlisted; listed, the machine writes it through the node
# hull-root made, which is gone once the machine is.
cases=$((cases + 1))
rootless=$(printf '%s\n' "$out" | sed -n '/^== rootless device/,/^status=/p')
dtoken=$(printf '%s\n' "$out" | sed -n 's/^dtoken=root://p')
unlisted=$(printf '%s\n' "$out" | sed -n '/^== device unlisted/,/^status=/p')
listed=$(printf '%s\n' "$out" | sed -n '/^== device listed/,/^status=/p')
printf '%s\n' "$rootless" | grep -q 'hullzero' &&
	printf '%s\n' "$rootless" | grep -qx 'status=125' &&
	printf '%s\n' "$unlisted" | grep -qx "tester $dtoken devices.root" &&
	printf '%s\n' "$unlisted" | grep -qx 'status=125' &&
	printf '%s\n' "$listed" | grep -qx 'kind=chr 1:5' &&
	printf '%s\n' "$listed" | grep -qx 'write=ok' &&
	printf '%s\n' "$listed" | grep -qx 'status=0' &&
	printf '%s\n' "$out" | grep -qx '== nodes=\*' ||
	fail "a device the user may not open was not given by root mode alone, or its node was left" "$out"
# A vm on hull0 in root mode, nested: its tap hull-root's, the guest
# addressed on hull0 and its gateway answering, and no tap left once its
# qemu has gone.
cases=$((cases + 1))
vtoken=$(printf '%s\n' "$out" | sed -n 's/^vtoken=root://p')
vm=$(printf '%s\n' "$out" | sed -n '/^== vm$/,/^status=/p')
printf '%s\n' "$out" | grep -qx 'kvm=ok' &&
	printf '%s\n' "$vm" | grep -Eq '^addr=eth0 172\.(30|31)\.[0-9]+\.[0-9]+/15 up$' &&
	printf '%s\n' "$vm" | grep -qx 'ping=172.31.0.1 ok' &&
	printf '%s\n' "$vm" | grep -qx 'status=0' &&
	printf '%s\n' "$out" | grep -qx '== taps=' ||
	fail "a root mode vm was not put on hull0 by its tap, or its tap was left" "$out"
# A serial port the user may not open, given to a vm by root mode alone.
cases=$((cases + 1))
stoken=$(printf '%s\n' "$out" | sed -n 's/^stoken=root://p')
sunlisted=$(printf '%s\n' "$out" | sed -n '/^== serial unlisted/,/^status=/p')
slisted=$(printf '%s\n' "$out" | sed -n '/^== serial listed/,/^status=/p')
printf '%s\n' "$sunlisted" | grep -qx "tester $stoken devices.root" &&
	printf '%s\n' "$sunlisted" | grep -qx 'status=125' &&
	printf '%s\n' "$slisted" | grep -qx 'tell=ok' &&
	printf '%s\n' "$slisted" | grep -qx 'status=0' &&
	printf '%s\n' "$out" | grep -qx '== snodes=\*' ||
	fail "a serial port the user may not open was not given to a vm by root mode alone" "$out"
# Cores guaranteed: the ceiling CPUs 2 and 3 of the vm's four, CPU 0's
# core and every other user's being left; refused unlisted; listed, the
# machine on them alone, its pasta too, and the host on the rest while it
# ran, and every
# CPU the host's again after; three refused, the ceiling being two; 1G
# kept refused, it being 512M; and hull-root refusing a cgroup that is not
# the user's own, or a path climbing out of it, or one the user did not make.
cases=$((cases + 1))
gunlisted=$(printf '%s\n' "$out" | sed -n '/^== cores unlisted/,/^status=/p')
glisted=$(printf '%s\n' "$out" | sed -n '/^== cores listed/,/^after=/p')
printf '%s\n' "$out" | grep -qx 'init=0' &&
	printf '%s\n' "$out" | grep -qx 'ceiling=2-3 536870912' &&
	printf '%s\n' "$out" | grep -qx 'host=0-3' &&
	printf '%s\n' "$gunlisted" | grep -q 'tester may not cpus sha256:[0-9a-f]* in root mode' &&
	printf '%s\n' "$gunlisted" | grep -Eqx 'tester sha256:[0-9a-f]{64} guaranteed.cpus' &&
	printf '%s\n' "$gunlisted" | grep -qx 'status=125' &&
	printf '%s\n' "$glisted" | grep -qx 'during=0-1 33554432' &&
	printf '%s\n' "$glisted" | grep -qx 'pasta=2-3' &&
	printf '%s\n' "$glisted" | grep -qx 'status=0' &&
	[ "$(printf '%s\n' "$glisted" | grep -cx 'affinity=2,3')" = 2 ] &&
	printf '%s\n' "$glisted" | grep -qx 'after=0-3 \[\]' ||
	fail "a machine was not given its guaranteed CPUs alone, or they were not given back" "$out"
# Its I/O while it ran: io.cost on the vm's one disk, the user's cgroup,
# the core's and the machine's weighted 10000; and after, io.cost off, the
# user's weight 100 again, the disk's QoS the kernel's again, and nothing
# left in hull's record.
cases=$((cases + 1))
printf '%s\n' "$glisted" | grep -qx 'io=1 default 10000 default 10000 default 10000 ' &&
	printf '%s\n' "$out" | grep -qx 'ioafter=0 default 100 \[\] enable=0 ctrl=auto' ||
	fail "a guaranteed machine's I/O was not weighted with io.cost on, or it was not put back" "$(printf '%s\n' "$out" | grep '^io')"
# A benchmark listed for benchmark.cpus: its CPUs 2-3 held while it ran,
# counted where there is a PMU (above),
# interrupts routed off them (managed ones the kernel will not move stay),
# and every idle state and interrupt as it was after, hull's record gone.
cases=$((cases + 1))
bench=$(printf '%s\n' "$out" | sed -n '/^== benchmark/,/^pmu=/p')
# Its instructions and cycles counted where the vm has a PMU to count by.
counted='; not counted'
printf '%s\n' "$bench" | grep -qx 'pmu=1' && counted='; counted [1-9][0-9]* instructions in [1-9][0-9]* cycles'
cases=$((cases + 1))
printf '%s\n' "$bench" | grep -q "^hull: benchmark: over .*$counted; host load" ||
	fail "a benchmark's instructions were not counted where the vm has a PMU, or were said counted where not" "$bench"
printf '%s\n' "$bench" | grep -Eq '^holding=[1-9]' &&
	printf '%s\n' "$bench" | grep -qx 'status=0' &&
	printf '%s\n' "$bench" | grep -q '^hull: benchmark: CPUs 2-3 alone, memory from node [0-9a-z]*, kept and not swapped; deep idle held off, [0-9]* interrupts may land on them' &&
	printf '%s\n' "$bench" | grep -q '^hull: benchmark: over [0-9.]* s its CPUs took' &&
	printf '%s\n' "$bench" | grep -qx 'granted=1' &&
	printf '%s\n' "$bench" | grep -qx 'held=back' &&
	printf '%s\n' "$bench" | grep -qx 'holdafter=\[\]' ||
	fail "a benchmark's CPUs were not held quiet while it ran, or not put back after" "$bench"
cases=$((cases + 1))
printf '%s\n' "$bench" | grep -Eq '^few=[1-9]' && printf '%s\n' "$bench" | grep -qx 'fewheld=same' ||
	fail "a caller with too few descriptors had a standing benchmark's hold undone" "$bench"
cases=$((cases + 1))
printf '%s\n' "$out" | sed -n '/^== cores too many/,/^status=/p' | grep -q 'more than the 2 CPUs' &&
	printf '%s\n' "$out" | sed -n '/^== cores too many/,/^status=/p' | grep -qx 'status=125' &&
	printf '%s\n' "$out" | sed -n '/^== memory too much/,/^status=/p' | grep -q 'would keep 1024 MiB together.*512 MiB' &&
	printf '%s\n' "$out" | sed -n '/^== cores of another/,/^status=/p' | grep -q 'not a cgroup below this user' &&
	printf '%s\n' "$out" | sed -n '/^== cores climbing/,/^status=/p' | grep -q 'not a cgroup.s path' &&
	printf '%s\n' "$out" | sed -n '/^== cores root.s own/,/^status=/p' | grep -q 'not a cgroup this user made' &&
	printf '%s\n' "$out" | sed -n '/^== star for a bridge/,/^status=/p' | grep -qx 'status=77' ||
	fail "more than the ceiling was given, or hull-root did what it must refuse" "$out"
# A vm guaranteed the same: qemu on CPUs 2-3 alone while it ran, its
# cgroup keeping the guest's 256M, the host's CPUs all four again after.
cases=$((cases + 1))
vmcores=$(printf '%s\n' "$out" | sed -n '/^== vm cores/,/^vmafter=/p')
printf '%s\n' "$vmcores" | grep -qx 'vmduring=0-1 268435456' &&
	printf '%s\n' "$vmcores" | grep -qx 'qemu=2-3' &&
	printf '%s\n' "$vmcores" | grep -qx 'slept' &&
	printf '%s\n' "$vmcores" | grep -qx 'status=0' &&
	printf '%s\n' "$vmcores" | grep -qx 'vmafter=0-3' &&
	printf '%s\n' "$out" | grep -qx 'vmio=1 \[\]' ||
	fail "a vm was not given its guaranteed CPUs and memory, or they were not given back, or the owner's io.cost was taken" "$vmcores"
# The log: every grant and refusal it acted on, the bridge with its
# machine; a refusal for another plan's bytes or another's process comes
# before the listing is read, and is not a line.
cases=$((cases + 1))
log=$(printf '%s\n' "$out" | sed -n '/^== log/,$p')
printf '%s\n' "$log" | grep -q " start $token refused network.bridge\$" &&
	printf '%s\n' "$log" | grep -q " start $token granted network.bridge\$" &&
	printf '%s\n' "$log" | grep -Eq " bridge $token granted network.bridge machine=[0-9]+\$" &&
	printf '%s\n' "$log" | grep -Eq " bridge $handmade_hash granted network.bridge machine=[0-9]+\$" &&
	printf '%s\n' "$log" | grep -q " tap $vtoken granted network.bridge\$" &&
	printf '%s\n' "$log" | grep -Eq " device $dtoken granted devices.root name=[0-9]+-[0-9]+\$" &&
	printf '%s\n' "$log" | grep -Eq " cpus sha256:[0-9a-f]{64} refused guaranteed.cpus cgroup=" &&
	printf '%s\n' "$log" | grep -Eq " cpus sha256:[0-9a-f]{64} granted guaranteed.cpus cgroup=/sys/fs/cgroup/hull-1000/core-[0-9]+/hull-[0-9]+\$" &&
	printf '%s\n' "$log" | grep -q " io off granted\$" ||
	fail "the audit log is not what was granted and refused" "$log"

case $rootfs in
*/test/rootvm/rootfs) rm -rf -- "$rootfs" ;;
esac
rm -f -- "$root/io.img"

printf 'rootvm: %u cases, %u failed\n' "$cases" "$failures"
[ "$failures" -eq 0 ]
