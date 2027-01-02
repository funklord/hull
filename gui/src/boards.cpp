/*
 * boards.cpp -- the boards, from the spec (spec/spec.c's choices for
 * tuning.pc.machine), so a board added to hull is offered here without a
 * word changed in the window.
 */

#include "boards.h"

#include <QObject>

#include "machine_list.h"
#include "spec.h"

/* A PC's machine types and a Mac's, which are not boards: Settings offers
 * the first as a Chipset. */
static bool is_computer(const QString &machine)
{
	return machine == QStringLiteral("pc") || machine == QStringLiteral("q35") ||
	       machine == QStringLiteral("isapc") || machine == QStringLiteral("mac99") ||
	       machine == QStringLiteral("g3beige");
}

QStringList board_names()
{
	/* Read once: the spec's list is the program's, and a row's icon asks
	 * at every refresh. */
	static const QStringList names = []() {
		QStringList read;

		for (unsigned i = 0u;; i++) {
			const char *value = hull_spec_choice("tuning.pc.machine", i);

			if (value == nullptr)
				break;
			if (!is_computer(QString::fromLatin1(value)))
				read << QString::fromLatin1(value);
		}
		return read;
	}();

	return names;
}

bool is_board(const QString &machine)
{
	return !machine.isEmpty() && !is_computer(machine) && board_names().contains(machine);
}

QString board_family(const QString &machine)
{
	/* By the name's own words, as the boards are named for their chips;
	 * the order matters where one name holds another's. */
	static const struct {
		const char *word;
		const char *family;
	} families[] = {
		{ "esp8266", "ESP8266" },         { "esp-01", "ESP8266" },
		{ "nodemcu", "ESP8266" },         { "d1-mini", "ESP8266" },
		{ "esp32s3", "ESP32-S3" },        { "esp32-s3", "ESP32-S3" },
		{ "lora-32-v3", "ESP32-S3" },     { "xiao-esp32s3", "ESP32-S3" },
		{ "t-display-s3", "ESP32-S3" },   { "t3-s3", "ESP32-S3" },
		{ "esp32c3", "ESP32-C3" },        { "esp32-c3", "ESP32-C3" },
		{ "esp32c5", "ESP32-C5" },        { "esp32c61", "ESP32-C61" },
		{ "esp32c6", "ESP32-C6" },        { "esp32-c6", "ESP32-C6" },
		{ "esp32h2", "ESP32-H2" },        { "esp32-h2", "ESP32-H2" },
		{ "esp32p4", "ESP32-P4" },        { "esp32-p4", "ESP32-P4" },
		{ "esp32", "ESP32" },             { "heltec", "ESP32" },
		{ "ttgo", "ESP32" },              { "m5stack", "ESP32" },
		{ "arduino", "AVR, an Arduino" }, { "stm32", "STM32, Cortex-M" },
		{ "bluepill", "STM32F1, Cortex-M3" }, { "netduino", "STM32, Cortex-M" },
		{ "olimex-stm32", "STM32, Cortex-M" },
		{ "b-l475", "STM32L4, Cortex-M4" }, { "lm3s", "Stellaris, Cortex-M3" },
		{ "microbit", "nRF51, Cortex-M0" }, { "mps2", "Arm's MPS2, Cortex-M3" },
		{ "linkit", "MT7628, a router's MIPS" }, { "malta", "MIPS Malta" },
		{ "at89", "8051" },
	};

	for (const auto &f : families)
		if (machine.contains(QLatin1String(f.word)))
			return QString::fromLatin1(f.family);
	return QString();
}

/* A (device ...) record, a part on a board's bus, as a line of its list:
 * its name and kind, its address and bus where the file gives them. */
bool board_has_wifi(const QString &machine)
{
	static const QStringList chips = { QStringLiteral("ESP32"), QStringLiteral("ESP32-C3"), QStringLiteral("ESP32-C6"),
		                           QStringLiteral("ESP32-S3"), QStringLiteral("ESP8266") };

	return chips.contains(board_family(machine));
}

bool board_has_onewire(const QString &machine)
{
	return board_has_wifi(machine) || machine.startsWith(QStringLiteral("arduino-")) ||
	       machine == QStringLiteral("b-l475e-iot01a");
}

QStringList board_display_buses(const QString &machine)
{
	const QString family = board_family(machine);

	if (family == QStringLiteral("ESP32") || family == QStringLiteral("ESP32-S3"))
		return { QStringLiteral("spi2"), QStringLiteral("spi3") };
	if (family == QStringLiteral("ESP32-C3") || family == QStringLiteral("ESP32-C6"))
		return { QStringLiteral("spi2") };
	return QStringList();
}

QStringList board_card_buses(const QString &machine)
{
	const QStringList stm32 = { QStringLiteral("spi1"), QStringLiteral("spi2"), QStringLiteral("spi3") };

	if (machine.startsWith(QStringLiteral("arduino-")))
		return { QStringLiteral("spi0") };
	if (machine == QStringLiteral("bluepill") || machine == QStringLiteral("stm32vldiscovery"))
		return stm32.mid(0, 2);
	if (machine == QStringLiteral("b-l475e-iot01a"))
		return stm32;
	QStringList buses = board_display_buses(machine);

	if (buses.size() > 1)
		buses << QStringLiteral("sdmmc");
	return buses;
}

/* The cards beside a board's own, engine/pc.c's read_plan's: a family's
 * every board, or where `board` is named that board alone. A card the
 * planner comes to take is a line here. */
static const struct {
	const char *family;
	const char *board;   /* nullptr: the family's every board */
	const char *value;
	const char *label;   /* nullptr: shown as its value */
} cards[] = {
	{ "ESP32", nullptr, "wifi", nullptr },
	{ "ESP32", nullptr, "emac", nullptr },
	{ "ESP32-C3", nullptr, "wifi", nullptr },
	{ "AVR, an Arduino", nullptr, "w5500", QT_TR_NOOP("WIZnet W5500") },
	/* Its INT on pin 2, INT0, an ATmega328P's: not a Mega's. */
	{ "AVR, an Arduino", "arduino-uno", "enc28j60", QT_TR_NOOP("Microchip ENC28J60") },
	{ "AVR, an Arduino", "arduino-duemilanove", "enc28j60", QT_TR_NOOP("Microchip ENC28J60") },
};

/* And what each family has with none named. */
static const struct {
	const char *family;
	const char *card;
} default_cards[] = {
	{ "ESP32", "open_eth" },
	{ "ESP32-C3", "open_eth" },
	{ "AVR, an Arduino", QT_TR_NOOP("WIZnet W5500") },
};

QList<board_card> board_cards(const QString &machine)
{
	const QString     family = board_family(machine);
	QList<board_card> taken;

	for (const auto &c : cards)
		if (family == QLatin1String(c.family) && (c.board == nullptr || machine == QLatin1String(c.board)))
			taken.append({ QString::fromLatin1(c.value),
			               c.label == nullptr ? QString::fromLatin1(c.value) : QObject::tr(c.label) });
	return taken;
}

QString board_default_card(const QString &machine)
{
	const QString family = board_family(machine);

	for (const auto &d : default_cards)
		if (family == QLatin1String(d.family))
			return QObject::tr(d.card);
	return QString();
}

QString board_micropython_chip(const QString &machine)
{
	const QString family = board_family(machine);

	return family == QStringLiteral("ESP32")      ? QStringLiteral("esp32") :
	       family == QStringLiteral("ESP32-S3") ? QStringLiteral("esp32s3") :
	       family == QStringLiteral("ESP32-C3") ? QStringLiteral("esp32c3") :
	       family == QStringLiteral("ESP32-C6") ? QStringLiteral("esp32c6") : QString();
}

QString board_part_line(const QString &record)
{
	const QString w = QStringLiteral("(machine ") + record + QLatin1Char(')');
	auto          v = [&w](const char *key) {
		QString value = spec_value(w, { QStringLiteral("device"), QString::fromLatin1(key) });

		if (value.size() >= 2 && value.startsWith(QLatin1Char('"')) && value.endsWith(QLatin1Char('"')))
			value = value.mid(1, value.size() - 2);
		return value;
	};
	const QString type = v("type");
	QString       line;

	if (type.isEmpty())
		return QString();
	line = v("name").isEmpty() ? type : QStringLiteral("%1: %2").arg(v("name"), type);
	if (!v("address").isEmpty())
		line += QObject::tr(" at %1").arg(v("address"));
	if (!v("bus").isEmpty())
		line += QObject::tr(" on %1").arg(v("bus"));
	if (!v("pin").isEmpty())
		line += QObject::tr(" on pin %1").arg(v("pin"));
	return line;
}
