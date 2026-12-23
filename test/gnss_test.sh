#!/bin/sh
# gnss_test.sh -- a vm's GNSS receiver (project.md section 8.2, Airs: a
# GNSS receiver): `(gnss (air NAME))` gives the guest a serial port, ttyS0
# here, on which the core says NMEA 0183 once a second from where the
# machine stands on the air. The guest reads it raw with cat, as gpsd
# would; the air's origin is Stockholm's 59.3293 N 18.0686 E. Not placed,
# the receiver has no fix (RMC status V); placed 100 m east and 200 m north
# of the origin it is at 59.3310953 18.0703567, still; walked 60 m north in
# 20 s, 3 m/s, 5.83 knots, course 0, each fix where the walk had it at the
# fix's second, within 2 m; arrived, still again at 260 m north.
#
# Not part of `make check`, which needs no KVM: `make check-gnss` runs it.
# Every run is under `timeout`, the guest's cat under its own. Its core is
# its own, its runtime directory under $BUILD_DIR, removed at the end with
# what the machine printed.

set -u

hull=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
dir=${BUILD_DIR:?}/test/gnss
case $dir in
*/test/gnss) rm -rf -- "$dir" ;;
esac
mkdir -p "$dir/run"
dir=$(cd "$dir" && pwd)
XDG_RUNTIME_DIR=$dir/run
export XDG_RUNTIME_DIR
export HULL_CORE_IDLE=5
chmod 700 "$XDG_RUNTIME_DIR"
cases=0
failures=0
air=field-$$

fail() {
	failures=$((failures + 1))
	printf 'FAIL: %s\n' "$1"
	printf '%s\n' "$2" | sed 's/^/    /'
}

if [ ! -r /dev/kvm ] || [ ! -w /dev/kvm ] || [ ! -w /dev/vhost-vsock ]; then
	printf 'gnss: needs /dev/kvm and /dev/vhost-vsock open to this user\n'
	exit 1
fi
if ! command -v python3 > /dev/null; then
	printf 'gnss: skipped: the host has no python3, which reads the NMEA here\n'
	exit 0
fi

printf '(machine (source "dir:/") (backend vm) (mutable overlay) (network none) (hostname "rx") (gnss (air "%s")) (command "/bin/sh" "-c" "stty -F /dev/ttyS0 raw -echo; timeout 70 cat /dev/ttyS0"))\n' \
	"$air" > "$dir/rx.conf"

(cd / && timeout -k 2 110 "$hull" run -f "$dir/rx.conf" > "$dir/rx.out" 2>&1) &
rx=$!
# The guest reading: its first RMC, 40 s at most.
tries=0
until grep -q 'GPRMC' "$dir/rx.out" 2> /dev/null; do
	tries=$((tries + 1))
	[ "$tries" -lt 80 ] || break
	sleep 0.5
done
done_steps=""
"$hull" air "$air" origin 59.3293 18.0686 28 > "$dir/origin.out" 2>&1 && done_steps="origin"
sleep 4
"$hull" air "$air" place rx 100 200 > "$dir/place.out" 2>&1 && done_steps="$done_steps placed"
sleep 5
moved=$(date +%s.%N)
"$hull" air "$air" move rx 100 260 20 > "$dir/move.out" 2>&1 && done_steps="$done_steps moved"
sleep 26
wait $rx

cases=$((cases + 1))
[ "$done_steps" = "origin placed moved" ] ||
	fail "the origin, the place or the move was refused" "$done_steps: $(cat "$dir/origin.out" "$dir/place.out" "$dir/move.out")
$(tail -20 "$dir/rx.out")"

# Each RMC and GGA checked by its checksum, and what the walk says of
# each fix: V before it was placed; A, still, at 100 200; moving north at
# 3 m/s and where the walk had it; still at 100 260.
verdict=$(python3 -I - "$dir/rx.out" "$moved" << 'PY'
import math, sys, calendar

a = 6378137.0
f = 1 / 298.257223563
e2 = f * (2 - f)
lat0, lon0 = 59.3293, 18.0686
moved = float(sys.argv[2])

def radii(lat):
	s = math.sin(math.radians(lat))
	w = 1 - e2 * s * s
	return a * (1 - e2) / w ** 1.5, a / math.sqrt(w)

def metres(lat, lon):
	m, n = radii((lat0 + lat) / 2)
	return (math.radians(lon - lon0) * n * math.cos(math.radians((lat0 + lat) / 2)),
	        math.radians(lat - lat0) * m)

def degrees(text, hemisphere, width):
	v = int(text[:width]) + float(text[width:]) / 60
	return -v if hemisphere in "SW" else v

bad_sum = 0
void = 0
still = []
moving = []
arrived = []
gga = 0
for line in open(sys.argv[1], errors="replace"):
	at = line.find("$GP")
	if at < 0 or "*" not in line[at:]:
		continue
	body, _, tail = line[at + 1:].partition("*")
	total = 0
	for c in body:
		total ^= ord(c)
	if tail[:2] != "%02X" % total:
		bad_sum += 1
		continue
	field = body.split(",")
	if field[0] == "GPGGA" and field[6] == "1":
		gga += 1
	if field[0] != "GPRMC":
		continue
	if field[2] == "V":
		void += 1
		continue
	t = field[1]
	d = field[9]
	when = calendar.timegm((2000 + int(d[4:6]), int(d[2:4]), int(d[0:2]), int(t[0:2]), int(t[2:4]), int(t[4:6])))
	x, y = metres(degrees(field[3], field[4], 2), degrees(field[5], field[6], 3))
	knots = float(field[7])
	if knots == 0 and abs(y - 200) < 0.5:
		still.append((x, y))
	elif knots == 0 and abs(y - 260) < 0.5:
		arrived.append((x, y))
	else:
		expected = 200 + 3 * min(max(when - moved, 0), 20)
		moving.append((when - moved, x, y, expected, knots, field[8]))

print("sums", bad_sum)
print("void", void)
print("gga", gga)
print("still", len(still), "off", len([p for p in still if abs(p[0] - 100) > 0.1]))
print("arrived", len(arrived))
off = [m for m in moving if abs(m[1] - 100) > 2 or abs(m[2] - m[3]) > 2]
fast = [m for m in moving if 0 < m[0] < 19 and (abs(m[4] - 5.83) > 0.01 or m[5] != "0.0")]
print("moving", len(moving), "off", len(off), "speed", len(fast))
for m in moving:
	print("  t=%.1f x=%.2f y=%.2f walk=%.2f knots=%.2f course=%s" % m)
PY
)
nmea=$(grep -a 'GPRMC' "$dir/rx.out" | head -60)
cases=$((cases + 1))
printf '%s\n' "$verdict" | grep -qx 'sums 0' && printf '%s\n' "$verdict" | grep -q '^gga [1-9]' ||
	fail "a sentence's checksum was wrong, or no GGA had a fix" "$verdict"
cases=$((cases + 1))
printf '%s\n' "$verdict" | grep -q '^void [1-9]' ||
	fail "not yet placed, the receiver did not say status V" "$verdict
$nmea"
cases=$((cases + 1))
printf '%s\n' "$verdict" | grep -Eq '^still [1-9][0-9]* off 0$' ||
	fail "placed at 100 200 and still, the receiver was not there" "$verdict
$nmea"
cases=$((cases + 1))
printf '%s\n' "$verdict" | grep -Eq '^moving (1[5-9]|2[0-9]) off 0 speed 0$' ||
	fail "walking north at 3 m/s for 20 s, the fixes did not follow the walk within 2 m at 5.83 knots, course 0" \
		"$verdict"
cases=$((cases + 1))
printf '%s\n' "$verdict" | grep -q '^arrived [1-9]' ||
	fail "arrived at 100 260, the receiver was not still there" "$verdict"

case $dir in
*/test/gnss) rm -rf -- "$dir" ;;
esac
printf 'gnss: %u cases, %u failed\n' "$cases" "$failures"
[ "$failures" -eq 0 ]
