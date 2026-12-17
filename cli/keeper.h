/*
 * keeper.h -- `hull keeper`, which a host's boot starts for a user in a
 * cgroup given to them, and which starts their core there when a command
 * needs one (project.md section 4.10). A command's own cgroup is its
 * login's and root's: nothing of the user's moves from it to one they own,
 * so a core with limits to give has to be born there.
 */
#ifndef HULL_CLI_KEEPER_H
#define HULL_CLI_KEEPER_H

/* Asks this user's keeper for a core, with this process's environment and
 * `log` as HULL_CORE_LOG: 1 where it starts one, 0 where there is none or
 * it will not, and the caller starts its own. */
int hull_keeper_ask(const char *log);

/* Whether one answers, for hull doctor. */
int hull_keeper_there(void);

/* `hull keeper DIR`: listens at DIR/keeper.sock, until told to stop. Its
 * own cgroup is DIR's user's, `/keeper` below the one its cores go into. */
int hull_keeper_run(const char *dir);

#endif
