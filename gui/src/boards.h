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

/* Whether a thermometer can be on a pin of `machine`'s, (tuning (pc (onewire
 * ...))). */
bool board_has_onewire(const QString &machine);

/* The SPI buses of `machine`'s a display can be on, (tuning (pc (spi
 * (device (type st7789) ...)))): spi2, and an ESP32's and S3's spi3; none
 * for a board that takes none. */
QStringList board_display_buses(const QString &machine);

/* And those an SD card can be on, (type sd_card): an Arduino's spi0, and an
 * STM32F1's, STM32L475's and ESP's, and an ESP32's and S3's sdmmc, whose pins
 * are its own. */
QStringList board_card_buses(const QString &machine);

/* A network card a board takes, (tuning (pc (nic VALUE))), and the words
 * a list shows it by: "WIZnet W5500" for w5500; the value itself where
 * the value is the name a user knows it by. */
struct board_card {
	QString value;
	QString label;
};

/* The network cards `machine` takes beside its default, as engine/pc.c's
 * planner takes them: an ESP32's radio and its own Ethernet MAC, a C3's
 * radio, an Arduino's W5500 and an Uno's or a Duemilanove's ENC28J60;
 * none for the rest. */
QList<board_card> board_cards(const QString &machine);

/* What `machine` has where no card is named, for Default's line:
 * "open_eth", "WIZnet W5500"; empty where it takes no other. */
QString board_default_card(const QString &machine);

/* The chip `hull esp fetch micropython` takes for `machine`'s -- esp32,
 * esp32s3, esp32c3 or esp32c6 -- or empty where MicroPython is not
 * fetched for it. */
QString board_micropython_chip(const QString &machine);

/* A (device ...) record of (tuning (pc (i2c ...))), or of its `spi` or
 * `onewire`, a part on a board's bus, as a line: "outdoor: sht31 at 0x45 on
 * i2c1", "ds18b20 on pin 4"; empty where it is not one. */
QString board_part_line(const QString &record);

#endif
