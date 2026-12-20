#!/bin/sh
# remote_test.sh -- `hull -H ssh://...` (project.md section 4.10): a core
# on another host, reached over ssh. Not part of `make check`, which starts
# no sshd: `make check-remote` runs it. Its arguments are build/hull, the
# static probe and, where it is built, hull-gui, whose -H is tried too. "Another host" is a private sshd on 127.0.0.1, run as
# the user on a port of its own, whose sessions have a runtime directory
# this frontend's does not, so a machine that ran at the far end cannot
# have run here. The sshd is killed by its pid at the end and on a signal,
# what starts is under `timeout`, and everything is under $BUILD_DIR/test/remote.

set -u

hull=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
probe=$2
gui=${3:-}
[ -z "$gui" ] || gui=$(cd "$(dirname "$gui")" && pwd)/$(basename "$gui")
dir=${BUILD_DIR:?}/test/remote
case $dir in
*/test/remote) ;;
*) printf 'remote: refusing to clear %s\n' "$dir"; exit 1 ;;
esac
rm -rf "$dir"
mkdir -p "$dir/near" "$dir/bin" "$dir/site/tree/proc" "$dir/site/tree/dev" \
	"$dir/site/tree/sys" "$dir/here"
chmod 700 "$dir/near"
root=$(cd "$dir" && pwd)
sshd=/usr/sbin/sshd
real_ssh=$(command -v ssh)
if [ ! -x "$sshd" ] || [ -z "$real_ssh" ]; then
	printf 'remote: no sshd or ssh here\n'
	exit 1
fi
cases=0
failures=0
XDG_RUNTIME_DIR=$root/near
HULL_REMOTE_HULL=$hull
PATH=$root/bin:$PATH
export XDG_RUNTIME_DIR HULL_REMOTE_HULL PATH

fail() {
	failures=$((failures + 1))
	printf 'FAIL: %s\n' "$1"
	printf '%s\n' "$2" | sed 's/^/    /'
}

# expect STATUS PATTERN COMMAND...
expect() {
	want=$1
	pattern=$2
	shift 2
	cases=$((cases + 1))
	out=$(timeout 60 "$@" 2>&1)
	got=$?
	if [ "$got" != "$want" ]; then
		fail "$* exited $got, wanted $want" "$out"
	elif ! printf '%s\n' "$out" | grep -Eq -- "$pattern"; then
		fail "$*: no line matches /$pattern/" "$out"
	fi
}

# The far core keeps host keys in memory only, so its runtime is a tmpfs.
far=$(mktemp -d /dev/shm/hull-remote.XXXXXX)
mkdir -p "$root/farhome/.ssh" "$root/fartmp"
ssh-keygen -q -t ed25519 -N '' -f "$root/farhome/.ssh/id_ed25519"
port=$((20000 + $$ % 20000))
ssh-keygen -q -t ed25519 -N '' -f "$root/hostkey"
ssh-keygen -q -t ed25519 -N '' -f "$root/userkey"
cp "$root/userkey.pub" "$root/authorized"
cat > "$root/sshd_config" <<CONF
Port $port
ListenAddress 127.0.0.1
HostKey $root/hostkey
AuthorizedKeysFile $root/authorized
PidFile $root/sshd.pid
StrictModes no
UsePAM no
SetEnv XDG_RUNTIME_DIR=$far HULL_CORE_IDLE=1 HOME=$root/farhome XDG_DATA_HOME=$root/fardata XDG_CACHE_HOME=$root/farcache TMPDIR=$root/fartmp
CONF
"$sshd" -D -e -f "$root/sshd_config" > "$root/sshd.log" 2>&1 &
server=$!
stop_server() {
	kill "$server" 2> /dev/null
	rm -rf "$far"
}
trap stop_server EXIT
trap 'stop_server; exit 1' INT TERM

# The frontend's `ssh`: the user's, told of this sshd.
cat > "$root/bin/ssh" <<WRAP
#!/bin/sh
exec "$real_ssh" -i "$root/userkey" -o IdentitiesOnly=yes -o BatchMode=yes \
	-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR "\$@"
WRAP
chmod +x "$root/bin/ssh"
n=0
while [ "$n" -lt 50 ] && ! ssh -p "$port" 127.0.0.1 true 2> /dev/null; do
	sleep 0.2
	n=$((n + 1))
done
if [ "$n" = 50 ]; then
	fail 'the private sshd answers' "$(cat "$root/sshd.log")"
	exit 1
fi

url=ssh://127.0.0.1:$port
cp "$probe" "$root/site/tree/probe"
printf 'from the far side\n' > "$root/site/tree/where"
printf '(machine (source "dir:./tree") (mutable overlay) (command "/probe" "read" "/where"))\n' \
	> "$root/here/hull.conf"

# A bad address is said, and an unreachable host ends rather than hangs.
expect 2 'ssh://' "$hull" -H nonsense ps
expect 2 'no host' "$hull" -H ssh:// ps
expect 2 'not a number' "$hull" -H ssh://h:x ps
expect 2 'Connection refused' "$hull" -H ssh://127.0.0.1:1 ps

# A run there says the host was not to be had by a status of its own, 69,
# for a caller with another: refused at once, and within its ten seconds
# where the host takes the connection and says nothing, as one that is off
# says nothing.
expect 69 'Connection refused' "$hull" -H ssh://127.0.0.1:1 run -f "$root/here/hull.conf"
timeout 60 python3 -c '
import socket, sys, time
s = socket.socket()
s.bind(("127.0.0.1", 0))
s.listen(4)
print(s.getsockname()[1], flush=True)
time.sleep(50)' > "$root/mute.port" &
mute=$!
n=0
until [ -s "$root/mute.port" ] || [ "$n" -ge 50 ]; do
	sleep 0.1
	n=$((n + 1))
done
began=$(date +%s)
expect 69 '' "$hull" -H "ssh://127.0.0.1:$(cat "$root/mute.port")" run -f "$root/here/hull.conf"
cases=$((cases + 1))
[ $(($(date +%s) - began)) -le 20 ] || fail 'a host that says nothing held a run too long' "$(($(date +%s) - began)) s"
kill "$mute" 2> /dev/null

expect 0 '^ID' "$hull" -H "$url" ps
cases=$((cases + 1))
[ -S "$far/hull/core.sock" ] || fail 'a core was started at the far end' "$(ls -la "$far")"
cases=$((cases + 1))
[ ! -e "$root/near/hull/core.sock" ] || fail 'and none here' "$(ls -la "$root/near/hull")"

# Two hosts' executables are never one file, so this side's as a copy of
# its own, as another host's is: the far core is not told it is another
# build, and so does not go for a newer one, which each command after had
# to start again, dialling until the old had gone (2026-12-17). Its pid is
# the same before and after, and nothing is warned of.
cp "$hull" "$root/near/hull-copy"
cp "$(dirname "$hull")/hull-agent" "$root/near/" 2> /dev/null
"$hull" -H "$url" ps > /dev/null 2>&1
had=$(head -1 "$far/hull/core.lock" 2> /dev/null)
out=$("$root/near/hull-copy" -H "$url" ps 2>&1)
cases=$((cases + 1))
[ -n "$had" ] && [ "$(head -1 "$far/hull/core.lock" 2> /dev/null)" = "$had" ] &&
	! printf '%s\n' "$out" | grep -q warning ||
	fail "a command from another host's hull had the far core replaced" "was $had, is $(head -1 "$far/hull/core.lock" 2>&1): $out"

# The file is here, the tree there, and the machine's output and status
# come back.
cases=$((cases + 1))
[ ! -e "$root/here/tree" ] || fail 'the tree is not here' ''
expect 0 'from the far side' "$hull" -H "$url$root/site" run -f "$root/here/hull.conf"
printf '(machine (source "dir:./tree") (mutable overlay) (command "/probe" "exit" "7"))\n' \
	> "$root/here/seven.conf"
expect 7 '' "$hull" -H "$url$root/site" run -f "$root/here/seven.conf"

# HULL_HOST is -H's value, and a running machine is reached by exec, ps,
# stop, as a local one.
printf '(machine (source "dir:./tree") (mutable overlay) (command "/probe" "sleep" "60"))\n' \
	> "$root/here/idle.conf"
HULL_HOST=$url$root/site
export HULL_HOST
timeout 60 "$hull" run -f "$root/here/idle.conf" > "$root/idle.out" 2>&1 &
run=$!
n=0
until "$hull" ps 2> /dev/null | grep -q running || [ "$n" -ge 50 ]; do
	sleep 0.2
	n=$((n + 1))
done
id=$("$hull" ps | awk '$NF == "running" { print $1 }')
expect 0 'from the far side' "$hull" exec "$id" -- /probe read /where
expect 0 '' "$hull" stop --timeout 1 "$id"
wait "$run"

# A frontend killed: its ssh goes with it, the far end reads the end of
# the connection, and the machine goes, as (on_disconnect stop) says.
timeout -s KILL 8 "$hull" run -f "$root/here/idle.conf" > "$root/killed.out" 2>&1
n=0
while "$hull" ps 2> /dev/null | grep -q running && [ "$n" -lt 50 ]; do
	sleep 0.2
	n=$((n + 1))
done
cases=$((cases + 1))
out=$("$hull" ps 2>&1)
if printf '%s\n' "$out" | grep -q running; then
	fail 'a killed frontend took its far machine with it' "$out"
fi
unset HULL_HOST

# A pc machine's door, from here: the far host's OpenSSH answering through
# `hull -H ... proxy-ssh`, with nothing of the door on this side.
printf '\353\376' > "$root/site/spin.img"
truncate -s 1M "$root/site/spin.img"
printf '\125\252' | dd of="$root/site/spin.img" bs=1 seek=510 conv=notrunc status=none
printf '(machine (backend pc) (source "media:disk") (ssh true) (media (medium (type disk) (source "image:./spin.img"))))\n' \
	> "$root/here/door.conf"
HULL_HOST=$url$root/site
export HULL_HOST
timeout 30 "$hull" run -f "$root/here/door.conf" > "$root/door.out" 2>&1 &
run=$!
n=0
until "$hull" ps 2> /dev/null | grep -q running || [ "$n" -ge 50 ]; do
	sleep 0.2
	n=$((n + 1))
done
id=$("$hull" ps | awk '$NF == "running" { print $1 }')
out=$( { sleep 3; } | timeout 10 "$hull" proxy-ssh "$id" 2>&1 | head -c 40)
cases=$((cases + 1))
case $out in
SSH-2.0-OpenSSH*) ;;
*) fail 'the far host'"'"'s OpenSSH answers at the door' "$out$(tail -3 "$root/door.out")" ;;
esac
timeout 20 "$hull" stop --timeout 1 "$id" > /dev/null 2>&1
wait "$run"
unset HULL_HOST

# The window on the far core (hull-gui -H): its list the far core's, its
# Start running a file of this side there, its many requests one ssh
# connection (HULL_SSH_CONTROL, ssh's ControlMaster), which is stopped by
# its socket after. On a terminal of its own (gui_keys.py), with a home of
# the test's own.
if [ -n "$gui" ] && [ -x "$gui" ]; then
	mkdir -p "$root/guihome"
	# This runtime directory is too deep for ssh's socket, so the
	# connection's is named short, as hull-gui names it in /run/user.
	control_dir=$(mktemp -d /tmp/hull-remote-ssh.XXXXXX)
	HULL_SSH_CONTROL=$control_dir/%C
	export HULL_SSH_CONTROL
	printf '(machine (source "dir:./tree") (mutable overlay) (command "/probe" "sleep" "60"))\n' \
		> "$root/here/listed.conf"
	HULL_HOST=$url$root/site timeout 60 "$hull" run -f "$root/here/listed.conf" \
		> "$root/listed.out" 2>&1 &
	run=$!
	n=0
	until "$hull" -H "$url" ps 2> /dev/null | grep -q running || [ "$n" -ge 50 ]; do
		sleep 0.2
		n=$((n + 1))
	done
	id=$("$hull" -H "$url" ps | awk '$NF == "running" { print $1 }')
	out=$(cd "$root/here" && HOME=$root/guihome timeout 60 "$gui" -H "$url$root/site" --hull "$hull" \
		--tui --snapshot 140x26 2>&1)
	cases=$((cases + 1))
	printf '%s\n' "$out" | grep -q "$id" ||
		fail "hull-gui -H lists the far core's machine $id" "$out"
	cases=$((cases + 1))
	printf '%s\n' "$out" | grep -q "core on 127.0.0.1:$port: 1 machine" ||
		fail 'and names the far host in its status bar' "$out"
	# A window on this side's own core, told of the far host and of one
	# nobody is at: the machine listed with its host, its state and its
	# details, the silent host said, and Power Off reaching the far core.
	mkdir -p "$root/hosthome/.config/hull"
	printf '[runs]\nhosts=127.0.0.1:%s 127.0.0.1:1\n' "$port" > "$root/hosthome/.config/hull/hull-gui.conf"
	HOME=$root/hosthome XDG_CONFIG_HOME=$root/hosthome/.config timeout 90 python3 -I "$(dirname "$0")/gui_keys.py" \
		"$gui" "$hull" "$root/here" "$root/hosts.txt" "b''" "b''" > /dev/null 2>&1
	cases=$((cases + 3))
	grep -Eq "$id .*running.*127.0.0.1:$port" "$root/hosts.txt" ||
		fail "hull-gui lists another host's machine $id beside its own" "$(tr -s ' ' < "$root/hosts.txt" | tail -40)"
	grep -q "127.0.0.1:$port: 1; 127.0.0.1:1: no answer" "$root/hosts.txt" ||
		fail 'and says how many each host has, and which did not answer' "$(tr -s ' ' < "$root/hosts.txt" | tail -5)"
	HOME=$root/hosthome XDG_CONFIG_HOME=$root/hosthome/.config timeout 90 python3 -I "$(dirname "$0")/gui_keys.py" \
		"$gui" "$hull" "$root/here" "$root/hosts2.txt" "b''" "b'\\x14'" "b''" > /dev/null 2>&1
	if timeout 20 "$hull" -H "$url" ps 2> /dev/null | grep -q running; then
		fail "Stop in that window stops the far host's machine" "$(tr -s ' ' < "$root/hosts2.txt" | tail -40)"
	fi
	timeout 20 "$hull" -H "$url" stop --timeout 1 "$id" > /dev/null 2>&1
	wait "$run"
	# Start (Ctrl+S) on a file of this side, its tree there: the far
	# side's file read, in the window's output.
	HOME=$root/guihome HULL_HOST=$url$root/site timeout 90 python3 -I "$(dirname "$0")/gui_keys.py" \
		"$gui" "$hull" "$root/here" "$root/gui.txt" "b'hull'" "b'\\x13'" "b''" "b''" \
		-- "$root/here/hull.conf" > /dev/null 2>&1
	cases=$((cases + 1))
	grep -q 'from the far side' "$root/gui.txt" ||
		fail "hull-gui -H's Start runs the file on the far core" "$(tr -s ' ' < "$root/gui.txt" | tail -20)"
	# Store > Images on the far store: a ref committed there alone listed.
	ssh -p "$port" 127.0.0.1 "$hull commit '$root/site/tree' far/gui" > /dev/null 2>&1
	HOME=$root/guihome HULL_HOST=$url$root/site timeout 90 python3 -I "$(dirname "$0")/gui_keys.py" \
		"$gui" "$hull" "$root/here" "$root/images.txt" "b'\\x1bs'" "b'\\x1b[B'" "b'\\r'" "b''" \
		> /dev/null 2>&1
	cases=$((cases + 1))
	grep -q 'far/gui' "$root/images.txt" ||
		fail "hull-gui -H's Images lists the far store" "$(tr -s ' ' < "$root/images.txt" | tail -20)"
	control=$(ls -d "$control_dir"/* 2> /dev/null | head -1)
	cases=$((cases + 1))
	if [ -z "$control" ]; then
		fail "hull-gui -H shares one ssh connection" "$(ls -la "$control_dir")"
	else
		ssh -O exit -o ControlPath="$control" -p "$port" 127.0.0.1 > /dev/null 2>&1
	fi
	unset HULL_SSH_CONTROL
	rm -rf "${control_dir:?}"
else
	printf 'remote: hull-gui -H not tried: no hull-gui built (make gui)\n'
fi

# What works on this host's store does not pretend otherwise.
# build: the build file's directory sent there, built into the far store,
# run there; the directory made for it there gone after. Its base and
# its copied file are on this side alone.
mkdir -p "$root/here/bctx"
cp -a "$root/site/tree" "$root/here/bctx/base"
printf 'built here, run there\n' > "$root/here/bctx/note"
printf '%s\n' '(build (base "dir:./base") (steps (step (name "copy") (copy (path (from "./note") (to "/note"))))))' \
	> "$root/here/bctx/hull.conf"
expect 0 '^far/built sha256:[0-9a-f]{64}$' "$hull" -H "$url" build -f "$root/here/bctx/hull.conf" far/built
expect 0 '^far/built' "$hull" -H "$url" images
printf '(machine (source "far/built") (mutable overlay) (command "/probe" "read" "/note"))\n' \
	> "$root/here/built.conf"
expect 0 'built here, run there' "$hull" -H "$url" run -f "$root/here/built.conf"
cases=$((cases + 1))
[ -z "$(ls -A "$root/fartmp")" ] || fail 'the build context left nothing there' "$(ls -la "$root/fartmp")"
expect 2 'REF to build into' "$hull" -H "$url" build -f "$root/here/bctx/hull.conf"
expect 2 'on this host' "$hull" -H "$url" materialize far/built "$root/nowhere"
# The store's commands that name refs alone run on the far host, against
# its store (XDG_DATA_HOME=$root/fardata there): a tree committed there
# listed, tagged and untagged through -H, a word with a quote reaching it
# whole, the far status coming back, and nothing of it in a store here.
ssh -p "$port" 127.0.0.1 "$hull commit '$root/site/tree' far/tree" > "$root/commit.out" 2>&1 ||
	fail 'a tree committed in the far store' "$(cat "$root/commit.out")"
expect 0 '^far/tree' "$hull" -H "$url" images
expect 0 '' "$hull" -H "$url" tag far/tree far/two
expect 0 '^far/two' "$hull" -H "$url" images
expect 0 '' "$hull" -H "$url" tag -d far/two
refute_out() { # PATTERN COMMAND...: no line of its output matches
	cases=$((cases + 1))
	out=$(timeout 60 "$@" 2>&1)
	if printf '%s\n' "$out" | grep -Eq -- "$1"; then
		fail "$*: a line matches /$1/" "$out"
	fi
}
refute_out '^far/two' "$hull" -H "$url" images
cases=$((cases + 1))
out=$(timeout 60 "$hull" -H "$url" tag "it's/x" new/y 2>&1)
got=$?
if [ "$got" = 0 ] || ! printf '%s\n' "$out" | grep -q 'hull: tag: a ref is names'; then
	fail "a word with a quote reaches the far hull whole, its refusal and status back ($got)" "$out"
fi
cases=$((cases + 1))
[ ! -d "$root/near/hull" ] || ! ls "$root/near/hull" | grep -q store ||
	fail 'no store here' "$(ls -la "$root/near/hull")"
# A machine of that image, run here with -H: planned here, run there.
printf '(machine (source "far/tree") (mutable overlay) (command "/probe" "read" "/where"))\n' \
	> "$root/here/image.conf"
expect 0 'from the far side' "$hull" -H "$url" run -f "$root/here/image.conf"

# Many at once: twenty-four runs, more than the ten sessions an sshd gives a
# connection, and started together where no connection is made yet, which an
# sshd answers by dropping logins past ten (MaxStartups). Each ends 0, with
# nothing of ssh's on its stderr, over as few connections as hold them. This
# runtime directory is too deep for ssh's sockets, so one named short.
many=$(mktemp -d /tmp/hull-remote-many.XXXXXX)
n=0
while [ "$n" -lt 24 ]; do
	printf '(machine (hostname "many%s") (source "dir:./tree") (mutable overlay) (command "/probe" "sleep" "3" "read" "/where"))\n' \
		"$n" > "$root/here/many$n.conf"
	(XDG_RUNTIME_DIR=$many timeout 100 "$hull" -H "$url$root/site" run -f "$root/here/many$n.conf" \
		> "$many/out$n" 2> "$many/err$n"; echo "$?" > "$many/status$n") &
	n=$((n + 1))
done
n=0
while [ "$(cat "$many"/status* 2> /dev/null | wc -l)" -lt 24 ] && [ "$n" -lt 120 ]; do
	sleep 1
	n=$((n + 1))
done
cases=$((cases + 3))
[ "$(cat "$many"/status* | sort | uniq -c | tr -s ' ')" = ' 24 0' ] ||
	fail 'twenty-four runs at once do not all end 0' "$(cat "$many"/status* | sort | uniq -c; cat "$many"/err* | sort | uniq -c | sort -rn | head -5)"
said=$(cat "$many"/err* | grep -i 'multiplex\|refused\|reset\|closed' | head -3)
[ -z "$said" ] || fail "ssh's words are among twenty-four runs' own" "$said"
made=$(find "$many" -type s | wc -l)
{ [ "$made" -ge 1 ] && [ "$made" -le 4 ]; } || fail 'twenty-four runs take one to four connections' "$made: $(ls "$many")"
for control in $(find "$many" -type s); do
	"$real_ssh" -o ControlPath="$control" -O exit x > /dev/null 2>&1
done
rm -rf "$many"

printf 'remote: %s cases, %s failed\n' "$cases" "$failures"
stop_server
trap - EXIT INT TERM
wait "$server" 2> /dev/null
[ "$failures" = 0 ] && rm -rf "$dir"
[ "$failures" = 0 ]
