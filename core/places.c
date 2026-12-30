/*
 * places.c -- machines at places on an air (places.h).
 *
 * What a radio hears from another is the other's power less the path loss
 * between them, log-distance: `loss` dB at a metre, 40 for 2.4 GHz in free
 * space, then 10 * `exponent` dB for each tenfold of the distance, 3 by
 * default, as indoors with walls; below a metre, a metre's. Rounded to
 * whole dBm, -127 to 0, as `hull air NAME signal` takes them.
 *
 * Shadowing: each link, the pair of machines whichever way, `shadow` dB
 * off the model by a normal draw made once, as a wall or a cabinet between
 * them would. Fading: each STEP_MS, `fading` dB off again by a fresh draw,
 * so a signal near a station's threshold flickers across it as a real one
 * does. Both from the air's `seed`, so a run's chance can be had again.
 *
 * Walls: segments placed on the air, each taking its dB off every link
 * whose straight path crosses it, so a station walking behind one loses
 * the signal there and has it back as it comes out. A path crosses a wall
 * where the two segments meet strictly between the path's ends -- a
 * machine standing on the wall's line is on its near side -- with the
 * wall's own ends counted as the wall; a wall along the path, parallel to
 * it, is not crossed. Each link's fading, the last step's draw, is kept
 * for hull_places_links, which weighs the rest again where both machines
 * stand when asked, for the air's record and `hull air NAME where`.
 *
 * A machine moving goes along its legs, each a line at a steady speed, and
 * the tables of everything placed on its air are worked out again every
 * STEP_MS while one moves or the air fades, and sent where they changed.
 *
 * Two threads come here: the core's loop, which places, moves, steps and
 * forgets, and the switch's relay, which weighs each packet of a LoRa air
 * as it crosses (core/segment.c, air_signal) -- and weighing moves a walk
 * on to its next leg and draws the fading, so even asking changes the air.
 * `lock` below guards all of it.
 *
 * THE ORDER: segment.c's lock first, then this one, as the relay takes
 * them. So nothing here calls out while holding this one: a step works a
 * table out under it, copies it, lets go, and only then tells it, since
 * telling takes segment.c's.
 */
#include "places.h"
#include "gnss.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#define MAX_AIRS    16
#define MAX_PLACED  HULL_PLACES_MACHINES
#define STEP_MS     200
#define TELL_WAIT_MS 30000    /* a table not sent is tried this long, then given up */
#define MAX_LEGS    16
#define MAX_WALLS   64
#define NO_AIR      "machines are placed on %u airs at most, and each has one"
#define NEAR        1e-9      /* metres, and their products, taken as none */

typedef struct {
	double distance, loss, shadow, walls, fading, dbm;
	int    weighed;           /* by a step since the air last changed */
} weighing;

typedef struct {
	char      machine[64];
	double    x, y;           /* where it is, or was when it set off */
	double    to_x, to_y;     /* where it goes */
	long long from_ms, to_ms; /* when it set off and arrives; equal when still */
	double    legs[MAX_LEGS][3]; /* the legs after this one: x, y, seconds */
	unsigned  leg_count;
	double    tx_dbm;
	char      told[HULL_PLACES_TABLE]; /* the table it was last sent */
	int       waiting;        /* a table not sent, tried again each step */
	long long waiting_since;  /* since when, ms */
	double    walk[MAX_LEGS + 1][3]; /* a walk from its plan, begun as it runs */
	unsigned  walk_count;
	weighing  heard[MAX_PLACED]; /* from each other placed here, by its index */
} placed;

typedef struct {
	char   name[80];          /* "" where the entry is free */
	int    set_up;            /* its path loss or its origin set by hand */
	unsigned long long emptied; /* when its last machine went, by `emptyings` */
	double exponent;
	double loss_db;
	double shadow_db;         /* a link's fixed deviation, its standard deviation */
	double fading_db;         /* each step's, likewise */
	unsigned long long seed;
	unsigned long long state; /* the fading's draws */
	double origin_lat, origin_lon, origin_alt; /* where (0, 0) is on the Earth, for a GNSS */
	placed at[MAX_PLACED];
	unsigned count;
	double walls[MAX_WALLS][5];   /* x1, y1, x2, y2, dB */
	unsigned wall_count;
} air;

static air airs[MAX_AIRS];
static unsigned long long emptyings;

/* Guards the airs; after segment.c's lock, never before it (above). */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static pthread_mutex_t *take_lock(void)
{
	pthread_mutex_lock(&lock);
	return &lock;
}

static void let_go(pthread_mutex_t **held)
{
	pthread_mutex_unlock(*held);
}

/* The lock held to the end of the function, whichever way it returns. */
#define HOLD_AIRS pthread_mutex_t *held __attribute__((cleanup(let_go), unused)) = take_lock()

static int is_empty(const air *a)
{
	return a->count == 0u;
}

/* `a`, if nothing is on it and nobody set it up, is an entry again: the
 * next machine to name it finds what an air never named has. */
static void drop_unused(air *a)
{
	if (a != NULL && is_empty(a) && !a->set_up && a->wall_count == 0u)
		a->name[0] = '\0';
}

/* An entry for air `name`, NULL where every air has a machine on it. An
 * empty one set up by hand -- its walls placed, and the machines yet to
 * come, or between two runs of a test -- is kept until its room is wanted;
 * then the one longest empty goes. */
static air *room_for(const char *name)
{
	air *room = NULL;

	for (unsigned i = 0u; i < MAX_AIRS; i++)
		if (airs[i].name[0] == '\0')
			return &airs[i];
	for (unsigned i = 0u; i < MAX_AIRS; i++)
		if (is_empty(&airs[i]) && (room == NULL || airs[i].emptied < room->emptied))
			room = &airs[i];
	if (room != NULL)
		fprintf(stderr, "hull core: air %s: no machine is on it, and its room is wanted for air %s, %u airs "
		        "being the most: its path loss, its origin and its %u walls are forgotten\n", room->name, name,
		        MAX_AIRS, room->wall_count);
	return room;
}

static air *find_air(const char *name, int make)
{
	air *a;

	for (unsigned i = 0u; i < MAX_AIRS; i++)
		if (name[0] != '\0' && strcmp(airs[i].name, name) == 0)
			return &airs[i];
	if (!make || name[0] == '\0' || strlen(name) >= sizeof airs[0].name || (a = room_for(name)) == NULL)
		return NULL;
	memset(a, 0, sizeof *a);
	snprintf(a->name, sizeof a->name, "%s", name);
	a->exponent = 3.0;
	a->loss_db = 40.0;
	a->emptied = ++emptyings;
	return a;
}

static placed *find_placed(air *a, const char *machine)
{
	for (unsigned i = 0u; a != NULL && i < a->count; i++)
		if (strcmp(a->at[i].machine, machine) == 0)
			return &a->at[i];
	return NULL;
}

int hull_places_set(const char *name, const char *machine, double x, double y, double tx_dbm, char *why,
                    unsigned cap)
{
	HOLD_AIRS;
	air    *a = find_air(name, 1);
	placed *p;

	if (a == NULL) {
		snprintf(why, cap, NO_AIR, MAX_AIRS);
		return -1;
	}
	if ((p = find_placed(a, machine)) == NULL) {
		if (a->count == MAX_PLACED || strlen(machine) >= sizeof p->machine) {
			snprintf(why, cap, "%u machines placed on an air at most", MAX_PLACED);
			drop_unused(a);
			return -1;
		}
		p = &a->at[a->count++];
		memset(p, 0, sizeof *p);
		snprintf(p->machine, sizeof p->machine, "%s", machine);
	}
	p->x = p->to_x = x;
	p->y = p->to_y = y;
	p->from_ms = p->to_ms = 0;
	/* Placed, it stays there: what was left of a walk goes, its plan's
	 * too where it has not run yet. */
	p->leg_count = p->walk_count = 0u;
	p->tx_dbm = tx_dbm;
	return 0;
}

/* A 64-bit mix (splitmix64's), for draws that a seed makes again. */
static unsigned long long mix(unsigned long long z)
{
	z += 0x9e3779b97f4a7c15ull;
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
	return z ^ (z >> 31);
}

/* A standard normal draw from two of the mix's, Box and Muller's. */
static double normal(unsigned long long a, unsigned long long b)
{
	double u = ((double)(mix(a) >> 11) + 1.0) / 9007199254740993.0;
	double v = (double)(mix(b) >> 11) / 9007199254740992.0;

	return sqrt(-2.0 * log(u)) * cos(6.283185307179586 * v);
}

/* A name's hash, for the link's draw. */
static unsigned long long hash_name(const char *name)
{
	unsigned long long h = 1469598103934665603ull;

	for (; *name != '\0'; name++)
		h = (h ^ (unsigned char)*name) * 1099511628211ull;
	return h;
}

/* Where `p` is at `now`, going on to its next leg where one is done. */
static void next_leg(placed *p, long long now)
{
	while (p->leg_count != 0u && now >= p->to_ms) {
		long long arrived = p->to_ms;

		p->x = p->to_x;
		p->y = p->to_y;
		p->to_x = p->legs[0][0];
		p->to_y = p->legs[0][1];
		p->from_ms = arrived;
		p->to_ms = arrived + (long long)(p->legs[0][2] * 1000.0);
		memmove(p->legs, p->legs + 1, (p->leg_count - 1u) * sizeof p->legs[0]);
		p->leg_count--;
	}
}

static void where(const placed *p, long long now, double *x, double *y)
{
	double part;

	if (p->to_ms <= p->from_ms || now >= p->to_ms) {
		*x = p->to_x;
		*y = p->to_y;
		return;
	}
	part = now <= p->from_ms ? 0.0 : (double)(now - p->from_ms) / (double)(p->to_ms - p->from_ms);
	*x = p->x + (p->to_x - p->x) * part;
	*y = p->y + (p->to_y - p->y) * part;
}

/* hull_places_move, the lock held. */
static int walk(const char *name, const char *machine, const double *legs, unsigned count, long long now_ms,
                char *why, unsigned cap)
{
	placed *p = find_placed(find_air(name, 0), machine);
	double  here_x, here_y, x, y, seconds;

	if (count == 0u || count > MAX_LEGS + 1u) {
		snprintf(why, cap, "a move is 1 to %u legs, each X Y SECONDS", MAX_LEGS + 1u);
		return -1;
	}
	for (unsigned i = 0u; i < count; i++)
		if (legs[3 * i + 2] < 0.0 || legs[3 * i + 2] > 86400.0) {
			snprintf(why, cap, "a leg takes 0 to 86400 seconds");
			return -1;
		}
	x = legs[0];
	y = legs[1];
	seconds = legs[2];
	if (p == NULL) {
		snprintf(why, cap, "%.64s is not placed on air %.80s: `hull air %.80s place` it first", machine, name, name);
		return -1;
	}
	if (seconds < 0.0 || seconds > 86400.0) {
		snprintf(why, cap, "a move takes 0 to 86400 seconds");
		return -1;
	}
	next_leg(p, now_ms);
	where(p, now_ms, &here_x, &here_y);
	p->x = here_x;
	p->y = here_y;
	p->to_x = x;
	p->to_y = y;
	p->from_ms = now_ms;
	p->to_ms = now_ms + (long long)(seconds * 1000.0);
	p->leg_count = count - 1u;
	memcpy(p->legs, legs + 3, (count - 1u) * sizeof p->legs[0]);
	return 0;
}

int hull_places_move(const char *name, const char *machine, const double *legs, unsigned count, long long now_ms,
                     char *why, unsigned cap)
{
	HOLD_AIRS;

	return walk(name, machine, legs, count, now_ms, why, cap);
}

int hull_places_model(const char *name, double exponent, double loss_db, double shadow_db, double fading_db,
                      unsigned long long seed, char *why, unsigned cap)
{
	HOLD_AIRS;
	air *a = find_air(name, 1);

	if (a == NULL || exponent < 1.0 || exponent > 8.0 || loss_db < 0.0 || loss_db > 120.0 ||
	    shadow_db < 0.0 || shadow_db > 30.0 || fading_db < 0.0 || fading_db > 30.0) {
		if (a == NULL)
			snprintf(why, cap, NO_AIR, MAX_AIRS);
		else
			snprintf(why, cap, "a path loss's exponent is 1 to 8, its loss at a metre 0 to 120 dB, its "
			         "shadowing and fading 0 to 30 dB");
		drop_unused(a);
		return -1;
	}
	a->set_up = 1;
	a->exponent = exponent;
	a->loss_db = loss_db;
	a->shadow_db = shadow_db;
	a->fading_db = fading_db;
	a->seed = seed;
	a->state = mix(seed);
	for (unsigned i = 0u; i < a->count; i++)
		a->at[i].told[0] = '\0';   /* each told again */
	return 0;
}

void hull_places_forget(const char *machine)
{
	HOLD_AIRS;

	for (unsigned i = 0u; i < MAX_AIRS; i++)
		for (unsigned k = 0u; k < airs[i].count; k++)
			if (strcmp(airs[i].at[k].machine, machine) == 0) {
				memmove(&airs[i].at[k], &airs[i].at[k + 1], (airs[i].count - k - 1u) * sizeof airs[i].at[0]);
				airs[i].count--;
				for (unsigned j = 0u; j < airs[i].count; j++) {
					airs[i].at[j].told[0] = '\0';
					/* The indices moved: weighed again at the next step. */
					for (unsigned l = 0u; l < MAX_PLACED; l++)
						airs[i].at[j].heard[l].weighed = 0;
				}
				if (is_empty(&airs[i])) {
					airs[i].emptied = ++emptyings;
					drop_unused(&airs[i]);
				}
				break;
			}
}

/* Whether the path from a to b crosses the wall from c to d: they meet
 * strictly between a and b, anywhere from c to d inclusive; parallel, no. */
static int crosses(double ax, double ay, double bx, double by, const double *wall)
{
	double px = bx - ax, py = by - ay;
	double qx = wall[2] - wall[0], qy = wall[3] - wall[1];
	double denominator = px * qy - py * qx;
	double length = hypot(px, py) * hypot(qx, qy);
	double t, u;

	if (length < NEAR || fabs(denominator) <= 1e-12 * length)
		return 0;
	t = ((wall[0] - ax) * qy - (wall[1] - ay) * qx) / denominator;
	u = ((wall[0] - ax) * py - (wall[1] - ay) * px) / denominator;
	return t > 1e-9 && t < 1.0 - 1e-9 && u >= -1e-9 && u <= 1.0 + 1e-9;
}

static double walls_between(const air *a, double ax, double ay, double bx, double by)
{
	double db = 0.0;

	for (unsigned i = 0u; a != NULL && i < a->wall_count; i++)
		if (crosses(ax, ay, bx, by, a->walls[i]))
			db += a->walls[i][4];
	return db;
}

/* `r`'s link from `t` on `a` at `now`, with `fading` for its fading: the
 * distance between where each stands then, the path loss, the link's
 * shadowing and the walls its straight path crosses. */
static weighing weigh(const air *a, placed *r, placed *t, long long now, double fading)
{
	double rx, ry, tx, ty, d, loss, shadow = 0.0, walls;

	next_leg(r, now);
	next_leg(t, now);
	where(r, now, &rx, &ry);
	where(t, now, &tx, &ty);
	d = hypot(tx - rx, ty - ry);
	loss = a->loss_db + 10.0 * a->exponent * log10(d < 1.0 ? 1.0 : d);
	if (a->shadow_db > 0.0) {
		unsigned long long pair = hash_name(r->machine) ^ hash_name(t->machine);

		shadow = a->shadow_db * normal(a->seed ^ pair, a->seed ^ pair ^ 0x5bd1e995ull);
	}
	walls = walls_between(a, tx, ty, rx, ry);
	return (weighing){ d, loss, shadow, walls, fading, t->tx_dbm - loss + shadow - walls + fading, 1 };
}

/* What `r` hears from `t` on `a` at `now`: weighed, with a fresh draw of
 * fading where the air fades, and kept as `r`'s link from `t`. */
static double heard(air *a, placed *r, placed *t, long long now)
{
	double fading = 0.0;

	if (a->fading_db > 0.0) {
		a->state = mix(a->state);
		fading = a->fading_db * normal(a->state, a->state ^ 0x2545f4914f6cdd1dull);
	}
	r->heard[t - a->at] = weigh(a, r, t, now, fading);
	return r->heard[t - a->at].dbm;
}

/* A table worked out and not yet told, copied from under the lock. */
typedef struct {
	char air[sizeof airs[0].name];
	char machine[sizeof airs[0].at[0].machine];
	char table[sizeof airs[0].at[0].told];
	int  last;                /* the last try of one that could not be sent */
} untold;

/* What the `r`th machine of the `i`th air hears at `now_ms`, into `u` where
 * it is not what it was last told: 1 where it is to be told, 0 where not,
 * -1 past the air's last machine. `*moving` set where the next step may
 * find it changed. */
static int work_out(unsigned i, unsigned r, long long now_ms, untold *u, int *moving)
{
	HOLD_AIRS;
	air   *a = &airs[i];
	placed *p;
	size_t at = 0u;

	if (r >= a->count)
		return -1;
	p = &a->at[r];
	next_leg(p, now_ms);
	if (p->to_ms > now_ms || p->leg_count != 0u || a->fading_db > 0.0)
		*moving = 1;
	u->table[0] = '\0';
	for (unsigned t = 0u; t < a->count; t++) {
		double dbm;

		if (t == r)
			continue;
		/* The link's own, the same whichever way, and this step's. */
		dbm = heard(a, p, &a->at[t], now_ms);
		dbm = dbm < -127.0 ? -127.0 : dbm > 0.0 ? 0.0 : dbm;
		/* It fits, whatever the names: HULL_PLACES_TABLE. */
		at += (size_t)snprintf(u->table + at, sizeof u->table - at, "%s%s=%d", at != 0u ? " " : "",
		                       a->at[t].machine, (int)lround(dbm));
	}
	if (strcmp(u->table, p->told) == 0)
		return 0;
	memcpy(u->air, a->name, sizeof u->air);
	memcpy(u->machine, p->machine, sizeof u->machine);
	u->last = p->waiting && now_ms - p->waiting_since >= TELL_WAIT_MS;
	return 1;
}

/* `u` told, or not `sent`: untold then, and the steps kept going to try it
 * again, until the last try. 1 where it waits. */
static int was_told(const untold *u, int sent, long long now_ms)
{
	HOLD_AIRS;
	placed *p = find_placed(find_air(u->air, 0), u->machine);

	if (p == NULL)
		return 0;
	if (sent || u->last) {
		snprintf(p->told, sizeof p->told, "%s", u->table);
		p->waiting = 0;
		return 0;
	}
	if (!p->waiting)
		p->waiting_since = now_ms;
	p->waiting = 1;
	return 1;
}

long hull_places_step(long long now_ms, int (*tell)(const char *air, const char *rx, const char *signals, int last))
{
	int moving = 0;
	int waiting = 0;

	for (unsigned i = 0u; i < MAX_AIRS; i++) {
		untold u;
		int    changed;

		for (unsigned r = 0u; (changed = work_out(i, r, now_ms, &u, &moving)) >= 0; r++)
			if (changed)
				waiting |= was_told(&u, tell(u.air, u.machine, u.table, u.last) == 0, now_ms);
	}
	return moving || waiting ? STEP_MS : -1;
}

int hull_places_signal(const char *name, const char *tx, const char *rx, long long now_ms, double *dbm)
{
	HOLD_AIRS;
	air    *a = find_air(name, 0);
	placed *t = find_placed(a, tx);
	placed *r = find_placed(a, rx);

	if (t == NULL || r == NULL)
		return -1;
	*dbm = heard(a, r, t, now_ms);
	return 0;
}

int hull_places_where(const char *name, const char *machine, long long now_ms, double *x, double *y)
{
	HOLD_AIRS;
	placed *p = find_placed(find_air(name, 0), machine);

	if (p == NULL)
		return -1;
	next_leg(p, now_ms);
	where(p, now_ms, x, y);
	return 0;
}

int hull_places_retell_machine(const char *machine)
{
	HOLD_AIRS;
	int any = 0;

	for (unsigned i = 0u; i < MAX_AIRS; i++) {
		placed *p = find_placed(&airs[i], machine);

		if (p != NULL) {
			p->told[0] = '\0';
			any = 1;
		}
	}
	return any;
}

void hull_places_retell(const char *name)
{
	HOLD_AIRS;
	air *a = find_air(name, 0);

	for (unsigned i = 0u; a != NULL && i < a->count; i++)
		a->at[i].told[0] = '\0';
}

int hull_places_origin(const char *name, double lat, double lon, double alt, char *why, unsigned cap)
{
	HOLD_AIRS;
	air *a = find_air(name, 1);

	if (a == NULL || !(lat >= -89.0 && lat <= 89.0) || !(lon >= -180.0 && lon <= 180.0) ||
	    !(alt >= -1000.0 && alt <= 100000.0)) {
		if (a == NULL)
			snprintf(why, cap, NO_AIR, MAX_AIRS);
		else
			snprintf(why, cap, "an origin's latitude is -89 to 89, its longitude -180 to 180, its "
			         "altitude -1000 to 100000 metres");
		drop_unused(a);
		return -1;
	}
	a->set_up = 1;
	a->origin_lat = lat;
	a->origin_lon = lon;
	a->origin_alt = alt;
	return 0;
}

int hull_places_gnss(const char *name, const char *machine, long long now_ms, hull_gnss_fix *fix)
{
	HOLD_AIRS;
	air    *a = find_air(name, 0);
	placed *p = find_placed(a, machine);
	double  x, y, vx = 0.0, vy = 0.0;

	fix->fixed = 0;
	fix->speed = fix->course = 0.0;
	if (p == NULL)
		return -1;
	next_leg(p, now_ms);
	where(p, now_ms, &x, &y);
	/* On a leg, its steady speed; arrived, or still, none. */
	if (p->to_ms > p->from_ms && now_ms >= p->from_ms && now_ms < p->to_ms) {
		double seconds = (double)(p->to_ms - p->from_ms) / 1000.0;

		vx = (p->to_x - p->x) / seconds;
		vy = (p->to_y - p->y) / seconds;
	}
	hull_gnss_to_degrees(a->origin_lat, a->origin_lon, x, y, &fix->latitude, &fix->longitude);
	fix->altitude = a->origin_alt;
	fix->speed = hypot(vx, vy);
	if (fix->speed > 0.0) {
		fix->course = atan2(vx, vy) * 180.0 / 3.14159265358979323846;
		if (fix->course < 0.0)
			fix->course += 360.0;
	}
	fix->fixed = 1;
	return 0;
}

int hull_places_spot_of(const char *name, const char *machine, long long now_ms, hull_places_spot *spot)
{
	HOLD_AIRS;
	placed *p = find_placed(find_air(name, 0), machine);

	if (p == NULL)
		return -1;
	next_leg(p, now_ms);
	where(p, now_ms, &spot->x, &spot->y);
	spot->tx_dbm = p->tx_dbm;
	spot->to_x = p->to_x;
	spot->to_y = p->to_y;
	spot->left_s = p->to_ms > now_ms ? (double)(p->to_ms - now_ms) / 1000.0 : 0.0;
	spot->legs_after = p->leg_count;
	spot->walk_waiting = p->walk_count;
	return 0;
}

int hull_places_links(const char *name, const char *rx, long long now_ms, hull_places_link *links, unsigned cap)
{
	HOLD_AIRS;
	air    *a = find_air(name, 0);
	placed *r = find_placed(a, rx);
	int     n = 0;

	if (r == NULL)
		return -1;
	for (unsigned t = 0u; t < a->count && (unsigned)n < cap; t++) {
		weighing l;

		if (&a->at[t] == r || !r->heard[t].weighed)
			continue;
		/* Where both stand at `now_ms`, not where the last step found
		 * them up to STEP_MS before (more on a loaded host), so that a
		 * link agrees with the place said beside it; the fading is the
		 * step's draw, so that asking draws none. */
		l = weigh(a, r, &a->at[t], now_ms, r->heard[t].fading);
		links[n++] = (hull_places_link){ a->at[t].machine, l.distance, a->at[t].tx_dbm, l.loss, l.shadow,
		                                 l.walls, l.fading, l.dbm };
	}
	return n;
}

int hull_places_wall(const char *name, double x1, double y1, double x2, double y2, double db, char *why,
                     unsigned cap)
{
	HOLD_AIRS;
	air *a = find_air(name, 1);

	if (a == NULL) {
		snprintf(why, cap, NO_AIR, MAX_AIRS);
		return -1;
	}
	if (a->wall_count == MAX_WALLS) {
		snprintf(why, cap, "%u walls on an air at most", MAX_WALLS);
		return -1;
	}
	if (!(db >= 0.0 && db <= 100.0) || !isfinite(x1) || !isfinite(y1) || !isfinite(x2) || !isfinite(y2) ||
	    hypot(x2 - x1, y2 - y1) < 0.01) {
		drop_unused(a);
		snprintf(why, cap, "a wall is X1 Y1 X2 Y2 in metres, a centimetre long at least, and 0 to 100 dB");
		return -1;
	}
	a->walls[a->wall_count][0] = x1;
	a->walls[a->wall_count][1] = y1;
	a->walls[a->wall_count][2] = x2;
	a->walls[a->wall_count][3] = y2;
	a->walls[a->wall_count][4] = db;
	a->wall_count++;
	for (unsigned i = 0u; i < a->count; i++)
		a->at[i].told[0] = '\0';   /* each told again */
	return 0;
}

void hull_places_walls_clear(const char *name)
{
	HOLD_AIRS;
	air *a = find_air(name, 0);

	if (a == NULL)
		return;
	a->wall_count = 0u;
	drop_unused(a);
	for (unsigned i = 0u; i < a->count; i++)
		a->at[i].told[0] = '\0';
}

unsigned hull_places_walls(const char *name, double (*walls)[5], unsigned cap)
{
	HOLD_AIRS;
	air *a = find_air(name, 0);

	if (a == NULL)
		return 0u;
	for (unsigned i = 0u; i < a->wall_count && i < cap; i++)
		memcpy(walls[i], a->walls[i], sizeof walls[i]);
	return a->wall_count;
}

double hull_places_walls_between(const char *name, double ax, double ay, double bx, double by)
{
	HOLD_AIRS;

	return walls_between(find_air(name, 0), ax, ay, bx, by);
}

int hull_places_walk_later(const char *name, const char *machine, const double *legs, unsigned count, char *why,
                           unsigned cap)
{
	HOLD_AIRS;
	placed *p = find_placed(find_air(name, 0), machine);

	if (p == NULL) {
		snprintf(why, cap, "%.64s is not placed on air %.80s", machine, name);
		return -1;
	}
	if (count == 0u || count > MAX_LEGS + 1u) {
		snprintf(why, cap, "a walk is 1 to %u legs", MAX_LEGS + 1u);
		return -1;
	}
	for (unsigned i = 0u; i < count; i++)
		if (!(legs[3 * i + 2] >= 0.0 && legs[3 * i + 2] <= 86400.0)) {
			snprintf(why, cap, "a leg takes 0 to 86400 seconds");
			return -1;
		}
	memcpy(p->walk, legs, count * sizeof p->walk[0]);
	p->walk_count = count;
	return 0;
}

int hull_places_begin(const char *machine, long long now_ms)
{
	HOLD_AIRS;
	int  begun = 0;
	char why[160];

	for (unsigned i = 0u; i < MAX_AIRS; i++) {
		placed *p = find_placed(&airs[i], machine);

		if (p == NULL || p->walk_count == 0u)
			continue;
		if (walk(airs[i].name, machine, &p->walk[0][0], p->walk_count, now_ms, why, sizeof why) == 0)
			begun++;
		p->walk_count = 0u;
	}
	return begun;
}
