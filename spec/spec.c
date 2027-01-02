/*
 * spec.c -- hull.conf held to Appendix J.
 *
 * The inventory is data. Each record is a table of keys, each key a value
 * type and whatever that type needs: a set of symbols, the record it
 * holds, a rule for a string. One walk applies every table, so a key added
 * to Appendix J is a row here rather than a function.
 *
 * The reader has already checked the syntax, so the walk only ever meets
 * well-formed lists, symbols and strings. A string's rule reads its
 * content as written, escapes and all; no rule here accepts a backslash,
 * so an escape fails a rule rather than slipping past one.
 */

#include <ctype.h>
#include <string.h>
#include <arpa/inet.h>

#include "spec.h"

/* The most keys one record has, which bounds the walk's bookkeeping. */
#define MAX_KEYS 128u  /* a schema's keys: the first 64 a bit each of a uint64_t present,
                        * which the rules across keys read, the rest tracked by the walk alone */

typedef enum value_type {
	STRING,    /* one string */
	STRINGS,   /* any number of strings */
	SYMBOL,    /* one symbol from an open set: an arch, an engine */
	SYMBOLS,   /* any number of them */
	CHOICE,    /* one symbol from `choices` */
	BOOLEAN,   /* true or false */
	COUNT,     /* a whole number, from 1 */
	PORT,      /* a whole number, from 1 to 65535 */
	NUMBER,    /* a positive decimal: 2, 1.5 */
	SIGNED,    /* a decimal of either sign, or zero: 0, -5, 12.5 */
	KERNEL,    /* bundled, fetched, image, or "path:<file>" */
	RECORD,    /* (key (entry ...) ...), held to `record` */
	ENTRIES,   /* a plural key holding (singular ...) records */
	MAP,       /* names the user chooses: (name ...) records, or (name "value") */
	NAMES,     /* names the user chooses, each a string or a (name ...) record */
	RESERVED,  /* named by Appendix J, defined with its adapter */
} value_type;

/* A rule returns NULL for content it accepts, or why it refuses it. */
typedef const char *(*rule)(const uint8_t *text, uint32_t length);

struct schema;

typedef struct key {
	const char          *name;
	value_type           type;
	int                  required;
	int                  nonempty;  /* STRINGS, SYMBOLS, ENTRIES, MAP: at least one */
	const char *const   *choices;   /* CHOICE, NULL-terminated */
	const struct schema *record;    /* RECORD, ENTRIES; MAP when its names hold records */
	const char          *entry;     /* ENTRIES: the singular key */
	rule                 value;     /* strings, and symbols from an open set */
	rule                 names;     /* MAP: the names */
} key;

typedef struct walk walk;

typedef struct schema {
	const key  *keys;
	unsigned    count;
	/* Rules across keys, run once every key has passed on its own. */
	hull_spec_status (*across)(walk *w, const hull_sexpr_form *record,
	                           const hull_sexpr_form *found, uint64_t present);
} schema;

struct walk {
	const hull_sexpr_doc *doc;
	hull_spec_error      *error;
	char                  path[sizeof ((hull_spec_error *)0)->path];
	size_t                path_length;
};

/* --- the walk's own state ------------------------------------------------ */

static hull_spec_status fail(walk *w, hull_spec_status status, uint32_t offset,
                             const char *reason)
{
	if (w->error == NULL)
		return status;
	hull_sexpr_locate(w->doc, offset, &w->error->line, &w->error->column);
	w->error->status = status;
	w->error->offset = offset;
	w->error->reason = reason;
	memcpy(w->error->path, w->path, w->path_length + 1u);
	return status;
}

/* Add a name to the path, and return what to cut it back to. */
static size_t push(walk *w, const uint8_t *name, uint32_t length)
{
	size_t saved = w->path_length;
	size_t room  = sizeof w->path - 1u - w->path_length;

	if (w->path_length != 0u && room != 0u) {
		w->path[w->path_length++] = '.';
		room--;
	}
	if (length > room)
		length = (uint32_t)room;
	memcpy(w->path + w->path_length, name, length);
	w->path_length += length;
	w->path[w->path_length] = '\0';
	return saved;
}

static void pop(walk *w, size_t saved)
{
	w->path_length = saved;
	w->path[saved] = '\0';
}

static size_t push_form(walk *w, const hull_sexpr_form *form)
{
	return push(w, w->doc->data + form->content, form->content_length);
}

static size_t push_text(walk *w, const char *name)
{
	return push(w, (const uint8_t *)name, (uint32_t)strlen(name));
}

static int same_name(const hull_sexpr_doc *doc, const hull_sexpr_form *a,
                     const hull_sexpr_form *b)
{
	return a->content_length == b->content_length &&
	       memcmp(doc->data + a->content, doc->data + b->content, a->content_length) == 0;
}

/* --- rules --------------------------------------------------------------- */

static int is_digit(uint8_t byte)
{
	return byte >= '0' && byte <= '9';
}

static int is_lower(uint8_t byte)
{
	return byte >= 'a' && byte <= 'z';
}

static int is_upper(uint8_t byte)
{
	return byte >= 'A' && byte <= 'Z';
}

static const char *nonempty(const uint8_t *text, uint32_t length)
{
	(void)text;
	return length == 0u ? "may not be empty" : NULL;
}

static const char *size(const uint8_t *text, uint32_t length);

static const char *absolute(const uint8_t *text, uint32_t length)
{
	return length != 0u && text[0] == '/' ? NULL : "must be an absolute path";
}

/* A tmpfs: its path, and `:size=N` after it where it has one. */
static const char *tmpfs_place(const uint8_t *text, uint32_t length)
{
	static const char mark[] = ":size=";
	uint32_t          n = (uint32_t)sizeof mark - 1u;

	if (length == 0u || text[0] != '/')
		return "must be an absolute path, and :size=64M after it for a size";
	for (uint32_t i = 0u; i + n <= length; i++)
		if (memcmp(text + i, mark, n) == 0)
			return size(text + i + n, length - i - n);
	return NULL;
}

/* A USB vendor or product id: four hex digits, as lsusb prints them. */
static const char *usb_id(const uint8_t *text, uint32_t length)
{
	if (length != 4u)
		return "must be four hex digits, as lsusb prints them: \"0403\"";
	for (uint32_t i = 0u; i < length; i++)
		if (!is_digit(text[i]) && !(text[i] >= 'a' && text[i] <= 'f') &&
		    !(text[i] >= 'A' && text[i] <= 'F'))
			return "must be four hex digits, as lsusb prints them: \"0403\"";
	return NULL;
}

/* A USB port path, as sysfs names a device: a bus, then the ports from
 * its root hub, "1-4.2". */
static const char *usb_port(const uint8_t *text, uint32_t length)
{
	uint32_t i = 0u;
	int      ports = 0;

	while (i < length && is_digit(text[i]))
		i++;
	if (i == 0u || i == length || text[i] != '-')
		return "must be a bus and its ports, as sysfs names them: \"1-4.2\"";
	while (i < length && (text[i] == '-' || text[i] == '.')) {
		uint32_t start = ++i;

		while (i < length && is_digit(text[i]))
			i++;
		if (i == start)
			return "must be a bus and its ports, as sysfs names them: \"1-4.2\"";
		ports++;
	}
	return i == length && ports != 0 ? NULL :
	       "must be a bus and its ports, as sysfs names them: \"1-4.2\"";
}

/* A PCI address as sysfs names a device, "0000:01:00.0": domain, bus,
 * device and function, lowercase hex. */
/* An I2C client's 7-bit address, as I2C writes it: 0x08 to 0x77. */
static const char *i2c_client(const uint8_t *text, uint32_t length)
{
	unsigned value = 0u;

	if (length < 3u || length > 4u || text[0] != '0' || (text[1] != 'x' && text[1] != 'X'))
		return "is an I2C address in hex, 0x08 to 0x77";
	for (uint32_t i = 2u; i < length; i++) {
		int digit = isdigit(text[i]) ? text[i] - '0' :
		            isxdigit(text[i]) ? (tolower(text[i]) - 'a' + 10) : -1;

		if (digit < 0)
			return "is an I2C address in hex, 0x08 to 0x77";
		value = value * 16u + (unsigned)digit;
	}
	return value >= 0x08u && value <= 0x77u ? NULL : "is an I2C address in hex, 0x08 to 0x77";
}

static const char *pci_address(const uint8_t *text, uint32_t length)
{
	static const char shape[] = "hhhh:hh:hh.h";

	if (length != sizeof shape - 1u)
		return "must be a PCI address as sysfs names it: \"0000:01:00.0\"";
	for (uint32_t i = 0u; i < length; i++)
		if (shape[i] == 'h' ? !(is_digit(text[i]) || (text[i] >= 'a' && text[i] <= 'f'))
		                    : text[i] != (uint8_t)shape[i])
			return "must be a PCI address as sysfs names it: \"0000:01:00.0\"";
	return NULL;
}

/* Lowercase words: an arch, an engine, a medium's type, a fidelity need. */
static const char *identifier(const uint8_t *text, uint32_t length)
{
	if (length == 0u || !(is_lower(text[0]) || is_digit(text[0])))
		return "must be lowercase letters, digits, `_` and `-`";
	for (uint32_t i = 1u; i < length; i++)
		if (!is_lower(text[i]) && !is_digit(text[i]) && text[i] != '_' && text[i] != '-')
			return "must be lowercase letters, digits, `_` and `-`";
	return NULL;
}

/* A DNS label, since a machine's name and hostname become `<name>.hull`. */
static const char *label(const uint8_t *text, uint32_t length)
{
	static const char reason[] = "must be a DNS label: up to 63 lowercase "
	                             "letters, digits and inner `-`";

	if (length == 0u || length > 63u || text[0] == '-' || text[length - 1u] == '-')
		return reason;
	for (uint32_t i = 0u; i < length; i++)
		if (!is_lower(text[i]) && !is_digit(text[i]) && text[i] != '-')
			return reason;
	return NULL;
}

/* A Linux interface's name, a host bridge's: 1 to 15 bytes, none of them
 * `/`, `:`, a space or a control, as the kernel takes one (IFNAMSIZ). */
static const char *interface(const uint8_t *text, uint32_t length)
{
	if (length == 0u || length > 15u)
		return "must be an interface's name: 1 to 15 characters";
	for (uint32_t i = 0u; i < length; i++)
		if (text[i] <= ' ' || text[i] == '/' || text[i] == ':' || text[i] >= 0x7fu)
			return "must be an interface's name: no `/`, `:`, space or control";
	return NULL;
}

/* An IPv6 network, "fd42:99::/64", beside a segment's IPv4 one: its host
 * bits clear and a prefix from 48 to 120, so that it holds hull's ::1 and
 * every machine a segment can, each drawn an address of its own. */
static const char *subnet6(const uint8_t *text, uint32_t length)
{
	static const char reason[] = "must be an IPv6 network, an address/n with n from 48 to "
	                             "120 and the host bits clear";
	char            copy[64];
	const char     *slash;
	struct in6_addr address;
	unsigned        prefix = 0u;
	unsigned        digits = 0u;

	if (length >= sizeof copy)
		return reason;
	memcpy(copy, text, length);
	copy[length] = '\0';
	if ((slash = strchr(copy, '/')) == NULL)
		return reason;
	for (const char *c = slash + 1; *c != '\0'; c++, digits++) {
		if (!is_digit((uint8_t)*c) || digits == 3u)
			return reason;
		prefix = prefix * 10u + (unsigned)(*c - '0');
	}
	copy[slash - copy] = '\0';
	if (digits == 0u || slash[1] == '0' || prefix < 48u || prefix > 120u ||
	    inet_pton(AF_INET6, copy, &address) != 1)
		return reason;
	for (unsigned bit = prefix; bit < 128u; bit++)
		if (address.s6_addr[bit / 8u] & (0x80u >> (bit % 8u)))
			return reason;
	return NULL;
}

/* An IPv4 network, "10.99.0.0/24": a dotted quad with its host bits
 * clear, and a prefix from 8 to 29, so that a segment holds the network,
 * the broadcast, hull's .1 and at least five machines (Appendix D). */
static const char *subnet(const uint8_t *text, uint32_t length)
{
	static const char reason[] = "must be an IPv4 network, a.b.c.d/n with n from 8 to 29 "
	                             "and the host bits clear";
	uint32_t address = 0u;
	uint32_t i = 0u;

	for (unsigned part = 0u; part < 5u; part++) {
		uint32_t value = 0u;
		uint32_t digits = 0u;

		while (i < length && is_digit(text[i]) && digits < 3u) {
			value = value * 10u + (uint32_t)(text[i++] - '0');
			digits++;
		}
		if (digits == 0u || (digits > 1u && text[i - digits] == '0') || value > 255u)
			return reason;
		if (part == 4u) {
			if (i != length || value < 8u || value > 29u ||
			    (address & ~(0xffffffffu << (32u - value))) != 0u)
				return reason;
			return NULL;
		}
		address = address << 8 | value;
		if (i == length || text[i++] != (part == 3u ? '/' : '.'))
			return reason;
	}
	return reason;
}

static const char *env_name(const uint8_t *text, uint32_t length)
{
	static const char reason[] = "must be letters, digits, `_`, `.` and `-`, not starting "
	                             "with a digit";

	/* `.` and `-` are no shell's, and some programs' all the same:
	 * Elasticsearch takes its settings so, discovery.type. */
	if (length == 0u || is_digit(text[0]) || text[0] == '-' || text[0] == '.')
		return reason;
	for (uint32_t i = 0u; i < length; i++)
		if (!is_lower(text[i]) && !is_upper(text[i]) && !is_digit(text[i]) && text[i] != '_' &&
		    text[i] != '.' && text[i] != '-')
			return reason;
	return NULL;
}

/* A secret is materialised as /run/hull/secrets/<name>, so its name is
 * one path component, and never `.` or `..`. */
static const char *secret_name(const uint8_t *text, uint32_t length)
{
	static const char reason[] = "must be letters, digits, `_` and `-`";

	if (length == 0u || length > 255u)
		return reason;
	for (uint32_t i = 0u; i < length; i++)
		if (!is_lower(text[i]) && !is_upper(text[i]) && !is_digit(text[i]) &&
		    text[i] != '_' && text[i] != '-')
			return reason;
	return NULL;
}

/* Digits, not zero, then at most one byte from `units`. */
static int amount(const uint8_t *text, uint32_t length, const char *units, int unit_required)
{
	uint32_t digits = 0u;
	int      zero   = 1;

	while (digits < length && is_digit(text[digits])) {
		if (text[digits] != '0')
			zero = 0;
		digits++;
	}
	if (digits == 0u || zero)
		return 0;
	if (digits == length)
		return !unit_required;
	return digits + 1u == length && strchr(units, text[digits]) != NULL;
}

static const char *size(const uint8_t *text, uint32_t length)
{
	return amount(text, length, "KMGT", 0) ? NULL :
	       "must be a size above zero: digits, then K, M, G or T or nothing";
}

/* A flash's erase block by its number, from 0. */
static const char *block_number(const uint8_t *text, uint32_t length)
{
	for (uint32_t i = 0u; i < length; i++)
		if (!is_digit(text[i]))
			return "must be an erase block's number, from 0";
	return length == 0u || length > 9u ? "must be an erase block's number, from 0" : NULL;
}

/* A block whose bits a board's flash lost while it was off: BLOCK, one
 * bit, or BLOCKxCOUNT. */
static const char *flipped_block(const uint8_t *text, uint32_t length)
{
	uint32_t i = 0u;
	uint32_t digits = 0u;

	while (i < length && is_digit(text[i]))
		i++;
	if (i == 0u || i > 9u)
		return "must be a block's number, or BLOCKxCOUNT, 600x4";
	if (i == length)
		return NULL;
	if (text[i] != 'x')
		return "must be a block's number, or BLOCKxCOUNT, 600x4";
	for (i++; i < length && is_digit(text[i]); i++)
		digits++;
	return i == length && digits > 0u && digits <= 6u ? NULL : "must be a block's number, or BLOCKxCOUNT, 600x4";
}

/* A disk's ATA IDENTIFY text: printable ASCII, of at most `most`
 * characters, a backslash's escape counted as the one it stands for. */
static const char *identify_text(const uint8_t *text, uint32_t length, uint32_t most)
{
	uint32_t count = 0u;

	for (uint32_t i = 0u; i < length; i++, count++) {
		if (text[i] < 0x20u || text[i] > 0x7eu)
			return "must be printable ASCII, as ATA gives it";
		if (text[i] == '\\' && i + 1u < length)
			i++;
	}
	return count == 0u ? "may not be empty" : count > most ? "is longer than ATA gives it" : NULL;
}

static const char *disk_model(const uint8_t *text, uint32_t length)
{
	return identify_text(text, length, 40u);
}

static const char *disk_serial(const uint8_t *text, uint32_t length)
{
	return identify_text(text, length, 20u);
}

/* (wake ...)'s words: lan, a Wake-on-LAN magic packet; rtc, the clock's
 * alarm. */
static const char *wake_word(const uint8_t *text, uint32_t length)
{
	return (length == 3u && (memcmp(text, "lan", 3u) == 0 || memcmp(text, "rtc", 3u) == 0)) ? NULL :
	       "is lan or rtc";
}

static const char *duration(const uint8_t *text, uint32_t length)
{
	return amount(text, length, "smhdw", 1) ? NULL :
	       "must be a duration above zero: digits, then s, m, h, d or w";
}

/* One of `schemes`, with something after it. */
static int has_scheme(const uint8_t *text, uint32_t length, const char *const *schemes)
{
	for (; *schemes != NULL; schemes++) {
		size_t n = strlen(*schemes);

		if (length > n && memcmp(text, *schemes, n) == 0)
			return 1;
	}
	return 0;
}

static const char *medium_source(const uint8_t *text, uint32_t length)
{
	static const char *const schemes[] = { "dir:", "tar:", "pack:", "image:", NULL };

	return has_scheme(text, length, schemes) ? NULL :
	       "must be \"dir:\", \"tar:\", \"pack:\" or \"image:\" and a path";
}

static const char *secret_source(const uint8_t *text, uint32_t length)
{
	static const char *const schemes[] = { "file:", "age:", "exec:", NULL };

	return has_scheme(text, length, schemes) ? NULL :
	       "must be \"file:\", \"age:\" or \"exec:\" and what it names";
}

/* --- Appendix J ---------------------------------------------------------- */

static const char *const mutable_values[]    = { "direct", "overlay", NULL };
static const char *const writeback_values[]  = { "none", "sync-on-stop", NULL };
static const char *const projection_values[] = { "auto", "bind", "passthrough", "block", NULL };
static const char *const restart_values[]    = { "no", "on-failure", "always", NULL };
static const char *const disconnect_values[] = { "stop", "keep", NULL };
/* (ssh dropbear): hull's fetched dropbear, chosen over the image's own. */
static const char *const ssh_values[] = { "true", "false", "dropbear", NULL };
static const char *const network_values[]    = { "bridge", "host", "nat", "none", NULL };
static const char *const modem_values[]      = { "mbim", "at", NULL };
static const char *const clock_values[]      = { "real", "instructions", NULL };
static const char *const wifi_security_values[] = { "wpa2", "wpa3", "transition", NULL };
static const char *const display_values[]    = { "window", "vnc", "local", NULL };
static const char *const distribution_values[] = { "uniform", "normal", "pareto", NULL };
static const char *const proto_values[]      = { "tcp", "udp", NULL };
static const char *const mode_values[]       = { "rw", "ro", NULL };
static const char *const expose_values[]     = { "env", NULL };
static const char *const profile_values[]    = { "micro", "full", NULL };
static const char *const cpu_values[]        = { "host", "migratable", NULL };
/* What a vm of x86 starts in: qemu's SeaBIOS, or hal9001's PC firmware
 * (engine/firmware.h), which enters hull's kernel by PVH. */
static const char *const vm_firmware_values[] = { "bios", "hal9001", NULL };
static const char *const accel_values[]      = { "auto", "kvm", "tcg", NULL };
/* A phone's GPU (section 5.4): the host's where there is one, or software. */
static const char *const microphone_values[] = { "silence", "tone", NULL };
static const char *const phone_start_values[] = { "cold", "warm", NULL };
static const char *const phone_gpu_values[]  = { "auto", "host", "software", NULL };
static const char *const transport_values[]  = { "auto", "vsock", "serial", "uart", NULL };
static const char *const gpu_values[]        = { "2d", "virgl", "venus", NULL };
static const char *const usb_values[]        = { "host", NULL };
static const char *const sound_values[]      = { "none", "virtio", NULL };
static const char *const share_values[]      = { "auto", "9p", "virtiofs", NULL };
static const char *const fill_values[]       = { "image", NULL };

#define TABLE(keys) { keys, (unsigned)(sizeof keys / sizeof keys[0]), NULL }
#define TABLE_ACROSS(keys, across) { keys, (unsigned)(sizeof keys / sizeof keys[0]), across }

/* (port (host 8080) (guest 80) (proto tcp)) */
static const key port_keys[] = {
	{ .name = "host",  .type = PORT, .required = 1 },
	{ .name = "guest", .type = PORT, .required = 1 },
	{ .name = "proto", .type = CHOICE, .choices = proto_values },
};
static const schema port = TABLE(port_keys);

static hull_spec_status volume_across(walk *w, const hull_sexpr_form *record,
                                      const hull_sexpr_form *found, uint64_t present);

/* (volume (host "./data") (guest "/var/data") (mode rw) (fill image)), the
 * last filling an empty host directory from the image (3.7); or a stack of
 * directories in place of the one: (volume (guest "/etc") (layers
 * "dir:./etc-template" "dir:./etc-site") (upper "./etc-data")), or a
 * filesystem image the guest mounts: (volume (block "disk.img") (guest
 * "/mnt") (mode ro)), 3.7. */
static const key volume_keys[] = {
	{ .name = "host",   .type = STRING, .value = nonempty },
	{ .name = "guest",  .type = STRING, .required = 1, .value = absolute },
	{ .name = "mode",   .type = CHOICE, .choices = mode_values },
	{ .name = "layers", .type = STRINGS, .nonempty = 1, .value = nonempty },
	{ .name = "upper",  .type = STRING, .value = nonempty },
	{ .name = "block",  .type = STRING, .value = nonempty },
	{ .name = "fill",   .type = CHOICE, .choices = fill_values },
};
static const schema volume = TABLE_ACROSS(volume_keys, volume_across);

/* Where these sit in volume_keys, for volume_across. */
#define VOLUME_HOST   0u
#define VOLUME_MODE   2u
#define VOLUME_LAYERS 3u
#define VOLUME_UPPER  4u
#define VOLUME_BLOCK  5u
#define VOLUME_FILL   6u

/* Devices passed through (section 4.13): one USB device, by its ids, by
 * the port it is plugged into, or both. */
static hull_spec_status usb_across(walk *w, const hull_sexpr_form *record,
                                   const hull_sexpr_form *found, uint64_t present);
static const key usb_keys[] = {
	{ .name = "vendor",  .type = STRING, .value = usb_id },
	{ .name = "product", .type = STRING, .value = usb_id },
	{ .name = "serial",  .type = STRING, .value = nonempty },
	{ .name = "port",    .type = STRING, .value = usb_port },
	{ .name = "host",    .type = STRING, .value = nonempty },
};
static const schema usb_device = TABLE_ACROSS(usb_keys, usb_across);

/* Where these sit in usb_keys, for usb_across. */
#define USB_VENDOR  0u
#define USB_PRODUCT 1u
#define USB_SERIAL  2u
#define USB_PORT    3u
#define USB_HOST    4u

/* (devices (root ...)): devices the user may not open, which root mode
 * alone gives (section 7), named as their kinds are. */
static const key root_device_keys[] = {
	{ .name = "serial",   .type = STRINGS, .nonempty = 1, .value = absolute },
	{ .name = "parallel", .type = STRINGS, .nonempty = 1, .value = absolute },
	{ .name = "node",     .type = STRINGS, .nonempty = 1, .value = absolute },
};
static const schema root_devices = TABLE(root_device_keys);

/* An I2C bus given to a vm: its node and the clients on it the guest may
 * address, which vhost-device-i2c asks for by name. */
static const key i2c_bus_keys[] = {
	{ .name = "path",    .type = STRING,  .value = absolute },
	{ .name = "clients", .type = STRINGS, .nonempty = 1, .value = i2c_client },
};
static const schema i2c_bus = TABLE(i2c_bus_keys);

/* (graphics_card (memory "4G")): the card's memory a machine asks of
 * whoever shares the card out, dirigent, before its command starts. */
static const key graphics_card_keys[] = {
	{ .name = "memory", .type = STRING, .required = 1, .value = size },
};
static const schema graphics_card = TABLE(graphics_card_keys);

/* (guaranteed (cpus 4) (memory "2G")): cores of the machine's alone, a
 * cpuset partition, and memory kept from reclaim, memory.min, within the
 * ceiling the host's /etc/hull/users gives its user. */
static const key guaranteed_keys[] = {
	{ .name = "cpus",   .type = COUNT },
	{ .name = "memory", .type = STRING, .value = size },
};
static const schema guaranteed = TABLE(guaranteed_keys);

/* (benchmark (cpus 2) (memory "1G")): a machine to measure a program in,
 * whose results the host's load and I/O do not move: what (guaranteed ...)
 * gives, its CPUs on one NUMA node with its memory, none of it swapped,
 * and what it ran under said as it starts and ends (section 4.10). */
static const key benchmark_keys[] = {
	{ .name = "cpus",   .type = COUNT, .required = 1 },
	{ .name = "memory", .type = STRING, .value = size },
	/* real, the host's; instructions, an emu machine's clock its count. */
	{ .name = "clock",  .type = CHOICE, .choices = clock_values },
};
static const schema benchmark = TABLE(benchmark_keys);

/* (wifi (air "house") (radios 2)): a vm's WiFi radios, hwsim's, or an
 * emulated phone's one, on an air of the core's that every machine naming
 * it shares (section 8, Airs). */
static const key machine_wifi_keys[] = {
	{ .name = "air",    .type = STRING, .required = 1, .value = label },
	{ .name = "radios", .type = COUNT },
};
static const schema machine_wifi = TABLE(machine_wifi_keys);

/* (to (x 55) (y 0) (seconds 15)): a leg of a walk, to there in a line,
 * taking that long. */
static const key leg_keys[] = {
	{ .name = "x",       .type = SIGNED, .required = 1 },
	{ .name = "y",       .type = SIGNED, .required = 1 },
	{ .name = "seconds", .type = NUMBER, .required = 1 },
};
static const schema leg = TABLE(leg_keys);

/* (place (x 5) (y 0) (tx 20) (walk (to ...) ...)): where the machine
 * stands on every air it is on, in metres, and what it sends at, in dBm,
 * set by the core before it runs; and the legs it walks, one after another,
 * from when it runs (section 8.2, Airs), 17 at most, as the core takes. */
static const key place_keys[] = {
	{ .name = "x",    .type = SIGNED, .required = 1 },
	{ .name = "y",    .type = SIGNED, .required = 1 },
	{ .name = "tx",   .type = SIGNED },
	{ .name = "walk", .type = ENTRIES, .nonempty = 1, .record = &leg, .entry = "to" },
};
static const schema place = TABLE(place_keys);

/* (bluetooth (air "house")): a Bluetooth LE controller, a vm's the agent's
 * behind /dev/vhci, a board's its chip's own, an emulated phone's
 * engine/phone_radio.c's, on an air of the core's
 * (section 8.3, Bluetooth). */
static const key machine_bluetooth_keys[] = {
	{ .name = "air", .type = STRING, .required = 1, .value = label },
};
static const schema machine_bluetooth = TABLE(machine_bluetooth_keys);

/* (wpan (air "house") (channel 15)): a vm's IEEE 802.15.4 radio,
 * mac802154_hwsim's wpan0, on an air of the core's (section 8.4). */
static const key machine_wpan_keys[] = {
	{ .name = "air",     .type = STRING, .required = 1, .value = label },
	{ .name = "channel", .type = COUNT },
};
static const schema machine_wpan = TABLE(machine_wpan_keys);

/* (gnss (air "field") (port 2)): a GNSS receiver following the machine's
 * place on an air of the core's, NMEA on a serial port (section 8.2). */
static const key machine_gnss_keys[] = {
	{ .name = "air",  .type = STRING, .required = 1, .value = label },
	{ .name = "port", .type = COUNT },
};
static const schema machine_gnss = TABLE(machine_gnss_keys);

static const key device_keys[] = {
	{ .name = "usb",      .type = ENTRIES, .nonempty = 1, .record = &usb_device, .entry = "device" },
	{ .name = "serial",   .type = STRINGS, .nonempty = 1, .value = absolute },
	{ .name = "parallel", .type = STRINGS, .nonempty = 1, .value = absolute },
	{ .name = "node",     .type = STRINGS, .nonempty = 1, .value = absolute },
	{ .name = "pci",      .type = STRINGS, .nonempty = 1, .value = pci_address },
	{ .name = "gpio",     .type = STRINGS, .nonempty = 1, .value = absolute },
	{ .name = "i2c",      .type = ENTRIES, .nonempty = 1, .record = &i2c_bus, .entry = "bus" },
	{ .name = "root",     .type = RECORD, .record = &root_devices },
};
static const schema devices = TABLE(device_keys);

/* J.2 */
/* What the machine's sound sources play, logged as they play: a file the
 * lines go to, and a directory each stream is kept in as a WAV file. */
static const key audio_keys[] = {
	{ .name = "log",    .type = STRING, .value = nonempty },
	{ .name = "record", .type = STRING, .value = nonempty },
};
static const schema audio = TABLE(audio_keys);

static const key security_keys[] = {
	{ .name = "readonly_root", .type = BOOLEAN },
	{ .name = "no_new_privs",  .type = BOOLEAN },
	{ .name = "verity",        .type = BOOLEAN },
	{ .name = "allow",         .type = SYMBOLS },
};
static const schema security = TABLE(security_keys);

/* (scratch ...): one tmpfs, its size over all its places together. */
static const key scratch_keys[] = {
	{ .name = "size",  .type = STRING,  .required = 1, .value = size },
	{ .name = "paths", .type = STRINGS, .required = 1, .nonempty = 1, .value = absolute },
};
static const schema scratch = TABLE(scratch_keys);

/* A command's name, or an absolute path. */
static const char *command_word(const uint8_t *text, uint32_t length)
{
	if (length != 0u && text[0] == '/')
		return NULL;
	for (uint32_t i = 0u; i < length; i++)
		if (text[i] == '/' || text[i] <= ' ')
			return "must be a command's name, or an absolute path";
	return length != 0u ? NULL : "must be a command's name, or an absolute path";
}

/* A Debian package's name, as its policy has it. */
static const char *package_name(const uint8_t *text, uint32_t length)
{
	for (uint32_t i = 0u; i < length; i++)
		if (!((text[i] >= 'a' && text[i] <= 'z') || (text[i] >= '0' && text[i] <= '9') ||
		      (i > 0u && (text[i] == '+' || text[i] == '-' || text[i] == '.'))))
			return "must be a Debian package's name";
	return length >= 2u ? NULL : "must be a Debian package's name";
}

/* (needs ...): what the host must have. */
static const key needs_keys[] = {
	{ .name = "commands", .type = STRINGS, .nonempty = 1, .value = command_word },
	{ .name = "packages", .type = STRINGS, .nonempty = 1, .value = package_name },
};
static const schema needs = TABLE(needs_keys);

/* J.3: what follows a secret's name. */
static const key secret_keys[] = {
	{ .name = "source", .type = STRING, .required = 1, .value = secret_source },
	{ .name = "expose", .type = CHOICE, .choices = expose_values },
};
static const schema secret = TABLE(secret_keys);

/* J.4 */
static const key medium_keys[] = {
	{ .name = "type",   .type = SYMBOL, .required = 1, .value = identifier },
	{ .name = "source", .type = STRING, .required = 1, .value = medium_source },
	{ .name = "size",   .type = STRING, .value = size },
	/* An eMMC's hardware partitions (project.md section 3.15): each of
	 * its two boot partitions, and its RPMB area, this large. */
	{ .name = "boot",   .type = STRING, .value = size },
	{ .name = "rpmb",   .type = STRING, .value = size },
	/* A flash's geometry and faults (project.md section 3.15): a NAND's
	 * page, its erase block, the blocks that are bad and those that fail
	 * to erase or program, and the program or erase its power goes in. */
	{ .name = "page",      .type = STRING,  .value = size },
	{ .name = "block",     .type = STRING,  .value = size },
	{ .name = "bad",       .type = SYMBOLS, .nonempty = 1, .value = block_number },
	{ .name = "worn",      .type = SYMBOLS, .nonempty = 1, .value = block_number },
	/* A NAND's blocks whose reads the ECC mends at its threshold, so that
	 * UBI scrubs them; until each is erased, each run. */
	{ .name = "bitflips",  .type = SYMBOLS, .nonempty = 1, .value = block_number },
	{ .name = "power_cut", .type = COUNT },
	/* A disk's ATA IDENTIFY, on qemu's x86 PC (engine/pc.c). */
	{ .name = "model",  .type = STRING, .value = disk_model },
	{ .name = "serial", .type = STRING, .value = disk_serial },
};
static const schema medium = TABLE(medium_keys);

/* J.5, an entry per class and per engine. */
static const key vm_keys[] = {
	{ .name = "profile",     .type = CHOICE, .choices = profile_values },
	{ .name = "kernel",      .type = KERNEL },
	{ .name = "cpu_profile", .type = CHOICE, .choices = cpu_values },
	{ .name = "firmware",    .type = CHOICE, .choices = vm_firmware_values },
};
static const schema vm = TABLE(vm_keys);

static const key emu_keys[] = {
	{ .name = "cores_scale", .type = NUMBER },
	{ .name = "boot_limit",  .type = COUNT },
};
static const schema emu = TABLE(emu_keys);

static const key ns_keys[] = {
	{ .name = "binfmt", .type = BOOLEAN },
};
static const schema ns = TABLE(ns_keys);

static const key qemu_keys[] = {
	{ .name = "accel", .type = CHOICE, .choices = accel_values },
	{ .name = "transport", .type = CHOICE, .choices = transport_values },
	{ .name = "share", .type = CHOICE, .choices = share_values },
	{ .name = "iommu", .type = BOOLEAN },
	{ .name = "gpu", .type = CHOICE, .choices = gpu_values },
	{ .name = "sound", .type = CHOICE, .choices = sound_values },
};
static const schema qemu = TABLE(qemu_keys);

/* A PC's machine type, or a microcontroller board booted from its
 * firmware, on qemu or s51 (engine/pc.c's boards). */
static const char *const pc_machine_values[] = {
	"pc", "q35", "isapc", "mac99", "g3beige",
	"arduino-uno", "arduino-duemilanove", "arduino-mega", "arduino-mega-2560-v3",
	"stm32vldiscovery", "bluepill", "netduino2", "netduinoplus2", "olimex-stm32-h405", "lm3s6965evb",
	"lm3s811evb", "microbit", "mps2-an385", "b-l475e-iot01a", "linkit-smart-7688", "at89c51ed2",
	"malta", "maltael",
	"esp32", "esp32-devkitc", "esp32-cam", "heltec-wifi-lora-32", "heltec-wifi-lora-32-v2",
	"ttgo-lora32", "m5stack-core", "esp32s3", "esp32-s3-devkitc-1",
	"heltec-wifi-lora-32-v3", "xiao-esp32s3", "lilygo-t-display-s3", "lilygo-t3-s3", "esp32c3",
	"esp32-c3-devkitm-1", "xiao-esp32c3", "esp32c5", "esp32c6", "esp32-c6-devkitc-1",
	"xiao-esp32c6", "waveshare-esp32c6-lcd-1-3", "esp32c61", "esp32h2", "esp32-h2-devkitm-1", "esp32p4",
	"esp8266", "esp-01", "nodemcu-v2", "d1-mini",
	"esp32-p4-function-ev-board", NULL
};
static const char *const pc_vga_values[]     = { "std", "cirrus", "vmware", "virtio", "vbox", "none",
                                                 NULL };

static const char *const pc_nic_values[]     = { "ne2k_pci", "ne2k_isa", "pcnet", "rtl8139",
                                                 "e1000", "e1000e", "virtio", "vmxnet3", "wifi", "emac",
                                                 "w5500", "enc28j60", NULL };
static const char *const pc_cpu_values[]     = { "host", "max", "qemu64", "486", "pentium",
                                                 "pentium3", "core2duo", "skylake", "penryn", NULL };

static const char *const pc_firmware_values[] = { "bios", "uefi", "uefi-secure", "hal9001", NULL };

static const char *const pc_pointer_values[] = { "ps2", "tablet", NULL };
static const char *const pc_sound_values[] = { "none", "sb16", "adlib", "gus", "es1370", "ac97",
                                               "hda", NULL };

/* The access point beside an ESP32: its name, and WPA2's password where it
 * asks one. One line each of a file, so neither holds a newline. */
static const char *wifi_name(const uint8_t *text, uint32_t length)
{
	return length >= 1u && length <= 32u && memchr(text, '\n', length) == NULL ? NULL :
	       "must be a network's name, 1 to 32 bytes";
}

static const char *wifi_password(const uint8_t *text, uint32_t length)
{
	return length >= 8u && length <= 63u && memchr(text, '\n', length) == NULL ? NULL :
	       "must be a WPA2 password, 8 to 63 bytes";
}

static const key wifi_keys[] = {
	{ .name = "ssid",     .type = STRING, .value = wifi_name },
	{ .name = "password", .type = STRING, .value = wifi_password },
	/* What hull's side joins the board's own access point by. */
	{ .name = "station_password", .type = STRING, .value = wifi_password },
	/* And the name it probes for, where that access point is hidden. */
	{ .name = "station_ssid", .type = STRING, .value = wifi_name },
	{ .name = "rekey", .type = COUNT },
	/* wpa2, the default; wpa3, SAE and protected management frames;
	 * transition, either, as a network moving to WPA3 offers. */
	{ .name = "security", .type = CHOICE, .choices = wifi_security_values },
	/* An air of the core's instead (section 8.2): the board's WiFi among
	 * the vms' radios there, joining their access points, none in qemu. */
	{ .name = "air", .type = STRING, .value = label },
};
static const schema wifi = TABLE(wifi_keys);

/* What is on a board's I2C bus: each part's address where it is not the usual
 * one, and its name where there are two of a kind. */
static const char *const i2c_values[] = { "sht31", "bme280", "tmp105", "ds1338", "at24c256", "ssd1306", "as5600", "ldc1614",
                                           NULL };

static const char *i2c_address(const uint8_t *text, uint32_t length)
{
	int good = length == 4u && text[0] == '0' && text[1] == 'x' && text[2] >= '0' && text[2] <= '7' &&
	           memchr("0123456789abcdef", text[3], 16u) != NULL && text[3] != '\0';

	return good ? NULL : "must be an I2C address, \"0x00\" to \"0x7f\"";
}

/* The bus a part is on: a controller's, i2c0 (where none is said) or i2c1,
 * an STM32F100's or L475's i2c1 to i2c3, as ST numbers them, or gpioSDA-SCL, two pins
 * the firmware works itself. Which a board has is the engine's to say. */
static const char *i2c_bus_name(const uint8_t *text, uint32_t length)
{
	unsigned pins[2] = { 0u, 0u };
	unsigned digits[2] = { 0u, 0u };
	unsigned which = 0u;

	if (length == 4u && memcmp(text, "i2c", 3u) == 0 && text[3] >= '0' && text[3] <= '3')
		return NULL;
	if (length < 7u || memcmp(text, "gpio", 4u) != 0)
		return "must be i2c0 to i2c3 or gpioSDA-SCL, two of the pins 0 to 31";
	for (uint32_t i = 4u; i < length; i++) {
		if (text[i] == '-' && which == 0u && digits[0] > 0u)
			which = 1u;
		else if (text[i] >= '0' && text[i] <= '9' && digits[which] < 2u)
			pins[which] = pins[which] * 10u + (unsigned)(text[i] - '0'), digits[which]++;
		else
			return "must be i2c0 to i2c3 or gpioSDA-SCL, two of the pins 0 to 31";
	}
	return which == 1u && digits[1] > 0u && pins[0] < 32u && pins[1] < 32u && pins[0] != pins[1] ? NULL :
	       "must be i2c0 to i2c3 or gpioSDA-SCL, two of the pins 0 to 31";
}

static const key i2c_keys[] = {
	{ .name = "type",    .type = CHOICE, .required = 1, .choices = i2c_values },
	{ .name = "address", .type = STRING, .value = i2c_address },
	{ .name = "name",    .type = SYMBOL, .value = identifier },
	{ .name = "bus",     .type = STRING, .value = i2c_bus_name },
};
static const schema i2c = TABLE(i2c_keys);

/* What is on a board's SPI: its bus as the chip's maker numbers it, the pin
 * that selects it, by the chip's number or its port, and a display's own: the
 * pins it is wired to, its glass, and how far the board is turned clockwise
 * by who looks at it. An SD card's: what it holds, the blocks of 512 bytes
 * that cannot be read or written, and the one whose writing the power goes
 * in; its bus an ESP32's or S3's own for cards, too, sdmmc, which is no SPI. */
static const char *const spi_values[] = { "as5047p", "st7789", "ili9341", "ssd1680", "sd_card", NULL };
static const char *const spi_bus_values[] = { "spi0", "spi1", "spi2", "spi3", "sdmmc", NULL };
static const char *const spi_turn_values[] = { "0", "90", "180", "270", NULL };

static const char *board_pin(const uint8_t *text, uint32_t length)
{
	const int port = length >= 2u && text[0] == 'P' && text[1] >= 'A' && text[1] <= 'L';
	uint32_t  digits = length - (port ? 2u : 0u);
	int       good = digits == 1u || (digits == 2u && text[length - 2u] != '0');

	for (uint32_t i = length - digits; good && i < length; i++)
		good = text[i] >= '0' && text[i] <= '9';
	return good ? NULL : "must be a pin: a number, or a port's as PB12";
}

static const char *card_block(const uint8_t *text, uint32_t length)
{
	return block_number(text, length) != NULL ? "must be the number of a block of 512 bytes, from 0" : NULL;
}

static const key spi_keys[] = {
	{ .name = "type",     .type = CHOICE, .required = 1, .choices = spi_values },
	{ .name = "bus",      .type = CHOICE, .required = 1, .choices = spi_bus_values },
	{ .name = "select",   .type = SYMBOL, .value = board_pin },
	{ .name = "name",     .type = SYMBOL, .value = identifier },
	{ .name = "dc",       .type = SYMBOL, .value = board_pin },
	{ .name = "reset",    .type = SYMBOL, .value = board_pin },
	{ .name = "light",    .type = SYMBOL, .value = board_pin },
	{ .name = "busy",     .type = SYMBOL, .value = board_pin },
	{ .name = "clock",    .type = SYMBOL, .value = board_pin },
	{ .name = "data",     .type = SYMBOL, .value = board_pin },
	{ .name = "width",    .type = COUNT },
	{ .name = "height",   .type = COUNT },
	{ .name = "turn",     .type = CHOICE, .choices = spi_turn_values },
	{ .name = "inverted", .type = BOOLEAN },
	{ .name = "image",    .type = STRING, .value = nonempty },
	{ .name = "size",     .type = STRING, .value = size },
	{ .name = "bad",      .type = SYMBOLS, .nonempty = 1, .value = card_block },
	{ .name = "power_cut", .type = COUNT },
};
static const schema spi = TABLE(spi_keys);

/* Thermometers on a board's 1-Wire lines: the pin each is on, by the chip's
 * number or its port, and the part's number where it is to have one given. */
static const char *const onewire_values[] = { "ds18b20", "ds1822", "ds18s20", NULL };

static const char *onewire_address(const uint8_t *text, uint32_t length)
{
	int good = length == 15u && text[2] == '-';

	for (uint32_t i = 0u; good && i < length; i++)
		good = i == 2u || (text[i] >= '0' && text[i] <= '9') || (text[i] >= 'a' && text[i] <= 'f');
	return good ? NULL : "must be a part's number as Linux writes it, \"28-0123456789ab\"";
}

static const key onewire_keys[] = {
	{ .name = "type",    .type = CHOICE, .required = 1, .choices = onewire_values },
	{ .name = "pin",     .type = SYMBOL, .required = 1, .value = board_pin },
	{ .name = "address", .type = STRING, .value = onewire_address },
	{ .name = "name",    .type = SYMBOL, .value = identifier },
};
static const schema onewire = TABLE(onewire_keys);

/* What is wrong with a board's flash from power-on (project.md section
 * 5.0): blocks, its 4K sectors, worn out, and bits lost while it was off. */
/* A flash that goes on programming by itself as its supply sags, when the
 * power is cut: how many pages, from the page last programmed or any, and
 * with its bytes or garbage. */
static const char *const runaway_from_values[] = { "last", "any", NULL };
static const char *const runaway_writing_values[] = { "last", "garbage", NULL };
static const key runaway_keys[] = {
	{ .name = "pages",   .type = COUNT, .required = 1 },
	{ .name = "from",    .type = CHOICE, .choices = runaway_from_values },
	{ .name = "writing", .type = CHOICE, .choices = runaway_writing_values },
};
static const schema runaway = TABLE(runaway_keys);

/* A board's supply, sagging below what its chip works at, at random, on
 * average every `dip_every`; of the dips nothing catches, `runaway_percent`
 * run its flash away, as (flash (runaway ...)) says. What catches one is
 * the board's own brown-out reset, as its firmware set it. */
static const key supply_keys[] = {
	{ .name = "dip_every",       .type = STRING, .required = 1, .value = duration },
	{ .name = "runaway_percent", .type = COUNT },
	{ .name = "ram_percent",     .type = COUNT },
};
static const schema board_supply = TABLE(supply_keys);

static const key board_flash_keys[] = {
	{ .name = "worn",    .type = SYMBOLS, .nonempty = 1, .value = block_number },
	{ .name = "flips",   .type = SYMBOLS, .nonempty = 1, .value = flipped_block },
	{ .name = "runaway", .type = RECORD, .record = &runaway },
};
static const schema board_flash = TABLE(board_flash_keys);

/* A W25N01GV SPI NAND on an ESP32's SPI2: what it holds at power-on, and
 * what is wrong with it, in its 1024 blocks of 128K; `bad` the blocks its
 * factory marked. */
static const key board_nand_keys[] = {
	{ .name = "image",   .type = STRING, .value = nonempty },
	{ .name = "worn",    .type = SYMBOLS, .nonempty = 1, .value = block_number },
	{ .name = "flips",   .type = SYMBOLS, .nonempty = 1, .value = flipped_block },
	{ .name = "bad",     .type = SYMBOLS, .nonempty = 1, .value = block_number },
	{ .name = "runaway", .type = RECORD, .record = &runaway },
};
static const schema board_nand = TABLE(board_nand_keys);

/* How a board's firmware is stopped: the byte its UART is sent, and the line
 * it answers once its flash is left alone. */
static const key board_stop_keys[] = {
	{ .name = "byte", .type = COUNT, .required = 1 },
	{ .name = "says", .type = STRING, .required = 1, .value = nonempty },
};
static const schema board_stop = TABLE(board_stop_keys);

static const key pc_keys[] = {
	{ .name = "sound",    .type = CHOICE, .choices = pc_sound_values },
	{ .name = "firmware", .type = CHOICE, .choices = pc_firmware_values },
	{ .name = "nic",     .type = CHOICE, .choices = pc_nic_values },
	{ .name = "machine", .type = CHOICE, .choices = pc_machine_values },
	{ .name = "vga",     .type = CHOICE, .choices = pc_vga_values },
	{ .name = "accel",   .type = CHOICE, .choices = accel_values },
	{ .name = "cpu",     .type = CHOICE, .choices = pc_cpu_values },
	{ .name = "tpm",     .type = BOOLEAN },
	{ .name = "state",   .type = STRING, .value = nonempty },
	{ .name = "boot_key", .type = COUNT },
	/* A board's: a Linux on a Malta or a LinkIt Smart 7688, its initramfs,
	 * its command line and the LinkIt's device tree, and a clock that
	 * counts instructions, 2^N ns each. */
	{ .name = "initrd",  .type = STRING, .value = nonempty },
	{ .name = "append",  .type = STRING, .value = nonempty },
	{ .name = "dtb",     .type = STRING, .value = nonempty },
	{ .name = "icount",  .type = COUNT },
	/* What a board's chance runs from -- which bits a cut leaves, when its
	 * supply dips -- so that a run is made again exactly. */
	{ .name = "seed",    .type = COUNT },
	/* The program or erase of a board's flash its power goes in. */
	{ .name = "power_cut", .type = COUNT },
	{ .name = "flash",   .type = RECORD, .record = &board_flash },
	{ .name = "supply",  .type = RECORD, .record = &board_supply },
	{ .name = "lora",    .type = STRING, .value = nonempty },
	{ .name = "cc1101",  .type = STRING, .value = nonempty },
	/* (nrf24 NAME): an nRF24L01+ on an ESP32's VSPI, on the air NAME. */
	{ .name = "nrf24",   .type = STRING, .value = nonempty },
	/* The CAN bus an ESP32's, C3's, C6's or S3's controller is on, and the
	 * C6's second (section 8, CAN). */
	{ .name = "can",     .type = STRING, .value = nonempty },
	{ .name = "can2",    .type = STRING, .value = nonempty },
	{ .name = "can_crystal", .type = COUNT },
	/* A WAV file of what an ESP32's I2S sends a converter, and what a
	 * microphone on it hears. */
	{ .name = "speaker", .type = STRING, .value = nonempty },
	{ .name = "microphone", .type = CHOICE, .choices = microphone_values, .value = nonempty },
	{ .name = "wifi",    .type = RECORD, .record = &wifi },
	{ .name = "i2c",     .type = ENTRIES, .record = &i2c, .entry = "device" },
	{ .name = "spi",     .type = ENTRIES, .record = &spi, .entry = "device" },
	{ .name = "onewire", .type = ENTRIES, .record = &onewire, .entry = "device" },
	{ .name = "gpu",     .type = CHOICE, .choices = gpu_values },
	{ .name = "pointer", .type = CHOICE, .choices = pc_pointer_values },
	{ .name = "smc",     .type = STRING, .value = nonempty },
	{ .name = "nand",    .type = RECORD, .record = &board_nand },
	{ .name = "stop",    .type = RECORD, .record = &board_stop },
	{ .name = "boot0",   .type = BOOLEAN },
	/* (errata false): a board's chip as its data sheet has it, without the
	 * errata of its silicon that hull models -- an ENC28J60's. */
	{ .name = "errata",  .type = BOOLEAN },
	/* (usb host): a scripted host on a board's USB, `hull exec ID -- usb`. */
	{ .name = "usb",     .type = CHOICE, .choices = usb_values },
	{ .name = "slow_clock", .type = COUNT },
	/* (hse N): a B-L475E-IOT01A's HSE crystal, in Hz. */
	{ .name = "hse",     .type = COUNT },
	{ .name = "efuse",   .type = STRING, .value = nonempty },
};
static const schema pc = TABLE(pc_keys);

/* 86Box's names for its parts, as its own settings name them: hundreds of
 * machines and cards, checked by 86Box against its ROM set, not here. */
static const key box86_keys[] = {
	{ .name = "machine", .type = STRING, .value = nonempty },
	{ .name = "cpu",     .type = STRING, .value = nonempty },
	{ .name = "video",   .type = STRING, .value = nonempty },
	{ .name = "sound",   .type = STRING, .value = nonempty },
};
static const schema box86 = TABLE(box86_keys);

/* A folding phone's outer screen, which it has once folded; the screen's
 * own width and height are the inner one's. */
static const key fold_keys[] = {
	{ .name = "width",  .type = COUNT, .required = 1 },
	{ .name = "height", .type = COUNT, .required = 1 },
};
static const schema fold = TABLE(fold_keys);

static const key mobile_keys[] = {
	{ .name = "gpu",     .type = CHOICE, .choices = phone_gpu_values },
	{ .name = "accel",   .type = CHOICE, .choices = accel_values },
	{ .name = "state",   .type = STRING, .value = nonempty },
	/* Its screen, in pixels and dots per inch: a phone's own shape where
	 * none is given. */
	{ .name = "width",   .type = COUNT },
	{ .name = "height",  .type = COUNT },
	{ .name = "density", .type = COUNT },
	{ .name = "fold",    .type = RECORD, .record = &fold },
	/* warm: from the state it had once booted, kept from an earlier run. */
	{ .name = "start",   .type = CHOICE, .choices = phone_start_values },
	/* A WAV file made of what it plays. */
	{ .name = "speaker", .type = STRING, .value = nonempty },
	/* What it hears: silence, a tone, or a WAV file. */
	{ .name = "microphone", .type = CHOICE, .choices = microphone_values, .value = nonempty },
	/* What its cameras see: an image or a video file. */
	{ .name = "camera", .type = STRING, .value = nonempty },
};
static const schema mobile = TABLE(mobile_keys);

static const key virtualbox_keys[] = {
	{ .name = "gui", .type = BOOLEAN },
};
static const schema virtualbox = TABLE(virtualbox_keys);

/* An Apple II's model and cards (project.md #apple2), hull-apple2's
 * names; which card a slot can hold is AppleWin's and checked there. */
static const char *const apple2_model_values[] = {
	"apple2", "apple2-plus", "apple2e", "apple2e-enhanced", NULL
};
static const char *const apple2_card_values[] = {
	"empty", "videohd", "mockingboard", "mouse", "phasor", "z80", "sam", "hdd", NULL
};
static const key apple2_keys[] = {
	{ .name = "model", .type = CHOICE, .choices = apple2_model_values },
	{ .name = "slot3", .type = CHOICE, .choices = apple2_card_values },
	{ .name = "slot4", .type = CHOICE, .choices = apple2_card_values },
	{ .name = "slot5", .type = CHOICE, .choices = apple2_card_values },
	{ .name = "slot7", .type = CHOICE, .choices = apple2_card_values },
	/* The user's ROM dumps, and where written disks are kept. */
	{ .name = "roms",  .type = STRING, .value = nonempty },
	{ .name = "state", .type = STRING, .value = nonempty },
};
static const schema apple2 = TABLE(apple2_keys);

static const key tuning_keys[] = {
	{ .name = "vm",         .type = RECORD, .record = &vm },
	{ .name = "86box",      .type = RECORD, .record = &box86 },
	{ .name = "emu",        .type = RECORD, .record = &emu },
	{ .name = "ns",         .type = RECORD, .record = &ns },
	{ .name = "qemu",       .type = RECORD, .record = &qemu },
	{ .name = "virtualbox", .type = RECORD, .record = &virtualbox },
	{ .name = "pc",         .type = RECORD, .record = &pc },
	{ .name = "mobile",     .type = RECORD, .record = &mobile },
	{ .name = "apple2",     .type = RECORD, .record = &apple2 },
	{ .name = "docker",     .type = RESERVED },
	{ .name = "vmware",     .type = RESERVED },
	{ .name = "hyperv",     .type = RESERVED },
};
static const schema tuning = TABLE(tuning_keys);

/* netem's Gilbert-Elliott model (tc-netem(8)): p leaves the good state,
 * r the bad, and each state loses its own share. */
static const key gemodel_keys[] = {
	{ .name = "p",         .type = NUMBER, .required = 1 },
	{ .name = "r",         .type = NUMBER },
	{ .name = "bad_loss",  .type = NUMBER },
	{ .name = "good_loss", .type = NUMBER },
};
static const schema gemodel = TABLE(gemodel_keys);

/* One direction of a machine's link to a segment (Appendix D), in
 * netem's terms: the core checks that a probability is at most 1. */
static const key link_way_keys[] = {
	{ .name = "down",      .type = BOOLEAN },
	{ .name = "mtu",       .type = COUNT },
	{ .name = "loss",      .type = NUMBER },
	{ .name = "gemodel",   .type = RECORD, .record = &gemodel },
	{ .name = "duplicate", .type = NUMBER },
	{ .name = "corrupt",   .type = NUMBER },
	{ .name = "delay",     .type = COUNT },
	{ .name = "jitter",    .type = COUNT },
	{ .name = "reorder",   .type = NUMBER },
	{ .name = "rate",      .type = COUNT },
	{ .name = "limit",     .type = COUNT },
	{ .name = "seed",      .type = COUNT },
	{ .name = "correlation", .type = NUMBER },
	{ .name = "distribution", .type = CHOICE, .choices = distribution_values },
};
static const schema link_way = TABLE(link_way_keys);

/* What the machine sends to a segment, and what it is given from it. */
static const key link_keys[] = {
	{ .name = "out", .type = RECORD, .record = &link_way },
	{ .name = "in",  .type = RECORD, .record = &link_way },
};
static const schema link = TABLE(link_keys);

/* A targeted fault on one direction of a link (Appendix D): a matched
 * frame dropped, rewritten or a bit flipped, and replayed. match and set
 * are "OFFSET:HEX"; the core checks the shape and that a probability is
 * at most 1. */
static const key fault_keys[] = {
	{ .name = "match",   .type = STRING, .value = nonempty },
	{ .name = "drop",    .type = NUMBER },
	{ .name = "set",     .type = STRING, .value = nonempty },
	{ .name = "rewrite", .type = NUMBER },
	{ .name = "flip",    .type = NUMBER },
	{ .name = "replay",  .type = NUMBER },
	{ .name = "copies",  .type = COUNT },
	{ .name = "every",   .type = COUNT },
};
static const schema fault = TABLE(fault_keys);

static const key fault_link_keys[] = {
	{ .name = "out", .type = RECORD, .record = &fault },
	{ .name = "in",  .type = RECORD, .record = &fault },
};
static const schema fault_link = TABLE(fault_link_keys);

/* A segment hull addresses (Appendix D): its machines given an address
 * each in the subnet, the IPv6 one, or both, and each other's names. */
static hull_spec_status segment_across(walk *w, const hull_sexpr_form *record,
                                       const hull_sexpr_form *found, uint64_t present);
/* A serial line's port on the machine (project.md section 8, Lines):
 * the first is COM1 or ttyS0; without one, the next its engine has free. */
static const key line_keys[] = {
	{ .name = "port", .type = COUNT },
};
static const schema line_record = TABLE(line_keys);

static const key segment_keys[] = {
	{ .name = "subnet", .type = STRING, .value = subnet },
	{ .name = "subnet6", .type = STRING, .value = subnet6 },
	{ .name = "advertise", .type = BOOLEAN },
	{ .name = "gateway", .type = BOOLEAN },
	{ .name = "advertise_every", .type = STRING, .value = duration },
	{ .name = "advertise_lifetime", .type = STRING, .value = duration },
};
static const schema segment = TABLE_ACROSS(segment_keys, segment_across);

/* Where these sit in segment_keys, for segment_across. */
#define SEGMENT_SUBNET6   1u
#define SEGMENT_ADVERTISE 2u
#define SEGMENT_EVERY     4u
#define SEGMENT_LIFETIME  5u

/* Whether the record's `at` key, present, is `true`. */
static int given_true(const walk *w, const hull_sexpr_form *found, uint64_t present, unsigned at)
{
	hull_sexpr_form head;
	hull_sexpr_form value;

	if (!(present & ((uint64_t)1 << at)))
		return 0;
	hull_sexpr_child(w->doc, &found[at], &head);
	hull_sexpr_next(w->doc, &head, &value);
	return hull_sexpr_is(w->doc, &value, "true");
}

/* Given subnet, subnet6 or both; (advertise true), hull's router
 * advertisements for SLAAC, only of an IPv6 network of /64, the one
 * length SLAAC makes an address in (RFC 4862 5.5.3), and
 * (advertise_every "30s"), the same sent unasked as well, and
 * (advertise_lifetime "60s"), its prefix's lifetimes, only beside it.
 * (gateway true), a way out through .1 and ::1, takes either network. */
static hull_spec_status segment_across(walk *w, const hull_sexpr_form *record,
                                       const hull_sexpr_form *found, uint64_t present)
{
	hull_sexpr_form head;
	hull_sexpr_form value;
	size_t          saved;
	uint8_t         text[64];
	size_t          length = 0u;

	if ((present & 3u) == 0u)
		return fail(w, HULL_SPEC_ERR_MISSING, record->offset,
		            "a segment hull addresses is given its subnet, its subnet6, or both");
	if (!given_true(w, found, present, SEGMENT_ADVERTISE)) {
		unsigned at = present & ((uint64_t)1 << SEGMENT_EVERY) ? SEGMENT_EVERY : SEGMENT_LIFETIME;

		if (!(present & ((uint64_t)1 << at)))
			return HULL_SPEC_OK;
		saved = push_text(w, segment_keys[at].name);
		fail(w, HULL_SPEC_ERR_SHAPE, found[at].offset, at == SEGMENT_EVERY ?
		     "sends hull's router advertisements unasked, which needs (advertise true)" :
		     "is the lifetime of hull's router advertisements, which needs (advertise true)");
		pop(w, saved);
		return HULL_SPEC_ERR_SHAPE;
	}
	if (present & ((uint64_t)1 << SEGMENT_SUBNET6)) {
		hull_sexpr_child(w->doc, &found[SEGMENT_SUBNET6], &head);
		hull_sexpr_next(w->doc, &head, &value);
		if (hull_sexpr_value(w->doc, &value, text, sizeof text - 1u, &length) == HULL_SEXPR_OK &&
		    length > 3u && memcmp(text + length - 3u, "/64", 3u) == 0)
			return HULL_SPEC_OK;
	}
	saved = push_text(w, "advertise");
	fail(w, HULL_SPEC_ERR_SHAPE, found[SEGMENT_ADVERTISE].offset,
	     "advertises an IPv6 network for SLAAC, which needs a subnet6 of /64");
	pop(w, saved);
	return HULL_SPEC_ERR_SHAPE;
}

/* J.1: (ready (command "pg_isready") (interval 1s) (timeout 1m)), what
 * says a machine is ready for those started after it: the command, run
 * in it every interval from its start until it exits 0, or a port of its
 * own taking a connection, (port 5432), for at most the timeout; or, a
 * migration's or any step's before others, that it has ended with 0. */
static const key ready_keys[] = {
	{ .name = "command",  .type = STRINGS, .nonempty = 1 },
	{ .name = "port",     .type = PORT },
	{ .name = "ended",    .type = BOOLEAN },
	{ .name = "interval", .type = STRING, .value = duration },
	{ .name = "timeout",  .type = STRING, .value = duration },
};

/* Where these sit in ready_keys, for ready_across. */
#define READY_COMMAND 0u
#define READY_PORT    1u
#define READY_ENDED   2u

/* A readiness is asked one way: a command, a port, or its end. */
static hull_spec_status ready_across(walk *w, const hull_sexpr_form *record,
                                     const hull_sexpr_form *found, uint64_t present)
{
	int command = (present & ((uint64_t)1 << READY_COMMAND)) != 0u;
	int port    = (present & ((uint64_t)1 << READY_PORT)) != 0u;
	int ended   = (present & ((uint64_t)1 << READY_ENDED)) != 0u;

	if (!command && !port && !ended)
		return fail(w, HULL_SPEC_ERR_MISSING, record->offset,
		            "a readiness is a command run in the machine, a port of its own, or that it "
		            "has ended");
	if (command + port + ended > 1)
		return fail(w, HULL_SPEC_ERR_SHAPE, found[ended ? READY_ENDED : READY_PORT].offset,
		            "cannot stand beside another: a readiness is asked one way");
	return HULL_SPEC_OK;
}
static const schema ready = TABLE_ACROSS(ready_keys, ready_across);

/* J.1 */
static const key machine_keys[] = {
	{ .name = "source",        .type = STRING, .required = 1, .value = nonempty },
	{ .name = "mutable",       .type = CHOICE, .choices = mutable_values },
	{ .name = "writeback",     .type = CHOICE, .choices = writeback_values },
	{ .name = "projection",    .type = CHOICE, .choices = projection_values },
	{ .name = "fidelity",      .type = SYMBOLS, .value = identifier },
	{ .name = "arch",          .type = SYMBOL, .value = identifier },
	{ .name = "command",       .type = STRINGS, .nonempty = 1 },
	{ .name = "workdir",       .type = STRING, .value = absolute },
	{ .name = "env",           .type = MAP, .names = env_name },
	{ .name = "env_file",      .type = STRING, .value = nonempty },
	{ .name = "ports",         .type = ENTRIES, .record = &port, .entry = "port" },
	{ .name = "volumes",       .type = ENTRIES, .record = &volume, .entry = "volume" },
	{ .name = "cpus",          .type = COUNT },
	{ .name = "memory",        .type = STRING, .value = size },
	{ .name = "backend",       .type = SYMBOL, .value = identifier },
	{ .name = "ssh",           .type = CHOICE, .choices = ssh_values },
	{ .name = "restart",       .type = CHOICE, .choices = restart_values },
	{ .name = "on_disconnect", .type = CHOICE, .choices = disconnect_values },
	{ .name = "network",       .type = CHOICE, .choices = network_values },
	{ .name = "segments",      .type = NAMES, .record = &segment, .names = label },
	{ .name = "impair",        .type = MAP, .record = &link, .names = label },
	{ .name = "tamper",        .type = MAP, .record = &fault_link, .names = label },
	{ .name = "init",          .type = STRING, .value = absolute },
	{ .name = "export",        .type = STRING, .value = nonempty },
	{ .name = "owners",        .type = STRING, .value = nonempty },
	{ .name = "layers",        .type = STRINGS, .value = nonempty },
	{ .name = "upper",         .type = STRING, .value = nonempty },
	{ .name = "hostname",      .type = STRING, .value = label },
	{ .name = "security",      .type = RECORD, .record = &security },
	{ .name = "secrets",       .type = MAP, .record = &secret, .names = secret_name },
	{ .name = "media",         .type = ENTRIES, .record = &medium, .entry = "medium" },
	{ .name = "tuning",        .type = RECORD, .record = &tuning },
	{ .name = "bridge",        .type = STRING, .value = interface },
	{ .name = "devices",       .type = RECORD, .record = &devices },
	{ .name = "after",         .type = SYMBOLS, .nonempty = 1, .value = label },
	{ .name = "ready",         .type = RECORD, .record = &ready },
	{ .name = "pool",          .type = STRING, .value = label },
	{ .name = "display",       .type = CHOICE, .choices = display_values },
	{ .name = "user",          .type = STRING, .value = nonempty },
	{ .name = "tmpfs",         .type = STRINGS, .value = tmpfs_place },
	{ .name = "stop_signal",   .type = STRING, .value = nonempty },
	{ .name = "stop_grace",    .type = STRING, .value = duration },
	{ .name = "hosts",         .type = STRINGS, .value = nonempty },
	{ .name = "dns",           .type = STRINGS, .value = nonempty },
	{ .name = "sysctls",       .type = STRINGS, .value = nonempty },
	{ .name = "ulimits",       .type = STRINGS, .value = nonempty },
	{ .name = "shm_size",      .type = STRING, .value = size },
	{ .name = "sleep",         .type = BOOLEAN },
	{ .name = "ends_run",      .type = BOOLEAN },
	{ .name = "arguments",     .type = STRINGS, .nonempty = 1 },
	/* What powers it on once its guest has powered off (section 4.11).
	 * machine_across() finds keys by their place (MACHINE_*): a key is
	 * added after the last, never between. */
	{ .name = "wake",          .type = SYMBOLS, .nonempty = 1, .value = wake_word },
	/* The core's, whatever the engine: stopped once it has run this long,
	 * its status 124 as timeout(1)'s. */
	{ .name = "time_limit",    .type = STRING, .value = duration },
	/* Empty places to write in, all of one size together. */
	{ .name = "scratch",       .type = RECORD, .record = &scratch },
	/* Beside cpus and memory: how many processes it may have, and its
	 * share of a busy processor against the host's 100. */
	{ .name = "processes",     .type = COUNT },
	/* What whoever runs it calls the run, kept in its record. */
	{ .name = "labels",        .type = MAP, .names = env_name },
	{ .name = "cpu_weight",    .type = COUNT },
	/* What a run on the host's own / must find there. */
	{ .name = "needs",         .type = RECORD, .record = &needs },
	/* Serial lines (section 8, Lines), after wake so no key before
	 * moves. */
	{ .name = "lines",         .type = NAMES, .record = &line_record, .names = label },
	/* What its sound sources play, logged (section 5.0): last, so that no
	 * key before it moves. */
	{ .name = "audio",         .type = RECORD, .record = &audio },
	/* The run's stdin the command's (section 4.10), after audio. */
	{ .name = "stdin",         .type = BOOLEAN },
	/* The graphics card, its nodes and as much of its memory as dirigent
	 * leases it, after stdin. */
	{ .name = "graphics_card", .type = RECORD, .record = &graphics_card },
	/* Cores and memory the host's load cannot take, after graphics_card. */
	{ .name = "guaranteed",    .type = RECORD, .record = &guaranteed },
	/* Radios on an air of the core's, after guaranteed. */
	{ .name = "wifi",          .type = RECORD, .record = &machine_wifi },
	/* A cellular modem the guest sees, MBIM on USB, after wifi. */
	{ .name = "modem",         .type = CHOICE, .choices = modem_values },
	/* A machine to measure in, after modem: its (guaranteed ...) and more,
	 * the 65th key, which the walk tracks beyond present's 64 bits. */
	{ .name = "benchmark",     .type = RECORD, .record = &benchmark },
	/* Where it stands on its airs, after benchmark. */
	{ .name = "place",         .type = RECORD, .record = &place },

	/* A Bluetooth LE controller on an air of the core's, after benchmark. */
	{ .name = "bluetooth",     .type = RECORD, .record = &machine_bluetooth },

	/* A GNSS receiver on an air's places, after benchmark. */
	{ .name = "gnss",          .type = RECORD, .record = &machine_gnss },

	/* An IEEE 802.15.4 radio on an air of the core's, after gnss. */
	{ .name = "wpan",          .type = RECORD, .record = &machine_wpan },
};
static hull_spec_status machine_across(walk *w, const hull_sexpr_form *record,
                                       const hull_sexpr_form *found, uint64_t present);
static const schema machine = TABLE_ACROSS(machine_keys, machine_across);

const char *hull_spec_machine_key(unsigned index)
{
	return index < machine.count ? machine.keys[index].name : NULL;
}

const char *hull_spec_choice(const char *path, unsigned index)
{
	const schema *in = &machine;
	const key    *found = NULL;

	while (path != NULL && *path != '\0') {
		const size_t n = strcspn(path, ".");

		if (in == NULL)
			return NULL;
		found = NULL;
		for (unsigned i = 0u; i < in->count && found == NULL; i++)
			if (strlen(in->keys[i].name) == n && memcmp(in->keys[i].name, path, n) == 0)
				found = &in->keys[i];
		if (found == NULL)
			return NULL;
		in = found->record;
		path += n + (path[n] == '.');
	}
	if (found == NULL || found->type != CHOICE)
		return NULL;
	for (unsigned i = 0u; found->choices[i] != NULL; i++)
		if (i == index)
			return found->choices[i];
	return NULL;
}

/* Where these sit in machine_keys, for machine_across; spec_test holds
 * both, a key moved making (network bridge) (bridge NAME) refused. */
#define MACHINE_NETWORK 18u
#define MACHINE_BRIDGE  32u
#define MACHINE_COMMAND 6u
#define MACHINE_ARGUMENTS 49u

/* J.6: (path (from "./src") (to "/app")), what a step copies in. */
static const key path_keys[] = {
	{ .name = "from",  .type = STRING, .required = 1, .value = nonempty },
	{ .name = "to",    .type = STRING, .required = 1, .value = absolute },
	{ .name = "stage", .type = STRING, .value = nonempty },
	{ .name = "unpack", .type = BOOLEAN },
	{ .name = "exclude", .type = STRINGS, .value = nonempty },
};
static const schema path = TABLE(path_keys);

static hull_spec_status step_across(walk *w, const hull_sexpr_form *record,
                                    const hull_sexpr_form *found, uint64_t present);

static const key step_keys[] = {
	{ .name = "name",    .type = STRING, .required = 1, .value = nonempty },
	{ .name = "run",     .type = STRING, .value = nonempty },
	{ .name = "copy",    .type = ENTRIES, .record = &path, .entry = "path" },
	{ .name = "inputs",  .type = STRINGS, .value = nonempty },
	{ .name = "network", .type = BOOLEAN },
	{ .name = "refresh", .type = STRING, .value = duration },
	{ .name = "backend", .type = SYMBOL, .value = identifier },
	{ .name = "discard", .type = STRINGS, .value = absolute },
	{ .name = "env",     .type = MAP, .names = env_name },
	{ .name = "workdir", .type = STRING, .value = absolute },
	{ .name = "user",    .type = STRING, .value = nonempty },
	/* Env whose $NAME is put in from the parent's, as Docker's ENV has it. */
	{ .name = "expand_env", .type = MAP, .names = env_name },
};
static const schema step = TABLE_ACROSS(step_keys, step_across);

/* Where these sit in step_keys, for step_across. */
#define STEP_NETWORK 4u
#define STEP_REFRESH 5u

/* J.6: what the build's image carries, A.4's runtime in its keys, laid
 * over the base's. */
static const key runtime_keys[] = {
	{ .name = "cmd",         .type = STRINGS },
	{ .name = "entrypoint",  .type = STRINGS },
	{ .name = "env",         .type = MAP, .names = env_name },
	{ .name = "ports",       .type = STRINGS, .value = nonempty },
	{ .name = "stop_signal", .type = STRING, .value = nonempty },
	{ .name = "user",        .type = STRING, .value = nonempty },
	{ .name = "volumes",     .type = STRINGS, .value = absolute },
	{ .name = "workdir",     .type = STRING, .value = absolute },
	{ .name = "expand_env",  .type = MAP, .names = env_name },
};
static const schema runtime = TABLE(runtime_keys);

/* J.6: a build before the build, whose tree a step copies from or a later
 * base is, as a Dockerfile's earlier stages are. */
static const key stage_keys[] = {
	{ .name = "name",    .type = STRING, .required = 1, .value = nonempty },
	{ .name = "base",    .type = STRING, .required = 1, .value = nonempty },
	{ .name = "steps",   .type = ENTRIES, .record = &step, .entry = "step" },
	{ .name = "runtime", .type = RECORD, .record = &runtime },
};
static const schema stage = TABLE(stage_keys);

static const key build_keys[] = {
	{ .name = "base",    .type = STRING, .required = 1, .value = nonempty },
	{ .name = "steps",   .type = ENTRIES, .record = &step, .entry = "step" },
	{ .name = "runtime", .type = RECORD, .record = &runtime },
	{ .name = "stages",  .type = ENTRIES, .record = &stage, .entry = "stage" },
};
static const schema build = TABLE(build_keys);

static hull_spec_status file_across(walk *w, const hull_sexpr_form *record,
                                    const hull_sexpr_form *found, uint64_t present);

/* A disk without a machine (section 3.13, `hull disk`): its label, its
 * size, the boot code its first sector carries, and its partitions, each
 * a filesystem filled from a tree. */
static const char *const label_values[]      = { "dos", "gpt", NULL };
static const char *const part_type_values[]  = { "linux", "efi", "fat", "bios", "swap", NULL };
static const char *const filesystem_values[] = { "ext2", "ext3", "ext4", "vfat", "btrfs", "none",
                                                NULL };
static const char *const loader_values[]     = { "syslinux", "extlinux", NULL };

/* A partition's size: a size, or "rest", what the disk has left. */
static const char *part_size(const uint8_t *text, uint32_t length)
{
	if (length == 4u && memcmp(text, "rest", 4u) == 0)
		return NULL;
	return size(text, length) == NULL ? NULL :
	       "must be a size above zero -- digits, then K, M, G or T or nothing -- or \"rest\"";
}

/* A filesystem's feature, as mke2fs's and mkfs.btrfs's -O take it: a name,
 * ^ before it to turn it off. */
static const char *feature(const uint8_t *text, uint32_t length)
{
	uint32_t i = length != 0u && text[0] == '^' ? 1u : 0u;

	if (i == length)
		return "must name a feature, ^ before it to turn it off";
	for (; i < length; i++)
		if (!is_lower(text[i]) && !is_digit(text[i]) && text[i] != '_' && text[i] != '-')
			return "must name a feature, ^ before it to turn it off";
	return NULL;
}

/* How btrfs compresses: an algorithm, and for two of them a level. */
static const char *compression(const uint8_t *text, uint32_t length)
{
	static const char wrong[] = "must be zstd, zlib or lzo, a level after the first two: "
	                            "\"zstd:3\", 1 to 15, or \"zlib:9\", 1 to 9";
	unsigned          level = 0u;
	unsigned          most;

	if (length == 3u && memcmp(text, "lzo", 3u) == 0)
		return NULL;
	if (length < 4u || (memcmp(text, "zstd", 4u) != 0 && memcmp(text, "zlib", 4u) != 0))
		return wrong;
	if (length == 4u)
		return NULL;
	most = text[1] == 's' ? 15u : 9u;
	if (text[4] != ':' || length < 6u || length > 7u || text[5] == '0')
		return wrong;
	for (uint32_t i = 5u; i < length; i++) {
		if (!is_digit(text[i]))
			return wrong;
		level = 10u * level + (unsigned)(text[i] - '0');
	}
	return level <= most ? NULL : wrong;
}

static const key partition_keys[] = {
	{ .name = "name",       .type = STRING, .value = nonempty },
	{ .name = "size",       .type = STRING, .required = 1, .value = part_size },
	{ .name = "type",       .type = CHOICE, .choices = part_type_values },
	{ .name = "active",     .type = BOOLEAN },
	{ .name = "filesystem", .type = CHOICE, .choices = filesystem_values },
	{ .name = "features",   .type = STRINGS, .nonempty = 1, .value = feature },
	{ .name = "volume",     .type = STRING, .value = nonempty },
	{ .name = "compress",   .type = STRING, .value = compression },
	{ .name = "source",     .type = STRING, .value = nonempty },
	{ .name = "owners",     .type = STRING, .value = nonempty },
	{ .name = "modes",      .type = STRING, .value = nonempty },
	{ .name = "devices",    .type = STRING, .value = nonempty },
	{ .name = "subtree",    .type = STRING, .value = nonempty },
	{ .name = "without",    .type = STRINGS, .nonempty = 1, .value = nonempty },
	{ .name = "loader",     .type = CHOICE, .choices = loader_values },
};
static const schema partition = TABLE(partition_keys);

static const key disk_keys[] = {
	{ .name = "label",      .type = CHOICE, .required = 1, .choices = label_values },
	{ .name = "size",       .type = STRING, .value = size },
	{ .name = "boot",       .type = STRING, .value = nonempty },
	{ .name = "partitions", .type = ENTRIES, .required = 1, .nonempty = 1, .record = &partition,
	  .entry = "partition" },
};
static const schema disk = TABLE(disk_keys);


/* The top of a file (J.7): one machine, or several by name, and a build. */
static const key file_keys[] = {
	{ .name = "machine",  .type = RECORD, .record = &machine },
	{ .name = "machines", .type = MAP, .record = &machine, .names = label, .nonempty = 1 },
	{ .name = "build",    .type = RECORD, .record = &build },
	{ .name = "disk",     .type = RECORD, .record = &disk },
};
static const schema file = TABLE_ACROSS(file_keys, file_across);

#define FILE_MACHINE  0u
#define FILE_MACHINES 1u
#define FILE_BUILD    2u
#define FILE_DISK     3u

_Static_assert(sizeof machine_keys / sizeof machine_keys[0] <= MAX_KEYS,
               "a record has more keys than the walk can track");

/* --- values -------------------------------------------------------------- */

static hull_spec_status check_entries(walk *w, const hull_sexpr_form *first, int has_first,
                                      const hull_sexpr_form *record, uint32_t missing_at,
                                      const schema *s, hull_sexpr_form *found,
                                      uint64_t *present);

/* The one value of `entry`, whose key is `head`, which must be of `kind`. */
static hull_spec_status one_value(walk *w, const hull_sexpr_form *entry,
                                  const hull_sexpr_form *head, hull_sexpr_kind kind,
                                  hull_sexpr_form *value, const char *reason)
{
	hull_sexpr_form extra;

	if (!hull_sexpr_next(w->doc, head, value))
		return fail(w, HULL_SPEC_ERR_SHAPE, entry->offset, reason);
	if (value->kind != kind)
		return fail(w, HULL_SPEC_ERR_SHAPE, value->offset, reason);
	if (hull_sexpr_next(w->doc, value, &extra))
		return fail(w, HULL_SPEC_ERR_SHAPE, extra.offset, reason);
	return HULL_SPEC_OK;
}

/* A whole number in minimal decimal, from 1 to `max`. */
static int whole(const hull_sexpr_doc *doc, const hull_sexpr_form *form, uint32_t max)
{
	const uint8_t *text  = doc->data + form->content;
	uint32_t       value = 0u;

	if (form->content_length == 0u || text[0] == '0')
		return 0;
	for (uint32_t i = 0u; i < form->content_length; i++) {
		if (!is_digit(text[i]) || value > (max - (uint32_t)(text[i] - '0')) / 10u)
			return 0;
		value = value * 10u + (uint32_t)(text[i] - '0');
	}
	return 1;
}

/* Digits, then optionally a point and more digits, and not zero. */
static int decimal(const hull_sexpr_doc *doc, const hull_sexpr_form *form)
{
	const uint8_t *text   = doc->data + form->content;
	uint32_t       length = form->content_length;
	uint32_t       i      = 0u;
	int            zero   = 1;

	while (i < length && is_digit(text[i])) {
		zero &= text[i] == '0';
		i++;
	}
	if (i == 0u || (i > 1u && text[0] == '0'))
		return 0;
	if (i < length) {
		uint32_t point = i++;

		while (i < length && is_digit(text[i])) {
			zero &= text[i] == '0';
			i++;
		}
		if (i == point + 1u)
			return 0;
	}
	return i == length && !zero;
}

/* An optional minus, at most seven digits, without leading zeros, then
 * optionally a point and more digits: zero is one. */
static int signed_decimal(const hull_sexpr_doc *doc, const hull_sexpr_form *form)
{
	const uint8_t *text   = doc->data + form->content;
	uint32_t       length = form->content_length;
	uint32_t       i      = length != 0u && text[0] == '-' ? 1u : 0u;
	uint32_t       start  = i;

	while (i < length && is_digit(text[i]))
		i++;
	if (i == start || i - start > 7u || (i - start > 1u && text[start] == '0'))
		return 0;
	if (i < length) {
		uint32_t point = i++;

		if (text[point] != '.')
			return 0;
		while (i < length && is_digit(text[i]))
			i++;
		if (i == point + 1u)
			return 0;
	}
	return i == length;
}

static hull_spec_status apply(walk *w, rule r, const hull_sexpr_form *form)
{
	const char *reason;

	if (r == NULL)
		return HULL_SPEC_OK;
	reason = r(w->doc->data + form->content, form->content_length);
	return reason == NULL ? HULL_SPEC_OK : fail(w, HULL_SPEC_ERR_VALUE, form->offset, reason);
}

static int chosen(const hull_sexpr_doc *doc, const hull_sexpr_form *form,
                  const char *const *choices)
{
	for (; *choices != NULL; choices++)
		if (hull_sexpr_is(doc, form, *choices))
			return 1;
	return 0;
}

/* Whether a string, as written, is one of `choices`. */
static int among(const hull_sexpr_doc *doc, const hull_sexpr_form *form, const char *const *choices)
{
	for (; *choices != NULL; choices++)
		if (form->content_length == strlen(*choices) &&
		    memcmp(doc->data + form->content, *choices, form->content_length) == 0)
			return 1;
	return 0;
}

/* Every value after `head` is of `kind` and passes `r`. */
static hull_spec_status each_value(walk *w, const hull_sexpr_form *entry,
                                   const hull_sexpr_form *head, const key *k,
                                   hull_sexpr_kind kind, const char *reason)
{
	hull_sexpr_form  value;
	hull_spec_status status;
	int              more = hull_sexpr_next(w->doc, head, &value);

	if (!more && k->nonempty)
		return fail(w, HULL_SPEC_ERR_SHAPE, entry->offset, reason);
	for (; more; more = hull_sexpr_next(w->doc, &value, &value)) {
		if (value.kind != kind)
			return fail(w, HULL_SPEC_ERR_SHAPE, value.offset, reason);
		status = apply(w, k->value, &value);
		if (status != HULL_SPEC_OK)
			return status;
	}
	return HULL_SPEC_OK;
}

static hull_spec_status check_record(walk *w, const hull_sexpr_form *record,
                                     const hull_sexpr_form *head, const schema *s)
{
	hull_sexpr_form found[MAX_KEYS];
	hull_sexpr_form first;
	uint64_t        present = 0u;
	int             has     = hull_sexpr_next(w->doc, head, &first);

	return check_entries(w, &first, has, record, record->offset, s, found, &present);
}

/* (plural (singular ...) ...) */
static hull_spec_status check_list(walk *w, const hull_sexpr_form *entry,
                                   const hull_sexpr_form *head, const key *k)
{
	hull_sexpr_form  item;
	hull_sexpr_form  name;
	hull_spec_status status;
	int              more = hull_sexpr_next(w->doc, head, &item);

	if (!more && k->nonempty)
		return fail(w, HULL_SPEC_ERR_SHAPE, entry->offset, "holds at least one entry");
	for (; more; more = hull_sexpr_next(w->doc, &item, &item)) {
		size_t saved;

		if (item.kind != HULL_SEXPR_LIST || !hull_sexpr_child(w->doc, &item, &name) ||
		    name.kind != HULL_SEXPR_SYMBOL)
			return fail(w, HULL_SPEC_ERR_SHAPE, item.offset,
			            "holds only entries, each a list opening with its key");
		saved = push_form(w, &name);
		if (!hull_sexpr_is(w->doc, &name, k->entry))
			return fail(w, HULL_SPEC_ERR_UNKNOWN, name.offset,
			            "is not the entry this list holds");
		status = check_record(w, &item, &name, k->record);
		if (status != HULL_SPEC_OK)
			return status;
		pop(w, saved);
	}
	return HULL_SPEC_OK;
}

/* (key (name ...) ...), the names the user's own. */
static hull_spec_status check_map(walk *w, const hull_sexpr_form *entry,
                                  const hull_sexpr_form *head, const key *k)
{
	hull_sexpr_form  item;
	hull_sexpr_form  name;
	hull_sexpr_form  value;
	hull_spec_status status;
	int              more = hull_sexpr_next(w->doc, head, &item);

	if (!more && k->nonempty)
		return fail(w, HULL_SPEC_ERR_SHAPE, entry->offset, "holds at least one name");
	for (; more; more = hull_sexpr_next(w->doc, &item, &item)) {
		hull_sexpr_form earlier;
		hull_sexpr_form earlier_name;
		size_t          saved;

		if (item.kind != HULL_SEXPR_LIST || !hull_sexpr_child(w->doc, &item, &name) ||
		    name.kind != HULL_SEXPR_SYMBOL)
			return fail(w, HULL_SPEC_ERR_SHAPE, item.offset,
			            "holds only entries, each a list opening with its name");
		saved = push_form(w, &name);
		status = apply(w, k->names, &name);
		if (status != HULL_SPEC_OK)
			return status;
		hull_sexpr_next(w->doc, head, &earlier);
		for (; earlier.offset != item.offset; hull_sexpr_next(w->doc, &earlier, &earlier)) {
			hull_sexpr_child(w->doc, &earlier, &earlier_name);
			if (same_name(w->doc, &earlier_name, &name))
				return fail(w, HULL_SPEC_ERR_DUPLICATE, item.offset, "is named twice");
		}
		if (k->record != NULL)
			status = check_record(w, &item, &name, k->record);
		else
			status = one_value(w, &item, &name, HULL_SEXPR_STRING, &value,
			                   "takes one string");
		if (status != HULL_SPEC_OK)
			return status;
		pop(w, saved);
	}
	return HULL_SPEC_OK;
}

/* (key "name" (name ...) ...): each a name alone, as a string, or a name
 * with a record; no name twice, whichever its form. */
static hull_spec_status check_names(walk *w, const hull_sexpr_form *head, const key *k)
{
	hull_sexpr_form  item;
	hull_spec_status status;
	int              more = hull_sexpr_next(w->doc, head, &item);

	for (; more; more = hull_sexpr_next(w->doc, &item, &item)) {
		hull_sexpr_form earlier;
		hull_sexpr_form name = item;
		hull_sexpr_form earlier_name;
		size_t          saved;

		if (item.kind == HULL_SEXPR_LIST &&
		    (!hull_sexpr_child(w->doc, &item, &name) || name.kind != HULL_SEXPR_SYMBOL))
			return fail(w, HULL_SPEC_ERR_SHAPE, item.offset,
			            "holds names, each a string or a list opening with its name");
		if (item.kind != HULL_SEXPR_LIST && item.kind != HULL_SEXPR_STRING)
			return fail(w, HULL_SPEC_ERR_SHAPE, item.offset,
			            "holds names, each a string or a list opening with its name");
		status = apply(w, k->names, &name);
		if (status != HULL_SPEC_OK)
			return status;
		hull_sexpr_next(w->doc, head, &earlier);
		for (; earlier.offset != item.offset; hull_sexpr_next(w->doc, &earlier, &earlier)) {
			earlier_name = earlier;
			if (earlier.kind == HULL_SEXPR_LIST)
				hull_sexpr_child(w->doc, &earlier, &earlier_name);
			if (same_name(w->doc, &earlier_name, &name))
				return fail(w, HULL_SPEC_ERR_DUPLICATE, item.offset, "is named twice");
		}
		if (item.kind != HULL_SEXPR_LIST)
			continue;
		saved = push_form(w, &name);
		status = check_record(w, &item, &name, k->record);
		if (status != HULL_SPEC_OK)
			return status;
		pop(w, saved);
	}
	return HULL_SPEC_OK;
}

/* The values of `entry`, whose key `head` is `k`. */
static hull_spec_status check_value(walk *w, const hull_sexpr_form *entry,
                                    const hull_sexpr_form *head, const key *k)
{
	hull_sexpr_form  value;
	hull_spec_status status;

	switch (k->type) {
	case STRING:
		status = one_value(w, entry, head, HULL_SEXPR_STRING, &value, "takes one string");
		return status != HULL_SPEC_OK ? status : apply(w, k->value, &value);
	case STRINGS:
		return each_value(w, entry, head, k, HULL_SEXPR_STRING,
		                  k->nonempty ? "takes one string or more" : "takes only strings");
	case SYMBOL:
		status = one_value(w, entry, head, HULL_SEXPR_SYMBOL, &value, "takes one symbol");
		return status != HULL_SPEC_OK ? status : apply(w, k->value, &value);
	case SYMBOLS:
		return each_value(w, entry, head, k, HULL_SEXPR_SYMBOL, "takes only symbols");
	case CHOICE:
		/* A choice that also takes a file names its rule: (microphone
		 * tone) or (microphone "./heard.wav"). An engine reads the two
		 * alike, so a string that is one of the words is neither. */
		if (k->value != NULL && hull_sexpr_next(w->doc, head, &value) &&
		    value.kind == HULL_SEXPR_STRING) {
			status = one_value(w, entry, head, HULL_SEXPR_STRING, &value,
			                   "takes one symbol or one string");
			if (status == HULL_SPEC_OK && among(w->doc, &value, k->choices))
				return fail(w, HULL_SPEC_ERR_VALUE, value.offset,
				            "is a word of this key's, taken without quotes: a file of that name "
				            "is \"./NAME\"");
			return status != HULL_SPEC_OK ? status : apply(w, k->value, &value);
		}
		status = one_value(w, entry, head, HULL_SEXPR_SYMBOL, &value, "takes one symbol");
		if (status == HULL_SPEC_OK && !chosen(w->doc, &value, k->choices))
			return fail(w, HULL_SPEC_ERR_VALUE, value.offset, "is not one of this key's values");
		return status;
	case BOOLEAN:
		status = one_value(w, entry, head, HULL_SEXPR_SYMBOL, &value, "takes true or false");
		if (status == HULL_SPEC_OK && !hull_sexpr_is(w->doc, &value, "true") &&
		    !hull_sexpr_is(w->doc, &value, "false"))
			return fail(w, HULL_SPEC_ERR_VALUE, value.offset, "takes true or false");
		return status;
	case COUNT:
	case PORT:
		/* A number in quotes, as (memory "8G") beside it is: the first
		 * thing fmake wrote, 2026-11-12. Said so, where the shape alone
		 * left it to guess. */
		if (hull_sexpr_next(w->doc, head, &value) && value.kind == HULL_SEXPR_STRING)
			return fail(w, HULL_SPEC_ERR_SHAPE, value.offset,
			            "takes a number written bare, 4 and not \"4\"");
		status = one_value(w, entry, head, HULL_SEXPR_SYMBOL, &value, "takes one number");
		if (status == HULL_SPEC_OK && !whole(w->doc, &value, k->type == PORT ? 65535u : UINT32_MAX))
			return fail(w, HULL_SPEC_ERR_VALUE, value.offset, k->type == PORT ?
			            "must be a port, from 1 to 65535" :
			            "must be a whole number from 1, without leading zeros");
		return status;
	case NUMBER:
		status = one_value(w, entry, head, HULL_SEXPR_SYMBOL, &value, "takes one number");
		if (status == HULL_SPEC_OK && !decimal(w->doc, &value))
			return fail(w, HULL_SPEC_ERR_VALUE, value.offset,
			            "must be a number above zero: 2, 1.5");
		return status;
	case SIGNED:
		if (hull_sexpr_next(w->doc, head, &value) && value.kind == HULL_SEXPR_STRING)
			return fail(w, HULL_SPEC_ERR_SHAPE, value.offset,
			            "takes a number written bare, -5 and not \"-5\"");
		status = one_value(w, entry, head, HULL_SEXPR_SYMBOL, &value, "takes one number");
		if (status == HULL_SPEC_OK && !signed_decimal(w->doc, &value))
			return fail(w, HULL_SPEC_ERR_VALUE, value.offset,
			            "must be a number of at most seven digits before any point: 0, -5, 12.5");
		return status;
	case KERNEL:
		if (hull_sexpr_next(w->doc, head, &value) && value.kind == HULL_SEXPR_STRING)
			status = one_value(w, entry, head, HULL_SEXPR_STRING, &value, "takes one value");
		else
			status = one_value(w, entry, head, HULL_SEXPR_SYMBOL, &value, "takes one value");
		if (status != HULL_SPEC_OK)
			return status;
		if (value.kind == HULL_SEXPR_STRING) {
			static const char *const schemes[] = { "path:", NULL };

			if (!has_scheme(w->doc->data + value.content, value.content_length, schemes))
				return fail(w, HULL_SPEC_ERR_VALUE, value.offset,
				            "must be bundled, fetched, hull, image or \"path:<file>\"");
		} else if (!hull_sexpr_is(w->doc, &value, "bundled") &&
		           !hull_sexpr_is(w->doc, &value, "fetched") &&
		           !hull_sexpr_is(w->doc, &value, "hull") &&
		           !hull_sexpr_is(w->doc, &value, "image")) {
			return fail(w, HULL_SPEC_ERR_VALUE, value.offset,
			            "must be bundled, fetched, hull, image or \"path:<file>\"");
		}
		return HULL_SPEC_OK;
	case RECORD:
		return check_record(w, entry, head, k->record);
	case ENTRIES:
		return check_list(w, entry, head, k);
	case MAP:
		return check_map(w, entry, head, k);
	case NAMES:
		return check_names(w, head, k);
	case RESERVED:
		return fail(w, HULL_SPEC_ERR_UNKNOWN, head->offset,
		            "is reserved, and defined with its engine's adapter");
	}
	return fail(w, HULL_SPEC_ERR_UNKNOWN, head->offset, "has no type");
}

/* --- records ------------------------------------------------------------- */

/*
 * The entries from `first` on, held to `s`. `found` and `present` say
 * which keys were given and where, for the rules across keys and for the
 * caller. A required key that is missing is reported at `missing_at`.
 */
static hull_spec_status check_entries(walk *w, const hull_sexpr_form *first, int has_first,
                                      const hull_sexpr_form *record, uint32_t missing_at,
                                      const schema *s, hull_sexpr_form *found,
                                      uint64_t *present)
{
	hull_sexpr_form  entry = *first;
	hull_sexpr_form  head;
	hull_spec_status status;
	int              more  = has_first;
	uint64_t         beyond = 0u;  /* keys 64 on, which no rule across keys reads */

	*present = 0u;
	for (; more; more = hull_sexpr_next(w->doc, &entry, &entry)) {
		unsigned i;
		size_t   saved;

		if (entry.kind != HULL_SEXPR_LIST || !hull_sexpr_child(w->doc, &entry, &head) ||
		    head.kind != HULL_SEXPR_SYMBOL)
			return fail(w, HULL_SPEC_ERR_SHAPE, entry.offset,
			            "is not an entry: a list opening with its key");
		saved = push_form(w, &head);
		for (i = 0u; i < s->count; i++)
			if (hull_sexpr_is(w->doc, &head, s->keys[i].name))
				break;
		if (i == s->count)
			return fail(w, HULL_SPEC_ERR_UNKNOWN, head.offset, "is not a key here");
		if (i < 64u ? (*present & ((uint64_t)1 << i)) != 0u : (beyond & ((uint64_t)1 << (i - 64u))) != 0u)
			return fail(w, HULL_SPEC_ERR_DUPLICATE, entry.offset, "is given twice");
		if (i < 64u)
			*present |= (uint64_t)1 << i;
		else
			beyond |= (uint64_t)1 << (i - 64u);
		found[i] = entry;
		status = check_value(w, &entry, &head, &s->keys[i]);
		if (status != HULL_SPEC_OK)
			return status;
		pop(w, saved);
	}
	for (unsigned i = 0u; i < s->count; i++) {
		int given = i < 64u ? (*present & ((uint64_t)1 << i)) != 0u
		                    : (beyond & ((uint64_t)1 << (i - 64u))) != 0u;

		if (s->keys[i].required && !given) {
			size_t saved = push_text(w, s->keys[i].name);

			status = fail(w, HULL_SPEC_ERR_MISSING, missing_at, "is required");
			pop(w, saved);
			return status;
		}
	}
	return s->across == NULL ? HULL_SPEC_OK : s->across(w, record, found, *present);
}

/* (bridge NAME) names the host bridge (network bridge) joins, and means
 * nothing on another network. */
static hull_spec_status machine_across(walk *w, const hull_sexpr_form *record,
                                       const hull_sexpr_form *found, uint64_t present)
{
	hull_sexpr_form head;
	hull_sexpr_form value;
	size_t          saved;

	(void)record;
	if ((present & ((uint64_t)1 << MACHINE_COMMAND)) && (present & ((uint64_t)1 << MACHINE_ARGUMENTS))) {
		saved = push_text(w, "arguments");
		fail(w, HULL_SPEC_ERR_SHAPE, found[MACHINE_ARGUMENTS].offset,
		     "cannot stand beside command: command is all that runs, arguments what the image's "
		     "entrypoint is given");
		pop(w, saved);
		return HULL_SPEC_ERR_SHAPE;
	}
	if (!(present & ((uint64_t)1 << MACHINE_BRIDGE)))
		return HULL_SPEC_OK;
	if (present & ((uint64_t)1 << MACHINE_NETWORK)) {
		hull_sexpr_child(w->doc, &found[MACHINE_NETWORK], &head);
		hull_sexpr_next(w->doc, &head, &value);
		if (hull_sexpr_is(w->doc, &value, "bridge"))
			return HULL_SPEC_OK;
	}
	hull_sexpr_child(w->doc, &found[MACHINE_BRIDGE], &head);
	hull_sexpr_next(w->doc, &head, &value);
	saved = push_text(w, "bridge");
	fail(w, HULL_SPEC_ERR_VALUE, value.offset, "needs (network bridge)");
	pop(w, saved);
	return HULL_SPEC_ERR_VALUE;
}

/* J.6: refresh dates a step's cache, which is only dated with a network. */
static hull_spec_status step_across(walk *w, const hull_sexpr_form *record,
                                    const hull_sexpr_form *found, uint64_t present)
{
	hull_sexpr_form head;
	hull_sexpr_form value;
	size_t          saved;

	(void)record;
	if (!(present & ((uint64_t)1 << STEP_REFRESH)))
		return HULL_SPEC_OK;
	if (present & ((uint64_t)1 << STEP_NETWORK)) {
		hull_sexpr_child(w->doc, &found[STEP_NETWORK], &head);
		hull_sexpr_next(w->doc, &head, &value);
		if (hull_sexpr_is(w->doc, &value, "true"))
			return HULL_SPEC_OK;
	}
	saved = push_text(w, "refresh");
	fail(w, HULL_SPEC_ERR_VALUE, found[STEP_REFRESH].offset, "needs (network true)");
	pop(w, saved);
	return HULL_SPEC_ERR_VALUE;
}

/* The most machines a file's start order is checked over; more than a
 * run takes (HULL_NAMES_MEMBERS), so a file a run refuses is not
 * refused here first. */
#define ORDER_MACHINES 512u

/* The value of a machine's `key` entry, its head's first sibling, or 0. */
static int machine_entry(const hull_sexpr_doc *doc, const hull_sexpr_form *machine,
                         const char *key, hull_sexpr_form *entry)
{
	hull_sexpr_form item;
	hull_sexpr_form head;
	int             more = hull_sexpr_child(doc, machine, &item) &&
	                       hull_sexpr_next(doc, &item, &item);

	for (; more; more = hull_sexpr_next(doc, &item, &item))
		if (item.kind == HULL_SEXPR_LIST && hull_sexpr_child(doc, &item, &head) &&
		    hull_sexpr_is(doc, &head, key)) {
			*entry = item;
			return 1;
		}
	return 0;
}

/* (after NAME ...) names siblings in (machines ...), none itself, and no
 * machine waits on itself through others: such a file could start none of
 * them. Kahn's order: what waits on nothing left starts, until nothing
 * does; any left over wait in a ring. */
static hull_spec_status order_across(walk *w, const hull_sexpr_form *machines)
{
	static hull_sexpr_form names[ORDER_MACHINES];
	static hull_sexpr_form afters[ORDER_MACHINES];
	static uint8_t         has_after[ORDER_MACHINES];
	static uint8_t         started[ORDER_MACHINES];
	hull_sexpr_form        machine;
	hull_sexpr_form        value;
	unsigned               count = 0u;
	unsigned               left;
	int                    more;
	size_t                 saved;

	hull_sexpr_child(w->doc, machines, &machine);
	for (more = hull_sexpr_next(w->doc, &machine, &machine); more && count < ORDER_MACHINES;
	     more = hull_sexpr_next(w->doc, &machine, &machine)) {
		hull_sexpr_child(w->doc, &machine, &names[count]);
		has_after[count] = (uint8_t)machine_entry(w->doc, &machine, "after", &afters[count]);
		started[count] = 0u;
		count++;
	}
	for (unsigned i = 0u; i < count; i++) {
		if (!has_after[i])
			continue;
		hull_sexpr_child(w->doc, &afters[i], &value);
		while (hull_sexpr_next(w->doc, &value, &value)) {
			const char *why = NULL;
			unsigned    j;

			for (j = 0u; j < count && !same_name(w->doc, &names[j], &value); j++)
				;
			if (j == count)
				why = "is not a machine of this file";
			else if (j == i)
				why = "is this machine: it cannot start after itself";
			if (why != NULL) {
				saved = push_text(w, "machines");
				push_form(w, &names[i]);
				push_text(w, "after");
				fail(w, HULL_SPEC_ERR_VALUE, value.offset, why);
				pop(w, saved);
				return HULL_SPEC_ERR_VALUE;
			}
		}
	}
	for (left = count; left > 0u;) {
		unsigned now = 0u;

		for (unsigned i = 0u; i < count; i++) {
			int waits = 0;

			if (started[i])
				continue;
			if (has_after[i]) {
				hull_sexpr_child(w->doc, &afters[i], &value);
				while (!waits && hull_sexpr_next(w->doc, &value, &value))
					for (unsigned j = 0u; j < count; j++)
						if (same_name(w->doc, &names[j], &value) && !started[j])
							waits = 1;
			}
			if (!waits) {
				started[i] = 1u;
				now++;
			}
		}
		if (now == 0u)
			break;
		left -= now;
	}
	if (left == 0u)
		return HULL_SPEC_OK;
	for (unsigned i = 0u; i < count; i++)
		if (!started[i]) {
			saved = push_text(w, "machines");
			push_form(w, &names[i]);
			push_text(w, "after");
			fail(w, HULL_SPEC_ERR_VALUE, afters[i].offset,
			     "waits on a machine that waits on it: none of them could start");
			pop(w, saved);
			break;
		}
	return HULL_SPEC_ERR_VALUE;
}

static hull_spec_status file_across(walk *w, const hull_sexpr_form *record,
                                    const hull_sexpr_form *found, uint64_t present)
{
	hull_sexpr_form entry;
	size_t          saved;

	(void)record;
	if ((present & ((uint64_t)1 << FILE_MACHINE)) && (present & ((uint64_t)1 << FILE_MACHINES))) {
		saved = push_text(w, "machines");
		fail(w, HULL_SPEC_ERR_SHAPE, found[FILE_MACHINES].offset,
		     "cannot stand beside machine: a file holds one or the other");
		pop(w, saved);
		return HULL_SPEC_ERR_SHAPE;
	}
	if (present == 0u)
		return fail(w, HULL_SPEC_ERR_MISSING, 0u, "a file holds machine, machines, build or disk");
	/* A lone machine has no sibling to start after, nor one to be ready
	 * for or to stop as it ends. */
	if (present & ((uint64_t)1 << FILE_MACHINE)) {
		static const char *const keys[] = { "after", "ready", "ends_run" };

		for (unsigned i = 0u; i < 3u; i++)
			if (machine_entry(w->doc, &found[FILE_MACHINE], keys[i], &entry)) {
				saved = push_text(w, "machine");
				push_text(w, keys[i]);
				fail(w, HULL_SPEC_ERR_SHAPE, entry.offset,
				     "orders the machines of a (machines ...) file, and a lone machine has no "
				     "others");
				pop(w, saved);
				return HULL_SPEC_ERR_SHAPE;
			}
	}
	if (present & ((uint64_t)1 << FILE_MACHINES))
		return order_across(w, &found[FILE_MACHINES]);
	return HULL_SPEC_OK;
}

/* A device is its ids, both, or its port; a serial number tells apart
 * two of one vendor's and product's, so it needs them. */
static hull_spec_status usb_across(walk *w, const hull_sexpr_form *record,
                                   const hull_sexpr_form *found, uint64_t present)
{
	int         vendor  = (present & ((uint64_t)1 << USB_VENDOR)) != 0u;
	int         product = (present & ((uint64_t)1 << USB_PRODUCT)) != 0u;
	const char *why;
	unsigned    at;
	size_t      saved;

	if (!vendor && !product && !(present & ((uint64_t)1 << USB_PORT)))
		return fail(w, HULL_SPEC_ERR_MISSING, record->offset,
		            "a USB device is its vendor and product, or the port it is plugged into");
	if (vendor != product) {
		at = vendor ? USB_VENDOR : USB_PRODUCT;
		why = vendor ? "needs product beside it: a device is both ids" :
		               "needs vendor beside it: a device is both ids";
	} else if ((present & ((uint64_t)1 << USB_SERIAL)) && !vendor) {
		at = USB_SERIAL;
		why = "tells apart devices of one vendor and product: it needs both";
	} else if ((present & ((uint64_t)1 << USB_HOST)) && !vendor) {
		at = USB_HOST;
		why = "is where the device is plugged in, found there by its vendor and product: "
		      "it needs both";
	} else if ((present & ((uint64_t)1 << USB_HOST)) &&
	           (present & (((uint64_t)1 << USB_SERIAL) | ((uint64_t)1 << USB_PORT)))) {
		at = USB_HOST;
		why = "finds the device by its vendor and product alone: no serial or port beside it";
	} else {
		return HULL_SPEC_OK;
	}
	saved = push_text(w, usb_keys[at].name);
	fail(w, HULL_SPEC_ERR_SHAPE, found[at].offset, why);
	pop(w, saved);
	return HULL_SPEC_ERR_SHAPE;
}

static hull_spec_status volume_across(walk *w, const hull_sexpr_form *record,
                                      const hull_sexpr_form *found, uint64_t present)
{
	const char *why = NULL;
	unsigned    at = VOLUME_LAYERS;
	size_t      saved;

	if (!(present & ((uint64_t)1 << VOLUME_HOST)) && !(present & ((uint64_t)1 << VOLUME_LAYERS)) &&
	    !(present & ((uint64_t)1 << VOLUME_BLOCK)))
		return fail(w, HULL_SPEC_ERR_MISSING, record->offset,
		            "a volume is a host directory, a stack of layers or an image: host, "
		            "layers or block");
	if ((present & ((uint64_t)1 << VOLUME_BLOCK)) &&
	    (present & (((uint64_t)1 << VOLUME_HOST) | ((uint64_t)1 << VOLUME_LAYERS)))) {
		at = VOLUME_BLOCK;
		why = "cannot stand beside host or layers: a volume is one of the three";
	} else if ((present & ((uint64_t)1 << VOLUME_HOST)) && (present & ((uint64_t)1 << VOLUME_LAYERS))) {
		why = "cannot stand beside host: a volume is one directory or a stack of them";
	} else if ((present & ((uint64_t)1 << VOLUME_FILL)) && !(present & ((uint64_t)1 << VOLUME_HOST))) {
		at = VOLUME_FILL;
		why = "fills a host directory, as compose fills a named volume: it needs host";
	} else if ((present & ((uint64_t)1 << VOLUME_UPPER)) && !(present & ((uint64_t)1 << VOLUME_LAYERS))) {
		at = VOLUME_UPPER;
		why = "is a stack's: it needs layers";
	} else if ((present & ((uint64_t)1 << VOLUME_UPPER)) && (present & ((uint64_t)1 << VOLUME_MODE))) {
		hull_sexpr_form head;
		hull_sexpr_form value;

		hull_sexpr_child(w->doc, &found[VOLUME_MODE], &head);
		hull_sexpr_next(w->doc, &head, &value);
		if (hull_sexpr_is(w->doc, &value, "ro")) {
			at = VOLUME_UPPER;
			why = "keeps writes, which a volume of (mode ro) has none of";
		}
	}
	if (why == NULL)
		return HULL_SPEC_OK;
	saved = push_text(w, volume_keys[at].name);
	fail(w, HULL_SPEC_ERR_SHAPE, found[at].offset, why);
	pop(w, saved);
	return HULL_SPEC_ERR_SHAPE;
}

/* --- the calls ----------------------------------------------------------- */

hull_spec_status hull_spec_open(hull_spec *spec, const uint8_t *data, size_t length,
                                hull_spec_error *error)
{
	hull_sexpr_error  syntax;
	hull_sexpr_form   found[MAX_KEYS];
	hull_sexpr_form   first;
	hull_spec_status  status;
	uint64_t          present = 0u;
	walk              w;

	memset(spec, 0, sizeof *spec);
	if (error != NULL)
		memset(error, 0, sizeof *error);
	if (hull_sexpr_open(&spec->doc, data, length, HULL_SEXPR_READABLE, &syntax) != HULL_SEXPR_OK) {
		if (error != NULL) {
			error->status = HULL_SPEC_ERR_SYNTAX;
			error->offset = syntax.offset;
			error->line   = syntax.line;
			error->column = syntax.column;
			error->reason = syntax.reason;
		}
		return HULL_SPEC_ERR_SYNTAX;
	}
	w.doc         = &spec->doc;
	w.error       = error;
	w.path[0]     = '\0';
	w.path_length = 0u;
	status = check_entries(&w, &first, hull_sexpr_first(&spec->doc, &first), NULL, 0u,
	                       &file, found, &present);
	if (status != HULL_SPEC_OK)
		return status;
	spec->has_machine  = !!(present & ((uint64_t)1 << FILE_MACHINE));
	spec->has_machines = !!(present & ((uint64_t)1 << FILE_MACHINES));
	spec->has_build    = !!(present & ((uint64_t)1 << FILE_BUILD));
	if (spec->has_machine)
		spec->machine = found[FILE_MACHINE];
	if (spec->has_machines)
		spec->machines = found[FILE_MACHINES];
	if (spec->has_build)
		spec->build = found[FILE_BUILD];
	spec->has_disk     = !!(present & ((uint64_t)1 << FILE_DISK));
	if (spec->has_disk)
		spec->disk = found[FILE_DISK];
	return HULL_SPEC_OK;
}

int hull_spec_find(const hull_spec *spec, const hull_sexpr_form *record,
                   const char *key, hull_sexpr_form *entry)
{
	hull_sexpr_form head;
	hull_sexpr_form item;
	int             more;

	if (!hull_sexpr_child(&spec->doc, record, &head))
		return 0;
	for (more = hull_sexpr_next(&spec->doc, &head, &item); more;
	     more = hull_sexpr_next(&spec->doc, &item, &item)) {
		hull_sexpr_form name;

		if (hull_sexpr_child(&spec->doc, &item, &name) &&
		    hull_sexpr_is(&spec->doc, &name, key)) {
			*entry = item;
			return 1;
		}
	}
	return 0;
}
