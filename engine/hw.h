/*
 * hw.h -- a pool's members, read from pools.conf (project.md section 4.12),
 * for the hw engine, the core's admission and `hull board`.
 */

#ifndef HULL_HW_H
#define HULL_HW_H

typedef struct hull_board {
	char     name[64];
	char     address[128];
	char     login[64];
	char     power[512];     /* a command, given on, off or cycle */
	char     console[512];   /* a command whose output is the machine's log */
	char     health[512];    /* a command that is 0 for a board fit to lease */
	char     deploy[512];    /* a command in place of tar over ssh, given SOURCE and TREE */
	char     root[512];      /* where a tree lands on it */
	unsigned port;
	unsigned wait;           /* seconds its sshd has to answer after power on */
} hull_board;

#define HULL_POOL_MEMBERS 64u

/* What a member is: a named place for a software machine, a board, or a
 * host a run is sent to whole, as -H sends it. */
enum { HULL_SLOT = 0, HULL_BOARD = 1, HULL_HOST = 2 };

/* An entry of a pool's (members ...): a board, a (slot ...), or a place on
 * a (host ...), one each of its (capacity N), named NAME.1 to NAME.N where
 * N is more than 1. What a machine is stays its spec's. */
typedef struct hull_member {
	char name[64];
	int  kind;      /* HULL_SLOT, HULL_BOARD or HULL_HOST */
	char address[128];  /* a host's: ssh://[USER@]HOST[:PORT][/DIR], or "local" for this one */
	int  priority;  /* the higher fills first; 0 where it says none */
	int  by_name;   /* (by_name true): given only to what names it, and last in the list */
	int  broken;    /* a board marked broken */
	char arch[72];  /* a board's (arch ...), what machines it runs; "" for any */
} hull_member;

typedef struct hull_pool {
	long long   capacity;  /* (capacity N), unnamed slots at priority 0; or 0 */
	unsigned    memory_mib;  /* (memory "16G"), what its machines may declare in all; or 0 */
	unsigned    cpus;        /* (cpus N), the same; or 0 */
	unsigned    spare_mib;   /* (spare "16G"), what the host keeps available past a run's memory; or 0 */
	int         guaranteed;  /* (guaranteed true): its runs ask (guaranteed (cpus N)), and wait for them */
	char        broker[1100];  /* (broker "URL"): it is that broker's to give, or "" */
	unsigned    count;
	hull_member members[HULL_POOL_MEMBERS];  /* in the order they fill */
	char        wrong[200];                  /* what the file says that cannot be, or "" */
} hull_pool;

/* A size, "16G", "512M", "1024K" or bytes: mebibytes, or 0 where it is not one. */
unsigned hull_size_mib(const char *text);

/* pools.conf is this file, for a broker, whose is its directory's. */
void hull_pool_config(const char *path);

/* Where pools.conf is, into `path`, or NULL where nothing says. */
const char *hull_pool_path(char *path, size_t cap);

/* Each broker pools.conf names, once: how many, up to `cap`. */
unsigned hull_pool_brokers(char (*urls)[1100], unsigned cap);

/* The pool `name` of pools.conf: 0, or -1 where it does not name it. */
int hull_pool_read(const char *name, hull_pool *pool);

/* The members of `pool`, at most `cap`: their count, or -1 where it has none. */
int hull_hw_boards(const char *pool, hull_board *boards, unsigned cap);

/* Whether `name` is marked broken, out of its pool until fixed. */
int hull_hw_broken(const char *name);

/* The mark taken off: 0, or -1 where there was none. */
int hull_hw_fix(const char *name);

/* `name` marked broken, for `why`. */
void hull_hw_mark(const char *name, const char *why);

#endif
