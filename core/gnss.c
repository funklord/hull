/*
 * gnss.c -- a GNSS receiver's NMEA 0183 (gnss.h).
 *
 * What a receiver of NMEA 0183 2.3 says once a second: RMC, the fix, speed
 * and course; GGA, the fix's quality and altitude; GSA, the satellites it
 * uses; GSV, those it sees. The sky is fixed -- eight satellites at set
 * elevations and azimuths, 40 dB-Hz each, HDOP 0.9 -- since nothing a
 * test reads depends on it; the place, the speed, the course and the time
 * are the point.
 */
#define _POSIX_C_SOURCE 200809L

#include "gnss.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define WGS84_A  6378137.0
#define WGS84_F  (1.0 / 298.257223563)
#define PI       3.14159265358979323846
#define KNOTS    (3600.0 / 1852.0)   /* a metre a second, in knots */

static const struct {
	int prn, elevation, azimuth;
} sky[] = {
	{ 2, 62, 45 }, { 5, 48, 120 }, { 9, 35, 200 }, { 12, 71, 300 },
	{ 15, 22, 80 }, { 18, 40, 250 }, { 21, 15, 160 }, { 25, 55, 340 },
};
#define SKY_COUNT (sizeof sky / sizeof sky[0])

void hull_gnss_to_degrees(double origin_lat, double origin_lon, double x, double y, double *lat, double *lon)
{
	double e2 = WGS84_F * (2.0 - WGS84_F);
	double mid = origin_lat;

	/* The radii at the middle of the way, found again once, so that a walk
	 * of kilometres north is not measured by the origin's alone. */
	for (int pass = 0; pass < 2; pass++) {
		double s = sin(mid * PI / 180.0);
		double w = 1.0 - e2 * s * s;
		double meridian = WGS84_A * (1.0 - e2) / (w * sqrt(w));
		double normal = WGS84_A / sqrt(w);

		*lat = origin_lat + y / meridian * 180.0 / PI;
		*lon = origin_lon + x / (normal * cos(mid * PI / 180.0)) * 180.0 / PI;
		mid = (origin_lat + *lat) / 2.0;
	}
	if (*lon > 180.0)
		*lon -= 360.0;
	else if (*lon < -180.0)
		*lon += 360.0;
}

size_t hull_gnss_sentence(const char *body, char *out, size_t cap)
{
	unsigned sum = 0u;
	int      n;

	for (const char *c = body; *c != '\0'; c++)
		sum ^= (unsigned char)*c;
	n = snprintf(out, cap, "$%s*%02X\r\n", body, sum);
	return n < 0 || (size_t)n >= cap ? 0u : (size_t)n;
}

/* Degrees as NMEA's DDMM.MMMMM, or DDDMM.MMMMM with `width` 3, and the
 * hemisphere: five places of a minute, 2 cm. */
static void angle(double degrees, int width, char positive, char negative, char *out, size_t cap)
{
	long long whole = llround(fabs(degrees) * 60.0 * 100000.0);
	long long d = whole / (60ll * 100000ll);
	long long rest = whole % (60ll * 100000ll);

	snprintf(out, cap, "%0*lld%02lld.%05lld,%c", width, d, rest / 100000ll, rest % 100000ll,
	         degrees < 0.0 ? negative : positive);
}

int hull_gnss_second(long long utc_ms, long long *said, long long *wait_ms)
{
	long long second = utc_ms / 1000ll;

	*wait_ms = 1000ll - utc_ms % 1000ll;
	if (second <= *said && second >= *said - 1ll)
		return 0;
	*said = second;
	return 1;
}

size_t hull_gnss_sentences(const hull_gnss_fix *fix, char *out, size_t cap)
{
	char      body[256];
	char      lat[32], lon[32], course[24] = "";
	char      when[48], date[40];
	time_t    seconds = (time_t)(fix->utc_ms / 1000);
	struct tm utc;
	size_t    at = 0u, n;

	gmtime_r(&seconds, &utc);
	snprintf(when, sizeof when, "%02d%02d%02d.%02d", utc.tm_hour, utc.tm_min, utc.tm_sec,
	         (int)(fix->utc_ms % 1000) / 10);
	snprintf(date, sizeof date, "%02d%02d%02d", utc.tm_mday, utc.tm_mon + 1, utc.tm_year % 100);
	if (fix->fixed) {
		angle(fix->latitude, 2, 'N', 'S', lat, sizeof lat);
		angle(fix->longitude, 3, 'E', 'W', lon, sizeof lon);
		/* A course only while it moves, as a receiver standing still has none. */
		if (fix->speed > 0.0)
			snprintf(course, sizeof course, "%.1f", fix->course);
		snprintf(body, sizeof body, "GPRMC,%s,A,%s,%s,%.2f,%s,%s,,,A", when, lat, lon, fix->speed * KNOTS, course,
		         date);
	} else
		snprintf(body, sizeof body, "GPRMC,%s,V,,,,,,,%s,,,N", when, date);
	if ((n = hull_gnss_sentence(body, out + at, cap - at)) == 0u)
		return 0u;
	at += n;
	if (fix->fixed)
		snprintf(body, sizeof body, "GPGGA,%s,%s,%s,1,%02u,0.9,%.1f,M,0.0,M,,", when, lat, lon,
		         (unsigned)SKY_COUNT, fix->altitude);
	else
		snprintf(body, sizeof body, "GPGGA,%s,,,,,0,00,99.99,,,,,,", when);
	if ((n = hull_gnss_sentence(body, out + at, cap - at)) == 0u)
		return 0u;
	at += n;
	if (fix->fixed) {
		size_t b = (size_t)snprintf(body, sizeof body, "GPGSA,A,3");

		for (unsigned i = 0u; i < 12u; i++)
			b += i < SKY_COUNT ? (size_t)snprintf(body + b, sizeof body - b, ",%02d", sky[i].prn)
			                   : (size_t)snprintf(body + b, sizeof body - b, ",");
		snprintf(body + b, sizeof body - b, ",1.6,0.9,1.3");
	} else
		snprintf(body, sizeof body, "GPGSA,A,1,,,,,,,,,,,,,99.99,99.99,99.99");
	if ((n = hull_gnss_sentence(body, out + at, cap - at)) == 0u)
		return 0u;
	at += n;
	if (!fix->fixed) {
		if ((n = hull_gnss_sentence("GPGSV,1,1,00", out + at, cap - at)) == 0u)
			return 0u;
		return at + n;
	}
	for (unsigned page = 0u; page * 4u < SKY_COUNT; page++) {
		unsigned pages = ((unsigned)SKY_COUNT + 3u) / 4u;
		size_t   b = (size_t)snprintf(body, sizeof body, "GPGSV,%u,%u,%02u", pages, page + 1u, (unsigned)SKY_COUNT);

		for (unsigned i = page * 4u; i < page * 4u + 4u && i < SKY_COUNT; i++)
			b += (size_t)snprintf(body + b, sizeof body - b, ",%02d,%02d,%03d,40", sky[i].prn, sky[i].elevation,
			                      sky[i].azimuth);
		if ((n = hull_gnss_sentence(body, out + at, cap - at)) == 0u)
			return 0u;
		at += n;
	}
	return at;
}
