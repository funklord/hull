#!/bin/sh
# modem_test.sh -- a cellular modem a vm sees, (modem mbim) (project.md
# section 4.13, A modem): hull modem-device's USB MBIM device, by usbredir
# on the guest's xHCI. The guest, the host's own system read-only beneath an
# overlay, booting the host's kernel for cdc_mbim, must find the device by
# its ids and name, bind cdc_mbim to it, and have /dev/cdc-wdm0 and a wwan
# link; then MBIM 1.0 spoken on that node by test/modem_mbim.py, with no
# mbimcli on the host: opened, the SIM ready with its IMSI, the radio on,
# registered at home on 001-01, attached, a bearer on "internet" and its
# IPv4 configuration, wwan0 given it and a DNS question answered over the
# bearer, and one on "refused" turned down by cause 33; and the attach and
# the activation told unasked by INDICATE_STATUS, as a module tells them.
# Then, where the host has mbimcli, libmbim's own client by mbim-proxy:
# caps, attach, connect, IP configuration, and the refused APN.
#
# Not in `make check`, which needs no KVM: `make check-modem` runs it. Its
# machine is under `timeout` and its script ends by itself; its core is its
# own, its runtime directory under $BUILD_DIR, removed at the end.

set -u

hull=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
dir=${BUILD_DIR:?}/test/modem
case $dir in
*/test/modem) rm -rf -- "$dir" ;;
esac
mkdir -p "$dir/run"
dir=$(cd "$dir" && pwd)
XDG_RUNTIME_DIR=$dir/run
export XDG_RUNTIME_DIR
export HULL_CORE_IDLE=2
chmod 700 "$XDG_RUNTIME_DIR"
cases=0
failures=0

fail() {
	failures=$((failures + 1))
	printf 'FAIL: %s\n' "$1"
	printf '%s\n' "$2" | sed 's/^/    /'
}

if [ ! -r /dev/kvm ] || [ ! -w /dev/kvm ]; then
	printf 'modem: needs /dev/kvm open to this user\n'
	exit 1
fi

printf '(machine (source "dir:/") (backend vm) (mutable overlay) (network none) (modem mbim) (command "/bin/sh" "-c" "sleep 4; dmesg | grep -E %s; ls /dev/cdc-wdm*; ip -br link | grep -o %s; timeout 45 python3 %s"))\n' \
	"'idVendor=1209, idProduct=0001|Product: hull MBIM modem|cdc_mbim.*cdc-wdm0'" "'^wwan[0-9]*'" \
	"$(cd "$(dirname "$0")" && pwd)/modem_mbim.py" > "$dir/m.conf"
out=$(cd / && timeout -k 3 120 "$hull" run -f "$dir/m.conf" 2>&1)
got=$?

cases=$((cases + 1))
[ "$got" = 0 ] &&
	printf '%s\n' "$out" | grep -q 'idVendor=1209, idProduct=0001' &&
	printf '%s\n' "$out" | grep -q 'Product: hull MBIM modem' &&
	printf '%s\n' "$out" | grep -q 'cdc_mbim.*cdc-wdm0: USB WDM device' &&
	printf '%s\n' "$out" | grep -qx '/dev/cdc-wdm0' &&
	printf '%s\n' "$out" | grep -qx 'wwan0' ||
	fail "the guest did not bind cdc_mbim to hull's modem" "exit $got
$out"
cases=$((cases + 1))
for line in 'open=80000001 0' 'caps=0 359999000000001' 'sim=0 1 001010123456789' 'radio=0 1' \
	'register=0 3 00101 hull' 'attach=0 2' 'connect=0 1' 'ip=0 f 10.64.64.2/24 via 10.64.64.1 mtu 1500'; do
	printf '%s\n' "$out" | grep -qx "$line" || { fail "MBIM did not answer \`$line'" "$out"; break; }
done
cases=$((cases + 1))
printf '%s\n' "$out" | grep -q '^dns=answered rcode [0-9]*$' ||
	fail "a DNS question over the bearer was not answered: no data both ways" "$out"
cases=$((cases + 1))
printf '%s\n' "$out" | grep -q '^refused=2 [0-9]* cause 33$' ||
	fail "a bearer on APN refused was not turned down by cause 33" "$out"
cases=$((cases + 1))
printf '%s\n' "$out" | grep -qx 'indications=10,12' ||
	fail "the attach and the bearer's activation were not indicated, unasked, as a module does" "$out"
# A bearer the network takes down (APN "drop", 3 s after it came up), told
# unasked: CONNECT indicated deactivated, by 3GPP's cause 36.
cases=$((cases + 1))
printf '%s\n' "$out" | grep -qx 'drop_connect=0 1' && printf '%s\n' "$out" | grep -qx 'dropped=3 cause 36' ||
	fail "a bearer the network took down was not indicated deactivated, cause 36" "$out"
# The independent client, where the host has it: mbimcli by mbim-proxy,
# as a modem helper drives one, the device kept open between commands.
if command -v mbimcli > /dev/null 2>&1; then
	printf 'sleep 4\nfor q in --query-device-caps --attach-packet-service --connect=access-string=internet --query-ip-configuration=0 --connect=access-string=refused; do echo "== $q"; timeout 15 mbimcli -p -d /dev/cdc-wdm0 $q 2>&1; done\n' \
		> "$dir/mbimcli.sh"
	printf '(machine (source "dir:/") (backend vm) (mutable overlay) (network none) (modem mbim) (command "/bin/sh" "%s/mbimcli.sh"))\n' \
		"$dir" > "$dir/mbimcli.conf"
	said=$(cd / && timeout -k 3 150 "$hull" run -f "$dir/mbimcli.conf" 2>&1)
	cases=$((cases + 1))
	for line in "Ctrl caps: 'none'" "Device ID: '359999000000001'" 'Successfully attached to packet service' \
		'Successfully connected' "Activation state: 'activated'" "IP \\[0\\]: '10.64.64.2/24'" "Gateway: '10.64.64.1'" \
		"MTU: '1500'"; do
		printf '%s\n' "$said" | grep -q "$line" || { fail "mbimcli did not find \`$line'" "$said"; break; }
	done
	cases=$((cases + 1))
	printf '%s\n' "$said" | sed -n '/^== --connect=access-string=refused/,$p' | grep -q 'operation failed: Failure' ||
		fail "mbimcli's bearer on APN refused was not refused" "$said"
else
	printf 'modem: mbimcli not on this host: the independent client skipped (libmbim-utils)\n'
fi
# (modem at): an AT tty beside ECM, as netcfgd-modem-at drives a module of
# the Quectel EG916Q-GL's class. The guest binds cdc_acm and cdc_ether to
# it; on /dev/ttyACM0, by test/modem_at.py, what that helper sends is
# answered; a context activated brings usb0's carrier up, its address comes
# by DHCP from the module, a DNS question is answered over it, and the
# carrier drops with the context; one on "refused" is turned down by its
# cause, which AT+CEER says. More than eight exchanges: cdc_acm keeps 16
# reads waiting, which the device must keep and answer in order.
printf '(machine (source "dir:/") (backend vm) (mutable overlay) (network none) (modem at) (command "/bin/sh" "-c" "sleep 4; dmesg | grep -E %s; ls /dev/ttyACM*; timeout 100 python3 -u %s"))\n' \
	"'Product: hull AT modem|cdc_acm.*ttyACM0: USB ACM device|cdc_ether.*usb0: register'" \
	"$(cd "$(dirname "$0")" && pwd)/modem_at.py" > "$dir/at.conf"
said=$(cd / && timeout -k 3 160 "$hull" run -f "$dir/at.conf" 2>&1)
cases=$((cases + 1))
printf '%s\n' "$said" | grep -q 'Product: hull AT modem' &&
	printf '%s\n' "$said" | grep -q 'cdc_acm.*ttyACM0: USB ACM device' &&
	printf '%s\n' "$said" | grep -q 'cdc_ether.*usb0: register' &&
	printf '%s\n' "$said" | grep -qx '/dev/ttyACM0' ||
	fail "the guest did not bind cdc_acm and cdc_ether to hull's AT modem" "$said"
cases=$((cases + 1))
for line in 'pin=+CPIN: READY|OK' 'iccid=+QCCID: 89010100000000000001|OK' 'cgreg=+CGREG: 0,1|OK' 'cgatt=+CGATT: 1|OK' \
	'defined=+CGDCONT: 1,"IP","internet","0.0.0.0",0,0|OK' 'activate=OK' \
	'params=+CGCONTRDP: 1,5,"internet","10.64.64.2.255.255.255.0","10.64.64.1","10.64.64.1","0.0.0.0"|OK'; do
	printf '%s\n' "$said" | grep -qxF "$line" || { fail "AT did not answer \`$line'" "$said"; break; }
done
cases=$((cases + 1))
printf '%s\n' "$said" | grep -qx 'carrier=1' && printf '%s\n' "$said" | grep -qx 'dhcp=10.64.64.2' &&
	printf '%s\n' "$said" | grep -q '^dns=answered rcode [0-9]*$' && printf '%s\n' "$said" | grep -qx 'carrier_after=0' ||
	fail "usb0 was not up with the context, its lease and data both ways, and down after" "$said"
# The lease names the module's resolvers, as an EG916Q-GL's does ones that
# answer nothing, and no search domain: never the host's resolv.conf.
cases=$((cases + 1))
printf '%s\n' "$said" | grep -qx 'lease_dns=192.0.2.3 192.0.2.4 domain=' ||
	fail "usb0's DHCP lease named other resolvers than the module's, or a search domain" "$said"
cases=$((cases + 1))
printf '%s\n' "$said" | grep -qxF 'refuse=+CME ERROR: requested service option not subscribed' &&
	printf '%s\n' "$said" | grep -qxF 'ceer=+CEER: Requested service option not subscribed|OK' ||
	fail "a context on APN refused was not turned down with its cause" "$said"
# And one the network takes down: +CGEV reported, usb0's carrier gone, the cause.
cases=$((cases + 1))
printf '%s\n' "$said" | grep -qx 'drop_up=OK' && printf '%s\n' "$said" | grep -qxF 'cgev=+CGEV: NW PDN DEACT 1' &&
	printf '%s\n' "$said" | grep -qx 'carrier_dropped=0' &&
	printf '%s\n' "$said" | grep -qxF 'ceer_dropped=+CEER: Regular deactivation|OK' ||
	fail "a context the network took down was not reported, its carrier dropped and its cause said" "$said"
cases=$((cases + 1))
left=$(ls "$dir/run/hull" 2> /dev/null | grep '^qemu-')
[ -z "$left" ] || fail "the machine's directory was left behind" "$left"

case $dir in
*/test/modem) rm -rf -- "$dir" ;;
esac
printf 'modem: %u cases, %u failed\n' "$cases" "$failures"
[ "$failures" -eq 0 ]
