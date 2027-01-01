/*
 * builtin.h -- the engines that ship with the core (project.md section
 * 5.0), as declarations.
 *
 * Each is its column of the matrix, written from what sections 5 and 6
 * say of it; a field the document does not say an engine honours is left
 * out, and so is rejected. docker's and qemu's operations are not written
 * yet: every slot is NULL, which is enough for planning and `hull check`
 * and for nothing that runs a machine. chroot, the reference engine,
 * runs one (section 4.8).
 *
 * Each takes the core's callbacks, as hull_engine_register() does.
 */

#ifndef HULL_BUILTIN_H
#define HULL_BUILTIN_H

#include "hull_engine.h"

#ifdef __cplusplus
extern "C" {
#endif

const hull_engine *hull_engine_docker(const hull_host_ops *host);
const hull_engine *hull_engine_qemu(const hull_host_ops *host);
const hull_engine *hull_engine_virtualbox(const hull_host_ops *host);
const hull_engine *hull_engine_chroot(const hull_host_ops *host);
const hull_engine *hull_engine_dosbox(const hull_host_ops *host);
const hull_engine *hull_engine_nes(const hull_host_ops *host);
const hull_engine *hull_engine_genesis(const hull_host_ops *host);
const hull_engine *hull_engine_apple2(const hull_host_ops *host);
const hull_engine *hull_engine_dosemu(const hull_host_ops *host);
const hull_engine *hull_engine_qemu_pc(const hull_host_ops *host);
const hull_engine *hull_engine_86box(const hull_host_ops *host);
const hull_engine *hull_engine_virtualbox_pc(const hull_host_ops *host);
const hull_engine *hull_engine_hw(const hull_host_ops *host);
const hull_engine *hull_engine_android_emulator(const hull_host_ops *host);
const hull_engine *hull_engine_cuttlefish(const hull_host_ops *host);
const hull_engine *hull_engine_android_device(const hull_host_ops *host);

/* A bootable export's kernel, the host's, its path into `kernel`, and
 * `dir`/initrd, whose /hull/boot is `boot` (engine/qemu.c). NULL, or why
 * in `detail`. */
/* The virtiofsd a vm's trees can go by, allocated: one that takes what hull
 * gives it. NULL where there is none, and they go by 9p. */
char *hull_qemu_virtiofsd(void);

/* Whether this process's hard limit on files leaves a daemon enough: (share
 * auto) is 9p where it does not. */
int hull_qemu_virtiofs_room(void);

/* Why the kernel of `modules`, a /lib/modules/RELEASE, boots no vm of
 * hull's, or NULL. */
const char *hull_qemu_kernel_lacks(const char *modules);

const char *hull_qemu_boot_files(const char *dir, const char *boot, char *kernel, size_t cap,
                                 char *detail, size_t detail_cap);

/* `hull --hull-cuttlefish-waiter BIN ARGS...`, which the cuttlefish
 * engine runs as `cvd` so that launch_cvd is that program's child
 * (engine/android.c): BIN run, signals passed on, its status returned. */
int hull_cuttlefish_waiter(char **argv);

/* `hull --hull-phone-radio`: an emulated phone's Bluetooth and Wi-Fi on airs, by
 * engine/phone_radio.c; started by the android engine alone. */
int hull_phone_radio(char **argv);

#ifdef __cplusplus
}
#endif

#endif /* HULL_BUILTIN_H */
