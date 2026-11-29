/*
 * access_test.c -- engine/access.c's readers of a machine's spec, where
 * a refusal must leave nothing behind: hull_access_strings and the two
 * that build text from it, which the core calls for every machine it
 * starts. A refused list once left the strings taken before it held,
 * with no count for a caller to free them by (found by gcc -fanalyzer,
 * 2026-11-29); `make check-sanitize` holds the freeing, this the shape.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "access.h"

static unsigned cases;
static unsigned failures;

static void expect(int ok, const char *what)
{
	cases++;
	if (!ok) {
		failures++;
		printf("FAIL: %s\n", what);
	}
}

/* `text`, canonical as the plan hands the engine its machine, opened, its
 * first form, the machine, into `top`. */
static int machine(hull_sexpr_doc *doc, hull_sexpr_form *top, const char *text)
{
	return hull_sexpr_open(doc, (const uint8_t *)text, strlen(text), HULL_SEXPR_CANONICAL, NULL) ==
	       HULL_SEXPR_OK && hull_sexpr_first(doc, top);
}

int main(void)
{
	hull_sexpr_doc  doc;
	hull_sexpr_form top;
	char           *out[4] = { NULL, NULL, NULL, NULL };
	char           *text;
	int             wrong = 0;
	int             n;

	if (!machine(&doc, &top, "(7:machine(3:dns7:1.1.1.17:9.9.9.9))")) {
		printf("access: the spec did not open\n");
		return 1;
	}
	n = hull_access_strings(&doc, &top, "dns", out, 4u);
	expect(n == 2 && out[0] != NULL && strcmp(out[0], "1.1.1.1") == 0 &&
	       out[1] != NULL && strcmp(out[1], "9.9.9.9") == 0, "two strings, in order");
	free(out[0]);
	free(out[1]);
	out[0] = out[1] = NULL;

	/* More than the caller holds: refused, and nothing left in its slots. */
	n = hull_access_strings(&doc, &top, "dns", out, 1u);
	expect(n == -1 && out[0] == NULL, "too many, refused, the one taken freed");

	/* One not text, after one that is: the same. */
	if (!machine(&doc, &top, "(7:machine(3:dns7:1.1.1.1(1:a1:b)))")) {
		printf("access: the second spec did not open\n");
		return 1;
	}
	n = hull_access_strings(&doc, &top, "dns", out, 4u);
	expect(n == -1 && out[0] == NULL, "a list among strings, refused, the one before freed");
	expect(hull_access_dns(&doc, &top) == NULL, "dns text of a refused list: none");

	if (!machine(&doc, &top, "(7:machine(5:hosts11:db:10.0.0.2(1:a1:b)))")) {
		printf("access: the third spec did not open\n");
		return 1;
	}
	text = hull_access_extra_hosts(&doc, &top, "127.0.0.1 localhost\n", &wrong);
	expect(text == NULL && wrong, "hosts of a refused list: none, said wrong");
	free(text);

	if (!machine(&doc, &top, "(7:machine(5:hosts11:db:10.0.0.2))")) {
		printf("access: the fourth spec did not open\n");
		return 1;
	}
	text = hull_access_extra_hosts(&doc, &top, "127.0.0.1 localhost\n", &wrong);
	expect(text != NULL && !wrong && strstr(text, "10.0.0.2\tdb\n") != NULL,
	       "a host's line, its address first");
	free(text);

	printf("access: %u cases, %u failed\n", cases, failures);
	return failures != 0u;
}
