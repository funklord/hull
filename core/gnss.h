/*
 * gnss.h -- a GNSS receiver's NMEA 0183 for a machine placed on an air
 * (project.md section 8.2, Airs: a GNSS receiver). A place is metres on
 * the air's plane, x east and y north of the air's origin; what a
 * receiver there says is that place as latitude and longitude, its leg's
 * speed and course over ground, and the host's UTC.
 */
#ifndef HULL_CORE_GNSS_H
#define HULL_CORE_GNSS_H

#include <stddef.h>

typedef struct {
	int       fixed;         /* placed: a fix; not, status V and no position */
	double    latitude;      /* degrees, north positive */
	double    longitude;     /* degrees, east positive */
	double    altitude;      /* metres above mean sea level */
	double    speed;         /* metres a second over ground */
	double    course;        /* degrees true, 0 to 360 */
	long long utc_ms;        /* milliseconds since 1970, UTC */
} hull_gnss_fix;

/* The latitude and longitude of the point `x` metres east and `y` north of
 * `origin_lat`, `origin_lon`, on WGS 84's ellipsoid in the plane tangent
 * at the origin: a degree of latitude 110.574 km at the equator and
 * 111.694 km at the poles, of longitude 111.320 km times cos(latitude). */
void hull_gnss_to_degrees(double origin_lat, double origin_lon, double x, double y, double *lat, double *lon);

/* Whether the second `utc_ms` is in is to be said, `*said` the one said
 * last, 0 for none, and `*wait_ms` until the next begins. The host's UTC
 * alone decides: woken by another clock, a loop comes up to a millisecond
 * before the second it waited for, and would say the last one again. A
 * clock set back a second or less is waited for; further, it is followed. */
int hull_gnss_second(long long utc_ms, long long *said, long long *wait_ms);

/* $GPRMC, $GPGGA, $GPGSA and $GPGSV for `fix`, each with its checksum and
 * CR LF, into `out`: the length, or 0 where `cap` is too small. */
size_t hull_gnss_sentences(const hull_gnss_fix *fix, char *out, size_t cap);

/* `body`, the text between $ and *, as a sentence: $BODY*CS CR LF. The
 * length, or 0 where `cap` is too small. */
size_t hull_gnss_sentence(const char *body, char *out, size_t cap);

#endif
