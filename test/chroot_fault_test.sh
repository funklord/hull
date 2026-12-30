#!/bin/sh
# chroot_fault_test.sh -- the chroot engine against what goes wrong: a
# workload that leaves something running, a host that gives no namespace, a
# kept upper another run wrote, more machines taken back than were thought
# of. In $BUILD_DIR/test/chroot-faults, with a core, a runtime directory and
# a store of its own, all of which go at its end.
#
# Its arguments are build/hull and test/probe.c's program. Every command
# runs under `timeout`, its loops are over fixed counts, and what it starts
# sleeps or writes for a time it was given; its cores and the machines'
# inits are killed by pid at its end, however it ends.

set -u

hull=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
probe=$2
dir=${BUILD_DIR:?}/test/chroot-faults
case $dir in
*/test/chroot-faults) ;;
*) echo "chroot_fault_test: $dir is not a test/chroot-faults directory" >&2; exit 2 ;;
esac
rm -rf "${dir:?}"
mkdir -p "$dir/run" "$dir/data" "$dir/rootfs/proc" "$dir/rootfs/etc"
root=$(cd "$dir" && pwd)
chmod 700 "$root/run"
chmod g-s "$root" "$root/rootfs" "$root/rootfs/proc" "$root/rootfs/etc"
cp "$probe" "$root/rootfs/probe"
chgrp -R "$(id -g)" "$root/rootfs"
XDG_DATA_HOME=$root/data
XDG_RUNTIME_DIR=$root/run
DOCKER_HOST=unix://$root/run/no-docker.sock
HULL_CORE_IDLE=2
export XDG_DATA_HOME XDG_RUNTIME_DIR DOCKER_HOST HULL_CORE_IDLE
cases=0
failures=0

# core_pid: the pid of the core at the runtime directory's socket, or 0.
core_pid() {
	python3 -I - "$XDG_RUNTIME_DIR" <<'PY'
import os, socket, struct, sys
try:
    at = os.open(sys.argv[1] + "/hull", os.O_RDONLY | os.O_DIRECTORY)
    s = socket.socket(socket.AF_UNIX)
    s.connect("/proc/self/fd/%d/core.sock" % at)
    print(struct.unpack("3i", s.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))[0])
except OSError:
    print(0)
PY
}

# is_hull PID: that it is a process of this hull, a core or an init.
is_hull() {
	[ "$1" -gt 1 ] 2> /dev/null && [ "$(readlink "/proc/$1/exe")" = "$hull" ]
}

inits=
finish() {
	pid=$(core_pid)
	is_hull "$pid" && kill -KILL "$pid"
	for pid in $inits; do
		is_hull "$pid" && kill -KILL "$pid"
	done
}
trap finish EXIT

fail() {
	failures=$((failures + 1))
	printf 'FAIL: %s\n' "$1"
	printf '%s\n' "$2" | head -20 | cut -c 1-300 | sed 's/^/    /'
}

# --- something left running ----------------------------------------------------

# A workload that ends and leaves a child writing without a pause ended
# only with the child, however long that went on.
cases=$((cases + 1))
printf '(machine (source "dir:%s") (backend chroot) (network none) (command "/probe" %s))\n' "$root/rootfs" \
	'"chatter" "40" "chatter" "40" "chatter" "40" "sleep" "1" "say" "said" "exit" "3"' > "$root/chatty.conf"
began=$(date +%s)
said=$( (cd / && timeout -k 2 60 "$hull" run -f "$root/chatty.conf"; echo "exited $?") 2>&1 |
	grep -aEo 'said|exited [0-9]+' | tr '\n' ' ')
took=$(($(date +%s) - began))
[ "$said" = 'said exited 3 ' ] && [ "$took" -lt 30 ] ||
	fail "a machine whose workload left something writing: $took s" "$said"

# --- its own end ---------------------------------------------------------------

finish
trap - EXIT
sleep 1
rm -rf "${dir:?}"
cases=$((cases + 1))
[ ! -e "$dir" ] || fail "the test's own directory could not be removed" ""
printf 'chroot faults: %d cases, %d failed\n' "$cases" "$failures"
[ "$failures" = 0 ]
