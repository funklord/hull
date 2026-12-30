/*
 * places_test.c -- core/places.c's tables: what a placed machine hears by
 * the distance and the path loss, a walk's legs, shadowing the same both
 * ways and made again by its seed, fading that varies, and a machine gone;
 * and a GNSS receiver's NMEA from its place: checksums, degrees at a known
 * origin and offset, speed in knots and course from the leg, and no fix
 * where it is not placed; and a table that could not be sent tried again
 * at each step, and given up after 30 s.
 */
#include "places.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned cases;
static unsigned failures;

#define FAIL(...) (failures++, printf("FAIL: "), printf(__VA_ARGS__), printf("\n"))

static char heard[8][HULL_PLACES_TABLE];
static char hearer[8][64];
static unsigned told;
static char refused[64];     /* a machine whose tables are not sent, as before its port is there */
static unsigned refusals;
static int last_seen;        /* a try was the last */

static int tell(const char *air, const char *rx, const char *signals, int last)
{
	(void)air;
	if (strcmp(rx, refused) == 0) {
		refusals++;
		last_seen |= last;
		return -1;
	}
	if (told < 8u) {
		snprintf(hearer[told], sizeof hearer[told], "%s", rx);
		snprintf(heard[told], sizeof heard[told], "%s", signals);
	}
	told++;
	return 0;
}

/* What `rx` was last told in the step just taken, or "". */
static const char *table_of(const char *rx)
{
	for (unsigned i = 0u; i < told && i < 8u; i++)
		if (strcmp(hearer[i], rx) == 0)
			return heard[i];
	return "";
}

static void step(long long now)
{
	told = 0u;
	(void)hull_places_step(now, tell);
}

/* Each sentence of `text` checked against its checksum: how many, or -1
 * where one is wrong or ill-formed. */
static int sentences_valid(const char *text)
{
	int count = 0;

	while (*text != '\0') {
		const char *star = strchr(text, '*');
		unsigned    sum = 0u, said;

		if (*text != '$' || star == NULL || sscanf(star + 1, "%2X", &said) != 1 || strncmp(star + 3, "\r\n", 2u) != 0)
			return -1;
		for (const char *c = text + 1; c < star; c++)
			sum ^= (unsigned char)*c;
		if (sum != said)
			return -1;
		count++;
		text = star + 5;
	}
	return count;
}

/* The sentence of `text` beginning `$NAME,`, its fields into `out`, the
 * checksum cut: out, or NULL where there is none. */
static char *sentence_of(const char *text, const char *name, char *out, size_t cap)
{
	const char *at = strstr(text, name);
	const char *star = at != NULL ? strchr(at, '*') : NULL;

	if (star == NULL || (size_t)(star - at) >= cap)
		return NULL;
	memcpy(out, at, (size_t)(star - at));
	out[star - at] = '\0';
	return out;
}

/* A loop that sleeps by one clock and stamps by another, `ahead_us` apart,
 * as core.c's does, over 200 s, woken up to a millisecond late: each second
 * of the stamping one said once. */
static void gnss_seconds(long long ahead_us)
{
	long long said = 0, last = 0, due_ms = 0, late_us = 0, wait_ms;
	unsigned  again = 0u, missed = 0u;

	for (long long us = 0; us < 200000000; us += 250) {
		long long utc_ms = (1767052800000000ll + us + ahead_us) / 1000;

		if (us < due_ms * 1000 + late_us)
			continue;
		late_us = (late_us + 370) % 1000;
		if (hull_gnss_second(utc_ms, &said, &wait_ms)) {
			again += last != 0 && utc_ms / 1000 == last;
			missed += last != 0 && utc_ms / 1000 > last + 1;
			last = utc_ms / 1000;
		}
		due_ms = us / 1000 + wait_ms;
	}
	cases++;
	if (again != 0u || missed != 0u)
		FAIL("clocks %lld us apart: %u seconds were said twice, %u not at all", ahead_us, again, missed);
}

static void gnss_cases(void)
{
	char          text[1024];
	char          rmc[200], gga[200];
	char          why[200];
	double        lat, lon;
	hull_gnss_fix fix;

	/* The well-known GGA of NMEA's descriptions, *47. */
	cases++;
	hull_gnss_sentence("GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,", text, sizeof text);
	if (strcmp(text, "$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*47\r\n") != 0)
		FAIL("a GGA's checksum: %s", text);
	/* WGS 84 at the equator: a degree of latitude 110574.3 m, of longitude
	 * 111319.5 m; at 60 degrees north a km east is 0.0179211 degrees, about
	 * cos(60) of the equator's, the ellipsoid's 0.25% more. */
	hull_gnss_to_degrees(0.0, 0.0, 0.0, 1000.0, &lat, &lon);
	cases++;
	if (fabs(lat - 0.00904369) > 1e-8 || fabs(lon) > 1e-12)
		FAIL("a km north of 0 0 is %.9f %.9f, not 0.009043695 0", lat, lon);
	hull_gnss_to_degrees(0.0, 0.0, 111319.49, 0.0, &lat, &lon);
	cases++;
	if (fabs(lat) > 1e-12 || fabs(lon - 1.0) > 1e-7)
		FAIL("111319.49 m east of 0 0 is %.9f %.9f, not 0 1", lat, lon);
	hull_gnss_to_degrees(60.0, 10.0, 1000.0, 0.0, &lat, &lon);
	cases++;
	if (fabs(lat - 60.0) > 1e-12 || fabs(lon - 10.0179211) > 1e-7)
		FAIL("a km east of 60 10 is %.9f %.9f, not 60 10.0179211", lat, lon);

	/* Placed 100 m east and 200 m north of Stockholm's 59.3293 18.0686,
	 * 59.3310953 18.0703567: 5919.86572 N 01804.22140 E. */
	hull_places_origin("g", 59.3293, 18.0686, 28.0, why, sizeof why);
	hull_places_set("g", "rx", 100.0, 200.0, 20.0, why, sizeof why);
	cases++;
	if (hull_places_gnss("g", "rx", 1000, &fix) != 0 || !fix.fixed || fix.speed != 0.0)
		FAIL("a placed, still receiver had no fix, or a speed of %g", fix.speed);
	fix.utc_ms = 1766491205000ll;     /* 2025-12-23 12:00:05 */
	cases++;
	if (hull_gnss_sentences(&fix, text, sizeof text) == 0u || sentences_valid(text) != 5)
		FAIL("RMC, GGA, GSA and two GSV were not said, each with its checksum: %s", text);
	cases++;
	if (sentence_of(text, "$GPRMC,", rmc, sizeof rmc) == NULL ||
	    strcmp(rmc, "$GPRMC,120005.00,A,5919.86572,N,01804.22140,E,0.00,,231225,,,A") != 0)
		FAIL("the still receiver's RMC: %s", rmc);
	cases++;
	if (sentence_of(text, "$GPGGA,", gga, sizeof gga) == NULL ||
	    strcmp(gga, "$GPGGA,120005.00,5919.86572,N,01804.22140,E,1,08,0.9,28.0,M,0.0,M,,") != 0)
		FAIL("the still receiver's GGA: %s", gga);

	/* Walking north 60 m in 10 s, 6 m/s, 11.66 knots, course 0; then east,
	 * then south-west at 45 degrees. */
	{
		const double legs[] = { 100.0, 260.0, 10.0, 160.0, 260.0, 20.0, 120.0, 220.0, 10.0 };

		hull_places_move("g", "rx", legs, 3u, 1000, why, sizeof why);
	}
	hull_places_gnss("g", "rx", 6000, &fix);
	fix.utc_ms = 1766491205000ll;
	hull_gnss_sentences(&fix, text, sizeof text);
	cases++;
	if (sentence_of(text, "$GPRMC,", rmc, sizeof rmc) == NULL || strstr(rmc, ",11.66,0.0,231225,") == NULL)
		FAIL("walking north at 6 m/s, the RMC: %s", rmc);
	hull_gnss_to_degrees(59.3293, 18.0686, 100.0, 230.0, &lat, &lon);
	cases++;
	if (fabs(fix.latitude - lat) > 1e-9 || fabs(fix.longitude - lon) > 1e-9)
		FAIL("halfway north the fix is %.7f %.7f, not %.7f %.7f", fix.latitude, fix.longitude, lat, lon);
	hull_places_gnss("g", "rx", 16000, &fix);
	cases++;
	if (fabs(fix.speed - 3.0) > 1e-9 || fabs(fix.course - 90.0) > 1e-9)
		FAIL("walking east 60 m in 20 s: %g m/s, course %g", fix.speed, fix.course);
	hull_places_gnss("g", "rx", 36000, &fix);
	cases++;
	if (fabs(fix.speed - sqrt(3200.0) / 10.0) > 1e-9 || fabs(fix.course - 225.0) > 1e-9)
		FAIL("walking south-west: %g m/s, course %g", fix.speed, fix.course);
	hull_places_gnss("g", "rx", 60000, &fix);
	cases++;
	if (!fix.fixed || fix.speed != 0.0)
		FAIL("arrived, the receiver moves at %g m/s", fix.speed);

	/* Not placed: status V, no position, quality 0. */
	cases++;
	if (hull_places_gnss("g", "nobody", 1000, &fix) == 0 || fix.fixed)
		FAIL("an unplaced receiver had a fix");
	fix.utc_ms = 1766491205000ll;
	hull_gnss_sentences(&fix, text, sizeof text);
	cases++;
	if (sentences_valid(text) != 4 || sentence_of(text, "$GPRMC,", rmc, sizeof rmc) == NULL ||
	    strcmp(rmc, "$GPRMC,120005.00,V,,,,,,,231225,,,N") != 0 ||
	    sentence_of(text, "$GPGGA,", gga, sizeof gga) == NULL || strncmp(gga, "$GPGGA,120005.00,,,,,0,", 23u) != 0)
		FAIL("an unplaced receiver said: %s", text);
	/* South and west: hemispheres, and minutes rounding to 60 carried. */
	fix.fixed = 1;
	fix.latitude = -33.8688;
	fix.longitude = -70.9999999999;
	fix.speed = 0.0;
	hull_gnss_sentences(&fix, text, sizeof text);
	cases++;
	if (sentence_of(text, "$GPRMC,", rmc, sizeof rmc) == NULL || strstr(rmc, ",A,3352.12800,S,07100.00000,W,") == NULL)
		FAIL("south and west: %s", rmc);
	cases++;
	if (hull_places_origin("g", 95.0, 0.0, 0.0, why, sizeof why) == 0)
		FAIL("an origin at 95 degrees north was taken");
}

int main(void)
{
	char why[200];
	long next;

	/* 5 m at 20 dBm, 40 dB at a metre and 30 log10(5): -41; 55 m: -72. */
	hull_places_set("a", "ap1", 0.0, 0.0, 20.0, why, sizeof why);
	hull_places_set("a", "ap2", 60.0, 0.0, 20.0, why, sizeof why);
	hull_places_set("a", "sta", 5.0, 0.0, 20.0, why, sizeof why);
	step(0);
	cases++;
	if (strcmp(table_of("sta"), "ap1=-41 ap2=-72") != 0)
		FAIL("the station 5 m from ap1 and 55 m from ap2 heard \"%s\"", table_of("sta"));
	cases++;
	if (strstr(table_of("ap1"), "sta=-41") == NULL)
		FAIL("ap1 did not hear the station as it is heard: \"%s\"", table_of("ap1"));
	/* Nothing changed, nothing told; still, no step wanted. */
	told = 0u;
	next = hull_places_step(10, tell);
	cases++;
	if (told != 0u || next != -1)
		FAIL("a still air was told %u tables again, or wants a step in %ld", told, next);

	/* Two legs: to 55 in 10 s, then back to 30 in 5 s. */
	{
		const double legs[] = { 55.0, 0.0, 10.0, 30.0, 0.0, 5.0 };

		cases++;
		if (hull_places_move("a", "sta", legs, 2u, 1000, why, sizeof why) != 0)
			FAIL("a move of two legs was refused: %s", why);
	}
	step(6000);                       /* half the first leg: 30 m */
	cases++;
	if (strcmp(table_of("sta"), "ap1=-64 ap2=-64") != 0)
		FAIL("halfway, at 30 m from each, the station heard \"%s\"", table_of("sta"));
	step(11000);                      /* the first leg's end: 55 m */
	cases++;
	if (strcmp(table_of("sta"), "ap1=-72 ap2=-41") != 0)
		FAIL("at the first leg's end the station heard \"%s\"", table_of("sta"));
	step(16000);                      /* the second's: back at 30 m */
	cases++;
	if (strcmp(table_of("sta"), "ap1=-64 ap2=-64") != 0)
		FAIL("at the second leg's end the station heard \"%s\"", table_of("sta"));

	/* Shadowing: each link off the model by its own draw, the same both
	 * ways, the same again with the same seed. */
	hull_places_model("a", 3.0, 40.0, 6.0, 0.0, 7ull, why, sizeof why);
	step(20000);
	{
		int sta_ap1 = 0, ap1_sta = 0, again = 0;
		const char *at;

		at = strstr(table_of("sta"), "ap1=");
		sta_ap1 = at != NULL ? atoi(at + 4) : 0;
		at = strstr(table_of("ap1"), "sta=");
		ap1_sta = at != NULL ? atoi(at + 4) : 0;
		cases++;
		if (sta_ap1 == 0 || sta_ap1 != ap1_sta || sta_ap1 == -64)
			FAIL("shadowed, the link was %d one way and %d the other (-64 unshadowed)", sta_ap1, ap1_sta);
		hull_places_model("a", 3.0, 40.0, 6.0, 0.0, 7ull, why, sizeof why);
		step(21000);
		at = strstr(table_of("sta"), "ap1=");
		again = at != NULL ? atoi(at + 4) : 0;
		cases++;
		if (again != sta_ap1)
			FAIL("the same seed gave %d, and %d before", again, sta_ap1);
	}

	/* Fading: each step another draw, so the tables keep changing, and a
	 * step is wanted while it fades. */
	hull_places_model("a", 3.0, 40.0, 0.0, 4.0, 9ull, why, sizeof why);
	{
		char first[2048];
		int  differed = 0;

		step(30000);
		snprintf(first, sizeof first, "%s", table_of("sta"));
		for (int k = 1; k < 10; k++) {
			step(30000 + 200 * k);
			if (told != 0u && strcmp(table_of("sta"), first) != 0)
				differed = 1;
		}
		told = 0u;
		next = hull_places_step(33000, tell);
		cases++;
		if (!differed || next <= 0)
			FAIL("a fading air's tables did not change over ten steps, or it wanted no step (%ld)", next);
	}

	/* A machine gone: the others told again without it. */
	hull_places_model("a", 3.0, 40.0, 0.0, 0.0, 1ull, why, sizeof why);
	hull_places_forget("ap2");
	step(40000);
	cases++;
	if (strstr(table_of("sta"), "ap2") != NULL || strstr(table_of("sta"), "ap1=") == NULL)
		FAIL("with ap2 gone the station heard \"%s\"", table_of("sta"));
	/* Where a machine stands, for a record; and a record's beginning tells
	 * every table again though none changed. */
	{
		double x = -1.0, y = -1.0;

		cases++;
		if (hull_places_where("a", "sta", 40000, &x, &y) != 0 || hull_places_where("a", "ap2", 40000, &x, &y) == 0 ||
		    hull_places_where("nowhere", "sta", 40000, &x, &y) == 0)
			FAIL("where answered wrongly: a placed machine, one gone, an air there is not");
		step(40200);
		cases++;
		if (told != 0u)
			FAIL("with nothing changed, %u tables were told", told);
		hull_places_retell("a");
		step(40400);
		cases++;
		if (strstr(table_of("sta"), "ap1=") == NULL || strstr(table_of("ap1"), "sta=") == NULL)
			FAIL("told again, the station heard \"%s\" and ap1 \"%s\"", table_of("sta"), table_of("ap1"));
		/* A machine placed as it was made, then running: its own table
		 * told again, and nobody else's; an unplaced one says so. */
		hull_places_retell_machine("sta");
		step(40600);
		cases++;
		if (told != 1u || strcmp(hearer[0], "sta") != 0)
			FAIL("as the station ran, %u tables were told, the first %s's", told, told != 0u ? hearer[0] : "nobody");
		cases++;
		if (hull_places_retell_machine("nobody") != 0 || hull_places_retell_machine("ap1") != 1)
			FAIL("retelling said a machine unplaced was placed, or one placed was not");
	}
	/* A table that could not be sent -- its machine's port on the air not
	 * there yet -- stays untold, and the steps go on to try it again on a
	 * still air, where nothing else would step them. */
	{
		long next;

		snprintf(refused, sizeof refused, "sta");
		hull_places_retell("a");
		told = 0u;
		next = hull_places_step(41000, tell);
		cases++;
		if (refusals != 1u || told != 1u || next <= 0)
			FAIL("a refused table: tried %u times, %u others told, next step in %ld (want 1, 1, > 0)", refusals,
			     told, next);
		told = 0u;
		next = hull_places_step(41200, tell);
		cases++;
		if (refusals != 2u || told != 0u || next <= 0)
			FAIL("a refused table was not tried again at the next step: %u tries, %u told, next %ld", refusals,
			     told, next);
		refused[0] = '\0';
		told = 0u;
		next = hull_places_step(41400, tell);
		cases++;
		if (told != 1u || strcmp(hearer[0], "sta") != 0 || strstr(heard[0], "ap1=") == NULL || next != -1)
			FAIL("once its port was there the table was not sent (%u told), or steps went on (%ld)", told, next);
		/* Never sent: tried for 30 s, the last try said so, then given up
		 * and no more steps wanted for it. */
		snprintf(refused, sizeof refused, "sta");
		refusals = 0u;
		last_seen = 0;
		hull_places_retell("a");
		for (long long t = 50000; t <= 80000; t += 200)
			next = hull_places_step(t, tell);
		cases++;
		if (!last_seen || next != -1)
			FAIL("a table never sent was not given up after 30 s: last try %d, next step %ld", last_seen, next);
		refusals = 0u;
		next = hull_places_step(80200, tell);
		cases++;
		if (refusals != 0u || next != -1)
			FAIL("a table given up was tried again (%u) or steps went on (%ld)", refusals, next);
		refused[0] = '\0';
	}
	/* What is refused. */
	{
		const double bad[] = { 1.0, 2.0, -3.0 };

		cases++;
		if (hull_places_move("a", "nobody", bad, 1u, 0, why, sizeof why) == 0 ||
		    hull_places_move("a", "sta", bad, 1u, 0, why, sizeof why) == 0 ||
		    hull_places_model("a", 0.5, 40.0, 0.0, 0.0, 1ull, why, sizeof why) == 0)
			FAIL("a move of an unplaced machine, a leg of negative time, or an exponent of 0.5 was taken");
	}
	gnss_cases();
	gnss_seconds(0);
	gnss_seconds(400);
	gnss_seconds(999900);
	{
		long long said = 1000, wait_ms;

		cases++;
		if (hull_gnss_second(999900, &said, &wait_ms) || wait_ms != 100)
			FAIL("a clock set back within the last second said it again");
		cases++;
		if (!hull_gnss_second(500000, &said, &wait_ms) || said != 500)
			FAIL("a clock set back by minutes was not followed");
	}
	/* Walls: a 10 m link, -50 dBm in the open (20 - 40 - 30), less each
	 * wall its straight path crosses. */
	{
		hull_places_link links[4];
		int              n;

		hull_places_set("w", "wap", 0.0, 0.0, 20.0, why, sizeof why);
		hull_places_set("w", "wsta", 10.0, 0.0, 20.0, why, sizeof why);
		step(50000);
		cases++;
		if (strcmp(table_of("wsta"), "wap=-50") != 0)
			FAIL("10 m in the open the station heard \"%s\"", table_of("wsta"));
		/* One wall across the path, 10 dB: -60, both ways. */
		cases++;
		if (hull_places_wall("w", 5.0, -5.0, 5.0, 5.0, 10.0, why, sizeof why) != 0)
			FAIL("a wall was refused: %s", why);
		step(50200);
		cases++;
		if (strcmp(table_of("wsta"), "wap=-60") != 0 || strcmp(table_of("wap"), "wsta=-60") != 0)
			FAIL("across a 10 dB wall the station heard \"%s\" and the AP \"%s\"", table_of("wsta"),
			     table_of("wap"));
		/* Its parts: the loss, the wall, no shadow or fading. */
		n = hull_places_links("w", "wsta", 50200, links, 4u);
		cases++;
		if (n != 1 || strcmp(links[0].tx, "wap") != 0 || links[0].distance_m != 10.0 ||
		    links[0].loss_db != 70.0 || links[0].walls_db != 10.0 || links[0].shadow_db != 0.0 ||
		    links[0].fading_db != 0.0 || links[0].dbm != -60.0 || links[0].tx_dbm != 20.0)
			FAIL("the link's parts were %d: %s d=%g loss=%g walls=%g shadow=%g fading=%g dbm=%g", n,
			     n > 0 ? links[0].tx : "", n > 0 ? links[0].distance_m : 0.0, n > 0 ? links[0].loss_db : 0.0,
			     n > 0 ? links[0].walls_db : 0.0, n > 0 ? links[0].shadow_db : 0.0,
			     n > 0 ? links[0].fading_db : 0.0, n > 0 ? links[0].dbm : 0.0);
		/* A second, 6 dB: -66. */
		hull_places_wall("w", 7.0, -1.0, 7.0, 1.0, 6.0, why, sizeof why);
		step(50400);
		cases++;
		if (strcmp(table_of("wsta"), "wap=-66") != 0)
			FAIL("across two walls, 10 and 6 dB, the station heard \"%s\"", table_of("wsta"));
		cases++;
		if (hull_places_walls("w", NULL, 0u) != 2u)
			FAIL("the air said it had %u walls, not 2", hull_places_walls("w", NULL, 0u));
		/* Parallel, beside the path or along it: not crossed. */
		hull_places_walls_clear("w");
		hull_places_wall("w", 0.0, 1.0, 10.0, 1.0, 10.0, why, sizeof why);
		hull_places_wall("w", 2.0, 0.0, 8.0, 0.0, 10.0, why, sizeof why);
		step(50600);
		cases++;
		if (strcmp(table_of("wsta"), "wap=-50") != 0)
			FAIL("with walls beside and along the path the station heard \"%s\"", table_of("wsta"));
		/* The ends: a wall ending on the path is crossed; one ending short
		 * of it is not; a machine standing on a wall's line is on its near
		 * side; a wall beyond the station is not between them. */
		hull_places_walls_clear("w");
		hull_places_wall("w", 0.0, 9.0, 1.0, 9.0, 1.0, why, sizeof why);  /* somewhere else */
		cases++;
		if (hull_places_walls_between("w", 0.0, 0.0, 10.0, 0.0) != 0.0)
			FAIL("a wall far off took %g dB", hull_places_walls_between("w", 0.0, 0.0, 10.0, 0.0));
		hull_places_walls_clear("w");
		hull_places_wall("w", 5.0, 0.0, 5.0, 5.0, 10.0, why, sizeof why);
		cases++;
		if (hull_places_walls_between("w", 0.0, 0.0, 10.0, 0.0) != 10.0 ||
		    hull_places_walls_between("w", 10.0, 0.0, 0.0, 0.0) != 10.0)
			FAIL("a wall ending on the path was not crossed both ways");
		hull_places_walls_clear("w");
		hull_places_wall("w", 5.0, 0.1, 5.0, 5.0, 10.0, why, sizeof why);
		cases++;
		if (hull_places_walls_between("w", 0.0, 0.0, 10.0, 0.0) != 0.0)
			FAIL("a wall ending short of the path was crossed");
		hull_places_walls_clear("w");
		hull_places_wall("w", 5.0, -5.0, 5.0, 5.0, 10.0, why, sizeof why);
		cases++;
		if (hull_places_walls_between("w", 0.0, 0.0, 5.0, 0.0) != 0.0 ||
		    hull_places_walls_between("w", 5.0, 0.0, 0.0, 0.0) != 0.0 ||
		    hull_places_walls_between("w", 6.0, 0.0, 9.0, 0.0) != 0.0)
			FAIL("a machine on the wall's line, or both beyond it, were behind it");
		/* A station walking past the end of a wall: behind it, then not. */
		hull_places_walls_clear("w");
		hull_places_wall("w", 5.0, -5.0, 5.0, 5.0, 10.0, why, sizeof why);
		{
			const double legs[] = { 10.0, 20.0, 20.0 };

			hull_places_move("w", "wsta", legs, 1u, 51000, why, sizeof why);
		}
		step(51000);
		cases++;
		if (strcmp(table_of("wsta"), "wap=-60") != 0)
			FAIL("setting off behind the wall the station heard \"%s\"", table_of("wsta"));
		/* At (10, 5) at 56 s, the path to (0, 0) meets x = 5 at y 2.5,
		 * behind the wall still; at (10, 11) at 62 s at y 5.5, past its
		 * end: 14.9 m in the open, -55. */
		step(56000);
		cases++;
		if (strcmp(table_of("wsta"), "wap=-61") != 0)
			FAIL("at (10, 5), behind the wall, the station heard \"%s\"", table_of("wsta"));
		step(62000);
		cases++;
		if (strcmp(table_of("wsta"), "wap=-55") != 0)
			FAIL("past the wall's end at (10, 11) the station heard \"%s\"", table_of("wsta"));
		/* What is refused. */
		cases++;
		if (hull_places_wall("w", 0.0, 0.0, 0.0, 0.0, 10.0, why, sizeof why) == 0 ||
		    hull_places_wall("w", 0.0, 0.0, 1.0, 0.0, 101.0, why, sizeof why) == 0 ||
		    hull_places_wall("w", 0.0, 0.0, 1.0, 0.0, -1.0, why, sizeof why) == 0)
			FAIL("a wall of no length, or of 101 or -1 dB, was taken");
		cases++;
		if (hull_places_links("w", "nobody", 0, links, 4u) != -1)
			FAIL("an unplaced machine had links");
	}
	/* A link asked between steps is weighed where both stand then, as its
	 * place is said: the station stepping from (55, 0) to (55, 4) in 2 s
	 * behind a 20 dB wall at x = 57.5 from the AP at (60, 0), its last
	 * step at 1.8 s, 3.6 m north (6.2 m off), asked at 2 s, arrived: 6.4
	 * m, 64.2 dB of loss, -64.2 dBm, both ways, as `hull air NAME where`
	 * says beside `place sta 55.0 4.0` (air_test.sh, behind the wall). */
	{
		const double     legs[] = { 55.0, 4.0, 2.0 };
		hull_places_link links[4], back[4];
		int              n, m;

		hull_places_set("s", "sap", 60.0, 0.0, 20.0, why, sizeof why);
		hull_places_set("s", "ssta", 55.0, 0.0, 20.0, why, sizeof why);
		hull_places_wall("s", 57.5, 1.0, 57.5, 10.0, 20.0, why, sizeof why);
		hull_places_move("s", "ssta", legs, 1u, 90000, why, sizeof why);
		step(91800);
		n = hull_places_links("s", "ssta", 92000, links, 4u);
		m = hull_places_links("s", "sap", 92000, back, 4u);
		cases++;
		if (n != 1 || m != 1 || fabs(links[0].distance_m - sqrt(41.0)) > 1e-9 ||
		    fabs(back[0].distance_m - sqrt(41.0)) > 1e-9 || links[0].walls_db != 20.0 ||
		    fabs(links[0].dbm - (20.0 - 40.0 - 30.0 * log10(sqrt(41.0)) - 20.0)) > 1e-9 ||
		    fabs(back[0].dbm - links[0].dbm) > 1e-9)
			FAIL("arrived at (55, 4) a step after the last, the link was %d %d: d=%g and %g walls=%g dbm=%g",
			     n, m, n > 0 ? links[0].distance_m : 0.0, m > 0 ? back[0].distance_m : 0.0,
			     n > 0 ? links[0].walls_db : 0.0, n > 0 ? links[0].dbm : 0.0);
	}
	/* A walk from the plan: waiting until the machine runs, then begun. */
	{
		const double     legs[] = { 20.0, 0.0, 10.0, 20.0, 10.0, 5.0 };
		hull_places_spot spot;

		hull_places_set("v", "vsta", 0.0, 0.0, 20.0, why, sizeof why);
		cases++;
		if (hull_places_walk_later("v", "vsta", legs, 2u, why, sizeof why) != 0 ||
		    hull_places_spot_of("v", "vsta", 60000, &spot) != 0 || spot.walk_waiting != 2u ||
		    spot.left_s != 0.0 || spot.x != 0.0)
			FAIL("a walk waiting was refused or already under way: %s", why);
		cases++;
		if (hull_places_begin("vsta", 60000) != 1 || hull_places_begin("vsta", 60000) != 0)
			FAIL("the walk did not begin once as the machine ran");
		cases++;
		if (hull_places_spot_of("v", "vsta", 65000, &spot) != 0 || spot.x != 10.0 || spot.to_x != 20.0 ||
		    spot.left_s != 5.0 || spot.legs_after != 1u || spot.walk_waiting != 0u)
			FAIL("halfway along its first leg it was at %g, to %g in %g s, %u legs after", spot.x, spot.to_x,
			     spot.left_s, spot.legs_after);
		cases++;
		if (hull_places_spot_of("v", "vsta", 80000, &spot) != 0 || spot.x != 20.0 || spot.y != 10.0 ||
		    spot.left_s != 0.0)
			FAIL("at its walk's end it was at %g %g", spot.x, spot.y);
		{
			double many[3 * 18] = { 0.0 };

			cases++;
			if (hull_places_walk_later("v", "vsta", many, 18u, why, sizeof why) == 0 ||
			    hull_places_walk_later("v", "nobody", legs, 1u, why, sizeof why) == 0)
				FAIL("a walk of 18 legs, or of a machine unplaced, was taken");
		}
	}
	/* Placed in the middle of a walk, or before a plan's walk began: it
	 * stays where it was put, the legs left gone. */
	{
		const double     legs[] = { 10.0, 0.0, 10.0, 100.0, 0.0, 10.0 };
		hull_places_spot spot;

		hull_places_set("w", "wsta", 0.0, 0.0, 20.0, why, sizeof why);
		(void)hull_places_move("w", "wsta", legs, 2u, 100000, why, sizeof why);
		hull_places_set("w", "wsta", 5.0, 5.0, 20.0, why, sizeof why);
		cases++;
		if (hull_places_spot_of("w", "wsta", 130000, &spot) != 0 || spot.x != 5.0 || spot.y != 5.0 ||
		    spot.legs_after != 0u)
			FAIL("placed at 5 5 mid-walk, it stands at %g %g, %u legs after", spot.x, spot.y, spot.legs_after);
		(void)hull_places_walk_later("w", "wsta", legs, 2u, why, sizeof why);
		hull_places_set("w", "wsta", 7.0, 7.0, 20.0, why, sizeof why);
		cases++;
		if (hull_places_begin("wsta", 130000) != 0 || hull_places_where("w", "wsta", 150000, &spot.x, &spot.y) != 0 ||
		    spot.x != 7.0 || spot.y != 7.0)
			FAIL("placed at 7 7 before its plan's walk, it walked to %g %g", spot.x, spot.y);
		hull_places_forget("wsta");
	}
	/* An air full of machines with names as long as they come: each is told
	 * of all the others, the last placed too. */
	{
		char     name[64];
		unsigned most = 0u;

		for (unsigned i = 0u; i < HULL_PLACES_MACHINES; i++) {
			snprintf(name, sizeof name, "station-%02u-%052u", i, i);
			if (hull_places_set("full", name, 100000.0 + (double)i, 0.0, 20.0, why, sizeof why) != 0)
				FAIL("machine %u of a full air refused: %s", i, why);
		}
		cases++;
		if (hull_places_set("full", "one-more", 0.0, 0.0, 20.0, why, sizeof why) == 0)
			FAIL("a machine past the most an air holds was taken");
		step(200000);
		for (const char *at = heard[0]; (at = strchr(at, '=')) != NULL; at++)
			most++;
		cases++;
		if (told != HULL_PLACES_MACHINES || most != HULL_PLACES_MACHINES - 1u || strstr(heard[0], name) == NULL)
			FAIL("%u machines were told, the first of %u others in %zu bytes", told, most, strlen(heard[0]));
		for (unsigned i = 0u; i < HULL_PLACES_MACHINES; i++) {
			snprintf(name, sizeof name, "station-%02u-%052u", i, i);
			hull_places_forget(name);
		}
	}
	/* An air is its machines': forty one after another, a machine each,
	 * then sixteen at once, all an air's entries, and no seventeenth. */
	{
		char name[32];
		char machine[32];
		int  refused_at = -1;

		for (int i = 0; i < 40 && refused_at < 0; i++) {
			snprintf(name, sizeof name, "one-%d", i);
			if (hull_places_set(name, "guest", 0.0, 0.0, 20.0, why, sizeof why) != 0)
				refused_at = i;
			hull_places_forget("guest");
		}
		cases++;
		if (refused_at >= 0)
			FAIL("air %d, the machines of those before gone, was refused: %s", refused_at, why);
		/* The airs the cases above left machines on go. */
		{
			static const char *const left[] = { "ap1", "ap2", "sta", "rx", "sap", "ssta", "wap", "wsta", "vsta" };

			for (unsigned i = 0u; i < sizeof left / sizeof left[0]; i++)
				hull_places_forget(left[i]);
		}
		/* One set up by hand keeps its walls while nobody is on it. */
		cases++;
		if (hull_places_wall("walled", 0.0, 0.0, 1.0, 0.0, 10.0, why, sizeof why) != 0 ||
		    hull_places_set("walled", "guest", 0.0, 0.0, 20.0, why, sizeof why) != 0 ||
		    (hull_places_forget("guest"), hull_places_walls("walled", NULL, 0u)) != 1u)
			FAIL("an air's wall went with its last machine");
		for (int i = 0; i < 16; i++) {
			snprintf(name, sizeof name, "all-%d", i);
			snprintf(machine, sizeof machine, "guest-%d", i);
			cases++;
			if (hull_places_set(name, machine, 0.0, 0.0, 20.0, why, sizeof why) != 0)
				FAIL("air %d of 16 at once was refused: %s", i, why);
		}
		cases++;
		if (hull_places_walls("walled", NULL, 0u) != 0u)
			FAIL("an empty air kept its walls though its room was wanted");
		cases++;
		if (hull_places_set("all-16", "guest", 0.0, 0.0, 20.0, why, sizeof why) == 0 ||
		    strstr(why, "16 airs at most") == NULL)
			FAIL("a seventeenth air with a machine on each was taken, or refused by: %s", why);
		for (int i = 0; i < 16; i++) {
			snprintf(machine, sizeof machine, "guest-%d", i);
			hull_places_forget(machine);
		}
	}
	printf("places: %u cases, %u failed\n", cases, failures);
	return failures == 0u ? 0 : 1;
}
