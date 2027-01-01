/*
 * ble.h -- a vm's Bluetooth LE controller on an air of the core's
 * (project.md section 8.3, Bluetooth): the agent is the controller behind
 * /dev/vhci, hci0 to the guest's kernel, whose adverts, scans and
 * connections go as frames on the machine's air NIC, the core's segment
 * air-NAME, and are heard at the signal the core's table says, or not
 * where that is below HULL_AIR_FLOOR.
 */
#ifndef HULL_AGENT_BLE_H
#define HULL_AGENT_BLE_H

#include <stddef.h>

/* The kinds of an air frame (air.h has 1 and 2) that Bluetooth adds. */
#define HULL_AIR_ADVERT 5u  /* an advertiser's: its PDU type, address, data and scan response */
#define HULL_AIR_LINK   6u  /* a connection's: an operation, the NIC it is to, what it carries */

/*
 * A controller behind /dev/vhci, its public address from `nic`'s, the NIC
 * whose address is `nic` (aa:bb:cc:dd:ee:ff), brought up. 0, or -1 with
 * why.
 */
int hull_ble_open(const char *nic, char *why, size_t cap);

/*
 * A controller for a host that is not this kernel: an emulated phone's
 * (engine/phone_radio.c), whose packets come one to a read of `host`, and
 * whose air's frames one to a read of `nic`, both sockets that keep
 * messages whole. Its public address is from `mac`.
 */
void hull_ble_open_at(int host, int nic, const unsigned char mac[6]);

/* The two descriptors to poll for reading, -1 where none is open. */
int hull_ble_host_fd(void);
int hull_ble_nic_fd(void);

/* What is waiting on each: the host's commands and data, and the air's. */
void hull_ble_from_host(void);
void hull_ble_from_nic(void);

/* What is due by now -- adverts, keep-alives, links timed out -- and the
 * milliseconds until the next of them, -1 for none. */
int hull_ble_tick(void);

/* The controller's public address, as it is written (48:55:4c and the
 * NIC's last three bytes), most significant byte first. */
void hull_ble_address(const unsigned char nic[6], unsigned char out[6]);

#endif
