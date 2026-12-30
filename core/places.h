/*
 * places.h -- machines at places on an air, and what each hears from the
 * others by the distance between them (project.md section 8.2, Airs: places
 * and movement). The core keeps them; what they give is the same signal
 * tables `hull air NAME signal` sets by hand. Every call may come from any
 * thread; its lock is taken after core/segment.c's (places.c, THE ORDER).
 */
#ifndef HULL_CORE_PLACES_H
#define HULL_CORE_PLACES_H

#include "gnss.h"

/* The machines an air holds, and room for a table of what one hears from
 * all the others: 63 at most, each a name of 63 characters, `=-127` and a
 * space, and the end. A buffer a table is copied into is this long. */
#define HULL_PLACES_MACHINES 64
#define HULL_PLACES_TABLE    (HULL_PLACES_MACHINES * 70)

/* Room for what `hull air NAME where` answers: a line for the place and
 * one for each link, both ways. */
#define HULL_PLACES_WHERE    (HULL_PLACES_MACHINES * 2 * 256)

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

/* Where `machine` stands on air `air` at `now_ms`, and the leg it is on. */
typedef struct {
	double   x, y;            /* where it is now */
	double   tx_dbm;
	double   to_x, to_y;      /* where this leg ends; x and y where it stands still */
	double   left_s;          /* seconds until it does, 0 where it stands still */
	unsigned legs_after;      /* legs after this one */
	unsigned walk_waiting;    /* legs of a walk from its plan, started as it runs */
} hull_places_spot;

/* Into `spot`: 0, or -1 where it is not placed there. */
int hull_places_spot_of(const char *air, const char *machine, long long now_ms, hull_places_spot *spot);

/* What a receiver hears from one transmitter, weighed where both stand
 * when asked, with the last step's fading: the path loss, the link's
 * shadowing, the walls its straight path crosses and that fading, so that
 * dbm = tx_dbm - loss_db + shadow_db - walls_db + fading_db, before it is
 * rounded and held to -127 to 0 for the table. */
typedef struct {
	const char *tx;           /* the transmitter, until one is placed or forgotten, the core's loop's to do */
	double      distance_m;
	double      tx_dbm;
	double      loss_db;
	double      shadow_db;
	double      walls_db;
	double      fading_db;
	double      dbm;
} hull_places_link;

/* `rx`'s links on air `air` at `now_ms`, up to `cap` into `links`: how
 * many, or -1 where it is not placed there. A link no step has weighed
 * yet is left out. */
int hull_places_links(const char *air, const char *rx, long long now_ms, hull_places_link *links, unsigned cap);

/* A wall on air `air`, from (x1, y1) to (x2, y2) in metres, taking `db`
 * off every link whose straight path crosses it. 0, or -1 with why. */
int hull_places_wall(const char *air, double x1, double y1, double x2, double y2, double db, char *why,
                     unsigned cap);

/* Every wall on air `air` taken away. */
void hull_places_walls_clear(const char *air);

/* Air `air`'s walls, up to `cap` of them into `walls`, each X1 Y1 X2 Y2
 * DB: how many there are. */
unsigned hull_places_walls(const char *air, double (*walls)[5], unsigned cap);

/* What the walls of air `air` take off a straight path from (ax, ay) to
 * (bx, by), in dB: each wall the path crosses strictly between its two
 * ends, a wall's own ends included; one along the path, parallel, none. */
double hull_places_walls_between(const char *air, double ax, double ay, double bx, double by);

/* `machine`, placed already, to walk `count` legs (as hull_places_move
 * takes them) once it runs, which hull_places_begin starts. 0, or -1 with
 * why. */
int hull_places_walk_later(const char *air, const char *machine, const double *legs, unsigned count, char *why,
                           unsigned cap);

/* The walks waiting for `machine`, on every air it is placed on, begun at
 * `now_ms`: how many were. */
int hull_places_begin(const char *machine, long long now_ms);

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
 * machine placed there, which returns 0 where it was sent, or -1 where it
 * was not and should be tried again: it stays untold, tried at each step,
 * until 30 s after the first try, when `last` is 1 and the table is taken as
 * told whatever `tell` returns. How many milliseconds until it should be
 * called again, or -1 where nothing moves and no table waits. `tell` is
 * called with no lock of the airs held.
 */
long hull_places_step(long long now_ms, int (*tell)(const char *air, const char *rx, const char *signals, int last));

#endif
