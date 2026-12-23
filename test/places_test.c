/*
 * places_test.c -- core/places.c's tables: what a placed machine hears by
 * the distance and the path loss, a walk's legs, shadowing the same both
 * ways and made again by its seed, fading that varies, and a machine gone.
 */
#include "places.h"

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
	printf("places: %u cases, %u failed\n", cases, failures);
	return failures == 0u ? 0 : 1;
}
