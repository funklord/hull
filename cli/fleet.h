/*
 * fleet.h -- `hull fleet`: many units of one board, each its own chance,
 * and how many end unable to boot (fleet.c).
 */
#ifndef HULL_FLEET_H
#define HULL_FLEET_H

/* `hull fleet [-f FILE] --units N --for SECONDS --alive PATTERN [--reset
 * PATTERN] [--first SEED] [--after SECONDS] [--logs DIR]`, argv as main's:
 * 0 when no unit died, 1 when one did, 2 for a usage error, 125 when a run
 * could not be made. */
int hull_fleet(int argc, char **argv);

#endif
