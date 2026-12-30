/*
 * cuts.h -- `hull cuts`: a board's power cut in each of its flash
 * operations in turn, and what it boots after each (cuts.c).
 */
#ifndef HULL_CUTS_H
#define HULL_CUTS_H

#include <stddef.h>
#include <stdint.h>

/* `hull cuts [-f FILE] --boots NAME PATTERN... [--from N] [--to N]
 * [--every N] [--before SECONDS] [--after SECONDS] [--logs DIR]`, argv as
 * main's: 0 when every cut booted something named, 1 when one booted
 * nothing, 2 for a usage error, 125 when a run could not be made. */
int hull_cuts(int argc, char **argv);

/* Output just read, NULs taken out and one put at its end, which there must be
 * room for past `length`: what is left of it. */
size_t hull_cuts_text(char *text, size_t length);

/* FILE's bytes, `*length` of them, or NULL with `why`. */
uint8_t *hull_cuts_read(const char *file, size_t *length, char *why, size_t cap);

/* FILE's text, `data`, with (KEY N) in its board's (tuning (pc ...)), in
 * place of one already there; NULL with `why` where it has no machine or
 * its machine is no board's. KEY is power_cut or seed. Freed by the
 * caller. */
char *hull_cuts_spec_with(const uint8_t *data, size_t length, const char *key_name, long n, char *why, size_t cap);

/* TEXT with its machine's (hostname "NAME"), in place of one already
 * there; NULL with `why`. Freed by the caller. */
char *hull_cuts_spec_named(const char *text, const char *name, char *why, size_t cap);

#endif
