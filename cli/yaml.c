/*
 * yaml.c -- the YAML compose files are written in (project.md section 9).
 *
 * A reader of what people write, not of all of YAML: block maps and lists,
 * flow ones over as many lines as they take, scalars plain, quoted and in a
 * block, comments, anchors, aliases and merge keys. No tags acted on, no
 * complex keys, one document. What it does not read it refuses by its line
 * rather than guess, since a service half read runs, and wrongly.
 *
 * The tree is written again as block YAML of one shape, which the compose
 * reader, a line at a time (import.c), takes whole. An alias is its
 * anchor's node, shared, so reading costs no more than the file; writing
 * bounds what aliases of aliases could make of it.
 */

#include "yaml.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_DEPTH   64u
#define MAX_WRITTEN ((size_t)16u << 20)

typedef struct anchor {
	char           *name;
	hull_yaml_node *node;
} anchor;

struct hull_yaml {
	void          **held;        /* every allocation, freed together */
	size_t          held_count;
	size_t          held_cap;
	char           *text;        /* the file, each line ended by a NUL */
	char          **line;
	size_t          lines;
	anchor         *anchors;
	size_t          anchor_count;
	size_t          at;          /* the line being read */
	unsigned        depth;
	hull_yaml_node *root;
	char           *why;
	size_t          why_cap;
	int             failed;
};

static void *fail_at(hull_yaml *y, size_t line, const char *reason)
{
	if (!y->failed && y->why_cap > 0u)
		snprintf(y->why, y->why_cap, "line %zu: %s", line + 1u, reason);
	y->failed = 1;
	return NULL;
}

static void *hold(hull_yaml *y, void *made)
{
	if (made == NULL)
		return fail_at(y, y->at, "out of memory");
	if (y->held_count == y->held_cap) {
		size_t cap = y->held_cap * 2u + 64u;
		void **grown = realloc(y->held, cap * sizeof *grown);

		if (grown == NULL) {
			free(made);
			return fail_at(y, y->at, "out of memory");
		}
		y->held = grown;
		y->held_cap = cap;
	}
	y->held[y->held_count++] = made;
	return made;
}

static char *keep_text(hull_yaml *y, const char *text, size_t length)
{
	char *copy = hold(y, malloc(length + 1u));

	if (copy != NULL) {
		memcpy(copy, text, length);
		copy[length] = '\0';
	}
	return copy;
}

hull_yaml_node *hull_yaml_new(hull_yaml *y, hull_yaml_kind kind, const char *text)
{
	hull_yaml_node *node = hold(y, calloc(1u, sizeof *node));

	if (node != NULL) {
		node->kind = kind;
		if (text != NULL && (node->text = keep_text(y, text, strlen(text))) == NULL)
			return NULL;
	}
	return node;
}

/* Its arrays double by being made anew, the old ones held till the end. */
int hull_yaml_add(hull_yaml *y, hull_yaml_node *to, const char *key, hull_yaml_node *item)
{
	if (item == NULL)
		return -1;
	if ((to->count & (to->count - 1u)) == 0u) {
		size_t           cap = to->count == 0u ? 1u : to->count * 2u;
		hull_yaml_node **items = hold(y, calloc(cap, sizeof *items));
		char           **keys = hold(y, calloc(cap, sizeof *keys));

		if (items == NULL || keys == NULL)
			return -1;
		if (to->count > 0u) {
			memcpy(items, to->item, to->count * sizeof *items);
			memcpy(keys, to->key, to->count * sizeof *keys);
		}
		to->item = items;
		to->key = keys;
	}
	if (key != NULL && (to->key[to->count] = keep_text(y, key, strlen(key))) == NULL)
		return -1;
	to->item[to->count++] = item;
	return 0;
}

hull_yaml_node *hull_yaml_find(const hull_yaml_node *map, const char *key)
{
	if (map == NULL || map->kind != HULL_YAML_MAP)
		return NULL;
	for (size_t i = 0u; i < map->count; i++)
		if (strcmp(map->key[i], key) == 0)
			return map->item[i];
	return NULL;
}

hull_yaml_node *hull_yaml_root(hull_yaml *y)
{
	return y->root;
}

void hull_yaml_free(hull_yaml *y)
{
	if (y == NULL)
		return;
	for (size_t i = 0u; i < y->held_count; i++)
		free(y->held[i]);
	free(y->held);
	free(y->line);
	free(y->text);
	free(y->anchors);
	free(y);
}

/* --- lines ---------------------------------------------------------------- */

static size_t spaces(const char *s)
{
	return strspn(s, " ");
}

/* Nothing on it but a comment, or nothing. */
static int blank(const char *s)
{
	s += strspn(s, " \t");
	return *s == '\0' || *s == '#';
}

/* The next line that says something, from `y->at`: 0 where there is none. */
static int next_line(hull_yaml *y)
{
	while (y->at < y->lines && blank(y->line[y->at]))
		y->at++;
	return y->at < y->lines;
}

static int is_item(const char *s)
{
	return *s == '-' && (s[1] == ' ' || s[1] == '\t' || s[1] == '\0');
}

/* Past a quoted scalar that opens at `s`, to just after its close; NULL
 * where it does not close on this line. */
static const char *past_quoted(const char *s)
{
	char q = *s++;

	while (*s != '\0') {
		if (q == '"' && *s == '\\' && s[1] != '\0')
			s += 2;
		else if (*s == q && q == '\'' && s[1] == '\'')
			s += 2;
		else if (*s == q)
			return s + 1;
		else
			s++;
	}
	return NULL;
}

/* Where the `:` of a `key:` at `s` is, or NULL: one followed by a space or
 * the line's end, before any comment. */
static const char *key_colon(const char *s)
{
	if (*s == '"' || *s == '\'') {
		s = past_quoted(s);
		if (s == NULL)
			return NULL;
		s += strspn(s, " ");
		return *s == ':' && (s[1] == ' ' || s[1] == '\0') ? s : NULL;
	}
	if (*s == '[' || *s == '{' || *s == '|' || *s == '>')
		return NULL;
	for (const char *c = s; *c != '\0'; c++) {
		if (*c == ':' && (c[1] == ' ' || c[1] == '\t' || c[1] == '\0'))
			return c;
		if (*c == '#' && c > s && c[-1] == ' ')
			return NULL;
	}
	return NULL;
}

/* --- scalars -------------------------------------------------------------- */

typedef struct grown {
	char  *data;
	size_t length;
	size_t cap;
	int    failed;
} grown;

static void put(grown *g, char c)
{
	if (g->failed)
		return;
	if (g->length + 1u >= g->cap) {
		size_t cap = g->cap * 2u + 64u;
		char  *more = realloc(g->data, cap);

		if (more == NULL) {
			g->failed = 1;
			return;
		}
		g->data = more;
		g->cap = cap;
	}
	g->data[g->length++] = c;
	g->data[g->length] = '\0';
}

static void put_text(grown *g, const char *text, size_t length)
{
	for (size_t i = 0u; i < length; i++)
		put(g, text[i]);
}

static hull_yaml_node *scalar_of(hull_yaml *y, grown *g)
{
	hull_yaml_node *node;

	if (g->failed) {
		free(g->data);
		return fail_at(y, y->at, "out of memory");
	}
	node = hull_yaml_new(y, HULL_YAML_SCALAR, g->data != NULL ? g->data : "");
	free(g->data);
	return node;
}

/* A code point as UTF-8. */
static void put_point(grown *g, unsigned long point)
{
	if (point < 0x80u) {
		put(g, (char)point);
	} else if (point < 0x800u) {
		put(g, (char)(0xc0u | (point >> 6)));
		put(g, (char)(0x80u | (point & 0x3fu)));
	} else if (point < 0x10000u) {
		put(g, (char)(0xe0u | (point >> 12)));
		put(g, (char)(0x80u | ((point >> 6) & 0x3fu)));
		put(g, (char)(0x80u | (point & 0x3fu)));
	} else {
		put(g, (char)(0xf0u | (point >> 18)));
		put(g, (char)(0x80u | ((point >> 12) & 0x3fu)));
		put(g, (char)(0x80u | ((point >> 6) & 0x3fu)));
		put(g, (char)(0x80u | (point & 0x3fu)));
	}
}

/* A quoted scalar at `*s` on line y->at, over as many lines as it takes,
 * a line's end folded to a space and an empty line to a newline. `*s` is
 * left after its close. */
static hull_yaml_node *quoted(hull_yaml *y, const char **s)
{
	const char *c = *s;
	char        q = *c++;
	size_t      from = y->at;
	grown       g = { 0 };

	for (;;) {
		if (*c == '\0') {
			size_t empty = 0u;

			while (g.length > 0u && (g.data[g.length - 1u] == ' ' || g.data[g.length - 1u] == '\t'))
				g.data[--g.length] = '\0';
			do {
				if (++y->at >= y->lines) {
					free(g.data);
					return fail_at(y, from, "a quote that is not closed");
				}
				c = y->line[y->at] + strspn(y->line[y->at], " \t");
				empty += *c == '\0' ? 1u : 0u;
			} while (*c == '\0');
			if (empty == 0u)
				put(&g, ' ');
			while (empty-- > 0u)
				put(&g, '\n');
			continue;
		}
		if (*c == q && q == '\'' && c[1] == '\'') {
			put(&g, '\'');
			c += 2;
		} else if (*c == q) {
			break;
		} else if (q == '"' && *c == '\\') {
			static const char names[] = "0abtnvfre \"/\\";
			static const char means[] = "\0\a\b\t\n\v\f\r\033 \"/\\";
			const char       *named;

			c++;
			if (*c == '\0') {   /* the line joined to the next, no space */
				if (++y->at >= y->lines) {
					free(g.data);
					return fail_at(y, from, "a quote that is not closed");
				}
				c = y->line[y->at] + strspn(y->line[y->at], " \t");
				continue;
			}
			if (*c == 'x' || *c == 'u' || *c == 'U') {
				int           digits = *c == 'x' ? 2 : *c == 'u' ? 4 : 8;
				unsigned long point = 0u;

				c++;
				for (int i = 0; i < digits; i++, c++) {
					if (!isxdigit((unsigned char)*c)) {
						free(g.data);
						return fail_at(y, y->at, "an escape of hex digits that are not");
					}
					point = point * 16u + (unsigned long)(isdigit((unsigned char)*c) ? *c - '0' :
					                                      tolower((unsigned char)*c) - 'a' + 10);
				}
				put_point(&g, point);
				continue;
			}
			if ((named = strchr(names, *c)) == NULL) {
				free(g.data);
				return fail_at(y, y->at, "an escape YAML does not have");
			}
			if (*named == '0') {
				free(g.data);
				return fail_at(y, y->at, "a NUL, which no text of a machine's holds");
			}
			put(&g, means[named - names]);
			c++;
		} else {
			put(&g, *c++);
		}
	}
	*s = c + 1;
	return scalar_of(y, &g);
}

/* A `|` or `>` at `s`, its lines those after y->at indented past `parent`. */
static hull_yaml_node *block_scalar(hull_yaml *y, const char *s, long parent)
{
	int    folded = *s++ == '>';
	char   chomp = 0;
	long   indent = -1;
	size_t ends = 0u;          /* newlines owed, kept where more text follows */
	int    was_more = 0;       /* the last line was indented further: not folded */
	int    any = 0;
	grown  g = { 0 };

	for (; *s == '-' || *s == '+' || isdigit((unsigned char)*s); s++) {
		if (isdigit((unsigned char)*s))
			indent = (parent < 0 ? 0 : parent) + (*s - '0');
		else
			chomp = *s;
	}
	if (!blank(s))
		return fail_at(y, y->at, "text after a block's | or >, which starts on the next line");
	for (y->at++; y->at < y->lines; y->at++) {
		const char *line = y->line[y->at];
		long        in = (long)spaces(line);
		int         more;

		if (line[in] == '\0') {        /* empty, or spaces short of the block */
			ends++;
			continue;
		}
		if (indent < 0) {
			if (in <= parent)
				break;
			indent = in;
		}
		if (in < indent)
			break;
		more = line[indent] == ' ' || line[indent] == '\t';
		if (any && folded && !more && !was_more) {
			if (ends == 1u)
				put(&g, ' ');
			for (size_t i = 1u; i < ends; i++)
				put(&g, '\n');
		} else {
			for (size_t i = 0u; i < ends; i++)
				put(&g, '\n');
		}
		put_text(&g, line + indent, strlen(line + indent));
		ends = 1u;
		any = 1;
		was_more = more;
	}
	if (chomp == '+')
		for (size_t i = 0u; i < ends; i++)
			put(&g, '\n');
	else if (chomp == 0 && any)
		put(&g, '\n');
	return scalar_of(y, &g);
}

/* A plain scalar at `s`, its end the line's or a comment's, with the lines
 * after it that are indented past `parent` folded on. */
static hull_yaml_node *plain(hull_yaml *y, const char *s, long parent)
{
	grown g = { 0 };

	for (;;) {
		size_t n = 0u;
		size_t empty = 0u;
		size_t ahead;

		while (s[n] != '\0' && !(s[n] == '#' && (n == 0u || s[n - 1u] == ' ' || s[n - 1u] == '\t')))
			n++;
		int commented = s[n] == '#';

		while (n > 0u && (s[n - 1u] == ' ' || s[n - 1u] == '\t'))
			n--;
		put_text(&g, s, n);
		y->at++;
		if (commented)
			break;
		for (ahead = y->at; ahead < y->lines && y->line[ahead][strspn(y->line[ahead], " \t")] == '\0';
		     ahead++)
			empty++;
		if (ahead >= y->lines || (long)spaces(y->line[ahead]) <= parent || blank(y->line[ahead]))
			break;
		s = y->line[ahead] + spaces(y->line[ahead]);
		if (key_colon(s) != NULL) {
			free(g.data);
			return fail_at(y, ahead, "a name under a value: a value is on its name's line, or all of "
			               "it below");
		}
		y->at = ahead;
		if (empty == 0u)
			put(&g, ' ');
		while (empty-- > 0u)
			put(&g, '\n');
	}
	if (g.length == 0u || strcmp(g.data, "~") == 0 || strcmp(g.data, "null") == 0) {
		free(g.data);
		return hull_yaml_new(y, HULL_YAML_NULL, NULL);
	}
	return scalar_of(y, &g);
}

/* --- maps and lists ------------------------------------------------------- */

static hull_yaml_node *value_at(hull_yaml *y, const char *s, long parent, int in_flow, const char **after);
static hull_yaml_node *block(hull_yaml *y, long parent);

/* Space, comments and line ends in a flow collection passed over. */
static const char *flow_space(hull_yaml *y, const char *s)
{
	for (;;) {
		s += strspn(s, " \t");
		if (*s != '\0' && *s != '#')
			return s;
		if (++y->at >= y->lines)
			return NULL;
		s = y->line[y->at];
	}
}

/* `<<`'s maps laid under a map's own names. */
static int merge(hull_yaml *y, hull_yaml_node *map, const hull_yaml_node *from, size_t line)
{
	if (from->kind == HULL_YAML_LIST) {
		for (size_t i = 0u; i < from->count; i++)
			if (merge(y, map, from->item[i], line) != 0)
				return -1;
		return 0;
	}
	if (from->kind != HULL_YAML_MAP) {
		fail_at(y, line, "<< takes a map, or a list of them");
		return -1;
	}
	for (size_t i = 0u; i < from->count; i++)
		if (hull_yaml_find(map, from->key[i]) == NULL &&
		    hull_yaml_add(y, map, from->key[i], from->item[i]) != 0)
			return -1;
	return 0;
}

/* `{ ... }` or `[ ... ]` at `s`; `*after` left past its close. */
static hull_yaml_node *flow(hull_yaml *y, const char *s, const char **after)
{
	int             map = *s == '{';
	char            close = map ? '}' : ']';
	size_t          from = y->at;
	hull_yaml_node *node = hull_yaml_new(y, map ? HULL_YAML_MAP : HULL_YAML_LIST, NULL);
	hull_yaml_node *merged[16];
	unsigned        merges = 0u;

	if (node == NULL)
		return NULL;
	if (++y->depth > MAX_DEPTH)
		return fail_at(y, y->at, "nested too deeply");
	s++;
	for (;;) {
		hull_yaml_node *item;
		hull_yaml_node *value = NULL;

		if ((s = flow_space(y, s)) == NULL)
			return fail_at(y, from, map ? "a { that is not closed" : "a [ that is not closed");
		if (*s == ',') {
			s++;
			continue;
		}
		if (*s == close)
			break;
		if ((item = value_at(y, s, -1, 1, &s)) == NULL)
			return NULL;
		if ((s = flow_space(y, s)) == NULL)
			return fail_at(y, from, map ? "a { that is not closed" : "a [ that is not closed");
		if (*s == ':') {
			if ((s = flow_space(y, s + 1)) == NULL)
				return fail_at(y, from, "a { that is not closed");
			value = *s == ',' || *s == close ? hull_yaml_new(y, HULL_YAML_NULL, NULL) :
			                                   value_at(y, s, -1, 1, &s);
			if (value == NULL)
				return NULL;
			if (item->kind != HULL_YAML_SCALAR)
				return fail_at(y, y->at, "a name that is not text");
			if (!map) {          /* [a: b] is a list of one map */
				hull_yaml_node *one = hull_yaml_new(y, HULL_YAML_MAP, NULL);

				if (one == NULL || hull_yaml_add(y, one, item->text, value) != 0)
					return NULL;
				item = one;
			}
		} else if (map) {
			if (item->kind != HULL_YAML_SCALAR)
				return fail_at(y, y->at, "a name that is not text");
			value = hull_yaml_new(y, HULL_YAML_NULL, NULL);
		}
		if (map && strcmp(item->text, "<<") == 0) {
			if (merges == sizeof merged / sizeof merged[0])
				return fail_at(y, y->at, "too many <<");
			merged[merges++] = value;
		} else if (hull_yaml_add(y, node, map ? item->text : NULL, map ? value : item) != 0) {
			return NULL;
		}
		if ((s = flow_space(y, s)) == NULL)
			return fail_at(y, from, map ? "a { that is not closed" : "a [ that is not closed");
		if (*s != ',' && *s != close)
			return fail_at(y, y->at, "a , or the close is wanted here");
	}
	for (unsigned i = 0u; i < merges; i++)
		if (merge(y, node, merged[i], y->at) != 0)
			return NULL;
	y->depth--;
	*after = s + 1;
	return node;
}

/* A value at `s`, after its name's `:`, its list's `-`, or in a flow
 * collection: its anchor and tag, then what it is. `parent` is the indent
 * it must be past on the lines below. In a block, y->at is left on the line
 * after it; in a flow one, `*after` just past it. */
static hull_yaml_node *value_at(hull_yaml *y, const char *s, long parent, int in_flow, const char **after)
{
	hull_yaml_node *node;
	char           *named = NULL;
	size_t          line = y->at;

	s += strspn(s, " \t");
	while (*s == '&' || *s == '!') {
		size_t n = strcspn(s, in_flow ? " \t,]}" : " \t");

		if (*s == '&' && (named = keep_text(y, s + 1, n - 1u)) == NULL)
			return NULL;
		s += n;
		s += strspn(s, " \t");
	}
	if (!in_flow && *s != '"' && *s != '\'' && !blank(s) && key_colon(s) != NULL)
		return fail_at(y, y->at, named != NULL ? "an anchor before a name is the name's alone: put it "
		               "on the line above" : "a : in a value, which needs quotes about it");
	if (!in_flow && is_item(s))
		return fail_at(y, y->at, "a list's item after a name: it starts on the next line");
	if (*s == '*') {
		size_t n = strcspn(s, in_flow ? " \t,]}" : " \t");
		char  *of = keep_text(y, s + 1, n - 1u);

		if (of == NULL)
			return NULL;
		for (size_t i = y->anchor_count; i > 0u; i--)
			if (strcmp(y->anchors[i - 1u].name, of) == 0) {
				if (in_flow)
					*after = s + n;
				else if (!blank(s + n))
					return fail_at(y, y->at, "text after an alias");
				else
					y->at++;
				return y->anchors[i - 1u].node;
			}
		return fail_at(y, y->at, "an alias of no anchor above it");
	}
	if (*s == '[' || *s == '{' || *s == '"' || *s == '\'') {
		const char *end = s;

		node = *s == '[' || *s == '{' ? flow(y, s, &end) : quoted(y, &end);
		if (node == NULL)
			return NULL;
		if (in_flow)
			*after = end;
		else if (!blank(end))
			return fail_at(y, y->at, "text after a value that has closed");
		else
			y->at++;
	} else if (in_flow) {
		size_t n = 0u;
		size_t length;

		/* Plain in a flow collection: to its , or close, or a name's `:`. */
		while (s[n] != '\0' && strchr(",[]{}", s[n]) == NULL &&
		       !(s[n] == ':' && (s[n + 1u] == '\0' || strchr(" ,]}", s[n + 1u]) != NULL)) &&
		       !(s[n] == '#' && n > 0u && s[n - 1u] == ' '))
			n++;
		for (length = n; length > 0u && s[length - 1u] == ' '; length--)
			;
		if (length == 0u)
			return fail_at(y, y->at, "a value is wanted here");
		*after = s + n;
		if ((length == 1u && *s == '~') || (length == 4u && strncmp(s, "null", 4u) == 0))
			node = hull_yaml_new(y, HULL_YAML_NULL, NULL);
		else if ((node = hull_yaml_new(y, HULL_YAML_SCALAR, NULL)) != NULL)
			node->text = keep_text(y, s, length);
	} else if (*s == '|' || *s == '>') {
		node = block_scalar(y, s, parent);
	} else if (blank(s)) {
		size_t from = y->at++;

		/* All of it below, or a list at its name's own indent; or none. */
		if (next_line(y) && ((long)spaces(y->line[y->at]) > parent ||
		                     ((long)spaces(y->line[y->at]) == parent &&
		                      is_item(y->line[y->at] + parent) &&
		                      !is_item(y->line[from] + spaces(y->line[from])))))
			node = block(y, parent);
		else
			node = hull_yaml_new(y, HULL_YAML_NULL, NULL);
	} else {
		if (*s == '%' || *s == '@' || *s == '`' || (*s == '?' && (s[1] == ' ' || s[1] == '\0')))
			return fail_at(y, y->at, "YAML this does not read");
		node = plain(y, s, parent);
	}
	if (node != NULL && named != NULL) {
		anchor *more = realloc(y->anchors, (y->anchor_count + 1u) * sizeof *more);

		if (more == NULL)
			return fail_at(y, line, "out of memory");
		y->anchors = more;
		more[y->anchor_count++] = (anchor){ named, node };
	}
	return y->failed ? NULL : node;
}

/* The map, list or scalar that starts on the line y->at, all its lines at
 * one indent, which is past `parent`'s or, for a list, at it. */
static hull_yaml_node *block(hull_yaml *y, long parent)
{
	long            indent = (long)spaces(y->line[y->at]);
	const char     *s = y->line[y->at] + indent;
	int             list = is_item(s);
	hull_yaml_node *node;
	hull_yaml_node *merged[16];
	size_t          merged_line[16];
	unsigned        merges = 0u;

	if (*s == '\t')
		return fail_at(y, y->at, "a tab indents it, which YAML does not take");
	if (!list && key_colon(s) == NULL)
		return value_at(y, s, parent, 0, NULL);
	if (++y->depth > MAX_DEPTH)
		return fail_at(y, y->at, "nested too deeply");
	if ((node = hull_yaml_new(y, list ? HULL_YAML_LIST : HULL_YAML_MAP, NULL)) == NULL)
		return NULL;
	while (next_line(y) && (long)spaces(y->line[y->at]) == indent) {
		char           *line = y->line[y->at];
		const char     *colon;
		hull_yaml_node *item;
		char           *key;
		size_t          at = y->at;

		s = line + indent;
		if (is_item(s) != list) {
			if (list)
				break;           /* the map the list is under goes on */
			return fail_at(y, y->at, "a list's item among names");
		}
		if (list) {
			/* What follows the dash is at its own indent: a map's names
			 * under the first one's, the dash being a space to them. */
			line[indent] = ' ';
			if (blank(line)) {
				y->at++;
				item = next_line(y) && (long)spaces(y->line[y->at]) > indent ? block(y, indent) :
				       hull_yaml_new(y, HULL_YAML_NULL, NULL);
			} else {
				const char *rest = line + spaces(line);

				/* An anchor before a map's first name is the map's. */
				item = *rest != '&' && *rest != '!' && (is_item(rest) || key_colon(rest) != NULL) ?
				       block(y, indent) : value_at(y, rest, indent, 0, NULL);
			}
			if (item == NULL || hull_yaml_add(y, node, NULL, item) != 0)
				return NULL;
			continue;
		}
		if ((colon = key_colon(s)) == NULL)
			return fail_at(y, y->at, "a name and its : are wanted here");
		if (*s == '"' || *s == '\'') {
			const char     *end = s;
			hull_yaml_node *name = quoted(y, &end);

			if (name == NULL)
				return NULL;
			key = name->text;
		} else {
			size_t n = (size_t)(colon - s);

			while (n > 0u && s[n - 1u] == ' ')
				n--;
			if ((key = keep_text(y, s, n)) == NULL)
				return NULL;
		}
		if ((item = value_at(y, colon + 1, indent, 0, NULL)) == NULL)
			return NULL;
		if (strcmp(key, "<<") == 0) {
			if (merges == sizeof merged / sizeof merged[0])
				return fail_at(y, at, "too many <<");
			merged[merges] = item;
			merged_line[merges++] = at;
			continue;
		}
		if (hull_yaml_find(node, key) != NULL)
			return fail_at(y, at, "a name given twice");
		if (hull_yaml_add(y, node, key, item) != 0)
			return NULL;
	}
	if (y->at < y->lines && (long)spaces(y->line[y->at]) > indent)
		return fail_at(y, y->at, "indented further than what it stands beside");
	for (unsigned i = 0u; i < merges; i++)
		if (merge(y, node, merged[i], merged_line[i]) != 0)
			return NULL;
	y->depth--;
	return y->failed ? NULL : node;
}

hull_yaml *hull_yaml_read(const char *text, size_t length, char *why, size_t cap)
{
	hull_yaml *y = calloc(1u, sizeof *y);
	size_t     count = 1u;

	if (cap > 0u)
		why[0] = '\0';
	if (y == NULL || (y->text = malloc(length + 1u)) == NULL)
		goto none;
	y->why = why;
	y->why_cap = cap;
	memcpy(y->text, text, length);
	y->text[length] = '\0';
	if (memchr(text, '\0', length) != NULL) {
		fail_at(y, 0u, "it holds a NUL");
		goto refused;
	}
	for (size_t i = 0u; i < length; i++)
		count += text[i] == '\n' ? 1u : 0u;
	if ((y->line = calloc(count, sizeof *y->line)) == NULL)
		goto none;
	for (char *rest = y->text; rest != NULL && y->lines < count;) {
		char *end = strchr(rest, '\n');

		y->line[y->lines++] = rest;
		if (end != NULL) {
			*end = '\0';
			if (end > rest && end[-1] == '\r')
				end[-1] = '\0';
		}
		rest = end != NULL ? end + 1 : NULL;
	}
	/* One document, its --- taken as its start and ... or another as its end. */
	for (size_t i = 0u, said = 0u; i < y->lines; i++) {
		if (strcmp(y->line[i], "...") == 0 || (strcmp(y->line[i], "---") == 0 && said != 0u)) {
			y->lines = i;
			break;
		}
		if (strcmp(y->line[i], "---") == 0 || y->line[i][0] == '%')
			y->line[i][0] = '\0';
		else if (!blank(y->line[i]))
			said = 1u;
	}
	if (!next_line(y)) {
		if ((y->root = hull_yaml_new(y, HULL_YAML_NULL, NULL)) == NULL)
			goto refused;
		return y;
	}
	y->root = block(y, -1);
	if (y->root != NULL && next_line(y))
		y->root = fail_at(y, y->at, "this is not part of what stands above it");
	if (y->root == NULL)
		goto refused;
	return y;
none:
	if (cap > 0u)
		snprintf(why, cap, "out of memory");
refused:
	hull_yaml_free(y);
	return NULL;
}

/* --- writing -------------------------------------------------------------- */

/* Whether text reads back as itself with no quotes about it. */
static int is_plain(const char *s)
{
	size_t n = strlen(s);

	if (n == 0u || s[0] == ' ' || s[n - 1u] == ' ' || s[n - 1u] == ':' || is_item(s) ||
	    strchr("[]{}&*!|>%@`?,#~", s[0]) != NULL || strstr(s, ": ") != NULL || strstr(s, " #") != NULL ||
	    strcmp(s, "null") == 0)
		return 0;
	for (; *s != '\0'; s++)
		if ((unsigned char)*s < 0x20u || *s == '"' || *s == '\'' || *s == '\\' || *s == 0x7f)
			return 0;
	return 1;
}

static void put_scalar(grown *g, const char *s)
{
	if (is_plain(s)) {
		put_text(g, s, strlen(s));
		return;
	}
	put(g, '"');
	for (; *s != '\0'; s++) {
		if (*s == '"' || *s == '\\') {
			put(g, '\\');
			put(g, *s);
		} else if (*s == '\n' || *s == '\t') {
			put(g, '\\');
			put(g, *s == '\n' ? 'n' : 't');
		} else {
			put(g, *s);
		}
	}
	put(g, '"');
}

static void write_node(grown *g, const hull_yaml_node *node, unsigned level)
{
	if (g->length > MAX_WRITTEN || level > MAX_DEPTH * 2u)
		g->failed = 1;
	for (size_t i = 0u; i < node->count && !g->failed; i++) {
		const hull_yaml_node *item = node->item[i];

		for (unsigned in = 0u; in < level; in++)
			put_text(g, "  ", 2u);
		if (node->kind == HULL_YAML_LIST) {
			put(g, '-');
		} else {
			put_scalar(g, node->key[i]);
			put(g, ':');
		}
		if (item->kind == HULL_YAML_SCALAR) {
			put(g, ' ');
			put_scalar(g, item->text);
		} else if (item->kind == HULL_YAML_LIST && item->count == 0u) {
			put_text(g, " []", 3u);
		}
		put(g, '\n');
		if (item->kind == HULL_YAML_MAP || item->kind == HULL_YAML_LIST)
			write_node(g, item, level + 1u);
	}
}

char *hull_yaml_write(const hull_yaml_node *root, size_t *length)
{
	grown g = { 0 };

	write_node(&g, root, 0u);
	if (g.failed) {
		free(g.data);
		return NULL;
	}
	if (g.data == NULL)
		g.data = calloc(1u, 1u);
	*length = g.length;
	return g.data;
}
