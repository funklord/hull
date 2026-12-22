#!/bin/sh
# quiet_test.sh -- what (guaranteed ...) is for, measured (project.md
# section 4.10, Cores and memory a machine is guaranteed): two chroot
# machines, each running the probe's bench, 2 workers for 10 s -- units of
# fixed work a second, and how late a 1 ms sleep wakes -- on a quiet host
# and under three loads (below). A is guaranteed 2 CPUs and 256M; B has
# the time of 2 CPUs (cpus 2) and nothing guaranteed. Under each, A must
# keep 85% of its quiet work and wake within a millisecond at the 99th
# percentile; at least one must cost B 15% of its work or put its wakes
# 500 us late at the 99th, or no load was one.
#
# Not in `make check`: it needs a host whose /etc/hull/users gives the user
# cpus=2 or more, hull-root setuid and listing them (`USER *
# guaranteed.cpus`), and it loads every CPU of the host for about 90 s; `make
# check-quiet` runs it, on a host where that is agreed. Skipped, saying so,
# where the ceiling is not there. The spinners are the probe's `spin`,
# each bounded by its CPU time and a `timeout`; the machines by `timeout`.

set -u

hull=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
probe=$(cd "$(dirname "$2")" && pwd)/$(basename "$2")
dir=${BUILD_DIR:?}/test/quiet
case $dir in
*/test/quiet) rm -rf -- "$dir" ;;
esac
mkdir -p "$dir/run"
dir=$(cd "$dir" && pwd)
XDG_RUNTIME_DIR=$dir/run
export XDG_RUNTIME_DIR
export HULL_CORE_IDLE=2
chmod 700 "$XDG_RUNTIME_DIR"
# The quiet pool: (guaranteed true), its budget the user's ceiling.
mkdir -p "$dir/config/hull"
printf '(pools (quiet (guaranteed true)))\n' > "$dir/config/hull/pools.conf"
XDG_CONFIG_HOME=$dir/config
export XDG_CONFIG_HOME
cases=0
failures=0

fail() {
	failures=$((failures + 1))
	printf 'FAIL: %s\n' "$1"
	printf '%s\n' "$2" | sed 's/^/    /'
}

own=/sys/fs/cgroup/hull-$(id -u)
ceiling=$(cat "$own/cpuset.cpus.exclusive" 2> /dev/null)
if [ -z "$ceiling" ] || ! grep -qs "^$(id -un) \* guaranteed.cpus" /etc/hull/root.conf; then
	printf 'quiet: skipped: this host gives %s no CPUs to guarantee (cpus=N in /etc/hull/users, and %s * guaranteed.cpus in /etc/hull/root.conf)\n' \
		"$(id -un)" "$(id -un)"
	exit 0
fi

conf() { # NAME LIMITS: each its own name, as a file's machine is its directory's
	printf '(machine (source "dir:/") (backend chroot) (hostname "%s") (network none) (security (readonly_root true)) %s (command "%s" "bench" "10" "2"))\n' \
		"$1" "$2" "$probe" > "$dir/$1.conf"
}
conf a '(pool "quiet") (guaranteed (cpus 2) (memory "256M"))'
conf b '(cpus 2)'

bench() { # NAME: its bench line, or the run's whole output
	out=$(cd / && timeout -k 2 60 "$hull" run -f "$dir/$1.conf" 2>&1)
	printf '%s\n' "$out" | grep '^bench=' || printf '%s\n' "$out"
}
# The load profiles, each 14 s at most, outside the machine measured:
# spin, every host CPU busy outside hull, in one cgroup; crowd, 16 machines
# of the user's own beside it spinning 2 each, as a busy test host's
# neighbours are; memory, every CPU copying 64 MiB back and forth, which
# no share of CPU time keeps off the memory bus.
for i in $(seq 1 16); do
	printf '(machine (source "dir:/") (backend chroot) (hostname "n%s") (network none) (security (readonly_root true)) (command "/bin/sh" "-c" "%s spin 13000 & %s spin 13000; wait"))\n' \
		"$i" "$probe" "$probe" > "$dir/n$i.conf"
done
load() { # PROFILE NAME: NAME's bench under that load
	pids=""
	case $1 in
	spin | memory)
		for i in $(seq 1 "$(nproc)"); do
			if [ "$1" = spin ]; then
				timeout -k 1 14 "$probe" spin 13000 > /dev/null 2>&1 &
			else
				timeout -k 1 14 "$probe" stream 13000 > /dev/null 2>&1 &
			fi
			pids="$pids $!"
		done
		;;
	crowd)
		for i in $(seq 1 16); do
			(cd / && timeout -k 2 16 "$hull" run -f "$dir/n$i.conf" > /dev/null 2>&1) &
			pids="$pids $!"
		done
		;;
	esac
	sleep 2
	bench "$2"
	# shellcheck disable=SC2086 # the loads, each its own word
	kill $pids 2> /dev/null
	wait
	sleep 1
}
work() { sed -n 's/^bench=work \([0-9]*\)\/s.*/\1/p'; }
p99() { sed -n 's/.* p99 \([0-9]*\) us.*/\1/p'; }

aq=$(bench a)
bq=$(bench b)
w_aq=$(printf '%s\n' "$aq" | work)
w_bq=$(printf '%s\n' "$bq" | work)
printf 'quiet: quiet   A %s\nquiet: quiet   B %s\n' "$aq" "$bq"
cases=$((cases + 1))
[ -n "$w_aq" ] && [ -n "$w_bq" ] || fail "a machine did not run its bench on a quiet host" "A: $aq
B: $bq"
hurt=0
for profile in spin crowd memory; do
	al=$(load $profile a)
	bl=$(load $profile b)
	printf 'quiet: %-7s A %s\nquiet: %-7s B %s\n' "$profile" "$al" "$profile" "$bl"
	said="quiet: A $aq, B $bq
$profile: A $al, B $bl"
	w_al=$(printf '%s\n' "$al" | work)
	w_bl=$(printf '%s\n' "$bl" | work)
	p_al=$(printf '%s\n' "$al" | p99)
	p_bl=$(printf '%s\n' "$bl" | p99)
	{ [ -n "$w_bl" ] && [ -n "$w_bq" ] && [ $((w_bl * 100)) -lt $((w_bq * 85)) ]; } ||
		{ [ -n "$p_bl" ] && [ "$p_bl" -ge 500 ]; } && hurt=$((hurt + 1))
	cases=$((cases + 1))
	[ -n "$w_aq" ] && [ -n "$w_al" ] && [ $((w_al * 100)) -ge $((w_aq * 85)) ] ||
		fail "under $profile the guaranteed machine lost more than 15% of its work" "$said"
	cases=$((cases + 1))
	[ -n "$p_al" ] && [ "$p_al" -lt 1000 ] ||
		fail "under $profile the guaranteed machine's wakes were a millisecond late or more" "$said"
done
# The pool: a run asking no guaranteed CPUs refused there; two asking
# the whole ceiling each, started together, one after the other, the
# second waiting for the first's CPUs and given the same.
whole=$(printf '%s\n' "$ceiling" | tr ',' '\n' | awk -F- '{ n += ($2 == "" ? 1 : $2 - $1 + 1) } END { print n }')
printf '(machine (source "dir:/") (backend chroot) (hostname "plain") (network none) (pool "quiet") (command "/bin/true"))\n' > "$dir/plain.conf"
for n in 1 2; do
	printf '(machine (source "dir:/") (backend chroot) (hostname "w%s") (network none) (security (readonly_root true)) (pool "quiet") (guaranteed (cpus %s)) (command "/bin/sh" "-c" "date +start=%%s; grep Cpus_allowed_list /proc/self/status; sleep 3; date +end=%%s"))\n' \
		"$n" "$whole" > "$dir/w$n.conf"
done
plain=$(cd / && timeout -k 2 30 "$hull" run -f "$dir/plain.conf" 2>&1; echo "status=$?")
(cd / && timeout -k 2 40 "$hull" run --wait 30s -f "$dir/w1.conf" > "$dir/w1.out" 2>&1) &
first=$!
sleep 0.5
(cd / && timeout -k 2 40 "$hull" run --wait 30s -f "$dir/w2.conf" > "$dir/w2.out" 2>&1) &
second=$!
wait $first $second
w1=$(grep -v 'machine on' "$dir/w1.out")
w2=$(grep -v 'machine on' "$dir/w2.out")
printf 'quiet: pool, %s CPUs each: w1 %s / w2 %s\n' "$whole" "$(printf '%s' "$w1" | tr '\n' ' ')" "$(printf '%s' "$w2" | tr '\n' ' ')"
cases=$((cases + 1))
printf '%s\n' "$plain" | grep -q 'pool quiet is guaranteed' && printf '%s\n' "$plain" | grep -qx 'status=125' ||
	fail "a run asking no guaranteed CPUs was let into the quiet pool" "$plain"
cases=$((cases + 1))
end1=$(printf '%s\n' "$w1" | sed -n 's/^end=//p')
start2=$(printf '%s\n' "$w2" | sed -n 's/^start=//p')
[ -n "$end1" ] && [ -n "$start2" ] && [ "$start2" -ge "$end1" ] &&
	printf '%s\n' "$w2" | grep -q 'waiting for a slot of pool quiet' &&
	[ "$(printf '%s\n' "$w1" | grep Cpus_allowed)" = "$(printf '%s\n' "$w2" | grep Cpus_allowed)" ] ||
	fail "two runs asking the whole ceiling did not run one after the other on its CPUs" "w1: $w1
w2: $w2"
# The control: a load that costs the unguaranteed machine nothing showed
# nothing of the guarantee. The kernel's share between cgroups keeps most
# of B's work under these loads; what they take is its wakes' lateness.
cases=$((cases + 1))
[ "$hurt" -ge 1 ] || fail "no profile cost the unguaranteed machine 15% of its work or put its wakes 500 us late, so none measured anything" \
	"$(printf 'quiet: B %s quiet' "$bq")"

case $dir in
*/test/quiet) rm -rf -- "$dir" ;;
esac
printf 'quiet: %u cases, %u failed\n' "$cases" "$failures"
[ "$failures" -eq 0 ]
