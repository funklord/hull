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

# run STATUS PATTERN NAME ENTRIES: a chroot machine NAME of the rootfs run
# to its end, exiting STATUS, a line of its output matching PATTERN.
run() {
	cases=$((cases + 1))
	printf '(machine (source "dir:%s") (backend chroot) (hostname "%s") %s)\n' "$root/rootfs" "$3" "$4" \
		> "$root/$3.conf"
out=$(cd / && timeout -k 2 60 "$hull" run -f "$root/$3.conf" 2>&1)
	got=$?
	if [ "$got" != "$1" ]; then
		fail "$3 exited $got, wanted $1" "$out"
	elif ! printf '%s\n' "$out" | grep -Eq -- "$2"; then
		fail "$3: no line matches /$2/" "$out"
	fi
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

# --- a host that gives no namespace ---------------------------------------------

# In a user namespace that allows one more below it, which the core's own
# is: a machine's cannot be made, and each one tried left the core seven
# descriptors fewer, until it could take no connection.
cat > "$root/refused.sh" <<'SH'
set -u
hull=$1; conf=$2
"$hull" run -f "$conf"
"$hull" ps > /dev/null
at() { ls "/proc/$1/fd" | wc -l; }
core=0
for each in /proc/[0-9]*; do
	[ "$(readlink "$each/exe")" = "$hull" ] && [ "$(tr '\0' ' ' < "$each/cmdline" | cut -d ' ' -f 2)" = core ] &&
		tr '\0' '\n' < "$each/environ" | grep -qx "XDG_RUNTIME_DIR=$XDG_RUNTIME_DIR" && core=${each#/proc/}
done
[ "$core" -gt 0 ] || { echo "no core"; exit 2; }
before=$(at "$core")
for i in 1 2 3 4 5 6; do "$hull" run -f "$conf" > /dev/null 2>&1; done
"$hull" ps > /dev/null
# The last connection's end may take the core a moment.
for i in 1 2 3 4 5 6 7 8 9 10; do
	grown=$(($(at "$core") - before))
	[ "$grown" -le 0 ] && grown=0 && break
	sleep 0.5
done
echo "grown $grown"
kill "$core"
SH
if unshare -Ur sh -c 'echo 1 > /proc/sys/user/max_user_namespaces' 2> /dev/null; then
	mkdir -p "$root/run/refused"
	chmod 700 "$root/run/refused"
	printf '(machine (source "dir:%s") (backend chroot) (network none) (stdin true) (command "/probe" "say" "ran"))\n' \
		"$root/rootfs" > "$root/refused.conf"
	said=$(cd / && XDG_RUNTIME_DIR=$root/run/refused HULL_CORE_IDLE=30 timeout -k 2 60 unshare -Ur sh -c '
		echo 1 > /proc/sys/user/max_user_namespaces
		exec unshare -U --map-user="$1" --map-group="$2" sh "$3" "$4" "$5"' - "$(id -u)" "$(id -g)" \
		"$root/refused.sh" "$hull" "$root/refused.conf" 2>&1)
	cases=$((cases + 1))
	case $said in
	*namespaces*'grown 0'*) ;;
	*) fail "a machine the host gives no namespaces" "$said" ;;
	esac
else
	echo "chroot faults: SKIPPED: this host lets no user namespace set its limit" >&2
fi

# --- a kept upper another run wrote ---------------------------------------------

# What a machine may leave in its (upper ...): a link where the tree has a
# directory. The next run made what the machine is to have there, a volume's
# place or its /etc/hosts, through it, in the user's own directory.
mkdir -p "$root/outside" "$root/upper" "$root/volume"
chmod g-s "$root/upper" "$root/volume"
chgrp "$(id -g)" "$root/upper" "$root/volume"
ln -s "$root/outside" "$root/upper/etc"
run 125 'volume /etc/deep/place' upper "(mutable overlay) (network none) (upper \"$root/upper\")
	(volumes (volume (host \"$root/volume\") (guest \"/etc/deep/place\"))) (command \"/probe\" \"say\" \"ran\")"
cases=$((cases + 1))
[ -z "$(ls -A "$root/outside")" ] ||
	fail "a kept upper's link was followed out of the machine" "$(find "$root/outside")"

# --- many machines taken back ----------------------------------------------------

# Eighteen kept machines, their core killed: the next takes them back, and
# at the first machine of its own cleared away the directories of those
# past the sixteenth, so that the core after it could not reach them.
running() { # how many of the kept are running
	"$hull" ps 2> /dev/null | grep -c '^many[0-9]* .*running$'
}
end_core() {
	pid=$(core_pid)
	is_hull "$pid" && kill -KILL "$pid"
	for i in 1 2 3 4 5 6 7 8 9 10; do
		[ -d "/proc/$pid" ] || break
		sleep 0.2
	done
}
HULL_CORE_IDLE=60
n=0
while [ "$n" -lt 18 ]; do
	n=$((n + 1))
	printf '(machine (source "dir:%s") (backend chroot) (hostname "many%d") (network none) (on_disconnect keep) (command "/probe" "sleep" "300"))\n' \
		"$root/rootfs" "$n" > "$root/many$n.conf"
	(cd / && exec timeout 100 "$hull" run -f "$root/many$n.conf" > /dev/null 2>&1) &
done
tries=0
while [ "$(running)" != 18 ] && [ "$tries" -lt 80 ]; do
	tries=$((tries + 1))
	sleep 0.5
done
inits=$(grep -aho 'pid [0-9]*' -r "$root/run/hull/machines" | cut -d ' ' -f 2)
cases=$((cases + 1))
[ "$(echo "$inits" | wc -l)" = 18 ] || fail "not eighteen inits to end" "$inits"
cases=$((cases + 1))
[ "$(running)" = 18 ] || fail "eighteen kept machines did not start" "$("$hull" ps 2>&1)"
end_core
cases=$((cases + 1))
[ "$(running)" = 18 ] || fail "the next core did not take back all eighteen" "$("$hull" ps 2>&1)"
# One with a directory of its own, as a name for itself in /etc/hosts wants.
run 0 '^said$' one '(mutable overlay) (command "/probe" "say" "said")'
end_core
cases=$((cases + 1))
[ "$(running)" = 18 ] || fail "the core after that did not take back all eighteen" "$("$hull" ps 2>&1)"

# --- a tree's /etc/hosts that is not a file of the tree ------------------------

# The core reads it, to write the machine's own from: a link in a tree from
# a stranger named a file of the host's, and the machine was given it, and a
# fifo held the core for good.
echo '192.0.2.7 the-hosts-own-secret' > "$root/outside-hosts"
hosts='(mutable overlay) (hostname "named") (hosts "other:192.0.2.9") (network none)'
machine_hosts() {
	cases=$((cases + 1))
	printf '(machine (source "dir:%s") (backend chroot) %s (command "/probe" "read" "/etc/hosts"))\n' \
		"$root/rootfs" "$hosts" > "$root/hosts.conf"
	out=$(cd / && timeout -k 2 30 "$hull" run -f "$root/hosts.conf" 2>&1)
	case $out in
	*"$2"*) ;;
	*) fail "$1" "$out" ;;
	esac
}
ln -s "$root/outside-hosts" "$root/rootfs/etc/hosts"
machine_hosts "a tree whose /etc/hosts is a link out of it" 'read=127.0.0.1'
rm "$root/rootfs/etc/hosts"
echo '192.0.2.8 of-the-tree' > "$root/rootfs/etc/hosts.real"
ln -s /etc/hosts.real "$root/rootfs/etc/hosts"
machine_hosts "a tree whose /etc/hosts is a link within it" 'read=192.0.2.8 of-the-tree'
rm "$root/rootfs/etc/hosts" "$root/rootfs/etc/hosts.real"
mkfifo "$root/rootfs/etc/hosts"
machine_hosts "a tree whose /etc/hosts is a fifo, which none can go over" 'which is not a file'
rm "$root/rootfs/etc/hosts"

# --- its own end ---------------------------------------------------------------

finish
trap - EXIT
wait
sleep 1
for pid in $inits; do
	is_hull "$pid" && fail "a kept machine's init was left running" "$pid"
done
rm -rf "${dir:?}"
cases=$((cases + 1))
[ ! -e "$dir" ] || fail "the test's own directory could not be removed" ""
printf 'chroot faults: %d cases, %d failed\n' "$cases" "$failures"
[ "$failures" = 0 ]
