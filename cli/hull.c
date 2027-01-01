/*
 * hull.c -- the command line (project.md section 10).
 *
 *   hull plan [-f FILE] [--backend B] [--accept TOKEN]... [--explain] [--resolved]
 *   hull check [-f FILE] --backend B[,B...] [--accept TOKEN]...
 *   hull run [-f FILE] [--backend B] [--accept TOKEN]... [NAME]
 *   hull engines
 *
 * `plan` resolves each machine for the backend it names, or for --backend;
 * `check` does so for every backend listed, and is the CI gate (J.8).
 * Both print what was rejected, emulated or ignored, and --explain prints
 * every field; --resolved prints each machine as the plan resolved it,
 * every default written in (project.md section 4.7). Messages name the
 * file, line and column of the entry that asked, as a compiler would.
 *
 * `run` plans one machine, the file's or the one NAME names, and runs it
 * in the foreground. Paths in a file are relative to the file: the plan
 * carries its directory as `(base ...)` (section 4.8).
 *
 * Exit status for plan and check: 0 when nothing was rejected, 1 when
 * something was, 2 when the file could not be read or checked, or the
 * command was wrong. For run, docker's convention: the workload's own
 * status, 128 and the signal that ended it, or 125 when hull could not
 * plan or start it.
 */

#define _GNU_SOURCE

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <libgen.h>
#include <linux/openat2.h>
#include <poll.h>
#include <pwd.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <fcntl.h>
#include <ftw.h>
#include <sys/ioctl.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <zstd.h>

#include "access.h"
#include "builtin.h"
#include "core.h"
#include "doctor.h"
#include "groups.h"
#include "cuts.h"
#include "can.h"
#include "fleet.h"
#include "disk.h"
#include "export.h"
#include "hostnet.h"
#include "idmap.h"
#include "kernel_fetch.h"
#include "sshd_fetch.h"
#include "store_dial.h"
#include "media.h"
#include "hw.h"
#include "vagrant.h"
#include "vmconf.h"
#include "vbox_fetch.h"
#include "vbox_host.h"
#include "esp_fetch.h"
#include "pool_edit.h"
#include "sources_fetch.h"
#include "bootdriver.h"
#include "86box_fetch.h"
#include "setup.h"
#include "import.h"
#include "dial.h"
#include "keeper.h"
#include "modem.h"
#include "line.h"
#include "matrix.h"
#include "names.h"
#include "places.h"
#include "plan.h"
#include "registry.h"
#include "runtime.h"
#include "sha256.h"
#include "spec.h"
#include "pull.h"
#include "push.h"
#include "store.h"
#include "tree.h"
#include "wire.h"

#define MAX_FILE      (16u << 20)
#define MAX_TOKENS    32u
#define MAX_BACKENDS  16u

#define HULL_MAX_LABELS 16u

typedef struct options {
	const char *file;
	const char *backends[MAX_BACKENDS + 1u];
	const char *tokens[MAX_TOKENS + 1u];
	unsigned    backend_count;
	unsigned    token_count;
	int         explain;
	int         resolved;
	int         root_hash;  /* plan --root-hash: each machine's, to accept */
	long long   wait;       /* run --wait D in seconds, 0 --no-wait, -1 for ever (4.12) */
	const char *labels[HULL_MAX_LABELS];  /* run and up --label KEY=VALUE, over the file's */
	unsigned    label_count;
	const char *lease;      /* run --lease ID: a slot of that lease's, or NULL */
	const char *over[HULL_MAX_OVER];   /* compose files laid over it, in order */
	unsigned    over_count;
	const char *exit_from;  /* up --exit-code-from NAME, compose's: (ends_run true) on it alone */
	int         until_exit; /* up --abort-on-container-exit: the first to end ends it */
	const char *phone;      /* --phone SERIAL: the file's phone is this one, or NULL */
	FILE       *stream;  /* where reports go: stdout, or stderr under run */
	char       *base;    /* the file's directory, absolute */
} options;

/* One machine on one backend, as the report callback sees it. */
typedef struct report {
	const options        *options;
	const hull_spec      *spec;
	const char           *machine;
	const hull_choice    *choice;
	unsigned              rejected;
	unsigned              root_rejected;    /* fields only root mode would honour */
	char                  root_token[80];   /* this machine's root:sha256:HEX */
	char                  root_fields[512]; /* those fields, each after a space */
} report;

/* A run the core refused: 75, EX_TEMPFAIL, where its pool had no slot
 * within its wait, which a pipeline may try again (section 4.12); 69,
 * EX_UNAVAILABLE, where the host has not what the run needs, which another
 * may; else 125, as every refusal before it. The statuses are an interface. */
/* Set where a 69 was hull's own, a host that lacked what the run needs or
 * whose core could not be had, and not a workload's exit status: what a
 * run placed on a host may go on to the next for (section 4.12). */
static int host_unavailable;

static int refused_status(const char *reason)
{
	if (strstr(reason, " lacks what the run needs:") != NULL) {
		host_unavailable = 1;
		return 69;
	}
	return strncmp(reason, "no slot of pool ", 16u) == 0 ? 75 : 125;
}

/* A run whose core could not be had: 69, EX_UNAVAILABLE, where that is
 * another host's, which is off or not let in, so that a caller with a
 * second host tries it; here 125. */
static int no_core_status(void);

static void usage(FILE *out)
{
	fputs("usage: hull plan [-f FILE] [--backend B] [--accept TOKEN]... [--explain]"
	      " [--resolved] [--root-hash] [--phone SERIAL]\n"
	      "       hull check [-f FILE] --backend B[,B...] [--accept TOKEN]...\n"
	      "       hull run [-f FILE] [--backend B] [--accept TOKEN]... [--wait D|--no-wait]\n"
	      "                [--lease ID] [--phone SERIAL] [NAME]\n"
	      "       hull reserve POOL [--count N] [--member NAME]... [--kind board|slot]\n"
	      "                    [--arch A] [--for D] [--wait D|--no-wait] | hull release ID\n"
	      "       hull pool ls [POOL] [--json] | hull lease ls [--json]\n"
	      "       hull pool host POOL NAME ssh://HOST|fuzznet://HOST|local [--capacity N]\n"
	      "       hull pool remove POOL [NAME]\n"
	      "       hull runs [--json|--summary] [--all] [--label KEY=VALUE]...\n"
	      "       hull broker DIR | hull broker-dial --dir DIR [--as NAME]\n"
	      "       hull pack [--against DIR|REF] DIR|REF FILE | hull unpack FILE|- DIR\n"
	      "       hull export --tar DIR|REF FILE|-\n"
	      "       hull export --bootable DIR|REF IMAGE|X.ova [--init PATH | --host TTY]\n"
	      "       hull kernel fetch [--arch ARCH]\n"
	      "       hull sshd fetch [--arch ARCH]\n"
	      "       hull virtualbox fetch\n"
	      "       hull esp fetch\n"
	      "       hull esp fetch micropython esp32|esp32s3|esp32c3|esp32c6\n"
	      "       hull 86box fetch\n"
	      "       hull android fetch [35|29|playstore] | hull cuttlefish fetch [arm64]\n"
	      "       hull export --bootable -f FILE [NAME] IMAGE|X.ova\n"
	      "       hull build [-f FILE] [--check] REF\n"
	      "       hull ps | hull stop [--timeout S | --save | --power-cut] ID | hull logs [-f] ID | hull attach ID\n"
	      "       hull exec [-t] ID [--] CMD [ARG...]\n"
	      "       hull kill [-s SIGNAL] ID | hull stats [--guest] [--over S] ID\n"
	      "       hull pause ID | hull unpause ID | hull wake ID\n"
	      "       hull segment NAME [impair MACHINE|all in|out|both [KEY=VALUE|down]...]\n"
	      "       hull segment NAME tamper MACHINE|all in|out|both [KEY=VALUE]...\n"
	      "       hull segment NAME inject MACHINE|all frame=HEX|size=N [count=N] [every=MS]\n"
	      "       hull segment NAME capture MACHINE|all in|out FILE [frames=N] | capture stop\n"
	      "       hull air NAME signal MACHINE [TX[/N]=DBM]...\n"
	      "       hull air NAME place MACHINE X Y [tx=DBM] | move MACHINE X Y SECONDS [X Y SECONDS]... |\n"
	      "                     model [exponent=N] [loss=DB] [shadow=DB] [fading=DB] [seed=N] |\n"
	      "                     record FILE [lines=N] | record stop | channels | origin LAT LON [ALT] |\n"
	      "                     mark TEXT... | where MACHINE | wall X1 Y1 X2 Y2 DB | walls FILE|none\n"
	      "       hull ssh ID | hull proxy-ssh HOST\n"
	      "       hull ssh-config [--remove] | hull gc\n"
	      "       hull systemd [-f FILE] [NAME]\n"
	      "       hull commit [--arch A] DIR|ID REF | hull commit --tar FILE REF\n"
	      "       hull materialize REF DIR | hull images\n"
	      "       hull diff REF REF | hull tag REF NEW | hull tag -d REF\n"
	      "       hull manifest show REF | hull manifest compile [REF]\n"
	      "       hull inspect FILE|-\n"
	      "       hull manifest composefs REF FILE\n"
	      "       hull pull [--arch A | --objects] IMAGE [REF] | hull push [--objects] REF IMAGE\n"
	      "       hull load FILE [REF]\n"
	      "       hull import [--build-arg N=V]... [--target STAGE] DOCKERFILE\n"
	      "       hull import COMPOSE-FILE | hull import IMAGE DIR\n"
	      "       hull import --machine X.vbox|X.vmx|X.ovf|X.ova DIR\n"
	      "       hull media import IMAGE DIR | verify DIR | export DIR IMAGE\n"
	      "       hull media boot-driver IMAGE ahci|ide [--discard-windows-state]\n"
	      "       hull media change ID DRIVE [IMAGE]\n"
	      "       hull snapshot ls FILE | hull snapshot take|restore|delete FILE|ID NAME\n"
	      "       hull disk write FILE DEVICE|IMAGE\n"
	      "       hull cuts [-f FILE] --boots NAME PATTERN... [--from N] [--to N] [--every N]\n"
	      "                 [--before SECONDS] [--after SECONDS] [--logs DIR]\n"
	      "       hull fleet [-f FILE] --units N --for SECONDS --alive PATTERN [--reset PATTERN]\n"
	      "                  [--first SEED] [--after SECONDS] [--logs DIR]\n"
	      "       hull key ID KEY... | hull type ID TEXT | hull screenshot ID FILE\n"
	      "       hull line NAME [--wait SECONDS]\n"
	      "       hull can NAME [--listen | --wait SECONDS | --join INTERFACE]\n"
	      "       hull board ls POOL | hull board fix NAME\n"
	      "       hull vagrant box add NAME FILE\n"
	      "       hull setup windows [--index N] [--user NAME] [--virtualbox] [--screen] [--drivers VIRTIO-WIN.iso]\n"
	      "                          ISO DIR\n"
	      "       hull setup freedos [--size MB] [--packages IMAGE] BOOT DIR\n"
	      "       hull setup reactos [--size MB] [--screen] ISO DIR\n"
	      "       hull setup msdos [--size MB] FLOPPY DIR\n"
	      "       hull setup macos [--size GB] --osk FILE VERSION DIR\n"
	      "       hull up [-f COMPOSE-FILE] [--backend B] [--profile P]... [-d] [--exit-code-from NAME]\n"
	      "               [--abort-on-container-exit] [NAME] | hull down [-f COMPOSE-FILE]\n"
	      "       hull core\n"
	      "       hull engines | hull doctor\n"
	      "       hull -H ssh://[USER@]HOST[:PORT][/DIR] COMMAND ...\n"
	      "       hull -H fuzznet://HOST[/DIR] COMMAND ...\n"
	      "       hull --version\n", out);
}

/* The commit, where the build that made this one wrote it: fmake's does
 * not, and says so. */
/* Which hull made a tree, as A.5's builder records it on every manifest
 * hull writes, a commit's as well as a build's and a pull's: so that a
 * stored image says, as long as it lasts, which hull it was made by. The
 * version alone, no commit going into the program: `git log -- VERSION`
 * says which commit a number is. */
#define HULL_BUILDER "hull " HULL_VERSION

/* The first line is what scripts read, so it keeps its shape. */
static void version(void)
{
	printf("hull %s\n", HULL_VERSION);
	printf("Copyright (C) 2026 Nabeel Sowan <nabeel@vibes.se>\n");
}

/* The kernel's name for the host's arch, in the spec's spelling. */
static const char *host_arch(void)
{
	static struct utsname host;

	if (uname(&host) != 0)
		return NULL;
	if (strcmp(host.machine, "x86_64") == 0)
		return "amd64";
	if (strcmp(host.machine, "aarch64") == 0)
		return "arm64";
	return host.machine;
}

static const char *outcome_name(hull_outcome outcome)
{
	switch (outcome) {
	case HULL_OUTCOME_NATIVE:   return "native";
	case HULL_OUTCOME_EMULATED: return "emulated";
	case HULL_OUTCOME_ACCEPTED: return "accepted";
	case HULL_OUTCOME_REJECTED: return "rejected";
	case HULL_OUTCOME_IGNORED:  return "ignored";
	}
	return "unknown";
}

static void print_resolution(void *context, const hull_resolution *resolution)
{
	report  *r = context;
	uint32_t line;
	uint32_t column;

	if (resolution->outcome == HULL_OUTCOME_REJECTED)
		r->rejected++;
	if (resolution->outcome == HULL_OUTCOME_REJECTED && resolution->token != NULL &&
	    strncmp(resolution->token, "root:", 5u) == 0) {
		size_t at = strlen(r->root_fields);

		r->root_rejected++;
		snprintf(r->root_token, sizeof r->root_token, "%s", resolution->token);
		snprintf(r->root_fields + at, sizeof r->root_fields - at, " %s", resolution->id);
	}
	if (resolution->outcome == HULL_OUTCOME_NATIVE && !r->options->explain)
		return;
	hull_sexpr_locate(&r->spec->doc, resolution->offset, &line, &column);
	fprintf(r->options->stream, "%s:%u:%u: %s on %s (%s): %s: %s", r->options->file, line,
	        column, r->machine, r->choice->engine->caps->engine_name, r->choice->class_name,
	        resolution->id, outcome_name(resolution->outcome));
	if (resolution->note != NULL)
		fprintf(r->options->stream, ": %s", resolution->note);
	if (resolution->outcome == HULL_OUTCOME_REJECTED && resolution->token != NULL &&
	    strcmp(resolution->token, HULL_MATRIX_ROOT_SELF) == 0)
		fprintf(r->options->stream, " (hull run as root honours it)");
	else if (resolution->outcome == HULL_OUTCOME_REJECTED && resolution->token != NULL)
		fprintf(r->options->stream, " (--accept %s honours it)", resolution->token);
	fprintf(r->options->stream, "\n");
}

/* Whether a root acceptance was given and this machine's is not it: its
 * plan changed since, or another's was given. Said loudly, with the hash
 * to accept now and the line of the host's listing that would grant it,
 * for status 77 (section 7). */
static int root_changed(const report *r)
{
	const struct passwd *who = getpwuid(getuid());
	int                  given = 0;

	for (unsigned i = 0u; r->options->tokens[i] != NULL; i++)
		given |= strncmp(r->options->tokens[i], "root:", 5u) == 0;
	if (!given || r->root_rejected == 0u)
		return 0;
	fprintf(stderr, "%s: %s on %s (%s): root mode was accepted for another plan: this one is "
	        "--accept %s, and /etc/hull/root.conf lists it as:\n%s %s%s\n", r->options->file,
	        r->machine, r->choice->engine->caps->engine_name, r->choice->class_name,
	        r->root_token, who != NULL ? who->pw_name : "USER", r->root_token + 5,
	        r->root_fields);
	return 1;
}

/* Root mode is offered only for a field every rootless engine on the host
 * refuses (section 7): where one honours a field the plan has root mode
 * honour, that engine's name, said, and the field into `*field`; NULL
 * where none does. */
static const char *rootless_honours(const hull_registry *registry, const hull_plan *plan,
                                    const char **field)
{
	for (unsigned f = 0u; f < plan->root_count; f++) {
		const hull_engine *rootless = hull_registry_rootless(registry, plan->root_fields[f]);

		if (rootless != NULL) {
			*field = plan->root_fields[f];
			return rootless->caps->engine_name;
		}
	}
	return NULL;
}

/* Read all of `path`, or say why not. */
static uint8_t *read_file(const char *path, size_t *length)
{
	FILE    *file = fopen(path, "rb");
	uint8_t *data;

	if (file == NULL) {
		perror(path);
		return NULL;
	}
	data = malloc(MAX_FILE);
	if (data == NULL) {
		fprintf(stderr, "hull: out of memory\n");
		fclose(file);
		return NULL;
	}
	*length = fread(data, 1u, MAX_FILE, file);
	if (ferror(file) || !feof(file)) {
		fprintf(stderr, "%s: unreadable, or larger than %u bytes\n", path, MAX_FILE);
		fclose(file);
		free(data);
		return NULL;
	}
	fclose(file);
	return data;
}

/* A spec's text: the file at `path`, or where it is a compose file, the
 * (machines ...) form section 9's compose dialect translates it to, or
 * where it is a .vmx or .vbox, the (machine ...) form section 3.13's
 * Attach reads it as, in a buffer of MAX_FILE as read_file()'s is. What
 * it leaves out is said on stderr, once in a process however often the
 * file is read. */
static uint8_t *spec_text(const char *path, size_t *length)
{
	static int said;
	uint8_t   *data;
	char      *text;
	size_t     n;

	if (!hull_import_is_compose(path) && !hull_vagrant_is_file(path) &&
	    !hull_vmconf_is_file(path))
		return read_file(path, length);
	text = hull_vagrant_is_file(path) ? hull_vagrant_form(path, said ? NULL : stderr) :
	       hull_vmconf_is_file(path) ? hull_vmconf_form(path, said ? NULL : stderr) :
	       hull_import_compose(path, said ? NULL : stderr);
	said = 1;
	if (text == NULL)
		return NULL;
	n = strlen(text);
	if (n > MAX_FILE || (data = malloc(MAX_FILE)) == NULL) {
		fprintf(stderr, "%s: its translation is too large\n", path);
		free(text);
		return NULL;
	}
	memcpy(data, text, n);
	free(text);
	*length = n;
	return data;
}

/* The compose file `hull up` runs, in the working directory, in the order
 * the Compose specification looks for one; NULL where there is none. */
static const char *compose_file(void)
{
	static const char *const names[] = {
		"compose.yaml", "compose.yml", "docker-compose.yaml", "docker-compose.yml", "Vagrantfile"
	};

	for (size_t i = 0u; i < sizeof names / sizeof names[0]; i++)
		if (access(names[i], F_OK) == 0)
			return names[i];
	return NULL;
}

/* --- a source the store holds --------------------------------------------- */

/* One rewrite of the file's text: the bytes from `at`, `cut` of them,
 * become `text`, which is malloc'd. */
typedef struct rewrite {
	uint32_t at;
	uint32_t cut;
	char    *text;
} rewrite;

#define MAX_REWRITES 256u

/* Text built up; `failed` once memory ran out. */
typedef struct text_buf {
	char  *data;
	size_t length;
	size_t cap;
	int    failed;
} text_buf;

static void add_bytes(text_buf *t, const void *bytes, size_t n)
{
	if (t->failed)
		return;
	if (t->length + n + 1u > t->cap) {
		size_t want = (t->length + n + 1u) * 2u + 64u;
		char  *grown = realloc(t->data, want);

		if (grown == NULL) {
			t->failed = 1;
			return;
		}
		t->data = grown;
		t->cap = want;
	}
	memcpy(t->data + t->length, bytes, n);
	t->length += n;
	t->data[t->length] = '\0';
}

static void add_text(text_buf *t, const char *text)
{
	add_bytes(t, text, strlen(text));
}

/* Back to `length`, as it was before what is taken back. */
static void cut_text(text_buf *t, size_t length)
{
	t->length = length;
	if (t->data != NULL)
		t->data[length] = '\0';
}

/* `bytes` as a hull.conf string: 0, or -1 for bytes a string cannot hold,
 * a control byte other than a newline or a tab. */
static int add_quoted(text_buf *t, const uint8_t *bytes, size_t n)
{
	add_text(t, "\"");
	for (size_t i = 0u; i < n; i++) {
		if (bytes[i] == '"' || bytes[i] == '\\') {
			char escaped[2] = { '\\', (char)bytes[i] };

			add_bytes(t, escaped, 2u);
		} else if (bytes[i] == '\n') {
			add_text(t, "\\n");
		} else if (bytes[i] == '\t') {
			add_text(t, "\\t");
		} else if (bytes[i] < 0x20u || bytes[i] == 0x7fu) {
			return -1;
		} else {
			add_bytes(t, bytes + i, 1u);
		}
	}
	add_text(t, "\"");
	return 0;
}

/* A name a hull.conf key can be as it stands. */
static int is_key(const uint8_t *bytes, size_t n)
{
	if (n == 0u)
		return 0;
	for (size_t i = 0u; i < n; i++)
		if (!((bytes[i] >= 'a' && bytes[i] <= 'z') || (bytes[i] >= 'A' && bytes[i] <= 'Z') ||
		      (bytes[i] >= '0' && bytes[i] <= '9') || bytes[i] == '_' || bytes[i] == '.' ||
		      bytes[i] == '-'))
			return 0;
	return 1;
}

/* `(key ...)` in a canonical record. */
static int record_find(const hull_sexpr_doc *doc, const hull_sexpr_form *record, const char *key,
                       hull_sexpr_form *found)
{
	hull_sexpr_form item;
	hull_sexpr_form name;
	int             more;

	hull_sexpr_child(doc, record, &item);
	for (more = hull_sexpr_next(doc, &item, &item); more; more = hull_sexpr_next(doc, &item, &item))
		if (item.kind == HULL_SEXPR_LIST && hull_sexpr_child(doc, &item, &name) &&
		    hull_sexpr_is(doc, &name, key)) {
			*found = item;
			return 1;
		}
	return 0;
}

/* Each word of `(key word ...)` in the runtime, quoted onto `t`. */
static int add_words(text_buf *t, const hull_sexpr_doc *doc, const hull_sexpr_form *runtime,
                     const char *key, int *any)
{
	hull_sexpr_form list;
	hull_sexpr_form word;
	int             more;

	if (!record_find(doc, runtime, key, &list))
		return 0;
	hull_sexpr_child(doc, &list, &word);
	for (more = hull_sexpr_next(doc, &word, &word); more; more = hull_sexpr_next(doc, &word, &word)) {
		add_text(t, " ");
		if (add_quoted(t, doc->data + word.content, word.content_length) != 0)
			return -1;
		*any = 1;
	}
	return 0;
}

static int add_rewrite(rewrite *rewrites, unsigned *count, uint32_t at, uint32_t cut, text_buf *t)
{
	if (*count >= MAX_REWRITES || t->failed) {
		free(t->data);
		return -1;
	}
	rewrites[*count] = (rewrite){ at, cut, t->data };
	(*count)++;
	*t = (text_buf){ 0 };
	return 0;
}

/*
 * A.4's defaults, from a stored tree's manifest, written where the machine
 * says nothing of its own: its command, the entrypoint and then the
 * command, as docker runs them; its workdir; and each env name it does not
 * set, so that its own win, as J.1 says the machine's env is merged over
 * the manifest's. The image's user is said and not taken, since J.1 has
 * no key to take it into; its ports and volumes are advisory.
 */
static int runtime_defaults(const char *file, const char *name, const hull_spec *spec,
                            const hull_sexpr_form *machine, const uint8_t *runtime_bytes,
                            size_t runtime_length, rewrite *rewrites, unsigned *count)
{
	hull_sexpr_doc  doc;
	hull_sexpr_form runtime;
	hull_sexpr_form found;
	hull_sexpr_form env;
	text_buf        at_end = { 0 };
	text_buf        into_env = { 0 };
	int             has_env = hull_spec_find(spec, machine, "env", &env);
	int             any = 0;

	if (hull_sexpr_open(&doc, runtime_bytes, runtime_length, HULL_SEXPR_CANONICAL, NULL) !=
	        HULL_SEXPR_OK ||
	    !hull_sexpr_first(&doc, &runtime))
		return 0;
	if (!hull_spec_find(spec, machine, "command", &found)) {
		text_buf        words = { 0 };
		hull_sexpr_form given;
		int             arguments = hull_spec_find(spec, machine, "arguments", &given);

		/* (arguments ...) in place of the image's own, as docker run's are. */
		if (add_words(&words, &doc, &runtime, "entrypoint", &any) != 0 ||
		    (!arguments && add_words(&words, &doc, &runtime, "cmd", &any) != 0)) {
			fprintf(stderr, "%s: %s: its command holds what a hull.conf string cannot\n", file,
			        name);
			free(words.data);
			return -1;
		}
		if (any && arguments) {
			hull_sexpr_form key;
			text_buf        command = { 0 };

			hull_sexpr_child(&spec->doc, &given, &key);
			add_text(&command, "command");
			add_bytes(&command, words.data, words.length);
			if (add_rewrite(rewrites, count, key.offset, key.extent, &command) != 0) {
				free(words.data);
				return -1;
			}
		} else if (any) {
			add_text(&at_end, " (command");
			add_bytes(&at_end, words.data, words.length);
			add_text(&at_end, ")");
		}
		free(words.data);
	}
	if (!hull_spec_find(spec, machine, "workdir", &found) &&
	    record_find(&doc, &runtime, "workdir", &found)) {
		hull_sexpr_form head;
		hull_sexpr_form path;

		hull_sexpr_child(&doc, &found, &head);
		hull_sexpr_next(&doc, &head, &path);
		add_text(&at_end, " (workdir ");
		if (add_quoted(&at_end, doc.data + path.content, path.content_length) != 0) {
			free(at_end.data);
			return -1;
		}
		add_text(&at_end, ")");
	}
	if (record_find(&doc, &runtime, "env", &found)) {
		hull_sexpr_form pair;
		text_buf       *to = has_env ? &into_env : &at_end;
		size_t          before_env = at_end.length;
		int             more;
		int             added = 0;

		if (!has_env)
			add_text(&at_end, " (env");
		hull_sexpr_child(&doc, &found, &pair);
		for (more = hull_sexpr_next(&doc, &pair, &pair); more;
		     more = hull_sexpr_next(&doc, &pair, &pair)) {
			hull_sexpr_form key;
			hull_sexpr_form value;
			hull_sexpr_form mine;
			char            text[256];
			size_t          before = to->length;

			hull_sexpr_child(&doc, &pair, &key);
			hull_sexpr_next(&doc, &key, &value);
			if (!is_key(doc.data + key.content, key.content_length) ||
			    key.content_length >= sizeof text) {
				fprintf(stderr, "%s: %s: its env %.*s is not a name hull.conf takes, left out\n",
				        file, name, (int)key.content_length,
				        (const char *)doc.data + key.content);
				continue;
			}
			memcpy(text, doc.data + key.content, key.content_length);
			text[key.content_length] = '\0';
			if (has_env && hull_spec_find(spec, &env, text, &mine))
				continue;  /* the machine's own */
			add_text(to, " (");
			add_text(to, text);
			add_text(to, " ");
			if (add_quoted(to, doc.data + value.content, value.content_length) != 0) {
				fprintf(stderr, "%s: %s: its env %s holds what a hull.conf string cannot, "
				        "left out\n", file, name, text);
				cut_text(to, before);
				continue;
			}
			add_text(to, ")");
			added = 1;
		}
		if (!has_env && !added)
			cut_text(&at_end, before_env);
		else if (!has_env)
			add_text(&at_end, ")");
	}
	/* And a stop as the image asks, SIGTERM being what one is anyway. */
	if (!hull_spec_find(spec, machine, "stop_signal", &found) &&
	    record_find(&doc, &runtime, "stop_signal", &found)) {
		hull_sexpr_form head;
		hull_sexpr_form signal_name;

		hull_sexpr_child(&doc, &found, &head);
		hull_sexpr_next(&doc, &head, &signal_name);
		if (!hull_sexpr_is(&doc, &signal_name, "SIGTERM") &&
		    !hull_sexpr_is(&doc, &signal_name, "TERM") &&
		    signal_name.content_length < 40u) {
			char text[64];

			snprintf(text, sizeof text, " (stop_signal \"%.*s\")",
			         (int)signal_name.content_length, (const char *)doc.data + signal_name.content);
			add_text(&at_end, text);
		}
	}
	if (record_find(&doc, &runtime, "user", &found)) {
		hull_sexpr_form head;
		hull_sexpr_form user;
		hull_sexpr_form mine;
		int             has_user = hull_spec_find(spec, machine, "user", &mine);

		hull_sexpr_child(&doc, &found, &head);
		hull_sexpr_next(&doc, &head, &user);
		/* As docker runs it, where the machine says nothing of its own. */
		if (!hull_sexpr_is(&doc, &user, "root") && !hull_sexpr_is(&doc, &user, "0") &&
		    !hull_sexpr_is(&doc, &user, "0:0") && !has_user) {
			/* Whatever its length: one left out would run as root. */
			add_text(&at_end, " (user ");
			if (add_quoted(&at_end, doc.data + user.content, user.content_length) != 0) {
				fprintf(stderr, "%s: its image's user is not one a file can name\n", file);
				return -1;
			}
			add_text(&at_end, ")");
		}
	}
	if (into_env.length > 0u &&
	    add_rewrite(rewrites, count, env.offset + env.extent - 1u, 0u, &into_env) != 0)
		return -1;
	free(into_env.data);
	if (at_end.length > 0u &&
	    add_rewrite(rewrites, count, machine->offset + machine->extent - 1u, 0u, &at_end) != 0)
		return -1;
	free(at_end.data);
	return 0;
}

static int rewrite_order(const void *a, const void *b)
{
	uint32_t at = ((const rewrite *)a)->at;
	uint32_t bt = ((const rewrite *)b)->at;

	return at < bt ? 1 : at > bt ? -1 : 0;
}

/* The rewrites made in `data`, a buffer of read_file's, and freed; with
 * `drop` only freed. */
static int apply_rewrites(const char *file, uint8_t *data, size_t *length, rewrite *rewrites,
                          unsigned count, int drop)
{
	int result = 0;

	/* Last first, so that each rewrite's offset is still the file's. */
	qsort(rewrites, count, sizeof rewrites[0], rewrite_order);
	for (unsigned i = 0u; i < count; i++) {
		size_t added = strlen(rewrites[i].text);
		size_t tail  = *length - rewrites[i].at - rewrites[i].cut;

		if (!drop && result == 0 && *length - rewrites[i].cut + added > MAX_FILE) {
			fprintf(stderr, "%s: larger than %u bytes once its stored sources are named\n",
			        file, MAX_FILE);
			result = -1;
		}
		if (!drop && result == 0) {
			memmove(data + rewrites[i].at + added, data + rewrites[i].at + rewrites[i].cut, tail);
			memcpy(data + rewrites[i].at, rewrites[i].text, added);
			*length = *length - rewrites[i].cut + added;
		}
		free(rewrites[i].text);
	}
	return result;
}

/*
 * A machine whose source is a bare ref the store holds runs that tree, as
 * J.1 says a bare string is an image ref in the store or a registry: its
 * source becomes a dir source on the tree's checkout, under an overlay
 * where it says no (mutable ...), so that every engine taking a dir source
 * runs it and none writes the checkout, and the tree's A.4 defaults fill
 * what the machine leaves out. It is written into the file's text, which
 * `data` holds in MAX_FILE bytes, before anything reads it as a spec, so
 * the registry, the matrix and the plan all judge what the engine is
 * given, and a plan shows it. A ref the store does not hold is left alone,
 * an image ref for docker. With `create` the checkout is made, as a run
 * needs; a plan only names it. Returns 0, or -1 having said why.
 */
static int open_store(hull_store *store, int create);

/* The tarball `given` names, relative to the file `file` where it is not
 * absolute, committed to the store as `tar/` and the first 32 hex digits
 * of its bytes' sha256, its arch the machine's or the host's; that ref
 * into `ref`. 0, or -1 having said why. */
static int tar_ref(const char *file, const hull_spec *spec, const hull_sexpr_form *machine,
                   const char *given, char *ref, size_t cap)
{
	char            path[4400];
	char            arch[64];
	char            why[4400] = "";
	uint8_t         chunk[65536];
	uint8_t         digest[32];
	char            hex[65];
	hull_sha256     h;
	hull_sexpr_form entry;
	hull_sexpr_form head;
	hull_sexpr_form value;
	hull_store      store;
	hull_commit     made;
	ssize_t         n;
	int             fd;
	int             status;

	if (given[0] == '/') {
		snprintf(path, sizeof path, "%s", given);
	} else {
		const char *slash = strrchr(file, '/');

		snprintf(path, sizeof path, "%.*s%s", slash != NULL ? (int)(slash - file + 1) : 0, file,
		         given);
	}
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0) {
		fprintf(stderr, "%s: tar:%s: %s\n", file, given, strerror(errno));
		return -1;
	}
	hull_sha256_init(&h);
	while ((n = read(fd, chunk, sizeof chunk)) > 0)
		hull_sha256_update(&h, chunk, (size_t)n);
	hull_sha256_final(&h, digest);
	hull_sha256_hex(digest, hex);
	snprintf(ref, cap, "tar/%.32s", hex);
	snprintf(arch, sizeof arch, "%s", host_arch());
	if (hull_spec_find(spec, machine, "arch", &entry) && hull_sexpr_child(&spec->doc, &entry, &head) &&
	    hull_sexpr_next(&spec->doc, &head, &value) && value.content_length < sizeof arch &&
	    !hull_sexpr_is(&spec->doc, &value, "host")) {
		memcpy(arch, spec->doc.data + value.content, value.content_length);
		arch[value.content_length] = '\0';
	}
	if (n < 0 || lseek(fd, 0, SEEK_SET) != 0 || (status = open_store(&store, 1)) != 0) {
		fprintf(stderr, "%s: tar:%s: it cannot be read again for the store\n", file, given);
		close(fd);
		return -1;
	}
	{
		hull_commit_extra extra = { 0 };
		char              provenance[200];

		snprintf(provenance, sizeof provenance, "(10:provenance(7:builder%zu:%s))",
		         strlen(HULL_BUILDER), HULL_BUILDER);
		extra.provenance = (const uint8_t *)provenance;
		extra.provenance_length = strlen(provenance);
		status = hull_store_commit_tar(&store, fd, arch, ref, NULL, &extra, &made, why,
		                               sizeof why);
	}
	hull_store_close(&store);
	close(fd);
	if (status != 0) {
		fprintf(stderr, "%s: tar:%s: %s\n", file, given, why);
		return -1;
	}
	return 0;
}

/* The pack `given` names, relative to the file `file` where it is not
 * absolute, read into the store and named `pack/` and its manifest hash's
 * first 32 hex digits; that ref into `ref`. 0, or -1 having said why. */
static int pack_ref(const char *file, const char *given, char *ref, size_t cap)
{
	char       path[4400];
	char       hex[65];
	char       why[4400] = "";
	hull_store store;
	int        fd;
	int        held;
	int        status;

	if (given[0] == '/') {
		snprintf(path, sizeof path, "%s", given);
	} else {
		const char *slash = strrchr(file, '/');

		snprintf(path, sizeof path, "%.*s%s", slash != NULL ? (int)(slash - file + 1) : 0, file,
		         given);
	}
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0) {
		fprintf(stderr, "%s: pack:%s: %s\n", file, given, strerror(errno));
		return -1;
	}
	if (open_store(&store, 1) != 0) {
		close(fd);
		return -1;
	}
	/* Held to the tag, which is the first ref a gc keeps the tree by. */
	held = hull_store_hold(&store, why, sizeof why);
	status = held < 0 ? -1 : hull_store_unpack(&store, fd, NULL, hex, why, sizeof why);
	close(fd);
	if (status == 0) {
		char from[80];

		snprintf(ref, cap, "pack/%.32s", hex);
		snprintf(from, sizeof from, "sha256:%s", hex);
		status = hull_store_tag(&store, from, ref, hex, why, sizeof why);
	}
	if (held >= 0)
		close(held);
	hull_store_close(&store);
	if (status != 0) {
		fprintf(stderr, "%s: pack:%s: %s\n", file, given, why);
		return -1;
	}
	return 0;
}

/* Whether the machine asks `(security (readonly_root true))`. */
static int readonly_root(const hull_spec *spec, const hull_sexpr_form *machine)
{
	hull_sexpr_form security;
	hull_sexpr_form item;
	hull_sexpr_form head;
	hull_sexpr_form value;

	if (!hull_spec_find(spec, machine, "security", &security) ||
	    !hull_sexpr_child(&spec->doc, &security, &item))
		return 0;
	do {
		if (item.kind == HULL_SEXPR_LIST && hull_sexpr_child(&spec->doc, &item, &head) &&
		    hull_sexpr_is(&spec->doc, &head, "readonly_root") &&
		    hull_sexpr_next(&spec->doc, &head, &value) && hull_sexpr_is(&spec->doc, &value, "true"))
			return 1;
	} while (hull_sexpr_next(&spec->doc, &item, &item));
	return 0;
}

/* Whether a stored source on this machine is mounted as a composefs image
 * rather than checked out (section 3.2): where every backend it may run
 * on is the qemu engine's, vm or emu, whose guest mounts the image as
 * root, and it names nothing a composefs root refuses -- layers, an
 * upper, an export, the image's own kernel. The backends are the
 * command's where it names any, else the machine's own. 0 for a checkout;
 * 1 where chroot's FUSE serves it alone; 2 where a backend is qemu's,
 * whose guest a verity machine gives an objects disk. */
static int composefs_machine(const hull_spec *spec, const hull_sexpr_form *machine,
                             const char *const *backends, unsigned backend_count)
{
	static const char *const refused[] = { "layers", "upper", "export", NULL };
	hull_sexpr_form          entry;
	hull_sexpr_form          head;
	hull_sexpr_form          value;
	const char              *given[1];
	char                     own[32] = "";
	int                      any_qemu = 0;

	for (unsigned i = 0u; refused[i] != NULL; i++)
		if (hull_spec_find(spec, machine, refused[i], &entry))
			return 0;
	/* (projection block) builds the root's image from the checkout and
	 * its owners, which a composefs root is not: netcfgd's (sleep true)
	 * machine of a stored image was refused for it (cc-inbox, 2026-11-11). */
	if (hull_spec_find(spec, machine, "projection", &entry) &&
	    hull_sexpr_child(&spec->doc, &entry, &head) && hull_sexpr_next(&spec->doc, &head, &value) &&
	    hull_sexpr_is(&spec->doc, &value, "block"))
		return 0;
	if (hull_spec_find(spec, machine, "tuning", &entry)) {
		hull_sexpr_form vm;
		hull_sexpr_form item;

		hull_sexpr_child(&spec->doc, &entry, &item);
		for (int more = hull_sexpr_next(&spec->doc, &item, &item); more;
		     more = hull_sexpr_next(&spec->doc, &item, &item))
			if (hull_sexpr_child(&spec->doc, &item, &vm) && hull_sexpr_is(&spec->doc, &vm, "vm") &&
			    memmem(spec->doc.data + item.offset, item.extent, "image", 5u) != NULL)
				return 0;
	}
	if (backend_count == 0u) {
		/* No backend named: ns's, chroot's. */
		if (!hull_spec_find(spec, machine, "backend", &entry)) {
			snprintf(own, sizeof own, "ns");
		} else if (!hull_sexpr_child(&spec->doc, &entry, &head) ||
		           !hull_sexpr_next(&spec->doc, &head, &value) ||
		           value.content_length >= sizeof own) {
			return 0;
		} else {
			memcpy(own, spec->doc.data + value.content, value.content_length);
		}
		given[0] = own;
		backends = given;
		backend_count = 1u;
	}
	for (unsigned i = 0u; i < backend_count; i++) {
		int qemu = strcmp(backends[i], "vm") == 0 || strcmp(backends[i], "emu") == 0 ||
		           strcmp(backends[i], "qemu") == 0;
		int chroot = strcmp(backends[i], "ns") == 0 || strcmp(backends[i], "chroot") == 0;

		/* chroot serves the tree by FUSE (engine/storefs.c), as the
		 * holder chose 2026-11-12 over a helper with root: where the
		 * user may open /dev/fuse, under an overlay; else its checkout. */
		if (chroot && (access("/dev/fuse", R_OK | W_OK) != 0 || readonly_root(spec, machine)))
			return 0;
		if (!qemu && !chroot)
			return 0;
		any_qemu = any_qemu || qemu;
	}
	return any_qemu ? 2 : 1;
}

/*
 * A pack: source of a machine only chroot runs (composefs_machine() 1):
 * served by FUSE from the pack itself (engine/storefs.c), nothing read
 * into the store, its source rewritten to the pack's absolute path, under
 * an overlay, with its manifest's arch and runtime defaults as a stored
 * tree's are given. 0 done; 1 where the pack is to be read into the store
 * instead, one against a base; -1 having said why.
 */
static int pack_direct(const char *file, const hull_spec *spec, const hull_sexpr_form *machine,
                       const char *given, const hull_sexpr_form *entry,
                       const hull_sexpr_form *value, rewrite *rewrites, unsigned *count)
{
	char            path[4400];
	char            absolute[PATH_MAX];
	char            tree_arch[64];
	char            asked[64] = "";
	char            why[4400] = "";
	uint8_t        *runtime = NULL;
	size_t          runtime_length = 0u;
	unsigned        version = 0u;
	text_buf        source = { 0 };
	hull_sexpr_form found;
	hull_sexpr_form head;
	hull_sexpr_form word;
	int             fd;
	int             status;

	if (given[0] == '/') {
		snprintf(path, sizeof path, "%s", given);
	} else {
		const char *slash = strrchr(file, '/');

		snprintf(path, sizeof path, "%.*s%s", slash != NULL ? (int)(slash - file + 1) : 0, file,
		         given);
	}
	if (realpath(path, absolute) == NULL || (fd = open(absolute, O_RDONLY | O_CLOEXEC)) < 0) {
		fprintf(stderr, "%s: pack:%s: %s\n", file, given, strerror(errno));
		return -1;
	}
	status = hull_pack_describe(fd, &version, tree_arch, &runtime, &runtime_length, why,
	                            sizeof why);
	close(fd);
	if (status != 0) {
		fprintf(stderr, "%s: pack:%s: %s\n", file, given, why);
		return -1;
	}
	if (version != 1u) {
		free(runtime);
		return 1;
	}
	if (strpbrk(absolute, "\"\\") != NULL) {
		free(runtime);
		fprintf(stderr, "%s: pack:%s: its path cannot be written as a source\n", file, given);
		return -1;
	}
	if (hull_spec_find(spec, machine, "mutable", &found) &&
	    hull_sexpr_child(&spec->doc, &found, &head) && hull_sexpr_next(&spec->doc, &head, &word) &&
	    hull_sexpr_is(&spec->doc, &word, "direct")) {
		free(runtime);
		fprintf(stderr, "%s: pack:%s is a tree nothing writes: (mutable direct) needs a dir "
		        "source\n", file, given);
		return -1;
	}
	add_text(&source, "\"pack:");
	add_text(&source, absolute);
	add_text(&source, "\")");
	if (!hull_spec_find(spec, machine, "mutable", &found))
		add_text(&source, " (mutable overlay)");
	/* A tree of a foreign arch is run as one, as a stored tree is. */
	if (hull_spec_find(spec, machine, "arch", &found) &&
	    hull_sexpr_child(&spec->doc, &found, &head) && hull_sexpr_next(&spec->doc, &head, &word) &&
	    word.content_length < sizeof asked) {
		memcpy(asked, spec->doc.data + word.content, word.content_length);
		asked[word.content_length] = '\0';
		if (strcmp(asked, "host") == 0)
			snprintf(asked, sizeof asked, "%s", host_arch());
	}
	if (strcmp(tree_arch, "none") != 0 && asked[0] != '\0' && strcmp(asked, tree_arch) != 0) {
		free(runtime);
		fprintf(stderr, "%s: pack:%s is a tree of %s, and the machine says (arch %s)\n", file,
		        given, tree_arch, asked);
		return -1;
	}
	if (strcmp(tree_arch, "none") != 0 && asked[0] == '\0' && strcmp(tree_arch, host_arch()) != 0) {
		add_text(&source, " (arch ");
		add_text(&source, tree_arch);
		add_text(&source, ")");
	}
	if (add_rewrite(rewrites, count, value->offset, entry->offset + entry->extent - value->offset,
	                &source) != 0) {
		free(runtime);
		fprintf(stderr, "%s: too many machines on stored trees\n", file);
		return -1;
	}
	status = runtime != NULL ? runtime_defaults(file, given, spec, machine, runtime,
	                                            runtime_length, rewrites, count) : 0;
	free(runtime);
	return status != 0 ? -1 : 0;
}

/* A key's first value in a record of the user's file, as text, or NULL. */
static char *spec_text_of(const hull_spec *spec, const hull_sexpr_form *record, const char *key)
{
	hull_sexpr_form found;
	hull_sexpr_form head;
	hull_sexpr_form value;

	char           *text;

	if (!hull_spec_find(spec, record, key, &found) ||
	    !hull_sexpr_child(&spec->doc, &found, &head) || !hull_sexpr_next(&spec->doc, &head, &value) ||
	    value.content_length == 0u ||
	    memchr(spec->doc.data + value.content, '\0', value.content_length) != NULL ||
	    (text = malloc(value.content_length + 1u)) == NULL)
		return NULL;
	memcpy(text, spec->doc.data + value.content, value.content_length);
	text[value.content_length] = '\0';
	return text;
}

/* Whether a directory is another user's, whose uid only a machine of the
 * caller's gives, one of its subordinate range: a machine chowned it. */
static int volume_taken(const char *path)
{
	struct stat st;

	return stat(path, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid != getuid() && st.st_uid != 0u;
}

/* What fills a volume given the owners it has in the image, `under` the path
 * there, so that a service run as a user of the image's own, a database's
 * `user: postgres`, can write in it: in a user namespace with the user's
 * subordinate ids, as a machine's is. Without a range of them it stays the
 * user's, a machine's root, as everything of a tree on disk is. */
static void own_volume(hull_store *store, const char *name, const char *under, const char *path)
{
	hull_owner *owners = NULL;
	size_t      count = 0u;
	size_t      kept = 0u;
	size_t      length = strlen(under);
	char        why[512];
	char        answer = 0;
	int         ready[2];
	int         decide[2];
	int         list;
	pid_t       pid;

	if (hull_store_given(store, name, &owners, &count, why, sizeof why) != 0)
		return;
	for (size_t i = 0u; i < count; i++) {
		hull_owner row = owners[i];

		if (strncmp(row.path, under, length) != 0 || (row.path[length] != '/' && row.path[length] != '\0'))
			continue;
		memmove(row.path, row.path + length, strlen(row.path + length) + 1u);
		owners[i] = owners[kept];
		owners[kept++] = row;
	}
	list = memfd_create("owners", MFD_CLOEXEC);
	if (kept == 0u || list < 0 || hull_owners_write(list, owners, kept) != 0 || lseek(list, 0, SEEK_SET) != 0 ||
	    pipe2(ready, O_CLOEXEC) != 0) {
		if (list >= 0)
			close(list);
		hull_owners_free(owners, count);
		return;
	}
	hull_owners_free(owners, count);
	if (pipe2(decide, O_CLOEXEC) != 0) {
		close(list), close(ready[0]), close(ready[1]);
		return;
	}
	if ((pid = fork()) == 0) {
		close(ready[0]), close(decide[1]);
		if (unshare(CLONE_NEWUSER) != 0 || write(ready[1], "r", 1u) != 1 || read(decide[0], &answer, 1u) != 1 ||
		    answer != 'M' || setresgid(0, 0, 0) != 0 || setresuid(0, 0, 0) != 0)
			_exit(1);
		_exit(hull_give_owners(list, path, 2) == 0u ? 0 : 1);
	}
	close(ready[1]), close(decide[0]), close(list);
	if (pid > 0 && read(ready[0], &answer, 1u) == 1) {
		answer = hull_map_many(pid, getuid(), getgid()) ? 'M' : 'S';
		if (write(decide[1], &answer, 1u) != 1) {
			/* the child reads its end closed, and leaves things be */
		}
	}
	close(ready[0]), close(decide[1]);
	while (pid > 0 && waitpid(pid, NULL, 0) < 0 && errno == EINTR)
		;
}

static int record_text(const hull_spec *spec, const hull_sexpr_form *record, const char *key,
                       char *out, size_t cap);

/* Whether the machine's program is another user's than its root's, by its own
 * (user ...) or the image's. Its root can write in a volume as it is, and give
 * it away itself, as a database's image does; and what is in it stays the
 * user's here, to be read and changed. */
static int runs_as_other(const hull_spec *spec, const hull_sexpr_form *machine, hull_store *store, const char *name)
{
	char            user[256] = "";
	char            why[512];
	uint8_t        *runtime = NULL;
	size_t          length = 0u;
	hull_sexpr_doc  doc;
	hull_sexpr_form top;
	hull_sexpr_form found;

	if (!record_text(spec, machine, "user", user, sizeof user) &&
	    hull_store_runtime(store, name, &runtime, &length, why, sizeof why) == 0 && runtime != NULL &&
	    hull_sexpr_open(&doc, runtime, length, HULL_SEXPR_CANONICAL, NULL) == HULL_SEXPR_OK &&
	    hull_sexpr_first(&doc, &top) && record_find(&doc, &top, "user", &found)) {
		hull_sexpr_form value;

		if (hull_sexpr_child(&doc, &found, &value) && hull_sexpr_next(&doc, &value, &value) &&
		    value.content_length < sizeof user) {
			memcpy(user, doc.data + value.content, value.content_length);
			user[value.content_length] = '\0';
		}
	}
	free(runtime);
	user[strcspn(user, ":")] = '\0';
	return user[0] != '\0' && strcmp(user, "root") != 0 && strcmp(user, "0") != 0;
}

/* `path`, empty or not there, made what the tree `name` holds beneath `under`:
 * whole beside it and renamed into place, since one filled half way, by a full
 * disk or a kill, has something in it and would be taken for filled at every
 * run after. Where it cannot be renamed over, a mount or a link, or nothing
 * can be made beside it, it is filled where it is. 0, or -1 with `why`. */
static int fill_whole(hull_store *store, const char *name, const char *under, const char *path, char *why,
                      size_t cap)
{
	char        made[4500];
	uint64_t    skipped = 0u;
	struct stat is;
	int         there = lstat(path, &is) == 0;
	int         failed;

	snprintf(made, sizeof made, "%s.fill-%ld", path, (long)getpid());
	if ((!there || S_ISDIR(is.st_mode)) && mkdir(made, there ? is.st_mode & 07777u : 0700) == 0) {
		int status = hull_store_materialize_under(store, name, under, made, &skipped, why, cap);

		/* The user's own group, not one a setgid directory above gave it,
		 * which the machine's user namespace does not map: a database
		 * could then not take its directory for its own. */
		if (status == 0 && (chown(made, (uid_t)-1, getgid()) != 0 ||
		                    (there && chmod(made, is.st_mode & 07777u) != 0))) {
			snprintf(why, cap, "%s", strerror(errno));
			status = -1;
		}
		if (status == 0 && rename(made, path) == 0)
			return 0;
		failed = errno;
		hull_store_remove_tree(AT_FDCWD, made);
		if (status != 0)
			return -1;
		fprintf(stderr, "hull: volume %s cannot be renamed over (%s): filled where it is\n", path,
		        strerror(failed));
	}
	if (hull_store_materialize_under(store, name, under, path, &skipped, why, cap) != 0)
		return -1;
	if (chown(path, (uid_t)-1, getgid()) != 0) {
		snprintf(why, cap, "%s", strerror(errno));
		return -1;
	}
	return 0;
}

/*
 * Each `(volume (host H) (guest G) (fill image))` of a machine on the
 * stored tree `name`, at a run: where H is not there or empty, it is
 * first made what the tree holds beneath G, as compose fills a named
 * volume from its image the first time it is used (section 3.7); a
 * directory with anything in it is left as it is, whoever wrote it. H is
 * relative to the file. 0, or -1 having said why.
 */
static int fill_volumes(const char *file, const hull_spec *spec, const hull_sexpr_form *machine,
                        hull_store *store, const char *name)
{
	hull_sexpr_form volumes;
	hull_sexpr_form item;

	if (!hull_spec_find(spec, machine, "volumes", &volumes) ||
	    !hull_sexpr_child(&spec->doc, &volumes, &item))
		return 0;
	while (hull_sexpr_next(&spec->doc, &item, &item)) {
		hull_sexpr_form fill_entry;
		hull_sexpr_form fill_head;
		hull_sexpr_form fill_value;
		int      fill = hull_spec_find(spec, &item, "fill", &fill_entry) &&
		                hull_sexpr_child(&spec->doc, &fill_entry, &fill_head) &&
		                hull_sexpr_next(&spec->doc, &fill_head, &fill_value) &&
		                hull_sexpr_is(&spec->doc, &fill_value, "image");
		char    *host = NULL;
		char    *guest = NULL;
		char     path[4400];
		char     under[4096];
		char     why[4400] = "";
		DIR     *dir;
		int      empty = 1;

		if (!fill || (host = spec_text_of(spec, &item, "host")) == NULL ||
		    (guest = spec_text_of(spec, &item, "guest")) == NULL) {
			free(host);
			free(guest);
			continue;
		}
		if (host[0] == '/') {
			snprintf(path, sizeof path, "%s", host);
		} else {
			const char *slash = strrchr(file, '/');

			snprintf(path, sizeof path, "%.*s%s", slash != NULL ? (int)(slash - file + 1) : 0,
			         file, host);
		}
		while (strlen(path) > 1u && path[strlen(path) - 1u] == '/')
			path[strlen(path) - 1u] = '\0';
		snprintf(under, sizeof under, "%s", guest + strspn(guest, "/"));
		while (under[0] != '\0' && under[strlen(under) - 1u] == '/')
			under[strlen(under) - 1u] = '\0';
		free(host);
		free(guest);
		if ((dir = opendir(path)) != NULL) {
			struct dirent *entry;

			while ((entry = readdir(dir)) != NULL && empty)
				empty = strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0;
			closedir(dir);
		} else if (errno == EACCES && volume_taken(path)) {
			/* A machine's own user has it, as a database's does its data
			 * after the first run, mode 0700: what is there is its. */
			empty = 0;
		} else if (errno != ENOENT) {
			fprintf(stderr, "%s: volume %s: %s\n", file, path, strerror(errno));
			return -1;
		}
		if (!empty)
			continue;
		/* Its parents made as compose makes a named volume's place. */
		for (char *slash = strchr(path + 1, '/'); slash != NULL; slash = strchr(slash + 1, '/')) {
			*slash = '\0';
			if (mkdir(path, 0755) != 0 && errno != EEXIST) {
				fprintf(stderr, "%s: volume %s: %s\n", file, path, strerror(errno));
				return -1;
			}
			*slash = '/';
		}
		if (under[0] == '\0') {
			fprintf(stderr, "%s: volume %s: (fill image) at / would be the whole tree: a volume "
			        "is filled from a path within it\n", file, path);
			return -1;
		}
		if (fill_whole(store, name, under, path, why, sizeof why) != 0) {
			fprintf(stderr, "%s: volume %s: %s\n", file, path, why);
			return -1;
		}
		if (runs_as_other(spec, machine, store, name))
			own_volume(store, name, under, path);
		fprintf(stderr, "hull: volume %s filled from %s's /%s, being empty\n", path, name, under);
	}
	return 0;
}

/* Whether the machine asks `(security (verity true))`. */
static int wants_verity(const hull_spec *spec, const hull_sexpr_form *machine)
{
	hull_sexpr_form security;
	hull_sexpr_form item;
	hull_sexpr_form head;
	hull_sexpr_form value;

	if (!hull_spec_find(spec, machine, "security", &security) ||
	    !hull_sexpr_child(&spec->doc, &security, &item))
		return 0;
	for (int more = hull_sexpr_next(&spec->doc, &item, &item); more;
	     more = hull_sexpr_next(&spec->doc, &item, &item))
		if (hull_sexpr_child(&spec->doc, &item, &head) && hull_sexpr_is(&spec->doc, &head, "verity") &&
		    hull_sexpr_next(&spec->doc, &head, &value) && hull_sexpr_is(&spec->doc, &value, "true"))
			return 1;
	return 0;
}

/* A verity machine's objects disk (section 3.2): the objects of its tree
 * as an ext4 filesystem with the verity feature, beside its image as
 * HEX.objects.ext4, where the guest enables fs-verity on each and mounts
 * them as the overlay's data layer with verity=require -- no filesystem
 * of the host's can hold verity without root. Made once, by mke2fs as
 * the user, from links to the objects in the store's tmp/; sized for the
 * bytes, the Merkle trees the guest adds, about a 127th, and a block or
 * three a file. */
static int verity_disk(hull_store *store, const char *name, const char *image, char *why,
                       size_t cap)
{
	const char *mke2fs = access("/usr/sbin/mke2fs", X_OK) == 0 ? "/usr/sbin/mke2fs" :
	                     access("/sbin/mke2fs", X_OK) == 0 ? "/sbin/mke2fs" : NULL;
	char        disk[4200];
	char        partial[4300];
	char        staging[4200];
	char        size[32];
	char        inodes[32];
	uint64_t    count;
	uint64_t    bytes;
	size_t      stem = strlen(image);
	const char *mounts_slash;
	int         status;

	if (stem < 8u || strcmp(image + stem - 8u, ".2.erofs") != 0 ||
	    (mounts_slash = strrchr(image, '/')) == NULL || mounts_slash - image < 7)
		return snprintf(why, cap, "the source is not a composefs image of the store's"), -1;
	snprintf(disk, sizeof disk, "%.*s.objects.ext4", (int)(stem - 8u), image);
	if (access(disk, R_OK) == 0)
		return 0;
	if (mke2fs == NULL)
		return snprintf(why, cap, "(security (verity true)) puts the tree's objects on an "
		                "ext4 disk, made by mke2fs, which is not installed (e2fsprogs)"), -1;
	/* tmp/ beside mounts/, which gc empties of what a run left. */
	snprintf(staging, sizeof staging, "%.*s/tmp/verity-%ld", (int)(mounts_slash - image - 7),
	         image, (long)getpid());
	if (hull_store_composefs_objects(store, name, staging, &count, &bytes, why, cap) != 0)
		return -1;
	snprintf(size, sizeof size, "%lluk",
	         (unsigned long long)((bytes + bytes / 64u + count * 3u * 4096u) / 1024u + 16384u));
	snprintf(inodes, sizeof inodes, "%llu", (unsigned long long)(count + 512u));
	snprintf(partial, sizeof partial, "%s.%ld", disk, (long)getpid());
	{
		const char *const argv[] = { "env", "E2FSPROGS_FAKE_TIME=1", mke2fs, "-q", "-F", "-t",
		                             "ext4", "-b", "4096", "-O", "verity,^has_journal", "-N",
		                             inodes, "-d", staging, partial, size, NULL };

		status = hull_hostnet_run(argv, why, cap);
	}
	{
		const char *leaf = strrchr(staging, '/');
		char        tmp[4200];
		int         fd;

		snprintf(tmp, sizeof tmp, "%.*s", (int)(leaf - staging), staging);
		if ((fd = open(tmp, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) >= 0) {
			hull_store_remove_tree(fd, leaf + 1);
			close(fd);
		}
	}
	if (status != 0 || rename(partial, disk) != 0) {
		if (status == 0)
			snprintf(why, cap, "%s: %s", disk, strerror(errno));
		unlink(partial);
		return -1;
	}
	return 0;
}

/* A medium's tar: or pack: collection (J.4), one file a disc can travel
 * as: committed to the store as a machine's would be, and given to the
 * engine as the dir: of its checkout, so every engine that takes a
 * collection takes these. 0, or -1 having said why. */
static int media_sources(const char *file, const hull_spec *spec, const hull_sexpr_form *machine,
                         int create, rewrite *rewrites, unsigned *count)
{
	hull_sexpr_form media;
	hull_sexpr_form item;
	int             more;

	if (!hull_spec_find(spec, machine, "media", &media))
		return 0;
	hull_sexpr_child(&spec->doc, &media, &item);
	for (more = hull_sexpr_next(&spec->doc, &item, &item); more;
	     more = hull_sexpr_next(&spec->doc, &item, &item)) {
		hull_sexpr_form entry;
		hull_sexpr_form head;
		hull_sexpr_form value;
		hull_store      store;
		text_buf        text = { 0 };
		char            given[300];
		char            ref[300];
		char            path[4400];
		char            why[4400] = "";
		uint64_t        skipped = 0u;
		int             failed;

		if (!hull_spec_find(spec, &item, "source", &entry) ||
		    !hull_sexpr_child(&spec->doc, &entry, &head) ||
		    !hull_sexpr_next(&spec->doc, &head, &value) || value.content_length >= sizeof given)
			continue;
		memcpy(given, spec->doc.data + value.content, value.content_length);
		given[value.content_length] = '\0';
		if (strncmp(given, "tar:", 4u) == 0) {
			if (tar_ref(file, spec, machine, given + 4, ref, sizeof ref) != 0)
				return -1;
		} else if (strncmp(given, "pack:", 5u) == 0) {
			if (pack_ref(file, given + 5, ref, sizeof ref) != 0)
				return -1;
		} else {
			continue;
		}
		if (hull_store_open(&store, 0, why, sizeof why) != 0) {
			fprintf(stderr, "%s: %s: the store: %s\n", file, given, why);
			return -1;
		}
		failed = hull_store_checkout(&store, ref, create, path, sizeof path, &skipped, why,
		                             sizeof why);
		hull_store_close(&store);
		if (failed != 0 || strpbrk(path, "\"\\\n") != NULL) {
			fprintf(stderr, "%s: %s: %s\n", file, given,
			        why[0] != '\0' ? why : "its checkout cannot be named in a source");
			return -1;
		}
		add_text(&text, "dir:");
		add_text(&text, path);
		if (add_rewrite(rewrites, count, value.content, value.content_length, &text) != 0) {
			fprintf(stderr, "%s: too many sources to name\n", file);
			return -1;
		}
	}
	return 0;
}

/* (arguments ...) of a machine whose tree has no entrypoint to be given
 * them, a directory or an image that names none, are its command. One whose
 * image is not in the store keeps them: what its entrypoint is, nobody here
 * knows, and the engine's word on it says to pull it. */
static void lone_arguments(uint8_t *data, size_t *length)
{
	for (int again = 1; again;) {
		hull_spec       spec;
		hull_sexpr_form machine;
		hull_sexpr_form entry;
		hull_sexpr_form word;
		int             more;

		again = 0;
		if (hull_spec_open(&spec, data, *length, NULL) != HULL_SPEC_OK)
			return;
		if (spec.has_machines)
			hull_sexpr_child(&spec.doc, &spec.machines, &machine);
		for (more = spec.has_machine ? (machine = spec.machine, 1) :
		            spec.has_machines && hull_sexpr_next(&spec.doc, &machine, &machine);
		     more && !again;
		     more = !spec.has_machine && hull_sexpr_next(&spec.doc, &machine, &machine)) {
			if (!hull_spec_find(&spec, &machine, "source", &entry) ||
			    !hull_sexpr_child(&spec.doc, &entry, &word) ||
			    !hull_sexpr_next(&spec.doc, &word, &word) ||
			    memchr(data + word.content, ':', word.content_length < 12u ? word.content_length : 12u) == NULL ||
			    (strncmp((const char *)data + word.content, "dir:", 4u) != 0 &&
			     strncmp((const char *)data + word.content, "composefs:", 10u) != 0) ||
			    !hull_spec_find(&spec, &machine, "arguments", &entry) ||
			    !hull_sexpr_child(&spec.doc, &entry, &word))
				continue;
			memcpy(data + word.offset, "command", 7u);
			memmove(data + word.offset + 7u, data + word.offset + word.extent,
			        *length - word.offset - word.extent);
			*length -= word.extent - 7u;
			again = 1;
		}
	}
}

/* With -H, the store is the far host's (section 4.10). */
static hull_dial_target remote;
static int              remote_given;
/* exec_in() is of a command of the far host's store, over fuzznet. */
static int              asking_store;

/* A run of a pool of hosts (section 4.12): its place, a lease of this
 * user's core that ends when this connection does, however this process
 * ends, held open for the run's whole length and not read again; and each
 * place tried before it, kept so that the core gives the next another. */
static hull_wire placed[64];
static unsigned  placed_count;
static int       is_placed;
static char      tried[64][128];  /* the addresses of hosts that could not run it */
static unsigned  tried_count;
static char      placing[128];    /* the address of the host it is placed on */

/* Whether the atom `form` begins with `prefix`. */
static int scheme_is(const hull_sexpr_doc *doc, const hull_sexpr_form *form, const char *prefix)
{
	size_t n = strlen(prefix);

	return form->content_length >= n && memcmp(doc->data + form->content, prefix, n) == 0;
}

/* Whether a machine of the spec runs from the store: a source that is no
 * dir:, image: or media: -- a ref, or a tar: or pack: committed to it. */
static int exec_in(const char *id, char **argv, int argc, int tty, unsigned port);
static int names_store(const uint8_t *data, size_t length)
{
	hull_spec       spec;
	hull_sexpr_form entry;
	hull_sexpr_form head;
	hull_sexpr_form value;
	int             more;

	if (hull_spec_open(&spec, data, length, NULL) != HULL_SPEC_OK)
		return 0;
	if (spec.has_machine)
		return hull_spec_find(&spec, &spec.machine, "source", &entry) &&
		       hull_sexpr_child(&spec.doc, &entry, &head) &&
		       hull_sexpr_next(&spec.doc, &head, &value) &&
		       !scheme_is(&spec.doc, &value, "dir:") &&
		       !scheme_is(&spec.doc, &value, "image:") &&
		       !scheme_is(&spec.doc, &value, "media:");
	if (!spec.has_machines || !hull_sexpr_child(&spec.doc, &spec.machines, &head))
		return 0;
	for (more = hull_sexpr_next(&spec.doc, &head, &head); more;
	     more = hull_sexpr_next(&spec.doc, &head, &head)) {
		hull_sexpr_form source;
		hull_sexpr_form name;

		if (hull_spec_find(&spec, &head, "source", &entry) &&
		    hull_sexpr_child(&spec.doc, &entry, &name) &&
		    hull_sexpr_next(&spec.doc, &name, &source) &&
		    !scheme_is(&spec.doc, &source, "dir:") &&
		    !scheme_is(&spec.doc, &source, "image:") &&
		    !scheme_is(&spec.doc, &source, "media:"))
			return 1;
	}
	return 0;
}

/* `hull ARGV...` run by the far host's hull against its store, this
 * process's stdin, stdout and stderr its own: over ssh in this process's
 * place, over fuzznet as `hull exec` runs a command. Its status. */
static int far_command(int argc, char **argv)
{
	if (!remote.fuzznet)
		return hull_dial_exec(&remote, argc, argv);
	asking_store = 1;
	return exec_in("", argv, argc, 0, 0u);
}

/* store_sources() done by the far host's hull against its store, with -H:
 * `hull remote-sources` there reads the spec on stdin and writes it back
 * rewritten, its checkouts and owners lists being that host's. The file
 * is named under -H's directory, which relative paths there mean. */
static int remote_sources(const char *file, uint8_t *data, size_t *length, int create,
                          const char *const *backends, unsigned backend_count)
{
	char        named[1400];
	const char *base = strrchr(file, '/');
	char       *argv[40];
	int         argc = 0;
	int         in[2];
	int         out[2];
	int         status;
	size_t      got = 0u;
	pid_t       child;

	base = base != NULL ? base + 1 : file;
	snprintf(named, sizeof named, "%s%s%s", remote.dir, remote.dir[0] != '\0' ? "/" : "", base);
	argv[argc++] = "remote-sources";
	argv[argc++] = "--file";
	argv[argc++] = named;
	if (create)
		argv[argc++] = "--create";
	for (unsigned b = 0u; b < backend_count && argc < 36; b++) {
		argv[argc++] = "--backend";
		argv[argc++] = (char *)backends[b];
	}
	argv[argc] = NULL;
	if (pipe2(in, O_CLOEXEC) != 0)
		return -1;
	if (pipe2(out, O_CLOEXEC) != 0) {
		close(in[0]);
		close(in[1]);
		return -1;
	}
	child = fork();
	if (child == 0) {
		dup2(in[0], 0);
		dup2(out[1], 1);
		close(in[1]);   /* or over fuzznet, with no exec, its own end is open */
		close(out[0]);
		_exit(far_command(argc, argv));
	}
	close(in[0]);
	close(out[1]);
	/* A spec is small: written whole, then the answer read. */
	if (child > 0 && write(in[1], data, *length) != (ssize_t)*length)
		fprintf(stderr, "%s: the far host did not take the spec\n", file);
	close(in[1]);
	while (child > 0 && got < MAX_FILE) {
		ssize_t n = read(out[0], data + got, MAX_FILE - got);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		got += (size_t)n;
	}
	close(out[0]);
	if (child < 0)
		return -1;
	while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0 || got == 0u || got >= MAX_FILE) {
		fprintf(stderr, "%s: its stored images could not be had from the far host's store\n",
		        file);
		return -1;
	}
	*length = got;
	return 0;
}

static int store_sources(const char *file, uint8_t *data, size_t *length, int create,
                         const char *const *backends, unsigned backend_count)
{
	static rewrite  rewrites[MAX_REWRITES];
	static hull_sexpr_form machines[HULL_NAMES_MEMBERS];
	unsigned        machine_count = 0u;
	unsigned        count = 0u;
	hull_spec       spec;
	hull_store      store;
	int             opened = -2;  /* not yet tried */
	int             result = 0;

	/* With -H, a machine of the store is the far store's. */
	if (remote_given && names_store(data, *length))
		return remote_sources(file, data, length, create, backends, backend_count);
	/* A file that does not read is said by the caller, which reads it. */
	if (hull_spec_open(&spec, data, *length, NULL) != HULL_SPEC_OK)
		return 0;
	if (spec.has_machine) {
		machines[machine_count++] = spec.machine;
	} else if (spec.has_machines) {
		hull_sexpr_form entry;
		int             more;

		hull_sexpr_child(&spec.doc, &spec.machines, &entry);
		for (more = hull_sexpr_next(&spec.doc, &entry, &entry); more && machine_count < HULL_NAMES_MEMBERS;
		     more = hull_sexpr_next(&spec.doc, &entry, &entry))
			machines[machine_count++] = entry;
	}
	for (unsigned i = 0u; i < machine_count && result == 0; i++) {
		static const char *const schemes[] = { "dir:", "tar:", "pack:", "image:" };
		hull_sexpr_form          entry;
		hull_sexpr_form          head;
		hull_sexpr_form          value;
		hull_sexpr_form          mutable_entry;
		char                     name[300];
		char                     path[4400];
		char                     why[4400] = "";
		uint64_t                 skipped = 0u;
		uint8_t                 *runtime = NULL;
		size_t                   runtime_length = 0u;
		text_buf                 source = { 0 };
		int                      has_mutable;
		int                      cfs;
		int                      schemed = 0;

		if (media_sources(file, &spec, &machines[i], create, rewrites, &count) != 0) {
			result = -1;
			break;
		}
		if (!hull_spec_find(&spec, &machines[i], "source", &entry) ||
		    !hull_sexpr_child(&spec.doc, &entry, &head) ||
		    !hull_sexpr_next(&spec.doc, &head, &value) || value.content_length >= sizeof name)
			continue;
		memcpy(name, spec.doc.data + value.content, value.content_length);
		name[value.content_length] = '\0';
		/* A tar: source, a tree as a tarball -- an export, a docker
		 * export, a release -- committed to the store as `tar/HASH`, its
		 * content's, owners and all, and run as the stored tree it then
		 * is, on every engine. Committed on its first plan or run, a
		 * commit of the same bytes again being the same ref. */
		if (strncmp(name, "tar:", 4u) == 0 && name[4] != '\0') {
			if (tar_ref(file, &spec, &machines[i], name + 4, name, sizeof name) != 0) {
				result = -1;
				break;
			}
		}
		/* A pack: source of a machine only chroot runs, served from the
		 * pack itself where it is of version 1 (pack_direct()). */
		if (strncmp(name, "pack:", 5u) == 0 && name[5] != '\0' &&
		    composefs_machine(&spec, &machines[i], backends, backend_count) == 1) {
			int direct = pack_direct(file, &spec, &machines[i], name + 5, &entry, &value,
			                         rewrites, &count);

			if (direct < 0) {
				result = -1;
				break;
			}
			if (direct == 0)
				continue;
		}
		/* A pack: source (section 3.13), read into the store as
		 * pack/HASH, its manifest's, each object checked, and run as the
		 * stored tree it then is, as a tar: source is. */
		if (strncmp(name, "pack:", 5u) == 0 && name[5] != '\0') {
			if (pack_ref(file, name + 5, name, sizeof name) != 0) {
				result = -1;
				break;
			}
		}
		for (unsigned k = 0u; k < sizeof schemes / sizeof schemes[0]; k++)
			schemed |= strncmp(name, schemes[k], strlen(schemes[k])) == 0;
		if (schemed) {
			/* A directory is no image to fill a volume from. */
			hull_sexpr_form volumes;
			hull_sexpr_form volume;

			if (create && hull_spec_find(&spec, &machines[i], "volumes", &volumes) &&
			    hull_sexpr_child(&spec.doc, &volumes, &volume))
				while (hull_sexpr_next(&spec.doc, &volume, &volume))
					if (hull_spec_find(&spec, &volume, "fill", &head))
						fprintf(stderr, "%s: (fill image) fills a volume from a stored image, "
						        "and %s is none: the volume is used as it is\n", file, name);
			continue;
		}
		if (opened == -2) {
			opened = hull_store_open(&store, 0, why, sizeof why);
			if (opened < 0) {
				fprintf(stderr, "hull: the store: %s\n", why);
				return -1;
			}
		}
		if (opened != 0 || hull_store_checkout(&store, name, 0, path, sizeof path, &skipped,
		                                        why, sizeof why) != 0)
			continue;  /* not the store's: an image ref */
		has_mutable = hull_spec_find(&spec, &machines[i], "mutable", &mutable_entry);
		if (has_mutable) {
			hull_sexpr_form mutable_head;
			hull_sexpr_form mutable_value;

			hull_sexpr_child(&spec.doc, &mutable_entry, &mutable_head);
			if (hull_sexpr_next(&spec.doc, &mutable_head, &mutable_value) &&
			    hull_sexpr_is(&spec.doc, &mutable_value, "direct")) {
				fprintf(stderr, "%s: %s is a stored tree, which nothing writes: "
				        "(mutable direct) needs a dir source\n", file, name);
				result = -1;
				break;
			}
		}
		cfs = composefs_machine(&spec, &machines[i], backends, backend_count);
		store.gives = 1;   /* by the list below */
		/* The objects disk is the guest's; chroot's FUSE server checks
		 * the objects themselves. */
		if (cfs ? hull_store_composefs_image(&store, name, create, path, sizeof path, why,
		                                     sizeof why) != 0 ||
		          (create && cfs == 2 && wants_verity(&spec, &machines[i]) &&
		           verity_disk(&store, name, path, why, sizeof why) != 0) :
		          create && hull_store_checkout(&store, name, 1, path, sizeof path, &skipped, why,
		                                        sizeof why) != 0) {
			fprintf(stderr, "%s: %s: %s\n", file, name, why);
			result = -1;
			break;
		}
		if (strpbrk(path, "\"\\") != NULL) {
			fprintf(stderr, "%s: %s: the store's path cannot be written as a source\n", file,
			        name);
			result = -1;
			break;
		}
		for (const unsigned char *p = (const unsigned char *)path; *p != '\0'; p++)
			if (*p < 0x20u || *p == 0x7fu) {
				fprintf(stderr, "%s: %s: the store's path cannot be written as a source\n",
				        file, name);
				result = -1;
				break;
			}
		if (result != 0)
			break;
		/* From the value to the end of the entry, so that the overlay is
		 * an entry of the machine's own, after the source. */
		add_text(&source, cfs ? "\"composefs:" : "\"dir:");
		add_text(&source, path);
		add_text(&source, "\")");
		if (!has_mutable)
			add_text(&source, " (mutable overlay)");
		/* A tree of a foreign arch is run as one: the machine takes its
		 * manifest's arch where it names none, and naming another is
		 * refused, a tree's programs being of the arch they were built
		 * for whatever the machine says. */
		{
			char            tree_arch[64];
			char            asked[64] = "";
			hull_sexpr_form arch_entry;
			hull_sexpr_form arch_head;
			hull_sexpr_form arch_value;

			if (hull_store_arch(&store, name, tree_arch, why, sizeof why) != 0) {
				fprintf(stderr, "%s: %s: %s\n", file, name, why);
				result = -1;
				break;
			}
			if (strspn(tree_arch, "abcdefghijklmnopqrstuvwxyz0123456789_") != strlen(tree_arch)) {
				fprintf(stderr, "%s: %s: its manifest's arch is not a name\n", file, name);
				result = -1;
				break;
			}
			if (hull_spec_find(&spec, &machines[i], "arch", &arch_entry) &&
			    hull_sexpr_child(&spec.doc, &arch_entry, &arch_head) &&
			    hull_sexpr_next(&spec.doc, &arch_head, &arch_value) &&
			    arch_value.content_length < sizeof asked) {
				memcpy(asked, spec.doc.data + arch_value.content, arch_value.content_length);
				asked[arch_value.content_length] = '\0';
				if (strcmp(asked, "host") == 0)
					snprintf(asked, sizeof asked, "%s", host_arch());
			}
			if (strcmp(tree_arch, "none") != 0 && asked[0] != '\0' &&
			    strcmp(asked, tree_arch) != 0) {
				fprintf(stderr, "%s: %s is a tree of %s, and the machine says (arch %s)\n",
				        file, name, tree_arch, asked);
				result = -1;
				break;
			}
			if (strcmp(tree_arch, "none") != 0 && asked[0] == '\0' &&
			    strcmp(tree_arch, host_arch()) != 0) {
				add_text(&source, " (arch ");
				add_text(&source, tree_arch);
				add_text(&source, ")");
			}
		}
		/* A stored image's non-root owners, which the checkout flattened to
		 * the user's, given back when the machine starts: its manifest
		 * holds them, hull_store_owners lists each as uid, gid and path, and
		 * the engine gives them in the overlay -- chroot's namespace one,
		 * qemu's host-side, docker's import's tar since 2026-10-31. A plan,
		 * which makes no checkout, names none. The list is a sibling of the
		 * checkout, written only on a real run and only where the manifest
		 * gives an explicit owner. */
		/* A composefs image holds its owners itself. */
		if (create && !cfs) {
			{
				char     owners_file[4500];
				char     made[4600];
				uint64_t owned = 0u;
				int      list;
				int      ok;

				/* Written beside and renamed: another run of the same
				 * image may be starting on the one that is there. */
				snprintf(owners_file, sizeof owners_file, "%s.owners", path);
				snprintf(made, sizeof made, "%s.%ld", owners_file, (long)getpid());
				list = open(made, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
				ok = list >= 0 && hull_store_owners(&store, name, list, &owned, why, sizeof why) == 0;
				if (list < 0)
					snprintf(why, sizeof why, "%.4200s: %s", made, strerror(errno));
				else
					close(list);
				if (ok && owned > 0u && rename(made, owners_file) != 0) {
					snprintf(why, sizeof why, "%.4200s: %s", owners_file, strerror(errno));
					ok = 0;
				}
				if (!ok || owned == 0u)
					unlink(made);
				if (!ok) {
					fprintf(stderr, "%s: %s: its files' owners could not be listed: %s\n", file,
					        name, why);
					result = -1;
					break;
				}
				if (owned > 0u) {
					add_text(&source, " (owners \"");
					add_text(&source, owners_file);
					add_text(&source, "\")");
				}
			}
		}
		if (add_rewrite(rewrites, &count, value.offset, entry.offset + entry.extent - value.offset,
		                &source) != 0) {
			fprintf(stderr, "%s: too many machines on stored trees\n", file);
			result = -1;
			break;
		}
		store.gives = 0;   /* a volume filled is the user's files, with nothing given back */
		if (create && fill_volumes(file, &spec, &machines[i], &store, name) != 0) {
			result = -1;
			break;
		}
		if (hull_store_runtime(&store, name, &runtime, &runtime_length, why, sizeof why) != 0) {
			fprintf(stderr, "%s: %s: %s\n", file, name, why);
			result = -1;
			break;
		}
		if (runtime != NULL &&
		    runtime_defaults(file, name, &spec, &machines[i], runtime, runtime_length, rewrites,
		                     &count) != 0)
			result = -1;
		free(runtime);
	}
	if (opened == 0)
		hull_store_close(&store);
	if (apply_rewrites(file, data, length, rewrites, count, result != 0) != 0)
		result = -1;
	if (result == 0)
		lone_arguments(data, length);
	return result;
}

/* One machine on one backend. Returns 1 if anything was rejected, 0 if
 * not, and 2 if it could not be planned at all. `name` is NULL for a
 * file's single `(machine ...)`. */
static int resolve_one(const options *o, const hull_registry *registry, const hull_spec *spec,
                       const hull_sexpr_form *machine, const char *name, const char *backend)
{
	static hull_plan     plan;
	hull_choice          choice;
	const char          *reason = NULL;
	const char          *shown  = name != NULL ? name : "machine";
	report               r;
	hull_registry_status status;
	hull_plan_status     planned;

	status = hull_registry_choose(registry, spec, machine, backend, &choice, &reason);
	if (status != HULL_REGISTRY_OK) {
		fprintf(stderr, "%s: %s on %s: %s\n", o->file, shown,
		        backend != NULL ? backend : "its own backend", reason);
		return 2;
	}
	memset(&r, 0, sizeof r);
	r.options  = o;
	r.spec     = spec;
	r.machine  = shown;
	r.choice   = &choice;
	planned = hull_plan_build(&plan, spec, machine, name, o->base, &choice,
	                          registry->host_arch, o->tokens, print_resolution, &r);
	if (planned != HULL_PLAN_OK && planned != HULL_PLAN_REJECTED) {
		fprintf(stderr, "%s: %s on %s: %s%s%s\n", o->file, shown,
		        choice.engine->caps->engine_name,
		        planned == HULL_PLAN_ERR_SIZE ? "the machine is too large to plan" :
		        planned == HULL_PLAN_ERR_CLASS ? "the engine does not implement the class" :
		        "the plan failed its own check, which is a bug in hull",
		        planned == HULL_PLAN_ERR_INTERNAL && plan.reason != NULL ? ": " : "",
		        planned == HULL_PLAN_ERR_INTERNAL && plan.reason != NULL ? plan.reason : "");
		return 2;
	}
	/* One line a machine, as its readers take it (hull-gui among them):
	 * a form the file spread over lines -- a tuning, a list Settings
	 * wrote a record a line -- carries the file's newlines and indent in
	 * the plan's text, each run of them a space here, inside a machine's
	 * form and outside strings. */
	if (o->resolved) {
		int in_string = 0;
		int depth = 0;
		int spaced = 0;

		for (size_t i = 0u; i < plan.length; i++) {
			const char c = plan.text[i];

			if (in_string) {
				putchar(c);
				if (c == '\\' && i + 1u < plan.length)
					putchar(plan.text[++i]);
				else if (c == '"')
					in_string = 0;
				continue;
			}
			if (depth > 0 && (c == '\n' || c == '\r' || c == '\t' || c == ' ')) {
				if (!spaced)
					putchar(' ');
				spaced = 1;
				continue;
			}
			spaced = 0;
			in_string = c == '"';
			depth += c == '(' ? 1 : c == ')' ? -1 : 0;
			putchar(c);
		}
	}
	/* The hash a pipeline accepts, printed as the token it passes. */
	if (o->root_hash) {
		char hex[72];

		if (hull_matrix_root_hash(&plan.resolved, &plan.resolved.machine,
		                          choice.engine->caps->engine_name, choice.class_name, hex) != 0) {
			fprintf(stderr, "hull: out of memory\n");
			return 2;
		}
		printf("%s: %s on %s (%s): --accept root:%s\n", o->file, shown,
		       choice.engine->caps->engine_name, choice.class_name, hex);
	}
	{
		const char *field = NULL;
		const char *rootless = rootless_honours(registry, &plan, &field);

		if (rootless != NULL) {
			printf("%s: %s on %s (%s): root mode is not offered for %s: %s honours it "
			       "without root\n", o->file, shown, choice.engine->caps->engine_name,
			       choice.class_name, field, rootless);
			r.rejected++;
			plan.root_count = 0u;
		}
	}
	if (r.rejected != 0u)
		printf("%s: %s on %s (%s): rejected, %u field%s\n", o->file, shown,
		       choice.engine->caps->engine_name, choice.class_name, r.rejected,
		       r.rejected == 1u ? "" : "s");
	else
		printf("%s: %s on %s (%s): ok%s\n", o->file, shown, choice.engine->caps->engine_name,
		       choice.class_name, plan.root_count != 0u ? ", ROOT" : "");
	if (root_changed(&r))
		return 77;
	return r.rejected != 0u;
}

/* Whether a label of the command line's is the one `name` names. */
static int label_given(const options *o, const uint8_t *name, size_t length)
{
	for (unsigned i = 0u; i < o->label_count; i++)
		if (strcspn(o->labels[i], "=") == length && memcmp(o->labels[i], name, length) == 0)
			return 1;
	return 0;
}

/* The file with --label's on each machine, over any of its own of the same
 * name: in its (labels ...) where it has one, else one before its end, on
 * no line of its own, so a fault is still named by the file's. */
static int with_labels(const options *o, uint8_t *data, size_t *length)
{
	hull_spec       spec;
	hull_sexpr_form machine;
	text_buf        text = { 0 };
	size_t          at = 0u;
	int             more;

	if (o->label_count == 0u || hull_spec_open(&spec, data, *length, NULL) != HULL_SPEC_OK)
		return 0;
	if (spec.has_machines)
		hull_sexpr_child(&spec.doc, &spec.machines, &machine);
	for (more = spec.has_machine ? (machine = spec.machine, 1) :
	            spec.has_machines && hull_sexpr_next(&spec.doc, &machine, &machine);
	     more; more = !spec.has_machine && hull_sexpr_next(&spec.doc, &machine, &machine)) {
		hull_sexpr_form entry;
		hull_sexpr_form label;
		hull_sexpr_form name;
		size_t          to = machine.offset + machine.extent - 1u;
		int             has = hull_spec_find(&spec, &machine, "labels", &entry);

		if (has)
			to = entry.offset;
		add_bytes(&text, data + at, to - at);
		add_text(&text, " (labels");
		if (has) {
			hull_sexpr_child(&spec.doc, &entry, &label);
			while (hull_sexpr_next(&spec.doc, &label, &label)) {
				if (!hull_sexpr_child(&spec.doc, &label, &name) ||
				    label_given(o, data + name.content, name.content_length))
					continue;
				add_text(&text, " ");
				add_bytes(&text, data + label.offset, label.extent);
			}
		}
		for (unsigned i = 0u; i < o->label_count; i++) {
			size_t n = strcspn(o->labels[i], "=");

			add_text(&text, " (");
			add_bytes(&text, o->labels[i], n);
			add_text(&text, " ");
			if (!text.failed &&
			    add_quoted(&text, (const uint8_t *)o->labels[i] + n + 1u, strlen(o->labels[i] + n + 1u)) != 0)
				text.failed = 1;
			add_text(&text, ")");
		}
		add_text(&text, ")");
		at = has ? entry.offset + entry.extent : to;
	}
	add_bytes(&text, data + at, *length - at);
	if (text.failed || text.length > MAX_FILE) {
		fprintf(stderr, "%s: --label: a value is text, and the file with it at most %u bytes\n", o->file,
		        (unsigned)MAX_FILE);
		free(text.data);
		return -1;
	}
	memcpy(data, text.data, text.length);
	*length = text.length;
	free(text.data);
	return 0;
}

/* The file with its emulated phone a real one, --phone SERIAL, so that one
 * file tests both: the source is phone:SERIAL, (mutable direct) as a real
 * phone keeps what is done to it, which naming one on the command line is
 * saying, and what shapes an emulated phone is left out, the phone having
 * its own, and said. What was cut leaves its newlines, so that a fault is
 * still named by the file's own line. 0, or -1 with it said. */
static int on_phone(const char *file, const char *serial, uint8_t *data, size_t *length)
{
	static const char *const shapes[] = { "tuning", "memory", "cpus" };
	hull_spec       spec;
	hull_sexpr_form machine;
	hull_sexpr_form chosen = { 0 };
	hull_sexpr_form entry;
	hull_sexpr_form word;
	text_buf        text = { 0 };
	char            left[64] = "";
	size_t          at = 0u;
	unsigned        phones = 0u;
	int             more;

	/* A file that does not read is said by the caller, which reads it. */
	if (hull_spec_open(&spec, data, *length, NULL) != HULL_SPEC_OK)
		return 0;
	if (spec.has_machines)
		hull_sexpr_child(&spec.doc, &spec.machines, &machine);
	for (more = spec.has_machine ? (machine = spec.machine, 1) :
	            spec.has_machines && hull_sexpr_next(&spec.doc, &machine, &machine);
	     more; more = !spec.has_machine && hull_sexpr_next(&spec.doc, &machine, &machine)) {
		static const char *const schemes[] = { "android:", "cuttlefish:", "phone:" };

		if (!hull_spec_find(&spec, &machine, "source", &entry) ||
		    !hull_sexpr_child(&spec.doc, &entry, &word) ||
		    !hull_sexpr_next(&spec.doc, &word, &word))
			continue;
		for (unsigned i = 0u; i < sizeof schemes / sizeof schemes[0]; i++)
			if (word.content_length > strlen(schemes[i]) &&
			    memcmp(data + word.content, schemes[i], strlen(schemes[i])) == 0) {
				chosen = machine;
				phones++;
			}
	}
	if (phones != 1u) {
		fprintf(stderr, phones == 0u ? "%s: --phone: the file has no phone, a machine whose source is "
		        "android:... or cuttlefish:...\n" :
		        "%s: --phone: the file has more than one phone, and one is named\n", file);
		return -1;
	}
	hull_sexpr_child(&spec.doc, &chosen, &entry);
	while (hull_sexpr_next(&spec.doc, &entry, &entry)) {
		int source;
		int cut = 0;

		hull_sexpr_child(&spec.doc, &entry, &word);
		source = hull_sexpr_is(&spec.doc, &word, "source");
		for (unsigned i = 0u; i < sizeof shapes / sizeof shapes[0]; i++)
			if (hull_sexpr_is(&spec.doc, &word, shapes[i])) {
				snprintf(left + strlen(left), sizeof left - strlen(left), "%s%s",
				         left[0] != '\0' ? ", " : "", shapes[i]);
				cut = 1;
			}
		if (!source && !cut && !hull_sexpr_is(&spec.doc, &word, "mutable") &&
		    !hull_sexpr_is(&spec.doc, &word, "backend"))
			continue;
		add_bytes(&text, data + at, entry.offset - at);
		if (source) {
			add_text(&text, "(source ");
			if (!text.failed) {
				char named[300];

				snprintf(named, sizeof named, "phone:%s", serial);
				if (add_quoted(&text, (const uint8_t *)named, strlen(named)) != 0)
					text.failed = 1;
			}
			add_text(&text, ") (mutable direct) (backend mobile)");
		}
		at = entry.offset + entry.extent;
		for (size_t i = entry.offset; i < at; i++)
			if (data[i] == '\n')
				add_text(&text, "\n");
	}
	add_bytes(&text, data + at, *length - at);
	if (text.failed || text.length > MAX_FILE) {
		fprintf(stderr, "%s: --phone: the file could not be read for it\n", file);
		free(text.data);
		return -1;
	}
	if (left[0] != '\0')
		fprintf(stderr, "%s: on the phone %s, which has its own: %s not used\n", file, serial, left);
	memcpy(data, text.data, text.length);
	*length = text.length;
	free(text.data);
	return 0;
}

/* Every machine in the file, on every backend asked for. */
static int resolve_all(const options *o, const hull_registry *registry)
{
	hull_spec       spec;
	hull_spec_error error;
	uint8_t        *data;
	size_t          length;
	int             worst = 0;

	data = spec_text(o->file, &length);
	if (data == NULL)
		return 2;
	if (o->phone != NULL && on_phone(o->file, o->phone, data, &length) != 0) {
		free(data);
		return 2;
	}
	if (store_sources(o->file, data, &length, 0, o->backends, o->backend_count) != 0) {
		free(data);
		return 2;
	}
	if (hull_spec_open(&spec, data, length, &error) != HULL_SPEC_OK) {
		fprintf(stderr, "%s:%u:%u: %s%s%s\n", o->file, error.line, error.column,
		        error.path, error.path[0] != '\0' ? ": " : "", error.reason);
		free(data);
		return 2;
	}
	for (unsigned b = 0u; b < (o->backend_count == 0u ? 1u : o->backend_count); b++) {
		const char *backend = o->backend_count == 0u ? NULL : o->backends[b];
		int         result  = 0;

		if (spec.has_machine) {
			result = resolve_one(o, registry, &spec, &spec.machine, NULL, backend);
		} else if (spec.has_machines) {
			hull_sexpr_form entry;
			hull_sexpr_form name;
			int             more;

			hull_sexpr_child(&spec.doc, &spec.machines, &entry);
			for (more = hull_sexpr_next(&spec.doc, &entry, &entry); more;
			     more = hull_sexpr_next(&spec.doc, &entry, &entry)) {
				char text[64];
				int  one;

				hull_sexpr_child(&spec.doc, &entry, &name);
				snprintf(text, sizeof text, "%.*s", (int)name.content_length,
				         (const char *)spec.doc.data + name.content);
				one = resolve_one(o, registry, &spec, &entry, text, backend);
				if (one > result)
					result = one;
			}
		} else {
			printf("%s: no machine to plan, only a build\n", o->file);
		}
		if (result > worst)
			worst = result;
	}
	free(data);
	return worst;
}

/* The absolute directory `file` is in, which its relative paths mean, or
 * NULL. The caller frees it. */
static char *base_of(const char *file)
{
	char *copy = strdup(file);
	char *base = copy != NULL ? realpath(dirname(copy), NULL) : NULL;

	free(copy);
	return base;
}

/* --- the core ----------------------------------------------------------- */

static volatile sig_atomic_t interrupted;

static void interrupt(int signal)
{
	interrupted = signal;
}

/* The two interrupt() takes held back, the mask before into `waiting` for
 * ppoll(): one that comes between the look at `interrupted` and the wait
 * ends the wait, where it had been acted on at the machine's next word. */
static void hold_interrupts(sigset_t *waiting)
{
	sigset_t held;

	sigemptyset(&held);
	sigaddset(&held, SIGINT);
	sigaddset(&held, SIGTERM);
	sigprocmask(SIG_BLOCK, &held, waiting);
}

/* Why no runtime directory was chosen, where XDG_RUNTIME_DIR named none. */
static char runtime_why[512];

/* $XDG_RUNTIME_DIR/hull/<leaf>, or 0 if the runtime directory is unset. */
static int runtime_path(char *out, size_t cap, const char *leaf)
{
	const char *runtime = getenv("XDG_RUNTIME_DIR");

	if (runtime == NULL || runtime[0] != '/')
		return 0;
	return (size_t)snprintf(out, cap, "%s/hull/%s", runtime, leaf) < cap;
}

/* `-H` or HULL_HOST: the core this frontend speaks to is that host's
 * (remote and remote_given, above store_sources()). */

static int dial_local(void);

static int no_core_status(void)
{
	host_unavailable = remote_given;
	return remote_given ? 69 : 125;
}

/* The local core, or with -H the far one through ssh. */
static int dial_core(void)
{
	if (asking_store)
		return hull_dial_store(&remote);
	return remote_given ? hull_dial_host(&remote) : dial_local();
}

static int dial_local(void)
{
	struct sockaddr_un address;
	char               path[sizeof address.sun_path];
	int                fd;

	char               dir[4096];
	int                at = -1;

	if (!runtime_path(dir, sizeof dir, ""))
		return -1;
	memset(&address, 0, sizeof address);
	address.sun_family = AF_UNIX;
	/* As the core names it: through a descriptor on the directory when
	 * the whole path does not fit in a socket address. */
	if (runtime_path(path, sizeof path, "core.sock")) {
		strcpy(address.sun_path, path);
	} else {
		at = open(dir, O_PATH | O_DIRECTORY | O_CLOEXEC);
		if (at < 0)
			return -1;
		snprintf(address.sun_path, sizeof address.sun_path, "/proc/self/fd/%d/core.sock", at);
	}
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd >= 0 && connect(fd, (struct sockaddr *)&address, sizeof address) != 0) {
		close(fd);
		fd = -1;
	}
	if (at >= 0)
		close(at);
	return fd;
}

/* Start a core, as `hull core`, in a session of its own and reparented at
 * once, so it is never this process's zombie. Its output goes to core.log
 * beside the socket, which the core opens, truncated, once it holds the
 * lock: opened here, a core that then gave way truncated the live core's
 * log, and what that core had said was gone. */
static void start_core(void)
{
	char  dir[4096];
	char  log[4096];
	pid_t child;

	if (!runtime_path(dir, sizeof dir, "") || !runtime_path(log, sizeof log, "core.log"))
		return;
	mkdir(dir, 0700);
	/* In the user's own cgroup where the host gives them one. */
	if (hull_keeper_ask(log))
		return;
	child = fork();
	if (child == 0) {
		if (fork() == 0) {
			int null = open("/dev/null", O_RDWR);

			setenv("HULL_CORE_LOG", log, 1);
			setsid();
			if (null >= 0) {
				dup2(null, 0);
				dup2(null, 1);
				dup2(null, 2);
			}
			execl("/proc/self/exe", "hull", "core", (char *)NULL);
			_exit(127);
		}
		_exit(0);
	}
	if (child > 0)
		waitpid(child, NULL, 0);
}

/* Whether a core that went left machines for the next to take back:
 * hull/machines/ holds one. Then a command that starts no core of its own
 * starts one, as they are the core's to hold, not this command's. */
static int kept_machines(void)
{
	char           dir[4096];
	DIR           *kept;
	struct dirent *entry;
	int            found = 0;

	if (!runtime_path(dir, sizeof dir, "machines") || (kept = opendir(dir)) == NULL)
		return 0;
	/* An id has no dot, as neither `.`, `..` nor a half-written ID.new. */
	while (!found && (entry = readdir(kept)) != NULL)
		found = strchr(entry->d_name, '.') == NULL;
	closedir(kept);
	return found;
}

/* A connection to the core, said hello on. With `start`, or with machines
 * kept for one, a core is started when none answers. Returns 0; 1, saying
 * nothing, when no core answers and none was to be started; or -1 having
 * said why. One dial answers both whether a core runs and the connection,
 * since an idle core can leave between two. */
static int connect_core(hull_wire *wire, int start)
{
	char           exe[64];
	int            given_way = 0;
	/* The hello of a core from before builds were said, and another host's:
	 * told this one's executable, which is none of its files, an idle core
	 * there went for a newer build on every command, and was dialled until
	 * it had gone, a hundred ssh logins in two seconds. */
	int            plain = remote_given;
	hull_msg       hello;
	hull_sexpr_doc body;
	int            fd;

	hull_wire_exe(exe, sizeof exe);
again:
	memset(&hello, 0, sizeof hello);
	fd = dial_core();

	start = start || (!remote_given && kept_machines());
	if (fd < 0 && start && !remote_given && getenv("XDG_RUNTIME_DIR") != NULL) {
		start_core();
		for (int tries = 0; fd < 0 && tries < 100; tries++) {
			struct timespec pause = { 0, 50000000L };

			nanosleep(&pause, NULL);
			fd = dial_core();
		}
	}
	if (fd < 0 && !start)
		return 1;
	if (fd < 0) {
		if (getenv("XDG_RUNTIME_DIR") == NULL)
			fprintf(stderr, "hull: XDG_RUNTIME_DIR is not set, and no runtime directory would "
			        "do (%s), so there is no core\n", runtime_why);
		else if (start)
			fprintf(stderr, "hull: the core did not start; see $XDG_RUNTIME_DIR/hull/core.log\n");
		return -1;
	}
	if (hull_wire_open(wire, fd, HULL_WIRE_FROM_CORE) != 0) {
		close(fd);
		return -1;
	}
	if (plain) {
		hull_msg_raw(&hello, "(5:hello(2:ch1:0)(5:proto1:1))");
	} else {
		hull_msg_raw(&hello, "(5:hello(2:ch1:0)(6:commit");
		hull_msg_text(&hello, HULL_VERSION);
		hull_msg_raw(&hello, ")(3:exe");
		hull_msg_text(&hello, exe);
		hull_msg_raw(&hello, ")(5:proto1:1))");
	}
	if (hull_wire_send(fd, &hello) != 0 || hull_wire_read(wire, &body) != HULL_WIRE_OK ||
	    !hull_msg_is(&body, "hello")) {
		/* A core from before 2026-10-31 refuses the build's entries, as
		 * its description has none: said hello to again as it was, and
		 * warned of below. */
		if (!plain && !remote_given) {
			hull_msg_free(&hello);
			hull_wire_close(wire);
			plain = 1;
			goto again;
		}
		fprintf(stderr, "hull: the core did not answer hello\n");
		hull_msg_free(&hello);
		hull_wire_close(wire);
		return -1;
	}
	hull_msg_free(&hello);
	/* A core left running from an older build serves its old engine, where
	 * this frontend plans against the new one, so a feature this build adds
	 * is planned and then silently does nothing -- which cost a day's
	 * misdiagnosis once. The core says which build it is, and where it is
	 * another and idle, holding no machine, it goes and says so: then this
	 * starts its own build's core, once. Where it holds machines it stays,
	 * and this warns, as its machines would go with it. */
	{
		hull_sexpr_form top;
		char           *core_commit = NULL;
		char           *core_exe = NULL;
		char           *replaced = NULL;

		if (hull_sexpr_first(&body, &top) &&
		    (core_commit = hull_access_value(&body, &top, "core_version")) != NULL) {
			core_exe = hull_access_value(&body, &top, "exe");
			replaced = hull_access_value(&body, &top, "replaced");
			if (replaced != NULL && strcmp(replaced, "true") == 0 && !given_way) {
				free(core_commit);
				free(core_exe);
				free(replaced);
				hull_wire_close(wire);
				given_way = 1;
				start = 1;
				/* Gone once its socket is: it unlinks that first. */
				for (int tries = 0; tries < 100; tries++) {
					struct timespec pause = { 0, 20000000L };
					int             old = dial_core();

					if (old < 0)
						break;
					close(old);
					nanosleep(&pause, NULL);
				}
				goto again;
			}
			{
				struct ucred core = { 0 };
				socklen_t    length = sizeof core;
				char         group[64];

				if (!remote_given &&
				    getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &core, &length) == 0 &&
				    hull_group_lacking(core.pid, group, sizeof group))
					fprintf(stderr,
					        "hull: warning: the running core began before this user was in group "
					        "%s, and runs machines, so what the group opens is not open to it; once none "
					        "runs the next command starts a core that has it\n",
					        group);
			}
			/* Another host's is its own build, and its executable no file
			 * of this one's: the versions alone are compared. */
			if (remote_given) {
				if (!hull_wire_same_build(core_commit, "", HULL_VERSION, ""))
					fprintf(stderr, "hull: warning: the core on %s is hull %s, and this is %s: what one of "
					        "them has and the other has not is refused or does nothing\n",
					        remote.destination, core_commit, HULL_VERSION);
			} else if (!hull_wire_same_build(core_commit, core_exe != NULL ? core_exe : "", HULL_VERSION,
			                                 exe))
				fprintf(stderr,
				        "hull: warning: the running core is another build than this: %s%s%s; a "
				        "machine planned here runs on the core's engine, so a newer feature may "
				        "do nothing until the core is restarted -- it holds machines, or is from "
				        "before a core gave way, so it stays; it exits on its own once they are "
				        "gone and it has idled, or end its `hull core` process, and the next "
				        "command starts this build\n",
				        core_commit,
				        strcmp(core_commit, HULL_VERSION) == 0 ? ", built again since, as " : " against ",
				        HULL_VERSION);
		}
		free(core_commit);
		free(core_exe);
		free(replaced);
	}
	return 0;
}

static void send_request(hull_wire *wire, const char *type, uint32_t ch, const char *id,
                         const char *rest)
{
	hull_msg m = { 0 };

	hull_msg_raw(&m, type);
	hull_msg_channel(&m, ch);
	if (rest != NULL && strncmp(rest, "(6:follow", 9u) == 0)
		hull_msg_raw(&m, rest);
	if (id != NULL) {
		hull_msg_raw(&m, "(7:machine");
		hull_msg_text(&m, id);
		hull_msg_raw(&m, ")");
	}
	if (rest != NULL && strncmp(rest, "(6:follow", 9u) != 0)
		hull_msg_raw(&m, rest);
	hull_msg_raw(&m, ")");
	hull_wire_send(wire->fd, &m);
	hull_msg_free(&m);
}

static void write_all(int fd, const uint8_t *data, size_t n)
{
	while (n > 0u) {
		ssize_t wrote = write(fd, data, n);

		if (wrote < 0 && errno == EINTR)
			continue;
		if (wrote <= 0)
			return;
		data += wrote;
		n -= (size_t)wrote;
	}
}

/* Messages on channel `ch` until it ends: output written out, an exit
 * turned into the status `run` exits with. `stop_id`, when set, is the
 * machine a SIGINT or SIGTERM stops. Returns the status, 0 for a plain
 * end, or 125 for an error, which is printed. */
/* `hull run` of a machine whose spec says (stdin true): this process's
 * stdin is the machine's command's. */
static int run_gives_input;

/* A read of stdin, `credit` bytes at most, sent on the run's channel, or
 * its end; 0 where the core has gone. */
static int give_input(int fd, uint32_t ch, size_t *credit, int *open)
{
	uint8_t  chunk[16384];
	hull_msg m = { 0 };
	int      sent;
	ssize_t  n = read(0, chunk, *credit < sizeof chunk ? *credit : sizeof chunk);

	if (n < 0 && (errno == EINTR || errno == EAGAIN))
		return 1;
	if (n > 0) {
		*credit -= (size_t)n;
		hull_msg_raw(&m, "(4:data(3:buf");
		hull_msg_atom(&m, chunk, (size_t)n);
		hull_msg_raw(&m, ")");
		hull_msg_channel(&m, ch);
		hull_msg_raw(&m, "(2:fd1:0))");
	} else {
		*open = 0;
		hull_msg_raw(&m, "(3:eof");
		hull_msg_channel(&m, ch);
		hull_msg_raw(&m, ")");
	}
	sent = hull_wire_send(fd, &m) == 0;
	hull_msg_free(&m);
	return sent;
}

static int follow_held(hull_wire *wire, uint32_t ch, const char *stop_id, const sigset_t *waiting)
{
	int    stopping = 0;
	int    input_open = run_gives_input;
	size_t credit = 0u;   /* stdin the core will take now */

	for (;;) {
		hull_sexpr_doc   body;
		hull_sexpr_form  value;
		long long        channel = -1;
		hull_wire_status status;

		if (interrupted && stop_id != NULL && !stopping) {
			stopping = 1;
			send_request(wire, "(4:stop", ch + 1u, stop_id, "(10:timeout_ms2:-1)");
		}
		status = hull_wire_next(wire, &body);
		if (status == HULL_WIRE_WAIT) {
			struct pollfd ready[2] = { { wire->fd, POLLIN, 0 }, { 0, POLLIN, 0 } };

			/* Read only while the core will take it, so a command that does
			 * not read holds whoever writes back, as a pipe would. */
			if (ppoll(ready, input_open && credit > 0u ? 2u : 1u, NULL, waiting) < 0 &&
			    errno == EINTR)
				continue;
			if (ready[1].revents != 0 && input_open)
				give_input(wire->fd, ch, &credit, &input_open);
			if (ready[0].revents == 0)
				continue;
			status = hull_wire_fill(wire);
			if (status == HULL_WIRE_OK || status == HULL_WIRE_WAIT)
				continue;
		}
		if (status != HULL_WIRE_OK) {
			fprintf(stderr, "hull: the core went away\n");
			return 125;
		}
		if (!hull_msg_find(&body, "ch", &value) || !hull_msg_long(&body, &value, &channel))
			continue;
		/* A stop refused names no machine to stop: the run was still in
		 * its pool's line, which leaving takes it out of. */
		if (stopping && channel == (long long)ch + 1 && hull_msg_is(&body, "error")) {
			fprintf(stderr, "hull: stopped while waiting for a slot of its pool\n");
			return 128 + (int)interrupted;
		}
		if (channel != (long long)ch)
			continue;
		if (hull_msg_is(&body, "data")) {
			hull_sexpr_form buf;
			hull_sexpr_form fd;

			if (hull_msg_find(&body, "buf", &buf) && hull_msg_find(&body, "fd", &fd))
				write_all(hull_sexpr_is(&body, &fd, "2") ? 2 : 1, body.data + buf.content,
				          buf.content_length);
		} else if (hull_msg_is(&body, "credit")) {
			long long bytes = 0;

			if (hull_msg_find(&body, "bytes", &value) && hull_msg_long(&body, &value, &bytes) &&
			    bytes > 0)
				credit += (size_t)bytes;
		} else if (hull_msg_is(&body, "lost")) {
			long long bytes = 0;

			/* The machine is not held back for a reader; one that falls
			 * behind by more than the core keeps is told what it missed. */
			if (hull_msg_find(&body, "bytes", &value))
				hull_msg_long(&body, &value, &bytes);
			fprintf(stderr, "hull: %lld bytes of output lost: this reader fell behind\n", bytes);
		} else if (hull_msg_is(&body, "exited")) {
			long long code = 0;
			long long sig  = 0;

			if (hull_msg_find(&body, "code", &value))
				hull_msg_long(&body, &value, &code);
			if (hull_msg_find(&body, "signal", &value))
				hull_msg_long(&body, &value, &sig);
			return sig != 0 ? 128 + (int)sig : (int)code;
		} else if (hull_msg_is(&body, "error")) {
			char reason[512] = "an error";

			if (hull_msg_find(&body, "reason", &value))
				hull_msg_string(&body, &value, reason, sizeof reason);
			fprintf(stderr, "hull: %s\n", reason);
			return refused_status(reason);
		} else if (hull_msg_is(&body, "eof") || hull_msg_is(&body, "done")) {
			return 0;
		}
	}
}

static int follow(hull_wire *wire, uint32_t ch, const char *stop_id)
{
	sigset_t waiting;
	int      status;

	if (stop_id == NULL) {
		sigprocmask(SIG_SETMASK, NULL, &waiting);
		return follow_held(wire, ch, NULL, &waiting);
	}
	hold_interrupts(&waiting);
	status = follow_held(wire, ch, stop_id, &waiting);
	sigprocmask(SIG_SETMASK, &waiting, NULL);
	return status;
}

/* The machine's id: its name in (machines ...), else its hostname, else
 * the file's directory's name, lowercased into a DNS label. */
static int machine_id(const hull_spec *spec, const hull_sexpr_form *machine, const char *name,
                      const char *base, char *out, size_t cap)
{
	hull_sexpr_form entry;
	const char     *from = name;
	char            hostname[64];
	size_t          n = 0u;

	if (from == NULL && hull_spec_find(spec, machine, "hostname", &entry)) {
		hull_sexpr_form head;
		hull_sexpr_form value;
		size_t          length;

		hull_sexpr_child(&spec->doc, &entry, &head);
		hull_sexpr_next(&spec->doc, &head, &value);
		if (hull_sexpr_value(&spec->doc, &value, (uint8_t *)hostname, sizeof hostname - 1u,
		                     &length) == HULL_SEXPR_OK) {
			hostname[length] = '\0';
			from = hostname;
		}
	}
	if (from == NULL) {
		from = strrchr(base, '/');
		from = from != NULL ? from + 1 : base;
	}
	for (; *from != '\0' && n + 1u < cap && n < 63u; from++) {
		char c = *from;

		if (c >= 'A' && c <= 'Z')
			c = (char)(c - 'A' + 'a');
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')))
			c = '-';
		if (c == '-' && (n == 0u || out[n - 1u] == '-'))
			continue;
		out[n++] = c;
	}
	while (n > 0u && out[n - 1u] == '-')
		n--;
	out[n] = '\0';
	return n != 0u;
}

/* --- run ---------------------------------------------------------------- */

/* --- secrets ------------------------------------------------------------- */

/*
 * J.3's sources, resolved here, as the user, before the run is sent: this
 * process has the user's terminal, where `exec:` and `age:` may prompt.
 *
 * - `file:PATH` is the file, PATH relative to the spec's directory;
 * - `exec:COMMAND` is what COMMAND writes to stdout, run by /bin/sh -c in
 *   the spec's directory, with this process's stdin and stderr;
 * - `age:PATH` is `age --decrypt` of the file, with `-i` and the file
 *   $HULL_AGE_IDENTITY names, if it names one; else age asks for the
 *   file's passphrase.
 *
 * A command that fails, by its status or a signal, fails the run. Each
 * value is at most SECRET_LIMIT, and they and the plan are one message.
 *
 * Where there is no terminal to prompt on -- hull-gui's runs, a script's
 * -- and $HULL_ASKPASS names a program, as ssh's SSH_ASKPASS does, the
 * command is given a terminal of its own, and whatever it reads there
 * with echo off, a passphrase, is asked of that program, its prompt the
 * text the command wrote before it: the program's stdout, less a newline,
 * is typed in, and its failure, a cancel, fails the run.
 * HULL_ASKPASS_REQUIRE=force asks it even where there is a terminal,
 * which hull-gui under qtty has but must not be written over.
 */
#define SECRET_LIMIT 65536u

/* What `fd` holds, to its end, into `out`: its length, or -1 when it is
 * more than SECRET_LIMIT or cannot be read. */
static long read_secret(int fd, uint8_t *out)
{
	size_t n = 0u;

	for (;;) {
		ssize_t got = read(fd, out + n, SECRET_LIMIT + 1u - n);

		if (got < 0 && errno == EINTR)
			continue;
		if (got < 0)
			return -1;
		if (got == 0)
			return (long)n;
		n += (size_t)got;
		if (n > SECRET_LIMIT)
			return -1;
	}
}

/* The program to ask a passphrase of, where there is no terminal to ask
 * on or HULL_ASKPASS_REQUIRE=force: $HULL_ASKPASS, or NULL to prompt as
 * a command does, on this process's terminal if it has one. */
static const char *askpass_program(void)
{
	const char *program = getenv("HULL_ASKPASS");
	const char *require = getenv("HULL_ASKPASS_REQUIRE");
	int         tty;

	if (program == NULL || program[0] == '\0')
		return NULL;
	if (require != NULL && strcmp(require, "force") == 0)
		return program;
	tty = open("/dev/tty", O_RDWR | O_NOCTTY | O_CLOEXEC);
	if (tty >= 0) {
		close(tty);
		return NULL;
	}
	return program;
}

#define ASKED_LIMIT 4096u

/* `program PROMPT`'s stdout into `answer`, less one newline: its length,
 * or -1 where it failed, as a cancel does, or said too much. */
static long ask(const char *program, const char *prompt, char *answer)
{
	char *argv[] = { (char *)program, (char *)prompt, NULL };
	int   pipe_fds[2];
	int   status;
	long  n = 0;
	pid_t child;

	if (pipe2(pipe_fds, O_CLOEXEC) != 0)
		return -1;
	child = fork();
	if (child == 0) {
		int none = open("/dev/null", O_RDONLY | O_CLOEXEC);

		if (none >= 0)
			dup2(none, 0);
		dup2(pipe_fds[1], 1);
		execvp(argv[0], argv);
		fprintf(stderr, "hull: HULL_ASKPASS %s: %s\n", program, strerror(errno));
		_exit(127);
	}
	close(pipe_fds[1]);
	for (;;) {
		ssize_t got;

		if (child < 0)
			break;
		got = read(pipe_fds[0], answer + n, ASKED_LIMIT - (size_t)n);
		if (got < 0 && errno == EINTR)
			continue;
		if (got <= 0)
			break;
		n += got;
		if ((size_t)n >= ASKED_LIMIT)
			break;
	}
	close(pipe_fds[0]);
	if (child < 0)
		return -1;
	while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0 || (size_t)n >= ASKED_LIMIT) {
		explicit_bzero(answer, ASKED_LIMIT);
		return -1;
	}
	if (n > 0 && answer[n - 1] == '\n')
		n--;
	return n;
}

/* Whether the terminal behind `master` reads with echo off: a passphrase
 * being read, as age, ssh, getpass and `read -s` read one. */
static int reading_unseen(int master)
{
	struct termios t;

	return tcgetattr(master, &t) == 0 && (t.c_lflag & ECHO) == 0;
}

/* What a command wrote on its terminal, said on stderr as text: its
 * control sequences (age's ESC [F ESC [K, which moves up and clears a
 * line) and carriage returns left out, since stderr may be a window's
 * output and not a terminal; the line it is on is kept in `line`, as
 * the prompt. `escape` carries a sequence across reads. */
static void say_plain(const char *chunk, size_t length, int *escape, char *line, size_t cap,
                      size_t *said)
{
	for (size_t k = 0u; k < length; k++) {
		unsigned char c = (unsigned char)chunk[k];

		if (*escape == 1) {
			*escape = c == '[' ? 2 : 0;
			continue;
		}
		if (*escape == 2) {
			if (c >= 0x40 && c <= 0x7e)
				*escape = 0;
			continue;
		}
		if (c == 0x1b)
			*escape = 1;
		else if (c == '\n' || c == '\t' || c >= 0x20)
			fputc(c, stderr);
		/* And the line it is on kept, as the prompt. */
		if (c == '\n' || c == '\r')
			*said = 0u;
		else if (*escape == 0 && c >= 0x20 && *said < cap - 1u)
			line[(*said)++] = (char)c;
	}
}

/* `argv`'s stdout, run in `dir` on a terminal of its own, a passphrase it
 * reads there asked of `program`. Its length, or -1 having said why. */
static long secret_asked(char *const argv[], const char *dir, const char *name, uint8_t *out,
                         const char *program)
{
	char  slave[128];
	char  line[512];
	char  answer[ASKED_LIMIT + 1u];
	int   pipe_fds[2] = { -1, -1 };
	int   master;
	int   status = 0;
	int   fresh = 1;
	int   refused = 0;
	int   too_much = 0;
	int   escape = 0;
	long  n = 0;
	size_t said = 0u;
	pid_t child;

	master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
	if (master < 0 || grantpt(master) != 0 || unlockpt(master) != 0 ||
	    ptsname_r(master, slave, sizeof slave) != 0 || pipe2(pipe_fds, O_CLOEXEC) != 0) {
		fprintf(stderr, "hull: secret %s: no terminal to give it: %s\n", name, strerror(errno));
		if (master >= 0)
			close(master);
		if (pipe_fds[0] >= 0)
			close(pipe_fds[0]);
		return -1;
	}
	child = fork();
	if (child == 0) {
		int fd;

		setsid();
		fd = open(slave, O_RDWR);
		if (fd < 0 || ioctl(fd, TIOCSCTTY, 0) != 0)
			_exit(126);
		dup2(fd, 0);
		dup2(pipe_fds[1], 1);
		dup2(fd, 2);
		if (dir != NULL && chdir(dir) != 0) {
			fprintf(stderr, "hull: secret %s: %s: %s\n", name, dir, strerror(errno));
			_exit(126);
		}
		execvp(argv[0], argv);
		fprintf(stderr, "hull: secret %s: %s: %s\n", name, argv[0], strerror(errno));
		_exit(127);
	}
	close(pipe_fds[1]);
	while (child > 0 && pipe_fds[0] >= 0) {
		struct pollfd fds[2] = { { pipe_fds[0], POLLIN, 0 }, { master, POLLIN, 0 } };
		int           ready = poll(fds, master >= 0 ? 2 : 1, 100);
		char          chunk[512];
		ssize_t       got;

		if (ready < 0 && errno == EINTR)
			continue;
		if (ready < 0)
			break;
		if (fds[0].revents != 0) {
			got = read(pipe_fds[0], out + n, SECRET_LIMIT + 1u - (size_t)n);
			if (got < 0 && errno == EINTR)
				continue;
			if (got <= 0) {
				close(pipe_fds[0]);
				pipe_fds[0] = -1;
				continue;
			}
			n += got;
			if ((size_t)n > SECRET_LIMIT) {
				too_much = 1;
				kill(-child, SIGTERM);
				close(pipe_fds[0]);
				pipe_fds[0] = -1;
				continue;
			}
		}
		if (master >= 0 && fds[1].revents != 0) {
			/* What it says on its terminal is said on ours. */
			got = read(master, chunk, sizeof chunk);
			if (got < 0 && errno == EINTR)
				continue;
			if (got <= 0) {
				close(master);
				master = -1;
				continue;
			}
			say_plain(chunk, (size_t)got, &escape, line, sizeof line, &said);
			fresh = 1;
			continue;
		}
		/* Quiet a tenth of a second, reading with echo off, and not yet
		 * answered since it last spoke: it waits for a passphrase. */
		if (ready == 0 && master >= 0 && fresh && reading_unseen(master)) {
			char prompt[sizeof line + 160u];
			long given;

			line[said] = '\0';
			while (said > 0u && line[said - 1u] == ' ')
				line[--said] = '\0';
			snprintf(prompt, sizeof prompt, "secret %s: %s", name,
			         said > 0u ? line : "passphrase");
			fputc('\n', stderr);
			given = ask(program, prompt, answer);
			if (given < 0) {
				refused = 1;
				kill(-child, SIGTERM);
				close(master);
				master = -1;
				continue;
			}
			answer[given++] = '\n';
			if (write(master, answer, (size_t)given) != given)
				refused = 1;
			explicit_bzero(answer, sizeof answer);
			fresh = 0;
			said = 0u;
		}
	}
	if (pipe_fds[0] >= 0)
		close(pipe_fds[0]);
	/* What it said last, as it failed, is said too. */
	while (master >= 0) {
		struct pollfd fd = { master, POLLIN, 0 };
		char          chunk[512];
		ssize_t       got = poll(&fd, 1, 200) > 0 ? read(master, chunk, sizeof chunk) : 0;

		if (got <= 0)
			break;
		say_plain(chunk, (size_t)got, &escape, line, sizeof line, &said);
	}
	if (master >= 0)
		close(master);
	if (child > 0)
		while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
		}
	if (child < 0) {
		fprintf(stderr, "hull: secret %s: %s cannot be run\n", name, argv[0]);
		return -1;
	}
	if (refused) {
		fprintf(stderr, "hull: secret %s: its passphrase was not given (HULL_ASKPASS %s)\n",
		        name, program);
		return -1;
	}
	if (too_much) {
		fprintf(stderr, "hull: secret %s: more than %u bytes\n", name, SECRET_LIMIT);
		return -1;
	}
	if (WIFSIGNALED(status) || WEXITSTATUS(status) != 0) {
		fprintf(stderr, "hull: secret %s: %s %s %d\n", name, argv[0],
		        WIFSIGNALED(status) ? "was killed by signal" : "exited",
		        WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status));
		return -1;
	}
	return n;
}

/* `argv`'s stdout, run in `dir`. Its length, or -1 having said why. */
static long secret_from(char *const argv[], const char *dir, const char *name, uint8_t *out)
{
	const char *program = askpass_program();
	int         pipe_fds[2];
	int         status;
	long        n;
	pid_t       child;

	if (program != NULL)
		return secret_asked(argv, dir, name, out, program);
	if (pipe2(pipe_fds, O_CLOEXEC) != 0)
		return -1;
	child = fork();
	if (child == 0) {
		dup2(pipe_fds[1], 1);
		if (dir != NULL && chdir(dir) != 0) {
			fprintf(stderr, "hull: secret %s: %s: %s\n", name, dir, strerror(errno));
			_exit(126);
		}
		execvp(argv[0], argv);
		fprintf(stderr, "hull: secret %s: %s: %s\n", name, argv[0], strerror(errno));
		_exit(127);
	}
	close(pipe_fds[1]);
	n = child > 0 ? read_secret(pipe_fds[0], out) : -1;
	close(pipe_fds[0]);
	if (child > 0)
		while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
		}
	if (child < 0) {
		fprintf(stderr, "hull: secret %s: %s cannot be run\n", name, argv[0]);
		return -1;
	}
	if (n < 0) {
		fprintf(stderr, "hull: secret %s: more than %u bytes\n", name, SECRET_LIMIT);
		return -1;
	}
	if (WIFSIGNALED(status) || WEXITSTATUS(status) != 0) {
		fprintf(stderr, "hull: secret %s: %s %s %d\n", name, argv[0],
		        WIFSIGNALED(status) ? "was killed by signal" : "exited",
		        WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status));
		return -1;
	}
	return n;
}

/* One secret's value from its source. Its length, or -1 having said why. */
static long resolve_secret(const hull_sexpr_doc *doc, const char *name, const char *source,
                           const char *dir, uint8_t *out)
{
	const char *identity = getenv("HULL_AGE_IDENTITY");
	char       *path;
	long        n;

	if (strncmp(source, "exec:", 5u) == 0) {
		char *argv[] = { "/bin/sh", "-c", (char *)source + 5, NULL };

		return secret_from(argv, dir, name, out);
	}
	if (strncmp(source, "file:", 5u) != 0 && strncmp(source, "age:", 4u) != 0) {
		fprintf(stderr, "hull: secret %s: %s is not a source\n", name, source);
		return -1;
	}
	path = hull_access_path(doc, strchr(source, ':') + 1);
	if (path == NULL)
		return -1;
	if (source[0] == 'a') {
		char *with[]    = { "age", "--decrypt", "-i", (char *)identity, "--", path, NULL };
		char *without[] = { "age", "--decrypt", "--", path, NULL };

		n = secret_from(identity != NULL && identity[0] != '\0' ? with : without, dir, name,
		                out);
	} else {
		int fd = open(path, O_RDONLY | O_CLOEXEC);

		n = fd >= 0 ? read_secret(fd, out) : -1;
		if (fd < 0)
			fprintf(stderr, "hull: secret %s: %s: %s\n", name, path, strerror(errno));
		else if (n < 0)
			fprintf(stderr, "hull: secret %s: %s: more than %u bytes, or unreadable\n", name,
			        path, SECRET_LIMIT);
		if (fd >= 0)
			close(fd);
	}
	free(path);
	return n;
}

/* `(secrets (NAME VALUE) ...)` for the plan's machine, onto `m`: 0, or -1
 * having said why. A machine with none adds nothing. */
static int add_secrets(hull_msg *m, const uint8_t *plan, size_t length)
{
	static uint8_t  value[SECRET_LIMIT + 1u];
	hull_sexpr_doc  doc;
	hull_sexpr_form machine;
	hull_sexpr_form top;
	hull_sexpr_form secrets;
	hull_sexpr_form item;
	hull_sexpr_form name_form;
	char           *dir;
	int             more;
	int             result = 0;

	if (!hull_access_machine(&doc, plan, length, &machine) ||
	    !hull_access_find(&doc, &machine, "secrets", &secrets))
		return 0;
	hull_sexpr_first(&doc, &top);
	dir = hull_access_value(&doc, &top, "base");
	hull_msg_raw(m, "(7:secrets");
	hull_sexpr_child(&doc, &secrets, &item);
	for (more = hull_sexpr_next(&doc, &item, &item); more && result == 0;
	     more = hull_sexpr_next(&doc, &item, &item)) {
		char *name   = hull_sexpr_child(&doc, &item, &name_form) ?
		               hull_access_text(&doc, &name_form) : NULL;
		char *source = hull_access_value(&doc, &item, "source");
		char *expose = hull_access_value(&doc, &item, "expose");
		long  n      = name != NULL && source != NULL ?
		               resolve_secret(&doc, name, source, dir, value) : -1;

		if (n < 0) {
			result = -1;
		} else {
			if (expose != NULL && strcmp(expose, "env") == 0)
				fprintf(stderr, "hull: warning: secret %s is in the machine's environment, "
				        "where every process of it can read it\n", name);
			hull_msg_raw(m, "(");
			hull_msg_text(m, name);
			hull_msg_atom(m, value, (size_t)n);
			hull_msg_raw(m, ")");
		}
		free(name);
		free(source);
		free(expose);
	}
	hull_msg_raw(m, ")");
	free(dir);
	return result;
}

/* Appendix D's names, drawn over the whole file, which a run of one of
 * its machines needs as much as a run of all: each sibling on a segment
 * hull addresses is named to it, whether or not this run starts it. 0,
 * else 125 having said why. */
static int draw_names(options *o, const hull_spec *spec, hull_names *names)
{
	static hull_sexpr_form machines[HULL_NAMES_MEMBERS];
	static char            id_text[HULL_NAMES_MEMBERS][64];
	const char            *ids[HULL_NAMES_MEMBERS];
	unsigned               count = 0u;

	if (spec->has_machine) {
		machines[count] = spec->machine;
		if (!machine_id(spec, &machines[count], NULL, o->base, id_text[count], sizeof id_text[0]))
			id_text[count][0] = '\0';
		ids[count] = id_text[count];
		count++;
	} else if (spec->has_machines) {
		hull_sexpr_form entry;

		hull_sexpr_child(&spec->doc, &spec->machines, &entry);
		while (hull_sexpr_next(&spec->doc, &entry, &entry) && count < HULL_NAMES_MEMBERS) {
			hull_sexpr_form key;
			char            name[64];
			size_t          length;

			hull_sexpr_child(&spec->doc, &entry, &key);
			if (hull_sexpr_value(&spec->doc, &key, (uint8_t *)name, sizeof name - 1u,
			                     &length) != HULL_SEXPR_OK)
				continue;
			name[length] = '\0';
			machines[count] = entry;
			if (!machine_id(spec, &entry, name, o->base, id_text[count], sizeof id_text[0]))
				id_text[count][0] = '\0';
			ids[count] = id_text[count];
			count++;
		}
	}
	if (hull_names_draw(names, spec, machines, ids, count) != 0) {
		fprintf(stderr, "%s: %s\n", o->file, names->reason);
		return 125;
	}
	return 0;
}

/* `plan` with the plan's `(names ...)` for machine `id` from `names`
 * added: "names" sorts after "machine" and before what the core adds, so
 * it goes last. 0, or -1 where the plan has no room for it. */
/* `(screen (display D) (xauthority F)?)` at the plan's end, from this
 * process's DISPLAY and XAUTHORITY; nothing where DISPLAY is not set.
 * Where XAUTHORITY is not, ~/.Xauthority if it is there, as Xlib reads it:
 * a phone's emulator has a HOME of its own, whose file is not the user's,
 * and one refused by the display waits for it without a word. */
static int add_screen(hull_plan *plan)
{
	const char *display = getenv("DISPLAY");
	const char *authority = getenv("XAUTHORITY");
	const char *home = getenv("HOME");
	char        own[4097];
	char        entry[4600];
	int         n;

	if (display == NULL || display[0] == '\0')
		return 0;
	if ((authority == NULL || authority[0] == '\0') && home != NULL && home[0] == '/') {
		n = snprintf(own, sizeof own, "%s/.Xauthority", home);
		if (n > 0 && (size_t)n < sizeof own && access(own, R_OK) == 0)
			authority = own;
	}
	if (strlen(display) > 200u || (authority != NULL && strlen(authority) > 4096u))
		return -1;
	n = snprintf(entry, sizeof entry, "(6:screen(7:display%zu:%s)", strlen(display), display);
	if (authority != NULL && authority[0] != '\0')
		n += snprintf(entry + n, sizeof entry - (size_t)n, "(10:xauthority%zu:%s)",
		              strlen(authority), authority);
	n += snprintf(entry + n, sizeof entry - (size_t)n, "))");
	if (plan->canonical_length == 0u ||
	    plan->canonical_length - 1u + (size_t)n > sizeof plan->canonical)
		return -1;
	memcpy(plan->canonical + plan->canonical_length - 1u, entry, (size_t)n);
	plan->canonical_length += (uint32_t)(n - 1);
	return 0;
}

static int add_broker(hull_plan *plan, const char *pool, const hull_pool *given, int board,
                      const options *o);

/* `(under ID)`, at the plan's end, before any (wait N). */
static int add_under(hull_plan *plan, const char *id)
{
	char   entry[96];
	size_t n;

	if (strlen(id) > 40u)
		return -1;
	n = (size_t)snprintf(entry, sizeof entry, "(5:under%zu:%s))", strlen(id), id);
	if (plan->canonical_length == 0u ||
	    plan->canonical_length - 1u + n > sizeof plan->canonical)
		return -1;
	memcpy(plan->canonical + plan->canonical_length - 1u, entry, n);
	plan->canonical_length += (uint32_t)(n - 1u);
	return 0;
}

/* `(wait N)`, seconds, last in the plan, which no key sorts after. */
static int add_wait(hull_plan *plan, long long seconds)
{
	char   entry[40];
	size_t n;

	snprintf(entry, sizeof entry, "%lld", seconds);
	n = (size_t)snprintf(entry, sizeof entry, "(4:wait%zu:%lld))", strlen(entry), seconds);
	if (plan->canonical_length == 0u ||
	    plan->canonical_length - 1u + n > sizeof plan->canonical)
		return -1;
	memcpy(plan->canonical + plan->canonical_length - 1u, entry, n);
	plan->canonical_length += (uint32_t)(n - 1u);
	return 0;
}

static int add_names(hull_plan *plan, const hull_names *names, const char *id)
{
	unsigned member;
	long     n;

	for (member = 0u; member < HULL_NAMES_MEMBERS && strcmp(names->ids[member], id) != 0; member++)
		;
	if (member == HULL_NAMES_MEMBERS || plan->canonical_length == 0u)
		return 0;
	n = hull_names_entry(names, member, plan->canonical + plan->canonical_length - 1u,
	                     sizeof plan->canonical - plan->canonical_length);
	if (n < 0)
		return -1;
	if (n > 0) {
		plan->canonical_length += (uint32_t)n;
		plan->canonical[plan->canonical_length - 1u] = ')';
	}
	return 0;
}

/* Whether `machine` names `segment` in its (segments ...). */
static int on_segment(const hull_sexpr_doc *doc, const hull_sexpr_form *machine,
                      const char *segment)
{
	hull_sexpr_form segments;
	hull_sexpr_form item;
	int             on = 0;

	if (!hull_access_find(doc, machine, "segments", &segments))
		return 0;
	hull_sexpr_child(doc, &segments, &item);
	while (!on && hull_sexpr_next(doc, &item, &item)) {
		char *name = hull_access_segment_name(doc, &item);

		on = name != NULL && strcmp(name, segment) == 0;
		free(name);
	}
	return on;
}

/* A notice on stderr for each link the spec impairs or tampers with, as
 * for what a plan emulates: the core applies it from the machine's first
 * frame, which nothing in the machine's own output shows, and only
 * `hull segment` counts what it does (Appendix D). */
static void link_notices(const options *o, const char *shown, const uint8_t *plan, size_t length)
{
	static const char *const which[2] = { "impair", "tamper" };
	static const char *const done[2]  = { "impaired", "tampered with" };
	hull_sexpr_doc           doc;
	hull_sexpr_form          machine;

	if (!hull_access_machine(&doc, plan, length, &machine))
		return;
	for (int kind = 0; kind < 2; kind++) {
		hull_sexpr_form group;
		hull_sexpr_form link;

		if (!hull_access_find(&doc, &machine, which[kind], &group))
			continue;
		hull_sexpr_child(&doc, &group, &link);
		while (hull_sexpr_next(&doc, &link, &link)) {
			hull_sexpr_form name;
			hull_sexpr_form way;
			char            segment[64];
			size_t          size;
			int             out = 0;
			int             in  = 0;

			if (link.kind != HULL_SEXPR_LIST || !hull_sexpr_child(&doc, &link, &name) ||
			    hull_sexpr_value(&doc, &name, (uint8_t *)segment, sizeof segment - 1u,
			                     &size) != HULL_SEXPR_OK)
				continue;
			segment[size] = '\0';
			for (way = name; hull_sexpr_next(&doc, &way, &way);) {
				hull_sexpr_form head;

				if (way.kind == HULL_SEXPR_LIST && hull_sexpr_child(&doc, &way, &head)) {
					in  |= hull_sexpr_is(&doc, &head, "in");
					out |= hull_sexpr_is(&doc, &head, "out");
				}
			}
			/* A link of a segment the machine is not on, the core refuses. */
			if ((in || out) && on_segment(&doc, &machine, segment))
				fprintf(stderr,
				        "%s: %s: segment %s %s %s from the first frame; hull segment %s "
				        "counts it\n",
				        o->file, shown, segment, done[kind],
				        in && out ? "both ways" : out ? "on the way out" : "on the way in",
				        segment);
		}
	}
}

/* One machine planned, and its run's request built on channel `ch`: the
 * plan, the names of its addressed segments, and the secrets it asks
 * for, which may prompt. 0, else 125 having said why; nothing is started. */
static int prepare_run(options *o, const hull_registry *registry, hull_spec *spec,
                       const hull_sexpr_form *machine, const char *name,
                       const hull_names *names, uint32_t ch, hull_msg *request, char *id,
                       size_t id_cap)
{
	static hull_plan plan;
	hull_choice      choice;
	const char      *reason = NULL;
	const char      *shown  = name != NULL ? name : "machine";
	report           r;
	hull_plan_status planned;

	if (!machine_id(spec, machine, name, o->base, id, id_cap)) {
		fprintf(stderr, "%s: name the machine with (hostname ...)\n", o->file);
		return 125;
	}
	if (hull_registry_choose(registry, spec, machine,
	                         o->backend_count != 0u ? o->backends[0] : NULL, &choice,
	                         &reason) != HULL_REGISTRY_OK) {
		fprintf(stderr, "%s: %s: %s\n", o->file, shown, reason);
		return 125;
	}
	memset(&r, 0, sizeof r);
	r.options  = o;
	r.spec     = spec;
	r.machine  = shown;
	r.choice   = &choice;
	planned = hull_plan_build(&plan, spec, machine, name, o->base, &choice,
	                          registry->host_arch, o->tokens, print_resolution, &r);
	if (planned == HULL_PLAN_REJECTED && root_changed(&r))
		return 77;
	if (planned == HULL_PLAN_OK) {
		const char *field = NULL;
		const char *rootless = rootless_honours(registry, &plan, &field);

		if (rootless != NULL) {
			fprintf(stderr, "%s: %s on %s (%s): not run: root mode is not offered for %s: %s "
			        "honours it without root\n", o->file, shown,
			        choice.engine->caps->engine_name, choice.class_name, field, rootless);
			return 125;
		}
	}
	if (planned != HULL_PLAN_OK) {
		fprintf(stderr, "%s: %s on %s (%s): not run: %s\n", o->file, shown,
		        choice.engine->caps->engine_name, choice.class_name,
		        planned == HULL_PLAN_REJECTED ? "the plan is rejected" : "it could not be planned");
		return 125;
	}
	{
		const hull_engine_ops *ops = choice.engine->ops;

		if (ops->create == NULL || ops->start == NULL || ops->stop == NULL ||
		    ops->destroy == NULL) {
			fprintf(stderr, "%s: %s: the %s engine cannot run a machine yet\n", o->file,
			        shown, choice.engine->caps->engine_name);
			return 125;
		}
	}

	if (add_names(&plan, names, id) != 0) {
		fprintf(stderr, "%s: %s: not run: its segments' names do not fit in its plan\n", o->file,
		        shown);
		return 125;
	}
	/* (display window): this run's own X display, and its authority,
	 * as `(screen ...)`, which sorts after root and before under, the
	 * core's being whoever started it. None where DISPLAY is not set,
	 * which the engine then says. */
	/* A phone's too, window or not: its emulator renders on the host's
	 * GPU through the display, drawing nothing on it. */
	if ((memmem(plan.canonical, plan.canonical_length, "(7:display6:window)", 19u) != NULL ||
	     memmem(plan.canonical, plan.canonical_length, "(5:class6:mobile)", 17u) != NULL) &&
	    add_screen(&plan) != 0) {
		fprintf(stderr, "%s: %s: not run: its display does not fit in its plan\n", o->file,
		        shown);
		return 125;
	}
	/* A run placed on a host has its place, the pool's, and is there
	 * the far core's like any other: the pool is this host's word. */
	if (is_placed) {
		hull_sexpr_doc  doc;
		hull_sexpr_form machine_form;
		hull_sexpr_form entry;

		if (hull_access_machine(&doc, plan.canonical, plan.canonical_length, &machine_form) &&
		    hull_access_find(&doc, &machine_form, "pool", &entry)) {
			memmove(plan.canonical + entry.offset, plan.canonical + entry.offset + entry.extent,
			        plan.canonical_length - entry.offset - entry.extent);
			plan.canonical_length -= entry.extent;
		}
	}
	/* A pool of a broker's is asked here (section 4.12). */
	int broker_given = 0;

	{
		hull_sexpr_doc   doc;
		hull_sexpr_form  machine_form;
		char            *pool = NULL;
		static hull_pool given;

		if (!remote_given &&
		    hull_access_machine(&doc, plan.canonical, plan.canonical_length, &machine_form))
			pool = hull_access_value(&doc, &machine_form, "pool");
		if (pool != NULL && hull_pool_read(pool, &given) == 0 && given.broker[0] != '\0') {
			int status = add_broker(&plan, pool, &given,
			                        strcmp(choice.engine->caps->engine_name, "board") == 0, o);

			free(pool);
			if (status != 0)
				return status;
			broker_given = 1;
		} else {
			free(pool);
		}
	}
	/* A slot of a lease's, `(under ID)`, which sorts after root and
	 * before wait (section 4.12). */
	if (!broker_given && o->lease != NULL && add_under(&plan, o->lease) != 0) {
		fprintf(stderr, "%s: %s: not run: its lease does not fit in its plan\n", o->file, shown);
		return 125;
	}
	/* A slot of its pool waited for so long, or not at all, where the
	 * core would otherwise wait for one for ever (section 4.12): last,
	 * as no key sorts after it. */
	if (!broker_given && o->wait >= 0 && add_wait(&plan, o->wait) != 0) {
		fprintf(stderr, "%s: %s: not run: its wait does not fit in its plan\n", o->file, shown);
		return 125;
	}
	link_notices(o, shown, plan.canonical, plan.canonical_length);

	/* Before the core is reached, and before SIGINT would stop a machine:
	 * a command asked for a secret may prompt, and ^C there ends this. */
	hull_msg_raw(request, "(3:run");
	hull_msg_channel(request, ch);
	hull_msg_raw(request, "(7:machine");
	hull_msg_text(request, id);
	hull_msg_raw(request, ")");
	hull_msg_bytes(request, plan.canonical, plan.canonical_length);
	if (add_secrets(request, plan.canonical, plan.canonical_length) != 0) {
		fprintf(stderr, "%s: %s: not run: a secret could not be had\n", o->file, shown);
		return 125;
	}
	hull_msg_raw(request, ")");
	return 0;
}

/* --- run, a whole file --------------------------------------------------- */

#define LINE_CAP 4096u

/* One machine of a whole file's run: its channel is 1 + 2 * its place,
 * its stop's the one after, and its readiness is asked on PROBE_CHANNEL +
 * 2 * its place. */
typedef struct member {
	char      id[64];
	char      name[64];
	int       ended;
	int       status;
	int       sent;          /* its run asked of the core */
	int       up;            /* started, and ready where it says how */
	int       ready;         /* it says how, with (ready ...) */
	int       probing;       /* its (ready ...) is being asked */
	unsigned  port;          /* (ready (port N)): a dial, not a command */
	long long interval_ms;
	long long timeout_ms;
	int       ends_run;      /* the run ends as it does */
	int       completes;     /* what is after it waits for its end, with 0 */
	long long next_ms;       /* when it is asked next, once started */
	long long until_ms;      /* when it is given up on, once started */
	char      said[160];     /* what the command running now said, its end */
	char      last[256];     /* why it was not ready, the last time asked */
	size_t    held[2];       /* a line not yet ended, per stream */
	uint8_t   line[2][LINE_CAP];
} member;

#define PROBE_CHANNEL (1u + 2u * HULL_NAMES_MEMBERS)

/* `hull up -d`: the end of a pipe its first process waits on, told once
 * every machine is up, and the machines' output dropped, `hull logs` having
 * it. -1 in a run that has a terminal. */
static int up_told = -1;
static int up_detached;

/* What a member wrote, a line at a time, each behind its name: so that
 * two machines writing at once do not split each other's lines. A line
 * longer than LINE_CAP goes in pieces, each prefixed. */
static void member_write(member *m, int width, int stream, const uint8_t *data, size_t n,
                         int flush)
{
	FILE *to = stream == 2 ? stderr : stdout;

	if (up_detached)
		return;
	for (size_t i = 0u; i <= n; i++) {
		int  end_of_data = i == n;
		int  newline     = !end_of_data && data[i] == '\n';

		if (!end_of_data && !newline)
			m->line[stream - 1][m->held[stream - 1]++] = data[i];
		if (newline || m->held[stream - 1] == LINE_CAP ||
		    (end_of_data && flush && m->held[stream - 1] != 0u)) {
			fprintf(to, "%-*s | %.*s\n", width, m->name, (int)m->held[stream - 1],
			        (const char *)m->line[stream - 1]);
			m->held[stream - 1] = 0u;
		}
	}
	fflush(to);
}

static long long seconds_of(const char *text);

static long long monotonic_ms(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

/* A machine's (ready ...), read before the file's text is let go: the
 * exec its command is, or the dial its port is, sent each time it is
 * asked, and how often and for how long. 1s and 5m where it does not say:
 * a machine is asked again soon, and one that boots a whole system has
 * time to. */
static int ready_of(const hull_spec *spec, const hull_sexpr_form *entry, member *m,
                    unsigned place, hull_msg *probe)
{
	hull_sexpr_form ready;
	hull_sexpr_form command;
	hull_sexpr_form word;
	hull_sexpr_form found;
	char            text[4096];
	size_t          length;

	m->interval_ms = 1000;
	m->timeout_ms  = 300000;
	if (!hull_spec_find(spec, entry, "ready", &ready))
		return 0;
	m->ready = 1;
	if (hull_spec_find(spec, &ready, "interval", &found) &&
	    hull_sexpr_child(&spec->doc, &found, &word) && hull_sexpr_next(&spec->doc, &word, &word) &&
	    hull_sexpr_value(&spec->doc, &word, (uint8_t *)text, sizeof text - 1u, &length) ==
	    HULL_SEXPR_OK) {
		text[length] = '\0';
		m->interval_ms = seconds_of(text) * 1000;
	}
	if (hull_spec_find(spec, &ready, "timeout", &found) &&
	    hull_sexpr_child(&spec->doc, &found, &word) && hull_sexpr_next(&spec->doc, &word, &word) &&
	    hull_sexpr_value(&spec->doc, &word, (uint8_t *)text, sizeof text - 1u, &length) ==
	    HULL_SEXPR_OK) {
		text[length] = '\0';
		m->timeout_ms = seconds_of(text) * 1000;
	}
	if (hull_spec_find(spec, &ready, "ended", &found) &&
	    hull_sexpr_child(&spec->doc, &found, &word) && hull_sexpr_next(&spec->doc, &word, &word)) {
		/* Up once it has ended 0, which its end says: nothing to ask. */
		m->ready = hull_sexpr_is(&spec->doc, &word, "true");
		m->completes = m->ready;
		return 0;
	}
	if (hull_spec_find(spec, &ready, "port", &found) &&
	    hull_sexpr_child(&spec->doc, &found, &word) && hull_sexpr_next(&spec->doc, &word, &word) &&
	    hull_sexpr_value(&spec->doc, &word, (uint8_t *)text, sizeof text - 1u, &length) ==
	    HULL_SEXPR_OK) {
		text[length] = '\0';
		m->port = (unsigned)strtoul(text, NULL, 10);
		hull_msg_raw(probe, "(4:dial");
		hull_msg_channel(probe, PROBE_CHANNEL + 2u * place);
		hull_msg_raw(probe, "(7:machine");
		hull_msg_text(probe, m->id);
		hull_msg_raw(probe, ")(4:port");
		hull_msg_number(probe, (long long)m->port);
		hull_msg_raw(probe, "))");
		return probe->failed ? -1 : 0;
	}
	hull_spec_find(spec, &ready, "command", &command);
	hull_msg_raw(probe, "(4:exec(4:argv");
	hull_sexpr_child(&spec->doc, &command, &word);
	while (hull_sexpr_next(&spec->doc, &word, &word)) {
		if (hull_sexpr_value(&spec->doc, &word, (uint8_t *)text, sizeof text - 1u, &length) !=
		    HULL_SEXPR_OK) {
			fprintf(stderr, "hull: %s: a word of its ready command is too long\n", m->name);
			return -1;
		}
		hull_msg_atom(probe, (const uint8_t *)text, length);
	}
	hull_msg_raw(probe, ")");
	hull_msg_channel(probe, PROBE_CHANNEL + 2u * place);
	hull_msg_raw(probe, "(7:machine");
	hull_msg_text(probe, m->id);
	hull_msg_raw(probe, ")(3:tty5:false))");
	return probe->failed ? -1 : 0;
}

/* Each machine not yet started whose (after ...) are all up, started;
 * -1 when a run could not be sent. */
static int start_ready(hull_wire *wire, member *members, hull_msg *requests, unsigned count,
                       uint8_t (*waits)[HULL_NAMES_MEMBERS / 8u])
{
	for (unsigned i = 0u; i < count; i++) {
		int held = 0;

		if (members[i].sent || members[i].ended)
			continue;
		for (unsigned j = 0u; j < count && !held; j++)
			held = (waits[i][j / 8u] >> (j % 8u) & 1u) && !members[j].up;
		if (held)
			continue;
		members[i].sent = 1;
		if (requests[i].failed || hull_wire_send(wire->fd, &requests[i]) != 0) {
			fprintf(stderr, "hull: the run of %s could not be sent\n", members[i].name);
			return -1;
		}
		hull_msg_free(&requests[i]);
	}
	return 0;
}

/* A machine is up: what waited on it alone may start. */
static int now_up(hull_wire *wire, member *members, hull_msg *requests, unsigned count,
                  uint8_t (*waits)[HULL_NAMES_MEMBERS / 8u], member *m)
{
	m->up = 1;
	return start_ready(wire, members, requests, count, waits);
}

/* What a command asking a machine's readiness said, its last bytes, so
 * that a machine not ready can say why. */
static void probe_said(member *m, const uint8_t *data, size_t n)
{
	size_t have = strlen(m->said);
	size_t room = sizeof m->said - 1u;

	if (n >= room) {
		data += n - room;
		n = room;
		have = 0u;
	} else if (have + n > room) {
		memmove(m->said, m->said + (have + n - room), room - n);
		have = room - n;
	}
	memcpy(m->said + have, data, n);
	m->said[have + n] = '\0';
}

/* A file `hull up` runs, held while it does: hull/up/HASH of its path in
 * the runtime directory, locked, its process's pid in it. An open file, or
 * -1 with it said. */
static int up_file(const char *file)
{
	char               real[PATH_MAX];
	char               leaf[64];
	char               path[4200];
	unsigned long long hash = 14695981039346656037ull;   /* FNV-1a */
	int                fd;

	if (realpath(file, real) == NULL) {
		fprintf(stderr, "hull: %s: %s\n", file, strerror(errno));
		return -1;
	}
	for (const char *c = real; *c != '\0'; c++)
		hash = (hash ^ (unsigned char)*c) * 1099511628211ull;
	if (!runtime_path(path, sizeof path, "")) {
		fprintf(stderr, "hull: no runtime directory\n");
		return -1;
	}
	mkdir(path, 0700);
	runtime_path(path, sizeof path, "up");
	mkdir(path, 0700);
	snprintf(leaf, sizeof leaf, "up/%016llx", hash);
	runtime_path(path, sizeof path, leaf);
	if ((fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600)) < 0)
		fprintf(stderr, "hull: %s: %s\n", path, strerror(errno));
	return fd;
}

/* `hull up`'s hold on its file, -d's second process made for it where
 * asked: 0 to go on and run it, -1 with `*status` this process's end. */
static int up_begin(const char *file, int detach, int *status)
{
	int  fd = up_file(file);
	int  ends[2] = { -1, -1 };
	char text[24];
	char told = 0;

	*status = 125;
	if (fd < 0)
		return -1;
	if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
		fprintf(stderr, "%s: it is up already: `hull down` stops it\n", file);
		close(fd);
		return -1;
	}
	if (detach) {
		pid_t child;

		if (pipe2(ends, O_CLOEXEC) != 0 || (child = fork()) < 0) {
			fprintf(stderr, "hull: up: %s\n", strerror(errno));
			return -1;
		}
		if (child > 0) {
			int said = 0;

			close(ends[1]);
			close(fd);
			if (read(ends[0], &told, 1u) == 1) {
				fprintf(stderr, "%s: up: `hull ps` lists it, `hull logs NAME` has its output, "
				        "`hull down` stops it\n", file);
				*status = 0;
				return -1;
			}
			while (waitpid(child, &said, 0) < 0 && errno == EINTR)
				;
			*status = WIFEXITED(said) ? WEXITSTATUS(said) : 125;
			return -1;
		}
		setsid();
		close(ends[0]);
		up_told = ends[1];
		up_detached = 1;
	}
	snprintf(text, sizeof text, "%ld\n", (long)getpid());
	if (ftruncate(fd, 0) != 0 || pwrite(fd, text, strlen(text), 0) < 0) {
		/* `hull down` then says whom it cannot name */
	}
	/* Held open, and so locked, until this process ends. */
	return 0;
}

/* `hull down`: what `hull up` of `file` runs, stopped, as an interrupt at
 * its terminal stops it, each machine given its grace. */
static int down(const char *file)
{
	int     fd = up_file(file);
	char    text[24] = "";
	char    path[64];
	char    comm[32] = "";
	long    pid;
	FILE   *in;

	if (fd < 0)
		return 125;
	if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
		fprintf(stderr, "%s: not up\n", file);
		close(fd);
		return 0;
	}
	if (pread(fd, text, sizeof text - 1u, 0) <= 0 || (pid = strtol(text, NULL, 10)) <= 1) {
		fprintf(stderr, "%s: up, by a process that has not said which\n", file);
		close(fd);
		return 125;
	}
	/* The lock says one holds it, and its name that the pid is still it. */
	snprintf(path, sizeof path, "/proc/%ld/comm", pid);
	if ((in = fopen(path, "re")) != NULL) {
		(void)!fgets(comm, sizeof comm, in);
		fclose(in);
	}
	if (strncmp(comm, "hull", 4u) != 0 || kill((pid_t)pid, SIGTERM) != 0) {
		fprintf(stderr, "%s: up by process %ld, which cannot be stopped from here\n", file, pid);
		close(fd);
		return 125;
	}
	while (flock(fd, LOCK_EX) != 0 && errno == EINTR)
		;
	close(fd);
	return 0;
}

/* Every machine of a (machines ...) file: each planned before any starts,
 * so one the file cannot run starts none; all run on one connection, a
 * channel each, their output a line at a time behind their names; and the
 * first to fail, or SIGINT or SIGTERM, stops the rest. A machine starts
 * when those it is (after ...) are up: started, and where one says
 * (ready ...), its command exited 0 in it. The run ends when every machine
 * has: 0 when each ended 0, else the status of the first that did not.
 * Where machines say (ends_run true), a test's client beside servers that
 * serve for ever, it ends once those have, and the rest are stopped. */
static int run_all(options *o, const hull_registry *registry, hull_spec *spec, uint8_t *data)
{
	static hull_names names_drawn;
	const hull_names *names = &names_drawn;
	static member   members[HULL_NAMES_MEMBERS];
	static hull_msg requests[HULL_NAMES_MEMBERS];
	static hull_msg probes[HULL_NAMES_MEMBERS];
	static hull_sexpr_form forms[HULL_NAMES_MEMBERS];
	static uint8_t  waits[HULL_NAMES_MEMBERS][HULL_NAMES_MEMBERS / 8u];
	hull_sexpr_form entry;
	hull_wire       wire;
	sigset_t         waiting;
	struct sigaction action;
	unsigned        count = 0u;
	unsigned        left;
	int             width = 0;
	int             status = 0;
	int             stopping = 0;
	unsigned        enders = 0u;     /* machines that end the run, still to end */
	int             finished = 0;    /* and they have */

	memset(requests, 0, sizeof requests);
	memset(probes, 0, sizeof probes);
	memset(members, 0, sizeof members);
	memset(waits, 0, sizeof waits);
	if (draw_names(o, spec, &names_drawn) != 0) {
		free(data);
		return 125;
	}
	hull_sexpr_child(&spec->doc, &spec->machines, &entry);
	while (hull_sexpr_next(&spec->doc, &entry, &entry)) {
		hull_sexpr_form key;
		size_t          length;
		member         *m;

		if (count == sizeof members / sizeof members[0]) {
			fprintf(stderr, "%s: a run takes at most %u machines\n", o->file, count);
			status = 125;
			break;
		}
		m = &members[count];
		hull_sexpr_child(&spec->doc, &entry, &key);
		if (hull_sexpr_value(&spec->doc, &key, (uint8_t *)m->name, sizeof m->name - 1u,
		                     &length) != HULL_SEXPR_OK) {
			status = 125;
			break;
		}
		m->name[length] = '\0';
		if (prepare_run(o, registry, spec, &entry, m->name, names, 1u + 2u * count,
		                &requests[count], m->id, sizeof m->id) != 0 ||
		    ready_of(spec, &entry, m, count, &probes[count]) != 0) {
			count++;
			status = 125;
			break;
		}
		forms[count] = entry;
		if (o->exit_from != NULL) {
			m->ends_run = strcmp(m->name, o->exit_from) == 0;
			enders += m->ends_run ? 1u : 0u;
		} else if (o->until_exit) {
			m->ends_run = 1;
			enders = 1u;         /* the first of them to end */
		} else if (hull_spec_find(spec, &entry, "ends_run", &key) &&
		    hull_sexpr_child(&spec->doc, &key, &key) &&
		    hull_sexpr_next(&spec->doc, &key, &key) && hull_sexpr_is(&spec->doc, &key, "true")) {
			m->ends_run = 1;
			enders++;
		}
		if ((int)length > width)
			width = (int)length;
		count++;
	}
	if (status == 0 && o->exit_from != NULL && enders == 0u) {
		fprintf(stderr, "%s: --exit-code-from %s: no machine of that name\n", o->file, o->exit_from);
		status = 125;
	}
	/* (after ...) as places, the spec check having held each to a
	 * sibling and the whole to an order. */
	for (unsigned i = 0u; i < count && status == 0; i++) {
		hull_sexpr_form after;
		hull_sexpr_form name;

		if (!hull_spec_find(spec, &forms[i], "after", &after))
			continue;
		hull_sexpr_child(&spec->doc, &after, &name);
		while (hull_sexpr_next(&spec->doc, &name, &name))
			for (unsigned j = 0u; j < count; j++)
				if (hull_sexpr_is(&spec->doc, &name, members[j].name))
					waits[i][j / 8u] |= (uint8_t)(1u << (j % 8u));
	}
	free(data);
	if (status != 0) {
		for (unsigned i = 0u; i < count; i++) {
			hull_msg_free(&requests[i]);
			hull_msg_free(&probes[i]);
		}
		return status;
	}

	memset(&action, 0, sizeof action);
	action.sa_handler = interrupt;
	sigaction(SIGINT, &action, NULL);
	sigaction(SIGTERM, &action, NULL);
	if (connect_core(&wire, 1) != 0 ||
	    (start_ready(&wire, members, requests, count, waits) != 0 &&
	     (hull_wire_close(&wire), 1))) {
		for (unsigned i = 0u; i < count; i++) {
			hull_msg_free(&requests[i]);
			hull_msg_free(&probes[i]);
		}
		return no_core_status();
	}

	hold_interrupts(&waiting);
	for (left = count; left > 0u;) {
		hull_sexpr_doc   body;
		hull_sexpr_form  value;
		long long        channel = -1;
		long long        now;
		int              wait_ms = -1;
		hull_wire_status read;
		member          *m;
		int              probe;
		int              ended = -1;

		if ((interrupted || finished || status != 0) && !stopping) {
			stopping = 1;
			for (unsigned i = 0u; i < count; i++) {
				if (members[i].ended)
					continue;
				if (members[i].sent) {
					send_request(&wire, "(4:stop", 2u + 2u * i, members[i].id,
					             "(10:timeout_ms2:-1)");
				} else {
					members[i].ended = 1;
					left--;
				}
			}
			if (left == 0u)
				break;
		}

		/* All up, or ended as it should: -d's first process may go, and
		 * this one has no terminal from here on. */
		if (up_told >= 0 && !stopping && status == 0) {
			unsigned up = 0u;

			for (unsigned i = 0u; i < count; i++)
				up += members[i].up || members[i].ended ? 1u : 0u;
			if (up == count) {
				int null = open("/dev/null", O_RDWR | O_CLOEXEC);

				if (write(up_told, "u", 1u) == 1 && null >= 0) {
					dup2(null, 0);
					dup2(null, 1);
					dup2(null, 2);
				}
				if (null >= 0)
					close(null);
				close(up_told);
				up_told = -1;
			}
		}

		/* Each machine started and not yet ready asked again when its
		 * interval is up, and given up on at its timeout. */
		now = monotonic_ms();
		for (unsigned i = 0u; i < count && !stopping && status == 0; i++) {
			m = &members[i];
			if (!m->ready || m->up || m->ended || m->until_ms == 0)
				continue;
			if (now >= m->until_ms) {
				fprintf(stderr, "hull: %s: not ready after %llds%s%s\n", m->name,
				        m->timeout_ms / 1000, m->last[0] != '\0' ? ": " : "", m->last);
				status = 125;
				break;
			}
			if (!m->probing && now >= m->next_ms) {
				hull_msg eof = { 0 };

				/* Its stdin ended at once: a command asking readiness
				 * reads nothing. A dial has none to end. */
				hull_msg_raw(&eof, "(3:eof");
				hull_msg_channel(&eof, PROBE_CHANNEL + 2u * i);
				hull_msg_raw(&eof, ")");
				m->probing = 1;
				m->said[0] = '\0';
				hull_wire_send(wire.fd, &probes[i]);
				if (m->port == 0u)
					hull_wire_send(wire.fd, &eof);
				hull_msg_free(&eof);
			}
		}
		/* Given up on just now: the top stops the rest. */
		if (status != 0 && !stopping)
			continue;
		read = hull_wire_next(&wire, &body);
		if (read == HULL_WIRE_WAIT) {
			struct pollfd ready = { wire.fd, POLLIN, 0 };

			now = monotonic_ms();
			for (unsigned i = 0u; i < count && !stopping; i++) {
				long long due;

				m = &members[i];
				if (!m->ready || m->up || m->ended || m->until_ms == 0)
					continue;
				due = m->until_ms;
				if (!m->probing && m->next_ms < due)
					due = m->next_ms;
				due -= now;
				if (due < 0)
					due = 0;
				if (wait_ms < 0 || due < wait_ms)
					wait_ms = (int)due;
			}
			struct timespec due = { wait_ms / 1000, wait_ms % 1000 * 1000000L };

			if (ppoll(&ready, 1u, wait_ms < 0 ? NULL : &due, &waiting) <= 0)
				continue;
			read = hull_wire_fill(&wire);
			if (read == HULL_WIRE_OK || read == HULL_WIRE_WAIT)
				continue;
		}
		if (read != HULL_WIRE_OK) {
			fprintf(stderr, "hull: the core went away\n");
			hull_wire_close(&wire);
			for (unsigned i = 0u; i < count; i++) {
				hull_msg_free(&requests[i]);
				hull_msg_free(&probes[i]);
			}
			return 125;
		}
		if (!hull_msg_find(&body, "ch", &value) || !hull_msg_long(&body, &value, &channel) ||
		    channel < 1 || channel % 2 != 1)
			continue;
		if ((unsigned long long)channel < 1u + 2u * count) {
			probe = 0;
			m = &members[(channel - 1) / 2];
		} else if ((unsigned long long)channel >= PROBE_CHANNEL &&
		           (unsigned long long)channel < PROBE_CHANNEL + 2u * count) {
			probe = 1;
			m = &members[(channel - PROBE_CHANNEL) / 2];
		} else {
			continue;
		}
		if (m->ended)
			continue;

		if (probe) {
			if (hull_msg_is(&body, "started") && m->port != 0u) {
				hull_msg reset = { 0 };

				/* Taken: the machine is up, and the connection, which
				 * has served its purpose, is ended by a signal, which on
				 * a dial resets it; its exit frees the channel. */
				hull_msg_raw(&reset, "(6:signal");
				hull_msg_channel(&reset, (uint32_t)channel);
				hull_msg_raw(&reset, "(6:signal4:TERM))");
				hull_wire_send(wire.fd, &reset);
				hull_msg_free(&reset);
				if (!stopping && !m->up &&
				    now_up(&wire, members, requests, count, waits, m) != 0)
					status = 125;
			} else if (hull_msg_is(&body, "data")) {
				hull_sexpr_form buf;
				hull_msg        credit = { 0 };

				if (!hull_msg_find(&body, "buf", &buf))
					continue;
				probe_said(m, body.data + buf.content, buf.content_length);
				/* Taken as soon as it comes, so a command that says much
				 * is not held back. */
				hull_msg_raw(&credit, "(6:credit(5:bytes");
				hull_msg_number(&credit, (long long)buf.content_length);
				hull_msg_raw(&credit, ")");
				hull_msg_channel(&credit, (uint32_t)channel);
				hull_msg_raw(&credit, ")");
				hull_wire_send(wire.fd, &credit);
				hull_msg_free(&credit);
			} else if (hull_msg_is(&body, "exited") || hull_msg_is(&body, "error")) {
				long long code = 0;
				long long sig  = 0;
				char      reason[200] = "an error";
				size_t    n;

				/* Said of one that has ended already, by a core from
				 * before it let such an eof pass. */
				if (hull_msg_is(&body, "error") && !m->probing)
					continue;
				m->probing = 0;
				m->next_ms = monotonic_ms() + m->interval_ms;
				/* A dial taken, now ended: up already. */
				if (m->up)
					continue;
				if (hull_msg_is(&body, "error")) {
					if (hull_msg_find(&body, "reason", &value))
						hull_msg_string(&body, &value, reason, sizeof reason);
					if (m->port != 0u)
						snprintf(m->last, sizeof m->last, "its ready %s", reason);
					else
						snprintf(m->last, sizeof m->last,
						         "its ready command could not run: %s", reason);
					continue;
				}
				if (hull_msg_find(&body, "code", &value))
					hull_msg_long(&body, &value, &code);
				if (hull_msg_find(&body, "signal", &value))
					hull_msg_long(&body, &value, &sig);
				if (code == 0 && sig == 0) {
					if (!stopping &&
					    now_up(&wire, members, requests, count, waits, m) != 0)
						status = 125;
					continue;
				}
				for (n = strlen(m->said); n > 0u && (m->said[n - 1u] == '\n' ||
				                                     m->said[n - 1u] == '\r'); n--)
					m->said[n - 1u] = '\0';
				if (sig != 0)
					snprintf(m->last, sizeof m->last, "its ready command ended on signal %lld",
					         sig);
				else
					snprintf(m->last, sizeof m->last, "its ready command exited %lld%s%s",
					         code, m->said[0] != '\0' ? ", saying: " : "",
					         strrchr(m->said, '\n') != NULL ? strrchr(m->said, '\n') + 1 :
					         m->said);
			}
			continue;
		}

		if (hull_msg_is(&body, "started")) {
			if (m->completes) {
				/* Its end is waited for, however long it takes. */
			} else if (m->ready) {
				m->until_ms = monotonic_ms() + m->timeout_ms;
				m->next_ms  = 0;
			} else if (!stopping && now_up(&wire, members, requests, count, waits, m) != 0) {
				status = 125;
			}
		} else if (hull_msg_is(&body, "data")) {
			hull_sexpr_form buf;
			hull_sexpr_form fd;

			if (hull_msg_find(&body, "buf", &buf) && hull_msg_find(&body, "fd", &fd))
				member_write(m, width, hull_sexpr_is(&body, &fd, "2") ? 2 : 1,
				             body.data + buf.content, buf.content_length, 0);
		} else if (hull_msg_is(&body, "credit")) {
			hull_msg eof = { 0 };

			/* (stdin true) of one among many, which one stdin cannot be
			 * every machine's: ended at once, as with no such word. */
			hull_msg_raw(&eof, "(3:eof");
			hull_msg_channel(&eof, (uint32_t)channel);
			hull_msg_raw(&eof, ")");
			hull_wire_send(wire.fd, &eof);
			hull_msg_free(&eof);
		} else if (hull_msg_is(&body, "lost")) {
			long long bytes = 0;

			if (hull_msg_find(&body, "bytes", &value))
				hull_msg_long(&body, &value, &bytes);
			fprintf(stderr, "hull: %s: %lld bytes of output lost: this reader fell behind\n",
			        m->name, bytes);
		} else if (hull_msg_is(&body, "exited")) {
			long long code = 0;
			long long sig  = 0;

			if (hull_msg_find(&body, "code", &value))
				hull_msg_long(&body, &value, &code);
			if (hull_msg_find(&body, "signal", &value))
				hull_msg_long(&body, &value, &sig);
			ended = sig != 0 ? 128 + (int)sig : (int)code;
		} else if (hull_msg_is(&body, "error")) {
			char reason[512] = "an error";

			if (hull_msg_find(&body, "reason", &value))
				hull_msg_string(&body, &value, reason, sizeof reason);
			fprintf(stderr, "hull: %s: %s\n", m->name, reason);
			ended = refused_status(reason);
		} else if (hull_msg_is(&body, "eof") || hull_msg_is(&body, "done")) {
			ended = 0;
		}
		if (ended >= 0) {
			member_write(m, width, 1, NULL, 0u, 1);
			member_write(m, width, 2, NULL, 0u, 1);
			m->ended  = 1;
			m->status = ended;
			left--;
			/* A machine the rest stopped is not the failure the run
			 * reports: the first that ended other than 0 is. */
			if (ended != 0 && status == 0 && !stopping)
				status = ended;
			if (m->ends_run && enders > 0u && --enders == 0u)
				finished = 1;
			if (m->completes && ended == 0 && status == 0 && !stopping && !finished &&
			    now_up(&wire, members, requests, count, waits, m) != 0)
				status = 125;
			/* One that ended before it was up can never be: what
			 * waits on it would wait for ever. */
			if (!m->up && status == 0 && !stopping && !finished)
				for (unsigned i = 0u; i < count && status == 0; i++)
					if (!members[i].sent &&
					    (waits[i][(unsigned)(m - members) / 8u] >>
					     ((unsigned)(m - members) % 8u) & 1u)) {
						fprintf(stderr, "hull: %s: not started: %s ended before it was "
						        "ready\n", members[i].name, m->name);
						status = 125;
					}
		}
	}
	sigprocmask(SIG_SETMASK, &waiting, NULL);
	hull_wire_close(&wire);
	for (unsigned i = 0u; i < count; i++) {
		hull_msg_free(&requests[i]);
		hull_msg_free(&probes[i]);
	}
	if (status == 0 && interrupted)
		for (unsigned i = 0u; i < count && status == 0; i++)
			status = members[i].status;
	return status;
}

/* A path in a unit, on stdout: `%` begins a specifier anywhere in one; in a
 * command line, `word`, blanks, quotes and backslashes are a shell's, more or
 * less, and in an `argument` of it `$` a variable. */
static void unit_path(const char *path, int word, int argument)
{
	int quoted = word && strpbrk(path, " \t\"'\\;") != NULL;

	if (quoted)
		putchar('"');
	for (const char *c = path; *c != '\0'; c++) {
		if (*c == '%' || (argument && *c == '$'))
			putchar(*c);
		else if (quoted && (*c == '"' || *c == '\\'))
			putchar('\\');
		putchar(*c);
	}
	if (quoted)
		putchar('"');
}

/* `hull systemd [NAME]`: a systemd user service unit for a machine, on
 * stdout. It runs `hull run` at boot; `systemctl --user enable` and
 * `loginctl enable-linger` start it, as section 9 says. A plain .service,
 * not a podman-style quadlet, which would want a generator installed; this
 * needs nothing but systemd. Restart= is the spec's (restart ...), journald
 * takes the output by default, and socket activation (section 9, optional)
 * is not emitted. The binary and the file are named by absolute path, a
 * boot having neither this PATH nor this working directory. */
static int systemd_unit(options *o, const char *name)
{
	hull_spec       spec;
	hull_spec_error error;
	hull_sexpr_form machine;
	uint8_t        *data;
	size_t          length;
	char            id[64];
	char            self[PATH_MAX];
	char            conf[PATH_MAX];
	char            dir[PATH_MAX];
	char            restart[32] = "no";
	char           *slash;
	ssize_t         n;

	data = spec_text(o->file, &length);
	if (data == NULL)
		return 125;
	/* No store_sources: the unit's own `hull run` resolves a bare ref; here
	 * only the machine and its restart are read. */
	if (hull_spec_open(&spec, data, length, &error) != HULL_SPEC_OK) {
		fprintf(stderr, "%s:%u:%u: %s%s%s\n", o->file, error.line, error.column,
		        error.path, error.path[0] != '\0' ? ": " : "", error.reason);
		free(data);
		return 125;
	}
	if (spec.has_machine && name == NULL) {
		machine = spec.machine;
	} else if (spec.has_machines && name != NULL &&
	           hull_spec_find(&spec, &spec.machines, name, &machine)) {
		;
	} else {
		fprintf(stderr, "%s: %s\n", o->file, spec.has_machines ?
		        (name == NULL ? "name the machine: a (machines ...) file holds several" :
		         "no such machine in (machines ...)") :
		        name != NULL ? "a single machine takes no name" : "there is no machine");
		free(data);
		return 125;
	}
	if (!machine_id(&spec, &machine, name, o->base, id, sizeof id)) {
		fprintf(stderr, "%s: name the machine with (hostname ...)\n", o->file);
		free(data);
		return 125;
	}
	/* (restart no|on-failure|always), hull's own (section 4.4): the spec's
	 * values are systemd's Restart= spelling, so they pass through. Read
	 * with the spec accessor, not the engine's, since a readable symbol is
	 * not the atom hull_access_* wants; the default is no. */
	{
		hull_sexpr_form rentry;
		hull_sexpr_form rhead;
		hull_sexpr_form rvalue;
		size_t          rl;

		if (hull_spec_find(&spec, &machine, "restart", &rentry) &&
		    hull_sexpr_child(&spec.doc, &rentry, &rhead) &&
		    hull_sexpr_next(&spec.doc, &rhead, &rvalue) &&
		    hull_sexpr_value(&spec.doc, &rvalue, (uint8_t *)restart, sizeof restart - 1u, &rl) ==
		        HULL_SEXPR_OK)
			restart[rl] = '\0';
	}
	free(data);

	n = readlink("/proc/self/exe", self, sizeof self - 1u);
	if (n <= 0 || realpath(o->file, conf) == NULL) {
		fprintf(stderr, "hull: %s: %s\n", o->file, strerror(errno));
		return 1;
	}
	self[n] = '\0';
	snprintf(dir, sizeof dir, "%s", conf);
	slash = strrchr(dir, '/');
	if (slash != NULL)
		slash[slash == dir ? 1 : 0] = '\0';

	if (strpbrk(conf, "\n\r") != NULL || strpbrk(self, "\n\r") != NULL) {
		fprintf(stderr, "hull: systemd: a path with a newline in it cannot be in a unit\n");
		return 1;
	}
	printf("[Unit]\n");
	printf("Description=hull machine %s\n", id);
	printf("After=network.target\n\n");
	printf("[Service]\n");
	printf("WorkingDirectory=");
	unit_path(dir, 0, 0);
	printf("\nExecStart=");
	unit_path(self, 1, 0);
	printf(" run -f ");
	unit_path(conf, 1, 1);
	if (name != NULL)
		printf(" %s", id);
	printf("\n");
	printf("Restart=%s\n", restart);
	printf("\n[Install]\nWantedBy=default.target\n");
	return 0;
}

static int run(options *o, const hull_registry *registry, const char *name)
{
	hull_spec            spec;
	hull_spec_error      error;
	hull_sexpr_form      machine;
	hull_wire            wire;
	hull_msg             request = { 0 };
	struct sigaction     action;
	static hull_names    names;
	uint8_t             *data;
	size_t               length;
	char                 id[64];
	int                  status;

	data = spec_text(o->file, &length);
	if (data == NULL)
		return 125;
	if (o->phone != NULL && on_phone(o->file, o->phone, data, &length) != 0) {
		free(data);
		return 125;
	}
	if (with_labels(o, data, &length) != 0) {
		free(data);
		return 125;
	}
	if (store_sources(o->file, data, &length, 1, o->backends, o->backend_count) != 0) {
		free(data);
		return 125;
	}
	if (hull_spec_open(&spec, data, length, &error) != HULL_SPEC_OK) {
		fprintf(stderr, "%s:%u:%u: %s%s%s\n", o->file, error.line, error.column,
		        error.path, error.path[0] != '\0' ? ": " : "", error.reason);
		return 125;
	}
	if (spec.has_machines && name == NULL)
		return run_all(o, registry, &spec, data);
	if (spec.has_machine && name == NULL) {
		machine = spec.machine;
	} else if (spec.has_machines && hull_spec_find(&spec, &spec.machines, name, &machine)) {
		;
	} else {
		fprintf(stderr, "%s: %s\n", o->file, spec.has_machines ?
		        "no such machine in (machines ...)" :
		        name != NULL ? "a single machine takes no name" : "there is no machine to run");
		return 125;
	}
	{
		hull_sexpr_form entry;
		hull_sexpr_form word;

		run_gives_input = hull_spec_find(&spec, &machine, "stdin", &entry) &&
		                  hull_sexpr_child(&spec.doc, &entry, &word) &&
		                  hull_sexpr_next(&spec.doc, &word, &word) &&
		                  hull_sexpr_is(&spec.doc, &word, "true");
	}
	status = draw_names(o, &spec, &names);
	if (status == 0)
		status = prepare_run(o, registry, &spec, &machine, name, &names, 1u, &request, id,
		                     sizeof id);
	free(data);
	if (status != 0) {
		hull_msg_free(&request);
		return status;
	}

	/* SIGINT and SIGTERM stop the machine; a hangup only leaves it, to
	 * whatever (on_disconnect ...) says. */
	memset(&action, 0, sizeof action);
	action.sa_handler = interrupt;
	sigaction(SIGINT, &action, NULL);
	sigaction(SIGTERM, &action, NULL);
	if (connect_core(&wire, 1) != 0) {
		hull_msg_free(&request);
		return no_core_status();
	}
	if (request.failed || hull_wire_send(wire.fd, &request) != 0) {
		fprintf(stderr, "hull: the run could not be sent\n");
		hull_msg_free(&request);
		hull_wire_close(&wire);
		return 125;
	}
	hull_msg_free(&request);
	status = follow(&wire, 1u, id);
	hull_wire_close(&wire);
	return status;
}

/* --- hull build ----------------------------------------------------------- */

static int open_store(hull_store *store, int create);
static void print_change(void *context, char change, const char *path, const char *what);

/* A build's step, section 3.6's and Appendix E's: what its cache key is
 * made of, and what it ran on. */
typedef struct step_input {
	uint8_t digest[32];
	char    manifest[65];  /* a directory's, committed, or "" for a file */
	char    path[4096];    /* on the host, as the file means it: its name */
	char    real[4096];    /* what is read, a stage's links followed in its tree */
	int     capable;       /* a stage's, with files that have capabilities, */
	uint8_t capabilities[32]; /* which are these, hashed */
} step_input;

#define MAX_STEP_INPUTS 512u

/* Where a copy of `in` to `to` lands, into `to`: a file to a path ending in
 * a slash goes into it; a tree's contents land at `to`, a slash saying
 * nothing more. */
static void copied_to(const step_input *in, char *to, size_t cap)
{
	size_t length = strlen(to);

	if (length == 0u || to[length - 1u] != '/')
		return;
	if (in->manifest[0] != '\0') {
		if (length > 1u)
			to[length - 1u] = '\0';
	} else {
		const char *leaf = strrchr(in->path, '/');

		if (leaf != NULL && length + strlen(leaf) < cap)
			strcat(to, leaf + 1);
	}
}

static void hex_of_bytes(const uint8_t *bytes, size_t n, char *out)
{
	for (size_t i = 0u; i < n; i++)
		snprintf(out + 2u * i, 3, "%02x", bytes[i]);
}

static int bytes_of_hex(const char *hex, uint8_t *out, size_t n)
{
	for (size_t i = 0u; i < n; i++) {
		unsigned value;

		if (sscanf(hex + 2u * i, "%2x", &value) != 1)
			return -1;
		out[i] = (uint8_t)value;
	}
	return 0;
}

/* A string value of `(key "value")` in a record, into `out`, or 0. */
static int record_text(const hull_spec *spec, const hull_sexpr_form *record, const char *key,
                       char *out, size_t cap)
{
	hull_sexpr_form entry;
	hull_sexpr_form head;
	hull_sexpr_form value;
	size_t          length;

	if (!hull_spec_find(spec, record, key, &entry) || !hull_sexpr_child(&spec->doc, &entry, &head) ||
	    !hull_sexpr_next(&spec->doc, &head, &value) ||
	    hull_sexpr_value(&spec->doc, &value, (uint8_t *)out, cap - 1u, &length) != HULL_SEXPR_OK)
		return 0;
	out[length] = '\0';
	return 1;
}

/* `path`, absolute in a tree, opened beneath `root` as the tree's own
 * symlinks resolve, its directories made where missing when `make`: the
 * parent's descriptor, its last part into `*leaf`; -2 for a path with a
 * `.` or `..` part, or -1 with errno, as where a symlink leads to a
 * directory the tree has not. `copy` holds the path while `*leaf` points
 * into it. */
static int in_tree(int root, const char *path, char *copy, size_t cap, const char **leaf, int make)
{
	struct open_how how = { .flags = O_PATH | O_DIRECTORY | O_CLOEXEC,
	                        .resolve = RESOLVE_IN_ROOT | RESOLVE_NO_MAGICLINKS };
	char           *slash;
	int             fd;

	while (*path == '/')
		path++;
	if ((size_t)snprintf(copy, cap, "%s", path) >= cap || copy[0] == '\0')
		return -2;
	for (char *part = copy;; ) {
		char *end = strchr(part, '/');
		size_t n = end != NULL ? (size_t)(end - part) : strlen(part);

		if (n == 0u || (n == 1u && part[0] == '.') || (n == 2u && part[0] == '.' && part[1] == '.'))
			return -2;
		if (end == NULL)
			break;
		part = end + 1;
	}
	if ((slash = strrchr(copy, '/')) == NULL) {
		*leaf = copy;
		return (int)syscall(SYS_openat2, root, ".", &how, sizeof how);
	}
	*slash = '\0';
	*leaf = slash + 1;
	fd = (int)syscall(SYS_openat2, root, copy, &how, sizeof how);
	if (fd < 0 && errno == ENOENT && make) {
		for (char *at = copy + 1;; at++) {
			char saved;

			if (*at != '/' && *at != '\0')
				continue;
			saved = *at;
			*at = '\0';
			{
				char *last = strrchr(copy, '/');
				int   above;

				if (last != NULL) {
					*last = '\0';
					above = (int)syscall(SYS_openat2, root, copy, &how, sizeof how);
					*last = '/';
				} else {
					above = (int)syscall(SYS_openat2, root, ".", &how, sizeof how);
				}
				if (above >= 0) {
					mkdirat(above, last != NULL ? last + 1 : copy, 0755);
					close(above);
				}
			}
			*at = saved;
			if (saved == '\0')
				break;
		}
		fd = (int)syscall(SYS_openat2, root, copy, &how, sizeof how);
	}
	return fd;
}

/* An input's digest: a directory's manifest, committed with no ref, so
 * that a copy of it has its objects in the store; a file's sha256 over its
 * mode and bytes. */
static int input_of(hull_store *store, const char *path, const char *stage_root, step_input *in,
                    char *why, size_t cap)
{
	struct stat st;

	snprintf(in->path, sizeof in->path, "%s", path);
	snprintf(in->real, sizeof in->real, "%s", path);
	if (stage_root != NULL) {
		/* Its links are its own: followed on the host, an image could have
		 * a file of the host's copied into the build. */
		struct open_how how = { .flags = O_PATH | O_CLOEXEC,
		                        .resolve = RESOLVE_IN_ROOT | RESOLVE_NO_MAGICLINKS };
		const char     *under = path + strlen(stage_root);
		char            link[40];
		ssize_t         n = -1;
		int             root = open(stage_root, O_PATH | O_DIRECTORY | O_CLOEXEC);
		int             fd = -1;

		under += strspn(under, "/");
		if (root >= 0 &&
		    (fd = (int)syscall(SYS_openat2, root, *under != '\0' ? under : ".", &how, sizeof how)) >= 0) {
			snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
			n = readlink(link, in->real, sizeof in->real - 1u);
		}
		if (n < 0) {
			snprintf(why, cap, "%s: %s", path, strerror(errno));
			if (root >= 0)
				close(root);
			if (fd >= 0)
				close(fd);
			return -1;
		}
		in->real[n] = '\0';
		close(fd);
		close(root);
		path = in->real;
	}
	in->manifest[0] = '\0';
	in->capable = 0;
	if (stat(path, &st) != 0) {
		snprintf(why, cap, "%s: %s", path, strerror(errno));
		return -1;
	}
	if (S_ISDIR(st.st_mode)) {
		hull_commit made;

		if (hull_store_commit(store, path, host_arch(), NULL, NULL, &made, why, cap) != 0)
			return -1;
		snprintf(in->manifest, sizeof in->manifest, "%s", made.manifest);
		return bytes_of_hex(made.manifest, in->digest, 32u);
	}
	if (S_ISREG(st.st_mode)) {
		hull_sha256 h;
		uint8_t     chunk[65536];
		char        head[32];
		ssize_t     n;
		int         fd = open(path, O_RDONLY | O_CLOEXEC);

		if (fd < 0) {
			snprintf(why, cap, "%s: %s", path, strerror(errno));
			return -1;
		}
		hull_sha256_init(&h);
		n = snprintf(head, sizeof head, "file %o\n", (unsigned)(st.st_mode & 07777));
		hull_sha256_update(&h, head, (size_t)n);
		while ((n = read(fd, chunk, sizeof chunk)) > 0)
			hull_sha256_update(&h, chunk, (size_t)n);
		close(fd);
		hull_sha256_final(&h, in->digest);
		return n < 0 ? -1 : 0;
	}
	snprintf(why, cap, "%s: neither a file nor a directory", path);
	return -1;
}

/* A file into the tree at `to`, its mode kept, replacing what is there. */
static int copy_file(int root, const char *from, const char *to, char *why, size_t cap)
{
	char        copy[4096];
	const char *leaf;
	int         dir = in_tree(root, to, copy, sizeof copy, &leaf, 1);
	struct stat st;
	uint8_t     chunk[65536];
	ssize_t     n;
	int         in;
	int         out;

	if (dir < 0) {
		snprintf(why, cap, "%s: %s", to, dir == -2 ? "not a path the tree can hold" :
		         strerror(errno));
		return -1;
	}
	if ((in = open(from, O_RDONLY | O_CLOEXEC)) < 0 || fstat(in, &st) != 0) {
		snprintf(why, cap, "%s: %s", from, strerror(errno));
		close(dir);
		if (in >= 0)
			close(in);
		return -1;
	}
	unlinkat(dir, leaf, 0);
	out = openat(dir, leaf, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	close(dir);
	if (out < 0) {
		snprintf(why, cap, "%s: %s", to, strerror(errno));
		close(in);
		return -1;
	}
	while ((n = read(in, chunk, sizeof chunk)) > 0)
		if (write(out, chunk, (size_t)n) != n) {
			n = -1;
			break;
		}
	close(in);
	if (n < 0 || fchmod(out, st.st_mode & 07777) != 0 || close(out) != 0) {
		snprintf(why, cap, "%s: %s", to, strerror(errno));
		return -1;
	}
	return 0;
}

/* One entry of a tree no longer its former owner's, replaced by a copy, which
 * is root's. `dir` is its directory and `leaf` its name there. */
static void owner_gone(int root, int dir, const char *leaf, hull_owner *owners, size_t *count)
{
	char    link[64];
	char    top[4400];
	char    at[8600];
	ssize_t top_length;
	ssize_t length;

	snprintf(link, sizeof link, "/proc/self/fd/%d", root);
	top_length = readlink(link, top, sizeof top);
	snprintf(link, sizeof link, "/proc/self/fd/%d", dir);
	length = readlink(link, at, sizeof at - 1u);
	if (top_length <= 0 || top_length == (ssize_t)sizeof top || length < top_length ||
	    memcmp(at, top, (size_t)top_length) != 0)
		return;
	at[length] = '\0';
	for (size_t i = 0u; i < *count; i++) {
		const char *under = at + top_length;
		size_t      n;

		under += strspn(under, "/");
		n = strlen(under);
		if (strncmp(owners[i].path, under, n) != 0 || (n > 0u && owners[i].path[n] != '/') ||
		    strcmp(owners[i].path + n + (n > 0u ? 1u : 0u), leaf) != 0)
			continue;
		free(owners[i].path);
		free(owners[i].capability);
		memmove(&owners[i], &owners[i + 1u], (*count - i - 1u) * sizeof *owners);
		(*count)--;
		return;
	}
}

/* What the directory `from` holds, moved into the tree at `to`, a directory
 * there: a directory onto one that is there goes into it, and everything else
 * takes the place of what has its name, as COPY does. The tree's own symlinks
 * are followed to a directory, within the tree and never out of it, so that a
 * copy to /lib lands in usr/lib where that is what /lib is; a symlink in a
 * file's place is replaced. `from` is the caller's own and is left emptied. */
static int merge_dir(int root, int from, const char *to, hull_owner *owners, size_t *owner_count, char *why,
                     size_t cap)
{
	struct open_how how = { .flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC,
	                        .resolve = RESOLVE_IN_ROOT | RESOLVE_NO_MAGICLINKS };
	struct dirent  *entry;
	DIR            *list;
	int             dir = (int)syscall(SYS_openat2, root, *to != '\0' ? to : ".", &how, sizeof how);
	int             result = 0;

	if (dir < 0 || (list = fdopendir(dup(from))) == NULL) {
		snprintf(why, cap, "/%s: %s", to, errno == ENOTDIR ? "a directory is copied onto what is not one" :
		         strerror(errno));
		if (dir >= 0)
			close(dir);
		return -1;
	}
	while (result == 0 && (entry = readdir(list)) != NULL) {
		const char *name = entry->d_name;
		struct stat st;
		struct stat there;
		int         is_there;

		if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
			continue;
		is_there = fstatat(dir, name, &there, AT_SYMLINK_NOFOLLOW) == 0;
		if (fstatat(from, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
			result = -1;
		} else if (S_ISDIR(st.st_mode) && is_there) {
			char under[4096];
			int  inner;

			if ((size_t)snprintf(under, sizeof under, "%s%s%s", to, *to != '\0' ? "/" : "", name) >=
			    sizeof under) {
				errno = ENAMETOOLONG;
				result = -1;
				break;
			}
			/* Read and emptied whatever its own mode says. */
			inner = fchmodat(from, name, 0700, 0) == 0 ?
			        openat(from, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC) : -1;
			result = inner < 0 ? -1 : merge_dir(root, inner, under, owners, owner_count, why, cap);
			if (inner >= 0)
				close(inner);
			if (result != 0 && inner >= 0)
				break;       /* said beneath */
		} else if (!S_ISDIR(st.st_mode) && is_there && S_ISDIR(there.st_mode)) {
			snprintf(why, cap, "/%s%s%s: a file is copied onto a directory", to, *to != '\0' ? "/" : "", name);
			result = -1;
			break;
		} else {
			/* A directory is moved only by who may write in it. */
			int moved = !S_ISDIR(st.st_mode) || fchmodat(from, name, 0700, 0) == 0;

			moved = moved && renameat(from, name, dir, name) == 0 &&
			        (!S_ISDIR(st.st_mode) || fchmodat(dir, name, st.st_mode & 07777, 0) == 0);
			result = moved ? 0 : -1;
			if (moved && is_there)
				owner_gone(root, dir, name, owners, owner_count);
		}
		if (result != 0) {
			snprintf(why, cap, "/%s%s%s: %s", to, *to != '\0' ? "/" : "", name, strerror(errno));
			break;
		}
	}
	closedir(list);
	close(dir);
	return result;
}

/* The directory `laid`, the caller's, as the tree's `to`: moved there where
 * nothing is, its contents merged into the directory that is. */
static int lay_tree(int root, const char *laid, const char *to, hull_owner *owners, size_t *owner_count, char *why,
                    size_t cap)
{
	char        copy[4096];
	const char *leaf = "";
	struct stat st;
	int         dir;
	int         from;
	int         result;

	while (*to == '/')
		to++;
	if (*to != '\0') {
		if ((dir = in_tree(root, to, copy, sizeof copy, &leaf, 1)) < 0) {
			snprintf(why, cap, "/%s: %s", to, dir == -2 ? "not a path the tree can hold" : strerror(errno));
			return -1;
		}
		if (fstatat(dir, leaf, &st, AT_SYMLINK_NOFOLLOW) != 0) {
			mode_t mode = stat(laid, &st) == 0 ? st.st_mode & 07777 : 0755;

			result = chmod(laid, 0700) == 0 && renameat(AT_FDCWD, laid, dir, leaf) == 0 &&
			         fchmodat(dir, leaf, mode, 0) == 0 ? 0 : -1;
			if (result != 0)
				snprintf(why, cap, "/%s: %s", to, strerror(errno));
			close(dir);
			return result;
		}
		close(dir);
	}
	if (chmod(laid, 0700) != 0 || (from = open(laid, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0) {
		snprintf(why, cap, "%.4000s: %s", laid, strerror(errno));
		return -1;
	}
	result = merge_dir(root, from, to, owners, owner_count, why, cap);
	close(from);
	return result;
}

/* The step's workdir, made in the tree where it is missing, as docker makes a
 * WORKDIR. 1, or 0 with `why`. */
static int make_workdir(int root, const char *step, const char *workdir, char *why, size_t cap)
{
	char        copy[4096];
	const char *leaf;
	int         above;
	int         made;

	if (strcmp(workdir, "/") == 0)
		return 1;
	above = in_tree(root, workdir, copy, sizeof copy, &leaf, 1);
	made  = above >= 0 && (mkdirat(above, leaf, 0755) == 0 || errno == EEXIST);
	if (!made)
		snprintf(why, cap, "step %s: its workdir %s: %s", step, workdir,
		         above == -2 ? "not a path the tree can hold" : strerror(errno));
	if (above >= 0)
		close(above);
	return made;
}

/* A file copied to what is a directory of the tree goes into it, though no
 * slash says so: `to` the place it has there. */
static void into_directory(int root, const step_input *in, char *to, size_t cap)
{
	struct open_how how = { .flags = O_PATH | O_DIRECTORY | O_CLOEXEC,
	                        .resolve = RESOLVE_IN_ROOT | RESOLVE_NO_MAGICLINKS };
	const char     *leaf = strrchr(in->path, '/');
	const char     *under = to + strspn(to, "/");
	int             fd;

	if (in->manifest[0] != '\0' || leaf == NULL || *under == '\0' ||
	    (fd = (int)syscall(SYS_openat2, root, under, &how, sizeof how)) < 0)
		return;
	close(fd);
	if (strlen(to) + strlen(leaf) < cap)
		strcat(to, leaf);
}

/* A directory's committed tree made at `laid`, a path not there yet, with the
 * mode its source has, as its contents have theirs from the manifest. */
static int lay_copy(hull_store *store, const step_input *in, const char *laid, char *why, size_t cap)
{
	char        name[80];
	uint64_t    skipped = 0u;
	struct stat st;

	snprintf(name, sizeof name, "sha256:%s", in->manifest);
	if (hull_store_materialize(store, name, laid, &skipped, why, cap) != 0)
		return -1;
	if (stat(in->real, &st) != 0 || chmod(laid, st.st_mode & 07777) != 0) {
		snprintf(why, cap, "%.4000s: %s", laid, strerror(errno));
		return -1;
	}
	return 0;
}

/* Whether `(key true)` is in `record`. */
static int record_true(const hull_spec *spec, const hull_sexpr_form *record, const char *key)
{
	char text[8];

	return record_text(spec, record, key, text, sizeof text) && strcmp(text, "true") == 0;
}

/* A tar's contents at `laid`, a path not there yet, by the layer reader: what
 * the user cannot make, a device or an owner, is said and left out, and `..`
 * and links out of the tree refused, which a host tar would not hold to. */
static int unpack_tar(const char *from, const char *laid, char *why, size_t cap)
{
	uint64_t     skipped = 0u;
	hull_unpack *u;
	int          fd = open(from, O_RDONLY | O_CLOEXEC);
	int          result = -1;

	if (fd < 0) {
		snprintf(why, cap, "%s: %s", from, strerror(errno));
		return -1;
	}
	if (mkdir(laid, 0755) != 0) {
		snprintf(why, cap, "%.4000s: %s", laid, strerror(errno));
		close(fd);
		return -1;
	}
	if ((u = hull_unpack_begin(laid, why, cap)) != NULL) {
		result = hull_unpack_layer(u, fd, &skipped, why, cap);
		if (hull_unpack_end(u, result == 0 ? why : (char[64]){ 0 }, result == 0 ? cap : 64u) != 0)
			result = -1;
	}
	close(fd);
	return result;
}

/* Whether `c` is of the class `*pattern` is at, `[a-z]` or `[^...]`, a
 * backslash keeping the byte after it plain; `*pattern` past it. 0 too where
 * the class does not close, which matches nothing. */
static int ignore_class(const char **pattern, char c)
{
	const char *p = *pattern + 1;
	int         other = *p == '^';
	int         in = 0;

	p += other;
	for (int first = 1; *p != '\0' && (first || *p != ']'); first = 0) {
		unsigned char low;
		unsigned char high;

		p += *p == '\\' && p[1] != '\0';
		low = high = (unsigned char)*p++;
		if (*p == '-' && p[1] != ']' && p[1] != '\0') {
			p++;
			p += *p == '\\' && p[1] != '\0';
			high = (unsigned char)*p++;
		}
		in |= (unsigned char)c >= low && (unsigned char)c <= high;
	}
	*pattern = p + (*p == ']');
	return *p == ']' && c != '\0' && c != '/' && in != other;
}

/* Whether `name` matches `pattern`, Go's filepath.Match as .dockerignore
 * reads it: `*`, `?` and `[a-z]` within a component, `**` across them, and a
 * backslash before one of these for itself. */
static int ignore_match(const char *pattern, const char *name)
{
	for (;;) {
		if (pattern[0] == '*' && pattern[1] == '*') {
			pattern += 2;
			if (*pattern == '/')
				pattern++;
			for (;; name++) {
				if (ignore_match(pattern, name))
					return 1;
				if (*name == '\0')
					return 0;
			}
		}
		if (*pattern == '*') {
			for (pattern++;; name++) {
				if (ignore_match(pattern, name))
					return 1;
				if (*name == '\0' || *name == '/')
					return 0;
			}
		}
		if (*pattern == '\0')
			return *name == '\0' || *name == '/';  /* a directory's contents go with it */
		if (*pattern == '[') {
			if (!ignore_class(&pattern, *name++))
				return 0;
			continue;
		}
		if (*pattern == '\\' && pattern[1] != '\0') {
			if (*++pattern != *name)
				return 0;
		} else if (*name == '\0' || (*pattern != '?' && *pattern != *name) ||
		           (*pattern == '?' && *name == '/')) {
			return 0;
		}
		pattern++;
		name++;
	}
}

/* Whether the patterns leave out `path`, relative to the context: the last
 * to match says, `!` keeping what an earlier one left out. */
static int ignored(char *const *patterns, unsigned count, const char *path)
{
	int out = 0;

	for (unsigned i = 0u; i < count; i++) {
		const char *p = patterns[i];
		int         keep = *p == '!';

		p += keep;
		while (*p == '/' || (p[0] == '.' && p[1] == '/'))
			p += *p == '/' ? 1 : 2;
		char   clean[1024];
		size_t n = strlen(p);

		while (n > 1u && p[n - 1u] == '/')
			n--;
		snprintf(clean, sizeof clean, "%.*s", (int)n, p);
		if (ignore_match(clean, path))
			out = !keep;
	}
	return out;
}

static char *const *exclude_patterns;
static unsigned     exclude_count;
static const char  *exclude_prefix;     /* the copy's source, relative to the context */
static size_t       exclude_skip;       /* the tree walk's length before the path */

/* One entry of a tree just copied, deepest first, gone if it is ignored; a
 * directory a `!` kept something in stays. */
static int exclude_entry(const char *path, const struct stat *st, int kind, struct FTW *at)
{
	char relative[4300];

	(void)st;
	(void)at;
	if (strlen(path) <= exclude_skip)
		return 0;
	snprintf(relative, sizeof relative, "%s%s", exclude_prefix, path + exclude_skip + 1u);
	if (ignored(exclude_patterns, exclude_count, relative)) {
		if (kind == FTW_DP)
			rmdir(path);
		else
			unlink(path);
	}
	return 0;
}

/* (exclude ...) on the tree just laid at `laid`, before it goes among what is
 * there: a node_modules the build made is not the context's, left out. */
static void exclude_from(const char *from, const char *laid, char *const *patterns, unsigned count)
{
	char        prefix[4200] = "";
	size_t      n = strlen(from);

	while (from[0] == '.' && from[1] == '/')
		from += 2;
	if (strcmp(from, ".") != 0 && n > 0u)
		snprintf(prefix, sizeof prefix, "%s/", from);
	exclude_patterns = patterns;
	exclude_count    = count;
	exclude_prefix   = prefix;
	exclude_skip     = strlen(laid);
	nftw(laid, exclude_entry, 16, FTW_DEPTH | FTW_PHYS);
}

/* "7d" and its kind as seconds, or 0. */
static long long seconds_of(const char *text)
{
	char     *end;
	long long n = strtoll(text, &end, 10);

	switch (*end) {
	case 's': return n;
	case 'm': return n * 60;
	case 'h': return n * 3600;
	case 'd': return n * 86400;
	case 'w': return n * 604800;
	default:  return 0;
	}
}

typedef struct named_text {
	char *name;
	char *value;
} named_text;

static int named_order(const void *a, const void *b)
{
	return strcmp(((const named_text *)a)->name, ((const named_text *)b)->name);
}

#define MAX_ENV_PAIRS 1024u
#define DEFAULT_PATH  "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"

/* `name`'s value among `items`, PATH's where none gives it, or NULL. */
static const char *env_called(const named_text *items, size_t count, const char *name, size_t length)
{
	for (size_t i = 0u; i < count; i++)
		if (items[i].name != NULL && items[i].value != NULL && strlen(items[i].name) == length &&
		    memcmp(items[i].name, name, length) == 0)
			return items[i].value;
	return length == 4u && memcmp(name, "PATH", 4u) == 0 ? DEFAULT_PATH : NULL;
}

/* `text` with each $NAME and ${NAME} put in from `items`, and nothing for a
 * name that is not among them, as Docker's ENV has it: a new string. `$$` is a
 * `$`, and one before anything else stays. */
static char *env_expanded(const char *text, const named_text *items, size_t count)
{
	text_buf out = { 0 };

	while (*text != '\0') {
		const char *name = text + 1;
		int         braced = text[0] == '$' && *name == '{';
		size_t      length;
		const char *value;

		if (text[0] == '$' && text[1] == '$') {
			add_bytes(&out, "$", 1u);
			text += 2;
			continue;
		}
		name += braced;
		length = strspn(name, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_");
		if (text[0] != '$' || length == 0u || (*name >= '0' && *name <= '9') || (braced && name[length] != '}')) {
			add_bytes(&out, text++, 1u);
			continue;
		}
		if ((value = env_called(items, count, name, length)) != NULL)
			add_text(&out, value);
		text = name + length + (braced ? 1u : 0u);
	}
	add_bytes(&out, "", 1u);
	return (char *)out.data;
}

/* `name` is `value`, both the list's from here, over what it was. */
static void env_set(named_text *items, size_t *count, char *name, char *value)
{
	for (size_t i = 0u; name != NULL && i < *count; i++)
		if (items[i].name != NULL && strcmp(items[i].name, name) == 0) {
			free(items[i].name);
			free(items[i].value);
			items[i] = items[--*count];
			break;
		}
	if (*count == MAX_ENV_PAIRS) {
		free(name);
		free(value);
		return;
	}
	items[*count].name    = name;
	items[(*count)++].value = value;
}

/* The env of a step or an image: that of `from`, the parent's runtime or NULL,
 * then `own`'s (env ...) and (expand_env ...) over it by name, the second's
 * $NAMEs the parent's. Into `items`, MAX_ENV_PAIRS of them, the caller's to
 * free. */
static size_t env_pairs(const hull_sexpr_doc *doc, const hull_sexpr_form *from, const hull_spec *spec,
                        const hull_sexpr_form *own, named_text *items)
{
	static const char *const keys[] = { "expand_env", "env" };
	named_text              *mine = calloc(MAX_ENV_PAIRS, sizeof *mine);
	size_t                   mine_count = 0u;
	size_t                   count = 0u;
	hull_sexpr_form          found;

	if (from != NULL && record_find(doc, from, "env", &found)) {
		hull_sexpr_form pair;
		int             more;

		hull_sexpr_child(doc, &found, &pair);
		for (more = hull_sexpr_next(doc, &pair, &pair); more && count < MAX_ENV_PAIRS;
		     more = hull_sexpr_next(doc, &pair, &pair)) {
			hull_sexpr_form key;
			hull_sexpr_form value;

			hull_sexpr_child(doc, &pair, &key);
			hull_sexpr_next(doc, &key, &value);
			items[count].name = strndup((const char *)doc->data + key.content, key.content_length);
			items[count++].value = strndup((const char *)doc->data + value.content, value.content_length);
		}
	}
	/* All put in from the parent's before any of them is over it. */
	for (unsigned k = 0u; mine != NULL && k < 2u; k++) {
		hull_sexpr_form pair;
		int             more;

		if (!hull_spec_find(spec, own, keys[k], &found))
			continue;
		hull_sexpr_child(&spec->doc, &found, &pair);
		for (more = hull_sexpr_next(&spec->doc, &pair, &pair); more && mine_count < MAX_ENV_PAIRS;
		     more = hull_sexpr_next(&spec->doc, &pair, &pair)) {
			hull_sexpr_form key;
			hull_sexpr_form value;
			char           *text;
			size_t          n;

			hull_sexpr_child(&spec->doc, &pair, &key);
			hull_sexpr_next(&spec->doc, &key, &value);
			if ((text = malloc(value.extent + 1u)) == NULL ||
			    hull_sexpr_value(&spec->doc, &value, (uint8_t *)text, value.extent, &n) != HULL_SEXPR_OK) {
				free(text);
				continue;
			}
			text[n] = '\0';
			mine[mine_count].name = strndup((const char *)spec->doc.data + key.content, key.content_length);
			mine[mine_count++].value = k == 0u ? env_expanded(text, items, count) : text;
			if (k == 0u)
				free(text);
		}
	}
	for (size_t i = 0u; i < mine_count; i++)
		env_set(items, &count, mine[i].name, mine[i].value);
	free(mine);
	return count;
}

/* The env a step runs with, then PATH where neither it nor its parent gives
 * one, and SOURCE_DATE_EPOCH, for toolchains that honour it. */
static void step_env(text_buf *t, const uint8_t *runtime, size_t runtime_length,
                     const hull_spec *spec, const hull_sexpr_form *step)
{
	static named_text items[MAX_ENV_PAIRS];
	hull_sexpr_doc    doc;
	hull_sexpr_form   top;
	int               has_parent = runtime != NULL &&
	                               hull_sexpr_open(&doc, runtime, runtime_length, HULL_SEXPR_CANONICAL, NULL) ==
	                               HULL_SEXPR_OK && hull_sexpr_first(&doc, &top);
	size_t            count = env_pairs(&doc, has_parent ? &top : NULL, spec, step, items);
	int               has_path = 0;

	add_text(t, " (env");
	for (size_t i = 0u; i < count; i++) {
		size_t before = t->length;

		if (items[i].name != NULL && items[i].value != NULL && strcmp(items[i].name, "SOURCE_DATE_EPOCH") != 0 &&
		    is_key((const uint8_t *)items[i].name, strlen(items[i].name))) {
			has_path |= strcmp(items[i].name, "PATH") == 0;
			add_text(t, " (");
			add_text(t, items[i].name);
			add_text(t, " ");
			if (add_quoted(t, (const uint8_t *)items[i].value, strlen(items[i].value)) != 0)
				cut_text(t, before);
			else
				add_text(t, ")");
		}
		free(items[i].name);
		free(items[i].value);
	}
	if (!has_path)
		add_text(t, " (PATH \"" DEFAULT_PATH "\")");
	add_text(t, " (SOURCE_DATE_EPOCH \"0\"))");
}

/* One canonical atom of `n` bytes. */
static void add_atom(text_buf *t, const void *bytes, size_t n)
{
	char length[24];

	snprintf(length, sizeof length, "%zu:", n);
	add_text(t, length);
	add_bytes(t, bytes, n);
}

/* Each string of the spec's `(key "a" ...)` into `items`, as names. */
static void spec_words(const hull_spec *spec, const hull_sexpr_form *record, const char *key,
                       named_text *items, size_t *count, size_t cap)
{
	hull_sexpr_form entry;
	hull_sexpr_form item;
	int             more;

	if (!hull_spec_find(spec, record, key, &entry))
		return;
	hull_sexpr_child(&spec->doc, &entry, &item);
	for (more = hull_sexpr_next(&spec->doc, &item, &item); more && *count < cap;
	     more = hull_sexpr_next(&spec->doc, &item, &item)) {
		char  *text = malloc(item.extent + 1u);   /* as written, no shorter than its value */
		size_t n;

		if (text == NULL ||
		    hull_sexpr_value(&spec->doc, &item, (uint8_t *)text, item.extent, &n) != HULL_SEXPR_OK) {
			free(text);
			continue;
		}
		text[n] = '\0';
		items[*count].name = text;
		items[(*count)++].value = NULL;
	}
}

/* Each atom of a canonical `(key a ...)` into `items`, as names. */
static void canonical_words(const hull_sexpr_doc *doc, const hull_sexpr_form *record,
                            const char *key, named_text *items, size_t *count, size_t cap)
{
	hull_sexpr_form list;
	hull_sexpr_form item;
	int             more;

	if (record == NULL || !record_find(doc, record, key, &list))
		return;
	hull_sexpr_child(doc, &list, &item);
	for (more = hull_sexpr_next(doc, &item, &item); more && *count < cap;
	     more = hull_sexpr_next(doc, &item, &item)) {
		items[*count].name = strndup((const char *)doc->data + item.content, item.content_length);
		items[*count].value = NULL;
		if (items[*count].name != NULL)
			(*count)++;
	}
}

/*
 * J.6's (runtime ...) laid over the base's, as A.4's canonical form: the
 * command, the entrypoint, the stop signal, the user and the workdir the
 * build's where it gives them, an empty (cmd) clearing the base's, as an
 * ENTRYPOINT does a CMD; the env merged by name, the build's winning; the
 * ports and the volumes joined. The workdir `/` where neither gives one.
 */
static int build_runtime(const hull_spec *spec, const hull_sexpr_form *own, const uint8_t *base,
                         size_t base_length, text_buf *out)
{
	static named_text items[1024];
	hull_sexpr_doc    doc;
	hull_sexpr_form   top;
	hull_sexpr_form   found;
	hull_sexpr_form  *from = NULL;
	static const char *const lists[] = { "cmd", "entrypoint" };
	static const char *const opens[] = { "(3:cmd", "(10:entrypoint" };
	static const char *const ones[] = { "stop_signal", "user", "workdir" };
	static const char *const one_opens[] = { "(11:stop_signal", "(4:user", "(7:workdir" };
	size_t            count;

	if (base != NULL && hull_sexpr_open(&doc, base, base_length, HULL_SEXPR_CANONICAL, NULL) ==
	                        HULL_SEXPR_OK && hull_sexpr_first(&doc, &top))
		from = &top;
	add_text(out, "(7:runtime");
	for (unsigned k = 0u; k < 2u; k++) {
		count = 0u;
		/* An entrypoint of the build's own leaves the base's command, the
		 * arguments of another program, behind, as Docker's does. */
		if (hull_spec_find(spec, own, lists[k], &found))
			spec_words(spec, own, lists[k], items, &count, 1024u);
		else if (k != 0u || !hull_spec_find(spec, own, "entrypoint", &found))
			canonical_words(&doc, from, lists[k], items, &count, 1024u);
		if (count > 0u) {
			add_text(out, opens[k]);
			for (size_t i = 0u; i < count; i++)
				add_atom(out, items[i].name, strlen(items[i].name));
			add_text(out, ")");
		}
		for (size_t i = 0u; i < count; i++)
			free(items[i].name);
	}
	/* env: the base's pairs, then the build's over them by name. */
	count = env_pairs(&doc, from, spec, own, items);
	qsort(items, count, sizeof items[0], named_order);
	if (count > 0u) {
		add_text(out, "(3:env");
		for (size_t i = 0u; i < count; i++) {
			add_text(out, "(");
			add_atom(out, items[i].name, items[i].name != NULL ? strlen(items[i].name) : 0u);
			add_atom(out, items[i].value, items[i].value != NULL ? strlen(items[i].value) : 0u);
			add_text(out, ")");
			free(items[i].name);
			free(items[i].value);
		}
		add_text(out, ")");
	}
	/* ports, then after the stop signal and user, volumes: joined. */
	for (unsigned k = 0u; k < 3u; k++) {
		static const char *const joined[] = { "ports", NULL, "volumes" };
		static const char *const joined_opens[] = { "(5:ports", NULL, "(7:volumes" };

		if (k == 1u) {
			for (unsigned j = 0u; j < 2u; j++) {
				char text[8192];

				if (record_text(spec, own, ones[j], text, sizeof text)) {
					add_text(out, one_opens[j]);
					add_atom(out, text, strlen(text));
					add_text(out, ")");
				} else if (from != NULL && record_find(&doc, from, ones[j], &found)) {
					add_bytes(out, doc.data + found.offset, found.extent);
				}
			}
			continue;
		}
		count = 0u;
		canonical_words(&doc, from, joined[k], items, &count, 1024u);
		spec_words(spec, own, joined[k], items, &count, 1024u);
		qsort(items, count, sizeof items[0], named_order);
		if (count > 0u) {
			add_text(out, joined_opens[k]);
			for (size_t i = 0u; i < count; i++)
				if (i == 0u || strcmp(items[i].name, items[i - 1u].name) != 0)
					add_atom(out, items[i].name, strlen(items[i].name));
			add_text(out, ")");
		}
		for (size_t i = 0u; i < count; i++)
			free(items[i].name);
	}
	{
		char text[8192];

		add_text(out, one_opens[2]);
		if (record_text(spec, own, "workdir", text, sizeof text))
			add_atom(out, text, strlen(text));
		else if (from != NULL && record_find(&doc, from, "workdir", &found)) {
			hull_sexpr_form head;
			hull_sexpr_form value;

			hull_sexpr_child(&doc, &found, &head);
			hull_sexpr_next(&doc, &head, &value);
			add_atom(out, doc.data + value.content, value.content_length);
		} else {
			add_atom(out, "/", 1u);
		}
		add_text(out, "))");
	}
	return out->failed ? -1 : 0;
}

/*
 * `hull build`: section 3.6's steps over the base, each committed, each
 * cached by hash(parent, step, inputs). A step's tree is its parent
 * materialized under the store's tmp/, its copies put in, its run line
 * run as a machine on it, chroot's or the engine the step names, an
 * overlay given the parent's owners and exported, its network none unless
 * it says (network true), and the tree committed, /tmp and its discard
 * paths dropped, with the parent's runtime and A.5's build
 * provenance. The last step's manifest is tagged `ref`.
 */
#define MAX_BUILD_STEPS 256u

static int build_file(options *o, const hull_registry *registry, const char *ref, int check);

/* The stages of the build in hand (J.6): each built first, as a build of
 * its own, its tree tagged under this prefix, and a stage a step copies
 * from materialized once, in the store's tmp. */
#define MAX_STAGE_TREES 16u
static char     stage_prefix[64];
static char     stage_name[MAX_STAGE_TREES][256];
static char     stage_dir[MAX_STAGE_TREES][4400];
static unsigned stage_count;

/* The tree of stage `name`, its root into `root`. 0, or -1 with `why`. */
static int stage_tree(hull_store *store, const char *name, char *root, size_t cap, char *why,
                      size_t why_cap)
{
	char     ref[400];
	uint64_t skipped = 0u;

	for (unsigned i = 0u; i < stage_count; i++)
		if (strcmp(stage_name[i], name) == 0) {
			snprintf(root, cap, "%s/root", stage_dir[i]);
			return 0;
		}
	if (stage_count == MAX_STAGE_TREES || stage_prefix[0] == '\0' || strlen(name) >= 256u) {
		snprintf(why, why_cap, "stage %.200s: there is no such stage, or too many are copied from",
		         name);
		return -1;
	}
	snprintf(ref, sizeof ref, "%s%s", stage_prefix, name);
	snprintf(stage_dir[stage_count], sizeof stage_dir[0], "%s/tmp/stage-XXXXXX", store->root);
	if (mkdtemp(stage_dir[stage_count]) == NULL) {
		snprintf(why, why_cap, "%.4000s: %s", stage_dir[stage_count], strerror(errno));
		return -1;
	}
	snprintf(root, cap, "%s/root", stage_dir[stage_count]);
	snprintf(stage_name[stage_count], sizeof stage_name[0], "%s", name);
	stage_count++;
	store->gives = 1;   /* its capabilities are copied with it, its owners not, as docker's */
	return hull_store_materialize(store, ref, root, &skipped, why, why_cap);
}

static void stage_trees_gone(void)
{
	for (unsigned i = 0u; i < stage_count; i++)
		hull_store_remove_tree(AT_FDCWD, stage_dir[i]);
	stage_count = 0u;
}

/* The rows `owners` gives a step's tree, which its parent's manifest gave,
 * and its copies', once the copies are in it: a file a copy wrote has not
 * the capabilities of the one that was there, nor has one a copy left out,
 * so where the content is not what they were for they go, and a row that
 * then says nothing with them. */
static void stale_capabilities(int root, hull_owner *owners, size_t *count)
{
	static uint8_t chunk[1u << 16];
	size_t         kept = 0u;

	for (size_t i = 0u; i < *count; i++) {
		hull_sha256 h;
		uint8_t     digest[32];
		ssize_t     n = -1;
		int         fd;

		if (owners[i].capability == NULL) {
			owners[kept++] = owners[i];
			continue;
		}
		fd = openat(root, owners[i].path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
		hull_sha256_init(&h);
		while (fd >= 0 && (n = read(fd, chunk, sizeof chunk)) > 0)
			hull_sha256_update(&h, chunk, (size_t)n);
		hull_sha256_final(&h, digest);
		if (fd >= 0)
			close(fd);
		if (n != 0 || !owners[i].has_object || memcmp(digest, owners[i].object, 32u) != 0) {
			free(owners[i].capability);
			owners[i].capability = NULL;
			owners[i].capability_length = 0u;
			if (owners[i].uid == 0u && owners[i].gid == 0u) {
				free(owners[i].path);
				continue;
			}
		}
		owners[kept++] = owners[i];
	}
	*count = kept;
}

/* `to`, a path of the tree `root`, as a manifest names it, its directories'
 * symlinks followed as in_tree() does -- /bin/x is usr/bin/x where /bin
 * leads there -- into `to`. 0, or -1 where it is not in the tree. */
static int tree_place(int root, char *to, size_t cap)
{
	char        copy[4096];
	char        link[64];
	char        top[4400];
	char        at[8600];
	const char *leaf;
	ssize_t     top_length;
	ssize_t     length;
	int         dir;

	if (to[strspn(to, "/")] == '\0') {
		to[0] = '\0';
		return 0;
	}
	if ((dir = in_tree(root, to, copy, sizeof copy, &leaf, 0)) < 0)
		return -1;
	snprintf(link, sizeof link, "/proc/self/fd/%d", root);
	top_length = readlink(link, top, sizeof top);
	snprintf(link, sizeof link, "/proc/self/fd/%d", dir);
	length = readlink(link, at, sizeof at - 1u);
	close(dir);
	if (top_length <= 0 || top_length == (ssize_t)sizeof top || length < top_length ||
	    memcmp(at, top, (size_t)top_length) != 0)
		return -1;
	at[length] = '\0';
	length -= top_length;
	memmove(at, at + top_length, (size_t)length + 1u);
	return (size_t)snprintf(to, cap, "%s%s%s", at + strspn(at, "/"), length > 1 ? "/" : "",
	                        leaf) < cap ? 0 : -1;
}

static int owner_by_path(const void *a, const void *b)
{
	return strcmp(((const hull_owner *)a)->path, ((const hull_owner *)b)->path);
}

/* The capabilities of what a copy takes from the stage `stage` at `from`,
 * for the files it made at `to`: rows of theirs into `*owners`, in path
 * order, each in place of one of its path. A copy's files are root's, as
 * docker's are, and keep their capabilities, which the copy's tree, the
 * user's, could not hold. `h`, where not NULL, has them hashed instead, so
 * that a step's key is another where they are. 0, or -1 with `why`. */
static int stage_capabilities(hull_store *store, const char *stage, const char *from,
                              const char *to, hull_sha256 *h, hull_owner **owners,
                              size_t *count, char *why, size_t why_cap)
{
	char        ref[400];
	hull_owner *given;
	size_t      found;
	size_t      length;
	int         result = 0;

	snprintf(ref, sizeof ref, "%s%s", stage_prefix, stage);
	if (hull_store_given(store, ref, &given, &found, why, why_cap) != 0)
		return -1;
	from += strspn(from, "/");
	for (length = strlen(from); length > 0u && from[length - 1u] == '/'; length--) {
	}
	for (size_t i = 0u; i < found && result == 0; i++) {
		hull_owner *row = NULL;
		hull_owner *grown;
		const char *rest = given[i].path;
		char        path[8200];

		if (given[i].capability == NULL)
			continue;
		if (length != 0u) {
			if (strncmp(rest, from, length) != 0 || (rest[length] != '/' && rest[length] != '\0'))
				continue;
			rest += length;
		}
		rest += strspn(rest, "/");
		if (h != NULL) {
			hull_sha256_update(h, given[i].path, strlen(given[i].path) + 1u);
			hull_sha256_update(h, given[i].capability, given[i].capability_length);
			continue;
		}
		snprintf(path, sizeof path, "%s%s%s", to + strspn(to, "/"),
		         rest[0] != '\0' && to[strspn(to, "/")] != '\0' ? "/" : "", rest);
		for (size_t k = 0u; k < *count && row == NULL; k++)
			if (strcmp((*owners)[k].path, path) == 0)
				row = &(*owners)[k];
		if (row == NULL) {
			if ((grown = realloc(*owners, (*count + 1u) * sizeof *grown)) == NULL) {
				result = -1;
				break;
			}
			*owners = grown;
			row = &grown[*count];
			memset(row, 0, sizeof *row);
			if ((row->path = strdup(path)) == NULL) {
				result = -1;
				break;
			}
			(*count)++;
		}
		free(row->capability);
		row->capability = given[i].capability;
		row->capability_length = given[i].capability_length;
		given[i].capability = NULL;
		memcpy(row->object, given[i].object, 32u);
		row->has_object = given[i].has_object;
		row->uid = row->gid = 0u;
	}
	hull_owners_free(given, found);
	if (result != 0)
		snprintf(why, why_cap, "out of memory");
	else if (h == NULL && *count > 1u)
		qsort(*owners, *count, sizeof **owners, owner_by_path);
	return result;
}

/* Each of the file's stages built, in order, as `(build ...)`s of their
 * own, by a descriptor holding each form's text: their steps cached as any
 * build's are. 0, or 1 where one failed. */
static int build_stages(options *o, const hull_registry *registry, hull_spec *spec,
                        const uint8_t *data, size_t length)
{
	hull_sexpr_form stages;
	hull_sexpr_form stage;
	hull_sha256     h;
	uint8_t         digest[32];
	char            hex[65];
	int             more;

	if (!hull_spec_find(spec, &spec->build, "stages", &stages))
		return 0;
	hull_sha256_init(&h);
	hull_sha256_update(&h, data, length);
	hull_sha256_final(&h, digest);
	hex_of_bytes(digest, 16u, hex);
	snprintf(stage_prefix, sizeof stage_prefix, "build/stage/%.32s/", hex);
	hull_sexpr_child(&spec->doc, &stages, &stage);
	for (more = hull_sexpr_next(&spec->doc, &stage, &stage); more;
	     more = hull_sexpr_next(&spec->doc, &stage, &stage)) {
		static const char *const keys[] = { "base", "steps", "runtime" };
		char                     name[256] = "";
		char                     ref[400];
		char                     path[64];
		options                  sub = *o;
		int                      fd = memfd_create("hull-stage", MFD_CLOEXEC);
		int                      status;

		record_text(spec, &stage, "name", name, sizeof name);
		snprintf(ref, sizeof ref, "%s%s", stage_prefix, name);
		if (fd < 0 || write(fd, "(build ", 7u) != 7) {
			fprintf(stderr, "hull: build: stage %s: %s\n", name, strerror(errno));
			return 1;
		}
		for (unsigned i = 0u; i < 3u; i++) {
			hull_sexpr_form found;

			if (hull_spec_find(spec, &stage, keys[i], &found) &&
			    (write(fd, spec->doc.data + found.offset, found.extent) != (ssize_t)found.extent ||
			     write(fd, "\n", 1u) != 1)) {
				close(fd);
				return 1;
			}
		}
		if (write(fd, ")\n", 2u) != 2) {
			close(fd);
			return 1;
		}
		snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
		sub.file = path;
		fprintf(stderr, "hull: build: stage %s\n", name);
		status = build_file(&sub, registry, ref, 0);
		close(fd);
		if (status != 0)
			return status;
	}
	return 0;
}

/* A copy's source with wildcards, as docker has them: each name in `root` that
 * `rest` matches, below `done`, into `found`, by name. A stage's links are
 * followed within its tree. */
static void wild_names(int root, int within, const char *done, const char *rest, char **found,
                       unsigned *count, unsigned max)
{
	struct open_how  how = { .flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC,
	                         .resolve = within ? RESOLVE_IN_ROOT : 0u };
	size_t           part = strcspn(rest, "/");
	char             pattern[1024];
	char             path[4096];
	const char      *after = rest + part + strspn(rest + part, "/");
	struct dirent  **names = NULL;
	int              entries;
	int              dir;

	if (part >= sizeof pattern)
		return;
	snprintf(pattern, sizeof pattern, "%.*s", (int)part, rest);
	if (strpbrk(pattern, "*?[") == NULL) {
		struct stat st;

		if ((size_t)snprintf(path, sizeof path, "%s%s%s", done, pattern, *after != '\0' ? "/" : "") >=
		    sizeof path)
			return;
		if (*after != '\0')
			wild_names(root, within, path, after, found, count, max);
		else if (*count <= max && fstatat(root, path[0] != '\0' ? path : ".", &st, AT_SYMLINK_NOFOLLOW) == 0 &&
		         (found[*count] = strdup(path)) != NULL)
			(*count)++;
		return;
	}
	if ((dir = (int)syscall(SYS_openat2, root, done[0] != '\0' ? done : ".", &how, sizeof how)) < 0)
		return;
	entries = scandirat(dir, ".", &names, NULL, alphasort);
	for (int i = 0; i < entries; i++) {
		const char *name = names[i]->d_name;

		if (strcmp(name, ".") != 0 && strcmp(name, "..") != 0 && ignore_match(pattern, name) &&
		    (size_t)snprintf(path, sizeof path, "%s%s%s", done, name, *after != '\0' ? "/" : "") <
		        sizeof path) {
			if (*after != '\0')
				wild_names(root, within, path, after, found, count, max);
			else if (*count <= max && (found[*count] = strdup(path)) != NULL)
				(*count)++;
		}
		free(names[i]);
	}
	free(names);
	close(dir);
}

/* What a copy's (exclude ...) leaves out of the names its wildcard found; a
 * directory's own are left out as it is laid. */
static int wild_ignored(const hull_spec *spec, const hull_sexpr_form *item, int root, const char *name)
{
	char           *patterns[512];
	unsigned        count = 0u;
	hull_sexpr_form word;
	hull_sexpr_form list;
	struct stat     st;
	int             out;

	if (!hull_spec_find(spec, item, "exclude", &list) || fstatat(root, name, &st, 0) != 0 ||
	    S_ISDIR(st.st_mode))
		return 0;
	hull_sexpr_child(&spec->doc, &list, &word);
	while (hull_sexpr_next(&spec->doc, &word, &word) && count < 512u) {
		char   text[1024];
		size_t got;

		if (hull_sexpr_value(&spec->doc, &word, (uint8_t *)text, sizeof text - 1u, &got) !=
		    HULL_SEXPR_OK)
			continue;
		text[got] = '\0';
		if ((patterns[count] = strdup(text)) != NULL)
			count++;
	}
	while (name[0] == '.' && name[1] == '/')
		name += 2;
	out = ignored(patterns, count, name);
	for (unsigned i = 0u; i < count; i++)
		free(patterns[i]);
	return out;
}

/* One copy whose source has wildcards, `item`, written once for each name it
 * matches: how many, or -1 with `why`. */
static int wild_copy(hull_store *store, const char *base, const hull_spec *spec, const uint8_t *data,
                     const hull_sexpr_form *item, const char *from, text_buf *into, char *why,
                     size_t why_cap)
{
	static char    *found[MAX_STEP_INPUTS + 1u];
	unsigned        count = 0u;
	unsigned        kept = 0u;
	char            stage[256];
	char            to[4096] = "";
	char            tree[4500];
	const char     *lead = from[0] == '/' ? "/" : "";
	int             within = record_text(spec, item, "stage", stage, sizeof stage);
	int             root;
	hull_sexpr_form entry;
	hull_sexpr_form value;

	if (within) {
		if (stage_tree(store, stage, tree, sizeof tree, why, why_cap) != 0)
			return -1;
	} else {
		snprintf(tree, sizeof tree, "%.4400s", from[0] == '/' ? "/" : base);
	}
	if ((root = open(tree, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) {
		snprintf(why, why_cap, "%.4000s: %s", tree, strerror(errno));
		return -1;
	}
	wild_names(root, within, "", from + strspn(from, "/"), found, &count, MAX_STEP_INPUTS);
	hull_spec_find(spec, item, "from", &entry);
	hull_sexpr_child(&spec->doc, &entry, &value);
	hull_sexpr_next(&spec->doc, &value, &value);
	record_text(spec, item, "to", to, sizeof to);
	for (unsigned i = 0u; i < count; i++) {
		char name[4100];

		snprintf(name, sizeof name, "%s%s", lead, found[i]);
		if (!wild_ignored(spec, item, root, found[i])) {
			kept++;
			add_text(into, " ");
			add_bytes(into, (const char *)data + item->offset, value.offset - item->offset);
			if (add_quoted(into, (const uint8_t *)name, strlen(name)) != 0)
				into->failed = 1;
			add_bytes(into, (const char *)data + value.offset + value.extent,
			          item->offset + item->extent - value.offset - value.extent);
		}
		free(found[i]);
	}
	close(root);
	if (kept > 1u && to[strlen(to) - 1u] != '/') {
		snprintf(why, why_cap, "%.2000s matches %u names, and %.2000s is not said to be a "
		         "directory, by a slash at its end", from, kept, to);
		return -1;
	}
	return (int)kept;
}

/* The build's copies with wildcards in their sources, `*`, `?` and `[a-z]`,
 * written out as the files they match now, in `data`: 1 where any was, 0
 * where none, -1 with `why`. A file of the very name is that file. One that
 * matches nothing is left out where its step copies something else, as
 * docker's `COPY package.json yarn.lock* ./` is written for. */
static int wild_copies(const options *o, hull_store *store, const hull_spec *spec, uint8_t *data,
                       size_t *length, char *why, size_t why_cap)
{
	static rewrite  rewrites[MAX_REWRITES];
	unsigned        count = 0u;
	hull_sexpr_form steps;
	hull_sexpr_form step;
	hull_sexpr_form entry;
	hull_sexpr_form item;
	int             result = 0;
	int             more;

	more = hull_spec_find(spec, &spec->build, "steps", &steps) &&
	       hull_sexpr_child(&spec->doc, &steps, &step);
	for (more = more && hull_sexpr_next(&spec->doc, &step, &step); more && result == 0;
	     more = hull_sexpr_next(&spec->doc, &step, &step)) {
		text_buf now = { 0 };
		int      wild = 0;
		int      copies = 0;
		int      go;

		if (!hull_spec_find(spec, &step, "copy", &entry))
			continue;
		hull_sexpr_child(&spec->doc, &entry, &item);
		for (go = hull_sexpr_next(&spec->doc, &item, &item); go && result == 0;
		     go = hull_sexpr_next(&spec->doc, &item, &item)) {
			char        from[4096];
			char        stage[256];
			char        plain[8200];
			struct stat st;
			int         n = 0;

			if (record_text(spec, &item, "from", from, sizeof from) &&
			    strpbrk(from, "*?[") != NULL) {
				int staged = record_text(spec, &item, "stage", stage, sizeof stage);

				snprintf(plain, sizeof plain, "%s%s%s", from[0] == '/' ? "" : o->base,
				         from[0] == '/' ? "" : "/", from);
				if (staged || lstat(plain, &st) != 0) {
					if (staged && strstr(from, "..") != NULL) {
						snprintf(why, why_cap, "%.2000s: a stage's path holds ..", from);
						n = -1;
					} else {
						n = wild_copy(store, o->base, spec, data, &item, from, &now, why, why_cap);
					}
					if (n < 0)
						result = -1;
					else if (n == 0)
						fprintf(stderr, "hull: build: %s: nothing of that name to copy\n", from);
					wild = 1;
					copies += n > 0 ? n : 0;
					continue;
				}
			}
			copies++;
			add_text(&now, " ");
			add_bytes(&now, (const char *)data + item.offset, item.extent);
		}
		/* None at all is said by the copy, which finds no such file. */
		if (wild && copies > 0 && result == 0) {
			text_buf whole = { 0 };

			add_text(&whole, "(copy");
			add_bytes(&whole, now.data, now.length);
			add_text(&whole, ")");
			whole.failed |= now.failed;
			if (add_rewrite(rewrites, &count, entry.offset, entry.extent, &whole) != 0) {
				snprintf(why, why_cap, "more copies than one build may have");
				result = -1;
			}
		}
		free(now.data);
	}
	if (apply_rewrites(o->file, data, length, rewrites, count, result != 0) != 0 && result == 0) {
		snprintf(why, why_cap, "too large once its copies are written out");
		result = -1;
	}
	return result != 0 ? -1 : count > 0u;
}

static int build_file(options *o, const hull_registry *registry, const char *ref, int check)
{
	static char     first_pass[MAX_BUILD_STEPS][65];
	char            base_hex[65];
	char            build_arch[64];
	unsigned        index = 0u;
	int             pass = 0;
	static uint8_t  canonical[HULL_PLAN_TEXT];
	static uint8_t  work[3u * HULL_PLAN_TEXT];
	hull_spec       spec;
	hull_spec_error error;
	hull_store      store;
	hull_sexpr_form steps;
	hull_sexpr_form step;
	uint8_t        *data;
	size_t          length;
	char            base[4096];
	char            parent[65];
	char            why[4400] = "";
	int             held = -1;
	int             result = 1;
	int             more;
	int             status_of_empty;
	int             wild;

	data = read_file(o->file, &length);
	if (data == NULL)
		return 1;
	if (hull_spec_open(&spec, data, length, &error) != HULL_SPEC_OK) {
		fprintf(stderr, "%s:%u:%u: %s%s%s\n", o->file, error.line, error.column, error.path,
		        error.path[0] != '\0' ? ": " : "", error.reason);
		free(data);
		return 1;
	}
	if (!spec.has_build) {
		fprintf(stderr, "%s: there is no (build ...) to build\n", o->file);
		free(data);
		return 1;
	}
	/* Before the store is held: a stage holds it for itself. */
	if (build_stages(o, registry, &spec, data, length) != 0) {
		free(data);
		return 1;
	}
	if (open_store(&store, 1) != 0) {
		free(data);
		return 1;
	}
	/* Held from the base to the tag, so that gc, which waits for it,
	 * cannot take a manifest no ref names yet. */
	if ((held = hull_store_hold(&store, why, sizeof why)) < 0)
		goto done;
	wild = wild_copies(o, &store, &spec, data, &length, why, sizeof why);
	if (wild > 0 && hull_spec_open(&spec, data, length, &error) != HULL_SPEC_OK) {
		snprintf(why, sizeof why, "%s: %s, once its copies are written out", error.path, error.reason);
		wild = -1;
	}
	if (wild < 0)
		goto done;
	record_text(&spec, &spec.build, "base", base, sizeof base);
	if (strncmp(base, "dir:", 4u) == 0) {
		step_input in;
		char       absolute[8200];

		snprintf(absolute, sizeof absolute, "%s%s%s", base[4] == '/' ? "" : o->base,
		         base[4] == '/' ? "" : "/", base + 4);
		if (input_of(&store, absolute, NULL, &in, why, sizeof why) != 0 || in.manifest[0] == '\0') {
			if (in.manifest[0] == '\0' && why[0] == '\0')
				snprintf(why, sizeof why, "%.4000s: a dir base is a directory", absolute);
			goto done;
		}
		snprintf(parent, sizeof parent, "%s", in.manifest);
	} else if (strcmp(base, "scratch") == 0) {
		/* Nothing: an empty directory's tree, as a Dockerfile's scratch. */
		step_input in;
		char       empty[4400];

		snprintf(empty, sizeof empty, "%s/tmp/scratch-XXXXXX", store.root);
		if (mkdtemp(empty) == NULL) {
			snprintf(why, sizeof why, "%.4000s: %s", empty, strerror(errno));
			goto done;
		}
		chmod(empty, 0755);
		status_of_empty = input_of(&store, empty, NULL, &in, why, sizeof why);
		rmdir(empty);
		if (status_of_empty != 0)
			goto done;
		snprintf(parent, sizeof parent, "%s", in.manifest);
	} else if (strncmp(base, "stage:", 6u) == 0) {
		char named[400];

		snprintf(named, sizeof named, "%s%.300s", stage_prefix, base + 6);
		if (stage_prefix[0] == '\0' ||
		    hull_store_resolve(&store, named, parent, why, sizeof why) != 0) {
			snprintf(why, sizeof why, "%.300s: there is no such stage before this one", base);
			goto done;
		}
	} else if (hull_store_resolve(&store, base, parent, why, sizeof why) != 0) {
		hull_commit made;

		why[0] = '\0';
		fprintf(stderr, "hull: build: %s is not in the store; pulling it\n", base);
		if (hull_pull(&store, base, base, host_arch(), HULL_BUILDER, &made, why,
		              sizeof why) != 0)
			goto done;
		snprintf(parent, sizeof parent, "%s", made.manifest);
	}
	fprintf(stderr, "hull: build: base %s is sha256:%s\n", base, parent);
	snprintf(base_hex, sizeof base_hex, "%s", parent);
	/* The base's arch is the build's: each step runs as it, translated on
	 * chroot where it is foreign (section 4.4), and each tree is stored as
	 * it, a step's programs being the base's. */
	{
		char name[80];

		snprintf(name, sizeof name, "sha256:%s", base_hex);
		if (hull_store_arch(&store, name, build_arch, why, sizeof why) != 0)
			goto done;
		if (strcmp(build_arch, "none") == 0)
			snprintf(build_arch, sizeof build_arch, "%s", host_arch());
		if (strspn(build_arch, "abcdefghijklmnopqrstuvwxyz0123456789_") != strlen(build_arch)) {
			snprintf(why, sizeof why, "the base's manifest's arch is not a name");
			goto done;
		}
	}

	/* With --check, Appendix E's test of a build: every step run twice
	 * from the base, the cache read by neither, and each step's two
	 * manifests the same. */
next_pass:
	if (check)
		fprintf(stderr, "hull: build: pass %d of 2\n", pass + 1);
	snprintf(parent, sizeof parent, "%s", base_hex);
	index = 0u;
	more = hull_spec_find(&spec, &spec.build, "steps", &steps) &&
	       hull_sexpr_child(&spec.doc, &steps, &step);
	for (more = more && hull_sexpr_next(&spec.doc, &step, &step); more;
	     more = hull_sexpr_next(&spec.doc, &step, &step), index++) {
		static step_input inputs[MAX_STEP_INPUTS];
		hull_sexpr_form   entry;
		hull_sexpr_form   item;
		char              name[256] = "";
		static char       run_line[HULL_PLAN_TEXT];
		char              backend[64] = "";
		char              owners_path[4600];
		char              tar_path[4600];
		int               exported;
		static char       drops[64][4096];
		const char       *drop[66];
		unsigned          dropping = 0u;
		char              key_hex[65];
		char              cache[96];
		char              scratch[4400];
		char              root_path[4500];
		hull_sha256       h;
		uint8_t           key[32];
		uint32_t          canonical_length = 0u;
		unsigned          input_count = 0u;
		int               network;
		int               has_run;
		int               ok;
		char              step_user[128];

		record_text(&spec, &step, "name", name, sizeof name);
		has_run = record_text(&spec, &step, "run", run_line, sizeof run_line);
		/* One not read is no step without one, which would be tagged as if
		 * it had run. */
		if (!has_run && hull_spec_find(&spec, &step, "run", &entry)) {
			snprintf(why, sizeof why, "step %s: its run line is longer than %u bytes", name,
			         (unsigned)sizeof run_line - 1u);
			goto done;
		}
		record_text(&spec, &step, "backend", backend, sizeof backend);
		/* Exported where a machine runs: a step of copies alone gives no
		 * owner, and its tree is the directory as it stands. A step with a
		 * run line, on any engine, is an overlay whose tree is taken as a
		 * tar, owners and all -- on docker an import given the parent's
		 * owners and docker export, the user's uid it ran as being the
		 * commit's root as the namespace's root is on chroot. */
		exported = has_run;
		network = hull_spec_find(&spec, &step, "network", &entry) &&
		          hull_sexpr_child(&spec.doc, &entry, &item) &&
		          hull_sexpr_next(&spec.doc, &item, &item) &&
		          hull_sexpr_is(&spec.doc, &item, "true");
		if (hull_sexpr_to_canonical(&spec.doc, &step, canonical, sizeof canonical,
		                            &canonical_length, work, sizeof work) != HULL_SEXPR_OK) {
			snprintf(why, sizeof why, "step %s could not be put in canonical form", name);
			goto done;
		}
		/* The inputs: what (inputs ...) names, then each copy's from. */
		if (hull_spec_find(&spec, &step, "inputs", &entry)) {
			int go;

			hull_sexpr_child(&spec.doc, &entry, &item);
			for (go = hull_sexpr_next(&spec.doc, &item, &item); go;
			     go = hull_sexpr_next(&spec.doc, &item, &item)) {
				char   text[4096];
				char   absolute[8200];
				size_t n;

				if (input_count == MAX_STEP_INPUTS ||
				    hull_sexpr_value(&spec.doc, &item, (uint8_t *)text, sizeof text - 1u, &n) !=
				        HULL_SEXPR_OK) {
					snprintf(why, sizeof why, "step %s: too many inputs, or one too long", name);
					goto done;
				}
				text[n] = '\0';
				snprintf(absolute, sizeof absolute, "%s%s%s", text[0] == '/' ? "" : o->base,
				         text[0] == '/' ? "" : "/", text);
				if (input_of(&store, absolute, NULL, &inputs[input_count++], why, sizeof why) != 0)
					goto done;
			}
		}
		if (hull_spec_find(&spec, &step, "copy", &entry)) {
			int go;

			hull_sexpr_child(&spec.doc, &entry, &item);
			for (go = hull_sexpr_next(&spec.doc, &item, &item); go;
			     go = hull_sexpr_next(&spec.doc, &item, &item)) {
				char from[4096];
				char stage[256];
				char absolute[8200];
				char tree[4500];
				int  staged;

				if (input_count == MAX_STEP_INPUTS ||
				    !record_text(&spec, &item, "from", from, sizeof from)) {
					snprintf(why, sizeof why, "step %s: too many copies", name);
					goto done;
				}
				/* From a stage's tree, which `from` must not leave. */
				staged = record_text(&spec, &item, "stage", stage, sizeof stage);
				if (staged) {
					if (strstr(from, "..") != NULL) {
						snprintf(why, sizeof why, "step %s: a stage's path holds ..", name);
						goto done;
					}
					if (stage_tree(&store, stage, tree, sizeof tree, why, sizeof why) != 0)
						goto done;
					snprintf(absolute, sizeof absolute, "%s/%.3600s", tree, from);
				} else {
					snprintf(absolute, sizeof absolute, "%s%s%s", from[0] == '/' ? "" : o->base,
					         from[0] == '/' ? "" : "/", from);
				}
				if (input_of(&store, absolute, staged ? tree : NULL, &inputs[input_count++], why, sizeof why) != 0)
					goto done;
				if (staged) {
					hull_sha256 with;
					uint8_t     none[32];

					/* The same key as ever where there are none. */
					hull_sha256_init(&with);
					hull_sha256_final(&with, none);
					hull_sha256_init(&with);
					if (stage_capabilities(&store, stage, from, "", &with, NULL, NULL, why,
					                       sizeof why) != 0)
						goto done;
					hull_sha256_final(&with, inputs[input_count - 1u].capabilities);
					inputs[input_count - 1u].capable =
					    memcmp(inputs[input_count - 1u].capabilities, none, 32u) != 0;
				}
			}
		}
		/* The key: the parent, the step as it is written, the inputs as
		 * they are, and with a network, the refresh period it falls in. */
		hull_sha256_init(&h);
		/* 2 since 2026-12-10: a step of 1 was given its parent's tree without
		 * the setuid and setgid bits of another owner's files, and without
		 * any file's capabilities, and what it made of that is not kept. */
		hull_sha256_update(&h, "hull build step 2\n", 18u);
		hull_sha256_update(&h, parent, 64u);
		hull_sha256_update(&h, canonical, canonical_length);
		/* Until 2026-12-17 a file copied to the step's own workdir, no slash
		 * after it, became a file of that name: not what was kept of one. */
		{
			char workdir[4096];

			if (record_text(&spec, &step, "workdir", workdir, sizeof workdir) &&
			    hull_spec_find(&spec, &step, "copy", &entry)) {
				int go;

				hull_sexpr_child(&spec.doc, &entry, &item);
				for (go = hull_sexpr_next(&spec.doc, &item, &item); go;
				     go = hull_sexpr_next(&spec.doc, &item, &item)) {
					char to[4096];

					if (record_text(&spec, &item, "to", to, sizeof to) && strcmp(to, workdir) == 0)
						hull_sha256_update(&h, "into the workdir\n", 17u);
				}
			}
		}
		/* Until 2026-12-30 a run line of 8192 bytes or more was not run: not
		 * what was kept of one either. */
		if (has_run && strlen(run_line) > 8191u)
			hull_sha256_update(&h, "a long run line\n", 16u);
		for (unsigned i = 0u; i < input_count; i++) {
			hull_sha256_update(&h, inputs[i].digest, 32u);
			if (inputs[i].capable)
				hull_sha256_update(&h, inputs[i].capabilities, 32u);
		}
		if (network) {
			char      refresh[64] = "7d";
			char      bucket[40];
			long long period;
			int       n;

			record_text(&spec, &step, "refresh", refresh, sizeof refresh);
			period = seconds_of(refresh);
			n = snprintf(bucket, sizeof bucket, "network %lld",
			             period > 0 ? (long long)time(NULL) / period : 0LL);
			hull_sha256_update(&h, bucket, (size_t)n);
		}
		hull_sha256_final(&h, key);
		hex_of_bytes(key, 32u, key_hex);
		snprintf(cache, sizeof cache, "build/cache/%s", key_hex);
		if (index == MAX_BUILD_STEPS) {
			snprintf(why, sizeof why, "more than %u steps", MAX_BUILD_STEPS);
			goto done;
		}
		if (!check && hull_store_resolve(&store, cache, parent, why, sizeof why) == 0) {
			fprintf(stderr, "hull: build: step %s: cached, sha256:%s\n", name, parent);
			continue;
		}
		why[0] = '\0';
		fprintf(stderr, "hull: build: step %s\n", name);

		/* Its tree: the parent, as a directory the step writes. */
		snprintf(scratch, sizeof scratch, "%s/tmp/build-XXXXXX", store.root);
		if (mkdtemp(scratch) == NULL) {
			snprintf(why, sizeof why, "%.4000s: %s", scratch, strerror(errno));
			goto done;
		}
		/* Not setgid, though the store's directory may be: what is made in
		 * it takes the user's own group, which a machine's namespace maps,
		 * and not one overlayfs could not copy up, EOVERFLOW. */
		if (chmod(scratch, 0700) != 0) {
			snprintf(why, sizeof why, "%.4000s: %s", scratch, strerror(errno));
			goto done;
		}
		snprintf(root_path, sizeof root_path, "%s/root", scratch);
		{
			char        named[80];
			uint64_t    skipped = 0u;
			uint8_t    *runtime = NULL;
			size_t      runtime_length = 0u;
			hull_commit made;
			int         root = -1;
			unsigned    copied = 0u;
			hull_owner *owners = NULL;   /* the parent's, and capabilities copied */
			size_t      owner_count = 0u;

			snprintf(named, sizeof named, "sha256:%s", parent);
			store.gives = 1;
			ok = hull_store_materialize(&store, named, root_path, &skipped, why, sizeof why) == 0 &&
			     hull_store_runtime(&store, named, &runtime, &runtime_length, why, sizeof why) == 0 &&
			     (root = open(root_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) >= 0;
			/* Exported, the step's machine is an overlay of that copy, the
			 * parent's owners given back in it and its tree exported, so an
			 * owner it gives, a package's own user's, is kept with no file
			 * of another owner on the user's disk (section 7). */
			snprintf(owners_path, sizeof owners_path, "%s/owners.list", scratch);
			snprintf(tar_path, sizeof tar_path, "%s/tree.tar", scratch);
			ok = ok && hull_store_given(&store, named, &owners, &owner_count, why, sizeof why) == 0;
			/* The workdir before the copies, which may be into it. */
			{
				char workdir[4096];

				if (ok && record_text(&spec, &step, "workdir", workdir, sizeof workdir))
					ok = make_workdir(root, name, workdir, why, sizeof why);
			}
			/* The copies, each its committed tree or its file, at its to. */
			if (ok && hull_spec_find(&spec, &step, "copy", &entry)) {
				int go;
				unsigned first = input_count;

				hull_sexpr_child(&spec.doc, &entry, &item);
				for (go = hull_sexpr_next(&spec.doc, &item, &item); go;
				     go = hull_sexpr_next(&spec.doc, &item, &item))
					copied++;
				first = input_count - copied;
				hull_sexpr_child(&spec.doc, &entry, &item);
				for (go = hull_sexpr_next(&spec.doc, &item, &item); go && ok;
				     go = hull_sexpr_next(&spec.doc, &item, &item), first++) {
					char to[4096];
					char laid[4500];

					snprintf(laid, sizeof laid, "%s/laid", scratch);
					record_text(&spec, &item, "to", to, sizeof to);
					if (record_true(&spec, &item, "unpack")) {
						ok = unpack_tar(inputs[first].real, laid, why, sizeof why) == 0 &&
						     lay_tree(root, laid, to, owners, &owner_count, why, sizeof why) == 0;
						hull_store_remove_tree(AT_FDCWD, laid);
						continue;
					}
					copied_to(&inputs[first], to, sizeof to);
					into_directory(root, &inputs[first], to, sizeof to);
					if (inputs[first].manifest[0] == '\0') {
						ok = copy_file(root, inputs[first].real, to, why, sizeof why) == 0;
						continue;
					}
					ok = lay_copy(&store, &inputs[first], laid, why, sizeof why) == 0;
					if (ok) {
						char           *patterns[512];
						unsigned        patterns_count = 0u;
						hull_sexpr_form list;
						char            from[4096];

						if (hull_spec_find(&spec, &item, "exclude", &list) &&
						    record_text(&spec, &item, "from", from, sizeof from)) {
							hull_sexpr_form word;

							hull_sexpr_child(&spec.doc, &list, &word);
							while (hull_sexpr_next(&spec.doc, &word, &word) && patterns_count < 512u) {
								char   text[1024];
								size_t got;

								/* A file's string, escapes and all, no canonical atom. */
								if (hull_sexpr_value(&spec.doc, &word, (uint8_t *)text,
								                     sizeof text - 1u, &got) != HULL_SEXPR_OK)
									continue;
								text[got] = '\0';
								if ((patterns[patterns_count] = strdup(text)) != NULL)
									patterns_count++;
							}
							exclude_from(from, laid, patterns, patterns_count);
							for (unsigned p = 0u; p < patterns_count; p++)
								free(patterns[p]);
						}
						ok = lay_tree(root, laid, to, owners, &owner_count, why, sizeof why) == 0;
					}
					hull_store_remove_tree(AT_FDCWD, laid);
				}
			}
			if (ok && copied != 0u && hull_spec_find(&spec, &step, "copy", &entry)) {
				unsigned first = input_count - copied;
				int      go;

				hull_sexpr_child(&spec.doc, &entry, &item);
				for (go = hull_sexpr_next(&spec.doc, &item, &item); go && ok;
				     go = hull_sexpr_next(&spec.doc, &item, &item), first++) {
					char from[4096];
					char stage[256];
					char to[4096];

					if (!inputs[first].capable ||
					    !record_text(&spec, &item, "stage", stage, sizeof stage) ||
					    record_true(&spec, &item, "unpack"))
						continue;
					record_text(&spec, &item, "from", from, sizeof from);
					record_text(&spec, &item, "to", to, sizeof to);
					copied_to(&inputs[first], to, sizeof to);
					into_directory(root, &inputs[first], to, sizeof to);
					if (tree_place(root, to, sizeof to) != 0)
						continue;
					ok = stage_capabilities(&store, stage, from, to, NULL, &owners, &owner_count,
					                        why, sizeof why) == 0;
				}
			}
			if (ok && copied != 0u)
				stale_capabilities(root, owners, &owner_count);
			if (ok && exported) {
				int list = open(owners_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);

				ok = list >= 0 && hull_owners_write(list, owners, owner_count) == 0;
				if (list >= 0 && close(list) != 0)
					ok = 0;
				if (!ok)
					snprintf(why, sizeof why, "%.4000s: %s", owners_path, strerror(errno));
			}
			/* The run line, in a chroot machine on the tree, or the
			 * engine the step names. */
			if (ok && has_run) {
				text_buf conf = { 0 };
				options  sub = { .wait = -1 };
				char     conf_path[4600];
				char     workdir[4096] = "/";
				FILE    *f;
				int      status;

				if (runtime != NULL) {
					hull_sexpr_doc  doc;
					hull_sexpr_form top;
					hull_sexpr_form found;

					if (hull_sexpr_open(&doc, runtime, runtime_length, HULL_SEXPR_CANONICAL,
					                    NULL) == HULL_SEXPR_OK && hull_sexpr_first(&doc, &top) &&
					    record_find(&doc, &top, "workdir", &found)) {
						hull_sexpr_form head;
						hull_sexpr_form value;

						hull_sexpr_child(&doc, &found, &head);
						hull_sexpr_next(&doc, &head, &value);
						if (value.content_length < sizeof workdir) {
							memcpy(workdir, doc.data + value.content, value.content_length);
							workdir[value.content_length] = '\0';
						}
					}
				}
				/* The step's own, made in the tree where it is missing, as
				 * docker makes a WORKDIR. */
				record_text(&spec, &step, "workdir", workdir, sizeof workdir);
				ok = make_workdir(root, name, workdir, why, sizeof why);
				add_text(&conf, "(machine (source ");
				add_text(&conf, "\"dir:");
				add_text(&conf, root_path);
				add_text(&conf, "\") (mutable overlay) (owners ");
				add_quoted(&conf, (const uint8_t *)owners_path, strlen(owners_path));
				add_text(&conf, ") (export ");
				add_quoted(&conf, (const uint8_t *)tar_path, strlen(tar_path));
				add_text(&conf, ") (backend ");
				add_text(&conf, backend[0] == '\0' || strcmp(backend, "ns") == 0 ? "chroot" :
				                backend);
				add_text(&conf, ") (hostname \"build-");
				add_bytes(&conf, key_hex, 12u);
				add_text(&conf, "\")");
				if (record_text(&spec, &step, "user", step_user, sizeof step_user)) {
					add_text(&conf, " (user ");
					add_quoted(&conf, (const uint8_t *)step_user, strlen(step_user));
					add_text(&conf, ")");
				} else if (hull_spec_find(&spec, &step, "user", &entry)) {
					/* Left out, the step would run as root. */
					snprintf(why, sizeof why, "step %s: its user is longer than %zu bytes", name,
					         sizeof step_user - 1u);
					ok = 0;
				}
				if (strcmp(build_arch, host_arch()) != 0) {
					add_text(&conf, " (arch ");
					add_text(&conf, build_arch);
					add_text(&conf, ")");
				}
				/* (network true) is the host's on chroot, and on a vm its
				 * own; otherwise none. */
				if (!network)
					add_text(&conf, " (network none)");
				else if (backend[0] == '\0' || strcmp(backend, "ns") == 0 ||
				         strcmp(backend, "chroot") == 0)
					add_text(&conf, " (network host)");
				add_text(&conf, " (workdir ");
				add_quoted(&conf, (const uint8_t *)workdir, strlen(workdir));
				add_text(&conf, ") (command \"/bin/sh\" \"-c\" ");
				if (add_quoted(&conf, (const uint8_t *)run_line, strlen(run_line)) != 0) {
					snprintf(why, sizeof why, "step %s: its run line holds what a string cannot",
					         name);
					ok = 0;
				}
				add_text(&conf, ")");
				step_env(&conf, runtime, runtime_length, &spec, &step);
				add_text(&conf, ")\n");
				snprintf(conf_path, sizeof conf_path, "%s/step.conf", scratch);
				if (ok && (conf.failed || strpbrk(root_path, "\"\\") != NULL ||
				           (f = fopen(conf_path, "w")) == NULL ||
				           fwrite(conf.data, 1u, conf.length, f) != conf.length || fclose(f) != 0)) {
					snprintf(why, sizeof why, "step %s: its machine could not be written", name);
					ok = 0;
				}
				free(conf.data);
				if (ok) {
					sub.file = conf_path;
					sub.stream = stderr;
					sub.base = scratch;
					status = run(&sub, registry, NULL);
					if (status != 0) {
						snprintf(why, sizeof why, "step %s exited %d", name, status);
						ok = 0;
					}
				}
			}
			/* What a step leaves that is not the tree's: /tmp's contents,
			 * and what it says to discard; removed from a tree written in
			 * place, or left out of an exported one's commit. */
			if (exported) {
				dropping = 0u;
				drop[dropping++] = "/tmp/";
				if (ok && hull_spec_find(&spec, &step, "discard", &entry)) {
					int go;

					hull_sexpr_child(&spec.doc, &entry, &item);
					for (go = hull_sexpr_next(&spec.doc, &item, &item); go && dropping < 64u;
					     go = hull_sexpr_next(&spec.doc, &item, &item)) {
						size_t n;

						if (hull_sexpr_value(&spec.doc, &item, (uint8_t *)drops[dropping],
						                     sizeof drops[0] - 1u, &n) != HULL_SEXPR_OK)
							continue;
						drops[dropping][n] = '\0';
						drop[dropping] = drops[dropping];
						dropping++;
					}
				}
				drop[dropping] = NULL;
			}
			if (ok && !exported) {
				char        copy[4096];
				const char *leaf;
				int         tmp = in_tree(root, "/tmp/x", copy, sizeof copy, &leaf, 0);

				if (tmp >= 0) {
					DIR           *list = fdopendir(openat(tmp, ".", O_RDONLY | O_DIRECTORY |
					                                            O_CLOEXEC));
					struct dirent *gone;

					while (list != NULL && (gone = readdir(list)) != NULL)
						if (strcmp(gone->d_name, ".") != 0 && strcmp(gone->d_name, "..") != 0)
							hull_store_remove_tree(dirfd(list), gone->d_name);
					if (list != NULL)
						closedir(list);
					close(tmp);
				}
				if (hull_spec_find(&spec, &step, "discard", &entry)) {
					int go;

					hull_sexpr_child(&spec.doc, &entry, &item);
					for (go = hull_sexpr_next(&spec.doc, &item, &item); go;
					     go = hull_sexpr_next(&spec.doc, &item, &item)) {
						char   text[4096];
						size_t n;
						int    dir;

						if (hull_sexpr_value(&spec.doc, &item, (uint8_t *)text, sizeof text - 1u,
						                     &n) != HULL_SEXPR_OK)
							continue;
						text[n] = '\0';
						if ((dir = in_tree(root, text, copy, sizeof copy, &leaf, 0)) >= 0) {
							hull_store_remove_tree(dir, leaf);
							close(dir);
						}
					}
				}
			}
			if (root >= 0)
				close(root);
			/* Committed with its parent's runtime and A.5's provenance:
			 * the inputs, the parent and the step. */
			if (ok) {
				text_buf          provenance = { 0 };
				hull_commit_extra extra = { 0 };
				uint8_t           raw[32];
				char              atom[64];

				add_text(&provenance, "(10:provenance(5:build(6:inputs");
				for (unsigned i = 0u; i < input_count; i++) {
					add_text(&provenance, "32:");
					add_bytes(&provenance, inputs[i].digest, 32u);
				}
				add_text(&provenance, ")(6:parent32:");
				bytes_of_hex(parent, raw, 32u);
				add_bytes(&provenance, raw, 32u);
				add_text(&provenance, ")(4:step");
				add_bytes(&provenance, canonical, canonical_length);
				snprintf(atom, sizeof atom, "))(7:builder%zu:%s))", strlen(HULL_BUILDER),
				         HULL_BUILDER);
				add_text(&provenance, atom);
				extra.provenance = (const uint8_t *)provenance.data;
				extra.provenance_length = provenance.length;
				extra.runtime = runtime;
				extra.runtime_length = runtime_length;
				/* docker's step ran as the user, whose uid in its tar is
				 * the step's root; the others' tars are the machine's own
				 * ids, where 0 alone is root. */
				extra.user_root = strcmp(backend, "docker") == 0;
				if (!provenance.failed && exported) {
					int tar = open(tar_path, O_RDONLY | O_CLOEXEC);

					ok = tar >= 0 && hull_store_commit_tar(&store, tar, build_arch, cache, drop,
					                                       &extra, &made, why, sizeof why) == 0;
					if (tar < 0)
						snprintf(why, sizeof why, "step %s: its tree was not exported: %s", name,
						         strerror(errno));
					if (tar >= 0)
						close(tar);
				} else {
					/* A step of copies gives no owner, and takes none away: the
					 * tree on disk is the user's, and its parent's owners go on. */
					ok = !provenance.failed;
					extra.owners = owners;
					extra.owner_count = owner_count;
					ok = ok && hull_store_commit(&store, root_path, build_arch, cache, &extra, &made,
					                             why, sizeof why) == 0;
				}
				if (ok) {
					snprintf(parent, sizeof parent, "%s", made.manifest);
					fprintf(stderr, "hull: build: step %s: sha256:%s\n", name, parent);
				}
				if (ok && check && pass == 0)
					snprintf(first_pass[index], sizeof first_pass[index], "%s", parent);
				if (ok && check && pass == 1 && strcmp(first_pass[index], parent) != 0) {
					char then[80];
					char now[80];

					printf("step %s is not reproducible: sha256:%s, then sha256:%s%s\n", name,
					       first_pass[index], parent,
					       network ? "; it has a network, which Appendix E does not expect to "
					                 "reproduce" : "");
					snprintf(then, sizeof then, "sha256:%.64s", first_pass[index]);
					snprintf(now, sizeof now, "sha256:%.64s", parent);
					hull_store_diff(&store, then, now, print_change, NULL, why, sizeof why);
					snprintf(why, sizeof why, "the build is not reproducible");
					ok = 0;
				}
				free(provenance.data);
			}
			free(runtime);
			hull_owners_free(owners, owner_count);
			hull_store_remove_tree(AT_FDCWD, scratch);
			if (!ok) {
				if (why[0] == '\0')
					snprintf(why, sizeof why, "step %s could not be built", name);
				goto done;
			}
		}
	}
	if (check && pass++ == 0)
		goto next_pass;
	/* The build's own runtime over the tree's: a manifest of the same
	 * entries and provenance, its runtime the two laid together. */
	{
		hull_sexpr_form own;

		if (hull_spec_find(&spec, &spec.build, "runtime", &own)) {
			text_buf runtime = { 0 };
			uint8_t *carried = NULL;
			size_t   carried_length = 0u;
			char     named[80];
			char     hex[65];
			int      laid;

			snprintf(named, sizeof named, "sha256:%s", parent);
			laid = hull_store_runtime(&store, named, &carried, &carried_length, why,
			                          sizeof why) == 0 &&
			       build_runtime(&spec, &own, carried, carried_length, &runtime) == 0 &&
			       hull_store_with_runtime(&store, named, (const uint8_t *)runtime.data,
			                               runtime.length, hex, why, sizeof why) == 0;
			free(carried);
			free(runtime.data);
			if (!laid) {
				if (why[0] == '\0')
					snprintf(why, sizeof why, "the build's runtime could not be laid over its tree");
				goto done;
			}
			snprintf(parent, sizeof parent, "%s", hex);
			fprintf(stderr, "hull: build: its runtime: sha256:%s\n", parent);
		}
	}
	if (check)
		printf("reproducible: every step the same manifest twice\n");
	{
		char named[80];
		char hex[65];

		snprintf(named, sizeof named, "sha256:%s", parent);
		if (hull_store_tag(&store, named, ref, hex, why, sizeof why) != 0)
			goto done;
		printf("%s sha256:%s\n", ref, hex);
		result = 0;
	}
done:
	if (result != 0)
		fprintf(stderr, "hull: build: %s\n", why[0] != '\0' ? why : "it could not be built");
	stage_trees_gone();
	hull_store_release(held);
	hull_store_close(&store);
	free(data);
	return result;
}

/* A compose file's build: services, each its Dockerfile imported as
 * `hull import` prints it and built with its context as the file's
 * directory, under the ref the service runs from. Cached as any build is,
 * so a second `hull up` costs a look. Its output is stderr's: stdout is the
 * machines'. 0, or 1. */
static int compose_builds(const options *o, const hull_registry *registry)
{
	const hull_compose_build *list;
	unsigned                  count;
	char                     *text = hull_import_compose(o->file, NULL);
	int                       status = 0;

	if (text == NULL)
		return 1;
	free(text);
	count = hull_compose_builds(&list);
	for (unsigned i = 0u; i < count && status == 0; i++) {
		options sub = *o;
		char    context[8200];
		char    dockerfile[8600];
		char    path[64];
		int     out = dup(1);
		int     fd = memfd_create("hull-compose", MFD_CLOEXEC);

		snprintf(context, sizeof context, "%s%s%s", list[i].context[0] == '/' ? "" : o->base,
		         list[i].context[0] == '/' ? "" : "/", list[i].context);
		snprintf(dockerfile, sizeof dockerfile, "%s/%s", context, list[i].dockerfile);
		if (fd < 0 || out < 0) {
			perror("hull: up");
			return 1;
		}
		fprintf(stderr, "hull: up: building %s from %s\n", list[i].ref, dockerfile);
		fflush(stdout);
		dup2(fd, 1);
		status = hull_import_build(dockerfile, list[i].args, list[i].arg_count,
		                           list[i].target[0] != '\0' ? list[i].target : NULL);
		fflush(stdout);
		dup2(2, 1);
		if (status == 0) {
			snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
			sub.file = path;
			sub.base = realpath(context, NULL);
			status = sub.base == NULL ? 1 : build_file(&sub, registry, list[i].ref, 0);
			free(sub.base);
		}
		fflush(stdout);
		dup2(out, 1);
		close(out);
		close(fd);
	}
	return status != 0;
}

static int pull(const char *name, const char *ref, const char *arch, int objects);

/* A compose file's images the store has not, pulled as `docker compose
 * up` pulls them: each service's (source "IMAGE") but a local one or a
 * build's ref, which compose_builds() made. `hull run` of one machine
 * still asks for `hull pull` first; a compose file names its images to be
 * fetched, and a first `hull up` had stopped at "`hull pull` it first"
 * for each. Said on stderr; 0, or 1 where one cannot be pulled. */
static int compose_pulls(const options *o)
{
	char       *text = hull_import_compose(o->file, NULL);
	const char *at;
	int         status = 0;
	hull_store  store;
	int         opened = 0;

	if (text == NULL)
		return 1;
	for (at = strstr(text, "(source \""); at != NULL && status == 0; at = strstr(at, "(source \"")) {
		char        image[512];
		char        hex[65];
		char        why[512];
		const char *end;
		size_t      length;

		at += strlen("(source \"");
		end = strchr(at, '"');
		if (end == NULL || (length = (size_t)(end - at)) == 0u || length >= sizeof image)
			continue;
		memcpy(image, at, length);
		image[length] = '\0';
		/* A tree of the user's, or a build's ref, is not a registry's;
		 * nor import.c's word for a service with no image and no build,
		 * which the planner refuses saying so. */
		if (strcmp(image, "SET-A-SOURCE") == 0 || strncmp(image, "compose/", 8u) == 0 || strncmp(image, "dir:", 4u) == 0 ||
		    strncmp(image, "media:", 6u) == 0 || strncmp(image, "image:", 6u) == 0 ||
		    strncmp(image, "tar:", 4u) == 0 || strncmp(image, "pack:", 5u) == 0)
			continue;
		if (!opened) {
			if (open_store(&store, 1) != 0) {
				status = 1;
				break;
			}
			opened = 1;
		}
		if (hull_store_resolve(&store, image, hex, why, sizeof why) == 0)
			continue;
		hull_store_close(&store);
		opened = 0;
		fprintf(stderr, "hull: up: pulling %s, which the store has not\n", image);
		{
			int out = dup(1);

			fflush(stdout);
			dup2(2, 1);
			status = pull(image, image, NULL, 0) != 0;
			fflush(stdout);
			if (out >= 0) {
				dup2(out, 1);
				close(out);
			}
		}
	}
	if (opened)
		hull_store_close(&store);
	free(text);
	return status;
}

/* A Vagrantfile's shell provisioners, each machine's a build on its box,
 * as compose_builds() builds a service: so a second `hull up` costs a look
 * where Vagrant would run them once and keep the machine. 0, or 1. */
static int vagrant_builds(const options *o, const hull_registry *registry)
{
	const hull_vagrant_build *list;
	unsigned                  count;
	char                     *text = hull_vagrant_form(o->file, NULL);
	int                       status = 0;

	if (text == NULL)
		return 1;
	free(text);
	count = hull_vagrant_builds(&list);
	for (unsigned i = 0u; i < count && status == 0; i++) {
		options sub = *o;
		char    path[64];
		int     out = dup(1);
		int     fd = memfd_create("hull-vagrant", MFD_CLOEXEC);
		size_t  length = list[i].form != NULL ? strlen(list[i].form) : 0u;

		if (fd < 0 || out < 0 || length == 0u || write(fd, list[i].form, length) != (ssize_t)length) {
			perror("hull: up");
			return 1;
		}
		fprintf(stderr, "hull: up: provisioning %s\n", list[i].ref);
		snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
		sub.file = path;
		fflush(stdout);
		dup2(2, 1);
		status = build_file(&sub, registry, list[i].ref, 0);
		fflush(stdout);
		dup2(out, 1);
		close(out);
		close(fd);
	}
	return status != 0;
}

/* --- the other commands -------------------------------------------------- */

/* Whether a core answers, without starting one; or would, holding the
 * machines a core that went kept for it. */
/* The engine of the machine list_machines() was last asked for. */
static char listed_engine[64];
static char listed_board[320];  /* "[LOGIN@]ADDRESS PORT", a board's, or "" */

/* `hull ps`; or with `want`, nothing printed, and that machine's arch
 * into `arch`, "" where it says none, the host's: 0 where it is listed. */
static int list_machines(const char *want, char *arch, size_t cap)
{
	hull_wire      wire;
	hull_sexpr_doc body;
	hull_sexpr_form message;
	hull_sexpr_form item;
	int            more;
	int            status = connect_core(&wire, 0);

	if (status == 1) {
		if (want != NULL)
			return 1;
		printf("%-24s %-15s %-10s %-6s %s\n", "ID", "ADDRESS", "ENGINE", "CLASS", "STATE");
		return 0;
	}
	if (status != 0)
		return 2;
	send_request(&wire, "(4:list", 1u, NULL, NULL);
	if (hull_wire_read(&wire, &body) != HULL_WIRE_OK || !hull_msg_is(&body, "machines")) {
		hull_wire_close(&wire);
		return 2;
	}
	if (want == NULL)
		printf("%-24s %-15s %-10s %-6s %s\n", "ID", "ADDRESS", "ENGINE", "CLASS", "STATE");
	hull_sexpr_first(&body, &message);
	hull_sexpr_child(&body, &message, &item);
	for (more = hull_sexpr_next(&body, &item, &item); more;
	     more = hull_sexpr_next(&body, &item, &item)) {
		const char *keys[] = { "id", "address", "engine", "class", "state", "root", "arch", "board" };
		char        values[8][320] = { "", "", "", "", "", "", "", "" };
		hull_sexpr_form head;

		hull_sexpr_child(&body, &item, &head);
		if (!hull_sexpr_is(&body, &head, "machine"))
			continue;
		for (unsigned k = 0u; k < 8u; k++) {
			hull_sexpr_form entry;
			hull_sexpr_form name;
			hull_sexpr_form value;
			int             entries;

			hull_sexpr_child(&body, &item, &entry);
			for (entries = hull_sexpr_next(&body, &entry, &entry); entries;
			     entries = hull_sexpr_next(&body, &entry, &entry))
				if (hull_sexpr_child(&body, &entry, &name) &&
				    hull_sexpr_is(&body, &name, keys[k]) &&
				    hull_sexpr_next(&body, &name, &value))
					hull_msg_string(&body, &value, values[k], sizeof values[k]);
		}
		if (want != NULL) {
			if (strcmp(values[0], want) != 0)
				continue;
			snprintf(arch, cap, "%.63s", values[6]);
			snprintf(listed_engine, sizeof listed_engine, "%.63s", values[2]);
			snprintf(listed_board, sizeof listed_board, "%s", values[7]);
			hull_wire_close(&wire);
			return 0;
		}
		/* Root mode's machine says so, after its state (section 7). */
		printf("%-24s %-15s %-10s %-6s %s%s\n", values[0], values[1], values[2], values[3],
		       values[4], strcmp(values[5], "true") == 0 ? " ROOT" : "");
	}
	hull_wire_close(&wire);
	return want != NULL ? 1 : 0;
}

/* A string of a message as JSON's, its controls escaped. */
static void json_text(const uint8_t *text, size_t n)
{
	putchar('"');
	for (size_t i = 0u; i < n; i++) {
		if (text[i] == '"' || text[i] == '\\')
			printf("\\%c", text[i]);
		else if (text[i] < 0x20u)
			printf("\\u%04x", text[i]);
		else
			putchar(text[i]);
	}
	putchar('"');
}

/* Seconds as a person reads them: 9s, 4m05s, 2h10m, 3d04h. */
static void span_text(long long s, char *out, size_t cap)
{
	if (s < 0)
		s = 0;
	if (s < 60)
		snprintf(out, cap, "%llds", s);
	else if (s < 3600)
		snprintf(out, cap, "%lldm%02llds", s / 60, s % 60);
	else if (s < 86400)
		snprintf(out, cap, "%lldh%02lldm", s / 3600, s / 60 % 60);
	else
		snprintf(out, cap, "%lldd%02lldh", s / 86400, s / 3600 % 24);
}

static int ask_core(hull_wire *wire, hull_msg *m, hull_sexpr_doc *body, int *status, int start);

/* A string of a message on a line of a terminal's: its controls spaces. */
static void print_text(const hull_sexpr_doc *body, const hull_sexpr_form *text, size_t most)
{
	for (size_t i = 0u; i < text->content_length && i < most; i++)
		putchar(body->data[text->content + i] < 0x20u || body->data[text->content + i] == 0x7fu ?
		        ' ' : body->data[text->content + i]);
}

/* One of a run's numbers, 0 where it has none. */
static long long run_number(const hull_sexpr_doc *body, const hull_sexpr_form *run, const char *key)
{
	char     *text = hull_access_value(body, run, key);
	long long n = text != NULL ? strtoll(text, NULL, 10) : 0;

	free(text);
	return n;
}

/* `hull runs`: each machine run the core has the record of, what runs
 * first and then what ended lately, or with `all` every one kept; only
 * those with each label of `o`. A run's output is `hull logs`'s. */
static int list_runs(const options *o, int json, int all, int summary)
{
	unsigned        counts[3] = { 0u, 0u, 0u };   /* running, waiting, failed within the hour */
	hull_wire       wire;
	hull_msg        m = { 0 };
	hull_sexpr_doc  body;
	hull_sexpr_form message;
	hull_sexpr_form run;
	int             status;
	unsigned        shown = 0u;
	long long       now = (long long)time(NULL);

	hull_msg_raw(&m, "(4:runs");
	hull_msg_channel(&m, 1u);
	hull_msg_raw(&m, ")");
	/* The core is started to say, as for leases: the records outlive it. */
	if (ask_core(&wire, &m, &body, &status, 1) != 0)
		return status;
	if (json)
		printf("[");
	else if (!summary)
		printf("%-20s %-22s %-7s %-7s %-6s %-6s %-9s %s\n", "ID", "STATE", "TIME", "AGO", "CPU", "MEMORY", "DISK", "WHAT");
	for (int running = 1; running >= 0; running--) {
		unsigned ended_shown = 0u;

		hull_sexpr_first(&body, &message);
		hull_sexpr_child(&body, &message, &run);
		while (hull_sexpr_next(&body, &run, &run)) {
			hull_sexpr_form head;
			hull_sexpr_form list;
			hull_sexpr_form item;
			long long       started, ended, code, sig;
			long long       cpu, memory;
			char           *id, *engine, *why, *pool;
			char            state[80], took[24], ago[24] = "", spent[24] = "", used[24] = "";
			int             wanted = 1;

			if (run.kind != HULL_SEXPR_LIST || !hull_sexpr_child(&body, &run, &head) ||
			    !hull_sexpr_is(&body, &head, "run"))
				continue;
			ended = run_number(&body, &run, "ended");
			if ((ended == 0) != running || (!running && !all && ended_shown == 20u))
				continue;
			for (unsigned i = 0u; i < o->label_count && wanted; i++) {
				char   key[64];
				size_t n = strcspn(o->labels[i], "=");
				char  *value = NULL;

				snprintf(key, sizeof key, "%.*s", (int)(n < 63u ? n : 63u), o->labels[i]);
				wanted = hull_access_find(&body, &run, "labels", &list) &&
				         (value = hull_access_value(&body, &list, key)) != NULL &&
				         strcmp(value, o->labels[i] + n + 1u) == 0;
				free(value);
			}
			if (!wanted)
				continue;
			started = run_number(&body, &run, "started");
			code = run_number(&body, &run, "code");
			sig = run_number(&body, &run, "signal");
			id = hull_access_value(&body, &run, "id");
			engine = hull_access_value(&body, &run, "engine");
			why = hull_access_value(&body, &run, "why");
			pool = hull_access_value(&body, &run, "pool");
			cpu = run_number(&body, &run, "cpu");
			/* The most it had, as that is what a limit or a host must hold. */
			memory = run_number(&body, &run, "peak");
			ended_shown += !running;
			counts[0] += running && pool == NULL;
			counts[1] += pool != NULL;
			counts[2] += !running && (code != 0 || sig != 0) && now - ended < 3600;
			if (summary) {
				;
			} else if (json) {
				int first = 1;

				printf("%s{\"id\":", shown > 0u ? "," : "");
				json_text((const uint8_t *)(id != NULL ? id : ""), strlen(id != NULL ? id : ""));
				printf(",\"engine\":");
				json_text((const uint8_t *)(engine != NULL ? engine : ""), strlen(engine != NULL ? engine : ""));
				printf(",\"state\":\"%s\",\"asker\":%lld,\"started\":%lld,", pool != NULL ? "waiting" :
				       running ? "running" : "ended", run_number(&body, &run, "asker"), started);
				printf("\"pool\":");
				if (pool != NULL)
					json_text((const uint8_t *)pool, strlen(pool));
				else
					printf("null");
				/* Seconds and bytes, null where it was never measured. */
				if (cpu != 0)
					printf(",\"cpu\":%lld.%02lld", cpu / 1000000, cpu / 10000 % 100);
				else
					printf(",\"cpu\":null");
				if (running && run_number(&body, &run, "memory") != 0)
					printf(",\"memory\":%lld", run_number(&body, &run, "memory"));
				else
					printf(",\"memory\":null");
				if (run_number(&body, &run, "disk_of") != 0)
					printf(",\"disk\":%lld,\"disk_of\":%lld", run_number(&body, &run, "disk"),
					       run_number(&body, &run, "disk_of"));
				else
					printf(",\"disk\":null,\"disk_of\":null");
				if (memory != 0)
					printf(",\"peak\":%lld,\"ended\":", memory);
				else
					printf(",\"peak\":null,\"ended\":");
				if (running)
					printf("null,\"status\":null,\"why\":null");
				else {
					printf("%lld,\"status\":%lld,\"why\":", ended, sig != 0 ? 128 + sig : code);
					json_text((const uint8_t *)(why != NULL ? why : ""), strlen(why != NULL ? why : ""));
				}
				printf(",\"command\":[");
				if (hull_access_find(&body, &run, "command", &list)) {
					hull_sexpr_child(&body, &list, &item);
					for (first = 1; hull_sexpr_next(&body, &item, &item); first = 0) {
						printf("%s", first ? "" : ",");
						json_text(body.data + item.content, item.content_length);
					}
				}
				printf("],\"labels\":{");
				if (hull_access_find(&body, &run, "labels", &list)) {
					hull_sexpr_child(&body, &list, &item);
					for (first = 1; hull_sexpr_next(&body, &item, &item); first = 0) {
						hull_sexpr_form key;
						hull_sexpr_form value;

						hull_sexpr_child(&body, &item, &key);
						printf("%s", first ? "" : ",");
						json_text(body.data + key.content, key.content_length);
						putchar(':');
						if (hull_sexpr_next(&body, &key, &value))
							json_text(body.data + value.content, value.content_length);
						else
							printf("null");
					}
				}
				printf("}}");
			} else {
				if (pool != NULL)
					snprintf(state, sizeof state, "waiting for %.60s", pool);
				else if (running)
					snprintf(state, sizeof state, "running");
				else if (why != NULL && strcmp(why, "ended") != 0)
					snprintf(state, sizeof state, "%lld %s", sig != 0 ? 128 + sig : code, why);
				else
					snprintf(state, sizeof state, "%lld", sig != 0 ? 128 + sig : code);
				span_text((running ? now : ended) - started, took, sizeof took);
				if (!running)
					span_text(now - ended, ago, sizeof ago);
				if (cpu != 0)
					span_text(cpu / 1000000, spent, sizeof spent);
				if (memory >= 10ll << 30)
					snprintf(used, sizeof used, "%lldG", memory >> 30);
				else if (memory != 0)
					snprintf(used, sizeof used, "%lldM", (memory + (1 << 20) - 1) >> 20);
				{
					long long disk = run_number(&body, &run, "disk");
					long long of = run_number(&body, &run, "disk_of");
					char      at[40] = "";
					int       big = of >= 10ll << 30;

					/* Of its scratch, the most it held and its size. */
					if (of != 0)
						snprintf(at, sizeof at, "%lld/%lld%c", disk >> (big ? 30 : 20), of >> (big ? 30 : 20),
						         big ? 'G' : 'M');
					printf("%-20s %-22s %-7s %-7s %-6s %-6s %-9s", id != NULL ? id : "", state, took, ago,
					       spent, used, at);
				}
				/* Its labels, and without any its command. */
				if (hull_access_find(&body, &run, "labels", &list)) {
					hull_sexpr_child(&body, &list, &item);
					while (hull_sexpr_next(&body, &item, &item)) {
						hull_sexpr_form key;
						hull_sexpr_form value;

						if (!hull_sexpr_child(&body, &item, &key) || !hull_sexpr_next(&body, &key, &value))
							continue;
						putchar(' ');
						print_text(&body, &key, 64u);
						putchar('=');
						print_text(&body, &value, 120u);
					}
				} else if (hull_access_find(&body, &run, "command", &list)) {
					hull_sexpr_child(&body, &list, &item);
					for (int words = 0; words < 8 && hull_sexpr_next(&body, &item, &item); words++) {
						putchar(' ');
						print_text(&body, &item, 60u);
					}
				}
				putchar('\n');
			}
			shown++;
			free(id);
			free(engine);
			free(why);
			free(pool);
		}
	}
	if (summary)
		printf("%u running, %u waiting, %u failed in the last hour\n", counts[0], counts[1], counts[2]);
	if (json)
		printf("]\n");
	hull_wire_close(&wire);
	return 0;
}

/* `hull gc`: what the engines keep that nothing wants, reclaimed by the
 * core, which is started for it, and each engine's report written out. An
 * engine that could not look says so on stderr, and is not a failure of
 * gc's: a host without docker has nothing of docker's to reclaim. */
/* --- the store ---------------------------------------------------------- */

/* Section 3's store, made if `create`: 0, or 2 having said why, or 1 when
 * there is none and none was to be made. */
static int open_store(hull_store *store, int create)
{
	char why[4400] = "";
	int  opened = hull_store_open(store, create, why, sizeof why);

	if (opened < 0)
		fprintf(stderr, "hull: the store: %s\n", why);
	return opened < 0 ? 2 : opened;
}

/* `hull commit`: a directory, or with `tar` a tar of engine/tree.c's shape
 * from the file `dir` names, `-` for stdin, its owners kept. */
static int exec_in(const char *id, char **argv, int argc, int tty, unsigned port);
static int commit_from(const char *dir, const char *ref, const char *arch, int fd, int quiet,
                       int user_root);

/* The running machine `id`'s root as a tar, from an exec of (tree true)
 * in a child whose output is the pipe `*fd` reads: the child's pid, or -1
 * said. */
static pid_t tree_of(const char *id, int *fd)
{
	int   ends[2];
	pid_t child;

	if (pipe2(ends, O_CLOEXEC) != 0 || (child = fork()) < 0) {
		fprintf(stderr, "hull: commit: %s\n", strerror(errno));
		return -1;
	}
	if (child == 0) {
		int none = open("/dev/null", O_RDONLY);

		if (none < 0 || dup2(none, 0) < 0 || dup2(ends[1], 1) < 0)
			_exit(125);
		_exit(exec_in(id, NULL, 0, 0, 0u));
	}
	close(ends[1]);
	*fd = ends[0];
	return child;
}

/* `hull commit DIR REF`, `--tar FILE REF`, or a running machine's root,
 * `hull commit NAME REF` where NAME is no directory: what it is now,
 * written by the machine's engine as (export PATH) writes it at its end,
 * its volumes, /proc, /sys and /dev out. A tar its writer did not finish
 * is refused, so no ref is made of part of one. */
static int commit(const char *dir, const char *ref, const char *arch, int tar)
{
	struct stat is;
	pid_t       child = -1;
	int         ended = 0;

	if (!tar && stat(dir, &is) != 0 && errno == ENOENT && strchr(dir, '/') == NULL) {
		char own[64] = "";
		int  fd;
		int  status;

		int  listed;

		/* Its arch where --arch says none: a machine of a foreign one,
		 * its programs that arch's, is stored as it, as a pull is. And
		 * its engine: a docker machine's workload runs as the user, so
		 * there the user's uid is the machine's root. */
		listed_engine[0] = '\0';
		listed = list_machines(dir, own, sizeof own) == 0;
		if (arch == NULL && listed && own[0] != '\0')
			arch = own;
		if (arch == NULL)
			arch = host_arch();
		/* A machine with no tree of hull's in it -- a PC's or a board's is
		 * its disk or its flash, a phone's its images -- refused for what
		 * it is, not as the exec of nothing its engine would answer. */
		if (listed && (strcmp(listed_engine, "qemu-pc") == 0 || strcmp(listed_engine, "virtualbox-pc") == 0 ||
		               strcmp(listed_engine, "86box") == 0 || strcmp(listed_engine, "board") == 0 ||
		               strcmp(listed_engine, "android-emulator") == 0 ||
		               strcmp(listed_engine, "android-device") == 0 ||
		               strcmp(listed_engine, "cuttlefish") == 0)) {
			fprintf(stderr, "hull: commit: %s is on %s, whose %s is no tree of hull's to commit%s\n", dir,
			        listed_engine,
			        strcmp(listed_engine, "board") == 0 ? "system, its flash," :
			        strncmp(listed_engine, "android", 7) == 0 || strcmp(listed_engine, "cuttlefish") == 0
			            ? "system, its images," : "system, its disk,",
			        strcmp(listed_engine, "board") == 0 ? "" :
			        strncmp(listed_engine, "android", 7) == 0 || strcmp(listed_engine, "cuttlefish") == 0
			            ? ": keep the phone with (mutable direct), and give it an app with pm install"
			            : ": Clone copies the machine, its disk with it, or hull snapshot keeps a state of it");
			return 125;
		}
		if ((child = tree_of(dir, &fd)) < 0)
			return 1;
		status = commit_from(dir, ref, arch, fd, 1, strcmp(listed_engine, "docker") == 0);
		close(fd);
		while (waitpid(child, &ended, 0) < 0 && errno == EINTR)
			;
		/* The exec's own refusal, said by it, is the reason: what the
		 * store then says of an empty or cut tar is only its echo. */
		if (!WIFEXITED(ended) || WEXITSTATUS(ended) != 0) {
			if (status == 0)
				fprintf(stderr, "hull: commit: the machine's tree did not end as a tar "
				        "should\n");
			return 1;
		}
		if (status != 0)
			return commit_from(NULL, NULL, NULL, -1, 2, 0);
		return 0;
	}
	if (arch == NULL)
		arch = host_arch();
	if (tar) {
		int fd = strcmp(dir, "-") == 0 ? 0 : open(dir, O_RDONLY | O_CLOEXEC);

		if (fd < 0) {
			fprintf(stderr, "hull: commit: %s: %s\n", dir, strerror(errno));
			return 1;
		}
		ended = commit_from(NULL, ref, arch, fd, 0, 0);
		if (fd > 0)
			close(fd);
		return ended;
	}
	return commit_from(dir, ref, arch, -1, 0, 0);
}

/* The commit itself: of the directory `dir` where `fd` is -1, else of the
 * tar `fd` reads. `quiet` 1 keeps a failure's reason for a call with
 * `quiet` 2 to say, once its caller knows it is the reason. */
static int commit_from(const char *dir, const char *ref, const char *arch, int fd, int quiet,
                       int user_root)
{
	static char why[4400];
	hull_store  store;
	hull_commit made;
	int         status;

	if (quiet == 2) {
		fprintf(stderr, "hull: commit: %s\n", why);
		return 1;
	}
	why[0] = '\0';
	if ((status = open_store(&store, 1)) != 0)
		return status;
	{
		char              provenance[200];
		hull_commit_extra extra = { 0 };

		/* A.5's builder, alone: a commit has no build and no registry. */
		snprintf(provenance, sizeof provenance, "(10:provenance(7:builder%zu:%s))",
		         strlen(HULL_BUILDER), HULL_BUILDER);
		extra.provenance = (const uint8_t *)provenance;
		extra.provenance_length = strlen(provenance);
		extra.user_root = user_root;
		status = fd >= 0 ? hull_store_commit_tar(&store, fd, arch, ref, NULL, &extra, &made, why,
		                                         sizeof why) :
		                   hull_store_commit(&store, dir, arch, ref, &extra, &made, why, sizeof why);
	}
	hull_store_close(&store);
	if (status != 0) {
		if (!quiet)
			fprintf(stderr, "hull: commit: %s\n", why);
		return 1;
	}
	printf("%s sha256:%s\n", ref, made.manifest);
	fprintf(stderr, "hull: %llu entries, %llu objects, %llu new, %llu bytes%s\n",
	        (unsigned long long)made.entries, (unsigned long long)made.objects,
	        (unsigned long long)made.new_objects, (unsigned long long)made.total_size,
	        made.skipped != 0u ? "; some were left out, as said" : "");
	return 0;
}

/* --- pools and leases (section 4.12) ----------------------------------- */

/* `m` asked of the core on channel 1, and its answer into `body`, what
 * it says on fd 2 meanwhile -- a wait -- written to stderr: 0, 1 having
 * said the core's refusal, with its status in `*status`, or 2. */
#define BROKER_WORD "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.@"

/* Set around an ask whose refusal the caller reads, in `asked_why`. */
static int  ask_quiet;
static char asked_why[512];

/* `m` sent on `wire`, and what comes back: 0, or 1 with `*status`. What
 * waits on the far side says so on stderr as it goes. */
static int ask_on(hull_wire *wire, hull_msg *m, hull_sexpr_doc *body, int *status, const char *who)
{
	hull_wire_send(wire->fd, m);
	hull_msg_free(m);
	for (;;) {
		hull_sexpr_form value;

		if (hull_wire_read(wire, body) != HULL_WIRE_OK) {
			fprintf(stderr, "hull: the %s went away\n", who);
			*status = strcmp(who, "core") == 0 ? 2 : 75;
			return 1;
		}
		if (hull_msg_is(body, "data") && hull_msg_find(body, "buf", &value)) {
			write_all(2, body->data + value.content, value.content_length);
			continue;
		}
		if (hull_msg_is(body, "error")) {
			char reason[512] = "an error";

			if (hull_msg_find(body, "reason", &value))
				hull_msg_string(body, &value, reason, sizeof reason);
			snprintf(asked_why, sizeof asked_why, "%s", reason);
			if (!ask_quiet)
				fprintf(stderr, "hull: %s\n", reason);
			*status = refused_status(reason);
			return 1;
		}
		return 0;
	}
}

static int ask_core(hull_wire *wire, hull_msg *m, hull_sexpr_doc *body, int *status, int start)
{
	int connected = connect_core(wire, start);

	if (connected != 0) {
		hull_msg_free(m);
		if (connected == 1 && !ask_quiet)
			fprintf(stderr, "hull: no core is running, so no lease is held\n");
		*status = connected == 1 ? 1 : 2;
		return 1;
	}
	return ask_on(wire, m, body, status, "core");
}

/* A broker's socket: DIR/core.sock, by a path of any length. -1 and errno. */
static int broker_socket(const char *dir)
{
	struct sockaddr_un address = { .sun_family = AF_UNIX };
	int                at = open(dir, O_PATH | O_DIRECTORY | O_CLOEXEC);
	int                fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	int                fine;

	snprintf(address.sun_path, sizeof address.sun_path, "/proc/self/fd/%d/core.sock", at);
	fine = at >= 0 && fd >= 0 && connect(fd, (struct sockaddr *)&address, sizeof address) == 0;
	if (at >= 0)
		close(at);
	if (!fine && fd >= 0) {
		close(fd);
		fd = -1;
	}
	return fine ? fd : -1;
}

/* `m` asked of the broker at `url`, a directory here or ssh://: as
 * ask_core(). Out of reach is 75, as no slot is: a pipeline may try again. */
static int ask_broker(const char *url, hull_wire *wire, hull_msg *m, hull_sexpr_doc *body,
                      int *status)
{
	hull_msg hello = { 0 };
	int      fd;

	if (url[0] == '/') {
		fd = broker_socket(url);
	} else {
		static hull_dial_target target;
		char                    why[1200];

		if (hull_dial_parse(url, &target, why, sizeof why) != 0) {
			hull_msg_free(m);
			fprintf(stderr, "hull: (broker \"%s\"): %s\n", url, why);
			*status = 125;
			return 1;
		}
		fd = hull_dial_broker(&target);
	}
	if (fd < 0 || hull_wire_open(wire, fd, HULL_WIRE_FROM_CORE) != 0) {
		if (fd >= 0)
			close(fd);
		hull_msg_free(m);
		if (!ask_quiet)
			fprintf(stderr, "hull: no slot of the broker at %s: it cannot be reached\n", url);
		*status = 75;
		return 1;
	}
	hull_msg_raw(&hello, "(5:hello(2:ch1:0)(5:proto1:1))");
	hull_wire_send(wire->fd, &hello);
	hull_msg_free(&hello);
	if (hull_wire_read(wire, body) != HULL_WIRE_OK || !hull_msg_is(body, "hello")) {
		hull_wire_close(wire);
		hull_msg_free(m);
		if (!ask_quiet)
			fprintf(stderr, "hull: no slot of the broker at %s: it cannot be reached\n", url);
		*status = 75;
		return 1;
	}
	return ask_on(wire, m, body, status, "broker");
}

/* A broker's `lease` heard, on the wire it came by: nothing is acted on
 * before this is answered, a grant not held going back (section 4.12). */
static int broker_hold(hull_wire *wire, const char *id, int *status)
{
	hull_sexpr_doc body;
	hull_msg       m = { 0 };

	hull_msg_raw(&m, "(4:hold");
	hull_msg_channel(&m, 1u);
	hull_msg_raw(&m, "(2:id");
	hull_msg_text(&m, id);
	hull_msg_raw(&m, "))");
	return ask_on(wire, &m, &body, status, "broker");
}

/* `hull reserve POOL [--count N] [--member NAME]... [--kind board|slot]
 * [--arch A] [--for D] [--wait D|--no-wait]`: a lease's id, alone on
 * stdout, so that
 * `lease=$(hull reserve ci)` takes it. Its count is what it names, or 1,
 * unless it says; what is not named is what fills first. */
static int reserve(int argc, char **argv)
{
	hull_wire       wire;
	hull_sexpr_doc  body;
	hull_sexpr_form value;
	hull_msg        m = { 0 };
	const char     *pool = NULL;
	long long       count = 0;
	long long       lasts = 0;
	long long       wait = -1;
	int             status = 0;
	char            id[64] = "";
	char            names[4096] = "";
	static hull_pool given;
	size_t          names_at = 0u;
	unsigned        named = 0u;
	const char     *kind = "any";
	const char     *arch = NULL;
	int             bad = 0;

	for (int i = 2; i < argc; i++) {
		if (strcmp(argv[i], "--count") == 0 && i + 1 < argc)
			bad |= (count = strtoll(argv[++i], NULL, 10)) < 1;
		else if (strcmp(argv[i], "--member") == 0 && i + 1 < argc) {
			int n = snprintf(names + names_at, sizeof names - names_at, "%s%s",
			                 named > 0u ? "," : "", argv[++i]);

			/* The list has a comma for a separator, so none in a name. */
			bad |= n < 0 || (size_t)n >= sizeof names - names_at || argv[i][0] == '\0' ||
			       strchr(argv[i], ',') != NULL;
			if (!bad)
				names_at += (size_t)n;
			named++;
		} else if (strcmp(argv[i], "--for") == 0 && i + 1 < argc) {
			bad |= (lasts = seconds_of(argv[++i])) <= 0;
		} else if (strcmp(argv[i], "--kind") == 0 && i + 1 < argc) {
			kind = argv[++i];
			bad |= strcmp(kind, "board") != 0 && strcmp(kind, "slot") != 0;
		} else if (strcmp(argv[i], "--arch") == 0 && i + 1 < argc) {
			/* Boards of that arch, as a hw run of it is given (4.12). */
			arch = argv[++i];
			bad |= arch[0] == '\0' || strpbrk(arch, " \t,") != NULL;
		} else if (strcmp(argv[i], "--wait") == 0 && i + 1 < argc)
			wait = seconds_of(argv[++i]) > 0 ? seconds_of(argv[i]) : -2;
		else if (strcmp(argv[i], "--no-wait") == 0)
			wait = 0;
		else if (argv[i][0] != '-' && pool == NULL)
			pool = argv[i];
		else
			pool = NULL, i = argc;
	}
	if (count == 0)
		count = named > 0u ? named : 1;
	if (pool == NULL || bad || wait == -2) {
		usage(stderr);
		return 2;
	}
	hull_msg_raw(&m, "(5:lease");
	hull_msg_channel(&m, 1u);
	if (arch != NULL) {
		hull_msg_raw(&m, "(4:arch");
		hull_msg_text(&m, arch);
		hull_msg_raw(&m, ")");
	}
	hull_msg_raw(&m, "(5:count");
	hull_msg_number(&m, count);
	hull_msg_raw(&m, ")(4:cpus1:0)(3:for");
	hull_msg_number(&m, lasts);
	hull_msg_raw(&m, ")(4:kind");
	hull_msg_text(&m, kind);
	hull_msg_raw(&m, ")(7:members");
	hull_msg_text(&m, names);
	hull_msg_raw(&m, ")(6:memory1:0)(3:run1:0)(4:pool");
	hull_msg_text(&m, pool);
	hull_msg_raw(&m, ")");
	if (wait >= 0) {
		hull_msg_raw(&m, "(4:wait");
		hull_msg_number(&m, wait);
		hull_msg_raw(&m, ")");
	}
	hull_msg_raw(&m, ")");
	/* The core is started for it, as for a run: a lease is the core's;
	 * or the pool's broker's, which is asked from here. */
	if (hull_pool_read(pool, &given) == 0 && given.broker[0] != '\0' ?
	    ask_broker(given.broker, &wire, &m, &body, &status) != 0 :
	    ask_core(&wire, &m, &body, &status, 1) != 0)
		return status;
	if (!hull_msg_is(&body, "lease") || !hull_msg_find(&body, "id", &value) ||
	    !hull_msg_string(&body, &value, id, sizeof id)) {
		hull_wire_close(&wire);
		fprintf(stderr, "hull: the core's answer to a lease is not one\n");
		return 2;
	}
	if (given.broker[0] != '\0' && broker_hold(&wire, id, &status) != 0) {
		hull_wire_close(&wire);
		return status;
	}
	hull_wire_close(&wire);
	printf("%s\n", id);
	return 0;
}

/* The (pool ...) of the machine `name` of the spec in `file`, or of its one
 * machine where `name` is NULL, or of every machine of its (machines ...):
 * malloc'd, or NULL for none. Where those name more than one, `*mixed`. */
static char *spec_pool(const char *file, const char *name, int *mixed)
{
	size_t          length = 0u;
	uint8_t        *data = spec_text(file, &length);
	hull_spec       spec;
	hull_spec_error error;
	hull_sexpr_form machine;
	char           *pool = NULL;

	*mixed = 0;
	if (data != NULL && hull_spec_open(&spec, data, length, &error) == HULL_SPEC_OK) {
		if (spec.has_machine && name == NULL)
			pool = spec_text_of(&spec, &spec.machine, "pool");
		else if (spec.has_machines && name != NULL &&
		         hull_spec_find(&spec, &spec.machines, name, &machine))
			pool = spec_text_of(&spec, &machine, "pool");
		else if (spec.has_machines && name == NULL) {
			int first = 1;

			hull_sexpr_child(&spec.doc, &spec.machines, &machine);
			while (hull_sexpr_next(&spec.doc, &machine, &machine)) {
				char *its = spec_text_of(&spec, &machine, "pool");

				if (first)
					pool = its, its = NULL;
				else if ((pool == NULL) != (its == NULL) ||
				         (pool != NULL && strcmp(pool, its) != 0))
					*mixed = 1;
				first = 0;
				free(its);
			}
		}
	}
	free(data);
	return pool;
}

/*
 * A run of a pool of hosts (section 4.12), placed before it is planned:
 * this user's core keeps the pool's line, first come first served, and
 * gives a place on one of its hosts, a lease that ends with this
 * connection; the run then goes there as -H sends it, or stays here for a
 * host whose address is "local". The wait is the run's --wait. Asked again
 * after a host could not run it, the places tried are kept, so that the
 * core gives another, and one on a host tried is kept too and the next
 * asked for, until no host is left untried. Nothing for a machine of no
 * such pool. 0, or the run's status.
 */
static int place_run(const options *o, const char *name)
{
	static hull_pool   p;
	int                mixed = 0;
	char              *pool = spec_pool(o->file, name, &mixed);
	const hull_member *host = NULL;
	unsigned           hosts = 0u;
	char               why[300];
	int                status = 0;

	if (pool == NULL || hull_pool_read(pool, &p) != 0 || p.broker[0] != '\0') {
		free(pool);
		return 0;
	}
	for (unsigned i = 0u; i < p.count; i++)
		hosts += p.members[i].kind == HULL_HOST ? 1u : 0u;
	if (hosts == 0u) {
		free(pool);
		return 0;
	}
	/* A file of machines goes to one host whole, its segments being one
	 * host's: so they name the one pool, or the run is refused. */
	if (mixed) {
		fprintf(stderr, "hull: pool %s is of hosts, and a file of machines goes to one of them whole: "
		        "every machine of it names that pool\n", pool);
		free(pool);
		return 125;
	}
	/* The line is this host's core, whichever host the last place was. */
	remote_given = 0;
	unsetenv("HULL_HOST");
	for (;;) {
		hull_msg        m = { 0 };
		hull_sexpr_doc  body;
		hull_sexpr_form value;
		char            member[64] = "";
		unsigned        untried = 0u;
		int             again = 0;

		for (unsigned i = 0u; i < p.count; i++) {
			int seen = 0;

			for (unsigned k = 0u; k < tried_count && !seen; k++)
				seen = strcmp(tried[k], p.members[i].address) == 0;
			untried += p.members[i].kind == HULL_HOST && !seen ? 1u : 0u;
		}
		if (untried == 0u || placed_count == sizeof placed / sizeof placed[0]) {
			fprintf(stderr, "hull: no host of pool %s could run it: each lacked what it needs, "
			        "or did not answer\n", pool);
			free(pool);
			return 69;
		}
		hull_msg_raw(&m, "(5:lease");
		hull_msg_channel(&m, 1u);
		hull_msg_raw(&m, "(5:count1:1)(4:cpus1:0)(3:for1:0)(4:kind4:host)(7:members0:)"
		             "(6:memory1:0)(3:run1:1)(4:pool");
		hull_msg_text(&m, pool);
		hull_msg_raw(&m, ")");
		if (o->wait >= 0) {
			hull_msg_raw(&m, "(4:wait");
			hull_msg_number(&m, o->wait);
			hull_msg_raw(&m, ")");
		}
		hull_msg_raw(&m, ")");
		if (ask_core(&placed[placed_count], &m, &body, &status, 1) != 0) {
			free(pool);
			return status;
		}
		host = NULL;
		if (hull_msg_is(&body, "lease") && hull_msg_find(&body, "member", &value))
			hull_msg_string(&body, &value, member, sizeof member);
		for (unsigned i = 0u; i < p.count && host == NULL; i++)
			if (p.members[i].kind == HULL_HOST && strcmp(p.members[i].name, member) == 0)
				host = &p.members[i];
		if (host == NULL) {
			fprintf(stderr, "hull: pool %s gave the run no host of its own: \"%s\"\n", pool,
			        member);
			hull_wire_close(&placed[placed_count]);
			free(pool);
			return 125;
		}
		placed_count++;
		for (unsigned k = 0u; k < tried_count && !again; k++)
			again = strcmp(tried[k], host->address) == 0;
		if (!again)
			break;
	}
	is_placed = 1;
	snprintf(placing, sizeof placing, "%s", host->address);
	if (strcmp(host->address, "local") == 0) {
		fprintf(stderr, "hull: pool %s placed the run on %s, this host\n", pool, host->name);
	} else {
		fprintf(stderr, "hull: pool %s placed the run on %s, %s\n", pool, host->name,
		        host->address);
		if (hull_dial_parse(host->address, &remote, why, sizeof why) != 0) {
			fprintf(stderr, "hull: pool %s, host %s: %s\n", pool, host->name, why);
			free(pool);
			return 125;
		}
		remote_given = 1;
		setenv("HULL_HOST", host->address, 1);
	}
	free(pool);
	return 0;
}

/* `hull release ID`: the lease ended, its machines stopped first. */
static int release(const char *id)
{
	hull_wire      wire;
	hull_sexpr_doc body;
	hull_msg       m = { 0 };
	int            status = 0;

	static char urls[8][1100];
	unsigned    broker_count = hull_pool_brokers(urls, 8u);

	hull_msg_raw(&m, "(4:free");
	hull_msg_channel(&m, 1u);
	hull_msg_raw(&m, "(2:id");
	hull_msg_text(&m, id);
	hull_msg_raw(&m, "))");
	/* An id says nothing of whose it is: this core's, or a broker's. */
	ask_quiet = broker_count > 0u;
	if (ask_core(&wire, &m, &body, &status, 1) != 0) {
		ask_quiet = 0;
		for (unsigned i = 0u; i < broker_count; i++) {
			hull_msg far = { 0 };

			ask_quiet = i + 1u < broker_count;
			hull_msg_raw(&far, "(4:free");
			hull_msg_channel(&far, 1u);
			hull_msg_raw(&far, "(2:id");
			hull_msg_text(&far, id);
			hull_msg_raw(&far, "))");
			if (ask_broker(urls[i], &wire, &far, &body, &status) == 0) {
				ask_quiet = 0;
				status = hull_msg_is(&body, "done") ? 0 : 2;
				hull_wire_close(&wire);
				return status;
			}
		}
		ask_quiet = 0;
		return status;
	}
	ask_quiet = 0;
	/* The answer is read before the wire it lies in is let go of. */
	status = hull_msg_is(&body, "done") ? 0 : 2;
	hull_wire_close(&wire);
	return status;
}

/* `hull broker-settle FILE`: what the core wrote of a broker's lease, the
 * machine over. Removed once the broker has it, a lease it no longer
 * holds being settled already, and left for the core's next try if the
 * broker cannot be reached. */
static int broker_settle(const char *path)
{
	char           url[1100] = "";
	char           id[64] = "";
	char           member[80] = "";
	char           own[8] = "";
	FILE          *file = fopen(path, "re");
	hull_wire      wire;
	hull_sexpr_doc body;
	hull_msg       m = { 0 };
	int            status = 0;

	if (file == NULL)
		return 0;
	if (fgets(url, sizeof url, file) == NULL || fgets(id, sizeof id, file) == NULL ||
	    fgets(member, sizeof member, file) == NULL || fgets(own, sizeof own, file) == NULL) {
		fclose(file);
		return 2;
	}
	fclose(file);
	url[strcspn(url, "\n")] = id[strcspn(id, "\n")] = member[strcspn(member, "\n")] = '\0';
	/* What this run found of the board, while the lease still holds it. */
	if (member[0] != '\0' && hull_hw_broken(member)) {
		hull_msg_raw(&m, "(6:broken");
		hull_msg_channel(&m, 1u);
		hull_msg_raw(&m, "(2:id");
		hull_msg_text(&m, id);
		hull_msg_raw(&m, ")(6:member");
		hull_msg_text(&m, member);
		hull_msg_raw(&m, "))");
		ask_quiet = 1;
		if (ask_broker(url, &wire, &m, &body, &status) != 0 &&
		    strcmp(asked_why, "no such lease is held") != 0)
			return 1;
		if (status == 0)
			hull_wire_close(&wire);
		memset(&m, 0, sizeof m);
		status = 0;
	}
	if (own[0] == '1') {
		hull_msg_raw(&m, "(4:free");
		hull_msg_channel(&m, 1u);
		hull_msg_raw(&m, "(2:id");
		hull_msg_text(&m, id);
		hull_msg_raw(&m, "))");
	} else {
		hull_msg_raw(&m, "(6:settle");
		hull_msg_channel(&m, 1u);
		hull_msg_raw(&m, "(2:id");
		hull_msg_text(&m, id);
		hull_msg_raw(&m, ")(6:member");
		hull_msg_text(&m, member);
		hull_msg_raw(&m, "))");
	}
	ask_quiet = 1;
	if (ask_broker(url, &wire, &m, &body, &status) == 0) {
		hull_wire_close(&wire);
		unlink(path);
		return 0;
	}
	if (strcmp(asked_why, "no such lease is held") == 0) {
		unlink(path);
		return 0;
	}
	return 1;
}

/* `hull broker-dial --dir DIR [--as NAME]`: stdin and stdout joined to the
 * broker there, the far end of ssh, as `hull dial` is to a core. `--as`
 * is for the forced command of a key in the broker account's
 * authorized_keys: that key is that holder, ssh having checked it, with
 * no account of its own on the broker's host. */
static int broker_dial(int argc, char **argv)
{
	const char *dir = NULL;
	const char *as = NULL;
	int         fd;

	for (int i = 2; i < argc; i++) {
		if (strcmp(argv[i], "--dir") == 0 && i + 1 < argc)
			dir = argv[++i];
		else if (strcmp(argv[i], "--as") == 0 && i + 1 < argc)
			as = argv[++i];
		else
			dir = NULL, i = argc;
	}
	if (dir == NULL || dir[0] != '/') {
		fprintf(stderr, "hull: broker-dial takes --dir DIR, an absolute path, [--as NAME]\n");
		return 2;
	}
	if ((fd = broker_socket(dir)) < 0) {
		fprintf(stderr, "hull: no broker at %s: %s\n", dir, strerror(errno));
		return 1;
	}
	if (as != NULL) {
		hull_msg m = { 0 };

		hull_msg_raw(&m, "(8:identify(2:ch1:1)(2:as");
		hull_msg_text(&m, as);
		hull_msg_raw(&m, "))");
		if (hull_wire_send(fd, &m) != 0) {
			hull_msg_free(&m);
			return 1;
		}
		hull_msg_free(&m);
	}
	return hull_dial_pump(fd);
}

/* The machine's pool asked of its broker: a lease of its own, or an entry
 * of `--lease`, added to the plan as `(under_broker ...)`, after under and
 * before wait, for the core to run under. Here and not in the core since
 * the far end is a network away and a wait there is this run's, said on
 * its stderr and bounded by its --wait. 0, or the run's status. */
static int add_broker(hull_plan *plan, const char *pool, const hull_pool *given, int board,
                      const options *o)
{
	hull_sexpr_doc  doc;
	hull_sexpr_form machine;
	hull_sexpr_form value;
	hull_sexpr_doc  body;
	hull_wire       wire;
	hull_msg        m = { 0 };
	hull_msg        entry = { 0 };
	char            id[64] = "";
	char            member[64] = "";
	char            arch[72] = "";
	long long       left = 0;
	long long       memory = 0;
	long long       cpus = 0;
	int             status = 0;

	if (hull_access_machine(&doc, plan->canonical, plan->canonical_length, &machine)) {
		char *text = hull_access_value(&doc, &machine, "memory");

		if (text != NULL)
			memory = hull_size_mib(text);
		free(text);
		if ((text = hull_access_value(&doc, &machine, "cpus")) != NULL)
			cpus = strtoll(text, NULL, 10);
		free(text);
	}
	/* A board's run says its machine's arch, its (arch ...) or the host's,
	 * which a board saying one must be (section 4.12). */
	if (board) {
		char          *given = NULL;
		struct utsname host;

		if (hull_access_machine(&doc, plan->canonical, plan->canonical_length, &machine))
			given = hull_access_value(&doc, &machine, "arch");
		snprintf(arch, sizeof arch, "%s",
		         given != NULL && strcmp(given, "host") != 0 ? given :
		         uname(&host) != 0 ? "" :
		         strcmp(host.machine, "x86_64") == 0 ? "amd64" :
		         strcmp(host.machine, "aarch64") == 0 ? "arm64" : host.machine);
		free(given);
	}
	if (o->lease != NULL) {
		hull_msg_raw(&m, "(5:claim");
		hull_msg_channel(&m, 1u);
		if (arch[0] != '\0') {
			hull_msg_raw(&m, "(4:arch");
			hull_msg_text(&m, arch);
			hull_msg_raw(&m, ")");
		}
		hull_msg_raw(&m, "(2:id");
		hull_msg_text(&m, o->lease);
		hull_msg_raw(&m, ")(4:kind");
		hull_msg_text(&m, board ? "board" : "slot");
		hull_msg_raw(&m, "))");
	} else {
		hull_msg_raw(&m, "(5:lease");
		hull_msg_channel(&m, 1u);
		if (arch[0] != '\0') {
			hull_msg_raw(&m, "(4:arch");
			hull_msg_text(&m, arch);
			hull_msg_raw(&m, ")");
		}
		hull_msg_raw(&m, "(5:count1:1)(4:cpus");
		hull_msg_number(&m, cpus);
		hull_msg_raw(&m, ")(3:for1:0)(4:kind");
		hull_msg_text(&m, board ? "board" : "slot");
		hull_msg_raw(&m, ")(7:members0:)(6:memory");
		hull_msg_number(&m, memory);
		hull_msg_raw(&m, ")(3:run1:1)(4:pool");
		hull_msg_text(&m, pool);
		hull_msg_raw(&m, ")");
		if (o->wait >= 0) {
			hull_msg_raw(&m, "(4:wait");
			hull_msg_number(&m, o->wait);
			hull_msg_raw(&m, ")");
		}
		hull_msg_raw(&m, ")");
	}
	if (ask_broker(given->broker, &wire, &m, &body, &status) != 0)
		return status;
	if (hull_msg_find(&body, "left", &value))
		hull_msg_long(&body, &value, &left);
	if (hull_msg_find(&body, "member", &value))
		hull_msg_string(&body, &value, member, sizeof member);
	if (hull_msg_find(&body, "id", &value))
		hull_msg_string(&body, &value, id, sizeof id);
	if (o->lease != NULL)
		snprintf(id, sizeof id, "%s", o->lease);
	/* A network's answer is held to what a name can be: these go into a
	 * file here and a plan. */
	if (strspn(id, BROKER_WORD) != strlen(id) || strspn(member, BROKER_WORD) != strlen(member) ||
	    strncmp(id, "lease-", 6u) != 0) {
		hull_wire_close(&wire);
		fprintf(stderr, "hull: the broker at %s answered what no lease is\n", given->broker);
		return 125;
	}
	if (o->lease == NULL && broker_hold(&wire, id, &status) != 0) {
		hull_wire_close(&wire);
		return status;
	}
	hull_wire_close(&wire);
	/* What a board is, is this file's: nothing a broker says is run. */
	if (board) {
		static hull_board boards[64];
		int               count = hull_hw_boards(pool, boards, 64u);
		int               found = 0;

		for (int i = 0; i < count; i++)
			found |= strcmp(boards[i].name, member) == 0;
		if (!found)
			fprintf(stderr, "hull: pool %s's broker gave board %s, which pools.conf here does "
			        "not describe\n", pool, member);
		/* The run goes on to be refused by the engine, which settles it. */
	}
	hull_msg_raw(&entry, "(12:under_broker(6:broker");
	hull_msg_text(&entry, given->broker);
	hull_msg_raw(&entry, ")(2:id");
	hull_msg_text(&entry, id);
	hull_msg_raw(&entry, ")(4:left");
	hull_msg_number(&entry, left);
	hull_msg_raw(&entry, ")(6:member");
	hull_msg_text(&entry, member);
	hull_msg_raw(&entry, ")(3:own");
	hull_msg_number(&entry, o->lease == NULL);
	hull_msg_raw(&entry, "))");
	if (entry.failed || plan->canonical_length == 0u ||
	    plan->canonical_length + entry.length > sizeof plan->canonical) {
		hull_msg_free(&entry);
		fprintf(stderr, "hull: its broker's lease does not fit in the plan\n");
		return 125;
	}
	memcpy(plan->canonical + plan->canonical_length - 1u, entry.data, entry.length);
	plan->canonical_length += (uint32_t)entry.length;
	plan->canonical[plan->canonical_length - 1u] = ')';
	hull_msg_free(&entry);
	return 0;
}

/* One record of `--json`, the columns' own names as its keys: "-" or
 * nothing as null, and a number as a number in the columns `numeric` has a
 * bit for, a board called 7 staying a name. Names are the file's, so they
 * are escaped. `*count` says whether a comma comes first. */
static void json_record(const char *const *keys, const char *const *values, unsigned n,
                        unsigned numeric, unsigned *count)
{
	printf("%s{", (*count)++ > 0u ? "," : "");
	for (unsigned k = 0u; k < n; k++) {
		const char *v = values[k];
		char       *end = NULL;

		printf("%s\"%s\":", k > 0u ? "," : "", keys[k]);
		if (v[0] == '\0' || strcmp(v, "-") == 0) {
			printf("null");
			continue;
		}
		(void)strtoll(v, &end, 10);
		if (*end == '\0' && (numeric >> k & 1u) != 0u) {
			printf("%s", v);
			continue;
		}
		putchar('"');
		for (; *v != '\0'; v++) {
			if (*v == '"' || *v == '\\')
				printf("\\%c", *v);
			else if ((unsigned char)*v < 0x20u)
				printf("\\u%04x", (unsigned)(unsigned char)*v);
			else
				putchar(*v);
		}
		putchar('"');
	}
	putchar('}');
}

/* `hull lease ls` and `hull pool ls`: one line a record, its columns
 * fixed, a header first, as `hull ps` prints; or with `json` the same
 * records as one array, for a script (section 4.12). */
static int list_of(int pools, int json)
{
	static const char *const lease_keys[] = { "id", "pool", "count", "machines", "ends", "holder" };
	static const char *const pool_keys[]  = { "name", "capacity", "held", "waiting", "", "" };
	static const char *const lease_names[] = { "id", "pool", "count", "machines", "ends", "holder" };
	static char              urls[8][1100];
	unsigned                 broker_count = hull_pool_brokers(urls, 8u);
	int                      wire_open = 1;
	int                      short_by = 0;
	static const char *const pool_names[]  = { "pool", "capacity", "held", "waiting" };
	unsigned                 records = 0u;
	const char *const       *keys = pools ? pool_keys : lease_keys;
	hull_wire                wire;
	hull_sexpr_doc           body;
	hull_sexpr_form          message;
	hull_sexpr_form          item;
	hull_msg                 m = { 0 };
	int                      status = 0;

	hull_msg_raw(&m, pools ? "(5:pools" : "(6:leases");
	hull_msg_channel(&m, 1u);
	hull_msg_raw(&m, ")");
	if (json)
		printf("[");
	else if (pools)
		printf("%-24s %-9s %-6s %s\n", "POOL", "CAPACITY", "HELD", "WAITING");
	else
		printf("%-24s %-24s %-6s %-9s %-20s %s\n", "ID", "POOL", "COUNT", "MACHINES", "ENDS",
		       "HOLDER");
	/* The core is started to say: a lease outlives the core that made
	 * it, kept in hull/leases/, and the next one reads it back. */
	if (ask_core(&wire, &m, &body, &status, 1) != 0)
		return status;
	/* This core's, then each broker's, as one list. */
	for (unsigned at = 0u; at <= broker_count; at++) {
		if (at > 0u) {
			hull_msg far = { 0 };

			if (wire_open)
				hull_wire_close(&wire);
			wire_open = 0;
			hull_msg_raw(&far, pools ? "(5:pools" : "(6:leases");
			hull_msg_channel(&far, 1u);
			hull_msg_raw(&far, ")");
			/* What can be reached is listed: one broker gone hides no other,
			 * and the status says the list is short. */
			if (ask_broker(urls[at - 1u], &wire, &far, &body, &status) != 0) {
				short_by = status;
				continue;
			}
			wire_open = 1;
		}
		hull_sexpr_first(&body, &message);
		hull_sexpr_child(&body, &message, &item);
		while (hull_sexpr_next(&body, &item, &item)) {
			char            values[6][64] = { "", "", "", "", "", "" };
			char            ends[32] = "-";
			time_t          at;
			struct tm       utc;
			hull_sexpr_form head;

			if (item.kind != HULL_SEXPR_LIST || !hull_sexpr_child(&body, &item, &head) ||
			    !hull_sexpr_is(&body, &head, pools ? "pool" : "lease"))
				continue;
			for (unsigned k = 0u; k < 6u; k++) {
				hull_sexpr_form value;

				if (hull_access_find(&body, &item, keys[k], &value)) {
					hull_sexpr_form name;
					hull_sexpr_form v;

					if (hull_sexpr_child(&body, &value, &name) && hull_sexpr_next(&body, &name, &v))
						hull_msg_string(&body, &v, values[k], sizeof values[k]);
				}
			}
			at = (time_t)strtoll(values[4], NULL, 10);
			if (!pools && at != 0 && gmtime_r(&at, &utc) != NULL)
				strftime(ends, sizeof ends, "%Y-%m-%dT%H:%M:%SZ", &utc);
			/* Of a broker's pools, those this file gives to it. */
			if (pools && at > 0u) {
				static hull_pool given;

				if (hull_pool_read(values[0], &given) != 0 || strcmp(given.broker, urls[at - 1u]) != 0)
					continue;
			}
			if (json) {
				const char *const row[] = { values[0], values[1], values[2], values[3], ends,
				                            values[5] };

				json_record(pools ? pool_names : lease_names, row, pools ? 4u : 6u,
				            pools ? 0xeu : 0xcu, &records);
			} else if (pools) {
				printf("%-24s %-9s %-6s %s\n", values[0], values[1], values[2], values[3]);
			} else {
				printf("%-24s %-24s %-6s %-9s %-20s %s\n", values[0], values[1], values[2], values[3],
				       ends, values[5][0] != '\0' ? values[5] : "-");
			}
		}
	}
	if (json)
		printf("]\n");
	if (wire_open)
		hull_wire_close(&wire);
	return short_by;
}

/* ~/.config/hull/policy.conf (section 4.5), `(policy (default (CLASS
 * ENGINE) ...))`: the engine a class means on this host, so that a host
 * with no KVM can have (backend vm) be VirtualBox. The class stays the
 * spec's; which engine serves it is the host's. No file is no policy. A
 * file that cannot be meant stops the command, as a machine run on the
 * wrong engine is worse than one not run. 0, or -1 said on stderr. */
static int apply_policy(hull_registry *registry)
{
	const char     *config = getenv("XDG_CONFIG_HOME");
	const char     *home   = getenv("HOME");
	char            path[4200];
	uint8_t         text[16384];
	size_t          length;
	hull_sexpr_doc  doc;
	hull_sexpr_form top;
	hull_sexpr_form head;
	hull_sexpr_form item;
	FILE           *file;

	if (config != NULL && config[0] == '/')
		snprintf(path, sizeof path, "%s/hull/policy.conf", config);
	else if (home != NULL)
		snprintf(path, sizeof path, "%s/.config/hull/policy.conf", home);
	else
		return 0;
	if ((file = fopen(path, "re")) == NULL)
		return 0;
	length = fread(text, 1u, sizeof text, file);
	fclose(file);
	if (hull_sexpr_open(&doc, text, length, HULL_SEXPR_READABLE, NULL) != HULL_SEXPR_OK ||
	    !hull_sexpr_first(&doc, &top) || top.kind != HULL_SEXPR_LIST ||
	    !hull_sexpr_child(&doc, &top, &head) || !hull_sexpr_is(&doc, &head, "policy")) {
		fprintf(stderr, "hull: %s: not a (policy ...)\n", path);
		return -1;
	}
	item = head;
	while (hull_sexpr_next(&doc, &item, &item)) {
		hull_sexpr_form key;
		hull_sexpr_form entry;

		if (item.kind != HULL_SEXPR_LIST || !hull_sexpr_child(&doc, &item, &key) ||
		    !hull_sexpr_is(&doc, &key, "default")) {
			fprintf(stderr, "hull: %s: a policy holds (default (CLASS ENGINE) ...)\n", path);
			return -1;
		}
		entry = key;
		while (hull_sexpr_next(&doc, &entry, &entry)) {
			hull_sexpr_form class_form;
			hull_sexpr_form engine_form;
			char            class_name[32] = "";
			char            engine_name[32] = "";
			size_t          n = 0u;

			if (entry.kind != HULL_SEXPR_LIST || !hull_sexpr_child(&doc, &entry, &class_form) ||
			    !hull_sexpr_next(&doc, &class_form, &engine_form) ||
			    hull_sexpr_value(&doc, &class_form, (uint8_t *)class_name,
			                     sizeof class_name - 1u, &n) != HULL_SEXPR_OK) {
				fprintf(stderr, "hull: %s: a default is (CLASS ENGINE)\n", path);
				return -1;
			}
			class_name[n] = '\0';
			n = 0u;
			if (hull_sexpr_value(&doc, &engine_form, (uint8_t *)engine_name,
			                     sizeof engine_name - 1u, &n) != HULL_SEXPR_OK) {
				fprintf(stderr, "hull: %s: a default is (CLASS ENGINE)\n", path);
				return -1;
			}
			engine_name[n] = '\0';
			if (hull_registry_set_default(registry, class_name, engine_name) != HULL_REGISTRY_OK) {
				fprintf(stderr, "hull: %s: %s is no engine of class %s\n", path, engine_name,
				        class_name);
				return -1;
			}
		}
	}
	return 0;
}

/* `hull pool ls POOL`: each entry in the order it fills, one line a
 * record, its columns fixed, a header first; "-" for no holder. */
static int pool_members(const char *pool, int json)
{
	static const char *const keys[] = { "name", "kind", "priority", "state", "holder", "arch" };
	static const char *const names[] = { "member", "kind", "priority", "state", "holder",
	                                     "arch" };
	static hull_pool         given;
	unsigned                 records = 0u;
	hull_wire                wire;
	hull_sexpr_doc           body;
	hull_sexpr_form          message;
	hull_sexpr_form          item;
	hull_msg                 m = { 0 };
	int                      status = 0;

	hull_msg_raw(&m, "(7:members");
	hull_msg_channel(&m, 1u);
	hull_msg_raw(&m, "(4:pool");
	hull_msg_text(&m, pool);
	hull_msg_raw(&m, "))");
	if (hull_pool_read(pool, &given) == 0 && given.broker[0] != '\0' ?
	    ask_broker(given.broker, &wire, &m, &body, &status) != 0 :
	    ask_core(&wire, &m, &body, &status, 1) != 0)
		return status;
	if (json)
		printf("[");
	else
		printf("%-24s %-6s %-8s %-9s %-8s %s\n", "MEMBER", "KIND", "ARCH", "PRIORITY", "STATE",
		       "HOLDER");
	hull_sexpr_first(&body, &message);
	hull_sexpr_child(&body, &message, &item);
	while (hull_sexpr_next(&body, &item, &item)) {
		char            values[6][64] = { "", "", "", "", "", "" };
		hull_sexpr_form head;

		if (item.kind != HULL_SEXPR_LIST || !hull_sexpr_child(&body, &item, &head) ||
		    !hull_sexpr_is(&body, &head, "member"))
			continue;
		for (unsigned k = 0u; k < 6u; k++) {
			hull_sexpr_form value;
			hull_sexpr_form name;
			hull_sexpr_form v;

			if (hull_access_find(&body, &item, keys[k], &value) &&
			    hull_sexpr_child(&body, &value, &name) && hull_sexpr_next(&body, &name, &v))
				hull_msg_string(&body, &v, values[k], sizeof values[k]);
		}
		if (json) {
			const char *const row[] = { values[0], values[1], values[2], values[3], values[4],
			                            values[5] };

			json_record(names, row, 6u, 0x4u, &records);
		} else {
			printf("%-24s %-6s %-8s %-9s %-8s %s\n", values[0], values[1],
			       values[5][0] != '\0' ? values[5] : "-", values[2], values[3],
			       values[4][0] != '\0' ? values[4] : "-");
		}
	}
	if (json)
		printf("]\n");
	hull_wire_close(&wire);
	return 0;
}

/* The stored tree SRC names: a directory committed first, its owners as a
 * commit takes them, or a stored ref as it is. 0, or -1 with `why`. */
static int tree_name(hull_store *store, const char *source, char *name, size_t cap, char *why,
                     size_t why_cap)
{
	struct stat is;

	if (stat(source, &is) == 0 && S_ISDIR(is.st_mode)) {
		hull_commit       made;
		hull_commit_extra extra = { 0 };
		char              provenance[200];

		snprintf(provenance, sizeof provenance, "(10:provenance(7:builder%zu:%s))",
		         strlen(HULL_BUILDER), HULL_BUILDER);
		extra.provenance = (const uint8_t *)provenance;
		extra.provenance_length = strlen(provenance);
		if (hull_store_commit(store, source, host_arch(), NULL, &extra, &made, why,
		                      why_cap) != 0)
			return -1;
		snprintf(name, cap, "sha256:%s", made.manifest);
	} else {
		snprintf(name, cap, "%s", source);
	}
	return 0;
}

/* The container format of a virtual machine's disk, by its magic, as
 * qemu-img names it; NULL for anything else. */
static const char *container_format(const char *image)
{
	unsigned char head[80] = { 0 };
	int           fd = open(image, O_RDONLY | O_CLOEXEC);
	ssize_t       got = fd >= 0 ? read(fd, head, sizeof head) : -1;

	if (fd >= 0)
		close(fd);
	if (got < 8)
		return NULL;
	if (memcmp(head, "QFI\xfb", 4u) == 0)
		return "qcow2";
	if (memcmp(head, "KDMV", 4u) == 0 || memcmp(head, "# Disk DescriptorFile", 21u) == 0)
		return "vmdk";
	if (memcmp(head, "vhdxfile", 8u) == 0)
		return "vhdx";
	if (memcmp(head, "conectix", 8u) == 0)
		return "vpc";
	if (got >= 68 && memcmp(head + 64, "\x7f\x10\xda\xbe", 4u) == 0)
		return "vdi";
	return NULL;
}

/* `hull media import IMAGE DIR` (section 3.10), and `hull import IMAGE
 * DIR`, section 3.11's one algorithm: what it understood and what it did
 * not, the patch being the measure of that. */
/* An appliance, `.ova`: a tar of an .ovf and its disks. The disk taken
 * apart, the first where there are several, which is said. */
static int media_import(const char *image, const char *dir);
static int run_child(const char *const *argv);

/* Whether `path`, a disk found in an archive just unpacked, is a file of
 * the archive's own: tar makes a symbolic link wherever the archive says,
 * and one taken as the disk would import a file of the user's. */
static int archive_file(const char *path, const char *archive)
{
	struct stat st;

	if (lstat(path, &st) == 0 && S_ISREG(st.st_mode))
		return 1;
	fprintf(stderr, "hull: %s: its disk, %s, is a link or a device, which an archive's is not\n",
	        archive, strrchr(path, '/') + 1);
	return 0;
}

static int ova_import(const char *image, const char *dir)
{
	char           work[4300];
	char           disk[4600] = "";
	DIR           *list;
	struct dirent *entry;
	unsigned       disks = 0u;
	int            status = 1;

	snprintf(work, sizeof work, "%s.ova-XXXXXX", dir);
	if (mkdtemp(work) == NULL) {
		perror(work);
		return 1;
	}
	{
		const char *const argv[] = { "tar", "--force-local", "-xf", image, "-C", work, "--no-same-owner", NULL };

		if (run_child(argv) != 0) {
			fprintf(stderr, "hull: media import: %s is not an appliance's tar\n", image);
			goto done;
		}
	}
	if ((list = opendir(work)) == NULL)
		goto done;
	while ((entry = readdir(list)) != NULL) {
		const char *dot = strrchr(entry->d_name, '.');

		if (dot == NULL || strcmp(dot, ".vmdk") != 0)
			continue;
		disks++;
		/* The disks of one appliance are numbered, so the least name. */
		if (disk[0] == '\0' || strcmp(strrchr(disk, '/') + 1, entry->d_name) > 0)
			snprintf(disk, sizeof disk, "%s/%s", work, entry->d_name);
	}
	closedir(list);
	if (disk[0] == '\0') {
		fprintf(stderr, "hull: media import: %s holds no disk\n", image);
		goto done;
	}
	if (disks > 1u)
		fprintf(stderr, "hull: media import: %s holds %u disks, and only %s is taken\n", image,
		        disks, strrchr(disk, '/') + 1);
	if (archive_file(disk, image))
		status = media_import(disk, dir);
done:
	hull_store_remove_tree(AT_FDCWD, work);
	return status;
}

static int media_import(const char *image, const char *dir)
{
	hull_media_report report;
	char              why[4400] = "";
	char              raw[4400] = "";
	const char       *format = container_format(image);
	size_t            length = strlen(image);
	int               status;

	if (length > 4u && strcmp(image + length - 4u, ".ova") == 0)
		return ova_import(image, dir);
	/* A virtual machine's disk is its raw disk in a container qemu-img
	 * reads: that is what is taken apart, and what export gives back, the
	 * container's own bytes being no part of the disk (section 3.13). */
	if (format != NULL) {
		pid_t pid;
		int   child = 1;

		/* A name of its own: DIR.raw may well be a disk of the user's. */
		snprintf(raw, sizeof raw, "%s.raw-XXXXXX", dir);
		if ((child = mkostemp(raw, O_CLOEXEC)) < 0) {
			fprintf(stderr, "hull: media import: %s: %s\n", raw, strerror(errno));
			return 1;
		}
		close(child);
		child = 1;
		if ((pid = fork()) == 0) {
			execlp("qemu-img", "qemu-img", "convert", "-f", format, "-O", "raw", image, raw,
			       (char *)NULL);
			_exit(127);
		}
		if (pid < 0 || waitpid(pid, &child, 0) < 0 || !WIFEXITED(child) ||
		    WEXITSTATUS(child) != 0) {
			unlink(raw);
			fprintf(stderr, "hull: media import: qemu-img could not read %s as %s\n", image, format);
			return 1;
		}
		image = raw;
	}
	status = hull_media_import(image, dir, &report, why, sizeof why);
	if (raw[0] != '\0')
		unlink(raw);
	if (status != 0) {
		fprintf(stderr, "hull: media import: %s\n", why);
		return 1;
	}
	if (format != NULL)
		printf("%s: a %s disk, taken as its raw disk\n", dir, format);
	printf("%s: %llu file%s, %llu bytes, %llu of them patch\n", dir, report.files,
	       report.files == 1u ? "" : "s", report.bytes, report.patch_bytes);
	return 0;
}

/* A child's status, stdout on stderr: this process's own is the caller's. */
static int run_child(const char *const *argv)
{
	int   status = 1;
	pid_t pid = fork();

	if (pid == 0) {
		dup2(2, 1);
		execvp(argv[0], (char *const *)argv);
		_exit(127);
	}
	if (pid < 0 || waitpid(pid, &status, 0) < 0)
		return 1;
	return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

/* `hull vagrant box add NAME FILE`: a box is a tar around a virtual disk.
 * The disk taken apart, the partition with a /sbin/init is the machine's
 * root, committed as vagrant/NAME, which a Vagrantfile's box names. Its
 * files are the user's, and its owners and devices stay in the patch that
 * is dropped here, so what the image's own users own is root's. */
static int vagrant_box_add(const char *name, const char *file)
{
	char           self[4096];
	char           work[4200];
	char           disk[4500] = "";
	char           collection[4300];
	char           root[4500] = "";
	char           ref[300];
	hull_store     store;
	DIR           *dir;
	struct dirent *entry;
	ssize_t        n = readlink("/proc/self/exe", self, sizeof self - 1u);
	int            status = 1;

	if (n <= 0 || strpbrk(name, " \t\"") != NULL || open_store(&store, 1) != 0) {
		fprintf(stderr, "hull: vagrant: a box's name is one word\n");
		return 1;
	}
	self[n] = '\0';
	snprintf(work, sizeof work, "%s/tmp/box-XXXXXX", store.root);
	hull_store_close(&store);
	if (mkdtemp(work) == NULL) {
		perror(work);
		return 1;
	}
	{
		const char *const argv[] = { "tar", "--force-local", "-xf", file, "-C", work, "--no-same-owner", NULL };

		if (run_child(argv) != 0) {
			fprintf(stderr, "hull: vagrant: %s is not a box's tar\n", file);
			goto done;
		}
	}
	if ((dir = opendir(work)) == NULL)
		goto done;
	while ((entry = readdir(dir)) != NULL) {
		const char *dot = strrchr(entry->d_name, '.');

		if (dot != NULL && (strcmp(dot, ".vmdk") == 0 || strcmp(dot, ".img") == 0 ||
		                    strcmp(dot, ".qcow2") == 0 || strcmp(dot, ".vdi") == 0 ||
		                    strcmp(dot, ".vhd") == 0 || strcmp(dot, ".vhdx") == 0)) {
			snprintf(disk, sizeof disk, "%s/%s", work, entry->d_name);
			break;
		}
	}
	closedir(dir);
	if (disk[0] == '\0') {
		fprintf(stderr, "hull: vagrant: %s holds no disk\n", file);
		goto done;
	}
	if (!archive_file(disk, file))
		goto done;
	snprintf(collection, sizeof collection, "%s/collection", work);
	{
		const char *const argv[] = { self, "media", "import", disk, collection, NULL };

		if (run_child(argv) != 0)
			goto done;
	}
	/* The disk's own tree, or the partition that is an operating system. */
	snprintf(root, sizeof root, "%s/files", collection);
	{
		char probe[4600];

		snprintf(probe, sizeof probe, "%s/sbin/init", root);
		if (access(probe, F_OK) != 0 && faccessat(AT_FDCWD, probe, F_OK, AT_SYMLINK_NOFOLLOW) != 0) {
			char found[4500] = "";

			for (unsigned i = 1u; i <= 16u && found[0] == '\0'; i++) {
				snprintf(probe, sizeof probe, "%s/files/p%u/sbin/init", collection, i);
				if (faccessat(AT_FDCWD, probe, F_OK, AT_SYMLINK_NOFOLLOW) == 0)
					snprintf(found, sizeof found, "%s/files/p%u", collection, i);
			}
			if (found[0] == '\0') {
				fprintf(stderr, "hull: vagrant: no partition of %s has a /sbin/init\n", file);
				goto done;
			}
			snprintf(root, sizeof root, "%s", found);
		}
	}
	snprintf(ref, sizeof ref, "vagrant/%s", name);
	{
		const char *const argv[] = { self, "commit", root, ref, NULL };

		status = run_child(argv);
	}
	if (status == 0)
		printf("%s\n", ref);
done:
	hull_store_remove_tree(AT_FDCWD, work);
	return status != 0;
}

/* `hull board ls POOL`: each member, a line of fixed columns, as section
 * 4.12 asks of what a script reads. */
static int board_list(const char *pool)
{
	static hull_board boards[64];
	int               count = hull_hw_boards(pool, boards, 64u);

	if (count < 0) {
		fprintf(stderr, "hull: board ls: pool %s has no members in pools.conf\n", pool);
		return 1;
	}
	for (int i = 0; i < count; i++)
		printf("%-24s %-15s %s\n", boards[i].name, boards[i].address,
		       hull_hw_broken(boards[i].name) ? "broken" : "up");
	return 0;
}

/* `hull media change ID DRIVE [IMAGE]`: a running pc machine's floppy or CD
 * swapped, or with no image taken out, for a set of disks. It goes by exec,
 * the engine's own word as `console` is, so it is asked of a pc machine alone:
 * anything else would run it as a program. A collection is not taken, being
 * reassembled as a machine starts: `hull media export` makes it an image. */
static int media_change(const char *id, const char *drive, const char *image)
{
	char        arch[32];
	char        path[PATH_MAX];
	struct stat st;
	char       *words[3] = { "change", (char *)drive, path };

	if (list_machines(id, arch, sizeof arch) != 0) {
		fprintf(stderr, "hull: media change: no machine %s\n", id);
		return 125;
	}
	if (strcmp(listed_engine, "qemu-pc") != 0 && strcmp(listed_engine, "apple2") != 0) {
		fprintf(stderr, "hull: media change: %s is on %s; a pc machine's drives, and an Apple "
		        "II's, are what change\n", id, listed_engine);
		return 125;
	}
	if (image == NULL)
		return exec_in(id, words, 2, 0, 0u);
	if (realpath(image, path) == NULL || stat(path, &st) != 0) {
		fprintf(stderr, "hull: media change: %s: %s\n", image, strerror(errno));
		return 125;
	}
	if (!S_ISREG(st.st_mode)) {
		fprintf(stderr, "hull: media change: %s is not an image file; `hull media export` makes "
		        "one of a collection\n", image);
		return 125;
	}
	return exec_in(id, words, 3, 0, 0u);
}

/* A running pc machine, by its id, or 125 said. */
static int pc_machine(const char *what, const char *id)
{
	char arch[32];

	if (list_machines(id, arch, sizeof arch) != 0) {
		fprintf(stderr, "hull: %s: no machine %s\n", what, id);
		return 125;
	}
	if (strcmp(listed_engine, "qemu-pc") != 0 && strcmp(listed_engine, "virtualbox-pc") != 0 &&
	    strcmp(listed_engine, "apple2") != 0) {
		fprintf(stderr, "hull: %s: %s is on %s; a pc machine's keyboard and screen, and an Apple "
		        "II's, are hull's to reach, anything else's own being a shell\n", what, id,
		        listed_engine);
		return 125;
	}
	return 0;
}

/* `hull key ID KEY...`: keys pressed on a running pc machine's keyboard,
 * each a name of qemu's or a chord of them, `ret`, `ctrl-alt-delete`, as a
 * person at it would: the engine's word, by exec, as `media change` is. */
static int key_in(const char *id, char **keys, int count)
{
	char  joined[4096];
	char *words[2] = { "key", joined };
	int   status;
	size_t at = 0u;

	if ((status = pc_machine("key", id)) != 0)
		return status;
	for (int i = 0; i < count; i++) {
		size_t length = strlen(keys[i]);

		if (length == 0u || strchr(keys[i], ' ') != NULL || at + length + 2u > sizeof joined) {
			fprintf(stderr, "hull: key: `%s` is not a key\n", keys[i]);
			return 125;
		}
		if (at > 0u)
			joined[at++] = ' ';
		memcpy(joined + at, keys[i], length);
		at += length;
	}
	joined[at] = '\0';
	return exec_in(id, words, 2, 0, 0u);
}

/* `hull type ID TEXT`: the text spelled as the keys of a US keyboard and
 * pressed, a newline as Enter. A character no such key gives is refused
 * before anything is pressed. */
static int type_in(const char *id, const char *text)
{
	static const char plain[] = "-=[]\\;',./`";
	static const char *const plain_names[] = {
		"minus", "equal", "bracket_left", "bracket_right", "backslash", "semicolon",
		"apostrophe", "comma", "dot", "slash", "grave_accent"
	};
	static const char shifted[] = "!@#$%^&*()_+{}|:\"<>?~";
	static const char *const shifted_names[] = {
		"1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "minus", "equal", "bracket_left",
		"bracket_right", "backslash", "semicolon", "apostrophe", "comma", "dot", "slash",
		"grave_accent"
	};
	char  joined[16384];
	char *words[2] = { "key", joined };
	size_t at = 0u;
	int   status;

	if ((status = pc_machine("type", id)) != 0)
		return status;
	/* An Apple II's keyboard is ASCII: the text goes as it is, typed into
	 * the machine as its program takes each key. */
	if (strcmp(listed_engine, "apple2") == 0) {
		char *typed[2] = { "type", (char *)text };

		return text[0] == '\0' ? 0 : exec_in(id, typed, 2, 0, 0u);
	}
	for (const char *c = text; *c != '\0'; c++) {
		char        key[32];
		const char *hit;

		if (*c >= 'a' && *c <= 'z')
			snprintf(key, sizeof key, "%c", *c);
		else if (*c >= 'A' && *c <= 'Z')
			snprintf(key, sizeof key, "shift-%c", *c - 'A' + 'a');
		else if (*c >= '0' && *c <= '9')
			snprintf(key, sizeof key, "%c", *c);
		else if (*c == ' ')
			snprintf(key, sizeof key, "spc");
		else if (*c == '\n')
			snprintf(key, sizeof key, "ret");
		else if (*c == '\t')
			snprintf(key, sizeof key, "tab");
		else if ((hit = strchr(plain, *c)) != NULL)
			snprintf(key, sizeof key, "%s", plain_names[hit - plain]);
		else if ((hit = strchr(shifted, *c)) != NULL)
			snprintf(key, sizeof key, "shift-%s", shifted_names[hit - shifted]);
		else {
			fprintf(stderr, "hull: type: no key of a US keyboard types `%c` (0x%02x); `hull key` "
			        "presses any of qemu's by name\n", *c, (unsigned char)*c);
			return 125;
		}
		if (at + strlen(key) + 2u > sizeof joined) {
			fprintf(stderr, "hull: type: the text is too long to type at once\n");
			return 125;
		}
		at += (size_t)snprintf(joined + at, sizeof joined - at, "%s%s", at > 0u ? " " : "", key);
	}
	if (at == 0u)
		return 0;
	return exec_in(id, words, 2, 0, 0u);
}

/* A phone's own screencap, of the screen it is showing. One that folds has
 * two, and screencap without -d warns that it takes whichever came first:
 * Android's display 0 is the one in use, and its uniqueId the number -d
 * wants. A phone that says neither is asked without -d. */
#define PHONE_SCREENCAP \
	"d=$(dumpsys display | sed -n 's/.*mBaseDisplayInfo=.*displayId 0[^0-9]" \
	".*uniqueId \"local:\\([0-9]*\\)\".*/\\1/p' | head -n 1); " \
	"exec screencap ${d:+-d $d} -p"

/* A phone's screen into `file` by `hull exec`, its stdout the file and its
 * stdin nothing for the time; a file that is not a PNG at the end is
 * removed and said. `-` is this process's stdout, as it comes. */
static int phone_screenshot(const char *id, const char *file)
{
	static const unsigned char png[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
	char          *words[3] = { "sh", "-c", PHONE_SCREENCAP };
	unsigned char  head[8];
	int            out, in, saved_out, saved_in, status;
	FILE          *made;

	if (strcmp(file, "-") == 0)
		return exec_in(id, words, 3, 0, 0u);
	if ((out = open(file, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644)) < 0) {
		fprintf(stderr, "hull: screenshot: %s: %s\n", file, strerror(errno));
		return 125;
	}
	if ((in = open("/dev/null", O_RDONLY | O_CLOEXEC)) < 0) {
		fprintf(stderr, "hull: screenshot: /dev/null: %s\n", strerror(errno));
		close(out);
		return 125;
	}
	fflush(stdout);
	saved_out = dup(STDOUT_FILENO);
	saved_in = dup(STDIN_FILENO);
	if (saved_out < 0 || saved_in < 0 || dup2(out, STDOUT_FILENO) < 0 || dup2(in, STDIN_FILENO) < 0) {
		fprintf(stderr, "hull: screenshot: %s\n", strerror(errno));
		status = 125;
	} else {
		status = exec_in(id, words, 3, 0, 0u);
		fflush(stdout);
	}
	if (saved_out >= 0) {
		dup2(saved_out, STDOUT_FILENO);
		close(saved_out);
	}
	if (saved_in >= 0) {
		dup2(saved_in, STDIN_FILENO);
		close(saved_in);
	}
	close(out);
	close(in);
	if (status == 0) {
		int is_png = (made = fopen(file, "rbe")) != NULL &&
		             fread(head, 1u, sizeof head, made) == sizeof head &&
		             memcmp(head, png, sizeof png) == 0;

		if (made != NULL)
			fclose(made);
		if (!is_png) {
			fprintf(stderr, "hull: screenshot: %s's screencap gave no PNG\n", id);
			status = 125;
		}
	}
	if (status != 0)
		unlink(file);
	return status;
}

/* `hull screenshot ID FILE`: the machine's screen, a PNG qemu writes, or
 * a phone's own screencap, which `-` sends to stdout. */
/* `hull line NAME`: this terminal, or this program's stdin and stdout, a
 * port on the serial line NAME (project.md section 8, Lines), by the
 * line's socket. On a terminal it is raw, every key the line's, and
 * Ctrl-] leaves, as telnet's escape does. From a pipe it ends once its
 * input has and the line has been quiet `wait` seconds since. */
static int line_attach(const char *name, double wait)
{
	struct sockaddr_un at;
	struct termios     was, raw;
	int                fd, tty = isatty(0);
	int                input_open = 1;
	int                status = 0;
	char               path[sizeof at.sun_path];

	if (hull_line_path(name, path, sizeof path) != 0) {
		fprintf(stderr, "hull: line: `%s` is not a line's name (letters, digits, - and _), or "
		        "XDG_RUNTIME_DIR is unset\n", name);
		return 125;
	}
	memset(&at, 0, sizeof at);
	at.sun_family = AF_UNIX;
	memcpy(at.sun_path, path, strlen(path) + 1u);
	if ((fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0 ||
	    connect(fd, (struct sockaddr *)&at, sizeof at) != 0) {
		fprintf(stderr, "hull: line: no line %s: a line is there once a machine on it has "
		        "started, until its core ends\n", name);
		if (fd >= 0)
			close(fd);
		return 125;
	}
	if (tty && tcgetattr(0, &was) == 0) {
		raw = was;
		cfmakeraw(&raw);
		tcsetattr(0, TCSANOW, &raw);
		fprintf(stderr, "hull: on line %s; Ctrl-] leaves\r\n", name);
	} else {
		tty = 0;
	}
	for (;;) {
		struct pollfd fds[2] = { { fd, POLLIN, 0 }, { 0, POLLIN, 0 } };
		unsigned char buffer[4096];
		ssize_t       n;
		int           ready = poll(fds, input_open ? 2u : 1u,
		                           input_open ? -1 : (int)(wait * 1000.0));

		if (ready < 0 && errno == EINTR)
			continue;
		if (ready == 0)
			break;       /* the input ended and the line has been quiet */
		if (fds[0].revents) {
			n = read(fd, buffer, sizeof buffer);
			if (n <= 0)
				break;
			if (write(1, buffer, (size_t)n) != n) {
				status = 1;
				break;
			}
		}
		if (input_open && fds[1].revents) {
			n = read(0, buffer, sizeof buffer);
			if (n <= 0) {
				input_open = 0;
				continue;
			}
			if (tty && memchr(buffer, 0x1d, (size_t)n) != NULL)
				break;
			if (send(fd, buffer, (size_t)n, MSG_NOSIGNAL) != n) {
				status = 1;
				break;
			}
		}
	}
	if (tty)
		tcsetattr(0, TCSANOW, &was);
	close(fd);
	return status;
}

static int screenshot_of(const char *id, const char *file)
{
	char  directory[PATH_MAX];
	char  path[PATH_MAX + 256];
	char  copy[PATH_MAX];
	char *words[2] = { "screen", path };
	const char *slash;
	int   status;
	char  arch[32];

	/* A phone's: its own screencap's PNG, written to stdout by `hull exec`,
	 * whose output is byte for byte (section 5.4), into the file. */
	if (list_machines(id, arch, sizeof arch) == 0 &&
	    (strncmp(listed_engine, "android-", 8u) == 0 || strcmp(listed_engine, "cuttlefish") == 0))
		return phone_screenshot(id, file);
	if ((status = pc_machine("screenshot", id)) != 0)
		return status;
	if (strcmp(file, "-") == 0) {
		fprintf(stderr, "hull: screenshot: a pc machine's goes to a file, qemu writing it\n");
		return 125;
	}
	snprintf(copy, sizeof copy, "%s", file);
	slash = strrchr(copy, '/');
	if (slash == NULL ? realpath(".", directory) == NULL :
	    (copy[slash - copy] = '\0', realpath(slash == copy ? "/" : copy, directory) == NULL)) {
		fprintf(stderr, "hull: screenshot: %s: %s\n", file, strerror(errno));
		return 125;
	}
	snprintf(path, sizeof path, "%s/%s", strcmp(directory, "/") == 0 ? "" : directory,
	         slash == NULL ? file : slash + 1);
	if (path[strlen(path) - 1u] == '/') {
		fprintf(stderr, "hull: screenshot: %s names no file\n", file);
		return 125;
	}
	return exec_in(id, words, 2, 0, 0u);
}

/* Whether the collection at `dir` is a raw dump's: media.conf says (raw. */
static int raw_collection(const char *dir)
{
	char  path[4400];
	char  text[4096];
	FILE *conf;
	size_t n;

	snprintf(path, sizeof path, "%s/media.conf", dir);
	if ((conf = fopen(path, "re")) == NULL)
		return 0;
	n = fread(text, 1u, sizeof text - 1u, conf);
	fclose(conf);
	text[n] = '\0';
	return strstr(text, "(raw ") != NULL;
}

/* `hull media verify DIR`: reassembled and held to the hash of what was
 * imported. */
static int media_verify(const char *dir)
{
	char why[4400] = "";
	char temporary[4300];
	int  fd;
	int  status;

	/* A disc or disk collection is read where it lies and hashed, no
	 * image written; a raw dump's is reassembled, its sectors made. */
	if (hull_media_exact(dir) && !raw_collection(dir)) {
		uint64_t        bytes;
		hull_media_map *map = hull_media_map_open(dir, &bytes, why, sizeof why);

		status = map != NULL ? hull_media_map_verify(map, why, sizeof why) : -1;
		hull_media_map_close(map);
		if (status != 0) {
			fprintf(stderr, "hull: media: %s\n", why);
			return 1;
		}
		printf("the collection gives its disc, byte for byte\n");
		return 0;
	}
	snprintf(temporary, sizeof temporary, "%s/.verify-XXXXXX", dir);
	if ((fd = mkostemp(temporary, O_CLOEXEC)) < 0) {
		fprintf(stderr, "hull: media: %s: %s\n", dir, strerror(errno));
		return 1;
	}
	unlink(temporary);
	/* A raw dump's own, where it was one; else the disc. */
	status = hull_media_write_raw(dir, fd, why, sizeof why);
	if (status == 1)
		status = hull_media_write(dir, fd, why, sizeof why);
	close(fd);
	if (status != 0) {
		fprintf(stderr, "hull: media: %s\n", why);
		return 1;
	}
	printf("the collection gives its disc, byte for byte\n");
	return 0;
}

/* `hull media export DIR OUT`: the same, kept. */
static int media_export(const char *dir, const char *out)
{
	char why[4400] = "";

	if (hull_media_export(dir, out, why, sizeof why) != 0) {
		fprintf(stderr, "hull: media: %s\n", why);
		return 1;
	}
	printf("%s\n", out);
	return 0;
}

/* `hull export --bootable SRC IMAGE [--init PATH]` (section 3.13): the
 * tree SRC is as a disk image that boots by itself, PATH its PID 1,
 * /sbin/init unless said. */
/* `host`: `--host TTY`, the hosted form (hull_export_hosted), whose agent
 * waits on that UART for an engine's core rather than booting the tree. */
/* An IMAGE ending .ova is the appliance VirtualBox and VMware import
 * (hull_export_ova): named `title`, or for its source, with the spec's
 * memory and processors where it was exported from one, else 1 GiB and
 * one. */
typedef struct appliance {
	const char   *title;
	unsigned long memory_mib;
	unsigned      cpus;
} appliance;

static int is_ova(const char *image)
{
	size_t n = strlen(image);

	return n > 4u && strcmp(image + n - 4u, ".ova") == 0;
}

static int export_bootable_as(const char *source, const char *image, const char *init,
                              const char *host, const appliance *machine)
{
	hull_store store;
	char       name[200];
	char       title[64] = "";
	char       why[4400] = "";
	int        status;

	if ((status = open_store(&store, 1)) != 0)
		return status;
	if (host == NULL && is_ova(image)) {
		/* Its title a plain word: the machine's hostname, or its source's
		 * last name, lowercase letters, digits and '-'. */
		const char *from = machine != NULL && machine->title != NULL ? machine->title : source;
		const char *slash;
		size_t      n = 0u;
		size_t      length = strlen(from);

		while (length > 1u && from[length - 1u] == '/')
			length--;
		for (slash = from + length; slash > from && slash[-1] != '/'; slash--)
			;
		for (; slash < from + length && n + 1u < sizeof title; slash++) {
			unsigned char c = (unsigned char)*slash;

			if (isalnum(c))
				title[n++] = (char)tolower(c);
			else if (n > 0u && title[n - 1u] != '-')
				title[n++] = '-';
		}
		while (n > 0u && title[n - 1u] == '-')
			n--;
		title[n] = '\0';
		if (n == 0u)
			strcpy(title, "machine");
	}
	if (tree_name(&store, source, name, sizeof name, why, sizeof why) != 0 ||
	    (host != NULL ? hull_export_hosted(&store, name, image, host, why, sizeof why) :
	     is_ova(image) ?
	     hull_export_ova(&store, name, image, init, title,
	                     machine != NULL && machine->memory_mib != 0u ? machine->memory_mib : 1024u,
	                     machine != NULL && machine->cpus != 0u ? machine->cpus : 1u,
	                     why, sizeof why) :
	     hull_export_bootable(&store, name, image, init, why, sizeof why)) != 0) {
		hull_store_close(&store);
		fprintf(stderr, "hull: export: %s\n", why);
		return 1;
	}
	hull_store_close(&store);
	printf("%s\n", image);
	return 0;
}

static int export_bootable(const char *source, const char *image, const char *init,
                           const char *host)
{
	return export_bootable_as(source, image, init, host, NULL);
}

/* The one value of `key` in the spec's machine, allocated, or NULL. */
static char *spec_value(hull_spec *spec, const hull_sexpr_form *machine, const char *key)
{
	hull_sexpr_form entry;
	hull_sexpr_form head;
	hull_sexpr_form value;

	if (!hull_spec_find(spec, machine, key, &entry) ||
	    !hull_sexpr_child(&spec->doc, &entry, &head) ||
	    !hull_sexpr_next(&spec->doc, &head, &value))
		return NULL;
	return strndup((const char *)spec->doc.data + value.content, value.content_length);
}

/* `hull export --bootable -f FILE [NAME] IMAGE`: the machine's own source
 * and init, from its spec -- a dir: source relative to the file, as a run
 * reads it, committed first; a tar: or pack: one committed as a run
 * commits it; a stored ref as it is. */
static uint64_t spec_bytes(const char *text);

/* The value of `(key value)` in `record`, escapes decoded, into `out`:
 * 1, or 0 where it is absent or does not fit. */
static int record_value(hull_spec *spec, const hull_sexpr_form *record, const char *key,
                        char *out, size_t cap)
{
	hull_sexpr_form entry;
	hull_sexpr_form head;
	hull_sexpr_form value;
	size_t          length;

	out[0] = '\0';
	if (!hull_spec_find(spec, record, key, &entry) || !hull_sexpr_child(&spec->doc, &entry, &head) ||
	    !hull_sexpr_next(&spec->doc, &head, &value) ||
	    hull_sexpr_value(&spec->doc, &value, (uint8_t *)out, cap - 1u, &length) != HULL_SEXPR_OK ||
	    length >= cap || memchr(out, '\0', length) != NULL) {
		out[0] = '\0';
		return 0;
	}
	out[length] = '\0';
	return 1;
}

/* An image: source as the path a run opens, relative to the spec's own
 * directory: 1, or 0 where it is not an image of a file. */
static int image_path(const char *file, const char *source, char *out, size_t cap)
{
	const char *slash = strrchr(file, '/');

	if (strncmp(source, "image:", 6u) != 0 || source[6] == '\0')
		return 0;
	if (source[6] == '/')
		return snprintf(out, cap, "%s", source + 6) < (int)cap;
	return snprintf(out, cap, "%.*s%s", slash != NULL ? (int)(slash - file + 1) : 0, file,
	                source + 6) < (int)cap;
}

/* A pc machine's disks, as paths a run opens: its image: source first,
 * where it is one, then each (medium (type disk)) in order, at most
 * HULL_OVA_DISKS, into `paths`, `*count` of them, and how many discs and
 * floppies there are beside them into `*left`. NULL, or why not. */
static const char *pc_disks(const char *file, hull_spec *spec, const hull_sexpr_form *machine,
                            char paths[][4400], unsigned *count, unsigned *left)
{
	hull_sexpr_form entry;
	char            text[4400];

	*count = *left = 0u;
	if (record_value(spec, machine, "source", text, sizeof text) &&
	    image_path(file, text, paths[*count], 4400u))
		(*count)++;
	if (hull_spec_find(spec, machine, "media", &entry)) {
		hull_sexpr_form medium;
		hull_sexpr_form at;
		int             more = hull_sexpr_child(&spec->doc, &entry, &at);

		while (more && (more = hull_sexpr_next(&spec->doc, &at, &medium))) {
			char type[16];

			at = medium;
			record_value(spec, &medium, "type", type, sizeof type);
			if (strcmp(type, "disk") != 0) {
				(*left)++;
				continue;
			}
			if (*count == HULL_OVA_DISKS)
				return "a machine of hull's here holds at most 8 disks";
			if (!record_value(spec, &medium, "source", text, sizeof text))
				return "a disk names no source";
			/* A collection is reassembled as the machine starts, and is
			 * an image only once `hull media export` makes it one. */
			if (strncmp(text, "dir:", 4u) == 0)
				return "a disk's source is a collection, dir:, which `hull media export DIR "
				       "IMAGE` makes an image file of";
			if (!image_path(file, text, paths[*count], 4400u))
				return "a disk's source is not an image: file";
			(*count)++;
		}
	}
	return NULL;
}

/* `hull export --bootable -f FILE X.ova` of a pc machine: its own disks,
 * which already boot, as VirtualBox's Export Appliance gives them -- each
 * a VMDK, the first the one it boots, its memory, processors, adapter and
 * firmware in the OVF; its discs and floppies left out, as VirtualBox
 * leaves them unless asked, said on stderr. A board, a PowerPC Mac and
 * anything else that is not a PC are refused: an OVF describes a PC. */
static int is_qcow2(const char *path);
static int snapshot_table(const char *path, char *out, size_t cap);
static int snapshot_held(const char *table, const char *name, char *when, size_t cap, int *memory);

static int export_pc(const char *file, hull_spec *spec, const hull_sexpr_form *machine,
                     const char *name, const char *ova)
{
	static char      paths[HULL_OVA_DISKS][4400];
	const char      *disks[HULL_OVA_DISKS];
	hull_ova_machine shape = { 0 };
	hull_sexpr_form  tuning;
	hull_sexpr_form  pc;
	char             text[4400];
	char             board[64] = "";
	char             nic[32] = "";
	char             firmware[32] = "";
	char             sound[16] = "";
	char             pointer[16] = "";
	char             hostname[200];
	char             title[64];
	char             why[4400] = "";
	const char      *wrong;
	unsigned         count = 0u;
	unsigned         left = 0u;
	size_t           n = 0u;

	if (!is_ova(ova)) {
		fprintf(stderr, "%s: a pc machine is exported as an appliance, X.ova; its disks are "
		        "already images\n", file);
		return 125;
	}
	if (hull_spec_find(spec, machine, "tuning", &tuning) &&
	    hull_spec_find(spec, &tuning, "pc", &pc)) {
		record_value(spec, &pc, "machine", board, sizeof board);
		record_value(spec, &pc, "nic", nic, sizeof nic);
		record_value(spec, &pc, "firmware", firmware, sizeof firmware);
		record_value(spec, &pc, "sound", sound, sizeof sound);
		record_value(spec, &pc, "pointer", pointer, sizeof pointer);
	}
	if (board[0] != '\0' && strcmp(board, "pc") != 0 && strcmp(board, "q35") != 0) {
		fprintf(stderr, "%s: an appliance describes a PC, and machine %s is not one\n", file,
		        board);
		return 125;
	}
	if ((wrong = pc_disks(file, spec, machine, paths, &count, &left)) != NULL) {
		fprintf(stderr, "%s: %s\n", file, wrong);
		return 125;
	}
	/* A saved machine's disk is as it was mid-run, which a machine made
	 * of the appliance would boot as after a power cut: refused, as
	 * VirtualBox exports a machine powered off. */
	if (count > 0u && is_qcow2(paths[0])) {
		static char table[16384];
		char        when[96];
		int         memory = 0;

		if (snapshot_table(paths[0], table, sizeof table) == 0 &&
		    snapshot_held(table, "hull-saved", when, sizeof when, &memory) && memory) {
			fprintf(stderr, "%s: the machine's state is saved, its disk as it was mid-run: "
			        "start it and stop it, or discard the state with `hull snapshot delete "
			        "%s hull-saved`, and export it then\n", file, file);
			return 125;
		}
	}
	for (unsigned i = 0u; i < count; i++)
		disks[i] = paths[i];
	/* Its title a plain word, as a tree's appliance's is. */
	if (!record_value(spec, machine, "hostname", hostname, sizeof hostname))
		snprintf(hostname, sizeof hostname, "%s", name != NULL ? name : "machine");
	for (const char *c = hostname; *c != '\0' && n + 1u < sizeof title; c++) {
		if (isalnum((unsigned char)*c))
			title[n++] = (char)tolower((unsigned char)*c);
		else if (n > 0u && title[n - 1u] != '-')
			title[n++] = '-';
	}
	while (n > 0u && title[n - 1u] == '-')
		n--;
	title[n] = '\0';
	shape.title = n > 0u ? title : "machine";
	shape.memory_mib = record_value(spec, machine, "memory", text, sizeof text) ?
	                   (unsigned long)(spec_bytes(text) >> 20) : 0u;
	if (shape.memory_mib == 0u)
		shape.memory_mib = 1024u;
	shape.cpus = record_value(spec, machine, "cpus", text, sizeof text) ?
	             (unsigned)strtoul(text, NULL, 10) : 0u;
	if (shape.cpus == 0u)
		shape.cpus = 1u;
	/* The adapter as OVF names it; one OVF has no word for is an E1000,
	 * which every guest of a PC's age knows. */
	shape.nic = strcmp(nic, "e1000e") == 0 ? "E1000e" : strcmp(nic, "pcnet") == 0 ? "PCNet32" :
	            strcmp(nic, "virtio") == 0 ? "virtio" : strcmp(nic, "vmxnet3") == 0 ? "VmxNet3" :
	            "E1000";
	if (nic[0] != '\0' && strcmp(nic, "e1000") != 0 && strcmp(shape.nic, "E1000") == 0)
		fprintf(stderr, "hull: export: its adapter, %s, is given as an E1000\n", nic);
	/* An i440FX's disks on IDE, as `hull import --machine` reads them
	 * back; anything later on SATA. */
	shape.ide = strcmp(board, "pc") == 0;
	shape.uefi = strncmp(firmware, "uefi", 4u) == 0;
	shape.secure = strcmp(firmware, "uefi-secure") == 0;
	/* Its sound card by the names VirtualBox exports and reads; its
	 * tablet as the USB controller a .vbox gives one on. */
	shape.sound = strcmp(sound, "ac97") == 0 ? "ensoniq1371" : strcmp(sound, "hda") == 0 ?
	              "hdaudio" : strcmp(sound, "sb16") == 0 ? "soundblaster16" : NULL;
	if (sound[0] != '\0' && strcmp(sound, "none") != 0 && shape.sound == NULL)
		fprintf(stderr, "hull: export: its sound card, %s, has no name in an appliance and is "
		        "left out\n", sound);
	shape.usb = strcmp(pointer, "tablet") == 0;
	if (left > 0u)
		fprintf(stderr, "hull: export: %u %s left out, as an appliance holds disks\n", left,
		        left == 1u ? "disc or floppy" : "discs and floppies");
	if (hull_export_ova_disks(disks, count, ova, &shape, why, sizeof why) != 0) {
		fprintf(stderr, "hull: export: %s\n", why);
		return 1;
	}
	printf("%s\n", ova);
	return 0;
}

static int export_machine(const char *file, const char *name, const char *image)
{
	hull_spec       spec;
	hull_spec_error error;
	hull_sexpr_form machine;
	uint8_t        *data;
	size_t          length;
	char           *source;
	char           *init;
	char           *hostname;
	char           *memory;
	char           *cpus;
	appliance       shape = { 0 };
	char            path[4400];
	int             status;

	if ((data = spec_text(file, &length)) == NULL)
		return 125;
	/* A PC's own disks, which store_sources has no part in. */
	if (hull_spec_open(&spec, data, length, &error) == HULL_SPEC_OK &&
	    (spec.has_machine && name == NULL ? (machine = spec.machine, 1) :
	     spec.has_machines && name != NULL && hull_spec_find(&spec, &spec.machines, name, &machine))) {
		char backend[16];

		if (record_value(&spec, &machine, "backend", backend, sizeof backend) &&
		    strcmp(backend, "pc") == 0) {
			status = export_pc(file, &spec, &machine, name, image);
			free(data);
			return status;
		}
	}
	if (store_sources(file, data, &length, 1, NULL, 0u) != 0) {
		free(data);
		return 125;
	}
	if (hull_spec_open(&spec, data, length, &error) != HULL_SPEC_OK) {
		fprintf(stderr, "%s:%u:%u: %s%s%s\n", file, error.line, error.column, error.path,
		        error.path[0] != '\0' ? ": " : "", error.reason);
		free(data);
		return 125;
	}
	if (spec.has_machine && name == NULL) {
		machine = spec.machine;
	} else if (!(spec.has_machines && name != NULL &&
	             hull_spec_find(&spec, &spec.machines, name, &machine))) {
		fprintf(stderr, "%s: %s\n", file, spec.has_machines ?
		        "no such machine in (machines ...)" :
		        name != NULL ? "a single machine takes no name" : "there is no machine to export");
		free(data);
		return 125;
	}
	source = spec_value(&spec, &machine, "source");
	init   = spec_value(&spec, &machine, "init");
	hostname = spec_value(&spec, &machine, "hostname");
	memory   = spec_value(&spec, &machine, "memory");
	cpus     = spec_value(&spec, &machine, "cpus");
	shape.title = hostname != NULL ? hostname : name;
	shape.memory_mib = memory != NULL ? (unsigned long)(spec_bytes(memory) >> 20) : 0u;
	shape.cpus = cpus != NULL ? (unsigned)strtoul(cpus, NULL, 10) : 0u;
	if (source == NULL) {
		fprintf(stderr, "%s: the machine names no source\n", file);
		status = 125;
	} else if (strncmp(source, "dir:", 4u) == 0 && source[4] != '/') {
		const char *slash = strrchr(file, '/');

		snprintf(path, sizeof path, "%.*s%s", slash != NULL ? (int)(slash - file + 1) : 0,
		         file, source + 4);
		status = export_bootable_as(path, image, init != NULL ? init : "/sbin/init", NULL,
		                            &shape);
	} else {
		status = export_bootable_as(strncmp(source, "dir:", 4u) == 0 ? source + 4 : source,
		                            image, init != NULL ? init : "/sbin/init", NULL, &shape);
	}
	free(source);
	free(init);
	free(hostname);
	free(memory);
	free(cpus);
	free(data);
	return status;
}

/* A size of the spec's -- digits, then K, M, G or T or nothing -- in
 * bytes; 0 where it is none. */
static uint64_t spec_bytes(const char *text)
{
	char              *end;
	unsigned long long n = strtoull(text, &end, 10);
	unsigned           shift = *end == 'K' ? 10u : *end == 'M' ? 20u : *end == 'G' ? 30u :
	                           *end == 'T' ? 40u : 0u;

	if (end == text || (*end != '\0' && (shift == 0u || end[1] != '\0')) ||
	    n > (UINT64_MAX >> shift))
		return 0u;
	return (uint64_t)n << shift;
}

/* The one value of `key` in `record` as text into `out`; 0 where absent. */
static int disk_text(hull_spec *spec, const hull_sexpr_form *record, const char *key, char *out,
                       size_t cap)
{
	hull_sexpr_form entry;
	hull_sexpr_form head;
	hull_sexpr_form value;

	out[0] = '\0';
	if (!hull_spec_find(spec, record, key, &entry) || !hull_sexpr_child(&spec->doc, &entry, &head) ||
	    !hull_sexpr_next(&spec->doc, &head, &value) || value.content_length >= cap)
		return 0;
	memcpy(out, spec->doc.data + value.content, value.content_length);
	out[value.content_length] = '\0';
	return 1;
}

/* --- snapshots of a pc machine's disks (VirtualBox's Snapshots) ----------- */

/* A snapshot's name: a plain word a person typed, which `qemu-img
 * snapshot -l` gives back in a column of its own. */
static int snapshot_word(const char *name)
{
	size_t n = strlen(name);

	if (n == 0u || n > 64u)
		return 0;
	for (const char *c = name; *c != '\0'; c++)
		if (!isalnum((unsigned char)*c) && strchr("._-", *c) == NULL)
			return 0;
	return 1;
}

/* Whether `path` is a qcow2, by its magic: the format internal snapshots
 * are kept in. */
static int is_qcow2(const char *path)
{
	uint8_t head[4];
	int     fd = open(path, O_RDONLY | O_CLOEXEC);
	int     read_whole;

	if (fd < 0)
		return 0;
	read_whole = read(fd, head, sizeof head) == (ssize_t)sizeof head;
	close(fd);
	return read_whole && memcmp(head, "QFI\xfb", 4u) == 0;
}

/* `qemu-img snapshot -l`'s table of `path` into `out`: 0, or -1 with
 * qemu-img's words in `out`. */
static int snapshot_table(const char *path, char *out, size_t cap)
{
	const char *const argv[] = { "qemu-img", "snapshot", "-U", "-l", path, NULL };

	memset(out, 0, cap);
	return hull_hostnet_run(argv, out, cap);
}

static int snapshot_held(const char *table, const char *name, char *when, size_t cap, int *memory);

/* Whether `table`, qemu-img's, holds a snapshot named `name`: its rows
 * are an id, the tag, then sizes and times. The date and time of it into
 * `when` where it does. */
static int snapshot_in(const char *table, const char *name, char *when, size_t cap)
{
	return snapshot_held(table, name, when, cap, NULL);
}

/* The same, and whether it holds a running machine's memory, a VM_SIZE
 * not 0, into `*memory` where that is not NULL. */
static int snapshot_held(const char *table, const char *name, char *when, size_t cap, int *memory)
{
	for (const char *line = table; *line != '\0';) {
		const char *end = strchr(line, '\n');
		size_t      n = end != NULL ? (size_t)(end - line) : strlen(line);
		char        row[512];
		char        id[32];
		char        tag[128];
		char        size[32];
		char        unit[16];
		char        date[32];
		char        clock[32];

		snprintf(row, sizeof row, "%.*s", (int)(n < sizeof row ? n : sizeof row - 1u), line);
		/* qemu 7 and later print the size with its unit apart, "0 B";
		 * earlier ones joined, "0". Both are read. */
		if (sscanf(row, "%31s %127s %31s %15s %31s %31s", id, tag, size, unit, date, clock) == 6 &&
		    isdigit((unsigned char)id[0]) && strcmp(tag, name) == 0) {
			if (!isalpha((unsigned char)unit[0]))
				snprintf(when, cap, "%s %s", unit, date);
			else
				snprintf(when, cap, "%s %s", date, clock);
			if (memory != NULL)
				*memory = strcmp(size, "0") != 0;
			return 1;
		}
		line += n + (end != NULL);
	}
	return 0;
}

/* One qemu-img snapshot verb on `path`: 0, or -1 with why. */
static int snapshot_verb(const char *verb, const char *name, const char *path, char *why,
                         size_t cap)
{
	const char *const argv[] = { "qemu-img", "snapshot", verb, name, path, NULL };
	char              said[600] = "";

	if (hull_hostnet_run(argv, said, sizeof said) == 0)
		return 0;
	said[strcspn(said, "\n")] = '\0';
	/* qemu holding the disk: the machine is running, or another tool. */
	if (strstr(said, "\"write\" lock") != NULL)
		snprintf(why, cap, "%s is in use, the machine running: a snapshot is of a stopped "
		         "machine (%s)", path, said);
	else
		snprintf(why, cap, "%s: %s", path, said);
	return -1;
}

/* A snapshot verb on a running pc machine, by its id: its engine's, by
 * qemu's monitor, its memory with its disks. */
static int snapshot_running(const char *verb, const char *id, const char *name)
{
	char  arch[32];
	char *words[3] = { "snapshot", (char *)verb, (char *)name };

	if (list_machines(id, arch, sizeof arch) != 0) {
		fprintf(stderr, "hull: snapshot: no file or running machine %s\n", id);
		return 125;
	}
	/* A pc's disks, or a console's state, its program's (engine/console.c). */
	if (strcmp(listed_engine, "qemu-pc") != 0 && strcmp(listed_engine, "genesis") != 0 &&
	    strcmp(listed_engine, "nes") != 0 && strcmp(listed_engine, "apple2") != 0) {
		fprintf(stderr, "hull: snapshot: %s is on %s; a snapshot is of a pc machine's disks or "
		        "a console's state\n", id, listed_engine);
		return 125;
	}
	return exec_in(id, words, 3, 0, 0u);
}

/* `hull snapshot ls|take|restore|delete FILE [NAME]` of a stopped console
 * machine's file: its states, GAME.snapshots/NAME.state beside its ROM in
 * the machine's directory, which the running machine's program writes.
 * Take needs the machine running, a stopped one holding nothing but its
 * power-on; restore makes the state the one its next start resumes from,
 * hull-saved, as a pc's next start resumes from its saved state. */
static int console_snapshot(const char *verb, const char *file, hull_spec *spec, const char *name)
{
	char           source[4200];
	char           rom[4200];
	char           dir[8600];
	char           path[8900];
	char           saved[8900];
	const char    *slash = strrchr(file, '/');
	const char    *dot;
	int            base;

	char           backend[16];

	/* An Apple II has disks, not a ROM: its states are its directory's,
	 * apple2.snapshots (engine/apple2.c). */
	if (record_value(spec, &spec->machine, "backend", backend, sizeof backend) &&
	    (strcmp(backend, "apple2") == 0 || strcmp(backend, "micro") == 0))
		snprintf(rom, sizeof rom, "apple2");
	else if (!record_value(spec, &spec->machine, "command", rom, sizeof rom))
		rom[0] = '\0';
	if (!record_value(spec, &spec->machine, "source", source, sizeof source) ||
	    strncmp(source, "dir:", 4u) != 0 || rom[0] == '\0') {
		fprintf(stderr, "%s: a console's snapshots are beside its ROM, and the file names no "
		        "dir: source or (command \"GAME\")\n", file);
		return 125;
	}
	dot  = strrchr(rom, '.');
	base = dot != NULL && strchr(dot, '/') == NULL ? (int)(dot - rom) : (int)strlen(rom);
	if (source[4] == '/')
		snprintf(dir, sizeof dir, "%s/%.*s.snapshots", source + 4, base, rom);
	else
		snprintf(dir, sizeof dir, "%.*s%s%s/%.*s.snapshots", slash != NULL ? (int)(slash - file) : 1,
		         slash != NULL ? file : ".", "/", source + 4, base, rom);
	snprintf(saved, sizeof saved, "%s/hull-saved.state", dir);
	if (strcmp(verb, "ls") == 0) {
		DIR           *d = opendir(dir);
		struct dirent *entry;

		if (d == NULL)
			return 0;   /* none taken yet */
		while ((entry = readdir(d)) != NULL) {
			size_t      n = strlen(entry->d_name);
			struct stat st;
			char        when[64] = "";

			if (n <= 6u || strcmp(entry->d_name + n - 6u, ".state") != 0)
				continue;
			snprintf(path, sizeof path, "%s/%s", dir, entry->d_name);
			if (stat(path, &st) == 0)
				strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", localtime(&st.st_mtime));
			printf("%.*s\t%s\n", (int)(n - 6u), entry->d_name, when);
		}
		closedir(d);
		return 0;
	}
	snprintf(path, sizeof path, "%s/%s.state", dir, name);
	if (strcmp(verb, "take") == 0) {
		fprintf(stderr, "hull: snapshot: a stopped console holds nothing but its power-on: take "
		        "one of it running, `hull snapshot take ID %s`\n", name);
		return 125;
	}
	if (access(path, R_OK) != 0) {
		fprintf(stderr, "hull: snapshot: %s has no snapshot %s\n", dir, name);
		return 1;
	}
	if (strcmp(verb, "delete") == 0) {
		if (unlink(path) != 0) {
			fprintf(stderr, "hull: snapshot: %s: %s\n", path, strerror(errno));
			return 1;
		}
		return 0;
	}
	/* restore: the state copied to hull-saved, which the next start
	 * resumes from and spends. */
	if (strcmp(name, "hull-saved") != 0) {
		FILE  *in = fopen(path, "rb");
		FILE  *out = fopen(saved, "wb");
		char   chunk[65536];
		size_t got;
		int    ok = in != NULL && out != NULL;

		while (ok && (got = fread(chunk, 1, sizeof chunk, in)) > 0)
			ok = fwrite(chunk, 1, got, out) == got;
		if (in != NULL)
			fclose(in);
		if (out != NULL && fclose(out) != 0)
			ok = 0;
		if (!ok) {
			fprintf(stderr, "hull: snapshot: %s cannot be written: %s\n", saved, strerror(errno));
			unlink(saved);
			return 1;
		}
	}
	fprintf(stderr, "hull: snapshot: the machine's next start resumes from %s\n", name);
	return 0;
}

/* `hull snapshot ls|take|restore|delete FILE [NAME]`: a stopped pc
 * machine's disks, every one of them together, as VirtualBox's Snapshots
 * pane keeps a machine's: qemu's internal snapshots, inside each qcow2,
 * so the machine's folder stays its files and a clone or an export carries
 * them. A disk not qcow2 is refused, saying so -- a raw image has nowhere
 * to keep one -- and so is a running machine, qemu-img finding its disks
 * locked. Take on several disks is undone on the ones done where a later
 * one fails, and restore and delete look first that every disk holds the
 * name, so the disks never part from each other. */
static int snapshot(const char *verb, const char *file, const char *name)
{
	static char     paths[HULL_OVA_DISKS][4400];
	static char     table[16384];
	hull_spec       spec;
	hull_spec_error error;
	uint8_t        *data;
	size_t          length;
	char            backend[16];
	char            when[96];
	char            why[4400] = "";
	const char     *wrong;
	unsigned        count;
	unsigned        left;
	int             status = 1;
	int             memory = 0;

	if (name != NULL && !snapshot_word(name)) {
		fprintf(stderr, "hull: snapshot: a name is letters, digits, '.', '_' and '-', at most "
		        "64 of them\n");
		return 2;
	}
	/* Not a file: a running machine's id, whose engine takes it with its
	 * memory, as VirtualBox's Take Snapshot of a running machine does. */
	if (access(file, F_OK) != 0 && strchr(file, '/') == NULL) {
		if (name == NULL) {
			fprintf(stderr, "hull: snapshot: ls reads the machine's file, which a running "
			        "machine's are read from too\n");
			return 2;
		}
		return snapshot_running(verb, file, name);
	}
	if ((data = spec_text(file, &length)) == NULL)
		return 125;
	if (hull_spec_open(&spec, data, length, &error) != HULL_SPEC_OK) {
		fprintf(stderr, "%s:%u:%u: %s%s%s\n", file, error.line, error.column, error.path,
		        error.path[0] != '\0' ? ": " : "", error.reason);
		free(data);
		return 125;
	}
	if (spec.has_machine && record_value(&spec, &spec.machine, "backend", backend, sizeof backend) &&
	    (strcmp(backend, "genesis") == 0 || strcmp(backend, "nes") == 0 || strcmp(backend, "console") == 0 ||
	     strcmp(backend, "apple2") == 0 || strcmp(backend, "micro") == 0)) {
		int done = console_snapshot(verb, file, &spec, name);

		free(data);
		return done;
	}
	if (!spec.has_machine || !record_value(&spec, &spec.machine, "backend", backend,
	                                       sizeof backend) || strcmp(backend, "pc") != 0) {
		fprintf(stderr, "%s: a snapshot is of a pc machine's disks; a tree's is `hull commit`\n",
		        file);
		free(data);
		return 125;
	}
	wrong = pc_disks(file, &spec, &spec.machine, paths, &count, &left);
	free(data);
	if (wrong == NULL && count == 0u)
		wrong = "the machine has no disk";
	for (unsigned i = 0u; wrong == NULL && i < count; i++)
		if (!is_qcow2(paths[i])) {
			snprintf(why, sizeof why, "%s is not a qcow2, the format a snapshot is kept in: "
			         "`qemu-img convert -O qcow2` makes one", paths[i]);
			wrong = why;
		}
	if (wrong != NULL) {
		fprintf(stderr, "%s: %s\n", file, wrong);
		return 125;
	}
	if (strcmp(verb, "ls") == 0) {
		/* The names every disk holds, in the first one's order, with its
		 * date: a name one disk lacks is no snapshot of the machine. */
		if (snapshot_table(paths[0], table, sizeof table) != 0) {
			fprintf(stderr, "hull: snapshot: %s: %s\n", paths[0], table);
			return 1;
		}
		for (const char *line = table; *line != '\0';) {
			const char *end = strchr(line, '\n');
			size_t      n = end != NULL ? (size_t)(end - line) : strlen(line);
			char        id[32];
			char        tag[128];
			int         everywhere = 1;
			char        row[512];

			snprintf(row, sizeof row, "%.*s", (int)(n < sizeof row ? n : sizeof row - 1u), line);
			line += n + (end != NULL);
			if (sscanf(row, "%31s %127s", id, tag) != 2 || !isdigit((unsigned char)id[0]) ||
			    !snapshot_in(table, tag, when, sizeof when))
				continue;
			for (unsigned i = 1u; i < count && everywhere; i++) {
				static char other[16384];

				everywhere = snapshot_table(paths[i], other, sizeof other) == 0 &&
				             snapshot_in(other, tag, row, sizeof row);
			}
			if (everywhere)
				printf("%s\t%s\n", tag, when);
		}
		return 0;
	}
	/* Each disk looked at first: restore and delete need the name on all
	 * of them, take on none. */
	for (unsigned i = 0u; i < count; i++) {
		int held;

		if (snapshot_table(paths[i], table, sizeof table) != 0) {
			table[strcspn(table, "\n")] = '\0';
			fprintf(stderr, "hull: snapshot: %s: %s\n", paths[i], table);
			return 1;
		}
		held = snapshot_held(table, name, when, sizeof when, i == 0u ? &memory : NULL);
		if (strcmp(verb, "take") == 0 && held) {
			fprintf(stderr, "hull: snapshot: the machine has a snapshot %s already\n", name);
			return 1;
		}
		if (strcmp(verb, "take") != 0 && !held) {
			fprintf(stderr, "hull: snapshot: %s holds no snapshot %s\n", paths[i], name);
			return 1;
		}
	}
	if (strcmp(verb, "take") == 0) {
		unsigned made = 0u;

		while (made < count && snapshot_verb("-c", name, paths[made], why, sizeof why) == 0)
			made++;
		if (made == count)
			status = 0;
		else
			while (made-- > 0u)
				snapshot_verb("-d", name, paths[made], when, sizeof when);
	} else {
		const char *flag = strcmp(verb, "restore") == 0 ? "-a" : "-d";
		unsigned    done = 0u;

		while (done < count && snapshot_verb(flag, name, paths[done], why, sizeof why) == 0)
			done++;
		status = done == count ? 0 : 1;
		/* A disk past the first that failed leaves the machine's disks
		 * at two points: said, naming the ones done. */
		if (status != 0 && done > 0u)
			fprintf(stderr, "hull: snapshot: %u of %u disks %s before the failure\n", done,
			        count, strcmp(verb, "restore") == 0 ? "restored" : "lost it");
	}
	if (status != 0) {
		fprintf(stderr, "hull: snapshot: %s\n", why);
		return 1;
	}
	/* A saved state beside the snapshot restored would undo it at the
	 * next start, -loadvm putting its own disks back: discarded, as
	 * VirtualBox's restore discards a saved state. */
	if (strcmp(verb, "restore") == 0 && strcmp(name, "hull-saved") != 0 &&
	    snapshot_table(paths[0], table, sizeof table) == 0 &&
	    snapshot_in(table, "hull-saved", when, sizeof when)) {
		for (unsigned i = 0u; i < count; i++)
			snapshot_verb("-d", "hull-saved", paths[i], why, sizeof why);
		fprintf(stderr, "hull: snapshot: its saved state is discarded, the machine now as %s "
		        "had it\n", name);
	}
	/* One taken of a running machine holds its memory, which only the
	 * running machine takes back: on a stopped one the disks are as they
	 * were mid-run, as after a power cut. */
	if (strcmp(verb, "restore") == 0 && memory)
		fprintf(stderr, "hull: snapshot: %s was taken of the machine running; its disks are "
		        "back as they were then, and it boots from them as after a power cut. "
		        "Restored on the running machine, `hull snapshot restore ID %s`, it carries on "
		        "where it was\n", name, name);
	return 0;
}

/* A list beside a tree on disk of what the tree cannot say, `modes`'s or
 * `devices`'s lines as `hull media import` writes them, into `*nodes`. 0,
 * or -1 with `why`. */
static int read_nodes(const char *path, int devices, hull_node **nodes, size_t *count, char *why,
                      size_t cap)
{
	FILE  *file = fopen(path, "re");
	char   line[4400];
	size_t number = 0u;

	if (file == NULL) {
		snprintf(why, cap, "%.4000s: %s", path, strerror(errno));
		return -1;
	}
	while (fgets(line, sizeof line, file) != NULL) {
		hull_node  node = { 0 };
		hull_node *grown;
		char       kind = 'f';
		int        at = 0;

		number++;
		line[strcspn(line, "\n")] = '\0';
		if ((devices ? sscanf(line, "%c %u:%u %o %n", &kind, &node.major, &node.minor,
		                      &node.mode, &at) != 4 || strchr("cbps", kind) == NULL :
		               sscanf(line, "%o %n", &node.mode, &at) != 1) ||
		    at == 0 || line[at] == '\0' || node.mode > 07777u) {
			snprintf(why, cap, "%.4000s: line %zu is not one of its list's", path, number);
			fclose(file);
			return -1;
		}
		if (kind == 's')
			continue;   /* a socket is its program's to make */
		node.mode |= kind == 'c' ? S_IFCHR : kind == 'b' ? S_IFBLK : kind == 'p' ? S_IFIFO : 0u;
		grown = (*count & 63u) == 0u ? realloc(*nodes, (*count + 64u) * sizeof *grown) : *nodes;
		if (grown != NULL)
			*nodes = grown;
		if (grown == NULL || (node.path = strdup(line + at)) == NULL) {
			snprintf(why, cap, "out of memory");
			fclose(file);
			return -1;
		}
		(*nodes)[(*count)++] = node;
	}
	fclose(file);
	return 0;
}

/* A partition's directory `dir` committed with what its (owners ...),
 * (modes ...) and (devices ...) say of it, files beside `file`: its name
 * into `name`. 0, or -1 with `why`. */
static int recorded_tree(hull_store *store, hull_spec *spec, const hull_sexpr_form *part,
                         const char *file, const char *dir, char *name, size_t cap, char *why,
                         size_t why_cap)
{
	static const char *const keys[] = { "modes", "devices" };
	const char              *slash = strrchr(file, '/');
	int                      above = slash != NULL ? (int)(slash - file + 1) : 0;
	char                     text[3000];
	char                     path[4400];
	char                     provenance[200];
	char                    *data = NULL;
	hull_tree_owner         *listed = NULL;
	hull_owner              *owners = NULL;
	hull_node               *nodes = NULL;
	size_t                   owner_count = 0u;
	size_t                   node_count = 0u;
	hull_commit_extra        extra = { 0 };
	hull_commit              made;
	const char              *reason;
	int                      result = -1;

	for (unsigned k = 0u; k < 2u; k++) {
		if (!disk_text(spec, part, keys[k], text, sizeof text))
			continue;
		snprintf(path, sizeof path, "%.*s%s", text[0] == '/' ? 0 : above, file, text);
		if (read_nodes(path, k == 1u, &nodes, &node_count, why, why_cap) != 0)
			goto done;
	}
	if (disk_text(spec, part, "owners", text, sizeof text)) {
		snprintf(path, sizeof path, "%.*s%s", text[0] == '/' ? 0 : above, file, text);
		if ((reason = hull_tree_owners_read(path, &data, &listed, &owner_count)) != NULL) {
			snprintf(why, why_cap, "%.4000s: %s", path, reason);
			goto done;
		}
		if ((owners = calloc(owner_count + 1u, sizeof *owners)) == NULL) {
			snprintf(why, why_cap, "out of memory");
			goto done;
		}
		for (size_t i = 0u; i < owner_count; i++) {   /* borrowed, freed with `data` */
			owners[i].path = (char *)listed[i].path;
			owners[i].uid = listed[i].uid;
			owners[i].gid = listed[i].gid;
			owners[i].capability = listed[i].capability_length != 0u ? listed[i].capability : NULL;
			owners[i].capability_length = listed[i].capability_length;
		}
	}
	if (owners == NULL && node_count == 0u) {
		result = tree_name(store, dir, name, cap, why, why_cap);
		goto done;
	}
	snprintf(provenance, sizeof provenance, "(10:provenance(7:builder%zu:%s))",
	         strlen(HULL_BUILDER), HULL_BUILDER);
	extra.provenance = (const uint8_t *)provenance;
	extra.provenance_length = strlen(provenance);
	extra.owners = owners;
	extra.owner_count = owner_count;
	extra.nodes = nodes;
	extra.node_count = node_count;
	if (hull_store_commit(store, dir, host_arch(), NULL, &extra, &made, why, why_cap) == 0) {
		snprintf(name, cap, "sha256:%s", made.manifest);
		result = 0;
	}
done:
	for (size_t i = 0u; i < node_count; i++)
		free(nodes[i].path);
	free(nodes);
	free(owners);
	free(listed);
	free(data);
	return result;
}

/* A partition's (subtree DIR) and (without PATH ...): its tree, `p->ref`,
 * made the part they leave, which is how one tree fills two partitions,
 * its /boot on its own and the rest beside it. 0, or an exit status, said. */
static int partition_part(hull_spec *spec, const hull_sexpr_form *part,
                          hull_disk_partition *p)
{
	hull_sexpr_form entry;
	hull_sexpr_form value;
	hull_store      store;
	char            under[4096] = "";
	char          **without = NULL;
	size_t          count = 0u;
	size_t          kept = 0u;
	char            hex[65];
	char            why[4400] = "";
	int             status;

	disk_text(spec, part, "subtree", under, sizeof under);
	if (hull_spec_find(spec, part, "without", &entry) &&
	    hull_sexpr_child(&spec->doc, &entry, &value))
		while (hull_sexpr_next(&spec->doc, &value, &value))
			count++;
	if (under[0] == '\0' && count == 0u)
		return 0;
	if ((without = calloc(count + 1u, sizeof *without)) == NULL) {
		fprintf(stderr, "hull: disk: out of memory\n");
		return 1;
	}
	if (count != 0u && hull_sexpr_child(&spec->doc, &entry, &value))
		while (kept < count && hull_sexpr_next(&spec->doc, &value, &value) &&
		       (without[kept] = strndup((const char *)spec->doc.data + value.content,
		                                value.content_length)) != NULL)
			kept++;
	if (kept != count) {
		fprintf(stderr, "hull: disk: out of memory\n");
		status = 1;
	} else if ((status = open_store(&store, 1)) == 0) {
		if (hull_store_part(&store, p->ref, under, (const char *const *)without, hex, why,
		                    sizeof why) != 0) {
			fprintf(stderr, "hull: disk: %s\n", why);
			status = 1;
		} else {
			snprintf(p->ref, sizeof p->ref, "sha256:%s", hex);
		}
		hull_store_close(&store);
	}
	for (size_t i = 0u; i < kept; i++)
		free(without[i]);
	free(without);
	/* The tree's /boot: a loader that goes in /boot/extlinux goes in this
	 * partition's /extlinux. */
	{
		const char *name = under + strspn(under, "/");

		p->boot_tree = strcspn(name, "/") == 4u && strncmp(name, "boot", 4u) == 0 &&
		               name[4u + strspn(name + 4, "/")] == '\0';
	}
	return status;
}

/* `hull disk write FILE TARGET` (section 3.13): the file's (disk ...) to
 * TARGET, a drive at its own size or an image file at the described or
 * needed one, and read back. */
static int disk_write(const char *file, const char *target)
{
	static hull_disk disk;
	hull_spec        spec;
	hull_spec_error  error;
	hull_sexpr_form  partitions;
	hull_sexpr_form  part;
	hull_disk_report report;
	hull_store       store;
	uint8_t         *data;
	size_t           length;
	char             text[3000];
	char             why[4400] = "";
	int              more;
	int              status;
	const char      *slash = strrchr(file, '/');
	int              dir_length = slash != NULL ? (int)(slash - file + 1) : 0;

	if ((data = spec_text(file, &length)) == NULL)
		return 125;
	if (hull_spec_open(&spec, data, length, &error) != HULL_SPEC_OK) {
		fprintf(stderr, "%s:%u:%u: %s%s%s\n", file, error.line, error.column, error.path,
		        error.path[0] != '\0' ? ": " : "", error.reason);
		free(data);
		return 125;
	}
	if (!spec.has_disk) {
		fprintf(stderr, "%s: there is no (disk ...) in it\n", file);
		free(data);
		return 125;
	}
	memset(&disk, 0, sizeof disk);
	disk_text(&spec, &spec.disk, "label", text, sizeof text);
	disk.gpt = strcmp(text, "gpt") == 0;
	if (disk_text(&spec, &spec.disk, "size", text, sizeof text))
		disk.bytes = spec_bytes(text);
	if (disk_text(&spec, &spec.disk, "boot", text, sizeof text))
		snprintf(disk.boot, sizeof disk.boot, "%.*s%s", text[0] == '/' ? 0 : dir_length, file, text);
	more = hull_spec_find(&spec, &spec.disk, "partitions", &partitions) &&
	       hull_sexpr_child(&spec.doc, &partitions, &part);
	status = 0;
	for (more = more && hull_sexpr_next(&spec.doc, &part, &part); more && status == 0;
	     more = hull_sexpr_next(&spec.doc, &part, &part)) {
		static const char *const types[] = { "linux", "efi", "fat", "bios", "swap" };
		static const char *const systems[] = { "none", "ext2", "ext3", "ext4", "vfat",
		                                         "btrfs" };
		hull_disk_partition     *p;
		hull_sexpr_form          entry;
		hull_sexpr_form          head;
		hull_sexpr_form          value;

		if (disk.count == HULL_DISK_PARTITIONS) {
			fprintf(stderr, "%s: a disk has 16 partitions at most here\n", file);
			status = 125;
			break;
		}
		p = &disk.partition[disk.count++];
		disk_text(&spec, &part, "name", p->name, sizeof p->name);
		disk_text(&spec, &part, "size", text, sizeof text);
		p->bytes = strcmp(text, "rest") == 0 ? 0u : spec_bytes(text);
		p->type = HULL_DISK_LINUX;
		if (disk_text(&spec, &part, "type", text, sizeof text))
			for (unsigned k = 0u; k < 5u; k++)
				if (strcmp(text, types[k]) == 0)
					p->type = (hull_disk_type)k;
		disk_text(&spec, &part, "active", text, sizeof text);
		p->active = strcmp(text, "true") == 0;
		/* ext4 unless said, or vfat for a partition FAT is what it is. */
		p->fs = p->type == HULL_DISK_EFI || p->type == HULL_DISK_FAT ? HULL_DISK_VFAT :
		        p->type == HULL_DISK_BIOS || p->type == HULL_DISK_SWAP ? HULL_DISK_NONE :
		        HULL_DISK_EXT4;
		if (disk_text(&spec, &part, "filesystem", text, sizeof text))
			for (unsigned k = 0u; k < 6u; k++)
				if (strcmp(text, systems[k]) == 0)
					p->fs = (hull_disk_fs)k;
		/* -O's list, the features joined by commas. */
		if (hull_spec_find(&spec, &part, "features", &entry) &&
		    hull_sexpr_child(&spec.doc, &entry, &head))
			for (value = head; hull_sexpr_next(&spec.doc, &value, &value);) {
				size_t used = strlen(p->features);

				if (used + value.content_length + 2u > sizeof p->features)
					break;
				snprintf(p->features + used, sizeof p->features - used, "%s%.*s",
				         used != 0u ? "," : "", (int)value.content_length,
				         (const char *)spec.doc.data + value.content);
			}
		disk_text(&spec, &part, "volume", p->volume, sizeof p->volume);
		disk_text(&spec, &part, "compress", p->compress, sizeof p->compress);
		disk_text(&spec, &part, "loader", text, sizeof text);
		p->syslinux = strcmp(text, "syslinux") == 0;
		p->extlinux = strcmp(text, "extlinux") == 0;
		if (!disk_text(&spec, &part, "source", text, sizeof text)) {
			if (hull_spec_find(&spec, &part, "subtree", &entry) ||
			    hull_spec_find(&spec, &part, "without", &entry)) {
				fprintf(stderr, "%s: partition %u: (subtree ...) and (without ...) are of its "
				        "source, and it has none\n", file, disk.count);
				status = 125;
			}
			continue;
		}
		/* The tree that fills it, as a machine's source is named: a
		 * directory relative to the file, a tarball or a pack committed
		 * as a run commits one, or a stored ref as it is. */
		if (strncmp(text, "tar:", 4u) == 0) {
			if (tar_ref(file, &spec, &part, text + 4, p->ref, sizeof p->ref) != 0)
				status = 125;
		} else if (strncmp(text, "pack:", 5u) == 0) {
			if (pack_ref(file, text + 5, p->ref, sizeof p->ref) != 0)
				status = 125;
		} else if (strncmp(text, "image:", 6u) == 0) {
			fprintf(stderr, "%s: partition %u: a partition is filled from a tree, and an image "
			        "is none\n", file, disk.count);
			status = 125;
		} else {
			char path[4400];

			if (strncmp(text, "dir:", 4u) == 0)
				snprintf(path, sizeof path, "%.*s%s", text[4] == '/' ? 0 : dir_length, file,
				         text + 4);
			else
				snprintf(path, sizeof path, "%s", text);
			if ((status = open_store(&store, 1)) == 0) {
				if (strncmp(text, "dir:", 4u) == 0 ?
				    recorded_tree(&store, &spec, &part, file, path, p->ref, sizeof p->ref, why,
				                  sizeof why) != 0 :
				    tree_name(&store, path, p->ref, sizeof p->ref, why, sizeof why) != 0) {
					fprintf(stderr, "hull: disk: %s\n", why);
					status = 1;
				}
				hull_store_close(&store);
			}
		}
		if (status == 0 && (status = partition_part(&spec, &part, p)) != 0)
			fprintf(stderr, "%s: partition %u: its tree is not divided so\n", file, disk.count);
	}
	free(data);
	if (status != 0)
		return status;
	if ((status = open_store(&store, 1)) != 0)
		return status;
	if (hull_disk_write(&store, &disk, target, &report, why, sizeof why) != 0) {
		hull_store_close(&store);
		fprintf(stderr, "hull: disk: %s\n", why);
		return 1;
	}
	hull_store_close(&store);
	printf("%s: %llu MiB, %s, read back as written\n", target,
	       (unsigned long long)(report.bytes >> 20), disk.gpt ? "gpt" : "dos");
	for (unsigned i = 0u; i < disk.count; i++)
		printf("  %u: %llu MiB at %llu MiB\n", i + 1u,
		       (unsigned long long)(report.length[i] >> 20),
		       (unsigned long long)(report.first[i] >> 20));
	if (report.note[0] != '\0')
		printf("note: %s\n", report.note);
	return 0;
}

/* FILE open for a command to write its output to: a file made anew beside
 * the one it is to be, which stays as it is until this one is whole, or, a
 * pipe or a device, itself, `part` then empty. -1 with `why`. */
static int output_open(const char *file, char *real, char *part, size_t cap, char *why, size_t why_cap)
{
	struct stat is;
	int         fd;

	part[0] = '\0';
	if (stat(file, &is) != 0 || S_ISREG(is.st_mode))
		return hull_file_beside(file, real, part, cap, why, why_cap);
	if ((fd = open(file, O_WRONLY | O_CLOEXEC)) < 0)
		snprintf(why, why_cap, "%s: %s", file, strerror(errno));
	return fd;
}

/* The file output_open() gave, `status` 0 where it was written whole, put in
 * its place, or removed: `status`, or -1 with `why`. */
static int output_close(int fd, int status, const char *file, const char *real, const char *part, char *why,
                        size_t why_cap)
{
	if (close(fd) != 0 && status == 0) {
		snprintf(why, why_cap, "%s: %s", file, strerror(errno));
		status = -1;
	}
	if (part[0] == '\0')
		return status;
	if (status == 0 && rename(part, real) != 0) {
		snprintf(why, why_cap, "%s: %s", file, strerror(errno));
		status = -1;
	}
	if (status != 0)
		unlink(part);
	return status;
}

/* `hull pack [--against BASE] SRC FILE` (section 3.13): the tree SRC is,
 * a directory -- committed first, its owners as a commit takes them -- or
 * a stored ref, as one file, its manifest's hash printed; against BASE,
 * named the same way, without the objects BASE names, for a store that
 * holds BASE already: what a new version moves to a host with the old. */
static int pack(const char *source, const char *against, const char *file)
{
	hull_store store;
	char       name[200];
	char       base[200];
	char       hex[65];
	char       why[4400] = "";
	char       real[PATH_MAX];
	char       part[PATH_MAX + 32];
	int        status;
	int        fd;

	if ((status = open_store(&store, 1)) != 0)
		return status;
	if (tree_name(&store, source, name, sizeof name, why, sizeof why) != 0 ||
	    (against != NULL && tree_name(&store, against, base, sizeof base, why, sizeof why) != 0)) {
		hull_store_close(&store);
		fprintf(stderr, "hull: pack: %s\n", why);
		return 1;
	}
	if ((fd = output_open(file, real, part, sizeof part, why, sizeof why)) < 0) {
		hull_store_close(&store);
		fprintf(stderr, "hull: pack: %s\n", why);
		return 1;
	}
	status = hull_store_pack(&store, name, against != NULL ? base : NULL, fd, hex, why, sizeof why);
	hull_store_close(&store);
	if (output_close(fd, status, file, real, part, why, sizeof why) != 0) {
		fprintf(stderr, "hull: pack: %s\n", why);
		return 1;
	}
	printf("%s sha256:%s\n", file, hex);
	return 0;
}

/* Where `hull export --tar` puts the layer: to a file or stdout as it
 * is, or through zstd where the file is named for it. */
typedef struct tar_out {
	int          fd;
	ZSTD_CCtx   *zstd;
	uint8_t      buffer[1u << 17];
	int          failed;
} tar_out;

static int tar_write(int fd, const uint8_t *data, size_t n)
{
	for (size_t done = 0u; done < n;) {
		ssize_t wrote = write(fd, data + done, n - done);

		if (wrote < 0 && errno == EINTR)
			continue;
		if (wrote <= 0)
			return -1;
		done += (size_t)wrote;
	}
	return 0;
}

/* `n` bytes of the tar on, compressed where it goes through zstd; at the
 * end, `end` set, the frame closed. 0, or -1. */
static int tar_put(tar_out *out, const uint8_t *data, size_t n, int end)
{
	ZSTD_inBuffer in = { data, n, 0u };

	if (out->zstd == NULL)
		return tar_write(out->fd, data, n);
	for (;;) {
		ZSTD_outBuffer to = { out->buffer, sizeof out->buffer, 0u };
		size_t        left = ZSTD_compressStream2(out->zstd, &to, &in,
		                                          end ? ZSTD_e_end : ZSTD_e_continue);

		if (ZSTD_isError(left) || tar_write(out->fd, out->buffer, to.pos) != 0)
			return -1;
		if (end ? left == 0u : in.pos == in.size)
			return 0;
	}
}

static int tar_sink(void *context, const uint8_t *data, size_t n)
{
	tar_out *out = context;

	if (tar_put(out, data, n, 0) != 0)
		out->failed = 1;
	return out->failed ? -1 : 0;
}

/* `hull export --tar SRC FILE` (section 3.13): the tree SRC is, a
 * directory -- committed first, as `hull pack` commits one -- or a stored
 * ref, as a tar anything reads, for someone without hull: the pack is
 * hull's own form, this the way out of it. Its owners, modes, links and
 * xattrs as the manifest holds them, every mtime 0; zstd-compressed where
 * FILE ends .zst or .tzst, level 9 as a pack is, and to stdout for `-`. */
static int export_tar(const char *source, const char *file)
{
	hull_store store;
	tar_out   *out;
	char       name[200];
	char       arch[64];
	char       why[4400] = "";
	char       real[PATH_MAX];
	char       part[PATH_MAX + 32];
	size_t     length = strlen(file);
	int        to_stdout = strcmp(file, "-") == 0;
	int        status;

	if ((out = calloc(1u, sizeof *out)) == NULL) {
		fprintf(stderr, "hull: export: out of memory\n");
		return 1;
	}
	if ((length > 4u && strcmp(file + length - 4u, ".zst") == 0) ||
	    (length > 5u && strcmp(file + length - 5u, ".tzst") == 0)) {
		if ((out->zstd = ZSTD_createCCtx()) == NULL ||
		    ZSTD_isError(ZSTD_CCtx_setParameter(out->zstd, ZSTD_c_compressionLevel, 9)) ||
		    ZSTD_isError(ZSTD_CCtx_setParameter(out->zstd, ZSTD_c_checksumFlag, 1))) {
			ZSTD_freeCCtx(out->zstd);
			free(out);
			fprintf(stderr, "hull: export: zstd could not be set up\n");
			return 1;
		}
	}
	if ((status = open_store(&store, 1)) != 0) {
		ZSTD_freeCCtx(out->zstd);
		free(out);
		return status;
	}
	if (tree_name(&store, source, name, sizeof name, why, sizeof why) != 0) {
		hull_store_close(&store);
		ZSTD_freeCCtx(out->zstd);
		free(out);
		fprintf(stderr, "hull: export: %s\n", why);
		return 1;
	}
	out->fd = to_stdout ? 1 : output_open(file, real, part, sizeof part, why, sizeof why);
	if (out->fd < 0) {
		hull_store_close(&store);
		ZSTD_freeCCtx(out->zstd);
		free(out);
		fprintf(stderr, "hull: export: %s\n", why);
		return 1;
	}
	status = hull_store_layer(&store, name, tar_sink, out, arch, why, sizeof why);
	hull_store_close(&store);
	if (status == 0 && tar_put(out, NULL, 0u, 1) != 0)
		status = -1;
	if (status != 0 && why[0] == '\0')
		snprintf(why, sizeof why, "%s: %s", file, out->failed ? strerror(errno) : "not written");
	if (!to_stdout)
		status = output_close(out->fd, status, file, real, part, why, sizeof why);
	ZSTD_freeCCtx(out->zstd);
	free(out);
	if (status != 0) {
		fprintf(stderr, "hull: export: %s\n", why);
		return 1;
	}
	return 0;
}

/* `hull unpack FILE DIR`: the pack into the store, as pack/ and its
 * manifest's hash's first 32 hex digits, every object and the manifest
 * checked, then materialized into DIR. */
static int unpack(const char *file, const char *dir)
{
	hull_store store;
	char       ref[64];
	char       hex[65];
	char       why[4400] = "";
	uint64_t   skipped = 0u;
	int        held;
	int        status;
	int        fd = strcmp(file, "-") == 0 ? 0 : open(file, O_RDONLY | O_CLOEXEC);

	if (fd < 0) {
		fprintf(stderr, "hull: unpack: %s: %s\n", file, strerror(errno));
		return 1;
	}
	if ((status = open_store(&store, 1)) != 0) {
		if (fd > 0)
			close(fd);
		return status;
	}
	/* Held to the tag, which is the first ref a gc keeps the tree by. */
	held = hull_store_hold(&store, why, sizeof why);
	status = held < 0 ? -1 : hull_store_unpack(&store, fd, NULL, hex, why, sizeof why);
	if (fd > 0)
		close(fd);
	if (status == 0) {
		char given[80];

		snprintf(ref, sizeof ref, "pack/%.32s", hex);
		snprintf(given, sizeof given, "sha256:%s", hex);
		status = hull_store_tag(&store, given, ref, hex, why, sizeof why);
	}
	if (status == 0)
		status = hull_store_materialize(&store, ref, dir, &skipped, why, sizeof why);
	if (held >= 0)
		close(held);
	hull_store_close(&store);
	if (status != 0) {
		fprintf(stderr, "hull: unpack: %s\n", why);
		return 1;
	}
	printf("%s sha256:%s\n", ref, hex);
	return 0;
}

static int materialize(const char *ref, const char *dir)
{
	hull_store store;
	uint64_t   skipped = 0u;
	char       why[4400] = "";
	int        status;

	if ((status = open_store(&store, 0)) != 0) {
		if (status == 1)
			fprintf(stderr, "hull: materialize: there is no store, so no %s\n", ref);
		return 1;
	}
	status = hull_store_materialize(&store, ref, dir, &skipped, why, sizeof why);
	hull_store_close(&store);
	if (status != 0) {
		fprintf(stderr, "hull: materialize: %s\n", why);
		return 1;
	}
	if (skipped != 0u)
		fprintf(stderr, "hull: materialize: %llu kept as the user could, as said\n",
		        (unsigned long long)skipped);
	return 0;
}

static void print_ref(void *context, const char *ref, const char *manifest)
{
	(void)context;
	printf("%-40s sha256:%s\n", ref, manifest);
}

static int images(void)
{
	hull_store store;
	char       why[256] = "";
	int        status;

	printf("%-40s %s\n", "REF", "MANIFEST");
	if ((status = open_store(&store, 0)) != 0)
		return status == 1 ? 0 : status;
	if ((status = hull_store_list(&store, print_ref, NULL, why, sizeof why)) != 0)
		fprintf(stderr, "hull: images: %s\n", why);
	hull_store_close(&store);
	return status == 0 ? 0 : 2;
}

/* An image from its registry into the store, as `ref`, or as the image's
 * own name, so that a machine whose source is that name runs it. */
/* `arch` is the platform an index is narrowed to, the host's where NULL:
 * another's tree runs on chroot translated, taking its arch from the
 * manifest (section 4.4). */
static int pull(const char *name, const char *ref, const char *arch, int objects)
{
	hull_store  store;
	hull_commit made;
	char        why[4400] = "";
	int         status;

	if (arch == NULL)
		arch = host_arch();
	if (arch == NULL) {
		fprintf(stderr, "hull: pull: the host's arch could not be read\n");
		return 1;
	}
	if ((status = open_store(&store, 1)) != 0)
		return status;
	/* Object by object where the tree was published so: only those the
	 * store lacks are fetched; else the image, as without. */
	if (objects) {
		char     hex[65];
		unsigned fetched;
		unsigned total;

		status = hull_pull_objects(&store, name, ref, hex, &fetched, &total, why, sizeof why);
		if (status == 0) {
			hull_store_close(&store);
			printf("%s sha256:%s\n", ref, hex);
			fprintf(stderr, "hull: pull: %u of %u blobs fetched, from %s%s\n", fetched, total,
			        name, HULL_OBJECTS_SUFFIX);
			return 0;
		}
		if (status < 0) {
			hull_store_close(&store);
			fprintf(stderr, "hull: pull: %s\n", why);
			return 1;
		}
		fprintf(stderr, "hull: pull: %s has no %s%s, so the image is pulled\n", name, name,
		        HULL_OBJECTS_SUFFIX);
	}
	status = hull_pull(&store, name, ref, arch, HULL_BUILDER, &made, why, sizeof why);
	hull_store_close(&store);
	if (status != 0) {
		fprintf(stderr, "hull: pull: %s\n", why);
		return 1;
	}
	printf("%s sha256:%s\n", ref, made.manifest);
	fprintf(stderr, "hull: %llu entries, %llu objects, %llu new, %llu bytes%s\n",
	        (unsigned long long)made.entries, (unsigned long long)made.objects,
	        (unsigned long long)made.new_objects, (unsigned long long)made.total_size,
	        made.skipped != 0u ? "; some were left out, as said" : "");
	return 0;
}

/* `hull load FILE [REF]`: an image saved to a file, with no registry. */
static int load(const char *path, const char *ref)
{
	hull_store  store;
	hull_commit made;
	char        why[4400] = "";
	char        name[512];
	const char *arch = host_arch();
	int         status;

	if (arch == NULL) {
		fprintf(stderr, "hull: load: the host's arch could not be read\n");
		return 1;
	}
	if ((status = open_store(&store, 1)) != 0)
		return status;
	status = hull_load(&store, path, ref, arch, HULL_BUILDER, &made, name, sizeof name, why,
	                   sizeof why);
	hull_store_close(&store);
	if (status != 0) {
		fprintf(stderr, "hull: load: %s\n", why);
		return 1;
	}
	printf("%s sha256:%s\n", name, made.manifest);
	return 0;
}

/* A stored tree to its registry, as a single-layer image, and with
 * `objects` object by object beside it. */
static int push(const char *name, const char *image, int objects)
{
	hull_store store;
	char       digest[80];
	char       why[4400] = "";
	int        status;

	if ((status = open_store(&store, 0)) != 0) {
		if (status == 1)
			fprintf(stderr, "hull: push: there is no store, so no %s\n", name);
		return 1;
	}
	status = hull_push(&store, name, image, digest, why, sizeof why);
	/* And its objects, beside the image, under TAG.hull (Appendix C). */
	if (status == 0 && objects) {
		unsigned sent;
		unsigned total;

		status = hull_push_objects(&store, name, image, &sent, &total, why, sizeof why);
		if (status == 0)
			fprintf(stderr, "hull: push: %u of %u blobs sent, under %s%s\n", sent, total,
			        image, HULL_OBJECTS_SUFFIX);
	}
	hull_store_close(&store);
	if (status != 0) {
		fprintf(stderr, "hull: push: %s\n", why);
		return 1;
	}
	printf("%s %s\n", image, digest);
	return 0;
}

static int tag(const char *from, const char *ref)
{
	hull_store store;
	char       hex[65];
	char       why[4400] = "";
	int        status;

	if ((status = open_store(&store, 0)) != 0) {
		if (status == 1)
			fprintf(stderr, "hull: tag: there is no store, so no %s\n", from);
		return 1;
	}
	status = hull_store_tag(&store, from, ref, hex, why, sizeof why);
	hull_store_close(&store);
	if (status != 0) {
		fprintf(stderr, "hull: tag: %s\n", why);
		return 1;
	}
	printf("%s sha256:%s\n", ref, hex);
	return 0;
}

static int untag(const char *ref)
{
	hull_store store;
	char       why[4400] = "";
	int        status;

	if ((status = open_store(&store, 0)) != 0) {
		if (status == 1)
			fprintf(stderr, "hull: tag: there is no store, so no %s\n", ref);
		return 1;
	}
	status = hull_store_untag(&store, ref, why, sizeof why);
	hull_store_close(&store);
	if (status != 0) {
		fprintf(stderr, "hull: tag: %s\n", why);
		return 1;
	}
	return 0;
}

/* `hull inspect FILE`: a pack said as text (goal 1), its header, index
 * and readable manifest, read from FILE or stdin as `-`, nothing stored. */
static int inspect(const char *file)
{
	char why[4400] = "";
	int  fd = strcmp(file, "-") == 0 ? 0 : open(file, O_RDONLY | O_CLOEXEC);
	int  status;

	if (fd < 0) {
		fprintf(stderr, "hull: inspect: %s: %s\n", file, strerror(errno));
		return 1;
	}
	status = hull_pack_inspect(fd, stdout, why, sizeof why);
	if (fd != 0)
		close(fd);
	if (status != 0) {
		fprintf(stderr, "hull: inspect: %s: %s\n", file, why);
		return 1;
	}
	return 0;
}

static int show_manifest(const char *name)
{
	hull_store store;
	char       why[4400] = "";
	int        status;

	if ((status = open_store(&store, 0)) != 0) {
		if (status == 1)
			fprintf(stderr, "hull: manifest: there is no store, so no %s\n", name);
		return 1;
	}
	status = hull_store_show(&store, name, stdout, why, sizeof why);
	hull_store_close(&store);
	if (status != 0) {
		fprintf(stderr, "hull: manifest: %s\n", why);
		return 1;
	}
	return 0;
}

/* `hull manifest composefs REF FILE`: the tree REF names as a composefs
 * EROFS image in FILE (section 3.2), made new, for an overlay over the
 * store's objects to serve. */
static int composefs_manifest(const char *name, const char *file)
{
	hull_store store;
	char       why[4400] = "";
	int        status;
	int        fd;

	if ((status = open_store(&store, 0)) != 0) {
		if (status == 1)
			fprintf(stderr, "hull: manifest: there is no store, so no %s\n", name);
		return 1;
	}
	if ((fd = open(file, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644)) < 0) {
		fprintf(stderr, "hull: manifest: %s: %s\n", file, strerror(errno));
		hull_store_close(&store);
		return 1;
	}
	status = hull_store_composefs(&store, name, fd, why, sizeof why);
	hull_store_close(&store);
	if (close(fd) != 0 && status == 0)
		snprintf(why, sizeof why, "%s: %s", file, strerror(errno)), status = -1;
	if (status != 0) {
		unlink(file);
		fprintf(stderr, "hull: manifest: %s\n", why);
		return 1;
	}
	return 0;
}

/* `hull manifest compile [REF]`: a readable manifest view on stdin, made
 * canonical and stored (its sha256 printed), tagged REF where one is given.
 * The view's way back: `hull manifest show X | edit | hull manifest compile
 * Y`. Compiling an unedited view reproduces X's bytes, so its name. */
static int compile_manifest(const char *ref)
{
	hull_store store;
	char       why[4400] = "";
	char       hex[65];
	uint8_t   *view = NULL;
	size_t     length = 0u;
	size_t     cap = 0u;
	int        status;

	for (;;) {
		ssize_t n;

		if (length == cap) {
			uint8_t *grown;

			if (cap >= (64u << 20)) {
				fprintf(stderr, "hull: manifest: the view on stdin is too large\n");
				free(view);
				return 2;
			}
			cap = cap == 0u ? 65536u : cap * 2u;
			if ((grown = realloc(view, cap)) == NULL) {
				free(view);
				fprintf(stderr, "hull: out of memory\n");
				return 2;
			}
			view = grown;
		}
		n = read(0, view + length, cap - length);
		if (n < 0) {
			fprintf(stderr, "hull: stdin: %s\n", strerror(errno));
			free(view);
			return 2;
		}
		if (n == 0)
			break;
		length += (size_t)n;
	}
	if (open_store(&store, 1) != 0) {
		fprintf(stderr, "hull: manifest: the store could not be opened\n");
		free(view);
		return 1;
	}
	status = hull_store_compile(&store, view, length, ref, hex, why, sizeof why);
	hull_store_close(&store);
	free(view);
	if (status != 0) {
		fprintf(stderr, "hull: %s\n", why);
		return 1;
	}
	printf("sha256:%s\n", hex);
	if (ref != NULL)
		printf("%s\n", ref);
	return 0;
}

/* A path on a line of its own: a backslash, and a byte below a space or
 * DEL, as \ and three octal digits, so a newline in a name cannot start
 * a line of its own. */
static void put_path(const char *path)
{
	for (const unsigned char *p = (const unsigned char *)path; *p != '\0'; p++) {
		if (*p == '\\' || *p < 0x20u || *p == 0x7fu)
			printf("\\%03o", *p);
		else
			putchar(*p);
	}
}

static void print_change(void *context, char change, const char *path, const char *what)
{
	(void)context;
	if (path == NULL) {
		printf("%s\n", what);
		return;
	}
	printf("%c ", change);
	put_path(path);
	printf("%s%s\n", what[0] != '\0' ? ": " : "", what);
}

/* diff(1)'s statuses: 0 the same, 1 different, 2 trouble. */
static int diff(const char *from, const char *to)
{
	hull_store store;
	char       why[4400] = "";
	int        status;

	if ((status = open_store(&store, 0)) != 0) {
		if (status == 1)
			fprintf(stderr, "hull: diff: there is no store, so no %s\n", from);
		return 2;
	}
	status = hull_store_diff(&store, from, to, print_change, NULL, why, sizeof why);
	hull_store_close(&store);
	if (status < 0) {
		fprintf(stderr, "hull: diff: %s\n", why);
		return 2;
	}
	return status;
}

/* What the engines keep that nothing wants, through the core, and what
 * no ref reaches in the store, if there is one. */
static int collect(void)
{
	hull_store store;
	hull_wire  wire;
	uint64_t   manifests = 0u;
	uint64_t   objects = 0u;
	uint64_t   checkouts = 0u;
	char       why[4400] = "";
	int        status;
	int        result = 0;

	if ((status = open_store(&store, 0)) == 2) {
		result = 1;
	} else if (status == 0) {
		if (hull_store_gc(&store, &manifests, &objects, &checkouts, why, sizeof why) != 0) {
			fprintf(stderr, "hull: gc: the store: %s\n", why);
			result = 1;
		} else {
			printf("store: removed %llu manifests, %llu objects and %llu checkouts no ref "
			       "reaches\n", (unsigned long long)manifests, (unsigned long long)objects,
			       (unsigned long long)checkouts);
		}
		hull_store_close(&store);
	}
	{
		unsigned appliances = 0u;

		if (hull_vmconf_gc(&appliances, why, sizeof why) != 0) {
			fprintf(stderr, "hull: gc: the appliances unpacked: %s\n", why);
			result = 1;
		} else if (appliances != 0u) {
			printf("cache: removed %u unpacked appliance%s whose .ova is gone or changed\n",
			       appliances, appliances == 1u ? "" : "s");
		}
	}
	if (connect_core(&wire, 1) != 0)
		return 2;
	send_request(&wire, "(2:gc", 1u, NULL, NULL);
	status = follow(&wire, 1u, NULL);
	hull_wire_close(&wire);
	return status == 125 || result != 0 ? 1 : 0;
}

/* --- exec -------------------------------------------------------------- */

/* What `hull exec` forwards, by the names the protocol uses. */
static const struct {
	int         number;
	const char *name;
} forwarded[] = {
	{ SIGHUP, "HUP" }, { SIGINT, "INT" }, { SIGQUIT, "QUIT" }, { SIGTERM, "TERM" },
	{ SIGUSR1, "USR1" }, { SIGUSR2, "USR2" },
};

static volatile sig_atomic_t arrived[sizeof forwarded / sizeof forwarded[0]];
static volatile sig_atomic_t resized;

static void note_signal(int signal)
{
	if (signal == SIGWINCH)
		resized = 1;
	for (unsigned i = 0u; i < sizeof forwarded / sizeof forwarded[0]; i++)
		if (forwarded[i].number == signal)
			arrived[i] = 1;
}

/* The terminal as it was before raw mode, put back on every way out. */
static struct termios saved_terminal;
static int            terminal_raw;

static void restore_terminal(void)
{
	if (terminal_raw)
		tcsetattr(0, TCSAFLUSH, &saved_terminal);
	terminal_raw = 0;
}

static void make_terminal_raw(void)
{
	struct termios raw;

	if (tcgetattr(0, &saved_terminal) != 0)
		return;
	raw = saved_terminal;
	cfmakeraw(&raw);
	if (tcsetattr(0, TCSAFLUSH, &raw) == 0)
		terminal_raw = 1;
}

/* `(4:cols..)(4:rows..)`: this terminal's size, or 80 by 24 where it
 * does not say. */
static void add_window(hull_msg *m)
{
	struct winsize size;

	if (ioctl(0, TIOCGWINSZ, &size) != 0 || size.ws_col == 0 || size.ws_row == 0) {
		size.ws_col = 80;
		size.ws_row = 24;
	}
	hull_msg_raw(m, "(4:cols");
	hull_msg_number(m, size.ws_col);
	hull_msg_raw(m, ")(4:rows");
	hull_msg_number(m, size.ws_row);
	hull_msg_raw(m, ")");
}

static void send_winch(int fd)
{
	hull_msg m = { 0 };

	hull_msg_raw(&m, "(5:winch(2:ch1:1)");
	add_window(&m);
	hull_msg_raw(&m, ")");
	hull_wire_send(fd, &m);
	hull_msg_free(&m);
}

/* What an engine says of a machine whose console is not there yet, and how
 * often it is asked again, four times a second: two minutes. */
#define EARLY       "the machine's media are still being made"
#define EARLY_LIMIT 480u

/* `hull exec [-t] ID [--] CMD [ARG...]`: the command's output written out,
 * this process's stdin its input, and its status this process's. The
 * signals above are the command's rather than this process's: each is
 * forwarded, and the command decides. With -t it runs on a terminal of
 * its own, this one is raw while it does, and its size follows this
 * one's. */
static int exec_in(const char *id, char **argv, int argc, int tty, unsigned port)
{
	hull_wire        wire;
	hull_msg         request = { 0 };
	struct sigaction action;
	sigset_t         held;
	sigset_t         waiting;
	int              input_open = 1;
	size_t           credit = 0u;  /* stdin the core will take now */
	int              started = 0;
	int              early = 0;        /* refused as too early: ask again */
	unsigned         asked_again = 0u;
	int              result = 125;
	int              status;
	/* A console on a terminal has no end of its own -- its machine's
	 * serial port runs as long as the machine -- and every key goes to it,
	 * Ctrl-C included: Ctrl-] leaves it, as telnet's escape and `hull
	 * line`'s do. */
	const int        leaves = tty && argv != NULL && argc >= 1 && strcmp(argv[0], "console") == 0;

	if (tty && !isatty(0)) {
		fprintf(stderr, "hull: -t needs a terminal on stdin\n");
		return 125;
	}
	if ((status = connect_core(&wire, 0)) != 0) {
		if (status == 1)
			fprintf(stderr, "hull: no core is running, so no machine is\n");
		return 125;
	}
	if (port > 0u) {
		hull_msg_raw(&request, "(4:dial");
		hull_msg_channel(&request, 1u);
		hull_msg_raw(&request, "(7:machine");
		hull_msg_text(&request, id);
		hull_msg_raw(&request, ")(4:port");
		hull_msg_number(&request, (long long)port);
		hull_msg_raw(&request, "))");
	} else {
		/* No argv is (tree true): the machine's root as a tar on the
		 * output, for commit_machine. */
		if (argv == NULL) {
			hull_msg_raw(&request, "(4:exec(4:tree4:true)");
		} else {
			hull_msg_raw(&request, "(4:exec(4:argv");
			for (int i = 0; i < argc; i++)
				hull_msg_text(&request, argv[i]);
			hull_msg_raw(&request, ")");
		}
		hull_msg_channel(&request, 1u);
		hull_msg_raw(&request, "(7:machine");
		hull_msg_text(&request, id);
		hull_msg_raw(&request, ")(3:tty");
		if (tty)
			add_window(&request);
		else
			hull_msg_raw(&request, "5:false");
		hull_msg_raw(&request, "))");
	}

	/* Held outside ppoll(), so that none arrives between the look at
	 * what has and the wait. */
	sigemptyset(&held);
	memset(&action, 0, sizeof action);
	action.sa_handler = note_signal;
	for (unsigned i = 0u; i < sizeof forwarded / sizeof forwarded[0]; i++) {
		sigaddset(&held, forwarded[i].number);
		sigaction(forwarded[i].number, &action, NULL);
	}
	if (tty) {
		sigaddset(&held, SIGWINCH);
		sigaction(SIGWINCH, &action, NULL);
	}
	sigprocmask(SIG_BLOCK, &held, &waiting);

	if (hull_wire_send(wire.fd, &request) != 0) {
		hull_msg_free(&request);
		hull_wire_close(&wire);
		return 125;
	}
	if (leaves)
		fprintf(stderr, "hull: %s's console; Ctrl-] leaves it\n", id);
	if (tty)
		make_terminal_raw();
	for (;;) {
		const struct timespec again = { 0, 250000000L };
		struct pollfd    fds[2] = { { wire.fd, POLLIN, 0 }, { 0, POLLIN, 0 } };
		hull_sexpr_doc   body;
		hull_wire_status status;
		int              ended = 0;
		size_t           taken = 0u;  /* output written out, for credit */

		for (unsigned i = 0u; i < sizeof forwarded / sizeof forwarded[0]; i++) {
			hull_msg m = { 0 };

			if (!arrived[i])
				continue;
			arrived[i] = 0;
			if (asked_again > 0u && !started) {
				result = 128 + forwarded[i].number;
				goto left;
			}
			hull_msg_raw(&m, "(6:signal(2:ch1:1)(6:signal");
			hull_msg_text(&m, forwarded[i].name);
			hull_msg_raw(&m, "))");
			hull_wire_send(wire.fd, &m);
			hull_msg_free(&m);
		}
		if (resized) {
			resized = 0;
			send_winch(wire.fd);
		}
		/* stdin is read only while the core will take it, so a command
		 * that does not read holds its frontend back, as a pipe would. */
		if (ppoll(fds, input_open && credit > 0u ? 2u : 1u, early ? &again : NULL, &waiting) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (early && fds[0].revents == 0) {
			early = 0;
			if (hull_wire_send(wire.fd, &request) != 0)
				break;
		}
		if (input_open && credit > 0u && fds[1].revents != 0) {
			uint8_t  chunk[16384];
			ssize_t  n = read(0, chunk, credit < sizeof chunk ? credit : sizeof chunk);
			hull_msg m = { 0 };

			if (n < 0 && errno == EINTR)
				continue;
			/* Left, its machine running on: nothing of the escape sent. */
			if (leaves && n > 0 && memchr(chunk, 0x1d, (size_t)n) != NULL) {
				result = 0;
				break;
			}
			if (n > 0) {
				credit -= (size_t)n;
				hull_msg_raw(&m, "(4:data(3:buf");
				hull_msg_atom(&m, chunk, (size_t)n);
				hull_msg_raw(&m, ")(2:ch1:1)(2:fd1:0))");
			} else {
				hull_msg_raw(&m, "(3:eof(2:ch1:1))");
				input_open = 0;
			}
			hull_wire_send(wire.fd, &m);
			hull_msg_free(&m);
		}
		if (fds[0].revents == 0)
			continue;
		status = hull_wire_fill(&wire);
		if (status == HULL_WIRE_CLOSED || status == HULL_WIRE_BROKEN) {
			restore_terminal();
			fprintf(stderr, "hull: the core went away\n");
			break;
		}
		while (!ended && (status = hull_wire_next(&wire, &body)) == HULL_WIRE_OK) {
			hull_sexpr_form value;
			long long       code = 0;
			long long       sig  = 0;

			if (hull_msg_is(&body, "data")) {
				hull_sexpr_form buf;
				hull_sexpr_form fd;

				if (hull_msg_find(&body, "buf", &buf) && hull_msg_find(&body, "fd", &fd)) {
					write_all(hull_sexpr_is(&body, &fd, "2") ? 2 : 1, body.data + buf.content,
					          buf.content_length);
					taken += buf.content_length;
				}
			} else if (hull_msg_is(&body, "credit")) {
				long long bytes = 0;

				if (hull_msg_find(&body, "bytes", &value) && hull_msg_long(&body, &value, &bytes) &&
				    bytes > 0)
					credit += (size_t)bytes;
			} else if (hull_msg_is(&body, "exited")) {
				if (hull_msg_find(&body, "code", &value))
					hull_msg_long(&body, &value, &code);
				if (hull_msg_find(&body, "signal", &value))
					hull_msg_long(&body, &value, &sig);
				result = sig != 0 ? 128 + (int)sig : (int)code;
				ended  = 1;
			} else if (hull_msg_is(&body, "error")) {
				char reason[512] = "an error";

				if (hull_msg_find(&body, "reason", &value))
					hull_msg_string(&body, &value, reason, sizeof reason);
				/* Asked of a machine started a moment ago: its console
				 * is a moment away, and is asked for again. The terminal
				 * is the user's meanwhile, whose Ctrl-C ends the wait. */
				if (!started && asked_again < EARLY_LIMIT && strcmp(reason, EARLY) == 0) {
					if (asked_again++ == 0u)
						restore_terminal();
					early = 1;
					continue;
				}
				/* Once it has started, what is refused is a resize or a
				 * signal, and the command runs on. */
				if (!started) {
					restore_terminal();
					ended = 1;
				}
				/* A connection the far side closed first is no error of
				 * ssh's: its last bytes crossing that close is how a login
				 * ends, and a ProxyCommand's stderr is the user's screen. */
				if (port == 0u || !started ||
				    strcmp(reason, "the command's input has closed") != 0)
					fprintf(stderr, started && terminal_raw ? "hull: %s\r\n" : "hull: %s\n",
					        reason);
			} else if (hull_msg_is(&body, "started")) {
				started = 1;
				if (tty && !terminal_raw)
					make_terminal_raw();
			}
		}
		if (ended || status == HULL_WIRE_BROKEN)
			break;
		/* The output is written out before more is asked for, so a
		 * reader of it that falls behind holds the command back. */
		if (taken > 0u) {
			hull_msg m = { 0 };

			hull_msg_raw(&m, "(6:credit(5:bytes");
			hull_msg_number(&m, (long long)taken);
			hull_msg_raw(&m, ")(2:ch1:1))");
			hull_wire_send(wire.fd, &m);
			hull_msg_free(&m);
		}
	}
left:
	restore_terminal();
	hull_msg_free(&request);
	hull_wire_close(&wire);
	return result;
}

/* What the host spends on a running machine, as its engine measures it:
 * CPU time, storage io and memory resident. */
/*
 * `hull ssh ID`: section 8.1's fallback, a login shell in the machine on
 * a terminal of its own, as `hull exec -t ID /bin/sh -l` would give. An
 * exec carries the machine's environment and none of the frontend's, so
 * TERM goes in as the shell's argument, which needs nothing in the
 * machine but /bin/sh, and is never read as shell text.
 */
/* The machine's hull-managed host public key, under the data home where
 * (ssh true) kept the persistent one; 1 and its path, or 0. Its presence is
 * how `hull ssh` knows a machine runs an sshd it can reach and verify. */
static int machine_host_pub(const char *id, char *out, size_t cap)
{
	const char *data = getenv("XDG_DATA_HOME");
	const char *home = getenv("HOME");
	int         n = -1;

	if (data != NULL && data[0] == '/')
		n = snprintf(out, cap, "%s/hull/machines/%s/host_key.pub", data, id);
	else if (home != NULL && home[0] == '/')
		n = snprintf(out, cap, "%s/.local/share/hull/machines/%s/host_key.pub", home, id);
	return n > 0 && (size_t)n < cap && access(out, R_OK) == 0;
}

/*
 * A real ssh into the machine's own sshd, as section 8.1 item 2 prefers
 * when one runs: the user's ssh client, over `hull proxy-ssh` to port 22,
 * logging in as root (the guest's own user). Where `pub` names the
 * machine's persistent host public key -- an sshd that (ssh true)
 * provisioned -- it is pinned in a known_hosts of its own, so ssh verifies
 * the machine with no prompt and no churn across runs. Where `pub` is NULL
 * -- an sshd the image runs of its own, with its own keys and authorized
 * keys -- ssh uses the user's own known_hosts as it would for any host.
 * Returns ssh's exit, or -1 where ssh cannot be started -- then the caller
 * falls back to the exec shell.
 */
static int ssh_client(const char *id, const char *pub)
{
	char    self[4096];
	char    known[64];
	char    proxy[4200];
	char    hosts[4300];
	char    target[80];
	char    line[8192];
	char   *argv[14];
	int     ai = 0;
	int     pinned = pub != NULL;
	pid_t   child;
	int     fd;
	int     status;
	ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1u);

	if (n <= 0 || (size_t)n >= sizeof self - 1u || strpbrk(self, "\"%\\\n") != NULL)
		return -1;  /* no usable path for a ProxyCommand: the exec shell */
	self[n] = '\0';
	if (pinned) {
		FILE *pf = fopen(pub, "r");
		char  entry[8400];      /* not `line`, which type and key point into */
		char *type;
		char *key;

		/* The host public key's type and data, without its comment. */
		if (pf == NULL || fgets(line, sizeof line, pf) == NULL) {
			if (pf != NULL)
				fclose(pf);
			return -1;
		}
		fclose(pf);
		type = strtok(line, " \t\n");
		key  = type != NULL ? strtok(NULL, " \t\n") : NULL;
		if (type == NULL || key == NULL)
			return -1;
		snprintf(known, sizeof known, "/tmp/hull-known.XXXXXX");
		if ((fd = mkstemp(known)) < 0)
			return -1;
		snprintf(entry, sizeof entry, "%s.hull %s %s\n", id, type, key);
		if (write(fd, entry, strlen(entry)) != (ssize_t)strlen(entry)) {
			close(fd);
			unlink(known);
			return -1;
		}
		close(fd);
		snprintf(hosts, sizeof hosts, "UserKnownHostsFile=%s", known);
	}
	snprintf(proxy, sizeof proxy, "ProxyCommand=\"%s\" proxy-ssh %%h", self);
	/* The door on a pc or a played console is the host's sshd, run as the
	 * user, which logs in the user alone; a guest's own sshd is the
	 * guest's root. */
	{
		int            door = strcmp(listed_engine, "qemu-pc") == 0 || strcmp(listed_engine, "nes") == 0 ||
		                      strcmp(listed_engine, "genesis") == 0 || strcmp(listed_engine, "apple2") == 0;
		struct passwd *who = door ? getpwuid(getuid()) : NULL;

		snprintf(target, sizeof target, "%s@%s.hull", who != NULL ? who->pw_name : "root", id);
	}
	argv[ai++] = "ssh";
	argv[ai++] = "-o";
	argv[ai++] = proxy;
	if (pinned) {
		argv[ai++] = "-o";
		argv[ai++] = hosts;
		argv[ai++] = "-o";
		argv[ai++] = "GlobalKnownHostsFile=/dev/null";
		argv[ai++] = "-o";
		argv[ai++] = "StrictHostKeyChecking=yes";
	}
	argv[ai++] = target;
	argv[ai]   = NULL;
	child = fork();
	if (child == 0) {
		execvp("ssh", argv);
		_exit(127);
	}
	if (child < 0 || waitpid(child, &status, 0) != child) {
		if (pinned)
			unlink(known);
		return -1;
	}
	if (pinned)
		unlink(known);
	if (WIFEXITED(status) && WEXITSTATUS(status) == 127)
		return -1;  /* no ssh client: the exec shell */
	return WIFEXITED(status) ? WEXITSTATUS(status) : 125;
}

/*
 * Does something answer on the machine's port 22 -- an sshd the image runs
 * of its own, which (ssh true) did not provision? Dial it and see whether
 * the core connects rather than refusing, within a short window: a real
 * sshd sends its banner at once, so a silent service or none reads as no
 * sshd and falls to the exec shell. Used only when there is no persistent
 * host key to go by.
 */
static int machine_sshd_open(const char *id)
{
	hull_wire      wire;
	hull_sexpr_doc body;
	struct pollfd  p;
	int            open = 0;

	if (connect_core(&wire, 0) != 0)
		return 0;
	send_request(&wire, "(4:dial", 1u, id, "(4:port2:22)");
	p.fd     = wire.fd;
	p.events = POLLIN;
	if (poll(&p, 1u, 2000) == 1 && hull_wire_read(&wire, &body) == HULL_WIRE_OK &&
	    !hull_msg_is(&body, "error"))
		open = 1;
	hull_wire_close(&wire);
	return open;
}

/*
 * A board's own sshd, by the user's own ssh, as `hull run` reaches it: the
 * key met is the board's, judged by the user's known_hosts under the
 * board's address, which hull's own ssh to the board needed already. The
 * machine's kept host key, from a run on another backend, is no part of it.
 * Its exit, or -1 where ssh cannot be started.
 */
static int ssh_board(void)
{
	char  target[sizeof listed_board];
	char *port;
	char *argv[5];
	pid_t child;
	int   status;

	snprintf(target, sizeof target, "%s", listed_board);
	if ((port = strrchr(target, ' ')) == NULL)
		return -1;
	*port++ = '\0';
	argv[0] = "ssh";
	argv[1] = "-p";
	argv[2] = port;
	argv[3] = target;
	argv[4] = NULL;
	child = fork();
	if (child == 0) {
		execvp("ssh", argv);
		_exit(127);
	}
	if (child < 0 || waitpid(child, &status, 0) != child)
		return -1;
	if (WIFEXITED(status) && WEXITSTATUS(status) == 127)
		return -1;
	return WIFEXITED(status) ? WEXITSTATUS(status) : 125;
}

static int ssh_into(const char *id)
{
	const char *term = getenv("TERM");
	char       *login[] = { "/bin/sh", "-l" };
	char       *termed[] = { "/bin/sh", "-c", "TERM=\"$1\" exec /bin/sh -l", "sh", NULL };
	char        pub[4300];
	int         rc;

	if (!isatty(0)) {
		fprintf(stderr, "hull: ssh needs a terminal on stdin\n");
		return 125;
	}
	/* Prefer the machine's own sshd where one runs (section 8.1 item 2),
	 * found by a port-22 probe: pinned to its persistent host key where
	 * (ssh true) gave it one, else left to the user's own known_hosts. A
	 * login shell over the agent otherwise, or where there is no ssh
	 * client. The key alone is not enough: it outlives the run that made
	 * it, and a later run of the machine without (ssh true) has no sshd,
	 * where `hull ssh` met a refused port 22 rather than its shell. */
	{
		char arch[64];

		list_machines(id, arch, sizeof arch);
	}
	if (listed_board[0] != '\0' && (rc = ssh_board()) >= 0)
		return rc;
	if (machine_sshd_open(id)) {
		if ((rc = ssh_client(id, machine_host_pub(id, pub, sizeof pub) ? pub : NULL)) >= 0)
			return rc;
	}
	/* A pc machine runs nothing of hull's: its serial port is the shell. */
	if (strcmp(listed_engine, "qemu-pc") == 0) {
		char *console[] = { "console" };

		return exec_in(id, console, 1, 1, 0u);
	}
	if (term == NULL || term[0] == '\0')
		return exec_in(id, login, 2, 1, 0u);
	termed[4] = (char *)term;
	return exec_in(id, termed, 5, 1, 0u);
}

/*
 * `hull proxy-ssh HOST`: section 8.1's ProxyCommand, so that `ssh web.hull`
 * reaches the machine's sshd, its port 22, declared or not, on every
 * engine that gives a machine ports of its own. HOST is the machine's
 * name, with or without `.hull`; stdin and stdout are the connection, as
 * ssh expects of a ProxyCommand.
 */
static int proxy_ssh(const char *host)
{
	char   id[64];
	size_t n = strlen(host);

	if (n > 0u && host[n - 1u] == '.')
		n--;
	if (n >= 5u && strncmp(host + n - 5u, ".hull", 5u) == 0)
		n -= 5u;
	if (n == 0u || n >= sizeof id) {
		fprintf(stderr, "hull: %s names no machine\n", host);
		return 125;
	}
	memcpy(id, host, n);
	id[n] = '\0';
	return exec_in(id, NULL, 0, 0, 22u);
}

/*
 * `hull ssh-config [--remove]`: section 8.1's block in ~/.ssh/config, so
 * that `ssh web.hull`, scp, rsync and an IDE's remote development reach a
 * machine's sshd through `hull proxy-ssh`, this hull's, by its full path.
 *
 * ssh applies what comes before the first Host or Match to every host, so
 * the block goes just before that line: ahead of the user's blocks, where
 * a `Host *` of theirs cannot take the ProxyCommand first, and after their
 * global lines, which it must not take into its own Host. With neither,
 * at the end. It is marked, so that running again replaces it and
 * --remove takes exactly it out. The file is written whole and renamed
 * into place, keeping its mode; one that does not exist is made 0600, in
 * a ~/.ssh made 0700.
 */
#define SSH_BEGIN "# hull ssh-config: begin -- hull keeps these lines; `hull ssh-config --remove` drops them\n"
#define SSH_END   "# hull ssh-config: end\n"
#define SSH_LIMIT (1024 * 1024)

/* Whether `line` opens a Host or a Match block, in either case, after any
 * blanks, with the keyword ended by a blank or `=`. */
static int opens_block(const char *line)
{
	while (*line == ' ' || *line == '\t')
		line++;
	return (strncasecmp(line, "Host", 4u) == 0 &&
	        (line[4] == ' ' || line[4] == '\t' || line[4] == '=')) ||
	       (strncasecmp(line, "Match", 5u) == 0 &&
	        (line[5] == ' ' || line[5] == '\t' || line[5] == '='));
}

static int ssh_config(int remove)
{
	const char *home = getenv("HOME");
	char        dir[4096];
	char        path[PATH_MAX];
	char        fresh[PATH_MAX + 16];
	char        self[4096];
	char        block[4500];
	char       *old = NULL;
	char       *out = NULL;
	size_t      old_len = 0u;
	size_t      out_len = 0u;
	size_t      at = 0u;
	mode_t      mode = 0600;
	struct stat st;
	ssize_t     n;
	int         fd;
	int         placed = 0;

	if (home == NULL || home[0] != '/') {
		fprintf(stderr, "hull: ssh-config: HOME is not set\n");
		return 1;
	}
	snprintf(dir, sizeof dir, "%s/.ssh", home);
	/* The file itself where it is a link, as one kept in a dotfiles tree is:
	 * the link stays, and what it leads to is replaced. */
	{
		char *real;

		if (snprintf(path, sizeof path, "%s/config", dir) >= (int)sizeof path) {
			fprintf(stderr, "hull: ssh-config: HOME is too long\n");
			return 1;
		}
		if ((real = realpath(path, NULL)) != NULL)
			snprintf(path, sizeof path, "%s", real);
		free(real);
	}
	snprintf(fresh, sizeof fresh, "%s.hull-new", path);
	n = readlink("/proc/self/exe", self, sizeof self - 1u);
	if (n <= 0 || (size_t)n >= sizeof self - 1u) {
		fprintf(stderr, "hull: ssh-config: where this hull is cannot be read\n");
		return 1;
	}
	self[n] = '\0';
	if (strpbrk(self, "\"%\\\n") != NULL) {
		fprintf(stderr, "hull: ssh-config: %s is not a path ssh can be given\n", self);
		return 1;
	}
	snprintf(block, sizeof block, SSH_BEGIN "Host *.hull\n\tProxyCommand \"%s\" proxy-ssh %%h\n" SSH_END,
	         self);

	if (mkdir(dir, 0700) != 0 && errno != EEXIST) {
		fprintf(stderr, "hull: ssh-config: %s: %s\n", dir, strerror(errno));
		return 1;
	}
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		if (fstat(fd, &st) == 0)
			mode = st.st_mode & 07777;
		old = malloc(SSH_LIMIT + 1u);
		while (old != NULL && (n = read(fd, old + old_len, SSH_LIMIT - old_len)) > 0)
			old_len += (size_t)n;
		close(fd);
		if (old == NULL || old_len == SSH_LIMIT) {
			fprintf(stderr, "hull: ssh-config: %s is larger than a MiB\n", path);
			free(old);
			return 1;
		}
		old[old_len] = '\0';
	} else if (errno != ENOENT) {
		fprintf(stderr, "hull: ssh-config: %s: %s\n", path, strerror(errno));
		return 1;
	}
	out = malloc(old_len + sizeof block + 2u);
	if (out == NULL) {
		free(old);
		return 1;
	}
	/* Line by line: the block as it was dropped, and as it is put in
	 * before the first Host or Match. */
	while (at < old_len) {
		char  *end = memchr(old + at, '\n', old_len - at);
		size_t len = end != NULL ? (size_t)(end - (old + at)) + 1u : old_len - at;

		if (strncmp(old + at, SSH_BEGIN, len) == 0 && len == strlen(SSH_BEGIN)) {
			char *close_mark = strstr(old + at, SSH_END);

			at = close_mark != NULL ? (size_t)(close_mark - old) + strlen(SSH_END) : at + len;
			/* Its last line taken out by hand: its own two, and no more, as
			 * what follows is the user's. */
			for (unsigned own = 0u; close_mark == NULL && own < 2u && at < old_len; own++) {
				size_t line = strcspn(old + at, "\n");

				if (own == 0u ? strncmp(old + at, "Host *.hull", line) != 0 || line != 11u :
				    memmem(old + at, line, "ProxyCommand", 12u) == NULL ||
				    memmem(old + at, line, "proxy-ssh", 9u) == NULL)
					break;
				at += line + (at + line < old_len);
			}
			continue;
		}
		if (!remove && !placed && opens_block(old + at)) {
			memcpy(out + out_len, block, strlen(block));
			out_len += strlen(block);
			placed = 1;
		}
		memcpy(out + out_len, old + at, len);
		out_len += len;
		at += len;
	}
	if (!remove && !placed) {
		if (out_len > 0u && out[out_len - 1u] != '\n')
			out[out_len++] = '\n';
		memcpy(out + out_len, block, strlen(block));
		out_len += strlen(block);
	}
	free(old);
	fd = open(fresh, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0 || fchmod(fd, mode) != 0 || write(fd, out, out_len) != (ssize_t)out_len ||
	    close(fd) != 0 || rename(fresh, path) != 0) {
		fprintf(stderr, "hull: ssh-config: %s: %s\n", path, strerror(errno));
		unlink(fresh);
		free(out);
		return 1;
	}
	free(out);
	printf(remove ? "hull: ssh-config: took Host *.hull out of %s\n" :
	       "hull: ssh-config: Host *.hull in %s, through %s\n", path, self);
	return 0;
}

/* One reading of `id`'s figures, cpu, io and memory, into `values`: 0, 1
 * for the core's refusal, said, or 2 for an answer that is not one. */
static int read_stats(const char *id, long long values[3], int guest)
{
	static const char *const keys[] = { "cpu", "io", "memory" };
	hull_wire       wire;
	hull_sexpr_doc  body;
	hull_sexpr_form value;
	int             status = connect_core(&wire, 0);

	if (status == 1) {
		fprintf(stderr, "hull: no core is running, so no machine is\n");
		return 1;
	}
	if (status != 0)
		return 2;
	send_request(&wire, "(5:stats", 1u, id, guest ? "(5:guest4:true)" : NULL);
	if (hull_wire_read(&wire, &body) != HULL_WIRE_OK) {
		status = 2;
	} else if (hull_msg_is(&body, "error")) {
		char reason[512] = "an error";

		if (hull_msg_find(&body, "reason", &value))
			hull_msg_string(&body, &value, reason, sizeof reason);
		fprintf(stderr, "hull: %s\n", reason);
		status = 1;
	} else if (!hull_msg_is(&body, "stats")) {
		status = 2;
	} else {
		for (unsigned i = 0u; i < 3u; i++)
			if (!hull_msg_find(&body, keys[i], &value) ||
			    !hull_msg_long(&body, &value, &values[i]))
				status = 2;
	}
	hull_wire_close(&wire);
	if (status == 2)
		fprintf(stderr, "hull: the core's answer to stats is not stats\n");
	return status;
}

/* `hull stats ID`: one reading. With `--over S`, two, S seconds apart on
 * the monotonic clock, and the rates between them: CPU as a percentage of
 * one CPU, so that a machine using four whole CPUs is 400 %, as top
 * counts; io in bytes a second; and memory as the second reading has it,
 * being what is resident and not a flow. */
static int stats_of(const char *id, long over, int guest)
{
	long long       first[3] = { 0, 0, 0 };
	long long       second[3] = { 0, 0, 0 };
	struct timespec before;
	struct timespec after;
	struct timespec pause = { over, 0 };
	double          elapsed;
	int             status;

	if ((status = read_stats(id, first, guest)) != 0)
		return status;
	if (over == 0) {
		printf("cpu     %lld.%06lld s\nio      %lld bytes\nmemory  %lld bytes\n",
		       first[0] / 1000000, first[0] % 1000000, first[1], first[2]);
		return 0;
	}
	clock_gettime(CLOCK_MONOTONIC, &before);
	while (nanosleep(&pause, &pause) != 0 && errno == EINTR)
		;
	if ((status = read_stats(id, second, guest)) != 0)
		return status;
	clock_gettime(CLOCK_MONOTONIC, &after);
	elapsed = (double)(after.tv_sec - before.tv_sec) +
	          (double)(after.tv_nsec - before.tv_nsec) / 1e9;
	printf("cpu     %.1f %%\nio      %.0f bytes/s\nmemory  %lld bytes\n",
	       (double)(second[0] - first[0]) / 1e4 / elapsed,
	       (double)(second[1] - first[1]) / elapsed, second[2]);
	return 0;
}

/* --- segments ------------------------------------------------------------ */

/* The atom `text`, as a canonical s-expression writes it. */
static void msg_entry(hull_msg *m, const char *key, const char *value)
{
	hull_msg_raw(m, "(");
	hull_msg_text(m, key);
	if (value != NULL)
		hull_msg_text(m, value);
	hull_msg_raw(m, ")");
}

/* netem's names, as `KEY=VALUE` words, into an impairment's entries,
 * sorted as a canonical form's are. 0, or 2 having said why. */
/* A segment fault's KEY=VALUE words into `(fault ...)` entries, in key
 * order; match and set take OFFSET:HEX, carried as a string the core
 * splits. 0, or 2 having said why. */
static int fault_words(int argc, char **argv, hull_msg *m)
{
	static const char *const keys[] = { "copies", "drop", "every", "flip", "match", "replay",
	                                    "rewrite", "set" };
	const char *given[sizeof keys / sizeof keys[0]] = { NULL };

	for (int i = 0; i < argc; i++) {
		const char *equals = strchr(argv[i], '=');
		size_t      length = equals != NULL ? (size_t)(equals - argv[i]) : strlen(argv[i]);
		unsigned    k;

		for (k = 0u; k < sizeof keys / sizeof keys[0]; k++)
			if (strlen(keys[k]) == length && strncmp(keys[k], argv[i], length) == 0)
				break;
		if (k == sizeof keys / sizeof keys[0] || equals == NULL) {
			fprintf(stderr, "hull: segment: %s is not a fault: match and set with OFFSET:HEX, "
			        "and drop, rewrite, flip, replay, copies and every with =VALUE\n", argv[i]);
			return 2;
		}
		given[k] = equals + 1;
	}
	for (unsigned k = 0u; k < sizeof keys / sizeof keys[0]; k++)
		if (given[k] != NULL)
			msg_entry(m, keys[k], given[k]);
	return 0;
}

static int impairment_words(int argc, char **argv, hull_msg *m)
{
	static const char *const keys[] = { "correlation", "corrupt", "delay", "distribution", "down",
	                                    "duplicate", "gemodel", "jitter", "limit", "loss", "mtu",
	                                    "rate", "reorder", "seed" };
	const char *given[sizeof keys / sizeof keys[0]] = { NULL };

	for (int i = 0; i < argc; i++) {
		const char *equals = strchr(argv[i], '=');
		size_t      length = equals != NULL ? (size_t)(equals - argv[i]) : strlen(argv[i]);
		unsigned    k;

		for (k = 0u; k < sizeof keys / sizeof keys[0]; k++)
			if (strlen(keys[k]) == length && strncmp(keys[k], argv[i], length) == 0)
				break;
		if (k == sizeof keys / sizeof keys[0] || (equals == NULL) != (strcmp(keys[k], "down") == 0)) {
			fprintf(stderr, "hull: segment: %s is not an impairment: down, or one of loss, "
			        "gemodel, delay, jitter, distribution, correlation, reorder, duplicate, "
			        "corrupt, rate, limit, mtu and seed with =VALUE\n", argv[i]);
			return 2;
		}
		given[k] = equals != NULL ? equals + 1 : "true";
	}
	for (unsigned k = 0u; k < sizeof keys / sizeof keys[0]; k++) {
		char        values[4][32];
		const char *at = given[k];
		unsigned    count = 0u;

		if (at == NULL)
			continue;
		/* gemodel=p[,r[,1-h[,1-k]]], with netem's defaults: r is 1-p,
		 * 1-h is 1 and 1-k is 0. */
		if (strcmp(keys[k], "gemodel") != 0) {
			msg_entry(m, keys[k], at);
			continue;
		}
		while (count < 4u && *at != '\0') {
			size_t length = strcspn(at, ",");

			if (length == 0u || length >= sizeof values[0])
				break;
			memcpy(values[count], at, length);
			values[count++][length] = '\0';
			at += length + (at[length] == ',' ? 1u : 0u);
		}
		if (count == 0u || *at != '\0') {
			fprintf(stderr, "hull: segment: gemodel is p[,r[,1-h[,1-k]]]\n");
			return 2;
		}
		if (count < 2u)
			snprintf(values[1], sizeof values[1], "%.17g", 1.0 - strtod(values[0], NULL));
		if (count < 3u)
			snprintf(values[2], sizeof values[2], "1");
		if (count < 4u)
			snprintf(values[3], sizeof values[3], "0");
		/* As the spec writes it, its parts sorted: bad_loss, good_loss,
		 * p and r. */
		hull_msg_raw(m, "(7:gemodel");
		msg_entry(m, "bad_loss", values[2]);
		msg_entry(m, "good_loss", values[3]);
		msg_entry(m, "p", values[0]);
		msg_entry(m, "r", values[1]);
		hull_msg_raw(m, ")");
	}
	return 0;
}

/* The core's `done` or `error` for a request on channel 1: 0, or 1 said. */
static int answered(hull_wire *wire)
{
	hull_sexpr_doc  body;
	hull_sexpr_form value;
	char            reason[512] = "an error";

	if (hull_wire_read(wire, &body) != HULL_WIRE_OK) {
		fprintf(stderr, "hull: the core went away\n");
		return 1;
	}
	if (hull_msg_is(&body, "done"))
		return 0;
	if (hull_msg_find(&body, "reason", &value))
		hull_msg_string(&body, &value, reason, sizeof reason);
	fprintf(stderr, "hull: %s\n", reason);
	return 1;
}

/* One way of a port as `ports` gives it: its counts, named, in the order
 * printed. */
static void print_way(const hull_sexpr_doc *body, const hull_sexpr_form *way, const char *machine,
                      const char *direction)
{
	static const char *const counts[] = { "frames", "bytes", "passed", "passed_bytes", "lost",
	                                      "too_big", "overflow", "full", "duplicated",
	                                      "corrupted", "matched", "tampered", "replayed", "injected",
	                                      "collided" };
	hull_sexpr_form item;
	int             more;

	printf("%-20s %-3s", machine, direction);
	for (unsigned k = 0u; k < sizeof counts / sizeof counts[0]; k++) {
		long long n = 0;

		hull_sexpr_child(body, way, &item);
		for (more = hull_sexpr_next(body, &item, &item); more;
		     more = hull_sexpr_next(body, &item, &item)) {
			hull_sexpr_form name;
			hull_sexpr_form value;

			if (item.kind == HULL_SEXPR_LIST && hull_sexpr_child(body, &item, &name) &&
			    hull_sexpr_is(body, &name, counts[k]) && hull_sexpr_next(body, &name, &value))
				hull_msg_long(body, &value, &n);
		}
		printf(" %s=%lld", counts[k], n);
	}
	printf("\n");
}

/* `hull air NAME signal RX [TX[/N]=DBM]...`: what machine RX's radios hear
 * on air NAME from each machine TX, or its radio N, replacing what it heard
 * before; one nobody names a room away, -50 dBm; below -90, nothing. Or by
 * places (section 8.2): `place MACHINE X Y [tx=DBM]`, in metres, sending at
 * 20 dBm unless told; `move MACHINE X Y SECONDS`, in a line; `model
 * [exponent=N] [loss=DB]`, the path loss, 3 and 40 dB at a metre; `wall X1
 * Y1 X2 Y2 DB` and `walls FILE|none`; `mark TEXT...` into its record;
 * `where MACHINE`, printed as the core answers it. */
static int air_command(int argc, char **argv)
{
	hull_wire wire;
	hull_msg  m = { 0 };
	char      signals[HULL_PLACES_TABLE] = "";
	size_t    at = 0u;
	int       status;

	if (argc >= 4 && (strcmp(argv[3], "place") == 0 || strcmp(argv[3], "move") == 0 ||
	                  strcmp(argv[3], "model") == 0 || strcmp(argv[3], "origin") == 0)) {
		char        numbers[1024];
		const char *how = argv[3];
		int         model = strcmp(how, "model") == 0 || strcmp(how, "origin") == 0;
		double      exponent = 3.0, loss = 40.0, tx = 20.0, shadow = 0.0, fading = 0.0;
		unsigned long long seed = 1ull;

		if (strcmp(how, "origin") == 0) {
			double lat, lon, alt = 0.0;
			char  *end;

			/* LAT LON [ALT], degrees north and east and metres: where the
			 * air's (0, 0) is, for its GNSS receivers. */
			if (argc < 6 || argc > 7 || (lat = strtod(argv[4], &end), *end != '\0') ||
			    (lon = strtod(argv[5], &end), *end != '\0') ||
			    (argc == 7 && (alt = strtod(argv[6], &end), *end != '\0'))) {
				fprintf(stderr, "hull: air: origin is LAT LON [ALT], degrees north and east, metres\n");
				return 2;
			}
			snprintf(numbers, sizeof numbers, "%.9f %.9f %.3f", lat, lon, alt);
		} else if (model) {
			for (int i = 4; i < argc; i++)
				if (sscanf(argv[i], "exponent=%lf", &exponent) != 1 && sscanf(argv[i], "loss=%lf", &loss) != 1 &&
				    sscanf(argv[i], "shadow=%lf", &shadow) != 1 && sscanf(argv[i], "fading=%lf", &fading) != 1 &&
				    sscanf(argv[i], "seed=%llu", &seed) != 1) {
					fprintf(stderr, "hull: air: model takes exponent=N loss=DB shadow=DB fading=DB seed=N, "
					        "not %s\n", argv[i]);
					return 2;
				}
			snprintf(numbers, sizeof numbers, "%g %g %g %g %llu", exponent, loss, shadow, fading, seed);
		} else if (strcmp(how, "place") == 0 && (argc == 7 || argc == 8)) {
			if (argc == 8 && sscanf(argv[7], "tx=%lf", &tx) != 1) {
				fprintf(stderr, "hull: air: place's last word is tx=DBM, not %s\n", argv[7]);
				return 2;
			}
			snprintf(numbers, sizeof numbers, "%s %s %g", argv[5], argv[6], tx);
		} else if (strcmp(how, "move") == 0 && argc >= 8 && (argc - 5) % 3 == 0) {
			size_t at = 0u;

			/* Legs, X Y SECONDS each. */
			for (int i = 5; i < argc; i++) {
				if (at + strlen(argv[i]) + 2u > sizeof numbers) {
					fprintf(stderr, "hull: air: a move is 17 legs, each X Y SECONDS, at most\n");
					return 2;
				}
				at += (size_t)snprintf(numbers + at, sizeof numbers - at, "%s%s", at != 0u ? " " : "", argv[i]);
			}
		} else {
			usage(stderr);
			return 2;
		}
		if ((status = connect_core(&wire, 0)) != 0) {
			if (status == 1)
				fprintf(stderr, "hull: no core is running, so no machine is on an air\n");
			return status == 1 ? 1 : 2;
		}
		hull_msg_raw(&m, "(3:air");
		hull_msg_channel(&m, 1u);
		msg_entry(&m, "name", argv[2]);
		msg_entry(&m, "how", how);
		if (!model)
			msg_entry(&m, "machine", argv[4]);
		msg_entry(&m, "numbers", numbers);
		hull_msg_raw(&m, ")");
		status = m.failed || hull_wire_send(wire.fd, &m) != 0 ? 1 : answered(&wire);
		hull_msg_free(&m);
		hull_wire_close(&wire);
		return status;
	}
	/* channels: what each frequency of the air has carried, a line each:
	 * MHz, frames, the air time they took and waited for it in us, and
	 * those dropped for a channel too full to take them. */
	if (argc == 4 && strcmp(argv[3], "channels") == 0) {
		hull_sexpr_doc  body;
		hull_sexpr_form message;
		hull_sexpr_form item;

		if ((status = connect_core(&wire, 0)) != 0) {
			if (status == 1)
				fprintf(stderr, "hull: no core is running, so no machine is on an air\n");
			return status == 1 ? 1 : 2;
		}
		hull_msg_raw(&m, "(3:air");
		hull_msg_channel(&m, 1u);
		msg_entry(&m, "how", "channels");
		msg_entry(&m, "name", argv[2]);
		hull_msg_raw(&m, ")");
		status = m.failed || hull_wire_send(wire.fd, &m) != 0;
		hull_msg_free(&m);
		if (status != 0 || hull_wire_read(&wire, &body) != HULL_WIRE_OK) {
			hull_wire_close(&wire);
			fprintf(stderr, "hull: the core went away\n");
			return 1;
		}
		if (!hull_msg_is(&body, "channels")) {
			hull_sexpr_form value;
			char            reason[512] = "an error";

			if (hull_msg_find(&body, "reason", &value))
				hull_msg_string(&body, &value, reason, sizeof reason);
			fprintf(stderr, "hull: %s\n", reason);
			hull_wire_close(&wire);
			return 1;
		}
		hull_sexpr_first(&body, &message);
		hull_sexpr_child(&body, &message, &item);
		for (int more = hull_sexpr_next(&body, &item, &item); more; more = hull_sexpr_next(&body, &item, &item)) {
			static const char *const names[] = { "freq", "frames", "busy_us", "waited_us", "dropped" };
			long long                of[5] = { 0, 0, 0, 0, 0 };
			hull_sexpr_form          name;
			hull_sexpr_form          field;

			if (item.kind != HULL_SEXPR_LIST || !hull_sexpr_child(&body, &item, &name) ||
			    !hull_sexpr_is(&body, &name, "channel"))
				continue;
			for (int go = hull_sexpr_next(&body, &name, &field); go; go = hull_sexpr_next(&body, &field, &field)) {
				hull_sexpr_form key;
				hull_sexpr_form value;

				if (field.kind != HULL_SEXPR_LIST || !hull_sexpr_child(&body, &field, &key) ||
				    !hull_sexpr_next(&body, &key, &value))
					continue;
				for (unsigned k = 0u; k < 5u; k++)
					if (hull_sexpr_is(&body, &key, names[k]))
						hull_msg_long(&body, &value, &of[k]);
			}
			printf("%lld frames=%lld busy_us=%lld waited_us=%lld dropped=%lld\n", of[0], of[1], of[2], of[3],
			       of[4]);
		}
		hull_wire_close(&wire);
		return 0;
	}
	if (argc == 5 && strcmp(argv[3], "where") == 0) {
		hull_sexpr_doc  body;
		hull_sexpr_form value;
		static char     text[HULL_PLACES_WHERE];

		if ((status = connect_core(&wire, 0)) != 0) {
			if (status == 1)
				fprintf(stderr, "hull: no core is running, so no machine is on an air\n");
			return status == 1 ? 1 : 2;
		}
		hull_msg_raw(&m, "(3:air");
		hull_msg_channel(&m, 1u);
		msg_entry(&m, "how", "where");
		msg_entry(&m, "machine", argv[4]);
		msg_entry(&m, "name", argv[2]);
		hull_msg_raw(&m, ")");
		status = m.failed || hull_wire_send(wire.fd, &m) != 0 ? 1 : 0;
		hull_msg_free(&m);
		if (status == 0 && hull_wire_read(&wire, &body) != HULL_WIRE_OK) {
			fprintf(stderr, "hull: the core went away\n");
			status = 1;
		} else if (status == 0 && hull_msg_is(&body, "air") && hull_msg_find(&body, "text", &value) &&
		           hull_msg_string(&body, &value, text, sizeof text)) {
			fputs(text, stdout);
		} else if (status == 0) {
			char reason[512] = "an answer of another kind";

			if (hull_msg_find(&body, "reason", &value))
				hull_msg_string(&body, &value, reason, sizeof reason);
			fprintf(stderr, "hull: %s\n", reason);
			status = 1;
		}
		hull_wire_close(&wire);
		return status;
	}
	/* mark TEXT...: a line of the test's own into the air's record. */
	if (argc >= 5 && strcmp(argv[3], "mark") == 0) {
		char   text[1024];
		size_t at = 0u;

		for (int i = 4; i < argc; i++) {
			if (at + strlen(argv[i]) + 2u > sizeof text) {
				fprintf(stderr, "hull: air: a mark is 1000 bytes at most\n");
				return 2;
			}
			at += (size_t)snprintf(text + at, sizeof text - at, "%s%s", at != 0u ? " " : "", argv[i]);
		}
		if ((status = connect_core(&wire, 0)) != 0) {
			if (status == 1)
				fprintf(stderr, "hull: no core is running, so no air is recorded\n");
			return status == 1 ? 1 : 2;
		}
		hull_msg_raw(&m, "(3:air");
		hull_msg_channel(&m, 1u);
		msg_entry(&m, "how", "mark");
		msg_entry(&m, "name", argv[2]);
		msg_entry(&m, "text", text);
		hull_msg_raw(&m, ")");
		status = m.failed || hull_wire_send(wire.fd, &m) != 0 ? 1 : answered(&wire);
		hull_msg_free(&m);
		hull_wire_close(&wire);
		return status;
	}
	/* wall X1 Y1 X2 Y2 DB adds one; walls FILE replaces them all with the
	 * file's, a wall a line, `#` beginning a comment; walls none takes them
	 * away. */
	if ((argc == 9 && strcmp(argv[3], "wall") == 0) || (argc == 5 && strcmp(argv[3], "walls") == 0)) {
		char   walls[64][160];
		size_t count = 0u;

		if (strcmp(argv[3], "wall") == 0) {
			char *end;

			for (int i = 4; i < 9; i++) {
				(void)strtod(argv[i], &end);
				if (end == argv[i] || *end != '\0') {
					fprintf(stderr, "hull: air: a wall is X1 Y1 X2 Y2 DB, numbers, not %s\n", argv[i]);
					return 2;
				}
			}
			snprintf(walls[count++], sizeof walls[0], "%s %s %s %s %s", argv[4], argv[5], argv[6], argv[7],
			         argv[8]);
		} else if (strcmp(argv[4], "none") != 0) {
			FILE    *file = fopen(argv[4], "r");
			char     line[512];
			unsigned number = 0u;

			if (file == NULL) {
				fprintf(stderr, "hull: air: %s: %s\n", argv[4], strerror(errno));
				return 2;
			}
			while (fgets(line, sizeof line, file) != NULL) {
				double w[5];
				char  *hash = strchr(line, '#');
				char   rest;

				number++;
				if (hash != NULL)
					*hash = '\0';
				if (strspn(line, " \t\r\n") == strlen(line))
					continue;
				if (sscanf(line, "%lf %lf %lf %lf %lf %c", &w[0], &w[1], &w[2], &w[3], &w[4], &rest) != 5 ||
				    count == 64u) {
					fprintf(stderr, "hull: air: %s:%u: %s\n", argv[4], number,
					        count == 64u ? "64 walls at most" : "a wall is X1 Y1 X2 Y2 DB");
					fclose(file);
					return 2;
				}
				snprintf(walls[count++], sizeof walls[0], "%.17g %.17g %.17g %.17g %.17g", w[0], w[1], w[2],
				         w[3], w[4]);
			}
			fclose(file);
		}
		if ((status = connect_core(&wire, 0)) != 0) {
			if (status == 1)
				fprintf(stderr, "hull: no core is running, so no machine is on an air\n");
			return status == 1 ? 1 : 2;
		}
		/* walls: none first, then each, answered in turn. */
		for (size_t i = 0u; status == 0 && i <= count; i++) {
			if (i == 0u && strcmp(argv[3], "wall") == 0)
				continue;
			memset(&m, 0, sizeof m);
			hull_msg_raw(&m, "(3:air");
			hull_msg_channel(&m, 1u);
			msg_entry(&m, "how", i == 0u ? "walls" : "wall");
			msg_entry(&m, "name", argv[2]);
			if (i != 0u)
				msg_entry(&m, "numbers", walls[i - 1u]);
			hull_msg_raw(&m, ")");
			status = m.failed || hull_wire_send(wire.fd, &m) != 0 ? 1 : answered(&wire);
			hull_msg_free(&m);
		}
		hull_wire_close(&wire);
		return status;
	}
	/* record FILE [lines=N], or record stop: the core writes the file, so
	 * it is named to it whole. */
	if (argc >= 5 && strcmp(argv[3], "record") == 0) {
		char whole[4096] = "";
		char here[4096];
		int  stop = argc == 5 && strcmp(argv[4], "stop") == 0;

		if (!stop && (argc > 6 || (argc == 6 && strncmp(argv[5], "lines=", 6u) != 0))) {
			usage(stderr);
			return 2;
		}
		if (!stop && argv[4][0] == '/')
			snprintf(whole, sizeof whole, "%s", argv[4]);
		else if (!stop && (getcwd(here, sizeof here) == NULL ||
		                   snprintf(whole, sizeof whole, "%s/%s", here, argv[4]) >= (int)sizeof whole)) {
			fprintf(stderr, "hull: air: %s cannot be named whole\n", argv[4]);
			return 2;
		}
		if ((status = connect_core(&wire, 0)) != 0) {
			if (status == 1)
				fprintf(stderr, "hull: no core is running, so no machine is on an air\n");
			return status == 1 ? 1 : 2;
		}
		hull_msg_raw(&m, "(3:air");
		hull_msg_channel(&m, 1u);
		msg_entry(&m, "how", "record");
		if (argc == 6)
			msg_entry(&m, "lines", argv[5] + 6);
		msg_entry(&m, "name", argv[2]);
		msg_entry(&m, "path", whole);
		hull_msg_raw(&m, ")");
		status = m.failed || hull_wire_send(wire.fd, &m) != 0 ? 1 : answered(&wire);
		hull_msg_free(&m);
		hull_wire_close(&wire);
		return status;
	}
	if (argc < 5 || strcmp(argv[3], "signal") != 0) {
		usage(stderr);
		return 2;
	}
	for (int i = 5; i < argc; i++) {
		if (strchr(argv[i], '=') == NULL || strchr(argv[i], ' ') != NULL ||
		    at + strlen(argv[i]) + 2u > sizeof signals) {
			fprintf(stderr, "hull: air: %s is TX[/N]=DBM\n", argv[i]);
			return 2;
		}
		at += (size_t)snprintf(signals + at, sizeof signals - at, "%s%s", at != 0u ? " " : "", argv[i]);
	}
	if ((status = connect_core(&wire, 0)) != 0) {
		if (status == 1)
			fprintf(stderr, "hull: no core is running, so no machine is on an air\n");
		return status == 1 ? 1 : 2;
	}
	hull_msg_raw(&m, "(3:air");
	hull_msg_channel(&m, 1u);
	msg_entry(&m, "machine", argv[4]);
	msg_entry(&m, "name", argv[2]);
	msg_entry(&m, "signals", signals);
	hull_msg_raw(&m, ")");
	status = m.failed || hull_wire_send(wire.fd, &m) != 0 ? 1 : answered(&wire);
	hull_msg_free(&m);
	hull_wire_close(&wire);
	return status;
}

/* `hull segment NAME`: each port's counts, a line each way. `hull segment
 * NAME impair MACHINE|all in|out|both [KEY=VALUE|down]...`: that impairment,
 * in netem's terms, for those ports' directions, replacing theirs; with no
 * words, a wire. */
static int segment_command(int argc, char **argv)
{
	hull_wire       wire;
	hull_sexpr_doc  body;
	hull_sexpr_form message;
	hull_sexpr_form item;
	int             status;
	int             more;

	int tamper = argc > 3 && strcmp(argv[3], "tamper") == 0;
	int inject = argc > 3 && strcmp(argv[3], "inject") == 0;
	int capture = argc > 3 && strcmp(argv[3], "capture") == 0;

	/* capture NAME MACHINE|all in|out FILE [frames=N], or capture stop: the
	 * core writes the file, so it is named to it whole. */
	if (capture) {
		hull_msg m = { 0 };
		char     whole[4096];
		int      stop = argc == 5 && strcmp(argv[4], "stop") == 0;

		if (!stop && (argc < 7 || argc > 8 ||
		              (strcmp(argv[5], "in") != 0 && strcmp(argv[5], "out") != 0) ||
		              (argc == 8 && strncmp(argv[7], "frames=", 7u) != 0))) {
			usage(stderr);
			return 2;
		}
		if (!stop) {
			char here[4096];

			if (argv[6][0] == '/')
				snprintf(whole, sizeof whole, "%s", argv[6]);
			else if (getcwd(here, sizeof here) == NULL ||
			         snprintf(whole, sizeof whole, "%s/%s", here, argv[6]) >= (int)sizeof whole) {
				fprintf(stderr, "hull: segment: %s cannot be named whole\n", argv[6]);
				return 2;
			}
		}
		if ((status = connect_core(&wire, 0)) != 0) {
			if (status == 1)
				fprintf(stderr, "hull: no core is running, so no machine is on a segment\n");
			return status == 1 ? 1 : 2;
		}
		hull_msg_raw(&m, "(7:capture");
		hull_msg_channel(&m, 1u);
		if (stop) {
			msg_entry(&m, "frames", "0");
		} else {
			if (argc == 8)
				msg_entry(&m, "frames", argv[7] + 7);
			msg_entry(&m, "machine", strcmp(argv[4], "all") == 0 ? "*" : argv[4]);
		}
		msg_entry(&m, "name", argv[2]);
		if (!stop) {
			msg_entry(&m, "path", whole);
			msg_entry(&m, "way", argv[5]);
		}
		hull_msg_raw(&m, ")");
		status = m.failed || hull_wire_send(wire.fd, &m) != 0 ? 1 : answered(&wire);
		hull_msg_free(&m);
		hull_wire_close(&wire);
		return status;
	}

	/* inject NAME MACHINE|all KEY=VALUE...: the switch's own frames, no
	 * direction. Sent on its own, outside the impair/tamper shape. */
	if (inject) {
		hull_msg m = { 0 };
		int      d;

		if (argc < 5) {
			usage(stderr);
			return 2;
		}
		if ((status = connect_core(&wire, 0)) != 0) {
			if (status == 1)
				fprintf(stderr, "hull: no core is running, so no machine is on a segment\n");
			return status == 1 ? 1 : 2;
		}
		hull_msg_raw(&m, "(6:inject");
		hull_msg_channel(&m, 1u);
		for (d = 5; d < argc; d++) {
			const char *equals = strchr(argv[d], '=');

			if (equals == NULL) {
				fprintf(stderr, "hull: segment: %s is KEY=VALUE\n", argv[d]);
				hull_msg_free(&m);
				hull_wire_close(&wire);
				return 2;
			}
			*(char *)equals = '\0';
			msg_entry(&m, argv[d], equals + 1);
			*(char *)equals = '=';
		}
		msg_entry(&m, "machine", strcmp(argv[4], "all") == 0 ? "*" : argv[4]);
		msg_entry(&m, "name", argv[2]);
		hull_msg_raw(&m, ")");
		status = m.failed || hull_wire_send(wire.fd, &m) != 0 ? 1 : answered(&wire);
		hull_msg_free(&m);
		hull_wire_close(&wire);
		return status;
	}

	if (argc < 3 || (argc > 3 && ((strcmp(argv[3], "impair") != 0 && !tamper) || argc < 6))) {
		usage(stderr);
		return 2;
	}
	if (argc > 3 && strcmp(argv[5], "in") != 0 && strcmp(argv[5], "out") != 0 &&
	    strcmp(argv[5], "both") != 0) {
		fprintf(stderr, "hull: segment: a direction is in, out or both\n");
		return 2;
	}
	if ((status = connect_core(&wire, 0)) != 0) {
		if (status == 1)
			fprintf(stderr, "hull: no core is running, so no machine is on a segment\n");
		return status == 1 ? 1 : 2;
	}
	if (argc > 3) {
		static const char *const directions[] = { "in", "out" };

		for (unsigned d = 0u; d < 2u && status == 0; d++) {
			hull_msg m = { 0 };

			if (strcmp(argv[5], "both") != 0 && strcmp(argv[5], directions[d]) != 0)
				continue;
			hull_msg_raw(&m, tamper ? "(6:tamper" : "(6:impair");
			hull_msg_channel(&m, 1u);
			msg_entry(&m, "direction", directions[d]);
			hull_msg_raw(&m, tamper ? "(5:fault" : "(10:impairment");
			status = tamper ? fault_words(argc - 6, argv + 6, &m)
			                : impairment_words(argc - 6, argv + 6, &m);
			hull_msg_raw(&m, ")");
			msg_entry(&m, "machine", strcmp(argv[4], "all") == 0 ? "*" : argv[4]);
			msg_entry(&m, "name", argv[2]);
			hull_msg_raw(&m, ")");
			if (status == 0 && (m.failed || hull_wire_send(wire.fd, &m) != 0))
				status = 1;
			hull_msg_free(&m);
			if (status == 0)
				status = answered(&wire);
		}
		hull_wire_close(&wire);
		return status;
	}
	{
		hull_msg m = { 0 };

		hull_msg_raw(&m, "(7:segment");
		hull_msg_channel(&m, 1u);
		msg_entry(&m, "name", argv[2]);
		hull_msg_raw(&m, ")");
		status = m.failed || hull_wire_send(wire.fd, &m) != 0;
		hull_msg_free(&m);
	}
	if (status != 0 || hull_wire_read(&wire, &body) != HULL_WIRE_OK) {
		hull_wire_close(&wire);
		fprintf(stderr, "hull: the core went away\n");
		return 1;
	}
	if (!hull_msg_is(&body, "ports")) {
		hull_sexpr_form value;
		char            reason[512] = "an error";

		if (hull_msg_find(&body, "reason", &value))
			hull_msg_string(&body, &value, reason, sizeof reason);
		fprintf(stderr, "hull: %s\n", reason);
		hull_wire_close(&wire);
		return 1;
	}
	hull_sexpr_first(&body, &message);
	hull_sexpr_child(&body, &message, &item);
	for (more = hull_sexpr_next(&body, &item, &item); more;
	     more = hull_sexpr_next(&body, &item, &item)) {
		hull_sexpr_form name;
		hull_sexpr_form field;
		hull_sexpr_form ways[2];
		char            machine[80] = "?";
		int             found = 0;
		int             gone = 0;

		if (item.kind != HULL_SEXPR_LIST || !hull_sexpr_child(&body, &item, &name) ||
		    !hull_sexpr_is(&body, &name, "port"))
			continue;
		for (int go = hull_sexpr_next(&body, &name, &field); go;
		     go = hull_sexpr_next(&body, &field, &field)) {
			hull_sexpr_form key;
			hull_sexpr_form value;

			if (field.kind != HULL_SEXPR_LIST || !hull_sexpr_child(&body, &field, &key))
				continue;
			if (hull_sexpr_is(&body, &key, "machine") && hull_sexpr_next(&body, &key, &value))
				hull_msg_string(&body, &value, machine, sizeof machine);
			else if (hull_sexpr_is(&body, &key, "gone"))
				gone = 1;
			else if (hull_sexpr_is(&body, &key, "out"))
				ways[0] = field, found |= 1;
			else if (hull_sexpr_is(&body, &key, "in"))
				ways[1] = field, found |= 2;
		}
		/* A machine that has left the segment, its counts as it left. */
		if (gone)
			strncat(machine, " (gone)", sizeof machine - strlen(machine) - 1u);
		if (found & 1)
			print_way(&body, &ways[0], machine, "out");
		if (found & 2)
			print_way(&body, &ways[1], machine, "in");
	}
	hull_wire_close(&wire);
	return 0;
}

/* `hull pause ID` and `hull unpause ID`: every process of the machine
 * stopped where it is, or let go on. */
static int pause_of(const char *id, int paused)
{
	hull_wire wire;
	int       status = connect_core(&wire, 0);

	if (status != 0) {
		if (status == 1)
			fprintf(stderr, "hull: no core is running, so no machine is\n");
		return status == 1 ? 1 : 2;
	}
	/* 2: `hull wake ID`, a (sleep true) machine's guest woken (4.11); 3:
	 * `hull stop --power-cut ID`, its power cut (3.15). */
	send_request(&wire, paused == 3 ? "(3:cut" : paused == 2 ? "(4:wake" : paused ? "(5:pause" : "(7:unpause",
	             1u, id, NULL);
	status = answered(&wire);
	hull_wire_close(&wire);
	return status;
}

/* stop, kill, logs and attach: one request about one machine, followed
 * to its end. A Ctrl-C under attach or logs only leaves. `signal_name`
 * is kill's, a name the core checks. */
static int about(const char *command, const char *id, int follow_logs, long timeout_ms,
                 const char *signal_name)
{
	hull_wire wire;
	char      rest[64];
	int       status;

	if ((status = connect_core(&wire, 0)) != 0) {
		if (status == 1)
			fprintf(stderr, "hull: no core is running, so no machine is\n");
		return status == 1 ? 1 : 2;
	}
	if (strcmp(command, "stop") == 0) {
		/* -1, unasked: the machine's own grace. */
		snprintf(rest, sizeof rest, "(10:timeout_ms%zu:%ld)",
		         (size_t)snprintf(NULL, 0, "%ld", timeout_ms), timeout_ms);
		send_request(&wire, "(4:stop", 1u, id, rest);
	} else if (strcmp(command, "kill") == 0) {
		snprintf(rest, sizeof rest, "(6:signal%zu:%s)", strlen(signal_name), signal_name);
		send_request(&wire, "(4:kill", 1u, id, rest);
	} else if (strcmp(command, "logs") == 0) {
		send_request(&wire, "(4:logs", 1u, id,
		             follow_logs ? "(6:follow4:true)" : "(6:follow5:false)");
	} else {
		send_request(&wire, "(6:attach", 1u, id, NULL);
	}
	status = follow(&wire, 1u, NULL);
	hull_wire_close(&wire);
	if (strcmp(command, "attach") == 0)
		return status;
	return status == 125 ? 1 : 0;
}

/* kill's -s: TERM, SIGTERM or term, as the protocol's TERM, or NULL for
 * one too long to be a signal's name. Which signals the core forwards is
 * the core's to say. */
static const char *canonical_signal(const char *given)
{
	static char name[8];
	size_t      n;

	if (strncasecmp(given, "SIG", 3u) == 0)
		given += 3;
	n = strlen(given);
	if (n == 0u || n >= sizeof name)
		return NULL;
	for (size_t i = 0u; i <= n; i++)
		name[i] = (char)toupper((unsigned char)given[i]);
	return name;
}

static void list_engines(const hull_registry *registry)
{
	for (uint32_t i = 0u; i < registry->count; i++) {
		const hull_capabilities *caps = registry->engines[i]->caps;

		printf("%s:", caps->engine_name);
		for (const char *const *c = caps->classes; *c != NULL; c++)
			printf(" %s", *c);
		printf("%s\n", caps->requires_root ? " (runs as root)" : "");
		for (const hull_cap_entry *e = caps->entries; e->field != NULL; e++) {
			printf("  %-28s %s", e->field, e->support == HULL_SUP_NATIVE ? "native" :
			       e->support == HULL_SUP_EMULATED ? "emulated" : "rejected");
			if (e->note != NULL)
				printf(": %s", e->note);
			if (e->accept != NULL && strcmp(e->accept, HULL_MATRIX_ROOT) == 0)
				printf(" (root mode: --accept root:HASH, hull plan --root-hash)");
			else if (e->accept != NULL)
				printf(" (--accept %s)", e->accept);
			printf("\n");
		}
	}
	/* Root mode is there only where its helper is (section 7). */
	{
		const char *helper = getenv("HULL_ROOT_HELPER") != NULL ? getenv("HULL_ROOT_HELPER") :
		                     HULL_ROOT_HELPER_PATH;
		struct stat installed;

		if (stat(helper, &installed) == 0 && (installed.st_mode & S_ISUID) != 0 &&
		    installed.st_uid == 0)
			printf("root mode: %s, setuid root\n", helper);
		else if (access(helper, X_OK) == 0)
			printf("root mode: %s, not setuid root, so it grants only what the user "
			       "could do already\n", helper);
		else
			printf("root mode: not installed (make install-root, as root)\n");
	}
}

/* Split "a,b,c" into `o->backends`, in place. */
static int add_backends(options *o, char *list)
{
	for (char *next = strtok(list, ","); next != NULL; next = strtok(NULL, ",")) {
		if (o->backend_count == MAX_BACKENDS) {
			fprintf(stderr, "hull: at most %u backends\n", MAX_BACKENDS);
			return 0;
		}
		o->backends[o->backend_count++] = next;
	}
	return 1;
}

/* `hull dial`: the far end of `-H`, stdin and stdout joined to this
 * user's core, one started as for any frontend. */
static int dial(void)
{
	int fd = dial_local();

	if (fd < 0 && getenv("XDG_RUNTIME_DIR") != NULL) {
		start_core();
		for (int tries = 0; fd < 0 && tries < 100; tries++) {
			struct timespec pause = { 0, 50000000L };

			nanosleep(&pause, NULL);
			fd = dial_local();
		}
	}
	if (fd < 0) {
		fprintf(stderr, "hull: dial: no core here, and none started\n");
		return 125;
	}
	return hull_dial_pump(fd);
}

/* Whether `command` is a core's to answer, so that -H can mean anything:
 * the store and the rest are this host's, and doing them here under a
 * flag naming another would say what is not so. */
static int remote_command(const char *command)
{
	static const char *const commands[] = {
		"run", "up", "plan", "check", "ps", "runs", "stop", "kill", "logs", "attach", "exec", "stats",
		"pause", "unpause", "wake", "segment", "ssh", "proxy-ssh", "lease", "pool", "reserve", "release",
		NULL
	};

	for (const char *const *c = commands; *c != NULL; c++)
		if (strcmp(*c, command) == 0)
			return 1;
	return 0;
}

/* `hull remote-sources --file FILE [--create] [--backend B]...`, which
 * remote_sources() runs here for a frontend with -H: the spec on stdin,
 * rewritten against this host's store on stdout. Not in the usage: the
 * frontend's, not a person's. */
static int remote_sources_here(int argc, char **argv)
{
	static const char *backends[16];
	unsigned           backend_count = 0u;
	const char        *file = NULL;
	int                create = 0;
	uint8_t           *data = malloc(MAX_FILE);
	size_t             length = 0u;

	for (int i = 2; i < argc; i++) {
		if (strcmp(argv[i], "--file") == 0 && i + 1 < argc)
			file = argv[++i];
		else if (strcmp(argv[i], "--create") == 0)
			create = 1;
		else if (strcmp(argv[i], "--backend") == 0 && i + 1 < argc && backend_count < 16u)
			backends[backend_count++] = argv[++i];
		else
			file = NULL, i = argc;
	}
	if (file == NULL || data == NULL) {
		fprintf(stderr, "hull: remote-sources --file FILE [--create] [--backend B]...\n");
		free(data);
		return 2;
	}
	for (;;) {
		ssize_t n = read(0, data + length, MAX_FILE - length);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		length += (size_t)n;
		if (length >= MAX_FILE) {
			fprintf(stderr, "%s: too large\n", file);
			free(data);
			return 2;
		}
	}
	if (store_sources(file, data, &length, create, backends, backend_count) != 0 ||
	    fwrite(data, 1u, length, stdout) != length) {
		free(data);
		return 2;
	}
	free(data);
	return 0;
}

/* `hull -H URL build [-f FILE] [--check] REF`: the build file's directory,
 * its context, sent to the far host as a tar stream on ssh's stdin, into a
 * directory made there for it and removed after, and built there into the
 * far store; the far build's output and status are this one's. */
static int remote_build(int argc, char **argv)
{
	const char *file = "hull.conf";
	const char *ref = NULL;
	const char *far = getenv("HULL_REMOTE_HULL");
	int         check = 0;
	char        dir[4096];
	char        base[1024];
	char        command[8192];
	size_t      at;
	int         pipe_fds[2];
	pid_t       tar;

	for (int i = 2; i < argc; i++) {
		if (strcmp(argv[i], "-f") == 0 && i + 1 < argc) {
			file = argv[++i];
		} else if (strcmp(argv[i], "--check") == 0) {
			check = 1;
		} else if (argv[i][0] != '-' && ref == NULL) {
			ref = argv[i];
		} else {
			fprintf(stderr, "hull: -H's build takes [-f FILE] [--check] REF\n");
			return 2;
		}
	}
	if (ref == NULL) {
		fprintf(stderr, "hull: build: a REF to build into\n");
		return 2;
	}
	if (access(file, R_OK) != 0) {
		fprintf(stderr, "hull: build: %s: %s\n", file, strerror(errno));
		return 2;
	}
	{
		char scratch[4096];

		snprintf(scratch, sizeof scratch, "%s", file);
		snprintf(base, sizeof base, "%s", basename(scratch));
		snprintf(scratch, sizeof scratch, "%s", file);
		snprintf(dir, sizeof dir, "%s", dirname(scratch));
	}
	if (far == NULL || far[0] == '\0')
		far = "hull";
	at = (size_t)snprintf(command, sizeof command,
	                      "d=$(mktemp -d) && trap 'rm -rf \"$d\"' EXIT && tar -C \"$d\" -xf - && "
	                      "cd \"$d\" && %s build -f ", far);
	at += hull_dial_quote(command + at, sizeof command - at, base);
	if (check && at < sizeof command)
		at += (size_t)snprintf(command + at, sizeof command - at, " --check");
	if (at < sizeof command)
		command[at++] = ' ';
	if (at < sizeof command)
		at += hull_dial_quote(command + at, sizeof command - at, ref);
	if (at >= sizeof command) {
		fprintf(stderr, "hull: build: the names are too long\n");
		return 2;
	}
	fprintf(stderr, "hull: build: sending %s to %s\n", dir, remote.destination);
	if (pipe2(pipe_fds, O_CLOEXEC) != 0)
		return 125;
	tar = fork();
	if (tar == 0) {
		char *argv_tar[] = { "tar", "-C", dir, "-cf", "-", ".", NULL };

		dup2(pipe_fds[1], 1);
		execvp("tar", argv_tar);
		fprintf(stderr, "hull: tar: %s\n", strerror(errno));
		_exit(127);
	}
	if (tar < 0)
		return 125;
	dup2(pipe_fds[0], 0);
	close(pipe_fds[0]);
	close(pipe_fds[1]);
	if (remote.fuzznet) {
		char *words[6] = { "far-build", "-f", base, check ? "--check" : (char *)ref, (char *)ref, NULL };

		return far_command(check ? 5 : 4, words);
	}
	return hull_dial_exec_command(&remote, command);
}

/* The store's commands whose arguments are refs and images, never files
 * of this side: with -H they run on the far host, against its store. */
static int store_command(const char *command)
{
	static const char *const commands[] = { "images", "pull", "push", "tag", "diff", "gc", NULL };

	for (const char *const *c = commands; *c != NULL; c++)
		if (strcmp(*c, command) == 0)
			return 1;
	return 0;
}

/* `hull import [--build-arg NAME=VALUE]... [--target STAGE] DOCKERFILE`. */
static int import_flags(int argc, char **argv)
{
	static hull_build_arg args[HULL_MAX_BUILD_ARGS];
	unsigned              count = 0u;
	const char           *target = NULL;
	int                   i;

	for (i = 2; i + 1 < argc; i += 2) {
		char *eq = strchr(argv[i + 1], '=');

		if (strcmp(argv[i], "--target") == 0) {
			target = argv[i + 1];
		} else if (strcmp(argv[i], "--build-arg") == 0 && eq != NULL &&
		           count < HULL_MAX_BUILD_ARGS) {
			snprintf(args[count].name, sizeof args[count].name, "%.*s",
			         (int)(eq - argv[i + 1]), argv[i + 1]);
			if ((size_t)snprintf(args[count].value, sizeof args[count].value, "%s", eq + 1) >=
			    sizeof args[count].value) {
				fprintf(stderr, "hull: import: --build-arg %s is longer than %zu bytes\n",
				        args[count].name, sizeof args[count].value - 1u);
				return 2;
			}
			count++;
		} else {
			break;
		}
	}
	if (i != argc - 1) {
		usage(stderr);
		return 2;
	}
	return hull_import_build(argv[i], args, count, target);
}

int main(int argc, char **argv)
{
	hull_registry registry;
	options       o;
	const char   *command;
	const char   *reason = NULL;
	const char   *name   = NULL;
	int           check  = 0;
	int           up     = 0;   /* hull up, which is run of a compose file */
	int           detach = 0;
	int           named  = 0;   /* -f given */

	/* Internal: launch_cvd's parent, run as `cvd` by the cuttlefish engine. */
	if (argc >= 3 && strcmp(argv[1], "--hull-cuttlefish-waiter") == 0)
		return hull_cuttlefish_waiter(argv + 2);
	/* And an emulated phone's Bluetooth controller, by the android one. */
	if (argc >= 2 && strcmp(argv[1], "--hull-phone-radio") == 0)
		return hull_phone_radio(argv + 2);
	memset(&o, 0, sizeof o);
	o.wait = -1;
	/* A service account's job, as a CI server runs one, has no login and
	 * so no XDG_RUNTIME_DIR: one is chosen, once, here, for the core and
	 * the engines it starts, and nothing is said of it unless it fails. */
	{
		const char *given = getenv("XDG_RUNTIME_DIR");

		if (given == NULL || given[0] == '\0') {
			char chosen[4096];

			if (hull_runtime_choose(getuid(), hull_runtime_bases, 3u, chosen, sizeof chosen,
			                        runtime_why, sizeof runtime_why) == 0)
				setenv("XDG_RUNTIME_DIR", chosen, 1);
			else
				unsetenv("XDG_RUNTIME_DIR");
		}
	}
	o.file   = "hull.conf";
	o.stream = stdout;
	/* -H URL leads the command, and HULL_HOST says the same, so that a
	 * ProxyCommand this hull writes reaches the same core. */
	{
		const char *url = getenv("HULL_HOST");
		char        why[300];

		if (argc >= 3 && strcmp(argv[1], "-H") == 0) {
			url = argv[2];
			argv[2] = argv[0];
			argv += 2;
			argc -= 2;
		}
		if (url != NULL && url[0] != '\0') {
			if (hull_dial_parse(url, &remote, why, sizeof why) != 0) {
				fprintf(stderr, "hull: %s\n", why);
				return 2;
			}
			remote_given = 1;
			setenv("HULL_HOST", url, 1);
			/* The store's commands that name refs alone run where the
			 * store is: on the far host. */
			if (argc >= 2 && store_command(argv[1]))
				return far_command(argc - 1, argv + 1);
			if (argc >= 2 && strcmp(argv[1], "build") == 0)
				return remote_build(argc, argv);
			if (argc >= 2 && argv[1][0] != '-' && !remote_command(argv[1])) {
				fprintf(stderr, "hull: %s works on this host, whatever -H says: run it there\n",
				        argv[1]);
				return 2;
			}
		}
	}
	if (argc < 2) {
		usage(stderr);
		return 2;
	}
	command = argv[1];
	if (strcmp(command, "--version") == 0) {
		version();
		return 0;
	}
	if (strcmp(command, "--help") == 0 || strcmp(command, "help") == 0) {
		usage(stdout);
		return 0;
	}

	if (strcmp(command, "doctor") == 0 && argc == 2)
		return hull_doctor(runtime_why);
	hull_registry_init(&registry, host_arch());
	if (strcmp(command, "dial") == 0 && argc == 2)
		return dial();
	if (strcmp(command, "store-dial") == 0 && argc == 2)
		return hull_store_dial();
	if (strcmp(command, "far-build") == 0)
		return hull_far_build(argc - 2, argv + 2);
	if (strcmp(command, "broker") == 0 && argc == 3 && argv[2][0] == '/')
		return hull_broker_run(argv[2]);
	if (strcmp(command, "broker-dial") == 0)
		return broker_dial(argc, argv);
	if (strcmp(command, "broker-settle") == 0 && argc == 3)
		return broker_settle(argv[2]);
	if (strcmp(command, "modem-device") == 0 && (argc == 3 || argc == 4))
		return hull_modem_device(argv[2], argc == 4 ? argv[3] : NULL);
	if (strcmp(command, "keeper") == 0 && argc == 3)
		return hull_keeper_run(argv[2]);
	if (strcmp(command, "core") == 0 && argc == 2)
		return hull_core_run(host_arch());
	if (strcmp(command, "ps") == 0 && argc == 2)
		return list_machines(NULL, NULL, 0u);
	if (strcmp(command, "gc") == 0 && argc == 2)
		return collect();
	if (strcmp(command, "commit") == 0 && argc == 4)
		return commit(argv[2], argv[3], NULL, 0);
	if (strcmp(command, "commit") == 0 && argc == 5 && strcmp(argv[2], "--tar") == 0)
		return commit(argv[3], argv[4], NULL, 1);
	if (strcmp(command, "commit") == 0 && argc == 6 && strcmp(argv[2], "--arch") == 0)
		return commit(argv[4], argv[5], argv[3], 0);
	if (strcmp(command, "materialize") == 0 && argc == 4)
		return materialize(argv[2], argv[3]);
	if (strcmp(command, "kernel") == 0 && (argc == 3 || (argc == 5 && strcmp(argv[3], "--arch") == 0)) &&
	    strcmp(argv[2], "fetch") == 0) {
		char why[4400] = "";

		if (hull_kernel_fetch_arch(argc == 5 ? argv[4] : "amd64", why, sizeof why) != 0) {
			fprintf(stderr, "hull: kernel fetch: %s\n", why);
			return 1;
		}
		return 0;
	}
	/* `hull setup freedos [--size MB] [--packages IMAGE] BOOT DIR` (setup.c). */
	if (strcmp(command, "setup") == 0 && argc >= 5 && strcmp(argv[2], "freedos") == 0) {
		char          why[4400] = "";
		unsigned long size = 256ul;
		const char   *packages = NULL;
		int           at = 3;

		while (at + 3 < argc && argv[at][0] == '-') {
			if (strcmp(argv[at], "--size") == 0) {
				char *end = NULL;

				size = strtoul(argv[at + 1], &end, 10);
				if (end == argv[at + 1] || *end != '\0') {
					fprintf(stderr, "hull: setup: --size is the disk's megabytes\n");
					return 2;
				}
			} else if (strcmp(argv[at], "--packages") == 0) {
				packages = argv[at + 1];
			} else {
				break;
			}
			at += 2;
		}
		if (at + 2 != argc) {
			fprintf(stderr, "usage: hull setup freedos [--size MB] [--packages IMAGE] BOOT DIR\n");
			return 2;
		}
		if (hull_setup_freedos(argv[at], argv[at + 1], (unsigned)size, packages, why,
		                       sizeof why) != 0) {
			fprintf(stderr, "hull: setup: %s\n", why);
			return 1;
		}
		printf("%s: hull run -f %s/install.conf installs FreeDOS, unattended, and powers off; "
		       "then hull run -f %s/machine.conf\n", argv[at + 1], argv[at + 1], argv[at + 1]);
		return 0;
	}
	/* `hull setup reactos [--size MB] [--screen] ISO DIR` (setup.c). */
	if (strcmp(command, "setup") == 0 && argc >= 5 && strcmp(argv[2], "reactos") == 0) {
		char          why[4400] = "";
		unsigned long size = 4096ul;
		int           screen = 0;
		int           at = 3;

		while (at < argc - 2 && argv[at][0] == '-') {
			if (strcmp(argv[at], "--size") == 0) {
				char *end = NULL;

				size = strtoul(argv[at + 1], &end, 10);
				if (end == argv[at + 1] || *end != '\0' || size > 65535ul) {
					fprintf(stderr, "hull: setup: --size is the disk's megabytes\n");
					return 2;
				}
				at += 2;
			} else if (strcmp(argv[at], "--screen") == 0) {
				screen = 1;
				at++;
			} else
				break;
		}
		if (at + 2 != argc || argv[at][0] == '-') {
			fprintf(stderr, "usage: hull setup reactos [--size MB] [--screen] ISO DIR\n");
			return 2;
		}
		if (hull_setup_reactos(argv[at], argv[at + 1], (unsigned)size, screen, why, sizeof why) != 0) {
			fprintf(stderr, "hull: setup: %s\n", why);
			return 1;
		}
		printf("%s: hull run -f %s/install.conf installs ReactOS, unattended, and powers off; "
		       "then hull run -f %s/machine.conf\n", argv[at + 1], argv[at + 1], argv[at + 1]);
		return 0;
	}
	/* `hull setup macos [--size GB] --osk FILE VERSION DIR` (setup.c). */
	if (strcmp(command, "setup") == 0 && argc >= 5 && strcmp(argv[2], "macos") == 0) {
		char          why[4400] = "";
		unsigned long size = 64ul;
		const char   *osk = NULL;
		int           at = 3;

		while (at + 1 < argc && strncmp(argv[at], "--", 2u) == 0) {
			if (strcmp(argv[at], "--osk") == 0) {
				osk = argv[at + 1];
			} else if (strcmp(argv[at], "--size") == 0) {
				char *end = NULL;

				size = strtoul(argv[at + 1], &end, 10);
				if (end == argv[at + 1] || *end != '\0' || size < 20ul || size > 8192ul) {
					fprintf(stderr, "hull: setup: --size is the disk's gigabytes, 20 or more\n");
					return 2;
				}
			} else {
				break;
			}
			at += 2;
		}
		if (osk == NULL || at + 2 != argc) {
			fprintf(stderr, "usage: hull setup macos [--size GB] --osk FILE VERSION DIR\n"
			        "  FILE holds Apple's SMC key, your own; VERSION is high-sierra, mojave,\n"
			        "  catalina, big-sur, monterey, ventura, sonoma, sequoia or tahoe\n");
			return 2;
		}
		if (hull_setup_macos(argv[at], argv[at + 1], osk, (unsigned)size, why, sizeof why) != 0) {
			fprintf(stderr, "hull: setup: %s\n", why);
			return 1;
		}
		printf("%s: hull run -f %s/hull.conf; on its screen, in hull-gui, press Space in "
		       "OpenCore's picker and choose RECOVERY (dmg) to install\n", argv[at + 1],
		       argv[at + 1]);
		return 0;
	}
	/* `hull setup msdos [--size MB] FLOPPY DIR` (setup.c). */
	if (strcmp(command, "setup") == 0 && argc >= 5 && strcmp(argv[2], "msdos") == 0) {
		char          why[4400] = "";
		unsigned long size = 256ul;
		int           at = 3;

		if (argc == 7 && strcmp(argv[3], "--size") == 0) {
			char *end = NULL;

			size = strtoul(argv[4], &end, 10);
			if (end == argv[4] || *end != '\0' || size > 65535ul) {
				fprintf(stderr, "hull: setup: --size is the disk's megabytes\n");
				return 2;
			}
			at = 5;
		}
		if (at + 2 != argc) {
			fprintf(stderr, "usage: hull setup msdos [--size MB] FLOPPY DIR\n");
			return 2;
		}
		if (hull_setup_msdos(argv[at], argv[at + 1], (unsigned)size, why, sizeof why) != 0) {
			fprintf(stderr, "hull: setup: %s\n", why);
			return 1;
		}
		printf("%s: hull run -f %s/install.conf installs DOS, unattended, and powers off; "
		       "then hull run -f %s/machine.conf\n", argv[at + 1], argv[at + 1], argv[at + 1]);
		return 0;
	}
	/* `hull setup windows [--index N] [--user NAME] [--drivers VIRTIO-WIN.iso]
	 * ISO DIR` (setup.c). */
	if (strcmp(command, "setup") == 0 && argc >= 5 && strcmp(argv[2], "windows") == 0) {
		char          why[4400] = "";
		unsigned long index = 1ul;
		const char   *user = "hull";
		const char   *drivers = NULL;
		int           virtualbox = 0;
		int           screen = 0;
		int           at = 3;

		for (; at + 2 < argc; at += 2) {
			char *end = NULL;

			/* A flag of no value: the pairs go on from the next. */
			if (strcmp(argv[at], "--virtualbox") == 0) {
				virtualbox = 1;
				at--;
				continue;
			}
			if (strcmp(argv[at], "--screen") == 0) {
				screen = 1;
				at--;
				continue;
			}
			if (strcmp(argv[at], "--index") == 0) {
				index = strtoul(argv[at + 1], &end, 10);
				if (end == argv[at + 1] || *end != '\0' || index == 0ul || index > 99ul) {
					fprintf(stderr, "hull: setup: --index is an edition's number, 1 to 99\n");
					return 2;
				}
			} else if (strcmp(argv[at], "--user") == 0) {
				user = argv[at + 1];
			} else if (strcmp(argv[at], "--drivers") == 0) {
				drivers = argv[at + 1];
			} else {
				break;
			}
		}
		if (at + 2 != argc) {
			fprintf(stderr, "usage: hull setup windows [--index N] [--user NAME] "
			        "[--virtualbox] [--screen] [--drivers VIRTIO-WIN.iso] ISO DIR\n");
			return 2;
		}
		if (hull_setup_windows(argv[at], argv[at + 1], (unsigned)index, user, drivers,
		                       virtualbox, screen, why, sizeof why) != 0) {
			fprintf(stderr, "hull: setup: %s\n", why);
			return 1;
		}
		printf("%s: hull run -f %s/install.conf installs Windows, unattended, and powers off; "
		       "then hull run -f %s/machine.conf\n", argv[at + 1], argv[at + 1], argv[at + 1]);
		return 0;
	}
	if (strcmp(command, "vagrant") == 0 && argc == 6 && strcmp(argv[2], "box") == 0 &&
	    strcmp(argv[3], "add") == 0)
		return vagrant_box_add(argv[4], argv[5]);
	if (strcmp(command, "virtualbox") == 0 && argc == 3 && strcmp(argv[2], "fetch") == 0) {
		char why[4400] = "";

		if (hull_vbox_fetch(why, sizeof why) != 0) {
			fprintf(stderr, "hull: virtualbox fetch: %s\n", why);
			return 1;
		}
		return 0;
	}
	/* The sets of sources.conf: the Android SDK and an image, Cuttlefish's
	 * host package and images (project.md section 5.4). */
	if ((strcmp(command, "android") == 0 || strcmp(command, "cuttlefish") == 0) && argc >= 3 &&
	    strcmp(argv[2], "fetch") == 0 &&
	    (argc == 3 || (argc == 4 && (strcmp(command, "cuttlefish") == 0 ? strcmp(argv[3], "arm64") == 0 :
	                                 strcmp(argv[3], "playstore") == 0 ||
	                                 (argv[3][0] != '\0' && strlen(argv[3]) < 8u &&
	                                  strspn(argv[3], "0123456789") == strlen(argv[3])))))) {
		char why[4400] = "";
		char set[32];

		/* Another Android, by its API level (android-35) or the Play
		 * Store image (android-playstore). */
		snprintf(set, sizeof set, "%s%s%s", command, argc == 4 ? "-" : "", argc == 4 ? argv[3] : "");

		if (hull_sources_fetch(set, why, sizeof why) != 0) {
			fprintf(stderr, "hull: %s fetch: %s\n", command, why);
			return 1;
		}
		return 0;
	}
	if (strcmp(command, "86box") == 0 && argc == 3 && strcmp(argv[2], "fetch") == 0) {
		char why[4400] = "";

		if (hull_86box_fetch(why, sizeof why) != 0) {
			fprintf(stderr, "hull: 86box fetch: %s\n", why);
			return 1;
		}
		return 0;
	}
	/* `hull esp fetch micropython CHIP`: a firmware to make a board with. */
	if (strcmp(command, "esp") == 0 && argc == 5 && strcmp(argv[2], "fetch") == 0 &&
	    strcmp(argv[3], "micropython") == 0) {
		char why[4400] = "";

		if (hull_esp_fetch_micropython(argv[4], why, sizeof why) != 0) {
			fprintf(stderr, "hull: esp fetch micropython: %s\n", why);
			return 1;
		}
		return 0;
	}
	if (strcmp(command, "esp") == 0 && argc == 3 && strcmp(argv[2], "fetch") == 0) {
		char why[4400] = "";

		if (hull_esp_fetch(why, sizeof why) != 0) {
			fprintf(stderr, "hull: esp fetch: %s\n", why);
			return 1;
		}
		return 0;
	}
	/* `hull virtualbox pc WORK AGENT MEMORY CPUS NETWORK FIRMWARE NIC
	 * CHIPSET TPM BOOT SCREEN LINK KEY GPU MODE [TYPE PATH]...`, the
	 * virtualbox-pc engine's. */
	if (strcmp(command, "virtualbox") == 0 && argc >= 18 && argc % 2 == 0 &&
	    strcmp(argv[2], "pc") == 0)
		return hull_vbox_pc(argv[3], argv[4], (const char *const *)argv + 5, argv[17],
		                    argv + 18, (unsigned)(argc - 18) / 2u);
	if (strcmp(command, "virtualbox") == 0 && argc >= 10 && argc % 2 == 0 &&
	    strcmp(argv[2], "host") == 0)
		return hull_vbox_host(argv[3], argv[4], argv[5], argv[6], argv[7], argv[8], argv[9],
		                      argv + 10, (unsigned)(argc - 10) / 2u);
	if (strcmp(command, "sshd") == 0 && (argc == 3 || (argc == 5 && strcmp(argv[3], "--arch") == 0)) &&
	    strcmp(argv[2], "fetch") == 0) {
		char why[4400] = "";

		if (hull_sshd_fetch(argc == 5 ? argv[4] : "amd64", why, sizeof why) != 0) {
			fprintf(stderr, "hull: sshd fetch: %s\n", why);
			return 1;
		}
		return 0;
	}
	if (strcmp(command, "export") == 0 && (argc == 6 || argc == 7) &&
	    strcmp(argv[2], "--bootable") == 0 && strcmp(argv[3], "-f") == 0)
		return export_machine(argv[4], argc == 7 ? argv[5] : NULL, argv[argc - 1]);
	if (strcmp(command, "export") == 0 && argc == 5 && strcmp(argv[2], "--tar") == 0)
		return export_tar(argv[3], argv[4]);
	if (strcmp(command, "export") == 0 && argc == 5 && strcmp(argv[2], "--bootable") == 0)
		return export_bootable(argv[3], argv[4], "/sbin/init", NULL);
	if (strcmp(command, "export") == 0 && argc == 7 && strcmp(argv[2], "--bootable") == 0 &&
	    strcmp(argv[5], "--init") == 0)
		return export_bootable(argv[3], argv[4], argv[6], NULL);
	if (strcmp(command, "export") == 0 && argc == 7 && strcmp(argv[2], "--bootable") == 0 &&
	    strcmp(argv[5], "--host") == 0)
		return export_bootable(argv[3], argv[4], NULL, argv[6]);
	if (strcmp(command, "pack") == 0 && argc == 6 && strcmp(argv[2], "--against") == 0)
		return pack(argv[4], argv[3], argv[5]);
	if (strcmp(command, "inspect") == 0 && argc == 3)
		return inspect(argv[2]);
	if (strcmp(command, "pack") == 0 && argc == 4)
		return pack(argv[2], NULL, argv[3]);
	if (strcmp(command, "unpack") == 0 && argc == 4)
		return unpack(argv[2], argv[3]);
	if (strcmp(command, "reserve") == 0 && argc >= 3)
		return reserve(argc, argv);
	if (strcmp(command, "release") == 0 && argc == 3)
		return release(argv[2]);
	if ((strcmp(command, "pool") == 0 || strcmp(command, "lease") == 0) && argc >= 3 &&
	    strcmp(argv[2], "ls") == 0) {
		int         pools = strcmp(command, "pool") == 0;
		int         json = 0;
		const char *name = NULL;

		for (int i = 3; i < argc; i++) {
			if (strcmp(argv[i], "--json") == 0)
				json = 1;
			else if (pools && argv[i][0] != '-' && name == NULL)
				name = argv[i];
			else
				return usage(stderr), 2;
		}
		return name != NULL ? pool_members(name, json) : list_of(pools, json);
	}
	/* pools.conf changed where the change is (section 4.12): a host put
	 * in a pool, or changed; a member or a pool taken out. */
	if (strcmp(command, "pool") == 0 && argc >= 3 && strcmp(argv[2], "host") == 0) {
		long  capacity = 1;
		char *end = NULL;
		char  why[700];

		if (argc == 8 && strcmp(argv[6], "--capacity") == 0)
			capacity = strtol(argv[7], &end, 10);
		if ((argc != 6 && argc != 8) || (argc == 8 && (end == argv[7] || *end != '\0'))) {
			usage(stderr);
			return 2;
		}
		if (hull_pool_edit_host(argv[3], argv[4], argv[5], capacity, why, sizeof why) != 0) {
			fprintf(stderr, "hull: pool host: %s\n", why);
			return 1;
		}
		return 0;
	}
	if (strcmp(command, "pool") == 0 && argc >= 3 && strcmp(argv[2], "remove") == 0) {
		char why[700];

		if (argc != 4 && argc != 5) {
			usage(stderr);
			return 2;
		}
		if (hull_pool_edit_remove(argv[3], argc == 5 ? argv[4] : NULL, why, sizeof why) != 0) {
			fprintf(stderr, "hull: pool remove: %s\n", why);
			return 1;
		}
		return 0;
	}
	if (strcmp(command, "images") == 0 && argc == 2)
		return images();
	if (strcmp(command, "remote-sources") == 0)
		return remote_sources_here(argc, argv);
	if (strcmp(command, "diff") == 0 && argc == 4)
		return diff(argv[2], argv[3]);
	if (strcmp(command, "tag") == 0 && argc == 4 && strcmp(argv[2], "-d") == 0)
		return untag(argv[3]);
	if (strcmp(command, "tag") == 0 && argc == 4)
		return tag(argv[2], argv[3]);
	if (strcmp(command, "push") == 0 && argc == 4)
		return push(argv[2], argv[3], 0);
	if (strcmp(command, "push") == 0 && argc == 5 && strcmp(argv[2], "--objects") == 0)
		return push(argv[3], argv[4], 1);
	if (strcmp(command, "pull") == 0 && (argc == 4 || argc == 5) &&
	    strcmp(argv[2], "--objects") == 0)
		return pull(argv[3], argc == 5 ? argv[4] : argv[3], NULL, 1);
	if (strcmp(command, "pull") == 0 && argc >= 5 && strcmp(argv[2], "--arch") == 0 &&
	    argc <= 6)
		return pull(argv[4], argc == 6 ? argv[5] : argv[4], argv[3], 0);
	if (strcmp(command, "load") == 0 && (argc == 3 || argc == 4))
		return load(argv[2], argc == 4 ? argv[3] : NULL);
	if (strcmp(command, "pull") == 0 && (argc == 3 || argc == 4))
		return pull(argv[2], argc == 4 ? argv[3] : argv[2], NULL, 0);
	if (strcmp(command, "runs") == 0) {
		static options wanted;
		int            json = 0;
		int            all = 0;
		int            summary = 0;

		for (int i = 2; i < argc; i++) {
			if (strcmp(argv[i], "--json") == 0)
				json = 1;
			else if (strcmp(argv[i], "--summary") == 0)
				summary = 1;
			else if (strcmp(argv[i], "--all") == 0)
				all = 1;
			else if (strcmp(argv[i], "--label") == 0 && i + 1 < argc && strchr(argv[i + 1], '=') != NULL &&
			         wanted.label_count < HULL_MAX_LABELS)
				wanted.labels[wanted.label_count++] = argv[++i];
			else {
				usage(stderr);
				return 2;
			}
		}
		return list_runs(&wanted, json && !summary, all || json || summary, summary);
	}
	if (strcmp(command, "manifest") == 0 && argc == 4 && strcmp(argv[2], "show") == 0)
		return show_manifest(argv[3]);
	if (strcmp(command, "manifest") == 0 && argc == 5 && strcmp(argv[2], "composefs") == 0)
		return composefs_manifest(argv[3], argv[4]);
	if (strcmp(command, "manifest") == 0 && (argc == 3 || argc == 4) &&
	    strcmp(argv[2], "compile") == 0)
		return compile_manifest(argc == 4 ? argv[3] : NULL);
	if (strcmp(command, "snapshot") == 0 && argc == 4 && strcmp(argv[2], "ls") == 0)
		return snapshot("ls", argv[3], NULL);
	if (strcmp(command, "snapshot") == 0 && argc == 5 &&
	    (strcmp(argv[2], "take") == 0 || strcmp(argv[2], "restore") == 0 ||
	     strcmp(argv[2], "delete") == 0))
		return snapshot(argv[2], argv[3], argv[4]);
	if (strcmp(command, "board") == 0 && argc == 4 && strcmp(argv[2], "ls") == 0)
		return board_list(argv[3]);
	if (strcmp(command, "board") == 0 && argc == 4 && strcmp(argv[2], "fix") == 0) {
		if (hull_hw_fix(argv[3]) != 0) {
			fprintf(stderr, "hull: board fix: %s is not marked broken\n", argv[3]);
			return 1;
		}
		return 0;
	}
	/* A Windows disk made to boot on the controller hull gives it -- a
	 * write into the user's disk, so asked for by name, never implied. */
	if (strcmp(command, "media") == 0 && (argc == 5 || argc == 6) && strcmp(argv[2], "boot-driver") == 0) {
		char why[1024];
		int  discard = argc == 6 && strcmp(argv[5], "--discard-windows-state") == 0;

		if (argc == 6 && !discard) {
			fprintf(stderr, "hull: media boot-driver: %s is not --discard-windows-state\n", argv[5]);
			return 2;
		}
		if (hull_boot_driver(argv[3], argv[4], discard, why, sizeof why) != 0) {
			fprintf(stderr, "hull: media boot-driver: %s\n", why);
			return 1;
		}
		return 0;
	}
	if (strcmp(command, "media") == 0 && argc == 4 && strcmp(argv[2], "verify") == 0)
		return media_verify(argv[3]);
	if (strcmp(command, "media") == 0 && (argc == 5 || argc == 6) && strcmp(argv[2], "change") == 0)
		return media_change(argv[3], argv[4], argc == 6 ? argv[5] : NULL);
	if (strcmp(command, "key") == 0 && argc >= 4 && argv[2][0] != '-')
		return key_in(argv[2], argv + 3, argc - 3);
	if (strcmp(command, "type") == 0 && argc == 4 && argv[2][0] != '-')
		return type_in(argv[2], argv[3]);
	if (strcmp(command, "line") == 0 && (argc == 3 || (argc == 5 && strcmp(argv[3], "--wait") == 0)) &&
	    argv[2][0] != '-')
		return line_attach(argv[2], argc == 5 ? strtod(argv[4], NULL) : 1.0);
	if (strcmp(command, "can") == 0 && argc >= 3 && argv[2][0] != '-')
		return hull_can(argc, argv);
	if (strcmp(command, "screenshot") == 0 && argc == 4 && argv[2][0] != '-')
		return screenshot_of(argv[2], argv[3]);
	if (strcmp(command, "cuts") == 0)
		return hull_cuts(argc, argv);
	if (strcmp(command, "fleet") == 0)
		return hull_fleet(argc, argv);
	if (strcmp(command, "disk") == 0 && argc == 5 && strcmp(argv[2], "write") == 0)
		return disk_write(argv[3], argv[4]);
	if (strcmp(command, "media") == 0 && argc == 5 && strcmp(argv[2], "export") == 0)
		return media_export(argv[3], argv[4]);
	if ((strcmp(command, "media") == 0 && argc == 5 && strcmp(argv[2], "import") == 0) ||
	    (strcmp(command, "import") == 0 && argc == 4))
		return media_import(argv[argc - 2], argv[argc - 1]);
	if (strcmp(command, "import") == 0 && argc == 5 && strcmp(argv[2], "--machine") == 0) {
		if (!hull_vmconf_is_file(argv[3])) {
			fprintf(stderr, "hull: import --machine takes a .vbox, .vmx, .ovf or .ova, "
			        "not %s\n", argv[3]);
			return 2;
		}
		return hull_vmconf_import(argv[3], argv[4], stderr) == 0 ? 0 : 1;
	}
	if (strcmp(command, "import") == 0 && argc >= 5 && strncmp(argv[2], "--", 2u) == 0)
		return import_flags(argc, argv);
	if (strcmp(command, "import") == 0 && argc == 3)
		return hull_import(argv[2]);
	if (strcmp(command, "proxy-ssh") == 0 && argc == 3)
		return proxy_ssh(argv[2]);
	if (strcmp(command, "ssh-config") == 0 && argc == 2)
		return ssh_config(0);
	if (strcmp(command, "ssh-config") == 0 && argc == 3 && strcmp(argv[2], "--remove") == 0)
		return ssh_config(1);
	if (strcmp(command, "exec") == 0) {
		int at  = 2;
		int tty = 0;
		int first;

		if (argc > at && strcmp(argv[at], "-t") == 0) {
			tty = 1;
			at++;
		}
		if (argc <= at + 1 || argv[at][0] == '-') {
			usage(stderr);
			return 125;
		}
		first = at + 1;
		if (strcmp(argv[first], "--") == 0)
			first++;
		if (first >= argc) {
			usage(stderr);
			return 125;
		}
		return exec_in(argv[at], argv + first, argc - first, tty, 0u);
	}
	if (strcmp(command, "stop") == 0 && argc == 4 && strcmp(argv[2], "--power-cut") == 0 &&
	    argv[3][0] != '-')
		return pause_of(argv[3], 3);
	if ((strcmp(command, "stop") == 0 || strcmp(command, "attach") == 0 ||
	     strcmp(command, "logs") == 0 || strcmp(command, "kill") == 0) && argc >= 3) {
		const char *id          = NULL;
		const char *signal_name = "KILL";
		int         follow      = 0;
		long        timeout     = -1;
		int         save        = 0;

		for (int i = 2; i < argc; i++) {
			if (strcmp(command, "logs") == 0 && strcmp(argv[i], "-f") == 0)
				follow = 1;
			else if (strcmp(command, "stop") == 0 && strcmp(argv[i], "--save") == 0)
				save = 1;
			else if (strcmp(command, "stop") == 0 && strcmp(argv[i], "--timeout") == 0 &&
			         i + 1 < argc) {
				char *end = NULL;

				/* Not one it half reads: 5m as 5 s kills a database at its
				 * checkpoint, and no number at all is no grace. */
				timeout = strtol(argv[++i], &end, 10);
				if (end == argv[i] || *end != '\0' || timeout < 0 || timeout > LONG_MAX / 1000L) {
					fprintf(stderr, "hull: stop --timeout is a number of seconds, not %s\n", argv[i]);
					return 2;
				}
				timeout *= 1000L;
			} else if (strcmp(command, "kill") == 0 && strcmp(argv[i], "-s") == 0 &&
			         i + 1 < argc)
				signal_name = canonical_signal(argv[++i]);
			else if (argv[i][0] != '-' && id == NULL)
				id = argv[i];
			else {
				id = NULL;
				break;
			}
		}
		if (id == NULL || signal_name == NULL || (save && timeout >= 0)) {
			usage(stderr);
			return 2;
		}
		/* VirtualBox's Save the machine state: a PC's memory and disks
		 * kept as a snapshot, hull-saved, then the machine powered off
		 * at once, the guest never told; its next start resumes there
		 * (engine/pc.c, saved_state). */
		if (save) {
			int saved = snapshot_running("take", id, "hull-saved");

			if (saved != 0)
				return saved;
			return about("kill", id, 0, -1, "KILL");
		}
		return about(command, id, follow, timeout, signal_name);
	}

	if (strcmp(command, "segment") == 0)
		return segment_command(argc, argv);
	if (strcmp(command, "air") == 0)
		return air_command(argc, argv);
	if ((strcmp(command, "pause") == 0 || strcmp(command, "unpause") == 0) && argc == 3 &&
	    argv[2][0] != '-')
		return pause_of(argv[2], command[0] == 'p');
	if (strcmp(command, "wake") == 0 && argc == 3 && argv[2][0] != '-')
		return pause_of(argv[2], 2);
	if (strcmp(command, "stats") == 0) {
		const char *id = NULL;
		int         guest = 0;
		long        over = 0;

		for (int i = 2; i < argc; i++) {
			if (strcmp(argv[i], "--guest") == 0) {
				guest = 1;
			} else if (strcmp(argv[i], "--over") == 0 && i + 1 < argc) {
				char *end = NULL;

				over = strtol(argv[++i], &end, 10);
				if (end == argv[i] || *end != '\0' || over < 1 || over > 3600) {
					fprintf(stderr, "hull: stats --over takes 1 to 3600 seconds\n");
					return 2;
				}
			} else if (argv[i][0] != '-' && id == NULL) {
				id = argv[i];
			} else {
				usage(stderr);
				return 2;
			}
		}
		if (id == NULL) {
			usage(stderr);
			return 2;
		}
		return stats_of(id, over, guest);
	}
	if (strcmp(command, "ssh") == 0 && argc == 3 && argv[2][0] != '-')
		return ssh_into(argv[2]);

	/* Planning needs the engines' declarations, not their operations,
	 * which run in the core: nothing here reports to a core. */
	if (hull_registry_add(&registry, hull_engine_docker(NULL), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_add(&registry, hull_engine_qemu(NULL), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_add(&registry, hull_engine_virtualbox(NULL), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_add(&registry, hull_engine_chroot(NULL), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_add(&registry, hull_engine_dosbox(NULL), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_add(&registry, hull_engine_nes(NULL), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_add(&registry, hull_engine_genesis(NULL), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_add(&registry, hull_engine_apple2(NULL), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_add(&registry, hull_engine_dosemu(NULL), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_add(&registry, hull_engine_hw(NULL), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_add(&registry, hull_engine_qemu_pc(NULL), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_add(&registry, hull_engine_86box(NULL), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_add(&registry, hull_engine_virtualbox_pc(NULL), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_add(&registry, hull_engine_android_emulator(NULL), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_add(&registry, hull_engine_cuttlefish(NULL), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_add(&registry, hull_engine_android_device(NULL), &reason) != HULL_REGISTRY_OK ||
	    hull_registry_set_default(&registry, "ns", "chroot") != HULL_REGISTRY_OK ||
	    hull_registry_set_default(&registry, "pc", "qemu-pc") != HULL_REGISTRY_OK) {
		fprintf(stderr, "hull: a built-in engine is refused: %s\n", reason);
		return 2;
	}
	if (apply_policy(&registry) != 0)
		return 2;

	if (strcmp(command, "engines") == 0 && argc == 2) {
		list_engines(&registry);
		return 0;
	}
	/* `hull up` is `hull run` of the compose file beside it, section 9's
	 * compose dialect, or of the file -f names. */
	if (strcmp(command, "up") == 0) {
		command = "run";
		o.file  = NULL;
		up      = 1;
	}
	if (strcmp(command, "down") == 0) {
		const char *file = argc == 4 && strcmp(argv[2], "-f") == 0 ? argv[3] :
		                   argc == 2 ? compose_file() : NULL;

		if (argc != 2 && file == NULL) {
			usage(stderr);
			return 2;
		}
		if (file == NULL) {
			fprintf(stderr, "hull: down: no compose file here; -f names one\n");
			return 125;
		}
		return down(file);
	}
	if (strcmp(command, "plan") != 0 && strcmp(command, "check") != 0 &&
	    strcmp(command, "run") != 0 && strcmp(command, "build") != 0 &&
	    strcmp(command, "systemd") != 0) {
		usage(stderr);
		return 2;
	}
	for (int i = 2; i < argc; i++) {
		const char *arg = argv[i];

		if (strcmp(arg, "-f") == 0 && i + 1 < argc) {
			/* A second compose file, and on, is laid over the first. */
			if (!named) {
				o.file = argv[++i];
				named = 1;
			} else if (o.over_count < HULL_MAX_OVER) {
				o.over[o.over_count++] = argv[++i];
			} else {
				fprintf(stderr, "hull: at most %u files over the first\n", HULL_MAX_OVER);
				return 2;
			}
		} else if ((strcmp(arg, "-d") == 0 || strcmp(arg, "--detach") == 0) && up) {
			detach = 1;
		} else if (strcmp(arg, "--backend") == 0 && i + 1 < argc) {
			if (!add_backends(&o, argv[++i]))
				return 2;
		} else if (strcmp(arg, "--phone") == 0 && i + 1 < argc &&
		           (strcmp(command, "run") == 0 || strcmp(command, "plan") == 0)) {
			o.phone = argv[++i];
		} else if (strcmp(arg, "--accept") == 0 && i + 1 < argc) {
			if (o.token_count == MAX_TOKENS) {
				fprintf(stderr, "hull: at most %u tokens\n", MAX_TOKENS);
				return 2;
			}
			o.tokens[o.token_count++] = argv[++i];
		} else if (strcmp(arg, "--profile") == 0 && i + 1 < argc && strcmp(argv[1], "up") == 0) {
			/* Compose's own variable, which the dialect reads. */
			const char *had = getenv("COMPOSE_PROFILES");
			char        list[512];

			snprintf(list, sizeof list, "%s%s%s", had != NULL ? had : "",
			         had != NULL ? "," : "", argv[++i]);
			setenv("COMPOSE_PROFILES", list, 1);
		} else if (strcmp(arg, "--exit-code-from") == 0 && i + 1 < argc &&
		           strcmp(argv[1], "up") == 0) {
			o.exit_from = argv[++i];
		} else if (strcmp(arg, "--abort-on-container-exit") == 0 && strcmp(argv[1], "up") == 0) {
			o.until_exit = 1;
		} else if (strcmp(arg, "--explain") == 0 && strcmp(command, "plan") == 0) {
			o.explain = 1;
		} else if (strcmp(arg, "--resolved") == 0 && strcmp(command, "plan") == 0) {
			o.resolved = 1;
		} else if (strcmp(arg, "--root-hash") == 0 && strcmp(command, "plan") == 0) {
			o.root_hash = 1;
		} else if (strcmp(arg, "--wait") == 0 && i + 1 < argc && strcmp(command, "run") == 0) {
			if ((o.wait = seconds_of(argv[++i])) <= 0) {
				fprintf(stderr, "hull: --wait is a duration: 30s, 5m, 2h\n");
				return 2;
			}
		} else if (strcmp(arg, "--no-wait") == 0 && strcmp(command, "run") == 0) {
			o.wait = 0;
		} else if (strcmp(arg, "--label") == 0 && i + 1 < argc && strcmp(command, "run") == 0) {
			const char *label = argv[++i];

			if (strchr(label, '=') == NULL || label[0] == '=' || o.label_count == HULL_MAX_LABELS) {
				fprintf(stderr, "hull: --label is KEY=VALUE, %u at most\n", HULL_MAX_LABELS);
				return 2;
			}
			o.labels[o.label_count++] = label;
		} else if (strcmp(arg, "--lease") == 0 && i + 1 < argc && strcmp(command, "run") == 0) {
			o.lease = argv[++i];
		} else if (strcmp(arg, "--check") == 0 && strcmp(command, "build") == 0) {
			check = 1;
		} else if ((strcmp(command, "run") == 0 || strcmp(command, "build") == 0 ||
		            strcmp(command, "systemd") == 0) && arg[0] != '-' && name == NULL) {
			name = arg;
		} else {
			usage(stderr);
			return 2;
		}
	}
	/* Run as root, hull is root already: what root mode would honour is
	 * honoured without a listing (section 7). */
	if (geteuid() == 0 && o.token_count < MAX_TOKENS)
		o.tokens[o.token_count++] = HULL_MATRIX_ROOT_SELF;
	if (strcmp(command, "check") != 0 && o.backend_count > 1u) {
		fprintf(stderr, "hull: %s takes one backend; check takes several\n", command);
		return strcmp(command, "run") == 0 ? 125 : 2;
	}
	for (unsigned i = 0u; i < o.over_count; i++)
		if (!hull_import_is_compose(o.over[i]) || !hull_import_is_compose(o.file)) {
			fprintf(stderr, "hull: %s: only a compose file is laid over another, and only over one\n",
			        o.over[i]);
			return 2;
		}
	/* The directory's own, with the override beside it, as compose has it
	 * where no -f is given. */
	if (o.file == NULL && (o.file = compose_file()) != NULL && hull_import_is_compose(o.file)) {
		static const char *const beside[] = {
			"compose.override.yaml", "compose.override.yml", "docker-compose.override.yaml",
			"docker-compose.override.yml"
		};

		for (size_t i = 0u; i < sizeof beside / sizeof beside[0] && o.over_count == 0u; i++)
			if (access(beside[i], F_OK) == 0)
				o.over[o.over_count++] = beside[i];
	}
	hull_import_lay_over(o.over, o.over_count);
	if (o.file == NULL) {
		fprintf(stderr, "hull: up: no compose.yaml, compose.yml, docker-compose.yaml, "
		        "docker-compose.yml or Vagrantfile here; -f names one\n");
		return 125;
	}
	/* A machine of a pool of hosts is placed on one first, which may make
	 * it the far host's as -H does (section 4.12). */
	if (strcmp(command, "run") == 0 && !up && !remote_given && o.lease == NULL &&
	    !hull_import_is_compose(o.file) && !hull_vagrant_is_file(o.file)) {
		int status = place_run(&o, name);

		if (status != 0)
			return status;
	}
	/* A file read here, its relative paths meaning the far directory's:
	 * the same directory rsync'd there, section 4.10. */
	o.base = remote_given && remote.dir[0] != '\0' ? strdup(remote.dir) : base_of(o.file);
	if (o.base == NULL) {
		fprintf(stderr, "%s: %s\n", o.file, strerror(errno));
		return strcmp(command, "run") == 0 ? 125 : 2;
	}
	if (strcmp(command, "run") == 0) {
		o.stream = stderr;
		if (hull_import_is_compose(o.file) &&
		    (compose_builds(&o, &registry) != 0 || compose_pulls(&o) != 0))
			return 125;
		if (hull_vagrant_is_file(o.file) && vagrant_builds(&o, &registry) != 0)
			return 125;
		if (detach && (name != NULL || !hull_import_is_compose(o.file))) {
			fprintf(stderr, "hull: up: -d is for a compose file whole: a machine of its own goes on "
			        "without its terminal by (on_disconnect keep)\n");
			return 2;
		}
		/* Held, for `hull down`, where it is the whole file that is up. */
		if (up && name == NULL) {
			int ended;

			if (up_begin(o.file, detach, &ended) != 0)
				return ended;
		}
		{
			int status = run(&o, &registry, name);

			/* Placed on a host that could not run it, hull saying so and
			 * not its workload: the next host of the pool (section 4.12). */
			while (is_placed && status == 69 && host_unavailable &&
			       tried_count < sizeof tried / sizeof tried[0]) {
				snprintf(tried[tried_count++], sizeof tried[0], "%s", placing);
				host_unavailable = 0;
				if ((status = place_run(&o, name)) != 0)
					return status;
				o.base = remote_given && remote.dir[0] != '\0' ? strdup(remote.dir) : base_of(o.file);
				if (o.base == NULL)
					return 125;
				status = run(&o, &registry, name);
			}
			return status;
		}
	}
	if (strcmp(command, "systemd") == 0)
		return systemd_unit(&o, name);
	if (strcmp(command, "build") == 0) {
		if (name == NULL) {
			fprintf(stderr, "hull: build names the ref it makes: hull build [-f FILE] REF\n");
			return 2;
		}
		o.stream = stderr;
		return build_file(&o, &registry, name, check);
	}
	if (strcmp(command, "check") == 0 && o.backend_count == 0u) {
		fprintf(stderr, "hull: check needs --backend, the backends to hold the spec to\n");
		return 2;
	}
	return resolve_all(&o, &registry);
}
