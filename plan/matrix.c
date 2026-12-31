/*
 * matrix.c -- a machine's fields, named and looked up in one engine's
 * declaration.
 *
 * The names are derived from the spec as written (project.md section
 * 4.4): a key's path below the machine, carrying its value where the
 * value is chosen from a set, so that `(projection block)` asks for
 * `projection.block` and an engine can support one projection and refuse
 * another. spec_open has checked every value already, so nothing here
 * re-checks a shape: a form that is not what J says cannot reach it.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "matrix.h"
#include "sha256.h"

#define ID_SIZE 96u

typedef struct resolver {
	const hull_spec         *spec;
	const hull_capabilities *caps;
	const char              *class_name;
	const char              *host_arch;
	const char *const       *accepted;
	hull_matrix_report       report;
	void                    *context;
	unsigned                 rejected;
	const hull_sexpr_form   *machine;
	char                     root_token[80];   /* "root:sha256:HEX", made when first asked */
} resolver;

/* --- names --------------------------------------------------------------- */

/* `prefix`, a dot, then `length` bytes of `name`; cut short if too long. */
static void join(char *id, const char *prefix, const uint8_t *name, uint32_t length)
{
	size_t n = 0u;

	if (prefix != NULL && prefix[0] != '\0') {
		n = strlen(prefix);
		if (n > ID_SIZE - 2u)
			n = ID_SIZE - 2u;
		memcpy(id, prefix, n);
		id[n++] = '.';
	}
	if (length > ID_SIZE - 1u - n)
		length = (uint32_t)(ID_SIZE - 1u - n);
	memcpy(id + n, name, length);
	id[n + length] = '\0';
}

static void join_form(const resolver *r, char *id, const char *prefix,
                      const hull_sexpr_form *form)
{
	join(id, prefix, r->spec->doc.data + form->content, form->content_length);
}

static void join_text(char *id, const char *prefix, const char *name)
{
	join(id, prefix, (const uint8_t *)name, (uint32_t)strlen(name));
}

static int listed(const char *const *list, const hull_sexpr_doc *doc,
                  const hull_sexpr_form *form)
{
	if (list == NULL)
		return 0;
	for (; *list != NULL; list++)
		if (hull_sexpr_is(doc, form, *list))
			return 1;
	return 0;
}

static int listed_text(const char *const *list, const char *name)
{
	if (list == NULL || name == NULL)
		return 0;
	for (; *list != NULL; list++)
		if (strcmp(*list, name) == 0)
			return 1;
	return 0;
}

/* --- reporting ----------------------------------------------------------- */

static void emit(resolver *r, const char *id, hull_outcome outcome, const char *note,
                 const char *token, uint32_t offset)
{
	hull_resolution resolution;

	resolution.id      = id;
	resolution.outcome = outcome;
	resolution.note    = note;
	resolution.token   = token;
	resolution.offset  = offset;
	if (outcome == HULL_OUTCOME_REJECTED)
		r->rejected++;
	if (r->report != NULL)
		r->report(r->context, &resolution);
}

/* Look `id` up in the engine's column. */
static void resolve(resolver *r, const char *id, uint32_t offset)
{
	const hull_cap_entry *entry = r->caps->entries;

	for (; entry != NULL && entry->field != NULL; entry++)
		if (strcmp(entry->field, id) == 0)
			break;
	if (entry == NULL || entry->field == NULL) {
		emit(r, id, HULL_OUTCOME_REJECTED, "the engine does not declare this field",
		     NULL, offset);
		return;
	}
	switch (entry->support) {
	case HULL_SUP_NATIVE:
		emit(r, id, HULL_OUTCOME_NATIVE, entry->note, NULL, offset);
		return;
	case HULL_SUP_EMULATED:
		emit(r, id, HULL_OUTCOME_EMULATED, entry->note, NULL, offset);
		return;
	case HULL_SUP_REJECTED:
		break;
	}
	/* Root mode's: honoured by this machine's own hash alone, so that an
	 * acceptance never outlives the plan it was given for (section 7). */
	if (entry->accept != NULL && strcmp(entry->accept, HULL_MATRIX_ROOT) == 0) {
		if (r->root_token[0] == '\0') {
			char hex[72];

			if (hull_matrix_root_hash(r->spec, r->machine, r->caps->engine_name,
			                          r->class_name, hex) == 0)
				snprintf(r->root_token, sizeof r->root_token, "root:%s", hex);
		}
		emit(r, id, r->root_token[0] != '\0' && (listed_text(r->accepted, r->root_token) ||
		                                         listed_text(r->accepted, HULL_MATRIX_ROOT_SELF)) ?
		     HULL_OUTCOME_ACCEPTED : HULL_OUTCOME_REJECTED, entry->note,
		     r->root_token[0] != '\0' ? r->root_token : NULL, offset);
		return;
	}
	if (entry->accept != NULL && listed_text(r->accepted, entry->accept))
		emit(r, id, HULL_OUTCOME_ACCEPTED, entry->note, entry->accept, offset);
	else
		emit(r, id, HULL_OUTCOME_REJECTED, entry->note, entry->accept, offset);
}

/* --- entries ------------------------------------------------------------- */

static int is_number(const resolver *r, const hull_sexpr_form *form)
{
	return form->kind == HULL_SEXPR_SYMBOL && form->content_length != 0u &&
	       r->spec->doc.data[form->content] >= '0' && r->spec->doc.data[form->content] <= '9';
}

/*
 * One `(key value ...)` below `prefix`, for the keys that need no more
 * than their shape: an empty list or `false` asks nothing; a symbol from a
 * set is carried in the id; anything else asks for the key itself.
 */
static void resolve_entry(resolver *r, const char *prefix, const hull_sexpr_form *entry)
{
	hull_sexpr_form head;
	hull_sexpr_form value;
	hull_sexpr_form extra;
	char            id[ID_SIZE];

	hull_sexpr_child(&r->spec->doc, entry, &head);
	join_form(r, id, prefix, &head);
	if (!hull_sexpr_next(&r->spec->doc, &head, &value))
		return;
	/* Symbols from an open set, which one alone does not make a choice:
	 * capability grants and device ids, the only such list below the
	 * machine that the call does not name itself. */
	if (hull_sexpr_is(&r->spec->doc, &head, "allow")) {
		resolve(r, id, entry->offset);
		return;
	}
	/* (wake lan rtc): each a way to power on, which an engine gives or
	 * not on its own. */
	if (hull_sexpr_is(&r->spec->doc, &head, "wake")) {
		do {
			char qualified[ID_SIZE];

			join_form(r, qualified, id, &value);
			resolve(r, qualified, entry->offset);
		} while (hull_sexpr_next(&r->spec->doc, &value, &value));
		return;
	}
	if (value.kind == HULL_SEXPR_SYMBOL && !hull_sexpr_next(&r->spec->doc, &value, &extra)) {
		if (hull_sexpr_is(&r->spec->doc, &value, "false"))
			return;
		if (!hull_sexpr_is(&r->spec->doc, &value, "true") && !is_number(r, &value)) {
			char qualified[ID_SIZE];

			join_form(r, qualified, id, &value);
			resolve(r, qualified, entry->offset);
			return;
		}
	}
	resolve(r, id, entry->offset);
}

/* Every entry of a record below `prefix`. */
static void resolve_record(resolver *r, const char *prefix, const hull_sexpr_form *record)
{
	hull_sexpr_form item;
	int             more;

	hull_sexpr_child(&r->spec->doc, record, &item);
	for (more = hull_sexpr_next(&r->spec->doc, &item, &item); more;
	     more = hull_sexpr_next(&r->spec->doc, &item, &item))
		resolve_entry(r, prefix, &item);
}

/* `(source "dir:./rootfs")`, with `(mutable ...)` or its default. */
static void resolve_source(resolver *r, const hull_sexpr_form *machine,
                           const hull_sexpr_form *entry)
{
	static const char *const schemes[] = { "dir", "tar", "pack", "image", "composefs", "media",
	                                     "android", "cuttlefish", "phone", NULL };
	hull_sexpr_form          head;
	hull_sexpr_form          value;
	hull_sexpr_form          mutable_entry;
	const uint8_t           *text;
	const char              *scheme = "ref";
	const char              *mutability;
	char                     id[ID_SIZE];
	char                     with_scheme[ID_SIZE];

	hull_sexpr_child(&r->spec->doc, entry, &head);
	hull_sexpr_next(&r->spec->doc, &head, &value);
	text = r->spec->doc.data + value.content;
	for (const char *const *s = schemes; *s != NULL; s++) {
		size_t n = strlen(*s);

		if (value.content_length > n && memcmp(text, *s, n) == 0 && text[n] == ':') {
			scheme = *s;
			break;
		}
	}
	/* J.1: direct for a dir source, overlay for anything else. */
	mutability = strcmp(scheme, "dir") == 0 ? "direct" : "overlay";
	join_text(with_scheme, "source", scheme);
	if (hull_spec_find(r->spec, machine, "mutable", &mutable_entry)) {
		hull_sexpr_form mutable_head;
		hull_sexpr_form mutable_value;

		hull_sexpr_child(&r->spec->doc, &mutable_entry, &mutable_head);
		hull_sexpr_next(&r->spec->doc, &mutable_head, &mutable_value);
		join_form(r, id, with_scheme, &mutable_value);
	} else {
		join_text(id, with_scheme, mutability);
	}
	resolve(r, id, entry->offset);
}

/* Whether the engine declares the field `id` at all. */
static int declared(const resolver *r, const char *id)
{
	for (const hull_cap_entry *entry = r->caps->entries; entry != NULL && entry->field != NULL;
	     entry++)
		if (strcmp(entry->field, id) == 0)
			return 1;
	return 0;
}

/*
 * `(arch arm64)`. The host's own asks nothing, by name or as `host`.
 * Another is a class's question before it is an engine's (section 6): ns
 * shares the host's kernel and vm is accelerated, so only emu runs a
 * foreign arch, and then only one the engine lists -- or an ns engine
 * that declares `arch.ARCH`, which it can run translated on the host's
 * kernel (qemu-user, section 5.3), emulated as its entry says.
 */
static void resolve_arch(resolver *r, const hull_sexpr_form *entry)
{
	hull_sexpr_form head;
	hull_sexpr_form value;
	char            id[ID_SIZE];

	hull_sexpr_child(&r->spec->doc, entry, &head);
	hull_sexpr_next(&r->spec->doc, &head, &value);
	if (hull_sexpr_is(&r->spec->doc, &value, "host") ||
	    (r->host_arch != NULL && hull_sexpr_is(&r->spec->doc, &value, r->host_arch)))
		return;
	join_form(r, id, "arch", &value);
	if (strcmp(r->class_name, "ns") == 0 && declared(r, id))
		resolve(r, id, entry->offset);
	/* A board is what arch it is: the pool gives a machine one of its
	 * arch, which pools.conf says by (arch ...). */
	else if (strcmp(r->class_name, "hw") == 0)
		emit(r, "arch", HULL_OUTCOME_NATIVE, NULL, NULL, entry->offset);
	/* A PC is a whole machine of its own arch, emulated: the pc class
	 * takes one its engine lists, as emu does (section 5.0). */
	else if (strcmp(r->class_name, "emu") != 0 && strcmp(r->class_name, "pc") != 0)
		emit(r, "arch", HULL_OUTCOME_REJECTED,
		     "only the emu and pc classes run an arch other than the host's", NULL, entry->offset);
	else if (listed(r->caps->arches, &r->spec->doc, &value))
		emit(r, "arch", HULL_OUTCOME_NATIVE, NULL, NULL, entry->offset);
	else
		emit(r, "arch", HULL_OUTCOME_REJECTED, "the engine does not run this arch",
		     NULL, entry->offset);
}

/* `(fidelity inotify flock)`: each need is a field of its own. */
static void resolve_fidelity(resolver *r, const hull_sexpr_form *entry)
{
	hull_sexpr_form need;
	char            id[ID_SIZE];
	int             more;

	hull_sexpr_child(&r->spec->doc, entry, &need);
	for (more = hull_sexpr_next(&r->spec->doc, &need, &need); more;
	     more = hull_sexpr_next(&r->spec->doc, &need, &need)) {
		join_form(r, id, "fidelity", &need);
		resolve(r, id, need.offset);
	}
}

/* A raw flash's keys and their field ids (project.md section 3.15). */
static const struct {
	const char *key;
	const char *id;
} flash_keys[] = {
	{ "page", "media.page" },   { "block", "media.block" },
	{ "bad", "media.bad" },     { "worn", "media.worn" },
	{ "bitflips", "media.bitflips" },
	{ "power_cut", "media.power_cut" },
};

/* `(media (medium (type cdrom) ...))`: the key, then each type against the
 * engine's media_types (J.4), and a listed medium's source by its scheme,
 * `media.dir` or `media.image`, an engine able to mount one and not the
 * other. */
static void resolve_media(resolver *r, const hull_sexpr_form *entry)
{
	hull_sexpr_form medium;
	hull_sexpr_form type;
	hull_sexpr_form source;
	char            id[ID_SIZE];
	int             more;

	hull_sexpr_child(&r->spec->doc, entry, &medium);
	if (!hull_sexpr_next(&r->spec->doc, &medium, &medium))
		return;
	resolve(r, "media", entry->offset);
	for (more = 1; more; more = hull_sexpr_next(&r->spec->doc, &medium, &medium)) {
		hull_sexpr_form head;
		hull_sexpr_form value;
		int             disk;
		int             flash;

		hull_spec_find(r->spec, &medium, "type", &type);
		hull_sexpr_child(&r->spec->doc, &type, &head);
		hull_sexpr_next(&r->spec->doc, &head, &value);
		disk = value.content_length == 4u &&
		       memcmp(r->spec->doc.data + value.content, "disk", 4u) == 0;
		flash = hull_sexpr_is(&r->spec->doc, &value, "nand") ||
		        hull_sexpr_is(&r->spec->doc, &value, "nor");
		if (!listed(r->caps->media_types, &r->spec->doc, &value)) {
			emit(r, "media", HULL_OUTCOME_REJECTED,
			     "the engine does not list this medium type", NULL, medium.offset);
			continue;
		}
		/* The spec has held the source to a scheme and a colon. */
		hull_spec_find(r->spec, &medium, "source", &source);
		hull_sexpr_child(&r->spec->doc, &source, &head);
		hull_sexpr_next(&r->spec->doc, &head, &value);
		{
			const uint8_t *text = r->spec->doc.data + value.content;
			uint32_t       n = 0u;

			while (n < value.content_length && text[n] != ':')
				n++;
			join(id, "media", text, n);
		}
		resolve(r, id, source.offset);
		/* A size of its own: a disk larger than its collection. */
		if (hull_spec_find(r->spec, &medium, "size", &head))
			resolve(r, "media.size", head.offset);
		/* A raw flash's geometry and faults: a flash's alone. */
		for (size_t which = 0u; which < sizeof flash_keys / sizeof flash_keys[0]; which++) {
			if (!hull_spec_find(r->spec, &medium, flash_keys[which].key, &head))
				continue;
			if (flash)
				resolve(r, flash_keys[which].id, head.offset);
			else
				emit(r, flash_keys[which].id, HULL_OUTCOME_REJECTED,
				     "a raw flash's, a medium of (type nand) or (type nor)", NULL, head.offset);
		}
		/* What a disk answers ATA's IDENTIFY with: a disk's alone. */
		for (int which = 0; which < 2; which++) {
			const char *key = which == 0 ? "model" : "serial";

			if (!hull_spec_find(r->spec, &medium, key, &head))
				continue;
			if (disk)
				resolve(r, which == 0 ? "media.model" : "media.serial", head.offset);
			else
				emit(r, which == 0 ? "media.model" : "media.serial", HULL_OUTCOME_REJECTED,
				     "a model and serial are a disk's, what its ATA IDENTIFY answers", NULL,
				     head.offset);
		}
	}
}

/* `(kernel "path:./bzImage")` is the one string a choice is made with. */
static void resolve_tuning_entry(resolver *r, const char *prefix, const hull_sexpr_form *entry)
{
	hull_sexpr_form head;
	hull_sexpr_form value;
	char            id[ID_SIZE];
	char            qualified[ID_SIZE];

	hull_sexpr_child(&r->spec->doc, entry, &head);
	hull_sexpr_next(&r->spec->doc, &head, &value);
	if (value.kind != HULL_SEXPR_STRING) {
		resolve_entry(r, prefix, entry);
		return;
	}
	join_form(r, id, prefix, &head);
	join_text(qualified, id, "path");
	resolve(r, qualified, entry->offset);
}

/*
 * `(tuning (vm ...) (qemu ...))`. An entry applies when it names the class
 * the engine runs the machine as, or the engine itself, and vm's applies
 * under emu too, which adds to vm's tuning rather than replacing it
 * (sections 4 and 5.3: "same profiles, same kernel strategy"). Any other
 * is ignored with a warning (section 4).
 *
 * J.5 also says an engine's entry overrides its class's, but no key of J
 * is under both, and spec_open refuses any other, so there is nothing yet
 * for an override to decide (section 4.4).
 */
static void resolve_tuning(resolver *r, const hull_sexpr_form *entry)
{
	hull_sexpr_form section;
	int             more;

	hull_sexpr_child(&r->spec->doc, entry, &section);
	for (more = hull_sexpr_next(&r->spec->doc, &section, &section); more;
	     more = hull_sexpr_next(&r->spec->doc, &section, &section)) {
		hull_sexpr_form name;
		hull_sexpr_form item;
		char            prefix[ID_SIZE];
		int             items;

		hull_sexpr_child(&r->spec->doc, &section, &name);
		join_form(r, prefix, NULL, &name);
		if (!hull_sexpr_is(&r->spec->doc, &name, r->caps->engine_name) &&
		    !hull_sexpr_is(&r->spec->doc, &name, r->class_name) &&
		    !(hull_sexpr_is(&r->spec->doc, &name, "vm") && strcmp(r->class_name, "emu") == 0)) {
			emit(r, prefix, HULL_OUTCOME_IGNORED,
			     "tuning for another class or engine", NULL, section.offset);
			continue;
		}
		hull_sexpr_child(&r->spec->doc, &section, &item);
		for (items = hull_sexpr_next(&r->spec->doc, &item, &item); items;
		     items = hull_sexpr_next(&r->spec->doc, &item, &item))
			resolve_tuning_entry(r, prefix, &item);
	}
}

/* --- the call ------------------------------------------------------------ */

int hull_matrix_root_hash(const hull_spec *spec, const hull_sexpr_form *machine,
                          const char *engine_name, const char *class_name, char hex[72])
{
	uint32_t     cap = 2u * spec->doc.length + 256u;
	uint8_t     *canonical = malloc(cap);
	uint8_t     *scratch = malloc(4u * cap);
	uint32_t     length = 0u;
	hull_sha256  h;
	uint8_t      digest[32];
	int          ok;

	ok = canonical != NULL && scratch != NULL &&
	     hull_sexpr_to_canonical(&spec->doc, machine, canonical, cap, &length, scratch,
	                             4u * cap) == HULL_SEXPR_OK;
	if (ok) {
		hull_sha256_init(&h);
		hull_sha256_update(&h, (const uint8_t *)"hull root 1\n", 12u);
		hull_sha256_update(&h, (const uint8_t *)engine_name, strlen(engine_name) + 1u);
		hull_sha256_update(&h, (const uint8_t *)class_name, strlen(class_name) + 1u);
		hull_sha256_update(&h, canonical, length);
		hull_sha256_final(&h, digest);
		memcpy(hex, "sha256:", 7u);
		hull_sha256_hex(digest, hex + 7);
	}
	free(canonical);
	free(scratch);
	return ok ? 0 : -1;
}

hull_matrix_status hull_matrix_resolve(const hull_spec *spec, const hull_sexpr_form *machine,
                                       const hull_capabilities *caps, const char *class_name,
                                       const char *host_arch, const char *const *accepted,
                                       hull_matrix_report report, void *context)
{
	resolver        r;
	hull_sexpr_form entry;
	int             more;

	if (class_name == NULL || !listed_text(caps->classes, class_name))
		return HULL_MATRIX_ERR_CLASS;
	r.spec       = spec;
	r.caps       = caps;
	r.class_name = class_name;
	r.host_arch  = host_arch;
	r.accepted   = accepted;
	r.report     = report;
	r.context    = context;
	r.rejected   = 0u;
	r.machine    = machine;
	r.root_token[0] = '\0';

	hull_sexpr_child(&spec->doc, machine, &entry);
	for (more = hull_sexpr_next(&spec->doc, &entry, &entry); more;
	     more = hull_sexpr_next(&spec->doc, &entry, &entry)) {
		hull_sexpr_form key;
		hull_sexpr_form first;

		hull_sexpr_child(&spec->doc, &entry, &key);
		if (hull_sexpr_is(&spec->doc, &key, "source"))
			resolve_source(&r, machine, &entry);
		else if (hull_sexpr_is(&spec->doc, &key, "mutable"))
			continue;  /* carried by the source's id */
		else if (hull_sexpr_is(&spec->doc, &key, "arch"))
			resolve_arch(&r, &entry);
		else if (hull_sexpr_is(&spec->doc, &key, "fidelity"))
			resolve_fidelity(&r, &entry);
		else if (hull_sexpr_is(&spec->doc, &key, "media"))
			resolve_media(&r, &entry);
		else if (hull_sexpr_is(&spec->doc, &key, "tuning"))
			resolve_tuning(&r, &entry);
		else if (hull_sexpr_is(&spec->doc, &key, "security"))
			resolve_record(&r, "security", &entry);
		/* audio.log and audio.record, which an engine logs or not. */
		else if (hull_sexpr_is(&spec->doc, &key, "audio"))
			resolve_record(&r, "audio", &entry);
		/* devices.usb, devices.serial and the rest: each kind an engine
		 * may pass or not, whatever the devices it names. */
		else if (hull_sexpr_is(&spec->doc, &key, "devices"))
			resolve_record(&r, "devices", &entry);
		/* guaranteed.cpus, root's to give, and guaranteed.memory, not. */
		else if (hull_sexpr_is(&spec->doc, &key, "guaranteed"))
			resolve_record(&r, "guaranteed", &entry);
		/* (benchmark ...) is (guaranteed ...) and the rest a measurement
		 * wants, which the engines that give the first give: resolved as
		 * it, so root mode and hull-root's listing grant both alike. */
		else if (hull_sexpr_is(&spec->doc, &key, "benchmark")) {
			hull_sexpr_form item;
			hull_sexpr_form head;

			hull_sexpr_child(&spec->doc, &entry, &item);
			while (hull_sexpr_next(&spec->doc, &item, &item))
				resolve_entry(&r, hull_sexpr_child(&spec->doc, &item, &head) &&
				                  hull_sexpr_is(&spec->doc, &head, "clock") ? "benchmark" : "guaranteed",
				              &item);
		}
		/* wifi.air and wifi.radios, a vm's radios on an air. */
		else if (hull_sexpr_is(&spec->doc, &key, "wifi"))
			resolve_record(&r, "wifi", &entry);
		/* (place ...) is where the core puts the machine on its airs, so
		 * it means something only on one: refused, not ignored, where the
		 * machine is on none, and else the engine's to say. */
		else if (hull_sexpr_is(&spec->doc, &key, "place")) {
			hull_sexpr_form wifi;
			hull_sexpr_form tuning;
			hull_sexpr_form pc;
			hull_sexpr_form lora;
			hull_sexpr_form bluetooth;
			hull_sexpr_form walk;
			hull_sexpr_form leg;
			unsigned        legs = 0u;
			hull_sexpr_form wpan;
			int             on_air;

			on_air = (hull_spec_find(spec, machine, "wifi", &wifi) &&
			          hull_spec_find(spec, &wifi, "air", &lora)) ||
			         (hull_spec_find(spec, machine, "bluetooth", &bluetooth) &&
			          hull_spec_find(spec, &bluetooth, "air", &lora)) ||
			         (hull_spec_find(spec, machine, "wpan", &wpan) &&
			          hull_spec_find(spec, &wpan, "air", &lora)) ||
			         (hull_spec_find(spec, machine, "tuning", &tuning) &&
			          hull_spec_find(spec, &tuning, "pc", &pc) &&
			          (hull_spec_find(spec, &pc, "lora", &lora) || hull_spec_find(spec, &pc, "cc1101", &lora) ||
			           hull_spec_find(spec, &pc, "nrf24", &lora) ||
			           (hull_spec_find(spec, &pc, "wifi", &wifi) && hull_spec_find(spec, &wifi, "air", &lora))));
			/* A walk is the core's legs, 17 at most (core/places.c). */
			if (hull_spec_find(spec, &entry, "walk", &walk) && hull_sexpr_child(&spec->doc, &walk, &leg))
				while (hull_sexpr_next(&spec->doc, &leg, &leg))
					legs++;
			if (on_air && legs > 17u)
				emit(&r, "place", HULL_OUTCOME_REJECTED, "a walk is 17 legs at most", NULL, walk.offset);
			else if (on_air)
				resolve(&r, "place", entry.offset);
			else
				emit(&r, "place", HULL_OUTCOME_REJECTED,
				     "a place is on an air, and the machine is on none: (wifi (air NAME)), (bluetooth (air "
				     "NAME)), (wpan (air NAME)) or a board's (tuning (pc (lora NAME))), (cc1101 NAME), "
				     "(nrf24 NAME) or (wifi (air NAME))",
				     NULL, entry.offset);
		}
		/* bluetooth.air, a vm's Bluetooth LE controller on an air. */
		else if (hull_sexpr_is(&spec->doc, &key, "bluetooth"))
			resolve_record(&r, "bluetooth", &entry);
		/* wpan.air and wpan.channel, a vm's 802.15.4 radio on an air. */
		else if (hull_sexpr_is(&spec->doc, &key, "wpan"))
			resolve_record(&r, "wpan", &entry);
		/* gnss.air and gnss.port, a receiver on an air's places. */
		else if (hull_sexpr_is(&spec->doc, &key, "gnss"))
			resolve_record(&r, "gnss", &entry);
		else if (hull_sexpr_is(&spec->doc, &key, "backend") ||
		         hull_sexpr_is(&spec->doc, &key, "restart") ||
		         hull_sexpr_is(&spec->doc, &key, "env_file") ||
		         hull_sexpr_is(&spec->doc, &key, "time_limit") ||
		         hull_sexpr_is(&spec->doc, &key, "labels") ||
		         hull_sexpr_is(&spec->doc, &key, "pool")) {
			char id[ID_SIZE];

			/* Hull's own: backend chose the engine, the systemd generator
			 * reads restart, the core folds env_file into env, stops a
			 * machine past its time_limit, and admits one to its pool
			 * (section 4.12). */
			join_form(&r, id, NULL, &key);
			emit(&r, id, HULL_OUTCOME_NATIVE, "hull's own, not the engine's", NULL,
			     entry.offset);
		} else if (hull_sexpr_next(&spec->doc, &key, &first) &&
		           first.kind == HULL_SEXPR_LIST) {
			char id[ID_SIZE];

			/* ports, volumes, env, secrets: the key, once. */
			join_form(&r, id, NULL, &key);
			resolve(&r, id, entry.offset);
			/* A volume that is a stack of layers or an image (3.7)
			 * asks for more than a directory: each kind once, at its
			 * first. */
			if (hull_sexpr_is(&spec->doc, &key, "volumes")) {
				static const char *const kinds[][2] = {
					{ "layers", "volumes.layers" },
					{ "block",  "volumes.block" },
				};

				for (unsigned k = 0u; k < 2u; k++) {
					hull_sexpr_form item = first;
					hull_sexpr_form found;

					do {
						if (hull_spec_find(spec, &item, kinds[k][0], &found)) {
							resolve(&r, kinds[k][1], found.offset);
							break;
						}
					} while (hull_sexpr_next(&spec->doc, &item, &item));
				}
			}
		} else {
			resolve_entry(&r, NULL, &entry);
		}
	}
	return r.rejected == 0u ? HULL_MATRIX_OK : HULL_MATRIX_REJECTED;
}
