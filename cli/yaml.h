/* yaml.h -- the YAML a compose file is written in, read into a tree and
 * written again as plain block YAML; see yaml.c. */

#ifndef HULL_CLI_YAML_H
#define HULL_CLI_YAML_H

#include <stddef.h>

typedef enum hull_yaml_kind { HULL_YAML_NULL, HULL_YAML_SCALAR, HULL_YAML_MAP, HULL_YAML_LIST } hull_yaml_kind;

typedef struct hull_yaml_node {
	hull_yaml_kind          kind;
	char                   *text;    /* a scalar's, its quotes and escapes taken away */
	char                  **key;     /* a map's names, beside its items */
	struct hull_yaml_node **item;
	size_t                  count;
	int                     interpolated;   /* import.c's: its variables are put in */
} hull_yaml_node;

typedef struct hull_yaml hull_yaml;

/* `text` read: its tree by hull_yaml_root(), all of it freed by
 * hull_yaml_free(). NULL with `why`, its line named, where it is not the
 * YAML this reads: block and flow maps and lists, scalars plain, quoted and
 * in a block (| and >), comments, anchors, aliases and <<. */
hull_yaml      *hull_yaml_read(const char *text, size_t length, char *why, size_t cap);
hull_yaml_node *hull_yaml_root(hull_yaml *yaml);
void            hull_yaml_free(hull_yaml *yaml);

/* `map`'s item named `key`, or NULL; a node that is no map has none. */
hull_yaml_node *hull_yaml_find(const hull_yaml_node *map, const char *key);

/* New nodes of `yaml`'s, for a tree made over before it is written. NULL or
 * -1 where memory ran out. */
hull_yaml_node *hull_yaml_new(hull_yaml *yaml, hull_yaml_kind kind, const char *text);
int             hull_yaml_add(hull_yaml *yaml, hull_yaml_node *to, const char *key, hull_yaml_node *item);

/* The tree as block YAML of one shape: two spaces a level, a line to each
 * name and item, a scalar plain where it can be and else in double quotes
 * with \\ \" \n and \t escaped. malloc'd; NULL where memory ran out or
 * aliases made it past 16 MiB. */
char *hull_yaml_write(const hull_yaml_node *root, size_t *length);

#endif
