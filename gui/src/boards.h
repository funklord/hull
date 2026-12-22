/*
 * boards.h -- the microcontroller boards a machine can be (engine/pc.c's,
 * `(tuning (pc (machine BOARD)))`), as the spec holds them: New offers
 * them, Settings changes one, Details names one, read from the spec's own
 * list rather than a copy of it.
 */

#ifndef HULL_GUI_BOARDS_H
#define HULL_GUI_BOARDS_H

#include <QString>
#include <QStringList>

/* Every board, in the spec's order: its machine types less a PC's
 * chipsets and a Mac's. */
QStringList board_names();

/* Whether `machine`, a (tuning (pc (machine ...))) value, is a board. */
bool is_board(const QString &machine);

/* A line about the board family `machine` belongs to, for a list or a
 * tooltip: "ESP32-S3, Espressif's qemu"; empty for a name it cannot place. */
QString board_family(const QString &machine);

/* Whether `machine`'s chip is one whose WiFi and I2C bus hull models --
 * an ESP32, C3, C6, S3 or ESP8266 (engine/pc.c's esp_wifi_chip) -- so
 * Settings offers its WiFi network and Parts. */
bool board_has_wifi(const QString &machine);

/* The network cards `machine` takes beside its default: an ESP32's radio
 * and its own Ethernet MAC, a C3's radio; none for the rest. */
QStringList board_cards(const QString &machine);

/* The chip `hull esp fetch micropython` takes for `machine`'s -- esp32,
 * esp32s3, esp32c3 or esp32c6 -- or empty where MicroPython is not
 * fetched for it. */
QString board_micropython_chip(const QString &machine);

/* A (device ...) record of (tuning (pc (i2c ...))), a part on a board's
 * bus, as a line: "outdoor: sht31 at 0x45 on i2c1"; empty where it is
 * not one. */
QString board_part_line(const QString &record);

#endif
