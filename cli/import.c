/*
 * hull import FILE -- a Dockerfile to a (build ...) form (section 9, J.6),
 * on stdout, one-way and best-effort: what it cannot translate faithfully
 * it says in a `;` comment in the output, which stays a valid spec, rather
 * than dropping it silently. Section 3.6's step.env, step.workdir and
 * build.runtime exist for this: a Dockerfile's ENV and WORKDIR affect every
 * later instruction and the final image, so each becomes the following
 * steps' per-step env and workdir and the build's runtime; CMD, ENTRYPOINT,
 * EXPOSE, USER, VOLUME and STOPSIGNAL become the runtime.
 *
 * Each stage before the last is a (stage ...) of the form, the last the
 * build itself: a FROM naming a stage is its `stage:NAME` base, and COPY
 * --from a copy from its tree. A foreign image, `hull import IMAGE DIR`, is
 * engine/media.c's.
 *
 * A compose file is translated the same way to a (machines ...) form, and
 * is also section 9's compose dialect: hull_import_compose() gives the
 * form to the planner in place of a file, each note said on stderr as
 * well, so that `hull up` and `-f compose.yaml` run it with no step
 * between and nothing it leaves out goes unsaid.
 */
#define _GNU_SOURCE

#include <ctype.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <arpa/inet.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "import.h"
#include "user.h"
#include "yaml.h"

#define MAX_ENV   128
#define MAX_WORDS 1024      /* of one instruction */
#define MAX_VALUE 8192      /* an ENV's or ARG's */

/* Where a translation for the dialect says its notes, and of which file;
 * NULL for `hull import`, whose notes are in what it prints. */
static FILE       *warnings;
static const char *warned_path;
static int         unrunnable;
#define LINE_CAP  (1u << 20)

typedef struct sb {
	char  *data;
	size_t len;
	size_t cap;
	int    bad;
} sb;

static void sb_add(sb *b, const char *s, size_t n)
{
	if (b->bad)
		return;
	if (b->len + n + 1u > b->cap) {
		size_t cap = b->cap ? b->cap * 2u : 256u;
		char  *grown;

		while (cap < b->len + n + 1u)
			cap *= 2u;
		if ((grown = realloc(b->data, cap)) == NULL) {
			b->bad = 1;
			return;
		}
		b->data = grown;
		b->cap  = cap;
	}
	memcpy(b->data + b->len, s, n);
	b->len += n;
	b->data[b->len] = '\0';
}

static void sb_str(sb *b, const char *s)
{
	sb_add(b, s, strlen(s));
}

/* `s` as a hull string literal (A.1's readable: " \ \n \t escaped). */
static void sb_quoted(sb *b, const char *s)
{
	sb_str(b, "\"");
	for (; *s != '\0'; s++) {
		if (*s == '"' || *s == '\\')
			sb_add(b, (char[]){ '\\', *s }, 2u);
		else if (*s == '\n')
			sb_str(b, "\\n");
		else if (*s == '\t')
			sb_str(b, "\\t");
		else
			sb_add(b, s, 1u);
	}
	sb_str(b, "\"");
}

/* The instruction's argument with leading and trailing space removed. */
static char *trim(char *s)
{
	char *end;

	while (*s == ' ' || *s == '\t')
		s++;
	end = s + strlen(s);
	while (end > s && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r'))
		*--end = '\0';
	return s;
}

/* The four hex digits of a \u escape at `s`, or -1. */
static long hex_four(const char *s)
{
	long value = 0;

	for (int i = 0; i < 4; i++) {
		if (!isxdigit((unsigned char)s[i]))
			return -1;
		value = value * 16 + (isdigit((unsigned char)s[i]) ? s[i] - '0' :
		                      tolower((unsigned char)s[i]) - 'a' + 10);
	}
	return value;
}

/* The JSON escape at `*s`, a backslash, decoded to `out` as at most four
 * bytes, `*s` left past it: their count, or -1 where JSON has no such. A
 * control byte but a newline and a tab, which no string of a spec's holds,
 * stays the escape it was written as, 0 returned and `*s` as it was. */
static int json_escape(const char **s, char *out)
{
	static const char names[] = "\"\\/nt";
	static const char means[] = "\"\\/\n\t";
	const char       *c = *s + 1;
	const char       *named = *c != '\0' ? strchr(names, *c) : NULL;
	unsigned long     point;
	long              low;

	if (named != NULL) {
		out[0] = means[named - names];
		*s += 2;
		return 1;
	}
	if (*c == 'b' || *c == 'f' || *c == 'r')
		return 0;
	if (*c != 'u' || hex_four(c + 1) < 0)
		return -1;
	point = (unsigned long)hex_four(c + 1);
	if (point >= 0xd800u && point < 0xdc00u && c[5] == '\\' && c[6] == 'u' &&
	    (low = hex_four(c + 7)) >= 0xdc00 && low < 0xe000) {
		point = 0x10000u + ((point - 0xd800u) << 10) + (unsigned long)(low - 0xdc00);
		*s += 6;
	} else if (point >= 0xd800u && point < 0xe000u) {
		point = 0xfffdu;
	}
	if ((point < 0x20u && point != '\n' && point != '\t') || point == 0x7fu)
		return 0;
	*s += 6;
	if (point < 0x80u) {
		out[0] = (char)point;
		return 1;
	}
	if (point < 0x800u) {
		out[0] = (char)(0xc0u | point >> 6);
		out[1] = (char)(0x80u | (point & 0x3fu));
		return 2;
	}
	if (point < 0x10000u) {
		out[0] = (char)(0xe0u | point >> 12);
		out[1] = (char)(0x80u | (point >> 6 & 0x3fu));
		out[2] = (char)(0x80u | (point & 0x3fu));
		return 3;
	}
	out[0] = (char)(0xf0u | point >> 18);
	out[1] = (char)(0x80u | (point >> 12 & 0x3fu));
	out[2] = (char)(0x80u | (point >> 6 & 0x3fu));
	out[3] = (char)(0x80u | (point & 0x3fu));
	return 4;
}

/* A JSON array of strings, `["a","b"]`, Docker's exec form, and nothing
 * after it: the count, and `args` pointing into `s`, which it rewrites in
 * place. -1 where `s` is not one, `s` then as it was: `[ "$A" = 1 ] && x`
 * is a line for the shell, as Docker takes one that is no JSON. */
static int exec_form(char *s, char **args, int max)
{
	/* Read through first and rewritten only once it is known to be one. */
	for (int writing = 0;; writing++) {
		const char *c = trim(s);
		int         n = 0;

		if (*c++ != '[')
			return -1;
		for (;;) {
			char *out;

			c += strspn(c, " \t");
			if (*c == ']' && n == 0)
				break;
			if (*c != '"' || n == max)
				return -1;
			c++;
			out = s + (c - s);
			if (writing)
				args[n] = out;
			n++;
			while (*c != '"') {
				char decoded[4];
				int  length = 1;

				if (*c == '\0')
					return -1;
				decoded[0] = *c;
				if (*c != '\\')
					c++;
				else if ((length = json_escape(&c, decoded)) < 0)
					return -1;
				if (length == 0) {          /* left as it is written */
					length = c[1] == 'u' ? 6 : 2;
					if (writing)
						memmove(out, c, (size_t)length);
					c += length;
				} else if (writing) {
					memcpy(out, decoded, (size_t)length);
				}
				out += length;
			}
			c++;
			if (writing)
				*out = '\0';
			c += strspn(c, " \t");
			if (*c == ']')
				break;
			if (*c++ != ',')
				return -1;
		}
		if (c[1 + strspn(c + 1, " \t")] != '\0')
			return -1;
		if (writing)
			return n;
	}
}

#define MAX_STAGES 32u
#define MAX_ARGS   64u

/* An ARG: its name, and its value, or NULL where it has none. */
typedef struct build_arg {
	char name[128];
	char value[MAX_VALUE];
	int  given;
} build_arg;

/* What a build was given from outside, `--build-arg` or compose's args:
 * and target:, for the next import_dockerfile(). */
static const hull_build_arg *given_args;
static unsigned              given_count;
static const char           *given_target;

typedef struct build {
	char      user[128];    /* the USER in force for a RUN, or "" for root */
	sb       steps;        /* each (step ...) as it is met */
	char     env_name[MAX_ENV][256];
	char     env_value[MAX_ENV][MAX_VALUE];
	unsigned env_count;
	char     workdir[4096];   /* "" until a WORKDIR, then absolute */
	sb       shell;           /* SHELL's words, each for a shell, or none */
	sb       binds;           /* the next RUN's bind mounts, as a step's copies */
	sb       discards;        /* and where they were, to be gone after it */
	int      had_from;
	int      failed;          /* said: what is made is not the Dockerfile's */
	unsigned step_no;
	char     stage[MAX_STAGES][128];  /* each stage's name so far, or its number */
	char     stage_number[MAX_STAGES][16];
	unsigned stage_count;
	build_arg global[MAX_ARGS];   /* before the first FROM: FROM's alone */
	unsigned  global_count;
	build_arg arg[MAX_ARGS];      /* this stage's */
	unsigned  arg_count;
	/* Images a COPY --from names that are no stage: each a stage of its
	 * own, image-N, its base the image and no steps, built before the rest. */
	sb        images;
	char      image[MAX_STAGES][256];
	char      image_stage_name[MAX_STAGES][16];
	unsigned  image_count;
} build;

/* The value the build was given for `name`, or NULL. */
static const char *given_arg(const char *name)
{
	for (unsigned i = 0u; i < given_count; i++)
		if (strcmp(given_args[i].name, name) == 0)
			return given_args[i].value;
	return NULL;
}

/* `name` among `list`, or NULL. */
static const build_arg *arg_called(const build_arg *list, unsigned count, const char *name,
                                   size_t length)
{
	for (unsigned i = 0u; i < count; i++)
		if (strlen(list[i].name) == length && memcmp(list[i].name, name, length) == 0)
			return &list[i];
	return NULL;
}

/* `text` with each $NAME, ${NAME}, ${NAME:-word} and ${NAME-word} of a
 * declared ARG put in, into `out`. Any other $ stays: a name may be the
 * base image's, and a Dockerfile's reader cannot see that. */
static void expand_args(const build_arg *list, unsigned count, const char *text, char *out,
                        size_t cap)
{
	size_t at = 0u;

	while (*text != '\0' && at + 1u < cap) {
		const char      *name = text + 1;
		const char      *end;
		const char      *word = NULL;
		const char      *close = NULL;
		const build_arg *arg;
		int              braced;
		int              empty_too = 0;

		if (*text != '$') {
			out[at++] = *text++;
			continue;
		}
		braced = *name == '{';
		name += braced;
		end = name;
		while (isalnum((unsigned char)*end) || *end == '_')
			end++;
		if (braced) {
			if (end[0] == ':' && end[1] == '-') {
				word = end + 2;
				empty_too = 1;
			} else if (end[0] == '-') {
				word = end + 1;
			} else if (end[0] != '}') {
				out[at++] = *text++;
				continue;
			}
			close = strchr(end, '}');
		}
		arg = end > name ? arg_called(list, count, name, (size_t)(end - name)) : NULL;
		if (arg == NULL || (braced && close == NULL)) {
			out[at++] = *text++;
			continue;
		}
		if (arg->given && !(empty_too && arg->value[0] == '\0'))
			at += (size_t)snprintf(out + at, cap - at, "%s", arg->value);
		else if (word != NULL)
			at += (size_t)snprintf(out + at, cap - at, "%.*s", (int)(close - word), word);
		if (at >= cap)
			at = cap - 1u;
		text = braced ? close + 1 : end;
	}
	out[at] = '\0';
}

static void note(sb *steps, const char *why, const char *text);
static void too_much(build *b, const char *what, const char *name);

/* BuildKit's own ARGs, which a Dockerfile declares bare and is given: what
 * it is built on and for, which are this host's. NULL for another name. */
static const char *platform_arg(const char *name)
{
	static char    arch[16];
	static char    platform[32];
	struct utsname host;

	if (arch[0] == '\0') {
		static const char *const names[][2] = {
			{ "x86_64", "amd64" }, { "aarch64", "arm64" }, { "ppc64le", "ppc64le" },
			{ "riscv64", "riscv64" }, { "s390x", "s390x" },
		};

		snprintf(arch, sizeof arch, "amd64");
		for (size_t i = 0u; uname(&host) == 0 && i < sizeof names / sizeof names[0]; i++)
			if (strcmp(host.machine, names[i][0]) == 0)
				snprintf(arch, sizeof arch, "%s", names[i][1]);
		snprintf(platform, sizeof platform, "linux/%s", arch);
	}
	if (strcmp(name, "BUILDPLATFORM") == 0 || strcmp(name, "TARGETPLATFORM") == 0)
		return platform;
	if (strcmp(name, "BUILDARCH") == 0 || strcmp(name, "TARGETARCH") == 0)
		return arch;
	if (strcmp(name, "BUILDOS") == 0 || strcmp(name, "TARGETOS") == 0)
		return "linux";
	return strcmp(name, "BUILDVARIANT") == 0 || strcmp(name, "TARGETVARIANT") == 0 ? "" : NULL;
}

/* The next word of `*at`, which is rewritten, a space in quotes being the
 * word's, or NULL. */
static char *next_word(char **at)
{
	char *word = *at + strspn(*at, " \t");
	char *end = word;
	char  quote = '\0';

	if (*word == '\0')
		return NULL;
	for (; *end != '\0' && (quote != '\0' || (*end != ' ' && *end != '\t')); end++) {
		if (*end == '\\' && quote != '\'' && end[1] != '\0')
			end++;
		else if (quote != '\0' ? *end == quote : *end == '"' || *end == '\'')
			quote = quote != '\0' ? '\0' : *end;
	}
	*at = *end != '\0' ? end + 1 : end;
	*end = '\0';
	return word;
}

/* An ARG's `NAME[=value]` words, into `list`: the value the build was
 * given, the one written, or for a stage's bare name the global of that
 * name, as Docker scopes them. */
static void declare_args(build *b, build_arg *list, unsigned *count, char *text, int global)
{
	for (char *w = next_word(&text); w != NULL; w = next_word(&text)) {
		char            *eq = strchr(w, '=');
		const char      *from_outside;
		const build_arg *outer;
		build_arg       *arg;

		if (eq != NULL)
			*eq = '\0';
		/* Declared again, the later one stands. */
		arg = (build_arg *)arg_called(list, *count, w, strlen(w));
		if (arg == NULL && *count == MAX_ARGS) {
			note(&b->steps, "ARG past the most kept not translated", w);
			continue;
		}
		if (arg == NULL)
			arg = &list[(*count)++];
		memset(arg, 0, sizeof *arg);
		snprintf(arg->name, sizeof arg->name, "%s", w);
		from_outside = given_arg(arg->name);
		if (from_outside == NULL && eq == NULL)
			from_outside = platform_arg(arg->name);
		outer = global ? NULL : arg_called(b->global, b->global_count, w, strlen(w));
		if (from_outside != NULL) {
			if ((size_t)snprintf(arg->value, sizeof arg->value, "%s", from_outside) >= sizeof arg->value)
				too_much(b, "an ARG's value longer than hull keeps", arg->name);
			arg->given = 1;
		} else if (eq != NULL) {
			char  *value = eq + 1;
			size_t n = strlen(value);

			if (n >= 2u && (value[0] == '"' || value[0] == '\'') && value[n - 1u] == value[0]) {
				value[n - 1u] = '\0';
				value++;
			}
			expand_args(list, *count, value, arg->value, sizeof arg->value);
			if (strlen(arg->value) == sizeof arg->value - 1u)
				too_much(b, "an ARG's value longer than hull keeps", arg->name);
			arg->given = 1;
		} else if (outer != NULL && outer->given) {
			snprintf(arg->value, sizeof arg->value, "%s", outer->value);
			arg->given = 1;
		} else if (!global) {
			note(&b->steps, "ARG given no value, and unset in what follows", w);
		}
	}
}

/* The stage `word` names, by its name or its number, or NULL. */
static const char *stage_called(const build *b, const char *word)
{
	for (unsigned i = 0u; i < b->stage_count; i++)
		if (strcasecmp(b->stage[i], word) == 0 || strcmp(b->stage_number[i], word) == 0)
			return b->stage[i];
	return NULL;
}

/* An image a COPY --from names that is no stage of the file, as docker
 * takes it: a stage of its own, image-N, the image its base and nothing
 * done to it, the same image the same stage. Its name, or NULL. */
static const char *image_stage(build *b, const char *image)
{
	char *name;

	if (image[0] == '\0' || strpbrk(image, "\"\\ \t") != NULL || strlen(image) >= 256u)
		return NULL;
	for (unsigned i = 0u; i < b->image_count; i++)
		if (strcmp(b->image[i], image) == 0)
			return b->image_stage_name[i];
	if (b->image_count == MAX_STAGES)
		return NULL;
	name = b->image_stage_name[b->image_count];
	snprintf(b->image[b->image_count], sizeof b->image[0], "%s", image);
	snprintf(name, sizeof b->image_stage_name[0], "image-%u", b->image_count + 1u);
	b->image_count++;
	sb_str(&b->images, "\n  (stage (name ");
	sb_quoted(&b->images, name);
	sb_str(&b->images, ") (base ");
	sb_quoted(&b->images, image);
	sb_str(&b->images, "))");
	return name;
}

/* ENV accumulated so far, as the entries of an (env ...) record, and the
 * current (workdir ...) -- a RUN step gets both, since a Dockerfile's ENV
 * and WORKDIR reach every later instruction. */
/* A `$` that is a letter, quoted or escaped, in an ENV's value while the file
 * is read: no name begins there. */
#define LETTER_DOLLAR '\001'

/* `text` with each of those as `as`, into a buffer of its own. */
static const char *dollars(const char *text, const char *as)
{
	static char out[LINE_CAP];
	size_t      at = 0u;

	for (; *text != '\0' && at + 3u < sizeof out; text++) {
		if (*text != LETTER_DOLLAR)
			out[at++] = *text;
		else
			at += (size_t)snprintf(out + at, sizeof out - at, "%s", as);
	}
	out[at] = '\0';
	return out;
}

/* Whether `value` still names a variable: none of the Dockerfile's, so the
 * base image's, which the build puts in. */
static int names_variable(const char *value)
{
	for (const char *at = value; (at = strchr(at, '$')) != NULL; at++)
		if (isalpha((unsigned char)at[1]) || at[1] == '_' ||
		    (at[1] == '{' && (isalpha((unsigned char)at[2]) || at[2] == '_')))
			return 1;
	return 0;
}

/* The ENVs so far as `(env ...)`, and as `(expand_env ...)` those the base
 * image has a part in, each after `lead`. `more` is whether the first is
 * already begun. */
static void env_maps(const build *b, sb *out, const char *lead, int more)
{
	for (unsigned expanded = 0u; expanded < 2u; expanded++) {
		int begun = more && expanded == 0u;

		for (unsigned i = 0u; i < b->env_count; i++) {
			if (names_variable(b->env_value[i]) != (int)expanded)
				continue;
			if (!begun) {
				sb_str(out, lead);
				sb_str(out, expanded ? "(expand_env" : "(env");
				begun = 1;
			}
			sb_str(out, " (");
			sb_str(out, b->env_name[i]);
			sb_str(out, " ");
			sb_quoted(out, dollars(b->env_value[i], expanded ? "$$" : "$"));
			sb_str(out, ")");
		}
		if (begun)
			sb_str(out, ")");
	}
}

static void step_context(build *b, sb *out)
{
	unsigned args = 0u;

	/* An ARG is a RUN's environment and no part of the image's. */
	for (unsigned i = 0u; i < b->arg_count; i++)
		args += (unsigned)b->arg[i].given;
	{
		int begun = 0;

		for (unsigned i = 0u; args > 0u && i < b->arg_count; i++) {
			int shadowed = !b->arg[i].given;

			for (unsigned e = 0u; e < b->env_count; e++)
				shadowed |= strcmp(b->env_name[e], b->arg[i].name) == 0;
			if (shadowed)
				continue;
			sb_str(out, begun ? " (" : " (env (");
			begun = 1;
			sb_str(out, b->arg[i].name);
			sb_str(out, " ");
			sb_quoted(out, b->arg[i].value);
			sb_str(out, ")");
		}
		env_maps(b, out, " ", begun);
	}
	if (b->workdir[0] != '\0') {
		sb_str(out, " (workdir ");
		sb_quoted(out, b->workdir);
		sb_str(out, ")");
	}
}

/* One cut short, or left out, would be another image: said, and none made. */
static void too_much(build *b, const char *what, const char *name)
{
	fprintf(stderr, "hull: import: %s: %.200s\n", what, name);
	b->failed = 1;
}

static void set_env(build *b, const char *name, const char *value)
{
	if (strlen(value) >= sizeof b->env_value[0]) {
		too_much(b, "an ENV's value longer than hull keeps", name);
		return;
	}
	for (unsigned i = 0u; i < b->env_count; i++)
		if (strcmp(b->env_name[i], name) == 0) {
			snprintf(b->env_value[i], sizeof b->env_value[i], "%s", value);
			return;
		}
	if (b->env_count == MAX_ENV) {
		too_much(b, "more ENVs than hull keeps", name);
		return;
	}
	snprintf(b->env_name[b->env_count], sizeof b->env_name[0], "%s", name);
	snprintf(b->env_value[b->env_count], sizeof b->env_value[0], "%s", value);
	b->env_count++;
}

/* WORKDIR, absolute or joined onto the one before it, as Docker does. */
static void set_workdir(build *b, const char *dir)
{
	if (dir[0] == '/' || b->workdir[0] == '\0')
		snprintf(b->workdir, sizeof b->workdir, "%s%s", dir[0] == '/' ? "" : "/", dir);
	else {
		size_t at = strlen(b->workdir);

		snprintf(b->workdir + at, sizeof b->workdir - at, "%s%s",
		         b->workdir[at - 1u] == '/' ? "" : "/", dir);
	}
}

/* A runtime word list -- (cmd w...) or (entrypoint w...) -- from either
 * form: ["a","b"] gives the words, a shell line gives /bin/sh -c LINE. */
static void runtime_words(sb *rt, const char *key, char *arg)
{
	char *words[MAX_WORDS];
	int   n = exec_form(arg, words, MAX_WORDS);

	sb_str(rt, "\n    (");
	sb_str(rt, key);
	if (n < 0) {
		sb_str(rt, " \"/bin/sh\" \"-c\" ");
		sb_quoted(rt, trim(arg));
	} else
		for (int i = 0; i < n; i++) {
			sb_str(rt, " ");
			sb_quoted(rt, words[i]);
		}
	sb_str(rt, ")");
}

/* A runtime string list -- (ports ...) or (volumes ...). EXPOSE and VOLUME
 * take a space list or an exec form; EXPOSE's ports gain /tcp where bare. */
static void runtime_list(sb *rt, const char *key, char *arg, int ports)
{
	char *words[MAX_WORDS];
	int   n = exec_form(arg, words, MAX_WORDS);
	char *save;

	sb_str(rt, "\n    (");
	sb_str(rt, key);
	if (n < 0) {
		n = 0;
		for (char *w = strtok_r(trim(arg), " \t", &save); w != NULL && n < MAX_WORDS;
		     w = strtok_r(NULL, " \t", &save))
			words[n++] = w;
	}
	for (int i = 0; i < n; i++) {
		sb_str(rt, " ");
		if (ports && strchr(words[i], '/') == NULL) {
			char p[64];

			snprintf(p, sizeof p, "%s/tcp", words[i]);
			sb_quoted(rt, p);
		} else
			sb_quoted(rt, words[i]);
	}
	sb_str(rt, ")");
}

static void note(sb *steps, const char *why, const char *text)
{
	sb_str(steps, "\n  ; ");
	sb_str(steps, why);
	if (text != NULL && text[0] != '\0') {
		sb_str(steps, ": ");
		sb_str(steps, text);
	}
}

/* A RUN: a step with the run line and the env and workdir in force. An exec
 * form has no shell; hull's run line is `/bin/sh -c`, so it is joined with
 * a note that the shell is now in the middle. */
/* `word` as a shell takes it back whole. */
static void sb_shell(sb *b, const char *word)
{
	sb_str(b, "'");
	for (; *word != '\0'; word++) {
		if (*word == '\'')
			sb_str(b, "'\\''");
		else
			sb_add(b, word, 1u);
	}
	sb_str(b, "'");
}

/* RUN's own options, before its line. What they say of the build and not
 * of the image goes unsaid: a cache and a tmpfs mounted for the line, which
 * then finds its directory empty; a bind is a copy (run_bind); a secret or
 * an ssh agent it would have had is said. Returns where the line starts. */
/* The .dockerignore beside the Dockerfile, its patterns as quoted atoms,
 * which every COPY from the context takes as its (exclude ...). */
static sb ignore_list;

static const char *image_stage(build *b, const char *image);
static const char *stage_called(const build *b, const char *word);
static void copy_target(const build *b, const char *dst, int several, char *to, size_t cap);

/* RUN --mount=type=bind,source=X,target=Y[,from=STAGE]: X copied in at Y for
 * the line and taken out of the image after it, a step's copy and its
 * discard, which is what the mount leaves. One over the workdir or above it
 * stays, since what the line makes is there too: said. */
static void run_bind(build *b, const char *options)
{
	char        text[2048];
	char        target[512] = "";
	char        source[512] = ".";
	char        from[256] = "";
	char        to[8192];
	const char *stage = NULL;
	const char *workdir = b->workdir[0] != '\0' ? b->workdir : "/";
	char       *save;

	snprintf(text, sizeof text, "%s", options);
	for (char *w = strtok_r(text, ",", &save); w != NULL; w = strtok_r(NULL, ",", &save)) {
		char *eq = strchr(w, '=');

		if (eq == NULL)
			continue;
		*eq++ = '\0';
		if (strcmp(w, "source") == 0 || strcmp(w, "src") == 0)
			snprintf(source, sizeof source, "%s", eq);
		else if (strcmp(w, "target") == 0 || strcmp(w, "dst") == 0 || strcmp(w, "destination") == 0)
			snprintf(target, sizeof target, "%s", eq);
		else if (strcmp(w, "from") == 0)
			snprintf(from, sizeof from, "%s", eq);
	}
	if (target[0] == '\0' ||
	    (from[0] != '\0' && (stage = stage_called(b, from)) == NULL && (stage = image_stage(b, from)) == NULL)) {
		note(&b->steps, "RUN option not translated", options);
		return;
	}
	copy_target(b, target, 0, to, sizeof to);
	sb_str(&b->binds, " (path (from ");
	sb_quoted(&b->binds, source);
	sb_str(&b->binds, ") (to ");
	sb_quoted(&b->binds, to);
	sb_str(&b->binds, ")");
	if (stage != NULL) {
		sb_str(&b->binds, " (stage ");
		sb_quoted(&b->binds, stage);
		sb_str(&b->binds, ")");
	} else if (ignore_list.len > 0u) {
		sb_str(&b->binds, " (exclude");
		sb_add(&b->binds, ignore_list.data, ignore_list.len);
		sb_str(&b->binds, ")");
	}
	sb_str(&b->binds, ")");
	{
		size_t n = strlen(to);

		while (n > 1u && to[n - 1u] == '/')
			to[--n] = '\0';
		if (strncmp(workdir, to, n) == 0 && (workdir[n] == '/' || workdir[n] == '\0' || n == 1u)) {
			note(&b->steps, "a bind mount over the workdir is copied in, and stays in the image", target);
			return;
		}
	}
	sb_str(&b->discards, " ");
	sb_quoted(&b->discards, to);
}

static char *run_options(build *b, char *arg)
{
	arg = trim(arg);
	while (strncmp(arg, "--", 2u) == 0) {
		char *end = strpbrk(arg, " \t\n");
		char *word = arg;

		arg = end != NULL ? end + 1 : arg + strlen(arg);
		if (end != NULL)
			*end = '\0';
		/* The next may be on a line of its own, indented. */
		arg += strspn(arg, " \t\n");
		if (strncmp(word, "--mount=", 8u) == 0 &&
		    (strstr(word, "type=cache") != NULL || strstr(word, "type=tmpfs") != NULL))
			continue;
		if (strncmp(word, "--mount=", 8u) == 0 &&
		    (strstr(word, "type=bind") != NULL || strstr(word, "type=") == NULL)) {
			run_bind(b, word + 8);
			continue;
		}
		if (strncmp(word, "--security=", 11u) == 0 || strcmp(word, "--network=default") == 0)
			continue;
		note(&b->steps, "RUN option not translated", word);
	}
	return arg;
}

static void do_run(build *b, char *arg)
{
	char  name[32];
	char *words[MAX_WORDS];
	sb    joined = { NULL, 0u, 0u, 0 };
	int   n;

	arg = run_options(b, arg);
	n = exec_form(arg, words, MAX_WORDS);
	snprintf(name, sizeof name, "run-%u", ++b->step_no);
	/* Words run as they are, and a line in SHELL's shell, each by a line of
	 * /bin/sh's, which a step's is. */
	if (n > 0) {
		sb_str(&joined, "exec");
		for (int i = 0; i < n; i++) {
			sb_str(&joined, " ");
			sb_shell(&joined, words[i]);
		}
		arg = joined.data;
	} else if (b->shell.len > 0u) {
		sb_str(&joined, "exec");
		sb_add(&joined, b->shell.data, b->shell.len);
		sb_str(&joined, " ");
		sb_shell(&joined, arg);
		arg = joined.data;
	}
	if (arg == NULL)
		arg = (char[]){ "" };
	sb_str(&b->steps, "\n    (step (name \"");
	sb_str(&b->steps, name);
	sb_str(&b->steps, "\") (run ");
	sb_quoted(&b->steps, trim(arg));
	/* Docker gives every RUN the network; a file written for it counts on
	 * that, `apt-get install` first of all. */
	sb_str(&b->steps, ") (network true)");
	if (b->user[0] != '\0') {
		sb_str(&b->steps, " (user ");
		sb_quoted(&b->steps, b->user);
		sb_str(&b->steps, ")");
	}
	step_context(b, &b->steps);
	if (b->binds.len > 0u) {
		sb_str(&b->steps, " (copy");
		sb_add(&b->steps, b->binds.data, b->binds.len);
		sb_str(&b->steps, ")");
	}
	if (b->discards.len > 0u) {
		sb_str(&b->steps, " (discard");
		sb_add(&b->steps, b->discards.data, b->discards.len);
		sb_str(&b->steps, ")");
	}
	b->binds.len = b->discards.len = 0u;
	sb_str(&b->steps, ")");
	free(joined.data);
}

/* A COPY or ADD: a step whose copies are its sources to the destination,
 * each made absolute against the workdir. ADD's url and tar-extract, and a
 * --from or --chown flag, are noted rather than done. */
/* A stage's final ENV and WORKDIR, which are its image's too, and what its
 * CMD and the rest gathered in `after`, into `rt`. */
static void stage_runtime(const build *b, sb *rt, const sb *after)
{
	env_maps(b, rt, "\n    ", 0);
	if (b->workdir[0] != '\0') {
		sb_str(rt, "\n    (workdir ");
		sb_quoted(rt, b->workdir);
		sb_str(rt, ")");
	}
	sb_add(rt, after->data != NULL ? after->data : "", after->len);
}

static void read_dockerignore(const char *dockerfile)
{
	const char *slash = strrchr(dockerfile, '/');
	char        path[4400];
	char        line[1024];
	FILE       *file;

	ignore_list.len = 0u;
	snprintf(path, sizeof path, "%.*s%s.dockerignore", slash != NULL ? (int)(slash - dockerfile) : 0,
	         dockerfile, slash != NULL ? "/" : "");
	if ((file = fopen(path, "r")) == NULL)
		return;
	while (fgets(line, sizeof line, file) != NULL) {
		char *text = trim(line);

		text[strcspn(text, "\r\n")] = '\0';
		text = trim(text);
		if (*text == '\0' || *text == '#')
			continue;
		sb_str(&ignore_list, " ");
		sb_quoted(&ignore_list, text);
	}
	fclose(file);
}

/* Whether `name` is a tar this reads, by its name: hull_unpack_layer()
 * takes plain and gzip. */
static int packed(const char *name)
{
	size_t n = strlen(name);

	return (n > 4u && strcmp(name + n - 4u, ".tar") == 0) ||
	       (n > 7u && strcmp(name + n - 7u, ".tar.gz") == 0) ||
	       (n > 4u && strcmp(name + n - 4u, ".tgz") == 0);
}

/* Where `dst` is, by the workdir: `.` and `./x` as a shell would read them, a
 * destination that is a directory keeping its slash, which puts a file in it. */
static void copy_target(const build *b, const char *dst, int several, char *to, size_t cap)
{
	const char *base = b->workdir[0] != '\0' ? b->workdir : "/";
	char        joined[16384];
	size_t      at = 0u;
	int         dir = several || strcmp(dst, ".") == 0 || dst[strlen(dst) - 1u] == '/' ||
	                  (strlen(dst) >= 2u && strcmp(dst + strlen(dst) - 2u, "/.") == 0);

	if (dst[0] == '/')
		snprintf(joined, sizeof joined, "%s", dst);
	else
		snprintf(joined, sizeof joined, "%s/%s", base, dst);
	for (const char *c = joined; *c != '\0' && at + 2u < cap;) {
		if (c[0] == '/' && c[1] == '/') {
			c++;
		} else if (c[0] == '/' && c[1] == '.' && (c[2] == '/' || c[2] == '\0')) {
			c += 2;
		} else {
			to[at++] = *c++;
		}
	}
	if (at == 0u || (dir && to[at - 1u] != '/'))
		to[at++] = '/';
	if (!dir && at > 1u && to[at - 1u] == '/')
		at--;
	to[at] = '\0';
}

/* What a chown or chmod after a copy names: `from`'s landing, added to `list`,
 * each single-quoted for the shell. A directory's contents land in `to`
 * itself; a file sent to a directory, under its own name, and which of them
 * `from` is only the build sees: 1 where that is so, else 0. */
static int landed_at(sb *list, const char *from, const char *to)
{
	size_t      length = strlen(from);
	const char *leaf = strrchr(from, '/');
	int         into = strcmp(from, ".") != 0 && length > 0u && from[length - 1u] != '/' &&
	                   to[strlen(to) - 1u] == '/';
	sb          path = { NULL, 0u, 0u, 0 };

	leaf = leaf != NULL ? leaf + 1 : from;
	sb_str(&path, to);
	/* A wildcard's names are for the line's shell to find there again. */
	if (into && strpbrk(leaf, "*?[") == NULL)
		sb_str(&path, leaf);
	sb_str(list, " ");
	sb_shell(list, path.data != NULL ? path.data : to);
	if (into && strpbrk(leaf, "*?[") != NULL)
		for (; *leaf != '\0'; leaf++) {
			char letter[2] = { *leaf, '\0' };

			if (strchr("*?[]-", *leaf) != NULL || (unsigned char)*leaf >= 0x80u ||
			    isalnum((unsigned char)*leaf))
				sb_str(list, letter);
			else
				sb_shell(list, letter);
		}
	list->bad |= path.bad;
	free(path.data);
	return into;
}

/* A step of a line after a copy, as root whatever USER says, as docker's
 * --chown and --chmod are. Where a source may have been a directory, one
 * not found under its own name was, and its place is what it was sent to. */
static void after_copy(build *b, const char *tool, const char *value, const sb *list, int unsure)
{
	char name[32];
	sb   line = { NULL, 0u, 0u, 0 };

	snprintf(name, sizeof name, "%s-%u", tool, ++b->step_no);
	if (unsure) {
		sb_str(&line, "for p in");
		sb_add(&line, list->data, list->len);
		sb_str(&line, "; do [ -e \"$p\" ] || p=${p%/*}/; ");
	}
	sb_str(&line, tool);
	sb_str(&line, " -R ");
	sb_shell(&line, value);
	if (unsure)
		sb_str(&line, " \"$p\" || exit; done");
	else
		sb_add(&line, list->data, list->len);
	sb_str(&b->steps, "\n    (step (name \"");
	sb_str(&b->steps, name);
	sb_str(&b->steps, "\") (run ");
	sb_quoted(&b->steps, line.data != NULL ? line.data : "");
	sb_str(&b->steps, "))");
	b->steps.bad |= line.bad;
	free(line.data);
}

static void do_copy(build *b, const char *instr, char *arg)
{
	char  name[32];
	char *words[MAX_WORDS];
	int   n = 0;
	char *save;
	char *dst;
	const char *stage = NULL;
	const char *chown_to = NULL;
	const char *chmod_to = NULL;
	sb          landed = { NULL, 0u, 0u, 0 };
	int         unsure = 0;
	char       *listed;

	for (char *w = strtok_r(trim(arg), " \t", &save); w != NULL; w = strtok_r(NULL, " \t", &save)) {
		/* ["a b", "/c d"], after any options: names with spaces in them. */
		if (n == 0 && *w == '[') {
			if (*save != '\0')
				w[strlen(w)] = ' ';
			listed = w;
			if ((n = exec_form(listed, words, MAX_WORDS)) < 0)
				n = 0;
			break;
		}
		if (strncmp(w, "--from=", 7u) == 0) {
			if ((stage = stage_called(b, w + 7)) == NULL &&
			    (stage = image_stage(b, w + 7)) == NULL) {
				note(&b->steps, "COPY --from an image not translated", w + 7);
				return;
			}
			continue;
		}
		if (strncmp(w, "--chown=", 8u) == 0) {
			chown_to = w + 8;
			continue;
		}
		if (strncmp(w, "--chmod=", 8u) == 0) {
			chmod_to = w + 8;
			continue;
		}
		/* How docker stores a layer, which says nothing of what is in it. */
		if (strcmp(w, "--link") == 0)
			continue;
		if (w[0] == '-' && w[1] == '-') {
			note(&b->steps, "copy flag not translated", w);
			continue;
		}
		/* Its last is where the rest go, so none can be left out. */
		if (n == MAX_WORDS) {
			too_much(b, "more paths than hull takes in one instruction", instr);
			return;
		}
		words[n++] = w;
	}
	if (n < 2) {
		note(&b->steps, instr, "needs a source and a destination");
		return;
	}
	/* ADD's url Docker fetches, and nothing here does. */
	for (int i = 0; i < n - 1; i++)
		if (strcmp(instr, "ADD") == 0 && strstr(words[i], "://") != NULL)
			note(&b->steps, "ADD of a url not fetched, and left a COPY", words[i]);
	dst = words[n - 1];
	snprintf(name, sizeof name, "copy-%u", ++b->step_no);
	sb_str(&b->steps, "\n    (step (name \"");
	sb_str(&b->steps, name);
	sb_str(&b->steps, "\") (copy");
	for (int i = 0; i < n - 1; i++) {
		char to[8192];

		copy_target(b, dst, n > 2, to, sizeof to);
		unsure |= landed_at(&landed, words[i], to);
		sb_str(&b->steps, " (path (from ");
		sb_quoted(&b->steps, words[i]);
		sb_str(&b->steps, ") (to ");
		sb_quoted(&b->steps, to);
		if (stage != NULL) {
			sb_str(&b->steps, ") (stage ");
			sb_quoted(&b->steps, stage);
		}
		sb_str(&b->steps, ")");
		/* ADD unpacks a local tar, as a base image's first line does. */
		if (strcmp(instr, "ADD") == 0 && stage == NULL && strstr(words[i], "://") == NULL &&
		    packed(words[i]))
			sb_str(&b->steps, " (unpack true)");
		else if (stage == NULL && ignore_list.len > 0u) {
			sb_str(&b->steps, " (exclude");
			sb_add(&b->steps, ignore_list.data, ignore_list.len);
			sb_str(&b->steps, ")");
		}
		sb_str(&b->steps, ")");
	}
	sb_str(&b->steps, ")");
	if (b->workdir[0] != '\0') {
		sb_str(&b->steps, " (workdir ");
		sb_quoted(&b->steps, b->workdir);
		sb_str(&b->steps, ")");
	}
	sb_str(&b->steps, ")");
	if (chown_to != NULL && landed.len > 0u)
		after_copy(b, "chown", chown_to, &landed, unsure);
	if (chmod_to != NULL && landed.len > 0u)
		after_copy(b, "chmod", chmod_to, &landed, unsure);
	b->steps.bad |= landed.bad;
	free(landed.data);
}

static void expand_vars(const build *b, const char *text, char *out, size_t cap);

/* The next of ENV's NAME=value words from `*at`, as Docker's parser has them:
 * spaces within quotes are the value's, quotes come off, a backslash takes the
 * next letter as it is, and $NAME is put in but within single quotes. 0 at the
 * end. */
static int env_word(const build *b, const char **at, char *out, size_t cap)
{
	static char part[MAX_VALUE + 1024];
	char        quote = '\0';
	size_t      n = 0u;
	size_t      written = 0u;

	*at += strspn(*at, " \t\n");
	if (**at == '\0')
		return 0;
	out[0] = '\0';
	for (;; (*at)++) {
		char c = **at;
		int  plain = quote == '\'' || (c == '\\' && (*at)[1] != '\0');
		int  ends = c == '\0' || (quote == '\0' && (c == ' ' || c == '\t' || c == '\n'));
		int  turns = quote != '\0' ? c == quote : c == '\'' || c == '"';

		/* What has gone before a piece not to be read for names is. */
		if ((ends || turns || plain) && n > 0u) {
			part[n] = '\0';
			expand_vars(b, part, out + written, cap - written);
			written += strlen(out + written);
			n = 0u;
		}
		if (ends)
			return 1;
		if (turns) {
			quote = quote != '\0' ? '\0' : c;
		} else if (plain) {
			if (c == '\\' && quote != '\'')
				c = *++(*at);
			if (written + 1u < cap) {
				out[written++] = c == '$' ? LETTER_DOLLAR : c;
				out[written] = '\0';
			}
		} else if (n + 1u < sizeof part) {
			part[n++] = c;
		}
	}
}

static void do_env(build *b, char *arg)
{
	char       *space = strchr(arg, ' ');
	char       *eq    = strchr(arg, '=');
	char        word[MAX_VALUE + 512];    /* a name and more than a value may be */
	const char *at = arg;

	if (eq != NULL && (space == NULL || eq < space)) {
		/* Each by what was set before the line: a word's neighbours are not. */
		static build before;

		before = *b;
		while (env_word(&before, &at, word, sizeof word)) {
			char *v = strchr(word, '=');

			if (v == NULL) {
				note(&b->steps, "ENV pair without a value not translated", word);
			} else {
				*v = '\0';
				set_env(b, word, v + 1);
			}
		}
	} else if (space != NULL) {
		*space = '\0';
		expand_vars(b, trim(space + 1), word, sizeof word);
		set_env(b, arg, word);
	} else {
		note(&b->steps, "ENV without a value not translated", arg);
	}
}

/* `text` with the stage's ENVs and ARGs put in, an ENV before an ARG of its
 * name. */
static void expand_vars(const build *b, const char *text, char *out, size_t cap)
{
	static build_arg all[MAX_ENV + MAX_ARGS];
	unsigned         count = 0u;

	for (unsigned i = 0u; i < b->env_count; i++, count++) {
		snprintf(all[count].name, sizeof all[count].name, "%.127s", b->env_name[i]);
		snprintf(all[count].value, sizeof all[count].value, "%s", b->env_value[i]);
		all[count].given = 1;
	}
	memcpy(&all[count], b->arg, b->arg_count * sizeof *all);
	count += b->arg_count;
	expand_args(all, count, text, out, cap);
}

/* A `<<NAME` at `s`, `<<-NAME` with its lines' leading tabs dropped, or
 * NAME in quotes, nothing in it expanded: its length, or 0 where there is
 * none, `<<` in arithmetic and `<<<` being the shell's. */
static size_t here_word(const char *s, char name[128], int *tabs, int *quoted)
{
	const char *c = s;
	char        q = 0;
	size_t      n = 0u;

	if (c[0] != '<' || c[1] != '<' || c[2] == '<')
		return 0u;
	c += 2;
	*tabs = *c == '-';
	c += *tabs;
	if (*c == '"' || *c == '\'')
		q = *c++;
	*quoted = q != 0;
	while ((isalnum((unsigned char)*c) || *c == '_' || *c == '-' || *c == '.') && n + 1u < 128u)
		name[n++] = *c++;
	name[n] = '\0';
	if (n == 0u || isdigit((unsigned char)name[0]) || (q != 0 && *c++ != q) ||
	    (*c != '\0' && strchr(" \t;&|)>", *c) == NULL))
		return 0u;
	return (size_t)(c - s);
}

/* The lines of `file` to the one that is `name`, into `body`. -1 where the
 * file ends before it. */
static int here_body(FILE *file, const char *name, int tabs, sb *body)
{
	static char line[LINE_CAP];

	while (fgets(line, sizeof line, file) != NULL) {
		const char *text = line + (tabs ? strspn(line, "\t") : 0u);
		size_t      n = strcspn(text, "\r\n");

		if (strlen(name) == n && memcmp(text, name, n) == 0)
			return 0;
		sb_str(body, text);
	}
	fprintf(stderr, "hull: import: a here-document's %s is not in the file\n", name);
	return -1;
}

/* A RUN, COPY or ADD with here-documents, `RUN <<EOF` and the lines to
 * EOF: RUN's are its script where they are all it has, and else the
 * shell's, as they would be in one; COPY's are files it makes. 1 done, 0
 * where there are none, -1 said. */
static int here_documents(build *b, const char *instr, char *arg, FILE *file)
{
	static char expanded[LINE_CAP];
	int         run = strcmp(instr, "RUN") == 0;
	sb          rest = { NULL, 0u, 0u, 0 };     /* what is not a here-document */
	sb          text = { NULL, 0u, 0u, 0 };
	sb          bodies[8] = { { NULL, 0u, 0u, 0 } };
	char        names[8][128];
	int         tabs[8];
	int         quoted[8];
	unsigned    count = 0u;
	char        q = 0;
	int         result = 1;

	for (const char *c = arg; *c != '\0'; c++) {
		size_t length = q == 0 && (c == arg || strchr(" \t0123456789", c[-1]) != NULL) && count < 8u ?
		                here_word(c, names[count], &tabs[count], &quoted[count]) : 0u;

		if (length > 0u) {
			c += length - 1u;
			count++;
			continue;
		}
		if (*c == '\\' && q != '\'' && c[1] != '\0') {
			sb_add(&rest, c++, 1u);
		} else if (q == 0 && (*c == '"' || *c == '\'')) {
			q = *c;
		} else if (*c == q) {
			q = 0;
		}
		sb_add(&rest, c, 1u);
	}
	if (count == 0u) {
		free(rest.data);
		return 0;
	}
	for (unsigned i = 0u; i < count && result > 0; i++)
		if (here_body(file, names[i], tabs[i], &bodies[i]) != 0)
			result = -1;
	if (result > 0 && run) {
		char *left = run_options(b, rest.data != NULL ? rest.data : (char[]){ "" });

		if (*left == '\0' && count == 1u) {
			const char *script = bodies[0].data != NULL ? bodies[0].data : "";

			/* Its own interpreter, where its first line names one. */
			if (strncmp(script, "#!", 2u) == 0) {
				sb_str(&text, "printf %s ");
				sb_shell(&text, script);
				sb_str(&text, " > /tmp/hull-run && chmod +x /tmp/hull-run && exec /tmp/hull-run");
			} else {
				sb_str(&text, script);
			}
		} else {
			/* The options off, the line as it was and its documents after. */
			char *line;

			b->binds.len = b->discards.len = 0u;
			line = run_options(b, arg);

			sb_str(&text, line);
			for (unsigned i = 0u; i < count; i++) {
				sb_str(&text, "\n");
				sb_str(&text, bodies[i].data != NULL ? bodies[i].data : "");
				sb_str(&text, names[i]);
			}
			sb_str(&text, "\n");
		}
		do_run(b, text.data != NULL ? text.data : (char[]){ "" });
	} else if (result > 0) {
		char        user[sizeof b->user];
		sb          shell = b->shell;
		const char *chown_to = NULL;
		const char *chmod_to = NULL;
		char       *to = NULL;
		char       *save;

		for (char *w = strtok_r(rest.data != NULL ? rest.data : (char[]){ "" }, " \t", &save); w != NULL;
		     w = strtok_r(NULL, " \t", &save)) {
			if (strncmp(w, "--chown=", 8u) == 0)
				chown_to = w + 8;
			else if (strncmp(w, "--chmod=", 8u) == 0)
				chmod_to = w + 8;
			else if (strncmp(w, "--", 2u) == 0)
				continue;
			else if (to != NULL)
				note(&b->steps, "a file copied beside a here-document not translated", to);
			if (strncmp(w, "--", 2u) != 0)
				to = w;
		}
		for (unsigned i = 0u; i < count && to != NULL; i++) {
			const char *body = bodies[i].data != NULL ? bodies[i].data : "";
			char        path[8192];
			int         into = to[strlen(to) - 1u] == '/';

			if (!quoted[i]) {
				expand_args(b->arg, b->arg_count, body, expanded, sizeof expanded);
				body = expanded;
			}
			snprintf(path, sizeof path, "%s%s", to, into ? names[i] : "");
			text.len = 0u;
			sb_str(&text, "d=");
			sb_shell(&text, path);
			sb_str(&text, "; case $d in */*) mkdir -p \"${d%/*}/\";; esac && printf %s ");
			sb_shell(&text, body);
			sb_str(&text, " > \"$d\"");
			if (chown_to != NULL) {
				sb_str(&text, " && chown ");
				sb_shell(&text, chown_to);
				sb_str(&text, " \"$d\"");
			}
			if (chmod_to != NULL) {
				sb_str(&text, " && chmod ");
				sb_shell(&text, chmod_to);
				sb_str(&text, " \"$d\"");
			}
			/* Made by root with /bin/sh, whatever USER and SHELL say. */
			snprintf(user, sizeof user, "%s", b->user);
			b->user[0] = '\0';
			b->shell = (sb){ NULL, 0u, 0u, 0 };
			do_run(b, text.data);
			b->shell = shell;
			snprintf(b->user, sizeof b->user, "%s", user);
		}
		if (to == NULL)
			note(&b->steps, instr, "needs a source and a destination");
	}
	for (unsigned i = 0u; i < count; i++)
		free(bodies[i].data);
	free(rest.data);
	free(text.data);
	return result;
}

static int import_dockerfile(FILE *file)
{
	static build b;
	sb     rt = { NULL, 0u, 0u, 0 };
	sb     stages = { NULL, 0u, 0u, 0 };
	sb     after = { NULL, 0u, 0u, 0 };   /* CMD/ENTRYPOINT/etc. order kept */
	char  *base = NULL;
	char   line[LINE_CAP];
	char   logical[LINE_CAP];
	static char expanded[LINE_CAP];
	size_t at = 0u;
	int    status = 0;

	/* Static for its size, and `hull up` imports one Dockerfile after another. */
	memset(&b, 0, sizeof b);
	for (;;) {
		char  *p = line;
		size_t n;
		int    over = fgets(line, sizeof line, file) == NULL;

		/* An instruction whose last line ends in a backslash ends with the
		 * file, as docker has it. */
		if (over && at == 0u)
			break;
		if (over)
			line[0] = '\0';
		p[strcspn(p, "\n")] = '\0';
		while (*p == ' ' || *p == '\t')
			p++;
		if (*p == '#')   /* a comment, if in a continued line, or a directive */
			continue;
		n = strlen(p);
		while (n > 0u && (p[n - 1u] == ' ' || p[n - 1u] == '\t' || p[n - 1u] == '\r'))
			p[--n] = '\0';
		if (n == 0u && at > 0u && !over)      /* and an empty one in it, as docker reads them */
			continue;
		if (n > 0u && p[n - 1u] == '\\') {   /* a continuation: join the next */
			p[n - 1u] = ' ';
			at += (size_t)snprintf(logical + at, sizeof logical - at, "%s", at == 0u ? line : p);
			continue;
		}
		at += (size_t)snprintf(logical + at, sizeof logical - at, "%s", at == 0u ? line : p);
		at = 0u;
		{
			char *s = trim(logical);
			char *sp;
			char  instr[32];
			size_t k = 0u;

			if (*s == '\0' || *s == '#')
				continue;
			for (sp = s; *sp != '\0' && *sp != ' ' && *sp != '\t' && k + 1u < sizeof instr; sp++)
				instr[k++] = (char)toupper((unsigned char)*sp);
			instr[k] = '\0';
			s = trim(sp);
			if (b.had_from && (strcmp(instr, "RUN") == 0 || strcmp(instr, "COPY") == 0 ||
			                   strcmp(instr, "ADD") == 0)) {
				int said = here_documents(&b, instr, s, file);

				if (said < 0)
					status = 2;
				if (said != 0)
					continue;
			}
			/* Asked for a stage, what follows it is no part of the image. */
			if (strcmp(instr, "FROM") == 0 && given_target != NULL && b.stage_count > 0u &&
			    strcasecmp(b.stage[b.stage_count - 1u], given_target) == 0)
				break;
			if (strcmp(instr, "ARG") == 0) {
				if (b.had_from)
					declare_args(&b, b.arg, &b.arg_count, s, 0);
				else
					declare_args(&b, b.global, &b.global_count, s, 1);
				continue;
			}
			/* A RUN has its ARGs as its environment, and CMD and ENTRYPOINT
			 * are not expanded by Docker: everything else has them put in. */
			if (strcmp(instr, "FROM") == 0) {
				expand_args(b.global, b.global_count, s, expanded, sizeof expanded);
				s = expanded;
			} else if (strcmp(instr, "RUN") != 0 && strcmp(instr, "CMD") != 0 &&
			           strcmp(instr, "ENTRYPOINT") != 0 && strcmp(instr, "ENV") != 0 &&
			           strcmp(instr, "SHELL") != 0 && strcmp(instr, "HEALTHCHECK") != 0) {
				expand_vars(&b, s, expanded, sizeof expanded);
				snprintf(expanded, sizeof expanded, "%s", dollars(expanded, "$"));
				s = expanded;
			}
			if (strcmp(instr, "FROM") == 0) {
				char       *as;
				char       *word = s;
				const char *earlier;
				char        named[160];

				/* The stage before this one is whole. */
				if (b.had_from) {
					stage_runtime(&b, &rt, &after);
					sb_str(&stages, "\n  (stage (name ");
					sb_quoted(&stages, b.stage[b.stage_count - 1u]);
					sb_str(&stages, ") (base ");
					sb_quoted(&stages, base);
					sb_str(&stages, ")");
					if (rt.len > 0u) {
						sb_str(&stages, "\n    (runtime");
						sb_add(&stages, rt.data, rt.len);
						sb_str(&stages, ")");
					}
					if (b.steps.len > 0u) {
						sb_str(&stages, "\n    (steps");
						sb_add(&stages, b.steps.data, b.steps.len);
						sb_str(&stages, "\n    )");
					}
					sb_str(&stages, ")");
					rt.len = after.len = b.steps.len = 0u;
					b.env_count = 0u;
					b.workdir[0] = '\0';
					free(base);
				}
				b.had_from = 1;
				b.user[0] = '\0';   /* a stage starts as its base's root */
				b.shell.len = 0u;
				b.arg_count = 0u;
				while (strncmp(word, "--", 2u) == 0) {   /* --platform and the like */
					char *end = strpbrk(word, " \t");

					if (end != NULL)
						*end = '\0';
					/* For what it is built on or for is this host's anyway. */
					if (strncmp(word, "--platform=", 11u) != 0 ||
					    (strstr(word, "BUILDPLATFORM") == NULL && strstr(word, "TARGETPLATFORM") == NULL &&
					     strcmp(word + 11, platform_arg("BUILDPLATFORM")) != 0))
						note(&b.steps, "FROM flag not translated", word);
					word = end != NULL ? trim(end + 1) : word + strlen(word);
				}
				if ((as = strstr(word, " AS ")) != NULL || (as = strstr(word, " as ")) != NULL)
					*as = '\0';
				word = trim(word);
				earlier = stage_called(&b, word);
				snprintf(named, sizeof named, "stage:%s", earlier != NULL ? earlier : "");
				base = strdup(earlier != NULL ? named : word);
				if (b.stage_count == MAX_STAGES) {
					fprintf(stderr, "hull: import: more than %u stages\n", MAX_STAGES);
					free(base);
					return 2;
				}
				snprintf(b.stage_number[b.stage_count], sizeof b.stage_number[0], "%u", b.stage_count);
				snprintf(b.stage[b.stage_count], sizeof b.stage[0], "%s",
				         as != NULL ? trim(as + 4) : b.stage_number[b.stage_count]);
				b.stage_count++;
			} else if (!b.had_from) {
				note(&b.steps, "instruction before FROM not translated", instr);
			} else if (strcmp(instr, "RUN") == 0) {
				do_run(&b, s);
			} else if (strcmp(instr, "COPY") == 0 || strcmp(instr, "ADD") == 0) {
				do_copy(&b, instr, s);
			} else if (strcmp(instr, "SHELL") == 0) {
				char *words[16];
				int   n_words = exec_form(s, words, 16);

				b.shell.len = 0u;
				for (int i = 0; i < n_words; i++) {
					sb_str(&b.shell, " ");
					sb_shell(&b.shell, words[i]);
				}
				if (n_words <= 0)
					note(&b.steps, "SHELL not translated", s);
			} else if (strcmp(instr, "ENV") == 0) {
				do_env(&b, s);
			} else if (strcmp(instr, "WORKDIR") == 0) {
				set_workdir(&b, trim(s));
			} else if (strcmp(instr, "CMD") == 0) {
				runtime_words(&after, "cmd", s);
			} else if (strcmp(instr, "ENTRYPOINT") == 0) {
				runtime_words(&after, "entrypoint", s);
			} else if (strcmp(instr, "EXPOSE") == 0) {
				runtime_list(&after, "ports", s, 1);
			} else if (strcmp(instr, "VOLUME") == 0) {
				runtime_list(&after, "volumes", s, 0);
			} else if (strcmp(instr, "USER") == 0) {
				sb_str(&after, "\n    (user ");
				sb_quoted(&after, trim(s));
				sb_str(&after, ")");
				/* Every RUN after it runs as it, root being what one runs as
				 * unasked. */
				snprintf(b.user, sizeof b.user, "%s", hull_user_is_root(trim(s)) ? "" : trim(s));
			} else if (strcmp(instr, "STOPSIGNAL") == 0) {
				sb_str(&after, "\n    (stop_signal ");
				sb_quoted(&after, trim(s));
				sb_str(&after, ")");
			} else {
				note(&b.steps, "not translated", instr);
			}
		}
	}
	if (base == NULL) {
		fprintf(stderr, "hull: import: the Dockerfile has no FROM\n");
		free(b.steps.data);
		free(b.shell.data);
		free(b.binds.data);
		free(b.discards.data);
		free(rt.data);
		free(after.data);
		return 2;
	}
	if (given_target != NULL && strcasecmp(b.stage[b.stage_count - 1u], given_target) != 0) {
		fprintf(stderr, "hull: import: the Dockerfile has no stage %s\n", given_target);
		free(base);
		free(b.steps.data);
		free(b.shell.data);
		free(b.binds.data);
		free(b.discards.data);
		free(rt.data);
		free(after.data);
		free(stages.data);
		return 2;
	}
	stage_runtime(&b, &rt, &after);
	if (b.failed) {
		status = 2;
	} else if (b.steps.bad || rt.bad || after.bad || stages.bad) {
		fprintf(stderr, "hull: import: out of memory\n");
		status = 2;
	} else {
		printf("(build\n  (base ");
		/* base is a token; a string keeps a slash and a colon safe. */
		printf("\"%s\")", base);
		if (rt.len > 0u)
			printf("\n  (runtime%s)", rt.data);
		if (stages.len > 0u || b.images.len > 0u)
			printf("\n  (stages%s%s\n  )", b.images.len > 0u ? b.images.data : "",
			       stages.len > 0u ? stages.data : "");
		/* The steps' closing paren is on its own line: the last entry may be
		 * a `;` comment, which would swallow a paren on the same line. */
		if (b.steps.len > 0u)
			printf("\n  (steps%s\n  )", b.steps.data);
		printf(")\n");
	}
	free(base);
	free(b.steps.data);
	free(b.shell.data);
	free(b.binds.data);
	free(b.discards.data);
	free(b.images.data);
	free(rt.data);
	free(after.data);
	free(stages.data);
	return status;
}

/* --- compose ------------------------------------------------------------- */

static hull_compose_build builds[MAX_COMPOSE_BUILDS];
static unsigned           build_count;
static char               build_project[64];

unsigned hull_compose_builds(const hull_compose_build **list)
{
	*list = builds;
	return build_count;
}

/* A docker-compose.yml to a (machines ...) file (section 9, J.7). Only a
 * common block subset of YAML is read; what it cannot map onto hull's model
 * it says in a `;` comment. depends_on is (after ...), and a healthcheck
 * (ready ...), so a service starts once those it depends on are up, as
 * under compose. A network is a segment
 * (Appendix D) named PROJECT-NETWORK, as compose names it PROJECT_NETWORK
 * but for the `_` a segment's name cannot hold, and addressed, so that its
 * services find each other by name as they do under compose: a service
 * with no networks and no network_mode is on `default`, as under compose.
 */
#define MAX_NETS 16
typedef struct svc {
	char name[128];
	char source[512];      /* from image: */
	char workdir[512];
	char hostname[256];
	char restart[32];
	char network[8];       /* from network_mode: host, nat or none, or "" */
	sb   command;          /* command:'s words, each quoted, or empty */
	sb   entry;            /* entrypoint:'s */
	int  entry_given;      /* entrypoint: said, if to say none */
	int  completes;        /* another waits for its end */
	sb   env;              /* (NAME "value") entries */
	sb   ports;            /* (port ...) entries */
	sb   volumes;          /* (volume ...) entries */
	sb   notes;            /* this service's `;` annotations */
	int  open;             /* a service is being read */
	int  mode_given;       /* network_mode said, so no network is implied */
	char nets[MAX_NETS][64];
	int  net_count;
	int  net_indent;       /* where a networks map's names are, or -1 */
	char net_current[64];  /* the networks map's name being read */
	sb   after;            /* depends_on, as machine names */
	int  dep_indent;       /* where a depends_on map's names are, or -1 */
	char dep_current[64];  /* the depends_on map's name being read */
	int  health_given;     /* a healthcheck test said */
	int  health_off;       /* disable: true, or a test of NONE */
	int  health_shell;     /* the test is a shell line */
	sb   test;             /* the test's words, CMD's or the line, each quoted */
	int  test_count;
	int  in_test;          /* a block list of the test's words follows */
	char build_context[512];   /* from build:, relative to the file */
	char build_dockerfile[256];
	char build_target[128];
	sb   file_env;         /* env_file:'s `NAME=value` lines, environment: winning */
	char memory[32];       /* from mem_limit: */
	char cpus[16];         /* from cpus:, a whole number */
	char user[128];        /* from user: */
	char shm_size[32];     /* from shm_size: */
	char arch[16];         /* from platform: */
	sb   devices;          /* from devices:, each path quoted */
	int  in_reservations;  /* under deploy:'s reservations:, not its limits: */
	char stop_signal[32];  /* from stop_signal: */
	long stop_ms;          /* from stop_grace_period:, or 0 */
	sb   tmpfs;            /* from tmpfs:, each path quoted */
	sb   hosts;            /* from extra_hosts:, quoted NAME:ADDRESS */
	sb   dns;              /* from dns: */
	sb   sysctls;          /* from sysctls: */
	sb   ulimits;          /* from ulimits: */
	char ulimit_name[32];  /* the name a nested soft: or hard: is under */
	char ulimit_soft[32];
	char ulimit_hard[32];
	int  read_only;        /* from read_only: */
	int  no_new_privs;     /* from security_opt: no-new-privileges */
	hull_build_arg build_arg[HULL_MAX_BUILD_ARGS];
	unsigned build_arg_count;
	int  args_indent;      /* where build's args: key is, or -1 */
	char profile[8][64];   /* from profiles: */
	int  profile_count;
	long interval_ms;      /* compose's own, or -1 for its default */
	long timeout_ms;
	long retries;
	long start_ms;
} svc;

/* The networks a file's services are on, in the order first met, each
 * given its subnet once the project's name is known. */
static char file_nets[MAX_NETS * 8][64];
static int  file_net_count;

/* What the file's top-level networks: say of each, by its name as a
 * label: enable_ipv6, and the subnets its ipam config gives. */
static struct declared {
	char name[64];
	int  ipv6;
	char subnet[64];
	char subnet6[64];
} declared[MAX_NETS * 8];
static int declared_count;

static void as_label(char *out, size_t cap, const char *text);

/* The declared network named `name`, made where `make` and it is not yet;
 * NULL where there is none or no room. */
static struct declared *declared_of(const char *name, int make)
{
	char label[64];

	as_label(label, sizeof label, name);
	for (int i = 0; i < declared_count; i++)
		if (strcmp(declared[i].name, label) == 0)
			return &declared[i];
	if (!make || declared_count == MAX_NETS * 8)
		return NULL;
	memset(&declared[declared_count], 0, sizeof declared[0]);
	snprintf(declared[declared_count].name, sizeof declared[0].name, "%s", label);
	return &declared[declared_count++];
}

/* Whether `text` is a network hull takes as a segment's subnet: IPv4,
 * a.b.c.d/n with n from 8 to 29, or IPv6, with n from 48 to 120, its host
 * bits clear, as the spec checks them. */
static int usable_subnet(const char *text, int six)
{
	char          copy[64];
	char         *slash;
	unsigned char address[16];
	unsigned long prefix;
	unsigned      bits = six ? 128u : 32u;

	snprintf(copy, sizeof copy, "%s", text);
	if ((slash = strchr(copy, '/')) == NULL)
		return 0;
	*slash = '\0';
	prefix = strtoul(slash + 1, NULL, 10);
	if (inet_pton(six ? AF_INET6 : AF_INET, copy, address) != 1 ||
	    prefix < (six ? 48u : 8u) || prefix > (six ? 120u : 29u))
		return 0;
	for (unsigned bit = (unsigned)prefix; bit < bits; bit++)
		if (address[bit / 8u] & (0x80u >> (bit % 8u)))
			return 0;
	return 1;
}

/* `text` as a DNS label, as a segment's and a machine's name must be:
 * lowercase, `-` for anything else, none leading, trailing or doubled,
 * at most 63; "x" where nothing is left. */
static void as_label(char *out, size_t cap, const char *text)
{
	size_t n = 0u;

	for (const char *c = text; *c != '\0' && n + 1u < cap && n < 63u; c++) {
		char ch = (char)tolower((unsigned char)*c);

		if (!isalnum((unsigned char)ch))
			ch = '-';
		if (ch == '-' && (n == 0u || out[n - 1u] == '-'))
			continue;
		out[n++] = ch;
	}
	while (n > 0u && out[n - 1u] == '-')
		n--;
	if (n == 0u && cap > 1u)
		out[n++] = 'x';
	out[n] = '\0';
}

/* Put the service on network `name`, once. */
static void svc_join(svc *s, const char *name)
{
	char label[64];

	as_label(label, sizeof label, name);
	for (int i = 0; i < s->net_count; i++)
		if (strcmp(s->nets[i], label) == 0)
			return;
	if (s->net_count < MAX_NETS)
		snprintf(s->nets[s->net_count++], sizeof s->nets[0], "%s", label);
}

/* The scalar `s` without surrounding quotes and outer space. */
static char *scalar(char *s)
{
	size_t n;

	s = trim(s);
	n = strlen(s);
	if (n >= 2u && (s[0] == '"' || s[0] == '\'') && s[n - 1u] == s[0]) {
		int   escapes = s[0] == '"';
		char *to;

		s[n - 1u] = '\0';
		s++;
		/* As hull_yaml_write() wrote them. */
		to = s;
		for (const char *c = s; escapes && *c != '\0'; c++) {
			if (*c == '\\' && c[1] != '\0') {
				c++;
				*to++ = *c == 'n' ? '\n' : *c == 't' ? '\t' : *c;
			} else {
				*to++ = *c;
			}
		}
		if (escapes)
			*to = '\0';
	}
	return s;
}

/* A flow list `[a, "b"]` into `args` (pointers into `s`, rewritten), or -1
 * where `s` is not one. Bare and quoted items, which is all compose uses. */
static int flow_list(char *s, char **args, int max)
{
	int n = 0;

	s = trim(s);
	if (*s != '[')
		return -1;
	s++;
	for (;;) {
		char *out;
		char  q = 0;
		char  stop;

		while (*s == ' ' || *s == '\t' || *s == ',')
			s++;
		if (*s == ']')
			return n;
		if (n == max)
			return -1;
		if (*s == '"' || *s == '\'') {
			q = *s++;
		}
		args[n++] = out = s;
		while (*s != '\0' && (q ? *s != q : (*s != ',' && *s != ']'))) {
			if (*s == '\\' && q && s[1] != '\0')
				s++;
			*out++ = *s++;
		}
		if (q && *s == q)
			s++;
		else
			while (out > args[n - 1] && (out[-1] == ' ' || out[-1] == '\t'))
				out--;
		/* An unquoted item is ended in place, which overwrites the `,` or
		 * `]` that ended it: so what that was is read first. */
		stop = *s;
		*out = '\0';
		if (stop == '\0')
			return -1;
		if (!q) {
			if (stop == ']')
				return n;
			s++;
		}
	}
}

static void svc_note(svc *s, const char *why, const char *text)
{
	if (warnings != NULL)
		fprintf(warnings, "%s: %s: %s%s%s\n", warned_path, s->name, why,
		        text != NULL && text[0] != '\0' ? ": " : "", text != NULL ? text : "");
	sb_str(&s->notes, "\n    ; ");
	sb_str(&s->notes, why);
	if (text != NULL && text[0] != '\0') {
		sb_str(&s->notes, ": ");
		sb_str(&s->notes, text);
	}
}

/* K=V (compose list form, its quotes off already) or K: V (map form) into
 * the env list. */
static void compose_env(svc *s, char *item, int map_form)
{
	char *eq = map_form ? strchr(item, ':') : strchr(item, '=');

	if (eq == NULL) {
		svc_note(s, "environment entry without a value not translated", item);
		return;
	}
	*eq = '\0';
	sb_str(&s->env, " (");
	sb_str(&s->env, trim(item));
	sb_str(&s->env, " ");
	sb_quoted(&s->env, map_form ? scalar(eq + 1) : eq + 1);
	sb_str(&s->env, ")");
}

/* "a" or "a-b" into `*low` and `*high`, ports 1 to 65535: 1, or 0. */
static int port_range(const char *text, unsigned *low, unsigned *high)
{
	char *end;
	unsigned long a = strtoul(text, &end, 10);
	unsigned long b = a;

	if (end == text)
		return 0;
	if (*end == '-') {
		const char *rest = end + 1;

		b = strtoul(rest, &end, 10);
		if (end == rest)
			return 0;
	}
	if (*end != '\0' || a < 1u || b > 65535u || b < a)
		return 0;
	*low = (unsigned)a;
	*high = (unsigned)b;
	return 1;
}

/* "[ip:][host:]guest[/proto]" -> a (port ...) each. A host ip is left, a
 * machine's ports being on its own address (goal 7), and said; a range,
 * "8000-8002:9000-9002" or "8000-8002", is its ports one by one, 64 at
 * most, the two ranges of one length. */
static void compose_port(svc *s, char *spec)
{
	char    *p = scalar(spec);
	char     given[256];
	char    *slash;
	char    *colon;
	char    *host;
	char    *guest;
	char     proto[8] = "";
	unsigned host_low;
	unsigned host_high;
	unsigned guest_low;
	unsigned guest_high;

	snprintf(given, sizeof given, "%s", p);
	slash = strrchr(p, '/');
	if (slash != NULL) {
		*slash = '\0';
		snprintf(proto, sizeof proto, "%s", slash + 1);
	}
	/* An ip first, [v6] or v4, where there are three parts. */
	if (p[0] == '[') {
		char *close = strchr(p, ']');

		if (close == NULL || close[1] != ':') {
			svc_note(s, "port not translated", p);
			return;
		}
		*close = '\0';
		svc_note(s, "port's host ip left: it is on the machine's own address", p + 1);
		p = close + 2;
	} else if ((colon = strchr(p, ':')) != NULL && strchr(colon + 1, ':') != NULL) {
		*colon = '\0';
		svc_note(s, "port's host ip left: it is on the machine's own address", p);
		p = colon + 1;
	}
	colon = strchr(p, ':');
	host = p;
	guest = colon != NULL ? colon + 1 : p;
	if (colon != NULL)
		*colon = '\0';
	if (!port_range(host, &host_low, &host_high) || !port_range(guest, &guest_low, &guest_high) ||
	    host_high - host_low != guest_high - guest_low || host_high - host_low >= 64u) {
		svc_note(s, "port not translated", given);
		return;
	}
	for (unsigned i = 0u; i <= host_high - host_low; i++) {
		char text[64];

		snprintf(text, sizeof text, " (port (host %u) (guest %u)", host_low + i, guest_low + i);
		sb_str(&s->ports, text);
		if (proto[0] != '\0' && strcmp(proto, "tcp") != 0) {
			sb_str(&s->ports, " (proto ");
			sb_str(&s->ports, proto);
			sb_str(&s->ports, ")");
		}
		sb_str(&s->ports, ")");
	}
}

/* "host:guest[:ro]" -> a (volume ...). A named volume, no leading /, is
 * noted: hull has no named volumes. */
/* $XDG_DATA_HOME/hull/compose/PROJECT/NAME into `out`, made where the
 * dialect reads the file, `hull import` only printing one: 1, or 0. */
static int named_volume(const char *name, char *out, size_t cap)
{
	const char *data = getenv("XDG_DATA_HOME");
	const char *home = getenv("HOME");
	char        base[4000];
	char        step[4400];

	if (strchr(name, '/') != NULL)
		return 0;
	if (data != NULL && data[0] != '\0')
		snprintf(base, sizeof base, "%s", data);
	else if (home != NULL && home[0] != '\0')
		snprintf(base, sizeof base, "%s/.local/share", home);
	else
		return 0;
	snprintf(out, cap, "%s/hull/compose/%s/%s", base, build_project, name);
	if (warnings == NULL)
		return 1;
	for (char *slash = strchr(out + 1, '/'); slash != NULL; slash = strchr(slash + 1, '/')) {
		snprintf(step, sizeof step, "%.*s", (int)(slash - out), out);
		mkdir(step, 0700);
	}
	return mkdir(out, 0700) == 0 || errno == EEXIST;
}

static void compose_volume(svc *s, char *spec)
{
	char *p = scalar(spec);
	char *c1 = strchr(p, ':');
	char *c2;
	char  kept[4400];
	int   ro;
	int   named = 0;

	/* An anonymous volume, a guest path alone: compose keeps one across
	 * `up` by taking the last container's, so it is the service's own
	 * named volume, SERVICE-PATH with its slashes made dashes, filled from
	 * the image as compose fills it. */
	if (c1 == NULL) {
		char anonymous[300];
		int  n = snprintf(anonymous, sizeof anonymous, "%s%s", s->name, trim(p));

		for (char *c = anonymous; n > 0 && *c != '\0'; c++)
			if (*c == '/')
				*c = '-';
		while (n > 0 && anonymous[n - 1] == '-')
			anonymous[--n] = '\0';
		if (n <= 0 || (size_t)n >= sizeof anonymous || trim(p)[0] != '/' ||
		    !named_volume(anonymous, kept, sizeof kept)) {
			svc_note(s, "anonymous volume not translated", p);
			return;
		}
		svc_note(s, "anonymous volume kept as the service's own, filled from the image when "
		         "empty, at", kept);
		sb_str(&s->volumes, " (volume (host ");
		sb_quoted(&s->volumes, kept);
		sb_str(&s->volumes, ") (guest ");
		sb_quoted(&s->volumes, trim(p));
		sb_str(&s->volumes, ") (fill image))");
		return;
	}
	*c1 = '\0';
	/* A named volume outlives the machine, so it is a directory of the
	 * user's, the project's and its name's, made as the dialect reads the
	 * file: a database's data survives a `hull up` as under compose. */
	if (p[0] != '/' && p[0] != '.' && p[0] != '~') {
		if (!named_volume(p, kept, sizeof kept)) {
			svc_note(s, "named volume not translated", p);
			return;
		}
		svc_note(s, "named volume kept, filled from the image when empty, at", kept);
		p = kept;
		named = 1;
	}
	c2 = strchr(c1 + 1, ':');
	ro = c2 != NULL && strstr(c2, "ro") != NULL;
	if (c2 != NULL)
		*c2 = '\0';
	sb_str(&s->volumes, " (volume (host ");
	sb_quoted(&s->volumes, p);
	sb_str(&s->volumes, ") (guest ");
	sb_quoted(&s->volumes, trim(c1 + 1));
	sb_str(&s->volumes, ")");
	if (ro)
		sb_str(&s->volumes, " (mode ro)");
	/* Compose fills a named volume from the image the first time it is
	 * used, as (fill image) does. */
	if (named)
		sb_str(&s->volumes, " (fill image)");
	sb_str(&s->volumes, ")");
}

/* `/path` or `/path:size=64m,mode=...`: the path and its size, as
 * (tmpfs ...) takes one; its other options said and left. */
static void compose_tmpfs(svc *s, char *spec)
{
	char *options = strchr(spec, ':');
	char  place[4200];
	char  sized[40] = "";

	if (options != NULL)
		*options++ = '\0';
	if (spec[0] != '/') {
		svc_note(s, "tmpfs not translated", spec);
		return;
	}
	for (char *save = NULL, *option = options != NULL ? strtok_r(options, ",", &save) : NULL;
	     option != NULL; option = strtok_r(NULL, ",", &save)) {
		const char *size = strncmp(option, "size=", 5u) == 0 ? option + 5 : "";
		size_t      digits = strspn(size, "0123456789");

		if (digits != 0u && digits < 19u && size[0] != '0' &&
		    (size[digits] == '\0' || (strchr("kKmMgG", size[digits]) != NULL && size[digits + 1u] == '\0')))
			snprintf(sized, sizeof sized, ":size=%.*s%c", (int)digits, size,
			         toupper((unsigned char)size[digits]));
		else
			svc_note(s, "tmpfs option not translated", option);
	}
	snprintf(place, sizeof place, "%s%s", spec, sized);
	sb_str(&s->tmpfs, " ");
	sb_quoted(&s->tmpfs, place);
}

static void compose_word(sb *list, const char *word)
{
	sb_str(list, " ");
	sb_quoted(list, word);
}

/* `name:address` or the newer `name=address`, as hull's NAME:ADDRESS. */
static void compose_host(svc *s, char *entry)
{
	char *equals = strchr(entry, '=');

	if (equals != NULL)
		*equals = ':';
	compose_word(&s->hosts, entry);
}

/* The limit whose `soft:` and `hard:`, in either order, have been read, one
 * given alone being both. */
static void nested_limit(svc *s)
{
	char line[128];

	if (s->ulimit_soft[0] != '\0' || s->ulimit_hard[0] != '\0') {
		snprintf(line, sizeof line, "%s=%s:%s", s->ulimit_name,
		         s->ulimit_soft[0] != '\0' ? s->ulimit_soft : s->ulimit_hard,
		         s->ulimit_hard[0] != '\0' ? s->ulimit_hard : s->ulimit_soft);
		compose_word(&s->ulimits, line);
	}
	s->ulimit_soft[0] = s->ulimit_hard[0] = '\0';
}

/* A map's entry of extra_hosts:, sysctls: or ulimits:, `KEY: VALUE`, a limit's
 * `soft:` and `hard:` nested under its name. */
static void compose_pair(svc *s, const char *field, char *content)
{
	char  line[300];
	char *colon = strchr(content, ':');
	char *key = content;
	char *value;

	if (colon == NULL)
		return;
	*colon = '\0';
	key = trim(key);
	value = scalar(trim(colon + 1));
	if (strcmp(field, "extra_hosts") == 0) {
		snprintf(line, sizeof line, "%s:%s", key, value);
		compose_word(&s->hosts, line);
	} else if (strcmp(field, "sysctls") == 0) {
		snprintf(line, sizeof line, "%s=%s", key, value);
		compose_word(&s->sysctls, line);
	} else if (strcmp(key, "soft") == 0) {
		snprintf(s->ulimit_soft, sizeof s->ulimit_soft, "%s", value);
	} else if (strcmp(key, "hard") == 0) {
		snprintf(s->ulimit_hard, sizeof s->ulimit_hard, "%s", value);
	} else if (value[0] == '\0') {
		nested_limit(s);
		snprintf(s->ulimit_name, sizeof s->ulimit_name, "%s", key);
	} else {
		nested_limit(s);
		snprintf(line, sizeof line, "%s=%s", key, value);
		compose_word(&s->ulimits, line);
	}
}

static void svc_reset(svc *s)
{
	free(s->after.data);
	free(s->command.data);
	free(s->entry.data);
	free(s->env.data);
	free(s->ports.data);
	free(s->volumes.data);
	free(s->notes.data);
	free(s->file_env.data);
	free(s->tmpfs.data);
	free(s->devices.data);
	free(s->hosts.data);
	free(s->dns.data);
	free(s->sysctls.data);
	free(s->ulimits.data);
	free(s->test.data);
	memset(s, 0, sizeof *s);
	s->dep_indent  = -1;
	s->args_indent = -1;
	s->interval_ms = -1;
	s->timeout_ms  = -1;
	s->retries     = -1;
	s->start_ms    = -1;
}

/* A compose duration, `1m30s` or `500ms`, in milliseconds; -1 where it is
 * not one. */
static long compose_ms(const char *text)
{
	static const struct { const char *unit; long ms; } units[] = {
		{ "ms", 1 }, { "us", 0 }, { "ns", 0 }, { "h", 3600000 }, { "m", 60000 }, { "s", 1000 },
	};
	long total = 0;

	if (*text == '\0')
		return -1;
	while (*text != '\0') {
		char  *end;
		double n = strtod(text, &end);
		size_t i;

		if (end == text)
			return -1;
		for (i = 0u; i < sizeof units / sizeof units[0]; i++)
			if (strncmp(end, units[i].unit, strlen(units[i].unit)) == 0)
				break;
		if (i == sizeof units / sizeof units[0])
			return -1;
		/* Not a duration where it is negative, not a number, or past
		 * a thousand years, which a long need not hold as a double. */
		n *= (double)units[i].ms;
		if (!(n >= 0.0) || n > 3.2e13 || (double)total + n > 3.2e13)
			return -1;
		total += (long)n;
		text = end + strlen(units[i].unit);
	}
	return total;
}

/* depends_on's `name`, as the machine it became. */
static void svc_after(svc *s, const char *name)
{
	char label[64];

	as_label(label, sizeof label, name);
	sb_str(&s->after, " ");
	sb_str(&s->after, label);
}

/* Whether COMPOSE_PROFILES, comma-separated, names one of the service's. */
static int profile_active(const svc *s)
{
	const char *active = getenv("COMPOSE_PROFILES");
	char        list[512];
	char       *save;

	if (active == NULL)
		return 0;
	snprintf(list, sizeof list, "%s", active);
	for (char *w = strtok_r(list, ",", &save); w != NULL; w = strtok_r(NULL, ",", &save))
		for (int i = 0; i < s->profile_count; i++)
			if (strcmp(s->profile[i], trim(w)) == 0 || strcmp(trim(w), "*") == 0)
				return 1;
	return 0;
}

/* `NAME=value` or `NAME: value`, a build's arg. */
static void svc_build_arg(svc *s, char *text, char separator)
{
	char *at = strchr(text, separator);

	if (at == NULL) {
		svc_note(s, "build arg with no value not translated", text);
		return;
	}
	if (s->build_arg_count == HULL_MAX_BUILD_ARGS) {
		svc_note(s, "build arg past the most kept not translated", text);
		return;
	}
	*at = '\0';
	snprintf(s->build_arg[s->build_arg_count].name, sizeof s->build_arg[0].name, "%s", trim(text));
	if ((size_t)snprintf(s->build_arg[s->build_arg_count].value, sizeof s->build_arg[0].value, "%s",
	                     scalar(at + 1)) >= sizeof s->build_arg[0].value) {
		svc_note(s, "build arg longer than hull keeps not translated", text);
		return;
	}
	s->build_arg_count++;
}

/* A healthcheck's test: a flow list, a block list's first word, or a line. */
static void svc_test_word(svc *s, const char *word)
{
	if (s->test_count == 0) {
		s->health_given = 1;
		if (strcmp(word, "NONE") == 0) {
			s->health_off = 1;
			return;
		}
		if (strcmp(word, "CMD-SHELL") == 0) {
			s->health_shell = 1;
			s->test_count = -1;  /* the word is no word of the command */
		} else if (strcmp(word, "CMD") == 0) {
			s->test_count = -1;
		}
		if (s->test_count == -1) {
			s->test_count = 0;
			s->in_test = 2;      /* the marker is read; words follow */
			return;
		}
	}
	sb_str(&s->test, " ");
	sb_quoted(&s->test, word);
	s->test_count++;
}

/* The buffered service, as a (name ...) machine, its closing paren on its
 * own line lest a trailing note comment it out. */
static void svc_flush(svc *s, sb *out)
{
	if (!s->open)
		return;
	/* As compose: a service with profiles runs only where one is asked
	 * for, by COMPOSE_PROFILES, which `hull up --profile` adds to. */
	if (s->profile_count > 0 && !profile_active(s)) {
		if (warnings != NULL)
			fprintf(warnings, "%s: %s: left out: none of its profiles is active\n", warned_path,
			        s->name);
		sb_str(out, "\n  ; ");
		sb_str(out, s->name);
		sb_str(out, " left out: none of its profiles is active");
		svc_reset(s);
		return;
	}
	nested_limit(s);
	/* An env_file's names, but those environment: gave, which win. */
	if (s->file_env.len > 0u) {
		char *save;

		for (char *w = strtok_r(s->file_env.data, "\n", &save); w != NULL;
		     w = strtok_r(NULL, "\n", &save)) {
			char   wanted[200];
			size_t n = strcspn(w, "=");

			snprintf(wanted, sizeof wanted, "(%.*s ", (int)n, w);
			if (s->env.data == NULL || strstr(s->env.data, wanted) == NULL)
				compose_env(s, w, 0);
		}
	}
	/* build: the service's image is what `hull up` makes of its Dockerfile,
	 * under a ref of the project's, even where an image: names it too. */
	if (s->build_context[0] != '\0' || s->build_dockerfile[0] != '\0') {
		if (build_count == MAX_COMPOSE_BUILDS) {
			svc_note(s, "build not translated", "too many services build");
		} else {
			hull_compose_build *b = &builds[build_count++];

			snprintf(b->ref, sizeof b->ref, "compose/%s/%s", build_project, s->name);
			snprintf(b->context, sizeof b->context, "%s",
			         s->build_context[0] != '\0' ? s->build_context : ".");
			snprintf(b->dockerfile, sizeof b->dockerfile, "%s",
			         s->build_dockerfile[0] != '\0' ? s->build_dockerfile : "Dockerfile");
			snprintf(b->target, sizeof b->target, "%s", s->build_target);
			memcpy(b->args, s->build_arg, sizeof b->args);
			b->arg_count = s->build_arg_count;
			snprintf(s->source, sizeof s->source, "%s", b->ref);
			svc_note(s, "built by hull up from its Dockerfile, as", b->ref);
		}
	}
	if (s->source[0] == '\0' && warnings != NULL) {
		fprintf(warnings, "%s: %s: no image to run it from\n", warned_path, s->name);
		unrunnable = 1;
	}
	{
		char label[64];

		as_label(label, sizeof label, s->name);
		if (strcmp(label, s->name) != 0) {
			char why[200];

			snprintf(why, sizeof why, "a machine's name is a DNS label, so this one is %s",
			         label);
			svc_note(s, why, NULL);
			snprintf(s->name, sizeof s->name, "%s", label);
		}
	}
	if (!s->mode_given && s->net_count == 0)
		svc_join(s, "default");
	sb_str(out, "\n  (");
	sb_str(out, s->name);
	sb_str(out, " (source ");
	sb_quoted(out, s->source[0] != '\0' ? s->source : "SET-A-SOURCE");
	sb_str(out, ")");
	/* A container never writes its image, its writes being a layer of its
	 * own: a directory named as the image is run so, as a stored image
	 * already is. */
	if (strncmp(s->source, "dir:", 4u) == 0)
		sb_str(out, " (mutable overlay)");
	/* An entrypoint: of its own runs, then its command:'s words; with none,
	 * command:'s words are what the image's entrypoint is given. */
	if (s->entry.len > 0u || (s->entry_given && s->command.len > 0u)) {
		sb_str(out, " (command");
		sb_add(out, s->entry.data != NULL ? s->entry.data : "", s->entry.len);
		sb_add(out, s->command.data != NULL ? s->command.data : "", s->command.len);
		sb_str(out, ")");
	} else if (s->command.len > 0u) {
		sb_str(out, " (arguments");
		sb_add(out, s->command.data, s->command.len);
		sb_str(out, ")");
	}
	if (s->env.len > 0u) {
		sb_str(out, " (env");
		sb_add(out, s->env.data, s->env.len);
		sb_str(out, ")");
	}
	/* docker discards published ports under host, and refuses them under
	 * none; hull refuses both, so they go, said, rather than leave a file
	 * that does not plan. */
	if (s->ports.len > 0u && (strcmp(s->network, "host") == 0 || strcmp(s->network, "none") == 0)) {
		svc_note(s, "ports not translated", strcmp(s->network, "host") == 0 ?
		         "network_mode host is the host's network, where a port is the host's own" :
		         "network_mode none has no network to put a port on");
	} else if (s->ports.len > 0u) {
		sb_str(out, " (ports");
		sb_add(out, s->ports.data, s->ports.len);
		sb_str(out, ")");
	}
	if (s->network[0] != '\0') {
		sb_str(out, " (network ");
		sb_str(out, s->network);
		sb_str(out, ")");
	}
	/* Each network as a mark the whole file's translation replaces with
	 * the segment, its name and subnet known only once the file is read. */
	if (!s->mode_given && s->net_count > 0) {
		sb_str(out, " (segments");
		for (int i = 0; i < s->net_count; i++) {
			int known = 0;

			while (known < file_net_count && strcmp(file_nets[known], s->nets[i]) != 0)
				known++;
			if (known == file_net_count && file_net_count < MAX_NETS * 8)
				snprintf(file_nets[file_net_count++], sizeof file_nets[0], "%s", s->nets[i]);
			sb_str(out, " \001");
			sb_str(out, s->nets[i]);
			sb_str(out, "\002");
		}
		sb_str(out, ")");
	}
	if (s->volumes.len > 0u) {
		sb_str(out, " (volumes");
		sb_add(out, s->volumes.data, s->volumes.len);
		sb_str(out, ")");
	}
	if (s->workdir[0] != '\0') {
		sb_str(out, " (workdir ");
		sb_quoted(out, s->workdir);
		sb_str(out, ")");
	}
	if (s->hostname[0] != '\0') {
		sb_str(out, " (hostname ");
		sb_quoted(out, s->hostname);
		sb_str(out, ")");
	}
	if (s->memory[0] != '\0') {
		sb_str(out, " (memory ");
		sb_quoted(out, s->memory);
		sb_str(out, ")");
	}
	if (s->read_only)
		sb_str(out, s->no_new_privs ? " (security (readonly_root true))" :
		                              " (security (readonly_root true) (no_new_privs false))");
	if (s->arch[0] != '\0') {
		sb_str(out, " (arch ");
		sb_str(out, s->arch);
		sb_str(out, ")");
	}
	if (s->devices.data != NULL) {
		sb_str(out, " (devices (node");
		sb_str(out, s->devices.data);
		sb_str(out, "))");
	}
	{
		const struct { const char *key; const sb *list; } lists[] = {
			{ "hosts", &s->hosts }, { "dns", &s->dns }, { "sysctls", &s->sysctls },
			{ "ulimits", &s->ulimits },
		};

		for (size_t i = 0u; i < sizeof lists / sizeof lists[0]; i++)
			if (lists[i].list->data != NULL) {
				sb_str(out, " (");
				sb_str(out, lists[i].key);
				sb_str(out, lists[i].list->data);
				sb_str(out, ")");
			}
	}
	if (s->tmpfs.data != NULL) {
		sb_str(out, " (tmpfs");
		sb_str(out, s->tmpfs.data);
		sb_str(out, ")");
	}
	if (s->shm_size[0] != '\0') {
		sb_str(out, " (shm_size ");
		sb_quoted(out, s->shm_size);
		sb_str(out, ")");
	}
	if (s->stop_signal[0] != '\0') {
		sb_str(out, " (stop_signal ");
		sb_quoted(out, s->stop_signal);
		sb_str(out, ")");
	}
	if (s->stop_ms > 0) {
		char grace[32];

		snprintf(grace, sizeof grace, "%lds", (s->stop_ms + 999) / 1000);
		sb_str(out, " (stop_grace ");
		sb_quoted(out, grace);
		sb_str(out, ")");
	}
	if (s->user[0] != '\0') {
		sb_str(out, " (user ");
		sb_quoted(out, s->user);
		sb_str(out, ")");
	}
	if (s->cpus[0] != '\0') {
		sb_str(out, " (cpus ");
		sb_str(out, s->cpus);
		sb_str(out, ")");
	}
	if (s->restart[0] != '\0') {
		sb_str(out, " (restart ");
		sb_str(out, s->restart);
		sb_str(out, ")");
	}
	if (s->after.len > 0u) {
		sb_str(out, " (after");
		sb_add(out, s->after.data, s->after.len);
		sb_str(out, ")");
	}
	/* A healthcheck as (ready ...): its test the command, its interval
	 * the interval, and the longest compose waits before calling the
	 * service unhealthy the timeout -- start_period, then retries checks
	 * each of an interval and at most a timeout. compose's defaults: 30s,
	 * 30s, 3 and 0. */
	if (s->completes) {
		sb_str(out, " (ready (ended true))");
	} else if (s->health_given && !s->health_off && s->test_count > 0) {
		long interval = s->interval_ms >= 0 ? s->interval_ms : 30000;
		long each     = s->timeout_ms >= 0 ? s->timeout_ms : 30000;
		long retries  = s->retries >= 0 ? s->retries : 3;
		long start    = s->start_ms >= 0 ? s->start_ms : 0;
		long total    = start + retries * (interval + each);
		char text[64];

		sb_str(out, " (ready (command");
		if (s->health_shell)
			sb_str(out, " \"/bin/sh\" \"-c\"");
		sb_add(out, s->test.data, s->test.len);
		snprintf(text, sizeof text, ") (interval \"%lds\") (timeout \"%lds\"))",
		         interval < 1000 ? 1 : (interval + 999) / 1000,
		         total < 1000 ? 1 : (total + 999) / 1000);
		sb_str(out, text);
	}
	/* Docker sets no_new_privs only where a file asks, and an image counts on
	 * that: pgAdmin's binds its port by a file capability, sudo and ping by
	 * setuid. In the machine's user namespace neither reaches the host. */
	if (!s->read_only && !s->no_new_privs)
		sb_str(out, "\n    (security (no_new_privs false))");
	sb_add(out, s->notes.data ? s->notes.data : "", s->notes.len);
	sb_str(out, "\n  )");
	svc_reset(s);
}

/* The leading-space count, and the content after it. Tabs in the indent are
 * YAML-illegal; treat one as a space and let the shape fall where it may. */
static int indent_of(const char *line, const char **content)
{
	int n = 0;

	while (line[n] == ' ' || line[n] == '\t')
		n++;
	*content = line + n;
	return n;
}

/* A /24 under 10.160.0.0/11 for each of the file's networks, drawn from
 * its segment's name by FNV-1a so that it is the same each run, and the
 * next one along where two of the file's would be one, which a file may
 * not hold; and `text` with each network's mark made its segment. */
static char *segments(char *text, const char *project)
{
	unsigned subnet[MAX_NETS * 8];
	sb       out = { NULL, 0u, 0u, 0 };
	sb       notes = { NULL, 0u, 0u, 0 };

	for (int i = 0; i < file_net_count; i++) {
		char     form[160];
		char     segment[64];
		uint32_t h = 2166136261u;

		snprintf(form, sizeof form, "%.63s-%.63s", project, file_nets[i]);
		as_label(segment, sizeof segment, form);
		for (const char *c = segment; *c != '\0'; c++)
			h = (h ^ (uint8_t)*c) * 16777619u;
		subnet[i] = h % 8192u;
		for (int j = 0; j < i; j++)
			if (subnet[j] == subnet[i]) {
				subnet[i] = (subnet[i] + 1u) % 8192u;
				j = -1;
			}
	}
	for (const char *c = text; *c != '\0'; c++) {
		const char *end;
		char        net[64];
		char        segment[64];
		char        form[320];
		int         i = 0;

		if (*c != '\001' || (end = strchr(c, '\002')) == NULL) {
			sb_add(&out, c, 1u);
			continue;
		}
		snprintf(net, sizeof net, "%.*s", (int)(end - c - 1), c + 1);
		while (i < file_net_count && strcmp(file_nets[i], net) != 0)
			i++;
		snprintf(form, sizeof form, "%.63s-%.63s", project, net);
		as_label(segment, sizeof segment, form);
		{
			const struct declared *d = declared_of(net, 0);
			char                   v4[64];
			char                   v6[64] = "";

			/* Its ipam subnets where hull can take them, else drawn: IPv4
			 * under 10.160.0.0/11, and for enable_ipv6 a ULA /64 drawn by
			 * FNV-1a from the segment's name, as RFC 4193 draws a global
			 * id at random, so each is the same each run. */
			if (d != NULL && d->subnet[0] != '\0' && usable_subnet(d->subnet, 0))
				snprintf(v4, sizeof v4, "%s", d->subnet);
			else
				snprintf(v4, sizeof v4, "10.%u.%u.0/24",
				         160u + (i < file_net_count ? subnet[i] / 256u : 0u),
				         i < file_net_count ? subnet[i] % 256u : 0u);
			if (d != NULL && d->subnet6[0] != '\0' && usable_subnet(d->subnet6, 1)) {
				snprintf(v6, sizeof v6, "%s", d->subnet6);
			} else if (d != NULL && (d->ipv6 || d->subnet6[0] != '\0')) {
				uint64_t h = 14695981039346656037u;

				for (const char *p = segment; *p != '\0'; p++)
					h = (h ^ (uint8_t)*p) * 1099511628211u;
				snprintf(v6, sizeof v6, "fd%02x:%02x%02x:%02x%02x::/64",
				         (unsigned)(h >> 32 & 0xffu), (unsigned)(h >> 24 & 0xffu),
				         (unsigned)(h >> 16 & 0xffu), (unsigned)(h >> 8 & 0xffu),
				         (unsigned)(h & 0xffu));
			}
			/* Said once per network, at the head of the file: a comment in
			 * a machine's line would end the line. */
			for (int family = 0; d != NULL && family < 2; family++) {
				const char *given = family == 0 ? d->subnet : d->subnet6;
				char        line[300];

				if (given[0] == '\0' || usable_subnet(given, family) ||
				    (notes.data != NULL && strstr(notes.data, given) != NULL))
					continue;
				snprintf(line, sizeof line, "network %s: ipam subnet %s is not one hull takes, "
				         "so one is drawn", net, given);
				sb_str(&notes, "\n; ");
				sb_str(&notes, line);
				if (warnings != NULL)
					fprintf(warnings, "%s: %s\n", warned_path, line);
			}
			if (v6[0] != '\0')
				snprintf(form, sizeof form, "(%s (subnet \"%s\") (subnet6 \"%s\"))", segment, v4,
				         v6);
			else
				snprintf(form, sizeof form, "(%s (subnet \"%s\"))", segment, v4);
		}
		sb_str(&out, form);
		c = end;
	}
	free(text);
	if (out.bad || notes.bad) {
		fprintf(stderr, "hull: import: out of memory\n");
		free(out.data);
		free(notes.data);
		return NULL;
	}
	/* The notes after the opening `(machines`, with the file's others. */
	if (notes.data != NULL && strncmp(out.data, "(machines", 9u) == 0) {
		sb whole = { NULL, 0u, 0u, 0 };

		sb_str(&whole, "(machines");
		sb_str(&whole, notes.data);
		sb_str(&whole, out.data + 9);
		free(out.data);
		out = whole;
		if (out.bad) {
			fprintf(stderr, "hull: import: out of memory\n");
			free(out.data);
			free(notes.data);
			return NULL;
		}
	}
	free(notes.data);
	return out.data;
}

/* The compose project's name, as compose takes it where the file has no
 * `name:`: the name of the directory `path` is in. */
static void project_of(const char *path, char *out, size_t cap)
{
	char        *copy = realpath(path, NULL);
	const char  *slash;

	if (copy == NULL) {
		snprintf(out, cap, "compose");
		return;
	}
	*strrchr(copy, '/') = '\0';
	slash = strrchr(copy, '/');
	snprintf(out, cap, "%s", slash != NULL && slash[1] != '\0' ? slash + 1 : "compose");
	free(copy);
}

/* The compose file `file` as a (machines ...) form, allocated, or NULL
 * having said why; its networks' segments named for `project`. */
/* --- variables ----------------------------------------------------------- */

#define MAX_DOTENV 128u

static char     compose_dir[4096];   /* the file's, for .env and env_file */
static char     dotenv_name[MAX_DOTENV][64];
static char    *dotenv_value[MAX_DOTENV];
static unsigned dotenv_count;

/* A `NAME=value` line of an env file, in place: 1 with `*name` and `*value`
 * set, a leading `export` and the value's quotes gone, or 0 for a blank,
 * a comment or no `=`. */
static int env_line(char *line, char **name, char **value)
{
	char  *text = trim(line);
	char  *eq;
	size_t n;

	text[strcspn(text, "\r\n")] = '\0';
	if (*text == '#' || (eq = strchr(text, '=')) == NULL)
		return 0;
	if (strncmp(text, "export ", 7u) == 0)
		text = trim(text + 7);
	*eq = '\0';
	*name = trim(text);
	*value = trim(eq + 1);
	/* A comment after it, which only a space or a closed quote begins. */
	{
		char  quote = (*value)[0];
		char *end   = quote == '"' || quote == '\'' ? strchr(*value + 1, quote) : NULL;
		char *after = end != NULL ? end + 1 : *value;

		if (end != NULL && after[strspn(after, " \t")] == '#') {
			*after = '\0';
		} else if (end == NULL && *after == '#') {
			*after = '\0';
		} else if (end == NULL) {
			for (; *after != '\0'; after++)
				if ((*after == ' ' || *after == '\t') && after[1 + strspn(after + 1, " \t")] == '#') {
					*after = '\0';
					break;
				}
		}
	}
	n = strlen(*value);
	if (n >= 2u && ((*value)[0] == '"' || (*value)[0] == '\'') && (*value)[n - 1u] == (*value)[0]) {
		(*value)[n - 1u] = '\0';
		(*value)++;
	}
	return (*name)[0] != '\0';
}

/* The .env beside the compose file, as compose reads one. */
static void read_dotenv(void)
{
	char   path[4200];
	char  *line = NULL;
	size_t cap = 0u;
	FILE  *file;

	while (dotenv_count > 0u)
		free(dotenv_value[--dotenv_count]);
	snprintf(path, sizeof path, "%s/.env", compose_dir);
	if ((file = fopen(path, "r")) == NULL)
		return;
	while (dotenv_count < MAX_DOTENV && getline(&line, &cap, file) >= 0) {
		char *name;
		char *value;

		if (env_line(line, &name, &value) && (dotenv_value[dotenv_count] = strdup(value)) != NULL) {
			snprintf(dotenv_name[dotenv_count], sizeof dotenv_name[0], "%s", name);
			dotenv_count++;
		}
	}
	free(line);
	fclose(file);
}

/* A variable's value: the environment's, then .env's, or NULL. */
static const char *compose_variable(const char *name)
{
	const char *value = getenv(name);

	if (value != NULL)
		return value;
	/* Of a name given twice the last, as compose has it. */
	for (unsigned i = dotenv_count; i > 0u; i--)
		if (strcmp(dotenv_name[i - 1u], name) == 0)
			return dotenv_value[i - 1u];
	return NULL;
}

/* `line` with compose's interpolation done, written to `out`: $NAME,
 * ${NAME}, the :- - :? ? :+ + forms, and $$ for a dollar. Unset is empty,
 * and said, as compose says it. */
static void interpolate(const char *line, FILE *out)
{
	while (*line != '\0') {
		const char *end;
		const char *word = NULL;
		const char *close = NULL;
		const char *value;
		char        name[64];
		char        op = '\0';
		int         colon = 0;
		int         braced;
		size_t      n;

		if (*line != '$') {
			fputc(*line++, out);
			continue;
		}
		if (line[1] == '$') {
			fputc('$', out);
			line += 2;
			continue;
		}
		braced = line[1] == '{';
		end = line + 1 + braced;
		n = 0u;
		while ((isalnum((unsigned char)end[n]) || end[n] == '_') && n + 1u < sizeof name) {
			name[n] = end[n];
			n++;
		}
		name[n] = '\0';
		end += n;
		if (n == 0u || isdigit((unsigned char)name[0])) {
			fputc(*line++, out);
			continue;
		}
		if (braced) {
			int depth = 1;

			colon = *end == ':';
			if (strchr("-?+", end[colon]) != NULL && end[colon] != '\0') {
				op = end[colon];
				word = end + colon + 1;
			} else if (*end != '}') {
				fputc(*line++, out);
				continue;
			}
			for (close = end; *close != '\0'; close++) {
				if (close[0] == '$' && close[1] == '{')
					depth++;
				else if (*close == '}' && --depth == 0)
					break;
			}
			if (*close != '}') {
				fputc(*line++, out);
				continue;
			}
		}
		value = compose_variable(name);
		{
			int set = value != NULL && (!colon || value[0] != '\0');

			if (op == '-' && !set) {
				char *inner = strndup(word, (size_t)(close - word));

				if (inner != NULL)
					interpolate(inner, out);
				free(inner);
			} else if (op == '+') {
				if (set)
					fprintf(out, "%.*s", (int)(close - word), word);
			} else if (op == '?' && !set) {
				if (warnings != NULL)
					fprintf(warnings, "%s: required variable %s: %.*s\n", warned_path, name,
					        (int)(close - word), word);
				unrunnable = 1;
			} else if (value != NULL) {
				fputs(value, out);
			} else if (warnings != NULL) {
				fprintf(warnings, "%s: the variable %s is not set, and is empty\n", warned_path,
				        name);
			}
		}
		line = braced ? close + 1 : end;
	}
}

/* The variables of `node` and all under it put in, its values and not its
 * names, as compose does it: once the file is read, so that a quote, a `#`
 * or a `: ` in a password is the value's and no YAML. 0, or -1 where memory
 * ran out. */
static int interpolate_tree(hull_yaml *y, hull_yaml_node *node)
{
	char           *text = NULL;
	size_t          length = 0u;
	FILE           *out;
	hull_yaml_node *made;

	if (node->interpolated)     /* an alias's, met before */
		return 0;
	node->interpolated = 1;
	for (size_t i = 0u; i < node->count; i++)
		if (interpolate_tree(y, node->item[i]) != 0)
			return -1;
	if (node->kind != HULL_YAML_SCALAR || strchr(node->text, '$') == NULL)
		return 0;
	if ((out = open_memstream(&text, &length)) == NULL)
		return -1;
	interpolate(node->text, out);
	made = fclose(out) == 0 ? hull_yaml_new(y, HULL_YAML_SCALAR, text) : NULL;
	free(text);
	if (made == NULL)
		return -1;
	node->text = made->text;
	return 0;
}

/* Keys of hull's own among a service's, no compose file's. */
#define COMPLETES "hull-completes"
#define NOTED     "hull-noted"

/* A line as the words a shell would make of it, with no shell run: what
 * compose does with command: and entrypoint: written as one. NULL where a
 * quote does not close, or memory ran out. */
static hull_yaml_node *shell_words(hull_yaml *y, const char *line)
{
	hull_yaml_node *list = hull_yaml_new(y, HULL_YAML_LIST, NULL);
	char           *word = malloc(strlen(line) + 1u);
	size_t          n = 0u;
	int             any = 0;
	char            q = 0;

	for (const char *c = line; list != NULL && word != NULL; c++) {
		if (*c == '\0' || (q == 0 && isspace((unsigned char)*c))) {
			word[n] = '\0';
			if (q != 0 || (any && hull_yaml_add(y, list, NULL,
			                                    hull_yaml_new(y, HULL_YAML_SCALAR, word)) != 0)) {
				list = NULL;
				break;
			}
			n = 0u;
			any = 0;
			if (*c == '\0')
				break;
		} else if (q == 0 && (*c == '"' || *c == '\'')) {
			q = *c;
			any = 1;
		} else if (q != 0 && *c == q) {
			q = 0;
		} else if (*c == '\\' && q != '\'' && c[1] != '\0' &&
		           (q == 0 || c[1] == '"' || c[1] == '\\' || c[1] == '$' || c[1] == '`' || c[1] == '\n')) {
			c++;
			if (*c != '\n') {
				word[n++] = *c;
				any = 1;
			}
		} else {
			word[n++] = *c;
			any = 1;
		}
	}
	free(word);
	return word != NULL ? list : NULL;
}

static const char *node_text(const hull_yaml_node *map, const char *key, const char *none)
{
	const hull_yaml_node *node = hull_yaml_find(map, key);

	return node != NULL && node->kind == HULL_YAML_SCALAR ? node->text : none;
}

/* `map`'s `key` made `item`, added where it has none. */
static int node_set(hull_yaml *y, hull_yaml_node *map, const char *key, hull_yaml_node *item)
{
	if (item == NULL)
		return -1;
	for (size_t i = 0u; i < map->count; i++)
		if (strcmp(map->key[i], key) == 0) {
			map->item[i] = item;
			return 0;
		}
	return hull_yaml_add(y, map, key, item);
}

static int node_append(hull_yaml *y, hull_yaml_node *map, const char *key, const char *text)
{
	hull_yaml_node *list = hull_yaml_find(map, key);
	hull_yaml_node *made;

	/* A new list, an alias's being another service's too. */
	if ((made = hull_yaml_new(y, HULL_YAML_LIST, NULL)) == NULL)
		return -1;
	if (list != NULL && list->kind == HULL_YAML_SCALAR && hull_yaml_add(y, made, NULL, list) != 0)
		return -1;
	for (size_t i = 0u; list != NULL && list->kind == HULL_YAML_LIST && i < list->count; i++)
		if (hull_yaml_add(y, made, NULL, list->item[i]) != 0)
			return -1;
	return hull_yaml_add(y, made, NULL, hull_yaml_new(y, HULL_YAML_SCALAR, text)) != 0 ? -1 :
	       node_set(y, map, key, made);
}

/* A list whose items may be maps, volumes: and ports: in their long form
 * and the like, made of their short ones. */
static int short_forms(hull_yaml *y, hull_yaml_node *service, const char *name, const char *key,
                       const hull_yaml_node *files)
{
	hull_yaml_node *list = hull_yaml_find(service, key);
	hull_yaml_node *made;

	if (list == NULL || list->kind != HULL_YAML_LIST)
		return 0;
	if ((made = hull_yaml_new(y, HULL_YAML_LIST, NULL)) == NULL)
		return -1;
	for (size_t i = 0u; i < list->count; i++) {
		hull_yaml_node *item = list->item[i];
		char            text[4600] = "";
		const char     *note = NULL;

		/* A config and a secret are a file of the host's, bound read-only
		 * where compose binds it: /NAME, and /run/secrets/NAME, with the
		 * mode it has, so that a server that gives up root reads it. */
		if (files != NULL) {
			const char *source = item->kind == HULL_YAML_SCALAR ? item->text : node_text(item, "source", "");
			const char *file = node_text(hull_yaml_find(files, source), "file", "");
			const char *target = node_text(item, "target", source);
			const char *under = target[0] == '/' ? "" : key[0] == 's' ? "/run/secrets/" : "/";

			if (file[0] == '\0') {     /* left for the reader to say */
				snprintf(text, sizeof text, "%s", source);
			} else {
				snprintf(text, sizeof text, "%s%s:%s%s:ro", file[0] == '/' || file[0] == '.' ||
				         file[0] == '~' ? "" : "./", file, under, target);
				if (node_append(y, service, "volumes", text) != 0)
					return -1;
				text[0] = '\0';
			}
		} else if (item->kind != HULL_YAML_MAP) {
			if (hull_yaml_add(y, made, NULL, item) != 0)
				return -1;
			continue;
		} else if (strcmp(key, "volumes") == 0) {
			const char *type = node_text(item, "type", "volume");
			const char *source = node_text(item, "source", node_text(item, "src", ""));
			const char *target = node_text(item, "target", node_text(item, "destination",
			                               node_text(item, "dst", "")));

			if (strcmp(type, "tmpfs") == 0) {
				if (node_append(y, service, "tmpfs", target) != 0)
					return -1;
			} else if (strcmp(type, "bind") != 0 && strcmp(type, "volume") != 0) {
				note = "volume type not translated";
			} else {
				int bare = strcmp(type, "bind") == 0 && source[0] != '/' && source[0] != '.' &&
				           source[0] != '~';

				snprintf(text, sizeof text, "%s%s%s%s%s", bare ? "./" : "", source,
				         source[0] != '\0' ? ":" : "", target,
				         strcmp(node_text(item, "read_only", "false"), "true") == 0 ? ":ro" : "");
			}
		} else if (strcmp(key, "ports") == 0) {
			const char *target = node_text(item, "target", "");
			const char *published = node_text(item, "published", "");
			const char *host_ip = node_text(item, "host_ip", "");

			snprintf(text, sizeof text, "%s%s%s%s%s/%s", host_ip, host_ip[0] != '\0' ? ":" : "", published,
			         published[0] != '\0' ? ":" : "", target, node_text(item, "protocol", "tcp"));
		} else {
			snprintf(text, sizeof text, "%s", node_text(item, "path", ""));
		}
		if (note != NULL && warnings != NULL)
			fprintf(warnings, "%s: %s: %s\n", warned_path, name, note);
		if (text[0] != '\0' &&
		    hull_yaml_add(y, made, NULL, hull_yaml_new(y, HULL_YAML_SCALAR, text)) != 0)
			return -1;
	}
	return node_set(y, service, key, made);
}

/* environment: names given no value take this environment's, as compose
 * has them, or go where it has none. */
static int env_from_here(hull_yaml *y, hull_yaml_node *service)
{
	hull_yaml_node *env = hull_yaml_find(service, "environment");
	hull_yaml_node *made;

	if (env == NULL || (env->kind != HULL_YAML_MAP && env->kind != HULL_YAML_LIST))
		return 0;
	if ((made = hull_yaml_new(y, env->kind, NULL)) == NULL)
		return -1;
	for (size_t i = 0u; i < env->count; i++) {
		hull_yaml_node *item = env->item[i];
		int             list = env->kind == HULL_YAML_LIST;
		const char     *name = list ? item->text : env->key[i];
		const char     *value;

		if (list ? item->kind == HULL_YAML_SCALAR && strchr(name, '=') == NULL :
		           item->kind == HULL_YAML_NULL) {
			char *text = NULL;

			if ((value = compose_variable(name)) == NULL)
				continue;
			if (list && asprintf(&text, "%s=%s", name, value) < 0)
				return -1;
			item = hull_yaml_new(y, HULL_YAML_SCALAR, list ? text : value);
			free(text);
		}
		if (hull_yaml_add(y, made, list ? NULL : name, item) != 0)
			return -1;
	}
	return node_set(y, service, "environment", made);
}

/* A service that extends: another of the same file takes what it does not
 * say itself, its environment: and other maps name by name. */
static int extend(hull_yaml *y, const hull_yaml_node *services, hull_yaml_node *service, const char *name,
                  unsigned depth)
{
	hull_yaml_node *extends = hull_yaml_find(service, "extends");
	const char     *of;
	hull_yaml_node *base;

	if (extends == NULL || depth > 16u)
		return 0;
	of = extends->kind == HULL_YAML_SCALAR ? extends->text : node_text(extends, "service", "");
	base = hull_yaml_find(extends, "file") == NULL ? hull_yaml_find(services, of) : NULL;
	if (base == NULL || base->kind != HULL_YAML_MAP || base == service) {
		if (warnings != NULL)
			fprintf(warnings, "%s: %s: extends %s not translated: not a service of this file\n",
			        warned_path, name, of);
		return 0;
	}
	if (extend(y, services, base, of, depth + 1u) != 0)
		return -1;
	for (size_t i = 0u; i < base->count; i++) {
		hull_yaml_node *mine = hull_yaml_find(service, base->key[i]);

		if (strcmp(base->key[i], "extends") == 0 || strcmp(base->key[i], "depends_on") == 0)
			continue;
		if (mine == NULL) {
			if (hull_yaml_add(y, service, base->key[i], base->item[i]) != 0)
				return -1;
		} else if (mine->kind == HULL_YAML_MAP && base->item[i]->kind == HULL_YAML_MAP) {
			for (size_t k = 0u; k < base->item[i]->count; k++)
				if (hull_yaml_find(mine, base->item[i]->key[k]) == NULL &&
				    hull_yaml_add(y, mine, base->item[i]->key[k], base->item[i]->item[k]) != 0)
					return -1;
		}
	}
	return 0;
}

/* `map` without its x- names, which are the file's own, and `also`. */
static hull_yaml_node *without_extensions(hull_yaml *y, const hull_yaml_node *map, const char *also)
{
	hull_yaml_node *made = hull_yaml_new(y, HULL_YAML_MAP, NULL);

	for (size_t i = 0u; made != NULL && i < map->count; i++)
		if (strncmp(map->key[i], "x-", 2u) != 0 && strcmp(map->key[i], also) != 0 &&
		    hull_yaml_add(y, made, map->key[i], map->item[i]) != 0)
			return NULL;
	return made;
}

/* The HEALTHCHECK a service's image is built with, its Dockerfile's last one
 * in the stage asked for, as the healthcheck: a compose file would give it;
 * NULL where it has none. An image that is pulled may carry one too, which
 * a stored tree's manifest does not keep. */
static hull_yaml_node *built_health(hull_yaml *y, const hull_yaml_node *build)
{
	const char     *context = build->kind == HULL_YAML_SCALAR ? build->text : node_text(build, "context", ".");
	const char     *target = node_text(build, "target", "");
	hull_yaml_node *health = NULL;
	char            path[4600];
	static char     line[LINE_CAP];
	static char     whole[LINE_CAP];
	size_t          at = 0u;
	int             wanted = 0;      /* in the stage asked for */
	int             past = 0;        /* and it is over */
	FILE           *file;

	snprintf(path, sizeof path, "%s%s%s/%s", context[0] == '/' ? "" : compose_dir,
	         context[0] == '/' ? "" : "/", context, node_text(build, "dockerfile", "Dockerfile"));
	if ((file = fopen(path, "r")) == NULL)
		return NULL;
	while (!past && fgets(line, sizeof line, file) != NULL) {
		char           *p = trim(line);
		size_t          n = strlen(p);
		hull_yaml_node *test;
		char           *words[MAX_WORDS];
		int             count;

		if (*p == '#' || (n == 0u && at > 0u))
			continue;
		if (n > 0u && p[n - 1u] == '\\') {
			p[n - 1u] = ' ';
			at += (size_t)snprintf(whole + at, sizeof whole - at, "%s", p);
			if (at >= sizeof whole)
				break;
			continue;
		}
		snprintf(whole + at, sizeof whole - at, "%s", p);
		at = 0u;
		p = trim(whole);
		if (strncasecmp(p, "FROM ", 5u) == 0) {
			char *as = strcasestr(p, " AS ");

			/* Each stage starts with none, its base's not read here. */
			past = wanted;
			wanted = target[0] != '\0' && as != NULL && strcasecmp(trim(as + 4), target) == 0;
			if (!past)
				health = NULL;
			continue;
		}
		if (strncasecmp(p, "HEALTHCHECK ", 12u) != 0)
			continue;
		p = trim(p + 12);
		if ((health = hull_yaml_new(y, HULL_YAML_MAP, NULL)) == NULL)
			break;
		while (strncmp(p, "--", 2u) == 0) {
			static const char *const options[][2] = {
				{ "--interval=", "interval" }, { "--timeout=", "timeout" },
				{ "--start-period=", "start_period" }, { "--retries=", "retries" },
			};
			char *end = p + strcspn(p, " \t");
			char *next = *end != '\0' ? end + 1 : end;

			*end = '\0';
			for (size_t i = 0u; i < sizeof options / sizeof options[0]; i++)
				if (strncmp(p, options[i][0], strlen(options[i][0])) == 0)
					(void)!node_set(y, health, options[i][1],
					                hull_yaml_new(y, HULL_YAML_SCALAR, p + strlen(options[i][0])));
			p = trim(next);
		}
		if (strncasecmp(p, "CMD", 3u) != 0) {    /* NONE */
			health = NULL;
			continue;
		}
		p = trim(p + 3);
		count = exec_form(p, words, MAX_WORDS);
		if ((test = hull_yaml_new(y, HULL_YAML_LIST, NULL)) == NULL ||
		    hull_yaml_add(y, test, NULL,
		                  hull_yaml_new(y, HULL_YAML_SCALAR, count >= 0 ? "CMD" : "CMD-SHELL")) != 0)
			break;
		for (int i = 0; i < (count >= 0 ? count : 1); i++)
			if (hull_yaml_add(y, test, NULL,
			                  hull_yaml_new(y, HULL_YAML_SCALAR, count >= 0 ? words[i] : p)) != 0)
				break;
		(void)!node_set(y, health, "test", test);
	}
	fclose(file);
	return health;
}

/* depends_on: NAME: condition: service_healthy, where NAME says nothing of
 * its health and its image was not built here with a HEALTHCHECK: docker
 * refuses it, and hull, which can only wait for its start, says so. */
static int healthy(hull_yaml *y, const hull_yaml_node *services, hull_yaml_node *service)
{
	const hull_yaml_node *on = hull_yaml_find(service, "depends_on");

	for (size_t i = 0u; on != NULL && on->kind == HULL_YAML_MAP && i < on->count; i++) {
		char text[300];

		if (strcmp(node_text(on->item[i], "condition", ""), "service_healthy") != 0 ||
		    hull_yaml_find(hull_yaml_find(services, on->key[i]), "healthcheck") != NULL)
			continue;
		snprintf(text, sizeof text, "depends_on %s healthy, and it has no healthcheck here: its start "
		         "is waited for", on->key[i]);
		if (node_set(y, service, NOTED, hull_yaml_new(y, HULL_YAML_SCALAR, text)) != 0)
			return -1;
	}
	return 0;
}

/* depends_on: NAME: condition: service_completed_successfully, a migration's
 * mostly: said of NAME, whose end what is after it then waits for. */
static int completed(hull_yaml *y, hull_yaml_node *services, const hull_yaml_node *service)
{
	const hull_yaml_node *on = hull_yaml_find(service, "depends_on");

	for (size_t i = 0u; on != NULL && on->kind == HULL_YAML_MAP && i < on->count; i++) {
		hull_yaml_node *of = hull_yaml_find(services, on->key[i]);

		if (of != NULL && of->kind == HULL_YAML_MAP &&
		    strcmp(node_text(on->item[i], "condition", ""), "service_completed_successfully") == 0 &&
		    node_set(y, of, COMPLETES, hull_yaml_new(y, HULL_YAML_SCALAR, "true")) != 0)
			return -1;
	}
	return 0;
}

/* A compose file's tree made what the reader below reads a line at a time:
 * long forms short, a command's line its words, what is the file's own gone.
 * 0, or -1 where memory ran out. */
static int compose_tree(hull_yaml *y, hull_yaml_node **root)
{
	static const char *const lists[] = { "configs", "secrets", "volumes", "ports", "env_file" };
	static const hull_yaml_node none = { .kind = HULL_YAML_MAP };
	static const char *const lines[] = { "command", "entrypoint" };
	hull_yaml_node *services = hull_yaml_find(*root, "services");
	hull_yaml_node *made;

	if ((*root)->kind != HULL_YAML_MAP)
		return 0;
	if (services != NULL && services->kind == HULL_YAML_MAP) {
		if ((made = hull_yaml_new(y, HULL_YAML_MAP, NULL)) == NULL)
			return -1;
		/* Each its own first, an alias being shared with another. */
		for (size_t i = 0u; i < services->count; i++)
			if (services->item[i]->kind == HULL_YAML_MAP &&
			    hull_yaml_add(y, made, services->key[i],
			                  without_extensions(y, services->item[i], "")) != 0)
				return -1;
		for (size_t i = 0u; i < made->count; i++)
			if (extend(y, made, made->item[i], made->key[i], 0u) != 0)
				return -1;
		for (size_t i = 0u; i < made->count; i++) {
			if ((made->item[i] = without_extensions(y, made->item[i], "extends")) == NULL ||
			    env_from_here(y, made->item[i]) != 0)
				return -1;
			for (size_t k = 0u; k < sizeof lists / sizeof lists[0]; k++) {
				const hull_yaml_node *files = k < 2u ? hull_yaml_find(*root, lists[k]) : NULL;

				if (short_forms(y, made->item[i], made->key[i], lists[k],
				                k < 2u && files == NULL ? &none : files) != 0)
					return -1;
			}
			for (size_t k = 0u; k < 2u; k++) {
				hull_yaml_node *line = hull_yaml_find(made->item[i], lines[k]);
				hull_yaml_node *words;

				if (line == NULL || line->kind != HULL_YAML_SCALAR)
					continue;
				if ((words = shell_words(y, line->text)) == NULL) {
					if (warnings != NULL)
						fprintf(warnings, "%s: %s: %s: a quote that is not closed\n", warned_path,
						        made->key[i], lines[k]);
					unrunnable = 1;
					words = line;
				}
				if (node_set(y, made->item[i], lines[k], words) != 0)
					return -1;
			}
			for (size_t k = 0u; k < 2u; k++) {
				hull_yaml_node *rest = hull_yaml_find(made->item[i], lists[k]);

				if (rest != NULL && rest->count == 0u &&
				    (made->item[i] = without_extensions(y, made->item[i], lists[k])) == NULL)
					return -1;
			}
		}
		for (size_t i = 0u; i < made->count; i++) {
			const hull_yaml_node *build = hull_yaml_find(made->item[i], "build");
			hull_yaml_node       *health;

			if (build != NULL && hull_yaml_find(made->item[i], "healthcheck") == NULL &&
			    (health = built_health(y, build)) != NULL &&
			    node_set(y, made->item[i], "healthcheck", health) != 0)
				return -1;
		}
		for (size_t i = 0u; i < made->count; i++)
			if (completed(y, made, made->item[i]) != 0 || healthy(y, made, made->item[i]) != 0)
				return -1;
		/* A healthcheck nobody waits for is docker's to report, and ends
		 * nothing there: no readiness, whose timeout would stop the run. */
		for (size_t i = 0u; i < made->count; i++) {
			int waited = 0;

			for (size_t k = 0u; k < made->count; k++)
				waited |= strcmp(node_text(hull_yaml_find(hull_yaml_find(made->item[k], "depends_on"),
				                                          made->key[i]), "condition", ""),
				                 "service_healthy") == 0;
			if (!waited &&
			    (made->item[i] = without_extensions(y, made->item[i], "healthcheck")) == NULL)
				return -1;
		}
		if (node_set(y, *root, "services", made) != 0)
			return -1;
	}
	return (*root = without_extensions(y, *root, "configs")) != NULL ? 0 : -1;
}

/* --- one file laid over another ------------------------------------------- */

/* The files a project's own is laid under, in order (hull_import_lay_over). */
static const char *over_path[HULL_MAX_OVER];
static unsigned    over_count;

void hull_import_lay_over(const char *const *paths, unsigned count)
{
	over_count = 0u;
	for (unsigned i = 0u; i < count && i < HULL_MAX_OVER; i++)
		over_path[over_count++] = paths[i];
}

/* A list that compose also writes as a map, as one: `A=b` and bare `A` for
 * environment:, labels: and a build's args:, names alone for depends_on:
 * and networks:. Anything else comes back as it is. */
static hull_yaml_node *as_map(hull_yaml *y, const char *key, hull_yaml_node *node)
{
	int             pairs = strcmp(key, "environment") == 0 || strcmp(key, "labels") == 0 ||
	                        strcmp(key, "args") == 0;
	int             depends = strcmp(key, "depends_on") == 0;
	hull_yaml_node *made;

	if (node->kind != HULL_YAML_LIST || (!pairs && !depends && strcmp(key, "networks") != 0))
		return node;
	if ((made = hull_yaml_new(y, HULL_YAML_MAP, NULL)) == NULL)
		return NULL;
	for (size_t i = 0u; i < node->count; i++) {
		hull_yaml_node *item = node->item[i];
		hull_yaml_node *value = hull_yaml_new(y, HULL_YAML_NULL, NULL);
		char           *name;
		char           *eq;
		int             bad;

		if (item->kind != HULL_YAML_SCALAR)
			return node;
		if ((name = strdup(item->text)) == NULL)
			return NULL;
		eq = pairs ? strchr(name, '=') : NULL;
		if (eq != NULL) {
			*eq = '\0';
			value = hull_yaml_new(y, HULL_YAML_SCALAR, eq + 1);
		} else if (depends) {
			value = hull_yaml_new(y, HULL_YAML_MAP, NULL);
			if (value != NULL && hull_yaml_add(y, value, "condition",
			                                   hull_yaml_new(y, HULL_YAML_SCALAR, "service_started")) != 0)
				value = NULL;
		}
		bad = value == NULL || node_set(y, made, name, value) != 0;
		free(name);
		if (bad)
			return NULL;
	}
	return made;
}

/* Where a volume is mounted, in either of its forms: what a second file's
 * volume replaces the first's by. */
static void volume_target(const hull_yaml_node *item, char *out, size_t cap)
{
	const char *text = item->kind == HULL_YAML_SCALAR ? item->text : node_text(item, "target", "");
	const char *colon = item->kind == HULL_YAML_SCALAR ? strchr(text, ':') : NULL;

	snprintf(out, cap, "%.*s", colon != NULL ? (int)strcspn(colon + 1, ":") : (int)strlen(text),
	         colon != NULL ? colon + 1 : text);
}

static int same_item(const char *key, const hull_yaml_node *a, const hull_yaml_node *b)
{
	char at[2][1024];

	if (strcmp(key, "volumes") == 0) {
		volume_target(a, at[0], sizeof at[0]);
		volume_target(b, at[1], sizeof at[1]);
		return strcmp(at[0], at[1]) == 0;
	}
	return a->kind == HULL_YAML_SCALAR && b->kind == HULL_YAML_SCALAR && strcmp(a->text, b->text) == 0;
}

/* `over` laid on `base`, what `key` names in both, as compose merges its
 * files: maps name by name, a list's items after the first's, a volume in
 * place of the one at its target, and a command, an entrypoint, a
 * healthcheck's test and any one value whole. NULL where memory ran out. */
static hull_yaml_node *lay_over(hull_yaml *y, const char *key, hull_yaml_node *base, hull_yaml_node *over,
                                unsigned depth)
{
	hull_yaml_node *made;

	if (over->kind == HULL_YAML_NULL)
		return base;
	if (base->kind == HULL_YAML_LIST || over->kind == HULL_YAML_LIST) {
		if ((base = as_map(y, key, base)) == NULL || (over = as_map(y, key, over)) == NULL)
			return NULL;
	}
	if (base->kind != over->kind || over->kind == HULL_YAML_SCALAR || depth > 32u ||
	    strcmp(key, "command") == 0 || strcmp(key, "entrypoint") == 0 || strcmp(key, "test") == 0)
		return over;
	if ((made = hull_yaml_new(y, base->kind, NULL)) == NULL)
		return NULL;
	for (size_t i = 0u; i < base->count; i++) {
		hull_yaml_node *item = base->item[i];
		int             replaced = 0;

		if (base->kind == HULL_YAML_MAP) {
			hull_yaml_node *other = hull_yaml_find(over, base->key[i]);

			if (other != NULL &&
			    (item = lay_over(y, base->key[i], item, other, depth + 1u)) == NULL)
				return NULL;
		} else {
			for (size_t k = 0u; k < over->count; k++)
				replaced |= same_item(key, item, over->item[k]);
		}
		if (!replaced && hull_yaml_add(y, made, base->key[i], item) != 0)
			return NULL;
	}
	for (size_t i = 0u; i < over->count; i++)
		if ((over->kind == HULL_YAML_LIST || hull_yaml_find(base, over->key[i]) == NULL) &&
		    hull_yaml_add(y, made, over->key[i], over->item[i]) != 0)
			return NULL;
	return made;
}

/* All of `file` read as YAML, or NULL, said with `path`. */
static hull_yaml *read_yaml(FILE *file, const char *path)
{
	char      *text = NULL;
	size_t     length = 0u;
	FILE      *all = open_memstream(&text, &length);
	char       chunk[4096];
	char       why[300];
	size_t     n;
	hull_yaml *yaml;

	if (all == NULL)
		return NULL;
	while ((n = fread(chunk, 1u, sizeof chunk, file)) > 0u)
		fwrite(chunk, 1u, n, all);
	fclose(all);
	yaml = hull_yaml_read(text, length, why, sizeof why);
	if (yaml == NULL)
		fprintf(stderr, "%s: %s\n", path, why);
	free(text);
	return yaml;
}

/* `file`'s YAML, whole, and what is laid over it, as a stream of one shape
 * (yaml.c) that compose_text reads a line at a time: anchors, flow maps,
 * blocks of text and the rest gone into it. NULL, said, where it is not
 * YAML hull reads. */
static FILE *one_shape(FILE *file, char **held)
{
	hull_yaml      *yaml = read_yaml(file, warned_path);
	hull_yaml      *over[HULL_MAX_OVER] = { NULL };   /* kept till it is written, its nodes in the tree */
	hull_yaml_node *root = yaml != NULL ? hull_yaml_root(yaml) : NULL;
	FILE           *in = NULL;
	size_t          written = 0u;

	read_dotenv();
	if (root != NULL && interpolate_tree(yaml, root) != 0) {
		fprintf(stderr, "%s: out of memory\n", warned_path);
		root = NULL;
	}
	for (unsigned i = 0u; i < over_count && root != NULL; i++) {
		FILE *next = fopen(over_path[i], "r");

		if (next == NULL) {
			perror(over_path[i]);
			root = NULL;
			break;
		}
		over[i] = read_yaml(next, over_path[i]);
		fclose(next);
		root = over[i] != NULL && interpolate_tree(over[i], hull_yaml_root(over[i])) == 0 ?
		       lay_over(yaml, "", root, hull_yaml_root(over[i]), 0u) : NULL;
		if (root == NULL && over[i] != NULL)
			fprintf(stderr, "%s: out of memory\n", over_path[i]);
	}
	if (root != NULL &&
	    (compose_tree(yaml, &root) != 0 || (*held = hull_yaml_write(root, &written)) == NULL))
		fprintf(stderr, "%s: out of memory, or larger than 16 MB once its aliases are "
		        "written out\n", warned_path);
	else if (root != NULL)
		in = written > 0u ? fmemopen(*held, written, "r") : tmpfile();
	for (unsigned i = 0u; i < HULL_MAX_OVER; i++)
		hull_yaml_free(over[i]);
	hull_yaml_free(yaml);
	return in;
}

/* `path`'s directory, for what the file names beside it. */
static void set_compose_dir(const char *path)
{
	const char *slash = strrchr(path, '/');

	if (slash == NULL)
		snprintf(compose_dir, sizeof compose_dir, ".");
	else
		snprintf(compose_dir, sizeof compose_dir, "%.*s", (int)(slash - path), path);
}

/* An env_file:, relative to the compose file, into the service's env. */
static void compose_env_file(svc *s, const char *path)
{
	char   full[4600];
	char  *line = NULL;
	size_t cap = 0u;
	FILE  *file;

	snprintf(full, sizeof full, "%s%s%s", path[0] == '/' ? "" : compose_dir,
	         path[0] == '/' ? "" : "/", path);
	if ((file = fopen(full, "r")) == NULL) {
		svc_note(s, "env_file not read", path);
		return;
	}
	while (getline(&line, &cap, file) >= 0) {
		char *name;
		char *value;

		if (env_line(line, &name, &value)) {
			sb_str(&s->file_env, name);
			sb_str(&s->file_env, "=");
			sb_str(&s->file_env, value);
			sb_str(&s->file_env, "\n");
		}
	}
	free(line);
	fclose(file);
}

/* mem_limit, `256m` or bytes, as a spec's size, `256M`. */
static void compose_memory(svc *s, const char *text)
{
	char         *end;
	unsigned long n = strtoul(text, &end, 10);
	char          unit;

	/* 1.5G, and the two-letter units: gb is compose's for G. */
	if (*end == '.' && isdigit((unsigned char)end[1])) {
		double part = strtod(text, &end);

		unit = (char)toupper((unsigned char)*end);
		if (unit == 'G' || unit == 'M') {
			n = (unsigned long)(part * 1024.0);
			unit = unit == 'G' ? 'M' : 'K';
		} else {
			unit = '?';
		}
	} else {
		unit = (char)toupper((unsigned char)*end);
	}
	if (end == text || (unit != '\0' && strchr("KMG", unit) == NULL && unit != 'B')) {
		svc_note(s, "mem_limit not translated", text);
		return;
	}
	if (*end == '\0' || unit == 'B')
		snprintf(s->memory, sizeof s->memory, "%luM", n / (1024u * 1024u) != 0u ?
		         n / (1024u * 1024u) : 1u);
	else
		snprintf(s->memory, sizeof s->memory, "%lu%c", n, unit);
}

/* A cpus: value, whole, which "2.0" is too, or noted. */
static void compose_cpus(svc *s, const char *text)
{
	size_t      whole = strspn(text, "0123456789");
	const char *rest  = text + whole;

	if (whole > 0u && (*rest == '\0' || (*rest == '.' && rest[1 + strspn(rest + 1, "0")] == '\0')) &&
	    strtol(text, NULL, 10) > 0)
		snprintf(s->cpus, sizeof s->cpus, "%.*s", (int)whole, text);
	else
		svc_note(s, "cpus of a fraction not translated", text);
}

/* An entry under deploy:. Its limits are the machine's; a reservation asks
 * for what hull has no way to promise, so it is said and left. */
static void compose_deploy(svc *s, char *content)
{
	char *colon = strchr(content, ':');
	char *key = content;
	char *value;

	if (colon == NULL)
		return;
	*colon = '\0';
	key = trim(key);
	value = scalar(trim(colon + 1));
	if (strcmp(key, "resources") == 0)
		return;
	if (strcmp(key, "limits") == 0) {
		s->in_reservations = 0;
	} else if (strcmp(key, "reservations") == 0) {
		s->in_reservations = 1;
	} else if (s->in_reservations) {
		svc_note(s, "deploy reservation not translated", key);
	} else if (strcmp(key, "memory") == 0) {
		compose_memory(s, value);
	} else if (strcmp(key, "cpus") == 0) {
		compose_cpus(s, value);
	} else {
		svc_note(s, "deploy key not translated", key);
	}
}

/* `/dev/x` or `/dev/x:/dev/y:rwm`: hull's node, the guest path its own. */
static void compose_device(svc *s, char *spec)
{
	char *colon = strchr(spec, ':');

	if (colon != NULL) {
		if (strncmp(colon + 1, spec, (size_t)(colon - spec)) != 0)
			svc_note(s, "device at another path not translated", spec);
		*colon = '\0';
	}
	sb_str(&s->devices, " ");
	sb_quoted(&s->devices, spec);
}

/* no-new-privileges asked for, as a machine has it unless told; the rest is
 * docker's. */
static void compose_security_opt(svc *s, const char *word)
{
	if (strcmp(word, "no-new-privileges:true") == 0 || strcmp(word, "no-new-privileges") == 0)
		s->no_new_privs = 1;
	else if (strcmp(word, "no-new-privileges:false") != 0)
		svc_note(s, "security_opt not translated", word);
}

static char *compose_text(FILE *file, const char *project)
{
	svc    s = { 0 };
	sb     out = { NULL, 0u, 0u, 0 };
	sb     top_notes = { NULL, 0u, 0u, 0 };
	char   line[LINE_CAP];
	int    in_services = 0;
	int    svc_indent = -1;
	int    field_indent = -1;
	char   field[64] = "";
	int    any = 0;
	char  *text;
	char   name[64];
	int    in_networks = 0;
	int    network_indent = -1;
	int    key_indent = -1;
	int    in_ipam = 0;
	char   network[64] = "";

	file_net_count = 0;
	declared_count = 0;
	build_count = 0u;
	as_label(name, sizeof name, project);
	snprintf(build_project, sizeof build_project, "%s", name);

	while (fgets(line, sizeof line, file) != NULL) {
		const char *c;
		int         ind;
		char       *content;
		char       *colon;
		char       *key;
		char       *value;

		line[strcspn(line, "\n")] = '\0';
		ind = indent_of(line, &c);
		if (*c == '\0' || *c == '#')
			continue;
		content = (char *)c;
		if (ind == 0) {               /* a top-level key */
			svc_flush(&s, &out);
			in_services = 0;
			in_networks = 0;
			colon = strchr(content, ':');
			if (colon != NULL && strncmp(content, "services:", 9u) == 0) {
				in_services = 1;
			} else if (colon != NULL && strncmp(content, "networks:", 9u) == 0) {
				in_networks = 1;
				network_indent = -1;
			} else if (colon != NULL && strncmp(content, "name:", 5u) == 0) {
				as_label(name, sizeof name, scalar(colon + 1));
				snprintf(build_project, sizeof build_project, "%s", name);
			} else if (colon != NULL) {
				*colon = '\0';
				/* A top-level volumes: declares the names a service's
				 * volumes then keep. */
				if (strcmp(content, "version") != 0 && strcmp(content, "volumes") != 0 &&
				    strcmp(content, "secrets") != 0) {
					sb_str(&top_notes, "\n; top-level key not translated: ");
					sb_str(&top_notes, content);
					if (warnings != NULL)
						fprintf(warnings, "%s: top-level key not translated: %s\n",
						        warned_path, content);
				}
			}
			continue;
		}
		/* A network's options are docker's to give it; a segment has
		 * none, so each is said, `external` above all, which would join a
		 * network made elsewhere. */
		if (in_networks) {
			char *item = content;
			char *value;

			if (*item == '-')
				item = trim(item + 1);
			if (*item == '\0')   /* a list's item, its names on the lines below */
				continue;
			colon = strchr(item, ':');
			if (network_indent < 0)
				network_indent = ind;
			if (colon != NULL)
				*colon = '\0';
			value = colon != NULL ? scalar(colon + 1) : (char *)"";
			if (ind == network_indent) {
				snprintf(network, sizeof network, "%s", trim(item));
				declared_of(network, 1);
				key_indent = -1;
				in_ipam = 0;
				continue;
			}
			if (key_indent < 0)
				key_indent = ind;
			if (ind == key_indent)
				in_ipam = 0;
			/* IPv6 where enable_ipv6 asks it, and the subnets an ipam
			 * config gives; the rest said, as before. */
			if (ind == key_indent && strcmp(trim(item), "enable_ipv6") == 0) {
				struct declared *d = declared_of(network, 1);

				if (d != NULL)
					d->ipv6 = strcmp(value, "true") == 0;
			} else if (ind == key_indent && strcmp(trim(item), "ipam") == 0) {
				in_ipam = 1;
			} else if (in_ipam && (strcmp(trim(item), "config") == 0)) {
				;
			} else if (in_ipam && strcmp(trim(item), "subnet") == 0) {
				struct declared *d = declared_of(network, 1);

				if (d != NULL)
					snprintf(strchr(value, ':') != NULL ? d->subnet6 : d->subnet,
					         sizeof d->subnet, "%s", value);
			} else {
				sb_str(&top_notes, "\n; network ");
				sb_str(&top_notes, network);
				sb_str(&top_notes, in_ipam ? ": ipam " : ": ");
				sb_str(&top_notes, trim(item));
				sb_str(&top_notes, " not translated");
				if (warnings != NULL)
					fprintf(warnings, "%s: network %s: %s%s not translated\n", warned_path,
					        network, in_ipam ? "ipam " : "", trim(item));
			}
			continue;
		}
		if (!in_services)
			continue;
		if (svc_indent < 0)
			svc_indent = ind;
		colon = strchr(content, ':');
		if (ind == svc_indent && *content != '-') {   /* a service name */
			svc_flush(&s, &out);
			if (colon != NULL)
				*colon = '\0';
			snprintf(s.name, sizeof s.name, "%s", trim(content));
			s.open = 1;
			s.net_indent  = -1;
			s.dep_indent  = -1;
			s.args_indent = -1;
			s.interval_ms = -1;
			s.timeout_ms  = -1;
			s.retries     = -1;
			s.start_ms    = -1;
			any = 1;
			field_indent = -1;
			field[0] = '\0';
			continue;
		}
		if (!s.open)
			continue;
		if (*content == '-') {        /* a block-list item of `field` */
			char *item = scalar(content + 1);

			if (strcmp(field, "environment") == 0)
				compose_env(&s, item, 0);
			else if (strcmp(field, "ports") == 0)
				compose_port(&s, item);
			else if (strcmp(field, "volumes") == 0)
				compose_volume(&s, item);
			else if (strcmp(field, "command") == 0 || strcmp(field, "entrypoint") == 0) {
				sb *words = field[0] == 'c' ? &s.command : &s.entry;

				sb_str(words, " ");
				sb_quoted(words, item);
			} else if (strcmp(field, "networks") == 0 && s.net_indent < 0)
				svc_join(&s, item);
			else if (strcmp(field, "depends_on") == 0 && s.dep_indent < 0)
				svc_after(&s, item);
			else if (strcmp(field, "healthcheck") == 0 && s.in_test)
				svc_test_word(&s, item);
			else if (strcmp(field, "build") == 0 && s.args_indent >= 0)
				svc_build_arg(&s, item, '=');
			else if (strcmp(field, "env_file") == 0)
				compose_env_file(&s, item);
			else if (strcmp(field, "tmpfs") == 0)
				compose_tmpfs(&s, item);
			else if (strcmp(field, "devices") == 0)
				compose_device(&s, item);
			else if (strcmp(field, "secrets") == 0)
				svc_note(&s, "secret with no file: not translated", item);
			else if (strcmp(field, "configs") == 0)
				svc_note(&s, "config with no file: not translated", item);
			else if (strcmp(field, "security_opt") == 0)
				compose_security_opt(&s, item);
			else if (strcmp(field, "extra_hosts") == 0)
				compose_host(&s, item);
			else if (strcmp(field, "dns") == 0)
				compose_word(&s.dns, item);
			else if (strcmp(field, "sysctls") == 0)
				compose_word(&s.sysctls, item);
			else if (strcmp(field, "profiles") == 0 && s.profile_count < 8)
				snprintf(s.profile[s.profile_count++], sizeof s.profile[0], "%s", item);
			continue;
		}
		if (field_indent < 0)
			field_indent = ind;
		if (ind > field_indent && field[0] != '\0') {   /* a map entry of `field` */
			if (strcmp(field, "environment") == 0)
				compose_env(&s, content, 1);
			else if (strcmp(field, "extra_hosts") == 0 || strcmp(field, "sysctls") == 0 ||
			         strcmp(field, "ulimits") == 0) {
				compose_pair(&s, field, content);
			} else if (strcmp(field, "deploy") == 0) {
				compose_deploy(&s, content);
			} else if (strcmp(field, "networks") == 0) {
				/* A networks map: each name, its options under it, an
				 * alias or an address, which a segment does not take. */
				char *at = strchr(content, ':');

				if (at != NULL)
					*at = '\0';
				if (s.net_indent < 0)
					s.net_indent = ind;
				if (ind == s.net_indent) {
					svc_join(&s, trim(content));
					snprintf(s.net_current, sizeof s.net_current, "%s", trim(content));
				} else {
					char why[200];

					snprintf(why, sizeof why, "network %s: %s not translated", s.net_current,
					         trim(content));
					svc_note(&s, why, NULL);
				}
			} else if (strcmp(field, "depends_on") == 0) {
				/* A depends_on map: each name, and under it its
				 * condition, which (after ...) is but for one. */
				char *at = strchr(content, ':');
				char *option = at != NULL ? scalar(at + 1) : "";

				if (at != NULL)
					*at = '\0';
				if (s.dep_indent < 0)
					s.dep_indent = ind;
				if (ind == s.dep_indent) {
					svc_after(&s, trim(content));
					snprintf(s.dep_current, sizeof s.dep_current, "%s", trim(content));
				} else if (strcmp(trim(content), "condition") != 0 &&
				           !(strcmp(trim(content), "required") == 0 &&
				             strcmp(option, "true") == 0)) {
					char why[200];

					snprintf(why, sizeof why, "depends_on %s: %s not translated", s.dep_current,
					         trim(content));
					svc_note(&s, why, NULL);
				}
			} else if (strcmp(field, "build") == 0) {
				/* build: as a block: its context, its Dockerfile, and
				 * the rest said; args and target change what is built. */
				char *at = strchr(content, ':');

				if (s.args_indent >= 0 && ind > s.args_indent) {
					svc_build_arg(&s, content, ':');
					continue;
				}
				s.args_indent = -1;
				if (at != NULL)
					*at = '\0';
				if (at != NULL && strcmp(trim(content), "args") == 0 && *trim(at + 1) == '\0')
					s.args_indent = ind;
				else if (at != NULL && strcmp(trim(content), "target") == 0)
					snprintf(s.build_target, sizeof s.build_target, "%s", scalar(at + 1));
				else if (at != NULL && strcmp(trim(content), "context") == 0)
					snprintf(s.build_context, sizeof s.build_context, "%s", scalar(at + 1));
				else if (at != NULL && strcmp(trim(content), "dockerfile") == 0)
					snprintf(s.build_dockerfile, sizeof s.build_dockerfile, "%s", scalar(at + 1));
				else
					svc_note(&s, "build key not translated", trim(content));
			} else if (strcmp(field, "healthcheck") == 0) {
				char *at = strchr(content, ':');
				char *value_text;
				char *words[16];
				int   n;

				if (at == NULL)
					continue;
				*at = '\0';
				value_text = trim(at + 1);
				s.in_test = 0;
				if (strcmp(trim(content), "test") == 0) {
					if (*value_text == '\0') {
						s.in_test = 1;
					} else if ((n = flow_list(value_text, words, 16)) >= 0) {
						s.in_test = 1;
						for (int i = 0; i < n; i++)
							svc_test_word(&s, words[i]);
						s.in_test = 0;
					} else {
						s.health_given = 1;
						s.health_shell = 1;
						s.test_count   = 1;
						s.test.len     = 0u;
						sb_str(&s.test, " ");
						sb_quoted(&s.test, scalar(value_text));
					}
				} else if (strcmp(trim(content), "disable") == 0) {
					s.health_off = strcmp(scalar(value_text), "true") == 0;
				} else if (strcmp(trim(content), "interval") == 0) {
					s.interval_ms = compose_ms(scalar(value_text));
				} else if (strcmp(trim(content), "timeout") == 0) {
					s.timeout_ms = compose_ms(scalar(value_text));
				} else if (strcmp(trim(content), "start_period") == 0) {
					s.start_ms = compose_ms(scalar(value_text));
				} else if (strcmp(trim(content), "retries") == 0) {
					s.retries = strtol(scalar(value_text), NULL, 10);
				} else {
					char why[200];

					snprintf(why, sizeof why, "healthcheck %s not translated", trim(content));
					svc_note(&s, why, NULL);
				}
			}
			continue;
		}
		/* a field: key and its value, which may be empty (a block follows). */
		if (colon == NULL)
			continue;
		*colon = '\0';
		key = trim(content);
		value = trim(colon + 1);
		snprintf(field, sizeof field, "%s", key);
		if (value[0] == '\0') {
			/* A block list or map follows, which only these are read
			 * under: another goes unread, and is said. */
			static const char *const blocks[] = {
				"environment", "ports", "volumes", "command", "entrypoint", "networks",
				"depends_on", "healthcheck", "build", "profiles", "env_file", "tmpfs",
				"extra_hosts", "dns", "sysctls", "ulimits", "deploy", "devices", "secrets",
				"security_opt", "expose", "configs", NULL
			};
			int known = 0;

			for (const char *const *b = blocks; *b != NULL; b++)
				known |= strcmp(*b, key) == 0;
			if (!known)
				svc_note(&s, "key not translated", key);
			continue;
		}
		field[0] = '\0';          /* a scalar or flow value, handled now */
		if (strcmp(key, COMPLETES) == 0)
			s.completes = 1;
		else if (strcmp(key, NOTED) == 0)
			svc_note(&s, scalar(value), NULL);
		else if (strcmp(key, "image") == 0)
			snprintf(s.source, sizeof s.source, "%s", scalar(value));
		else if (strcmp(key, "working_dir") == 0)
			snprintf(s.workdir, sizeof s.workdir, "%s", scalar(value));
		else if (strcmp(key, "hostname") == 0 || strcmp(key, "container_name") == 0)
			snprintf(s.hostname, sizeof s.hostname, "%s", scalar(value));
		else if (strcmp(value, "\"\"") == 0 &&
		         (strcmp(key, "restart") == 0 || strcmp(key, "network_mode") == 0)) {
			/* `${MODE}` of nothing: as if it were not said. */
		} else if (strcmp(key, "restart") == 0) {
			char *r = scalar(value);

			if (strcmp(r, "unless-stopped") == 0) {
				snprintf(s.restart, sizeof s.restart, "always");
				svc_note(&s, "restart unless-stopped mapped to always", NULL);
			} else if (strcmp(r, "no") == 0 || strcmp(r, "always") == 0 ||
			           strcmp(r, "on-failure") == 0)
				snprintf(s.restart, sizeof s.restart, "%s", r);
			else
				svc_note(&s, "restart value not translated", r);
		} else if (strcmp(key, "command") == 0 || strcmp(key, "entrypoint") == 0) {
			/* A list has come by here as a block's items, and a line as
			 * the words a shell makes of it (compose_tree): `[]` takes
			 * the image's own away. */
			if (key[0] == 'e')
				s.entry_given = 1;
		} else if (strcmp(key, "ports") == 0 || strcmp(key, "environment") == 0 ||
		           strcmp(key, "volumes") == 0) {
			char *items[64];
			int   n = flow_list(value, items, 64);

			for (int i = 0; i < n; i++) {
				if (strcmp(key, "ports") == 0)
					compose_port(&s, items[i]);
				else if (strcmp(key, "volumes") == 0)
					compose_volume(&s, items[i]);
				else
					compose_env(&s, items[i], 0);
			}
			if (n < 0)
				svc_note(&s, key, "value not translated");
		} else if (strcmp(key, "profiles") == 0) {
			char *items[8];
			int   n = flow_list(value, items, 8);

			/* Held to the list's room as the block form is: a service
			 * may name profiles: more than once. */
			for (int i = 0; i < n && s.profile_count < 8; i++)
				snprintf(s.profile[s.profile_count++], sizeof s.profile[0], "%s", items[i]);
		} else if (strcmp(key, "build") == 0)
			snprintf(s.build_context, sizeof s.build_context, "%s", scalar(value));
		else if (strcmp(key, "networks") == 0) {
			char *items[MAX_NETS];
			int   n = flow_list(value, items, MAX_NETS);

			for (int i = 0; i < n; i++)
				svc_join(&s, items[i]);
			if (n < 0)
				svc_note(&s, "networks not translated", scalar(value));
		} else if (strcmp(key, "depends_on") == 0) {
			char *items[64];
			int   n = flow_list(value, items, 64);

			for (int i = 0; i < n; i++)
				svc_after(&s, items[i]);
			if (n < 0)
				svc_note(&s, "depends_on not translated", scalar(value));
		} else if (strcmp(key, "healthcheck") == 0)
			svc_note(&s, "healthcheck not translated", "a flow map; write it as a block");
		else if (strcmp(key, "env_file") == 0) {
			char *items[16];
			int   n = flow_list(value, items, 16);

			if (n < 0)
				compose_env_file(&s, scalar(value));
			for (int i = 0; i < n; i++)
				compose_env_file(&s, items[i]);
		} else if (strcmp(key, "mem_limit") == 0) {
			compose_memory(&s, scalar(value));
		} else if (strcmp(key, "cpus") == 0) {
			compose_cpus(&s, scalar(value));
		} else if (strcmp(key, "user") == 0) {
			snprintf(s.user, sizeof s.user, "%s", scalar(value));
		} else if (strcmp(key, "shm_size") == 0) {
			char saved[sizeof s.memory];

			/* memory's own reading of a size, kept apart from it. */
			snprintf(saved, sizeof saved, "%s", s.memory);
			compose_memory(&s, scalar(value));
			snprintf(s.shm_size, sizeof s.shm_size, "%s", s.memory);
			snprintf(s.memory, sizeof s.memory, "%s", saved);
		} else if (strcmp(key, "stop_signal") == 0) {
			snprintf(s.stop_signal, sizeof s.stop_signal, "%s", scalar(value));
		} else if (strcmp(key, "stop_grace_period") == 0) {
			long ms = compose_ms(scalar(value));

			if (ms >= 1000)
				s.stop_ms = ms;
			else
				svc_note(&s, "stop_grace_period not translated", scalar(value));
		} else if (strcmp(key, "tmpfs") == 0 || strcmp(key, "dns") == 0 ||
		           strcmp(key, "devices") == 0 ||
		           strcmp(key, "security_opt") == 0) {
			/* One value, or a flow list of them: `dns: [1.1.1.1, 8.8.8.8]`. */
			char *rest = value[0] == '[' ? value + 1 : value;
			char *stop = value[0] == '[' ? strrchr(value, ']') : NULL;

			if (stop != NULL)
				*stop = '\0';
			for (char *item = strtok(rest, ","); item != NULL; item = strtok(NULL, ",")) {
				char *word = scalar(trim(item));

				if (key[0] == 't')
					compose_tmpfs(&s, word);
				else if (strcmp(key, "dns") == 0)
					compose_word(&s.dns, word);
				else if (key[0] == 'd')
					compose_device(&s, word);
				else
					compose_security_opt(&s, word);
			}
		} else if (strcmp(key, "platform") == 0) {
			char *slash = strchr(scalar(value), '/');

			if (slash != NULL && strchr(slash + 1, '/') == NULL)
				snprintf(s.arch, sizeof s.arch, "%s", slash + 1);
			else
				svc_note(&s, "platform not translated", scalar(value));
		} else if (strcmp(key, "read_only") == 0) {
			s.read_only = strcmp(scalar(value), "true") == 0;
		} else if (strcmp(key, "init") == 0 || strcmp(key, "expose") == 0) {
			/* Said by every machine already: a PID 1 that reaps, on every
			 * engine, and an EXPOSE that publishes nothing. */
		} else if (strcmp(key, "privileged") == 0) {
			if (strcmp(scalar(value), "false") != 0)
				svc_note(&s, "privileged not translated", scalar(value));
		} else if (strcmp(key, "network_mode") == 0) {
			/* bridge is docker's own network, which hull's nat names on
			 * every engine; host and none are hull's as they are. Another
			 * container's network, service: or container:, hull has no
			 * way to share. */
			char *mode = scalar(value);

			s.mode_given = 1;
			if (strcmp(mode, "bridge") == 0) {
				snprintf(s.network, sizeof s.network, "nat");
				svc_note(&s, "network_mode bridge mapped to nat",
				         "(network bridge) is hull's own bridge, its core run as root");
			}
			else if (strcmp(mode, "host") == 0 || strcmp(mode, "none") == 0)
				snprintf(s.network, sizeof s.network, "%s", mode);
			else
				svc_note(&s, "network_mode not translated", mode);
		}
		else
			svc_note(&s, "key not translated", key);
	}
	svc_flush(&s, &out);
	if (!any) {
		fprintf(stderr, "hull: import: no services: found; is this a compose file?\n");
		free(out.data);
		free(top_notes.data);
		return NULL;
	}
	if (out.bad || top_notes.bad ||
	    asprintf(&text, "(machines%s%s\n)\n", top_notes.data ? top_notes.data : "",
	             out.data) < 0) {
		fprintf(stderr, "hull: import: out of memory\n");
		text = NULL;
	}
	free(out.data);
	free(top_notes.data);
	return text != NULL ? segments(text, name) : NULL;
}

static int import_compose(FILE *file, const char *project)
{
	char *text = compose_text(file, project);

	if (text == NULL)
		return 2;
	fputs(text, stdout);
	free(text);
	return 0;
}

int hull_import_is_compose(const char *path)
{
	const char *base = strrchr(path, '/');
	const char *dot;

	base = base != NULL ? base + 1 : path;
	dot = strrchr(base, '.');
	return dot != NULL && (strcmp(dot, ".yml") == 0 || strcmp(dot, ".yaml") == 0);
}

char *hull_import_compose(const char *path, FILE *notes)
{
	FILE *file = fopen(path, "r");
	char *text;
	char *shaped = NULL;
	char  project[256];

	if (file == NULL) {
		perror(path);
		return NULL;
	}
	project_of(path, project, sizeof project);
	warnings = notes;
	warned_path = path;
	unrunnable = 0;
	set_compose_dir(path);
	{
		FILE *read = file;

		file = one_shape(read, &shaped);
		fclose(read);
	}
	text = file != NULL ? compose_text(file, project) : NULL;
	if (file != NULL)
		fclose(file);
	free(shaped);
	warnings = NULL;
	if (text != NULL && unrunnable) {
		fprintf(notes != NULL ? notes : stderr,
		        "%s: a service with no image does not run: hull runs one from an image "
		        "or a directory\n", path);
		free(text);
		text = NULL;
	}
	return text;
}

/* Dockerfile or compose, told apart by the file's name: a compose file ends
 * .yml or .yaml or is named for compose, anything else is a Dockerfile. */
int hull_import_build(const char *path, const hull_build_arg *args, unsigned count,
                      const char *target)
{
	int status;

	given_args   = args;
	given_count  = count;
	given_target = target;
	status       = hull_import(path);
	given_args   = NULL;
	given_count  = 0u;
	given_target = NULL;
	return status;
}

int hull_import(const char *path)
{
	const char *base = strrchr(path, '/');
	FILE       *file;
	char       *shaped = NULL;
	int         compose;
	int         status;

	/* `hull import` also takes a compose file by a name with compose in
	 * it, which a spec reader does not, a spec's own name being free. */
	base = base != NULL ? base + 1 : path;
	compose = hull_import_is_compose(path) || strstr(base, "compose") != NULL;

	if ((file = fopen(path, "r")) == NULL) {
		fprintf(stderr, "hull: import: %s: cannot open\n", path);
		return 2;
	}
	if (compose) {
		char project[256];

		FILE *read = file;

		project_of(path, project, sizeof project);
		set_compose_dir(path);
		warned_path = path;
		if ((file = one_shape(read, &shaped)) == NULL) {
			fclose(read);
			return 2;
		}
		fclose(read);
		status = import_compose(file, project);
	} else {
		read_dockerignore(path);
		status = import_dockerfile(file);
	}
	fclose(file);
	free(shaped);
	return status;
}
