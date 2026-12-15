# console_snapshots.sh -- hull's snapshot subsystem on a played machine,
# sourced by genesis_machine_test.sh, nes_machine_test.sh and
# apple2_machine_test.sh (cli/hull.c, engine/console.c, engine/apple2.c):
# of the running machine, its program's state written into the machine's
# directory and read back; `hull stop --save` keeping hull-saved, which
# the next start resumes from and spends; of the stopped machine's file,
# ls, restore (the next start's state) and delete, take refused.
#
#   console_snapshots LABEL CONF ENGINE SNAPDIR RUNTIME
#
# CONF a machine file in $dir that plays for minutes, ENGINE its engine as
# `hull ps` names it, SNAPDIR where its states go. Uses the suite's $dir,
# $hull and check, and PATH=$dir/bin:$PATH for its program; every run is
# bounded by timeout, and the machine is stopped before it returns.
console_snapshots() {
	cs_label=$1
	cs_conf=$2
	cs_engine=$3
	cs_snaps=$4
	cs_rt=$5
	mkdir -p "$cs_rt"
	chmod 700 "$cs_rt"
	cs_wait() { # FILE PATTERN: until FILE holds PATTERN, 10 s at most
		cs_tries=0
		until grep -q "$2" "$1" 2>/dev/null || [ "$cs_tries" -ge 50 ]; do
			cs_tries=$((cs_tries + 1))
			sleep 0.2
		done
	}
	cs_id() {
		(cd "$dir" && XDG_RUNTIME_DIR=$cs_rt timeout 10 "$hull" ps 2>/dev/null) |
			awk -v e="$cs_engine" '$3 == e && /running/ { print $1; exit }'
	}
	(cd "$dir" && XDG_RUNTIME_DIR=$cs_rt HULL_CORE_IDLE=1 PATH=$dir/bin:$PATH \
		exec timeout 120 "$hull" run -f "$cs_conf" > "$dir/snap1.out" 2>&1) &
	cs_run=$!
	cs_sid=""
	cs_tries=0
	while [ -z "$cs_sid" ] && [ "$cs_tries" -lt 50 ]; do
		cs_sid=$(cs_id)
		cs_tries=$((cs_tries + 1))
		[ -n "$cs_sid" ] || sleep 0.2
	done
	sleep 1
	out=$(cd "$dir" && XDG_RUNTIME_DIR=$cs_rt timeout 20 "$hull" snapshot take "$cs_sid" one 2>&1; echo "status $?")
	check "$cs_label: a snapshot of the running machine is taken" "$out" '^status 0$'
	check "$cs_label: into the machine's directory" "$(ls "$cs_snaps" 2>&1)" '^one.state$'
	out=$(cd "$dir" && XDG_RUNTIME_DIR=$cs_rt timeout 20 "$hull" snapshot restore "$cs_sid" one 2>&1; echo "status $?")
	check "$cs_label: and restored on it" "$out" '^status 0$'
	cs_wait "$dir/snap1.out" "state read from .*one.state"
	check "$cs_label: its program read it" "$(cat "$dir/snap1.out")" "state read from .*one.state"
	out=$(cd "$dir" && XDG_RUNTIME_DIR=$cs_rt timeout 20 "$hull" snapshot restore "$cs_sid" none 2>&1; echo "status $?")
	check "$cs_label: a snapshot it has not is said" "$out" 'no snapshot none'
	out=$(cd "$dir" && XDG_RUNTIME_DIR=$cs_rt timeout 20 "$hull" snapshot take "$cs_sid" ../up 2>&1; echo "status $?")
	check "$cs_label: a name that is a path is refused" "$out" 'letters, digits'
	out=$(cd "$dir" && XDG_RUNTIME_DIR=$cs_rt timeout 30 "$hull" stop --save "$cs_sid" 2>&1; echo "status $?")
	check "$cs_label: hull stop --save keeps its state" "$out $(ls "$cs_snaps" | tr '\n' ' ')" \
		'^status 0 hull-saved.state one.state $'
	wait "$cs_run"
	(cd "$dir" && XDG_RUNTIME_DIR=$cs_rt HULL_CORE_IDLE=1 PATH=$dir/bin:$PATH \
		exec timeout 90 "$hull" run -f "$cs_conf" > "$dir/snap2.out" 2>&1) &
	cs_run=$!
	cs_wait "$dir/snap2.out" 'resumed from'
	check "$cs_label: and the next start resumes from it" "$(cat "$dir/snap2.out")" 'resumed from .*hull-saved.state, which is spent'
	check "$cs_label: spending it" "$(ls "$cs_snaps" | tr '\n' ' ')" '^one.state $'
	cs_sid=$(cs_id)
	(cd "$dir" && XDG_RUNTIME_DIR=$cs_rt timeout 30 "$hull" stop "$cs_sid" > /dev/null 2>&1)
	wait "$cs_run"
	out=$(cd "$dir" && timeout 20 "$hull" snapshot ls "$cs_conf" 2>&1)
	check "$cs_label: the stopped machine's file lists its snapshots" "$out" '^one	[0-9]{4}-'
	out=$(cd "$dir" && timeout 20 "$hull" snapshot take "$cs_conf" two 2>&1; echo "status $?")
	check "$cs_label: take of a stopped one is refused, saying how" "$out" 'take one of it running'
	out=$(cd "$dir" && timeout 20 "$hull" snapshot restore "$cs_conf" one 2>&1; echo "status $?")
	check "$cs_label: restore of a stopped one is its next start's" \
		"$(printf '%s' "$out" | tr '\n' ' ') $(ls "$cs_snaps" | tr '\n' ' ')" \
		'next start resumes from one status 0 hull-saved.state one.state $'
	out=$(cd "$dir" && timeout 20 "$hull" snapshot delete "$cs_conf" hull-saved 2>&1 &&
		timeout 20 "$hull" snapshot delete "$cs_conf" one 2>&1; echo "status $?")
	check "$cs_label: and delete takes them away" "$out $(ls "$cs_snaps" | wc -l)" '^status 0 0$'
}
