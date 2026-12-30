#!/bin/sh
# pull_test.sh -- section 3.5's `hull pull` and `hull push` against a
# registry of the test's own, test/registry.py, over TLS with a certificate
# the test makes,
# so that nothing reaches the network: the token, the redirect to another
# host, chunks, an index, whiteouts, an opaque directory, a read-only one,
# a symlinked one, a hardlink, a long name, an xattr, a device, a layer not
# compressed, and what a pull refuses. The pulled image is then run.
#
# Its arguments are build/hull, the probe, which the image carries, and the
# situc a pulled manifest is verified with, against manifest/manifest.situ.
# Everything is under $BUILD_DIR/test/pull, removed at its start and its
# end; the registries serve 300 seconds at most and are stopped at the end,
# and every command runs under `timeout`.

set -u

hull=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
probe=$(cd "$(dirname "$2")" && pwd)/$(basename "$2")
situc=$3
here=$(cd "$(dirname "$0")" && pwd)
dir=${BUILD_DIR:?}/test/pull
case $dir in
*/test/pull) ;;
*) echo "pull_test: $dir is not a test/pull directory" >&2; exit 2 ;;
esac
[ ! -e "$dir" ] || chmod -R u+w "${dir:?}"
rm -rf "${dir:?}"
mkdir -p "$dir/data" "$dir/run" "$dir/registry" "$dir/wrong"
chmod 700 "$dir/run"
root=$(cd "$dir" && pwd)
XDG_DATA_HOME=$root/data
XDG_RUNTIME_DIR=$root/run
# The account's own credentials are not read: a home of the test's own,
# and no auth file but those a case names.
HOME=$root/home
XDG_CONFIG_HOME=$root/home/.config
mkdir -p "$HOME"
export HOME XDG_CONFIG_HOME
unset DOCKER_CONFIG REGISTRY_AUTH_FILE
DOCKER_HOST=unix://$root/run/no-docker.sock
HULL_CORE_IDLE=1
export XDG_DATA_HOME XDG_RUNTIME_DIR DOCKER_HOST HULL_CORE_IDLE
store=$root/data/hull/store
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
	out=$(timeout 120 "$@" 2>&1)
	got=$?
	if [ "$got" != "$want" ]; then
		fail "$* exited $got, wanted $want" "$out"
	elif ! printf '%s\n' "$out" | grep -Eq -- "$pattern"; then
		fail "$*: no line matches /$pattern/" "$out"
	fi
}

case $(uname -m) in
x86_64) arch=amd64 ;;
aarch64) arch=arm64 ;;
*) arch=$(uname -m) ;;
esac

# A CA of the test's own, and two certificates it signs: the registry's,
# for 127.0.0.1 and localhost, and one for a name the registry is not.
make_cert() { # NAME SAN
	timeout 30 openssl req -new -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes \
		-subj "/CN=$1" -keyout "$root/$1.key" -out "$root/$1.csr" 2> /dev/null &&
	printf 'subjectAltName=%s\n' "$2" > "$root/$1.ext" &&
	timeout 30 openssl x509 -req -in "$root/$1.csr" -CA "$root/ca.pem" -CAkey "$root/ca.key" \
		-CAcreateserial -days 1 -extfile "$root/$1.ext" -out "$root/$1.pem" 2> /dev/null
}
timeout 30 openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -days 1 \
	-subj /CN=hull-test-ca -keyout "$root/ca.key" -out "$root/ca.pem" 2> /dev/null &&
	make_cert registry 'IP:127.0.0.1,DNS:localhost,DNS:registry.invalid,DNS:auth.invalid' &&
	make_cert wrong 'DNS:wrong.invalid' ||
	{ echo "pull_test: the test's certificates could not be made" >&2; exit 2; }
# And a CA nobody signed the registry with.
timeout 30 openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -days 1 \
	-subj /CN=other-ca -keyout "$root/other.key" -out "$root/other.pem" 2> /dev/null

timeout 60 python3 "$here/registry.py" build "$root/registry" "$probe" "$arch" ||
	{ echo "pull_test: the test's images could not be built" >&2; exit 2; }
ln -s ../registry/blobs "$root/wrong/blobs"
ln -s ../registry/repos "$root/wrong/repos"
# Longer than the suite ever takes, as registry.py's own LIFE: situc's verify
# alone is a minute of processor time, five of a host's at load 120, and at
# 300 s the registry was gone and 79 cases after it refused.
(exec timeout -k 2 2400 python3 "$here/registry.py" serve "$root/registry" "$root/registry.pem" \
	"$root/registry.key" 2> "$root/registry.log") &
server=$!
(exec timeout -k 2 2400 python3 "$here/registry.py" serve "$root/wrong" "$root/wrong.pem" \
	"$root/wrong.key" 2> "$root/wrong.log") &
wrong_server=$!
# Each stopped at the end by its pid, timeout's, which passes the TERM on;
# the pid's command is read again first, in case it has gone to another.
stop_servers() {
	for pid in $server $wrong_server ${plain_server:-} ${far_server:-} ${proxy_server:-}; do
		if [ -r "/proc/$pid/cmdline" ] &&
		   tr '\0' ' ' < "/proc/$pid/cmdline" | grep -q '^timeout .*registry\.py serve'; then
			kill "$pid" 2> /dev/null
		fi
	done
	wait "$server" "$wrong_server" ${plain_server:-} ${far_server:-} ${proxy_server:-} 2> /dev/null
}
trap stop_servers EXIT
tries=0
until [ -s "$root/registry/port" ] && [ -s "$root/wrong/port" ] || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
port=$(cat "$root/registry/port" 2> /dev/null)
wrong_port=$(cat "$root/wrong/port" 2> /dev/null)
[ -n "$port" ] && [ -n "$wrong_port" ] ||
	{ echo "pull_test: the registry did not start" >&2; cat "$root/registry.log" >&2; exit 2; }
SSL_CERT_FILE=$root/ca.pem
export SSL_CERT_FILE
unset SSL_CERT_DIR
image=127.0.0.1:$port/test/image:1

# The pull: a token for the manifest, the index narrowed to this arch,
# each blob redirected to localhost, which refuses the token, three
# layers, the last not compressed, and the device said and left out.
expect 0 "^127\\.0\\.0\\.1:$port/test/image:1 sha256:[0-9a-f]{64}\$" "$hull" pull "$image"
pulled=$out
cases=$((cases + 1))
printf '%s\n' "$pulled" | grep -q 'layer 3 of 3' &&
	printf '%s\n' "$pulled" | grep -q 'dev/null: a device, which is not made rootless, left out' ||
	fail "the pull did not apply three layers, or did not say the device" "$pulled"
cases=$((cases + 1))
printf '%s\n' "$pulled" | grep -q '^hull: pull: odd: a tar entry of type Z, left out$' ||
	fail "an entry of an unknown kind was not said and left out" "$pulled"
expect 1 'holes: a sparse file, which hull does not read' "$hull" pull "127.0.0.1:$port/test/sparse:1"
cases=$((cases + 1))
grep -q 'a token sent where it was not given' "$root/registry.log" &&
	fail "the token went to a host that was not the registry" "" || :
expect 0 '' "$hull" materialize "$image" "$root/out"

# What the layers made, in order: a file replaced and its hardlink keeping
# the old content, a whiteout, an opaque directory, a write through a
# symlinked directory and one through an absolute symlink, both in the
# tree, a read-only directory written by a later layer, a long name, an
# xattr, an uncompressed layer's file, and no device.
check() { # WHAT CONDITION...
	what=$1
	shift
	cases=$((cases + 1))
	"$@" || fail "$what" "$(cd "$root/out" && find . | sort | head -40)"
}
check "a file a later layer replaced" [ "$(cat "$root/out/etc/greeting")" = replaced ]
check "the file after an entry of an unknown kind" [ "$(cat "$root/out/etc/after-odd")" = after ]
check "the replaced file's mode" [ "$(stat -c %a "$root/out/etc/greeting")" = 600 ]
check "a hardlink to a replaced file kept its content" [ "$(cat "$root/out/etc/again")" = hello ]
check "a whiteout" [ ! -e "$root/out/etc/gone" ]
check "an opaque directory" [ "$(ls "$root/out/opaque" | tr '\n' ' ')" = "early new " ]
check "a file through a symlinked directory" [ "$(cat "$root/out/usr/lib/libx")" = libx ]
check "the symlinked directory" [ "$(readlink "$root/out/lib")" = usr/lib ]
check "a file through an absolute symlink, in the tree's root" \
	[ "$(cat "$root/out/rooted")" = rooted ]
check "a read-only directory's mode" [ "$(stat -c %a "$root/out/ro")" = 555 ]
check "a read-only directory written by a later layer" [ -e "$root/out/ro/added" ]
check "a read-only directory's own file" [ -e "$root/out/ro/inside" ]
check "a long name" [ "$(cat "$root/out"/deep/d*/file)" = long ]
check "an xattr" [ "$(timeout 10 python3 -c 'import os, sys
print(os.getxattr(sys.argv[1], "user.note").decode())' "$root/out/etc/noted" 2>&1)" = "a note" ]
check "an uncompressed layer" [ "$(cat "$root/out/srv/plain")" = plain ]
check "a device made" [ ! -e "$root/out/dev/null" ]

# The config's defaults are A.4's runtime, in canonical order, and A.5's
# provenance says who made it and from where: the six digests fetched,
# index, manifest, config and three layers, and the registry as named. The
# manifest is the schema's, verified apart from the code that wrote it.
expect 0 '^  \(runtime \(cmd from-config cwd env GREETING\) \(entrypoint /probe say\) \(env \(GREETING hi\) \(PATH /bin\)\) \(ports 53/udp 80/tcp\) \(stop_signal SIGTERM\) \(user 1000\) \(volumes /data\) \(workdir /etc\)\)$' \
	"$hull" manifest show "$image"
cases=$((cases + 1))
printf '%s\n' "$out" | grep -Eq "^  \(provenance \(builder \"hull [^\"]+\"\) \(oci \(digests( sha256:[0-9a-f]{64}){6}\) \(registry 127\.0\.0\.1:$port/test/image\)\)\)\$" ||
	fail "the provenance is not the builder, six digests and the registry" "$out"
cases=$((cases + 1))
tree_hex=$(printf '%s\n' "$pulled" | sed -n 's/^.* sha256:\([0-9a-f]\{64\}\)$/\1/p' | tail -1)
printf 'manifest pulled %s\n' "$(od -An -v -tx1 "$store/manifests/sha256/$tree_hex" | tr -s ' \n' '  ' | sed 's/^ //; s/ $//' | tr a-f A-F)" \
	> "$root/pulled.vectors"
verified=$(timeout 900 "$situc" verify "$here/../manifest/manifest.situ" "$root/pulled.vectors" 2>&1)
printf '%s\n' "$verified" | grep -q '^situc: 1 vectors conform to' ||
	fail "the pulled manifest is not the schema's" "$verified"
# A config that names no workdir: `/`, which the schema requires one of.
expect 0 '' "$hull" pull "127.0.0.1:$port/test/bad:real" plain/1
expect 0 '^  \(runtime \(cmd /probe\) \(workdir /\)\)$' "$hull" manifest show plain/1
# A machine that names no command runs the image's, entrypoint and then
# command, in its workdir, with its env, and as its user.
printf '(machine (source "%s") (backend chroot) (hostname "defaults"))\n' "$image" \
	> "$root/defaults.conf"
expect 0 '^cwd=/etc$' sh -c 'cd / && exec "$0" run -f "$1"' "$hull" "$root/defaults.conf"
cases=$((cases + 1))
printf '%s\n' "$out" | grep -qx 'from-config' && printf '%s\n' "$out" | grep -qx 'GREETING=hi' ||
	fail "the image's command or env was not as its config says" "$out"
printf '(machine (source "%s") (backend chroot) (hostname "asimage") (command "/probe" "uid"))\n' \
	"$image" > "$root/asimage.conf"
expect 0 '^uid=1000$' sh -c 'cd / && exec "$0" run -f "$1"' "$hull" "$root/asimage.conf"
# And what the machine says is its own.
printf '(machine (source "%s") (backend chroot) (hostname "own") %s)\n' "$image" \
	'(workdir "/") (env (GREETING "mine"))' > "$root/own.conf"
expect 0 '^GREETING=mine$' sh -c 'cd / && exec "$0" run -f "$1"' "$hull" "$root/own.conf"
cases=$((cases + 1))
printf '%s\n' "$out" | grep -qx 'cwd=/' || fail "the machine's own workdir did not win" "$out"
# A diff says the runtime and the provenance, against the same tree
# committed again, which has neither, and nothing of its entries.
expect 0 '' "$hull" commit "$root/out" again/1
expect 1 '' "$hull" diff "$image" again/1
cases=$((cases + 1))
[ "$out" = "$(printf 'runtime removed\nprovenance')" ] ||
	fail "diff did not say the runtime and the provenance alone" "$out"

# push: the tree as one layer, its runtime as the config, put under a tag;
# pulled back, it is the tree it was, its provenance alone another. Pushed
# again, the same digest, and no blob sent, the registry having each.
pushed=127.0.0.1:$port/test/pushed:1
expect 0 "^127\\.0\\.0\\.1:$port/test/pushed:1 sha256:[0-9a-f]{64}\$" "$hull" push "$image" "$pushed"
push_digest=$(printf '%s\n' "$out" | sed -n 's/^.* \(sha256:[0-9a-f]\{64\}\)$/\1/p')
uploads=$(wc -l < "$root/registry/uploads")
# The layer as a reader apart from hull's sees it, Python's gzip and
# tarfile: every member root's at time 0, directories as `name/`, the
# xattr there, and the config's diff_id the tar's own hash.
cases=$((cases + 1))
seen=$(timeout 30 python3 -c '
import gzip, hashlib, io, json, os, sys, tarfile
blobs = sys.argv[1]
manifest = json.load(open(os.path.join(blobs, sys.argv[2])))
config = json.load(open(os.path.join(blobs, manifest["config"]["digest"])))
raw = gzip.decompress(open(os.path.join(blobs, manifest["layers"][0]["digest"]), "rb").read())
problems = []
if config["rootfs"]["diff_ids"] != ["sha256:" + hashlib.sha256(raw).hexdigest()]:
	problems.append("diff_id")
names = []
for m in tarfile.open(fileobj=io.BytesIO(raw)):
	names.append(m.name)
	if m.uid or m.gid or m.mtime:
		problems.append("owner or time of " + m.name)
	if m.name == "etc/noted" and m.pax_headers.get("SCHILY.xattr.user.note") != "a note":
		problems.append("xattr")
if "etc/noted" not in names or "ro" not in names:
	problems.append("names " + " ".join(names[:5]))
print(" ".join(problems) or "ok")
' "$root/registry/blobs" "$push_digest" 2>&1)
[ "$seen" = ok ] || fail "the pushed layer, read apart from hull, is not the tree" "$seen"
expect 0 '' "$hull" pull "$pushed" back/1
expect 1 '' "$hull" diff "$image" back/1
cases=$((cases + 1))
[ "$out" = provenance ] || fail "an image pushed and pulled back is another tree" "$out"
expect 0 'the registry has the layer already' "$hull" push "$image" "$pushed"
cases=$((cases + 1))
printf '%s\n' "$out" | grep -q " $push_digest\$" && [ "$(wc -l < "$root/registry/uploads")" = "$uploads" ] ||
	fail "a second push was another image, or sent a blob again" "$out; $uploads then $(wc -l < "$root/registry/uploads")"
# push --objects and pull --objects (Appendix C): the tree beside its
# image, object by object under TAG.hull, each object a blob named by its
# own hash. A second version, one file changed, sends that file alone; a
# store that has the first fetches that file alone, and the tree it gets
# is the second, its manifest's hash the one committed. An image with no
# .hull tag is pulled as an image.
rm -rf "${root:?}/ov1" "${root:?}/ov2" "${root:?}/objhost" "${root:?}/objtree"
cp -a "$root/out" "$root/ov1"
cp -a "$root/out" "$root/ov2"
chmod -R u+w "$root/ov1" "$root/ov2"
printf 'second version\n' > "$root/ov2/etc/version-file"
printf 'first version\n' > "$root/ov1/etc/version-file"
expect 0 '' "$hull" commit "$root/ov1" obj/v:1
expect 0 '^obj/v:2 sha256:' "$hull" commit "$root/ov2" obj/v:2
v2hash=$(printf '%s\n' "$out" | sed -n 's/^obj\/v:2 sha256://p')
expect 0 '^hull: push: ([0-9]+) of \1 blobs sent, under 127\.0\.0\.1:'"$port"'/test/objs:1\.hull$' \
	"$hull" push --objects obj/v:1 "127.0.0.1:$port/test/objs:1"
expect 0 '^hull: push: 1 of [0-9]+ blobs sent' \
	"$hull" push --objects obj/v:2 "127.0.0.1:$port/test/objs:2"
mkdir -p "$root/objhost"
expect 0 '^hull: pull: ([0-9]+) of \1 blobs fetched' \
	env XDG_DATA_HOME="$root/objhost" "$hull" pull --objects "127.0.0.1:$port/test/objs:1" obj/v:1
expect 0 '^hull: pull: 1 of [0-9]+ blobs fetched' \
	env XDG_DATA_HOME="$root/objhost" "$hull" pull --objects "127.0.0.1:$port/test/objs:2" obj/v:2
cases=$((cases + 1))
printf '%s\n' "$out" | grep -qx "obj/v:2 sha256:$v2hash" ||
	fail "a tree pulled by its objects is not the tree pushed" "$out"
expect 0 '' env XDG_DATA_HOME="$root/objhost" "$hull" materialize obj/v:2 "$root/objtree"
cases=$((cases + 1))
diff -r --no-dereference "$root/ov2" "$root/objtree" > /dev/null 2>&1 ||
	fail "the tree materialized from its objects differs" "$(diff -r --no-dereference "$root/ov2" "$root/objtree" 2>&1 | head)"
expect 0 'has no .*test/pushed:1\.hull, so the image is pulled' \
	env XDG_DATA_HOME="$root/objhost" "$hull" pull --objects "$pushed" back/objs
chmod -R u+w "$root/ov1" "$root/ov2" "$root/objhost" "$root/objtree" 2>/dev/null
rm -rf "${root:?}/ov1" "${root:?}/ov2" "${root:?}/objhost" "${root:?}/objtree"
# A large file goes by its chunks: a byte changed in an 8 MiB file sends
# the chunk or two it falls in, and a store holding the last version under
# the ref fetches only those, cutting its own copy to find the rest; a
# store without it fetches every blob. The tree it makes is the one pushed.
rm -rf "${root:?}/big1" "${root:?}/big2" "${root:?}/bighost" "${root:?}/coldhost" "${root:?}/bigtree"
mkdir -p "$root/big1/data" "$root/bighost" "$root/coldhost"
head -c 8388608 /dev/urandom > "$root/big1/data/disk.img"
printf 'small\n' > "$root/big1/data/note"
cp -a "$root/big1" "$root/big2"
printf 'X' | dd of="$root/big2/data/disk.img" bs=1 seek=4194304 conv=notrunc 2> /dev/null
cmp -s "$root/big1/data/disk.img" "$root/big2/data/disk.img" &&
	printf 'Y' | dd of="$root/big2/data/disk.img" bs=1 seek=4194304 conv=notrunc 2> /dev/null
expect 0 '' "$hull" commit "$root/big1" big/v:1
expect 0 '^big/v:2 sha256:' "$hull" commit "$root/big2" big/v:2
big2hash=$(printf '%s\n' "$out" | sed -n 's/^big\/v:2 sha256://p')
expect 0 '^hull: push: ([0-9]+) of \1 blobs sent' \
	"$hull" push --objects big/v:1 "127.0.0.1:$port/test/big:1"
cases=$((cases + 1))
blobs=$(printf '%s\n' "$out" | sed -n 's/^hull: push: \([0-9]*\) of .*/\1/p')
[ "${blobs:-0}" -ge 4 ] ||
	fail "an 8 MiB file did not go as chunks" "$out"
expect 0 '^hull: push: [12] of [0-9]+ blobs sent' \
	"$hull" push --objects big/v:2 "127.0.0.1:$port/test/big:2"
expect 0 '^hull: pull: ([0-9]+) of \1 blobs fetched' \
	env XDG_DATA_HOME="$root/bighost" "$hull" pull --objects "127.0.0.1:$port/test/big:1" big/now
expect 0 '^hull: pull: [12] of [0-9]+ blobs fetched' \
	env XDG_DATA_HOME="$root/bighost" "$hull" pull --objects "127.0.0.1:$port/test/big:2" big/now
cases=$((cases + 1))
printf '%s\n' "$out" | grep -qx "big/now sha256:$big2hash" ||
	fail "a tree pulled by its chunks is not the tree pushed" "$out"
expect 0 '' env XDG_DATA_HOME="$root/bighost" "$hull" materialize big/now "$root/bigtree"
cases=$((cases + 1))
cmp -s "$root/big2/data/disk.img" "$root/bigtree/data/disk.img" ||
	fail "a file made from its chunks differs from the one pushed" ""
expect 0 '^hull: pull: ([0-9]+) of \1 blobs fetched' \
	env XDG_DATA_HOME="$root/coldhost" "$hull" pull --objects "127.0.0.1:$port/test/big:2" big/now
chmod -R u+w "$root/big1" "$root/big2" "$root/bighost" "$root/coldhost" "$root/bigtree" 2>/dev/null
rm -rf "${root:?}/big1" "${root:?}/big2" "${root:?}/bighost" "${root:?}/coldhost" "${root:?}/bigtree"
# A tree with no runtime pushes with an empty config, and comes back with
# the workdir a pull gives.
expect 0 '' "$hull" push again/1 "127.0.0.1:$port/test/plain:1"
expect 0 '' "$hull" pull "127.0.0.1:$port/test/plain:1" plain/back
expect 1 '' "$hull" diff again/1 plain/back
cases=$((cases + 1))
[ "$out" = "$(printf 'runtime added\nprovenance')" ] ||
	fail "a tree with no runtime did not come back as it went" "$out"
# A tree with owners pushes them: a file of 101's and 102's, committed
# from a tar, is theirs in the layer, as a reader apart from hull's sees.
timeout 30 python3 - "$root/owned.tar" <<'PYEOF2'
import io, sys, tarfile
t = tarfile.open(sys.argv[1], "w", format=tarfile.PAX_FORMAT)
i = tarfile.TarInfo("owned"); i.uid, i.gid, i.mode, i.size = 101, 102, 0o640, 3
t.addfile(i, io.BytesIO(b"hi\n"))
# And one with capabilities, its xattr text as a pax record holds bytes,
# beside an xattr the user can set.
i = tarfile.TarInfo("capable"); i.mode, i.size = 0o755, 3
cap = bytes.fromhex("0100000200040000000000000000000000000000")
i.pax_headers = {"SCHILY.xattr.security.capability": cap.decode("utf-8", "surrogateescape"),
                 "SCHILY.xattr.user.note": "beside"}
t.addfile(i, io.BytesIO(b"yo\n"))
t.close()
PYEOF2
expect 0 '' "$hull" commit --tar "$root/owned.tar" owned/1
expect 0 '' "$hull" push owned/1 "127.0.0.1:$port/test/owned:1"
owned_digest=$(printf '%s\n' "$out" | sed -n 's/^.* \(sha256:[0-9a-f]\{64\}\)$/\1/p')
cases=$((cases + 1))
seen=$(timeout 30 python3 -c '
import gzip, io, json, os, sys, tarfile
blobs = sys.argv[1]
manifest = json.load(open(os.path.join(blobs, sys.argv[2])))
raw = gzip.decompress(open(os.path.join(blobs, manifest["layers"][0]["digest"]), "rb").read())
print(" ".join("%s=%d:%d" % (m.name, m.uid, m.gid) for m in tarfile.open(fileobj=io.BytesIO(raw))))
' "$root/registry/blobs" "$owned_digest" 2>&1)
[ "$seen" = "capable=0:0 owned=101:102" ] || fail "a pushed layer did not keep its owners" "$seen"
# And pulled back, the layer's owners are the tree's again: the same tree
# but for where it came from, and the runtime a pull gives a tree that had
# none, as the plain one above.
expect 0 '' "$hull" pull "127.0.0.1:$port/test/owned:1" owned/back
expect 1 '' "$hull" diff owned/1 owned/back
cases=$((cases + 1))
[ "$out" = "$(printf 'runtime added\nprovenance')" ] ||
	fail "an image's owners and capabilities did not come back with a pull" "$out"
expect 0 '\(path "capable"\) \(size 3\) \(xattrs \(security.capability #0100000200040000000000000000000000000000#\) \(user.note beside\)\)' \
	"$hull" manifest show owned/back
expect 0 "1 file's capabilities left out, capable's among them" "$hull" materialize owned/back "$root/ownedtree"
# An object not its name is not pushed: the layer is checked as it is read.
mkdir -p "$root/tiny"
printf 'tiny\n' > "$root/tiny/file"
expect 0 '' "$hull" commit "$root/tiny" tiny/1
tiny=$(sha256sum < "$root/tiny/file" | cut -d' ' -f1)
tiny_object=$store/objects/sha256/$(printf '%.2s' "$tiny")/$tiny
chmod u+w "$tiny_object"
printf 'TINY\n' > "$tiny_object"
expect 1 'its content is not the object its name says' "$hull" push tiny/1 \
	"127.0.0.1:$port/test/tiny:1"
expect 1 'a push names a tag' "$hull" push "$image" "127.0.0.1:$port/test/pushed@$push_digest"
expect 1 'no such ref' "$hull" push nobody/1 "$pushed"
expect 1 'certificate' env SSL_CERT_FILE="$root/other.pem" "$hull" push "$image" "$pushed"

# Credentials, from the auth files podman and docker keep: none, and a
# registry that wants them is told so; the right ones, by host and by a
# URL of it, for a token and for Basic; wrong ones, refused; and a helper,
# which hull does not run, named. podman's file is read before docker's.
# Neither the password nor its base64 is ever printed, and the blob host,
# which refuses any Authorization, is sent none.
private=127.0.0.1:$port/test/private:1
basic=127.0.0.1:$port/test/basic:1
auth_file() { # FILE KEY AUTH
	mkdir -p "$(dirname "$1")"
	printf '{"auths": {"%s": {"auth": "%s"}}}\n' "$2" "$3" > "$1"
}
expect 1 'the auth files hull reads hold none for it' "$hull" pull "$private" private/none
spoken=$out
auth_file "$root/docker/config.json" "127.0.0.1:$port" dGVzdGVyOnNlY3JldA==
expect 0 '' env DOCKER_CONFIG="$root/docker" "$hull" pull "$private" private/1
spoken="$spoken$out"
expect 0 '' env DOCKER_CONFIG="$root/docker" "$hull" pull "$basic" basic/1
# A realm redirected to another host is not sent the credentials there.
expect 0 '' env DOCKER_CONFIG="$root/docker" "$hull" pull "127.0.0.1:$port/test/hopped:1" hopped/1
spoken="$spoken$out"
expect 1 'the auth files hull reads hold none for it' "$hull" pull "$basic" basic/none
auth_file "$root/url/config.json" "https://127.0.0.1:$port/v2/" dGVzdGVyOnNlY3JldA==
expect 0 '' env DOCKER_CONFIG="$root/url" "$hull" pull "$private" private/url
auth_file "$root/wrong/config.json" "127.0.0.1:$port" dGVzdGVyOndyb25n
expect 1 'it refused the credentials the auth files hold for it' \
	env DOCKER_CONFIG="$root/wrong" "$hull" pull "$private" private/wrong
spoken="$spoken$out"
auth_file "$root/podman.json" "127.0.0.1:$port" dGVzdGVyOnNlY3JldA==
expect 0 '' env REGISTRY_AUTH_FILE="$root/podman.json" DOCKER_CONFIG="$root/wrong" \
	"$hull" pull "$private" private/podman
mkdir -p "$root/helper"
printf '{"credHelpers": {"127.0.0.1:%s": "pass"}}\n' "$port" > "$root/helper/config.json"
expect 1 'docker-credential-pass, which hull does not run' \
	env DOCKER_CONFIG="$root/helper" "$hull" pull "$private" private/helper
expect 0 '' env DOCKER_CONFIG="$root/docker" "$hull" push "$image" "127.0.0.1:$port/test/private-pushed:1"
spoken="$spoken$out"
cases=$((cases + 1))
printf '%s\n' "$spoken" | grep -q 'secret\|dGVzdGVy' && fail "a credential was printed" "$spoken" || :
cases=$((cases + 1))
grep -q 'a token sent where it was not given' "$root/registry.log" &&
	fail "a credential or token went to the blob host" "" || :
expect 1 '' "$hull" diff private/1 basic/1
cases=$((cases + 1))
[ "$out" = provenance ] || fail "the image by token and by Basic are other trees" "$out"
for ref in private/none basic/none private/wrong private/helper; do
	[ ! -e "$store/refs/$ref" ] || fail "a pull refused for its credentials left a ref, $ref" ""
done

# The image runs, its name its source, as J.1's image ref in the store. The
# file is root's alone and the image's USER is not root: docker's answer, and
# a machine that says (user ...) has its own.
printf '(machine (source "%s") (backend chroot) (hostname "pulled") %s)\n' "$image" \
	'(command "/probe" "read" "/etc/greeting")' > "$root/pulled.conf"
expect 0 '^read=Permission denied$' sh -c 'cd / && exec "$0" run -f "$1"' "$hull" "$root/pulled.conf"
printf '(machine (source "%s") (backend chroot) (hostname "pulled") %s)\n' "$image" \
	'(command "/probe" "read" "/etc/greeting") (user "root")' > "$root/pulledroot.conf"
expect 0 '^read=replaced$' sh -c 'cd / && exec "$0" run -f "$1"' "$hull" "$root/pulledroot.conf"

# Pulled again, nothing is new. By the manifest's digest, the same tree
# and defaults, its provenance alone another, having no index to name.
expect 0 ', 0 new,' "$hull" pull "$image"
manifest_digest=$(printf '%s\n' "$pulled" | sed -n 's/^hull: pull: .* is \(sha256:[0-9a-f]*\)$/\1/p')
expect 0 '^by/digest sha256:[0-9a-f]{64}$' "$hull" pull "127.0.0.1:$port/test/image@$manifest_digest" \
	by/digest
expect 1 '' "$hull" diff "$image" by/digest
cases=$((cases + 1))
[ "$out" = provenance ] || fail "a pull by digest is another tree than by tag" "$out"

# What a pull refuses, each before anything is committed: a layer not
# its digest; a symlink out of the tree written through, nothing written
# where it led; a `..`; a truncated zstd layer; an index with no platform for this
# arch, saying those it has; a config for another arch; a layer longer
# than its size; a manifest that is not its digest; a tag not there;
# a peer no CA here trusts; and a certificate for another name.
bad=127.0.0.1:$port/test/bad
expect 1 'its content is not the digest that names it' "$hull" pull "$bad:corrupt"
expect 1 '' "$hull" pull "$bad:escape"
cases=$((cases + 1))
[ -z "$(ls -A "$root/registry/outside")" ] ||
	fail "a layer wrote outside its tree" "$(ls -A "$root/registry/outside")"
expect 1 "a layer's path with \`.\` or \`..\` in it, refused" "$hull" pull "$bad:dotdot"
expect 1 'the layer ends inside (its archive|the file)' "$hull" pull "$bad:zstd"
# A zstd layer under gzip and plain ones: the same tree as the image whose
# first layer is gzip's.
expect 0 "^127\\.0\\.0\\.1:$port/test/image:zstd sha256:[0-9a-f]{64}\$" \
	"$hull" pull "127.0.0.1:$port/test/image:zstd"
expect 0 '' "$hull" materialize "127.0.0.1:$port/test/image:zstd" "$root/outz"
expect 0 '' "$hull" materialize "$image" "$root/outg"
cases=$((cases + 1))
same=$(diff -r --no-dereference "$root/outg" "$root/outz" 2>&1) ||
	fail "a zstd layer unpacked to another tree than its gzip twin" "$same"
expect 1 'linux/s390x, linux/ppc64le' "$hull" pull "$bad:elsewhere"

# HTTPS_PROXY, as Go reads it and so docker: a registry by a name, here one
# the test's proxy sends to the registry's loopback port, is reached by the
# proxy's CONNECT, and TLS is the registry's own through it. Loopback never
# goes by the proxy; NO_PROXY's names do not; a proxy's 407 says how to give
# credentials, which go as Basic, percent-decoded; a 403 is said; a proxy
# of another kind is refused before anything is dialled.
mkdir -p "$root/proxy"
(exec timeout -k 2 2400 python3 "$here/registry.py" serve-proxy "$root/proxy" 2> "$root/proxy.err") &
proxy_server=$!
tries=0
until [ -s "$root/proxy/proxy-port" ] || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
pport=$(cat "$root/proxy/proxy-port" 2> /dev/null)
via="http://127.0.0.1:$pport"
expect 0 "^proxied/1 sha256:[0-9a-f]{64}\$" \
	env https_proxy="$via" "$hull" pull "registry.invalid:$port/test/image:1" proxied/1
check "the pull went by the proxy's CONNECT" \
	grep -qx "CONNECT registry.invalid:$port HTTP/1.1|" "$root/proxy/proxy.log"
expect 1 '' "$hull" diff "$image" proxied/1
cases=$((cases + 1))
[ "$out" = provenance ] || fail "a pull by the proxy is another tree" "$out"
: > "$root/proxy/proxy.log"
expect 0 '' env HTTPS_PROXY="$via" "$hull" pull "$image" proxied/2
expect 1 'registry\.invalid' env https_proxy="$via" no_proxy="example.org, .invalid" \
	"$hull" pull "registry.invalid:$port/test/image:1"
check "loopback and NO_PROXY's names went by no proxy" [ ! -s "$root/proxy/proxy.log" ]
expect 1 "the proxy 127\\.0\\.0\\.1:$pport: answered 407 to CONNECT auth\\.invalid:$port, wanting credentials" \
	env https_proxy="$via" "$hull" pull "auth.invalid:$port/test/image:1"
expect 0 '' env https_proxy="http://u%40x:p@127.0.0.1:$pport/" \
	"$hull" pull "auth.invalid:$port/test/image:1" proxied/3
check "the credentials went as Basic" \
	grep -qx "CONNECT auth.invalid:$port HTTP/1.1|Basic dUB4OnA=" "$root/proxy/proxy.log"
expect 1 "answered 403 to CONNECT denied\\.invalid:$port\$" \
	env https_proxy="127.0.0.1:$pport" "$hull" pull "denied.invalid:$port/test/image:1"
expect 1 'HTTPS_PROXY: names a proxy of a kind hull does not speak' \
	env https_proxy=socks5://127.0.0.1:1 "$hull" pull "registry.invalid:$port/test/image:1"
expect 1 'the image is for s390x' "$hull" pull "$bad:foreign"
# An image of another arch alone: refused by a plain pull, which narrows
# to the host's, saying the one there is; fetched by --arch; and run as
# that arch, a machine naming none taking the tree's and one naming
# another refused.
expect 1 'linux/riscv64' "$hull" pull "127.0.0.1:$port/test/other:1" other/host
expect 0 '^other/1 sha256:[0-9a-f]{64}$' "$hull" pull --arch riscv64 "127.0.0.1:$port/test/other:1" other/1
printf '(machine (source "other/1") (backend chroot) (command "/probe"))\n' > "$root/other.conf"
expect 0 'arch\.riscv64: emulated' "$hull" plan -f "$root/other.conf"
printf '(machine (source "other/1") (backend chroot) (arch host) (command "/probe"))\n' \
	> "$root/otherhost.conf"
expect 2 "other/1 is a tree of riscv64, and the machine says \\(arch $arch\\)" "$hull" plan -f "$root/otherhost.conf"
expect 1 'its length is not the size the manifest gives' "$hull" pull "$bad:short"
expect 1 'the manifest is not the digest that names it' "$hull" pull "$bad:lying"
expect 1 'not found there' "$hull" pull "127.0.0.1:$port/test/image:nope"
expect 1 'certificate' env SSL_CERT_FILE="$root/other.pem" "$hull" pull "$image" other/ca
expect 1 'certificate|hostname|mismatch' "$hull" pull "127.0.0.1:$wrong_port/test/image:1" wrong/name
expect 1 'its repository is not one' "$hull" pull "127.0.0.1:$port/Test/Image:1"

# Plain HTTP, from this machine's loopback alone. The same registry with no
# TLS: a whole pull, its token and its redirect to localhost included, no
# trust store involved, and a push back. The refusals are the point: the
# certificate cases above stay refused on the loopback, a peer that speaks
# TLS being held to it, and these are the two ways round the rule.
(exec timeout -k 2 2400 python3 "$here/registry.py" serve "$root/registry" plain - 127.0.0.1 plainport \
	2> "$root/plain.log") &
plain_server=$!
elsewhere=$(hostname -I 2> /dev/null | tr ' ' '\n' | grep -v '^127\.' | grep -F . | head -1)
far_server=
if [ -n "$elsewhere" ]; then
	(exec timeout -k 2 2400 python3 "$here/registry.py" serve "$root/registry" plain - "$elsewhere" farport \
		2> "$root/far.log") &
	far_server=$!
fi
tries=0
until [ -s "$root/registry/plainport" ] && { [ -z "$far_server" ] || [ -s "$root/registry/farport" ]; } ||
	[ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
plain_port=$(cat "$root/registry/plainport" 2> /dev/null)
expect 0 'sha256:[0-9a-f]{64}' env -u SSL_CERT_FILE "$hull" pull "127.0.0.1:$plain_port/test/image:1" plain/one
expect 0 'sha256:[0-9a-f]{64}' env -u SSL_CERT_FILE "$hull" pull "localhost:$plain_port/test/image:1" plain/two
cases=$((cases + 1))
[ "$(sed -n 1p "$store/refs/plain/one")" = "$(sed -n 1p "$store/refs/plain/two")" ] &&
	[ -s "$store/refs/plain/one" ] || fail "a pull in plain HTTP took another tree" ""
expect 0 'sha256:[0-9a-f]{64}' "$hull" push plain/one "127.0.0.1:$plain_port/test/pushed-plain:1"
cases=$((cases + 1))
[ -s "$root/registry/repos/test/pushed-plain/tags/1" ] || fail "a push in plain HTTP landed nothing" ""
# A registry elsewhere naming a port on this machine is not followed there.
expect 1 'plain HTTP, named by a registry that is not one' "$hull" pull "127.0.0.1:$port/test/image:toplain"
if [ -n "$far_server" ]; then
	far_port=$(cat "$root/registry/farport" 2> /dev/null)
	# Not the loopback, so no plain: TLS or nothing, however it answers.
	expect 1 "$elsewhere" "$hull" pull "$elsewhere:$far_port/test/image:1" plain/far
	cases=$((cases + 1))
	[ ! -e "$store/refs/plain/far" ] || fail "a pull took plain HTTP from an address elsewhere" ""
else
	printf 'pull: no address but the loopback, plain HTTP from elsewhere not tried\n'
fi
cases=$((cases + 1))
for ref in other/ca wrong/name; do
	[ ! -e "$store/refs/$ref" ] || fail "a refused pull left a ref, $ref" ""
done
cases=$((cases + 1))
[ -z "$(ls -A "$store/tmp" 2> /dev/null)" ] || fail "a pull left its scratch in tmp/" "$(ls "$store/tmp")"

stop_servers
trap - EXIT
# The test's core leaves once idle, before its directory goes.
tries=0
while [ -S "$XDG_RUNTIME_DIR/hull/core.sock" ] && [ "$tries" -lt 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
chmod -R u+w "${dir:?}"
rm -rf "${dir:?}"
cases=$((cases + 1))
[ ! -e "$dir" ] || fail "the test's own directory could not be removed" ""
printf 'pull: %d cases, %d failed\n' "$cases" "$failures"
[ "$failures" = 0 ]
