/*
 * places.h -- machines at places on an air, and what each hears from the
 * others by the distance between them (project.md section 8.2, Airs: places
 * and movement). The core keeps them; what they give is the same signal
 * tables `hull air NAME signal` sets by hand.
 */
#ifndef HULL_CORE_PLACES_H
#define HULL_CORE_PLACES_H

#include "gnss.h"

/* `machine` on air `air` at (x, y) metres, sending at `tx_dbm`, where it
 * stays. 0, or -1 with why. */
int hull_places_set(const char *air, const char *machine, double x, double y, double tx_dbm, char *why,
                    unsigned cap);

/* `machine`, placed already, walking `count` legs from now, at `now_ms`:
 * `legs` X, Y, SECONDS each, in a line one after another. 0, or -1 with why. */
int hull_places_move(const char *air, const char *machine, const double *legs, unsigned count, long long now_ms,
                     char *why, unsigned cap);

/* The air's path loss: `loss_db` at a metre, and 10 * `exponent` dB more for
 * each tenfold of the distance; each link `shadow_db` off it by a draw made
 * once, and each step `fading_db` by a fresh one, both of `seed`'s. 0, or -1
 * with why. */
int hull_places_model(const char *air, double exponent, double loss_db, double shadow_db, double fading_db,
                      unsigned long long seed, char *why, unsigned cap);

/* What `rx` hears from `tx` on air `air` at `now_ms`, both placed there,
 * into `dbm`: 0, or -1 where either is not placed. A LoRa air's frames are
 * weighed by it as they go (core/segment.c). */
int hull_places_signal(const char *air, const char *tx, const char *rx, long long now_ms, double *dbm);

/* Where `machine` stands on air `air` at `now_ms`, into `x` and `y`: 0, or
 * -1 where it is not placed there. */
int hull_places_where(const char *air, const char *machine, long long now_ms, double *x, double *y);

/* Where on the Earth air `air`'s (0, 0) is, for its GNSS receivers:
 * `lat` and `lon` in degrees, `alt` metres above the sea; x is east and y
 * north of it. 0 0 0 until set. 0, or -1 with why. */
int hull_places_origin(const char *air, double lat, double lon, double alt, char *why, unsigned cap);

/* What a GNSS receiver of `machine` on air `air` says at `now_ms`, into
 * `fix` (gnss.h), all but its time: where it is and, on a leg, the leg's
 * speed and course. 0, or -1 and no fix where it is not placed there. */
int hull_places_gnss(const char *air, const char *machine, long long now_ms, hull_gnss_fix *fix);

/* Every placed machine's table on air `air` told again at the next step,
 * changed or not, as a record of the air begins. */
void hull_places_retell(const char *air);

/* `machine`'s own table told again at the next step, on every air it is
 * placed on, as it starts running and its radios can first hear one: 1
 * where it is placed on any, else 0. */
int hull_places_retell_machine(const char *machine);

/* `machine` gone from every air, as it has ended. */
void hull_places_forget(const char *machine);

/*
 * Each placed machine's table where its signals changed, at `now_ms`: `tell`
 * with the air, the machine that hears, and `TX=DBM ...` for every other
 * machine placed there. How many milliseconds until it should be called
 * again, or -1 where nothing moves.
 */
long hull_places_step(long long now_ms, void (*tell)(const char *air, const char *rx, const char *signals));

#endif
