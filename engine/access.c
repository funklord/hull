/*
 * access.c -- reading a plan, for engines.
 */

#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/resource.h>
#include <arpa/inet.h>
#include <string.h>
#include <unistd.h>

#include "access.h"
#include "wake_aml.h"

#define SECRET_MAX 65536u  /* a secret's value, at most: the frontend's limit */

int hull_access_find(const hull_sexpr_doc *doc, const hull_sexpr_form *list, const char *key,
                     hull_sexpr_form *entry)
{
	hull_sexpr_form item;
	hull_sexpr_form name;
	int             more;

	if (!hull_sexpr_child(doc, list, &item))
		return 0;
	for (more = hull_sexpr_next(doc, &item, &item); more;
	     more = hull_sexpr_next(doc, &item, &item)) {
		if (item.kind == HULL_SEXPR_LIST && hull_sexpr_child(doc, &item, &name) &&
		    hull_sexpr_is(doc, &name, key)) {
			*entry = item;
			return 1;
		}
	}
	return 0;
}

char *hull_access_text(const hull_sexpr_doc *doc, const hull_sexpr_form *form)
{
	char *text;

	if (form->kind != HULL_SEXPR_ATOM ||
	    memchr(doc->data + form->content, '\0', form->content_length) != NULL)
		return NULL;
	text = malloc((size_t)form->content_length + 1u);
	if (text == NULL)
		return NULL;
	memcpy(text, doc->data + form->content, form->content_length);
	text[form->content_length] = '\0';
	return text;
}

char *hull_access_value(const hull_sexpr_doc *doc, const hull_sexpr_form *record,
                        const char *key)
{
	hull_sexpr_form entry;
	hull_sexpr_form head;
	hull_sexpr_form value;

	if (!hull_access_find(doc, record, key, &entry) || !hull_sexpr_child(doc, &entry, &head) ||
	    !hull_sexpr_next(doc, &head, &value))
		return NULL;
	return hull_access_text(doc, &value);
}

int hull_access_true(const hull_sexpr_doc *doc, const hull_sexpr_form *record, const char *key)
{
	char *value = hull_access_value(doc, record, key);
	int   yes   = value != NULL && strcmp(value, "true") == 0;

	free(value);
	return yes;
}

int hull_access_ssh(const hull_sexpr_doc *doc, const hull_sexpr_form *machine)
{
	char *value = hull_access_value(doc, machine, "ssh");
	int   which = value == NULL ? 0 : strcmp(value, "true") == 0 ? 1 :
	              strcmp(value, "dropbear") == 0 ? 2 : 0;

	free(value);
	return which;
}

int hull_access_terminal(const hull_sexpr_doc *doc, const hull_sexpr_form *exec, int *cols,
                         int *rows)
{
	hull_sexpr_form tty;
	char           *across;
	char           *down;
	int             yes;

	if (!hull_access_find(doc, exec, "tty", &tty))
		return 0;
	across = hull_access_value(doc, &tty, "cols");
	down   = hull_access_value(doc, &tty, "rows");
	yes    = across != NULL && down != NULL;
	if (yes) {
		*cols = atoi(across);
		*rows = atoi(down);
	}
	free(across);
	free(down);
	return yes;
}

char *hull_access_path(const hull_sexpr_doc *doc, const char *path)
{
	hull_sexpr_form top;
	char           *base;
	char           *joined;

	if (path[0] == '/' || !hull_sexpr_first(doc, &top) ||
	    (base = hull_access_value(doc, &top, "base")) == NULL)
		return strdup(path);
	joined = malloc(strlen(base) + strlen(path) + 2u);
	if (joined != NULL) {
		strcpy(joined, base);
		strcat(joined, "/");
		strcat(joined, path);
	}
	free(base);
	return joined;
}

int hull_access_exposed(const hull_sexpr_doc *doc, const hull_sexpr_form *machine,
                        void (*each)(void *context, const char *pair), void *context)
{
	hull_sexpr_form top;
	hull_sexpr_form secrets;
	hull_sexpr_form item;
	hull_sexpr_form name_form;
	char           *dir;
	int             more;
	int             result = 0;

	if (!hull_access_find(doc, machine, "secrets", &secrets))
		return 0;
	hull_sexpr_first(doc, &top);
	dir = hull_access_value(doc, &top, "secrets");
	if (dir == NULL)
		return -1;
	hull_sexpr_child(doc, &secrets, &item);
	for (more = hull_sexpr_next(doc, &item, &item); more && result == 0;
	     more = hull_sexpr_next(doc, &item, &item)) {
		char   *expose = hull_access_value(doc, &item, "expose");
		char   *name;
		char   *path;
		char   *pair;
		size_t  prefix;
		size_t  cap;
		size_t  n;
		ssize_t got = 0;
		int     fd;

		if (expose == NULL || strcmp(expose, "env") != 0) {
			free(expose);
			continue;
		}
		free(expose);
		name = hull_sexpr_child(doc, &item, &name_form) ? hull_access_text(doc, &name_form) : NULL;
		if (name == NULL) {
			result = -1;
			break;
		}
		/* NAME=, then the value, at most the 64 KiB the frontend sends:
		 * a byte more is room to see that it was more. */
		prefix = strlen(name) + 1u;
		cap    = prefix + SECRET_MAX + 1u;
		path   = malloc(strlen(dir) + strlen(name) + 2u);
		pair   = malloc(cap + 1u);
		fd     = -1;
		if (path != NULL && pair != NULL) {
			strcpy(path, dir);
			strcat(path, "/");
			strcat(path, name);
			strcpy(pair, name);
			strcat(pair, "=");
			fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
		}
		n = prefix;
		while (fd >= 0 && n < cap && (got = read(fd, pair + n, cap - n)) > 0)
			n += (size_t)got;
		if (fd < 0 || got < 0 || n == cap || memchr(pair, '\0', n) != NULL) {
			result = -1;
		} else {
			pair[n] = '\0';
			each(context, pair);
		}
		if (fd >= 0)
			close(fd);
		free(path);
		free(pair);
		free(name);
	}
	free(dir);
	return result;
}

int hull_access_machine(hull_sexpr_doc *doc, const uint8_t *plan, size_t length,
                        hull_sexpr_form *machine)
{
	hull_sexpr_form top;

	return hull_sexpr_open(doc, plan, length, HULL_SEXPR_CANONICAL, NULL) == HULL_SEXPR_OK &&
	       hull_sexpr_first(doc, &top) && hull_access_find(doc, &top, "machine", machine);
}

int hull_access_execute(char *const argv[], char *const envp[])
{
	static const char fallback[] = "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin";
	const char       *search = fallback + 5;
	const char       *file = argv[0];
	size_t            file_length = strlen(file);
	int               denied = 0;
	int               last = ENOENT;
	char             *with_path[1024];
	size_t            count = 0u;
	int               has_path = 0;

	if (file[0] == '\0') {
		errno = ENOENT;
		return -1;
	}
	for (char *const *e = envp; e != NULL && *e != NULL; e++, count++)
		if (strncmp(*e, "PATH=", 5u) == 0) {
			search = *e + 5;
			has_path = 1;
		}
	/* Where neither the spec nor the image names a PATH, the one searched
	 * is the workload's as well: a shell's own default is not exported,
	 * so its children had none, and gcc, which finds cc1 from where it
	 * was found, could not, nor `command -v` an sbin program. On the
	 * stack, since this runs in a child of a process with threads. */
	if (!has_path && count + 2u <= sizeof with_path / sizeof with_path[0]) {
		for (size_t i = 0u; i < count; i++)
			with_path[i] = envp[i];
		with_path[count]      = (char *)fallback;
		with_path[count + 1u] = NULL;
		envp = with_path;
	}
	if (strchr(file, '/') != NULL)
		return execve(file, argv, envp);
	for (const char *at = search;; ) {
		const char *end = strchr(at, ':');
		size_t      n = end != NULL ? (size_t)(end - at) : strlen(at);
		char        path[PATH_MAX];

		/* An empty part is the working directory, as POSIX has it. */
		if (n + 1u + file_length < sizeof path) {
			memcpy(path, n > 0u ? at : ".", n > 0u ? n : 1u);
			path[n > 0u ? n : 1u] = '/';
			memcpy(path + (n > 0u ? n : 1u) + 1u, file, file_length + 1u);
			execve(path, argv, envp);
			if (errno == EACCES)
				denied = 1;
			else if (errno != ENOENT && errno != ENOTDIR && errno != ELOOP &&
			         errno != ENAMETOOLONG)
				last = errno;
		}
		if (end == NULL)
			break;
		at = end + 1;
	}
	errno = denied ? EACCES : last;
	return -1;
}

const char *hull_access_stack(const hull_sexpr_doc *doc, const hull_sexpr_form *volume,
                              int readonly, hull_stack *stack)
{
	hull_sexpr_form entry;
	hull_sexpr_form item;
	char           *upper;

	memset(stack, 0, sizeof *stack);
	if (!hull_access_find(doc, volume, "layers", &entry))
		return NULL;
	hull_sexpr_child(doc, &entry, &item);
	for (int more = hull_sexpr_next(doc, &item, &item); more;
	     more = hull_sexpr_next(doc, &item, &item)) {
		char *text = hull_access_text(doc, &item);

		if (stack->count == HULL_STACK_MAX) {
			free(text);
			return "a volume has too many layers";
		}
		if (text == NULL || strncmp(text, "dir:", 4u) != 0) {
			free(text);
			return "a volume's layer is a dir: source";
		}
		stack->layer[stack->count] = hull_access_path(doc, text + 4);
		free(text);
		if (stack->layer[stack->count++] == NULL)
			return "a volume's layer's path cannot be read";
	}
	stack->readonly = readonly;
	if ((upper = hull_access_value(doc, volume, "upper")) != NULL) {
		stack->upper = hull_access_path(doc, upper);
		free(upper);
		if (stack->upper == NULL || (stack->upper_work = hull_stack_work_of(stack->upper)) == NULL)
			return "a volume's upper's path cannot be read";
	}
	return NULL;
}

int hull_access_root(const hull_sexpr_doc *doc, const char *field, char *hash, size_t cap)
{
	hull_sexpr_form top;
	hull_sexpr_form root;
	hull_sexpr_form fields;
	hull_sexpr_form item;

	if (!hull_sexpr_first(doc, &top) || !hull_access_find(doc, &top, "root", &root) ||
	    !hull_access_find(doc, &root, "fields", &fields))
		return 0;
	hull_sexpr_child(doc, &fields, &item);
	for (int more = hull_sexpr_next(doc, &item, &item); more;
	     more = hull_sexpr_next(doc, &item, &item))
		if (hull_sexpr_is(doc, &item, field)) {
			if (hash != NULL) {
				char *given = hull_access_value(doc, &root, "hash");

				snprintf(hash, cap, "%s", given != NULL ? given : "");
				free(given);
			}
			return 1;
		}
	return 0;
}

int hull_access_wake_table(const char *path)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	int good;

	if (fd < 0)
		return -1;
	good = write(fd, hull_wake_aml, sizeof hull_wake_aml) == (ssize_t)sizeof hull_wake_aml;
	return close(fd) == 0 && good ? 0 : -1;
}

long hull_access_rtc_alarm(int (*cmos)(void *context, unsigned reg), void *context)
{
	int b = cmos(context, 0x0bu);
	int now[3];
	int at[3];

	if (b < 0 || (b & 0x20) == 0)
		return 0;
	for (unsigned k = 0u; k < 3u; k++) {
		now[k] = cmos(context, 2u * k);       /* seconds, minutes, hours */
		at[k] = cmos(context, 2u * k + 1u);   /* their alarms */
		if (now[k] < 0 || at[k] < 0)
			return 0;
	}
	for (unsigned k = 0u; k < 3u; k++) {
		int twelve = k == 2u && (b & 0x02) == 0;
		int pm_now = twelve && (now[k] & 0x80) != 0;
		int pm_at = twelve && at[k] < 0xc0 && (at[k] & 0x80) != 0;

		if (twelve) {
			now[k] &= 0x7f;
			if (at[k] < 0xc0)
				at[k] &= 0x7f;
		}
		if ((b & 0x04) == 0) {   /* BCD */
			now[k] = (now[k] >> 4) * 10 + (now[k] & 0x0f);
			if (at[k] < 0xc0)
				at[k] = (at[k] >> 4) * 10 + (at[k] & 0x0f);
		}
		if (twelve) {            /* 12 is 0 */
			now[k] = now[k] % 12 + (pm_now ? 12 : 0);
			if (at[k] < 0xc0)
				at[k] = at[k] % 12 + (pm_at ? 12 : 0);
		}
	}
	{
		int day = now[2] * 3600 + now[1] * 60 + now[0];

		for (int ahead = 1; ahead <= 86400; ahead++) {
			int t = (day + ahead) % 86400;

			if ((at[2] >= 0xc0 || at[2] == t / 3600) && (at[1] >= 0xc0 || at[1] == t / 60 % 60) &&
			    (at[0] >= 0xc0 || at[0] == t % 60))
				return ahead;
		}
	}
	return 0;
}

void hull_access_segment_mac(const char *address, const char *segment, unsigned index,
                             unsigned char mac[6])
{
	unsigned hash = 2166136261u;

	for (const char *p = address; *p != '\0'; p++)
		hash = (hash ^ (unsigned char)*p) * 16777619u;
	hash = (hash ^ '/') * 16777619u;
	for (const char *p = segment; *p != '\0'; p++)
		hash = (hash ^ (unsigned char)*p) * 16777619u;
	hash = (hash ^ (unsigned char)index) * 16777619u;
	mac[0] = 0x52u;
	mac[1] = 0x54u;
	mac[2] = 0x00u;
	mac[3] = (unsigned char)(hash >> 16);
	mac[4] = (unsigned char)(hash >> 8);
	mac[5] = (unsigned char)hash;
}

char *hull_access_segment_name(const hull_sexpr_doc *doc, const hull_sexpr_form *item)
{
	hull_sexpr_form name;

	if (item->kind != HULL_SEXPR_LIST)
		return hull_access_text(doc, item);
	return hull_sexpr_child(doc, item, &name) ? hull_access_text(doc, &name) : NULL;
}

int hull_access_named(const hull_sexpr_doc *doc, const hull_sexpr_form *names,
                      const char *segment, char address[16], unsigned *prefix)
{
	hull_sexpr_form record;
	char           *text;
	char           *bits;
	int             found;

	if (!hull_access_find(doc, names, segment, &record))
		return 0;
	text  = hull_access_value(doc, &record, "address");
	bits  = hull_access_value(doc, &record, "prefix");
	found = text != NULL && bits != NULL && strlen(text) < 16u;
	if (found) {
		strcpy(address, text);
		*prefix = (unsigned)strtoul(bits, NULL, 10);
	}
	free(text);
	free(bits);
	return found;
}

int hull_access_named6(const hull_sexpr_doc *doc, const hull_sexpr_form *names,
                       const char *segment, char address[46], unsigned *prefix)
{
	hull_sexpr_form record;
	char           *text;
	char           *bits;
	int             found;

	if (!hull_access_find(doc, names, segment, &record))
		return 0;
	text  = hull_access_value(doc, &record, "address6");
	bits  = hull_access_value(doc, &record, "prefix6");
	found = text != NULL && bits != NULL && strlen(text) < 46u;
	if (found) {
		strcpy(address, text);
		*prefix = (unsigned)strtoul(bits, NULL, 10);
	}
	free(text);
	free(bits);
	return found;
}

int hull_access_gateway(const hull_sexpr_doc *doc, const hull_sexpr_form *names,
                        const char *segment)
{
	hull_sexpr_form record;
	char           *flag;
	int             given;

	if (!hull_access_find(doc, names, segment, &record))
		return 0;
	flag  = hull_access_value(doc, &record, "gateway");
	given = flag != NULL && strcmp(flag, "true") == 0;
	free(flag);
	return given;
}

char *hull_access_hosts(const hull_sexpr_doc *doc, const hull_sexpr_form *names)
{
	static const char        opening[] = "127.0.0.1\tlocalhost\n::1\tlocalhost ip6-localhost ip6-loopback\n";
	static const char *const keys[] = { "hosts", "hosts6" };
	hull_sexpr_form          segment;
	size_t                   cap = sizeof opening;
	size_t                   at;
	char                    *text;

	/* Its size first: a line is at most the address, two ids and ".hull". */
	if (!hull_sexpr_child(doc, names, &segment))
		return NULL;
	for (hull_sexpr_form s = segment; hull_sexpr_next(doc, &s, &s);)
		for (unsigned family = 0u; family < 2u; family++) {
			hull_sexpr_form hosts;
			hull_sexpr_form host;

			if (hull_access_find(doc, &s, keys[family], &hosts) &&
			    hull_sexpr_child(doc, &hosts, &host))
				while (hull_sexpr_next(doc, &host, &host))
					cap += 2u * (size_t)host.extent + 16u;
		}
	if ((text = malloc(cap)) == NULL)
		return NULL;
	memcpy(text, opening, sizeof opening);
	at = sizeof opening - 1u;
	/* Each segment's IPv4 names, then its IPv6 ones where it has them. */
	while (hull_sexpr_next(doc, &segment, &segment))
		for (unsigned family = 0u; family < 2u; family++) {
			hull_sexpr_form hosts;
			hull_sexpr_form host;

			if (!hull_access_find(doc, &segment, keys[family], &hosts) ||
			    !hull_sexpr_child(doc, &hosts, &host))
				continue;
			while (hull_sexpr_next(doc, &host, &host)) {
				hull_sexpr_form id_form;
				hull_sexpr_form address_form;
				char           *id = NULL;
				char           *address = NULL;
				int             n = -1;

				if (hull_sexpr_child(doc, &host, &id_form) &&
				    hull_sexpr_next(doc, &id_form, &address_form)) {
					id      = hull_access_text(doc, &id_form);
					address = hull_access_text(doc, &address_form);
				}
				if (id != NULL && address != NULL)
					n = snprintf(text + at, cap - at, "%s\t%s %s.hull\n", address, id, id);
				free(id);
				free(address);
				if (n < 0 || (size_t)n >= cap - at) {
					free(text);
					return NULL;
				}
				at += (size_t)n;
			}
		}
	return text;
}

char *hull_access_resolver(const hull_sexpr_doc *doc, const hull_sexpr_form *names)
{
	hull_sexpr_form segment;
	char           *text = malloc(3u * 64u + 40u);
	size_t          at = 0u;
	unsigned        servers = 0u;

	if (text == NULL || !hull_sexpr_child(doc, names, &segment)) {
		free(text);
		return NULL;
	}
	/* Three, as many as a resolver reads (resolv.conf(5)). */
	while (servers < 3u && hull_sexpr_next(doc, &segment, &segment)) {
		char        *address = hull_access_value(doc, &segment, "address");
		char        *bits = hull_access_value(doc, &segment, "prefix");
		unsigned     a, b, c, d;
		unsigned     prefix = bits != NULL ? (unsigned)strtoul(bits, NULL, 10) : 0u;
		unsigned     self;

		if (address != NULL && prefix >= 1u && prefix <= 30u &&
		    sscanf(address, "%u.%u.%u.%u", &a, &b, &c, &d) == 4) {
			self = ((a << 24 | b << 16 | c << 8 | d) & 0xffffffffu << (32u - prefix)) + 1u;
			at += (size_t)snprintf(text + at, 64u, "nameserver %u.%u.%u.%u\n", self >> 24,
			                       self >> 16 & 0xffu, self >> 8 & 0xffu, self & 0xffu);
			servers++;
		} else if (address == NULL) {
			/* A segment of IPv6 alone: hull at its network's ::1. */
			char           *address6 = hull_access_value(doc, &segment, "address6");
			char           *bits6 = hull_access_value(doc, &segment, "prefix6");
			unsigned        prefix6 = bits6 != NULL ? (unsigned)strtoul(bits6, NULL, 10) : 0u;
			struct in6_addr parsed;

			if (address6 != NULL && prefix6 >= 48u && prefix6 <= 120u &&
			    inet_pton(AF_INET6, address6, &parsed) == 1) {
				char shown[INET6_ADDRSTRLEN];

				for (unsigned bit = prefix6; bit < 128u; bit++)
					parsed.s6_addr[bit / 8u] &= (uint8_t)~(0x80u >> (bit % 8u));
				parsed.s6_addr[15] |= 1u;
				inet_ntop(AF_INET6, &parsed, shown, sizeof shown);
				at += (size_t)snprintf(text + at, 64u, "nameserver %s\n", shown);
				servers++;
			}
			free(address6);
			free(bits6);
		}
		free(address);
		free(bits);
	}
	if (servers == 0u) {
		free(text);
		return NULL;
	}
	/* edns0, so glibc asks with room for 1200 bytes, not 512, and an
	 * answer the host's resolver would cut for UDP comes whole, .1
	 * sending one past a frame in fragments, or over TCP where it is
	 * asked so. */
	memcpy(text + at, "search hull\noptions edns0\n", sizeof "search hull\noptions edns0\n");
	return text;
}

/* A string copied into `out`, `cap` long: 0 where it is not given, -1
 * where it is too long. */
static int copy_value(const hull_sexpr_doc *doc, const hull_sexpr_form *record, const char *key,
                      char *out, size_t cap)
{
	char *text = hull_access_value(doc, record, key);
	int   result = 0;

	out[0] = '\0';
	if (text != NULL) {
		result = strlen(text) < cap ? 1 : -1;
		if (result > 0)
			memcpy(out, text, strlen(text) + 1u);
	}
	free(text);
	return result;
}

const char *hull_access_devices(const hull_sexpr_doc *doc, const hull_sexpr_form *machine,
                                hull_device out[HULL_MAX_DEVICES], unsigned *count)
{
	static const struct {
		const char      *key;
		hull_device_kind kind;
	} kinds[] = {
		{ "usb", HULL_DEVICE_USB }, { "serial", HULL_DEVICE_SERIAL },
		{ "parallel", HULL_DEVICE_PARALLEL }, { "node", HULL_DEVICE_NODE },
		{ "pci", HULL_DEVICE_PCI }, { "gpio", HULL_DEVICE_GPIO },
		{ "i2c", HULL_DEVICE_I2C },
	};
	hull_sexpr_form devices;
	hull_sexpr_form root;
	int             rooted = 0;

	*count = 0u;
	if (!hull_access_find(doc, machine, "devices", &devices))
		return NULL;
	/* Those of (devices (root ...)), after the rest, of the kinds a path
	 * names, flagged root mode's (section 7). */
again:
	for (size_t k = 0u; k < sizeof kinds / sizeof kinds[0]; k++) {
		hull_sexpr_form entry;
		hull_sexpr_form item;
		int             more;

		if (!hull_access_find(doc, &devices, kinds[k].key, &entry))
			continue;
		hull_sexpr_child(doc, &entry, &item);
		for (more = hull_sexpr_next(doc, &item, &item); more;
		     more = hull_sexpr_next(doc, &item, &item)) {
			hull_device *d = &out[*count];

			if (*count == HULL_MAX_DEVICES)
				return "a machine is given at most 16 devices";
			memset(d, 0, sizeof *d);
			d->kind = kinds[k].kind;
			d->root = rooted;
			if (d->kind == HULL_DEVICE_USB) {
				if (copy_value(doc, &item, "vendor", d->vendor, sizeof d->vendor) < 0 ||
				    copy_value(doc, &item, "product", d->product, sizeof d->product) < 0 ||
				    copy_value(doc, &item, "serial", d->serial, sizeof d->serial) < 0 ||
				    copy_value(doc, &item, "port", d->port, sizeof d->port) < 0 ||
				    copy_value(doc, &item, "host", d->remote, sizeof d->remote) < 0)
					return "a USB device's serial, port or host is too long";
			} else if (d->kind == HULL_DEVICE_I2C) {
				hull_sexpr_form clients;
				hull_sexpr_form client;
				size_t          at = 0u;

				/* Its node, and its clients as the daemon takes them,
				 * decimal and colon-joined. */
				if (copy_value(doc, &item, "path", d->path, sizeof d->path) < 0)
					return "an I2C bus's path is too long";
				if (hull_access_find(doc, &item, "clients", &clients)) {
					hull_sexpr_child(doc, &clients, &client);
					while (hull_sexpr_next(doc, &client, &client)) {
						char *text = hull_access_text(doc, &client);
						unsigned long value = text != NULL ? strtoul(text, NULL, 16) : 0ul;

						free(text);
						at += (size_t)snprintf(d->serial + at, sizeof d->serial - at, "%s%lu",
						                       at != 0u ? ":" : "", value);
						if (at >= sizeof d->serial)
							return "an I2C bus has too many clients";
					}
				}
			} else {
				char *text = hull_access_text(doc, &item);

				if (text == NULL || strlen(text) >= sizeof d->path) {
					free(text);
					return "a device's path is too long";
				}
				memcpy(d->path, text, strlen(text) + 1u);
				free(text);
			}
			(*count)++;
		}
	}
	if (!rooted && hull_access_find(doc, &devices, "root", &root)) {
		rooted  = 1;
		devices = root;
		goto again;
	}
	return NULL;
}

/* Whether `length` bytes at `offset` of `fd` are `magic`. */
static int magic_at(int fd, off_t offset, const void *magic, size_t length)
{
	uint8_t got[16];

	return pread(fd, got, length, offset) == (ssize_t)length && memcmp(got, magic, length) == 0;
}

const char *hull_access_filesystem(const char *path, const char **type)
{
	static const struct {
		off_t       offset;
		const char *magic;
		size_t      length;
		const char *module;
		const char *type;
	} known[] = {
		{ 1080,    "\x53\xef",          2u, "ext4",     "ext4" },
		{ 0,       "XFSB",              4u, "xfs",      "xfs" },
		{ 0x10040, "_BHRfS_M",          8u, "btrfs",    "btrfs" },
		{ 0,       "hsqs",              4u, "squashfs", "squashfs" },
		{ 1024,    "\xe2\xe1\xf5\xe0",  4u, "erofs",    "erofs" },
		{ 0x8001,  "CD001",             5u, "isofs",    "iso9660" },
		/* A FAT boot sector names its type at 54 (FAT12 and 16) or
		 * 82 (FAT32); a partition table names neither. */
		{ 54,      "FAT",               3u, "vfat",     "vfat" },
		{ 82,      "FAT",               3u, "vfat",     "vfat" },
	};
	const char *module = NULL;
	int         fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		return NULL;
	for (size_t i = 0u; i < sizeof known / sizeof known[0] && module == NULL; i++) {
		if (magic_at(fd, known[i].offset, known[i].magic, known[i].length)) {
			module = known[i].module;
			if (type != NULL)
				*type = known[i].type;
		}
	}
	close(fd);
	return module;
}

int hull_access_signal(const char *name)
{
	static const struct {
		const char *name;
		int         number;
	} signals[] = {
		{ "HUP", SIGHUP }, { "INT", SIGINT }, { "QUIT", SIGQUIT }, { "ILL", SIGILL },
		{ "TRAP", SIGTRAP }, { "ABRT", SIGABRT }, { "BUS", SIGBUS }, { "FPE", SIGFPE },
		{ "KILL", SIGKILL }, { "USR1", SIGUSR1 }, { "SEGV", SIGSEGV }, { "USR2", SIGUSR2 },
		{ "PIPE", SIGPIPE }, { "ALRM", SIGALRM }, { "TERM", SIGTERM }, { "CHLD", SIGCHLD },
		{ "CONT", SIGCONT }, { "STOP", SIGSTOP }, { "TSTP", SIGTSTP }, { "TTIN", SIGTTIN },
		{ "TTOU", SIGTTOU }, { "URG", SIGURG }, { "XCPU", SIGXCPU }, { "XFSZ", SIGXFSZ },
		{ "VTALRM", SIGVTALRM }, { "PROF", SIGPROF }, { "WINCH", SIGWINCH }, { "IO", SIGIO },
		{ "PWR", SIGPWR }, { "SYS", SIGSYS },
	};
	char *end;
	long  number;

	if (name[0] >= '0' && name[0] <= '9') {
		number = strtol(name, &end, 10);
		return *end == '\0' && number > 0 && number <= SIGRTMAX ? (int)number : 0;
	}
	if (strncmp(name, "SIG", 3u) == 0)
		name += 3;
	if (strncmp(name, "RTMIN", 5u) == 0) {
		number = name[5] == '\0' ? 0 : name[5] == '+' ? strtol(name + 6, &end, 10) : -1;
		return number >= 0 && (name[5] == '\0' || *end == '\0') &&
		       SIGRTMIN + number <= SIGRTMAX ? SIGRTMIN + (int)number : 0;
	}
	for (size_t i = 0u; i < sizeof signals / sizeof signals[0]; i++)
		if (strcmp(signals[i].name, name) == 0)
			return signals[i].number;
	return 0;
}

int hull_access_strings(const hull_sexpr_doc *doc, const hull_sexpr_form *record, const char *key,
                        char **out, unsigned cap)
{
	hull_sexpr_form entry;
	hull_sexpr_form item;
	unsigned        n = 0u;

	if (!hull_access_find(doc, record, key, &entry) || !hull_sexpr_child(doc, &entry, &item))
		return 0;
	while (hull_sexpr_next(doc, &item, &item)) {
		/* Refused, too many or one not text: what was taken already is
		 * freed here, no caller holding a count to free it by (the
		 * analyzer's find, 2026-11-29: the core kept them for each such
		 * spec). */
		if (n == cap || (out[n] = hull_access_text(doc, &item)) == NULL) {
			while (n > 0u) {
				n--;
				free(out[n]);
				out[n] = NULL;
			}
			return -1;
		}
		n++;
	}
	return (int)n;
}

int hull_access_limit(const char *text, int *resource, unsigned long long *soft,
                      unsigned long long *hard)
{
	static const struct {
		const char *name;
		int         resource;
	} limits[] = {
		{ "core", RLIMIT_CORE }, { "cpu", RLIMIT_CPU }, { "data", RLIMIT_DATA },
		{ "fsize", RLIMIT_FSIZE }, { "locks", RLIMIT_LOCKS }, { "memlock", RLIMIT_MEMLOCK },
		{ "msgqueue", RLIMIT_MSGQUEUE }, { "nice", RLIMIT_NICE }, { "nofile", RLIMIT_NOFILE },
		{ "nproc", RLIMIT_NPROC }, { "rss", RLIMIT_RSS }, { "rtprio", RLIMIT_RTPRIO },
		{ "rttime", RLIMIT_RTTIME }, { "sigpending", RLIMIT_SIGPENDING },
		{ "stack", RLIMIT_STACK }, { "as", RLIMIT_AS },
	};
	const char *equals = strchr(text, '=');
	char       *end;

	if (equals == NULL)
		return -1;
	*soft = strtoull(equals + 1, &end, 10);
	*hard = *soft;
	if (end == equals + 1)
		return -1;
	if (*end == ':') {
		const char *rest = end + 1;

		*hard = strtoull(rest, &end, 10);
		if (end == rest)
			return -1;
	}
	if (*end != '\0' || *soft > *hard)
		return -1;
	for (size_t i = 0u; i < sizeof limits / sizeof limits[0]; i++)
		if (strlen(limits[i].name) == (size_t)(equals - text) &&
		    strncmp(limits[i].name, text, (size_t)(equals - text)) == 0) {
			*resource = limits[i].resource;
			return 0;
		}
	return -1;
}

int hull_access_sysctl(const char *text, char *path, size_t cap, const char **value)
{
	const char *equals = strchr(text, '=');
	size_t      at = (size_t)snprintf(path, cap, "/proc/sys/");

	if (equals == NULL || equals == text || equals[1] == '\0' ||
	    at + (size_t)(equals - text) + 1u > cap)
		return -1;
	for (const char *c = text; c < equals; c++) {
		if (*c == '/' || (*c == '.' && (c == text || c[-1] == '.')))
			return -1;
		path[at++] = *c == '.' ? '/' : *c;
	}
	path[at] = '\0';
	*value = equals + 1;
	return 0;
}

int hull_access_left(const char *dir, char *out, size_t cap)
{
	DIR           *list;
	struct dirent *entry;
	struct stat    st;
	size_t         at;

	if (dir[0] == '\0' || lstat(dir, &st) != 0)
		return 0;
	at = (size_t)snprintf(out, cap, "%s", dir);
	list = opendir(dir);
	for (unsigned n = 0u; n < 4u && list != NULL && at < cap && (entry = readdir(list)) != NULL;)
		if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0)
			at += (size_t)snprintf(out + at, cap - at, "%s%s", n++ == 0u ? ", with " : ", ", entry->d_name);
	if (list != NULL)
		closedir(list);
	return 1;
}

void hull_access_tmpfs(char *text, char *options, size_t cap)
{
	char *size = strstr(text, ":size=");

	if (size != NULL)
		*size = '\0';
	snprintf(options, cap, "mode=1777%s%s", size != NULL ? ",size=" : "", size != NULL ? size + 6 : "");
}

/* A command as a shell in the machine would find it, by the PATH hull
 * gives one that has none of its own. */
static int host_command(const char *name)
{
	static const char *const places[] = { "/usr/local/sbin", "/usr/local/bin", "/usr/sbin", "/usr/bin",
	                                      "/sbin", "/bin" };
	char path[4200];
	struct stat st;

	if (name[0] == '/')
		return access(name, F_OK) == 0;
	for (size_t i = 0u; i < sizeof places / sizeof *places; i++) {
		snprintf(path, sizeof path, "%s/%s", places[i], name);
		if (stat(path, &st) == 0 && S_ISREG(st.st_mode) && access(path, X_OK) == 0)
			return 1;
	}
	return 0;
}

/* Marks in `have` each of the packages dpkg has installed, read from its
 * own list: no process to wait for. 0, or -1 without such a list. */
static int host_packages(char *const *names, unsigned count, uint8_t *have)
{
	FILE   *f = fopen("/var/lib/dpkg/status", "re");
	char   *line = NULL;
	size_t  cap = 0u;
	ssize_t got;
	int     at = -1;

	if (f == NULL)
		return -1;
	while ((got = getline(&line, &cap, f)) > 0) {
		if (line[got - 1] == '\n')
			line[got - 1] = '\0';
		if (strncmp(line, "Package: ", 9u) == 0) {
			at = -1;
			for (unsigned i = 0u; i < count; i++)
				if (strcmp(names[i], line + 9) == 0)
					at = (int)i;
		} else if (at >= 0 && strncmp(line, "Status: ", 8u) == 0) {
			const char *last = strrchr(line, ' ');

			if (strcmp(last, " installed") == 0)
				have[at] = 1u;
		}
	}
	free(line);
	fclose(f);
	return 0;
}

int hull_access_needs(const hull_sexpr_doc *doc, const hull_sexpr_form *machine, char *why, size_t cap)
{
	static const char *const kinds[] = { "commands", "packages" };
	hull_sexpr_form needs;
	struct utsname  host;
	char            lacking[2][400] = { "", "" };
	char           *source;

	if (!hull_access_find(doc, machine, "needs", &needs))
		return 0;
	source = hull_access_value(doc, machine, "source");
	{
		struct stat here;
		struct stat top;
		int         own = source != NULL && strncmp(source, "dir:", 4u) == 0 &&
		                  stat(source + 4, &here) == 0 && stat("/", &top) == 0 &&
		                  here.st_dev == top.st_dev && here.st_ino == top.st_ino;

		free(source);
		if (!own) {
			snprintf(why, cap, "(needs ...) is of the host's tools, which a machine has only on the "
			         "host's own /, (source \"dir:/\")");
			return -1;
		}
	}
	for (unsigned k = 0u; k < 2u; k++) {
		char            *names[64];
		uint8_t          have[64] = { 0 };
		unsigned         count = 0u;
		hull_sexpr_form  list;
		hull_sexpr_form  item;

		if (!hull_access_find(doc, &needs, kinds[k], &list))
			continue;
		hull_sexpr_child(doc, &list, &item);
		while (hull_sexpr_next(doc, &item, &item)) {
			if (count == 64u) {
				while (count > 0u)
					free(names[--count]);
				snprintf(why, cap, "(needs (%s ...)) names 64 at most", kinds[k]);
				return -1;
			}
			if ((names[count] = hull_access_text(doc, &item)) != NULL)
				count++;
		}
		if (k == 1u)
			(void)host_packages(names, count, have);
		for (unsigned i = 0u; i < count; i++) {
			size_t length = strlen(lacking[k]);

			if (k == 0u)
				have[i] = (uint8_t)host_command(names[i]);
			if (!have[i])
				snprintf(lacking[k] + length, sizeof lacking[k] - length, " %s", names[i]);
			free(names[i]);
		}
	}
	if (lacking[0][0] == '\0' && lacking[1][0] == '\0')
		return 0;
	if (uname(&host) != 0)
		snprintf(host.nodename, sizeof host.nodename, "this host");
	snprintf(why, cap, "%s lacks what the run needs:%s%s%s%s%s", host.nodename,
	         lacking[0][0] != '\0' ? " commands" : "", lacking[0],
	         lacking[0][0] != '\0' && lacking[1][0] != '\0' ? ";" : "",
	         lacking[1][0] != '\0' ? " packages" : "", lacking[1]);
	return 1;
}

unsigned hull_access_scratch(const hull_sexpr_doc *doc, const hull_sexpr_form *machine,
                             char *paths[HULL_MAX_SCRATCH], char *size, size_t cap)
{
	hull_sexpr_form entry;
	hull_sexpr_form list;
	hull_sexpr_form item;
	unsigned        count = 0u;
	char           *text;

	if (!hull_access_find(doc, machine, "scratch", &entry) ||
	    (text = hull_access_value(doc, &entry, "size")) == NULL)
		return 0u;
	snprintf(size, cap, "%s", text);
	free(text);
	if (!hull_access_find(doc, &entry, "paths", &list))
		return 0u;
	hull_sexpr_child(doc, &list, &item);
	while (count < HULL_MAX_SCRATCH && hull_sexpr_next(doc, &item, &item))
		if ((paths[count] = hull_access_text(doc, &item)) != NULL)
			count++;
	return count;
}

const char *hull_access_scratch_mount(const char *prefix, char *const *paths, unsigned count,
                                      const char *size)
{
	char first[4400];
	char at[4500];
	char options[48];
	int  trees[HULL_MAX_SCRATCH];

	/* Made at the first, its directories taken from there by themselves,
	 * and each put where it goes once the whole is no longer anywhere. */
	snprintf(first, sizeof first, "%s%s", prefix, paths[0]);
	snprintf(options, sizeof options, "mode=0755,size=%s", size);
	if (mount("tmpfs", first, "tmpfs", MS_NOSUID | MS_NODEV, options) != 0)
		return paths[0];
	for (unsigned i = 0u; i < count; i++) {
		snprintf(at, sizeof at, "%s/%u", first, i);
		if (mkdir(at, 0700) != 0 || chmod(at, 01777) != 0 ||
		    (trees[i] = open_tree(AT_FDCWD, at, OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC)) < 0)
			return paths[i];
	}
	if (umount2(first, MNT_DETACH) != 0)
		return paths[0];
	for (unsigned i = 0u; i < count; i++) {
		snprintf(at, sizeof at, "%s%s", prefix, paths[i]);
		if (move_mount(trees[i], "", AT_FDCWD, at, MOVE_MOUNT_F_EMPTY_PATH) != 0)
			return paths[i];
		close(trees[i]);
	}
	return NULL;
}

int hull_access_within(const char *path, const char *under)
{
	size_t length = strlen(under);

	while (length > 1u && under[length - 1u] == '/')
		length--;
	return strncmp(path, under, length) == 0 &&
	       (path[length] == '/' || path[length] == '\0' || length == 1u);
}

/* Whether an /etc/hosts gives `name` an address. */
static int hosts_name(const char *hosts, const char *name)
{
	size_t length = strlen(name);

	while (*hosts != '\0') {
		const char *end = hosts + strcspn(hosts, "\n");
		const char *at = hosts + strspn(hosts, " \t");

		at += strcspn(at, " \t\n#");   /* past the address */
		while (at < end && *at != '#') {
			size_t word;

			at += strspn(at, " \t");
			word = strcspn(at, " \t\n#");
			if (word == length && memcmp(at, name, length) == 0)
				return 1;
			if (word == 0u)
				break;
			at += word;
		}
		hosts = *end == '\n' ? end + 1 : end;
	}
	return 0;
}

char *hull_access_own_hosts(const char *base, const char *name, const char *address)
{
	int    local = hosts_name(base, "localhost");
	int    own = hosts_name(base, name);
	size_t cap = strlen(base) + strlen(name) + strlen(address) + 32u;
	char  *text;

	if ((local && own) || (text = malloc(cap)) == NULL)
		return NULL;
	snprintf(text, cap, "%s%s%s", base, base[0] != '\0' && base[strlen(base) - 1u] != '\n' ? "\n" : "",
	         local ? "" : "127.0.0.1\tlocalhost\n");
	if (!own)
		snprintf(text + strlen(text), cap - strlen(text), "%s\t%s\n", address, name);
	return text;
}

char *hull_access_extra_hosts(const hull_sexpr_doc *doc, const hull_sexpr_form *machine,
                              const char *base, int *wrong)
{
	char *entries[64];
	int   count = hull_access_strings(doc, machine, "hosts", entries, 64u);
	size_t cap = strlen(base) + 2u;
	size_t at;
	char  *text;

	*wrong = count < 0;
	if (count <= 0)
		return NULL;
	for (int i = 0; i < count; i++)
		cap += strlen(entries[i]) + 2u;
	if ((text = malloc(cap)) != NULL) {
		at = (size_t)sprintf(text, "%s", base);
		if (at > 0u && text[at - 1u] != '\n')
			text[at++] = '\n';
		for (int i = 0; i < count && !*wrong; i++) {
			/* Its address after the first colon, an IPv6 one holding more. */
			char *colon = strchr(entries[i], ':');

			if (colon == NULL || colon == entries[i] || colon[1] == '\0')
				*wrong = 1;
			else
				at += (size_t)sprintf(text + at, "%s\t%.*s\n", colon + 1,
				                      (int)(colon - entries[i]), entries[i]);
		}
	}
	for (int i = 0; i < count; i++)
		free(entries[i]);
	if (*wrong) {
		free(text);
		return NULL;
	}
	return text;
}

char *hull_access_dns(const hull_sexpr_doc *doc, const hull_sexpr_form *machine)
{
	char  *entries[8];
	int    count = hull_access_strings(doc, machine, "dns", entries, 8u);
	size_t cap = 1u;
	size_t at = 0u;
	char  *text;

	if (count <= 0)
		return NULL;
	for (int i = 0; i < count; i++)
		cap += strlen(entries[i]) + 12u;
	if ((text = malloc(cap)) != NULL)
		for (int i = 0; i < count; i++)
			at += (size_t)sprintf(text + at, "nameserver %s\n", entries[i]);
	for (int i = 0; i < count; i++)
		free(entries[i]);
	return text;
}
