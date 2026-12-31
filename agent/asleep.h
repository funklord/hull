/*
 * asleep.h -- a phone's CPU asleep for a while, `hull exec ID -- asleep
 * SECONDS` (project.md section 5.4): the agent's program run in the phone,
 * as root, by engine/android.c.
 */
#ifndef HULL_AGENT_ASLEEP_H
#define HULL_AGENT_ASLEEP_H

/* SECONDS, 1 to 86400, with the emulator's own wake lock let go, so that
 * Android puts the CPU to sleep as it would a phone's, and the lock taken
 * again after. Says "asleep N of T s, sleeps: K"; the program's status,
 * 0 where it slept at all. */
int hull_asleep(const char *seconds);

#endif
