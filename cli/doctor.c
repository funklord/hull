/*
 * doctor.c -- `hull doctor`: what this host gives a user, against what
 * hull can use, each missing setting with the one-time line that would
 * give it (section 7, "What needs root, and what only seems to").
 *
 * One line a check, its first word its status, so a script reads it:
 * `ok`, `missing`, `limited` or `absent`, and for what is missing a line
 * after it, `  fix (as root): ...`. It changes nothing: user namespaces
 * are tried in a child that exits, and nothing else is more than read.
 * The status is 1 only where what everything needs cannot be had: user
 * namespaces, which every rootless engine runs in, or a runtime directory,
 * which the core does; and 0 otherwise.
 */

#define _GNU_SOURCE

#include <dirent.h>
#include <grp.h>
#include <pwd.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#include "builtin.h"
#include "doctor.h"
#include "keeper.h"
#include "kernel.h"
#include "sshd.h"
#include "vbox.h"

#define TMPFS_MAGIC 0x01021994
#define RAMFS_MAGIC 0x858458f6

static void line(const char *status, const char *check, const char *detail)
{
	printf("%-8s %s%s%s\n", status, check, detail[0] != '\0' ? ": " : "", detail);
}

static void fix(const char *text)
{
	printf("  fix (as root): %s\n", text);
}

/* Whether the space-separated list `words` holds `word`. */
static int has_word(const char *words, const char *word)
{
	size_t n = strlen(word);

	for (const char *at = words; (at = strstr(at, word)) != NULL; at += n)
		if ((at == words || at[-1] == ' ') && (at[n] == ' ' || at[n] == '\0'))
			return 1;
	return 0;
}

/* The first line of a /proc or /sys file, its newline off, or 0. */
static int read_line(const char *path, char *out, size_t cap)
{
	FILE *f = fopen(path, "re");
	int   ok;

	if (f == NULL)
		return 0;
	ok = fgets(out, (int)cap, f) != NULL;
	fclose(f);
	if (ok)
		out[strcspn(out, "\n")] = '\0';
	return ok;
}

static int user_namespaces(void)
{
	char  value[64];
	pid_t child = fork();
	int   status = 0;

	/* A mount namespace inside it as well: Ubuntu's AppArmor lets an
	 * unconfined process make the user namespace and then takes every
	 * capability in it, so the first step passes and a machine fails at
	 * setgroups. */
	if (child == 0)
		_exit(unshare(CLONE_NEWUSER) == 0 && unshare(CLONE_NEWNS) == 0 ? 0 : 1);
	if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
	    WEXITSTATUS(status) != 0) {
		line("missing", "user namespaces", "this user cannot make one, and no rootless engine runs");
		if (read_line("/proc/sys/kernel/apparmor_restrict_unprivileged_userns", value, sizeof value) &&
		    strcmp(value, "1") == 0)
			fix(access("/etc/apparmor.d/hull", R_OK) == 0 ?
			    "apparmor_parser -r /etc/apparmor.d/hull (the profile that lets hull make "
			    "user namespaces, there and not loaded, or for another hull binary than this)" :
			    "make install-apparmor (a profile that lets hull make user "
			    "namespaces), or sysctl kernel.apparmor_restrict_unprivileged_userns=0");
		if (read_line("/proc/sys/user/max_user_namespaces", value, sizeof value) &&
		    strcmp(value, "0") == 0)
			fix("sysctl user.max_user_namespaces=15000");
		if (read_line("/proc/sys/kernel/unprivileged_userns_clone", value, sizeof value) &&
		    strcmp(value, "0") == 0)
			fix("sysctl kernel.unprivileged_userns_clone=1");
		return 0;
	}
	line("ok", "user namespaces", "");
	return 1;
}

/* Whether `file` names `name` or `uid` with a range, as name:start:count. */
static int has_range(const char *file, const char *name, uid_t uid)
{
	FILE *f = fopen(file, "re");
	char  text[512];
	char  id[32];
	int   found = 0;

	if (f == NULL)
		return 0;
	snprintf(id, sizeof id, "%u", (unsigned)uid);
	while (!found && fgets(text, sizeof text, f) != NULL) {
		char *colon = strchr(text, ':');

		if (colon == NULL)
			continue;
		*colon = '\0';
		found = strcmp(text, name) == 0 || strcmp(text, id) == 0;
	}
	fclose(f);
	return found;
}

/* A helper that can map ranges: setuid root, or holding a capability. */
static int mapper(const char *path)
{
	struct stat st;

	if (stat(path, &st) != 0)
		return 0;
	return (st.st_uid == 0 && (st.st_mode & S_ISUID) != 0) ||
	       getxattr(path, "security.capability", NULL, 0) > 0;
}

static void subordinate_ids(const char *name, uid_t uid)
{
	char text[512];
	int  ranges = has_range("/etc/subuid", name, uid) && has_range("/etc/subgid", name, uid);
	int  helpers = (mapper("/usr/bin/newuidmap") || mapper("/bin/newuidmap")) &&
	               (mapper("/usr/bin/newgidmap") || mapper("/bin/newgidmap"));

	if (ranges && helpers) {
		line("ok", "many uids in a machine", "subuid and subgid ranges, and newuidmap");
		return;
	}
	line("limited", "many uids in a machine",
	     "one uid maps, so an image's other users, apt's _apt among them, are the user's");
	if (!ranges) {
		snprintf(text, sizeof text, "usermod --add-subuids 100000-165535 --add-subgids "
		         "100000-165535 %s", name);
		fix(text);
	}
	if (!helpers)
		fix("apt install uidmap (newuidmap and newgidmap, setuid root)");
}

static void overlay(void)
{
	struct utsname host;
	unsigned       major = 0u;
	unsigned       minor = 0u;

	if (uname(&host) == 0)
		sscanf(host.release, "%u.%u", &major, &minor);
	if (major > 5u || (major == 5u && minor >= 11u))
		line("ok", "overlay in a user namespace", host.release);
	else
		line("limited", "overlay in a user namespace",
		     "a kernel before 5.11, so (mutable overlay) is refused on chroot");
}

static int find_program(const char *name, char *out, size_t cap);

/* Whether the user's systemd answers on the user's bus, as the chroot
 * engine asks it for a machine's scope. */
static int user_manager(void)
{
	const char *runtime = getenv("XDG_RUNTIME_DIR");
	const char *bus = getenv("DBUS_SESSION_BUS_ADDRESS");
	char        path[4400];

	if (runtime == NULL || runtime[0] != '/' || !find_program("busctl", path, sizeof path))
		return 0;
	snprintf(path, sizeof path, "%s/systemd/private", runtime);
	if (access(path, R_OK | W_OK) != 0)
		return 0;
	snprintf(path, sizeof path, "%s/bus", runtime);
	return (bus != NULL && bus[0] != '\0') || access(path, R_OK | W_OK) == 0;
}

static void cgroups(void)
{
	char own[4096];
	char path[4600];
	char controllers[512] = "";

	if (access("/sys/fs/cgroup/cgroup.controllers", R_OK) != 0) {
		line("limited", "cpu and memory limits", "no cgroup v2, so a chroot machine with (cpus) or (memory) is refused");
		return;
	}
	if (read_line("/proc/self/cgroup", own, sizeof own) && strncmp(own, "0::", 3u) == 0) {
		char *leaf = strrchr(own, '/');

		/* Where a machine's limits have moved this shell aside. */
		if (leaf != NULL && strcmp(leaf, "/hull-rest") == 0)
			*leaf = '\0';
		snprintf(path, sizeof path, "/sys/fs/cgroup%s/cgroup.controllers", own + 3);
		read_line(path, controllers, sizeof controllers);
		snprintf(path, sizeof path, "/sys/fs/cgroup%s/cgroup.subtree_control", own + 3);
		if (has_word(controllers, "memory") && has_word(controllers, "cpu") &&
		    access(path, W_OK) == 0) {
			line("ok", "cpu and memory limits", "cgroup v2, delegated to this user");
			return;
		}
	}
	if (hull_keeper_there()) {
		line("ok", "cpu and memory limits", "cgroup v2, the core started in the user's own by hull's boot service");
		return;
	}
	if (user_manager()) {
		line("ok", "cpu and memory limits", "cgroup v2, by a scope of the user's systemd");
		return;
	}
	/* A cgroup the user owns is not enough: a process moves only by one
	 * who may write the cgroup.procs of the lowest cgroup holding both
	 * where it is and where it goes, which is root's, so the user's
	 * processes must be started in it, as a login or a service is. */
	line("limited", "cpu and memory limits",
	     "cgroup v2 is not delegated to this user, so a chroot machine with (cpus) or (memory) is "
	     "refused unless the user's systemd gives it a scope; a vm's hold, being qemu's own");
	fix("systemd's user@.service delegates it at login; without systemd, pam_cgfs "
	    "(apt install libpam-cgfs) in the session's PAM stack does, for a login or an ssh session");
	fix("or without systemd, the user's name in /etc/hull/users and, as root, "
	    "`/etc/init.d/hull restart`, hull's package's: it needs no login");
}

static void ports(void)
{
	char value[64];

	if (!read_line("/proc/sys/net/ipv4/ip_unprivileged_port_start", value, sizeof value)) {
		line("limited", "ports below 1024", "the setting could not be read");
		return;
	}
	if (atoi(value) <= 80) {
		line("ok", "ports below 1024", value[0] == '0' ? "any" : value);
		return;
	}
	line("limited", "ports below 1024", "a machine's port 80 cannot be bound on its address");
	fix("sysctl net.ipv4.ip_unprivileged_port_start=80");
}

static void ping(void)
{
	char         value[64];
	unsigned     low = 1u;
	unsigned     high = 0u;
	unsigned     gid = (unsigned)getgid();

	if (read_line("/proc/sys/net/ipv4/ping_group_range", value, sizeof value))
		sscanf(value, "%u %u", &low, &high);
	if (low <= gid && gid <= high) {
		line("ok", "ping", "");
		return;
	}
	line("limited", "ping", "this user's group may not send ICMP echo");
	fix("sysctl net.ipv4.ping_group_range='0 2147483647'");
}

/* A device the user must open: ok, absent, or missing with the group to
 * join. `instead`, where hull does without it, makes missing limited and
 * says what it does then. */
static void device(const char *path, const char *what, const char *name, const char *instead)
{
	struct stat   st;
	char          text[512];
	struct group *owner;

	if (stat(path, &st) != 0) {
		line("absent", what, "the device is not on this host");
		return;
	}
	if (access(path, R_OK | W_OK) == 0) {
		line("ok", what, path);
		return;
	}
	if (instead != NULL)
		line("limited", what, instead);
	else
		line("missing", what, "the device is not this user's to open");
	owner = getgrgid(st.st_gid);
	snprintf(text, sizeof text, "usermod -aG %s %s (then log in again)",
	         owner != NULL ? owner->gr_name : "GROUP", name);
	fix(text);
}

/* A vm's kernel: the host's own where the user may read it, else one
 * `hull kernel fetch` put in the cache (Appendix F). Not root's to fix. */
static void vm_kernel(void)
{
	struct utsname         host;
	const char            *boot = getenv("HULL_BOOT_DIR");
	const char            *arch;
	const hull_kernel_pin *pin;
	char                   path[4400];
	char                   fetched[4096];
	char                   modules[200];
	const char            *lacks;

	if (uname(&host) != 0)
		return;
	/* The host's arch's pin: its kernel's name in /boot, vmlinux on
	 * riscv64 and vmlinuz elsewhere, and the cache it is fetched to. */
	arch = strcmp(host.machine, "x86_64") == 0 ? "amd64" :
	       strcmp(host.machine, "aarch64") == 0 ? "arm64" : host.machine;
	pin  = hull_kernel_pin_of(arch);
	/* HULL_BOOT_DIR names another /boot, as the engine reads it. */
	snprintf(path, sizeof path, "%s/%s-%s", boot != NULL && boot[0] == '/' ? boot : "/boot",
	         pin != NULL ? pin->image : "vmlinuz", host.release);
	snprintf(modules, sizeof modules, "/lib/modules/%s", host.release);
	lacks = access(path, R_OK) == 0 ? hull_qemu_kernel_lacks(modules) : NULL;
	if (access(path, R_OK) == 0 && lacks == NULL) {
		line("ok", "a vm's kernel, the host's", path);
		return;
	}
	if (pin != NULL && hull_kernel_dir_of(arch, fetched, sizeof fetched) == 0) {
		snprintf(path, sizeof path, "%s/boot/%s-%s", fetched, pin->image, pin->release);
		if (access(path, R_OK) == 0) {
			line("ok", "a vm's kernel, fetched", path);
			return;
		}
	}
	line("missing", "a vm's kernel", lacks != NULL ?
	     "the host's was built without a module every vm needs, as a cloud kernel is, and none is fetched" :
	     "the host's cannot be read by this user, and none is fetched");
	printf("  fix (as the user): hull kernel fetch\n");
}

/* The virtualbox engine's two needs: the package `hull virtualbox fetch`
 * puts in the cache, and the host's vboxdrv.ko for this kernel, which the
 * outer vm loads. Neither matters to a host that runs no such machine. */
static void virtualbox(void)
{
	struct utsname name;
	char           dir[4096];
	char           path[4400];

	if (hull_vbox_dir(dir, sizeof dir) != 0)
		dir[0] = '\0';
	snprintf(path, sizeof path, "%s/%s", dir, HULL_VBOX_HEADLESS);
	if (dir[0] == '\0' || access(path, X_OK) != 0) {
		line("absent", "VirtualBox for (backend virtualbox)", "not fetched");
		printf("  fix (as the user): hull virtualbox fetch\n");
		return;
	}
	if (uname(&name) != 0)
		return;
	snprintf(path, sizeof path, "/lib/modules/%s/misc/vboxdrv.ko", name.release);
	if (access(path, R_OK) != 0) {
		line("absent", "VirtualBox for (backend virtualbox)", "no vboxdrv.ko for this kernel");
		fix("install VirtualBox " HULL_VBOX_VERSION " on the host, which builds it");
		return;
	}
	line("ok", "VirtualBox for (backend virtualbox)", dir);
}

/* The door of a pc machine, (ssh true) there being the host's own OpenSSH
 * (section 8.1). Absent rather than missing: only such a machine wants it. */
static void host_sshd(void)
{
	static const char *const places[] = { "/usr/sbin/sshd", "/usr/local/sbin/sshd", "/sbin/sshd",
	                                      NULL };

	for (const char *const *place = places; *place != NULL; place++)
		if (access(*place, X_OK) == 0) {
			line("ok", "the host's sshd, the door of a pc machine", *place);
			return;
		}
	line("absent", "the host's sshd, the door of a pc machine", "(ssh true) on one is refused");
	fix("install the host's openssh-server");
}

/* (ssh true)'s sshd for an image with none, which `hull sshd fetch` puts
 * in the cache (section 8.1 item 3). Absent rather than missing: only a
 * machine whose image has no sshd of its own needs it. */
static void fetched_sshd(void)
{
	char dir[4096];
	char path[4200];

	if (hull_sshd_dir(dir, sizeof dir) == 0) {
		snprintf(path, sizeof path, "%s/%s", dir, HULL_SSHD_DROPBEAR);
		if (access(path, R_OK) == 0) {
			line("ok", "an sshd for an image with none, fetched", dir);
			return;
		}
	}
	line("absent", "an sshd for an image with none", "(ssh true) needs the image's own until fetched");
	printf("  fix (as the user): hull sshd fetch\n");
}

static int runtime(const char *why)
{
	const char   *dir = getenv("XDG_RUNTIME_DIR");
	struct statfs fs;
	char          text[4400];

	if (dir == NULL || dir[0] == '\0') {
		snprintf(text, sizeof text, "none would do: %s", why);
		line("missing", "runtime directory", text);
		return 0;
	}
	if (statfs(dir, &fs) == 0 && (fs.f_type == (__fsword_t)TMPFS_MAGIC ||
	                              fs.f_type == (__fsword_t)RAMFS_MAGIC)) {
		line("ok", "runtime directory", dir);
		return 1;
	}
	snprintf(text, sizeof text, "%s, which is not in memory, so a machine's secrets are refused", dir);
	line("limited", "runtime directory", text);
	return 1;
}

/* Where a program is: on PATH, or in the sbin directories a user's PATH
 * leaves out, as Debian's has mkfs.ext4 in /usr/sbin. */
static int find_program(const char *name, char *out, size_t cap)
{
	const char *path = getenv("PATH");
	char        dirs[4200];

	snprintf(dirs, sizeof dirs, "%s:/usr/local/sbin:/usr/sbin:/sbin",
	         path != NULL ? path : "/usr/bin:/bin");
	for (char *dir = strtok(dirs, ":"); dir != NULL; dir = strtok(NULL, ":"))
		if ((size_t)snprintf(out, cap, "%s/%s", dir, name) < cap && access(out, X_OK) == 0)
			return 1;
	return 0;
}

static void tool(const char *name, const char *for_what)
{
	char found[4400];
	char text[4600];

	if (!find_program(name, found, sizeof found)) {
		line("absent", name, for_what);
		return;
	}
	snprintf(text, sizeof text, "%s (%s)", for_what, found);
	line("ok", name, text);
}

/* What a vm's files go by (section 4.11): nothing is wrong without it, and
 * walking a tree is many times slower. */
static void virtiofs(void)
{
	char *found = hull_qemu_virtiofsd();
	char  text[4600];

	if (found == NULL) {
		line("absent", "virtiofsd", "a vm's files go by 9p, many times slower across many small files");
		fix("install the package virtiofsd, a recent one: hull asks for --translate-uid");
		return;
	}
	if (!hull_qemu_virtiofs_room()) {
		snprintf(text, sizeof text, "%s, and a vm's files go by 9p: it keeps a file open for each "
		         "the guest has looked at, and this user's hard limit is too low", found);
		line("absent", "virtiofsd", text);
		fix("a hard nofile limit of 524288 or more, in limits.conf");
		free(found);
		return;
	}
	snprintf(text, sizeof text, "a vm's files, in place of 9p (%s)", found);
	line("ok", "virtiofsd", text);
	free(found);
}

/* Whether `dir`, a modules-hull/lib/modules, holds a release indexed by
 * depmod. */
static int has_modules(const char *dir)
{
	DIR           *list = opendir(dir);
	struct dirent *entry;
	char           path[4400];
	int            found = 0;

	if (list == NULL)
		return 0;
	while (!found && (entry = readdir(list)) != NULL) {
		if (entry->d_name[0] == '.')
			continue;
		snprintf(path, sizeof path, "%s/%s/modules.dep", dir, entry->d_name);
		found = access(path, R_OK) == 0;
	}
	closedir(list);
	return found;
}

/* Whether hull's own kernel is here, every vm's default where it is, and a
 * microvm with it (section 4.11): nothing is wrong without it, and a vm
 * boots the host's kernel, a second or so slower. */
static void own_kernel(void)
{
	char    self[4096];
	char    text[4200];
	ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1u);
	char   *slash;

	if (n <= 0)
		return;
	self[n] = '\0';
	slash = strrchr(self, '/');
	if (slash == NULL || (size_t)(slash - self) + sizeof "/modules-hull/lib/modules" > sizeof self)
		return;
	memcpy(slash, "/vmlinux-hull", sizeof "/vmlinux-hull");
	if (access(self, R_OK) == 0) {
		snprintf(text, sizeof text, "a vm's default, a microvm under KVM (%s)", self);
		line("ok", "hull's own kernel", text);
		/* Its modules, which a build before them did not make: a
		 * machine on it then has no modprobe. */
		memcpy(slash, "/modules-hull/lib/modules", sizeof "/modules-hull/lib/modules");
		if (!has_modules(self))
			line("absent", "hull's own modules", "modprobe in a machine on hull's kernel: "
			     "`make kernel` builds them, beside hull");
		return;
	}
	line("absent", "hull's own kernel", "a vm's default where it is, a microvm, about 0.4 s a run "
	     "against the host's kernel's 1.3: `make kernel` builds it, beside hull");
}

int hull_doctor(const char *runtime_why)
{
	struct passwd *me = getpwuid(getuid());
	const char    *name = me != NULL ? me->pw_name : "USER";
	int            usable;

	usable = user_namespaces();
	subordinate_ids(name, getuid());
	overlay();
	cgroups();
	ports();
	ping();
	device("/dev/kvm", "vm and emu machines (/dev/kvm)", name, NULL);
	device("/dev/vhost-vsock", "a vm's agent over vsock (/dev/vhost-vsock)", name,
	       "not this user's to open: a vm's agent is reached by a serial port instead");
	device("/dev/fuse", "FUSE, an image read or changed without a mount (/dev/fuse)", name, NULL);
	vm_kernel();
	fetched_sshd();
	host_sshd();
	virtualbox();
	usable = runtime(runtime_why) && usable;
	tool("passt", "a vm's network");
	virtiofs();
	own_kernel();
	tool("qemu-system-x86_64", "vm and emu machines on x86_64");
	tool("qemu-img", "a pc machine's disks imported, exported, snapshotted and grown");
	tool("docker", "the docker engine");
	tool("mkfs.ext4", "an ext4 image made from a directory, -d, with no loop mount");
	tool("mkfs.erofs", "an EROFS image made from a directory");
	tool("mksquashfs", "a squashfs image made from a directory");
	tool("fuse2fs", "an ext4 image read or changed through FUSE");
	tool("squashfuse", "a squashfs image read through FUSE");
	return usable ? 0 : 1;
}
