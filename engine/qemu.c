/*
 * qemu.c -- the qemu engine: the vm class with KVM and the emu class with
 * TCG, one driver (project.md sections 5.2 and 5.3), run as the user.
 *
 * A machine is a qemu process, booted on the host's own kernel with an
 * initramfs the engine writes for it: the guest agent as /init
 * (agent/agent.c, Appendix B) and the modules it needs to reach its
 * directory and the host, which are the kernel's 9p, vsock, virtio_net
 * and overlay modules and what modules.dep says they need. The machine's
 * directory is shared by virtiofs where virtiofsd is installed, else over
 * qemu's own 9p server, which needs nothing the user does not have, and
 * read-only under (mutable overlay), which the agent layers in the guest;
 * each volume is a share of its own. /dev/kvm and /dev/vhost-vsock are open
 * to the user on hosts that grant them, and nothing here asks for root.
 *
 * The host is always the initiator (B.1): start() connects to the agent
 * on vsock port 1, sends hello and the machine's spec, waits for ready,
 * sends start and waits for started. A thread then reads what the agent
 * sends -- the workload's output on channel 0, its exit, bye -- until bye
 * or the connection's close, shuts the connection, which the agent waits
 * for before it powers off, waits for qemu, and reports the exit as the
 * agent gave it. A machine whose agent never said so died: its console, kept
 * in a file, says why.
 *
 * stop() asks the agent, which signals the workload and powers off; qemu
 * is killed if that has not happened by the timeout and a margin. qemu
 * dies with the thread that started it, PR_SET_PDEATHSIG, as a chroot
 * machine dies with its core: nothing could manage it afterwards.
 *
 * The kernel is hull's own where `make kernel` built it, Appendix F's
 * bundled one, and elsewhere the host's standing in for it, so
 * vm.kernel.bundled is declared emulated and says so.
 *
 * An exec is a channel of the agent's. Its output flows on B.2's credit:
 * the reader queues what arrives, never waiting, and a thread of the
 * stream's own hands it to on_data, which may wait while the frontend is
 * behind, and gives the agent credit back once it has. So one slow
 * frontend holds back its own command and nothing else, and a stream
 * queues at most the agent's 64 KiB. Its stdin flows on the agent's
 * credit the other way: stream_write waits for credit, which
 * stream_eof can end.
 */

#define _GNU_SOURCE

#include <dirent.h>
#include <elf.h>
#include <ctype.h>
#include <errno.h>
#include <grp.h>
#include <stddef.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/eventfd.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <linux/openat2.h>
#include <net/if.h>
#include <netinet/in.h>

#include <linux/vm_sockets.h>

#include "access.h"
#include "audio_log.h"
#include "hw.h"
#include "hostnet.h"
#include "bench.h"
#include "hold.h"
#include "cgroup.h"
#include "rootmode.h"
#include "usage.h"
#include "stack.h"
#include "builtin.h"
#include "wire.h"
#include "idmap.h"
#include "kernel.h"
#include "sshd.h"
#include "tree.h"
#include "vbox.h"
#include "writeback.h"
#include "display.h"
#include "firmware.h"
#include "store.h"
#include "tcg.h"

#define VIRTIOFS_ID_RANGES 16u  /* options of one id map: a namespace has a few lines */
#define VIRTIOFS_FILES 524288u  /* the hard limit systemd gives: section 4.11 */
#define MAX_VOLUMES  64u

#define MAX_PORTS    64u
#define MAX_MODULES  64u
/* The rust-vmm vhost-device commit `make vhost-device` builds. */
#define HULL_VHOST_DEVICE_REV "21f1333"
#define MAX_SERIAL   4u   /* isa-serial's indices, ttyS0 to ttyS3 */
#define MAX_PARALLEL 3u   /* isa-parallel's, parport0 to parport2 */
#define AGENT_PORT   1u
#define BOOT_LIMIT   60   /* seconds for the agent to answer under KVM */
/* And under TCG: a minute held for x86 on x86, but amd64 on an arm64
 * host, translated end to end, took longer to boot than that inside an
 * emulated arm64 (check-arm64-host, 2026-11-11), as on a slow board. */
#define EMU_BOOT_LIMIT 300
#define HOSTED_LIMIT 300  /* and through VirtualBox, nested, in a vm of its own */
#define CID_TRIES    4
#define MAX_STREAMS  64u
#define WINDOW       65536u  /* what the agent gives, and is given, each way */
#define LAST_WORD_S  2       /* for a client to read what an ended machine said */
#define NETWORK_FD   3       /* passt's socket, in qemu */
#define SEGMENT_FD   4       /* the first segment's port, in qemu */
#define MAX_SEGMENTS 8u
#define MAX_LINES    4u      /* serial lines, an ISA port each */
/* section 5.2. With its PIC left on, a microvm on hull's kernel dies before
 * the console and qemu exits 0, 40 boots of 40, measured. No serial port of
 * its own: the console is hvc0. */
#define MICROVM_OPTIONS "microvm,pic=off,isa-serial=off"
/* And its MC146818 clock, which under KVM it leaves out unless asked:
 * (wake rtc)'s alarm is that clock's. */
#define MICROVM_RTC_OPTIONS MICROVM_OPTIONS ",rtc=on"
#define MICROVM_TRANSPORTS 24u /* virtio-mmio slots, measured: the 25th is refused */
#define MICROVM_FIXED 9u       /* at most: console, rng, agent, root, net, sshd, cfs, objects,
                                * modules */
#define FLOW_IDLE    90      /* seconds a udp client's flow is kept unused */

/* The guest's network, which the agent sets to the same addresses. */
#define GUEST_ADDRESS   "10.0.2.15"
#define GATEWAY_ADDRESS "10.0.2.2"
#define DNS_ADDRESS     "10.0.2.3"

/* A piece of an exec's output, queued for its stream's thread. */
typedef struct piece {
	struct piece *next;
	int           fd;
	size_t        length;
	uint8_t       bytes[];
} piece;

/* NOR flashes a machine may be given, (media (medium (type nor) ...)). */
#define HULL_QEMU_MAX_FLASH 4u

struct hull_machine {
	hull_core       *core;
	int              emu;          /* TCG, else KVM */
	int              arm64;        /* an arm64 guest: qemu-system-aarch64's virt */
	int              riscv64;      /* a riscv64 guest: qemu-system-riscv64's virt, emu alone */
	int              arm;          /* a 32-bit arm guest, armhf: qemu-system-arm's virt, emu alone */
	int              ppc64le;      /* a 64-bit little-endian POWER guest: qemu-system-ppc64's
	                                * pseries, emu alone */
	int              s390x;        /* an s390x guest: qemu-system-s390x's s390-ccw-virtio,
	                                * emu alone, big-endian */
	char             arch[16];     /* the guest's, amd64 or arm64, as the spec spells it */
	char             ppc_qemu[4300]; /* a ppc64le machine's qemu-system-ppc64 */
	char            *root;         /* the dir source, without "dir:" */
	int              readonly_root;
	int              overlay;      /* (mutable overlay): the share is read-only */
	int              block_root;   /* (projection block): the root a disk image of the tree */
	int              writeback;    /* (writeback sync-on-stop): its tree the directory's again */
	int              takes_input;  /* (stdin true) */
	hull_stream     *input;        /* (stdin true): the workload's stdin, on channel 0; made
	                                * before the workload is, whose credit for it comes at once */
	int              sleep;        /* (sleep true): the guest may suspend, ACPI S3 and s2idle */
	int              wake_lan;     /* (wake lan): once off, a magic packet powers it on */
	int              wake_rtc;     /* (wake rtc): once off, its clock's alarm does */
	/* (media (medium (type nor) ...)): each a host file the guest's
	 * /dev/mtdN maps byte for byte, shared memory behind an ivshmem device
	 * (project.md section 3.15). */
	unsigned         flash_count;
	char            *flash_path[HULL_QEMU_MAX_FLASH];
	unsigned long long flash_size[HULL_QEMU_MAX_FLASH];
	char             flash_object[HULL_QEMU_MAX_FLASH][4400];
	char             flash_device[HULL_QEMU_MAX_FLASH][64];
	/* Where any is a NAND or has a fault asked of it, all are modelled
	 * by hull's phram (kernel/phram-flash.patch) and have a state shared
	 * with the guest as the image is: a NAND's beside its image, its bad
	 * blocks the chip's, a NOR's the run's own. */
	int              flash_modelled;
	struct {
		int                nand;
		unsigned           page;         /* 1 for a NOR */
		unsigned           block;
		unsigned long long cut;          /* the operation power goes in, 0 none */
		char              *bad;          /* blocks by number, a space between */
		char              *worn;
		char              *flips;        /* a NAND's blocks that flip bits */
		char               state[4400];
		unsigned long long state_size;
		char               object[4600];
		char               device[64];
	} flash_model[HULL_QEMU_MAX_FLASH];
	/* (media (medium (type emmc) ...)): one eMMC behind an SDHCI
	 * controller, its image holding the two boot partitions and RPMB
	 * before the user area, as qemu reads it; the qemu that has a
	 * command-line eMMC, 10.2 and on, which `make qemu-emmc` builds. */
	char            *emmc_path;
	unsigned long long emmc_boot;
	unsigned long long emmc_rpmb;
	char             emmc_qemu[4400];
	char             emmc_drive[4400];
	char             emmc_device[128];
	int              iommu;        /* (tuning (qemu (iommu true))): an intel-iommu in the guest */
	long             boot_limit;   /* seconds for the agent to answer: BOOT_LIMIT, or emu's */
	char            *composefs;    /* a composefs: source, its image; root is then the objects */
	const char      *x86_cpu;      /* emu's -cpu for an x86_64 guest: qemu's max, less AVX
	                                * where the guest's libc does not need it */
	char            *verity_disk;  /* (security (verity true)): its objects as ext4, beside it */
	const char      *boot;         /* a bootable export's /hull/boot, else NULL */
	int              exported;     /* a bootable export's initramfs, standalone or hosted */
	char            *layer_path[MAX_VOLUMES];  /* (layers ...): read-only, each above the last */
	unsigned         layer_count;
	char            *upper;        /* (upper PATH): the overlay's writes, kept */
	char            *upper_work;   /* overlayfs's work directory beside it, hidden */
	int              host_overlay; /* layers or an upper: the overlay is qemu's, the share it */
	char            *owners;       /* (owners PATH): a stored tree's owners, given back */
	char            *export;       /* (export PATH): the merged tree's tar, once it ends */
	int              many;         /* the user's subordinate range mapped, not one uid */
	char            *kernel_path;  /* (kernel "path:FILE"): bring your own, else the host's */
	int              kernel_image; /* (kernel image): the image's own /hull/kernel */
	int              kernel_fetched; /* (kernel fetched): `hull kernel fetch`'s, on any host */
	int              kernel_hull;  /* (kernel hull): vmlinuz-hull beside hull, `make kernel`'s */
	int              profile_full; /* (profile full): a q35 machine whatever the kernel */
	int              micro;        /* this start is a microvm: virtio-mmio, no PCI */
	int              hal9001;      /* (tuning (vm (firmware hal9001))): hal9001's ROM, not SeaBIOS */
	char            *volume_host[MAX_VOLUMES];
	char            *volume_guest[MAX_VOLUMES];  /* where the guest mounts it */
	int              volume_readonly[MAX_VOLUMES];
	hull_stack       volume_stack[MAX_VOLUMES];  /* a volume of (layers ...), or count 0 */
	const char      *volume_block[MAX_VOLUMES];  /* (block ...): its filesystem's module, else NULL */
	int              volume_file[MAX_VOLUMES];   /* a file, shared in a directory of its own */
	int              staged;     /* a volume is a stack or a file: mounted host-side, as the root's */
	unsigned         volume_count;
	struct in_addr   address;                /* section 8.1's, the core's */
	char             address_text[16];
	unsigned         port_host[MAX_PORTS];   /* on `address` */
	unsigned         port_guest[MAX_PORTS];
	int              port_udp[MAX_PORTS];
	unsigned         port_count;
	int              listeners[MAX_PORTS];   /* -1 once closed */
	unsigned long    memory_mib;
	unsigned         cpus;
	uint8_t         *spec;         /* the plan's (machine ...), for the agent */
	size_t           spec_length;
	hull_msg         secrets;      /* `(secrets (NAME VALUE) ...)` for it, or empty */
	hull_msg         ssh;          /* `(ssh (host_key V)(authorized_keys V)(config V))`, or empty */
	uint8_t         *names;        /* the plan's `(names ...)`, for the agent (Appendix D), or NULL */
	size_t           names_length;

	char             dir[4096];    /* the machine's files: initrd, console */
	int              network;      /* qemu's end of passt's socket, or -1 */
	int              no_network;   /* (network none): no NIC, no passt */
	int              screen;       /* (display window|vnc): a virtio GPU, keyboard and tablet */
	int              vnc;          /* (display vnc): its screen by VNC at its address */
	int              local;        /* (display local): by qemu's D-Bus display alone */
	char            *x_display;    /* (display window): the run's X display */
	char            *xauthority;   /* and its authority, or NULL */
	int              gpu;          /* (tuning (qemu (gpu ...))): 0 2d, 1 virgl, 2 venus */
	int              sound;        /* (tuning (qemu (sound virtio))): a virtio sound card */
	/* (audio (log PATH) (record DIR)): its virtio sound card's output
	 * captured by qemu (wavcapture) and logged; the card given where the
	 * machine has no screen, played to nothing. */
	int              audio_wanted;
	char            *audio_log;
	char            *audio_record;
	hull_audio_log  *audio;
	int              local_display; /* qemu's D-Bus display too, by display.qmp */
	char             display_link[4200]; /* hull/display/ADDRESS, linked to it, or "" */
	int              bridge;       /* (network bridge): a tap on a host bridge, its core root */
	int              bridge_own;   /* on HULL_BRIDGE, hull addressing it, not (bridge NAME) */
	char             bridge_name[16];
	char             bridge_address[16];   /* its address on HULL_BRIDGE, or "" */
	char             tap[16];      /* the tap's name on the bridge, once made, or "" */
	char             bridge_root[72];  /* root mode's hash, hull-root handing the tap over */
	char             devices_root[72]; /* root mode's hash, hull-root giving (devices (root ...)) */
	unsigned         guaranteed_cpus;    /* (guaranteed (cpus N)), or 0 */
	unsigned long long guaranteed_memory; /* (guaranteed (memory SIZE)), in bytes, or 0 */
	int              benchmark;          /* (benchmark ...): guaranteed, and the rest of bench.h */
	int              counted_clock;      /* (benchmark (clock instructions)): -icount */
	hull_bench_look  bench_before;       /* its conditions as it started */
	int              counters[HULL_HOLD_COUNTERS]; /* its instructions and cycles, root's */
	unsigned         counted;            /* how many of counters */
	char             guaranteed_root[72]; /* root mode's hash, hull-root making the partition */
	char             cgroup[4300];       /* qemu's own, below the core's, where it is guaranteed, or "" */
	char             devices_dir[128]; /* where hull-root made their nodes, or "" */
	uint8_t         *plan;         /* the plan, whole, for hull-root to check, in root mode */
	size_t           plan_length;
	int              bridge_relay; /* asking hull0's DNS relay, the host's resolvers loopback */
	hull_device      device[HULL_MAX_DEVICES];  /* (devices ...), found on the host at start */
	unsigned         device_count;
	char             append[1024]; /* the kernel's command line, half of what a kernel takes: on a microvm
	                                * qemu adds each device's address to it */
	char            *segment[MAX_SEGMENTS];     /* Appendix D's, by name */
	int              segment_fd[MAX_SEGMENTS];  /* their ports, until qemu has them */
	unsigned         segment_count;
	char            *air;          /* (wifi (air NAME)): its segment, air-NAME, the last of them, or NULL */
	int              modem;        /* (modem mbim) 1, (modem at) 2: hull modem-device beside qemu, on its usb-redir */
	pid_t            modem_pid;    /* that program, or 0 */
	unsigned         air_radios;   /* (wifi (radios N)), 1 without */
	unsigned         air_at;       /* the air's segment, by index */
	char            *ble;          /* (bluetooth (air NAME)): its segment, air-NAME, or NULL */
	unsigned         ble_at;       /* that segment, by index, the wifi's where they name one air */
	char            *wpan;         /* (wpan (air NAME)): its segment, air-NAME, or NULL */
	unsigned         wpan_at;      /* that segment, by index, shared as ble_at is */
	unsigned         wpan_channel; /* (wpan (channel N)), 11 to 26; 11 without */
	char            *line[MAX_LINES];           /* serial lines (section 8, Lines), by name */
	unsigned         line_index[MAX_LINES];     /* the ISA port each is, ttyS0 being 0 */
	int              line_fd[MAX_LINES];        /* their ports, until qemu has them */
	unsigned         line_count;
	unsigned         line_gnss;    /* the lines that are a GNSS receiver's, a bit each: line[] its air */
	pid_t            passt;        /* passt's daemon, by the socket it holds, or 0 */
	pid_t            redir[HULL_MAX_DEVICES]; /* a remote USB device's ssh, or 0 */
	pid_t            vhost[HULL_MAX_DEVICES]; /* a GPIO or I2C device's vhost-device daemon, or 0 */
	pid_t            qemu;
	int              keep;         /* (on_disconnect keep): qemu outlives the core */
	int              adopted;      /* taken back: qemu is not this process's child */
	int              pidfd;        /* qemu's, when adopted, else -1 */
	uint32_t         cid;          /* its vsock context id; 0, the serial port's agent.sock */
	int              transport;    /* (tuning (qemu (transport ...))): 0 auto, 1 vsock, 2 serial, 3 uart */
	char            *virtiofsd;    /* a tree goes by virtiofs, this daemon; NULL for 9p */
	int              share_auto;   /* (share auto), as no key is: chosen at the start (section 4.11) */
	int              hosted;       /* the virtualbox engine's: `qemu` is `hull virtualbox host` */
	int              hosted_fd;    /* the wire to it, until the reader opens it */
	int              ready;        /* the agent has started the workload */
	int              agent_listen; /* the serial port's socket, bound, while qemu is forked */
	int              monitor;      /* (sleep true): qemu's QMP, our end, or -1 */
	int              monitor_peer; /* its other end, for qemu to take as it is forked */
	int              monitor_ready; /* the greeting read and capabilities said */
	int              resuming;     /* the next launch is a hibernated machine's resume */
	char             launch_kernel[4300];  /* what a resume boots again, as the start did */
	char             launch_modules[4300];
	int              launch_share;
	uint8_t          token[32];    /* what a host after this one resumes with */
	char             persisted[9600];  /* what persist() last gave */
	hull_wire        wire;
	int              connected;
	pthread_t        reader;
	int              started;
	/* The workload's output, channel 0, on the agent's credit since
	 * 2026-10-29: read_agent queues it and never waits, and a deliverer
	 * hands it to on_data, which may wait while the run that started the
	 * machine is behind, and gives the agent credit back after. Under
	 * `lock`. */
	piece           *work_head;
	piece           *work_tail;
	size_t           work_bytes;   /* queued, at most WORK_LIMIT */
	pthread_cond_t   work_changed;
	int              work_ended;
	pthread_mutex_t  lock;         /* `done`, and signalling qemu */
	pthread_mutex_t  send_lock;    /* one message at a time to the agent */
	pthread_cond_t   done_cond;
	int              done;         /* qemu has been reaped */
	int              exited;       /* the agent said how the workload ended */
	/* (wake ...): the guest powered itself off and qemu, held by
	 * -no-shutdown, waits for a wake (power_cycle). Under `lock`. */
	int              off;
	int              power_on;     /* a wake asked for while off */
	int              halting;      /* a stop asked: the guest's power-off is the end */
	time_t           alarm;        /* (wake rtc): its clock's alarm, host time; 0 none */
	time_t           looked;       /* when the reader last asked qemu whether it is off */
	unsigned         silent;       /* (sleep true): seconds its agent has said nothing; under `lock` */
	time_t           idle_alarm;   /* its clock's alarm, once it is asleep to idle; 0 none */
	int              spoken;       /* its agent has said something since qemu last started, or its port opened */
	pthread_cond_t   power_changed;
	pthread_mutex_t  monitor_lock; /* one QMP command at a time: the loop's and the reader's */
	int              code;
	int              signal;
	char             detail[512];
	unsigned char    stats[128];   /* what stats() last gave */
	pthread_cond_t   guest_cond;   /* the agent's stats reply arrived */
	uint32_t         guest_ch;     /* the channel a guest-stats request waits on, 0 if none */
	int              guest_ready;  /* the reply is in `guest_usage` */
	hull_usage       guest_usage;  /* the guest's own view, from its (sub (what stats)) */

	hull_stream     *streams[MAX_STREAMS];  /* under `lock` */
	uint32_t         next_ch;

	pthread_t        forwarder;    /* accepts on the listeners */
	int              forwarding;
	int              wake;         /* an eventfd that ends the forwarder */
	unsigned         connections;  /* forwarded, under `lock` */
	pthread_cond_t   quiet;        /* `connections` fell */
};

struct hull_stream {
	hull_machine   *machine;
	hull_core      *core;
	uint32_t        ch;
	int             tty;
	pthread_t       deliverer;
	pthread_cond_t  changed;      /* under the machine's lock, as all of this */
	piece          *head;
	piece          *tail;
	int             answered;     /* started or an error has come */
	char            refusal[256]; /* the error, if one did */
	int             exited;       /* the agent said how the command ended */
	int             code;
	int             signal;
	int             lost;         /* the connection went first */
	size_t          credit;       /* stdin the agent will take */
	int             ending;       /* stream_eof() */
	int             input_closed; /* the agent said the command's input closed */
	int             handed;       /* a port's: all its output is with the client's socket */
	int             forwarded;    /* a port's connection, whose output goes */
	int             sink;         /* to this socket rather than to on_data */
	int             broken;       /* the socket would not take it */
	int             datagram;     /* a udp client's flow, the forwarder's */
	int             listener;     /* the port's socket, which replies leave by */
	struct sockaddr_in peer;      /* the client */
	time_t          last;         /* when a datagram last passed, monotonic */
};

static const hull_host_ops *host;

static void *forward_ports(void *arg);
static int handshake(hull_machine *m);
static int monitor_say(hull_machine *m, const char *command, char *line, size_t cap);
static void audio_begins(hull_machine *m);
static void audio_ends(hull_machine *m);
static void kill_qemu(hull_machine *m);
static hull_stream *input_stream(hull_machine *m, hull_core *core);
static hull_status qemu_stream_close(hull_core *core, hull_stream *st, hull_error *error);
static const char *start_redirects(hull_machine *m);
static int has_vhost(const hull_machine *m);
static void start_forwarder(hull_machine *m);

static hull_status fail(hull_error *error, hull_status code, const char *detail)
{
	if (error != NULL) {
		error->code           = code;
		error->detail         = detail;
		error->runtime_detail = NULL;
	}
	return code;
}

/* The secrets' values, once they are in the spec, or the machine goes:
 * zeroed first, as the spec that held them is once sent. The wire's own
 * frame and the allocator's earlier copies are not. */
static void forget_secrets(hull_machine *m)
{
	if (m->secrets.data != NULL)
		explicit_bzero(m->secrets.data, m->secrets.cap);
	hull_msg_free(&m->secrets);
}

/* The ssh material (the host key is private), on the same terms as secrets:
 * zeroed once in the spec or once the machine goes. */
static void forget_ssh(hull_machine *m)
{
	if (m->ssh.data != NULL)
		explicit_bzero(m->ssh.data, m->ssh.cap);
	hull_msg_free(&m->ssh);
}

/*
 * (ssh true)'s material, for the agent to place in the guest: read from the
 * three files the core wrote in the plan's `(ssh_dir DIR)` -- host_key,
 * authorized_keys and config -- into `(ssh (host_key V)(authorized_keys
 * V)(config V))`, which goes after the machine in the spec. A machine with
 * no `(ssh true)` has no `(ssh_dir ...)` and this is a no-op. Returns a
 * reason, or NULL.
 */
static const char *read_ssh(hull_machine *m, const hull_sexpr_doc *doc)
{
	static const char *const names[] = { "host_key", "authorized_keys", "config", NULL };
	static uint8_t           value[65537];
	hull_sexpr_form          top;
	char                    *dir;
	const char              *reason = NULL;

	hull_sexpr_first(doc, &top);
	if ((dir = hull_access_value(doc, &top, "ssh_dir")) == NULL)
		return NULL;
	hull_msg_raw(&m->ssh, "(3:ssh");
	for (unsigned i = 0u; names[i] != NULL && reason == NULL; i++) {
		char    path[4400];
		size_t  n = 0u;
		ssize_t got = 0;
		int     fd = -1;

		if ((size_t)snprintf(path, sizeof path, "%s/%s", dir, names[i]) < sizeof path)
			fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
		while (fd >= 0 && n < sizeof value && (got = read(fd, value + n, sizeof value - n)) > 0)
			n += (size_t)got;
		if (fd < 0 || got < 0 || n == sizeof value) {
			reason = "an ssh material file cannot be read";
		} else {
			hull_msg_raw(&m->ssh, "(");
			hull_msg_text(&m->ssh, names[i]);
			hull_msg_atom(&m->ssh, value, n);
			hull_msg_raw(&m->ssh, ")");
		}
		explicit_bzero(value, n);
		if (fd >= 0)
			close(fd);
	}
	hull_msg_raw(&m->ssh, ")");
	free(dir);
	if (reason == NULL && m->ssh.failed)
		reason = "out of memory";
	return reason;
}

/*
 * J.3's secrets, for the agent to place in the guest: read from the files
 * the core wrote in the plan's `(secrets DIR)`, by the names the plan's
 * machine gives, into `(secrets (NAME VALUE) ...)`, which goes after the
 * machine in the spec. Returns a reason, or NULL.
 */
static const char *read_secrets(hull_machine *m, const hull_sexpr_doc *doc,
                                const hull_sexpr_form *machine)
{
	static uint8_t  value[65537];
	hull_sexpr_form top;
	hull_sexpr_form entry;
	hull_sexpr_form item;
	hull_sexpr_form name_form;
	char           *dir;
	int             more;
	const char     *reason = NULL;

	if (!hull_access_find(doc, machine, "secrets", &entry))
		return NULL;
	hull_sexpr_first(doc, &top);
	if ((dir = hull_access_value(doc, &top, "secrets")) == NULL)
		return "the plan's secrets were given no directory";
	hull_msg_raw(&m->secrets, "(7:secrets");
	hull_sexpr_child(doc, &entry, &item);
	for (more = hull_sexpr_next(doc, &item, &item); more && reason == NULL;
	     more = hull_sexpr_next(doc, &item, &item)) {
		char    path[4400];
		char   *name = hull_sexpr_child(doc, &item, &name_form) ?
		               hull_access_text(doc, &name_form) : NULL;
		size_t  n = 0u;
		ssize_t got = 0;
		int     fd = -1;

		if (name != NULL && (size_t)snprintf(path, sizeof path, "%s/%s", dir, name) < sizeof path)
			fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
		while (fd >= 0 && n < sizeof value && (got = read(fd, value + n, sizeof value - n)) > 0)
			n += (size_t)got;
		if (fd < 0 || got < 0 || n == sizeof value) {
			reason = "a secret cannot be read";
		} else {
			hull_msg_raw(&m->secrets, "(");
			hull_msg_text(&m->secrets, name);
			hull_msg_atom(&m->secrets, value, n);
			hull_msg_raw(&m->secrets, ")");
		}
		explicit_bzero(value, n);
		if (fd >= 0)
			close(fd);
		free(name);
	}
	hull_msg_raw(&m->secrets, ")");
	free(dir);
	if (reason == NULL && m->secrets.failed)
		reason = "out of memory";
	return reason;
}

static void end_redirects(hull_machine *m);

/* hull modem-device for (modem mbim), listening at modem.sock in the
 * machine's directory before qemu connects to it, its words in modem.log.
 * It is this program, the core's own, so the same build. 0, or -1. */
static int start_modem(hull_machine *m)
{
	char sock[4300];
	char log[4300];
	char self[4096];
	ssize_t n;
	pid_t parent = getpid();

	if (m->modem_pid > 0)
		return 0;
	snprintf(sock, sizeof sock, "%s/modem.sock", m->dir);
	snprintf(log, sizeof log, "%s/modem.log", m->dir);
	if ((n = readlink("/proc/self/exe", self, sizeof self - 1u)) <= 0)
		return -1;
	self[n] = '\0';
	if ((m->modem_pid = fork()) == 0) {
		int fd;

		/* Dead with the core, as qemu is, unless kept for the next: its
		 * socket stays in the directory when a core is killed, and the
		 * socket's going is all that ends it otherwise. */
		if (!m->keep && (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || getppid() != parent))
			_exit(126);
		fd = open(log, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);

		if (fd >= 0) {
			dup2(fd, 2);
			dup2(fd, 1);
		}
		execl(self, "hull", "modem-device", sock, m->modem == 2 ? "at" : "mbim", (char *)NULL);
		_exit(127);
	}
	if (m->modem_pid < 0) {
		m->modem_pid = 0;
		return -1;
	}
	/* Listening before qemu looks, a little after its start. */
	for (int tries = 0; tries < 100 && access(sock, F_OK) != 0; tries++) {
		struct timespec step = { 0, 10000000L };

		nanosleep(&step, NULL);
	}
	return 0;
}

static void stop_modem(hull_machine *m)
{
	char path[4300];

	if (m->modem_pid > 0) {
		kill(m->modem_pid, SIGTERM);
		waitpid(m->modem_pid, NULL, 0);
		snprintf(path, sizeof path, "%s/modem.sock", m->dir);
		unlink(path);
		snprintf(path, sizeof path, "%s/modem.log", m->dir);
		unlink(path);
	}
	m->modem_pid = 0;
}

/* qemu's cgroup gone, and what it was guaranteed the host's again. */
static void unguarantee(hull_machine *m)
{
	char *leaf;

	if (m->cgroup[0] == '\0')
		return;
	/* What a benchmark ended under, beside what it started under. */
	if (m->benchmark && m->bench_before.when != 0.0) {
		hull_bench_look now;
		char            line[600];
		size_t          n;

		hull_bench_seen(m->cgroup, &now);
		hull_bench_count(&now, m->counters, m->counted);
		n = hull_bench_said(&m->bench_before, &now, line, sizeof line);
		host->on_data(m->core, NULL, 2, (const uint8_t *)line, n);
	}
	for (unsigned i = 0u; i < m->counted; i++)
		close(m->counters[i]);
	m->counted = 0u;
	pthread_mutex_lock(&hull_cgroup_lock);
	hull_cgroup_remove_tree(m->cgroup);
	if ((leaf = strrchr(m->cgroup, '/')) != NULL) {
		*leaf = '\0';
		hull_cgroup_gather(m->cgroup);
		hull_cgroup_settle(m->cgroup);
	}
	if (m->guaranteed_cpus != 0u)
		hull_cgroup_io_off();
	pthread_mutex_unlock(&hull_cgroup_lock);
	m->cgroup[0] = '\0';
}

/* qemu, and its passt, the machine's network, moved into a cgroup of its
 * own below the core's, then given what (guaranteed ...) asks. NULL, or
 * why. */
static const char *guarantee(hull_machine *m)
{
	const char *wanted[2];
	unsigned    count = 0u;
	const char *why;
	char        base[4200];
	char        text[24];

	unguarantee(m);  /* a retry's qemu is another process */
	if (m->guaranteed_memory != 0u)
		wanted[count++] = "memory";
	if (m->guaranteed_cpus != 0u)
		wanted[count++] = "cpuset";
	if (hull_cgroup_own(base, sizeof base) != 0)
		return "(guaranteed ...) wants a cgroup of hull's own, below the user's that /etc/init.d/hull "
		       "makes, and this core's is not the user's to write";
	pthread_mutex_lock(&hull_cgroup_lock);
	why = hull_cgroup_prepare(base, wanted, count);
	if (why == NULL &&
	    ((size_t)snprintf(m->cgroup, sizeof m->cgroup, "%s/hull-%ld", base, (long)m->qemu) >= sizeof m->cgroup ||
	     mkdir(m->cgroup, 0755) != 0)) {
		m->cgroup[0] = '\0';
		why = "a cgroup could not be made below this core's";
	}
	if (why == NULL) {
		snprintf(text, sizeof text, "%ld", (long)m->qemu);
		if (hull_cgroup_write(m->cgroup, "cgroup.procs", text) != 0)
			why = "qemu could not be moved into its cgroup";
	}
	if (why == NULL && m->passt > 0) {
		snprintf(text, sizeof text, "%ld", (long)m->passt);
		if (hull_cgroup_write(m->cgroup, "cgroup.procs", text) != 0 && errno != ESRCH)
			why = "passt could not join qemu's cgroup";
	}
	if (why == NULL)
		why = hull_cgroup_guarantee(m->cgroup, base, m->guaranteed_cpus, m->guaranteed_memory, m->benchmark,
		                            m->guaranteed_root, m->plan, m->plan_length, m->counters, &m->counted);
	pthread_mutex_unlock(&hull_cgroup_lock);
	/* What a benchmark starts under, on its stderr. */
	if (why == NULL && m->benchmark) {
		char   said[600];
		size_t n;

		hull_bench_seen(m->cgroup, &m->bench_before);
		hull_bench_count(&m->bench_before, m->counters, m->counted);
		n = hull_bench_said(&m->bench_before, NULL, said, sizeof said);
		host->on_data(m->core, NULL, 2, (const uint8_t *)said, n);
	}
	return why;
}

static void release(hull_machine *m)
{
	unguarantee(m);
	stop_modem(m);
	free(m->audio_log);
	free(m->audio_record);
	end_redirects(m);
	hull_root_ungrant(m->device, m->device_count, m->devices_dir);
	hull_hostdev_unclaim(m);
	/* A bridge's tap is persistent, so it goes with the machine here. */
	if (m->bridge && m->tap[0] != '\0' && if_nametoindex(m->tap) != 0) {
		const char *del[] = { hull_hostnet_ip(), "link", "del", m->tap, NULL };
		char        quiet[200];

		hull_hostnet_run(del, quiet, sizeof quiet);
	}
	free(m->root);
	free(m->x_display);
	free(m->xauthority);
	free(m->composefs);
	free(m->verity_disk);
	for (unsigned i = 0u; i < m->flash_count; i++) {
		free(m->flash_path[i]);
		free(m->flash_model[i].bad);
		free(m->flash_model[i].worn);
		free(m->flash_model[i].flips);
	}
	free(m->emmc_path);
	for (unsigned i = 0u; i < m->volume_count; i++) {
		free(m->volume_host[i]);
		free(m->volume_guest[i]);
	}
	for (unsigned i = 0u; i < m->volume_count; i++)
		hull_stack_release(&m->volume_stack[i]);
	for (unsigned i = 0u; i < m->segment_count; i++)
		free(m->segment[i]);
	free(m->air);
	free(m->ble);
	free(m->wpan);
	for (unsigned i = 0u; i < m->layer_count; i++)
		free(m->layer_path[i]);
	free(m->upper);
	free(m->upper_work);
	free(m->owners);
	free(m->virtiofsd);
	free(m->export);
	free(m->kernel_path);
	free(m->spec);
	free(m->plan);
	free(m->names);
	forget_secrets(m);
	forget_ssh(m);
	if (m->pidfd >= 0)
		close(m->pidfd);
	if (m->monitor >= 0)
		close(m->monitor);
	pthread_mutex_destroy(&m->lock);
	pthread_mutex_destroy(&m->send_lock);
	pthread_cond_destroy(&m->done_cond);
	pthread_cond_destroy(&m->quiet);
	pthread_cond_destroy(&m->guest_cond);
	if (m->wake >= 0)
		close(m->wake);
	free(m);
}

/* The host's arch in the spec's spelling, as the CLI gives the planner:
 * x86_64 is amd64 and aarch64 is arm64. */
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

/* The guest's arch: what its plan said, or the host's for a machine made
 * without one, as a bootable export's and an adopted kept machine's are. */
static const char *guest_arch(const hull_machine *m)
{
	return m->arch[0] != '\0' ? m->arch : host_arch();
}

/* Which encoding of open(2)'s flags an arch's kernel has: 0 asm-generic's
 * (amd64, riscv64, s390x), 1 arm's and arm64's, 2 powerpc's. FUSE, and so
 * virtio-fs, carries a guest's open flags as its kernel has them, and
 * virtiofsd gives them to the host's open as its own, where 9p2000.L has
 * an encoding of its own the guest translates to. Across two encodings
 * a flag means another: powerpc's O_LARGEFILE, on every open of a 64-bit
 * kernel, is amd64's O_DIRECTORY, so a ppc64le guest could open no file
 * at all, `Not a directory`; arm64's O_DIRECT is amd64's O_DIRECTORY too,
 * so a database's or `dd iflag=direct`'s open failed the same way
 * (measured 2026-11-20, virtiofsd 1.13's openat under strace). */
static int open_flags(const char *arch)
{
	if (strcmp(arch, "arm64") == 0 || strcmp(arch, "arm") == 0 || strncmp(arch, "armv", 4u) == 0)
		return 1;
	if (strncmp(arch, "ppc", 3u) == 0)
		return 2;
	return 0;
}

/* --- reading the plan ---------------------------------------------------- */

/*
 * (sleep true): a machine whose guest may suspend itself, to RAM (ACPI
 * S3) or to idle (s2idle), and resume, its own kernel doing both as on a
 * laptop -- tasks frozen, every driver's suspend and resume run, the clock
 * jumping by the time asleep. What a guest needs to come back, measured
 * 2026-11-11 on Debian's 6.12 under q35: a device that can suspend under
 * everything it uses. virtio-fs refuses to (`suspend/resume not yet
 * supported`), so the suspend fails; virtio-9p has no suspend at all, so
 * it resumes with a root that never answers again; and a vsock is reset,
 * which the agent takes for its host gone. So the root is a block
 * projection, a volume a block device, and the agent's channel a
 * virtio-serial port, whose driver keeps its ports across a suspend; and
 * the machine is q35's, microvm having no ACPI sleep states.
 */
/*
 * (media (medium (type nor) (source "image:FILE"))): a NOR flash for
 * embedded update testing (project.md section 3.15), its contents the
 * file's, which the guest's /dev/mtdN maps byte for byte. qemu maps the
 * file as shared memory behind an ivshmem device and the agent makes it an
 * MTD with phram, so each store the guest makes is in the file at once and
 * in order: a machine killed mid-write loses what a power cut to real
 * flash loses, which block2mtd, writing back through the guest's page
 * cache, did not (measured 2026-12-05: UBIFS lost on the third of three
 * cuts through block2mtd, JFFS2 whole through fifteen on phram). The file
 * is a power of two from 1 MiB, erased in 128 KiB blocks.
 */
static int agent_path(char *out, size_t cap, const char *arch);
static int help_text(const char *program, const char *first, const char *second, char *text,
                     size_t cap);

/* Whether a PCI device is the machine's, by VFIO: its driver is the
 * host's kernel's, a NIC's above all, which hull's own kernel has none of
 * -- so such a machine boots the host's (section 4.13). So does one of
 * (iommu true), whose point is a guest that gives a device to VFIO, which
 * hull's kernel has neither IOMMU nor VFIO for: check-vfio's guest found
 * its NIC in no IOMMU group once vmlinux-hull was built beside hull. */
static int has_pci(const hull_machine *m)
{
	for (unsigned i = 0u; i < m->device_count; i++)
		if (m->device[i].kind == HULL_DEVICE_PCI)
			return 1;
	return 0;
}

/* A size as the spec writes one, "4M", in bytes; 0 for none or junk. */
static unsigned long long size_of(const char *text)
{
	char              *end;
	unsigned long long n;

	if (text == NULL)
		return 0ull;
	n = strtoull(text, &end, 10);
	switch (*end) {
	case 'K': return n << 10;
	case 'M': return n << 20;
	case 'G': return n << 30;
	case '\0': return n;
	default: return 0ull;
	}
}

/*
 * An eMMC (project.md section 3.15), `item` a (medium (type emmc) ...):
 * one, behind sdhci-pci; its (boot ...) partitions, 4 MiB each where not
 * given, and an RPMB area of (rpmb ...), none where not given, before a
 * user area of a power of two, as qemu insists. qemu has a command-line
 * eMMC from 10.2: the one `make qemu-emmc` builds beside hull, else the
 * host's where it is new enough. NULL, or why.
 */
static const char *read_emmc(hull_machine *m, const hull_sexpr_doc *doc, const hull_sexpr_form *item,
                             const char *source)
{
	static char        why[300];
	char              *boot = hull_access_value(doc, item, "boot");
	char              *rpmb = hull_access_value(doc, item, "rpmb");
	unsigned long long user;
	struct stat        st;
	char               own[4096];

	m->emmc_boot = boot != NULL ? size_of(boot) : 4ull << 20;
	m->emmc_rpmb = rpmb != NULL ? size_of(rpmb) : 0ull;
	free(boot);
	free(rpmb);
	if (m->emmc_path != NULL)
		return "a machine has one eMMC, as a board has it soldered on";
	if (source == NULL || strncmp(source, "image:", 6u) != 0)
		return "an eMMC's source is an image: file, its boot partitions, RPMB and user area";
	if (m->riscv64 || m->s390x || m->arm || m->ppc64le)
		return "an eMMC is an x86 or arm64 machine's: sdhci-pci on its PCI bus";
	if ((m->emmc_boot & ((128ull << 10) - 1ull)) != 0ull || (m->emmc_rpmb & ((128ull << 10) - 1ull)) != 0ull)
		return "an eMMC's (boot ...) and (rpmb ...) are multiples of 128K, as its EXT_CSD counts them";
	m->emmc_path = hull_access_path(doc, source + 6);
	if (m->emmc_path == NULL || stat(m->emmc_path, &st) != 0 || !S_ISREG(st.st_mode))
		return "an eMMC's image: is no file here";
	user = (unsigned long long)st.st_size - 2ull * m->emmc_boot - m->emmc_rpmb;
	if ((unsigned long long)st.st_size <= 2ull * m->emmc_boot + m->emmc_rpmb || user < (1ull << 20) ||
	    (user & (user - 1ull)) != 0ull) {
		snprintf(why, sizeof why,
		         "an eMMC's image is its two %llu KiB boot partitions and %llu KiB of RPMB, then a "
		         "user area of a power of two: %llu bytes for 64 MiB, e.g. truncate -s %llu",
		         m->emmc_boot >> 10, m->emmc_rpmb >> 10,
		         (64ull << 20) + 2ull * m->emmc_boot + m->emmc_rpmb,
		         (64ull << 20) + 2ull * m->emmc_boot + m->emmc_rpmb);
		return why;
	}
	/* The qemu: hull's own build, else the host's if 10.2 or later. */
	if (agent_path(own, sizeof own, host_arch()) && strrchr(own, '/') != NULL) {
		snprintf(strrchr(own, '/'), sizeof own - (size_t)(strrchr(own, '/') - own),
		         "/qemu-emmc/build/qemu-system-%s", m->arm64 ? "aarch64" : "x86_64");
		if (access(own, X_OK) == 0)
			snprintf(m->emmc_qemu, sizeof m->emmc_qemu, "%s", own);
	}
	if (m->emmc_qemu[0] == '\0') {
		char        text[256] = "";
		unsigned    major = 0u, minor = 0u;
		const char *binary = m->arm64 ? "qemu-system-aarch64" : "qemu-system-x86_64";

		if (help_text(binary, "--version", NULL, text, sizeof text) &&
		    sscanf(text, "QEMU emulator version %u.%u", &major, &minor) == 2 &&
		    (major > 10u || (major == 10u && minor >= 2u)))
			snprintf(m->emmc_qemu, sizeof m->emmc_qemu, "%s", binary);
		else
			return "an eMMC is qemu's from 10.2, and this host's is older: `make qemu-emmc` builds "
			       "11.1.4 beside hull";
	}
	return NULL;
}

/* The blocks a flash's `key` names, "5 17", NULL for none. */
static char *flash_blocks(const hull_sexpr_doc *doc, const hull_sexpr_form *medium, const char *key)
{
	hull_sexpr_form entry;
	hull_sexpr_form value;
	char           *list;
	size_t          used = 0u;

	if (!hull_access_find(doc, medium, key, &entry) || (list = malloc(entry.extent + 1u)) == NULL)
		return NULL;
	list[0] = '\0';
	hull_sexpr_child(doc, &entry, &value);
	while (hull_sexpr_next(doc, &value, &value)) {
		char *text = hull_access_text(doc, &value);

		if (text != NULL)
			used += (size_t)snprintf(list + used, entry.extent + 1u - used, "%s%s", used != 0u ? " " : "",
			                         text);
		free(text);
	}
	return list;
}

/* Each block of `list` marked `mark` in `blocks`, `count` of them; 0
 * where one is not the flash's. `blocks` may be NULL, to ask that alone. */
static int mark_blocks(const char *list, char mark, char *blocks, unsigned long long count)
{
	while (list != NULL && *list != '\0') {
		char              *end;
		unsigned long long block = strtoull(list, &end, 10);

		if (block >= count)
			return 0;
		if (blocks != NULL)
			blocks[block] = mark;
		list = *end == ' ' ? end + 1 : end;
	}
	return 1;
}

/* A flash's geometry and faults, of the medium `item`; its image is
 * `size` bytes. NULL, or why they cannot be. */
static const char *read_flash_model(hull_machine *m, const hull_sexpr_doc *doc,
                                    const hull_sexpr_form *item, int nand, unsigned long long size)
{
	unsigned           i = m->flash_count;
	char              *page = hull_access_value(doc, item, "page");
	char              *block = hull_access_value(doc, item, "block");
	char              *cut = hull_access_value(doc, item, "power_cut");
	unsigned long long page_size = page != NULL ? size_of(page) : 2048ull;
	unsigned long long block_size = block != NULL ? size_of(block) : 131072ull;
	const char        *wrong = NULL;

	m->flash_model[i].nand = nand;
	m->flash_model[i].cut = cut != NULL ? strtoull(cut, NULL, 10) : 0ull;
	m->flash_model[i].bad = flash_blocks(doc, item, "bad");
	m->flash_model[i].worn = flash_blocks(doc, item, "worn");
	m->flash_model[i].flips = flash_blocks(doc, item, "bitflips");
	if (!nand && page != NULL)
		wrong = "a NOR flash has no pages: (page ...) is a NAND's";
	else if (!nand && m->flash_model[i].bad != NULL)
		wrong = "a NOR flash has no bad blocks, which are a NAND's; (worn ...) is either's";
	else if (!nand && m->flash_model[i].flips != NULL)
		wrong = "a NOR flash has no ECC to mend bit flips: (bitflips ...) is a NAND's";
	else if (nand && ((page_size & (page_size - 1ull)) != 0ull || page_size < 512ull || page_size > 16384ull))
		wrong = "a NAND's (page ...) is a power of two from 512 to 16K";
	else if ((block_size & (block_size - 1ull)) != 0ull || block_size < 4096ull ||
	         block_size > 4ull << 20 || block_size > size || (nand && block_size < 4ull * page_size))
		wrong = "a flash's (block ...) is a power of two from 4K to 4M, four of a NAND's pages at "
		        "least, and no larger than its image";
	else if (!mark_blocks(m->flash_model[i].bad, 'B', NULL, size / block_size) ||
	         !mark_blocks(m->flash_model[i].worn, 'W', NULL, size / block_size) ||
	         !mark_blocks(m->flash_model[i].flips, 'F', NULL, size / block_size))
		wrong = "a flash's (bad ...), (worn ...) or (bitflips ...) names a block past its image's last";
	m->flash_model[i].page = nand ? (unsigned)page_size : 1u;
	m->flash_model[i].block = (unsigned)block_size;
	if (nand || cut != NULL || block != NULL || m->flash_model[i].worn != NULL ||
	    m->flash_model[i].flips != NULL)
		m->flash_modelled = 1;
	free(page);
	free(block);
	free(cut);
	if (wrong != NULL) {
		free(m->flash_model[i].bad);
		free(m->flash_model[i].worn);
		free(m->flash_model[i].flips);
		m->flash_model[i].bad = NULL;
		m->flash_model[i].worn = NULL;
		m->flash_model[i].flips = NULL;
	}
	return wrong;
}

/*
 * A modelled flash's state, the layout kernel/phram-flash.patch has:
 * a header of 4 KiB -- magic, the operations begun, the one power was cut
 * in, its offset and whether it was an erase, the geometry, the pages left
 * torn -- and a letter a block. Little-endian.
 */
#define FLASH_MAGIC      "phflash1"
#define FLASH_OPERATIONS 8u
#define FLASH_CUT        16u
#define FLASH_CUT_AT     24u
#define FLASH_CUT_ERASE  32u
#define FLASH_PAGE       36u
#define FLASH_BLOCK      40u
#define FLASH_BLOCKS     4096u

static unsigned long long get_le(const uint8_t *at, unsigned bytes)
{
	unsigned long long n = 0ull;

	while (bytes-- != 0u)
		n = n << 8 | at[bytes];
	return n;
}

static void put_le(uint8_t *at, unsigned bytes, unsigned long long n)
{
	for (; bytes-- != 0u; n >>= 8)
		*at++ = (uint8_t)n;
}

/*
 * Each modelled flash's state made ready for a run: a NAND's kept beside
 * its image, IMAGE.bad, with the blocks the guest has marked bad and the
 * pages a cut left torn, the spec's own marks (in capitals) put afresh;
 * a NOR's the run's. The counts begin at 0. NULL, or why not.
 */
static const char *ready_flashes(hull_machine *m)
{
	static char why[500];

	for (unsigned i = 0u; m->flash_modelled && i < m->flash_count; i++) {
		unsigned long long count = m->flash_size[i] / m->flash_model[i].block;
		unsigned long long size = 8192ull;
		uint8_t           *state;
		int                fd;

		while (size < FLASH_BLOCKS + count)
			size *= 2ull;
		m->flash_model[i].state_size = size;
		if (m->flash_model[i].nand)
			snprintf(m->flash_model[i].state, sizeof m->flash_model[i].state, "%s.bad", m->flash_path[i]);
		else
			snprintf(m->flash_model[i].state, sizeof m->flash_model[i].state, "%s/flash%u.state", m->dir, i);
		fd = open(m->flash_model[i].state, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0666);
		state = calloc(1u, size);
		if (fd < 0 || state == NULL) {
			snprintf(why, sizeof why, "%.300s, where the flash's bad blocks are kept: %s",
			         m->flash_model[i].state, strerror(errno));
			if (fd >= 0)
				close(fd);
			free(state);
			return why;
		}
		if (pread(fd, state, size, 0) != (ssize_t)size || memcmp(state, FLASH_MAGIC, 8u) != 0 ||
		    get_le(state + FLASH_PAGE, 4u) != m->flash_model[i].page ||
		    get_le(state + FLASH_BLOCK, 4u) != m->flash_model[i].block) {
			struct stat st;

			/* Only a file of its own is written over: an empty one, or a
			 * state of another geometry, whose blocks are not these. */
			if (fstat(fd, &st) != 0 || (st.st_size != 0 && memcmp(state, FLASH_MAGIC, 8u) != 0)) {
				snprintf(why, sizeof why, "%.380s is not a flash's state, and hull does not write over it",
				         m->flash_model[i].state);
				close(fd);
				free(state);
				return why;
			}
			memset(state, 0, size);
			memcpy(state, FLASH_MAGIC, 8u);
			put_le(state + FLASH_PAGE, 4u, m->flash_model[i].page);
			put_le(state + FLASH_BLOCK, 4u, m->flash_model[i].block);
			memset(state + FLASH_BLOCKS, '.', count);
		}
		put_le(state + FLASH_OPERATIONS, 8u, 0ull);
		put_le(state + FLASH_CUT, 8u, 0ull);
		for (unsigned long long b = 0ull; b < count; b++)
			if (state[FLASH_BLOCKS + b] == 'B' || state[FLASH_BLOCKS + b] == 'W' ||
			    state[FLASH_BLOCKS + b] == 'F')
				state[FLASH_BLOCKS + b] = '.';
		/* Flipping first, so that a block named bad or worn too is that. */
		mark_blocks(m->flash_model[i].flips, 'F', (char *)state + FLASH_BLOCKS, count);
		mark_blocks(m->flash_model[i].worn, 'W', (char *)state + FLASH_BLOCKS, count);
		mark_blocks(m->flash_model[i].bad, 'B', (char *)state + FLASH_BLOCKS, count);
		if (ftruncate(fd, (off_t)size) != 0 || pwrite(fd, state, size, 0) != (ssize_t)size) {
			snprintf(why, sizeof why, "%.380s: %s", m->flash_model[i].state, strerror(errno));
			close(fd);
			free(state);
			return why;
		}
		close(fd);
		free(state);
	}
	return NULL;
}

/* What became of each flash's (power_cut N), said on the run's stderr:
 * where in the flash it fell, or how many operations the run had, from
 * which a test takes every N there is. 1 where the power was cut. */
static int say_flash_cuts(hull_machine *m)
{
	int cut = 0;

	for (unsigned i = 0u; m->flash_modelled && i < m->flash_count; i++) {
		uint8_t state[64];
		char    said[300];
		int     length;
		int     fd = open(m->flash_model[i].state, O_RDONLY | O_CLOEXEC);

		if (fd < 0 || pread(fd, state, sizeof state, 0) != (ssize_t)sizeof state) {
			if (fd >= 0)
				close(fd);
			continue;
		}
		close(fd);
		if (get_le(state + FLASH_CUT, 8u) != 0ull) {
			unsigned long long at = get_le(state + FLASH_CUT_AT, 8u);

			cut = 1;
			length = snprintf(said, sizeof said,
			                  "hull: flash%u: power cut at operation %llu, half way through the %s at "
			                  "0x%llx, block %llu\n", i, get_le(state + FLASH_CUT, 8u),
			                  get_le(state + FLASH_CUT_ERASE, 4u) != 0ull ? "erase" : "program", at,
			                  at / m->flash_model[i].block);
		} else if (m->flash_model[i].cut != 0ull) {
			length = snprintf(said, sizeof said,
			                  "hull: flash%u: %llu operations, its power cut at %llu not reached\n", i,
			                  get_le(state + FLASH_OPERATIONS, 8u), m->flash_model[i].cut);
		} else
			continue;
		host->on_data(m->core, NULL, 2, (const uint8_t *)said, (size_t)length);
	}
	return cut;
}

static const char *read_flash(hull_machine *m, const hull_sexpr_doc *doc,
                              const hull_sexpr_form *machine)
{
	hull_sexpr_form entry;
	hull_sexpr_form item;

	if (!hull_access_find(doc, machine, "media", &entry))
		return NULL;
	hull_sexpr_child(doc, &entry, &item);
	while (hull_sexpr_next(doc, &item, &item)) {
		char       *type = hull_access_value(doc, &item, "type");
		char       *source = hull_access_value(doc, &item, "source");
		const char *wrong = NULL;
		struct stat st;

		if (type != NULL && strcmp(type, "emmc") == 0)
			wrong = read_emmc(m, doc, &item, source);
		else if (type == NULL || (strcmp(type, "nor") != 0 && strcmp(type, "nand") != 0))
			wrong = "a vm's medium is a raw flash, (type nor) or (type nand), or an eMMC, (type emmc)";
		else if (source == NULL || strncmp(source, "image:", 6u) != 0)
			wrong = "a flash's source is an image: file, its contents";
		else if (m->flash_count == HULL_QEMU_MAX_FLASH)
			wrong = "a machine has four raw flashes at most";
		else if (m->riscv64 || m->s390x || m->arm || m->ppc64le)
			wrong = "a raw flash is an x86 or arm64 machine's: phram over shared memory on a PCI bus";
		else {
			char *path = hull_access_path(doc, source + 6);

			if (path == NULL || stat(path, &st) != 0 || !S_ISREG(st.st_mode))
				wrong = "a flash's image: is no file here: make one, e.g. truncate -s 32M flash.img";
			else if (st.st_size < (off_t)1 << 20 || (st.st_size & (st.st_size - 1)) != 0)
				wrong = "a flash's image is a power of two in size, from 1 MiB, as ivshmem maps it";
			else
				wrong = read_flash_model(m, doc, &item, strcmp(type, "nand") == 0,
				                         (unsigned long long)st.st_size);
			if (wrong == NULL) {
				m->flash_path[m->flash_count] = path;
				m->flash_size[m->flash_count] = (unsigned long long)st.st_size;
				m->flash_count++;
			} else
				free(path);
		}
		free(type);
		free(source);
		if (wrong != NULL)
			return wrong;
	}
	return NULL;
}

/* (wake lan rtc): what powers the machine on again once its guest has
 * powered itself off (project.md section 4.11). */
static const char *read_wake(hull_machine *m, const hull_sexpr_doc *doc,
                             const hull_sexpr_form *machine)
{
	hull_sexpr_form entry;
	hull_sexpr_form item;

	if (!hull_access_find(doc, machine, "wake", &entry))
		return NULL;
	hull_sexpr_child(doc, &entry, &item);
	while (hull_sexpr_next(doc, &item, &item)) {
		if (hull_sexpr_is(doc, &item, "lan"))
			m->wake_lan = 1;
		else if (hull_sexpr_is(doc, &item, "rtc"))
			m->wake_rtc = 1;
		else
			return "(wake ...) is lan, rtc or both";
	}
	if ((m->wake_lan || m->wake_rtc) && m->hosted)
		return "(wake ...) is qemu's: a machine VirtualBox runs inside one powers off for good";
	if (m->wake_lan && m->segment_count == 0u)
		return "(wake lan) wakes by a magic packet on a segment, and the machine is on none: "
		       "(segments ...)";
	return NULL;
}

static const char *read_sleep(hull_machine *m, const hull_sexpr_doc *doc,
                              const hull_sexpr_form *machine)
{
	m->takes_input = hull_access_true(doc, machine, "stdin");
	m->sleep = hull_access_true(doc, machine, "sleep");
	if (!m->sleep)
		return NULL;
	if (m->arm64 || m->riscv64 || m->s390x || m->arm || m->ppc64le)
		return "(sleep true) is q35's ACPI S3: an arm64, riscv64, s390x, arm or ppc64le machine has no "
		       "sleep state";
	if (!m->block_root)
		return "(sleep true) wants (projection block): Linux's 9p and virtiofs cannot suspend, "
		       "so a root shared from the host would not come back";
	for (unsigned i = 0u; i < m->volume_count; i++)
		if (m->volume_block[i] == NULL)
			return "(sleep true) takes block volumes alone: a volume shared from the host "
			       "by 9p or virtiofs would not come back from a suspend";
	if (m->transport == 1)
		return "(sleep true) carries the agent on a virtio-serial port: a vsock is reset by a "
		       "suspend, so (transport vsock) cannot be kept";
	if (m->transport == 3)
		return "(sleep true) carries the agent on a virtio-serial port, not the UART";
	m->transport = 2;
	if (m->kernel_hull)
		return "(sleep true) needs a kernel built with suspend, which hull's own is not yet: "
		       "(kernel bundled) takes the host's";
	return NULL;
}

/* An x86_64 guest under TCG: HULL_TCG_X86_CPU, unless its libc was built
 * for x86-64-v3 or v4, which needs AVX2 to start at all (tcg.h says why). */

/* GNU_PROPERTY_X86_ISA_1_NEEDED of an ELF file, the x86-64 levels its
 * code needs as bits (1 baseline, 2 v2, 4 v3, 8 v4): 0 where it says none
 * or is not an x86_64 ELF file. Every length is checked: the file is the
 * guest's. */
static uint32_t isa_needed(int fd)
{
	Elf64_Ehdr header;
	uint8_t    notes[65536];

	if (pread(fd, &header, sizeof header, 0) != (ssize_t)sizeof header ||
	    memcmp(header.e_ident, ELFMAG, SELFMAG) != 0 || header.e_ident[EI_CLASS] != ELFCLASS64 ||
	    header.e_machine != EM_X86_64 || header.e_phentsize != sizeof(Elf64_Phdr) || header.e_phnum > 64u)
		return 0u;
	for (unsigned i = 0u; i < header.e_phnum; i++) {
		Elf64_Phdr ph;

		if (pread(fd, &ph, sizeof ph, (off_t)(header.e_phoff + i * sizeof ph)) != (ssize_t)sizeof ph)
			return 0u;
		if ((ph.p_type != PT_NOTE && ph.p_type != PT_GNU_PROPERTY) || ph.p_filesz > sizeof notes ||
		    pread(fd, notes, ph.p_filesz, (off_t)ph.p_offset) != (ssize_t)ph.p_filesz)
			continue;
		for (size_t at = 0u; at + 12u <= ph.p_filesz;) {
			uint32_t name_size, desc_size, type;
			size_t   desc;

			memcpy(&name_size, notes + at, 4u);
			memcpy(&desc_size, notes + at + 4u, 4u);
			memcpy(&type, notes + at + 8u, 4u);
			desc = at + 12u + ((name_size + 3u) & ~3u);
			if (name_size > ph.p_filesz || desc_size > ph.p_filesz || desc + desc_size > ph.p_filesz)
				break;
			if (type == NT_GNU_PROPERTY_TYPE_0 && name_size == 4u && memcmp(notes + at + 12u, "GNU", 4u) == 0)
				for (size_t p = desc; p + 8u <= desc + desc_size;) {
					uint32_t pr_type, pr_size;

					memcpy(&pr_type, notes + p, 4u);
					memcpy(&pr_size, notes + p + 4u, 4u);
					if (pr_size > desc_size || p + 8u + pr_size > desc + desc_size)
						break;
					if (pr_type == 0xc0008002u && pr_size >= 4u) {  /* GNU_PROPERTY_X86_ISA_1_NEEDED */
						uint32_t needed;

						memcpy(&needed, notes + p + 8u, 4u);
						return needed;
					}
					p += 8u + ((pr_size + 7u) & ~7u);
				}
			at = desc + ((desc_size + 3u) & ~3u);
		}
	}
	return 0u;
}

/* Where an x86_64 guest's libc is: Fedora's and RHEL's, then Debian's and
 * Ubuntu's, then Arch's. */
static const char *const guest_libc[] = {
	"usr/lib64/libc.so.6", "lib64/libc.so.6", "usr/lib/x86_64-linux-gnu/libc.so.6",
	"lib/x86_64-linux-gnu/libc.so.6", "usr/lib/libc.so.6", NULL
};

/* The guest's libc, opened: within a dir source's tree, resolved inside
 * it so that no link reaches the host's own; or a stored image's object,
 * found by path in its manifest, which mounts/<hex>.N.erofs names. -1
 * where neither has one. */
static int open_guest_libc(const hull_machine *m)
{
	if (m->composefs == NULL) {
		int root = open(m->root, O_PATH | O_DIRECTORY | O_CLOEXEC);
		int fd = -1;

		for (unsigned i = 0u; root >= 0 && fd < 0 && guest_libc[i] != NULL; i++) {
			struct open_how how = { .flags = O_RDONLY | O_CLOEXEC,
			                        .resolve = RESOLVE_IN_ROOT | RESOLVE_NO_MAGICLINKS };

			fd = (int)syscall(SYS_openat2, root, guest_libc[i], &how, sizeof how);
		}
		if (root >= 0)
			close(root);
		return fd;
	}
	const char *name = strrchr(m->composefs, '/');
	const char *mounts = strstr(m->composefs, "/mounts/");
	char        path[4400];
	int         fd = -1;
	struct stat st;
	uint8_t    *data;

	if (name == NULL || mounts == NULL || strlen(name + 1) < 64u)
		return -1;
	snprintf(path, sizeof path, "%.*s/manifests/sha256/%.64s", (int)(mounts - m->composefs), m->composefs,
	         name + 1);
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return -1;
	if (fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > (off_t)(256 << 20) ||
	    (data = malloc((size_t)st.st_size)) == NULL) {
		close(fd);
		return -1;
	}
	if (pread(fd, data, (size_t)st.st_size, 0) != (ssize_t)st.st_size) {
		free(data);
		close(fd);
		return -1;
	}
	close(fd);
	fd = -1;

	hull_manifest_file *files = NULL;
	uint32_t            count = 0u;

	if (hull_manifest_files(data, (size_t)st.st_size, &files, &count) == 0)
		for (unsigned i = 0u; fd < 0 && guest_libc[i] != NULL; i++) {
			const char               *want = guest_libc[i];
			const hull_manifest_file *file = hull_manifest_file_at(files, count, want, strlen(want));
			char                      hex[65];

			if (file == NULL)
				continue;
			for (unsigned b = 0u; b < 32u; b++)
				snprintf(hex + 2u * b, 3u, "%02x", file->digest[b]);
			snprintf(path, sizeof path, "%s/%.2s/%s", m->root, hex, hex);
			fd = open(path, O_RDONLY | O_CLOEXEC);
		}
	free(files);
	free(data);
	return fd;
}

/* Whether an x86_64 guest needs AVX: its libc built for x86-64-v3 or v4. */
static int guest_needs_avx(const hull_machine *m)
{
	int      fd = open_guest_libc(m);
	uint32_t needed = fd >= 0 ? isa_needed(fd) : 0u;

	if (fd >= 0)
		close(fd);
	return (needed & (4u | 8u)) != 0u;
}

/* J.1's `memory`, "2G" or "512M" or bytes, in MiB; 0 if it is not one. */
static const char *read_lines(hull_machine *m, const hull_sexpr_doc *doc,
                              const hull_sexpr_form *machine);

static const char *read_plan(hull_machine *m, const hull_sexpr_doc *doc)
{
	hull_sexpr_form top;
	hull_sexpr_form machine;
	hull_sexpr_form entry;
	hull_sexpr_form item;
	char           *text;
	int             more;

	if (!hull_sexpr_first(doc, &top) || !hull_access_find(doc, &top, "machine", &machine))
		return "the plan holds no machine";
	text = hull_access_value(doc, &top, "class");
	m->emu = text != NULL && strcmp(text, "emu") == 0;
	free(text);
	text = hull_access_value(doc, &top, "engine");
	m->hosted = text != NULL && strcmp(text, "virtualbox") == 0;
	free(text);
	/* The guest's arch: (arch ...), or the host's. One not the host's is
	 * emulated, which the planner gives only to emu (section 5.3); the
	 * host's own runs under KVM as a vm, on any host the engine boots on. */
	text = hull_access_value(doc, &machine, "arch");
	snprintf(m->arch, sizeof m->arch, "%s",
	         text == NULL || strcmp(text, "host") == 0 ? host_arch() : text);
	free(text);
	if (strcmp(m->arch, "amd64") != 0 && strcmp(m->arch, "arm64") != 0 &&
	    strcmp(m->arch, "riscv64") != 0 && strcmp(m->arch, "s390x") != 0 &&
	    strcmp(m->arch, "arm") != 0 && strcmp(m->arch, "ppc64le") != 0)
		return "the qemu engine runs an amd64, an arm64, a riscv64, an s390x, an arm or a ppc64le "
		       "machine";
	m->arm64 = strcmp(m->arch, "arm64") == 0;
	m->riscv64 = strcmp(m->arch, "riscv64") == 0;
	m->arm = strcmp(m->arch, "arm") == 0;
	m->s390x = strcmp(m->arch, "s390x") == 0;
	m->ppc64le = strcmp(m->arch, "ppc64le") == 0;
	if (strcmp(m->arch, host_arch()) != 0 && !m->emu)
		return "a machine of another arch than the host's is emulated: it runs under emu";

	text = hull_access_value(doc, &machine, "source");
	/* A composefs: source (section 3.2), a stored tree's image the
	 * frontend wrote to the store's mounts/: the root share is the
	 * store's objects, which the image's files redirect to, and the
	 * image's directory a share beside it, for the agent to mount. */
	if (text != NULL && strncmp(text, "composefs:", 10u) == 0 && text[10] != '\0') {
		char *slash;

		m->composefs = hull_access_path(doc, text + 10);
		free(text);
		if (m->composefs == NULL || (slash = strrchr(m->composefs, '/')) == NULL ||
		    slash - m->composefs < 7 || strncmp(slash - 7, "/mounts", 7u) != 0)
			return "a composefs source is an image in a store's mounts/";
		if ((m->root = malloc(strlen(m->composefs) + 32u)) == NULL)
			return "out of memory";
		snprintf(m->root, strlen(m->composefs) + 32u, "%.*s/objects/sha256",
		         (int)(slash - 7 - m->composefs), m->composefs);
	} else if (text == NULL || strncmp(text, "dir:", 4u) != 0 || text[4] == '\0') {
		free(text);
		return "the qemu engine runs only a dir or composefs source so far";
	} else {
		m->root = hull_access_path(doc, text + 4);
		free(text);
	}
	if (m->root == NULL)
		return "out of memory";
	if (m->emu && !m->arm64 && !m->riscv64 && !m->arm && !m->ppc64le && !m->s390x)
		m->x86_cpu = guest_needs_avx(m) ? "max" : HULL_TCG_X86_CPU;

	if (hull_access_find(doc, &machine, "security", &entry)) {
		m->readonly_root = hull_access_true(doc, &entry, "readonly_root");
		/* fs-verity (section 3.2): each file of a stored tree checked as
		 * it is read against the digest its composefs image pins, from
		 * the ext4 disk of its objects the frontend made beside the
		 * image, HEX.objects.ext4, there being none on the host. */
		if (hull_access_true(doc, &entry, "verity")) {
			size_t stem;

			if (m->composefs == NULL || (stem = strlen(m->composefs)) < 8u ||
			    strcmp(m->composefs + stem - 8u, ".2.erofs") != 0)
				return "(security (verity true)) checks a stored tree's files against its "
				       "composefs image: the source is not one";
			if ((m->verity_disk = malloc(stem + 16u)) == NULL)
				return "out of memory";
			snprintf(m->verity_disk, stem + 16u, "%.*s.objects.ext4", (int)(stem - 8u),
			         m->composefs);
			if (access(m->verity_disk, R_OK) != 0)
				return "(security (verity true)): the tree's objects disk is not beside its "
				       "image; the frontend makes it, from a stored source";
		}
	}
	text = hull_access_value(doc, &machine, "mutable");
	m->overlay = text != NULL && strcmp(text, "overlay") == 0;
	free(text);

	/* (layers ...) and (upper PATH): the overlay mounted host-side, in the
	 * user and mount namespace qemu runs in, and the merged tree the
	 * share, since the guest's overlayfs cannot take a 9p share as its
	 * upper (section 3.7). */
	if (hull_access_find(doc, &machine, "layers", &entry)) {
		hull_sexpr_child(doc, &entry, &item);
		for (more = hull_sexpr_next(doc, &item, &item); more;
		     more = hull_sexpr_next(doc, &item, &item)) {
			char *layer = hull_access_text(doc, &item);

			if (m->layer_count == MAX_VOLUMES || layer == NULL ||
			    strncmp(layer, "dir:", 4u) != 0) {
				free(layer);
				return "a layer is a dir: source, and there are at most 64";
			}
			m->layer_path[m->layer_count] = hull_access_path(doc, layer + 4);
			free(layer);
			if (m->layer_path[m->layer_count++] == NULL)
				return "a layer's path cannot be read";
		}
	}
	if ((text = hull_access_value(doc, &machine, "upper")) != NULL) {
		const char *slash;

		m->upper = hull_access_path(doc, text);
		free(text);
		if (m->upper == NULL || (m->upper_work = malloc(strlen(m->upper) + 16u)) == NULL)
			return "the upper's path cannot be read";
		slash = strrchr(m->upper, '/');
		if (slash == NULL)
			sprintf(m->upper_work, ".%s.hull-work", m->upper);
		else
			sprintf(m->upper_work, "%.*s/.%s.hull-work", (int)(slash - m->upper), m->upper,
			        slash + 1);
	}
	m->host_overlay = m->layer_count != 0u || m->upper != NULL;
	if (m->host_overlay && (!m->overlay || m->readonly_root))
		return "layers and an upper lie in an overlay: they need (mutable overlay) and a root "
		       "that is not read-only";

	/* (owners PATH): a stored tree's owners, given back in the merged tree
	 * host-side before qemu starts, which copies each file so given up
	 * into the overlay's tmpfs. A share in place, or the guest's own
	 * overlay over a read-only share, has no host-side tree to chown: so
	 * owners need the overlay qemu mounts, layers or an upper (section
	 * 4.11). The range those ids need is mapped from outside (below). */
	if ((text = hull_access_value(doc, &machine, "owners")) != NULL) {
		m->owners = hull_access_path(doc, text);
		free(text);
		if (m->owners == NULL)
			return "the owners' path cannot be read";
		if (!m->overlay || m->readonly_root || m->upper != NULL)
			return "owners are given in the overlay's tmpfs: (owners ...) needs (mutable "
			       "overlay), a root that is not read-only, and no kept (upper ...), where an "
			       "owner would be one on the user's disk";
		/* Chowned in the overlay qemu mounts host-side, so the overlay is
		 * host-side whenever owners are given, as it is with layers or an
		 * upper: a share in place, or the guest's own overlay over a
		 * read-only share, has no host tree to chown. */
		m->host_overlay = 1;
	}

	/* (export PATH): what the machine made of its tree, as a tar, owners as
	 * the guest gave them -- a 9p share of security_model=none chowns for
	 * real in qemu's namespace. Taken host-side from the merged tree, so the
	 * overlay is qemu's whenever there is an export, as with owners; in
	 * place the tree is the user's own directory already. */
	if ((text = hull_access_value(doc, &machine, "export")) != NULL) {
		m->export = hull_access_path(doc, text);
		free(text);
		if (m->export == NULL)
			return "the export's path cannot be read";
		if (!m->overlay || m->readonly_root)
			return "an export is of an overlay's tree: (export ...) needs (mutable overlay) and "
			       "a root that is not read-only";
		m->host_overlay = 1;
	}
	/* (projection block), section 3.9: the root an ext4 image of the
	 * directory, built as the machine starts, its writes the image's and
	 * gone with it -- so of a directory alone, under (mutable overlay),
	 * the planner refusing (mutable direct) without a writeback. */
	text = hull_access_value(doc, &machine, "projection");
	m->block_root = text != NULL && strcmp(text, "block") == 0;
	free(text);
	if (m->block_root && (m->layer_count != 0u || m->upper != NULL || m->export != NULL))
		return "a block projection's root is built from the directory and its owners: layers, "
		       "an upper and an export are a host-side overlay's";
	/* Owners go into its image (build_root_image), not a host-side
	 * overlay's tmpfs. */
	if (m->block_root)
		m->host_overlay = 0;
	/* (writeback sync-on-stop), section 3.9's rule 2: the image's tree
	 * written back over the directory once the guest has powered off
	 * clean (write_back()), which is what lets a block projection's
	 * machine write its directory in place. */
	text = hull_access_value(doc, &machine, "writeback");
	m->writeback = text != NULL && strcmp(text, "sync-on-stop") == 0;
	free(text);
	if (m->writeback && (!m->block_root || m->overlay || m->composefs != NULL))
		return "(writeback sync-on-stop) writes a block projection's image back to its "
		       "directory: it needs (projection block) and (mutable direct)";
	if ((m->arm64 || m->riscv64 || m->s390x || m->arm || m->ppc64le) && m->block_root)
		return "an arm64, riscv64, s390x, arm or ppc64le machine's root is a share: a block projection is "
		       "x86's so far";
	if (m->composefs != NULL && (m->block_root || m->host_overlay || m->owners != NULL))
		return "a composefs root is the image over the store's objects: a block projection, "
		       "layers, an upper, owners and an export are a directory's";

	/* (tuning (vm (kernel ...))): the kernel the vm boots, in place of the
	 * host's. vm's tuning applies under emu too (section 4), so the (vm ...)
	 * section carries it for both classes. "path:FILE" is a bring-your-own
	 * kernel on the user's disk; "image" is the image's own /hull/kernel
	 * (Appendix F), read at boot since the source is known only here where
	 * m->root is; "bundled" is the host's (below) and names no kernel. */
	if (hull_access_find(doc, &machine, "tuning", &entry) &&
	    hull_access_find(doc, &entry, "vm", &item) &&
	    (text = hull_access_value(doc, &item, "kernel")) != NULL) {
		if (strncmp(text, "path:", 5u) == 0 && text[5] != '\0') {
			m->kernel_path = hull_access_path(doc, text + 5);
			free(text);
			if (m->kernel_path == NULL)
				return "the kernel's path cannot be read";
		} else {
			m->kernel_image = strcmp(text, "image") == 0;
			m->kernel_fetched = strcmp(text, "fetched") == 0;
			m->kernel_hull = strcmp(text, "hull") == 0;
			free(text);
		}
	}

	/* (tuning (vm (profile ...))): micro is the key's default, and what it
	 * comes to is settled at the start (micro_fits()); full is a pin. */
	if (hull_access_find(doc, &machine, "tuning", &entry) &&
	    hull_access_find(doc, &entry, "vm", &item) &&
	    (text = hull_access_value(doc, &item, "profile")) != NULL) {
		m->profile_full = strcmp(text, "full") == 0;
		free(text);
	}
	/* (tuning (vm (firmware hal9001))): hal9001's PC firmware in
	 * SeaBIOS's place, a q35 machine's -bios; bios, the key's default, is
	 * qemu's own. */
	if (hull_access_find(doc, &machine, "tuning", &entry) &&
	    hull_access_find(doc, &entry, "vm", &item) &&
	    (text = hull_access_value(doc, &item, "firmware")) != NULL) {
		m->hal9001 = strcmp(text, "hal9001") == 0;
		free(text);
		if (m->hal9001 && (m->arm64 || m->riscv64 || m->s390x || m->arm || m->ppc64le))
			return "(firmware hal9001) is an x86 PC's ROM: an arm64, riscv64, s390x, arm or ppc64le "
			       "machine boots by its own";
		if (m->hal9001 && m->hosted)
			return "(firmware hal9001) is qemu's: a virtualbox machine boots by VirtualBox's EFI";
	}


	/* (tuning (qemu (transport ...))): how the agent is reached. */
	if (hull_access_find(doc, &machine, "tuning", &entry) &&
	    hull_access_find(doc, &entry, "qemu", &item) &&
	    (text = hull_access_value(doc, &item, "transport")) != NULL) {
		m->transport = strcmp(text, "vsock") == 0 ? 1 : strcmp(text, "serial") == 0 ? 2 :
		               strcmp(text, "uart") == 0 ? 3 : 0;
		free(text);
		/* The UART is the PC's, an ISA 16550 at ttyS0, which qemu's virt
		 * and s390-ccw-virtio have none of. */
		if (m->transport == 3 && (m->arm64 || m->riscv64 || m->s390x || m->arm || m->ppc64le))
			return "(transport uart) is a PC's ISA serial port: an arm64, riscv64, s390x or arm "
			       "machine has none, so its agent is reached by vsock or a virtio-serial port";
	}
	/* (tuning (qemu (iommu true))): an IOMMU the guest's kernel drives,
	 * q35's intel-iommu, so that its root may give a device to vfio-pci
	 * -- to a program in user space or a vm nested in it -- as a host's
	 * would, which software that drives devices so is tested against. */
	if (hull_access_find(doc, &machine, "tuning", &entry) &&
	    hull_access_find(doc, &entry, "qemu", &item) && hull_access_true(doc, &item, "iommu")) {
		if (m->arm64 || m->riscv64 || m->s390x || m->arm || m->ppc64le)
			return "(iommu true) is q35's intel-iommu: an arm64, riscv64, s390x, arm or ppc64le machine "
			       "has none of hull's";
		m->iommu = 1;
	}
	/* (tuning (qemu (share ...))): how a tree reaches the guest. The key's
	 * absence is auto, which follows hull's default and is settled at the
	 * start, the kernel being known there; 9p and virtiofs are pins. */
	m->share_auto = !m->hosted;
	if (hull_access_find(doc, &machine, "tuning", &entry) &&
	    hull_access_find(doc, &entry, "qemu", &item) &&
	    (text = hull_access_value(doc, &item, "share")) != NULL) {
		int wanted = strcmp(text, "virtiofs") == 0;

		m->share_auto = strcmp(text, "auto") == 0;
		free(text);
		/* virtio-fs carries FUSE in the guest's byte order, which
		 * virtiofsd reads as its own: a big-endian guest's every request
		 * is refused. 9p's wire is little-endian on every guest. */
		if (wanted && m->s390x)
			return "(share virtiofs) speaks FUSE in the guest's byte order, which virtiofsd "
			       "cannot read from a big-endian s390x guest: its shares go by 9p";
		if (wanted && open_flags(guest_arch(m)) != open_flags(host_arch()))
			return "(share virtiofs) gives the guest's open flags to virtiofsd as the host's, and "
			       "this guest's arch encodes them otherwise -- its O_DIRECT or O_LARGEFILE "
			       "is the host's O_DIRECTORY, and such an open fails: its shares go by 9p";
		/* qemu's TCG keeps a page's code translated, and knows the page
		 * has changed only where qemu or the guest wrote it. virtiofsd
		 * writes a file into the guest's memory from outside, so a page
		 * used again ran the code it had held: a second program started
		 * from a share ended on SIGSEGV, every time (2026-12-11). */
		if (wanted && m->emu)
			return "(share virtiofs) writes files into the guest's memory behind qemu's emulation, "
			       "which then runs what a page held before: under emu its shares go by 9p";
		if (wanted && (m->virtiofsd = hull_qemu_virtiofsd()) == NULL)
			return "(share virtiofs) needs virtiofsd with --translate-uid, and none is installed: "
			       "its package, or HULL_VIRTIOFSD naming the program";
	}

	if (m->kernel_image && m->composefs != NULL)
		return "(kernel image) reads the tree's /hull/kernel, which a composefs root holds as "
		       "a redirect: give the kernel by path";

	/* A guest has the PC's ports: four serial and three parallel. */
	{
		const char *why = hull_access_devices(doc, &machine, m->device, &m->device_count);
		unsigned    serial = 0u;
		unsigned    parallel = 0u;

		if (why != NULL)
			return why;
		int         rooted = 0;

		for (unsigned i = 0u; i < m->device_count; i++) {
			/* A port the user may not open, which hull-root makes again as
			 * the user's for qemu to open (section 7); a node has no
			 * device of a guest's to be, as without root. */
			if (m->device[i].root && m->device[i].kind == HULL_DEVICE_NODE)
				return "(devices (root (node ...))) has no device of a guest's to be: (serial ...) "
				       "or (parallel ...) under it gives one";
			rooted = rooted || m->device[i].root;
			serial += m->device[i].kind == HULL_DEVICE_SERIAL;
			parallel += m->device[i].kind == HULL_DEVICE_PARALLEL;
		}
		if (rooted && getuid() != 0 &&
		    !hull_access_root(doc, "devices.root", m->devices_root, sizeof m->devices_root))
			return "(devices (root ...)) needs root: hull's core run as root, or root mode "
			       "(--accept root:HASH, hull plan --root-hash); a udev rule or a group the "
			       "user is in gives a port rootless, under (devices ...)";
		if (serial > MAX_SERIAL)
			return "a vm has four serial ports: (devices (serial ...)) names more";
		if (parallel > MAX_PARALLEL)
			return "a vm has three parallel ports: (devices (parallel ...)) names more";
		if ((m->arm64 || m->riscv64 || m->s390x || m->arm || m->ppc64le) && m->device_count > 0u)
			return "an arm64, riscv64, s390x, arm or ppc64le machine has no host devices passed to it yet";
	}
	m->memory_mib = 512u;
	if ((text = hull_access_value(doc, &machine, "memory")) != NULL) {
		m->memory_mib = hull_size_mib(text);
		free(text);
		if (m->memory_mib < 64u)
			return "memory is not a size of 64M or more";
	}
	/* (guaranteed (cpus N) (memory SIZE)): qemu and passt in a cgroup of
	 * the machine's, its CPUs a partition of its own, its memory kept
	 * (engine/cgroup.c, as chroot's). The guest's memory is qemu's. */
	/* (benchmark ...) is (guaranteed ...) and the rest a measurement wants
	 * (bench.h), so one of them; read as the other is. */
	if (hull_access_find(doc, &machine, "benchmark", &entry)) {
		hull_sexpr_form other;

		if (hull_access_find(doc, &machine, "guaranteed", &other))
			return "(benchmark ...) is (guaranteed ...) and more: give one of them";
		m->benchmark = 1;
		if ((text = hull_access_value(doc, &entry, "clock")) != NULL) {
			m->counted_clock = strcmp(text, "instructions") == 0;
			free(text);
		}
		if (m->counted_clock && !m->emu)
			return "(benchmark (clock instructions)) is an emulated machine's, (backend emu): a vm's CPU "
			       "is the host's, and runs on the host's clock";
	}
	if (m->benchmark || hull_access_find(doc, &machine, "guaranteed", &entry)) {
		if ((text = hull_access_value(doc, &entry, "cpus")) != NULL) {
			m->guaranteed_cpus = (unsigned)strtoul(text, NULL, 10);
			free(text);
		}
		if ((text = hull_access_value(doc, &entry, "memory")) != NULL) {
			m->guaranteed_memory = (unsigned long long)hull_size_mib(text) << 20;
			free(text);
		}
		/* A partition takes its CPUs from every other process on the host,
		 * which the kernel lets root alone do: hull-root, where its listing
		 * names the user for it (section 7), the plan's hash given where
		 * one was accepted. */
		if (m->guaranteed_cpus != 0u)
			(void)hull_access_root(doc, "guaranteed.cpus", m->guaranteed_root, sizeof m->guaranteed_root);
	}
	/* One vCPU, or a benchmark's as many as the CPUs it holds, where the
	 * machine says no number of its own: a measurement on one of two
	 * CPUs held measures half of what was asked. */
	m->cpus = m->benchmark && m->guaranteed_cpus != 0u ? m->guaranteed_cpus : 1u;
	if ((text = hull_access_value(doc, &machine, "cpus")) != NULL) {
		m->cpus = (unsigned)strtoul(text, NULL, 10);
		free(text);
		if (m->cpus < 1u || m->cpus > 64u)
			return "cpus is not 1 to 64";
	}
	if (m->cpus > 64u)
		return "(benchmark (cpus N)) on a vm or emu is 1 to 64 CPUs, one vCPU each";
	/* emu.boot_limit: the seconds a guest under TCG may take to boot,
	 * five minutes where the plan says nothing, a slower host saying more. */
	m->boot_limit = m->emu ? EMU_BOOT_LIMIT : BOOT_LIMIT;
	if (m->emu && hull_access_find(doc, &machine, "tuning", &entry) &&
	    hull_access_find(doc, &entry, "emu", &item) &&
	    (text = hull_access_value(doc, &item, "boot_limit")) != NULL) {
		long n = strtol(text, NULL, 10);

		free(text);
		if (n < 1 || n > 86400)
			return "emu's boot_limit is seconds, at most a day's";
		m->boot_limit = n;
	}
	/* emu.cores_scale over-provisions vCPUs against TCG's cost (5.3). */
	if (m->emu && hull_access_find(doc, &machine, "tuning", &entry) &&
	    hull_access_find(doc, &entry, "emu", &item) &&
	    (text = hull_access_value(doc, &item, "cores_scale")) != NULL) {
		double scale = strtod(text, NULL);

		free(text);
		if (scale <= 0.0 || scale > 16.0)
			return "emu's cores_scale is not above 0 and at most 16";
		m->cpus = (unsigned)((double)m->cpus * scale + 0.5);
		if (m->cpus < 1u)
			m->cpus = 1u;
	}

	if (hull_access_find(doc, &machine, "volumes", &entry)) {
		hull_sexpr_child(doc, &entry, &item);
		for (more = hull_sexpr_next(doc, &item, &item); more;
		     more = hull_sexpr_next(doc, &item, &item)) {
			char       *block     = hull_access_value(doc, &item, "block");
			char       *host_path = block != NULL ? block : hull_access_value(doc, &item, "host");
			char       *mode      = hull_access_value(doc, &item, "mode");
			const char *why;

			if (m->volume_count == MAX_VOLUMES) {
				free(host_path);
				free(mode);
				return "there are too many volumes";
			}
			unsigned    i = m->volume_count++;

			m->volume_guest[i] = hull_access_value(doc, &item, "guest");
			m->volume_readonly[i] = mode != NULL && strcmp(mode, "ro") == 0;
			free(mode);
			if ((why = hull_access_stack(doc, &item, m->volume_readonly[i],
			                             &m->volume_stack[i])) != NULL) {
				free(host_path);
				return why;
			}
			/* A stack is shared from where it is staged, in the machine's
			 * directory, which spawn() names. */
			if (m->volume_stack[i].count > 0u) {
				m->staged = 1;
				free(host_path);
				continue;
			}
			m->volume_host[i] = host_path != NULL ? hull_access_path(doc, host_path) : NULL;
			free(host_path);
			if (m->volume_host[i] == NULL)
				return "a volume is missing its host path";
			/* An image is a drive the guest mounts, so the guest
			 * needs its filesystem's module: known here, from the
			 * image, rather than found by trying them there. */
			if (block != NULL &&
			    (m->volume_block[i] = hull_access_filesystem(m->volume_host[i], NULL)) == NULL)
				return "a volume's block is not an image of a filesystem the guest mounts: "
				       "ext2, 3 or 4, xfs, btrfs, vfat, iso9660, squashfs or erofs, the "
				       "filesystem at its first byte and not a disk of partitions";
			/* A file, a configuration's mostly: a share is a directory,
			 * so it is given one, staged as a stack is, and the agent
			 * told to mount what is in it. */
			if (block == NULL) {
				struct stat st;

				if (stat(m->volume_host[i], &st) == 0 && S_ISREG(st.st_mode)) {
					m->volume_file[i] = 1;
					m->staged = 1;
				}
			}
		}
	}

	/* (network none) is a machine with no NIC, lo alone in the guest; a
	 * vm shares no host network to give (network host). */
	/* (display window|vnc): a screen, keyboard and mouse, the guest's
	 * own virtio-gpu and virtio-input, shown by qemu's SDL window on the
	 * X display the run gave, or by VNC at the machine's address, port
	 * 5900, as a pc machine's are (section 5.0). */
	if ((text = hull_access_value(doc, &machine, "display")) != NULL) {
		hull_sexpr_form top;
		hull_sexpr_form screen;

		m->screen = 1;
		m->vnc = strcmp(text, "vnc") == 0;
		m->local = strcmp(text, "local") == 0;
		free(text);
		if (!m->vnc && !m->local && (!hull_sexpr_first(doc, &top) ||
		                !hull_access_find(doc, &top, "screen", &screen) ||
		                (m->x_display = hull_access_value(doc, &screen, "display")) == NULL))
			return "(display window) needs an X display, and the run gave none: DISPLAY is not "
			       "set where hull ran";
		if (!m->vnc && !m->local)
			m->xauthority = hull_access_value(doc, &screen, "xauthority");
		if (m->s390x)
			return "(display ...) is a virtio-gpu, which an s390x machine has none of here";
	}
	/* (tuning (qemu (gpu virgl|venus))): its GPU's 3D, the host's own GPU
	 * shared: virgl forwards OpenGL, Venus Vulkan, through virglrenderer
	 * to the host's driver; the guest needs Mesa's virgl or Venus driver. */
	{
		hull_sexpr_form tuning;
		hull_sexpr_form qemu_tuning;

		if (hull_access_find(doc, &machine, "tuning", &tuning) &&
		    hull_access_find(doc, &tuning, "qemu", &qemu_tuning) &&
		    (text = hull_access_value(doc, &qemu_tuning, "gpu")) != NULL) {
			m->gpu = strcmp(text, "venus") == 0 ? 2 : strcmp(text, "virgl") == 0 ? 1 : 0;
			free(text);
			if (m->gpu != 0 && !m->screen)
				return "(gpu virgl) and (gpu venus) are a screen's 3D: the machine needs "
				       "(display window) or (display vnc), or (display local)";
		}
		/* (sound virtio): virtio-sound, which Linux drives since 5.13,
		 * heard on this host where the screen is shown here -- (display
		 * window) or (display local) -- and silent by VNC, as a pc's.
		 * Not Intel HD Audio: a Debian 13 guest found no codec on qemu's
		 * intel-hda or ich9-intel-hda with hda-duplex ("Cannot probe
		 * codecs, giving up"), measured 2026-11-14. */
		if (hull_access_find(doc, &machine, "tuning", &tuning) &&
		    hull_access_find(doc, &tuning, "qemu", &qemu_tuning) &&
		    (text = hull_access_value(doc, &qemu_tuning, "sound")) != NULL) {
			m->sound = strcmp(text, "virtio") == 0;
			free(text);
			if (m->sound && !m->screen)
				return "(sound virtio) is a screen's machine's, heard where it is shown: the "
				       "machine needs (display ...)";
		}
	}
	/* (audio (log PATH) (record DIR)), each against the spec's directory:
	 * a virtio sound card, played to nothing where no screen shows it. */
	{
		hull_sexpr_form audio;

		if (hull_access_find(doc, &machine, "audio", &audio)) {
			char *log = hull_access_value(doc, &audio, "log");
			char *record = hull_access_value(doc, &audio, "record");

			m->audio_wanted = 1;
			m->sound = 1;
			m->audio_log = log != NULL ? hull_access_path(doc, log) : NULL;
			m->audio_record = record != NULL ? hull_access_path(doc, record) : NULL;
			free(log);
			free(record);
			if ((log != NULL && m->audio_log == NULL) || (record != NULL && m->audio_record == NULL))
				return "the audio log's or recording's path cannot be read";
		}
	}
	text = hull_access_value(doc, &machine, "network");
	m->no_network = text != NULL && strcmp(text, "none") == 0;
	m->bridge     = text != NULL && strcmp(text, "bridge") == 0;
	free(text);
	/* (network bridge): a tap on a host bridge, which only root may put
	 * there: a core run as root makes it, as chroot's veth, or in root
	 * mode hull-root does and hands it over (section 7). */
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
		if (!m->bridge_own && if_nametoindex(m->bridge_name) == 0)
			return "(bridge NAME) names no interface on the host";
	}
	if (m->no_network && hull_access_find(doc, &machine, "ports", &entry))
		return "ports need the machine's network, which (network none) has not";

	/* A NIC each, after passt's, on the core's switch. */
	if (hull_access_find(doc, &machine, "segments", &entry)) {
		hull_sexpr_child(doc, &entry, &item);
		for (more = hull_sexpr_next(doc, &item, &item); more;
		     more = hull_sexpr_next(doc, &item, &item)) {
			if (m->segment_count == MAX_SEGMENTS)
				return "there are too many segments";
			if ((m->segment[m->segment_count++] = hull_access_segment_name(doc, &item)) == NULL)
				return "a segment's name is not text";
		}
	}

	/* (modem mbim): a USB MBIM modem, hull's own, on the guest's xHCI;
	 * (modem at), an AT tty and ECM there. */
	if ((text = hull_access_value(doc, &machine, "modem")) != NULL) {
		m->modem = strcmp(text, "mbim") == 0 ? 1 : strcmp(text, "at") == 0 ? 2 : 0;
		free(text);
		if (m->arm64 || m->riscv64 || m->s390x || m->arm || m->ppc64le)
			return "a modem is an x86 machine's USB device yet";
	}
	/* (wifi (air NAME) (radios N)): hwsim's radios on an air of the core's,
	 * a segment air-NAME after the plan's (section 8, Airs), which the
	 * agent is the medium of. */
	if (hull_access_find(doc, &machine, "wifi", &entry) &&
	    (text = hull_access_value(doc, &entry, "air")) != NULL) {
		char name[80];

		if (m->segment_count == MAX_SEGMENTS) {
			free(text);
			return "there are too many segments for an air too";
		}
		snprintf(name, sizeof name, "air-%.60s", text);
		free(text);
		m->air = strdup(name);
		m->air_at = m->segment_count;
		m->segment[m->segment_count++] = strdup(name);
		if (m->air == NULL || m->segment[m->segment_count - 1u] == NULL)
			return "out of memory";
		m->air_radios = 1u;
		if ((text = hull_access_value(doc, &entry, "radios")) != NULL) {
			m->air_radios = (unsigned)strtoul(text, NULL, 10);
			free(text);
			if (m->air_radios < 1u || m->air_radios > 8u)
				return "(wifi (radios N)) is 1 to 8";
		}
	}
	/* (bluetooth (air NAME)): a Bluetooth LE controller of the agent's on
	 * an air, the wifi's segment where they name the same one, so that a
	 * machine is on an air once (section 8.3, Bluetooth). */
	if (hull_access_find(doc, &machine, "bluetooth", &entry) &&
	    (text = hull_access_value(doc, &entry, "air")) != NULL) {
		char name[80];

		snprintf(name, sizeof name, "air-%.60s", text);
		free(text);
		if ((m->ble = strdup(name)) == NULL)
			return "out of memory";
		if (m->air != NULL && strcmp(m->air, name) == 0) {
			m->ble_at = m->air_at;
		} else {
			if (m->segment_count == MAX_SEGMENTS)
				return "there are too many segments for an air too";
			m->ble_at = m->segment_count;
			if ((m->segment[m->segment_count++] = strdup(name)) == NULL)
				return "out of memory";
		}
	}
	/* (wpan (air NAME) (channel N)): an IEEE 802.15.4 radio, hwsim's
	 * wpan0, the agent its air; on the wifi's or Bluetooth's NIC where
	 * they name the same air (section 8.4, 802.15.4). */
	if (hull_access_find(doc, &machine, "wpan", &entry) &&
	    (text = hull_access_value(doc, &entry, "air")) != NULL) {
		char name[80];

		snprintf(name, sizeof name, "air-%.60s", text);
		free(text);
		if ((m->wpan = strdup(name)) == NULL)
			return "out of memory";
		m->wpan_channel = 11u;
		if ((text = hull_access_value(doc, &entry, "channel")) != NULL) {
			m->wpan_channel = (unsigned)strtoul(text, NULL, 10);
			free(text);
			if (m->wpan_channel < 11u || m->wpan_channel > 26u)
				return "(wpan (channel N)) is one of 2.4 GHz's, 11 to 26";
		}
		if (m->air != NULL && strcmp(m->air, name) == 0) {
			m->wpan_at = m->air_at;
		} else if (m->ble != NULL && strcmp(m->ble, name) == 0) {
			m->wpan_at = m->ble_at;
		} else {
			if (m->segment_count == MAX_SEGMENTS)
				return "there are too many segments for an air too";
			m->wpan_at = m->segment_count;
			if ((m->segment[m->segment_count++] = strdup(name)) == NULL)
				return "out of memory";
		}
	}

	/* The machine's address, which the core gives every plan: its ports
	 * are on it, and its segment NICs' MACs are drawn from it. */
	text = hull_access_value(doc, &top, "address");
	if (text != NULL && strlen(text) < sizeof m->address_text &&
	    inet_pton(AF_INET, text, &m->address) == 1)
		snprintf(m->address_text, sizeof m->address_text, "%s", text);
	free(text);
	if (m->segment_count != 0u && m->address_text[0] == '\0')
		return "the plan gives its segments no address to draw a MAC from";
	{
		const char *why = read_lines(m, doc, &machine);

		if (why != NULL)
			return why;
	}
	/* Its tap is named for its 127.107.x.y, which the core keeps unique,
	 * and on hull0 its address is drawn from it as chroot's is. */
	if (m->bridge) {
		unsigned a, b, x, y;

		if (sscanf(m->address_text, "%u.%u.%u.%u", &a, &b, &x, &y) != 4)
			return "the plan gives the machine no address to name its tap for";
		snprintf(m->tap, sizeof m->tap, "hv%u.%u", x, y);
		if (m->bridge_own && hull_hostnet_address(m->address_text, m->bridge_address) != 0)
			return "the plan gives the machine no 127.107 address to draw its bridge's from";
	}
	if (hull_access_find(doc, &machine, "ports", &entry)) {
		if (m->address_text[0] == '\0')
			return "the plan gives its ports no address";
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

	{
		char *disconnect = hull_access_value(doc, &machine, "on_disconnect");

		m->keep = disconnect != NULL && strcmp(disconnect, "keep") == 0;
		free(disconnect);
	}
	/* A segment is the core's switch, which goes with the core. */
	if (m->keep && m->segment_count != 0u)
		return "a machine on a segment cannot outlive the core, whose switch the segment is: "
		       "(on_disconnect keep) and (segments ...) do not go together";
	/* A UART never says its host has gone, so the agent could not tell a
	 * core taken away from one still there. */
	if (m->transport == 3 && m->keep)
		return "(on_disconnect keep) needs a channel that says when its host goes: "
		       "(transport uart) does not";

	/* The spec the agent applies is the plan's own (machine ...). */
	m->spec_length = machine.extent;
	m->spec = malloc(m->spec_length);
	if (m->spec == NULL)
		return "out of memory";
	memcpy(m->spec, doc->data + machine.offset, m->spec_length);
	/* The segments hull addresses, and their names, which the agent
	 * places in the guest as the engine is given them. */
	if (hull_access_find(doc, &top, "names", &entry)) {
		m->names_length = entry.extent;
		if ((m->names = malloc(m->names_length)) == NULL)
			return "out of memory";
		memcpy(m->names, doc->data + entry.offset, m->names_length);
	}
	{
		const char *reason = read_secrets(m, doc, &machine);

		if (reason != NULL)
			return reason;
	}
	{
		const char *reason = read_sleep(m, doc, &machine);

		if (reason == NULL)
			reason = read_wake(m, doc, &machine);
		if (reason != NULL)
			return reason;
	}
	{
		const char *reason = read_flash(m, doc, &machine);

		if (reason != NULL)
			return reason;
	}
	return read_ssh(m, doc);
}

/* --- the initramfs ------------------------------------------------------- */

typedef struct archive {
	FILE    *file;
	unsigned inode;
	int      failed;
} archive;

static void pad4(archive *a, size_t n)
{
	static const char zeros[4];

	if (n % 4u != 0u && fwrite(zeros, 1u, 4u - n % 4u, a->file) != 4u - n % 4u)
		a->failed = 1;
}

/* One newc entry; the kernel's initramfs reader wants no more than this. */
static void entry(archive *a, const char *name, unsigned mode, unsigned rdev_major,
                  unsigned rdev_minor, const uint8_t *data, size_t length)
{
	size_t name_size = strlen(name) + 1u;

	if (fprintf(a->file,
	            "070701%08X%08X%08X%08X%08X%08X%08zX%08X%08X%08X%08X%08zX%08X",
	            ++a->inode, mode, 0u, 0u, 1u, 0u, length, 0u, 0u, rdev_major, rdev_minor,
	            name_size, 0u) < 0 ||
	    fwrite(name, 1u, name_size, a->file) != name_size)
		a->failed = 1;
	pad4(a, 110u + name_size);
	if (length > 0u && fwrite(data, 1u, length, a->file) != length)
		a->failed = 1;
	pad4(a, length);
}

static uint8_t *slurp(const char *path, size_t *length)
{
	FILE    *file = fopen(path, "rb");
	uint8_t *data = NULL;
	long     size;

	if (file == NULL)
		return NULL;
	if (fseek(file, 0, SEEK_END) == 0 && (size = ftell(file)) >= 0 && fseek(file, 0, SEEK_SET) == 0 &&
	    (data = malloc((size_t)size + 1u)) != NULL) {
		if (fread(data, 1u, (size_t)size, file) != (size_t)size) {
			free(data);
			data = NULL;
		} else {
			*length = (size_t)size;
		}
	}
	fclose(file);
	return data;
}

/* The modules the agent needs, with what modules.dep says each needs,
 * dependencies first: relative paths under /lib/modules/<release>. */
typedef struct module_list {
	char    *path[MAX_MODULES];
	unsigned count;
} module_list;

static int listed(const module_list *list, const char *path)
{
	for (unsigned i = 0u; i < list->count; i++)
		if (strcmp(list->path[i], path) == 0)
			return 1;
	return 0;
}

static int add_module(module_list *list, const char *path)
{
	if (listed(list, path))
		return 1;
	if (list->count == MAX_MODULES || (list->path[list->count] = strdup(path)) == NULL)
		return 0;
	list->count++;
	return 1;
}

/* A module's name as modules.alias and modules.dep's path each spell it,
 * which differ in `-` and `_`: whether they are the same. */
static int same_module(const char *a, size_t length, const char *b)
{
	size_t i = 0u;

	for (; i < length && b[i] != '\0'; i++)
		if (a[i] != b[i] && !((a[i] == '-' || a[i] == '_') && (b[i] == '-' || b[i] == '_')))
			return 0;
	return i == length && b[i] == '\0';
}

/* The agent's modules, then `extra`'s, a machine's devices' drivers. One
 * of `extra` led by '?' is a soft dependency, which modprobe would have
 * found through modules.softdep and an alias, and the guest has no
 * modprobe: taken where the host has it as a module, and passed over
 * where it does not, built in or not there at all. */
/* Whether `modules` has `wanted` built into the kernel, by modules.builtin. */
static int built_in(const char *modules, const char *wanted)
{
	char  path[4400];
	char  text[1024];
	int   found = 0;
	FILE *file;

	snprintf(path, sizeof path, "%s/modules.builtin", modules);
	if ((file = fopen(path, "re")) == NULL)
		return 0;
	while (!found && fgets(text, sizeof text, file) != NULL) {
		const char *name = strrchr(text, '/');
		const char *ko = name != NULL ? strstr(name, ".ko") : NULL;

		found = ko != NULL && same_module(name + 1, (size_t)(ko - name - 1), wanted);
	}
	fclose(file);
	return found;
}

static const char *find_modules(const char *modules, const char *const *extra,
                                unsigned extra_count, int with_base, module_list *list)
{
	static const char *const base[] = { "9p", "9pnet_virtio", "vmw_vsock_virtio_transport",
	                                    "virtio_net", "overlay", "?virtio-rng", "?virtiofs" };
	const char *wanted[sizeof base / sizeof base[0] + MAX_MODULES];
	unsigned    wanted_count = 0u;
	char        path[512];
	char       *dep;
	char       *lines[8192];
	unsigned    count = 0u;
	size_t      length = 0u;
	const char *reason = NULL;

	snprintf(path, sizeof path, "%s/modules.dep", modules);
	dep = (char *)slurp(path, &length);
	if (dep == NULL)
		return "the host kernel's modules.dep cannot be read";
	dep[length] = '\0';
	for (char *line = strtok(dep, "\n"); line != NULL && count < 8192u; line = strtok(NULL, "\n"))
		lines[count++] = line;
	for (unsigned i = 0u; with_base && i < sizeof base / sizeof base[0]; i++)
		wanted[wanted_count++] = base[i];
	for (unsigned i = 0u; i < extra_count && wanted_count < sizeof wanted / sizeof wanted[0]; i++)
		wanted[wanted_count++] = extra[i];
	for (unsigned w = 0u; w < wanted_count && reason == NULL; w++) {
		int      soft = wanted[w][0] == '?';
		unsigned i;

		/* A line is `path: dependency...`; the module's name is the
		 * path's last part up to ".ko". */
		for (i = 0u; i < count; i++) {
			const char *colon = strchr(lines[i], ':');
			const char *name;
			const char *ko;

			if (colon == NULL)
				continue;
			for (name = colon; name > lines[i] && name[-1] != '/'; name--)
				;
			ko = strstr(name, ".ko");
			if (ko != NULL && ko < colon &&
			    same_module(name, (size_t)(ko - name), wanted[w] + soft))
				break;
		}
		if (i == count && (soft || built_in(modules, wanted[w])))
			continue;
		if (i == count) {
			static __thread char lacks[200];

			snprintf(lacks, sizeof lacks, with_base && w < sizeof base / sizeof base[0] ?
			         "the guest's kernel has no %s module, which every vm of hull's needs" :
			         "the guest's kernel has no %s module, which a device of (devices ...) needs",
			         wanted[w]);
			reason = lacks;
			break;
		}
		{
			char     copy[2048];
			char    *deps[MAX_MODULES];
			char    *colon;
			unsigned n = 0u;

			snprintf(copy, sizeof copy, "%s", lines[i]);
			/* A line longer than the copy may have lost its colon. */
			if ((colon = strchr(copy, ':')) == NULL) {
				reason = "a line of the kernel's modules.dep is too long to read";
				break;
			}
			*colon = '\0';
			for (char *word = strtok(colon + 1, " "); word != NULL && n < MAX_MODULES;
			     word = strtok(NULL, " "))
				deps[n++] = word;
			/* modprobe loads the last listed first. */
			while (n > 0u && reason == NULL)
				if (!add_module(list, deps[--n]))
					reason = "too many modules";
			if (reason == NULL && !add_module(list, copy))
				reason = "too many modules";
		}
	}
	free(dep);
	return reason;
}

/* Why the kernel of `modules`, a /lib/modules/RELEASE, boots no vm of hull's:
 * a module it was built without, as Debian's cloud kernel has no 9p. NULL
 * where it does. */
const char *hull_qemu_kernel_lacks(const char *modules)
{
	module_list list = { 0 };
	const char *reason = find_modules(modules, NULL, 0u, 1, &list);

	for (unsigned i = 0u; i < list.count; i++)
		free(list.path[i]);
	return reason;
}

/* The agent for a guest of `arch`, beside the hull binary that is
 * running: hull-agent where the guest is the host's arch, the one `make`
 * built natively, else hull-agent-ARCH, built by that arch's cross
 * compiler. */
static int agent_path(char *out, size_t cap, const char *arch)
{
	char    self[PATH_MAX];
	ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1u);
	char   *slash;

	if (n <= 0)
		return 0;
	self[n] = '\0';
	slash = strrchr(self, '/');
	if (slash == NULL)
		return 0;
	*slash = '\0';
	if (strcmp(arch, host_arch()) == 0)
		return snprintf(out, cap, "%s/hull-agent", self) < (int)cap;
	return snprintf(out, cap, "%s/hull-agent-%s", self, arch) < (int)cap;
}

/* The release a bzImage carries, for finding its modules on the host. The
 * boot protocol keeps a pointer to the version string at offset 0x20E, into
 * the setup area at that pointer plus 0x200, a NUL-terminated
 * "<release> (builder) #n ..." whose first token is the release. Returns 0
 * where the file carries none, in which case the kernel is taken to have its
 * guest drivers built in (Appendix F) and no modules are loaded. */
static int kernel_release(const char *image, char *out, size_t cap)
{
	uint8_t  head[0x210];
	FILE    *file = fopen(image, "rb");
	unsigned ptr;
	char     line[256];
	size_t   i;

	if (file == NULL)
		return 0;
	if (fread(head, 1u, sizeof head, file) != sizeof head) {
		fclose(file);
		return 0;
	}
	ptr = (unsigned)head[0x20E] | ((unsigned)head[0x20F] << 8);
	if (ptr == 0u || fseek(file, (long)ptr + 0x200, SEEK_SET) != 0 ||
	    fgets(line, sizeof line, file) == NULL) {
		fclose(file);
		return 0;
	}
	fclose(file);
	for (i = 0u; line[i] != '\0' && line[i] != ' ' && line[i] != '\n' && i + 1u < cap; i++)
		out[i] = line[i];
	out[i] = '\0';
	return i > 0u;
}

/* The bytes `root`'s tree takes, roughly: each entry's blocks and an
 * inode's worth, for sizing the image it is built into. */
static unsigned long long tree_bytes(const char *root, unsigned depth)
{
	DIR               *dir = depth < 64u ? opendir(root) : NULL;
	struct dirent     *entry;
	unsigned long long total = 4096u;

	while (dir != NULL && (entry = readdir(dir)) != NULL) {
		char        path[4200];
		struct stat st;

		if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
			continue;
		snprintf(path, sizeof path, "%s/%s", root, entry->d_name);
		if (lstat(path, &st) != 0)
			continue;
		total += (unsigned long long)st.st_blocks * 512u + 4096u;
		if (S_ISDIR(st.st_mode))
			total += tree_bytes(path, depth + 1u);
	}
	if (dir != NULL)
		closedir(dir);
	return total;
}

/* A sleeping machine's swap.img, as large as its memory and a page more,
 * so that a hibernation image always fits, sparse and given mkswap's
 * header, version 1 of a 4 KiB page: the guest's agent turns it on. */
static const char *make_swap(hull_machine *m)
{
	char           path[4300];
	unsigned char  page[4096] = { 0 };
	uint32_t       version = 1u;
	uint32_t       last = (uint32_t)((uint64_t)m->memory_mib * 256u);
	int            fd;
	int            good;

	snprintf(path, sizeof path, "%s/swap.img", m->dir);
	if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600)) < 0)
		return "the swap's image cannot be made";
	/* The guest's order, an x86's (sleep is q35's alone): little-endian,
	 * whatever the host's. */
	for (unsigned i = 0u; i < 4u; i++) {
		page[1024 + i] = (unsigned char)(version >> (8u * i));
		page[1028 + i] = (unsigned char)(last >> (8u * i));
	}
	if (getrandom(page + 1036, 16u, 0) != 16)
		memset(page + 1036, 0x5a, 16u);
	memcpy(page + 4086, "SWAPSPACE2", 10u);
	good = pwrite(fd, page, sizeof page, 0) == (ssize_t)sizeof page &&
	       ftruncate(fd, (off_t)(last + 1u) * 4096) == 0;
	close(fd);
	return good ? NULL : "the swap's image cannot be written";
}

/* Whether the guest wrote a hibernation image to its swap before its
 * qemu ended: the kernel's swsusp signature in place of mkswap's. */
static int hibernated(const hull_machine *m)
{
	char path[4300];
	char sig[10];
	int  fd;
	int  yes;

	snprintf(path, sizeof path, "%s/swap.img", m->dir);
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return 0;
	yes = pread(fd, sig, sizeof sig, 4086) == (ssize_t)sizeof sig &&
	      memcmp(sig, "S1SUSPEND", 9u) == 0;
	close(fd);
	return yes;
}

/* (projection block): root.img in the machine's directory, an ext4 image
 * of the directory by mke2fs -d, as the user, which reads the tree as
 * files and needs no mount. Its UUID, hash seed and time are fixed, and
 * mke2fs takes the tree in sorted order, so one tree gives one image's
 * bytes (section 3.9's rule 1), measured on two copies made in opposite
 * orders. Sized for the tree and a quarter again, and 256 MiB for what
 * the machine writes, sparse. NULL, or why in m->detail. */
static int export_sink(void *context, const uint8_t *data, size_t n);

static const char *build_root_image(hull_machine *m)
{
	static const char *const uuid = "68756c6c-726f-6f74-0000-000000000001";
	const char        *mke2fs = access("/usr/sbin/mke2fs", X_OK) == 0 ? "/usr/sbin/mke2fs" :
	                            access("/sbin/mke2fs", X_OK) == 0 ? "/sbin/mke2fs" : NULL;
	unsigned long long bytes = tree_bytes(m->root, 0u);
	char               image[4300];
	char               tar[4300];
	char               size[32];
	char               seed[80];

	if (mke2fs == NULL) {
		snprintf(m->detail, sizeof m->detail, "(projection block) builds its image with mke2fs, "
		         "which is not installed (e2fsprogs)");
		return m->detail;
	}
	snprintf(image, sizeof image, "%s/root.img", m->dir);
	snprintf(tar, sizeof tar, "%s/root.tar", m->dir);
	snprintf(size, sizeof size, "%lluk", (bytes + bytes / 4u + (256ull << 20)) / 1024u);
	snprintf(seed, sizeof seed, "hash_seed=%s", uuid);
	/* From a tar of the tree as the machine sees it, not the directory:
	 * mke2fs -d of a directory keeps the disk's owners, the user's uid,
	 * where a shared tree shows the guest the user's files as root's;
	 * and a stored tree's (owners ...) go into the tar, which mke2fs
	 * takes since e2fsprogs 1.47.1, setuid bits and all. A file, beside
	 * the image and gone once it is built: mke2fs takes a FIFO for a
	 * directory, measured, so the tree is held twice for that while. */
	{
		char            *data = NULL;
		hull_tree_owner *owners = NULL;
		size_t           count = 0u;
		const char      *why = m->owners != NULL ?
		                       hull_tree_owners_read(m->owners, &data, &owners, &count) : NULL;
		int              fd = why == NULL ?
		                      open(tar, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600) : -1;
		int              made;

		if (why == NULL && fd < 0)
			why = strerror(errno);
		made = fd >= 0 && hull_tree_tar_rooted(m->root, owners, count, export_sink, &fd, m->detail,
		                                       sizeof m->detail) == 0;
		if (fd >= 0 && close(fd) != 0)
			made = 0;
		free(owners);
		free(data);
		if (!made) {
			if (why != NULL)
				snprintf(m->detail, sizeof m->detail, "the root's tar: %s", why);
			unlink(tar);
			return m->detail;
		}
	}
	{
		const char *argv[] = { "env", "E2FSPROGS_FAKE_TIME=1", mke2fs, "-q", "-F", "-t", "ext4",
		                       "-U", uuid, "-E", seed, "-d", tar, image, size, NULL };
		char        said[400];
		int         status = hull_hostnet_run(argv, said, sizeof said);

		unlink(tar);
		if (status != 0) {
			said[strcspn(said, "\n")] = '\0';
			snprintf(m->detail, sizeof m->detail, "the root's image could not be built: %s",
			         said);
			return m->detail;
		}
	}
	return NULL;
}

/* The release under `dir`, a modules-hull-arm64/lib/modules, that
 * depmod indexed: the one make kernel installed. 1 where there is one. */
static int own_release(const char *dir, char *out, size_t cap)
{
	DIR           *list = opendir(dir);
	struct dirent *entry;
	char           path[4600];
	int            found = 0;

	if (list == NULL)
		return 0;
	while (!found && (entry = readdir(list)) != NULL) {
		if (entry->d_name[0] == '.')
			continue;
		snprintf(path, sizeof path, "%s/%s/modules.dep", dir, entry->d_name);
		found = access(path, R_OK) == 0 && snprintf(out, cap, "%s", entry->d_name) < (int)cap;
	}
	closedir(list);
	return found;
}

/* Whether (owners PATH)'s list gives a file capabilities: a row's uid with
 * a comma after it. */
static int lists_capabilities(const char *path)
{
	char            *data = NULL;
	hull_tree_owner *owners = NULL;
	size_t           count = 0u;
	int              found = 0;

	if (hull_tree_owners_read(path, &data, &owners, &count) == NULL)
		for (size_t i = 0u; i < count && !found; i++)
			found = owners[i].capability_length != 0u;
	free(owners);
	free(data);
	return found;
}

static const char *write_initramfs(const hull_machine *m, const char *modules, int load_modules)
{
	const char *dir = m->dir;
	const char *extra[MAX_MODULES];
	char        drivers[MAX_MODULES][64];
	unsigned    extra_count = 0u;
	char        links[HULL_MAX_DEVICES * 520u] = "";
	char        notices[(HULL_MAX_DEVICES + 1u) * 400u] = "";
	unsigned    serial = 0u;
	unsigned    parallel = 0u;
	char        path[4200];
	char        agent[PATH_MAX];
	module_list list = { { NULL }, 0u };
	archive     a = { NULL, 0u, 0 };
	char        names[MAX_MODULES * 64u] = "";
	uint8_t    *data;
	size_t      length = 0u;
	const char *reason;

	if (!agent_path(agent, sizeof agent, guest_arch(m)) || (data = slurp(agent, &length)) == NULL)
		return strcmp(guest_arch(m), host_arch()) == 0 ?
		       "the guest agent, hull-agent beside hull, cannot be read" :
		       m->arm64 ? "the arm64 guest agent, hull-agent-arm64 beside hull, cannot be read: "
		                  "it is built where aarch64-linux-gnu-gcc is installed" :
		       m->riscv64 ? "the riscv64 guest agent, hull-agent-riscv64 beside hull, cannot be "
		                    "read: it is built where riscv64-linux-gnu-gcc is installed" :
		       m->s390x ? "the s390x guest agent, hull-agent-s390x beside hull, cannot be read: "
		                  "it is built where s390x-linux-gnu-gcc is installed" :
		       m->arm ? "the arm guest agent, hull-agent-arm beside hull, cannot be read: it is "
		                "built where arm-linux-gnueabihf-gcc is installed" :
		       m->ppc64le ? "the ppc64le guest agent, hull-agent-ppc64le beside hull, cannot be "
		                    "read: it is built where powerpc64le-linux-gnu-gcc is installed, or by "
		                    "clang once `make cross-ppc64le` has unpacked Debian's libc for it" :
		                  "the amd64 guest agent, hull-agent-amd64 beside hull, cannot be read: "
		                  "it is built where x86_64-linux-gnu-gcc is installed";
	/* A path kernel whose modules the host does not have is taken to have
	 * its guest drivers built in (Appendix F): no module list, no share. */
	/* Its devices' drivers: xhci for a USB device and what modules.alias
	 * says drives each of its interfaces, as udev would load on the host;
	 * parport_pc and ppdev for a parallel port. A serial port is 8250's,
	 * built in. And the links the agent makes in the guest's /dev, from
	 * each serial or parallel port's path on the host to the guest's own,
	 * so a program finds it where it would on the host. */
	/* A file's capabilities by a 9p share, which qemu's server refuses:
	 * said, as whatever runs from one has no such right and no reason. */
	if (m->owners != NULL && m->virtiofsd == NULL && !m->block_root && lists_capabilities(m->owners)) {
		size_t at = strlen(notices);

		snprintf(notices + at, sizeof notices - at,
		         "hull: the tree has files with capabilities, setcap's, and goes by 9p, which carries "
		         "none: they run without, unless virtiofsd is installed\n");
	}
	for (unsigned i = 0u; i < m->device_count; i++) {
		const hull_device *d = &m->device[i];
		const char        *guest = NULL;
		char               own[16];

		/* What the matrix says of every USB device, said of this one
		 * where it is so: the workload's stderr has it, once. */
		if (d->kind == HULL_DEVICE_USB && d->host.isochronous) {
			size_t at = strlen(notices);

			snprintf(notices + at, sizeof notices - at,
			         "hull: USB device %s on port %s has isochronous endpoints, audio or video: "
			         "through %s's usb-host they keep time less well than on the host, and a "
			         "high-bandwidth one may drop data; chroot gives the host's own timing\n",
			         d->host.ids, d->host.port, m->emu ? "emu" : "a vm");
		}
		if (d->kind == HULL_DEVICE_USB && load_modules) {
			char aliases[600];
			int  got;

			if (extra_count == 0u || strcmp(extra[0], "xhci_pci") != 0) {
				memmove(extra + 1, extra, extra_count * sizeof extra[0]);
				extra[0] = "xhci_pci";
				extra_count++;
			}
			snprintf(aliases, sizeof aliases, "%s/modules.alias", modules);
			got = hull_hostdev_usb_drivers(HULL_SYSFS_USB, d->host.port, aliases,
			                               &drivers[extra_count][0], sizeof drivers[0],
			                               MAX_MODULES - extra_count);
			for (int k = 0; k < got; k++, extra_count++)
				extra[extra_count] = drivers[extra_count];
		} else if (d->kind == HULL_DEVICE_PCI && load_modules) {
			/* Its driver by its modalias, as udev would load it on the
			 * host: a ConnectX-3 VF's mlx4_core, and the mlx4_en it asks
			 * modprobe for, which the initramfs has not. */
			char aliases[600];
			int  got;

			snprintf(aliases, sizeof aliases, "%s/modules.alias", modules);
			got = hull_hostdev_pci_drivers(HULL_SYSFS_PCI, d->path, aliases, &drivers[extra_count][0],
			                               sizeof drivers[0], MAX_MODULES - extra_count);
			for (int k = 0; k < got; k++, extra_count++)
				extra[extra_count] = drivers[extra_count];
		} else if (d->kind == HULL_DEVICE_SERIAL) {
			snprintf(own, sizeof own, "ttyS%u", serial++);
			guest = own;
		} else if (d->kind == HULL_DEVICE_PARALLEL) {
			if (parallel == 0u && load_modules && extra_count + 2u <= MAX_MODULES) {
				extra[extra_count++] = "parport_pc";
				extra[extra_count++] = "ppdev";
			}
			snprintf(own, sizeof own, "parport%u", parallel++);
			guest = own;
		}
		if (guest != NULL) {
			size_t at = strlen(links);

			snprintf(links + at, sizeof links - at, "%s %s\n", d->host.node, guest);
			at = strlen(links);
			if (d->host.named[0] != '\0')
				snprintf(links + at, sizeof links - at, "%s %s\n", d->host.named, guest);
		}
	}
	/* A screen: the guest's virtio-gpu, and its virtio-input keyboard and
	 * tablet, where the kernel has them as modules; and evdev, without
	 * which they have no /dev/input/event node for a guest's X, Wayland or
	 * anything else to read -- Debian builds it as a module, and a key
	 * typed into the screen reached nothing until it was loaded. */
	/* A bootable export has one wherever it is booted with a virtio-vga,
	 * a pc's with (gpu virgl) among them: its 3D is the guest's Mesa on
	 * that card. Optional, a machine with no such card loading nothing. */
	if (m->exported && !m->screen && load_modules && extra_count + 3u <= MAX_MODULES) {
		extra[extra_count++] = "?virtio_gpu";
		extra[extra_count++] = "?virtio_input";
		extra[extra_count++] = "?evdev";
	}
	if (m->screen && load_modules && extra_count + 3u <= MAX_MODULES) {
		extra[extra_count++] = "virtio_gpu";
		extra[extra_count++] = "?virtio_input";
		extra[extra_count++] = "?evdev";
	}
	/* Its sound card's driver. */
	/* A NOR flash's MTD, phram over the ivshmem device's memory, given
	 * its devices by the agent as it loads it. */
	if (m->flash_count != 0u && load_modules && extra_count + 2u <= MAX_MODULES) {
		extra[extra_count++] = "mtd";
		extra[extra_count++] = "phram";
	}
	/* An eMMC's controller and its disks, mmcblk0 and its boot and RPMB
	 * partitions. */
	if (m->emmc_path != NULL && load_modules && extra_count + 2u <= MAX_MODULES) {
		extra[extra_count++] = "sdhci_pci";
		extra[extra_count++] = "mmc_block";
	}
	if (m->sound && load_modules && extra_count + 1u <= MAX_MODULES)
		extra[extra_count++] = "?virtio_snd";
	/* An air's radios, from the host's own modules where it is the host's
	 * kernel (hull's is the branch below). */
	/* The modem's: xHCI and cdc_mbim, which pulls cdc_ncm, cdc_wdm and
	 * usbnet; or cdc_acm and cdc_ether, (modem at)'s. */
	if (m->modem == 1 && load_modules && extra_count + 2u <= MAX_MODULES) {
		extra[extra_count++] = "xhci_pci";
		extra[extra_count++] = "cdc_mbim";
	}
	if (m->modem == 2 && load_modules && extra_count + 3u <= MAX_MODULES) {
		extra[extra_count++] = "xhci_pci";
		extra[extra_count++] = "cdc_acm";
		extra[extra_count++] = "cdc_ether";
	}
	if (m->air != NULL && load_modules && extra_count + 1u <= MAX_MODULES)
		extra[extra_count++] = "mac80211_hwsim";
	/* A Bluetooth controller's: vhci, which pulls bluetooth. */
	if (m->ble != NULL && load_modules && extra_count + 1u <= MAX_MODULES)
		extra[extra_count++] = "hci_vhci";
	/* An 802.15.4 radio's: hwsim's two radios, which pull mac802154 and
	 * ieee802154, and 6LoWPAN's, for the guest's `type lowpan`. */
	if (m->wpan != NULL && load_modules && extra_count + 2u <= MAX_MODULES) {
		extra[extra_count++] = "mac802154_hwsim";
		extra[extra_count++] = "ieee802154_6lowpan";
	}
	/* A GPIO chip's or an I2C bus's virtio driver, where it is given one. */
	for (unsigned i = 0u; i < m->device_count && load_modules && extra_count + 1u <= MAX_MODULES; i++) {
		if (m->device[i].kind == HULL_DEVICE_GPIO)
			extra[extra_count++] = "?gpio_virtio";
		else if (m->device[i].kind == HULL_DEVICE_I2C)
			extra[extra_count++] = "?i2c_virtio";
	}
	/* A composefs root: erofs for its image, the crc32c erofs's
	 * libcrc32c asks for, and overlay, which is loaded already. */
	if (m->composefs != NULL && load_modules && extra_count + 2u <= MAX_MODULES) {
		extra[extra_count++] = "?crc32c_generic";
		extra[extra_count++] = "erofs";
	}
	/* fs-verity's objects disk, ext4 on a virtio disk; crc32c above. */
	if (m->verity_disk != NULL && load_modules && extra_count + 2u <= MAX_MODULES) {
		extra[extra_count++] = "virtio_blk";
		extra[extra_count++] = "ext4";
	}
	/* A block projection's root: its disk, ext4 and the crc32c ext4
	 * asks for, as an image volume's. */
	if (m->block_root && load_modules && extra_count + 3u <= MAX_MODULES) {
		extra[extra_count++] = "virtio_blk";
		extra[extra_count++] = "?crc32c_generic";
		extra[extra_count++] = "ext4";
	}
	/* A bootable export boots on machines other than qemu's, whose disks
	 * are not virtio: a SATA controller, as VirtualBox's and most PCs'
	 * are, its older IDE one, the SCSI disk layer both report through, and
	 * NVMe. Without them the agent found no partition under VirtualBox,
	 * measured. Each optional, a kernel that builds one in having none. */
	if (m->exported && load_modules && extra_count + 4u <= MAX_MODULES) {
		extra[extra_count++] = "?ahci";
		extra[extra_count++] = "?ata_piix";
		extra[extra_count++] = "?sd_mod";
		extra[extra_count++] = "?nvme";
	}
	/* A hosted export's volumes, VirtualBox's shared folders: mainline's
	 * driver for its VMMDev device, and its filesystem. */
	if (m->exported && m->boot == NULL && load_modules && extra_count + 2u <= MAX_MODULES) {
		extra[extra_count++] = "?vboxguest";
		extra[extra_count++] = "?vboxsf";
	}
	/* An image volume's drive, and the filesystem each is. ext4, xfs,
	 * btrfs and erofs check their metadata with the crypto API's crc32c,
	 * a soft dependency: without it ext4's mount fails ENOENT. */
	for (unsigned i = 0u; i < m->volume_count && load_modules; i++) {
		const char *module = m->volume_block[i];
		const char *wanted[] = { "virtio_blk", "?crc32c_generic", module };
		unsigned    k;

		if (module == NULL)
			continue;
		for (unsigned w = 0u; w < 3u; w++) {
			if (w == 1u && (strcmp(module, "squashfs") == 0 || strcmp(module, "isofs") == 0 ||
			                strcmp(module, "vfat") == 0))
				continue;
			for (k = 0u; k < extra_count && strcmp(extra[k], wanted[w]) != 0; k++)
				;
			if (k == extra_count && extra_count < MAX_MODULES)
				extra[extra_count++] = wanted[w];
		}
	}
	if (m->flash_modelled && load_modules) {
		free(data);
		return "a NAND, or a flash with a block size, worn blocks or a power cut, is hull's own "
		       "kernel's: `make kernel` builds it beside hull, and (profile full) does not boot it";
	}
	if (load_modules && (reason = find_modules(modules, extra, extra_count, 1, &list)) != NULL) {
		free(data);
		return reason;
	}
	/* hull's own kernel has the agent's drivers built in and a NOR
	 * flash's as modules of its own: those alone, from its set. */
	if (!load_modules && (m->flash_count != 0u || m->emmc_path != NULL || m->air != NULL || m->ble != NULL ||
	                      m->wpan != NULL)) {
		const char *media[8];
		unsigned    count = 0u;

		if (m->flash_count != 0u) {
			media[count++] = "mtd";
			media[count++] = "phram";
		}
		if (m->emmc_path != NULL) {
			media[count++] = "sdhci_pci";
			media[count++] = "mmc_block";
		}
		if (m->air != NULL)
			media[count++] = "mac80211_hwsim";
		if (m->ble != NULL)
			media[count++] = "hci_vhci";
		if (m->wpan != NULL) {
			media[count++] = "mac802154_hwsim";
			media[count++] = "ieee802154_6lowpan";
		}
		if (modules == NULL || modules[0] == '\0' ||
		    (reason = find_modules(modules, media, count, 0, &list)) != NULL) {
			free(data);
			return "a flash, an eMMC or an air on hull's own kernel wants its modules: `make kernel` "
			       "installs them beside it";
		}
	}
	snprintf(path, sizeof path, "%s/initrd", dir);
	a.file = fopen(path, "wb");
	if (a.file == NULL) {
		free(data);
		return "the machine's initramfs cannot be written";
	}
	entry(&a, "dev", 040755u, 0u, 0u, NULL, 0u);
	entry(&a, "dev/console", 020600u, 5u, 1u, NULL, 0u);
	entry(&a, "proc", 040555u, 0u, 0u, NULL, 0u);
	entry(&a, "sys", 040555u, 0u, 0u, NULL, 0u);
	entry(&a, "hull", 040755u, 0u, 0u, NULL, 0u);
	entry(&a, "hull/lib", 040755u, 0u, 0u, NULL, 0u);
	entry(&a, "init", 0100755u, 0u, 0u, data, length);
	free(data);
	for (unsigned i = 0u; i < list.count; i++) {
		const char *base = strrchr(list.path[i], '/');
		char        name[300];

		base = base != NULL ? base + 1 : list.path[i];
		snprintf(path, sizeof path, "%s/%s", modules, list.path[i]);
		data = slurp(path, &length);
		if (data == NULL) {
			a.failed = 1;
			break;
		}
		snprintf(name, sizeof name, "hull/lib/%s", base);
		entry(&a, name, 0100644u, 0u, 0u, data, length);
		free(data);
		strncat(names, base, sizeof names - strlen(names) - 2u);
		strcat(names, "\n");
	}
	entry(&a, "hull/modules", 0100644u, 0u, 0u, (const uint8_t *)names, strlen(names));
	entry(&a, "hull/devices", 0100644u, 0u, 0u, (const uint8_t *)links, strlen(links));
	entry(&a, "hull/notices", 0100644u, 0u, 0u, (const uint8_t *)notices, strlen(notices));
	if (m->boot != NULL)
		entry(&a, "hull/boot", 0100644u, 0u, 0u, (const uint8_t *)m->boot, strlen(m->boot));
	entry(&a, "TRAILER!!!", 0u, 0u, 0u, NULL, 0u);
	/* Zeros after the trailer, to the page and 64 KiB more, which the
	 * kernel's reader skips: qemu puts the initramfs at the top of low
	 * memory, page-aligned, and on a microvm something written at the top
	 * of memory, growing with its devices, met the archive's tail -- the
	 * agent's last bytes -- so that fifteen volumes never answered for 4
	 * of 8 agent lengths across a page, measured, where q35 or twelve
	 * volumes did; what writes there is inferred, qemu's code not read.
	 * The tail is padding now, whatever reaches it. */
	{
		static const uint8_t zeros[4096];
		long                 at = ftell(a.file);
		size_t               pad = at < 0 ? 0u : 65536u + (4096u - (size_t)at % 4096u) % 4096u;

		while (pad > 0u && !a.failed) {
			size_t n = pad < sizeof zeros ? pad : sizeof zeros;

			if (fwrite(zeros, 1u, n, a.file) != n)
				a.failed = 1;
			pad -= n;
		}
	}
	for (unsigned i = 0u; i < list.count; i++)
		free(list.path[i]);
	if (fclose(a.file) != 0 || a.failed)
		return "the machine's initramfs cannot be written";
	return NULL;
}

/* --- qemu ---------------------------------------------------------------- */

/* qemu's option syntax doubles a comma inside a value. */
static void escaped(char *out, size_t cap, const char *path)
{
	size_t at = 0u;

	for (; *path != '\0' && at + 2u < cap; path++) {
		out[at++] = *path;
		if (*path == ',')
			out[at++] = ',';
	}
	out[at] = '\0';
}

/* The machine's network, out: passt, as the user, on a socket pair whose
 * other end becomes qemu's netdev. It gives the guest the address the
 * agent sets, GUEST_ADDRESS, and the host's DNS at DNS_ADDRESS, and it
 * forwards nothing in. --no-map-gw: the gateway is not the host's
 * loopback, so a machine cannot reach what listens there only for the
 * user. passt's parent exits once it is set up, 0 or with the reason in
 * passt.log, and the daemon it leaves ends when qemu's end closes. */
static void last_line(const hull_machine *m, const char *file, char *out, size_t cap);

/*
 * passt's daemon: the process holding the socket's other end as its fd 3,
 * which it was given and keeps. Found in /proc, not from a pid file,
 * which passt cannot write in the runtime directory: its AppArmor profile,
 * Debian's, lets it write only under /tmp and the home directory, so with
 * $XDG_RUNTIME_DIR at /run/user/UID no machine started. 0 if none is
 * seen, which costs only its share of `hull stats`.
 */
static pid_t holder_of(ino_t inode)
{
	char           want[48];
	DIR           *proc = opendir("/proc");
	struct dirent *entry;
	pid_t          found = 0;

	snprintf(want, sizeof want, "socket:[%lu]", (unsigned long)inode);
	while (proc != NULL && found == 0 && (entry = readdir(proc)) != NULL) {
		char    path[64];
		char    link[48];
		ssize_t n;

		if (entry->d_name[0] < '1' || entry->d_name[0] > '9')
			continue;
		snprintf(path, sizeof path, "/proc/%.20s/fd/3", entry->d_name);
		n = readlink(path, link, sizeof link - 1u);
		if (n > 0) {
			link[n] = '\0';
			if (strcmp(link, want) == 0)
				found = (pid_t)strtol(entry->d_name, NULL, 10);
		}
	}
	if (proc != NULL)
		closedir(proc);
	return found;
}

/* Root mode's tap, which hull-root makes on the bridge the plan names,
 * from the plan it checks, and hands back: qemu takes it at NETWORK_FD.
 * It is not persistent, so it goes with the qemu holding it and nothing
 * is removed after; a retry's qemu is handed a new one. Where the machine
 * asks hull0's relay and this core runs none, hull-root binds its port 53
 * and hands those sockets back too, the relay then this core's. NULL, or
 * why in m->detail. */
static const char *root_tap(hull_machine *m)
{
	const char *args[] = { "tap", m->bridge_root, NULL };
	int         fds[3] = { -1, -1, -1 };
	int         wanted = 0;

	m->network = -1;
	m->passt = 0;
	if (m->bridge_own) {
		char *resolvers = hull_hostnet_resolvers();

		m->bridge_relay = resolvers == NULL;
		free(resolvers);
		wanted = m->bridge_relay && !hull_hostnet_relay_running();
	}
	if (hull_root_call(args, m->plan, m->plan_length, fds, 3u, m->detail,
	                   sizeof m->detail) != 0)
		return m->detail;
	m->network = fds[0];
	if (m->network < 0) {
		snprintf(m->detail, sizeof m->detail, "hull-root gave no tap for (network bridge)");
		return m->detail;
	}
	if (!wanted || (fds[1] < 0 && fds[2] < 0)) {
		if (fds[1] >= 0)
			close(fds[1]);
		if (fds[2] >= 0)
			close(fds[2]);
		/* A relay another machine's start has begun meanwhile serves
		 * this one too; one asked for and not given is said. */
		if (wanted && !hull_hostnet_relay_running()) {
			close(m->network);
			m->network = -1;
			snprintf(m->detail, sizeof m->detail,
			         "hull-root gave no socket for hull0's DNS relay");
			return m->detail;
		}
		return NULL;
	}
	if (fds[1] < 0 || fds[2] < 0) {
		close(fds[1] >= 0 ? fds[1] : fds[2]);
		close(m->network);
		m->network = -1;
		snprintf(m->detail, sizeof m->detail, "hull-root gave no socket for hull0's DNS relay");
		return m->detail;
	}
	if (hull_hostnet_relay_given(fds[1], fds[2], m->detail, sizeof m->detail) != NULL) {
		close(m->network);
		m->network = -1;
		return m->detail;
	}
	return NULL;
}

static const char *start_network(hull_machine *m)
{
	char        log[4200];
	const char *argv[32];
	struct stat socket_end;
	unsigned    n = 0u;
	int         pair[2];
	int         status;
	pid_t       pid;

	if (m->no_network) {
		m->network = -1;
		m->passt = 0;
		return NULL;
	}
	/* On a bridge, a tap the core makes as root, owned by the uid qemu runs
	 * as so that qemu, in a user namespace of its own, may open it; on the
	 * bridge, up. Persistent, so it is removed with the machine (release).
	 * Made once, a retry's qemu taking the same. */
	if (m->bridge && m->bridge_root[0] != '\0')
		return root_tap(m);
	if (m->bridge) {
		const char *ip = hull_hostnet_ip();
		char        owner[24];

		m->network = -1;
		m->passt = 0;
		if (if_nametoindex(m->tap) != 0)
			return NULL;
		snprintf(owner, sizeof owner, "%ld", (long)getuid());
		if (m->bridge_own && hull_hostnet_bridge(m->detail, sizeof m->detail) != NULL)
			return m->detail;
		/* Where the host's resolvers are all its loopback, hull0's relay. */
		if (m->bridge_own) {
			char *resolvers = hull_hostnet_resolvers();

			m->bridge_relay = resolvers == NULL;
			free(resolvers);
			if (m->bridge_relay && hull_hostnet_relay(m->detail, sizeof m->detail) != NULL)
				return m->detail;
		}
		{
			const char *add[] = { ip, "tuntap", "add", m->tap, "mode", "tap", "user", owner, NULL };
			const char *on[] = { ip, "link", "set", m->tap, "master", m->bridge_name, "up", NULL };

			if (hull_hostnet_run(add, m->detail, sizeof m->detail) != 0)
				return m->detail;
			if (hull_hostnet_run(on, m->detail, sizeof m->detail) != 0) {
				const char *del[] = { ip, "link", "del", m->tap, NULL };
				char        quiet[200];

				hull_hostnet_run(del, quiet, sizeof quiet);
				return m->detail;
			}
		}
		return NULL;
	}

	snprintf(log, sizeof log, "%s/passt.log", m->dir);
	argv[n++] = "passt";
	argv[n++] = "--quiet";
	/* --fd implies --one-off, and a passt of before 2024-03 (Ubuntu
	 * 24.04's) refuses the two together as redundant. */
	argv[n++] = "--fd";
	argv[n++] = "3";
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
	argv[n++] = "--tcp-ports";
	argv[n++] = "none";
	argv[n++] = "--udp-ports";
	argv[n++] = "none";
	argv[n] = NULL;

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0)
		return "the machine's network socket cannot be made";
	pid = fork();
	if (pid == 0) {
		int null = open("/dev/null", O_RDWR);
		int out  = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0600);

		if (null < 0 || out < 0 || dup2(null, 0) < 0 || dup2(out, 1) < 0 || dup2(out, 2) < 0 ||
		    dup2(pair[1], 3) < 0)
			_exit(126);
		syscall(SYS_close_range, 4u, ~0u, 0u);
		execvp(argv[0], (char *const *)argv);
		fprintf(stderr, "passt, which a qemu machine's network needs: %s\n", strerror(errno));
		_exit(127);
	}
	if (fstat(pair[1], &socket_end) != 0)
		socket_end.st_ino = 0;
	close(pair[1]);
	if (pid < 0) {
		close(pair[0]);
		return "passt cannot be started";
	}
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		close(pair[0]);
		last_line(m, "passt.log", m->detail, sizeof m->detail);
		if (m->detail[0] == '\0')
			snprintf(m->detail, sizeof m->detail, "passt could not start the network");
		return m->detail;
	}
	m->network = pair[0];
	m->passt   = socket_end.st_ino != 0 ? holder_of(socket_end.st_ino) : 0;
	return NULL;
}

/* (lines NAME (NAME (port N)) ...): a 16550 each, ttyS0 to ttyS3, its
 * port given or the lowest the machine's host serial ports and the
 * other lines leave. The guest's console is hvc0, so ttyS0 is free. */
static const char *read_lines(hull_machine *m, const hull_sexpr_doc *doc,
                              const hull_sexpr_form *machine)
{
	hull_sexpr_form entry, item;
	unsigned        taken = 0u;   /* ISA ports in use, a bit each */
	unsigned        asked[MAX_LINES];
	int             more;

	int             lines = hull_access_find(doc, machine, "lines", &entry);
	hull_sexpr_form gnss;
	int             has_gnss = hull_access_find(doc, machine, "gnss", &gnss);

	if (!lines && !has_gnss)
		return NULL;
	if (m->arm64 || m->riscv64 || m->s390x || m->arm || m->ppc64le)
		return "serial lines are an x86 machine's ISA ports, which this arch has not";
	if (m->transport == 3)
		return "the agent's UART takes the first ISA port: a machine with serial lines takes the "
		       "agent by vsock or virtio-serial";
	/* Host serial ports are ttyS0 on, in their order. */
	for (unsigned i = 0u; i < m->device_count; i++)
		if (m->device[i].kind == HULL_DEVICE_SERIAL)
			taken = (taken << 1) | 1u;
	if (lines)
		hull_sexpr_child(doc, &entry, &item);
	for (more = lines && hull_sexpr_next(doc, &item, &item); more; more = hull_sexpr_next(doc, &item, &item)) {
		hull_sexpr_form port;
		char           *text;

		if (m->line_count == MAX_LINES)
			return "a vm has four serial ports: (lines ...) names more";
		if ((m->line[m->line_count] = hull_access_segment_name(doc, &item)) == NULL)
			return "a line's name is not text";
		asked[m->line_count] = 0u;
		if (item.kind == HULL_SEXPR_LIST && hull_access_find(doc, &item, "port", &port) &&
		    (text = hull_access_value(doc, &item, "port")) != NULL) {
			asked[m->line_count] = (unsigned)strtoul(text, NULL, 10);
			free(text);
			if (asked[m->line_count] < 1u || asked[m->line_count] > 4u)
				return "a line's port is 1 to 4, COM1 to COM4, ttyS0 to ttyS3";
			if (taken & (1u << (asked[m->line_count] - 1u)))
				return "two serial ports of the machine are given one port";
			taken |= 1u << (asked[m->line_count] - 1u);
		}
		m->line_count++;
	}
	/* (gnss (air NAME) (port N)): one more port, on which the core says
	 * NMEA from the machine's place on the air (section 8.2). */
	if (has_gnss) {
		char *text;

		if (m->line_count == MAX_LINES)
			return "a vm has four serial ports: (lines ...) and (gnss ...) want more";
		if ((m->line[m->line_count] = hull_access_value(doc, &gnss, "air")) == NULL)
			return "(gnss (air NAME)) names its air";
		asked[m->line_count] = 0u;
		if ((text = hull_access_value(doc, &gnss, "port")) != NULL) {
			asked[m->line_count] = (unsigned)strtoul(text, NULL, 10);
			free(text);
			if (asked[m->line_count] < 1u || asked[m->line_count] > 4u)
				return "a GNSS receiver's port is 1 to 4, COM1 to COM4, ttyS0 to ttyS3";
			if (taken & (1u << (asked[m->line_count] - 1u)))
				return "two serial ports of the machine are given one port";
			taken |= 1u << (asked[m->line_count] - 1u);
		}
		m->line_gnss |= 1u << m->line_count;
		m->line_count++;
	}
	for (unsigned i = 0u; i < m->line_count; i++) {
		unsigned at = 0u;

		if (asked[i] != 0u) {
			m->line_index[i] = asked[i] - 1u;
			continue;
		}
		while (at < 4u && (taken & (1u << at)))
			at++;
		if (at == 4u)
			return "a vm has four serial ports, and its lines and host serial ports want more";
		taken |= 1u << at;
		m->line_index[i] = at;
	}
	return NULL;
}

/* A port on each of the machine's lines, from the core's relay, for one
 * qemu, as its segments' ports are had. A reason, or NULL. */
static const char *open_lines(hull_machine *m)
{
	for (unsigned i = 0u; i < m->line_count; i++) {
		if (m->line_gnss & (1u << i)) {
			if (host->struct_size < offsetof(hull_host_ops, gnss) + sizeof host->gnss || host->gnss == NULL)
				return "the core has no GNSS receivers";
			m->line_fd[i] = host->gnss(m->core, m->line[i], m->detail, sizeof m->detail);
			if (m->line_fd[i] < 0)
				return m->detail;
			continue;
		}
		if (host->struct_size < offsetof(hull_host_ops, line) + sizeof host->line || host->line == NULL)
			return "the core has no serial lines";
		m->line_fd[i] = host->line(m->core, m->line[i], m->detail, sizeof m->detail);
		if (m->line_fd[i] < 0)
			return m->detail;
	}
	return NULL;
}

static void close_lines(hull_machine *m)
{
	for (unsigned i = 0u; i < MAX_LINES; i++) {
		if (m->line_fd[i] >= 0)
			close(m->line_fd[i]);
		m->line_fd[i] = -1;
	}
}

/* A port on each of the machine's segments, from the core's switch, for
 * one qemu: each attempt's qemu has its own, and the port goes with the
 * qemu that held it. A reason, or NULL. */
static const char *open_segments(hull_machine *m)
{
	for (unsigned i = 0u; i < m->segment_count; i++) {
		if (host->struct_size < offsetof(hull_host_ops, segment) + sizeof host->segment ||
		    host->segment == NULL)
			return "the core has no switch for a segment";
		m->segment_fd[i] = host->segment(m->core, m->segment[i], m->detail, sizeof m->detail);
		if (m->segment_fd[i] < 0)
			return m->detail;
	}
	return NULL;
}

/* This process's ends of them, once qemu has its own. */
static void close_segments(hull_machine *m)
{
	for (unsigned i = 0u; i < MAX_SEGMENTS; i++) {
		if (m->segment_fd[i] >= 0)
			close(m->segment_fd[i]);
		m->segment_fd[i] = -1;
	}
}

/* A segment NIC's address, as hull_access_segment_mac() draws it. */
static void segment_mac(const hull_machine *m, unsigned i, char *out, size_t cap)
{
	unsigned char mac[6];

	hull_access_segment_mac(m->address_text, m->segment[i], i, mac);
	snprintf(out, cap, "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4],
	         mac[5]);
}

/* What `program first second` prints, stdout and stderr, in text, at most
 * five seconds of it: how a program installed here says what it can do. */
static int help_text(const char *program, const char *first, const char *second, char *text,
                     size_t cap)
{
	size_t have = 0u;
	int    fds[2];
	int    status;
	pid_t  pid;

	if (pipe2(fds, O_CLOEXEC) != 0)
		return 0;
	pid = fork();
	if (pid < 0) {
		close(fds[0]);
		close(fds[1]);
		return 0;
	}
	if (pid == 0) {
		alarm(5u);
		dup2(fds[1], STDOUT_FILENO);
		dup2(fds[1], STDERR_FILENO);
		execlp(program, program, first, second, (char *)NULL);
		_exit(127);
	}
	close(fds[1]);
	for (;;) {
		ssize_t got = read(fds[0], text + have, cap - 1u - have);

		if (got < 0 && errno == EINTR)
			continue;
		if (got <= 0)
			break;
		have += (size_t)got;
	}
	close(fds[0]);
	text[have] = '\0';
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
	return 1;
}

/* Whether `path` takes what virtiofs_daemon gives it, by its own --help: a
 * daemon too old for it, the C one qemu used to carry above all, would stop a
 * machine that 9p starts. Bounded by the alarm, which outlives the exec. */
static int virtiofsd_fits(const char *path)
{
	char text[32768];

	return access(path, X_OK) == 0 && help_text(path, "--help", NULL, text, sizeof text) &&
	       strstr(text, "--translate-uid") != NULL && strstr(text, "--no-announce-submounts") != NULL;
}

/* The daemon a share by virtiofs needs: HULL_VIRTIOFSD, or where the
 * distributions put it, or on the PATH, where `cargo install` leaves one.
 * Allocated, or NULL. */
char *hull_qemu_virtiofsd(void)
{
	static const char *const places[] = { "/usr/libexec/virtiofsd", "/usr/lib/qemu/virtiofsd",
	                                      "/usr/lib/virtiofsd", "/usr/bin/virtiofsd" };
	const char *chosen = getenv("HULL_VIRTIOFSD");
	const char *search = getenv("PATH");

	if (chosen != NULL && chosen[0] != '\0')
		return virtiofsd_fits(chosen) ? strdup(chosen) : NULL;
	for (unsigned i = 0u; i < sizeof places / sizeof places[0]; i++)
		if (virtiofsd_fits(places[i]))
			return strdup(places[i]);
	while (search != NULL && *search != '\0') {
		const char *end = strchr(search, ':');
		size_t      length = end != NULL ? (size_t)(end - search) : strlen(search);
		char        path[4200];

		if (length > 0u && length < 4096u) {
			snprintf(path, sizeof path, "%.*s/virtiofsd", (int)length, search);
			if (path[0] == '/' && virtiofsd_fits(path))
				return strdup(path);
		}
		search = end != NULL ? end + 1 : NULL;
	}
	return NULL;
}

/* Whether a daemon has the descriptors a tree can want. It keeps one for each
 * inode the guest has looked up, so that past the limit the guest is refused
 * everything, its libc included, where 9p goes on: a hard limit of 1024 ended
 * a walk at 1,272 of 165,632 entries. */
int hull_qemu_virtiofs_room(void)
{
	struct rlimit files;

	return getrlimit(RLIMIT_NOFILE, &files) != 0 || files.rlim_max == RLIM_INFINITY ||
	       files.rlim_max >= VIRTIOFS_FILES;
}

/* Whether the kernel of `modules`, a /lib/modules/RELEASE, has virtiofs, as a
 * module or built in. */
static int kernel_has_virtiofs(const char *modules)
{
	static const char *const lists[] = { "modules.dep", "modules.builtin" };

	for (unsigned i = 0u; i < sizeof lists / sizeof lists[0]; i++) {
		char  path[4400];
		char  line[1024];
		FILE *file;

		snprintf(path, sizeof path, "%s/%s", modules, lists[i]);
		file = fopen(path, "r");
		if (file == NULL)
			continue;
		while (fgets(line, sizeof line, file) != NULL)
			if (strstr(line, "/virtiofs.ko") != NULL) {
				fclose(file);
				return 1;
			}
		fclose(file);
	}
	return 0;
}

/* The options for one id map of this namespace, `map` being its
 * /proc/self/uid_map or gid_map, into `options`; how many. An id the namespace
 * holds is that id, so that a chown to it is kept, as a build's step leans on;
 * any other comes to the user, so that a chown to it is taken and keeps
 * nothing, as 9p's is: refused, EINVAL, dpkg and tar would fail in the guest. */
static unsigned virtiofs_ids(const char *map, const char *flag, char options[][64])
{
	unsigned long long inside[VIRTIOFS_ID_RANGES];
	unsigned long long count[VIRTIOFS_ID_RANGES];
	unsigned long long next = 0u;
	unsigned long long outside;
	unsigned           ranges = 0u;
	unsigned           n = 0u;
	FILE              *file = fopen(map, "re");

	while (file != NULL && ranges < VIRTIOFS_ID_RANGES / 2u - 1u &&
	       fscanf(file, "%llu %llu %llu", &inside[ranges], &outside, &count[ranges]) == 3) {
		unsigned at = ranges++;

		for (; at > 0u && inside[at - 1u] > inside[at]; at--) {
			unsigned long long a = inside[at];
			unsigned long long b = count[at];

			inside[at] = inside[at - 1u];
			count[at] = count[at - 1u];
			inside[at - 1u] = a;
			count[at - 1u] = b;
		}
	}
	if (file != NULL)
		fclose(file);
	for (unsigned i = 0u; i < ranges; i++) {
		if (inside[i] > next)
			snprintf(options[n++], 64u, "%s=squash-guest:%llu:0:%llu", flag, next, inside[i] - next);
		snprintf(options[n++], 64u, "%s=map:%llu:%llu:%llu", flag, inside[i], inside[i], count[i]);
		next = inside[i] + count[i];
	}
	if (next < 4294967295ull)
		snprintf(options[n++], 64u, "%s=squash-guest:%llu:0:%llu", flag, next, 4294967295ull - next);
	return n;
}

/* One daemon for `dir`, as tag `tag`, its socket in the cwd: run in qemu's own
 * namespaces, so it sees what 9p would, the user as root and the overlay
 * mounted there. It goes when qemu's connection does, and with qemu if qemu
 * never connects. No sandbox of its own, this namespace being one and a
 * machine being no security boundary (section 1). Mount points stay
 * unannounced, one tree as 9p shows it: announced, the guest's overlay
 * refuses each, EREMOTE, a root of the host's tree losing all under /home.
 * Ids as virtiofs_ids says. */
static int virtiofs_daemon(const hull_machine *m, const char *tag, const char *dir, int readonly)
{
	char        socket_path[64];
	char        socket_option[96];
	char        dir_option[4400];
	char        uid_options[VIRTIOFS_ID_RANGES][64];
	char        gid_options[VIRTIOFS_ID_RANGES][64];
	const char *argv[16 + 2 * VIRTIOFS_ID_RANGES];
	unsigned    n = 0u;
	unsigned    uids = virtiofs_ids("/proc/self/uid_map", "--translate-uid", uid_options);
	unsigned    gids = virtiofs_ids("/proc/self/gid_map", "--translate-gid", gid_options);
	pid_t       pid;

	snprintf(socket_path, sizeof socket_path, "vfs-%s.sock", tag);
	snprintf(socket_option, sizeof socket_option, "--socket-path=%s", socket_path);
	snprintf(dir_option, sizeof dir_option, "--shared-dir=%s", dir);
	pid = fork();
	if (pid < 0)
		return 0;
	if (pid == 0) {
		prctl(PR_SET_PDEATHSIG, SIGTERM);
		syscall(SYS_close_range, 3u, ~0u, 0u);
		argv[n++] = "virtiofsd";
		argv[n++] = socket_option;
		argv[n++] = dir_option;
		argv[n++] = "--sandbox=none";
		argv[n++] = "--cache=auto";
		argv[n++] = "--log-level=error";
		argv[n++] = "--no-announce-submounts";
		/* A file's capabilities, which a program run from it wants and a
		 * setcap in the guest writes, and the user's own xattrs. A write
		 * takes them away, which the guest would ask about at each one:
		 * left to the daemon, it asks nothing. */
		argv[n++] = "--xattr";
		argv[n++] = "--killpriv-v2";
		for (unsigned i = 0u; i < uids; i++)
			argv[n++] = uid_options[i];
		for (unsigned i = 0u; i < gids; i++)
			argv[n++] = gid_options[i];
		if (readonly)
			argv[n++] = "--readonly";
		argv[n] = NULL;
		execv(m->virtiofsd, (char *const *)argv);
		_exit(127);
	}
	for (int tries = 0; tries < 500; tries++) {
		struct stat     is;
		struct timespec wait = { 0, 10000000L };

		if (stat(socket_path, &is) == 0)
			return 1;
		nanosleep(&wait, NULL);
	}
	fprintf(stderr, "qemu-system-x86_64: virtiofsd for %s did not start\n", tag);
	return 0;
}

/* A daemon for the root and each volume that is a tree, before qemu dials
 * them. In the machine's directory, so that a socket's name stays short. */
static int virtiofs_daemons(const hull_machine *m)
{
	char at[4300];

	if (chdir(m->dir) != 0)
		return 0;
	if (!m->block_root) {
		snprintf(at, sizeof at, "%s/merged", m->dir);
		if (!virtiofs_daemon(m, "root", m->host_overlay ? at : m->root,
		                     m->readonly_root || (m->overlay && m->upper == NULL && m->export == NULL)))
			return 0;
	}
	for (unsigned i = 0u; i < m->volume_count; i++) {
		char tag[16];

		if (m->volume_block[i] != NULL)
			continue;
		snprintf(tag, sizeof tag, "v%u", i);
		snprintf(at, sizeof at, "%s/v%u/merged", m->dir, i);
		if (!virtiofs_daemon(m, tag, m->volume_stack[i].count > 0u || m->volume_file[i] ? at :
		                     m->volume_host[i],
		                     m->volume_readonly[i]))
			return 0;
	}
	return 1;
}

/*
 * In qemu's child, in its own user and mount namespace: the overlay of the
 * machine's directory, its layers, each above the last, and its upper, or
 * a tmpfs where it keeps none, mounted at merged/ in its runtime
 * directory, as the chroot engine mounts its own (engine/chroot.c). The
 * upper's directory is cloned once with the work directory beside it,
 * which overlayfs wants on one mount, and that work directory is made the
 * user's own group and not setgid, overlayfs refusing one of a group the
 * namespace does not map. The step that failed, or NULL.
 */
static const char *stage_overlay(const hull_machine *m)
{
	char   options[8800u + 16u * MAX_VOLUMES];
	char   upper_dir[4200] = "mem/upper";
	char   work_dir[4200] = "mem/work";
	size_t at;
	int    tree;

	if (chdir(m->dir) != 0 || mkdir("lower", 0700) != 0 || mkdir("merged", 0700) != 0)
		return "its staging";
	if ((tree = open_tree(AT_FDCWD, m->root, OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC)) < 0 ||
	    move_mount(tree, "", AT_FDCWD, "lower", MOVE_MOUNT_F_EMPTY_PATH) != 0)
		return "the lower layer";
	close(tree);
	for (unsigned i = 0u; i < m->layer_count; i++) {
		char name[32];

		snprintf(name, sizeof name, "lower%u", i + 1u);
		if (mkdir(name, 0700) != 0 ||
		    (tree = open_tree(AT_FDCWD, m->layer_path[i], OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC)) < 0 ||
		    move_mount(tree, "", AT_FDCWD, name, MOVE_MOUNT_F_EMPTY_PATH) != 0)
			return "a layer";
		close(tree);
	}
	if (m->upper != NULL) {
		char        parent[4200];
		const char *slash = strrchr(m->upper, '/');
		const char *work = strrchr(m->upper_work, '/');

		snprintf(parent, sizeof parent, "%.*s", slash != NULL && slash != m->upper ?
		         (int)(slash - m->upper) : 1, slash != NULL ? m->upper : ".");
		snprintf(upper_dir, sizeof upper_dir, "kept/%s", slash != NULL ? slash + 1 : m->upper);
		snprintf(work_dir, sizeof work_dir, "kept/%s", work != NULL ? work + 1 : m->upper_work);
		if (strpbrk(upper_dir, ",:") != NULL || (mkdir(m->upper, 0755) != 0 && errno != EEXIST) ||
		    (mkdir(m->upper_work, 0700) != 0 && errno != EEXIST) ||
		    chown(m->upper_work, (uid_t)-1, 0) != 0 || chmod(m->upper_work, 0700) != 0 ||
		    mkdir("kept", 0700) != 0 ||
		    (tree = open_tree(AT_FDCWD, parent, OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC)) < 0 ||
		    move_mount(tree, "", AT_FDCWD, "kept", MOVE_MOUNT_F_EMPTY_PATH) != 0)
			return "the upper, kept";
		close(tree);
	} else if (mkdir("mem", 0700) != 0 || mount("tmpfs", "mem", "tmpfs", 0u, "mode=0700") != 0 ||
	           mkdir("mem/upper", 0755) != 0 || mkdir("mem/work", 0700) != 0) {
		return "the upper, in memory";
	}
	at = (size_t)snprintf(options, sizeof options, "lowerdir=");
	for (unsigned i = m->layer_count; i > 0u; i--)
		at += (size_t)snprintf(options + at, sizeof options - at, "lower%u:", i);
	snprintf(options + at, sizeof options - at, "lower,upperdir=%s,workdir=%s,userxattr",
	         upper_dir, work_dir);
	if (mount("overlay", "merged", "overlay", 0u, options) != 0)
		return "mounting it";
	return NULL;
}

/* A volume that is a file: bound at merged/file in `at`, on a tmpfs, so
 * that nothing of it is left on the host but the directory a stack's
 * staging leaves. What failed, or NULL. */
static const char *stage_file(const char *host_path, const char *at)
{
	char merged[4400];
	char named[4500];
	int  fd;

	snprintf(merged, sizeof merged, "%s/merged", at);
	snprintf(named, sizeof named, "%s/" HULL_FILE_VOLUME, merged);
	if (mkdir(merged, 0700) != 0 || mount("tmpfs", merged, "tmpfs", 0u, "mode=0755,size=64k") != 0 ||
	    (fd = open(named, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644)) < 0)
		return "a directory to share the file in";
	close(fd);
	if (mount(host_path, named, NULL, MS_BIND, NULL) != 0)
		return "the file, bound where it is shared";
	return NULL;
}

/* `format` with `id`, written whole to `path`, as a child between fork and
 * exec may: no allocation, no stdio. */
static int write_map(const char *path, const char *format, unsigned id)
{
	char    text[64];
	int     n = snprintf(text, sizeof text, format, id);
	int     fd = open(path, O_WRONLY | O_CLOEXEC);
	ssize_t written;

	if (fd < 0 || n < 0)
		return 0;
	written = write(fd, text, (size_t)n);
	close(fd);
	return written == (ssize_t)n;
}

/* Whether a chown in the guest is to hold in the machine's volumes: under
 * an overlay, as on chroot, where each it may write is of a group the
 * user's range maps. In one that is not -- a shared tree's, by its setgid
 * bit -- every chown is refused, EPERM, under the range, where under the
 * one uid it is taken and nothing kept of it, which tar and dpkg lean on. */
static int volumes_given(const hull_machine *m)
{
	int any = 0;

	for (unsigned i = 0u; m->overlay && i < m->volume_count; i++) {
		struct stat st;

		if (m->volume_readonly[i] || m->volume_block[i] != NULL || m->volume_host[i] == NULL)
			continue;
		if (stat(m->volume_host[i], &st) != 0 ||
		    !hull_id_mapped(1, (unsigned long)st.st_gid, getuid(), getgid(), 1))
			return 0;
		any = 1;
	}
	return any;
}

/* The kernel's command line into m->append, its words for the agent among
 * them, for a qemu whose vsock is `cid`, or none. 0, or -1 with why in
 * m->detail where it does not fit: cut short it would name volumes, radios
 * or flashes other than the machine's. */
static int kernel_words(hull_machine *m, uint32_t cid)
{
	/* hull.passt says eth0 is passt's, so the agent gives it passt's
	 * address: under (network none) eth0 is a segment's (Appendix D). */
	/* hull.bridge, on a bridge: its address, its prefix and the gateway on
	 * hull0, with the host's resolvers that are not its loopback in
	 * hull.dns; "self" on a bridge its owner named, the workload's to
	 * address. */
	if (m->bridge && m->bridge_own) {
		char  *resolvers = hull_hostnet_resolvers();
		size_t at = (size_t)snprintf(m->append, sizeof m->append,
		                             "console=hvc0 quiet panic=-1 hull.bridge=%s/%u,%s",
		                             m->bridge_address, BRIDGE_PREFIX, BRIDGE_GATEWAY);
		char  *line = resolvers;

		for (int first = 1; line != NULL && *line != '\0' && at < sizeof m->append; first = 0) {
			char  server[64];
			char *end = strchr(line, '\n');

			if (sscanf(line, "nameserver %63s", server) == 1)
				at += (size_t)snprintf(m->append + at, sizeof m->append - at, "%s%s",
				                       first ? " hull.dns=" : ",", server);
			line = end != NULL ? end + 1 : NULL;
		}
		free(resolvers);
		if (m->bridge_relay && at < sizeof m->append)
			snprintf(m->append + at, sizeof m->append - at, " hull.dns=%s", BRIDGE_GATEWAY);
	} else if (m->bridge) {
		snprintf(m->append, sizeof m->append, "console=hvc0 quiet panic=-1 hull.bridge=self");
	} else {
		snprintf(m->append, sizeof m->append, "%s", m->no_network ?
		         "console=hvc0 quiet panic=-1" : "console=hvc0 quiet panic=-1 hull.passt=1");
	}
	if (m->virtiofsd != NULL) {
		size_t at = strlen(m->append);

		snprintf(m->append + at, sizeof m->append - at, " hull.share=virtiofs");
	}
	/* Which volumes are a file, by their places: "hull.files=0,2". */
	for (unsigned i = 0u, any = 0u; i < m->volume_count; i++)
		if (m->volume_file[i])
			snprintf(m->append + strlen(m->append), sizeof m->append - strlen(m->append), "%s%u",
			         any++ != 0u ? "," : " hull.files=", i);
	/* (transport uart): the agent told its port, a UART having no name;
	 * the first ISA serial port, the console being hvc0. A virtio-serial
	 * port it finds by name, told only that one is coming. */
	if (m->transport == 3)
		snprintf(m->append + strlen(m->append), sizeof m->append - strlen(m->append),
		         " hull.host=ttyS0");
	else if (cid == 0u)
		snprintf(m->append + strlen(m->append), sizeof m->append - strlen(m->append),
		         " hull.host=port");
	if (m->sleep)
		snprintf(m->append + strlen(m->append), sizeof m->append - strlen(m->append),
		         m->resuming ? " hull.swap=1 hull.resume=1" : " hull.swap=1");
	if (m->iommu)
		snprintf(m->append + strlen(m->append), sizeof m->append - strlen(m->append),
		         " intel_iommu=on");
	if (m->flash_count != 0u)
		snprintf(m->append + strlen(m->append), sizeof m->append - strlen(m->append),
		         " hull.flash=%u", m->flash_count);
	/* How each is modelled, for the agent to give phram. */
	for (unsigned i = 0u; m->flash_modelled && i < m->flash_count; i++)
		snprintf(m->append + strlen(m->append), sizeof m->append - strlen(m->append), "%s%s,%u,%u,%llu",
		         i == 0u ? " hull.flashes=" : "/", m->flash_model[i].nand ? "nand" : "nor",
		         m->flash_model[i].page, m->flash_model[i].block, m->flash_model[i].cut);
	if (m->emmc_path != NULL)
		snprintf(m->append + strlen(m->append), sizeof m->append - strlen(m->append), " hull.emmc=1");
	/* The air's NIC, the last segment's, by its MAC, and how many radios. */
	if (m->air != NULL) {
		char mac[24];

		segment_mac(m, m->air_at, mac, sizeof mac);
		snprintf(m->append + strlen(m->append), sizeof m->append - strlen(m->append), " hull.air=%s,%u",
		         mac, m->air_radios);
	}
	/* The Bluetooth controller's NIC, by its MAC. */
	if (m->ble != NULL) {
		char mac[24];

		segment_mac(m, m->ble_at, mac, sizeof mac);
		snprintf(m->append + strlen(m->append), sizeof m->append - strlen(m->append), " hull.ble=%s", mac);
	}
	/* The 802.15.4 radio's NIC, by its MAC, and its channel. */
	if (m->wpan != NULL) {
		char mac[24];

		segment_mac(m, m->wpan_at, mac, sizeof mac);
		snprintf(m->append + strlen(m->append), sizeof m->append - strlen(m->append), " hull.wpan=%s,%u", mac,
		         m->wpan_channel);
	}
	/* hull's kernel powers off on its power button -- x86's ACPI one,
	 * arm64 virt's GPIO key (kernel/button-poweroff.patch) -- and forces
	 * it 10 s after a press the orderly one has not finished: what a stop
	 * presses where the agent does not answer it. */
	if (m->kernel_hull)
		snprintf(m->append + strlen(m->append), sizeof m->append - strlen(m->append),
		         " power_button.poweroff_force=10");
	if (strlen(m->append) + 1u >= sizeof m->append) {
		snprintf(m->detail, sizeof m->detail, "the kernel's command line is over the %zu bytes hull gives one: "
		         "%u volumes, %u flashes and the radios are named in it", sizeof m->append - 2u,
		         m->volume_count, m->flash_count);
		host->log(m->core, 2, m->detail);
		return -1;
	}
	return 0;
}

/* Fork qemu for `m`, with `cid` for its vsock device. Its stdout and
 * stderr go to qemu.log. */
static const char *display_monitor(const hull_machine *m);

static pid_t spawn(hull_machine *m, const char *kernel, const char *modules_dir, int share_modules,
                   uint32_t cid)
{
	uid_t       uid = getuid();   /* read here: unmapped once unshared */
	gid_t       gid = getgid();
	int         ready[2];         /* the child says its namespace is there */
	int         decide[2];        /* the parent says how its ids were mapped */
	char        initrd[4200];
	char        dir_at[4200];        /* the machine's directory, its commas doubled for qemu */
	char        console[8600];
	char        log[4200];
	char        memory[32];
	char        cpus[16];
	char        vnc[48];
	char        vsock[64];
	char        agent_chardev[4500];
	char        monitor_chardev[64];
	char        line_chardev[MAX_LINES][64];
	char        line_device[MAX_LINES][64];
	char        display_chardev[4300];
	char        audiodev[48];
	char        swap[9000];
	char        wake[9000];
	char        netdev[64];
	char        root[9000];
	char        modules[9000];
	char        modules_at[4200];
	char        sshd[9000];
	char        sshd_at[4200];
	char        cfs[9000];
	char        cfs_at[4200];
	char        verity_drive[4400];
	char        segment_netdev[MAX_SEGMENTS][64];
	char        segment_device[MAX_SEGMENTS][96];
	char        fsdev[MAX_VOLUMES][9000];
	char        device[MAX_VOLUMES][96];
	char        path[8500];
	char        device_chardev[HULL_MAX_DEVICES][4300];
	char        device_device[HULL_MAX_DEVICES][96];
	char        shared_memory[96];
	char        mmio[MICROVM_TRANSPORTS][128];
	unsigned    mmio_count = 0u;
	const char *argv[100 + 4u * HULL_QEMU_MAX_FLASH + 4u * MAX_VOLUMES + 4u * MAX_SEGMENTS + 4u * HULL_MAX_DEVICES + 4u * MAX_LINES + 2u];
	unsigned    serial = 0u;
	unsigned    parallel = 0u;
	int         usb = 0;
	unsigned    n = 0u;
	pid_t       pid;

	if (kernel_words(m, cid) != 0)
		return -1;
	snprintf(initrd, sizeof initrd, "%s/initrd", m->dir);
	snprintf(log, sizeof log, "%s/qemu.log", m->dir);
	escaped(dir_at, sizeof dir_at, m->dir);
	snprintf(console, sizeof console, "file,id=console,path=%s/console.log", dir_at);
	snprintf(memory, sizeof memory, "%lu", m->memory_mib);
	snprintf(cpus, sizeof cpus, "%u", m->cpus);
	/* The agent's channel: vsock, or where it cannot be had a virtio
	 * serial port named hull.agent, behind a unix socket in the machine's
	 * own directory, which only the user may reach (transport()). */
	if (cid != 0u) {
		snprintf(vsock, sizeof vsock, "vhost-vsock-pci,guest-cid=%u", cid);
	} else {
		/* Bound by the engine and handed over, so the directory's path
		 * may be longer than a socket's address holds (agent_address). */
		snprintf(agent_chardev, sizeof agent_chardev, "socket,id=agent,fd=%u,server=on,wait=off",
		         SEGMENT_FD + m->segment_count);
	}
	if (m->bridge && m->bridge_root[0] != '\0')
		snprintf(netdev, sizeof netdev, "tap,id=net,fd=%d", NETWORK_FD);
	else if (m->bridge)
		snprintf(netdev, sizeof netdev, "tap,id=net,ifname=%s,script=no,downscript=no", m->tap);
	else
		snprintf(netdev, sizeof netdev, "stream,id=net,addr.type=fd,addr.str=%d", NETWORK_FD);
	/* The share is the directory, or with layers, an upper or owners the
	 * overlay qemu's child mounts in its runtime directory, its merged tree.
	 * It is read-only under (mutable overlay) whenever the guest lays its
	 * own overlay over it (a tmpfs upper, fast writes in its memory), which
	 * is every case but a kept (upper PATH) and an (export PATH): there the
	 * guest writes through the share to the host-side overlay, where the
	 * upper keeps them or the export takes them, so it is read-write. */
	if (m->host_overlay) {
		char merged[4200];

		snprintf(merged, sizeof merged, "%s/merged", m->dir);
		escaped(path, sizeof path, merged);
	} else {
		escaped(path, sizeof path, m->root);
	}
	snprintf(root, sizeof root, "local,id=root,path=%s,security_model=none%s", path,
	         m->readonly_root || (m->overlay && m->upper == NULL && m->export == NULL) ?
	         ",readonly=on" : "");

	argv[n++] = m->emmc_path != NULL ? m->emmc_qemu :
	            m->arm64 ? "qemu-system-aarch64" : m->riscv64 ? "qemu-system-riscv64" :
	            m->s390x ? "qemu-system-s390x" : m->arm ? "qemu-system-arm" :
	            m->ppc64le ? m->ppc_qemu : "qemu-system-x86_64";
	argv[n++] = "-nodefaults";
	argv[n++] = "-no-user-config";
	argv[n++] = "-display";
	/* VNC's display 0 is port 5900, at the machine's own address. */
	snprintf(vnc, sizeof vnc, "vnc=%s:0", m->address_text);
	/* With 3D, the window renders by OpenGL, and VNC's frames are rendered
	 * headless by EGL on the host's render node and served by -vnc. */
	/* A 2D screen by VNC is qemu's D-Bus display as well, for hull-gui to
	 * show without VNC's copies (section 5.2): no bus, each client handed
	 * to qemu by its monitor, display.qmp in the machine's directory,
	 * linked as hull/display/ADDRESS. 3D shares no context with VNC, so
	 * it keeps egl-headless. */
	argv[n++] = m->local ? (m->gpu != 0 ? "dbus,p2p=yes,gl=on" : "dbus,p2p=yes") :
	            m->gpu != 0 ? (m->vnc ? "egl-headless" : "sdl,gl=on") :
	            m->local_display ? "dbus,p2p=yes" :
	            m->vnc ? vnc : m->screen ? "sdl" : "none";
	if (m->local_display) {
		snprintf(display_chardev, sizeof display_chardev,
		         "socket,id=display,path=%s/display.qmp,server=on,wait=off", dir_at);
		argv[n++] = "-chardev";
		argv[n++] = display_chardev;
		argv[n++] = "-mon";
		argv[n++] = "chardev=display,mode=control";
	}
	if ((m->gpu != 0 || m->local_display) && m->vnc) {
		snprintf(vnc, sizeof vnc, "%s:0", m->address_text);
		argv[n++] = "-vnc";
		argv[n++] = vnc;
	}
	argv[n++] = "-no-reboot";
	argv[n++] = "-M";
	/* virt under KVM takes the host's interrupt controller, a GICv3 where
	 * qemu's default GICv2 is one KVM cannot give. */
	/* riscv64's virt boots OpenSBI, qemu's own, before the kernel. */
	/* A 32-bit arm guest's virt keeps its devices below 4 GiB: Debian's
	 * armmp kernel has no LPAE to reach the PCI window above it. */
	/* intel-iommu remaps interrupts, which under KVM wants the irqchip
	 * split; caching mode lets a vm nested in the guest have a device. */
	argv[n++] = m->arm64 ? (m->emu ? "virt,virtualization=on" : "virt,gic-version=host") :
	            m->riscv64 ? "virt" : m->arm ? "virt,highmem=off" :
	            m->s390x ? "s390-ccw-virtio" : m->ppc64le ? "pseries" :
	            m->micro ? (m->wake_rtc ? MICROVM_RTC_OPTIONS : MICROVM_OPTIONS) :
	            m->iommu && !m->emu ? "q35,kernel-irqchip=split" : "q35";
	/* What SeaBIOS leaves undone as a q35 wakes from S3 (engine/wake.asl);
	 * without it a guest sleeps once, and then can neither sleep nor power
	 * off. */
	if (m->sleep) {
		char image[4300];
		char path[8700];

		snprintf(image, sizeof image, "%s/wake.aml", m->dir);
		if (hull_access_wake_table(image) != 0) {
			host->log(m->core, 4, "the guest will not sleep twice: its ACPI table could not be written");
		} else {
			escaped(path, sizeof path, image);
			snprintf(wake, sizeof wake, "file=%s", path);
			argv[n++] = "-acpitable";
			argv[n++] = wake;
		}
	}
	if (m->hal9001) {
		unsigned uarts = m->line_count + (m->transport == 3 ? 1u : 0u);

		for (unsigned i = 0u; i < m->device_count; i++)
			uarts += m->device[i].kind == HULL_DEVICE_SERIAL;
		argv[n++] = "-bios";
		argv[n++] = hull_hal9001_rom();
		/* The firmware writes its lines to COM1 and, with no UART there,
		 * the guest never came to its console (hal9001's ROM of
		 * 2026-12-23, measured: hvc0 silent and no power-off with
		 * -nodefaults alone, both with a 16550 on null). Its lines are
		 * not kept; a UART the machine has already does as well. */
		if (uarts == 0u) {
			argv[n++] = "-serial";
			argv[n++] = "null";
		}
	}
	/* A microvm's virtio-mmio is legacy unless told, and virtio_snd binds
	 * a virtio 1 device alone: "device does not comply with spec version
	 * 1.x", no sound card in the guest (2026-12-18). Every mmio device
	 * then modern, which hull's kernel drives as well; only where a sound
	 * card asks it. */
	if (m->micro && m->sound) {
		argv[n++] = "-global";
		argv[n++] = "virtio-mmio.force-legacy=false";
	}
	if (m->iommu) {
		argv[n++] = "-device";
		argv[n++] = "intel-iommu,intremap=on,caching-mode=on";
	}
	/* The eMMC, on its own SDHCI controller: written through qemu's
	 * block layer, cache=directsync, so a write the guest was told is
	 * done is in the file when qemu is killed. */
	if (m->emmc_path != NULL) {
		char path[4300];

		escaped(path, sizeof path, m->emmc_path);
		snprintf(m->emmc_drive, sizeof m->emmc_drive, "if=none,id=emmc0,format=raw,cache=directsync,file=%s",
		         path);
		if (m->emmc_rpmb != 0ull)
			snprintf(m->emmc_device, sizeof m->emmc_device,
			         "emmc,drive=emmc0,boot-partition-size=%llu,rpmb-partition-size=%llu",
			         m->emmc_boot, m->emmc_rpmb);
		else
			snprintf(m->emmc_device, sizeof m->emmc_device, "emmc,drive=emmc0,boot-partition-size=%llu",
			         m->emmc_boot);
		argv[n++] = "-device";
		argv[n++] = "sdhci-pci";
		argv[n++] = "-drive";
		argv[n++] = m->emmc_drive;
		argv[n++] = "-device";
		argv[n++] = m->emmc_device;
	}
	/* Each NOR flash, the file mapped shared, so the guest's stores are
	 * the file's; in the media's order, which the agent finds them in. */
	for (unsigned i = 0u; i < m->flash_count; i++) {
		char path[4300];

		escaped(path, sizeof path, m->flash_path[i]);
		snprintf(m->flash_object[i], sizeof m->flash_object[i],
		         "memory-backend-file,id=flash%u,mem-path=%s,size=%llu,share=on", i, path,
		         m->flash_size[i]);
		snprintf(m->flash_device[i], sizeof m->flash_device[i], "ivshmem-plain,memdev=flash%u", i);
		argv[n++] = "-object";
		argv[n++] = m->flash_object[i];
		argv[n++] = "-device";
		argv[n++] = m->flash_device[i];
		if (!m->flash_modelled)
			continue;
		escaped(path, sizeof path, m->flash_model[i].state);
		snprintf(m->flash_model[i].object, sizeof m->flash_model[i].object,
		         "memory-backend-file,id=flashstate%u,mem-path=%s,size=%llu,share=on", i, path,
		         m->flash_model[i].state_size);
		snprintf(m->flash_model[i].device, sizeof m->flash_model[i].device,
		         "ivshmem-plain,memdev=flashstate%u", i);
		argv[n++] = "-object";
		argv[n++] = m->flash_model[i].object;
		argv[n++] = "-device";
		argv[n++] = m->flash_model[i].device;
	}
	argv[n++] = "-accel";
	argv[n++] = m->emu ? "tcg" : "kvm";
	/* A clock that is the count of instructions run, a nanosecond each,
	 * which never runs ahead while the guest waits: the guest's own time
	 * then the same whatever the host's load. */
	if (m->counted_clock) {
		argv[n++] = "-icount";
		argv[n++] = "shift=0,sleep=off,align=off";
	}
	argv[n++] = "-cpu";
	argv[n++] = m->emu ? (m->x86_cpu != NULL ? m->x86_cpu : "max") : "host";
	argv[n++] = "-m";
	argv[n++] = memory;
	if (m->virtiofsd != NULL || m->gpu == 2 || has_vhost(m)) {
		/* The daemon reads and writes the guest's buffers itself, so its
		 * memory has to be shareable; so does Venus, whose blobs are the
		 * guest's memory mapped by the host. */
		snprintf(shared_memory, sizeof shared_memory, "memory-backend-memfd,id=mem,size=%luM,share=on",
		         m->memory_mib);
		argv[n++] = "-object";
		argv[n++] = shared_memory;
		argv[n++] = "-machine";
		argv[n++] = "memory-backend=mem";
	}
	argv[n++] = "-smp";
	argv[n++] = cpus;
	argv[n++] = "-kernel";
	argv[n++] = kernel;
	argv[n++] = "-initrd";
	argv[n++] = initrd;
	argv[n++] = "-append";
	argv[n++] = m->append;
	argv[n++] = "-device";
	argv[n++] = "virtio-serial-pci";
	argv[n++] = "-chardev";
	argv[n++] = console;
	argv[n++] = "-device";
	argv[n++] = "virtconsole,chardev=console";
	/* A machine that wakes is held when its guest powers off, not
	 * ended: off, until a wake resets it (power_cycle). */
	if (m->wake_lan || m->wake_rtc)
		argv[n++] = "-no-shutdown";
	/* Held at its start until its sound is captured (audio_begins), so a
	 * sound at boot is in the log. */
	if (m->audio_wanted)
		argv[n++] = "-S";
	/* A sleeping machine's QMP, at the descriptor after the agent's. */
	if (m->monitor_peer >= 0) {
		snprintf(monitor_chardev, sizeof monitor_chardev, "socket,id=monitor,fd=%u",
		         SEGMENT_FD + m->segment_count + (cid == 0u ? 1u : 0u));
		argv[n++] = "-chardev";
		argv[n++] = monitor_chardev;
		argv[n++] = "-mon";
		argv[n++] = "chardev=monitor,mode=control";
	}
	/* Its serial lines, a 16550 each on the core's relay, at the
	 * descriptors after the monitor's. */
	for (unsigned i = 0u; i < m->line_count; i++) {
		snprintf(line_chardev[i], sizeof line_chardev[i], "socket,id=line%u,fd=%u", i,
		         SEGMENT_FD + m->segment_count + (cid == 0u ? 1u : 0u) + (m->monitor_peer >= 0 ? 1u : 0u) + i);
		snprintf(line_device[i], sizeof line_device[i], "isa-serial,chardev=line%u,index=%u", i,
		         m->line_index[i]);
		argv[n++] = "-chardev";
		argv[n++] = line_chardev[i];
		argv[n++] = "-device";
		argv[n++] = line_device[i];
	}
	/* Its devices (section 4.13). A USB device on an xHCI controller of
	 * the guest's, by the host's bus and port, so it is followed when it
	 * resets and comes back at a new address, as a board does; a serial or
	 * parallel port the host's node behind an ISA port of the guest's,
	 * ttySN and parportN in turn, which the agent links from the host's
	 * path. */
	for (unsigned i = 0u; i < m->device_count; i++) {
		const hull_device *d = &m->device[i];
		char               node[520];

		/* A port root mode gave is the node hull-root made, the user's. */
		escaped(node, sizeof node, d->host.granted[0] != '\0' ? d->host.granted : d->host.node);
		/* A GPIO chip or an I2C bus: its vhost-device daemon's socket. */
		if (d->kind == HULL_DEVICE_GPIO || d->kind == HULL_DEVICE_I2C) {
			snprintf(device_chardev[i], sizeof device_chardev[i],
			         "socket,id=vh%u,path=%s/vhost-%u.sock0", i, dir_at, i);
			snprintf(device_device[i], sizeof device_device[i], "%s,chardev=vh%u",
			         d->kind == HULL_DEVICE_GPIO ? "vhost-user-gpio-pci" : "vhost-user-i2c-pci", i);
			argv[n++] = "-chardev";
			argv[n++] = device_chardev[i];
			argv[n++] = "-device";
			argv[n++] = device_device[i];
			continue;
		}
		if (d->kind == HULL_DEVICE_USB) {
			const char *ports = strchr(d->host.port, '-');

			if (!usb) {
				argv[n++] = "-device";
				argv[n++] = "qemu-xhci,id=usb";
				usb = 1;
			}
			/* A device on another host: usbredir's stream, the far
			 * usbredirect's port forwarded by ssh to a socket here,
			 * connected again until the far side listens. */
			if (d->remote[0] != '\0') {
				snprintf(device_chardev[i], sizeof device_chardev[i],
				         "socket,id=ur%u,path=%s/usbredir-%u.sock,reconnect-ms=250", i, dir_at, i);
				snprintf(device_device[i], sizeof device_device[i],
				         "usb-redir,chardev=ur%u,bus=usb.0", i);
				argv[n++] = "-chardev";
				argv[n++] = device_chardev[i];
				argv[n++] = "-device";
				argv[n++] = device_device[i];
				continue;
			}
			snprintf(device_device[i], sizeof device_device[i],
			         "usb-host,bus=usb.0,hostbus=%u,hostport=%s", d->host.bus,
			         ports != NULL ? ports + 1 : d->host.port);
			argv[n++] = "-device";
			argv[n++] = device_device[i];
		} else if (d->kind == HULL_DEVICE_SERIAL) {
			snprintf(device_chardev[i], sizeof device_chardev[i], "serial,id=d%u,path=%s", i, node);
			snprintf(device_device[i], sizeof device_device[i], "isa-serial,chardev=d%u,index=%u",
			         i, serial++);
			argv[n++] = "-chardev";
			argv[n++] = device_chardev[i];
			argv[n++] = "-device";
			argv[n++] = device_device[i];
		} else if (d->kind == HULL_DEVICE_PCI) {
			/* Behind a PCIe root port of its own, as a card in a real
			 * slot is: a driver reading its link from the bridge above
			 * it oopses on the root bus, where there is none (section
			 * 5.0). q35 and virt have PCIe; pseries and s390x do not. */
			int port = !m->micro && !m->s390x && !m->ppc64le;

			if (port) {
				snprintf(device_chardev[i], sizeof device_chardev[i],
				         "pcie-root-port,id=hullport%u,chassis=%u,slot=%u", i, i + 1u, i + 1u);
				argv[n++] = "-device";
				argv[n++] = device_chardev[i];
			}
			snprintf(device_device[i], sizeof device_device[i],
			         port ? "vfio-pci,host=%s,bus=hullport%u" : "vfio-pci,host=%s", d->host.port, i);
			argv[n++] = "-device";
			argv[n++] = device_device[i];
		} else if (d->kind == HULL_DEVICE_PARALLEL) {
			snprintf(device_chardev[i], sizeof device_chardev[i], "parallel,id=d%u,path=%s", i,
			         node);
			snprintf(device_device[i], sizeof device_device[i],
			         "isa-parallel,chardev=d%u,index=%u", i, parallel++);
			argv[n++] = "-chardev";
			argv[n++] = device_chardev[i];
			argv[n++] = "-device";
			argv[n++] = device_device[i];
		}
	}
	/* The root: the directory shared, or under (projection block) its
	 * image, a virtio disk by the tag the share would have had. */
	if (m->block_root) {
		char image[4300];

		snprintf(image, sizeof image, "%s/root.img", m->dir);
		escaped(path, sizeof path, image);
		snprintf(root, sizeof root, "file=%s,format=raw,if=none,id=rootdisk%s", path,
		         m->readonly_root ? ",readonly=on" : "");
		argv[n++] = "-drive";
		argv[n++] = root;
		argv[n++] = "-device";
		argv[n++] = "virtio-blk-pci,drive=rootdisk,serial=root";
		/* A sleeping machine's swap, where its hibernation image goes,
		 * which the agent finds by its serial. */
		if (m->sleep) {
			snprintf(image, sizeof image, "%s/swap.img", m->dir);
			escaped(path, sizeof path, image);
			snprintf(swap, sizeof swap, "file=%s,format=raw,if=none,id=swapdisk", path);
			argv[n++] = "-drive";
			argv[n++] = swap;
			argv[n++] = "-device";
			argv[n++] = "virtio-blk-pci,drive=swapdisk,serial=hull-swap";
		}
	} else if (m->virtiofsd != NULL) {
		argv[n++] = "-chardev";
		argv[n++] = "socket,id=vfsroot,path=vfs-root.sock";
		argv[n++] = "-device";
		argv[n++] = "vhost-user-fs-pci,chardev=vfsroot,tag=root";
	} else {
		argv[n++] = "-fsdev";
		argv[n++] = root;
		argv[n++] = "-device";
		argv[n++] = "virtio-9p-pci,fsdev=root,mount_tag=root";
	}
	for (unsigned i = 0u; i < m->volume_count; i++) {
		char staged[4300];

		/* An image is a virtio disk, found in the guest by its
		 * serial, the tag a share would have had. */
		if (m->volume_block[i] != NULL) {
			escaped(path, sizeof path, m->volume_host[i]);
			snprintf(fsdev[i], sizeof fsdev[i], "file=%s,format=raw,if=none,id=v%u%s", path,
			         i, m->volume_readonly[i] ? ",readonly=on" : "");
			snprintf(device[i], sizeof device[i], "virtio-blk-pci,drive=v%u,serial=v%u", i, i);
			argv[n++] = "-drive";
			argv[n++] = fsdev[i];
			argv[n++] = "-device";
			argv[n++] = device[i];
			continue;
		}
		if (m->virtiofsd != NULL) {
			snprintf(fsdev[i], sizeof fsdev[i], "socket,id=vfsv%u,path=vfs-v%u.sock", i, i);
			snprintf(device[i], sizeof device[i], "vhost-user-fs-pci,chardev=vfsv%u,tag=v%u", i, i);
			argv[n++] = "-chardev";
			argv[n++] = fsdev[i];
			argv[n++] = "-device";
			argv[n++] = device[i];
			continue;
		}
		snprintf(staged, sizeof staged, "%s/v%u/merged", m->dir, i);
		escaped(path, sizeof path, m->volume_stack[i].count > 0u || m->volume_file[i] ? staged :
		                           m->volume_host[i]);
		snprintf(fsdev[i], sizeof fsdev[i], "local,id=v%u,path=%s,security_model=none%s", i,
		         path, m->volume_readonly[i] ? ",readonly=on" : "");
		snprintf(device[i], sizeof device[i], "virtio-9p-pci,fsdev=v%u,mount_tag=v%u", i, i);
		argv[n++] = "-fsdev";
		argv[n++] = fsdev[i];
		argv[n++] = "-device";
		argv[n++] = device[i];
	}
	/* The guest runs this release's kernel, so its modules are that
	 * release's on the host: shared read-only, for the agent to mount where
	 * modprobe in the machine looks, as a test of network software loads
	 * mac80211_hwsim or pppoe; hull's own kernel's are those `make kernel`
	 * built beside it. A path kernel the host has no modules for is taken
	 * to have its drivers built in, and gets no share. */
	if (share_modules) {
		snprintf(path, sizeof path, "%s", modules_dir);
		escaped(modules_at, sizeof modules_at, path);
		snprintf(modules, sizeof modules,
		         "local,id=modules,path=%s,security_model=none,readonly=on", modules_at);
		argv[n++] = "-fsdev";
		argv[n++] = modules;
		argv[n++] = "-device";
		argv[n++] = "virtio-9p-pci,fsdev=modules,mount_tag=modules";
	}
	/* (ssh true)'s fallback, the sshd `hull sshd fetch` put in the cache,
	 * shared read-only for the agent to run where the image has no sshd of
	 * its own (section 8.1 item 3); an arm64 machine's is arm64's, `--arch
	 * arm64`'s, where amd64's would not run. Not fetched, there is no share, and the
	 * agent says so if the image needs it. */
	if (m->ssh.data != NULL && hull_sshd_dir_of(guest_arch(m), path, sizeof path) == 0) {
		char dropbear[8600];

		snprintf(dropbear, sizeof dropbear, "%s/%s", path, HULL_SSHD_DROPBEAR);
		if (access(dropbear, R_OK) == 0) {
			escaped(sshd_at, sizeof sshd_at, path);
			snprintf(sshd, sizeof sshd,
			         "local,id=sshd,path=%s,security_model=none,readonly=on", sshd_at);
			argv[n++] = "-fsdev";
			argv[n++] = sshd;
			argv[n++] = "-device";
			argv[n++] = "virtio-9p-pci,fsdev=sshd,mount_tag=sshd";
		}
	}
	/* Randomness for the guest's kernel from the host's: a guest on a
	 * processor with no RDRAND has only its own few interrupts to seed
	 * from, and getrandom() in it, an sshd's first of all, blocked past a
	 * minute here (section 8.1). Its driver is a module on the host's
	 * kernel, loaded where there is one. */
	/* A composefs root's image, its directory read-only: the agent
	 * mounts the image as erofs, over the objects the root share is. */
	if (m->composefs != NULL) {
		char dir_[4200];

		snprintf(dir_, sizeof dir_, "%.*s", (int)(strrchr(m->composefs, '/') - m->composefs),
		         m->composefs);
		escaped(cfs_at, sizeof cfs_at, dir_);
		snprintf(cfs, sizeof cfs, "local,id=cfs,path=%s,security_model=none,readonly=on", cfs_at);
		argv[n++] = "-fsdev";
		argv[n++] = cfs;
		argv[n++] = "-device";
		argv[n++] = "virtio-9p-pci,fsdev=cfs,mount_tag=cfs";
	}
	/* fs-verity's objects disk, written only in a snapshot qemu discards:
	 * the guest enables verity on each file, which writes its Merkle
	 * tree, and the store's disk stays as made, for every machine of it. */
	if (m->verity_disk != NULL) {
		escaped(cfs_at, sizeof cfs_at, m->verity_disk);
		snprintf(verity_drive, sizeof verity_drive,
		         "file=%s,format=raw,if=none,id=objects,snapshot=on", cfs_at);
		argv[n++] = "-drive";
		argv[n++] = verity_drive;
		argv[n++] = "-device";
		argv[n++] = "virtio-blk-pci,drive=objects,serial=objects";
	}
	argv[n++] = "-device";
	argv[n++] = "virtio-rng-pci";
	if (cid != 0u) {
		argv[n++] = "-device";
		argv[n++] = vsock;
	} else {
		argv[n++] = "-chardev";
		argv[n++] = agent_chardev;
		argv[n++] = "-device";
		argv[n++] = m->transport == 3 ? "isa-serial,chardev=agent" :
		            m->sleep ? "virtserialport,chardev=agent,name=hull.agent,id=agent" :
		                       "virtserialport,chardev=agent,name=hull.agent";
	}
	if (m->screen) {
		argv[n++] = "-device";
		argv[n++] = m->gpu == 2 ? "virtio-gpu-gl-pci,venus=on,blob=on,hostmem=4G" :
		            m->gpu == 1 ? "virtio-gpu-gl-pci" : "virtio-gpu-pci";
		argv[n++] = "-device";
		argv[n++] = "virtio-keyboard-pci";
		argv[n++] = "-device";
		argv[n++] = "virtio-tablet-pci";
	}
	if (m->sound) {
		/* Heard where the screen is shown here; by VNC, or with no screen
		 * at all, the audio log's alone, played to nothing. */
		const char *backend = m->vnc || !m->screen ? "none" : hull_audio_backend();

		/* Playback alone on ALSA, as a pc's: its default device with no
		 * sound server is dmix, whose capture fails at every voice. */
		snprintf(audiodev, sizeof audiodev, "%s,id=sound%s", backend,
		         strcmp(backend, "alsa") == 0 ? ",in.dev=null" : "");
		argv[n++] = "-audiodev";
		argv[n++] = audiodev;
		argv[n++] = "-device";
		argv[n++] = "virtio-sound-pci,audiodev=sound";
	}
	if (!m->no_network) {
		argv[n++] = "-netdev";
		argv[n++] = netdev;
		argv[n++] = "-device";
		/* An s390x guest's PCI is zPCI, which loads no option ROM, and
		 * s390x Debian's qemu ships none: without romfile= qemu looked
		 * for efi-virtio.rom and would not start (the s390x host's own
		 * machine, 2026-11-13). pseries the same: SLOF drives virtio-net
		 * itself, and ppc64el Debian's qemu ships no ROM either (the
		 * ppc64le host's own machine, 2026-11-24). On an x86 host the
		 * ROM is there, x86's qemu's, and hid both. */
		argv[n++] = m->s390x || m->ppc64le ? "virtio-net-pci,netdev=net,romfile=" :
		            "virtio-net-pci,netdev=net";
	}
	/* After passt's, so that eth0 is its, and each segment the next. */
	for (unsigned i = 0u; i < m->segment_count; i++) {
		char mac[24];

		segment_mac(m, i, mac, sizeof mac);
		snprintf(segment_netdev[i], sizeof segment_netdev[i],
		         "stream,id=s%u,addr.type=fd,addr.str=%u", i, SEGMENT_FD + i);
		snprintf(segment_device[i], sizeof segment_device[i], "virtio-net-pci,netdev=s%u,mac=%s%s",
		         i, mac, m->s390x || m->ppc64le ? ",romfile=" : "");
		argv[n++] = "-netdev";
		argv[n++] = segment_netdev[i];
		argv[n++] = "-device";
		argv[n++] = segment_device[i];
	}
	/* The modem, by usbredir from hull modem-device, which listens there;
	 * connected again where qemu starts first. */
	if (m->modem) {
		static char modem_chardev[4400];

		if (!usb) {
			argv[n++] = "-device";
			argv[n++] = "qemu-xhci,id=usb";
			usb = 1;
		}
		snprintf(modem_chardev, sizeof modem_chardev,
		         "socket,id=modem,path=%s/modem.sock,reconnect-ms=250", dir_at);
		argv[n++] = "-chardev";
		argv[n++] = modem_chardev;
		argv[n++] = "-device";
		argv[n++] = "usb-redir,chardev=modem,bus=usb.0";
	}
	/* A microvm has no PCI bus: each virtio device is the same device on
	 * virtio-mmio, by its other name, done here so that none is left out.
	 * s390-ccw-virtio takes the -pci ones on its zPCI bus, as they are. */
	for (unsigned i = 1u; m->micro && i < n; i++) {
		const char *pci = strcmp(argv[i - 1u], "-device") == 0 ? strstr(argv[i], "-pci") : NULL;

		if (pci != NULL && mmio_count < MICROVM_TRANSPORTS) {
			snprintf(mmio[mmio_count], sizeof mmio[mmio_count], "%.*s-device%s",
			         (int)(pci - argv[i]), argv[i], pci + 4);
			argv[i] = mmio[mmio_count++];
		}
	}
	argv[n] = NULL;

	/* The parent maps the user's subordinate range into the child's user
	 * namespace from outside, by newuidmap, where a stored tree's owners
	 * are to be given back: so the child unshares, says so over `ready`,
	 * and waits on `decide` for the word on its ids. */
	if (pipe2(ready, O_CLOEXEC) != 0 || pipe2(decide, O_CLOEXEC) != 0) {
		fprintf(stderr, "qemu-system-x86_64: pipe: %s\n", strerror(errno));
		return -1;
	}

	pid = fork();
	if (pid == 0) {
		int null = open("/dev/null", O_RDWR);
		int out  = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0600);

		/* Dead with the core, unless kept for the next (adopt()). */
		if (!m->keep)
			prctl(PR_SET_PDEATHSIG, SIGKILL);
		setsid();
		if (null < 0 || out < 0)
			_exit(126);
		dup2(null, 0);
		dup2(out, 1);
		dup2(out, 2);
		/* qemu in a user namespace where the user is root, as a chroot
		 * machine is: its 9p server then shows the guest the user's files
		 * as root's. Outside one it showed them as the user's own uid, so
		 * a setuid-root program was setuid to the user in the guest, and
		 * root running mount, su or sudo ran them as the user, which
		 * systemd's mount units met first. Its devices are opened by the
		 * user's own rights, groups included, which a user namespace
		 * keeps; passt is outside it, by the descriptor below.
		 *
		 * The maps come before the fd work, so the namespace is there for
		 * the parent to map into while the child waits. Where a stored
		 * tree's owners are to be given back, the parent maps the user's
		 * subordinate range beside root from outside, by newuidmap, so a
		 * file given to another id is that id in the guest and not
		 * nobody; `M` then, the range already mapped, its groups kept,
		 * since /dev/kvm is the group kvm's on many a host; `S`, no
		 * range, map the one uid here, as a process may itself. */
		if (unshare(CLONE_NEWUSER | (m->host_overlay || m->staged ? CLONE_NEWNS : 0)) != 0) {
			fprintf(stderr, "qemu-system-x86_64: a user namespace: %s\n", strerror(errno));
			_exit(126);
		}
		{
			char said = 0;

			close(ready[0]);
			close(decide[1]);
			if (write(ready[1], "r", 1u) != 1 || read(decide[0], &said, 1u) != 1) {
				fprintf(stderr, "qemu-system-x86_64: the uid map: %s\n", strerror(errno));
				_exit(126);
			}
			close(ready[1]);
			close(decide[0]);
			if (said != 'M' &&
			    (!write_map("/proc/self/setgroups", "deny", 0u) ||
			     !write_map("/proc/self/uid_map", "0 %u 1", (unsigned)uid) ||
			     !write_map("/proc/self/gid_map", "0 %u 1", (unsigned)gid))) {
				fprintf(stderr, "qemu-system-x86_64: a user namespace: %s\n", strerror(errno));
				_exit(126);
			}
		}
		/* passt's socket at NETWORK_FD, each segment's port after it, and
		 * nothing of the core's: its sockets, its lock, the map pipes. Each
		 * is moved above them all first, so that none is closed by
		 * another's dup2; a dup carries no CLOEXEC. */
		{
			int      moved_network = -1;
			int      moved[MAX_SEGMENTS];
			int      moved_agent = -1;
			int      moved_monitor = -1;
			int      moved_line[MAX_LINES];
			unsigned after = SEGMENT_FD + m->segment_count;

			if (m->network >= 0 && (moved_network = fcntl(m->network, F_DUPFD, 64)) < 0)
				_exit(126);
			for (unsigned i = 0u; i < m->segment_count; i++)
				if ((moved[i] = fcntl(m->segment_fd[i], F_DUPFD, 64)) < 0)
					_exit(126);
			if (cid == 0u && (moved_agent = fcntl(m->agent_listen, F_DUPFD, 64)) < 0)
				_exit(126);
			if (m->monitor_peer >= 0 &&
			    (moved_monitor = fcntl(m->monitor_peer, F_DUPFD, 64)) < 0)
				_exit(126);
			for (unsigned i = 0u; i < m->line_count; i++)
				if ((moved_line[i] = fcntl(m->line_fd[i], F_DUPFD, 64)) < 0)
					_exit(126);
			if (moved_network >= 0 ? dup2(moved_network, NETWORK_FD) < 0 :
			                         close(NETWORK_FD) != 0 && errno != EBADF)
				_exit(126);  /* (network none): no passt */
			for (unsigned i = 0u; i < m->segment_count; i++)
				if (dup2(moved[i], (int)(SEGMENT_FD + i)) < 0)
					_exit(126);
			/* The agent's serial socket after the segments' ports. */
			if (moved_agent >= 0 && dup2(moved_agent, (int)after++) < 0)
				_exit(126);
			/* And the monitor's after it, as spawn's argv names it. */
			if (moved_monitor >= 0 && dup2(moved_monitor, (int)after++) < 0)
				_exit(126);
			/* Each serial line's port after it, as spawn's argv names them. */
			for (unsigned i = 0u; i < m->line_count; i++)
				if (dup2(moved_line[i], (int)after++) < 0)
					_exit(126);
			syscall(SYS_close_range, after, ~0u, 0u);
		}
		if ((m->host_overlay || m->staged) &&
		    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0) {
			fprintf(stderr, "qemu-system-x86_64: making mounts private: %s\n", strerror(errno));
			_exit(126);
		}
		if (m->host_overlay) {
			const char *failed = stage_overlay(m);

			if (failed != NULL) {
				fprintf(stderr, "qemu-system-x86_64: the overlay: %s: %s\n", failed,
				        strerror(errno));
				_exit(126);
			}
			/* stage_overlay left the cwd the machine's directory, with
			 * the overlay at merged/: a stored tree's owners are given
			 * back there before qemu starts, which copies each file so
			 * given up into the overlay's tmpfs, as on chroot. The 9p
			 * share then shows the guest each as its owner, where the
			 * range above holds the id, and nobody where it does not. */
			if (m->owners != NULL) {
				int list = open(m->owners, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);

				if (list < 0) {
					fprintf(stderr, "qemu-system-x86_64: the owners' file: %s\n",
					        strerror(errno));
					_exit(126);
				}
				hull_give_owners(list, "merged/", 2);
			}
		}
		/* Each volume that is a stack, staged as the root's overlay is,
		 * in v0, v1, ... of the machine's directory. */
		for (unsigned i = 0u; i < m->volume_count; i++) {
			char        at[4300];
			const char *failed = NULL;

			if (m->volume_stack[i].count == 0u && !m->volume_file[i])
				continue;
			snprintf(at, sizeof at, "%s/v%u", m->dir, i);
			if (mkdir(at, 0700) != 0)
				failed = "its staging";
			if (failed == NULL && m->volume_file[i])
				failed = stage_file(m->volume_host[i], at);
			else if (failed == NULL)
				failed = hull_stack_stage(&m->volume_stack[i], at);
			if (failed != NULL) {
				fprintf(stderr, "qemu-system-x86_64: volume %u: %s: %s\n", i, failed,
				        strerror(errno));
				_exit(126);
			}
		}
		if (m->virtiofsd != NULL && !virtiofs_daemons(m))
			_exit(126);
		if (m->x_display != NULL) {
			setenv("DISPLAY", m->x_display, 1);
			if (m->xauthority != NULL)
				setenv("XAUTHORITY", m->xauthority, 1);
			/* What SDL and Mesa would otherwise leave behind them. */
			setenv("DBUS_SESSION_BUS_ADDRESS", "disabled:", 1);
			setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
		}
		execvp(argv[0], (char *const *)argv);
		fprintf(stderr, "qemu-system-x86_64: %s\n", strerror(errno));
		_exit(127);
	}
	/* The child unshared its user namespace and waits: map the user's
	 * subordinate range into it from outside, where a stored tree's owners
	 * are to be given back, an export is to keep what the guest gives, or a
	 * database gives its data's volume to its own user (volumes_given).
	 * Where the host grants the user a range, so a chown
	 * inside to one of those ids works; else let the child map its one uid.
	 * A fork that failed, or a child gone before it said anything, leaves
	 * nothing to map and the launch fails below. */
	close(ready[1]);
	close(decide[0]);
	if (pid > 0) {
		char hello = 0;

		if (read(ready[0], &hello, 1u) == 1) {
			char said = (volumes_given(m) || m->owners != NULL || m->export != NULL) &&
			            hull_map_many(pid, uid, gid) ? 'M' : 'S';

			m->many = said == 'M';
			if (write(decide[1], &said, 1u) != 1) {
				/* the child reads its end closed, and exits */
			}
		}
	}
	close(ready[0]);
	close(decide[1]);
	return pid;
}

/* Is qemu still there? Not reaped: the reader reaps it. */
static int qemu_gone(const hull_machine *m)
{
	siginfo_t info;

	if (m->adopted) {
		struct pollfd fd = { m->pidfd, POLLIN, 0 };

		return poll(&fd, 1u, 0) != 0;
	}
	memset(&info, 0, sizeof info);
	return waitid(P_PID, (id_t)m->qemu, &info, WEXITED | WNOHANG | WNOWAIT) != 0 ||
	       info.si_pid == m->qemu;
}

/* The last line `file` in the machine's directory holds, for a reason. */
static void last_line(const hull_machine *m, const char *file, char *out, size_t cap)
{
	char    path[4200];
	size_t  length = 0u;
	uint8_t *data;
	char    *text;
	char    *line;

	out[0] = '\0';
	snprintf(path, sizeof path, "%s/%s", m->dir, file);
	if ((data = slurp(path, &length)) == NULL)
		return;
	text = (char *)data;
	text[length] = '\0';
	while (length > 0u && (text[length - 1u] == '\n' || text[length - 1u] == '\r'))
		text[--length] = '\0';
	line = strrchr(text, '\n');
	snprintf(out, cap, "%s", line != NULL ? line + 1 : text);
	free(data);
	/* VFIO's refusal of a host whose IOMMU does not remap interrupts --
	 * Linux turns remapping off on Intel 5500/5520 chipsets for an
	 * erratum, as on this project's ML350 G6 -- which qemu gives as
	 * "Operation not permitted" and nothing more: the cause and root's
	 * fix said, so the user is not left guessing at memlock or the node. */
	if (strstr(out, "Failed to set iommu for container: Operation not permitted") != NULL) {
		char  unsafe[8] = "";
		FILE *f = fopen("/sys/module/vfio_iommu_type1/parameters/allow_unsafe_interrupts", "re");

		if (f != NULL) {
			if (fgets(unsafe, sizeof unsafe, f) == NULL)
				unsafe[0] = '\0';
			fclose(f);
		}
		if (unsafe[0] == 'N')
			snprintf(out + strlen(out), cap - strlen(out),
			         " -- this host's IOMMU does not remap interrupts, and VFIO refuses a device "
			         "unless vfio_iommu_type1's allow_unsafe_interrupts is Y: root's to set, at "
			         "/sys/module/vfio_iommu_type1/parameters/allow_unsafe_interrupts or by a "
			         "modprobe option, a guest then able to forge interrupts to the host");
	}
}

/* Whether this qemu has the machine: a distribution may leave it out, and
 * once asked is enough for a core. */
static int qemu_has_microvm(void)
{
	static int known = -1;
	char       text[16384];

	if (known < 0)
		known = help_text("qemu-system-x86_64", "-M", "help", text, sizeof text) &&
		        strstr(text, "\nmicrovm ") != NULL;
	return known;
}

/* Whether this start is a microvm (section 5.2), and if so kernel, which
 * holds vmlinuz-hull's path, becomes vmlinux-hull's: qemu enters that
 * directly by PVH, where a bzImage goes through firmware and decompressing.
 * Only hull's kernel is known to have virtio-mmio and PVH, a distribution's
 * having the first as a module and no way to say so; KVM's alone, 5 boots of
 * 30 hanging before the console under TCG, measured, and none of q35's; and a
 * microvm has no bus for a device of the host's or a UART for the agent.
 * Anything else is q35. */
static int micro_fits(const hull_machine *m, char *kernel, size_t cap)
{
	char        elf[4300];
	char       *slash;
	unsigned    transports = MICROVM_FIXED + m->volume_count + m->segment_count + (m->sound ? 1u : 0u);

	if (m->profile_full || m->hal9001 || m->sleep || m->iommu || m->arm64 || m->riscv64 || m->s390x || m->arm ||
	    m->emu || m->screen || m->flash_count != 0u || m->emmc_path != NULL ||
	    m->device_count != 0u || m->line_count != 0u || m->modem ||
	    m->transport == 3 ||
	    transports > MICROVM_TRANSPORTS || !qemu_has_microvm())
		return 0;
	snprintf(elf, sizeof elf, "%s", kernel);
	slash = strrchr(elf, '/');
	if (slash == NULL || (size_t)(slash - elf) + sizeof "/vmlinux-hull" > sizeof elf)
		return 0;
	memcpy(slash, "/vmlinux-hull", sizeof "/vmlinux-hull");
	if (access(elf, R_OK) != 0)
		return 0;
	snprintf(kernel, cap, "%s", elf);
	return 1;
}

/* The agent's channel for a new machine: 1, vsock; 0, a virtio-serial
 * port behind a unix socket, which needs nothing of the host's -- some
 * hosts keep /dev/vhost-vsock to a group the user is not in. (transport
 * auto), the default, takes vsock where it is open to the user. */
static int transport(const hull_machine *m)
{
	if (m->transport >= 2)
		return 0;
	return m->transport == 1 || access("/dev/vhost-vsock", R_OK | W_OK) == 0;
}

/* The serial port's socket, agent.sock in the machine's directory, as an
 * address through /proc/self/fd, which a socket's address holds whatever
 * the directory's length; `*dir` is the descriptor that names it, for the
 * caller to close. 0, or -1. */
static int agent_address(const hull_machine *m, struct sockaddr_un *address, int *dir)
{
	memset(address, 0, sizeof *address);
	address->sun_family = AF_UNIX;
	if ((*dir = open(m->dir, O_PATH | O_DIRECTORY | O_CLOEXEC)) < 0)
		return -1;
	snprintf(address->sun_path, sizeof address->sun_path, "/proc/self/fd/%d/agent.sock", *dir);
	return 0;
}

/* Read from a UART's socket to the agent's ready line, before `deadline`,
 * what comes before it -- the line's tail of an earlier open, a byte the
 * firmware wrote -- thrown away. 1 where it came. */
static int uart_ready(hull_machine *m, int fd, time_t deadline)
{
	static const char ready[] = "hull-agent ready\n";
	size_t            matched = 0u;

	while (matched < sizeof ready - 1u && !qemu_gone(m)) {
		struct pollfd one = { fd, POLLIN, 0 };
		long          left = (long)(deadline - time(NULL));
		char          c;

		if (left <= 0 || poll(&one, 1u, 500) < 0)
			return 0;
		if (one.revents == 0)
			continue;
		if (read(fd, &c, 1u) != 1)
			return 0;
		matched = c == ready[matched] ? matched + 1u : c == ready[0] ? 1u : 0u;
	}
	return matched == sizeof ready - 1u;
}

/* The serial port's socket bound and listening, for qemu. -1 where not. */
static int agent_socket(const hull_machine *m)
{
	struct sockaddr_un address;
	int                dir;
	int                fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);

	if (fd < 0)
		return -1;
	if (agent_address(m, &address, &dir) != 0) {
		close(fd);
		return -1;
	}
	if (bind(fd, (struct sockaddr *)&address, sizeof address) != 0 || listen(fd, 1) != 0) {
		close(dir);
		close(fd);
		return -1;
	}
	close(dir);
	return fd;
}

/* Connect to the agent, while qemu lives, for the machine's boot_limit:
 * BOOT_LIMIT seconds under KVM, emu's own under TCG. */
static int dial(hull_machine *m, uint32_t cid)
{
	time_t deadline = time(NULL) + (m->boot_limit > 0 ? m->boot_limit : BOOT_LIMIT);

	/* The serial port's socket: qemu listens on it as soon as it runs,
	 * and holds what is written until the agent opens the port, so the
	 * hello sent at once is read when the guest is up. */
	if (cid == 0u) {
		struct sockaddr_un address;
		int                dir;

		if (agent_address(m, &address, &dir) != 0)
			return -1;
		while (time(NULL) < deadline && !qemu_gone(m)) {
			int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);

			if (fd < 0)
				break;
			if (connect(fd, (struct sockaddr *)&address, sizeof address) == 0) {
				close(dir);
				/* A UART: nothing sent before the agent says it may be,
				 * its open clearing the FIFO what came before went into. */
				if (m->transport == 3 && !uart_ready(m, fd, deadline)) {
					close(fd);
					return -1;
				}
				return fd;
			}
			close(fd);
			{
				struct timespec pause = { 0, 20000000L };

				nanosleep(&pause, NULL);
			}
		}
		close(dir);
		return -1;
	}
	while (time(NULL) < deadline && !qemu_gone(m)) {
		struct sockaddr_vm address;
		/* Under TCG the guest's answer to a connect can take longer than
		 * 200 ms: the connect timed out here, was closed, and the agent,
		 * which had accepted it, took its host as gone and powered the
		 * machine off, saying nothing -- a third of an arm machine's
		 * starts under emu, 2026-11-13. */
		struct timeval     patience = { m->emu ? 5 : 0, m->emu ? 0 : 200000 };
		int                fd = socket(AF_VSOCK, SOCK_STREAM | SOCK_CLOEXEC, 0);

		if (fd < 0)
			return -1;
		setsockopt(fd, AF_VSOCK, SO_VM_SOCKETS_CONNECT_TIMEOUT, &patience, sizeof patience);
		memset(&address, 0, sizeof address);
		address.svm_family = AF_VSOCK;
		address.svm_cid    = cid;
		address.svm_port   = AGENT_PORT;
		if (connect(fd, (struct sockaddr *)&address, sizeof address) == 0)
			return fd;
		close(fd);
		{
			struct timespec pause = { 0, 20000000L };

			nanosleep(&pause, NULL);
		}
	}
	return -1;
}

static void send_msg(hull_machine *m, hull_msg *msg)
{
	pthread_mutex_lock(&m->send_lock);
	if (m->connected && hull_wire_send(m->wire.fd, msg) != 0)
		m->connected = 0;
	pthread_mutex_unlock(&m->send_lock);
	hull_msg_free(msg);
}

/* The agent's next message, within `seconds`. */
static hull_wire_status hear(hull_machine *m, hull_sexpr_doc *body, int seconds)
{
	time_t deadline = time(NULL) + seconds;

	for (;;) {
		struct pollfd    fd = { m->wire.fd, POLLIN, 0 };
		hull_wire_status status = hull_wire_next(&m->wire, body);
		long             left = (long)(deadline - time(NULL));

		if (status != HULL_WIRE_WAIT)
			return status;
		if (left <= 0 || poll(&fd, 1u, (int)(left * 1000)) <= 0)
			return HULL_WIRE_BROKEN;
		status = hull_wire_fill(&m->wire);
		if (status != HULL_WIRE_OK && status != HULL_WIRE_WAIT)
			return status;
	}
}

/* Wait for a reply of `type`; an error's reason goes into m->detail. */
static int expect(hull_machine *m, const char *type)
{
	hull_sexpr_doc  body;
	hull_sexpr_form value;

	/* Over a serial port the first answer waits on the guest's boot,
	 * the socket being qemu's from the start: TCG's limit under emu. */
	if (hear(m, &body, m->emu ? (int)m->boot_limit : 30) != HULL_WIRE_OK) {
		snprintf(m->detail, sizeof m->detail, "the guest agent did not answer");
		return 0;
	}
	if (hull_msg_is(&body, type))
		return 1;
	if (hull_msg_is(&body, "error") && hull_msg_find(&body, "reason", &value) &&
	    hull_msg_string(&body, &value, m->detail, sizeof m->detail))
		return 0;
	snprintf(m->detail, sizeof m->detail, "the guest agent answered out of turn");
	return 0;
}

static void reap(hull_machine *m)
{
	siginfo_t info;

	/* An adopted qemu is init's child, to reap; its end is the pidfd's. */
	if (m->adopted) {
		struct pollfd fd = { m->pidfd, POLLIN, 0 };

		while (poll(&fd, 1u, -1) < 0 && errno == EINTR)
			;
		pthread_mutex_lock(&m->lock);
		m->done = 1;
		pthread_cond_broadcast(&m->done_cond);
		pthread_mutex_unlock(&m->lock);
		return;
	}
	while (waitid(P_PID, (id_t)m->qemu, &info, WEXITED | WNOWAIT) < 0 && errno == EINTR)
		;
	hull_display_end_session(m->qemu);
	pthread_mutex_lock(&m->lock);
	waitpid(m->qemu, NULL, 0);
	m->done = 1;
	pthread_cond_broadcast(&m->done_cond);
	pthread_mutex_unlock(&m->lock);
}

static hull_stream *stream_on(hull_machine *m, long long ch)
{
	for (unsigned i = 0u; i < MAX_STREAMS; i++)
		if (m->streams[i] != NULL && (long long)m->streams[i]->ch == ch)
			return m->streams[i];
	return NULL;
}

/* A message on an exec's channel, from the reader: queued or noted under
 * the lock, never waiting. */
static void for_stream(hull_machine *m, const hull_sexpr_doc *body, long long ch)
{
	hull_stream    *st;
	hull_sexpr_form value;
	long long       number;

	pthread_mutex_lock(&m->lock);
	st = stream_on(m, ch);
	if (st == NULL) {
		pthread_mutex_unlock(&m->lock);
		return;
	}
	if (hull_msg_is(body, "data") && st->datagram) {
		hull_sexpr_form buf;
		struct timespec now;

		/* A reply, to the client, whole or not at all, as udp is. */
		if (hull_msg_find(body, "buf", &buf)) {
			sendto(st->listener, body->data + buf.content, buf.content_length,
			       MSG_DONTWAIT | MSG_NOSIGNAL, (struct sockaddr *)&st->peer, sizeof st->peer);
			clock_gettime(CLOCK_MONOTONIC, &now);
			st->last = now.tv_sec;
		}
	} else if (hull_msg_is(body, "data")) {
		hull_sexpr_form buf;
		hull_sexpr_form fd;
		piece          *p;

		if (hull_msg_find(body, "buf", &buf) && hull_msg_find(body, "fd", &fd) &&
		    (p = malloc(sizeof *p + buf.content_length)) != NULL) {
			p->next   = NULL;
			p->fd     = hull_sexpr_is(body, &fd, "2") ? 2 : 1;
			p->length = buf.content_length;
			memcpy(p->bytes, body->data + buf.content, buf.content_length);
			if (st->tail != NULL)
				st->tail->next = p;
			else
				st->head = p;
			st->tail = p;
		}
	} else if (hull_msg_is(body, "started")) {
		st->answered = 1;
	} else if (hull_msg_is(body, "error")) {
		if (!st->answered) {
			st->answered = 1;
			st->lost     = 1;
			if (!hull_msg_find(body, "reason", &value) ||
			    !hull_msg_string(body, &value, st->refusal, sizeof st->refusal))
				snprintf(st->refusal, sizeof st->refusal, "the agent refused the exec");
		}
	} else if (hull_msg_is(body, "exited")) {
		st->exited = 1;
		if (hull_msg_find(body, "code", &value) && hull_msg_long(body, &value, &number))
			st->code = (int)number;
		if (hull_msg_find(body, "signal", &value) && hull_msg_long(body, &value, &number))
			st->signal = (int)number;
	} else if (hull_msg_is(body, "credit")) {
		if (hull_msg_find(body, "bytes", &value) && hull_msg_long(body, &value, &number) &&
		    number > 0)
			st->credit += (size_t)number;
	} else if (hull_msg_is(body, "eof")) {
		st->input_closed = 1;
	}
	pthread_cond_broadcast(&st->changed);
	pthread_mutex_unlock(&m->lock);
}

static void send_credit(hull_machine *m, uint32_t ch, size_t bytes);

/* The most of the workload's output queued for the deliverer: credit keeps
 * it to 64 KiB, so this is reached only by an agent that ignores credit on
 * channel 0, one from before it was given, whose machine a core took back.
 * read_agent waits for the deliverer then, as it once waited in on_data,
 * rather than queue without end. */
#define WORK_LIMIT (1u << 20)

/* The workload's output, handed to on_data a piece at a time, each given
 * back to the agent as credit once on_data has taken it: so a run that
 * reads slowly holds the workload back, as a pipe would, and nothing
 * else of the machine's. Ends once read_agent says the output has. */
static void *deliver_workload(void *arg)
{
	hull_machine *m = arg;

	for (;;) {
		piece *p;

		pthread_mutex_lock(&m->lock);
		while (m->work_head == NULL && !m->work_ended)
			pthread_cond_wait(&m->work_changed, &m->lock);
		p = m->work_head;
		if (p != NULL) {
			if ((m->work_head = p->next) == NULL)
				m->work_tail = NULL;
			m->work_bytes -= p->length;
			pthread_cond_broadcast(&m->work_changed);
		}
		pthread_mutex_unlock(&m->lock);
		if (p == NULL)
			break;
		host->on_data(m->core, NULL, p->fd, p->bytes, p->length);
		send_credit(m, 0u, p->length);
		free(p);
	}
	return NULL;
}

static int export_sink(void *context, const uint8_t *data, size_t n)
{
	int fd = *(int *)context;

	while (n > 0u) {
		ssize_t wrote = write(fd, data, n);

		if (wrote < 0 && errno == EINTR)
			continue;
		if (wrote <= 0)
			return -1;
		data += wrote;
		n -= (size_t)wrote;
	}
	return 0;
}

/* `argv` run in `dir`, its output thrown away: its exit status, or -1. */
static int run_in(const char *dir, const char *const *argv)
{
	pid_t child = fork();
	int   status;

	if (child == 0) {
		int null = open("/dev/null", O_RDWR | O_CLOEXEC);

		if (null < 0 || chdir(dir) != 0 || dup2(null, 0) < 0 || dup2(null, 1) < 0 ||
		    dup2(null, 2) < 0)
			_exit(126);
		execv(argv[0], (char *const *)argv);
		_exit(127);
	}
	if (child < 0)
		return -1;
	while (waitpid(child, &status, 0) < 0)
		if (errno != EINTR)
			return -1;
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/*
 * (writeback sync-on-stop): once the guest has powered off clean, its
 * root image's tree made the directory's (section 3.9's rule 2). The
 * agent syncs before it powers off but does not unmount, so the journal
 * is replayed first, by e2fsck with nothing else checked; then debugfs,
 * e2fsprogs' as mke2fs is, dumps the tree as the user into writeback/
 * in the machine's directory, and engine/writeback.c mirrors it over the
 * directory, a tree dumped whole and no other. Before the machine's end
 * is said, so a `hull run` that has returned has its directory written. A failure says why on the
 * workload's stderr and makes the end 125; the directory may then be
 * part written, the crash window the rule names.
 */
static void write_back(hull_machine *m)
{
	const char *e2fsck = access("/usr/sbin/e2fsck", X_OK) == 0 ? "/usr/sbin/e2fsck" :
	                     access("/sbin/e2fsck", X_OK) == 0 ? "/sbin/e2fsck" : NULL;
	const char *debugfs = access("/usr/sbin/debugfs", X_OK) == 0 ? "/usr/sbin/debugfs" :
	                      access("/sbin/debugfs", X_OK) == 0 ? "/sbin/debugfs" : NULL;
	char        detail[600] = "";
	char        stage[4300];
	int         status;

	snprintf(stage, sizeof stage, "%s/writeback", m->dir);
	if (e2fsck == NULL || debugfs == NULL) {
		snprintf(detail, sizeof detail, "e2fsck and debugfs read the image back, and e2fsprogs "
		         "is not installed");
	} else {
		const char *const replay[] = { e2fsck, "-y", "-E", "journal_only", "root.img", NULL };
		int               parent = open(m->dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);

		if (parent >= 0) {
			hull_writeback_remove(parent, "writeback");
			close(parent);
		}
		/* e2fsck's 1 is a journal replayed, which is what was asked. */
		if ((status = run_in(m->dir, replay)) < 0 || status > 1)
			snprintf(detail, sizeof detail, "e2fsck could not replay the image's journal: "
			         "exit %d", status);
		else if (mkdir(stage, 0700) != 0)
			snprintf(detail, sizeof detail, "%.500s: %s", stage, strerror(errno));
		else if (hull_writeback_dump(debugfs, m->dir, detail, sizeof detail) == 0)
			(void)hull_writeback_mirror(stage, m->root, detail, sizeof detail);
		if ((parent = open(m->dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) >= 0) {
			hull_writeback_remove(parent, "writeback");
			close(parent);
		}
	}
	if (detail[0] != '\0') {
		char line[700];
		int  n = snprintf(line, sizeof line, "hull: writeback: %s\n", detail);

		host->on_data(m->core, NULL, 2, (const uint8_t *)line, (size_t)n);
		m->code   = 125;
		m->signal = 0;
	}
}

/*
 * (export PATH): the merged tree as engine/tree.c's tar, taken once the
 * workload has ended and before the guest powers off, the agent waiting
 * for the host to close after its bye. A child enters qemu's user and
 * mount namespaces, where the overlay is mounted at merged/ and each
 * owner is as the guest gave it, and writes the tar to the file opened
 * here, as the user, beforehand: its own mount alone, so no volume. A
 * failure empties the file, says why on the workload's stderr, and makes
 * the end 125, as on chroot.
 */
static void export_tree(hull_machine *m)
{
	char  detail[512] = "";
	char  merged[4200];
	int   fd = open(m->export, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	int   said[2] = { -1, -1 };
	pid_t child = -1;
	int   status = 0;

	snprintf(merged, sizeof merged, "%s/merged", m->dir);
	if (fd < 0)
		snprintf(detail, sizeof detail, "%s: %s", m->export, strerror(errno));
	else if (pipe2(said, O_CLOEXEC) != 0 || (child = fork()) < 0)
		snprintf(detail, sizeof detail, "a child to take it: %s", strerror(errno));
	if (child == 0) {
		char path[64];
		int  user;
		int  mount_ns;
		int  ok;

		close(said[0]);
		snprintf(path, sizeof path, "/proc/%ld/ns/user", (long)m->qemu);
		user = open(path, O_RDONLY | O_CLOEXEC);
		snprintf(path, sizeof path, "/proc/%ld/ns/mnt", (long)m->qemu);
		mount_ns = open(path, O_RDONLY | O_CLOEXEC);
		ok = user >= 0 && mount_ns >= 0 && setns(user, CLONE_NEWUSER) == 0 &&
		     setns(mount_ns, CLONE_NEWNS) == 0;
		/* The empty resolv.conf the agent made to bind its own over, and
		 * an /etc for it, are no part of what the workload made. */
		for (unsigned k = 0u; ok && k < 2u; k++) {
			static const char *const made[] = { "etc/resolv.conf", "etc" };
			char        named[4300];
			struct stat file;
			int         held;

			snprintf(named, sizeof named, "%s/%s", m->root, made[k]);
			held = lstat(named, &file) == 0;
			for (unsigned i = 0u; i < m->layer_count && !held; i++) {
				snprintf(named, sizeof named, "%s/%s", m->layer_path[i], made[k]);
				held = lstat(named, &file) == 0;
			}
			snprintf(named, sizeof named, "%s/%s", merged, made[k]);
			if (held || lstat(named, &file) != 0)
				continue;
			if (S_ISDIR(file.st_mode))
				rmdir(named);
			else if (S_ISREG(file.st_mode) && file.st_size == 0)
				unlink(named);
		}
		if (!ok)
			snprintf(detail, sizeof detail, "qemu's namespaces: %s", strerror(errno));
		else if (hull_tree_tar_fs(merged, 1, export_sink, &fd, detail, sizeof detail) != 0 ||
		         fsync(fd) != 0)
			ok = 0;
		if (!ok && detail[0] == '\0')
			snprintf(detail, sizeof detail, "%s", strerror(errno));
		if (!ok)
			(void)!write(said[1], detail, strlen(detail));
		_exit(ok ? 0 : 1);
	}
	if (child > 0) {
		ssize_t n;

		close(said[1]);
		said[1] = -1;
		n = read(said[0], detail, sizeof detail - 1u);
		detail[n > 0 ? (size_t)n : 0u] = '\0';
		while (waitpid(child, &status, 0) < 0 && errno == EINTR)
			;
		if (detail[0] == '\0' && !(WIFEXITED(status) && WEXITSTATUS(status) == 0))
			snprintf(detail, sizeof detail, "its child ended without a word");
	}
	if (said[0] >= 0)
		close(said[0]);
	if (said[1] >= 0)
		close(said[1]);
	if (detail[0] != '\0') {
		char line[600];
		int  n = snprintf(line, sizeof line, "hull: export: %s\n", detail);

		if (fd >= 0 && ftruncate(fd, 0) != 0) {
			/* nothing more can be done; the status says it */
		}
		host->on_data(m->core, NULL, 2, (const uint8_t *)line, (size_t)n);
		m->code   = 125;
		m->signal = 0;
	}
	if (fd >= 0)
		close(fd);
}

/* A virtualbox machine's wire taken up, on the reader's thread. 1, or 0
 * with the machine killed and the reason logged. */
static int hosted_connect(hull_machine *m)
{
	time_t deadline = time(NULL) + HOSTED_LIMIT;
	char   line[400] = "";
	char   message[640];

	if (uart_ready(m, m->hosted_fd, deadline) &&
	    hull_wire_open(&m->wire, m->hosted_fd, HULL_WIRE_FROM_AGENT) == 0) {
		m->hosted_fd = -1;
		m->connected = 1;
		if (handshake(m)) {
			start_forwarder(m);
			return 1;
		}
	}
	if (m->hosted_fd >= 0)
		close(m->hosted_fd);
	m->hosted_fd = -1;
	kill_qemu(m);
	last_line(m, "qemu.log", line, sizeof line);
	snprintf(message, sizeof message, "the machine's agent never answered: %s",
	         m->detail[0] != '\0' ? m->detail : line[0] != '\0' ? line : "nothing was said");
	host->log(m->core, 3, message);
	return 0;
}

static int launch(hull_machine *m, const char *kernel, const char *mbuf, int share_modules,
                  uint32_t cid);

/*
 * A hibernated machine resumed: its qemu has ended with an image on the
 * swap, so a new one is started on the same disks, told hull.resume=1,
 * and its port dialled; the guest's kernel restores the image, and the
 * agent that went to sleep goes on writing, mid-session, to the new
 * socket. 1 where the machine is back, 0 where it is not and ends.
 */
static int relaunch(hull_machine *m)
{
	int  fd;
	char old[4300];

	while (waitpid(m->qemu, NULL, 0) < 0 && errno == EINTR)
		;
	/* The last qemu's port socket, bound again by the new one. */
	snprintf(old, sizeof old, "%s/agent.sock", m->dir);
	unlink(old);
	m->resuming = 1;
	fd = launch(m, m->launch_kernel, m->launch_modules, m->launch_share, 0u);
	m->resuming = 0;
	if (fd < 0) {
		char message[600];

		if (fd == -1) {
			kill_qemu(m);
			last_line(m, "qemu.log", m->detail, sizeof m->detail);
		}
		snprintf(message, sizeof message, "a hibernated machine's qemu did not start again: %s",
		         m->detail[0] != '\0' ? m->detail : "its agent did not answer");
		host->log(m->core, 3, message);
		return 0;
	}
	pthread_mutex_lock(&m->send_lock);
	hull_wire_close(&m->wire);
	if (hull_wire_open(&m->wire, fd, HULL_WIRE_FROM_AGENT) != 0) {
		pthread_mutex_unlock(&m->send_lock);
		close(fd);
		kill_qemu(m);
		return 0;
	}
	pthread_mutex_unlock(&m->send_lock);
	host->log(m->core, 6, "a machine hibernated, and its qemu is started again to resume it");
	return 1;
}

/* CMOS register `reg` of the guest's clock, by the monitor's port I/O --
 * the machine paused, nothing of its own running to race it -- or -1. */
static int cmos_read(hull_machine *m, unsigned reg)
{
	char         command[160];
	char         line[4096];
	const char  *value;
	unsigned int byte;

	snprintf(command, sizeof command, "{\"execute\":\"human-monitor-command\",\"arguments\":"
	         "{\"command-line\":\"o/b 0x70 0x%02x\"}}\n", reg);
	if (monitor_say(m, command, line, sizeof line) != 1 ||
	    monitor_say(m, "{\"execute\":\"human-monitor-command\",\"arguments\":"
	                "{\"command-line\":\"i/b 0x71\"}}\n", line, sizeof line) != 1 ||
	    (value = strstr(line, "= 0x")) == NULL || sscanf(value + 4, "%x", &byte) != 1)
		return -1;
	return (int)(byte & 0xffu);
}

/* (wake rtc): when the clock's alarm, as the guest set it before it
 * powered off (`rtcwake -m no`, /sys/class/rtc/rtc0/wakealarm), falls, in
 * host time (hull_access_rtc_alarm); 0 for an alarm not set. */
static int cmos_of(void *context, unsigned reg)
{
	return cmos_read(context, reg);
}

static time_t rtc_alarm(hull_machine *m)
{
	long ahead = hull_access_rtc_alarm(cmos_of, m);

	return ahead > 0 ? time(NULL) + ahead : 0;
}

/*
 * (wake ...): the guest has powered itself off -- its workload ended and
 * the agent powered it off, or it powered off on its own -- and qemu,
 * held by -no-shutdown, has stopped in its shutdown state, its network,
 * shares and segment ports all still held. The machine is then `off`
 * until a wake: `hull wake`, a magic packet for its NIC's MAC on a
 * segment ((wake lan), the core's magic()), or its clock's alarm ((wake
 * rtc)). A wake resets it, a power-on: its firmware, kernel and agent
 * again, and the workload started again from the spec, its disks as the
 * guest left them. 1 once it runs again; 0 for its end -- a stop asked,
 * or a guest that did not power off -- with qemu gone or going.
 */
/* The machine off until a wake: its clock's alarm read while qemu still
 * holds it, `off` said, and the wait. 1 for a power-on, 0 for a stop,
 * qemu killed then. */
static int power_wait(hull_machine *m)
{
	int powered;

	m->alarm = m->wake_rtc ? rtc_alarm(m) : 0;
	m->ready = 0;
	pthread_mutex_lock(&m->lock);
	m->off = 1;
	m->power_on = 0;
	pthread_mutex_unlock(&m->lock);
	host->on_state(m->core, m, "off");
	{
		char said[200];

		if (m->alarm != 0)
			snprintf(said, sizeof said, "the machine is off; its clock wakes it in %lld s",
			         (long long)(m->alarm - time(NULL)));
		else if (m->wake_rtc)
			snprintf(said, sizeof said, "the machine is off, until a wake: its clock has no alarm "
			         "set (register B %d)", cmos_read(m, 0x0bu));
		else
			snprintf(said, sizeof said, "the machine is off, until a wake");
		host->log(m->core, 6, said);
	}
	pthread_mutex_lock(&m->lock);
	while (!m->power_on && !m->halting && !(m->alarm != 0 && time(NULL) >= m->alarm)) {
		struct timespec until;

		clock_gettime(CLOCK_REALTIME, &until);
		until.tv_sec += 1;
		pthread_cond_timedwait(&m->power_changed, &m->lock, &until);
	}
	powered = !m->halting;
	m->off = 0;
	pthread_mutex_unlock(&m->lock);
	if (!powered)
		kill_qemu(m);
	return powered;
}

/* A sleeping machine whose guest hibernated, S4: resumed by a new qemu on
 * its disks (relaunch) -- at once, or, where it wakes, once woken, as a
 * PC resumes from S4 when its button or NIC or clock powers it on. 1 once
 * it runs again. */
static void watch_power(hull_machine *m);

static int resume_hibernated(hull_machine *m)
{
	char line[4096];

	m->spoken = 0;
	if (m->wake_lan || m->wake_rtc) {
		if (!power_wait(m))
			return 0;
		kill_qemu(m);
		if (!relaunch(m))
			return 0;
		watch_power(m);
		monitor_say(m, "{\"execute\":\"query-status\"}\n", line, sizeof line);
		host->on_state(m->core, m, "running");
		return 1;
	}
	if (!relaunch(m))
		return 0;
	watch_power(m);
	/* Asked now, qemu tells of the agent's port as it opens. */
	monitor_say(m, "{\"execute\":\"query-status\"}\n", line, sizeof line);
	return 1;
}

static int power_cycle(hull_machine *m)
{
	char line[4096];
	int  shut = 0;
	int  powered;

	if ((!m->wake_lan && !m->wake_rtc) || m->monitor < 0)
		return 0;
	/* The agent says bye before the guest powers off: a moment, then. */
	for (int tries = 0; tries < 100 && !shut; tries++) {
		struct timespec pause = { 0, 100000000L };

		pthread_mutex_lock(&m->lock);
		powered = m->halting || m->done;
		pthread_mutex_unlock(&m->lock);
		if (powered)
			break;
		if (monitor_say(m, "{\"execute\":\"query-status\"}\n", line, sizeof line) == 1 &&
		    strstr(line, "\"shutdown\"") != NULL)
			shut = 1;
		else
			nanosleep(&pause, NULL);
	}
	if (!shut) {
		kill_qemu(m);
		return 0;
	}
	if (!power_wait(m))
		return 0;
	/* Powered on: a new qemu on the same disks, as a hibernated machine's
	 * resume starts one (relaunch), booting from its firmware -- not a
	 * reset of this one, whose 9p devices do not come back from it, and
	 * whose daemons, passt and virtiofsd, are each one qemu's. The last
	 * boot's end, kept for a stop while off, is this one's no longer. */
	m->exited = 0;
	m->code = 0;
	m->signal = 0;
	kill_qemu(m);
	while (waitpid(m->qemu, NULL, 0) < 0 && errno == EINTR)
		;
	host->on_state(m->core, m, "starting");
	{
		char old[4300];
		int  fd;

		snprintf(old, sizeof old, "%s/agent.sock", m->dir);
		unlink(old);
		fd = launch(m, m->launch_kernel, m->launch_modules, m->launch_share, m->cid);
		pthread_mutex_lock(&m->send_lock);
		hull_wire_close(&m->wire);
		if (fd >= 0 && hull_wire_open(&m->wire, fd, HULL_WIRE_FROM_AGENT) != 0) {
			close(fd);
			fd = -2;
		}
		m->connected = fd >= 0;
		pthread_mutex_unlock(&m->send_lock);
		if (fd < 0 || !handshake(m)) {
			char said[700];

			if (fd == -1) {
				kill_qemu(m);
				last_line(m, "qemu.log", m->detail, sizeof m->detail);
			}
			snprintf(said, sizeof said, "a machine woke, and it did not start again: %s",
			         m->detail[0] != '\0' ? m->detail : "its agent did not answer");
			host->log(m->core, 3, said);
			kill_qemu(m);
			return 0;
		}
	}
	host->on_state(m->core, m, "running");
	return 1;
}

/* A machine that wakes: its agent's port read with a timeout, so that a
 * guest that powered off with no bye -- `poweroff -f` -- is seen, qemu
 * stopped by -no-shutdown holding the port open. */
static void watch_power(hull_machine *m)
{
	struct timeval second = { 1, 0 };

	if ((m->wake_lan || m->wake_rtc || m->sleep) && m->wire.fd >= 0)
		setsockopt(m->wire.fd, SOL_SOCKET, SO_RCVTIMEO, &second, sizeof second);
}

/* Whether the guest has powered off, qemu said, asked at most once a
 * second. */
static int powered_off(hull_machine *m)
{
	char   line[4096];
	time_t now = time(NULL);

	if ((!m->wake_lan && !m->wake_rtc) || m->monitor < 0 || now == m->looked)
		return 0;
	m->looked = now;
	return monitor_say(m, "{\"execute\":\"query-status\"}\n", line, sizeof line) == 1 &&
	       strstr(line, "\"shutdown\"") != NULL;
}

/*
 * Asleep to idle, s2idle (`freeze`): a guest halted by its own kernel, its
 * processes frozen and its interrupts masked but those armed to wake it.
 * qemu knows of none of it -- to it the guest runs -- and two things a
 * laptop does are missing: the clock's alarm raises no ACPI event, which is
 * what Linux waits for from it, and there is no lid. What is there is a
 * keyboard, whose interrupt the agent has the guest armed for: a tap of
 * the left Shift wakes it, and means nothing to one awake. The agent, a
 * process as any, says `(alive)` twice a second in a machine that may
 * sleep, so its silence tells a sleep; the vcpus do not, whose guest halts
 * some five times a second asleep and ten awake.
 */
#define IDLE_SECONDS     3u    /* of the agent's silence: asleep */
#define STARTING_SECONDS 60u   /* the same, of one not heard since its qemu started */

static int tap_shift(hull_machine *m)
{
	char line[4096];

	return monitor_say(m, "{\"execute\":\"send-key\",\"arguments\":{\"keys\":"
	                   "[{\"type\":\"qcode\",\"data\":\"shift\"}]}}\n", line, sizeof line);
}

/* A machine that may sleep, its agent silent for one second more, or
 * `heard`: woken as its clock's alarm falls, once it is asleep to idle. */
static void watch_idle(hull_machine *m, int heard)
{
	char     line[4096];
	time_t   now = time(NULL);
	unsigned silent;

	if (!m->sleep || m->monitor < 0)
		return;
	pthread_mutex_lock(&m->lock);
	silent = m->silent = heard ? 0u : m->silent + 1u;
	pthread_mutex_unlock(&m->lock);
	if (silent < IDLE_SECONDS) {
		m->idle_alarm = 0;
		m->spoken |= heard;
		return;
	}
	/* Read again every few seconds: a guest on its way to sleep may be
	 * writing its alarm as it is read, half of it the last one's. */
	if (silent % IDLE_SECONDS == 0u) {
		int said = monitor_say(m, "{\"execute\":\"query-status\"}\n", line, sizeof line);
		int ram  = said == 1 && strstr(line, "\"suspended\"") != NULL;

		/* Silent too while it starts again from its disk, its firmware
		 * and kernel then reading the clock's ports themselves: only a
		 * guest in S3, or one heard since, is asleep for certain, or
		 * one as long silent as no start takes. */
		if (said != 1 || (!ram && strstr(line, "\"running\"") == NULL) ||
		    (!ram && !m->spoken && silent < STARTING_SECONDS))
			return;
		/* In S3 qemu knows, and its clock wakes it itself. The silence
		 * counts from its end, or a guest just waking would be taken
		 * for one asleep to idle, and the alarm of its last sleep for
		 * its next one's. */
		if (ram) {
			pthread_mutex_lock(&m->lock);
			m->silent = 0u;
			pthread_mutex_unlock(&m->lock);
			return;
		}
		m->idle_alarm = rtc_alarm(m);
		/* Passed while this was being found out: the guest turns an
		 * alarm off as it hears it, and this one is still on. */
		if (m->idle_alarm - now > 86400 - 60)
			m->idle_alarm = now;
	}
	/* Again while it sleeps on, as the alarm is read again. */
	if (m->idle_alarm != 0 && now >= m->idle_alarm) {
		m->idle_alarm = 0;
		if (tap_shift(m) == 1)
			host->log(m->core, 6, "a machine asleep to idle is woken by its clock's alarm");
	}
}

static void *read_agent(void *arg)
{
	hull_machine *m = arg;
	pthread_t     deliverer;
	int           delivering;
	int           up = !m->hosted || hosted_connect(m);

boot:
	watch_power(m);
	delivering = up && pthread_create(&deliverer, NULL, deliver_workload, m) == 0;
	for (; up;) {
		hull_sexpr_doc   body;
		hull_sexpr_form  value;
		hull_wire_status status = hull_wire_read(&m->wire, &body);
		long long        number;

		/* Off with no bye: qemu, held by -no-shutdown, keeps the port
		 * open. A sleeping machine's guest may have hibernated. */
		if (status == HULL_WIRE_WAIT) {
			watch_idle(m, 0);
			if (!powered_off(m))
				continue;
			if (m->sleep && !m->exited && hibernated(m) && resume_hibernated(m))
				continue;
			break;
		}
		/* The agent's port gone with no bye: a sleeping machine's guest
		 * may have hibernated, which a new qemu resumes. */
		if (status != HULL_WIRE_OK && m->sleep && !m->exited && hibernated(m) &&
		    resume_hibernated(m))
			continue;
		if (status != HULL_WIRE_OK)
			break;
		watch_idle(m, 1);
		if (hull_msg_find(&body, "ch", &value) && hull_msg_long(&body, &value, &number) &&
		    number != 0) {
			int taken = 0;

			/* A guest-stats reply on the channel a guest_stats() waits
			 * on: capture its cpu, io and mem and wake the waiter. */
			pthread_mutex_lock(&m->lock);
			if (m->guest_ch != 0u && (uint32_t)number == m->guest_ch && hull_msg_is(&body, "stats")) {
				hull_sexpr_form f;
				long long       v;

				m->guest_usage.cpu = hull_msg_find(&body, "cpu", &f) &&
				                     hull_msg_long(&body, &f, &v) ? (unsigned long long)v : 0u;
				m->guest_usage.io = hull_msg_find(&body, "io", &f) &&
				                    hull_msg_long(&body, &f, &v) ? (unsigned long long)v : 0u;
				m->guest_usage.memory = hull_msg_find(&body, "mem", &f) &&
				                        hull_msg_long(&body, &f, &v) ? (unsigned long long)v : 0u;
				m->guest_ready = 1;
				pthread_cond_signal(&m->guest_cond);
				taken = 1;
			}
			pthread_mutex_unlock(&m->lock);
			if (!taken)
				for_stream(m, &body, number);
		} else if (m->input != NULL && (hull_msg_is(&body, "credit") || hull_msg_is(&body, "eof"))) {
			/* The workload's stdin, on its own channel. */
			for_stream(m, &body, 0);
		} else if (hull_msg_is(&body, "data")) {
			hull_sexpr_form buf;
			hull_sexpr_form fd;

			if (hull_msg_find(&body, "buf", &buf) && hull_msg_find(&body, "fd", &fd)) {
				int    to = hull_sexpr_is(&body, &fd, "2") ? 2 : 1;
				piece *p  = delivering ? malloc(sizeof *p + buf.content_length) : NULL;

				if (p == NULL) {
					/* Without the deliverer, here: this thread waits. */
					host->on_data(m->core, NULL, to, body.data + buf.content,
					              buf.content_length);
					send_credit(m, 0u, buf.content_length);
				} else {
					p->next   = NULL;
					p->fd     = to;
					p->length = buf.content_length;
					memcpy(p->bytes, body.data + buf.content, buf.content_length);
					pthread_mutex_lock(&m->lock);
					while (m->work_bytes > WORK_LIMIT)
						pthread_cond_wait(&m->work_changed, &m->lock);
					if (m->work_tail != NULL)
						m->work_tail->next = p;
					else
						m->work_head = p;
					m->work_tail = p;
					m->work_bytes += p->length;
					pthread_cond_broadcast(&m->work_changed);
					pthread_mutex_unlock(&m->lock);
				}
			}
		} else if (hull_msg_is(&body, "exited")) {
			m->exited = 1;
			if (hull_msg_find(&body, "code", &value) && hull_msg_long(&body, &value, &number))
				m->code = (int)number;
			if (hull_msg_find(&body, "signal", &value) && hull_msg_long(&body, &value, &number))
				m->signal = (int)number;
			if (m->export != NULL)
				export_tree(m);
		} else if (hull_msg_is(&body, "bye")) {
			break;
		}
	}
	/* The workload's output handed on before its end is said, as the
	 * agent says the end only once that output has been read. */
	if (delivering) {
		pthread_mutex_lock(&m->lock);
		m->work_ended = 1;
		pthread_cond_broadcast(&m->work_changed);
		pthread_mutex_unlock(&m->lock);
		pthread_join(deliverer, NULL);
	}
	/* Closed on bye, which the agent waits for before it powers off:
	 * what it sent before bye has all been read. */
	pthread_mutex_lock(&m->send_lock);
	m->connected = 0;
	shutdown(m->wire.fd, SHUT_RDWR);
	pthread_mutex_unlock(&m->send_lock);
	/* The agent has gone: every exec it had not reported ended with the
	 * machine, as a SIGKILL, and every connection ends, once what the
	 * machine said on it has gone to its client: a server's answer came
	 * here just before its end, and a socket shut at once lost it. Not
	 * for ever: after LAST_WORD_S the socket is shut, so that a deliver()
	 * blocked on a client that does not read ends too; it is closed only
	 * once its stream is dropped. */
	pthread_mutex_lock(&m->lock);
	for (unsigned i = 0u; i < MAX_STREAMS; i++) {
		if (m->streams[i] != NULL) {
			m->streams[i]->lost = 1;
			pthread_cond_broadcast(&m->streams[i]->changed);
		}
	}
	{
		struct timespec deadline;
		unsigned        left;

		clock_gettime(CLOCK_REALTIME, &deadline);
		deadline.tv_sec += LAST_WORD_S;
		do {
			left = 0u;
			for (unsigned i = 0u; i < MAX_STREAMS; i++)
				left += m->streams[i] != NULL && m->streams[i]->forwarded &&
				        !m->streams[i]->handed;
		} while (left > 0u && pthread_cond_timedwait(&m->quiet, &m->lock, &deadline) == 0);
		for (unsigned i = 0u; left > 0u && i < MAX_STREAMS; i++)
			if (m->streams[i] != NULL && m->streams[i]->forwarded && !m->streams[i]->handed)
				shutdown(m->streams[i]->sink, SHUT_RDWR);
		if (left > 0u)
			host->log(m->core, 2, "a client of the machine's ports did not read what it said last");
	}
	pthread_mutex_unlock(&m->lock);
	if (power_cycle(m)) {
		pthread_mutex_lock(&m->lock);
		m->work_ended = 0;
		pthread_mutex_unlock(&m->lock);
		goto boot;
	}
	reap(m);
	audio_ends(m);
	if (m->writeback && m->exited) {
		write_back(m);
	} else if (m->writeback) {
		static const char said[] = "hull: writeback: the machine did not stop clean, so its "
		                           "directory is as it was\n";

		host->on_data(m->core, NULL, 2, (const uint8_t *)said, sizeof said - 1u);
	}
	if (m->wake >= 0 && eventfd_write(m->wake, 1u) != 0)
		host->log(m->core, 3, "the machine's forwarder could not be woken");
	if (say_flash_cuts(m)) {
		/* As `hull stop --power-cut` ends it. */
		host->log(m->core, 1, "the machine's power was cut by its flash's (power_cut ...)");
		host->on_exit(m->core, m, NULL, -1, SIGKILL);
	} else if (m->exited && m->signal != 0) {
		host->on_exit(m->core, m, NULL, -1, m->signal);
	} else if (m->exited) {
		host->on_exit(m->core, m, NULL, m->code, 0);
	} else {
		char line[400];
		char message[512];

		last_line(m, m->hosted ? "qemu.log" : "console.log", line, sizeof line);
		snprintf(message, sizeof message, "machine died without its agent's word: %s",
		         line[0] != '\0' ? line : "the console is empty");
		host->log(m->core, 3, message);
		host->on_exit(m->core, m, NULL, -1, SIGKILL);
	}
	host->on_state(m->core, m, "stopped");
	return NULL;
}

/* --- operations ---------------------------------------------------------- */

static hull_status qemu_create(hull_core *core, hull_buf plan, hull_machine **out,
                               hull_error *error)
{
	hull_sexpr_doc doc;
	hull_machine  *m;
	const char    *reason;

	if (hull_sexpr_open(&doc, plan.data, plan.len, HULL_SEXPR_CANONICAL, NULL) != HULL_SEXPR_OK)
		return fail(error, HULL_ERR_UNSUPPORTED, "the plan is not canonical");
	m = calloc(1u, sizeof *m);
	if (m == NULL)
		return fail(error, HULL_ERR_INTERNAL, "out of memory");
	m->core = core;
	m->wire.fd = -1;
	m->network = -1;
	m->wake = -1;
	m->pidfd = -1;
	m->monitor = -1;
	m->monitor_peer = -1;
	m->agent_listen = -1;
	for (unsigned i = 0u; i < MAX_PORTS; i++)
		m->listeners[i] = -1;
	for (unsigned i = 0u; i < MAX_SEGMENTS; i++)
		m->segment_fd[i] = -1;
	for (unsigned i = 0u; i < MAX_LINES; i++)
		m->line_fd[i] = -1;
	pthread_mutex_init(&m->lock, NULL);
	pthread_mutex_init(&m->send_lock, NULL);
	pthread_cond_init(&m->done_cond, NULL);
	pthread_cond_init(&m->quiet, NULL);
	pthread_cond_init(&m->guest_cond, NULL);
	pthread_cond_init(&m->work_changed, NULL);
	pthread_cond_init(&m->power_changed, NULL);
	pthread_mutex_init(&m->monitor_lock, NULL);
	if ((reason = read_plan(m, &doc)) != NULL) {
		release(m);
		return fail(error, HULL_ERR_UNSUPPORTED, reason);
	}
	/* Root mode's tap and devices are hull-root's, which checks the plan
	 * it is given against the hash it was granted for. */
	if (m->bridge_root[0] != '\0' || m->devices_root[0] != '\0' || m->guaranteed_cpus != 0u) {
		if ((m->plan = malloc(plan.len)) == NULL) {
			release(m);
			return fail(error, HULL_ERR_INTERNAL, "out of memory");
		}
		memcpy(m->plan, plan.data, plan.len);
		m->plan_length = plan.len;
	}
	*out = m;
	host->on_state(core, m, "created");
	return HULL_OK;
}

/* The directories of machines taken back, which adoption below explains. */
static pthread_mutex_t adopted_lock = PTHREAD_MUTEX_INITIALIZER;
static char            adopted_dirs[16][4096];

static int is_adopted_dir(const char *dir)
{
	int found = 0;

	pthread_mutex_lock(&adopted_lock);
	for (unsigned i = 0u; i < 16u && !found; i++)
		found = strcmp(adopted_dirs[i], dir) == 0;
	pthread_mutex_unlock(&adopted_lock);
	return found;
}

static void mark_adopted_dir(const char *dir, int on)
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

/* One entry of a hosted machine's work, for nftw, deepest first. */
static int remove_entry(const char *path, const struct stat *file, int kind, struct FTW *where)
{
	(void)file;
	(void)kind;
	(void)where;
	remove(path);
	return 0;
}

/* The work of a virtualbox machine whose directory is `dir`, kept on disk
 * rather than in the runtime directory, memory, as its disk images are
 * the size of its tree: a directory `hull virtualbox host` made for this
 * machine alone, named by the machine's own, so not a pattern. */
static void remove_hosted(const char *dir)
{
	const char *name = strrchr(dir, '/');
	char        work[4096];

	if (name != NULL && name[1] != '\0' && strcmp(name + 1, "..") != 0 &&
	    hull_vbox_work(name + 1, work, sizeof work) == 0 && access(work, F_OK) == 0)
		nftw(work, remove_entry, 16, FTW_DEPTH | FTW_PHYS);
}

static void remove_files(const char *dir)
{
	static const char *const files[] = { "initrd", "console.log", "qemu.log", "passt.log",
	                                     "root.img", "swap.img", "wake.aml", "agent.sock",
	                                     "passt.pid" /* written by a core before 2026-10-21 */ };
	char path[4200];

	static const char *const staging[] = { "merged", "lower", "kept", "mem" };

	remove_hosted(dir);

	for (unsigned i = 0u; i < sizeof files / sizeof files[0]; i++) {
		snprintf(path, sizeof path, "%s/%s", dir, files[i]);
		unlink(path);
	}
	/* A modelled NOR's state (ready_flashes). */
	for (unsigned i = 0u; i < HULL_QEMU_MAX_FLASH; i++) {
		snprintf(path, sizeof path, "%s/flash%u.state", dir, i);
		unlink(path);
	}
	/* A daemon's socket and the lock it keeps beside it. */
	for (unsigned i = 0u; i <= MAX_VOLUMES; i++) {
		char tag[16];

		if (i == MAX_VOLUMES)
			snprintf(tag, sizeof tag, "root");
		else
			snprintf(tag, sizeof tag, "v%u", i);
		snprintf(path, sizeof path, "%s/vfs-%s.sock", dir, tag);
		unlink(path);
		snprintf(path, sizeof path, "%s/vfs-%s.sock.pid", dir, tag);
		unlink(path);
	}
	/* What a host-side overlay staged, by name: on the host each is an empty
	 * directory, its mounts having been in qemu's own namespace, and rmdir
	 * takes nothing that is not. */
	for (unsigned i = 0u; i < sizeof staging / sizeof staging[0]; i++) {
		snprintf(path, sizeof path, "%s/%s", dir, staging[i]);
		rmdir(path);
	}
	for (unsigned i = 1u; i <= MAX_VOLUMES; i++) {
		snprintf(path, sizeof path, "%s/lower%u", dir, i);
		rmdir(path);
	}
	/* And each volume's stack, staged in v0, v1, .... */
	for (unsigned i = 0u; i < MAX_VOLUMES; i++) {
		snprintf(path, sizeof path, "%s/v%u", dir, i);
		if (access(path, F_OK) == 0)
			hull_stack_unstage(path);
	}
	rmdir(dir);
}

/* A core killed outright leaves its machines' directories. One core runs
 * per user, holding core.lock, so a directory named for a pid that is not
 * running was a dead core's: its files are removed, by name. */
static void sweep(const char *parent)
{
	DIR           *list = opendir(parent);
	struct dirent *item;

	while (list != NULL && (item = readdir(list)) != NULL) {
		char path[4200];
		long pid;
		char *end;

		if (strncmp(item->d_name, "qemu-", 5u) != 0)
			continue;
		pid = strtol(item->d_name + 5, &end, 10);
		if (end == item->d_name + 5 || *end != '-' || pid <= 0 || pid == (long)getpid() ||
		    kill((pid_t)pid, 0) == 0 || errno != ESRCH)
			continue;
		snprintf(path, sizeof path, "%s/%s", parent, item->d_name);
		if (!is_adopted_dir(path))
			remove_files(path);
	}
	if (list != NULL)
		closedir(list);
}

/* The machine's directory, under the user's runtime directory. */
static const char *make_dir(hull_machine *m)
{
	const char *runtime = getenv("XDG_RUNTIME_DIR");
	static unsigned counter;
	char        parent[3900];

	if (runtime == NULL || runtime[0] != '/')
		return "XDG_RUNTIME_DIR is not set";
	snprintf(parent, sizeof parent, "%s/hull", runtime);
	mkdir(parent, 0700);
	sweep(parent);
	snprintf(m->dir, sizeof m->dir, "%s/qemu-%ld-%u", parent, (long)getpid(),
	         __atomic_add_fetch(&counter, 1u, __ATOMIC_RELAXED));
	if (mkdir(m->dir, 0700) != 0) {
		m->dir[0] = '\0';
		return "the machine's directory cannot be made";
	}
	return NULL;
}

static void close_listeners(hull_machine *m)
{
	for (unsigned i = 0u; i < m->port_count; i++) {
		if (m->listeners[i] >= 0)
			close(m->listeners[i]);
		m->listeners[i] = -1;
	}
}

/* The machine's directory, and its listeners, which a failed start and
 * destroy() both end with. */
/* The machine's display monitor, display.qmp in its directory. */
static const char *display_monitor(const hull_machine *m)
{
	static __thread char path[4200];

	snprintf(path, sizeof path, "%s/display.qmp", m->dir);
	return path;
}

static void remove_dir(hull_machine *m)
{
	stop_modem(m);  /* its socket and log in the directory */
	close_listeners(m);
	hull_display_unlink(m->display_link, display_monitor(m));
	if (m->dir[0] != '\0') {
		mark_adopted_dir(m->dir, 0);
		remove_files(m->dir);
	}
	m->dir[0] = '\0';
}

/* The lowest port a user may bind, 1024 where it cannot be read. */
static unsigned unprivileged_port_start(void)
{
	char text[32] = "";
	int  fd = open("/proc/sys/net/ipv4/ip_unprivileged_port_start", O_RDONLY | O_CLOEXEC);

	if (fd >= 0) {
		ssize_t n = read(fd, text, sizeof text - 1u);

		text[n > 0 ? n : 0] = '\0';
		close(fd);
	}
	return text[0] >= '0' && text[0] <= '9' ? (unsigned)strtoul(text, NULL, 10) : 1024u;
}

/* Each port's listener on the machine's address, bound before the machine boots, so a
 * port that is taken refuses the start. A reason, or NULL. */
static const char *open_listeners(hull_machine *m)
{
	for (unsigned i = 0u; i < m->port_count; i++) {
		struct sockaddr_in at;
		int                one = 1;
		int                fd = socket(AF_INET, (m->port_udp[i] ? SOCK_DGRAM : SOCK_STREAM) |
		                               SOCK_CLOEXEC | SOCK_NONBLOCK, 0);

		memset(&at, 0, sizeof at);
		at.sin_family      = AF_INET;
		at.sin_port        = htons((uint16_t)m->port_host[i]);
		at.sin_addr        = m->address;
		if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) != 0 ||
		    bind(fd, (struct sockaddr *)&at, sizeof at) != 0 ||
		    (!m->port_udp[i] && listen(fd, 64) != 0)) {
			unsigned lowest = unprivileged_port_start();

			/* Below the lowest port a user may bind, which is the host's
			 * owner's to lower, and said so, with the way round. */
			if (errno == EACCES && m->port_host[i] < lowest)
				snprintf(m->detail, sizeof m->detail,
				         "port %u on %s: below %u, the lowest a user may bind "
				         "(net.ipv4.ip_unprivileged_port_start): give a host port of %u or "
				         "more, or see hull doctor", m->port_host[i], m->address_text, lowest,
				         lowest);
			else
				snprintf(m->detail, sizeof m->detail, "port %u on %s: %s", m->port_host[i],
				         m->address_text, strerror(errno));
			if (fd >= 0)
				close(fd);
			close_listeners(m);
			return m->detail;
		}
		m->listeners[i] = fd;
	}
	return NULL;
}

/* Kill qemu, unless it has been reaped and its pid freed. */
/*
 * A USB device on another host, (devices (usb ... (host "[USER@]HOST"))):
 * one ssh, the user's own with the user's config and keys, running
 * usbredirect there on the device by its ids, listening on a port of that
 * host's loopback, and forwarding that port to usbredir-N.sock in the
 * machine's directory, which qemu's usb-redir connects to. A port taken
 * there leaves usbredirect refusing and ssh gone, and the machine without
 * the device; usbredirect's own message is in usbredir-N.log. 0, or why.
 */
static const char *start_redirects(hull_machine *m)
{
	for (unsigned i = 0u; i < m->device_count; i++) {
		const hull_device *d = &m->device[i];
		char               forward[4400];
		char               id[24];
		char               at[32];
		char               log[4300];
		unsigned           port = 20000u + (unsigned)(((unsigned)getpid() * 131u + i * 7919u +
		                                               (unsigned)time(NULL)) % 40000u);
		pid_t              child;

		if (d->kind != HULL_DEVICE_USB || d->remote[0] == '\0')
			continue;
		snprintf(forward, sizeof forward, "%s/usbredir-%u.sock:127.0.0.1:%u", m->dir, i, port);
		snprintf(id, sizeof id, "%s:%s", d->vendor, d->product);
		snprintf(at, sizeof at, "127.0.0.1:%u", port);
		snprintf(log, sizeof log, "%s/usbredir-%u.log", m->dir, i);
		if (strlen(m->dir) + sizeof "/usbredir-00.sock" > sizeof ((struct sockaddr_un *)0)->sun_path)
			return "the machine's directory is too long for a socket for its remote USB device";
		child = fork();
		if (child < 0)
			return "ssh for a remote USB device could not be started";
		if (child == 0) {
			int null = open("/dev/null", O_RDONLY | O_CLOEXEC);
			int out = open(log, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);

			if (null < 0 || out < 0 || dup2(null, 0) < 0 || dup2(out, 1) < 0 || dup2(out, 2) < 0 ||
			    setsid() < 0)
				_exit(126);
			execlp("ssh", "ssh", "-o", "BatchMode=yes", "-o", "ExitOnForwardFailure=yes",
			       "-o", "StreamLocalBindUnlink=yes", "-o", "ServerAliveInterval=15",
			       "-L", forward, d->remote, "--", "usbredirect", "--device", id, "--as", at,
			       (char *)NULL);
			_exit(127);
		}
		m->redir[i] = child;
	}
	return NULL;
}

/* Whether the machine is given a GPIO chip or an I2C bus. */
static int has_vhost(const hull_machine *m)
{
	for (unsigned i = 0u; i < m->device_count; i++)
		if (m->device[i].kind == HULL_DEVICE_GPIO || m->device[i].kind == HULL_DEVICE_I2C)
			return 1;
	return 0;
}

/* rust-vmm's vhost-device daemon `name`: the one hull's build put in the
 * user's cache (make vhost-device), else the PATH's. */
static void vhost_daemon(const char *name, char *out, size_t cap)
{
	const char *cache = getenv("XDG_CACHE_HOME");
	const char *home = getenv("HOME");

	if (cache != NULL && cache[0] == '/')
		snprintf(out, cap, "%s/hull/vhost-device-%s/bin/%s", cache, HULL_VHOST_DEVICE_REV, name);
	else if (home != NULL && home[0] == '/')
		snprintf(out, cap, "%s/.cache/hull/vhost-device-%s/bin/%s", home, HULL_VHOST_DEVICE_REV,
		         name);
	else
		out[0] = '\0';
	if (out[0] == '\0' || access(out, X_OK) != 0)
		snprintf(out, cap, "%s", name);
}

/*
 * Each GPIO chip and I2C bus given to the machine (section 4.13): rust-vmm's
 * vhost-device-gpio or vhost-device-i2c, run as the user on the host's node,
 * serving vhost-N.sock0 in the machine's directory, which qemu's
 * vhost-user device connects to as it starts -- so the socket is waited
 * for here. The daemon ends with the machine. 0, or why.
 */
static const char *start_vhost(hull_machine *m)
{
	for (unsigned i = 0u; i < m->device_count; i++) {
		const hull_device *d = &m->device[i];
		const char        *name = d->kind == HULL_DEVICE_GPIO ? "vhost-device-gpio" : "vhost-device-i2c";
		const char        *digits;
		char               program[4400];
		char               socket_path[4300];
		char               made[4400];
		char               list[200];
		char               log[4300];
		pid_t              child;

		if (d->kind != HULL_DEVICE_GPIO && d->kind != HULL_DEVICE_I2C)
			continue;
		/* The chip's or the bus's number, from /dev/gpiochipN or /dev/i2c-N. */
		digits = d->path + strlen(d->path);
		while (digits > d->path && isdigit((unsigned char)digits[-1]))
			digits--;
		if (*digits == '\0')
			return "a GPIO chip or I2C bus is named by its node, /dev/gpiochipN or /dev/i2c-N";
		if (d->kind == HULL_DEVICE_GPIO)
			snprintf(list, sizeof list, "%s", digits);
		else
			snprintf(list, sizeof list, "%s:%s", digits, d->serial);
		vhost_daemon(name, program, sizeof program);
		snprintf(socket_path, sizeof socket_path, "%s/vhost-%u.sock", m->dir, i);
		snprintf(made, sizeof made, "%s0", socket_path);
		snprintf(log, sizeof log, "%s/vhost-%u.log", m->dir, i);
		if (strlen(made) >= sizeof ((struct sockaddr_un *)0)->sun_path)
			return "the machine's directory is too long for its GPIO or I2C device's socket";
		child = fork();
		if (child < 0)
			return "a vhost-device daemon could not be started";
		if (child == 0) {
			int null = open("/dev/null", O_RDONLY | O_CLOEXEC);
			int out = open(log, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);

			if (null < 0 || out < 0 || dup2(null, 0) < 0 || dup2(out, 1) < 0 || dup2(out, 2) < 0 ||
			    setsid() < 0)
				_exit(126);
			execlp(program, program, "-s", socket_path, "-c", "1", "-l", list, (char *)NULL);
			_exit(127);
		}
		m->vhost[i] = child;
		for (int tries = 0; tries < 100 && access(made, F_OK) != 0; tries++) {
			if (waitpid(child, NULL, WNOHANG) == child) {
				m->vhost[i] = 0;
				snprintf(m->detail, sizeof m->detail, "%s ended before it served %s: its own word "
				         "is in the machine's vhost-%u.log; `make vhost-device` builds it", name,
				         d->path, i);
				return m->detail;
			}
			usleep(50000);
		}
	}
	return NULL;
}

/* Each remote USB device's ssh, and so its far usbredirect, ended. */
static void end_redirects(hull_machine *m)
{
	for (unsigned i = 0u; i < HULL_MAX_DEVICES; i++) {
		if (m->vhost[i] <= 0)
			continue;
		kill(m->vhost[i], SIGTERM);
		waitpid(m->vhost[i], NULL, 0);
		m->vhost[i] = 0;
	}
	for (unsigned i = 0u; i < HULL_MAX_DEVICES; i++) {
		if (m->redir[i] <= 0)
			continue;
		kill(-m->redir[i], SIGTERM);
		kill(m->redir[i], SIGTERM);
		waitpid(m->redir[i], NULL, 0);
		m->redir[i] = 0;
	}
}

static void kill_qemu(hull_machine *m);
static int wait_done(hull_machine *m, int timeout_ms);

/* `hull stop --power-cut`: qemu killed, the guest told nothing. */
static hull_status qemu_power_cut(hull_core *core, hull_machine *m, hull_error *error)
{
	(void)core;
	if (!m->started || wait_done(m, 0))
		return fail(error, HULL_ERR_RUNTIME, "the machine is not running");
	kill_qemu(m);
	return HULL_OK;
}

static void kill_qemu(hull_machine *m)
{
	pthread_mutex_lock(&m->lock);
	/* What qemu writes as it goes is no sound the guest made. */
	hull_audio_log_hush(m->audio);
	if (!m->done && m->adopted)
		syscall(SYS_pidfd_send_signal, m->pidfd, SIGKILL, NULL, 0u);
	else if (!m->done && m->qemu > 0)
		kill(m->qemu, SIGKILL);
	pthread_mutex_unlock(&m->lock);
}

/* The agent told hello, the spec and start, and its `started` heard. 1,
 * or 0 with the reason in m->detail. */
static int handshake(hull_machine *m)
{
	hull_msg msg = { 0 };

	hull_msg_raw(&msg, "(5:hello(2:ch1:0)(8:features)(5:proto1:1))");
	send_msg(m, &msg);
	if (!expect(m, "hello"))
		return 0;
	hull_msg_raw(&msg, "(4:spec(2:ch1:0)");
	hull_msg_bytes(&msg, m->spec, m->spec_length);
	if (m->secrets.data != NULL)
		hull_msg_bytes(&msg, m->secrets.data, m->secrets.length);
	if (m->ssh.data != NULL)
		hull_msg_bytes(&msg, m->ssh.data, m->ssh.length);
	if (m->names != NULL)
		hull_msg_bytes(&msg, m->names, m->names_length);
	hull_msg_raw(&msg, ")");
	/* A machine that wakes is told them again at each power-on; release()
	 * forgets them then. */
	if (!m->wake_lan && !m->wake_rtc) {
		forget_secrets(m);
		forget_ssh(m);
	}
	pthread_mutex_lock(&m->send_lock);
	if (m->connected && hull_wire_send(m->wire.fd, &msg) != 0)
		m->connected = 0;
	pthread_mutex_unlock(&m->send_lock);
	if (msg.data != NULL)
		explicit_bzero(msg.data, msg.cap);
	hull_msg_free(&msg);
	if (!expect(m, "ready"))
		return 0;
	if (getrandom(m->token, sizeof m->token, 0) != (ssize_t)sizeof m->token) {
		snprintf(m->detail, sizeof m->detail, "no randomness for the token");
		return 0;
	}
	hull_msg_raw(&msg, "(5:start(2:ch1:0)(5:token");
	hull_msg_atom(&msg, m->token, sizeof m->token);
	hull_msg_raw(&msg, "))");
	send_msg(m, &msg);
	if (!expect(m, "started"))
		return 0;
	m->ready = 1;
	return 1;
}

/* Without a forwarder a port's connections wait in its backlog,
 * unanswered; the machine runs. */
static void start_forwarder(hull_machine *m)
{
	if (m->port_count > 0u && m->wake >= 0 &&
	    pthread_create(&m->forwarder, NULL, forward_ports, m) == 0)
		m->forwarding = 1;
	else if (m->port_count > 0u)
		host->log(m->core, 3, "the machine's ports cannot be forwarded");
}

/* A virtualbox machine (project.md section 12): VirtualBox refuses to run
 * beside KVM and needs a kernel module, so it runs inside a qemu vm, and
 * `hull virtualbox host` makes all that: this machine's tree as a disk,
 * the outer vm on a core of its own, and VBoxHeadless in it. Its stdin and
 * stdout are the agent's wire, relayed from the guest's UART. Most of a
 * minute passes before that answers, and the core's loop must not wait
 * for it, so the reader takes the wire up: the machine is running from
 * here, and an exec before the agent is up is refused. */
static hull_status hosted_start(hull_core *core, hull_machine *m, hull_error *error)
{
	struct utsname name;
	char        agent[4200];
	char        self[4200];
	char        work[4096];
	char        memory[32];
	char        cpus[32];
	const char *reason;
	const char *machine;
	const char *argv[11u + 2u * MAX_VOLUMES];
	unsigned    argc = 0u;
	int         pair[2];
	char       *slash;

	if (!agent_path(agent, sizeof agent, host_arch()) || (slash = strrchr(agent, '/')) == NULL)
		return fail(error, HULL_ERR_RUNTIME, "hull's agent cannot be found");
	snprintf(self, sizeof self, "%.*s/hull", (int)(slash - agent), agent);
	/* What can be said now rather than a minute into a start. */
	if (access("/dev/kvm", R_OK | W_OK) != 0)
		return fail(error, HULL_ERR_RUNTIME, "VirtualBox runs inside a vm here, and /dev/kvm is "
		            "not open to this user");
	if (uname(&name) != 0)
		return fail(error, HULL_ERR_RUNTIME, "the host's kernel release cannot be read");
	snprintf(work, sizeof work, "/lib/modules/%s/misc/vboxdrv.ko", name.release);
	if (access(work, R_OK) != 0)
		return fail(error, HULL_ERR_RUNTIME, "the outer vm loads the host's vboxdrv.ko, and "
		            "there is none for this kernel: VirtualBox " HULL_VBOX_VERSION " installed "
		            "on the host builds it");
	if (hull_vbox_dir(work, sizeof work) != 0)
		return fail(error, HULL_ERR_RUNTIME, "the user's cache directory cannot be found");
	{
		char headless[4300];

		snprintf(headless, sizeof headless, "%s/%s", work, HULL_VBOX_HEADLESS);
		if (access(headless, X_OK) != 0)
			return fail(error, HULL_ERR_RUNTIME, "no VirtualBox has been fetched: `hull "
			            "virtualbox fetch` downloads it, once");
	}
	for (unsigned i = 0u; i < m->volume_count; i++)
		if (m->volume_file[i])
			return fail(error, HULL_ERR_RUNTIME, "a volume that is a file is not one VirtualBox "
			            "shares: give the directory it is in");
	if ((reason = make_dir(m)) != NULL || (reason = open_listeners(m)) != NULL ||
	    (reason = open_segments(m)) != NULL) {
		if (reason != m->detail)
			snprintf(m->detail, sizeof m->detail, "%s", reason);
		close_segments(m);
		remove_dir(m);
		return fail(error, HULL_ERR_RUNTIME, m->detail);
	}
	machine = strrchr(m->dir, '/') + 1;
	if (hull_vbox_work(machine, work, sizeof work) != 0 ||
	    socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0) {
		remove_dir(m);
		return fail(error, HULL_ERR_RUNTIME, "the machine's work cannot be placed");
	}
	snprintf(memory, sizeof memory, "%lu", m->memory_mib);
	snprintf(cpus, sizeof cpus, "%u", m->cpus);
	if (m->port_count > 0u)
		m->wake = eventfd(0u, EFD_CLOEXEC);
	/* What it is told, each volume a path and its mode after the rest: a
	 * shared folder of VirtualBox's each, which is a directory. */
	argv[argc++] = "hull";
	argv[argc++] = "virtualbox";
	argv[argc++] = "host";
	argv[argc++] = work;
	argv[argc++] = m->root;
	argv[argc++] = agent;
	argv[argc++] = memory;
	argv[argc++] = cpus;
	argv[argc++] = m->no_network ? "none" : "nat";
	argv[argc++] = m->ssh.data != NULL ? "ssh" : "none";
	for (unsigned i = 0u; i < m->volume_count; i++) {
		argv[argc++] = m->volume_host[i];
		argv[argc++] = m->volume_readonly[i] ? "ro" : "rw";
	}
	argv[argc] = NULL;
	m->qemu = fork();
	if (m->qemu == 0) {
		char log[4300];
		int  fd;

		prctl(PR_SET_PDEATHSIG, SIGKILL);
		snprintf(log, sizeof log, "%s/qemu.log", m->dir);
		fd = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0600);
		dup2(pair[1], 0);
		dup2(pair[1], 1);
		if (fd >= 0)
			dup2(fd, 2);
		/* Its wires: each segment's port kept open across the exec,
		 * FD:MAC, for a card of VirtualBox's (cli/vbox_host.c). */
		{
			char   wires[MAX_SEGMENTS * 32u + 1u] = "";
			size_t at = 0u;

			for (unsigned i = 0u; i < m->segment_count; i++) {
				char mac[24];
				int  kept = fcntl(m->segment_fd[i], F_DUPFD, 3);

				if (kept < 0)
					_exit(126);
				segment_mac(m, i, mac, sizeof mac);
				at += (size_t)snprintf(wires + at, sizeof wires - at, "%s%d:%s",
				                       at > 0u ? "," : "", kept, mac);
			}
			setenv("HULL_VBOX_SEGMENTS", wires, 1);
		}
		execv(self, (char *const *)argv);
		_exit(127);
	}
	close_segments(m);
	close(pair[1]);
	if (m->qemu < 0) {
		close(pair[0]);
		remove_dir(m);
		return fail(error, HULL_ERR_RUNTIME, "hull virtualbox host could not be started");
	}
	m->hosted_fd = pair[0];
	if (pthread_create(&m->reader, NULL, read_agent, m) != 0) {
		close(pair[0]);
		kill_qemu(m);
		waitpid(m->qemu, NULL, 0);
		m->done = 1;
		remove_dir(m);
		return fail(error, HULL_ERR_INTERNAL, "out of memory");
	}
	m->started = 1;
	host->on_state(core, m, "running");
	return HULL_OK;
}

/* One qemu for the machine, started and dialled: its passt, its
 * segments' ports, the agent's socket and a sleeping machine's monitor
 * made for it and handed over. The agent's descriptor; -1 where qemu ran
 * and the agent was not reached, for the start to try another context id;
 * -2 where qemu did not run, why in m->detail. The start calls it, and a
 * hibernated machine's reader again for its resume. */
/* A line of the audio log, said in the machine's output as it comes. */
static void audio_said(void *context, const char *line)
{
	hull_machine *m = context;
	char          said[300];
	int           n = snprintf(said, sizeof said, "hull: audio: %s\n", line);

	if (n > 0)
		host->on_data(m->core, NULL, 2, (const uint8_t *)said, (size_t)n >= sizeof said ? sizeof said - 1u : (size_t)n);
}

/* The last of the sound read and said, and its capture removed. */
static void audio_ends(hull_machine *m)
{
	hull_audio_log *log;
	char            wav[4200];

	pthread_mutex_lock(&m->lock);
	log = m->audio;
	m->audio = NULL;
	pthread_mutex_unlock(&m->lock);
	/* A log that could not start leaves its capture all the same: the
	 * machine's directory was left with it in, "left behind". */
	if (log != NULL)
		hull_audio_log_stop(log);
	if (m->audio_wanted) {
		snprintf(wav, sizeof wav, "%s/sound.wav", m->dir);
		unlink(wav);
	}
}

/* Its sound card's output captured into its directory, its log begun, and
 * the machine, held at its start (-S) until then, let go: a sound at boot
 * is in it. Whatever fails is said, and the machine runs on. A relaunch
 * (a hibernated machine's) begins it again. */
static void audio_begins(hull_machine *m)
{
	char            wav[4200];
	char            command[4600];
	char            line[4096];
	char            why[300];
	const char     *names[1] = { "card" };
	const char     *paths[1] = { wav };
	hull_audio_log *log;

	audio_ends(m);
	snprintf(wav, sizeof wav, "%s/sound.wav", m->dir);
	unlink(wav);
	/* HMP's answer is its refusal; a capture made prints nothing. */
	snprintf(command, sizeof command, "{\"execute\":\"human-monitor-command\",\"arguments\":"
	         "{\"command-line\":\"wavcapture %s sound\"}}\n", wav);
	if (monitor_say(m, command, line, sizeof line) != 1)
		audio_said(m, "a capture could not be asked for: qemu's monitor did not answer");
	else if (strstr(line, "\"return\": \"\"") == NULL && strstr(line, "\"return\":\"\"") == NULL &&
	         strstr(line, "\"return\": {}") == NULL)
		audio_said(m, line);
	if ((log = hull_audio_log_start(names, paths, 1u, m->audio_log, m->audio_record, audio_said, m, why,
	                                sizeof why)) == NULL)
		audio_said(m, why);
	pthread_mutex_lock(&m->lock);
	m->audio = log;
	pthread_mutex_unlock(&m->lock);
	if (monitor_say(m, "{\"execute\":\"cont\"}\n", line, sizeof line) != 1)
		audio_said(m, "the machine could not be let go: qemu's monitor did not answer");
}

/* What is qemu's to have, let go of here: once it runs, or where it could
 * not be started. */
static void close_given(hull_machine *m)
{
	if (m->agent_listen >= 0)
		close(m->agent_listen);
	m->agent_listen = -1;
	if (m->monitor_peer >= 0)
		close(m->monitor_peer);
	m->monitor_peer = -1;
	if (m->network >= 0)
		close(m->network);
	m->network = -1;
	close_segments(m);
	close_lines(m);
}

static int launch(hull_machine *m, const char *kernel, const char *mbuf, int share_modules,
                  uint32_t cid)
{
	const char *reason;

	/* A passt each time: the last ended with its qemu. */
	if ((reason = start_network(m)) != NULL) {
		if (reason != m->detail)
			snprintf(m->detail, sizeof m->detail, "%s", reason);
		return -2;
	}
	if ((reason = open_segments(m)) != NULL || (reason = open_lines(m)) != NULL) {
		close_given(m);
		return -2;
	}
	if (cid == 0u && (m->agent_listen = agent_socket(m)) < 0) {
		snprintf(m->detail, sizeof m->detail, "the agent's serial socket: %s", strerror(errno));
		close_given(m);
		return -2;
	}
	/* A sleeping or waking machine's monitor, for its wake
	 * (hull_qemu_wake) and, off, its power (power_cycle). */
	if (m->sleep || m->wake_lan || m->wake_rtc || m->audio_wanted || m->kernel_hull) {
		int pair[2];

		if (m->monitor >= 0)
			close(m->monitor);
		m->monitor = -1;
		m->monitor_ready = 0;
		if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0) {
			m->monitor = pair[0];
			m->monitor_peer = pair[1];
		}
	}
	/* A 2D screen by VNC is qemu's D-Bus display too, where its monitor's
	 * path fits a socket's. */
	m->local_display = ((m->vnc && m->gpu == 0) || m->local) &&
	                   hull_display_fits(display_monitor(m));
	if (m->modem && start_modem(m) != 0) {
		snprintf(m->detail, sizeof m->detail, "hull modem-device could not be started: %s", strerror(errno));
		host->log(m->core, 2, m->detail);
		close_given(m);
		return -2;
	}
	m->qemu = spawn(m, kernel, mbuf, share_modules, cid);
	if (m->qemu > 0 && (m->guaranteed_cpus != 0u || m->guaranteed_memory != 0u)) {
		const char *why = guarantee(m);

		if (why != NULL) {
			snprintf(m->detail, sizeof m->detail, "%s", why);
			kill_qemu(m);
			waitpid(m->qemu, NULL, 0);
			m->done = 1;
			m->qemu = -1;
		}
	}
	if (m->qemu > 0 && m->local_display)
		hull_display_link(display_monitor(m), m->address_text, m->display_link,
		                  sizeof m->display_link);
	close_given(m);
	if (m->qemu < 0)
		return -2;
	if (m->audio_wanted)
		audio_begins(m);
	return dial(m, cid);
}

/* A volume at /lib/modules, /usr/lib/modules or above either covers the
 * modules hull shares there for its own kernel, and modprobe then finds
 * the volume's trees, for other kernels, and not the one booted: netcfgd's
 * `veth` "Unknown device type" (inbox 20261124T1905Z), its conf mounting
 * the host's /lib/modules for the host's kernel. Said on the machine's
 * stderr as it starts, the volume being the file's to drop. */
static void warn_covered_modules(hull_machine *m, const char *modules)
{
	static const char *const shared[] = { "/lib/modules", "/usr/lib/modules" };
	const char              *release = strrchr(modules, '/') != NULL ? strrchr(modules, '/') + 1 :
	                                   modules;

	for (unsigned i = 0u; i < m->volume_count; i++) {
		const char *guest = m->volume_guest[i];
		size_t      n;

		if (guest == NULL)
			continue;
		n = strlen(guest);
		while (n > 1u && guest[n - 1u] == '/')
			n--;
		for (unsigned k = 0u; k < 2u; k++) {
			char line[900];
			int  said;

			if (strncmp(shared[k], guest, n) != 0 ||
			    (shared[k][n] != '\0' && shared[k][n] != '/'))
				continue;
			said = snprintf(line, sizeof line, "hull: the volume at %.*s covers the modules of "
			                "the kernel this machine boots, %s, which hull gives it at %s: "
			                "modprobe will find the volume's and not its own. Drop the "
			                "volume, or boot the host's kernel by (tuning (vm (profile full)))\n",
			                (int)n, guest, release, shared[k]);
			if (said > 0)
				host->on_data(m->core, NULL, 2, (const uint8_t *)line,
				              (size_t)said < sizeof line ? (size_t)said : sizeof line - 1u);
			break;
		}
	}
}

static hull_status qemu_start(hull_core *core, hull_machine *m, hull_error *error)
{
	struct utsname name;
	const char    *reason;
	const char    *venus;          /* why (gpu venus) cannot run here */
	const char    *kernel;         /* the -kernel file */
	char           mbuf[4300] = "";   /* its modules, the host's or the fetched kernel's */
	char           kbuf[4300];     /* the host kernel's path, for bundled */
	char           ibuf[4200];     /* the image's /hull/kernel, for (kernel image) */
	char           rbuf[256];      /* a path kernel's release */
	int            load_modules;   /* the host has this release's modules */
	int            share_modules = 0; /* the guest is given them, in /lib/modules */
	int            fd = -1;

	if (m->takes_input && m->input == NULL && (m->input = input_stream(m, core)) == NULL)
		return fail(error, HULL_ERR_INTERNAL, "out of memory");
	if (m->started || m->qemu > 0)
		return fail(error, HULL_ERR_BUSY, "the machine has been started already");
	if (m->hosted)
		return hosted_start(core, m, error);
	if (uname(&name) != 0 ||
	    (strcmp(name.machine, "x86_64") != 0 && strcmp(name.machine, "aarch64") != 0 &&
	     strcmp(name.machine, "riscv64") != 0 && strcmp(name.machine, "s390x") != 0 &&
	     strcmp(name.machine, "ppc64le") != 0))
		return fail(error, HULL_ERR_RUNTIME, "the qemu engine boots on x86_64, aarch64, "
		            "riscv64, s390x and ppc64le hosts");
	/* ppc64le's qemu: Debian's qemu-system-ppc where it is installed,
	 * else the same package unpacked into the user's cache by `make
	 * qemu-ppc`, whose firmware, SLOF, every Debian qemu ships. */
	if (m->ppc64le) {
		const char *cache = getenv("XDG_CACHE_HOME");
		const char *home = getenv("HOME");

		snprintf(m->ppc_qemu, sizeof m->ppc_qemu, "/usr/bin/qemu-system-ppc64");
		if (access(m->ppc_qemu, X_OK) != 0) {
			if (cache != NULL && cache[0] == '/')
				snprintf(m->ppc_qemu, sizeof m->ppc_qemu,
				         "%s/hull/qemu-system-ppc/usr/bin/qemu-system-ppc64", cache);
			else if (home != NULL && home[0] == '/')
				snprintf(m->ppc_qemu, sizeof m->ppc_qemu,
				         "%s/.cache/hull/qemu-system-ppc/usr/bin/qemu-system-ppc64", home);
			if (access(m->ppc_qemu, X_OK) != 0)
				return fail(error, HULL_ERR_RUNTIME, "a ppc64le machine runs under "
				            "qemu-system-ppc64, Debian's qemu-system-ppc, which is not installed: "
				            "`make qemu-ppc` unpacks it into the user's cache");
		}
	}
	if (!m->emu && access("/dev/kvm", R_OK | W_OK) != 0)
		return fail(error, HULL_ERR_RUNTIME, access("/dev/kvm", F_OK) != 0 ?
		            "this host has no /dev/kvm: (backend emu) runs the machine emulated" :
		            "/dev/kvm is not open to this user: hull doctor gives the line that opens it, "
		            "good from the next login; (backend emu) runs the machine emulated");
	/* Venus's needs on the host: /dev/udmabuf and the render server
	 * (engine/display.c), without either of which the machine boots and
	 * the guest's Vulkan fails. */
	if (m->gpu == 2 && (venus = hull_display_venus_refusal()) != NULL)
		return fail(error, HULL_ERR_RUNTIME, venus);
	if (m->transport == 1 && access("/dev/vhost-vsock", R_OK | W_OK) != 0)
		return fail(error, HULL_ERR_RUNTIME, "(transport vsock), and /dev/vhost-vsock is not "
		            "open to this user: (transport auto) takes a serial port instead");
	if (m->hal9001 && !hull_hal9001_present())
		return fail(error, HULL_ERR_RUNTIME, "(firmware hal9001): " HULL_HAL9001_MISSING);

	/* The kernel, and the release whose modules it wants. bundled is the
	 * host's own, always modular here. A path kernel is the user's on disk,
	 * and an image kernel is the image's own /hull/kernel (Appendix F): both
	 * are booted as given, and their modules are the host's for the release
	 * the image carries where it has them (a distribution kernel), or none
	 * where it does not (a kernel with its drivers built in). */
	/* An arm64 machine boots the arm64 kernel `hull kernel fetch --arch
	 * arm64` put in the cache, with its modules, the host's being amd64's;
	 * a kernel given by path is booted as given. */
	/* (kernel bundled), every plan's default, is Appendix F's bundled
	 * kernel: hull's own wherever `make kernel` built it beside hull, and
	 * the host's or the fetched one standing in where it did not. (profile
	 * full) keeps the stand-in, Appendix F's escape hatch for a full
	 * distribution's kernel: a workload wanting a module outside hull's
	 * set is a full machine's. So is a screen's, as a sleeping machine's
	 * is: hull's kernel has no DRM or virtio-input, and a vm with (display
	 * vnc) on it had no output of its own (2026-11-20, the first
	 * check-qemu with the kernel built since). Its sound, virtio_snd, it
	 * has built in since 2026-12-18, for the audio log; a kernel built
	 * before is silent. */
	if (!m->kernel_hull && !m->kernel_fetched && m->kernel_path == NULL && !m->kernel_image &&
	    !m->profile_full && !m->sleep && !m->screen && !has_pci(m) && !m->modem && !m->iommu && !m->riscv64 &&
	    !m->s390x &&
	    !m->arm && !m->ppc64le &&
	    agent_path(kbuf, sizeof kbuf, host_arch()) && strrchr(kbuf, '/') != NULL) {
		snprintf(strrchr(kbuf, '/'), sizeof kbuf - (size_t)(strrchr(kbuf, '/') - kbuf),
		         "/vmlinuz-hull%s", m->arm64 ? "-arm64" : "");
		m->kernel_hull = access(kbuf, R_OK) == 0;
	}
	if (m->kernel_hull) {
		/* hull's own (Appendix F): every driver it boots with built in,
		 * so its initramfs loads none; the modules it was built with,
		 * modules-hull beside it, are the guest's to modprobe. The host's
		 * cannot be: a module loads only into the build it came from. */
		/* An arm64 machine's is arm64's, vmlinuz-hull-arm64, a gzipped
		 * Image, which carries no release a reader can find as a
		 * bzImage does: its modules are the one release modules.dep
		 * indexes under modules-hull-arm64. */
		const char *arch = m->arm64 ? "-arm64" : "";
		char        dep[4400];

		if (m->riscv64 || m->s390x || m->arm || m->ppc64le)
			return fail(error, HULL_ERR_RUNTIME, m->ppc64le ?
			            "(kernel hull) is built for amd64 and arm64: a ppc64le machine boots "
			            "Debian's, `hull kernel fetch --arch ppc64le`'s" : m->s390x ?
			            "(kernel hull) is built for amd64 and arm64: an s390x machine boots "
			            "Debian's, `hull kernel fetch --arch s390x`'s" : m->arm ?
			            "(kernel hull) is built for amd64 and arm64: an arm machine boots "
			            "Debian's, `hull kernel fetch --arch arm`'s" :
			            "(kernel hull) is built for amd64 and arm64: a "
			            "riscv64 machine boots Debian's, `hull kernel fetch --arch riscv64`'s");
		if (!agent_path(kbuf, sizeof kbuf, host_arch()) || strrchr(kbuf, '/') == NULL)
			return fail(error, HULL_ERR_RUNTIME, "hull's own kernel cannot be found");
		snprintf(strrchr(kbuf, '/'), sizeof kbuf - (size_t)(strrchr(kbuf, '/') - kbuf),
		         "/vmlinuz-hull%s", arch);
		if (access(kbuf, R_OK) != 0)
			return fail(error, HULL_ERR_RUNTIME, m->arm64 ?
			            "(kernel hull) on an arm64 machine boots vmlinuz-hull-arm64 beside hull, "
			            "and there is none: `make kernel` builds it where aarch64-linux-gnu-gcc "
			            "is installed" :
			            "(kernel hull) boots vmlinuz-hull beside hull, "
			            "and there is none: `make kernel` builds it");
		kernel = kbuf;
		load_modules = 0;
		snprintf(mbuf, sizeof mbuf, "%.*s/modules-hull%s/lib/modules",
		         (int)(strrchr(kbuf, '/') - kbuf), kbuf, arch);
		if (m->arm64 ? own_release(mbuf, rbuf, sizeof rbuf) :
		    kernel_release(kbuf, rbuf, sizeof rbuf)) {
			size_t at = strlen(mbuf);

			snprintf(mbuf + at, sizeof mbuf - at, "/%s", rbuf);
			snprintf(dep, sizeof dep, "%s/modules.dep", mbuf);
			share_modules = access(dep, R_OK) == 0;
		} else {
			share_modules = 0;
		}
		m->micro = micro_fits(m, kbuf, sizeof kbuf);
		/* hal9001's firmware enters an unpacked kernel by PVH, which
		 * spares the bzImage's own unpacking: 2 s of a start under TCG
		 * (hal9001's measure). vmlinux-hull is `make kernel`'s beside
		 * vmlinuz-hull, the same build. */
		if (m->hal9001) {
			char   elf[sizeof kbuf];
			size_t dir = (size_t)(strrchr(kbuf, '/') - kbuf);

			if (dir + sizeof "/vmlinux-hull" > sizeof elf)
				dir = 0u;
			snprintf(elf, sizeof elf, "%.*s/vmlinux-hull", (int)dir, kbuf);
			if (access(elf, R_OK) == 0) {
				snprintf(kbuf, sizeof kbuf, "%s", elf);
				host->log(core, 6, "a vm on hal9001's firmware boots hull's kernel unpacked, by PVH");
			} else {
				host->log(core, 5, "a vm on hal9001's firmware boots vmlinuz-hull: there is no "
				          "vmlinux-hull beside it to enter by PVH");
			}
		}
	} else if (strcmp(guest_arch(m), host_arch()) != 0 && m->kernel_path == NULL && !m->kernel_image) {
		/* A guest of another arch than the host's boots that arch's
		 * fetched kernel, the host's being of no use to it: arm64's on
		 * an x86_64 host, amd64's on an arm64 one. */
		const hull_kernel_pin *pin = hull_kernel_pin_of(guest_arch(m));
		char                   fetched[4096];
		static char            why[200];

		if (pin == NULL || hull_kernel_dir_of(guest_arch(m), fetched, sizeof fetched) != 0)
			fetched[0] = '\0';
		snprintf(kbuf, sizeof kbuf, "%s/boot/%s-%s", fetched, pin != NULL ? pin->image : "vmlinuz",
		         pin != NULL ? pin->release : "");
		snprintf(mbuf, sizeof mbuf, "%s/lib/modules/%s", fetched, pin != NULL ? pin->release : "");
		if (fetched[0] == '\0' || access(kbuf, R_OK) != 0) {
			snprintf(why, sizeof why, "an %s machine boots Debian's %s kernel, and none has "
			         "been fetched: `hull kernel fetch --arch %s` downloads it", guest_arch(m),
			         guest_arch(m), guest_arch(m));
			return fail(error, HULL_ERR_RUNTIME, why);
		}
		kernel = kbuf;
		load_modules = 1;
	} else if (m->kernel_path != NULL || m->kernel_image) {
		if (m->kernel_image) {
			snprintf(ibuf, sizeof ibuf, "%s/hull/kernel", m->root);
			kernel = ibuf;
		} else {
			kernel = m->kernel_path;
		}
		if (access(kernel, R_OK) != 0)
			return fail(error, HULL_ERR_RUNTIME, m->kernel_image ?
			            "(kernel image) wants the image's own /hull/kernel, and it has none" :
			            "the kernel at (kernel \"path:...\") cannot be read");
		if (kernel_release(kernel, rbuf, sizeof rbuf)) {
			char dep[4400];

			snprintf(mbuf, sizeof mbuf, "/lib/modules/%s", rbuf);
			snprintf(dep, sizeof dep, "%s/modules.dep", mbuf);
			load_modules = access(dep, R_OK) == 0;
		} else {
			load_modules = 0;
		}
	} else {
		/* The host's own, where the user may read it; else the kernel
		 * `hull kernel fetch` put in the user's cache (Appendix F), as
		 * Ubuntu keeps /boot/vmlinuz root's alone. HULL_BOOT_DIR names
		 * another /boot, for the test of that, and HULL_MODULES_DIR
		 * another /lib/modules/RELEASE. */
		const char *boot = getenv("HULL_BOOT_DIR");
		const char *modules_dir = getenv("HULL_MODULES_DIR");
		const char *lacks = NULL;
		char        fetched[4096];
		/* Debian names riscv64's boot/vmlinux-RELEASE, an Image, where
		 * the others' are vmlinuz (engine/kernel.h). */
		const hull_kernel_pin *own = hull_kernel_pin_of(host_arch());
		const char            *image = own != NULL ? own->image : "vmlinuz";

		snprintf(kbuf, sizeof kbuf, "%s/%s-%s",
		         boot != NULL && boot[0] == '/' ? boot : "/boot", image, name.release);
		snprintf(mbuf, sizeof mbuf, "/lib/modules/%s", name.release);
		if (modules_dir != NULL && modules_dir[0] == '/')
			snprintf(mbuf, sizeof mbuf, "%s", modules_dir);
		/* (kernel fetched) asks for that one wherever the host's can be
		 * read: the same kernel on every host, Appendix F's aim. And a
		 * host's kernel may lack what a guest needs: Debian's cloud
		 * kernel has no 9p. */
		if (m->kernel_fetched || access(kbuf, R_OK) != 0 ||
		    (lacks = hull_qemu_kernel_lacks(mbuf)) != NULL) {
			/* The host's arch's: an arm64 host's is arm64's pin. */
			const hull_kernel_pin *pin = hull_kernel_pin_of(guest_arch(m));
			const char *release = pin != NULL ? pin->release : HULL_KERNEL_RELEASE;

			if (hull_kernel_dir_of(guest_arch(m), fetched, sizeof fetched) != 0)
				fetched[0] = '\0';
			snprintf(kbuf, sizeof kbuf, "%s/boot/%s-%s", fetched, image, release);
			snprintf(mbuf, sizeof mbuf, "%s/lib/modules/%s", fetched, release);
			if ((fetched[0] == '\0' || access(kbuf, R_OK) != 0) && lacks != NULL) {
				snprintf(m->detail, sizeof m->detail, "%s, the host's being the guest's: "
				         "`hull kernel fetch` downloads Debian's, once", lacks);
				return fail(error, HULL_ERR_RUNTIME, m->detail);
			}
			if (fetched[0] == '\0' || access(kbuf, R_OK) != 0)
				return fail(error, HULL_ERR_RUNTIME, m->kernel_fetched ?
				            "(kernel fetched) wants the kernel `hull kernel fetch` downloads, "
				            "and none has been fetched" :
				            "the host's kernel cannot be read by the user, and no kernel has "
				            "been fetched: `hull kernel fetch` downloads Debian's, once");
		}
		kernel = kbuf;
		load_modules = 1;
	}

	if (!m->kernel_hull)
		share_modules = load_modules;

	/* (share auto): virtiofs where it will work, and 9p where hull cannot
	 * tell. A kernel with no modules here says nothing of what it has, and
	 * a guest missing virtiofs has no root at all; hull's own has it. */
	if (m->share_auto) {
		free(m->virtiofsd);
		/* Not where the guest's open flags are not the host's
		 * (open_flags), nor on big-endian s390x. */
		m->virtiofsd = !m->emu && !m->s390x && open_flags(guest_arch(m)) == open_flags(host_arch()) &&
		               hull_qemu_virtiofs_room() &&
		               (m->kernel_hull || (load_modules && kernel_has_virtiofs(mbuf))) ?
		               hull_qemu_virtiofsd() : NULL;
	}

	/* Its devices as the host has them now: a board is plugged in, reset
	 * and plugged in again between a plan and a start. */
	for (unsigned i = 0u; i < m->device_count; i++)
		if (m->device[i].remote[0] == '\0' &&
		    hull_hostdev_find(&m->device[i], m->detail, sizeof m->detail) != NULL)
			return fail(error, HULL_ERR_RUNTIME, m->detail);
	if (m->devices_root[0] != '\0' &&
	    hull_root_grant(m->devices_root, m->plan, m->plan_length, m->device, m->device_count,
	                    m->devices_dir, sizeof m->devices_dir, m->detail, sizeof m->detail) != NULL)
		return fail(error, HULL_ERR_RUNTIME, m->detail);
	if (hull_hostdev_claim(m, m->device, m->device_count, m->detail, sizeof m->detail) != NULL)
		return fail(error, HULL_ERR_RUNTIME, m->detail);
	/* VFIO pins every page of the guest's memory for its device's DMA,
	 * which is counted against the user's locked-memory limit: refused,
	 * saying so, rather than left to fail in qemu's log. The soft limit is
	 * raised to the hard where that is enough, as qemu inherits it. */
	for (unsigned i = 0u; i < m->device_count; i++) {
		struct rlimit       locked;
		unsigned long long  wanted = ((unsigned long long)m->memory_mib + 64ull) << 20;

		if (m->device[i].kind != HULL_DEVICE_PCI)
			continue;
		if (getrlimit(RLIMIT_MEMLOCK, &locked) != 0)
			locked.rlim_cur = locked.rlim_max = 0;
		if (locked.rlim_cur != RLIM_INFINITY && locked.rlim_cur < wanted) {
			if (locked.rlim_max == RLIM_INFINITY || locked.rlim_max >= wanted) {
				locked.rlim_cur = wanted;
				setrlimit(RLIMIT_MEMLOCK, &locked);
			} else {
				snprintf(m->detail, sizeof m->detail,
				         "a PCI device by VFIO pins the guest's %lu MiB, and the user may lock "
				         "%llu MiB: memlock in limits.conf, or LimitMEMLOCK for the user's "
				         "manager, raises it", m->memory_mib,
				         (unsigned long long)(locked.rlim_max >> 20));
				return fail(error, HULL_ERR_RUNTIME, m->detail);
			}
		}
		break;
	}
	if (share_modules && m->kernel_hull)
		warn_covered_modules(m, mbuf);
	if ((reason = make_dir(m)) != NULL ||
	    (reason = start_redirects(m)) != NULL ||
	    (reason = start_vhost(m)) != NULL ||
	    (m->block_root && (reason = build_root_image(m)) != NULL) ||
	    (m->sleep && (reason = make_swap(m)) != NULL) ||
	    (reason = ready_flashes(m)) != NULL ||
	    (reason = write_initramfs(m, mbuf, load_modules)) != NULL ||
	    (reason = open_listeners(m)) != NULL) {
		if (reason != m->detail)
			snprintf(m->detail, sizeof m->detail, "%s", reason);
		remove_dir(m);
		return fail(error, HULL_ERR_RUNTIME, m->detail);
	}

	/* What a hibernated machine's resume boots again (relaunch()). */
	snprintf(m->launch_kernel, sizeof m->launch_kernel, "%s", kernel);
	snprintf(m->launch_modules, sizeof m->launch_modules, "%s", mbuf);
	m->launch_share = share_modules;

	/* A context id is the host's to share among every VM: one taken
	 * makes qemu refuse it, and another is tried. */
	for (int attempt = 0; attempt < CID_TRIES && fd < 0; attempt++) {
		uint32_t cid = 0u;

		if (transport(m) == 0) {
			if (attempt > 0)
				break;   /* no context id to collide */
		} else {
			if (getrandom(&cid, sizeof cid, 0) != (ssize_t)sizeof cid)
				cid = (uint32_t)getpid() ^ (uint32_t)time(NULL);
			cid = 3u + cid % 0x7ffffff0u;
		}
		m->done = 0;
		fd = launch(m, kernel, mbuf, share_modules, cid);
		if (fd == -2)
			break;
		m->cid = cid;
		if (fd < 0) {
			kill_qemu(m);
			waitpid(m->qemu, NULL, 0);
			m->done = 1;
			last_line(m, "qemu.log", m->detail, sizeof m->detail);
			if (strstr(m->detail, "guest cid") == NULL &&
			    strstr(m->detail, "Address already in use") == NULL)
				break;
		}
	}
	if (fd < 0) {
		/* qemu said nothing, so it ran: what the guest's console said
		 * last is where its boot stopped. */
		if (m->detail[0] == '\0') {
			char line[400];

			last_line(m, "console.log", line, sizeof line);
			snprintf(m->detail, sizeof m->detail, "the guest agent never answered%s%s",
			         line[0] != '\0' ? "; the console's last line: " : "", line);
		}
		remove_dir(m);
		return fail(error, HULL_ERR_RUNTIME, m->detail);
	}
	if (hull_wire_open(&m->wire, fd, HULL_WIRE_FROM_AGENT) != 0) {
		close(fd);
		kill_qemu(m);
		waitpid(m->qemu, NULL, 0);
		m->done = 1;
		remove_dir(m);
		return fail(error, HULL_ERR_INTERNAL, "out of memory");
	}
	m->connected = 1;
	/* The reader wakes the forwarder when the machine ends, which it
	 * may do as soon as it runs, so `wake` is made before it. */
	if (m->port_count > 0u)
		m->wake = eventfd(0u, EFD_CLOEXEC);

	if (handshake(m) && pthread_create(&m->reader, NULL, read_agent, m) == 0) {
		m->started = 1;
		start_forwarder(m);
		host->on_state(core, m, "running");
		return HULL_OK;
	}
	kill_qemu(m);
	waitpid(m->qemu, NULL, 0);
	m->done = 1;
	hull_wire_close(&m->wire);
	/* Where the agent said nothing, the console says where the guest
	 * stopped, read before its directory goes. */
	if (strcmp(m->detail, "the guest agent did not answer") == 0) {
		char line[400];

		last_line(m, "console.log", line, sizeof line);
		if (line[0] != '\0') {
			size_t at = strlen(m->detail);

			snprintf(m->detail + at, sizeof m->detail - at, "; the console's last line: %s",
			         line);
		}
	}
	remove_dir(m);
	return fail(error, HULL_ERR_RUNTIME, m->detail);
}

/* --- adoption ------------------------------------------------------------ */

/*
 * A kept machine's qemu outlives the core, its parent-death signal not
 * set; a core that comes after takes it back from what persist() gave:
 * qemu's pid, its context id, its directory, the token the agent was
 * started with, passt's pid, the address and the ports. Text, a line
 * each, this engine's own.
 *
 * Taking it back: the pid must still be a qemu whose command line names
 * the directory, checked through a pidfd, which then stands for it, since
 * it is init's child now and not this process's; the agent is dialled
 * and told `resume` with the token, and answers `started` and what the
 * workload wrote meanwhile; the ports are bound again on the address, as
 * the old core's listeners went with it. The directory is kept from the
 * sweep of a dead core's directories, which its name would otherwise
 * fall to.
 */
static hull_status qemu_persist(hull_core *core, hull_machine *m, hull_buf *out,
                                hull_error *error)
{
	size_t n;
	int    wrote;

	(void)core;
	/* The address only where the plan gave one, which it does for ports. */
	wrote = snprintf(m->persisted, sizeof m->persisted,
	                 "pid %ld\ncid %u\npasst %ld\n%s%s%sdir %s\ntoken ", (long)m->qemu, m->cid,
	                 (long)m->passt, m->address_text[0] != '\0' ? "address " : "",
	                 m->address_text, m->address_text[0] != '\0' ? "\n" : "", m->dir);
	if (wrote < 0 || (size_t)wrote >= sizeof m->persisted - 2u * sizeof m->token - 1u -
	                                   (size_t)m->port_count * 24u -
	                                   (size_t)m->device_count * (sizeof m->device[0].host.node + 12u))
		return fail(error, HULL_ERR_INTERNAL, "the state does not fit");
	n = (size_t)wrote;
	for (size_t i = 0u; i < sizeof m->token; i++)
		n += (size_t)snprintf(m->persisted + n, sizeof m->persisted - n, "%02x", m->token[i]);
	n += (size_t)snprintf(m->persisted + n, sizeof m->persisted - n, "\n");
	for (unsigned i = 0u; i < m->port_count; i++)
		n += (size_t)snprintf(m->persisted + n, sizeof m->persisted - n, "port %u %u %d\n",
		                      m->port_host[i], m->port_guest[i], m->port_udp[i]);
	/* Its devices' nodes, which the core that takes it back claims again:
	 * a claim is a core's, and a machine held nothing once a new core had
	 * it, so a second machine was refused by qemu's own error, if at all. */
	for (unsigned i = 0u; i < m->device_count; i++)
		if (m->device[i].host.node[0] != '\0')
			n += (size_t)snprintf(m->persisted + n, sizeof m->persisted - n, "device %d %s\n",
			                      (int)m->device[i].kind, m->device[i].host.node);
	out->data = (const uint8_t *)m->persisted;
	out->len  = n;
	return HULL_OK;
}

/* The persisted text into `m`. A reason, or NULL. */
static const char *read_state(hull_machine *m, hull_buf state)
{
	char  text[9600];
	char *line;
	char *rest;
	int   seen = 0;

	if (state.len == 0u || state.len >= sizeof text || memchr(state.data, '\0', state.len))
		return "the state is not this engine's";
	memcpy(text, state.data, state.len);
	text[state.len] = '\0';
	for (line = strtok_r(text, "\n", &rest); line != NULL; line = strtok_r(NULL, "\n", &rest)) {
		long          number;
		unsigned      a;
		unsigned      b;
		int           c;
		int           d = 0;
		char          hex[2u * sizeof m->token + 1u];

		if (sscanf(line, "pid %ld", &number) == 1 && number > 0) {
			m->qemu = (pid_t)number;
			seen |= 1;
		} else if (sscanf(line, "cid %u", &a) == 1 && (a >= 3u || a == 0u)) {
			m->cid = a;
			seen |= 2;
		} else if (sscanf(line, "passt %ld", &number) == 1) {
			m->passt = number > 0 ? (pid_t)number : 0;
		} else if (strncmp(line, "address ", 8u) == 0 &&
		           inet_pton(AF_INET, line + 8, &m->address) == 1) {
			snprintf(m->address_text, sizeof m->address_text, "%s", line + 8);
			seen |= 4;
		} else if (strncmp(line, "dir /", 5u) == 0 && strlen(line + 4) < sizeof m->dir) {
			snprintf(m->dir, sizeof m->dir, "%s", line + 4);
			seen |= 8;
		} else if (sscanf(line, "token %64s", hex) == 1 && strlen(hex) == 2u * sizeof m->token) {
			for (size_t i = 0u; i < sizeof m->token; i++) {
				unsigned byte;

				if (sscanf(hex + 2u * i, "%2x", &byte) != 1)
					return "the state is not this engine's";
				m->token[i] = (uint8_t)byte;
			}
			seen |= 16;
		} else if (sscanf(line, "device %d %n", &c, &d) == 1 && d > 0 && line[d] == '/' &&
		           c >= 0 && c <= (int)HULL_DEVICE_PCI && m->device_count < HULL_MAX_DEVICES &&
		           strlen(line + d) < sizeof m->device[0].host.node) {
			m->device[m->device_count].kind = (hull_device_kind)c;
			snprintf(m->device[m->device_count].host.node, sizeof m->device[0].host.node, "%s",
			         line + d);
			m->device_count++;
		} else if (sscanf(line, "port %u %u %d", &a, &b, &c) == 3 && m->port_count < MAX_PORTS &&
		           a >= 1u && a <= 65535u && b >= 1u && b <= 65535u) {
			m->port_host[m->port_count]  = a;
			m->port_guest[m->port_count] = b;
			m->port_udp[m->port_count++] = c != 0;
		} else {
			return "the state is not this engine's";
		}
	}
	if (m->port_count > 0u && !(seen & 4))
		return "the state's ports have no address";
	return (seen | 4) == 31 ? NULL : "the state is not this engine's";
}

/* Whether `pid` is a qemu whose command line names `dir`. */
static int qemu_of(pid_t pid, const char *dir)
{
	char    path[64];
	char    line[16384];
	ssize_t n;
	int     fd;
	int     found = 0;

	snprintf(path, sizeof path, "/proc/%ld/cmdline", (long)pid);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	n  = fd >= 0 ? read(fd, line, sizeof line - 1u) : -1;
	if (fd >= 0)
		close(fd);
	if (n <= 0)
		return 0;
	line[n] = '\0';
	if (strncmp(line, "qemu-system-", 12u) != 0)
		return 0;
	for (ssize_t i = 0; i < n && !found; i += (ssize_t)strlen(line + i) + 1)
		found = strstr(line + i, dir) != NULL;
	return found;
}

static hull_status qemu_adopt(hull_core *core, hull_buf state, hull_machine **out,
                              hull_error *error)
{
	static char    detail[512];
	hull_machine  *m;
	hull_msg       msg = { 0 };
	hull_sexpr_doc body;
	const char    *reason;
	int            fd;

	m = calloc(1u, sizeof *m);
	if (m == NULL)
		return fail(error, HULL_ERR_INTERNAL, "out of memory");
	m->core    = core;
	m->wire.fd = -1;
	m->network = -1;
	m->wake    = -1;
	m->pidfd   = -1;
	m->monitor = -1;
	m->monitor_peer = -1;
	m->agent_listen = -1;
	m->keep    = 1;
	for (unsigned i = 0u; i < MAX_PORTS; i++)
		m->listeners[i] = -1;
	for (unsigned i = 0u; i < MAX_SEGMENTS; i++)
		m->segment_fd[i] = -1;
	for (unsigned i = 0u; i < MAX_LINES; i++)
		m->line_fd[i] = -1;
	pthread_mutex_init(&m->lock, NULL);
	pthread_mutex_init(&m->send_lock, NULL);
	pthread_cond_init(&m->done_cond, NULL);
	pthread_cond_init(&m->quiet, NULL);
	pthread_cond_init(&m->guest_cond, NULL);
	pthread_cond_init(&m->work_changed, NULL);
	pthread_cond_init(&m->power_changed, NULL);
	pthread_mutex_init(&m->monitor_lock, NULL);
	if ((reason = read_state(m, state)) != NULL) {
		m->dir[0] = '\0';
		release(m);
		return fail(error, HULL_ERR_UNSUPPORTED, reason);
	}
	/* The pidfd first, then the check, so that the pid it stands for is
	 * the one checked. */
	m->pidfd = (int)syscall(SYS_pidfd_open, m->qemu, 0u);
	if (m->pidfd < 0 || !qemu_of(m->qemu, m->dir)) {
		m->dir[0] = '\0';
		release(m);
		return fail(error, HULL_ERR_GONE, "its qemu is gone");
	}
	m->adopted = 1;
	mark_adopted_dir(m->dir, 1);
	/* Its screen's link, the starting core's, so that this one, which
	 * ends the machine, removes it. */
	hull_display_adopt(display_monitor(m), m->address_text, m->display_link,
	                   sizeof m->display_link);
	/* And its devices, as its start claimed them; one claimed since by a
	 * machine of this core's leaves the machine to the device's kernel
	 * driver, which a qemu holding it already answers. */
	if (m->device_count > 0u &&
	    hull_hostdev_claim(m, m->device, m->device_count, detail, sizeof detail) != NULL)
		host->log(core, 4, detail);
	fd = dial(m, m->cid);
	if (fd >= 0 && hull_wire_open(&m->wire, fd, HULL_WIRE_FROM_AGENT) != 0) {
		close(fd);
		fd = -1;
	}
	reason = "the guest agent did not answer";
	if (fd >= 0) {
		m->connected = 1;
		hull_msg_raw(&msg, "(5:hello(2:ch1:0)(8:features)(5:proto1:1))");
		send_msg(m, &msg);
		if (expect(m, "hello")) {
			hull_msg_raw(&msg, "(6:resume(2:ch1:0)(5:token");
			hull_msg_atom(&msg, m->token, sizeof m->token);
			hull_msg_raw(&msg, "))");
			send_msg(m, &msg);
			reason = expect(m, "started") ? NULL : "the guest agent would not resume";
		}
	}
	if (reason == NULL && m->port_count > 0u) {
		m->wake = eventfd(0u, EFD_CLOEXEC);
		reason = open_listeners(m);
	}
	if (reason == NULL && pthread_create(&m->reader, NULL, read_agent, m) != 0)
		reason = "the reader thread could not start";
	if (reason != NULL) {
		/* The machine is left as it is, for another core to try: it is
		 * not this one's to stop. */
		snprintf(detail, sizeof detail, "%s", reason);
		hull_wire_close(&m->wire);
		close_listeners(m);
		mark_adopted_dir(m->dir, 0);
		m->dir[0] = '\0';
		release(m);
		return fail(error, HULL_ERR_RUNTIME, detail);
	}
	(void)body;
	m->started = 1;
	if (m->port_count > 0u && m->wake >= 0 &&
	    pthread_create(&m->forwarder, NULL, forward_ports, m) == 0)
		m->forwarding = 1;
	else if (m->port_count > 0u)
		host->log(core, 3, "the machine's ports cannot be forwarded");
	*out = m;
	host->on_state(core, m, "running");
	return HULL_OK;
}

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

/* The agent signals the workload, waits `timeout_ms` and kills it, and
 * powers off; qemu is killed if that is not done in five seconds more. */
static hull_status qemu_stop(hull_core *core, hull_machine *m, int timeout_ms, hull_error *error)
{
	hull_msg msg = { 0 };

	(void)error;
	if (!m->started || wait_done(m, 0))
		return HULL_OK;
	host->on_state(core, m, "stopping");
	/* A machine that wakes: its guest's power-off is now its end, and
	 * one that is off already ends at once (power_cycle). */
	if (m->wake_lan || m->wake_rtc) {
		int off;

		pthread_mutex_lock(&m->lock);
		m->halting = 1;
		off = m->off;
		pthread_cond_broadcast(&m->power_changed);
		pthread_mutex_unlock(&m->lock);
		if (off) {
			wait_done(m, 60000);
			return HULL_OK;
		}
	}
	/* Still booting, a virtualbox machine has no agent to tell. */
	if (m->hosted && !m->ready) {
		kill_qemu(m);
		wait_done(m, 60000);
		return HULL_OK;
	}
	hull_msg_raw(&msg, "(4:stop(2:ch1:0)(10:timeout_ms");
	hull_msg_number(&msg, timeout_ms);
	hull_msg_raw(&msg, "))");
	send_msg(m, &msg);
	if (!wait_done(m, timeout_ms + 5000)) {
		/* The agent did not stop it: on hull's kernel the power button is
		 * pressed, and the guest's kernel powers off orderly, or forced,
		 * its filesystems written out and frozen, within 10 s -- where a
		 * kill would be a power cut in whatever it was writing. */
		char line[4096];

		if (m->kernel_hull && m->monitor >= 0 &&
		    monitor_say(m, "{\"execute\":\"system_powerdown\"}\n", line, sizeof line) == 1) {
			host->log(core, 4, "a machine's agent did not stop it in time: its power button is pressed");
			if (wait_done(m, 20000)) {
				host->log(core, 6, "a machine powered off on its power button");
				return HULL_OK;
			}
			host->log(core, 3, "a machine did not power off on its power button in 20 s: qemu is killed");
		}
		kill_qemu(m);
		wait_done(m, 60000);
	}
	return HULL_OK;
}

static hull_status qemu_destroy(hull_core *core, hull_machine *m, hull_error *error)
{
	if (m->input != NULL)
		qemu_stream_close(core, m->input, error);
	if (m->started) {
		qemu_stop(core, m, 0, error);
		pthread_join(m->reader, NULL);
		/* The reader has woken the forwarder, and every connection's
		 * stream is lost: each ends, and none starts after. */
		if (m->forwarding)
			pthread_join(m->forwarder, NULL);
		pthread_mutex_lock(&m->lock);
		while (m->connections > 0u)
			pthread_cond_wait(&m->quiet, &m->lock);
		pthread_mutex_unlock(&m->lock);
		hull_wire_close(&m->wire);
	}
	/* The work directories overlayfs left, which the user could not
	 * remove: its namespace, and so its mounts, are gone with it. */
	hull_stack_unwork(m->upper_work);
	for (unsigned i = 0u; i < m->volume_count; i++)
		hull_stack_unwork(m->volume_stack[i].upper_work);
	{
		static char why[600];
		char        dir[sizeof m->dir];
		char        left[400];

		snprintf(dir, sizeof dir, "%s", m->dir);
		remove_dir(m);
		release(m);
		/* A file nobody removes by name is a machine's leavings on the
		 * host, as a flash's state once was. */
		if (hull_access_left(dir, left, sizeof left)) {
			snprintf(why, sizeof why, "left behind: %s", left);
			return fail(error, HULL_ERR_RUNTIME, why);
		}
	}
	return HULL_OK;
}

static const struct {
	int         number;
	const char *name;
} signal_names[] = {
	{ SIGHUP, "SIGHUP" }, { SIGINT, "SIGINT" }, { SIGQUIT, "SIGQUIT" }, { SIGTERM, "SIGTERM" },
	{ SIGUSR1, "SIGUSR1" }, { SIGUSR2, "SIGUSR2" }, { SIGKILL, "SIGKILL" },
};

/* A signal for the workload, which the agent sends it (B.3, channel 0). */
static hull_status qemu_signal(hull_core *core, hull_machine *m, hull_stream *stream, int signum,
                               hull_error *error)
{
	hull_msg msg = { 0 };

	(void)core;
	/* KILL to a machine whose agent cannot hear it -- still booting,
	 * or its guest hung -- is the plug pulled: qemu's, as a PC's goes to
	 * its emulator. It had been dropped, or refused as not running,
	 * while hull-gui's Power Off said done. */
	if (stream == NULL && signum == SIGKILL && !wait_done(m, 0)) {
		int heard;

		pthread_mutex_lock(&m->send_lock);
		heard = m->started && m->connected;
		pthread_mutex_unlock(&m->send_lock);
		if (!heard) {
			int has;

			pthread_mutex_lock(&m->lock);
			has = m->adopted || m->qemu > 0;
			pthread_mutex_unlock(&m->lock);
			if (has) {
				kill_qemu(m);
				return HULL_OK;
			}
		}
	}
	if (!m->started || wait_done(m, 0))
		return fail(error, HULL_ERR_GONE, "the machine is not running");
	for (unsigned i = 0u; i < sizeof signal_names / sizeof signal_names[0]; i++) {
		if (signal_names[i].number == signum) {
			hull_msg_raw(&msg, "(6:signal");
			hull_msg_channel(&msg, stream != NULL ? stream->ch : 0u);
			hull_msg_raw(&msg, "(6:signal");
			hull_msg_text(&msg, signal_names[i].name);
			hull_msg_raw(&msg, "))");
			send_msg(m, &msg);
			return HULL_OK;
		}
	}
	return fail(error, HULL_ERR_UNSUPPORTED, "not a signal the agent forwards");
}

/* --- exec --------------------------------------------------------------- */

static void send_credit(hull_machine *m, uint32_t ch, size_t bytes)
{
	hull_msg msg = { 0 };

	hull_msg_raw(&msg, "(6:credit(5:bytes");
	hull_msg_number(&msg, (long long)bytes);
	hull_msg_raw(&msg, ")");
	hull_msg_channel(&msg, ch);
	hull_msg_raw(&msg, ")");
	send_msg(m, &msg);
}

/* Have the agent end the stream's command, or its connection. */
static void kill_stream(hull_machine *m, hull_stream *st)
{
	hull_msg msg = { 0 };

	hull_msg_raw(&msg, "(6:signal");
	hull_msg_channel(&msg, st->ch);
	hull_msg_raw(&msg, "(6:signal7:SIGKILL))");
	send_msg(m, &msg);
}

/* All of `length` to a connection's socket; 0 if it will not take it. */
static int send_all(int fd, const uint8_t *bytes, size_t length)
{
	while (length > 0u) {
		ssize_t n = send(fd, bytes, length, MSG_NOSIGNAL);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return 0;
		bytes += n;
		length -= (size_t)n;
	}
	return 1;
}

/* The stream's own thread: its output to on_data, or to a connection's
 * socket, credit back to the agent once each piece has gone, then its
 * exit, once. A connection's end shuts its socket, which ends its pump. */
static void *deliver(void *arg)
{
	hull_stream  *st = arg;
	hull_machine *m  = st->machine;

	for (;;) {
		piece *p;

		pthread_mutex_lock(&m->lock);
		while (st->head == NULL && !st->exited && !st->lost)
			pthread_cond_wait(&st->changed, &m->lock);
		p = st->head;
		if (p != NULL) {
			st->head = p->next;
			if (st->head == NULL)
				st->tail = NULL;
		}
		pthread_mutex_unlock(&m->lock);
		if (p == NULL)
			break;
		if (!st->forwarded) {
			host->on_data(st->core, st, p->fd, p->bytes, p->length);
		} else if (!st->broken && !send_all(st->sink, p->bytes, p->length)) {
			/* The client has gone: the connection ends, and what
			 * the machine still sends is taken and dropped. */
			st->broken = 1;
			kill_stream(m, st);
		}
		send_credit(m, st->ch, p->length);
		free(p);
	}
	if (st->forwarded) {
		shutdown(st->sink, SHUT_RDWR);
		pthread_mutex_lock(&m->lock);
		st->handed = 1;
		pthread_cond_broadcast(&m->quiet);
		pthread_mutex_unlock(&m->lock);
		return NULL;
	}
	if (st->exited && st->signal != 0)
		host->on_exit(st->core, m, st, -1, st->signal);
	else if (st->exited)
		host->on_exit(st->core, m, st, st->code, 0);
	else if (st->answered)
		host->on_exit(st->core, m, st, -1, SIGKILL);
	return NULL;
}

static void free_stream(hull_stream *st)
{
	while (st->head != NULL) {
		piece *next = st->head->next;

		free(st->head);
		st->head = next;
	}
	pthread_cond_destroy(&st->changed);
	free(st);
}

/* A stream on a channel of the machine's own, or NULL with `why` set. */
static hull_stream *new_stream(hull_machine *m, hull_core *core, hull_status *why)
{
	hull_stream *st = calloc(1u, sizeof *st);
	unsigned     slot = MAX_STREAMS;

	*why = HULL_ERR_INTERNAL;
	if (st == NULL)
		return NULL;
	st->machine = m;
	st->core    = core;
	pthread_cond_init(&st->changed, NULL);
	pthread_mutex_lock(&m->lock);
	for (unsigned i = 0u; i < MAX_STREAMS && slot == MAX_STREAMS; i++)
		if (m->streams[i] == NULL)
			slot = i;
	if (slot < MAX_STREAMS) {
		st->ch = ++m->next_ch;
		m->streams[slot] = st;
	}
	pthread_mutex_unlock(&m->lock);
	if (slot == MAX_STREAMS) {
		*why = HULL_ERR_BUSY;
		free_stream(st);
		return NULL;
	}
	return st;
}

/* The workload's stdin, on channel 0: there from before the agent is, as
 * its first credit comes with the workload's start. */
static hull_stream *input_stream(hull_machine *m, hull_core *core)
{
	hull_status  why;
	hull_stream *st = new_stream(m, core, &why);

	if (st != NULL) {
		pthread_mutex_lock(&m->lock);
		st->ch = 0u;
		st->answered = 1;
		pthread_mutex_unlock(&m->lock);
	}
	return st;
}

static void drop_stream(hull_machine *m, hull_stream *st)
{
	pthread_mutex_lock(&m->lock);
	for (unsigned i = 0u; i < MAX_STREAMS; i++)
		if (m->streams[i] == st)
			m->streams[i] = NULL;
	pthread_cond_broadcast(&m->quiet);
	pthread_mutex_unlock(&m->lock);
}

/* `started`, within ten seconds; else the agent's reason, or that it did
 * not answer, into `reason`. */
static int answered(hull_machine *m, hull_stream *st, char *reason, size_t cap)
{
	struct timespec deadline;
	int             ok;

	clock_gettime(CLOCK_REALTIME, &deadline);
	deadline.tv_sec += 10;
	pthread_mutex_lock(&m->lock);
	while (!st->answered && !st->lost &&
	       pthread_cond_timedwait(&st->changed, &m->lock, &deadline) == 0)
		;
	ok = st->answered && st->refusal[0] == '\0';
	if (!ok)
		snprintf(reason, cap, "%s",
		         st->refusal[0] != '\0' ? st->refusal : "the agent did not answer");
	pthread_mutex_unlock(&m->lock);
	return ok;
}

/* The core's request, `(exec (argv ...) (ch n) (machine id) (tty ...))`,
 * as the agent's: the argv, or (tree true), a channel of this machine's,
 * the terminal. */
static hull_status qemu_exec(hull_core *core, hull_machine *m, hull_buf spec, hull_stream **out,
                             hull_error *error)
{
	hull_sexpr_doc  doc;
	hull_sexpr_form message;
	hull_sexpr_form argv;
	hull_stream    *st;
	hull_msg        msg = { 0 };
	hull_status     why;
	int             cols = 0;
	int             rows = 0;

	if (!m->started || wait_done(m, 0))
		return fail(error, HULL_ERR_GONE, "the machine is not running");
	if (m->hosted && !m->ready)
		return fail(error, HULL_ERR_BUSY, "the machine is still booting");
	/* The command's words, or (tree true), each passed on as it is. */
	if (hull_sexpr_open(&doc, spec.data, spec.len, HULL_SEXPR_CANONICAL, NULL) != HULL_SEXPR_OK ||
	    !hull_sexpr_first(&doc, &message) ||
	    (!hull_access_find(&doc, &message, "argv", &argv) &&
	     !hull_access_find(&doc, &message, "tree", &argv)))
		return fail(error, HULL_ERR_UNSUPPORTED, "an exec names a command");
	if ((st = new_stream(m, core, &why)) == NULL)
		return fail(error, why, why == HULL_ERR_BUSY ?
		            "the machine runs as many commands as it can" : "out of memory");
	st->tty = hull_access_terminal(&doc, &message, &cols, &rows);

	hull_msg_raw(&msg, "(4:exec");
	hull_msg_bytes(&msg, doc.data + argv.offset, argv.extent);
	hull_msg_channel(&msg, st->ch);
	if (st->tty) {
		hull_msg_raw(&msg, "(3:tty(4:cols");
		hull_msg_number(&msg, cols);
		hull_msg_raw(&msg, ")(4:rows");
		hull_msg_number(&msg, rows);
		hull_msg_raw(&msg, ")))");
	} else {
		hull_msg_raw(&msg, "(3:tty5:false))");
	}
	send_msg(m, &msg);

	if (!answered(m, st, m->detail, sizeof m->detail)) {
		drop_stream(m, st);
		free_stream(st);
		return fail(error, HULL_ERR_RUNTIME, m->detail);
	}
	if (pthread_create(&st->deliverer, NULL, deliver, st) != 0) {
		/* Nothing will deliver it: the command is ended, unseen. */
		drop_stream(m, st);
		kill_stream(m, st);
		free_stream(st);
		return fail(error, HULL_ERR_INTERNAL, "the stream's thread could not start");
	}
	*out = st;
	return HULL_OK;
}

/* One of the machine's ports, declared or not, as a stream: the agent's
 * connect, as a forwarded port's connection is, but with its bytes for
 * on_data rather than a socket of the engine's. */
static hull_status qemu_dial(hull_core *core, hull_machine *m, uint16_t port, hull_stream **out,
                             hull_error *error)
{
	hull_stream *st;
	hull_msg     msg = { 0 };
	hull_status  why;
	char         reason[300];

	if (!m->started || wait_done(m, 0))
		return fail(error, HULL_ERR_GONE, "the machine is not running");
	if ((st = new_stream(m, core, &why)) == NULL)
		return fail(error, why, why == HULL_ERR_BUSY ?
		            "the machine runs as many commands as it can" : "out of memory");
	hull_msg_raw(&msg, "(7:connect");
	hull_msg_channel(&msg, st->ch);
	hull_msg_raw(&msg, "(4:port");
	hull_msg_number(&msg, (long long)port);
	hull_msg_raw(&msg, "))");
	send_msg(m, &msg);
	if (!answered(m, st, reason, sizeof reason)) {
		drop_stream(m, st);
		free_stream(st);
		snprintf(m->detail, sizeof m->detail, "port %u: %s", (unsigned)port, reason);
		return fail(error, HULL_ERR_RUNTIME, m->detail);
	}
	if (pthread_create(&st->deliverer, NULL, deliver, st) != 0) {
		drop_stream(m, st);
		kill_stream(m, st);
		free_stream(st);
		return fail(error, HULL_ERR_INTERNAL, "the stream's thread could not start");
	}
	*out = st;
	return HULL_OK;
}

/* stdin, written whole however long the command takes, on the agent's
 * credit; stream_eof() from another thread ends the wait. */
static hull_status qemu_stream_write(hull_core *core, hull_stream *st, const uint8_t *data,
                                     size_t length, hull_error *error)
{
	hull_machine *m = st->machine;

	(void)core;
	while (length > 0u) {
		hull_msg msg = { 0 };
		size_t   n;

		pthread_mutex_lock(&m->lock);
		while (st->credit == 0u && !st->ending && !st->input_closed && !st->lost &&
		       !st->exited)
			pthread_cond_wait(&st->changed, &m->lock);
		if (st->ending || st->input_closed || st->lost || st->exited) {
			pthread_mutex_unlock(&m->lock);
			return fail(error, HULL_ERR_GONE, "the command's input has closed");
		}
		n = length < st->credit ? length : st->credit;
		st->credit -= n;
		pthread_mutex_unlock(&m->lock);
		hull_msg_raw(&msg, "(4:data(3:buf");
		hull_msg_atom(&msg, data, n);
		hull_msg_raw(&msg, ")");
		hull_msg_channel(&msg, st->ch);
		hull_msg_raw(&msg, "(2:fd1:0))");
		send_msg(m, &msg);
		data += n;
		length -= n;
	}
	return HULL_OK;
}

static hull_status qemu_stream_eof(hull_core *core, hull_stream *st, hull_error *error)
{
	hull_machine *m = st->machine;
	hull_msg      msg = { 0 };
	int           first;

	(void)core;
	(void)error;
	pthread_mutex_lock(&m->lock);
	first = !st->ending;
	st->ending = 1;
	pthread_cond_broadcast(&st->changed);
	pthread_mutex_unlock(&m->lock);
	if (first) {
		hull_msg_raw(&msg, "(3:eof");
		hull_msg_channel(&msg, st->ch);
		hull_msg_raw(&msg, ")");
		send_msg(m, &msg);
	}
	return HULL_OK;
}

static hull_status qemu_workload_input(hull_core *core, hull_machine *m, hull_stream **out,
                                       hull_error *error)
{
	(void)core;
	if (m->input == NULL)
		return fail(error, HULL_ERR_UNSUPPORTED, "the machine has no (stdin true)");
	*out = m->input;
	return HULL_OK;
}

static hull_status qemu_resize(hull_core *core, hull_stream *st, int rows, int cols,
                               hull_error *error)
{
	hull_msg msg = { 0 };

	(void)core;
	if (st == NULL)
		return fail(error, HULL_ERR_UNSUPPORTED, "a machine's workload has no terminal");
	if (!st->tty)
		return fail(error, HULL_ERR_UNSUPPORTED, "the command has no terminal");
	hull_msg_raw(&msg, "(5:winch");
	hull_msg_channel(&msg, st->ch);
	hull_msg_raw(&msg, "(4:cols");
	hull_msg_number(&msg, cols);
	hull_msg_raw(&msg, ")(4:rows");
	hull_msg_number(&msg, rows);
	hull_msg_raw(&msg, "))");
	send_msg(st->machine, &msg);
	return HULL_OK;
}

/* Ends the command, if it has not ended, and frees the stream; its exit
 * has been reported by then. */
static hull_status qemu_stream_close(hull_core *core, hull_stream *st, hull_error *error)
{
	hull_machine *m = st->machine;
	int           over;

	qemu_stream_eof(core, st, error);
	if (st->ch == 0u) {
		/* The workload's stdin: ended, and the workload goes on. */
		pthread_mutex_lock(&m->lock);
		m->input = NULL;
		pthread_mutex_unlock(&m->lock);
		drop_stream(m, st);
		free_stream(st);
		return HULL_OK;
	}
	pthread_mutex_lock(&m->lock);
	over = st->exited || st->lost;
	pthread_mutex_unlock(&m->lock);
	if (!over) {
		struct timespec deadline;

		kill_stream(m, st);
		/* Its end is the agent's to say, within ten seconds; one that
		 * does not say it is let go of as lost, as a machine gone lets
		 * go of every stream, so that its deliverer ends. Waited for
		 * without a bound, a kill the agent never answered held the
		 * core here for good -- deaf to SIGTERM, its vm and passt left
		 * behind -- measured on a host at load 80. */
		clock_gettime(CLOCK_REALTIME, &deadline);
		deadline.tv_sec += 10;
		pthread_mutex_lock(&m->lock);
		while (!st->exited && !st->lost &&
		       pthread_cond_timedwait(&st->changed, &m->lock, &deadline) == 0)
			;
		if (!st->exited && !st->lost) {
			st->lost = 1;
			if (st->forwarded)
				shutdown(st->sink, SHUT_RDWR);
			pthread_cond_broadcast(&st->changed);
		}
		pthread_mutex_unlock(&m->lock);
	}
	pthread_join(st->deliverer, NULL);
	drop_stream(m, st);
	free_stream(st);
	return HULL_OK;
}

/* --- ports --------------------------------------------------------------- */

typedef struct connection {
	hull_machine *machine;
	int           socket;
	unsigned      port;      /* the guest's */
} connection;

/* One connection to a port: a channel of the agent's, `connect`ed to the
 * guest's port. The client's bytes go in on the agent's credit, as an
 * exec's stdin does, and the machine's come back through deliver(). The
 * client's end of writing is the agent's eof, so a client may half-close;
 * a client that goes, or that resets, ends the connection. */
/* passt's figures, if `m->passt` is still a passt: it is not the
 * engine's child, so its pid may have been freed and taken by another
 * process once it has gone. */
static void add_passt(const hull_machine *m, hull_usage *usage)
{
	char  path[64];
	char  name[32] = "";
	FILE *f;

	if (m->passt <= 0)
		return;
	snprintf(path, sizeof path, "/proc/%ld/comm", (long)m->passt);
	if ((f = fopen(path, "re")) == NULL)
		return;
	if (fgets(name, sizeof name, f) != NULL && strncmp(name, "passt", 5u) == 0)
		hull_usage_add(m->passt, usage);
	fclose(f);
}

/* The virtiofsd of a machine, qemu's children: where its file work is done,
 * none of it in qemu's own figures as 9p's is. Under the lock, as qemu's are. */
static void add_virtiofsd(const hull_machine *m, hull_usage *usage)
{
	char  path[96];
	FILE *children;
	long  child;

	if (m->virtiofsd == NULL)
		return;
	snprintf(path, sizeof path, "/proc/%ld/task/%ld/children", (long)m->qemu, (long)m->qemu);
	if ((children = fopen(path, "re")) == NULL)
		return;
	while (fscanf(children, "%ld", &child) == 1) {
		char  name[32] = "";
		FILE *comm;

		snprintf(path, sizeof path, "/proc/%ld/comm", child);
		if ((comm = fopen(path, "re")) == NULL)
			continue;
		if (fgets(name, sizeof name, comm) != NULL && strcmp(name, "virtiofsd\n") == 0)
			hull_usage_add((pid_t)child, usage);
		fclose(comm);
	}
	fclose(children);
}

/* What the host spends on the machine: qemu, which holds the guest's
 * memory and runs its CPUs, its virtiofsd and its passt. Read under the
 * lock, so that qemu's pid is still qemu's. */
static hull_status qemu_stats(hull_core *core, hull_machine *m, hull_buf *out, hull_error *error)
{
	hull_usage usage = { 0 };
	int        read_all;

	(void)core;
	pthread_mutex_lock(&m->lock);
	read_all = m->started && !m->done && hull_usage_add(m->qemu, &usage);
	if (read_all)
		add_virtiofsd(m, &usage);
	pthread_mutex_unlock(&m->lock);
	if (!read_all)
		return fail(error, HULL_ERR_GONE, "the machine is not running");
	add_passt(m, &usage);
	out->data = m->stats;
	out->len = hull_usage_encode(&usage, m->stats, sizeof m->stats);
	return out->len == 0u ? fail(error, HULL_ERR_INTERNAL, "stats do not fit") : HULL_OK;
}

/* The guest's own view, asked of the agent by B.3's (sub (what stats)) on a
 * channel of this request's own, and awaited, 5 s at most. The reply's cpu,
 * io and mem become the engine's (stats ...) the core relays, the same as
 * the host view's but measured inside. One request at a time holds the one
 * guest_ch; read_agent captures the reply and wakes the wait. */
static hull_status qemu_guest_stats(hull_core *core, hull_machine *m, hull_buf *out,
                                    hull_error *error)
{
	hull_msg        msg = { 0 };
	struct timespec deadline;
	uint32_t        ch;
	int             got;

	(void)core;
	pthread_mutex_lock(&m->lock);
	if (!m->started || m->done || !m->connected) {
		pthread_mutex_unlock(&m->lock);
		return fail(error, HULL_ERR_GONE, "the machine is not running");
	}
	ch = ++m->next_ch;
	m->guest_ch = ch;
	m->guest_ready = 0;
	pthread_mutex_unlock(&m->lock);

	hull_msg_raw(&msg, "(3:sub");
	hull_msg_channel(&msg, ch);
	hull_msg_raw(&msg, "(4:what5:stats))");
	pthread_mutex_lock(&m->send_lock);
	if (m->connected && hull_wire_send(m->wire.fd, &msg) != 0)
		m->connected = 0;
	pthread_mutex_unlock(&m->send_lock);
	hull_msg_free(&msg);

	clock_gettime(CLOCK_REALTIME, &deadline);
	deadline.tv_sec += 5;
	pthread_mutex_lock(&m->lock);
	while (!m->guest_ready)
		if (pthread_cond_timedwait(&m->guest_cond, &m->lock, &deadline) == ETIMEDOUT)
			break;
	got = m->guest_ready;
	m->guest_ch = 0u;
	if (got) {
		out->data = m->stats;
		out->len = hull_usage_encode(&m->guest_usage, m->stats, sizeof m->stats);
	}
	pthread_mutex_unlock(&m->lock);
	if (!got)
		return fail(error, HULL_ERR_GONE, "the guest did not answer with its stats");
	return out->len == 0u ? fail(error, HULL_ERR_INTERNAL, "guest stats do not fit") : HULL_OK;
}

static void *forward_one(void *arg)
{
	connection   *k = arg;
	hull_machine *m = k->machine;
	hull_stream  *st;
	hull_status   why;
	hull_msg      msg = { 0 };
	char          reason[300];

	if ((st = new_stream(m, NULL, &why)) == NULL) {
		host->log(m->core, 2, "a connection to a port finds the machine out of channels");
		goto out;
	}
	st->forwarded = 1;
	st->sink      = k->socket;
	hull_msg_raw(&msg, "(7:connect");
	hull_msg_channel(&msg, st->ch);
	hull_msg_raw(&msg, "(4:port");
	hull_msg_number(&msg, (long long)k->port);
	hull_msg_raw(&msg, "))");
	send_msg(m, &msg);
	if (!answered(m, st, reason, sizeof reason)) {
		char line[400];

		snprintf(line, sizeof line, "a connection to port %u: %s", k->port, reason);
		host->log(m->core, 1, line);
		drop_stream(m, st);
		free_stream(st);
		goto out;
	}
	if (pthread_create(&st->deliverer, NULL, deliver, st) != 0) {
		drop_stream(m, st);
		kill_stream(m, st);
		free_stream(st);
		goto out;
	}
	for (;;) {
		uint8_t buffer[16384];
		ssize_t n = recv(k->socket, buffer, sizeof buffer, 0);

		if (n < 0 && errno == EINTR)
			continue;
		if (n > 0 && qemu_stream_write(NULL, st, buffer, (size_t)n, NULL) == HULL_OK)
			continue;
		if (n == 0)
			qemu_stream_eof(NULL, st, NULL);
		else
			kill_stream(m, st);
		break;
	}
	pthread_join(st->deliverer, NULL);
	drop_stream(m, st);
	free_stream(st);
out:
	close(k->socket);
	pthread_mutex_lock(&m->lock);
	m->connections--;
	pthread_cond_broadcast(&m->quiet);
	pthread_mutex_unlock(&m->lock);
	free(k);
	return NULL;
}

/* A client's datagram to a udp port: on its flow, a channel of the
 * agent's opened for its address, or on a new one. Sent without credit,
 * and dropped, as udp is, where the machine has no channel left. */
static void forward_datagram(hull_machine *m, unsigned port)
{
	uint8_t            datagram[65536];   /* forwarders, one a machine, run at once */
	struct sockaddr_in from;
	socklen_t          length = sizeof from;
	ssize_t            n = recvfrom(m->listeners[port], datagram, sizeof datagram, MSG_DONTWAIT,
	                                (struct sockaddr *)&from, &length);
	hull_stream       *st = NULL;
	hull_msg           msg = { 0 };
	struct timespec    now;
	hull_status        why;

	if (n < 0 || length != sizeof from || from.sin_family != AF_INET)
		return;
	clock_gettime(CLOCK_MONOTONIC, &now);
	pthread_mutex_lock(&m->lock);
	for (unsigned i = 0u; i < MAX_STREAMS && st == NULL; i++)
		if (m->streams[i] != NULL && m->streams[i]->datagram && !m->streams[i]->lost &&
		    m->streams[i]->listener == m->listeners[port] &&
		    m->streams[i]->peer.sin_port == from.sin_port &&
		    m->streams[i]->peer.sin_addr.s_addr == from.sin_addr.s_addr)
			st = m->streams[i];
	if (st != NULL)
		st->last = now.tv_sec;
	pthread_mutex_unlock(&m->lock);
	if (st == NULL) {
		if ((st = new_stream(m, NULL, &why)) == NULL) {
			host->log(m->core, 2, "a datagram to a port finds the machine out of channels");
			return;
		}
		pthread_mutex_lock(&m->lock);
		st->datagram = 1;
		st->listener = m->listeners[port];
		st->peer     = from;
		st->last     = now.tv_sec;
		pthread_mutex_unlock(&m->lock);
		hull_msg_raw(&msg, "(7:connect");
		hull_msg_channel(&msg, st->ch);
		hull_msg_raw(&msg, "(4:port");
		hull_msg_number(&msg, (long long)m->port_guest[port]);
		hull_msg_raw(&msg, ")(5:proto3:udp))");
		send_msg(m, &msg);
		msg = (hull_msg){ 0 };
	}
	hull_msg_raw(&msg, "(4:data(3:buf");
	hull_msg_atom(&msg, datagram, (size_t)n);
	hull_msg_raw(&msg, ")");
	hull_msg_channel(&msg, st->ch);
	hull_msg_raw(&msg, "(2:fd1:0))");
	send_msg(m, &msg);
}

/* The flows that have ended, been refused, or gone FLOW_IDLE seconds
 * unused, or every flow once the machine has ended: dropped, and the
 * agent told to close those it holds. Whether any is left. */
static int sweep_flows(hull_machine *m, int all)
{
	hull_stream    *ended[MAX_STREAMS];
	unsigned        count = 0u;
	int             left = 0;
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	pthread_mutex_lock(&m->lock);
	for (unsigned i = 0u; i < MAX_STREAMS; i++) {
		hull_stream *st = m->streams[i];

		if (st == NULL || !st->datagram)
			continue;
		if (all || st->lost || st->exited || now.tv_sec - st->last >= FLOW_IDLE) {
			ended[count++] = st;
			m->streams[i] = NULL;
		} else {
			left = 1;
		}
	}
	pthread_mutex_unlock(&m->lock);
	for (unsigned i = 0u; i < count; i++) {
		if (!ended[i]->lost && !ended[i]->exited)
			kill_stream(m, ended[i]);
		free_stream(ended[i]);
	}
	return left;
}

/* The machine's forwarder: each connection to a listener gets a thread of
 * its own, and each datagram goes on its client's flow, until the machine
 * ends and the reader wakes it. Flows are swept each second there are
 * any. */
static void *forward_ports(void *arg)
{
	hull_machine *m = arg;
	int           flows = 0;

	for (;;) {
		struct pollfd fds[1u + MAX_PORTS];

		fds[0] = (struct pollfd){ m->wake, POLLIN, 0 };
		for (unsigned i = 0u; i < m->port_count; i++)
			fds[1u + i] = (struct pollfd){ m->listeners[i], POLLIN, 0 };
		if (poll(fds, 1u + m->port_count, flows ? 1000 : -1) < 0 && errno != EINTR)
			break;
		if (fds[0].revents != 0)
			break;
		for (unsigned i = 0u; i < m->port_count; i++) {
			connection    *k;
			pthread_t      thread;
			pthread_attr_t detached;
			int            fd;

			if (fds[1u + i].revents != 0 && m->port_udp[i]) {
				forward_datagram(m, i);
				continue;
			}
			if (fds[1u + i].revents == 0 ||
			    (fd = accept4(m->listeners[i], NULL, NULL, SOCK_CLOEXEC)) < 0)
				continue;
			if ((k = malloc(sizeof *k)) == NULL) {
				close(fd);
				continue;
			}
			k->machine = m;
			k->socket  = fd;
			k->port    = m->port_guest[i];
			pthread_mutex_lock(&m->lock);
			m->connections++;
			pthread_mutex_unlock(&m->lock);
			pthread_attr_init(&detached);
			pthread_attr_setdetachstate(&detached, PTHREAD_CREATE_DETACHED);
			if (pthread_create(&thread, &detached, forward_one, k) != 0) {
				close(fd);
				free(k);
				pthread_mutex_lock(&m->lock);
				m->connections--;
				pthread_cond_broadcast(&m->quiet);
				pthread_mutex_unlock(&m->lock);
			}
			pthread_attr_destroy(&detached);
		}
		flows = sweep_flows(m, 0);
	}
	sweep_flows(m, 1);
	return NULL;
}

/* The guest stopped whole, qemu with it, or let go on: qemu is stopped
 * as a process, every vCPU and device with it, so the guest sees nothing
 * but its clock having jumped, and its network stops answering. */
static hull_status qemu_pause(hull_core *core, hull_machine *m, int paused, hull_error *error)
{
	int gone;

	(void)core;
	pthread_mutex_lock(&m->lock);
	gone = !m->started || m->done || m->qemu <= 0 || kill(m->qemu, paused ? SIGSTOP : SIGCONT) != 0;
	pthread_mutex_unlock(&m->lock);
	return gone ? fail(error, HULL_ERR_GONE, "the machine is not running") : HULL_OK;
}

/* --- the declaration ----------------------------------------------------- */

/* Not const: (firmware hal9001) is refused where its ROM is not
 * installed, which hull_engine_qemu() looks at (hull_hal9001_entry()). */
#define HAL9001_NOTE \
	"hal9001's PC firmware in SeaBIOS's place, a q35 machine's -bios, entering hull's kernel " \
	"unpacked by PVH where vmlinux-hull is beside it; never a microvm"
static hull_cap_entry entries[] = {
	/* The dir over 9p, written in place; or read-only beneath an
	 * overlayfs in the guest, whose upper layer is a tmpfs there rather
	 * than section 3.7's upper/ on the host. */
	{ "source.dir.direct",  HULL_SUP_NATIVE,   NULL, NULL },
	{ "source.composefs.overlay", HULL_SUP_NATIVE,
	  "a stored tree's composefs image mounted in the guest over the store's objects, "
	  "no tree copied; writes in a tmpfs there", NULL },
	{ "security.verity",    HULL_SUP_NATIVE,
	  "each file of a stored tree checked against the fs-verity digest its composefs image "
	  "pins, its objects on an ext4 disk with verity in the guest", NULL },
	{ "source.dir.overlay", HULL_SUP_EMULATED,
	  "an overlayfs in the guest; writes are held in the machine's memory and go with it",
	  NULL },

	/* Applied by the guest agent. */
	{ "command",            HULL_SUP_NATIVE,   NULL, NULL },
	{ "workdir",            HULL_SUP_NATIVE,   NULL, NULL },
	{ "user",               HULL_SUP_NATIVE,   NULL, NULL },
	{ "stop_signal",        HULL_SUP_NATIVE,   NULL, NULL },
	{ "stdin",              HULL_SUP_NATIVE,   NULL, NULL },
	{ "stop_grace",         HULL_SUP_NATIVE,   NULL, NULL },
	{ "shm_size",           HULL_SUP_NATIVE,   NULL, NULL },
	{ "hosts",              HULL_SUP_NATIVE,   NULL, NULL },
	{ "dns",                HULL_SUP_NATIVE,   NULL, NULL },
	{ "sysctls",            HULL_SUP_NATIVE,   NULL, NULL },
	{ "ulimits",            HULL_SUP_NATIVE,   NULL, NULL },
	{ "tmpfs",              HULL_SUP_NATIVE,   NULL, NULL },
	{ "scratch",            HULL_SUP_NATIVE,   "one tmpfs in the guest, a directory of it at each place", NULL },
	{ "processes",          HULL_SUP_REJECTED, "a guest's processes are its own kernel's to bound, (sysctls \"kernel.pid_max=N\")", NULL },
	{ "cpu_weight",         HULL_SUP_REJECTED, "qemu runs beside the host's own work; (cpus N) is how many it has", NULL },
	{ "env",                HULL_SUP_NATIVE,   NULL, NULL },
	{ "hostname",           HULL_SUP_NATIVE,   NULL, NULL },
	{ "volumes",            HULL_SUP_NATIVE,   "a 9p share each", NULL },
	{ "volumes.layers",     HULL_SUP_NATIVE,
	  "an overlay mounted host-side, in qemu's namespace, and shared", NULL },
	{ "volumes.block",      HULL_SUP_NATIVE,
	  "a virtio disk the agent mounts: one filesystem, not a disk of partitions, which no "
	  "other machine may have open", NULL },
	{ "secrets",            HULL_SUP_NATIVE,
	  "placed by the agent on a tmpfs under one at the machine's /run, which it must "
	  "have", NULL },
	{ "cpus",               HULL_SUP_NATIVE,   NULL, NULL },
	{ "wifi.air",           HULL_SUP_NATIVE,
	  "mac80211_hwsim's radios in the guest, the agent their medium, on a NIC of their own on "
	  "the core's segment air-NAME, with every machine naming the air", NULL },
	{ "wifi.radios",        HULL_SUP_NATIVE,   "that many radios, 1 to 8, wlan0 on", NULL },
	{ "place",              HULL_SUP_NATIVE,
	  "where the core puts the machine on its air before it runs, what its radios hear of every "
	  "other placed one by the distance; hull air NAME place later moves it", NULL },
	{ "bluetooth.air",      HULL_SUP_NATIVE,
	  "a Bluetooth LE controller of the agent's behind /dev/vhci, hci0, on a NIC of its own on the "
	  "core's segment air-NAME (the wifi's where they name one air): advertising, scanning and "
	  "connections, heard by the air's table", NULL },
	{ "wpan.air",           HULL_SUP_NATIVE,
	  "an IEEE 802.15.4 radio, mac802154_hwsim's wpan0, on a NIC of its own on the core's segment "
	  "air-NAME (the wifi's or Bluetooth's where they name one air), its other radio the agent's "
	  "monitor: 6LoWPAN and anything else above it, heard by the air's table to -100 dBm", NULL },
	{ "wpan.channel",       HULL_SUP_NATIVE,   "page 0's 2.4 GHz O-QPSK channel, 11 to 26; 11 without", NULL },
	{ "gnss.air",           HULL_SUP_NATIVE,
	  "a 16550 in the guest on which the core says NMEA 0183 once a second, RMC, GGA, GSA and "
	  "GSV, from the machine's place on the air; the core's serial line gnss-ID", NULL },
	{ "gnss.port",          HULL_SUP_NATIVE,   "COM1 to COM4, ttyS0 to ttyS3; the lowest free without", NULL },
	{ "modem.mbim",         HULL_SUP_NATIVE,
	  "a USB MBIM modem of hull's own (hull modem-device) by usbredir on the guest's xHCI; the "
	  "host's kernel, for cdc_mbim", NULL },
	{ "modem.at",           HULL_SUP_NATIVE,
	  "a USB modem of hull's own (hull modem-device at), AT commands on a CDC ACM tty beside a "
	  "CDC ECM link, by usbredir on the guest's xHCI; the host's kernel, for cdc_acm and "
	  "cdc_ether", NULL },
	{ "guaranteed.memory",  HULL_SUP_NATIVE,
	  "memory.min of qemu's own cgroup, the guest's memory being qemu's, within the memory=SIZE "
	  "/etc/hull/users gives the user", NULL },
	{ "benchmark.clock.real", HULL_SUP_NATIVE,  "the host's clock, as the guest's own reads it", NULL },
	{ "benchmark.clock.instructions", HULL_SUP_NATIVE,
	  "an emu machine's: qemu's -icount shift=0,sleep=off, its virtual clock a nanosecond an "
	  "instruction, so the guest's own time is its count and the host's load moves it not at all; "
	  "refused on vm, whose CPU is the host's", NULL },
	{ "guaranteed.cpus",    HULL_SUP_NATIVE,
	  "qemu and its passt in a cpuset partition, CPUs no other process has, within the cpus=N "
	  "/etc/hull/users gives the user, made by hull-root where /etc/hull/root.conf lists the user "
	  "for it (USER * guaranteed.cpus, or the plan's hash), or by a core run as root", NULL },
	{ "memory",             HULL_SUP_NATIVE,   "a hard allocation", NULL },
	{ "display.window",     HULL_SUP_NATIVE,
	  "a virtio GPU, keyboard and tablet, the guest's own drivers, shown by qemu's SDL window "
	  "on the X display the run was given; not a microvm, nor on s390x", NULL },
	{ "display.vnc",        HULL_SUP_NATIVE,
	  "a virtio GPU, keyboard and tablet shown by VNC at the machine's address, port 5900, "
	  "with no password: any local user can connect, as to its ports", NULL },
	{ "display.local",      HULL_SUP_NATIVE,
	  "a virtio GPU, keyboard and tablet shown in hull-gui by qemu's D-Bus display, this "
	  "host only, its frames shared, with 3D where (gpu ...) gives it", NULL },
	/* Section 6's host forwarder: the engine's, over vsock to the agent. */
	{ "ports",              HULL_SUP_EMULATED,
	  "tcp and udp, forwarded over vsock from the machine's address", NULL },
	{ "network.host",       HULL_SUP_REJECTED,
	  "a vm shares no network namespace with the host: use ports", NULL },
	{ "network.nat",        HULL_SUP_NATIVE,   "passt's, as no network key gives", NULL },
	{ "devices.usb",        HULL_SUP_EMULATED,
	  "usb-host on the guest's xHCI, every transfer re-issued by qemu on the host: an "
	  "isochronous device, audio or video, and one whose round trips are its speed, a debug "
	  "probe, fare worse than on the host, and worse again under emu; chroot is the host's own "
	  "timing", NULL },
	{ "devices.serial",     HULL_SUP_NATIVE,
	  "an ISA serial port of the guest's, ttyS0 on, linked from the host's path", NULL },
	{ "devices.parallel",   HULL_SUP_EMULATED,
	  "an ISA parallel port of the guest's by ppdev, every port access a trap and an ioctl: "
	  "a bit-banged device, a JTAG cable, may not work; chroot reaches ppdev directly", NULL },
	{ "devices.gpio",       HULL_SUP_NATIVE,
	  "a gpiochip of the host's, its lines the guest's virtio GPIO, by rust-vmm's "
	  "vhost-device-gpio (make vhost-device)", NULL },
	{ "devices.i2c",        HULL_SUP_NATIVE,
	  "an I2C bus of the host's, the clients named on it the guest's virtio I2C, by rust-vmm's "
	  "vhost-device-i2c (make vhost-device)", NULL },
	{ "devices.pci",        HULL_SUP_NATIVE,
	  "vfio-pci: the device itself, its own timing, the guest's memory pinned for its DMA", NULL },
	{ "devices.root",       HULL_SUP_REJECTED,
	  "a serial or parallel port the user may not open: hull run as root, or root mode's "
	  "hull-root, which makes it again as the user's node for qemu to open", "root" },
	{ "devices.node",       HULL_SUP_REJECTED,
	  "a host's device node has no device of a guest's to be: (usb ...), (serial ...) or "
	  "(parallel ...) gives one", NULL },
	{ "network.bridge",     HULL_SUP_REJECTED,
	  "a tap on hull's own bridge, hull0, NATed out, or on the host bridge (bridge NAME) "
	  "names: root's to put there, hull run as root, or root mode's hull-root, whose tap "
	  "goes with qemu", "root" },
	{ "bridge",             HULL_SUP_NATIVE,
	  "the host bridge (network bridge) joins, there already; the guest addresses itself",
	  NULL },
	{ "network.none",       HULL_SUP_NATIVE,   "no NIC: lo alone in the guest", NULL },
	{ "audio.log",          HULL_SUP_NATIVE,
	  "its virtio sound card's output logged as it plays, captured by qemu: tones, silence, levels", NULL },
	{ "audio.record",       HULL_SUP_NATIVE,   "its sound kept as a WAV", NULL },
	{ "ssh",                HULL_SUP_NATIVE,
	  "the agent supervises the image's own sshd on the guest's port 22, or where it has "
	  "none the dropbear `hull sshd fetch` keeps, with a host key and the user's "
	  "authorized_keys the core delivers; refused at start where there is neither", NULL },
	{ "ssh.dropbear",       HULL_SUP_NATIVE,
	  "the dropbear `hull sshd fetch` keeps, whatever sshd the image has", NULL },
	{ "media",              HULL_SUP_NATIVE,
	  "a raw flash, (type nor) or (type nand): the image: file the guest's /dev/mtdN, phram over memory shared "
	  "with the file, so a machine killed mid-write is a power cut to flash; x86 on q35 or "
	  "arm64 on virt, hull's own kernel taking UBI too", NULL },
	{ "media.image",        HULL_SUP_NATIVE,   "the flash's or eMMC's contents, a file", NULL },
	{ "media.page",         HULL_SUP_NATIVE,   "a NAND's page, what one program writes; 2K", NULL },
	{ "media.block",        HULL_SUP_NATIVE,   "a raw flash's erase block; 128K", NULL },
	{ "media.bad",          HULL_SUP_NATIVE,
	  "a NAND's bad blocks; those the guest marks are kept in IMAGE.bad, beside the image", NULL },
	{ "media.worn",         HULL_SUP_NATIVE,   "blocks that read and fail to erase or program", NULL },
	{ "media.bitflips",     HULL_SUP_NATIVE,
	  "a NAND's blocks whose every read the ECC mends at its threshold, -EUCLEAN, until erased", NULL },
	{ "media.power_cut",    HULL_SUP_NATIVE,
	  "the machine's power cut half way through the flash's Nth program or erase, on hull's own "
	  "kernel; a run that ends first says how many it had", NULL },
	{ "media.boot",         HULL_SUP_NATIVE,   "an eMMC's two boot partitions, each this large; 4M", NULL },
	{ "media.rpmb",         HULL_SUP_NATIVE,   "an eMMC's RPMB area, this large; none where not given", NULL },
	{ "media.dir",          HULL_SUP_REJECTED, "a flash's contents are an image: file, written in place", NULL },
	{ "media.tar",          HULL_SUP_REJECTED, "a flash's contents are an image: file, written in place", NULL },
	{ "media.pack",         HULL_SUP_REJECTED, "a flash's contents are an image: file, written in place", NULL },
	{ "media.size",         HULL_SUP_REJECTED, "a flash is its image's size", NULL },
	{ "wake.lan",           HULL_SUP_NATIVE,
	  "once its guest powers off the machine is held, off, and a Wake-on-LAN magic packet "
	  "for one of its segment NICs, sent by any machine on that segment, powers it on: a "
	  "fresh boot, its command run again, its disks as the guest left them; `hull wake` "
	  "too", NULL },
	{ "wake.rtc",           HULL_SUP_NATIVE,
	  "once its guest powers off, the alarm it set on its CMOS clock (`rtcwake -m no`) "
	  "powers it on, as a PC's firmware does; the guest's kernel needs its CMOS clock "
	  "driver", NULL },
	{ "sleep",              HULL_SUP_NATIVE,
	  "the guest's own suspend to RAM (ACPI S3) on q35, its kernel freezing tasks and "
	  "suspending every driver, and its hibernation to a swap disk hull gives it, resumed "
	  "by a new qemu; with a block root and block volumes alone, and the agent on a "
	  "virtio-serial port, which come back from it where a share does not", NULL },
	{ "export",             HULL_SUP_EMULATED,
	  "the merged tree taken host-side in qemu's namespaces once the workload ends, the "
	  "overlay mounted there for it", NULL },
	{ "layers",             HULL_SUP_NATIVE,
	  "read-only, in an overlay qemu mounts host-side, the guest's share its merged tree", NULL },
	{ "upper",              HULL_SUP_NATIVE,
	  "the overlay's writes kept in the directory, mounted host-side, one uid", NULL },
	{ "owners",             HULL_SUP_NATIVE,
	  "given in the overlay qemu shares, where the user's subordinate range is mapped", NULL },
	{ "init",               HULL_SUP_NATIVE,
	  "the image's init is PID 1, the agent a child of it, and its poweroff ends the machine",
	  NULL },
	{ "lines",              HULL_SUP_NATIVE,
	  "a 16550 for each, ttyS0 to ttyS3 in the guest, its port given or the lowest free, on "
	  "the core's relay: two machines on a line are a null-modem cable, and anything else "
	  "joins by the line's socket (hull line NAME); an x86 machine's, not under microvm", NULL },
	{ "segments",           HULL_SUP_NATIVE,
	  "a NIC each after passt's, eth1 on, on the core's switch, with no address given", NULL },
	{ "impair",             HULL_SUP_NATIVE,
	  "in the core's switch, each way of the machine's port on a segment, in netem's terms", NULL },
	{ "tamper",             HULL_SUP_NATIVE,
	  "in the core's switch, a targeted fault on each way of the machine's port on a segment", NULL },

	{ "security.readonly_root", HULL_SUP_NATIVE, NULL, NULL },
	{ "security.no_new_privs",  HULL_SUP_NATIVE, "set by the agent on the workload", NULL },

	/* 9p, like virtiofs, misses changes made on the host (6). */
	{ "fidelity.inotify",   HULL_SUP_REJECTED, "9p does not see changes made on the host",
	  "vm:inotify-poll" },

	{ "projection.passthrough", HULL_SUP_NATIVE, NULL, NULL },
	{ "projection.block",       HULL_SUP_NATIVE,
	  "an ext4 image of the directory, built by mke2fs -d as it starts, a virtio disk the "
	  "agent mounts; the machine's writes the image's, gone with it", NULL },
	{ "writeback.none",         HULL_SUP_NATIVE, NULL, NULL },
	{ "writeback.sync-on-stop", HULL_SUP_EMULATED,
	  "the root image's tree written back over the directory once the guest powers off clean, "
	  "read by e2fsprogs' e2fsck and debugfs: files, directories and symlinks with their modes "
	  "and times, the user's; other owners, device nodes, FIFOs and hard links not carried; a "
	  "machine killed, or a crash part-way, leaves the directory as it was or part written", NULL },

	/* Kept while the core runs; qemu dies with it, as a chroot machine
	 * does, until adopt() is written. */
	{ "on_disconnect.stop", HULL_SUP_NATIVE,   NULL, NULL },
	{ "on_disconnect.keep", HULL_SUP_NATIVE,
	  "kept, and taken back by a core that comes after one that went", NULL },

	/* J.5. A q35 machine on the host's own kernel stands in for the
	 * micro profile and Appendix F's bundled kernel. */
	{ "vm.profile.micro",    HULL_SUP_EMULATED,
	  "a q35 machine, about a second to boot, on every kernel but hull's own, which under KVM is "
	  "a microvm where the machine has no device of the host's; an arm64, riscv64 or arm "
	  "machine is qemu's virt under emu, an s390x one s390-ccw-virtio, a ppc64le one pseries",
	  NULL },
	{ "vm.profile.full",     HULL_SUP_NATIVE,
	  "a q35 machine, whatever the kernel; an arm64, riscv64 or arm machine is qemu's virt, an "
	  "s390x one s390-ccw-virtio, a ppc64le one pseries", NULL },
	{ "vm.kernel.bundled",   HULL_SUP_EMULATED,
	  "hull's own kernel, as (kernel hull), where `make kernel` built it beside hull; else, and "
	  "under (profile full), with (sleep true), a screen or a sound card, the host's own kernel "
	  "and modules, or for a machine of another "
	  "arch Debian's kernel of that arch, `hull kernel fetch --arch ARCH`'s; riscv64, s390x, arm "
	  "and ppc64le have no kernel of hull's", NULL },
	{ "vm.kernel.path",      HULL_SUP_NATIVE,
	  "the kernel at the given path, booted as given; its modules are the host's for its "
	  "release where it has them, else it must have its guest drivers built in", NULL },
	{ "vm.kernel.fetched",   HULL_SUP_NATIVE,
	  "the kernel `hull kernel fetch` put in the user's cache, Debian's, pinned: the same "
	  "kernel on every host, its modules its own", NULL },
	{ "vm.kernel.hull",      HULL_SUP_NATIVE,
	  "hull's own kernel, vmlinuz-hull beside hull, `make kernel`'s: Linux with every driver a "
	  "hull vm boots with built in, and its own modules beside it for what a workload loads; for "
	  "an arm64 machine vmlinuz-hull-arm64, the same built for arm64", NULL },
	{ "vm.kernel.image",     HULL_SUP_NATIVE,
	  "the image's own /hull/kernel, booted as given; a different kernel version per machine, "
	  "its modules the host's for its release where it has them, else built in", NULL },
	{ "vm.cpu_profile.host", HULL_SUP_NATIVE,  NULL, NULL },
	{ "vm.firmware.bios",    HULL_SUP_NATIVE,  "qemu's SeaBIOS", NULL },
	/* hull_engine_qemu() makes it REJECTED where the ROM is missing. */
	{ "vm.firmware.hal9001", HULL_SUP_NATIVE, HAL9001_NOTE, NULL },
	{ "qemu.accel.auto",     HULL_SUP_NATIVE,  NULL, NULL },
	/* The class decides the accelerator, so these name the line that does
	 * (project.md section 4.5): the matrix judges a class, and TCG is the
	 * emu class's, whose matrix differs from vm's. */
	{ "qemu.accel.tcg",      HULL_SUP_REJECTED,
	  "TCG is the emu class: write (backend emu) for the same machine emulated", NULL },
	{ "qemu.accel.kvm",      HULL_SUP_REJECTED,
	  "KVM is the vm class's own, chosen by (backend vm); (accel auto) leaves it to the class", NULL },
	/* The agent's channel: vsock where /dev/vhost-vsock is open to the
	 * user, else a virtio-serial port behind a unix socket. */
	{ "qemu.share",            HULL_SUP_NATIVE, NULL, NULL },
	{ "qemu.share.auto",       HULL_SUP_NATIVE, "virtiofs under KVM where virtiofsd is installed and the kernel is known to have it, else 9p", NULL },
	{ "qemu.share.9p",         HULL_SUP_NATIVE, NULL, NULL },
	{ "qemu.share.virtiofs",   HULL_SUP_NATIVE, "needs virtiofsd installed", NULL },
	{ "qemu.gpu.2d",           HULL_SUP_NATIVE, NULL, NULL },
	{ "qemu.sound.none",       HULL_SUP_NATIVE, NULL, NULL },
	{ "qemu.sound.virtio",     HULL_SUP_NATIVE,
	  "virtio-sound, the guest's virtio_snd (Linux 5.13 on), heard on this host's PipeWire, PulseAudio or ALSA where the screen is "
	  "shown here, silent by VNC", NULL },
	{ "qemu.gpu.virgl",        HULL_SUP_NATIVE,
	  "OpenGL forwarded by virglrenderer to the host's GPU, shared; the guest needs Mesa's "
	  "virgl driver", NULL },
	{ "qemu.gpu.venus",        HULL_SUP_NATIVE,
	  "Vulkan forwarded by Venus to the host's GPU and driver, shared, near native; the guest "
	  "needs Mesa's Venus driver, and its memory is a shared memfd; the host /dev/udmabuf the "
	  "user's and virglrenderer's render server", NULL },
	{ "qemu.iommu",            HULL_SUP_NATIVE,
	  "q35's intel-iommu, with interrupt remapping and caching mode, the guest booted "
	  "intel_iommu=on: its root may give a device to vfio-pci; x86 alone", NULL },
	{ "qemu.transport.auto",   HULL_SUP_NATIVE, NULL, NULL },
	{ "qemu.transport.vsock",  HULL_SUP_NATIVE, "needs /dev/vhost-vsock open to the user", NULL },
	{ "qemu.transport.serial", HULL_SUP_NATIVE, "a virtio-serial port, its socket in the "
	  "machine's own directory", NULL },
	{ "qemu.transport.uart",   HULL_SUP_NATIVE, "a 16550 UART, for a kernel with no "
	  "virtio-serial; no (on_disconnect keep)", NULL },
	{ "emu.cores_scale",     HULL_SUP_NATIVE,  NULL, NULL },
	{ "emu.boot_limit",      HULL_SUP_NATIVE,  NULL, NULL },

	{ NULL,                 HULL_SUP_NATIVE,   NULL, NULL },
};

static const char *const classes[] = { "vm", "emu", NULL };

/* What emu runs besides the host's own arch (section 5.3). */
static const char *const qemu_arches[] = { "amd64", "arm64", "riscv64", "s390x", "arm", "ppc64le",
                                             NULL };

/* A vm's media: NOR flash (section 3.15). */
static const char *const qemu_media[] = { "nor", "nand", "emmc", NULL };

static const hull_capabilities caps = {
	.struct_size    = sizeof (hull_capabilities),
	.engine_name    = "qemu",
	.engine_version = "0",
	.classes        = classes,
	.entries        = entries,
	.migration      = HULL_MIG_LIVE,  /* H.3 */
	.arches         = qemu_arches,    /* the host's own, and under emu the other one */
	.media_types    = qemu_media,
};

/* One answer of QMP read into `line`: 1 for a return, 0 for an error,
 * its words in `line`, -1 for none within five seconds. Events and the
 * greeting pass by, an answer being the only line opening with these. */
static int monitor_answer(hull_machine *m, char *line, size_t cap)
{
	size_t have = 0u;
	long   left = 5000;

	while (left > 0 && cap > 1u) {
		struct pollfd   p = { .fd = m->monitor, .events = POLLIN };
		struct timespec before;
		struct timespec after;
		char           *end;
		ssize_t         n;
		int             ready;

		clock_gettime(CLOCK_MONOTONIC, &before);
		ready = poll(&p, 1u, (int)left);
		clock_gettime(CLOCK_MONOTONIC, &after);
		left -= (after.tv_sec - before.tv_sec) * 1000L + (after.tv_nsec - before.tv_nsec) / 1000000L;
		if (ready < 0 && errno == EINTR)
			continue;
		if (ready <= 0)
			break;
		n = read(m->monitor, line + have, cap - 1u - have);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		have += (size_t)n;
		line[have] = '\0';
		while ((end = strchr(line, '\n')) != NULL) {
			*end = '\0';
			if (strncmp(line, "{\"return\"", 9u) == 0)
				return 1;
			if (strncmp(line, "{\"error\"", 8u) == 0)
				return 0;
			/* The agent's port open: a guest hibernated is back, its
			 * agent heard or not. */
			if (strstr(line, "\"VSERPORT_CHANGE\"") != NULL && strstr(line, "\"open\": true") != NULL)
				m->spoken = 1;
			have -= (size_t)(end + 1 - line);
			memmove(line, end + 1, have + 1u);
		}
		if (have == cap - 1u)
			have = 0u;   /* a line longer than any answer: an event's */
	}
	return -1;
}

/* A command said to QMP, its answer in `line`: 1, 0 or -1 as above. */
static int monitor_say(hull_machine *m, const char *command, char *line, size_t cap)
{
	static const char capabilities[] = "{\"execute\":\"qmp_capabilities\"}\n";
	int               said = -1;

	/* The core's loop (a wake) and the reader (power_cycle) both ask. */
	pthread_mutex_lock(&m->monitor_lock);
	if (!m->monitor_ready) {
		if (send(m->monitor, capabilities, sizeof capabilities - 1u, MSG_NOSIGNAL) < 0 ||
		    monitor_answer(m, line, cap) != 1)
			goto done;
		m->monitor_ready = 1;
	}
	if (send(m->monitor, command, strlen(command), MSG_NOSIGNAL) >= 0)
		said = monitor_answer(m, line, cap);
done:
	pthread_mutex_unlock(&m->monitor_lock);
	return said;
}

/* A machine that is off powered on, by power_cycle: 1, or 0 for one not
 * off. */
static int power_on(hull_machine *m)
{
	int off;

	pthread_mutex_lock(&m->lock);
	off = m->off && !m->halting;
	if (off) {
		m->power_on = 1;
		pthread_cond_broadcast(&m->power_changed);
	}
	pthread_mutex_unlock(&m->lock);
	return off;
}

/* `hull wake ID`: a machine that is off powered on, as its button would;
 * a guest asleep in S3 woken by qemu's system_wakeup, as a lid opened or
 * a key pressed wakes a laptop; a guest neither is said to be, qemu itself
 * ignoring the wake then. */
static hull_status qemu_wake(hull_core *core, hull_machine *m, hull_error *error)
{
	char line[4096];
	int  said;

	(void)core;
	if ((m->wake_lan || m->wake_rtc) && power_on(m))
		return HULL_OK;
	if (!m->sleep || m->monitor < 0)
		return fail(error, HULL_ERR_UNSUPPORTED, m->wake_lan || m->wake_rtc ?
		            "the machine is not off: its guest has not powered off" :
		            "the machine neither sleeps nor powers off and on: (sleep true) lets its "
		            "guest suspend, (wake ...) power off and be woken");
	said = monitor_say(m, "{\"execute\":\"query-status\"}\n", line, sizeof line);
	if (said == 1 && strstr(line, "\"suspended\"") == NULL) {
		unsigned silent;

		pthread_mutex_lock(&m->lock);
		silent = m->silent;
		pthread_mutex_unlock(&m->lock);
		if (silent < IDLE_SECONDS)
			return fail(error, HULL_ERR_RUNTIME, "the machine's guest is not asleep");
		said = tap_shift(m);
	} else if (said == 1)
		said = monitor_say(m, "{\"execute\":\"system_wakeup\"}\n", line, sizeof line);
	if (said != 1)
		return fail(error, HULL_ERR_RUNTIME, said == 0 ? "qemu refused the wake" :
		            "qemu's monitor did not answer");
	return HULL_OK;
}

/* (wake lan): a magic packet for one of the machine's NICs on a segment
 * powers it on where it is off. The core calls it for a machine that is. */
static void qemu_magic(hull_core *core, hull_machine *m, const unsigned char mac[6])
{
	if (!m->wake_lan)
		return;
	for (unsigned i = 0u; i < m->segment_count; i++) {
		unsigned char mine[6];

		hull_access_segment_mac(m->address_text, m->segment[i], i, mine);
		if (memcmp(mine, mac, 6u) == 0) {
			hull_error error = { .struct_size = sizeof error };

			if (power_on(m))
				host->log(m->core, 6, "a machine that was off woke by a magic packet");
			/* Asleep in S3, woken as its NIC armed for it would. */
			else if (m->sleep && qemu_wake(core, m, &error) == HULL_OK)
				host->log(m->core, 6, "a machine asleep woke by a magic packet");
			return;
		}
	}
}

static const hull_engine_ops ops = {
	.struct_size = sizeof (hull_engine_ops),
	.create      = qemu_create,
	.start       = qemu_start,
	.stop        = qemu_stop,
	.destroy     = qemu_destroy,
	.adopt        = qemu_adopt,
	.persist      = qemu_persist,
	.exec         = qemu_exec,
	.stream_write = qemu_stream_write,
	.stream_eof   = qemu_stream_eof,
	.stream_close = qemu_stream_close,
	.resize       = qemu_resize,
	.signal       = qemu_signal,
	.stats        = qemu_stats,
	.guest_stats  = qemu_guest_stats,
	.dial         = qemu_dial,
	.pause        = qemu_pause,
	.wake         = qemu_wake,
	.magic        = qemu_magic,
	.power_cut    = qemu_power_cut,
	.workload_input = qemu_workload_input,
};

static const hull_engine engine = {
	.struct_size = sizeof (hull_engine),
	.abi_major   = HULL_ABI_MAJOR,
	.abi_minor   = HULL_ABI_MINOR,
	.caps        = &caps,
	.ops         = &ops,
};

/* A bootable export's kernel and initramfs (section 3.13): the host's own
 * kernel, as a vm boots, its path into `kernel`, and `dir`/initrd, the
 * agent and the modules that mount a block root, with `boot` as its
 * /hull/boot, which makes the agent boot the tree's init rather than wait
 * for a host. NULL, or why in `detail`. */
const char *hull_qemu_boot_files(const char *dir, const char *boot, char *kernel, size_t cap,
                                 char *detail, size_t detail_cap)
{
	static hull_machine m;
	struct utsname      name;
	char                modules[4400];
	const char         *reason;

	if (uname(&name) != 0 || strcmp(name.machine, "x86_64") != 0) {
		snprintf(detail, detail_cap, "a bootable image is made on an x86_64 host, of its kernel");
		return detail;
	}
	/* The host's own where the user may read it, else the kernel `hull
	 * kernel fetch` put in the cache, with its modules, as a vm boots
	 * (Appendix F): Ubuntu keeps /boot/vmlinuz root's alone. HULL_BOOT_DIR
	 * names another /boot, as the engine reads it, for the test of that. */
	{
		const char *boot_dir = getenv("HULL_BOOT_DIR");
		char        fetched[4096];

		snprintf(kernel, cap, "%s/vmlinuz-%s",
		         boot_dir != NULL && boot_dir[0] == '/' ? boot_dir : "/boot", name.release);
		snprintf(modules, sizeof modules, "/lib/modules/%s", name.release);
		if (access(kernel, R_OK) != 0 || hull_qemu_kernel_lacks(modules) != NULL) {
			if (hull_kernel_dir(fetched, sizeof fetched) != 0)
				fetched[0] = '\0';
			snprintf(kernel, cap, "%s/boot/vmlinuz-%s", fetched, HULL_KERNEL_RELEASE);
			snprintf(modules, sizeof modules, "%s/lib/modules/%s", fetched, HULL_KERNEL_RELEASE);
			if (fetched[0] == '\0' || access(kernel, R_OK) != 0) {
				snprintf(detail, detail_cap, "the host's kernel cannot be read by the user, or "
				         "lacks a module a vm needs, and "
				         "no kernel has been fetched: `hull kernel fetch` downloads Debian's, once");
				return detail;
			}
		}
	}
	memset(&m, 0, sizeof m);
	snprintf(m.dir, sizeof m.dir, "%s", dir);
	m.block_root = 1;
	m.boot       = boot;
	m.exported   = 1;
	if ((reason = write_initramfs(&m, modules, 1)) != NULL) {
		snprintf(detail, detail_cap, "%s", reason);
		return detail;
	}
	return NULL;
}

const hull_engine *hull_engine_qemu(const hull_host_ops *host_ops)
{
	host = host_ops;
	hull_hal9001_entry(entries, "vm.firmware.hal9001", HAL9001_NOTE);
	return &engine;
}

/* --- the virtualbox engine ------------------------------------------------ */

/* Its machine is this file's in all but what runs it: the same agent, the
 * same wire and the same streams, so these are qemu's operations, without
 * what a UART and a machine inside another cannot do. Its column is its
 * own, each thing it does not list refused (section 6). */
static const hull_cap_entry vbox_entries[] = {
	{ "source.dir.overlay", HULL_SUP_EMULATED,
	  "the tree copied into the machine's disk as it starts; writes are the disk's and go "
	  "with it", NULL },
	{ "projection.block",   HULL_SUP_NATIVE,
	  "`hull export`'s disk in its hosted form, VirtualBox's SATA disk", NULL },
	{ "writeback.none",     HULL_SUP_NATIVE, NULL, NULL },
	{ "command",            HULL_SUP_NATIVE, NULL, NULL },
	{ "workdir",            HULL_SUP_NATIVE, NULL, NULL },
	{ "user",               HULL_SUP_NATIVE, NULL, NULL },
	{ "stop_signal",        HULL_SUP_NATIVE, NULL, NULL },
	{ "stdin",              HULL_SUP_NATIVE, NULL, NULL },
	{ "stop_grace",         HULL_SUP_NATIVE, NULL, NULL },
	{ "shm_size",           HULL_SUP_NATIVE, NULL, NULL },
	{ "hosts",              HULL_SUP_NATIVE, NULL, NULL },
	{ "dns",                HULL_SUP_NATIVE, NULL, NULL },
	{ "sysctls",            HULL_SUP_NATIVE, NULL, NULL },
	{ "ulimits",            HULL_SUP_NATIVE, NULL, NULL },
	{ "tmpfs",              HULL_SUP_NATIVE, NULL, NULL },
	{ "env",                HULL_SUP_NATIVE, NULL, NULL },
	{ "hostname",           HULL_SUP_NATIVE, NULL, NULL },
	{ "secrets",            HULL_SUP_NATIVE,
	  "placed by the agent on a tmpfs under one at the machine's /run, which it must "
	  "have", NULL },
	{ "volumes",            HULL_SUP_EMULATED,
	  "VirtualBox's shared folders, mainline's vboxsf in the guest, over the outer vm's 9p: "
	  "two hops, and owned by root in the machine", NULL },
	{ "cpus",               HULL_SUP_NATIVE, NULL, NULL },
	{ "memory",             HULL_SUP_NATIVE,
	  "a hard allocation, in an outer vm given 1.5 GiB more", NULL },
	{ "ports",              HULL_SUP_EMULATED,
	  "tcp and udp, forwarded over the UART from the machine's address, at its speed", NULL },
	{ "segments",           HULL_SUP_EMULATED,
	  "a virtio card of VirtualBox's on each after the NAT's, its frames tunnelled by UDP to "
	  "hull-agent in the outer vm and on to the core's switch; addressed by the agent", NULL },
	{ "impair",             HULL_SUP_NATIVE,   "in the core's switch", NULL },
	{ "tamper",             HULL_SUP_NATIVE,   "in the core's switch", NULL },
	{ "init",               HULL_SUP_NATIVE,
	  "the image's init is PID 1, the agent a child of it, as on qemu: the agent's own doing",
	  NULL },
	{ "network.nat",        HULL_SUP_NATIVE,
	  "VirtualBox's NAT, out through the outer vm's passt", NULL },
	{ "network.none",       HULL_SUP_NATIVE, "no NIC: lo alone in the guest", NULL },
	{ "audio.log",          HULL_SUP_NATIVE,
	  "its virtio sound card's output logged as it plays, captured by qemu: tones, silence, levels", NULL },
	{ "audio.record",       HULL_SUP_NATIVE,   "its sound kept as a WAV", NULL },
	{ "ssh",                HULL_SUP_NATIVE,
	  "the agent supervises the image's own sshd on the guest's port 22, or the dropbear "
	  "`hull sshd fetch` keeps, on a disk of its own, reached over the UART", NULL },
	{ "ssh.dropbear",       HULL_SUP_NATIVE,
	  "the dropbear `hull sshd fetch` keeps, whatever sshd the image has", NULL },
	{ "security.readonly_root", HULL_SUP_NATIVE, NULL, NULL },
	{ "security.no_new_privs",  HULL_SUP_NATIVE, "set by the agent on the workload", NULL },
	{ "on_disconnect.stop", HULL_SUP_NATIVE, NULL, NULL },
	{ "on_disconnect.keep", HULL_SUP_REJECTED,
	  "a UART never says its host has gone", NULL },
	{ "vm.profile.full",    HULL_SUP_NATIVE,
	  "VirtualBox's own PC, booted by its EFI through Limine, in tens of seconds", NULL },
	{ "vm.profile.micro",   HULL_SUP_EMULATED,
	  "a full PC, VirtualBox having no other, in tens of seconds", NULL },
	{ "vm.kernel.bundled",  HULL_SUP_EMULATED,
	  "the host's own kernel and modules, on the disk as `hull export` puts them", NULL },
	{ "vm.cpu_profile.host", HULL_SUP_NATIVE, NULL, NULL },
	{ "virtualbox.gui.false", HULL_SUP_NATIVE, "VBoxHeadless", NULL },
	{ NULL,                 HULL_SUP_NATIVE, NULL, NULL },
};

static const char *const vbox_classes[] = { "vm", NULL };

static const hull_capabilities vbox_caps = {
	.struct_size    = sizeof (hull_capabilities),
	.engine_name    = "virtualbox",
	.engine_version = "0",
	.classes        = vbox_classes,
	.entries        = vbox_entries,
	.migration      = HULL_MIG_PINNED,
};

static const hull_engine_ops vbox_ops = {
	.struct_size  = sizeof (hull_engine_ops),
	.create       = qemu_create,
	.start        = qemu_start,
	.stop         = qemu_stop,
	.destroy      = qemu_destroy,
	.exec         = qemu_exec,
	.stream_write = qemu_stream_write,
	.stream_eof   = qemu_stream_eof,
	.stream_close = qemu_stream_close,
	.resize       = qemu_resize,
	.signal       = qemu_signal,
	.stats        = qemu_stats,
	.guest_stats  = qemu_guest_stats,
	.dial         = qemu_dial,
	.workload_input = qemu_workload_input,
};

static const hull_engine vbox_engine = {
	.struct_size = sizeof (hull_engine),
	.abi_major   = HULL_ABI_MAJOR,
	.abi_minor   = HULL_ABI_MINOR,
	.caps        = &vbox_caps,
	.ops         = &vbox_ops,
};

const hull_engine *hull_engine_virtualbox(const hull_host_ops *host_ops)
{
	host = host_ops;
	return &vbox_engine;
}
