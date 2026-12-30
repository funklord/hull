/*
 * segment.h -- Appendix D's segments, the layer 2 a machine's NIC shares
 * with others: a learning switch in the core for each, named by the
 * machines that join it, which can be made to lose, hold back, reorder,
 * duplicate and damage what crosses it, and counts what it does.
 */

#ifndef HULL_SEGMENT_H
#define HULL_SEGMENT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A direction of a port: what its machine sends, or what it is given. */
#define HULL_SEGMENT_OUT 0
#define HULL_SEGMENT_IN  1

/*
 * What one direction of a port does to a frame, in netem's terms and
 * order (tc-netem(8)), so a profile means here what it means there: a
 * link that is `down` drops it; one longer than `mtu` after its Ethernet
 * header is dropped, as a path that cannot carry it; it is lost with
 * `loss` at random, or by netem's Gilbert-Elliott model where `gemodel`
 * is set, which leaves its good state with `p` and its bad with `r`, and
 * loses with `bad_loss` (netem's 1-h) in the bad state and `good_loss`
 * (1-k) in the good; it is sent twice with `duplicate`, and a bit of its
 * payload flipped with `corrupt`; it is held back `delay_ms`, give or
 * take up to `jitter_ms`, drawn evenly, or by `distribution` with
 * `jitter_ms` its standard deviation, unless with `reorder` it is not
 * held and so overtakes those that are; `correlation` ties each frame's
 * loss and delay to the last's; at `rate` bits a second it waits
 * for the link; and a direction holds at most `limit` frames, netem's
 * 1000 where it is 0, dropping one more. Probabilities are from 0 to 1;
 * all zero is a wire. The draws come from `seed`, mixed with the machine
 * and the direction, so the same frames in the same order meet the same
 * fate.
 */
enum { HULL_DELAY_UNIFORM, HULL_DELAY_NORMAL, HULL_DELAY_PARETO };

typedef struct hull_impairment {
	int      down;
	unsigned mtu;
	double   loss;
	int      gemodel;
	double   p;
	double   r;
	double   bad_loss;
	double   good_loss;
	double   duplicate;
	double   corrupt;
	unsigned delay_ms;
	unsigned jitter_ms;
	int      distribution;   /* a HULL_DELAY_ */
	double   correlation;
	double   reorder;
	uint64_t rate;
	unsigned limit;
	uint64_t seed;
} hull_impairment;

/* The next deviation of a delay, in `jitter`s: within 1 either way where
 * uniform, a mean of 0 and a deviation of 1 where normal or pareto. Tied to
 * `*last` by `correlation`, which it updates; drawn from `*random`. */
double hull_impair_deviate(uint64_t *random, int distribution, double correlation, double *last);

/* Whether a frame is lost at `loss`, tied to whether the last was, `*last`,
 * by `correlation`: losses bunch, at the same rate. */
int hull_impair_lost(uint64_t *random, double loss, double correlation, int *last);

/*
 * A targeted fault on one direction of a link, for testing a protocol
 * against a hostile wire rather than against random noise. A frame is
 * matched when `match_length` is 0, or its Ethernet payload (past the
 * 14-byte header) has `match` at byte `match_offset`. A matched frame is,
 * with probability `drop`, dropped; else, with `rewrite`, its payload
 * bytes at `set_offset` overwritten with `set`; else, with `flip`, one
 * bit of its payload flipped. `replay` keeps a copy and sends it again
 * `copies` times, `every_ms` apart, as a captured frame re-sent. All zero
 * does nothing. Draws share the link's seed.
 */
typedef struct hull_tamper {
	unsigned      match_offset;
	unsigned char match[32];
	unsigned      match_length;
	double        drop;
	double        rewrite;
	unsigned      set_offset;
	unsigned char set[32];
	unsigned      set_length;
	double        flip;
	double        replay;
	unsigned      copies;
	unsigned      every_ms;
} hull_tamper;

/* What one direction of a port has seen: frames and their bytes, those
 * handed on, those dropped by why, and the copies and damage made. A
 * frame dropped for a socket that would not take it is `full`. */
typedef struct hull_segment_count {
	uint64_t frames;
	uint64_t bytes;
	uint64_t passed;
	uint64_t passed_bytes;
	uint64_t lost;
	uint64_t collided;     /* radio packets lost to another overlapping them (section 8.2) */
	uint64_t too_big;
	uint64_t overflow;
	uint64_t full;
	uint64_t duplicated;
	uint64_t corrupted;
	uint64_t matched;      /* frames a tamper matched */
	uint64_t tampered;     /* matched frames dropped, rewritten or flipped */
	uint64_t replayed;     /* copies a tamper re-sent */
	uint64_t injected;     /* frames the switch injected toward this port (in) */
} hull_segment_count;

typedef struct hull_segment_counts {
	char               machine[64];
	hull_segment_count way[2];   /* HULL_SEGMENT_OUT, HULL_SEGMENT_IN */
	int                gone;     /* its port has gone: what it counted, kept */
} hull_segment_counts;

/* A WiFi air's channel (section 8.2, air time), by its frequency in MHz:
 * the frames it carried, the air time they took and they waited for it,
 * in microseconds, and those dropped for a channel too full to take
 * them. */
typedef struct hull_air_channel {
	uint32_t freq;
	uint64_t frames;
	uint64_t busy_us;
	uint64_t waited_us;
	uint64_t dropped;
} hull_air_channel;

/* The channels of the WiFi air on segment `key` (air-NAME), into `out`:
 * how many, or -1 where there is no such segment. */
int hull_segment_air_channels(const char *key, hull_air_channel *out, unsigned cap);

/*
 * A new port on the segment `key`, made if there is none, for `machine`'s
 * NIC: the machine's end of a stream socket, framed as qemu's
 * `-netdev stream` frames it, each frame after its length as 32 bits in
 * network order. The port goes when that end closes, and the segment with
 * its last port. The fd, or -1 and the reason in `why`.
 */
int hull_segment_port(const char *key, const char *machine, char *why, size_t cap);

/*
 * `hook` called with the MAC of each Wake-on-LAN magic packet a machine
 * sends on any segment (six 0xff, then the MAC sixteen times, anywhere
 * after the Ethernet header), on the switch's thread, before the frame
 * goes on as any other: the core's, which wakes a machine that is off.
 */
void hull_segment_on_magic(void (*hook)(const unsigned char mac[6]));

/*
 * hull_segment_port for a machine hull gives `address` on `key`, in a
 * subnet of `prefix` bits, both host order (Appendix D); a `prefix` of 0
 * is a segment the machine addresses itself, as hull_segment_port. Also
 * refused: a machine of another id on `key` whose subnet is another, or
 * whose address is this one -- each file draws its own machines' only.
 * Where `forwards`, the machine has a way out, and hull at .1 asks the
 * host's resolvers what it does not hold itself; where not, it refuses
 * that, so a machine of (network none) reaches nothing beyond, by DNS
 * neither.
 */
int hull_segment_port_addressed(const char *key, const char *machine, uint32_t address,
                                unsigned prefix, int forwards, char *why, size_t cap);

/* A machine hull names on a segment: its id and its address, host order,
 * and its IPv6 address where the segment has an IPv6 network. */
typedef struct hull_segment_host {
	char     id[64];
	uint32_t address;
	int      has6;
	uint8_t  address6[16];
} hull_segment_host;

/*
 * hull_segment_port_addressed, with the machine's IPv6 address and its
 * network's prefix where the segment has an IPv6 network (`prefix6` 0
 * where not, and `prefix` 0 where it has IPv6 alone), whether hull
 * advertises that network to it (`advertise`: router advertisements for
 * SLAAC, from hull's link-local address), whether .1 is its way out
 * (`gateway`: a passt of the port's own, which what the machine sends to
 * .1's MAC for beyond its subnet, either family's, goes through, refused where passt
 * cannot start), and the names the machine's
 * plan gives the segment, `hosts`, `count` of them, which the switch copies: what its
 * /etc/hosts holds, every machine of its file. hull at .1 answers for
 * them while the port is there, as well as for the machines whose ports
 * are, so that a sibling not yet started, or already gone, is named by
 * DNS as by /etc/hosts.
 */
int hull_segment_port_named(const char *key, const char *machine, uint32_t address,
                            unsigned prefix, const uint8_t *address6, unsigned prefix6,
                            int advertise, int gateway, int forwards,
                            const hull_segment_host *hosts, unsigned count, char *why, size_t cap);

/*
 * hull's router advertisements on segment `key`, where it advertises, sent
 * unasked as well, to every node, every `seconds`: the least any port's
 * plan asks while the segment is there, the first now. 0, or -1 where
 * there is no such segment.
 */
int hull_segment_advertise_every(const char *key, unsigned seconds);

/* The prefix's valid and preferred lifetimes in `key`'s router
 * advertisements, `seconds`, the least any machine asks, where they are
 * otherwise for ever: so a machine's SLAAC address ages out once they
 * stop. 0, or -1 where there is no such segment. */
int hull_segment_advertise_lifetime(const char *key, unsigned seconds);

/*
 * The resolvers .1 asks on to, `count` of them, at most three: IPv4
 * addresses and their UDP ports, in place of /etc/resolv.conf's, for a
 * test that cannot own port 53. A `count` of 0 goes back to the host's.
 */
void hull_segment_resolvers(const char *const *servers, const unsigned *ports, unsigned count);

/*
 * `impairment` for `direction` of every port `machine` has on `key`, or
 * every machine's where `machine` is NULL, replacing what it had; a port
 * the machine joins later takes it too, for as long as the segment lasts.
 * 0, or -1 and the reason in `why`: a segment no machine is on.
 */
int hull_segment_impair(const char *key, const char *machine, int direction,
                        const hull_impairment *impairment, char *why, size_t cap);

/* `tamper` for `direction` of every port `machine` has on `key`, or every
 * machine's where `machine` is NULL, replacing what it had; a port the
 * machine joins later takes it too. 0, or -1 and the reason in `why`. */
int hull_segment_tamper(const char *key, const char *machine, int direction,
                        const hull_tamper *tamper, char *why, size_t cap);

/*
 * Put a frame into the segment `key` from the switch itself, as an
 * attacker on the wire would: toward the port of `machine`, or every
 * port where `machine` is NULL. `count` frames, `every_ms` apart; the
 * first at once. Where `randomize`, each is `size` bytes of fresh pseudo-
 * random payload from `seed` rather than `frame`. `frame` is a whole
 * Ethernet frame (destination and source MACs and on), at least 14 bytes.
 * It bypasses the links' impairment and tamper, being the switch's own.
 * 0, or -1 and the reason in `why`: a segment no machine is on, or too
 * many sources, 80, of which an air's tables are one a machine. A `count`
 * of 0 removes the machine's injectors, and so does its end
 * (hull_segment_forget).
 */
int hull_segment_inject(const char *key, const char *machine, const unsigned char *frame,
                        size_t length, int randomize, unsigned size, uint64_t count,
                        unsigned every_ms, uint64_t seed, char *why, size_t cap);

/* `machine` has ended: its injectors go, on every segment. Its port going
 * is not that -- a vm's qemu started again opens another, and hears what
 * was set for it before. */
void hull_segment_forget(const char *machine);

/*
 * The frames crossing `direction` of every port `machine` has on `key`, or
 * every port's where `machine` is NULL, written to `path` as pcap, until
 * `frames` have been; one capture a segment, replacing the last. `out` is
 * what a machine sent, before its link's impairment and tamper; `in` what
 * it was given, after them, the switch's injected frames and hull's .1
 * answers among it. A `frames` of 0 ends the capture. The file is the
 * core's to write, by its whole path; it closes with its last frame, the
 * segment's last port, or a write that fails. 0, or -1 and why.
 */
int hull_segment_capture(const char *key, const char *machine, int direction, const char *path,
                         uint64_t frames, char *why, size_t cap);

/* The counts of each port on `key`, at most `cap` of them: how many there
 * are, or -1 where no machine is on it. */
int hull_segment_counts_of(const char *key, hull_segment_counts *out, unsigned cap);

#ifdef __cplusplus
}
#endif

#endif /* HULL_SEGMENT_H */
