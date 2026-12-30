/*
 * spec_test.c -- hull.conf held to Appendix J.
 *
 * Every refusal is checked for its status, its offset and its path, so a
 * refusal of the right file for the wrong reason fails. The examples in
 * project.md are read from it, given as the first argument: each
 * ```scheme block is a whole file and must open, so the document cannot
 * show a hull.conf the parser refuses.
 */

#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "spec.h"

static unsigned cases;
static unsigned failures;

#define FAIL(...) do { \
	failures++; \
	printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); \
	printf("\n"); \
} while (0)

static void accept(int line, const char *text, size_t length)
{
	hull_spec       spec;
	hull_spec_error error;

	cases++;
	if (hull_spec_open(&spec, (const uint8_t *)text, length, &error) != HULL_SPEC_OK) {
		failures++;
		printf("FAIL %s:%d: refused at %u, %s: %s\n", __FILE__, line, error.offset,
		       error.path, error.reason);
	}
}

/* Refused with `want`, at `offset`, naming `path`. */
static void refuse(int line, const char *text, size_t length, hull_spec_status want,
                   uint32_t offset, const char *path)
{
	hull_spec        spec;
	hull_spec_error  error;
	hull_spec_status got;

	cases++;
	got = hull_spec_open(&spec, (const uint8_t *)text, length, &error);
	if (got != want || error.offset != offset || strcmp(error.path, path) != 0) {
		failures++;
		printf("FAIL %s:%d: status %d at %u, %s (%s); wanted %d at %u, %s\n",
		       __FILE__, line, (int)got, error.offset, error.path,
		       error.reason != NULL ? error.reason : "no reason", (int)want, offset, path);
	}
}

/* Refused at the first place `at` appears in `text`. */
static void refuse_at(int line, const char *text, size_t length, hull_spec_status want,
                      const char *at, const char *path)
{
	const char *where = strstr(text, at);

	if (where == NULL) {
		cases++;
		failures++;
		printf("FAIL %s:%d: `%s` is not in the case\n", __FILE__, line, at);
		return;
	}
	refuse(line, text, length, want, (uint32_t)(where - text), path);
}

#define OK(text) accept(__LINE__, text, sizeof text - 1)
#define NO(text, status, at, path) \
	refuse_at(__LINE__, text, sizeof text - 1, HULL_SPEC_ERR_##status, at, path)

/* Most cases need a machine around them; this one has its source. */
#define M(rest) "(machine (source \"dir:.\")" rest ")"

static void test_file(void)
{
	OK("(machine (source \"dir:./rootfs\"))");
	OK("; a comment\n(machine\n  (source \"dir:.\")  ; and another\n)\n");
	OK("(build (base \"dir:.\"))");
	OK("(machine (source \"a\")) (build (base \"b\"))");
	OK("(machines (web (source \"a\")) (db (source \"b\")))");

	NO("", MISSING, "", "");
	NO("; nothing but a comment\n", MISSING, "", "");
	refuse(__LINE__, "(machine", 8u, HULL_SPEC_ERR_SYNTAX, 0u, "");
	NO("machine", SHAPE, "machine", "");
	NO("(volume)", UNKNOWN, "volume", "volume");
	NO("(machine (source \"a\")) (machine (source \"b\"))", DUPLICATE,
	   "(machine (source \"b\"", "machine");
	NO("(machine (source \"a\")) (machines (web (source \"b\")))", SHAPE,
	   "(machines", "machines");
	NO("(machines)", SHAPE, "(machines", "machines");
	/* Start order: (after ...) names siblings, none itself, in no ring;
	 * (ready ...) is a command or a port, its interval and timeout durations; and
	 * neither is a lone machine's, which has no others to order. */
	OK("(machines (web (source \"a\") (after db cache)) (db (source \"b\")"
	   " (ready (command \"pg_isready\") (interval \"2s\") (timeout \"1m\")))"
	   " (cache (source \"c\") (after db)))");
	NO("(machines (web (source \"a\") (after dbx)) (db (source \"b\")))", VALUE, "dbx",
	   "machines.web.after");
	NO("(machines (web (source \"a\") (after web)))", VALUE, "web)", "machines.web.after");
	NO("(machines (a (source \"a\") (after c)) (b (source \"b\") (after a))"
	   " (c (source \"c\") (after b)) (d (source \"d\")))", VALUE, "(after c", "machines.a.after");
	NO("(machines (web (source \"a\") (after)))", SHAPE, "(after", "machines.web.after");
	NO("(machines (web (source \"a\") (after \"db\")) (db (source \"b\")))", SHAPE, "\"db\"",
	   "machines.web.after");
	NO("(machines (db (source \"b\") (ready (interval \"1s\"))))", MISSING, "(ready",
	   "machines.db.ready");
	/* Or a port of its own, one way and not both. */
	OK("(machines (db (source \"b\") (ready (port 5432) (timeout \"30s\"))))");
	NO("(machines (db (source \"b\") (ready (command \"x\") (port 5432))))", SHAPE, "(port",
	   "machines.db.ready");
	NO("(machines (db (source \"b\") (ready (port 70000))))", VALUE, "70000",
	   "machines.db.ready.port");
	NO("(machines (db (source \"b\") (ready (command \"x\") (timeout \"5\"))))", VALUE, "\"5\"",
	   "machines.db.ready.timeout");
	NO(M("(after db)"), SHAPE, "(after", "machine.after");
	NO(M("(ready (command \"x\"))"), SHAPE, "(ready", "machine.ready");
	/* And which of them ends the run. */
	OK("(machines (test (source \"a\") (ends_run true)) (db (source \"b\")))");
	NO("(machines (test (source \"a\") (ends_run yes)) (db (source \"b\")))", VALUE, "yes",
	   "machines.test.ends_run");
	NO(M("(ends_run true)"), SHAPE, "(ends_run", "machine.ends_run");
	OK("(machines (app (source \"a\") (after migrate)) (migrate (source \"b\") (ready (ended true))))");
	NO("(machines (a (source \"a\")) (b (source \"b\") (ready (ended true) (port 80))))", SHAPE,
	   "(ended", "machines.b.ready");
	/* Arguments are what an image's entrypoint is given: not with a command. */
	OK(M("(arguments \"-c\" \"max_connections=50\")"));
	NO(M("(command \"a\") (arguments \"b\")"), SHAPE, "(arguments", "machine.arguments");
}

static void test_values(void)
{
	/* The key's own shape. */
	NO("(machine (source \"a\") (colour red))", UNKNOWN, "colour", "machine.colour");
	NO("(machine (source \"a\") (source \"b\"))", DUPLICATE, "(source \"b\")",
	   "machine.source");
	NO("(machine (ssh true))", MISSING, "(machine", "machine.source");
	NO("(machine (source \"a\") ssh)", SHAPE, "ssh", "machine");
	NO("(machine (source \"a\") ())", SHAPE, "()", "machine");
	NO("(machine (source \"a\") (\"ssh\" true))", SHAPE, "(\"ssh\"", "machine");

	/* One string. */
	NO("(machine (source dir))", SHAPE, "dir", "machine.source");
	NO("(machine (source \"a\" \"b\"))", SHAPE, "\"b\"", "machine.source");
	NO("(machine (source))", SHAPE, "(source)", "machine.source");
	NO("(machine (source \"\"))", VALUE, "\"\"", "machine.source");
	OK(M("(workdir \"/app\")"));
	NO(M("(workdir \"app\")"), VALUE, "\"app\"", "machine.workdir");
	OK(M("(hostname \"web-1\")"));
	NO(M("(hostname \"Web\")"), VALUE, "\"Web\"", "machine.hostname");
	NO(M("(hostname \"-web\")"), VALUE, "\"-web\"", "machine.hostname");

	/* Strings. */
	OK(M("(command \"./server\" \"--port\" \"80\" \"\")"));
	NO(M("(command)"), SHAPE, "(command)", "machine.command");
	NO(M("(command \"a\" b)"), SHAPE, "b)", "machine.command");

	/* Symbols, from an open set and from a closed one. */
	OK(M("(arch arm64) (backend qemu) (fidelity inotify flock)"));
	OK(M("(fidelity)"));
	NO(M("(arch Arm64)"), VALUE, "Arm64", "machine.arch");
	NO(M("(arch \"arm64\")"), SHAPE, "\"arm64\"", "machine.arch");
	OK(M("(security (allow CAP_NET_ADMIN 0000:01:00.0))"));
	OK(M("(mutable overlay) (restart on-failure) (on_disconnect keep)"));
	NO(M("(mutable sometimes)"), VALUE, "sometimes", "machine.mutable");
	/* (network nat) names the default, a network of the machine's own. */
	OK(M("(network nat)"));
	OK(M("(network host)"));
	OK(M("(network none)"));
	/* (network bridge), hull's own bridge or the host bridge (bridge NAME)
	 * names; the name only beside it, and an interface's. */
	OK(M("(network bridge)"));
	OK(M("(network bridge) (bridge \"br0\")"));
	NO(M("(network wired)"), VALUE, "wired", "machine.network");
	NO(M("(bridge \"br0\")"), VALUE, "\"br0\"", "machine.bridge");
	NO(M("(network nat) (bridge \"br0\")"), VALUE, "\"br0\"", "machine.bridge");
	NO(M("(network bridge) (bridge \"a/b\")"), VALUE, "\"a/b\"", "machine.bridge");
	NO(M("(network bridge) (bridge \"sixteen-chars-xx\")"), VALUE, "\"sixteen-chars-xx\"",
	   "machine.bridge");
	/* (devices ...), section 4.13: a USB device by its ids, its serial
	 * beside them, or its port; nodes by an absolute path. */
	OK(M("(devices (usb (device (vendor \"0403\") (product \"6001\"))))"));
	OK(M("(devices (usb (device (vendor \"0403\") (product \"6001\") (serial \"A10K\"))"
	     " (device (port \"1-4.2\"))))"));
	OK(M("(devices (usb (device (vendor \"0483\") (product \"374B\") (port \"3-1\"))))"));
	OK(M("(devices (serial \"/dev/ttyUSB0\" \"/dev/serial/by-id/x\") (parallel \"/dev/parport0\")"
	     " (node \"/dev/gpiochip0\"))"));
	NO(M("(devices (usb (device (vendor \"0403\"))))"), SHAPE, "(vendor ",
	   "machine.devices.usb.device.vendor");
	NO(M("(devices (usb (device (product \"6001\"))))"), SHAPE, "(product ",
	   "machine.devices.usb.device.product");
	NO(M("(devices (usb (device (port \"1-2\") (serial \"A\"))))"), SHAPE, "(serial ",
	   "machine.devices.usb.device.serial");
	NO(M("(devices (usb (device)))"), MISSING, "(device)", "machine.devices.usb.device");
	NO(M("(devices (usb (device (vendor \"403\") (product \"6001\"))))"), VALUE, "\"403\"",
	   "machine.devices.usb.device.vendor");
	NO(M("(devices (usb (device (vendor \"04g3\") (product \"6001\"))))"), VALUE, "\"04g3\"",
	   "machine.devices.usb.device.vendor");
	NO(M("(devices (usb (device (port \"1\"))))"), VALUE, "\"1\"", "machine.devices.usb.device.port");
	NO(M("(devices (usb (device (port \"1-\"))))"), VALUE, "\"1-\"", "machine.devices.usb.device.port");
	NO(M("(devices (usb (device (port \"1-2.\"))))"), VALUE, "\"1-2.\"",
	   "machine.devices.usb.device.port");
	NO(M("(devices (serial \"ttyUSB0\"))"), VALUE, "\"ttyUSB0\"", "machine.devices.serial");
	NO(M("(devices (node))"), SHAPE, "(node)", "machine.devices.node");
	NO(M("(devices (usb))"), SHAPE, "(usb)", "machine.devices.usb");
	OK(M("(devices (pci \"0000:01:00.0\" \"0000:3b:00.1\"))"));
	OK(M("(tuning (qemu (iommu true)))"));
	NO(M("(tuning (qemu (iommu yes)))"), VALUE, "yes", "machine.tuning.qemu.iommu");
	NO(M("(devices (pci \"01:00.0\"))"), VALUE, "\"01:00.0\"", "machine.devices.pci");
	NO(M("(devices (pci \"0000:01:00.A\"))"), VALUE, "\"0000:01:00.A\"", "machine.devices.pci");
	/* A GPIO chip and an I2C bus, by vhost-device (section 4.13). */
	OK(M("(devices (gpio \"/dev/gpiochip0\") (i2c (bus (path \"/dev/i2c-1\") (clients \"0x50\" \"0x1A\"))))"));
	NO(M("(devices (gpio \"gpiochip0\"))"), VALUE, "\"gpiochip0\"", "machine.devices.gpio");
	NO(M("(devices (i2c (bus (path \"/dev/i2c-1\") (clients \"0x78\"))))"), VALUE, "\"0x78\"",
	   "machine.devices.i2c.bus.clients");
	NO(M("(devices (i2c (bus (path \"/dev/i2c-1\") (clients \"80\"))))"), VALUE, "\"80\"",
	   "machine.devices.i2c.bus.clients");
	NO(M("(devices (spi \"/dev/spidev0.0\"))"), UNKNOWN, "spi", "machine.devices.spi");
	/* Root mode's (section 7): the kinds a path names, and no other. */
	OK(M("(devices (root (node \"/dev/mem\") (serial \"/dev/ttyS0\")))"));
	NO(M("(devices (root (usb (device (port \"1-2\")))))"), UNKNOWN, "usb",
	   "machine.devices.root.usb");
	NO(M("(devices (root (node \"mem\")))"), VALUE, "\"mem\"", "machine.devices.root.node");
	NO(M("(restart)"), SHAPE, "(restart)", "machine.restart");

	/* Booleans. */
	OK(M("(ssh false)"));
	NO(M("(ssh yes)"), VALUE, "yes", "machine.ssh");
	NO(M("(ssh true false)"), SHAPE, "false", "machine.ssh");

	/* Numbers. */
	OK(M("(cpus 1)"));
	OK(M("(cpus 4294967295)"));
	NO(M("(cpus 4294967296)"), VALUE, "4294967296", "machine.cpus");
	NO(M("(cpus 0)"), VALUE, "0)", "machine.cpus");
	NO(M("(cpus 02)"), VALUE, "02", "machine.cpus");
	NO(M("(cpus -2)"), VALUE, "-2", "machine.cpus");
	NO(M("(cpus \"4\")"), SHAPE, "\"4\"", "machine.cpus");
	OK(M("(tuning (emu (cores_scale 1.5)))"));
	OK(M("(tuning (emu (boot_limit 1800)))"));
	NO(M("(tuning (emu (boot_limit 0)))"), VALUE, "0)", "machine.tuning.emu.boot_limit");
	OK(M("(tuning (emu (cores_scale 0.5)))"));
	NO(M("(tuning (emu (cores_scale 0.0)))"), VALUE, "0.0", "machine.tuning.emu.cores_scale");
	NO(M("(tuning (emu (cores_scale 1.)))"), VALUE, "1.", "machine.tuning.emu.cores_scale");
	NO(M("(tuning (emu (cores_scale 01)))"), VALUE, "01", "machine.tuning.emu.cores_scale");

	/* Sizes and durations. */
	OK(M("(memory \"2G\")"));
	OK(M("(memory \"1024\")"));
	NO(M("(memory \"2g\")"), VALUE, "\"2g\"", "machine.memory");
	NO(M("(memory \"0G\")"), VALUE, "\"0G\"", "machine.memory");
	NO(M("(memory \"G\")"), VALUE, "\"G\"", "machine.memory");
	NO(M("(memory \"2GB\")"), VALUE, "\"2GB\"", "machine.memory");
	NO(M("(memory 2G)"), SHAPE, "2G", "machine.memory");

	/* The kernel's two shapes. */
	OK(M("(tuning (vm (kernel bundled)))"));
	OK(M("(tuning (vm (kernel fetched)))"));
	OK(M("(tuning (vm (kernel \"path:./bzImage\")))"));
	NO(M("(tuning (vm (kernel \"./bzImage\")))"), VALUE, "\"./bzImage\"",
	   "machine.tuning.vm.kernel");
	NO(M("(tuning (vm (kernel \"path:\")))"), VALUE, "\"path:\"", "machine.tuning.vm.kernel");
	NO(M("(tuning (vm (kernel other)))"), VALUE, "other", "machine.tuning.vm.kernel");
	NO(M("(tuning (vm (kernel)))"), SHAPE, "(kernel)", "machine.tuning.vm.kernel");
}

static void test_records(void)
{
	/* A plural key holds its singular entries. */
	OK(M("(ports (port (host 8080) (guest 80)) (port (host 53) (guest 53) (proto udp)))"));
	OK(M("(ports)"));
	/* (benchmark ...), the machine's 65th key, which the walk tracks past
	 * present's 64 bits: its cpus required, given once. */
	OK(M("(benchmark (cpus 2) (memory \"1G\"))"));
	NO(M("(benchmark (memory \"1G\"))"), MISSING, "(benchmark", "machine.benchmark.cpus");
	NO(M("(benchmark (cpus 2)) (benchmark (cpus 3))"), DUPLICATE, "(benchmark (cpus 3))",
	   "machine.benchmark");
	/* (place ...), the 66th: metres of either sign, a dBm beside them. */
	OK(M("(place (x 5) (y 0))"));
	OK(M("(place (x -12.5) (y 1000000) (tx -3))"));
	NO(M("(place (x 5))"), MISSING, "(place", "machine.place.y");
	NO(M("(place (x \"5\") (y 0))"), SHAPE, "\"5\"", "machine.place.x");
	NO(M("(place (x 05) (y 0))"), VALUE, "05", "machine.place.x");
	NO(M("(place (x 5.) (y 0))"), VALUE, "5.", "machine.place.x");
	NO(M("(place (x -) (y 0))"), VALUE, "-)", "machine.place.x");
	NO(M("(place (x 5) (y 12345678))"), VALUE, "12345678", "machine.place.y");
	NO(M("(place (x 5) (y 0)) (place (x 6) (y 0))"), DUPLICATE, "(place (x 6)", "machine.place");
	/* Its walk: legs in order, each to a place and how long it takes. */
	OK(M("(place (x 5) (y 0) (walk (to (x 55) (y 0) (seconds 15))))"));
	OK(M("(place (x 5) (y 0) (walk (to (x 55) (y 0) (seconds 15)) (to (x 55) (y -30) (seconds 0.5))))"));
	NO(M("(place (x 5) (y 0) (walk (to (x 55) (y 0))))"), MISSING, "(to ", "machine.place.walk.to.seconds");
	NO(M("(place (x 5) (y 0) (walk (to (x 55) (y 0) (seconds 0))))"), VALUE, "0))))",
	   "machine.place.walk.to.seconds");
	NO(M("(place (x 5) (y 0) (walk (to (x 55) (y 0) (seconds -1))))"), VALUE, "-1",
	   "machine.place.walk.to.seconds");
	NO(M("(place (x 5) (y 0) (walk (leg (x 55) (y 0) (seconds 1))))"), UNKNOWN, "leg",
	   "machine.place.walk.leg");
	NO(M("(ports (volume (host \"a\") (guest \"/b\")))"), UNKNOWN, "volume",
	   "machine.ports.volume");
	NO(M("(ports 80)"), SHAPE, "80", "machine.ports");
	NO(M("(ports (port (host 8080)))"), MISSING, "(port ", "machine.ports.port.guest");
	NO(M("(ports (port (host 65536) (guest 80)))"), VALUE, "65536", "machine.ports.port.host");
	NO(M("(ports (port (host 0) (guest 80)))"), VALUE, "0)", "machine.ports.port.host");
	NO(M("(ports (port (host 80) (guest 80) (proto sctp)))"), VALUE, "sctp",
	   "machine.ports.port.proto");
	OK(M("(ports (port (host 65535) (guest 1)))"));
	OK(M("(volumes (volume (host \"./data\") (guest \"/var/data\") (mode ro)))"));
	/* A host directory filled from the image when empty, as compose's
	 * named volume is; nothing else is filled, and image is the one source. */
	OK(M("(volumes (volume (host \"./data\") (guest \"/var/data\") (fill image)))"));
	NO(M("(volumes (volume (guest \"/etc\") (layers \"dir:./t\") (fill image)))"), SHAPE,
	   "(fill", "machine.volumes.volume.fill");
	NO(M("(volumes (volume (host \"./data\") (guest \"/var/data\") (fill dir)))"), VALUE,
	   "dir)", "machine.volumes.volume.fill");
	NO(M("(volumes (volume (host \"./data\") (guest \"data\")))"), VALUE, "\"data\"",
	   "machine.volumes.volume.guest");
	/* A machine's links to its segments impaired, in netem's terms
	 * (Appendix D). */
	OK(M("(segments \"wire\") (impair (wire (out (loss 0.03) (delay 40) (jitter 10) (seed 7)) "
	     "(in (gemodel (p 0.01) (r 0.3)) (rate 1000000) (limit 64) (down false))))"));
	OK(M("(impair (wire (out (delay 80) (jitter 20) (distribution pareto) (correlation 0.5))))"));
	NO(M("(impair (wire (out (distribution lumpy))))"), VALUE, "lumpy",
	   "machine.impair.wire.out.distribution");
	NO(M("(impair (wire (out (wobble 1))))"), UNKNOWN, "wobble", "machine.impair.wire.out.wobble");
	NO(M("(impair (wire (out (gemodel (r 0.3)))))"), MISSING, "(gemodel ",
	   "machine.impair.wire.out.gemodel.p");
	NO(M("(impair (wire (sideways (loss 0.5))))"), UNKNOWN, "sideways", "machine.impair.wire.sideways");
	/* A segment hull addresses, beside one it does not (Appendix D). */
	OK(M("(segments \"bare\" (wire (subnet \"10.99.0.0/24\")))"));
	OK(M("(segments (wide (subnet \"10.0.0.0/8\")) (narrow (subnet \"192.168.7.248/29\")))"));
	NO(M("(segments (wire (subnet \"10.99.0.1/24\")))"), VALUE, "\"10.99.0.1/24\"",
	   "machine.segments.wire.subnet");
	NO(M("(segments (wire (subnet \"10.99.0.0/30\")))"), VALUE, "\"10.99.0.0/30\"",
	   "machine.segments.wire.subnet");
	NO(M("(segments (wire (subnet \"10.99.0/24\")))"), VALUE, "\"10.99.0/24\"",
	   "machine.segments.wire.subnet");
	NO(M("(segments (wire (subnet \"10.299.0.0/24\")))"), VALUE, "\"10.299.0.0/24\"",
	   "machine.segments.wire.subnet");
	NO(M("(segments (wire))"), MISSING, "(wire)", "machine.segments.wire");
	/* And its IPv6 network beside it, or in its place. */
	OK(M("(segments (wire (subnet \"10.99.0.0/24\") (subnet6 \"fd42:99::/64\")))"));
	OK(M("(segments (wire (subnet \"10.99.0.0/24\") (subnet6 \"2001:db8:0:1::/120\")))"));
	NO(M("(segments (wire (subnet \"10.99.0.0/24\") (subnet6 \"fd42:99::1/64\")))"), VALUE,
	   "\"fd42:99::1/64\"", "machine.segments.wire.subnet6");
	NO(M("(segments (wire (subnet \"10.99.0.0/24\") (subnet6 \"fd42:99::/124\")))"), VALUE,
	   "\"fd42:99::/124\"", "machine.segments.wire.subnet6");
	NO(M("(segments (wire (subnet \"10.99.0.0/24\") (subnet6 \"10.98.0.0/24\")))"), VALUE,
	   "\"10.98.0.0/24\"", "machine.segments.wire.subnet6");
	OK(M("(segments (wire (subnet6 \"fd42:99::/64\")))"));
	/* Router advertisements, of an IPv6 network of /64 alone. */
	OK(M("(segments (wire (subnet6 \"fd42:99::/64\") (advertise true)))"));
	OK(M("(segments (wire (subnet \"10.99.0.0/24\") (advertise false)))"));
	/* Sent unasked as well, only beside it, every a duration. */
	OK(M("(segments (wire (subnet6 \"fd42:99::/64\") (advertise true) (advertise_every \"30s\")))"));
	NO(M("(segments (wire (subnet6 \"fd42:99::/64\") (advertise_every \"30s\")))"), SHAPE,
	   "(advertise_every", "machine.segments.wire.advertise_every");
	NO(M("(segments (wire (subnet6 \"fd42:99::/64\") (advertise false) (advertise_every \"30s\")))"),
	   SHAPE, "(advertise_every", "machine.segments.wire.advertise_every");
	NO(M("(segments (wire (subnet6 \"fd42:99::/64\") (advertise true) (advertise_every \"30\")))"),
	   VALUE, "\"30\"", "machine.segments.wire.advertise_every");
	OK(M("(segments (wire (subnet6 \"fd42:99::/64\") (advertise true) (advertise_lifetime \"60s\")))"));
	NO(M("(segments (wire (subnet6 \"fd42:99::/64\") (advertise_lifetime \"60s\")))"), SHAPE,
	   "(advertise_lifetime", "machine.segments.wire.advertise_lifetime");
	NO(M("(segments (wire (subnet6 \"fd42:99::/80\") (advertise true)))"), SHAPE, "(advertise true)",
	   "machine.segments.wire.advertise");
	NO(M("(segments (wire (subnet \"10.99.0.0/24\") (advertise true)))"), SHAPE, "(advertise true)",
	   "machine.segments.wire.advertise");
	/* A gateway at .1 and ::1, of either network. */
	OK(M("(segments (wire (subnet \"10.99.0.0/24\") (gateway true)))"));
	OK(M("(segments (wire (subnet6 \"fd42:99::/72\") (gateway true)))"));
	NO(M("(segments (wire (gateway true)))"), MISSING, "(wire (gateway true))",
	   "machine.segments.wire");
	NO(M("(segments (wire (mask \"x\")))"), UNKNOWN, "mask", "machine.segments.wire.mask");
	NO(M("(segments \"wire\" (wire (subnet \"10.99.0.0/24\")))"), DUPLICATE, "(wire (",
	   "machine.segments");
	NO(M("(segments \"Wire\")"), VALUE, "\"Wire\"", "machine.segments");
	NO(M("(segments wire)"), SHAPE, "wire)", "machine.segments");
	/* A link given a targeted fault, Appendix D. */
	OK(M("(segments \"wire\") (tamper (wire (out (match \"0:deadbeef\") (drop 0.5) "
	     "(replay 1) (copies 3) (every 20)) (in (set \"4:00\") (rewrite 1) (flip 0.1))))"));
	NO(M("(tamper (wire (out (wobble 1))))"), UNKNOWN, "wobble", "machine.tamper.wire.out.wobble");
	NO(M("(tamper (wire (sideways (drop 1))))"), UNKNOWN, "sideways", "machine.tamper.wire.sideways");
	/* A volume that is a stack of layers, 3.7. */
	OK(M("(volumes (volume (guest \"/etc\") (layers \"dir:./t\" \"dir:./s\") (upper \"./d\")))"));
	OK(M("(volumes (volume (guest \"/etc\") (layers \"dir:./t\" \"dir:./s\") (mode ro)))"));
	NO(M("(volumes (volume (guest \"/etc\")))"), MISSING, "(volume ",
	   "machine.volumes.volume");
	NO(M("(volumes (volume (host \"./a\") (guest \"/etc\") (layers \"dir:./t\")))"), SHAPE,
	   "(layers", "machine.volumes.volume.layers");
	NO(M("(volumes (volume (host \"./a\") (guest \"/etc\") (upper \"./d\")))"), SHAPE,
	   "(upper", "machine.volumes.volume.upper");
	NO(M("(volumes (volume (guest \"/etc\") (layers \"dir:./t\") (upper \"./d\") (mode ro)))"),
	   SHAPE, "(upper", "machine.volumes.volume.upper");
	NO(M("(volumes (volume (guest \"/etc\") (layers)))"), SHAPE, "(layers)",
	   "machine.volumes.volume.layers");
	/* A volume that is a filesystem image, 3.7. */
	OK(M("(volumes (volume (block \"disk.img\") (guest \"/mnt\") (mode ro)))"));
	NO(M("(volumes (volume (block \"disk.img\") (host \"./a\") (guest \"/mnt\")))"), SHAPE,
	   "(block", "machine.volumes.volume.block");
	NO(M("(volumes (volume (block \"disk.img\") (guest \"/mnt\") (layers \"dir:./t\")))"),
	   SHAPE, "(block", "machine.volumes.volume.block");
	NO(M("(volumes (volume (block \"disk.img\") (guest \"/mnt\") (upper \"./d\")))"), SHAPE,
	   "(upper", "machine.volumes.volume.upper");
	NO(M("(volumes (volume (block \"\") (guest \"/mnt\")))"), VALUE, "\"\"",
	   "machine.volumes.volume.block");
	OK(M("(media (medium (type cdrom) (source \"dir:./cd\")))"));
	NO(M("(media (medium (type cdrom) (source \"./cd\")))"), VALUE, "\"./cd\"",
	   "machine.media.medium.source");

	/* Names the user chooses. */
	OK(M("(env (RUST_LOG \"info\") (PATH \"/bin\") (_x \"\"))"));
	NO(M("(env (RUST_LOG \"info\") (RUST_LOG \"debug\"))"), DUPLICATE,
	   "(RUST_LOG \"debug\")", "machine.env.RUST_LOG");
	NO(M("(env (1X \"a\"))"), VALUE, "1X", "machine.env.1X");
	NO(M("(env (A info))"), SHAPE, "info", "machine.env.A");
	NO(M("(env (A))"), SHAPE, "(A)", "machine.env.A");
	NO(M("(env A)"), SHAPE, "A)", "machine.env");
	OK(M("(secrets (db_password (source \"file:./pw\") (expose env)))"));
	NO(M("(secrets (db_password (source \"./pw\")))"), VALUE, "\"./pw\"",
	   "machine.secrets.db_password.source");
	NO(M("(secrets (db.password (source \"file:./pw\")))"), VALUE, "db.password",
	   "machine.secrets.db.password");
	NO(M("(secrets (pw))"), MISSING, "(pw)", "machine.secrets.pw.source");
	NO("(machines (Web (source \"a\")))", VALUE, "Web", "machines.Web");
	NO("(machines (web (source \"a\")) (web (source \"b\")))", DUPLICATE,
	   "(web (source \"b\")", "machines.web");
	NO("(machines (web (ssh true)))", MISSING, "(web", "machines.web.source");

	/* Tuning: classes, engines, and the reserved names. */
	OK(M("(tuning (vm (profile micro) (cpu_profile migratable)) (qemu (accel tcg))"
	     " (virtualbox (gui false)) (ns (binfmt true)))"));
	/* A vm's firmware, SeaBIOS or hal9001's; a pc's has OVMF's too. */
	OK(M("(tuning (vm (firmware hal9001)) (pc (firmware hal9001)))"));
	/* What a phone hears is a word or a file; what it sees, a file. */
	OK(M("(tuning (mobile (microphone silence)))"));
	OK(M("(tuning (mobile (microphone tone)))"));
	OK(M("(tuning (mobile (microphone \"./heard.wav\") (camera \"./seen.png\")))"));
	NO(M("(tuning (mobile (microphone hum)))"), VALUE, "hum", "machine.tuning.mobile.microphone");
	NO(M("(tuning (mobile (microphone \"\")))"), VALUE, "\"\"", "machine.tuning.mobile.microphone");
	NO(M("(tuning (mobile (microphone)))"), SHAPE, "(microphone)", "machine.tuning.mobile.microphone");
	NO(M("(tuning (mobile (microphone \"./a.wav\" tone)))"), SHAPE, "tone",
	   "machine.tuning.mobile.microphone");
	NO(M("(tuning (mobile (microphone \"tone\")))"), VALUE, "\"tone\"", "machine.tuning.mobile.microphone");
	OK(M("(tuning (mobile (microphone \"./tone\")))"));
	NO(M("(tuning (mobile (camera front)))"), SHAPE, "front", "machine.tuning.mobile.camera");
	NO(M("(tuning (mobile (camera \"\")))"), VALUE, "\"\"", "machine.tuning.mobile.camera");
	/* A file is this key's alone: another choice still takes no string. */
	NO(M("(tuning (mobile (gpu \"host\")))"), SHAPE, "\"host\"", "machine.tuning.mobile.gpu");
	OK(M("(tuning (vm (firmware bios)))"));
	NO(M("(tuning (vm (firmware uefi)))"), VALUE, "uefi", "machine.tuning.vm.firmware");
	OK(M("(tuning (mobile (start warm)))"));
	OK(M("(tuning (mobile (start cold)))"));
	NO(M("(tuning (mobile (start hot)))"), VALUE, "hot", "machine.tuning.mobile.start");
	NO(M("(tuning (docker))"), UNKNOWN, "docker", "machine.tuning.docker");
	NO(M("(tuning (lxc))"), UNKNOWN, "lxc", "machine.tuning.lxc");
	NO(M("(tuning (qemu (gui true)))"), UNKNOWN, "gui", "machine.tuning.qemu.gui");

	/* A build, and the one rule across keys. */
	OK("(build (base \"a\") (steps (step (name \"x\") (network true) (refresh \"12h\"))))");
	NO("(build (base \"a\") (steps (step (name \"x\") (refresh \"12h\"))))", VALUE,
	   "(refresh", "build.steps.step.refresh");
	NO("(build (base \"a\") (steps (step (name \"x\") (network false) (refresh \"12h\"))))",
	   VALUE, "(refresh", "build.steps.step.refresh");
	NO("(build (base \"a\") (steps (step (name \"x\") (network true) (refresh \"12\"))))",
	   VALUE, "\"12\"", "build.steps.step.refresh");
	NO("(build (steps))", MISSING, "(build", "build.base");
	NO("(build (base \"a\") (steps (step (copy (path (from \"./src\"))))))", MISSING,
	   "(path", "build.steps.step.copy.path.to");
	NO("(build (base \"a\") (steps (step (copy (path (from \"./src\") (to \"/a\"))))))",
	   MISSING, "(step (copy", "build.steps.step.name");
	NO("(build (base \"a\") (steps (step (name \"x\") (discard \"tmp\"))))", VALUE,
	   "\"tmp\"", "build.steps.step.discard");
}

static void test_reporting(void)
{
	static const char text[] = "(machine\n  (source \"a\")\n  (ssh maybe))\n";
	static char       longer[400];
	hull_spec         spec;
	hull_spec_error   error;
	hull_sexpr_form   entry;
	size_t            n;

	cases++;
	if (hull_spec_open(&spec, (const uint8_t *)text, sizeof text - 1, &error) !=
	    HULL_SPEC_ERR_VALUE || error.line != 3u || error.column != 8u)
		FAIL("(ssh maybe) at line %u, column %u; wanted 3, 8", error.line, error.column);

	/* A path longer than the error holds is cut, and still ends in a NUL. */
	cases++;
	n = (size_t)snprintf(longer, sizeof longer, "(machine (source \"a\") (env (");
	memset(longer + n, 'A', 200);
	n += 200;
	n += (size_t)snprintf(longer + n, sizeof longer - n, " x)))");
	if (hull_spec_open(&spec, (const uint8_t *)longer, n, &error) != HULL_SPEC_ERR_SHAPE ||
	    strlen(error.path) != sizeof error.path - 1u ||
	    strncmp(error.path, "machine.env.AAA", 15) != 0)
		FAIL("a long path came back as %zu bytes: %.20s...", strlen(error.path), error.path);

	/* The error may be NULL. */
	cases++;
	if (hull_spec_open(&spec, (const uint8_t *)"(volume)", 8u, NULL) != HULL_SPEC_ERR_UNKNOWN)
		FAIL("a NULL error changed the status");

	/* Finding a key, and not finding one. */
	cases++;
	if (hull_spec_open(&spec, (const uint8_t *)text, 24u, &error) != HULL_SPEC_ERR_SYNTAX)
		FAIL("a file cut inside its machine opened");
	cases++;
	if (hull_spec_open(&spec, (const uint8_t *)"(machine (ssh true) (source \"a\"))", 33u,
	                   &error) != HULL_SPEC_OK || !spec.has_machine || spec.has_build ||
	    !hull_spec_find(&spec, &spec.machine, "source", &entry) || entry.offset != 20u ||
	    hull_spec_find(&spec, &spec.machine, "workdir", &entry))
		FAIL("finding source in a machine");
}

/* Every ```scheme block in `path` is a whole hull.conf and must open. */
static void test_examples(const char *path)
{
	static char  text[1u << 20];
	FILE        *file = fopen(path, "rb");
	size_t       length;
	unsigned     found = 0u;
	const char  *at;

	if (file == NULL) {
		FAIL("cannot open %s", path);
		return;
	}
	length = fread(text, 1u, sizeof text - 1u, file);
	if (!feof(file)) {
		FAIL("%s is larger than %zu bytes", path, sizeof text - 1u);
		fclose(file);
		return;
	}
	fclose(file);
	text[length] = '\0';
	for (at = strstr(text, "\n```scheme\n"); at != NULL; at = strstr(at, "\n```scheme\n")) {
		const char      *start = at + 11;
		const char      *end   = strstr(start, "\n```");
		hull_spec        spec;
		hull_spec_error  error;
		unsigned         line  = 1u;

		if (end == NULL) {
			FAIL("%s: a ```scheme block is never closed", path);
			return;
		}
		for (const char *c = text; c < start; c++)
			line += *c == '\n';
		found++;
		cases++;
		if (hull_spec_open(&spec, (const uint8_t *)start, (size_t)(end - start) + 1u,
		                   &error) != HULL_SPEC_OK)
			FAIL("%s:%u: the example is refused at its line %u, %s: %s", path, line,
			     error.line, error.path, error.reason);
		at = end;
	}
	/* Four when this was written: sections 3.6, 3.10 and 4, and Appendix D.
	 * Fewer means the blocks were not found, not that they passed. */
	if (found < 4u)
		FAIL("%s: %u ```scheme blocks, and there are at least 4", path, found);
}

/* Appendix J is the complete key inventory: every key a machine takes has
 * a row in its tables, `| \`KEY\` |`, so that one added to the schema and
 * not to J is found here rather than by a reader looking it up. Six had
 * none when this was written. */
static void test_inventory(const char *path)
{
	static char  text[1u << 20];
	FILE        *file = fopen(path, "rb");
	size_t       length;
	const char  *appendix;
	unsigned     keys = 0u;

	if (file == NULL) {
		FAIL("cannot open %s", path);
		return;
	}
	length = fread(text, 1u, sizeof text - 1u, file);
	fclose(file);
	text[length] = '\0';
	if ((appendix = strstr(text, "\n# Appendix J ")) == NULL) {
		FAIL("%s: no Appendix J", path);
		return;
	}
	for (const char *key; (key = hull_spec_machine_key(keys)) != NULL; keys++) {
		char row[80];

		snprintf(row, sizeof row, "\n| `%s` |", key);
		cases++;
		if (strstr(appendix, row) == NULL)
			FAIL("%s: machine key %s has no row in Appendix J", path, key);
	}
	/* 34 when this was written: fewer means the schema was not read. */
	if (keys < 34u)
		FAIL("the schema gave %u machine keys, and there are at least 34", keys);
	/* A key's choices by its path, as hull-gui offers boards: the first,
	 * one further in, and none for a key that is not one of choices. */
	cases++;
	if (hull_spec_choice("tuning.pc.machine", 0u) == NULL ||
	    strcmp(hull_spec_choice("tuning.pc.machine", 0u), "pc") != 0)
		FAIL("tuning.pc.machine's first choice is not pc");
	cases++;
	{
		unsigned n = 0u;
		int      uno = 0;

		for (const char *v; (v = hull_spec_choice("tuning.pc.machine", n)) != NULL; n++)
			uno |= strcmp(v, "arduino-uno") == 0;
		if (!uno || n < 40u)
			FAIL("tuning.pc.machine gave %u choices, arduino-uno %s", n, uno ? "among them" : "not");
	}
	cases++;
	if (hull_spec_choice("hostname", 0u) != NULL || hull_spec_choice("tuning.pc.nope", 0u) != NULL ||
	    hull_spec_choice("", 0u) != NULL)
		FAIL("a path naming no key of choices gave one");
}

int main(int argc, char **argv)
{
	alarm(60);
	if (argc != 2) {
		fprintf(stderr, "usage: %s project.md\n", argv[0]);
		return 2;
	}
	test_file();
	test_values();
	test_records();
	test_reporting();
	test_examples(argv[1]);
	test_inventory(argv[1]);
	printf("spec: %u cases, %u failed\n", cases, failures);
	return failures == 0u ? 0 : 1;
}
