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

/* It ended, `why` in a word or two; 0 is no run. */
void hull_runs_end(long long run, int code, int signal, const char *why);

/* Each as `(run ...)`, the newest first, as many as a message holds. */
void hull_runs_write(hull_msg *m);

#endif
