#!/bin/sh
# store_test.sh -- section 3's store through build/hull: commit,
# materialize, diff, images and the store's part of gc, against a store of
# the test's own, in $BUILD_DIR/test/store, which it removes at its start
# and its end.
#
# Its arguments are build/hull and the situc to verify manifests with,
# against manifest/manifest.situ. Every command runs under `timeout`, and
# it loops only over fixed lists.

set -u

hull=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
situc=$2
dir=${BUILD_DIR:?}/test/store
case $dir in
*/test/store) ;;
*) echo "store_test: $dir is not a test/store directory" >&2; exit 2 ;;
esac
# Writable first: a checkout's or a materialized tree's directories may
# not be, and rm cannot empty one that is not.
[ ! -e "$dir" ] || chmod -R u+w "${dir:?}"
rm -rf "${dir:?}"
mkdir -p "$dir/data"
root=$(cd "$dir" && pwd)
XDG_DATA_HOME=$root/data
export XDG_DATA_HOME
store=$root/data/hull/store
# `hull gc` asks a core too: one of the test's own, reaching no daemon,
# so that nothing of the account's is touched.
XDG_RUNTIME_DIR=$root/run
DOCKER_HOST=unix://$root/run/no-docker.sock
HULL_CORE_IDLE=1
export XDG_RUNTIME_DIR DOCKER_HOST HULL_CORE_IDLE
mkdir -p "$XDG_RUNTIME_DIR"
chmod 700 "$XDG_RUNTIME_DIR"
cases=0
failures=0

fail() {
	failures=$((failures + 1))
	printf 'FAIL: %s\n' "$1"
	printf '%s\n' "$2" | sed 's/^/    /'
}

# expect STATUS PATTERN COMMAND...: exits STATUS, a line matching PATTERN.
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

# hash_of REF: the manifest a ref names, as `hull images` lists it.
hash_of() {
	timeout 10 "$hull" images | awk -v ref="$1" '$1 == ref { sub("sha256:", "", $2); print $2 }'
}

# listing DIR: what a tree holds, but for mtimes: each entry's type,
# mode, size and link target, each file's sha256, and its user xattrs.
listing() {
	(cd "$1" && find . -mindepth 1 -printf '%y %m %s %l %P\n' | LC_ALL=C sort &&
		find . -type f -exec sha256sum {} + | LC_ALL=C sort -k2 &&
		timeout 10 python3 -c '
import os
for top, dirs, files in sorted(os.walk(".")):
	for name in sorted(dirs + files):
		path = os.path.join(top, name)
		for key in sorted(os.listxattr(path, follow_symlinks=False)):
			if key.startswith("user."):
				print(path, key, os.getxattr(path, key, follow_symlinks=False))
')
}

# A tree of every kind a manifest holds and a commit keeps: a file, an
# empty one, an executable, a hardlink, a symlink, a fifo, directories of
# their own modes, a name of more than ASCII, and an xattr; and a socket,
# which it leaves out.
tree=$root/tree
mkdir -p "$tree/usr/bin" "$tree/etc" "$tree/srv/deep/er"
printf 'hello\n' > "$tree/etc/greeting"
printf '#!/bin/sh\necho hi\n' > "$tree/usr/bin/hi"
chmod 755 "$tree/usr/bin/hi"
# setuid and setgid, which a chown of the user's own file clears.
printf '#!/bin/sh\necho id\n' > "$tree/usr/bin/setid"
chmod 6755 "$tree/usr/bin/setid"
: > "$tree/empty"
ln -s ../etc/greeting "$tree/usr/link"
ln "$tree/etc/greeting" "$tree/etc/again"
mkfifo "$tree/pipe"
printf 'deep\n' > "$tree/srv/deep/er/file"
# A path that is UTF-8 and not ASCII: a-ring, a-umlaut, o-umlaut.
printf 'unicode\n' > "$tree/srv/$(printf '\303\245\303\244\303\266')"
chmod 750 "$tree/etc"
chmod 711 "$tree/srv/deep"
timeout 10 python3 -c '
import os, socket, sys
os.setxattr(sys.argv[1] + "/etc/greeting", "user.note", b"a note")
# Bound by a name relative to its directory, which a deep $BUILD_DIR
# would otherwise make longer than a socket address holds.
os.chdir(sys.argv[1] + "/srv")
s = socket.socket(socket.AF_UNIX)
s.bind("sock")
' "$tree"

expect 0 '^one/tree:1 sha256:[0-9a-f]{64}$' "$hull" commit "$tree" one/tree:1
cases=$((cases + 1))
printf '%s\n' "$out" | grep -q 'srv/sock: a socket, which a manifest cannot hold, left out' ||
	fail "a socket was not said to be left out" "$out"
first=$(hash_of one/tree:1)

# The manifest is the schema's: the whole of it, and each entry, which
# situc does not read inside the whole, verified apart, and the entries
# in the order of their paths.
cases=$((cases + 2))
manifest=$store/manifests/sha256/$first
timeout 30 python3 -c '
import sys
data = open(sys.argv[1], "rb").read()
def atom(at):
	colon = data.index(b":", at)
	n = int(data[at:colon])
	return colon + 1 + n
def form(at):
	if data[at:at + 1] != b"(":
		return atom(at)
	at += 1
	while data[at:at + 1] != b")":
		at = form(at)
	return at + 1
hexed = lambda b: " ".join("%02X" % x for x in b)
out = open(sys.argv[2], "w")
out.write("manifest whole %s\n" % hexed(data))
start = data.index(b"(7:entries") + len(b"(7:entries")
at = start
count = 0
paths = []
while data[at:at + 1] == b"(":
	end = form(at)
	out.write("entry e%d %s\n" % (count, hexed(data[at:end])))
	key = data.index(b"(4:path", at) + len(b"(4:path")
	paths.append(data[data.index(b":", key) + 1:atom(key)])
	count += 1
	at = end
# A.2 orders the entries by path, bytewise, each path once.
sys.exit(0 if paths == sorted(set(paths)) else 1)
' "$manifest" "$root/manifest.vectors" ||
	fail "the manifest's entries are not in the order of their paths" ""
entries=$(grep -c '^entry ' "$root/manifest.vectors")
verified=$(timeout 900 "$situc" verify manifest/manifest.situ "$root/manifest.vectors" 2>&1)
printf '%s\n' "$verified" | grep -q "^situc: $((entries + 1)) vectors conform to manifest/manifest.situ" &&
	[ "$entries" = 15 ] ||
	fail "the manifest, or one of its $entries entries, is not the schema's" "$verified"

# Its identity is the tree's: the same for a copy, and for one whose
# mtimes have moved; another for one whose content has.
cp -a "$tree" "$root/copy"
touch -d '2001-01-01' "$root/copy/etc/greeting" "$root/copy/usr"
expect 0 '' "$hull" commit "$root/copy" one/copy
cases=$((cases + 1))
[ "$(hash_of one/copy)" = "$first" ] ||
	fail "a copy of the tree, its mtimes moved, is another manifest" "$(hash_of one/copy) $first"
objects=$(find "$store/objects" -type f | wc -l)
printf 'changed\n' > "$root/copy/etc/greeting"
expect 0 '1 new' "$hull" commit "$root/copy" one/changed
cases=$((cases + 1))
[ "$(hash_of one/changed)" != "$first" ] &&
	[ "$(find "$store/objects" -type f | wc -l)" = $((objects + 1)) ] ||
	fail "a change made no new manifest, or more than one new object" \
		"$(hash_of one/changed); $objects then $(find "$store/objects" -type f | wc -l)"
# Objects are read-only, executable where their file was.
cases=$((cases + 1))
modes=$(find "$store/objects" -type f -printf '%m\n' | sort -u | tr '\n' ' ')
[ "$modes" = "444 555 " ] || fail "objects have modes $modes, wanted 444 and 555" ""

# Materialized, it is the tree again, but for the socket left out and the
# hardlink, which is two files of the same content.
expect 0 '' "$hull" materialize one/tree:1 "$root/out"
cases=$((cases + 1))
rm -f "$tree/srv/sock"
committed=$(listing "$tree")
got=$(listing "$root/out")
[ "$committed" = "$got" ] || fail "the materialized tree is not the committed one" \
	"$(printf '%s\n' "$committed" > "$root/want"; printf '%s\n' "$got" > "$root/got"; diff "$root/want" "$root/got")"
cases=$((cases + 1))
[ "$(stat -c %i "$root/out/etc/greeting")" != "$(stat -c %i "$root/out/etc/again")" ] ||
	fail "a hardlink came back as one" ""
# A machine's / is a directory anyone may enter: the tree root is 0755,
# not the 0700 it is built under. A non-root uid in a build step cannot
# traverse a 0700 root -- EACCES on execve of a binary beneath it -- so
# apt's download sandbox and any maintainer script that drops privilege
# fail there. netcfgd, 2026-10-25.
cases=$((cases + 1))
[ "$(stat -c %a "$root/out")" = 755 ] ||
	fail "the materialized tree's root is mode $(stat -c %a "$root/out"), not 755" ""
# Every mtime the stored one, epoch 0 (A.2), and not the checkout's
# moment: apt sends a list's mtime as If-Modified-Since, so lists stamped
# "now" were answered 304 and their expired InRelease kept.
cases=$((cases + 1))
stamped=$(find "$root/out" -printf '%Ts %p\n' | grep -v '^0 ' | head -3)
[ -z "$stamped" ] || fail "a materialized path's mtime is not epoch 0" "$stamped"
# Every path is the user's, group too, where a setgid directory above
# would give its own: a machine's namespace maps the user's group alone.
mkdir -p "$root/sgid"
chmod 2775 "$root/sgid"
other=$(id -G | tr ' ' '\n' | grep -vx "$(id -g)" | head -1)
[ -n "$other" ] && chgrp "$other" "$root/sgid"
expect 0 '' "$hull" materialize one/tree:1 "$root/sgid/out"
cases=$((cases + 1))
groups=$(find "$root/sgid/out" -mindepth 1 ! -group "$(id -g)" | head -3)
[ -z "$groups" ] || fail "a materialized path kept a group other than the user's" "$groups"

# What is refused: a target that is not empty, a ref that is not, and a
# name that is not one.
expect 1 'it is not empty' "$hull" materialize one/tree:1 "$root/out"
expect 1 'no such ref' "$hull" materialize one/nope "$root/out2"
expect 1 'a ref is names of' "$hull" commit "$tree" ../out
expect 1 'a ref is names of' "$hull" commit "$tree" 'one/a b'
expect 1 'No such file' "$hull" commit "$root/nowhere" one/nowhere

# What the store holds is checked as it is read: an object that is not
# its name, and a manifest that is not its name.
corrupt() { # FILE: one byte of it changed, the file being read-only
	chmod u+w "$1"
	printf 'X' | dd of="$1" bs=1 seek=0 conv=notrunc 2> /dev/null
	chmod u-w "$1"
}
greeting=$(sha256sum < "$tree/etc/greeting" | cut -d' ' -f1)
object=$store/objects/sha256/$(printf '%.2s' "$greeting")/$greeting
cp -p "$object" "$root/object.saved"
corrupt "$object"
expect 1 'its content is not the object its name says' "$hull" materialize one/tree:1 "$root/bad1"
chmod u+w "$object"
cp -p "$root/object.saved" "$object"
cp -p "$manifest" "$root/manifest.saved"
corrupt "$manifest"
expect 1 'its bytes are not the manifest its name says' "$hull" materialize one/tree:1 "$root/bad2"
chmod u+w "$manifest"
cp -p "$root/manifest.saved" "$manifest"

# A manifest cannot write outside its target: one whose symlink leads out
# and whose next entry goes through it is refused there, and nothing is
# written where it led; nor is a path with `..` taken.
mkdir -p "$root/outside"
crafted() { # NAME CASE: a manifest of CASE, stored, as ref NAME
	timeout 10 python3 -c '
import hashlib, os, sys
store, ref, case, object_hex, outside = sys.argv[1:6]
obj = b"32:" + bytes.fromhex(object_hex)
atom = lambda b: str(len(b)).encode() + b":" + b
reg = lambda path: (b"(5:entry(4:kind3:reg)(4:mode3:420)(6:object" + obj +
                    b")(5:owner4:root)(4:path" + atom(path) + b")(4:size1:6))")
if case == "link":
	entries = (b"(5:entry(4:kind7:symlink)(4:mode3:511)(5:owner4:root)(4:path1:a)(6:target" +
	           atom(outside.encode()) + b"))" + reg(b"a/f"))
elif case == "unsorted":
	entries = reg(b"b") + reg(b"a")
else:
	entries = reg(b"../f")
body = (b"(8:manifest(4:arch5:amd64)(7:entries" + entries +
        b")(6:schema1:1)(5:stats(10:file_count1:0)(12:object_count1:0)(10:total_size1:0)))")
name = hashlib.sha256(body).hexdigest()
with open(os.path.join(store, "manifests/sha256", name), "wb") as f:
	f.write(body)
link = os.path.join(store, "refs", ref)
os.makedirs(os.path.dirname(link), exist_ok=True)
os.symlink("../../manifests/sha256/" + name, link)
' "$store" "$1" "$2" "$greeting" "$root/outside"
}
crafted evil/link link
expect 1 'a/f: its directory is not one beneath the target' "$hull" materialize evil/link "$root/evil1"
crafted evil/up up
expect 1 'an entry that is not one' "$hull" materialize evil/up "$root/evil2"
cases=$((cases + 1))
[ -z "$(ls -A "$root/outside")" ] && [ ! -e "$root/f" ] ||
	fail "a manifest wrote outside its target" "$(ls -A "$root/outside"; ls "$root")"
rm -f "$store/refs/evil/link" "$store/refs/evil/up"

# gc: what no ref reaches goes, and what one still does stays, the
# objects the two trees share among them.
expect 0 '^REF ' "$hull" images
expect 0 'one/changed' "$hull" images
rm -f "$store/refs/one/changed"
# And what a checkout that went left in tmp/, its directories read-only.
mkdir -p "$store/tmp/checkout-left/d"
printf 'x\n' > "$store/tmp/checkout-left/d/f"
chmod 555 "$store/tmp/checkout-left/d" "$store/tmp/checkout-left"
changed=$(sha256sum < "$root/copy/etc/greeting" | cut -d' ' -f1)
expect 0 '^store: removed 3 manifests, 1 objects and 0 checkouts no ref reaches$' "$hull" gc
cases=$((cases + 1))
[ ! -e "$store/tmp/checkout-left" ] || fail "gc left a read-only tree in tmp/" ""
cases=$((cases + 1))
[ ! -e "$store/objects/sha256/$(printf '%.2s' "$changed")/$changed" ] && [ -e "$object" ] &&
	[ -e "$manifest" ] ||
	fail "gc took what a ref reaches, or left what none does" "$(find "$store" -type f | sort)"
expect 0 '' "$hull" materialize one/tree:1 "$root/after"
cases=$((cases + 1))
got=$(listing "$root/after")
[ "$got" = "$committed" ] || fail "a tree materialized after gc is not the tree" \
	"$(printf '%s\n' "$committed" > "$root/want"; printf '%s\n' "$got" > "$root/got"; diff "$root/want" "$root/got")"

# manifest compile: the view's way back. Showing a manifest and compiling
# that view reproduces its canonical bytes, so its name -- the octets of an
# object's sha256, the strings of a path and the bare atoms all made
# canonical again. An edit gives a new identity; a view that is not a
# (manifest ...), or not an s-expression, is refused.
ref_hash=$(readlink "$store/refs/one/tree:1" | sed 's|.*/|sha256:|')
got=$("$hull" manifest show one/tree:1 | "$hull" manifest compile 2>&1)
cases=$((cases + 1))
[ "$got" = "$ref_hash" ] ||
	fail "compile of a shown manifest did not reproduce its name" "got $got, the ref is $ref_hash"
edited=$("$hull" manifest show one/tree:1 | sed 's/(arch [^)]*)/(arch hulltest)/' |
	"$hull" manifest compile 2>&1)
cases=$((cases + 1))
{ [ "$edited" != "$ref_hash" ] && printf '%s\n' "$edited" | grep -Eq '^sha256:[0-9a-f]{64}$'; } ||
	fail "an edited view did not get a new identity" "ref $ref_hash, edited $edited"
expect 1 'is not a .manifest' sh -c 'printf "(teapot)\n" | '"$hull"' manifest compile'
expect 1 'not a readable' sh -c 'printf "((( nope\n" | '"$hull"' manifest compile'

# diff: nothing between a tree and its copy, nor between a tree and the
# tree materialized from it, committed again; a manifest named by its hash
# as a ref is.
expect 0 '' "$hull" commit "$root/after" one/after
cases=$((cases + 1))
out=$(timeout 60 "$hull" diff one/tree:1 one/after 2>&1)
got=$?
[ "$got" = 0 ] && [ -z "$out" ] ||
	fail "a materialized tree, committed again, differs from its own: $got" "$out"
cases=$((cases + 1))
out=$(timeout 60 "$hull" diff "sha256:$first" one/copy 2>&1)
got=$?
[ "$got" = 0 ] && [ -z "$out" ] || fail "a manifest named by its hash differs from its copy: $got" "$out"
expect 0 '' "$hull" materialize "sha256:$first" "$root/byhash"
# Each kind of change, said once for its path, in path order: a kind, a
# mode, a content, a path gone and three come, one with a newline in its
# name and one with a quote and a backslash, an xattr, and a symlink's
# target.
cp -a "$root/after" "$root/more"
rm "$root/more/empty" "$root/more/srv/deep/er/file" "$root/more/usr/link"
mkdir "$root/more/empty"
chmod 600 "$root/more/etc/again"
printf 'other\n' > "$root/more/etc/greeting"
printf 'new\n' > "$root/more/srv/new"
printf 'quoted\n' > "$root/more/srv/q\"b\\s"
printf 'two\n' > "$root/more/srv/two
lines"
ln -s ../etc/again "$root/more/usr/link"
timeout 10 python3 -c '
import os, sys
os.setxattr(sys.argv[1], "user.note", b"another")
' "$root/more/usr/bin/hi"
expect 0 '' "$hull" commit "$root/more" one/more
cases=$((cases + 1))
out=$(timeout 60 "$hull" diff one/after one/more 2>&1)
got=$?
mode() { printf '%04o' "0$(stat -c %a "$1")"; }
wanted=$(printf '%s\n' \
	"~ empty: kind reg -> dir, mode $(mode "$root/after/empty") -> $(mode "$root/more/empty")" \
	"~ etc/again: mode $(mode "$root/after/etc/again") -> 0600" \
	'~ etc/greeting: content' \
	'- srv/deep/er/file' \
	'+ srv/new' \
	'+ srv/q"b\134s' \
	'+ srv/two\012lines' \
	'~ usr/bin/hi: xattrs' \
	'~ usr/link: target ../etc/greeting -> ../etc/again')
[ "$got" = 1 ] && [ "$out" = "$wanted" ] ||
	fail "diff said other than each change, or did not exit 1: $got" \
		"$(printf '%s\n' "$wanted" > "$root/want"; printf '%s\n' "$out" > "$root/got"; diff "$root/want" "$root/got")"
# The tree's own arch, said on a line of its own.
expect 0 '' "$hull" commit --arch armhf "$root/after" one/arm
cases=$((cases + 1))
out=$(timeout 60 "$hull" diff one/after one/arm 2>&1)
got=$?
[ "$got" = 1 ] && printf '%s\n' "$out" | grep -Eqx 'arch [a-z0-9_]+ -> armhf' &&
	[ "$(printf '%s\n' "$out" | wc -l)" = 1 ] || fail "diff did not say the arch alone: $got" "$out"
# What diff refuses, with 2: a ref that is not, a hash that is not one, and
# one the store has no manifest of; and no ref is named as a hash is.
expect 2 'no such ref' "$hull" diff one/nope one/copy
expect 2 'a manifest is sha256: and 64 lowercase hex digits' "$hull" diff sha256:abc one/copy
expect 2 'No such file' "$hull" diff \
	sha256:0000000000000000000000000000000000000000000000000000000000000000 one/copy
expect 1 'a ref is names of' "$hull" commit "$tree" sha256:mine
# Nor does it take a manifest whose entries are not in path order, which
# is not one of ours, rather than say a change it could not have.
crafted evil/unsorted unsorted
expect 2 'an entry with no path, or out of order' "$hull" diff one/copy evil/unsorted
rm -f "$store/refs/evil/unsorted"

# manifest show: A.1's readable view, read back by a reader of the test's
# own, apart from hull's, as the canonical bytes the manifest's name is the
# hash of; one/more has a name with a newline and an xattr that is not
# text. The view is text, printable, and an entry a line, so that two views
# diff by entry.
cases=$((cases + 1))
timeout 60 "$hull" manifest show one/more > "$root/view" 2>&1
read_back=$(timeout 30 python3 -c '
import hashlib, sys
t = open(sys.argv[1], "rb").read()
at = 0
def blank():
	global at
	while at < len(t) and t[at:at + 1] in (b" ", b"\n", b"\t"):
		at += 1
def form():
	global at
	blank()
	c = t[at:at + 1]
	if c == b"(":
		at += 1
		out = b"("
		blank()
		while t[at:at + 1] != b")":
			out += form()
			blank()
		at += 1
		return out + b")"
	if c == b"\"":
		at += 1
		value = b""
		while t[at:at + 1] != b"\"":
			if t[at:at + 1] == b"\\":
				value += {b"n": b"\n", b"t": b"\t"}.get(t[at + 1:at + 2], t[at + 1:at + 2])
				at += 2
			else:
				value += t[at:at + 1]
				at += 1
		at += 1
	elif c == b"#":
		end = t.index(b"#", at + 1)
		value = bytes.fromhex(t[at + 1:end].decode())
		at = end + 1
	else:
		start = at
		while at < len(t) and t[at:at + 1] not in b" \n\t()\";":
			at += 1
		value = t[start:at]
	return str(len(value)).encode() + b":" + value
# Text to be read: UTF-8, and no control byte but the line breaks.
text = t.decode("utf-8", "replace")
printable = "\ufffd" not in text and all(c == "\n" or ord(c) >= 0x20 and c != "\x7f" for c in text)
print(hashlib.sha256(form()).hexdigest() if printable else "unprintable")
' "$root/view" 2>&1)
[ "$read_back" = "$(hash_of one/more)" ] &&
	[ "$(grep -c '^    (entry ' "$root/view")" = "$(find "$root/more" -mindepth 1 -printf x | wc -c)" ] ||
	fail "the view does not read back as its manifest, or is not an entry a line" \
		"$read_back $(hash_of one/more); $(head -5 "$root/view")"
# A path is a string, as A.2 has it, though a token would read back too.
cases=$((cases + 1))
grep -q '(path "etc")' "$root/view" || fail "the view gives a path other than as a string" ""
# tag: a second ref to a manifest, by its ref or its hash, replacing what
# the ref named; -d removes a ref and leaves its manifest, for gc.
expect 0 '^one/tagged sha256:[0-9a-f]{64}$' "$hull" tag one/more one/tagged
cases=$((cases + 1))
[ "$(hash_of one/tagged)" = "$(hash_of one/more)" ] || fail "a tag names another manifest" ""
expect 0 '' "$hull" tag "sha256:$first" one/tagged
cases=$((cases + 1))
[ "$(hash_of one/tagged)" = "$first" ] || fail "a tag by hash, over a ref, did not replace it" ""
expect 0 '' "$hull" tag -d one/tagged
cases=$((cases + 1))
[ -z "$(hash_of one/tagged)" ] && [ -e "$store/manifests/sha256/$first" ] ||
	fail "tag -d left the ref, or took its manifest" "$(hash_of one/tagged)"
expect 1 'no such ref' "$hull" tag -d one/tagged
# An image by any of docker's spellings of it, and by no other image's.
spelled() { # PULLED-AS FOUND-AS...
	as=$1
	shift
	expect 0 '' "$hull" tag one/tree:1 "$as"
	for named in "$@"; do
		expect 0 'manifest' "$hull" manifest show "$named"
	done
	expect 0 '' "$hull" tag -d "$as"
}
spelled docker.io/library/pg:latest pg pg:latest library/pg docker.io/pg docker.io/library/pg
spelled pg:17 docker.io/library/pg:17 library/pg:17
spelled app/web docker.io/app/web:latest
spelled ghcr.io/a/b ghcr.io/a/b:latest
expect 0 '' "$hull" tag one/tree:1 docker.io/library/pg:17
for named in pg pg:16 other/pg:17 ghcr.io/library/pg:17; do
	expect 1 'no such ref' "$hull" manifest show "$named"
done
expect 0 '' "$hull" tag -d docker.io/library/pg:17
expect 1 'no such ref' "$hull" tag one/nope one/tagged
expect 1 'a ref is names of' "$hull" tag one/more ../out
expect 1 'a ref is names of' "$hull" tag one/more sha256:mine
expect 1 'No such file' "$hull" tag \
	sha256:0000000000000000000000000000000000000000000000000000000000000000 one/tagged
expect 1 'no such ref' "$hull" manifest show one/nope

# commit --tar: a tar of engine/tree.c's shape, made here by Python's own
# tarfile, its owners kept as the tar gives them, 0:0 as root and others
# as their ids -- root's file in another group, /etc/shadow's, among them -- as a machine's export carries what it saw while no file of
# another owner is on the disk: a file of 101's and a directory, a symlink,
# a name too long for ustar and an xattr, both by pax. Cut short, it is
# refused and names nothing.
timeout 30 python3 - "$root/owned.tar" <<'PYEOF2'
import io, sys, tarfile
t = tarfile.open(sys.argv[1], "w", format=tarfile.PAX_FORMAT)
def add(name, kind, uid, gid, mode, data=b"", link="", pax=None):
	i = tarfile.TarInfo(name)
	i.type, i.uid, i.gid, i.mode, i.size, i.linkname = kind, uid, gid, mode, len(data), link
	if pax:
		i.pax_headers = pax
	t.addfile(i, io.BytesIO(data) if data else None)
add("etc", tarfile.DIRTYPE, 0, 0, 0o755)
add("etc/owned", tarfile.REGTYPE, 101, 102, 0o640, b"dnsmasq's\n", pax={"SCHILY.xattr.user.note": "kept"})
add("etc/link", tarfile.SYMTYPE, 0, 0, 0o777, link="owned")
add("etc/" + "x" * 120, tarfile.REGTYPE, 0, 0, 0o644, b"long\n")
add("run", tarfile.DIRTYPE, 101, 0, 0o750)
add("etc/shadow", tarfile.REGTYPE, 0, 42, 0o640, b"root's, shadow's\n")
t.close()
PYEOF2
expect 0 '^tarred/1 sha256:[0-9a-f]{64}$' "$hull" commit --tar "$root/owned.tar" tarred/1
# A commit says which hull made it, as a build and a pull do: the builder
# --version names, its version, so a stored image says it for as
# long as it lasts.
expect 0 '^  \(provenance \(builder "hull [0-9]+\.[0-9]{2}(-[0-9]{3})?"\)\)$' \
	"$hull" manifest show tarred/1
timeout 30 "$hull" manifest show tarred/1 > "$root/tarred.view" 2>&1
for want in '(entry (kind dir) (mode 493) (owner root) (path "etc"))' \
	'(owner (gid 102) (uid 101)) (path "etc/owned") (size 10) (xattrs (user.note kept)))' \
	'(entry (kind symlink) (mode 511) (owner root) (path "etc/link") (target "owned"))' \
	"(path \"etc/$(printf 'x%.0s' $(seq 120))\") (size 5))" \
	'(entry (kind dir) (mode 488) (owner (gid 0) (uid 101)) (path "run")))' \
	'(owner (gid 42) (uid 0)) (path "etc/shadow")'; do
	cases=$((cases + 1))
	grep -qF -- "$want" "$root/tarred.view" || fail "a tar's entry is not as it was: $want" \
		"$(cat "$root/tarred.view")"
done
# An entry of the uid the user has on the host is that uid's, not root's:
# a machine's uid 1000 is its own user, who on most hosts shares the
# number with the user running hull, and a build step's useradd lost its
# home's owner to root that way.
timeout 30 python3 - "$root/mine.tar" "$(id -u)" "$(id -g)" <<'PYEOF3'
import sys, tarfile
t = tarfile.open(sys.argv[1], "w", format=tarfile.PAX_FORMAT)
i = tarfile.TarInfo("home/user")
i.type, i.uid, i.gid, i.mode = tarfile.DIRTYPE, int(sys.argv[2]), int(sys.argv[3]), 0o700
t.addfile(i)
t.close()
PYEOF3
expect 0 '^mine/1 sha256:' "$hull" commit --tar "$root/mine.tar" mine/1
expect 0 "\\(owner \\(gid $(id -g)\\) \\(uid $(id -u)\\)\\) \\(path \"home/user\"\\)" \
	"$hull" manifest show mine/1
# Its three entries of other owners materialized as the user's, rootless,
# and said in one line naming the first, not a line an entry, which for a
# distribution's tree was every one of 37,956.
rm -rf "${root:?}/tarredout"
cases=$((cases + 1))
said=$(timeout 30 "$hull" materialize tarred/1 "$root/tarredout" 2>&1 >/dev/null)
[ "$(printf '%s\n' "$said" | grep -c 'owner')" = 1 ] &&
	printf '%s\n' "$said" | grep -q "^hull: materialize: 3 entries' owner kept as the user's, etc/owned's among them" ||
	fail "other owners materialized were not said once" "$said"
chmod -R u+w "$root/tarredout" 2>/dev/null
rm -rf "${root:?}/tarredout"
head -c 1500 "$root/owned.tar" > "$root/cut.tar"
expect 1 'commit: the tree.s tar: (it ends before its end|a pax header could not be read)$' "$hull" commit --tar "$root/cut.tar" tarred/cut
expect 1 'no such ref' "$hull" manifest show tarred/cut
# And one whole to its last entry but without the two blocks of zeroes
# that end a tar, as one whose writer died between entries would be.
timeout 30 python3 -c '
import sys
data = open(sys.argv[1], "rb").read().rstrip(b"\0")
data += b"\0" * (-len(data) % 512)
open(sys.argv[2], "wb").write(data)' "$root/owned.tar" "$root/unended.tar"
expect 1 'commit: the tree.s tar: it ends before its end$' "$hull" commit --tar "$root/unended.tar" tarred/unended
expect 1 'no such ref' "$hull" manifest show tarred/unended
# Each common writer's way of naming: `tar -C DIR -cf X .`'s, every name
# from ./ and the root itself ./, the root not an entry; POSIX ustar's,
# a long name split into its prefix; and GNU's, a long name and a long
# link target as records of their own.
timeout 30 python3 - "$root" <<'PYEOF3'
import io, sys, tarfile
long_dir = "d" * 90 + "/" + "e" * 40
for name, fmt in (("dotted", tarfile.GNU_FORMAT), ("ustar", tarfile.USTAR_FORMAT),
                  ("gnu", tarfile.GNU_FORMAT)):
	t = tarfile.open(sys.argv[1] + "/" + name + ".tar", "w", format=fmt)
	def add(path, kind, data=b"", link=""):
		i = tarfile.TarInfo(path)
		i.type, i.mode, i.size, i.linkname = kind, 0o755 if kind == tarfile.DIRTYPE else 0o644, len(data), link
		t.addfile(i, io.BytesIO(data) if data else None)
	if name == "dotted":
		add("./", tarfile.DIRTYPE)
		add("./etc", tarfile.DIRTYPE)
		add("./etc/motd", tarfile.REGTYPE, b"hi\n")
	else:
		add(long_dir, tarfile.DIRTYPE)
		add(long_dir + "/file", tarfile.REGTYPE, b"deep\n")
		if name == "gnu":
			add("link", tarfile.SYMTYPE, link=long_dir + "/file")
	t.close()
PYEOF3
long_dir="$(printf 'd%.0s' $(seq 90))/$(printf 'e%.0s' $(seq 40))"
expect 0 '' "$hull" commit --tar "$root/dotted.tar" tarnames/dotted
expect 0 '\(path "etc/motd"\)' "$hull" manifest show tarnames/dotted
cases=$((cases + 1))
timeout 30 "$hull" manifest show tarnames/dotted | grep -qE '\(path "\.?/?"\)|\(path "\./' &&
	fail "a tar named from ./ kept ./ or the root as an entry" "$(timeout 30 "$hull" manifest show tarnames/dotted)"
expect 0 '' "$hull" commit --tar "$root/ustar.tar" tarnames/ustar
expect 0 "\\(path \"$long_dir/file\"\\)" "$hull" manifest show tarnames/ustar
expect 0 '' "$hull" commit --tar "$root/gnu.tar" tarnames/gnu
expect 0 "\\(path \"$long_dir/file\"\\)" "$hull" manifest show tarnames/gnu
expect 0 "\\(target \"$long_dir/file\"\\)" "$hull" manifest show tarnames/gnu
# A real system's tar, GNU tar's of `. ./boot`: a hard link, bzcat to
# bzip2, committed as the file it names, where it was once left out and
# the system missing bzcat; boot's tree given twice, one entry each, the
# later, and said, where a build on it failed "boot: File exists"; and a
# hard link to a file the tar does not hold refused.
rm -rf "${root:?}/sys"
mkdir -p "$root/sys/bin" "$root/sys/boot"
printf 'bzip2\n' > "$root/sys/bin/bzip2"
chmod 755 "$root/sys/bin/bzip2"
ln "$root/sys/bin/bzip2" "$root/sys/bin/bzcat"
printf 'kernel\n' > "$root/sys/boot/vmlinuz"
tar --numeric-owner -cpf "$root/sys.tar" -C "$root/sys" . ./boot
cases=$((cases + 1))
tar -tvf "$root/sys.tar" | grep -qE '^h.* \./bin/bz(cat|ip2) link to \./bin/bz(ip2|cat)$' ||
	fail "GNU tar gave no hard link to test with" "$(tar -tvf "$root/sys.tar")"
cases=$((cases + 1))
said=$(timeout 30 "$hull" commit --tar "$root/sys.tar" tarnames/sys 2>&1)
[ $? = 0 ] && printf '%s\n' "$said" | grep -q '^hull: commit: boot: given twice, the later kept' &&
	! printf '%s\n' "$said" | grep -q 'left out' ||
	fail "a tar of hard links and a repeated name was not committed whole" "$said"
timeout 30 "$hull" manifest show tarnames/sys > "$root/sys.view" 2>&1
cases=$((cases + 1))
bzip2_entry=$(grep -o '(kind reg) (mode 493) (object #[0-9a-f]*#) (owner [^"]*(path "bin/bzip2") (size 6)' "$root/sys.view")
[ -n "$bzip2_entry" ] && grep -qF -- "$(printf '%s' "$bzip2_entry" | sed 's|bin/bzip2|bin/bzcat|')" "$root/sys.view" ||
	fail "a hard link is not the file it names" "$(cat "$root/sys.view")"
for once in '(path "boot")' '(path "boot/vmlinuz")'; do
	cases=$((cases + 1))
	[ "$(grep -oF -- "$once" "$root/sys.view" | wc -l)" = 1 ] ||
		fail "a path the tar gave twice is not one entry: $once" "$(cat "$root/sys.view")"
done
rm -rf "${root:?}/sysout"
expect 0 '' "$hull" materialize tarnames/sys "$root/sysout"
cases=$((cases + 1))
[ "$(cat "$root/sysout/bin/bzcat" 2>&1)" = bzip2 ] && [ -x "$root/sysout/bin/bzcat" ] &&
	[ "$(cat "$root/sysout/boot/vmlinuz" 2>&1)" = kernel ] ||
	fail "a hard link materialized is not its file" "$(ls -lR "$root/sysout" 2>&1)"
chmod -R u+w "$root/sysout" 2>/dev/null
rm -rf "${root:?}/sysout" "${root:?}/sys"
timeout 30 python3 - "$root/dangling.tar" <<'PYEOF4'
import sys, tarfile
t = tarfile.open(sys.argv[1], "w", format=tarfile.GNU_FORMAT)
i = tarfile.TarInfo("bin/bzcat")
i.type, i.linkname, i.mode = tarfile.LNKTYPE, "bin/bzip2", 0o755
t.addfile(i)
t.close()
PYEOF4
expect 1 'commit: bin/bzcat: a hard link to a file the tar does not hold$' \
	"$hull" commit --tar "$root/dangling.tar" tarnames/dangling
expect 1 'no such ref' "$hull" manifest show tarnames/dangling
# pax's global header, as `git archive` writes one first: read past, not
# taken for an entry -- its data was once read as a header, its comment
# printed as a path left out -- and the files after it kept. A v7 tar's
# regular file, type NUL, and POSIX's contiguous file, type 7, are
# regular files. A sparse file, by GNU's old type S or by pax's
# GNU.sparse keys, is refused: its data is a map and pieces, which read
# as its bytes would be another file.
timeout 30 python3 - "$root" <<'PYEOF5'
import io, sys, tarfile
t = tarfile.open(sys.argv[1] + "/global.tar", "w", format=tarfile.PAX_FORMAT,
                 pax_headers={"comment": "95cbfcef7807243e4e12995736119c353e1136fe" * 20})
for name, kind in (("v7", b"\0"), ("contiguous", tarfile.CONTTYPE), ("plain", tarfile.REGTYPE)):
	i = tarfile.TarInfo(name)
	i.type, i.mode, i.size = kind, 0o644, len(name) + 1
	t.addfile(i, io.BytesIO(name.encode() + b"\n"))
t.close()
PYEOF5
cases=$((cases + 1))
said=$(timeout 30 "$hull" commit --tar "$root/global.tar" tarnames/global 2>&1)
[ $? = 0 ] && ! printf '%s\n' "$said" | grep -q 'left out' ||
	fail "a tar with a pax global header was not read whole" "$said"
timeout 30 "$hull" manifest show tarnames/global > "$root/global.view" 2>&1
for want in '(path "v7") (size 3)' '(path "contiguous") (size 11)' '(path "plain") (size 6)'; do
	cases=$((cases + 1))
	grep -qF -- "$want" "$root/global.view" || fail "a regular file of an old type is not kept: $want" \
		"$(cat "$root/global.view")"
done
rm -rf "${root:?}/sparse"
mkdir -p "$root/sparse"
printf 'head' > "$root/sparse/holes"
truncate -s 1M "$root/sparse/holes"
printf 'tail' >> "$root/sparse/holes"
tar --sparse --format=gnu -cf "$root/sparse-gnu.tar" -C "$root/sparse" holes
tar --sparse --format=posix -cf "$root/sparse-pax.tar" -C "$root/sparse" holes
expect 1 'commit: holes: a sparse file, which hull does not read' \
	"$hull" commit --tar "$root/sparse-gnu.tar" tarnames/sparse-gnu
expect 1 'a sparse file, which hull does not read' \
	"$hull" commit --tar "$root/sparse-pax.tar" tarnames/sparse-pax
expect 1 'no such ref' "$hull" manifest show tarnames/sparse-pax
rm -rf "${root:?}/sparse"

# A pack (section 3.13): a stored tree as one file and back -- the same
# bytes for the same tree, its manifest's hash printed and kept, a tree
# unpacked equal to the one packed; and a pack with one byte of an object
# changed, or cut short, refused, no ref made.
expect 0 '^'"$root"'/one\.hull sha256:[0-9a-f]{64}$' "$hull" pack one/tree:1 "$root/one.hull"
expect 0 '' "$hull" pack one/tree:1 "$root/again.hull"
cases=$((cases + 1))
cmp -s "$root/one.hull" "$root/again.hull" || fail "one tree packed twice gave two packs" ""
packed=$(timeout 30 "$hull" manifest show one/tree:1 2>&1 | head -1)
rm -rf "${root:?}/unpacked"
expect 0 '^pack/[0-9a-f]{32} sha256:[0-9a-f]{64}$' "$hull" unpack "$root/one.hull" "$root/unpacked"
rm -rf "${root:?}/direct"
expect 0 '' "$hull" materialize one/tree:1 "$root/direct"
# Every entry's path, kind, mode and size the same, and every file's
# bytes; diff cannot compare the tree's fifo, which the listing does.
cases=$((cases + 1))
[ "$(cd "$root/direct" && find . -printf '%P %y %m %s\n' | sort)" = \
  "$(cd "$root/unpacked" && find . -printf '%P %y %m %s\n' | sort)" ] &&
	diff -r --no-dereference -x pipe "$root/direct" "$root/unpacked" > /dev/null 2>&1 ||
	fail "a tree unpacked is not the tree packed" \
		"$(diff -r --no-dereference -x pipe "$root/direct" "$root/unpacked" 2>&1 | head)"
cases=$((cases + 1))
[ "$(head -c 8 "$root/one.hull")" = HULLPACK ] || fail "a pack does not open with its magic" ""
size=$(stat -c %s "$root/one.hull")
timeout 30 python3 -c '
import sys
data = bytearray(open(sys.argv[1], "rb").read())
data[-3] ^= 0xff
open(sys.argv[2], "wb").write(data)' "$root/one.hull" "$root/bad.hull"
head -c $((size - 7)) "$root/one.hull" > "$root/cut.hull"
# Intact bytes under another name: the first index entry's digest, its
# last byte changed, so zstd's own checksum passes and only the object's
# digest can refuse it.
timeout 30 python3 -c '
import sys
data = bytearray(open(sys.argv[1], "rb").read())
data[32 + 31] ^= 0x01
open(sys.argv[2], "wb").write(data)' "$root/one.hull" "$root/renamed.hull"
rm -rf "${root:?}/badout" "${root:?}/cutout"
expect 1 'unpack: an object of the pack is cut or not what its index says' "$hull" unpack "$root/bad.hull" "$root/badout"
expect 1 'unpack: an object of the pack is cut or not what its index says' "$hull" unpack "$root/cut.hull" "$root/cutout"
expect 1 'unpack: it is not a Hull pack' "$hull" unpack "$root/owned.tar" "$root/cutout"
expect 1 'unpack: [0-9a-f]{64}: the object.s bytes are not the object its name says' \
	"$hull" unpack "$root/renamed.hull" "$root/cutout"
# Goal 1 for a pack: said as text by `hull inspect` -- its index, the
# manifest's hash the one the pack printed, the manifest in A.1's
# readable view -- and its bytes held to store/pack.situ by situc, apart
# from the code that wrote them; a pack cut short said as one, not as
# its index says.
packhash=$(timeout 30 "$hull" pack one/tree:1 "$root/inspect.hull" 2>&1 | sed -n 's/.* sha256://p')
expect 0 "^manifest sha256:$packhash [0-9]+ bytes, frame [0-9]+\$" "$hull" inspect "$root/one.hull"
expect 0 '^object sha256:[0-9a-f]{64} (plain|executable) [0-9]+ bytes, frame [0-9]+ at 0$' "$hull" inspect "$root/one.hull"
expect 0 '^data [0-9]+ bytes compressed of [0-9]+, as the index says$' "$hull" inspect "$root/one.hull"
expect 0 '^\(manifest$' "$hull" inspect "$root/one.hull"
expect 1 'NOT as the index says' "$hull" inspect "$root/cut.hull"
# The pack whole, and each index entry alone given the data's length as
# its `room`, which situc reads only so: an entry takes an argument, so
# inside the whole pack it is not read element by element. A frame past
# that room is refused, and an index with its first two entries swapped.
room=$(timeout 30 python3 -c '
import sys
data = open(sys.argv[1], "rb").read()
count = int.from_bytes(data[12:16], "big")
frame = int.from_bytes(data[24:32], "big")
open(sys.argv[2], "w").write("pack whole %s\n" % data.hex())
out = open(sys.argv[3], "w")
for i in range(count):
	at = 32 + i * 57
	out.write("index_entry e%d %s\n" % (i, data[at:at + 57].hex()))
swapped = bytearray(data)
swapped[32:89], swapped[89:146] = data[89:146], data[32:89]
open(sys.argv[4], "w").write("pack swapped %s\n" % swapped.hex())
print(len(data) - 32 - count * 57 - frame)
' "$root/one.hull" "$root/pack.vectors" "$root/entries.vectors" "$root/swapped.vectors")
verified=$(timeout 900 "$situc" verify store/pack.situ "$root/pack.vectors" 2>&1)
cases=$((cases + 1))
printf '%s\n' "$verified" | grep -q "^situc: 1 vectors conform to store/pack.situ" ||
	fail "a pack is not store/pack.situ's" "$verified"
verified=$(timeout 900 "$situc" verify --arg "room=$room" store/pack.situ "$root/entries.vectors" 2>&1)
cases=$((cases + 1))
printf '%s\n' "$verified" | grep -q "^situc: $(grep -c '' "$root/entries.vectors") vectors conform to store/pack.situ" ||
	fail "an entry of a pack's index is not store/pack.situ's" "$verified"
verified=$(timeout 900 "$situc" verify --arg room=1 store/pack.situ "$root/entries.vectors" 2>&1)
cases=$((cases + 1))
printf '%s\n' "$verified" | grep -q 'index_entry: frame_outside_data' ||
	fail "a frame past the data's end conformed to store/pack.situ" "$verified"
verified=$(timeout 900 "$situc" verify store/pack.situ "$root/swapped.vectors" 2>&1)
cases=$((cases + 1))
printf '%s\n' "$verified" | grep -q 'element 1 is not above the one before' ||
	fail "a pack whose index's digests do not ascend conformed to store/pack.situ" "$verified"
timeout 30 python3 -c '
import sys
data = bytearray(open(sys.argv[1], "rb").read())
data[11] = 3
open(sys.argv[2], "w").write("pack whole %s\n" % data.hex())' "$root/one.hull" "$root/pack2.vectors"
verified=$(timeout 900 "$situc" verify store/pack.situ "$root/pack2.vectors" 2>&1)
cases=$((cases + 1))
! printf '%s\n' "$verified" | grep -q 'vectors conform' ||
	fail "a pack of version 3 conformed to store/pack.situ" "$verified"
# A pack against a base: a second version of the tree, one file changed
# and one added, packed without the objects the first names, for a store
# that holds the first -- what a new version moves to a host with the old.
# Into a store of its own, standing for that host: refused, naming the
# base, where the base is not there; after the base's own pack, the second
# version, equal to the tree; and holding only the two objects it adds.
rm -rf "${root:?}/second" "${root:?}/otherhost" "${root:?}/fromdelta"
cp -a "$root/direct" "$root/second"
chmod -R u+w "$root/second"
printf 'changed\n' > "$root/second/etc/greeting"
printf 'added\n' > "$root/second/added"
expect 0 '^second/tree:1 sha256:' "$hull" commit "$root/second" second/tree:1
expect 0 '' "$hull" pack second/tree:1 "$root/second.hull"
expect 0 '' "$hull" pack --against one/tree:1 second/tree:1 "$root/delta.hull"
# The header's count of objects, bytes 12 to 15: the two that changed.
cases=$((cases + 1))
held=$(od -An -tu1 -j12 -N4 "$root/delta.hull" | awk '{ print $1 * 16777216 + $2 * 65536 + $3 * 256 + $4 }')
[ "$held" = 2 ] || fail "a pack against a base holds $held objects, not the 2 that changed" ""
mkdir -p "$root/otherhost"
expect 1 'unpack: .*neither the pack nor this store holds' \
	env XDG_DATA_HOME="$root/otherhost" "$hull" unpack "$root/delta.hull" "$root/fromdelta"
expect 0 '' env XDG_DATA_HOME="$root/otherhost" "$hull" unpack "$root/one.hull" "$root/otherhost/base"
expect 0 '' env XDG_DATA_HOME="$root/otherhost" "$hull" unpack "$root/delta.hull" "$root/fromdelta"
listing "$root/second" > "$root/second.list"
listing "$root/fromdelta" > "$root/fromdelta.list"
cases=$((cases + 1))
cmp -s "$root/second.list" "$root/fromdelta.list" ||
	fail "a pack against a base, unpacked after it, is not the tree" \
		"$(diff "$root/second.list" "$root/fromdelta.list" 2>&1 | head)"
expect 1 'pack: no/such:1: no such ref' "$hull" pack --against no/such:1 second/tree:1 "$root/none.hull"
# What a file held stays where its new pack or tar is not made whole: a ref
# misspelt had it emptied, and then removed.
printf 'the last release\n' > "$root/release"
expect 1 'pack: no/such:1: no such ref' "$hull" pack no/such:1 "$root/release"
expect 1 'export: no/such:1: no such ref' "$hull" export --tar no/such:1 "$root/release"
cases=$((cases + 1))
[ "$(cat "$root/release")" = 'the last release' ] && ! ls "$root"/release.part-* > /dev/null 2>&1 ||
	fail "a pack or a tar that was not made took the file's place" "$(ls -l "$root"/release*)"
# Within a file (Appendix C): a large file of the base's, a byte of it
# changed, packed as a recipe against the base's object -- the pack
# version 2, its object said a recipe, and much smaller than the file --
# and unpacked after the base, byte for byte; without the base, refused
# naming it.
timeout 30 python3 -c '
import os, sys
data = bytearray(os.urandom(1 << 20))
open(sys.argv[1], "wb").write(data)
data[600000] ^= 0xff
open(sys.argv[2], "wb").write(data)' "$root/second/big" "$root/big2"
expect 0 '^second/tree:2 sha256:' "$hull" commit "$root/second" second/tree:2
cp "$root/big2" "$root/second/big"
expect 0 '^second/tree:3 sha256:' "$hull" commit "$root/second" second/tree:3
expect 0 '' "$hull" pack --against second/tree:2 second/tree:3 "$root/chunked.hull"
expect 0 '^version 2$' "$hull" inspect "$root/chunked.hull"
expect 0 '^object sha256:[0-9a-f]{64} plain, a recipe against the base.s 1048576 bytes' \
	"$hull" inspect "$root/chunked.hull"
cases=$((cases + 1))
[ "$(stat -c %s "$root/chunked.hull")" -lt 262144 ] ||
	fail "a byte changed in a 1 MiB file packed $(stat -c %s "$root/chunked.hull") bytes" ""
expect 0 '' "$hull" pack second/tree:2 "$root/second2.hull"
rm -rf "${root:?}/otherhost2" "${root:?}/fromchunked"
mkdir -p "$root/otherhost2"
expect 1 'unpack: a recipe of the pack names a base object this store does not hold' \
	env XDG_DATA_HOME="$root/otherhost2" "$hull" unpack "$root/chunked.hull" "$root/fromchunked"
expect 0 '' env XDG_DATA_HOME="$root/otherhost2" "$hull" unpack "$root/second2.hull" "$root/otherhost2/base"
expect 0 '' env XDG_DATA_HOME="$root/otherhost2" "$hull" unpack "$root/chunked.hull" "$root/fromchunked"
cases=$((cases + 1))
cmp -s "$root/big2" "$root/fromchunked/big" ||
	fail "a file unpacked from its recipe is not the file" "$(cmp "$root/big2" "$root/fromchunked/big" 2>&1)"
timeout 30 python3 -c '
import sys
data = open(sys.argv[1], "rb").read()
open(sys.argv[2], "w").write("pack whole %s\n" % data.hex())' "$root/chunked.hull" "$root/chunked.vectors"
verified=$(timeout 900 "$situc" verify store/pack.situ "$root/chunked.vectors" 2>&1)
cases=$((cases + 1))
printf '%s\n' "$verified" | grep -q '^situc: 1 vectors conform to store/pack.situ' ||
	fail "a pack of recipes is not store/pack.situ's" "$verified"
rm -f "$root/chunked.vectors"
chmod -R u+w "$root/otherhost2" "$root/fromchunked" 2>/dev/null
rm -rf "${root:?}/otherhost2" "${root:?}/fromchunked"
rm -f "$root/big2" "$root/chunked.hull" "$root/second2.hull" "$root/second/big"
chmod -R u+w "$root/second" "$root/otherhost" "$root/fromdelta" 2>/dev/null
rm -rf "${root:?}/second" "${root:?}/otherhost" "${root:?}/fromdelta"
rm -f "$root/second.hull" "$root/delta.hull" "$root/second.list" "$root/fromdelta.list" "$root/none.hull"

# hull export --tar: the same tree as a tar anything reads, for someone
# without hull -- extracted by GNU tar, with its xattrs, equal to the tree
# materialized; through zstd where the name says so, the same tar inside;
# to stdout for -, the same bytes; and nothing left where the tree is not.
rm -rf "${root:?}/fromtar"
mkdir -p "$root/fromtar"
expect 0 '' "$hull" export --tar one/tree:1 "$root/one.tar"
expect 0 '' "$hull" export --tar one/tree:1 "$root/one.tar.zst"
cases=$((cases + 1))
tar -p --xattrs --xattrs-include='user.*' -xf "$root/one.tar" -C "$root/fromtar" 2>/dev/null
listing "$root/direct" > "$root/direct.list"
listing "$root/fromtar" > "$root/fromtar.list"
cmp -s "$root/direct.list" "$root/fromtar.list" ||
	fail "a tree exported as a tar is not the tree" \
		"$(diff "$root/direct.list" "$root/fromtar.list" 2>&1 | head)"
cases=$((cases + 1))
timeout 30 zstd -dqc "$root/one.tar.zst" 2>/dev/null | cmp -s - "$root/one.tar" ||
	fail "an exported .tar.zst is not the tar compressed" ""
cases=$((cases + 1))
timeout 30 "$hull" export --tar one/tree:1 - 2>/dev/null | cmp -s - "$root/one.tar" ||
	fail "hull export --tar to stdout is not the same tar" ""
expect 1 'export: no/such:1: no such ref' "$hull" export --tar no/such:1 "$root/none.tar"
cases=$((cases + 1))
[ ! -e "$root/none.tar" ] || fail "a failed export --tar left its file" ""
chmod -R u+w "$root/fromtar" 2>/dev/null
rm -rf "${root:?}/fromtar"
rm -f "$root/one.tar" "$root/one.tar.zst" "$root/direct.list" "$root/fromtar.list"
rm -f "$root/one.hull" "$root/again.hull" "$root/bad.hull" "$root/cut.hull" "$root/renamed.hull"
chmod -R u+w "$root/unpacked" "$root/direct" 2>/dev/null
rm -rf "${root:?}/unpacked" "${root:?}/direct"

# The composefs image (section 3.2), read apart from hull and from the
# kernel by erofs-utils where it is installed: fsck finds nothing wrong,
# and dump.erofs reads each kind of entry as it was committed -- a regular
# file its size, owner and mode with no data of its own, chunked, and the
# redirect to its object; a symlink its target; a directory its entries.
if command -v fsck.erofs > /dev/null && command -v dump.erofs > /dev/null; then
	rm -rf "$root/cfs"
	mkdir -p "$root/cfs/a/deep"
	printf 'hello\n' > "$root/cfs/a/hello"
	head -c 50000 /dev/zero | tr '\0' x > "$root/cfs/a/big"
	chmod 640 "$root/cfs/a/big"
	ln -s hello "$root/cfs/a/link"
	for i in $(seq 1 400); do printf '%s' "$i" > "$root/cfs/a/deep/n-$i"; done
	"$hull" commit "$root/cfs" cfs/t:1 > /dev/null 2>&1
	expect 0 '' "$hull" manifest composefs cfs/t:1 "$root/cfs.erofs"
	expect 0 '' fsck.erofs "$root/cfs.erofs"
	expect 0 '^Size: 50000 ' dump.erofs --path=/a/big "$root/cfs.erofs"
	expect 0 'Access: 0640' dump.erofs --path=/a/big "$root/cfs.erofs"
	expect 0 'Layout: 4 ' dump.erofs --path=/a/big "$root/cfs.erofs"
	expect 0 'Uid: 0 +Gid: 0' dump.erofs --path=/a/big "$root/cfs.erofs"
	expect 0 '^Size: 5 ' dump.erofs --path=/a/link "$root/cfs.erofs"
	expect 0 'n-400' dump.erofs --path=/a/deep --ls "$root/cfs.erofs"
	expect 1 'File exists' "$hull" manifest composefs cfs/t:1 "$root/cfs.erofs"
	rm -rf "$root/cfs" "$root/cfs.erofs"
else
	printf 'store: the composefs image not read apart: no erofs-utils\n'
fi

# The test's core leaves once idle, before its directory goes.
tries=0
while [ -S "$XDG_RUNTIME_DIR/hull/core.sock" ] && [ "$tries" -lt 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
chmod -R u+w "${dir:?}"
rm -rf "${dir:?}"
cases=$((cases + 1))
[ ! -e "$dir" ] || fail "the test's own directory could not be removed" "$(ls -R "$dir" | head)"
printf 'store: %d cases, %d failed\n' "$cases" "$failures"
[ "$failures" = 0 ]
