/* settings_test.cpp -- Settings (gui/src/settings_dialog.h) on a machine
 * of each kind: what each is offered, as its engine takes it, and what a
 * change writes. Arguments: hull, whose planner checks a change, and a
 * scratch directory the test writes its machines in. Run offscreen by
 * `make check-gui`. */

#include "boards.h"
#include "power_dialog.h"
#include "machine_list.h"
#include "new_machine_dialog.h"
#include "parts_dialog.h"
#include "runs_dialog.h"
#include "settings_dialog.h"
#include "snapshots_dialog.h"
#include "vnc_view.h"

#include <QApplication>
#include <QComboBox>
#include <QDateTime>
#include <QDir>
#include <QDoubleSpinBox>
#include <QElapsedTimer>
#include <QFile>
#include <QInputDialog>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QRegularExpression>
#include <QProcess>
#include <QSet>
#include <QSettings>
#include <QSpinBox>
#include <QTableWidget>
#include <QTimer>
#include <QTreeWidget>

#include <arpa/inet.h>
#include <cstdio>
#include <cstring>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

static int cases;
static int failures;

static void check(bool ok, const char *what, const QString &said = QString())
{
	cases++;
	if (!ok) {
		failures++;
		std::printf("FAIL: %s\n", what);
		if (!said.isEmpty())
			std::printf("    %s\n", said.toLocal8Bit().constData());
	}
}

static QString write(const QString &dir, const QString &name, const QString &text)
{
	const QString path = dir + QLatin1Char('/') + name + QStringLiteral(".conf");
	QFile         file(path);

	file.open(QIODevice::WriteOnly | QIODevice::Truncate);
	file.write(text.toUtf8());
	return path;
}

static QString read(const QString &path)
{
	QFile file(path);
	return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()) : QString();
}

/* The labels of the fields and lists a dialog offers, mnemonics taken out. */
static QSet<QString> offered(const settings_dialog &dialog)
{
	QSet<QString> labels;

	for (const QLabel *label : dialog.findChildren<QLabel *>()) {
		QString text = label->text();

		text.remove(QLatin1Char('&'));
		if (text.endsWith(QLatin1Char(':')))
			labels << text.chopped(1);
	}
	return labels;
}

static QComboBox *field(const settings_dialog &dialog, const QString &label)
{
	for (const QLabel *l : dialog.findChildren<QLabel *>())
		if (QString(l->text()).remove(QLatin1Char('&')) == label + QLatin1Char(':'))
			return qobject_cast<QComboBox *>(l->buddy());
	return nullptr;
}

static QString list(const QSet<QString> &labels)
{
	QStringList sorted(labels.begin(), labels.end());
	sorted.sort();
	return sorted.join(QStringLiteral(", "));
}

int main(int argc, char **argv)
{
	qputenv("QT_QPA_PLATFORM", "offscreen");
	/* hull-gui's settings are the test's own, never the user's. */
	if (argc == 3)
		qputenv("XDG_CONFIG_HOME", QByteArray(argv[2]) + "/config");
	QApplication app(argc, argv);

	if (argc != 3) {
		std::fprintf(stderr, "usage: settings_test HULL SCRATCH\n");
		return 2;
	}
	const QString hull = QString::fromLocal8Bit(argv[1]);
	const QString dir = QString::fromLocal8Bit(argv[2]);

	QDir().mkpath(dir + QStringLiteral("/apple"));
	QDir().mkpath(dir + QStringLiteral("/game"));
	QDir().mkpath(dir + QStringLiteral("/c"));
	QDir().mkpath(dir + QStringLiteral("/rootfs"));

	/* An Apple II: its model, cards, ROMs, written disks and disks; none
	 * of what its engine refuses. */
	{
		const QString path = write(dir, QStringLiteral("apple2"),
		                           QStringLiteral("(machine (backend apple2) (source \"dir:./apple\"))\n"));
		settings_dialog dialog(path, false, hull);
		const QSet<QString> labels = offered(dialog);

		check(dialog.usable(), "an Apple II's file opens");
		for (const char *want : { "Model", "Slot 3", "Slot 4", "Slot 5", "Slot 7", "ROMs",
		                          "Written disks kept in", "Disks", "Screen" })
			check(labels.contains(QString::fromLatin1(want)), want, list(labels));
		for (const char *refused : { "Memory", "Processors", "Command", "Network", "Forwarded ports",
		                             "Shared folders", "3D" })
			check(!labels.contains(QString::fromLatin1(refused)), refused, list(labels));
		QComboBox *screen = field(dialog, QStringLiteral("Screen"));
		check(screen != nullptr && screen->findText(QStringLiteral("vnc")) < 0 &&
		          screen->findText(QStringLiteral("window")) > 0,
		      "an Apple II's screen is its window alone");

		dialog.accept();
		check(read(path) == QStringLiteral("(machine (backend apple2) (source \"dir:./apple\"))\n"),
		      "an untouched OK writes nothing", read(path));
	}
	{
		const QString path = write(dir, QStringLiteral("apple2b"),
		                           QStringLiteral("(machine (backend apple2) (source \"dir:./apple\"))\n"));
		settings_dialog dialog(path, false, hull);
		QComboBox      *model = field(dialog, QStringLiteral("Model"));
		QComboBox      *slot4 = field(dialog, QStringLiteral("Slot 4"));

		check(model != nullptr && slot4 != nullptr, "the model and slot 4 are fields");
		if (model != nullptr && slot4 != nullptr) {
			model->setCurrentIndex(model->findText(QStringLiteral("apple2-plus")));
			slot4->setCurrentIndex(slot4->findText(QStringLiteral("mouse")));
			dialog.accept();
		}
		const QString written = read(path);
		check(written.contains(QStringLiteral("(model apple2-plus)")) &&
		          written.contains(QStringLiteral("(slot4 mouse)")) &&
		          written.contains(QStringLiteral("(tuning (apple2")),
		      "a model and a card are written as (tuning (apple2 ...))", written);
	}

	/* The boards, the spec's: every one placed in a family, none a PC. */
	{
		const QStringList boards = board_names();
		QStringList       unplaced;

		check(boards.contains(QStringLiteral("arduino-uno")) && boards.contains(QStringLiteral("esp32-devkitc")) &&
		          !boards.contains(QStringLiteral("pc")) && !boards.contains(QStringLiteral("q35")),
		      "the boards are the spec's, a PC's chipsets not among them", boards.join(QLatin1Char(' ')));
		for (const QString &b : boards)
			if (board_family(b).isEmpty())
				unplaced << b;
		check(unplaced.isEmpty(), "every board has a family", unplaced.join(QLatin1Char(' ')));
		check(is_board(QStringLiteral("linkit-smart-7688")) && !is_board(QStringLiteral("isapc")) &&
		          !is_board(QString()),
		      "is_board knows a board from a chipset");
	}

	/* A board: its board, firmware and network, none of what its engine
	 * refuses -- memory, processors, a screen, disks, folders. */
	{
		write(dir, QStringLiteral("fw"), QStringLiteral("x"));
		const QString text = QStringLiteral("(machine (backend pc) (source \"image:./fw.conf\") "
		                                    "(tuning (pc (machine esp32-devkitc))))\n");
		const QString path = write(dir, QStringLiteral("esp"), text);
		settings_dialog     dialog(path, true, hull);
		const QSet<QString> labels = offered(dialog);

		check(dialog.usable(), "a board's file opens");
		for (const char *want : { "Board", "Firmware", "Network card", "Network", "On disconnect", "WiFi network",
		                          "WiFi password", "LoRa air", "On its I2C bus" })
			check(labels.contains(QString::fromLatin1(want)), want, list(labels));
		for (const char *refused : { "Memory", "Processors", "Command", "Screen", "3D", "Sound", "Chipset",
		                             "Pointer", "Disks and discs", "Shared folders", "Serial lines", "SSH" })
			check(!labels.contains(QString::fromLatin1(refused)), refused, list(labels));
		QComboBox *board = field(dialog, QStringLiteral("Board"));
		QComboBox *firmware = field(dialog, QStringLiteral("Firmware"));
		check(board != nullptr && board->currentText() == QStringLiteral("esp32-devkitc") &&
		          board->findText(QStringLiteral("Default")) < 0,
		      "the board shown, with no Default to fall back on");
		check(firmware != nullptr && firmware->currentText() == QStringLiteral("image:./fw.conf"),
		      "the firmware shown as its source", firmware ? firmware->currentText() : QString());
		dialog.accept();
		check(read(path) == text, "an untouched OK writes nothing", read(path));
	}
	{
		const QString path = write(dir, QStringLiteral("esp2"),
		                           QStringLiteral("(machine (backend pc) (source \"image:./fw.conf\") "
		                                          "(tuning (pc (machine esp32-devkitc))))\n"));
		settings_dialog dialog(path, true, hull);
		QComboBox      *board = field(dialog, QStringLiteral("Board"));

		check(board != nullptr, "the board is a field");
		if (board != nullptr) {
			board->setCurrentIndex(board->findText(QStringLiteral("arduino-uno")));
			dialog.accept();
		}
		check(read(path).contains(QStringLiteral("(machine arduino-uno)")) &&
		          !read(path).contains(QStringLiteral("esp32-devkitc")),
		      "another board written in its place", read(path));
		settings_dialog again(path, true, hull);
		QComboBox      *card = field(again, QStringLiteral("Network card"));

		check(card != nullptr && card->findText(QStringLiteral("wifi")) < 0 &&
		          card->findText(QStringLiteral("emac")) < 0 && !offered(again).contains(QStringLiteral("WiFi network")),
		      "an Arduino is offered no ESP's network card or WiFi", list(offered(again)));
	}

	/* An Arduino's Ethernet chip: Default, the W5500, written as nothing;
	 * the W5500 or an Uno's ENC28J60 pinned by name; a Mega no ENC28J60. */
	{
		const QString text = QStringLiteral("(machine (backend pc) (source \"image:./fw.conf\") "
		                                    "(tuning (pc (machine arduino-uno))))\n");
		const QString path = write(dir, QStringLiteral("uno"), text);
		QStringList   items;

		{
			settings_dialog dialog(path, true, hull);
			QComboBox      *card = field(dialog, QStringLiteral("Network card"));

			for (int i = 0; card != nullptr && i < card->count(); i++)
				items << card->itemText(i);
			check(items == QStringList{ QStringLiteral("Default (WIZnet W5500)"), QStringLiteral("WIZnet W5500"),
			                            QStringLiteral("Microchip ENC28J60") } &&
			          card->currentIndex() == 0,
			      "an Uno offered Default, the W5500 and the ENC28J60, Default chosen", items.join(QLatin1Char('|')));
			dialog.accept();
			check(read(path) == text, "an untouched OK writes no card", read(path));
		}
		{
			settings_dialog dialog(path, true, hull);
			QComboBox      *card = field(dialog, QStringLiteral("Network card"));

			if (card != nullptr)
				card->setCurrentIndex(card->findText(QStringLiteral("Microchip ENC28J60")));
			dialog.accept();
			check(read(path).contains(QStringLiteral("(nic enc28j60)")) && dialog.result() == QDialog::Accepted,
			      "the ENC28J60 written as (nic enc28j60), the planner taking it", read(path));
		}
		{
			settings_dialog dialog(path, true, hull);
			QComboBox      *card = field(dialog, QStringLiteral("Network card"));

			check(card != nullptr && card->currentText() == QStringLiteral("Microchip ENC28J60"),
			      "a pinned card shown by its name", card ? card->currentText() : QString());
			if (card != nullptr)
				card->setCurrentIndex(card->findText(QStringLiteral("WIZnet W5500")));
			dialog.accept();
			check(read(path).contains(QStringLiteral("(nic w5500)")) && dialog.result() == QDialog::Accepted,
			      "the W5500 pinned as (nic w5500), apart from Default", read(path));
		}
		{
			settings_dialog dialog(path, true, hull);
			const QString   pinned = read(path);

			dialog.accept();
			check(read(path) == pinned, "an untouched OK keeps the pinned W5500", read(path));
		}
		{
			settings_dialog dialog(path, true, hull);
			QComboBox      *card = field(dialog, QStringLiteral("Network card"));

			if (card != nullptr)
				card->setCurrentIndex(0);
			dialog.accept();
			check(!read(path).contains(QStringLiteral("(nic")) && dialog.result() == QDialog::Accepted,
			      "Default takes the pin out", read(path));
		}
		const QString mega = write(dir, QStringLiteral("mega"),
		                           QStringLiteral("(machine (backend pc) (source \"image:./fw.conf\") "
		                                          "(tuning (pc (machine arduino-mega))))\n"));
		settings_dialog on_mega(mega, true, hull);
		QComboBox      *card = field(on_mega, QStringLiteral("Network card"));

		check(card != nullptr && card->findText(QStringLiteral("WIZnet W5500")) > 0 &&
		          card->findText(QStringLiteral("Microchip ENC28J60")) < 0,
		      "a Mega offered the W5500 and no ENC28J60, its INT0 not on pin 2");
	}

	/* What a chip takes: an H2 no WiFi, parts or card; a C3 its radio
	 * for a card, no Ethernet MAC and no LoRa. */
	{
		const QString h2 = write(dir, QStringLiteral("h2"),
		                         QStringLiteral("(machine (backend pc) (source \"image:./fw.conf\") "
		                                        "(tuning (pc (machine esp32-h2-devkitm-1))))\n"));
		settings_dialog     on_h2(h2, true, hull);
		const QSet<QString> h2_labels = offered(on_h2);

		check(!h2_labels.contains(QStringLiteral("WiFi network")) && !h2_labels.contains(QStringLiteral("On its I2C bus")) &&
		          !h2_labels.contains(QStringLiteral("Network card")) && !h2_labels.contains(QStringLiteral("LoRa air")) &&
		          h2_labels.contains(QStringLiteral("Board")),
		      "an H2 offered no WiFi, parts, card or LoRa", list(h2_labels));
		const QString c3 = write(dir, QStringLiteral("c3"),
		                         QStringLiteral("(machine (backend pc) (source \"image:./fw.conf\") "
		                                        "(tuning (pc (machine xiao-esp32c3))))\n"));
		settings_dialog on_c3(c3, true, hull);
		QComboBox      *card = field(on_c3, QStringLiteral("Network card"));

		check(card != nullptr && card->findText(QStringLiteral("wifi")) > 0 && card->findText(QStringLiteral("emac")) < 0 &&
		          !offered(on_c3).contains(QStringLiteral("LoRa air")) && offered(on_c3).contains(QStringLiteral("On its I2C bus")),
		      "a C3's card its radio alone, its parts offered, no LoRa", list(offered(on_c3)));
	}

	/* A board's WiFi, the network its firmware was written for. */
	{
		const QString path = write(dir, QStringLiteral("esp4"),
		                           QStringLiteral("(machine (backend pc) (source \"image:./fw.conf\") "
		                                          "(tuning (pc (machine esp32-c3-devkitm-1))))\n"));
		settings_dialog dialog(path, true, hull);
		QComboBox      *ssid = field(dialog, QStringLiteral("WiFi network"));
		QComboBox      *password = field(dialog, QStringLiteral("WiFi password"));

		check(ssid != nullptr && password != nullptr, "a C3 has WiFi's two fields");
		if (ssid != nullptr && password != nullptr) {
			ssid->setEditText(QStringLiteral("lab"));
			password->setEditText(QStringLiteral("secret12"));
			dialog.accept();
		}
		check(read(path).contains(QStringLiteral("(wifi (ssid \"lab\") (password \"secret12\"))")) &&
		          dialog.result() == QDialog::Accepted,
		      "its network and password written as (wifi ...), the planner taking them", read(path));
	}

	/* A thermometer added to an Arduino's pin beside one the file has. */
	{
		const QString path = write(dir, QStringLiteral("uno-warm"),
		                           QStringLiteral("(machine (backend pc) (source \"image:./fw.conf\")\n"
		                                          "  (tuning (pc (machine arduino-uno)\n"
		                                          "    (onewire (device (type ds18b20) (pin 4))))))\n"));
		settings_dialog dialog(path, true, hull);
		QListWidget    *pins = nullptr;

		for (QListWidget *l : dialog.findChildren<QListWidget *>())
			if (l->accessibleName() == QStringLiteral("Thermometers on its pins"))
				pins = l;
		check(pins != nullptr && pins->count() == 1 && pins->item(0)->text() == QStringLiteral("ds18b20 on pin 4"),
		      "a board's thermometer listed by its pin",
		      pins == nullptr || pins->count() == 0 ? QString() : pins->item(0)->text());
		QTimer::singleShot(100, &dialog, [] {
			for (QWidget *w : QApplication::topLevelWidgets()) {
				auto *asked = qobject_cast<QDialog *>(w);

				if (asked == nullptr || !asked->isVisible() ||
				    asked->windowTitle() != QStringLiteral("Add Thermometer"))
					continue;
				const QList<QLineEdit *> edits = asked->findChildren<QLineEdit *>();

				if (edits.size() == 3) {
					edits[0]->setText(QStringLiteral("15"));
					edits[1]->setText(QStringLiteral("28-0123456789AB"));
					edits[2]->setText(QStringLiteral("outdoor"));
				}
				asked->accept();
			}
		});
		for (QPushButton *b : dialog.findChildren<QPushButton *>())
			if (b->text() == QStringLiteral("Add &Thermometer..."))
				b->click();
		dialog.accept();
		const QString written = read(path);

		check(written.contains(QStringLiteral("(device (type ds18b20) (pin 4))")) &&
		          written.contains(QStringLiteral(
		              "(device (type ds18b20) (pin 15) (address \"28-0123456789ab\") (name outdoor))")),
		      "a thermometer added to another pin", written);
	}

	/* A display added to an ESP's SPI, its light left out as an e-paper has
	 * none, and no second one beside it. */
	{
		const QString path = write(dir, QStringLiteral("sign"),
		                           QStringLiteral("(machine (backend pc) (source \"image:./fw.conf\")\n"
		                                          "  (tuning (pc (machine esp32c6))))\n"));
		settings_dialog dialog(path, true, hull);
		QListWidget    *shown = nullptr;
		unsigned        asked_times = 0u;
		unsigned        carded_times = 0u;
		QTimer          answer;

		for (QListWidget *l : dialog.findChildren<QListWidget *>())
			if (l->accessibleName() == QStringLiteral("On its SPI"))
				shown = l;
		QObject::connect(&answer, &QTimer::timeout, &dialog, [&asked_times, &carded_times] {
			static const struct {
				const char *name;
				const char *value;
			} given[] = { { "clock", "7" }, { "data", "6" }, { "select", "14" }, { "dc", "15" }, { "reset", "21" },
				      { "light", "3" }, { "busy", "22" }, { "width", "128" }, { "height", "296" } };

			for (QWidget *w : QApplication::topLevelWidgets()) {
				auto *asked = qobject_cast<QDialog *>(w);

				if (asked != nullptr && asked->isVisible() && asked->windowTitle() == QStringLiteral("Add SD Card")) {
					carded_times++;
					asked->findChild<QLineEdit *>(QStringLiteral("select"))->setText(QStringLiteral("5"));
					asked->findChild<QLineEdit *>(QStringLiteral("size"))->setText(QStringLiteral("4g"));
					asked->accept();
					continue;
				}
				if (asked == nullptr || !asked->isVisible() || asked->windowTitle() != QStringLiteral("Add Display"))
					continue;
				asked_times++;
				asked->findChildren<QComboBox *>()[0]->setCurrentText(QStringLiteral("ssd1680"));
				for (const auto &g : given)
					if (auto *edit = asked->findChild<QLineEdit *>(QString::fromLatin1(g.name)))
						edit->setText(QString::fromLatin1(g.value));
				asked->accept();
			}
		});
		answer.start(100);
		for (int i = 0; i < 2; i++)
			for (QPushButton *b : dialog.findChildren<QPushButton *>())
				if (b->text() == QStringLiteral("Add &Display...") ||
				    (i == 0 && b->text() == QStringLiteral("Add SD &Card...")))
					b->click();
		answer.stop();
		check(shown != nullptr && shown->count() == 2 && carded_times == 1u && asked_times == 1u &&
		          shown->item(0)->text() == QStringLiteral("ssd1680 on spi2"),
		      "a display listed by its bus, and one of them",
		      shown == nullptr || shown->count() == 0 ? QString() : shown->item(0)->text());
		dialog.accept();
		check(read(path).contains(QStringLiteral("(device (type ssd1680) (bus spi2) (clock 7) (data 6) (select 14) "
		                                         "(dc 15) (reset 21) (busy 22) (width 128) (height 296))")) &&
		          read(path).contains(QStringLiteral("(device (type sd_card) (bus spi2) (select 5) (size \"4G\"))")) &&
		          dialog.result() == QDialog::Accepted,
		      "a display added to its SPI, the planner taking it", read(path));
	}

	/* On an ESP32-CAM's own pins for a card, which ask for no select. */
	{
		const QString path = write(dir, QStringLiteral("camera"),
		                           QStringLiteral("(machine (backend pc) (source \"image:./fw.conf\")\n"
		                                          "  (tuning (pc (machine esp32-cam))))\n"));
		settings_dialog dialog(path, true, hull);
		bool            asks = true;

		QTimer::singleShot(100, &dialog, [&asks] {
			for (QWidget *w : QApplication::topLevelWidgets()) {
				auto *asked = qobject_cast<QDialog *>(w);

				if (asked == nullptr || !asked->isVisible() || asked->windowTitle() != QStringLiteral("Add SD Card"))
					continue;
				asked->findChildren<QComboBox *>()[0]->setCurrentText(QStringLiteral("sdmmc"));
				asks = asked->findChild<QLineEdit *>(QStringLiteral("select"))->isEnabled();
				asked->findChild<QLineEdit *>(QStringLiteral("size"))->setText(QStringLiteral("64M"));
				asked->accept();
			}
		});
		for (QPushButton *b : dialog.findChildren<QPushButton *>())
			if (b->text() == QStringLiteral("Add SD &Card..."))
				b->click();
		dialog.accept();
		check(!asks && read(path).contains(QStringLiteral("(device (type sd_card) (bus sdmmc) (size \"64M\"))")) &&
		          dialog.result() == QDialog::Accepted,
		      "a card on an ESP32-CAM's own pins, with no select", read(path));
	}

	/* A board's parts: listed from the file, one added by Add Part, one
	 * removed, the rest of (tuning (pc ...)) kept. */
	{
		const QString path = write(dir, QStringLiteral("esp3"),
		                           QStringLiteral("(machine (backend pc) (source \"image:./fw.conf\")\n"
		                                          "  (tuning (pc (machine esp32-devkitc)\n"
		                                          "    (i2c (device (type sht31) (address \"0x45\") (name outdoor))\n"
		                                          "      (device (type ssd1306))))))\n"));
		settings_dialog dialog(path, true, hull);
		QListWidget    *parts = nullptr;

		for (QListWidget *l : dialog.findChildren<QListWidget *>())
			if (l->accessibleName() == QStringLiteral("On its I2C bus"))
				parts = l;
		check(parts != nullptr && parts->count() == 2 &&
		          parts->item(0)->text() == QStringLiteral("outdoor: sht31 at 0x45") &&
		          parts->item(1)->text() == QStringLiteral("ssd1306"),
		      "a board's parts listed, by name, kind and address",
		      parts == nullptr ? QString() : QString::number(parts->count()));
		if (parts != nullptr && parts->count() == 2) {
			QTimer::singleShot(100, &dialog, [] {
				for (QWidget *w : QApplication::topLevelWidgets()) {
					auto *asked = qobject_cast<QDialog *>(w);

					if (asked == nullptr || !asked->isVisible() || asked->windowTitle() != QStringLiteral("Add Part"))
						continue;
					auto *kind = asked->findChild<QComboBox *>();
					const QList<QLineEdit *> edits = asked->findChildren<QLineEdit *>();

					if (kind != nullptr && edits.size() == 3) {
						kind->setCurrentIndex(kind->findText(QStringLiteral("bme280")));
						edits[0]->setText(QStringLiteral("0x76"));
						edits[1]->setText(QStringLiteral("indoor"));
						edits[2]->setText(QStringLiteral("gpio21-22"));
					}
					asked->accept();
				}
			});
			for (QPushButton *b : dialog.findChildren<QPushButton *>())
				if (b->text() == QStringLiteral("Add &Part..."))
					b->click();
			check(parts->count() == 3 &&
			          parts->item(2)->text() == QStringLiteral("indoor: bme280 at 0x76 on gpio21-22"),
			      "a part added through its dialog", parts->count() == 3 ? parts->item(2)->text() : QString());
			delete parts->item(1);
			dialog.accept();
		}
		const QString written = read(path);

		check(written.contains(QStringLiteral("(device (type sht31) (address \"0x45\") (name outdoor))")) &&
		          written.contains(QStringLiteral("(device (type bme280) (address \"0x76\") (name indoor) (bus \"gpio21-22\"))")) &&
		          !written.contains(QStringLiteral("ssd1306")) && written.contains(QStringLiteral("(machine esp32-devkitc)")),
		      "one part removed, one added, the board kept", written);
		/* The list a record a line, as written: the planner's resolved
		 * machine is still one line, its parts in it, as the window
		 * reads it. */
		QProcess plan;

		plan.setWorkingDirectory(dir);
		plan.start(hull, { QStringLiteral("plan"), QStringLiteral("--resolved"), QStringLiteral("-f"), path });
		plan.waitForFinished(30000);
		const QStringList resolved = QString::fromUtf8(plan.readAllStandardOutput())
		                                 .split(QLatin1Char('\n'))
		                                 .filter(QRegularExpression(QStringLiteral("^\\(machine ")));

		check(resolved.size() == 1 && resolved.first().contains(QStringLiteral("(name indoor) (bus \"gpio21-22\"))")) &&
		          resolved.first().endsWith(QLatin1Char(')')),
		      "the resolved machine one line, its parts in it", resolved.join(QStringLiteral(" || ")));
	}

	/* A NES: its command, the ROM and hull-nes's flags, and its window. */
	{
		const QString path = write(dir, QStringLiteral("nes"),
		                           QStringLiteral("(machine (backend nes) (source \"dir:./game\") "
		                                          "(command \"smb.nes\"))\n"));
		settings_dialog dialog(path, false, hull);
		const QSet<QString> labels = offered(dialog);

		check(labels.contains(QStringLiteral("Command")) && labels.contains(QStringLiteral("Screen")),
		      "a NES has its command and screen", list(labels));
		for (const char *refused : { "Memory", "Processors", "Network", "Forwarded ports", "Shared folders" })
			check(!labels.contains(QString::fromLatin1(refused)), refused, list(labels));
	}

	/* What was not touched keeps its spelling, whatever it is: a string
	 * with escapes in it, a value with a comment after it. */
	{
		const QString text = QStringLiteral("(machine (source \"dir:./rootfs\") (command \"true\")\n"
		                                    "  (workdir \"/srv/a\\\\b\")\n"
		                                    "  (cpus 2 ; as the old box had\n  ))\n");
		const QString path = write(dir, QStringLiteral("spelt"), text);
		settings_dialog dialog(path, false, hull);

		dialog.accept();
		check(dialog.result() == QDialog::Accepted, "an untouched OK is taken, a comment in a value");
		check(read(path) == text, "an untouched OK writes no string again", read(path));
	}

	/* A command's words with quotes in them, shown so that a change to
	 * one leaves the others what they were. */
	{
		const QString path = write(dir, QStringLiteral("said"),
		                           QStringLiteral("(machine (source \"dir:./rootfs\")\n"
		                                          "  (command \"sh\" \"-c\" \"echo \\\"hi\\\" a\\\\b\" \"\"))\n"));
		settings_dialog dialog(path, false, hull);
		QComboBox      *command = field(dialog, QStringLiteral("Command"));

		check(command != nullptr, "a machine's command is offered");
		if (command != nullptr) {
			command->setEditText(command->currentText().replace(QStringLiteral("hi"), QStringLiteral("ho")));
			dialog.accept();
			check(read(path).contains(
			          QStringLiteral("(command \"sh\" \"-c\" \"echo \\\"ho\\\" a\\\\b\" \"\")")),
			      "one word of a command changed, its quotes and an empty word kept", read(path));
		}
	}

	/* The file changed by an editor while the dialog was open: said, and
	 * what the editor wrote kept. */
	{
		const QString path = write(dir, QStringLiteral("both"),
		                           QStringLiteral("(machine (source \"dir:./rootfs\") (command \"true\"))\n"));
		settings_dialog dialog(path, false, hull);
		const QString   edited = QStringLiteral("(machine (source \"dir:./rootfs\") (command \"false\"))\n");
		QComboBox      *cpus = field(dialog, QStringLiteral("Processors"));

		write(dir, QStringLiteral("both"), edited);
		if (cpus != nullptr)
			cpus->setEditText(QStringLiteral("3"));
		dialog.accept();
		check(cpus != nullptr && read(path) == edited, "a change made meanwhile is not written over", read(path));
		check(dialog.result() != QDialog::Accepted, "and OK says so");
	}

	/* A NES's game changed: shown by its title, the new one copied into
	 * the machine's ./game, which it keeps its game in, the command's
	 * flags kept. */
	{
		QByteArray rom(16 + 16384 + 8192, '\0');

		rom.replace(0, 4, QByteArray("NES\x1a", 4));
		rom[4] = 1;
		rom[5] = 1;
		QDir().mkpath(dir + QStringLiteral("/elsewhere"));
		{
			QFile first(dir + QStringLiteral("/game/first.nes"));
			QFile second(dir + QStringLiteral("/elsewhere/Second Game (USA).nes"));

			first.open(QIODevice::WriteOnly);
			first.write(rom);
			second.open(QIODevice::WriteOnly);
			second.write(rom);
		}
		const QString path = write(dir, QStringLiteral("nesgame"),
		                           QStringLiteral("(machine (backend nes) (source \"dir:./game\") "
		                                          "(command \"first.nes\" \"--frames\" \"10\"))\n"));
		settings_dialog dialog(path, false, hull);
		QString         shown;

		for (const QLabel *label : dialog.findChildren<QLabel *>())
			if (label->text().contains(QStringLiteral("NES")))
				shown = label->text();
		check(offered(dialog).contains(QStringLiteral("Game")) && shown == QStringLiteral("first, NES"),
		      "a NES's Settings shows its game, by title and console", shown);
		check(dialog.set_game(dir + QStringLiteral("/elsewhere/Second Game (USA).nes")), "Change Game takes another");
		check(!dialog.set_game(dir + QStringLiteral("/nes.conf")), "and refuses what is no game");
		dialog.accept();
		const QString now = read(path);

		check(now.contains(QStringLiteral("(command \"Second Game (USA).nes\" \"--frames\" \"10\")")) &&
		          now.contains(QStringLiteral("(source \"dir:./game\")")),
		      "its command's first word the new game, its flags kept", now);
		check(QFile(dir + QStringLiteral("/game/Second Game (USA).nes")).size() == rom.size(),
		      "the game copied into the machine's ./game");
	}

	/* A DOS PC: its floppies and discs, its folders as drives; no network. */
	{
		const QString path = write(dir, QStringLiteral("dos"),
		                           QStringLiteral("(machine (backend dosbox) (source \"dir:./c\"))\n"));
		settings_dialog dialog(path, false, hull);
		const QSet<QString> labels = offered(dialog);

		check(labels.contains(QStringLiteral("Floppies and discs")) &&
		          labels.contains(QStringLiteral("Shared folders")) &&
		          labels.contains(QStringLiteral("Memory")),
		      "a DOS PC has its floppies, discs, folders and memory", list(labels));
		check(!labels.contains(QStringLiteral("Network")) &&
		          !labels.contains(QStringLiteral("Forwarded ports")),
		      "and no network or ports", list(labels));
	}

	/* A vm: 3D and sound, as New writes them, and a change written. */
	{
		const QString path = write(dir, QStringLiteral("vm"),
		                           QStringLiteral("(machine (backend vm) (source \"dir:./rootfs\"))\n"));
		settings_dialog dialog(path, false, hull);
		const QSet<QString> labels = offered(dialog);
		QComboBox          *sound = field(dialog, QStringLiteral("Sound"));

		check(labels.contains(QStringLiteral("3D")) && labels.contains(QStringLiteral("Sound")) &&
		          labels.contains(QStringLiteral("Memory")) && labels.contains(QStringLiteral("Network")),
		      "a vm has 3D and sound beside its memory and network", list(labels));
		if (sound != nullptr) {
			sound->setCurrentIndex(sound->findText(QStringLiteral("virtio")));
			dialog.accept();
		}
		check(read(path).contains(QStringLiteral("(tuning (qemu (sound virtio)))")),
		      "a vm's sound is written as qemu's tuning", read(path));
	}
	/* What New asks, changed after: a vm's hostname, working directory,
	 * overlay and SSH; an Apple II's SSH, its door, and no hostname; a
	 * DOS PC's neither. */
	{
		const QString path = write(dir, QStringLiteral("vm2"),
		                           QStringLiteral("(machine (backend vm) (source \"dir:./rootfs\"))\n"));
		settings_dialog dialog(path, false, hull);
		const QSet<QString> labels = offered(dialog);
		QComboBox          *name = field(dialog, QStringLiteral("Hostname"));
		QComboBox          *ssh = field(dialog, QStringLiteral("SSH"));

		for (const char *want : { "Hostname", "Working directory", "Changes to the source", "SSH" })
			check(labels.contains(QString::fromLatin1(want)), want, list(labels));
		if (name != nullptr && ssh != nullptr) {
			name->setEditText(QStringLiteral("box"));
			ssh->setCurrentIndex(ssh->findText(QStringLiteral("true")));
			dialog.accept();
		}
		check(read(path).contains(QStringLiteral("(hostname \"box\")")) &&
		          read(path).contains(QStringLiteral("(ssh true)")),
		      "a hostname and SSH are written", read(path));
	}
	/* A vm's init and environment: a variable the file has shown as
	 * NAME=value, an init chosen written as the path it is. */
	{
		const QString path = write(dir, QStringLiteral("vm3"),
		                           QStringLiteral("(machine (backend vm) (source \"dir:./rootfs\")\n"
		                                          "  (env (FOO \"bar baz\")))\n"));
		settings_dialog dialog(path, false, hull);
		const QSet<QString> labels = offered(dialog);
		QComboBox          *init = field(dialog, QStringLiteral("Init"));
		bool                shown = false;

		check(labels.contains(QStringLiteral("Init")) && labels.contains(QStringLiteral("Environment")),
		      "a vm has its init and environment", list(labels));
		for (const QListWidget *l : dialog.findChildren<QListWidget *>())
			for (int i = 0; i < l->count(); i++)
				shown |= l->item(i)->text() == QStringLiteral("FOO=bar baz");
		check(shown, "a variable shown as NAME=value");
		if (init != nullptr) {
			init->setCurrentIndex(init->findText(QStringLiteral("/sbin/init")));
			dialog.accept();
		}
		check(read(path).contains(QStringLiteral("(init \"/sbin/init\")")) &&
		          read(path).contains(QStringLiteral("(env (FOO \"bar baz\"))")),
		      "an init written, the environment kept as it was", read(path));
	}
	/* A vm's serial lines: a bare name and one with its port, each shown;
	 * one removed, the bare one written back as it was. An Apple II has
	 * no serial port to put on one. */
	{
		const QString path = write(dir, QStringLiteral("vmlines"),
		                           QStringLiteral("(machine (backend vm) (source \"dir:./rootfs\")\n"
		                                          "  (lines \"modem\" (printer (port 3))))\n"));
		settings_dialog dialog(path, false, hull);
		const QSet<QString> labels = offered(dialog);
		QListWidget        *lines = nullptr;

		check(labels.contains(QStringLiteral("Serial lines")), "a vm has serial lines", list(labels));
		for (QListWidget *l : dialog.findChildren<QListWidget *>())
			if (l->accessibleName() == QStringLiteral("Serial lines"))
				lines = l;
		check(lines != nullptr && lines->count() == 2 &&
		          lines->item(0)->text() == QStringLiteral("modem, the lowest port free") &&
		          lines->item(1)->text() == QStringLiteral("printer at COM3"),
		      "each line shown, bare or at its port",
		      lines == nullptr ? QString() : QString::number(lines->count()));
		if (lines != nullptr && lines->count() == 2) {
			delete lines->item(1);
			dialog.accept();
		}
		check(read(path).contains(QStringLiteral("(lines \"modem\")")) &&
		          !read(path).contains(QStringLiteral("printer")),
		      "a line removed, the bare one kept as it was", read(path));
	}
	/* A machine's networks: bare, addressed, and one saying more, which is
	 * shown as written and kept; the bare one removed. */
	{
		const QString path = write(dir, QStringLiteral("segments"),
		                           QStringLiteral("(machine (backend chroot) (source \"dir:./rootfs\")\n"
		                                          "  (segments \"lab\" (dmz (subnet \"10.77.0.0/24\"))\n"
		                                          "    (wan (subnet \"10.78.0.0/24\") (gateway true))))\n"));
		settings_dialog dialog(path, false, hull);
		QListWidget    *networks = nullptr;

		for (QListWidget *l : dialog.findChildren<QListWidget *>())
			if (l->accessibleName() == QStringLiteral("Networks between machines"))
				networks = l;
		check(networks != nullptr && networks->count() == 3 &&
		          networks->item(0)->text() == QStringLiteral("lab") &&
		          networks->item(1)->text() == QStringLiteral("dmz, addressed from 10.77.0.0/24") &&
		          networks->item(2)->text().contains(QStringLiteral("(gateway true)")),
		      "each network shown, bare, addressed, or as it is written",
		      networks == nullptr ? QString() : QString::number(networks->count()));
		if (networks != nullptr && networks->count() == 3) {
			/* A network added through its two questions, the second's
			 * answer a subnet; then one whose subnet has host bits. */
			const auto answer = [](const QString &text) {
				for (QWidget *w : QApplication::topLevelWidgets())
					if (auto *asked = qobject_cast<QInputDialog *>(w); asked != nullptr && asked->isVisible()) {
						asked->setTextValue(text);
						asked->accept();
						return;
					}
			};
			const auto ask = [&](const QString &name, const QString &subnet) {
				QTimer::singleShot(100, &dialog, [=] {
					QTimer::singleShot(100, qApp, [=] { answer(subnet); });
					answer(name);
				});
				for (QPushButton *b : dialog.findChildren<QPushButton *>())
					if (b->text() == QStringLiteral("Add Net&work..."))
						b->click();
			};

			delete networks->item(0);
			ask(QStringLiteral("backbone"), QStringLiteral("10.9.0.0/16"));
			ask(QStringLiteral("wrong"), QStringLiteral("10.9.0.1/16"));
			check(networks->count() == 3, "a subnet with host bits is refused",
			      QString::number(networks->count()));
			dialog.accept();
		}
		check(read(path).contains(QStringLiteral("(dmz (subnet \"10.77.0.0/24\"))")) &&
		          read(path).contains(QStringLiteral("(wan (subnet \"10.78.0.0/24\") (gateway true))")) &&
		          read(path).contains(QStringLiteral("(backbone (subnet \"10.9.0.0/16\"))")) &&
		          !read(path).contains(QStringLiteral("\"lab\"")),
		      "one removed, one added, the others kept as they were written", read(path));
	}
	{
		const QString path = write(dir, QStringLiteral("apple2c"),
		                           QStringLiteral("(machine (backend apple2) (source \"dir:./apple\"))\n"));
		settings_dialog dialog(path, false, hull);
		const QSet<QString> labels = offered(dialog);

		check(labels.contains(QStringLiteral("SSH")) && !labels.contains(QStringLiteral("Hostname")) &&
		          !labels.contains(QStringLiteral("Changes to the source")) &&
		          !labels.contains(QStringLiteral("Environment")) && !labels.contains(QStringLiteral("Init")) &&
		          !labels.contains(QStringLiteral("Serial lines")),
		      "an Apple II has its door and no hostname, overlay or serial line", list(labels));
	}
	{
		const QString path = write(dir, QStringLiteral("dos2"),
		                           QStringLiteral("(machine (backend dosbox) (source \"dir:./c\"))\n"));
		settings_dialog dialog(path, false, hull);
		const QSet<QString> labels = offered(dialog);

		check(!labels.contains(QStringLiteral("SSH")) && !labels.contains(QStringLiteral("Hostname")),
		      "a DOS PC has no SSH or hostname", list(labels));
	}
	/* On disconnect: keep written as chosen, on a DOS PC as on any
	 * machine whose engine the core holds; Default then takes the key
	 * away, the machine following the build's default again. A phone's
	 * is its owner's, and has none. */
	{
		const QString path = write(dir, QStringLiteral("dos3"),
		                           QStringLiteral("(machine (backend dosbox) (source \"dir:./c\"))\n"));
		{
			settings_dialog dialog(path, false, hull);
			QComboBox      *kept = field(dialog, QStringLiteral("On disconnect"));

			check(kept != nullptr && kept->findText(QStringLiteral("keep")) > 0 &&
			          kept->findText(QStringLiteral("stop")) > 0,
			      "a DOS PC offers keep and stop on disconnect", list(offered(dialog)));
			if (kept != nullptr) {
				kept->setCurrentIndex(kept->findText(QStringLiteral("keep")));
				dialog.accept();
			}
		}
		check(read(path).contains(QStringLiteral("(on_disconnect keep)")), "keep is written", read(path));
		{
			settings_dialog dialog(path, false, hull);
			QComboBox      *kept = field(dialog, QStringLiteral("On disconnect"));

			check(kept != nullptr && kept->currentText() == QStringLiteral("keep"), "and shown again");
			if (kept != nullptr) {
				kept->setCurrentIndex(0);
				dialog.accept();
			}
		}
		check(!read(path).contains(QStringLiteral("on_disconnect")), "Default takes it away", read(path));
	}
	{
		const QString path = write(dir, QStringLiteral("phone"),
		                           QStringLiteral("(machine (backend mobile) (source \"phone:serial\"))\n"));
		settings_dialog dialog(path, false, hull);

		check(!offered(dialog).contains(QStringLiteral("On disconnect")),
		      "a phone has no on-disconnect choice", list(offered(dialog)));
	}

	/* A PC: its 3D beside its card, sound and chipset. */
	{
		const QString path = write(dir, QStringLiteral("pc"),
		                           QStringLiteral("(machine (backend pc) (source \"dir:./rootfs\"))\n"));
		settings_dialog dialog(path, true, hull);
		const QSet<QString> labels = offered(dialog);

		check(labels.contains(QStringLiteral("3D")) && labels.contains(QStringLiteral("Sound")) &&
		          labels.contains(QStringLiteral("Chipset")),
		      "a PC has 3D, its sound card and its chipset", list(labels));
	}

	/* The Runs window over a stand-in hull: one host's runs, another that
	 * does not answer. The run past its usual time and the silent host are
	 * said first; grouped by a label, each under its value. */
	{
		const QString fake = dir + QStringLiteral("/fake-hull");
		const qint64  now = QDateTime::currentSecsSinceEpoch();
		const auto    line = [now](const char *id, qint64 began, qint64 took, int status, const char *why,
		                        const char *session) {
			return QStringLiteral("{\"id\":\"%1\",\"state\":\"%2\",\"started\":%3,\"ended\":%4,\"status\":%5,"
			                      "\"why\":\"%6\",\"command\":[\"make\",\"check\"],"
			                      "\"labels\":{\"session\":\"%7\",\"tree\":\"hydra\"}}")
			    .arg(QString::fromLatin1(id), took < 0 ? QStringLiteral("running") : QStringLiteral("ended"))
			    .arg(now - began).arg(took < 0 ? 0 : now - began + took).arg(status)
			    .arg(QString::fromLatin1(why), QString::fromLatin1(session));
		};
		QFile script(fake);

		script.open(QIODevice::WriteOnly);
		script.write("#!/bin/sh\n[ \"$1\" = -H ] && { echo 'ssh: no route to host' >&2; exit 255; }\ncat <<'RUNS'\n[");
		script.write((line("long", 600, -1, 0, "", "ann") + QLatin1Char(',') + line("a", 4000, 60, 0, "ended", "bo") +
		              QLatin1Char(',') + line("b", 5000, 70, 0, "ended", "bo") + QLatin1Char(',') +
		              line("c", 900, 30, 124, "time limit", "ann")
		                  .replace(QStringLiteral("\"why\""),
		                           QStringLiteral("\"disk\":8589930000,\"disk_of\":8589934592,\"why\""))).toUtf8());
		script.write(QStringLiteral(",{\"id\":\"next\",\"state\":\"waiting\",\"pool\":\"tests\",\"started\":%1,"
		                            "\"command\":[\"make\"],\"labels\":{\"session\":\"bo\"}}").arg(now - 5).toUtf8());
		script.write("]\nRUNS\n");
		script.close();
		script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
		{
			QSettings kept(QStringLiteral("hull"), QStringLiteral("hull-gui"));

			kept.setValue(QStringLiteral("runs/hosts"), QStringLiteral("gone"));
			kept.setValue(QStringLiteral("runs/group"), QString());
		}
		runs_dialog  dialog(fake);
		auto        *tree = dialog.findChild<QTreeWidget *>();
		QLabel      *summary = nullptr;
		QElapsedTimer waited;

		for (QLabel *l : dialog.findChildren<QLabel *>())
			if (l->accessibleName() == QStringLiteral("Summary"))
				summary = l;
		waited.start();
		while (waited.elapsed() < 8000 && !(summary->text().contains(QStringLiteral("no route")) &&
		                                    tree->topLevelItemCount() == 5))
			QApplication::processEvents(QEventLoop::AllEvents, 50);
		check(summary->text().startsWith(QStringLiteral("gone: ssh: no route to host. long")) &&
		          summary->text().contains(QStringLiteral("usually 1m10s")) &&
		          summary->text().contains(QStringLiteral("1 running, 1 waiting")) &&
		          summary->text().contains(QStringLiteral("1 failed in the last hour")),
		      "what is wrong is said first: a silent host, a run past its usual time", summary->text());
		check(tree->topLevelItemCount() == 5 &&
		          tree->topLevelItem(1)->text(1) == QStringLiteral("waiting for tests") &&
		          tree->topLevelItem(0)->text(1) == QStringLiteral("running, long") &&
		          tree->topLevelItem(4)->text(1) == QStringLiteral("time limit, 124"),
		      "what runs first, and why one ended", QString::number(tree->topLevelItemCount()));
		check(summary->text().contains(QStringLiteral("has filled its disk")) &&
		          tree->topLevelItem(4)->text(8) == QStringLiteral("8191 of 8192 MiB") &&
		          tree->topLevelItem(0)->text(8).isEmpty(),
		      "a run that failed with its disk full is said", summary->text() + tree->topLevelItem(4)->text(8));
		auto *group = dialog.findChild<QComboBox *>();

		group->setCurrentIndex(group->findData(QStringLiteral("session")));
		emit group->activated(group->currentIndex());
		check(tree->topLevelItemCount() == 2 && tree->topLevelItem(0)->text(0) == QStringLiteral("ann") &&
		          tree->topLevelItem(0)->childCount() == 2 && tree->topLevelItem(1)->childCount() == 3,
		      "by session, each session's together", QString::number(tree->topLevelItemCount()));
	}

	/* Power Cuts over a stand-in hull: the arguments its rows make, each
	 * run's line a row, the counts under them; and Stop, which signals
	 * hull cuts and waits for it. */
	{
		const QString fake = dir + QStringLiteral("/fake-cuts");
		const QString asked = dir + QStringLiteral("/cuts-asked");
		QFile         script(fake);

		script.open(QIODevice::WriteOnly);
		script.write(QStringLiteral(
		                 "#!/bin/sh\n"
		                 "echo \"$*\" >> '%1'\n"
		                 "case \"$*\" in\n"
		                 "*slow*) trap 'echo \"hull cuts: stopped by signal 15 at cut 1, its run stopped\" >&2; exit 143' TERM\n"
		                 "  while :; do sleep 0.1; done ;;\n"
		                 "esac\n"
		                 "printf 'cut 1: old\\ncut 2: nothing within 60 s\\ncut 3: new\\n'\n"
		                 "echo 'hull cuts: 1 to 3: old 1, new 1, nothing 1'\n"
		                 "exit 1\n")
		                 .arg(asked)
		                 .toUtf8());
		script.close();
		script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
		const QString board = write(dir, QStringLiteral("cutboard"),
		                            QStringLiteral("(machine (backend pc) (source \"image:./fw.conf\") "
		                                           "(tuning (pc (machine esp32-devkitc))))\n"));
		power_dialog dialog(power_dialog::cuts, fake, board);
		auto       *boots = dialog.findChild<QTableWidget *>();
		QString     why;

		check(dialog.arguments(&why).isEmpty() && !why.isEmpty(), "no boots, no run", why);
		boots->setItem(0, 0, new QTableWidgetItem(QStringLiteral("old")));
		boots->setItem(0, 1, new QTableWidgetItem(QStringLiteral("booted old")));
		boots->setItem(1, 0, new QTableWidgetItem(QStringLiteral("new")));
		check(dialog.arguments(&why).isEmpty(), "a name with no pattern refused", why);
		boots->setItem(1, 1, new QTableWidgetItem(QStringLiteral("booted new")));
		for (QSpinBox *box : dialog.findChildren<QSpinBox *>())
			if (box->specialValueText() == QStringLiteral("the last operation"))
				box->setValue(3);
		const QStringList words = dialog.arguments(&why);

		check(words == QStringList{ QStringLiteral("cuts"), QStringLiteral("-f"), board, QStringLiteral("--boots"),
		                            QStringLiteral("old"), QStringLiteral("booted old"), QStringLiteral("--boots"),
		                            QStringLiteral("new"), QStringLiteral("booted new"), QStringLiteral("--to"),
		                            QStringLiteral("3") },
		      "the rows' arguments, in order, the defaults left out", words.join(QLatin1Char('|')));
		QPushButton *start = nullptr;
		QPushButton *stop = nullptr;

		for (QPushButton *b : dialog.findChildren<QPushButton *>()) {
			if (b->text() == QStringLiteral("&Start"))
				start = b;
			if (b->text() == QStringLiteral("St&op"))
				stop = b;
		}
		auto *runs = dialog.findChild<QTreeWidget *>();
		QElapsedTimer waited;

		start->click();
		waited.start();
		while (!start->isEnabled() && waited.elapsed() < 10000)
			QApplication::processEvents(QEventLoop::AllEvents, 50);
		QString summary;

		for (QLabel *l : dialog.findChildren<QLabel *>())
			if (l->text().contains(QStringLiteral("nothing 1")))
				summary = l->text();
		check(runs->topLevelItemCount() == 3 && runs->topLevelItem(1)->text(0) == QStringLiteral("2") &&
		          runs->topLevelItem(1)->text(1) == QStringLiteral("nothing within 60 s"),
		      "each cut a row, as it came", QString::number(runs->topLevelItemCount()));
		check(summary == QStringLiteral("1 to 3: old 1, new 1, nothing 1"), "the counts under them", summary);
		boots->setItem(2, 0, new QTableWidgetItem(QStringLiteral("slow")));
		boots->setItem(2, 1, new QTableWidgetItem(QStringLiteral("slow")));
		start->click();
		waited.restart();
		while (waited.elapsed() < 500)
			QApplication::processEvents(QEventLoop::AllEvents, 50);
		check(stop->isEnabled(), "Stop offered while it runs");
		stop->click();
		waited.restart();
		while (!start->isEnabled() && waited.elapsed() < 10000)
			QApplication::processEvents(QEventLoop::AllEvents, 50);
		summary.clear();
		for (QLabel *l : dialog.findChildren<QLabel *>())
			if (l->text().startsWith(QStringLiteral("stopped by signal")))
				summary = l->text();
		check(start->isEnabled() && !summary.isEmpty(), "Stop ended it, in its own words", summary);

		power_dialog none(power_dialog::cuts, dir + QStringLiteral("/no-such-hull"), board);
		auto        *table = none.findChild<QTableWidget *>();

		table->setItem(0, 0, new QTableWidgetItem(QStringLiteral("old")));
		table->setItem(0, 1, new QTableWidgetItem(QStringLiteral("old")));
		for (QPushButton *b : none.findChildren<QPushButton *>())
			if (b->text() == QStringLiteral("&Start"))
				start = b;
		start->click();
		waited.restart();
		while (!start->isEnabled() && waited.elapsed() < 5000)
			QApplication::processEvents(QEventLoop::AllEvents, 50);
		check(start->isEnabled(), "a hull that cannot start leaves Start offered again");
	}

	/* Fleet over the same stand-in: its arguments, a unit a row. */
	{
		const QString fake = dir + QStringLiteral("/fake-fleet");
		QFile         script(fake);

		script.open(QIODevice::WriteOnly);
		script.write("#!/bin/sh\n"
		             "printf 'unit 1: alive, up 1.5 s after its supply cycled; 3 resets, its flash run away 0 times\\n'\n"
		             "printf 'unit 2: dead, not up 60 s after its supply cycled; 4 resets, its flash run away 2 times: (seed 2) makes it again\\n'\n"
		             "echo 'hull fleet: 1 of 2 units dead after 600 s each and a power cycle; 7 resets, 2 runaways in all'\n"
		             "exit 1\n");
		script.close();
		script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
		const QString board = dir + QStringLiteral("/cutboard.conf");
		power_dialog  dialog(power_dialog::fleet, fake, board);
		QString       why;

		check(dialog.arguments(&why).isEmpty() && !why.isEmpty(), "no line of a unit that is up, no fleet", why);
		dialog.findChild<QLineEdit *>()->setText(QStringLiteral("^up"));
		const QStringList words = dialog.arguments(&why);

		check(words == QStringList{ QStringLiteral("fleet"), QStringLiteral("-f"), board, QStringLiteral("--units"),
		                            QStringLiteral("100"), QStringLiteral("--for"), QStringLiteral("600"),
		                            QStringLiteral("--alive"), QStringLiteral("^up") },
		      "a fleet's arguments, the defaults left out", words.join(QLatin1Char('|')));
		QPushButton *start = nullptr;

		for (QPushButton *b : dialog.findChildren<QPushButton *>())
			if (b->text() == QStringLiteral("&Start"))
				start = b;
		auto         *runs = dialog.findChild<QTreeWidget *>();
		QElapsedTimer waited;

		start->click();
		waited.start();
		while (!start->isEnabled() && waited.elapsed() < 10000)
			QApplication::processEvents(QEventLoop::AllEvents, 50);
		check(runs->topLevelItemCount() == 2 && runs->topLevelItem(1)->text(1) == QStringLiteral("dead") &&
		          runs->topLevelItem(1)->text(2).endsWith(QStringLiteral("(seed 2) makes it again")),
		      "a unit a row, its end and how", QString::number(runs->topLevelItemCount()));
	}

	/* Board Parts over a stand-in hull: a sensor's measures shown and one
	 * set, as `i2c NAME WHAT VALUE`; a display's picture drawn from `i2c
	 * NAME picture`, a pixel to four. */
	{
		const QString fake = dir + QStringLiteral("/fake-parts");
		const QString asked = dir + QStringLiteral("/parts-asked");
		QFile         script(fake);

		script.open(QIODevice::WriteOnly);
		script.write(QStringLiteral(
		                 "#!/bin/sh\n"
		                 "[ \"$1 $2\" = 'screenshot b1' ] && { cp '%2' \"$3\"; exit; }\n"
		                 "[ \"$1 $2 $3\" = 'exec b1 --' ] || exit 2\n"
		                 "if [ \"$4\" = onewire ]; then\n"
		                 "case \"$5 $6\" in\n"
		                 "' ') echo 'outdoor ds18b20 PB4 28-0123456789ab' ;;\n"
		                 "'outdoor ') echo 'temperature -3.5000 C' ;;\n"
		                 "'outdoor temperature') echo \"$*\" >> '%1' ;;\n"
		                 "esac\n"
		                 "exit 0\n"
		                 "fi\n"
		                 "[ \"$4\" = i2c ] || [ \"$4\" = spi ] || { echo 'no such bus' >&2; exit 1; }\n"
		                 "if [ \"$4\" = spi ]; then\n"
		                 "case \"$5 $6\" in\n"
		                 "' ') printf 'lcd st7789 14\\nslot sd_card PA4\\n' ;;\n"
		                 "'slot ') printf 'card sdhc 8388608\\n'; cat '%1.slot' 2> /dev/null || echo 'state ready' ;;\n"
		                 "'slot out') echo 'state absent' > '%1.slot' ;;\n"
		                 "'slot in') rm -f '%1.slot' ;;\n"
		                 "*) printf 'glass 240 240\\ndisplay on\\n' ;;\n"
		                 "esac\n"
		                 "exit 0\n"
		                 "fi\n"
		                 "shift 4\n"
		                 "case \"$*\" in\n"
		                 "'') printf 'outdoor sht31 0x45\\noled ssd1306 0x3c\\n' ;;\n"
		                 "outdoor) printf 'temperature 21.50 C\\nhumidity 40.00 %%\\n' ;;\n"
		                 "'outdoor temperature '*) echo \"$*\" >> '%1' ;;\n"
		                 "oled) printf '\\342\\226\\200\\n' ;;\n"
		                 "'oled picture') printf '2 2\\n10\\n01\\n' ;;\n"
		                 "*) echo 'no such thing' >&2; exit 1 ;;\n"
		                 "esac\n")
		                 .arg(asked, dir + QStringLiteral("/parts-screen.png"))
		                 .toUtf8());
		script.close();
		script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
		QImage screen(3, 2, QImage::Format_RGB32);

		screen.fill(qRgb(255, 0, 0));
		screen.save(dir + QStringLiteral("/parts-screen.png"));
		parts_dialog  dialog(fake, QStringLiteral("b1"));
		auto         *tree = dialog.findChild<QTreeWidget *>();
		QLabel       *picture = nullptr;

		for (QLabel *l : dialog.findChildren<QLabel *>())
			if (l->accessibleName() == QStringLiteral("Picture"))
				picture = l;
		QApplication::processEvents();
		check(tree->topLevelItemCount() == 5 && tree->topLevelItem(0)->text(0) == QStringLiteral("outdoor") &&
		          tree->topLevelItem(1)->text(1) == QStringLiteral("ssd1306"),
		      "the board's parts listed", QString::number(tree->topLevelItemCount()));
		QDoubleSpinBox *temperature = nullptr;

		for (QDoubleSpinBox *box : dialog.findChildren<QDoubleSpinBox *>())
			if (box->accessibleName() == QStringLiteral("temperature"))
				temperature = box;
		check(temperature != nullptr && temperature->value() == 21.5 &&
		          dialog.findChildren<QDoubleSpinBox *>().size() == 2,
		      "a sensor's measures shown, each in a box",
		      temperature != nullptr ? QString::number(temperature->value()) : QStringLiteral("none"));
		if (temperature != nullptr) {
			temperature->setValue(30.25);
			/* Typed, and the measures read again before Set is pressed. */
			QElapsedTimer waited;

			waited.start();
			while (waited.elapsed() < 2500)
				QApplication::processEvents(QEventLoop::AllEvents, 50);
			for (QPushButton *set : temperature->parentWidget()->findChildren<QPushButton *>())
				set->click();
		}
		QFile record(asked);

		record.open(QIODevice::ReadOnly);
		const QString recorded = QString::fromUtf8(record.readAll()).trimmed();

		check(recorded == QStringLiteral("outdoor temperature 30.25"), "Set gave the sensor the box's value",
		      recorded);
		check(picture != nullptr && picture->pixmap().isNull(), "a sensor shows no picture");
		tree->setCurrentItem(tree->topLevelItem(1));
		QApplication::processEvents();
		const QImage drawn = picture != nullptr ? picture->pixmap().toImage() : QImage();

		check(drawn.width() == 8 && drawn.height() == 8 && drawn.pixel(1, 1) == qRgb(255, 255, 255) &&
		          drawn.pixel(5, 1) == qRgb(0, 0, 0) && drawn.pixel(6, 6) == qRgb(255, 255, 255),
		      "a display's picture drawn a pixel to four",
		      QStringLiteral("%1x%2").arg(drawn.width()).arg(drawn.height()));
		check(dialog.findChildren<QDoubleSpinBox *>().isEmpty(), "a display has no measures");
		/* One of the same name on a 1-Wire line, set by its own command. */
		tree->setCurrentItem(tree->topLevelItem(2));
		const QImage seen = picture != nullptr ? picture->pixmap().toImage() : QImage();

		check(seen.width() == 3 && seen.height() == 2 && seen.pixel(1, 1) == qRgb(255, 0, 0),
		      "a colour display's picture, `hull screenshot`'s",
		      QStringLiteral("%1x%2").arg(seen.width()).arg(seen.height()));
		/* An SD card taken out of its socket, and put back. */
		tree->setCurrentItem(tree->topLevelItem(3));
		for (const char *does : { "Take &Out", "Put &In" }) {
			QPushButton *plug = nullptr;

			for (QPushButton *b : dialog.findChildren<QPushButton *>())
				if (b->text() == QLatin1String(does))
					plug = b;
			check(plug != nullptr, "a card's socket has its button", QString::fromLatin1(does));
			if (plug != nullptr)
				plug->click();
			check(QFile::exists(asked + QStringLiteral(".slot")) == (does[0] == 'T'), "a card is taken out and put in",
			      QString::fromLatin1(does));
		}
		QTreeWidgetItem *wired = tree->topLevelItem(4);

		tree->setCurrentItem(wired);
		for (QDoubleSpinBox *box : dialog.findChildren<QDoubleSpinBox *>()) {
			check(box->value() == -3.5, "a thermometer's measure shown", QString::number(box->value()));
			box->setValue(-10.25);
			for (QPushButton *set : box->parentWidget()->findChildren<QPushButton *>())
				set->click();
		}
		record.seek(0);
		const QString both = QString::fromUtf8(record.readAll()).trimmed();

		check(wired != nullptr && wired->text(2) == QStringLiteral("pin PB4") &&
		          both.endsWith(QStringLiteral("exec b1 -- onewire outdoor temperature -10.25")),
		      "a thermometer on a pin is set by `onewire`", both);
	}

	/* Snapshots closed while `hull snapshot` is at the machine's disks: a
	 * restore ended between two of them leaves one disk as it was at the
	 * snapshot and the other as it is now. */
	{
		const QString fake = dir + QStringLiteral("/fake-snapshot");
		const QString restored = dir + QStringLiteral("/both-restored");
		QFile         script(fake);

		script.open(QIODevice::WriteOnly);
		script.write(QStringLiteral("#!/bin/sh\n"
		                            "[ \"$2\" = ls ] && { printf 'before\\t2026-01-01 10:00\\n'; exit 0; }\n"
		                            "sleep 1.5\n"
		                            ": > '%1'\n").arg(restored).toUtf8());
		script.close();
		script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
		{
			snapshots_dialog dialog(fake, dir + QStringLiteral("/two-disks.conf"), QStringLiteral("two"));
			QElapsedTimer    waited;

			QTimer::singleShot(200, &dialog, [] {
				if (auto *asked = qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
					asked->button(QMessageBox::Yes)->click();
			});
			dialog.show();
			for (QPushButton *b : dialog.findChildren<QPushButton *>())
				if (b->text() == QStringLiteral("&Restore"))
					b->click();
			QTimer::singleShot(300, &dialog, [&dialog] { dialog.reject(); });
			waited.start();
			while (dialog.isVisible() && waited.elapsed() < 15000)
				QApplication::processEvents(QEventLoop::AllEvents, 50);
			check(!dialog.isVisible(), "Snapshots closes, once its command has ended");
		}
		check(QFile::exists(restored), "a restore is not ended half way by closing the window on it");
	}

	/* A pull that fails: why, not only that it did. */
	{
		const QString fake = dir + QStringLiteral("/fake-pull");
		QFile         script(fake);

		script.open(QIODevice::WriteOnly);
		script.write("#!/bin/sh\n"
		             "if [ \"$1\" = pull ]; then\n"
		             "\techo 'hull: pull: nosuch:1: the registry has none of that name'\n"
		             "\tsleep 0.5; exit 1\n"
		             "fi\n"
		             "echo \"f:1:1: web on ns (ns): source.ref.nosuch: rejected: not in the store: hull pull nosuch:1\"\n"
		             "exit 1\n");
		script.close();
		script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);

		new_machine_dialog dialog(fake, {}, QStringLiteral("nosuch:1"));
		QString            said;

		for (QLineEdit *edit : dialog.findChildren<QLineEdit *>())
			if (edit->text().startsWith(machines_home()))
				edit->setText(dir + QStringLiteral("/pulled"));
		QTimer::singleShot(1500, &dialog, [] {
			if (auto *asked = qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
				asked->button(QMessageBox::Yes)->click();
		});
		dialog.accept();
		for (const QLabel *label : dialog.findChildren<QLabel *>())
			if (label->text().startsWith(QStringLiteral("hull pull nosuch:1 failed")))
				said = label->text();
		check(said.contains(QStringLiteral("the registry has none of that name")), "a pull's failure says why", said);
	}

	/* A key held as a VNC screen loses the keyboard -- Alt, of the Alt+Tab
	 * that leaves it -- let go of in the guest, which has no other way to
	 * know. */
	{
		struct sockaddr_in at;
		socklen_t          length = sizeof at;
		const int          server = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);

		memset(&at, 0, sizeof at);
		at.sin_family = AF_INET;
		at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		check(server >= 0 && bind(server, reinterpret_cast<struct sockaddr *>(&at), sizeof at) == 0 &&
		          listen(server, 1) == 0 &&
		          getsockname(server, reinterpret_cast<struct sockaddr *>(&at), &length) == 0,
		      "a port for a VNC server");
		vnc_view   view(QStringLiteral("127.0.0.1"), ntohs(at.sin_port));
		QString    why;
		QByteArray got;
		const bool opened = view.open(&why);
		const int  peer = opened ? accept(server, nullptr, nullptr) : -1;
		/* Its version, no password, the result, a 64x48 screen of no name. */
		const QByteArray hello = QByteArrayLiteral("RFB 003.008\n\x01\x01") + QByteArray(4, '\0') +
		                         QByteArrayLiteral("\x00\x40\x00\x30") + QByteArray(20, '\0');
		QElapsedTimer waited;

		check(peer >= 0 && send(peer, hello.constData(), size_t(hello.size()), MSG_NOSIGNAL) == hello.size(),
		      "a screen by VNC opens", why);
		waited.start();
		while (view.frame_size().isEmpty() && waited.elapsed() < 5000)
			QApplication::processEvents(QEventLoop::AllEvents, 50);
		QKeyEvent   alt(QEvent::KeyPress, Qt::Key_Alt, Qt::NoModifier, 64u, 0u, 0u);
		QFocusEvent left(QEvent::FocusOut, Qt::ActiveWindowFocusReason);

		QApplication::sendEvent(&view, &alt);
		QApplication::sendEvent(&view, &left);
		if (peer >= 0) {
			char    bytes[4096];
			ssize_t n;

			while ((n = recv(peer, bytes, sizeof bytes, MSG_DONTWAIT)) > 0)
				got.append(bytes, n);
			close(peer);
		}
		close(server);
		check(got.contains(QByteArrayLiteral("\x04\x01\x00\x00\x00\x00\xff\xe9")), "Alt pressed is the guest's");
		check(got.endsWith(QByteArrayLiteral("\x04\x00\x00\x00\x00\x00\xff\xe9")),
		      "and let go of as the screen loses the keyboard", QString::fromLatin1(got.right(16).toHex()));
	}

	std::printf("settings_test: %d cases, %d failed\n", cases, failures);
	return failures == 0 ? 0 : 1;
}
