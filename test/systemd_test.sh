#!/bin/sh
# systemd_test.sh -- systemd as a chroot machine's init, (init PATH), in a
# cgroup delegated to the user (project.md section 4.8). This host's user
# has none -- a login's processes are in a session scope root owns -- so
# the delegation is made where it can be: inside a vm of hull's own, from
# the host's tree, whose guest kernel's root makes a cgroup the user's, as
# systemd's Delegate= does for user@.service, and runs hull's core in it
# as the user. Nothing on the host is given root. Not part of `make
# check`, which needs no KVM: `make check-systemd` runs it.
#
# Its argument is build/hull. The machine inside is Debian's trixie-slim
# with systemd, which `hull build` makes once (its step's network
# refreshed monthly), as a directory, with systemd as PID 1; its workload asks
# PID 1, by systemctl, how far it got, under `timeout`. The vm runs under
# `timeout` too; the guest's script has no loop. It leaves the vm's conf,
# script and the build's, named in FILES, in $BUILD_DIR/test/systemd, the
# tree removed, and the image hull-test/systemd in the user's store.

set -u

hull=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
dir=${BUILD_DIR:?}/test/systemd
mkdir -p "$dir"
root=$(cd "$dir" && pwd)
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
	printf 'systemd: needs /dev/kvm and /dev/vhost-vsock open to this user\n'
	exit 1
fi
# The image: Debian's trixie-slim with systemd, built by hull itself with
# the network for its one step, and its tree made a directory of the
# user's for the machine inside the vm.
cat > "$root/build.conf" <<'CONF'
(build
  (base "docker.io/library/debian:trixie-slim")
  (steps
    (step
      (name "systemd")
      (run "apt-get -o APT::Sandbox::User=root update && apt-get -o APT::Sandbox::User=root install -y --no-install-recommends systemd systemd-sysv")
      (network true)
      (refresh "30d"))))
CONF
if ! built=$(timeout -k 2 900 "$hull" build -f "$root/build.conf" hull-test/systemd 2>&1); then
	printf 'systemd: the image could not be built:\n%s\n' "$built"
	exit 1
fi
tree=$root/tree
case $tree in
*/test/systemd/tree) chmod -R u+w -- "$tree" 2> /dev/null; rm -rf -- "$tree" ;;
*) printf 'systemd: %s is not this suite'"'"'s tree\n' "$tree"; exit 1 ;;
esac
if ! made=$("$hull" materialize hull-test/systemd "$tree" 2>&1); then
	printf 'systemd: the image could not be made a directory:\n%s\n' "$made"
	exit 1
fi
user=$(id -un)
uid=$(id -u)
gid=$(id -g)

# The guest's script, as its root: cgroup2 where it is not mounted, a
# cgroup the user's with its three files, as a manager delegates one, the
# script's own shell moved into it, and then, as the user, hull's core in
# it running the machine; then the control, the shell moved back to the
# root cgroup and a core of its own there, with no cgroup the user may
# write and no manager to ask. The workload waits, bounded, for PID 1's
# socket before asking it anything.
cat > "$root/run.sh" <<EOF
grep -q ' /sys/fs/cgroup cgroup2 ' /proc/mounts || mount -t cgroup2 none /sys/fs/cgroup
mkdir -p /sys/fs/cgroup/delegated /tmp/run
chown $uid:$gid /sys/fs/cgroup/delegated /sys/fs/cgroup/delegated/cgroup.procs \
	/sys/fs/cgroup/delegated/cgroup.subtree_control /sys/fs/cgroup/delegated/cgroup.threads /tmp/run
chmod 700 /tmp/run
echo \$\$ > /sys/fs/cgroup/delegated/cgroup.procs && echo delegated=ok
as() { setpriv --reuid $uid --regid $gid --init-groups env HOME=/tmp XDG_RUNTIME_DIR=/tmp/run HULL_CORE_IDLE=1 "\$@"; }
cat > /tmp/s.conf <<CONF
(machine (source "dir:$tree") (backend chroot) (mutable overlay) (network none) (init "/sbin/init")
  (command "/bin/sh" "-c" "timeout 30 sh -c 'until test -S /run/systemd/private; do sleep 1; done'; timeout 60 systemctl is-system-running --wait; echo pid1=\\\$(cat /proc/1/comm); echo cgroup=\\\$(cat /proc/1/cgroup)"))
CONF
chmod 644 /tmp/s.conf
echo "== delegated"
as timeout -k 2 120 $hull run -f /tmp/s.conf 2>&1
echo "status=\$?"
echo "== left=\$(cd /sys/fs/cgroup/delegated && ls -d */ 2> /dev/null)"
# cpus and memory with no systemd manager to ask: a cgroup of the machine's
# below the user's own, the shell and the core moved aside for it and back
# after. 200 MB kept by tail under 64M; two busy loops of 3 s under one
# CPU, and, the control, under none.
busy='for i in 1 2; do timeout 3 sh -c "while :; do :; done" & done; wait; times > /dev/shm/busy; tail -1 /dev/shm/busy'
limited() { # NAME LIMITS COMMAND
	printf '(machine (source "dir:$tree") (backend chroot) (mutable overlay) (network none) %s\n  (command "/bin/sh" "-c" "%s"))\n' \
		"\$2" "\$(printf '%s' "\$3" | sed 's/"/\\\\"/g')" > /tmp/l.conf
	chmod 644 /tmp/l.conf
	echo "== \$1"
	as timeout -k 2 60 $hull run -f /tmp/l.conf 2>&1
	echo "status=\$?"
	sleep 1
	echo "== \$1 left=\$(cd /sys/fs/cgroup/delegated && ls -d */ 2> /dev/null) shell=\$(cat /proc/self/cgroup) below=\$(cat /sys/fs/cgroup/delegated/cgroup.subtree_control)"
}
echo "+cpu +memory +pids" > /sys/fs/cgroup/cgroup.subtree_control
limited fits '(memory "64M")' 'head -c 20000000 /dev/zero | tail -c 20000000 | wc -c'
limited exceeds '(memory "64M")' 'head -c 200000000 /dev/zero | tail -c 200000000 | wc -c'
limited onecpu '(cpus 1)' "\$busy"
limited anycpu '' "\$busy"
limited forks '(processes 20)' 'for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25; do sleep 2 & done; wait'
# What the cgroup was given, read while a machine sleeps in it: the one
# above ends at its first refused fork.
limited asks '(processes 20) (cpu_weight 10) (memory "64M")' 'sleep 6' > /tmp/asks.out &
for i in \$(seq 1 75); do
	set -- /sys/fs/cgroup/delegated/hull-[0-9]*
	[ -f "\$1/pids.max" ] && [ "\$(cat "\$1/pids.max")" = 20 ] && break
	sleep 0.2
done
echo "given=\$(cat "\$1/pids.max" "\$1/cpu.weight" "\$1/memory.swap.max" 2>&1 | tr '\n' ' ')"
wait
cat /tmp/asks.out
# Kept, its core killed, taken back by the next and stopped: the next
# core removes the machine's cgroup, which only the first made.
mkdir -p /tmp/run4 && chown $uid:$gid /tmp/run4 && chmod 700 /tmp/run4
cat > /tmp/k.conf <<CONF
(machine (source "dir:$tree") (backend chroot) (mutable overlay) (network none) (init "/sbin/init")
  (hostname "kept") (on_disconnect keep) (command "/bin/sleep" "600"))
CONF
chmod 644 /tmp/k.conf
(as env XDG_RUNTIME_DIR=/tmp/run4 timeout -k 2 60 $hull run -f /tmp/k.conf > /dev/null 2>&1) &
for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
	as env XDG_RUNTIME_DIR=/tmp/run4 $hull ps 2> /dev/null | grep -q '^kept .*running' && break
	sleep 1
done
kill -KILL \$(head -1 /tmp/run4/hull/core.lock)
sleep 2
echo "== kept"
as env XDG_RUNTIME_DIR=/tmp/run4 $hull ps 2>&1 | grep '^kept'
echo "keptcgroups=\$(cd /sys/fs/cgroup/delegated && ls -d hull-*/ 2> /dev/null | wc -l)"
as env XDG_RUNTIME_DIR=/tmp/run4 timeout -k 2 60 $hull stop --timeout 30 kept 2>&1
echo "status=\$?"
sleep 2
echo "== keptleft=\$(cd /sys/fs/cgroup/delegated && ls -d */ 2> /dev/null)"
echo \$\$ > /sys/fs/cgroup/cgroup.procs
mkdir -p /tmp/run2 && chown $uid:$gid /tmp/run2 && chmod 700 /tmp/run2
echo "== undelegated"
as env XDG_RUNTIME_DIR=/tmp/run2 timeout -k 2 120 $hull run -f /tmp/s.conf 2>&1
echo "status=\$?"
EOF

printf '(machine (source "dir:/") (backend vm) (mutable overlay) (network none) (memory "2G") (cpus 2) (command "/bin/sh" "%s/run.sh"))\n' \
	"$root" > "$root/vm.conf"
out=$(cd / && timeout -k 2 300 "$hull" run -f "$root/vm.conf" 2>&1 < /dev/null)
got=$?

cases=$((cases + 1))
[ "$got" = 0 ] && printf '%s\n' "$out" | grep -qx 'delegated=ok' ||
	fail "the guest did not delegate a cgroup to the user" "exit $got
$out"
# systemd as PID 1 in the machine, in a cgroup namespace whose root is the
# machine's own cgroup, made below the delegated one: its own init.scope
# made there, and the system up, if degraded, as a container's often is.
cases=$((cases + 1))
delegated=$(printf '%s\n' "$out" | sed -n '/^== delegated/,/^status=/p')
printf '%s\n' "$delegated" | grep -qx 'pid1=systemd' &&
	printf '%s\n' "$delegated" | grep -qx 'cgroup=0::/init.scope' &&
	printf '%s\n' "$delegated" | grep -Eqx '(running|degraded)' &&
	printf '%s\n' "$delegated" | grep -qx 'status=0' ||
	fail "systemd did not come up as the machine's init in a delegated cgroup" "$out"
# And the machine's cgroup gone with it, its children too; one systemd
# made in the core's own cgroup, the machine given none of its own, would
# be left here.
cases=$((cases + 1))
printf '%s\n' "$out" | grep -qx '== left=' ||
	fail "the machine's cgroup was left" "$out"
# A kept machine taken back by a later core, its cgroup removed by that
# core when the machine is stopped.
cases=$((cases + 1))
kept=$(printf '%s\n' "$out" | sed -n '/^== kept$/,/^status=/p')
printf '%s\n' "$kept" | grep -q '^kept .*running' &&
	printf '%s\n' "$kept" | grep -qx 'keptcgroups=1' &&
	printf '%s\n' "$out" | grep -qx '== keptleft=' ||
	fail "a kept systemd machine's cgroup was left when a later core stopped it" "$out"
# The limits hold, and the cgroup is as it was found after each.
part() { printf '%s\n' "$out" | sed -n "/^== $1\$/,/^== $1 left=/p"; }
cases=$((cases + 1))
part fits | grep -qx '20000000' && part fits | grep -qx 'status=0' ||
	fail "a machine within its memory did not run in a cgroup of the user's" "$out"
cases=$((cases + 1))
part exceeds | grep -qx 'status=[0-9]*' && ! part exceeds | grep -qx '200000000' ||
	fail "a machine past its memory was not stopped" "$out"
# And says which limit it was, as the killed program does not.
cases=$((cases + 1))
part exceeds | grep -q 'hull: 1 process killed at the machine.s (memory ...), 67108864 bytes' &&
	! part fits | grep -q 'killed at the machine' ||
	fail "a machine was not told it met its memory's limit, or was without meeting it" "$out"
cases=$((cases + 1))
part forks | grep -Eq 'hull: [0-9]+ forks? refused at the machine.s \(processes 20\)' &&
	printf '%s\n' "$out" | grep -q '^given=20 10 0 ' ||
	fail "processes, cpu_weight and no swap were not the cgroup's, or not said" "$out"
# times' last line is the children's, user then system: 0m3.01s 0m0.00s.
busy_of() { part "$1" | sed -n 's/^0m\([0-9]*\)\.[0-9]*s .*/\1/p' | tail -1; }
cases=$((cases + 1))
[ "$(busy_of onecpu)" -le 3 ] 2> /dev/null && [ "$(busy_of anycpu)" -ge 5 ] 2> /dev/null ||
	fail "two loops of 3 s took $(busy_of onecpu) s of one CPU and $(busy_of anycpu) s of any" "$out"
cases=$((cases + 1))
[ "$(printf '%s\n' "$out" | grep -cx '== [a-z]* left= shell=0::/delegated below=')" = 6 ] ||
	fail "the user's cgroup was not put back as it was after a machine with limits" "$out"
# The control: with no cgroup the user may write, systemd never comes up
# -- as PID 1 it gives up, ending the machine -- which is what the
# delegation buys.
cases=$((cases + 1))
undelegated=$(printf '%s\n' "$out" | sed -n '/^== undelegated/,/^status=/p')
printf '%s\n' "$undelegated" | grep -q '^status=' &&
	! printf '%s\n' "$undelegated" | grep -qx 'status=0' &&
	! printf '%s\n' "$undelegated" | grep -Eqx '(running|degraded)' &&
	! printf '%s\n' "$undelegated" | grep -qx 'cgroup=0::/init.scope' ||
	fail "systemd came up with no cgroup delegated: the delegated case proves nothing" "$out"

case $tree in
*/test/systemd/tree) chmod -R u+w -- "$tree" 2> /dev/null; rm -rf -- "$tree" ;;
esac

printf 'systemd: %u cases, %u failed\n' "$cases" "$failures"
[ "$failures" -eq 0 ]
