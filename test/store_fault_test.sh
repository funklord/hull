#!/bin/sh
# store_fault_test.sh -- the store against what goes wrong: layers, tars
# and a registry's answers from a stranger, made by test/store_faults.py;
# two hulls in it at once; a gc or a pull ended half way. In
# $BUILD_DIR/test/faults, which it removes at its start and its end.
#
# Its argument is build/hull. Every command runs under `timeout`, a
# processor-time limit and a limit to a file's size, and it loops only over
# fixed lists; its registries are killed by pid at its end, however it ends.

set -u

hull=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
here=$(cd "$(dirname "$0")" && pwd)
dir=${BUILD_DIR:?}/test/faults
case $dir in
*/test/faults) ;;
*) echo "store_fault_test: $dir is not a test/faults directory" >&2; exit 2 ;;
esac
[ ! -e "$dir" ] || chmod -R u+rwX "${dir:?}"
rm -rf "${dir:?}"
mkdir -p "$dir/data"
root=$(cd "$dir" && pwd)
XDG_DATA_HOME=$root/data
store=$root/data/hull/store
# `hull gc` asks a core too: one of the test's own, reaching no daemon.
XDG_RUNTIME_DIR=$root/run
DOCKER_HOST=unix://$root/run/no-docker.sock
HULL_CORE_IDLE=1
export XDG_DATA_HOME XDG_RUNTIME_DIR DOCKER_HOST HULL_CORE_IDLE
mkdir -p "$XDG_RUNTIME_DIR"
chmod 700 "$XDG_RUNTIME_DIR"
cases=0
failures=0
servers=

stop_servers() {
	for pid in $servers; do
		kill "$pid" 2> /dev/null
		wait "$pid" 2> /dev/null
	done
	servers=
}
trap stop_servers EXIT

fail() {
	failures=$((failures + 1))
	printf 'FAIL: %s\n' "$1"
	printf '%s\n' "$2" | head -20 | sed 's/^/    /'
}

# expect STATUS PATTERN COMMAND...: exits STATUS, a line matching PATTERN.
expect() {
	want=$1
	pattern=$2
	shift 2
	cases=$((cases + 1))
	out=$(ulimit -t 60; ulimit -f 2097152; case $1 in quick) "$@" ;; *) timeout -k 2 300 "$@" ;; esac 2>&1)
	got=$?
	if [ "$got" != "$want" ]; then
		fail "$* exited $got, wanted $want" "$out"
	elif ! printf '%s\n' "$out" | grep -Eq -- "$pattern"; then
		fail "$*: no line matches /$pattern/" "$out"
	fi
}

# check WHAT COMMAND...: that it succeeds.
check() {
	what=$1
	shift
	cases=$((cases + 1))
	"$@" || fail "$what" ""
}

# quick SECONDS COMMAND...: it, and that it took fewer of a processor's
# seconds of its own, the kernel's not counted, whatever the host's load.
quick() {
	timeout -k 2 280 python3 -c '
import resource, subprocess, sys
status = subprocess.run(sys.argv[2:]).returncode
took = resource.getrusage(resource.RUSAGE_CHILDREN).ru_utime
if took > float(sys.argv[1]):
	sys.exit("it took %.1f s of a processor, more than %s" % (took, sys.argv[1]))
sys.exit(status)' "$@"
}

# made KIND CASE: test/store_faults.py's, its path said.
made() {
	timeout 60 python3 "$here/store_faults.py" "$1" "$2" "$root/$2.$1" &&
		printf '%s\n' "$root/$2.$1"
}

# serve CASE: a registry of test/store_faults.py's, in $root/CASE, its
# address in $registry.
serve() {
	mkdir -p "$root/$1"
	(exec timeout -k 2 1200 python3 "$here/store_faults.py" serve "$1" "$root/$1" \
		2> "$root/$1/log") &
	servers="$servers $!"
	tries=0
	until [ -s "$root/$1/port" ] || [ "$tries" -ge 80 ]; do
		tries=$((tries + 1))
		sleep 0.25
	done
	registry=127.0.0.1:$(cat "$root/$1/port" 2> /dev/null)
}

# --- layers ------------------------------------------------------------------

# A whiteout named `.` or `..` is no name in its directory: `.wh...` at a
# tree's root emptied the directory the tree is made in.
expect 1 "a layer's whiteout of \`\.\`, \`\.\.\` or nothing, refused" \
	"$hull" load "$(made archive whiteout-up)" fault/up
expect 1 "a layer's whiteout of \`\.\`, \`\.\.\` or nothing, refused" \
	"$hull" load "$(made archive whiteout-self)" fault/self
# A pax record whose length, added to where it starts, comes round to a
# record already read: a layer and a tar that kept a processor for ever.
expect 1 "a layer's pax header is not one" "$hull" load "$(made archive pax-backwards)" fault/pax
expect 1 'a pax header could not be read' \
	"$hull" commit --tar "$(made tar pax-backwards)" fault/pax

# GNU tar's incremental archives keep times where POSIX's header has a
# name's beginning.
expect 0 '' "$hull" load "$(made archive gnu-times)" fault/times
expect 0 '\(path "etc/passwd"\)' "$hull" manifest show fault/times

# A later layer's file named through a symlink of an earlier one's, lib to
# usr/lib: its owner and its directory's mode are the tree's own path's.
expect 0 '' "$hull" load "$(made archive through-symlink)" fault/through
expect 0 '\(owner \(gid 0\) \(uid 101\)\) \(path "usr/lib/theirs"\)' "$hull" manifest show fault/through
expect 0 '\(kind dir\) \(mode 488\) \(owner \(gid 0\) \(uid 101\)\) \(path "usr/lib/sub"\)' \
	"$hull" manifest show fault/through

# 60000 files of another owner, as a node or a python image has: each
# looked for among all before it was 43 s of a processor, and is 3.
expect 0 '' quick 20 "$hull" load "$(made archive many-owned)" fault/owned

# What its owner may not read -- Fedora's /etc/shadow is 0000 -- pulled
# with its mode, the directory gone from tmp/, and a checkout of it from
# where gc takes it.
expect 0 '' "$hull" load "$(made archive unreadable)" fault/shut
expect 0 '\(kind reg\) \(mode 0\) .*\(path "shadow"\)' "$hull" manifest show fault/shut
expect 0 '\(kind reg\) \(mode 0\) .*\(path "also"\)' "$hull" manifest show fault/shut
expect 0 '\(kind reg\) \(mode 420\) .*\(path "opened"\)' "$hull" manifest show fault/shut
expect 0 '\(kind dir\) \(mode 0\) .*\(path "d"\)' "$hull" manifest show fault/shut
expect 0 '\(path "d/in"\)' "$hull" manifest show fault/shut
expect 0 '' "$hull" materialize fault/shut "$root/shut"
check "a mode its owner may not read is the tree's" \
	[ "$(stat -c '%a' "$root/shut/shadow" "$root/shut/d" | tr '\n' ' ')" = "0 0 " ]
mkdir -p "$store/tmp/left/d"
chmod 0 "$store/tmp/left/d"
expect 0 '' "$hull" gc
check "gc took a tree with a directory of mode 0000" [ ! -e "$store/tmp/left" ]

# --- a registry's answers ------------------------------------------------------

# A challenge's service longer than the room it is read into, which was
# held to the realm's.
serve challenge
expect 1 'it asks for authentication hull cannot give' "$hull" pull "$registry/fault/challenge:1" \
	fault/challenge

# A layer that goes on past the size its manifest gives, stopped there and
# not when the disk is full; a refusal's own body is no part of one.
serve endless
expect 1 'its length is not the size the manifest gives' \
	"$hull" pull "$registry/fault/endless:1" fault/endless
sleep 1
check "a layer without an end was read to the end the test gave it" \
	[ "$(cat "$root/endless/sent" 2> /dev/null || echo 0)" -lt $((64 << 20)) ]

# A blob behind a redirect longer than 4 KB, as a store's signed URL with a
# session's token in it is.
serve redirect
expect 0 '' "$hull" pull "$registry/fault/redirect:1" fault/redirect

# --- a tar committed -------------------------------------------------------------

# tarred CASE PATTERN: `hull commit --tar` of it, and its manifest has PATTERN.
tarred() {
	expect 0 '' "$hull" commit --tar "$(made tar "$1")" "fault/tar-$1"
	expect 0 "$2" "$hull" manifest show "fault/tar-$1"
}

# Numbers as GNU and star write those too large for their field, and with
# spaces before: read as 0, an owner was root and a file empty, and what
# followed it was read as headers.
tarred binary-uid '\(uid 3000000\)\) \(path "f"\)'
tarred binary-size '\(path "g"\)'
expect 0 '\(path "f"\) \(size 3\)' "$hull" manifest show fault/tar-binary-size
tarred spaces '\(path "f"\) \(size 3\)'
# Names a tree has none of: those of `tar -P`, and a tar of one path, whose
# directories it does not hold.
tarred absolute '\(path "etc/f"\)'
expect 0 '\(path "etc/g"\)' "$hull" manifest show fault/tar-absolute
expect 0 '' "$hull" materialize fault/tar-absolute "$root/absolute"
tarred no-parents '\(kind dir\) \(mode 493\) \(owner root\) \(path "a/b"\)'
expect 0 '' "$hull" materialize fault/tar-no-parents "$root/no-parents"
check "a tree of a tar with no directories in it" [ -f "$root/no-parents/a/b/f" ]
expect 1 'an entry of the tar outside its tree' "$hull" commit --tar "$(made tar up)" fault/up
expect 1 'a path of it is longer than a path may be' "$hull" commit --tar "$(made tar long)" fault/long
expect 1 'l/f: it lies beneath what is not a directory' \
	"$hull" commit --tar "$(made tar beneath)" fault/beneath
expect 1 'an entry.s size is not a number' "$hull" commit --tar "$(made tar no-size)" fault/no-size

# A mode that is no number was every bit of one, setuid root's among them.
expect 1 "an entry has an owner or a mode that is not a number" \
	"$hull" load "$(made archive no-mode)" fault/no-mode

# --- an image's archive ----------------------------------------------------------

# A layer's size as an archive has one past 8 GiB: by a pax header, or in
# base 256.
expect 0 '' "$hull" load "$(made archive pax-size)" fault/pax-size
expect 0 '' "$hull" load "$(made archive binary-size)" fault/binary-size

# A config of 300000 names, each looked for among all before it; and one
# given twice, which has the later value.
expect 0 '' quick 20 "$hull" load "$(made archive many-names)" fault/names
expect 0 '\(env \(A last\) ' "$hull" manifest show fault/names
check "a name given twice is there once" \
	[ "$("$hull" manifest show fault/names | grep -o '(A [a-z]*)' | wc -l)" = 1 ]

# --- refs and gc -----------------------------------------------------------------

# A ref may begin with a dot and may hold `.new`: hull images leaves none
# out, gc keeps what they reach, and setting another takes none away.
expect 0 '' "$hull" gc
for ref in .hidden team/.hidden app.new app.newer:1; do
	mkdir -p "$root/named"
	printf '%s\n' "$ref" > "$root/named/f"
	expect 0 '' "$hull" commit "$root/named" "$ref"
done
expect 0 '' "$hull" commit "$root/named" app
expect 0 '^app\.new[[:space:]]' "$hull" images
expect 0 'removed 0 manifests, 0 objects' "$hull" gc
for ref in .hidden team/.hidden app.new app.newer:1; do
	rm -rf "${root:?}/named-out"
	expect 0 '' "$hull" materialize "$ref" "$root/named-out"
	check "$ref has its own tree" [ "$(cat "$root/named-out/f" 2> /dev/null)" = "$ref" ]
done

# One ref set by many hulls at once: each says it did, and one of them did.
for n in 1 2 3 4 5 6 7 8; do
	(for m in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
		timeout 60 "$hull" tag app raced > /dev/null 2>> "$root/raced" || echo "$n.$m" >> "$root/raced"
	done) &
	setters="${setters:-} $!"
done
for pid in $setters; do
	wait "$pid"
done
check "a ref set by several at once: $(head -3 "$root/raced")" [ ! -s "$root/raced" ]

# A directory of refs gc cannot read may hold any: it takes nothing.
mkdir -p "$root/named"
echo kept > "$root/named/f"
expect 0 '' "$hull" commit "$root/named" locked/app
chmod 0 "$store/refs/locked"
expect 1 'refs/locked: Permission denied' "$hull" gc
chmod 755 "$store/refs/locked"
rm -rf "${root:?}/named-out"
expect 0 '' "$hull" materialize locked/app "$root/named-out"

# A gc ended half way through a checkout leaves none that is not whole,
# which the next run would take for the tree; and it takes what a hull
# ended left of an image it was making.
if command -v strace > /dev/null 2>&1; then
	hex=$(printf '%064d' 7)
	mkdir -p "$store/checkouts/sha256/$hex/d"
	: > "$store/checkouts/sha256/$hex/d/one"
	: > "$store/checkouts/sha256/$hex/d/two"
	: > "$store/checkouts/sha256/$hex/three"
	expect 0 '' "$hull" gc
	check "gc took a checkout no ref reaches" [ ! -e "$store/checkouts/sha256/$hex" ]
	for at in 1 2 3 4 5; do
		mkdir -p "$store/checkouts/sha256/$hex/d"
		for f in d/one d/two three; do
			: > "$store/checkouts/sha256/$hex/$f"
		done
		(timeout 120 strace -o "$root/strace" -e trace=unlinkat -e inject=unlinkat:signal=KILL:when=$at \
			"$hull" gc) > /dev/null 2>&1
		cases=$((cases + 1))
		[ ! -e "$store/checkouts/sha256/$hex" ] ||
			[ "$(find "$store/checkouts/sha256/$hex" -type f | wc -l)" = 3 ] ||
			fail "a gc killed at its removal $at left part of a checkout" \
				"$(find "$store/checkouts/sha256/$hex")"
	done
else
	printf 'store faults: a gc ended half way not tried: no strace\n'
fi
mkdir -p "$store/mounts"
: > "$store/mounts/.$(printf '%064d' 7).AbCdEf"
expect 0 '' "$hull" gc
check "gc took an image half made" [ -z "$(ls -A "$store/mounts")" ]

# A ref where others were beneath its name, and one where another still is.
expect 0 '' "$hull" tag locked/app under/a/b
expect 1 'under: other refs are beneath it' "$hull" tag locked/app under
expect 0 '' "$hull" tag -d under/a/b
expect 0 '' "$hull" tag locked/app under
expect 0 '^under[[:space:]]' "$hull" images

# --- a directory in use ----------------------------------------------------------

# A file written to while it is committed: its size is its object's.
mkdir -p "$root/busy"
: > "$root/go"
timeout 90 python3 "$here/store_faults.py" grow "$root/busy/log" "$root/go" &
grower=$!
tries=0
until [ "$(stat -c %s "$root/busy/log" 2> /dev/null || echo 0)" -gt $((64 << 20)) ] || [ "$tries" -ge 80 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
expect 0 '' "$hull" commit "$root/busy" fault/busy
rm "$root/go"
wait "$grower"
expect 0 '' "$hull" manifest composefs fault/busy "$root/busy.erofs"

# --- what a power cut leaves -----------------------------------------------------

# An object and a manifest there by name without their bytes: the same
# tree committed again puts them right, and so does a pull of its objects.
mkdir -p "$root/cut"
echo whole > "$root/cut/f"
echo other > "$root/cut/g"
expect 0 '' "$hull" commit "$root/cut" fault/cut
empty() {
	chmod u+w "$1" && : > "$1" && chmod a-w "$1"
}
one=$(sha256sum < "$root/cut/f" | cut -c1-64)
two=$(sha256sum < "$root/cut/g" | cut -c1-64)
tree=$(basename "$(readlink "$store/refs/fault/cut")")
cp -f "$store/manifests/sha256/$tree" "$root/tree"
empty "$store/objects/sha256/$(printf %.2s "$one")/$one"
empty "$store/manifests/sha256/$tree"
expect 1 '' "$hull" materialize fault/cut "$root/cut-out"
expect 0 'written anew' "$hull" commit "$root/cut" fault/cut
rm -rf "${root:?}/cut-out"
expect 0 '' "$hull" materialize fault/cut "$root/cut-out"
check "a tree committed again after a power cut" cmp -s "$root/cut/f" "$root/cut-out/f"
mkdir -p "$root/objects"
cp -f "$root/tree" "$root/objects/manifest"
cp -f "$root/cut/f" "$root/objects/one"
cp -f "$root/cut/g" "$root/objects/two"
: > "$root/objects/go"
serve objects
empty "$store/objects/sha256/$(printf %.2s "$one")/$one"
expect 0 '' "$hull" pull --objects "$registry/fault/cut:1" fault/cut
rm -rf "${root:?}/cut-out"
expect 0 '' "$hull" materialize fault/cut "$root/cut-out"

if command -v strace > /dev/null 2>&1; then
	echo new >> "$root/cut/f"
	expect 0 '' strace -f -o "$root/strace" -e trace=syncfs,link,rename "$hull" commit "$root/cut" fault/cut
	check "a ref is set after what it reaches is on the disk" sh -c \
		'sed -n "/ link(.*manifests/,\$p" "$1" | grep -A1 " syncfs(.*= 0" | grep -q " rename(.*refs/fault/cut"' \
		sh "$root/strace"
else
	printf 'store faults: the order on the disk not looked at: no strace\n'
fi

# --- two hulls in the store ------------------------------------------------------

# there PATH: waits for it, twenty seconds at most.
there() {
	tries=0
	until [ -e "$1" ] || [ "$tries" -ge 80 ]; do
		tries=$((tries + 1))
		sleep 0.25
	done
}

# A gc while a pull of objects waits for its second, and while an unpack
# waits for the rest of its pack: what each has put in stays.
expect 0 '' "$hull" commit "$root/cut" fault/two
tree=$(basename "$(readlink "$store/refs/fault/two")")
cp -f "$store/manifests/sha256/$tree" "$root/objects/manifest"
cp -f "$root/cut/f" "$root/objects/one"
cp -f "$root/cut/g" "$root/objects/two"
head -c 3000000 /dev/urandom > "$root/cut/h"
expect 0 '' "$hull" commit "$root/cut" fault/three
expect 0 '' "$hull" pack fault/three "$root/three.pack"
for ref in fault/cut fault/two fault/three; do
	expect 0 '' "$hull" tag -d "$ref"
done
expect 0 '' "$hull" gc
stop_servers
rm -f "$root/objects/port" "$root/objects/go" "$root/objects/asked"
serve objects
timeout 120 "$hull" pull --objects "$registry/fault/two:1" fault/two > "$root/pulled" 2>&1 &
puller=$!
there "$root/objects/asked"
timeout 120 "$hull" gc > /dev/null 2>&1 &
collector=$!
sleep 2
: > "$root/objects/go"
wait "$puller"
check "a pull of objects beside a gc: $(cat "$root/pulled")" [ "$?" = 0 ]
wait "$collector"
rm -rf "${root:?}/two-out"
expect 0 '' "$hull" materialize fault/two "$root/two-out"

one=$(sha256sum < "$root/cut/h" | cut -c1-64)
small=$(sha256sum < "$root/cut/g" | cut -c1-64)
expect 0 '' "$hull" tag -d fault/two
expect 0 '' "$hull" gc
rm -f "$root/go"
{
	head -c 1000000 "$root/three.pack"
	there "$root/go"
	tail -c +1000001 "$root/three.pack"
} | timeout 120 "$hull" unpack - "$root/three-out" > "$root/unpacked" 2>&1 &
unpacker=$!
for hex in "$one" "$small" "$(sha256sum < "$root/cut/f" | cut -c1-64)"; do
	printf '%s\n' "$hex"
done | sort > "$root/order"
first=$(head -1 "$root/order")
[ "$first" = "$one" ] || there "$store/objects/sha256/$(printf %.2s "$first")/$first"
timeout 120 "$hull" gc > /dev/null 2>&1 &
collector=$!
sleep 2
: > "$root/go"
wait "$unpacker"
check "an unpack beside a gc: $(cat "$root/unpacked")" [ "$?" = 0 ]
wait "$collector"
check "the tree of a pack unpacked beside a gc" cmp -s "$root/cut/h" "$root/three-out/h"

# --- what a tree keeps -----------------------------------------------------------

# An xattr of a file its owner may not write.
mkdir -p "$root/kept"
echo x > "$root/kept/f"
if python3 -c 'import os, sys; os.setxattr(sys.argv[1], "user.note", b"kept")' "$root/kept/f" 2> /dev/null; then
	chmod 444 "$root/kept/f"
	expect 0 '' "$hull" commit "$root/kept" fault/kept
	expect 0 '' "$hull" materialize fault/kept "$root/kept-out"
	check "a read-only file's xattr was left out" [ "$(python3 -c \
		'import os, sys; print(os.getxattr(sys.argv[1], "user.note").decode())' "$root/kept-out/f" 2>&1)" = kept ]
	check "a read-only file's mode" [ "$(stat -c %a "$root/kept-out/f")" = 444 ]
else
	printf 'store faults: an xattr not tried: the filesystem takes none\n'
fi

# --- a composefs image -----------------------------------------------------------

# Of a manifest not a hull's own: its entries in another order, which gave
# each file the next one's bytes; a name longer than a block of the image,
# at which the listing never ended; and one outside the tree.
mkdir -p "$root/pair"
echo first > "$root/pair/a"
echo second > "$root/pair/b"
expect 0 '' "$hull" commit "$root/pair" fault/pair
expect 0 '' "$hull" manifest composefs fault/pair "$root/pair.erofs"
"$hull" manifest show fault/pair > "$root/pair.view"
# view NAME SCRIPT: the view made NAME's by the python in SCRIPT, compiled.
view() {
	python3 -c "import re, sys
s = sys.stdin.read()
a, b = re.findall(r'\(entry .*\(path \"?[ab]\"?\).*\(size \d+\)\)', s)
$2
sys.stdout.write(s)" < "$root/pair.view" > "$root/$1.view"
	cases=$((cases + 1))
	"$hull" manifest compile "fault/$1" < "$root/$1.view" > /dev/null || fail "$1 not compiled" "$(cat "$root/$1.view")"
}
view turned 's = s.replace(a, "@").replace(b, a).replace("@", b)'
expect 0 '' "$hull" manifest composefs fault/turned "$root/turned.erofs"
check "an image of entries in another order is another" cmp -s "$root/pair.erofs" "$root/turned.erofs"
view long 's = re.sub(r"\(path \"?b\"?\)", "(path \"" + "n" * 4090 + "\")", s)'
expect 1 "an entry's name is longer than a name may be" \
	"$hull" manifest composefs fault/long "$root/long.erofs"
view outside 's = re.sub(r"\(path \"?b\"?\)", "(path \"../b\")", s)'
expect 1 "an entry's path is not one beneath the tree" \
	"$hull" manifest composefs fault/outside "$root/outside.erofs"
# 60000 directories, each listed by a walk of them all before.
expect 0 '' "$hull" commit --tar "$(made tar many-dirs)" fault/dirs
expect 0 '' quick 10 "$hull" manifest composefs fault/dirs "$root/dirs.erofs"

# --- a deep tree -----------------------------------------------------------------

# 1500 directories one in another, which a layer may hold in 5 KB: refused,
# where the walk ran out of its stack, and taken away again, where the
# removal ran out of descriptors.
expect 1 'its tree is more than 500 directories deep' "$hull" load "$(made archive deep)" fault/deep
check "a deep tree was left in tmp/" [ -z "$(ls -A "$store/tmp")" ]
# And one of 400, past the 110 at which it ran out, committed and made.
mkdir -p "$root/deep"
(cd "$root/deep" && mkdir -p "$(printf 'd/%.0s' $(seq 400))" && echo f > "$(printf 'd/%.0s' $(seq 400))f")
expect 0 '' "$hull" commit "$root/deep" fault/deep
expect 0 '' "$hull" materialize fault/deep "$root/deep-out"
check "a tree 400 deep" cmp -s "$root/deep/$(printf 'd/%.0s' $(seq 400))f" \
	"$root/deep-out/$(printf 'd/%.0s' $(seq 400))f"

# --- its own end ---------------------------------------------------------------

stop_servers
cases=$((cases + 1))
[ -z "$(ls -A "$store/tmp" 2> /dev/null)" ] ||
	fail "something was left in the store's tmp/" "$(ls -A "$store/tmp")"
tries=0
while [ -S "$XDG_RUNTIME_DIR/hull/core.sock" ] && [ "$tries" -lt 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
chmod -R u+rwX "${dir:?}"
rm -rf "${dir:?}"
cases=$((cases + 1))
[ ! -e "$dir" ] || fail "the test's own directory could not be removed" ""
printf 'store faults: %d cases, %d failed\n' "$cases" "$failures"
[ "$failures" = 0 ]
