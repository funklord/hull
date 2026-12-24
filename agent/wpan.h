/*
 * wpan.h -- a vm's IEEE 802.15.4 radio on an air of the core's (project.md
 * section 8.4, 802.15.4): mac802154_hwsim's wpan0 in the guest, the base
 * of 6LoWPAN, Thread and Zigbee, whose frames go as air frames on the
 * machine's NIC on the core's segment air-NAME and are heard at the signal
 * the core's table says, or not where that is below HULL_WPAN_FLOOR.
 */
#ifndef HULL_AGENT_WPAN_H
#define HULL_AGENT_WPAN_H

#include <stddef.h>

/* The kind of an air frame (air.h has 1 to 3, ble.h 5 and 6) that 802.15.4
 * adds: its page, its channel, a byte of 0, then the MAC frame without its
 * FCS. */
#define HULL_AIR_WPAN 7u

/* A 2.4 GHz O-QPSK radio's sensitivity: frames weaker than this are lost. */
#define HULL_WPAN_FLOOR (-100)

/* The PAN the agent gives wpan0, which the guest cannot set without
 * iwpan: one PAN for every machine on an air. */
#define HULL_WPAN_PAN 0xabcdu

/*
 * wpan0 on `channel` (page 0's 11 to 26) and the PAN above, left down for
 * the guest; hwsim's second radio made the air's side of it, a monitor;
 * the NIC whose address is `nic` (aa:bb:cc:dd:ee:ff) brought up. 0, or -1
 * with why.
 */
int hull_wpan_open(const char *nic, unsigned channel, char *why, size_t cap);

/* The two descriptors to poll for reading, -1 where none is open. */
int hull_wpan_monitor_fd(void);
int hull_wpan_nic_fd(void);

/* What is waiting on each: wpan0's frames, and the air's. */
void hull_wpan_from_monitor(void);
void hull_wpan_from_nic(void);

/* An LQI, 0 to 255, for a signal in dBm: 0 at the floor, 255 from -30. */
unsigned hull_wpan_lqi(int dbm);

#endif
