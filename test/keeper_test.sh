#!/bin/sh
# keeper_test.sh HULL: debian/hull.init and `hull keeper` (cli/keeper.c,
# project.md section 4.10), under names of its own beside an installed one:
# a core started in the user's cgroup, a machine's limits held there, a
# keeper restarted under a running machine, a stop that leaves nothing, and
# who it refuses. Wants sudo without a password, cgroup v2 and no systemd,
# and is skipped, saying so, without them. Everything it starts ends by
# itself or is stopped by the trap.
set -u
hull=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
root=$(cd "$(dirname "$0")/.." && pwd)
cases=0
failures=0
if ! sudo -n true 2> /dev/null || [ ! -e /sys/fs/cgroup/cgroup.controllers ] || [ -d /run/systemd/system ] ||
   [ "$(id -u)" = 0 ]; then
	echo "keeper_test: skipped: it wants a user with sudo without a password, cgroup v2 and no systemd"
	exit 0
fi
id=$(id -u)
name=hull-test-$$
group=/sys/fs/cgroup/$name-$id
dir=$(mktemp -d "${TMPDIR:-/tmp}/hull-keeper.XXXXXX") || exit 1
export XDG_RUNTIME_DIR="$dir/run" HULL_CORE_IDLE=1 HULL_KEEPER="/run/$name/$id/keeper.sock"
mkdir "$dir/run"
id -un > "$dir/users"
sed -e "s#^program=.*#program=$hull#; s#^users=.*#users=$dir/users#; s#^run=.*#run=/run/$name#; s#^groups=.*#groups=\$top/$name#" \
	"$root/debian/hull.init" > "$dir/init"

clean() {
	trap - EXIT
	sudo -n sh "$dir/init" stop
	tries=0
	while pgrep -u "$id" -f "^$hull core|^hull core" > "$dir/cores" && [ "$tries" -lt 50 ] &&
	      grep -qs "$name" $(sed 's#.*#/proc/&/cgroup#' "$dir/cores"); do
		sleep 0.2
		tries=$((tries + 1))
	done
	sudo -n find "$group" -depth -type d -exec rmdir {} + 2> /dev/null
	sudo -n rm -rf "/run/${name:?}"
	rm -rf "${dir:?}"
}
trap clean EXIT
trap 'exit 1' INT TERM

fail() {
	failures=$((failures + 1))
	printf 'FAIL: %s\n' "$1"
	printf '%s\n' "$2" | sed 's/^/    /'
}
check() { # WHAT TEXT PATTERN
	cases=$((cases + 1))
	printf '%s\n' "$2" | grep -Eq -- "$3" || fail "$1" "$2"
}
conf() { # NAME LIMITS SCRIPT
	printf '(machine (source "dir:/") (hostname "%s") (network none) (security (readonly_root true)) %s (scratch (size "32M") (paths "/tmp")) (command "/bin/sh" "-c" "%s"))\n' \
		"$1" "$2" "$3" > "$dir/$1.conf"
}
run() { timeout 30 "$hull" run -f "$dir/$1.conf" 2>&1; }
log() { sudo -n cat "/run/$name/$id.log"; }

conf where '(memory "64M") (processes 20) (cpus 2)' 'cat /proc/self/cgroup'
conf eats '(memory "64M")' 'head -c 200000000 /dev/zero | tail -c 200000000 > /dev/null; echo past'
conf slow '(memory "64M")' 'sleep 4; echo went on'

out=$(sudo -n sh "$dir/init" start 2>&1; echo "status $?"; sudo -n sh "$dir/init" start 2>&1; echo "again $?"; sh "$dir/init" status)
check "the service starts" "$out" '^status 0$'
check "and started again is as it was" "$out" '^again 0$'
check "and says whose keeper runs" "$out" "^hull: $(id -un): keeper [0-9]+, weight 100, cpus none guaranteed at most, memory 0\$"
check "doctor finds it" "$(timeout 30 "$hull" doctor 2> /dev/null)" "memory limits: cgroup v2, the core started in the user's own"
check "a machine is below the user's cgroup" "$(run where)" "^0::/$name-$id/core-[0-9]+/hull-[0-9]+\$"
check "its memory is held to" "$(run eats)" "killed at the machine's \\(memory"

run slow > "$dir/slow.out" &
slow=$!
tries=0
until ls -d "$group"/core-*/hull-[0-9]* > /dev/null 2>&1 || [ "$tries" -ge 100 ]; do
	tries=$((tries + 1))
	sleep 0.1
done
sleep 0.5
sudo -n sh "$dir/init" restart
wait $slow
check "a machine goes on under a keeper started anew" "$(cat "$dir/slow.out")" '^went on$'
sleep 3
check "whose cores get cgroups no other had" "$(run where)" "^0::/$name-$id/core-[2-9]/"
sleep 3
left=$(find "$group" -mindepth 1 -type d)
check "an ended core's cgroup goes, an earlier keeper's too" "$left" "^$group/keeper\$"
check "and nothing else is there" "$(printf '%s\n' "$left" | wc -l)" '^1$'

# A weight against the host's sessions and services: root's file, taken up by a
# start with the keeper left as it is, and by nobody else's hand.
keeper=$(pgrep -o -u "$id" -xf "$hull keeper /run/$name/$id")
weigh() { # LINE'S-REST: the users file so, and what the service makes of it
	printf '%s %s\n' "$(id -un)" "$1" > "$dir/users"
	sudo -n sh "$dir/init" start 2>&1
	echo "status $? weight $(cat "$group/cpu.weight")"
}
check "a weight is taken up" "$(weigh 10)" '^status 0 weight 10$'
check "under the keeper there was" "$(sh "$dir/init" status)" "keeper $keeper, weight 10,"
check "beside the sessions', not below a cgroup of hull's" "$(cat "/proc/$keeper/cgroup")" "^0::/$name-$id/keeper\$"
check "and is not the user's to raise" "$( (echo 100 > "$group/cpu.weight") 2>&1; cat "$group/cpu.weight")" '^10$'
check "a comment may follow it" "$(weigh '20 # yields')" '^status 0 weight 20$'
for bad in 0 10001 ten -5 99999999999999999999; do
	out=$(weigh "$bad")
	check "$bad is no weight" "$out" "weight is from 1 to 10000, not $bad: 100 is used"
	check "$bad fails the start, and weighs 100" "$out" '^status 1 weight 100$'
done
weigh 10 > /dev/null
check "none is the host's 100 again" "$(weigh '')" '^status 0 weight 100$'

# What the user's machines may be guaranteed: a ceiling of root's, two
# CPUs of one core or two, and 64M, which takes nothing from anybody; a
# machine keeping 32M of it while it runs, the core's the sum, and nothing
# after; more than the ceiling refused, and more than 8 CPUs.
conf kept '(guaranteed (memory "32M"))' 'sleep 3; echo kept'
conf greedy '(guaranteed (memory "128M"))' 'echo kept'
check "a ceiling is taken up" \
	"$( (weigh 'cpus=2 memory=64M'; cat "$group/cpuset.cpus.exclusive" "$group/memory.min") 2>&1 | tr '\n' ' ')" \
	'^status 0 weight 100 [0-9]+[,-][0-9]+ 67108864 $'
check "and said" "$(sh "$dir/init" status)" "keeper $keeper, weight 100, cpus [0-9]+[,-][0-9]+ guaranteed at most, memory 67108864\$"
check "taking no CPU from anybody" "$(cat /sys/fs/cgroup/cpuset.cpus.effective)" "^0-$(($(nproc --all) - 1))\$"
check "and is not the user's to raise" "$( (echo 1G > "$group/memory.min") 2>&1; cat "$group/memory.min")" '^67108864$'
run kept > "$dir/kept.out" &
kept=$!
tries=0
until ls -d "$group"/core-*/hull-[0-9]* > /dev/null 2>&1 || [ "$tries" -ge 100 ]; do
	tries=$((tries + 1))
	sleep 0.1
done
sleep 0.5
check "a machine keeps its memory" "$(for at in "$group"/core-*/hull-[0-9]*; do cat "$at/memory.min" "${at%/*}/memory.min"; done 2> /dev/null | tr '\n' ' ')" '^33554432 33554432 $'
wait $kept
check "and runs" "$(cat "$dir/kept.out")" '^kept$'
check "and gives it back" "$( (echo 0; cat "$group"/core-*/memory.min) 2> /dev/null | sort -u)" '^0$'
check "more than the ceiling is refused" "$(run greedy)" 'would keep 128 MiB together, and /etc/hull/users gives them 64 MiB'
check "and more than 8 CPUs" "$(weigh 'cpus=10')" 'cpus=10 is more than the 8 a user may be guaranteed'
check "or none of whole cores" "$(weigh '10 cpus=3 memory=1x')" 'memory=1x is not a size'
check "with a weight before it" "$(cat "$group/cpu.weight")" '^10$'
check "none is no ceiling again" "$( (weigh ''; cat "$group/cpuset.cpus.exclusive" "$group/memory.min") | tr '\n' ' ')" \
	'^status 0 weight 100  0 $'

# From inside a machine that sees the socket, the user's own uid: refused,
# as that core would be outside the machine.
mkdir "$dir/in"
cp "$dir/where.conf" "$dir/in"
printf '(machine (source "dir:/") (hostname "inside") (network none) (security (readonly_root true)) (volumes (volume (host "%s") (guest "/mnt") (mode rw))) (env (HULL_KEEPER "%s") (XDG_RUNTIME_DIR "/mnt")) (command "/bin/sh" "-c" "timeout 5 %s run -f /mnt/where.conf; :"))\n' \
	"$dir/in" "$HULL_KEEPER" "$hull" > "$dir/inside.conf"
run inside > /dev/null
check "a process in a machine is refused" "$(log)" 'left to its asker: it is in namespaces of its own'
sleep 3
(ulimit -c 0; ulimit -Sn 64; run where > /dev/null)
check "lower limits are the asker's" "$(log | tail -n 1)" 'info: core [0-9]+ started'
HULL_KEEPER='' XDG_RUNTIME_DIR="$dir/in" run where > "$dir/none.out"
check "with no keeper a limit is refused as before" "$(cat "$dir/none.out")" 'nor a cgroup of hull.s own'
out=$(sudo -n sh "$dir/init" stop 2>&1; echo "status $?"; sh "$dir/init" status)
check "it stops" "$out" '^status 0$'
check "and says so" "$out" 'no keeper$'
: > "$dir/users"
check "nobody named, it does nothing" "$(sudo -n sh "$dir/init" start 2>&1; echo "status $?"; sh "$dir/init" status)" 'names nobody$'
echo "keeper_test: $cases cases, $failures failed"
[ "$failures" = 0 ]
