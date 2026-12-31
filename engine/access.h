/*
 * access.h -- reading a plan, for engines (hull_engine.h: "accessor
 * functions are provided by the core").
 *
 * A plan is `(plan (class ...) (machine ...))` in canonical form, already
 * checked by the planner (project.md section 4.7), so these look things
 * up and copy them out and check nothing about their shape.
 */

#ifndef HULL_ACCESS_H
#define HULL_ACCESS_H

#include "sexpr.h"
#include "stack.h"
#include "hostdev.h"

/* Whether `path` is `under` or in it, both a machine's. */
int hull_access_within(const char *path, const char *under);

/* Whether a machine's own directory is there still after its engine
 * removed what it knows of it: 1 with it and what it holds in `out`. */
int hull_access_left(const char *dir, char *out, size_t cap);

/* A (tmpfs ...) string, "/path" or "/path:size=64M", cut to its path, the
 * mount's options into `options`. */
void hull_access_tmpfs(char *text, char *options, size_t cap);

/* (needs (commands ...) (packages ...)): what of it this host lacks, in
 * `why` as a sentence for a person: 1, or 0 where it has it all or
 * nothing is asked. -1 with `why` where the machine's root is not the
 * host's own /, whose tools it would not see. */
int hull_access_needs(const hull_sexpr_doc *doc, const hull_sexpr_form *machine, char *why, size_t cap);

/* (scratch (size S) (paths ...)): what it says, the paths `limit` at most
 * and theirs to free. How many, 0 where there is none; `size` the text. */
#define HULL_MAX_SCRATCH 16u
unsigned hull_access_scratch(const hull_sexpr_doc *doc, const hull_sexpr_form *machine,
                             char *paths[HULL_MAX_SCRATCH], char *size, size_t cap);

/* One tmpfs of `size` bound at each of the paths, each already there below
 * `prefix`: an empty directory of its own, 1777, all of them together no
 * larger. NULL, or the path that could not be, errno why. Allocates
 * nothing. */
const char *hull_access_scratch_mount(const char *prefix, char *const *paths, unsigned count,
                                      const char *size);

/* The name a volume that is a file has in the directory a vm's engine
 * shares it in, which the agent binds from. */
#define HULL_FILE_VOLUME "file"

#ifdef __cplusplus
extern "C" {
#endif

/* The entry `(key ...)` among `list`'s elements after its first. */
int hull_access_find(const hull_sexpr_doc *doc, const hull_sexpr_form *list, const char *key,
                     hull_sexpr_form *entry);

/* An atom's bytes as a C string the caller frees, or NULL if it holds a
 * NUL byte or memory ran out. */
char *hull_access_text(const hull_sexpr_doc *doc, const hull_sexpr_form *form);

/* The value of `(key value)` in `record`, as hull_access_text() gives it,
 * or NULL where there is none. */
char *hull_access_value(const hull_sexpr_doc *doc, const hull_sexpr_form *record,
                        const char *key);

/* `machine`'s (devices ...), each kind's in the order written, into
 * `out`, `*count` of them: NULL, or why it cannot be had. */
const char *hull_access_devices(const hull_sexpr_doc *doc, const hull_sexpr_form *machine,
                                hull_device out[HULL_MAX_DEVICES], unsigned *count);

/* The ACPI table that keeps a q35 across its guest's S3 (engine/wake.asl),
 * written to `path` for qemu's -acpitable. 0, or -1 with errno. */
int hull_access_wake_table(const char *path);

/* Whether `(key true)` is in `record`. */
int hull_access_true(const hull_sexpr_doc *doc, const hull_sexpr_form *record, const char *key);

/* The machine's (ssh ...) (section 8.1): 0 for none or false, 1 for true,
 * the image's own sshd where it has one, 2 for dropbear, the one `hull
 * sshd fetch` keeps, chosen over the image's. */
int hull_access_ssh(const hull_sexpr_doc *doc, const hull_sexpr_form *machine);

/* Whether an exec, `(exec ... (tty ...))`, asks for a terminal: 1 with
 * its size from `(tty (cols n) (rows n))`, else 0. The core has checked
 * both are 1 to 65535. */
int hull_access_terminal(const hull_sexpr_doc *doc, const hull_sexpr_form *exec, int *cols,
                         int *rows);

/* `path` as the plan means it: relative to its `(base ...)`, if it has one
 * and the path is not absolute. The caller frees it; NULL if memory ran
 * out. */
char *hull_access_path(const hull_sexpr_doc *doc, const char *path);

/* A volume's (layers "dir:..." ...) and (upper PATH), into `stack`, its
 * work directory beside the upper and `readonly` its mode's; a volume
 * with no layers leaves `stack` empty. NULL, or why it cannot be read. */
const char *hull_access_stack(const hull_sexpr_doc *doc, const hull_sexpr_form *volume,
                              int readonly, hull_stack *stack);

/* The filesystem a volume's (block PATH) image holds, by its superblock's
 * magic: ext2, 3 or 4, xfs, btrfs, squashfs, erofs, iso9660 or vfat. The
 * kernel module that mounts it, and its type for mount(2) into `type`
 * where that is not NULL; or NULL where it is none of these, a disk of
 * partitions among them, or cannot be read. The engine reads it on the
 * host, to put the module in the guest's initramfs and to refuse what the
 * guest could not mount; the agent reads it in the guest, to mount by it. */
const char *hull_access_filesystem(const char *path, const char **type);

/* Whether root mode granted `field` the machine whose plan is `doc`: the
 * plan's (root (fields ...)), written by the planner only where `--accept
 * root:HASH` named the machine's own hash, and run by the core only where
 * hull-root granted it (project.md section 7). Its hash into `hash`, where
 * `hash` is not NULL. */
int hull_access_root(const hull_sexpr_doc *doc, const char *field, char *hash, size_t cap);

/* The MAC of a machine's NIC on segment `segment`, its `index`th: qemu's
 * prefix, 52:54:00, then three bytes of FNV-1a over the machine's
 * `address`, the segment and the index, so that two machines, or two NICs
 * of one, do not share one, and a machine keeps its own on every engine. */
/* (wake rtc): the seconds from now until the alarm a guest set on its
 * MC146818 clock falls, read by `cmos(context, REG)` (a register's byte,
 * or -1): register B's AIE says it is set; the alarm's hours, minutes and
 * seconds -- BCD or binary, 12 or 24 hours, 0xc0 and above "any" -- fall
 * within a day of the clock's own time, read the same way. 0 for none. */
long hull_access_rtc_alarm(int (*cmos)(void *context, unsigned reg), void *context);

void hull_access_segment_mac(const char *address, const char *segment, unsigned index,
                             unsigned char mac[6]);

/* A (segments ...) element's name: the element, or the head of a
 * `(NAME (subnet ...))`, as hull_access_text() gives it. */
char *hull_access_segment_name(const hull_sexpr_doc *doc, const hull_sexpr_form *item);

/* The machine's address on `segment` from `names`, a plan's `(names ...)`
 * (Appendix D), into `address` with its prefix: 1, or 0 where hull does
 * not address that segment. */
int hull_access_named(const hull_sexpr_doc *doc, const hull_sexpr_form *names,
                      const char *segment, char address[16], unsigned *prefix);

/* Its IPv6 address there, where the segment has an IPv6 network as well:
 * 1, or 0 where it has none. */
int hull_access_named6(const hull_sexpr_doc *doc, const hull_sexpr_form *names,
                       const char *segment, char address[46], unsigned *prefix);

/* Whether `names` makes the segment's .1 the machine's gateway, `(gateway
 * true)`, and so its default route where it has no other: 1 or 0. */
int hull_access_gateway(const hull_sexpr_doc *doc, const hull_sexpr_form *names,
                        const char *segment);

/* The /etc/resolv.conf `names` gives a machine whose only network is its
 * segments: a nameserver at .1 of each addressed segment, hull's (Appendix
 * D), or at ::1 of its IPv6 network where it has no IPv4 one, at most
 * three, and `search hull`; as a C string the caller frees, or NULL where
 * it addresses none or memory ran out. */
char *hull_access_resolver(const hull_sexpr_doc *doc, const hull_sexpr_form *names);

/* The /etc/hosts `names` gives the machine: localhost, then a line for
 * each machine on each segment, `ADDRESS ID ID.hull`, its IPv6 address's
 * after its IPv4 one's where the segment has both, as a C string the
 * caller frees; NULL if memory ran out or `names` is not one. */
char *hull_access_hosts(const hull_sexpr_doc *doc, const hull_sexpr_form *names);

/* The secrets the plan's machine puts in its environment, `(expose env)`
 * (J.3), each as `NAME=VALUE`, VALUE read from the file the core wrote in
 * the plan's `(secrets DIR)`: `each` is called with one, which it does
 * not keep. Returns 0, or -1 when one cannot be read or holds a NUL. */
int hull_access_exposed(const hull_sexpr_doc *doc, const hull_sexpr_form *machine,
                        void (*each)(void *context, const char *pair), void *context);

/* `argv` executed with `envp`, as docker runs a container's command: a
 * file with a slash in it as it is, and any other searched for in the
 * PATH `envp` gives, or docker's default where it gives none, the first
 * that runs taken; where `envp` gives none, that default is added to it,
 * as docker gives a container one. Returns only when none ran, with errno EACCES where one
 * was found and could not be run, else ENOENT, or what the last said. It
 * allocates nothing, so a child may call it between fork and exec. */
int hull_access_execute(char *const argv[], char *const envp[]);

/* Open `plan` and find its machine. Returns 0 if it is not a plan. */
int hull_access_machine(hull_sexpr_doc *doc, const uint8_t *plan, size_t length,
                        hull_sexpr_form *machine);

#ifdef __cplusplus
}
#endif

/* The signal `name` says: SIGQUIT, QUIT, RTMIN+3 or a number, as an image's
 * STOPSIGNAL may. 0 where it says none. */
int hull_access_signal(const char *name);

/* `key`'s strings in `record`, each owned by the caller: their count, or -1
 * where there are more than `cap` or one is not text, nothing then left
 * for the caller to free. */
int hull_access_strings(const hull_sexpr_doc *doc, const hull_sexpr_form *record, const char *key,
                        char **out, unsigned cap);

/* "nofile=65536" or "nofile=1024:4096", docker's --ulimit: 0, and its resource,
 * soft and hard limits; -1 where it is not one. `name` is `text`'s, for docker. */
int hull_access_limit(const char *text, int *resource, unsigned long long *soft,
                      unsigned long long *hard);

/* "net.core.somaxconn=1024": 0, its /proc/sys path and its value; or -1. */
int hull_access_sysctl(const char *text, char *path, size_t cap, const char **value);

/* An /etc/hosts of `base` with localhost and the machine's own `name`, at
 * `address`, in it, as docker writes one: a program asking its own name's
 * address is answered. NULL where `base` has both, or memory ran out. */
char *hull_access_own_hosts(const char *base, const char *name, const char *address);

/* (hosts "NAME:ADDRESS" ...) as lines after `base`, or NULL where the machine
 * says none or one is not that form. `*wrong` tells the two apart. */
char *hull_access_extra_hosts(const hull_sexpr_doc *doc, const hull_sexpr_form *machine,
                              const char *base, int *wrong);

/* (dns "ADDRESS" ...) as a resolv.conf, or NULL where the machine says none. */
char *hull_access_dns(const hull_sexpr_doc *doc, const hull_sexpr_form *machine);

#endif /* HULL_ACCESS_H */
