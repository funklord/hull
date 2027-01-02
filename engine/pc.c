/*
 * pc.c -- the pc class's engine: a whole PC whose operating system is
 * its own, booted by its firmware from its media (project.md section
 * 5.0). `(source "media:cdrom")` names the drive it boots; the drives
 * are the machine's (media ...). No agent runs in it, no kernel of
 * hull's and no tree of the host's, so what it can be asked is what a
 * PC can: power, its first serial port and its screen.
 *
 * qemu-system-x86_64 runs it with no defaults of its own: the first
 * serial port is the machine's output and qemu's stderr its stderr, each
 * a pipe the reader hands on, so nothing of the machine is on disk but
 * what its media are. A disk or floppy under (mutable overlay) is qemu's
 * snapshot, thrown away with it; under (mutable direct) the image is
 * written. A dir: collection is reassembled, on the machine's own thread
 * and not the core's loop, into an unnamed file, whose hash media.c holds
 * to the collection's, its writes going with the fd, so a killed core
 * leaves nothing to sweep; under (mutable direct) a disk's or floppy's
 * is taken apart into the collection again when the machine powers off.
 *
 * `hull exec -t ID -- console` is the serial bridge: a stream joined to
 * COM1, input written to the port and what the port says copied to it,
 * so a system with a console there can be driven with nothing of hull's
 * in the guest. It is a terminal and no more: no exit status of what is
 * typed, no sftp, no forwarding. One at a time. What the port says goes
 * through a pipe of the console's, dropped when full, for a slow client
 * must not hold the machine's own output, or its guest, back.
 *
 * Port 22 is the door (section 8.1): `ssh pc.hull`, by way of `hull
 * proxy-ssh`, reaches the guest's own sshd where a port forwards to one,
 * and under (ssh true) otherwise the host's OpenSSH, `sshd -i` for each
 * connection with the machine's host key and the user's keys, its one
 * command the console above. Hull writes no ssh server: where a host has
 * no natural sshd the door is refused, saying so, the holder's rule being
 * that a connector is made only for a host that could not have one.
 *
 * `hull media change` swaps a floppy or CD under a running machine by
 * qemu's QMP, on a socket qemu inherits: a set of disks is how much of
 * what this class runs was shipped.
 *
 * The guest powering off is the machine's end, status 0, and a stop
 * pulls the plug by SIGTERM, there being no agent to ask and no telling
 * whether a 1990s system answers ACPI.
 */

#define _GNU_SOURCE

#include <arpa/inet.h>
#include <dirent.h>
#include <ftw.h>
#include <limits.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "access.h"
#include "audio_log.h"
#include "builtin.h"
#include "esp.h"
#include "firmware.h"
#include "iso.h"
#include "media.h"
#include "nbd.h"
#include "usage.h"
#include "display.h"
#include "hostdev.h"
#include "hw.h"
#include "86box.h"
#include "hostnet.h"
#include "vbox.h"
#include "tcg.h"

#define PC_MAX_MEDIA 6u    /* four on IDE, two floppy drives */
#define PC_MAX_ARGS  160u  /* a USB stick takes four, an IDE medium two, a card four */
#define PC_MAX_CARDS 4u    /* (devices (pci ...)), within PC_MAX_ARGS */
#define SECURE_CODE  "/usr/share/OVMF/OVMF_CODE_4M.secboot.fd"
/* An arm64 PC's UEFI, EDK2's for qemu's virt machine: Debian's AAVMF, in
 * qemu-efi-aarch64, its code and an empty store of variables. */
#define ARM_CODE     "/usr/share/AAVMF/AAVMF_CODE.fd"
#define ARM_VARS     "/usr/share/AAVMF/AAVMF_VARS.fd"
#define SECURE_VARS  "/usr/share/OVMF/OVMF_VARS_4M.ms.fd"
#define PC_MAX_SEGMENTS 4u
#define ARM_FLASH    (64L << 20) /* each of the two flash chips of qemu's virt */
#define PC_MAX_PORTS 32u
#define LINE_KEPT    256u  /* of the line a board is in the middle of */

typedef struct medium {
	int   type;          /* 'c' cdrom, 'd' disk, 'f' floppy */
	char *path;          /* an image: path, or NULL */
	int   fd;            /* a collection reassembled, or -1 */
	char *collection;    /* its directory, until then */
	int   exact;         /* `hull media import`'s, or a tree alone */
	int   write_back;    /* (mutable direct): taken apart into the collection again */
	int   named;         /* reassembled into `path`, a directory of its own, for VirtualBox */
	int   nbd;           /* a disk collection served by NBD, qemu's end; 0 for none */
	hull_media_map  *map;      /* a served collection's, kept where its writes are */
	hull_nbd_writes  writes;   /* under (mutable direct): the blocks the guest wrote */
	pthread_t        server;   /* and the thread serving it, joined before they are read */
	int              serving;  /* that thread is running, to be joined */
	uint64_t         size;     /* (size ...): the disk served this large, 0 for its own */
	char  format[8];     /* qemu's word for an image's container */
	char  model[41];     /* (model ...): the disk's IDENTIFY model, or empty for qemu's */
	char  serial[21];    /* (serial ...): its serial number, or empty for qemu's */
} medium;

struct hull_stream {
	hull_machine *machine;
	hull_core    *core;
	int           from;     /* the console's end of its pipe */
	int           to;       /* the reader's, or -1 once the console has ended */
	int           socket;   /* a dial's connection, or -1 for the console */
	int           second;   /* joined to a board's second UART, `console 2` */
	pid_t         child;    /* a door's sshd, or 0 */
	pthread_t     thread;
};

/* A part on a board's I2C bus, by the name `hull exec ID -- i2c` has for it. */
#define I2C_MAX 8u
#define I2C_PICTURE 8400u        /* 128 pixels by 64, a digit each */
#define I2C_SAID    13000u       /* and as half blocks, of three bytes */
typedef struct i2c_part {
	const struct i2c_kind *kind;
	char                   name[32];
	char                   address[8];
	char                   bus[16];   /* i2c0, i2c1 or gpioSDA-SCL; spi1 to spi3 */
	int                    spi;
} i2c_part;

/* A colour display or an e-paper on an ESP's SPI: qemu's spi-panel, of engine/esp-lora.patch. */
typedef struct panel {
	char kind[12];          /* st7789, ili9341 or ssd1680, or empty for none */
	char name[32];
	char select[4];
	char dc[4];
	char reset[4];          /* empty where it is wired to none */
	char light[4];
	char busy[4];           /* an e-paper's alone */
	char clock[4];          /* the bus's own two, empty where the file does not say */
	char data[4];
	int  spi;               /* 2 or 3 */
	long width;
	long height;
	int  turn;
	int  own;               /* the board's, which one the file gives takes the place of */
	int  inverted;          /* its glass shows a colour right when the chip inverts it */
} panel;

/* An SD card on a board's SPI: qemu's spi-card, of engine/esp-lora.patch. */
typedef struct sd_card {
	char     name[32];      /* empty for none */
	char     select[8];     /* 5, PA4 */
	int      spi;           /* 0 on an Arduino, 1 to 3, or SDMMC */
	char    *image;         /* (image ...), or NULL for one of zeros */
	uint64_t size;          /* (size ...) in bytes, or 0 */
	char     bad[200];      /* the blocks that fail, 7/100, or empty */
	long     cut;           /* the written block the power goes in, or 0 */
	int      copied;        /* the run's is a file of its own, card.img */
} sd_card;
#define SDMMC (-1)                             /* an ESP32's or S3's pins for a card, no SPI */
#define CARD_UNIT ((uint64_t)512 * 1024)        /* what its size is counted in */

/* A thermometer on a 1-Wire line of a board's. */
#define ONEWIRE_MAX 16u
typedef struct onewire_part {
	char name[32];
	char type[8];
	char pin[8];            /* as hw/sensor/onewire.c has them: 4, PB12 */
	char address[16];       /* 28-0123456789ab */
} onewire_part;

/* The kinds: qemu's name for each, its usual address, and what can be set of
 * it, t a temperature, h a humidity, p a pressure, a and r a magnet's angle and
 * how fast it turns, m its strength, 0 to 3 a coil's frequency, or s, a
 * screen's picture. A part on SPI has a select, a pin, for an address. */
static const struct i2c_kind {
	const char *name;
	const char *device;
	const char *address;
	const char *has;
} i2c_kinds[] = {
	{ "sht31",    "sht31",        "0x44", "th" },
	{ "bme280",   "bme280",       "0x76", "thp" },
	{ "tmp105",   "tmp105",       "0x48", "t" },
	{ "ds1338",   "ds1338",       "0x68", "" },
	{ "at24c256", "at24c-eeprom", "0x50", "" },
	{ "ssd1306",  "ssd1306",      "0x3c", "s" },
	{ "as5600",   "as5600",       "0x36", "arm" },
	{ "ldc1614",  "ldc1614",      "0x2a", "0123" },
	{ "as5047p",  "as5047p",      NULL,   "arm" },   /* on SPI */
};

struct hull_machine {
	hull_core      *core;
	medium          media[PC_MAX_MEDIA];
	unsigned        media_count;
	char            boot;           /* -boot's letter */
	int             vbox_efi;       /* virtualbox-pc's: (firmware uefi), VirtualBox's EFI */
	pid_t           vbox_child;     /* and the process its work is named for */
	int             direct;         /* (mutable direct) */
	int             resume;         /* its disks hold its saved state, hull-saved */
	char           *memory;         /* (memory ...), or NULL for qemu's own */
	char           *cpus;
	char           *machine_type;
	char           *vga;
	int             gpu;            /* (tuning (pc (gpu ...))): 0 2d, 1 virgl, 2 venus */
	char           *cpu;        /* (tuning (pc (cpu ...))), or NULL for qemu's own */
	char           *accel;
	char           *sound;          /* (tuning (pc (sound ...))), or NULL */
	/* (audio ...): each sound source captured and logged as it plays. */
	int             audio_wanted;
	char           *audio_log;      /* its (log ...), resolved, or NULL */
	char           *audio_record;   /* its (record ...), resolved, or NULL */
	hull_audio_log *audio;
	unsigned        audio_count;
	char            audio_names[HULL_AUDIO_SOURCES][16];
	int             tablet;         /* (tuning (pc (pointer tablet))): a USB tablet */
	char           *firmware;       /* OVMF's path, for (firmware uefi), or NULL for SeaBIOS */
	int             secure;         /* (firmware uefi-secure): OVMF's secure boot, Microsoft's keys */
	int             hal9001;        /* (firmware hal9001): hal9001's ROM, its disks virtio */
	int             arm64;          /* (arch arm64): qemu's virt machine under AAVMF */
	int             tpm;            /* (tpm true): a TPM 2.0 of swtpm's */
	char           *state;          /* (state DIR): its firmware variables and TPM, or NULL */
	char            run_state[4300];  /* where they are this run: DIR, or a copy in the cache */
	int             run_state_made;   /* the copy, removed at the end */
	pid_t           swtpm;
	long            boot_key;       /* (boot_key N): Enter, each second for N, from the start */
	pthread_t       presser;
	char           *nic;            /* (tuning (pc (nic ...))), or NULL for ne2k_pci */
	char           *name;
	int             network;        /* (network nat) */
	char            address[16];    /* the machine's, where its ports are */
	unsigned        port_host[PC_MAX_PORTS];
	unsigned        port_guest[PC_MAX_PORTS];
	int             port_udp[PC_MAX_PORTS];
	unsigned        port_count;
	char           *segment[PC_MAX_SEGMENTS];  /* Appendix D's wires, by name */
	int             segment_fd[PC_MAX_SEGMENTS];
	char           *line[3];        /* serial lines (section 8, Lines), COM2 to COM4 */
	unsigned        line_index[3];  /* the ISA port each is, COM1 being 0 */
	int             line_fd[3];     /* their ports, until qemu has them */
	unsigned        line_count;
	char           *initrd;         /* (tuning (pc (initrd PATH) (append TEXT))): a Linux on a Malta */
	char           *append;
	char           *dtb;            /* (tuning (pc (dtb PATH))): a LinkIt's Linux's device tree */
	int             icount;         /* (tuning (pc (icount N))): an instruction is 2^N ns; -1 wall time */
	char           *wifi_ssid;      /* (tuning (pc (wifi (ssid S) (password P)))): the access */
	char           *wifi_password;  /* point beside an ESP32, open without a password */
	long            wifi_rekey;     /* the access point renews its group's key each so many seconds, or 0 */
	char           *station_password;  /* and what the board's own access point is joined by */
	char           *station_ssid;   /* and its name, probed for where it is hidden */
	char           *wifi_security;  /* (wifi (security wpa2|wpa3|transition)), or NULL for wpa2 */
	int             wifi_given;
	i2c_part        i2c[I2C_MAX];   /* what a board has on its bus */
	unsigned        i2c_count;
	onewire_part    onewire[ONEWIRE_MAX];   /* and on its 1-Wire lines */
	unsigned        onewire_count;
	sd_card         card;           /* (spi (device (type sd_card) ...)) */
	panel           panel;          /* (tuning (pc (spi (device (type st7789) ...)))), or the board's own */
	long            power_cut;      /* (power_cut N): the flash operation the power goes in, or 0 */
	char            flash_faults[1100];  /* (flash ...) and (nand ...), as the machine's flash-faults, or "" */
	int             nand;           /* (nand ...): a W25N01GV on an ESP32's SPI2 */
	char           *nand_image;     /* its (image ...), or NULL for one erased */
	char            supply[80];          /* (supply ...), as the machine's supply, or "" */
	unsigned long   seed;                /* (seed N), or one drawn; what its chance runs from */
	int             seeded;              /* a seed is passed */
	char           *lora;           /* (tuning (pc (lora NAME))): the air its radio is on */
	int             cc1101;         /* (tuning (pc (cc1101 NAME))): the radio a CC1101 on VSPI */
	char           *smc;            /* (tuning (pc (smc PATH))): the file holding Apple's SMC key */
	char            osk[65];        /* and the key, read from it as the machine starts */
	int             lora_fd;        /* the air's port on the core's switch */
	char           *nrf24;          /* (tuning (pc (nrf24 NAME))): the air its nRF24L01+ is on */
	char           *can[2];         /* (can NAME), (can2 NAME): the CAN buses its controllers are on */
	int             can_fd[2];      /* their ports in the core, or -1 */
	long            can_crystal;    /* (can_crystal HZ), an MCP2515's; 0 none given */
	char           *speaker;        /* (speaker FILE): a WAV file of what its I2S sends, or NULL */
	char           *microphone;     /* "tone", or the WAV file its I2S hears, or NULL for silence */
	int             nrf24_fd;       /* its port on the core's switch, segment lora-NAME */
	char           *wifi_air;       /* (tuning (pc (wifi (air NAME)))): the WiFi's air, or NULL */
	int             wifi_air_fd;    /* its port on the core's switch, segment air-NAME */
	char           *ble_air;        /* (bluetooth (air NAME)): a chip's Bluetooth LE on an air, or NULL */
	int             ble_air_fd;     /* its port, or -1 where the WiFi is on the same air and they share it */
	unsigned        segment_count;
	char           *display;        /* the run's X display, or NULL */
	char           *xauthority;
	int             vnc;            /* (display vnc): the screen at the machine's address */
	int             local;          /* (display local): by qemu's D-Bus display alone */
	int             local_display;  /* and qemu's D-Bus display, by display.qmp */
	int             box;            /* the 86box engine's: 86Box runs it, not qemu */
	char           *box_machine;    /* (tuning (86box (machine ...) ...)), 86Box's names */
	char           *box_cpu;
	char           *box_video;
	char           *box_sound;
	char            display_link[4400]; /* hull/display/ADDRESS, linked to it, or "" */
	char            cache[4096];    /* where qemu's snapshots and made images are */
	hull_device     device[HULL_MAX_DEVICES]; /* (devices (pci ...)), found at start */
	unsigned        device_count;
	pid_t           pid;
	int             out;            /* the first serial port */
	int             err;            /* qemu's stderr */
	int             input;          /* COM1's input: qemu's stdin, a socket */
	int             monitor;        /* qemu's QMP, a socket, or -1 before it starts */
	int             monitor_peer;   /* its other end, for qemu to take */
	int             monitor_ready;  /* the greeting read and capabilities said */
	char            monitor_why[512];  /* qemu's refusal, kept past the call for the core */
	pthread_mutex_t monitor_lock;
	hull_stream    *console;        /* the one joined to COM1, or NULL */
	int             serial2;        /* a qemu board's second UART, a socket, or -1 */
	int             serial2_peer;   /* its other end, for qemu to take */
	hull_stream    *console2;       /* the one joined to it, or NULL */
	uint8_t        *second_said;    /* the last of what it said with none joined, SECOND_KEPT at most */
	size_t          second_length;
	char           *ssh_dir;        /* (ssh true): the core's material, door.conf beside it */
	char            sshd[64];       /* and the host's sshd */
	pthread_t       reader;
	int             reading;
	/* (wake lan rtc), on qemu's x86 PC (project.md section 4.11): its
	 * guest's power-off leaves it off, qemu held by -no-shutdown, until a
	 * magic packet, its clock's alarm or `hull wake` resets it. Under
	 * `lock`, but for the first two. */
	int             wake_lan;
	int             wake_rtc;
	int             off;
	int             power_on;       /* a wake asked for while off */
	time_t          alarm;          /* (wake rtc): when, host time; 0 none */
	time_t          looked;         /* when the reader last asked qemu whether it is off */
	pthread_cond_t  power_changed;
	/* (stop (byte N) (says LINE)): how a board's firmware is stopped, and
	 * the line its first UART is in the middle of, too long at LINE_KEPT. */
	char           *kernel;         /* an image: that is a program and no disk, or NULL */
	long            slow_clock;     /* a chip's slow oscillator, percent of its nominal rate, or 0 */
	long            hse;            /* (hse N): a B-L475E-IOT01A's HSE crystal in Hz, or 0 for none */
	char           *efuse;          /* (efuse FILE): what an Espressif chip has burned, or NULL */
	int             boot0;          /* (boot0 true): an STM32 starts in its serial loader */
	int             errata;         /* (errata true|false): 1, 0, or -1 where not said */
	int             usb_host;       /* (usb host): a scripted host on a board's USB device */
	int             usb_fd;         /* its line's end here, `hull exec ID -- usb`'s, or -1 */
	int             usb_peer;       /* and qemu's end, or -1 */
	pthread_mutex_t usb_lock;       /* one line and its answer at a time */
	int             stop_byte;      /* or -1 */
	char           *stop_says;
	char            said_line[LINE_KEPT];
	size_t          said_length;
	int             said_stopped;   /* under `lock` */
	pthread_mutex_t lock;
	pthread_cond_t  done_cond;
	int             done;
	int             paused;
	int             stopping;       /* asked to stop before qemu was started */
	char            why[800];       /* the thread's own word for its failure */
};

/* A microcontroller board, on qemu or s51, run as a pc machine is: booted
 * from its firmware, the image: source, its first UART the machine's
 * serial port, so its output is the machine's and `hull exec ID --
 * console` writes to it. The boards hal9001 tests on are among them. */
typedef struct board {
	const char *name;
	const char *emulator;
	const char *load;    /* how it takes the firmware: -bios on the AVR, -kernel on ARM */
	const char *chip;    /* qemu's machine, where it is not the board's name */
	unsigned    flash;   /* an ESP32's flash in MB; 0, the smallest of 4, 8 and 16 to hold it */
	unsigned    boot;    /* an ESP32's: where its ROM reads the bootloader in flash */
	const char *nic;     /* its Ethernet, qemu's model, where it has one */
} board;

/* An ESP32: Espressif's qemu (engine/esp.h), the firmware a whole flash
 * image, as `esptool.py merge_bin` makes, given to the chip's SPI flash. */
#define ESP_LOAD "flash"
#define ESP32(name, chip, flash) \
	{ name, "qemu-system-xtensa", ESP_LOAD, chip, flash, 0x1000u, "open_eth" }
#define ESP_XT(name, chip, flash) \
	{ name, "qemu-system-xtensa", ESP_LOAD, chip, flash, 0u, "open_eth" }
#define ESP_RV(name, chip, flash, boot) \
	{ name, "qemu-system-riscv32", ESP_LOAD, chip, flash, boot, "open_eth" }
/* Waveshare's ESP32-C6-LCD-1.3: an ST7789 with a glass of 240 by 240. */
#define WAVESHARE_LCD "waveshare-esp32c6-lcd-1-3"

/* The chip before them, on hull's build of the same qemu alone; its WiFi is
 * its one way to a network. */
#define ESP8266(name, flash) \
	{ name, "qemu-system-xtensa", ESP_LOAD, "esp8266", flash, 0u, "esp8266_wifi" }

static const board boards[] = {
	/* An Arduino's network is an Ethernet Shield 2's chip on its SPI, in
	 * hull's own build. */
	{ "arduino-uno",          "qemu-system-avr", "-bios", NULL, 0u, 0u, "w5500" },
	{ "arduino-duemilanove",  "qemu-system-avr", "-bios", NULL, 0u, 0u, "w5500" },
	{ "arduino-mega",         "qemu-system-avr", "-bios", NULL, 0u, 0u, "w5500" },
	{ "arduino-mega-2560-v3", "qemu-system-avr", "-bios", NULL, 0u, 0u, "w5500" },
	{ "stm32vldiscovery",     "qemu-system-arm", "-kernel", NULL, 0u, 0u, NULL },
	/* An STM32F103C8's, in hull's own build alone. */
	{ "bluepill",             "qemu-system-arm", "-kernel", NULL, 0u, 0u, NULL },
	{ "netduino2",            "qemu-system-arm", "-kernel", NULL, 0u, 0u, NULL },
	{ "netduinoplus2",        "qemu-system-arm", "-kernel", NULL, 0u, 0u, NULL },
	{ "olimex-stm32-h405",    "qemu-system-arm", "-kernel", NULL, 0u, 0u, NULL },
	{ "lm3s6965evb",          "qemu-system-arm", "-kernel", NULL, 0u, 0u, "stellaris_enet" },
	{ "lm3s811evb",           "qemu-system-arm", "-kernel", NULL, 0u, 0u, NULL },
	{ "microbit",             "qemu-system-arm", "-kernel", NULL, 0u, 0u, NULL },
	{ "mps2-an385",           "qemu-system-arm", "-kernel", NULL, 0u, 0u, "lan9118" },
	/* MIPS's, a name for each byte order, which is the emulator's. */
	{ "malta",                "qemu-system-mips", "-kernel", "malta", 0u, 0u, "pcnet" },
	{ "maltael",              "qemu-system-mipsel", "-kernel", "malta", 0u, 0u, "pcnet" },
	{ "b-l475e-iot01a",       "qemu-system-arm", "-kernel", NULL, 0u, 0u, NULL },
	/* A MediaTek MT7628's, a router's chip, in hull's own build alone. */
	{ "linkit-smart-7688",    "qemu-system-mipsel", "-kernel", NULL, 0u, 0u, "mt7628" },
	/* An 8051, by SDCC's simulator, s51: its 8052 core, which the AT89
	 * parts share, at the 11.0592 MHz crystal a UART's rates divide. */
	{ "at89c51ed2",           "ucsim_51",        "-g", NULL, 0u, 0u, NULL },
	/* Espressif's chips, by their own names, and boards built on them,
	 * each with the flash it ships with. Of a board's other parts there are a
	 * Heltec's LoRa radio and a Waveshare's display. */
	ESP32("esp32", "esp32", 0u),
	ESP32("esp32-devkitc", "esp32", 4u),
	ESP32("esp32-cam", "esp32", 4u),
	ESP32("heltec-wifi-lora-32", "esp32", 4u),
	ESP32("heltec-wifi-lora-32-v2", "esp32", 8u),
	ESP32("ttgo-lora32", "esp32", 4u),
	ESP32("m5stack-core", "esp32", 16u),
	ESP_XT("esp32s3", "esp32s3", 0u),
	ESP_XT("esp32-s3-devkitc-1", "esp32s3", 8u),
	ESP_XT("heltec-wifi-lora-32-v3", "esp32s3", 8u),
	ESP_XT("xiao-esp32s3", "esp32s3", 8u),
	ESP_XT("lilygo-t-display-s3", "esp32s3", 16u),
	ESP_XT("lilygo-t3-s3", "esp32s3", 4u),
	ESP_RV("esp32c3", "esp32c3", 0u, 0u),
	ESP_RV("esp32-c3-devkitm-1", "esp32c3", 4u, 0u),
	ESP_RV("xiao-esp32c3", "esp32c3", 4u, 0u),
	ESP_RV("esp32c5", "esp32c5", 0u, 0x2000u),
	ESP_RV("esp32c6", "esp32c6", 0u, 0u),
	ESP_RV("esp32-c6-devkitc-1", "esp32c6", 8u, 0u),
	ESP_RV("xiao-esp32c6", "esp32c6", 4u, 0u),
	ESP_RV(WAVESHARE_LCD, "esp32c6", 4u, 0u),
	ESP_RV("esp32c61", "esp32c61", 0u, 0u),
	ESP_RV("esp32h2", "esp32h2", 0u, 0u),
	ESP_RV("esp32-h2-devkitm-1", "esp32h2", 4u, 0u),
	ESP_RV("esp32p4", "esp32p4", 0u, 0x2000u),
	ESP8266("esp8266", 0u),
	ESP8266("esp-01", 1u),
	ESP8266("nodemcu-v2", 4u),
	ESP8266("d1-mini", 4u),
	ESP_RV("esp32-p4-function-ev-board", "esp32p4", 16u, 0x2000u),
};

static int is_esp(const board *b)
{
	return b != NULL && strcmp(b->load, ESP_LOAD) == 0;
}

static int is_esp8266(const board *b)
{
	return is_esp(b) && strcmp(b->chip, "esp8266") == 0;
}

/* The ESP8266's boot ROM, which `hull esp fetch` puts there, or the user
 * read off a chip: $XDG_DATA_HOME/hull/esp8266-rom.bin, 64 kB, into `out`.
 * 0, or -1 where there is none, and the firmware is started without. */
static int esp8266_rom(char *out, size_t cap)
{
	const char *data = getenv("XDG_DATA_HOME");
	const char *home = getenv("HOME");
	struct stat is;
	int         n;

	if (data != NULL && data[0] == '/')
		n = snprintf(out, cap, "%s/hull/esp8266-rom.bin", data);
	else
		n = snprintf(out, cap, "%s/.local/share/hull/esp8266-rom.bin", home != NULL ? home : "");
	if (n > 0 && (size_t)n < cap && stat(out, &is) == 0 && is.st_size == 65536)
		return 0;
	/* Else the one the hull-esp-qemu package carries, beside hull. */
	return hull_esp8266_packaged_rom(out, cap) == 0 && stat(out, &is) == 0 && is.st_size == 65536 ? 0 : -1;
}

/* The boards with an SX1276 on VSPI, NSS on GPIO 18, NRESET on 14 and DIO0
 * on 26: a Heltec WiFi LoRa 32 (V1 and V2) and a TTGO LoRa32. A V3's
 * radio is an SX1262, which is not modelled. */
static int has_sx1276(const board *b)
{
	static const char *const names[] = { "heltec-wifi-lora-32", "heltec-wifi-lora-32-v2",
	                                     "ttgo-lora32", "lilygo-t3-s3",
	                                     "heltec-wifi-lora-32-v3" };

	for (unsigned i = 0u; b != NULL && i < sizeof names / sizeof names[0]; i++)
		if (strcmp(b->name, names[i]) == 0)
			return 1;
	return 0;
}

/* The boards an nRF24L01+ module is wired to as RF24's ESP32 examples
 * wire one (engine/esp-lora.patch's esp32.c): VSPI, CSN on GPIO 5, CE on
 * 4, IRQ on 16 -- the plain ESP32 and its DevKitC. The LoRa boards'
 * VSPI and pins are their SX1276's, an ESP32-CAM's GPIO 4 its flash LED
 * and its VSPI pins its SD card's. */
static int takes_nrf24(const board *b)
{
	return b != NULL && (strcmp(b->name, "esp32") == 0 || strcmp(b->name, "esp32-devkitc") == 0);
}

/* The board `name` names, or NULL for a PC's machine type. */
static const board *board_named(const char *name)
{
	for (size_t i = 0u; name != NULL && i < sizeof boards / sizeof boards[0]; i++)
		if (strcmp(boards[i].name, name) == 0)
			return &boards[i];
	return NULL;
}

/* Whether the machine is a board on qemu, which is given a second serial
 * port for its second UART; s51's 8051 and a PC are given one. */
static int has_second_uart(const hull_machine *m)
{
	const board *b = m->box ? NULL : board_named(m->machine_type);

	return b != NULL && strncmp(b->emulator, "qemu-", 5u) == 0;
}

/* Whether the machine is a PowerPC Mac -- mac99, a G4 as Mac OS X 10.x
 * ran on, or g3beige -- on qemu-system-ppc under TCG, OpenBIOS its
 * firmware, rather than a PC. */
static int is_mac(const char *machine_type)
{
	return machine_type != NULL &&
	       (strcmp(machine_type, "mac99") == 0 || strcmp(machine_type, "g3beige") == 0);
}

/* One of Debian's emulators, `name`, where installed, else from the
 * package, `package`, that `make qemu-ppc` or `qemu-mips` unpacks into the
 * user's cache, as a ppc64le vm finds its own (engine/qemu.c). 0, or -1
 * where neither is there. */
static int debian_emulator(const char *package, const char *name, char *out, size_t cap)
{
	const char *cache = getenv("XDG_CACHE_HOME");
	const char *home = getenv("HOME");

	snprintf(out, cap, "/usr/bin/%s", name);
	if (access(out, X_OK) == 0)
		return 0;
	if (cache != NULL && cache[0] == '/')
		snprintf(out, cap, "%s/hull/%s/usr/bin/%s", cache, package, name);
	else if (home != NULL && home[0] == '/')
		snprintf(out, cap, "%s/.cache/hull/%s/usr/bin/%s", home, package, name);
	return access(out, X_OK) == 0 ? 0 : -1;
}

static int mac_emulator(char *out, size_t cap)
{
	return debian_emulator("qemu-system-ppc", "qemu-system-ppc", out, cap);
}

static const hull_host_ops *host;

static hull_status fail(hull_error *error, hull_status code, const char *detail)
{
	if (error != NULL) {
		error->code           = code;
		error->detail         = detail;
		error->runtime_detail = NULL;
	}
	return code;
}

static void release(hull_machine *m)
{
	for (unsigned i = 0u; i < m->media_count; i++) {
		/* A reassembled image VirtualBox was given by name, taken away with
		 * its directory. */
		if (m->media[i].named && m->media[i].path != NULL) {
			char *slash = strrchr(m->media[i].path, '/');

			unlink(m->media[i].path);
			if (slash != NULL) {
				*slash = '\0';
				rmdir(m->media[i].path);
			}
		}
		free(m->media[i].path);
		free(m->media[i].collection);
		if (m->media[i].fd >= 0)
			close(m->media[i].fd);
		if (m->media[i].nbd > 0)
			close(m->media[i].nbd);
		if (m->media[i].serving)
			pthread_join(m->media[i].server, NULL);
		free(m->media[i].writes.written);
		hull_media_map_close(m->media[i].map != NULL ? m->media[i].map : m->media[i].writes.map);
	}
	for (unsigned i = 0u; i < m->segment_count; i++) {
		free(m->segment[i]);
		if (m->segment_fd[i] >= 0)
			close(m->segment_fd[i]);
	}
	for (unsigned i = 0u; i < m->line_count; i++) {
		free(m->line[i]);
		if (m->line_fd[i] >= 0)
			close(m->line_fd[i]);
	}
	free(m->ssh_dir);
	free(m->memory);
	free(m->cpus);
	free(m->machine_type);
	free(m->vga);
	free(m->cpu);
	free(m->state);
	free(m->efuse);
	free(m->accel);
	free(m->sound);
	free(m->audio_log);
	free(m->audio_record);
	free(m->firmware);
	free(m->nic);
	free(m->lora);
	free(m->nrf24);
	free(m->speaker);
	for (unsigned i = 0u; i < 2u; i++) {
		free(m->can[i]);
		if (m->can_fd[i] >= 0)
			close(m->can_fd[i]);
	}
	free(m->microphone);
	free(m->wifi_air);
	free(m->ble_air);
	free(m->nand_image);
	free(m->card.image);
	free(m->stop_says);
	free(m->kernel);
	free(m->wifi_ssid);
	free(m->initrd);
	free(m->append);
	free(m->dtb);
	free(m->wifi_password);
	free(m->station_password);
	free(m->station_ssid);
	free(m->wifi_security);
	free(m->smc);
	if (m->lora_fd >= 0)
		close(m->lora_fd);
	if (m->nrf24_fd >= 0)
		close(m->nrf24_fd);
	if (m->usb_fd >= 0)
		close(m->usb_fd);
	if (m->usb_peer >= 0)
		close(m->usb_peer);
	if (m->wifi_air_fd >= 0)
		close(m->wifi_air_fd);
	if (m->ble_air_fd >= 0)
		close(m->ble_air_fd);
	hull_hostdev_unclaim(m);
	free(m->box_machine);
	free(m->box_cpu);
	free(m->box_video);
	free(m->box_sound);
	free(m->name);
	free(m->display);
	free(m->xauthority);
	if (m->out >= 0)
		close(m->out);
	if (m->err >= 0)
		close(m->err);
	if (m->input >= 0)
		close(m->input);
	if (m->monitor >= 0)
		close(m->monitor);
	if (m->serial2 >= 0)
		close(m->serial2);
	free(m->second_said);
	if (m->serial2_peer >= 0)
		close(m->serial2_peer);
	pthread_mutex_destroy(&m->monitor_lock);
	pthread_mutex_destroy(&m->usb_lock);
	pthread_mutex_destroy(&m->lock);
	pthread_cond_destroy(&m->done_cond);
	pthread_cond_destroy(&m->power_changed);
	free(m);
}

/* $XDG_CACHE_HOME/hull, or ~/.cache/hull, made: on disk, since a machine's
 * disks are too large for the runtime directory's memory. */
static const char *make_cache(hull_machine *m)
{
	const char *cache = getenv("XDG_CACHE_HOME");
	const char *home = getenv("HOME");
	char        parent[4000];

	if (cache != NULL && cache[0] != '\0')
		snprintf(parent, sizeof parent, "%s", cache);
	else if (home != NULL && home[0] != '\0')
		snprintf(parent, sizeof parent, "%s/.cache", home);
	else
		return "neither XDG_CACHE_HOME nor HOME names a place for the machine's disks";
	snprintf(m->cache, sizeof m->cache, "%s/hull", parent);
	if ((mkdir(parent, 0700) != 0 && errno != EEXIST) ||
	    (mkdir(m->cache, 0700) != 0 && errno != EEXIST))
		return "the cache directory for the machine's disks cannot be made";
	return NULL;
}

/* A file of this run's directory. */
/* A file of the run directory, into a buffer of the calling thread's own:
 * each machine prepares its state on its own thread, and two starting at
 * once wrote each other's paths into one static buffer, an ESP32's flash
 * then copied for, or booted from, another machine's directory. */
static const char *run_file(const hull_machine *m, const char *name)
{
	static __thread char path[4400];

	snprintf(path, sizeof path, "%s/%s", m->run_state, name);
	return path;
}

/* A file of the machine's state: its (state DIR) where it writes in place,
 * (mutable direct), as its disk is written; else the run's copy, which
 * goes with it as a disk's snapshot does. */
static const char *state_file(const hull_machine *m, const char *name)
{
	static __thread char path[4400];

	snprintf(path, sizeof path, "%s/%s", m->state != NULL && m->direct ? m->state : m->run_state,
	         name);
	return path;
}

static int copy_file(const char *from, const char *to)
{
	char    buffer[65536];
	ssize_t n;
	int     in = open(from, O_RDONLY | O_CLOEXEC);
	int     out = in >= 0 ? open(to, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600) : -1;
	int     good = in >= 0 && out >= 0;

	while (good && (n = read(in, buffer, sizeof buffer)) > 0)
		good = write(out, buffer, (size_t)n) == n;
	if (in >= 0)
		close(in);
	if (out >= 0 && close(out) != 0)
		good = 0;
	return good ? 0 : -1;
}

/* Espressif's qemu for board `b`, the fetched one's path into `out`. 0, or
 * -1 where it is not fetched. */
static int esp_emulator(const board *b, char *out, size_t cap)
{
	char relative[64];

	snprintf(relative, sizeof relative, "qemu/bin/%s", b->emulator);
	return hull_esp_file(relative, out, cap) == 0 ? access(out, X_OK) : -1;
}

/* The qemu an ESP32 with a LoRa radio runs on: Espressif's, built from its
 * source with hull's engine/esp-lora.patch by `make esp-qemu-lora`: where
 * HULL_ESP_LORA_QEMU names it, else the user's cache's where it is no older
 * than the hull-esp-qemu package's, else the package's (hull_esp_own,
 * engine/esp.h). Its ROMs are the release's. 0, or -1 where it is not
 * there. */
static int esp_lora_emulator(char *out, size_t cap)
{
	return hull_esp_own("qemu-system-xtensa", out, cap, NULL, 0u);
}

/* The same build's qemu for another processor, `name`. */
static int esp_lora_beside(const char *name, char *out, size_t cap)
{
	return hull_esp_own(name, out, cap, NULL, 0u);
}

/* An STM32 whose own flash hull's build programs and erases, as ST's
 * controller does (hw/arm/stm32_flash.c); any other qemu's is read-only. */
static int is_stm32_flash(const board *b)
{
	return b != NULL && (strcmp(b->name, "stm32vldiscovery") == 0 || strcmp(b->name, "bluepill") == 0 ||
	                     strcmp(b->name, "b-l475e-iot01a") == 0);
}

/* The Blue Pill, an STM32F103C8, which has a CAN controller and which no
 * qemu but hull's has. */
static int is_stm32f103(const board *b)
{
	return b != NULL && strcmp(b->name, "bluepill") == 0;
}

/* An STM32F1's board, whose I2C1, I2C2, GPIO, AFIO, EXTI and ADC1 hull's
 * build has (hw/arm/stm32f1_i2c.c, stm32f1_adc.c), and so its (i2c ...),
 * `pin` and `adc`. */
static int is_stm32f1(const board *b)
{
	return is_stm32f103(b) || (b != NULL && strcmp(b->name, "stm32vldiscovery") == 0);
}

/* The STM32L475's, whose SPI, I2C and DMA hull's build has
 * (hw/arm/stm32l4_bus.c), and so its (i2c ...), (spi ...) and `pulses`. */
static int is_stm32l4(const board *b)
{
	return b != NULL && strcmp(b->name, "b-l475e-iot01a") == 0;
}

/* Whether (memory ...) says something of a board: a Malta's RAM, or the
 * PSRAM beside an ESP32 or ESP32-S3, which qemu gives none unasked. */
static int takes_memory(const board *b)
{
	return b->chip != NULL && (strcmp(b->chip, "malta") == 0 || strcmp(b->chip, "esp32") == 0 ||
	                           strcmp(b->chip, "esp32s3") == 0);
}

static int psram_size(const board *b, unsigned mib)
{
	return mib == 2u || mib == 4u ||
	       (strcmp(b->chip, "esp32") != 0 && (mib == 8u || mib == 16u || mib == 32u));
}

/* Whether the machine's card is one of the chip's own that hull's build alone
 * has: its WiFi, or an ESP32's Ethernet MAC. */
static int esp_chip_card(const hull_machine *m)
{
	return m->nic != NULL && (strcmp(m->nic, "wifi") == 0 || strcmp(m->nic, "emac") == 0);
}

/* A board of the MT7628, which hull has in its own build of qemu. */
static int is_mt7628(const board *b)
{
	return b != NULL && b->nic != NULL && strcmp(b->nic, "mt7628") == 0;
}

/* An Arduino, whose EEPROM, 8-bit timers, pins, watchdog and SPM are in
 * hull's build alone (hw/avr/atmega_parts.c), so that is taken where it is. */
static int is_arduino(const board *b)
{
	return b != NULL && strcmp(b->emulator, "qemu-system-avr") == 0;
}

/* An ATmega328P's Arduino, whose pin 2 is INT0, where an ENC28J60's INT goes. */
static int takes_enc28j60(const board *b)
{
	return b != NULL && (strcmp(b->name, "arduino-uno") == 0 || strcmp(b->name, "arduino-duemilanove") == 0);
}

static int has_i2s(const board *b);

/* The boards with a CAN controller here: an ESP's own, an STM32F103's or
 * L475's, and an MCP2515 wired to an Uno as an ENC28J60 is. */
static int has_can(const board *b)
{
	return has_i2s(b) || is_stm32l4(b) || is_stm32f103(b) || takes_enc28j60(b);
}

/* Whether an arm64 PC's variable store, a pflash, is to be cut or damaged,
 * now or, with a (seed N) alone, by `power_cut N` as it runs: hull's build of
 * qemu does it and the host's does not. */
static int arm_pflash_faults(const hull_machine *m)
{
	return m->arm64 && (m->power_cut > 0 || m->flash_faults[0] != '\0' || m->seeded);
}

/* hull's build for any of these boards, where it is there: of the release's
 * own source and more of the chips in it, sleep among it, so it is taken
 * before the release's. */
static const char *esp_own_name(const board *b)
{
	return strcmp(b->emulator, "qemu-system-riscv32") == 0 ? "qemu-system-riscv32" :
	       is_stm32_flash(b) ? "qemu-system-aarch64" :
	       is_arduino(b) ? "qemu-system-avr" :
	       is_mt7628(b) ? "qemu-system-mipsel" : "qemu-system-xtensa";
}

static int esp_own_emulator(const board *b, char *out, size_t cap)
{
	return hull_esp_own(esp_own_name(b), out, cap, NULL, 0u);
}

/* The RISC-V chips with a WiFi here, whose efuses are laid out alike. */
static int esp_riscv_wifi(const board *b)
{
	return strcmp(b->chip, "esp32c3") == 0 || strcmp(b->chip, "esp32c6") == 0;
}

/* The chips whose eFuses hull lays out itself (esp_efuse). */
static int has_efuse_file(const board *b)
{
	return esp_riscv_wifi(b) || strcmp(b->chip, "esp32") == 0 || strcmp(b->chip, "esp32s3") == 0;
}

/* The chips whose I2S, PWM and RMT are modelled. */
static int has_i2s(const board *b)
{
	return b != NULL && b->chip != NULL && (strcmp(b->chip, "esp32") == 0 || strcmp(b->chip, "esp32c3") == 0 ||
	                                        strcmp(b->chip, "esp32c6") == 0 || strcmp(b->chip, "esp32s3") == 0);
}

/* Whether the board's chip has WiFi here: the ESP32's and the C3's,
 * lcgamboa's, and the C6's, the S3's and the ESP8266's, on his access point. */
static int esp_wifi_chip(const board *b)
{
	return b != NULL && b->chip != NULL && (strcmp(b->chip, "esp32") == 0 ||
	                                          strcmp(b->chip, "esp32s3") == 0 ||
	                                          is_esp8266(b) || esp_riscv_wifi(b));
}

/* qemu for a board with WiFi: the RISC-V build or the ESP32's. */
static int esp_wifi_emulator(const board *b, char *out, size_t cap)
{
	return esp_riscv_wifi(b) ? esp_lora_beside("qemu-system-riscv32", out, cap) : esp_lora_emulator(out, cap);
}

/*
 * What esptool.py and a module's maker do to an ESP8266's flash, done to the
 * run's copy: the image's header says how large the flash is, where its SDK
 * looks for its settings and leaves the rest alone, and a build's says 1 MB
 * or less; and 16 kB below that end are the radio's constants, without which
 * the SDK restarts for ever. Those here are its version, 5 and 8, and a 26
 * MHz crystal, the rest 0, there being no radio. They are not written where
 * the image has its own, nor where it has a partition table: the RTOS SDK's
 * firmware brings its constants, and its settings may be there. 0, or -1.
 */
static int esp8266_flash(const char *path)
{
	uint8_t     header[4];
	uint8_t     constants[128] = { 0 };
	uint8_t     there[sizeof constants];
	uint8_t     table[2];
	struct stat is;
	off_t       at;
	int         good = -1;
	int         fd = open(path, O_RDWR | O_CLOEXEC);

	if (fd < 0)
		return -1;
	constants[0] = 5u;
	constants[1] = 8u;
	constants[48] = 1u;
	if (fstat(fd, &is) == 0 && pread(fd, header, sizeof header, 0) == (ssize_t)sizeof header) {
		/* The size is the upper half of the fourth byte: 2 is 1 MB, 3 is
		 * 2 MB, 4 is 4, and 8 and 9 are 8 and 16. */
		unsigned code = is.st_size >> 20 == 1 ? 2u : is.st_size >> 20 == 2 ? 3u : is.st_size >> 20 == 4 ? 4u :
		                is.st_size >> 20 == 8 ? 8u : 9u;

		header[3] = (uint8_t)(code << 4 | (header[3] & 0xfu));
		at = is.st_size - 0x4000;
		if (pwrite(fd, header, sizeof header, 0) == (ssize_t)sizeof header &&
		    pread(fd, there, sizeof there, at) == (ssize_t)sizeof there &&
		    pread(fd, table, sizeof table, 0x8000) == (ssize_t)sizeof table) {
			good = table[0] == 0xaau && table[1] == 0x50u;
			for (unsigned i = 0u; i < sizeof there; i++)
				if (there[i] != 0xffu)
					good = 1;
			if (good == 0 && pwrite(fd, constants, sizeof constants, at) != (ssize_t)sizeof constants)
				good = -1;
		}
	}
	if (close(fd) != 0)
		good = -1;
	return good < 0 ? -1 : 0;
}

/* Whether (efuse FILE) says that the flash is encrypted: an odd number of the
 * bits that count it, an ESP32's FLASH_CRYPT_CNT or the others' SPI_BOOT_CRYPT_CNT. */
static int esp_encrypted(const hull_machine *m, const board *b)
{
	uint8_t  word[4];
	int      esp32 = strcmp(b->chip, "esp32") == 0;
	int      in = m->efuse != NULL ? open(m->efuse, O_RDONLY | O_CLOEXEC) : -1;
	unsigned count = 0u;

	if (in < 0)
		return 0;
	if (pread(in, word, sizeof word, esp32 ? 0 : 8) == (ssize_t)sizeof word)
		count = esp32 ? (unsigned)(word[2] >> 4 | (word[3] & 7u) << 4) : (unsigned)(word[2] >> 2 & 7u);
	close(in);
	return __builtin_popcount(count) % 2;
}

/* The board's flash: the user's image itself under (mutable direct). */
static const char *esp_flash_file(const hull_machine *m)
{
	return m->direct ? m->media[0].path : run_file(m, "flash.bin");
}

/*
 * An ESP32's flash for this run: the firmware, a whole flash image, copied
 * into the run directory and filled out with erased flash, 0xff, to the
 * board's size, or for a bare chip to the smallest of 4, 8 and 16 MB that
 * holds it -- qemu takes those sizes alone, and the firmware writes to its
 * flash, which must not be the user's file but under (mutable direct),
 * where it is that and keeps what was written. Refused where the image is no
 * whole flash, its bootloader's 0xe9 not where the chip's ROM reads it: an
 * application's .bin alone, the commonest mistake. 0, or -1 with m->why.
 */
static int esp_flash(hull_machine *m, const board *b)
{
	/* The thread's own: two boards' flashes are made at once, and one
	 * buffer filled with 0xff for one board's padding erased the other's
	 * bootloader as it was copied, "invalid header: 0xffffffff". */
	static __thread uint8_t buffer[65536];
	unsigned       mb = b->flash;
	struct stat    is;
	uint8_t        magic = 0u;
	off_t          size;
	int            in;
	int            out;
	int            good = 0;

	if ((in = open(m->media[0].path, O_RDONLY | O_CLOEXEC)) < 0 || fstat(in, &is) != 0) {
		snprintf(m->why, sizeof m->why, "the firmware cannot be read: %s\n", strerror(errno));
		if (in >= 0)
			close(in);
		return -1;
	}
	if (pread(in, &magic, 1u, (off_t)b->boot) != 1 || (magic != 0xe9u && !esp_encrypted(m, b))) {
		close(in);
		snprintf(m->why, sizeof m->why, "the firmware is not a whole flash image for %s: its "
		         "bootloader is read at 0x%x, which holds no image; esptool.py merge_bin makes "
		         "one from the bootloader, partition table and application\n", b->chip, b->boot);
		return -1;
	}
	if (mb == 0u)
		for (mb = 4u; mb < 16u && is.st_size > (off_t)mb << 20; mb *= 2u)
			;
	size = (off_t)mb << 20;
	if (is.st_size > size) {
		close(in);
		snprintf(m->why, sizeof m->why, "the firmware is larger than the %u MB flash of %s\n",
		         mb, b->name);
		return -1;
	}
	/* Under (mutable direct) nothing is copied, and the image grows to the
	 * flash's size, erased, once. */
	out = m->direct ? open(esp_flash_file(m), O_WRONLY | O_APPEND | O_CLOEXEC)
	                : open(esp_flash_file(m), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (out < 0 && m->direct) {
		snprintf(m->why, sizeof m->why, "the firmware under (mutable direct) is the board's flash, and cannot be "
		         "written: %s\n", strerror(errno));
		close(in);
		return -1;
	}
	if (out >= 0) {
		ssize_t got = 0;
		off_t   at = m->direct ? is.st_size : 0;

		while (!m->direct && (got = read(in, buffer, sizeof buffer)) > 0 && write(out, buffer, (size_t)got) == got)
			at += got;
		memset(buffer, 0xff, sizeof buffer);
		while (got == 0 && at < size) {
			size_t n = size - at < (off_t)sizeof buffer ? (size_t)(size - at) : sizeof buffer;

			if (write(out, buffer, n) != (ssize_t)n)
				break;
			at += (off_t)n;
		}
		good = got == 0 && at == size;
		if (close(out) != 0)
			good = 0;
	}
	close(in);
	if (good && is_esp8266(b) && esp8266_flash(esp_flash_file(m)) != 0)
		good = 0;
	if (!good) {
		snprintf(m->why, sizeof m->why, "the board's flash could not be made%s\n",
		         m->direct ? "" : " in the run directory");
		return -1;
	}
	return 0;
}

/*
 * A W25N01GV's cells for this run, (nand ...): its (image ...), copied and
 * filled out with erased cells, 0xff, or all erased. 2112 bytes a page,
 * the 2048 of its data and the 64 of its spare area, 65536 pages: as a
 * dump of the chip is laid out, and as qemu's model reads it. 0, or -1
 * with m->why.
 */
#define NAND_SIZE ((off_t)2112 * 64 * 1024)
static int esp_nand(hull_machine *m)
{
	static __thread uint8_t buffer[65536];
	int     in = -1;
	int     out;
	off_t   at = 0;
	ssize_t got = 0;
	int     good;

	if (m->nand_image != NULL && (in = open(m->nand_image, O_RDONLY | O_CLOEXEC)) < 0) {
		snprintf(m->why, sizeof m->why, "the NAND's image %s cannot be read: %s\n", m->nand_image,
		         strerror(errno));
		return -1;
	}
	if ((out = open(run_file(m, "nand.bin"), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600)) < 0) {
		snprintf(m->why, sizeof m->why, "the board's NAND could not be made in the run directory: %s\n",
		         strerror(errno));
		if (in >= 0)
			close(in);
		return -1;
	}
	while (in >= 0 && (got = read(in, buffer, sizeof buffer)) > 0 && at + got <= NAND_SIZE &&
	       write(out, buffer, (size_t)got) == got)
		at += got;
	if (in >= 0 && got != 0) {
		snprintf(m->why, sizeof m->why, "the NAND's image %s is larger than the W25N01GV's %lld bytes, "
		         "2112 a page, or cannot be copied\n", m->nand_image, (long long)NAND_SIZE);
		close(in);
		close(out);
		return -1;
	}
	memset(buffer, 0xff, sizeof buffer);
	while (at < NAND_SIZE) {
		size_t n = NAND_SIZE - at < (off_t)sizeof buffer ? (size_t)(NAND_SIZE - at) : sizeof buffer;

		if (write(out, buffer, n) != (ssize_t)n)
			break;
		at += (off_t)n;
	}
	good = at == NAND_SIZE;
	if (in >= 0)
		close(in);
	if (close(out) != 0 || !good) {
		snprintf(m->why, sizeof m->why, "the board's NAND could not be made in the run directory\n");
		return -1;
	}
	return 0;
}

/*
 * The run's SD card. An image of a whole number of 512 KiB is used as it is,
 * (mutable direct) written and else beneath an overlay of the run's; one that
 * is not, or has a larger (size ...), is copied into the run directory, only
 * where it holds something, with zeros after it, as is one of zeros alone. On
 * the SDMMC's pins it is qemu's own card, whose size is a power of two.
 * 0, or -1 with m->why.
 */
static int make_card(hull_machine *m)
{
	sd_card    *c = &m->card;
	struct stat st = { 0 };
	uint64_t    size = c->size;
	int         in = -1;
	int         out;
	int         good = 1;

	if (c->image != NULL && ((in = open(c->image, O_RDONLY | O_CLOEXEC)) < 0 || fstat(in, &st) != 0 ||
	                         !S_ISREG(st.st_mode))) {
		snprintf(m->why, sizeof m->why, "the SD card's image %s cannot be read: %s\n", c->image,
		         in < 0 ? strerror(errno) : "it is no file");
		if (in >= 0)
			close(in);
		return -1;
	}
	if (size != 0u && (uint64_t)st.st_size > size) {
		snprintf(m->why, sizeof m->why, "the SD card's image %s, %lld bytes, is larger than its (size ...)\n",
		         c->image, (long long)st.st_size);
		close(in);
		return -1;
	}
	size = (size > (uint64_t)st.st_size ? size : (uint64_t)st.st_size) + CARD_UNIT - 1u;
	size -= size % CARD_UNIT;
	while (c->spi == SDMMC && (size & (size - 1u)) != 0u)
		size += size & (0u - size);
	c->copied = c->image == NULL || size != (uint64_t)st.st_size;
	c->size = size;
	if (size == 0u || size > (uint64_t)2 << 40 || (c->copied && m->direct)) {
		snprintf(m->why, sizeof m->why, size == 0u ? "the SD card's image %s is empty: (size \"64M\") beside it says how "
		         "large the card is\n" : m->direct && c->copied ? "(mutable direct) writes the SD card's own image, %s, "
		         "which is to be a whole number of 512 KiB, a power of two on sdmmc, and the card's (size ...) if it has "
		         "one\n" :
		         "the SD card of %s would be larger than 2 TiB\n", c->image != NULL ? c->image : "(image FILE)");
		if (in >= 0)
			close(in);
		return -1;
	}
	if (!c->copied) {
		close(in);
		return 0;
	}
	if ((out = open(run_file(m, "card.img"), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600)) < 0)
		good = 0;
	for (off_t at = 0, end; good && in >= 0 && (at = lseek(in, at, SEEK_DATA)) >= 0; at = end) {
		static __thread uint8_t buffer[65536];

		if ((end = lseek(in, at, SEEK_HOLE)) < 0)
			good = 0;
		while (good && at < end) {
			const ssize_t got = pread(in, buffer, end - at < (off_t)sizeof buffer ? (size_t)(end - at) :
			                          sizeof buffer, at);

			if (got <= 0 || pwrite(out, buffer, (size_t)got, at) != got)
				good = 0;
			at += got;
		}
	}
	if (good && ftruncate(out, (off_t)size) != 0)
		good = 0;
	if (out >= 0 && close(out) != 0)
		good = 0;
	if (in >= 0)
		close(in);
	if (!good) {
		snprintf(m->why, sizeof m->why, "the SD card could not be made in the run directory: %s\n", strerror(errno));
		return -1;
	}
	return 0;
}

/* The ESP32 ROM's CRC-8 of a MAC, which ESP-IDF checks the efuse's
 * against: Dallas's, reflected, 0x8c. */
static uint8_t esp_mac_crc(const uint8_t mac[6])
{
	uint8_t crc = 0u;

	for (unsigned i = 0u; i < 6u; i++) {
		crc ^= mac[i];
		for (unsigned bit = 0u; bit < 8u; bit++)
			crc = (crc & 1u) != 0u ? (uint8_t)((crc >> 1) ^ 0x8cu) : (uint8_t)(crc >> 1);
	}
	return crc;
}

/*
 * An ESP32's efuse for this run, efuse.bin: its factory MAC, which the
 * WiFi station takes, the machine's own as its Ethernet's is. Without
 * one Espressif's qemu gives a blank efuse, a MAC of zeros, which slirp
 * answers but which every board shares: two on one segment each sent
 * from 00:00:00:00:00:00, and the second's ARP reply went to itself.
 * An ESP32's 124 bytes are the efuse's read registers in order, BLK0's
 * seven words then BLK1 to 3; the MAC is BLK0's bits 32 to 79, its bytes
 * the other way round, the ROM's CRC-8 of it at 80. A C3's are qemu's
 * ESPEfuseBlocks, 336 bytes: BLK0's six words, then BLK1, whose first 48
 * bits are the MAC the same way round, no CRC; and the chip revision v0.3
 * qemu sets where it is given no file, which ESP-IDF 5 requires of a C3. A
 * C6's and an S3's are the same without. No efuse block version: from 1.1 it
 * says that the factory calibrated the ADC and the thermometer, whose zeros
 * ESP-IDF then takes for measured, each reading some 960 steps short.
 * Given (efuse FILE) they are the file's, with only what a chip leaves its
 * factory with put in where the file has zeros. Under (mutable direct) the
 * file is used itself, so what the firmware burns stays burned; else a copy
 * of it. 0, or -1 with m->why.
 */
static int esp_efuse(hull_machine *m, const board *b)
{
	uint8_t efuse[336] = { 0 };
	size_t  size = 124u;
	uint8_t mac[6];
	size_t  mac_at = 4u;
	int     out;
	int     good;

	if (esp_riscv_wifi(b) || strcmp(b->chip, "esp32s3") == 0) {
		size = sizeof efuse;
		mac_at = 24u;
	}
	if (m->efuse != NULL) {
		uint8_t past;
		int     in = open(m->efuse, O_RDONLY | O_CLOEXEC);
		int     whole = in >= 0 && read(in, efuse, size) == (ssize_t)size && read(in, &past, 1u) == 0;

		if (in < 0)
			snprintf(m->why, sizeof m->why, "(efuse %.600s): %s\n", m->efuse, strerror(errno));
		else if (!whole)
			snprintf(m->why, sizeof m->why, "(efuse %.600s): a chip's eFuses here are a file of %zu bytes, its read "
			         "registers in order from BLOCK0's write-disable bits\n", m->efuse, size);
		if (in >= 0)
			close(in);
		if (!whole)
			return -1;
	}
	hull_access_segment_mac(m->address, m->segment_count > 0u ? m->segment[0] : "wifi", 0u, mac);
	for (unsigned i = 0u; i < 6u; i++)
		if (efuse[mac_at + i] != 0u)
			memset(mac, 0, sizeof mac);          /* the file has one: it stays */
	if (esp_riscv_wifi(b) || strcmp(b->chip, "esp32s3") == 0) {
		uint32_t revision = 3u << 18;   /* WAFER_VER_MINOR_LO */

		for (unsigned i = 0u; i < 6u; i++)
			efuse[24u + i] |= mac[5u - i];
		if (strcmp(b->chip, "esp32c3") == 0 && efuse[64] == 0u && memcmp(efuse + 36u, "\0\0\0", 4u) == 0)
			for (unsigned i = 0u; i < 4u; i++)
				efuse[36u + i] = (uint8_t)(revision >> (8u * i));
	} else if ((mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) != 0u) {
		for (unsigned i = 0u; i < 6u; i++)
			efuse[4u + i] = mac[5u - i];
		efuse[10] = esp_mac_crc(mac);
	}
	/* CK8M_FREQ, 80 for 8.0 MHz: the ROM measures the crystal by it, and
	 * takes one of 26 MHz where it is not burnt. */
	if (size == 124u && efuse[16] == 0u)
		efuse[16] = 80u;
	out = m->efuse != NULL && m->direct ? open(m->efuse, O_WRONLY | O_CLOEXEC)
	                                    : open(run_file(m, "efuse.bin"), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (out < 0 && m->efuse != NULL && m->direct) {
		snprintf(m->why, sizeof m->why, "(efuse %.600s) under (mutable direct): %s\n", m->efuse, strerror(errno));
		return -1;
	}
	if (out < 0) {
		snprintf(m->why, sizeof m->why, "the board's efuse could not be made in the run directory\n");
		return -1;
	}
	good = write(out, efuse, size) == (ssize_t)size;
	if (close(out) != 0 || !good) {
		snprintf(m->why, sizeof m->why, "the board's efuse could not be made in the run directory\n");
		return -1;
	}
	return 0;
}

/* The access point's name and password, a line each, for the emulator to
 * read: on its command line every user of the host could; then what hull's
 * station joins the board's own by, its password, the security and the name
 * it probes for where that one is hidden. 0, or -1 with m->why. */
static int esp_wifi_file(hull_machine *m)
{
	int out = open(run_file(m, "wifi.txt"), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	int good;

	if (out < 0) {
		snprintf(m->why, sizeof m->why, "the access point's file could not be made in the run directory\n");
		return -1;
	}
	good = dprintf(out, "%s\n%s\n%s\n%s\n%s\n", m->wifi_ssid != NULL ? m->wifi_ssid : "",
	               m->wifi_password != NULL ? m->wifi_password : "",
	               m->station_password != NULL ? m->station_password : "",
	               m->wifi_security != NULL ? m->wifi_security : "wpa2",
	               m->station_ssid != NULL ? m->station_ssid : "") > 0;
	if (close(out) != 0 || !good) {
		snprintf(m->why, sizeof m->why, "the access point's file could not be made in the run directory\n");
		return -1;
	}
	return 0;
}

/* The files swtpm keeps in its state directory, by name, for copying and
 * removing them. */
static const char *const tpm_files[] = { "tpm2-00.permall", ".lock" };

/* A flash of `size` bytes, erased. */
static int erased_file(const char *path, long size)
{
	char  part[4600];
	char  ones[65536];
	FILE *out;
	int   wrong = 0;

	snprintf(part, sizeof part, "%s.part", path);
	if ((out = fopen(part, "wbe")) == NULL)
		return -1;
	memset(ones, 0xff, sizeof ones);
	for (long at = 0; at < size && !wrong; at += (long)sizeof ones)
		wrong = fwrite(ones, 1u, sizeof ones, out) != sizeof ones;
	if (fclose(out) != 0 || wrong || rename(part, path) != 0) {
		unlink(part);
		return -1;
	}
	return 0;
}

/* A q35 on SeaBIOS, which leaves its chipset as reset as it wakes from S3
 * (engine/wake.asl): without that table its guest sleeps once, and then can
 * neither sleep nor power off. OVMF puts the chipset back itself. */
static int sleeps_once(const hull_machine *m)
{
	return m->machine_type != NULL && strcmp(m->machine_type, "q35") == 0 && m->firmware == NULL && !m->secure;
}

/*
 * The firmware's variables and the TPM's state for this run, the machine's
 * identity as its disk is, (state DIR) holding them across runs: a run
 * directory in the cache, and in it, or in DIR under (mutable direct),
 * OVMF_VARS.fd -- the DIR's, else a copy of Microsoft's enrolled store --
 * and tpm/; then swtpm, started on them. 0, or -1 with m->why.
 */
static int prepare_state(hull_machine *m)
{
	const board *b = board_named(m->machine_type);
	int          s51 = b != NULL && strcmp(b->emulator, "ucsim_51") == 0;
	char         template[4200];
	char         from[4400];
	char         to[4400];

	/* The release's own binary, or hull's build of it, which the
	 * hull-esp-qemu package carries without the release's. */
	if (is_esp(b) && esp_emulator(b, from, sizeof from) != 0 && esp_own_emulator(b, from, sizeof from) != 0) {
		snprintf(m->why, sizeof m->why, "%s runs on Espressif's qemu, which is not here: the "
		         "hull-esp-qemu package, or hull esp fetch\n", b->name);
		return -1;
	}
	if (b != NULL && b->chip != NULL && strcmp(b->chip, "malta") == 0 &&
	    debian_emulator("qemu-system-mips", b->emulator, from, sizeof from) != 0) {
		snprintf(m->why, sizeof m->why, "%s runs under Debian's qemu-system-mips, which is not installed: "
		         "`make qemu-mips` in hull's source unpacks it into the cache\n", b->name);
		return -1;
	}
	if ((m->speaker != NULL || m->microphone != NULL) && esp_own_emulator(b, from, sizeof from) != 0) {
		snprintf(m->why, sizeof m->why, "an I2S's sound needs Espressif's qemu built with hull's patch: "
		         "the hull-esp-qemu package, or `make esp-qemu-lora install-esp-qemu` in hull's source\n");
		return -1;
	}
	if ((m->can[0] != NULL || m->can[1] != NULL) && esp_own_emulator(b, from, sizeof from) != 0) {
		snprintf(m->why, sizeof m->why, "a board's (can NAME) needs Espressif's qemu built with hull's patch: "
		         "the hull-esp-qemu package, or `make esp-qemu-lora install-esp-qemu` in hull's source\n");
		return -1;
	}
	if (m->nrf24 != NULL && esp_lora_emulator(from, sizeof from) != 0) {
		snprintf(m->why, sizeof m->why, "an nRF24L01+ needs Espressif's qemu built with hull's "
		         "radios: the hull-esp-qemu package, or `make esp-qemu-lora install-esp-qemu` in hull's source\n");
		return -1;
	}
	if (m->lora != NULL && esp_lora_emulator(from, sizeof from) != 0) {
		snprintf(m->why, sizeof m->why, "a LoRa radio needs Espressif's qemu built with hull's "
		         "SX1276: the hull-esp-qemu package, or `make esp-qemu-lora install-esp-qemu` in hull's source\n");
		return -1;
	}
	if ((m->i2c_count > 0u || m->boot0 || m->hse != 0 || m->usb_host || m->slow_clock != 0 || m->efuse != NULL || m->power_cut > 0 || m->flash_faults[0] != '\0' || m->supply[0] != '\0' ||
	     m->ble_air != NULL) && b != NULL &&
	    esp_own_emulator(b, from, sizeof from) != 0) {
		snprintf(m->why, sizeof m->why, "(i2c ...), (spi ...), (boot0 true), (hse N), (usb host), (slow_clock N), (efuse FILE), (power_cut N) and a board's (bluetooth ...) need hull's own build of Espressif's "
		         "qemu: "
		         "the hull-esp-qemu package, or `make esp-qemu-lora install-esp-qemu` in hull's source\n");
		return -1;
	}
	if (m->onewire_count > 0u && esp_own_emulator(b, from, sizeof from) != 0) {
		snprintf(m->why, sizeof m->why, "(onewire ...) needs hull's own build of qemu: "
		         "the hull-esp-qemu package, or `make esp-qemu-lora install-esp-qemu` in hull's source\n");
		return -1;
	}
	if (m->card.name[0] != '\0' && m->card.spi != SDMMC && esp_own_emulator(b, from, sizeof from) != 0) {
		snprintf(m->why, sizeof m->why, "an SD card on a board's SPI needs hull's own build of qemu: "
		         "the hull-esp-qemu package, or `make esp-qemu-lora install-esp-qemu` in hull's source\n");
		return -1;
	}
	if (m->panel.kind[0] != '\0' && esp_own_emulator(b, from, sizeof from) != 0) {
		snprintf(m->why, sizeof m->why, "a board's colour display needs hull's own build of qemu: "
		         "the hull-esp-qemu package, or `make esp-qemu-lora install-esp-qemu` in hull's source\n");
		return -1;
	}
	if (arm_pflash_faults(m) && esp_lora_beside("qemu-system-aarch64", from, sizeof from) != 0) {
		snprintf(m->why, sizeof m->why, "(power_cut N) and (flash ...) of an arm64 PC's variables need hull's own "
		         "build of qemu: the hull-esp-qemu package, or `make esp-qemu-lora install-esp-qemu` in hull's source\n");
		return -1;
	}
	if (is_arduino(b) && (m->network || m->segment_count > 0u) && esp_own_emulator(b, from, sizeof from) != 0) {
		snprintf(m->why, sizeof m->why, "an Arduino's network, a W5500 or ENC28J60 on its SPI, needs hull's own build of qemu: "
		         "the hull-esp-qemu package, or `make esp-qemu-lora install-esp-qemu` in hull's source\n");
		return -1;
	}
	if (is_mt7628(b) && esp_own_emulator(b, from, sizeof from) != 0) {
		snprintf(m->why, sizeof m->why, "a LinkIt Smart 7688 is in hull's own build of qemu alone: "
		         "the hull-esp-qemu package, or `make esp-qemu-lora install-esp-qemu` in hull's source\n");
		return -1;
	}
	if (is_stm32f103(b) && esp_own_emulator(b, from, sizeof from) != 0) {
		snprintf(m->why, sizeof m->why, "a Blue Pill, an STM32F103C8, is in hull's own build of qemu alone: "
		         "the hull-esp-qemu package, or `make esp-qemu-lora install-esp-qemu` in hull's source\n");
		return -1;
	}
	if (is_esp8266(b) && esp_lora_emulator(from, sizeof from) != 0) {
		snprintf(m->why, sizeof m->why, "an ESP8266 is in hull's own build of Espressif's qemu alone: "
		         "the hull-esp-qemu package, or `make esp-qemu-lora install-esp-qemu` in hull's source\n");
		return -1;
	}
	if (esp_chip_card(m) && b != NULL && esp_wifi_emulator(b, from, sizeof from) != 0) {
		snprintf(m->why, sizeof m->why, "an ESP32's WiFi or (nic emac) needs Espressif's qemu built with hull's "
		         "patch: the hull-esp-qemu package, or `make esp-qemu-lora install-esp-qemu` in hull's source\n");
		return -1;
	}
	/* Which of hull's builds the board runs on, and why, said once as it
	 * starts: a cache build and the package's are both called qemu. */
	if (b != NULL && (is_esp(b) || is_stm32_flash(b) || is_arduino(b) || is_mt7628(b))) {
		char why[2600];

		if (hull_esp_own(esp_own_name(b), from, sizeof from, why, sizeof why) == 0) {
			host->log(m->core, strstr(why, "refused") != NULL ? 2 : 6, why);
		} else if (is_esp(b) && esp_emulator(b, from, sizeof from) == 0) {
			snprintf(why, sizeof why, "%.2400s chosen, Espressif's release: hull's build is not here", from);
			host->log(m->core, 6, why);
		}
	}
	/* A screen by VNC has its D-Bus display's monitor here too. */
	/* And the sound captures of an (audio ...) machine. */
	if (!m->secure && !m->arm64 && !m->tpm && !s51 && !is_esp(b) && !m->vnc && !m->local && !m->box &&
	    !m->audio_wanted && !sleeps_once(m) && m->card.name[0] == '\0')
		return 0;
	if (m->cache[0] == '\0' && make_cache(m) != NULL) {
		snprintf(m->why, sizeof m->why, "the cache directory for the machine's state cannot be made\n");
		return -1;
	}
	snprintf(template, sizeof template, "%s/pc-XXXXXX", m->cache);
	if (mkdtemp(template) == NULL) {
		snprintf(m->why, sizeof m->why, "the machine's run directory cannot be made\n");
		return -1;
	}
	if (m->tpm && strlen(template) > 90u) {
		rmdir(template);
		snprintf(m->why, sizeof m->why, "the machine's run directory cannot be made: the "
		         "cache's path is too long for a socket in it\n");
		return -1;
	}
	snprintf(m->run_state, sizeof m->run_state, "%s", template);
	m->run_state_made = 1;
	if (sleeps_once(m) && hull_access_wake_table(run_file(m, "wake.aml")) != 0) {
		snprintf(m->why, sizeof m->why, "the machine's ACPI table could not be written: %s\n", strerror(errno));
		return -1;
	}
	/* s51 reads Intel hex only from a file named .ihx, .hex or .ihex, and
	 * from any other name loads nothing and says nothing: the firmware is
	 * linked into the run directory by a name it reads. */
	if (s51) {
		if (m->media[0].path[0] != '/' ||
		    symlink(m->media[0].path, run_file(m, "firmware.ihx")) != 0) {
			snprintf(m->why, sizeof m->why, "the firmware could not be linked for s51\n");
			return -1;
		}
		return 0;
	}
	if (m->card.name[0] != '\0' && make_card(m) != 0)
		return -1;
	if (is_esp(b)) {
		if (esp_flash(m, b) != 0 || (m->nand && esp_nand(m) != 0))
			return -1;
		if (m->wifi_given && esp_wifi_file(m) != 0)
			return -1;
		return has_efuse_file(b) ? esp_efuse(m, b) : 0;
	}
	if (b != NULL && !m->audio_wanted)
		return 0;
	if (m->state != NULL && m->direct && mkdir(m->state, 0700) != 0 && errno != EEXIST) {
		snprintf(m->why, sizeof m->why, "%s: %s\n", m->state, strerror(errno));
		return -1;
	}
	if (mkdir(state_file(m, "tpm"), 0700) != 0 && errno != EEXIST) {
		snprintf(m->why, sizeof m->why, "the TPM's state directory: %s\n", strerror(errno));
		return -1;
	}
	/* The run's copy of what (state DIR) holds, where it is not used in
	 * place: the variables or a program's own flash, and swtpm's files. */
	if (m->state != NULL && !m->direct) {
		snprintf(from, sizeof from, "%s/pflash1.img", m->state);
		if (m->arm64 && m->kernel != NULL && access(from, R_OK) == 0 &&
		    copy_file(from, run_file(m, "pflash1.img")) != 0) {
			snprintf(m->why, sizeof m->why, "%.600s could not be copied\n", from);
			return -1;
		}
		snprintf(from, sizeof from, "%s/OVMF_VARS.fd", m->state);
		if (access(from, R_OK) == 0 && copy_file(from, run_file(m, "OVMF_VARS.fd")) != 0) {
			snprintf(m->why, sizeof m->why, "%.600s could not be copied\n", from);
			return -1;
		}
		for (unsigned i = 0u; i < sizeof tpm_files / sizeof tpm_files[0]; i++) {
			snprintf(from, sizeof from, "%s/tpm/%s", m->state, tpm_files[i]);
			snprintf(to, sizeof to, "%s/tpm/%s", m->run_state, tpm_files[i]);
			if (access(from, R_OK) == 0 && copy_file(from, to) != 0) {
				snprintf(m->why, sizeof m->why, "%.600s could not be copied\n", from);
				return -1;
			}
		}
	}
	/* The firmware's variables, OVMF_VARS.fd whatever the arch: an arm64
	 * PC's are AAVMF's, from its empty store where the state holds none. */
	if (m->arm64 && m->kernel != NULL) {
		snprintf(to, sizeof to, "%s", state_file(m, "pflash1.img"));
		if (access(to, F_OK) != 0 && erased_file(to, ARM_FLASH) != 0) {
			snprintf(m->why, sizeof m->why, "the program's flash, pflash1.img, could not be made: %s\n",
			         strerror(errno));
			return -1;
		}
	} else if (m->secure || m->arm64) {
		const char *vars = m->arm64 ? ARM_VARS : SECURE_VARS;

		snprintf(to, sizeof to, "%s", state_file(m, "OVMF_VARS.fd"));
		if (access(to, F_OK) != 0 && copy_file(vars, to) != 0) {
			snprintf(m->why, sizeof m->why, "the variables could not be made from %s\n", vars);
			return -1;
		}
	}
	if (m->tpm) {
		char  dir[4500];
		char  ctrl[4500];
		pid_t child;

		/* swtpm cuts its options at every comma and has no way to write
		 * one, unlike qemu, so a path with one is said rather than cut. */
		if (strchr(state_file(m, "tpm"), ',') != NULL || strchr(m->run_state, ',') != NULL) {
			snprintf(m->why, sizeof m->why, "%.600s: swtpm, the TPM's, takes no path with a comma "
			         "in it\n", strchr(m->run_state, ',') != NULL ? m->run_state : m->state);
			return -1;
		}
		snprintf(dir, sizeof dir, "dir=%s", state_file(m, "tpm"));
		snprintf(ctrl, sizeof ctrl, "type=unixio,path=%s", run_file(m, "swtpm.sock"));
		if ((child = fork()) < 0) {
			snprintf(m->why, sizeof m->why, "swtpm could not be started\n");
			return -1;
		}
		if (child == 0) {
			const char *argv[] = { "swtpm", "socket", "--tpm2", "--tpmstate", dir, "--ctrl", ctrl,
			                       "--terminate", NULL };
			int         null = open("/dev/null", O_RDWR | O_CLOEXEC);

			if (null < 0 || dup2(null, 0) < 0 || dup2(null, 1) < 0 ||
			    prctl(PR_SET_PDEATHSIG, SIGKILL, 0L, 0L, 0L) != 0)
				_exit(126);
			close_range(3u, ~0u, CLOSE_RANGE_CLOEXEC);
			execvp(argv[0], (char *const *)argv);
			dprintf(2, "swtpm, which (tpm true) needs: %s\n", strerror(errno));
			_exit(127);
		}
		m->swtpm = child;
		/* Its socket made before qemu dials it: five seconds at most. */
		for (int tries = 0; access(run_file(m, "swtpm.sock"), F_OK) != 0; tries++) {
			struct timespec pause = { 0, 50000000L };

			if (tries >= 100 || waitpid(child, NULL, WNOHANG) == child) {
				m->swtpm = 0;
				snprintf(m->why, sizeof m->why, "swtpm did not start: is it installed "
				         "(Debian's swtpm)?\n");
				return -1;
			}
			nanosleep(&pause, NULL);
		}
	}
	return 0;
}

/* The run's directory gone, by name, and swtpm with it: it ends when qemu
 * goes, --terminate, and is reaped here. */
static int open_up(const char *path, const struct stat *st, int type, struct FTW *ftw);
static int take_away(const char *path, const struct stat *st, int type, struct FTW *ftw);

static void release_state(hull_machine *m)
{
	char path[4400];

	/* virtualbox-pc's work, which a machine killed at the end of its grace
	 * could not take away itself: by the name exec_vbox gave it, under
	 * the cache's VirtualBox runs and nowhere else. */
	if (m->box == 2 && m->vbox_child > 0) {
		char dir[4096];

		const char *runtime = getenv("XDG_RUNTIME_DIR");

		if (hull_vbox_dir(dir, sizeof dir) == 0 &&
		    snprintf(path, sizeof path, "%s-run/pc-%ld", dir, (long)m->vbox_child) <
		    (int)sizeof path && access(path, F_OK) == 0) {
			nftw(path, open_up, 16, FTW_PHYS);
			nftw(path, take_away, 16, FTW_PHYS | FTW_DEPTH);
		}
		/* And its outer vm's runtime directory, beside the core's own. */
		if (runtime != NULL && runtime[0] == '/' &&
		    snprintf(path, sizeof path, "%s/vbox-pc-%ld", runtime, (long)m->vbox_child) <
		    (int)sizeof path && access(path, F_OK) == 0)
			nftw(path, take_away, 16, FTW_PHYS | FTW_DEPTH);
		m->vbox_child = 0;
	}

	if (m->swtpm > 0) {
		kill(m->swtpm, SIGTERM);
		waitpid(m->swtpm, NULL, 0);
		m->swtpm = 0;
	}
	if (!m->run_state_made)
		return;
	unlink(run_file(m, "swtpm.sock"));
	unlink(run_file(m, "OVMF_VARS.fd"));
	unlink(run_file(m, "pflash1.img"));
	unlink(run_file(m, "firmware.ihx"));
	unlink(run_file(m, "flash.bin"));
	unlink(run_file(m, "nand.bin"));
	unlink(run_file(m, "card.img"));
	unlink(run_file(m, "efuse.bin"));
	unlink(run_file(m, "wake.aml"));
	unlink(run_file(m, "wifi.txt"));
	unlink(run_file(m, "display.qmp"));
	/* 86Box's, where it ran from the run's directory: its settings, its
	 * log and its CMOS, nvr/ITS-MACHINE.nvr. */
	unlink(run_file(m, "86box.cfg"));
	unlink(run_file(m, "86box.log"));
	{
		DIR *nvr = opendir(run_file(m, "nvr"));

		if (nvr != NULL) {
			struct dirent *entry;
			int            at = dirfd(nvr);

			while ((entry = readdir(nvr)) != NULL)
				if (entry->d_name[0] != '.')
					unlinkat(at, entry->d_name, 0);
			closedir(nvr);
			rmdir(run_file(m, "nvr"));
		}
	}
	for (unsigned i = 0u; i < sizeof tpm_files / sizeof tpm_files[0]; i++) {
		snprintf(path, sizeof path, "%s/tpm/%s", m->run_state, tpm_files[i]);
		unlink(path);
	}
	rmdir(run_file(m, "tpm"));
	if (rmdir(m->run_state) != 0) {
		char said[4600];

		snprintf(said, sizeof said, "the machine's run directory, %.4200s, could not be removed: %s",
		         m->run_state, strerror(errno));
		host->log(m->core, 2, said);
	}
	m->run_state_made = 0;
}

/* The container an image is by its first bytes, for qemu to read it by:
 * raw unless it says it is one of these. Named rather than left to qemu's
 * probing, which would take a raw disk whose guest wrote such bytes for
 * one. */
static void read_format(medium *d)
{
	static const char vdi[4] = { 0x7f, 0x10, (char)0xda, (char)0xbe };
	char buffer[72] = { 0 };
	int  fd = open(d->path, O_RDONLY | O_CLOEXEC);

	strcpy(d->format, "raw");
	if (fd < 0)
		return;
	if (read(fd, buffer, sizeof buffer) == (ssize_t)sizeof buffer) {
		if (memcmp(buffer, "QFI\xfb", 4u) == 0)
			strcpy(d->format, "qcow2");
		/* VMware's own disk is often a descriptor, text naming its
		 * extents beside it, which qemu follows. */
		else if (memcmp(buffer, "KDMV", 4u) == 0 ||
		         memcmp(buffer, "# Disk DescriptorFile", 21u) == 0)
			strcpy(d->format, "vmdk");
		else if (memcmp(buffer, "conectix", 8u) == 0)
			strcpy(d->format, "vpc");
		else if (memcmp(buffer, "vhdxfile", 8u) == 0)
			strcpy(d->format, "vhdx");
		else if (memcmp(buffer + 64, vdi, sizeof vdi) == 0)
			strcpy(d->format, "vdi");
	}
	close(fd);
}

/* Whether `path` is under the user's store, as a tar: or pack:
 * collection's checkout is. */
static int in_store(const char *path)
{
	const char *data = getenv("XDG_DATA_HOME");
	const char *home = getenv("HOME");
	char        root[4200];
	char        real_root[PATH_MAX];
	char        real_path[PATH_MAX];
	size_t      n;

	if (data != NULL && data[0] == '/')
		snprintf(root, sizeof root, "%s/hull/store", data);
	else if (home != NULL)
		snprintf(root, sizeof root, "%s/.local/share/hull/store", home);
	else
		return 0;
	if (realpath(root, real_root) == NULL || realpath(path, real_path) == NULL)
		return 0;
	n = strlen(real_root);
	return strncmp(real_path, real_root, n) == 0 && (real_path[n] == '/' || real_path[n] == '\0');
}

/* For nftw: a directory made the user's to empty, then all removed. */
static int open_up(const char *path, const struct stat *st, int kind, struct FTW *at)
{
	(void)at;
	if (kind == FTW_D)
		chmod(path, (st->st_mode & 07777) | 0700);
	return 0;
}

static int take_away(const char *path, const struct stat *st, int kind, struct FTW *at)
{
	(void)st;
	(void)at;
	return (kind == FTW_DP ? rmdir(path) : unlink(path)) == 0 ? 0 : -1;
}

/* The disk's image as the machine left it taken apart into its collection
 * again (`hull media import`), the new collection swapped in whole and the
 * old removed, so a reader sees one or the other; where the import fails,
 * the image is kept beside the collection as COLLECTION.unsaved.img, the
 * writes not lost. What it did, said on the machine's stderr. */
static void write_back(hull_machine *m, medium *d)
{
	hull_media_report report = { 0 };
	char              image[64];
	char              fresh[4300];
	char              said[4800];
	char              detail[4400];

	/* A served disk: its server joined, qemu gone; nothing written is
	 * nothing to take apart, and otherwise the overlay is made the whole
	 * disk -- each block the guest did not write filled from the files,
	 * where it is not zero -- and taken apart as an image would be. */
	if (d->serving) {
		uint8_t  block[HULL_NBD_BLOCK];
		uint64_t bytes = 0u;
		struct stat st;

		close(d->nbd);
		d->nbd = 0;
		pthread_join(d->server, NULL);
		d->serving = 0;
		if (d->writes.count == 0u) {
			if (d->writes.taken != 0u)
				snprintf(said, sizeof said, "hull: %s: its writes taken in %llu times as the "
				         "machine ran, nothing left at power-off\n", d->collection,
				         (unsigned long long)d->writes.taken);
			else
				snprintf(said, sizeof said, "hull: %s: nothing written, nothing to write back\n",
				         d->collection);
			host->on_data(m->core, NULL, 2, (const uint8_t *)said, strlen(said));
			return;
		}
		if (fstat(d->fd, &st) == 0)
			bytes = (uint64_t)st.st_size;
		/* Taken as the server takes them as the machine runs: only what
		 * was written read again. Where that fails, the whole disk is
		 * made and taken apart as an image, and kept where that fails. */
		uint64_t blocks = d->writes.count;

		if (bytes != 0u &&
		    hull_nbd_take(&d->writes, bytes, &report, detail, sizeof detail) == 0) {
			snprintf(said, sizeof said, "hull: %s written back: %llu blocks written, %llu files, "
			         "%llu bytes not understood\n", d->collection, (unsigned long long)blocks,
			         report.files, report.patch_bytes);
			host->on_data(m->core, NULL, 2, (const uint8_t *)said, strlen(said));
			return;
		}
		for (uint64_t at = 0u; at < bytes; at += HULL_NBD_BLOCK) {
			uint64_t index = at / HULL_NBD_BLOCK;
			size_t   n = bytes - at < HULL_NBD_BLOCK ? (size_t)(bytes - at) : HULL_NBD_BLOCK;
			static const uint8_t zero[HULL_NBD_BLOCK];

			if (((d->writes.written[index / 8u] >> (index % 8u)) & 1u) ||
			    at >= hull_media_map_size(d->writes.map))
				continue;
			if (at + n > hull_media_map_size(d->writes.map))
				n = (size_t)(hull_media_map_size(d->writes.map) - at);
			if (hull_media_map_read(d->writes.map, at, block, n) != 0 ||
			    (memcmp(block, zero, n) != 0 &&
			     pwrite(d->fd, block, n, (off_t)at) != (ssize_t)n)) {
				snprintf(said, sizeof said, "hull: %s was not written back: its files could not "
				         "be read with the writes; they are lost\n", d->collection);
				host->on_data(m->core, NULL, 2, (const uint8_t *)said, strlen(said));
				return;
			}
		}
	}
	snprintf(image, sizeof image, "/proc/self/fd/%d", d->fd);
	snprintf(fresh, sizeof fresh, "%s.hull-new", d->collection);
	if (fdatasync(d->fd) != 0 ||
	    hull_media_import(image, fresh, &report, detail, sizeof detail) != 0 ||
	    renameat2(AT_FDCWD, fresh, AT_FDCWD, d->collection, RENAME_EXCHANGE) != 0) {
		char  unsaved[4300];
		int   out;
		off_t at = 0;
		struct stat st;

		if (detail[0] == '\0')
			snprintf(detail, sizeof detail, "%s", strerror(errno));
		snprintf(unsaved, sizeof unsaved, "%s.unsaved.img", d->collection);
		out = open(unsaved, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
		if (out >= 0 && fstat(d->fd, &st) == 0) {
			while (at < st.st_size && copy_file_range(d->fd, &at, out, NULL,
			                                          (size_t)(st.st_size - at), 0) > 0)
				;
		}
		snprintf(said, sizeof said, "hull: %s was not written back (%s): %s\n", d->collection,
		         detail, out >= 0 && at == st.st_size ? "its writes are in the image beside it, "
		         ".unsaved.img" : "and its writes are lost");
		if (out >= 0)
			close(out);
		host->on_data(m->core, NULL, 2, (const uint8_t *)said, strlen(said));
		return;
	}
	/* The old collection, now at the new one's name, goes. */
	nftw(fresh, open_up, 16, FTW_PHYS);
	nftw(fresh, take_away, 16, FTW_PHYS | FTW_DEPTH);
	if (d->writes.count != 0u)
		snprintf(said, sizeof said, "hull: %s written back: %llu blocks written, %llu files, %llu "
		         "bytes not understood\n", d->collection, (unsigned long long)d->writes.count,
		         report.files, report.patch_bytes);
	else
		snprintf(said, sizeof said, "hull: %s written back: %llu files, %llu bytes not "
		         "understood\n", d->collection, report.files, report.patch_bytes);
	host->on_data(m->core, NULL, 2, (const uint8_t *)said, strlen(said));
}

/* A collection's medium checked, to be made as the machine starts: NULL,
 * or why not. A cdrom's may be a tree alone, an ISO then made of it. */
static const char *add_collection(hull_machine *m, medium *d, const char *collection)
{
	char        files[4200];
	struct stat st;

	d->exact = hull_media_exact(collection);
	if (!d->exact && d->type != 'c')
		return "a floppy's or disk's collection is one `hull media import` made of its image";
	snprintf(files, sizeof files, "%s/files", collection);
	if (stat(files, &st) != 0 || !S_ISDIR(st.st_mode))
		return "a medium is not there: a dir: collection holds its disc's tree in files/";
	if (m->cache[0] == '\0') {
		const char *wrong = make_cache(m);

		if (wrong != NULL)
			return wrong;
	}
	if ((d->collection = strdup(collection)) == NULL)
		return "out of memory";
	strcpy(d->format, "raw");
	return NULL;
}

/* A disk's collection under (mutable overlay) served where its files lie,
 * by NBD on a socketpair (engine/nbd.c), held to its hash first by reading
 * it through, and no image made of it: qemu's snapshot takes the writes,
 * as for an image: disk. 1 where served, 0 where the collection is not one
 * to serve so, -1 with m->why. */
static int serve_collection(hull_machine *m, medium *d)
{
	char            detail[512];
	uint64_t        bytes;
	hull_media_map *map;
	int             pair[2];

	if (d->type != 'd' || !d->exact)
		return 0;
	if ((map = hull_media_map_open(d->collection, &bytes, detail, sizeof detail)) == NULL ||
	    hull_media_map_verify(map, detail, sizeof detail) != 0) {
		hull_media_map_close(map);
		snprintf(m->why, sizeof m->why, "a medium's disk cannot be served: %s\n", detail);
		return -1;
	}
	/* Grown, never shrunk: a disk smaller than its files would cut them. */
	if (d->size != 0u && d->size < bytes) {
		hull_media_map_close(map);
		snprintf(m->why, sizeof m->why, "a medium's (size ...) is smaller than its collection's "
		         "disk, %llu bytes: a disk is grown, not cut\n", (unsigned long long)bytes);
		return -1;
	}
	if (d->size > bytes)
		bytes = d->size;
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0) {
		hull_media_map_close(map);
		snprintf(m->why, sizeof m->why, "a medium's disk cannot be served: %s\n", strerror(errno));
		return -1;
	}
	/* Under (mutable direct) the guest's writes are kept, block by block,
	 * in a sparse overlay of the cache's, unnamed, and go back into the
	 * collection at power-off (write_back); else qemu's snapshot has them
	 * and the server is read-only. */
	if (d->write_back) {
		size_t bits = (size_t)((bytes + HULL_NBD_BLOCK - 1u) / HULL_NBD_BLOCK + 7u) / 8u;

		d->writes.collection = d->collection;  /* live: taken in at each pause */
		if ((d->writes.overlay = open(m->cache, O_TMPFILE | O_RDWR | O_CLOEXEC, 0600)) < 0 ||
		    ftruncate(d->writes.overlay, (off_t)bytes) != 0 ||
		    (d->writes.written = calloc(1u, bits != 0u ? bits : 1u)) == NULL ||
		    hull_nbd_serve_writes(map, bytes, pair[1], &d->writes, &d->server) != 0) {
			snprintf(m->why, sizeof m->why, "a medium's disk cannot be served: %s\n",
			         strerror(errno));
			if (d->writes.overlay >= 0)
				close(d->writes.overlay);
			hull_media_map_close(map);
			close(pair[0]);
			close(pair[1]);
			return -1;
		}
		d->serving = 1;
		d->fd = d->writes.overlay;
	} else if (hull_nbd_serve(map, bytes, pair[1]) != 0) {
		hull_media_map_close(map);
		close(pair[0]);
		close(pair[1]);
		snprintf(m->why, sizeof m->why, "a medium's disk cannot be served: %s\n", strerror(errno));
		return -1;
	}
	d->nbd = pair[0];
	return 1;
}

/* A collection reassembled into an unnamed file of the cache's, on the
 * machine's own thread, as a disk's gigabytes would hold every other
 * machine of the core up on its loop: 0, or -1 with m->why. */
static int make_image(hull_machine *m, medium *d)
{
	char detail[512];
	char files[4200];

	snprintf(files, sizeof files, "%s/files", d->collection);
	if ((d->fd = open(m->cache, O_TMPFILE | O_RDWR | O_CLOEXEC, 0600)) < 0) {
		snprintf(m->why, sizeof m->why, "an image cannot be made in the cache directory: %s\n",
		         strerror(errno));
		return -1;
	}
	if ((d->exact ? hull_media_write(d->collection, d->fd, detail, sizeof detail) :
	     hull_iso_write(files, "", d->fd, detail, sizeof detail)) != 0) {
		snprintf(m->why, sizeof m->why, "a medium's image cannot be made: %s\n", detail);
		return -1;
	}
	return 0;
}

/* virtualbox-pc's: VirtualBox, in its outer vm, reaches a medium only as a
 * file in a folder shared to it, so a collection is reassembled into a
 * named one, in a directory of the cache's of its own, rather than an
 * unnamed file or an NBD server; its fd is kept, as an unnamed one's is,
 * for write_back to read what the guest wrote under (mutable direct).
 * Grown to (size ...) where that is larger. 0, or -1 with m->why. */
static int make_named_image(hull_machine *m, medium *d)
{
	char        dir[4200];
	char        path[4300];
	char        files[4200];
	char        detail[512];
	struct stat st;

	if (m->cache[0] == '\0' && make_cache(m) != NULL) {
		snprintf(m->why, sizeof m->why, "the cache directory cannot be made\n");
		return -1;
	}
	snprintf(dir, sizeof dir, "%s/vbox-medium-XXXXXX", m->cache);
	if (mkdtemp(dir) == NULL) {
		snprintf(m->why, sizeof m->why, "a medium's directory cannot be made: %s\n", strerror(errno));
		return -1;
	}
	snprintf(path, sizeof path, "%s/%s", dir, d->type == 'c' ? "disc.iso" :
	         d->type == 'f' ? "floppy.img" : d->type == 'u' ? "stick.img" : "disk.img");
	if ((d->path = strdup(path)) == NULL) {
		rmdir(dir);
		snprintf(m->why, sizeof m->why, "out of memory\n");
		return -1;
	}
	d->named = 1;
	if ((d->fd = open(path, O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600)) < 0) {
		snprintf(m->why, sizeof m->why, "an image cannot be made in the cache directory: %s\n",
		         strerror(errno));
		return -1;
	}
	snprintf(files, sizeof files, "%s/files", d->collection);
	if ((d->exact ? hull_media_write(d->collection, d->fd, detail, sizeof detail) :
	     hull_iso_write(files, "", d->fd, detail, sizeof detail)) != 0) {
		snprintf(m->why, sizeof m->why, "a medium's image cannot be made: %s\n", detail);
		return -1;
	}
	if (d->size != 0u && fstat(d->fd, &st) == 0 && (uint64_t)st.st_size < d->size &&
	    ftruncate(d->fd, (off_t)d->size) != 0) {
		snprintf(m->why, sizeof m->why, "a medium's disk cannot be grown: %s\n", strerror(errno));
		return -1;
	}
	return 0;
}

/* A medium of `type` from the image file `path`, next in the list: NULL,
 * or why not. */
static const char *add_image(hull_machine *m, int type, const char *path)
{
	medium     *d = &m->media[m->media_count];
	struct stat st;

	if (m->media_count == PC_MAX_MEDIA)
		return "there are too many media: four on IDE and two floppy drives are a PC's";
	if (stat(path, &st) != 0 || !S_ISREG(st.st_mode))
		return "a medium's image is not there";
	d->type = type;
	d->fd   = -1;
	if ((d->path = realpath(path, NULL)) == NULL)
		return "out of memory";
	m->media_count++;
	read_format(d);
	return NULL;
}

/* An image: that is an ELF is a program for the bare machine and no disk,
 * which begins with no such letters: qemu loads it, by multiboot or PVH on an
 * x86, and gives it the machine with no firmware's boot before it. */
static const char *read_kernel(hull_machine *m)
{
	uint8_t head[20] = { 0 };
	FILE   *in;
	int     machine;

	if (m->media_count != 1u || m->box || is_mac(m->machine_type) || board_named(m->machine_type) != NULL ||
	    (in = fopen(m->media[0].path, "rbe")) == NULL)
		return NULL;
	if (fread(head, 1u, sizeof head, in) != sizeof head || memcmp(head, "\177ELF", 4u) != 0) {
		fclose(in);
		return NULL;
	}
	fclose(in);
	machine = head[18] | head[19] << 8;
	if (m->arm64 ? machine != 183 : machine != 3 && machine != 62)
		return "the image: is a program of another processor's: an x86's for a PC, or (arch arm64) and an arm64's";
	m->kernel = strdup(m->media[0].path);
	free(m->media[0].path);
	memset(&m->media[0], 0, sizeof m->media[0]);
	m->media[0].fd = -1;
	m->media_count = 0u;
	return m->kernel != NULL ? NULL : "out of memory";
}

/* `(media (medium (type cdrom) (source ...)))`: NULL, or why it cannot be
 * had. */
/* (wake lan rtc): what powers the machine on again once its guest has
 * powered off -- qemu's x86 PC's, which holds its NICs and its CMOS
 * clock while off. */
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
	if (m->box || m->arm64 || is_mac(m->machine_type) || board_named(m->machine_type) != NULL)
		return "(wake ...) is qemu's x86 PC's, which holds its NICs and its clock while off";
	if (m->wake_lan && m->segment_count == 0u)
		return "(wake lan) wakes by a magic packet on a segment, and the machine is on none: "
		       "(segments ...)";
	return NULL;
}

static const char *read_media(hull_machine *m, const hull_sexpr_doc *doc,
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
		int         image = source != NULL && strncmp(source, "image:", 6u) == 0;
		int         dir = source != NULL && strncmp(source, "dir:", 4u) == 0;
		char       *path = image || dir ? hull_access_path(doc, source + (image ? 6 : 4)) : NULL;
		medium     *d = &m->media[m->media_count];
		int         kind = type == NULL ? 0 : strcmp(type, "cdrom") == 0 ? 'c' :
		                   strcmp(type, "disk") == 0 ? 'd' : strcmp(type, "floppy") == 0 ? 'f' :
		                   strcmp(type, "usb") == 0 ? 'u' : 0;
		const char *wrong = NULL;

		/* Any other word had been taken for a floppy, silently. */
		if (kind == 0)
			wrong = "a medium's type is cdrom, disk, floppy or usb";
		else if (path == NULL)
			wrong = "a pc machine's medium is a dir: collection or an image:";
		else if (image)
			wrong = add_image(m, kind, path);
		else if (m->media_count == PC_MAX_MEDIA)
			wrong = "there are too many media: four on IDE and two floppy drives are a PC's";
		else {
			d->type = kind;
			d->fd   = -1;
			m->media_count++;
			wrong = add_collection(m, d, path);
			/* (mutable direct): a disk's or floppy's writes go back into
			 * its collection when the machine powers off -- not a store's
			 * checkout, which a tar: or pack: collection is. */
			if (wrong == NULL && kind != 'c' && kind != 'u' && m->direct) {
				if (in_store(path))
					wrong = "(mutable direct) writes a collection back, and a tar: or pack: "
					        "one is the store's: give it as a dir: collection";
				else
					d->write_back = 1;
			}
		}
		/* (size ...): a disk collection served larger than it is, zeros
		 * after it, so a guest has room to grow into (section 3.13). */
		if (wrong == NULL) {
			char *size = hull_access_value(doc, &item, "size");

			if (size != NULL) {
				char              *end;
				unsigned long long n = strtoull(size, &end, 10);
				unsigned           shift = *end == 'K' ? 10u : *end == 'M' ? 20u :
				                           *end == 'G' ? 30u : *end == 'T' ? 40u : 0u;

				if (kind != 'd' || image)
					wrong = "a medium's size is a disk collection's: the disk served that large";
				else if (n > (UINT64_MAX >> shift) || (n << shift) / HULL_NBD_BLOCK == 0u)
					wrong = "a medium's size is too large or too small";
				else
					d->size = (uint64_t)n << shift;
				free(size);
			}
		}
		/* (model ...) and (serial ...): what the disk answers ATA's
		 * IDENTIFY with, so a system copied from a real machine finds it
		 * by the id it knows -- /dev/disk/by-id/ata-MODEL_SERIAL, where
		 * grub-pc installs its boot loader. qemu's x86 PC alone, on IDE
		 * or q35's AHCI, as qemu's ide-hd gives them. */
		for (int which = 0; which < 2 && wrong == NULL; which++) {
			const char *name = which == 0 ? "model" : "serial";
			char       *text = hull_access_value(doc, &item, name);
			size_t      most = which == 0 ? 40u : 20u;

			if (text == NULL)
				continue;
			if (kind != 'd' || m->box || m->arm64 || is_mac(m->machine_type) ||
			    board_named(m->machine_type) != NULL)
				wrong = "a medium's model and serial are a disk's, on qemu's x86 PC: what its "
				        "ATA IDENTIFY answers";
			else if (text[0] == '\0' || strlen(text) > most)
				wrong = which == 0 ? "a disk's model is 1 to 40 characters, as ATA gives it" :
				                     "a disk's serial is 1 to 20 characters, as ATA gives it";
			for (const char *c = text; wrong == NULL && *c != '\0'; c++)
				if (*c < 0x20 || *c > 0x7e)
					wrong = "a disk's model and serial are printable ASCII, as ATA gives them";
			if (wrong == NULL) {
				medium *last = &m->media[m->media_count - 1u];

				snprintf(which == 0 ? last->model : last->serial,
				         which == 0 ? sizeof last->model : sizeof last->serial, "%s", text);
			}
			free(text);
		}
		free(type);
		free(source);
		free(path);
		if (wrong != NULL)
			return wrong;
	}
	return NULL;
}

/* (firmware uefi): OVMF where a distribution puts it, as a read-only
 * image with no variable store: a machine's boot entries do not outlive
 * it, and a system finds its loader at the default path. */
static const char *read_firmware(hull_machine *m, const hull_sexpr_doc *doc,
                                 const hull_sexpr_form *pc)
{
	static const char *const places[] = { "/usr/share/ovmf/OVMF.fd", "/usr/share/qemu/OVMF.fd",
	                                      "/usr/share/OVMF/OVMF.fd", NULL };
	char *firmware = hull_access_value(doc, pc, "firmware");
	int   uefi = firmware != NULL && strcmp(firmware, "uefi") == 0;
	int   secure = firmware != NULL && strcmp(firmware, "uefi-secure") == 0;
	int   hal9001 = firmware != NULL && strcmp(firmware, "hal9001") == 0;

	free(firmware);
	/* hal9001's ROM, an x86 PC's on qemu's i440FX or Q35: it boots an
	 * image: kernel by -kernel, or the first disk's EFI system partition
	 * by its limine.conf, as a bootable export writes it, and nothing
	 * else (read_media's caller holds the media to that). */
	if (hal9001) {
		if (m->box != 0)
			return "(firmware hal9001) is qemu's: 86Box and VirtualBox boot by their own";
		if (m->arm64 || (m->machine_type != NULL && strcmp(m->machine_type, "pc") != 0 &&
		                 strcmp(m->machine_type, "q35") != 0))
			return "(firmware hal9001) boots qemu's x86 PCs alone: (machine pc) or (machine q35)";
		if (!hull_hal9001_present())
			return "(firmware hal9001): " HULL_HAL9001_MISSING;
		m->hal9001 = 1;
		return NULL;
	}
	/* VirtualBox's own EFI, nothing of the host's. */
	if (m->box == 2) {
		m->vbox_efi = secure ? 2 : uefi;
		return NULL;
	}
	/* Secure boot, as Windows 11 asks: OVMF's secure-boot build, which
	 * needs SMM and so q35, and a variable store enrolled with Microsoft's
	 * keys, the machine's own copy (prepare_state()). */
	if (secure) {
		if (m->machine_type == NULL || strcmp(m->machine_type, "q35") != 0)
			return "(firmware uefi-secure) is q35's, SMM being what keeps its variables: "
			       "(machine q35)";
		if (access(SECURE_CODE, R_OK) != 0 || access(SECURE_VARS, R_OK) != 0)
			return "(firmware uefi-secure) needs OVMF's secure-boot build and Microsoft's keys, "
			       SECURE_CODE " and " SECURE_VARS ": Debian's package is ovmf";
		m->secure = 1;
		return NULL;
	}
	if (!uefi)
		return NULL;
	for (const char *const *place = places; *place != NULL; place++)
		if (access(*place, R_OK) == 0) {
			m->firmware = strdup(*place);
			return m->firmware != NULL ? NULL : "out of memory";
		}
	return "(firmware uefi) needs OVMF, and none is installed: Debian's package is ovmf";
}

/* (network nat) and the ports on the machine's address: NULL, or why it
 * cannot be had. */
static const char *read_network(hull_machine *m, const hull_sexpr_doc *doc,
                                const hull_sexpr_form *machine)
{
	hull_sexpr_form top;
	hull_sexpr_form entry;
	hull_sexpr_form item;
	char           *network = hull_access_value(doc, machine, "network");
	char           *address = NULL;

	m->network = network != NULL && strcmp(network, "nat") == 0;
	free(network);
	if (hull_sexpr_first(doc, &top))
		address = hull_access_value(doc, &top, "address");
	if (address != NULL && strlen(address) < sizeof m->address)
		strcpy(m->address, address);
	free(address);
	if (hull_access_find(doc, machine, "segments", &entry)) {
		hull_sexpr_child(doc, &entry, &item);
		while (hull_sexpr_next(doc, &item, &item)) {
			if (m->segment_count == PC_MAX_SEGMENTS)
				return "there are too many segments";
			m->segment_fd[m->segment_count] = -1;
			if ((m->segment[m->segment_count++] = hull_access_segment_name(doc, &item)) == NULL)
				return "a segment's name is not text";
		}
		if (m->address[0] == '\0')
			return "the plan gives its segments no address to draw a MAC from";
	}
	/* Serial lines: a 16550 each, COM2 to COM4, COM1 being the PC's
	 * console; its port given or the lowest free. An x86 PC's on qemu. */
	if (hull_access_find(doc, machine, "lines", &entry)) {
		unsigned taken = 1u;   /* COM1 */
		unsigned asked[3];

		if (m->box || m->arm64 || is_mac(m->machine_type) || board_named(m->machine_type) != NULL)
			return "serial lines are an x86 PC's ISA ports, on qemu's engine";
		hull_sexpr_child(doc, &entry, &item);
		while (hull_sexpr_next(doc, &item, &item)) {
			char *text;

			if (m->line_count == 3u)
				return "a PC's COM2 to COM4 are three: (lines ...) names more";
			m->line_fd[m->line_count] = -1;
			if ((m->line[m->line_count] = hull_access_segment_name(doc, &item)) == NULL)
				return "a line's name is not text";
			asked[m->line_count] = 0u;
			if (item.kind == HULL_SEXPR_LIST && (text = hull_access_value(doc, &item, "port")) != NULL) {
				asked[m->line_count] = (unsigned)strtoul(text, NULL, 10);
				free(text);
				if (asked[m->line_count] == 1u)
					return "COM1 is a PC's console, the run's output and `hull exec ID -- console`: "
					       "a line is COM2 to COM4";
				if (asked[m->line_count] < 2u || asked[m->line_count] > 4u)
					return "a line's port is 1 to 4, COM1 to COM4";
				if (taken & (1u << (asked[m->line_count] - 1u)))
					return "two serial ports of the machine are given one port";
				taken |= 1u << (asked[m->line_count] - 1u);
			}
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
			taken |= 1u << at;
			m->line_index[i] = at;
		}
	}
	if (!hull_access_find(doc, machine, "ports", &entry))
		return NULL;
	if (!m->network)
		return "a pc machine's ports need its network: (network nat)";
	if (m->address[0] == '\0')
		return "the plan gives its ports no address";
	hull_sexpr_child(doc, &entry, &item);
	while (hull_sexpr_next(doc, &item, &item)) {
		char         *host_port = hull_access_value(doc, &item, "host");
		char         *guest     = hull_access_value(doc, &item, "guest");
		char         *proto     = hull_access_value(doc, &item, "proto");
		unsigned long h = host_port != NULL ? strtoul(host_port, NULL, 10) : 0u;
		unsigned long g = guest != NULL ? strtoul(guest, NULL, 10) : 0u;
		int           udp = proto != NULL && strcmp(proto, "udp") == 0;

		free(host_port);
		free(guest);
		free(proto);
		if (m->port_count == PC_MAX_PORTS)
			return "there are too many ports";
		if (h < 1u || h > 65535u || g < 1u || g > 65535u)
			return "a port is a host and a guest port of 1 to 65535";
		m->port_udp[m->port_count]     = udp;
		m->port_host[m->port_count]    = (unsigned)h;
		m->port_guest[m->port_count++] = (unsigned)g;
	}
	return NULL;
}

/* (ssh true): the host's OpenSSH found and door.conf written beside the
 * core's material: NULL, or why not. */
static const char *read_door(hull_machine *m, const hull_sexpr_doc *doc)
{
	static const char *const places[] = { "/usr/sbin/sshd", "/usr/local/sbin/sshd", "/sbin/sshd",
	                                      NULL };
	hull_sexpr_form top;
	const char     *runtime = getenv("XDG_RUNTIME_DIR");
	const char     *id;
	char            self[4096];
	char            path[4400];
	ssize_t         n = readlink("/proc/self/exe", self, sizeof self - 1u);
	FILE           *conf;
	int             fd;

	if (!hull_sexpr_first(doc, &top) ||
	    (m->ssh_dir = hull_access_value(doc, &top, "ssh_dir")) == NULL)
		return NULL;
	for (const char *const *place = places; *place != NULL && m->sshd[0] == '\0'; place++)
		if (access(*place, X_OK) == 0)
			snprintf(m->sshd, sizeof m->sshd, "%s", *place);
	if (m->sshd[0] == '\0')
		return "(ssh true) on a pc machine is the host's OpenSSH in front of its serial port, and "
		       "this host has no sshd: its openssh-server package gives one";
	if (n <= 0 || runtime == NULL || strpbrk(runtime, "\"\\\n") != NULL)
		return "(ssh true): the door's command cannot be written";
	self[n] = '\0';
	if (strpbrk(self, "\"\\\n") != NULL)
		return "(ssh true): hull's path cannot go in the door's command";
	id = strrchr(m->ssh_dir, '/');
	id = id != NULL ? id + 1 : m->ssh_dir;
	snprintf(path, sizeof path, "%s/door.conf", m->ssh_dir);
	if ((fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0400)) < 0 ||
	    (conf = fdopen(fd, "w")) == NULL) {
		if (fd >= 0)
			close(fd);
		return "(ssh true): the door's configuration cannot be written";
	}
	/* The one command, with nothing else the host's sshd could give:
	 * this is a door to a serial port, not a login to the host. */
	fprintf(conf, "HostKey %s/host_key\n"
	        "AuthorizedKeysFile %s/authorized_keys\n"
	        "PidFile none\n"
	        "UsePAM no\n"
	        "StrictModes no\n"
	        "PubkeyAuthentication yes\n"
	        "PasswordAuthentication no\n"
	        "KbdInteractiveAuthentication no\n"
	        "AllowTcpForwarding no\n"
	        "AllowStreamLocalForwarding no\n"
	        "AllowAgentForwarding no\n"
	        "X11Forwarding no\n"
	        "PermitTunnel no\n"
	        "PermitUserRC no\n"
	        "PermitUserEnvironment no\n"
	        "ForceCommand exec env XDG_RUNTIME_DIR=\"%s\" \"%s\" exec -t %s -- console\n",
	        m->ssh_dir, m->ssh_dir, runtime, self, id);
	return fclose(conf) == 0 ? NULL : "(ssh true): the door's configuration cannot be written";
}

/* (tuning (pc (flash (worn 3 5) (flips 600x4 601)))) as Espressif's qemu
 * built by hull takes it, the machine's flash-faults: worn:3/5;flips:600x4/601;
 * and (nand (bad 3) ...) after it, its keys begun nand.: nand.bad:3. "" where
 * there is none. 0 where it does not fit. */
static int faults_of(const hull_sexpr_doc *doc, const hull_sexpr_form *pc, const char *which,
                     const char *prefix, char *out, size_t cap)
{
	static const char *const keys[] = { "worn", "flips", "bad" };
	hull_sexpr_form          flash;
	size_t                   at = strlen(out);

	if (!hull_access_find(doc, pc, which, &flash))
		return 1;
	for (size_t k = 0u; k < sizeof keys / sizeof keys[0]; k++) {
		hull_sexpr_form entry;
		hull_sexpr_form item;
		const char     *between = ":";

		if (!hull_access_find(doc, &flash, keys[k], &entry) || !hull_sexpr_child(doc, &entry, &item))
			continue;
		at += (size_t)snprintf(out + at, cap > at ? cap - at : 0u, "%s%s%s", at > 0u ? ";" : "", prefix,
		                       keys[k]);
		while (hull_sexpr_next(doc, &item, &item)) {
			char   value[24];
			size_t n = 0u;

			if (hull_sexpr_value(doc, &item, (uint8_t *)value, sizeof value - 1u, &n) != HULL_SEXPR_OK)
				return 0;
			value[n] = '\0';
			at += (size_t)snprintf(out + at, cap > at ? cap - at : 0u, "%s%s", between, value);
			between = "/";
		}
		if (at >= cap)
			return 0;
	}
	{
		hull_sexpr_form runaway;

		if (hull_access_find(doc, &flash, "runaway", &runaway)) {
			char *pages = hull_access_value(doc, &runaway, "pages");
			char *from = hull_access_value(doc, &runaway, "from");
			char *writing = hull_access_value(doc, &runaway, "writing");

			at += (size_t)snprintf(out + at, cap > at ? cap - at : 0u, "%s%srunaway:%s%s%s",
			                       at > 0u ? ";" : "", prefix, pages != NULL ? pages : "1",
			                       from != NULL && strcmp(from, "any") == 0 ? ":any" : "",
			                       writing != NULL && strcmp(writing, "garbage") == 0 ? ":garbage" : "");
			free(pages);
			free(from);
			free(writing);
		}
	}
	return at < cap;
}

/* (tuning (pc (supply (dip_every "30s") (runaway_percent 5) (ram_percent 20))))
 * as qemu takes it, dips:30:5:20. "" where there is none, 0 where it is not
 * one. */
static int supply_of(const hull_sexpr_doc *doc, const hull_sexpr_form *pc, char *out, size_t cap)
{
	hull_sexpr_form supply;
	char           *every;
	char           *percent;
	char           *ram;
	char           *end = NULL;
	double          seconds;
	long            part = 0;
	long            ram_part = 0;
	int             fine;

	out[0] = '\0';
	if (!hull_access_find(doc, pc, "supply", &supply))
		return 1;
	every = hull_access_value(doc, &supply, "dip_every");
	percent = hull_access_value(doc, &supply, "runaway_percent");
	/* Of the dips nothing catches, the percent that flip bits of the
	 * board's RAM as well: stores made below the chip's voltage. */
	ram = hull_access_value(doc, &supply, "ram_percent");
	seconds = every != NULL ? strtod(every, &end) : 0.0;
	if (end != NULL && *end != '\0')
		seconds *= *end == 'm' ? 60.0 : *end == 'h' ? 3600.0 : *end == 'd' ? 86400.0 : *end == 'w' ? 604800.0 : 1.0;
	if (percent != NULL)
		part = strtol(percent, NULL, 10);
	if (ram != NULL)
		ram_part = strtol(ram, NULL, 10);
	fine = seconds > 0.0 && part >= 0 && part <= 100 && ram_part >= 0 && ram_part <= 100;
	if (fine && ram_part > 0)
		snprintf(out, cap, "dips:%.3f:%ld:%ld", seconds, part, ram_part);
	else if (fine)
		snprintf(out, cap, "dips:%.3f:%ld", seconds, part);
	free(every);
	free(percent);
	free(ram);
	return fine;
}

/* A pin of an Arduino's by the board's number, 0 to 19 or A0 to A5 on an Uno,
 * 0 to 69 or A0 to A15 on a Mega, as the chip has it, "PB5". */
static int arduino_pin(const board *b, const char *word, char out[4])
{
	/* A letter and a digit a pin, in the numbers' order, as the boards'
	 * schematics have them. */
	static const char uno[] = "D0D1D2D3D4D5D6D7B0B1B2B3B4B5C0C1C2C3C4C5";
	static const char mega[] = "E0E1E4E5G5E3H3H4H5H6B4B5B6B7J1J0H1H0D3D2D1D0A0A1A2A3A4A5A6A7C7C6C5C4C3C2C1C0D7G2G1G0"
	                           "L7L6L5L4L3L2L1L0B3B2B1B0F0F1F2F3F4F5F6F7K0K1K2K3K4K5K6K7";
	const int         large = strncmp(b->name, "arduino-mega", 12u) == 0;
	const char       *pins = large ? mega : uno;
	const int         analog = word[0] == 'A' || word[0] == 'a';
	char             *end = NULL;
	unsigned long     n;

	if (!isdigit((unsigned char)word[analog ? 1 : 0]))
		return 0;
	n = strtoul(word + analog, &end, 10);
	if (*end != '\0' || n > 99u || (analog && n > (large ? 15u : 5u)))
		return 0;
	n += !analog ? 0u : large ? 54u : 14u;
	if (2u * n >= strlen(pins))
		return 0;
	snprintf(out, 4u, "P%c%c", pins[2u * n], pins[2u * n + 1u]);
	return 1;
}

/* The pin a command names, as the emulator has it: a number on an ESP, PXN on
 * an STM32 or an Arduino, and an Arduino's own numbers as well. NULL, or what
 * the name should have been. */
static const char *board_pin(const board *b, const char *word, char out[8])
{
	char         *end = NULL;
	unsigned long n;
	const size_t  length = word != NULL ? strlen(word) : 0u;
	const int     port = length >= 3u && length <= 4u && toupper((unsigned char)word[0]) == 'P' &&
	                     isalpha((unsigned char)word[1]) && isdigit((unsigned char)word[2]);

	if (is_arduino(b) && length > 0u && !port && arduino_pin(b, word, out))
		return NULL;
	if (is_arduino(b) || is_stm32_flash(b)) {
		n = port ? strtoul(word + 2, &end, 10) : 99u;
		if (!port || *end != '\0' || n > (is_arduino(b) ? 7u : 15u) ||
		    (is_stm32_flash(b) && toupper((unsigned char)word[1]) > (is_stm32f1(b) ? 'E' : 'H')))
			return is_arduino(b) ? "the board's number, 13 or A0, or a port's, PB5" : is_stm32f1(b) ?
			       "PXN, X a port A to E, N 0 to 15" : "PXN, X a port A to H, N 0 to 15";
		snprintf(out, 8u, "P%c%lu", toupper((unsigned char)word[1]), n);
		return NULL;
	}
	n = length > 0u && isdigit((unsigned char)word[0]) ? strtoul(word, &end, 10) : 99u;
	if (end == NULL || *end != '\0' || n > 48u)
		return "N, the chip's number for it";
	snprintf(out, 8u, "%lu", n);
	return NULL;
}

/* The object in the emulator that the chip's pins, ADC and I2C are asked
 * through, where it is one. */
static const char *chip_path(const board *b)
{
	return is_arduino(b) ? "/machine/mcu" : "/machine/soc";
}

/* Whether a power cut within a flash operation can be had of the board. */
static int flash_cuts(const board *b)
{
	return esp_wifi_chip(b) || is_stm32_flash(b) || is_arduino(b);
}

/* The parts as esp-parts takes them (hw/i2c/esp_parts.c), into `parts`. */
static void i2c_device(const hull_machine *m, char *parts, size_t cap)
{
	size_t at = (size_t)snprintf(parts, cap, "esp-parts,id=parts,parts=");

	for (unsigned i = 0u; i < m->i2c_count && at < cap; i++)
		at += (size_t)snprintf(parts + at, cap - at, "%s%s=%s:%s:%s", i > 0u ? ",," : "", m->i2c[i].name,
		                       m->i2c[i].kind->device, m->i2c[i].address, m->i2c[i].bus);
}

/* (tuning (pc (i2c (device ...)))): a board's parts, each at its kind's usual
 * address and by its kind's name where the file says no other. */
static const char *read_i2c(hull_machine *m, const hull_sexpr_doc *doc, const hull_sexpr_form *pc)
{
	const board     *b = board_named(m->machine_type);
	hull_sexpr_form  entry;
	hull_sexpr_form  item;

	if (!hull_access_find(doc, pc, "i2c", &entry))
		return NULL;
	if (!esp_wifi_chip(b) && !is_stm32f1(b) && !is_stm32l4(b) && !is_arduino(b))
		return "(i2c ...) is of a board with an ESP32, C3, C6, S3, ESP8266, STM32F1 (stm32vldiscovery, "
		       "bluepill) or STM32L475 (b-l475e-iot01a), or an Arduino";
	hull_sexpr_child(doc, &entry, &item);
	while (hull_sexpr_next(doc, &item, &item)) {
		char       *type = hull_access_value(doc, &item, "type");
		char       *address = hull_access_value(doc, &item, "address");
		char       *name = hull_access_value(doc, &item, "name");
		char       *bus = hull_access_value(doc, &item, "bus");
		i2c_part   *part = &m->i2c[m->i2c_count];
		const char *wrong = NULL;

		if (m->i2c_count == I2C_MAX)
			wrong = "there are too many parts on the I2C bus: eight at most";
		for (size_t i = 0u; wrong == NULL && type != NULL && i < sizeof i2c_kinds / sizeof i2c_kinds[0]; i++)
			if (i2c_kinds[i].address != NULL && strcmp(type, i2c_kinds[i].name) == 0)
				part->kind = &i2c_kinds[i];
		if (wrong == NULL && part->kind == NULL)
			wrong = "a part's type is sht31, bme280, tmp105, ds1338, at24c256, ssd1306, as5600 or ldc1614";
		if (wrong == NULL) {
			const char *called = name != NULL ? name : part->kind->name;

			if (strlen(called) >= sizeof part->name)
				wrong = "a part's name is 31 letters at most";
			snprintf(part->name, sizeof part->name, "%s", called);
			snprintf(part->address, sizeof part->address, "%s", address != NULL ? address : part->kind->address);
			snprintf(part->bus, sizeof part->bus, "%s", bus != NULL ? bus : is_stm32f1(b) || is_stm32l4(b) ? "i2c1" : "i2c0");
			/* What the chip has: an STM32F1 I2C1 and I2C2, named as ST
			 * numbers them, an ESP8266 a bus on its pins 4 and 5 alone, a
			 * C3 or C6 one controller, an Arduino its TWI, and any of the rest two buses on
			 * pins besides. */
			if (is_stm32f1(b)) {
				if (strcmp(part->bus, "i2c1") != 0 && strcmp(part->bus, "i2c2") != 0)
					wrong = "an STM32F1's buses are (bus \"i2c1\"), on PB6/PB7 or PB8/PB9 remapped, "
					        "and (bus \"i2c2\"), on PB10/PB11";
			} else if (is_stm32l4(b)) {
				if (strncmp(part->bus, "i2c", 3u) != 0 && strncmp(part->bus, "gpio", 4u) != 0)
					wrong = "an STM32L475's buses are (bus \"i2c1\"), (bus \"i2c2\") and (bus \"i2c3\")";
				else if (strchr("123", part->bus[3]) == NULL)
					wrong = "an STM32L475's buses are (bus \"i2c1\"), (bus \"i2c2\") and (bus \"i2c3\")";
			} else if (is_arduino(b)) {
				if (strcmp(part->bus, "i2c0") != 0)
					wrong = "an Arduino has one I2C bus, on its SDA and SCL, an Uno's A4 and A5";
			} else if (strcmp(part->bus, "i2c2") == 0 || strcmp(part->bus, "i2c3") == 0)
				wrong = "an ESP's buses are (bus \"i2c0\") and (bus \"i2c1\"), or two pins, (bus \"gpioSDA-SCL\")";
			else if (strcmp(b->chip, "esp8266") == 0 && strcmp(part->bus, "i2c0") != 0)
				wrong = "an ESP8266's bus is on its pins 4 and 5, and it has no other: (bus ...) is of the "
				        "ESP32s";
			else if (strcmp(part->bus, "i2c1") == 0 &&
			         (strcmp(b->chip, "esp32c3") == 0 || strcmp(b->chip, "esp32c6") == 0))
				wrong = "a C3 or C6 has one I2C controller: (bus \"i2c0\"), or two pins, (bus \"gpio6-7\")";
			for (unsigned i = 0u; i < m->i2c_count; i++) {
				if (strcmp(m->i2c[i].name, part->name) == 0)
					wrong = "two parts on the I2C bus have one name: (name ...) tells them apart";
				if (strcmp(m->i2c[i].address, part->address) == 0 && strcmp(m->i2c[i].bus, part->bus) == 0)
					wrong = "two parts on one I2C bus have one address: (address ...) moves one, where the "
					        "part can be moved, or (bus ...) puts it on another";
			}
			m->i2c_count++;
		}
		free(type);
		free(address);
		free(name);
		free(bus);
		if (wrong != NULL)
			return wrong;
	}
	return NULL;
}

/* The thermometers as onewire-parts takes them (hw/sensor/onewire.c). */
static void onewire_device(const hull_machine *m, char *parts, size_t cap)
{
	size_t at = (size_t)snprintf(parts, cap, "onewire-parts,id=onewire,parts=");

	for (unsigned i = 0u; i < m->onewire_count && at < cap; i++)
		at += (size_t)snprintf(parts + at, cap - at, "%s%s=%s:%s:%s", i > 0u ? ",," : "", m->onewire[i].name,
		                       m->onewire[i].type, m->onewire[i].pin, m->onewire[i].address + 3);
}

/* (tuning (pc (onewire (device ...)))): thermometers, each on a pin of the
 * chip's with the line's pull-up, and a number of its own where the file gives
 * none. An Uno's pins are by the board's numbers too. */
static const char *read_onewire(hull_machine *m, const hull_sexpr_doc *doc, const hull_sexpr_form *pc)
{
	const board     *b = board_named(m->machine_type);
	hull_sexpr_form  entry;
	hull_sexpr_form  item;

	if (!hull_access_find(doc, pc, "onewire", &entry))
		return NULL;
	if (!esp_wifi_chip(b) && !is_stm32l4(b) && !is_arduino(b))
		return "(onewire ...) is of a board with an ESP32, C3, C6, S3 or ESP8266, an STM32L475 (b-l475e-iot01a) or "
		       "an Arduino";
	hull_sexpr_child(doc, &entry, &item);
	while (hull_sexpr_next(doc, &item, &item)) {
		char         *type = hull_access_value(doc, &item, "type");
		char         *pin = hull_access_value(doc, &item, "pin");
		char         *address = hull_access_value(doc, &item, "address");
		char         *name = hull_access_value(doc, &item, "name");
		onewire_part *part = &m->onewire[m->onewire_count];
		const char   *called = name != NULL ? name : type;
		const char   *family = type == NULL ? "" : strcmp(type, "ds18b20") == 0 ? "28" : strcmp(type, "ds1822") == 0 ? "22" : "10";
		const char   *wrong = NULL;

		if (m->onewire_count == ONEWIRE_MAX)
			wrong = "there are too many parts on the 1-Wire lines: sixteen at most";
		else if (type == NULL || pin == NULL)
			wrong = "out of memory";
		else if (strlen(called) >= sizeof part->name)
			wrong = "a part's name is 31 letters at most";
		else if (address != NULL && strncmp(address, family, 2u) != 0)
			wrong = "a part's number begins with its family, 28 for a ds18b20, 22 for a ds1822 and 10 for a ds18s20";
		if (wrong == NULL) {
			const int           number = pin[0] != 'P';

			snprintf(part->name, sizeof part->name, "%s", called);
			snprintf(part->type, sizeof part->type, "%s", type);
			snprintf(part->pin, sizeof part->pin, "%s", pin);
			if (address != NULL)
				snprintf(part->address, sizeof part->address, "%s", address);
			else
				snprintf(part->address, sizeof part->address, "%s-48554c4c%04x", family, m->onewire_count + 1u);
			if (is_arduino(b) && number) {
				if (!arduino_pin(b, pin, part->pin))
					wrong = "an Arduino's pins are by the board's numbers, 14 to 19 an Uno's A0 to A5, or a "
					        "port's as PD2";
			} else if (!number && esp_wifi_chip(b)) {
				wrong = "an ESP's pins are by their numbers: (pin 4)";
			} else if (number && !esp_wifi_chip(b)) {
				wrong = "this board's pins are by their ports: (pin PB4)";
			}
			for (unsigned i = 0u; i < m->onewire_count; i++) {
				if (strcmp(m->onewire[i].name, part->name) == 0)
					wrong = "two parts on the 1-Wire lines have one name: (name ...) tells them apart";
				if (strcmp(m->onewire[i].address, part->address) == 0)
					wrong = "two parts on the 1-Wire lines have one number, which no two are made with";
			}
			m->onewire_count++;
		}
		free(type);
		free(pin);
		free(address);
		free(name);
		if (wrong != NULL)
			return wrong;
	}
	return NULL;
}

/* (tuning (pc (spi (device ...)))): a part on an STM32L475's SPI, its select a
 * pin. */
static void panel_device(const panel *p, char *out, size_t cap)
{
	snprintf(out, cap, "spi-panel,id=panel,kind=%s,spi=%d,select=%s,dc=%s%s%s%s%s%s%s%s%s%s%s,width=%ld,height=%ld,turn=%d,"
	         "inverted=%s", p->kind, p->spi, p->select, p->dc, p->reset[0] != '\0' ? ",reset=" : "", p->reset,
	         p->light[0] != '\0' ? ",light=" : "", p->light, p->busy[0] != '\0' ? ",busy=" : "", p->busy,
	         p->clock[0] != '\0' ? ",clock=" : "", p->clock, p->data[0] != '\0' ? ",data=" : "", p->data,
	         p->width, p->height, p->turn, p->inverted ? "on" : "off");
}

static int has_panels(const board *b)
{
	return b != NULL && b->chip != NULL && (strcmp(b->chip, "esp32") == 0 || strcmp(b->chip, "esp32c3") == 0 ||
	                                        strcmp(b->chip, "esp32c6") == 0 || strcmp(b->chip, "esp32s3") == 0);
}

/* Whether a board's SPI can have an SD card, on `bus`, spi0 to spi3. */
static int has_card_on(const board *b, int bus)
{
	if (is_arduino(b))
		return bus == 0;
	if (is_stm32f1(b))
		return bus == 1 || bus == 2;
	if (is_stm32l4(b))
		return bus >= 1;
	return has_panels(b) && (bus == 2 || (bus == 3 && b->chip[5] != 'c'));
}

/* An SD card's entry, on `bus` and selected by `select`, into `m`'s. */
static const char *read_card(hull_machine *m, const hull_sexpr_doc *doc, const hull_sexpr_form *item,
                             const char *bus, const char *select, const char *name)
{
	const board    *b = board_named(m->machine_type);
	sd_card        *c = &m->card;
	char           *image = hull_access_value(doc, item, "image");
	char           *size = hull_access_value(doc, item, "size");
	char           *cut = hull_access_value(doc, item, "power_cut");
	hull_sexpr_form bad;
	hull_sexpr_form block;
	const int       mmc = bus != NULL && strcmp(bus, "sdmmc") == 0;
	const char     *wrong = NULL;

	if (c->name[0] != '\0')
		wrong = "a board has one SD card at most";
	else if (mmc && (!has_panels(b) || b->chip[5] == 'c'))
		wrong = "(bus sdmmc) is an ESP32's or S3's own controller for cards";
	else if (mmc && (select != NULL || cut != NULL || hull_access_find(doc, item, "bad", &bad)))
		wrong = "a card on sdmmc is on the controller's own pins, with no (select ...), and has no (bad ...) blocks or "
		        "(power_cut N) there: on an SPI it has";
	else if (!mmc && (bus == NULL || select == NULL))
		wrong = "an SD card is on a (bus ...), selected by a (select PIN)";
	else if (!mmc && !has_card_on(b, bus[3] - '0'))
		wrong = "an SD card is on an Arduino's spi0, an STM32F1's spi1 or spi2, an STM32L475's spi1 to spi3, an "
		        "ESP32's or S3's spi2, spi3 or sdmmc, or a C3's or C6's spi2";
	else if (!mmc && (select[0] == 'P') != (b->chip == NULL))
		wrong = b->chip == NULL ? "an SD card's (select ...) is a port's pin: PB2, an Arduino Uno's 10, or PA4" :
		                          "an ESP's pins are numbers";
	else if (!mmc && strlen(select) >= sizeof c->select)
		wrong = "such a board has no such pin";
	else if (image == NULL && size == NULL)
		wrong = "an SD card has an (image FILE), a (size \"64M\") of zeros, or both";
	else if (is_arduino(b) && (m->nic != NULL || m->can[0] != NULL) &&
	         strcmp(mmc ? "" : select, strstr(b->name, "mega") != NULL ? "PB4" : "PB2") == 0)
		wrong = "an Arduino's Ethernet or CAN chip is selected by pin 10: its shield's card is by pin 4, PD4 on an "
		        "Uno and PG5 on a Mega";
	if (wrong == NULL) {
		c->spi = mmc ? SDMMC : bus[3] - '0';
		c->size = size != NULL ? (uint64_t)hull_size_mib(size) << 20 : 0u;
		c->cut = cut != NULL ? strtol(cut, NULL, 10) : 0;
		snprintf(c->select, sizeof c->select, "%s", mmc ? "sdmmc" : select);
		if (image != NULL && (c->image = hull_access_path(doc, image)) == NULL)
			wrong = "the SD card's image's path cannot be read";
		if (snprintf(c->name, sizeof c->name, "%s", name != NULL ? name : "sd_card") >= (int)sizeof c->name)
			wrong = "a part's name is 31 letters at most";
	}
	if (wrong == NULL && hull_access_find(doc, item, "bad", &bad) && hull_sexpr_child(doc, &bad, &block)) {
		size_t at = 0u;

		while (hull_sexpr_next(doc, &block, &block)) {
			char   value[16];
			size_t n = 0u;

			if (hull_sexpr_value(doc, &block, (uint8_t *)value, sizeof value - 1u, &n) != HULL_SEXPR_OK)
				break;
			value[n] = '\0';
			at += (size_t)snprintf(c->bad + at, sizeof c->bad - at, "%s%s", at > 0u ? "/" : "", value);
			if (at >= sizeof c->bad) {
				wrong = "an SD card's (bad ...) lists more blocks than can be told";
				break;
			}
		}
	}
	free(image);
	free(size);
	free(cut);
	return wrong;
}

/* A display's entry, `type` on `bus` selected by `select`, into `m`'s. */
static const char *read_panel(hull_machine *m, const hull_sexpr_doc *doc, const hull_sexpr_form *item,
                              const char *type, const char *bus, const char *select, const char *name)
{
	static const char *const keys[] = { "dc", "reset", "light", "busy", "clock", "data", "width", "height",
	                                     "turn", "inverted" };
	const int                paper = strcmp(type, "ssd1680") == 0;
	const board             *b = board_named(m->machine_type);
	panel                   *p = &m->panel;
	char                    *value[sizeof keys / sizeof keys[0]];
	const char              *wrong = NULL;

	for (size_t i = 0u; i < sizeof keys / sizeof keys[0]; i++)
		value[i] = hull_access_value(doc, item, keys[i]);
	if (!has_panels(b))
		wrong = "a display, an st7789, ili9341 or ssd1680, is on the SPI of a board with an ESP32, C3, C6 or S3";
	else if (p->kind[0] != '\0' && !p->own)
		wrong = "a board has one display on its SPI at most";
	else if (bus == NULL || select == NULL || value[0] == NULL)
		wrong = "a display is wired to a (bus ...), a (select PIN) and a (dc PIN)";
	else if (strcmp(bus, "spi2") != 0 && (strcmp(bus, "spi3") != 0 || b->chip[5] == 'c'))
		wrong = "a display is on spi2, or on an ESP32's or ESP32-S3's spi3: spi1 is the flash's";
	else if (paper && (value[2] != NULL || value[9] != NULL))
		wrong = "an e-paper has no (light ...) and is not (inverted ...)";
	else if (!paper && value[3] != NULL)
		wrong = "(busy PIN) is an e-paper's, an ssd1680's";
	for (size_t i = 0u; wrong == NULL && i < 6u; i++)
		if (value[i] != NULL && value[i][0] == 'P')
			wrong = "an ESP's pins are numbers";
	if (wrong == NULL && select[0] == 'P')
		wrong = "an ESP's pins are numbers";
	if (wrong == NULL) {
		p->width = value[6] != NULL ? strtol(value[6], NULL, 10) : paper ? 122 : 240;
		p->height = value[7] != NULL ? strtol(value[7], NULL, 10) : paper ? 250 : 320;
		p->turn = value[8] != NULL ? atoi(value[8]) : 0;
		/* An ST7789's glass is an IPS one all but always. */
		p->inverted = value[9] != NULL ? strcmp(value[9], "true") == 0 : strcmp(type, "st7789") == 0;
		p->spi = bus[3] - '0';
		p->own = 0;
		if (paper && (p->width > 176 || p->height > 296))
			wrong = "an SSD1680's glass is 176 wide and 296 high at most, as its chip holds it: "
			        "(turn 90) is one seen on its side";
		else if (p->width > 240 || p->height > 320)
			wrong = "such a display's glass is 240 wide and 320 high at most, as its chip holds it: "
			        "(turn 90) is one seen on its side";
		if (snprintf(p->name, sizeof p->name, "%s", name != NULL ? name : type) >= (int)sizeof p->name)
			wrong = "a part's name is 31 letters at most";
		snprintf(p->kind, sizeof p->kind, "%s", type);
		snprintf(p->select, sizeof p->select, "%s", select);
		snprintf(p->dc, sizeof p->dc, "%s", value[0]);
		snprintf(p->reset, sizeof p->reset, "%s", value[1] != NULL ? value[1] : "");
		snprintf(p->light, sizeof p->light, "%s", value[2] != NULL ? value[2] : "");
		snprintf(p->busy, sizeof p->busy, "%s", value[3] != NULL ? value[3] : "");
		snprintf(p->clock, sizeof p->clock, "%s", value[4] != NULL ? value[4] : "");
		snprintf(p->data, sizeof p->data, "%s", value[5] != NULL ? value[5] : "");
	}
	for (size_t i = 0u; i < sizeof keys / sizeof keys[0]; i++)
		free(value[i]);
	return wrong;
}

static const char *read_spi(hull_machine *m, const hull_sexpr_doc *doc, const hull_sexpr_form *pc)
{
	hull_sexpr_form entry;
	hull_sexpr_form item;

	if (m->machine_type != NULL && strcmp(m->machine_type, WAVESHARE_LCD) == 0)
		m->panel = (panel){ .kind = "st7789", .name = "lcd", .select = "14", .dc = "15", .reset = "21", .light = "22",
		                    .clock = "7", .data = "6",
		                    .spi = 2, .width = 240, .height = 240, .own = 1, .inverted = 1 };
	if (!hull_access_find(doc, pc, "spi", &entry))
		return NULL;
	if (!is_stm32l4(board_named(m->machine_type)) && !has_panels(board_named(m->machine_type)) &&
	    !is_stm32f1(board_named(m->machine_type)) && !is_arduino(board_named(m->machine_type)))
		return "(spi ...) is of a board with an STM32L475 (b-l475e-iot01a), or an ESP32, C3, C6 or S3, for a display; "
		       "and of those, an STM32F1's and an Arduino's for an SD card";
	hull_sexpr_child(doc, &entry, &item);
	while (hull_sexpr_next(doc, &item, &item)) {
		char       *type = hull_access_value(doc, &item, "type");
		char       *pin = hull_access_value(doc, &item, "select");
		char       *name = hull_access_value(doc, &item, "name");
		char       *bus = hull_access_value(doc, &item, "bus");
		i2c_part   *part = &m->i2c[m->i2c_count];
		const char *wrong = NULL;

		if (type != NULL && strcmp(type, "as5047p") != 0) {
			wrong = strcmp(type, "sd_card") == 0 ? read_card(m, doc, &item, bus, pin, name) :
			                                       read_panel(m, doc, &item, type, bus, pin, name);
			free(type);
			free(pin);
			free(name);
			free(bus);
			if (wrong != NULL)
				return wrong;
			continue;
		}
		if (!is_stm32l4(board_named(m->machine_type)))
			wrong = "an as5047p is on the SPI of a board with an STM32L475 (b-l475e-iot01a)";
		else if (pin != NULL && pin[0] != 'P')
			wrong = "an STM32's pins are PA0 to PH15";
		else if (m->i2c_count == I2C_MAX)
			wrong = "there are too many parts on the board's buses: eight at most";
		for (size_t i = 0u; wrong == NULL && type != NULL && i < sizeof i2c_kinds / sizeof i2c_kinds[0]; i++)
			if (i2c_kinds[i].address == NULL && strcmp(type, i2c_kinds[i].name) == 0)
				part->kind = &i2c_kinds[i];
		if (wrong == NULL && (part->kind == NULL || pin == NULL || bus == NULL))
			wrong = "a part on SPI is an as5047p, with its (bus ...) and (select PIN)";
		if (wrong == NULL) {
			const char *called = name != NULL ? name : part->kind->name;

			if (strlen(called) >= sizeof part->name)
				wrong = "a part's name is 31 letters at most";
			snprintf(part->name, sizeof part->name, "%s", called);
			snprintf(part->address, sizeof part->address, "%s", pin);
			snprintf(part->bus, sizeof part->bus, "%s", bus);
			part->spi = 1;
			for (unsigned i = 0u; i < m->i2c_count; i++) {
				if (strcmp(m->i2c[i].name, part->name) == 0)
					wrong = "two parts on the board's buses have one name: (name ...) tells them apart";
				if (m->i2c[i].spi && strcmp(m->i2c[i].address, part->address) == 0)
					wrong = "two parts on SPI are selected by one pin";
			}
			m->i2c_count++;
		}
		free(type);
		free(pin);
		free(name);
		free(bus);
		if (wrong != NULL)
			return wrong;
	}
	for (unsigned i = 0u; m->card.name[0] != '\0' && i <= m->i2c_count; i++) {
		const char *called = i < m->i2c_count ? m->i2c[i].name : m->panel.name;
		const char *pin = i < m->i2c_count ? (m->i2c[i].spi ? m->i2c[i].address : "") : m->panel.select;

		if (strcmp(called, m->card.name) == 0)
			return "two parts on the board's buses have one name: (name ...) tells them apart";
		if (strcmp(pin, m->card.select) == 0)
			return "two parts on SPI are selected by one pin";
	}
	return NULL;
}

/* What the plan asks, read into `m`: NULL, or why it cannot be run. */
static const char *read_plan(hull_machine *m, const hull_sexpr_doc *doc,
                             const hull_sexpr_form *machine)
{
	hull_sexpr_form entry;
	hull_sexpr_form top;
	const char     *wrong;
	char           *source = hull_access_value(doc, machine, "source");
	char           *mutable_text = hull_access_value(doc, machine, "mutable");
	char           *display = hull_access_value(doc, machine, "display");
	int             wanted = 0;

	m->direct = mutable_text != NULL && strcmp(mutable_text, "direct") == 0;
	free(mutable_text);
	/* (audio (log PATH) (record DIR)), each against the spec's directory. */
	{
		hull_sexpr_form audio;

		if (hull_access_find(doc, machine, "audio", &audio)) {
			char *log = hull_access_value(doc, &audio, "log");
			char *record = hull_access_value(doc, &audio, "record");

			m->audio_wanted = 1;
			m->audio_log = log != NULL ? hull_access_path(doc, log) : NULL;
			m->audio_record = record != NULL ? hull_access_path(doc, record) : NULL;
			free(log);
			free(record);
			if ((log != NULL && m->audio_log == NULL) || (record != NULL && m->audio_record == NULL))
				return "the audio log's or recording's path cannot be read";
		}
	}
	{
		char *arch = hull_access_value(doc, machine, "arch");

		m->arm64 = arch != NULL && strcmp(arch, "arm64") == 0;
		free(arch);
	}
	if (source != NULL && strncmp(source, "media:", 6u) == 0)
		wanted = strcmp(source + 6, "cdrom") == 0 ? 'c' : strcmp(source + 6, "disk") == 0 ? 'd' :
		         strcmp(source + 6, "floppy") == 0 ? 'f' : 0;
	else if (source != NULL && strncmp(source, "image:", 6u) == 0)
		wanted = 'd';
	m->boot = wanted == 'c' ? 'd' : wanted == 'd' ? 'c' : 'a';
	if (wanted == 0) {
		free(source);
		free(display);
		return "a pc machine's source is the drive it boots: \"media:cdrom\", \"media:disk\" or "
		       "\"media:floppy\"; or an \"image:\" of a disk";
	}
	if (display != NULL && strcmp(display, "window") == 0) {
		hull_sexpr_form screen;

		if (!hull_sexpr_first(doc, &top) || !hull_access_find(doc, &top, "screen", &screen) ||
		    (m->display = hull_access_value(doc, &screen, "display")) == NULL) {
			free(source);
			free(display);
			return "(display window) needs an X display, and the run gave none: DISPLAY is not "
			       "set where hull ran";
		}
		m->xauthority = hull_access_value(doc, &screen, "xauthority");
	}
	/* (devices (pci ...)): a card of the host's given whole by VFIO, as a
	 * vm's are (section 4.13) -- a GPU being Windows' one route to native
	 * 3D (section 5.2). A PC's alone, a board having no PCI bus. */
	{
		const char *why = hull_access_devices(doc, machine, m->device, &m->device_count);

		if (why != NULL) {
			free(source);
			free(display);
			return why;
		}
		for (unsigned i = 0u; i < m->device_count; i++)
			if (m->device[i].kind != HULL_DEVICE_PCI || m->device[i].root) {
				free(source);
				free(display);
				return "a pc machine takes a card of the host's by (devices (pci ADDRESS)); "
				       "its USB, serial and parallel ports are not given it yet";
			}
		if (m->device_count > PC_MAX_CARDS) {
			free(source);
			free(display);
			return "a pc machine takes four cards of the host's at most";
		}
		if (m->device_count > 0u && board_named(m->machine_type) != NULL) {
			free(source);
			free(display);
			return "a board has no PCI bus for (devices (pci ...))";
		}
	}
	m->vnc = display != NULL && strcmp(display, "vnc") == 0;
	m->local = display != NULL && strcmp(display, "local") == 0;
	free(display);
	/* An image: source is the first disk, before any (media ...). */
	if (source[0] == 'i') {
		char *path = hull_access_path(doc, source + 6);

		wrong = path != NULL ? add_image(m, 'd', path) : "out of memory";
		free(path);
		if (wrong != NULL) {
			free(source);
			return wrong;
		}
	}
	free(source);
	if ((wrong = read_network(m, doc, machine)) != NULL || (wrong = read_door(m, doc)) != NULL)
		return wrong;
	m->memory = hull_access_value(doc, machine, "memory");
	m->cpus   = hull_access_value(doc, machine, "cpus");
	m->name   = hull_access_value(doc, machine, "hostname");
	if (hull_access_find(doc, machine, "tuning", &entry)) {
		hull_sexpr_form pc;
		hull_sexpr_form box;

		if (m->box && hull_access_find(doc, &entry, "86box", &box)) {
			m->box_machine = hull_access_value(doc, &box, "machine");
			m->box_cpu     = hull_access_value(doc, &box, "cpu");
			m->box_video   = hull_access_value(doc, &box, "video");
			m->box_sound   = hull_access_value(doc, &box, "sound");
		}

		if (hull_access_find(doc, &entry, "pc", &pc)) {
			m->machine_type = hull_access_value(doc, &pc, "machine");
			m->vga          = hull_access_value(doc, &pc, "vga");
			{
				char *text = hull_access_value(doc, &pc, "gpu");

				if (text != NULL) {
					m->gpu = strcmp(text, "venus") == 0 ? 2 : strcmp(text, "virgl") == 0;
					free(text);
				}
			}
			m->cpu          = hull_access_value(doc, &pc, "cpu");
			m->tpm          = hull_access_true(doc, &pc, "tpm");
			{
				char *text = hull_access_value(doc, &pc, "boot_key");

				if (text != NULL) {
					m->boot_key = strtol(text, NULL, 10);
					free(text);
					if (m->boot_key < 1 || m->boot_key > 3600)
						return "pc's boot_key is seconds, at most an hour's";
				}
			}
			{
				char *smc = hull_access_value(doc, &pc, "smc");

				if (smc != NULL) {
					m->smc = hull_access_path(doc, smc);
					free(smc);
					if (m->smc == NULL)
						return "the SMC key's path cannot be read";
				}
			}
			{
				char *initrd = hull_access_value(doc, &pc, "initrd");
				char *dtb    = hull_access_value(doc, &pc, "dtb");
				char *icount = hull_access_value(doc, &pc, "icount");

				m->append = hull_access_value(doc, &pc, "append");
				if (initrd != NULL && (m->initrd = hull_access_path(doc, initrd)) == NULL) {
					free(initrd);
					free(dtb);
					free(icount);
					return "the initrd's path cannot be read";
				}
				free(initrd);
				if (dtb != NULL && (m->dtb = hull_access_path(doc, dtb)) == NULL) {
					free(dtb);
					free(icount);
					return "the device tree's path cannot be read";
				}
				free(dtb);
				if (icount != NULL)
					m->icount = (int)strtol(icount, NULL, 10);
				free(icount);
				{
					char *cut = hull_access_value(doc, &pc, "power_cut");

					m->power_cut = cut != NULL ? strtol(cut, NULL, 10) : 0;
					free(cut);
				}
				m->flash_faults[0] = '\0';
				if (!faults_of(doc, &pc, "flash", "", m->flash_faults, sizeof m->flash_faults) ||
				    !faults_of(doc, &pc, "nand", "nand.", m->flash_faults, sizeof m->flash_faults))
					return "(flash ...) and (nand ...) say more than a board's flash can be told";
				{
					hull_sexpr_form nand;

					if (hull_access_find(doc, &pc, "nand", &nand)) {
						char *image = hull_access_value(doc, &nand, "image");

						m->nand = 1;
						if (image != NULL) {
							m->nand_image = hull_access_path(doc, image);
							free(image);
							if (m->nand_image == NULL)
								return "the NAND's image's path cannot be read";
						}
					}
				}
				m->boot0 = hull_access_true(doc, &pc, "boot0");
				{
					char *errata = hull_access_value(doc, &pc, "errata");

					m->errata = errata == NULL ? -1 : strcmp(errata, "true") == 0;
					free(errata);
				}
				{
					char *usb = hull_access_value(doc, &pc, "usb");

					m->usb_host = usb != NULL && strcmp(usb, "host") == 0;
					free(usb);
				}
				{
					char *burned = hull_access_value(doc, &pc, "efuse");

					m->efuse = burned != NULL ? hull_access_path(doc, burned) : NULL;
					if (burned != NULL && m->efuse == NULL) {
						free(burned);
						return "the efuse file's path cannot be read";
					}
					free(burned);
				}
				{
					char *slow = hull_access_value(doc, &pc, "slow_clock");

					m->slow_clock = slow != NULL ? strtol(slow, NULL, 10) : 0;
					free(slow);
					if (slow != NULL && (m->slow_clock < 50 || m->slow_clock > 200))
						return "(slow_clock N) is 50 to 200, a percentage of the oscillator's nominal rate";
				}
				{
					char *crystal = hull_access_value(doc, &pc, "can_crystal");

					m->can_crystal = crystal != NULL ? strtol(crystal, NULL, 10) : 0;
					free(crystal);
				}
				{
					char *crystal = hull_access_value(doc, &pc, "hse");

					m->hse = crystal != NULL ? strtol(crystal, NULL, 10) : 0;
					free(crystal);
					if (crystal != NULL && (m->hse < 4000000L || m->hse > 48000000L))
						return "(hse N) is the crystal on the board's HSE, 4000000 to 48000000 Hz";
				}
				{
					hull_sexpr_form stop;

					if (hull_access_find(doc, &pc, "stop", &stop)) {
						char *byte = hull_access_value(doc, &stop, "byte");
						long  value = byte != NULL ? strtol(byte, NULL, 10) : -1;

						free(byte);
						m->stop_says = hull_access_value(doc, &stop, "says");
						if (value < 0 || value > 255 || m->stop_says == NULL ||
						    strlen(m->stop_says) >= LINE_KEPT)
							return "(stop (byte N) (says LINE)) wants both, N 0 to 255 and "
							       "LINE under 256 bytes";
						m->stop_byte = (int)value;
					}
				}
				if (!supply_of(doc, &pc, m->supply, sizeof m->supply))
					return "(supply ...)'s runaway_percent and ram_percent are 0 to 100";
				{
					char *seed = hull_access_value(doc, &pc, "seed");

					if (seed != NULL) {
						m->seed = strtoul(seed, NULL, 10);
						m->seeded = 1;
					}
					free(seed);
				}
				/* Chance asked for and no seed given: one drawn, and
				 * said, so that what it found can be made again. */
				if (!m->seeded && (m->power_cut > 0 || m->flash_faults[0] != '\0' || m->supply[0] != '\0')) {
					uint32_t drawn = 0u;

					if (getrandom(&drawn, sizeof drawn, 0) != (ssize_t)sizeof drawn)
						drawn = (uint32_t)time(NULL);
					m->seed = drawn;
					m->seeded = 2;
				}
				if (m->icount > 10)
					return "(icount N) is 0 to 10, an instruction 2^N ns long";
			}
			{
				char *state = hull_access_value(doc, &pc, "state");

				if (state != NULL) {
					m->state = hull_access_path(doc, state);
					free(state);
					if (m->state == NULL)
						return "the state's path cannot be read";
				}
			}
			m->accel        = hull_access_value(doc, &pc, "accel");
			m->nic          = hull_access_value(doc, &pc, "nic");
			m->sound        = hull_access_value(doc, &pc, "sound");
			m->lora         = hull_access_value(doc, &pc, "lora");
			m->nrf24        = hull_access_value(doc, &pc, "nrf24");
			m->can[0]       = hull_access_value(doc, &pc, "can");
			m->can[1]       = hull_access_value(doc, &pc, "can2");
			{
				char *played = hull_access_value(doc, &pc, "speaker");
				char *heard = hull_access_value(doc, &pc, "microphone");

				if (played != NULL)
					m->speaker = hull_access_path(doc, played);
				if (heard != NULL && strcmp(heard, "tone") == 0)
					m->microphone = strdup(heard);
				else if (heard != NULL && strcmp(heard, "silence") != 0)
					m->microphone = hull_access_path(doc, heard);
				free(played);
				free(heard);
			}
			{
				char *cc1101 = hull_access_value(doc, &pc, "cc1101");

				if (cc1101 != NULL && m->lora != NULL) {
					free(cc1101);
					return "a board has one radio: (lora NAME) or (cc1101 NAME)";
				}
				if (cc1101 != NULL) {
					m->lora   = cc1101;
					m->cc1101 = 1;
				}
			}
			{
				hull_sexpr_form wifi;

				if (hull_access_find(doc, &pc, "wifi", &wifi)) {
					m->wifi_ssid     = hull_access_value(doc, &wifi, "ssid");
					m->wifi_password = hull_access_value(doc, &wifi, "password");
					m->station_password = hull_access_value(doc, &wifi, "station_password");
					m->station_ssid  = hull_access_value(doc, &wifi, "station_ssid");
					m->wifi_security = hull_access_value(doc, &wifi, "security");
					m->wifi_air      = hull_access_value(doc, &wifi, "air");
					/* On an air the access points are the air's: none of
					 * qemu's own to name or key. */
					if (m->wifi_air != NULL && (m->wifi_ssid != NULL || m->wifi_password != NULL ||
					                            m->station_password != NULL || m->station_ssid != NULL ||
					                            m->wifi_security != NULL))
						return "(wifi (air NAME)) joins the access points on the air: no (ssid ...), (password ...), "
						       "(station_password ...), (station_ssid ...) or (security ...) of qemu's beside it";
					if (m->wifi_security != NULL && strcmp(m->wifi_security, "wpa2") != 0 &&
					    m->wifi_password == NULL)
						return "(wifi (security wpa3|transition)) is of a network with a (password ...)";
					m->wifi_given    = m->wifi_air == NULL;
					{
						char *rekey = hull_access_value(doc, &wifi, "rekey");

						m->wifi_rekey = rekey != NULL ? strtol(rekey, NULL, 10) : 0;
						free(rekey);
						if (rekey != NULL && (m->wifi_password == NULL || m->wifi_rekey < 1 ||
						                      m->wifi_rekey > 86400))
							return "(wifi (rekey N)) is how many seconds, a day's at most, the access point of "
							       "(password ...) keeps its group's key";
					}
					if (m->wifi_password != NULL && m->wifi_ssid == NULL)
						return "(wifi (password ...)) is of the network (ssid ...) names";
					/* It is of the WiFi, which it is enough to say once. */
					if (m->nic == NULL)
						m->nic = strdup("wifi");
					if (m->nic == NULL)
						return "out of memory";
					if (strcmp(m->nic, "wifi") != 0)
						return "(wifi ...) is the access point beside an ESP32's WiFi, not beside another card";
				}
			}
			{
				char *pointer = hull_access_value(doc, &pc, "pointer");

				m->tablet = pointer != NULL && strcmp(pointer, "tablet") == 0;
				free(pointer);
			}
			if ((wrong = read_firmware(m, doc, &pc)) != NULL || (wrong = read_i2c(m, doc, &pc)) != NULL ||
			    (wrong = read_spi(m, doc, &pc)) != NULL || (wrong = read_onewire(m, doc, &pc)) != NULL)
				return wrong;
		}
	}
	/* The WiFi on an air: lcgamboa's MAC of an ESP32 or a C3, or hull's of
	 * an S3 or a C6, hull's air its one network. */
	if (m->wifi_air != NULL) {
		const board *b = board_named(m->machine_type);

		if (b == NULL || b->chip == NULL || is_esp8266(b) || !esp_wifi_chip(b))
			return "(wifi (air NAME)) is the WiFi of an ESP32, C3, C6 or S3 on an air";
		if (strlen(m->wifi_air) > 60u || strchr(m->wifi_air, '/') != NULL)
			return "a WiFi air's name is at most 60 characters and has no /";
		if (m->network || m->segment_count != 0u || m->port_count != 0u)
			return "(wifi (air NAME)) is the board's network: no (network nat), segments or ports beside it";
	}
	/* (bluetooth (air NAME)): a chip's Bluetooth LE on an air, on the WiFi's
	 * port where they name one air, as the two radios of a vm are. The
	 * WiFi's blocks are the radio's own, which either calibrates, so the
	 * chip has its WiFi with or without a network behind it. */
	if (hull_access_find(doc, machine, "bluetooth", &entry)) {
		const board *b = board_named(m->machine_type);

		m->ble_air = hull_access_value(doc, &entry, "air");
		if (m->ble_air == NULL)
			return "out of memory";
		if (b == NULL || b->chip == NULL ||
		    (strcmp(b->chip, "esp32") != 0 && strcmp(b->chip, "esp32c3") != 0 && strcmp(b->chip, "esp32s3") != 0))
			return "(bluetooth (air NAME)) is a vm's, or the Bluetooth LE of an ESP32, C3 or S3: the other chips' is "
			       "not emulated";
		if (strlen(m->ble_air) > 60u || strchr(m->ble_air, '/') != NULL)
			return "an air's name is at most 60 characters and has no /";
		if (m->nic == NULL && (m->nic = strdup("wifi")) == NULL)
			return "out of memory";
		if (strcmp(m->nic, "wifi") != 0)
			return "(bluetooth (air NAME)) is beside a chip's WiFi, not beside another card";
	}
	if (m->wifi_given && !esp_wifi_chip(board_named(m->machine_type)))
		return "(wifi ...) is the access point beside the WiFi of an ESP32, C3, C6, S3 or ESP8266, and this has none";
	if ((wrong = read_kernel(m)) != NULL)
		return wrong;
	{
		const board *b = board_named(m->machine_type);
		int          malta = b != NULL && b->chip != NULL && strcmp(b->chip, "malta") == 0;

		if ((m->initrd != NULL || m->append != NULL) && !malta && !is_mt7628(b) && m->kernel == NULL)
			return "(initrd ...) and (append ...) are a Linux's on a malta or a LinkIt Smart 7688, its kernel "
			       "the image: source, or an ELF's on a PC";
		if (m->dtb != NULL && !is_mt7628(b))
			return "(dtb ...) is a Linux's device tree on a LinkIt Smart 7688";
		if (m->flash_faults[0] != '\0' && (!flash_cuts(b) || is_arduino(b)) && !m->arm64)
			return "(flash ...) is of an ESP32's, C3's, C6's, S3's or ESP8266's flash, an STM32VLDISCOVERY's, "
			       "Blue Pill's or B-L475E-IOT01A's own, or an arm64 PC's variables'";
		if (m->nand && (b == NULL || b->chip == NULL || strcmp(b->chip, "esp32") != 0))
			return "(nand ...) is a W25N01GV on an ESP32's SPI2, and this board is no ESP32";
		if (m->supply[0] != '\0' && !esp_wifi_chip(b))
			return "(supply ...) is of an ESP32, C3, C6, S3 or ESP8266 board";
		if (m->slow_clock != 0 && !esp_wifi_chip(b))
			return "(slow_clock N) is of an ESP32's, C3's, C6's, S3's or ESP8266's slow oscillator";
		if (m->efuse != NULL && (!esp_wifi_chip(b) || is_esp8266(b)))
			return "(efuse FILE) is what an ESP32, C3, C6 or S3 has burned";
		if (m->boot0 && !is_stm32_flash(b))
			return "(boot0 true) is of an STM32VLDISCOVERY, Blue Pill or B-L475E-IOT01A, whose serial loader hull has";
		if (m->errata >= 0 && (m->nic == NULL || strcmp(m->nic, "enc28j60") != 0))
			return "(errata true|false) is of a chip whose errata hull has: an Arduino's (nic enc28j60)";
		if (m->hse != 0 && (b == NULL || strcmp(b->name, "b-l475e-iot01a") != 0))
			return "(hse N) is a crystal on a B-L475E-IOT01A's HSE, which comes with none";
		if (m->usb_host && (b == NULL || (strcmp(b->name, "b-l475e-iot01a") != 0 &&
		                                  strcmp(b->name, "bluepill") != 0 &&
		                                  (b->chip == NULL || strcmp(b->chip, "esp32s3") != 0))))
			return "(usb host) is a host on the USB of a B-L475E-IOT01A, a Blue Pill or an ESP32-S3 board, "
			       "the device controllers hull has";
		if (m->stop_byte >= 0 && b == NULL)
			return "(stop ...) is a board's; a PC's stop presses its power button";
		if (m->power_cut > 0 && !flash_cuts(b) && !m->arm64)
			return "(power_cut N) is of an ESP32's, C3's, C6's, S3's or ESP8266's flash, an STM32VLDISCOVERY's, "
			       "Blue Pill's, B-L475E-IOT01A's or Arduino's own, an arm64 PC's variables', and a NAND's in (media ...)";
		if (m->icount >= 0 && (b == NULL || strcmp(b->emulator, "ucsim_51") == 0))
			return "(icount N) is the clock of a board on qemu";
	}
	/* One radio on VSPI: an nRF24L01+ and a CC1101 are both wired with
	 * their chip select on GPIO 5, and a LoRa board's VSPI is its
	 * SX1276's, so neither shares a board with another radio. */
	if (m->nrf24 != NULL && m->cc1101)
		return "an nRF24L01+ and a CC1101 are both on an ESP32's VSPI with CS on GPIO 5: "
		       "a board has (nrf24 NAME) or (cc1101 NAME), not both";
	if (m->nrf24 != NULL && m->lora != NULL)
		return "an nRF24L01+ is on VSPI, CS on GPIO 5, where a LoRa board has its radio: "
		       "a board has (lora NAME) or (nrf24 NAME), not both";
	/* A LoRa radio, on the boards that carry an SX1276 as a Heltec's is
	 * wired, and a name for its air. */
	/* A CC1101, on an ESP32's VSPI as the SmartRC library wires it, on a
	 * board whose VSPI no SX1276 has. */
	if (m->cc1101 && (board_named(m->machine_type) == NULL || !is_esp(board_named(m->machine_type)) ||
	                  strcmp(board_named(m->machine_type)->chip, "esp32") != 0 ||
	                  has_sx1276(board_named(m->machine_type))))
		return "a CC1101 is on an ESP32's VSPI: esp32, esp32-devkitc, esp32-cam or m5stack-core";
	if (m->lora != NULL && !m->cc1101 && !has_sx1276(board_named(m->machine_type)))
		return "a LoRa radio is on heltec-wifi-lora-32, heltec-wifi-lora-32-v2, ttgo-lora32, "
		       "lilygo-t3-s3 (an SX1276 each) and heltec-wifi-lora-32-v3 (an SX1262) alone";
	if (m->lora != NULL && (strlen(m->lora) > 64u || strchr(m->lora, '/') != NULL))
		return "a LoRa air's name is at most 64 characters and has no /";
	/* A converter and a microphone on an ESP32's I2S, wherever the
	 * firmware routes it. */
	if (m->speaker != NULL || m->microphone != NULL) {
		const board *b = board_named(m->machine_type);
		const char  *why;

		if (!has_i2s(b))
			return "(speaker FILE) and (microphone ...) are what an ESP32's, C3's, C6's or S3's I2S "
			       "sends and hears; a PC's sound is (sound ...)";
		if (m->microphone != NULL && strcmp(m->microphone, "tone") != 0 &&
		    (why = hull_media_heard(m->microphone)) != NULL)
			return why;
	}
	/* A CAN controller's bus: the chips', wherever the firmware routes its
	 * two pins, or an MCP2515's; the transceiver is not modelled. */
	if ((m->can[0] != NULL || m->can[1] != NULL) && !has_can(board_named(m->machine_type)))
		return "(can NAME) is the CAN controller of an ESP32, C3, C6, S3, Blue Pill or B-L475E-IOT01A, or an MCP2515 "
		       "on an Uno's or a Duemilanove's SPI";
	if (m->can_crystal != 0 && (m->can[0] == NULL || !is_arduino(board_named(m->machine_type))))
		return "(can_crystal HZ) is of an MCP2515, an Arduino's (can NAME)";
	if (m->can_crystal != 0 && (m->can_crystal < 1000000L || m->can_crystal > 40000000L))
		return "(can_crystal HZ) is 1000000 to 40000000";
	if (m->can[0] != NULL && m->nic != NULL && is_arduino(board_named(m->machine_type)))
		return "(can NAME) and (nic ...) are both on an Arduino's SPI with their select on pin 10: one of them";
	if (m->can[1] != NULL && strcmp(board_named(m->machine_type)->name, "esp32c6") != 0 &&
	    (board_named(m->machine_type)->chip == NULL || strcmp(board_named(m->machine_type)->chip, "esp32c6") != 0))
		return "(can2 NAME) is the second CAN controller, which the ESP32-C6 alone has";
	/* An nRF24L01+, on the boards wired for one, on an air of the
	 * LoRa radios' kind: segment lora-NAME, its places NAME's. */
	if (m->nrf24 != NULL && !takes_nrf24(board_named(m->machine_type)))
		return "an nRF24L01+ is on esp32 and esp32-devkitc alone, on VSPI, CSN on GPIO 5, CE on 4, IRQ on 16";
	if (m->nrf24 != NULL && (strlen(m->nrf24) > 64u || strchr(m->nrf24, '/') != NULL))
		return "an nRF24L01+ air's name is at most 64 characters and has no /";
	/* VirtualBox's PC, in a qemu vm of its own: its media image files it
	 * opens -- VDI, VMDK, VHD, a raw disk by a descriptor -- by absolute
	 * path, its COM1 the run's console. A qcow2 it cannot open, qemu's
	 * version 3 being past VirtualBox's reader. */
	if (m->box == 2) {
		if (m->gpu != 0 && m->display == NULL && !m->local)
			return "(gpu virgl) and (gpu venus) are a screen's 3D: the machine needs "
			       "(display local) or (display window)";
		for (unsigned i = 0u; i < m->port_count; i++)
			if (m->port_udp[i])
				return "VirtualBox's PC forwards TCP ports here, not UDP";
		if ((wrong = read_media(m, doc, machine)) != NULL ||
		    (wrong = read_wake(m, doc, machine)) != NULL)
			return wrong;
		for (unsigned i = 0u; i < m->media_count; i++) {
			uint8_t head[4] = { 0 };
			int     fd;

			/* A collection is reassembled for it as it starts. */
			if (m->media[i].path == NULL)
				continue;
			if (m->media[i].path[0] != '/')
				return "VirtualBox takes a medium by its absolute path";
			if (m->media[i].type == 'd' && (fd = open(m->media[i].path, O_RDONLY | O_CLOEXEC)) >= 0) {
				ssize_t got = read(fd, head, sizeof head);

				close(fd);
				if (got == (ssize_t)sizeof head && memcmp(head, "QFI\xfb", 4u) == 0)
					return "VirtualBox cannot open a qcow2: `qemu-img convert -O vdi` makes "
					       "a VDI of it, which both run";
			}
		}
		return NULL;
	}
	/* 86Box's machine: a PC of a period, in its window, its media images
	 * by path, its COM1 the run's console. */
	if (m->box) {
		if (m->display == NULL)
			return "86Box runs a machine in its window: (display window)";
		if (m->box_machine == NULL)
			return "86Box needs its machine named: (tuning (86box (machine \"NAME\"))), "
			       "a name of 86Box's, as roms/machines has it";
		if ((wrong = read_media(m, doc, machine)) != NULL ||
		    (wrong = read_wake(m, doc, machine)) != NULL)
			return wrong;
		for (unsigned i = 0u; i < m->media_count; i++)
			if (m->media[i].path == NULL)
				return "86Box takes a medium as an image: file; a collection is not "
				       "reassembled for it yet";
		return NULL;
	}
	if (board_named(m->machine_type) == NULL && m->nic != NULL &&
	    (strcmp(m->nic, "w5500") == 0 || strcmp(m->nic, "enc28j60") == 0))
		return "(nic w5500) and (nic enc28j60) are an Arduino's chips on its SPI, not a PC's cards";
	/* A board: its firmware, the image: source, and none of a PC's parts. */
	if (board_named(m->machine_type) != NULL) {
		if (m->media_count != 1u || m->media[0].path == NULL)
			return "a board boots its firmware, an image: source: (source \"image:FIRMWARE\")";
		if (hull_access_find(doc, machine, "media", &entry))
			return "a board has no drives: its firmware is its image: source alone";
		/* A board with Ethernet has one card, its chip's -- an ESP32's
		 * open_eth, the LM3S6965's own MAC, the MPS2's LAN9118: on (network nat), with its
		 * ports, or on one segment. Any other board's serial port is all
		 * it has. */
		if (board_named(m->machine_type)->nic != NULL) {
			if (m->nic == NULL && is_esp8266(board_named(m->machine_type)) &&
			    (m->network || m->segment_count != 0u) && (m->nic = strdup("wifi")) == NULL)
				return "out of memory";
			/* A router's switch has five ports: the NAT the first, if
			 * there is one, and then the segments in their order. */
			if (is_mt7628(board_named(m->machine_type)) && (m->network ? 1u : 0u) + m->segment_count > 5u)
				return "a LinkIt Smart 7688's switch has five ports: (network nat) and segments, five at most";
			if (!is_mt7628(board_named(m->machine_type)) && (m->network ? 1u : 0u) + m->segment_count > 1u)
				return "a board has one Ethernet: (network nat) or one segment, not both";
			/* An Arduino's chip on its SPI: the W5500 of the Ethernet
			 * Shield 2, or on an Uno's pins a module's ENC28J60. An
			 * ESP32's WiFi, its own MAC to an access point in qemu, in
			 * place of its Ethernet, on the same network. */
			if (m->nic != NULL && is_arduino(board_named(m->machine_type))) {
				if (strcmp(m->nic, "w5500") != 0 && strcmp(m->nic, "enc28j60") != 0)
					return "an Arduino's Ethernet is a chip on its SPI: (nic w5500), the default, or on an "
					       "Uno or Duemilanove (nic enc28j60)";
				if (strcmp(m->nic, "enc28j60") == 0 && !takes_enc28j60(board_named(m->machine_type)))
					return "(nic enc28j60) is an Uno's or a Duemilanove's, its INT on pin 2, INT0; a Mega's "
					       "network is its W5500";
			} else if (m->nic != NULL && (!esp_chip_card(m) || !esp_wifi_chip(board_named(m->machine_type)) ||
			                       (strcmp(m->nic, "emac") == 0 &&
			                        strcmp(board_named(m->machine_type)->chip, "esp32") != 0)))
				return "a board's Ethernet is its chip's: no (nic …) but the (nic wifi) of an ESP32, C3, C6, S3 or ESP8266, "
				       "an ESP32's (nic emac), its own MAC with a LAN8720, and an Arduino's (nic w5500) or (nic enc28j60)";
		} else if (m->network || m->segment_count != 0u || m->port_count != 0u) {
			return "a board's serial port is its one way in: no network, segments or ports";
		}
		if (m->vnc || m->display != NULL || m->vga != NULL || m->sound != NULL || m->gpu != 0 ||
		    m->tablet)
			return "a board has no screen or sound of qemu's: its serial port is what it says";
		if (m->smc != NULL)
			return "a board has no Apple SMC: (smc PATH) is a Mac's, on a q35 PC";
		if ((m->memory != NULL && !takes_memory(board_named(m->machine_type))) || m->cpus != NULL ||
		    m->cpu != NULL)
			return "a board's memory and CPU are its microcontroller's, but a malta's (memory ...) and an "
			       "ESP32's or ESP32-S3's, which is its PSRAM";
		if (m->memory != NULL && is_esp(board_named(m->machine_type)) &&
		    !psram_size(board_named(m->machine_type), hull_size_mib(m->memory)))
			return "an ESP32's PSRAM is 2M, 4M, 8M, 16M or 32M, and an ESP32's own 4M at most";
		if (m->tpm || m->firmware != NULL || m->secure || m->state != NULL || m->boot_key != 0)
			return "a board's firmware is its image: no BIOS, TPM, state or boot key";
		return NULL;
	}
	if (m->vnc && m->address[0] == '\0')
		return "the plan gives (display vnc) no address";
	/* A PowerPC Mac: OpenBIOS its firmware, its parts a G4's or a G3's,
	 * none of a PC's. */
	if (is_mac(m->machine_type)) {
		if (m->cpu != NULL || m->smc != NULL || m->tpm || m->firmware != NULL || m->secure)
			return "a PowerPC Mac's processor and firmware are its own, OpenBIOS: no (cpu ...), "
			       "(smc ...), (tpm ...) or (firmware ...)";
		if (m->sound != NULL || m->gpu != 0)
			return "a PowerPC Mac here has no sound card or 3D of qemu's";
	}
	/* An arm64 PC: qemu's virt machine, its UEFI AAVMF's, its parts what an
	 * arm64 system drives with nothing added -- a virtio GPU, a USB
	 * keyboard and tablet, NVMe disks, USB CDs -- and none of a PC of
	 * x86's period. */
	if (m->arm64) {
		if (m->machine_type != NULL && strcmp(m->machine_type, "virt") != 0)
			return "an arm64 PC is qemu's virt machine: no (machine ...) but virt";
		if (m->vga != NULL || m->gpu != 0 || m->sound != NULL || m->tpm || m->secure ||
		    m->smc != NULL || m->device_count != 0u)
			return "an arm64 PC here has a virtio GPU and nothing of an x86 PC's: no (vga ...), "
			       "(gpu ...), (sound ...), (tpm true), secure boot, (smc ...) or host cards yet";
		if (access(ARM_CODE, R_OK) != 0 || access(ARM_VARS, R_OK) != 0)
			return "an arm64 PC boots EDK2's UEFI for qemu, " ARM_CODE ": Debian's package is "
			       "qemu-efi-aarch64";
		free(m->firmware);
		m->firmware = NULL;
	}
	/* (gpu virgl|venus): the display card is virtio-vga-gl, a VGA card
	 * for the firmware and the boot, and the host's GPU behind it for a
	 * guest with Mesa's virgl or Venus driver, as on a vm (section 5). */
	if (m->gpu != 0 && m->display == NULL && !m->vnc && !m->local)
		return "(gpu virgl) and (gpu venus) are a screen's 3D: the machine needs "
		       "(display window) or (display vnc), or (display local)";
	if (m->gpu != 0 && m->vga != NULL && m->box != 2 && strcmp(m->vga, "virtio") != 0)
		return "(gpu virgl) and (gpu venus) are virtio-vga's: (vga virtio), or no (vga ...)";
	/* VirtualBox's 3D is its SVGA's, VMware's card or its own. */
	if (m->gpu != 0 && m->vga != NULL && m->box == 2 && strcmp(m->vga, "vmware") != 0 &&
	    strcmp(m->vga, "vbox") != 0)
		return "(gpu virgl) and (gpu venus) on VirtualBox are its SVGA card's 3D: (vga vbox) or "
		       "(vga vmware), or no (vga ...)";
	if ((wrong = read_media(m, doc, machine)) != NULL ||
	    (wrong = read_wake(m, doc, machine)) != NULL)
		return wrong;
	for (unsigned i = 0u; m->box && i < m->media_count; i++)
		if (m->media[i].type == 'u')
			return "86Box is given no USB stick here: its media are IDE disks, a CD and floppies";
	for (unsigned i = 0u; is_mac(m->machine_type) && i < m->media_count; i++)
		if (m->media[i].type == 'f')
			return "a PowerPC Mac has no floppy drive: its media are IDE disks and CDs";
	for (unsigned i = 0u; m->arm64 && i < m->media_count; i++)
		if (m->media[i].type == 'f')
			return "an arm64 PC has no floppy drive: its media are NVMe disks, USB CDs and sticks";
	/* hal9001's firmware has no BIOS services, no option ROMs and no
	 * AHCI: what it boots is a virtio disk's ESP or a kernel, so discs,
	 * floppies and sticks, a disk that must answer as ATA does, and a
	 * key pressed at a boot menu are a machine it cannot boot. */
	if (m->hal9001) {
		if (m->boot_key != 0)
			return "(firmware hal9001) has no boot menu to press a key at: no (boot_key ...)";
		for (unsigned i = 0u; i < m->media_count; i++) {
			if (m->media[i].type != 'd')
				return "(firmware hal9001) boots a disk's EFI system partition or a kernel: its media "
				       "are disks, given to the guest as virtio, no CD, floppy or USB stick";
			if (m->media[i].model[0] != '\0' || m->media[i].serial[0] != '\0')
				return "(firmware hal9001) gives disks as virtio, which has no ATA model or serial";
		}
	}
	if (m->kernel != NULL)
		return NULL;
	for (unsigned i = 0u; i < m->media_count; i++)
		if (m->media[i].type == wanted)
			return NULL;
	return "the drive the machine boots has no medium in (media ...)";
}

/* `text`, a path, with its commas doubled as qemu's options ask, after
 * `prefix`, in a new string. */
static char *option(const char *prefix, const char *text)
{
	size_t n = strlen(prefix) + 2u * strlen(text) + 1u;
	char  *out = malloc(n);
	char  *at = out;

	if (out == NULL)
		return NULL;
	at = stpcpy(at, prefix);
	for (; *text != '\0'; text++) {
		*at++ = *text;
		if (*text == ',')
			*at++ = ',';
	}
	*at = '\0';
	return out;
}

/* option(), with `tail` after it as it stands: a path between an option's
 * other parts. */
static char *option_around(const char *head, const char *path, const char *tail)
{
	char *front = option(head, path);
	char *out = front != NULL ? realloc(front, strlen(front) + strlen(tail) + 1u) : NULL;

	if (out == NULL) {
		free(front);
		return NULL;
	}
	strcat(out, tail);
	return out;
}

/* In the child: a board's emulator, exec'd. Returns to fail. On qemu, its
 * machine, its firmware, its first UART on stdio and the monitor beside it,
 * nothing of a PC's. */
static void exec_board(const hull_machine *m, const board *b)
{
	char  icount[24];
	char  cut[40];
	char  slow[40];
	char  crystal[40];
	char  rekey[80];
	char  faults[1200];
	char  supply[100];
	char  seed[24];
	char  memory[24];
	char  emulator[4200];
	char  rom[4200];
	char  air[64];
	char  nic[96u + PC_MAX_PORTS * 64u];
	char  netdevs[5][64];
	char  nics[5][160];
	char  monitor[48];
	char  serial2[48];
	char  boot_rom[4400];
	char  parts[40u + I2C_MAX * 64u];
	char  wires[40u + ONEWIRE_MAX * 64u];
	char  screen[260];
	char  socket_card[300];
	char *argv[96];   /* more than every branch below can add together */
	int   n = 0;
	int   machine_at = 0;     /* argv's -machine value, which a radio adds to */
	int   monitor_fd;
	int   wifi = m->nic != NULL && strcmp(m->nic, "wifi") == 0;
	int   emac = m->nic != NULL && strcmp(m->nic, "emac") == 0;
	const char *chip = b != NULL && b->chip != NULL ? b->chip : "";
	const char *wifi_model = emac ? "esp32_emac" : strcmp(chip, "esp32c3") == 0 ? "esp32c3_wifi" :
	                         strcmp(chip, "esp32c6") == 0 ? "esp32c6_wifi" :
	                         strcmp(chip, "esp8266") == 0 ? "esp8266_wifi" :
	                         strcmp(chip, "esp32s3") == 0 ? "esp32s3_wifi" : "esp32_wifi";
	/* The card qemu is given: the chip's WiFi or MAC where asked, an
	 * Arduino's chip on its SPI where named, and else the board's own. */
	const char *card = wifi || emac ? wifi_model :
	                   b != NULL && is_arduino(b) && m->nic != NULL ? m->nic : b != NULL ? b->nic : NULL;

	/* s51: the UART on descriptors 3 and 4, the machine's stdin and
	 * stdout; its command console on a pipe whose writing end it holds
	 * itself, so that it never reads an end and quits, what it says
	 * thrown away. No monitor: what needs qemu's says so. */
	if (strcmp(b->emulator, "ucsim_51") == 0) {
		int   console[2];
		int   serial[2];
		int   null = open("/dev/null", O_WRONLY);
		int   saved;
		pid_t copier;

		/* The input is a socket, which s51 cannot open by a path: a pipe
		 * between, a copier of this process's own feeding it. */
		if (null < 0 || pipe(console) != 0 || pipe(serial) != 0 || (copier = fork()) < 0)
			return;
		if (copier == 0) {
			char    buffer[512];
			ssize_t got;

			/* Nothing of the machine's held but its input, so that the
			 * engine reads its output's end; gone with s51. */
			close(serial[0]);
			close(console[0]);
			close(console[1]);
			if (dup2(null, 1) != 1 || dup2(null, 2) != 2 ||
			    (serial[1] != 3 && dup2(serial[1], 3) != 3))
				_exit(1);
			serial[1] = 3;
			close_range(4u, ~0u, 0);
			if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0L, 0L, 0L) != 0 || getppid() == 1)
				_exit(1);
			while ((got = read(0, buffer, sizeof buffer)) > 0 || (got < 0 && errno == EINTR))
				if (got > 0 && write(serial[1], buffer, (size_t)got) != got)
					break;
			_exit(0);
		}
		close(serial[1]);
		if (dup2(serial[0], 3) != 3 || dup2(1, 4) != 4 || dup2(console[0], 0) != 0 ||
		    dup2(null, 1) != 1)
			return;
		argv[n++] = "ucsim_51";
		argv[n++] = "-q";
		argv[n++] = "-t";
		argv[n++] = "C52";
		argv[n++] = "-X";
		argv[n++] = "11.0592M";
		argv[n++] = "-S";
		argv[n++] = "in=/dev/fd/3,out=/dev/fd/4";
		argv[n++] = "-g";
		argv[n++] = (char *)run_file(m, "firmware.ihx");
		argv[n] = NULL;
		setenv("HOME", "/nonexistent", 1);
		/* What s51 says on stderr is only that its serial files are no
		 * terminals, written as it starts, so into the firmware's first
		 * line under load: "re", two warnings, "ady". Thrown away, and
		 * stderr given back for this process's own word where it
		 * cannot be started. */
		if ((saved = fcntl(2, F_DUPFD_CLOEXEC, 5)) < 0 || dup2(null, 2) != 2)
			return;
		execvp(argv[0], argv);
		dup2(saved, 2);
		return;
	}
	if ((monitor_fd = fcntl(m->monitor_peer, F_DUPFD, 3)) < 0)
		return;
	snprintf(monitor, sizeof monitor, "socket,id=monitor,fd=%d", monitor_fd);
	argv[n++] = (char *)b->emulator;
	argv[n++] = "-nodefaults";
	argv[n++] = "-no-user-config";
	argv[n++] = "-machine";
	machine_at = n;
	argv[n++] = (char *)(b->chip != NULL ? b->chip : b->name);
	if (m->lora != NULL) {
		int fd = fcntl(m->lora_fd, F_DUPFD, 3);

		if (fd < 0)
			return;
		snprintf(air, sizeof air, "socket,id=air,fd=%d", fd);
		/* The chip's machine, its radio on the air: an ESP32's on VSPI, an
		 * S3's on SPI2 (engine/esp-lora.patch); a CC1101 on an ESP32's
		 * VSPI, CS 5, GDO0 2 and GDO2 4 (hw/misc/cc1101.c there). */
		{
			static __thread char with_radio[64];

			snprintf(with_radio, sizeof with_radio, "%s,lora=air%s",
			         b->chip != NULL ? b->chip : b->name,
			         m->cc1101 ? ",lora-chip=cc1101" :
			         strcmp(b->name, "heltec-wifi-lora-32-v3") == 0 ? ",lora-chip=sx1262" : "");
			argv[n - 1] = with_radio;
		}
		argv[n++] = "-chardev";
		argv[n++] = air;
	}
	/* An nRF24L01+ on VSPI (engine/esp-lora.patch's esp32.c), its air the
	 * chardev nrfair. */
	if (m->nrf24 != NULL) {
		static __thread char nrf_dev[48];
		static __thread char with_nrf[96];
		int                  fd = fcntl(m->nrf24_fd, F_DUPFD, 3);

		if (fd < 0)
			return;
		snprintf(nrf_dev, sizeof nrf_dev, "socket,id=nrfair,fd=%d", fd);
		snprintf(with_nrf, sizeof with_nrf, "%s,nrf24=nrfair", b->chip != NULL ? b->chip : b->name);
		argv[machine_at] = with_nrf;
		argv[n++] = "-chardev";
		argv[n++] = nrf_dev;
	}
	/* The WiFi on an air (section 8.2): its MAC's frames on the core's
	 * segment air-NAME, by a chardev, as the agent's radios' go, under the
	 * address the core's tables name it by -- its plan's address, the
	 * segment, and its place after the plan's segments, as a vm's air NIC
	 * is drawn. Its NIC is on a hub of its own, for the MAC to be made:
	 * no access point in qemu, and no NAT. */
	if (m->wifi_air != NULL) {
		static __thread char air_dev[48];
		static __thread char air_nic[96];
		static __thread char air_mac[96];
		char                 segment[80];
		unsigned char        mac[6];
		int                  fd = fcntl(m->wifi_air_fd, F_DUPFD, 3);

		if (fd < 0)
			return;
		snprintf(segment, sizeof segment, "air-%s", m->wifi_air);
		hull_access_segment_mac(m->address, segment, m->segment_count, mac);
		snprintf(air_dev, sizeof air_dev, "socket,id=wifiair,fd=%d", fd);
		snprintf(air_mac, sizeof air_mac, "driver=esp32_wifi,property=air-nic,"
		         "value=%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
		snprintf(air_nic, sizeof air_nic, "hubport,id=wifi,hubid=0,model=%s", wifi_model);
		argv[n++] = "-chardev";
		argv[n++] = air_dev;
		argv[n++] = "-global";
		argv[n++] = "driver=esp32_wifi,property=air,value=wifiair";
		argv[n++] = "-global";
		argv[n++] = air_mac;
		argv[n++] = "-nic";
		argv[n++] = air_nic;
	}
	/* Bluetooth on an air of its own, by a port of its own. Where nothing
	 * else gives the chip its WiFi card, a hub's end does: the radio's
	 * blocks come with it. */
	if (m->ble_air != NULL && m->ble_air_fd >= 0) {
		static __thread char ble_dev[48];
		static __thread char ble_nic[96];
		static __thread char ble_mac[96];
		char                 segment[80];
		unsigned char        mac[6];
		int                  fd = fcntl(m->ble_air_fd, F_DUPFD, 3);

		if (fd < 0)
			return;
		snprintf(segment, sizeof segment, "air-%s", m->ble_air);
		hull_access_segment_mac(m->address, segment, m->segment_count, mac);
		snprintf(ble_dev, sizeof ble_dev, "socket,id=bleair,fd=%d", fd);
		snprintf(ble_mac, sizeof ble_mac, "driver=misc.esp32c3_ble,property=air-nic,"
		         "value=%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
		argv[n++] = "-chardev";
		argv[n++] = ble_dev;
		argv[n++] = "-global";
		argv[n++] = "driver=misc.esp32c3_ble,property=air,value=bleair";
		argv[n++] = "-global";
		argv[n++] = ble_mac;
		if (m->wifi_air == NULL && !m->network && m->segment_count == 0u) {
			snprintf(ble_nic, sizeof ble_nic, "hubport,id=wifi,hubid=0,model=%s", wifi_model);
			argv[n++] = "-nic";
			argv[n++] = ble_nic;
		}
	}
	/* Its flash written as well as read, and an Arduino's parts, where
	 * hull's build is here. */
	if ((is_stm32_flash(b) || is_arduino(b) || is_mt7628(b)) && esp_own_emulator(b, emulator, sizeof emulator) == 0)
		argv[0] = emulator;
	/* Its CAN controllers' buses, each a can-bus here joined to the core's:
	 * the chip's own, or an MCP2515 on an Arduino's SPI, select on pin 10 and
	 * INT on 2, with the 16 MHz crystal the shields have or the one given. */
	for (unsigned i = 0u; i < 2u; i++) {
		static __thread char bus[2][32], wire[2][48], where[2][64], port[2][64], crystal[48];
		int                  fd;

		if (m->can[i] == NULL)
			continue;
		if ((fd = fcntl(m->can_fd[i], F_DUPFD, 3)) < 0)
			return;
		snprintf(bus[i], sizeof bus[i], "can-bus,id=can%u", i);
		snprintf(wire[i], sizeof wire[i], "socket,id=canwire%u,fd=%d", i, fd);
		snprintf(port[i], sizeof port[i], "can-core-port,canbus=can%u,chardev=canwire%u", i, i);
		if (is_arduino(b)) {
			snprintf(where[i], sizeof where[i], "mcp2515=can%u", i);
			snprintf(crystal, sizeof crystal, "mcp2515.oscillator=%ld",
			         m->can_crystal != 0 ? m->can_crystal : 16000000L);
			argv[n++] = "-global";
			argv[n++] = crystal;
		} else {
			snprintf(where[i], sizeof where[i], "driver=%s%s%s,property=canbus,value=can%u",
			         is_stm32_flash(b) ? "stm32-bxcan" : b->chip, is_stm32_flash(b) ? "" : ".twai",
			         i == 1u ? "1" : "", i);
		}
		argv[n++] = is_arduino(b) ? "-machine" : "-global";
		argv[n++] = where[i];
		argv[n++] = "-object";
		argv[n++] = bus[i];
		argv[n++] = "-chardev";
		argv[n++] = wire[i];
		argv[n++] = "-device";
		argv[n++] = port[i];
	}
	/* A Linux on a LinkIt, its image: the kernel: the initrd at the top of
	 * its RAM, the command line and a device tree, as U-Boot would give them
	 * (hw/mips/mt7628.c in engine/esp-lora.patch). Its console is UART2,
	 * the first -serial, as without them. */
	if (is_mt7628(b)) {
		if (m->initrd != NULL) {
			argv[n++] = "-initrd";
			argv[n++] = m->initrd;
		}
		if (m->append != NULL) {
			argv[n++] = "-append";
			argv[n++] = m->append;
		}
		if (m->dtb != NULL) {
			argv[n++] = "-dtb";
			argv[n++] = m->dtb;
		}
	}
	if (m->onewire_count > 0u) {
		onewire_device(m, wires, sizeof wires);
		argv[n++] = "-device";
		argv[n++] = wires;
	}
	if (m->panel.kind[0] != '\0') {
		panel_device(&m->panel, screen, sizeof screen);
		argv[n++] = "-device";
		argv[n++] = screen;
	}
	if (m->card.name[0] != '\0') {
		const sd_card *c = &m->card;

		argv[n++] = "-drive";
		if ((argv[n++] = option_around("file=", c->copied ? run_file(m, "card.img") : c->image, c->spi == SDMMC ?
		                               (c->copied || m->direct ? ",if=sd,index=0,format=raw" :
		                                                         ",if=sd,index=0,format=raw,snapshot=on") :
		                               c->copied || m->direct ? ",if=none,id=card,format=raw" :
		                                                        ",if=none,id=card,format=raw,snapshot=on")) == NULL)
			return;
	}
	if (m->card.name[0] != '\0' && m->card.spi != SDMMC) {
		const sd_card *c = &m->card;

		snprintf(socket_card, sizeof socket_card, "spi-card,id=card,drive=card,spi=%d,select=%s,cut=%ld%s%s", c->spi, c->select,
		         c->cut, c->bad[0] != '\0' ? ",bad=" : "", c->bad);
		argv[n++] = "-device";
		argv[n++] = socket_card;
	}
	/* An STM32F1's, an L475's or an Arduino's parts on its buses. */
	if ((is_stm32f1(b) || is_stm32l4(b) || is_arduino(b)) && m->i2c_count > 0u) {
		i2c_device(m, parts, sizeof parts);
		argv[n++] = "-device";
		argv[n++] = parts;
	}
	argv[n++] = "-display";
	argv[n++] = "none";
	if (m->slow_clock != 0) {
		snprintf(slow, sizeof slow, "slow-clock=%ld", m->slow_clock);
		argv[n++] = "-machine";
		argv[n++] = slow;
	}
	if (m->boot0) {
		argv[n++] = "-machine";
		argv[n++] = "boot0=on";
	}
	/* An ENC28J60 as its data sheet has it, without its silicon's errata. */
	if (m->errata == 0) {
		argv[n++] = "-global";
		argv[n++] = "enc28j60.errata=off";
	}
	if (m->hse != 0) {
		snprintf(crystal, sizeof crystal, "hse=%ld", m->hse);
		argv[n++] = "-machine";
		argv[n++] = crystal;
	}
	/* The scripted USB host: lines on a socket qemu inherits, read by hull's
	 * build (hw/misc/usb_script_host.c in engine/esp-lora.patch). */
	if (m->usb_host) {
		static __thread char usb_dev[48];
		int                  fd = fcntl(m->usb_peer, F_DUPFD, 3);

		if (fd < 0)
			return;
		snprintf(usb_dev, sizeof usb_dev, "socket,id=usbhost,fd=%d", fd);
		argv[n++] = "-chardev";
		argv[n++] = usb_dev;
		argv[n++] = "-machine";
		argv[n++] = "usb-host=usbhost";
	}
	if (m->power_cut > 0) {
		snprintf(cut, sizeof cut, "flash-cut=%ld", m->power_cut);
		argv[n++] = "-machine";
		argv[n++] = cut;
	}
	/* What is wrong with its flash from power-on: one value, its parts by
	 * ';' and '/', which qemu's -machine reads with no comma in it. */
	if (m->flash_faults[0] != '\0') {
		snprintf(faults, sizeof faults, "flash-faults=%s", m->flash_faults);
		argv[n++] = "-machine";
		argv[n++] = faults;
	}
	if (m->supply[0] != '\0') {
		snprintf(supply, sizeof supply, "supply=%s", m->supply);
		argv[n++] = "-machine";
		argv[n++] = supply;
	}
	if (m->seeded) {
		snprintf(seed, sizeof seed, "%lu", m->seed);
		argv[n++] = "-seed";
		argv[n++] = seed;
	}
	if (m->icount >= 0) {
		snprintf(icount, sizeof icount, "shift=%d", m->icount);
		argv[n++] = "-icount";
		argv[n++] = icount;
	}
	/* A Malta's third UART is the board's own, on its CBUS, and the firmware's;
	 * the first is what a Linux on it has. The machine's output and `console` are
	 * whose the machine is, the other `console 2`. `serial2` is qemu's own name
	 * for the third. */
	if (strcmp(b->chip != NULL ? b->chip : "", "malta") == 0) {
		int fd = m->serial2_peer >= 0 ? fcntl(m->serial2_peer, F_DUPFD, 3) : -1;

		if (fd < 0 || debian_emulator("qemu-system-mips", b->emulator, emulator, sizeof emulator) != 0)
			return;
		argv[0] = emulator;
		snprintf(serial2, sizeof serial2, "socket,id=first,fd=%d", fd);
		argv[n++] = "-chardev";
		argv[n++] = serial2;
		argv[n++] = "-serial";
		argv[n++] = m->initrd != NULL || m->append != NULL ? "stdio" : "chardev:first";
		argv[n++] = "-serial";
		argv[n++] = "null";
		if (m->memory != NULL) {
			snprintf(memory, sizeof memory, "%u", hull_size_mib(m->memory));
			argv[n++] = "-m";
			argv[n++] = memory;
		}
		if (m->initrd != NULL) {
			argv[n++] = "-initrd";
			argv[n++] = m->initrd;
		}
		if (m->append != NULL) {
			argv[n++] = "-append";
			argv[n++] = m->append;
		}
	}
	argv[n++] = "-serial";
	argv[n++] = (m->initrd != NULL || m->append != NULL) && strcmp(b->chip != NULL ? b->chip : "", "malta") == 0
	            ? "chardev:first" : "stdio";
	/* The second UART, `hull exec ID -- console 2`: a socket, read and the
	 * last of it kept until a console joins it. A board with one UART
	 * leaves qemu's second serial port unused. */
	if (m->serial2_peer >= 0 && strcmp(b->chip != NULL ? b->chip : "", "malta") != 0) {
		int fd = fcntl(m->serial2_peer, F_DUPFD, 3);

		if (fd < 0)
			return;
		snprintf(serial2, sizeof serial2, "socket,id=serial2,fd=%d", fd);
		argv[n++] = "-chardev";
		argv[n++] = serial2;
		argv[n++] = "-serial";
		argv[n++] = "chardev:serial2";
	}
	argv[n++] = "-chardev";
	argv[n++] = monitor;
	argv[n++] = "-mon";
	argv[n++] = "chardev=monitor,mode=control";
	if (is_esp(b)) {
		if (m->memory != NULL) {
			snprintf(memory, sizeof memory, "%u", hull_size_mib(m->memory));
			argv[n++] = "-m";
			argv[n++] = memory;
		}
		argv[n++] = "-drive";
		if ((argv[n++] = option_around("file=", esp_flash_file(m), ",if=mtd,format=raw")) == NULL)
			return;
		if (m->nand) {
			argv[n++] = "-drive";
			if ((argv[n++] = option_around("file=", run_file(m, "nand.bin"),
			                               ",if=mtd,index=1,format=raw")) == NULL)
				return;
		}
		if (esp_own_emulator(b, emulator, sizeof emulator) == 0) {
			/* Built apart from the chips' ROMs, which are the release's. */
			if (hull_esp_file("qemu/share/qemu", rom, sizeof rom) != 0)
				return;
			argv[n++] = "-L";
			argv[n++] = rom;
		} else if (m->lora != NULL || m->nrf24 != NULL || wifi || emac ||
		           esp_emulator(b, emulator, sizeof emulator) != 0) {
			return;
		}
		argv[0] = emulator;
		if (m->i2c_count > 0u) {
			i2c_device(m, parts, sizeof parts);
			argv[n++] = "-device";
			argv[n++] = parts;
		}
		if (is_esp8266(b) && esp8266_rom(boot_rom, sizeof boot_rom) == 0) {
			argv[n++] = "-bios";
			argv[n++] = boot_rom;
		}
		/* Its WiFi's MAC, from the efuse esp_efuse made; an ESP8266's is the
		 * card's, below. */
		if (has_efuse_file(b)) {
			argv[n++] = "-drive";
			if ((argv[n++] = option_around("file=", m->efuse != NULL && m->direct ? m->efuse :
			                               run_file(m, "efuse.bin"),
			                               ",if=none,format=raw,id=efuse")) == NULL)
				return;
			argv[n++] = "-global";
			argv[n++] = esp_riscv_wifi(b) ?
			            "driver=nvram.esp32c3.efuse,property=drive,value=efuse" :
			            strcmp(b->chip, "esp32s3") == 0 ?
			            "driver=nvram.esp32s3.efuse,property=drive,value=efuse" :
			            "driver=nvram.esp32.efuse,property=drive,value=efuse";
		}
		if (m->speaker != NULL) {
			argv[n++] = "-global";
			if ((argv[n++] = option("driver=misc.esp.i2s,property=speaker,value=", m->speaker)) == NULL)
				return;
		}
		if (m->microphone != NULL) {
			argv[n++] = "-global";
			if ((argv[n++] = option("driver=misc.esp.i2s,property=microphone,value=", m->microphone)) == NULL)
				return;
		}
		if (m->wifi_given) {
			argv[n++] = "-global";
			if ((argv[n++] = option("driver=esp32_wifi,property=wifi-file,value=",
			                        run_file(m, "wifi.txt"))) == NULL)
				return;
			if (m->wifi_rekey != 0) {
				snprintf(rekey, sizeof rekey, "driver=esp32_wifi,property=wifi-rekey,value=%ld",
				         m->wifi_rekey);
				argv[n++] = "-global";
				argv[n++] = rekey;
			}
		}
	} else {
		argv[n++] = (char *)b->load;
		argv[n++] = (char *)m->media[0].path;
	}
	/* Its card: slirp's NAT with the ports forwarded to it, as a PC's
	 * card is, or the segment's wire, by the old -net form, as the card
	 * is the machine's own and no -device. */
	if (b->nic != NULL && m->network) {
		size_t at = (size_t)snprintf(nic, sizeof nic, "user,model=%s", card);

		/* Firmware names itself by its MAC: not the same for each. */
		if (is_esp8266(b)) {
			unsigned char mac[6];

			hull_access_segment_mac(m->address, "wifi", 0u, mac);
			at += (size_t)snprintf(nic + at, sizeof nic - at, ",mac=%02x:%02x:%02x:%02x:%02x:%02x",
			                       mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
		}
		for (unsigned i = 0u; i < m->port_count && at < sizeof nic; i++)
			at += (size_t)snprintf(nic + at, sizeof nic - at, ",hostfwd=%s:%s:%u-:%u",
			                       m->port_udp[i] ? "udp" : "tcp", m->address,
			                       m->port_host[i], m->port_guest[i]);
		if (at >= sizeof nic)
			return;
		argv[n++] = "-nic";
		argv[n++] = nic;
	}
	/* A segment each, after the NAT: a router's switch takes several. */
	for (unsigned k = 0u; b->nic != NULL && k < m->segment_count && k < (m->network ? 4u : 5u) &&
	                      (k == 0u || is_mt7628(b)); k++) {
		unsigned char mac[6];
		int           fd = fcntl(m->segment_fd[k], F_DUPFD, 3);

		if (fd < 0)
			return;
		hull_access_segment_mac(m->address, m->segment[k], 0u, mac);
		snprintf(netdevs[k], sizeof netdevs[k], "stream,id=s%u,addr.type=fd,addr.str=%d", k, fd);
		snprintf(nics[k], sizeof nics[k], "nic,model=%s,netdev=s%u,"
		         "macaddr=%02x:%02x:%02x:%02x:%02x:%02x", card, k,
		         mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
		argv[n++] = "-netdev";
		argv[n++] = netdevs[k];
		argv[n++] = "-net";
		argv[n++] = nics[k];
	}
	argv[n] = NULL;
	setenv("HOME", "/nonexistent", 1);
	execvp(argv[0], argv);
}

/* In the child: a PC's qemu, the drives and the rest, exec'd. Returns to
 * fail. */
/* A medium's -drive after `head` (its interface, format and flags, ending
 * "file="): its image by path or by a made image's descriptor, or a served
 * collection by qemu's NBD client on its end of the pair. A new string, or
 * NULL. */
static char *drive_of(const char *head, const medium *d)
{
	char        file[64];
	const char *path = d->path;
	char       *drive;

	if (d->fd >= 0) {
		int fd = fcntl(d->fd, F_DUPFD, 3);

		if (fd < 0)
			return NULL;
		snprintf(file, sizeof file, "/proc/self/fd/%d", fd);
		path = file;
	}
	if (d->nbd > 0) {
		int    fd = fcntl(d->nbd, F_DUPFD, 3);
		char   served[96];
		size_t keep = strlen(head) - strlen("file=");

		if (fd < 0)
			return NULL;
		snprintf(served, sizeof served, "file.driver=nbd,file.server.type=fd,file.server.str=%d", fd);
		if ((drive = malloc(keep + strlen(served) + 1u)) == NULL)
			return NULL;
		memcpy(drive, head, keep);
		strcpy(drive + keep, served);
		return drive;
	}
	return option(head, path);
}

/* The program an image: was, and what it is told and given. */
static unsigned give_kernel(const hull_machine *m, char **argv, unsigned n)
{
	if (m->kernel == NULL)
		return n;
	argv[n++] = "-kernel";
	argv[n++] = m->kernel;
	if (m->append != NULL) {
		argv[n++] = "-append";
		argv[n++] = m->append;
	}
	if (m->initrd != NULL) {
		argv[n++] = "-initrd";
		argv[n++] = m->initrd;
	}
	return n;
}

/* An arm64 PC: qemu's virt machine, its UEFI AAVMF's in two flash chips,
 * the code read-only and the variables the run's; a virtio GPU where it
 * has a screen, a USB keyboard and tablet on an xHCI that carries its CDs
 * and sticks too, its disks NVMe -- each driven by an arm64 Linux and by
 * Windows on ARM with nothing added -- and its first serial port, a
 * PL011, the machine's output. The drive it boots is first by bootindex,
 * UEFI having no -boot order. */
static void exec_arm_pc(const hull_machine *m)
{
	char       *argv[PC_MAX_ARGS];
	char        machine[96];
	char        monitor[48];
	char        vnc[48];
	static char code[64 + sizeof ARM_CODE];
	char        smp[64];
	int         monitor_fd;
	unsigned    n = 0u;
	int         booted = 0;
	const char *accel = m->accel != NULL ? m->accel : "auto";
	const int   screen = m->vnc || m->local || m->display != NULL;

	/* KVM runs an arm64 guest on an arm64 host alone. */
#if defined(__aarch64__)
	const int   kvm = access("/dev/kvm", R_OK | W_OK) == 0;
#else
	const int   kvm = 0;
#endif

	if (strcmp(accel, "auto") == 0)
		accel = kvm ? "kvm" : "tcg";
	snprintf(machine, sizeof machine, "virt,accel=%s", accel);
	argv[n++] = "qemu-system-aarch64";
	argv[n++] = "-nodefaults";
	argv[n++] = "-no-user-config";
	argv[n++] = "-machine";
	argv[n++] = machine;
	if (arm_pflash_faults(m)) {
		static char own[4400];
		static char faults[64 + sizeof m->flash_faults];
		static char seed[24];

		if (esp_lora_beside("qemu-system-aarch64", own, sizeof own) != 0)
			return;
		argv[0] = own;
		snprintf(faults, sizeof faults, "flash-cut=%ld%s%s", m->power_cut,
		         m->flash_faults[0] != '\0' ? ",flash-faults=" : "", m->flash_faults);
		argv[n++] = "-machine";
		argv[n++] = faults;
		if (m->seeded) {
			snprintf(seed, sizeof seed, "%lu", m->seed);
			argv[n++] = "-seed";
			argv[n++] = seed;
		}
	}
	argv[n++] = "-cpu";
	argv[n++] = strcmp(accel, "kvm") == 0 ? "host" : "max";
	argv[n++] = "-serial";
	argv[n++] = "stdio";
	if ((monitor_fd = fcntl(m->monitor_peer, F_DUPFD, 3)) < 0)
		return;
	snprintf(monitor, sizeof monitor, "socket,id=monitor,fd=%d", monitor_fd);
	argv[n++] = "-chardev";
	argv[n++] = monitor;
	argv[n++] = "-mon";
	argv[n++] = "chardev=monitor,mode=control";
	snprintf(code, sizeof code, "if=pflash,format=raw,unit=0,readonly=on,file=%s", ARM_CODE);
	/* A program has the machine bare: no firmware, and the second flash
	 * its own, erased at first. */
	if (m->kernel == NULL) {
		argv[n++] = "-drive";
		argv[n++] = code;
	}
	argv[n++] = "-drive";
	if ((argv[n++] = option("if=pflash,format=raw,unit=1,file=",
	                        state_file(m, m->kernel != NULL ? "pflash1.img" : "OVMF_VARS.fd"))) == NULL)
		return;
	n = give_kernel(m, argv, n);
	argv[n++] = "-m";
	argv[n++] = m->memory != NULL ? m->memory : "1G";
	if (m->cpus != NULL) {
		snprintf(smp, sizeof smp, "%s", m->cpus);
		argv[n++] = "-smp";
		argv[n++] = smp;
	}
	if (m->name != NULL) {
		char *named = option("", m->name);
		char *full = named == NULL ? NULL : malloc(strlen(named) + sizeof ",debug-threads=on");

		if (full != NULL)
			strcpy(stpcpy(full, named), ",debug-threads=on");
		free(named);
		argv[n++] = "-name";
		argv[n++] = full;
	}
	argv[n++] = "-device";
	argv[n++] = "qemu-xhci,id=usb";
	if (screen) {
		argv[n++] = "-device";
		argv[n++] = "virtio-gpu-pci";
		argv[n++] = "-device";
		argv[n++] = "usb-kbd,bus=usb.0";
		argv[n++] = "-device";
		argv[n++] = "usb-tablet,bus=usb.0";
	}
	/* The screen as an x86 PC's is served: VNC at the machine's address,
	 * qemu's D-Bus display for hull-gui, or SDL's window. */
	snprintf(vnc, sizeof vnc, "vnc=%s:0", m->address);
	argv[n++] = "-display";
	argv[n++] = m->local_display ? "dbus,p2p=yes" : m->vnc ? vnc : m->display != NULL ? "sdl" : "none";
	if (m->local_display) {
		if (m->vnc) {
			snprintf(vnc, sizeof vnc, "%s:0", m->address);
			argv[n++] = "-vnc";
			argv[n++] = vnc;
		}
		argv[n++] = "-chardev";
		if ((argv[n++] = option_around("socket,id=display,path=", run_file(m, "display.qmp"),
		                               ",server=on,wait=off")) == NULL)
			return;
		argv[n++] = "-mon";
		argv[n++] = "chardev=display,mode=control";
	}
	if (m->network) {
		size_t cap = 96u + (size_t)m->port_count * 64u;
		char  *nic = malloc(cap);
		size_t at;

		if (nic == NULL)
			return;
		at = (size_t)snprintf(nic, cap, "user,model=%s", m->nic != NULL ? m->nic : "virtio-net-pci");
		for (unsigned i = 0u; i < m->port_count; i++)
			at += (size_t)snprintf(nic + at, cap - at, ",hostfwd=%s:%s:%u-:%u",
			                       m->port_udp[i] ? "udp" : "tcp", m->address, m->port_host[i],
			                       m->port_guest[i]);
		argv[n++] = "-nic";
		argv[n++] = nic;
	}
	for (unsigned i = 0u; i < m->segment_count; i++) {
		unsigned char mac[6];
		char         *netdev = malloc(64u);
		char         *device = malloc(96u);
		int           fd = fcntl(m->segment_fd[i], F_DUPFD, 3);

		if (netdev == NULL || device == NULL || fd < 0)
			return;
		hull_access_segment_mac(m->address, m->segment[i], i, mac);
		snprintf(netdev, 64u, "stream,id=s%u,addr.type=fd,addr.str=%d", i, fd);
		snprintf(device, 96u, "%s,netdev=s%u,mac=%02x:%02x:%02x:%02x:%02x:%02x",
		         m->nic == NULL || strcmp(m->nic, "virtio") == 0 ? "virtio-net-pci" : m->nic, i,
		         mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
		argv[n++] = "-netdev";
		argv[n++] = netdev;
		argv[n++] = "-device";
		argv[n++] = device;
	}
	for (unsigned i = 0u; i < m->media_count; i++) {
		const medium *d = &m->media[i];
		char          head[160];
		char         *drive;
		char         *device = malloc(96u);
		/* The boot drive's kind, as read_plan turned it into -boot's
		 * letter: d a CD, c a disk. */
		const int     boots = !booted && ((m->boot == 'd' && d->type == 'c') ||
		                                  (m->boot == 'c' && d->type == 'd'));

		snprintf(head, sizeof head, "if=none,id=media%u,format=%s%s%s,file=", i,
		         d->path == NULL ? "raw" : d->format,
		         d->type == 'c' ? ",media=cdrom,readonly=on" : ",discard=unmap,detect-zeroes=unmap",
		         d->type != 'c' && (d->path != NULL || d->nbd > 0) && !m->direct ? ",snapshot=on" : "");
		if (device == NULL || (drive = drive_of(head, d)) == NULL)
			return;
		if (d->type == 'd')
			snprintf(device, 96u, "nvme,serial=hull%u,drive=media%u%s", i, i,
			         boots ? ",bootindex=0" : "");
		else
			snprintf(device, 96u, "usb-storage,bus=usb.0,drive=media%u,removable=on%s", i,
			         boots ? ",bootindex=0" : "");
		booted |= boots;
		argv[n++] = "-drive";
		argv[n++] = drive;
		argv[n++] = "-device";
		argv[n++] = device;
	}
	argv[n] = NULL;
	if (m->display != NULL) {
		setenv("DISPLAY", m->display, 1);
		if (m->xauthority != NULL)
			setenv("XAUTHORITY", m->xauthority, 1);
		setenv("DBUS_SESSION_BUS_ADDRESS", "disabled:", 1);
	}
	setenv("HOME", "/nonexistent", 1);
	if (m->cache[0] != '\0')
		setenv("TMPDIR", m->cache, 1);
	execvp(argv[0], argv);
}

static void exec_pc(const hull_machine *m)
{
	char    *argv[PC_MAX_ARGS];
	char     machine[128];
	char     smp[64];
	char     vnc[48];
	char     monitor[48];
	int      monitor_fd;
	unsigned n = 0u;
	unsigned ide = 0u;
	unsigned floppy = 0u;
	unsigned cdrom = 0u;
	unsigned sticks = 0u;
	char     boot[16];
	const char *accel = m->accel != NULL ? m->accel : "auto";

	static __thread char mac_qemu[4200];
	const int            mac = is_mac(m->machine_type);

	if (strcmp(accel, "auto") == 0)
		accel = access("/dev/kvm", R_OK | W_OK) == 0 && !mac ? "kvm" : "tcg";
	/* A Mac's: its PMU's ADB keyboard and mouse, as Mac OS X expects. */
	snprintf(machine, sizeof machine, "%s%s,accel=%s%s",
	         m->machine_type != NULL ? m->machine_type : "pc",
	         mac && strcmp(m->machine_type, "mac99") == 0 ? ",via=pmu" : "", accel,
	         m->secure ? ",smm=on" : "");
	snprintf(boot, sizeof boot, "order=%c", m->boot);
	if (mac && mac_emulator(mac_qemu, sizeof mac_qemu) != 0)
		return;
	argv[n++] = mac ? mac_qemu : "qemu-system-x86_64";
	argv[n++] = "-nodefaults";
	argv[n++] = "-no-user-config";
	argv[n++] = "-machine";
	argv[n++] = machine;
	argv[n++] = "-serial";
	argv[n++] = "stdio";
	/* A PC that wakes is held when its guest powers off, not ended:
	 * off, until a wake resets it (power_watch). */
	if (m->wake_lan || m->wake_rtc)
		argv[n++] = "-no-shutdown";
	/* The monitor, for changing a medium: a descriptor, so no path to
	 * clean up and nothing a second client could reach. */
	if ((monitor_fd = fcntl(m->monitor_peer, F_DUPFD, 3)) < 0)
		return;
	snprintf(monitor, sizeof monitor, "socket,id=monitor,fd=%d", monitor_fd);
	argv[n++] = "-chardev";
	argv[n++] = monitor;
	argv[n++] = "-mon";
	argv[n++] = "chardev=monitor,mode=control";
	/* Its serial lines, a 16550 each on the core's relay, COM2 on. */
	for (unsigned i = 0u; i < m->line_count; i++) {
		char *chardev = malloc(64u);
		char *device = malloc(64u);
		int   fd = fcntl(m->line_fd[i], F_DUPFD, 3);

		if (chardev == NULL || device == NULL || fd < 0)
			return;
		snprintf(chardev, 64u, "socket,id=line%u,fd=%d", i, fd);
		snprintf(device, 64u, "isa-serial,chardev=line%u,index=%u", i, m->line_index[i]);
		argv[n++] = "-chardev";
		argv[n++] = chardev;
		argv[n++] = "-device";
		argv[n++] = device;
	}
	/* (cpu ...): a model a system needs, Windows 11's SSE4.2 and POPCNT
	 * that qemu's own qemu64 lacks, or an old one an old system expects;
	 * none, qemu's default, as a system was installed under before the
	 * key. host is KVM's alone: under TCG, qemu's max less AVX, as an
	 * emu guest's (tcg.h says why; a disk image's libc is not read, so a
	 * system needing AVX2 asks for (cpu max)). */
	if (m->cpu != NULL) {
		argv[n++] = "-cpu";
		argv[n++] = strcmp(m->cpu, "host") == 0 ? (strcmp(accel, "kvm") == 0 ? "host" : HULL_TCG_X86_CPU) :
		            /* A named model under TCG keeps its name, less the
		             * AVX family as max does (tcg.h). */
		            strcmp(m->cpu, "skylake") == 0 ?
		            (strcmp(accel, "kvm") == 0 ? "Skylake-Client" : "Skylake-Client" HULL_TCG_LESS_AVX) :
		            /* macOS's, as the OSX-KVM projects give it: Intel's by
		             * vendor, its TSC invariant and its frequency told. */
		            strcmp(m->cpu, "penryn") != 0 ? m->cpu :
		            strcmp(accel, "kvm") == 0 ?
		            "Penryn,kvm=on,vendor=GenuineIntel,+invtsc,vmware-cpuid-freq=on,+ssse3,"
		            "+sse4.2,+popcnt" :
		            "Penryn,vendor=GenuineIntel,+ssse3,+sse4.2,+popcnt";
	}
	/* Apple's SMC, which macOS asks for its key before it boots, the key
	 * the user's (read in launch()); and its keyboard and pointer on an
	 * xHCI, macOS having no PS/2 driver and, since Big Sur, no UHCI. */
	if (m->smc != NULL) {
		argv[n++] = "-device";
		if ((argv[n++] = option("isa-applesmc,osk=", m->osk)) == NULL)
			return;
		argv[n++] = "-smbios";
		argv[n++] = "type=2";
		argv[n++] = "-device";
		argv[n++] = "qemu-xhci,id=apple";
		argv[n++] = "-device";
		argv[n++] = "usb-kbd,bus=apple.0";
		argv[n++] = "-device";
		argv[n++] = "usb-tablet,bus=apple.0";
	}
	/* 3D: virtio-vga-gl, VGA for the firmware and the boot, the guest's
	 * OpenGL (virgl) or Vulkan (Venus) rendered on the host's GPU. */
	argv[n++] = "-vga";
	argv[n++] = m->gpu != 0 ? "none" : m->vga != NULL ? m->vga : "std";
	if (m->gpu != 0) {
		argv[n++] = "-device";
		argv[n++] = m->gpu == 2 ? "virtio-vga-gl,venus=on,blob=on,hostmem=4G" : "virtio-vga-gl";
	}
	/* A card on q35 goes behind a PCIe root port of its own, as a card in
	 * a real slot is: a driver reading its link from the bridge above it,
	 * ib_qib's among them, oopsed on the root bus, where there is none
	 * (section 5.0). i440fx has no PCIe to put one on. */
	for (unsigned i = 0u; i < m->device_count; i++) {
		static __thread char port[PC_MAX_CARDS][96];
		static __thread char card[PC_MAX_CARDS][160];
		int q35 = m->machine_type != NULL && strstr(m->machine_type, "q35") != NULL;

		if (q35) {
			snprintf(port[i], sizeof port[i], "pcie-root-port,id=hullport%u,chassis=%u,slot=%u", i,
			         i + 1u, i + 1u);
			argv[n++] = "-device";
			argv[n++] = port[i];
		}
		snprintf(card[i], sizeof card[i], q35 ? "vfio-pci,host=%s,bus=hullport%u" : "vfio-pci,host=%s",
		         m->device[i].host.port, i);
		argv[n++] = "-device";
		argv[n++] = card[i];
	}
	/* VNC's display 0 is port 5900, at the machine's own address. */
	snprintf(vnc, sizeof vnc, "vnc=%s:0", m->address);
	/* A screen by VNC is qemu's D-Bus display as well, for hull-gui to
	 * show without VNC's copies (section 5.2): its monitor display.qmp in
	 * the run's directory, linked as hull/display/ADDRESS. */
	/* With 3D, the window renders by OpenGL, and VNC's frames are
	 * rendered headless by EGL on the host's render node; hull-gui's
	 * screen takes each frame as a dmabuf, which excludes VNC. */
	argv[n++] = "-display";
	argv[n++] = m->local_display ? (m->gpu != 0 ? "dbus,p2p=yes,gl=on" : "dbus,p2p=yes") :
	            m->gpu != 0 ? (m->vnc ? "egl-headless" : "sdl,gl=on") :
	            m->vnc ? vnc : m->display != NULL ? "sdl" : "none";
	if (m->gpu != 0 && !m->local_display && m->vnc) {
		snprintf(vnc, sizeof vnc, "%s:0", m->address);
		argv[n++] = "-vnc";
		argv[n++] = vnc;
	}
	if (m->local_display) {
		if (m->vnc) {
			snprintf(vnc, sizeof vnc, "%s:0", m->address);
			argv[n++] = "-vnc";
			argv[n++] = vnc;
		}
		argv[n++] = "-chardev";
		if ((argv[n++] = option_around("socket,id=display,path=", run_file(m, "display.qmp"),
		                               ",server=on,wait=off")) == NULL)
			return;
		argv[n++] = "-mon";
		argv[n++] = "chardev=display,mode=control";
	}
	/* A USB tablet: a pointer at absolute positions, as hull-gui's screen
	 * and VNC give them, where a PS/2 mouse moves by deltas alone and a
	 * guest's pointer drifts from the viewer's. On a UHCI of its own, the
	 * one every Windows from 98 and every Linux drives, on q35 too; a Mac's
	 * is on its xHCI, above. */
	if (m->tablet && m->smc == NULL) {
		argv[n++] = "-device";
		argv[n++] = mac ? "pci-ohci,id=pointer" : "piix3-usb-uhci,id=pointer";
		argv[n++] = "-device";
		argv[n++] = "usb-tablet,bus=pointer.0";
	}
	n = give_kernel(m, argv, n);
	argv[n++] = "-boot";
	argv[n++] = boot;
	/* Its saved state, `hull stop --save`'s: the machine carries on from
	 * where it was, its memory and disks as they were then. */
	if (m->resume) {
		argv[n++] = "-loadvm";
		argv[n++] = "hull-saved";
	}
	/* A card, heard where there is a window, SDL's audio beside its
	 * video, or where hull-gui shows the screen, on the host's sound
	 * server or ALSA; and playing to nothing by VNC alone: a system still
	 * finds the card it was installed with. */
	/* Each source of sound a sound device of its own, on an audiodev of its
	 * own, so that each is heard and, under (audio ...), logged apart (the
	 * holder, 2026-12-18): the PC's speaker, which every PC has and was
	 * silent here; an OPL's FM, alone as an AdLib or beside an SB16, which
	 * had one on the card; and the card's own wave output. */
	if (!m->box) {
		static __thread char speaker[64];
		static __thread char fm[64];
		static __thread char card_dev[64];
		static __thread char card[48];
		const char *backend = m->display != NULL ? "sdl" : m->local ? hull_audio_backend() : "none";
		/* ALSA's default device on a desktop with no sound server is
		 * dmix, playback alone: every capture voice a guest's driver
		 * opens fails, and its lines filled the machine's output so
		 * that a running PC looked like one that had failed to start
		 * (the holder's Windows XP, 2026-12-06). Playback only there. */
		const char *playback = strcmp(backend, "alsa") == 0 ? ",in.dev=null" : "";
		int         has_card = m->sound != NULL && strcmp(m->sound, "none") != 0;
		int         has_fm = has_card && (strcmp(m->sound, "adlib") == 0 || strcmp(m->sound, "sb16") == 0);

		snprintf(speaker, sizeof speaker, "%s,id=speaker%s", backend, playback);
		argv[n++] = "-audiodev";
		argv[n++] = speaker;
		argv[n++] = "-machine";
		argv[n++] = "pcspk-audiodev=speaker";
		if (has_fm) {
			snprintf(fm, sizeof fm, "%s,id=fm%s", backend, playback);
			argv[n++] = "-audiodev";
			argv[n++] = fm;
			argv[n++] = "-device";
			argv[n++] = "adlib,audiodev=fm";
		}
		if (has_card && strcmp(m->sound, "adlib") != 0) {
			snprintf(card_dev, sizeof card_dev, "%s,id=card%s", backend, playback);
			argv[n++] = "-audiodev";
			argv[n++] = card_dev;
			if (strcmp(m->sound, "hda") == 0) {
				argv[n++] = "-device";
				argv[n++] = "intel-hda";
				snprintf(card, sizeof card, "hda-output,audiodev=card");
			} else {
				snprintf(card, sizeof card, "%s,audiodev=card", m->sound);
			}
			argv[n++] = "-device";
			argv[n++] = card;
		}
		/* Paused until each is captured, so a beep at power-on is in it. */
		if (m->audio_wanted)
			argv[n++] = "-S";
	}
	if (m->firmware != NULL) {
		argv[n++] = "-bios";
		argv[n++] = m->firmware;
	}
	if (m->hal9001) {
		argv[n++] = "-bios";
		argv[n++] = (char *)hull_hal9001_rom();
	}
	if (m->secure) {
		static char code[64 + sizeof SECURE_CODE];

		snprintf(code, sizeof code, "if=pflash,format=raw,unit=0,readonly=on,file=%s", SECURE_CODE);
		argv[n++] = "-global";
		argv[n++] = "driver=cfi.pflash01,property=secure,value=on";
		argv[n++] = "-drive";
		argv[n++] = code;
		argv[n++] = "-drive";
		if ((argv[n++] = option("if=pflash,format=raw,unit=1,file=", state_file(m, "OVMF_VARS.fd"))) == NULL)
			return;
	}
	/* A TPM 2.0, swtpm's, its control socket the run directory's: CRB on
	 * q35, as a PC of Windows 11's era has it, TIS on the older machine. */
	if (m->tpm) {
		argv[n++] = "-chardev";
		if ((argv[n++] = option("socket,id=chrtpm,path=", run_file(m, "swtpm.sock"))) == NULL)
			return;
		argv[n++] = "-tpmdev";
		argv[n++] = "emulator,id=tpm0,chardev=chrtpm";
		argv[n++] = "-device";
		argv[n++] = m->machine_type != NULL && strcmp(m->machine_type, "q35") == 0 ?
		            "tpm-crb,tpmdev=tpm0" : "tpm-tis,tpmdev=tpm0";
	}
	if (sleeps_once(m)) {
		argv[n++] = "-acpitable";
		if ((argv[n++] = option("file=", run_file(m, "wake.aml"))) == NULL)
			return;
	}
	/* Its threads named too, "CPU 0/KVM" and the rest: a machine that
	 * has stopped shows from /proc, as the user and touching nothing,
	 * whether its vCPUs spin or sleep (project.md section 5.0). */
	if (m->name != NULL) {
		char *named = option("", m->name);
		char *full = named == NULL ? NULL : malloc(strlen(named) + sizeof ",debug-threads=on");

		if (full != NULL)
			strcpy(stpcpy(full, named), ",debug-threads=on");
		free(named);
		argv[n++] = "-name";
		argv[n++] = full;
	}
	if (m->memory != NULL || m->gpu == 2) {
		argv[n++] = "-m";
		argv[n++] = m->memory != NULL ? m->memory : "128M";
	}
	/* Venus's blobs are the guest's memory mapped by the host, so it is
	 * a shared memfd, as on a vm. */
	if (m->gpu == 2) {
		static __thread char shared_memory[96];

		snprintf(shared_memory, sizeof shared_memory, "memory-backend-memfd,id=mem,size=%s,share=on",
		         m->memory != NULL ? m->memory : "128M");
		argv[n++] = "-object";
		argv[n++] = shared_memory;
		argv[n++] = "-machine";
		argv[n++] = "memory-backend=mem";
	}
	if (m->cpus != NULL) {
		snprintf(smp, sizeof smp, "%s", m->cpus);
		argv[n++] = "-smp";
		argv[n++] = smp;
	}
	if (m->network) {
		size_t cap = 96u + (size_t)m->port_count * 64u;
		char  *nic = malloc(cap);
		size_t at;

		if (nic == NULL)
			return;
		at = (size_t)snprintf(nic, cap, "user,model=%s", m->nic != NULL ? m->nic :
		                      mac && strcmp(m->machine_type, "mac99") == 0 ? "sungem" : "ne2k_pci");
		for (unsigned i = 0u; i < m->port_count; i++)
			at += (size_t)snprintf(nic + at, cap - at, ",hostfwd=%s:%s:%u-:%u",
			                       m->port_udp[i] ? "udp" : "tcp", m->address, m->port_host[i],
			                       m->port_guest[i]);
		argv[n++] = "-nic";
		argv[n++] = nic;
	}
	/* A card on each wire, the machine's own to address. */
	for (unsigned i = 0u; i < m->segment_count; i++) {
		unsigned char mac[6];
		char         *netdev = malloc(64u);
		char         *device = malloc(96u);
		int           fd = fcntl(m->segment_fd[i], F_DUPFD, 3);

		if (netdev == NULL || device == NULL || fd < 0)
			return;
		hull_access_segment_mac(m->address, m->segment[i], i, mac);
		snprintf(netdev, 64u, "stream,id=s%u,addr.type=fd,addr.str=%d", i, fd);
		snprintf(device, 96u, "%s,netdev=s%u,mac=%02x:%02x:%02x:%02x:%02x:%02x",
		         m->nic == NULL ? "ne2k_pci" : strcmp(m->nic, "virtio") == 0 ? "virtio-net-pci" :
		         m->nic, i, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
		argv[n++] = "-netdev";
		argv[n++] = netdev;
		argv[n++] = "-device";
		argv[n++] = device;
	}
	for (unsigned i = 0u; i < m->media_count; i++) {
		const medium *d = &m->media[i];
		char          head[160];
		char         *drive;

		/* A made image is ours and its writes go with it; an image:
		 * disk or floppy is the user's, kept under (mutable overlay)
		 * by a snapshot. */
		/* A disk or stick passes the guest's TRIM to its image, and
		 * zeroes written become holes: attached without, a guest's
		 * image only grows, whatever it frees (fmake's Windows 11
		 * reached 24G and could not shrink, 2026-11-18). */
		/* A disk given a model or serial is an ide-hd of its own,
		 * which can say them, on the port if=ide would have put it. */
		const int named = d->type == 'd' && (d->model[0] != '\0' || d->serial[0] != '\0');

		snprintf(head, sizeof head, "%s,format=%s%s%s,file=",
		         d->type == 'f' ? "if=floppy" : d->type == 'c' ? "if=ide,media=cdrom" :
		         d->type == 'u' || named ? "if=none" : m->hal9001 ? "if=virtio" : "if=ide,media=disk",
		         d->path == NULL ? "raw" : d->format,
		         d->type == 'c' ? ",readonly=on" :
		         d->type != 'f' ? ",discard=unmap,detect-zeroes=unmap" : "",
		         d->type != 'c' && (d->path != NULL || d->nbd > 0) && !m->direct ? ",snapshot=on" :
		         "");
		/* A served collection: qemu's NBD client on its end of the pair,
		 * by number, in place of a file. */
		if ((drive = drive_of(head, d)) == NULL)
			return;
		{
			size_t length = strlen(drive);
			char  *indexed = malloc(length + 40u);

			if (indexed == NULL)
				return;
			/* A USB stick: usb-storage on an xHCI of its own, made
			 * removable, which is the media Windows Setup searches for
			 * its answer file. */
			if (d->type == 'u') {
				sprintf(indexed, "%s,id=stick%u", drive, sticks);
				argv[n++] = "-drive";
				argv[n++] = indexed;
				if (sticks == 0u) {
					argv[n++] = "-device";
					argv[n++] = "qemu-xhci,id=sticks";
				}
				if ((indexed = malloc(64u)) == NULL)
					return;
				snprintf(indexed, 64u, "usb-storage,bus=sticks.0,drive=stick%u,removable=on", sticks);
				sticks++;
				argv[n++] = "-device";
				argv[n++] = indexed;
				continue;
			}
			/* q35's AHCI has a port a bus, the PIIX's IDE two units a
			 * bus: where if=ide's index would have put the disk. */
			if (named) {
				int   q35 = m->machine_type != NULL && strcmp(m->machine_type, "q35") == 0;
				char  port[96];
				char *device;

				sprintf(indexed, "%s,id=disk%u", drive, ide);
				argv[n++] = "-drive";
				argv[n++] = indexed;
				snprintf(port, sizeof port, "ide-hd,drive=disk%u,bus=ide.%u,unit=%u%s", ide,
				         q35 ? ide : ide / 2u, q35 ? 0u : ide % 2u,
				         d->model[0] != '\0' ? ",model=" : "");
				device = d->model[0] != '\0' ? option(port, d->model) : strdup(port);
				if (device != NULL && d->serial[0] != '\0') {
					char *with = malloc(strlen(device) + 9u);

					if (with != NULL) {
						sprintf(with, "%s,serial=", device);
						device = option(with, d->serial);
					}
				}
				if (device == NULL)
					return;
				argv[n++] = "-device";
				argv[n++] = device;
				ide++;
				continue;
			}
			/* What change_medium() calls it, for a removable one. */
			if (d->type == 'f')
				sprintf(indexed, "%s,index=%u,id=floppy%u", drive, floppy, floppy);
			else if (d->type == 'c')
				sprintf(indexed, "%s,index=%u,id=cdrom%u", drive, ide, cdrom);
			else
				sprintf(indexed, "%s,index=%u", drive, ide);
			floppy += d->type == 'f';
			cdrom += d->type == 'c';
			ide += d->type != 'f';
			argv[n++] = "-drive";
			argv[n++] = indexed;
		}
	}
	argv[n] = NULL;
	if (m->display != NULL) {
		setenv("DISPLAY", m->display, 1);
		if (m->xauthority != NULL)
			setenv("XAUTHORITY", m->xauthority, 1);
		/* What SDL and Mesa would otherwise leave behind them. */
		setenv("DBUS_SESSION_BUS_ADDRESS", "disabled:", 1);
		setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
	}
	setenv("HOME", "/nonexistent", 1);
	/* qemu's snapshots go here, unnamed once open. */
	if (m->cache[0] != '\0')
		setenv("TMPDIR", m->cache, 1);
	execvp(argv[0], argv);
}

/* In the child: the machine's emulator, a board's or a PC's. */
/* A floppy image's drive, 86Box's word for it, by the image's size. */
static const char *box_floppy_type(const char *path)
{
	struct stat st;

	if (stat(path, &st) != 0)
		return "35_2hd";
	switch (st.st_size) {
	case 163840: case 184320: case 327680: case 368640: return "525_2dd";
	case 1228800:                                       return "525_2hd";
	case 737280:                                        return "35_2dd";
	case 2949120:                                       return "35_2ed";
	default:                                            return "35_2hd";
	}
}

/* In the child: 86Box's settings for the machine, 86box.cfg in its
 * directory -- (state DIR) where given, so its CMOS settings, nvr/, are
 * kept as a PC's are, else the run's -- then 86Box, its COM1 on its own
 * stdio as qemu's is, in its window on the run's display. Returns to
 * fail. */
static void exec_86box(const hull_machine *m)
{
	const char *vm = m->state != NULL ? m->state : m->run_state;
	char        path[4400];
	char        app[4300];
	char        roms[4400];
	unsigned    floppy = 0u;
	unsigned    disk = 0u;
	unsigned    cdrom = 0u;
	FILE       *cfg;

	if (hull_86box_dir(app, sizeof app) != 0)
		return;
	snprintf(roms, sizeof roms, "%s/roms", app);
	strncat(app, "/squashfs-root/AppRun", sizeof app - strlen(app) - 1u);
	snprintf(path, sizeof path, "%s/86box.cfg", vm);
	if ((cfg = fopen(path, "w")) == NULL)
		return;
	fprintf(cfg, "[General]\nconfirm_exit = 0\nconfirm_reset = 0\nconfirm_save = 0\n\n");
	fprintf(cfg, "[Machine]\nmachine = %s\n", m->box_machine);
	if (m->box_cpu != NULL)
		fprintf(cfg, "cpu_family = %s\n", m->box_cpu);
	/* In KiB, a period's PC having 512K or 640K: hull_size_mib's MiB would
	 * round them to nothing. */
	if (m->memory != NULL) {
		char         *end;
		unsigned long kib = strtoul(m->memory, &end, 10);

		kib *= *end == 'G' ? 1024ul * 1024ul : *end == 'M' ? 1024ul : *end == 'K' ? 1ul :
		       1ul / 1024ul;
		if (kib > 0ul)
			fprintf(cfg, "mem_size = %lu\n", kib);
	}
	if (m->box_video != NULL)
		fprintf(cfg, "\n[Video]\ngfxcard = %s\n", m->box_video);
	if (m->box_sound != NULL)
		fprintf(cfg, "\n[Sound]\nsndcard = %s\n", m->box_sound);
	fprintf(cfg, "\n[Ports (COM & LPT)]\nserial1_enabled = 1\nserial1_device = stdio\n"
	        "\n[Virtual Console (COM) #1]\nmode = 0\n");
	fprintf(cfg, "\n[Floppy and CD-ROM drives]\n");
	for (unsigned i = 0u; i < m->media_count; i++) {
		const medium *d = &m->media[i];

		if (d->type == 'f' && floppy < 2u) {
			floppy++;
			fprintf(cfg, "fdd_%02u_type = %s\nfdd_%02u_fn = %s\n", floppy,
			        box_floppy_type(d->path), floppy, d->path);
		} else if (d->type == 'c' && cdrom < 1u) {
			cdrom++;
			fprintf(cfg, "cdrom_01_parameters = 1, atapi\ncdrom_01_ide_channel = 1:0\n"
			        "cdrom_01_image_path = %s\n", d->path);
		}
	}
	for (unsigned i = 0u; i < m->media_count; i++) {
		const medium *d = &m->media[i];
		struct stat   st;

		/* A disk's geometry from its size, 63 sectors and 16 heads, as
		 * an IDE disk of the period is addressed. */
		if (d->type == 'd' && disk < 2u && stat(d->path, &st) == 0) {
			if (disk == 0u)
				fprintf(cfg, "\n[Hard disks]\n");
			disk++;
			fprintf(cfg, "hdd_%02u_parameters = 63, 16, %llu, 0, ide\nhdd_%02u_fn = %s\n"
			        "hdd_%02u_ide_channel = 0:%u\n", disk,
			        (unsigned long long)st.st_size / (63ull * 16ull * 512ull), disk, d->path,
			        disk, disk - 1u);
		}
	}
	if (fclose(cfg) != 0)
		return;
	/* COM1 on stdio reads stdin at its start, and a pipe with nothing in
	 * it holds the machine there, never started (measured: 0 Hz until
	 * stdin was /dev/null). So its COM1 is output alone: what the guest
	 * writes reaches the run; what is typed goes to its window. */
	{
		int null = open("/dev/null", O_RDONLY | O_CLOEXEC);

		if (null < 0 || dup2(null, 0) < 0)
			return;
	}
	setenv("DISPLAY", m->display, 1);
	if (m->xauthority != NULL)
		setenv("XAUTHORITY", m->xauthority, 1);
	setenv("QT_QPA_PLATFORM", "xcb", 1);
	snprintf(path, sizeof path, "%s/86box.log", m->run_state);
	execl(app, app, "-P", vm, "-R", roms, "-N", "-L", path, (char *)NULL);
}

/* `hull virtualbox pc`, the outer vm and VirtualBox in it, COM1 its
 * stdout. */
static void exec_vbox(const hull_machine *m)
{
	static char self[PATH_MAX];
	static char agent[PATH_MAX + 16];
	static char work[4200];
	static char memory[32];
	static char cpus[32];
	static char key[24];
	char       *argv[20u + 2u * PC_MAX_MEDIA];
	unsigned    n = 0u;
	ssize_t     length = readlink("/proc/self/exe", self, sizeof self - 1u);
	const char *slash;
	char        boot = 'd';

	if (length <= 0)
		return;
	self[length] = '\0';
	slash = strrchr(self, '/');
	snprintf(agent, sizeof agent, "%.*s/hull-agent", (int)(slash != NULL ? slash - self : 0), self);
	{
		char dir[4096];

		if (hull_vbox_dir(dir, sizeof dir) != 0)
			return;
		snprintf(work, sizeof work, "%s-run/pc-%ld", dir, (long)getpid());
	}
	/* The spec's size in MiB, VirtualBox's unit: a number, then K, M, G
	 * or T, which the plan has checked. */
	{
		char              *end = NULL;
		unsigned long long size = m->memory != NULL ? strtoull(m->memory, &end, 10) : 1024ull;

		if (end != NULL)
			size = *end == 'G' ? size << 10 : *end == 'T' ? size << 20 :
			       *end == 'K' ? size >> 10 : *end == 'M' ? size : size >> 20;
		snprintf(memory, sizeof memory, "%llu", size);
	}
	snprintf(cpus, sizeof cpus, "%s", m->cpus != NULL ? m->cpus : "1");
	boot = m->boot == 'd' ? 'c' : m->boot == 'a' ? 'f' : 'd';
	argv[n++] = self;
	argv[n++] = "virtualbox";
	argv[n++] = "pc";
	argv[n++] = work;
	argv[n++] = agent;
	argv[n++] = memory;
	argv[n++] = cpus;
	argv[n++] = m->network ? "nat" : "none";
	argv[n++] = m->vbox_efi == 2 ? "efi-secure" : m->vbox_efi ? "efi" : "bios";
	argv[n++] = m->nic == NULL || strcmp(m->nic, "e1000") == 0 ? "82540EM" :
	            strcmp(m->nic, "pcnet") == 0 ? "Am79C973" : "virtio";
	argv[n++] = m->machine_type != NULL && strcmp(m->machine_type, "q35") == 0 ? "ich9" : "piix3";
	argv[n++] = m->tpm ? "yes" : "no";
	argv[n++] = boot == 'c' ? "dvd" : boot == 'f' ? "floppy" : "disk";
	/* Its screen: the outer vm's, VirtualBox's window drawn on it. In a
	 * window of the outer qemu's on the display the run was given, or for
	 * hull-gui, its monitor linked as a pc's own display.qmp would be. */
	if (m->local) {
		argv[n++] = "local";
		argv[n++] = (char *)run_file(m, "display.qmp");
	} else if (m->display != NULL) {
		argv[n++] = "window";
		argv[n++] = "-";
		setenv("DISPLAY", m->display, 1);
		if (m->xauthority != NULL)
			setenv("XAUTHORITY", m->xauthority, 1);
	} else {
		argv[n++] = "none";
		argv[n++] = "-";
	}
	snprintf(key, sizeof key, "%ld", m->boot_key);
	argv[n++] = key;
	argv[n++] = m->gpu == 2 ? "venus" : m->gpu == 1 ? "virgl" : "none";
	argv[n++] = m->direct ? "direct" : "overlay";
	/* Its ports, at its own address: `hull virtualbox pc` forwards each
	 * through the outer vm and VirtualBox's NAT to the guest. */
	{
		static char ports[PC_MAX_PORTS * 16u + 1u];
		size_t      at = 0u;

		for (unsigned i = 0u; i < m->port_count && at < sizeof ports; i++)
			at += (size_t)snprintf(ports + at, sizeof ports - at, "%s%u:%u", i > 0u ? "," : "",
			                       m->port_host[i], m->port_guest[i]);
		setenv("HULL_VBOX_ADDRESS", m->address, 1);
		setenv("HULL_VBOX_PORTS", ports, 1);
		/* And its display card, (vga ...), VMSVGA where it names none. */
		setenv("HULL_VBOX_VGA", m->vga != NULL ? m->vga : "vmware", 1);
	}
	/* Its wires: each segment's port of the core's switch kept open
	 * across the exec, `FD:MAC` each, comma between, for `hull virtualbox
	 * pc` to carry to a card of VirtualBox's (cli/vbox_host.c). */
	{
		static char wires[PC_MAX_SEGMENTS * 32u + 1u];
		size_t      at = 0u;

		for (unsigned i = 0u; i < m->segment_count; i++) {
			unsigned char mac[6];
			int           fd = fcntl(m->segment_fd[i], F_DUPFD, 3);

			if (fd < 0)
				continue;
			hull_access_segment_mac(m->address, m->segment[i], i, mac);
			at += (size_t)snprintf(wires + at, sizeof wires - at,
			                       "%s%d:%02x%02x%02x%02x%02x%02x", at > 0u ? "," : "", fd,
			                       mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
		}
		setenv("HULL_VBOX_SEGMENTS", wires, 1);
	}
	for (unsigned i = 0u; i < m->media_count; i++) {
		argv[n++] = m->media[i].type == 'c' ? "cdrom" : m->media[i].type == 'f' ? "floppy" :
		            m->media[i].type == 'u' ? "usb" : "disk";
		argv[n++] = m->media[i].path;
	}
	argv[n] = NULL;
	execv(self, argv);
}

static void exec_qemu(const hull_machine *m)
{
	if (m->box == 2) {
		exec_vbox(m);
		return;
	}
	if (m->box) {
		exec_86box(m);
		return;
	}
	if (board_named(m->machine_type) != NULL)
		exec_board(m, board_named(m->machine_type));
	else if (m->arm64)
		exec_arm_pc(m);
	else
		exec_pc(m);
}

/* What COM1 said, to the console where one is joined. */
static void to_console(hull_machine *m, const uint8_t *data, size_t n)
{
	pthread_mutex_lock(&m->lock);
	if (m->console != NULL && m->console->to >= 0 && write(m->console->to, data, n) < 0) {
		/* Full: a console's reader behind, and what it missed is gone. */
	}
	pthread_mutex_unlock(&m->lock);
}

/* Whether a board said the line it says once stopped, whole and alone. */
static void hear_stopped(hull_machine *m, const uint8_t *data, size_t n)
{
	size_t wanted = m->stop_says != NULL ? strlen(m->stop_says) : 0u;

	for (size_t i = 0u; wanted > 0u && i < n; i++) {
		if (data[i] == '\n') {
			while (m->said_length > 0u && m->said_line[m->said_length - 1u] == '\r')
				m->said_length--;
			if (m->said_length == wanted && memcmp(m->said_line, m->stop_says, wanted) == 0) {
				pthread_mutex_lock(&m->lock);
				m->said_stopped = 1;
				pthread_cond_broadcast(&m->done_cond);
				pthread_mutex_unlock(&m->lock);
			}
			m->said_length = 0u;
		} else if (m->said_length < sizeof m->said_line) {
			m->said_line[m->said_length++] = (char)data[i];
		}
	}
}

/* The console ended, its thread reading to the pipe's end. */
static void end_console(hull_machine *m)
{
	pthread_mutex_lock(&m->lock);
	if (m->console != NULL && m->console->to >= 0) {
		close(m->console->to);
		m->console->to = -1;
	}
	pthread_mutex_unlock(&m->lock);
}

/* The machine's end said. */
static void finish(hull_machine *m, int code, int signum)
{
	/* Powered off by itself: a collection's writes go back into it, before
	 * the machine's end is said. Killed or failed, the image is dropped,
	 * as a crash would leave it untrustworthy. */
	if (code == 0 && signum == 0)
		for (unsigned i = 0u; i < m->media_count; i++)
			if (m->media[i].write_back && m->media[i].fd >= 0)
				write_back(m, &m->media[i]);
	pthread_mutex_lock(&m->lock);
	m->done = 1;
	pthread_cond_broadcast(&m->done_cond);
	pthread_mutex_unlock(&m->lock);
	end_console(m);
	host->on_exit(m->core, m, NULL, code, signum);
	host->on_state(m->core, m, "stopped");
}

/* What a board's second UART says with no console joined to it, read off its
 * socket so that the emulator never waits for room in it, and the last of it
 * kept for the console that comes: bytes sent one at a time filled it after a
 * few hundred, and the whole board stopped. 0 where there is no more to come. */
#define SECOND_KEPT 65536u
static int keep_second(hull_machine *m)
{
	uint8_t buffer[4096];
	ssize_t n = 1;

	pthread_mutex_lock(&m->lock);
	if (m->console2 == NULL && (n = recv(m->serial2, buffer, sizeof buffer, MSG_DONTWAIT)) > 0) {
		size_t over;

		if (m->second_said == NULL)
			m->second_said = malloc(SECOND_KEPT);
		over = m->second_length + (size_t)n > SECOND_KEPT ? m->second_length + (size_t)n - SECOND_KEPT : 0u;
		if (m->second_said != NULL) {
			memmove(m->second_said, m->second_said + over, m->second_length - over);
			memcpy(m->second_said + m->second_length - over, buffer, (size_t)n);
			m->second_length += (size_t)n - over;
		}
	} else if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
		n = 1;
	}
	pthread_mutex_unlock(&m->lock);
	return n > 0;
}

/* The two pipes handed on until both end, then the end said. */
static void power_watch(hull_machine *m);

static void read_machine(hull_machine *m)
{
	struct pollfd fds[3] = { { m->out, POLLIN, 0 }, { m->err, POLLIN, 0 }, { -1, POLLIN, 0 } };
	uint8_t       buffer[65536];
	int           second = m->serial2;
	int           status = 0;
	int           open_fds = 2;
	const int     wakes = m->wake_lan || m->wake_rtc;

	while (open_fds > 0) {
		int joined;

		/* A PC that wakes: qemu stopped by -no-shutdown keeps its pipes
		 * open, so it is asked, once a second, whether it is off. */
		if (wakes)
			power_watch(m);
		/* A console joined to the second port reads it itself; whether it
		 * has left is looked at now and then. */
		pthread_mutex_lock(&m->lock);
		joined = second >= 0 && m->console2 != NULL;
		pthread_mutex_unlock(&m->lock);
		fds[2].fd = joined ? -1 : second;
		if (poll(fds, 3u, joined ? 200 : wakes ? 1000 : -1) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (fds[2].fd >= 0 && fds[2].revents != 0 && !keep_second(m))
			second = -1;
		for (unsigned i = 0u; i < 2u; i++) {
			ssize_t n;

			if (fds[i].fd < 0 || fds[i].revents == 0)
				continue;
			n = read(fds[i].fd, buffer, sizeof buffer);
			if (n > 0) {
				host->on_data(m->core, NULL, (int)i + 1, buffer, (size_t)n);
				if (i == 0u) {
					to_console(m, buffer, (size_t)n);
					hear_stopped(m, buffer, (size_t)n);
				}
			} else if (n == 0 || errno != EINTR) {
				fds[i].fd = -1;
				open_fds--;
			}
		}
	}
	/* What qemu forked and left, Venus's render server, ended while
	 * qemu is still a zombie and its session's id cannot be reused. */
	{
		siginfo_t info;

		while (waitid(P_PID, (id_t)m->pid, &info, WEXITED | WNOWAIT) < 0 && errno == EINTR)
			;
		hull_display_end_session(m->pid);
	}
	while (waitpid(m->pid, &status, 0) < 0 && errno == EINTR)
		;
	finish(m, WIFSIGNALED(status) ? -1 : WEXITSTATUS(status),
	       WIFSIGNALED(status) ? WTERMSIG(status) : 0);
}

/* Each of the `n` descriptors that is open, closed. */
static void close_all(int *fds, unsigned n)
{
	for (unsigned i = 0u; i < n; i++)
		if (fds[i] >= 0)
			close(fds[i]);
}

/* qemu started, its stdio this machine's: 0, or -1 with m->why, nothing
 * of it left open, the core living on past a failure. Forked from the
 * thread that lives as long as it, PR_SET_PDEATHSIG going by the thread
 * and not the process. */
/* Apple's SMC key from the user's file: 64 printable characters, a line
 * end after them allowed. Apple's, so never in hull's tree or its plans;
 * read as the machine starts, into m->osk. 0, or -1 with m->why. */
static int read_osk(hull_machine *m)
{
	char    key[80];
	FILE   *in = fopen(m->smc, "re");
	size_t  got = in != NULL ? fread(key, 1u, sizeof key - 1u, in) : 0u;

	if (in != NULL)
		fclose(in);
	while (got > 0u && (key[got - 1u] == '\n' || key[got - 1u] == '\r'))
		got--;
	key[got] = '\0';
	for (size_t i = 0u; i < got; i++)
		if (key[i] < 0x20 || key[i] > 0x7e || key[i] == ',')
			got = 0u;
	if (in == NULL || got != 64u) {
		snprintf(m->why, sizeof m->why, "(smc %s): Apple's SMC key is 64 characters, read from "
		         "this file, the user's own: %s\n", m->smc,
		         in == NULL ? strerror(errno) : "it holds no such key");
		return -1;
	}
	memcpy(m->osk, key, 65u);
	return 0;
}

static int launch(hull_machine *m)
{
	int   fds[8] = { -1, -1, -1, -1, -1, -1, -1, -1 };
	int  *in = fds, *monitor = fds + 2, *out = fds + 4, *err = fds + 6;
	pid_t parent = getpid();
	pid_t child;
	const char *venus;

	/* Venus's needs on the host, as on a vm (engine/display.c). */
	if (m->gpu == 2 && (venus = hull_display_venus_refusal()) != NULL) {
		snprintf(m->why, sizeof m->why, "%s\n", venus);
		return -1;
	}
	if (m->smc != NULL && read_osk(m) != 0)
		return -1;
	if (is_mac(m->machine_type)) {
		char emulator[4200];

		if (mac_emulator(emulator, sizeof emulator) != 0) {
			snprintf(m->why, sizeof m->why, "a PowerPC Mac runs under qemu-system-ppc, Debian's "
			         "qemu-system-ppc, which is not installed: `make qemu-ppc` unpacks it into "
			         "the user's cache\n");
			return -1;
		}
	}
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, in) != 0 ||
	    socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, monitor) != 0) {
		snprintf(m->why, sizeof m->why, "a socket for the machine could not be made\n");
		close_all(fds, 8u);
		return -1;
	}
	if (pipe2(out, O_CLOEXEC) != 0 || pipe2(err, O_CLOEXEC) != 0) {
		snprintf(m->why, sizeof m->why, "a pipe for the machine could not be made\n");
		close_all(fds, 8u);
		return -1;
	}
	if (has_second_uart(m)) {
		int pair[2];

		if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0) {
			snprintf(m->why, sizeof m->why, "a socket for the machine could not be made\n");
			close_all(fds, 8u);
			return -1;
		}
		m->serial2      = pair[0];
		m->serial2_peer = pair[1];
	}
	/* Its cards as the host has them now, each bound to vfio-pci with its
	 * whole group and one machine's at a time; and the guest's memory,
	 * which VFIO pins for their DMA, within what the user may lock --
	 * refused saying so rather than left to fail in qemu's log. */
	for (unsigned i = 0u; i < m->device_count; i++)
		if (hull_hostdev_find(&m->device[i], m->why, sizeof m->why - 1u) != NULL) {
			strcat(m->why, "\n");
			close_all(fds, 8u);
			return -1;
		}
	if (m->device_count > 0u) {
		struct rlimit      locked;
		unsigned long long wanted = ((unsigned long long)(m->memory != NULL ?
		                             hull_size_mib(m->memory) : 128u) + 64ull) << 20;

		if (hull_hostdev_claim(m, m->device, m->device_count, m->why, sizeof m->why - 1u) != NULL) {
			strcat(m->why, "\n");
			close_all(fds, 8u);
			return -1;
		}
		if (getrlimit(RLIMIT_MEMLOCK, &locked) != 0)
			locked.rlim_cur = locked.rlim_max = 0;
		if (locked.rlim_cur != RLIM_INFINITY && locked.rlim_cur < wanted) {
			if (locked.rlim_max == RLIM_INFINITY || locked.rlim_max >= wanted) {
				locked.rlim_cur = wanted;
				setrlimit(RLIMIT_MEMLOCK, &locked);
			} else {
				snprintf(m->why, sizeof m->why, "a PCI device by VFIO pins the guest's %llu "
				         "MiB, and the user may lock %llu MiB: memlock in limits.conf, or "
				         "LimitMEMLOCK for the user's manager, raises it\n",
				         (wanted >> 20) - 64ull, (unsigned long long)(locked.rlim_max >> 20));
				hull_hostdev_unclaim(m);
				close_all(fds, 8u);
				return -1;
			}
		}
	}
	m->monitor_peer = monitor[1];
	m->local_display = ((m->vnc && m->gpu == 0) || m->local) && m->run_state_made &&
	                   hull_display_fits(run_file(m, "display.qmp"));
	if (m->local && !m->local_display) {
		snprintf(m->why, sizeof m->why, "(display local) needs its monitor's socket in the "
		         "machine's run directory, whose path is too long for one\n");
		m->monitor_peer = -1;
		close_all(fds, 8u);
		return -1;
	}
	child = fork();
	if (child < 0) {
		snprintf(m->why, sizeof m->why, "qemu could not be started\n");
		m->monitor_peer = -1;
		close_all(fds, 8u);
		return -1;
	}
	/* virtualbox-pc's work is named for the process it runs in. */
	if (child > 0 && m->box == 2)
		m->vbox_child = child;
	if (child == 0) {
		if (dup2(in[1], 0) < 0 || dup2(out[1], 1) < 0 || dup2(err[1], 2) < 0 ||
		    setsid() < 0 || prctl(PR_SET_PDEATHSIG, SIGKILL, 0L, 0L, 0L) != 0 ||
		    getppid() != parent || prctl(PR_SET_NO_NEW_PRIVS, 1L, 0L, 0L, 0L) != 0)
			_exit(126);
		/* Nothing of the core's goes on; exec_qemu gives each made image
		 * a descriptor of its own that does. */
		close_range(3u, ~0u, CLOSE_RANGE_CLOEXEC);
		exec_qemu(m);
		dprintf(2, "qemu-system-x86_64, which a pc machine needs: %s\n", strerror(errno));
		_exit(127);
	}
	close(in[1]);
	close(out[1]);
	close(err[1]);
	close(monitor[1]);
	if (m->serial2_peer >= 0) {
		close(m->serial2_peer);
		m->serial2_peer = -1;
	}
	for (unsigned i = 0u; i < m->segment_count; i++) {
		close(m->segment_fd[i]);
		m->segment_fd[i] = -1;
	}
	for (unsigned i = 0u; i < m->line_count; i++) {
		close(m->line_fd[i]);
		m->line_fd[i] = -1;
	}
	if (m->lora_fd >= 0) {
		close(m->lora_fd);
		m->lora_fd = -1;
	}
	if (m->nrf24_fd >= 0) {
		close(m->nrf24_fd);
		m->nrf24_fd = -1;
	}
	for (unsigned i = 0u; i < 2u; i++) {
		if (m->can_fd[i] >= 0)
			close(m->can_fd[i]);
		m->can_fd[i] = -1;
	}
	/* qemu has the USB host's end now; this one, `usb`'s, is kept. */
	if (m->usb_peer >= 0) {
		close(m->usb_peer);
		m->usb_peer = -1;
	}
	if (m->wifi_air_fd >= 0) {
		close(m->wifi_air_fd);
		m->wifi_air_fd = -1;
	}
	if (m->ble_air_fd >= 0) {
		close(m->ble_air_fd);
		m->ble_air_fd = -1;
	}
	if (m->local_display)
		hull_display_link(run_file(m, "display.qmp"), m->address, m->display_link,
		                  sizeof m->display_link);
	pthread_mutex_lock(&m->lock);
	m->pid   = child;
	m->input = in[0];
	m->monitor = monitor[0];
	m->out   = out[0];
	m->err   = err[0];
	pthread_mutex_unlock(&m->lock);
	return 0;
}

static int         wait_done(hull_machine *m, int ms);
static const char *monitor_say(hull_machine *m, const char *command, char *why, size_t cap);

/* (boot_key N): Enter pressed by QMP once a second for the first N
 * seconds, which is what a person at the screen does for a firmware or
 * loader waiting on a key -- a UEFI disc's "Press any key to boot from CD
 * or DVD", Windows' among them, which otherwise times out into the next
 * boot entry with nobody there. Ends with the machine; a paused one is not
 * pressed. A key too early is lost, not stored, so it repeats rather than
 * guessing when the prompt is up, and the plan says for how long. */
static void *press_keys(void *arg)
{
	static const char command[] =
	        "{\"execute\":\"send-key\",\"arguments\":{\"keys\":"
	        "[{\"type\":\"qcode\",\"data\":\"ret\"}]}}\n";
	hull_machine *m = arg;

	for (long left = m->boot_key; left > 0; left--) {
		char why[256];
		int  paused;

		if (wait_done(m, 1000))
			break;
		pthread_mutex_lock(&m->lock);
		paused = m->paused;
		pthread_mutex_unlock(&m->lock);
		if (paused)
			continue;
		pthread_mutex_lock(&m->monitor_lock);
		(void)monitor_say(m, command, why, sizeof why);
		pthread_mutex_unlock(&m->monitor_lock);
	}
	return NULL;
}

/* The machine's thread: its images, qemu, and what it says to its end. */
static int monitor_answer_for(hull_machine *m, char *why, size_t cap, long left, char *said,
                              size_t said_cap);

/* Whether the machine's disks hold a state `hull stop --save` kept: a
 * snapshot hull-saved of the running machine, its memory in it, in the
 * first disk, a qcow2 under (mutable direct). A PC on qemu alone. */
static int saved_state(hull_machine *m)
{
	static char table[16384];
	const char *disk = NULL;

	if (!m->direct || m->box || is_mac(m->machine_type) || board_named(m->machine_type) != NULL)
		return 0;
	for (unsigned i = 0u; i < m->media_count && disk == NULL; i++)
		if (m->media[i].type == 'd' && m->media[i].path != NULL && m->media[i].collection == NULL)
			disk = m->media[i].path;
	if (disk == NULL)
		return 0;
	{
		const char *const argv[] = { "qemu-img", "snapshot", "-U", "-l", disk, NULL };

		memset(table, 0, sizeof table);
		if (hull_hostnet_run(argv, table, sizeof table) != 0)
			return 0;
	}
	for (const char *line = table; *line != '\0';) {
		const char *end = strchr(line, '\n');
		size_t      n = end != NULL ? (size_t)(end - line) : strlen(line);
		char        row[512];
		char        id[32];
		char        tag[128];
		char        size[32];

		snprintf(row, sizeof row, "%.*s", (int)(n < sizeof row ? n : sizeof row - 1u), line);
		line += n + (end != NULL);
		if (sscanf(row, "%31s %127s %31s", id, tag, size) == 3 && isdigit((unsigned char)id[0]) &&
		    strcmp(tag, "hull-saved") == 0)
			return strcmp(size, "0") != 0;
	}
	return 0;
}

/* The saved state deleted from every disk once the machine has resumed
 * from it, by the monitor's delvm: said where it fails, for the next
 * start would resume from it again. */
static void drop_saved_state(hull_machine *m)
{
	static const char command[] = "{\"execute\":\"human-monitor-command\",\"arguments\":"
	                              "{\"command-line\":\"delvm hull-saved\"}}\n";
	char              said[512] = "";
	const char       *wrong;

	pthread_mutex_lock(&m->monitor_lock);
	wrong = monitor_say(m, "{\"execute\":\"query-status\"}\n", m->monitor_why,
	                    sizeof m->monitor_why);
	if (wrong == NULL) {
		if (send(m->monitor, command, strlen(command), MSG_NOSIGNAL) < 0 ||
		    monitor_answer_for(m, m->monitor_why, sizeof m->monitor_why, 60000L, said,
		                       sizeof said) != 1)
			wrong = m->monitor_why;
		else if (said[0] != '\0')
			wrong = said;
	}
	pthread_mutex_unlock(&m->monitor_lock);
	if (wrong != NULL) {
		char line[700];
		int  length = snprintf(line, sizeof line, "its saved state could not be dropped: %s; "
		                       "`hull snapshot delete FILE hull-saved` does it\n", wrong);

		host->on_data(m->core, NULL, 2, (const uint8_t *)line, (size_t)length);
	}
}

static const char *qmp(hull_machine *m, const char *command);
static int hmp(hull_machine *m, const char *command, char *said, size_t cap);

/* A line of the audio log, said in the machine's output as it comes. */
static void audio_said(void *context, const char *line)
{
	hull_machine *m = context;
	char          said[300];
	int           n = snprintf(said, sizeof said, "hull: audio: %s\n", line);

	if (n > 0)
		host->on_data(m->core, NULL, 2, (const uint8_t *)said, (size_t)n > sizeof said ? sizeof said - 1u : (size_t)n);
}

/* Each source captured into the machine's directory, its log begun, and the
 * machine, paused until then, let go. Whatever fails is said, and the
 * machine runs on. */
static void audio_begins(hull_machine *m)
{
	const char *names[HULL_AUDIO_SOURCES];
	const char *paths[HULL_AUDIO_SOURCES];
	static __thread char captured[HULL_AUDIO_SOURCES][4400];
	char        why[300];
	const char *wrong;
	int         has_card = m->sound != NULL && strcmp(m->sound, "none") != 0;

	/* As launch() made them: the speaker always, the FM of an AdLib or an
	 * SB16, and a card's own. */
	m->audio_count = 0u;
	snprintf(m->audio_names[m->audio_count++], sizeof m->audio_names[0], "speaker");
	if (has_card && (strcmp(m->sound, "adlib") == 0 || strcmp(m->sound, "sb16") == 0))
		snprintf(m->audio_names[m->audio_count++], sizeof m->audio_names[0], "fm");
	if (has_card && strcmp(m->sound, "adlib") != 0)
		snprintf(m->audio_names[m->audio_count++], sizeof m->audio_names[0], "card");
	for (unsigned i = 0u; i < m->audio_count; i++) {
		char command[4600];
		char said[200];

		snprintf(captured[i], sizeof captured[i], "%s", run_file(m, m->audio_names[i]));
		snprintf(captured[i] + strlen(captured[i]), sizeof captured[i] - strlen(captured[i]), ".wav");
		unlink(captured[i]);
		/* What HMP prints is its refusal; a capture made prints nothing. */
		snprintf(command, sizeof command, "wavcapture %s %s", captured[i], m->audio_names[i]);
		if (!hmp(m, command, said, sizeof said))
			audio_said(m, "a capture could not be asked for: qemu's monitor did not answer");
		else if (said[0] != '\0')
			audio_said(m, said);
		names[i] = m->audio_names[i];
		paths[i] = captured[i];
	}
	{
		hull_audio_log *log = hull_audio_log_start(names, paths, m->audio_count, m->audio_log, m->audio_record,
		                                           audio_said, m, why, sizeof why);

		if (log == NULL)
			audio_said(m, why);
		/* Under the lock, as pc_stop hushes it under the lock. */
		pthread_mutex_lock(&m->lock);
		m->audio = log;
		pthread_mutex_unlock(&m->lock);
	}
	if ((wrong = qmp(m, "{\"execute\":\"cont\"}\n")) != NULL)
		audio_said(m, wrong);
}

/* The last of each source read and said, and its capture removed. */
static void audio_ends(hull_machine *m)
{
	hull_audio_log *log;

	pthread_mutex_lock(&m->lock);
	log = m->audio;
	m->audio = NULL;
	pthread_mutex_unlock(&m->lock);
	/* A log that could not start leaves its captures all the same, and
	 * the run's directory is not left with them in it. */
	if (log != NULL)
		hull_audio_log_stop(log);
	for (unsigned i = 0u; i < m->audio_count; i++) {
		char path[4400];

		snprintf(path, sizeof path, "%s.wav", run_file(m, m->audio_names[i]));
		unlink(path);
	}
}

static void *run_machine(void *arg)
{
	hull_machine *m = arg;
	int           failed = 0;
	int           stopped;
	int           pressing;

	for (unsigned i = 0u; i < m->media_count && !failed; i++) {
		if (m->media[i].collection != NULL && m->box == 2) {
			failed = make_named_image(m, &m->media[i]) != 0;
		} else if (m->media[i].collection != NULL) {
			int served = serve_collection(m, &m->media[i]);

			failed = served < 0 || (served == 0 && make_image(m, &m->media[i]) != 0);
		}
	}
	pthread_mutex_lock(&m->lock);
	stopped = m->stopping;
	pthread_mutex_unlock(&m->lock);
	if (stopped) {
		finish(m, -1, SIGTERM);
		return NULL;
	}
	if (!failed && (m->resume = saved_state(m)) != 0) {
		static const char said[] = "resuming from its saved state, hull-saved; `hull snapshot "
		                           "delete FILE hull-saved` discards it\n";

		host->on_data(m->core, NULL, 2, (const uint8_t *)said, sizeof said - 1u);
	}
	if (failed || prepare_state(m) != 0 || launch(m) != 0) {
		host->on_data(m->core, NULL, 2, (const uint8_t *)m->why, strlen(m->why));
		release_state(m);
		finish(m, 125, 0);
		return NULL;
	}
	/* Resumed, its saved state is spent, as VirtualBox's is at a start:
	 * the next start boots, or resumes from a later save. */
	if (m->resume)
		drop_saved_state(m);
	if (m->seeded == 2) {
		char said[160];
		int  n = snprintf(said, sizeof said, "hull: this run's chance is seed %lu: (seed %lu) in its (tuning (pc ...)) "
		                  "makes it again\n", m->seed, m->seed);

		if (n > 0)
			host->on_data(m->core, NULL, 2, (const uint8_t *)said, (size_t)n);
	}
	if (m->audio_wanted && !m->box)
		audio_begins(m);
	/* qemu's monitor presses them; VirtualBox's outer vm, its own. */
	pressing = m->boot_key > 0 && !m->box && pthread_create(&m->presser, NULL, press_keys, m) == 0;
	read_machine(m);
	audio_ends(m);
	if (pressing)
		pthread_join(m->presser, NULL);
	release_state(m);
	return NULL;
}

static hull_status create(hull_core *core, hull_buf plan, int box, hull_machine **out,
                          hull_error *error);

static hull_status pc_create(hull_core *core, hull_buf plan, hull_machine **out, hull_error *error)
{
	return create(core, plan, 0, out, error);
}

static hull_status vbox_create(hull_core *core, hull_buf plan, hull_machine **out,
                               hull_error *error)
{
	return create(core, plan, 2, out, error);
}

static hull_status box_create(hull_core *core, hull_buf plan, hull_machine **out, hull_error *error)
{
	return create(core, plan, 1, out, error);
}

static hull_status create(hull_core *core, hull_buf plan, int box, hull_machine **out,
                          hull_error *error)
{
	static char     said[512];
	hull_sexpr_doc  doc;
	hull_sexpr_form machine;
	hull_machine   *m;
	const char     *reason;

	*out = NULL;
	if (!hull_access_machine(&doc, plan.data, plan.len, &machine))
		return fail(error, HULL_ERR_UNSUPPORTED, "the plan is not canonical");
	if ((m = calloc(1u, sizeof *m)) == NULL)
		return fail(error, HULL_ERR_INTERNAL, "out of memory");
	m->core = core;
	m->box  = box;
	m->pid  = -1;
	m->out  = -1;
	m->err  = -1;
	m->input = -1;
	m->monitor = -1;
	m->lora_fd = -1;
	m->nrf24_fd = -1;
	m->can_fd[0] = m->can_fd[1] = -1;
	m->usb_fd = -1;
	m->usb_peer = -1;
	m->wifi_air_fd = -1;
	m->ble_air_fd  = -1;
	m->icount = -1;
	m->errata = -1;
	m->stop_byte = -1;
	m->serial2 = -1;
	m->serial2_peer = -1;
	pthread_mutex_init(&m->lock, NULL);
	pthread_mutex_init(&m->monitor_lock, NULL);
	pthread_mutex_init(&m->usb_lock, NULL);
	pthread_cond_init(&m->done_cond, NULL);
	pthread_cond_init(&m->power_changed, NULL);
	if ((reason = read_plan(m, &doc, &machine)) == NULL && m->cache[0] == '\0' && !m->direct)
		reason = make_cache(m);
	if (reason != NULL) {
		/* The detail outlives the machine: the core reads it after. */
		snprintf(said, sizeof said, "%s", reason);
		release(m);
		return fail(error, HULL_ERR_RUNTIME, said);
	}
	*out = m;
	return HULL_OK;
}

static hull_status pc_start(hull_core *core, hull_machine *m, hull_error *error)
{
	(void)core;
	/* A port on each wire, from the core's switch. */
	for (unsigned i = 0u; i < m->segment_count; i++) {
		static char detail[256];

		if (host->struct_size < offsetof(hull_host_ops, segment) + sizeof host->segment ||
		    host->segment == NULL)
			return fail(error, HULL_ERR_RUNTIME, "the core has no switch for a segment");
		m->segment_fd[i] = host->segment(m->core, m->segment[i], detail, sizeof detail);
		if (m->segment_fd[i] < 0)
			return fail(error, HULL_ERR_RUNTIME, detail);
	}
	/* The radio's air: a segment of the core's switch of its own, lora-NAME,
	 * which no Ethernet segment's name can be, carrying its packets as
	 * frames of type 0x88b5 to every other radio on it. */
	/* A port on each serial line, from the core's relay. */
	for (unsigned i = 0u; i < m->line_count; i++) {
		static char detail[256];

		if (host->struct_size < offsetof(hull_host_ops, line) + sizeof host->line || host->line == NULL)
			return fail(error, HULL_ERR_RUNTIME, "the core has no serial lines");
		if ((m->line_fd[i] = host->line(m->core, m->line[i], detail, sizeof detail)) < 0)
			return fail(error, HULL_ERR_RUNTIME, detail);
	}
	if (m->lora != NULL) {
		static char detail[256];
		char        key[80];

		if (host->struct_size < offsetof(hull_host_ops, segment) + sizeof host->segment ||
		    host->segment == NULL)
			return fail(error, HULL_ERR_RUNTIME, "the core has no switch for a LoRa air");
		snprintf(key, sizeof key, "lora-%s", m->lora);
		if ((m->lora_fd = host->segment(m->core, key, detail, sizeof detail)) < 0)
			return fail(error, HULL_ERR_RUNTIME, detail);
	}
	/* A port on each CAN bus, from the core's relay. */
	for (unsigned i = 0u; i < 2u; i++) {
		static char detail[256];

		if (m->can[i] == NULL)
			continue;
		if (host->struct_size < offsetof(hull_host_ops, can) + sizeof host->can || host->can == NULL)
			return fail(error, HULL_ERR_RUNTIME, "the core has no CAN buses");
		if ((m->can_fd[i] = host->can(m->core, m->can[i], detail, sizeof detail)) < 0)
			return fail(error, HULL_ERR_RUNTIME, detail);
	}
	/* An nRF24L01+'s air: the LoRa radios' kind of segment, lora-NAME,
	 * its packets of kind 4 there (core/segment.c), so that the boards'
	 * places, the time on air and collisions are the LoRa air's. */
	if (m->nrf24 != NULL) {
		static char detail[256];
		char        key[80];

		if (host->struct_size < offsetof(hull_host_ops, segment) + sizeof host->segment ||
		    host->segment == NULL)
			return fail(error, HULL_ERR_RUNTIME, "the core has no switch for an nRF24L01+'s air");
		snprintf(key, sizeof key, "lora-%s", m->nrf24);
		if ((m->nrf24_fd = host->segment(m->core, key, detail, sizeof detail)) < 0)
			return fail(error, HULL_ERR_RUNTIME, detail);
	}
	/* The scripted USB host's line: a socket pair, qemu's end given it as
	 * each run starts, this one `hull exec ID -- usb`'s. */
	if (m->usb_host) {
		int pair[2];

		if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0)
			return fail(error, HULL_ERR_RUNTIME, "a socket for the USB host could not be made");
		pthread_mutex_lock(&m->usb_lock);
		if (m->usb_fd >= 0)
			close(m->usb_fd);
		if (m->usb_peer >= 0)
			close(m->usb_peer);
		m->usb_fd   = pair[0];
		m->usb_peer = pair[1];
		pthread_mutex_unlock(&m->usb_lock);
	}
	if (m->wifi_air != NULL) {
		static char detail[256];
		char        key[80];

		if (host->struct_size < offsetof(hull_host_ops, segment) + sizeof host->segment ||
		    host->segment == NULL)
			return fail(error, HULL_ERR_RUNTIME, "the core has no switch for a WiFi air");
		snprintf(key, sizeof key, "air-%s", m->wifi_air);
		if ((m->wifi_air_fd = host->segment(m->core, key, detail, sizeof detail)) < 0)
			return fail(error, HULL_ERR_RUNTIME, detail);
	}
	if (m->ble_air != NULL && (m->wifi_air == NULL || strcmp(m->wifi_air, m->ble_air) != 0)) {
		static char detail[256];
		char        key[80];

		if (host->struct_size < offsetof(hull_host_ops, segment) + sizeof host->segment ||
		    host->segment == NULL)
			return fail(error, HULL_ERR_RUNTIME, "the core has no switch for a Bluetooth air");
		snprintf(key, sizeof key, "air-%s", m->ble_air);
		if ((m->ble_air_fd = host->segment(m->core, key, detail, sizeof detail)) < 0)
			return fail(error, HULL_ERR_RUNTIME, detail);
	}
	if (pthread_create(&m->reader, NULL, run_machine, m) != 0)
		return fail(error, HULL_ERR_INTERNAL, "the machine's thread could not start");
	m->reading = 1;
	host->on_state(m->core, m, "running");
	return HULL_OK;
}

/* Until qemu is reaped or `ms` pass: 1 if it was. */
static int wait_done(hull_machine *m, int ms)
{
	struct timespec until;
	int             done;

	clock_gettime(CLOCK_REALTIME, &until);
	until.tv_sec  += ms / 1000;
	until.tv_nsec += (long)(ms % 1000) * 1000000L;
	if (until.tv_nsec >= 1000000000L) {
		until.tv_sec++;
		until.tv_nsec -= 1000000000L;
	}
	pthread_mutex_lock(&m->lock);
	while (!m->done && pthread_cond_timedwait(&m->done_cond, &m->lock, &until) == 0)
		;
	done = m->done;
	pthread_mutex_unlock(&m->lock);
	return done;
}

static const char *monitor_say(hull_machine *m, const char *command, char *why, size_t cap);

/* A PC's stop presses its power button, as VirtualBox's ACPI Shutdown
 * does: qemu quits at TERM without a word to the guest, which for an XP
 * or a Linux with its disk mounted is the plug pulled. The guest is given
 * `timeout_ms` to act on it, then TERM and KILL as before. A board, a
 * Mac, 86Box's PC, a paused machine and a stop with no grace -- the
 * core's own end -- take TERM at once, having no button qemu presses.
 * 1 where the guest powered off, -1 where it was pressed and the grace
 * ran out, 0 where it was not pressed. */
static int pressed_power(hull_machine *m, int timeout_ms)
{
	static const char command[] = "{\"execute\":\"system_powerdown\"}\n";
	char              why[256];
	int               pressed;

	if (timeout_ms <= 0 || m->box || is_mac(m->machine_type) ||
	    board_named(m->machine_type) != NULL)
		return 0;
	pthread_mutex_lock(&m->lock);
	pressed = !m->done && !m->paused && m->monitor >= 0;
	pthread_mutex_unlock(&m->lock);
	if (!pressed)
		return 0;
	pthread_mutex_lock(&m->monitor_lock);
	pressed = monitor_say(m, command, why, sizeof why) == NULL;
	pthread_mutex_unlock(&m->monitor_lock);
	if (!pressed)
		return 0;
	return wait_done(m, timeout_ms) ? 1 : -1;
}

static void wake_board(hull_machine *m);

/* A board's firmware told to stop, by the byte its spec names, and waited
 * for until it says it has: qemu's end is the power's, and in the middle of
 * a write to its flash it tears it. The byte is sent again every ASK_MS, as
 * a chip loses what comes before its firmware opens the port, a boot's first
 * half second. As pressed_power() returns, but the emulator, which goes on,
 * is the caller's to end where it said so too. */
#define ASK_MS 250
static int asked_board(hull_machine *m, int timeout_ms)
{
	const uint8_t byte = (uint8_t)m->stop_byte;
	char          said[400];
	int           asked = 0, stopped = 0;

	if (timeout_ms <= 0 || m->stop_byte < 0)
		return 0;
	/* What it said of an earlier stop, by hand, is not of this one. */
	pthread_mutex_lock(&m->lock);
	m->said_stopped = 0;
	pthread_mutex_unlock(&m->lock);
	for (int left = timeout_ms; left > 0 && !stopped; left -= ASK_MS) {
		struct timespec until;
		int             sent;

		clock_gettime(CLOCK_REALTIME, &until);
		until.tv_nsec += (left < ASK_MS ? left : ASK_MS) * 1000000L;
		if (until.tv_nsec >= 1000000000L) {
			until.tv_sec++;
			until.tv_nsec -= 1000000000L;
		}
		pthread_mutex_lock(&m->lock);
		sent = !m->done && !m->paused && m->input >= 0 &&
		       send(m->input, &byte, 1u, MSG_DONTWAIT | MSG_NOSIGNAL) == 1;
		pthread_mutex_unlock(&m->lock);
		if (!sent && !asked)
			break;
		asked = 1;
		wake_board(m);
		pthread_mutex_lock(&m->lock);
		while (!m->done && !m->said_stopped &&
		       pthread_cond_timedwait(&m->done_cond, &m->lock, &until) != ETIMEDOUT)
			;
		stopped = m->said_stopped || m->done;
		pthread_mutex_unlock(&m->lock);
	}
	if (stopped)
		return 1;
	snprintf(said, sizeof said, asked ? "a board sent byte %d to stop did not say \"%.200s\" in %d ms; its "
	         "emulator is ended as it is" : "a board could not be sent byte %d to stop, so \"%.200s\" was not "
	         "waited for, of %d ms; its emulator is ended as it is", m->stop_byte, m->stop_says, timeout_ms);
	host->log(m->core, 4, said);
	return asked ? -1 : 0;
}

/* TERM, then KILL after `timeout_ms`, a PC's power button pressed first.
 * The reader reaps it, so the pid is signalled only while it is not done,
 * under the lock. */
static hull_status pc_stop(hull_core *core, hull_machine *m, int timeout_ms, hull_error *error)
{
	int pressed;

	(void)core;
	(void)error;
	pthread_mutex_lock(&m->lock);
	m->stopping = 1;
	/* Off: its reader quits qemu, and the machine ends at once. */
	if (m->off) {
		pthread_cond_broadcast(&m->power_changed);
		pthread_mutex_unlock(&m->lock);
		if (wait_done(m, 10000))
			return HULL_OK;
	} else {
		pthread_mutex_unlock(&m->lock);
	}
	if ((pressed = pressed_power(m, timeout_ms)) == 1)
		return HULL_OK;
	if (pressed == 0)
		pressed = asked_board(m, timeout_ms);
	pthread_mutex_lock(&m->lock);
	if (!m->done && m->pid > 0) {
		/* What qemu writes as it is killed is its own flush. */
		hull_audio_log_hush(m->audio);
		if (m->paused)
			kill(m->pid, SIGCONT);
		kill(m->pid, SIGTERM);
	}
	pthread_mutex_unlock(&m->lock);
	/* The grace spent on the button, qemu's TERM is a moment's. */
	if (!wait_done(m, pressed != 0 ? 2000 : timeout_ms > 0 ? timeout_ms : 1)) {
		pthread_mutex_lock(&m->lock);
		if (!m->done && m->pid > 0)
			kill(m->pid, SIGKILL);
		pthread_mutex_unlock(&m->lock);
		wait_done(m, 5000);
	}
	return HULL_OK;
}

static hull_status pc_destroy(hull_core *core, hull_machine *m, hull_error *error)
{
	if (m == NULL)
		return HULL_OK;
	if (m->reading) {
		pc_stop(core, m, 0, error);
		pthread_join(m->reader, NULL);
	}
	hull_display_unlink(m->display_link, run_file(m, "display.qmp"));
	release(m);
	return HULL_OK;
}

static hull_status pc_signal(hull_core *core, hull_machine *m, hull_stream *stream, int signum,
                             hull_error *error)
{
	(void)core;
	(void)error;
	/* A signal to a stream ends it; the machine goes on. */
	if (stream != NULL) {
		if (stream->socket >= 0)
			shutdown(stream->socket, SHUT_RDWR);
		else if (stream->second)
			(void)!write(stream->to, "", 1u);   /* its own thread's, not the first console's */
		else
			end_console(m);
		return HULL_OK;
	}
	pthread_mutex_lock(&m->lock);
	if (!m->done && m->pid > 0)
		kill(m->pid, signum);
	pthread_mutex_unlock(&m->lock);
	return HULL_OK;
}

/* `hull stop --power-cut` (project.md section 3.15): the PC's emulator
 * killed, its guest told nothing -- as pulling its plug. */
static hull_status pc_power_cut(hull_core *core, hull_machine *m, hull_error *error)
{
	(void)core;
	(void)error;
	pthread_mutex_lock(&m->lock);
	if (!m->done && m->pid > 0)
		kill(m->pid, SIGKILL);
	pthread_mutex_unlock(&m->lock);
	return HULL_OK;
}

/* One line of QMP's answer read into `why`: 1 for a return, 0 for an error
 * whose words are in `why`, -1 for no answer within the time. Events and the
 * greeting pass by, an answer being the only line opening with these. */
static int monitor_answer_for(hull_machine *m, char *why, size_t cap, long left, char *said,
                              size_t said_cap);

static int monitor_answer(hull_machine *m, char *why, size_t cap)
{
	return monitor_answer_for(m, why, cap, 5000, NULL, 0u);
}

/* The same, waiting `left` ms, and a return's value, where it is a string
 * -- what a human-monitor-command printed -- into `said`. */
static int monitor_answer_for(hull_machine *m, char *why, size_t cap, long left, char *said,
                              size_t said_cap)
{
	char   line[12288];      /* a board's screen, a digit a pixel, the longest */
	size_t have = 0u;

	while (left > 0) {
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
		n = read(m->monitor, line + have, sizeof line - 1u - have);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		have += (size_t)n;
		line[have] = '\0';
		while ((end = strchr(line, '\n')) != NULL) {
			const char *desc;

			*end = '\0';
			if (strncmp(line, "{\"return\"", 9u) == 0) {
				const char *text = strstr(line, "\"return\": \"");

				if (said != NULL && text == NULL && strspn(line + 11, "-0123456789") > 0u)
					snprintf(said, said_cap, "%.*s", (int)strspn(line + 11, "-0123456789"), line + 11);
				else if (said != NULL && said_cap > 0u)
					snprintf(said, said_cap, "%.*s",
					         text != NULL ? (int)strcspn(text + 11, "\"\\") : 0,
					         text != NULL ? text + 11 : "");
				return 1;
			}
			if (strncmp(line, "{\"error\"", 8u) == 0) {
				desc = strstr(line, "\"desc\": \"");
				snprintf(why, cap, "%.*s", desc != NULL ? (int)strcspn(desc + 9, "\"") : 0,
				         desc != NULL ? desc + 9 : "");
				return 0;
			}
			have -= (size_t)(end + 1 - line);
			memmove(line, end + 1, have + 1u);
		}
		if (have == sizeof line - 1u)
			have = 0u;   /* a line longer than any answer: an event's */
	}
	snprintf(why, cap, "qemu's monitor did not answer");
	return -1;
}

/* A command said to QMP: NULL, or why it failed. */
static const char *monitor_say(hull_machine *m, const char *command, char *why, size_t cap)
{
	static const char capabilities[] = "{\"execute\":\"qmp_capabilities\"}\n";

	if (!m->monitor_ready) {
		if (send(m->monitor, capabilities, sizeof capabilities - 1u, MSG_NOSIGNAL) < 0 ||
		    monitor_answer(m, why, cap) != 1)
			return "qemu's monitor did not answer";
		m->monitor_ready = 1;
	}
	if (send(m->monitor, command, strlen(command), MSG_NOSIGNAL) < 0)
		return "the machine is not running";
	return monitor_answer(m, why, cap) == 1 ? NULL : why;
}

/* What HMP's `command` printed, into `said`: 1, or 0 with nothing said. */
static int hmp(hull_machine *m, const char *command, char *said, size_t cap)
{
	char        text[4800];
	const char *wrong;

	snprintf(text, sizeof text, "{\"execute\":\"human-monitor-command\",\"arguments\":"
	         "{\"command-line\":\"%s\"}}\n", command);
	said[0] = '\0';
	pthread_mutex_lock(&m->monitor_lock);
	wrong = monitor_say(m, "{\"execute\":\"query-status\"}\n", m->monitor_why,
	                    sizeof m->monitor_why);
	if (wrong == NULL &&
	    (send(m->monitor, text, strlen(text), MSG_NOSIGNAL) < 0 ||
	     monitor_answer_for(m, m->monitor_why, sizeof m->monitor_why, 5000L, said, cap) != 1))
		wrong = m->monitor_why;
	pthread_mutex_unlock(&m->monitor_lock);
	return wrong == NULL;
}

/* A QMP command, the monitor's lock held for it: NULL, or why not. */
static const char *qmp(hull_machine *m, const char *command)
{
	const char *wrong;

	pthread_mutex_lock(&m->monitor_lock);
	wrong = monitor_say(m, command, m->monitor_why, sizeof m->monitor_why);
	pthread_mutex_unlock(&m->monitor_lock);
	return wrong;
}

/* qemu's word for the machine, HMP's `info status`: "running", "paused
 * (shutdown)" for a guest powered off under -no-shutdown, "paused
 * (suspended)" for one asleep in S3. */
static int pc_status(hull_machine *m, const char *word)
{
	char said[200];

	return hmp(m, "info status", said, sizeof said) && strstr(said, word) != NULL;
}

/* A CMOS register of the guest's clock, by the monitor's port I/O. */
static int cmos(void *context, unsigned reg)
{
	hull_machine *m = context;
	char          command[40];
	char          said[200];
	const char   *value;
	unsigned int  byte;

	snprintf(command, sizeof command, "o/b 0x70 0x%02x", reg);
	if (!hmp(m, command, said, sizeof said) || !hmp(m, "i/b 0x71", said, sizeof said) ||
	    (value = strstr(said, "= 0x")) == NULL || sscanf(value + 4, "%x", &byte) != 1)
		return -1;
	return (int)(byte & 0xffu);
}

/* A machine off powered on, by power_watch: 1, or 0 for one not off. */
static int power_on(hull_machine *m)
{
	int off;

	pthread_mutex_lock(&m->lock);
	off = m->off && !m->stopping;
	if (off) {
		m->power_on = 1;
		pthread_cond_broadcast(&m->power_changed);
	}
	pthread_mutex_unlock(&m->lock);
	return off;
}

/*
 * (wake ...), on the reader's thread: where the guest has powered off and
 * qemu stopped in its shutdown state, the machine is `off` until a wake --
 * `hull wake`, a magic packet for its NIC on a segment, its clock's alarm
 * -- which resets it, as its power button would, its disks as the guest
 * left them; a stop meanwhile quits qemu, its end then the machine's.
 */
static void power_watch(hull_machine *m)
{
	time_t now = time(NULL);
	int    stopping;
	int    powered;
	char   said[600];

	if (now == m->looked)
		return;
	m->looked = now;
	if (!pc_status(m, "shutdown"))
		return;
	pthread_mutex_lock(&m->lock);
	stopping = m->stopping;
	pthread_mutex_unlock(&m->lock);
	if (stopping) {
		qmp(m, "{\"execute\":\"quit\"}\n");
		return;
	}
	{
		long ahead = m->wake_rtc ? hull_access_rtc_alarm(cmos, m) : 0;

		m->alarm = ahead > 0 ? now + ahead : 0;
		if (m->alarm != 0)
			snprintf(said, sizeof said, "the machine is off; its clock wakes it in %ld s", ahead);
		else
			snprintf(said, sizeof said, "the machine is off, until a wake");
	}
	pthread_mutex_lock(&m->lock);
	m->off = 1;
	m->power_on = 0;
	pthread_mutex_unlock(&m->lock);
	host->on_state(m->core, m, "off");
	host->log(m->core, 6, said);
	pthread_mutex_lock(&m->lock);
	while (!m->power_on && !m->stopping && !(m->alarm != 0 && time(NULL) >= m->alarm)) {
		struct timespec until;

		clock_gettime(CLOCK_REALTIME, &until);
		until.tv_sec += 1;
		pthread_cond_timedwait(&m->power_changed, &m->lock, &until);
	}
	powered = !m->stopping;
	m->off = 0;
	pthread_mutex_unlock(&m->lock);
	if (!powered) {
		qmp(m, "{\"execute\":\"quit\"}\n");
		return;
	}
	/* The reset is a request qemu's loop takes up: cont once it has. */
	if (qmp(m, "{\"execute\":\"system_reset\"}\n") == NULL) {
		for (int tries = 0; tries < 50; tries++) {
			struct timespec pause = { 0, 100000000L };

			if (pc_status(m, "running") || qmp(m, "{\"execute\":\"cont\"}\n") == NULL) {
				host->on_state(m->core, m, "running");
				return;
			}
			nanosleep(&pause, NULL);
		}
	}
	snprintf(said, sizeof said, "a machine woke, and qemu would not reset and run it: %s",
	         m->monitor_why);
	host->log(m->core, 3, said);
	qmp(m, "{\"execute\":\"quit\"}\n");
}

/* `hull wake ID`: a PC that is off powered on; one whose guest is asleep
 * in S3 woken, as a key pressed wakes it. */
static hull_status pc_wake(hull_core *core, hull_machine *m, hull_error *error)
{
	(void)core;
	if (m->box || board_named(m->machine_type) != NULL)
		return fail(error, HULL_ERR_UNSUPPORTED, "this machine has no power to wake it by");
	if ((m->wake_lan || m->wake_rtc) && power_on(m))
		return HULL_OK;
	if (!pc_status(m, "suspended"))
		return fail(error, HULL_ERR_RUNTIME, m->wake_lan || m->wake_rtc ?
		            "the machine is neither off nor asleep" : "the machine's guest is not asleep");
	if (qmp(m, "{\"execute\":\"system_wakeup\"}\n") != NULL)
		return fail(error, HULL_ERR_RUNTIME, m->monitor_why);
	return HULL_OK;
}

/* (wake lan): a magic packet for one of its segment NICs powers on a PC
 * that is off, and wakes one asleep, as a NIC armed for it does. */
static void pc_magic(hull_core *core, hull_machine *m, const unsigned char mac[6])
{
	(void)core;
	if (!m->wake_lan)
		return;
	for (unsigned i = 0u; i < m->segment_count; i++) {
		unsigned char mine[6];

		hull_access_segment_mac(m->address, m->segment[i], i, mine);
		if (memcmp(mine, mac, 6u) != 0)
			continue;
		if (power_on(m))
			host->log(m->core, 6, "a machine that was off woke by a magic packet");
		else if (pc_status(m, "suspended") && qmp(m, "{\"execute\":\"system_wakeup\"}\n") == NULL)
			host->log(m->core, 6, "a machine asleep woke by a magic packet");
		return;
	}
}

/* The medium of a removable drive changed, or with no `path` taken out: the
 * swap a floppy set or a second CD asks for. `drive` is its type, then its
 * number from the second on, `floppy`, `floppy2`, `cdrom`. Lasts as long as
 * the machine: what boots next is what the file says. Under (mutable overlay)
 * a floppy goes in write-protected, qemu's snapshot being taken only as it
 * starts, so what overlay promises, the file unchanged, holds. */
/* A command said to a running machine's QMP: HULL_OK, or why not, qemu's
 * own words kept in the machine for the core to read after. */
static hull_status ask_monitor(hull_machine *m, const char *command, hull_error *error)
{
	const char *wrong;

	pthread_mutex_lock(&m->lock);
	if (m->done || m->monitor < 0 || m->paused) {
		int gone = m->done;
		int paused = m->paused;

		pthread_mutex_unlock(&m->lock);
		return gone ? fail(error, HULL_ERR_GONE, "the machine is not running") :
		       fail(error, HULL_ERR_BUSY, paused ? "the machine is paused" :
		            "the machine's media are still being made");
	}
	pthread_mutex_unlock(&m->lock);
	pthread_mutex_lock(&m->monitor_lock);
	wrong = monitor_say(m, command, m->monitor_why, sizeof m->monitor_why);
	pthread_mutex_unlock(&m->monitor_lock);
	return wrong != NULL ? fail(error, HULL_ERR_RUNTIME, wrong) : HULL_OK;
}

static hull_status change_medium(hull_machine *m, const char *drive, const char *path,
                                 hull_error *error)
{
	char        command[8192];
	char        escaped[4200];
	char        id[16];
	int         cdrom = strncmp(drive, "cdrom", 5u) == 0;
	const char *rest = drive + (cdrom ? 5 : 6);
	unsigned    wanted = 1u;
	unsigned    seen = 0u;
	size_t      at = 0u;
	medium      probe = { .path = (char *)path };

	if (!cdrom && strncmp(drive, "floppy", 6u) != 0)
		return fail(error, HULL_ERR_RUNTIME, "a drive whose medium changes is a floppy or a cdrom");
	if (*rest != '\0' && (rest[0] < '2' || rest[0] > '9' || rest[1] != '\0'))
		return fail(error, HULL_ERR_RUNTIME, "a drive is `floppy` or `cdrom`, then 2 and on for "
		            "the next of that type");
	if (*rest != '\0')
		wanted = (unsigned)(rest[0] - '0');
	for (unsigned i = 0u; i < m->media_count; i++)
		seen += m->media[i].type == (cdrom ? 'c' : 'f');
	if (wanted > seen)
		return fail(error, HULL_ERR_RUNTIME, "this machine has no such drive: a medium of that "
		            "type in (media ...) is what gives it one");
	snprintf(id, sizeof id, "%s%u", cdrom ? "cdrom" : "floppy", wanted - 1u);
	if (path == NULL) {
		snprintf(command, sizeof command, "{\"execute\":\"eject\",\"arguments\":"
		         "{\"device\":\"%s\",\"force\":true}}\n", id);
	} else {
		if (path[0] != '/')
			return fail(error, HULL_ERR_RUNTIME, "a medium's path is absolute by here");
		for (const char *c = path; *c != '\0'; c++) {
			if (at + 3u > sizeof escaped)
				return fail(error, HULL_ERR_RUNTIME, "the medium's path is too long");
			if ((unsigned char)*c < 0x20u)
				return fail(error, HULL_ERR_RUNTIME, "the medium's path holds a control character");
			if (*c == '"' || *c == '\\')
				escaped[at++] = '\\';
			escaped[at++] = *c;
		}
		escaped[at] = '\0';
		read_format(&probe);
		snprintf(command, sizeof command, "{\"execute\":\"blockdev-change-medium\",\"arguments\":"
		         "{\"device\":\"%s\",\"filename\":\"%s\",\"format\":\"%s\","
		         "\"read-only-mode\":\"%s\",\"force\":true}}\n", id, escaped, probe.format,
		         cdrom || !m->direct ? "read-only" : "read-write");
	}
	return ask_monitor(m, command, error);
}

/* `hull key ID KEY...`: each word a chord of qemu's key names joined by
 * `-`, `ctrl-alt-delete`, pressed together and let go, in order, as by a
 * person at the machine's keyboard -- what a legacy installer with no
 * serial console is driven by. `hull type` is this with its text spelled
 * as keys by the CLI. */
static hull_status press(hull_machine *m, const char *keys, hull_error *error)
{
	char        command[1024];
	const char *word = keys;

	while (*word != '\0') {
		size_t   length = strcspn(word, " ");
		size_t   at;
		unsigned count = 0u;
		hull_status said;

		if (length == 0u) {
			word++;
			continue;
		}
		at = (size_t)snprintf(command, sizeof command,
		                      "{\"execute\":\"send-key\",\"arguments\":{\"keys\":[");
		for (size_t i = 0u; i < length; ) {
			size_t name = strcspn(word + i, "- ");

			if (name == 0u || name > 32u || count == 8u)
				return fail(error, HULL_ERR_RUNTIME, "a key is a name of qemu's, `ret` or `a`, "
				            "a chord of up to eight joined by -, `ctrl-alt-delete`");
			for (size_t c = 0u; c < name; c++)
				if (!((word[i + c] >= 'a' && word[i + c] <= 'z') ||
				      (word[i + c] >= '0' && word[i + c] <= '9') || word[i + c] == '_'))
					return fail(error, HULL_ERR_RUNTIME, "a key's name is lower case letters, "
					            "digits and _, as qemu's are: `ret`, `spc`, `shift`, `f1`");
			at += (size_t)snprintf(command + at, sizeof command - at,
			                       "%s{\"type\":\"qcode\",\"data\":\"%.*s\"}",
			                       count > 0u ? "," : "", (int)name, word + i);
			count++;
			i += name + (word[i + name] == '-');
		}
		snprintf(command + at, sizeof command - at, "]}}\n");
		if ((said = ask_monitor(m, command, error)) != HULL_OK)
			return said;
		word += length;
	}
	return HULL_OK;
}

/* `hull screenshot ID FILE`: the machine's screen as qemu draws it, a PNG
 * written by qemu at `path`, absolute -- what a test compares or a person
 * reads with no VNC client open. */
static hull_status screenshot(hull_machine *m, const char *path, hull_error *error)
{
	char   command[4400];
	char   escaped[4200];
	size_t at = 0u;

	if (path == NULL || path[0] != '/')
		return fail(error, HULL_ERR_RUNTIME, "a screenshot's path is absolute by here");
	for (const char *c = path; *c != '\0'; c++) {
		if (at + 3u > sizeof escaped)
			return fail(error, HULL_ERR_RUNTIME, "the screenshot's path is too long");
		if ((unsigned char)*c < 0x20u)
			return fail(error, HULL_ERR_RUNTIME, "the screenshot's path holds a control character");
		if (*c == '"' || *c == '\\')
			escaped[at++] = '\\';
		escaped[at++] = *c;
	}
	escaped[at] = '\0';
	if (m->panel.kind[0] != '\0') {
		snprintf(command, sizeof command, "{\"execute\":\"qom-set\",\"arguments\":{\"path\":"
		         "\"/machine/peripheral/panel\",\"property\":\"picture\",\"value\":\"%s\"}}\n", escaped);
		return ask_monitor(m, command, error);
	}
	if (board_named(m->machine_type) != NULL)
		return fail(error, HULL_ERR_UNSUPPORTED, "this board has no display on its SPI: (tuning (pc (spi (device (type "
		            "st7789) ...)))) gives an ESP32, C3, C6 or S3 one; `i2c NAME` shows an SSD1306's");
	snprintf(command, sizeof command, "{\"execute\":\"screendump\",\"arguments\":"
	         "{\"filename\":\"%s\",\"format\":\"png\"}}\n", escaped);
	return ask_monitor(m, command, error);
}

/* virtualbox-pc's keyboard and screen: VBoxManage's, in the outer vm,
 * reached as its host process reaches it -- `hull exec share` against that
 * vm's own runtime directory -- running `script`, sh, with $m the
 * VBoxManage command for this machine. A process and a second or so,
 * nested; the core waits for it as for qemu's monitor, two minutes at
 * most, and VirtualBox's own last words are the failure's. */
static hull_status ask_vbox(hull_machine *m, const char *script, hull_error *error)
{
	extern char **environ;
	static const char prefix[] = "HOME=/root VBOX_USER_HOME=/share/vbox; export HOME "
	                             "VBOX_USER_HOME; m='/usr/lib/virtualbox/VBoxManage controlvm "
	                             "hull'; ";
	char        self[PATH_MAX];
	char        dir[4096];
	char        runtime[4400];
	char        said[4096];
	char        variable[4500];
	const char *parent = getenv("XDG_RUNTIME_DIR");
	ssize_t     length = readlink("/proc/self/exe", self, sizeof self - 1u);
	size_t      got = 0u;
	size_t      count = 0u;
	char      **env;
	char       *whole;
	pid_t       child;
	int         ends[2];
	int         status = 0;
	long        left = 120000L;

	pthread_mutex_lock(&m->lock);
	if (m->done || m->paused || m->vbox_child <= 0) {
		int gone = m->done;
		int paused = m->paused;

		pthread_mutex_unlock(&m->lock);
		return gone ? fail(error, HULL_ERR_GONE, "the machine is not running") :
		       fail(error, HULL_ERR_BUSY, paused ? "the machine is paused" :
		            "the machine is still starting");
	}
	pthread_mutex_unlock(&m->lock);
	if (length <= 0 || hull_vbox_dir(dir, sizeof dir) != 0)
		return fail(error, HULL_ERR_INTERNAL, "this process's own paths cannot be found");
	self[length] = '\0';
	/* Where the host process made it: beside the core's own runtime
	 * directory, or in its work where that one is too deep. */
	if (parent != NULL && parent[0] == '/' &&
	    snprintf(runtime, sizeof runtime, "%s/vbox-pc-%ld", parent, (long)m->vbox_child) <
	    (int)sizeof runtime && access(runtime, F_OK) == 0)
		;
	else
		snprintf(runtime, sizeof runtime, "%s-run/pc-%ld/run", dir, (long)m->vbox_child);
	snprintf(variable, sizeof variable, "XDG_RUNTIME_DIR=%s", runtime);
	while (environ[count] != NULL)
		count++;
	if ((env = calloc(count + 2u, sizeof *env)) == NULL ||
	    (whole = malloc(sizeof prefix + strlen(script))) == NULL) {
		free(env);
		return fail(error, HULL_ERR_INTERNAL, "out of memory");
	}
	count = 0u;
	for (char **e = environ; *e != NULL; e++)
		if (strncmp(*e, "XDG_RUNTIME_DIR=", 16u) != 0)
			env[count++] = *e;
	env[count] = variable;
	memcpy(whole, prefix, sizeof prefix - 1u);
	memcpy(whole + sizeof prefix - 1u, script, strlen(script) + 1u);
	pthread_mutex_lock(&m->monitor_lock);
	if (pipe2(ends, O_CLOEXEC) != 0 || (child = fork()) < 0) {
		pthread_mutex_unlock(&m->monitor_lock);
		free(env);
		free(whole);
		return fail(error, HULL_ERR_INTERNAL, "VirtualBox could not be asked");
	}
	if (child == 0) {
		const char *argv[] = { self, "exec", "share", "--", "/bin/sh", "-c", whole, NULL };
		int         null = open("/dev/null", O_RDONLY | O_CLOEXEC);

		if (null < 0 || dup2(null, 0) < 0 || dup2(ends[1], 1) < 0 || dup2(ends[1], 2) < 0 ||
		    prctl(PR_SET_PDEATHSIG, SIGKILL, 0L, 0L, 0L) != 0)
			_exit(126);
		execve(self, (char *const *)argv, env);
		_exit(127);
	}
	close(ends[1]);
	free(env);
	free(whole);
	/* All it says, the last of it kept, until it closes or the time is
	 * up. */
	while (left > 0) {
		struct pollfd   wait = { ends[0], POLLIN, 0 };
		struct timespec before;
		struct timespec after;
		ssize_t         n;
		int             ready;

		clock_gettime(CLOCK_MONOTONIC, &before);
		ready = poll(&wait, 1u, (int)left);
		clock_gettime(CLOCK_MONOTONIC, &after);
		left -= (after.tv_sec - before.tv_sec) * 1000L + (after.tv_nsec - before.tv_nsec) / 1000000L;
		if (ready < 0 && errno == EINTR)
			continue;
		if (ready <= 0)
			break;
		if (got == sizeof said - 1u) {
			memmove(said, said + sizeof said / 2u, sizeof said / 2u - 1u);
			got = sizeof said / 2u - 1u;
		}
		n = read(ends[0], said + got, sizeof said - 1u - got);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			left = 1;
			break;
		}
		got += (size_t)n;
	}
	close(ends[0]);
	if (left <= 0)
		kill(child, SIGKILL);
	while (waitpid(child, &status, 0) < 0 && errno == EINTR)
		;
	pthread_mutex_unlock(&m->monitor_lock);
	said[got] = '\0';
	if (left <= 0)
		return fail(error, HULL_ERR_RUNTIME, "VirtualBox did not answer in two minutes");
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		char *line;
		char *last = NULL;

		/* VirtualBox's own last line, `VBoxManage: error: ...`. */
		for (line = strtok(said, "\n"); line != NULL; line = strtok(NULL, "\n"))
			if (strspn(line, " \t\r") != strlen(line))
				last = line;
		snprintf(m->monitor_why, sizeof m->monitor_why, "%s",
		         last != NULL ? last : "VirtualBox could not do it");
		return fail(error, HULL_ERR_RUNTIME, m->monitor_why);
	}
	return HULL_OK;
}

/* qemu's key names, as `hull key` and `hull type` give them, as the PC
 * keyboard's scan codes of set 1, which VirtualBox takes: 0xe000 the
 * extended's prefix. */
static const struct {
	const char    *name;
	unsigned short code;
} vbox_keys[] = {
	{ "esc", 0x01 }, { "1", 0x02 }, { "2", 0x03 }, { "3", 0x04 }, { "4", 0x05 },
	{ "5", 0x06 }, { "6", 0x07 }, { "7", 0x08 }, { "8", 0x09 }, { "9", 0x0a }, { "0", 0x0b },
	{ "minus", 0x0c }, { "equal", 0x0d }, { "backspace", 0x0e }, { "tab", 0x0f },
	{ "q", 0x10 }, { "w", 0x11 }, { "e", 0x12 }, { "r", 0x13 }, { "t", 0x14 }, { "y", 0x15 },
	{ "u", 0x16 }, { "i", 0x17 }, { "o", 0x18 }, { "p", 0x19 }, { "bracket_left", 0x1a },
	{ "bracket_right", 0x1b }, { "ret", 0x1c }, { "ctrl", 0x1d }, { "a", 0x1e }, { "s", 0x1f },
	{ "d", 0x20 }, { "f", 0x21 }, { "g", 0x22 }, { "h", 0x23 }, { "j", 0x24 }, { "k", 0x25 },
	{ "l", 0x26 }, { "semicolon", 0x27 }, { "apostrophe", 0x28 }, { "grave_accent", 0x29 },
	{ "shift", 0x2a }, { "backslash", 0x2b }, { "z", 0x2c }, { "x", 0x2d }, { "c", 0x2e },
	{ "v", 0x2f }, { "b", 0x30 }, { "n", 0x31 }, { "m", 0x32 }, { "comma", 0x33 },
	{ "dot", 0x34 }, { "slash", 0x35 }, { "shift_r", 0x36 }, { "kp_multiply", 0x37 },
	{ "alt", 0x38 }, { "spc", 0x39 }, { "caps_lock", 0x3a }, { "f1", 0x3b }, { "f2", 0x3c },
	{ "f3", 0x3d }, { "f4", 0x3e }, { "f5", 0x3f }, { "f6", 0x40 }, { "f7", 0x41 },
	{ "f8", 0x42 }, { "f9", 0x43 }, { "f10", 0x44 }, { "num_lock", 0x45 },
	{ "scroll_lock", 0x46 }, { "kp_7", 0x47 }, { "kp_8", 0x48 }, { "kp_9", 0x49 },
	{ "kp_subtract", 0x4a }, { "kp_4", 0x4b }, { "kp_5", 0x4c }, { "kp_6", 0x4d },
	{ "kp_add", 0x4e }, { "kp_1", 0x4f }, { "kp_2", 0x50 }, { "kp_3", 0x51 }, { "kp_0", 0x52 },
	{ "kp_decimal", 0x53 }, { "sysrq", 0x54 }, { "less", 0x56 }, { "f11", 0x57 },
	{ "f12", 0x58 }, { "kp_enter", 0xe01c }, { "ctrl_r", 0xe01d }, { "kp_divide", 0xe035 },
	{ "print", 0xe037 }, { "alt_r", 0xe038 }, { "home", 0xe047 }, { "up", 0xe048 },
	{ "pgup", 0xe049 }, { "left", 0xe04b }, { "right", 0xe04d }, { "end", 0xe04f },
	{ "down", 0xe050 }, { "pgdn", 0xe051 }, { "insert", 0xe052 }, { "delete", 0xe053 },
	{ "meta_l", 0xe05b }, { "meta_r", 0xe05c }, { "menu", 0xe05d }, { "power", 0xe05e },
	{ "sleep", 0xe05f }, { "wake", 0xe063 },
};

/* `hull key` on virtualbox-pc: each chord's keys pressed in order and let
 * go in reverse, as qemu's send-key does, a few chords to each of
 * VirtualBox's calls so that its keyboard's queue is not overrun. */
static hull_status press_vbox(hull_machine *m, const char *keys, hull_error *error)
{
	size_t      cap = strlen(keys) * 16u + 64u;
	char       *script = malloc(cap);
	size_t      at = 0u;
	size_t      batch = 0u;
	const char *word = keys;
	hull_status said;

	if (script == NULL)
		return fail(error, HULL_ERR_INTERNAL, "out of memory");
	while (*word != '\0') {
		size_t         length = strcspn(word, " ");
		unsigned short chord[8];
		unsigned       count = 0u;

		if (length == 0u) {
			word++;
			continue;
		}
		for (size_t i = 0u; i < length; ) {
			size_t   name = strcspn(word + i, "- ");
			unsigned k;

			if (name == 0u || name > 32u || count == 8u) {
				free(script);
				return fail(error, HULL_ERR_RUNTIME, "a key is a name of qemu's, `ret` or `a`, "
				            "a chord of up to eight joined by -, `ctrl-alt-delete`");
			}
			for (k = 0u; k < sizeof vbox_keys / sizeof vbox_keys[0]; k++)
				if (strlen(vbox_keys[k].name) == name &&
				    memcmp(vbox_keys[k].name, word + i, name) == 0)
					break;
			if (k == sizeof vbox_keys / sizeof vbox_keys[0]) {
				snprintf(m->monitor_why, sizeof m->monitor_why, "no key is named `%.*s`: a key "
				         "is a name of qemu's, `ret`, `spc`, `shift`, `f1`", (int)name, word + i);
				free(script);
				return fail(error, HULL_ERR_RUNTIME, m->monitor_why);
			}
			chord[count++] = vbox_keys[k].code;
			i += name + (word[i + name] == '-');
		}
		if (batch == 0u)
			at += (size_t)snprintf(script + at, cap - at, "%s$m keyboardputscancode",
			                       at > 0u ? " && " : "");
		for (unsigned i = 0u; i < 2u * count; i++) {
			unsigned short code = i < count ? chord[i] : chord[2u * count - 1u - i];
			unsigned       up = i < count ? 0u : 0x80u;

			if (code & 0xe000u)
				at += (size_t)snprintf(script + at, cap - at, " e0");
			at += (size_t)snprintf(script + at, cap - at, " %02x", (code & 0xffu) | up);
		}
		batch += count;
		if (batch >= 8u)
			batch = 0u;
		word += length;
	}
	said = at == 0u ? HULL_OK : ask_vbox(m, script, error);
	free(script);
	return said;
}

/* `hull screenshot` on virtualbox-pc: VirtualBox's PNG, written into the
 * share and copied to `path`. */
static hull_status screenshot_vbox(hull_machine *m, const char *path, hull_error *error)
{
	static unsigned taken;
	char            dir[4096];
	char            script[256];
	char            made[4500];
	unsigned        n = __atomic_add_fetch(&taken, 1u, __ATOMIC_RELAXED);
	hull_status     said;

	if (path == NULL || path[0] != '/')
		return fail(error, HULL_ERR_RUNTIME, "a screenshot's path is absolute by here");
	if (hull_vbox_dir(dir, sizeof dir) != 0)
		return fail(error, HULL_ERR_INTERNAL, "this process's own paths cannot be found");
	snprintf(script, sizeof script, "$m screenshotpng /share/screen-%u.png", n);
	snprintf(made, sizeof made, "%s-run/pc-%ld/share/screen-%u.png", dir, (long)m->vbox_child, n);
	if ((said = ask_vbox(m, script, error)) != HULL_OK)
		return said;
	if (copy_file(made, path) != 0) {
		unlink(made);
		return fail(error, HULL_ERR_RUNTIME, "the screenshot could not be written");
	}
	unlink(made);
	return HULL_OK;
}

/* The console's thread: the pipe, to its end, then the stream's end. */
static void *deliver_console(void *arg)
{
	hull_stream *st = arg;
	uint8_t      buffer[4096];
	ssize_t      n;

	while ((n = read(st->from, buffer, sizeof buffer)) > 0 || (n < 0 && errno == EINTR))
		if (n > 0)
			host->on_data(st->core, st, 1, buffer, (size_t)n);
	host->on_exit(st->core, st->machine, st, 0, 0);
	return NULL;
}

/* `console 2`'s thread: the board's second UART to the stream, until the
 * machine ends it or the stream's close says so on `from`; the socket is
 * the machine's and stays open for the next console. */
static void *deliver_second(void *arg)
{
	hull_stream  *st = arg;
	hull_machine *m = st->machine;
	uint8_t       buffer[4096];
	uint8_t      *said;
	size_t        length;

	/* What was said before it came. */
	pthread_mutex_lock(&m->lock);
	said             = m->second_said;
	length           = m->second_length;
	m->second_said   = NULL;
	m->second_length = 0u;
	pthread_mutex_unlock(&m->lock);
	if (length > 0u)
		host->on_data(st->core, st, 1, said, length);
	free(said);
	for (;;) {
		struct pollfd fds[2] = { { m->serial2, POLLIN, 0 }, { st->from, POLLIN, 0 } };
		ssize_t       n;

		if (poll(fds, 2u, -1) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (fds[1].revents != 0)
			break;
		if (fds[0].revents == 0)
			continue;
		n = read(m->serial2, buffer, sizeof buffer);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		host->on_data(st->core, st, 1, buffer, (size_t)n);
	}
	host->on_exit(st->core, st->machine, st, 0, 0);
	return NULL;
}

/* `hull exec ID -- console 2`: a stream joined to a board's second UART,
 * one at a time, the same terminal and no more as the first's. */
static hull_status join_second(hull_core *core, hull_machine *m, hull_stream **out,
                               hull_error *error)
{
	hull_stream *st;
	int          ends[2];

	if (!has_second_uart(m))
		return fail(error, HULL_ERR_UNSUPPORTED, "only a board on qemu has a second serial "
		            "port, `console 2`: this machine has its first alone");
	if ((st = calloc(1u, sizeof *st)) == NULL)
		return fail(error, HULL_ERR_INTERNAL, "out of memory");
	if (pipe2(ends, O_CLOEXEC) != 0) {
		free(st);
		return fail(error, HULL_ERR_RUNTIME, "a pipe for the console could not be made");
	}
	st->machine = m;
	st->core    = core;
	st->from    = ends[0];
	st->to      = ends[1];
	st->socket  = -1;
	st->second  = 1;
	pthread_mutex_lock(&m->lock);
	/* Its socket is made before qemu starts and is read once the input is
	 * set, under this lock, as the first port's is. */
	if (m->done || m->console2 != NULL || m->input < 0) {
		int gone = m->done;
		int early = m->input < 0;

		pthread_mutex_unlock(&m->lock);
		close(ends[0]);
		close(ends[1]);
		free(st);
		return gone ? fail(error, HULL_ERR_GONE, "the machine is not running") :
		       fail(error, HULL_ERR_BUSY, early ? "the machine is still starting" :
		            "the second serial port has a console joined to it already");
	}
	m->console2 = st;
	pthread_mutex_unlock(&m->lock);
	if (pthread_create(&st->thread, NULL, deliver_second, st) != 0) {
		pthread_mutex_lock(&m->lock);
		m->console2 = NULL;
		pthread_mutex_unlock(&m->lock);
		close(ends[0]);
		close(ends[1]);
		free(st);
		return fail(error, HULL_ERR_INTERNAL, "the console's thread could not start");
	}
	*out = st;
	return HULL_OK;
}

static void *deliver_socket(void *arg);

/* A stream that says `text` and no more: a socket whose far end has gone, so
 * it ends at once, status 0, by a dial's own path. */
static hull_status said_stream(hull_core *core, hull_machine *m, const char *text, hull_stream **out,
                               hull_error *error)
{
	hull_stream *st = calloc(1u, sizeof *st);
	int          ends[2];

	if (st == NULL)
		return fail(error, HULL_ERR_INTERNAL, "out of memory");
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) != 0) {
		free(st);
		return fail(error, HULL_ERR_RUNTIME, "a socket for the answer could not be made");
	}
	/* Nobody reads yet: what is said is less than the socket holds, which
	 * for an ESP32's pulses it has to be told. */
	{
		int room = 512 * 1024;

		(void)setsockopt(ends[1], SOL_SOCKET, SO_SNDBUF, &room, sizeof room);
	}
	if (send(ends[1], text, strlen(text), MSG_NOSIGNAL) != (ssize_t)strlen(text)) {
		close(ends[0]);
		close(ends[1]);
		free(st);
		return fail(error, HULL_ERR_RUNTIME, "the answer could not be said");
	}
	close(ends[1]);
	st->machine = m;
	st->core    = core;
	st->from    = -1;
	st->to      = -1;
	st->socket  = ends[0];
	if (pthread_create(&st->thread, NULL, deliver_socket, st) != 0) {
		close(ends[0]);
		free(st);
		return fail(error, HULL_ERR_INTERNAL, "the answer's thread could not start");
	}
	*out = st;
	return HULL_OK;
}

static hull_status finished_stream(hull_core *core, hull_machine *m, hull_stream **out, hull_error *error)
{
	return said_stream(core, m, "", out, error);
}

/* A part's property, read by QMP as text into `said`, the part `name` of the
 * device `of`. 1 where it was. */
static int part_read(hull_machine *m, const char *of, const char *name, const char *property, char *said, size_t cap)
{
	char command[256];
	int  size = snprintf(command, sizeof command, "{\"execute\":\"qom-get\",\"arguments\":{\"path\":"
	                     "\"/machine/peripheral/%s/%s\",\"property\":\"%s\"}}\n", of, name, property);
	int  good;

	/* The monitor's capabilities negotiated first, where nothing has yet:
	 * a read before any other command was refused, and read as nothing. */
	pthread_mutex_lock(&m->monitor_lock);
	good = (m->monitor_ready ||
	        monitor_say(m, "{\"execute\":\"query-status\"}\n", m->monitor_why, sizeof m->monitor_why) == NULL) &&
	       send(m->monitor, command, (size_t)size, MSG_NOSIGNAL) == size &&
	       monitor_answer_for(m, m->monitor_why, sizeof m->monitor_why, 5000L, said, cap) == 1;
	pthread_mutex_unlock(&m->monitor_lock);
	return good;
}

static int i2c_read(hull_machine *m, const i2c_part *part, const char *property, char *said, size_t cap)
{
	return part_read(m, "parts", part->name, property, said, cap);
}

/* What a sensor measures, in the unit a person gives it and the one qemu's
 * part has it in. */
static const struct {
	char        letter;
	const char *name;
	const char *unit;
	double      times;
	double      least;
	double      most;
} measures[] = {
	{ 't', "temperature", "C",   1000.0, -55.0, 130.0 },
	{ 'h', "humidity",    "%",   1000.0, 0.0,   100.0 },
	{ 'p', "pressure",    "hPa", 100.0,  300.0, 1100.0 },
	{ 'a', "angle",       "deg", 1000.0, 0.0,   360.0 },
	{ 'r', "speed",       "rpm", 1000.0, -10000.0, 10000.0 },
	{ 'm', "magnet",      "%",   1000.0, 0.0,   1000.0 },
	{ '0', "coil0",       "Hz",  1000.0, 0.0,   40e6 },
	{ '1', "coil1",       "Hz",  1000.0, 0.0,   40e6 },
	{ '2', "coil2",       "Hz",  1000.0, 0.0,   40e6 },
	{ '3', "coil3",       "Hz",  1000.0, 0.0,   40e6 },
};

/* A display's picture, "WIDTH HEIGHT DIGITS" of qemu's part, as lines of half
 * blocks, two rows of pixels each. */
static void i2c_picture(const char *picture, char *said, size_t cap)
{
	static const char *const blocks[] = { " ", "\xe2\x96\x80", "\xe2\x96\x84", "\xe2\x96\x88" };
	unsigned                 width;
	unsigned                 height;
	int                      start;
	size_t                   at = 0u;

	if (sscanf(picture, "%u %u %n", &width, &height, &start) != 2 || width > 256u || height > 256u ||
	    strlen(picture + start) != (size_t)width * height)
		return;
	picture += start;
	for (unsigned y = 0u; y < height; y += 2u) {
		for (unsigned x = 0u; x < width && at < cap; x++) {
			unsigned both = (picture[y * width + x] == '1' ? 1u : 0u) +
			                (y + 1u < height && picture[(y + 1u) * width + x] == '1' ? 2u : 0u);

			at += (size_t)snprintf(said + at, cap - at, "%s", blocks[both]);
		}
		if (at < cap)
			at += (size_t)snprintf(said + at, cap - at, "\n");
	}
}

/* `onewire`: the thermometers, a line each; `onewire NAME`, what one is at;
 * `onewire NAME temperature C`, `on` or `off`, its line's wire pulled. */
static hull_status onewire_command(hull_machine *m, char *const *words, char *said, size_t cap, hull_error *error)
{
	const onewire_part *part = NULL;
	char                command[256];
	char                value[32];
	size_t              at = 0u;
	const char         *wrong;

	if (m->onewire_count == 0u)
		return fail(error, HULL_ERR_UNSUPPORTED, "this machine has nothing on a 1-Wire line: "
		            "(tuning (pc (onewire (device (type ds18b20) (pin 4))))) puts a thermometer on a board's");
	if (words[0] == NULL) {
		for (unsigned i = 0u; i < m->onewire_count && at < cap; i++)
			at += (size_t)snprintf(said + at, cap - at, "%s %s %s %s\n", m->onewire[i].name, m->onewire[i].type,
			                       m->onewire[i].pin, m->onewire[i].address);
		return HULL_OK;
	}
	for (unsigned i = 0u; i < m->onewire_count; i++)
		if (strcmp(m->onewire[i].name, words[0]) == 0)
			part = &m->onewire[i];
	if (part == NULL)
		return fail(error, HULL_ERR_RUNTIME, "no part of that name is on the board's 1-Wire lines: `onewire` lists them");
	if (words[1] == NULL) {
		if (!part_read(m, "onewire", part->name, "temperature", value, sizeof value))
			return fail(error, HULL_ERR_RUNTIME, "the thermometer could not be read");
		snprintf(said, cap, "temperature %.4f C\n", strtod(value, NULL) / 1000.0);
		return HULL_OK;
	}
	if (strcmp(words[1], "temperature") == 0 && words[2] != NULL && words[3] == NULL) {
		char        *end = NULL;
		const double degrees = strtod(words[2], &end);

		if (end == words[2] || *end != '\0' || !(degrees >= -55.0 && degrees <= 125.0))
			return fail(error, HULL_ERR_RUNTIME, "`onewire NAME temperature C`, -55 to 125");
		snprintf(command, sizeof command, "{\"execute\":\"qom-set\",\"arguments\":{\"path\":"
		         "\"/machine/peripheral/onewire/%s\",\"property\":\"temperature\",\"value\":%ld}}\n", part->name,
		         (long)(degrees * 1000.0 + (degrees < 0.0 ? -0.5 : 0.5)));
	} else if ((strcmp(words[1], "on") == 0 || strcmp(words[1], "off") == 0) && words[2] == NULL) {
		snprintf(command, sizeof command, "{\"execute\":\"qom-set\",\"arguments\":{\"path\":"
		         "\"/machine/peripheral/onewire/%s\",\"property\":\"plugged\",\"value\":%s}}\n", part->name,
		         words[1][1] == 'n' ? "true" : "false");
	} else {
		return fail(error, HULL_ERR_RUNTIME, "`onewire`, `onewire NAME`, `onewire NAME temperature C`, and `onewire NAME off` "
		            "or `on`, the part unplugged and put back");
	}
	return (wrong = qmp(m, command)) == NULL ? HULL_OK : fail(error, HULL_ERR_RUNTIME, wrong);
}

static int read_property(hull_machine *m, const char *path, const char *property, char *said, size_t cap);

/* `spi NAME` of the display: its glass as it is seen, whether its chip shows
 * anything, and its backlight, or how often an e-paper's was refreshed. What it shows is `hull screenshot`'s. */
static hull_status panel_command(hull_machine *m, char *said, size_t cap, hull_error *error)
{
	char        value[64];
	char        state[16];
	unsigned    width;
	unsigned    height;
	unsigned    light;
	unsigned    partial;
	const char *unheard;

	if (!read_property(m, "/machine/peripheral/panel", "shows", value, sizeof value) ||
	    sscanf(value, "%u %u %15s %u", &width, &height, state, &light) != 4)
		return fail(error, HULL_ERR_RUNTIME, "the display could not be read");
	unheard = strstr(value, " unheard") != NULL ? "unheard: the bus is on other pins than its clock and data\n" : "";
	if (strcmp(m->panel.kind, "ssd1680") == 0 &&
	    sscanf(value, "%*u %*u %*s %u %u", &light, &partial) == 2)
		snprintf(said, cap, "glass %u %u\ndisplay %s\nrefreshes %u full, %u partial\n%s", width, height, state,
		         light, partial, unheard);
	else
		snprintf(said, cap, "glass %u %u\ndisplay %s\nbacklight %u %%\n%s", width, height, state, light, unheard);
	return HULL_OK;
}

/* `spi NAME` of the SD card: its kind and size, how far its host has brought
 * it, and the blocks read, written and refused; `out` and `in`, pulled from
 * its socket and put back. */
static hull_status card_command(hull_machine *m, char *const *words, char *said, size_t cap, hull_error *error)
{
	char               value[120];
	char               kind[8];
	char               state[12];
	unsigned long long blocks;
	unsigned long long told[3];

	/* qemu's card on the SDMMC's pins tells nothing of itself. */
	if (m->card.spi == SDMMC) {
		if (words[1] != NULL)
			return fail(error, HULL_ERR_UNSUPPORTED, "an SD card on sdmmc stays in its socket: one on an SPI is pulled by "
			            "`spi NAME out`");
		snprintf(said, cap, "card %s %llu\n", m->card.size <= (uint64_t)2 << 30 ? "sdsc" : "sdhc",
		         (unsigned long long)(m->card.size / 512u));
		return HULL_OK;
	}
	if (words[1] != NULL) {
		char command[160];

		if ((strcmp(words[1], "out") != 0 && strcmp(words[1], "in") != 0) || words[2] != NULL)
			return fail(error, HULL_ERR_RUNTIME, "`spi NAME out` pulls an SD card from its socket, and `spi NAME in` "
			            "puts it back");
		snprintf(command, sizeof command, "{\"execute\":\"qom-set\",\"arguments\":{\"path\":"
		         "\"/machine/peripheral/card\",\"property\":\"present\",\"value\":%s}}\n",
		         strcmp(words[1], "in") == 0 ? "true" : "false");
		if (qmp(m, command) != NULL)
			return fail(error, HULL_ERR_RUNTIME, "the SD card could not be told");
		said[0] = '\0';
		return HULL_OK;
	}
	if (!read_property(m, "/machine/peripheral/card", "shows", value, sizeof value) ||
	    sscanf(value, "%7s %llu %11s %llu %llu %llu", kind, &blocks, state, &told[0], &told[1], &told[2]) != 6)
		return fail(error, HULL_ERR_RUNTIME, "the SD card could not be read");
	snprintf(said, cap, "card %s %llu\nstate %s\nblocks %llu read, %llu written, %llu refused\n", kind, blocks, state,
	         told[0], told[1], told[2]);
	return HULL_OK;
}

/* `i2c [BUS] 0xADDRESS w05010203 r4`: a transfer by a master outside the
 * chip, where the firmware answers as a device (hw/i2c/outside_master.c):
 * bytes written, in hex, or a count to read, a start again between the two.
 * The bytes read into `said`, in hex. */
static hull_status i2c_ask(hull_machine *m, char *const *words, char *said, size_t cap, hull_error *error)
{
	const board    *b = board_named(m->machine_type);
	const int       named = strncmp(words[0], "0x", 2u) != 0;
	const int       esp = esp_wifi_chip(b) && !is_esp8266(b);
	const char     *bus = named ? words[0] : is_arduino(b) || esp ? "i2c0" : "i2c1";
	const char     *path = esp ? "/machine" : chip_path(b);
	char *const    *asks = words + named + 1;
	char           *end = NULL;
	unsigned long   address = strtoul(words[named], &end, 16);
	struct timespec pause = { .tv_sec = 0, .tv_nsec = 2000000 };
	char            command[1400];
	const char     *wrong;
	size_t          at;
	int             well = *end == '\0' && address <= 0x7fu && asks[0] != NULL;

	if (!is_arduino(b) && !is_stm32_flash(b) && !esp)
		return fail(error, HULL_ERR_UNSUPPORTED, "`i2c 0xADDRESS ...` asks a firmware that answers as a device on an I2C "
		            "bus: an Arduino's, an STM32's, or an ESP32's, C3's, C6's or S3's");
	for (unsigned i = 0u; well && asks[i] != NULL; i++) {
		const size_t digits = strlen(asks[i] + 1);

		well = (asks[i][0] == 'w' && digits > 0u && digits % 2u == 0u && digits <= 512u &&
		        strspn(asks[i] + 1, "0123456789abcdefABCDEF") == digits) ||
		       (asks[i][0] == 'r' && digits > 0u && digits <= 3u && strspn(asks[i] + 1, "0123456789") == digits &&
		        strtoul(asks[i] + 1, NULL, 10) >= 1u && strtoul(asks[i] + 1, NULL, 10) <= 256u);
	}
	if (!well || strlen(bus) != 4u || strncmp(bus, "i2c", 3u) != 0)
		return fail(error, HULL_ERR_RUNTIME, "`i2c [BUS] 0xADDRESS w0501 r4`: the address the firmware answers at, 7 bits, "
		            "then bytes to write in hex, or how many to read, 256 at most, a start again between");
	at = (size_t)snprintf(command, sizeof command, "{\"execute\":\"qom-set\",\"arguments\":{\"path\":\"%s\","
	                      "\"property\":\"i2c-master\",\"value\":\"%s %02lx", path, bus, address);
	for (unsigned i = 0u; asks[i] != NULL && at < sizeof command; i++)
		at += (size_t)snprintf(command + at, sizeof command - at, " %s", asks[i]);
	if (at + 8u >= sizeof command)
		return fail(error, HULL_ERR_RUNTIME, "that is too much for one transfer");
	snprintf(command + at, sizeof command - at, "\"}}\n");
	if ((wrong = qmp(m, command)) != NULL)
		return fail(error, HULL_ERR_RUNTIME, strstr(wrong, "not found") != NULL ?
		            "a firmware is asked over I2C on hull's newer build of qemu alone: "
		            "`make esp-qemu-lora install-esp-qemu` in hull's source" : wrong);
	/* 100 kHz, in the guest's time: half a minute is one that stands still. */
	for (unsigned tries = 0u; tries < 2000u; tries++) {
		if (!read_property(m, path, "i2c-master", said, cap))
			return fail(error, HULL_ERR_RUNTIME, "qemu did not say how the transfer went");
		if (strncmp(said, "ok", 2u) == 0) {
			const size_t length = strlen(said + 2 + (said[2] == ' '));

			memmove(said, said + 2 + (said[2] == ' '), length + 1u);
			if (length > 0u)
				snprintf(said + length, cap - length, "\n");
			return HULL_OK;
		}
		if (strcmp(said, "busy") != 0)
			break;
		nanosleep(&pause, NULL);
		pause.tv_nsec = 15000000;
	}
	if (strcmp(said, "nack address") == 0)
		return fail(error, HULL_ERR_RUNTIME, "no device answers at that address: the firmware did not acknowledge it");
	if (strcmp(said, "held") == 0)
		return fail(error, HULL_ERR_RUNTIME, "the firmware held the clock low for a second");
	if (sscanf(said, "nack %lu", &address) == 1) {
		snprintf(m->monitor_why, sizeof m->monitor_why, "the firmware did not acknowledge byte %lu", address);
		return fail(error, HULL_ERR_RUNTIME, m->monitor_why);
	}
	return fail(error, HULL_ERR_RUNTIME, "the transfer did not end: does the board run?");
}

/* `i2c`: the parts, a line each; `i2c NAME`, what one is at, or shows;
 * `i2c NAME WHAT VALUE`, the world a sensor measures changed. */
static hull_status i2c_command(hull_machine *m, int spi, char *const *words, char *said, size_t cap,
                               hull_error *error)
{
	const i2c_part *part = NULL;
	size_t          at = 0u;
	unsigned        count = 0u;

	for (unsigned i = 0u; i < m->i2c_count; i++)
		count += m->i2c[i].spi == spi;
	if (spi && m->card.name[0] != '\0') {
		if (words[0] != NULL && strcmp(words[0], m->card.name) == 0)
			return card_command(m, words, said, cap, error);
		if (words[0] == NULL) {
			at = (size_t)snprintf(said, cap, "%s sd_card %s\n", m->card.name, m->card.select);
			if (count == 0u && m->panel.kind[0] == '\0')
				return HULL_OK;
		} else if (count == 0u && m->panel.kind[0] == '\0')
			return fail(error, HULL_ERR_RUNTIME, "no part of that name is on the board's SPI bus: `spi` lists them");
	}
	if (spi && m->panel.kind[0] != '\0') {
		if (words[0] == NULL) {
			snprintf(said + at, cap - at, "%s %s %s\n", m->panel.name, m->panel.kind, m->panel.select);
			return HULL_OK;
		}
		if (strcmp(words[0], m->panel.name) == 0 && words[1] == NULL)
			return panel_command(m, said, cap, error);
		return fail(error, HULL_ERR_RUNTIME, "`spi` and `spi NAME` say how a board's display is; `hull screenshot ID "
		            "FILE` writes what it shows");
	}
	if (!spi && words[0] != NULL && (strncmp(words[0], "0x", 2u) == 0 ||
	                                 (words[1] != NULL && strncmp(words[1], "0x", 2u) == 0)))
		return i2c_ask(m, words, said, cap, error);
	if (count == 0u)
		return fail(error, HULL_ERR_UNSUPPORTED, spi ? "this machine has nothing on an SPI bus: (tuning (pc "
		            "(spi (device (type as5047p) (bus spi1) (select PA4))))) puts a part on a board's" :
		            "this machine has nothing on an I2C bus: "
		            "(tuning (pc (i2c (device (type sht31))))) puts a part on a board's");
	if (words[0] == NULL) {
		for (unsigned i = 0u; i < m->i2c_count && at < cap; i++)
			if (m->i2c[i].spi == spi)
				at += (size_t)snprintf(said + at, cap - at, "%s %s %s\n", m->i2c[i].name,
				                       m->i2c[i].kind->name, m->i2c[i].address);
		return HULL_OK;
	}
	for (unsigned i = 0u; i < m->i2c_count; i++)
		if (m->i2c[i].spi == spi && strcmp(m->i2c[i].name, words[0]) == 0)
			part = &m->i2c[i];
	if (part == NULL)
		return fail(error, HULL_ERR_RUNTIME, spi ?
		            "no part of that name is on the board's SPI bus: `spi` lists them" :
		            "no part of that name is on the board's I2C bus: `i2c` lists them");
	/* `i2c NAME picture`: a display's pixels as they are, WIDTH HEIGHT on
	 * a line and a line of 0s and 1s each row, for a program to draw. */
	if (words[1] != NULL && strcmp(words[1], "picture") == 0 && words[2] == NULL) {
		char     value[I2C_PICTURE];
		unsigned width = 0u;
		unsigned height = 0u;
		int      start = 0;

		if (strchr(part->kind->has, 's') == NULL)
			return fail(error, HULL_ERR_RUNTIME, "that part shows nothing: a picture is a display's");
		if (!i2c_read(m, part, "picture", value, sizeof value) ||
		    sscanf(value, "%u %u %n", &width, &height, &start) != 2 || width > 256u || height > 256u ||
		    strlen(value + start) != (size_t)width * height)
			return fail(error, HULL_ERR_RUNTIME, "the display's picture could not be read");
		at = (size_t)snprintf(said, cap, "%u %u\n", width, height);
		for (unsigned y = 0u; y < height && at + width + 1u < cap; y++) {
			memcpy(said + at, value + start + (size_t)y * width, width);
			at += width;
			said[at++] = '\n';
			said[at] = '\0';
		}
		return HULL_OK;
	}
	if (words[1] == NULL) {
		char value[I2C_PICTURE];

		if (strchr(part->kind->has, 's') != NULL) {
			if (!i2c_read(m, part, "picture", value, sizeof value))
				return fail(error, HULL_ERR_RUNTIME, "the display's picture could not be read");
			i2c_picture(value, said, cap);
		}
		for (size_t i = 0u; i < sizeof measures / sizeof measures[0]; i++)
			if (strchr(part->kind->has, measures[i].letter) != NULL &&
			    i2c_read(m, part, measures[i].name, value, sizeof value))
				at += (size_t)snprintf(said + at, cap - at, "%s %.2f %s\n", measures[i].name,
				                       strtod(value, NULL) / measures[i].times, measures[i].unit);
		return HULL_OK;
	}
	for (size_t i = 0u; i < sizeof measures / sizeof measures[0]; i++) {
		char        command[256];
		char       *end = NULL;
		double      value = words[2] != NULL ? strtod(words[2], &end) : 0.0;
		const char *wrong;

		if (strchr(part->kind->has, measures[i].letter) == NULL || strcmp(words[1], measures[i].name) != 0)
			continue;
		if (words[2] == NULL || end == words[2] || *end != '\0' || words[3] != NULL ||
		    !(value >= measures[i].least && value <= measures[i].most)) {
			char why[120];

			snprintf(why, sizeof why, "`%s %s %s VALUE`, in %s, %g to %g", spi ? "spi" : "i2c", part->name,
			         measures[i].name, measures[i].unit, measures[i].least, measures[i].most);
			return fail(error, HULL_ERR_RUNTIME, why);
		}
		snprintf(command, sizeof command, "{\"execute\":\"qom-set\",\"arguments\":{\"path\":"
		         "\"/machine/peripheral/parts/%s\",\"property\":\"%s\",\"value\":%lld}}\n", part->name,
		         measures[i].name, (long long)(value * measures[i].times + (value < 0.0 ? -0.5 : 0.5)));
		return (wrong = qmp(m, command)) == NULL ? HULL_OK : fail(error, HULL_ERR_RUNTIME, wrong);
	}
	return fail(error, HULL_ERR_RUNTIME, "that part measures no such thing: an sht31 temperature and humidity, "
	            "a bme280 pressure too, a tmp105 temperature, an as5600 or as5047p angle, speed and magnet, an "
	            "ldc1614 coil0 to coil3");
}

/* `hull snapshot take|restore|delete ID NAME` of a running PC: its disks
 * and its memory, as VirtualBox's Take Snapshot of a running machine
 * keeps it, by the monitor's savevm, loadvm and delvm, inside its qcow2s
 * where `qemu-img snapshot` finds them too. A machine kept as it was,
 * under (mutable overlay), writes into qemu's throwaway file, so a
 * snapshot there would go with it: refused. savevm stops the guest while
 * its memory is written, so it is given minutes. */
static hull_status live_snapshot(hull_machine *m, const char *verb, const char *name,
                                 hull_error *error)
{
	const char *hmp = strcmp(verb, "take") == 0 ? "savevm" :
	                  strcmp(verb, "restore") == 0 ? "loadvm" :
	                  strcmp(verb, "delete") == 0 ? "delvm" : NULL;
	char        command[256];
	char        said[512] = "";
	const char *wrong;

	if (hmp == NULL)
		return fail(error, HULL_ERR_UNSUPPORTED, "a snapshot is taken, restored or deleted");
	for (const char *c = name; *c != '\0'; c++)
		if (!isalnum((unsigned char)*c) && strchr("._-", *c) == NULL)
			return fail(error, HULL_ERR_RUNTIME, "a snapshot's name is a plain word");
	if (name[0] == '\0' || strlen(name) > 64u)
		return fail(error, HULL_ERR_RUNTIME, "a snapshot's name is a plain word");
	if (!m->direct)
		return fail(error, HULL_ERR_UNSUPPORTED, "a machine under (mutable overlay) writes into "
		            "qemu's throwaway file, which a snapshot would go with: (mutable direct) "
		            "keeps one");
	pthread_mutex_lock(&m->lock);
	if (m->done || m->monitor < 0 || m->paused) {
		int paused = m->paused && !m->done;

		pthread_mutex_unlock(&m->lock);
		return paused ? fail(error, HULL_ERR_BUSY, "the machine is paused") :
		       fail(error, HULL_ERR_GONE, "the machine is not running");
	}
	pthread_mutex_unlock(&m->lock);
	snprintf(command, sizeof command,
	         "{\"execute\":\"human-monitor-command\",\"arguments\":{\"command-line\":\"%s %s\"}}\n",
	         hmp, name);
	pthread_mutex_lock(&m->monitor_lock);
	wrong = monitor_say(m, "{\"execute\":\"query-status\"}\n", m->monitor_why,
	                    sizeof m->monitor_why);
	if (wrong == NULL) {
		if (send(m->monitor, command, strlen(command), MSG_NOSIGNAL) < 0)
			wrong = "the machine is not running";
		else if (monitor_answer_for(m, m->monitor_why, sizeof m->monitor_why, 600000L, said,
		                            sizeof said) != 1)
			wrong = m->monitor_why;
	}
	pthread_mutex_unlock(&m->monitor_lock);
	if (wrong != NULL)
		return fail(error, HULL_ERR_RUNTIME, wrong);
	/* The human monitor's own failure is a return of its words: an
	 * "Error:" line, or a device it could not snapshot. */
	if (said[0] != '\0') {
		snprintf(m->monitor_why, sizeof m->monitor_why, "%s", said);
		return fail(error, HULL_ERR_RUNTIME, m->monitor_why);
	}
	return HULL_OK;
}

/* An ADC's input as `adc` names it: `N`, ADC1's, or `U.N`, unit U's (1 or
 * 2), into `unit` and `number`. 0 where it is neither. */
static int adc_input(const char *word, unsigned long *unit, unsigned long *number)
{
	char *end = NULL;

	*unit = 1u;
	*number = word != NULL ? strtoul(word, &end, 10) : 99u;
	if (word == NULL || end == word)
		return 0;
	if (*end == '.') {
		const char *after = end + 1;

		*unit = *number;
		*number = strtoul(after, &end, 10);
		if (end == after || (*unit != 1u && *unit != 2u))
			return 0;
	}
	return *end == '\0' && *number <= 15u;
}

/* What an ADC's input converts to, as the emulator's "drive" takes it, into
 * `out`: `N LEVEL`, `N sine HZ LOW HIGH` or `N count`, N as `2.N` for ADC2's
 * input, and on an ESP32 (`millivolts`) `N MVmV` too, a level in mV that the
 * emulator converts by the channel's attenuation. 0 for none of them. */
static int adc_drive(char *const *words, int millivolts, char *out, size_t cap)
{
	const char   *what = words[1];
	char         *end[3] = { NULL, NULL, NULL };
	unsigned long unit, number;
	char          name[16];
	double        hz;
	unsigned long low, high;

	if (what == NULL || !adc_input(words[0], &unit, &number))
		return 0;
	/* The emulator's: ADC1's input by its number, ADC2's as 2.N. */
	if (unit == 2u)
		snprintf(name, sizeof name, "2.%lu", number);
	else
		snprintf(name, sizeof name, "%lu", number);
	if (strcmp(what, "count") == 0)
		return words[2] == NULL && snprintf(out, cap, "%s=count", name) > 0;
	if (strcmp(what, "sine") == 0) {
		if (words[2] == NULL || words[3] == NULL || words[4] == NULL)
			return 0;
		hz = strtod(words[2], &end[0]);
		low = strtoul(words[3], &end[1], 10);
		high = strtoul(words[4], &end[2], 10);
		if (end[0] == words[2] || *end[0] != '\0' || end[1] == words[3] || *end[1] != '\0' ||
		    end[2] == words[4] || *end[2] != '\0' || !(hz >= 0.0 && hz <= 1e6) || low > high ||
		    high > 4095u)
			return 0;
		return snprintf(out, cap, "%s=sine %.6f %lu %lu", name, hz, low, high) > 0;
	}
	low = strtoul(what, &end[0], 10);
	if (millivolts && end[0] != what && strcmp(end[0], "mV") == 0)
		return low <= 5000u && words[2] == NULL && snprintf(out, cap, "%s=%lumV", name, low) > 0;
	return end[0] != what && *end[0] == '\0' && low <= 4095u && words[2] == NULL &&
	       snprintf(out, cap, "%s=%lu", name, low) > 0;
}

/* `dac` and `dac PIN`: what the DACs put on their pins, `PA4=2048 PA5=off`, of
 * 4095 on an STM32F100 and an STM32L475 (hw/arm/stm32_dac.c) and, on GPIO25
 * and 26, of 255 on an ESP32, whose SENS may have its cosine there. */
static hull_status read_dac(hull_machine *m, char *const *words, char *said, size_t cap, hull_error *error)
{
	const board *b = board_named(m->machine_type);
	const int    esp = b != NULL && b->chip != NULL && strcmp(b->chip, "esp32") == 0;
	const char  *pin = words[0];
	char         levels[160];
	char         name[8] = "";
	char        *at, *end;

	if (!esp && (!is_stm32_flash(b) || is_stm32f103(b)))
		return fail(error, HULL_ERR_UNSUPPORTED, "`dac` is an ESP32's, whose pins 25 and 26 have one, or a "
		            "STM32VLDISCOVERY's or B-L475E-IOT01A's, with PA4 and PA5 (a Blue Pill's chip has none)");
	if ((pin != NULL && (board_pin(b, pin, name) != NULL || words[1] != NULL ||
	                     (strcmp(name, esp ? "25" : "PA4") != 0 && strcmp(name, esp ? "26" : "PA5") != 0))))
		return fail(error, HULL_ERR_RUNTIME, esp ? "`dac`, or `dac 25` or `dac 26`: what an ESP32's DACs put on "
		            "their pins, of 255" : "`dac`, or `dac PA4` or `dac PA5`: what an STM32's DAC puts on its pins, "
		            "of 4095");
	if (!read_property(m, esp ? "/machine/soc/gpio" : "/machine/soc", "dac", levels, sizeof levels))
		return fail(error, HULL_ERR_RUNTIME, "a board's DAC is read on hull's newer build of qemu alone: "
		            "`make esp-qemu-lora install-esp-qemu` in hull's source");
	at = levels;
	if (pin != NULL) {
		if ((at = strstr(levels, name)) == NULL)
			return fail(error, HULL_ERR_RUNTIME, "the chip has no such DAC");
		if ((end = strstr(at, strcmp(name, esp ? "25" : "PA4") == 0 ? esp ? " 26=" : " PA5=" : "\n")) != NULL)
			*end = '\0';
	}
	snprintf(said, cap, "%s\n", at);
	return HULL_OK;
}

static hull_status drive_adc(hull_machine *m, char *const *words, hull_error *error)
{
	const char   *input = words[0];
	const char   *level = words[1];
	const board  *b = board_named(m->machine_type);
	char          command[200];
	char          drive[100];
	char         *stop = NULL;
	unsigned long value = level != NULL ? strtoul(level, &stop, 10) : 9999u;
	unsigned long unit = 1u, number = 0u;
	const char   *wrong;

	/* An ESP8266 has the one input, and reads 1023 at its most. */
	if (is_esp8266(b)) {
		if (input == NULL || level == NULL || strcmp(input, "0") != 0 || stop == level || *stop != '\0' ||
		    value > 1023u)
			return fail(error, HULL_ERR_RUNTIME, "`adc 0 LEVEL`: an ESP8266's one input, and what it "
			            "converts to, 0 to 1023");
		snprintf(command, sizeof command, "{\"execute\":\"qom-set\",\"arguments\":{\"path\":"
		         "\"/machine/soc\",\"property\":\"adc\",\"value\":\"%lu\"}}\n", value);
		return (wrong = qmp(m, command)) == NULL ? HULL_OK : fail(error, HULL_ERR_RUNTIME, wrong);
	}
	/* An STM32's ADC1: a B-L475E-IOT01A's inputs 0 to 18
	 * (hw/arm/stm32l4_io.c), an F1's 0 to 17 (stm32f1_adc.c). */
	if (is_stm32_flash(b)) {
		unsigned long channel = input != NULL ? strtoul(input, &stop, 10) : 99u;

		if (input == NULL || stop == input || *stop != '\0' || channel > (is_stm32f1(b) ? 17u : 18u) || level == NULL ||
		    (value = strtoul(level, &stop, 10)) > 4095u || stop == level || *stop != '\0' || words[2] != NULL)
			return fail(error, HULL_ERR_RUNTIME, is_stm32f1(b) ?
			            "`adc N LEVEL`: an STM32F1's ADC1 input N, 0 to 17 (0 is PA0, 16 the thermometer, 17 "
			            "VREFINT), and what it converts to at 12 bits, 0 to 4095" :
			            "`adc N LEVEL`: an STM32L4's ADC1 input N, 0 to 18 (IN1 "
			            "is PC0), and what it converts to at 12 bits, 0 to 4095");
		snprintf(command, sizeof command, "{\"execute\":\"qom-set\",\"arguments\":{\"path\":"
		         "\"/machine/soc\",\"property\":\"adc\",\"value\":\"%lu=%lu\"}}\n", channel, value);
		if ((wrong = qmp(m, command)) != NULL)
			return fail(error, HULL_ERR_RUNTIME, strstr(wrong, "adc") != NULL && strstr(wrong, "N=LEVEL") == NULL ?
			            "an STM32's ADC is in hull's newer build of qemu alone: "
			            "`make esp-qemu-lora install-esp-qemu` in hull's source" : wrong);
		return HULL_OK;
	}
	/* An Arduino's, by the board's names, of its 5 V: a level as it converts
	 * to against the supply, whatever reference the firmware picks. AIN0
	 * and AIN1, an Uno's 6 and 7, are the comparator's (hw/avr/atmega_io.c). */
	if (is_arduino(b)) {
		const int     large = strncmp(b->name, "arduino-mega", 12u) == 0;
		const int     compares = input != NULL && strncasecmp(input, "AIN", 3u) == 0;
		char         *end = NULL;
		const char   *digits = input == NULL ? "" : compares ? input + 3 :
		                       toupper((unsigned char)input[0]) == 'A' ? input + 1 : input;
		unsigned long channel = isdigit((unsigned char)digits[0]) ? strtoul(digits, &end, 10) : 99u;
		const int     volts = level != NULL && stop != level && strcmp(stop, "mV") == 0;

		if (volts)
			value = value > 5000u ? 9999u : (value * 1023u + 2500u) / 5000u;
		if (end == NULL || *end != '\0' || channel > (compares ? 1u : large ? 15u : 5u) || level == NULL ||
		    stop == level || (*stop != '\0' && !volts) || value > 1023u || words[2] != NULL)
			return fail(error, HULL_ERR_RUNTIME, large ?
			            "`adc A0 LEVEL`: an input, A0 to A15, or the comparator's AIN0 and AIN1, and its level of "
			            "the 5 V, 0 to 1023, or in mV, `adc A0 1100mV`" :
			            "`adc A0 LEVEL`: an input, A0 to A5, or the comparator's AIN0 and AIN1, and its level of "
			            "the 5 V, 0 to 1023, or in mV, `adc A0 1100mV`");
		snprintf(command, sizeof command, "{\"execute\":\"qom-set\",\"arguments\":{\"path\":"
		         "\"/machine/mcu\",\"property\":\"adc\",\"value\":\"%s%lu=%lu\"}}\n", compares ? "ain" : "", channel,
		         value);
		if ((wrong = qmp(m, command)) != NULL)
			return fail(error, HULL_ERR_RUNTIME, strstr(wrong, "not found") != NULL ?
			            "an Arduino's ADC is in hull's newer build of qemu alone: "
			            "`make esp-qemu-lora install-esp-qemu` in hull's source" : wrong);
		return HULL_OK;
	}
	if (!is_esp(b) || (strcmp(b->chip, "esp32") != 0 && strcmp(b->chip, "esp32c3") != 0 &&
	                   strcmp(b->chip, "esp32c6") != 0 && strcmp(b->chip, "esp32s3") != 0))
		return fail(error, HULL_ERR_UNSUPPORTED, "`adc` is an ESP32's, C3's, C6's or S3's, an ESP8266's, an "
		            "Arduino's, or a STM32VLDISCOVERY's, Blue Pill's or B-L475E-IOT01A's");
	/* `adc offset U STEPS` and `adc noise U STEPS`: SAR U's error (1 or 2;
	 * a C6 has ADC1 alone) on a C3, C6 or S3, which ESP-IDF's
	 * self-calibration searches for: an offset one for every attenuation
	 * or four, "40,52,61,75", at 0, 2.5, 6 and 11 dB; the noise a reading's
	 * spread either way. The emulator says what it refuses. */
	if (input != NULL && (strcmp(input, "offset") == 0 || strcmp(input, "noise") == 0)) {
		const char *steps = words[2];
		const int   noise = strcmp(input, "noise") == 0;

		if (strcmp(b->chip, "esp32") == 0)
			return fail(error, HULL_ERR_UNSUPPORTED, "`adc offset` and `adc noise` are a C3's, C6's or S3's, "
			            "whose firmware calibrates its SARs");
		if (level == NULL || (strcmp(level, "1") != 0 && strcmp(level, "2") != 0) ||
		    (strcmp(level, "2") == 0 && strcmp(b->chip, "esp32c6") == 0) || steps == NULL || words[3] != NULL ||
		    strlen(steps) > 40u || strspn(steps, "0123456789-,") != strlen(steps))
			return fail(error, HULL_ERR_RUNTIME, "`adc offset U STEPS`: SAR U's offset in steps (1 or 2; a "
			            "C6's ADC1 alone), one for every attenuation or four, `40,52,61,75`, at 0, 2.5, 6 and "
			            "11 dB; or `adc noise U STEPS`, a reading's spread either way");
		snprintf(command, sizeof command, "{\"execute\":\"qom-set\",\"arguments\":{\"path\":"
		         "\"/machine/saradc\",\"property\":\"sar%s-%s\",\"value\":\"%s\"}}\n", level,
		         noise ? "noise" : "offset", steps);
		if ((wrong = qmp(m, command)) != NULL)
			return fail(error, HULL_ERR_RUNTIME, strstr(wrong, "not found") != NULL ?
			            "this is in hull's own newer build of Espressif's qemu alone: "
			            "`make esp-qemu-lora install-esp-qemu` in hull's source" : wrong);
		snprintf(drive, sizeof drive, "SAR%s's %s set to %s steps", level, noise ? "noise" : "offset", steps);
		host->log(m->core, 6, drive);
		return HULL_OK;
	}
	/* An ESP32's ADC1 has eight inputs, GPIO36 to 39 and 32 to 35; its
	 * ADC2 ten, GPIO4, 0, 2, 15, 13, 12, 14, 27, 25 and 26. */
	if (strcmp(b->chip, "esp32") == 0 &&
	    (!adc_input(input, &unit, &number) || number > (unit == 2u ? 9u : 7u)))
		return fail(error, HULL_ERR_RUNTIME, "`adc N ...`: an ESP32's ADC1 input N, 0 to 7 (GPIO36 to 39, "
		            "32 to 35), or `adc 2.N ...` its ADC2's, 0 to 9 (GPIO4, 0, 2, 15, 13, 12, 14, 27, 25, 26)");
	if (!adc_drive(words, strcmp(b->chip, "esp32") == 0, drive, sizeof drive))
		return fail(error, HULL_ERR_RUNTIME, "`adc N LEVEL`, ADC1's input N (2.N ADC2's) and what it converts "
		            "to, 0 to 4095, or on an ESP32 `adc N MVmV`, a level in mV by the channel's attenuation; "
		            "`adc N sine HZ LOW HIGH`; or `adc N count`, one more at each conversion");
	snprintf(command, sizeof command, "{\"execute\":\"qom-set\",\"arguments\":{\"path\":"
	         "\"/machine/saradc\",\"property\":\"drive\",\"value\":\"%s\"}}\n", drive);
	if ((wrong = qmp(m, command)) != NULL)
		return fail(error, HULL_ERR_RUNTIME, strstr(wrong, "not found") != NULL || strstr(wrong, "drive is") != NULL ?
		            "this is in hull's own newer build of Espressif's qemu alone: "
		            "`make esp-qemu-lora install-esp-qemu` in hull's source" : wrong);
	return HULL_OK;
}

/* The longest answer of a board's USB host and its end: `data1 HEX` of
 * `in EP MAX`'s largest packet, 1023 bytes. */
#define USB_ANSWER (6u + 2u * 1023u + 2u)

/* `usb LINE`: a line to the scripted host on a B-L475E-IOT01A's or an
 * ESP32-S3's USB OTG (hw/misc/dwc2_otg.c in engine/esp-lora.patch), and its
 * one line back:
 * what the device did -- ack, nak, stall, timeout, data0 HEX, data1 HEX,
 * absent WHY -- into `said`. */
static hull_status usb_command(hull_machine *m, char *const *words, char *said, size_t cap, hull_error *error)
{
	char            line[512];
	char            logged[sizeof line + USB_ANSWER + 80u];
	/* The error's text is one of these, read once this has returned. */
	static __thread char answer[USB_ANSWER];
	static __thread char refused[200];
	size_t          at = 0u;
	size_t          length = 0u;
	size_t          got = 0u;
	struct timespec start;
	int             answered = 0;
	int             gone = 0;

	if (!m->usb_host)
		return fail(error, HULL_ERR_UNSUPPORTED, "this machine has no USB host: (tuning (pc (usb host))) "
		            "puts one on a B-L475E-IOT01A's, a Blue Pill's or an ESP32-S3's USB");
	if (words[0] == NULL)
		return fail(error, HULL_ERR_RUNTIME, "`usb reset`, `usb setup HEX`, `usb in EP [MAX]`, `usb out EP [HEX] "
		            "[data0|data1]`, `usb vbus 0|1`, `usb suspend`, `usb resume`, `usb address N`, `usb wait MS` "
		            "or `usb status`");
	/* A line cut short is another one: `out 1 HEX` without its bytes is an
	 * empty packet, which the device takes. */
	for (unsigned i = 0u; words[i] != NULL; i++)
		length += strlen(words[i]) + 1u;
	if (length >= sizeof line) {
		snprintf(refused, sizeof refused, "a line to the board's USB host is %zu bytes at most, and this is "
		         "%zu: not sent. A packet is 64 bytes at most, 128 hex digits", sizeof line - 2u, length - 1u);
		host->log(m->core, 1, refused);
		return fail(error, HULL_ERR_RUNTIME, refused);
	}
	for (unsigned i = 0u; words[i] != NULL; i++)
		at += (size_t)snprintf(line + at, sizeof line - at, "%s%s", i ? " " : "", words[i]);
	line[at++] = '\n';
	clock_gettime(CLOCK_MONOTONIC, &start);
	pthread_mutex_lock(&m->usb_lock);
	if (m->usb_fd < 0) {
		gone = 1;
	} else {
		char    stale[256];
		ssize_t n;

		/* An answer to a line given up on, late: not this line's. */
		while ((n = recv(m->usb_fd, stale, sizeof stale, MSG_DONTWAIT)) > 0)
			host->log(m->core, 1, "a late answer of the board's USB host, to a line given up on, dropped");
		if (send(m->usb_fd, line, at, MSG_NOSIGNAL) != (ssize_t)at) {
			gone = 1;
		} else {
			/* Its answer: the machine's time runs it, NAKs tried for 100 ms
			 * of it; 10 s of the host's is a board that does not run. */
			while (!answered && got + 1u < sizeof answer) {
				struct pollfd   wait = { .fd = m->usb_fd, .events = POLLIN };
				struct timespec now;
				long            left;

				clock_gettime(CLOCK_MONOTONIC, &now);
				left = 10000L - (now.tv_sec - start.tv_sec) * 1000L - (now.tv_nsec - start.tv_nsec) / 1000000L;
				if (left <= 0 || poll(&wait, 1, (int)left) <= 0)
					break;
				n = recv(m->usb_fd, answer + got, 1u, 0);
				if (n <= 0) {
					gone = 1;
					break;
				}
				answered = answer[got] == '\n';
				got += answered ? 0u : 1u;
			}
		}
	}
	pthread_mutex_unlock(&m->usb_lock);
	answer[got] = '\0';
	line[at - 1u] = '\0';
	if (gone)
		return fail(error, HULL_ERR_GONE, "the board's USB host is not there: the machine is not running");
	if (!answered) {
		snprintf(logged, sizeof logged, "the board's USB host did not answer `%s` in 10 s", line);
		host->log(m->core, 2, logged);
		return fail(error, HULL_ERR_RUNTIME, "the board's USB did not answer in 10 s: is the machine paused, "
		            "or its emulator not hull's own build?");
	}
	snprintf(logged, sizeof logged, "the board's USB host: `%s`, the device: `%s`", line, answer);
	host->log(m->core, 0, logged);
	if (strncmp(answer, "error ", 6u) == 0)
		return fail(error, HULL_ERR_RUNTIME, answer + 6);
	snprintf(said, cap, "%s\n", answer);
	return HULL_OK;
}

/* The QOM path of a device of an ESP32's, C3's, C6's or S3's, as its machine
 * has it. */
static const char *esp_device(const board *b, const char *name, char *path, size_t cap)
{
	int whole = strcmp(b->chip, "esp32") == 0 || strcmp(b->chip, "esp32s3") == 0;

	snprintf(path, cap, "/machine/%s%s", whole ? "soc/" : "", name);
	return path;
}

/* A string property of a device's, into `said`: 1, or 0 where it has none or
 * the monitor did not answer. */
static int read_property(hull_machine *m, const char *path, const char *property, char *said, size_t cap)
{
	char command[200];
	int  good;

	snprintf(command, sizeof command, "{\"execute\":\"qom-get\",\"arguments\":{\"path\":"
	         "\"%s\",\"property\":\"%s\"}}\n", path, property);
	said[0] = '\0';
	pthread_mutex_lock(&m->monitor_lock);
	good = monitor_say(m, "{\"execute\":\"query-status\"}\n", m->monitor_why, sizeof m->monitor_why) == NULL &&
	       send(m->monitor, command, strlen(command), MSG_NOSIGNAL) == (ssize_t)strlen(command) &&
	       monitor_answer_for(m, m->monitor_why, sizeof m->monitor_why, 5000L, said, cap) == 1;
	pthread_mutex_unlock(&m->monitor_lock);
	return good;
}

/* `pin N` of an ESP32, C3, C6 or S3: `N=0` or `N=1`, `N=pwm HZ PERCENT` where
 * its PWM drives it, `N=i2s clock HZ`, `select HZ` or `data` where
 * its I2S does, or `N=rmt LEVEL`, the level between frames, or `N=rmt
 * sending`. */
static hull_status read_esp_pin(hull_machine *m, const board *b, unsigned long pin, char *told, size_t cap,
                                hull_error *error)
{
	char        said[4096];
	char        path[48];
	char        name[16];
	const char *at = said;

	if (!read_property(m, esp_device(b, "gpio", path, sizeof path), "levels", said, sizeof said))
		return fail(error, HULL_ERR_RUNTIME, "an ESP32's pins are read on hull's newer build of qemu alone: "
		            "`make esp-qemu-lora install-esp-qemu` in hull's source");
	snprintf(name, sizeof name, "%lu=", pin);
	while (strncmp(at, name, strlen(name)) != 0) {
		if ((at = strchr(at, ' ')) == NULL)
			return fail(error, HULL_ERR_RUNTIME, "the chip has no such pin");
		at++;
	}
	snprintf(told, cap, "%.*s\n", (int)strcspn(at, " "), at);
	for (char *c = told; *c != '\0'; c++)
		if (*c == ':')
			*c = ' ';
	return HULL_OK;
}

/* `pulses N send` is send_pulses() below.
 * `pulses N` of an ESP32, C3, C6 or S3: the frames its RMT sent out on pin N,
 * or `pulses PB15` of an STM32L475, what an SPI's MOSI sent there,
 * since they were last asked for, a line each: `carrier HZ PERCENT LEVEL`
 * where there is one, the level it is on, then LEVEL:NANOSECONDS after each
 * other, and `loop` where the frame goes round. At most 64 KiB and the frame
 * that passes it, the rest for the next time. */
static hull_status read_pulses(hull_machine *m, const char *pin, char **told, hull_error *error)
{
	const board  *b = board_named(m->machine_type);
	char          command[200];
	char          path[48];
	char          said[9000];
	char         *end = NULL;
	unsigned long number = pin != NULL ? strtoul(pin, &end, 10) : 99u;
	const char   *wrong;
	char         *text;
	size_t        have = 0u, room = 256u * 1024u;

	if (!has_i2s(b) && !is_stm32l4(b))
		return fail(error, HULL_ERR_UNSUPPORTED, "`pulses` is what the RMT of an ESP32, C3, C6 or S3 sent, or an "
		            "STM32L475's SPI, and this has neither");
	if (is_stm32l4(b)) {
		if (pin == NULL || pin[0] != 'P' || strlen(pin) > 4u || strspn(pin + 1, "ABCDEFGH0123456789") != strlen(pin + 1))
			return fail(error, HULL_ERR_RUNTIME, "`pulses PIN`, PIN an SPI's MOSI, PB15 say");
		snprintf(path, sizeof path, "/machine/soc");
		snprintf(command, sizeof command, "{\"execute\":\"qom-set\",\"arguments\":{\"path\":"
		         "\"%s\",\"property\":\"pulses\",\"value\":\"%s\"}}\n", path, pin);
	} else {
		if (pin == NULL || end == pin || *end != '\0' || number > 48u)
			return fail(error, HULL_ERR_RUNTIME, "`pulses N`, N the pin, and `pulses N send FRAME` to put one on it");
		snprintf(command, sizeof command, "{\"execute\":\"qom-set\",\"arguments\":{\"path\":"
		         "\"%s\",\"property\":\"pulses\",\"value\":\"%lu\"}}\n",
		         esp_device(b, "rmt", path, sizeof path), number);
	}
	if ((wrong = qmp(m, command)) != NULL)
		return fail(error, HULL_ERR_RUNTIME, strstr(wrong, "PIN") != NULL ? "the chip has no such pin" :
		            "a board's pulses are kept by hull's newer build of qemu alone: "
		            "`make esp-qemu-lora install-esp-qemu` in hull's source");
	if ((text = malloc(room)) == NULL)
		return fail(error, HULL_ERR_INTERNAL, "out of memory");
	text[0] = '\0';
	while (have + sizeof said < room && (have < 65536u || text[have - 1u] != '\n')) {
		size_t n;

		if (!read_property(m, path, "pulses", said, sizeof said)) {
			free(text);
			return fail(error, HULL_ERR_RUNTIME, "qemu did not say what the pin was sent");
		}
		if ((n = strlen(said)) == 0u)
			break;
		for (char *c = said; *c != '\0'; c++)
			if (*c == '|')
				*c = '\n';
		memcpy(text + have, said, n + 1u);
		have += n;
	}
	*told = text;
	return HULL_OK;
}

#define NO_PLAY "a pin is played to by hull's newer build of qemu alone: `make esp-qemu-lora install-esp-qemu` in hull's source"

/* `pulses PIN clock HZ [PERCENT]`: a square wave on a pin until `pulses PIN
 * clock off`, the part of it high 50 % where it is not said. */
static hull_status play_clock(hull_machine *m, const char *path, const char *pin, char *const *words, hull_error *error)
{
	char         *end = NULL, *over = NULL;
	const char   *wrong;
	const int     off = words[0] != NULL && strcmp(words[0], "off") == 0 && words[1] == NULL;
	const double  hz = words[0] != NULL && !off ? strtod(words[0], &end) : 1.0;
	const double  percent = words[0] != NULL && words[1] != NULL ? strtod(words[1], &over) : 50.0;
	char          command[300];
	char          round[64] = "";
	double        high, low;

	if (words[0] == NULL || (!off && (end == words[0] || *end != '\0')) || (over != NULL && *over != '\0') ||
	    !(hz >= 0.5 && hz <= 1e6) || !(percent >= 0.1 && percent <= 99.9) || (words[1] != NULL && words[2] != NULL))
		return fail(error, HULL_ERR_RUNTIME, "`pulses PIN clock HZ [PERCENT]`, 0.5 Hz to 1 MHz and 0.1 to 99.9 % of it "
		            "high, or `pulses PIN clock off`");
	high = 1e9 / hz * percent / 100.0;
	low = 1e9 / hz - high;
	if (!off)
		snprintf(round, sizeof round, " 1:%.0f 0:%.0f loop", high < 1.0 ? 1.0 : high, low < 1.0 ? 1.0 : low);
	snprintf(command, sizeof command, "{\"execute\":\"qom-set\",\"arguments\":{\"path\":\"%s\",\"property\":\"play\","
	         "\"value\":\"%s%s\"}}\n", path, pin, round);
	wrong = qmp(m, command);
	return wrong == NULL ? HULL_OK : fail(error, HULL_ERR_RUNTIME, strstr(wrong, "not found") != NULL ? NO_PLAY : wrong);
}

/* `pulses N send FRAME`: levels put on pin N from outside, as `pulses` tells
 * another board's, a line a frame, 100 ms of rest after each: for the RMT's
 * receiver, or a firmware that times the pin's edges itself. A frame with a
 * carrier comes as an infrared receiver gives it, low while there is light. */
static hull_status send_pulses(hull_machine *m, const char *pin, int clocked, char *const *words, hull_error *error)
{
	const board  *b = board_named(m->machine_type);
	const char   *how;
	const char   *on;
	char          name[8] = "";
	char          path[48];
	char         *text, *command;
	size_t        room = 1u, have, frames = 0u;
	hull_status   done = HULL_OK;

	if (!has_i2s(b) && !is_arduino(b) && !is_stm32_flash(b))
		return fail(error, HULL_ERR_UNSUPPORTED, "`pulses PIN send` is of a pin of an ESP32, C3, C6 or S3, an "
		            "STM32 or an Arduino");
	if ((how = board_pin(b, pin, name)) != NULL) {
		snprintf(m->monitor_why, sizeof m->monitor_why, "`pulses PIN send LEVEL:NANOSECONDS ...` and `pulses PIN "
		         "clock HZ`: PIN is %s", how);
		return fail(error, HULL_ERR_RUNTIME, m->monitor_why);
	}
	on = has_i2s(b) ? esp_device(b, "gpio", path, sizeof path) : chip_path(b);
	if (clocked)
		return play_clock(m, on, name, words, error);
	for (unsigned i = 0u; words[i] != NULL; i++)
		room += strlen(words[i]) + 1u;
	text = malloc(room);
	command = malloc(room + 400u);
	if (text == NULL || command == NULL) {
		free(text);
		free(command);
		return fail(error, HULL_ERR_INTERNAL, "out of memory");
	}
	text[0] = '\0';
	have = 0u;
	for (unsigned i = 0u; words[i] != NULL; i++) {
		size_t n = strlen(words[i]);

		memcpy(text + have, words[i], n);
		have += n;
		text[have++] = ' ';
	}
	text[have] = '\0';
	for (char *line = text, *next; done == HULL_OK && line != NULL; line = next) {
		char       *rest = NULL;
		const char *wrong;
		int         light = -1;         /* the level its carrier is on */
		int         first = -1;
		unsigned    count = 0u;
		size_t      at;

		if ((next = strchr(line, '\n')) != NULL)
			*next++ = '\0';
		at = (size_t)snprintf(command, room + 400u, "{\"execute\":\"qom-set\",\"arguments\":{\"path\":"
		                      "\"%s\",\"property\":\"play\",\"value\":\"%s", on, name);
		for (char *word = strtok_r(line, " \t\r", &rest); word != NULL; word = strtok_r(NULL, " \t\r", &rest)) {
			char         *over = NULL;
			unsigned long ns;
			int           level;

			if (strcmp(word, "loop") == 0 && count > 0u)
				continue;       /* once round of it */
			if (strcmp(word, "carrier") == 0 && count == 0u) {
				const char *hertz = strtok_r(NULL, " ", &rest), *part = strtok_r(NULL, " ", &rest);
				const char *on = strtok_r(NULL, " ", &rest);

				if (hertz == NULL || part == NULL || on == NULL || (on[0] != '0' && on[0] != '1') || on[1] != '\0') {
					done = fail(error, HULL_ERR_RUNTIME, "`carrier HZ PERCENT LEVEL`, as `pulses` tells it");
					break;
				}
				light = on[0] - '0';
				continue;
			}
			ns = (word[0] == '0' || word[0] == '1') && word[1] == ':' ? strtoul(word + 2, &over, 10) : 0ul;
			if (ns == 0ul || ns > 0x7ffffffful || *over != '\0') {
				done = fail(error, HULL_ERR_RUNTIME, "a frame is LEVEL:NANOSECONDS after each other, as `1:9000000 "
				            "0:4500000`, each 1 to 2147483647, a line a frame");
				break;
			}
			level = word[0] - '0';
			if (light >= 0)
				level = level != light;
			if (first < 0) {
				first = level;
				at += (size_t)snprintf(command + at, room + 400u - at, " %d:10000", !first);
			}
			at += (size_t)snprintf(command + at, room + 400u - at, " %d:%lu", level, ns);
			count++;
		}
		if (done != HULL_OK || count == 0u)
			continue;
		snprintf(command + at, room + 400u - at, " %d:100000000\"}}\n", !first);
		if ((wrong = qmp(m, command)) != NULL)
			done = fail(error, HULL_ERR_RUNTIME, strstr(wrong, "not found") != NULL ? NO_PLAY : wrong);
		frames++;
	}
	free(text);
	free(command);
	if (done == HULL_OK && frames == 0u)
		return fail(error, HULL_ERR_RUNTIME, "`pulses N send LEVEL:NANOSECONDS ...`: no frame in that");
	return done;
}

/* `buses`: each SPI and I2C of an STM32L475 that is on, its rate and pins. */
static hull_status read_buses(hull_machine *m, char *told, size_t cap, hull_error *error)
{
	if (!is_stm32l4(board_named(m->machine_type)))
		return fail(error, HULL_ERR_UNSUPPORTED, "`buses` is an STM32L475's SPI and I2C (b-l475e-iot01a)");
	if (!read_property(m, "/machine/soc", "buses", told, cap))
		return fail(error, HULL_ERR_RUNTIME, "an STM32L475's buses are in hull's newer build of qemu alone: "
		            "`make esp-qemu-lora install-esp-qemu` in hull's source");
	for (char *c = told; *c != '\0'; c++)
		if (*c == '|')
			*c = '\n';
	return HULL_OK;
}

/* `can`: a CAN controller's state and error counts; `can errors N`, the next
 * N frames it sends or hears spoilt on its wire; `can short on|off`, its two
 * wires held together. `can2` is the C6's second. */
static hull_status can_wire(hull_machine *m, char **words, char *said, size_t cap, hull_error *error)
{
	const board  *b = board_named(m->machine_type);
	char          command[200];
	char          value[16];
	char          path[48];
	char         *end = NULL;
	unsigned long count;
	const char   *wrong;

	if (!has_can(b) || (strcmp(words[0], "can2") == 0 && (b->chip == NULL || strcmp(b->chip, "esp32c6") != 0)))
		return fail(error, HULL_ERR_UNSUPPORTED, "`can` is the CAN controller of an ESP32, C3, C6, S3, "
		            "Blue Pill or B-L475E-IOT01A, or an Arduino's MCP2515, and `can2` a C6's second");
	if (is_arduino(b) && m->can[0] == NULL)
		return fail(error, HULL_ERR_UNSUPPORTED, "the board has no MCP2515: (tuning (pc (can NAME))) gives it one");
	if (has_i2s(b))
		esp_device(b, strcmp(words[0], "can2") == 0 ? "twai1" : "twai", path, sizeof path);
	else
		snprintf(path, sizeof path, is_arduino(b) ? "/machine/can" : "/machine/soc/can1");
	if (words[1] == NULL) {
		if (!read_property(m, path, "state", said, cap - 1u))
			return fail(error, HULL_ERR_RUNTIME, "the board's emulator does not say its CAN controller's state: "
			            "hull's newer build of qemu does, `make esp-qemu-lora install-esp-qemu` in hull's source");
		strcat(said, "\n");
		return HULL_OK;
	}
	said[0] = '\0';
	if (strcmp(words[1], "errors") == 0 && words[2] != NULL && words[3] == NULL) {
		count = strtoul(words[2], &end, 10);
		if (end == words[2] || *end != '\0' || words[2][0] == '-' || count > 65535u)
			return fail(error, HULL_ERR_RUNTIME, "`can errors N`, N frames from 0 to 65535");
		snprintf(value, sizeof value, "%lu", count);
	} else if (strcmp(words[1], "short") == 0 && words[2] != NULL && words[3] == NULL &&
	           (strcmp(words[2], "on") == 0 || strcmp(words[2], "off") == 0)) {
		snprintf(value, sizeof value, "%s", strcmp(words[2], "on") == 0 ? "true" : "false");
	} else {
		return fail(error, HULL_ERR_RUNTIME, "`can`, `can errors N` or `can short on|off`");
	}
	snprintf(command, sizeof command, "{\"execute\":\"qom-set\",\"arguments\":{\"path\":\"%s\",\"property\":\"%s\","
	         "\"value\":%s}}\n", path, words[1], value);
	if ((wrong = qmp(m, command)) != NULL)
		return fail(error, HULL_ERR_RUNTIME, wrong);
	return HULL_OK;
}

/* `touch PIN on|off`: a finger on an ESP32's or S3's touch pad. */
static hull_status touch_pad(hull_machine *m, char *const *words, hull_error *error)
{
	const board  *b = board_named(m->machine_type);
	char          command[200];
	char         *stop = NULL;
	unsigned long pin = words[0] != NULL ? strtoul(words[0], &stop, 10) : 99u;
	const char   *wrong;

	if (!is_esp(b) || (strcmp(b->chip, "esp32") != 0 && strcmp(b->chip, "esp32s3") != 0))
		return fail(error, HULL_ERR_UNSUPPORTED, "`touch` is a finger on a touch pad of an ESP32 or S3");
	if (words[0] == NULL || stop == words[0] || *stop != '\0' || pin > 48u || words[1] == NULL ||
	    (strcmp(words[1], "on") != 0 && strcmp(words[1], "off") != 0) || words[2] != NULL)
		return fail(error, HULL_ERR_RUNTIME, "`touch PIN on` or `touch PIN off`, PIN the pad's GPIO");
	snprintf(command, sizeof command, "{\"execute\":\"qom-set\",\"arguments\":{\"path\":"
	         "\"/machine/saradc\",\"property\":\"touch\",\"value\":\"%lu=%s\"}}\n", pin, words[1]);
	if ((wrong = qmp(m, command)) != NULL)
		return fail(error, HULL_ERR_RUNTIME, strstr(wrong, "a touch pad") == NULL ?
		            "an ESP32's touch pads are in hull's newer build of qemu alone: "
		            "`make esp-qemu-lora install-esp-qemu` in hull's source" :
		            strcmp(b->chip, "esp32") == 0 ? "an ESP32's touch pads are on GPIO 0, 2, 4, 12 to 15, 27, 32 and 33" :
		                                            "an S3's touch pads are on GPIO 1 to 14");
	return HULL_OK;
}

/* `sound`: what each direction of an ESP32's I2S is doing, a line each. */
static hull_status read_sound(hull_machine *m, char *told, size_t cap, hull_error *error)
{
	const board *b = board_named(m->machine_type);
	size_t       have = 0u;

	if (!has_i2s(b))
		return fail(error, HULL_ERR_UNSUPPORTED, "`sound` is what the I2S of an ESP32, C3, C6 or S3 sends and "
		            "hears, and this has none");
	told[0] = '\0';
	for (unsigned port = 0u; port < 2u; port++) {
		char path[48];
		char name[8];

		snprintf(name, sizeof name, "i2s%u", port);
		if (port == 1u && esp_riscv_wifi(b))
			break;                               /* one on a C3 and a C6 */
		if (!read_property(m, esp_device(b, name, path, sizeof path), "sound", told + have, cap - have))
			return fail(error, HULL_ERR_RUNTIME, "an ESP32's I2S is modelled by hull's newer build of qemu "
			            "alone: `make esp-qemu-lora install-esp-qemu` in hull's source");
		have += strlen(told + have);
	}
	for (char *c = told; *c != '\0'; c++)
		if (*c == '|')
			*c = '\n';
	return HULL_OK;
}

/* `pin N LEVEL`; and an MT7628's or an ESP32's `pin N`, what it is at, into `told`. */
static hull_status drive_pin(hull_machine *m, const char *pin, const char *level, char *told, size_t cap,
                             hull_error *error)
{
	const board  *b = board_named(m->machine_type);
	char          command[200];
	char         *end = NULL;
	unsigned long number = pin != NULL ? strtoul(pin, &end, 10) : 99u;
	unsigned      last;
	const char   *wrong;

	/* An MT7628's pads, GPIO0 to GPIO46, the SoC's own; `pin N` alone
	 * says what one is at, the chip's output where it drives it. */
	if (is_mt7628(b)) {
		char said[64];
		int  good;

		if (pin == NULL || end == pin || *end != '\0' || number > 46u ||
		    (level != NULL && strcmp(level, "0") != 0 && strcmp(level, "1") != 0 && strcmp(level, "off") != 0))
			return fail(error, HULL_ERR_RUNTIME, "`pin N 0`, `pin N 1`, or `pin N off` for nothing "
			            "driving it, and `pin N` for what it is at; N from 0 to 46");
		if (level != NULL) {
			snprintf(command, sizeof command, "{\"execute\":\"qom-set\",\"arguments\":{\"path\":"
			         "\"/machine/soc\",\"property\":\"drive\",\"value\":\"%lu=%s\"}}\n", number,
			         strcmp(level, "off") == 0 ? "" : level);
			if ((wrong = qmp(m, command)) != NULL)
				return fail(error, HULL_ERR_RUNTIME, strstr(wrong, "drive") != NULL ?
				            "an MT7628's pins are driven on hull's newer build of qemu alone: "
				            "`make esp-qemu-lora install-esp-qemu` in hull's source" : wrong);
			snprintf(said, sizeof said, "an MT7628's pad %lu %s by `pin`", number,
			         strcmp(level, "off") == 0 ? "let go" : strcmp(level, "1") == 0 ? "driven high" : "driven low");
			host->log(m->core, 6, said);
			return HULL_OK;
		}
		snprintf(command, sizeof command, "{\"execute\":\"qom-get\",\"arguments\":{\"path\":"
		         "\"/machine/soc\",\"property\":\"pins\"}}\n");
		pthread_mutex_lock(&m->monitor_lock);
		good = monitor_say(m, "{\"execute\":\"query-status\"}\n", m->monitor_why,
		                   sizeof m->monitor_why) == NULL &&
		       send(m->monitor, command, strlen(command), MSG_NOSIGNAL) == (ssize_t)strlen(command) &&
		       monitor_answer_for(m, m->monitor_why, sizeof m->monitor_why, 5000L, said, sizeof said) == 1;
		pthread_mutex_unlock(&m->monitor_lock);
		if (!good || said[0] == '\0')
			return fail(error, HULL_ERR_RUNTIME, "an MT7628's pins are read on hull's newer build of qemu "
			            "alone: `make esp-qemu-lora install-esp-qemu` in hull's source");
		snprintf(told, cap, "%lu=%u\n", number,
		         (unsigned)(strtoull(said, NULL, 10) >> number & 1u));
		return HULL_OK;
	}
	/* An STM32's and an Arduino's pins by port and number, a B-L475E-IOT01A's
	 * PA0 to PH15 (hw/arm/stm32l4_io.c), an F1's to PE15 (stm32f1_i2c.c) and
	 * an ATmega's (hw/avr/atmega_parts.c); `pin PXN` alone says what it
	 * reads, and in Standby and Shutdown `z` where nothing holds it,
	 * neither a pull of the PWR's nor anything outside: the last level
	 * there would pass for an output still held. */
	if (is_stm32_flash(b) || is_arduino(b)) {
		char        said[160];
		char        name[8] = "";
		const char *at;
		const char *floats;
		const char *how = board_pin(b, pin, name);
		unsigned    bit = (unsigned)strtoul(name[0] != '\0' ? name + 2 : "0", NULL, 10);

		if (how != NULL ||
		    (level != NULL && strcmp(level, "0") != 0 && strcmp(level, "1") != 0 && strcmp(level, "off") != 0)) {
			snprintf(m->monitor_why, sizeof m->monitor_why, "`pin PIN 0`, `pin PIN 1`, or `pin PIN off` for "
			         "nothing driving it, and `pin PIN` for what it reads%s; PIN is %s%s",
			         is_stm32l4(b) ? ", z in Standby where nothing holds it" : "",
			         how != NULL ? how : board_pin(b, "", name), is_stm32l4(b) ? ": PC13 is the blue button" : "");
			return fail(error, HULL_ERR_RUNTIME, m->monitor_why);
		}
		if (level != NULL) {
			snprintf(command, sizeof command, "{\"execute\":\"qom-set\",\"arguments\":{\"path\":"
			         "\"%s\",\"property\":\"drive\",\"value\":\"%s=%s\"}}\n", chip_path(b), name,
			         strcmp(level, "off") == 0 ? "" : level);
			if ((wrong = qmp(m, command)) != NULL)
				return fail(error, HULL_ERR_RUNTIME, strstr(wrong, "not found") != NULL ?
				            "a board's pins are driven on hull's newer build of qemu alone: "
				            "`make esp-qemu-lora install-esp-qemu` in hull's source" : wrong);
			snprintf(said, sizeof said, "a %s's %s %s by `pin`", b->name, name,
			         strcmp(level, "off") == 0 ? "let go" : strcmp(level, "1") == 0 ? "driven high" : "driven low");
			host->log(m->core, 6, said);
			return HULL_OK;
		}
		if (!read_property(m, chip_path(b), "pins", said, sizeof said))
			return fail(error, HULL_ERR_RUNTIME, "a board's pins are read on hull's newer build of qemu "
			            "alone: `make esp-qemu-lora install-esp-qemu` in hull's source");
		snprintf(command, sizeof command, "%c=", name[1]);
		if ((at = strstr(said, command)) == NULL)
			return fail(error, HULL_ERR_RUNTIME, "the chip has no such port");
		if ((floats = strchr(said, '|')) != NULL && (floats = strstr(floats, command)) != NULL &&
		    (strtoul(floats + 2, NULL, 16) >> bit & 1u) != 0u)
			snprintf(told, cap, "%s=z\n", name);
		else
			snprintf(told, cap, "%s=%u\n", name,
			         (unsigned)(strtoul(at + 2, NULL, 16) >> bit & 1u));
		return HULL_OK;
	}
	if (!is_esp(b) || (strcmp(b->chip, "esp32") != 0 && strcmp(b->chip, "esp32c3") != 0 &&
	                   strcmp(b->chip, "esp32c6") != 0 && strcmp(b->chip, "esp32s3") != 0 &&
	                   strcmp(b->chip, "esp8266") != 0))
		return fail(error, HULL_ERR_UNSUPPORTED, "`pin` is an ESP32's, C3's, C6's or S3's, an ESP8266's, "
		            "an STM32's, an Arduino's or an MT7628's");
	last = strcmp(b->chip, "esp32s3") == 0 ? 48u : strcmp(b->chip, "esp32") == 0 ? 39u : 31u;
	if (pin != NULL && level == NULL && end != pin && *end == '\0' && number <= last && !is_esp8266(b))
		return read_esp_pin(m, b, number, told, cap, error);
	if (pin == NULL || level == NULL || end == pin || *end != '\0' || number > last ||
	    (strcmp(level, "0") != 0 && strcmp(level, "1") != 0 && strcmp(level, "off") != 0))
		return fail(error, HULL_ERR_RUNTIME, is_esp8266(b) ?
		            "`pin N 0`, `pin N 1`, or `pin N off` for nothing driving it; N from 0 to 16" : last == 48u ?
		            "`pin N 0`, `pin N 1`, or `pin N off` for nothing driving it, and `pin N` for what it is at; N from 0 to 48" : last == 39u ?
		            "`pin N 0`, `pin N 1`, or `pin N off` for nothing driving it, and `pin N` for what it is at; N from 0 to 39" :
		            "`pin N 0`, `pin N 1`, or `pin N off` for nothing driving it, and `pin N` for what it is at; N from 0 to 31");
	snprintf(command, sizeof command, "{\"execute\":\"qom-set\",\"arguments\":{\"path\":"
	         "\"%s\",\"property\":\"drive\",\"value\":\"%lu=%s\"}}\n",
	         strcmp(b->chip, "esp32") == 0 || strcmp(b->chip, "esp32s3") == 0 ? "/machine/soc/gpio" :
	         is_esp8266(b) ? "/machine/soc" : "/machine/gpio", number,
	         strcmp(level, "off") == 0 ? "" : level);
	if ((wrong = qmp(m, command)) != NULL)
		return fail(error, HULL_ERR_RUNTIME, strstr(wrong, "drive") != NULL ?
		            "pins are driven on hull's own build of Espressif's qemu alone: "
		            "`make esp-qemu-lora install-esp-qemu` in hull's source" : wrong);
	return HULL_OK;
}

/* `mco`: what a B-L475E-IOT01A puts out on PA8 (RCC_CFGR's MCOSEL over
 * MCOPRE, hw/arm/stm32l4_io.c): "mco HZ SOURCE", HZ 0 where PA8 is not on
 * AF0 or the source is off, and "(PA8 not on AF0)" where it is not. */
static hull_status read_mco(hull_machine *m, const char *extra, char *told, size_t cap, hull_error *error)
{
	const board  *b = board_named(m->machine_type);
	const char   *command = "{\"execute\":\"qom-get\",\"arguments\":{\"path\":\"/machine/soc\","
	                        "\"property\":\"mco\"}}\n";
	char          said[96] = "";
	char          source[16] = "";
	char          pin[16] = "";
	unsigned long hz = 0u;
	int           good;

	if (b == NULL || strcmp(b->name, "b-l475e-iot01a") != 0)
		return fail(error, HULL_ERR_UNSUPPORTED, "`mco` is a B-L475E-IOT01A's clock output on PA8");
	if (extra != NULL)
		return fail(error, HULL_ERR_RUNTIME, "`mco` takes nothing: it says the rate on PA8 and its source");
	pthread_mutex_lock(&m->monitor_lock);
	good = monitor_say(m, "{\"execute\":\"query-status\"}\n", m->monitor_why, sizeof m->monitor_why) == NULL &&
	       send(m->monitor, command, strlen(command), MSG_NOSIGNAL) == (ssize_t)strlen(command) &&
	       monitor_answer_for(m, m->monitor_why, sizeof m->monitor_why, 5000L, said, sizeof said) == 1;
	pthread_mutex_unlock(&m->monitor_lock);
	if (!good || sscanf(said, "%lu %15s %15s", &hz, source, pin) != 3)
		return fail(error, HULL_ERR_RUNTIME, "an STM32L4's clock output is read on hull's newer build of qemu "
		            "alone: `make esp-qemu-lora install-esp-qemu` in hull's source");
	snprintf(told, cap, "mco %lu Hz %s%s\n", hz, source, strcmp(pin, "af0") == 0 ? "" : " (PA8 not on AF0)");
	return HULL_OK;
}

/* `pwr`: a B-L475E-IOT01A's core voltage range (hw/arm/stm32_parts.c):
 * "pwr range R vosf V lpr L sysclk HZ hclk HZ latency N", then a line
 * "breach KIND COUNT TEXT" for each kind of breach of its limits seen since
 * the emulator started -- SYSCLK, a PLL, FLASH_ACR's wait states or
 * low-power run past what the range allows, or VOS written 0 or 3 --
 * COUNT how often it began and TEXT the last one's values. */
static hull_status read_pwr(hull_machine *m, const char *extra, char *told, size_t cap, hull_error *error)
{
	const board  *b = board_named(m->machine_type);
	const char   *command = "{\"execute\":\"qom-get\",\"arguments\":{\"path\":\"/machine/soc\","
	                        "\"property\":\"pwr\"}}\n";
	char          said[1200] = "";
	unsigned      range = 0u, vosf = 0u, lpr = 0u, latency = 0u;
	unsigned long sysclk = 0u, hclk = 0u;
	size_t        at;
	const char   *next;
	int           good;

	if (b == NULL || strcmp(b->name, "b-l475e-iot01a") != 0)
		return fail(error, HULL_ERR_UNSUPPORTED, "`pwr` is a B-L475E-IOT01A's core voltage range");
	if (extra != NULL)
		return fail(error, HULL_ERR_RUNTIME, "`pwr` takes nothing: it says the core's voltage range "
		            "and what broke its limits");
	pthread_mutex_lock(&m->monitor_lock);
	good = monitor_say(m, "{\"execute\":\"query-status\"}\n", m->monitor_why, sizeof m->monitor_why) == NULL &&
	       send(m->monitor, command, strlen(command), MSG_NOSIGNAL) == (ssize_t)strlen(command) &&
	       monitor_answer_for(m, m->monitor_why, sizeof m->monitor_why, 5000L, said, sizeof said) == 1;
	pthread_mutex_unlock(&m->monitor_lock);
	if (!good || sscanf(said, "%u %u %u %lu %lu %u", &range, &vosf, &lpr, &sysclk, &hclk, &latency) != 6)
		return fail(error, HULL_ERR_RUNTIME, "an STM32L4's voltage range is read on hull's newer build of "
		            "qemu alone: `make esp-qemu-lora install-esp-qemu` in hull's source");
	snprintf(told, cap, "pwr range %u vosf %u lpr %u sysclk %lu hclk %lu latency %u\n", range, vosf, lpr,
	         sysclk, hclk, latency);
	at = strlen(told);
	for (const char *bar = strchr(said, '|'); bar != NULL && at < cap; bar = next) {
		next = strchr(bar + 1, '|');
		snprintf(told + at, cap - at, "breach %.*s\n",
		         (int)(next != NULL ? (size_t)(next - bar - 1) : strlen(bar + 1)), bar + 1);
		at += strlen(told + at);
	}
	return HULL_OK;
}

static hull_status pc_exec(hull_core *core, hull_machine *m, hull_buf spec, hull_stream **out,
                           hull_error *error)
{
	hull_sexpr_doc  doc;
	hull_sexpr_form message;
	hull_sexpr_form argv;
	hull_sexpr_form word;
	hull_stream    *st;
	char           *words[7] = { NULL, NULL, NULL, NULL, NULL, NULL, NULL };
	unsigned        count = 0u;
	int             ends[2];
	int             asked;

	if (hull_sexpr_open(&doc, spec.data, spec.len, HULL_SEXPR_CANONICAL, NULL) == HULL_SEXPR_OK &&
	    hull_sexpr_first(&doc, &message) && hull_access_find(&doc, &message, "argv", &argv)) {
		hull_sexpr_child(&doc, &argv, &word);
		while (count < 6u && hull_sexpr_next(&doc, &word, &word))
			words[count++] = hull_access_text(&doc, &word);
	}
	/* 86Box has no monitor of qemu's to ask; VirtualBox's media and
	 * snapshots are not changed while it runs, its keys and screen are
	 * VBoxManage's. */
	if (m->box && words[0] != NULL && (strcmp(words[0], "change") == 0 ||
	                                   strcmp(words[0], "snapshot") == 0 ||
	                                   (m->box == 1 && (strcmp(words[0], "key") == 0 ||
	                                                    strcmp(words[0], "screen") == 0)))) {
		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		return fail(error, HULL_ERR_UNSUPPORTED, m->box == 1 ?
		            "an 86Box machine's media, keys and screen are its window's" :
		            "a VirtualBox PC's media and snapshots do not change while it runs");
	}
	/* `hull media change`, which asks and is done. */
	if (words[0] != NULL && strcmp(words[0], "change") == 0 && words[1] != NULL) {
		hull_status changed = change_medium(m, words[1], words[2], error);

		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		return changed == HULL_OK ? finished_stream(core, m, out, error) : changed;
	}
	/* `hull snapshot VERB ID NAME`, likewise. */
	if (words[0] != NULL && strcmp(words[0], "snapshot") == 0) {
		hull_status done = words[1] == NULL || words[2] == NULL ?
		                   fail(error, HULL_ERR_RUNTIME, "a snapshot is a verb and a name") :
		                   live_snapshot(m, words[1], words[2], error);

		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		return done == HULL_OK ? finished_stream(core, m, out, error) : done;
	}
	/* `hull key`, `hull type` and `hull screenshot`, likewise. */
	if (words[0] != NULL && (strcmp(words[0], "key") == 0 || strcmp(words[0], "screen") == 0)) {
		hull_status done = words[1] == NULL ?
		                   fail(error, HULL_ERR_RUNTIME, "nothing was given to press or write") :
		                   words[0][0] == 'k' ? (m->box == 2 ? press_vbox(m, words[1], error) :
		                                         press(m, words[1], error)) :
		                   m->box == 2 ? screenshot_vbox(m, words[1], error) :
		                   screenshot(m, words[1], error);

		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		return done == HULL_OK ? finished_stream(core, m, out, error) : done;
	}
	/* `i2c [NAME [WHAT VALUE]]`, and `spi`: the parts on a board's bus. */
	if (words[0] != NULL && (strcmp(words[0], "i2c") == 0 || strcmp(words[0], "spi") == 0)) {
		char        said[I2C_SAID] = "";
		hull_status done = i2c_command(m, words[0][0] == 's', words + 1, said, sizeof said, error);

		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		return done == HULL_OK ? said_stream(core, m, said, out, error) : done;
	}
	/* `onewire [NAME [temperature C|on|off]]`: a board's thermometers. */
	if (words[0] != NULL && strcmp(words[0], "onewire") == 0) {
		char        said[2048] = "";
		hull_status done = onewire_command(m, words + 1, said, sizeof said, error);

		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		return done == HULL_OK ? said_stream(core, m, said, out, error) : done;
	}
	/* `link down|up`: the cable of a board's Ethernet chip pulled out or put
	 * back, as its PHY sees it -- qemu's set_link on the NIC, "MODEL.0". */
	if (words[0] != NULL && strcmp(words[0], "link") == 0) {
		const board *b = board_named(m->machine_type);
		const int    up = words[1] != NULL && strcmp(words[1], "up") == 0;
		const char  *card = b == NULL ? NULL : is_arduino(b) && m->nic != NULL ? m->nic : b->nic;
		char         command[160];
		const char  *wrong;
		hull_status  done = HULL_OK;

		if (card == NULL || esp_chip_card(m) || is_esp8266(b) || is_mt7628(b))
			done = fail(error, HULL_ERR_UNSUPPORTED, "`link` is of a board's Ethernet chip: an Arduino's W5500 or "
			            "ENC28J60, an ESP32's open_eth, an LM3S6965's, an MPS2's or a Malta's card");
		else if ((!up && (words[1] == NULL || strcmp(words[1], "down") != 0)) || words[2] != NULL)
			done = fail(error, HULL_ERR_RUNTIME, "`link down` or `link up`: the board's Ethernet cable out or in");
		else {
			host->log(m->core, 6, up ? "a board's Ethernet link put up by `link up`" :
			          "a board's Ethernet link put down by `link down`");
			snprintf(command, sizeof command, "{\"execute\":\"set_link\",\"arguments\":{\"name\":\"%s.0\","
			         "\"up\":%s}}\n", card, up ? "true" : "false");
			if ((wrong = qmp(m, command)) != NULL)
				done = fail(error, HULL_ERR_RUNTIME, wrong);
		}
		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		return done == HULL_OK ? finished_stream(core, m, out, error) : done;
	}
	/* `boot0 on|off`: an STM32's pin put so and the chip reset, which looks
	 * at it then: the serial loader, or what it wrote. */
	if (words[0] != NULL && strcmp(words[0], "boot0") == 0) {
		const int    on = words[1] != NULL && strcmp(words[1], "on") == 0;
		const char  *wrong;
		hull_status  done = HULL_OK;

		if (!is_stm32_flash(board_named(m->machine_type)))
			done = fail(error, HULL_ERR_UNSUPPORTED, "`boot0` is of an STM32VLDISCOVERY, Blue Pill or B-L475E-IOT01A");
		else if ((!on && (words[1] == NULL || strcmp(words[1], "off") != 0)) || words[2] != NULL)
			done = fail(error, HULL_ERR_RUNTIME, "`boot0 on` or `boot0 off`: where the chip starts, reset now");
		else if ((wrong = qmp(m, on ? "{\"execute\":\"qom-set\",\"arguments\":{\"path\":\"/machine\","
		                              "\"property\":\"boot0\",\"value\":true}}\n" :
		                              "{\"execute\":\"qom-set\",\"arguments\":{\"path\":\"/machine\","
		                              "\"property\":\"boot0\",\"value\":false}}\n")) != NULL ||
		         (wrong = qmp(m, "{\"execute\":\"system_reset\"}\n")) != NULL)
			done = fail(error, HULL_ERR_RUNTIME, wrong);
		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		return done == HULL_OK ? finished_stream(core, m, out, error) : done;
	}
	/* `power_cut N`: the power goes in the Nth program or erase of the
	 * board's flash from now, and comes back. */
	if (words[0] != NULL && strcmp(words[0], "power_cut") == 0) {
		char        *end = NULL;
		long         number = words[1] != NULL ? strtol(words[1], &end, 10) : 0;
		char         command[160];
		const char  *wrong;
		hull_status  done = HULL_OK;

		snprintf(command, sizeof command, "{\"execute\":\"qom-set\",\"arguments\":{\"path\":"
		         "\"/machine\",\"property\":\"flash-cut\",\"value\":%ld}}\n", number);
		if (!flash_cuts(board_named(m->machine_type)) && !arm_pflash_faults(m))
			done = fail(error, HULL_ERR_UNSUPPORTED, "`power_cut N` is of the flash of an ESP32, C3, C6, S3 or "
			            "ESP8266, an STM32VLDISCOVERY, Blue Pill, B-L475E-IOT01A or Arduino, or an arm64 PC given (tuning (pc (seed N)))");
		else if (words[1] == NULL || end == words[1] || *end != '\0' || number < 1 || number > 1000000000L ||
		         words[2] != NULL)
			done = fail(error, HULL_ERR_RUNTIME, "`power_cut N`: the power goes in the Nth program or erase of "
			            "the flash from now");
		else if ((wrong = qmp(m, command)) != NULL)
			done = fail(error, HULL_ERR_RUNTIME, wrong);
		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		return done == HULL_OK ? finished_stream(core, m, out, error) : done;
	}
	/* `flash runaway PAGES [any] [garbage]`: the board's flash programs by
	 * itself now, as in a brownout its reset did not catch -- PAGES pages
	 * from the page it last programmed, or any, with that page's bytes or
	 * garbage. */
	if (words[0] != NULL && strcmp(words[0], "flash") == 0) {
		char        *end = NULL;
		long         pages = words[1] != NULL && words[2] != NULL ? strtol(words[2], &end, 10) : 0;
		int          any = 0;
		int          garbage = 0;
		int          wrong_word = 0;
		char         command[200];
		const char  *wrong;
		hull_status  done = HULL_OK;

		for (unsigned i = 3u; i < count && words[i] != NULL; i++) {
			any |= strcmp(words[i], "any") == 0;
			garbage |= strcmp(words[i], "garbage") == 0;
			wrong_word |= strcmp(words[i], "any") != 0 && strcmp(words[i], "garbage") != 0;
		}
		snprintf(command, sizeof command, "{\"execute\":\"qom-set\",\"arguments\":{\"path\":"
		         "\"/machine\",\"property\":\"flash-runaway\",\"value\":\"%ld%s%s\"}}\n", pages,
		         any ? ":any" : "", garbage ? ":garbage" : "");
		if (!flash_cuts(board_named(m->machine_type)))
			done = fail(error, HULL_ERR_UNSUPPORTED, "`flash runaway` is of the flash of an ESP32, C3, C6, S3 or "
			            "ESP8266");
		else if (words[1] == NULL || strcmp(words[1], "runaway") != 0 || end == words[2] || end == NULL ||
		         *end != '\0' || pages < 1 || pages > 1000000L || wrong_word)
			done = fail(error, HULL_ERR_RUNTIME, "`flash runaway PAGES [any] [garbage]`: the flash programs "
			            "PAGES pages by itself now, from the page it last programmed or any, with its bytes "
			            "or garbage");
		else if ((wrong = qmp(m, command)) != NULL)
			done = fail(error, HULL_ERR_RUNTIME, wrong);
		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		return done == HULL_OK ? finished_stream(core, m, out, error) : done;
	}
	/* `supply dip`: the board's supply sags now, as (supply ...) has it at
	 * random: its brown-out reset catches it where its firmware turned that
	 * on, and else its flash runs away as (flash (runaway ...)) says. */
	if (words[0] != NULL && strcmp(words[0], "supply") == 0) {
		const char  *wrong;
		hull_status  done = HULL_OK;

		/* `supply cycle`: the power off and on, a battery changed, the
		 * board starting again from its reset with its flash as it is --
		 * where damage a dip left in it shows (hull fleet). */
		if (words[1] != NULL && strcmp(words[1], "cycle") == 0 && words[2] == NULL) {
			/* An ESP's emulator makes it a power-on, its reset's cause and
			 * what goes with the power as the chip's own; elsewhere qemu's
			 * reset, as the guest would reset. */
			int power_on = flash_cuts(board_named(m->machine_type));

			host->log(m->core, 6, power_on ? "a board's supply cycled by `supply cycle`: a power-on reset" :
			          "a board's supply cycled by `supply cycle`: it starts again from its reset");
			if ((wrong = qmp(m, power_on ? "{\"execute\":\"qom-set\",\"arguments\":{\"path\":\"/machine\","
			                               "\"property\":\"power-cycle\",\"value\":\"now\"}}\n" :
			                    "{\"execute\":\"system_reset\"}\n")) != NULL)
				done = fail(error, HULL_ERR_RUNTIME, wrong);
		} else if (!flash_cuts(board_named(m->machine_type)))
			done = fail(error, HULL_ERR_UNSUPPORTED, "`supply dip` is of an ESP32, C3, C6, S3 or ESP8266 board");
		else if (words[1] == NULL || strcmp(words[1], "dip") != 0 || words[2] != NULL)
			done = fail(error, HULL_ERR_RUNTIME, "`supply dip`: the board's supply sags below what its chip "
			            "works at, now; `supply cycle`: its power off and on");
		else if ((wrong = qmp(m, "{\"execute\":\"qom-set\",\"arguments\":{\"path\":\"/machine\","
		                         "\"property\":\"supply-dip\",\"value\":\"now\"}}\n")) != NULL)
			done = fail(error, HULL_ERR_RUNTIME, wrong);
		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		return done == HULL_OK ? finished_stream(core, m, out, error) : done;
	}
	/* `adc N LEVEL`, 0 to 4095, or a sine or a counter: what an input of the
	 * ADC converts to. */
	if (words[0] != NULL && strcmp(words[0], "adc") == 0) {
		hull_status done = drive_adc(m, words + 1, error);

		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		return done == HULL_OK ? finished_stream(core, m, out, error) : done;
	}
	/* `dac`: what the DACs put on their pins. */
	if (words[0] != NULL && strcmp(words[0], "dac") == 0) {
		char        said[200] = "";
		hull_status done = read_dac(m, words + 1, said, sizeof said, error);

		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		return done == HULL_OK ? said_stream(core, m, said, out, error) : done;
	}
	/* `can errors 5`: what its CAN bus's wire does to a board. */
	if (words[0] != NULL && (strcmp(words[0], "can") == 0 || strcmp(words[0], "can2") == 0)) {
		char        said[200] = "";
		hull_status done = can_wire(m, words, said, sizeof said, error);

		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		return done != HULL_OK ? done : said[0] != '\0' ? said_stream(core, m, said, out, error) :
		       finished_stream(core, m, out, error);
	}
	/* `touch PIN on`: a finger on a pad. */
	if (words[0] != NULL && strcmp(words[0], "touch") == 0) {
		hull_status done = touch_pad(m, words + 1, error);

		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		return done == HULL_OK ? finished_stream(core, m, out, error) : done;
	}
	/* `usb LINE`: what the scripted host on a board's USB does next, and
	 * what the device did, a line. */
	if (words[0] != NULL && strcmp(words[0], "usb") == 0) {
		char        said[USB_ANSWER + 1u] = "";
		hull_status done = usb_command(m, words + 1, said, sizeof said, error);

		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		return done == HULL_OK ? said_stream(core, m, said, out, error) : done;
	}
	/* `mco`: a B-L475E-IOT01A's clock output on PA8, its rate and source. */
	if (words[0] != NULL && strcmp(words[0], "mco") == 0) {
		char        told[160] = "";
		hull_status done = read_mco(m, words[1], told, sizeof told, error);

		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		return done == HULL_OK ? said_stream(core, m, told, out, error) : done;
	}
	/* `pwr`: a B-L475E-IOT01A's core voltage range and its breaches. */
	if (words[0] != NULL && strcmp(words[0], "pwr") == 0) {
		char        told[1400] = "";
		hull_status done = read_pwr(m, words[1], told, sizeof told, error);

		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		return done == HULL_OK ? said_stream(core, m, told, out, error) : done;
	}
	/* `buses`: an STM32L475's SPI and I2C as its firmware set them. */
	if (words[0] != NULL && strcmp(words[0], "buses") == 0 && words[1] == NULL) {
		char        told[1400] = "";
		hull_status done = read_buses(m, told, sizeof told, error);

		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		return done == HULL_OK ? said_stream(core, m, told, out, error) : done;
	}
	/* `pulses N`: what an ESP32's remote control sent out on a pin, and
	 * `pulses N send FRAME`, what one hears, or `pulses N clock HZ`. */
	if (words[0] != NULL && strcmp(words[0], "pulses") == 0) {
		char       *told = NULL;
		const int   clocked = words[1] != NULL && words[2] != NULL && strcmp(words[2], "clock") == 0;
		hull_status done = clocked || (words[1] != NULL && words[2] != NULL && strcmp(words[2], "send") == 0)
		                       ? send_pulses(m, words[1], clocked, words + 3, error)
		                       : read_pulses(m, words[1], &told, error);

		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		if (done == HULL_OK)
			done = said_stream(core, m, told != NULL ? told : "", out, error);
		free(told);
		return done;
	}
	/* `sound`: what an ESP32's I2S is doing. */
	if (words[0] != NULL && strcmp(words[0], "sound") == 0 && words[1] == NULL) {
		char        told[4096] = "";
		hull_status done = read_sound(m, told, sizeof told, error);

		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		return done == HULL_OK ? said_stream(core, m, told, out, error) : done;
	}
	/* `pin N 0`, `1` or `off`: an ESP32's pin as a button or a sensor on the
	 * board would drive it, which is also what wakes it from sleep. */
	if (words[0] != NULL && strcmp(words[0], "pin") == 0) {
		char        told[96] = "";
		hull_status done = drive_pin(m, words[1], words[2], told, sizeof told, error);

		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		return done == HULL_OK ? said_stream(core, m, told, out, error) : done;
	}
	asked = words[0] != NULL && strcmp(words[0], "console") == 0;
	/* `console 2` is the second serial port, `console 1` the first's
	 * name in full; counted as the ports are, whatever the board calls
	 * them -- an MPS2's UART1, an STM32's USART2, a PC's COM2. */
	if (asked && words[1] != NULL && strcmp(words[1], "1") != 0) {
		int second = strcmp(words[1], "2") == 0 && words[2] == NULL;

		for (unsigned i = 0u; i < count; i++)
			free(words[i]);
		if (!second)
			return fail(error, HULL_ERR_UNSUPPORTED, "`console` takes the serial port's "
			            "number, 1 or 2, and nothing else");
		return join_second(core, m, out, error);
	}
	for (unsigned i = 0u; i < count; i++)
		free(words[i]);
	if (!asked)
		return fail(error, HULL_ERR_UNSUPPORTED, "nothing of hull's runs in a pc machine to run a "
		            "command: `console` is its serial port, the one thing there is");
	if ((st = calloc(1u, sizeof *st)) == NULL)
		return fail(error, HULL_ERR_INTERNAL, "out of memory");
	if (pipe2(ends, O_CLOEXEC) != 0 || fcntl(ends[1], F_SETFL, O_NONBLOCK) != 0) {
		free(st);
		return fail(error, HULL_ERR_RUNTIME, "a pipe for the console could not be made");
	}
	st->machine = m;
	st->core    = core;
	st->from    = ends[0];
	st->to      = ends[1];
	st->socket  = -1;
	pthread_mutex_lock(&m->lock);
	if (m->done || m->console != NULL || m->input < 0) {
		int gone = m->done;
		int early = m->input < 0;

		pthread_mutex_unlock(&m->lock);
		close(ends[0]);
		close(ends[1]);
		free(st);
		return gone ? fail(error, HULL_ERR_GONE, "the machine is not running") :
		       fail(error, HULL_ERR_BUSY, early ? "the machine's media are still being made" :
		            "the serial port has a console joined to it already");
	}
	m->console = st;
	pthread_mutex_unlock(&m->lock);
	if (pthread_create(&st->thread, NULL, deliver_console, st) != 0) {
		end_console(m);
		pthread_mutex_lock(&m->lock);
		m->console = NULL;
		pthread_mutex_unlock(&m->lock);
		close(ends[0]);
		free(st);
		return fail(error, HULL_ERR_INTERNAL, "the console's thread could not start");
	}
	*out = st;
	return HULL_OK;
}

/* A dial's connection, to its end, then the stream's. */
static void *deliver_socket(void *arg)
{
	hull_stream *st = arg;
	uint8_t      buffer[16384];
	ssize_t      n;

	while ((n = read(st->socket, buffer, sizeof buffer)) > 0 || (n < 0 && errno == EINTR))
		if (n > 0)
			host->on_data(st->core, st, 1, buffer, (size_t)n);
	host->on_exit(st->core, st->machine, st, 0, 0);
	return NULL;
}

/* A connection to the forward of guest port `port`: a descriptor, or -1. */
static int dial_forward(const hull_machine *m, unsigned port)
{
	for (unsigned i = 0u; i < m->port_count; i++) {
		struct sockaddr_in at;
		int                fd;

		if (m->port_guest[i] != port || m->port_udp[i])
			continue;
		memset(&at, 0, sizeof at);
		at.sin_family = AF_INET;
		at.sin_port   = htons((uint16_t)m->port_host[i]);
		if (inet_pton(AF_INET, m->address, &at.sin_addr) != 1 ||
		    (fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0)
			return -1;
		if (connect(fd, (struct sockaddr *)&at, sizeof at) == 0)
			return fd;
		close(fd);
	}
	return -1;
}

/* The host's sshd on one end of a new socket, `sshd -i`, as inetd would
 * run it: the other end, or -1. The user's own, so it logs in the user
 * alone, and its configuration is the door's. */
static int open_door(const hull_machine *m, pid_t *child)
{
	int  pair[2];
	char conf[4400];

	snprintf(conf, sizeof conf, "%s/door.conf", m->ssh_dir);
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0)
		return -1;
	*child = fork();
	if (*child < 0) {
		close(pair[0]);
		close(pair[1]);
		return -1;
	}
	if (*child == 0) {
		int null = open("/dev/null", O_WRONLY);

		if (null < 0 || dup2(pair[1], 0) < 0 || dup2(pair[1], 1) < 0 || dup2(null, 2) < 0 ||
		    setsid() < 0)
			_exit(126);
		close_range(3u, ~0u, 0);
		execl(m->sshd, m->sshd, "-i", "-f", conf, (char *)NULL);
		_exit(127);
	}
	close(pair[1]);
	return pair[0];
}

/* One of the machine's ports, as a stream: a forward of qemu's where it
 * has one, the guest's own server being the natural one to reach, and
 * port 22 otherwise the door where the machine has one. */
static hull_status pc_dial(hull_core *core, hull_machine *m, uint16_t port, hull_stream **out,
                           hull_error *error)
{
	hull_stream *st;
	pid_t        child = 0;
	int          fd = dial_forward(m, port);

	if (fd < 0 && port == 22u && m->ssh_dir != NULL)
		fd = open_door(m, &child);
	if (fd < 0)
		return fail(error, HULL_ERR_GONE, port == 22u ?
		            "this machine has no door: (ssh true), or a port forwarded to its own sshd" :
		            "nothing is forwarded to that port of the machine");
	if ((st = calloc(1u, sizeof *st)) == NULL) {
		close(fd);
		return fail(error, HULL_ERR_INTERNAL, "out of memory");
	}
	st->machine = m;
	st->core    = core;
	st->socket  = fd;
	st->child   = child;
	st->from    = -1;
	st->to      = -1;
	if (pthread_create(&st->thread, NULL, deliver_socket, st) != 0) {
		close(fd);
		if (child > 0) {
			kill(child, SIGKILL);
			waitpid(child, NULL, 0);
		}
		free(st);
		return fail(error, HULL_ERR_INTERNAL, "the connection's thread could not start");
	}
	*out = st;
	return HULL_OK;
}

/* After input for a qemu board's UART, its main loop woken by a word to
 * QMP. qemu stops watching the serial port's descriptor while the UART
 * cannot take a byte -- before the firmware has turned its receiver on --
 * and looks again only when something wakes the loop; the AVR's USART
 * does not, on its receiver turned on. So a firmware that polls, rather
 * than reading the data register once at its start, heard nothing typed
 * on qemu 10.0 with -nodefaults, which takes away the user network whose
 * timers woke the loop otherwise. Measured by test/board/echo_avr.c:
 * nothing received, and every byte once the monitor was spoken to. */
static void wake_board(hull_machine *m)
{
	static const char command[] = "{\"execute\":\"query-status\"}\n";
	const board      *b = board_named(m->machine_type);
	char              why[256];
	int               ready;

	if (b == NULL || strncmp(b->emulator, "qemu-", 5u) != 0)
		return;
	pthread_mutex_lock(&m->lock);
	ready = !m->done && m->monitor >= 0;
	pthread_mutex_unlock(&m->lock);
	if (!ready)
		return;
	pthread_mutex_lock(&m->monitor_lock);
	(void)monitor_say(m, command, why, sizeof why);
	pthread_mutex_unlock(&m->monitor_lock);
}

/* Input for COM1: it goes to qemu's stdin, which the port reads. */
static hull_status pc_stream_write(hull_core *core, hull_stream *st, const uint8_t *data,
                                   size_t length, hull_error *error)
{
	int to = st->socket >= 0 ? st->socket : st->second ? st->machine->serial2 :
	         st->machine->input;

	(void)core;
	while (length > 0u) {
		ssize_t n = send(to, data, length, MSG_NOSIGNAL);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return fail(error, HULL_ERR_GONE, "the machine is not running");
		data += n;
		length -= (size_t)n;
	}
	if (st->socket < 0)
		wake_board(st->machine);
	return HULL_OK;
}

/* A client's input ending ends nothing: what it typed may still answer. */
static hull_status pc_stream_eof(hull_core *core, hull_stream *st, hull_error *error)
{
	(void)core;
	(void)error;
	if (st->socket >= 0)
		shutdown(st->socket, SHUT_WR);
	return HULL_OK;
}

static hull_status pc_stream_close(hull_core *core, hull_stream *st, hull_error *error)
{
	hull_machine *m = st->machine;

	(void)core;
	(void)error;
	if (st->socket >= 0) {
		shutdown(st->socket, SHUT_RDWR);
		pthread_join(st->thread, NULL);
		close(st->socket);
		if (st->child > 0) {
			kill(st->child, SIGTERM);
			waitpid(st->child, NULL, 0);
		}
		free(st);
		return HULL_OK;
	}
	if (st->second) {
		close(st->to);
		pthread_join(st->thread, NULL);
		pthread_mutex_lock(&m->lock);
		m->console2 = NULL;
		pthread_mutex_unlock(&m->lock);
		close(st->from);
		free(st);
		return HULL_OK;
	}
	end_console(m);
	pthread_join(st->thread, NULL);
	pthread_mutex_lock(&m->lock);
	m->console = NULL;
	pthread_mutex_unlock(&m->lock);
	close(st->from);
	free(st);
	return HULL_OK;
}

static hull_status pc_pause(hull_core *core, hull_machine *m, int paused, hull_error *error)
{
	int gone;

	(void)core;
	pthread_mutex_lock(&m->lock);
	gone = m->done || m->pid <= 0 || kill(m->pid, paused ? SIGSTOP : SIGCONT) != 0;
	if (!gone)
		m->paused = paused;
	pthread_mutex_unlock(&m->lock);
	return gone ? fail(error, HULL_ERR_GONE, "the machine is not running") : HULL_OK;
}

static hull_status pc_stats(hull_core *core, hull_machine *m, hull_buf *out, hull_error *error)
{
	static unsigned char encoded[128];
	hull_usage           usage;
	int                  ok;

	(void)core;
	memset(&usage, 0, sizeof usage);
	pthread_mutex_lock(&m->lock);
	ok = !m->done && m->pid > 0 && hull_usage_add(m->pid, &usage) != 0;
	pthread_mutex_unlock(&m->lock);
	if (!ok)
		return fail(error, HULL_ERR_GONE, "the machine is not running");
	out->data = encoded;
	out->len  = hull_usage_encode(&usage, encoded, sizeof encoded);
	return out->len == 0u ? fail(error, HULL_ERR_INTERNAL, "stats do not fit") : HULL_OK;
}

#define MALTA_NOTE "MIPS's Malta, a 24Kf with 128 MB, malta big endian and maltael little, booted from an ELF, " \
                   "the image: source; its own UART, the third, the machine's serial port, and the first " \
                   "`console 2`"
#define BOARD_NOTE "a microcontroller board, booted from its firmware, the image: source; " \
                   "its first UART the machine's serial port, its console"
#define ESP8266_NOTE "an ESP8266 on hull's build of Espressif's qemu (make esp-qemu-lora), booted from its " \
                     "firmware, the image: source, from flash 0; its UART0 the machine's serial port, its WiFi on " \
                     "(network nat) or a segment. Its boot ROM is fetched by hull esp fetch into ~/.local/share/hull/esp8266-rom.bin: " \
                     "without it only firmware that calls none of it runs"
#define ESP_NOTE "an Espressif chip on Espressif's qemu (hull esp fetch), booted from its " \
                 "firmware, the image: source, a whole flash image; its UART0 the machine's " \
                 "serial port, its console; no radio"

/* Not const: (firmware hal9001) is refused at plan where its ROM is not
 * installed (hull_engine_qemu_pc()). */
#define HAL9001_NOTE \
	"hal9001's PC firmware in SeaBIOS's place, on pc or q35: an image: kernel by -kernel, or the " \
	"first disk's EFI system partition by its limine.conf, as a bootable export writes it, its " \
	"disks virtio; no CDs, floppies, sticks, BIOS services or option ROMs, so no screen until " \
	"the guest's own driver"
static hull_cap_entry entries[] = {
	{ "source.media.overlay", HULL_SUP_NATIVE,
	  "the firmware boots the drive named; a disk's or floppy's writes are a snapshot thrown "
	  "away with the machine", NULL },
	{ "source.media.direct",  HULL_SUP_NATIVE,
	  "the firmware boots the drive named; a disk's or floppy's writes land in its image: file",
	  NULL },
	{ "source.image.overlay", HULL_SUP_NATIVE,
	  "attached: the image is the first disk and boots, its writes a snapshot thrown away "
	  "with the machine", NULL },
	{ "source.image.direct",  HULL_SUP_NATIVE,
	  "attached: the image is the first disk and boots, its writes landing in it", NULL },
	{ "projection.bind",    HULL_SUP_NATIVE,   "nothing projected: the media are the machine's",
	  NULL },
	{ "writeback.none",     HULL_SUP_NATIVE,   NULL, NULL },
	{ "media",              HULL_SUP_NATIVE,
	  "a drive each: disks and CD-ROMs on IDE, four between them, and two floppy drives", NULL },
	{ "media.dir",          HULL_SUP_EMULATED,
	  "the collection reassembled, its hash held, into an unnamed file its writes go with, or "
	  "under (mutable direct) taken apart into the collection again at power-off; a "
	  "CD-ROM's tree alone made an ISO; a raw dump's audio tracks and quirks not given, qemu "
	  "reading a disc by its 2048-byte sectors", NULL },
	{ "media.size",         HULL_SUP_EMULATED,
	  "a disk collection served that large by NBD, zeros after its files; the guest grows its "
	  "own partition into the room, and under (mutable direct) the collection takes the "
	  "larger disk back", NULL },
	{ "media.model",        HULL_SUP_NATIVE,
	  "what a disk's ATA IDENTIFY answers, 40 characters at most, on qemu's x86 PC: a system "
	  "copied from a real machine finds it as /dev/disk/by-id/ata-MODEL_SERIAL", NULL },
	{ "media.serial",       HULL_SUP_NATIVE,
	  "the disk's serial number, 20 characters at most, as its IDENTIFY answers it", NULL },
	{ "wake.lan",           HULL_SUP_NATIVE,
	  "qemu's x86 PC: once its guest powers off, qemu holds it, off, and a Wake-on-LAN magic "
	  "packet for one of its segment NICs powers it on, as its button would -- its firmware "
	  "and its own disks again, a guest that hibernated resuming as on a PC; one asleep in S3 "
	  "is woken by it too", NULL },
	{ "wake.rtc",           HULL_SUP_NATIVE,
	  "qemu's x86 PC: once its guest powers off, the alarm it set on its CMOS clock "
	  "(`rtcwake -m no`) powers it on, as a PC's firmware does", NULL },
	{ "media.image",        HULL_SUP_NATIVE,
	  "raw, qcow2, vmdk, vhd, vhdx or vdi, by its first bytes", NULL },
	{ "media.tar",          HULL_SUP_EMULATED,
	  "committed to the store as a tar: source is, its checkout taken as a dir: collection", NULL },
	{ "media.pack",         HULL_SUP_EMULATED,
	  "read into the store as a pack: source is, its checkout taken as a dir: collection", NULL },
	{ "network.none",       HULL_SUP_NATIVE,   "a PC with no network card", NULL },
	{ "network.nat",        HULL_SUP_NATIVE,
	  "qemu's own user network, a card of (tuning (pc (nic ...))), ne2k_pci by default, DHCP "
	  "at 10.0.2.2; none unless asked for", NULL },
	{ "ssh",                HULL_SUP_EMULATED,
	  "the host's OpenSSH in front of the machine's first serial port: a terminal on whatever "
	  "console the system has there, the machine's name and host key the same; no sftp, no "
	  "forwarding, no exit status of what is typed, one at a time, and the user logs in as "
	  "the host's user. A port forwarded to the guest's own sshd goes first, whole. Refused "
	  "where the host has no sshd", NULL },
	{ "lines",              HULL_SUP_NATIVE,
	  "a 16550 for each, COM2 to COM4, COM1 being the console, its port given or the lowest "
	  "free, on the core's relay: two machines on a line are a null-modem cable, and anything "
	  "else joins by the line's socket (hull line NAME); an x86 PC's", NULL },
	{ "segments",           HULL_SUP_NATIVE,
	  "a card on each, of (tuning (pc (nic ...))), beside any (network nat), its address the "
	  "guest's own to set, nothing of hull's running there to give it one", NULL },
	{ "impair",             HULL_SUP_NATIVE,   "in the core's switch", NULL },
	{ "tamper",             HULL_SUP_NATIVE,   "in the core's switch", NULL },
	{ "ports",              HULL_SUP_NATIVE,
	  "qemu's forwards from the machine's address, with (network nat), to whatever the guest's "
	  "own stack answers", NULL },
	{ "display.window",     HULL_SUP_NATIVE,
	  "qemu's SDL window on the X display the run was given", NULL },
	{ "display.vnc",        HULL_SUP_NATIVE,
	  "the screen, keyboard and mouse by VNC at the machine's address, port 5900, with no "
	  "password: any local user can connect, as to its ports", NULL },
	{ "devices.pci",        HULL_SUP_NATIVE,
	  "vfio-pci: a card of the host's itself, a GPU among them, bound to vfio-pci with its whole "
	  "group; the guest's memory pinned for its DMA", NULL },
	{ "display.local",      HULL_SUP_NATIVE,
	  "the screen, keyboard and mouse in hull-gui by qemu's D-Bus display, this host only, "
	  "its frames shared", NULL },
	{ "memory",             HULL_SUP_NATIVE,   "a PC's or a Malta's RAM; an ESP32's or ESP32-S3's PSRAM", NULL },
	{ "stop_grace",         HULL_SUP_NATIVE,
	  "a PC's power button pressed, its guest given the grace to act on it, then TERM; a "
	  "board's or a Mac's TERM, then KILL after it", NULL },
	{ "cpus",               HULL_SUP_NATIVE,   NULL, NULL },
	{ "pc.pointer.ps2",    HULL_SUP_NATIVE, "a PS/2 mouse, moved by deltas: hull-gui's screen "
	  "captures it, Right Ctrl releasing", NULL },
	{ "pc.pointer.tablet", HULL_SUP_NATIVE, "a USB tablet on a UHCI of its own, the pointer where "
	  "the viewer's is, nothing captured", NULL },
	{ "pc.sound.none",  HULL_SUP_NATIVE, NULL, NULL },
	{ "pc.sound.sb16",  HULL_SUP_NATIVE, "a Sound Blaster 16", NULL },
	{ "pc.sound.adlib", HULL_SUP_NATIVE, "an AdLib's OPL2", NULL },
	{ "pc.sound.gus",   HULL_SUP_NATIVE, "a Gravis Ultrasound", NULL },
	{ "pc.sound.es1370", HULL_SUP_NATIVE, "an AudioPCI", NULL },
	{ "pc.sound.ac97",  HULL_SUP_NATIVE, "AC'97", NULL },
	{ "pc.sound.hda",   HULL_SUP_NATIVE, "Intel HD Audio", NULL },
	{ "pc.firmware.bios", HULL_SUP_NATIVE, "qemu's SeaBIOS", NULL },
	{ "pc.firmware.uefi", HULL_SUP_NATIVE, "OVMF, with no variable store", NULL },
	{ "pc.firmware.uefi-secure", HULL_SUP_NATIVE,
	  "OVMF's secure-boot build under SMM, its variables enrolled with Microsoft's keys, the "
	  "machine's own copy", NULL },
	{ "pc.firmware.hal9001", HULL_SUP_NATIVE, HAL9001_NOTE, NULL },
	{ "pc.tpm", HULL_SUP_EMULATED,
	  "a TPM 2.0 in software, swtpm's, CRB on q35 and TIS on pc", NULL },
	{ "pc.initrd.path", HULL_SUP_NATIVE,
	  "a malta's or a linkit-smart-7688's, with a Linux kernel its image: source", NULL },
	{ "pc.append.path", HULL_SUP_NATIVE, "that kernel's command line", NULL },
	{ "pc.dtb.path",    HULL_SUP_NATIVE,
	  "a linkit-smart-7688's Linux's device tree, given it by the UHI convention, the initrd and the "
	  "command line in its /chosen", NULL },
	{ "audio.log",      HULL_SUP_NATIVE,
	  "each sound source -- the PC's speaker, an OPL's FM, the card -- a device of its own, logged as it plays: "
	  "when it begins and ends, a tone's frequency, silence, its level, close to when it happens", NULL },
	{ "audio.record",   HULL_SUP_NATIVE,   "each stream of each source kept as a WAV file of its own", NULL },
	{ "pc.supply",      HULL_SUP_EMULATED,
	  "a board's supply dipping below what its chip works at, at random, on average every (dip_every ...), the "
	  "machine's own time, the same for the same seed: the board's brown-out reset catches a dip where its "
	  "firmware turned it on (an ESP32's), and of the rest (runaway_percent ...) run its flash away and "
	  "(ram_percent ...) flip bits of its RAM (an ESP32's DRAM)", NULL },
	{ "pc.flash",       HULL_SUP_EMULATED,
	  "what is wrong with an ESP board's flash from power-on: (worn ...) sectors whose erase leaves bits clear "
	  "and whose program leaves bits set, (flips ...) sectors with bits lost while it was off; as the chip "
	  "would, whatever reads or writes it", NULL },
	{ "pc.nand",        HULL_SUP_EMULATED,
	  "a W25N01GV SPI NAND on an ESP32's SPI2, CS on GPIO 15, as ESP-IDF's spi_nand_flash drives it: its "
	  "(image ...) or erased; its ECC correcting a bit in each 528 bytes and saying so; (bad ...) blocks its "
	  "factory marked, (worn ...) blocks whose erase or program fails, (flips ...) blocks with bits lost "
	  "while it was off", NULL },
	{ "pc.slow_clock",  HULL_SUP_EMULATED,
	  "an Espressif chip's slow oscillator at that percentage of its nominal rate, and the timer group's calibration "
	  "(an ESP8266's RTC clock calibration) saying so: a firmware that does not measure it keeps wrong time, as on "
	  "most chips", NULL },
	{ "pc.efuse.path",  HULL_SUP_EMULATED,
	  "what an Espressif chip has burned, from a file of its read registers: keys, their purposes, secure boot and "
	  "flash encryption as its ROM and its cache go by them; the file itself burned under (mutable direct), else a "
	  "copy; a MAC of zeros is given the machine's", NULL },
	{ "pc.usb.host",    HULL_SUP_EMULATED,
	  "the USB of a Blue Pill, after RM0008 23, or the USB OTG of a B-L475E-IOT01A or an ESP32-S3, a DWC2 core in device mode, after RM0351 47 and hal9001's "
	  "model of it, the S3's PHY, wrap and matrix as ESP-IDF works them, with a host "
	  "on its bus driven a line at a time by `hull exec ID -- usb`: reset, SETUP, IN and OUT tokens, VBUS, "
	  "suspend and resume, each answered with what the device did; SOFs each 1 ms; not a host's own USB "
	  "stack", NULL },
	{ "pc.hse",         HULL_SUP_EMULATED,
	  "a crystal of that many Hz on a B-L475E-IOT01A's HSE, which comes with none: HSEON makes HSERDY and the "
	  "clock, from which the main PLL can lock; without it HSERDY stays 0", NULL },
	{ "pc.boot0",       HULL_SUP_EMULATED,
	  "an STM32's BOOT0 pin on: it starts in a serial loader that speaks ST's AN3155 on its USART1 and works its "
	  "flash by its controller; written from that note, not ST's own", NULL },
	{ "pc.stop",        HULL_SUP_NATIVE,
	  "a board's stop sends that byte to its first UART and waits, for the grace, until it says that line; "
	  "then its emulator is ended", NULL },
	{ "pc.power_cut",   HULL_SUP_EMULATED,
	  "the power goes in the middle of that program or erase of the board's flash, each bit of it changed "
	  "already or not, and comes back: the board starts again from its reset", NULL },
	{ "pc.seed",        HULL_SUP_NATIVE,
	  "what a board's chance runs from: which bits a power cut leaves, which a flip takes, when its supply dips; "
	  "drawn and said where its faults ask for chance and none is given", NULL },
	{ "pc.icount",      HULL_SUP_NATIVE,
	  "a board's clock counts its instructions, 2^N ns each, and waits for wall time where it is ahead: "
	  "its delays and watchdogs hold on a loaded host", NULL },
	{ "pc.i2c",         HULL_SUP_EMULATED,
	  "sensors, a clock, an EEPROM and a display on the board's first I2C controller, or an ESP8266's pins 4 "
	  "(data) and 5 (clock), or an STM32F1's I2C1 and I2C2 or an "
	  "STM32L475's I2C1 to I2C3, or an Arduino's SDA and SCL, by their datasheets' registers; their readings are set by `hull exec ID -- i2c`, "
	  "and the EEPROM begins erased each run", NULL },
	{ "pc.spi",         HULL_SUP_EMULATED,
	  "a magnet's angle sensor on an STM32L475's SPI1 to SPI3, by its datasheet's frames, its angle and speed set by "
	  "`hull exec ID -- spi`; and a colour display on an ESP32's, C3's, C6's or S3's, an ST7789 or ILI9341, written by "
	  "its commands and seen by `hull screenshot`: it is not read, and has no partial or idle mode; or an SSD1680 "
	  "e-paper in black and white, its two memories and its refreshes by them, as long as BUSY says; and an SD card on an "
	  "Arduino's, STM32's or ESP's, of an image or of zeros, in SPI mode by its specification, its CRCs checked and "
	  "its busy times kept; not its password or its write protection; and on an ESP32's or S3's SDMMC pins qemu's own, of a "
	  "size that is a power of two, with no faults", NULL },
	{ "pc.onewire",     HULL_SUP_EMULATED,
	  "thermometers, DS18B20, DS1822 and DS18S20, on any pin of an ESP32, C3, C6, S3, ESP8266, STM32L475 or Arduino, "
	  "the line pulled up, by their datasheets' slots and commands, each with a supply of its own; `hull exec ID -- "
	  "onewire` sets their temperatures and unplugs them", NULL },
	{ "pc.wifi",        HULL_SUP_EMULATED,
	  "an access point inside the emulator beside the WiFi of an ESP32, C3, C6, S3 or ESP8266, open or WPA2, on the "
	  "machine's network, and an ESP32's or C3's WPA3 by SAE (security wpa3 or transition), an ESP32's, C3's, C6's "
	  "and S3's frames sealed by CCMP with the keys their drivers put in the MAC's key table, the ESP8266's not "
	  "encrypted; or (air NAME), an ESP32's, C3's, C6's or S3's station on a hull air with the vms' radios, "
	  "joining their open, WPA2, "
	  "WPA3 and OWE access points by its frames, CCMP as a chip's, management frames protected", NULL },
	{ "bluetooth.air",  HULL_SUP_EMULATED,
	  "an ESP32's, C3's or S3's Bluetooth LE controller by its registers, its firmware's link layer driving it, on "
	  "the named air with the vms' controllers and the other boards': advertising, scanning, connections and "
	  "encryption, heard by the air's table; on Espressif's qemu built with hull's patch", NULL },
	{ "pc.lora.path", HULL_SUP_EMULATED,
	  "an SX1276 LoRa radio on a Heltec WiFi LoRa 32, a TTGO LoRa32 or a LilyGO T3-S3, or an SX1262 "
	  "on a Heltec V3, on the named air with every other radio on it: heard by the distance where "
	  "hull air NAME place puts the boards, lost below the receiver's sensitivity, its RSSI and SNR "
	  "as heard; packets overlapping at a receiver on one channel lost there unless one is 6 dB the stronger; "
	  "the SX1276 in LoRa, FSK or OOK packet mode, the SX1262 in LoRa or GFSK, the two chips hearing each "
	  "other in either; its time on air kept, DIO0 read or "
	  "interrupting; on Espressif's qemu "
	  "built with hull's patch (make esp-qemu-lora)", NULL },
	{ "pc.cc1101.path", HULL_SUP_EMULATED,
	  "a TI CC1101 on an ESP32's VSPI, CS on GPIO 5, GDO0 on 2 and GDO2 on 4 as the SmartRC CC1101 library "
	  "wires it, on the named LoRa/FSK air: its registers, strobes, status, FIFOs and MARCSTATE, 2-FSK, "
	  "GFSK or OOK, fixed or variable length, its CRC, address check and appended RSSI and LQI; heard by "
	  "distance as the SX1276s are and hearing them in FSK at the same frequency, bitrate, deviation and "
	  "sync word, its CRC the SX1276's IBM one; on Espressif's qemu built with hull's patch", NULL },
	{ "pc.speaker.path", HULL_SUP_EMULATED,
	  "a WAV file of what an ESP32's, C3's, C6's or S3's I2S sends a converter of Philips framing, at the "
	  "rate its dividers make, from the start to the stop, silence in it too, where the clock, the select "
	  "and the data reach pins; a stream at another rate, or another port's, goes to FILE-2.wav and so on", NULL },
	{ "pc.microphone.silence", HULL_SUP_NATIVE, "zeros in every slot", NULL },
	{ "pc.microphone.tone", HULL_SUP_EMULATED, "440 Hz at half scale in the I2S's left slot", NULL },
	{ "pc.microphone.path", HULL_SUP_EMULATED,
	  "a WAV file, 16-bit PCM, mono in the I2S's left slot or stereo in both, at the top of the slot in "
	  "Philips framing, from its beginning at each start of the receiver and played round", NULL },
	{ "pc.can.path", HULL_SUP_EMULATED,
	  "the CAN controller of an ESP32, C3, C6, S3, STM32F103 or STM32L475, or an MCP2515 on an Arduino Uno's SPI, select on "
	  "pin 10, INT on 2, its crystal (can_crystal HZ) or 16 MHz, on the named bus of the core's, with every other on it and "
	  "`hull can NAME`: each frame takes its bits' time by the controller's own timing and wants an "
	  "acknowledgement, the error counts, error passive and bus-off as the controller has them, and errors "
	  "and a short circuit made by `hull exec ID -- can`; no arbitration between machines, whose frames go in "
	  "the order they end, and no transceiver; on Espressif's qemu built "
	  "with hull's patch (make esp-qemu-lora)", NULL },
	{ "pc.can_crystal", HULL_SUP_EMULATED, "the crystal of an Arduino's MCP2515, which its bit rate is made of", NULL },
	{ "pc.can2.path", HULL_SUP_EMULATED, "the ESP32-C6's second CAN controller, as can", NULL },
	{ "pc.nrf24.path", HULL_SUP_EMULATED,
	  "a Nordic nRF24L01+ on an ESP32's or ESP32-DevKitC's VSPI, wired as RF24's examples have it -- CSN "
	  "on GPIO 5, CE on 4, IRQ on 16 -- on the named air, the LoRa radios' kind, by distance: its SPI "
	  "commands and registers, three-deep FIFOs, Enhanced ShockBurst's addresses and six pipes, "
	  "auto-acknowledge with retransmission (ARD, ARC, MAX_RT), ack payloads, dynamic payload length and "
	  "no-ack packets at 250 kbit/s, 1 or 2 Mbit/s on RF_CH; heard above -94, -85 or -82 dBm by its rate at "
	  "the power its RF_SETUP sends at, RPD above -64; packets overlapping on one channel and rate lost "
	  "unless 6 dB the stronger; the wait for an ACK ARD and 50 ms for the air between emulators; "
	  "on Espressif's qemu built with hull's patch (make esp-qemu-lora)", NULL },
	{ "place", HULL_SUP_EMULATED,
	  "where the core puts the board on its airs before it runs, each frame weighed by the "
	  "distance to every other placed radio; hull air NAME place later moves it", NULL },
	{ "pc.boot_key", HULL_SUP_NATIVE,
	  "Enter pressed by qemu's monitor once a second for the seconds given, from the start", NULL },
	{ "pc.state.path", HULL_SUP_NATIVE,
	  "its firmware's variables and its TPM's state, kept there across runs under (mutable "
	  "direct) as its disk is, and copied for the run under an overlay", NULL },
	{ "pc.machine.pc", HULL_SUP_NATIVE, NULL, NULL },
	{ "pc.machine.q35", HULL_SUP_NATIVE, NULL, NULL },
	{ "pc.machine.isapc", HULL_SUP_NATIVE, NULL, NULL },
	{ "pc.machine.mac99", HULL_SUP_EMULATED,
	  "a PowerPC G4 Mac, as Mac OS X 10.x ran on, OpenBIOS its firmware, its keyboard and mouse "
	  "on ADB, a sungem card unless (nic ...) says otherwise: qemu-system-ppc under TCG, `make "
	  "qemu-ppc`'s where Debian's is not installed", NULL },
	{ "pc.machine.g3beige", HULL_SUP_EMULATED,
	  "a PowerPC G3 Mac, Mac OS 9's and early OS X's, OpenBIOS its firmware: qemu-system-ppc under "
	  "TCG", NULL },
	{ "pc.machine.arduino-uno", HULL_SUP_NATIVE, BOARD_NOTE, NULL },
	{ "pc.machine.arduino-duemilanove", HULL_SUP_NATIVE, BOARD_NOTE, NULL },
	{ "pc.machine.arduino-mega", HULL_SUP_NATIVE, BOARD_NOTE, NULL },
	{ "pc.machine.arduino-mega-2560-v3", HULL_SUP_NATIVE, BOARD_NOTE, NULL },
	{ "pc.machine.stm32vldiscovery", HULL_SUP_NATIVE, BOARD_NOTE, NULL },
	{ "pc.machine.bluepill", HULL_SUP_NATIVE, BOARD_NOTE, NULL },
	{ "pc.machine.netduino2", HULL_SUP_NATIVE, BOARD_NOTE, NULL },
	{ "pc.machine.netduinoplus2", HULL_SUP_NATIVE, BOARD_NOTE, NULL },
	{ "pc.machine.olimex-stm32-h405", HULL_SUP_NATIVE, BOARD_NOTE, NULL },
	{ "pc.machine.lm3s6965evb", HULL_SUP_NATIVE, BOARD_NOTE, NULL },
	{ "pc.machine.lm3s811evb", HULL_SUP_NATIVE, BOARD_NOTE, NULL },
	{ "pc.machine.microbit", HULL_SUP_NATIVE, BOARD_NOTE, NULL },
	{ "pc.machine.at89c51ed2", HULL_SUP_NATIVE,
	  "an 8051 by SDCC's simulator, s51, its 8052 core at 11.0592 MHz, booted from its firmware, "
	  "the image: source, an Intel hex; its UART the machine's serial port, its console", NULL },
	{ "pc.machine.mps2-an385", HULL_SUP_NATIVE, BOARD_NOTE, NULL },
	{ "pc.machine.malta", HULL_SUP_NATIVE, MALTA_NOTE, NULL },
	{ "pc.machine.maltael", HULL_SUP_NATIVE, MALTA_NOTE, NULL },
	{ "pc.machine.b-l475e-iot01a", HULL_SUP_NATIVE, BOARD_NOTE, NULL },
	{ "pc.machine.linkit-smart-7688", HULL_SUP_NATIVE, BOARD_NOTE, NULL },
	{ "pc.machine.esp32", HULL_SUP_NATIVE, ESP_NOTE, NULL },
	{ "pc.machine.esp32-devkitc", HULL_SUP_NATIVE, ESP_NOTE, NULL },
	{ "pc.machine.esp32-cam", HULL_SUP_NATIVE, ESP_NOTE, NULL },
	{ "pc.machine.heltec-wifi-lora-32", HULL_SUP_NATIVE, ESP_NOTE, NULL },
	{ "pc.machine.heltec-wifi-lora-32-v2", HULL_SUP_NATIVE, ESP_NOTE, NULL },
	{ "pc.machine.ttgo-lora32", HULL_SUP_NATIVE, ESP_NOTE, NULL },
	{ "pc.machine.m5stack-core", HULL_SUP_NATIVE, ESP_NOTE, NULL },
	{ "pc.machine.esp32s3", HULL_SUP_NATIVE, ESP_NOTE, NULL },
	{ "pc.machine.esp32-s3-devkitc-1", HULL_SUP_NATIVE, ESP_NOTE, NULL },
	{ "pc.machine.heltec-wifi-lora-32-v3", HULL_SUP_NATIVE, ESP_NOTE, NULL },
	{ "pc.machine.xiao-esp32s3", HULL_SUP_NATIVE, ESP_NOTE, NULL },
	{ "pc.machine.lilygo-t-display-s3", HULL_SUP_NATIVE, ESP_NOTE, NULL },
	{ "pc.machine.lilygo-t3-s3", HULL_SUP_NATIVE,
	  "an ESP32-S3 with an SX1276 on SPI2 (NSS 7, NRESET 8, DIO0 9), its radio by (lora NAME)",
	  NULL },
	{ "pc.machine.esp32c3", HULL_SUP_NATIVE, ESP_NOTE, NULL },
	{ "pc.machine.esp8266", HULL_SUP_NATIVE, ESP8266_NOTE, NULL },
	{ "pc.machine.esp-01", HULL_SUP_NATIVE, ESP8266_NOTE, NULL },
	{ "pc.machine.nodemcu-v2", HULL_SUP_NATIVE, ESP8266_NOTE, NULL },
	{ "pc.machine.d1-mini", HULL_SUP_NATIVE, ESP8266_NOTE, NULL },
	{ "pc.machine.esp32-c3-devkitm-1", HULL_SUP_NATIVE, ESP_NOTE, NULL },
	{ "pc.machine.xiao-esp32c3", HULL_SUP_NATIVE, ESP_NOTE, NULL },
	{ "pc.machine.esp32c5", HULL_SUP_NATIVE, ESP_NOTE, NULL },
	{ "pc.machine.esp32c6", HULL_SUP_NATIVE, ESP_NOTE, NULL },
	{ "pc.machine.esp32-c6-devkitc-1", HULL_SUP_NATIVE, ESP_NOTE, NULL },
	{ "pc.machine.xiao-esp32c6", HULL_SUP_NATIVE, ESP_NOTE, NULL },
	{ "pc.machine." WAVESHARE_LCD, HULL_SUP_NATIVE, ESP_NOTE, NULL },
	{ "pc.machine.esp32c61", HULL_SUP_NATIVE, ESP_NOTE, NULL },
	{ "pc.machine.esp32h2", HULL_SUP_NATIVE, ESP_NOTE, NULL },
	{ "pc.machine.esp32-h2-devkitm-1", HULL_SUP_NATIVE, ESP_NOTE, NULL },
	{ "pc.machine.esp32p4", HULL_SUP_NATIVE, ESP_NOTE, NULL },
	{ "pc.machine.esp32-p4-function-ev-board", HULL_SUP_NATIVE, ESP_NOTE, NULL },
	{ "pc.vga.std", HULL_SUP_NATIVE, NULL, NULL },
	{ "pc.vga.cirrus", HULL_SUP_NATIVE, NULL, NULL },
	{ "pc.vga.vmware", HULL_SUP_NATIVE, NULL, NULL },
	{ "pc.vga.virtio", HULL_SUP_NATIVE, NULL, NULL },
	{ "pc.vga.none", HULL_SUP_NATIVE, NULL, NULL },
	{ "pc.gpu.2d", HULL_SUP_NATIVE, NULL, NULL },
	{ "pc.gpu.virgl", HULL_SUP_NATIVE,
	  "virtio-vga-gl, OpenGL forwarded by virglrenderer to the host's GPU, shared; the guest "
	  "needs Mesa's virgl driver, which Windows has none of", NULL },
	{ "pc.gpu.venus", HULL_SUP_NATIVE,
	  "virtio-vga-gl with Venus, Vulkan forwarded to the host's GPU and driver; the guest needs "
	  "Mesa's Venus driver, and its memory is a shared memfd; the host /dev/udmabuf the user's "
	  "and virglrenderer's render server", NULL },
	{ "pc.accel.auto", HULL_SUP_NATIVE, NULL, NULL },
	{ "pc.accel.kvm", HULL_SUP_NATIVE, NULL, NULL },
	{ "pc.accel.tcg", HULL_SUP_NATIVE, NULL, NULL },
	{ "pc.nic.ne2k_pci", HULL_SUP_NATIVE, NULL, NULL },
	{ "pc.nic.ne2k_isa", HULL_SUP_NATIVE, NULL, NULL },
	{ "pc.nic.pcnet", HULL_SUP_NATIVE, NULL, NULL },
	{ "pc.nic.rtl8139", HULL_SUP_NATIVE, NULL, NULL },
	{ "pc.nic.e1000", HULL_SUP_NATIVE, NULL, NULL },
	{ "pc.nic.e1000e", HULL_SUP_NATIVE, NULL, NULL },
	{ "pc.nic.vmxnet3", HULL_SUP_NATIVE,
	  "VMware's paravirtual card, which macOS drives from 10.11 on", NULL },
	{ "pc.cpu.host", HULL_SUP_NATIVE, NULL, NULL },
	{ "pc.cpu.max", HULL_SUP_NATIVE, NULL, NULL },
	{ "pc.cpu.qemu64", HULL_SUP_NATIVE, NULL, NULL },
	{ "pc.cpu.486", HULL_SUP_NATIVE, NULL, NULL },
	{ "pc.cpu.pentium", HULL_SUP_NATIVE, NULL, NULL },
	{ "pc.cpu.pentium3", HULL_SUP_NATIVE, NULL, NULL },
	{ "pc.cpu.core2duo", HULL_SUP_NATIVE, NULL, NULL },
	{ "pc.cpu.skylake", HULL_SUP_NATIVE, NULL, NULL },
	{ "pc.cpu.penryn", HULL_SUP_NATIVE,
	  "Intel's Penryn as macOS is booted on it, GenuineIntel, its TSC invariant under KVM", NULL },
	{ "pc.smc.path", HULL_SUP_NATIVE,
	  "Apple's SMC, qemu's isa-applesmc, its key read from the file as the machine starts, "
	  "with a USB keyboard and tablet on an xHCI, macOS having no PS/2 or UHCI driver", NULL },
	{ "pc.nic.virtio", HULL_SUP_NATIVE, NULL, NULL },
	{ "pc.nic.emac", HULL_SUP_NATIVE,
	  "an ESP32's own Ethernet MAC and a LAN8720 on it, as the WT32-ETH01 and the Olimex ESP32-POE have: for "
	  "firmware made for such a board, where the default card is one only Espressif's qemu has", NULL },
	{ "pc.nic.w5500", HULL_SUP_EMULATED,
	  "an Arduino's WIZnet W5500, as on the Ethernet Shield 2, on its SPI and pin 10: its sockets, ARP, "
	  "UDP, ICMP and TCP inside the chip, by its data sheet; the default card of every Arduino", NULL },
	{ "pc.nic.enc28j60", HULL_SUP_EMULATED,
	  "Microchip's ENC28J60 on an Uno's or Duemilanove's SPI, select on pin 10 and INT on pin 2 (INT0): its "
	  "instructions, banks, 8 KB buffer, receive filters, transmit and receive status vectors, DMA, PHY and "
	  "link, and its rev. B7 errata 2, 6, 12/13 and 14 unless (errata false); no IP inside, the firmware's own; "
	  "hull's patched qemu", NULL },
	{ "pc.errata", HULL_SUP_EMULATED,
	  "false: an Arduino's ENC28J60 as its data sheet has it, without the errata of its silicon", NULL },
	{ "pc.nic.wifi", HULL_SUP_NATIVE,
	  "an ESP32's WiFi, ESP-IDF's own driver against the chip's MAC, joined to an open access "
	  "point in qemu, PICSimLabWifi, bridged to the board's network; hull's patched qemu",
	  NULL },
	{ "security.no_new_privs", HULL_SUP_NATIVE, "set on the qemu process", NULL },
	{ "on_disconnect.stop", HULL_SUP_NATIVE,   NULL, NULL },
	{ "on_disconnect.keep", HULL_SUP_EMULATED,
	  "held by the core past its frontend's end; not past the core's own, qemu being its child", NULL },
	{ "hostname",           HULL_SUP_EMULATED, "the machine's name to hull, and its window's where "
	  "it has one; the guest's own name, a board's or a PC's, is its firmware's or system's", NULL },

	{ NULL,                 HULL_SUP_NATIVE,   NULL, NULL },
};

static const char *const classes[] = { "pc", NULL };
static const char *const media[]   = { "cdrom", "floppy", "disk", "usb", NULL };
/* Besides the host's: an arm64 PC, qemu's virt machine (section 5.0). */
static const char *const pc_arches[] = { "arm64", NULL };

static const hull_capabilities caps = {
	.struct_size    = sizeof (hull_capabilities),
	.engine_name    = "qemu-pc",
	.engine_version = "0.1",
	.classes        = classes,
	.entries        = entries,
	.media_types    = media,
	.migration      = HULL_MIG_PINNED,
	.arches         = pc_arches,
	.requires_root  = 0,
};

static const hull_engine_ops ops = {
	.struct_size = sizeof (hull_engine_ops),
	.create      = pc_create,
	.start       = pc_start,
	.stop        = pc_stop,
	.destroy     = pc_destroy,
	.signal      = pc_signal,
	.power_cut   = pc_power_cut,
	.exec         = pc_exec,
	.stream_write = pc_stream_write,
	.stream_eof   = pc_stream_eof,
	.stream_close = pc_stream_close,
	.dial         = pc_dial,
	.stats       = pc_stats,
	.pause       = pc_pause,
	.wake        = pc_wake,
	.magic       = pc_magic,
};

static const hull_engine engine = {
	.struct_size = sizeof (hull_engine),
	.abi_major   = HULL_ABI_MAJOR,
	.abi_minor   = HULL_ABI_MINOR,
	.caps        = &caps,
	.ops         = &ops,
};

/* The 86box engine: the same machine, run by 86Box (section 5.0). What
 * it declares is what it gives; the rest of a pc's is rejected at plan. */
static const hull_cap_entry box_entries[] = {
	{ "source.media.direct",  HULL_SUP_NATIVE,
	  "86Box's BIOS boots the drive its CMOS names; the media's writes land in their image: "
	  "files", NULL },
	{ "source.image.direct",  HULL_SUP_NATIVE,
	  "the image is the first IDE disk, its writes landing in it", NULL },
	{ "projection.bind",    HULL_SUP_NATIVE,   "nothing projected: the media are the machine's",
	  NULL },
	{ "writeback.none",     HULL_SUP_NATIVE,   NULL, NULL },
	{ "media",              HULL_SUP_NATIVE,   NULL, NULL },
	{ "media.model",        HULL_SUP_REJECTED,
	  "86Box's disks answer with its own model and serial: qemu's pc gives them", NULL },
	{ "wake.lan",           HULL_SUP_REJECTED,
	  "86Box's machine powers off for good: qemu's pc wakes", NULL },
	{ "wake.rtc",           HULL_SUP_REJECTED,
	  "86Box's machine powers off for good: qemu's pc wakes", NULL },
	{ "media.serial",       HULL_SUP_REJECTED,
	  "86Box's disks answer with its own model and serial: qemu's pc gives them", NULL },
	{ "media.image",        HULL_SUP_NATIVE,   "a floppy, disk or CD image by its path, or a USB "
	  "stick's, (type usb), removable usb-storage on an xHCI of its own", NULL },
	{ "network.none",       HULL_SUP_NATIVE,   NULL, NULL },
	{ "display.window",     HULL_SUP_NATIVE,
	  "86Box's own window on the X display the run was given", NULL },
	{ "memory",             HULL_SUP_NATIVE,   "the board's RAM, which 86Box rounds to it", NULL },
	{ "stop_grace",         HULL_SUP_NATIVE,   "86Box's TERM, then KILL after it", NULL },
	{ "86box.machine.path", HULL_SUP_NATIVE,
	  "an 86Box machine by its name, its ROM from the fetched set", NULL },
	{ "86box.cpu.path",     HULL_SUP_NATIVE,   "a CPU family of 86Box's, the board's first if none",
	  NULL },
	{ "86box.video.path",   HULL_SUP_NATIVE,   "a video card of 86Box's", NULL },
	{ "86box.sound.path",   HULL_SUP_NATIVE,   "a sound card of 86Box's", NULL },
	{ "pc.state.path",      HULL_SUP_NATIVE,
	  "86Box's directory for the machine: its settings and its CMOS, kept", NULL },
	{ "security.no_new_privs", HULL_SUP_NATIVE, NULL, NULL },
	{ "on_disconnect.stop", HULL_SUP_NATIVE,   NULL, NULL },
	{ "on_disconnect.keep", HULL_SUP_EMULATED,
	  "held by the core past its frontend's end; not past the core's own, 86Box being its child", NULL },
	{ "hostname",           HULL_SUP_NATIVE,   "the machine's name, its OS's own", NULL },
	{ NULL, 0, NULL, NULL },
};

static const hull_capabilities box_caps = {
	.struct_size    = sizeof (hull_capabilities),
	.engine_name    = "86box",
	.engine_version = HULL_86BOX_VERSION,
	.classes        = classes,
	.entries        = box_entries,
	.media_types    = media,
	.migration      = HULL_MIG_PINNED,
	.arches         = NULL,
	.requires_root  = 0,
};

static const hull_engine_ops box_ops = {
	.struct_size = sizeof (hull_engine_ops),
	.create      = box_create,
	.start       = pc_start,
	.stop        = pc_stop,
	.destroy     = pc_destroy,
	.signal      = pc_signal,
	.power_cut   = pc_power_cut,
	.exec         = pc_exec,
	.stream_write = pc_stream_write,
	.stream_eof   = pc_stream_eof,
	.stream_close = pc_stream_close,
	.stats       = pc_stats,
	.pause       = pc_pause,
};

static const hull_engine box_engine = {
	.struct_size = sizeof (hull_engine),
	.abi_major   = HULL_ABI_MAJOR,
	.abi_minor   = HULL_ABI_MINOR,
	.caps        = &box_caps,
	.ops         = &box_ops,
};

/* The virtualbox-pc engine: a PC of its own media under VirtualBox, in a
 * qemu vm of its own as the virtualbox engine's machines are (section
 * 5.0), for what VirtualBox gives that qemu does not: a Windows guest's
 * Direct3D through its Guest Additions' driver. `(backend virtualbox)`
 * names it for a machine of media (plan/registry.c). Headless, its COM1
 * the run's console. */
static const hull_cap_entry vbox_pc_entries[] = {
	{ "source.media.overlay", HULL_SUP_NATIVE,
	  "VirtualBox's immutable disks: the writes in a differencing image the next start drops",
	  NULL },
	{ "source.media.direct",  HULL_SUP_NATIVE,
	  "VirtualBox's BIOS or EFI boots the drive named first; the disks' writes land in their "
	  "image: files", NULL },
	{ "projection.bind",    HULL_SUP_NATIVE,   "nothing projected: the media are the machine's",
	  NULL },
	{ "media.dir",          HULL_SUP_EMULATED,
	  "the collection reassembled into a named file of the cache's, VirtualBox reaching media "
	  "only by a folder shared into its outer vm, a whole copy each start; under (mutable "
	  "direct) taken apart into the collection again at power-off", NULL },
	{ "media.size",         HULL_SUP_EMULATED,
	  "the reassembled disk grown that large, zeros after its files", NULL },
	{ "media.model",        HULL_SUP_REJECTED,
	  "VirtualBox's disks answer with its own model and serial here: qemu's pc gives them", NULL },
	{ "wake.lan",           HULL_SUP_REJECTED,
	  "VirtualBox's machine here powers off for good: qemu's pc wakes", NULL },
	{ "wake.rtc",           HULL_SUP_REJECTED,
	  "VirtualBox's machine here powers off for good: qemu's pc wakes", NULL },
	{ "media.serial",       HULL_SUP_REJECTED,
	  "VirtualBox's disks answer with its own model and serial here: qemu's pc gives them", NULL },
	{ "media.tar",          HULL_SUP_EMULATED,
	  "committed to the store as a tar: source is, its checkout taken as a dir: collection", NULL },
	{ "media.pack",         HULL_SUP_EMULATED,
	  "read into the store as a pack: source is, its checkout taken as a dir: collection", NULL },
	{ "writeback.none",     HULL_SUP_NATIVE,   NULL, NULL },
	{ "media",              HULL_SUP_NATIVE,
	  "disks and discs on IDE, or SATA on a q35, a floppy drive, and USB sticks on its USB "
	  "storage behind an xHCI, removable", NULL },
	{ "media.image",        HULL_SUP_NATIVE,
	  "VDI, VMDK or VHD as it is, a raw disk by a VMDK descriptor naming it; not a qcow2",
	  NULL },
	{ "network.none",       HULL_SUP_NATIVE,   NULL, NULL },
	{ "network.nat",        HULL_SUP_NATIVE,
	  "VirtualBox's NAT, inside the outer vm's own", NULL },
	{ "ports",              HULL_SUP_EMULATED,
	  "TCP at the machine's address, forwarded to the outer vm's and by VirtualBox's NAT to "
	  "the guest", NULL },
	{ "display.local",      HULL_SUP_EMULATED,
	  "VirtualBox's window on X in the outer vm, the outer vm's screen shown in hull-gui",
	  NULL },
	{ "display.window",     HULL_SUP_EMULATED,
	  "VirtualBox's window on X in the outer vm, the outer vm's screen in a window of its "
	  "qemu's", NULL },
	{ "memory",             HULL_SUP_NATIVE,   NULL, NULL },
	{ "cpus",               HULL_SUP_NATIVE,   NULL, NULL },
	{ "stop_grace",         HULL_SUP_NATIVE,
	  "VirtualBox's ACPI power button, its guest given the grace, then the outer vm ended",
	  NULL },
	{ "pc.firmware.bios",   HULL_SUP_NATIVE,   NULL, NULL },
	{ "pc.firmware.uefi",   HULL_SUP_NATIVE,   "VirtualBox's EFI", NULL },
	{ "pc.firmware.uefi-secure", HULL_SUP_NATIVE,
	  "VirtualBox's EFI, Microsoft's keys and Oracle's platform key enrolled, Secure Boot on",
	  NULL },
	{ "pc.tpm",             HULL_SUP_NATIVE,   "VirtualBox's TPM 2.0", NULL },
	{ "pc.gpu.virgl",       HULL_SUP_EMULATED,
	  "VirtualBox's VMSVGA 3D by its DXVK on the outer vm's Vulkan, llvmpipe there", NULL },
	{ "pc.gpu.venus",       HULL_SUP_EMULATED,
	  "VirtualBox's VMSVGA 3D by its DXVK on the outer vm's Venus, the host's GPU: a Windows "
	  "guest's Direct3D by its Guest Additions' WDDM driver", NULL },
	{ "pc.boot_key",        HULL_SUP_NATIVE,
	  "Enter by VBoxManage controlvm keyboardputscancode, once a second", NULL },
	{ "pc.machine.pc",      HULL_SUP_NATIVE,   "VirtualBox's PIIX3, its media on IDE", NULL },
	{ "pc.machine.q35",     HULL_SUP_NATIVE,   "VirtualBox's ICH9, its media on SATA", NULL },
	{ "pc.nic.e1000",       HULL_SUP_NATIVE,   "VirtualBox's Intel PRO/1000 MT, 82540EM", NULL },
	{ "pc.nic.pcnet",       HULL_SUP_NATIVE,   "VirtualBox's PCnet-FAST III", NULL },
	{ "pc.nic.virtio",      HULL_SUP_NATIVE,   "VirtualBox's virtio-net", NULL },
	{ "segments",           HULL_SUP_EMULATED,
	  "a card of VirtualBox's on each, of (tuning (pc (nic ...))), its frames tunnelled by UDP "
	  "through the outer vm to the core's switch; its address the guest's own to set", NULL },
	{ "impair",             HULL_SUP_NATIVE,   "in the core's switch", NULL },
	{ "tamper",             HULL_SUP_NATIVE,   "in the core's switch", NULL },
	{ "ssh",                HULL_SUP_EMULATED,
	  "the host's OpenSSH in front of the machine's first serial port, VirtualBox's relayed "
	  "out of its outer vm: a terminal on whatever console the system has there, the "
	  "machine's name and host key the same; no sftp, no forwarding, one at a time, the user "
	  "logged in as the host's user. A port forwarded to the guest's own sshd goes first. "
	  "Refused where the host has no sshd", NULL },
	{ "pc.vga.vmware",      HULL_SUP_NATIVE,
	  "VirtualBox's VMSVGA, VMware's card, which Linux's vmwgfx drives", NULL },
	{ "pc.vga.vbox",        HULL_SUP_NATIVE,
	  "VirtualBox's VBoxSVGA, the card its Guest Additions' WDDM driver and its 3D want", NULL },
	{ "pc.vga.std",         HULL_SUP_NATIVE,   "VirtualBox's VBoxVGA, Bochs' VBE card", NULL },
	{ "pc.vga.none",        HULL_SUP_NATIVE,   NULL, NULL },
	{ "security.no_new_privs", HULL_SUP_NATIVE, NULL, NULL },
	{ "on_disconnect.stop", HULL_SUP_NATIVE,   NULL, NULL },
	{ "on_disconnect.keep", HULL_SUP_EMULATED,
	  "held by the core past its frontend's end; not past the core's own, VirtualBox being its child", NULL },
	{ "hostname",           HULL_SUP_NATIVE,   "the machine's name, its OS's own", NULL },
	{ NULL, 0, NULL, NULL },
};

static const hull_capabilities vbox_pc_caps = {
	.struct_size    = sizeof (hull_capabilities),
	.engine_name    = "virtualbox-pc",
	.engine_version = HULL_VBOX_VERSION,
	.classes        = classes,
	.entries        = vbox_pc_entries,
	.media_types    = media,
	.migration      = HULL_MIG_PINNED,
	.arches         = NULL,
	.requires_root  = 0,
};

static const hull_engine_ops vbox_pc_ops = {
	.struct_size = sizeof (hull_engine_ops),
	.create      = vbox_create,
	.start       = pc_start,
	.stop        = pc_stop,
	.destroy     = pc_destroy,
	.signal      = pc_signal,
	.power_cut   = pc_power_cut,
	.exec         = pc_exec,
	.dial         = pc_dial,
	.stream_write = pc_stream_write,
	.stream_eof   = pc_stream_eof,
	.stream_close = pc_stream_close,
	.stats       = pc_stats,
};

static const hull_engine vbox_pc_engine = {
	.struct_size = sizeof (hull_engine),
	.abi_major   = HULL_ABI_MAJOR,
	.abi_minor   = HULL_ABI_MINOR,
	.caps        = &vbox_pc_caps,
	.ops         = &vbox_pc_ops,
};

const hull_engine *hull_engine_virtualbox_pc(const hull_host_ops *host_ops)
{
	if (host_ops != NULL)
		host = host_ops;
	return &vbox_pc_engine;
}

const hull_engine *hull_engine_86box(const hull_host_ops *host_ops)
{
	if (host_ops != NULL)
		host = host_ops;
	return &box_engine;
}

const hull_engine *hull_engine_qemu_pc(const hull_host_ops *host_ops)
{
	if (host_ops != NULL)
		host = host_ops;
	hull_hal9001_entry(entries, "pc.firmware.hal9001", HAL9001_NOTE);
	return &engine;
}
