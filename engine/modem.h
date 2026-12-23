/*
 * modem.h -- a cellular modem for a vm's guest, a USB MBIM device served
 * to qemu by usbredir (project.md section 4.13, A modem).
 */
#ifndef HULL_ENGINE_MODEM_H
#define HULL_ENGINE_MODEM_H

/* `hull modem-device SOCKET [at]`: listens at SOCKET for qemu's usb-redir
 * and serves it the modem -- MBIM, or with `at` an AT tty beside ECM --
 * until SIGTERM or the socket is removed. 0, or 1 with why said. */
int hull_modem_device(const char *path, const char *kind);

#endif
