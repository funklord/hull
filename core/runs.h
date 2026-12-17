/*
 * runs.h -- the record of each machine run: what it was, who asked, when,
 * and how it ended (project.md section 4.10, #runs). A machine's slot is
 * the next run's of its name; its record stays, the newest 500, in memory
 * and beside the core's socket, so that the core after this one has them.
 */
#ifndef HULL_RUNS_H
#define HULL_RUNS_H

#include "wire.h"

/* Records are kept in `dir`/runs and those there are read; before any
 * other call. */
void hull_runs_open(const char *dir);

/* A run begun, of the machine `machine` of `plan` -- its command and its
 * labels are kept from it -- or of one taken back, both NULL. What names
 * it to hull_runs_end(), never 0. */
long long hull_runs_begin(const char *id, const char *engine, const char *class_name,
                          const hull_sexpr_doc *plan, const hull_sexpr_form *machine, long asker);

/* What it has used so far: CPU in microseconds, bytes of memory now, and
 * bytes of its scratch now, of `disk_of`, 0 without one; the highest of
 * the two is kept. */
void hull_runs_usage(long long run, long long cpu, long long memory, long long disk, long long disk_of);

/* A run that waits in the line of `pool`, as hull_runs_write() writes one,
 * since `since` seconds of 1970: no record of it yet. */
void hull_runs_waiting(hull_msg *m, const char *id, const char *pool, const hull_sexpr_doc *plan,
                       const hull_sexpr_form *machine, long asker, long long since);

/* It ended, `why` in a word or two; 0 is no run. */
void hull_runs_end(long long run, int code, int signal, const char *why);

/* Each as `(run ...)`, the newest first, as many as a message holds. */
void hull_runs_write(hull_msg *m);

#endif
