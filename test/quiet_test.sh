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
# The benchmarks: C in real time, E emulated with a clock that is its
# count of instructions (backend emu), so 1 s of its own time, some 7 of
# the host's, inside a load's 14.
conf c '(benchmark (cpus 2) (memory "256M"))'
printf '(machine (source "dir:/") (backend emu) (hostname "e") (network none) (memory "512M") (benchmark (cpus 2) (clock instructions)) (command "%s" "bench" "1" "1"))\n' \
	"$probe" > "$dir/e.conf"

# A benchmark, (benchmark (cpus 2) (memory "256M")): its CPUs one NUMA
# node's, its memory from that node, and what it ran under said as it
# starts and as it ends.
printf '(machine (source "dir:/") (backend chroot) (hostname "m") (network none) (security (readonly_root true)) (benchmark (cpus 2) (memory "256M")) (command "/bin/sh" "-c" "grep -E %s /proc/self/status"))\n' \
	"'^(Cpus|Mems)_allowed_list'" > "$dir/m.conf"
said=$(cd / && timeout -k 2 60 "$hull" run -f "$dir/m.conf" 2>&1 | grep -v ': emulated: ')
cpus=$(printf '%s\n' "$said" | sed -n 's/^Cpus_allowed_list:[[:space:]]*//p')
mems=$(printf '%s\n' "$said" | sed -n 's/^Mems_allowed_list:[[:space:]]*//p')
on_node=no
if [ -n "$cpus" ] && [ -r "/sys/devices/system/node/node$mems/cpulist" ]; then
	on_node=yes
	# Every CPU of the machine's among its node's, both as lists.
	for c in $(printf '%s\n' "$cpus" | tr ',' ' '); do
		python3 -I -c '
import sys
def cpus(t):
	s = set()
	for part in t.strip().split(","):
		a, _, b = part.partition("-")
		s.update(range(int(a), int(b or a) + 1))
	return s
sys.exit(0 if cpus(sys.argv[1]) <= cpus(open(sys.argv[2]).read()) else 1)' "$c" "/sys/devices/system/node/node$mems/cpulist" || on_node=no
	done
elif [ -n "$cpus" ] && [ ! -d /sys/devices/system/node/node0 ]; then
	on_node=yes  # a host with no NUMA nodes named
fi
cases=$((cases + 1))
[ "$on_node" = yes ] &&
	printf '%s\n' "$said" | grep -q "^hull: benchmark: CPUs $cpus alone, memory from node $mems, kept and not swapped" &&
	printf '%s\n' "$said" | grep -q '^hull: benchmark: over [0-9.]* s its CPUs took [0-9]* interrupts' ||
	fail "a benchmark's CPUs and memory were not one node's, or it did not say what it ran under" "$said"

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
cq=$(bench c)
eq=$(bench e)
printf 'quiet: quiet   C %s\nquiet: quiet   E %s\n' "$cq" "$eq"
w_cq=$(printf '%s\n' "$cq" | work)
w_eq=$(printf '%s\n' "$eq" | work)
cases=$((cases + 1))
[ -n "$w_cq" ] && [ -n "$w_eq" ] || fail "a benchmark did not run its bench on a quiet host" "C: $cq
E: $eq"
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
	cl=$(load $profile c)
	el=$(load $profile e)
	printf 'quiet: %-7s A %s\nquiet: %-7s B %s\n' "$profile" "$al" "$profile" "$bl"
	printf 'quiet: %-7s C %s\nquiet: %-7s E %s\n' "$profile" "$cl" "$profile" "$el"
	said="quiet: A $aq, B $bq
$profile: A $al, B $bl"
	w_al=$(printf '%s\n' "$al" | work)
	w_bl=$(printf '%s\n' "$bl" | work)
	p_al=$(printf '%s\n' "$al" | p99)
	p_bl=$(printf '%s\n' "$bl" | p99)
	{ [ -n "$w_bl" ] && [ -n "$w_bq" ] && [ $((w_bl * 100)) -lt $((w_bq * 85)) ]; } ||
		{ [ -n "$p_bl" ] && [ "$p_bl" -ge 500 ]; } && hurt=$((hurt + 1))
	# A benchmark's result, whatever the load: in real time within 3% of
	# its quiet run's (1.4% the most seen, the memory bus's, on dl180g6-01
	# at load 50, 2026-12-23), and by its instructions within 1% (0.4%).
	w_cl=$(printf '%s\n' "$cl" | work)
	w_el=$(printf '%s\n' "$el" | work)
	cases=$((cases + 1))
	[ -n "$w_cq" ] && [ -n "$w_cl" ] && [ $((w_cl * 100)) -ge $((w_cq * 97)) ] && [ $((w_cl * 100)) -le $((w_cq * 103)) ] ||
		fail "under $profile the real-time benchmark's result moved more than 3%" "quiet: C $cq
$profile: C $cl"
	cases=$((cases + 1))
	[ -n "$w_eq" ] && [ -n "$w_el" ] && [ $((w_el * 100)) -ge $((w_eq * 99)) ] && [ $((w_el * 100)) -le $((w_eq * 101)) ] ||
		fail "under $profile the benchmark by instructions moved more than 1%" "quiet: E $eq
$profile: E $el"
	cases=$((cases + 1))
	[ -n "$w_aq" ] && [ -n "$w_al" ] && [ $((w_al * 100)) -ge $((w_aq * 85)) ] ||
		fail "under $profile the guaranteed machine lost more than 15% of its work" "$said"
	cases=$((cases + 1))
	[ -n "$p_al" ] && [ "$p_al" -lt 1000 ] ||
		fail "under $profile the guaranteed machine's wakes were a millisecond late or more" "$said"
done
# The disk: the same two machines' 4 KiB reads past the page cache at
# random places in one 2 GiB file, more than a disk controller's cache
# holds, so that the reads are the disk's own; one at a time for 10 s,
# quiet and while four writers outside hull, in the test's own cgroup,
# write 1 MiB at a time past the page cache to the same disk. Each
# measurement waits 30 s first for what a controller took into its cache
# to reach the disks. A guaranteed machine has io.cost on the host's disks
# while it runs, its cgroups weighted above the rest and reads' latency
# its target: under the flood it must keep twice the share of its quiet
# reads B keeps of its; and io.cost is as it was before once it has gone.
# The control: the flood must cost B four fifths of its reads, or it was
# no load on this disk. Not unaffected: on dl180g6-01, 2026-12-22, A kept
# 37 to 108 of 360 to 480 reads a second, B 7 to 15 of 160 to 2700, the
# controller's cache and a NAS's own service in the root cgroup being out
# of io.cost's reach (project.md section 4.10). Quiet, A's reads are not
# held to B's: a read the controller's cache answers, io.cost prices as
# one from the disks. Where the host's cgroups have no io.cost, said and
# skipped. The writers are bounded by `timeout`, 512 MiB each, round again.
mkdir -p "$dir/io"
dconf() { # NAME LIMITS
	printf '(machine (source "dir:/") (backend chroot) (hostname "%s") (network none) (security (readonly_root true)) (volumes (volume (host "%s") (guest "%s") (mode ro))) %s (command "%s" "disk" "%s/read.dat" "10"))\n' \
		"$1" "$dir/io" "$dir/io" "$2" "$probe" "$dir/io" > "$dir/$1.conf"
}
dconf da '(pool "quiet") (guaranteed (cpus 2) (memory "256M"))'
dconf db '(cpus 2)'
disk() { # NAME [flood]: its disk line, or the run's whole output, and cost=
	sleep 30
	pids=""
	if [ "${2:-}" = flood ]; then
		for i in 1 2 3 4; do
			timeout -k 1 14 "$probe" flood "$dir/io/f$i.dat" 13000 > /dev/null 2>&1 &
			pids="$pids $!"
		done
		sleep 2
	fi
	(sleep 4; { grep -c ' enable=1 ' /sys/fs/cgroup/io.cost.qos; grep -o ' cost.vrate=[0-9.]*' /sys/fs/cgroup/io.stat; } 2> /dev/null | tr -d '\n' > "$dir/io/during") &
	looked=$!
	out=$(cd / && timeout -k 2 60 "$hull" run -f "$dir/$1.conf" 2>&1)
	wait $looked
	# shellcheck disable=SC2086 # the writers, each its own word
	[ -z "$pids" ] || { kill $pids 2> /dev/null; wait $pids 2> /dev/null; }
	printf '%s\n' "$out" | grep '^disk=' || printf '%s\n' "$out"
	printf 'cost=%s\n' "$(cat "$dir/io/during")"
}
reads() { sed -n 's/^disk=reads \([0-9]*\)\/s.*/\1/p'; }
# Another core of the user's holding CPUs -- test-run's, a suite's of
# another runtime directory -- has io.cost on and some of the ceiling: the
# disk's comparison and the pool's whole ceiling cannot be had meanwhile.
elsewhere() { cat "$own"/core-*/cpuset.cpus.exclusive 2> /dev/null | tr -d '\n '; }
if [ ! -e /sys/fs/cgroup/io.cost.qos ]; then
	printf 'quiet: disk skipped: this kernel has no io.cost\n'
elif [ -n "$(elsewhere)" ]; then
	printf 'quiet: disk skipped: another core of the user'"'"'s holds CPUs %s, its io.cost on\n' "$(elsewhere)"
else
	before=$(grep -c ' enable=1 ' /sys/fs/cgroup/io.cost.qos)
	timeout 120 dd if=/dev/zero of="$dir/io/read.dat" bs=1M count=2048 oflag=direct status=none
	dq_a=$(disk da)
	dq_b=$(disk db)
	df_a=$(disk da flood)
	df_b=$(disk db flood)
	after=$(grep -c ' enable=1 ' /sys/fs/cgroup/io.cost.qos)
	for line in "quiet   A $dq_a" "quiet   B $dq_b" "flood   A $df_a" "flood   B $df_b"; do
		printf 'quiet: disk %s\n' "$(printf '%s' "$line" | tr '\n' ' ')"
	done
	printf 'quiet: disk io.cost on %s disks before, %s after\n' "$before" "$after"
	said="quiet: A $dq_a, B $dq_b
flood: A $df_a, B $df_b
io.cost on $before disks before, $after after"
	r_aq=$(printf '%s\n' "$dq_a" | reads)
	r_bq=$(printf '%s\n' "$dq_b" | reads)
	r_af=$(printf '%s\n' "$df_a" | reads)
	r_bf=$(printf '%s\n' "$df_b" | reads)
	cases=$((cases + 1))
	printf '%s\n' "$dq_a" | grep -q '^cost=[1-9]' && printf '%s\n' "$df_a" | grep -q '^cost=[1-9]' &&
		printf '%s\n' "$dq_b" | grep -qx "cost=$before" && [ "$after" = "$before" ] ||
		fail "io.cost was not on while the guaranteed machine ran, or not as before after it" "$said"
	cases=$((cases + 1))
	[ -n "$r_aq" ] && [ -n "$r_af" ] && [ -n "$r_bq" ] && [ -n "$r_bf" ] &&
		[ $((r_af * r_bq)) -ge $((2 * r_bf * r_aq)) ] ||
		fail "under the flood the guaranteed machine kept less than twice the share of its reads the other kept" "$said"
	cases=$((cases + 1))
	[ -n "$r_bq" ] && [ -n "$r_bf" ] && [ $((r_bf * 5)) -lt "$r_bq" ] ||
		fail "the flood did not cost the unguaranteed machine four fifths of its reads, so it measured nothing" "$said"
	rm -f -- "$dir/io/read.dat" "$dir/io/f1.dat" "$dir/io/f2.dat" "$dir/io/f3.dat" "$dir/io/f4.dat" "$dir/io/during"
fi
# The pool: a run asking no guaranteed CPUs refused there; two asking
# the whole ceiling each, started together, one after the other, the
# second waiting for the first's CPUs and given the same.
whole=$(printf '%s\n' "$ceiling" | tr ',' '\n' | awk -F- '{ n += ($2 == "" ? 1 : $2 - $1 + 1) } END { print n }')
if [ -n "$(elsewhere)" ]; then
	printf 'quiet: pool skipped: another core of the user'"'"'s holds CPUs %s of the ceiling\n' "$(elsewhere)"
else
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
fi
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
