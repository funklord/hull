/*
 * places_test.c -- core/places.c's tables: what a placed machine hears by
 * the distance and the path loss, a walk's legs, shadowing the same both
 * ways and made again by its seed, fading that varies, and a machine gone;
 * and a GNSS receiver's NMEA from its place: checksums, degrees at a known
 * origin and offset, speed in knots and course from the leg, and no fix
 * where it is not placed.
 */
#include "places.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned cases;
static unsigned failures;

#define FAIL(...) (failures++, printf("FAIL: "), printf(__VA_ARGS__), printf("\n"))

static char heard[8][2048];
static char hearer[8][64];
static unsigned told;

static void tell(const char *air, const char *rx, const char *signals)
{
	(void)air;
	if (told < 8u) {
		snprintf(hearer[told], sizeof hearer[told], "%s", rx);
		snprintf(heard[told], sizeof heard[told], "%s", signals);
	}
	told++;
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
	printf("places: %u cases, %u failed\n", cases, failures);
	return failures == 0u ? 0 : 1;
}
