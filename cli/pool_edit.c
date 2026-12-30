/*
 * pool_edit.c -- pools.conf changed by hull itself (project.md section
 * 4.12). The file is the user's, written by hand, so it is changed where
 * the change is and nowhere else: read with the readable syntax, which
 * gives each form's bytes, and the new text spliced in at those, every
 * other byte, comments included, kept. What results is read back as the
 * core will read it, the pool's members and all, before it replaces the
 * file, renamed in whole.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "access.h"
#include "hw.h"
#include "pool_edit.h"
#include "sexpr.h"

/* What engine/hw.c reads of the file. */
#define MAX_TEXT 65536u

typedef struct conf {
	char           path[4200];
	char          *text;
	size_t         length;
	hull_sexpr_doc doc;
	hull_sexpr_form top;  /* (pools ...) */
	int            held;  /* its directory, locked while it is changed */
} conf;

/* A word the file can hold in quotes and a list can be named by: no
 * space, quote, backslash, parenthesis, semicolon or comma. */
static int is_word(const char *text, size_t most)
{
	size_t n = strlen(text);

	return n > 0u && n < most && strpbrk(text, " \t\r\n\"\\();,") == NULL;
}

/* The directory of `path` made where it is missing, and locked, so that of two
 * changes at once the later reads what the earlier wrote. Its descriptor, or
 * -1 and why. */
static int hold_directory(const char *path, char *why, size_t cap)
{
	char  dir[4200];
	char *slash;
	int   fd;

	snprintf(dir, sizeof dir, "%s", path);
	if ((slash = strrchr(dir, '/')) == NULL)
		snprintf(dir, sizeof dir, ".");
	else
		slash[slash == dir] = '\0';
	for (char *at = strchr(dir + 1, '/'); ; at = strchr(at + 1, '/')) {
		if (at != NULL)
			*at = '\0';
		if (mkdir(dir, 0755) != 0 && errno != EEXIST)
			break;
		if (at == NULL)
			break;
		*at = '/';
	}
	if ((fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0 || flock(fd, LOCK_EX) != 0) {
		snprintf(why, cap, "%s: %s", dir, strerror(errno));
		if (fd >= 0)
			close(fd);
		return -1;
	}
	return fd;
}

static void let_go(conf *c)
{
	free(c->text);
	if (c->held >= 0)
		close(c->held);
}

/* The file read, locked, and its (pools ...) found, or "(pools\n)\n" where
 * there is no file yet. 0, or -1 and why; let_go() after either. */
static int load(conf *c, char *why, size_t cap)
{
	FILE           *file;
	hull_sexpr_form head;
	char            real[PATH_MAX];

	memset(c, 0, sizeof *c);
	c->held = -1;
	if (hull_pool_path(c->path, sizeof c->path) == NULL) {
		snprintf(why, cap, "neither XDG_CONFIG_HOME nor HOME says where pools.conf is");
		return -1;
	}
	/* A link to a file kept elsewhere stays one: it is that file's change. */
	if (realpath(c->path, real) != NULL && strlen(real) < sizeof c->path)
		memcpy(c->path, real, strlen(real) + 1u);
	if ((c->held = hold_directory(c->path, why, cap)) < 0)
		return -1;
	if ((c->text = malloc(MAX_TEXT + 1u)) == NULL) {
		snprintf(why, cap, "out of memory");
		return -1;
	}
	if ((file = fopen(c->path, "re")) == NULL) {
		if (errno != ENOENT) {
			snprintf(why, cap, "%s: %s", c->path, strerror(errno));
			return -1;
		}
		c->length = (size_t)snprintf(c->text, MAX_TEXT, "(pools\n)\n");
	} else {
		c->length = fread(c->text, 1u, MAX_TEXT + 1u, file);
		fclose(file);
		if (c->length > MAX_TEXT) {
			snprintf(why, cap, "%s is longer than the %u bytes hull reads of it", c->path, MAX_TEXT);
			return -1;
		}
	}
	c->text[c->length] = '\0';
	if (hull_sexpr_open(&c->doc, (const uint8_t *)c->text, c->length, HULL_SEXPR_READABLE, NULL) !=
	        HULL_SEXPR_OK ||
	    !hull_sexpr_first(&c->doc, &c->top) || c->top.kind != HULL_SEXPR_LIST ||
	    !hull_sexpr_child(&c->doc, &c->top, &head) || !hull_sexpr_is(&c->doc, &head, "pools")) {
		snprintf(why, cap, "%s is not one (pools ...) hull can read: put it right by hand first",
		         c->path);
		return -1;
	}
	return 0;
}

/* The file with `remove` bytes at `at` replaced by `insert`, read back as
 * the core reads it -- `pool`'s members all good where it is still there --
 * and renamed in place of it. 0, or -1 and why. */
static int save(conf *c, size_t at, size_t remove, const char *insert, const char *pool, char *why,
                size_t cap)
{
	size_t           added = strlen(insert);
	size_t           length = c->length - remove + added;
	char            *text = malloc(length + 1u);
	char             made[4300];
	FILE            *file;
	hull_sexpr_doc   doc;
	hull_sexpr_form  top;
	static hull_pool p;
	int              status = -1;

	if (text == NULL || length > MAX_TEXT) {
		free(text);
		snprintf(why, cap, length > MAX_TEXT ? "pools.conf would be longer than hull reads" :
		                                       "out of memory");
		return -1;
	}
	memcpy(text, c->text, at);
	memcpy(text + at, insert, added);
	memcpy(text + at + added, c->text + at + remove, c->length - at - remove);
	text[length] = '\0';
	if (hull_sexpr_open(&doc, (const uint8_t *)text, length, HULL_SEXPR_READABLE, NULL) !=
	        HULL_SEXPR_OK ||
	    !hull_sexpr_first(&doc, &top)) {
		snprintf(why, cap, "the change would leave pools.conf unreadable, so it is not made");
		goto done;
	}
	snprintf(made, sizeof made, "%s.new-%ld", c->path, (long)getpid());
	if ((file = fopen(made, "wxe")) == NULL) {
		snprintf(why, cap, "%s: %s", made, strerror(errno));
		goto done;
	}
	if (fwrite(text, 1u, length, file) != length || fflush(file) != 0 || fsync(fileno(file)) != 0) {
		snprintf(why, cap, "%s: %s", made, strerror(errno));
		fclose(file);
		unlink(made);
		goto done;
	}
	fclose(file);
	/* Read back as the core will read it, before it is the file. */
	hull_pool_config(made);
	if (pool != NULL && hull_pool_read(pool, &p) == 0 && p.wrong[0] != '\0') {
		snprintf(why, cap, "pool %s would read so: %s; nothing changed", pool, p.wrong);
		hull_pool_config("");
		unlink(made);
		goto done;
	}
	hull_pool_config("");
	if (rename(made, c->path) != 0) {
		snprintf(why, cap, "%s: %s", c->path, strerror(errno));
		unlink(made);
		goto done;
	}
	status = 0;
done:
	free(text);
	return status;
}

/* Where a list's own closing parenthesis is, which an entry put in it
 * goes before. */
static size_t closing(const hull_sexpr_form *list)
{
	return list->offset + list->extent - 1u;
}

/* The indentation of the last entry of `list`, the blanks its line starts
 * with, into `out`; `fallback` where it has none or shares its line. */
static void indent_of(const conf *c, const hull_sexpr_form *list, const char *fallback, char *out,
                      size_t cap)
{
	hull_sexpr_form item;
	hull_sexpr_form last;
	int             any = 0;
	size_t          start;
	size_t          end;

	snprintf(out, cap, "%s", fallback);
	if (!hull_sexpr_child(&c->doc, list, &item))
		return;
	while (hull_sexpr_next(&c->doc, &item, &item)) {
		last = item;
		any = 1;
	}
	if (!any)
		return;
	for (start = last.offset; start > 0u && (c->text[start - 1u] == ' ' || c->text[start - 1u] == '\t');
	     start--)
		;
	end = last.offset;
	if ((start == 0u || c->text[start - 1u] == '\n') && end - start < cap)
		snprintf(out, cap, "%.*s", (int)(end - start), c->text + start);
}

/* The entry of `list` named `name`, its second word, whatever its first:
 * a member, a board's, slot's or host's name. */
static int entry_named(const hull_sexpr_doc *doc, const hull_sexpr_form *list, const char *name,
                       hull_sexpr_form *out)
{
	hull_sexpr_form item;

	if (!hull_sexpr_child(doc, list, &item))
		return 0;
	while (hull_sexpr_next(doc, &item, &item)) {
		hull_sexpr_form head;
		hull_sexpr_form word;
		char            value[64];
		size_t          n = 0u;

		if (item.kind == HULL_SEXPR_LIST && hull_sexpr_child(doc, &item, &head) &&
		    hull_sexpr_next(doc, &head, &word) &&
		    hull_sexpr_value(doc, &word, (uint8_t *)value, sizeof value - 1u, &n) == HULL_SEXPR_OK &&
		    n < sizeof value) {
			value[n] = '\0';
			if (strcmp(value, name) == 0) {
				*out = item;
				return 1;
			}
		}
	}
	return 0;
}

int hull_pool_edit_host(const char *pool, const char *name, const char *address, long capacity,
                        char *why, size_t cap)
{
	conf            c;
	hull_sexpr_form entry;
	hull_sexpr_form members;
	hull_sexpr_form host;
	char            text[600];
	char            insert[1000];
	int             status = -1;

	if (!is_word(pool, 64u) || !is_word(name, 53u)) {
		snprintf(why, cap, "a pool's and a host's name is one word, with no quote, parenthesis, "
		         "semicolon or comma");
		return -1;
	}
	if (!is_word(address, 128u) ||
	    (strcmp(address, "local") != 0 && strncmp(address, "ssh://", 6u) != 0 &&
	     strncmp(address, "fuzznet://", 10u) != 0)) {
		snprintf(why, cap, "a host's address is ssh://[USER@]HOST[:PORT][/DIR], "
		         "fuzznet://HOST[/DIR], or local for this host");
		return -1;
	}
	if (capacity < 1 || capacity > (long)HULL_POOL_MEMBERS) {
		snprintf(why, cap, "a host's capacity is 1 to %u runs at once", HULL_POOL_MEMBERS);
		return -1;
	}
	if (capacity > 1)
		snprintf(text, sizeof text, "(host \"%s\" (address \"%s\") (capacity %ld))", name, address,
		         capacity);
	else
		snprintf(text, sizeof text, "(host \"%s\" (address \"%s\"))", name, address);
	if (load(&c, why, cap) != 0)
		goto done;
	if (!hull_access_find(&c.doc, &c.top, pool, &entry)) {
		size_t at = closing(&c.top);
		char   indent[64];

		indent_of(&c, &c.top, "  ", indent, sizeof indent);
		snprintf(insert, sizeof insert, "%s%s(%s (members\n%s  %s))%s",
		         at > 0u && c.text[at - 1u] == '\n' ? "" : "\n", indent, pool, indent, text,
		         at > 0u && c.text[at - 1u] == '\n' ? "\n" : "");
		status = save(&c, at, 0u, insert, pool, why, cap);
		goto done;
	}
	{
		char *broker = hull_access_value(&c.doc, &entry, "broker");

		free(broker);
		if (broker != NULL) {
			snprintf(why, cap, "pool %s is a broker's, whose pools.conf says what it holds", pool);
			goto done;
		}
	}
	if (!hull_access_find(&c.doc, &entry, "members", &members)) {
		snprintf(insert, sizeof insert, " (members\n    %s)", text);
		status = save(&c, closing(&entry), 0u, insert, pool, why, cap);
		goto done;
	}
	if (entry_named(&c.doc, &members, name, &host)) {
		hull_sexpr_form head;

		if (!hull_sexpr_child(&c.doc, &host, &head) || !hull_sexpr_is(&c.doc, &head, "host")) {
			snprintf(why, cap, "pool %s has a member %s that is no host", pool, name);
			goto done;
		}
		status = save(&c, host.offset, host.extent, text, pool, why, cap);
		goto done;
	}
	{
		size_t at = closing(&members);
		char   indent[64];

		indent_of(&c, &members, "    ", indent, sizeof indent);
		snprintf(insert, sizeof insert, "%s%s%s%s", at > 0u && c.text[at - 1u] == '\n' ? "" : "\n",
		         indent, text, at > 0u && c.text[at - 1u] == '\n' ? "\n" : "");
		status = save(&c, at, 0u, insert, pool, why, cap);
	}
done:
	let_go(&c);
	return status;
}

int hull_pool_edit_remove(const char *pool, const char *name, char *why, size_t cap)
{
	conf            c;
	hull_sexpr_form entry;
	hull_sexpr_form members;
	hull_sexpr_form gone;
	size_t          at;
	size_t          end;
	int             status = -1;

	if (!is_word(pool, 64u) || (name != NULL && !is_word(name, 64u))) {
		snprintf(why, cap, "a pool's and a member's name is one word");
		return -1;
	}
	if (load(&c, why, cap) != 0)
		goto done;
	if (!hull_access_find(&c.doc, &c.top, pool, &entry)) {
		snprintf(why, cap, "pool %s is not in %s", pool, c.path);
		goto done;
	}
	gone = entry;
	if (name != NULL) {
		int  listed = hull_access_find(&c.doc, &entry, "members", &members);
		int  found = listed && entry_named(&c.doc, &members, name, &gone);
		char host[64];
		char *dot;

		/* A host's place, NAME.N as `hull pool ls` lists it: its host. */
		snprintf(host, sizeof host, "%s", name);
		if (!found && listed && (dot = strrchr(host, '.')) != NULL && dot[1] != '\0' &&
		    strspn(dot + 1, "0123456789") == strlen(dot + 1)) {
			hull_sexpr_form head;

			*dot = '\0';
			found = entry_named(&c.doc, &members, host, &gone) &&
			        hull_sexpr_child(&c.doc, &gone, &head) && hull_sexpr_is(&c.doc, &head, "host");
		}
		if (!found) {
			snprintf(why, cap, "pool %s has no member %s", pool, name);
			goto done;
		}
	}
	/* The form, and the blanks before it back to its line's start; and that
	 * line's end, where nothing else is on the line. What follows it there
	 * joins the line above, but not one that may end in a comment, which
	 * would take it in. */
	at = gone.offset;
	end = gone.offset + gone.extent;
	while (at > 0u && (c.text[at - 1u] == ' ' || c.text[at - 1u] == '\t'))
		at--;
	{
		size_t blank = end + strspn(c.text + end, " \t\r");

		if ((at == 0u || c.text[at - 1u] == '\n') && c.text[blank] == '\n') {
			end = blank + 1u;
		} else if (at > 0u && c.text[at - 1u] == '\n') {
			size_t above = at - 1u;

			while (above > 0u && c.text[above - 1u] != '\n')
				above--;
			if (memchr(c.text + above, ';', at - above) == NULL)
				at--;
		}
	}
	status = save(&c, at, end - at, "", name != NULL ? pool : NULL, why, cap);
done:
	let_go(&c);
	return status;
}
