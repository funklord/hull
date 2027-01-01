/*
 * air.h -- a vm's WiFi radios on an air of the core's (project.md section
 * 8, Airs): mac80211_hwsim's radios in the guest, the agent their medium as
 * wmediumd is, each frame they send carried on the machine's NIC on the
 * core's segment air-NAME to every other machine there, and given to each
 * radio at the signal the core's table says for it, or not where that is
 * below what a radio hears.
 */
#ifndef HULL_AGENT_AIR_H
#define HULL_AGENT_AIR_H

#include <stddef.h>
#include <stdint.h>

/* The ethertype an air's frames go by, IEEE's first local experimental. */
#define HULL_AIR_ETHERTYPE 0x88b5

/* The kinds of an air frame, its first byte after the Ethernet header. */
#define HULL_AIR_FRAME  1u  /* a radio's: index, its address, frequency, the 802.11 frame */
#define HULL_AIR_SIGNAL 2u  /* the core's, toward one machine: what each radio there hears */
#define HULL_AIR_AIRED  3u  /* the core's, toward a frame's sender: its ticket, and 1 aired or 0 dropped */

/* A radio's frame after the Ethernet header: kind, the radio's index, its
 * address, the frequency in MHz, its air time in us and the sender's
 * ticket, 32 bits each in network order, then the 802.11 frame. */
#define HULL_AIR_HEAD 34u

/* A signal no radio hears: frames weaker than this are lost. */
#define HULL_AIR_FLOOR (-90)

/* The signal of a radio no table names, a room's width away. */
#define HULL_AIR_NEAR (-50)

/*
 * `radios` radios, made by hwsim with addresses of this machine's own,
 * from `nic`'s, the NIC whose address is `nic` (aa:bb:cc:dd:ee:ff) brought
 * up, and the agent registered as their medium. 0, or -1 with why.
 */
int hull_air_open(const char *nic, unsigned radios, char *why, size_t cap);

/*
 * The same for an emulated phone's radios, on the host: `host` a socket of
 * whole messages that carries hwsim's both ways, `nic` one of Ethernet
 * frames, the machine's port on the air, whose address is `mac`.
 */
void hull_air_open_at(int host, int nic, const unsigned char mac[6]);

/* The two descriptors to poll for reading, -1 where the air is not open. */
int hull_air_radio_fd(void);
int hull_air_nic_fd(void);

/* What is waiting on each: frames from the radios, and from the air. */
void hull_air_from_radios(void);
void hull_air_from_nic(void);

/* A radio's address, as hwsim makes it from the NIC's: 02, the NIC's last
 * three bytes, the radio's index, 00. */
void hull_air_radio_address(const unsigned char nic[6], unsigned index, unsigned char out[6]);

/* Room at `fd` for HULL_AIR_ROOM of frames not read yet. The kernel's own,
 * 212,992, is some 90 frames on a virtio NIC, each taking the whole buffer
 * it came in, and an agent whose machine waits for the host's processor
 * falls 90 behind in a tenth of a second: a frame lost there had been
 * acknowledged to its sender, so TCP over a second channel stood still
 * (2026-12-31). */
#define HULL_AIR_ROOM (4 * 1024 * 1024)
void hull_air_room(int fd);

/* The air time of an 802.11 frame of `bytes` at frequency `freq`, sent at
 * hwsim's rate index `idx` with its rate flags, acknowledged or not, in
 * microseconds: the wait for the channel, the frame, and its ACK. */
unsigned hull_air_time_us(size_t bytes, uint32_t freq, int idx, unsigned rate_flags, int unicast);

#endif
