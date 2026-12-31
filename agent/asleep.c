/*
 * asleep.c -- see asleep.h. An emulated phone's CPU never sleeps, since the
 * emulator's image holds a wake lock of the kernel's for good, so what an
 * app's timers and connections do while one does cannot be seen. Here that
 * lock is let go for a while. What ends it is a timer on the clock that
 * runs on in the sleep and wakes the machine, CLOCK_BOOTTIME_ALARM, and the
 * epoll it is waited for with keeps the machine awake from the timer's end
 * until the lock is taken again.
 */
#define _GNU_SOURCE /* O_CLOEXEC, CLOCK_BOOTTIME_ALARM */

#include "asleep.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#define LOCK "emulator_wake_lock"

static double at(clockid_t clock)
{
	struct timespec now = { 0, 0 };

	clock_gettime(clock, &now);
	return (double)now.tv_sec + (double)now.tv_nsec / 1e9;
}

/* 0, or -1 with errno set. */
static int put(const char *path, const char *text)
{
	int     file = open(path, O_WRONLY | O_CLOEXEC);
	ssize_t wrote;
	int     why;

	if (file < 0)
		return -1;
	wrote = write(file, text, strlen(text));
	why   = errno;
	close(file);
	errno = why;
	return wrote < 0 ? -1 : 0;
}

/* What the kernel says of its sleeps since it booted, by the name of one of
 * its files, "" where it says nothing. */
static void told(const char *name, char *text, int room)
{
	char  path[96];
	FILE *file;

	text[0] = '\0';
	snprintf(path, sizeof path, "/sys/power/suspend_stats/%s", name);
	if ((file = fopen(path, "re")) == NULL)
		return;
	if (fgets(text, room, file) == NULL)
		text[0] = '\0';
	fclose(file);
	text[strcspn(text, "\n")] = '\0';
}

/* How often it has gone to sleep, "success", or tried and not, "fail". */
static long times(const char *name)
{
	char text[32];

	told(name, text, sizeof text);
	return strtol(text, NULL, 10);
}

int hull_asleep(const char *seconds)
{
	char              *end;
	long               wanted = strtol(seconds, &end, 10);
	struct itimerspec  when = { .it_value = { .tv_sec = wanted } };
	struct epoll_event event = { .events = EPOLLIN | EPOLLWAKEUP };
	int                timer;
	int                waiting;
	int                got;
	long               before = times("success");
	long               failed = times("fail");
	double             real;
	double             awake;
	double             slept;

	if (*seconds == '\0' || *end != '\0' || wanted < 1 || wanted > 86400) {
		fprintf(stderr, "asleep: %s is not a number of seconds from 1 to 86400\n", seconds);
		return 2;
	}
	timer   = timerfd_create(CLOCK_BOOTTIME_ALARM, TFD_CLOEXEC);
	waiting = epoll_create1(EPOLL_CLOEXEC);
	if (timer < 0 || waiting < 0 || epoll_ctl(waiting, EPOLL_CTL_ADD, timer, &event) != 0 ||
	    timerfd_settime(timer, 0, &when, NULL) != 0) {
		fprintf(stderr, "asleep: no timer that would wake the phone after %ld s: %s\n", wanted, strerror(errno));
		return 1;
	}
	real  = at(CLOCK_BOOTTIME);
	awake = at(CLOCK_MONOTONIC);
	if (put("/sys/power/wake_unlock", LOCK) != 0) {
		fprintf(stderr, "asleep: the emulator's wake lock, %s, could not be let go: %s\n", LOCK, strerror(errno));
		return 1;
	}
	do {
		got = epoll_wait(waiting, &event, 1, -1);
	} while (got < 0 && errno == EINTR);
	/* Before the timer is closed, whose event keeps the phone awake. */
	if (put("/sys/power/wake_lock", LOCK) != 0)
		fprintf(stderr, "asleep: the emulator's wake lock, %s, could not be taken again: %s\n", LOCK,
		        strerror(errno));
	real  = at(CLOCK_BOOTTIME) - real;
	slept = real - (at(CLOCK_MONOTONIC) - awake);
	close(waiting);
	close(timer);
	/* The kernel counts a sleep once everything runs again, this too. */
	nanosleep(&(struct timespec){ .tv_nsec = 300000000L }, NULL);
	printf("asleep %.0f of %.0f s, sleeps: %ld\n", slept < 0.5 ? 0.0 : slept, real, times("success") - before);
	if ((failed = times("fail") - failed) > 0) {
		char step[64];
		char device[96];

		told("last_failed_step", step, sizeof step);
		told("last_failed_dev", device, sizeof device);
		printf("tries that failed: %ld, the last by %s %s\n", failed, step, device);
	}
	return slept < 0.5 ? 1 : 0;
}
