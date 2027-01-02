#!/bin/sh
# cli_test.sh -- build/hull against small files, held to its exit status
# and to a line of its output.
#
# Each command runs once, under `timeout 10`. The files it writes are the
# ones named in FILES, all in $BUILD_DIR/test/cli, which `make clean`
# removes by name, but for the secrets cases' runtime directory, which
# must be a tmpfs: one mktemp makes under /dev/shm, removed at the exit.
# The first argument is the hull binary.

set -u

hull=$1
dir=${BUILD_DIR:?}/test/cli
mkdir -p "$dir"

# A core of the test's own: hull run starts one here, never in the
# account's own runtime directory, and it leaves a second after its last
# machine and client.
XDG_RUNTIME_DIR=$(cd "${BUILD_DIR:?}" && pwd)/test/run
export XDG_RUNTIME_DIR
# No core of a host's keeper: what is refused without one is tested here.
export HULL_KEEPER=
export HULL_CORE_IDLE=1
# No daemon: the core this suite starts reaches no docker, so that its gc
# looks at nothing of the account's.
DOCKER_HOST=unix://$XDG_RUNTIME_DIR/no-docker.sock
export DOCKER_HOST
# And a store of its own, which gc would otherwise look in, empty at the
# start: what a run that went left would change what gc says it removed.
XDG_DATA_HOME=$(cd "${BUILD_DIR:?}" && pwd)/test/cli-data
export XDG_DATA_HOME
case $XDG_DATA_HOME in
*/test/cli-data) ;;
*) echo "cli_test: $XDG_DATA_HOME is not a test/cli-data directory" >&2; exit 2 ;;
esac
[ ! -e "$XDG_DATA_HOME" ] || chmod -R u+w "${XDG_DATA_HOME:?}"
rm -rf "${XDG_DATA_HOME:?}"
mkdir -p "$XDG_RUNTIME_DIR"
chmod 700 "$XDG_RUNTIME_DIR"
cases=0
failures=0

fail() {
	failures=$((failures + 1))
	printf 'FAIL: %s\n' "$1"
	printf '%s\n' "$2" | sed 's/^/    /'
}

# expect STATUS PATTERN COMMAND...: exits STATUS, and some line of its
# stdout and stderr matches PATTERN (grep -E).
expect() {
	want=$1
	pattern=$2
	shift 2
	cases=$((cases + 1))
	# Only what bounds a hang: DOS alone took 14 s to start and end on a
	# host at load 130, and at 10 its cases failed for the host's sake.
	out=$(timeout "${limit:-60}" "$@" 2>&1)
	got=$?
	limit=60
	if [ "$got" != "$want" ]; then
		fail "$* exited $got, wanted $want" "$out"
	elif ! printf '%s\n' "$out" | grep -Eq -- "$pattern"; then
		fail "$*: no line matches /$pattern/" "$out"
	fi
}

# refute PATTERN COMMAND...: no line of its output matches PATTERN.
refute() {
	pattern=$1
	shift
	cases=$((cases + 1))
	out=$(timeout 60 "$@" 2>&1)
	if printf '%s\n' "$out" | grep -Eq -- "$pattern"; then
		fail "$*: a line matches /$pattern/" "$out"
	fi
}

printf '%s\n' '(machine (source "debian:13") (ports (port (host 8080) (guest 80))))' \
	> "$dir/ref.conf"
printf '%s\n' '(machine (source "dir:./rootfs"))' > "$dir/dir.conf"
printf '%s\n' '(machine (source "dir:.") (fidelity inotify))' > "$dir/inotify.conf"
printf '%s\n' '(machine (source "debian:13") (arch mips64el))' > "$dir/foreign.conf"
printf '%s\n' '(machines (web (source "debian:13")) (db (source "dir:./db") (volumes (volume (block "./db.img") (guest "/img")))))' \
	> "$dir/machines.conf"
printf '%s\n' '(build (base "debian:13"))' > "$dir/build.conf"
printf '%s\n' '(machine (sauce "a"))' > "$dir/bad.conf"
# Section 4's example, as project.md shows it.
awk '/^## 4\. The spec/ { inside = 1 }
     inside && /^```scheme$/ { body = 1; next }
     body && /^```$/ { exit }
     body { print }' project.md > "$dir/example.conf"

# What it says about itself.
# A release, 0.90, or a later build of it, 0.90-001; no commit, which
# would keep two builds of one source from being compared.
expect 0 '^hull [0-9]+\.[0-9]{2}(-[0-9]{3})?$' "$hull" --version
expect 0 '^Copyright \(C\) 2026 Nabeel Sowan <nabeel@vibes\.se>$' "$hull" --version
cases=$((cases + 1))
[ "$(timeout 10 "$hull" --version | grep -c '^commit ')" = 0 ] ||
	fail "--version names a commit" "$(timeout 10 "$hull" --version)"
cases=$((cases + 1))
[ "$(timeout 10 "$hull" --version | head -1)" = "hull $(cat VERSION)" ] ||
	fail "--version's first line lost its shape" "$(timeout 10 "$hull" --version)"
expect 2 '^usage: hull plan' "$hull"
expect 2 '^usage: hull plan' "$hull" frobnicate
expect 0 '^docker: ns \(runs as root\)$' "$hull" engines
expect 0 '^qemu: vm emu$' "$hull" engines
# hull systemd: a user service unit for a machine (section 9). Restart= is
# the spec's (restart ...), a readable symbol the engine's atom accessor
# would miss, so a non-default value is the one to check; the binary and
# conf are absolute, for a boot with neither this PATH nor cwd; a
# (machines ...) file needs the machine named.
printf '%s\n' '(machine (hostname "web") (source "dir:./rootfs") (restart always))' > "$dir/sdunit.conf"
expect 0 '^Restart=always$' "$hull" systemd -f "$dir/sdunit.conf"
expect 0 '^ExecStart=/.*/hull run -f /.*/sdunit\.conf$' "$hull" systemd -f "$dir/sdunit.conf"
expect 0 '^Description=hull machine web$' "$hull" systemd -f "$dir/sdunit.conf"
expect 0 '^WantedBy=default\.target$' "$hull" systemd -f "$dir/sdunit.conf"
printf '%s\n' '(machine (source "dir:./rootfs"))' > "$dir/sdnore.conf"
expect 0 '^Restart=no$' "$hull" systemd -f "$dir/sdnore.conf"
printf '%s\n' '(machines (web (source "dir:./w")) (db (source "dir:./d") (restart on-failure)))' > "$dir/sdmulti.conf"
expect 0 '^ExecStart=/.*/hull run -f /.*/sdmulti\.conf db$' "$hull" systemd -f "$dir/sdmulti.conf" db
expect 0 '^Restart=on-failure$' "$hull" systemd -f "$dir/sdmulti.conf" db
# A path with what systemd reads for its own in it, as one word of its line.
mkdir -p "$dir/my 100% \$HOME"
cp "$dir/sdunit.conf" "$dir/my 100% \$HOME/sdunit.conf"
expect 0 '^ExecStart=/.*/hull run -f "/.*/my 100%% \$\$HOME/sdunit\.conf"$' "$hull" systemd -f "$dir/my 100% \$HOME/sdunit.conf"
expect 0 '^WorkingDirectory=/.*/my 100%% \$HOME$' "$hull" systemd -f "$dir/my 100% \$HOME/sdunit.conf"
expect 125 'name the machine' "$hull" systemd -f "$dir/sdmulti.conf"
expect 125 'no such machine' "$hull" systemd -f "$dir/sdmulti.conf" nope
# hull import: a Dockerfile to a (build ...) form (section 9), best-effort,
# annotating in `;` comments what it cannot translate faithfully. The
# result must stay a valid spec: a trailing annotation must not comment out
# a closing paren, so it is PARSED here (hull plan on a build-only file
# parses it, then says there is only a build), not just grepped.
cat > "$dir/Dockerfile.in" <<'DF'
FROM debian:13-slim AS base
LABEL x=y
ENV A=1 B=2
WORKDIR /srv
RUN apt-get update && \
    apt-get install -y curl
COPY ./app /srv/app
ADD x.tar.gz /srv/
EXPOSE 80 53/udp
USER nobody
ENTRYPOINT ["/srv/app"]
CMD echo hi
HEALTHCHECK CMD true
DF
cat > "$dir/Dockerfile.user" <<'DF'
FROM debian:13-slim AS one
RUN echo as-root
USER app:app
RUN echo as-app
USER root
RUN echo root-again
USER app
FROM debian:13-slim
RUN echo next-stage
DF
"$hull" import "$dir/Dockerfile.user" > "$dir/user.build" 2>&1
cat > "$dir/Dockerfile.copy" <<'DF'
FROM debian:13-slim
RUN apt-get install -y curl
WORKDIR /srv
COPY src/ .
COPY one.txt two.txt ./
COPY --link three.txt sub/
COPY --chown=app:app four.txt /opt/
COPY --chmod=755 run.sh run.sh
COPY --chown=1000 . /all
DF
"$hull" import "$dir/Dockerfile.copy" > "$dir/copy.build" 2>&1
expect 0 '\(run "apt-get install -y curl"\) \(network true\)' cat "$dir/copy.build"
expect 0 '\(from "src/"\) \(to "/srv/"\)' cat "$dir/copy.build"
expect 0 '\(from "one.txt"\) \(to "/srv/"\)' cat "$dir/copy.build"
expect 0 '\(from "three.txt"\) \(to "/srv/sub/"\)' cat "$dir/copy.build"
expect 0 '\(run "for p in ./opt/four.txt.; do .* chown -R .app:app. ' cat "$dir/copy.build"
expect 0 '\(from "run.sh"\) \(to "/srv/run.sh"\)' cat "$dir/copy.build"
expect 0 '\(run "chmod -R .755. ./srv/run.sh."\)' cat "$dir/copy.build"
expect 0 '\(run "chown -R .1000. ./all."\)' cat "$dir/copy.build"
cases=$((cases + 1))
grep -q 'copy flag not translated' "$dir/copy.build" && fail 'a copy flag with a home is said to have none' "$(cat "$dir/copy.build")"
expect 0 '\(run "echo as-app"\) \(network true\) \(user "app:app"\)' cat "$dir/user.build"
expect 0 '\(run "echo as-root"\) \(network true\)\)' cat "$dir/user.build"
expect 0 '\(run "echo root-again"\) \(network true\)\)' cat "$dir/user.build"
expect 0 '\(run "echo next-stage"\) \(network true\)\)' cat "$dir/user.build"
"$hull" import "$dir/Dockerfile.in" > "$dir/imported.build" 2>&1
expect 0 'no machine to plan, only a build' "$hull" plan -f "$dir/imported.build"
gb() {
	cases=$((cases + 1))
	grep -Eq -- "$1" "$dir/imported.build" ||
		fail "import: no line matches /$1/" "$(cat "$dir/imported.build")"
}
gb '\(base "debian:13-slim"\)'
gb '\(run "apt-get update'
gb '\(env \(A "1"\) \(B "2"\)\)'
gb '\(workdir "/srv"\)'
gb '\(ports "80/tcp" "53/udp"\)'
gb '\(copy \(path \(from "\./app"\) \(to "/srv/app"\)\)\)'
gb '\(entrypoint "/srv/app"\)'
gb '\(cmd "/bin/sh" "-c" "echo hi"\)'
gb '; not translated: LABEL'
gb '\(unpack true\)'
gb '; not translated: HEALTHCHECK'
printf 'RUN true\n' > "$dir/nofrom.in"
expect 2 'has no FROM' "$hull" import "$dir/nofrom.in"
mkdir -p "$dir/values"
# The exec form is JSON and nothing but: its escapes read, and a line that
# opens as one and is none, a test in a shell, left whole for the shell.
cat > "$dir/values/exec.in" <<'DF'
FROM debian:13
RUN [ "$A" = 1 ] || exit 3
RUN ["a"] && echo hi
CMD ["printf", "a\nb\/c\u0041\u00e9"]
DF
expect 0 '\(run "\[ \\"\$A\\" = 1 \] \|\| exit 3"\)' "$hull" import "$dir/values/exec.in"
expect 0 '\(run "\[\\"a\\"\] && echo hi"\)' "$hull" import "$dir/values/exec.in"
expect 0 "\\(cmd \"printf\" \"a\\\\nb/cA$(printf '\303\251')\"\\)" "$hull" import "$dir/values/exec.in"
# More words than one instruction was read to: CMD kept as words, and COPY's
# last still where the rest go.
many=$(seq -s ' ' 100)
printf 'FROM debian:13\nCOPY %s /to/\n' "$many" > "$dir/values/many.in"
expect 0 '\(from "100"\) \(to "/to/"\)' "$hull" import "$dir/values/many.in"
# ENV and ARG: a long value whole, one past what hull keeps refused rather
# than cut, and a space in quotes the value's.
printf 'FROM debian:13\nARG SAID="two words" LAST=1\nENV LONG=%s.end\nRUN true\n' \
	"$(printf 'x%.0s' $(seq 3000))" > "$dir/values/env.in"
expect 0 '\(LONG "x{3000}\.end"\)' "$hull" import "$dir/values/env.in"
expect 0 '\(SAID "two words"\) \(LAST "1"\)' "$hull" import "$dir/values/env.in"
printf 'FROM debian:13\nENV LONG=%s\n' "$(printf 'x%.0s' $(seq 9000))" > "$dir/values/env.in"
expect 2 "an ENV's value longer than hull keeps: LONG" "$hull" import "$dir/values/env.in"
{ echo 'FROM debian:13'; for n in $(seq 129); do echo "ENV V$n=1"; done; } > "$dir/values/env.in"
expect 2 'more ENVs than hull keeps: V129' "$hull" import "$dir/values/env.in"
expect 0 '\(base "v{900}"\)' sh -c 'printf "ARG B\nFROM \$B\n" > "$1" && "$2" import --build-arg "B=$3" "$1"' \
	arg "$dir/values/env.in" "$hull" "$(printf 'v%.0s' $(seq 900))"
# An instruction that ends with the file in a backslash is one all the same.
printf 'FROM debian:13\nRUN echo last \\\n' > "$dir/values/last.in"
expect 0 '\(run "echo last"\)' "$hull" import "$dir/values/last.in"
printf 'FROM debian:13\nRUN echo last \\\n\n# said\n' > "$dir/values/last.in"
expect 0 '\(run "echo last"\)' "$hull" import "$dir/values/last.in"
# --chown of a directory sent to one: its contents are there, none by its name.
printf 'FROM debian:13\nCOPY --chown=7 dist file ./app/\n' > "$dir/values/owned.in"
owned=$dir/values/owned
mkdir -p "$owned/app"
echo 1 > "$owned/app/file"
echo 1 > "$owned/app/of-dist"
cases=$((cases + 1))
line=$("$hull" import "$dir/values/owned.in" | sed -n 's/.*(name "chown-2") (run "\(.*\)")).*/\1/p' |
	sed "s/\\\\\"/\"/g; s|'/app|'$owned/app|g; s/chown -R/echo owned/")
said=$(sh -c "$line")
[ "$said" = "owned 7 $owned/app/
owned 7 $owned/app/file" ] || fail '--chown names what a copied directory became' "$line
$said"
# And of a wildcard's names: the step's shell finds them where they landed.
printf 'FROM debian:13\nCOPY --chown=7 f* ./app/\n' > "$dir/values/owned.in"
cases=$((cases + 1))
line=$("$hull" import "$dir/values/owned.in" | sed -n 's/.*(name "chown-2") (run "\(.*\)")).*/\1/p' |
	sed "s/\\\\\"/\"/g; s|'/app|'$owned/app|g; s/chown -R/echo owned/")
said=$(sh -c "$line")
[ "$said" = "owned 7 $owned/app/file" ] || fail "--chown names what a wildcard's copy became" "$line
$said"
# Another hypervisor's machine imported into the folder it is in: its own
# disk, a qcow2 of the name the copy would have, is left alone. One whose
# hull.conf cannot be written leaves none, so that it can be tried again.
if command -v qemu-img > /dev/null; then
	mkdir -p "$dir/vmx/full"
	rm -f "${dir:?}/vmx/hull.conf" "${dir:?}/vmx/disk-2.qcow2" "${dir:?}/vmx/full/hull.conf"
	qemu-img create -q -f qcow2 "$dir/vmx/disk.qcow2" 1M
	printf '%s\n' 'displayName = "mine"' 'memsize = "64"' 'sata0.present = "TRUE"' 'sata0:0.present = "TRUE"' \
		'sata0:0.fileName = "disk.qcow2"' > "$dir/vmx/mine.vmx"
	expect 0 '' "$hull" import --machine "$dir/vmx/mine.vmx" "$dir/vmx"
	cases=$((cases + 1))
	[ -f "$dir/vmx/disk.qcow2" ] && grep -q '"image:./disk-2.qcow2"' "$dir/vmx/hull.conf" ||
		fail "a machine imported where it is lost its disk" "$(ls "$dir/vmx"; cat "$dir/vmx/hull.conf")"
	: > "$dir/vmx/disc.iso"
	sed 's/disk\.qcow2/disc.iso/; $a sata0:0.deviceType = "cdrom-image"' "$dir/vmx/mine.vmx" > "$dir/vmx/disc.vmx"
	cases=$((cases + 1))
	out=$(sh -c 'trap "" XFSZ; ulimit -f 0; "$1" import --machine "$2" "$3" 2>&1' sh "$hull" "$dir/vmx/disc.vmx" "$dir/vmx/full" | cat)
	[ ! -e "$dir/vmx/full/hull.conf" ] || fail 'an import that could not be written left a hull.conf' "$out"
fi
# hull cuts reads past the NULs a board's serial line has across a reset. A
# script stands for the emulator, which says the cut and what it booted.
esp=$(sed -n 's/^#define HULL_ESP_VERSION "\(.*\)"$/\1/p' engine/esp.h)
mkdir -p "$dir/cuts/run" "$dir/cuts/emulator" "$dir/cuts/cache/hull/esp-qemu-$esp/qemu/share/qemu"
chmod 700 "$dir/cuts/run"
cat > "$dir/cuts/emulator/qemu-system-xtensa" <<'EMULATOR'
#!/bin/sh
echo 'the power goes in the middle of a flash operation'
printf '\0\0\nbooted new\n'
sleep 5
EMULATOR
chmod 755 "$dir/cuts/emulator/qemu-system-xtensa"
head -c 4194304 /dev/zero | tr '\0' '\377' > "$dir/cuts/fw.bin"
printf '\351' | dd of="$dir/cuts/fw.bin" bs=1 seek=4096 conv=notrunc 2> /dev/null
echo '(machine (backend pc) (source "image:./fw.bin") (tuning (pc (machine esp32-devkitc))))' > "$dir/cuts/cut.conf"
expect 0 '^cut 1: new$' env XDG_RUNTIME_DIR="$(cd "$dir/cuts/run" && pwd)" \
	XDG_CACHE_HOME="$(cd "$dir/cuts" && pwd)/cache" \
	HULL_ESP_LORA_QEMU="$(cd "$dir/cuts/emulator" && pwd)/qemu-system-xtensa" \
	timeout 60 "$hull" cuts -f "$dir/cuts/cut.conf" --boots new '^booted' --to 1 --before 20 --after 5
# ARG: FROM takes the globals, a stage's own reach its later lines, a RUN
# has them as its environment and no image keeps them; --build-arg wins
# over a default, and --target ends the image at that stage.
cat > "$dir/args.in" <<'DOCKERFILE'
ARG TAG=3.20
ARG REGISTRY
FROM ${REGISTRY:-docker.io}/alpine:${TAG} AS build
ARG TAG
ARG VERSION=1.2
ARG UNSET
ENV APP=$VERSION
RUN echo $VERSION
WORKDIR /opt/app-${VERSION}
COPY app-$VERSION.tar $PATH_OF_THE_BASE
FROM scratch AS out
COPY --from=build /v /v
DOCKERFILE
expect 0 '\(base "docker.io/alpine:3.20"\)' "$hull" import "$dir/args.in"
expect 0 '\(run "echo \$VERSION"\) \(network true\) \(env \(TAG "3.20"\) \(VERSION "1.2"\) \(APP "1.2"\)\)' \
	"$hull" import "$dir/args.in"
expect 0 '\(workdir "/opt/app-1.2"\)' "$hull" import "$dir/args.in"
expect 0 '\(from "app-1.2.tar"\) \(to "/opt/app-1.2/\$PATH_OF_THE_BASE"\)' "$hull" import "$dir/args.in"
expect 0 '; ARG given no value, and unset in what follows: UNSET' "$hull" import "$dir/args.in"
expect 0 '\(env \(APP "9"\)\)' "$hull" import --build-arg VERSION=9 "$dir/args.in"
expect 0 '\(base "mirror/alpine:1"\)' "$hull" import --build-arg REGISTRY=mirror \
	--build-arg TAG=1 --target build "$dir/args.in"
expect 2 'has no stage nope' "$hull" import --target nope "$dir/args.in"
cases=$((cases + 1))
"$hull" import "$dir/args.in" | sed -n '/(runtime/,/(steps/p' | grep -q VERSION &&
	fail 'an ARG is no part of the image' "$("$hull" import "$dir/args.in")"
cases=$((cases + 1))
"$hull" import --target build "$dir/args.in" | grep -q '"/v"' &&
	fail 'a stage after --target is left out' "$("$hull" import --target build "$dir/args.in")"
# Compose's variables: the environment over .env, the forms it has, $$ a
# dollar; env_file, environment winning; and a block unread is said.
mkdir -p "$dir/vars"
printf 'TAG=1\nTAG=9\nexport MODE="fast"\n# a comment\nDEEP=down\n' > "$dir/vars/.env"
printf 'FROMFILE=1\nMODE=lost\n' > "$dir/vars/site.env"
cat > "$dir/vars/compose.yaml" <<'COMPOSE'
services:
  web:
    image: alpine:${TAG:-3.20}
    env_file: site.env
    environment:
      - MODE=${MODE}
      - SPEND=$$5
      - PLUS=${TAG:+set}
      - NESTED=${GONE:-${DEEP}}
    ports:
      - "${PORT:-8080}:80"
    mem_limit: 256m
    cpus: 2
    labels:
      a: b
COMPOSE
expect 0 '\(source "alpine:9"\)' "$hull" import "$dir/vars/compose.yaml"
expect 0 '\(host 9090\)' env PORT=9090 "$hull" import "$dir/vars/compose.yaml"
expect 0 '\(host 8080\)' "$hull" import "$dir/vars/compose.yaml"
expect 0 '\(source "alpine:1"\)' env TAG=1 "$hull" import "$dir/vars/compose.yaml"
expect 0 '\(MODE "fast"\)' "$hull" import "$dir/vars/compose.yaml"
expect 0 '\(SPEND "\$5"\)' "$hull" import "$dir/vars/compose.yaml"
expect 0 '\(PLUS "set"\)' "$hull" import "$dir/vars/compose.yaml"
expect 0 '\(NESTED "down"\)' "$hull" import "$dir/vars/compose.yaml"
expect 0 '\(FROMFILE "1"\)' "$hull" import "$dir/vars/compose.yaml"
expect 0 '\(memory "256M"\) \(cpus 2\)' "$hull" import "$dir/vars/compose.yaml"
expect 0 '; key not translated: labels' "$hull" import "$dir/vars/compose.yaml"
cat > "$dir/vars/stop.yaml" <<'COMPOSE'
services:
  web:
    image: alpine
    stop_signal: SIGQUIT
    stop_grace_period: 1m30s
COMPOSE
expect 0 '\(stop_signal "SIGQUIT"\) \(stop_grace "90s"\)' "$hull" import "$dir/vars/stop.yaml"
printf 'services:\n  db:\n    image: postgres\n    shm_size: 256m\n    mem_limit: 1g\n' > "$dir/vars/shm.yaml"
expect 0 '\(shm_size "256M"\)' "$hull" import "$dir/vars/shm.yaml"
expect 0 '\(memory "1G"\)' "$hull" import "$dir/vars/shm.yaml"
cat > "$dir/vars/more.yaml" <<'COMPOSE'
services:
  web:
    image: alpine
    extra_hosts:
      - "db.internal:10.0.0.5"
      - "new=10.0.0.7"
    dns: 9.9.9.9
    sysctls:
      - net.core.somaxconn=1024
    ulimits:
      nproc: 512
      nofile:
        soft: 1024
        hard: 4096
  map:
    image: alpine
    extra_hosts:
      other: 10.0.0.6
    dns:
      - 1.1.1.1
      - 8.8.8.8
    sysctls:
      net.ipv4.ip_forward: 1
COMPOSE
expect 0 '\(hosts "db.internal:10.0.0.5" "new:10.0.0.7"\)' "$hull" import "$dir/vars/more.yaml"
expect 0 '\(dns "9.9.9.9"\)' "$hull" import "$dir/vars/more.yaml"
expect 0 '\(sysctls "net.core.somaxconn=1024"\)' "$hull" import "$dir/vars/more.yaml"
expect 0 '\(ulimits "nproc=512" "nofile=1024:4096"\)' "$hull" import "$dir/vars/more.yaml"
expect 0 '\(hosts "other:10.0.0.6"\)' "$hull" import "$dir/vars/more.yaml"
expect 0 '\(dns "1.1.1.1" "8.8.8.8"\)' "$hull" import "$dir/vars/more.yaml"
expect 0 '\(sysctls "net.ipv4.ip_forward=1"\)' "$hull" import "$dir/vars/more.yaml"
cat > "$dir/vars/deploy.yaml" <<'COMPOSE'
services:
  web:
    image: alpine
    platform: linux/arm64
    dns: [1.1.1.1, "8.8.8.8"]
    tmpfs: [/run, /tmp]
    devices:
      - /dev/fuse
      - "/dev/i2c-1:/dev/i2c-1:rwm"
    security_opt: [no-new-privileges:true]
    secrets: [token, nofile]
    deploy:
      replicas: 2
      resources:
        limits:
          memory: 512M
          cpus: "2"
        reservations:
          memory: 100M
secrets:
  token:
    file: ./token.txt
  nofile:
    external: true
COMPOSE
expect 0 '\(memory "512M"\)' "$hull" import "$dir/vars/deploy.yaml"
expect 0 '\(cpus 2\)' "$hull" import "$dir/vars/deploy.yaml"
expect 0 '\(arch arm64\)' "$hull" import "$dir/vars/deploy.yaml"
expect 0 '\(dns "1.1.1.1" "8.8.8.8"\)' "$hull" import "$dir/vars/deploy.yaml"
expect 0 '\(tmpfs "/run" "/tmp"\)' "$hull" import "$dir/vars/deploy.yaml"
expect 0 '\(devices \(node "/dev/fuse" "/dev/i2c-1"\)\)' "$hull" import "$dir/vars/deploy.yaml"
expect 0 '\(volume \(host "./token.txt"\) \(guest "/run/secrets/token"\) \(mode ro\)\)' "$hull" import "$dir/vars/deploy.yaml"
expect 0 '; secret with no file: not translated: nofile' "$hull" import "$dir/vars/deploy.yaml"
expect 0 '; deploy reservation not translated: memory' "$hull" import "$dir/vars/deploy.yaml"
cases=$((cases + 1))
"$hull" import "$dir/vars/deploy.yaml" | grep -q 'top-level key not translated: secrets' &&
	fail 'a top-level secrets: read is not said to be unread' ''
expect 0 '; deploy key not translated: replicas' "$hull" import "$dir/vars/deploy.yaml"
cases=$((cases + 1))
"$hull" import "$dir/vars/deploy.yaml" | grep -q 'security_opt' &&
	fail 'no-new-privileges is what every machine has' "$("$hull" import "$dir/vars/deploy.yaml")"
printf 'services:\n  web:\n    image: alpine\n    user: "1000:1000"\n' > "$dir/vars/user.yaml"
expect 0 '\(user "1000:1000"\)' "$hull" import "$dir/vars/user.yaml"
cat > "$dir/vars/ro.yaml" <<'COMPOSE'
services:
  web:
    image: alpine
    read_only: true
    init: true
    privileged: false
    expose: ["8080"]
    tmpfs:
      - /run
      - /tmp:size=64m,mode=1770
  one:
    image: alpine
    tmpfs: /cache
    privileged: true
COMPOSE
expect 0 '\(security \(readonly_root true\) \(no_new_privs false\)\) \(tmpfs "/run" "/tmp:size=64M"\)' "$hull" import "$dir/vars/ro.yaml"
# no_new_privs as Docker has it: set where the file asks, and not otherwise.
printf 'services:\n  plain:\n    image: alpine\n  asks:\n    image: alpine\n    security_opt: [no-new-privileges:true]\n' > "$dir/vars/nnp.yaml"
expect 0 '^    \(security \(no_new_privs false\)\)$' "$hull" import "$dir/vars/nnp.yaml"
cases=$((cases + 1))
[ "$("$hull" import "$dir/vars/nnp.yaml" | grep -c no_new_privs)" = 1 ] ||
	fail "no_new_privs is set where the file asks, and not otherwise" "$("$hull" import "$dir/vars/nnp.yaml")"
expect 0 '\(tmpfs "/cache"\)' "$hull" import "$dir/vars/ro.yaml"
expect 0 '; tmpfs option not translated: mode=1770' "$hull" import "$dir/vars/ro.yaml"
expect 0 '; privileged not translated: true' "$hull" import "$dir/vars/ro.yaml"
cases=$((cases + 1))
"$hull" import "$dir/vars/ro.yaml" | grep -Eq 'key not translated: (init|expose|privileged|read_only|tmpfs)' &&
	fail 'a key with a home is said to have none' "$("$hull" import "$dir/vars/ro.yaml")"
cases=$((cases + 1))
"$hull" import "$dir/vars/compose.yaml" | grep -q 'lost' &&
	fail 'environment wins over env_file' "$("$hull" import "$dir/vars/compose.yaml")"
printf 'services:\n  web:\n    image: ${NEEDED:?say so}\n' > "$dir/vars/need.yaml"
expect 2 'required variable NEEDED: say so' "$hull" plan -f "$dir/vars/need.yaml"
printf 'services:\n  web:\n    image: alpine\n    command: echo $UNSETHERE\n' > "$dir/vars/unset.yaml"
expect 1 'the variable UNSETHERE is not set' "$hull" plan -f "$dir/vars/unset.yaml"
# A named volume is a directory that outlives the machine, made as the
# dialect reads the file and only printed by hull import.
rm -rf "$dir/vdata"
printf 'services:\n  db:\n    image: alpine\n    volumes:\n      - data:/var/lib/db\nvolumes:\n  data:\n' \
	> "$dir/vars/named.yaml"
expect 0 'compose/vars/data"\) \(guest "/var/lib/db"\) \(fill image\)' env XDG_DATA_HOME="$dir/vdata" \
	"$hull" import "$dir/vars/named.yaml"
cases=$((cases + 1))
[ ! -e "$dir/vdata" ] || fail 'hull import makes nothing' "$(ls -R "$dir/vdata")"
expect 1 'named volume kept' env XDG_DATA_HOME="$dir/vdata" "$hull" plan -f "$dir/vars/named.yaml" --backend chroot
cases=$((cases + 1))
[ -d "$dir/vdata/hull/compose/vars/data" ] || fail 'the dialect makes it' ''
# An anonymous volume, a guest path alone, is the service's own named
# volume, kept across runs as compose keeps one, filled from the image.
printf 'services:\n  db:\n    image: alpine\n    volumes:\n      - /var/lib/anon/\n' \
	> "$dir/vars/anon.yaml"
expect 0 'compose/vars/db-var-lib-anon"\) \(guest "/var/lib/anon/"\) \(fill image\)' \
	env XDG_DATA_HOME="$dir/vdata" "$hull" import "$dir/vars/anon.yaml"
# A port with a host ip is on the machine's own address, the ip said and
# left; a range is its ports one by one, 64 at most.
printf 'services:\n  web:\n    image: alpine\n    ports:\n      - "127.0.0.1:8081:81"\n      - "[::1]:8082:82"\n      - "9000-9002:9100-9102"\n      - "5000-5001/udp"\n      - "1-200"\n' \
	> "$dir/vars/ports.yaml"
expect 0 '\(port \(host 8081\) \(guest 81\)\) \(port \(host 8082\) \(guest 82\)\) \(port \(host 9000\) \(guest 9100\)\) \(port \(host 9001\) \(guest 9101\)\) \(port \(host 9002\) \(guest 9102\)\) \(port \(host 5000\) \(guest 5000\) \(proto udp\)\) \(port \(host 5001\) \(guest 5001\) \(proto udp\)\)' \
	env XDG_DATA_HOME="$dir/vdata" "$hull" import "$dir/vars/ports.yaml"
cases=$((cases + 1))
printf '%s\n' "$out" | grep -q "host ip left: it is on the machine's own address: 127.0.0.1" &&
	printf '%s\n' "$out" | grep -q 'port not translated: 1-200' ||
	fail "a port's ip or an overlong range was not said" "$out"
# A comment after a value is none of it, and a # within one or in quotes is.
mkdir -p "$dir/values"
printf 'A=plain # said\nB="in # it" # said\nC=in#it\nD= # none\nE="one" two\n' > "$dir/values/said.env"
printf 'services:\n  web:\n    image: a\n    cpus: 2.0\n    env_file: said.env\n' > "$dir/values/said.yaml"
expect 0 '\(env \(A "plain"\) \(B "in # it"\) \(C "in#it"\) \(D ""\) \(E "\\"one\\" two"\)\)' "$hull" import "$dir/values/said.yaml"
expect 0 '\(cpus 2\)' "$hull" import "$dir/values/said.yaml"
# A value of an env_file and of .env, however long, and the name after it.
mkdir -p "$dir/values"
many=$(printf 'k%.0s' $(seq 1500))
printf 'KEY=%s\nNEXT=1\n' "$many" > "$dir/values/long.env"
printf 'DOT=%s\n' "$many" > "$dir/values/.env"
cat > "$dir/values/compose.yaml" <<'COMPOSE'
services:
  a:
    image: alpine:3
    env_file: long.env
    environment:
      OF_DOT: ${DOT}
COMPOSE
expect 0 '\(OF_DOT "k{1500}"\) \(KEY "k{1500}"\) \(NEXT "1"\)' "$hull" import "$dir/values/compose.yaml"
# A variable's value is the value's, whatever YAML would make of it.
cat > "$dir/values/compose.yaml" <<'COMPOSE'
services:
  a:
    image: alpine:3
    restart: ${NOTHING:-}
    environment: &all
      PLAIN: ${PASSWORD}
      QUOTED: "${PASSWORD}"
      DOLLAR: $${PASSWORD}
  b:
    image: alpine:3
    environment: *all
COMPOSE
expect 0 '^  \(b .*\(PLAIN "a #b\\"c: d"\) \(QUOTED "a #b\\"c: d"\) \(DOLLAR "\$\{PASSWORD\}"\)' \
	env PASSWORD='a #b"c: d' "$hull" import "$dir/values/compose.yaml"
# A limit's soft and hard in either order, and no other limit's.
cat > "$dir/values/compose.yaml" <<'COMPOSE'
services:
  a:
    image: alpine:3
    ulimits:
      core: {soft: 1, hard: 2}
      nofile:
        hard: 40000
        soft: 20000
      nproc: 9
COMPOSE
expect 0 '\(ulimits "core=1:2" "nofile=20000:40000" "nproc=9"\)' "$hull" import "$dir/values/compose.yaml"
# A healthcheck's line longer than 255 bytes, whole.
cat > "$dir/values/compose.yaml" <<COMPOSE
services:
  a:
    image: x
    healthcheck:
      test: $many end
  b:
    image: x
    depends_on: {a: {condition: service_healthy}}
COMPOSE
expect 0 '\(ready \(command "/bin/sh" "-c" "k{1500} end"\)' "$hull" import "$dir/values/compose.yaml"
# hull import of a compose file (by its .yml name) to a (machines ...) form.
# Section 4.8 plans a file's machines at once with no ordering, so
# depends_on is (after ...); each network is an addressed segment
# named for the project (the directory, `cli`), a service with none on
# `default`, one with a network_mode on none, and what a segment does not
# take -- an alias, a driver -- said.
cat > "$dir/docker-compose.yml" <<'YML'
version: "3.8"
services:
  web:
    image: nginx:1.27
    ports:
      - "8080:80"
      - "53:53/udp"
    environment:
      - FOO=bar
    volumes:
      - ./site:/usr/share/nginx/html:ro
    depends_on:
      - db
    restart: unless-stopped
  db:
    image: postgres:16
    container_name: thedb
    command: ["postgres", "-c", "max_connections=50"]
    build: ./db
    networks: [backend]
    healthcheck:
      test: ["CMD", "pg_isready", "-U", "app"]
      interval: 5s
      timeout: 3s
      retries: 5
      start_period: 10s
  cache:
    image: redis:7
    network_mode: bridge
    depends_on:
      db:
        condition: service_completed_successfully
    healthcheck:
      test:
        - CMD-SHELL
        - redis-cli ping
  agent:
    image: busybox:1.36
    network_mode: host
    ports:
      - "9100:9100"
  sealed:
    image: busybox:1.36
    network_mode: none
    depends_on: {cache: {condition: service_healthy}}
  sidecar:
    image: busybox:1.36
    network_mode: "service:web"
  work_er:
    image: busybox:1.36
    networks:
      backend:
        aliases: [w]
      front:
  dual:
    image: busybox:1.36
    networks: [six, given, small]
networks:
  backend:
    driver: bridge
  six:
    enable_ipv6: true
  given:
    enable_ipv6: true
    ipam:
      config:
        - subnet: "172.28.0.0/16"
        - subnet: "fd00:28::/64"
          gateway: "fd00:28::1"
  small:
    ipam:
      config:
        - subnet: 10.5.0.0/30
YML
"$hull" import "$dir/docker-compose.yml" > "$dir/compose.machines" 2>&1
sed 's/service_completed_successfully/service_healthy/' "$dir/docker-compose.yml" > "$dir/healthy.yml"
# The output parses: hull plan reads the multi-machine file and reaches
# per-machine planning (a syntax error would not); the machines are rejected
# only for bare refs not in the store, which is proof it parsed.
cases=$((cases + 1))
"$hull" plan -f "$dir/compose.machines" --backend chroot 2>&1 | grep -q 'web on' ||
	fail "import: the compose output did not parse" "$(cat "$dir/compose.machines")"
gbc() {
	cases=$((cases + 1))
	grep -Eq -- "$1" "$dir/compose.machines" ||
		fail "import compose: no line matches /$1/" "$(cat "$dir/compose.machines")"
}
gbc '\(web \(source "nginx:1.27"\)'
gbc '\(port \(host 8080\) \(guest 80\)\)'
gbc '\(guest 53\) \(proto udp\)\)'
gbc '\(env \(FOO "bar"\)\)'
gbc '\(volume \(host "\./site"\) \(guest "/usr/share/nginx/html"\) \(mode ro\)\)'
gbc '\(arguments "postgres" "-c" "max_connections=50"\)'
gbc '\(hostname "thedb"\)'
gbc '\(restart always\)'
gbc '\(after db\)'
# A healthcheck's timeout is the longest compose waits: start_period, then
# retries checks of an interval and a timeout each; 30s, 30s, 3 unsaid.
"$hull" import "$dir/healthy.yml" > "$dir/healthy.machines" 2>&1
cases=$((cases + 1))
grep -Eq '\(ready \(command "pg_isready" "-U" "app"\) \(interval "5s"\) \(timeout "50s"\)\)' "$dir/healthy.machines" ||
	fail "a healthcheck is not (ready ...)" "$(cat "$dir/healthy.machines")"
# One another waits to complete is ready when it has ended.
gbc '\(db .*\(ready \(ended true\)\)'
gbc '\(ready \(command "/bin/sh" "-c" "redis-cli ping"\) \(interval "30s"\) \(timeout "180s"\)\)'
gbc '; built by hull up from its Dockerfile, as: compose/'
gbc '\(web \(source .*\(segments \(cli-default \(subnet "10\.1[6-9][0-9]\.[0-9]+\.0/24"\)\)\)'
gbc '\(db \(source .*\(segments \(cli-backend \(subnet "10\.1[6-9][0-9]\.[0-9]+\.0/24"\)\)\)'
gbc '\(work-er \(source "busybox:1\.36"\) \(segments \(cli-backend \(subnet [^)]*\)\) \(cli-front '
gbc '; a machine.s name is a DNS label, so this one is work-er'
gbc '; network backend: aliases not translated'
gbc '; network backend: driver not translated'
# enable_ipv6 and ipam: a ULA /64 drawn for IPv6 where none is given, an
# ipam config's subnets taken where hull takes them, one it does not said
# and drawn instead, and the gateway said; a flow list of several read.
gbc '\(dual \(source "busybox:1\.36"\) \(segments \(cli-six \(subnet "10\.[0-9.]+/24"\) \(subnet6 "fd[0-9a-f]{2}:[0-9a-f]{4}:[0-9a-f]{4}::/64"\)\) \(cli-given \(subnet "172\.28\.0\.0/16"\) \(subnet6 "fd00:28::/64"\)\) \(cli-small \(subnet "10\.1[6-9][0-9]\.[0-9]+\.0/24"\)\)\)'
gbc '; network small: ipam subnet 10\.5\.0\.0/30 is not one hull takes, so one is drawn'
gbc '; network given: ipam gateway not translated'
gbc '^  \(sidecar \(source "busybox:1\.36"\)$'
# network_mode: bridge, docker's own network, is hull's nat; host and none
# are hull's as they are, a port under either dropped and said, as docker
# discards or refuses it; another container's network is noted.
gbc '\(cache \(source "redis:7"\) \(network nat\)'
gbc '; network_mode bridge mapped to nat'
gbc '\(agent \(source "busybox:1\.36"\) \(network host\)'
gbc '; ports not translated: network_mode host is the host.s network'
gbc '\(sealed \(source "busybox:1\.36"\) \(network none\)'
gbc '; network_mode not translated: service:web'
cases=$((cases + 1))
! grep -A3 '^  (agent ' "$dir/compose.machines" | grep -q '(ports' ||
	fail "import compose: a port was kept under network_mode host" "$(cat "$dir/compose.machines")"
# Dockerfiles as they are written now: here-documents, a line's options,
# words as a list, SHELL, comments and empty lines in a continued line.
mkdir -p "$dir/here"
cat > "$dir/here/Dockerfile" <<'OUTER'
FROM --platform=$BUILDPLATFORM debian:13
ARG WHO=world
RUN <<EOF
echo one
  echo "$WHO"  # kept
EOF
RUN cat <<A > /three
first
A
RUN <<'EOF'
#!/bin/bash
echo own
EOF
COPY --chmod=0755 <<EOF /opt/run.sh
hello ${WHO}
EOF
RUN --mount=type=cache,target=/c \
    # a comment

    echo cached && echo "$((1<<3))"
RUN ["/bin/echo", "a b", "it's"]
COPY ["a b.txt", "/with space/"]
SHELL ["/bin/bash", "-c"]
RUN [[ 1 == 1 ]]
OUTER
"$hull" import "$dir/here/Dockerfile" > "$dir/compose.machines" 2>&1
gbc '\(run "echo one\\n  echo \\"\$WHO\\"  # kept\\n"\)'
gbc '\(run "cat <<A > /three\\nfirst\\nA\\n"\)'
gbc '\(run "printf %s .#!/bin/bash\\necho own\\n. > /tmp/hull-run && chmod \+x /tmp/hull-run && exec /tmp/hull-run"\)'
gbc 'printf %s .hello world\\n. > \\"\$d\\" && chmod .0755. \\"\$d\\""\)'
gbc '\(run "echo cached && echo \\"\$\(\(1<<3\)\)\\""\)'
gbc '\(run "exec ./bin/echo. .a b. .it.{5}s."\)'
gbc '\(from "a b\.txt"\) \(to "/with space/"\)'
gbc '\(run "exec ./bin/bash. .-c. .\[\[ 1 == 1 \]\]."\)'
cases=$((cases + 1))
grep -q '^ *;' "$dir/compose.machines" && fail "a Dockerfile of these was not read whole" "$(cat "$dir/compose.machines")"
printf 'FROM a\nRUN <<EOF\necho\n' > "$dir/here/Dockerfile"
expect 2 "a here-document.s EOF is not in the file" "$hull" import "$dir/here/Dockerfile"
# The YAML people write: shared parts by anchors and <<, maps and lists on
# one line or over several, text in a block, long forms, a command written
# as a line; what stands in (arguments ...) being an image's entrypoint's.
mkdir -p "$dir/yaml"
cat > "$dir/yaml/compose.yaml" <<'YML'
x-common: &common
  restart: always
  environment: &env
    TZ: UTC
    LEVEL: info   # a comment
services:
  a:
    <<: *common
    image: postgres:17
    command: postgres -c max_connections=50 -c "log statement=all"
    environment: {<<: *env, LEVEL: "de bug", FROM_HERE: , NOT_HERE: }
    volumes:
      - type: bind
        source: ./init
        target: /init
        read_only: true
      - {type: tmpfs, target: /scratch}
    ports:
      - target: 5432
        published: "15432"
    configs: [settings]
  b:
    extends: {service: a}
    image: debian:13
    environment:
      - "GREETING=hello there"
      - 'QUOTED=a "b" c'
    entrypoint: ["/bin/sh",
                 "-c"]
    command:
      - |
        echo one
          echo two
    healthcheck: {test: ["CMD", "true"], interval: 5s}
  unwatched:
    image: debian:13
    healthcheck: {test: "false", interval: 1s}
  c:
    depends_on: {b: {condition: service_healthy}}
    image: debian:13
    command: >-
      echo folded
      line
configs:
  settings: {file: ./settings.conf}
YML
FROM_HERE=here "$hull" import "$dir/yaml/compose.yaml" > "$dir/compose.machines" 2>&1
gbc '\(a \(source "postgres:17"\) \(arguments "postgres" "-c" "max_connections=50" "-c" "log statement=all"\) \(env \(LEVEL "de bug"\) \(FROM_HERE "here"\) \(TZ "UTC"\)\) \(ports \(port \(host 15432\) \(guest 5432\)'
gbc '\(a .*\(volume \(host "\./init"\) \(guest "/init"\) \(mode ro\)\) \(volume \(host "\./settings.conf"\) \(guest "/settings"\) \(mode ro\)\)\)'
gbc '\(a .*\(tmpfs "/scratch"\).*\(restart always\)'
gbc '\(b \(source "debian:13"\) \(command "/bin/sh" "-c" "echo one\\n  echo two\\n"\) \(env \(GREETING "hello there"\) \(QUOTED "a \\"b\\" c"\)\)'
gbc '\(b .*\(ports \(port \(host 15432\).*\(ready \(command "true"\) \(interval "5s"\)'
gbc '\(c \(source "debian:13"\) \(arguments "echo" "folded" "line"\)'
cases=$((cases + 1))
grep -q 'unwatched .*(ready' "$dir/compose.machines" && fail "a healthcheck nobody waits for would end the run" "$(cat "$dir/compose.machines")"
# One file over another: maps name by name whichever way they are written,
# lists added to, a volume by its target, a command whole; and what waits
# for the health of a service with no healthcheck says what it waits for.
cat > "$dir/yaml/one.yaml" <<'YML'
services:
  web:
    image: nginx:1
    command: [a, b]
    environment: [A=one, B=one]
    ports: ["80:80"]
    volumes: ["./a:/x", "./b:/y"]
    depends_on: [db]
  db: {image: "postgres:17"}
YML
cat > "$dir/yaml/two.yaml" <<'YML'
services:
  web:
    command: c
    environment: {B: two, C: two}
    ports: ["81:80"]
    volumes: [{type: bind, source: ./c, target: /x, read_only: true}]
    depends_on: {db: {condition: service_healthy}}
  more: {image: "redis:7"}
YML
"$hull" plan -f "$dir/yaml/one.yaml" -f "$dir/yaml/two.yaml" --backend chroot > "$dir/compose.machines" 2>&1
gbc 'web: depends_on db healthy, and it has no healthcheck here: its start is waited for'
"$hull" plan --resolved -f "$dir/yaml/one.yaml" -f "$dir/yaml/two.yaml" --backend chroot > "$dir/compose.machines" 2>&1
gbc '\(source "nginx:1"\) \(arguments "c"\) \(env \(A "one"\) \(B "two"\) \(C "two"\)\) \(ports \(port \(host 80\).*\(port \(host 81\)'
gbc '\(volumes \(volume \(host "\./b"\) \(guest "/y"\) \(mode rw\)\) \(volume \(host "\./c"\) \(guest "/x"\) \(mode ro\)\)\)'
gbc '\(source "redis:7"\)'
expect 2 'only a compose file is laid over another' "$hull" plan -f "$dir/yaml/one.yaml" -f "$dir/yaml/other.conf"
for bad in 'services: {a: {image: x}' 'services:\n  a:\n   image: x\n    ports: []' 'services:\n  a: *none' 'services:\n  a:\n    image: x\n    image: y'; do
	printf "$bad\\n" > "$dir/yaml/bad.yml"
	expect 2 'bad\.yml: line [0-9]+: ' "$hull" import "$dir/yaml/bad.yml"
done
printf 'version: "3"\n' > "$dir/noservices.yml"
expect 2 'no services' "$hull" import "$dir/noservices.yml"

# hull doctor: every line a check, its status first, or the fix under one.
cases=$((cases + 1))
out=$(timeout 20 "$hull" doctor 2>&1)
got=$?
bad=$(printf '%s\n' "$out" | grep -Ev '^(ok|missing|limited|absent) +[a-zA-Z/]|^  fix \(as (root|the user)\): .')
[ "$got" = 0 ] && [ -z "$bad" ] && [ -n "$out" ] ||
	fail "hull doctor exited $got, or a line is not a check's" "$out"
expect 0 '^ok +user namespaces$' "$hull" doctor
# A vm's kernel: where the host's cannot be read, as on Ubuntu, and none
# has been fetched, the fix is the user's own command (Appendix F).
expect 0 '^ok +a vm.s kernel, the host.s: /' "$hull" doctor
if [ -r "$(dirname "$hull")/vmlinux-hull" ]; then
	expect 0 '^ok +hull.s own kernel: a vm.s default, a microvm' "$hull" doctor
else
	expect 0 '^absent +hull.s own kernel: ' "$hull" doctor
fi
expect 0 '^  fix \(as the user\): hull kernel fetch$' \
	env HULL_BOOT_DIR=/nonexistent XDG_CACHE_HOME="$(pwd)/$dir/nocache" "$hull" doctor
# The sshd for an image with none: its fix where nothing is fetched.
expect 0 '^  fix \(as the user\): hull sshd fetch$' \
	env XDG_CACHE_HOME="$(pwd)/$dir/nocache" "$hull" doctor
# A tool is found on PATH, and said where.
mkdir -p "$dir/tools"
printf '#!/bin/sh\n' > "$dir/tools/squashfuse"
chmod 755 "$dir/tools/squashfuse"
expect 0 "^ok +squashfuse: a squashfs image read through FUSE \\($dir/tools/squashfuse\\)\$" \
	env PATH="$dir/tools:$PATH" "$hull" doctor
# Where user namespaces cannot be had, which every rootless engine needs:
# 1, and the line that gives them. The limit is the namespace's own.
expect 1 '^missing +user namespaces: ' unshare -r sh -c \
	'echo 0 > /proc/sys/user/max_user_namespaces && exec "$1" doctor' sh "$hull"
expect 1 '^  fix \(as root\): sysctl user\.max_user_namespaces=15000$' unshare -r sh -c \
	'echo 0 > /proc/sys/user/max_user_namespaces && exec "$1" doctor' sh "$hull"
# With no XDG_RUNTIME_DIR, what the frontend chose, in a namespace whose
# /run/user, /dev/shm and /tmp are its own, so the account's are not
# seen: a login's, else /dev/shm's in memory, else /tmp's on a disk;
# and where none will do, 1 and each reason.
# doctor_in, run as `sh -c "$doctor_in" sh HULL SETUP`: hull doctor
# there, after the shell text SETUP. Hull is reached through a descriptor
# opened before, since a tree under /tmp, as a scratch copy's is, is
# hidden by the tmpfs. `on_disk D` in SETUP mounts an overlay over D,
# which is not in memory whatever is under it.
doctor_in='
exec 3< "$(dirname "$1")" || exit 99
for d in /run/user /dev/shm /tmp; do mount -t tmpfs none "$d" || exit 99; done
on_disk() {
	mkdir -p "/run/user/layers$1/l" "/run/user/layers$1/u" "/run/user/layers$1/w" &&
	mount -t overlay none -o "lowerdir=/run/user/layers$1/l,upperdir=/run/user/layers$1/u,workdir=/run/user/layers$1/w" "$1"
}
unset XDG_RUNTIME_DIR
eval "$2" || exit 99
exec /proc/self/fd/3/hull doctor'
expect 0 '^ok +runtime directory: /run/user/0$' \
	unshare -rm sh -c "$doctor_in" sh "$hull" 'mkdir -m 700 /run/user/0'
expect 0 '^ok +runtime directory: /dev/shm/hull-0$' \
	unshare -rm sh -c "$doctor_in" sh "$hull" ''
expect 0 '^ok +runtime directory: /dev/shm/hull-0$' \
	unshare -rm sh -c "$doctor_in" sh "$hull" 'mkdir -m 755 /run/user/0'
# An empty one is none.
expect 0 '^ok +runtime directory: /dev/shm/hull-0$' \
	unshare -rm sh -c "$doctor_in" sh "$hull" 'export XDG_RUNTIME_DIR='
expect 0 '^limited +runtime directory: /tmp/hull-0, which is not in memory, so a machine.s secrets are refused$' \
	unshare -rm sh -c "$doctor_in" sh "$hull" 'on_disk /dev/shm && on_disk /tmp'
expect 1 '^missing +runtime directory: none would do: /tmp/hull-0: Read-only file system$' \
	unshare -rm sh -c "$doctor_in" sh "$hull" 'mount -t tmpfs -o ro none /dev/shm && mount -t tmpfs -o ro none /tmp'
# gc starts a core for itself, which asks each engine that keeps anything:
# docker, which says it cannot look, and that is not gc failing.
expect 0 '^docker: the Docker daemon at .*/no-docker\.sock cannot be reached$' "$hull" gc
expect 0 '^  fidelity\.inotify +rejected: .* \(--accept vm:inotify-poll\)$' "$hull" engines

# plan: the spec's own backend, J.1's ns where it names none, whose
# engine is chroot, hull's own and rootless, rather than docker, which
# would reach for root first (section 7). An image not in the store is
# refused there with what to do about it; docker takes it as it is.
expect 0 'dir\.conf: machine on chroot \(ns\): ok$' "$hull" plan -f "$dir/dir.conf"
expect 1 'machine on chroot \(ns\): source\.ref\.overlay: rejected: an image runs from the store, and this one is not in it: .hull pull. it first$' \
	"$hull" plan -f "$dir/ref.conf"
expect 0 'ref\.conf: machine on docker \(ns\): ok$' "$hull" plan -f "$dir/ref.conf" --backend docker
refute 'native' "$hull" plan -f "$dir/ref.conf" --backend docker
expect 0 'source\.ref\.overlay: native$' "$hull" plan --explain -f "$dir/ref.conf" --backend docker
# A field the engine does not declare is refused, not ignored: qemu runs
# no image yet.
expect 1 ':1:10: machine on qemu \(vm\): source\.ref\.overlay: rejected: the engine does not declare this field$' \
	"$hull" plan -f "$dir/ref.conf" --backend vm
# A dir in place, docker's since 2026-10-31, emulated and said so.
expect 0 ':1:10: machine on docker \(ns\): source\.dir\.direct: emulated: the directory.s entries bound' \
	"$hull" plan -f "$dir/dir.conf" --backend docker
# Segments are every engine's but the boards': docker's a tap made in
# the container by hull-agent as its root, which the plan says.
printf '%s\n' '(machine (source "dir:./rootfs") (segments "wire"))' > "$dir/segmented.conf"
expect 0 'segments: native: a tap each' \
	"$hull" plan --explain -f "$dir/segmented.conf" --backend chroot
expect 0 'segments: native: a tap in the container on the core.s switch, made by hull-agent' \
	"$hull" plan --explain -f "$dir/segmented.conf" --backend docker
expect 0 'machine on qemu \(vm\): ok|segments: native' \
	"$hull" plan --explain -f "$dir/segmented.conf" --backend vm
# A place is where the core puts a machine on its air before it runs: a
# vm's on its WiFi air, said so, and refused where the machine is on none.
printf '%s\n' '(machine (source "dir:./rootfs") (wifi (air "house")) (place (x 5) (y -2.5) (tx 14)))' > "$dir/placed.conf"
expect 0 'place: native: where the core puts the machine on its air before it runs' \
	"$hull" plan --explain -f "$dir/placed.conf" --backend vm
printf '%s\n' '(machine (source "dir:./rootfs") (place (x 5) (y 0)))' > "$dir/unplaced.conf"
expect 1 'place: rejected: a place is on an air, and the machine is on none' \
	"$hull" plan -f "$dir/unplaced.conf" --backend chroot
# hal9001's PC firmware: planned where its ROM is, refused naming its
# package where it is not -- the same spec, the vm's and the pc's key.
printf '%s\n' '(machine (source "dir:./rootfs") (tuning (vm (firmware hal9001))))' > "$dir/hal9001.conf"
printf '%s\n' '(machine (backend pc) (source "image:./disk.img") (tuning (pc (machine q35) (firmware hal9001))))' \
	> "$dir/hal9001-pc.conf"
: > "$dir/hal9001.rom"
# The variable takes an absolute path alone, as the core's may differ.
rom_at=$(cd "$dir" && pwd)
expect 0 'vm\.firmware\.hal9001: native: hal9001.s PC firmware' \
	env HULL_HAL9001_ROM_PATH="$rom_at/hal9001.rom" "$hull" plan --explain -f "$dir/hal9001.conf" --backend emu
expect 1 'vm\.firmware\.hal9001: rejected: .*hal9001-pc-rom, .emerge -n hal9001-pc-rom.' \
	env HULL_HAL9001_ROM_PATH="$rom_at/no-hal9001.rom" "$hull" plan -f "$dir/hal9001.conf" --backend vm
expect 0 'pc\.firmware\.hal9001: native' \
	env HULL_HAL9001_ROM_PATH="$rom_at/hal9001.rom" "$hull" plan --explain -f "$dir/hal9001-pc.conf"
expect 1 'pc\.firmware\.hal9001: rejected: .*emerge -n hal9001-pc-rom' \
	env HULL_HAL9001_ROM_PATH="$rom_at/no-hal9001.rom" "$hull" plan -f "$dir/hal9001-pc.conf"
# VirtualBox has no such firmware, whatever the host has.
expect 1 'vm\.firmware\.hal9001: rejected: the engine does not declare this field' \
	env HULL_HAL9001_ROM_PATH="$rom_at/hal9001.rom" "$hull" plan -f "$dir/hal9001.conf" --backend virtualbox
# Handing PID 1 to the image's init is chroot's and qemu's, and docker's
# in a user namespace of the agent's; an image file as a volume is not
# docker's.
printf '%s\n' '(machine (source "dir:./rootfs") (init "/sbin/init"))' > "$dir/inited.conf"
expect 0 'init: native: the image.s init is PID 1, the engine.s a child of it' \
	"$hull" plan --explain -f "$dir/inited.conf" --backend chroot
expect 0 'init: emulated: PID 1 of a user namespace hull-agent makes in the container' \
	"$hull" plan -f "$dir/inited.conf" --backend docker
printf '%s\n' '(machine (source "dir:./rootfs") (volumes (volume (block "./disk.img") (guest "/img"))))' \
	> "$dir/blocked.conf"
expect 1 'volumes\.block: rejected: docker mounts no image file' \
	"$hull" plan -f "$dir/blocked.conf" --backend docker
expect 1 'machine on docker \(ns\): rejected, 1 field$' "$hull" plan -f "$dir/blocked.conf" --backend docker
expect 2 'plan takes one backend' "$hull" plan -f "$dir/ref.conf" --backend ns,vm
expect 0 '^\(machine \(source "debian:13"\) \(ports \(port \(host 8080\) \(guest 80\) \(proto tcp\)\)\) .*\(projection bind\)\)$' \
	"$hull" plan --resolved -f "$dir/ref.conf" --backend docker
expect 0 '\(tuning \(vm \(profile micro\) \(kernel bundled\) \(cpu_profile host\)\) \(qemu \(accel auto\)\)\) \(projection passthrough\)\)$' \
	"$hull" plan --resolved -f "$dir/dir.conf" --backend vm
expect 0 'vm\.kernel\.bundled: emulated: hull.s own kernel, as \(kernel hull\), where' \
	"$hull" plan -f "$dir/dir.conf" --backend vm

# --accept honours exactly the rejection that names it.
expect 1 'fidelity\.inotify: rejected: .* \(--accept vm:inotify-poll honours it\)$' \
	"$hull" plan -f "$dir/inotify.conf" --backend vm
expect 0 'fidelity\.inotify: accepted' \
	"$hull" plan -f "$dir/inotify.conf" --backend vm --accept vm:inotify-poll
expect 1 'volumes\.block: rejected' \
	"$hull" plan -f "$dir/blocked.conf" --backend docker --accept vm:inotify-poll

# check: every backend listed, and the worst of them decides.
expect 1 'machine on qemu \(vm\): ok$' "$hull" check -f "$dir/blocked.conf" --backend docker,vm
expect 1 'machine on docker \(ns\): rejected' "$hull" check -f "$dir/blocked.conf" --backend docker,vm
expect 0 'machine on chroot \(ns\): ok$' "$hull" check -f "$dir/dir.conf" --backend ns,vm
expect 0 'machine on qemu \(emu\): ok$' "$hull" check -f "$dir/dir.conf" --backend vm,emu
expect 1 'machine on qemu \(vm\): arch: rejected: only the emu and pc classes' \
	"$hull" check -f "$dir/foreign.conf" --backend vm,emu
# A foreign arch is emu's to run, and qemu chooses emu for it; but it
# runs amd64, arm64, riscv64, s390x, arm and ppc64le alone, mips64el not
# among them.
expect 1 'machine on qemu \(emu\): arch: rejected: the engine does not run this arch$' \
	"$hull" check -f "$dir/foreign.conf" --backend vm,emu
expect 1 'machine on qemu \(emu\): arch: rejected' "$hull" plan -f "$dir/foreign.conf" --backend qemu
expect 2 'check needs --backend' "$hull" check -f "$dir/ref.conf"
expect 2 'lxc: no engine or class of that name' "$hull" check -f "$dir/ref.conf" --backend lxc

# Every machine of a multi-machine file, by name.
expect 1 'machines\.conf: web on docker \(ns\): ok$' "$hull" plan -f "$dir/machines.conf" --backend docker
expect 1 'machines\.conf: db on docker \(ns\): rejected, 1 field$' \
	"$hull" plan -f "$dir/machines.conf" --backend docker
expect 0 'no machine to plan, only a build$' "$hull" plan -f "$dir/build.conf"

# Files that cannot be planned at all.
expect 2 'bad\.conf:1:11: machine\.sauce: is not a key here$' "$hull" plan -f "$dir/bad.conf"
expect 2 'missing\.conf: No such file' "$hull" plan -f "$dir/missing.conf"

# Section 4's example. On vm and emu it is refused for one field, its
# image source: the qemu engine provisions (ssh true) from the image's own
# sshd or the fetched dropbear, and its port is forwarded. On docker it
# plans whole since 2026-11-03, (ssh true) given the fetched dropbear;
# until then it was refused for that field alone (section 8.1).
expect 1 'example\.conf: machine on qemu \(emu\): rejected, 1 field$' \
	"$hull" check -f "$dir/example.conf" --backend vm,emu
expect 0 'example\.conf: machine on docker \(ns\): ok$' \
	"$hull" check -f "$dir/example.conf" --backend docker
refute 'ssh: rejected' "$hull" check -f "$dir/example.conf" --backend docker
expect 1 'example\.conf:[0-9]+:[0-9]+: machine on qemu \(vm\): virtualbox: ignored' \
	"$hull" check -f "$dir/example.conf" --backend vm

# hull run, on the reference engine: a rootfs holding only the probe, which
# make builds. Paths in a file are the file's, so these run from /.
root=$(cd "$dir" && pwd)
mkdir -p "$root/rootfs/srv"
# A HOME of the test's own, never the account's: the core reads the user's
# ~/.ssh public keys for (ssh true)'s authorized_keys (section 8.1), and it
# must read a known, benign key rather than whatever the account has. Set
# before the first run below, which starts the core that reads it.
# dosemu2 where `make dosemu2` built it, in the user's cache, before HOME
# is the suite's: on the PATH, which the core and so the engine inherit.
user_cache=${XDG_CACHE_HOME:-$HOME/.cache}
[ ! -x "$user_cache/hull/dosemu2-7e7f3da/bin/dosemu" ] ||
	PATH=$user_cache/hull/dosemu2-7e7f3da/bin:$PATH
export HOME="$root/home"
# And its config, where pools.conf is read (section 4.12), whatever the
# account's XDG_CONFIG_HOME says.
export XDG_CONFIG_HOME="$root/home/.config"
mkdir -p "$root/home/.ssh"
chmod 700 "$root/home/.ssh"
printf 'ssh-ed25519 AAAAC3NzaC1lZDI1NTE5hulltestkey hull-test\n' > "$root/home/.ssh/id_ed25519.pub"
conf() { # NAME ENTRIES...
	name=$1
	shift
	printf '(machine (source "dir:./rootfs") (backend chroot) %s)\n' "$*" > "$root/$name.conf"
}
from_root() { # STATUS PATTERN ARGS...: hull run from /, so nothing is relative to here
	want=$1
	pattern=$2
	shift 2
	expect "$want" "$pattern" sh -c 'cd / && exec "$0" run "$@"' "$(cd "$(dirname "$hull")" && pwd)/$(basename "$hull")" "$@"
}

conf run '(command "/probe" "say" "out" "err" "to stderr" "env" "GREETING" "cwd" "host" "uid" "nnp" "session" "exit" "3")' \
	'(workdir "/srv") (hostname "box") (env (GREETING "hi"))'
# A client held open from the first run's core until the core is killed
# below, which ends it: the cases between read what that one core holds,
# an exited `box` and `kept` among it, and with no machine running a core
# leaves a second after its last client, which a loaded host can spend
# between two commands. It waits for the run's core to answer.
(timeout -k 2 900 python3 -c '
import os, socket, struct, time
for _ in range(200):
	try:
		s = socket.socket(socket.AF_UNIX)
		d = os.open(os.environ["XDG_RUNTIME_DIR"] + "/hull", os.O_PATH)
		s.connect("/proc/self/fd/%d/core.sock" % d)
		break
	except OSError:
		time.sleep(0.05)
m = b"(5:hello(2:ch1:0)(5:proto1:1))"
s.sendall(struct.pack(">I", len(m)) + m)
while s.recv(4096):
	pass
' > /dev/null 2>&1) &
core_holder=$!
from_root 3 '^out$' -f "$root/run.conf"
from_root 3 '^to stderr$' -f "$root/run.conf"
from_root 3 '^GREETING=hi$' -f "$root/run.conf"
from_root 3 '^cwd=/srv$' -f "$root/run.conf"
from_root 3 '^host=box$' -f "$root/run.conf"
from_root 3 '^uid=0$' -f "$root/run.conf"
from_root 3 '^nnp=1$' -f "$root/run.conf"
from_root 3 '^leader=1$' -f "$root/run.conf"
refute 'machine on chroot' sh -c 'cd / && exec "$0" run -f "$1" 2>/dev/null' \
	"$(cd "$(dirname "$hull")" && pwd)/$(basename "$hull")" "$root/run.conf"
refute '^to stderr$' sh -c 'cd / && exec "$0" run -f "$1" 2>/dev/null' \
	"$(cd "$(dirname "$hull")" && pwd)/$(basename "$hull")" "$root/run.conf"

# Written in place, or refused read-only.
rm -f "$root/rootfs/written"
conf writable '(command "/probe" "write" "/written")'
from_root 0 '^write=ok$' -f "$root/writable.conf"
cases=$((cases + 1))
[ -f "$root/rootfs/written" ] || fail "a direct write did not reach the directory" ""
rm -f "$root/rootfs/written"
conf readonly '(command "/probe" "write" "/written")' '(security (readonly_root true))'
from_root 0 '^write=Read-only file system$' -f "$root/readonly.conf"

# A signal is 128 and its number, from the workload or sent to hull. The
# workload has a session of its own, so timeout's signal to its process
# group reaches hull alone, and only hull's stop can end the probe.
conf die '(command "/probe" "die")'
from_root 143 '' -f "$root/die.conf"
conf wait '(command "/probe" "wait")'
cases=$((cases + 1))
out=$(timeout --preserve-status -s TERM 2 "$hull" run -f "$root/wait.conf" 2>&1)
got=$?
[ "$got" = 143 ] && printf '%s\n' "$out" | grep -q '^waiting$' ||
	fail "SIGTERM to hull run exited $got, wanted 143 after the probe said waiting" "$out"

# Volumes: a host dir bound in, written through or read-only, and its
# guest path resolved inside the machine. rootfs/mnt-link points at /mnt:
# resolved on the host it would reach the host's own /mnt, and the probe
# would find nothing there.
mkdir -p "$root/data" "$root/rootfs/mnt"
printf 'from the host\n' > "$root/data/in"
rm -f "$root/data/out" "$root/rootfs/mnt-link"
ln -s /mnt "$root/rootfs/mnt-link"
conf vol '(command "/probe" "read" "/mnt/in" "write" "/mnt/out")' \
	'(volumes (volume (host "./data") (guest "/mnt")))'
from_root 0 '^read=from the host$' -f "$root/vol.conf"
from_root 0 '^write=ok$' -f "$root/vol.conf"
cases=$((cases + 1))
[ -f "$root/data/out" ] || fail "a write through a volume did not reach the host" ""
conf volro '(command "/probe" "read" "/mnt/in" "write" "/mnt/out")' \
	'(volumes (volume (host "./data") (guest "/mnt") (mode ro)))'
from_root 0 '^write=Read-only file system$' -f "$root/volro.conf"
from_root 0 '^read=from the host$' -f "$root/volro.conf"
conf vollink '(command "/probe" "read" "/mnt/in")' \
	'(volumes (volume (host "./data") (guest "/mnt-link")))'
from_root 0 '^read=from the host$' -f "$root/vollink.conf"
conf volmissing '(command "/probe")' '(volumes (volume (host "./data") (guest "/absent")))'
from_root 125 'volume /absent: the guest path is not in the machine, and is made only above an overlay or in a tmpfs' \
	-f "$root/volmissing.conf"
# Above an overlay it is made, in the overlay's upper, and the dir keeps
# no trace of it.
conf volmade '(mutable overlay) (command "/probe" "read" "/absent/deeper/in")' \
	'(volumes (volume (host "./data") (guest "/absent/deeper")))'
from_root 0 '^read=from the host$' -f "$root/volmade.conf"
cases=$((cases + 1))
[ ! -e "$root/rootfs/absent" ] || fail "a volume's guest path was made in the dir itself" ""
conf volhost '(command "/probe")' '(volumes (volume (host "./nodata") (guest "/mnt")))'
from_root 125 'volume /.*/test/cli/\./nodata: No such file or directory' -f "$root/volhost.conf"

# A PID namespace, its /proc, and an init that reaps what is orphaned to it:
# a zombie would still be listed, making three.
mkdir -p "$root/rootfs/proc"
conf pid '(command "/probe" "pid" "orphan" "procs")'
from_root 0 '^pid=2$' -f "$root/pid.conf"
from_root 0 '^procs=2$' -f "$root/pid.conf"

# A bare ref the store holds runs that tree, J.1's image ref in the store.
# Where the user may open /dev/fuse it is served by FUSE from its manifest
# and the store's objects, composefs's tree with no checkout made, under an
# overlay (engine/storefs.c); a read-only root, and a host without FUSE,
# run on its checkout, made once in the store. Either way a write reaches
# neither the store nor the tree committed, and a plan makes nothing.
mkdir -p "$root/rootfs/srv"
printf 'checked by verity\n' > "$root/rootfs/srv/verity"
expect 0 '^stored/root:1 sha256:[0-9a-f]{64}$' "$hull" commit "$root/rootfs" stored/root:1
stored_hex=$(printf '%s\n' "$out" | sed -n 's/^stored\/root:1 sha256://p')
checkout=$XDG_DATA_HOME/hull/store/checkouts/sha256/$stored_hex
printf '(machine (source "stored/root:1") (backend chroot) (hostname "stored") %s)\n' \
	'(command "/probe" "write" "/srv/stored" "cwd")' > "$root/stored.conf"
if [ -r /dev/fuse ] && [ -w /dev/fuse ]; then
	expect 0 "\\(source \"composefs:$XDG_DATA_HOME/hull/store/mounts/$stored_hex\\.[0-9.]*erofs\"\\) \\(mutable overlay\\)" \
		"$hull" plan --resolved -f "$root/stored.conf"
else
	expect 0 "\\(source \"dir:$checkout\"\\) \\(mutable overlay\\)" \
		"$hull" plan --resolved -f "$root/stored.conf"
fi
cases=$((cases + 1))
[ ! -e "$checkout" ] || fail "a plan made the checkout it names" ""
from_root 0 '^write=ok$' -f "$root/stored.conf"
from_root 0 '^cwd=/$' -f "$root/stored.conf"
cases=$((cases + 1))
[ ! -e "$checkout/srv/stored" ] && [ ! -e "$root/rootfs/srv/stored" ] ||
	fail "a machine on a stored tree wrote its checkout or the tree" "$(ls "$checkout/srv" 2>&1)"
if [ -r /dev/fuse ] && [ -w /dev/fuse ]; then
	cases=$((cases + 1))
	[ ! -e "$checkout" ] || fail "a machine served by FUSE checked its tree out" ""
fi
# fs-verity on chroot, (security (verity true)): the FUSE server checks
# each file as it is read against what the manifest names it by, so an
# object changed in the store by a byte, its size kept, reads as an I/O
# error and never the changed byte; put back, it reads again.
if [ -r /dev/fuse ] && [ -w /dev/fuse ]; then
	printf '(machine (source "stored/root:1") (backend chroot) (security (verity true)) %s)\n' \
		'(command "/probe" "read" "/srv/verity")' > "$root/stored-verity.conf"
	from_root 0 '^read=checked by verity$' -f "$root/stored-verity.conf"
	sum=$(sha256sum < "$root/rootfs/srv/verity" | cut -c1-64)
	object=$XDG_DATA_HOME/hull/store/objects/sha256/$(printf '%s' "$sum" | cut -c1-2)/$sum
	cases=$((cases + 1))
	if [ -f "$object" ]; then
		chmod u+w "$object"
		printf 'checked by verify\n' > "$object"
		from_root 0 '^read=Input/output error$' -f "$root/stored-verity.conf"
		printf 'checked by verity\n' > "$object"
		chmod 444 "$object"
		from_root 0 '^read=checked by verity$' -f "$root/stored-verity.conf"
	else
		fail "the store holds no object for /srv/verity" "$object"
	fi
	printf '(machine (source "dir:%s") (backend chroot) (security (verity true)) %s)\n' \
		"$root/rootfs" '(command "/probe")' > "$root/dir-verity.conf"
	from_root 125 'checks a stored tree.s files as they are read' -f "$root/dir-verity.conf"
fi
# A read-only root has no overlay to lie over a FUSE tree, so it runs on
# the checkout, made once and kept.
printf '(machine (source "stored/root:1") (backend chroot) (hostname "stored") %s %s)\n' \
	'(security (readonly_root true))' '(command "/probe" "cwd")' > "$root/stored-ro.conf"
expect 0 "\\(source \"dir:$checkout\"\\)" "$hull" plan --resolved -f "$root/stored-ro.conf"
from_root 0 '^cwd=/$' -f "$root/stored-ro.conf"
cases=$((cases + 1))
[ -d "$checkout/srv" ] || fail "a read-only stored machine made no checkout" ""
inode=$(stat -c %i "$checkout")
from_root 0 '^cwd=/$' -f "$root/stored-ro.conf"
cases=$((cases + 1))
[ "$(stat -c %i "$checkout")" = "$inode" ] || fail "a second run checked the tree out again" ""
printf '(machine (source "stored/root:1") (backend chroot) (mutable direct) %s)\n' \
	'(hostname "stored") (command "/probe")' > "$root/stored-direct.conf"
from_root 125 'stored/root:1 is a stored tree, which nothing writes' -f "$root/stored-direct.conf"
# A ref the store does not hold is an image ref still, docker's.
printf '(machine (source "stored/none:1") (hostname "unstored"))\n' > "$root/unstored.conf"
expect 0 'machine on docker \(ns\): ok' "$hull" plan -f "$root/unstored.conf" --backend docker
# And gc keeps the checkout while a ref reaches its manifest, and takes
# it once none does.
expect 0 '^store: removed 0 manifests, 0 objects and 0 checkouts no ref reaches$' "$hull" gc
cases=$((cases + 1))
[ -d "$checkout" ] || fail "gc took a checkout a ref reaches" ""
rm "$XDG_DATA_HOME/hull/store/refs/stored/root:1"
expect 0 '^store: removed 1 manifests, [0-9]+ objects and 1 checkouts no ref reaches$' "$hull" gc
cases=$((cases + 1))
[ ! -e "$checkout" ] || fail "gc left a checkout no ref reaches" ""

# The core: what it holds, what it kept, who can follow a machine, and
# what (on_disconnect ...) does when the frontend that ran it is killed.
hull_abs="$(cd "$(dirname "$hull")" && pwd)/$(basename "$hull")"
expect 0 '^box +127\.107\.[0-9.]+ +chroot +ns +exited$' "$hull" ps
expect 0 '^out$' "$hull" logs box
expect 0 '^GREETING=hi$' "$hull" logs box
expect 1 'no such machine' "$hull" logs nobody
expect 1 'no such machine' "$hull" stop nobody

conf keep '(command "/probe" "say" "kept" "wait")' '(hostname "kept") (on_disconnect keep)'
conf gone '(command "/probe" "say" "gone" "wait")' '(hostname "gone")'
(cd / && exec "$hull_abs" run -f "$root/keep.conf" > /dev/null 2>&1) &
keeper=$!
(cd / && exec "$hull_abs" run -f "$root/gone.conf" > /dev/null 2>&1) &
goner=$!
tries=0
until "$hull" ps 2>/dev/null | grep -q '^gone .*running$' &&
      "$hull" ps 2>/dev/null | grep -q '^kept .*running$' || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
expect 125 'a machine of that name is running' sh -c 'cd / && exec "$0" run -f "$1"' \
	"$hull_abs" "$root/keep.conf"
# hull stats --guest asks for the machine's own view from inside; the chroot
# engine shares the host's kernel, so there is no inside distinct from it and
# it has no guest_stats op -- the core says so (section 4.10).
expect 1 'no view of a machine from inside' "$hull" stats --guest gone
kill -KILL "$keeper" "$goner"
wait "$keeper" "$goner" 2>/dev/null
sleep 1
expect 0 '^kept +127\.107\.[0-9.]+ +chroot +ns +running$' "$hull" ps
expect 0 '^gone +127\.107\.[0-9.]+ +chroot +ns +exited$' "$hull" ps
# Section 8.1's address, from the id alone: FNV-1a of its bytes, modulo
# 256 * 254, as x * 254 + y - 1. Worked here in Python rather than taken
# from the core, and clash110098 is an id that comes to the same one: it
# takes the next address, says so, and keeps it in its machine state, so
# that it has it again on the next run without a word.
addresses=$(python3 -c '
import sys
h = 2166136261
for b in sys.argv[1].encode():
	h = ((h ^ b) * 16777619) & 0xffffffff
h %= 256 * 254
for n in (h, (h + 1) % (256 * 254)):
	print("127.107.%d.%d" % (n // 254, n % 254 + 1))' kept)
address=$(printf '%s\n' "$addresses" | sed -n 1p)
moved=$(printf '%s\n' "$addresses" | sed -n 2p)
expect 0 "^kept +$address +chroot" "$hull" ps
# A suite run before this one kept it; it begins from its own here.
rm -f "$XDG_DATA_HOME/hull/machines/clash110098/address"
conf clash '(command "/probe" "say" "clash")' '(hostname "clash110098")'
from_root 0 "^clash110098 *\| hull: clash110098's address is machine kept's, so it takes $moved, and keeps it\$|^hull: clash110098's address is machine kept's, so it takes $moved, and keeps it\$" -f "$root/clash.conf"
cases=$((cases + 1))
[ "$(cat "$XDG_DATA_HOME/hull/machines/clash110098/address" 2>/dev/null)" = "$moved" ] ||
	fail "a moved address was not kept as machine state" "$(ls -R "$XDG_DATA_HOME/hull/machines" 2>&1 | head)"
from_root 0 '^clash$' -f "$root/clash.conf"
cases=$((cases + 1))
! printf '%s\n' "$out" | grep -q 'takes' ||
	fail "a kept address was said moved again" "$out"
expect 0 '^kept$' "$hull" logs kept
(timeout 30 "$hull" attach kept > "$root/attach.out" 2>&1; echo "status=$?" >> "$root/attach.out") &
attacher=$!
sleep 0.5
expect 0 '' "$hull" stop kept
wait "$attacher"
cases=$((cases + 1))
grep -q '^status=143$' "$root/attach.out" ||
	fail "attach did not end with the stopped machine's 143" "$(cat "$root/attach.out")"
expect 0 '^kept +127\.107\.[0-9.]+ +chroot +ns +exited$' "$hull" ps

# exec: a command in the running machine, with its environment and
# workdir, this process's stdin, and its own status; it ends with the
# frontend that ran it, and an exited machine takes none.
conf execd '(command "/probe" "wait")' '(hostname "execd") (on_disconnect keep) (workdir "/srv")' \
	'(env (GREETING "hi"))'
(cd / && exec "$hull_abs" run -f "$root/execd.conf" > /dev/null 2>&1) &
execer=$!
tries=0
until "$hull" ps 2>/dev/null | grep -q '^execd .*running$' || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
expect 0 '^host=execd$' "$hull" exec execd -- /probe host cwd env GREETING pid
expect 0 '^cwd=/srv$' "$hull" exec execd -- /probe cwd
# ssh-config: the block before the first Host or Match, after the global
# lines, so that ssh itself, asked with -G, gives *.hull this hull's
# ProxyCommand over a Host * of the user's and nothing else changes; once
# however often it runs, the file's mode kept, and taken out to the byte.
# The last run's is a link, which a case below makes it.
rm -f "$root/home/.ssh/config"
mkdir -p "$root/home/.ssh"
printf 'ServerAliveInterval 30\n\nHost *\n\tProxyCommand /bin/false\n\nmatch host x\n\tPort 2\n' \
	> "$root/home/.ssh/config"
chmod 644 "$root/home/.ssh/config"
cp "$root/home/.ssh/config" "$root/ssh-config.before"
expect 0 '^hull: ssh-config: Host \*\.hull in ' env HOME="$root/home" "$hull" ssh-config
expect 0 '^hull: ssh-config: Host \*\.hull in ' env HOME="$root/home" "$hull" ssh-config
cases=$((cases + 1))
[ "$(grep -c '^Host \*\.hull$' "$root/home/.ssh/config")" = 1 ] &&
	[ "$(sed -n 3p "$root/home/.ssh/config" | cut -c1-24)" = "# hull ssh-config: begin" ] &&
	[ "$(stat -c %a "$root/home/.ssh/config")" = 644 ] ||
	fail "ssh-config's block is not once, in its place, in a file of the same mode" \
		"$(cat "$root/home/.ssh/config")"
cases=$((cases + 1))
said=$(timeout 10 ssh -G -F "$root/home/.ssh/config" web.hull < /dev/null 2>/dev/null)
other=$(timeout 10 ssh -G -F "$root/home/.ssh/config" example.org < /dev/null 2>/dev/null)
printf '%s\n' "$said" | grep -qx "proxycommand \"$(realpath "$hull")\" proxy-ssh %h" &&
	printf '%s\n' "$said" | grep -qx 'serveraliveinterval 30' &&
	printf '%s\n' "$other" | grep -qx 'proxycommand /bin/false' &&
	printf '%s\n' "$other" | grep -qx 'serveraliveinterval 30' ||
	fail "ssh does not read ssh-config's block as given" "$said"
expect 0 '^hull: ssh-config: took Host \*\.hull out of ' env HOME="$root/home" "$hull" ssh-config --remove
cases=$((cases + 1))
cmp -s "$root/ssh-config.before" "$root/home/.ssh/config" ||
	fail "ssh-config --remove did not give back the file as it was" "$(cat "$root/home/.ssh/config")"
# With the block's last line taken out by hand, only the block's own lines go,
# and a file that is a link, into a dotfiles tree, stays one.
{
	printf '# hull ssh-config: begin -- hull keeps these lines; `hull ssh-config --remove` drops them\n'
	printf 'Host *.hull\n\tProxyCommand "/old/hull" proxy-ssh %%h\n'
	cat "$root/ssh-config.before"
} > "$root/dotfile"
ln -sf "$root/dotfile" "$root/home/.ssh/config"
expect 0 '^hull: ssh-config: took Host \*\.hull out of ' env HOME="$root/home" "$hull" ssh-config --remove
cases=$((cases + 1))
cmp -s "$root/ssh-config.before" "$root/home/.ssh/config" ||
	fail "ssh-config --remove took more than its block" "$(cat "$root/home/.ssh/config")"
cases=$((cases + 1))
[ -L "$root/home/.ssh/config" ] || fail "ssh-config made a file of a link" "$(ls -l "$root/home/.ssh")"
expect 1 '^hull: ssh-config: HOME is not set$' env -u HOME "$hull" ssh-config

# A chroot machine's own ports, any of them, since 2026-10-31: dialed on
# its loopback in its network namespace, so proxy-ssh reaches a 22 it
# serves itself, and one nothing listens on is refused; a name that is
# only the suffix names none.
expect 125 "^hull: port 22: Connection refused$" "$hull" proxy-ssh execd.hull
expect 125 '^hull: \.hull names no machine$' "$hull" proxy-ssh .hull
conf cserve '(command "/probe" "serve" "tcp" "22" "serve" "tcp" "22")' '(hostname "cserve")'
rm -f "$root/cserve.out" "$root/cheld.out" "$root/cheld.in"
(cd / && exec timeout -k 2 60 "$hull_abs" run -f "$root/cserve.conf" > "$root/cserve.out" 2>&1) &
server=$!
tries=0
until grep -q '^serving$' "$root/cserve.out" 2>/dev/null || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
heard=$(printf 'hi from ssh\n' | (cd / && timeout 20 "$hull_abs" proxy-ssh cserve 2>&1))
got=$?
# What the machine says of it comes through its output, which reaches
# the file after proxy-ssh has its answer: a load of 25 from other work
# once read the file between the two.
tries=0
until grep -q '^served=' "$root/cserve.out" 2>/dev/null || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
cases=$((cases + 1))
[ "$got" = 0 ] && [ "$heard" = "hello from the machine" ] &&
	grep -q '^served=hi from ssh$' "$root/cserve.out" ||
	fail "proxy-ssh did not carry a chroot machine's own port 22 both ways: $got" \
		"$heard; $(cat "$root/cserve.out")"
# And a signal to proxy-ssh, which ssh ends its ProxyCommand with, ends
# the connection it holds: the core resets it, as docker's does. Its
# input is a fifo this shell holds open, and the probe gives up on a
# silent client after 5 seconds, so the end is looked for in 2.
tries=0
until [ "$(grep -c '^serving$' "$root/cserve.out" 2>/dev/null)" = 2 ] || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
mkfifo "$root/cheld.in"
exec 9<> "$root/cheld.in"
(cd / && exec "$hull_abs" proxy-ssh cserve < "$root/cheld.in" > "$root/cheld.out" 2>&1) &
held=$!
tries=0
until grep -q '^hello from the machine$' "$root/cheld.out" 2>/dev/null || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
kill -HUP "$held" 2>/dev/null
tries=0
while [ -d "/proc/$held" ] && [ "$tries" -lt 8 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
cases=$((cases + 1))
[ ! -d "/proc/$held" ] && grep -q '^hello from the machine$' "$root/cheld.out" ||
	fail "a SIGHUP to proxy-ssh did not end its connection to a chroot machine" \
		"$(cat "$root/cheld.out")"
kill -KILL "$held" 2>/dev/null
wait "$held" 2>/dev/null
exec 9>&-
wait "$server"
expect 0 '^GREETING=hi$' "$hull" exec execd /probe env GREETING
# Small, and counted from 3 in the machine's own PID namespace, where a
# host pid would be neither.
expect 0 '^pid=([3-9]|[1-9][0-9])$' "$hull" exec execd /probe pid
expect 0 '^stdin=from the frontend$' sh -c 'echo from the frontend | "$0" exec execd /probe stdin' \
	"$hull_abs"
expect 0 '^stdin=\(none\)$' sh -c '"$0" exec execd /probe stdin < /dev/null' "$hull_abs"
expect 7 '' "$hull" exec execd /probe exit 7
# The machine's init holds nothing of the core's: none of its sockets,
# and not its lock, which a machine outliving its core would otherwise
# keep held. Its own sockets, its end of the pair it relays the workload
# on and a kept machine's init.sock, are in the core's hands nowhere.
cases=$((cases + 1))
workload=$(ps -eo pid=,args= | awk '$2 == "/probe" && $3 == "wait" {print $1; exit}')
init=$(ps -o ppid= -p "$workload" | tr -d ' ')
core=$(head -1 "$XDG_RUNTIME_DIR/hull/core.lock" 2>/dev/null)
core_sockets=$(ls -l "/proc/$core/fd" 2>/dev/null | grep -o 'socket:\[[0-9]*\]')
held=$(ls -l "/proc/$init/fd" 2>/dev/null | grep 'core\.lock')
for socket in $(ls -l "/proc/$init/fd" 2>/dev/null | grep -o 'socket:\[[0-9]*\]'); do
	printf '%s\n' "$core_sockets" | grep -qxF "$socket" && held="$held $socket"
done
[ -n "$init" ] && [ -n "$core_sockets" ] && [ -z "$held" ] ||
	fail "the machine's init holds the core's descriptors" "$held"
# -t: a terminal of the size this one has, the command's controlling
# terminal, with stderr on it too; a resize reaches it as SIGWINCH. script
# gives the frontend a terminal, which the test does not have.
HULL=$hull_abs SHELL=/bin/sh
export HULL SHELL
expect 0 '^size=101x31' script -qec 'stty cols 101 rows 31; "$HULL" exec -t execd /probe tty' \
	/dev/null
expect 0 '^controlling=yes' script -qec '"$HULL" exec -t execd /probe tty' /dev/null
expect 0 '^merged' script -qec '"$HULL" exec -t execd /probe err merged 2> /dev/null' /dev/null
expect 0 '^size=90x20' script -qec '"$HULL" exec -t execd /probe winch < /dev/tty & sleep 1;
	stty cols 90 rows 20; kill -WINCH $!; wait $!' /dev/null
# The frontend's terminal is raw while it runs: Ctrl-C and Ctrl-D are
# bytes there, and SIGINT and the end of a read on the command's. Cooked,
# the Ctrl-D would end the frontend's input instead, which does not end a
# read on a terminal.
expect 0 'signal=2' sh -c '(sleep 1; printf "\003"; sleep 1) |
	script -qec "\"\$HULL\" exec -t execd /probe trap" /dev/null'
expect 0 '^stdin=\(none\)' sh -c '(sleep 1; printf "\004"; sleep 1) |
	script -qec "\"\$HULL\" exec -t execd /probe stdin" /dev/null'
expect 125 'needs a terminal' "$hull" exec -t execd /probe tty
# ssh: a login shell on a terminal, the frontend's TERM given as its
# argument. The probe, as the machine's /bin/sh, says what it was given.
mkdir -p "$root/rootfs/bin"
cp "$root/rootfs/probe" "$root/rootfs/bin/sh"
expect 0 '^sh 4=xterm-hull' script -qec 'TERM=xterm-hull "$HULL" ssh execd' /dev/null
expect 0 '^sh 2=TERM="\$1" exec /bin/sh -l' script -qec 'TERM=xterm-hull "$HULL" ssh execd' /dev/null
expect 0 '^tty=yes' script -qec 'TERM=xterm-hull "$HULL" ssh execd' /dev/null
expect 0 '^sh 1=-l' script -qec 'unset TERM; "$HULL" ssh execd' /dev/null
expect 125 'ssh needs a terminal' "$hull" ssh execd
# What the core refuses that no frontend of ours sends, sent as another
# frontend might, framed by hand: a 4-byte length, then the message. The
# reply is read until the text asked for, or the core closes.
speak='
import os, socket, struct, sys
s = socket.socket(socket.AF_UNIX)
s.settimeout(5)
# Through the directory, as hull itself does, where the path would be
# longer than a socket address holds.
d = os.open(os.environ["XDG_RUNTIME_DIR"] + "/hull", os.O_PATH)
s.connect("/proc/self/fd/%d/core.sock" % d)
got = b""
def say(m):
	s.sendall(struct.pack(">I", len(m)) + m)
def hear(text):
	global got
	while text not in got:
		chunk = s.recv(4096)
		if not chunk:
			break
		got += chunk
	print(repr(got))
say(b"(5:hello(2:ch1:0)(5:proto1:1))")
'
# A machine's address is the core's, and a plan that gives one is refused.
expect 0 "a plan's address is the core's to give" python3 -c "$speak"'
say(b"(3:run(2:ch1:1)(7:machine4:here)(4:plan(7:address9:127.0.0.1)(5:class2:ns)"
    b"(6:engine6:chroot)(7:machine(6:source5:dir:.))))")
hear(b"6:reason")
'
# A terminal's size is 1..65535, which the core holds to itself.
expect 0 'a window is 1 to 65535' python3 -c "$speak"'
say(b"(4:exec(4:argv6:/probe)(2:ch1:1)(7:machine5:execd)(3:tty(4:cols1:0)(4:rows2:24)))")
hear(b"6:reason")
'
# An exec answers started, and what is refused after that -- here a
# resize of a command with no terminal -- leaves it running.
expect 0 '7:started.*the command has no terminal' python3 -c "$speak"'
say(b"(4:exec(4:argv6:/probe4:wait)(2:ch1:1)(7:machine5:execd)(3:tty5:false))")
hear(b"7:started")
say(b"(5:winch(2:ch1:1)(4:cols2:80)(4:rows2:24))")
hear(b"6:reason")
'
expect 0 '^tty=no' "$hull" exec execd /probe tty
# A signal to the frontend is the command's: it caught this one and went
# on, and its status is what it made of it. Each frontend is in the
# background, outside expect's bound, so it has its own: timeout passes a
# TERM or HUP on to it, and a frontend that will not end on its TERM is
# killed two seconds after.
expect 0 '^signal=15$' sh -c 'timeout -k 2 8 "$0" exec execd /probe trap & sleep 1; kill -TERM $!;
	wait $!' "$hull_abs"
expect 0 '^signal=1$' sh -c 'timeout -k 2 8 "$0" exec execd /probe trap & sleep 1; kill -HUP $!; wait $!' \
	"$hull_abs"
expect 143 '' sh -c 'timeout -k 2 8 "$0" exec execd /probe wait & sleep 1; kill -TERM $!; wait $!' "$hull_abs"
expect 125 '/nope: No such file or directory' "$hull" exec execd /nope
expect 125 '^.*nope: No such file or directory' "$hull" exec execd nope
expect 125 'no such machine' "$hull" exec nobody /probe
cases=$((cases + 1))
timeout -s KILL 1 "$hull" exec execd /probe say exec wait > /dev/null 2>&1
sleep 0.5
# The machine's own and this one's alone: another suite's are /probe too.
count=$(ps -eo args= | grep -Ec '^/probe (wait|say exec wait)$')
[ "$count" = 1 ] || fail "a command outlived the frontend that ran it" "$(ps -eo pid=,args= | awk '$2 == "/probe"')"
# A command ends with its machine, and its frontend hears so: 137, the
# SIGKILL it got as the helper went. The core first said nothing, and the
# frontend waited for good. timeout's own SIGKILL is 137 as well, ten
# seconds on, so the frontend must have ended within five of the stop.
cases=$((cases + 1))
timeout -k 2 8 "$hull" exec execd /probe wait > /dev/null 2>&1 &
ender=$!
sleep 1
stopped=$(date +%s)
"$hull" stop execd > /dev/null 2>&1
wait "$ender"
got=$?
took=$(($(date +%s) - stopped))
[ "$got" = 137 ] && [ "$took" -lt 5 ] ||
	fail "an exec in a stopped machine ended $got after ${took}s, wanted 137 at once" ""
wait "$execer" 2>/dev/null
expect 125 'the machine is not running' "$hull" exec execd /probe

# stdin's flow: the core holds 64 KiB of an exec's input and gives credit
# back as it reaches the command, so input many times that arrives whole
# and in order; a command that does not read for six seconds still gets
# all of it, where the core once refused it after five; and while one
# command is not reading, the core goes on serving everything else. The
# machine sleeps rather than waits, since these take longer than wait's
# twenty seconds.
conf flowd '(command "/probe" "sleep" "90")' '(hostname "flowd") (on_disconnect keep)'
(cd / && exec timeout -k 2 100 "$hull_abs" run -f "$root/flowd.conf" > /dev/null 2>&1) &
flower=$!
tries=0
until "$hull" ps 2>/dev/null | grep -q '^flowd .*running$' || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
want=$(seq 1 200000 | python3 -c 'import sys
h = 2166136261
data = sys.stdin.buffer.read()
for b in data:
	h = ((h ^ b) * 16777619) & 0xffffffff
print("bytes=%d fnv=%08x" % (len(data), h))')
expect 0 "^$want\$" sh -c 'seq 1 200000 | "$0" exec flowd /probe count' "$hull_abs"
expect 0 '^bytes=300000 ' sh -c 'head -c 300000 /dev/zero | "$0" exec flowd /probe sleep 6 count' \
	"$hull_abs"
cases=$((cases + 1))
(head -c 2000000 /dev/zero | timeout -k 2 12 "$hull" exec flowd /probe sleep 8 > /dev/null 2>&1) &
stuck=$!
sleep 1
started=$(date +%s)
out=$(timeout 10 "$hull" exec flowd /probe say free 2>&1)
took=$(($(date +%s) - started))
[ "$out" = free ] && [ "$took" -lt 2 ] ||
	fail "an exec beside one not reading took ${took}s" "$out"
wait "$stuck"
# A frontend killed while its command is not reading: the core ends the
# write under way, then the command, and goes on answering.
cases=$((cases + 1))
head -c 2000000 /dev/zero | timeout -s KILL 2 "$hull" exec flowd /probe sleep 30 > /dev/null 2>&1
sleep 1
out=$(timeout 3 "$hull" ps 2>&1)
count=$(ps -eo args= | grep -c '^/probe sleep 30')
printf '%s\n' "$out" | grep -q '^flowd ' && [ "$count" = 0 ] ||
	fail "a frontend killed with input pending left the core stuck or its command running" \
		"$out; $count left"
# The credit a frontend starts with, and more than that refused.
expect 0 '6:credit\(5:bytes5:65536\).*more input than its credit' python3 -c "$speak"'
say(b"(4:exec(4:argv6:/probe5:count)(2:ch1:1)(7:machine5:flowd)(3:tty5:false))")
hear(b"5:65536")
say(b"(4:data(3:buf65537:" + b"x" * 65537 + b")(2:ch1:1)(2:fd1:0))")
hear(b"6:reason")
'
# Messages of 10000 bytes, so that some straddle the end of the core's
# 64 KiB ring, which the frontend's 16 KiB reads never do; sent within the
# credit given, then compared with what the command counted.
expect 0 '^match$' python3 -c "$speak"'
import random, re
say(b"(4:exec(4:argv6:/probe5:count)(2:ch1:1)(7:machine5:flowd)(3:tty5:false))")
# Random, since a pattern repeating in a divisor of 64 KiB reads the same
# from a ring whose wrap is broken.
data = random.Random(1).randbytes(300000)
sent = 0
while sent < len(data):
	credit = sum(int(n) for n in re.findall(rb"\(6:credit\(5:bytes\d+:(\d+)\)", got))
	if credit - sent < 10000 and credit - sent < len(data) - sent:
		got += s.recv(4096)
		continue
	piece = data[sent:sent + 10000]
	say(b"(4:data(3:buf%d:" % len(piece) + piece + b")(2:ch1:1)(2:fd1:0))")
	sent += len(piece)
say(b"(3:eof(2:ch1:1))")
h = 2166136261
for b in data:
	h = ((h ^ b) * 16777619) & 0xffffffff
want = b"bytes=%d fnv=%08x" % (len(data), h)
while want not in got and b"exited" not in got:
	chunk = s.recv(4096)
	if not chunk:
		break
	got += chunk
print("match" if want in got else "mismatch")
'
# A frontend with no credit waits for it, rather than spinning on a stdin
# it cannot send: three seconds held back cost well under one of CPU.
expect 0 '^cpu=0\.' python3 -c '
import resource, subprocess, sys
subprocess.run(["sh", "-c", "head -c 2000000 /dev/zero | \"$0\" exec flowd /probe sleep 3 > /dev/null 2>&1",
               sys.argv[1]])
u = resource.getrusage(resource.RUSAGE_CHILDREN)
print("cpu=%.2f" % (u.ru_utime + u.ru_stime))
' "$hull_abs"

# Output's flow, the other way: the frontend gives credit back as it
# writes the output out, and the core holds a command's reader once 64 KiB
# is unasked for. So output many times that arrives whole, as the same
# probe on the host writes it; a reader seven seconds behind still gets
# all of it, where the core once stalled for five and dropped its
# frontend; meanwhile the command is held, not read into the core, and
# the core serves everything else.
probe=$dir/rootfs/probe
want=$("$probe" spew 3000000 | "$probe" count)
expect 0 "^$want\$" sh -c '"$0" exec flowd /probe spew 3000000 | "$1" count' "$hull_abs" "$probe"
cases=$((cases + 1))
(timeout -k 2 20 "$hull" exec flowd /probe spew 20000000 | (sleep 7; wc -c) > "$dir/held.out" 2>&1) &
held=$!
sleep 2
count=$(ps -eo args= | grep -c '^/probe spew 20000000')
started=$(date +%s)
out=$(timeout 10 "$hull" exec flowd /probe say free 2>&1)
took=$(($(date +%s) - started))
[ "$count" = 1 ] && [ "$out" = free ] && [ "$took" -lt 2 ] ||
	fail "a command whose reader is behind was not held, or the core with it" \
		"$count running; $out after ${took}s"
wait "$held"
expect 0 '^20000000$' cat "$dir/held.out"
# By hand: a frontend that gives no credit has at most the 64 KiB it
# started with, and as much again for crediting that; credit for more
# than it was sent is refused.
expect 0 '^first=6[0-9]{4} second=6[0-9]{4} refused$' python3 -c "$speak"'
import re
say(b"(4:exec(4:argv6:/probe4:spew7:1000000)(2:ch1:1)(7:machine5:flowd)(3:tty5:false))")
def output():
	total = at = 0
	while at + 4 <= len(got):
		n = struct.unpack(">I", got[at:at + 4])[0]
		if at + 4 + n > len(got):
			break
		m = re.match(rb"\(4:data\(3:buf(\d+):", got[at + 4:at + 4 + n])
		total += int(m.group(1)) if m else 0
		at += 4 + n
	return total
def soak(seconds):
	global got
	s.settimeout(seconds)
	try:
		while True:
			chunk = s.recv(65536)
			if not chunk:
				break
			got += chunk
	except socket.timeout:
		pass
soak(1.5)
first = output()
say(b"(6:credit(5:bytes%d:%d)(2:ch1:1))" % (len(str(first)), first))
soak(1.5)
second = output() - first
say(b"(6:credit(5:bytes10:1000000000)(2:ch1:1))")
soak(0.5)
print("first=%d second=%d %s" % (first, second,
      "refused" if b"more credit than it was sent" in got else "taken"))
'
timeout 10 "$hull" stop flowd > /dev/null 2>&1
wait "$flower" 2>/dev/null

# A machine's own output is read from its log by each follower at that
# follower's pace, and never holds the machine back. So a follower seven
# seconds behind a machine writing 20 MB costs the core nothing -- it once
# stalled for five seconds and dropped the follower -- and hears how many
# bytes left the log before it read them: those and the bytes it read are
# all 20 MB.
conf spewd '(command "/probe" "sleep" "2" "spew" "20000000" "sleep" "4")' '(hostname "spewd")'
cases=$((cases + 1))
(cd / && exec timeout -k 2 30 "$hull_abs" run -f "$root/spewd.conf" > /dev/null 2>&1) &
spewer=$!
tries=0
until "$hull" ps 2>/dev/null | grep -q '^spewd .*running$' || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
(timeout -k 2 25 "$hull" logs -f spewd 2> "$dir/lost.err" | (sleep 7; wc -c) > "$dir/behind.out") &
behind=$!
sleep 3
started=$(date +%s)
out=$(timeout 10 "$hull" ps 2>&1)
took=$(($(date +%s) - started))
printf '%s\n' "$out" | grep -q '^spewd ' && [ "$took" -lt 2 ] ||
	fail "the core stalled behind a follower that was not reading" "$out after ${took}s"
# A client held open, so that the core, idle once the machine has gone,
# does not leave before the cases below; killed after them.
(timeout -k 2 40 python3 -c "$speak"'
import time
time.sleep(35)
' > /dev/null 2>&1) &
holder=$!
wait "$behind"
wait "$spewer"
read_bytes=$(cat "$dir/behind.out")
# Told once each time it was lapped, which can be more than once.
lost=$(sed -n 's/^hull: \([0-9]*\) bytes of output lost: this reader fell behind$/\1/p' \
	"$dir/lost.err" | awk '{ total += $1 } END { if (NR > 0) print total }')
# What it read past the log's last MiB is what the sockets held when it
# fell behind, not a second log queued in the core.
[ -n "$lost" ] && [ "$lost" -gt 0 ] && [ $((read_bytes + lost)) = 20000000 ] &&
	[ "$read_bytes" -lt 2097152 ] ||
	fail "a follower behind read $read_bytes bytes and lost '$lost', of 20000000" \
		"$(cat "$dir/lost.err")"
# Twelve replays of the machine's full 1 MiB log, asked for before any is
# read: each is read from the log as the socket drains, rather than queued
# whole, which would be 12 MiB and drop the frontend.
expect 0 '^eofs=12 bytes=12[0-9]{6}$' python3 -c "$speak"'
import re
for ch in range(1, 13):
	say(b"(4:logs(2:ch%d:%d)(6:follow5:false)(7:machine5:spewd))" % (len(str(ch)), ch))
s.settimeout(10)
eofs = 0
tail = b""
while eofs < 12:
	chunk = s.recv(1 << 20)
	if not chunk:
		break
	got += chunk
	eofs += (tail + chunk).count(b"(3:eof")
	tail = chunk[-5:]
total = sum(int(n) for n in re.findall(rb"\(4:data\(3:buf(\d+):", got))
print("eofs=%d bytes=%d" % (eofs, total))
'
# The run that started a machine holds it back, as a pipe holds the
# command writing into it: a run read seven seconds late still gets every
# byte of a machine's 8 MB, eight times the log, and is told of nothing
# lost; where `logs -f` above, a follower and no more, lost what left the
# log. And a stop is not held up by a run that never reads: the machine
# ends at once, its output taken and dropped.
conf held '(command "/probe" "spew" "8000000")' '(hostname "held") (network none)'
want=$("$probe" spew 8000000 | "$probe" count)
cases=$((cases + 1))
got=$(cd / && timeout -k 2 60 "$hull_abs" run -f "$root/held.conf" 2> "$root/held.err" |
	(sleep 7; "$root/rootfs/probe" count))
[ "$got" = "$want" ] && ! grep -q 'output lost' "$root/held.err" ||
	fail "a run read late lost the machine's output" "$got, not $want: $(cat "$root/held.err")"
conf stuck '(command "/probe" "spew" "50000000")' '(hostname "stuck") (network none)'
# Into a fifo opened here and never read, then closed: the run's next
# write fails, and it ends then, rather than when a reader would.
rm -f "$root/stuck.fifo"
mkfifo "$root/stuck.fifo"
(cd / && exec timeout -k 2 40 "$hull_abs" run -f "$root/stuck.conf" > "$root/stuck.fifo" \
	2> /dev/null) &
stuckrun=$!
exec 8< "$root/stuck.fifo"
tries=0
until "$hull" ps 2>/dev/null | grep -q '^stuck .*running$' || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
sleep 1
started=$(date +%s)
"$hull" stop --timeout 5 stuck > /dev/null 2>&1
took=$(($(date +%s) - started))
cases=$((cases + 1))
[ "$took" -lt 3 ] && ! "$hull" ps 2>/dev/null | grep -q '^stuck .*running$' ||
	fail "a machine held by a run that never read was not stopped at once" "${took}s"
exec 8<&-
wait "$stuckrun" 2> /dev/null
rm -f "$root/stuck.fifo"
# Eight machines writing at once, each a line per write, so each line is
# a frame of its own through its machine's reader thread in the engine:
# every run gets its own lines, whole and in order. The readers once
# shared a static buffer, and one machine's lines landed in another's
# output, 15 of 40 runs here. Under the log's MiB, so nothing is lost by
# design, and twice over, since a round can miss the race. (network
# none), so that no pasta staggers the starts and they write together:
# with one each, the same case on the broken build crossed nothing.
for n in 1 2 3 4 5 6 7 8; do
	conf "lines$n" "(command \"/probe\" \"lines\" \"20000\" \"machine-$n\")" \
		"(hostname \"lines$n\") (network none)"
	"$probe" lines 20000 "machine-$n" > "$root/lines$n.want"
done
cases=$((cases + 1))
crossed=0
for round in 1 2; do
	writers=
	for n in 1 2 3 4 5 6 7 8; do
		(cd / && exec timeout -k 2 60 "$hull_abs" run -f "$root/lines$n.conf" \
			> "$root/lines$n.out" 2> /dev/null) &
		writers="$writers $!"
	done
	for writer in $writers; do
		wait "$writer"
	done
	for n in 1 2 3 4 5 6 7 8; do
		cmp -s "$root/lines$n.out" "$root/lines$n.want" || crossed=$((crossed + 1))
	done
done
[ "$crossed" -eq 0 ] ||
	fail "machines writing at once got each other's output, $crossed of 16 runs" \
		"$(diff "$root/lines1.want" "$root/lines1.out" | head -5)"
# A frontend that sends and never reads what it is answered is dropped once
# 8 MiB of answers wait for it, and nobody else waits meanwhile. Queueing
# them took 10 seconds and more with the host's CPUs oversubscribed, so
# this case's ceiling is 60.
limit=60
expect 0 '^dropped after [0-9]+ requests, and the core answers$' python3 -c "$speak"'
import subprocess
n = 0
try:
	while n < 200000:
		say(b"(4:list(2:ch1:6))")
		n += 1
	print("kept after %d requests" % n)
except (BrokenPipeError, ConnectionResetError):
	r = subprocess.run([sys.argv[1], "ps"], capture_output=True, timeout=5)
	print("dropped after %d requests, and the core %s" % (n,
	      "answers" if r.returncode == 0 else "does not"))
' "$hull_abs"
kill "$holder" 2>/dev/null
wait "$holder" 2>/dev/null

# kill: a signal for the workload, which its init forwards. A TERM the
# probe catches is the probe's to handle, and it goes on to exit 0; a KILL,
# the default as in docker, ends the machine, 137. The run's output is in
# a file, and each signal waits for the probe's "ready", ten seconds at
# most, so it never lands before the probe has a handler.
conf killd '(command "/probe" "trap" "say" "after")' '(hostname "killd")'
await_ready() { # FILE
	tries=0
	until grep -q '^ready$' "$1" 2>/dev/null || [ "$tries" -ge 40 ]; do
		tries=$((tries + 1))
		sleep 0.25
	done
}
cases=$((cases + 1))
rm -f "$root/killd.out"
(cd / && exec timeout -k 2 20 "$hull_abs" run -f "$root/killd.conf" > "$root/killd.out" 2>&1) &
killed=$!
await_ready "$root/killd.out"
expect 0 '' "$hull" kill -s sigterm killd
wait "$killed"
got=$?
[ "$got" = 0 ] && grep -q '^signal=15$' "$root/killd.out" && grep -q '^after$' "$root/killd.out" ||
	fail "a TERM to the workload: run exited $got, wanted 0 after it caught signal 15" \
		"$(cat "$root/killd.out"); core.log: $(tail -20 "$XDG_RUNTIME_DIR/hull/core.log" 2>&1)"
cases=$((cases + 1))
rm -f "$root/killd.out"
(cd / && exec timeout -k 2 20 "$hull_abs" run -f "$root/killd.conf" > "$root/killd.out" 2>&1) &
killed=$!
await_ready "$root/killd.out"
expect 0 '' "$hull" kill killd
wait "$killed"
got=$?
[ "$got" = 137 ] && ! grep -q '^signal=' "$root/killd.out" ||
	fail "a KILL to the workload: run exited $got, wanted 137" "$(cat "$root/killd.out")"
expect 1 'the machine is not running' "$hull" kill killd
expect 1 'no such machine' "$hull" kill nobody
expect 1 'not a signal the core forwards' "$hull" kill -s STOP killd
expect 2 'usage' "$hull" kill -s SIGTERMINATE killd

# What the host spends on a machine, as its engine measures it: 300 ms of
# the probe's CPU and 300 of a child it reaped, 32 MiB touched and 4 MiB
# written, then 400 ms and 4 MiB more in an exec, whose helper reaps it
# outside the machine's pid namespace. CPU time is the probe's own clock,
# so a loaded host makes it slower and not smaller.
conf statsd '(command "/probe" "spin" "300" "reap" "300" "hold" "32" "fill" "/written" "4" "trap")' \
	'(hostname "statsd")'
figure() { # NAME STATS: one figure of hull stats, the cpu in microseconds
	printf '%s\n' "$2" | awk -v name="$1" '$1 == name { gsub(/\./, "", $2); print $2 + 0 }'
}
rm -f "$root/statsd.out"
# Ended by the kill below: 20 s ran out under it at a load of 110.
(cd / && exec timeout -k 2 120 "$hull_abs" run -f "$root/statsd.conf" > "$root/statsd.out" 2>&1) &
statsd=$!
await_ready "$root/statsd.out"
cases=$((cases + 1))
first=$(timeout 10 "$hull" stats statsd 2>&1)
cpu=$(figure cpu "$first")
[ "${cpu:-0}" -ge 590000 ] && [ "$cpu" -lt 5000000 ] ||
	fail "stats: cpu, wanted the probe's 0.3 s and its child's" "$first"
cases=$((cases + 1))
memory=$(figure memory "$first")
[ "${memory:-0}" -ge 33554432 ] && [ "$memory" -lt 268435456 ] ||
	fail "stats: memory, wanted the 32 MiB the probe holds" "$first"
cases=$((cases + 1))
io=$(figure io "$first")
[ "${io:-0}" -ge 4194304 ] && [ "$io" -lt 67108864 ] ||
	fail "stats: io, wanted the 4 MiB the probe wrote" "$first"
expect 0 '^filled=4$' "$hull" exec statsd /probe spin 400 fill /written 4
cases=$((cases + 1))
second=$(timeout 10 "$hull" stats statsd 2>&1)
[ "$(figure cpu "$second")" -ge $((${cpu:-0} + 390000)) ] ||
	fail "stats: an ended exec's cpu, wanted 0.4 s more than before it" "$first
$second"
cases=$((cases + 1))
[ "$(figure io "$second")" -ge $((${io:-0} + 4194304)) ] ||
	fail "stats: an ended exec's io, wanted 4 MiB more than before it" "$first
$second"
# A rate, over two readings: the probe waiting is idle, under 5 % of a
# CPU, and an exec spinning is one CPU's worth at most and, however loaded
# the host, well over that: 29.9 % at a load of 130 on 24 CPUs.
percent() { # STATS: the cpu line's percentage, as a whole number
	printf '%s\n' "$1" | awk '$1 == "cpu" && $3 == "%" { printf "%d\n", $2 }'
}
cases=$((cases + 1))
idle=$(timeout 10 "$hull" stats --over 1 statsd 2>&1)
[ -n "$(percent "$idle")" ] && [ "$(percent "$idle")" -lt 5 ] &&
	printf '%s\n' "$idle" | grep -Eq '^io +[0-9]+ bytes/s$' &&
	printf '%s\n' "$idle" | grep -Eq '^memory +[0-9]+ bytes$' ||
	fail "stats --over: a waiting probe, wanted under 5 % of a CPU" "$idle"
(timeout 20 "$hull" exec statsd /probe spin 3000 > /dev/null 2>&1) &
spinner=$!
sleep 0.5
cases=$((cases + 1))
busy=$(timeout 10 "$hull" stats --over 2 statsd 2>&1)
[ -n "$(percent "$busy")" ] && [ "$(percent "$busy")" -ge 10 ] && [ "$(percent "$busy")" -le 110 ] ||
	fail "stats --over: a spinning exec, wanted 10 to 110 % of a CPU" "$busy"
wait "$spinner"
expect 2 '^hull: stats --over takes 1 to 3600 seconds$' "$hull" stats --over 0 statsd
expect 2 '^hull: stats --over takes 1 to 3600 seconds$' "$hull" stats --over 2s statsd
expect 0 '' "$hull" kill -s TERM statsd
wait "$statsd"
rm -f "$root/rootfs/written"
expect 1 'the machine is not running' "$hull" stats statsd

# A machine whose command runs as another user is counted as any is: its
# processes' io file is that uid's alone to read, for which they were passed
# over whole, and 300 MB held was 5. Where the user has no range of uids
# there is no other to be.
if grep -q "^$(id -un):" /etc/subuid 2> /dev/null; then
	conf statsu '(command "/probe" "spin" "300" "hold" "64" "trap")' \
		'(hostname "statsu") (mutable overlay) (user "1000")'
	rm -f "$root/statsu.out"
	(cd / && exec timeout -k 2 30 "$hull_abs" run -f "$root/statsu.conf" > "$root/statsu.out" 2>&1) &
	statsu=$!
	await_ready "$root/statsu.out"
	cases=$((cases + 1))
	first=$(timeout 10 "$hull" stats statsu 2>&1)
	[ "$(figure memory "$first")" -ge 67108864 ] && [ "$(figure cpu "$first")" -ge 290000 ] ||
		fail "stats: a machine run as a mapped user, wanted its 64 MiB and 0.3 s" "$first"
	expect 0 '' "$hull" kill -s TERM statsu
	wait "$statsu"
fi

# (stdin true): the run's stdin is the command's, whole, its end with it;
# held back while the command reads nothing; and a command that ends with
# none of it read ends the run. Without the word it is empty, as ever.
head -c 3000000 /dev/urandom > "$root/noise"
whole=$(/bin/sh -c 'exec "$0" count < "$1"' "$root/rootfs/probe" "$root/noise")
conf fed '(command "/probe" "count")' '(hostname "fed") (stdin true)'
cases=$((cases + 1))
out=$(cd / && timeout 60 "$hull_abs" run -f "$root/fed.conf" < "$root/noise" 2> /dev/null)
[ -n "$whole" ] && [ "$out" = "$whole" ] || fail "3 MB of a run's stdin, wanted '$whole'" "$out"
cases=$((cases + 1))
out=$(cd / && timeout 60 "$hull_abs" run -f "$root/fed.conf" < /dev/null 2> /dev/null)
case $out in
'bytes=0 '*) ;;
*) fail "a run's empty stdin" "$out" ;;
esac
conf unfed '(command "/probe" "count")' '(hostname "unfed")'
cases=$((cases + 1))
out=$(cd / && timeout 60 "$hull_abs" run -f "$root/unfed.conf" < "$root/noise" 2> /dev/null)
case $out in
'bytes=0 '*) ;;
*) fail "a run with no (stdin true) was given its stdin" "$out" ;;
esac
conf deaf '(command "/probe" "say" "done" "exit" "6")' '(hostname "deaf") (stdin true)'
cases=$((cases + 1))
out=$(cd / && yes | (timeout 30 "$hull_abs" run -f "$root/deaf.conf" 2> /dev/null; echo "ended $?"))
[ "$out" = 'done
ended 6' ] || fail "a command that reads none of its stdin ends the run" "$out"
# One stdin is not every machine's: in a file run whole each has none.
printf '(machines (one (source "dir:./rootfs") (stdin true) (command "/probe" "count")) (two (source "dir:./rootfs") (stdin true) (command "/probe" "count")))\n' \
	> "$root/feds.conf"
cases=$((cases + 1))
out=$(cd / && timeout 60 "$hull_abs" run -f "$root/feds.conf" < "$root/noise" 2> /dev/null | grep -c 'bytes=0 ')
[ "$out" = 2 ] || fail "two machines that each want the one stdin, wanted two with none" "$out"
rm -f "$root/noise"

# An overlay: the directory beneath, what the machine writes in a tmpfs
# above, in the machine's own mount namespace. / keeps the directory's
# mode, as in place; a write and a removal are the machine's, and the
# directory is as it was. An exec sees the machine's root, the overlay.
# A change to a file needs it copied up, with its parents, and the
# namespace maps only the user and the user's group, so where a group
# is another, as /srv's is when the build tree's is, the change fails
# as EOVERFLOW. mapped/ is the user's group's, which maps.
mkdir -p "$root/rootfs/mapped"
chgrp "$(id -g)" "$root/rootfs/mapped"
chmod 755 "$root/rootfs/mapped"
printf 'kept\n' > "$root/rootfs/mapped/kept"
mkdir -p "$root/rootfs/mapped/d"
printf 'f\n' > "$root/rootfs/mapped/d/f"
printf 'kept\n' > "$root/rootfs/srv/kept"
# A machine's /dev, where its tree has one: the host's devices bound into a
# tmpfs of its own, and what is written there not on the tree's disk.
mkdir -p "$root/devroot/dev"
cp "$root/rootfs/probe" "$root/devroot/probe"
printf '(machine (source "dir:./devroot") (backend chroot) (command "/probe" %s))\n' \
	'"kind" "/dev/null" "kind" "/dev/zero" "kind" "/dev/full" "kind" "/dev/urandom" "kind" "/dev/fd" "owner" "/dev/shm" "write" "/dev/stray"' \
	> "$root/devs.conf"
for want in '^kind=chr 1:3$' '^kind=chr 1:5$' '^kind=chr 1:7$' '^kind=chr 1:9$' '^kind=lnk$' \
	'^owner=0:0 1777$' '^write=ok$'; do
	from_root 0 "$want" -f "$root/devs.conf"
done
# (init PATH) on chroot, as on a vm: PID 1 is the image's init, here the
# probe as one, which reaps for ever, and hull's init goes on as its
# child; the workload is not PID 1, and when it ends the image's
# /sbin/poweroff, the probe as one, ends the machine at once. A stop
# reaches the workload by hull's init, as without the key, not after the
# kill. Without a poweroff the machine ends after the grace; an init that
# is not there is refused.
mkdir -p "$root/initroot/sbin" "$root/initroot/proc" "$root/initroot/dev" \
	"$root/initbare/sbin" "$root/initbare/proc" "$root/initbare/dev"
for d in initroot initbare; do
	cp "$probe" "$root/$d/probe"
	cp "$probe" "$root/$d/sbin/init"
done
cp "$probe" "$root/initroot/sbin/poweroff"
printf '(machine (source "dir:./initroot") (backend chroot) (init "/sbin/init") %s)\n' \
	'(command "/probe" "target" "/proc/1/exe" "pid")' > "$root/inited.conf"
started=$(date +%s)
from_root 0 '^target=/sbin/init$' -f "$root/inited.conf"
took=$(( $(date +%s) - started ))
cases=$((cases + 1))
printf '%s\n' "$out" | grep -Eq '^pid=([2-9]|[1-9][0-9]+)$' ||
	fail "a machine handed to its init ran its workload as PID 1" "$out"
cases=$((cases + 1))
[ "$took" -lt 10 ] || fail "a machine handed to its init took ${took}s to end, its poweroff unused" "$out"
printf '(machine (source "dir:./initroot") (backend chroot) (init "/sbin/init") %s)\n' \
	'(hostname "initexec") (command "/probe" "say" "ready" "wait")' > "$root/initexec.conf"
rm -f "$root/initexec.out"
init_hull=$(cd "$(dirname "$hull")" && pwd)/$(basename "$hull")
(cd / && exec timeout 60 "$init_hull" run -f "$root/initexec.conf" > "$root/initexec.out" 2>&1) &
initexec=$!
tries=0
until grep -q '^ready$' "$root/initexec.out" 2>/dev/null || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
expect 0 '^target=/sbin/init$' "$hull" exec initexec /probe target /proc/1/exe
started=$(date +%s)
timeout 30 "$hull" stop --timeout 8 initexec > /dev/null 2>&1
took=$(( $(date +%s) - started ))
wait "$initexec"
cases=$((cases + 1))
[ "$took" -lt 6 ] || fail "a stop of a machine handed to its init took ${took}s: its TERM missed the workload" \
	"$(cat "$root/initexec.out")"
rm -f "$root/initexec.out"
printf '(machine (source "dir:./initbare") (backend chroot) (init "/sbin/init") %s)\n' \
	'(command "/probe" "say" "bare")' > "$root/initbare.conf"
started=$(date +%s)
limit=60
from_root 0 '^bare$' -f "$root/initbare.conf"
took=$(( $(date +%s) - started ))
cases=$((cases + 1))
[ "$took" -ge 18 ] && [ "$took" -lt 45 ] ||
	fail "a machine with no poweroff ended in ${took}s, not after the grace" "$out"
printf '(machine (source "dir:./initroot") (backend chroot) (init "/sbin/nothing") %s)\n' \
	'(command "/probe" "say" "never")' > "$root/noinit.conf"
from_root 125 'no init it can run' -f "$root/noinit.conf"
cases=$((cases + 1))
[ -z "$(ls -A "$root/devroot/dev")" ] || fail "a write to a machine's /dev reached its tree" "$(ls -A "$root/devroot/dev")"
# A machine whose root is the host's own / keeps the host's /dev, whose
# devices are more than the six bound in elsewhere.
extra=
for f in /dev/*; do
	case ${f#/dev/} in null|zero|full|random|urandom|tty) continue ;; esac
	[ -c "$f" ] && extra=$f && break
done
printf '(machine (source "dir:/") (backend chroot) (command "%s" "kind" "%s" "nest"))\n' \
	"$root/devroot/probe" "$extra" > "$root/hostdev.conf"
from_root 0 "^kind=chr $(stat -c '%Hr:%Lr' "$extra")\$" -f "$root/hostdev.conf"
# And takes a user namespace, its root being the namespace's: until
# 2026-12-12 a bind stacked over / left it below, which the kernel takes
# for a chroot and refuses, Operation not permitted.
from_root 0 '^nest=ok$' -f "$root/hostdev.conf"
conf overlay '(mutable overlay)' \
	'(command "/probe" "owner" "/" "write" "/layered" "remove" "/mapped/kept" "read" "/mapped/kept"' \
	'"remove" "/srv/kept")'
from_root 0 'source\.dir\.overlay: emulated: an overlayfs in the machine.s mount namespace' \
	-f "$root/overlay.conf"
# In place, the directory's group may be one the namespace does not map,
# the overflow id, which an overlay's top cannot be given: root's then.
conf ownerin '(command "/probe" "owner" "/")'
inplace=$(cd / && timeout 10 "$hull_abs" run -f "$root/ownerin.conf" 2>&1 | grep '^owner=')
case $inplace in
owner=*:65534\ *) layered="owner=${inplace#owner=}"; layered="${layered%%:*}:0 ${inplace##* }" ;;
*) layered=$inplace ;;
esac
from_root 0 "^$layered\$" -f "$root/overlay.conf"
from_root 0 '^write=ok$' -f "$root/overlay.conf"
from_root 0 '^remove=ok$' -f "$root/overlay.conf"
from_root 0 '^read=No such file or directory$' -f "$root/overlay.conf"
# A directory of the directory's, emptied, removed and made again, is
# empty, which overlayfs keeps in an xattr: user.overlay.*, since the
# namespace cannot write trusted.*, so the mount must say userxattr.
conf opaque '(mutable overlay)' \
	'(command "/probe" "remove" "/mapped/d/f" "rmdir" "/mapped/d" "mkdir" "/mapped/d" "list" "/mapped/d")'
from_root 0 '^rmdir=ok$' -f "$root/opaque.conf"
from_root 0 '^list=$' -f "$root/opaque.conf"
if [ "$(stat -c %g "$root/rootfs/srv")" = "$(id -g)" ]; then
	from_root 0 '^remove=ok$' -f "$root/overlay.conf"
else
	from_root 0 '^remove=Value too large for defined data type$' -f "$root/overlay.conf"
fi
cases=$((cases + 1))
[ ! -e "$root/rootfs/layered" ] && [ "$(cat "$root/rootfs/mapped/kept" 2>&1)" = kept ] &&
	[ -f "$root/rootfs/mapped/d/f" ] &&
	[ "$(cat "$root/rootfs/srv/kept" 2>&1)" = kept ] ||
	fail "an overlay's writes reached the directory" "$(ls -l "$root/rootfs" "$root/rootfs/srv" 2>&1)"
conf overro '(mutable overlay) (security (readonly_root true))' '(command "/probe" "write" "/again")'
from_root 0 '^write=Read-only file system$' -f "$root/overro.conf"
conf overx '(mutable overlay) (hostname "overx")' '(command "/probe" "write" "/layered" "trap")'
rm -f "$root/overx.out"
(cd / && exec timeout -k 2 20 "$hull_abs" run -f "$root/overx.conf" > "$root/overx.out" 2>&1) &
overx=$!
await_ready "$root/overx.out"
expect 0 '^owner=0:0 0644$' "$hull" exec overx /probe owner /layered
expect 0 '^read=kept$' "$hull" exec overx /probe read /mapped/kept
expect 0 '' "$hull" kill -s TERM overx
wait "$overx"
cases=$((cases + 1))
[ ! -e "$root/rootfs/layered" ] || fail "an overlay's write reached the directory through exec's machine" ""
rm -f "$root/rootfs/srv/kept" "$root/rootfs/mapped/kept" "$root/rootfs/mapped/d/f"
rmdir "$root/rootfs/mapped/d" "$root/rootfs/mapped"
# Appendix D's segments on chroot: a tap each, eth0 first, in the
# machine's own network namespace, which (network none) gives it, relayed
# to the core's switch. Two machines on one hear each other in raw frames,
# from a MAC of qemu's prefix, and the shouter is answered; a third, on
# another segment at the same time, hears nothing. The name is this run's.
# Without (network none) a segment is refused, the host's namespace being
# none a tap can be made in.
wire="cwire-$$"
whole_hull=$(cd "$(dirname "$hull")" && pwd)/$(basename "$hull")
conf chearer "(hostname \"chearer\") (network none) (segments \"$wire\")" '(command "/probe" "link" "eth0" "hear" "eth0")'
conf cshouter "(hostname \"cshouter\") (network none) (segments \"$wire\")" \
	'(command "/probe" "link" "eth0" "shout" "eth0" "over the wire")'
conf cloner "(hostname \"cloner\") (network none) (segments \"elsewhere-$$\")" '(command "/probe" "link" "eth0" "hear" "eth0")'
(cd / && exec timeout 60 "$whole_hull" run -f "$root/chearer.conf" > "$root/chearer.out" 2>&1) &
heard=$!
(cd / && exec timeout 60 "$whole_hull" run -f "$root/cloner.conf" > "$root/cloner.out" 2>&1) &
lone=$!
limit=40
from_root 0 '^shout=answered$' -f "$root/cshouter.conf"
wait "$heard"
wait "$lone"
cases=$((cases + 1))
grep -q '^hear=over the wire from 52:54:00:' "$root/chearer.out" ||
	fail "a chroot machine on a segment did not hear the other" "$(cat "$root/chearer.out")"
cases=$((cases + 1))
grep -q '^hear=nothing$' "$root/cloner.out" ||
	fail "a chroot machine on another segment heard something" "$(cat "$root/cloner.out")"
# Appendix D's sibling names on chroot: a segment given a subnet is
# hull's to address, each machine's NIC up at its drawn address, every
# sibling named in an /etc/hosts bound over the tree's, and a datagram
# sent by that name answered by the sibling's own hostname. A bare segment
# in the same file is left as it was: down, no address, its own name alone.
named="named-$$"
printf '(machines (web %s) (db %s) (raw %s))\n' \
	"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (network none) (segments ($named (subnet \"10.77.0.0/24\"))) (command \"/probe\" \"addr\" \"eth0\" \"hosts\" \"db\" \"hosts\" \"db.hull\" \"hosts\" \"web\" \"ask\" \"db\" \"7000\" \"read\" \"/etc/resolv.conf\" \"line\" \"/etc/resolv.conf\" \"options edns0\" \"dns\" \"db\" \"dns\" \"db.hull\" \"dns\" \"nobody\")" \
	"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (network none) (segments ($named (subnet \"10.77.0.0/24\"))) (command \"/probe\" \"addr\" \"eth0\" \"answer\" \"7000\" \"sleep\" \"4\")" \
	"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (network none) (segments \"raw-$$\") (command \"/probe\" \"addr\" \"eth0\" \"read\" \"/etc/hosts\" \"read\" \"/etc/resolv.conf\")" \
	> "$root/named.conf"
limit=60
from_root 0 '^web +\| ask=db at 10\.77\.0\.[0-9]+: db$' -f "$root/named.conf"
named_out=$out
web_at=$(printf '%s\n' "$named_out" | sed -n 's#^web *| addr=eth0 \(10\.77\.0\.[0-9]*\)/24 up$#\1#p')
db_at=$(printf '%s\n' "$named_out" | sed -n 's#^db *| addr=eth0 \(10\.77\.0\.[0-9]*\)/24 up$#\1#p')
cases=$((cases + 1))
[ -n "$web_at" ] && [ -n "$db_at" ] && [ "$web_at" != "$db_at" ] &&
	printf '%s\n' "$named_out" | grep -q "^web *| hosts=db $db_at\$" &&
	printf '%s\n' "$named_out" | grep -q "^web *| hosts=db.hull $db_at\$" &&
	printf '%s\n' "$named_out" | grep -q "^web *| hosts=web $web_at\$" &&
	printf '%s\n' "$named_out" | grep -q "^db *| answer=from $web_at\$" ||
	fail "addressed siblings were not named to each other at their own addresses" "$named_out"
# hull answers at the segment's .1, which resolv.conf names, with edns0 so
# glibc asks with room for 1200 bytes: the sibling by id and by id.hull,
# and a name it has not refused as one it has not.
cases=$((cases + 1))
printf '%s\n' "$named_out" | grep -q '^web *| read=nameserver 10\.77\.0\.1$' &&
	printf '%s\n' "$named_out" | grep -q '^web *| line=yes$' &&
	printf '%s\n' "$named_out" | grep -q "^web *| dns=db $db_at\$" &&
	printf '%s\n' "$named_out" | grep -q "^web *| dns=db.hull $db_at\$" &&
	printf '%s\n' "$named_out" | grep -q '^web *| dns=nobody rcode 3$' ||
	fail "hull at an addressed segment's .1 did not name the siblings" "$named_out"
cases=$((cases + 1))
printf '%s\n' "$named_out" | grep -q '^raw *| addr=eth0 none/0 down$' &&
	[ "$(printf '%s\n' "$named_out" | grep -c '^raw *| read=No such file or directory$')" -eq 1 ] &&
	printf '%s\n' "$named_out" | grep -q '^raw *| read=127.0.0.1.localhost$' ||
	fail "a bare segment beside an addressed one was addressed" "$named_out"
# The same file drawn again gives the same addresses: the draw is the
# machine's id and the segment's name, not the run's.
limit=60
from_root 0 "^web +\| addr=eth0 $web_at/24 up\$" -f "$root/named.conf"
# hull at .1 names a sibling whose port is not on the switch yet: the
# asker's first step, as a daemon's lookup at start is, and the other
# only sleeping, so nothing orders them. /etc/hosts named it from the
# start; DNS answered NXDOMAIN until it had joined.
printf '(machines (first %s) (later %s))\n' \
	"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (network none) (segments (early-$$ (subnet \"10.84.0.0/24\"))) (command \"/probe\" \"dns\" \"later\" \"dns\" \"later.hull\")" \
	"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (network none) (segments (early-$$ (subnet \"10.84.0.0/24\"))) (command \"/probe\" \"sleep\" \"1\")" \
	> "$root/dnsfirst.conf"
from_root 0 '^first +\| dns=later\.hull 10\.84\.0\.[0-9]+$' -f "$root/dnsfirst.conf"
cases=$((cases + 1))
printf '%s\n' "$out" | grep -q '^first *| dns=later 10\.84\.0\.[0-9]*$' ||
	fail "hull at .1 did not name a sibling not yet on the segment" "$out"
# DNS over TCP at .1, through the machine's own kernel, on a link that
# loses two frames in ten each way: .1 sends again what the asker shows
# it lacks, so each answer still comes, the sibling's and NXDOMAIN. Of
# three in ten one answer in a hundred took longer than the asker's 15 s.
printf '(machines (tcpasker %s) (tcpsib %s))\n' \
	"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (network none) (segments (tcpdns-$$ (subnet \"10.86.0.0/24\"))) (impair (tcpdns-$$ (out (loss 0.2)) (in (loss 0.2)))) (command \"/probe\" \"dnstcp\" \"tcpsib\" \"dnstcp\" \"tcpsib.hull\" \"dnstcp\" \"nobody\")" \
	"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (network none) (segments (tcpdns-$$ (subnet \"10.86.0.0/24\"))) (command \"/probe\" \"sleep\" \"1\")" \
	> "$root/dnstcp.conf"
limit=90
from_root 0 '^tcpasker +\| dnstcp=nobody rcode 3$' -f "$root/dnstcp.conf"
cases=$((cases + 1))
printf '%s\n' "$out" | grep -q '^tcpasker *| dnstcp=tcpsib 10\.86\.0\.[0-9]*$' &&
	printf '%s\n' "$out" | grep -q '^tcpasker *| dnstcp=tcpsib\.hull 10\.86\.0\.[0-9]*$' ||
	fail "hull at .1 did not answer over TCP on a lossy link" "$out"
# Ping at .1, through the machine's own kernel: answered, and an address
# of the subnet nobody holds, not.
printf '(machines (pinger %s))\n' \
	"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (network none) (segments (pinged-$$ (subnet \"10.87.0.0/24\"))) (command \"/probe\" \"ping\" \"10.87.0.1\" \"ping\" \"10.87.0.250\")" \
	> "$root/ping.conf"
from_root 0 '^pinger +\| ping=10\.87\.0\.250 none$' -f "$root/ping.conf"
cases=$((cases + 1))
printf '%s\n' "$out" | grep -q '^pinger *| ping=10\.87\.0\.1 ok$' ||
	fail "hull at .1 did not answer a ping" "$out"
# A segment's IPv6 network beside its IPv4 one: each machine its drawn
# IPv6 address on its NIC, the other's in /etc/hosts and from hull at .1
# as AAAA, and reached there over IPv6 across the switch; an address of
# the network nobody holds, not.
printf '(machines (six-a %s) (six-b %s))\n' \
	"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (network none) (segments (dual-$$ (subnet \"10.89.0.0/24\") (subnet6 \"fd42:89::/64\"))) (command \"/probe\" \"sleep\" \"1\" \"addr6\" \"eth0\" \"hosts6\" \"six-b\" \"dns6\" \"six-b\" \"ping6\" \"six-b\" \"ping\" \"fd42:89::99\")" \
	"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (network none) (segments (dual-$$ (subnet \"10.89.0.0/24\") (subnet6 \"fd42:89::/64\"))) (command \"/probe\" \"sleep\" \"5\" \"addr6\" \"eth0\")" \
	> "$root/dual.conf"
limit=60
from_root 0 '^six-a +\| ping=fd42:89::99 none$' -f "$root/dual.conf"
b6=$(printf '%s\n' "$out" | sed -n 's#^six-b *| addr6=eth0 \(fd42:89:[0-9a-f:]*\)/64$#\1#p')
cases=$((cases + 1))
[ -n "$b6" ] && printf '%s\n' "$out" | grep -q '^six-a *| addr6=eth0 fd42:89:[0-9a-f:]*/64$' &&
	printf '%s\n' "$out" | grep -q "^six-a *| hosts6=six-b $b6\$" &&
	printf '%s\n' "$out" | grep -q "^six-a *| dns6=six-b $b6\$" &&
	printf '%s\n' "$out" | grep -q "^six-a *| ping=$b6 ok\$" ||
	fail "two machines on a segment with an IPv6 network did not reach each other by it" "$out"
# A segment of IPv6 alone: no IPv4 address, hull at the network's ::1 the
# nameserver, its AAAA answered over UDP and TCP and no A, ::1 answering
# ping, and the sibling reached.
printf '(machines (only-a %s) (only-b %s))\n' \
	"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (network none) (segments (sixonly-$$ (subnet6 \"fd42:86::/64\"))) (command \"/probe\" \"sleep\" \"1\" \"addr\" \"eth0\" \"read\" \"/etc/resolv.conf\" \"dns6\" \"only-b\" \"dnstcp6\" \"only-b\" \"dns\" \"only-b\" \"ping\" \"fd42:86::1\" \"ping6\" \"only-b\")" \
	"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (network none) (segments (sixonly-$$ (subnet6 \"fd42:86::/64\"))) (command \"/probe\" \"sleep\" \"6\" \"addr6\" \"eth0\")" \
	> "$root/only6.conf"
limit=60
from_root 0 '^only-a +\| read=nameserver fd42:86::1$' -f "$root/only6.conf"
ob6=$(printf '%s\n' "$out" | sed -n 's#^only-b *| addr6=eth0 \(fd42:86:[0-9a-f:]*\)/64$#\1#p')
cases=$((cases + 1))
[ -n "$ob6" ] && printf '%s\n' "$out" | grep -q '^only-a *| addr=eth0 none/0 up$' &&
	printf '%s\n' "$out" | grep -q "^only-a *| dns6=only-b $ob6\$" &&
	printf '%s\n' "$out" | grep -q "^only-a *| dnstcp6=only-b $ob6\$" &&
	printf '%s\n' "$out" | grep -q '^only-a *| dns=only-b rcode 0$' &&
	printf '%s\n' "$out" | grep -q '^only-a *| ping=fd42:86::1 ok$' &&
	printf '%s\n' "$out" | grep -q "^only-a *| ping=$ob6 ok\$" ||
	fail "two machines on a segment of IPv6 alone were not named and reached by hull at ::1" "$out"
# (advertise true): a machine's own kernel solicits a router as its NIC
# comes up and makes its SLAAC address from hull's advertisement; one on
# a segment hull does not advertise makes none.
printf '(machines (ra-a %s) (ra-b %s))\n' \
	"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (network none) (segments (adv-$$ (subnet6 \"fd42:84::/64\") (advertise true))) (command \"/probe\" \"slaac\" \"eth0\")" \
	"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (network none) (segments (quiet-$$ (subnet6 \"fd42:83::/64\"))) (command \"/probe\" \"slaac\" \"eth0\")" \
	> "$root/advert.conf"
limit=60
from_root 0 '^ra-a +\| slaac=eth0 fd42:84::[0-9a-f:]*ff:fe[0-9a-f:]*$' -f "$root/advert.conf"
cases=$((cases + 1))
printf '%s\n' "$out" | grep -q '^ra-b *| slaac=eth0 none$' ||
	fail "a machine on a segment hull does not advertise made a SLAAC address" "$out"
# (advertise_every D): a machine that takes advertisements only after its
# kernel would have solicited -- IPv6 brought back up with accept_ra 0,
# then 1, so that it solicits nothing -- makes its SLAAC address from one
# hull sends unasked; on a segment advertised only when asked, none.
late='"tell" "/proc/sys/net/ipv6/conf/eth0/accept_ra" "0" "tell" "/proc/sys/net/ipv6/conf/eth0/disable_ipv6" "1" "tell" "/proc/sys/net/ipv6/conf/eth0/disable_ipv6" "0" "sleep" "3" "tell" "/proc/sys/net/ipv6/conf/eth0/accept_ra" "1" "slaac" "eth0"'
printf '(machines (ra-late %s) (ra-asked %s))\n' \
	"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (network none) (segments (every-$$ (subnet6 \"fd42:82::/64\") (advertise true) (advertise_every \"2s\"))) (command \"/probe\" $late)" \
	"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (network none) (segments (asked-$$ (subnet6 \"fd42:81::/64\") (advertise true))) (command \"/probe\" $late)" \
	> "$root/advevery.conf"
limit=60
from_root 0 '^ra-late +\| slaac=eth0 fd42:82::[0-9a-f:]*ff:fe[0-9a-f:]*$' -f "$root/advevery.conf"
cases=$((cases + 1))
[ "$(printf '%s\n' "$out" | grep -c '| tell=ok$')" = 8 ] &&
	printf '%s\n' "$out" | grep -q '^ra-asked *| slaac=eth0 none$' ||
	fail "a machine taking advertisements late made a SLAAC address where hull sends none unasked" "$out"
# The compose dialect (section 9): `hull up` runs the compose file beside
# it with no step between, saying on stderr what it does not translate,
# and `-f` gives one to plan as to run. Its services share the project's
# `default` network as a segment, so one finds another by its name, over
# DNS at .1 and in /etc/hosts, as under compose. A service with no image
# is refused, and a directory with no compose file says so.
mkdir -p "$root/orderdata"
cat > "$root/compose.yaml" <<'YML'
services:
  web:
    image: "dir:./rootfs"
    command: ["/probe", "say", "from compose", "env", "GREETING", "host", "dns", "db", "hosts", "db", "dns6", "db"]
    environment:
      GREETING: hi
    hostname: composed
    depends_on:
      db:
        condition: service_healthy
  db:
    image: "dir:./rootfs"
    command: ["/probe", "write", "/data/composed", "sleep", "4"]
    volumes:
      - ./orderdata:/data
    healthcheck:
      test: ["CMD", "/probe", "present", "/data/composed"]
      interval: 1s
networks:
  default:
    driver: bridge
    enable_ipv6: true
YML
rm -f "$root/orderdata/composed"
limit=60
expect 0 '^web +\| host=composed$' sh -c 'cd "$1" && exec "$2" up' up "$root" "$hull_abs"
for want in '^web +\| from compose$' '^web +\| GREETING=hi$' \
	'^web +\| dns=db 10\.1[6-9][0-9]\.[0-9]+\.[0-9]+$' '^web +\| hosts=db 10\.1[6-9][0-9]\.' \
	'^web +\| dns6=db fd[0-9a-f]{2}:[0-9a-f]{1,4}:[0-9a-f]{1,4}:' \
	'^compose\.yaml: network default: driver not translated$'; do
	cases=$((cases + 1))
	printf '%s\n' "$out" | grep -Eq -- "$want" || fail "hull up: no line matches /$want/" "$out"
done
cases=$((cases + 1))
printf '%s\n' "$out" | grep -q 'depends_on\|healthcheck' && fail "hull up said it did not translate depends_on" "$out"
expect 0 'compose\.yaml: db on chroot \(ns\): ok' "$hull" plan -f "$root/compose.yaml" --backend chroot
printf 'services:\n  lost:\n    command: ["true"]\n' > "$root/noimage.yaml"
expect 125 'noimage\.yaml: lost: no image to run it from' "$hull" up -f "$root/noimage.yaml"
# A build: with no Dockerfile says which it looked for.
printf 'services:\n  lost:\n    build: ./lost\n' > "$root/nodockerfile.yaml"
expect 125 'lost/Dockerfile: cannot open' "$hull" up -f "$root/nodockerfile.yaml"
expect 125 'no compose\.yaml' sh -c 'cd "$1" && exec "$2" up' up "$root/rootfs" "$hull_abs"
# A foreign arch on chroot, rootless: the probe built for arm64, run
# translated by the host's qemu-user through binfmt_misc in the machine's
# own user namespace, the plan saying so; and its registration seen by
# nothing outside the machine.
arm64_probe="$root/../arm64/rootfs/probe"
if [ -x "$arm64_probe" ] && [ -x /usr/bin/qemu-aarch64 ]; then
	printf '(machine (source "dir:../arm64/rootfs") (backend chroot) (mutable overlay) (arch arm64) (command "/probe" "arch" "say" "translated"))\n' \
		> "$root/arm64.conf"
	limit=60
	expect 0 '^arch=aarch64$' "$hull" run -f "$root/arm64.conf"
	for want in '^translated$' 'arch\.arm64: emulated: translated by the host.s qemu-user'; do
		cases=$((cases + 1))
		printf '%s\n' "$out" | grep -Eq -- "$want" || fail "arm64 on chroot: no line matches /$want/" "$out"
	done
	cases=$((cases + 1))
	! grep -q '^hull-aarch64$' /proc/sys/fs/binfmt_misc/* 2>/dev/null &&
		[ ! -e /proc/sys/fs/binfmt_misc/hull-aarch64 ] ||
		fail "arm64 on chroot: its emulator was registered outside the machine" ""
	# The same tree stored as arm64 and run by its ref: the machine names
	# no arch, and takes the manifest's.
	expect 0 '^armtree/1 sha256:' "$hull" commit --arch arm64 "$root/../arm64/rootfs" armtree/1
	printf '(machine (source "armtree/1") (backend chroot) (command "/probe" "arch"))\n' \
		> "$root/armtree.conf"
	limit=60
	expect 0 '^arch=aarch64$' "$hull" run -f "$root/armtree.conf"
	# A running arm64 machine committed with no --arch: stored as arm64,
	# its arch the machine's, as the core lists it, not the host's.
	printf '(machine (source "dir:../arm64/rootfs") (backend chroot) (mutable overlay) (arch arm64) (hostname "armlive") (on_disconnect stop) (command "/probe" "say" "ready" "wait"))\n' \
		> "$root/armlive.conf"
	rm -f "$root/armlive.out"
	(cd / && exec timeout -k 2 30 "$hull_abs" run -f "$root/armlive.conf" > "$root/armlive.out" 2>&1) &
	armlive=$!
	tries=0
	until grep -q '^ready$' "$root/armlive.out" 2>/dev/null || [ "$tries" -ge 40 ]; do
		tries=$((tries + 1))
		sleep 0.25
	done
	armid=$("$hull" ps | awk '$3 == "chroot" && $5 == "running" {print $1; exit}')
	expect 0 '^armlive/1 sha256:' "$hull" commit "${armid:-none}" armlive/1
	expect 0 '\(arch arm64\)' "$hull" manifest show armlive/1
	timeout 10 "$hull" kill -s KILL "${armid:-none}" > /dev/null 2>&1
	wait "$armlive" 2>/dev/null
else
	echo "cli: arm64 on chroot not measured: no arm64 probe (aarch64-linux-gnu-gcc) or no qemu-aarch64"
fi
# A segment of 40 machines, past the 32 a segment took before, each
# up at its own address and all on the switch at once, each staying a
# while: a network of a /24's size, not a handful.
{
	printf '(machines'
	for n in $(seq 1 40); do
		printf ' (m%u (source "dir:./rootfs") (backend chroot) (mutable overlay) (network none) (segments (wide-%s (subnet "10.85.0.0/24"))) (command "/probe" "addr" "eth0" "sleep" "5"))' "$n" "$$"
	done
	printf ')\n'
} > "$root/wide.conf"
limit=120
from_root 0 '^m40 +\| addr=eth0 10\.85\.0\.[0-9]+/24 up$' -f "$root/wide.conf"
cases=$((cases + 1))
[ "$(printf '%s\n' "$out" | grep -E '^m[0-9]+ +\| addr=eth0 10\.85\.0\.[0-9]+/24 up$' | sed 's/.*addr=eth0 //' | sort -u | wc -l)" -eq 40 ] ||
	fail "a segment of 40 machines was not 40 at 40 addresses" "$out"
# A tree whose /etc has a group the machine's namespace does not map --
# one of the user's own others, which neither the one-id map nor the
# subordinate range covers, as a setgid shared directory gives -- with no
# /etc/hosts and resolv.conf a link: hull's two files are made above the
# overlay all the same, rather than copying /etc up with an owner it
# cannot give, EOVERFLOW, and so is a volume's guest path below /srv,
# which hull makes nothing else in;
# /etc's own file still seen, and the tree not written.
other_group=$(id -G | tr ' ' '\n' | grep -vx "$(id -g)" | head -1)
if [ -n "$other_group" ]; then
	mkdir -p "$root/grouproot/etc" "$root/grouproot/srv" "$root/groupdata"
	cp "$probe" "$root/grouproot/probe"
	printf 'shared\n' > "$root/groupdata/given"
	printf 'kept\n' > "$root/grouproot/etc/motd"
	ln -sfn ../run/resolv.conf "$root/grouproot/etc/resolv.conf"
	chgrp "$other_group" "$root/grouproot/etc" "$root/grouproot/srv" &&
		chmod 2775 "$root/grouproot/etc" "$root/grouproot/srv"
	printf '(machines (gweb %s))\n' \
		"(source \"dir:./grouproot\") (backend chroot) (mutable overlay) (network none) (segments (grouped-$$ (subnet \"10.83.0.0/24\"))) (volumes (volume (host \"$root/groupdata\") (guest \"/srv/data/in\"))) (command \"/probe\" \"hosts\" \"gweb\" \"read\" \"/etc/resolv.conf\" \"read\" \"/etc/motd\" \"read\" \"/srv/data/in/given\")" \
		> "$root/grouped.conf"
	from_root 0 '^gweb +\| hosts=gweb 10\.83\.0\.[0-9]+$' -f "$root/grouped.conf"
	cases=$((cases + 1))
	printf '%s\n' "$out" | grep -q '^gweb *| read=nameserver 10\.83\.0\.1$' &&
		printf '%s\n' "$out" | grep -q '^gweb *| read=kept$' &&
		printf '%s\n' "$out" | grep -q '^gweb *| read=shared$' &&
		[ ! -e "$root/grouproot/etc/hosts" ] && [ ! -e "$root/grouproot/srv/data" ] &&
		[ -L "$root/grouproot/etc/resolv.conf" ] ||
		fail "a tree whose /etc's group is not mapped did not take hull's names and a volume, or was written" "$out"
else
	echo "cli: an unmapped group's /etc not measured: the user is in no group but their own"
fi
# A tree used in place has no /etc/hosts to bind over, and is not written
# to make one; a subnet for one segment twice, and a segment addressed
# for one machine and bare for another, are refused before anything runs.
conf inplace "(network none) (segments (inplace-$$ (subnet \"10.78.0.0/24\"))) (command \"/probe\" \"say\" \"ran\")"
from_root 125 'names go over /etc/hosts, which is not in the machine' -f "$root/inplace.conf"
printf '(machines (a %s) (b %s))\n' \
	"(source \"dir:./rootfs\") (backend chroot) (network none) (segments (two-$$ (subnet \"10.79.0.0/24\"))) (command \"/probe\" \"say\" \"ran\")" \
	"(source \"dir:./rootfs\") (backend chroot) (network none) (segments (two-$$ (subnet \"10.80.0.0/24\"))) (command \"/probe\" \"say\" \"ran\")" \
	> "$root/twosub.conf"
from_root 125 "segment two-$$ is given two subnets" -f "$root/twosub.conf"
printf '(machines (a %s) (b %s))\n' \
	"(source \"dir:./rootfs\") (backend chroot) (network none) (segments (half-$$ (subnet \"10.81.0.0/24\"))) (command \"/probe\" \"say\" \"ran\")" \
	"(source \"dir:./rootfs\") (backend chroot) (network none) (segments \"half-$$\") (command \"/probe\" \"say\" \"ran\")" \
	> "$root/half.conf"
from_root 125 "names it without its subnet" -f "$root/half.conf"
# Start order: web is (after db), and db is ready once its ready command
# finds the file it writes a second in; web, looking for that file first,
# ends 0 only when started after it. db given up on at its timeout starts
# nothing after it; one that ends before it is ready, nothing either.
mkdir -p "$root/orderdata"
rm -f "$root/orderdata/up"
order() { # NAME DB-COMMAND DB-READY
	printf '(machines (web %s) (db %s))\n' \
		"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (network none) (after db) (volumes (volume (host \"$root/orderdata\") (guest \"/data\"))) (command \"/probe\" \"present\" \"/data/up\" \"say\" \"web found it\")" \
		"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (network none) (volumes (volume (host \"$root/orderdata\") (guest \"/data\"))) $2 (ready $3)" \
		> "$root/$1.conf"
}
order ordered '(command "/probe" "sleep" "1" "write" "/data/up" "sleep" "2")' \
	'(command "/probe" "present" "/data/up") (interval "1s")'
limit=30
from_root 0 '^web +\| web found it$' -f "$root/ordered.conf"
rm -f "$root/orderdata/up"
order unready '(command "/probe" "sleep" "5")' \
	'(command "/probe" "present" "/data/never") (timeout "2s")'
limit=30
from_root 125 '^hull: db: not ready after 2s: its ready command exited 1, saying: absent=/data/never$' \
	-f "$root/unready.conf"
cases=$((cases + 1))
printf '%s\n' "$out" | grep -q '^web ' && fail "a machine started after one not ready" "$out"
order ordergone '(command "/probe" "exit" "0")' '(command "/probe" "present" "/data/never")'
limit=30
from_root 125 '^hull: web: not started: db ended before it was ready$' -f "$root/ordergone.conf"
# Or ready by a port of its own taking a connection, since 2026-10-31,
# which needs no tool in the image: dialed in the machine's namespace on
# chroot, so web starts only once db serves, the file db writes just
# before it listens there for web to find; and one that never serves is
# given up on, the dial's refusal said.
portready() { # NAME DB-COMMAND DB-READY
	printf '(machines (web %s) (db %s))\n' \
		"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (network none) (after db) (volumes (volume (host \"$root/orderdata\") (guest \"/data\"))) (command \"/probe\" \"present\" \"/data/up\" \"say\" \"web found it\")" \
		"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (network none) (volumes (volume (host \"$root/orderdata\") (guest \"/data\"))) $2 (ready $3)" \
		> "$root/$1.conf"
}
rm -f "$root/orderdata/up"
portready portready '(command "/probe" "sleep" "2" "write" "/data/up" "serve" "tcp" "5432")' \
	'(port 5432) (interval "1s")'
limit=30
from_root 0 '^web +\| web found it$' -f "$root/portready.conf"
rm -f "$root/orderdata/up"
portready portunready '(command "/probe" "sleep" "5")' '(port 5432) (timeout "2s")'
limit=30
from_root 125 '^hull: db: not ready after 2s: its ready port 5432: Connection refused$' \
	-f "$root/portunready.conf"
cases=$((cases + 1))
printf '%s\n' "$out" | grep -q '^web ' && fail "a machine started after a port not ready" "$out"
# A test's client ends its run, the server that would serve for ever
# stopped and no failure; its own status the run's; and of two, the run
# ends with the last.
ending() { # NAME CLIENT-COMMAND OTHER
	printf '(machines (client %s) (server %s) (other %s))\n' \
		"(source \"dir:./rootfs\") (backend chroot) (network none) (after server) (ends_run true) (command \"/probe\" $2)" \
		"(source \"dir:./rootfs\") (backend chroot) (network none) (ready (port 5432)) (command \"/probe\" \"serve\" \"tcp\" \"5432\" \"sleep\" \"600\")" \
		"(source \"dir:./rootfs\") (backend chroot) (network none) $3" > "$root/$1.conf"
}
ending ending '"say" "tested"' '(command "/probe" "sleep" "600")'
limit=30
from_root 0 '^client +\| tested$' -f "$root/ending.conf"
# One that others wait for the end of: after it alone, with 0.
printf '(machines (app %s) (migrate %s))\n' \
	"(source \"dir:./rootfs\") (backend chroot) (network none) (after migrate) (command \"/probe\" \"present\" \"/data/migrated\" \"say\" \"found\") (mutable overlay) (volumes (volume (host \"$root/orderdata\") (guest \"/data\")))" \
	"(source \"dir:./rootfs\") (backend chroot) (network none) (ready (ended true)) (command \"/probe\" \"sleep\" \"1\" \"write\" \"/data/migrated\") (mutable overlay) (volumes (volume (host \"$root/orderdata\") (guest \"/data\")))" \
	> "$root/migrate.conf"
rm -f "$root/orderdata/migrated"
limit=30
from_root 0 '^app +\| found$' -f "$root/migrate.conf"
ending endingbad '"exit" "3"' '(command "/probe" "sleep" "600")'
limit=30
from_root 3 '' -f "$root/endingbad.conf"
ending endingtwo '"say" "tested"' '(ends_run true) (command "/probe" "sleep" "4" "say" "the last")'
limit=30
from_root 0 '^other +\| the last$' -f "$root/endingtwo.conf"
# Segments beside NAT, as a vm has them beside passt: pasta's eth0 first,
# the segments' NICs from eth1; an addressed segment's siblings named by
# /etc/hosts and reached by name across the core's switch, the machine
# asking hull at .1, which names the sibling and asks the host's resolvers
# the rest, so a name outside is answered rather than refused; and a bare
# segment's eth1 left down and given no address, as under (network none).
natseg="natseg-$$"
printf '(machines (nweb %s) (ndb %s) (nraw %s))\n' \
	"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (segments ($natseg (subnet \"10.84.0.0/24\"))) (command \"/probe\" \"addr\" \"eth0\" \"addr\" \"eth1\" \"read\" \"/etc/resolv.conf\" \"hosts\" \"ndb\" \"ask\" \"ndb\" \"7000\" \"dns\" \"ndb\" \"dns\" \"hull-test.invalid\")" \
	"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (segments ($natseg (subnet \"10.84.0.0/24\"))) (command \"/probe\" \"addr\" \"eth0\" \"addr\" \"eth1\" \"answer\" \"7000\")" \
	"(source \"dir:./rootfs\") (backend chroot) (segments \"natraw-$$\") (command \"/probe\" \"addr\" \"eth0\" \"addr\" \"eth1\")" \
	> "$root/natseg.conf"
limit=60
from_root 0 '^nweb +\| ask=ndb at 10\.84\.0\.[0-9]+: ndb$' -f "$root/natseg.conf"
natseg_out=$out
ndb_at=$(printf '%s\n' "$natseg_out" | sed -n 's#^ndb *| addr=eth1 \(10\.84\.0\.[0-9]*\)/24 up$#\1#p')
cases=$((cases + 1))
[ -n "$ndb_at" ] &&
	printf '%s\n' "$natseg_out" | grep -q '^nweb *| addr=eth0 10\.0\.2\.15/24 up$' &&
	printf '%s\n' "$natseg_out" | grep -q '^ndb *| addr=eth0 10\.0\.2\.15/24 up$' &&
	printf '%s\n' "$natseg_out" | grep -q '^nweb *| addr=eth1 10\.84\.0\.[0-9]*/24 up$' &&
	printf '%s\n' "$natseg_out" | grep -q "^nweb *| hosts=ndb $ndb_at\$" &&
	printf '%s\n' "$natseg_out" | grep -q '^ndb *| answer=from 10\.84\.0\.[0-9]*$' ||
	fail "addressed siblings beside NAT were not on eth1, named and reached, with pasta's eth0" "$natseg_out"
# REFUSED is what .1 gave before it asked on; .invalid is NXDOMAIN by RFC
# 6761, but any answer of the host's resolver will do.
cases=$((cases + 1))
printf '%s\n' "$natseg_out" | grep -q '^nweb *| read=nameserver 10\.84\.0\.1$' &&
	printf '%s\n' "$natseg_out" | grep -q "^nweb *| dns=ndb $ndb_at\$" &&
	printf '%s\n' "$natseg_out" | grep -Eq '^nweb +\| dns=hull-test\.invalid rcode [0-4]$' ||
	fail "a machine beside NAT did not ask .1, for its sibling and, asked on, for a name outside" "$natseg_out"
cases=$((cases + 1))
printf '%s\n' "$natseg_out" | grep -q '^nraw *| addr=eth0 10\.0\.2\.15/24 up$' &&
	printf '%s\n' "$natseg_out" | grep -q '^nraw *| addr=eth1 none/0 down$' ||
	fail "a bare segment beside NAT was not eth1, down and unaddressed" "$natseg_out"
# Each file draws only its own machines' addresses, so the switch is where
# two files on one addressed segment meet: with a /29's five hosts all held
# by one file, a machine of another file on the same subnet is refused,
# as is another subnet for the segment; a bare machine joins as before.
full="full-$$"
held='(source "dir:./rootfs") (backend chroot) (mutable overlay) (network none) (segments ('"$full"' (subnet "10.82.0.0/29"))) (command "/probe" "sleep" "8")'
printf '(machines (h1 %s) (h2 %s) (h3 %s) (h4 %s) (h5 %s))\n' "$held" "$held" "$held" "$held" "$held" \
	> "$root/full.conf"
(cd / && exec timeout 60 "$whole_hull" run -f "$root/full.conf" > "$root/full.out" 2>&1) &
fullrun=$!
tries=0
until "$hull" segment "$full" > "$root/full.counts" 2>&1 &&
	[ "$(grep -Ec '^h[1-5] +out ' "$root/full.counts")" -eq 5 ]; do
	tries=$((tries + 1))
	[ "$tries" -lt 60 ] || break
	sleep 0.25
done
conf another "(mutable overlay) (network none) (segments ($full (subnet \"10.82.0.0/29\"))) (command \"/probe\" \"say\" \"ran\")"
from_root 125 "its address on segment $full, 10\\.82\\.0\\.[2-6], is machine h[1-5]'s" -f "$root/another.conf"
conf widened "(mutable overlay) (network none) (segments ($full (subnet \"10.82.0.0/24\"))) (command \"/probe\" \"say\" \"ran\")"
from_root 125 "segment $full is 10\\.82\\.0\\.0/29, as machine h[1-5] has it, and this machine gives it 10\\.82\\.0\\.0/24" -f "$root/widened.conf"
conf barejoin "(network none) (segments \"$full\") (command \"/probe\" \"say\" \"ran\")"
from_root 0 '^ran$' -f "$root/barejoin.conf"
cases=$((cases + 1))
wait "$fullrun" ||
	fail "a file holding a segment's addresses did not run whole" "$(cat "$root/full.out")"
# A machine joining a running segment is named by hull at .1 as soon as
# its port is, though no file put it in another's /etc/hosts: one file's
# early, another's late, each looking the other up by name. The segment's
# name is fixed, not this run's pid: each file draws its own machine's
# address from its id and the name, and under dyn-$$ one run in 253 drew
# both the same and was refused, as two files that clash are. Under "dyn"
# early draws .237 and late .227; the suite's core is its own, so the
# name meets no other run's.
dyn="dyn"
conf early "(hostname \"early\") (mutable overlay) (network none) (segments ($dyn (subnet \"10.83.0.0/24\"))) (command \"/probe\" \"addr\" \"eth0\" \"sleep\" \"5\" \"dns\" \"late\" \"hosts\" \"late\")"
conf late "(hostname \"late\") (mutable overlay) (network none) (segments ($dyn (subnet \"10.83.0.0/24\"))) (command \"/probe\" \"addr\" \"eth0\" \"dns\" \"early\" \"sleep\" \"8\")"
(cd / && exec timeout 60 "$whole_hull" run -f "$root/early.conf" > "$root/early.out" 2>&1) &
earlyrun=$!
tries=0
until "$hull" segment "$dyn" > "$root/dyn.counts" 2>&1 && grep -Eq '^early +out ' "$root/dyn.counts"; do
	tries=$((tries + 1))
	[ "$tries" -lt 60 ] || break
	sleep 0.25
done
limit=30
from_root 0 '^dns=early 10\.83\.0\.[0-9]+$' -f "$root/late.conf"
late_out=$out
wait "$earlyrun"
early_at=$(sed -n 's#^addr=eth0 \(10\.83\.0\.[0-9]*\)/24 up$#\1#p' "$root/early.out")
late_at=$(printf '%s\n' "$late_out" | sed -n 's#^addr=eth0 \(10\.83\.0\.[0-9]*\)/24 up$#\1#p')
cases=$((cases + 1))
[ -n "$early_at" ] && [ -n "$late_at" ] &&
	printf '%s\n' "$late_out" | grep -q "^dns=early $early_at\$" &&
	grep -q "^dns=late $late_at\$" "$root/early.out" &&
	grep -q '^hosts=late none$' "$root/early.out" ||
	fail "a machine joining a running segment was not named both ways" "$(cat "$root/early.out"; printf '%s\n' "$late_out")"
# Impairment in the switch, changed during a run: a hearer and a shouter
# on one segment, the shouter's way out cut before it shouts, its frames
# counted lost, then healed, so a later shout is heard and answered.
cut="cut-$$"
printf '(machines (hearer %s) (shouter %s))\n' \
	"(source \"dir:./rootfs\") (backend chroot) (network none) (segments \"$cut\") (command \"/probe\" \"link\" \"eth0\" \"hear\" \"eth0\")" \
	"(source \"dir:./rootfs\") (backend chroot) (network none) (segments \"$cut\") (command \"/probe\" \"link\" \"eth0\" \"sleep\" \"3\" \"shout\" \"eth0\" \"through\")" \
	> "$root/cut.conf"
(cd / && exec timeout 60 "$whole_hull" run -f "$root/cut.conf" > "$root/cut.out" 2>&1) &
cutrun=$!
cases=$((cases + 1))
tries=0
until "$hull" segment "$cut" impair shouter out loss=1 2> "$root/impair.err"; do
	tries=$((tries + 1))
	[ "$tries" -lt 40 ] || break
	sleep 0.25
done
[ "$tries" -lt 40 ] || fail "a segment's impairment could not be set" "$(cat "$root/impair.err")"
cases=$((cases + 1))
tries=0
until "$hull" segment "$cut" > "$root/counts.out" 2>&1 &&
	grep -Eq '^shouter +out frames=[1-9][0-9]* .* lost=[1-9]' "$root/counts.out"; do
	tries=$((tries + 1))
	[ "$tries" -lt 60 ] || break
	sleep 0.25
done
[ "$tries" -lt 60 ] || fail "a cut link's frames were not counted lost" "$(cat "$root/counts.out")"
expect 0 '' "$hull" segment "$cut" impair shouter out delay=5 jitter=1 distribution=pareto correlation=0.5
expect 1 'a correlation is from 0 to below 1' "$hull" segment "$cut" impair shouter out correlation=1
expect 1 'a distribution is uniform, normal or pareto' "$hull" segment "$cut" impair shouter out distribution=lumpy
expect 0 '' "$hull" segment "$cut" impair shouter out
wait "$cutrun"
cases=$((cases + 1))
grep -q '^shouter | shout=answered$' "$root/cut.out" && grep -q '^hearer  | hear=through from 52:54:00:' "$root/cut.out" ||
	fail "a healed link was not heard across" "$(cat "$root/cut.out")"
# An impairment the spec gives, from the machine's first frame: the
# shouter's way out down, so that not even its kernel's frames reach the
# hearer, its loss counted; healed during the run, its shout is heard.
cutin="cutin-$$"
printf '(machines (hearer %s) (shouter %s))\n' \
	"(source \"dir:./rootfs\") (backend chroot) (network none) (segments \"$cutin\") (command \"/probe\" \"link\" \"eth0\" \"hear\" \"eth0\")" \
	"(source \"dir:./rootfs\") (backend chroot) (network none) (segments \"$cutin\") (impair ($cutin (out (down true)))) (command \"/probe\" \"link\" \"eth0\" \"sleep\" \"1\" \"shout\" \"eth0\" \"through\")" \
	> "$root/cutin.conf"
(cd / && exec timeout 60 "$whole_hull" run -f "$root/cutin.conf" > "$root/cutin.out" 2>&1) &
cutinrun=$!
cases=$((cases + 1))
tries=0
until "$hull" segment "$cutin" > "$root/cutin.counts" 2>&1 &&
	grep -Eq '^shouter +out frames=[1-9][0-9]* .* lost=[1-9]' "$root/cutin.counts"; do
	tries=$((tries + 1))
	[ "$tries" -lt 60 ] || break
	sleep 0.25
done
[ "$tries" -lt 60 ] && grep -Eq '^hearer +in +frames=0 ' "$root/cutin.counts" ||
	fail "a spec's impairment did not hold from the first frame" "$(cat "$root/cutin.counts")"
expect 0 '' "$hull" segment "$cutin" impair shouter out
wait "$cutinrun"
cases=$((cases + 1))
grep -q '^shouter | shout=answered$' "$root/cutin.out" ||
	fail "a spec's impairment healed at runtime was not heard across" "$(cat "$root/cutin.out")"
# The run says so on stderr, for the machine whose spec gives it alone,
# since nothing in a machine's own output shows its link impaired.
cases=$((cases + 1))
grep -q "/cutin\\.conf: shouter: segment $cutin impaired on the way out from the first frame; hull segment $cutin counts it\$" "$root/cutin.out" &&
	! grep -q '/cutin\.conf: hearer: segment' "$root/cutin.out" ||
	fail "a spec's impairment was not noticed for its machine alone" "$(cat "$root/cutin.out")"
# A spec's gemodel given only its p takes netem's defaults: r 1-p and a
# bad state's loss 1. With p 1 the first frame finds the good state and
# passes, the link goes bad and r 0 keeps it there, so every frame after
# it is lost: counted while the machine runs, its kernel's own frames
# being enough. A wrong r alternates, a wrong bad_loss loses none.
gem="gem-$$"
conf gemodel "(network none) (segments \"$gem\") (impair ($gem (out (gemodel (p 1))))) (command \"/probe\" \"link\" \"eth0\" \"sleep\" \"6\")"
(cd / && exec timeout 60 "$whole_hull" run -f "$root/gemodel.conf" > "$root/gemodel.out" 2>&1) &
gemrun=$!
tries=0
until "$hull" segment "$gem" > "$root/gemodel.counts" 2>&1 &&
	grep -Eq '^[a-z0-9]+ +out +frames=([3-9]|[1-9][0-9]+) ' "$root/gemodel.counts"; do
	tries=$((tries + 1))
	[ "$tries" -lt 80 ] || break
	sleep 0.25
done
gem_frames=$(sed -n 's/^[a-z0-9]* *out *frames=\([0-9]*\) .*/\1/p' "$root/gemodel.counts")
gem_lost=$(sed -n 's/^[a-z0-9]* *out .* lost=\([0-9]*\).*/\1/p' "$root/gemodel.counts")
wait "$gemrun"
cases=$((cases + 1))
[ -n "$gem_frames" ] && [ -n "$gem_lost" ] && [ "$gem_frames" -ge 3 ] &&
	[ "$gem_lost" -eq $((gem_frames - 1)) ] ||
	fail "a spec's gemodel of p alone did not take netem's defaults" "$(cat "$root/gemodel.counts")"
# One for a segment the machine is not on is refused before it runs, and
# docker has no link of the core's to impair.
conf offwire "(network none) (segments \"on-$$\") (impair (off-$$ (out (loss 0.5)))) (command \"/probe\" \"say\" \"ran\")"
from_root 125 'impair names a segment the machine is not on' -f "$root/offwire.conf"
expect 0 'machine on docker \(ns\): ok' "$hull" check --backend docker -f "$root/offwire.conf"
expect 1 'no machine is on that segment' "$hull" segment "nowhere-$$"

# A capture of the shouter's way out, started by hull segment during the
# run with a path relative to where it is asked, the core writing it whole:
# a pcap file of Ethernet whose frames include the shout, the probe's
# EtherType and its text; and one asked of a segment no machine is on
# refused.
capseg="capseg-$$"
printf '(machines (hearer %s) (shouter %s))\n' \
	"(source \"dir:./rootfs\") (backend chroot) (network none) (segments \"$capseg\") (command \"/probe\" \"link\" \"eth0\" \"hear\" \"eth0\")" \
	"(source \"dir:./rootfs\") (backend chroot) (network none) (segments \"$capseg\") (command \"/probe\" \"link\" \"eth0\" \"sleep\" \"3\" \"shout\" \"eth0\" \"captured\")" \
	> "$root/capseg.conf"
rm -f "$root/capseg.pcap"
(cd / && exec timeout 60 "$whole_hull" run -f "$root/capseg.conf" > "$root/capseg.out" 2>&1) &
caprun=$!
tries=0
until (cd "$root" && "$whole_hull" segment "$capseg" capture shouter out capseg.pcap frames=50) 2> "$root/capseg.err"; do
	tries=$((tries + 1))
	[ "$tries" -lt 40 ] || break
	sleep 0.25
done
wait "$caprun"
cases=$((cases + 1))
shouts=$(timeout 30 python3 - "$root/capseg.pcap" <<'PY' 2>&1
import struct, sys
data = open(sys.argv[1], "rb").read()
magic, major, minor, _, _, snap, link = struct.unpack("<IHHiIII", data[:24])
assert (magic, major, minor, link) == (0xa1b23c4d, 2, 4, 1), "not pcap of Ethernet, ns"
at, shouts = 24, 0
while at < len(data):
    sec, ns, size, whole = struct.unpack("<IIII", data[at:at + 16])
    frame = data[at + 16:at + 16 + size]
    assert size == whole == len(frame) and ns < 10**9, "a record not whole"
    shouts += frame[12:14] == b"\x88\xb5" and b"captured" in frame
    at += 16 + size
print(shouts)
PY
)
[ "$tries" -lt 40 ] && [ "$shouts" -ge 1 ] 2>/dev/null &&
	grep -q '^hearer  | hear=captured from 52:54:00:' "$root/capseg.out" ||
	fail "a capture of a machine's way out did not hold its shout" "$shouts $(cat "$root/capseg.err" "$root/capseg.out")"
expect 1 'no machine is on that segment' "$hull" segment "nowhere-$$" capture all in "$root/none.pcap"

# A targeted fault set at runtime: the shouter's frames whose payload has
# 'o' (its text's first byte) at offset 1 dropped, so the hearer hears
# nothing and the shouter's way out counts them matched and tampered.
tam="tam-$$"
printf '(machines (hearer %s) (shouter %s))\n' \
	"(source \"dir:./rootfs\") (backend chroot) (network none) (segments \"$tam\") (command \"/probe\" \"link\" \"eth0\" \"hear\" \"eth0\")" \
	"(source \"dir:./rootfs\") (backend chroot) (network none) (segments \"$tam\") (command \"/probe\" \"link\" \"eth0\" \"sleep\" \"2\" \"shout\" \"eth0\" \"over\")" \
	> "$root/tam.conf"
(cd / && exec timeout 60 "$whole_hull" run -f "$root/tam.conf" > "$root/tam.out" 2>&1) &
tamrun=$!
cases=$((cases + 1))
tries=0
until "$hull" segment "$tam" impair shouter out 2>/dev/null &&
      "$hull" segment "$tam" tamper shouter out match=1:6f drop=1 2> "$root/tam.err"; do
	tries=$((tries + 1))
	[ "$tries" -lt 40 ] || break
	sleep 0.25
done
[ "$tries" -lt 40 ] || fail "a runtime tamper could not be set" "$(cat "$root/tam.err")"
tries=0
until "$hull" segment "$tam" > "$root/tam.counts" 2>&1 &&
      grep -Eq '^shouter +out .* matched=[1-9][0-9]* tampered=[1-9]' "$root/tam.counts"; do
	tries=$((tries + 1))
	[ "$tries" -lt 120 ] || break
	sleep 0.25
done
[ "$tries" -lt 120 ] || fail "a tamper's matched frames were not counted" "$(cat "$root/tam.counts")"
# A fault's bad shape is refused by the core while the segment is live.
expect 1 'OFFSET:HEX' "$hull" segment "$tam" tamper shouter out match=notanumber
"$hull" stop --timeout 5 hearer > /dev/null 2>&1
"$hull" stop --timeout 5 shouter > /dev/null 2>&1
wait "$tamrun" 2>/dev/null
# And in the spec, before the machine runs.
conf badtam "(network none) (segments \"bt-$$\") (tamper (bt-$$ (out (set \"0:ff\")))) (command \"/probe\" \"say\" \"ran\")"
from_root 125 'a set needs a rewrite probability' -f "$root/badtam.conf"

# The switch injecting a frame of its own: a broadcast of EtherType
# 0x88b5 carrying "test", from a source MAC no machine has, reaches the
# hearer and is counted injected, apart from what crosses the link.
inj="inj-$$"
conf injhear "(hostname \"injhear\") (network none) (segments \"$inj\") (command \"/probe\" \"link\" \"eth0\" \"hear\" \"eth0\" \"sleep\" \"5\")"
(cd / && exec timeout 60 "$whole_hull" run -f "$root/injhear.conf" > "$root/injhear.out" 2>&1) &
injrun=$!
cases=$((cases + 1))
tries=0
until "$hull" segment "$inj" > /dev/null 2>&1; do
	tries=$((tries + 1))
	[ "$tries" -lt 40 ] || break
	sleep 0.25
done
[ "$tries" -lt 40 ] || fail "the inject segment never came up" ""
# A machine not on the segment is refused while it is up.
expect 1 'that machine is not on the segment' "$hull" segment "$inj" inject nobody frame=ffffffffffff02000000009988b50474
"$hull" segment "$inj" inject all frame=ffffffffffff02000000009988b50474657374 count=5 every=40 2> "$root/inj.err" ||
	fail "inject was refused" "$(cat "$root/inj.err")"
tries=0
until grep -q '^hear=test from 02:00:00:00:00:99$' "$root/injhear.out" || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
cases=$((cases + 1))
grep -q '^hear=test from 02:00:00:00:00:99$' "$root/injhear.out" ||
	fail "an injected frame was not heard" "$(cat "$root/injhear.out")"
cases=$((cases + 1))
"$hull" segment "$inj" 2> /dev/null | grep -Eq '^injhear +in .* injected=[1-9]' ||
	fail "an injected frame was not counted" "$("$hull" segment "$inj" 2>&1)"
# An injector goes with its machine: one that would last for ever, set for
# this machine, is not heard by the next of its name on the segment, which
# another machine has kept.
conf injkeep "(hostname \"injkeep\") (network none) (segments \"$inj\") (command \"/probe\" \"sleep\" \"50\")"
(cd / && exec timeout 60 "$whole_hull" run -f "$root/injkeep.conf" > "$root/injkeep.out" 2>&1) &
injkeep=$!
tries=0
until "$hull" segment "$inj" 2> /dev/null | grep -q '^injkeep ' || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
"$hull" segment "$inj" inject injhear size=64 count=1000000 every=100 2> "$root/inj.err" ||
	fail "a lasting injector was refused" "$(cat "$root/inj.err")"
"$hull" stop --timeout 5 injhear > /dev/null 2>&1
wait "$injrun" 2>/dev/null
(cd / && exec timeout 60 "$whole_hull" run -f "$root/injhear.conf" > "$root/injhear.out" 2>&1) &
injrun=$!
tries=0
until "$hull" segment "$inj" 2> /dev/null | grep -Eq '^injhear +in ' || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
sleep 1
out=$("$hull" segment "$inj" 2>&1)
cases=$((cases + 1))
printf '%s\n' "$out" | grep -E '^injhear +in ' | grep -Eq ' injected=[1-9]|gone' &&
	fail "a machine hears the injector of an ended one of its name" "$out"
"$hull" stop --timeout 5 injhear > /dev/null 2>&1
wait "$injrun" 2>/dev/null
"$hull" stop --timeout 5 injkeep > /dev/null 2>&1
wait "$injkeep" 2>/dev/null
expect 1 'no machine is on that segment' "$hull" segment "gone-$$" inject all size=64 count=10
# A machine paused: every process of it stopped where it is, its ticks,
# a child's, ceasing while it is and going on after; a paused machine is
# shown so, and stopped at once, having been let go on first.
conf pausing '(hostname "pausing") (command "/probe" "ticks" "300")'
(cd / && exec timeout 60 "$whole_hull" run -f "$root/pausing.conf" > "$root/pausing.out" 2>&1) &
pauser=$!
ticks() { grep -c '^tick=' "$root/pausing.out"; }
# Up to 50 s for its first ticks: a start at a load of 25 from other work
# once took more than the 20 s this allowed, and the pause then found no
# machine.
tries=0
until [ "$(ticks)" -ge 3 ] || [ "$tries" -ge 200 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
expect 0 '' "$hull" pause pausing
expect 0 '^pausing +127\.107\.[0-9.]+ +chroot +ns +paused$' "$hull" ps
expect 1 'the machine is paused already' "$hull" pause pausing
# Every process stopped, the ticking child's too, as the host sees them:
# the ticks reach here through the init, which relays them, so the init
# alone stopped would stop them too.
cases=$((cases + 1))
states=$(ps -eo stat=,args= | awk '$2 == "/probe" && $3 == "ticks" { print $1 }')
[ "$(printf '%s\n' "$states" | grep -c '^T')" = 2 ] && ! printf '%s\n' "$states" | grep -qv '^T' ||
	fail "a paused machine's processes were not all stopped" "$states"
sleep 0.3
before=$(ticks)
sleep 1.5
cases=$((cases + 1))
[ "$(ticks)" = "$before" ] || fail "a paused machine went on ticking" "$before, then $(ticks)"
expect 0 '' "$hull" unpause pausing
expect 1 'the machine is not paused' "$hull" unpause pausing
sleep 1.5
cases=$((cases + 1))
[ "$(ticks)" -ge $((before + 5)) ] || fail "an unpaused machine did not go on" "$before, then $(ticks)"
expect 0 '' "$hull" pause pausing
# The stop's TERM is heard at once, where a machine left stopped would
# hear only the KILL its timeout ends in, five seconds on.
started=$(date +%s)
# A walk of an air's: its legs, as many as it may have, whatever they are
# long, and one more refused, not a walk that ends short of it.
legs=
for leg in 01 02 03 04 05 06 07 08 09 10 11 12 13 14 15 16; do
	legs="$legs 100.0$leg 200.0$leg 0.00$leg"
done
expect 0 '' "$hull" air walks place pausing 0 0
expect 0 '' "$hull" air walks move pausing $legs 7 9 0
sleep 0.5
expect 0 'pausing.* 7(\.0+)? 9(\.0+)?' "$hull" air walks where pausing
expect 1 '17 at most' "$hull" air walks move pausing $legs 7 9 0 1 1 0
# A grace is seconds, not what is half read as some: 5m was 5 s, then KILL.
expect 2 '^hull: stop --timeout is a number of seconds, not 5m$' "$hull" stop --timeout 5m pausing
expect 2 '^hull: stop --timeout is a number of seconds, not soon$' "$hull" stop --timeout soon pausing
expect 0 '' "$hull" stop --timeout 5 pausing
took=$(($(date +%s) - started))
cases=$((cases + 1))
[ "$took" -lt 3 ] || fail "a paused machine was stopped only by its timeout" "${took}s"
wait "$pauser"
cases=$((cases + 1))
! grep -q '^tick=300$' "$root/pausing.out" || fail "a paused machine was not stopped" "$(tail -3 "$root/pausing.out")"
expect 1 'no such machine' "$hull" pause nobody
expect 2 'is not an impairment' "$hull" segment "nowhere-$$" impair all in wobble=1
expect 2 'a direction is in, out or both' "$hull" segment "nowhere-$$" impair all sideways
conf csegment "(network host) (segments \"$wire\")" '(command "/probe" "say" "never")'
from_root 125 'a chroot machine on a segment needs a network namespace of its own: not \(network host\)' -f "$root/csegment.conf"
# Where the host gives the user no subordinate range, one uid is mapped
# and said once, with its way round: root in a user namespace of the
# user's own has none here, so hull run there, with a core of its own in
# a runtime directory of its own, which the suite's core outside would
# otherwise map from. Where many are mapped, nothing is said.
mkdir -p "$root/onerun"
chmod 700 "$root/onerun"
conf onemap '(mutable overlay) (command "/probe" "say" "ran")'
expect 0 '^hull: one uid is mapped, .* hull doctor gives the line that mends it$' \
	unshare -r env XDG_RUNTIME_DIR="$root/onerun" sh -c 'cd / && exec "$0" run -f "$1"' \
	"$(cd "$(dirname "$hull")" && pwd)/$(basename "$hull")" "$root/onemap.conf"
from_root 0 '^ran$' -f "$root/onemap.conf"
cases=$((cases + 1))
printf '%s\n' "$out" | grep -q 'one uid is mapped' &&
	fail "one uid was said where many are mapped" "$out"
# (user ...): whom the command runs as, by the machine's own files, as many
# uids mapped and as the one the host gives. One uid can be any uid, so there
# the map itself says it, with nothing to switch to.
mkdir -p "$root/userfs/etc" "$root/userfs/proc" "$root/userfs/dev"
cp "$root/rootfs/probe" "$root/userfs/probe"
printf 'root:x:0:0::/root:/x\napp:x:4321:4322::/home/app:/x\n' > "$root/userfs/etc/passwd"
printf 'app:x:4322:\nextra:x:4400:app\n' > "$root/userfs/etc/group"
user_conf() { # NAME ENTRIES...
	name=$1
	shift
	printf '(machine (source "dir:./userfs") (backend chroot) (mutable overlay) %s)\n' "$*" > "$root/$name.conf"
}
user_conf username '(command "/probe" "uid" "env" "HOME") (user "app")'
from_root 0 '^uid=4321$' -f "$root/username.conf"
says_home=$out
cases=$((cases + 1))
printf '%s\n' "$says_home" | grep -q '/home/app' || fail "a user's HOME came from its passwd" "$says_home"
user_conf userhome '(command "/probe" "env" "HOME") (user "app") (env (HOME "/given"))'
from_root 0 '/given' -f "$root/userhome.conf"
user_conf usernum '(command "/probe" "uid") (user "5000:5001")'
from_root 0 '^uid=5000$' -f "$root/usernum.conf"
# Its stdio is given to it, as an image's log linked to /dev/stderr opens it
# again by path: nginx's is, and it would not start.
user_conf userlog '(command "/probe" "write" "/dev/stderr") (user "app")'
from_root 0 '^write=ok$' -f "$root/userlog.conf"
user_conf usernone '(command "/probe" "uid") (user "nobody")'
from_root 125 'names a user the machine.s /etc/passwd does not' -f "$root/usernone.conf"
user_conf usergroup '(command "/probe" "uid") (user "app:nogroup")'
from_root 125 'names a group the machine.s /etc/group does not' -f "$root/usergroup.conf"
user_conf userinit '(init "/probe") (user "app")'
from_root 125 'an \(init ...\) starts its own' -f "$root/userinit.conf"
expect 0 '^uid=4321$' \
	unshare -r env XDG_RUNTIME_DIR="$root/onerun" sh -c 'cd / && exec "$0" run -f "$1"' \
	"$(cd "$(dirname "$hull")" && pwd)/$(basename "$hull")" "$root/username.conf"
sleep 2
user_conf userexec '(command "/probe" "say" "up" "wait") (user "app") (hostname "asapp")'
timeout 20 "$hull" run -f "$root/userexec.conf" > /dev/null 2>&1 &
pid=$!
n=0
while [ "$n" -lt 50 ] && ! "$hull" ps 2> /dev/null | grep -q '^asapp .* running'; do
	sleep 0.2
	n=$((n + 1))
done
expect 0 '^uid=4321$' "$hull" exec asapp -- /probe uid
"$hull" stop asapp > /dev/null 2>&1
wait "$pid"
# (stop_signal ...) and (stop_grace ...): what a stop sends, and how long it
# waits for that, unless the caller says. A workload that traps QUIT says so;
# one that ignores what it is sent is killed when the grace ends.
user_conf stopquit '(command "/probe" "trap" "say" "ended") (stop_signal "SIGQUIT") (hostname "stopq")'
timeout 25 "$hull" run -f "$root/stopquit.conf" > "$root/stopq.out" 2>&1 &
pid=$!
n=0
while [ "$n" -lt 50 ] && ! "$hull" ps 2> /dev/null | grep -q '^stopq .* running'; do
	sleep 0.2
	n=$((n + 1))
done
sleep 0.5
"$hull" stop stopq > /dev/null 2>&1
wait "$pid"
expect 0 '^signal=3$' cat "$root/stopq.out"
user_conf stopbad '(command "/probe" "say" "no") (stop_signal "SIGNOPE")'
from_root 125 'names no signal' -f "$root/stopbad.conf"
# A grace of a second ends sooner than the 10 a stop gives by default, and
# one named by --timeout beats it.
user_conf stopshort '(command "/probe" "ignore" "wait") (stop_grace "1s") (hostname "stopg")'
timeout 25 "$hull" run -f "$root/stopshort.conf" > /dev/null 2>&1 &
pid=$!
n=0
while [ "$n" -lt 50 ] && ! "$hull" ps 2> /dev/null | grep -q '^stopg .* running'; do
	sleep 0.2
	n=$((n + 1))
done
sleep 0.5
began=$(date +%s)
"$hull" stop stopg > /dev/null 2>&1
took=$(($(date +%s) - began))
wait "$pid"
cases=$((cases + 1))
[ "$took" -le 5 ] || fail "(stop_grace 1s) took ${took}s" ''
# (hosts ...), (dns ...), (ulimits ...) and (sysctls ...), read from inside.
user_conf names '(network nat) (hosts "db.internal:10.0.0.5") (dns "9.9.9.9") (ulimits "core=0:0")' \
	'(sysctls "net.core.somaxconn=1234") (command "/probe" "read" "/etc/resolv.conf" "read" "/proc/sys/net/core/somaxconn")'
from_root 0 '^read=nameserver 9.9.9.9$' -f "$root/names.conf"
says_more=$out
cases=$((cases + 1))
printf '%s\n' "$says_more" | grep -q '^read=1234$' || fail '(sysctls ...) reached the machine' "$says_more"
user_conf hostbad '(hosts "noaddress") (command "/probe" "say" "no")'
from_root 125 'each NAME:ADDRESS' -f "$root/hostbad.conf"
user_conf limitbad '(ulimits "nofile=9:1") (command "/probe" "say" "no")'
from_root 125 'soft at most hard' -f "$root/limitbad.conf"
user_conf ctlbad '(network nat) (sysctls "kernel.pid_max=4194304") (command "/probe" "say" "no")'
from_root 125 'net.\* alone' -f "$root/ctlbad.conf"
user_conf ctlhost '(network host) (sysctls "net.core.somaxconn=1") (command "/probe" "say" "no")'
from_root 125 'a network namespace of the machine.s own' -f "$root/ctlhost.conf"
# (tmpfs ...): a path a read-only root can write, and nothing left behind it.
mkdir -p "$root/userfs/scratch"
user_conf tmpfsro '(command "/probe" "write" "/scratch/x") (tmpfs "/scratch")' \
	'(security (readonly_root true)) (mutable direct)'
sed -i 's/ (mutable overlay)//' "$root/tmpfsro.conf"
from_root 0 '^write=ok$' -f "$root/tmpfsro.conf"
cases=$((cases + 1))
[ ! -e "$root/userfs/scratch/x" ] || fail 'a tmpfs wrote through to the tree' ''
user_conf tmpfssized '(command "/probe" "fsflags" "/scratch" "write" "/scratch/x") (tmpfs "/scratch:size=3M")'
from_root 0 '^fsflags=.* size=3$' -f "$root/tmpfssized.conf"
user_conf tmpfsbad '(command "/probe") (tmpfs "/scratch:size=3m")'
from_root 125 'must be a size above zero' -f "$root/tmpfsbad.conf"
# An end that leaves something is said and is no success: a file put in
# the machine's directory on the host, which its engine knows nothing of.
# One that ends well beside it is as it was.
left_dir=$(mktemp -d "$root/left.XXXXXX")
user_conf leaves '(hostname "leaves") (command "/probe" "say" "up" "sleep" "3")'
(tries=0
until set -- "$left_dir"/hull/chroot-*; [ -d "$1" ] || [ "$tries" -ge 100 ]; do
	tries=$((tries + 1))
	sleep 0.1
done
: > "$1/stray") &
expect 125 'hull: left behind: .*/hull/chroot-[0-9-]*, with stray$' \
	env XDG_RUNTIME_DIR="$left_dir" HULL_CORE_IDLE=1 "$hull" run -f "$root/leaves.conf"
wait $!
expect 0 '^leaves +125 left behind ' env XDG_RUNTIME_DIR="$left_dir" HULL_CORE_IDLE=1 "$hull" runs
expect 0 '^up$' env XDG_RUNTIME_DIR="$left_dir" HULL_CORE_IDLE=1 "$hull" run -f "$root/leaves.conf"
rm -f "$left_dir"/hull/chroot-*/stray
rmdir "$left_dir"/hull/chroot-* 2> /dev/null

# The host's own / read-only, what is mounted beneath it with it: until
# 2026-12-17 the host's /dev/shm was written through. The machine's own
# /dev/shm takes a write the host does not see; the other is in this build
# tree, on a filesystem of its own where /home is one.
mark=hull-ro-$$
printf '(machine (source "dir:/") (mutable direct) (hostname "rohost") (network none) (security (readonly_root true)) (command "%s" "write" "/dev/shm/%s" "write" "%s/%s"))\n' \
	"$(cd "$root/userfs" && pwd)/probe" "$mark" "$root" "$mark" > "$root/rohost.conf"
from_root 0 '^write=ok$' -f "$root/rohost.conf"
from_root 0 '^write=Read-only file system$' -f "$root/rohost.conf"
cases=$((cases + 1))
[ ! -e "/dev/shm/$mark" ] && [ ! -e "$root/$mark" ] ||
	fail "a read-only machine on the host's / wrote what is mounted beneath it" "$(ls -l /dev/shm/"$mark" "$root/$mark" 2>&1)"
rm -f "/dev/shm/$mark" "$root/$mark"
# hull runs: each run's record, with its labels, how it ended and why,
# from a core after the one that had it; the command line's labels are
# over the file's.
runs_dir=$(mktemp -d "$root/runs.XXXXXX")
user_conf runa '(hostname "runa") (command "/probe" "exit" "3") (labels (tree "hydra") (kept "yes"))'
user_conf runb '(hostname "runb") (command "/probe" "say" "up" "ticks" "400")'
expect 3 '' env XDG_RUNTIME_DIR="$runs_dir" HULL_CORE_IDLE=1 "$hull" run -f "$root/runa.conf" --label 'what=make "check"' --label tree=situ
(XDG_RUNTIME_DIR="$runs_dir" HULL_CORE_IDLE=1 exec "$hull" run -f "$root/runb.conf" --label session=hull > "$root/runb.out" 2>&1) &
asker=$!
tries=0
until XDG_RUNTIME_DIR="$runs_dir" "$hull" runs 2> /dev/null | grep -Eq '^runb +running +[0-9]+s .* session=hull$' || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
cases=$((cases + 1))
[ "$tries" -lt 40 ] || fail "hull runs does not show what runs, by its label" "$(XDG_RUNTIME_DIR="$runs_dir" "$hull" runs 2>&1)"
kill -KILL "$asker"
wait "$asker" 2> /dev/null
tries=0
while [ -S "$runs_dir/hull/core.sock" ] && [ "$tries" -lt 60 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
expect 0 '^runa +3 .* tree=situ' env XDG_RUNTIME_DIR="$runs_dir" HULL_CORE_IDLE=1 "$hull" runs
expect 0 '^runb +143 asker gone +[0-9]+s .* session=hull$' env XDG_RUNTIME_DIR="$runs_dir" HULL_CORE_IDLE=1 "$hull" runs
cases=$((cases + 1))
out=$(XDG_RUNTIME_DIR="$runs_dir" HULL_CORE_IDLE=1 "$hull" runs --json --label tree=situ 2>&1 | python3 -c '
import json, sys
r = json.load(sys.stdin)
print(len(r), r[0]["id"], r[0]["status"], r[0]["why"], r[0]["command"], sorted(r[0]["labels"].items()))' 2>&1)
[ "$out" = "1 runa 3 ended ['/probe', 'exit', '3'] [('kept', 'yes'), ('tree', 'situ'), ('what', 'make \"check\"')]" ] ||
	fail "hull runs --json is not the one run of its label, whole" "$out"
tries=0
while [ -S "$runs_dir/hull/core.sock" ] && [ "$tries" -lt 60 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
# A file cut short, as by a core killed while it wrote: what is whole is kept.
cases=$((cases + 1))
truncate -s -20 "$runs_dir/hull/runs"
out=$(XDG_RUNTIME_DIR="$runs_dir" HULL_CORE_IDLE=1 "$hull" runs 2>&1)
printf '%s\n' "$out" | grep -q '^runa ' && ! printf '%s\n' "$out" | grep -q '^runb ' ||
	fail "a torn record took the whole ones with it, or was read" "$out"
expect 2 'label is KEY=VALUE' "$hull" run -f "$root/runa.conf" --label bad
# What a run uses, and one waiting in a pool's line.
mkdir -p "$runs_dir/config/hull"
echo '(pools (one (capacity 1)))' > "$runs_dir/config/hull/pools.conf"
# A core keeps the environment of who started it, so the last one first.
tries=0
while [ -S "$runs_dir/hull/core.sock" ] && [ "$tries" -lt 60 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
pair=
for n in first second; do
	user_conf "run$n" "(hostname \"run$n\") (pool \"one\") (command \"/probe\" \"say\" \"up\" \"ticks\" \"400\")"
	(XDG_RUNTIME_DIR="$runs_dir" XDG_CONFIG_HOME="$runs_dir/config" HULL_CORE_IDLE=1 exec "$hull" run -f "$root/run$n.conf" > /dev/null 2>&1) &
	pair="$pair $!"
	sleep 1
done
tries=0
until out=$(XDG_RUNTIME_DIR="$runs_dir" "$hull" runs 2>&1) &&
	printf '%s\n' "$out" | grep -Eq '^runfirst +running +[0-9]+s .*[0-9]+M ' || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
cases=$((cases + 1))
[ "$tries" -lt 40 ] && printf '%s\n' "$out" | grep -Eq '^runsecond +waiting for one ' ||
	fail "hull runs does not say what a run uses, or what waits" "$out"
expect 0 '^1 running, 1 waiting, [0-9]+ failed in the last hour$' env XDG_RUNTIME_DIR="$runs_dir" "$hull" runs --summary
# shellcheck disable=SC2086
kill -KILL $pair
# shellcheck disable=SC2086
wait $pair 2> /dev/null
# (user ...) on the host's own / read-only: a uid of the user's range, its
# map the range's, root the user; with a volume it may write, the user
# under another number, as any tree of theirs has it. The map's first line
# tells which. Where the host gives the user no range there is none to be.
if grep -q "^$(id -un):" /etc/subuid 2> /dev/null && command -v newuidmap > /dev/null; then
	for mode in ro rw; do
		printf '(machine (source "dir:/") (mutable direct) (hostname "stranger") (network none) (security (readonly_root true)) (user "2000:2000") (scratch (size "8M") (paths "/home" "/tmp")) (volumes (volume (host "%s") (guest "/home/kit") (mode %s))) (command "/home/kit/probe" "uid" "read" "/proc/self/uid_map" "write" "/tmp/x"))\n' \
			"$(cd "$root/userfs" && pwd)" "$mode" > "$root/stranger$mode.conf"
		from_root 0 '^uid=2000$' -f "$root/stranger$mode.conf"
		from_root 0 '^write=ok$' -f "$root/stranger$mode.conf"
	done
	from_root 0 "^read= *0 +$(id -u) +1\$" -f "$root/strangerro.conf"
	from_root 0 "^read= *2000 +$(id -u) +1\$" -f "$root/strangerrw.conf"
fi
# What its scratch holds is in its run's record: the size given, and 5 MiB
# written being 5 of it, once the core has looked, which it does a second
# in and when asked.
printf '(machine (source "dir:/") (hostname "disked") (network none) (security (readonly_root true)) (scratch (size "16M") (paths "/tmp")) (command "/bin/sh" "-c" "head -c 5242880 /dev/zero > /tmp/x; echo written; sleep 4"))\n' > "$root/disked.conf"
from_root 0 '^written$' -f "$root/disked.conf"
expect 0 '^disked +0 .* 5/16M +' "$hull" runs
expect 0 '"id":"disked".*"disk":5[0-9]+,"disk_of":16777216,' "$hull" runs --json
# (needs ...): what the host must have for a run on its own /, 69 with what
# it lacks, by kind; with any other root, whose tools are its own, refused.
needs() { printf '(machine (source "%s") (hostname "needs") (network none) (security (readonly_root true)) (needs %s) (command "/bin/echo" "ran"))\n' "$1" "$2" > "$root/needs.conf"; }
needs dir:/ '(commands "sh" "/etc/passwd")'
from_root 0 '^ran$' -f "$root/needs.conf"
needs dir:/ '(commands "sh" "no-such-command" "/no/file")'
from_root 69 '^hull: [^ ]+ lacks what the run needs: commands no-such-command /no/file$' -f "$root/needs.conf"
if [ -e /var/lib/dpkg/status ]; then
	needs dir:/ '(commands "no-such-command") (packages "dpkg" "no-such-package")'
	from_root 69 'lacks what the run needs: commands no-such-command; packages no-such-package$' -f "$root/needs.conf"
fi
needs dir:/ '(packages "a;b")'
from_root 125 'machine.needs.packages: must be a Debian package.s name' -f "$root/needs.conf"
needs "dir:$(cd "$root/rootfs" && pwd)" '(commands "sh")'
from_root 125 'is of the host.s tools' -f "$root/needs.conf"
# (scratch ...): empty places of one size together, over the host's own
# tree, a volume's path made in one; the third 3 MB does not fit in 8.
printf '(machine (source "dir:/") (mutable direct) (hostname "scr") (network none) (security (readonly_root true)) (scratch (size "8M") (paths "/home" "/tmp" "/run")) (volumes (volume (host "%s") (guest "/home/kit") (mode ro))) (command "/bin/sh" "-c" "ls /home /run; ls /home/kit/probe; for d in /home /tmp /run; do head -c 3000000 /dev/zero > $d/f 2> /dev/null && echo fits $d; done; df -m /tmp | tail -1"))\n' \
	"$(cd "$root/userfs" && pwd)" > "$root/scr.conf"
from_root 0 '^/home/kit/probe$' -f "$root/scr.conf"
from_root 0 '^fits /tmp$' -f "$root/scr.conf"
from_root 0 '^tmpfs +8 ' -f "$root/scr.conf"
cases=$((cases + 1))
! "$hull" run -f "$root/scr.conf" 2>&1 | grep -q '^fits /run$' || fail "each scratch place had the size by itself" ''
# (time_limit ...): the core stops it, whatever it is doing, says so, and
# its status is 124; one that ends first is as it was.
user_conf timed '(command "/probe" "say" "up" "trap" "ticks" "400") (time_limit "2s") (stop_grace "1s")'
from_root 124 'hull: its time limit is up' -f "$root/timed.conf"
user_conf untimed '(command "/probe" "exit" "6") (time_limit "1h")'
from_root 6 '' -f "$root/untimed.conf"
user_conf tmpfsmade '(command "/probe" "write" "/made/deep/x") (tmpfs "/made/deep")'
from_root 0 '^write=ok$' -f "$root/tmpfsmade.conf"
cases=$((cases + 1))
[ ! -e "$root/userfs/made" ] || fail 'a path made above an overlay reached the tree' ''
user_conf tmpfsgone '(mutable direct) (command "/probe" "say" "no") (tmpfs "/notthere")'
sed -i 's/ (mutable overlay)//' "$root/tmpfsgone.conf"
from_root 125 'notthere' -f "$root/tmpfsgone.conf"
printf '(machine (source "dir:./rootfs") (backend dos) (command "HELLO") (user "app"))\n' > "$root/userdos.conf"
expect 1 'user: rejected' "$hull" plan -f "$root/userdos.conf"
sleep 2
rm -rf "${root:?}/onerun"
expect 1 'no such machine' "$hull" stats nobody
expect 2 'usage' "$hull" stats

# A frontend of another build said in its hello (section 4.10): a core
# holding no machine and no other frontend answers `(replaced true)` and
# goes, so that the next command starts that build's; one with another
# frontend connected, or holding a machine kept past its own frontend,
# stays and says nothing of going. Said by a hello of the test's own, as
# another build's frontend would say it, to a core in a runtime directory
# of its own, its pid read from the socket's peer; `hold` keeps a second
# connection open while it asks.
mkdir -p "$root/replrun"
chmod 700 "$root/replrun"
cat > "$root/hello.py" <<'PY'
import os, socket, struct, sys
# By the directory's descriptor, as hull dials it: a socket's path holds
# 108 bytes, which a deep runtime directory passes.
at = os.open(sys.argv[1] + "/hull", os.O_RDONLY | os.O_DIRECTORY)
def dial():
    s = socket.socket(socket.AF_UNIX)
    s.connect("/proc/self/fd/%d/core.sock" % at)
    return s
held = dial() if sys.argv[2:] == ["hold"] else None
s = dial()
pid = struct.unpack("3i", s.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))[0]
body = b"(5:hello(2:ch1:0)(6:commit11:other-build)(3:exe5:1:2:3)(5:proto1:1))"
s.sendall(struct.pack("!I", len(body)) + body)
head = s.recv(4, socket.MSG_WAITALL)
print(pid, s.recv(struct.unpack("!I", head)[0], socket.MSG_WAITALL).decode())
PY
replcore() { # a core of its own in replrun, and its socket there
	(XDG_RUNTIME_DIR="$root/replrun" HULL_CORE_IDLE=20 timeout -k 2 30 "$hull" core \
		> /dev/null 2>&1 &)
	tries=0
	until [ -S "$root/replrun/hull/core.sock" ] || [ "$tries" -ge 40 ]; do
		tries=$((tries + 1))
		sleep 0.1
	done
}
replhello() { # [hold]: said and core_pid, and a moment for a core going to go
	said=$(timeout 10 python3 -I "$root/hello.py" "$root/replrun" "$@" 2>&1)
	core_pid=${said%% *}
	case $core_pid in ''|*[!0-9]*) core_pid=0 ;; esac
	tries=0
	while [ -d "/proc/$core_pid" ] && [ "$tries" -lt 20 ]; do
		tries=$((tries + 1))
		sleep 0.1
	done
}
replcore
replhello hold
cases=$((cases + 1))
case $said in
*'(5:proto1:1))') [ -d "/proc/$core_pid" ] ||
	fail "a core with another frontend connected went" "$said" ;;
*) fail "a core with another frontend connected gave way, or did not answer" "$said" ;;
esac
replhello
cases=$((cases + 1))
case $said in
*'(8:replaced4:true))') [ ! -d "/proc/$core_pid" ] ||
	fail "an idle core said it was replaced and stayed" "$said" ;;
*) fail "an idle core did not give way to a frontend of another build" "$said" ;;
esac
# A machine kept past its run: the run's frontend ended at 2 s, the
# machine sleeping on to 8 s, held by its core alone.
conf replhold '(mutable overlay) (network none) (on_disconnect keep) (command "/probe" "sleep" "8")'
(cd / && XDG_RUNTIME_DIR="$root/replrun" HULL_CORE_IDLE=20 timeout -k 1 2 "$hull_abs" run \
	-f "$root/replhold.conf" > /dev/null 2>&1 &)
sleep 3
replhello
cases=$((cases + 1))
case $said in
*'(5:proto1:1))') [ -d "/proc/$core_pid" ] || fail "a core holding a machine went" "$said" ;;
*) fail "a core holding a machine gave way, or did not answer" "$said" ;;
esac
# The machine ends at its 8 s; its core is ended then rather than left
# to idle out in a directory about to go.
sleep 6
if { tr '\0' ' ' < "/proc/$core_pid/cmdline"; } 2>/dev/null | grep -q ' core $'; then
	kill "$core_pid"
	tries=0
	while [ -d "/proc/$core_pid" ] && [ "$tries" -lt 50 ]; do
		tries=$((tries + 1))
		sleep 0.1
	done
fi
rm -rf "${root:?}/replrun"

# A tree's owner the machine cannot map: a directory of a group of the
# user's that is not its primary one and that no line of /etc/subgid
# grants -- this workspace's trees are the group users, setgid, which
# found it -- is named on stderr with the line that maps it, since a
# write there under (mutable overlay) fails with EOVERFLOW and nothing
# else says why; with the user's own group, nothing is said and the write
# lands.
other_group=
for g in $(id -G); do
	[ "$g" = "$(id -g)" ] && continue
	awk -F: -v u="$(id -un)" -v n="$(id -u)" -v g="$g" \
		'($1 == u || $1 == n) && g >= $2 && g < $2 + $3 { found = 1 } END { exit !found }' \
		/etc/subgid 2>/dev/null && continue
	other_group=$g
	break
done
rm -rf "$root/ownroot"
mkdir -p "$root/ownroot/proc" "$root/ownroot/dev" "$root/ownroot/sys" "$root/ownroot/srv"
cp "$root/rootfs/probe" "$root/ownroot/probe"
chgrp -R "$(id -g)" "$root/ownroot"
chmod -R g-s "$root/ownroot"
printf '%s\n' '(machine (source "dir:./ownroot") (mutable overlay) (command "/probe" "write" "/srv/x"))' \
	> "$root/ownroot.conf"
from_root 0 '^write=ok$' -f "$root/ownroot.conf"
cases=$((cases + 1))
printf '%s\n' "$out" | grep -q 'owns .* in the tree' &&
	fail "a tree of the user's own group drew a notice of its owners" "$out"
if [ -n "$other_group" ]; then
	chgrp "$other_group" "$root/ownroot/srv"
	from_root 0 "^hull: group $other_group owns /srv in the tree and is not mapped into the machine: .* the line \`$(id -un):$other_group:1\` in /etc/subgid maps it" \
		-f "$root/ownroot.conf"
	cases=$((cases + 1))
	printf '%s\n' "$out" | grep -q '^write=Value too large for defined data type$' ||
		fail "a write into a directory of an unmapped group did not fail as said" "$out"
else
	printf 'cli: the user has no group but its own, or subgid grants them all; the owner notice is not tried\n'
fi
rm -rf "$root/ownroot"

# One core: a second gives way to the first, says nothing, and leaves the
# first answering on its socket.
expect 0 '' "$hull" core
expect 0 '^kept +127\.107\.[0-9.]+ +chroot +ns +exited$' "$hull" ps

# A machine not kept dies with its core: nothing could manage it after.
# The probe is found by its arguments, which only this one has.
conf lone '(command "/probe" "say" "lone" "wait")' '(hostname "lone")'
(cd / && exec timeout -k 2 30 "$hull_abs" run -f "$root/lone.conf" > /dev/null 2>&1) &
keeper=$!
tries=0
until "$hull" ps 2>/dev/null | grep -q '^lone .*running$' || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
cases=$((cases + 1))
core=$(head -1 "$XDG_RUNTIME_DIR/hull/core.lock" 2>/dev/null)
if ! "$hull" ps 2>/dev/null | grep -q '^lone .*running$' || [ -z "$core" ]; then
	fail "the machine never ran, so its core's death could not be tried" \
		"$("$hull" ps 2>&1)"
else
	# Looked for before the client is reaped: without the parent-death
	# signal the probe was measured alive a second after the core, and
	# gone only once the client was reaped, for a reason not found
	# (project.md section 4.10).
	kill -KILL "$core"
	sleep 0.5
	left=$(ps -eo pid=,args= | awk '$2 == "/probe" && $4 == "lone"')
	[ -z "$left" ] || fail "a machine not kept outlived its core" "$left"
	wait "$keeper" 2>/dev/null
fi
kill "$core_holder" 2>/dev/null
wait "$core_holder" 2>/dev/null

# A kept one outlives a core killed outright, and the core `hull ps`
# starts takes it back: what the workload wrote while no core held it,
# an exec, and its exit; then its file and directory gone. It writes
# `during` two seconds in, while no core holds it, as the test waits
# three after the kill, and ends eight seconds after that: four failed
# once on a loaded host, the core that took it back started after it
# had already ended, so it was taken back exited.
conf adopt '(command "/probe" "say" "before" "sleep" "2" "say" "during" "sleep" "8" "say" "after" "exit" "6")' \
	'(hostname "cadopt") (on_disconnect keep)'
(cd / && exec timeout -k 2 30 "$hull_abs" run -f "$root/adopt.conf" > /dev/null 2>&1) &
keeper=$!
tries=0
until "$hull" ps 2>/dev/null | grep -q '^cadopt .*running$' || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
kept_file=$XDG_RUNTIME_DIR/hull/machines/cadopt
cases=$((cases + 1))
[ -f "$kept_file" ] || fail "a kept machine has no file for the next core" "$(ls "$XDG_RUNTIME_DIR/hull")"
kill -KILL "$(head -1 "$XDG_RUNTIME_DIR/hull/core.lock")" 2> /dev/null
wait "$keeper" 2>/dev/null
sleep 3
cases=$((cases + 1))
left=$(ps -eo pid=,args= | awk '$2 == "/probe" && $4 == "before"')
[ -n "$left" ] || fail "a kept machine died with its core" ""
cases=$((cases + 1))
out=$(timeout 10 "$hull" ps 2>&1)
printf '%s\n' "$out" | grep -q '^cadopt .*running$' &&
	grep -q '^hull core: machine cadopt is taken back$' "$XDG_RUNTIME_DIR/hull/core.log" ||
	fail "the next core did not take the kept machine back" "$out
$(cat "$XDG_RUNTIME_DIR/hull/core.log")"
expect 0 '^in it$' "$hull" exec cadopt /probe say "in it"
# Another kept machine started meanwhile sweeps dead cores' directories,
# and the one the taken-back machine uses, named for the core that went,
# is not one of them.
conf kbrief '(command "/probe" "say" "brief")' '(hostname "kbrief") (on_disconnect keep)'
from_root 0 '^brief$' -f "$root/kbrief.conf"
cases=$((cases + 1))
adopted_dir=$(grep -a '^dir ' "$kept_file" | cut -d' ' -f2-)
[ -S "$adopted_dir/init.sock" ] ||
	fail "a taken-back machine's directory was swept" "$adopted_dir: $(ls "$adopted_dir" 2>&1)"
cases=$((cases + 1))
logs=$(timeout 20 "$hull" logs -f cadopt 2>&1)
printf '%s\n' "$logs" | grep -q '^during$' && printf '%s\n' "$logs" | grep -q '^after$' ||
	fail "what a kept machine wrote while no core held it was lost" "$logs"
expect 6 '' "$hull" attach cadopt
cases=$((cases + 1))
sleep 1
dirs=$(ls -d "$XDG_RUNTIME_DIR"/hull/chroot-* 2>/dev/null)
[ ! -e "$kept_file" ] && [ -z "$dirs" ] ||
	fail "a taken-back machine's file or directory is left" "$(ls "$XDG_RUNTIME_DIR/hull/machines") $dirs"
# A kept machine whose workload ends while no core holds it waits for the
# next, and its exit, 7, is that core's to tell.
conf cended '(command "/probe" "say" "up" "sleep" "2" "exit" "7")' \
	'(hostname "cended") (on_disconnect keep)'
(cd / && exec timeout -k 2 30 "$hull_abs" run -f "$root/cended.conf" > /dev/null 2>&1) &
keeper=$!
tries=0
until "$hull" ps 2>/dev/null | grep -q '^cended .*running$' || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
kill -KILL "$(head -1 "$XDG_RUNTIME_DIR/hull/core.lock")" 2> /dev/null
wait "$keeper" 2>/dev/null
sleep 3
expect 7 '' "$hull" attach cended
cases=$((cases + 1))
sleep 1
[ ! -e "$XDG_RUNTIME_DIR/hull/machines/cended" ] && [ -z "$(ls -d "$XDG_RUNTIME_DIR"/hull/chroot-* 2>/dev/null)" ] ||
	fail "a kept machine that ended with no core was left" "$(ls "$XDG_RUNTIME_DIR/hull")"
# A kept machine handed to its image's init, (init PATH), taken back by
# the next core -- its init's socket's peer is still PID 1, which listened
# on it before the hand-over -- and its stop reaching the workload by
# hull's init as before the core went, not PID 1, which ignores a TERM.
# The workload says the signal it caught, which a loaded host cannot
# blur as it does a stop's time: 15, or 0 after 20 s with none.
printf '(machine (source "dir:./initroot") (backend chroot) (init "/sbin/init") %s)\n' \
	'(hostname "ikept") (on_disconnect keep) (command "/probe" "say" "up" "trap")' \
	> "$root/ikept.conf"
(cd / && exec timeout -k 2 40 "$hull_abs" run -f "$root/ikept.conf" > /dev/null 2>&1) &
keeper=$!
tries=0
until "$hull" ps 2>/dev/null | grep -q '^ikept .*running$' || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
kill -KILL "$(head -1 "$XDG_RUNTIME_DIR/hull/core.lock")" 2> /dev/null
wait "$keeper" 2>/dev/null
sleep 1
cases=$((cases + 1))
out=$(timeout 10 "$hull" ps 2>&1)
printf '%s\n' "$out" | grep -q '^ikept .*running$' ||
	fail "a kept machine handed to its init was not taken back" "$out
$(tail -5 "$XDG_RUNTIME_DIR/hull/core.log")"
expect 0 '^target=/sbin/init$' "$hull" exec ikept /probe target /proc/1/exe
timeout 30 "$hull" stop --timeout 8 ikept > /dev/null 2>&1
cases=$((cases + 1))
out=$(timeout 20 "$hull" logs ikept 2>&1)
printf '%s\n' "$out" | grep -qx 'signal=15' ||
	fail "a stop of a taken-back machine handed to its init missed the workload" "$out"
# A kept file whose pid is not its machine's init, as once the pid has
# gone to another process, is forgotten, and that process let be: a
# sleep of the test's own, read by a core that starts once the last has
# left, 10 s at most.
tries=0
while [ -S "$XDG_RUNTIME_DIR/hull/core.sock" ] && [ "$tries" -lt 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
sleep 30 &
stranger=$!
state=$(printf 'pid %s\ndir %s/hull/chroot-1-1\nplan\n%s' "$stranger" "$XDG_RUNTIME_DIR" \
	'(4:plan(5:class2:ns)(6:engine6:chroot)(7:machine(7:command6:/probe)(6:source12:dir:./rootfs)(7:workdir1:/)))')
printf '(4:kept(7:machine6:cfaked)(6:engine6:chroot)(5:class2:ns)(5:state%d:%s))' \
	"${#state}" "$state" > "$XDG_RUNTIME_DIR/hull/machines/cfaked"
cases=$((cases + 1))
out=$(timeout 10 "$hull" ps 2>&1)
! printf '%s\n' "$out" | grep -q '^cfaked ' &&
	grep -q '^hull core: machine cfaked is forgotten: its init is gone$' "$XDG_RUNTIME_DIR/hull/core.log" &&
	kill -0 "$stranger" 2> /dev/null ||
	fail "a kept file naming another process was believed, or it was harmed" "$out
$(cat "$XDG_RUNTIME_DIR/hull/core.log")"
kill "$stranger" 2> /dev/null
wait "$stranger" 2> /dev/null

# A core keeps its place: its socket removed while it runs a machine, it
# binds it again within a second or two, so frontends still reach the
# machine rather than starting a core of their own; its lock file
# replaced, which would let a second core start beside it, it says so in
# core.log. Seen once as a machine running in one core while ps and pause
# reached another, from a cause not found (project.md section 4.10).
conf placed '(command "/probe" "wait")' '(hostname "placed") (network none)'
(cd / && exec timeout -k 2 30 "$hull_abs" run -f "$root/placed.conf" > /dev/null 2>&1) &
placer=$!
tries=0
until "$hull" ps 2>/dev/null | grep -q '^placed .*running$' || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
rm -f "$XDG_RUNTIME_DIR/hull/core.sock"
tries=0
until "$hull" ps 2>/dev/null | grep -q '^placed .*running$' || [ "$tries" -ge 20 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
cases=$((cases + 1))
"$hull" ps 2>/dev/null | grep -q '^placed .*running$' &&
	grep -q '^hull core [0-9]*: core\.sock was removed while this core ran; bound again$' \
		"$XDG_RUNTIME_DIR/hull/core.log" ||
	fail "a core whose socket was removed was not reached again" \
		"$("$hull" ps 2>&1); $(tail -5 "$XDG_RUNTIME_DIR/hull/core.log")"
rm -f "$XDG_RUNTIME_DIR/hull/core.lock"
: > "$XDG_RUNTIME_DIR/hull/core.lock"
tries=0
until grep -q '^hull core [0-9]*: core\.lock is no longer the file this core locked' \
	"$XDG_RUNTIME_DIR/hull/core.log" || [ "$tries" -ge 20 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
cases=$((cases + 1))
grep -q '^hull core [0-9]*: core\.lock is no longer the file this core locked' \
	"$XDG_RUNTIME_DIR/hull/core.log" ||
	fail "a core whose lock file was replaced did not say so" \
		"$(tail -5 "$XDG_RUNTIME_DIR/hull/core.log")"
"$hull" stop --timeout 2 placed > /dev/null 2>&1
wait "$placer" 2>/dev/null
# Its core, idle, goes, so the next starts on the new lock file and
# writes its pid there, which the cases after read.
tries=0
while [ -S "$XDG_RUNTIME_DIR/hull/core.sock" ] && [ "$tries" -lt 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done

# A core told to go stops its machines first, and their frontends hear
# how each ended: the probe's 143 for the TERM, not "the core went away".
cases=$((cases + 1))
(cd / && exec timeout -k 2 20 "$hull_abs" run -f "$root/keep.conf" > "$root/told.out" 2>&1) &
keeper=$!
tries=0
until "$hull" ps 2>/dev/null | grep -q '^kept .*running$' || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
core=$(head -1 "$XDG_RUNTIME_DIR/hull/core.lock" 2>/dev/null)
[ -n "$core" ] && kill -TERM "$core"
wait "$keeper"
got=$?
[ "$got" = 143 ] || fail "a frontend whose core was told to go exited $got, wanted 143" \
	"core $core; $(cat "$root/told.out"); core.log: $(cat "$XDG_RUNTIME_DIR/hull/core.log")"

# A frontend that comes while a core is going reaches a new core: the
# going core has stopped listening, and the new one waits for its lock.
# The going core takes two seconds over its machine, which catches the
# TERM it is stopped with and sleeps.
# A second TERM meanwhile does not have it leave its machine's frontend
# with "the core went away", 125, as it did until 2026-12-16.
conf slow '(command "/probe" "trap" "sleep" "2" "say" "slow")' '(hostname "slow")'
(cd / && exec timeout -k 2 20 "$hull_abs" run -f "$root/slow.conf" > "$root/slow.out" 2>&1) &
slow=$!
tries=0
until "$hull" ps 2>/dev/null | grep -q '^slow .*running$' || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
core=$(head -1 "$XDG_RUNTIME_DIR/hull/core.lock" 2>/dev/null)
[ -n "$core" ] && kill -TERM "$core"
sleep 0.3
[ -n "$core" ] && kill -TERM "$core"
from_root 0 '^pid=2$' -f "$root/pid.conf"
wait "$slow"
got=$?
cases=$((cases + 1))
[ "$got" = 0 ] && grep -q '^slow$' "$root/slow.out" ||
	fail "the going core's machine did not end as it chose" "$(cat "$root/slow.out")"

# What cannot be planned or started is 125, and says why.
conf noargs '(workdir "/srv")'
from_root 125 'needs \(command \.\.\.\)' -f "$root/noargs.conf"
conf nope '(command "/nope")'
from_root 125 '/nope: No such file or directory' -f "$root/nope.conf"
# A bare command is searched for in the machine's PATH, as docker does:
# past a directory not there and a file of its name that will not run, to
# the one that will; a file that will not run, alone, is EACCES, and a name
# found nowhere, docker's default PATH searched, ENOENT. exec searches so.
printf 'not a program\n' > "$root/rootfs/srv/searchme"
chmod 644 "$root/rootfs/srv/searchme"
cp "$root/rootfs/probe" "$root/rootfs/bin/searchme"
conf searched '(command "searchme" "say" "found") (env (PATH "/nowhere:/srv:/bin"))'
from_root 0 '^found$' -f "$root/searched.conf"
conf denied '(command "searchme") (env (PATH "/srv"))'
from_root 125 'searchme: Permission denied' -f "$root/denied.conf"
conf unfound '(command "nowhere-at-all")'
from_root 125 'nowhere-at-all: No such file or directory' -f "$root/unfound.conf"

# (network host) is the host's, asked for: a listener on the host's
# loopback is reached. (network none) is a namespace of the machine's own,
# lo up and nothing else, so the same dial is refused, and an exec in it
# joins it. A vm cannot share the host's network.
rm -f "$root/listen.out"
(timeout -k 2 60 python3 -c '
import socket
s = socket.socket()
s.bind(("127.0.0.1", 0))
s.listen(4)
s.settimeout(50)
print(s.getsockname()[1], flush=True)
while True:
	c, _ = s.accept()
	c.sendall(b"the host loopback\n")
	c.close()
' > "$root/listen.out" 2>&1) &
host_listener=$!
tries=0
until [ -s "$root/listen.out" ] || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.1
done
listen_port=$(head -1 "$root/listen.out")
conf nethost "(command \"/probe\" \"dial\" \"127.0.0.1\" \"$listen_port\") (network host)"
from_root 0 "^dial 127\\.0\\.0\\.1:$listen_port=the host loopback\$" -f "$root/nethost.conf"
# What a program finds, as in a container of docker's: HOME, its own
# name's address, a file of the host's as a volume where the tree has none,
# /sys, a low port for any user, and 022 whatever the caller's umask is.
printf 'given\n' > "$root/one.txt"
conf finds "(mutable overlay) (hostname \"finds\") (volumes (volume (host \"$root/one.txt\") (guest \"/opt/new/one.txt\") (mode ro)))" \
	'(command "/probe" "env" "HOME" "hosts" "finds" "read" "/opt/new/one.txt" "read" "/proc/sys/net/ipv4/ip_unprivileged_port_start" "write" "/made" "owner" "/made" "kind" "/sys/class/net/lo")'
mkdir "$root/rootfs/sys"
finds=$(umask 077; cd / && timeout 60 "$whole_hull" run -f "$root/finds.conf" 2>&1)
for line in '^HOME=/' '^hosts=finds 10\.0\.2\.15$' '^read=given$' '^read=0$' '^owner=0:0 0644$' '^kind=lnk'; do
	cases=$((cases + 1))
	printf '%s\n' "$finds" | grep -Eq "$line" || fail "a machine's program does not find $line" "$finds"
done
rm -f "$root/one.txt"
rmdir "$root/rootfs/sys"
# And it asks whom the host asks, its tree having no resolv.conf.
conf hostresolv '(mutable overlay) (network host) (command "/probe" "read" "/etc/resolv.conf")'
from_root 0 "^read=$(grep -m1 . /etc/resolv.conf)" -f "$root/hostresolv.conf"
conf netnone "(command \"/probe\" \"dial\" \"127.0.0.1\" \"$listen_port\") (network none)"
from_root 0 "^dial 127\\.0\\.0\\.1:$listen_port=Connection refused\$" -f "$root/netnone.conf"
# No (network ...) is a network of the machine's own, pasta's NAT out, as a
# vm's is passt's (section 8): its own lo, so a dial to its loopback is
# refused; the host's loopback reached neither directly nor through the
# gateway, --no-map-gw; the host's own address reached; and the host's
# resolver at 10.0.2.3, which its resolv.conf names. A second listener, on
# the host's own address, takes one connection and says who came.
hostaddr=$(ip -4 route get 1.1.1.1 2>/dev/null | sed -n 's/.* src \([0-9.]*\).*/\1/p')
[ -n "$hostaddr" ] || hostaddr=$(hostname -I 2>/dev/null | tr ' ' '\n' | grep -m1 -E '^[0-9.]+$')
rm -f "$root/natlisten.out"
(timeout -k 2 40 python3 -c '
import socket, sys
s = socket.socket()
s.bind((sys.argv[1], 0))
s.listen(1)
s.settimeout(30)
print(s.getsockname()[1], flush=True)
c, _ = s.accept()
c.sendall(b"hello from the host\n")
c.close()
' "${hostaddr:-127.0.0.1}" > "$root/natlisten.out" 2>&1) &
nat_listener=$!
tries=0
until [ -s "$root/natlisten.out" ] || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.1
done
outside_port=$(head -1 "$root/natlisten.out")
conf netnat "(mutable overlay) (command \"/probe\" \"read\" \"/etc/resolv.conf\" \"dial\" \"127.0.0.1\" \"$listen_port\" \"dial\" \"10.0.2.2\" \"$listen_port\" \"dial\" \"${hostaddr:-127.0.0.1}\" \"$outside_port\" \"resolve\" \"10.0.2.3\" \"hull-test.invalid\" \"addr\" \"eth0\")"
from_root 0 "^dial 127\\.0\\.0\\.1:$listen_port=Connection refused\$" -f "$root/netnat.conf"
nat_out=$out
cases=$((cases + 1))
printf '%s\n' "$nat_out" | grep -q '^read=nameserver 10\.0\.2\.3$' &&
	printf '%s\n' "$nat_out" | grep -q '^resolve=rcode [0-9]* answers [0-9]*$' &&
	printf '%s\n' "$nat_out" | grep -q '^addr=eth0 10\.0\.2\.15/24 up$' &&
	! printf '%s\n' "$nat_out" | grep -q '=the host loopback$' ||
	fail "a chroot machine of no network key was not given pasta's NAT, or reached the host's loopback" "$nat_out"
if [ -n "$hostaddr" ]; then
	cases=$((cases + 1))
	printf '%s\n' "$nat_out" | grep -q "^dial ${hostaddr}:${outside_port}=hello from the host\$" ||
		fail "a chroot machine under NAT did not reach the host's own address" "$nat_out"
else
	printf 'cli: the host has no address but loopback; the dial out under NAT is not tried\n'
fi
kill "$nat_listener" 2>/dev/null
wait "$nat_listener" 2>/dev/null
# (gateway true): a segment's .1 the way out of a machine whose only
# network is the segment, a passt of its own behind it (Appendix D): the
# host's own address reached from a machine of (network none), and its
# route out through .1, and .1 asking on for it a name outside, which it
# refuses a machine with no way out (rcode 5); one on a segment that is no
# gateway reaches nothing beyond it, having no route.
if [ -n "$hostaddr" ]; then
	rm -f "$root/gwlisten.out"
	(timeout -k 2 40 python3 -c '
import socket, sys
s = socket.socket()
s.bind((sys.argv[1], 0))
s.listen(2)
s.settimeout(30)
print(s.getsockname()[1], flush=True)
while True:
	c, a = s.accept()
	c.sendall(b"out through .1\n")
	c.close()
' "$hostaddr" > "$root/gwlisten.out" 2>&1) &
	gw_listener=$!
	tries=0
	until [ -s "$root/gwlisten.out" ] || [ "$tries" -ge 40 ]; do
		tries=$((tries + 1))
		sleep 0.1
	done
	gw_port=$(head -1 "$root/gwlisten.out")
	printf '(machines (gw-a %s) (gw-b %s))\n' \
		"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (network none) (segments (gw-$$ (subnet \"10.93.0.0/24\") (gateway true))) (command \"/probe\" \"dial\" \"$hostaddr\" \"$gw_port\" \"resolve\" \"10.93.0.1\" \"hull-test.invalid\")" \
		"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (network none) (segments (nogw-$$ (subnet \"10.92.0.0/24\"))) (command \"/probe\" \"dial\" \"$hostaddr\" \"$gw_port\")" \
		> "$root/gateway.conf"
	limit=60
	from_root 0 "^gw-a +\\| dial $hostaddr:$gw_port=out through \\.1\$" -f "$root/gateway.conf"
	cases=$((cases + 1))
	printf '%s\n' "$out" | grep -q '^gw-a *| resolve=rcode [0-4] ' ||
		fail "a machine whose way out is .1 was refused a name outside" "$out"
	cases=$((cases + 1))
	printf '%s\n' "$out" | grep -q "^gw-b *| dial $hostaddr:$gw_port=Network is unreachable\$" ||
		fail "a machine on a segment that is no gateway reached beyond it" "$out"
	kill "$gw_listener" 2>/dev/null
	wait "$gw_listener" 2>/dev/null
else
	printf 'cli: the host has no address but loopback; the way out through .1 is not tried\n'
fi
# (gateway true) at ::1, the same by IPv6, in a namespace whose host side
# has IPv6, as this host may not (test/gateway_net.sh): a machine of a
# segment of IPv6 alone reaching the host's IPv6 address, one of both
# families each, and one on a segment of IPv6 that is no gateway reaching
# nothing beyond it. hull there is its own core, in a directory of its own.
mkdir -p "$root/gw6run"
chmod 700 "$root/gw6run"
printf '(machines (g6-only %s) (g6-both %s) (g6-none %s))\n' \
	"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (network none) (segments (g6only-$$ (subnet6 \"fd42:95::/64\") (gateway true))) (command \"/probe\" \"dial\" \"2001:db8:7::10\" \"7777\")" \
	"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (network none) (segments (g6both-$$ (subnet \"10.94.0.0/24\") (subnet6 \"fd42:94::/64\") (gateway true))) (command \"/probe\" \"dial\" \"2001:db8:7::10\" \"7777\" \"dial\" \"192.0.2.10\" \"7778\")" \
	"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (network none) (segments (g6none-$$ (subnet6 \"fd42:93::/64\"))) (command \"/probe\" \"dial\" \"2001:db8:7::10\" \"7777\")" \
	> "$root/gateway6.conf"
limit=120
expect 0 '^g6-only +\| dial 2001:db8:7::10:7777=out through ::1$' \
	unshare -rn sh "$(dirname "$0")/gateway_net.sh" "$hull_abs" "$root/gateway6.conf" "$root/gw6run"
cases=$((cases + 1))
printf '%s\n' "$out" | grep -q '^g6-both *| dial 2001:db8:7::10:7777=out through ::1$' &&
	printf '%s\n' "$out" | grep -q '^g6-both *| dial 192\.0\.2\.10:7778=out through \.1$' ||
	fail "a machine on a segment of both families did not go out through ::1 and .1" "$out"
cases=$((cases + 1))
printf '%s\n' "$out" | grep -q '^g6-none *| dial 2001:db8:7::10:7777=Network is unreachable$' ||
	fail "a machine on a segment of IPv6 that is no gateway reached beyond it" "$out"
sleep 3
rm -rf "${root:?}/gw6run"
# (network nat) says the default outright: on chroot the same network of
# the machine's own, pasta's eth0 and its own loopback; and every engine
# takes it, as passt's on a vm and docker's bridge.
conf natsaid "(network nat) (command \"/probe\" \"addr\" \"eth0\" \"dial\" \"127.0.0.1\" \"$listen_port\")"
from_root 0 '^addr=eth0 10\.0\.2\.15/24 up$' -f "$root/natsaid.conf"
cases=$((cases + 1))
printf '%s\n' "$out" | grep -q "^dial 127\\.0\\.0\\.1:$listen_port=Connection refused\$" ||
	fail "(network nat) on chroot was not a network of the machine's own" "$out"
conf natplan '(network nat) (mutable overlay) (ports (port (host 8080) (guest 80))) (command "/probe")'
expect 0 'machine on docker \(ns\): ok' "$hull" plan -f "$root/natplan.conf" --backend docker
expect 0 'machine on qemu \(vm\): ok' "$hull" plan -f "$root/natplan.conf" --backend vm
# Its ports, forwarded by pasta from the machine's own 127.107 address into
# its network: a connection from the host answered by what serves inside;
# and ports refused with (network host), where a port is the host's own,
# and with (network none), which has no network to put one on.
nat_port=$(python3 -c 'import socket; s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])')
nat_at=$(python3 -c '
import sys
h = 2166136261
for b in sys.argv[1].encode():
	h = ((h ^ b) * 16777619) & 0xffffffff
h %= 256 * 254
print("127.107.%d.%d" % (h // 254, h % 254 + 1))' natports)
conf natports "(hostname \"natports\") (ports (port (host $nat_port) (guest 80))) (command \"/probe\" \"serve\" \"tcp\" \"80\")"
rm -f "$root/natports.out"
(cd / && exec timeout -k 2 40 "$hull_abs" run -f "$root/natports.conf" > "$root/natports.out" 2>&1) &
natrun=$!
cases=$((cases + 1))
answer=$(timeout 30 python3 -c '
import socket, sys, time
began = time.time()
deadline = began + 25
def met(what):
    print("%.1f s: %s" % (time.time() - began, what), file=sys.stderr)
while time.time() < deadline:
    try:
        s = socket.create_connection((sys.argv[1], int(sys.argv[2])), 2)
        s.sendall(b"hello\n")
        # Waited on until the deadline, not abandoned: pasta takes the
        # connection before the machine listens and hands it over once it
        # does, and the probe serves one connection -- a client that gave
        # up after 5 s left it answering the socket given up on, once at a
        # load of 13 (2026-11-14). A connection closed empty is retried.
        s.settimeout(max(1.0, deadline - time.time()))
        got = s.recv(200)
        if got:
            print(got.decode().strip())
            break
        met("closed with nothing said")
    except OSError as e:
        met(repr(e))
        time.sleep(0.2)
' "$nat_at" "$nat_port" 2> "$root/natports.met")
wait "$natrun"
[ "$answer" = "hello from the machine" ] && grep -q '^served=hello$' "$root/natports.out" ||
	fail "a chroot machine's port under NAT was not reached at its address" "$answer $(tail -n 5 "$root/natports.met") $(cat "$root/natports.out")"
# And its answer comes where pasta is slow to pass it on: by strace, pasta
# looks round each 1.2 s, and finds the machine gone in the same look as its
# last words. The core starts pasta, so one of this case's own, with its PATH.
if command -v strace > /dev/null && command -v pasta > /dev/null &&
   strace -o /dev/null -e trace=epoll_wait -e inject=epoll_wait:delay_enter=1 true 2> /dev/null; then
	mkdir -p "$root/slowrun" "$root/slowbin"
	chmod 700 "$root/slowrun"
	printf '#!/bin/sh\nexec strace -D -f -o /dev/null -e trace=epoll_wait,epoll_pwait -e inject=epoll_wait,epoll_pwait:delay_enter=1200000 %s "$@"\n' \
		"$(command -v pasta)" > "$root/slowbin/pasta"
	chmod 755 "$root/slowbin/pasta"
	(cd / && PATH=$root/slowbin:$PATH XDG_RUNTIME_DIR=$root/slowrun HULL_CORE_IDLE=1 \
		exec timeout -k 2 60 "$hull_abs" run -f "$root/natports.conf" > "$root/slowports.out" 2>&1) &
	natrun=$!
	cases=$((cases + 1))
	answer=$(timeout 40 python3 -c '
import socket, sys, time
deadline = time.time() + 30
while time.time() < deadline:
    try:
        s = socket.create_connection((sys.argv[1], int(sys.argv[2])), 2)
        s.sendall(b"hello\n")
        s.settimeout(max(1.0, deadline - time.time()))
        got = s.recv(200)
        print(got.decode().strip() if got else "closed with nothing said")
        break
    except ConnectionRefusedError:
        time.sleep(0.2)
    except OSError as e:
        print(repr(e))
        break
' "$nat_at" "$nat_port")
	wait "$natrun"
	[ "$answer" = "hello from the machine" ] ||
		fail "the last answer of a machine under NAT was lost with it" "$answer; $(cat "$root/slowports.out")"
else
	printf 'cli: a slow pasta not tried: no strace, or no pasta\n'
fi
# Its port free once the run has returned, as the run's end is the
# machine's: pasta ended with it, where left to see the namespace go it
# held the port a second longer, and a run of the same machine straight
# after, on any engine, found the address in use.
cases=$((cases + 1))
# SO_REUSEADDR, as pasta and docker bind: the connection just served
# leaves a TIME_WAIT on the port, which refuses a bind without it.
python3 -c '
import socket, sys
s = socket.socket()
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind((sys.argv[1], int(sys.argv[2])))' "$nat_at" "$nat_port" 2> "$root/natports.bind" ||
	fail "a chroot machine's port was still held after its run returned" "$(cat "$root/natports.bind")"
conf hostports '(network host) (command "/probe") (ports (port (host 8080) (guest 80)))'
from_root 125 'ports need a network of the machine.s own: \(network host\) is the host.s' -f "$root/hostports.conf"
conf noneports '(network none) (command "/probe") (ports (port (host 8080) (guest 80)))'
from_root 125 'ports need the machine.s network, which \(network none\) has not' -f "$root/noneports.conf"
# Where neither the spec nor the image names a PATH, the workload is
# given the one it was searched for on, sbins and all, as docker gives a
# container one: a shell's own is not exported, and gcc, which finds cc1
# from where it was found, could not without it. One the spec names is
# its own.
conf pathless '(command "/probe" "env" "PATH")'
from_root 0 '^PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin$' -f "$root/pathless.conf"
conf pathed '(env (PATH "/opt/only")) (command "/probe" "env" "PATH")'
from_root 0 '^PATH=/opt/only$' -f "$root/pathed.conf"
# Many uids where the user has a subordinate range and the helpers that
# map one: a chown inside an overlay machine to an id of the range works,
# as a postinst's to its package's own user must, and the file is that
# id's there. A directory used in place keeps one uid, an owner there
# being one on the user's disk; and without a range, so does an overlay.
me=$(id -un)
if grep -q "^$me:" /etc/subuid 2>/dev/null && grep -q "^$me:" /etc/subgid 2>/dev/null &&
	[ -u /usr/bin/newuidmap ] && [ -u /usr/bin/newgidmap ]; then
	owned_chown='^chown=ok$'
	owned_owner='^owner=101:101 0644$'
else
	owned_chown='^chown=Invalid argument$'
	owned_owner='^owner=0:0 0644$'
fi
conf owned '(mutable overlay) (command "/probe" "write" "/owned" "chown" "/owned" "101" "owner" "/owned")'
from_root 0 "$owned_chown" -f "$root/owned.conf"
from_root 0 "$owned_owner" -f "$root/owned.conf"
conf ownedin '(command "/probe" "chown" "/probe" "101")'
from_root 0 '^chown=Invalid argument$' -f "$root/ownedin.conf"
# (export PATH): an overlay machine's tree as a tar once its workload
# ends, each owner as the machine saw it, so a file it gave another
# owner is 101's in the tar and on no disk as 101's; its /proc is an empty
# directory there, its own mount being left out. The tar commits with the
# owner kept. In place there is nothing to export: the tree is the
# user's own.
rm -f "$root/exported.tar"
conf exported "(mutable overlay) (export \"$root/exported.tar\")" \
	'(command "/probe" "write" "/made" "chown" "/made" "101")'
from_root 0 "$owned_chown" -f "$root/exported.conf"
cases=$((cases + 1))
said=$(timeout 30 python3 -c '
import sys, tarfile
t = tarfile.open(sys.argv[1])
names = {m.name: m for m in t}
print("made", names["made"].uid if "made" in names else "-")
print("probe", names["probe"].uid if "probe" in names else "-")
print("proc", "empty" if "proc" in names and not any(n.startswith("proc/") for n in names) else "not")' \
	"$root/exported.tar" 2>&1)
case $owned_chown in
*ok*) made_uid=101 ;;
*) made_uid=0 ;;
esac
[ "$said" = "$(printf 'made %s\nprobe 0\nproc empty' "$made_uid")" ] ||
	fail "an export's tree is not as the machine saw it" "$said"
expect 0 '^exported/1 sha256:' "$hull" commit --tar "$root/exported.tar" exported/1
cases=$((cases + 1))
timeout 30 "$hull" manifest show exported/1 > "$root/exported.view" 2>&1
if [ "$made_uid" = 101 ]; then
	grep -qF '(owner (gid 101) (uid 101)) (path "made")' "$root/exported.view" ||
		fail "an export's owner was not kept by its commit" "$(grep made "$root/exported.view")"
fi
# (owners PATH): owners given back before the workload, in the overlay,
# the file on the user's disk staying the user's: what lets a stored
# tree, all the user's in its checkout, run with the owners its manifest
# keeps. Where one uid is mapped they cannot be, and it is said.
# At the root, in the user's own group, as a stored tree's checkout is:
# the build directory here is setgid to a group the namespace does not
# map, and overlayfs cannot copy up a file, nor the directories above
# it, of an unmapped group.
printf 'given\n' > "$root/rootfs/given"
chgrp "$(id -g)" "$root/rootfs/given"
printf '101\000102\000given\000' > "$root/owners.list"
conf owned_back "(mutable overlay) (owners \"$root/owners.list\")" '(command "/probe" "owner" "/given")'
case $owned_chown in
*ok*) from_root 0 '^owner=101:102 0[0-7]{3}$' -f "$root/owned_back.conf" ;;
*) from_root 0 'hull: owners: 1 of 1 not given' -f "$root/owned_back.conf" ;;
esac
cases=$((cases + 1))
[ "$(stat -c %u "$root/rootfs/given")" = "$(id -u)" ] ||
	fail "an owner given in a machine reached the user's disk" "$(ls -ln "$root/rootfs/given")"
rm -f "$root/rootfs/given"
conf ownedin_back "(owners \"$root/owners.list\")" '(command "/probe" "say" "no")'
from_root 125 'owners are given above an overlay' -f "$root/ownedin_back.conf"
# The same, end to end from a stored image: `hull run` of a bare ref the
# store holds writes the owners list from the manifest itself, not a
# hand-written (owners ...), so an image runs with the owners its manifest
# keeps rather than every file the user's. A tar with a file of 101:102 is
# committed, so the manifest holds it; the run checks the tree out, all the
# user's, and gives the owner back above the overlay. bbq-predictor's case,
# which the engine half alone did not reach.
timeout 30 python3 - "$root/rootfs/probe" "$root/ownedrun.tar" <<'PYEOF'
import io, sys, tarfile
probe, out = sys.argv[1], sys.argv[2]
t = tarfile.open(out, "w", format=tarfile.PAX_FORMAT)
def add(name, kind, uid, gid, mode, data=b""):
	i = tarfile.TarInfo(name)
	i.type, i.uid, i.gid, i.mode, i.size = kind, uid, gid, mode, len(data)
	t.addfile(i, io.BytesIO(data) if data else None)
for d in ("proc", "dev", "sys"):
	add(d, tarfile.DIRTYPE, 0, 0, 0o755)
with open(probe, "rb") as f:
	add("probe", tarfile.REGTYPE, 0, 0, 0o755, f.read())
add("given", tarfile.REGTYPE, 101, 102, 0o644, b"given\n")
t.close()
PYEOF
expect 0 '^ownedrun/1 sha256:' "$hull" commit --tar "$root/ownedrun.tar" ownedrun/1
printf '(machine (source "ownedrun/1") (backend chroot) (command "/probe" "owner" "/given"))\n' \
	> "$root/ownedrun.conf"
case $owned_chown in
*ok*) from_root 0 '^owner=101:102 0[0-7]{3}$' -f "$root/ownedrun.conf" ;;
*) from_root 0 '^owner=0:0 0[0-7]{3}$' -f "$root/ownedrun.conf" ;;
esac
# (layers ...) and (upper PATH): a template read-only beneath, a layer
# above it, and the writes kept in a directory of the user's that has
# files of its own, as unionfs did. The top layer wins; what is written
# lands in the upper, a removal there as a whiteout, and the template is
# untouched; a second run sees what the first left.
rm -rf "${root:?}/template" "${root:?}/site" "${root:?}/data" "${root:?}/.data.hull-work"
mkdir -p "$root/template/proc" "$root/site" "$root/data"
cp "$probe" "$root/template/probe"
printf 'template\n' > "$root/template/a"
printf 'site\n' > "$root/site/a"
printf 'b\n' > "$root/site/b"
printf 'c\n' > "$root/data/c"
# In the user's own group, as a directory of the user's is: this build
# tree is setgid to a group the namespace does not map, and a file of such
# a group cannot be copied up, EOVERFLOW, as a removal or a write over it
# does. The upper's own group is no matter; its work directory's is,
# which hull makes, and the case after this holds that.
chgrp -R "$(id -g)" "$root/template" "$root/site" "$root/data"
chmod g-s "$root/template" "$root/site" "$root/data" "$root"
printf '(machine (source "dir:%s/template") (backend chroot) (mutable overlay) %s %s)\n' "$root" \
	"(layers \"dir:$root/site\") (upper \"$root/data\")" \
	'(command "/probe" "read" "/a" "read" "/b" "read" "/c" "write" "/d" "remove" "/b")' > "$root/layered.conf"
from_root 0 '^read=site$' -f "$root/layered.conf"
cases=$((cases + 1))
[ "$(cat "$root/template/a")" = template ] && [ -e "$root/site/b" ] && [ -e "$root/data/d" ] &&
	[ -c "$root/data/b" ] ||
	fail "a layered machine's writes did not land in its upper alone" \
		"$(ls -la "$root/template" "$root/site" "$root/data" 2>&1)"
printf '(machine (source "dir:%s/template") (backend chroot) (mutable overlay) %s %s)\n' "$root" \
	"(layers \"dir:$root/site\") (upper \"$root/data\")" \
	'(command "/probe" "read" "/b" "list" "/")' > "$root/relayered.conf"
from_root 0 '^read=No such file or directory$' -f "$root/relayered.conf"
from_root 0 '^list=.* a c d .*probe' -f "$root/relayered.conf"
# An upper inside a directory setgid to another of the user's groups, as
# a shared one is: overlayfs refuses a work directory of a group the
# namespace does not map, and the one hull makes beside the upper would
# inherit it, so hull gives it the user's own. The machine runs.
other_group=$(id -G | tr ' ' '\n' | grep -vx "$(id -g)" | head -1)
if [ -n "$other_group" ]; then
	mkdir -p "$root/shared"
	chgrp "$other_group" "$root/shared" && chmod g+s "$root/shared"
	printf '(machine (source "dir:%s/template") (backend chroot) (mutable overlay) %s %s)\n' "$root" \
		"(upper \"$root/shared/data\")" '(command "/probe" "write" "/kept")' > "$root/sharedupper.conf"
	from_root 0 '^write=ok$' -f "$root/sharedupper.conf"
	cases=$((cases + 1))
	[ -e "$root/shared/data/kept" ] || fail "a write did not land in an upper in a shared directory" \
		"$(ls -la "$root/shared" "$root/shared/data" 2>&1)"
	rm -rf "${root:?}/shared"
fi
conf layeredin "(layers \"dir:$root/site\")" '(command "/probe" "say" "no")'
from_root 125 'layers lie under an overlay' -f "$root/layeredin.conf"
# A volume that is a stack of its own, at a path in the machine, on a
# root used in place: the same template, site and upper as above, at
# /mnt. The top layer wins, writes and a whiteout land in the upper
# alone, and a later run sees them: each from_root is a run of its own,
# so the removal is seen by the run after the first.
rm -rf "${root:?}/data" "${root:?}/.data.hull-work"
mkdir -p "$root/data"
printf 'c\n' > "$root/data/c"
chgrp -R "$(id -g)" "$root/data"
conf volstack '(command "/probe" "read" "/mnt/a" "read" "/mnt/c" "write" "/mnt/d" "remove" "/mnt/b")' \
	"(volumes (volume (guest \"/mnt\") (layers \"dir:$root/template\" \"dir:$root/site\") (upper \"$root/data\")))"
from_root 0 '^read=site$' -f "$root/volstack.conf"
from_root 0 '^read=c$' -f "$root/volstack.conf"
cases=$((cases + 1))
[ "$(cat "$root/template/a")" = template ] && [ -e "$root/site/b" ] && [ -e "$root/data/d" ] &&
	[ ! -e "$root/template/d" ] && [ ! -e "$root/site/d" ] && [ ! -e "$root/rootfs/mnt/d" ] ||
	fail "a stacked volume's writes did not land in its upper alone" \
		"$(ls -la "$root/template" "$root/site" "$root/data" "$root/rootfs/mnt" 2>&1)"
cases=$((cases + 1))
[ -x "$root/.data.hull-work/work" ] ||
	fail "a kept upper's work directory was left unremovable" "$(ls -la "$root/.data.hull-work" 2>&1)"
conf volrestack '(command "/probe" "read" "/mnt/b" "read" "/mnt/d")' \
	"(volumes (volume (guest \"/mnt\") (layers \"dir:$root/template\" \"dir:$root/site\") (upper \"$root/data\")))"
from_root 0 '^read=No such file or directory$' -f "$root/volrestack.conf"
# With no upper, its writes are memory: written, and nowhere on disk.
conf volmem '(command "/probe" "write" "/mnt/e" "read" "/mnt/a")' \
	"(volumes (volume (guest \"/mnt\") (layers \"dir:$root/template\" \"dir:$root/site\")))"
from_root 0 '^write=ok$' -f "$root/volmem.conf"
cases=$((cases + 1))
[ ! -e "$root/template/e" ] && [ ! -e "$root/site/e" ] && [ ! -e "$root/data/e" ] &&
	[ ! -e "$root/rootfs/mnt/e" ] || fail "a stacked volume's write in memory reached a disk" ""
# Read-only, of two layers and of one, the second being the layer bound.
conf volstackro '(command "/probe" "read" "/mnt/a" "write" "/mnt/f")' \
	"(volumes (volume (guest \"/mnt\") (layers \"dir:$root/template\" \"dir:$root/site\") (mode ro)))"
from_root 0 '^read=site$' -f "$root/volstackro.conf"
from_root 0 '^write=Read-only file system$' -f "$root/volstackro.conf"
conf volstackone '(command "/probe" "read" "/mnt/a" "write" "/mnt/f")' \
	"(volumes (volume (guest \"/mnt\") (layers \"dir:$root/template\") (mode ro)))"
from_root 0 '^read=template$' -f "$root/volstackone.conf"
from_root 0 '^write=Read-only file system$' -f "$root/volstackone.conf"
cases=$((cases + 1))
[ ! -e "$root/template/f" ] && [ ! -e "$root/site/f" ] || fail "a read-only stack was written" ""
# Each machine's directory, where its stacks were staged, is gone with it.
cases=$((cases + 1))
left=$(ls "$XDG_RUNTIME_DIR/hull" 2>/dev/null | grep '^chroot-')
[ -z "$left" ] || fail "a stacked volume's machine directory was left" "$left"
rm -rf "${root:?}/template" "${root:?}/site" "${root:?}/data" "${root:?}/.data.hull-work"
conf exportin "(export \"$root/never.tar\")" '(command "/probe" "say" "no")'
from_root 125 'an export is of an overlay.s tree' -f "$root/exportin.conf"
conf nested '(command "/probe" "nest")'
from_root 0 '^nest=ok$' -f "$root/nested.conf"
conf nestover '(mutable overlay) (command "/probe" "nest")'
from_root 0 '^nest=ok$' -f "$root/nestover.conf"
conf netexec '(command "/probe" "say" "ready" "wait") (network none) (hostname "netexec") (on_disconnect stop)'
rm -f "$root/netexec.out"
(cd / && exec timeout -k 2 30 "$hull_abs" run -f "$root/netexec.conf" > "$root/netexec.out" 2>&1) &
netexec=$!
tries=0
until grep -q '^ready$' "$root/netexec.out" 2>/dev/null || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
expect 0 "^dial 127\\.0\\.0\\.1:$listen_port=Connection refused\$" \
	"$hull" exec netexec /probe dial 127.0.0.1 "$listen_port"
# Inside a machine, and inside an exec, a user namespace of its own can
# be made, as `unshare -rn` makes one: the machine's root is its mount
# namespace's, by pivot_root, where under chroot(2) the kernel refused.
expect 0 '^nest=ok$' "$hull" exec netexec /probe nest
expect 0 '' "$hull" kill -s KILL netexec
wait "$netexec" 2>/dev/null
# An exec in a machine under NAT joins its network namespace too: it sees
# the machine's eth0 at pasta's address, not the host's interfaces.
conf natexec '(command "/probe" "say" "ready" "wait") (hostname "natexec") (on_disconnect stop)'
rm -f "$root/natexec.out"
(cd / && exec timeout -k 2 30 "$hull_abs" run -f "$root/natexec.conf" > "$root/natexec.out" 2>&1) &
natexec=$!
tries=0
until grep -q '^ready$' "$root/natexec.out" 2>/dev/null || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
expect 0 '^addr=eth0 10\.0\.2\.15/24 up$' "$hull" exec natexec /probe addr eth0
expect 0 '' "$hull" kill -s KILL natexec
wait "$natexec" 2>/dev/null
# hull commit of a running machine: its root as it is now, written by
# the engine in the machine as (export PATH) writes it at its end -- the
# workload's write in its overlay's memory there, a volume's file not --
# and a name no machine has refused with the exec's reason alone.
rm -rf "${root:?}/livevol" "$root/livecommit.out"
mkdir -p "$root/livevol"
printf 'v\n' > "$root/livevol/fromvolume"
conf livecommit '(mutable overlay) (hostname "livecommit") (on_disconnect stop)' \
	"(volumes (volume (host \"$root/livevol\") (guest \"/mnt\")))" \
	'(command "/probe" "write" "/made-live" "say" "ready" "wait")'
(cd / && exec timeout -k 2 30 "$hull_abs" run -f "$root/livecommit.conf" > "$root/livecommit.out" 2>&1) &
livecommit=$!
tries=0
until grep -q '^ready$' "$root/livecommit.out" 2>/dev/null || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
expect 0 '^live/1 sha256:[0-9a-f]{64}$' "$hull" commit livecommit live/1
expect 0 '\(path "made-live"\)' "$hull" manifest show live/1
cases=$((cases + 1))
out=$(timeout 30 "$hull" manifest show live/1 2>&1)
printf '%s\n' "$out" | grep -q '(path "mnt")' &&
	! printf '%s\n' "$out" | grep -q 'fromvolume' ||
	fail "a running machine's commit took its volume's file, or not its mount point" "$out"
expect 0 '' "$hull" kill -s KILL livecommit
wait "$livecommit" 2>/dev/null
cases=$((cases + 1))
out=$(timeout 30 "$hull" commit nosuchmachine live/2 2>&1)
[ $? = 1 ] && printf '%s\n' "$out" | grep -q 'no such machine' &&
	! printf '%s\n' "$out" | grep -q 'ends before its end' ||
	fail "a commit of no machine was not refused by its reason alone" "$out"
rm -rf "${root:?}/livevol"
# A tar: source, a tree as a tarball made the common way, `tar -C DIR -cf
# X .`: committed to the store by its content, as tar/HASH, and run as
# the stored tree it then is.
rm -f "$root/rootfs.tar"
tar -C "$root/rootfs" -cf "$root/rootfs.tar" .
printf '(machine (source "tar:./rootfs.tar") (backend chroot) (command "/probe" "say" "from a tar"))\n' \
	> "$root/fromtar.conf"
from_root 0 '^from a tar$' -f "$root/fromtar.conf"
expect 0 '^tar/[0-9a-f]{32} ' "$hull" images
rm -f "$root/rootfs.tar"
# (fill image): a volume whose host directory is empty, or not there, is
# first made what the stored tree holds at the guest path, as compose
# fills a named volume; one with anything in it is used as it is.
rm -rf "$root/filltree" "$root/fillvol"
mkdir -p "$root/filltree/proc" "$root/filltree/dev" "$root/filltree/etc/app/sub"
cp "$root/rootfs/probe" "$root/filltree/probe"
printf 'from the image\n' > "$root/filltree/etc/app/conf"
{ echo deeper; head -c 200000 /dev/zero; } > "$root/filltree/etc/app/sub/more"
tar -C "$root/filltree" -cf "$root/filltree.tar" .
printf '(machine (source "tar:./filltree.tar") (backend chroot) %s %s)\n' \
	'(volumes (volume (host "./fillvol") (guest "/etc/app") (fill image)))' \
	'(command "/probe" "read" "/etc/app/conf" "read" "/etc/app/sub/more")' > "$root/fill.conf"
# One that cannot be filled, here for a file past the limit on its size, is
# left as it was, not with what had been written taken for the whole.
timeout 60 "$hull" plan -f "$root/fill.conf" > /dev/null 2>&1
sed "s|tar:./filltree.tar|tar/$(sha256sum "$root/filltree.tar" | cut -c1-32)|" "$root/fill.conf" > "$root/fillref.conf"
cases=$((cases + 1))
out=$(sh -c 'trap "" XFSZ; ulimit -f 100; exec "$1" run -f "$2" 2>&1' sh "$hull" "$root/fillref.conf" | cat)
[ "$(ls -d "$root"/fillvol* 2> /dev/null)" = '' ] &&
	printf '%s\n' "$out" | grep -q "volume .*/fillvol: " ||
	fail 'a volume that could not be filled was left half filled' "$out
$(ls -lR "$root"/fillvol*)"
from_root 0 '^read=from the image$' -f "$root/fill.conf"
cases=$((cases + 1))
printf '%s\n' "$out" | grep -q '^read=deeper$' && [ -f "$root/fillvol/sub/more" ] &&
	printf '%s\n' "$out" | grep -q 'volume .*fillvol filled from tar/' ||
	fail "an empty volume was not filled from the image" "$out"
cases=$((cases + 1))
[ "$(stat -c %g "$root/fillvol")" = "$(id -g)" ] ||
	fail "a filled volume has the group of a setgid directory above it" "$(ls -ld "$root/fillvol")"
printf 'mine\n' > "$root/fillvol/conf"
from_root 0 '^read=mine$' -f "$root/fill.conf"
refute 'filled from' sh -c 'cd / && exec "$0" run -f "$1"' \
	"$(cd "$(dirname "$hull")" && pwd)/$(basename "$hull")" "$root/fill.conf"
chmod -R u+w "$root/fillvol" 2>/dev/null
rm -rf "$root/fillvol"
# For a service run as a user of the image's, a database's, with the owners
# it has there, where the user has ids to give: it can write in it.
if grep -q "^$(id -un):" /etc/subuid 2> /dev/null && command -v newuidmap > /dev/null; then
	tar -C "$root/filltree" --owner=70 --group=70 -cf "$root/filltree.tar" .
	sed 's|(command .*|(command "/probe" "write" "/etc/app/mine" "x") (user "70"))|' "$root/fill.conf" > "$root/fill2.conf"
	from_root 0 '' -f "$root/fill2.conf"
	cases=$((cases + 1))
	[ "$(stat -c %u "$root/fillvol/sub")" = "$(stat -c %u "$root/fillvol")" ] &&
		[ "$(stat -c %u "$root/fillvol/sub")" != "$(id -u)" ] ||
		fail "a filled volume has the owners its directory has in the image" "$(ls -lan "$root/fillvol")"
	# Whose it is not to remove but as they are given.
	unshare --user --map-auto --map-root-user rm -rf "$root/fillvol"
fi
# A checked out tree's list of owners, which a machine reads as it starts, is
# not the file another run of the same image then writes.
tar -C "$root/filltree" --owner=70 --group=70 -cf "$root/filltree.tar" .
printf '(machine (source "tar:./filltree.tar") (backend chroot) (upper "./ownup") (command "/probe" "say" "owned"))\n' \
	> "$root/fillown.conf"
from_root 0 '^owned$' -f "$root/fillown.conf"
for list in "$XDG_DATA_HOME"/hull/store/checkouts/sha256/*.owners; do
	grep -q '^70' "$list" && ln -f "$list" "$root/owners.held"
done
from_root 0 '^owned$' -f "$root/fillown.conf"
cases=$((cases + 1))
[ "$(stat -c %h "$root/owners.held")" = 1 ] ||
	fail "a run writes over the owners' list another may be reading" "$(ls -li "$XDG_DATA_HOME"/hull/store/checkouts/sha256)"
rm -f "$root/owners.held" "$root/fillown.conf"
rm -rf "$root/ownup"
rm -rf "$root/filltree" "$root/fillvol" "$root/filltree.tar"
rm -f "$root/fillref.conf"
# And a pack: source, the same tree packed by hull pack. On chroot it is
# served from the pack itself, by FUSE, nothing read into the store
# (section 3.13); where chroot cannot serve it so -- a read-only root here
# -- it is read into the store as pack/HASH and run as that stored tree.
# A pack a byte of whose data has changed is refused the file it holds,
# its object held to its digest as it is opened.
expect 0 '' "$hull" pack "$root/rootfs" "$root/rootfs.hull"
printf '(machine (source "pack:./rootfs.hull") (backend chroot) (command "/probe" "say" "from a pack"))\n' \
	> "$root/frompack.conf"
from_root 0 '^from a pack$' -f "$root/frompack.conf"
cases=$((cases + 1))
printf '%s\n' "$out" | grep -q 'source.pack.overlay: emulated: a pack served read-only by FUSE' ||
	fail "a pack on chroot was not served from the pack itself" "$out"
refute '^pack/' "$hull" images
printf '(machine (source "pack:./rootfs.hull") (backend chroot) (security (readonly_root true)) (command "/probe" "say" "from a pack"))\n' \
	> "$root/frompackro.conf"
from_root 0 '^from a pack$' -f "$root/frompackro.conf"
expect 0 '^pack/[0-9a-f]{32} ' "$hull" images
cp "$root/rootfs.hull" "$root/flipped.hull"
python3 -I - "$root/flipped.hull" <<'PY'
import struct, sys
path = sys.argv[1]
data = bytearray(open(path, "rb").read())
count = struct.unpack(">I", data[12:16])[0]
frame = struct.unpack(">Q", data[24:32])[0]
start = 32 + count * 57 + frame
for i in range(count):
	entry = data[32 + i * 57:32 + (i + 1) * 57]
	if entry[32] & 1:
		offset, length = struct.unpack(">QQ", entry[41:57])
		data[start + offset + length // 2] ^= 0xff
open(path, "wb").write(data)
PY
printf '(machine (source "pack:./flipped.hull") (backend chroot) (command "/probe" "say" "from a pack"))\n' \
	> "$root/flippedpack.conf"
from_root 125 '/probe: Input/output error' -f "$root/flippedpack.conf"
rm -f "$root/rootfs.hull" "$root/flipped.hull"
# policy.conf (section 4.5): the engine a class means on this host, the
# spec's class unchanged; and a file that cannot be meant stops the command
# rather than leaving the machine on an engine nobody chose.
mkdir -p "$root/home/.config/hull"
printf '(machine (source "dir:./rootfs") (backend vm) (command "/probe"))\n' > "$root/polvm.conf"
expect 0 'machine on qemu \(vm\)|^qemu' "$hull" plan --explain -f "$root/polvm.conf"
printf '(policy (default (vm virtualbox)))\n' > "$root/home/.config/hull/policy.conf"
expect 1 'machine on virtualbox \(vm\)' "$hull" plan --explain -f "$root/polvm.conf"
refute 'machine on qemu' "$hull" plan --explain -f "$root/polvm.conf"
printf '(policy (default (vm docker)))\n' > "$root/home/.config/hull/policy.conf"
expect 2 'docker is no engine of class vm' "$hull" plan -f "$root/polvm.conf"
printf '(policy (default (vm nosuch)))\n' > "$root/home/.config/hull/policy.conf"
expect 2 'nosuch is no engine of class vm' "$hull" plan -f "$root/polvm.conf"
printf '(policy (sign (registry "x")))\n' > "$root/home/.config/hull/policy.conf"
expect 2 'a policy holds \(default \(CLASS ENGINE\) ...\)' "$hull" plan -f "$root/polvm.conf"
printf '(pools)\n' > "$root/home/.config/hull/policy.conf"
expect 2 'not a \(policy ...\)' "$hull" plan -f "$root/polvm.conf"
rm -f "$root/home/.config/hull/policy.conf"
# Pools (section 4.12): a pool of one slot, held by a machine that sleeps.
# A run that does not wait is refused at once, 75; one that waits a second
# says it waits, then is refused, 75; one that waits for ever says so and
# runs once the slot frees. A pool pools.conf does not name is refused.
mkdir -p "$root/home/.config/hull"
printf '(pools (tpool (capacity 1)))\n' > "$root/home/.config/hull/pools.conf"
conf pholder '(pool "tpool") (hostname "pholder") (command "/probe" "say" "ready" "sleep" "6")'
conf pnext '(pool "tpool") (hostname "pnext") (command "/probe" "say" "ran")'
conf pnowhere '(pool "nosuchpool") (hostname "pnowhere") (command "/probe" "say" "ran")'
conf pnext2 '(pool "tcap") (hostname "pnext2") (command "/probe" "say" "ran")'
expect 0 'pool: native: hull.s own' "$hull" plan --explain -f "$root/pnext.conf"
rm -f "$root/pholder.out"
(cd / && exec timeout -k 2 30 "$hull_abs" run -f "$root/pholder.conf" > "$root/pholder.out" 2>&1) &
pholder=$!
tries=0
until grep -q '^ready$' "$root/pholder.out" 2>/dev/null || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
expect 75 'no slot of pool tpool: 1 of 1 in use, and the run does not wait' \
	"$hull" run --no-wait -f "$root/pnext.conf"
cases=$((cases + 1))
out=$(cd / && timeout 30 "$hull_abs" run --wait 1s -f "$root/pnext.conf" 2>&1)
[ $? = 75 ] && printf '%s\n' "$out" | grep -q 'waiting for a slot of pool tpool: 1 of 1 in use, place 1 in line' &&
	printf '%s\n' "$out" | grep -q 'no slot of pool tpool within 1s' ||
	fail "a run that waits a second for a slot did not say so and end 75" "$out"
# A run in line that is sent TERM leaves the line and ends 143, as
# timeout(1) expects, rather than waiting on for a slot.
cases=$((cases + 1))
(cd / && exec "$hull_abs" run -f "$root/pnext.conf" > "$root/pterm.out" 2>&1) &
pterm=$!
tries=0
until grep -q 'waiting for a slot' "$root/pterm.out" 2>/dev/null || [ "$tries" -ge 300 ]; do
	tries=$((tries + 1))
	sleep 0.1
done
kill -TERM "$pterm"
tries=0
while kill -0 "$pterm" 2>/dev/null && [ "$tries" -lt 50 ]; do
	tries=$((tries + 1))
	sleep 0.1
done
if kill -0 "$pterm" 2>/dev/null; then
	kill -KILL "$pterm"
	fail "a run in its pool's line did not end on TERM" "$(cat "$root/pterm.out")"
else
	wait "$pterm"
	status=$?
	[ "$status" = 143 ] && grep -q 'stopped while waiting for a slot' "$root/pterm.out" ||
		fail "a run in its pool's line sent TERM did not say so and end 143 (it ended $status)" \
		     "$(cat "$root/pterm.out")"
fi
cases=$((cases + 1))
out=$(cd / && timeout 30 "$hull_abs" run -f "$root/pnext.conf" 2>&1)
[ $? = 0 ] && printf '%s\n' "$out" | grep -q 'waiting for a slot of pool tpool' &&
	printf '%s\n' "$out" | grep -qx 'ran' ||
	fail "a run that waits for a slot did not say so, or did not run once it freed" "$out"
wait "$pholder" 2>/dev/null
# One told to stop leaves the line where its name's last run is still listed,
# as pnext's is now; and so does each machine of a file, which had started
# once the one before it had stopped, and been waited for.
printf '(machines (pfirst (source "dir:%s") (backend chroot) (pool "tpool") (command "/probe" "say" "ready" "sleep" "20"))\n (pnext (source "dir:%s") (backend chroot) (pool "tpool") (after pfirst) (command "/probe" "say" "ran" "sleep" "20")))\n' \
	"$root/rootfs" "$root/rootfs" > "$root/pfile.conf"
for waits in pnext pfile; do
	rm -f "$root/pholder.out" "$root/pterm.out"
	pholder=
	if [ "$waits" = pnext ]; then
		(cd / && exec timeout -k 2 30 "$hull_abs" run -f "$root/pholder.conf" > "$root/pholder.out" 2>&1) &
		pholder=$!
		tries=0
		until grep -q '^ready$' "$root/pholder.out" 2>/dev/null || [ "$tries" -ge 40 ]; do
			tries=$((tries + 1))
			sleep 0.25
		done
	fi
	(cd / && exec timeout -k 2 40 "$hull_abs" run -f "$root/$waits.conf" > "$root/pterm.out" 2>&1) &
	pterm=$!
	tries=0
	until grep -q 'waiting for a slot' "$root/pterm.out" 2>/dev/null || [ "$tries" -ge 300 ]; do
		tries=$((tries + 1))
		sleep 0.1
	done
	kill -TERM "$pterm"
	tries=0
	while kill -0 "$pterm" 2>/dev/null && [ "$tries" -lt 40 ]; do
		tries=$((tries + 1))
		sleep 0.1
	done
	cases=$((cases + 1))
	[ "$tries" -lt 40 ] && ! grep -Eq '^(pnext +[|] )?ran$' "$root/pterm.out" ||
		fail "$waits, told to stop as it waited for a slot, waited on or ran" "$(cat "$root/pterm.out")"
	[ -z "$pholder" ] || kill -TERM "$pholder" 2>/dev/null
	wait "$pterm" $pholder 2>/dev/null
done
rm -f "$root/pfile.conf"
expect 125 'pool nosuchpool is not one the user.s pools.conf names' "$hull" run -f "$root/pnowhere.conf"
# A pool of hosts (section 4.12): a run is placed on one of its hosts
# before it is planned, "local" this one, by a place the frontend holds
# while it is connected; the next waits in line for it, or is 75 where it
# does not wait; a frontend killed gives its place back; a file of
# several machines in such a pool is told how a run is placed.
printf '(pools (thosts (members (host "h1" (address "local")))))\n' > "$root/home/.config/hull/pools.conf"
conf hp1 '(pool "thosts") (hostname "hp1") (command "/probe" "say" "ready" "sleep" "4")'
conf hp2 '(pool "thosts") (hostname "hp2") (command "/probe" "say" "ran")'
rm -f "$root/hp1.out"
(cd / && exec timeout -k 2 30 "$hull_abs" run -f "$root/hp1.conf" > "$root/hp1.out" 2>&1) &
hp1=$!
tries=0
until grep -q '^ready$' "$root/hp1.out" 2>/dev/null || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
cases=$((cases + 1))
grep -q '^hull: pool thosts placed the run on h1, this host$' "$root/hp1.out" ||
	fail "a run of a pool of hosts was not placed on its one host" "$(cat "$root/hp1.out")"
expect 0 '^h1 +host +- +0 +leased +lease-[0-9a-f]{8}$' "$hull" pool ls thosts
expect 75 'no slot of pool thosts: 1 of 1 in use, and the lease does not wait' \
	sh -c 'cd / && exec "$0" run --no-wait -f "$1"' "$hull_abs" "$root/hp2.conf"
cases=$((cases + 1))
out=$(cd / && timeout 30 "$hull_abs" run -f "$root/hp2.conf" 2>&1)
[ $? = 0 ] && printf '%s\n' "$out" | grep -q 'waiting for a slot of pool thosts' &&
	printf '%s\n' "$out" | grep -q 'placed the run on h1' && printf '%s\n' "$out" | grep -qx 'ran' ||
	fail "a run in a pool of hosts did not wait for the place, or did not run once it freed" "$out"
wait "$hp1" 2>/dev/null
rm -f "$root/hp1.out"
(cd / && exec "$hull_abs" run -f "$root/hp1.conf" > "$root/hp1.out" 2>&1) &
hp1=$!
tries=0
until grep -q '^ready$' "$root/hp1.out" 2>/dev/null || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
kill -KILL "$hp1"
wait "$hp1" 2>/dev/null
cases=$((cases + 1))
tries=0
until "$hull" pool ls 2>/dev/null | grep -Eq '^thosts +1 +0 +0$' || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
"$hull" pool ls 2>/dev/null | grep -Eq '^thosts +1 +0 +0$' ||
	fail "a frontend killed did not give its place on a host back" "$("$hull" pool ls 2>&1)"
# A host that lacks what the run needs is passed over, and with none left
# the run ends 69 saying so; a workload's own 69 is its status, the
# workload run once.
# (needs ...) is of the host's own tools, so the machine is the host's /.
printf '(machine (source "dir:/") (backend chroot) (pool "thosts") (hostname "hneed") (needs (commands "no-such-tool-anywhere")) (command "/bin/echo" "ran"))\n' \
	> "$root/hneed.conf"
cases=$((cases + 1))
out=$(cd / && timeout 30 "$hull_abs" run -f "$root/hneed.conf" 2>&1)
[ $? = 69 ] && printf '%s\n' "$out" | grep -q 'lacks what the run needs: commands no-such-tool-anywhere' &&
	printf '%s\n' "$out" | grep -q '^hull: no host of pool thosts could run it' &&
	! printf '%s\n' "$out" | grep -qx 'ran' ||
	fail "a run no host of its pool could run did not end 69 saying so" "$out"
conf h69 '(pool "thosts") (hostname "h69") (command "/probe" "say" "once" "exit" "69")'
cases=$((cases + 1))
out=$(cd / && timeout 30 "$hull_abs" run -f "$root/h69.conf" 2>&1)
[ $? = 69 ] && [ "$(printf '%s\n' "$out" | grep -cx 'once')" = 1 ] &&
	[ "$(printf '%s\n' "$out" | grep -c 'placed the run on')" = 1 ] ||
	fail "a workload's own 69 on a placed run was taken for a host's and run again" "$out"
# pools.conf changed by hull pool host and hull pool remove where the
# change is, a comment and the rest kept: back as it was, byte for byte.
printf '; mine\n(pools\n  (thosts (members   ; hosts\n    (host "h1" (address "local")))))\n' \
	> "$root/home/.config/hull/pools.conf"
cp "$root/home/.config/hull/pools.conf" "$root/pools.before"
expect 0 '' "$hull" pool host thosts h2 ssh://nowhere.invalid --capacity 2
expect 0 '^h2\.2 +host +- +0 +free' "$hull" pool ls thosts
expect 0 '' "$hull" pool remove thosts h2.1
cases=$((cases + 1))
cmp -s "$root/pools.before" "$root/home/.config/hull/pools.conf" ||
	fail "pool host then pool remove did not leave pools.conf as it was" \
	     "$(cat "$root/home/.config/hull/pools.conf")"
# A member below a comment, taken out, leaves what follows it out of the
# comment, whether on a line of its own or on the member's.
pools=$root/home/.config/hull/pools.conf
printf '(pools\n  (p (members\n    (host "a" (address "local")) ; first\n    (host "b" (address "local"))\n    (host "c" (address "local")))))\n' > "$pools"
expect 0 '' "$hull" pool remove p b
expect 0 '^c +host ' "$hull" pool ls p
expect 0 '' "$hull" pool remove p c
expect 0 '^a +host ' "$hull" pool ls p
# Two changes at once are both made, and a pools.conf that is a link to one
# kept elsewhere stays a link.
printf '(pools)\n' > "$root/pools.elsewhere"
ln -sf "$root/pools.elsewhere" "$pools"
for n in 1 2 3 4 5 6 7 8 9 10 11 12; do
	timeout 60 "$hull" pool host many "h$n" local > /dev/null 2>&1 &
	eval "add_$n=\$!"
done
for n in 1 2 3 4 5 6 7 8 9 10 11 12; do
	eval "wait \"\$add_$n\""
done
cases=$((cases + 1))
[ -L "$pools" ] && [ "$(grep -o '(host "h[0-9]*"' "$root/pools.elsewhere" | wc -l)" = 12 ] ||
	fail 'twelve hosts added at once are not all in the file' "$(ls -l "$pools"; cat "$root/pools.elsewhere")"
rm -f "$pools" "$root/pools.elsewhere"
cp "$root/pools.before" "$pools"
expect 1 'one word' "$hull" pool host thosts 'a b' local
expect 1 'ssh://' "$hull" pool host thosts h3 ftp://h3
expect 1 'pool thosts has no member h9' "$hull" pool remove thosts h9
# A file of machines in it goes to one host whole, its segments being one
# host's; one whose machines name different pools is refused.
printf '(machines (one (source "dir:./rootfs") (backend chroot) (pool "thosts") (command "/probe" "say" "x"))\n  (two (source "dir:./rootfs") (backend chroot) (pool "thosts") (command "/probe" "say" "y")))\n' > "$root/hmany.conf"
expect 0 '^two \| y$' sh -c 'cd / && exec "$0" run -f "$1"' "$hull_abs" "$root/hmany.conf"
printf '(machines (one (source "dir:./rootfs") (backend chroot) (pool "thosts") (command "/probe" "say" "x"))\n  (two (source "dir:./rootfs") (backend chroot) (command "/probe" "say" "y")))\n' > "$root/hmixed.conf"
expect 125 'a file of machines goes to one of them whole: every machine of it names that pool' \
	sh -c 'cd / && exec "$0" run -f "$1"' "$hull_abs" "$root/hmixed.conf"
tries=0
while "$hull" ps 2>/dev/null | grep -Eq '^hp1 .* running$' && [ "$tries" -lt 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
# Leases: a pool of two, one slot leased and its id alone on stdout; the
# lease and the pool listed; a machine run under the lease, a second
# refused it; a lease of more than the pool has refused; the lease's
# file in hull/leases, which a later core reads back; and released, gone.
printf '(pools (tpool (capacity 2)))\n' > "$root/home/.config/hull/pools.conf"
cases=$((cases + 1))
lease=$(timeout 20 "$hull" reserve tpool 2>&1)
printf '%s\n' "$lease" | grep -Eqx 'lease-[0-9a-f]{8}' ||
	fail "hull reserve did not print a lease's id alone" "$lease"
expect 0 "^$lease +tpool +1 +0 +- +-\$" "$hull" lease ls
expect 0 '^tpool +2 +1 +0$' "$hull" pool ls
conf plow '(pool "tpool") (hostname "plow") (command "/probe" "say" "ready" "sleep" "3")'
rm -f "$root/plow.out"
(cd / && exec timeout -k 2 30 "$hull_abs" run --lease "$lease" -f "$root/plow.conf" > "$root/plow.out" 2>&1) &
plow=$!
tries=0
until grep -q '^ready$' "$root/plow.out" 2>/dev/null || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
expect 0 "^$lease +tpool +1 +1 +- +-\$" "$hull" lease ls
expect 125 "lease $lease.s 1 slots are in use" "$hull" run --lease "$lease" -f "$root/pnext.conf"
wait "$plow" 2>/dev/null
expect 125 'pool tpool has 2 slots, and the lease asks 3' "$hull" reserve tpool --count 3
cases=$((cases + 1))
[ -f "$XDG_RUNTIME_DIR/hull/leases/$lease" ] ||
	fail "a lease was not kept in hull/leases" "$(ls "$XDG_RUNTIME_DIR/hull/leases" 2>&1)"
expect 0 '' "$hull" release "$lease"
expect 0 '^tpool +2 +0 +0$' "$hull" pool ls
expect 125 'no such lease is held' "$hull" release "$lease"
# What a pool holds: named slots, each with a priority, beside its unnamed
# capacity, which sits at 0. `pool ls POOL` is the order they fill; a lease
# with no name takes that order, so what has the lowest is left to the last.
# The default pool: a machine naming none is in it where the file names it.
printf '(pools (default (capacity 1)))\n' > "$root/home/.config/hull/pools.conf"
conf pdefault '(hostname "pdefault") (command "/probe" "say" "ready" "sleep" "3")'
conf pdefault2 '(hostname "pdefault2") (command "/probe" "say" "ran")'
rm -f "$root/pdefault.out"
(cd / && exec timeout -k 2 30 "$hull_abs" run -f "$root/pdefault.conf" > "$root/pdefault.out" 2>&1) &
pdefault=$!
tries=0
until grep -q '^ready$' "$root/pdefault.out" 2>/dev/null || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
expect 0 '^default +1 +1 +0$' "$hull" pool ls
expect 75 'no slot of pool default: 1 of 1 in use' "$hull" run --no-wait -f "$root/pdefault2.conf"
wait "$pdefault" 2>/dev/null
expect 0 '^ran$' "$hull" run --no-wait -f "$root/pdefault2.conf"
# What the host has but 8 MiB: more than it has available, whatever runs.
spare_full=$(awk '/^MemTotal/ { print int($2 / 1024) - 24 }' /proc/meminfo)
cat > "$root/home/.config/hull/pools.conf" <<CONF
(pools
  (tmix (capacity 1)
        (members (slot "gpu" (priority -1)) (slot "plain" (priority 5))))
  (tcap (capacity 1))
  (tboards (members (board "nb" (address "127.0.0.1"))))
  (tbad (members (slot "x" (priority soon))))
  (tkept (capacity 1) (members (slot "lab" (by_name true)) (slot "open")))
  (tonly (members (slot "only" (by_name true))))
  (tboth (members (slot "both" (by_name true) (priority 1))))
  (tword (members (slot "word" (by_name maybe))))
  (tend (capacity 1))
  (tbudget (capacity 4) (memory "1G") (cpus 3))
  (tspare (spare "64M"))
  (tfull (spare "${spare_full}M"))
  (thuge (spare "900000G")))
CONF
expect 0 '^plain +slot +- +5 +free +-$' "$hull" pool ls tmix
expect 0 '^gpu +slot +- +-1 +free +-$' "$hull" pool ls tmix
cases=$((cases + 1))
[ "$(timeout 20 "$hull" pool ls tmix | awk 'NR > 1 { print $1 }' | tr '\n' ' ')" = "plain gpu " ] ||
	fail "pool ls POOL is not the order the pool fills" "$("$hull" pool ls tmix 2>&1)"
expect 0 '^tmix +3 +0 +0$' "$hull" pool ls
first=$(timeout 20 "$hull" reserve tmix)
expect 0 "^plain +slot +- +5 +leased +$first\$" "$hull" pool ls tmix
second=$(timeout 20 "$hull" reserve tmix)
expect 0 '^gpu +slot +- +-1 +free +-$' "$hull" pool ls tmix
expect 0 '^tmix +3 +2 +0$' "$hull" pool ls
third=$(timeout 20 "$hull" reserve tmix)
expect 0 "^gpu +slot +- +-1 +leased +$third\$" "$hull" pool ls tmix
expect 75 'no slot of pool tmix: 3 of 3 in use, and the lease does not wait' \
	"$hull" reserve tmix --no-wait
expect 0 '' "$hull" release "$second"
expect 0 '' "$hull" release "$third"
expect 0 '' "$hull" release "$first"
# A lease by name: that entry and no other, a run of the pool going past it;
# held, refused 75, saying what holds it up; what cannot be, refused 125.
named=$(timeout 20 "$hull" reserve tmix --member gpu)
expect 0 "^gpu +slot +- +-1 +leased +$named\$" "$hull" pool ls tmix
expect 0 '^plain +slot +- +5 +free +-$' "$hull" pool ls tmix
expect 75 'no slot of pool tmix: gpu is held, and the lease does not wait' \
	"$hull" reserve tmix --member gpu --no-wait
expect 125 'pool tmix has no member nosuch' "$hull" reserve tmix --member nosuch
expect 125 'member plain is named twice' "$hull" reserve tmix --member plain --member plain
expect 125 'a lease of 1 names 2 members' "$hull" reserve tmix --member plain --member gpu --count 1
expect 125 'pool tmix has no boards for a hw machine' "$hull" reserve tmix --kind board
expect 125 'member plain of pool tmix is a slot' "$hull" reserve tmix --kind board --member plain
expect 125 'pool tboards has nothing for a software machine' "$hull" reserve tboards --kind slot
expect 2 'usage' "$hull" reserve tmix --kind vm
conf pgpu '(pool "tmix") (hostname "pgpu") (command "/probe" "say" "ready" "sleep" "3")'
rm -f "$root/pgpu.out"
(cd / && exec timeout -k 2 30 "$hull_abs" run --lease "$named" -f "$root/pgpu.conf" > "$root/pgpu.out" 2>&1) &
pgpu=$!
tries=0
until grep -q '^ready$' "$root/pgpu.out" 2>/dev/null || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
expect 0 "^$named +tmix +1 +1 +- +-\$" "$hull" lease ls
wait "$pgpu" 2>/dev/null
# A run with no lease takes what fills first, and goes past gpu's holder.
conf pfill '(pool "tmix") (hostname "pfill") (command "/probe" "say" "ready" "sleep" "3")'
rm -f "$root/pfill.out"
(cd / && exec timeout -k 2 30 "$hull_abs" run -f "$root/pfill.conf" > "$root/pfill.out" 2>&1) &
pfill=$!
tries=0
until grep -q '^ready$' "$root/pfill.out" 2>/dev/null || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
expect 0 '^plain +slot +- +5 +running +pfill$' "$hull" pool ls tmix
wait "$pfill" 2>/dev/null
expect 0 '^plain +slot +- +5 +free +-$' "$hull" pool ls tmix
# What waits for a held entry by name stops nothing else of its pool, and
# gets it when it comes free, ahead of what asks for anything.
(cd / && exec timeout -k 2 30 "$hull_abs" reserve tmix --member gpu > "$root/pwait.out" 2> "$root/pwait.err") &
pwait=$!
tries=0
until grep -q 'waiting for a slot of pool tmix: gpu is held, place 1 in line' "$root/pwait.err" 2>/dev/null ||
	[ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
expect 0 '^tmix +3 +1 +1$' "$hull" pool ls
past=$(timeout 20 "$hull" reserve tmix --no-wait)
expect 0 "^plain +slot +- +5 +leased +$past\$" "$hull" pool ls tmix
more=$(timeout 20 "$hull" reserve tmix --no-wait)
expect 75 'no slot of pool tmix: 3 of 3 in use' "$hull" reserve tmix --no-wait
expect 0 '' "$hull" release "$named"
wait "$pwait"
cases=$((cases + 1))
waited=$(cat "$root/pwait.out")
printf '%s\n' "$waited" | grep -Eqx 'lease-[0-9a-f]{8}' ||
	fail "a lease waiting for an entry by name did not get it" "$waited $(cat "$root/pwait.err")"
expect 0 "^gpu +slot +- +-1 +leased +$waited\$" "$hull" pool ls tmix
# An entry a waiting request names is not there for one that came later,
# though it is free: gpu here, waited for along with plain, which is held.
expect 0 '' "$hull" release "$waited"
(cd / && exec timeout -k 2 30 "$hull_abs" reserve tmix --member gpu --member plain > "$root/pwait.out" 2> "$root/pwait.err") &
pwait=$!
tries=0
until grep -q 'waiting for a slot of pool tmix: plain is held, place 1 in line' "$root/pwait.err" 2>/dev/null ||
	[ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
expect 0 '^gpu +slot +- +-1 +free +-$' "$hull" pool ls tmix
expect 75 'no slot of pool tmix: 2 of 3 in use' "$hull" reserve tmix --no-wait
expect 0 '' "$hull" release "$past"
wait "$pwait"
waited=$(cat "$root/pwait.out")
expect 0 "^gpu +slot +- +-1 +leased +$waited\$" "$hull" pool ls tmix
expect 0 "^plain +slot +- +5 +leased +$waited\$" "$hull" pool ls tmix
# A named count holds the name and then what fills first; every lease and
# what it holds is read back by the next core, and a kept machine goes on
# counting against its pool there.
expect 0 '' "$hull" release "$more"
expect 0 '' "$hull" release "$waited"
both=$(timeout 20 "$hull" reserve tmix --member gpu --count 2)
expect 0 "^gpu +slot +- +-1 +leased +$both\$" "$hull" pool ls tmix
expect 0 "^plain +slot +- +5 +leased +$both\$" "$hull" pool ls tmix
other=$(timeout 20 "$hull" reserve tmix)
conf pkept '(pool "tcap") (hostname "pkept") (on_disconnect keep) (command "/probe" "say" "ready" "sleep" "30")'
rm -f "$root/pkept.out"
(cd / && exec timeout -k 2 30 "$hull_abs" run -f "$root/pkept.conf" > "$root/pkept.out" 2>&1) &
pkept=$!
tries=0
until grep -q '^ready$' "$root/pkept.out" 2>/dev/null || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
kill -KILL "$(head -1 "$XDG_RUNTIME_DIR/hull/core.lock")" 2> /dev/null
wait "$pkept" 2>/dev/null
expect 0 "^$both +tmix +2 +0 +- +-\$" "$hull" lease ls
expect 0 "^$other +tmix +1 +0 +- +-\$" "$hull" lease ls
expect 0 "^gpu +slot +- +-1 +leased +$both\$" "$hull" pool ls tmix
expect 0 '^tmix +3 +3 +0$' "$hull" pool ls
expect 0 '^tcap +1 +1 +0$' "$hull" pool ls
expect 75 'no slot of pool tcap: 1 of 1 in use' "$hull" run --no-wait -f "$root/pnext2.conf"
expect 0 '' "$hull" stop --timeout 1 pkept
expect 0 '' "$hull" release "$both"
expect 0 '' "$hull" release "$other"
# (by_name true): what asks for anything never gets it, though all else is
# held and it is free; a name does, and a lease is how. It lists last and
# counts in the pool, and not in what a request with no name is told of.
expect 0 '^lab +slot +- +by-name +free +-$' "$hull" pool ls tkept
cases=$((cases + 1))
[ "$(timeout 20 "$hull" pool ls tkept | awk 'NR > 1 { print $1 }' | tr '\n' ' ')" = "open lab " ] ||
	fail "an entry given by name is not last in the list" "$("$hull" pool ls tkept 2>&1)"
expect 0 '^tkept +3 +0 +0$' "$hull" pool ls
expect 125 'pool tkept has 2 slots, and the lease asks 3' "$hull" reserve tkept --count 3
two=$(timeout 20 "$hull" reserve tkept --count 2)
expect 0 '^lab +slot +- +by-name +free +-$' "$hull" pool ls tkept
expect 75 'no slot of pool tkept: 2 of 2 in use, and the lease does not wait' \
	"$hull" reserve tkept --no-wait
conf pkept2 '(pool "tkept") (hostname "pkept2") (command "/probe" "say" "ran")'
expect 75 'no slot of pool tkept: 2 of 2 in use, and the run does not wait' \
	"$hull" run --no-wait -f "$root/pkept2.conf"
lab=$(timeout 20 "$hull" reserve tkept --member lab --no-wait)
expect 0 "^lab +slot +- +by-name +leased +$lab\$" "$hull" pool ls tkept
expect 0 '^tkept +3 +3 +0$' "$hull" pool ls
expect 0 '^ran$' "$hull" run --lease "$lab" -f "$root/pkept2.conf"
expect 0 '' "$hull" release "$lab"
expect 0 '' "$hull" release "$two"
# A pool of nothing else: refused at once, naming the way in, not queued.
conf ponly '(pool "tonly") (hostname "ponly") (command "/probe" "say" "ran")'
expect 125 'pool tonly gives what this asks only by name' "$hull" run -f "$root/ponly.conf"
expect 125 'pool tonly gives what this asks only by name' "$hull" reserve tonly
only=$(timeout 20 "$hull" reserve tonly --member only)
expect 0 '^ran$' "$hull" run --lease "$only" -f "$root/ponly.conf"
expect 0 '' "$hull" release "$only"
conf pboth '(pool "tboth") (hostname "pboth") (command "/probe" "say" "ran")'
expect 125 'member both: \(by_name true\) is never filled, so it takes no priority' \
	"$hull" run -f "$root/pboth.conf"
conf pword '(pool "tword") (hostname "pword") (command "/probe" "say" "ran")'
expect 125 'member word: \(by_name maybe\) is true or left out' "$hull" run -f "$root/pword.conf"
# A lease with an end: said in lease ls, kept in its file; its machine told
# why on its stderr and ended 79, as one under a lease released is; the slot
# back after. One that ran out with no core about is gone from the next.
expect 2 'usage' "$hull" reserve tend --for soon
ending=$(timeout 20 "$hull" reserve tend --for 3s)
expect 0 "^$ending +tend +1 +0 +20[0-9-]+T[0-9:]+Z +-\$" "$hull" lease ls
cases=$((cases + 1))
grep -Eq '^until [1-9]' "$XDG_RUNTIME_DIR/hull/leases/$ending" ||
	fail "a lease's end was not in its file" "$(cat "$XDG_RUNTIME_DIR/hull/leases/$ending")"
conf pend '(pool "tend") (hostname "pend") (command "/probe" "say" "ready" "sleep" "25" "say" "never")'
expect 79 "lease $ending ended: its time ran out" "$hull" run --lease "$ending" -f "$root/pend.conf"
expect 0 '^tend +1 +0 +0$' "$hull" pool ls
held=$(timeout 20 "$hull" reserve tend)
rm -f "$root/pend.out"
(cd / && timeout -k 2 30 "$hull_abs" run --lease "$held" -f "$root/pend.conf" > "$root/pend.out" 2>&1; echo "status $?" >> "$root/pend.out") &
pend=$!
tries=0
until grep -q '^ready$' "$root/pend.out" 2>/dev/null || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
expect 0 '' "$hull" release "$held"
wait "$pend" 2>/dev/null
cases=$((cases + 1))
grep -q "lease $held ended: released" "$root/pend.out" && grep -q '^status 79$' "$root/pend.out" ||
	fail "a machine under a released lease was not told, or did not end 79" "$(cat "$root/pend.out")"
gone=$(timeout 20 "$hull" reserve tend --for 2s)
kill -KILL "$(head -1 "$XDG_RUNTIME_DIR/hull/core.lock")" 2> /dev/null
sleep 3
refute "$gone" "$hull" lease ls
cases=$((cases + 1))
[ ! -e "$XDG_RUNTIME_DIR/hull/leases/$gone" ] || fail "a lease past its end kept its file" ""
# A budget, of what plans declare: more than all of it, or nothing declared,
# cannot be held to it and is refused, 125. What a running machine spends is
# in test/qemu_test.sh: a chroot machine's memory wants a systemd scope.
conf phuge '(pool "tbudget") (hostname "phuge") (memory "2G") (cpus 1) (command "/probe" "say" "ran")'
conf pnone '(pool "tbudget") (hostname "pnone") (command "/probe" "say" "ran")'
expect 125 'pool tbudget.s budget is less than the machine declares' "$hull" run -f "$root/phuge.conf"
expect 125 'the machine needs its \(memory ...\) and \(cpus ...\)' "$hull" run -f "$root/pnone.conf"
# The host's own memory, (spare ...), the pool otherwise the limit of nothing:
# a run the host has room for goes; where the host has not what is to be
# spared now, 75, or a wait that says so; more than the host ever has, or a
# run that does not say what it takes, is refused.
conf pspare '(pool "tspare") (hostname "pspare") (memory "16M") (command "/probe" "say" "ran")'
conf pfull '(pool "tfull") (hostname "pfull") (memory "16M") (command "/probe" "say" "ran")'
conf pnever '(pool "thuge") (hostname "pnever") (memory "16M") (command "/probe" "say" "ran")'
conf punsaid '(pool "tspare") (hostname "punsaid") (command "/probe" "say" "ran")'
expect 75 'no slot of pool tfull: the host has [0-9]+M of memory to give, [0-9]+M of it to spare, and this asks 16M' \
	"$hull" run --no-wait -f "$root/pfull.conf"
expect 75 'waiting for a slot of pool tfull: the host has' "$hull" run --wait 1s -f "$root/pfull.conf"
expect 125 "the host's whole memory, [0-9]+M, is less than the machine's 16M with pool thuge's" "$hull" run -f "$root/pnever.conf"
expect 125 'pool tspare keeps memory of the host to spare: the machine needs its \(memory' "$hull" run -f "$root/punsaid.conf"
# Past its pool: what stops it then, if anything, is this host's cgroup.
refute 'no slot of pool|the host has|keeps memory' "$hull" run --no-wait -f "$root/pspare.conf"
# --json: the same records as an array, read back by a JSON parser.
jsoned=$(timeout 20 "$hull" reserve tmix --member gpu --for 1h)
cases=$((cases + 1))
python3 -I -c '
import json, sys
pools, members, leases = (json.loads(sys.argv[i]) for i in (1, 2, 3))
tmix = [p for p in pools if p["pool"] == "tmix"][0]
assert tmix == {"pool": "tmix", "capacity": 3, "held": 1, "waiting": 0}, tmix
assert [m["member"] for m in members] == ["plain", "gpu"], members
assert members[0] == {"member": "plain", "kind": "slot", "priority": 5, "state": "free", "holder": None, "arch": None}, members
assert members[1]["priority"] == -1 and members[1]["state"] == "leased" and members[1]["holder"] == sys.argv[4], members
mine = [l for l in leases if l["id"] == sys.argv[4]][0]
assert mine["count"] == 1 and mine["machines"] == 0 and mine["ends"].endswith("Z"), mine
kept = json.loads(sys.argv[5])
assert kept[-1]["priority"] == "by-name", kept
' "$("$hull" pool ls --json)" "$("$hull" pool ls tmix --json)" "$("$hull" lease ls --json)" "$jsoned" \
	"$("$hull" pool ls tkept --json)" 2>&1 || fail "--json is not the same records" ""
expect 0 '' "$hull" release "$jsoned"
expect 2 'usage' "$hull" lease ls tmix
expect 0 '^\[\]$' "$hull" lease ls --json
# A machine the pool has nothing for is refused, not left to wait or to
# take a slot from what the pool is for; nor is a file that cannot be meant.
conf pnoboard '(pool "tboards") (hostname "pnoboard") (command "/probe" "say" "ran")'
expect 125 'pool tboards has nothing for a ns machine' "$hull" run -f "$root/pnoboard.conf"
expect 0 '^tboards +1 +0 +0$' "$hull" pool ls
conf pbad '(pool "tbad") (hostname "pbad") (command "/probe" "say" "ran")'
expect 125 'member x: \(priority soon\) is not a number' "$hull" run -f "$root/pbad.conf"
rm -f "$root/home/.config/hull/pools.conf"
# cpus and memory: a systemd scope the init is moved into before its
# workload, asked of the manager by busctl. Faked here, with a core of its
# own so that it sees the fake on its PATH: what it is asked, a manager
# that refuses, and one that says yes and never moves the init, which is
# refused rather than run unlimited. Measured for real where a manager
# answers on the user's bus.
conf limited '(cpus 2) (memory "64M") (processes 50) (cpu_weight 10) (command "/probe" "read" "/proc/self/cgroup")'
expect 0 'cpus: native: a systemd scope.s CPUQuota, N CPUs. time a second, or a delegated cgroup.s cpu\.max' \
	"$hull" plan --explain -f "$root/limited.conf"
expect 0 'memory: native: a ceiling, a systemd scope.s MemoryMax' \
	"$hull" plan --explain -f "$root/limited.conf"
rm -rf "${root:?}/limrun" "${root:?}/limtools"
mkdir -p "$root/limrun" "$root/limtools"
chmod 700 "$root/limrun"
printf '#!/bin/sh\necho "Failed to connect to bus: No such file or directory" >&2\nexit 1\n' \
	> "$root/limtools/busctl"
chmod +x "$root/limtools/busctl"
limit=20
expect 125 'cpus, memory, processes and cpu_weight are a systemd scope.s, and the user.s manager gave none: Failed to connect to bus.*hull doctor' \
	env PATH="$root/limtools:$PATH" XDG_RUNTIME_DIR="$root/limrun" "$hull" run -f "$root/limited.conf"
printf '#!/bin/sh\nprintf "%%s\\n" "$*" > "%s/busctl.args"\necho "o \\"/org/freedesktop/systemd1/job/1\\""\n' \
	"$root" > "$root/limtools/busctl"
limit=20
expect 125 'cpus and memory: the scope hull-[0-9]+\.scope did not take the machine.s init in 5 s' \
	env PATH="$root/limtools:$PATH" XDG_RUNTIME_DIR="$root/limrun" "$hull" run -f "$root/limited.conf"
cases=$((cases + 1))
grep -Eq '^--user call org\.freedesktop\.systemd1 /org/freedesktop/systemd1 org\.freedesktop\.systemd1\.Manager StartTransientUnit ssa\(sv\)a\(sa\(sv\)\) hull-[0-9]+\.scope fail 6 PIDs au 1 [0-9]+ CPUQuotaPerSecUSec t 2000000 MemoryMax t 67108864 MemorySwapMax t 0 CPUWeight t 10 TasksMax t 50 0$' \
	"$root/busctl.args" 2>/dev/null ||
	fail "cpus and memory: the manager asked for something else" "$(cat "$root/busctl.args" 2>&1)"
# The probe reads a file's first line, which is the unified hierarchy's
# only where no v1 controller is mounted beside it.
if busctl --user status > /dev/null 2>&1 && [ "$(wc -l < /proc/self/cgroup)" = 1 ]; then
	from_root 0 '^read=0::/.*hull-[0-9]+\.scope$' -f "$root/limited.conf"
else
	printf 'cli: cpus and memory not measured for real: no systemd manager on the user.s bus, or cgroup v1 beside v2\n' >&2
fi
sleep 2
rm -rf "${root:?}/limrun" "${root:?}/limtools" "${root:?}/busctl.args"

devconf() { # NAME ENTRIES...: a machine of devroot, whose tree has a /dev
	name=$1
	shift
	printf '(machine (source "dir:./devroot") (backend chroot) %s)\n' "$*" > "$root/$name.conf"
}
# (devices ...): the host's nodes bound into the machine's /dev, found
# when it starts. /dev/net/tun is a device every user may open, and read
# with no interface attached says EBADFD, which a plain file cannot; and
# /dev/char/10:200 a link to it, as /dev/serial/by-id is to a port.
devconf devnode '(devices (node "/dev/net/tun")) (command "/probe" "read" "/dev/net/tun" "kind" "/dev/net/tun")'
expect 0 'devices.node: native: the host.s node, bound into /dev' \
	"$hull" plan --explain -f "$root/devnode.conf"
# Its device docker's --device, its dir in place docker's too since
# 2026-10-31.
expect 0 'devices.node: native: the host.s node by --device' \
	"$hull" plan --explain -f "$root/devnode.conf" --backend docker
expect 1 'devices.node: rejected: a host.s device node has no device of a guest.s to be' \
	"$hull" plan -f "$root/devnode.conf" --backend vm
conf devserial '(devices (serial "/dev/ttyS0") (parallel "/dev/parport0") (usb (device (vendor "0403") (product "6001")))) (command "/probe")'
expect 0 'devices.serial: native: an ISA serial port' \
	"$hull" plan --explain -f "$root/devserial.conf" --backend vm
# What may not work is said where it is planned and run, without asking:
# a vm's USB and parallel port are qemu's, their timing not the host's.
expect 0 'devices.usb: emulated: usb-host on the guest.s xHCI, every transfer re-issued by qemu.*chroot is the host.s own timing$' \
	"$hull" plan -f "$root/devserial.conf" --backend vm
expect 0 'devices.parallel: emulated: .*a bit-banged device, a JTAG cable, may not work; chroot reaches ppdev directly$' \
	"$hull" plan -f "$root/devserial.conf" --backend emu
cases=$((cases + 1))
"$hull" plan -f "$root/devnode.conf" 2>&1 | grep -q 'devices' &&
	fail "chroot's devices, the host's own timing, warned of" "$("$hull" plan -f "$root/devnode.conf" 2>&1)"
conf devbare '(devices (node "/dev/net/tun")) (command "/probe")'
if [ -r /dev/net/tun ] && [ -w /dev/net/tun ]; then
	from_root 0 '^read=File descriptor in bad state$' -f "$root/devnode.conf"
	from_root 0 '^kind=chr 10:200$' -f "$root/devnode.conf"
	if [ -L /dev/char/10:200 ]; then
		devconf devlink '(devices (node "/dev/char/10:200")) (command "/probe" "read" "/dev/char/10:200" "kind" "/dev/char/10:200")'
		from_root 0 '^read=File descriptor in bad state$' -f "$root/devlink.conf"
		from_root 0 '^kind=lnk$' -f "$root/devlink.conf"
	fi
	# One machine's at a time: a port named (serial ...) is held while its
	# machine runs, a second refused, and given once the first is gone;
	# the same node as (node ...) is shared.
	devconf devheld '(hostname "held") (devices (serial "/dev/net/tun")) (command "/probe" "say" "holding" "sleep" "4")'
	devconf devsecond '(hostname "second") (devices (serial "/dev/net/tun")) (command "/probe" "say" "second")'
	devconf devshared '(hostname "shared") (devices (node "/dev/net/tun")) (command "/probe" "say" "shared")'
	(cd / && timeout 20 "$whole_hull" run -f "$root/devheld.conf" > "$root/devheld.out" 2>&1 &)
	tries=0
	until grep -q '^holding$' "$root/devheld.out" 2>/dev/null || [ "$tries" -ge 40 ]; do
		tries=$((tries + 1))
		sleep 0.25
	done
	from_root 125 '/dev/net/tun is another running machine.s: a USB device, serial or parallel port is one machine.s at a time' \
		-f "$root/devsecond.conf"
	from_root 0 '^shared$' -f "$root/devshared.conf"
	tries=0
	until ! "$hull" ps 2>/dev/null | grep -q '^held ' || [ "$tries" -ge 40 ]; do
		tries=$((tries + 1))
		sleep 0.25
	done
	from_root 0 '^second$' -f "$root/devsecond.conf"
	rm -f "$root/devheld.out"
	# Refused, not dropped, where the tree has no /dev to bind them into.
	from_root 125 '\(devices \.\.\.\) are bound into the machine.s /dev, and its tree has no /dev' \
		-f "$root/devbare.conf"
fi
conf devfile "(devices (node \"$root/devnode.conf\")) (command \"/probe\")"
from_root 125 'devnode.conf is not a device under /dev' -f "$root/devfile.conf"
conf devnone '(devices (serial "/dev/hull-none")) (command "/probe")'
from_root 125 '/dev/hull-none: No such file or directory' -f "$root/devnone.conf"
if [ "$(id -u)" != 0 ] && [ -e /dev/ttyS0 ] && [ ! -w /dev/ttyS0 ]; then
	conf devlocked '(devices (serial "/dev/ttyS0")) (command "/probe")'
	from_root 125 '/dev/ttyS0 is root:[a-z]+ [0-7]+, which the user may not read and write' \
		-f "$root/devlocked.conf"
fi
# PCI by VFIO: planned on every engine; a device of the host's own bound
# to its host driver refused, naming it, as nothing here is vfio-pci's.
conf devpci '(devices (pci "0000:00:00.0")) (command "/probe")'
expect 0 'devices.pci: native: its VFIO group.s node and /dev/vfio/vfio bound in' \
	"$hull" plan --explain -f "$root/devpci.conf"
expect 0 'devices.pci: native: vfio-pci: the device itself' \
	"$hull" plan --explain -f "$root/devpci.conf" --backend vm
bound_pci=
for d in /sys/bus/pci/devices/*; do
	driver=$(readlink "$d/driver" 2>/dev/null) || continue
	[ "${driver##*/}" != vfio-pci ] && [ -L "$d/iommu_group" ] && { bound_pci=${d##*/}; break; }
done < /dev/null
if [ -n "$bound_pci" ]; then
	devconf devpcibound "(devices (pci \"$bound_pci\")) (command \"/probe\")"
	from_root 125 "PCI device $bound_pci is bound to ${driver##*/}, not vfio-pci" -f "$root/devpcibound.conf"
fi
conf devpcinone '(devices (pci "00ff:ff:1f.7")) (command "/probe")'
from_root 125 'no PCI device 00ff:ff:1f.7 is on the host' -f "$root/devpcinone.conf"
conf devusb '(devices (usb (device (vendor "ffff") (product "fffe")))) (command "/probe")'
from_root 125 'no USB device ffff:fffe is plugged in' -f "$root/devusb.conf"
# A USB device of the host's that only root, or a group, may write.
locked_usb=
for d in /sys/bus/usb/devices/[0-9]*; do
	case $d in *:*) continue ;; esac
	[ -r "$d/busnum" ] && [ -r "$d/devnum" ] || continue
	n=$(printf '/dev/bus/usb/%03d/%03d' "$(cat "$d/busnum")" "$(cat "$d/devnum")")
	if [ -e "$n" ] && [ ! -w "$n" ]; then
		locked_usb=${d##*/}
		break
	fi
done < /dev/null
if [ -n "$locked_usb" ] && [ "$(id -u)" != 0 ]; then
	conf devusblocked "(devices (usb (device (port \"$locked_usb\")))) (command \"/probe\")"
	from_root 125 '/dev/bus/usb/[0-9]+/[0-9]+ is root:[a-z]+ [0-7]+, which the user may not read and write' \
		-f "$root/devusblocked.conf"
fi

# (network bridge): a veth on a host bridge, which only root may put
# there, so only a core run as root takes it; as this user, refused. The
# root case runs as root in a user namespace of its own, `unshare -rmn`,
# whose network is its own too, so hull0, its masquerade and forwarding
# are made there and not on the host: two machines on hull's own bridge,
# each at 172.30.x.y for its 127.107.x.y, one dialling the other's port
# and both the gateway; the bridge, its nft table and forwarding left as
# docker leaves docker0; a port of a machine on hull0 reached from its
# 127.107 address, pasta splicing it to the machine's bridge address; a
# machine on a bridge of its owner's naming, up and unaddressed; one
# naming none refused; and ports on a named bridge refused, the machine's
# address there being its own.
conf bridged '(mutable overlay) (network bridge) (command "/probe" "say" "never")'
# As the user, root's to give: root mode's token named at plan time
# (section 7), hull run as root taking it for itself, as below.
from_root 125 'network\.bridge: rejected: .*root mode.s hull-root \(--accept root:sha256:[0-9a-f]{64} honours it\)' -f "$root/bridged.conf"
bridge_at() { # ID: the address hull's bridge gives it, from its 127.107 one
	python3 -c '
import sys
h = 2166136261
for b in sys.argv[1].encode():
	h = ((h ^ b) * 16777619) & 0xffffffff
h %= 256 * 254
print("172.30.%d.%d" % (h // 254, h % 254 + 1))' "$1"
}
bdb_at=$(bridge_at bdb)
printf '(machines (bweb %s) (bdb %s))\n' \
	"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (network bridge) (command \"/probe\" \"addr\" \"eth0\" \"sleep\" \"1\" \"dial\" \"$bdb_at\" \"80\" \"dial\" \"172.31.0.1\" \"9\" \"dial\" \"10.200.0.1\" \"8081\" \"read\" \"/etc/resolv.conf\" \"dns\" \"anything.example\" \"dnstcp\" \"anything.example\")" \
	"(source \"dir:./rootfs\") (backend chroot) (mutable overlay) (network bridge) (command \"/probe\" \"addr\" \"eth0\" \"serve\" \"tcp\" \"80\")" \
	> "$root/bridge2.conf"
printf '(machine (source "dir:./rootfs") (backend chroot) (network bridge) (bridge "brtest") (command "/probe" "addr" "eth0"))\n' \
	> "$root/brnamed.conf"
printf '(machine (source "dir:./rootfs") (backend chroot) (network bridge) (bridge "nosuch") (command "/probe"))\n' \
	> "$root/brnone.conf"
printf '(machine (source "dir:./rootfs") (backend chroot) (network bridge) (bridge "brtest") (ports (port (host 8080) (guest 80))) (command "/probe"))\n' \
	> "$root/brports.conf"
bport_at=$(python3 -c '
import sys
h = 2166136261
for b in sys.argv[1].encode():
	h = ((h ^ b) * 16777619) & 0xffffffff
h %= 256 * 254
print("127.107.%d.%d" % (h // 254, h % 254 + 1))' bport)
# The image's sshd, the probe standing in for it, on hull0: reached from
# the machine's 127.107 address at its port, as under NAT.
mkdir -p "$root/brssh/run" "$root/brssh/proc" "$root/brssh/usr/sbin"
cp "$root/rootfs/probe" "$root/brssh/probe"
cp "$root/rootfs/probe" "$root/brssh/usr/sbin/sshd"
printf '(machine (source "dir:./brssh") (backend chroot) (hostname "bsshd") (network bridge) (ssh true) (command "/probe" "sleep" "8"))\n' \
	> "$root/brsshd.conf"
printf '(machine (source "dir:./rootfs") (backend chroot) (hostname "bport") (network bridge) (ports (port (host 18096) (guest 80))) (command "/probe" "serve" "tcp" "80"))\n' \
	> "$root/brserve.conf"
# A resolver of the test's own on the namespace's loopback, which is all a
# host with systemd-resolved gives: hull0's relay is what reaches it. It
# answers every question with one A, 192.0.2.7, over UDP and over TCP.
printf 'nameserver 127.0.0.53\n' > "$root/relay-resolv.conf"
cat > "$root/fakedns.py" <<'PY'
import socket, sys, threading
def answer(q):
    end = 12
    while q[end] != 0:
        end += 1 + q[end]
    end += 5
    r = q[:2] + b"\x81\x80" + q[4:6] + b"\x00\x01\x00\x00\x00\x00" + q[12:end]
    return r + b"\xc0\x0c\x00\x01\x00\x01\x00\x00\x00\x05\x00\x04" + bytes([192, 0, 2, 7])
def stream(c):
    c.settimeout(10)
    try:
        while True:
            n = c.recv(2, socket.MSG_WAITALL)
            if len(n) < 2:
                break
            q = c.recv(int.from_bytes(n, "big"), socket.MSG_WAITALL)
            r = answer(q)
            c.sendall(len(r).to_bytes(2, "big") + r)
    except OSError:
        pass
    c.close()
def tcp():
    t = socket.socket()
    t.bind(("127.0.0.53", 53))
    t.listen(4)
    while True:
        c, _ = t.accept()
        threading.Thread(target=stream, args=(c,), daemon=True).start()
threading.Thread(target=tcp, daemon=True).start()
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.bind(("127.0.0.53", 53))
s.settimeout(float(sys.argv[1]))
while True:
    try:
        q, a = s.recvfrom(4096)
    except socket.timeout:
        break
    s.sendto(answer(q), a)
PY
rm -rf "${root:?}/brrun"
mkdir -p "$root/brrun"
chmod 700 "$root/brrun"
cases=$((cases + 1))
bridge_out=$(timeout 120 unshare -rmn --kill-child sh -c '
export XDG_RUNTIME_DIR="$2/brrun" HULL_CORE_IDLE=1
ip=$(command -v ip || echo /usr/sbin/ip)
[ -x "$ip" ] || ip=/sbin/ip
mount --bind "$2/relay-resolv.conf" /etc/resolv.conf
# Before the resolver: a bind to 127.0.0.53 while lo is down is taken but
# its address not kept, so it answered from 127.0.0.1 and the relay, which
# had asked 127.0.0.53, never saw it: 1 run of 24 on a busy host.
"$ip" link set lo up
timeout 100 python3 "$2/fakedns.py" 90 &
# Beyond the bridge, reached only by the route out through the gateway
# that the machine is given: an address of this namespace, a listener.
"$ip" addr add 10.200.0.1/32 dev lo
timeout 60 python3 -c "
import socket
s = socket.socket()
s.bind((\"10.200.0.1\", 8081))
s.listen(1)
s.settimeout(50)
c, _ = s.accept()
c.sendall(b\"hello from beyond the bridge\\n\")
c.close()
" &
cd /
echo "== pair"; timeout 40 "$1" run -f "$2/bridge2.conf" 2>&1
echo "== bridge"; "$ip" -br addr show hull0; "$ip" -br link show hull0
echo "== nft"; /usr/sbin/nft list table ip hull 2>&1 | grep masquerade
echo "== forward=$(cat /proc/sys/net/ipv4/ip_forward)"
"$ip" link add brtest type bridge && "$ip" link set brtest up
echo "== served"
(timeout 30 "$1" run -f "$2/brserve.conf" > "$2/brserve.out" 2>&1 &)
timeout 25 python3 -c "
import socket, sys, time
deadline = time.time() + 20
while time.time() < deadline:
    try:
        s = socket.create_connection((sys.argv[1], 18096), 2)
        # It answers once, and on a busy host later than two seconds.
        s.settimeout(15)
        s.sendall(b\"hello\\n\")
        reply = s.recv(100).decode().strip()
        # The forwarder takes a connection before the machine listens,
        # and closes it empty: not an answer, so go round again.
        if reply:
            print(\"bridged port:\", reply)
            break
    except OSError:
        pass
    time.sleep(0.2)
" "$3"
sleep 1
cat "$2/brserve.out"
echo "== sshd"
# The relay of another core, held for the whole case: this one is a second
# core on hull0, and a core keeps those sockets for life, so its start met
# EADDRINUSE whenever the first had not yet gone idle.
timeout 50 python3 -c "
import socket, time
held = []
for kind in (socket.SOCK_DGRAM, socket.SOCK_STREAM):
    s = socket.socket(socket.AF_INET, kind)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
    s.bind((\"172.31.0.1\", 53))
    held.append(s)
time.sleep(45)
" &
holder=$!
sleep 1
mkdir -p "$2/brrun/shm" && mount -t tmpfs none "$2/brrun/shm" && chmod 700 "$2/brrun/shm"
(XDG_RUNTIME_DIR="$2/brrun/shm" timeout 60 "$1" run -f "$2/brsshd.conf" > "$2/brsshd.out" 2>&1 &)
tries=0
until XDG_RUNTIME_DIR="$2/brrun/shm" "$1" ps 2>/dev/null | grep -q "^bsshd .*running" || [ "$tries" -ge 200 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
XDG_RUNTIME_DIR="$2/brrun/shm" timeout 10 "$1" proxy-ssh bsshd < /dev/null 2>&1 | head -1
# After 2 of 5 runs read `no such machine` here with this hidden: a start
# that failed and a wait that ran out looked the same.
echo "== sshd waited $tries"; grep -v -e ": emulated: " -e ": accepted: " "$2/brsshd.out" | tail -3
XDG_RUNTIME_DIR="$2/brrun/shm" timeout 10 "$1" kill -s KILL bsshd > /dev/null 2>&1
kill "$holder" 2> /dev/null
echo "== named"; timeout 30 "$1" run -f "$2/brnamed.conf" 2>&1
echo "== none"; timeout 30 "$1" run -f "$2/brnone.conf" 2>&1
echo "== ports"; timeout 30 "$1" run -f "$2/brports.conf" 2>&1
' sh "$hull_abs" "$root" "$bport_at" 2>&1)
rm -rf "${root:?}/brrun"
bweb_at=$(bridge_at bweb)
printf '%s\n' "$bridge_out" | grep -q "^bweb *| addr=eth0 $(printf '%s' "$bweb_at" | sed 's/\./\\./g')/15 up\$" &&
	printf '%s\n' "$bridge_out" | grep -q "^bdb *| addr=eth0 $(printf '%s' "$bdb_at" | sed 's/\./\\./g')/15 up\$" &&
	printf '%s\n' "$bridge_out" | grep -q "^bweb *| dial $(printf '%s' "$bdb_at" | sed 's/\./\\./g'):80=hello from the machine\$" &&
	printf '%s\n' "$bridge_out" | grep -q '^bweb *| dial 172\.31\.0\.1:9=Connection refused$' &&
	printf '%s\n' "$bridge_out" | grep -q '^bweb *| dial 10\.200\.0\.1:8081=hello from beyond the bridge$' &&
	printf '%s\n' "$bridge_out" | grep -q '^bweb *| read=nameserver 172\.31\.0\.1$' &&
	printf '%s\n' "$bridge_out" | grep -q '^bweb *| dns=anything\.example 192\.0\.2\.7$' &&
	printf '%s\n' "$bridge_out" | grep -q '^bweb *| dnstcp=anything\.example 192\.0\.2\.7$' &&
	printf '%s\n' "$bridge_out" | grep -Eq '^hull0 +UP +172\.31\.0\.1/15' &&
	printf '%s\n' "$bridge_out" | grep -Eq '^hull0 .* 02:68:75:6c:6c:00 ' &&
	printf '%s\n' "$bridge_out" | grep -q 'ip saddr 172\.30\.0\.0/15 oifname != "hull0" masquerade' &&
	printf '%s\n' "$bridge_out" | grep -q '^== forward=1$' ||
	fail "machines on hull's own bridge, as root, were not addressed, reached, NATed and named" "$bridge_out"
cases=$((cases + 1))
printf '%s\n' "$bridge_out" | grep -q '^addr=eth0 none/0 up$' &&
	printf '%s\n' "$bridge_out" | grep -q '(bridge NAME) names no interface on the host' &&
	printf '%s\n' "$bridge_out" | grep -q 'ports on a bridge (bridge NAME) names are not forwarded' ||
	fail "a named bridge, a missing one, or ports on a named bridge were not as said" "$bridge_out"
cases=$((cases + 1))
printf '%s\n' "$bridge_out" | grep -q '^bridged port: hello from the machine$' &&
	printf '%s\n' "$bridge_out" | grep -q '^served=hello$' ||
	fail "a port of a machine on hull0 was not reached at its 127.107 address" "$bridge_out"
cases=$((cases + 1))
printf '%s\n' "$bridge_out" | grep -A1 '^== sshd$' | grep -q '^SSH-2\.0-hull-stub' ||
	fail "an sshd on hull0 was not reached at the machine's 127.107 address" "$bridge_out"
conf brdocker '(mutable overlay) (network bridge) (bridge "mynet") (command "/probe")'
expect 0 'machine on docker \(ns\): ok' "$hull" plan -f "$root/brdocker.conf" --backend docker
expect 1 'network\.bridge: rejected: .*whose tap goes with qemu \(--accept root:sha256:[0-9a-f]{64} honours it\)' "$hull" plan -f "$root/brdocker.conf" --backend vm
kill "$host_listener" 2>/dev/null
wait "$host_listener" 2>/dev/null
printf '(machine (source "dir:./rootfs") (backend vm) (network host) (command "/probe"))\n' \
	> "$root/vmhost.conf"
expect 1 'network\.host: rejected: a vm shares no network namespace with the host' \
	"$hull" plan -f "$root/vmhost.conf"
printf '%s\n' '(machines (alpha (source "dir:./rootfs") (backend chroot) (command "/probe" "host")))' \
	> "$root/pair.conf"
from_root 0 '^host=alpha$' -f "$root/pair.conf" alpha
from_root 125 'no such machine in \(machines \.\.\.\)' -f "$root/pair.conf" omega
# With no name, every machine of the file at once, a line at a time
# behind its name, the names padded to the longest.
m='(source "dir:./rootfs") (backend chroot)'
printf '(machines (alpha %s (command "/probe" "host")) (beta %s (command "/probe" "host" "err" "to stderr")) (gamma %s (command "/probe" "bare" "unended")))\n' \
	"$m" "$m" "$m" > "$root/whole.conf"
from_root 0 '^alpha \| host=alpha$' -f "$root/whole.conf"
from_root 0 '^beta  \| host=beta$' -f "$root/whole.conf"
from_root 0 '^beta  \| to stderr$' -f "$root/whole.conf"
# The machine's stderr is hull's stderr, not mixed into its stdout.
refute 'to stderr' sh -c 'cd / && exec "$0" run -f "$1" 2>/dev/null' "$hull_abs" "$root/whole.conf"
# A last line with no newline is not lost when its machine ends.
from_root 0 '^gamma \| unended$' -f "$root/whole.conf"
# The first to fail ends the run with its status, and stops the rest
# rather than leaving them to run out.
printf '(machines (quitter %s (command "/probe" "sleep" "1" "exit" "3")) (sleeper %s (command "/probe" "sleep" "60" "say" "woke")))\n' \
	"$m" "$m" > "$root/quit.conf"
limit=20
from_root 3 '' -f "$root/quit.conf"
refute 'woke' sh -c 'cd / && exec "$0" run -f "$1"' "$hull_abs" "$root/quit.conf"
# One the file cannot run starts none of it.
printf '(machines (alpha %s (command "/probe" "host")) (omega (source "dir:./rootfs") (backend vm) (network host) (command "/probe")))\n' \
	"$m" > "$root/refused.conf"
from_root 125 'omega on qemu \(vm\): not run: the plan is rejected' -f "$root/refused.conf"
refute 'host=alpha' sh -c 'cd / && exec "$0" run -f "$1"' "$hull_abs" "$root/refused.conf"
from_root 125 'run takes one backend' -f "$root/pair.conf" --backend ns,vm alpha

# And the core leaves once nothing needs it.
cases=$((cases + 1))
tries=0
while [ -S "$XDG_RUNTIME_DIR/hull/core.sock" ] && [ "$tries" -lt 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
[ ! -S "$XDG_RUNTIME_DIR/hull/core.sock" ] || fail "the core did not leave when idle" ""
# And not before its second after its last client: five cores of a
# directory of their own, each left by a client 0.7 s after its hello. An
# idle clock of whole seconds starts at the second of the hello, so once a
# tick falls before the client leaves, the core leaves with it.
cases=$((cases + 1))
mkdir -p "$root/idle"
chmod 700 "$root/idle"
lived=$(timeout 60 python3 -c '
import os, socket, struct, subprocess, sys, time
run = sys.argv[2]
env = dict(os.environ, XDG_RUNTIME_DIR=run, HULL_CORE_IDLE="1")
for _ in range(5):
	core = subprocess.Popen([sys.argv[1], "core"], env=env, cwd="/",
	                        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
	s = socket.socket(socket.AF_UNIX)
	s.settimeout(5)
	for _ in range(100):
		try:
			d = os.open(run + "/hull", os.O_PATH)
			s.connect("/proc/self/fd/%d/core.sock" % d)
			break
		except OSError:
			time.sleep(0.05)
	m = b"(5:hello(2:ch1:0)(5:proto1:1))"
	s.sendall(struct.pack(">I", len(m)) + m)
	s.recv(4096)
	time.sleep(0.7)
	s.close()
	left = time.monotonic()
	core.wait(timeout=10)
	print("%d" % ((time.monotonic() - left) * 1000))
' "$hull_abs" "$root/idle" 2>&1)
[ "$(printf '%s\n' "$lived" | awk '$1 >= 900 && $1 < 5000' | wc -l)" = 5 ] ||
	fail "an idle core did not live its second after its last client, or lived past it" "$lived"

# What a core that went kept for the next, which `hull ps` starts, though
# it starts none otherwise. No daemon answers here, so a docker machine is
# left for a later core; a file no core wrote, one whose name is not its
# machine's, and one whose state is not its engine's are forgotten.
# core.log says which.
kept=$XDG_RUNTIME_DIR/hull/machines
printf 'not a kept machine' > "$kept/junk"
printf '(4:kept(7:machine5:other)(6:engine6:docker)(5:class2:ns)(5:state2:ab))' > "$kept/named"
printf '(4:kept(7:machine6:chroot)(6:engine6:chroot)(5:class2:ns)(5:state1:x))' > "$kept/chroot"
printf '(4:kept(7:machine6:docker)(6:engine6:docker)(5:class2:ns)(5:state4:abcd))' > "$kept/docker"
printf '(4:kept' > "$kept/half.new"
expect 0 '^ID ' "$hull" ps
cases=$((cases + 1))
said=$(cat "$XDG_RUNTIME_DIR/hull/core.log")
printf '%s\n' "$said" | grep -q '^hull core: machine junk is forgotten: it is not what a core writes$' &&
	printf '%s\n' "$said" | grep -q '^hull core: machine named is forgotten: it is not what a core writes$' &&
	printf '%s\n' "$said" | grep -q '^hull core: machine chroot is forgotten: the state is not this engine.s$' &&
	printf '%s\n' "$said" | grep -q '^hull core: machine docker is left for the next core: the Docker daemon at .* cannot be reached$' &&
	[ "$(ls "$kept")" = docker ] ||
	fail "the kept machines were not read as they are" "$(ls "$kept"); core.log: $said"
rm -f "$kept/docker"
tries=0
while [ -S "$XDG_RUNTIME_DIR/hull/core.sock" ] && [ "$tries" -lt 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done

# Secrets (J.3), resolved by the frontend and written by the core, on a
# tmpfs: so a core of their own, in a runtime directory under /dev/shm,
# removed at the end. In this suite's runtime directory, when it is not a
# tmpfs, the run is refused; where $BUILD_DIR is one, that is said rather
# than tried.
conf nosecret '(command "/probe" "say" "ran")' '(secrets (pw (source "file:pw.txt")))'
printf 'from a file\n' > "$root/pw.txt"
case $(findmnt -no FSTYPE --target "$XDG_RUNTIME_DIR") in
tmpfs | ramfs)
	printf 'cli: not tried, as %s is in memory: a runtime directory that is not refuses secrets\n' \
		"$XDG_RUNTIME_DIR" ;;
*)
	from_root 125 'secrets are kept in memory only' -f "$root/nosecret.conf" ;;
esac
shm=$(mktemp -d /dev/shm/hull-cli-test.XXXXXX)
trap 'rm -rf "${shm:?}"' EXIT
mkdir -p "$root/secret/run" "$root/secret/proc"
cp "$root/rootfs/probe" "$root/secret/probe"
head -c 70000 /dev/zero > "$root/big.bin"
secret_conf() { # NAME COMMAND SECRETS: a machine of the secret dir
	printf '(machine (source "dir:./secret") (backend chroot) (hostname "sec") (command %s) (secrets %s))\n' \
		"$2" "$3" > "$root/$1.conf"
}
secret_run() { # STATUS PATTERN CONF: hull run of CONF in the shm core
	expect "$1" "$2" env XDG_RUNTIME_DIR="$shm" sh -c 'cd / && exec "$0" run -f "$1"' \
		"$hull_abs" "$root/$3.conf"
}
if [ "$(findmnt -no FSTYPE --target "$shm")" != tmpfs ]; then
	cases=$((cases + 1))
	fail "/dev/shm is not a tmpfs, so secrets cannot be tried" "$(findmnt --target "$shm")"
fi
# A stale directory, as a core that died leaves, is gone once a core
# starts.
mkdir -p "$shm/hull/secrets/ghost"
printf 'old\n' > "$shm/hull/secrets/ghost/key"
secret_conf shown '"/probe" "list" "/run/hull/secrets" "read" "/run/hull/secrets/pw" "read" "/run/hull/secrets/made" "owner" "/run/hull/secrets/pw" "env" "made" "write" "/run/hull/secrets/new"' \
	'(pw (source "file:pw.txt")) (made (source "exec:printf made; echo to the terminal >&2") (expose env))'
secret_run 0 '^list= made pw$' shown
secret_run 0 '^read=from a file$' shown
# made has no newline, so the read runs into the owner's line.
secret_run 0 '^read=madeowner=0:0 0400$' shown
secret_run 0 '^made=made$' shown
secret_run 0 '^write=Read-only file system$' shown
secret_run 0 '^to the terminal$' shown
secret_run 0 '^hull: warning: secret made is in the machine.s environment' shown
cases=$((cases + 1))
left=$(ls -A "$shm/hull/secrets")
[ -z "$left" ] || fail "secrets were left after their machine, or a stale one kept" "$left"
# What cannot be had is the run refused, before anything runs.
secret_conf failing '"/probe" "say" "ran"' '(bad (source "exec:exit 3"))'
secret_run 125 'secret bad: /bin/sh exited 3' failing
refute '^ran$' env XDG_RUNTIME_DIR="$shm" sh -c 'cd / && exec "$0" run -f "$1"' "$hull_abs" "$root/failing.conf"
secret_conf nofile '"/probe" "say" "ran"' '(gone (source "file:nope.txt"))'
secret_run 125 'secret gone: .*nope.txt: No such file' nofile
secret_conf big '"/probe" "say" "ran"' '(big (source "file:big.bin"))'
secret_run 125 'secret big: .*more than 65536 bytes' big
secret_conf sealed '"/probe" "say" "ran"' '(sealed (source "age:nope.age"))'
secret_run 125 'secret sealed: age' sealed
# A passphrase a command reads on its terminal, where the run has none --
# hull-gui's, a script's: given a terminal of its own, what it reads with
# echo off is asked of $HULL_ASKPASS, its prompt the command's own, and a
# cancel refuses the run. setsid takes this suite's terminal away.
cat > "$root/asker.sh" <<'ASK'
set -e
printf '\033[KPassphrase for vault: ' > /dev/tty
stty -echo < /dev/tty
read -r p < /dev/tty
stty echo < /dev/tty
printf '\033[F\033[K' > /dev/tty
printf 'opened with %s' "$p"
ASK
printf '#!/bin/sh\nprintf "%%s\\n" "$1" > "%s/asked.txt"\nprintf "hunter2\\n"\n' "$root" > "$root/askpass.sh"
printf '#!/bin/sh\nexit 1\n' > "$root/cancel.sh"
chmod +x "$root/askpass.sh" "$root/cancel.sh"
secret_conf asked '"/probe" "read" "/run/hull/secrets/vault"' '(vault (source "exec:sh ./asker.sh"))'
asked_run() { # STATUS PATTERN ASKPASS: hull run of asked.conf with no terminal
	expect "$1" "$2" env XDG_RUNTIME_DIR="$shm" HULL_ASKPASS="$3" setsid -w sh -c \
		'cd / && exec "$0" run -f "$1"' "$hull_abs" "$root/asked.conf"
}
asked_run 0 '^read=opened with hunter2$' "$root/askpass.sh"
# Its terminal's control sequences, age's ESC [F ESC [K, left out whole.
refute '\[[FK]|'"$(printf '\033')" env XDG_RUNTIME_DIR="$shm" HULL_ASKPASS="$root/askpass.sh" setsid -w sh -c \
	'cd / && exec "$0" run -f "$1"' "$hull_abs" "$root/asked.conf"
cases=$((cases + 1))
[ "$(cat "$root/asked.txt" 2>&1)" = 'secret vault: Passphrase for vault:' ] ||
	fail "HULL_ASKPASS was not given the command's prompt" "$(cat "$root/asked.txt" 2>&1)"
asked_run 125 'secret vault: its passphrase was not given' "$root/cancel.sh"
asked_run 125 'secret vault: /bin/sh exited' ''
# A dir with no /run has nowhere for them.
printf '(machine (source "dir:./rootfs") (backend chroot) (command "/probe" "say" "ran") %s)\n' \
	'(secrets (pw (source "file:pw.txt")))' > "$root/norun.conf"
secret_run 125 'a tmpfs at /run, which the dir must have' norun
# What the core refuses that our frontend never sends, said by hand to a
# core of the tmpfs's own, held five idle seconds: a value twice, one the
# plan does not name, one missing, values for a plan with no secrets, and
# a plan that brings its own directory.
(env XDG_RUNTIME_DIR="$shm" HULL_CORE_IDLE=5 "$hull_abs" core > /dev/null 2>&1 &)
tries=0
until [ -S "$shm/hull/core.sock" ] || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
plan_with='(4:plan(5:class2:ns)(6:engine6:chroot)(7:machine(7:command6:/probe)(7:secrets(2:pw(6:source10:file:x.txt)))(6:source12:dir:./secret)))'
plan_without='(4:plan(5:class2:ns)(6:engine6:chroot)(7:machine(7:command6:/probe)(6:source12:dir:./secret)))'
raw() { # PATTERN PLAN SECRETS: a run of PLAN with SECRETS after it
	expect 0 "$1" env XDG_RUNTIME_DIR="$shm" python3 -c "$speak
say(b'(3:run(2:ch1:1)(7:machine3:raw)$2$3)')
hear(b'6:reason')
"
}
raw "a secret's value is given twice" "$plan_with" '(7:secrets(2:pw1:a)(2:pw1:b))'
raw 'the run gives a secret the plan does not name' "$plan_with" '(7:secrets(2:pw1:a)(5:other1:b))'
raw 'a secret the plan names has no value' "$plan_with" '(7:secrets(5:other1:b))'
raw 'the run gives a secret the plan does not name' "$plan_without" '(7:secrets(2:pw1:a))'
raw "a plan's secrets' directory is the core's to give" \
	'(4:plan(5:class2:ns)(6:engine6:chroot)(7:machine(6:source12:dir:./secret))(7:secrets4:/tmp))' ''
cases=$((cases + 1))
left=$(ls -A "$shm/hull/secrets")
[ -z "$left" ] || fail "a refused run left its secrets" "$left"
# Its core leaves, as this suite's did, before its directory is removed.
tries=0
while [ -S "$shm/hull/core.sock" ] && [ "$tries" -lt 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done

# (ssh true) on the chroot engine, on a tmpfs core of its own (the host key
# is kept in memory, so it needs one). The image's own sshd is supervised on
# the machine's own 127.107 address at a high port (section 8.1): the
# unprivileged user cannot bind 22 on the shared host net. proxy-ssh reaches
# it over the host loopback directly, with no agent, and the core writes the
# user's ~/.ssh public key in as the machine's authorized_keys. Refused with
# (network none), which leaves no host network to reach it on.
mkdir -p "$root/sshroot/run" "$root/sshroot/proc" "$root/sshroot/usr/sbin"
cp "$root/rootfs/probe" "$root/sshroot/probe"
cp "$root/rootfs/probe" "$root/sshroot/usr/sbin/sshd"
printf '(machine (source "dir:./sshroot") (backend chroot) (hostname "csshd") (ssh true) (on_disconnect keep) (command "/probe" "wait"))\n' \
	> "$root/csshd.conf"
(cd / && exec env XDG_RUNTIME_DIR="$shm" "$hull_abs" run -f "$root/csshd.conf" > /dev/null 2>&1) &
csshder=$!
tries=0
until env XDG_RUNTIME_DIR="$shm" "$hull" ps 2>/dev/null | grep -q '^csshd .*running$' || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done
expect 0 '^SSH-2\.0-hull-stub' env XDG_RUNTIME_DIR="$shm" sh -c 'cd / && exec "$0" proxy-ssh csshd < /dev/null' \
	"$hull_abs"
expect 0 'hulltestkey' env XDG_RUNTIME_DIR="$shm" "$hull" exec csshd /probe read /run/hull/ssh/authorized_keys
env XDG_RUNTIME_DIR="$shm" "$hull" stop csshd > /dev/null 2>&1
kill -KILL "$csshder" 2>/dev/null
wait "$csshder" 2>/dev/null
printf '(machine (source "dir:./sshroot") (backend chroot) (hostname "cnossh") (network none) (ssh true) (command "/probe" "wait"))\n' \
	> "$root/cnossh.conf"
expect 125 '\(ssh true\) needs a network to be reached on: not with \(network none\)' \
	env XDG_RUNTIME_DIR="$shm" sh -c 'cd / && exec "$0" run -f "$1"' "$hull_abs" "$root/cnossh.conf"
tries=0
while [ -S "$shm/hull/core.sock" ] && [ "$tries" -lt 40 ]; do
	tries=$((tries + 1))
	sleep 0.25
done

# sources.conf's sets (project.md section 5.4): a set of the user's own
# ~/.config/hull/sources.conf used in place of the compiled one, and held
# to what a set may say -- no plain http, no file outside its directory --
# and a directory there already, not of these sha256s, refused rather
# than overwritten. Nothing here reaches the network.
mkdir -p "$root/srcconf/hull" "$root/srccache/hull/android-sdk"
printf '%s\n' '(sources (android (directory "android-sdk")' \
	'  (file (url "http://example.invalid/a.zip") (sha256 "0000000000000000000000000000000000000000000000000000000000000000") (into "."))))' \
	> "$root/srcconf/hull/sources.conf"
expect 1 'android fetch: .*https \(url \.\.\.\)' env XDG_CONFIG_HOME="$root/srcconf" \
	XDG_CACHE_HOME="$root/srccache" "$hull" android fetch
printf '%s\n' '(sources (android (directory "android-sdk")' \
	'  (file (url "https://example.invalid/a.zip") (sha256 "0000000000000000000000000000000000000000000000000000000000000000") (into "../.."))))' \
	> "$root/srcconf/hull/sources.conf"
expect 1 'android fetch: .*relative \(into \.\.\.\)' env XDG_CONFIG_HOME="$root/srcconf" \
	XDG_CACHE_HOME="$root/srccache" "$hull" android fetch
printf '%s\n' '(sources (android (directory "android-sdk")' \
	'  (file (url "https://example.invalid/a.zip") (sha256 "0000000000000000000000000000000000000000000000000000000000000000") (into "."))))' \
	> "$root/srcconf/hull/sources.conf"
expect 1 'android-sdk is there and was not fetched from these sha256s' env XDG_CONFIG_HOME="$root/srcconf" \
	XDG_CACHE_HOME="$root/srccache" "$hull" android fetch
# A user's file that names no android set leaves the compiled one in use.
printf '(sources (elsewhere (directory "x")))\n' > "$root/srcconf/hull/sources.conf"
expect 1 'android-sdk is there and was not fetched from these sha256s' env XDG_CONFIG_HOME="$root/srcconf" \
	XDG_CACHE_HOME="$root/srccache" "$hull" android fetch
# What a fetch that was killed left, by a process no longer there, goes at the
# next, which fails here at once; one whose process is there stays.
printf '%s\n' '(sources (android (directory "android-other")' \
	'  (file (url "https://127.0.0.1:1/a.zip") (sha256 "0000000000000000000000000000000000000000000000000000000000000000") (into "."))))' \
	> "$root/srcconf/hull/sources.conf"
sh -c : &
gone=$!
wait "$gone"
mkdir -p "$root/srccache/hull/android.part-$gone/sub" "$root/srccache/hull/android.part-$$"
echo half > "$root/srccache/hull/android.part-$gone/sub/a.zip"
expect 1 'android fetch: ' env XDG_CONFIG_HOME="$root/srcconf" XDG_CACHE_HOME="$root/srccache" "$hull" android fetch
cases=$((cases + 1))
[ "$(cd "$root/srccache/hull" && echo android.part-*)" = "android.part-$$" ] ||
	fail 'what a killed fetch left was not removed, or a living one'"'"'s was' "$(ls "$root/srccache/hull")"
# A set within another's directory wants that one first: one nobody names,
# one that is itself within another, and the android one, there already and
# not of these sha256s.
within() { # SET-IT-IS-WITHIN
	printf '(sources (android-35 (within "%s") (directory "system-images/android-35") %s) (deep (within "android") (directory "x") %s))\n' \
		"$1" "$insidefile" "$insidefile" > "$root/srcconf/hull/sources.conf"
}
insidefile='(file (url "https://example.invalid/a.zip") (sha256 "0000000000000000000000000000000000000000000000000000000000000000") (into "."))'
within nobody
expect 1 'sources\.conf names no set nobody' env XDG_CONFIG_HOME="$root/srcconf" \
	XDG_CACHE_HOME="$root/srccache" "$hull" android fetch 35
within deep
expect 1 'android-35 is within deep, which is within another' env XDG_CONFIG_HOME="$root/srcconf" \
	XDG_CACHE_HOME="$root/srccache" "$hull" android fetch 35
within android
expect 1 'android-sdk is there and was not fetched from these sha256s' env XDG_CONFIG_HOME="$root/srcconf" \
	XDG_CACHE_HOME="$root/srccache" "$hull" android fetch 35
expect 2 '^usage: ' env XDG_CACHE_HOME="$root/srccache" "$hull" android fetch ../x
# `fetch playstore` is the android-playstore set, not a usage error; a
# word that is neither a number nor playstore is a usage error. A user
# file defining android-playstore within a set nobody names proves the
# argument maps to that set, offline.
mkdir -p "$root/srcconf/hull" "$root/srccache"
printf '%s\n' '(sources (android-playstore (within "nobody") (directory "system-images/android-36")' \
	'  (file (url "https://example.invalid/a.zip") (sha256 "0000000000000000000000000000000000000000000000000000000000000000") (into "google_apis_playstore"))))' \
	> "$root/srcconf/hull/sources.conf"
expect 1 'sources\.conf names no set nobody' env XDG_CONFIG_HOME="$root/srcconf" \
	XDG_CACHE_HOME="$root/srccache" "$hull" android fetch playstore
expect 2 '^usage: ' env XDG_CACHE_HOME="$root/srccache" "$hull" android fetch bogus
rm -rf "$root/srcconf" "$root/srccache"

# (ssh true) on chroot where the image has no sshd: the dropbear `hull sshd
# fetch` puts in the cache (section 8.1 item 3), on the machine's address
# at the high port as an image's sshd is. Its root is busybox and the C
# library it links, copied from the host, with a passwd naming root. Real
# ssh logs in as root by a key of the test's, the machine's host key
# pinned; scp sends a file and sftp lists it. A core of its own, the cache
# being read by the core, on a tmpfs for the host key. The fetch reaches
# Debian's archive: where it cannot, the cases are said, not tried.
dbshm=$(mktemp -d /dev/shm/hull-cli-db.XXXXXX)
busybox=$(command -v busybox 2>/dev/null)
fetched=$(XDG_CACHE_HOME="$root/cache" timeout 60 "$hull" sshd fetch 2>&1)
if [ -z "$busybox" ] || [ ! -x "$(printf '%s\n' "$fetched" | tail -1)/usr/sbin/dropbear" ]; then
	printf 'cli: fetched sshd on chroot not tried: %s\n' \
		"${busybox:-no busybox}; $(printf '%s\n' "$fetched" | tail -1)"
else
	# A pin the pool no longer has is taken from Debian's snapshot, each
	# package still held to its sha256: a pool named that has nothing. The
	# snapshot's server is often down, answering 503 or 504, which says
	# nothing of hull: said, as the fetch above is, not failed.
	rm -rf "$root/cache-snapshot"
	limit=300
	snapshot=$(env XDG_CACHE_HOME="$root/cache-snapshot" \
		HULL_DEBIAN_POOL=https://deb.debian.org/debian/pool/hull-none/ \
		timeout 300 "$hull" sshd fetch 2>&1)
	got=$?
	case $snapshot in
	*'snapshot.debian.org'*' answered 5'[0-9][0-9]*)
		printf 'cli: the snapshot fallback not tried: its server answered an error\n'
		;;
	*)
		cases=$((cases + 1))
		[ "$got" = 0 ] && printf '%s\n' "$snapshot" | grep -q 'taking it from Debian.s snapshot' ||
			fail "an sshd fetch from the snapshot exited $got" "$snapshot"
		cases=$((cases + 1))
		[ -x "$root/cache-snapshot/hull/dropbear-2025.89-1~deb13u1/usr/sbin/dropbear" ] ||
			fail "the snapshot's packages did not make the sshd's tree" "$(ls -R "$root/cache-snapshot" 2>&1 | head)"
		;;
	esac
	rm -rf "$root/cache-snapshot"
	chmod 700 "$dbshm"
	rm -rf "$root/dbroot"
	mkdir -p "$root/dbroot/bin" "$root/dbroot/etc" "$root/dbroot/run" "$root/dbroot/tmp" \
		"$root/dbroot/proc" "$root/dbroot/dev" "$root/dbroot/root"
	cp "$busybox" "$root/dbroot/bin/busybox"
	for a in sh cat id sleep; do
		ln -s busybox "$root/dbroot/bin/$a"
	done
	for lib in $(ldd "$busybox" | sed -n 's/.*=> \(\/[^ ]*\) .*/\1/p; s/^[[:space:]]*\(\/[^ ]*\) .*/\1/p'); do
		mkdir -p "$root/dbroot$(dirname "$lib")"
		cp -L "$lib" "$root/dbroot$lib"
	done
	printf 'root:x:0:0:root:/root:/bin/sh\n' > "$root/dbroot/etc/passwd"
	chmod 755 "$root/dbroot"
	rm -f "$root/home/.ssh/dbkey" "$root/home/.ssh/dbkey.pub"
	ssh-keygen -q -t ed25519 -N '' -C hull-test-db -f "$root/home/.ssh/dbkey"
	printf '(machine (source "dir:./dbroot") (backend chroot) (mutable overlay) (hostname "cdb") %s %s)\n' \
		'(ssh true)' '(command "/bin/sh" "-c" "echo ready; exec sleep 60")' > "$root/cdb.conf"
	{
		printf 'Host cdb.hull\n'
		printf '  ProxyCommand env XDG_RUNTIME_DIR=%s %s proxy-ssh %%h\n' "$dbshm" "$hull_abs"
		printf '  User root\n  IdentityFile %s\n  IdentitiesOnly yes\n' "$root/home/.ssh/dbkey"
		printf '  BatchMode yes\n  ConnectTimeout 10\n  LogLevel error\n'
		printf '  StrictHostKeyChecking yes\n  UserKnownHostsFile %s\n' "$root/cdb.known"
	} > "$root/cdb.ssh"
	rm -f "$root/cdb.out" "$root/cdb.sent"
	(cd / && exec env XDG_RUNTIME_DIR="$dbshm" XDG_CACHE_HOME="$root/cache" timeout -k 2 60 \
		"$hull_abs" run -f "$root/cdb.conf" > "$root/cdb.out" 2>&1) &
	cdber=$!
	tries=0
	until grep -q '^ready$' "$root/cdb.out" 2>/dev/null || [ "$tries" -ge 40 ]; do
		tries=$((tries + 1))
		sleep 0.25
	done
	printf 'cdb.hull %s\n' "$(cut -d' ' -f1,2 "$XDG_DATA_HOME/hull/machines/cdb/host_key.pub" 2>&1)" \
		> "$root/cdb.known"
	tries=0
	until timeout 10 ssh -F "$root/cdb.ssh" cdb.hull true < /dev/null 2>/dev/null ||
	      [ "$tries" -ge 20 ]; do
		tries=$((tries + 1))
		sleep 0.25
	done
	expect 0 '^0 \[\]$' ssh -F "$root/cdb.ssh" cdb.hull 'echo "$(id -u) [$LD_LIBRARY_PATH]"'
	printf 'sent by scp\n' > "$root/cdb.sent"
	expect 0 '' scp -F "$root/cdb.ssh" "$root/cdb.sent" cdb.hull:/tmp/sent
	expect 0 '^sent by scp$' ssh -F "$root/cdb.ssh" cdb.hull cat /tmp/sent
	expect 0 '/tmp/sent' sh -c 'printf "ls /tmp\n" | sftp -F "$1" -b - cdb.hull' sh "$root/cdb.ssh"
	env XDG_RUNTIME_DIR="$dbshm" "$hull" stop cdb > /dev/null 2>&1
	wait "$cdber" 2>/dev/null
	# (ssh dropbear): the fetched one chosen over the image's own sshd,
	# here one that serves nothing, which (ssh true) would have run.
	mkdir -p "$root/dbroot/usr/sbin"
	printf '#!/bin/sh\nexit 1\n' > "$root/dbroot/usr/sbin/sshd"
	chmod 755 "$root/dbroot/usr/sbin/sshd"
	printf '(machine (source "dir:./dbroot") (backend chroot) (mutable overlay) (hostname "cdbx") %s %s)\n' \
		'(ssh dropbear)' '(command "/bin/sh" "-c" "echo ready; exec sleep 60")' > "$root/cdbx.conf"
	sed 's/cdb\.hull/cdbx.hull/; s/cdb\.known/cdbx.known/' "$root/cdb.ssh" > "$root/cdbx.ssh"
	rm -f "$root/cdbx.out"
	(cd / && exec env XDG_RUNTIME_DIR="$dbshm" XDG_CACHE_HOME="$root/cache" timeout -k 2 60 \
		"$hull_abs" run -f "$root/cdbx.conf" > "$root/cdbx.out" 2>&1) &
	cdber=$!
	tries=0
	until grep -q '^ready$' "$root/cdbx.out" 2>/dev/null || [ "$tries" -ge 40 ]; do
		tries=$((tries + 1))
		sleep 0.25
	done
	printf 'cdbx.hull %s\n' "$(cut -d' ' -f1,2 "$XDG_DATA_HOME/hull/machines/cdbx/host_key.pub" 2>&1)" \
		> "$root/cdbx.known"
	tries=0
	until timeout 10 ssh -F "$root/cdbx.ssh" cdbx.hull true < /dev/null 2>/dev/null ||
	      [ "$tries" -ge 20 ]; do
		tries=$((tries + 1))
		sleep 0.25
	done
	expect 0 '^dropbear served$' ssh -F "$root/cdbx.ssh" cdbx.hull 'echo dropbear served'
	env XDG_RUNTIME_DIR="$dbshm" "$hull" stop cdbx > /dev/null 2>&1
	wait "$cdber" 2>/dev/null
	rm -f "$root/dbroot/usr/sbin/sshd"
	rm -f "$root/home/.ssh/dbkey" "$root/home/.ssh/dbkey.pub"
fi
# (ssh true) by an image's own OpenSSH: the host's sshd, its helpers and
# what they link, beside busybox, in the root of an overlay machine, many
# uids mapped. Real ssh logs in, the host key pinned. Debian's sshd wants
# its privilege separation directory at /run/sshd, which the engine makes
# on the machine's own /run, and re-executes itself by argv[0], which the
# engine gives as its path (project.md "(ssh true)"); without either the
# login is dropped.
if [ -n "$busybox" ] && [ -x /usr/sbin/sshd ]; then
	chmod 700 "$dbshm"
	rm -rf "$root/osroot"
	mkdir -p "$root/osroot/bin" "$root/osroot/etc" "$root/osroot/run" "$root/osroot/tmp" \
		"$root/osroot/proc" "$root/osroot/dev" "$root/osroot/root" "$root/osroot/usr/sbin" \
		"$root/osroot/usr/lib/openssh"
	cp "$busybox" "$root/osroot/bin/busybox"
	for a in sh cat id sleep; do
		ln -s busybox "$root/osroot/bin/$a"
	done
	cp /usr/sbin/sshd "$root/osroot/usr/sbin/sshd"
	for helper in sshd-session sshd-auth; do
		[ -x "/usr/lib/openssh/$helper" ] && cp "/usr/lib/openssh/$helper" "$root/osroot/usr/lib/openssh/"
	done
	for bin in "$busybox" /usr/sbin/sshd /usr/lib/openssh/sshd-session /usr/lib/openssh/sshd-auth; do
		[ -x "$bin" ] || continue
		for lib in $(ldd "$bin" | sed -n 's/.*=> \(\/[^ ]*\) .*/\1/p; s/^[[:space:]]*\(\/[^ ]*\) .*/\1/p'); do
			mkdir -p "$root/osroot$(dirname "$lib")"
			cp -L "$lib" "$root/osroot$lib"
		done
	done
	printf 'root:x:0:0:root:/root:/bin/sh\nsshd:x:101:65534::/run/sshd:/bin/false\n' > "$root/osroot/etc/passwd"
	printf 'root:x:0:\nnogroup:x:65534:\n' > "$root/osroot/etc/group"
	chmod 755 "$root/osroot"
	rm -f "$root/home/.ssh/oskey" "$root/home/.ssh/oskey.pub"
	ssh-keygen -q -t ed25519 -N '' -C hull-test-os -f "$root/home/.ssh/oskey"
	printf '(machine (source "dir:./osroot") (backend chroot) (mutable overlay) (hostname "cos") %s %s)\n' \
		'(ssh true)' '(command "/bin/sh" "-c" "echo ready; exec sleep 60")' > "$root/cos.conf"
	{
		printf 'Host cos.hull\n'
		printf '  ProxyCommand env XDG_RUNTIME_DIR=%s %s proxy-ssh %%h\n' "$dbshm" "$hull_abs"
		printf '  User root\n  IdentityFile %s\n  IdentitiesOnly yes\n' "$root/home/.ssh/oskey"
		printf '  BatchMode yes\n  ConnectTimeout 10\n  LogLevel error\n'
		printf '  StrictHostKeyChecking yes\n  UserKnownHostsFile %s\n' "$root/cos.known"
	} > "$root/cos.ssh"
	rm -f "$root/cos.out"
	(cd / && exec env XDG_RUNTIME_DIR="$dbshm" timeout -k 2 60 "$hull_abs" run -f "$root/cos.conf" \
		> "$root/cos.out" 2>&1) &
	coser=$!
	tries=0
	until grep -q '^ready$' "$root/cos.out" 2>/dev/null || [ "$tries" -ge 40 ]; do
		tries=$((tries + 1))
		sleep 0.25
	done
	printf 'cos.hull %s\n' "$(cut -d' ' -f1,2 "$XDG_DATA_HOME/hull/machines/cos/host_key.pub" 2>&1)" \
		> "$root/cos.known"
	tries=0
	until timeout 10 ssh -F "$root/cos.ssh" cos.hull true < /dev/null 2>/dev/null ||
	      [ "$tries" -ge 20 ]; do
		tries=$((tries + 1))
		sleep 0.25
	done
	expect 0 '^0 by openssh$' ssh -F "$root/cos.ssh" cos.hull 'echo "$(id -u) by openssh"'
	env XDG_RUNTIME_DIR="$dbshm" "$hull" stop cos > /dev/null 2>&1
	wait "$coser" 2>/dev/null
	rm -rf "$root/osroot" "$root/cos.conf" "$root/cos.ssh" "$root/cos.known" "$root/cos.out"
	rm -f "$root/home/.ssh/oskey" "$root/home/.ssh/oskey.pub"
else
	printf 'cli: an image'"'"'s OpenSSH on chroot not tried: no busybox or /usr/sbin/sshd\n'
fi
rm -rf "${dbshm:?}"

# The dos class, on each engine of it installed here, DOSBox and dosemu2:
# the directory as C:, a program's output through DOS and its exit status,
# a read-only volume as the drive its guest path names, env by SET, a
# command not there 127, a stop at once, and nothing left in the user's
# HOME. The programs are a few bytes of 8086: HELLO prints a line by INT
# 21h, EXIT3 ends with 3, LOOP jumps to itself. The lines end CR LF, as
# DOS's do, so the patterns anchor at the start alone. What differs is
# each shell's word for a command not there, and dosemu2 keeping D: to
# F: for itself; and that C: is left holding what the test put there.
mkdir -p "$root/dosroot" "$root/dosvol" "$root/home"
printf '\264\011\272\014\001\315\041\270\000\114\315\041hello from dos\r\n$' > "$root/dosroot/HELLO.COM"
printf '\270\003\114\315\041' > "$root/dosroot/EXIT3.COM"
printf '\353\376' > "$root/dosroot/LOOP.COM"
# HI.BAT: a batch running two programs, the line HELLO prints and EXIT3's
# 3 both to come back -- under dosemu2 a CALLed batch's output was lost,
# its redirection not reaching it (2026-11-18).
printf '@echo off\r\nHELLO\r\nEXIT3\r\n' > "$root/dosroot/HI.BAT"
# MEM.COM: the XMS driver's total free memory -- its entry by INT 2Fh
# AX=4310h, function 08h, DX in KB -- shifted to MB and ended with as its
# ERRORLEVEL. INT 15h AH=88h says none where an XMS driver holds it, as
# DOSBox's does. Measured: a machine of N MB of RAM ends N-2, the first
# MB and the HMA not free.
printf '\270\020\103\315\057\211\036\035\001\214\006\037\001\264\010\377\036\035\001\211\320\261\012\323\350\264\114\315\041\000\000\000\000' \
	> "$root/dosroot/MEM.COM"
printf 'from a volume\r\n' > "$root/dosvol/IN.TXT"
printf 'not a directory\n' > "$root/dosfile"
# CDCHK asks MSCDEX for the CD-ROM drives (INT 2Fh, AX 1500h) and prints
# the first one's letter, or ends 1 where there is none: what a game's
# installer asks before it looks for its disc. The disc is a collection,
# its tree in files/, and an ISO image of the same, iso.py's.
printf '\270\000\025\061\333\315\057\011\333\164\016\210\312\200\302\101\264\002\315\041\270\000\114\315\041\270\001\114\315\041' \
	> "$root/dosroot/CDCHK.COM"
mkdir -p "$root/doscd/files"
# A tmp an older dosemu engine left in C:, which the check below looks for.
[ ! -d "$root/dosroot/tmp" ] || rmdir "$root/dosroot/tmp"
printf 'on a disc\r\n' > "$root/doscd/files/README.TXT"
python3 -I "$(dirname "$0")/iso.py" "$root/doscd.iso" README.TXT "$(printf 'on a disc\r\n')"
# A collection with a TOC, projected (section 3.10): its files/ made an
# ISO by hull, a subdirectory among them, and an audio track beside it, a
# second of silence. AUDINFO asks MSCDEX for the disc's highest track
# (IOCTL input, Audio Disk Info) and prints it, as a game finds its music.
# Another with quirks/, its copy protection, which nothing here replays.
printf '\270\000\025\061\333\315\057\214\310\216\300\243\066\001\270\020\025\273\046\001\315\057\212\026\102\001\200\302\060\264\002\315\041\270\000\114\315\041\032\000\003\000\000\000\000\000\000\000\000\000\000\000\100\001\000\000\007\000\000\000\000\000\000\000\012\000\000\000\000\000\000' \
	> "$root/dosroot/AUDINFO.COM"
mkdir -p "$root/doscdx/files/DATA" "$root/doscdx/tracks" "$root/doscdq/files" "$root/doscdq/quirks"
printf 'on a disc\r\n' > "$root/doscdx/files/README.TXT"
printf 'deeper\r\n' > "$root/doscdx/files/DATA/SUB.TXT"
printf 'on a disc\r\n' > "$root/doscdq/files/README.TXT"
python3 -I -c '
import struct, sys
data = bytes(44100 * 4)
open(sys.argv[1], "wb").write(b"RIFF" + struct.pack("<I", 36 + len(data)) + b"WAVEfmt " +
	struct.pack("<IHHIIHH", 16, 1, 2, 44100, 44100 * 4, 4, 16) + b"data" +
	struct.pack("<I", len(data)) + data)' "$root/doscdx/tracks/02.wav"
printf '(disc (volume "HULLDISC") (tracks (track (number 2) (audio "tracks/02.wav"))))\n' \
	> "$root/doscdx/media.conf"
for dosengine in dosbox dosemu; do
	if ! command -v "$dosengine" > /dev/null 2>&1; then
		echo "cli: the dos class on $dosengine not measured: $dosengine is not installed"
		continue
	fi
	case $dosengine in
	dosbox) dosnone='^Illegal command: NOSUCH\.' ;;
	dosemu) dosnone='^Bad command or file name - NOSUCH' ;;
	esac
	dosconf() { # NAME ENTRIES...
		name=$1
		shift
		printf '(machine (source "dir:./dosroot") (backend %s) %s)\n' "$dosengine" "$*" \
			> "$root/$name.conf"
	}
	dosconf doshello '(command "HELLO")'
	dosconf dosexit '(command "EXIT3")'
	dosconf dosbat '(command "HI.BAT")'
	dosconf dosvol '(volumes (volume (host "./dosvol") (guest "/g") (mode ro))) (command "TYPE" "G:\\IN.TXT")'
	dosconf dosenv '(env (GREETING "hi")) (command "SET")'
	dosconf dosnone '(command "NOSUCH")'
	dosconf dosloop '(command "LOOP")'
	dosconf dosmnt '(volumes (volume (host "./dosvol") (guest "/mnt"))) (command "HELLO")'
	dosconf dosport '(ports (port (host 8080) (guest 80))) (command "HELLO")'
	expect 0 '^.*source\.dir\.direct: native: the directory is drive C:$' \
		"$hull" plan --explain -f "$root/doshello.conf"
	expect 1 'ports: rejected' "$hull" plan -f "$root/dosport.conf"
	limit=90
	from_root 0 '^hello from dos' -f "$root/doshello.conf"
	from_root 3 '' -f "$root/dosexit.conf"
	# A batch's own output: dosemu2's by COMMAND /C. DOSBox redirects none
	# into a CALLed batch, as it declares, and its COMMAND /C, which does,
	# hands back no errorlevel (EXIT3 ended 0, 2026-11-18), so it keeps CALL.
	[ "$dosengine" != dosemu ] || from_root 3 '^hello from dos' -f "$root/dosbat.conf"
	from_root 0 '^from a volume' -f "$root/dosvol.conf"
	from_root 0 '^GREETING=hi' -f "$root/dosenv.conf"
	from_root 127 "$dosnone" -f "$root/dosnone.conf"
	from_root 125 'guest path is its drive, /d to /z' -f "$root/dosmnt.conf"
	# (memory ...): DOSBox's memsize, 8 MB seen as 6 free by XMS where its
	# own 16 is seen as 14, and more than its 63 refused; a dosemu machine
	# is refused it at plan, sizing none.
	dosconf dosmem '(memory "8M") (command "MEM")'
	case $dosengine in
	dosbox)
		dosconf dosmemdef '(command "MEM")'
		dosconf dosmembig '(memory "64M") (command "MEM")'
		from_root 6 '' -f "$root/dosmem.conf"
		from_root 14 '' -f "$root/dosmemdef.conf"
		from_root 125 'dosbox gives a DOS machine at most 63 MB of memory' -f "$root/dosmembig.conf"
		# (display window): DOSBox's own window on the run's X display,
		# a private Xvfb on a display number nothing holds, killed by its
		# pid after, the window's title waited for, as DOSBox names it a
		# moment after making it; and none where DISPLAY is not set.
		dosconf doswin '(display window) (command "LOOP")'
		expect 1 'display\.window: rejected' "$hull" plan --backend chroot -f "$root/doswin.conf"
		winx=""
		for n in $(seq 140 199); do
			[ -e "/tmp/.X$n-lock" ] || [ -e "/tmp/.X11-unix/X$n" ] || { winx=$n; break; }
		done
		if command -v Xvfb > /dev/null 2>&1 && command -v xwininfo > /dev/null 2>&1 &&
		   [ -n "$winx" ]; then
			timeout 60 Xvfb ":$winx" -ac -nolisten tcp > /dev/null 2>&1 &
			xvfb=$!
			sleep 2
			(cd / && DISPLAY=":$winx" exec timeout -k 2 30 "$hull_abs" run -f "$root/doswin.conf" \
				> /dev/null 2>&1) &
			winrun=$!
			tries=0
			until xwininfo -display ":$winx" -root -tree 2>/dev/null | grep -q 'Program: *LOOP' ||
			      [ "$tries" -ge 40 ]; do
				tries=$((tries + 1))
				sleep 0.25
			done
			cases=$((cases + 1))
			xwininfo -display ":$winx" -root -tree 2>/dev/null | grep -q 'Program: *LOOP' ||
				fail "(display window) gave no DOSBox window on the run's display" \
					"$(xwininfo -display ":$winx" -root -tree 2>&1 | head -20)"
			# Heard where it is seen: the windowed DOSBox has the core's
			# runtime directory, for its sound server, and no forced audio.
			dosenv=""
			for p in $(pgrep -x dosbox -u "$(id -u)"); do
				e=$(tr '\0' '\n' < "/proc/$p/environ" 2>/dev/null)
				case $e in *"HOME=$XDG_RUNTIME_DIR/hull/dosbox-"*) dosenv=$e ;; esac
			done
			cases=$((cases + 1))
			{ printf '%s\n' "$dosenv" | grep -qx "XDG_RUNTIME_DIR=$XDG_RUNTIME_DIR" &&
			  ! printf '%s\n' "$dosenv" | grep -q '^SDL_AUDIODRIVER='; } ||
				fail "(display window) gave DOSBox no runtime directory for its sound" "$dosenv"
			winid=$("$hull" ps | awk '$3 == "dosbox" {print $1; exit}')
			timeout 10 "$hull" kill -s KILL "${winid:-none}" > /dev/null 2>&1
			wait "$winrun" 2>/dev/null
			kill "$xvfb" 2>/dev/null
			wait "$xvfb" 2>/dev/null
		else
			echo "cli: (display window) not measured: no Xvfb or xwininfo, or no free display"
		fi
		cases=$((cases + 1))
		out=$(cd / && env -u DISPLAY timeout 30 "$hull_abs" run -f "$root/doswin.conf" 2>&1)
		[ $? = 125 ] && printf '%s\n' "$out" | grep -q 'needs an X display, and the run gave none' ||
			fail "(display window) with no DISPLAY was not refused" "$out"
		;;
	dosemu)
		expect 1 'memory: rejected' "$hull" plan -f "$root/dosmem.conf"
		;;
	esac
	# A stored tree as C:, which reaches the engine as the store's
	# checkout under an overlay, as on chroot.
	expect 0 '' "$hull" commit "$root/dosroot" dosroot/1
	printf '(machine (source "dosroot/1") (backend %s) (command "HELLO"))\n' "$dosengine" \
		> "$root/dosstored.conf"
	from_root 0 '^hello from dos' -f "$root/dosstored.conf"
	# A drive the emulator would not mount -- a volume that is a file --
	# ends 125 with the drive named, where the command used to run
	# without it.
	dosconf dosfilevol '(volumes (volume (host "./dosfile") (guest "/g"))) (command "HELLO")'
	from_root 125 "^hull: $dosengine did not mount drive G:" -f "$root/dosfilevol.conf"
	# (mutable overlay): C: a copy, which the command writes and the
	# user's tree does not see.
	dosconf doscopy '(mutable overlay) (command "COPY" "HELLO.COM" "NEW.COM")'
	from_root 0 '[Cc]opied' -f "$root/doscopy.conf"
	cases=$((cases + 1))
	[ ! -e "$root/dosroot/NEW.COM" ] ||
		fail "an overlay dos machine on $dosengine wrote the user's tree" "$(ls "$root/dosroot")"
	# (media ...): a CD-ROM drive MSCDEX knows, at the first drive from D:
	# nothing holds -- G: under dosemu2, which keeps D: to F: -- from a
	# collection on both engines and from an image on DOSBox alone, which
	# dosemu2 refuses in the plan.
	case $dosengine in
	dosbox) cd=D ;;
	dosemu) cd=G ;;
	esac
	dosconf doscddir '(media (medium (type cdrom) (source "dir:./doscd"))) (command "CDCHK")'
	dosconf doscdtype "(media (medium (type cdrom) (source \"dir:./doscd\"))) (command \"TYPE\" \"$cd:\\\\README.TXT\")"
	dosconf doscdiso "(media (medium (type cdrom) (source \"image:./doscd.iso\"))) (command \"TYPE\" \"$cd:\\\\README.TXT\")"
	dosconf doscdnone '(command "CDCHK")'
	from_root 0 "^$cd" -f "$root/doscddir.conf"
	# No disc: DOSBox's MSCDEX says none; dosemu2's answers with a stub at
	# Z:, its own, so that a program sees MSCDEX there -- not the host's
	# drive, whose driver it loads only where configured to.
	case $dosengine in
	dosbox) from_root 1 '' -f "$root/doscdnone.conf" ;;
	dosemu) from_root 0 '^Z' -f "$root/doscdnone.conf" ;;
	esac
	from_root 0 '^on a disc' -f "$root/doscdtype.conf"
	dosconf doscdquirk "(media (medium (type cdrom) (source \"dir:./doscdq\"))) (command \"TYPE\" \"$cd:\\\\README.TXT\")"
	from_root 125 'the disc has quirks/, its copy protection' -f "$root/doscdquirk.conf"
	# A disc imported (section 3.10): the original itself, its descriptors
	# and directories from quirks/sectors, on what mounts an image.
	rm -rf "$root/doscdimp"
	"$hull" media import "$root/doscd.iso" "$root/doscdimp" > /dev/null
	dosconf doscdimp "(media (medium (type cdrom) (source \"dir:./doscdimp\"))) (command \"TYPE\" \"$cd:\\\\README.TXT\")"
	if [ "$dosengine" = dosbox ]; then
		from_root 0 '^on a disc' -f "$root/doscdimp.conf"
		# The same collection as one file.
		tar -cf "$root/doscdimp.tar" -C "$root/doscdimp" .
		dosconf doscdtar "(media (medium (type cdrom) (source \"tar:./doscdimp.tar\"))) (command \"TYPE\" \"$cd:\\\\README.TXT\")"
		from_root 0 '^on a disc' -f "$root/doscdtar.conf"
		# And a raw dump's, its audio track a track of the disc.
		rm -rf "$root/doscdraw"
		python3 -I "$(dirname "$0")/raw_disc.py" "$root/doscd.iso" "$root/doscd.bin" "$root/doscd.cue"
		"$hull" media import "$root/doscd.cue" "$root/doscdraw" > /dev/null
		dosconf doscdraw '(media (medium (type cdrom) (source "dir:./doscdraw"))) (command "AUDINFO")'
		from_root 0 '^2' -f "$root/doscdraw.conf"
		# A floppy as a collection, under direct, a dos machine's default:
		# what DOS writes to A: is taken into the files when the batch ends
		# (section 5.0's write-back); a run that only reads, or one under
		# overlay, leaves the collection as it was.
		mkvfat=$(command -v mkfs.vfat || echo /usr/sbin/mkfs.vfat)
		if [ -x "$mkvfat" ] && command -v mcopy > /dev/null 2>&1; then
			rm -rf "$root/dosfd" "$root/dosfd.img"
			"$mkvfat" -C "$root/dosfd.img" 1440 > /dev/null
			printf 'on a floppy\r\n' > "$root/dosfd.txt"
			MTOOLS_SKIP_CHECK=1 mcopy -i "$root/dosfd.img" "$root/dosfd.txt" ::IN.TXT
			"$hull" media import "$root/dosfd.img" "$root/dosfd" > /dev/null
			conf_inode=$(stat -c %i "$root/dosfd/media.conf")
			dosconf dosfdread '(media (medium (type floppy) (source "dir:./dosfd"))) (command "TYPE" "A:\\IN.TXT")'
			from_root 0 '^on a floppy' -f "$root/dosfdread.conf"
			cases=$((cases + 1))
			[ "$(stat -c %i "$root/dosfd/media.conf")" = "$conf_inode" ] ||
				fail 'a floppy only read was taken again' "$(ls -la "$root/dosfd")"
			dosconf dosfdover '(mutable overlay) (media (medium (type floppy) (source "dir:./dosfd"))) (command "COPY" "A:\\IN.TXT" "A:\\OVER.TXT")'
			from_root 0 '' -f "$root/dosfdover.conf"
			cases=$((cases + 1))
			[ ! -e "$root/dosfd/files/OVER.TXT" ] ||
				fail 'a floppy under overlay was written back' "$(ls "$root/dosfd/files")"
			dosconf dosfdwrite '(media (medium (type floppy) (source "dir:./dosfd"))) (command "COPY" "A:\\IN.TXT" "A:\\OUT.TXT")'
			from_root 0 'dosfd written back' -f "$root/dosfdwrite.conf"
			cases=$((cases + 1))
			[ "$(tr -d '\r' < "$root/dosfd/files/OUT.TXT" 2>&1)" = 'on a floppy' ] ||
				fail 'what DOS wrote to a floppy is not in its files' "$(ls "$root/dosfd/files" 2>&1)"
			expect 0 '' "$hull" media verify "$root/dosfd"
			# Its image went with its run: each projection is removed by its
			# name, and a floppy's .img was not, keeping the run's directory.
			cases=$((cases + 1))
			[ -z "$(ls "$XDG_RUNTIME_DIR/hull" 2>/dev/null | grep '^dosbox-')" ] ||
				fail 'a dos run with a floppy left its directory' "$(ls -R "$XDG_RUNTIME_DIR/hull" 2>&1 | head)"
		else
			echo "cli: a dos floppy's write-back not measured: mkfs.vfat or mtools is missing"
		fi
	else
		from_root 125 'whose layout dosemu2 cannot' -f "$root/doscdimp.conf"
	fi
	dosconf doscdaudio '(media (medium (type cdrom) (source "dir:./doscdx"))) (command "AUDINFO")'
	dosconf doscdsub "(media (medium (type cdrom) (source \"dir:./doscdx\"))) (command \"TYPE\" \"$cd:\\\\DATA\\\\SUB.TXT\")"
	if [ "$dosengine" = dosbox ]; then
		from_root 0 '^on a disc' -f "$root/doscdiso.conf"
		from_root 0 '^2' -f "$root/doscdaudio.conf"
		from_root 0 '^deeper' -f "$root/doscdsub.conf"
	else
		from_root 125 'the disc has audio tracks, which dosemu2 does not play' \
			-f "$root/doscdaudio.conf"
		expect 1 'media\.image: rejected: dosemu2 mounts no disc image' \
			"$hull" plan -f "$root/doscdiso.conf"
	fi
	if [ "$dosengine" = dosemu ]; then
		dosconf dosown '(volumes (volume (host "./dosvol") (guest "/d"))) (command "HELLO")'
		from_root 125 'whose own commands and shell are D: and E:' -f "$root/dosown.conf"
		dosconf dosbatch '(volumes (volume (host "./dosvol") (guest "/f"))) (command "HELLO")'
		from_root 125 "mounts hull's batch directory as F:" -f "$root/dosbatch.conf"
	fi
	(cd / && exec timeout -k 2 60 "$hull_abs" run -f "$root/dosloop.conf" > /dev/null 2>&1) &
	dosrun=$!
	tries=0
	until "$hull" ps 2>/dev/null | grep -q " $dosengine +dos +running\$" || [ "$tries" -ge 80 ]; do
		tries=$((tries + 1))
		sleep 0.25
	done
	dosid=$("$hull" ps 2>/dev/null | awk -v e="$dosengine" '$3 == e && $5 == "running" { print $1; exit }')
	started=$(date +%s)
	"$hull" stop --timeout 3 "$dosid" > /dev/null 2>&1
	took=$(($(date +%s) - started))
	wait "$dosrun" 2> /dev/null
	cases=$((cases + 1))
	[ -n "$dosid" ] && [ "$took" -lt 3 ] && ! "$hull" ps 2>/dev/null | grep -q " $dosengine +dos +running\$" ||
		fail "a dos machine on $dosengine was not stopped at once" "'$dosid' after ${took}s"
	cases=$((cases + 1))
	[ ! -e "$HOME/.dosbox" ] && [ ! -e "$HOME/.dosemu" ] && [ ! -e "$HOME/.config/pulse" ] ||
		fail "$dosengine wrote into the user's HOME" "$(ls -A "$HOME")"
	cases=$((cases + 1))
	[ -z "$(ls -A "$root/dosroot" | grep -vxE 'HELLO\.COM|EXIT3\.COM|LOOP\.COM|HI\.BAT|CDCHK\.COM|AUDINFO\.COM|MEM\.COM')" ] ||
		fail "$dosengine left something in the user's C:" "$(ls -A "$root/dosroot")"
	cases=$((cases + 1))
	left=$(ls -d "$XDG_RUNTIME_DIR"/hull/"$dosengine"-* 2> /dev/null)
	[ -z "$left" ] || fail "$dosengine machines left their directories" "$left"
done

# hull setup windows: a machine directory that installs Windows from the
# user's own disc unattended -- answer files on a USB stick of FAT with
# their long names, a disk, the install's spec and the machine's -- and
# refuses a directory there already, a HOME with no public key, an
# account name Windows would not take and a disc not there. Windows
# itself is not installed here: there is no disc of it on this host.
if command -v mformat > /dev/null && command -v mcopy > /dev/null && command -v qemu-img > /dev/null; then
	rm -rf "$root/setup"
	mkdir -p "$root/setup/home/.ssh" "$root/setup/nokeys"
	ssh-keygen -q -t ed25519 -N '' -C hull-setup-test -f "$root/setup/home/.ssh/id_ed25519"
	head -c 4096 /dev/zero > "$root/setup/win.iso"
	expect 0 'install.conf installs Windows' \
		env HOME="$root/setup/home" "$hull" setup windows --index 3 --user ann "$root/setup/win.iso" "$root/setup/w"
	cases=$((cases + 1))
	listed=$(mdir -b -i "$root/setup/w/answer.img" :: 2> /dev/null | sed 's|^::/||' | sort | tr '\n' ' ')
	[ "$listed" = 'authorized_keys autounattend.xml hull-setup.ps1 ' ] ||
		fail "the answer stick does not hold its three files by their long names" "$listed"
	cases=$((cases + 1))
	python3 -c '
import sys, xml.dom.minidom as m
d = m.parse(sys.argv[1])
values = [n.firstChild.data for n in d.getElementsByTagName("Value")]
assert values[0] == "3", values
assert d.getElementsByTagName("Name")[0].firstChild.data == "ann"
assert values[1] == open(sys.argv[2]).read().strip()
paths = [n.firstChild.data for n in d.getElementsByTagName("Path")]
assert any("PreventDeviceEncryption /t REG_DWORD /d 1" in p for p in paths), paths' \
		"$root/setup/w/answer/autounattend.xml" "$root/setup/w/password" 2> /dev/null ||
		fail "the answer file is not XML naming the edition, the account, its password and no device encryption" \
			"$(cat "$root/setup/w/answer/autounattend.xml")"
	cases=$((cases + 1))
	grep -qx 'ssh-ed25519 .* hull-setup-test' "$root/setup/w/answer/authorized_keys" ||
		fail "the user's public key is not what the machine's OpenSSH server lets in" \
			"$(cat "$root/setup/w/answer/authorized_keys")"
	# The account logging on at the console at every boot, set by the
	# first logon's script before it powers off: the answer's one logon
	# counts down, so its count goes.
	cases=$((cases + 1))
	tr -d '\r' < "$root/setup/w/answer/hull-setup.ps1" |
		awk -v pw="$(cat "$root/setup/w/password")" '
		    /^Set-ItemProperty \$logon AutoAdminLogon .1.$/ { a = NR }
		    $0 == "Set-ItemProperty $logon DefaultUserName '"'ann'"'" { u = NR }
		    $0 == "Set-ItemProperty $logon DefaultPassword '"'"'" pw "'"'"'" { p = NR }
		    /^Remove-ItemProperty \$logon AutoLogonCount / { c = NR }
		    /^Stop-Computer/ { s = NR }
		    END { exit !(a && u && p && c && c < s && a < s) }' ||
		fail "the first logon's script does not leave the account logging on at every boot" \
			"$(cat "$root/setup/w/answer/hull-setup.ps1")"
	cases=$((cases + 1))
	[ "$(stat -c %a "$root/setup/w/password")" = 600 ] ||
		fail "the account's password is open to others" "$(ls -l "$root/setup/w/password")"
	expect 0 'machine on qemu-pc \(pc\): ok$' "$hull" check -f "$root/setup/w/install.conf" --backend pc
	expect 0 'machine on qemu-pc \(pc\): ok$' "$hull" check -f "$root/setup/w/machine.conf" --backend pc
	expect 1 'setup makes a directory of its own' \
		env HOME="$root/setup/home" "$hull" setup windows "$root/setup/win.iso" "$root/setup/w"
	# No key: set up all the same, ssh asking the password; and --screen,
	# hull-gui's, a window on the install and on the machine.
	expect 0 'no public key in ~/.ssh: ssh -p 2222 to the machine asks the account.s password' \
		env HOME="$root/setup/nokeys" "$hull" setup windows --screen "$root/setup/win.iso" "$root/setup/w2"
	cases=$((cases + 1))
	[ -f "$root/setup/w2/answer/authorized_keys" ] && [ ! -s "$root/setup/w2/answer/authorized_keys" ] ||
		fail "with no key, the stick's authorized_keys is not there and empty" "$(ls -la "$root/setup/w2/answer")"
	cases=$((cases + 1))
	[ "$(grep -c '(display local)' "$root/setup/w2/install.conf" "$root/setup/w2/machine.conf" | grep -c ':1$')" = 2 ] ||
		fail "--screen gives both specs a window" "$(cat "$root/setup/w2/install.conf" "$root/setup/w2/machine.conf")"
	cases=$((cases + 1))
	[ "$(grep -c '(hostname "w2")' "$root/setup/w2/install.conf" "$root/setup/w2/machine.conf" | grep -c ':1$')" = 2 ] ||
		fail "the machine is named for its directory, so two installs are two machines" \
			"$(grep hostname "$root/setup/w2/install.conf" "$root/setup/w2/machine.conf")"
	cases=$((cases + 1))
	! grep -q '(display' "$root/setup/w/install.conf" "$root/setup/w/machine.conf" ||
		fail "without --screen neither spec has one" "$(cat "$root/setup/w/machine.conf")"
	expect 0 'machine on qemu-pc \(pc\): ok$' "$hull" check -f "$root/setup/w2/machine.conf" --backend pc
	expect 1 'an account name is 1 to 20' \
		env HOME="$root/setup/home" "$hull" setup windows --user 'a b' "$root/setup/win.iso" "$root/setup/w3"
	expect 1 'not a disc image' \
		env HOME="$root/setup/home" "$hull" setup windows "$root/setup/nope.iso" "$root/setup/w4"
	# --virtualbox: a VDI disk, the Guest Additions' disc -- here a
	# stand-in where `hull virtualbox fetch` keeps it -- a second CD, and
	# the first logon's script installing them before it powers off, their
	# drivers put in the store; --drivers' NetKVM on the stick and in the
	# store, for VirtualBox's virtio card, which machine.conf has. Refused
	# without --drivers, and with no Additions fetched.
	vbox_version=$(sed -n 's/^#define HULL_VBOX_VERSION "\(.*\)"/\1/p' engine/vbox.h)
	mkdir -p "$root/setup/cache/hull" "$root/setup/nocache"
	head -c 4096 /dev/zero > "$root/setup/cache/hull/virtualbox-$vbox_version-additions.iso"
	nk=
	for os in w11 w10; do
		for f in netkvm.inf netkvm.sys netkvm.cat netkvmp.exe; do
			nk="$nk NetKVM/$os/amd64/$f"
		done
	done
	python3 -I "$(dirname "$0")/iso_tree.py" "$root/setup/nk.iso" $nk
	expect 0 'install.conf installs Windows' \
		env HOME="$root/setup/home" XDG_CACHE_HOME="$root/setup/cache" "$hull" setup windows \
		--virtualbox --drivers "$root/setup/nk.iso" "$root/setup/win.iso" "$root/setup/wv"
	expect 0 '\(nic virtio\) \(vga vbox\)' cat "$root/setup/wv/machine.conf"
	expect 0 '(netkvm|NETKVM)( +(inf|INF)|\.inf)' mdir -i "$root/setup/wv/answer.img" ::/NetKVM/w11/amd64
	cases=$((cases + 1))
	tr -d '\r' < "$root/setup/wv/answer/hull-setup.ps1" |
		awk '/Guest Additions.*pnputil \/add-driver/ { g = NR } /pnputil \/add-driver .Join-Path .net/ { n = NR }
		     /^Register-ScheduledTask -TaskName .hull drivers. -Trigger .New-ScheduledTaskTrigger -AtStartup/ { t = NR }
		     /^Stop-Computer/ { s = NR } END { exit !(g && n && t && g < s && n < s && t < s) }' ||
		fail "the first logon's script does not put the Additions' and NetKVM's drivers in the store, and install them at every start" \
			"$(cat "$root/setup/wv/answer/hull-setup.ps1")"
	expect 0 'file format: vdi' qemu-img info "$root/setup/wv/disk.vdi"
	expect 0 'additions\.iso' cat "$root/setup/wv/install.conf"
	# Installed by qemu-pc onto the VDI, Setup nested under VirtualBox
	# being far too slow; run by virtualbox-pc after.
	expect 0 'image:\./disk\.vdi' cat "$root/setup/wv/install.conf"
	expect 0 'machine on qemu-pc \(pc\): ok$' "$hull" check -f "$root/setup/wv/install.conf" --backend pc
	expect 0 'machine on virtualbox-pc \(pc\): ok$' "$hull" check -f "$root/setup/wv/machine.conf" --backend virtualbox
	cases=$((cases + 1))
	tr -d '\r' < "$root/setup/wv/answer/hull-setup.ps1" |
		awk '/add-trusted-publisher/ { c = NR } /VBoxWindowsAdditions.exe.\) -ArgumentList .\/S./ { a = NR }
		     /^Stop-Computer/ { s = NR } END { exit !(c && a && c < a && a < s) }' ||
		fail "the first logon's script does not install the Guest Additions before powering off" \
			"$(cat "$root/setup/wv/answer/hull-setup.ps1")"
	expect 1 '--virtualbox needs --drivers' \
		env HOME="$root/setup/home" XDG_CACHE_HOME="$root/setup/cache" "$hull" setup windows \
		--virtualbox "$root/setup/win.iso" "$root/setup/wv2"
	expect 1 'not a virtio-win disc: no NetKVM/w11/amd64/netkvm.inf' \
		env HOME="$root/setup/home" XDG_CACHE_HOME="$root/setup/cache" "$hull" setup windows \
		--virtualbox --drivers "$root/setup/win.iso" "$root/setup/win.iso" "$root/setup/wv2"
	expect 1 'Guest Additions have not been fetched' \
		env HOME="$root/setup/home" XDG_CACHE_HOME="$root/setup/nocache" "$hull" setup windows \
		--virtualbox --drivers "$root/setup/nk.iso" "$root/setup/win.iso" "$root/setup/wv3"
	# --drivers: a virtio-win disc (iso_tree.py, the display driver and its
	# service for both releases) whose files go on the stick, not a second
	# CD of the install; the install on the standard VGA, machine.conf on
	# virtio-vga, and the first logon's script installing them before it
	# powers off; a disc without them refused, leaving nothing.
	vw=
	for os in w11 w10; do
		for f in viogpudo.inf viogpudo.sys viogpudo.cat vgpusrv.exe viogpuap.exe; do
			vw="$vw viogpudo/$os/amd64/$f"
		done
	done
	python3 -I "$(dirname "$0")/iso_tree.py" "$root/setup/vw.iso" $vw
	expect 0 'install.conf installs Windows' \
		env HOME="$root/setup/home" "$hull" setup windows --drivers "$root/setup/vw.iso" "$root/setup/win.iso" "$root/setup/w5"
	cases=$((cases + 1))
	! grep -q 'vw\.iso' "$root/setup/w5/install.conf" ||
		fail 'the driver disc is a second CD of the install' "$(cat "$root/setup/w5/install.conf")"
	# Each file on the stick at the disc's path, its bytes the disc's: the
	# fake disc's files name themselves.
	for f in $vw; do
		expect 0 "^$f" mtype -i "$root/setup/w5/answer.img" "::/$f"
	done
	cases=$((cases + 1))
	! grep -q vga "$root/setup/w5/install.conf" ||
		fail 'the install is on virtio-vga' "$(cat "$root/setup/w5/install.conf")"
	expect 0 '\(vga virtio\)\)\)\)$' cat "$root/setup/w5/machine.conf"
	expect 0 'machine on qemu-pc \(pc\): ok$' "$hull" check -f "$root/setup/w5/install.conf" --backend pc
	expect 0 'machine on qemu-pc \(pc\): ok$' "$hull" check -f "$root/setup/w5/machine.conf" --backend pc
	cases=$((cases + 1))
	tr -d '\r' < "$root/setup/w5/answer/hull-setup.ps1" |
		awk '/pnputil \/add-driver/ { d = NR } /vgpusrv.exe.\) -i$/ { v = NR } /^Stop-Computer/ { s = NR }
		     END { exit !(d && v && d < v && v < s) }' ||
		fail "the first logon's script does not install the driver and its service before powering off" \
			"$(cat "$root/setup/w5/answer/hull-setup.ps1")"
	cases=$((cases + 1))
	! grep -q 'vga\|vw.iso' "$root/setup/w/install.conf" "$root/setup/w/machine.conf" &&
		! grep -q pnputil "$root/setup/w/answer/hull-setup.ps1" &&
		! mdir -i "$root/setup/w/answer.img" ::/viogpudo > /dev/null 2>&1 ||
		fail "a setup without --drivers took a driver disc's part" "$(cat "$root/setup/w/install.conf")"
	python3 -I "$(dirname "$0")/iso_tree.py" "$root/setup/vw2.iso" viogpudo/w11/amd64/viogpudo.inf
	expect 1 'not a virtio-win disc: no viogpudo/w11/amd64/viogpudo.sys' \
		env HOME="$root/setup/home" "$hull" setup windows --drivers "$root/setup/vw2.iso" "$root/setup/win.iso" "$root/setup/w6"
	expect 1 'not a virtio-win disc' \
		env HOME="$root/setup/home" "$hull" setup windows --drivers "$root/setup/win.iso" "$root/setup/win.iso" "$root/setup/w7"
	cases=$((cases + 1))
	[ ! -e "$root/setup/w3" ] && [ ! -e "$root/setup/w4" ] &&
		[ ! -e "$root/setup/w6" ] && [ ! -e "$root/setup/w7" ] ||
		fail "a refused setup left a directory" "$(ls "$root/setup")"
	# hull setup freedos, its install measured by check-legacy: a file not
	# a 1.44 MB floppy, and a disk FAT16 cannot be, refused.
	expect 1 'not a 1.44 MB floppy image' "$hull" setup freedos "$root/setup/win.iso" "$root/setup/f1"
	head -c 1474560 /dev/zero > "$root/setup/boot.img"
	expect 1 'FreeDOS.s disk is 8 to 2047 MB' "$hull" setup freedos --size 4 "$root/setup/boot.img" "$root/setup/f2"
	cases=$((cases + 1))
	[ ! -e "$root/setup/f1" ] && [ ! -e "$root/setup/f2" ] ||
		fail "a refused freedos setup left a directory" "$(ls "$root/setup")"
	# hull setup reactos, its install measured by check-legacy: on a disc
	# shaped as ReactOS's (reactos_disc.py), the answer file switched on
	# and the menu starting setup, by both volumes, the rest of the menu
	# kept and the user's disc as it was; a disc not ReactOS's and a disk
	# too small refused, leaving nothing.
	python3 -I "$(dirname "$0")/reactos_disc.py" write "$root/setup/ros.iso"
	cp "$root/setup/ros.iso" "$root/setup/ros.orig"
	expect 0 'install.conf installs ReactOS' "$hull" setup reactos "$root/setup/ros.iso" "$root/setup/r"
	expect 0 '^UnattendSetupEnabled = yes' \
		python3 -I "$(dirname "$0")/reactos_disc.py" read "$root/setup/r/setup.iso" i386/unattend.inf
	expect 0 '^DefaultOS=Setup' \
		python3 -I "$(dirname "$0")/reactos_disc.py" read "$root/setup/r/setup.iso" freeldr.ini
	expect 0 '^BootType=ReactOSSetup' \
		python3 -I "$(dirname "$0")/reactos_disc.py" read "$root/setup/r/setup.iso" freeldr.ini
	# Its length rewritten in each volume's record: read by the old one,
	# the file would end in the sectors' zeros.
	cases=$((cases + 1))
	answer=$(python3 -I "$(dirname "$0")/reactos_disc.py" read "$root/setup/r/setup.iso" i386/unattend.inf | od -An -c)
	! printf '%s\n' "$answer" | grep -q '\\0' && printf '%s\n' "$answer" | tail -1 | grep -q '0  *\\r  *\\n *$' ||
		fail "the answer file's length is not what its records say" "$answer"
	cases=$((cases + 1))
	cmp -s "$root/setup/ros.iso" "$root/setup/ros.orig" ||
		fail "hull setup reactos changed the user's own disc" "$(cmp "$root/setup/ros.iso" "$root/setup/ros.orig")"
	expect 0 'machine on qemu-pc \(pc\): ok$' "$hull" check -f "$root/setup/r/install.conf" --backend pc
	expect 0 'machine on qemu-pc \(pc\): ok$' "$hull" check -f "$root/setup/r/machine.conf" --backend pc
	# Named for its folder, as New names a machine, "reactos" where the
	# folder's name is no hostname; --screen, in either place beside
	# --size, a window on the install and on the machine.
	expect 0 '\(hostname "r"\)' cat "$root/setup/r/install.conf" "$root/setup/r/machine.conf"
	cases=$((cases + 1))
	! grep -q 'display' "$root/setup/r/install.conf" "$root/setup/r/machine.conf" ||
		fail "hull setup reactos showed a screen unasked" "$(cat "$root/setup/r/install.conf")"
	expect 0 'installs ReactOS' "$hull" setup reactos --screen --size 2048 "$root/setup/ros.iso" "$root/setup/ros-2"
	expect 0 'installs ReactOS' "$hull" setup reactos --size 1024 --screen "$root/setup/ros.iso" "$root/setup/r_x"
	cases=$((cases + 1))
	[ "$(grep -c '(display local)' "$root/setup/ros-2/install.conf" "$root/setup/ros-2/machine.conf" \
		"$root/setup/r_x/install.conf" "$root/setup/r_x/machine.conf" | grep -c ':1$')" = 4 ] ||
		fail "hull setup reactos --screen showed no screen" "$(cat "$root/setup/ros-2/install.conf")"
	expect 0 '\(hostname "ros-2"\)' cat "$root/setup/ros-2/machine.conf"
	expect 0 '\(hostname "reactos"\)' cat "$root/setup/r_x/machine.conf"
	expect 0 'machine on qemu-pc \(pc\): ok$' "$hull" check -f "$root/setup/ros-2/machine.conf" --backend pc
	expect 2 'usage: hull setup reactos' "$hull" setup reactos --screen "$root/setup/ros.iso"
	# A disk's model and serial (J.4), what its ATA IDENTIFY answers: on
	# qemu's PC, said by the plan; longer than ATA gives, empty, on a CD
	# or on VirtualBox, refused at the plan. The guest's view is
	# check-pc's.
	ident='(medium (type disk) (source "image:./ros.iso") (model "SAMSUNG SSD PM830 2.5\" 7mm 128GB") (serial "S0TYNSACB76307"))'
	printf '(machine (backend pc) (source "media:disk") (media %s))\n' "$ident" > "$root/setup/ident.conf"
	expect 0 'media\.model: native: .*ata-MODEL_SERIAL' "$hull" plan -f "$root/setup/ident.conf" --explain
	expect 0 'machine on qemu-pc \(pc\): ok$' "$hull" check -f "$root/setup/ident.conf" --backend pc
	expect 1 'media\.serial: rejected: VirtualBox' \
		"$hull" check -f "$root/setup/ident.conf" --backend virtualbox-pc
	for wrong in '2|(type disk) (source "image:./ros.iso") (serial "123456789012345678901")|serial: is longer than ATA gives it' \
		'2|(type disk) (source "image:./ros.iso") (model "")|model: may not be empty' \
		'1|(type cdrom) (source "image:./ros.iso") (serial "X")|media\.serial: rejected: a model and serial are a disk'; do
		medium=${wrong#*|}
		printf '(machine (backend pc) (source "media:cdrom") (media (medium (type cdrom) (source "image:./ros.iso")) (medium %s)))\n' \
			"${medium%%|*}" > "$root/setup/ident.conf"
		expect "${wrong%%|*}" "${wrong##*|}" "$hull" check -f "$root/setup/ident.conf" --backend pc
	done
	expect 1 'not a ReactOS boot CD' "$hull" setup reactos "$root/setup/win.iso" "$root/setup/r1"
	expect 1 'ReactOS.s disk is 1024 to 32768 MB' \
		"$hull" setup reactos --size 100 "$root/setup/ros.iso" "$root/setup/r2"
	cases=$((cases + 1))
	[ ! -e "$root/setup/r1" ] && [ ! -e "$root/setup/r2" ] ||
		fail "a refused reactos setup left a directory" "$(ls -R "$root/setup/r1" "$root/setup/r2" 2>&1)"
	# hull setup msdos, its install measured by check-legacy on MS-DOS
	# 4.00: on a floppy shaped as a DOS boot floppy, the table read by a
	# reader sharing no code with hull -- one active partition from track 1
	# to the last whole cylinder of 16 heads and 63 sectors, its CHS saying
	# the same, 04h under 65536 sectors and 06h above, SYSLINUX's code --
	# the copy's AUTOEXEC.BAT running the floppy's FORMAT, and the user's
	# floppy as it was; a file not a floppy, a floppy with no FORMAT.COM
	# and a disk past 504 MB refused, leaving nothing.
	if [ -f /usr/lib/syslinux/mbr/mbr.bin ]; then
		mformat -C -f 1440 -i "$root/setup/dos.img" ::
		printf 'io' > "$root/setup/IO.SYS"
		printf 'format' > "$root/setup/FORMAT.COM"
		mcopy -i "$root/setup/dos.img" "$root/setup/IO.SYS" ::IO.SYS
		mattrib -i "$root/setup/dos.img" +s +h +r ::IO.SYS
		cp "$root/setup/dos.img" "$root/setup/noformat.img"
		mcopy -i "$root/setup/dos.img" "$root/setup/FORMAT.COM" ::FORMAT.COM
		cp "$root/setup/dos.img" "$root/setup/dos.orig"
		expect 0 'install.conf installs DOS' "$hull" setup msdos "$root/setup/dos.img" "$root/setup/d"
		expect 0 '^80 06 63 524097 0 1 1 519 15 63 syslinux$' python3 -I -c '
import struct, sys
mbr = open(sys.argv[1], "rb").read(512)
e = mbr[446:462]
def chs(b): return (b[2] | (b[1] & 0xc0) << 2, b[0], b[1] & 0x3f)
start, count = struct.unpack("<II", e[8:16])
code = open("/usr/lib/syslinux/mbr/mbr.bin", "rb").read()[:440] == mbr[:440]
assert mbr[510:] == b"\x55\xaa" and mbr[462:510] == bytes(48)
assert (start + count) * 512 == len(open(sys.argv[1], "rb").read())
print("%02x %02x %d %d %d %d %d %d %d %d %s" % ((e[0], e[4], start, count) + chs(e[1:4]) + chs(e[5:8])
      + ("syslinux" if code else "other",)))' "$root/setup/d/disk.img"
		expect 0 '^FORMAT C: /S <A:\\HULLY.TXT >COM1' mtype -i "$root/setup/d/setup.img" ::AUTOEXEC.BAT
		expect 0 '^Y' mtype -i "$root/setup/d/setup.img" ::HULLY.TXT
		# The power-off: INT 15h's 5307h with BX=1 and CX=3, then INT 20h.
		expect 0 'b8 07 53 31 db 43 31 c9 b1 03 cd 15 cd 20 ?$' \
			sh -c 'mtype -i "$1" ::HULLOFF.COM | od -An -tx1 | tr -s " \n" " "' sh "$root/setup/d/setup.img"
		cases=$((cases + 1))
		cmp -s "$root/setup/dos.img" "$root/setup/dos.orig" ||
			fail "hull setup msdos changed the user's own floppy" "$(cmp "$root/setup/dos.img" "$root/setup/dos.orig")"
		expect 0 'machine on qemu-pc \(pc\): ok$' "$hull" check -f "$root/setup/d/install.conf" --backend pc
		expect 0 'machine on qemu-pc \(pc\): ok$' "$hull" check -f "$root/setup/d/machine.conf" --backend pc
		expect 0 'install.conf installs DOS' "$hull" setup msdos --size 16 "$root/setup/dos.img" "$root/setup/d16"
		expect 0 '^80 04 63 32193$' python3 -I -c '
import struct, sys
e = open(sys.argv[1], "rb").read(512)[446:462]
print("%02x %02x %d %d" % ((e[0], e[4]) + struct.unpack("<II", e[8:16])))' "$root/setup/d16/disk.img"
		expect 1 'not a floppy image' "$hull" setup msdos "$root/setup/win.iso" "$root/setup/d1"
		expect 1 'no FORMAT.COM' "$hull" setup msdos "$root/setup/noformat.img" "$root/setup/d2"
		expect 1 'DOS.s disk is 2 to 504 MB' "$hull" setup msdos --size 600 "$root/setup/dos.img" "$root/setup/d3"
		cases=$((cases + 1))
		[ ! -e "$root/setup/d1" ] && [ ! -e "$root/setup/d2" ] && [ ! -e "$root/setup/d3" ] ||
			fail "a refused msdos setup left a directory" "$(ls -R "$root/setup/d1" "$root/setup/d2" "$root/setup/d3" 2>&1)"
	else
		printf 'cli: hull setup msdos not tried: no SYSLINUX MBR code\n'
	fi
	rm -rf "${root:?}/setup"
else
	printf 'cli: hull setup windows not tried: no mtools or qemu-img\n'
fi

# (graphics_card ...): the card's nodes in the machine, and its memory
# leased of dirigent before the command starts -- a dirigent of the test's,
# which has the first ask wait, one before it, and grants the next. A core
# of its own, as the init finds dirigent by the core's environment.
if ls /dev/nvidiactl /dev/dri/card* > /dev/null 2>&1; then
	mkdir -p "$root/card/run"
	chmod 700 "$root/card/run"
	printf '(machine (source "dir:/") (hostname "card") (graphics_card (memory "64M")) (command "sh" "-c" "ls -d /dev/nvidiactl /dev/dri 2> /dev/null | head -1; echo ran"))\n' \
		> "$root/card/card.conf"
	timeout 40 python3 -I -c '
import socket, sys
s = socket.socket(socket.AF_UNIX)
s.bind(sys.argv[1])
s.listen(1)
s.settimeout(30)
c, _ = s.accept()
c.settimeout(30)
f = c.makefile("rb")
try:
	for n in range(2):
		line = f.readline()
		if not line:
			break
		sys.stdout.write(line.decode())
		sys.stdout.flush()
		c.sendall(b"(ok (lease 1) (granted NIL) (before 1) (free 100))\n" if n == 0 else b"(ok (lease 1) (granted T))\n")
	f.readline()
except OSError:
	pass' "$root/card/dirigent" > "$root/card/asked" 2>&1 &
	faker=$!
	tries=0
	until [ -S "$root/card/dirigent" ] || [ "$tries" -ge 40 ]; do
		tries=$((tries + 1))
		sleep 0.25
	done
	out=$(XDG_RUNTIME_DIR="$root/card/run" DIRIGENT_SOCKET="$root/card/dirigent" \
		timeout 60 "$hull" run -f "$root/card/card.conf" 2>&1)
	wait "$faker"
	cases=$((cases + 1))
	{ printf '%s\n' "$out" | grep -q '^hull: waiting for 64 MiB of the graphics card, as dirigent leases it: 1 before it, 100 MiB free$' &&
	  printf '%s\n' "$out" | grep -q "^hull: the graphics card's memory is leased; the command starts$" &&
	  printf '%s\n' "$out" | grep -q '^/dev/' && printf '%s\n' "$out" | grep -q '^ran$' &&
	  [ "$(grep -cF "(lease (mib 64) (what \"hull card\") (directory \"$(cd "$root/card" && pwd -P)\"))" \
	       "$root/card/asked")" = 2 ]; } ||
		fail "a machine with the graphics card did not wait for dirigent's lease and then run" \
		     "$out
$(cat "$root/card/asked")"
	rm -rf "${root:?}/card"
else
	printf 'cli: (graphics_card ...) not tried: this host has no card nodes\n'
fi

# An appliance is a package handed on, so its images are its own files: an
# href out of it, up through "..", is refused, and so is an .ova holding a
# symbolic link, which would give the guest a file of the user's as a drive
# to read; nothing of the refused .ova is left in the cache.
mkdir -p "$root/appliance"
cat > "$root/appliance/out.ovf" <<'OVF'
<Envelope xmlns="http://schemas.dmtf.org/ovf/envelope/1" xmlns:ovf="http://schemas.dmtf.org/ovf/envelope/1" xmlns:rasd="http://schemas.dmtf.org/wbem/wscim/1/cim-schema/2/CIM_ResourceAllocationSettingData">
<References><File ovf:id="f1" ovf:href="../secret.img"/></References>
<DiskSection><Disk ovf:diskId="d1" ovf:fileRef="f1"/></DiskSection>
<VirtualSystem ovf:id="out"><VirtualHardwareSection>
<Item><rasd:HostResource>ovf:/disk/d1</rasd:HostResource><rasd:ResourceType>17</rasd:ResourceType></Item>
</VirtualHardwareSection></VirtualSystem></Envelope>
OVF
sed 's|\.\./secret\.img|disk.img|' "$root/appliance/out.ovf" > "$root/appliance/link.ovf"
ln -s ../secret.img "$root/appliance/disk.img"
: > "$root/secret.img"
(cd "$root/appliance" && tar -cf link.ova link.ovf disk.img)
expect 2 "out\.ovf: a drive's image, \.\./secret\.img, is outside the appliance" \
	"$hull" plan -f "$root/appliance/out.ovf"
expect 2 'link\.ova: holds a link or a device among its files' \
	env XDG_CACHE_HOME="$root/appliance/cache" "$hull" plan -f "$root/appliance/link.ova"
expect 0 'source "image:\./disk\.img"' "$hull" plan --resolved -f "$root/appliance/link.ovf"
# hull media import takes an .ova's disk apart into the user's files, so a
# disk that is a link is refused there too, and nothing is made.
ln -s ../secret.img "$root/appliance/box-disk1.vmdk"
(cd "$root/appliance" && tar -cf box.ova link.ovf box-disk1.vmdk)
# A colon in its name is no host's for tar to fetch it from.
cp "$root/appliance/box.ova" "$root/appliance/a:box.ova"
expect 1 'its disk, box-disk1\.vmdk, is a link or a device' sh -c 'cd "$1" && exec "$2" media import a:box.ova taken' \
	sh "$root/appliance" "$hull_abs"
expect 1 'its disk, box-disk1\.vmdk, is a link or a device' \
	"$hull" media import "$root/appliance/box.ova" "$root/appliance/taken"
cases=$((cases + 1))
[ ! -e "$root/appliance/taken" ] || fail 'a refused .ova import made its directory' "$(ls -A "$root/appliance/taken")"
cases=$((cases + 1))
[ -z "$(ls -A "$root/appliance/cache/hull/ova" 2>/dev/null)" ] ||
	fail 'a refused .ova was left in the cache' "$(ls -AR "$root/appliance/cache")"
rm -rf "${root:?}/appliance" "${root:?}/secret.img"

# --- a pc machine's run directory and its emulator's options -------------------

# With stand-ins for the emulators, which write down what they were given
# and end: what hull makes for a run and says to qemu, no machine booted. A
# core of its own, as a core keeps the PATH and cache it was started with.
stand=$root/stand
stand_hull=$(cd "$(dirname "$hull")" && pwd)/$(basename "$hull")
rm -rf "${stand:?}"
mkdir -p "$stand/bin" "$stand/run" "$stand/cache"
chmod 700 "$stand/run"
cat > "$stand/bin/qemu-system-aarch64" <<'STAND'
#!/bin/sh
printf '%s\n' "$@" > "${0%/*}/../args"
run=$(sed -n 's/.*file=\(.*\)\/pflash1\.img$/\1/p' "${0%/*}/../args")
[ -z "$run" ] || od -An -tx1 -N4 "$run/pflash1.img" >> "${0%/*}/../args"
STAND
chmod +x "$stand/bin/qemu-system-aarch64"
# hull with those emulators and that cache.
cat > "$stand/hull" <<STAND
#!/bin/sh
PATH='$stand/bin':\$PATH XDG_RUNTIME_DIR='$stand/run' XDG_CACHE_HOME='$stand/cache' exec '$stand_hull' "\$@"
STAND
chmod +x "$stand/hull"

# An arm64 program's flash, 64 MB, goes with its run; and the one (state
# DIR) holds is what the run starts from, the DIR's left as it was.
printf '\177ELF\002\001\001\000\000\000\000\000\000\000\000\000\002\000\267\000\001\000\000\000' > "$stand/prog.elf"
head -c 104 /dev/zero >> "$stand/prog.elf"
if [ -r /usr/share/AAVMF/AAVMF_CODE.fd ]; then
	printf '(machine (backend pc) (arch arm64) (source "image:./prog.elf"))\n' > "$stand/arm.conf"
	limit=60 expect 0 '' "$stand/hull" run -f "$stand/arm.conf"
	cases=$((cases + 1))
	grep -q 'if=pflash.*pflash1\.img$' "$stand/args" || fail "an arm64 program was given no flash of its own" "$(cat "$stand/args")"
	cases=$((cases + 1))
	[ -z "$(find "$stand/cache" -name 'pc-*')" ] ||
		fail "an arm64 program's run directory was left behind" "$(find "$stand/cache" -name 'pc-*' -exec ls -la {} +)"
	mkdir "$stand/kept"
	printf 'KEPT' > "$stand/kept/pflash1.img"
	printf '(machine (backend pc) (arch arm64) (source "image:./prog.elf") (tuning (pc (state "./kept"))))\n' > "$stand/arm.conf"
	limit=60 expect 0 '' "$stand/hull" run -f "$stand/arm.conf"
	cases=$((cases + 1))
	grep -q '4b 45 50 54' "$stand/args" || fail "an arm64 program's run did not start from the flash its (state DIR) holds" "$(cat "$stand/args")"
else
	printf 'cli: the flash of an arm64 program not measured: no AAVMF (qemu-efi-aarch64)\n'
fi

# A path with a comma in it reaches qemu whole, its commas doubled: a
# board's flash and eFuses written in place, (mutable direct), and what hull
# makes in a cache whose own path has one. swtpm, which cannot take one,
# is not asked to.
for emulator in qemu-system-xtensa qemu-system-x86_64; do
	printf '#!/bin/sh\nprintf "%%s\\n" "$@" > "%s"\n' "$stand/args" > "$stand/bin/$emulator"
	chmod +x "$stand/bin/$emulator"
done
esp=$(sed -n 's/^#define HULL_ESP_VERSION "\(.*\)"$/\1/p' "$(dirname "$0")/../engine/esp.h")
mkdir -p "$stand/ca,che/hull/esp-qemu-$esp/qemu/share/qemu" "$stand/run-comma" "$stand/my,board"
chmod 700 "$stand/run-comma"
sed -e "s|'$stand/run'|'$stand/run-comma'|; s|'$stand/cache'|'$stand/ca,che'|" \
	-e "s|exec |HULL_ESP_LORA_QEMU='$stand/bin/qemu-system-xtensa' exec |" "$stand/hull" > "$stand/hull-comma"
chmod +x "$stand/hull-comma"
head -c 1048576 /dev/zero | tr '\000' '\377' > "$stand/my,board/flash.bin"
printf '\351' | dd of="$stand/my,board/flash.bin" bs=1 seek=4096 conv=notrunc 2> /dev/null
head -c 124 /dev/zero > "$stand/my,board/chip.efuse"
printf '(machine (backend pc) (mutable direct) (source "image:./my,board/flash.bin") (tuning (pc (machine esp32) (efuse "./my,board/chip.efuse"))))\n' > "$stand/board.conf"
limit=60 expect 0 '' "$stand/hull-comma" run -f "$stand/board.conf"
cases=$((cases + 2))
grep -Fxq "file=$stand/my,,board/flash.bin,if=mtd,format=raw" "$stand/args" ||
	fail "a board's flash, its path with a comma" "$out $(cat "$stand/args")"
grep -q '^file=.*/my,,board/chip\.efuse,if=none,format=raw,id=efuse$' "$stand/args" ||
	fail "a board's eFuses, their path with a comma" "$(cat "$stand/args")"
printf '(machine (backend pc) (source "image:./my,board/flash.bin") (tuning (pc (machine esp32) (efuse "./my,board/chip.efuse") (wifi (ssid "s") (password "password")))))\n' > "$stand/board.conf"
limit=60 expect 0 '' "$stand/hull-comma" run -f "$stand/board.conf"
cases=$((cases + 1))
[ "$(grep -c "$stand/ca,,che/hull/pc-[A-Za-z0-9]*/\(flash\.bin\|efuse\.bin\|wifi\.txt\)" "$stand/args")" = 3 ] ||
	fail "a run's own files, the cache's path with a comma" "$out $(cat "$stand/args")"
printf '(machine (backend pc) (source "media:disk") (media (medium (type disk) (source "image:./prog.elf"))) (tuning (pc (machine q35) (tpm true))))\n' > "$stand/tpm.conf"
limit=60 expect 125 'takes no path with a comma' "$stand/hull-comma" run -f "$stand/tpm.conf"

# `hull exec ID -- usb LINE`: a line that does not fit is refused, saying
# the limit, not sent without its last words -- `out 1 HEX` without its HEX
# is an empty packet -- and an answer of `in`'s longest packet, 1023 bytes,
# comes back whole. The stand-in answers as the emulator's scripted host.
cat > "$stand/bin/qemu-system-xtensa" <<STAND
#!/usr/bin/env python3
import re, socket, sys
fd = [m for m in (re.search(r"id=usbhost,fd=(\d+)", a) for a in sys.argv) if m][0]
host = socket.socket(fileno=int(fd.group(1)))
host.settimeout(60)
for line in host.makefile("r"):
	with open("$stand/usb", "a") as heard:
		heard.write(line)
	host.sendall(b"data1 " + b"5a" * 1023 + b"\n" if line.startswith("in ") else
	             b"error no such line\n" if line.startswith("odd") else b"ack\n")
	if line.startswith("reset"):
		break
STAND
cp "$stand/my,board/flash.bin" "$stand/s3.bin"
printf '\351' | dd of="$stand/s3.bin" bs=1 conv=notrunc 2> /dev/null
printf '(machine (backend pc) (hostname "usbs3") (source "image:./s3.bin") (tuning (pc (machine esp32s3) (usb host))))\n' > "$stand/usb.conf"
timeout 90 "$stand/hull-comma" run -f "$stand/usb.conf" > "$stand/usb.out" 2>&1 &
usb_run=$!
tries=0
until "$stand/hull-comma" ps 2> /dev/null | grep -q '^usbs3 .*running' || [ "$tries" -ge 60 ]; do
	tries=$((tries + 1))
	sleep 0.5
done
packet=$(printf '%0128d' 0)
limit=20 expect 0 '^ack$' "$stand/hull-comma" exec usbs3 -- usb out 1 "$packet" data1
limit=20 expect 125 '510 bytes at most, and this is 612: not sent' \
	"$stand/hull-comma" exec usbs3 -- usb out 1 "$packet$packet$packet$packet$(printf '%088d' 0)" data1
limit=20 expect 0 '^data1 (5a){1023}$' "$stand/hull-comma" exec usbs3 -- usb in 1 1023
limit=20 expect 125 'no such line' "$stand/hull-comma" exec usbs3 -- usb odd
limit=20 expect 0 '^ack$' "$stand/hull-comma" exec usbs3 -- usb reset
wait "$usb_run"
cases=$((cases + 1))
[ "$(cat "$stand/usb")" = "out 1 $packet data1
in 1 1023
odd
reset" ] || fail "a line too long was sent to a board's USB host" "$(cat "$stand/usb" "$stand/usb.out")"
rm -rf "${stand:?}"

# The repair of a Windows disk without guestfish says so. Its script was
# written to a program that had often gone already, which ended hull by
# SIGPIPE with nothing said: one run in five of these.
cases=$((cases + 1))
truncate -s 1M "$dir/blank-disk.img"
tries=0
status=1
while [ "$tries" -lt 100 ] && [ "$status" -eq 1 ]; do
	tries=$((tries + 1))
	out=$(PATH=/nonexistent "$hull" media boot-driver "$dir/blank-disk.img" ahci 2>&1)
	status=$?
done
if [ "$status" -ne 1 ] || ! printf '%s\n' "$out" | grep -q 'is libguestfs-tools installed'; then
	fail 'media boot-driver without guestfish ends by saying so' "exit $status, run $tries: $out"
fi
rm -f "$dir/blank-disk.img"

printf 'cli: %u cases, %u failed\n' "$cases" "$failures"
[ "$failures" -eq 0 ]
