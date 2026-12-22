/*
 * chroot.c -- the reference engine: a dir source run in place, rootless
 * (project.md sections 5.0 and 4.8).
 *
 * A machine is cloned into new user, mount, UTS and PID namespaces, with
 * the invoking user mapped to root, its directory bound onto itself and
 * chrooted into, or under (mutable overlay) layered beneath a tmpfs and
 * the overlay chrooted into. The first process is a small init, PID 1: it forks the
 * workload as PID 2, forwards it signals, reaps whatever is orphaned to
 * it, and reports the workload's wait status to the engine through a
 * pipe. PID 1 ignores a signal it has no handler for, so the workload
 * cannot be PID 1 itself, or stop's SIGTERM would do nothing; and a
 * SIGKILL to the init ends the whole namespace, so nothing the workload
 * started outlives the machine. That is enough for the fields declared
 * below and no more: there is no network namespace, so a port is the
 * host's own.
 *
 * A volume's host side is cloned with open_tree() before the chroot and
 * attached with move_mount() after it, so its guest path is resolved
 * inside the machine. Mounted before the chroot, a symlink in the rootfs
 * would be followed on the host, and the volume land wherever it led.
 *
 * The workload's output reaches the core through the init, which holds
 * the workload's pipes and relays what they carry, and the workload's
 * end, over a socket pair to the engine: a frame each, `kind fd length`
 * and the bytes. One thread per machine reads them into on_data
 * (hull_engine.h, rule 3) and reports on_exit. Under (on_disconnect keep)
 * that is what lets the machine outlive the core: the init has no
 * parent-death signal, holds the workload's last bytes while no core
 * reads them, and listens on init.sock in the machine's directory for the
 * core that takes the machine back (adopt()). Every engine-owned
 * allocation is the machine handle's, freed by destroy().
 */

#define _GNU_SOURCE

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <glob.h>
#include <pwd.h>
#include <fcntl.h>
#include <arpa/inet.h>
#include <linux/magic.h>
#include <linux/netlink.h>
#include <linux/if_tun.h>
#include <net/if.h>
#include <net/route.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <sys/sysmacros.h>
#include <sys/statvfs.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "access.h"
#include "user.h"
#include "hostnet.h"
#include "nic.h"
#include "rootmode.h"
#include "tree.h"
#include "storefs.h"
#include "builtin.h"
#include "usage.h"
#include "stack.h"
#include "idmap.h"
#include "ip6.h"
#include "sshd.h"

#define MAX_ARGS    256u
#define MAX_ENV     256u
#define MAX_VOLUMES 64u
#define MAX_SEGMENTS 8u
#define MAX_PORTS    64u
/* What pasta gives a machine under NAT, as passt gives a vm (engine/qemu.c):
 * its address, the gateway, and the host's resolver through DNS_ADDRESS. */
#define GUEST_ADDRESS   "10.0.2.15"
#define GATEWAY_ADDRESS "10.0.2.2"
#define DNS_ADDRESS     "10.0.2.3"
#define HELD_LIMIT  (256u * 1024u)  /* output an init holds for no core */
/* How long an init may take to reach its workload: the core waits for it
 * on its own thread, every frontend with it, so a hang is bounded rather
 * than for ever. A large tree's owners given on a loaded host are the
 * slow part, well inside it. */
#ifndef START_LIMIT_MS
#define START_LIMIT_MS 600000
/* Reads of the init's cgroup, 10 ms apart, for its scope to take it. */
#define LIMITS_TRIES 500
#endif
/* (ssh true)'s sshd port: a high one, since the chroot user is unprivileged
 * on the shared host net and cannot bind 22; the machine's 127.107 address
 * makes it unique per machine (section 8.1). */
#define HULL_SSH_PORT 2222

/* A frame from the init: data on fd 1 or 2, or the workload's end, whose
 * wait status is the four bytes after. */
typedef struct frame {
	uint8_t  kind;    /* 'd' data, 'x' the end */
	uint8_t  fd;
	uint8_t  unused[2];
	uint32_t length;
} frame;

#define MAX_TMPFS 16u
#define MAX_LIMITS 32u

struct hull_machine {
	hull_core       *core;       /* what create() was given, for the callbacks */
	char            *root;       /* the dir source, without "dir:"; a composefs one's staging */
	char            *composefs;  /* a stored tree's image, served by FUSE (storefs.h), or NULL */
	char             cfs_store[4096];  /* its store, and its manifest's hex; or a pack */
	char             cfs_hex[65];
	int              cfs_pack;   /* a pack: source, its tree served from the pack itself */
	char             lookup[4200];  /* where /etc/passwd and /etc/group are read for (user ...) */
	char            *workdir;
	char            *user;     /* (user ...), or NULL for the machine's root */
	char             shm_options[64];  /* /dev/shm's mount options */
	char            *limit[MAX_LIMITS];   /* (ulimits ...) */
	unsigned         limit_count;
	char            *sysctl[MAX_LIMITS];  /* (sysctls ...) */
	unsigned         sysctl_count;
	int              stop_signal;  /* what a stop sends first */
	char            *tmpfs[MAX_TMPFS];  /* (tmpfs ...), each a path in the machine */
	char             tmpfs_options[MAX_TMPFS][48];
	unsigned         tmpfs_count;
	char            *scratch[HULL_MAX_SCRATCH];  /* (scratch ...)'s places, one tmpfs's */
	unsigned         scratch_count;
	char             scratch_size[24];
	unsigned long long processes;  /* (processes N), or 0 */
	unsigned         cpu_weight;   /* (cpu_weight N), or 0 */
	unsigned         guaranteed_cpus;   /* (guaranteed (cpus N)), or 0 */
	unsigned long long guaranteed_memory; /* (guaranteed (memory SIZE)), or 0 */
	char             guaranteed_root[72]; /* root mode's hash, hull-root making the partition */
	char            *hostname;   /* or NULL */
	char            *init;       /* (init PATH): the image's init, PID 1 once handed to */
	char             binfmt[400]; /* a foreign arch's binfmt_misc registration, or "" */
	char            *argv[MAX_ARGS + 1u];
	char            *envp[MAX_ENV + 1u];
	int              readonly_root;
	int              verity;     /* (security (verity true)): a stored tree's files checked as read */
	int              overlay;    /* (mutable overlay), and the root not read-only */
	int              many;       /* the user's subordinate range mapped, not one uid */
	int              no_new_privs;
	char            *volume_host[MAX_VOLUMES];
	char            *volume_guest[MAX_VOLUMES];
	int              volume_readonly[MAX_VOLUMES];
	hull_stack       volume_stack[MAX_VOLUMES];  /* a volume of (layers ...), or count 0 */
	unsigned         volume_count;
	int              staged;     /* a volume is a stack, staged in the machine's directory */
	char            *secrets;    /* the core's directory of them, or NULL */
	char            *ssh_dir;    /* (ssh true): the core's directory of ssh material, or NULL */
	int              ssh;        /* (ssh true): supervise the image's sshd on the machine's address */
	char            *export;     /* (export PATH): the tree's tar, once the workload ends */
	char            *owners;     /* (owners PATH): owners to give back, before the workload */
	char            *layer_path[MAX_VOLUMES];  /* (layers ...): read-only, each above the last */
	unsigned         layer_count;
	char            *upper;      /* (upper PATH): the overlay's writes, kept, the user's */
	char            *upper_work; /* overlayfs's work directory, beside it, hidden */
	unsigned         env_count;  /* envp's, while secrets are added to it */

	pid_t            pid;        /* the machine's init */
	int              conn;       /* the init's frames, or -1 */
	int              keep;       /* (on_disconnect keep) */
	int              takes_input; /* (stdin true) */
	int              input[2];   /* (stdin true): the workload's, read and write ends; -1 */
	int              no_network; /* (network none): a namespace with only lo */
	int              nat;        /* no (network ...): its own namespace, pasta's NAT out */
	int              bridge;     /* (network bridge): a veth on a host bridge, its core root */
	int              bridge_own; /* on HULL_BRIDGE, hull addressing it, not (bridge NAME) */
	char             bridge_name[16];
	char             bridge_address[16];  /* its address on HULL_BRIDGE, or "" */
	int              bridge_relay;  /* asking hull0's DNS relay, the host's resolvers loopback */
	char             bridge_root[72];  /* root mode's hash, hull-root putting it on the bridge */
	char             devices_root[72]; /* root mode's hash, hull-root giving (devices (root ...)) */
	char             devices_dir[128]; /* where hull-root made their nodes, or "" */
	char             cgroup[4200];     /* the image's init's own cgroup, made below the core's, or "" */
	unsigned         cpus;       /* (cpus N): N CPUs' time a second, by its scope, or 0 */
	unsigned long long memory;   /* (memory SIZE): its scope's ceiling in bytes, or 0 */
	unsigned long long card_mib; /* (graphics_card (memory SIZE)): its lease's, in MiB, or 0 */
	int              card;       /* the init's connection to dirigent, which leases the card, or -1 */
	char             card_directory[1024]; /* the machine file's, by which dirigent knows the project, or "" */
	hull_device      device[HULL_MAX_DEVICES];  /* (devices ...), found on the host at start */
	unsigned         device_count;
	unsigned         port_count; /* (ports ...), forwarded by pasta on the address */
	int              port_udp[MAX_PORTS];
	unsigned         port_host[MAX_PORTS];
	unsigned         port_guest[MAX_PORTS];
	char            *segment[MAX_SEGMENTS];     /* Appendix D's, by name */
	int              segment_fd[MAX_SEGMENTS];  /* their ports, until the init has them */
	unsigned         segment_count;
	char             address_text[64];          /* the plan's, for each NIC's MAC */
	char             segment_address[MAX_SEGMENTS][16];  /* hull's on it, or "" (Appendix D) */
	unsigned         segment_prefix[MAX_SEGMENTS];
	char             segment_address6[MAX_SEGMENTS][46]; /* its IPv6 one, or "" */
	unsigned         segment_prefix6[MAX_SEGMENTS];
	int              segment_gateway[MAX_SEGMENTS];      /* its .1 the way out */
	char            *hosts;      /* the /etc/hosts its addressed segments give it, or NULL */
	int              hosts_own;  /* and it has only the machine's own name added: its to write */
	char            *resolver;   /* the /etc/resolv.conf naming hull at their .1, or NULL */
	int              adopted;    /* taken back: the init is not this process's child */
	int              pidfd;      /* the init's, when adopted, else -1 */
	pid_t            pasta;      /* pasta's daemon, its network and ports, or 0 */
	char             dir[4096];  /* the machine's directory, for init.sock, or "" */
	uint8_t         *plan;       /* the plan, for persist() */
	size_t           plan_length;
	char            *persisted;  /* what persist() last gave */
	pthread_t        reader;
	pthread_t        usb_watcher;    /* watch_usb(), where follows_usb() */
	int              usb_watching;
	int              usb_netlink;    /* the kernel's uevents, or -1 */
	int              usb_stop[2];    /* written to end the watcher */
	int              usb_conn;       /* the watcher's own descriptor of the init's socket */
	int              started;
	pthread_mutex_t  lock;
	pthread_cond_t   done_cond;
	int              done;
	hull_usage       spent;      /* finished execs', which their helpers reaped */
	unsigned char    stats[128]; /* what stats() last gave */
	char             detail[512];
};

static const hull_host_ops *host;

/* --- reading the plan ---------------------------------------------------- */

/* The cgroup start_cgroup() made, and every one below it its init made,
 * deepest first; a cgroup goes by rmdir once nothing is in it, its
 * processes' going a moment behind their reaping, so each is tried a few
 * times. */
static void remove_cgroup_tree(const char *path, unsigned depth)
{
	DIR           *list = depth < 16u ? opendir(path) : NULL;
	struct dirent *entry;

	while (list != NULL && (entry = readdir(list)) != NULL) {
		char below[4300];

		if (entry->d_type != DT_DIR || entry->d_name[0] == '.')
			continue;
		if ((size_t)snprintf(below, sizeof below, "%s/%s", path, entry->d_name) < sizeof below)
			remove_cgroup_tree(below, depth + 1u);
	}
	if (list != NULL)
		closedir(list);
	for (int tries = 0; tries < 50 && rmdir(path) != 0 && errno == EBUSY; tries++) {
		struct timespec step = { 0, 20000000L };

		nanosleep(&step, NULL);
	}
}

/* `text` written to a cgroup's file in one write, as it takes them. */
static int cgroup_write(const char *dir, const char *file, const char *text)
{
	char path[4400];
	int  fd;
	int  saved;
	int  ok;

	if ((size_t)snprintf(path, sizeof path, "%s/%s", dir, file) >= sizeof path ||
	    (fd = open(path, O_WRONLY | O_CLOEXEC)) < 0)
		return -1;
	ok = write(fd, text, strlen(text)) == (ssize_t)strlen(text);
	saved = errno;
	close(fd);
	errno = saved;
	return ok ? 0 : -1;
}

/* Whether a cgroup's file of words, cgroup.controllers or its
 * cgroup.subtree_control, has `word`. */
static int cgroup_has(const char *dir, const char *file, const char *word)
{
	char   path[4400];
	char   text[512] = "";
	char  *rest = text;
	char  *at;
	FILE  *in;

	if ((size_t)snprintf(path, sizeof path, "%s/%s", dir, file) >= sizeof path ||
	    (in = fopen(path, "re")) == NULL)
		return 0;
	(void)!fgets(text, sizeof text, in);
	fclose(in);
	while ((at = strsep(&rest, " \n")) != NULL)
		if (strcmp(at, word) == 0)
			return 1;
	return 0;
}

/* Every process of cgroup `from` into `to`, again while more are forked
 * there: 0 once it holds none. */
static int cgroup_move(const char *from, const char *to)
{
	char path[4400];

	if ((size_t)snprintf(path, sizeof path, "%s/cgroup.procs", from) >= sizeof path)
		return -1;
	for (int pass = 0; pass < 50; pass++) {
		char  line[32];
		int   any = 0;
		FILE *in = fopen(path, "re");

		if (in == NULL)
			return -1;
		while (fgets(line, sizeof line, in) != NULL) {
			any = 1;
			line[strcspn(line, "\n")] = '\0';
			/* One that has ended since is no failure: it is gone from
			 * the next reading. */
			if (cgroup_write(to, "cgroup.procs", line) != 0 && errno != ESRCH) {
				fclose(in);
				return -1;
			}
		}
		fclose(in);
		if (!any)
			return 0;
	}
	return -1;
}

/* Where the processes of a cgroup go while the machines below it have
 * limits: cgroup v2 gives its children controllers only while it holds no
 * process itself. */
#define CGROUP_REST "hull-rest"

static pthread_mutex_t cgroup_lock = PTHREAD_MUTEX_INITIALIZER;

/* A cgroup whose last machine has gone put back as it was found: its
 * children's controllers off, its processes in it again. Nothing where no
 * limits had moved them. */
static void cgroup_settle(const char *base)
{
	char           rest[4300];
	DIR           *list;
	struct dirent *entry;
	int            machines = 0;
	struct stat    st;

	if ((size_t)snprintf(rest, sizeof rest, "%s/" CGROUP_REST, base) >= sizeof rest ||
	    stat(rest, &st) != 0 || (list = opendir(base)) == NULL)
		return;
	while ((entry = readdir(list)) != NULL)
		machines |= strncmp(entry->d_name, "hull-", 5u) == 0 && isdigit((unsigned char)entry->d_name[5]);
	closedir(list);
	if (machines)
		return;
	if (cgroup_has(base, "cgroup.subtree_control", "cpu"))
		cgroup_write(base, "cgroup.subtree_control", "-cpu");
	if (cgroup_has(base, "cgroup.subtree_control", "memory"))
		cgroup_write(base, "cgroup.subtree_control", "-memory");
	if (cgroup_has(base, "cgroup.subtree_control", "pids"))
		cgroup_write(base, "cgroup.subtree_control", "-pids");
	if (cgroup_has(base, "cgroup.subtree_control", "cpuset"))
		cgroup_write(base, "cgroup.subtree_control", "-cpuset");
	if (cgroup_move(rest, base) == 0)
		rmdir(rest);
}

/* The core's own cgroup where it is the user's to write -- delegated, as
 * systemd's Delegate= gives user@.service, pam_cgfs a login and a CI
 * runner may its jobs: 0 with its path in `base`, or -1. */
static int own_cgroup(char *base, size_t cap)
{
	char  line[4096];
	char  path[4400];
	char *leaf;
	FILE *file = fopen("/proc/self/cgroup", "re");
	int   found = 0;

	while (file != NULL && !found && fgets(line, sizeof line, file) != NULL)
		found = strncmp(line, "0::/", 4u) == 0;
	if (file != NULL)
		fclose(file);
	if (!found)
		return -1;
	line[strcspn(line, "\n")] = '\0';
	/* Moved aside by a machine's limits, this core or the shell it came
	 * from: the cgroup is the one above. */
	if ((leaf = strrchr(line, '/')) != NULL && strcmp(leaf, "/" CGROUP_REST) == 0)
		*leaf = '\0';
	if ((size_t)snprintf(base, cap, "/sys/fs/cgroup%s", strcmp(line + 3, "/") == 0 ? "" : line + 3) >= cap ||
	    access(base, W_OK) != 0 ||
	    (size_t)snprintf(path, sizeof path, "%s/cgroup.procs", base) >= sizeof path ||
	    access(path, W_OK) != 0)
		return -1;
	return 0;
}

typedef struct cpu_set_bits cpu_set_bits;
static void cgroup_gather(const char *base, const cpu_set_bits *adding);

static void release(hull_machine *m)
{
	if (m->cgroup[0] != '\0') {
		char *leaf = strrchr(m->cgroup, '/');

		pthread_mutex_lock(&cgroup_lock);
		remove_cgroup_tree(m->cgroup, 0u);
		*leaf = '\0';
		/* What it was guaranteed back to the host, the rest kept. */
		if (m->guaranteed_cpus != 0u || m->guaranteed_memory != 0u)
			cgroup_gather(m->cgroup, NULL);
		cgroup_settle(m->cgroup);
		pthread_mutex_unlock(&cgroup_lock);
	}
	m->cgroup[0] = '\0';
	hull_root_ungrant(m->device, m->device_count, m->devices_dir);
	hull_hostdev_unclaim(m);
	free(m->root);
	free(m->composefs);
	free(m->workdir);
	free(m->user);
	for (unsigned i = 0u; i < m->limit_count; i++)
		free(m->limit[i]);
	for (unsigned i = 0u; i < m->sysctl_count; i++)
		free(m->sysctl[i]);
	for (unsigned i = 0u; i < m->tmpfs_count; i++)
		free(m->tmpfs[i]);
	for (unsigned i = 0u; i < m->scratch_count; i++)
		free(m->scratch[i]);
	free(m->hostname);
	free(m->init);
	free(m->secrets);
	free(m->ssh_dir);
	free(m->hosts);
	free(m->resolver);
	free(m->export);
	free(m->owners);
	for (unsigned i = 0u; i < m->layer_count; i++)
		free(m->layer_path[i]);
	free(m->upper);
	free(m->upper_work);
	free(m->plan);
	free(m->persisted);
	if (m->pidfd >= 0)
		close(m->pidfd);
	if (m->conn >= 0)
		close(m->conn);
	if (m->input[1] >= 0)
		close(m->input[1]);
	for (unsigned i = 0u; m->argv[i] != NULL; i++)
		free(m->argv[i]);
	for (unsigned i = 0u; m->envp[i] != NULL; i++)
		free(m->envp[i]);
	for (unsigned i = 0u; i < m->volume_count; i++) {
		free(m->volume_host[i]);
		free(m->volume_guest[i]);
		hull_stack_release(&m->volume_stack[i]);
	}
	for (unsigned i = 0u; i < m->segment_count; i++) {
		free(m->segment[i]);
		if (m->segment_fd[i] >= 0)
			close(m->segment_fd[i]);
	}
	pthread_mutex_destroy(&m->lock);
	pthread_cond_destroy(&m->done_cond);
	free(m);
}

static hull_status fail(hull_error *error, hull_status code, const char *detail)
{
	if (error != NULL) {
		error->code           = code;
		error->detail         = detail;
		error->runtime_detail = NULL;
	}
	return code;
}

/* An exposed secret's `NAME=VALUE`, after the env's own. */
static void add_exposed(void *context, const char *pair)
{
	hull_machine *m = context;

	if (m->env_count < MAX_ENV && (m->envp[m->env_count] = strdup(pair)) == NULL)
		m->env_count = MAX_ENV;  /* refused as one too many, which is near enough */
	m->env_count++;
}

/* "2G" in bytes, as J.1 writes a size. */
static unsigned long long bytes_of(const char *size)
{
	char              *unit;
	unsigned long long n = strtoull(size, &unit, 10);

	switch (*unit) {
	case 'T': n <<= 10; /* fall through */
	case 'G': n <<= 10; /* fall through */
	case 'M': n <<= 10; /* fall through */
	case 'K': n <<= 10; break;
	default:  break;
	}
	return n;
}

static const char *foreign_arch(hull_machine *m, const char *arch);

/* (hosts ...), (dns ...), (sysctls ...) and (ulimits ...), read and checked. */
static const char *read_names(hull_machine *m, const hull_sexpr_doc *doc,
                              const hull_sexpr_form *machine)
{
	char *dns = hull_access_dns(doc, machine);
	char  path[4200];
	char  base[8192] = "127.0.0.1\tlocalhost\n";
	char *hosts;
	int   wrong;
	int   count;

	if (dns != NULL) {
		free(m->resolver);
		m->resolver = dns;
	}
	/* After what segments said, or the tree's own. */
	if (m->hosts != NULL) {
		snprintf(base, sizeof base, "%s", m->hosts);
	} else {
		FILE *file;

		if (m->composefs != NULL) {
			/* A stored tree's own, read from the store. */
			if (hull_storefs_read(m->cfs_store, m->cfs_pack ? NULL : m->cfs_hex, "etc/hosts", base,
			                      sizeof base) < 0)
				snprintf(base, sizeof base, "127.0.0.1\tlocalhost\n");
		} else {
			snprintf(path, sizeof path, "%s/etc/hosts", m->root);
			if ((file = fopen(path, "r")) != NULL) {
				base[fread(base, 1u, sizeof base - 1u, file)] = '\0';
				fclose(file);
			}
		}
	}
	/* Its own name, as docker writes it: at eth0's address under NAT, else
	 * 127.0.1.1, as Debian's installer gives a host with none. The file is
	 * the machine's to write, as docker's is, where nothing else is in it;
	 * not for a tree an export takes, whose /etc/hosts is the step's, nor
	 * where the tree is the user's own directory. */
	if (m->overlay && m->export == NULL && m->hostname != NULL && m->hosts == NULL &&
	    (hosts = hull_access_own_hosts(base, m->hostname, m->nat ? GUEST_ADDRESS : "127.0.1.1")) != NULL) {
		snprintf(base, sizeof base, "%s", hosts);
		m->hosts = hosts;
		m->hosts_own = 1;
	}
	hosts = hull_access_extra_hosts(doc, machine, base, &wrong);
	if (wrong)
		return "(hosts ...) is each NAME:ADDRESS";
	if (hosts != NULL) {
		free(m->hosts);
		m->hosts = hosts;
		m->hosts_own = 0;
	}
	if ((count = hull_access_strings(doc, machine, "ulimits", m->limit, MAX_LIMITS)) < 0)
		return "(ulimits ...) has too many entries";
	m->limit_count = (unsigned)count;
	for (unsigned i = 0u; i < m->limit_count; i++) {
		unsigned long long soft;
		unsigned long long hard;
		int                resource;

		if (hull_access_limit(m->limit[i], &resource, &soft, &hard) != 0)
			return "(ulimits ...) is each NAME=SOFT or NAME=SOFT:HARD, soft at most hard";
	}
	if ((count = hull_access_strings(doc, machine, "sysctls", m->sysctl, MAX_LIMITS)) < 0)
		return "(sysctls ...) has too many entries";
	m->sysctl_count = (unsigned)count;
	for (unsigned i = 0u; i < m->sysctl_count; i++) {
		const char *value;

		if (hull_access_sysctl(m->sysctl[i], path, sizeof path, &value) != 0)
			return "(sysctls ...) is each NAME=VALUE";
		if (strncmp(m->sysctl[i], "net.", 4u) != 0)
			return "(sysctls ...) on chroot is net.* alone: the rest are the host's kernel's";
		if (!m->no_network && !m->nat && !m->bridge && m->segment_count == 0u)
			return "(sysctls ...) needs a network namespace of the machine's own: not "
			       "(network host)";
	}
	return NULL;
}

/* The plan's machine, read into `m`. Returns a reason, or NULL. */
static const char *read_card(hull_machine *m, const hull_sexpr_doc *doc, const hull_sexpr_form *card);

static const char *read_plan(hull_machine *m, const hull_sexpr_doc *doc)
{
	hull_sexpr_form machine;
	hull_sexpr_form entry;
	hull_sexpr_form item;
	char           *source;
	unsigned        n;
	int             more;

	if (!hull_sexpr_first(doc, &machine) ||
	    !hull_access_find(doc, &machine, "machine", &machine))
		return "the plan holds no machine";
	source = hull_access_value(doc, &machine, "source");
	/* A composefs source, a stored tree's image the frontend wrote to the
	 * store's mounts/ (section 3.2): served by FUSE from its manifest and
	 * the store's objects, no checkout made. Its root is staged in the
	 * machine's directory, which the start makes. */
	if (source != NULL && strncmp(source, "composefs:", 10u) == 0 && source[10] != '\0') {
		m->composefs = hull_access_path(doc, source + 10);
		free(source);
		if (m->composefs == NULL ||
		    hull_storefs_parts(m->composefs, m->cfs_store, sizeof m->cfs_store, m->cfs_hex) != 0)
			return "a composefs source is a store's mounts/HEX.erofs";
	} else if (source != NULL && strncmp(source, "pack:", 5u) == 0 && source[5] != '\0') {
		/* A pack (section 3.13), served by FUSE from the pack itself as
		 * a composefs source is from the store, nothing read into it:
		 * each object decompressed as it is opened, and held to its
		 * digest. */
		m->composefs = hull_access_path(doc, source + 5);
		free(source);
		if (m->composefs == NULL || strlen(m->composefs) >= sizeof m->cfs_store)
			return "a pack source names a pack";
		snprintf(m->cfs_store, sizeof m->cfs_store, "%s", m->composefs);
		m->cfs_pack = 1;
	} else if (source == NULL || strncmp(source, "dir:", 4u) != 0 || source[4] == '\0') {
		free(source);
		return "chroot runs only a dir, a composefs or a pack source";
	} else {
		m->root = hull_access_path(doc, source + 4);
		free(source);
	}
	m->workdir  = hull_access_value(doc, &machine, "workdir");
	m->hostname = hull_access_value(doc, &machine, "hostname");
	m->takes_input = hull_access_true(doc, &machine, "stdin");
	m->init = hull_access_value(doc, &machine, "init");
	m->user = hull_access_value(doc, &machine, "user");
	{
		char *size = hull_access_value(doc, &machine, "shm_size");

		snprintf(m->shm_options, sizeof m->shm_options, "mode=1777%s%s",
		         size != NULL ? ",size=" : "", size != NULL ? size : "");
		free(size);
	}
	/* A stored tree's runtime may give none, as a ref's: the plan's own
	 * default, then. */
	if (m->workdir == NULL && m->composefs != NULL)
		m->workdir = strdup("/");
	if ((m->root == NULL && m->composefs == NULL) || m->workdir == NULL)
		return "the plan is missing its source or workdir";
	if (m->user != NULL && m->init != NULL)
		return "(user ...) is whom a command runs as; an (init ...) starts its own";
	{
		char *name = hull_access_value(doc, &machine, "stop_signal");

		m->stop_signal = name != NULL ? hull_access_signal(name) : SIGTERM;
		free(name);
		if (m->stop_signal == 0)
			return "(stop_signal ...) names no signal";
	}
	if (hull_access_find(doc, &machine, "tmpfs", &entry)) {
		hull_sexpr_child(doc, &entry, &item);
		for (more = hull_sexpr_next(doc, &item, &item); more;
		     more = hull_sexpr_next(doc, &item, &item)) {
			if (m->tmpfs_count == MAX_TMPFS)
				return "the machine has too many tmpfs paths";
			if ((m->tmpfs[m->tmpfs_count++] = hull_access_text(doc, &item)) == NULL)
				return "a tmpfs path holds a NUL byte";
			hull_access_tmpfs(m->tmpfs[m->tmpfs_count - 1u], m->tmpfs_options[m->tmpfs_count - 1u],
			                  sizeof m->tmpfs_options[0]);
		}
	}
	{
		char       *arch = hull_access_value(doc, &machine, "arch");
		const char *why  = foreign_arch(m, arch);

		free(arch);
		if (why != NULL)
			return why;
	}

	if (!hull_access_find(doc, &machine, "command", &entry))
		return "the machine names no command, and no stored tree's runtime gives one, so it needs (command ...)";
	hull_sexpr_child(doc, &entry, &item);
	n = 0u;
	for (more = hull_sexpr_next(doc, &item, &item); more;
	     more = hull_sexpr_next(doc, &item, &item)) {
		if (n == MAX_ARGS)
			return "the command has too many arguments";
		m->argv[n] = hull_access_text(doc, &item);
		if (m->argv[n++] == NULL)
			return "an argument holds a NUL byte";
	}

	n = 0u;
	if (hull_access_find(doc, &machine, "env", &entry)) {
		hull_sexpr_child(doc, &entry, &item);
		for (more = hull_sexpr_next(doc, &item, &item); more;
		     more = hull_sexpr_next(doc, &item, &item)) {
			hull_sexpr_form name;
			hull_sexpr_form value;
			char           *key;
			char           *text;

			if (n == MAX_ENV)
				return "env has too many names";
			hull_sexpr_child(doc, &item, &name);
			hull_sexpr_next(doc, &name, &value);
			key  = hull_access_text(doc, &name);
			text = hull_access_text(doc, &value);
			if (key != NULL && text != NULL)
				m->envp[n] = malloc(strlen(key) + strlen(text) + 2u);
			if (m->envp[n] != NULL)
				sprintf(m->envp[n], "%s=%s", key, text);
			free(key);
			free(text);
			if (m->envp[n++] == NULL)
				return "an env value holds a NUL byte, or memory ran out";
		}
	}

	if (hull_access_find(doc, &machine, "volumes", &entry)) {
		hull_sexpr_child(doc, &entry, &item);
		for (more = hull_sexpr_next(doc, &item, &item); more;
		     more = hull_sexpr_next(doc, &item, &item)) {
			char       *mode;
			char       *host_path;
			const char *why;
			unsigned    i = m->volume_count;

			if (m->volume_count == MAX_VOLUMES)
				return "there are too many volumes";
			m->volume_count++;
			m->volume_guest[i] = hull_access_value(doc, &item, "guest");
			mode = hull_access_value(doc, &item, "mode");
			m->volume_readonly[i] = mode != NULL && strcmp(mode, "ro") == 0;
			free(mode);
			if ((why = hull_access_stack(doc, &item, m->volume_readonly[i],
			                             &m->volume_stack[i])) != NULL)
				return why;
			if (m->volume_stack[i].count > 0u) {
				m->staged = 1;
			} else {
				host_path = hull_access_value(doc, &item, "host");
				m->volume_host[i] = host_path != NULL ? hull_access_path(doc, host_path) : NULL;
				free(host_path);
			}
			if ((m->volume_host[i] == NULL && m->volume_stack[i].count == 0u) ||
			    m->volume_guest[i] == NULL)
				return "a volume is missing its host or guest path";
		}
	}

	if (hull_access_find(doc, &machine, "security", &entry)) {
		m->readonly_root = hull_access_true(doc, &entry, "readonly_root");
		m->no_new_privs  = hull_access_true(doc, &entry, "no_new_privs");
		m->verity        = hull_access_true(doc, &entry, "verity");
	}
	/* A read-only root has nothing for an overlay to hold, so it is the
	 * directory itself, read-only, either way. */
	source     = hull_access_value(doc, &machine, "mutable");
	m->overlay = source != NULL && strcmp(source, "overlay") == 0 && !m->readonly_root;
	free(source);

	source  = hull_access_value(doc, &machine, "on_disconnect");
	m->keep = source != NULL && strcmp(source, "keep") == 0;
	free(source);

	/* (export PATH): what the machine made of its tree, as a tar, owners
	 * as it saw them. Only an overlay's: in place the tree is the user's
	 * own directory already, and its owners the user's. */
	if ((source = hull_access_value(doc, &machine, "export")) != NULL) {
		m->export = hull_access_path(doc, source);
		free(source);
		if (m->export == NULL)
			return "the export's path cannot be read";
		if (!m->overlay)
			return "an export is of an overlay's tree: (export ...) needs (mutable overlay) and "
			       "a root that is not read-only";
	}
	/* (layers "dir:..." ...): read-only layers over the source, each above
	 * the last, and (upper PATH): the overlay's writes kept in a directory
	 * of the user's, as unionfs's were, rather than in memory (3.7). */
	if (hull_access_find(doc, &machine, "layers", &entry)) {
		hull_sexpr_form item;
		int             more;

		hull_sexpr_child(doc, &entry, &item);
		for (more = hull_sexpr_next(doc, &item, &item); more;
		     more = hull_sexpr_next(doc, &item, &item)) {
			char *text = hull_access_text(doc, &item);

			if (m->layer_count == MAX_VOLUMES) {
				free(text);
				return "there are too many layers";
			}
			if (text == NULL || strncmp(text, "dir:", 4u) != 0) {
				free(text);
				return "a layer is a dir: source";
			}
			m->layer_path[m->layer_count] = hull_access_path(doc, text + 4);
			free(text);
			if (m->layer_path[m->layer_count++] == NULL)
				return "a layer's path cannot be read";
		}
		if (!m->overlay)
			return "layers lie under an overlay: (layers ...) needs (mutable overlay) and a root "
			       "that is not read-only";
	}
	if ((source = hull_access_value(doc, &machine, "upper")) != NULL) {
		char *slash;

		m->upper = hull_access_path(doc, source);
		free(source);
		if (m->upper == NULL)
			return "the upper's path cannot be read";
		if (!m->overlay)
			return "an upper is an overlay's: (upper ...) needs (mutable overlay) and a root "
			       "that is not read-only";
		/* overlayfs's work directory must be on the upper's own filesystem,
		 * so beside it, named for it and hidden. */
		if ((m->upper_work = malloc(strlen(m->upper) + 16u)) == NULL)
			return "out of memory";
		slash = strrchr(m->upper, '/');
		if (slash == NULL)
			sprintf(m->upper_work, ".%s.hull-work", m->upper);
		else
			sprintf(m->upper_work, "%.*s/.%s.hull-work", (int)(slash - m->upper), m->upper,
			        slash + 1);
	}
	/* (owners PATH): a stored tree's owners, given back in the merged tree
	 * before the workload, which copies each file so given up into the
	 * overlay's tmpfs; in place they would be owners on the user's disk. */
	if ((source = hull_access_value(doc, &machine, "owners")) != NULL) {
		m->owners = hull_access_path(doc, source);
		free(source);
		if (m->owners == NULL)
			return "the owners' path cannot be read";
		if (!m->overlay)
			return "owners are given above an overlay: (owners ...) needs (mutable overlay) and "
			       "a root that is not read-only";
	}
	/* A composefs tree is read-only, served by FUSE, so it lies under an
	 * overlay of the machine's; its owners are its manifest's, and layers,
	 * an upper and an export are a directory's. */
	if (m->composefs != NULL && !m->overlay)
		return "a composefs root is served read-only by FUSE: it needs (mutable overlay) and "
		       "a root that is not read-only";
	/* fs-verity's check is the FUSE server's, against the manifest's
	 * names: a dir has none, nor a checkout the store made. */
	if (m->verity && m->composefs == NULL)
		return "(security (verity true)) checks a stored tree's files as they are read, which on "
		       "chroot its FUSE server does: a stored source, under (mutable overlay), where the "
		       "user may open /dev/fuse";
	if (m->composefs != NULL &&
	    (m->layer_count != 0u || m->upper != NULL || m->owners != NULL || m->export != NULL))
		return "a composefs root is the store's tree as it is: layers, an upper, owners and an "
		       "export are a directory's";

	{
		const char *reason = hull_access_devices(doc, &machine, m->device, &m->device_count);
		int         rooted = 0;

		if (reason != NULL)
			return reason;
		for (unsigned i = 0u; i < m->device_count; i++)
			rooted = rooted || m->device[i].root;
		/* A device the user may not open, which hull-root makes again as
		 * the user's for a core run as the user (section 7); a core run as
		 * root opens it as it is. */
		if (rooted && getuid() != 0 &&
		    !hull_access_root(doc, "devices.root", m->devices_root, sizeof m->devices_root))
			return "(devices (root ...)) needs root: hull's core run as root, or root mode "
			       "(--accept root:HASH, hull plan --root-hash); a udev rule or a group the "
			       "user is in gives a device rootless, under (devices ...)";
	}
	/* (cpus N) and (memory SIZE), section 6's ceiling, given by the
	 * scope start_limits() makes. */
	if ((source = hull_access_value(doc, &machine, "cpus")) != NULL) {
		m->cpus = (unsigned)strtoul(source, NULL, 10);
		free(source);
	}
	if ((source = hull_access_value(doc, &machine, "memory")) != NULL) {
		m->memory = bytes_of(source);
		free(source);
	}

	if ((source = hull_access_value(doc, &machine, "processes")) != NULL) {
		m->processes = strtoull(source, NULL, 10);
		free(source);
	}
	{
		hull_sexpr_form card;
		const char     *why;

		if (hull_access_find(doc, &machine, "graphics_card", &card) &&
		    (why = read_card(m, doc, &card)) != NULL)
			return why;
	}
	if ((source = hull_access_value(doc, &machine, "cpu_weight")) != NULL) {
		unsigned long long weight = strtoull(source, NULL, 10);

		free(source);
		if (weight > 10000ull)
			return "(cpu_weight N) is from 1 to 10000, the host's own work being 100";
		m->cpu_weight = (unsigned)weight;
	}
	{
		hull_sexpr_form given;

		if (hull_access_find(doc, &machine, "guaranteed", &given)) {
			if ((source = hull_access_value(doc, &given, "cpus")) != NULL) {
				m->guaranteed_cpus = (unsigned)strtoul(source, NULL, 10);
				free(source);
			}
			if ((source = hull_access_value(doc, &given, "memory")) != NULL) {
				m->guaranteed_memory = bytes_of(source);
				free(source);
			}
		}
		/* A partition takes its CPUs from every other process on the host,
		 * which the kernel lets root alone do (section 7). */
		if (m->guaranteed_cpus != 0u && getuid() != 0 &&
		    !hull_access_root(doc, "guaranteed.cpus", m->guaranteed_root, sizeof m->guaranteed_root))
			return "(guaranteed (cpus N)) takes cores from every other process on the host, which only "
			       "root may: hull's core run as root, or root mode (--accept root:HASH, hull plan "
			       "--root-hash), within the cpus=N /etc/hull/users gives the user";
	}
	m->scratch_count = hull_access_scratch(doc, &machine, m->scratch, m->scratch_size,
	                                       sizeof m->scratch_size);

	/* (network nat), or no (network ...), is a namespace of the machine's
	 * own with pasta's NAT out, as passt's is a vm's and docker's bridge a
	 * container's (section 8); (network host) is the host's own, asked
	 * for; (network none) a namespace of its own with lo alone. */
	source = hull_access_value(doc, &machine, "network");
	m->no_network = source != NULL && strcmp(source, "none") == 0;
	m->nat        = source == NULL || strcmp(source, "nat") == 0;
	m->bridge     = source != NULL && strcmp(source, "bridge") == 0;
	free(source);
	/* (network bridge): a veth on a host bridge, which only root may put
	 * there: a core run as root does it itself, and root mode has
	 * hull-root do it for a core run as the user (section 7); hull's own
	 * bridge, or the one (bridge NAME) names, which must be there already. */
	if (m->bridge) {
		char *name = hull_access_value(doc, &machine, "bridge");

		if (getuid() != 0 &&
		    !hull_access_root(doc, "network.bridge", m->bridge_root, sizeof m->bridge_root)) {
			free(name);
			return "(network bridge) needs root: hull's core run as root, or root mode "
			       "(--accept root:HASH, hull plan --root-hash); (network nat) gives a network "
			       "of the machine's own without it";
		}
		m->bridge_own = name == NULL;
		snprintf(m->bridge_name, sizeof m->bridge_name, "%s", name != NULL ? name : HULL_BRIDGE);
		free(name);
		/* By the core's own network namespace, not sysfs, which shows the
		 * one that mounted it. */
		if (!m->bridge_own && if_nametoindex(m->bridge_name) == 0)
			return "(bridge NAME) names no interface on the host";
		if (m->bridge_own) {
			hull_sexpr_form top;
			int             drawn;

			hull_sexpr_first(doc, &top);
			source = hull_access_value(doc, &top, "address");
			drawn = hull_hostnet_address(source, m->bridge_address);
			free(source);
			if (drawn != 0)
				return "the plan gives the machine no 127.107 address to draw its bridge's from";
		}
	}
	if (hull_access_find(doc, &machine, "ports", &entry)) {
		hull_sexpr_form top;

		/* On hull's own bridge pasta forwards them to the machine's address
		 * there; on one its owner named the address is the workload's, so
		 * there is nothing hull knows to forward to. */
		if (m->bridge && !m->bridge_own)
			return "ports on a bridge (bridge NAME) names are not forwarded: the machine's address "
			       "there is its own, and it is reached at it";
		if (!m->nat && !m->bridge)
			return m->no_network ? "ports need the machine's network, which (network none) has not"
			                     : "ports need a network of the machine's own: (network host) is "
			                       "the host's, where a port is the host's own";
		hull_sexpr_first(doc, &top);
		source = hull_access_value(doc, &top, "address");
		if (source == NULL || source[0] == '\0' || strlen(source) >= sizeof m->address_text) {
			free(source);
			return "the plan gives its ports no address";
		}
		snprintf(m->address_text, sizeof m->address_text, "%s", source);
		free(source);
		hull_sexpr_child(doc, &entry, &item);
		for (more = hull_sexpr_next(doc, &item, &item); more;
		     more = hull_sexpr_next(doc, &item, &item)) {
			char         *host_port = hull_access_value(doc, &item, "host");
			char         *guest     = hull_access_value(doc, &item, "guest");
			char         *proto     = hull_access_value(doc, &item, "proto");
			unsigned long h = host_port != NULL ? strtoul(host_port, NULL, 10) : 0u;
			unsigned long g = guest != NULL ? strtoul(guest, NULL, 10) : 0u;
			int           udp = proto != NULL && strcmp(proto, "udp") == 0;

			free(host_port);
			free(guest);
			free(proto);
			if (m->port_count == MAX_PORTS)
				return "there are too many ports";
			if (h < 1u || h > 65535u || g < 1u || g > 65535u)
				return "a port is a host and a guest port of 1 to 65535";
			m->port_udp[m->port_count]     = udp;
			m->port_host[m->port_count]    = (unsigned)h;
			m->port_guest[m->port_count++] = (unsigned)g;
		}
	}
	/* Under NAT the machine asks pasta's forwarder, at DNS_ADDRESS, over
	 * its /etc/resolv.conf, as the agent has a vm ask passt's. */
	if (m->nat && (m->resolver = strdup("nameserver " DNS_ADDRESS "\n")) == NULL)
		return "out of memory";
	/* On the host's network it asks whom the host does, as docker has it:
	 * most images have no resolv.conf, and one that came with an image
	 * names another network's. A tree used in place keeps its own. */
	if (!m->no_network && !m->nat && !m->bridge && m->overlay)
		m->resolver = hull_hostnet_resolv_conf();
	/* On hull's bridge, the host's own resolvers that are not its loopback,
	 * which the machine could not reach; a machine on a bridge of its
	 * owner's naming keeps its tree's, its addressing being its own. */
	if (m->bridge_own && (m->resolver = hull_hostnet_resolvers()) == NULL) {
		/* None but the host's loopback: hull0's relay, at its gateway. */
		if (errno == ENOMEM ||
		    (m->resolver = strdup("nameserver " BRIDGE_GATEWAY "\n")) == NULL)
			return "out of memory";
		m->bridge_relay = 1;
	}

	/* (segments ...): a NIC on each in the machine's own network namespace,
	 * which (network none) and NAT give it and (network host) does not: a
	 * tap needs a namespace the user's own, and the host's is not. Named
	 * as a vm's are, after pasta's eth0 under NAT, eth1 on, and from eth0
	 * under (network none), where no uplink comes first. A segment is the
	 * core's switch, which goes with it. */
	if (hull_access_find(doc, &machine, "segments", &entry)) {
		hull_sexpr_form top;

		hull_sexpr_child(doc, &entry, &item);
		for (more = hull_sexpr_next(doc, &item, &item); more;
		     more = hull_sexpr_next(doc, &item, &item)) {
			if (m->segment_count == MAX_SEGMENTS)
				return "there are too many segments";
			if ((m->segment[m->segment_count++] = hull_access_segment_name(doc, &item)) == NULL)
				return "a segment's name is not text";
		}
		if (m->segment_count != 0u && !m->no_network && !m->nat && !m->bridge)
			return "a chroot machine on a segment needs a network namespace of its own: not "
			       "(network host) beside (segments ...)";
		if (m->segment_count != 0u && m->keep)
			return "a machine on a segment cannot outlive the core, whose switch the segment "
			       "is: (on_disconnect keep) and (segments ...) do not go together";
		hull_sexpr_first(doc, &top);
		source = hull_access_value(doc, &top, "address");
		if (m->segment_count != 0u && (source == NULL || strlen(source) >= sizeof m->address_text)) {
			free(source);
			return "the plan gives its segments no address to draw a MAC from";
		}
		snprintf(m->address_text, sizeof m->address_text, "%s", source != NULL ? source : "");
		free(source);
		/* The segments hull addresses, the plan's (names ...): an address
		 * on each NIC, and every sibling's name in /etc/hosts. */
		if (hull_access_find(doc, &top, "names", &entry)) {
			for (unsigned i = 0u; i < m->segment_count; i++) {
				hull_access_named(doc, &entry, m->segment[i], m->segment_address[i],
				                  &m->segment_prefix[i]);
				hull_access_named6(doc, &entry, m->segment[i], m->segment_address6[i],
				                   &m->segment_prefix6[i]);
				m->segment_gateway[i] = hull_access_gateway(doc, &entry, m->segment[i]);
			}
			/* hull at their .1 is the one to ask, which names a sibling
			 * that joins later, and under NAT or on hull's bridge forwards
			 * the rest to the host's resolvers (Appendix D); on a bridge
			 * its owner named the tree's own stays, as above. */
			if ((m->hosts = hull_access_hosts(doc, &entry)) == NULL)
				return "the plan's names cannot be read";
			if (!m->bridge || m->bridge_own) {
				char *resolver = hull_access_resolver(doc, &entry);

				if (resolver != NULL) {
					free(m->resolver);
					m->resolver = resolver;
				} else if (m->no_network) {
					return "the plan's names cannot be read";
				}
			}
		}
	}

	/* The secrets the core wrote (J.3), and those to be in the env. */
	if (hull_access_find(doc, &machine, "secrets", &entry)) {
		hull_sexpr_form top;

		hull_sexpr_first(doc, &top);
		m->secrets = hull_access_value(doc, &top, "secrets");
		if (m->secrets == NULL)
			return "the plan's secrets were given no directory";
		while (m->envp[n] != NULL)
			n++;
		m->env_count = n;
		if (hull_access_exposed(doc, &machine, add_exposed, m) != 0 || m->env_count > MAX_ENV)
			return "a secret to expose cannot be read, holds a NUL, or is one env name too many";
	}

	/* (ssh true): the image's sshd, which the engine supervises on the
	 * machine's own 127.107 address (section 8.1): bound there on the host
	 * network, and under NAT bound in the machine and forwarded there by
	 * pasta. The address is where hull reaches it, so (network none) --
	 * which has no host-reachable address -- is refused. */
	m->ssh = hull_access_ssh(doc, &machine);
	if (m->ssh) {
		hull_sexpr_form top;
		char           *addr;

		if (m->no_network)
			return "(ssh true) needs a network to be reached on: not with (network none)";
		if (m->bridge && !m->bridge_own)
			return "(ssh true) on a bridge (bridge NAME) names is not forwarded: the machine's "
			       "address there is its own";
		hull_sexpr_first(doc, &top);
		m->ssh_dir = hull_access_value(doc, &top, "ssh_dir");
		if (m->ssh_dir == NULL)
			return "(ssh true): the plan delivered no ssh material";
		addr = hull_access_value(doc, &top, "address");
		if (addr == NULL || addr[0] == '\0' || strlen(addr) >= sizeof m->address_text) {
			free(addr);
			return "(ssh true): the plan gives the machine no address for its sshd";
		}
		snprintf(m->address_text, sizeof m->address_text, "%s", addr);
		free(addr);
	}
	return read_names(m, doc, &machine);
}

/* --- the child ----------------------------------------------------------- */

/* Tell the parent which step failed, and why, then leave. */
/* `path` and every directory above it, 0755, as mkdir -p. 0, or -1. */
static int make_path(const char *path)
{
	char at[4200];

	snprintf(at, sizeof at, "%s", path);
	for (char *slash = strchr(at + 1, '/'); ; slash = strchr(slash + 1, '/')) {
		if (slash != NULL)
			*slash = '\0';
		if (mkdir(at, 0755) != 0 && errno != EEXIST)
			return -1;
		if (slash == NULL)
			return 0;
		*slash = '/';
	}
}

/*
 * A foreign arch, run translated by the host's qemu-user: hull's name for
 * it, qemu's, and the ELF header's magic and mask that binfmt_misc knows
 * its binaries by, as qemu's own qemu-binfmt-conf.sh gives them.
 */
static const struct foreign_arch {
	const char *name;
	const char *qemu;
	const char *magic;
	const char *mask;
} foreign_arches[] = {
	{ "amd64", "x86_64",
	  "\\x7f\\x45\\x4c\\x46\\x02\\x01\\x01\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x02\\x00\\x3e\\x00",
	  "\\xff\\xff\\xff\\xff\\xff\\xfe\\xfe\\x00\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\xfe\\xff\\xff\\xff" },
	{ "arm64", "aarch64",
	  "\\x7f\\x45\\x4c\\x46\\x02\\x01\\x01\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x02\\x00\\xb7\\x00",
	  "\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\x00\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\xfe\\xff\\xff\\xff" },
	{ "arm", "arm",
	  "\\x7f\\x45\\x4c\\x46\\x01\\x01\\x01\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x02\\x00\\x28\\x00",
	  "\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\x00\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\xfe\\xff\\xff\\xff" },
	{ "riscv64", "riscv64",
	  "\\x7f\\x45\\x4c\\x46\\x02\\x01\\x01\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x02\\x00\\xf3\\x00",
	  "\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\x00\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\xfe\\xff\\xff\\xff" },
	{ "ppc64le", "ppc64le",
	  "\\x7f\\x45\\x4c\\x46\\x02\\x01\\x01\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x02\\x00\\x15\\x00",
	  "\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\xfc\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\xfe\\xff\\xff\\x00" },
	{ "s390x", "s390x",
	  "\\x7f\\x45\\x4c\\x46\\x02\\x02\\x01\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x02\\x00\\x16",
	  "\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\xfc\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\xff\\xfe\\xff\\xff" },
};

/* The host's arch in the spec's spelling, as the CLI gives the planner. */
static const char *host_arch(void)
{
	static struct utsname host;

	if (uname(&host) != 0)
		return "";
	if (strcmp(host.machine, "x86_64") == 0)
		return "amd64";
	if (strcmp(host.machine, "aarch64") == 0)
		return "arm64";
	return host.machine;
}

/* Whether the ELF at `path` asks for no program interpreter, as a binary
 * binfmt_misc opens at registration (its F flag) must not: it runs inside
 * the machine's root, where the host's loader is not. */
static int static_elf(const char *path)
{
	unsigned char header[64];
	int           fd = open(path, O_RDONLY | O_CLOEXEC);
	int           result = 0;

	if (fd < 0)
		return 0;
	if (read(fd, header, sizeof header) == (ssize_t)sizeof header &&
	    memcmp(header, "\177ELF", 4u) == 0 && header[4] == 2 && header[5] == 1) {
		uint64_t phoff = 0u;
		unsigned size  = (unsigned)(header[54] | header[55] << 8);
		unsigned count = (unsigned)(header[56] | header[57] << 8);

		for (int i = 7; i >= 0; i--)
			phoff = phoff << 8 | header[32 + i];
		result = size >= 4u;
		for (unsigned i = 0u; result && i < count; i++) {
			unsigned char type[4];

			if (pread(fd, type, 4u, (off_t)(phoff + (uint64_t)i * size)) != 4)
				result = 0;
			else if ((type[0] | type[1] << 8 | type[2] << 16 | (unsigned)type[3] << 24) == 3u)
				result = 0;   /* PT_INTERP */
		}
	}
	close(fd);
	return result;
}

/* `(arch ARCH)`: nothing for the host's own; for one qemu-user runs, its
 * binfmt_misc registration in m->binfmt, naming the host's static
 * qemu-ARCH; or why the machine cannot run. */
static const char *foreign_arch(hull_machine *m, const char *arch)
{
	const struct foreign_arch *f = NULL;
	static const char *const   dirs[] = { "/usr/bin", "/usr/local/bin" };
	char                       qemu[64];
	static char                why[200];

	m->binfmt[0] = '\0';
	if (arch == NULL || strcmp(arch, "host") == 0 || strcmp(arch, host_arch()) == 0)
		return NULL;
	for (size_t i = 0u; i < sizeof foreign_arches / sizeof foreign_arches[0]; i++)
		if (strcmp(foreign_arches[i].name, arch) == 0)
			f = &foreign_arches[i];
	if (f == NULL) {
		snprintf(why, sizeof why, "chroot does not run arch %s", arch);
		return why;
	}
	for (size_t i = 0u; i < sizeof dirs / sizeof dirs[0]; i++) {
		snprintf(qemu, sizeof qemu, "%s/qemu-%s", dirs[i], f->qemu);
		if (access(qemu, X_OK) != 0)
			continue;
		if (!static_elf(qemu)) {
			snprintf(why, sizeof why, "(arch %s) is run by %s, which is not a static binary, "
			         "as it must be to run in the machine's root", arch, qemu);
			return why;
		}
		snprintf(m->binfmt, sizeof m->binfmt, ":hull-%s:M::%s:%s:%s:F", f->qemu, f->magic,
		         f->mask, qemu);
		return NULL;
	}
	snprintf(why, sizeof why, "(arch %s) on chroot is run by qemu-%s, which is not installed "
	         "(Debian's qemu-user)", arch, f->qemu);
	return why;
}

static void child_fail(int report, const char *step)
{
	char   message[200];
	int    n = snprintf(message, sizeof message, "%s: %s", step, strerror(errno));
	size_t length = n < 0 ? 0u : (size_t)n < sizeof message ? (size_t)n : sizeof message - 1u;

	if (write(report, message, length) < 0)
		_exit(127);
	_exit(127);
}

/* A refusal said whole, where no errno is its reason. */
static void child_refuse(int report, const char *reason)
{
	if (write(report, reason, strlen(reason)) < 0)
		_exit(127);
	_exit(127);
}

/* In a command's child, in the machine's root: it become (user ...), where
 * one uid mapped has not made it so already. The environment to exec with,
 * that user's HOME in it where the machine gave it none. */
static char *const *as_user(const hull_machine *m, int report)
{
	static char  home[300];
	static char *envp[MAX_ENV + 2u];
	hull_user    user;
	const char  *reason;
	unsigned     n = 0u;
	int          has_home = 0;

	/* (ulimits ...), while still root in the namespace; lowering is always
	 * allowed, and raising past the host's hard limit is the host's to refuse. */
	for (unsigned i = 0u; i < m->limit_count; i++) {
		unsigned long long soft;
		unsigned long long hard;
		struct rlimit      limit;
		int                resource;

		if (hull_access_limit(m->limit[i], &resource, &soft, &hard) != 0)
			child_refuse(report, "(ulimits ...) is each NAME=SOFT or NAME=SOFT:HARD");
		limit.rlim_cur = (rlim_t)soft;
		limit.rlim_max = (rlim_t)hard;
		if (setrlimit(resource, &limit) != 0)
			child_fail(report, m->limit[i]);
	}
	/* The caller's umask is no part of the machine: 022, as a vm's and a
	 * container's is, so that a build's modes are the same whoever runs it. */
	umask(022);
	if ((reason = hull_user_resolve("", m->user != NULL ? m->user : "0", &user)) != NULL)
		child_refuse(report, reason);
	if (m->user != NULL && (geteuid() != user.uid || getegid() != user.gid) && hull_user_become(&user) != 0)
		child_fail(report, "(user ...)");
	for (; m->envp[n] != NULL; n++) {
		envp[n] = m->envp[n];
		has_home |= strncmp(m->envp[n], "HOME=", 5u) == 0;
	}
	if (!has_home) {
		snprintf(home, sizeof home, "HOME=%s", user.home);
		envp[n++] = home;
	}
	envp[n] = NULL;
	return envp;
}

/*
 * (graphics_card (memory "4G")): the card's nodes given to the machine as
 * (devices (node ...)) gives one, each that is there -- NVIDIA's, and the
 * DRM's card and render nodes -- and the memory its command will lease.
 * NULL, or why not.
 */
static const char *read_card(hull_machine *m, const hull_sexpr_doc *doc, const hull_sexpr_form *card)
{
	static const char *const patterns[] = { "/dev/nvidia[0-9]*", "/dev/nvidiactl", "/dev/nvidia-uvm",
	                                        "/dev/nvidia-uvm-tools", "/dev/nvidia-modeset",
	                                        "/dev/dri/card[0-9]*", "/dev/dri/renderD[0-9]*" };
	char    *size = hull_access_value(doc, card, "memory");
	unsigned found = 0u;

	m->card_mib = size != NULL ? (bytes_of(size) + (1ull << 20) - 1u) >> 20 : 0u;
	free(size);
	/* The machine file's directory, whose project's priority dirigent
	 * gives the lease; left out where it would need quoting. */
	{
		hull_sexpr_form top;
		char           *base = hull_sexpr_first(doc, &top) ? hull_access_value(doc, &top, "base") : NULL;

		if (base != NULL && base[0] == '/' && strlen(base) < sizeof m->card_directory &&
		    strpbrk(base, "\"\\\n\r") == NULL)
			snprintf(m->card_directory, sizeof m->card_directory, "%s", base);
		free(base);
	}
	if (m->card_mib == 0u)
		return "(graphics_card (memory SIZE)) asks for some of its memory: 1M at least";
	for (size_t p = 0u; p < sizeof patterns / sizeof patterns[0]; p++) {
		glob_t nodes;

		if (glob(patterns[p], 0, NULL, &nodes) != 0)
			continue;
		for (size_t i = 0u; i < nodes.gl_pathc; i++) {
			hull_device *d = &m->device[m->device_count];
			int          named = 0;

			for (unsigned k = 0u; k < m->device_count; k++)
				named = named || strcmp(m->device[k].path, nodes.gl_pathv[i]) == 0;
			if (named)
				continue;
			if (m->device_count == HULL_MAX_DEVICES) {
				globfree(&nodes);
				return "(graphics_card ...) and (devices ...) together name more devices than a machine takes";
			}
			memset(d, 0, sizeof *d);
			d->kind = HULL_DEVICE_NODE;
			snprintf(d->path, sizeof d->path, "%s", nodes.gl_pathv[i]);
			m->device_count++;
			found++;
		}
		globfree(&nodes);
	}
	if (found == 0u)
		return "(graphics_card ...): this host has no graphics card's nodes, /dev/nvidia* or /dev/dri/*";
	return NULL;
}

/* fork() for the machine's init, which is a raw clone of the core and so
 * still looks to glibc like a process with the core's threads: glibc's
 * fork() takes every malloc arena's lock and stdio's list lock first,
 * and one held by a core thread at the clone -- the switch's, a stop's,
 * an exec's stdin writer -- is held for ever here, hanging the init and
 * the core waiting on it. The system call takes none, and what it starts
 * only execs or relays. Found 2026-10-27, with a core thread churning
 * malloc: the first machine's init stuck in __malloc_fork_lock_parent. */
static pid_t bare_fork(void)
{
	return (pid_t)HULL_RAW_CLONE(SIGCHLD);
}

/* `text` as `name` in `dir`, the machine's staging tmpfs, cloned as a
 * tree to place once the root is the machine's, read-only unless
 * `writable`. */
static int stage_named(const char *dir, const char *name, const char *text, int writable, int report)
{
	struct mount_attr readonly = { .attr_set = MOUNT_ATTR_RDONLY | MOUNT_ATTR_NOSUID |
	                                           MOUNT_ATTR_NODEV | MOUNT_ATTR_NOEXEC };
	char              path[4300];
	size_t            length = strlen(text);
	int               fd;
	int               tree;

	snprintf(path, sizeof path, "%s/%s", dir, name);
	if (writable)
		readonly.attr_set &= ~(uint64_t)MOUNT_ATTR_RDONLY;
	fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, writable ? 0644 : 0444);
	if (fd < 0 || (writable && fchmod(fd, 0644) != 0) || write(fd, text, length) != (ssize_t)length || close(fd) != 0)
		child_fail(report, "the segments' names");
	tree = open_tree(AT_FDCWD, path, OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC);
	if (tree < 0 || mount_setattr(tree, "", AT_EMPTY_PATH, &readonly, sizeof readonly) != 0)
		child_fail(report, "the segments' names");
	return tree;
}

/* Its (tmpfs ...), as docker's: anyone's to write, and gone with it; those a
 * volume lies in where `holding`, else the others. The path is made above
 * an overlay alone, as a volume's: never in the user's own tree. */
static void mount_tmpfs(const hull_machine *m, int holding, int report)
{
	for (unsigned i = 0u; i < m->tmpfs_count; i++) {
		int holds = 0;

		for (unsigned v = 0u; v < m->volume_count; v++)
			holds |= hull_access_within(m->volume_guest[v], m->tmpfs[i]);
		if (holds != holding)
			continue;
		if (m->overlay && make_path(m->tmpfs[i]) != 0)
			child_fail(report, m->tmpfs[i]);
		if (mount("tmpfs", m->tmpfs[i], "tmpfs", MS_NOSUID | MS_NODEV, m->tmpfs_options[i]) != 0)
			child_fail(report, m->tmpfs[i]);
	}
}

/* Whether `path` is in a (tmpfs ...) or a (scratch ...) place, memory of
 * the machine's own, where what is made is not in the user's tree. */
static int in_tmpfs(const hull_machine *m, const char *path)
{
	for (unsigned i = 0u; i < m->tmpfs_count; i++)
		if (hull_access_within(path, m->tmpfs[i]))
			return 1;
	for (unsigned i = 0u; i < m->scratch_count; i++)
		if (hull_access_within(path, m->scratch[i]))
			return 1;
	return 0;
}

/* (scratch ...): before the volumes where one lies in a place of its, as a
 * tmpfs is, else over them. */
static void mount_scratch(const hull_machine *m, int holding, int report)
{
	const char *failed;
	int         holds = 0;

	for (unsigned i = 0u; i < m->scratch_count; i++)
		for (unsigned v = 0u; v < m->volume_count; v++)
			holds |= hull_access_within(m->volume_guest[v], m->scratch[i]);
	if (m->scratch_count == 0u || holds != holding)
		return;
	for (unsigned i = 0u; i < m->scratch_count && m->overlay; i++)
		if (make_path(m->scratch[i]) != 0)
			child_fail(report, m->scratch[i]);
	if ((failed = hull_access_scratch_mount("", m->scratch, m->scratch_count, m->scratch_size)) != NULL)
		child_fail(report, failed);
}

/* `tree` over `path`, a file of the machine's: made where it is absent or
 * a link and the root's writes are an overlay's, which a link's target
 * outside the machine would not be, and refused where the tree is the
 * user's own -- or, where it is not `required`, left as it is. */
static void place_named(int tree, const char *path, int overlay, int required, int report)
{
	struct stat place;
	char        step[200];

	if (lstat(path, &place) != 0 || !S_ISREG(place.st_mode)) {
		int fd;

		if (!overlay && !required) {
			close(tree);
			return;
		}
		if (lstat(path, &place) == 0 && !S_ISLNK(place.st_mode)) {
			errno = EISDIR;
			snprintf(step, sizeof step, "an addressed segment's names go over %s, which is not "
			         "a file", path);
			child_fail(report, step);
		}
		if (!overlay) {
			errno = ENOENT;
			snprintf(step, sizeof step, "an addressed segment's names go over %s, which is not "
			         "in the machine, and is made only above an overlay", path);
			child_fail(report, step);
		}
		if (make_path("/etc") != 0 || (unlink(path) != 0 && errno != ENOENT) ||
		    (fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644)) < 0)
			child_fail(report, path);
		close(fd);
	}
	snprintf(step, sizeof step, "the segments' names over %s", path);
	if (move_mount(tree, "", AT_FDCWD, path, MOVE_MOUNT_F_EMPTY_PATH) != 0)
		child_fail(report, step);
}

static int write_file(const char *path, const char *text)
{
	int     fd = open(path, O_WRONLY | O_CLOEXEC);
	ssize_t n;

	if (fd < 0)
		return -1;
	n = write(fd, text, strlen(text));
	close(fd);
	return n == (ssize_t)strlen(text) ? 0 : -1;
}

/*
 * The machine's /dev, where its tree has the directory: a tmpfs of its own
 * with the host's null, zero, full, random, urandom and tty bound in, as a
 * user namespace may bind a device but not make one, its pts a devpts of
 * its own and shm a tmpfs. Mounted before the old root goes, from the
 * host's /dev. Without it /dev was the tree's own, empty in an image, so
 * the first `>/dev/null` made a regular file, what was written to it was
 * read back, and a build committed it into its tree.
 */
/* `path`'s directories below the root, as `mkdir -p` makes them. */
static int make_parents(const char *path)
{
	char copy[300];

	if (snprintf(copy, sizeof copy, "%s", path) >= (int)sizeof copy)
		return -1;
	for (char *slash = strchr(copy, '/'); slash != NULL; slash = strchr(slash + 1, '/')) {
		*slash = '\0';
		if (mkdir(copy, 0755) != 0 && errno != EEXIST)
			return -1;
		*slash = '/';
	}
	return 0;
}

/*
 * A USB device that resets, or is flashed, leaves the bus and comes back at
 * a new address, its old node gone and a new one in its place, which qemu
 * follows by port and a node bound in at start does not. So where a chroot
 * machine is given one, its init keeps the host's /dev/bus/usb bound at
 * /dev/.hull-usb -- a mount of its namespace, which a bind needs its source
 * to be -- covered by an empty tmpfs once it holds a descriptor of it. The
 * core watches the kernel's uevents for the device's port and sends the
 * init its old node and its new; the init drops the one and binds the
 * other from beneath the cover, by open_tree() and move_mount(), at its own
 * path. Not followed: a node root mode remade for the user, whose remaking
 * is hull-root's, and a machine whose init is the image's, (init ...),
 * which reads nothing from the core.
 */
#define USB_HIDDEN  ".hull-usb"
#define USB_MESSAGE 64u   /* the old node, then the new, each NUL-padded in 32 */

#ifndef OPEN_TREE_CLONE
#define OPEN_TREE_CLONE 1
#endif
#ifndef MOVE_MOUNT_F_EMPTY_PATH
#define MOVE_MOUNT_F_EMPTY_PATH 0x00000004
#endif

static int usb_hidden = -1;  /* the init's: the host's /dev/bus/usb, under its cover */

static void watch_usb_start(hull_machine *m);
static void unwatch_usb(hull_machine *m);

static int follows_usb(const hull_machine *m)
{
	if (m->init != NULL)
		return 0;
	for (unsigned i = 0u; i < m->device_count; i++)
		if (m->device[i].kind == HULL_DEVICE_USB && m->device[i].host.granted[0] == '\0')
			return 1;
	return 0;
}

/* In the init: the old node dropped and the new bound at its own path.
 * Each a path /dev/bus/usb/BBB/DDD, checked again here. */
static void follow_usb(const char *old, const char *new)
{
	static const char prefix[] = "/dev/bus/usb/";
	int               tree;

	for (int i = 0; i < 2; i++) {
		const char *p = i == 0 ? old : new;

		if (strncmp(p, prefix, sizeof prefix - 1u) != 0 || strlen(p) != 20u ||
		    strspn(p + 13, "0123456789") != 3u || p[16] != '/' ||
		    strspn(p + 17, "0123456789") != 3u)
			return;
	}
	if (usb_hidden < 0 || strcmp(old, new) == 0 || chdir("/") != 0)
		return;
	if (umount2(old + 1, MNT_DETACH) == 0)
		unlink(old + 1);
	{
		int fd;

		if (make_parents(new + 1) != 0 ||
		    (fd = open(new + 1, O_WRONLY | O_CREAT | O_CLOEXEC, 0600)) < 0)
			return;
		close(fd);
	}
	tree = (int)syscall(SYS_open_tree, usb_hidden, new + 13,
	                    (unsigned)OPEN_TREE_CLONE | (unsigned)O_CLOEXEC);
	if (tree < 0 ||
	    syscall(SYS_move_mount, tree, "", AT_FDCWD, new + 1, MOVE_MOUNT_F_EMPTY_PATH) != 0)
		unlink(new + 1);
	if (tree >= 0)
		close(tree);
}

/*
 * The host's devices the machine is given, (devices ...): each node bound
 * at its own path in the machine's /dev, as null is, and a path the spec
 * gave under /dev that is a link to it, as /dev/serial/by-id is, made a
 * link there too, so a program finds the device where it would on the
 * host.
 */
static void bind_devices(const hull_machine *m, int report)
{
	int vfio = 0;

	for (unsigned i = 0u; i < m->device_count; i++)
		vfio = vfio || m->device[i].kind == HULL_DEVICE_PCI;
	/* A PCI device's group node wants VFIO's container node beside it. */
	if (vfio) {
		int fd;

		if (make_parents("dev/vfio/vfio") != 0 ||
		    (fd = open("dev/vfio/vfio", O_WRONLY | O_CREAT | O_CLOEXEC, 0600)) < 0 ||
		    close(fd) != 0 || mount(HULL_VFIO, "dev/vfio/vfio", NULL, MS_BIND, NULL) != 0)
			child_fail(report, "binding /dev/vfio/vfio into /dev");
	}
	/* A USB device is followed when it comes back at a new address
	 * (follow_usb()): the host's /dev/bus/usb is bound where only the init
	 * reaches it, covered once it holds a descriptor of it. */
	if (follows_usb(m) &&
	    (mkdir("dev/" USB_HIDDEN, 0) != 0 ||
	     mount("/dev/bus/usb", "dev/" USB_HIDDEN, NULL, MS_BIND | MS_REC, NULL) != 0))
		child_fail(report, "binding the host's USB nodes where a device is followed");
	for (unsigned i = 0u; i < m->device_count; i++) {
		const hull_hostdev *host = &m->device[i].host;
		char                path[300];
		int                 fd;

		snprintf(path, sizeof path, "dev/%s", host->node + 5);
		if (make_parents(path) != 0 ||
		    (fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0600)) < 0 || close(fd) != 0 ||
		    mount(host->granted[0] != '\0' ? host->granted : host->node, path, NULL, MS_BIND,
		          NULL) != 0)
			child_fail(report, "binding a device of (devices ...) into /dev");
		if (strncmp(host->named, "/dev/", 5u) == 0) {
			snprintf(path, sizeof path, "dev/%s", host->named + 5);
			if (make_parents(path) != 0 || symlink(host->node, path) != 0)
				child_fail(report, "a link in /dev to a device of (devices ...)");
		}
	}
}

static void make_dev(const hull_machine *m, int report)
{
	static const char *const nodes[] = { "null", "zero", "full", "random", "urandom", "tty" };
	static const char *const links[][2] = {
		{ "fd", "/proc/self/fd" }, { "stdin", "/proc/self/fd/0" },
		{ "stdout", "/proc/self/fd/1" }, { "stderr", "/proc/self/fd/2" },
		{ "ptmx", "pts/ptmx" },
	};
	char path[64];

	if (mount("tmpfs", "dev", "tmpfs", MS_NOSUID | MS_NOEXEC, "mode=0755,size=1m") != 0)
		child_fail(report, "mounting /dev");
	for (size_t i = 0u; i < sizeof nodes / sizeof nodes[0]; i++) {
		char host[64];
		int  fd;

		snprintf(path, sizeof path, "dev/%s", nodes[i]);
		snprintf(host, sizeof host, "/dev/%s", nodes[i]);
		fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
		if (fd < 0 || close(fd) != 0 || mount(host, path, NULL, MS_BIND, NULL) != 0)
			child_fail(report, "binding a device into /dev");
	}
	for (size_t i = 0u; i < sizeof links / sizeof links[0]; i++) {
		snprintf(path, sizeof path, "dev/%s", links[i][0]);
		if (symlink(links[i][1], path) != 0)
			child_fail(report, "a link in /dev");
	}
	if (mkdir("dev/pts", 0755) != 0 || mkdir("dev/shm", 01777) != 0)
		child_fail(report, "a directory in /dev");
	/* A devpts of the machine's own, for a pty it opens; a kernel that
	 * refuses one to a user namespace leaves the directory empty. */
	if (mount("devpts", "dev/pts", "devpts", MS_NOSUID | MS_NOEXEC,
	          "newinstance,ptmxmode=0666,mode=0620") != 0)
		errno = 0;
	if (mount("tmpfs", "dev/shm", "tmpfs", MS_NOSUID | MS_NODEV, m->shm_options) != 0)
		child_fail(report, "mounting /dev/shm");
	bind_devices(m, report);
}

/* The topmost of the overlay's lower layers holding `relative`, as layer()
 * has them in the working directory: what it is, in `st`; 0 where none
 * does. */
static int lower_entry(const hull_machine *m, const char *relative, struct stat *st)
{
	char path[4400];

	for (unsigned i = m->layer_count + 1u; i > 0u; i--) {
		if (i == 1u)
			snprintf(path, sizeof path, "lower/%s", relative);
		else
			snprintf(path, sizeof path, "lower%u/%s", i - 1u, relative);
		if (lstat(path, st) == 0)
			return 1;
	}
	return 0;
}

/* Whether a volume is a file of the host's, as docker's may be, and not a
 * directory: one that is not there is left to the mount to refuse. */
static int is_file(const char *path)
{
	struct stat st;

	return stat(path, &st) == 0 && !S_ISDIR(st.st_mode);
}

/*
 * What hull makes at the guest path `path` -- an empty file where `file`,
 * else a directory -- made in the overlay's upper layer `upper` before the
 * overlay is mounted, where the lower layers do not hold it: so it is
 * never made in the merged tree, which would copy the directory above it
 * up with its owner, and fail EOVERFLOW where the namespace does not map
 * that owner -- a tree in a setgid shared directory, its directories in
 * the group of the directory. Each directory above it the lowers hold is
 * made in the upper with their mode, so it is what it was but for the
 * owner, which the namespace could not show anyway. A file is made over
 * a link, as place_named() did; a directory never is, a link at a guest
 * path being followed inside the machine. Where something stands in the
 * way, or cannot be made, it is left to the merged tree as before.
 */
static void stage_upper(const hull_machine *m, const char *upper, const char *path, int file)
{
	char        relative[4200];
	char        made[4400];
	struct stat st;
	size_t      end = 0u;

	snprintf(relative, sizeof relative, "%s", path + strspn(path, "/"));
	if (relative[0] == '\0')
		return;
	/* Up to the first the lowers do not hold as a directory: below a
	 * directory the upper has, nothing is copied up. */
	for (;;) {
		char *slash = strchr(relative + end, '/');
		int   last = slash == NULL;

		if (!last)
			*slash = '\0';
		if (!lower_entry(m, relative, &st)) {
			if (!last)
				*slash = '/';
			break;
		}
		if (last) {
			if (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode) || !file || !S_ISLNK(st.st_mode))
				return;
			break;
		}
		if (!S_ISDIR(st.st_mode))
			return;
		*slash = '/';
		end = (size_t)(slash - relative) + 1u;
	}
	/* Nothing the lowers hold above it: it is made at the root, which is
	 * the upper's own. */
	if (end == 0u)
		return;
	/* Each directory the lowers hold, then the rest as make_path() would. */
	for (size_t at = 0u;;) {
		char *slash = strchr(relative + at, '/');

		if (slash != NULL)
			*slash = '\0';
		snprintf(made, sizeof made, "%s/%s", upper, relative);
		if (slash == NULL) {
			if (file)
				close(open(made, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0644));
			else
				mkdir(made, 0755);
			return;
		}
		if (lower_entry(m, relative, &st) && S_ISDIR(st.st_mode)) {
			if (mkdir(made, st.st_mode & 07777) == 0)
				chmod(made, st.st_mode & 07777);
		} else if (mkdir(made, 0755) != 0 && errno != EEXIST) {
			return;
		}
		*slash = '/';
		at = (size_t)(slash - relative) + 1u;
	}
}

/*
 * The directory as an overlay, in the machine's own mount namespace: a
 * clone of it beneath, and above it a tmpfs, which goes with the machine.
 * The clone is taken first, then the tmpfs is mounted over the
 * directory's own path, so the layers need no other place on the host;
 * the overlay is mounted at merged/ there, which becomes the root. The
 * paths given to overlayfs are relative, so a comma or a colon in the
 * directory's path cannot change the mount's options. The upper layer's
 * top takes the directory's mode, so / is what it is in place.
 *
 * A change to a file copies it up, and its parents, keeping their owners;
 * one the namespace does not map cannot be, and the change fails with
 * EOVERFLOW where in place it would have worked.
 */
static void serve_composefs(const hull_machine *m, int report);

static void layer(const hull_machine *m, int report)
{
	struct stat lower = { .st_mode = S_IFDIR | 0755 };
	int         tree = m->composefs != NULL ? -1 :
	                   open_tree(AT_FDCWD, m->root, OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC);
	int         layers[MAX_VOLUMES];
	int         kept = -1;
	char        options[8800u + 16u * MAX_VOLUMES];
	char        upper_dir[4200] = "upper";
	char        work_dir[4200] = "work";
	size_t      at;

	/* A directory with mounts beneath it, the host's / above all: neither
	 * this clone nor the overlay is a user namespace's to make, since
	 * either would uncover what they hide. */
	if (tree < 0 && m->composefs == NULL && errno == EINVAL)
		child_refuse(report, "the source has other filesystems mounted beneath it, and an overlay over "
		                     "one is root's to make: for the host's own programs, a directory of its "
		                     "own with /usr and /etc as read-only volumes");
	if (m->composefs == NULL && (tree < 0 || fstat(tree, &lower) != 0))
		child_fail(report, "the overlay's lower layer");
	/* Every layer cloned while its path is still the host's, before the
	 * tmpfs goes over the directory's. */
	for (unsigned i = 0u; i < m->layer_count; i++)
		if ((layers[i] = open_tree(AT_FDCWD, m->layer_path[i],
		                           OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC)) < 0)
			child_fail(report, "a layer");
	/* overlayfs wants the upper and its work directory on one mount, so the
	 * directory holding both is cloned, once, and they are named in it. */
	if (m->upper != NULL) {
		char        parent[4200];
		const char *slash = strrchr(m->upper, '/');

		snprintf(parent, sizeof parent, "%.*s", slash != NULL && slash != m->upper ?
		         (int)(slash - m->upper) : 1, slash != NULL ? m->upper : ".");
		snprintf(upper_dir, sizeof upper_dir, "kept/%s", slash != NULL ? slash + 1 : m->upper);
		snprintf(work_dir, sizeof work_dir, "kept/%s", strrchr(m->upper_work, '/') != NULL ?
		         strrchr(m->upper_work, '/') + 1 : m->upper_work);
		/* The work directory is hull's, made here: the user's own group and
		 * not setgid, though its parent may be setgid to another, since
		 * overlayfs refuses a work directory of a group the namespace does
		 * not map, EPERM, which is what one inherited from a shared setgid
		 * directory is. The upper itself it takes in any group. */
		if (strpbrk(upper_dir, ",:") != NULL ||
		    (mkdir(m->upper, 0755) != 0 && errno != EEXIST) ||
		    (mkdir(m->upper_work, 0700) != 0 && errno != EEXIST) ||
		    chown(m->upper_work, (uid_t)-1, 0) != 0 || chmod(m->upper_work, 0700) != 0 ||
		    (kept = open_tree(AT_FDCWD, parent, OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC)) < 0)
			child_fail(report, "the overlay's upper layer, kept");
	}
	/* A composefs root's place is in the machine's directory, which a
	 * staging tmpfs may since have covered: made again there. */
	if (m->composefs != NULL && mkdir(m->root, 0700) != 0 && errno != EEXIST)
		child_fail(report, "the composefs root's place");
	if (mount("tmpfs", m->root, "tmpfs", 0u, "mode=0700") != 0 || chdir(m->root) != 0 ||
	    mkdir("lower", 0700) != 0 || mkdir("upper", 0700) != 0 ||
	    mkdir("work", 0700) != 0 || mkdir("merged", 0700) != 0)
		child_fail(report, "the overlay's tmpfs");
	if (m->composefs != NULL)
		serve_composefs(m, report);
	else if (move_mount(tree, "", AT_FDCWD, "lower", MOVE_MOUNT_F_EMPTY_PATH) != 0)
		child_fail(report, "the overlay's lower layer");
	if (tree >= 0)
		close(tree);
	for (unsigned i = 0u; i < m->layer_count; i++) {
		char name[32];

		snprintf(name, sizeof name, "lower%u", i + 1u);
		if (mkdir(name, 0700) != 0 ||
		    move_mount(layers[i], "", AT_FDCWD, name, MOVE_MOUNT_F_EMPTY_PATH) != 0)
			child_fail(report, "a layer");
		close(layers[i]);
	}
	if (kept >= 0) {
		/* The user's own directory: its mode is its own, not the source's. */
		if (mkdir("kept", 0700) != 0 ||
		    move_mount(kept, "", AT_FDCWD, "kept", MOVE_MOUNT_F_EMPTY_PATH) != 0)
			child_fail(report, "the overlay's upper layer, kept");
		close(kept);
	} else if (chmod("upper", lower.st_mode & 07777) != 0) {
		/* No chown: the namespace maps the user and the user's group, to
		 * root, who made upper/, so the directory's owner and group are
		 * root's here already or are not mapped and cannot be given. */
		child_fail(report, "the overlay's upper layer");
	}
	/* What hull makes in the tree: its siblings' names and its resolver
	 * over /etc, and the volumes' guest paths. */
	if (m->hosts != NULL)
		stage_upper(m, upper_dir, "/etc/hosts", 1);
	if (m->resolver != NULL)
		stage_upper(m, upper_dir, "/etc/resolv.conf", 1);
	for (unsigned i = 0u; i < m->volume_count; i++)
		stage_upper(m, upper_dir, m->volume_guest[i],
		            m->volume_host[i] != NULL && is_file(m->volume_host[i]));
	/* The topmost lower layer first: the last of (layers ...), down to the
	 * source. */
	at = (size_t)snprintf(options, sizeof options, "lowerdir=");
	for (unsigned i = m->layer_count; i > 0u; i--)
		at += (size_t)snprintf(options + at, sizeof options - at, "lower%u:", i);
	snprintf(options + at, sizeof options - at, "lower,upperdir=%s,workdir=%s,userxattr",
	         upper_dir, work_dir);
	if (mount("overlay", "merged", "overlay", 0u, options) != 0)
		child_fail(report, "mounting the overlay");
}

/*
 * Close every descriptor from 3 up but those in `keep`. The init and the
 * exec helper are forked from the process running the engine and never
 * exec, so they would otherwise hold whatever it had open: its sockets,
 * its lock, and the far end of a stdin pipe, which then never reached
 * EOF. close_range() over the gaps allocates nothing, which matters in a
 * child forked from a threaded process.
 */
static void close_others(int *keep, unsigned n)
{
	unsigned from = 3u;

	for (unsigned i = 1u; i < n; i++)
		for (unsigned j = i; j > 0u && keep[j - 1u] > keep[j]; j--) {
			int t = keep[j];

			keep[j] = keep[j - 1u];
			keep[j - 1u] = t;
		}
	for (unsigned i = 0u; i < n; i++) {
		if (keep[i] < 3)
			continue;
		if ((unsigned)keep[i] > from)
			close_range(from, (unsigned)keep[i] - 1u, 0);
		from = (unsigned)keep[i] + 1u;
	}
	close_range(from, ~0u, 0);
}

static void composefs_ready(void *context)
{
	const int *fd = context;

	if (write(*fd, "\001", 1u) != 1)
		_exit(127);
}

/*
 * A composefs tree's FUSE mount at lower/, in the init's own user and
 * mount namespaces, which may mount FUSE as no namespace may EROFS: the
 * init mounts /dev/fuse there, and a child of it serves the tree from the
 * store (storefs.h) for as long as the mount lasts -- through the pivot,
 * the overlay holding it -- dying with the init where it outlives it.
 * The child keeps the FUSE descriptor and the pipe it says it is ready
 * on, and nothing else of the init's, so its report reaches EOF.
 */
static void serve_composefs(const hull_machine *m, int report)
{
	int     fuse = open("/dev/fuse", O_RDWR | O_CLOEXEC);
	int     ready[2];
	char    options[160];
	char    said[300];
	ssize_t n;
	pid_t   server;

	if (fuse < 0)
		child_fail(report, "a composefs root is served by FUSE, and /dev/fuse");
	snprintf(options, sizeof options,
	         "fd=%d,rootmode=40755,user_id=0,group_id=0,allow_other,default_permissions", fuse);
	if (mount("hull", "lower", "fuse.hull", MS_RDONLY | MS_NOSUID | MS_NODEV, options) != 0)
		child_fail(report, "mounting the stored tree by FUSE");
	if (pipe2(ready, O_CLOEXEC) != 0)
		child_fail(report, "the stored tree's server");
	if ((server = bare_fork()) < 0)
		child_fail(report, "the stored tree's server");
	if (server == 0) {
		int keep[2] = { fuse, ready[1] };

		close_others(keep, 2u);
		prctl(PR_SET_PDEATHSIG, SIGKILL);
		if (hull_storefs_serve(m->cfs_store, m->cfs_pack ? NULL : m->cfs_hex, fuse, m->verity,
		                       composefs_ready, &ready[1], said,
		                       sizeof said) != 0) {
			if (write(ready[1], said, strlen(said)) < 0)
				_exit(127);
			_exit(127);
		}
		_exit(0);
	}
	close(ready[1]);
	close(fuse);
	n = read(ready[0], said, sizeof said - 1u);
	close(ready[0]);
	if (n != 1 || said[0] != '\001') {
		said[n > 0 ? n : 0] = '\0';
		child_refuse(report, n > 0 ? said : "the stored tree's server did not start");
	}
}

static volatile sig_atomic_t pending;

static void hold(int signal)
{
	pending = signal;
}

/* What a stop, `hull kill` or an exec's frontend sends, passed on. */
static const int forwarded[] = { SIGTERM, SIGINT, SIGHUP, SIGQUIT, SIGUSR1, SIGUSR2 };

/* Those and SIGCHLD held back, into `held`, the mask before into `was`:
 * a wait that lets them in itself, ppoll() or sigwaitinfo(), cannot miss
 * one that comes between the look at what has come and the wait. */
static void hold_back(sigset_t *held, sigset_t *was)
{
	sigemptyset(held);
	sigaddset(held, SIGCHLD);
	for (unsigned i = 0u; i < sizeof forwarded / sizeof forwarded[0]; i++)
		sigaddset(held, forwarded[i]);
	sigprocmask(SIG_BLOCK, held, was);
}

/*
 * The machine's PID 1. Everything up to the workload's exec happens here,
 * so the workload inherits it; then the workload runs as PID 2 and this
 * waits. Until 2026-12-16 a signal that landed between the look at
 * `pending` and the wait was passed on only at the next wakeup, which a
 * quiet workload never gave: a stop then took its whole timeout, and a
 * workload whose SIGCHLD landed there had ended and was never said to.
 */
/* The init's relaying, past the workload's start. Static, since the init
 * is forked from a threaded process and must not allocate. */
static volatile sig_atomic_t child_ended;
static uint8_t               relay_held[HELD_LIMIT];
static size_t                relay_length;

static void note_child(int signal)
{
	(void)signal;
	child_ended = 1;
}

/* All of `n` bytes to `fd`, through EINTR, forwarding a pending signal
 * meanwhile, those relay() holds back let in for it. 0, or -1 once the
 * core has gone. */
static int relay_write(int fd, const void *bytes, size_t n, pid_t workload)
{
	const uint8_t *at = bytes;
	sigset_t       none, held;
	int            gone = 0;

	sigemptyset(&none);
	sigprocmask(SIG_SETMASK, &none, &held);
	while (n > 0u && !gone) {
		ssize_t wrote = write(fd, at, n);

		if (pending != 0) {
			kill(workload, (int)pending);
			pending = 0;
		}
		if (wrote < 0 && errno == EINTR)
			continue;
		gone = wrote <= 0;
		if (!gone) {
			at += wrote;
			n -= (size_t)wrote;
		}
	}
	sigprocmask(SIG_SETMASK, &held, NULL);
	return gone ? -1 : 0;
}

static int send_frame(int fd, int kind, int which, const void *bytes, size_t n, pid_t workload)
{
	frame f = { (uint8_t)kind, (uint8_t)which, { 0u, 0u }, (uint32_t)n };

	return relay_write(fd, &f, sizeof f, workload) != 0 ||
	       relay_write(fd, bytes, n, workload) != 0 ? -1 : 0;
}

/* Held for a core to come: whole frames, the oldest dropped first. */
static void relay_hold(int which, const uint8_t *bytes, size_t n)
{
	frame  f = { 'd', (uint8_t)which, { 0u, 0u }, (uint32_t)n };
	size_t record = sizeof f + n;
	size_t at = 0u;

	if (record > HELD_LIMIT)
		return;
	while (relay_length - at + record > HELD_LIMIT) {
		frame old;

		memcpy(&old, relay_held + at, sizeof old);
		at += sizeof old + old.length;
	}
	memmove(relay_held, relay_held + at, relay_length - at);
	relay_length -= at;
	memcpy(relay_held + relay_length, &f, sizeof f);
	memcpy(relay_held + relay_length + sizeof f, bytes, n);
	relay_length += record;
}

/*
 * The init once the workload runs: the workload's pipes read into frames
 * to the core, until the workload is reaped and its pipes have nothing
 * more to give; then its end, and the init leaves, which ends the
 * namespace. With no core, as under keep after the core has gone, what
 * the pipes carry is held, and the end waits for a core: the listener's
 * next connection is the core taking the machine back, and is given what
 * was held first.
 */
/* (export PATH)'s file, opened before the pivot, so the user's, or -1. */
static int export_fd = -1;

/* (owners PATH)'s list, opened before the pivot too: given back in the
 * merged root, under "/" once the root is the namespace's. */
static int owners_fd = -1;

static int export_sink(void *context, const uint8_t *data, size_t n)
{
	(void)context;
	while (n > 0u) {
		ssize_t wrote = write(export_fd, data, n);

		if (wrote < 0 && errno == EINTR)
			continue;
		if (wrote <= 0)
			return -1;
		data += wrote;
		n -= (size_t)wrote;
	}
	return 0;
}

/* Seconds the image's own shutdown is given before the namespace is
 * ended regardless, as a vm's agent gives it (agent/agent.c). */
#define SHUTDOWN_GRACE 20

/* The name hull's init goes by once it is PID 1's child, which is how the
 * engine finds it to signal (signal_init). */
#define HANDED_NAME "hull-init"

static int handed;  /* this init is PID 1's child, the image's init PID 1 */

/*
 * (init PATH), as on a vm (section 4.11): PID 1 becomes the image's init
 * and this one goes on in a child of it, the reaper of what it starts,
 * relaying the workload as it did. PID 1's signals are given back and
 * every descriptor of this one's closed on its exec, so the image's init
 * holds nothing of hull's; should the exec fail, PID 1 reaps for ever
 * rather than end the machine under its workload. Before any handler is
 * set, so none is given to the image's init.
 */
static void hand_over(const hull_machine *m, int report)
{
	pid_t   agent;
	int     execed[2];
	char    failed;
	ssize_t got;

	if (access(m->init, X_OK) != 0)
		child_fail(report, "the machine has no init it can run at its (init ...) path");
	if (pipe2(execed, O_CLOEXEC) != 0)
		child_fail(report, "pipe");
	agent = bare_fork();
	if (agent < 0)
		child_fail(report, "fork");
	if (agent > 0) {
		char *const argv[] = { m->init, NULL };
		/* systemd's container interface, which it and OpenRC read to know
		 * they are not a host's: no kernel of their own to set up. */
		char *const envp[] = { (char *)"container=hull", NULL };
		sigset_t    none;

		close(execed[0]);
		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);
		syscall(SYS_close_range, 3u, ~0u, CLOSE_RANGE_CLOEXEC);
		execve(m->init, argv, envp);
		if (write(execed[1], "x", 1u) != 1) {
			/* hull's init reads the pipe's end alone, and goes on */
		}
		close(execed[1]);
		for (;;)
			if (wait(NULL) < 0)
				pause();
	}
	/* Not before the image's init is PID 1: its exec closes the pipe,
	 * and a failed one says so on it. Without the wait the workload ran
	 * while PID 1 was still hull's, and saw it there. */
	close(execed[1]);
	while ((got = read(execed[0], &failed, 1u)) < 0 && errno == EINTR)
		;
	close(execed[0]);
	if (got > 0)
		child_fail(report, "the image's init could not be run as PID 1");
	handed = 1;
	prctl(PR_SET_CHILD_SUBREAPER, 1L, 0L, 0L, 0L);
	prctl(PR_SET_NAME, HANDED_NAME, 0L, 0L, 0L);
}

/*
 * The workload has ended and said so: the machine goes. Handed over, the
 * image's own shutdown is asked for, /sbin/poweroff, which every init of
 * note answers, so what it started ends as it would; after the grace the
 * namespace is ended regardless, reboot() from inside a PID namespace
 * ending its PID 1.
 */
static void finish(void)
{
	if (handed) {
		pid_t asked = bare_fork();

		if (asked == 0) {
			char *const argv[] = { "poweroff", NULL };
			sigset_t    none;

			sigemptyset(&none);
			sigprocmask(SIG_SETMASK, &none, NULL);
			execv("/sbin/poweroff", argv);
			_exit(127);
		}
		for (int i = 0; i < SHUTDOWN_GRACE * 4; i++) {
			struct timespec quarter = { 0, 250000000L };

			nanosleep(&quarter, NULL);
		}
		reboot(RB_POWER_OFF);
	}
	_exit(0);
}

/* The merged root as engine/tree.c's tar, its own mount alone, so no
 * /proc, volume or secret, each owner as this namespace sees it, which
 * is what keeps an owner of the subordinate range off the user's disk.
 * A failure empties the file, which no commit takes, says why on the
 * workload's stderr, and makes the end 125. */
static void export_tree(int conn, int *status, pid_t workload)
{
	char detail[512] = "";

	if (export_fd < 0)
		return;
	if (hull_tree_tar_fs("/", 1, export_sink, NULL, detail, sizeof detail) != 0 ||
	    fsync(export_fd) != 0) {
		char said[600];
		int  n = snprintf(said, sizeof said, "hull: export: %s\n",
		                  detail[0] != '\0' ? detail : strerror(errno));

		if (ftruncate(export_fd, 0) != 0) {
			/* nothing more can be done; the status says it */
		}
		if (conn >= 0 && n > 0)
			send_frame(conn, 'd', 2, said, (size_t)n, workload);
		*status = 125 << 8;
	}
	close(export_fd);
	export_fd = -1;
}

static void relay(int conn, int listener, int out, int err, pid_t workload)
{
	uint8_t buffer[16384];
	char    said[USB_MESSAGE];   /* the core's message, as far as it has come */
	size_t  heard = 0u;
	int     status = 0;
	int     ended = 0;
	sigset_t held;
	sigset_t waiting;

	/* Held outside ppoll() and relay_write(), which a full socket blocks. */
	hold_back(&held, &waiting);
	for (;;) {
		struct pollfd fds[4] = { { out, POLLIN, 0 }, { err, POLLIN, 0 },
		                         { conn, POLLIN, 0 }, { conn < 0 ? listener : -1, POLLIN, 0 } };
		int           which;
		pid_t         reaped;
		int           s;

		if (pending != 0) {
			kill(workload, (int)pending);
			pending = 0;
		}
		child_ended = 0;
		while ((reaped = waitpid(-1, &s, WNOHANG)) > 0)
			if (reaped == workload) {
				status = s;
				ended = 1;
			}
		/* Ended, and its pipes drained or held open only by an orphan,
		 * which the namespace's end takes: the end is said. */
		if (ended) {
			int idle = poll(fds, 2u, 0) == 0 || (out < 0 && err < 0);

			if (idle)
				export_tree(conn, &status, workload);
			if (idle && conn >= 0 &&
			    send_frame(conn, 'x', 0, &status, sizeof status, workload) == 0)
				finish();
			if (idle && listener < 0)
				finish();
		}
		{
			const struct timespec while_ended = { 0, 200000000L };

			if (ppoll(fds, 4u, ended ? &while_ended : NULL, &waiting) < 0) {
				if (errno == EINTR)
					continue;
				_exit(126);
			}
		}
		for (which = 1; which <= 2; which++) {
			struct pollfd *f = &fds[which - 1];
			int           *fd = which == 1 ? &out : &err;
			ssize_t        n;

			if (*fd < 0 || f->revents == 0)
				continue;
			n = read(*fd, buffer, sizeof buffer);
			if (n < 0 && errno == EINTR)
				continue;
			if (n <= 0) {
				close(*fd);
				*fd = -1;
				continue;
			}
			if (conn >= 0 && send_frame(conn, 'd', which, buffer, (size_t)n, workload) != 0) {
				close(conn);
				conn = -1;
			}
			if (conn < 0 && listener >= 0)
				relay_hold(which, buffer, (size_t)n);
		}
		/* The core says one thing on this socket, a USB device's new
		 * node (follow_usb()); readable and nothing read is its end. */
		if (conn >= 0 && fds[2].revents != 0) {
			ssize_t n = read(conn, said + heard, sizeof said - heard);

			if (n <= 0 && !(n < 0 && errno == EINTR)) {
				close(conn);
				conn = -1;
				heard = 0u;
			} else if (n > 0 && (heard += (size_t)n) == sizeof said) {
				said[31] = '\0';
				said[63] = '\0';
				follow_usb(said, said + 32);
				heard = 0u;
			}
		}
		if (conn < 0 && listener >= 0 && fds[3].revents != 0) {
			conn = accept4(listener, NULL, NULL, SOCK_CLOEXEC);
			if (conn >= 0 && relay_write(conn, relay_held, relay_length, workload) != 0) {
				close(conn);
				conn = -1;
			} else if (conn >= 0) {
				relay_length = 0u;
			}
		}
		if (conn < 0 && listener < 0 && out < 0 && err < 0 && !ended)
			continue;  /* the core went and nothing is kept: the death signal comes */
	}
}

/* How deep and how far unmapped_owner() looks: a tree's own top, where
 * its owners are set, without reading a whole distribution's files. */
#define OWNER_DEPTH   3u
#define OWNER_ENTRIES 20000u

/* Under the directory `fd`, its path `path`, the first entry -- itself,
 * then what it holds to OWNER_DEPTH -- whose owner or group the machine
 * cannot map (hull_id_mapped()), the tree's top aside: 1 with its path, the id and which kind
 * in `found`, `id` and `group`; 0 where none is. `fd` is closed. */
static int unmapped_owner(int fd, char *path, size_t cap, unsigned depth, unsigned *seen,
                          uid_t uid, gid_t gid, int many, unsigned long *id, int *group)
{
	struct stat    self;
	DIR           *dir;
	struct dirent *entry;
	size_t         length = strlen(path);
	int            found = 0;

	if (fstat(fd, &self) != 0) {
		close(fd);
		return 0;
	}
	/* Not the tree's own top, whose upper is hull's, never copied up. */
	if (depth != 0u && (!hull_id_mapped(0, self.st_uid, uid, gid, many) ||
	                    !hull_id_mapped(1, self.st_gid, uid, gid, many))) {
		*group = hull_id_mapped(0, self.st_uid, uid, gid, many);
		*id    = *group ? (unsigned long)self.st_gid : (unsigned long)self.st_uid;
		close(fd);
		return 1;
	}
	if (depth >= OWNER_DEPTH || (dir = fdopendir(fd)) == NULL) {
		close(fd);
		return 0;
	}
	while (!found && *seen < OWNER_ENTRIES && (entry = readdir(dir)) != NULL) {
		struct stat each;

		if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
			continue;
		(*seen)++;
		if (fstatat(dirfd(dir), entry->d_name, &each, AT_SYMLINK_NOFOLLOW) != 0)
			continue;
		snprintf(path + length, cap - length, "%s%s", length > 1u ? "/" : "", entry->d_name);
		if (S_ISDIR(each.st_mode)) {
			int sub = openat(dirfd(dir), entry->d_name,
			                 O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);

			if (sub >= 0)
				found = unmapped_owner(sub, path, cap, depth + 1u, seen, uid, gid, many,
				                       id, group);
		} else if (!hull_id_mapped(0, each.st_uid, uid, gid, many) ||
		           !hull_id_mapped(1, each.st_gid, uid, gid, many)) {
			*group = hull_id_mapped(0, each.st_uid, uid, gid, many);
			*id    = *group ? (unsigned long)each.st_gid : (unsigned long)each.st_uid;
			found  = 1;
		}
		if (!found)
			path[length] = '\0';
	}
	closedir(dir);
	return found;
}

/*
 * What a machine above an overlay is told of its tree, into `out`, or ""
 * : the first owner in the source or a layer the machine cannot map,
 * which the overlay refuses to copy up, so that a write there fails with
 * EOVERFLOW, "Value too large for defined data type", and nothing says
 * why. Found in this workspace's own trees, whose directories are the
 * group users and setgid, where the user's primary group is its own. The
 * line in /etc/subuid or /etc/subgid that would map the id is named;
 * hull maps what such a line grants as itself (hull_map_many()).
 */
static void owner_notice(const hull_machine *m, uid_t uid, gid_t gid, char *out, size_t cap)
{
	const char *trees[1u + MAX_VOLUMES];
	unsigned    count = 0u;

	out[0] = '\0';
	if (!m->overlay)
		return;
	/* A composefs tree's owners are its manifest's, served as they are. */
	if (m->composefs == NULL)
		trees[count++] = m->root;
	for (unsigned i = 0u; i < m->layer_count; i++)
		trees[count++] = m->layer_path[i];
	for (unsigned i = 0u; i < count; i++) {
		char           path[4096] = "/";
		unsigned       seen = 0u;
		unsigned long  id = 0u;
		int            group = 0;
		int            fd = trees[i] != NULL ?
		                    open(trees[i], O_RDONLY | O_DIRECTORY | O_CLOEXEC) : -1;
		struct passwd *me = getpwuid(uid);

		if (fd < 0 ||
		    !unmapped_owner(fd, path, sizeof path, 0u, &seen, uid, gid, m->many, &id, &group))
			continue;
		if (id == 0u)
			snprintf(out, cap, "hull: %s %s owns %.400s in the tree, the host's root, which no "
			         "machine of a user's maps: a write there under (mutable overlay) fails, "
			         "Value too large for defined data type\n", group ? "group" : "user",
			         "0", path);
		else
			snprintf(out, cap, "hull: %s %lu owns %.400s in the tree and is not mapped into the "
			         "machine: a write there under (mutable overlay) fails, Value too large "
			         "for defined data type; the line `%s:%lu:1` in %s maps it, a "
			         "one-time setting for the host's owner\n", group ? "group" : "user", id,
			         path, me != NULL ? me->pw_name : "USER", id,
			         group ? "/etc/subgid" : "/etc/subuid");
		return;
	}
}

/*
 * The machine's NICs on its segments, eth0, eth1, ..., each a tap in its
 * own network namespace with the MAC hull_access_segment_mac() gives it,
 * left down, as a vm's are until its workload brings them up; and the
 * relay between them and their ports, forked here. The init keeps neither.
 */
static void join_segments(const hull_machine *m, int report)
{
	hull_nic    nics[MAX_SEGMENTS];
	int         tap[MAX_SEGMENTS];
	pid_t       relayer;
	const char *failed;

	/* After pasta's eth0 under NAT, as after passt's on a vm. */
	for (unsigned i = 0u; i < m->segment_count; i++) {
		hull_nic *nic = &nics[i];

		memset(nic, 0, sizeof *nic);
		snprintf(nic->name, sizeof nic->name, "eth%u", i + (m->nat || m->bridge ? 1u : 0u));
		hull_access_segment_mac(m->address_text, m->segment[i], i, nic->mac);
		memcpy(nic->address, m->segment_address[i], sizeof nic->address);
		nic->prefix = m->segment_prefix[i];
		memcpy(nic->address6, m->segment_address6[i], sizeof nic->address6);
		nic->prefix6 = m->segment_prefix6[i];
		nic->gateway = m->segment_gateway[i];
	}
	/* A default route already, its own, under NAT or on a bridge. */
	if ((failed = hull_nic_join(nics, m->segment_count, m->nat || m->bridge, m->nat || m->bridge,
	                            tap)) != NULL)
		child_fail(report, failed);
	relayer = bare_fork();
	if (relayer < 0)
		child_fail(report, "the segments' relay");
	if (relayer == 0) {
		int keep[2u * MAX_SEGMENTS];

		for (unsigned i = 0u; i < m->segment_count; i++) {
			keep[2u * i] = tap[i];
			keep[2u * i + 1u] = m->segment_fd[i];
		}
		close_others(keep, 2u * m->segment_count);
		hull_nic_relay(tap, m->segment_fd, m->segment_count);
		_exit(0);
	}
	for (unsigned i = 0u; i < m->segment_count; i++) {
		close(tap[i]);
		close(m->segment_fd[i]);
	}
}

/* Words to the workload's stderr, which the frontend shows. */
static void say_stderr(const char *text)
{
	if (write(2, text, strlen(text)) < 0) {
		/* its stderr is gone; nothing to tell */
	}
}

/*
 * (graphics_card (memory SIZE)): its memory asked of dirigent on `card`,
 * the init's connection, and again every five seconds while others have
 * it, as dirigent forgets one that stops asking; then the command runs.
 * The lease is the init's, the machine's whole life, and ends with it.
 * Refused for good -- more than the card has -- the machine ends, 125;
 * dirigent gone, the command runs without one. In the workload's child,
 * a raw clone of the core: nothing here takes a lock or allocates.
 */
static void lease_card(const hull_machine *m, int card)
{
	char ask[1400];
	char said[1024];
	char line[1200];
	int  told = 0;
	int  n = snprintf(ask, sizeof ask, "(lease (mib %llu) (what \"hull %s\")%s%s%s)\n", m->card_mib,
	                  m->hostname != NULL ? m->hostname : "machine",
	                  m->card_directory[0] != '\0' ? " (directory \"" : "", m->card_directory,
	                  m->card_directory[0] != '\0' ? "\")" : "");

	for (;;) {
		size_t          have = 0u;
		char           *end = NULL;
		struct pollfd   wait = { .fd = card, .events = POLLIN };
		struct timespec pause = { 5, 0 };

		if (n <= 0 || send(card, ask, (size_t)n, MSG_NOSIGNAL) != n)
			break;
		while (end == NULL && have < sizeof said - 1u && poll(&wait, 1u, 15000) > 0) {
			ssize_t got = read(card, said + have, sizeof said - 1u - have);

			if (got <= 0)
				break;
			have += (size_t)got;
			said[have] = '\0';
			end = strchr(said, '\n');
		}
		if (end == NULL)
			break;
		*end = '\0';
		if (strncmp(said, "(error", 6u) == 0) {
			const char *why = strchr(said, '"');
			char       *close = why != NULL ? strrchr(why + 1, '"') : NULL;

			if (close != NULL)
				*close = '\0';
			snprintf(line, sizeof line, "hull: dirigent will not lease %llu MiB of the graphics card: %s\n",
			         m->card_mib, why != NULL ? why + 1 : said);
			say_stderr(line);
			_exit(125);
		}
		if (strstr(said, "(granted T)") != NULL) {
			if (told)
				say_stderr("hull: the graphics card's memory is leased; the command starts\n");
			return;
		}
		if (!told) {
			const char *before = strstr(said, "(before ");
			const char *free_mib = strstr(said, "(free ");

			snprintf(line, sizeof line, "hull: waiting for %llu MiB of the graphics card, as dirigent "
			         "leases it: %ld before it, %ld MiB free\n", m->card_mib,
			         before != NULL ? strtol(before + 8, NULL, 10) : 0L,
			         free_mib != NULL ? strtol(free_mib + 6, NULL, 10) : 0L);
			say_stderr(line);
			told = 1;
		}
		while (nanosleep(&pause, &pause) != 0 && errno == EINTR)
			;
	}
	say_stderr("hull: dirigent stopped answering: the command runs without a lease of the graphics card\n");
}

static void run_init(const hull_machine *m, uid_t uid, gid_t gid, int conn, int dir_fd,
                     int report, int mapped)
{
	struct sigaction action;
	struct stat      st;
	char             map[64];
	char             step[320];
	int              volumes[MAX_VOLUMES];
	int              secrets = -1;
	int              ssh_tree = -1;
	int              sshd_tree = -1;   /* `hull sshd fetch`'s, for an image with no sshd */
	int              hosts_tree = -1;
	int              resolver_tree = -1;
	const char      *ssh_bin = NULL;  /* the image's sshd, once found after the pivot */
	int              ssh_fetched = 0; /* none in the image: the fetched dropbear serves */
	char             ssh_listen[80];  /* its ADDRESS:PORT */
	int              null = open("/dev/null", O_RDWR | O_CLOEXEC);
	int              out[2];
	int              err[2];
	int              listener = -1;
	pid_t            workload;
	int              host_root;       /* the host's own /, pivoted to by a copy */
	int              host_tree = -1;  /* that copy, attached just before the pivot */
	int              card = -1;       /* to dirigent, for (graphics_card ...)'s lease */

	/* The init's own stdio is nothing; the workload's are pipes of its. */
	if (null < 0 || dup2(null, 0) < 0 || dup2(null, 1) < 0 || dup2(null, 2) < 0)
		child_fail(report, "stdio");
	{
		int      keep[5u + MAX_SEGMENTS] = { report, conn, mapped };
		unsigned n = 3u;

		if (m->input[0] >= 0)
			keep[n++] = m->input[0];

		if (dir_fd >= 0)
			keep[n++] = dir_fd;
		for (unsigned i = 0u; i < m->segment_count; i++)
			keep[n++] = m->segment_fd[i];
		close_others(keep, n);
	}
	if (pipe2(out, O_CLOEXEC) != 0 || pipe2(err, O_CLOEXEC) != 0)
		child_fail(report, "the workload's pipes");
	/* The machine dies with the process that runs its engine, the core,
	 * unless kept: then it listens, on init.sock in its directory, for
	 * the core that takes it back. The init binds it, so that the peer a
	 * connection names is the init. The directory is the user's, 0700,
	 * so no one else can connect. */
	if (!m->keep && prctl(PR_SET_PDEATHSIG, SIGKILL, 0L, 0L, 0L) != 0)
		child_fail(report, "the parent-death signal");
	if (m->keep) {
		struct sockaddr_un at = { .sun_family = AF_UNIX };

		snprintf(at.sun_path, sizeof at.sun_path, "/proc/self/fd/%d/init.sock", dir_fd);
		listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
		if (listener < 0 || bind(listener, (struct sockaddr *)&at, sizeof at) != 0 ||
		    listen(listener, 1) != 0)
			child_fail(report, "init.sock");
		close(dir_fd);
	}
	/* A session of its own, so a terminal's Ctrl-C reaches hull and not the
	 * machine behind its back: only stop() signals a machine. */
	if (setsid() < 0)
		child_fail(report, "setsid");
	/* The engine says whether it mapped many uids from outside, `M`, or the
	 * machine is to map its one, `S`, as a process may itself; or `O`, one
	 * where many were wanted and the host gives the user no range, which
	 * is said, with its way round, once, on the workload's stderr. */
	int many_ids = 0;
	{
		char said = 0;

		char    notice[1024];
		ssize_t told = 0;
		ssize_t n;

		if (read(mapped, &said, 1u) != 1)
			child_fail(report, "the uid map");
		while (told < (ssize_t)sizeof notice &&
		       (n = read(mapped, notice + told, sizeof notice - (size_t)told)) > 0)
			told += n;
		close(mapped);
		if (told > 0 && write(err[1], notice, (size_t)told) < 0) {
			/* the workload's stderr is gone; nothing to tell */
		}
		many_ids = said == 'M';
		if (said == 'O') {
			static const char one[] =
			    "hull: one uid is mapped, this user having no subordinate range or the host no "
			    "newuidmap to map it: a chown to another of the machine's users fails, and apt-get wants "
			    "-o APT::Sandbox::User=root; hull doctor gives the line that mends it\n";

			if (write(err[1], one, sizeof one - 1u) < 0) {
				/* the workload's stderr is gone; nothing to tell */
			}
		}
		if (said == 'M') {
			/* The user's own groups, unmapped here and so nobody's, go:
			 * by the system call, not glibc's setgroups(), which tells
			 * every thread glibc knows of and waits for each to answer.
			 * This child is a raw clone of the multithreaded core, so
			 * glibc still lists the core's threads -- the switch's among
			 * them -- which are not here to answer, and it waited for
			 * ever: found 2026-10-27, a core hung making a machine. */
			/* Refused where the host's AppArmor restricts user
			 * namespaces, which hull doctor names with its remedy. */
			if (syscall(SYS_setgroups, 0, NULL) != 0)
				child_fail(report, errno == EPERM ? "setgroups (hull doctor says why)" :
				                                   "setgroups");
		} else {
			/* One uid can be any uid: under (user ...) the user this
			 * machine has is that user, and no switch is wanted. Its
			 * capabilities last to the exec, as root's do. */
			hull_user   inner = { .uid = 0u, .gid = 0u };
			const char *wrong = m->user != NULL ?
			                    hull_user_resolve(m->composefs != NULL ? m->lookup : m->root,
			                                      m->user, &inner) : NULL;

			if (wrong != NULL)
				child_refuse(report, wrong);
			snprintf(map, sizeof map, "%u %u 1", (unsigned)inner.uid, (unsigned)uid);
			if (write_file("/proc/self/setgroups", "deny") != 0 ||
			    write_file("/proc/self/uid_map", map) != 0)
				child_fail(report, "uid_map");
			snprintf(map, sizeof map, "%u %u 1", (unsigned)inner.gid, (unsigned)gid);
			if (write_file("/proc/self/gid_map", map) != 0)
				child_fail(report, "gid_map");
		}
	}
	/* The graphics card is leased by dirigent, to the process that asks
	 * and what it starts: this init, whose connection the workload asks on
	 * before its exec. Made here, on the host's paths, its uid mapped; no
	 * dirigent, and the machine goes on without a lease, as with no
	 * dirigent anything does. */
	if (m->card_mib != 0u) {
		const char        *given = getenv("DIRIGENT_SOCKET");
		const char        *runtime = getenv("XDG_RUNTIME_DIR");
		struct sockaddr_un at = { .sun_family = AF_UNIX };
		int                fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);

		if (given != NULL && given[0] != '\0')
			snprintf(at.sun_path, sizeof at.sun_path, "%s", given);
		else if (runtime != NULL && runtime[0] != '\0')
			snprintf(at.sun_path, sizeof at.sun_path, "%s/dirigent/core", runtime);
		if (fd >= 0 && at.sun_path[0] != '\0' && connect(fd, (struct sockaddr *)&at, sizeof at) == 0) {
			card = fd;
		} else {
			static const char none[] =
			    "hull: no dirigent answers to lease the graphics card from: the machine has the card "
			    "without a lease\n";

			if (fd >= 0)
				close(fd);
			if (write(err[1], none, sizeof none - 1u) < 0) {
				/* the workload's stderr is gone; nothing to tell */
			}
		}
	}
	/* An image's init, its cgroup moved into by now (start_cgroup), has a
	 * cgroup namespace whose root is that cgroup, as a container manager
	 * gives one, so that systemd makes its own below it. */
	if (m->init != NULL && unshare(CLONE_NEWCGROUP) != 0)
		child_fail(report, "a cgroup namespace for the image's init");
	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0)
		child_fail(report, "making mounts private");
	/* The host's own / is cloned whole and attached over /tmp, in this
	 * namespace alone, to be pivoted to as any other root is. A bind
	 * stacked over / and chroot(".") under it left the process's root
	 * below the namespace's topmost mount, which the kernel takes for a
	 * chroot and refuses a new user namespace (current_chrooted()), so
	 * `unshare -r` failed in such a machine; a copy pivoted to with the
	 * old root detached, as on every other root, is the namespace's. */
	{
		struct stat here;
		struct stat top;

		host_root = !m->overlay && stat(m->root, &here) == 0 && stat("/", &top) == 0 &&
		            here.st_dev == top.st_dev && here.st_ino == top.st_ino;
	}
	if (host_root) {
		struct mount_attr readonly = { .attr_set = MOUNT_ATTR_RDONLY };

		host_tree = open_tree(AT_FDCWD, "/", OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC | AT_RECURSIVE);
		if (host_tree < 0)
			child_fail(report, "a copy of the host's / to pivot to");
		/* And what is mounted beneath it, as a read-only volume's is:
		 * the top alone left the host's /dev/shm, /boot and the rest
		 * written through. */
		if (m->readonly_root &&
		    mount_setattr(host_tree, "", AT_EMPTY_PATH | AT_RECURSIVE, &readonly, sizeof readonly) != 0)
			child_fail(report, "making the root read-only");
	} else if (!m->overlay && mount(m->root, m->root, NULL, MS_BIND | MS_REC, NULL) != 0)
		child_fail(report, "binding the root");
	else if (m->readonly_root) {
		struct mount_attr readonly = { .attr_set = MOUNT_ATTR_RDONLY };

		if (mount_setattr(AT_FDCWD, m->root, AT_RECURSIVE, &readonly, sizeof readonly) != 0)
			child_fail(report, "making the root read-only");
	}
	/* A volume that is a stack is staged in the machine's directory, on a
	 * tmpfs of this namespace's, so that on the host it stays empty; the
	 * stack holds its own clones of the layers and the upper, and so
	 * outlives the old root it is staged under. */
	if ((m->staged || m->hosts != NULL || m->resolver != NULL) &&
	    mount("tmpfs", m->dir, "tmpfs", 0u, "mode=0700") != 0)
		child_fail(report, "the volumes' staging");
	/* The names of its addressed segments, and hull at their .1 to ask,
	 * staged beside the volumes and placed over /etc/hosts and
	 * /etc/resolv.conf once the root is the machine's: the tree is not
	 * written, so a read-only or stored root takes them too. */
	if (m->hosts != NULL)
		hosts_tree = stage_named(m->dir, "hosts", m->hosts, m->hosts_own, report);
	if (m->resolver != NULL)
		resolver_tree = stage_named(m->dir, "resolv.conf", m->resolver, 0, report);
	for (unsigned i = 0u; i < m->volume_count; i++) {
		struct mount_attr readonly = { .attr_set = MOUNT_ATTR_RDONLY };
		char              staged[4300];

		snprintf(step, sizeof step, "volume %s", m->volume_stack[i].count > 0u ?
		         m->volume_guest[i] : m->volume_host[i]);
		if (m->volume_stack[i].count > 0u) {
			const char *why;

			snprintf(staged, sizeof staged, "%s/v%u", m->dir, i);
			if (mkdir(staged, 0700) != 0)
				child_fail(report, step);
			if ((why = hull_stack_stage(&m->volume_stack[i], staged)) != NULL) {
				snprintf(step, sizeof step, "volume %s: %s", m->volume_guest[i], why);
				child_fail(report, step);
			}
			snprintf(staged, sizeof staged, "%s/v%u/merged", m->dir, i);
		}
		volumes[i] = open_tree(AT_FDCWD, m->volume_stack[i].count > 0u ? staged :
		                                                                m->volume_host[i],
		                       OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC | AT_RECURSIVE);
		if (volumes[i] < 0)
			child_fail(report, step);
		if (m->volume_readonly[i] &&
		    mount_setattr(volumes[i], "", AT_EMPTY_PATH | AT_RECURSIVE, &readonly,
		                  sizeof readonly) != 0)
			child_fail(report, step);
	}
	if (m->secrets != NULL) {
		struct mount_attr readonly = { .attr_set = MOUNT_ATTR_RDONLY |
		                                           MOUNT_ATTR_NOSUID | MOUNT_ATTR_NODEV |
		                                           MOUNT_ATTR_NOEXEC };

		secrets = open_tree(AT_FDCWD, m->secrets, OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC);
		if (secrets < 0 ||
		    mount_setattr(secrets, "", AT_EMPTY_PATH, &readonly, sizeof readonly) != 0)
			child_fail(report, "the secrets");
	}
	if (m->ssh_dir != NULL) {
		struct mount_attr readonly = { .attr_set = MOUNT_ATTR_RDONLY |
		                                           MOUNT_ATTR_NOSUID | MOUNT_ATTR_NODEV |
		                                           MOUNT_ATTR_NOEXEC };

		struct mount_attr fetched = { .attr_set = MOUNT_ATTR_RDONLY | MOUNT_ATTR_NOSUID |
		                                          MOUNT_ATTR_NODEV };
		char              dir[4096];
		char              dropbear[4200];

		ssh_tree = open_tree(AT_FDCWD, m->ssh_dir, OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC);
		if (ssh_tree < 0 ||
		    mount_setattr(ssh_tree, "", AT_EMPTY_PATH, &readonly, sizeof readonly) != 0)
			child_fail(report, "the ssh material");
		/* The fetched sshd, read-only, used where the image has none
		 * (below); not fetched, it is not there. */
		if (hull_sshd_dir(dir, sizeof dir) == 0 &&
		    snprintf(dropbear, sizeof dropbear, "%s/%s", dir, HULL_SSHD_DROPBEAR) > 0 &&
		    access(dropbear, R_OK) == 0) {
			sshd_tree = open_tree(AT_FDCWD, dir, OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC);
			if (sshd_tree < 0 ||
			    mount_setattr(sshd_tree, "", AT_EMPTY_PATH, &fetched, sizeof fetched) != 0)
				child_fail(report, "the fetched sshd");
		}
	}
	if (m->hostname != NULL && sethostname(m->hostname, strlen(m->hostname)) != 0)
		child_fail(report, "sethostname");
	/* A namespace of its own starts with lo down: up, so that a dial to a
	 * port nothing holds is refused rather than unreachable. */
	if (m->no_network || m->nat || m->bridge) {
		struct ifreq lo = { 0 };
		int          fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);

		snprintf(lo.ifr_name, sizeof lo.ifr_name, "lo");
		if (fd < 0 || ioctl(fd, SIOCGIFFLAGS, &lo) != 0)
			child_fail(report, "lo");
		lo.ifr_flags |= IFF_UP;
		if (ioctl(fd, SIOCSIFFLAGS, &lo) != 0)
			child_fail(report, "lo");
		close(fd);
	}
	/* On a bridge the core has put eth0 here already: up, and on hull's own
	 * given its address and the gateway as its route out; on one its owner
	 * named, its addressing is the workload's, as a bare segment's is. */
	if (m->bridge) {
		struct ifreq request = { 0 };
		int          fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);

		snprintf(request.ifr_name, sizeof request.ifr_name, "eth0");
		if (m->bridge_own) {
			struct sockaddr_in *at = (struct sockaddr_in *)&request.ifr_addr;

			at->sin_family = AF_INET;
			if (fd < 0 || inet_pton(AF_INET, m->bridge_address, &at->sin_addr) != 1 ||
			    ioctl(fd, SIOCSIFADDR, &request) != 0)
				child_fail(report, "the bridge's eth0 address");
			at->sin_addr.s_addr = htonl(0xffffffffu << (32u - BRIDGE_PREFIX));
			if (ioctl(fd, SIOCSIFNETMASK, &request) != 0)
				child_fail(report, "the bridge's eth0 netmask");
		}
		if (fd < 0 || ioctl(fd, SIOCGIFFLAGS, &request) != 0)
			child_fail(report, "the bridge's eth0");
		request.ifr_flags |= IFF_UP;
		if (ioctl(fd, SIOCSIFFLAGS, &request) != 0)
			child_fail(report, "the bridge's eth0 up");
		if (m->bridge_own) {
			struct rtentry      route = { 0 };
			struct sockaddr_in *gateway = (struct sockaddr_in *)&route.rt_gateway;

			((struct sockaddr_in *)&route.rt_dst)->sin_family     = AF_INET;
			((struct sockaddr_in *)&route.rt_genmask)->sin_family = AF_INET;
			gateway->sin_family = AF_INET;
			inet_pton(AF_INET, BRIDGE_GATEWAY, &gateway->sin_addr);
			route.rt_flags = RTF_UP | RTF_GATEWAY;
			route.rt_dev   = request.ifr_name;
			if (ioctl(fd, SIOCADDRT, &route) != 0)
				child_fail(report, "the bridge's route out");
		}
		close(fd);
	}
	if (m->segment_count != 0u)
		join_segments(m, report);
	/* The export's file, while the host's paths are still to be seen; the
	 * user's, as the namespace's root is, and no file of the workload's. */
	if (m->export != NULL &&
	    (export_fd = open(m->export, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC,
	                      0600)) < 0)
		child_fail(report, "the export's file");
	if (m->owners != NULL &&
	    (owners_fd = open(m->owners, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0)
		child_fail(report, "the owners' file");
	if (m->overlay)
		layer(m, report);
	/* Its root becomes the mount namespace's own, by pivot_root and not
	 * chroot(2): the kernel refuses a new user namespace to a process
	 * whose root is not its namespace's, so in a chroot `unshare -rn`
	 * failed, which netcfgd's live scripts and any nested rootless tool
	 * need. The old root is stacked on the new and detached. */
	{
		/* The host's copy is attached only now, every host path above
		 * having been looked up on the host's own tree: over its /tmp,
		 * where nothing of the machine's is after the old root goes. */
		if (host_root &&
		    move_mount(host_tree, "", AT_FDCWD, "/tmp", MOVE_MOUNT_F_EMPTY_PATH) != 0)
			child_fail(report, "the copy of the host's / to pivot to, over its /tmp");
		if (chdir(m->overlay ? "merged" : host_root ? "/tmp" : m->root) != 0)
			child_fail(report, "the machine's root");
		/* This namespace's processes, where the dir has room for them:
		 * nothing is created in the user's dir. Mounted before the old
		 * root goes, since a user namespace may mount a proc only while
		 * another is wholly visible to it. */
		if (stat("proc", &st) == 0 && S_ISDIR(st.st_mode) &&
		    mount("proc", "proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) != 0)
			child_fail(report, "mounting /proc");
		/* And sysfs, read-only as docker has it, which the kernel gives a
		 * namespace with a network of its own: lscpu, a JVM and what
		 * lists interfaces read it. The host's under (network host) is
		 * not bound; where the kernel refuses one, /sys is empty as the
		 * tree has it. */
		if ((m->no_network || m->nat || m->bridge) && stat("sys", &st) == 0 && S_ISDIR(st.st_mode))
			(void)!mount("sysfs", "sys", "sysfs", MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL);
		/* A foreign arch: binfmt_misc of the machine's own user namespace
		 * (Linux 6.7), on its /proc where a program looks for it, given
		 * qemu-user while the host's binary is still to be seen; F opens
		 * it now, so it runs in the machine's root. The mount holds the
		 * registration, which goes with it, and nothing outside sees it. */
		if (m->binfmt[0] != '\0') {
			int fd;

			if (stat("proc", &st) != 0 || !S_ISDIR(st.st_mode)) {
				errno = ENOENT;
				child_fail(report, "a foreign arch registers its emulator on the tree's /proc, "
				                   "and it has none");
			}
			if (mount("binfmt_misc", "proc/sys/fs/binfmt_misc", "binfmt_misc",
			          MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) != 0)
				child_fail(report, "binfmt_misc in the machine's user namespace (Linux 6.7 and "
				                   "later)");
			fd = open("proc/sys/fs/binfmt_misc/register", O_WRONLY | O_CLOEXEC);
			if (fd < 0 || write(fd, m->binfmt, strlen(m->binfmt)) != (ssize_t)strlen(m->binfmt))
				child_fail(report, "registering the foreign arch's emulator");
			close(fd);
		}
		/* And its devices; a machine of the host's own / keeps the
		 * host's /dev, which is already its tree's. */
		if (!host_root && stat("dev", &st) == 0 && S_ISDIR(st.st_mode))
			make_dev(m, report);
		/* Devices with nowhere to go are refused, not dropped. */
		else if (!host_root && m->device_count != 0u)
			child_fail(report, "(devices ...) are bound into the machine's /dev, and its tree has "
			                   "no /dev");
		/* The host's is read-only with the rest of its /, and shared
		 * memory is a program's to write: one of the machine's own. */
		if (host_root && m->readonly_root && stat("dev/shm", &st) == 0 && S_ISDIR(st.st_mode) &&
		    mount("tmpfs", "dev/shm", "tmpfs", MS_NOSUID | MS_NODEV, m->shm_options) != 0)
			child_fail(report, "a /dev/shm of the machine's own");
		if (syscall(SYS_pivot_root, ".", ".") != 0 || umount2(".", MNT_DETACH) != 0)
			child_fail(report, "pivot_root");
		if (chdir("/") != 0)
			child_fail(report, "the machine's root");
	}
	if (follows_usb(m) && (usb_hidden = open("/dev/" USB_HIDDEN, O_PATH | O_DIRECTORY |
	                                         O_CLOEXEC)) >= 0 &&
	    mount("tmpfs", "/dev/" USB_HIDDEN, "tmpfs", MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC,
	          "mode=0,size=4k") != 0)
		child_fail(report, "covering the host's USB nodes");
	if (owners_fd >= 0) {
		hull_give_owners(owners_fd, "/", err[1]);
		owners_fd = -1;
	}
	/* By path, as docker mounts: what a volume lies in before it, /run for
	 * a secret at /run/secrets, the rest after. */
	mount_tmpfs(m, 1, report);
	mount_scratch(m, 1, report);
	if (secrets >= 0 || ssh_tree >= 0) {
		/* A tmpfs at /run for the material, hiding the dir's own /run (FHS
		 * empties it each boot); a dir with no /run cannot have either. */
		if (mount("tmpfs", "/run", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755,size=1m") != 0)
			child_fail(report, "a tmpfs at /run, which the dir must have");
		if (mkdir("/run/hull", 0755) != 0)
			child_fail(report, "/run/hull");
	}
	for (unsigned i = 0u; i < m->volume_count; i++) {
		struct stat place;

		snprintf(step, sizeof step, "volume %s", m->volume_guest[i]);
		/* A guest path that is not there is made where the root's writes
		 * are the overlay's; in a dir used in place, or a read-only root,
		 * it would be made in the user's own tree, so it is refused,
		 * naming it as the guest path. */
		if (stat(m->volume_guest[i], &place) != 0 && errno == ENOENT) {
			if (!m->overlay && !in_tmpfs(m, m->volume_guest[i])) {
				snprintf(step, sizeof step, "volume %s: the guest path is not in the machine, "
				         "and is made only above an overlay or in a tmpfs", m->volume_guest[i]);
				errno = ENOENT;
				child_fail(report, step);
			}
			if (fstat(volumes[i], &place) == 0 && !S_ISDIR(place.st_mode)) {
				char  above[4300];
				char *slash;
				int   fd = -1;

				snprintf(above, sizeof above, "%s", m->volume_guest[i]);
				if ((slash = strrchr(above, '/')) != NULL)
					*slash = '\0';
				if ((above[0] != '\0' && make_path(above) != 0) ||
				    (fd = open(m->volume_guest[i], O_WRONLY | O_CREAT | O_CLOEXEC, 0644)) < 0)
					child_fail(report, step);
				close(fd);
			} else if (make_path(m->volume_guest[i]) != 0) {
				child_fail(report, step);
			}
		}
		/* A symlink at the guest path is followed, inside the machine. */
		if (move_mount(volumes[i], "", AT_FDCWD, m->volume_guest[i],
		               MOVE_MOUNT_F_EMPTY_PATH | MOVE_MOUNT_T_SYMLINKS) != 0)
			child_fail(report, step);
	}
	/* Its siblings' names over /etc/hosts, and hull's .1 over
	 * /etc/resolv.conf, made where the root's writes are the overlay's,
	 * and refused where they would be the user's own. */
	if (hosts_tree >= 0)
		place_named(hosts_tree, "/etc/hosts", m->overlay, 1, report);
	/* Under NAT a tree used in place with no resolv.conf keeps none, as
	 * docker's run does not write one into a bind: the machine has its
	 * network, and only its names are the host's resolver's to give. */
	if (resolver_tree >= 0)
		place_named(resolver_tree, "/etc/resolv.conf", m->overlay, m->no_network, report);
	/* The secrets at /run/hull/secrets, J.3's place, on a tmpfs at /run:
	 * the dir's /run, which FHS has emptied at every boot, is hidden, and
	 * nothing is created in the user's dir. A dir with no /run cannot
	 * have them. */
	/* A network of its own lets any of its users take a low port and ping,
	 * as docker's containers may: an image whose USER serves port 80 was
	 * made for that. Left as it is where a kernel has no such setting. */
	if (m->no_network || m->nat || m->bridge) {
		(void)!write_file("/proc/sys/net/ipv4/ip_unprivileged_port_start", "0");
		if (write_file("/proc/sys/net/ipv4/ping_group_range", "0 2147483647") != 0)
			(void)!write_file("/proc/sys/net/ipv4/ping_group_range", m->many ? "0 65535" : "0 0");
	}
	/* Its (sysctls ...), the namespace's own, as root in it may. */
	for (unsigned i = 0u; i < m->sysctl_count; i++) {
		char        path[4200];
		const char *value;

		if (hull_access_sysctl(m->sysctl[i], path, sizeof path, &value) != 0 ||
		    write_file(path, value) != 0)
			child_fail(report, m->sysctl[i]);
	}
	mount_tmpfs(m, 0, report);
	mount_scratch(m, 0, report);
	if (secrets >= 0) {
		if (mkdir("/run/hull/secrets", 0700) != 0 ||
		    move_mount(secrets, "", AT_FDCWD, "/run/hull/secrets", MOVE_MOUNT_F_EMPTY_PATH) != 0)
			child_fail(report, "the secrets");
	}
	if (ssh_tree >= 0) {
		/* The host key, authorized_keys and the core's (qemu-shaped) config
		 * at /run/hull/ssh; a config of chroot's own beside them, binding
		 * the machine's own 127.107 address on a high port -- the chroot
		 * user is unprivileged on the shared host net, so not port 22
		 * (section 8.1). The image's sshd, found at the usual place, serves
		 * it, or else the fetched dropbear; neither, and (ssh true) is
		 * refused here rather than run without one. */
		char        config[1024];
		const char *reason;
		int         fd;
		int         n;

		if (mkdir("/run/hull/ssh", 0700) != 0 ||
		    move_mount(ssh_tree, "", AT_FDCWD, "/run/hull/ssh", MOVE_MOUNT_F_EMPTY_PATH) != 0)
			child_fail(report, "the ssh material");
		n = snprintf(config, sizeof config,
		             "Port %d\nListenAddress %s\nHostKey /run/hull/ssh/host_key\n"
		             "AuthorizedKeysFile /run/hull/ssh/authorized_keys\n"
		             "PasswordAuthentication no\nPermitRootLogin prohibit-password\nUsePAM no\n",
		             HULL_SSH_PORT, m->nat || m->bridge ? "0.0.0.0" : m->address_text);
		fd = open("/run/hull/ssh.conf", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0400);
		if (n <= 0 || n >= (int)sizeof config || fd < 0 || write(fd, config, (size_t)n) != n)
			child_fail(report, "the ssh config");
		close(fd);
		if (sshd_tree >= 0 &&
		    (mkdir(HULL_SSHD_GUEST, 0755) != 0 ||
		     move_mount(sshd_tree, "", AT_FDCWD, HULL_SSHD_GUEST, MOVE_MOUNT_F_EMPTY_PATH) != 0))
			child_fail(report, "the fetched sshd");
		if ((reason = hull_sshd_choose(&ssh_bin, m->ssh == 2)) != NULL)
			child_refuse(report, reason);
		/* Under one uid -- (mutable direct), or a host with no
		 * subordinate range -- setgroups is refused, and an sshd cannot
		 * become the user it logs in: OpenSSH's privilege separation
		 * drops to its sshd user ("setgroups: Operation not permitted
		 * [preauth]") and dropbear calls initgroups ("Error changing user
		 * group") once the key is accepted, both measured 2026-12-02 with
		 * Debian 12's. The sshd still runs, as the door's plumbing does
		 * without a login; the workload's stderr says what will happen. */
		if (!many_ids) {
			static const char closed[] =
			    "hull: (ssh true) under one uid: sshd cannot change to the user it logs in, "
			    "setgroups being refused, so a login is closed once its key is accepted; "
			    "(mutable overlay) on a host with a subordinate range maps what it needs\n";

			if (write(err[1], closed, sizeof closed - 1u) < 0) {
				/* the workload's stderr is gone; nothing to tell */
			}
		}
		/* Its privilege separation's directory, which Debian's and
		 * Ubuntu's sshd want at /run/sshd and their boot makes: /run is
		 * the machine's own tmpfs, so without it each connection was
		 * dropped, "Missing privilege separation directory", measured
		 * 2026-12-02. Others keep theirs under /var, in the image. */
		if (ssh_bin != NULL && mkdir("/run/sshd", 0755) != 0 && errno != EEXIST)
			child_fail(report, "/run/sshd");
		if (ssh_bin == NULL) {
			snprintf(ssh_listen, sizeof ssh_listen, "%s:%d",
			         m->nat || m->bridge ? "0.0.0.0" : m->address_text, HULL_SSH_PORT);
			ssh_fetched = 1;
		}
	}
	if (chdir(m->workdir) != 0)
		child_fail(report, "workdir");
	if (m->no_new_privs && prctl(PR_SET_NO_NEW_PRIVS, 1L, 0L, 0L, 0L) != 0)
		child_fail(report, "no_new_privs");
	if (m->init != NULL)
		hand_over(m, report);

	memset(&action, 0, sizeof action);
	action.sa_handler = hold;
	for (unsigned i = 0u; i < sizeof forwarded / sizeof forwarded[0]; i++)
		sigaction(forwarded[i], &action, NULL);
	action.sa_handler = note_child;
	sigaction(SIGCHLD, &action, NULL);
	action.sa_handler = SIG_IGN;
	sigaction(SIGPIPE, &action, NULL);
	/* The image's sshd beside the workload: a child the init reaps like any
	 * other, so its exit does not end the machine (only the workload's does,
	 * in relay). It binds the machine's address on HULL_SSH_PORT per its
	 * config; its own stdio goes nowhere, since it is supervised, not a
	 * stream. */
	if (ssh_bin != NULL || ssh_fetched) {
		pid_t sshd = bare_fork();

		if (sshd == 0) {
			action.sa_handler = SIG_DFL;
			for (unsigned i = 0u; i < sizeof forwarded / sizeof forwarded[0]; i++)
				sigaction(forwarded[i], &action, NULL);
			sigaction(SIGCHLD, &action, NULL);
			sigaction(SIGPIPE, &action, NULL);
			/* Its own session, so a signal to the init's foreground group
			 * does not reach it; its stdio is the init's /dev/null, inherited
			 * (the init dups it there above and close_others spares 0-2), so
			 * the -e logs go nowhere, as a supervised child's should. */
			if (setsid() < 0)
				_exit(126);
			if (ssh_fetched)
				hull_sshd_exec_dropbear(ssh_listen);
			else
				/* argv[0] its path: OpenSSH re-executes itself by it
				 * for each connection, and refuses a relative one. */
				execl(ssh_bin, ssh_bin, "-D", "-e", "-f", "/run/hull/ssh.conf", (char *)NULL);
			_exit(127);
		}
	}
	workload = bare_fork();
	if (workload < 0)
		child_fail(report, "fork");
	if (workload == 0) {
		action.sa_handler = SIG_DFL;
		for (unsigned i = 0u; i < sizeof forwarded / sizeof forwarded[0]; i++)
			sigaction(forwarded[i], &action, NULL);
		sigaction(SIGCHLD, &action, NULL);
		sigaction(SIGPIPE, &action, NULL);
		if (setsid() < 0 || (m->input[0] >= 0 && dup2(m->input[0], 0) < 0) ||
		    dup2(out[1], 1) < 0 || dup2(err[1], 2) < 0)
			child_fail(report, "the workload's stdio");
		if (card >= 0) {
			/* The machine runs while its command waits for the card:
			 * the engine hears it started, and the command's own failure
			 * to start is said on its stderr. */
			char *const *envp = as_user(m, report);

			close(report);
			lease_card(m, card);
			hull_access_execute((char *const *)m->argv, envp);
			{
				static const char cannot[] = "hull: the command cannot be run\n";

				if (write(2, cannot, sizeof cannot - 1u) < 0) {
					/* its stderr is gone */
				}
				_exit(127);
			}
		}
		hull_access_execute((char *const *)m->argv, as_user(m, report));
		child_fail(report, m->argv[0]);
	}
	if (m->input[0] >= 0)
		close(m->input[0]);
	/* The engine reads `report` to its end: this copy, and the workload's
	 * once it execs. */
	close(report);
	close(out[1]);
	close(err[1]);
	relay(conn, listener, out[0], err[0], workload);
}

/* --- the reader ---------------------------------------------------------- */

static int read_full(int fd, void *bytes, size_t n)
{
	uint8_t *at = bytes;

	while (n > 0u) {
		ssize_t got = read(fd, at, n);

		if (got < 0 && errno == EINTR)
			continue;
		if (got <= 0)
			return -1;
		at += got;
		n -= (size_t)got;
	}
	return 0;
}

static void end_pasta(hull_machine *m);
static void say_limits(hull_machine *m);

static void *read_workload(void *arg)
{
	/* The thread's own: one runs per machine, and a buffer they shared
	 * was overwritten by one while the other's on_data copied it out. */
	uint8_t        buffer[65536];
	hull_machine  *m = arg;
	frame          f;
	int            status = 0;
	int            said = 0;

	/* The init's frames, to the end it says or to the socket's end. */
	while (read_full(m->conn, &f, sizeof f) == 0) {
		uint32_t left = f.length;

		if (f.kind == 'x' && f.length == sizeof status &&
		    read_full(m->conn, &status, sizeof status) == 0) {
			said = 1;
			break;
		}
		while (left > 0u) {
			size_t n = left < sizeof buffer ? left : sizeof buffer;

			if (read_full(m->conn, buffer, n) != 0)
				break;
			if (f.kind == 'd')
				host->on_data(m->core, NULL, f.fd == 2 ? 2 : 1, buffer, n);
			left -= (uint32_t)n;
		}
		if (left > 0u)
			break;
	}
	/* Waited for without reaping, then reaped and marked done under the
	 * lock, so that stop() signals the init's pid only while it is the
	 * init's or its zombie's. An adopted init is init's to reap; its end
	 * is its pidfd's. */
	if (m->adopted) {
		struct pollfd fd = { m->pidfd, POLLIN, 0 };

		while (poll(&fd, 1u, -1) < 0 && errno == EINTR)
			;
		pthread_mutex_lock(&m->lock);
	} else {
		siginfo_t info;
		int       own;

		while (waitid(P_PID, (id_t)m->pid, &info, WEXITED | WNOWAIT) < 0 && errno == EINTR)
			;
		pthread_mutex_lock(&m->lock);
		waitpid(m->pid, &own, 0);
		/* The init's own, as when stop killed it, if it said nothing. */
		if (!said)
			status = own;
	}
	m->done = 1;
	pthread_cond_broadcast(&m->done_cond);
	pthread_mutex_unlock(&m->lock);
	say_limits(m);
	/* Its ports free before anyone hears it has ended. */
	end_pasta(m);
	if (!said && m->adopted)
		status = SIGKILL;  /* a wait status: killed by it */
	if (WIFSIGNALED(status))
		host->on_exit(m->core, m, NULL, -1, WTERMSIG(status));
	else
		host->on_exit(m->core, m, NULL, WEXITSTATUS(status), 0);
	host->on_state(m->core, m, "stopped");
	return NULL;
}

/* --- the machine's directory ------------------------------------------------ */

/*
 * hull/chroot-PID-N under the runtime directory, PID the core's: where a
 * kept machine's init.sock is. A core killed outright leaves those of
 * machines not kept; one core runs per user, holding core.lock, so one
 * named for a pid that is not running was a dead core's, and it is
 * removed, init.sock by name, unless a machine taken back uses it.
 */
static pthread_mutex_t adopted_lock = PTHREAD_MUTEX_INITIALIZER;
static char            adopted_dirs[16][4096];

static void mark_adopted(const char *dir, int on)
{
	pthread_mutex_lock(&adopted_lock);
	for (unsigned i = 0u; i < 16u; i++) {
		if (on && adopted_dirs[i][0] == '\0') {
			snprintf(adopted_dirs[i], sizeof adopted_dirs[i], "%s", dir);
			break;
		}
		if (!on && strcmp(adopted_dirs[i], dir) == 0)
			adopted_dirs[i][0] = '\0';
	}
	pthread_mutex_unlock(&adopted_lock);
}

static int is_adopted(const char *dir)
{
	int found = 0;

	pthread_mutex_lock(&adopted_lock);
	for (unsigned i = 0u; i < 16u && !found; i++)
		found = strcmp(adopted_dirs[i], dir) == 0;
	pthread_mutex_unlock(&adopted_lock);
	return found;
}

static void remove_dir(const char *dir)
{
	/* What it may hold, by name: a kept machine's socket, and a composefs
	 * root's staging (stage_composefs()). */
	static const char *const files[] = { "init.sock", "view/etc/passwd", "view/etc/group" };
	static const char *const dirs[] = { "view/etc", "view", "root" };
	char                     path[4200];

	for (unsigned i = 0u; i < sizeof files / sizeof files[0]; i++) {
		snprintf(path, sizeof path, "%s/%s", dir, files[i]);
		unlink(path);
	}
	for (unsigned i = 0u; i < sizeof dirs / sizeof dirs[0]; i++) {
		snprintf(path, sizeof path, "%s/%s", dir, dirs[i]);
		rmdir(path);
	}
	rmdir(dir);
}

static void sweep(const char *parent)
{
	DIR           *list = opendir(parent);
	struct dirent *item;

	while (list != NULL && (item = readdir(list)) != NULL) {
		char  path[4200];
		long  pid;
		char *end;

		if (strncmp(item->d_name, "chroot-", 7u) != 0)
			continue;
		pid = strtol(item->d_name + 7, &end, 10);
		if (end == item->d_name + 7 || *end != '-' || pid <= 0 || pid == (long)getpid() ||
		    kill((pid_t)pid, 0) == 0 || errno != ESRCH)
			continue;
		snprintf(path, sizeof path, "%s/%s", parent, item->d_name);
		if (!is_adopted(path))
			remove_dir(path);
	}
	if (list != NULL)
		closedir(list);
}

/*
 * The machine's network on a bridge, as the root core: hull0 made first
 * where it is its (hostnet.c), then a veth whose far end is the machine's
 * eth0, moved into the init's namespace, and whose near end is on the
 * bridge. The near end goes with the namespace, so nothing is left to
 * remove. Before the init goes on, which then sets eth0's address on
 * hull's own. NULL, or why in `why`.
 */
static const char *start_bridge(const hull_machine *m, char *why, size_t cap)
{
	const char *ip = hull_hostnet_ip();
	char        near[16];
	char        pid_text[24];

	/* Root mode's: hull-root does root's part, from the plan it checks,
	 * and where the machine asks hull0's relay and this core runs none,
	 * binds its port 53 and hands the sockets back, the relay then this
	 * core's, as the user's. */
	if (m->bridge_root[0] != '\0') {
		const char *args[] = { "bridge", m->bridge_root, pid_text, NULL };
		int         relay[2] = { -1, -1 };
		int         wanted = m->bridge_relay && !hull_hostnet_relay_running();

		snprintf(pid_text, sizeof pid_text, "%ld", (long)m->pid);
		if (hull_root_call(args, (const uint8_t *)m->plan, m->plan_length,
		                   wanted ? relay : NULL, 2u, why, cap) != 0)
			return why;
		if (!wanted)
			return NULL;
		if (relay[0] < 0 || relay[1] < 0) {
			if (relay[0] >= 0)
				close(relay[0]);
			if (relay[1] >= 0)
				close(relay[1]);
			snprintf(why, cap, "hull-root gave no socket for hull0's DNS relay");
			return why;
		}
		return hull_hostnet_relay_given(relay[0], relay[1], why, cap);
	}
	if (m->bridge_own && hull_hostnet_bridge(why, cap) != NULL)
		return why;
	if (m->bridge_relay && hull_hostnet_relay(why, cap) != NULL)
		return why;
	snprintf(near, sizeof near, "hb%ld", (long)m->pid);
	snprintf(pid_text, sizeof pid_text, "%ld", (long)m->pid);
	{
		const char *pair[] = { ip, "link", "add", near, "type", "veth", "peer", "name", "eth0",
		                       "netns", pid_text, NULL };
		const char *on[] = { ip, "link", "set", near, "master", m->bridge_name, "up", NULL };

		if (hull_hostnet_run(pair, why, cap) != 0 || hull_hostnet_run(on, why, cap) != 0)
			return why;
	}
	return NULL;
}

/* hull-PID below `base`, the machine's init in it: 0, with its path the
 * machine's to remove, or -1. */
static int make_cgroup(hull_machine *m, const char *base)
{
	char pid_text[24];

	if ((size_t)snprintf(m->cgroup, sizeof m->cgroup, "%s/hull-%ld", base, (long)m->pid) <
	    sizeof m->cgroup && mkdir(m->cgroup, 0755) == 0) {
		snprintf(pid_text, sizeof pid_text, "%ld", (long)m->pid);
		if (cgroup_write(m->cgroup, "cgroup.procs", pid_text) == 0)
			return 0;
		rmdir(m->cgroup);
	}
	m->cgroup[0] = '\0';
	return -1;
}

/* --- guaranteed: CPUs of a machine's alone, memory kept -------------- */

#define MAX_CPUS 4096

struct cpu_set_bits {
	unsigned char bit[MAX_CPUS / 8];
};

static int cpu_has(const cpu_set_bits *set, unsigned cpu)
{
	return cpu < MAX_CPUS && (set->bit[cpu / 8u] & (1u << (cpu % 8u))) != 0;
}

static void cpu_add(cpu_set_bits *set, unsigned cpu)
{
	if (cpu < MAX_CPUS)
		set->bit[cpu / 8u] |= (unsigned char)(1u << (cpu % 8u));
}

/* A cpuset list, 0-3,8, added to `set`: how many it names, or -1. */
static int cpu_parse(const char *text, cpu_set_bits *set)
{
	int count = 0;

	while (*text != '\0' && *text != '\n') {
		char         *end;
		unsigned long from = strtoul(text, &end, 10);
		unsigned long to = from;

		if (end == text || from >= MAX_CPUS)
			return -1;
		if (*end == '-') {
			text = end + 1;
			to = strtoul(text, &end, 10);
			if (end == text || to < from || to >= MAX_CPUS)
				return -1;
		}
		for (unsigned long c = from; c <= to; c++, count++)
			cpu_add(set, (unsigned)c);
		text = end;
		if (*text == ',')
			text++;
		else if (*text != '\0' && *text != '\n')
			return -1;
	}
	return count;
}

/* `set` as a cpuset list, every CPU named, into `out`. */
static void cpu_format(const cpu_set_bits *set, char *out, size_t cap)
{
	size_t at = 0u;

	out[0] = '\0';
	for (unsigned c = 0u; c < MAX_CPUS && at + 8u < cap; c++)
		if (cpu_has(set, c))
			at += (size_t)snprintf(out + at, cap - at, "%s%u", at != 0u ? "," : "", c);
}

/* The first line of a cgroup's `file`, or "" where there is none. */
static void cgroup_read(const char *dir, const char *file, char *out, size_t cap)
{
	char  path[4400];
	FILE *in;

	out[0] = '\0';
	snprintf(path, sizeof path, "%s/%s", dir, file);
	if ((in = fopen(path, "re")) == NULL)
		return;
	if (fgets(out, (int)cap, in) == NULL)
		out[0] = '\0';
	fclose(in);
	out[strcspn(out, "\n")] = '\0';
}

/* What the machines below `base` are guaranteed together, given to it:
 * its cpuset.cpus.exclusive their CPUs, `adding` too, and its memory.min
 * their memory, as a cgroup's are within its parent's alone. Where one
 * has gone, what it had goes back to the host. */
static void cgroup_gather(const char *base, const cpu_set_bits *adding)
{
	DIR               *list = opendir(base);
	struct dirent     *entry;
	cpu_set_bits       cpus;
	unsigned long long memory = 0ull;
	char               text[8192];

	if (adding != NULL)
		cpus = *adding;
	else
		memset(&cpus, 0, sizeof cpus);
	while (list != NULL && (entry = readdir(list)) != NULL) {
		char below[4300];

		if (strncmp(entry->d_name, "hull-", 5u) != 0 || !isdigit((unsigned char)entry->d_name[5]) ||
		    (size_t)snprintf(below, sizeof below, "%s/%s", base, entry->d_name) >= sizeof below)
			continue;
		cgroup_read(below, "cpuset.cpus.exclusive", text, sizeof text);
		(void)cpu_parse(text, &cpus);
		cgroup_read(below, "memory.min", text, sizeof text);
		memory += strtoull(text, NULL, 10);
	}
	if (list != NULL)
		closedir(list);
	cpu_format(&cpus, text, sizeof text);
	snprintf(text + strlen(text), sizeof text - strlen(text), "%s", text[0] == '\0' ? "\n" : "");
	(void)cgroup_write(base, "cpuset.cpus.exclusive", text);
	snprintf(text, sizeof text, "%llu", memory);
	(void)cgroup_write(base, "memory.min", text);
}

/*
 * (guaranteed (cpus N) (memory SIZE)), given to m->cgroup below `base`:
 * memory.min, kept from reclaim within what base's parent, the user's own
 * cgroup, is kept as /etc/init.d/hull wrote it; and N of the CPUs it wrote
 * there as the user's ceiling, whole cores first, those no other machine
 * of the core's has, made a cpuset partition -- by the kernel's rule
 * root's to make, so hull-root's in root mode. NULL, or why.
 */
static const char *guarantee(hull_machine *m, const char *base)
{
	static char  why[600];
	char         parent[4200];
	char         text[8192];
	cpu_set_bits ceiling;
	cpu_set_bits taken;
	cpu_set_bits chosen;
	unsigned     count = 0u;
	int          most;
	char        *slash;

	snprintf(parent, sizeof parent, "%s", base);
	if ((slash = strrchr(parent, '/')) != NULL)
		*slash = '\0';
	if (m->guaranteed_memory != 0u) {
		unsigned long long kept;
		unsigned long long asked = 0ull;

		cgroup_read(parent, "memory.min", text, sizeof text);
		kept = strtoull(text, NULL, 10);
		snprintf(text, sizeof text, "%llu", m->guaranteed_memory);
		if (cgroup_write(m->cgroup, "memory.min", text) != 0)
			return "memory.min could not be written";
		cgroup_gather(base, NULL);
		cgroup_read(base, "memory.min", text, sizeof text);
		asked = strtoull(text, NULL, 10);
		if (kept == 0ull)
			return "(guaranteed (memory SIZE)) wants memory=SIZE after the user's name in "
			       "/etc/hull/users, which /etc/init.d/hull gives as the most their machines keep";
		if (asked > kept) {
			snprintf(why, sizeof why, "(guaranteed (memory SIZE)): the user's machines would keep "
			         "%llu MiB together, and /etc/hull/users gives them %llu MiB", asked >> 20, kept >> 20);
			return why;
		}
	}
	if (m->guaranteed_cpus == 0u)
		return NULL;
	memset(&ceiling, 0, sizeof ceiling);
	memset(&taken, 0, sizeof taken);
	memset(&chosen, 0, sizeof chosen);
	cgroup_read(parent, "cpuset.cpus.exclusive", text, sizeof text);
	if ((most = cpu_parse(text, &ceiling)) <= 0)
		return "(guaranteed (cpus N)) wants cpus=N after the user's name in /etc/hull/users, "
		       "which /etc/init.d/hull gives as the CPUs their machines may have alone";
	{
		DIR           *list = opendir(base);
		struct dirent *entry;
		const char    *own = strrchr(m->cgroup, '/') + 1;

		while (list != NULL && (entry = readdir(list)) != NULL) {
			char below[4300];

			if (strncmp(entry->d_name, "hull-", 5u) != 0 || strcmp(entry->d_name, own) == 0 ||
			    (size_t)snprintf(below, sizeof below, "%s/%s", base, entry->d_name) >= sizeof below)
				continue;
			cgroup_read(below, "cpuset.cpus.exclusive", text, sizeof text);
			(void)cpu_parse(text, &taken);
		}
		if (list != NULL)
			closedir(list);
	}
	/* Whole cores first, both of a core's threads, then what is left. */
	for (int pass = 0; pass < 2 && count < m->guaranteed_cpus; pass++)
		for (unsigned c = 0u; c < MAX_CPUS && count < m->guaranteed_cpus; c++) {
			cpu_set_bits core;
			char         path[96];
			FILE        *in;
			int          n = 1;
			int          free_all = 1;

			if (!cpu_has(&ceiling, c) || cpu_has(&taken, c) || cpu_has(&chosen, c))
				continue;
			memset(&core, 0, sizeof core);
			cpu_add(&core, c);
			snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%u/topology/thread_siblings_list", c);
			if (pass == 0 && (in = fopen(path, "re")) != NULL) {
				if (fgets(text, sizeof text, in) != NULL) {
					memset(&core, 0, sizeof core);
					n = cpu_parse(text, &core);
				}
				fclose(in);
			}
			for (unsigned k = 0u; k < MAX_CPUS && n > 0; k++)
				if (cpu_has(&core, k) && (!cpu_has(&ceiling, k) || cpu_has(&taken, k) || cpu_has(&chosen, k)))
					free_all = 0;
			if (n <= 0 || !free_all || count + (unsigned)n > m->guaranteed_cpus)
				continue;
			for (unsigned k = 0u; k < MAX_CPUS; k++)
				if (cpu_has(&core, k))
					cpu_add(&chosen, k);
			count += (unsigned)n;
		}
	if (m->guaranteed_cpus > (unsigned)most) {
		snprintf(why, sizeof why, "(guaranteed (cpus %u)) is more than the %d CPUs /etc/hull/users "
		         "gives the user", m->guaranteed_cpus, most);
		return why;
	}
	if (count < m->guaranteed_cpus) {
		snprintf(why, sizeof why, "(guaranteed (cpus %u)): %u of the %d CPUs /etc/hull/users gives the "
		         "user are free, the others their other machines'", m->guaranteed_cpus, count, most);
		return why;
	}
	cgroup_gather(base, &chosen);
	cpu_format(&chosen, text, sizeof text);
	if (cgroup_write(m->cgroup, "cpuset.cpus.exclusive", text) != 0)
		return "the machine's cpuset.cpus.exclusive could not be written";
	if (getuid() == 0) {
		if (cgroup_write(m->cgroup, "cpuset.cpus.partition", "root") != 0)
			return "the machine's cgroup could not be made a cpuset partition";
	} else {
		const char *args[] = { "cpus", m->guaranteed_root, m->cgroup, NULL };

		if (hull_root_call(args, (const uint8_t *)m->plan, m->plan_length, NULL, 0u, why,
		                   sizeof why) != 0)
			return why;
	}
	cgroup_read(m->cgroup, "cpuset.cpus.partition", text, sizeof text);
	if (strcmp(text, "root") != 0) {
		snprintf(why, sizeof why, "the kernel made the machine's cgroup no cpuset partition: %.200s", text);
		return why;
	}
	return NULL;
}

/*
 * cpus and memory where no systemd manager is there to ask and the core's
 * own cgroup is the user's: cpu.max and memory.max of a cgroup of the
 * machine's below it. The kernel gives children controllers only of a
 * cgroup holding no process, so those in it, the core and the shell it
 * came from, wait in a child beside the machines until the last with
 * limits has gone (cgroup_settle). NULL, or why not.
 */
static const char *own_limits(hull_machine *m)
{
	const struct {
		const char *name;
		int         wanted;
	} controllers[] = {
		{ "cpu",    m->cpus != 0u || m->cpu_weight != 0u },
		{ "memory", m->memory != 0u },
		{ "pids",   m->processes != 0u },
		{ "cpuset", m->guaranteed_cpus != 0u },
		{ "memory", m->guaranteed_memory != 0u },
	};
	const char *why = NULL;
	char        base[4200];
	char        rest[4300];
	char        text[48];
	size_t      at = 0u;

	if (own_cgroup(base, sizeof base) != 0)
		return "this core's cgroup is not the user's to write";
	text[0] = '\0';
	pthread_mutex_lock(&cgroup_lock);
	for (size_t i = 0u; i < sizeof controllers / sizeof controllers[0] && why == NULL; i++) {
		if (!controllers[i].wanted)
			continue;
		if (!cgroup_has(base, "cgroup.controllers", controllers[i].name))
			why = m->guaranteed_cpus != 0u && strcmp(controllers[i].name, "cpuset") == 0 ?
			      "this core's cgroup has no cpuset controller, which /etc/init.d/hull gives a user "
			      "with cpus=N after their name in /etc/hull/users" :
			      "this core's cgroup is the user's and was not given the cpu, memory and pids "
			      "controllers the limits want";
		else if (!cgroup_has(base, "cgroup.subtree_control", controllers[i].name) &&
		         strstr(text, controllers[i].name) == NULL)
			at += (size_t)snprintf(text + at, sizeof text - at, "%s+%s", at != 0u ? " " : "",
			                       controllers[i].name);
	}
	if (why == NULL && at != 0u) {
		snprintf(rest, sizeof rest, "%s/" CGROUP_REST, base);
		/* Emptied first, not where the kernel asks for it alone: cpu, a
		 * threaded controller, it gives with processes there, and then
		 * lets none into a child. */
		if ((mkdir(rest, 0755) != 0 && errno != EEXIST) || cgroup_move(base, rest) != 0 ||
		    cgroup_write(base, "cgroup.subtree_control", text) != 0)
			why = "the processes in this core's cgroup could not be moved aside for a limit below it";
	}
	if (why == NULL && make_cgroup(m, base) != 0)
		why = "a cgroup could not be made below this core's";
	if (why == NULL && m->cpus != 0u) {
		snprintf(text, sizeof text, "%llu 100000", (unsigned long long)m->cpus * 100000ull);
		if (cgroup_write(m->cgroup, "cpu.max", text) != 0)
			why = "cpu.max could not be written";
	}
	if (why == NULL && m->cpu_weight != 0u) {
		snprintf(text, sizeof text, "%u", m->cpu_weight);
		if (cgroup_write(m->cgroup, "cpu.weight", text) != 0)
			why = "cpu.weight could not be written";
	}
	if (why == NULL && m->memory != 0u) {
		char swap[4400];

		snprintf(text, sizeof text, "%llu", (unsigned long long)m->memory);
		if (cgroup_write(m->cgroup, "memory.max", text) != 0)
			why = "memory.max could not be written";
		/* A ceiling, not one with the host's swap above it. A kernel
		 * with no swap accounting has no such file. */
		snprintf(swap, sizeof swap, "%s/memory.swap.max", m->cgroup);
		if (why == NULL && access(swap, F_OK) == 0 && cgroup_write(m->cgroup, "memory.swap.max", "0") != 0)
			why = "memory.swap.max could not be written";
	}
	if (why == NULL && m->processes != 0u) {
		snprintf(text, sizeof text, "%llu", m->processes);
		if (cgroup_write(m->cgroup, "pids.max", text) != 0)
			why = "pids.max could not be written";
	}
	if (why == NULL && (m->guaranteed_cpus != 0u || m->guaranteed_memory != 0u))
		why = guarantee(m, base);
	/* Its network is its pasta's, which the host's load would otherwise
	 * reach: on its CPUs too, and its memory counted with the machine's. */
	if (why == NULL && m->guaranteed_cpus != 0u && m->pasta > 0) {
		snprintf(text, sizeof text, "%ld", (long)m->pasta);
		if (cgroup_write(m->cgroup, "cgroup.procs", text) != 0 && errno != ESRCH)
			why = "the machine's pasta could not join its cgroup";
	}
	if (why != NULL && m->cgroup[0] == '\0')
		cgroup_settle(base);
	pthread_mutex_unlock(&cgroup_lock);
	return why;
}

static int limited(const hull_machine *m)
{
	return m->cpus != 0u || m->memory != 0u || m->processes != 0u || m->cpu_weight != 0u ||
	       m->guaranteed_cpus != 0u || m->guaranteed_memory != 0u;
}

/* The machine's own cgroup's count of `event` in `file`, 0 where there is
 * none: what its limits did to it. */
static unsigned long long cgroup_event(const hull_machine *m, const char *file, const char *event)
{
	char               path[4400];
	char               line[128];
	size_t             n = strlen(event);
	unsigned long long count = 0ull;
	FILE              *in;

	if (m->cgroup[0] == '\0' ||
	    (size_t)snprintf(path, sizeof path, "%s/%s", m->cgroup, file) >= sizeof path ||
	    (in = fopen(path, "re")) == NULL)
		return 0ull;
	while (fgets(line, sizeof line, in) != NULL)
		if (strncmp(line, event, n) == 0 && line[n] == ' ')
			count = strtoull(line + n + 1u, NULL, 10);
	fclose(in);
	return count;
}

/* Which of its limits the machine met, on its stderr: a program killed for
 * memory, or refused a fork, says nothing of why itself. */
static void say_limits(hull_machine *m)
{
	const unsigned long long killed = cgroup_event(m, "memory.events", "oom_kill");
	const unsigned long long refused = cgroup_event(m, "pids.events", "max");
	char                     said[200];

	if (killed != 0ull) {
		int n = snprintf(said, sizeof said, "hull: %llu process%s killed at the machine's (memory ...), "
		                 "%llu bytes, its tmpfs counted\n", killed, killed == 1ull ? "" : "es", m->memory);

		host->on_data(m->core, NULL, 2, (const uint8_t *)said, (size_t)n);
	}
	if (refused != 0ull) {
		int n = snprintf(said, sizeof said, "hull: %llu fork%s refused at the machine's (processes %llu)\n",
		                 refused, refused == 1ull ? "" : "s", m->processes);

		host->on_data(m->core, NULL, 2, (const uint8_t *)said, (size_t)n);
	}
}

/*
 * cpus and memory, section 6's ceiling for ns, as a systemd scope the init
 * is moved into before its workload starts: CPUQuota of N CPUs' time and
 * MemoryMax. A cgroup the user may write is one systemd delegates, so its
 * manager is the rootless way there -- the user's for a core run as the
 * user, the system's for one run as root -- and where none is on the bus
 * and own_limits() cannot either, refused rather than run unlimited. The scope is the init's and
 * what it forks, and ends with the last of them. It is asked for by
 * busctl, and the init's own cgroup read until it is there, since the
 * manager moves it once the call has returned. NULL, or why in `why`.
 */
static const char *start_limits(hull_machine *m, char *why, size_t cap)
{
	char        unit[40];
	char        pid_text[24];
	char        count[4];
	char        quota[24];
	char        memory[24];
	char        weight[16];
	char        tasks[24];
	char        said[160];
	const char *argv[40];
	unsigned    n = 0u;
	unsigned    properties = 1u;

	/* A partition and memory.min are no scope's to give: hull's own
	 * cgroup's, or nothing. */
	if (m->guaranteed_cpus != 0u || m->guaranteed_memory != 0u) {
		const char *own = own_limits(m);

		if (own == NULL)
			return NULL;
		snprintf(why, cap, "(guaranteed ...) is given in a cgroup of hull's own, below the user's that "
		         "/etc/init.d/hull makes: %s", own);
		return why;
	}
	snprintf(unit, sizeof unit, "hull-%ld.scope", (long)m->pid);
	snprintf(pid_text, sizeof pid_text, "%ld", (long)m->pid);
	argv[n++] = "busctl";
	argv[n++] = getuid() == 0 ? "--system" : "--user";
	argv[n++] = "call";
	argv[n++] = "org.freedesktop.systemd1";
	argv[n++] = "/org/freedesktop/systemd1";
	argv[n++] = "org.freedesktop.systemd1.Manager";
	argv[n++] = "StartTransientUnit";
	argv[n++] = "ssa(sv)a(sa(sv))";
	argv[n++] = unit;
	argv[n++] = "fail";
	argv[n++] = count;
	argv[n++] = "PIDs";
	argv[n++] = "au";
	argv[n++] = "1";
	argv[n++] = pid_text;
	if (m->cpus != 0u) {
		snprintf(quota, sizeof quota, "%llu", (unsigned long long)m->cpus * 1000000ull);
		argv[n++] = "CPUQuotaPerSecUSec";
		argv[n++] = "t";
		argv[n++] = quota;
		properties++;
	}
	if (m->memory != 0u) {
		snprintf(memory, sizeof memory, "%llu", m->memory);
		argv[n++] = "MemoryMax";
		argv[n++] = "t";
		argv[n++] = memory;
		argv[n++] = "MemorySwapMax";
		argv[n++] = "t";
		argv[n++] = "0";
		properties += 2u;
	}
	if (m->cpu_weight != 0u) {
		snprintf(weight, sizeof weight, "%u", m->cpu_weight);
		argv[n++] = "CPUWeight";
		argv[n++] = "t";
		argv[n++] = weight;
		properties++;
	}
	if (m->processes != 0u) {
		snprintf(tasks, sizeof tasks, "%llu", m->processes);
		argv[n++] = "TasksMax";
		argv[n++] = "t";
		argv[n++] = tasks;
		properties++;
	}
	/* An image's init gets the scope delegated, its cgroups its own to
	 * make below it (start_cgroup). */
	if (m->init != NULL) {
		argv[n++] = "Delegate";
		argv[n++] = "b";
		argv[n++] = "true";
		properties++;
	}
	argv[n++] = "0";
	argv[n] = NULL;
	snprintf(count, sizeof count, "%u", properties);
	if (hull_hostnet_run(argv, said, sizeof said) != 0) {
		const char *own = limited(m) ? own_limits(m) : "no limit is asked";

		if (own == NULL)
			return NULL;
		snprintf(why, cap, "cpus, memory, processes and cpu_weight are a systemd scope's, and the %s "
		         "manager gave none: %s; nor "
		         "a cgroup of hull's own: %s. `hull doctor` says how one is given", getuid() == 0 ? "system's" : "user's", said, own);
		return why;
	}
	{
		char path[48];

		snprintf(path, sizeof path, "/proc/%ld/cgroup", (long)m->pid);
		for (int tries = 0; tries < LIMITS_TRIES; tries++) {
			struct timespec step = { 0, 10000000L };
			char            line[512];
			FILE           *file = fopen(path, "re");
			int             there = 0;

			if (file != NULL) {
				while (fgets(line, sizeof line, file) != NULL)
					there = there || (strncmp(line, "0::", 3u) == 0 && strstr(line, unit) != NULL);
				fclose(file);
			}
			if (there)
				return NULL;
			nanosleep(&step, NULL);
		}
	}
	snprintf(why, cap, "cpus and memory: the scope %s did not take the machine's init in %d s",
	         unit, LIMITS_TRIES / 100);
	return why;
}

/*
 * A cgroup of the machine's own for an image's init, (init PATH): systemd
 * as PID 1 makes its own cgroups below its cgroup namespace's root, and
 * stops where it may not. Where the core's own cgroup is the user's to
 * write (own_cgroup) the machine gets hull-PID below it, which
 * the user makes; else the user's manager is asked for a delegated scope,
 * as for limits; and where neither is had, the machine goes on without,
 * as an init that needs no cgroup of its own does. The init makes a cgroup
 * namespace once it is there (run_init), so its own cgroup is its root.
 */
static void start_cgroup(hull_machine *m)
{
	char base[4200];
	char ignored[512];

	if (own_cgroup(base, sizeof base) == 0 && make_cgroup(m, base) == 0)
		return;
	(void)start_limits(m, ignored, sizeof ignored);
}

/*
 * The machine's network under NAT: pasta, as the user, attached to the
 * init's user and network namespaces by its pid, configuring eth0 there
 * as passt does a vm's -- GUEST_ADDRESS, the gateway, the host's resolver
 * at DNS_ADDRESS -- with --no-map-gw, so the machine cannot reach what
 * listens on the host's loopback only for the user. Each port, and an
 * sshd's, is forwarded in from the machine's 127.107 address; pasta's
 * loopback path, which passt lacks, carries a connection from the host's
 * loopback in (section 8.1). Nothing goes the other way, -T and -U none.
 * pasta's parent exits once it is set up, 0 or with its reason on the
 * pipe; the daemon it leaves ends when the init's /proc entry goes, so it
 * needs no supervising and outlives a core under keep with its machine.
 * NULL, or why in `why`.
 */
/*
 * Whether `pid` is pasta's daemon for the init `init`: pasta, the user's,
 * given the init's pid as its last word. Read again before each signal,
 * as a pid is a moment and not a process.
 */
static int pasta_of(pid_t pid, pid_t init)
{
	char    path[64];
	char    words[4096];
	char    want[24];
	ssize_t n;
	int     fd;
	size_t  last = 0u;

	snprintf(path, sizeof path, "/proc/%ld/cmdline", (long)pid);
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return 0;
	n = read(fd, words, sizeof words - 1u);
	close(fd);
	if (n <= 0)
		return 0;
	words[n] = '\0';
	for (ssize_t i = 0; i + 1 < n; i++)
		if (words[i] == '\0')
			last = (size_t)i + 1u;
	snprintf(want, sizeof want, "%ld", (long)init);
	return strcmp(words + last, want) == 0 &&
	       (strcmp(words, "pasta") == 0 ||
	        (strlen(words) > 6u && strcmp(words + strlen(words) - 6u, "/pasta") == 0));
}

/* pasta's daemon for `init`, which its parent left on exiting: found in
 * /proc, as it writes no pid file where AppArmor lets it be read here
 * (engine/qemu.c says the same of passt). 0 where none is seen. */
static pid_t find_pasta(pid_t init)
{
	DIR           *proc = opendir("/proc");
	struct dirent *entry;
	pid_t          found = 0;

	while (proc != NULL && found == 0 && (entry = readdir(proc)) != NULL) {
		pid_t pid;

		if (entry->d_name[0] < '1' || entry->d_name[0] > '9')
			continue;
		pid = (pid_t)strtol(entry->d_name, NULL, 10);
		if (pasta_of(pid, init))
			found = pid;
	}
	if (proc != NULL)
		closedir(proc);
	return found;
}

/*
 * pasta ended with its machine, and waited for, at most 2 s: left to see
 * the namespace go by itself it took about a second, its ports held all
 * the while, so a run of the same machine straight after -- on any
 * engine, a test's loop or `make check-flip`'s next backend -- found its
 * address and port in use. A daemon gone or another's by now is left.
 */
static void end_pasta(hull_machine *m)
{
	if (m->pasta <= 0 || !pasta_of(m->pasta, m->pid)) {
		m->pasta = 0;
		return;
	}
	kill(m->pasta, SIGTERM);
	for (int tries = 0; tries < 200; tries++) {
		char  path[64];
		char  stat_line[256];
		int   fd;
		ssize_t n;
		char *state;

		snprintf(path, sizeof path, "/proc/%ld/stat", (long)m->pasta);
		if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
			break;
		n = read(fd, stat_line, sizeof stat_line - 1u);
		close(fd);
		stat_line[n > 0 ? n : 0] = '\0';
		/* Exited, its sockets closed, though not yet reaped. */
		if ((state = strrchr(stat_line, ')')) != NULL && state[1] == ' ' && state[2] == 'Z')
			break;
		usleep(10000);
	}
	m->pasta = 0;
}

static const char *start_pasta(hull_machine *m, char *why, size_t cap)
{
	char        pid_text[24];
	char        forward[MAX_PORTS + 1u][96];
	const char *argv[40 + 2u * (MAX_PORTS + 1u)];
	unsigned    n = 0u;
	unsigned    tcp = 0u;
	unsigned    udp = 0u;
	int         said[2];
	int         status;
	pid_t       pid;
	ssize_t     got;

	argv[n++] = "pasta";
	argv[n++] = "--quiet";
	if (m->bridge) {
		/* On hull's bridge, its ports alone: pasta's loopback path splices
		 * a connection to the machine's address there, and its tap, which
		 * this pasta cannot do without, is left down and unaddressed, the
		 * machine's network being the bridge's. */
		argv[n++] = "--ns-ifname";
		argv[n++] = "hp0";
		argv[n++] = "--ipv4-only";
		argv[n++] = "--address";
		argv[n++] = m->bridge_address;
		argv[n++] = "--netmask";
		argv[n++] = "15";
	} else {
		argv[n++] = "--config-net";
		argv[n++] = "--ns-ifname";
		argv[n++] = "eth0";
		argv[n++] = "--ipv4-only";
		argv[n++] = "--address";
		argv[n++] = GUEST_ADDRESS;
		argv[n++] = "--netmask";
		argv[n++] = "24";
		argv[n++] = "--gateway";
		argv[n++] = GATEWAY_ADDRESS;
		argv[n++] = "--no-map-gw";
		argv[n++] = "--dns-forward";
		argv[n++] = DNS_ADDRESS;
	}
	for (unsigned i = 0u; i <= m->port_count; i++) {
		int udp_port = i < m->port_count && m->port_udp[i];

		if (i == m->port_count && !m->ssh)
			break;
		snprintf(forward[i], sizeof forward[i], "%s/%u:%u", m->address_text,
		         i < m->port_count ? m->port_host[i] : (unsigned)HULL_SSH_PORT,
		         i < m->port_count ? m->port_guest[i] : (unsigned)HULL_SSH_PORT);
		argv[n++] = udp_port ? "-u" : "-t";
		argv[n++] = forward[i];
		if (udp_port)
			udp++;
		else
			tcp++;
	}
	if (tcp == 0u) {
		argv[n++] = "-t";
		argv[n++] = "none";
	}
	if (udp == 0u) {
		argv[n++] = "-u";
		argv[n++] = "none";
	}
	argv[n++] = "-T";
	argv[n++] = "none";
	argv[n++] = "-U";
	argv[n++] = "none";
	snprintf(pid_text, sizeof pid_text, "%ld", (long)m->pid);
	argv[n++] = pid_text;
	argv[n] = NULL;

	if (pipe2(said, O_CLOEXEC) != 0) {
		snprintf(why, cap, "the machine's network: %s", strerror(errno));
		return why;
	}
	pid = fork();
	if (pid == 0) {
		int null = open("/dev/null", O_RDWR);

		if (null < 0 || dup2(null, 0) < 0 || dup2(said[1], 1) < 0 || dup2(said[1], 2) < 0)
			_exit(126);
		syscall(SYS_close_range, 3u, ~0u, 0u);
		execvp(argv[0], (char *const *)argv);
		fprintf(stderr, "pasta, which a chroot machine's network needs: %s", strerror(errno));
		_exit(127);
	}
	close(said[1]);
	if (pid < 0) {
		close(said[0]);
		snprintf(why, cap, "pasta cannot be started: %s", strerror(errno));
		return why;
	}
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
	/* What it said, without waiting on the daemon, which may hold the
	 * pipe's other end. */
	fcntl(said[0], F_SETFL, O_NONBLOCK);
	got = read(said[0], why, cap - 1u);
	close(said[0]);
	if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
		m->pasta = find_pasta(m->pid);
		return NULL;
	}
	if (got <= 0)
		snprintf(why, cap, "pasta could not give the machine its network");
	else {
		why[got] = '\0';
		while (got > 0 && (why[got - 1] == '\n' || why[got - 1] == '\r'))
			why[--got] = '\0';
	}
	return why;
}

static const char *make_dir(hull_machine *m)
{
	static unsigned counter;
	const char     *runtime = getenv("XDG_RUNTIME_DIR");
	char            parent[3900];

	if (runtime == NULL || runtime[0] != '/')
		return "XDG_RUNTIME_DIR is not set";
	snprintf(parent, sizeof parent, "%s/hull", runtime);
	mkdir(parent, 0700);
	sweep(parent);
	snprintf(m->dir, sizeof m->dir, "%s/chroot-%ld-%u", parent, (long)getpid(),
	         __atomic_add_fetch(&counter, 1u, __ATOMIC_RELAXED));
	if (mkdir(m->dir, 0700) != 0) {
		m->dir[0] = '\0';
		return "the machine's directory cannot be made";
	}
	return NULL;
}

/* --- operations ---------------------------------------------------------- */

static hull_status chroot_create(hull_core *core, hull_buf plan, hull_machine **out,
                                 hull_error *error)
{
	hull_sexpr_doc doc;
	hull_machine  *m;
	const char    *reason;

	(void)core;
	if (hull_sexpr_open(&doc, plan.data, plan.len, HULL_SEXPR_CANONICAL, NULL) != HULL_SEXPR_OK)
		return fail(error, HULL_ERR_UNSUPPORTED, "the plan is not canonical");
	m = calloc(1u, sizeof *m);
	if (m == NULL)
		return fail(error, HULL_ERR_INTERNAL, "out of memory");
	m->core  = core;
	m->conn  = -1;
	m->input[0] = m->input[1] = -1;
	m->card = -1;
	m->usb_netlink = -1;
	m->pidfd = -1;
	for (unsigned i = 0u; i < MAX_SEGMENTS; i++)
		m->segment_fd[i] = -1;
	pthread_mutex_init(&m->lock, NULL);
	pthread_cond_init(&m->done_cond, NULL);
	reason = read_plan(m, &doc);
	/* Kept for a machine kept, which persists it, and for one hull-root
	 * puts on a bridge, which checks it (section 7). */
	if (reason == NULL && (m->keep || m->bridge_root[0] != '\0' || m->devices_root[0] != '\0' ||
	                       m->guaranteed_root[0] != '\0')) {
		m->plan_length = plan.len;
		if ((m->plan = malloc(plan.len)) == NULL)
			reason = "out of memory";
		else
			memcpy(m->plan, plan.data, plan.len);
	}
	if (reason != NULL) {
		release(m);
		return fail(error, HULL_ERR_UNSUPPORTED, reason);
	}
	*out = m;
	host->on_state(core, m, "created");
	return HULL_OK;
}

/* A composefs machine's root, staged in its directory: root/, which the
 * init covers with its tmpfs and mounts the tree's FUSE under, and view/,
 * the tree's /etc/passwd and /etc/group read from the store, for (user
 * ...) to be resolved before the tree is mounted. */
static const char *stage_composefs(hull_machine *m)
{
	static const char *const files[] = { "etc/passwd", "etc/group" };
	char                     path[4400];
	char                     why[300];

	free(m->root);
	if ((m->root = malloc(strlen(m->dir) + sizeof "/root")) == NULL)
		return "out of memory";
	sprintf(m->root, "%s/root", m->dir);
	snprintf(m->lookup, sizeof m->lookup, "%s/view", m->dir);
	snprintf(path, sizeof path, "%s/etc", m->lookup);
	if (mkdir(m->root, 0700) != 0 || mkdir(m->lookup, 0700) != 0 || mkdir(path, 0700) != 0)
		return "the composefs root's staging cannot be made";
	for (unsigned i = 0u; i < sizeof files / sizeof files[0]; i++) {
		snprintf(path, sizeof path, "%s/%s", m->lookup, files[i]);
		if (hull_storefs_extract(m->cfs_store, m->cfs_pack ? NULL : m->cfs_hex, files[i], path, why,
		                         sizeof why) < 0) {
			static char said[400];

			snprintf(said, sizeof said, "the stored tree: %s", why);
			return said;
		}
	}
	return NULL;
}

/* Whether a machine in place runs its (user ...) as a uid of the user's
 * range and not as the user: on the host's own /, read-only, with no
 * volume it may write. Nothing there is the user's own to write, nothing
 * of it can be written, and whoever asked for another user wants what it
 * leaves and may read told apart from theirs. Any other tree is the
 * user's, whose files such a uid could not read or would own. */
static int strangers(const hull_machine *m)
{
	struct stat here;
	struct stat top;

	if (!m->readonly_root || m->user == NULL || stat(m->root, &here) != 0 || stat("/", &top) != 0 ||
	    here.st_dev != top.st_dev || here.st_ino != top.st_ino)
		return 0;
	for (unsigned i = 0u; i < m->volume_count; i++)
		if (!m->volume_readonly[i])
			return 0;
	return 1;
}

static hull_status chroot_start(hull_core *core, hull_machine *m, hull_error *error)
{
	int         pair[2];
	int         report[2];
	int         mapped[2];
	int         dir_fd = -1;
	int         wanted;
	uid_t       uid = getuid();
	gid_t       gid = getgid();
	ssize_t     n;
	const char *reason;
	const char *net = NULL;
	char        net_why[sizeof ((hull_machine *)0)->detail];

	if (m->started)
		return fail(error, HULL_ERR_BUSY, "the machine has been started already");
	/* Its devices as the host has them now: a board is plugged in, reset
	 * and plugged in again between a plan and a start. */
	for (unsigned i = 0u; i < m->device_count; i++) {
		if (hull_hostdev_find(&m->device[i], m->detail, sizeof m->detail) != NULL)
			return fail(error, HULL_ERR_RUNTIME, m->detail);
		/* Its /dev/pts is a devpts of its own, where nothing is bound. */
		if (strncmp(m->device[i].host.node, "/dev/pts/", 9u) == 0) {
			snprintf(m->detail, sizeof m->detail,
			         "%s is a pty of the host's, and a machine's /dev/pts is its own",
			         m->device[i].host.node);
			return fail(error, HULL_ERR_RUNTIME, m->detail);
		}
	}
	/* Root mode's devices: hull-root makes each again as the user's node,
	 * bound at the host's path in its place (section 7). */
	if (m->devices_root[0] != '\0' &&
	    hull_root_grant(m->devices_root, (const uint8_t *)m->plan, m->plan_length, m->device,
	                    m->device_count, m->devices_dir, sizeof m->devices_dir, m->detail,
	                    sizeof m->detail) != NULL)
		return fail(error, HULL_ERR_RUNTIME, m->detail);
	if (hull_hostdev_claim(m, m->device, m->device_count, m->detail, sizeof m->detail) != NULL) {
		hull_root_ungrant(m->device, m->device_count, m->devices_dir);
		return fail(error, HULL_ERR_RUNTIME, m->detail);
	}
	/* A kept machine's directory, for its init.sock; a composefs one's,
	 * for its root's staging and what (user ...) reads. */
	if ((m->keep || m->staged || m->hosts != NULL || m->resolver != NULL ||
	     m->composefs != NULL) &&
	    ((reason = make_dir(m)) != NULL ||
	     (m->keep && (dir_fd = open(m->dir, O_PATH | O_DIRECTORY | O_CLOEXEC)) < 0))) {
		snprintf(m->detail, sizeof m->detail, "%s",
		         reason != NULL ? reason : "the machine's directory cannot be opened");
		if (m->dir[0] != '\0')
			remove_dir(m->dir);
		m->dir[0] = '\0';
		return fail(error, HULL_ERR_RUNTIME, m->detail);
	}
	if (m->composefs != NULL && (reason = stage_composefs(m)) != NULL) {
		snprintf(m->detail, sizeof m->detail, "%s", reason);
		remove_dir(m->dir);
		m->dir[0] = '\0';
		return fail(error, HULL_ERR_RUNTIME, m->detail);
	}
	/* A port on each segment, from the core's switch, which the init takes
	 * and the engine then closes, so that the port goes with the machine. */
	for (unsigned i = 0u; i < m->segment_count; i++) {
		if (host->struct_size < offsetof(hull_host_ops, segment) + sizeof host->segment ||
		    host->segment == NULL) {
			snprintf(m->detail, sizeof m->detail, "the core has no switch for a segment");
			m->segment_fd[i] = -1;
		} else {
			m->segment_fd[i] = host->segment(m->core, m->segment[i], m->detail,
			                                 sizeof m->detail);
		}
		if (m->segment_fd[i] < 0) {
			for (unsigned j = 0u; j < i; j++) {
				close(m->segment_fd[j]);
				m->segment_fd[j] = -1;
			}
			if (dir_fd >= 0)
				close(dir_fd);
			return fail(error, HULL_ERR_RUNTIME, m->detail);
		}
	}
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0 ||
	    pipe2(report, O_CLOEXEC) != 0 || pipe2(mapped, O_CLOEXEC) != 0 ||
	    (m->takes_input && pipe2(m->input, O_CLOEXEC) != 0)) {
		if (dir_fd >= 0)
			close(dir_fd);
		return fail(error, HULL_ERR_RUNTIME, "pipe");
	}
	/* clone with no stack is fork into new namespaces: the child is PID 1
	 * of its own. The ids are read first, since in the child's new user
	 * namespace they are unmapped until it maps them. */
	m->pid = (pid_t)HULL_RAW_CLONE(CLONE_NEWUSER | CLONE_NEWNS | CLONE_NEWUTS | CLONE_NEWPID |
	                               (m->no_network || m->nat || m->bridge ? CLONE_NEWNET : 0) |
	                               SIGCHLD);
	if (m->pid < 0)
		return fail(error, HULL_ERR_RUNTIME, "clone");
	if (m->pid == 0) {
		close(report[0]);
		close(pair[0]);
		close(mapped[1]);
		run_init(m, uid, gid, pair[1], dir_fd, report[1], mapped[0]);
	}
	close(pair[1]);
	close(report[1]);
	close(mapped[0]);
	if (m->input[0] >= 0) {
		close(m->input[0]);
		m->input[0] = -1;
		fcntl(m->input[1], F_SETFL, O_NONBLOCK);
	}
	for (unsigned i = 0u; i < m->segment_count; i++) {
		close(m->segment_fd[i]);
		m->segment_fd[i] = -1;
	}
	/* Many uids only above an overlay, whose upper layer is a tmpfs in the
	 * machine's own namespace: in a directory used in place an owner other
	 * than the user would be one on the user's own disk. */
	/* Not with a kept upper, which is on the user's disk. */
	{
		int kept = m->upper != NULL;

		/* Nor with a volume's upper kept, on the user's disk too. */
		for (unsigned i = 0u; i < m->volume_count; i++)
			kept = kept || m->volume_stack[i].upper != NULL;
		wanted = ((m->overlay && !m->readonly_root) || strangers(m)) && !kept;
		m->many = wanted && hull_map_many(m->pid, uid, gid);
	}
	/* Its network before the init goes on, so the workload starts with
	 * one; an init whose network cannot be had is killed, and the report
	 * read below then says why. */
	if (m->nat && (net = start_pasta(m, net_why, sizeof net_why)) != NULL)
		kill(m->pid, SIGKILL);
	if (m->bridge && (net = start_bridge(m, net_why, sizeof net_why)) != NULL)
		kill(m->pid, SIGKILL);
	/* Its ports and sshd on hull's bridge, forwarded by pasta from its
	 * 127.107 address as under NAT. */
	if (net == NULL && m->bridge_own && (m->port_count != 0u || m->ssh) &&
	    (net = start_pasta(m, net_why, sizeof net_why)) != NULL)
		kill(m->pid, SIGKILL);
	/* Its limits too, so nothing it runs is ever outside them. */
	if (net == NULL && limited(m) &&
	    (net = start_limits(m, net_why, sizeof net_why)) != NULL)
		kill(m->pid, SIGKILL);
	else if (net == NULL && m->init != NULL && !limited(m))
		start_cgroup(m);
	if (write(mapped[1], m->many ? "M" : wanted ? "O" : "S", 1u) != 1) {
		/* The child reads its end closed and says so on the report. */
	}
	/* After it, what the machine is to be told of its tree's owners, if
	 * anything: read to the end, the end being this close. */
	{
		char notice[1024];

		owner_notice(m, uid, gid, notice, sizeof notice);
		if (notice[0] != '\0' && write(mapped[1], notice, strlen(notice)) < 0) {
			/* a notice lost is a notice; the machine runs */
		}
	}
	close(mapped[1]);
	if (dir_fd >= 0)
		close(dir_fd);
	m->conn = pair[0];

	/* The report pipe closes on exec; anything written on it is why the
	 * child could not get that far, and nothing in START_LIMIT_MS is an
	 * init that never will, killed and said so. */
	{
		struct pollfd waiting = { .fd = report[0], .events = POLLIN };
		int           ready;

		while ((ready = poll(&waiting, 1u, START_LIMIT_MS)) < 0 && errno == EINTR)
			;
		if (ready == 0) {
			kill(m->pid, SIGKILL);
			snprintf(m->detail, sizeof m->detail,
			         "the machine's init did not reach its workload in %d s, and was killed",
			         START_LIMIT_MS / 1000);
			n = (ssize_t)strlen(m->detail);
		} else {
			n = read(report[0], m->detail, sizeof m->detail - 1u);
		}
		if (net != NULL) {
			snprintf(m->detail, sizeof m->detail, "%s", net);
			n = (ssize_t)strlen(m->detail);
		}
	}
	close(report[0]);
	if (n > 0) {
		m->detail[n] = '\0';
		waitpid(m->pid, NULL, 0);
		close(m->conn);
		m->conn = -1;
		m->done = 1;
		if (m->dir[0] != '\0')
			remove_dir(m->dir);
		m->dir[0] = '\0';
		return fail(error, HULL_ERR_RUNTIME, m->detail);
	}
	if (pthread_create(&m->reader, NULL, read_workload, m) != 0) {
		kill(m->pid, SIGKILL);
		waitpid(m->pid, NULL, 0);
		m->done = 1;
		return fail(error, HULL_ERR_INTERNAL, "the reader thread could not start");
	}
	watch_usb_start(m);
	m->started = 1;
	host->on_state(core, m, "running");
	return HULL_OK;
}

/* Wait for the workload to be gone, up to `timeout_ms`. */
static int wait_done(hull_machine *m, int timeout_ms)
{
	struct timespec deadline;
	int             done;

	clock_gettime(CLOCK_REALTIME, &deadline);
	deadline.tv_sec  += timeout_ms / 1000;
	deadline.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
	if (deadline.tv_nsec >= 1000000000L) {
		deadline.tv_sec++;
		deadline.tv_nsec -= 1000000000L;
	}
	pthread_mutex_lock(&m->lock);
	while (!m->done && pthread_cond_timedwait(&m->done_cond, &m->lock, &deadline) == 0)
		;
	done = m->done;
	pthread_mutex_unlock(&m->lock);
	return done;
}

/* `signal` to the init, unless it has been reaped and its pid freed. */
/*
 * hull's init where (init PATH) handed PID 1 to the image's: PID 1's child
 * named HANDED_NAME, which relays the workload and takes its signals; 0
 * where there is none. The children are the kernel's list, of a process
 * the reader has not reaped, under the machine's lock.
 */
static pid_t handed_init(const hull_machine *m)
{
	char  path[64];
	FILE *list;
	long  child;
	pid_t found = 0;

	snprintf(path, sizeof path, "/proc/%ld/task/%ld/children", (long)m->pid, (long)m->pid);
	list = fopen(path, "re");
	while (list != NULL && found == 0 && fscanf(list, "%ld", &child) == 1) {
		char  comm[32] = "";
		FILE *name;

		snprintf(path, sizeof path, "/proc/%ld/comm", child);
		if ((name = fopen(path, "re")) != NULL) {
			if (fgets(comm, sizeof comm, name) != NULL)
				comm[strcspn(comm, "\n")] = '\0';
			fclose(name);
		}
		if (strcmp(comm, HANDED_NAME) == 0)
			found = (pid_t)child;
	}
	if (list != NULL)
		fclose(list);
	return found;
}

static void signal_init(hull_machine *m, int signal)
{
	pid_t to;

	pthread_mutex_lock(&m->lock);
	/* Handed over, a signal is the workload's, by hull's init, as without
	 * the key, a machine taken back by a later core as well; a KILL is
	 * PID 1's, which ends the namespace whole. */
	to = m->init != NULL && signal != SIGKILL && !m->done ? handed_init(m) : 0;
	if (to > 0)
		kill(to, signal);
	else if (!m->done && m->adopted)
		syscall(SYS_pidfd_send_signal, m->pidfd, signal, NULL, 0u);
	else if (!m->done)
		kill(m->pid, signal);
	pthread_mutex_unlock(&m->lock);
}

/* --- following a USB device ------------------------------------------- */

/* The core's half of follow_usb(): the kernel's uevents read, as any user
 * may, and where a device the machine was given is added at its port again
 * under another node, the init told its old node and its new. Only the
 * kernel's own events are taken, a sender's port id being 0. */
static void *watch_usb(void *arg)
{
	hull_machine *m = arg;
	char          nodes[HULL_MAX_DEVICES][32];
	char          event[8192];

	for (unsigned i = 0u; i < m->device_count; i++)
		snprintf(nodes[i], sizeof nodes[i], "%s",
		         m->device[i].kind == HULL_DEVICE_USB && m->device[i].host.granted[0] == '\0' ?
		         m->device[i].host.node : "");
	for (;;) {
		struct pollfd      fds[2] = { { m->usb_netlink, POLLIN, 0 }, { m->usb_stop[0], POLLIN, 0 } };
		struct sockaddr_nl from;
		socklen_t          length = sizeof from;
		ssize_t            n;

		if (poll(fds, 2u, -1) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (fds[1].revents != 0)
			break;
		n = recvfrom(m->usb_netlink, event, sizeof event, MSG_DONTWAIT, (struct sockaddr *)&from,
		             &length);
		if (n <= 0 || length != sizeof from || from.nl_pid != 0u)
			continue;
		for (unsigned i = 0u; i < m->device_count; i++) {
			char node[32];
			char message[USB_MESSAGE] = { 0 };

			if (nodes[i][0] == '\0' ||
			    !hull_hostdev_usb_added(event, (size_t)n, m->device[i].host.port, node,
			                            sizeof node) ||
			    strcmp(node, nodes[i]) == 0)
				continue;
			memcpy(message, nodes[i], strlen(nodes[i]));
			memcpy(message + 32, node, strlen(node));
			if (write(m->usb_conn, message, sizeof message) == (ssize_t)sizeof message)
				memcpy(nodes[i], node, sizeof node);
		}
	}
	return NULL;
}

/* The watcher started, where the machine follows a USB device; nothing
 * where the kernel's uevents cannot be read, the device then kept at the
 * node it was found at, as before. */
static void watch_usb_start(hull_machine *m)
{
	struct sockaddr_nl here = { .nl_family = AF_NETLINK, .nl_groups = 1u };

	m->usb_watching = 0;
	if (!follows_usb(m) || m->conn < 0)
		return;
	m->usb_netlink = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
	if (m->usb_netlink < 0 || bind(m->usb_netlink, (struct sockaddr *)&here, sizeof here) != 0 ||
	    pipe2(m->usb_stop, O_CLOEXEC) != 0) {
		if (m->usb_netlink >= 0)
			close(m->usb_netlink);
		m->usb_netlink = -1;
		return;
	}
	if ((m->usb_conn = fcntl(m->conn, F_DUPFD_CLOEXEC, 0)) < 0 ||
	    pthread_create(&m->usb_watcher, NULL, watch_usb, m) != 0) {
		if (m->usb_conn >= 0)
			close(m->usb_conn);
		close(m->usb_netlink);
		close(m->usb_stop[0]);
		close(m->usb_stop[1]);
		m->usb_netlink = -1;
		return;
	}
	m->usb_watching = 1;
}

static void unwatch_usb(hull_machine *m)
{
	if (!m->usb_watching)
		return;
	if (write(m->usb_stop[1], "", 1u) != 1)
		pthread_cancel(m->usb_watcher);
	pthread_join(m->usb_watcher, NULL);
	close(m->usb_stop[0]);
	close(m->usb_stop[1]);
	close(m->usb_netlink);
	close(m->usb_conn);
	m->usb_netlink = -1;
	m->usb_watching = 0;
}

/* SIGTERM, and SIGKILL if that is not enough within `timeout_ms`. */
static hull_status chroot_stop(hull_core *core, hull_machine *m, int timeout_ms,
                               hull_error *error)
{
	(void)core;
	(void)error;
	if (!m->started || wait_done(m, 0))
		return HULL_OK;
	host->on_state(core, m, "stopping");
	signal_init(m, m->stop_signal);
	if (!wait_done(m, timeout_ms)) {
		signal_init(m, SIGKILL);
		wait_done(m, 60000);
	}
	return HULL_OK;
}

static hull_status chroot_destroy(hull_core *core, hull_machine *m, hull_error *error)
{
	if (m->started) {
		chroot_stop(core, m, 0, error);
		pthread_join(m->reader, NULL);
	}
	unwatch_usb(m);
	/* The work directories overlayfs left, which the user could not
	 * remove: its namespace, and so its mounts, are gone with it. */
	hull_stack_unwork(m->upper_work);
	for (unsigned i = 0u; i < m->volume_count; i++)
		hull_stack_unwork(m->volume_stack[i].upper_work);
	{
		/* Its directory and its cgroup, both gone or said: what stays
		 * is a process that outlived the machine, or files on the
		 * host's disk, which nobody else would look for. */
		static char why[600];
		char        cgroup[sizeof m->cgroup];
		char        left[400] = "";

		snprintf(cgroup, sizeof cgroup, "%s", m->cgroup);
		if (m->dir[0] != '\0') {
			mark_adopted(m->dir, 0);
			remove_dir(m->dir);
			hull_access_left(m->dir, left, sizeof left);
		}
		release(m);
		if (left[0] == '\0' && cgroup[0] != '\0' && access(cgroup, F_OK) == 0)
			snprintf(left, sizeof left, "%.360s, its processes not all ended", cgroup);
		if (left[0] != '\0') {
			snprintf(why, sizeof why, "left behind: %s", left);
			return fail(error, HULL_ERR_RUNTIME, why);
		}
	}
	return HULL_OK;
}

/* --- adoption ------------------------------------------------------------ */

/*
 * A kept machine is taken back from what persist() gave: the init's pid,
 * the machine's directory, and the plan, which gives the exec helper the
 * machine's env, workdir and no_new_privs again. The init is checked by
 * the pid its own socket names, connected to through the directory, the
 * pid then stood for by a pidfd; it gives what it held, then the frames
 * go on as before.
 */
static hull_status chroot_persist(hull_core *core, hull_machine *m, hull_buf *out,
                                  hull_error *error)
{
	char   head[8500];
	int    n;

	(void)core;
	/* The cgroup start_cgroup() made, where it made one, so that the core
	 * taking the machine back removes it when the machine ends. */
	n = m->cgroup[0] != '\0' ?
	    snprintf(head, sizeof head, "pid %ld\ndir %s\ncgroup %s\nplan\n", (long)m->pid, m->dir,
	             m->cgroup) :
	    snprintf(head, sizeof head, "pid %ld\ndir %s\nplan\n", (long)m->pid, m->dir);
	if (m->plan == NULL || n < 0 || (size_t)n >= sizeof head)
		return fail(error, HULL_ERR_INTERNAL, "the state does not fit");
	free(m->persisted);
	m->persisted = malloc((size_t)n + m->plan_length);
	if (m->persisted == NULL)
		return fail(error, HULL_ERR_INTERNAL, "out of memory");
	memcpy(m->persisted, head, (size_t)n);
	memcpy(m->persisted + n, m->plan, m->plan_length);
	out->data = (const uint8_t *)m->persisted;
	out->len  = (size_t)n + m->plan_length;
	return HULL_OK;
}

static hull_status chroot_adopt(hull_core *core, hull_buf state, hull_machine **out,
                                hull_error *error)
{
	static char        detail[300];
	const char        *text = (const char *)state.data;
	const char        *plan_at;
	hull_sexpr_doc     doc;
	hull_machine      *m;
	struct ucred       peer;
	socklen_t          length = sizeof peer;
	struct sockaddr_un at = { .sun_family = AF_UNIX };
	long               pid = 0;
	int                dir_fd;
	const char        *reason = NULL;
	char               dir[4096];

	plan_at = state.len > 0u ? memmem(text, state.len, "\nplan\n", 6u) : NULL;
	if (plan_at == NULL || sscanf(text, "pid %ld\ndir %4095[^\n]\n", &pid, dir) != 2 ||
	    pid <= 1 || dir[0] != '/')
		return fail(error, HULL_ERR_UNSUPPORTED, "the state is not this engine's");
	plan_at += 6;
	m = calloc(1u, sizeof *m);
	if (m == NULL)
		return fail(error, HULL_ERR_INTERNAL, "out of memory");
	m->core  = core;
	m->conn  = -1;
	m->input[0] = m->input[1] = -1;
	m->card = -1;
	m->usb_netlink = -1;
	m->pid   = (pid_t)pid;
	m->keep  = 1;
	for (unsigned i = 0u; i < MAX_SEGMENTS; i++)
		m->segment_fd[i] = -1;
	pthread_mutex_init(&m->lock, NULL);
	pthread_cond_init(&m->done_cond, NULL);
	m->plan_length = state.len - (size_t)(plan_at - text);
	m->plan = malloc(m->plan_length);
	if (m->plan == NULL ||
	    hull_sexpr_open(&doc, memcpy(m->plan, plan_at, m->plan_length), m->plan_length,
	                    HULL_SEXPR_CANONICAL, NULL) != HULL_SEXPR_OK ||
	    (reason = read_plan(m, &doc)) != NULL) {
		release(m);
		return fail(error, HULL_ERR_UNSUPPORTED, reason != NULL ? reason : "the plan is not one");
	}
	/* The pidfd first, then the socket's peer checked against it. */
	m->pidfd = (int)syscall(SYS_pidfd_open, m->pid, 0u);
	dir_fd = open(dir, O_PATH | O_DIRECTORY | O_CLOEXEC);
	snprintf(at.sun_path, sizeof at.sun_path, "/proc/self/fd/%d/init.sock", dir_fd);
	m->conn = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (m->pidfd < 0 || dir_fd < 0 || m->conn < 0 ||
	    connect(m->conn, (struct sockaddr *)&at, sizeof at) != 0 ||
	    getsockopt(m->conn, SOL_SOCKET, SO_PEERCRED, &peer, &length) != 0 ||
	    (long)peer.pid != pid) {
		snprintf(detail, sizeof detail, "its init is gone");
		if (dir_fd >= 0)
			close(dir_fd);
		release(m);
		return fail(error, HULL_ERR_GONE, detail);
	}
	close(dir_fd);
	snprintf(m->dir, sizeof m->dir, "%s", dir);
	/* Its cgroup, where it has one of hull's: only a hull-PID cgroup
	 * under cgroup2's mount, the machine's own init's, is taken. */
	{
		const char *line = memmem(text, (size_t)(plan_at - text), "\ncgroup ", 8u);
		char        cgroup[sizeof m->cgroup];
		char        own[32];
		struct stat st;

		snprintf(own, sizeof own, "/hull-%ld", pid);
		if (line != NULL && sscanf(line + 8, "%4199[^\n]", cgroup) == 1 &&
		    strncmp(cgroup, "/sys/fs/cgroup/", 15u) == 0 && strstr(cgroup, "/../") == NULL &&
		    strlen(cgroup) > strlen(own) &&
		    strcmp(cgroup + strlen(cgroup) - strlen(own), own) == 0 &&
		    stat(cgroup, &st) == 0 && S_ISDIR(st.st_mode))
			snprintf(m->cgroup, sizeof m->cgroup, "%s", cgroup);
	}
	m->adopted = 1;
	mark_adopted(m->dir, 1);
	if (pthread_create(&m->reader, NULL, read_workload, m) != 0) {
		mark_adopted(m->dir, 0);
		m->dir[0] = '\0';
		release(m);
		return fail(error, HULL_ERR_RUNTIME, "the reader thread could not start");
	}
	m->started = 1;
	*out = m;
	host->on_state(core, m, "running");
	return HULL_OK;
}

/* --- exec --------------------------------------------------------------- */

/*
 * A command in a running machine. A helper forked from the engine joins
 * the init's user, mount, UTS and PID namespaces -- it can, being single
 * threaded, which the process running the engine is not -- chroots
 * through the init's root, and forks the command, which is then a
 * process of the machine. The helper waits for it and reports its wait
 * status through a pipe, as the init does for the workload. The command
 * has PR_SET_PDEATHSIG, so killing the helper ends it: that is
 * stream_close(). A signal for the command goes to the helper, which
 * forwards it as the init does, so that only its parent, which reaps it,
 * ever signals the command's pid.
 *
 * With `(tty true)` the core opens a pseudo-terminal and the command's
 * stdin, stdout and stderr are its other end, its controlling terminal.
 * The terminal is the host's, passed in open: nothing is mounted in the
 * machine for it.
 */
struct hull_stream {
	hull_machine *machine;
	hull_core    *core;
	pid_t         helper;
	int           in;      /* the command's stdin, write end; -1 once ended */
	int           out;
	int           err;     /* -1 on a terminal, where it is the same as out */
	int           tty;     /* the terminal's master, else -1 */
	int           status;  /* the helper's status pipe */
	pthread_t     reader;
	pthread_mutex_t lock;
	int           reaped;  /* the helper's pid is no longer its own */
	int           writing; /* a stream_write() is using `in` */
	int           ending;  /* stream_eof() has been called */
	int           dialed;  /* a raw connection to the machine's sshd, no helper */
	int           workload; /* the workload's stdin alone: no helper, no reader */
};

static void *read_exec(void *arg)
{
	hull_stream  *st = arg;
	struct pollfd fds[2] = { { st->out, POLLIN, 0 }, { st->err, POLLIN, 0 } };
	uint8_t       buffer[4096];
	int           open_count = st->err < 0 ? 1 : 2;
	int           status = 0;
	int           seen;
	struct rusage spent;

	while (open_count > 0) {
		if (poll(fds, 2, -1) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		for (int i = 0; i < 2; i++) {
			ssize_t n;

			if (fds[i].fd < 0 || fds[i].revents == 0)
				continue;
			n = read(fds[i].fd, buffer, sizeof buffer);
			if (n > 0) {
				host->on_data(st->core, st, i + 1, buffer, (size_t)n);
			} else if (n == 0 || (errno != EINTR && errno != EAGAIN)) {
				/* A terminal's master reads EIO once nothing holds the
				 * other end: its end, as a pipe's is 0. resize() uses
				 * it under the lock. */
				pthread_mutex_lock(&st->lock);
				if (fds[i].fd == st->tty)
					st->tty = -1;
				close(fds[i].fd);
				pthread_mutex_unlock(&st->lock);
				fds[i].fd = -1;
				open_count--;
			}
		}
	}
	/* Waited for without reaping, then reaped under the lock: until it
	 * is, the pid is the helper's or its zombie's, and stream_close() may
	 * signal it; after, it may be anybody's. */
	{
		siginfo_t info;

		while (waitid(P_PID, (id_t)st->helper, &info, WEXITED | WNOWAIT) < 0 && errno == EINTR)
			;
	}
	pthread_mutex_lock(&st->lock);
	memset(&spent, 0, sizeof spent);
	wait4(st->helper, &status, 0, &spent);
	st->reaped = 1;
	pthread_mutex_unlock(&st->lock);
	/* The helper is outside the machine's pid namespace, so once it is
	 * gone, what it and the command it reaped spent is counted here. Its
	 * blocks are 512 bytes of storage io, as /proc's io counts them. */
	pthread_mutex_lock(&st->machine->lock);
	st->machine->spent.cpu += (unsigned long long)(spent.ru_utime.tv_sec + spent.ru_stime.tv_sec) *
	                          1000000ull +
	                          (unsigned long long)(spent.ru_utime.tv_usec + spent.ru_stime.tv_usec);
	st->machine->spent.io += (unsigned long long)(spent.ru_inblock + spent.ru_oublock) * 512u;
	pthread_mutex_unlock(&st->machine->lock);
	if (read(st->status, &seen, sizeof seen) == (ssize_t)sizeof seen)
		status = seen;
	close(st->status);
	if (WIFSIGNALED(status))
		host->on_exit(st->core, st->machine, st, -1, WTERMSIG(status));
	else
		host->on_exit(st->core, st->machine, st, WEXITSTATUS(status), 0);
	return NULL;
}

/* A dial's reader: the socket to the machine's sshd, relayed raw as the
 * stream's output until the far end closes, then the connection's own end,
 * which is the machine's close (0). No helper to reap. It does not close
 * the socket; stream_close does, after joining this thread. */
static void *read_dial(void *arg)
{
	hull_stream *st = arg;
	uint8_t      buffer[4096];

	for (;;) {
		ssize_t n = read(st->out, buffer, sizeof buffer);

		if (n > 0)
			host->on_data(st->core, st, 1, buffer, (size_t)n);
		else if (n == 0 || (errno != EINTR && errno != EAGAIN))
			break;
	}
	host->on_exit(st->core, st->machine, st, 0, 0);
	return NULL;
}

/* A connect not answered in two seconds is refused: 0, or why not. */
static int connect_within(int fd, const struct sockaddr_in *to)
{
	struct pollfd wait = { fd, POLLOUT, 0 };
	int           failed = 0;
	socklen_t     length = sizeof failed;

	if (connect(fd, (const struct sockaddr *)to, sizeof *to) == 0)
		return 0;
	if (errno != EINPROGRESS)
		return errno;
	if (poll(&wait, 1u, 2000) != 1)
		return ETIMEDOUT;
	if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &failed, &length) != 0)
		return errno;
	return failed;
}

/*
 * A connection to `port` on the machine's own loopback, made in its
 * network namespace: by a child, which joins the machine's user namespace
 * and then its network one -- which a thread of the core cannot, the core
 * having threads -- connects there, and hands the socket back. A socket
 * stays in the namespace it was made in, so the core reads and writes it
 * as any other. The fd, or -1 with why not in `failed`.
 */
static int dial_inside(const hull_machine *m, uint16_t port, int *failed)
{
	static const char *const kinds[] = { "user", "net" };
	static const int         flags[] = { CLONE_NEWUSER, CLONE_NEWNET };
	char                     path[64];
	char                     control[CMSG_SPACE(sizeof(int))];
	int                      ns[2];
	int                      pair[2];
	int                      fd = -1;
	int                      why = 0;
	pid_t                    child;
	struct iovec             part = { &why, sizeof why };
	struct msghdr            message = { 0 };
	struct cmsghdr          *header;

	for (unsigned i = 0u; i < 2u; i++) {
		snprintf(path, sizeof path, "/proc/%ld/ns/%s", (long)m->pid, kinds[i]);
		ns[i] = open(path, O_RDONLY | O_CLOEXEC);
	}
	if (ns[0] < 0 || ns[1] < 0 || socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0) {
		*failed = ns[0] < 0 || ns[1] < 0 ? ESRCH : errno;
		for (unsigned i = 0u; i < 2u; i++)
			if (ns[i] >= 0)
				close(ns[i]);
		return -1;
	}
	child = fork();
	if (child == 0) {
		struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(port),
		                          .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };

		close(pair[0]);
		for (unsigned i = 0u; i < 2u && why == 0; i++)
			if (setns(ns[i], flags[i]) != 0)
				why = errno;
		if (why == 0 &&
		    (fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)) < 0)
			why = errno;
		if (why == 0)
			why = connect_within(fd, &to);
		message.msg_iov    = &part;
		message.msg_iovlen = 1u;
		if (why == 0) {
			message.msg_control    = control;
			message.msg_controllen = sizeof control;
			header                 = CMSG_FIRSTHDR(&message);
			header->cmsg_level     = SOL_SOCKET;
			header->cmsg_type      = SCM_RIGHTS;
			header->cmsg_len       = CMSG_LEN(sizeof(int));
			memcpy(CMSG_DATA(header), &fd, sizeof fd);
		}
		_exit(sendmsg(pair[1], &message, 0) < 0);
	}
	close(ns[0]);
	close(ns[1]);
	close(pair[1]);
	if (child < 0) {
		*failed = errno;
		close(pair[0]);
		return -1;
	}
	message.msg_iov        = &part;
	message.msg_iovlen     = 1u;
	message.msg_control    = control;
	message.msg_controllen = sizeof control;
	why = EIO;
	if (recvmsg(pair[0], &message, MSG_CMSG_CLOEXEC) == (ssize_t)sizeof why && why == 0 &&
	    (header = CMSG_FIRSTHDR(&message)) != NULL && header->cmsg_type == SCM_RIGHTS)
		memcpy(&fd, CMSG_DATA(header), sizeof fd);
	else if (why == 0)
		why = EIO;
	close(pair[0]);
	waitpid(child, NULL, 0);
	*failed = why;
	return why == 0 ? fd : -1;
}

/*
 * One of the machine's ports, declared or not, as a stream. The sshd
 * (ssh true) gave it, for `hull proxy-ssh` and `hull ssh` (section 8.1),
 * bound the machine's own 127.107 address on HULL_SSH_PORT (run_init), so
 * port 22 is a plain connect to that on the host loopback. Any other port
 * is the machine's own loopback: in its network namespace where it has
 * one, the host's under (network host), whose ports are the machine's.
 */
static hull_status chroot_dial(hull_core *core, hull_machine *m, uint16_t port,
                               hull_stream **out, hull_error *error)
{
	struct sockaddr_in to;
	hull_stream       *st;
	int                fd;
	int                failed = 0;
	int                done;

	pthread_mutex_lock(&m->lock);
	done = m->done;
	pthread_mutex_unlock(&m->lock);
	if (!m->started || done)
		return fail(error, HULL_ERR_GONE, "the machine is not running");
	memset(&to, 0, sizeof to);
	to.sin_family = AF_INET;
	if (port == 22u && m->ssh) {
		to.sin_port = htons(HULL_SSH_PORT);
		if (inet_pton(AF_INET, m->address_text, &to.sin_addr) != 1)
			return fail(error, HULL_ERR_GONE, "the machine has no address to dial");
	} else {
		to.sin_port        = htons(port);
		to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	}
	if ((m->no_network || m->nat || m->bridge) && !(port == 22u && m->ssh)) {
		fd = dial_inside(m, port, &failed);
	} else {
		fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
		if (fd < 0)
			return fail(error, HULL_ERR_INTERNAL, "no socket to dial with");
		if ((failed = connect_within(fd, &to)) != 0) {
			close(fd);
			fd = -1;
		}
	}
	if (fd < 0) {
		snprintf(m->detail, sizeof m->detail, "port %u: %s", (unsigned)port, strerror(failed));
		return fail(error, HULL_ERR_RUNTIME, m->detail);
	}
	if (fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK) != 0 ||
	    (st = calloc(1u, sizeof *st)) == NULL) {
		close(fd);
		return fail(error, HULL_ERR_INTERNAL, "out of memory");
	}
	st->machine = m;
	st->core    = core;
	st->helper  = -1;
	st->status  = -1;
	st->tty     = -1;
	st->out     = fd;
	st->in      = dup(fd);
	st->dialed  = 1;
	pthread_mutex_init(&st->lock, NULL);
	if (st->in < 0 || pthread_create(&st->reader, NULL, read_dial, st) != 0) {
		if (st->in >= 0)
			close(st->in);
		pthread_mutex_destroy(&st->lock);
		close(fd);
		free(st);
		return fail(error, HULL_ERR_INTERNAL, "the reader thread could not start");
	}
	*out = st;
	return HULL_OK;
}

/* hull_tree_tar_fs's sink for an exec of (tree true): stdout, whole. */
static int tree_out(void *context, const uint8_t *data, size_t n)
{
	(void)context;
	while (n > 0u) {
		ssize_t wrote = write(1, data, n);

		if (wrote < 0 && errno == EINTR)
			continue;
		if (wrote <= 0)
			return -1;
		data += wrote;
		n -= (size_t)wrote;
	}
	return 0;
}

/* The helper: into the machine, then the command. */
static void run_helper(const hull_machine *m, char *const *argv, const int *ns, int root,
                       int in, int out, int err, int tty, int report, int status_pipe)
{
	static const int kinds[] = { CLONE_NEWUSER, CLONE_NEWNS, CLONE_NEWUTS, CLONE_NEWPID,
	                             CLONE_NEWNET };
	sigset_t         held, was;
	int              status = 0;
	pid_t            command;
	int              keep[12] = { ns[0], ns[1], ns[2], ns[3], ns[4], root, in, out, err, report,
	                              status_pipe, -1 };

	/* Held from the start: a signal before the command exists is
	 * forwarded once it does, rather than ending the helper. */
	hold_back(&held, &was);
	close_others(keep, 11u);
	/* The net namespace only where the machine has its own: the host's is
	 * not this user namespace's to join. */
	for (unsigned i = 0u; i < 5u; i++)
		if (ns[i] >= 0 && setns(ns[i], kinds[i]) != 0)
			child_fail(report, "joining the machine");
	if (fchdir(root) != 0 || chroot(".") != 0 || chdir(m->workdir) != 0)
		child_fail(report, "the machine's root");
	command = fork();
	if (command < 0)
		child_fail(report, "fork");
	if (command == 0) {
		sigprocmask(SIG_SETMASK, &was, NULL);
		if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0L, 0L, 0L) != 0 || dup2(in, 0) < 0 ||
		    dup2(out, 1) < 0 || dup2(err, 2) < 0 || setsid() < 0)
			child_fail(report, "the command's stdio");
		if (tty && ioctl(0, TIOCSCTTY, 0) != 0)
			child_fail(report, "the command's terminal");
		if (m->no_new_privs && prctl(PR_SET_NO_NEW_PRIVS, 1L, 0L, 0L, 0L) != 0)
			child_fail(report, "no_new_privs");
		/* (tree true): no command, but the machine's root as a tar on
		 * stdout, as it is now, by the writer (export PATH) uses, so a
		 * running machine is committed as it would be at its end. */
		if (argv[0] == NULL) {
			char detail[600];
			int  failed;

			close(report);
			failed = chdir("/") != 0 ||
			         hull_tree_tar_fs("/", 1, tree_out, NULL, detail, sizeof detail) != 0;
			if (failed)
				dprintf(2, "hull: the machine's tree: %s\n", detail);
			_exit(failed ? 1 : 0);
		}
		hull_access_execute(argv, as_user(m, report));
		child_fail(report, argv[0]);
	}
	close(report);
	for (;;) {
		pid_t ended = waitpid(command, &status, WNOHANG);
		int   signal;

		if (ended == command || (ended < 0 && errno != EINTR))
			break;
		signal = sigwaitinfo(&held, NULL);
		if (signal > 0 && signal != SIGCHLD)
			kill(command, signal);
	}
	if (write(status_pipe, &status, sizeof status) != (ssize_t)sizeof status)
		_exit(126);
	_exit(0);
}

/*
 * A pseudo-terminal for an exec, of the size it asked for: `in` and `out`
 * get the master, twice, so that ending the input does not hang the
 * terminal up; all three child ends are the one other end. Returns 1, or
 * 0 with nothing left open.
 */
static int open_terminal(const struct winsize *size, int *in, int *out, int *err)
{
	char           name[64];
	int            master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
	int            other  = -1;
	int            copy   = -1;

	if (master < 0)
		return 0;
	if (grantpt(master) != 0 || unlockpt(master) != 0 ||
	    ptsname_r(master, name, sizeof name) != 0 ||
	    (other = open(name, O_RDWR | O_NOCTTY | O_CLOEXEC)) < 0 ||
	    ioctl(master, TIOCSWINSZ, size) != 0 ||
	    (copy = fcntl(master, F_DUPFD_CLOEXEC, 0)) < 0) {
		if (other >= 0)
			close(other);
		close(master);
		return 0;
	}
	in[0]  = other;
	in[1]  = copy;
	out[0] = master;
	out[1] = other;
	err[0] = -1;
	err[1] = other;
	return 1;
}

/* The words of `(exec (argv ...) ...)`, NULL-terminated, into `argv`,
 * and the terminal it asks for: its size, or 0 columns for none. */
static int read_argv(hull_buf spec, char **argv, struct winsize *size)
{
	hull_sexpr_doc  doc;
	hull_sexpr_form message;
	hull_sexpr_form entry;
	hull_sexpr_form word;
	unsigned        n = 0u;
	int             more;

	if (hull_sexpr_open(&doc, spec.data, spec.len, HULL_SEXPR_CANONICAL, NULL) != HULL_SEXPR_OK ||
	    !hull_sexpr_first(&doc, &message) || !hull_access_find(&doc, &message, "argv", &entry))
		return 0;
	{
		int cols = 0;
		int rows = 0;

		hull_access_terminal(&doc, &message, &cols, &rows);
		size->ws_col = (unsigned short)cols;
		size->ws_row = (unsigned short)rows;
	}
	hull_sexpr_child(&doc, &entry, &word);
	for (more = hull_sexpr_next(&doc, &word, &word); more && n < MAX_ARGS;
	     more = hull_sexpr_next(&doc, &word, &word))
		if ((argv[n++] = hull_access_text(&doc, &word)) == NULL)
			return 0;
	argv[n] = NULL;
	return n != 0u && !more;
}

/* Whether an exec is `(tree true)`: no command, the machine's root as a
 * tar on its stdout, for `hull commit` of a running machine. */
static int exec_tree(hull_buf spec)
{
	hull_sexpr_doc  doc;
	hull_sexpr_form message;

	return hull_sexpr_open(&doc, spec.data, spec.len, HULL_SEXPR_CANONICAL, NULL) ==
	               HULL_SEXPR_OK && hull_sexpr_first(&doc, &message) &&
	       hull_access_true(&doc, &message, "tree");
}

static void free_argv(char **argv)
{
	for (unsigned i = 0u; argv[i] != NULL; i++)
		free(argv[i]);
}

static hull_status chroot_exec(hull_core *core, hull_machine *m, hull_buf spec,
                               hull_stream **out, hull_error *error)
{
	static const char *const kinds[] = { "user", "mnt", "uts", "pid", "net" };
	char        *argv[MAX_ARGS + 1u] = { NULL };
	char         path[64];
	int          ns[5] = { -1, -1, -1, -1, -1 };
	int          root;
	int          in[2] = { -1, -1 }, o[2] = { -1, -1 }, e[2] = { -1, -1 };
	int          report[2], status[2];
	struct winsize size = { 0 };
	int          tty;
	int          opened;
	hull_stream *st;
	ssize_t      n;
	int          done;

	pthread_mutex_lock(&m->lock);
	done = m->done;
	pthread_mutex_unlock(&m->lock);
	if (!m->started || done)
		return fail(error, HULL_ERR_GONE, "the machine is not running");
	if (!read_argv(spec, argv, &size) && !(argv[0] == NULL && exec_tree(spec))) {
		free_argv(argv);
		return fail(error, HULL_ERR_UNSUPPORTED, "an exec names a command");
	}
	tty = size.ws_col != 0u;
	for (unsigned i = 0u; i < (m->no_network || m->nat || m->bridge ? 5u : 4u); i++) {
		snprintf(path, sizeof path, "/proc/%ld/ns/%s", (long)m->pid, kinds[i]);
		ns[i] = open(path, O_RDONLY | O_CLOEXEC);
	}
	snprintf(path, sizeof path, "/proc/%ld/root", (long)m->pid);
	root = open(path, O_PATH | O_DIRECTORY | O_CLOEXEC);
	st = calloc(1u, sizeof *st);
	opened = tty ? open_terminal(&size, in, o, e) : pipe2(in, O_CLOEXEC) == 0 &&
	         pipe2(o, O_CLOEXEC) == 0 && pipe2(e, O_CLOEXEC) == 0;
	if (ns[0] < 0 || ns[1] < 0 || ns[2] < 0 || ns[3] < 0 || ((m->no_network || m->nat || m->bridge) && ns[4] < 0) ||
	    root < 0 || st == NULL ||
	    !opened || pipe2(report, O_CLOEXEC) != 0 || pipe2(status, O_CLOEXEC) != 0) {
		const int ends[] = { ns[0], ns[1], ns[2], ns[3], ns[4], root, in[0], in[1], o[0],
		                     o[1], e[0], e[1] };

		/* On a terminal one descriptor stands in three places. */
		for (unsigned i = 0u; i < sizeof ends / sizeof ends[0]; i++) {
			int seen = 0;

			for (unsigned j = 0u; j < i; j++)
				seen |= ends[j] == ends[i];
			if (ends[i] >= 0 && !seen)
				close(ends[i]);
		}
		free(st);
		free_argv(argv);
		return fail(error, HULL_ERR_RUNTIME, tty ? "no terminal could be opened" :
		            "the machine's namespaces cannot be opened");
	}
	st->machine = m;
	st->core    = core;
	pthread_mutex_init(&st->lock, NULL);
	st->helper  = fork();
	if (st->helper == 0) {
		close(report[0]);
		close(status[0]);
		run_helper(m, argv, ns, root, in[0], o[1], e[1], tty, report[1], status[1]);
	}
	for (unsigned i = 0u; i < 5u; i++)
		if (ns[i] >= 0)
			close(ns[i]);
	close(root);
	/* On a terminal the three are the one other end, closed once. */
	close(in[0]);
	if (!tty) {
		close(o[1]);
		close(e[1]);
	}
	close(report[1]);
	close(status[1]);
	free_argv(argv);
	st->in     = in[1];
	/* Never blocking, so that stream_eof() can end a write. On a
	 * terminal it is the master's description, which the reader then
	 * finds not blocking either. */
	fcntl(st->in, F_SETFL, fcntl(st->in, F_GETFL) | O_NONBLOCK);
	st->out    = o[0];
	st->err    = tty ? -1 : e[0];
	st->tty    = tty ? o[0] : -1;
	st->status = status[0];
	n = st->helper < 0 ? -1 : read(report[0], m->detail, sizeof m->detail - 1u);
	close(report[0]);
	if (n != 0) {
		if (n > 0)
			m->detail[n] = '\0';
		else
			snprintf(m->detail, sizeof m->detail, "the helper could not start");
		if (st->helper > 0)
			waitpid(st->helper, NULL, 0);
		close(st->in);
		close(st->out);
		if (st->err >= 0)
			close(st->err);
		close(st->status);
		free(st);
		return fail(error, HULL_ERR_RUNTIME, m->detail);
	}
	if (pthread_create(&st->reader, NULL, read_exec, st) != 0) {
		kill(st->helper, SIGKILL);
		waitpid(st->helper, NULL, 0);
		close(st->in);
		close(st->out);
		if (st->err >= 0)
			close(st->err);
		close(st->status);
		free(st);
		return fail(error, HULL_ERR_INTERNAL, "the reader thread could not start");
	}
	*out = st;
	return HULL_OK;
}

/* stdin, written whole however long the command takes to read it, on
 * a thread of the caller's own. The descriptor does not block, so the
 * wait is a poll that stream_eof() can end: it marks the input ending,
 * and the write gives up within a tenth of a second. The descriptor is
 * closed by whichever of the two is last, so that no write is ever made
 * to a number reused for something else. */
static hull_status chroot_stream_write(hull_core *core, hull_stream *st, const uint8_t *data,
                                       size_t length, hull_error *error)
{
	hull_status status = HULL_OK;
	int         fd;

	(void)core;
	pthread_mutex_lock(&st->lock);
	fd = st->ending ? -1 : st->in;
	st->writing = fd >= 0;
	pthread_mutex_unlock(&st->lock);
	if (fd < 0)
		return fail(error, HULL_ERR_GONE, "the command's input has closed");
	while (length > 0u) {
		struct pollfd ready = { fd, POLLOUT, 0 };
		ssize_t       n;
		int           ending;

		pthread_mutex_lock(&st->lock);
		ending = st->ending;
		pthread_mutex_unlock(&st->lock);
		if (ending) {
			status = fail(error, HULL_ERR_GONE, "the command's input has closed");
			break;
		}
		n = write(fd, data, length);
		if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
			poll(&ready, 1, 100);
			continue;
		}
		if (n <= 0) {
			status = fail(error, HULL_ERR_GONE, "the command's input has closed");
			break;
		}
		data += n;
		length -= (size_t)n;
	}
	pthread_mutex_lock(&st->lock);
	st->writing = 0;
	if (st->ending && st->in >= 0) {
		close(st->in);
		st->in = -1;
	}
	pthread_mutex_unlock(&st->lock);
	return status;
}

/* The end of stdin. May be called while a write is under way on another
 * thread, which then gives up; the descriptor is that write's to close. */
static hull_status chroot_stream_eof(hull_core *core, hull_stream *st, hull_error *error)
{
	(void)core;
	(void)error;
	pthread_mutex_lock(&st->lock);
	st->ending = 1;
	if (!st->writing && st->in >= 0) {
		close(st->in);
		st->in = -1;
	}
	pthread_mutex_unlock(&st->lock);
	return HULL_OK;
}

static hull_status chroot_workload_input(hull_core *core, hull_machine *m, hull_stream **out,
                                         hull_error *error)
{
	hull_stream *st;

	if (m->input[1] < 0)
		return fail(error, HULL_ERR_UNSUPPORTED, "the machine has no (stdin true)");
	if ((st = calloc(1u, sizeof *st)) == NULL)
		return fail(error, HULL_ERR_INTERNAL, "out of memory");
	st->machine  = m;
	st->core     = core;
	st->in       = m->input[1];
	st->out      = st->err = st->tty = st->status = -1;
	st->workload = 1;
	m->input[1]  = -1;
	pthread_mutex_init(&st->lock, NULL);
	*out = st;
	return HULL_OK;
}

static hull_status chroot_resize(hull_core *core, hull_stream *st, int rows, int cols,
                                 hull_error *error)
{
	struct winsize size = { .ws_row = (unsigned short)rows, .ws_col = (unsigned short)cols };
	int            done;

	(void)core;
	if (st == NULL)
		return fail(error, HULL_ERR_UNSUPPORTED, "a machine's workload has no terminal");
	pthread_mutex_lock(&st->lock);
	done = st->tty < 0 || ioctl(st->tty, TIOCSWINSZ, &size) != 0;
	pthread_mutex_unlock(&st->lock);
	if (done)
		return fail(error, HULL_ERR_UNSUPPORTED, "the command has no terminal");
	return HULL_OK;
}

/* A signal for the workload goes to the init, and for a command to its
 * helper: each forwards it, and is the one that reaps what it signals. */
static hull_status chroot_signal(hull_core *core, hull_machine *m, hull_stream *st, int signum,
                                 hull_error *error)
{
	(void)core;
	(void)error;
	if (st == NULL) {
		signal_init(m, signum);
		return HULL_OK;
	}
	pthread_mutex_lock(&st->lock);
	if (st->dialed && st->out >= 0) {
		/* A connection has no process: any signal resets it, as on
		 * docker. Its helper is -1, and kill(-1) is every process the
		 * user has -- which a signal here once was, `hull proxy-ssh`
		 * forwarding the SIGHUP ssh ends its ProxyCommand with. */
		struct linger now = { 1, 0 };

		setsockopt(st->out, SOL_SOCKET, SO_LINGER, &now, sizeof now);
		shutdown(st->out, SHUT_RDWR);
	} else if (!st->reaped && st->helper > 0) {
		kill(st->helper, signum);
	}
	pthread_mutex_unlock(&st->lock);
	return HULL_OK;
}

/* Whether process `pid` is stopped: `T` in /proc/PID/stat, after its name,
 * which is in parentheses and may hold either. */
static int stopped(long pid)
{
	char  path[64];
	char  text[512];
	char *close;
	FILE *f;
	size_t n;

	snprintf(path, sizeof path, "/proc/%ld/stat", pid);
	if ((f = fopen(path, "r")) == NULL)
		return 1;
	n = fread(text, 1u, sizeof text - 1u, f);
	fclose(f);
	text[n] = '\0';
	close = strrchr(text, ')');
	return close == NULL || close[1] == '\0' || close[2] == 'T' || close[2] == 't';
}

/* SIGSTOP or SIGCONT to every process in `pid`'s pid namespace: the
 * count still running after the sweep, for SIGSTOP, else 0; or -1 where
 * the namespace cannot be read. */
static int signal_namespace(pid_t pid, int signum)
{
	struct stat    own;
	struct dirent *entry;
	DIR           *proc;
	char           path[64];
	int            running = 0;

	snprintf(path, sizeof path, "/proc/%ld/ns/pid", (long)pid);
	if (stat(path, &own) != 0 || (proc = opendir("/proc")) == NULL)
		return -1;
	while ((entry = readdir(proc)) != NULL) {
		struct stat other;
		char       *end;
		long        n = strtol(entry->d_name, &end, 10);

		if (*end != '\0' || n <= 0)
			continue;
		snprintf(path, sizeof path, "/proc/%ld/ns/pid", n);
		if (stat(path, &other) != 0 || other.st_ino != own.st_ino || other.st_dev != own.st_dev)
			continue;
		if (signum == SIGSTOP && stopped(n))
			continue;
		kill((pid_t)n, signum);
		running += signum == SIGSTOP;
	}
	closedir(proc);
	return running;
}

/* Every process of the machine stopped, or let go on. A process forked
 * as the sweep ran is missed by it, so the sweep is made again until one
 * finds every process stopped already, a second at most. */
static hull_status chroot_pause(hull_core *core, hull_machine *m, int paused, hull_error *error)
{
	int left = -1;

	(void)core;
	pthread_mutex_lock(&m->lock);
	if (!m->started || m->done) {
		pthread_mutex_unlock(&m->lock);
		return fail(error, HULL_ERR_GONE, "the machine is not running");
	}
	if (!paused) {
		left = signal_namespace(m->pid, SIGCONT);
	} else {
		for (int sweep = 0; sweep < 100; sweep++) {
			struct timespec pause = { 0, 10000000L };

			if ((left = signal_namespace(m->pid, SIGSTOP)) <= 0)
				break;
			nanosleep(&pause, NULL);
		}
	}
	pthread_mutex_unlock(&m->lock);
	if (left < 0)
		return fail(error, HULL_ERR_GONE, "the machine's processes cannot be read");
	return left == 0 ? HULL_OK : fail(error, HULL_ERR_RUNTIME, "the machine's processes would not stop");
}

/* Ends the command, if it has not ended, and frees the stream; on_exit
 * has been or is then reported. */
/* What the host spends on the machine: every process in its pid
 * namespace, and the execs that have ended. Read under the lock, so that
 * the init's pid is still the init's. */
static hull_status chroot_stats(hull_core *core, hull_machine *m, hull_buf *out,
                                hull_error *error)
{
	hull_usage usage;
	int        read_all;

	(void)core;
	pthread_mutex_lock(&m->lock);
	usage = m->spent;
	read_all = m->started && !m->done && hull_usage_namespace(m->pid, &usage);
	/* Its scratch, one tmpfs, so any of its places tells of all. */
	if (read_all && m->scratch_count > 0u) {
		struct statfs fs;
		char          place[4400];

		snprintf(place, sizeof place, "/proc/%ld/root%s", (long)m->pid, m->scratch[0]);
		if (statfs(place, &fs) == 0 && fs.f_type == TMPFS_MAGIC) {
			usage.disk_of = (unsigned long long)fs.f_blocks * (unsigned long long)fs.f_bsize;
			usage.disk    = (unsigned long long)(fs.f_blocks - fs.f_bfree) * (unsigned long long)fs.f_bsize;
		}
	}
	pthread_mutex_unlock(&m->lock);
	if (!read_all)
		return fail(error, HULL_ERR_GONE, "the machine is not running");
	out->data = m->stats;
	out->len = hull_usage_encode(&usage, m->stats, sizeof m->stats);
	return out->len == 0u ? fail(error, HULL_ERR_INTERNAL, "stats do not fit") : HULL_OK;
}

static hull_status chroot_stream_close(hull_core *core, hull_stream *st, hull_error *error)
{
	chroot_stream_eof(core, st, error);
	if (st->workload) {
		pthread_mutex_destroy(&st->lock);
		free(st);
		return HULL_OK;
	}
	pthread_mutex_lock(&st->lock);
	if (st->dialed) {
		/* No helper to signal; wake read_dial, which is reading the socket,
		 * by shutting it. It leaves the fd for this to close after the join. */
		if (st->out >= 0)
			shutdown(st->out, SHUT_RDWR);
	} else if (!st->reaped) {
		kill(st->helper, SIGKILL);
	}
	pthread_mutex_unlock(&st->lock);
	pthread_join(st->reader, NULL);
	if (st->dialed && st->out >= 0)
		close(st->out);
	pthread_mutex_destroy(&st->lock);
	free(st);
	return HULL_OK;
}

/* --- the declaration ----------------------------------------------------- */

#define ARCH_NOTE "translated by the host's qemu-user, registered through binfmt_misc in the " \
                  "machine's own user namespace; the kernel is the host's, which answers " \
                  "its system calls"

static const hull_cap_entry entries[] = {
	/* The dir itself, bound onto itself and chrooted into; or beneath an
	 * overlayfs in the machine's mount namespace, whose upper layer is a
	 * tmpfs rather than section 3.7's upper/ on the host. */
	/* A stored tree reaches the plan as a dir; an image ref reaches it
	 * only where the store has none of that name. */
	{ "source.ref.overlay",     HULL_SUP_REJECTED,
	  "an image runs from the store, and this one is not in it: `hull pull` it first", NULL },
	{ "source.dir.direct",      HULL_SUP_NATIVE,   NULL, NULL },
	{ "source.dir.overlay",     HULL_SUP_EMULATED,
	  "an overlayfs in the machine's mount namespace; writes are held in memory and go with it",
	  NULL },
	{ "source.composefs.overlay", HULL_SUP_EMULATED,
	  "a stored tree served read-only by FUSE from its manifest and the store's objects, no "
	  "tree copied, under an overlayfs whose writes are held in memory", NULL },
	{ "source.pack.overlay",    HULL_SUP_EMULATED,
	  "a pack served read-only by FUSE from the pack itself, nothing read into the store, each "
	  "file decompressed into memory as it is opened and held to its digest, under an overlayfs "
	  "whose writes are held in memory", NULL },
	{ "projection.bind",        HULL_SUP_NATIVE,   NULL, NULL },
	{ "writeback.none",         HULL_SUP_NATIVE,   NULL, NULL },
	{ "command",                HULL_SUP_NATIVE,   NULL, NULL },
	{ "workdir",                HULL_SUP_NATIVE,   NULL, NULL },
	{ "user",                   HULL_SUP_NATIVE,   NULL, NULL },
	{ "stop_signal",            HULL_SUP_NATIVE,   NULL, NULL },
	{ "stdin",                  HULL_SUP_NATIVE,   NULL, NULL },
	{ "stop_grace",             HULL_SUP_NATIVE,   NULL, NULL },
	{ "shm_size",               HULL_SUP_NATIVE,   NULL, NULL },
	{ "hosts",                  HULL_SUP_NATIVE,   NULL, NULL },
	{ "dns",                    HULL_SUP_NATIVE,   NULL, NULL },
	{ "sysctls",                HULL_SUP_EMULATED, "a user namespace holds net.* alone, in a network namespace of the machine's own", NULL },
	{ "ulimits",                HULL_SUP_NATIVE,   NULL, NULL },
	{ "tmpfs",                  HULL_SUP_NATIVE,   NULL, NULL },
	{ "env",                    HULL_SUP_NATIVE,   "the environment is what env names, and docker's default PATH where it names none",
	  NULL },
	{ "hostname",               HULL_SUP_NATIVE,   NULL, NULL },
	{ "volumes",                HULL_SUP_NATIVE,
	  "a guest path that is not there is made above an overlay, and refused in a dir used "
	  "in place", NULL },
	{ "volumes.layers",         HULL_SUP_NATIVE,
	  "an overlay mounted at the guest path, staged in the machine's namespace", NULL },
	{ "volumes.block",          HULL_SUP_REJECTED,
	  "mounting an image is the host kernel's and needs root; --backend vm mounts it in "
	  "the guest's, as the user", NULL },
	{ "secrets",                HULL_SUP_NATIVE,
	  "on a tmpfs the machine mounts at /run, which the dir must have; one exposed is "
	  "in the env of the workload and of every exec", NULL },
	{ "security.readonly_root", HULL_SUP_NATIVE,   NULL, NULL },
	{ "security.no_new_privs",  HULL_SUP_NATIVE,   NULL, NULL },
	{ "security.verity",        HULL_SUP_NATIVE,
	  "each file of a stored tree checked as it is read by hull's FUSE server, against a "
	  "tree of block hashes made at its open and held to the sha256 its manifest names it by",
	  NULL },
	{ "on_disconnect.stop",     HULL_SUP_NATIVE,   NULL, NULL },
	{ "on_disconnect.keep",     HULL_SUP_NATIVE,
	  "kept, and taken back by a core that comes after one that went; its init holds "
	  "the workload's last 256 KiB meanwhile", NULL },
	{ "ports",                  HULL_SUP_NATIVE,
	  "forwarded by pasta from the machine's 127.107 address into its own network; refused "
	  "with (network host) or (network none)", NULL },
	{ "network.host",           HULL_SUP_NATIVE,
	  "the host's own network, asked for: no key is a network of the machine's own, pasta's "
	  "NAT out", NULL },
	{ "network.bridge",         HULL_SUP_REJECTED,
	  "a veth on hull's own bridge, hull0, NATed out, its ports forwarded by pasta from its "
	  "127.107 address, or on the host bridge (bridge NAME) names: root's to put there, hull "
	  "run as root, or root mode's hull-root", "root" },
	{ "bridge",                 HULL_SUP_NATIVE,
	  "the host bridge (network bridge) joins, there already; the machine addresses itself",
	  NULL },
	{ "network.nat",            HULL_SUP_NATIVE,
	  "a network namespace of the machine's own, pasta's NAT out, as no network key gives",
	  NULL },
	{ "network.none",           HULL_SUP_NATIVE,
	  "a network namespace of the machine's own, with lo alone", NULL },
	{ "devices.usb",            HULL_SUP_NATIVE,
	  "its usbfs node, found by sysfs at start and bound into /dev", NULL },
	{ "devices.serial",         HULL_SUP_NATIVE,   "the host's node, bound into /dev", NULL },
	{ "devices.parallel",       HULL_SUP_NATIVE,   "the host's node, bound into /dev", NULL },
	{ "devices.node",           HULL_SUP_NATIVE,   "the host's node, bound into /dev", NULL },
	{ "devices.pci",            HULL_SUP_NATIVE,
	  "its VFIO group's node and /dev/vfio/vfio bound in, for a driver in user space", NULL },
	{ "devices.root",           HULL_SUP_REJECTED,
	  "a device the user may not open: hull run as root, or root mode's hull-root, which "
	  "makes it again as the user's node, bound in at the host's path", "root" },
	{ "cpus",                   HULL_SUP_NATIVE,
	  "a systemd scope's CPUQuota, N CPUs' time a second, or a delegated cgroup's cpu.max", NULL },
	{ "memory",                 HULL_SUP_NATIVE,
	  "a ceiling, a systemd scope's MemoryMax, or a delegated cgroup's memory.max", NULL },
	{ "processes",              HULL_SUP_NATIVE,
	  "a systemd scope's TasksMax, or a delegated cgroup's pids.max", NULL },
	{ "graphics_card",          HULL_SUP_NATIVE,
	  "the card's nodes, NVIDIA's and the DRM's, in the machine's /dev; its memory leased by dirigent "
	  "to the machine's init before the command starts, the command waiting its turn", NULL },
	{ "cpu_weight",             HULL_SUP_NATIVE,
	  "a systemd scope's CPUWeight, or a delegated cgroup's cpu.weight", NULL },
	{ "guaranteed.memory",      HULL_SUP_NATIVE,
	  "memory.min of a cgroup of hull's own, within the memory=SIZE /etc/hull/users gives the user",
	  NULL },
	{ "guaranteed.cpus",        HULL_SUP_REJECTED,
	  "a cpuset partition, CPUs no other process has, within the cpus=N /etc/hull/users gives the "
	  "user: root's to make, hull run as root, or root mode's hull-root", "root" },
	{ "needs",                  HULL_SUP_NATIVE,
	  "looked for on the host before the run takes its place in a pool", NULL },
	{ "scratch",                HULL_SUP_NATIVE,
	  "one tmpfs, a directory of it bound at each place, its size theirs together", NULL },
	{ "ssh",                    HULL_SUP_NATIVE,
	  "the image's own sshd, or where it has none the dropbear `hull sshd fetch` keeps, "
	  "supervised at a high port on the machine's 127.107 address, bound there on the host "
	  "network and forwarded there by pasta under NAT; refused with (network none) and at "
	  "start where there is neither", NULL },
	{ "ssh.dropbear",           HULL_SUP_NATIVE,
	  "the dropbear `hull sshd fetch` keeps, whatever sshd the image has", NULL },
	{ "segments",               HULL_SUP_NATIVE,
	  "a tap each in the machine's own network namespace, relayed to the core's switch: eth1 "
	  "on after pasta's eth0 under NAT, eth0 on with (network none); refused with (network "
	  "host)", NULL },
	{ "impair",                 HULL_SUP_NATIVE,
	  "in the core's switch, each way of the machine's port on a segment, in netem's terms", NULL },
	{ "tamper",                 HULL_SUP_NATIVE,
	  "in the core's switch, a targeted fault on each way of the machine's port on a segment", NULL },
	{ "export",                 HULL_SUP_NATIVE,
	  "a tar of the overlay's tree when the workload ends, owners as the machine saw them",
	  NULL },
	{ "layers",                 HULL_SUP_NATIVE,
	  "read-only, in the machine's overlay, each above the last", NULL },
	{ "upper",                  HULL_SUP_NATIVE,
	  "the overlay's writes kept in the directory, one uid, its work directory hidden beside it",
	  NULL },
	{ "owners",                 HULL_SUP_NATIVE,
	  "given in the overlay before the workload, where many uids are mapped", NULL },
	/* A foreign arch, its programs translated on the host's kernel. */
	{ "arch.amd64",             HULL_SUP_EMULATED, ARCH_NOTE, NULL },
	{ "arch.arm64",             HULL_SUP_EMULATED, ARCH_NOTE, NULL },
	{ "arch.arm",               HULL_SUP_EMULATED, ARCH_NOTE, NULL },
	{ "arch.riscv64",           HULL_SUP_EMULATED, ARCH_NOTE, NULL },
	{ "arch.ppc64le",           HULL_SUP_EMULATED, ARCH_NOTE, NULL },
	{ "arch.s390x",             HULL_SUP_EMULATED, ARCH_NOTE, NULL },
	{ "init",                   HULL_SUP_NATIVE,
	  "the image's init is PID 1, the engine's a child of it, and its poweroff ends the machine",
	  NULL },
	{ NULL,                     HULL_SUP_NATIVE,   NULL, NULL },
};

static const char *const classes[] = { "ns", NULL };

static const hull_capabilities caps = {
	.struct_size    = sizeof (hull_capabilities),
	.engine_name    = "chroot",
	.engine_version = "0",
	.classes        = classes,
	.entries        = entries,
	.migration      = HULL_MIG_PINNED,  /* "practically: don't" (H.3) */
};

static const hull_engine_ops ops = {
	.struct_size = sizeof (hull_engine_ops),
	.create      = chroot_create,
	.start       = chroot_start,
	.stop        = chroot_stop,
	.destroy     = chroot_destroy,
	.adopt        = chroot_adopt,
	.persist      = chroot_persist,
	.exec         = chroot_exec,
	.stream_write = chroot_stream_write,
	.stream_eof   = chroot_stream_eof,
	.stream_close = chroot_stream_close,
	.resize       = chroot_resize,
	.signal       = chroot_signal,
	.stats        = chroot_stats,
	.pause        = chroot_pause,
	.dial         = chroot_dial,
	.workload_input = chroot_workload_input,
};

static const hull_engine engine = {
	.struct_size = sizeof (hull_engine),
	.abi_major   = HULL_ABI_MAJOR,
	.abi_minor   = HULL_ABI_MINOR,
	.caps        = &caps,
	.ops         = &ops,
};

const hull_engine *hull_engine_chroot(const hull_host_ops *host_ops)
{
	host = host_ops;
	return &engine;
}
