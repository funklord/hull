/*
 * settings_dialog.cpp -- see settings_dialog.h.
 */

#include "settings_dialog.h"

#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLineEdit>
#include <QListWidget>
#include <QProcess>
#include <QPushButton>
#include <QFormLayout>
#include <QLabel>
#include <QRegularExpression>
#include <QSaveFile>
#include <QTabWidget>
#include <QVBoxLayout>

#include <qtkit/qtkit_fit.h>

#include "boards.h"
#include "spec.h"
#include "game_browser.h"
#include "game_info.h"
#include "icons.h"
#include "machine_list.h"

static const QString default_choice = QStringLiteral("Default");

static QString source_folder(const QString &text, const QString &file);

/* A (medium ...) record as a line of a Storage list: its type and source. */
static QString medium_line(const QString &record)
{
	const QString w = QStringLiteral("(machine ") + record + QLatin1Char(')');
	const QString type = spec_value(w, { QStringLiteral("medium"), QStringLiteral("type") });
	const QString source = spec_value(w, { QStringLiteral("medium"), QStringLiteral("source") });

	return type.isEmpty() || source.isEmpty() ? QString() : QStringLiteral("%1  %2").arg(type, source);
}

settings_dialog::settings_dialog(const QString &file_path, bool pc, const QString &hull_path,
                                 QWidget *parent)
    : QDialog(parent), file(file_path), hull(hull_path)
{
	QFile in(file);

	setWindowTitle(QStringLiteral("Settings"));
	if (!in.open(QIODevice::ReadOnly)) {
		why = QStringLiteral("%1 cannot be read").arg(file);
		return;
	}
	text = QString::fromUtf8(in.readAll());
	/* One machine's file, or nothing to edit: a probe of the editor. */
	if (spec_with(text, { QStringLiteral("memory") }, QString(), &why).isNull())
		return;
	ok = true;

	auto *layout = new QVBoxLayout(this);

	/* Asks the page in front alone for its height at a width, where
	 * QTabWidget asked every page, hidden ones too, at each switch. */
	pages = new qtkit_tabs;
	layout->addWidget(pages);
	setLayout(layout);
	/* VirtualBox's pages, in its order; those a machine has nothing on
	 * are taken out once filled. */
	for (const char *title : { "System", "Display", "Storage", "Audio", "Network", "Parts", "Serial Ports",
	                           "Shared Folders" })
		page(QString::fromLatin1(title));
	/* What the machine is decides what it takes, as the engines declare:
	 * a NES and an Apple II have no memory, processors, network, ports or
	 * shared folders to set; a DOS PC no network or ports. A backend may
	 * name the class or its engine. */
	const QString backend = spec_value(text, { QStringLiteral("backend") });
	const bool    apple2 = backend == QStringLiteral("apple2") || backend == QStringLiteral("micro");
	const bool    nes = backend == QStringLiteral("nes") || backend == QStringLiteral("console") ||
	                    backend == QStringLiteral("genesis");
	const bool    dos = backend == QStringLiteral("dos") || backend == QStringLiteral("dosbox") ||
	                    backend == QStringLiteral("dosemu");
	const bool    played = apple2 || nes;
	const bool    vm = backend == QStringLiteral("vm") || backend == QStringLiteral("emu") ||
	                   backend == QStringLiteral("qemu");
	/* A microcontroller board, on the pc backend: it boots its firmware
	 * and takes no memory, processors, screen, sound, disks or folders,
	 * which its engine refuses (project.md, Microcontroller boards). */
	const QString board_name = spec_value(text, { QStringLiteral("tuning"), QStringLiteral("pc"),
	                                              QStringLiteral("machine") });
	const bool    board = pc && is_board(board_name);

	page(QStringLiteral("System"));
	if (board) {
		/* Its board, another of the spec's; its firmware, the image it
		 * boots, which a source must be. */
		add(tr("Boa&rd:"), { QStringLiteral("tuning"), QStringLiteral("pc"), QStringLiteral("machine") },
		    board_names(), false, false);
		fields.last().box->removeItem(0);
		for (int i = 0; i < fields.last().box->count(); i++) {
			const QString family = board_family(fields.last().box->itemText(i));

			if (!family.isEmpty())
				fields.last().box->setItemData(i, family, Qt::ToolTipRole);
		}
		add(tr("Firmwar&e:"), { QStringLiteral("source") }, {}, true, true);
		fields.last().box->removeItem(0);
		fields.last().box->setToolTip(tr("image:FILE, the firmware it boots: an ELF, a hex file, or "
		                                 "an ESP32's whole flash image"));
		/* A board's other ways to a network beside its own card: an
		 * ESP's radio and an ESP32's Synopsys MAC beside open_eth, the
		 * emulator's own; an Uno's ENC28J60 beside an Arduino's W5500.
		 * Each shown by its name, written by its value; Default, which
		 * says what it is, writes none, so the board's own default
		 * holds if it changes. */
		const QList<board_card> cards = board_cards(board_name);

		if (!cards.isEmpty()) {
			QStringList values;

			for (const board_card &c : cards)
				values << c.value;
			page(QStringLiteral("Network"));
			add(tr("Network &card:"), { QStringLiteral("tuning"), QStringLiteral("pc"), QStringLiteral("nic") },
			    values, false, false);
			QComboBox *box = fields.last().box;

			box->setItemText(0, tr("Default (%1)").arg(board_default_card(board_name)));
			box->setItemData(0, QStringLiteral(""), Qt::UserRole);
			for (const board_card &c : cards) {
				const int at = box->findText(c.value);

				box->setItemText(at, c.label);
				box->setItemData(at, c.value, Qt::UserRole);
			}
			box->setToolTip(board_family(board_name) == QStringLiteral("AVR, an Arduino") ?
			                tr("The Ethernet chip on its SPI: a W5500, as on the Ethernet Shield 2, or on an "
			                   "Uno's pins an ENC28J60 module") :
			                tr("Default: open_eth, the emulator's own; wifi: an access point beside the "
			                   "chip; emac: its own Ethernet MAC"));
			page(QStringLiteral("System"));
		}
		if (board_family(board_name) == QStringLiteral("ESP32") || board_family(board_name) == QStringLiteral("ESP32-S3")) {
			page(QStringLiteral("Network"));
			/* The air a LoRa radio's frames go on, the ESP32 and S3
			 * boards with one; the planner refuses it on the others. */
			add(tr("&LoRa air:"), { QStringLiteral("tuning"), QStringLiteral("pc"), QStringLiteral("lora") }, {},
			    true, true);
			fields.last().box->setToolTip(tr("The name of the air its radio is on: every board on the same "
			                                 "air hears it, as on one frequency"));
			page(QStringLiteral("System"));
		}
		/* The network firmware has written into it, an access point of
		 * that name beside the chip, WPA2's where it has a password. */
		if (board_has_wifi(board_name)) {
			const QStringList wifi = { QStringLiteral("tuning"), QStringLiteral("pc"), QStringLiteral("wifi") };

			page(QStringLiteral("Network"));
			add(tr("Wi&Fi network:"), wifi + QStringList{ QStringLiteral("ssid") }, {}, true, true);
			fields.last().box->setToolTip(tr("The network the firmware joins, as written into it: an "
			                                 "access point of that name is put beside the chip"));
			add(tr("WiFi &password:"), wifi + QStringList{ QStringLiteral("password") }, {}, true, true);
			fields.last().box->setToolTip(tr("WPA2-Personal's, where the network has one; Default, an "
			                                 "open network"));
			page(QStringLiteral("System"));
		}
		/* What is on its I2C bus -- a sensor, a clock, an EEPROM, the
		 * OLED -- which Board Parts shows and sets while it runs; on the
		 * chips whose bus hull models. */
		if (board_has_wifi(board_name)) {
			auto *add_part_button = new QPushButton(tr("Add &Part..."));

			page(QStringLiteral("Parts"));
			parts = record_list(tr("On its I2C bus:"),
			                    { QStringLiteral("tuning"), QStringLiteral("pc"), QStringLiteral("i2c") },
			                    board_part_line, { add_part_button });
			connect(add_part_button, &QPushButton::clicked, this, &settings_dialog::add_part);
			page(QStringLiteral("System"));
		}
		/* The display and the SD card on its SPI, which Board Parts shows. */
		if (!board_card_buses(board_name).isEmpty()) {
			auto *add_card_button = new QPushButton(tr("Add SD &Card..."));
			QList<QPushButton *> adds;

			if (!board_display_buses(board_name).isEmpty()) {
				auto *add_display_button = new QPushButton(tr("Add &Display..."));

				connect(add_display_button, &QPushButton::clicked, this,
				        [this, board_name] { add_display(board_display_buses(board_name)); });
				adds << add_display_button;
			}
			connect(add_card_button, &QPushButton::clicked, this,
			        [this, board_name] { add_card(board_card_buses(board_name)); });
			adds << add_card_button;
			page(QStringLiteral("Parts"));
			on_spi = record_list(tr("On its SPI:"),
			                     { QStringLiteral("tuning"), QStringLiteral("pc"), QStringLiteral("spi") },
			                     board_part_line, adds);
			page(QStringLiteral("System"));
		}
		/* And on its pins, where hull models a pin's own line. */
		if (board_has_onewire(board_name)) {
			auto *add_thermometer_button = new QPushButton(tr("Add &Thermometer..."));

			page(QStringLiteral("Parts"));
			thermometers = record_list(tr("Thermometers on its pins:"),
			                           { QStringLiteral("tuning"), QStringLiteral("pc"), QStringLiteral("onewire") },
			                           board_part_line, { add_thermometer_button });
			connect(add_thermometer_button, &QPushButton::clicked, this, &settings_dialog::add_thermometer);
			page(QStringLiteral("System"));
		}
	}
	if (!played && !board) {
		add(QStringLiteral("&Memory:"), { QStringLiteral("memory") },
		    { QStringLiteral("256M"), QStringLiteral("512M"), QStringLiteral("1G"), QStringLiteral("2G"),
		      QStringLiteral("4G"), QStringLiteral("8G"), QStringLiteral("16G") },
		    true, true);
		add(QStringLiteral("&Processors:"), { QStringLiteral("cpus") },
		    { QStringLiteral("1"), QStringLiteral("2"), QStringLiteral("4"), QStringLiteral("6"),
		      QStringLiteral("8") },
		    true, false);
	}
	/* A console's game, as New chooses it: shown by its title, changed
	 * from the library; its file the command's first word, its flags
	 * after it kept. */
	if (nes) {
		auto *row = new QHBoxLayout;
		auto *change = new QPushButton(themed_icon(QStringLiteral("input-gaming"), QStringLiteral("game")),
		                               tr("Change &Game..."));

		game_backend = backend == QStringLiteral("console") ? QString() : backend;
		game_shown = new QLabel;
		game_shown->setWordWrap(true);
		row->addWidget(game_shown, 1);
		row->addWidget(change);
		form->addRow(tr("Game:"), row);
		connect(change, &QPushButton::clicked, this, [this]() {
			game_browser library(QString(), game_backend == QStringLiteral("nes") ? game_info::nes : game_info::none,
			                     this);

			if (library.exec() == QDialog::Accepted)
				set_game(library.chosen());
		});
	}
	/* What it runs, New's Command again: Default is the image's own. A
	 * PC or a phone boots and runs nothing of the file's, an Apple II its
	 * disks; a NES's is its ROM and hull-nes's flags. */
	if (!pc && !apple2 && spec_value(text, { QStringLiteral("backend") }) != QStringLiteral("mobile") &&
	    !spec_value(text, { QStringLiteral("source") }).startsWith(QStringLiteral("\"android:")) &&
	    !spec_value(text, { QStringLiteral("source") }).startsWith(QStringLiteral("\"cuttlefish:")) &&
	    !spec_value(text, { QStringLiteral("source") }).startsWith(QStringLiteral("\"phone:")))
		add(QStringLiteral("&Command:"), { QStringLiteral("command") },
		    { QStringLiteral("sleep infinity") }, true, false, true);
	/* What New asks and Settings had no way to change after: a Linux
	 * machine's hostname, working directory and whether its source is
	 * kept as it is; and SSH, the agent's for those, the door for a PC,
	 * a NES and an Apple II. */
	const bool phone = spec_value(text, { QStringLiteral("backend") }) == QStringLiteral("mobile") ||
	                   spec_value(text, { QStringLiteral("source") }).startsWith(QStringLiteral("\"android:")) ||
	                   spec_value(text, { QStringLiteral("source") }).startsWith(QStringLiteral("\"cuttlefish:")) ||
	                   spec_value(text, { QStringLiteral("source") }).startsWith(QStringLiteral("\"phone:"));
	const bool linux_machine = !pc && !played && !dos && !phone;

	if (linux_machine) {
		add(QStringLiteral("Host&name:"), { QStringLiteral("hostname") }, {}, true, true);
		add(QStringLiteral("&Working directory:"), { QStringLiteral("workdir") }, { QStringLiteral("/") }, true,
		    true);
		add(QStringLiteral("Chan&ges to the source:"), { QStringLiteral("mutable") },
		    { QStringLiteral("overlay"), QStringLiteral("direct") }, false, false);
		fields.last().box->setToolTip(QStringLiteral("overlay: the source kept as it is, the machine's "
		                                             "writes elsewhere; direct: written in place"));
		/* Its init, the image's own by Default -- a path in it, systemd's
		 * or another -- and its environment, a variable a line. */
		add(QStringLiteral("&Init:"), { QStringLiteral("init") },
		    { QStringLiteral("/sbin/init"), QStringLiteral("/lib/systemd/systemd") }, true, true);
		auto *add_variable = new QPushButton(QStringLiteral("Add &Variable..."));

		env = record_list(QStringLiteral("Environment:"), QStringLiteral("env"),
		                  [](const QString &record) {
			                  static const QRegularExpression variable(
			                      QStringLiteral("^\\(\\s*([A-Za-z_][A-Za-z0-9_]*)\\s+\"((?:[^\"\\\\]|\\\\.)*)\"\\s*\\)$"));
			                  const QRegularExpressionMatch m = variable.match(record.trimmed());

			                  return m.hasMatch() ? QStringLiteral("%1=%2").arg(m.captured(1), m.captured(2))
			                                      : QString();
		                  },
		                  { add_variable });
		connect(add_variable, &QPushButton::clicked, this, &settings_dialog::add_variable);
	}

	if (!played && !dos) {
		page(QStringLiteral("Network"));
		add(QStringLiteral("&Network:"), { QStringLiteral("network") },
		    { QStringLiteral("nat"), QStringLiteral("none") }, false, false);
	}
	page(QStringLiteral("Display"));
	/* A NES's and an Apple II's screen is their program's window, the
	 * view hull-gui shows being the same program's. A board has none. */
	if (!board)
		add(QStringLiteral("&Screen:"), { QStringLiteral("display") },
		    played ? QStringList{ QStringLiteral("window") }
		           : QStringList{ QStringLiteral("window"), QStringLiteral("vnc"), QStringLiteral("local") },
		    false, false);
	/* 3D, as New offers it: a vm's or emu's by qemu's own tuning, a
	 * PC's by its own; a vm's sound, a PC's card being below. */
	if (vm) {
		add(QStringLiteral("&3D:"), { QStringLiteral("tuning"), QStringLiteral("qemu"), QStringLiteral("gpu") },
		    { QStringLiteral("2d"), QStringLiteral("virgl"), QStringLiteral("venus") }, false, false);
		page(QStringLiteral("Audio"));
		add(QStringLiteral("S&ound:"), { QStringLiteral("tuning"), QStringLiteral("qemu"), QStringLiteral("sound") },
		    { QStringLiteral("virtio"), QStringLiteral("none") }, false, false);
	}
	/* An Apple II's own, (tuning (apple2 ...)): its model, the cards in
	 * its slots -- which a slot can hold is the engine's to say, and the
	 * planner checks it on OK -- the user's ROM dumps and where a disk it
	 * writes is kept; its disks below. */
	if (apple2) {
		const QStringList a2 = { QStringLiteral("tuning"), QStringLiteral("apple2") };

		page(QStringLiteral("System"));
		add(QStringLiteral("&Model:"), a2 + QStringList{ QStringLiteral("model") },
		    { QStringLiteral("apple2e-enhanced"), QStringLiteral("apple2e"), QStringLiteral("apple2-plus"),
		      QStringLiteral("apple2") },
		    false, false);
		add(QStringLiteral("Slot &3:"), a2 + QStringList{ QStringLiteral("slot3") },
		    { QStringLiteral("empty"), QStringLiteral("videohd") }, false, false);
		add(QStringLiteral("Slot &4:"), a2 + QStringList{ QStringLiteral("slot4") },
		    { QStringLiteral("mockingboard"), QStringLiteral("mouse"), QStringLiteral("phasor"),
		      QStringLiteral("empty") },
		    false, false);
		add(QStringLiteral("Slot &5:"), a2 + QStringList{ QStringLiteral("slot5") },
		    { QStringLiteral("empty"), QStringLiteral("z80"), QStringLiteral("mockingboard"),
		      QStringLiteral("phasor"), QStringLiteral("sam") },
		    false, false);
		add(QStringLiteral("Slot &7:"), a2 + QStringList{ QStringLiteral("slot7") },
		    { QStringLiteral("empty"), QStringLiteral("hdd") }, false, false);
		add(QStringLiteral("&ROMs:"), a2 + QStringList{ QStringLiteral("roms") }, {}, true, true);
		fields.last().box->setToolTip(QStringLiteral("A folder of your own ROM dumps, by AppleWin's "
		                                             "file names; hull ships none of Apple's. Default: "
		                                             "~/.local/share/hull/apple2-roms"));
		page(QStringLiteral("Storage"));
		add(QStringLiteral("&Written disks kept in:"), a2 + QStringList{ QStringLiteral("state") },
		    { QStringLiteral("./") }, true, true);
		fields.last().box->setToolTip(QStringLiteral("Where a disk the machine writes is kept, a "
		                                             "copy; Default: write-protected disks"));

		auto *add_floppy = new QPushButton(QStringLiteral("Add &Floppy..."));
		auto *add_hard = new QPushButton(QStringLiteral("Add &Hard Disk..."));

		media = record_list(QStringLiteral("Disks:"), QStringLiteral("media"), medium_line,
		                    { add_floppy, add_hard });
		connect(add_floppy, &QPushButton::clicked, this, [this]() { add_medium(QStringLiteral("floppy")); });
		connect(add_hard, &QPushButton::clicked, this, [this]() { add_medium(QStringLiteral("disk")); });
	}
	/* A DOS PC's floppies and discs, A: and B:, D: on. */
	if (dos) {
		auto *add_floppy = new QPushButton(QStringLiteral("Add &Floppy..."));
		auto *add_disc = new QPushButton(QStringLiteral("Add D&isc..."));

		page(QStringLiteral("Storage"));
		media = record_list(QStringLiteral("Floppies and discs:"), QStringLiteral("media"), medium_line,
		                    { add_floppy, add_disc });
		connect(add_floppy, &QPushButton::clicked, this, [this]() { add_medium(QStringLiteral("floppy")); });
		connect(add_disc, &QPushButton::clicked, this, [this]() { add_medium(QStringLiteral("cdrom")); });
	}
	/* A phone's own, (tuning (mobile ...)): its screen's shape, which an
	 * app is tested against, its GPU and how it runs. Told by its backend
	 * or by its source's kind, a phone's alone. */
	const QString source = spec_value(text, { QStringLiteral("source") });

	if (spec_value(text, { QStringLiteral("backend") }) == QStringLiteral("mobile") ||
	    source.startsWith(QStringLiteral("\"android:")) ||
	    source.startsWith(QStringLiteral("\"cuttlefish:")) ||
	    source.startsWith(QStringLiteral("\"phone:"))) {
		const QStringList mobile = { QStringLiteral("tuning"), QStringLiteral("mobile") };
		/* Its screens are its engine's alone, the emulator's own window or a
		 * Cuttlefish's VNC: the others, which its planner refuses, not
		 * offered unless the file says one. */
		const QString drawn = source.startsWith(QStringLiteral("\"cuttlefish:")) ? QStringLiteral("vnc")
		                                                                          : QStringLiteral("window");

		for (field &f : fields) {
			if (f.path != QStringList{ QStringLiteral("display") })
				continue;
			for (int i = f.box->count() - 1; i > 0; i--) {
				const QString kind = f.box->itemText(i);

				if (kind != drawn && kind != f.was)
					f.box->removeItem(i);
			}
		}

		page(QStringLiteral("Display"));
		add(QStringLiteral("Screen &width:"), mobile + QStringList{ QStringLiteral("width") },
		    { QStringLiteral("720"), QStringLiteral("1080"), QStringLiteral("1440") }, true, false);
		add(QStringLiteral("Screen &height:"), mobile + QStringList{ QStringLiteral("height") },
		    { QStringLiteral("1280"), QStringLiteral("2400"), QStringLiteral("3120") }, true, false);
		add(QStringLiteral("&Density (dpi):"), mobile + QStringList{ QStringLiteral("density") },
		    { QStringLiteral("320"), QStringLiteral("420"), QStringLiteral("560") }, true, false);
		add(QStringLiteral("&GPU:"), mobile + QStringList{ QStringLiteral("gpu") },
		    { QStringLiteral("auto"), QStringLiteral("host"), QStringLiteral("software") }, false,
		    false);
		page(QStringLiteral("System"));
		add(QStringLiteral("&Acceleration:"), mobile + QStringList{ QStringLiteral("accel") },
		    { QStringLiteral("auto"), QStringLiteral("kvm"), QStringLiteral("tcg") }, false, false);
	}
	if (pc && !board) {
		page(QStringLiteral("Network"));
		add(QStringLiteral("Network &card:"),
		    { QStringLiteral("tuning"), QStringLiteral("pc"), QStringLiteral("nic") },
		    { QStringLiteral("e1000"), QStringLiteral("e1000e"), QStringLiteral("rtl8139"),
		      QStringLiteral("pcnet"), QStringLiteral("ne2k_pci"), QStringLiteral("ne2k_isa"),
		      QStringLiteral("virtio"), QStringLiteral("vmxnet3") },
		    false, false);
		page(QStringLiteral("Audio"));
		add(QStringLiteral("S&ound:"),
		    { QStringLiteral("tuning"), QStringLiteral("pc"), QStringLiteral("sound") },
		    { QStringLiteral("ac97"), QStringLiteral("hda"), QStringLiteral("sb16"),
		      QStringLiteral("es1370"), QStringLiteral("adlib"), QStringLiteral("gus"),
		      QStringLiteral("none") },
		    false, false);
		page(QStringLiteral("Display"));
		add(QStringLiteral("&3D:"), { QStringLiteral("tuning"), QStringLiteral("pc"), QStringLiteral("gpu") },
		    { QStringLiteral("virgl"), QStringLiteral("venus") }, false, false);
		page(QStringLiteral("System"));
		add(QStringLiteral("&Pointer:"),
		    { QStringLiteral("tuning"), QStringLiteral("pc"), QStringLiteral("pointer") },
		    { QStringLiteral("tablet"), QStringLiteral("ps2") }, false, false);
		/* A PC's System and Display pages, as VirtualBox's: its chipset,
		 * firmware, TPM and graphics. A board's or a Mac's machine is its
		 * own word, which a chipset list would only offer to replace. */
		if (board_name.isEmpty() || board_name == QStringLiteral("pc") ||
		    board_name == QStringLiteral("q35") || board_name == QStringLiteral("isapc")) {
			add(QStringLiteral("C&hipset:"),
			    { QStringLiteral("tuning"), QStringLiteral("pc"), QStringLiteral("machine") },
			    { QStringLiteral("pc"), QStringLiteral("q35"), QStringLiteral("isapc") }, false,
			    false);
			add(QStringLiteral("Firm&ware:"),
			    { QStringLiteral("tuning"), QStringLiteral("pc"), QStringLiteral("firmware") },
			    { QStringLiteral("bios"), QStringLiteral("uefi"), QStringLiteral("uefi-secure") },
			    false, false);
			add(QStringLiteral("&TPM:"),
			    { QStringLiteral("tuning"), QStringLiteral("pc"), QStringLiteral("tpm") },
			    { QStringLiteral("true"), QStringLiteral("false") }, false, false);
			page(QStringLiteral("Display"));
			add(QStringLiteral("&Graphics:"),
			    { QStringLiteral("tuning"), QStringLiteral("pc"), QStringLiteral("vga") },
			    { QStringLiteral("std"), QStringLiteral("cirrus"), QStringLiteral("vmware"),
			      QStringLiteral("virtio"), QStringLiteral("none") },
			    false, false);
		}
		/* VirtualBox's Boot Order: which of its media the PC starts from,
		 * the installer's disc or the disk it installed on. A source is
		 * required, so it has no Default to fall back on. */
		if (spec_value(text, { QStringLiteral("source") }).startsWith(QStringLiteral("\"media:"))) {
			page(QStringLiteral("System"));
			add(QStringLiteral("&Boot from:"), { QStringLiteral("source") },
			    { QStringLiteral("media:disk"), QStringLiteral("media:cdrom"),
			      QStringLiteral("media:floppy") },
			    false, true);
			fields.last().box->removeItem(0);
		}
		/* How long Stop waits on the guest's own shutdown before the plug
		 * is pulled: Default is the PC's minute, which the core gives.
		 * Last on its page, the keys to the fields above unchanged. */
		page(QStringLiteral("System"));
		add(QStringLiteral("Sh&utdown grace:"), { QStringLiteral("stop_grace") },
		    { QStringLiteral("30s"), QStringLiteral("1m"), QStringLiteral("2m"), QStringLiteral("5m"),
		      QStringLiteral("10m") },
		    true, true);

		/* Its disks and discs, as VirtualBox's Storage page: each record
		 * shown by its type and source, a new one added by its image. */
		auto *add_disk = new QPushButton(QStringLiteral("Add &Disk..."));
		auto *add_disc = new QPushButton(QStringLiteral("Add D&isc..."));
		/* VirtualBox's Media Manager's size: a disk grown, on OK. */
		auto *resize_disk = new QPushButton(QStringLiteral("Resi&ze..."));

		page(QStringLiteral("Storage"));
		media = record_list(QStringLiteral("Disks and discs:"), QStringLiteral("media"),
		                    [](const QString &record) {
			                    const QString w = QStringLiteral("(machine ") + record + QLatin1Char(')');
			                    const QString type = spec_value(w, { QStringLiteral("medium"),
			                                                         QStringLiteral("type") });
			                    const QString source = spec_value(w, { QStringLiteral("medium"),
			                                                           QStringLiteral("source") });

			                    return type.isEmpty() || source.isEmpty() ? QString() :
			                           QStringLiteral("%1  %2").arg(type, source);
		                    },
		                    { add_disk, add_disc, resize_disk });
		connect(resize_disk, &QPushButton::clicked, this, &settings_dialog::resize_medium);
		connect(add_disk, &QPushButton::clicked, this, [this]() { add_medium(QStringLiteral("disk")); });
		connect(add_disc, &QPushButton::clicked, this, [this]() { add_medium(QStringLiteral("cdrom")); });
	}
	/* A vm's or emu's media, its NOR flash and its eMMC (project.md
	 * section 3.15), each added by an image of a size the engine takes,
	 * made in the machine's folder on OK. */
	if (!pc && vm) {
		auto *add_flash = new QPushButton(QStringLiteral("Add &Flash..."));
		auto *add_emmc = new QPushButton(QStringLiteral("Add &eMMC..."));

		page(QStringLiteral("Storage"));
		media = record_list(QStringLiteral("Flash and eMMC:"), QStringLiteral("media"),
		                    [](const QString &record) {
			                    const QString w = QStringLiteral("(machine ") + record + QLatin1Char(')');
			                    const QString type = spec_value(w, { QStringLiteral("medium"),
			                                                         QStringLiteral("type") });
			                    const QString source = spec_value(w, { QStringLiteral("medium"),
			                                                           QStringLiteral("source") });

			                    return type.isEmpty() || source.isEmpty() ? QString() :
			                           QStringLiteral("%1  %2").arg(type, source);
		                    },
		                    { add_flash, add_emmc });
		connect(add_flash, &QPushButton::clicked, this, [this]() { add_storage(QStringLiteral("nor")); });
		connect(add_emmc, &QPushButton::clicked, this, [this]() { add_storage(QStringLiteral("emmc")); });
	}
	/* Every class's that has them: VirtualBox's Port Forwarding and
	 * Shared Folders. A DOS PC shares folders as drives, and has no
	 * network for a port. */
	if (!played && !dos) {
		auto *add_port_button = new QPushButton(QStringLiteral("Add P&ort..."));

		page(QStringLiteral("Network"));
		ports = record_list(QStringLiteral("Forwarded ports:"), QStringLiteral("ports"),
		                    [](const QString &record) {
			                    const QString w = QStringLiteral("(machine ") + record + QLatin1Char(')');
			                    const QString host = spec_value(w, { QStringLiteral("port"),
			                                                         QStringLiteral("host") });
			                    const QString guest = spec_value(w, { QStringLiteral("port"),
			                                                          QStringLiteral("guest") });

			                    return host.isEmpty() || guest.isEmpty() ? QString() :
			                           QStringLiteral("%1 on the machine's address to %2 in it")
			                               .arg(host, guest);
		                    },
		                    { add_port_button });
		connect(add_port_button, &QPushButton::clicked, this, &settings_dialog::add_port);
	}
	/* VirtualBox's Internal Network: a network of hull's by its name, which
	 * every machine naming it is on, and the subnet hull addresses them
	 * from where one is given. A record saying more than that -- IPv6, a
	 * gateway -- is shown as it is written, and kept. */
	if (!played && !phone) {
		auto *add_segment_button = new QPushButton(tr("Add Net&work..."));

		page(QStringLiteral("Network"));
		segments = record_list(tr("Networks between machines:"), QStringLiteral("segments"),
		                       [](const QString &record) {
			                       static const QRegularExpression bare(QStringLiteral("^\"([^\"]*)\"$"));
			                       static const QRegularExpression addressed(
			                           QStringLiteral("^\\(\\s*([a-z0-9-]+)\\s+\\(subnet\\s+\"([^\"]*)\"\\)\\s*\\)$"));
			                       const QRegularExpressionMatch b = bare.match(record.trimmed());
			                       const QRegularExpressionMatch a = addressed.match(record.trimmed());

			                       return b.hasMatch() ? b.captured(1) :
			                              a.hasMatch() ? tr("%1, addressed from %2").arg(a.captured(1), a.captured(2))
			                                           : QString();
		                       },
		                       { add_segment_button }, true);
		connect(add_segment_button, &QPushButton::clicked, this, &settings_dialog::add_segment);
	}
	/* VirtualBox's Serial Ports: each a line of hull's, by its name, at
	 * the port given or the lowest free -- a vm's, a PC's and a DOS
	 * PC's, the machines whose engines put a UART on one. */
	if (vm || (pc && !board) || dos) {
		auto *add_line_button = new QPushButton(QStringLiteral("Add &Line..."));

		page(QStringLiteral("Serial Ports"));
		lines = record_list(QStringLiteral("Serial lines:"), QStringLiteral("lines"),
		                    [](const QString &record) {
			                    static const QRegularExpression bare(QStringLiteral("^\"([^\"]*)\"$"));
			                    static const QRegularExpression ported(
			                        QStringLiteral("^\\(\\s*([A-Za-z0-9_-]+)\\s+\\(port\\s+([1-4])\\)\\s*\\)$"));
			                    const QRegularExpressionMatch b = bare.match(record.trimmed());
			                    const QRegularExpressionMatch p = ported.match(record.trimmed());

			                    return b.hasMatch() ? QStringLiteral("%1, the lowest port free").arg(b.captured(1)) :
			                           p.hasMatch() ? QStringLiteral("%1 at COM%2").arg(p.captured(1), p.captured(2))
			                                        : QString();
		                    },
		                    { add_line_button }, true);
		connect(add_line_button, &QPushButton::clicked, this, &settings_dialog::add_line);
	}
	if (!played && !board) {
		auto *add_folder_button = new QPushButton(QStringLiteral("Add &Folder..."));

		page(QStringLiteral("Shared Folders"));
		folders = record_list(QStringLiteral("Shared folders:"), QStringLiteral("volumes"),
		                      [](const QString &record) {
			                      const QString w = QStringLiteral("(machine ") + record +
			                                        QLatin1Char(')');
			                      const QString host = spec_value(w, { QStringLiteral("volume"),
			                                                           QStringLiteral("host") });
			                      const QString guest = spec_value(w, { QStringLiteral("volume"),
			                                                            QStringLiteral("guest") });
			                      const QString mode = spec_value(w, { QStringLiteral("volume"),
			                                                           QStringLiteral("mode") });

			                      return host.isEmpty() || guest.isEmpty() ? QString() :
			                             QStringLiteral("%1 at %2%3").arg(host, guest,
			                                 mode == QStringLiteral("ro") ? QStringLiteral(", read-only")
			                                                             : QString());
		                      },
		                      { add_folder_button });
		connect(add_folder_button, &QPushButton::clicked, this, &settings_dialog::add_folder);
	}
	/* SSH last on System, after a PC's own fields, whose order is
	 * VirtualBox's. */
	if (!dos && !phone && !board) {
		page(QStringLiteral("System"));
		add(QStringLiteral("&SSH:"), { QStringLiteral("ssh") },
		    linux_machine ? QStringList{ QStringLiteral("true"), QStringLiteral("false"), QStringLiteral("dropbear") }
		                  : QStringList{ QStringLiteral("true"), QStringLiteral("false") },
		    false, false);
	}
	/* What the machine does when the run that started it goes -- hull-gui
	 * quitting, or `hull run` killed: stopped, the default, or kept
	 * running in hull's core. A phone's is its owner's, and takes
	 * neither. Last, after SSH, so the fields before it keep their
	 * order. */
	if (!phone) {
		page(QStringLiteral("System"));
		add(tr("On &disconnect:"), { QStringLiteral("on_disconnect") },
		    { QStringLiteral("stop"), QStringLiteral("keep") }, false, false);
		fields.last().box->setToolTip(tr("When hull-gui quits or the run that started the machine "
		                                 "ends: stop the machine (Default), or keep it running in "
		                                 "hull's core until it is stopped or the core ends"));
	}
	for (int i = pages->count() - 1; i >= 0; i--)
		if (pages->widget(i)->findChildren<QWidget *>().isEmpty())
			delete pages->widget(i);
	pages->setCurrentIndex(0);
	/* Memory first, as the form had it, not the page tabs. */
	if (!fields.isEmpty())
		fields.first().box->setFocus();
	error = new QLabel;
	error->setWordWrap(true);
	layout->addWidget(error);
	show_game();

	auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);

	connect(buttons, &QDialogButtonBox::accepted, this, &settings_dialog::accept);
	connect(buttons, &QDialogButtonBox::rejected, this, &settings_dialog::reject);
	layout->addWidget(buttons);
}

void settings_dialog::page(const QString &title)
{
	for (int i = 0; i < pages->count(); i++)
		if (pages->tabText(i) == title) {
			form = static_cast<QFormLayout *>(pages->widget(i)->layout());
			return;
		}
	auto *widget = new QWidget;

	form = new QFormLayout(widget);
	pages->addTab(widget, title);
}

void settings_dialog::add(const QString &label, const QStringList &path, const QStringList &choices,
                          bool editable, bool quoted, bool words)
{
	auto   *box = new QComboBox;
	field   f{ path, box, spec_value(text, path), quoted, words, QString() };
	QString shown = f.was;

	if (quoted)
		shown = string_value(shown);
	/* Strings as one line, which accept() reads back. */
	if (words && !f.was.isEmpty())
		shown = command_line(command_in(QStringLiteral("(machine (command %1\n))").arg(f.was)));
	f.shown = shown;
	box->addItem(default_choice);
	box->addItems(choices);
	box->setEditable(editable);
	/* What the file says, among the choices or beside them. */
	if (!shown.isEmpty()) {
		if (box->findText(shown) < 0)
			box->addItem(shown);
		box->setCurrentIndex(box->findText(shown));
	}
	form->addRow(label, box);
	fields.append(f);
}

QListWidget *settings_dialog::record_list(const QString &label, const QStringList &path,
                                          const std::function<QString(const QString &)> &describe,
                                          const QList<QPushButton *> &adds, bool atoms)
{
	auto *list = new QListWidget;
	auto *row = new QHBoxLayout;
	auto *remove = new QPushButton(QStringLiteral("&Remove"));
	const QStringList was = spec_forms(text, path, atoms);

	for (const QString &record : was) {
		const QString shown = describe(record);

		/* A record of another shape kept as it was written, shown so. */
		add_record(list, record, shown.isEmpty() ? record.simplified() : shown);
	}
	list->setAccessibleName(QString(label).remove(QLatin1Char(':')));
	list->setCurrentRow(0);
	for (QPushButton *add : adds)
		row->addWidget(add);
	row->addWidget(remove);
	connect(remove, &QPushButton::clicked, this, [list]() { delete list->currentItem(); });
	form->addRow(label, list);
	form->addRow(QString(), row);
	lists.append({ path, list, was });
	return list;
}

void settings_dialog::add_record(QListWidget *list, const QString &record, const QString &shown)
{
	auto *item = new QListWidgetItem(shown);

	item->setData(Qt::UserRole, record);
	list->addItem(item);
}

/* A path chosen in a dialog, named from the machine's folder where it is
 * inside it, as hull.conf's own are; "" with the error said where it
 * cannot be written in a string here. */
QString settings_dialog::folder_path(const QString &chosen)
{
	const QString folder = QFileInfo(file).absolutePath();
	QString       path = QDir(folder).relativeFilePath(chosen);

	if (path.startsWith(QStringLiteral("../")) || QFileInfo(path).isAbsolute())
		path = QFileInfo(chosen).absoluteFilePath();
	else
		path = QStringLiteral("./") + path;
	if (path.contains(QLatin1Char('"')) || path.contains(QLatin1Char('\\'))) {
		error->setText(QStringLiteral("%1: a path with a quote or a backslash is not written here; "
		                              "Edit hull.conf takes it").arg(path));
		return QString();
	}
	return path;
}

/* A disk or disc image, by a file dialog. */
void settings_dialog::add_medium(const QString &type)
{
	const bool    floppy = type == QStringLiteral("floppy");
	const QString image = QFileDialog::getOpenFileName(
	    this, floppy ? QStringLiteral("Add Floppy") : type == QStringLiteral("disk") ? QStringLiteral("Add Disk")
	                                                                               : QStringLiteral("Add Disc"),
	    QFileInfo(file).absolutePath(),
	    floppy ? QStringLiteral("Floppy images (*.img *.ima *.dsk *.do *.po *.nib *.woz);;All files (*)") :
	    type == QStringLiteral("disk") ?
	            QStringLiteral("Disk images (*.qcow2 *.img *.raw *.vdi *.vmdk *.vhd *.vhdx *.hdv *.2mg);;"
	                           "All files (*)") :
	            QStringLiteral("Disc images (*.iso);;All files (*)"));
	const QString path = image.isEmpty() ? QString() : folder_path(image);

	if (path.isEmpty())
		return;
	add_record(media, QStringLiteral("(medium (type %1) (source \"image:%2\"))").arg(type, path),
	           QStringLiteral("%1  \"image:%2\"").arg(type, path));
}

/*
 * A new NOR flash or eMMC for a vm: its size asked in MiB, a power of two
 * -- a flash's whole, an eMMC's user area, its two 4 MiB boot partitions
 * before it -- as the engine takes them; its image a new file in the
 * machine's folder, flash.img or emmc.img, made on OK.
 */
void settings_dialog::add_storage(const QString &type)
{
	const bool    emmc = type == QStringLiteral("emmc");
	bool          given = false;
	const int     mib = QInputDialog::getInt(this, emmc ? QStringLiteral("Add eMMC") : QStringLiteral("Add Flash"),
	                                         emmc ? QStringLiteral("Its user area, in MiB (a power of two):") :
	                                                QStringLiteral("Its size, in MiB (a power of two):"),
	                                         emmc ? 64 : 32, 1, 65536, 1, &given);
	const QString dir = QFileInfo(file).absolutePath();
	QString       name;

	if (!given)
		return;
	if ((mib & (mib - 1)) != 0) {
		error->setText(QStringLiteral("%1 MiB is not a power of two").arg(mib));
		return;
	}
	for (int i = 0; i < 100; i++) {
		name = QStringLiteral("%1%2.img").arg(emmc ? QStringLiteral("emmc") : QStringLiteral("flash"),
		                                      i == 0 ? QString() : QString::number(i));
		if (!QFileInfo::exists(dir + QLatin1Char('/') + name) && !creates.contains(dir + QLatin1Char('/') + name))
			break;
	}
	creates[dir + QLatin1Char('/') + name] = (qint64)mib * 1048576 + (emmc ? 8 * 1048576 : 0);
	add_record(media, QStringLiteral("(medium (type %1) (source \"image:./%2\"))").arg(type, name),
	           QStringLiteral("%1  \"image:./%2\"").arg(type, name));
}

/* The selected disk grown, as VirtualBox's Media Manager grows one: its
 * size asked in GiB, no smaller than it is -- shrinking loses what the
 * guest keeps at its end -- and made on OK by qemu-img, before the file
 * is written. The guest grows its own partition into the room. */
void settings_dialog::resize_medium()
{
	QListWidgetItem *item = media != nullptr ? media->currentItem() : nullptr;

	if (item == nullptr)
		return;
	const QString record = QStringLiteral("(machine ") + item->data(Qt::UserRole).toString() +
	                       QLatin1Char(')');
	const QString type = spec_value(record, { QStringLiteral("medium"), QStringLiteral("type") });
	QString       source = spec_value(record, { QStringLiteral("medium"), QStringLiteral("source") });

	if (source.size() >= 2 && source.startsWith(QLatin1Char('"')))
		source = source.mid(1, source.size() - 2);
	if (type != QStringLiteral("disk") || !source.startsWith(QStringLiteral("image:"))) {
		error->setText(QStringLiteral("a disk of an image: file is what grows"));
		return;
	}
	const QString path = QDir(QFileInfo(file).absolutePath()).absoluteFilePath(source.mid(6));
	QProcess      info;

	info.setStandardInputFile(QProcess::nullDevice());
	info.start(QStringLiteral("qemu-img"), { QStringLiteral("info"), QStringLiteral("-U"),
	                                         QStringLiteral("--output=json"), path });
	const QJsonObject said = info.waitForFinished(30000) && info.exitCode() == 0 ?
	                         QJsonDocument::fromJson(info.readAllStandardOutput()).object() :
	                         QJsonObject();
	const qint64 bytes = static_cast<qint64>(said.value(QStringLiteral("virtual-size")).toDouble());
	const QString format = said.value(QStringLiteral("format")).toString();

	if (bytes <= 0 || format.isEmpty()) {
		error->setText(QStringLiteral("%1: qemu-img could not say its size").arg(path));
		return;
	}
	const qint64 gib = qint64(1) << 30;
	const int    now = static_cast<int>((resizes.value(path, bytes) + gib - 1) / gib);
	bool         given = false;
	const int    wanted = QInputDialog::getInt(this, QStringLiteral("Resize Disk"),
	                                           QStringLiteral("%1, in GiB, no smaller than now:")
	                                               .arg(QFileInfo(path).fileName()),
	                                           now, now, 65536, 1, &given);

	if (!given || qint64(wanted) * gib <= bytes)
		return;
	resizes[path] = qint64(wanted) * gib;
	formats[path] = format;
	item->setText(QStringLiteral("%1  (to %2 GiB on OK)").arg(item->text().section(QStringLiteral("  (to "), 0, 0))
	                                                   .arg(wanted));
}

/* A port of the machine's address forwarded to one in it, as
 * VirtualBox's Port Forwarding rule. */
void settings_dialog::add_port()
{
	bool      given = false;
	const int host_port = QInputDialog::getInt(this, QStringLiteral("Add Port"),
	                                           QStringLiteral("Port on the machine's address:"),
	                                           8080, 1, 65535, 1, &given);

	if (!given)
		return;
	const int guest_port = QInputDialog::getInt(this, QStringLiteral("Add Port"),
	                                            QStringLiteral("Port in the machine:"), host_port, 1,
	                                            65535, 1, &given);

	if (!given)
		return;
	add_record(ports, QStringLiteral("(port (host %1) (guest %2))").arg(host_port).arg(guest_port),
	           QStringLiteral("%1 on the machine's address to %2 in it").arg(host_port).arg(guest_port));
}

/* A part on a board's bus: its kind, the spec's; and where wanted its
 * address, a name to set it by, and the bus, the first controller's by
 * default. What the board takes is the planner's to say, on OK. */
void settings_dialog::add_part()
{
	static const QRegularExpression address_form(QStringLiteral("^0x[0-7][0-9a-fA-F]$"));
	static const QRegularExpression name_form(QStringLiteral("^[a-z][a-z0-9_-]*$"));
	static const QRegularExpression bus_form(QStringLiteral("^(i2c[0-3]|gpio[0-9]{1,2}-[0-9]{1,2})$"));
	QDialog                         ask(this);
	auto                           *rows = new QFormLayout;
	auto                           *kind = new QComboBox;
	auto                           *address = new QLineEdit;
	auto                           *name = new QLineEdit;
	auto                           *bus = new QLineEdit;
	auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);

	ask.setWindowTitle(tr("Add Part"));
	for (unsigned i = 0u; hull_spec_choice("tuning.pc.i2c.type", i) != nullptr; i++)
		kind->addItem(QString::fromLatin1(hull_spec_choice("tuning.pc.i2c.type", i)));
	address->setPlaceholderText(tr("the part's own, or 0x45"));
	name->setPlaceholderText(tr("to set it by, as outdoor"));
	bus->setPlaceholderText(tr("i2c0 to i2c3, or gpio21-22: data, then clock"));
	rows->addRow(tr("&Kind:"), kind);
	rows->addRow(tr("&Address:"), address);
	rows->addRow(tr("&Name:"), name);
	rows->addRow(tr("&Bus:"), bus);
	rows->addRow(buttons);
	ask.setLayout(rows);
	connect(buttons, &QDialogButtonBox::accepted, &ask, &QDialog::accept);
	connect(buttons, &QDialogButtonBox::rejected, &ask, &QDialog::reject);
	if (ask.exec() != QDialog::Accepted)
		return;
	const QString at = address->text().trimmed();
	const QString called = name->text().trimmed();
	const QString on = bus->text().trimmed();

	if ((!at.isEmpty() && !address_form.match(at).hasMatch()) ||
	    (!called.isEmpty() && !name_form.match(called).hasMatch()) ||
	    (!on.isEmpty() && !bus_form.match(on).hasMatch())) {
		error->setText(tr("A part's address is 0x08 to 0x77, its name a word, its bus i2c0, i2c1 or "
		                  "gpioSDA-SCL"));
		return;
	}
	QString record = QStringLiteral("(device (type %1)").arg(kind->currentText());
	QString shown = called.isEmpty() ? kind->currentText() : QStringLiteral("%1: %2").arg(called, kind->currentText());

	if (!at.isEmpty()) {
		record += QStringLiteral(" (address \"%1\")").arg(at);
		shown += tr(" at %1").arg(at);
	}
	if (!called.isEmpty())
		record += QStringLiteral(" (name %1)").arg(called);
	if (!on.isEmpty()) {
		record += QStringLiteral(" (bus \"%1\")").arg(on);
		shown += tr(" on %1").arg(on);
	}
	add_record(parts, record + QLatin1Char(')'), shown);
}

/* A display on an ESP's SPI: its chip, the bus and the pins it is wired to,
 * and its glass. What is left empty is not written, and hull says what it then
 * takes; a light is a colour display's alone, and BUSY an e-paper's. */
void settings_dialog::add_display(const QStringList &buses)
{
	static const QRegularExpression pin_form(QStringLiteral("^([0-9]|[1-4][0-9])$"));
	static const QRegularExpression size_form(QStringLiteral("^[1-9][0-9]{0,2}$"));
	static const struct {
		const char *key;
		const char *label;
		bool        needed;
	} wires[] = {
		{ "clock",  QT_TR_NOOP("&Clock pin:"),  true },
		{ "data",   QT_TR_NOOP("&Data pin:"),   true },
		{ "select", QT_TR_NOOP("&Select pin:"), true },
		{ "dc",     QT_TR_NOOP("D/C &pin:"),    true },
		{ "reset",  QT_TR_NOOP("&Reset pin:"),  false },
		{ "light",  QT_TR_NOOP("&Light pin:"),  false },
		{ "busy",   QT_TR_NOOP("&Busy pin:"),   false },
	};
	const QString                   paper = QStringLiteral("ssd1680");
	QDialog                         ask(this);
	auto                           *rows = new QFormLayout;
	auto                           *kind = new QComboBox;
	auto                           *bus = new QComboBox;
	auto                           *width = new QLineEdit;
	auto                           *height = new QLineEdit;
	auto                           *turn = new QComboBox;
	QLineEdit                      *pins[sizeof wires / sizeof wires[0]];
	auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);

	if (on_spi_of([](const QString &type) { return type != QLatin1String("sd_card") && type != QLatin1String("as5047p"); })) {
		error->setText(tr("A board has one display on its SPI: remove the one it has first"));
		return;
	}
	ask.setWindowTitle(tr("Add Display"));
	for (unsigned i = 0u; hull_spec_choice("tuning.pc.spi.type", i) != nullptr; i++)
		if (strcmp(hull_spec_choice("tuning.pc.spi.type", i), "as5047p") != 0 &&
		    strcmp(hull_spec_choice("tuning.pc.spi.type", i), "sd_card") != 0)
			kind->addItem(QString::fromLatin1(hull_spec_choice("tuning.pc.spi.type", i)));
	bus->addItems(buses);
	for (unsigned i = 0u; hull_spec_choice("tuning.pc.spi.turn", i) != nullptr; i++)
		turn->addItem(QString::fromLatin1(hull_spec_choice("tuning.pc.spi.turn", i)));
	rows->addRow(tr("&Kind:"), kind);
	rows->addRow(tr("B&us:"), bus);
	for (size_t i = 0; i < sizeof wires / sizeof wires[0]; i++) {
		pins[i] = new QLineEdit;
		pins[i]->setObjectName(QString::fromLatin1(wires[i].key));
		pins[i]->setPlaceholderText(wires[i].needed ? QString() : tr("none"));
		rows->addRow(tr(wires[i].label), pins[i]);
	}
	width->setObjectName(QStringLiteral("width"));
	height->setObjectName(QStringLiteral("height"));
	rows->addRow(tr("&Width:"), width);
	rows->addRow(tr("&Height:"), height);
	rows->addRow(tr("&Turned clockwise, degrees:"), turn);
	rows->addRow(buttons);
	ask.setLayout(rows);

	const auto fit = [&] {
		const bool is_paper = kind->currentText() == paper;

		width->setPlaceholderText(is_paper ? QStringLiteral("122") : QStringLiteral("240"));
		height->setPlaceholderText(is_paper ? QStringLiteral("250") : QStringLiteral("320"));
		for (size_t i = 0; i < sizeof wires / sizeof wires[0]; i++)
			if (strcmp(wires[i].key, "light") == 0 || strcmp(wires[i].key, "busy") == 0)
				pins[i]->setEnabled((strcmp(wires[i].key, "busy") == 0) == is_paper);
	};

	fit();
	connect(kind, &QComboBox::currentTextChanged, &ask, fit);
	connect(buttons, &QDialogButtonBox::accepted, &ask, &QDialog::accept);
	connect(buttons, &QDialogButtonBox::rejected, &ask, &QDialog::reject);
	if (ask.exec() != QDialog::Accepted)
		return;
	QString record = QStringLiteral("(device (type %1) (bus %2)").arg(kind->currentText(), bus->currentText());

	for (size_t i = 0; i < sizeof wires / sizeof wires[0]; i++) {
		const QString pin = pins[i]->isEnabled() ? pins[i]->text().trimmed() : QString();

		if (pin.isEmpty() ? wires[i].needed : !pin_form.match(pin).hasMatch()) {
			error->setText(tr("A display's pins are numbers, and its clock, data, select and D/C are on one each"));
			return;
		}
		if (!pin.isEmpty())
			record += QStringLiteral(" (%1 %2)").arg(QString::fromLatin1(wires[i].key), pin);
	}
	for (const QLineEdit *side : { width, height }) {
		const QString value = side->text().trimmed();

		if (!value.isEmpty() && !size_form.match(value).hasMatch()) {
			error->setText(tr("A display's width and height are in pixels"));
			return;
		}
		if (!value.isEmpty())
			record += QStringLiteral(" (%1 %2)").arg(side->objectName(), value);
	}
	if (turn->currentText() != QStringLiteral("0"))
		record += QStringLiteral(" (turn %1)").arg(turn->currentText());
	record += QLatin1Char(')');
	add_record(on_spi, record, board_part_line(record));
}

/* Whether a part of a kind that `is` says is on the board's SPI already. */
bool settings_dialog::on_spi_of(const std::function<bool(const QString &)> &is) const
{
	for (int i = 0; i < on_spi->count(); i++)
		if (is(spec_value(QStringLiteral("(machine %1)").arg(on_spi->item(i)->data(Qt::UserRole).toString()),
		                  { QStringLiteral("device"), QStringLiteral("type") })))
			return true;
	return false;
}

/* An SD card on a board's SPI: the bus, the pin that selects it, and what is on
 * it -- an image, a size of zeros, or an image on a card of that size. */
void settings_dialog::add_card(const QStringList &buses)
{
	static const QRegularExpression pin_form(QStringLiteral("^([0-9]{1,2}|P[A-L][0-9]{1,2})$"));
	static const QRegularExpression size_form(QStringLiteral("^[1-9][0-9]*[MG]$"));
	QDialog                         ask(this);
	auto                           *rows = new QFormLayout;
	auto                           *bus = new QComboBox;
	auto                           *select = new QLineEdit;
	auto                           *image = new QLineEdit;
	auto                           *browse = new QPushButton(tr("&Browse..."));
	auto                           *picked = new QHBoxLayout;
	auto                           *size = new QLineEdit;
	auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);

	if (on_spi_of([](const QString &type) { return type == QLatin1String("sd_card"); })) {
		error->setText(tr("A board has one SD card on its SPI: remove the one it has first"));
		return;
	}
	ask.setWindowTitle(tr("Add SD Card"));
	bus->addItems(buses);
	select->setObjectName(QStringLiteral("select"));
	select->setPlaceholderText(tr("5, or a port's as PA4"));
	image->setObjectName(QStringLiteral("image"));
	image->setPlaceholderText(tr("none: a card of zeros"));
	size->setObjectName(QStringLiteral("size"));
	size->setPlaceholderText(tr("the image's, or 64M, 4G"));
	picked->addWidget(image, 1);
	picked->addWidget(browse);
	rows->addRow(tr("B&us:"), bus);
	rows->addRow(tr("&Select pin:"), select);
	rows->addRow(tr("&Image:"), picked);
	rows->addRow(tr("Si&ze:"), size);
	rows->addRow(buttons);
	ask.setLayout(rows);
	const auto selected = [bus, select] { select->setEnabled(bus->currentText() != QLatin1String("sdmmc")); };

	selected();
	connect(bus, &QComboBox::currentTextChanged, &ask, selected);
	connect(browse, &QPushButton::clicked, &ask, [this, &ask, image] {
		const QString chosen = QFileDialog::getOpenFileName(&ask, tr("The Card's Image"),
		                                                    QFileInfo(file).absolutePath(),
		                                                    tr("Card images (*.img *.raw *.bin);;All files (*)"));

		if (!chosen.isEmpty())
			image->setText(folder_path(chosen));
	});
	connect(buttons, &QDialogButtonBox::accepted, &ask, &QDialog::accept);
	connect(buttons, &QDialogButtonBox::rejected, &ask, &QDialog::reject);
	if (ask.exec() != QDialog::Accepted)
		return;
	const QString pin = select->isEnabled() ? select->text().trimmed() : QString();
	const QString from = image->text().trimmed();
	const QString big = size->text().trimmed().toUpper();

	if ((select->isEnabled() && !pin_form.match(pin).hasMatch()) || (!big.isEmpty() && !size_form.match(big).hasMatch()) ||
	    (from.isEmpty() && big.isEmpty()) || from.contains(QLatin1Char('"'))) {
		error->setText(tr("An SD card's select pin is a number or as PA4, and it has an image, or a size as 64M "
		                  "or 4G"));
		return;
	}
	QString record = QStringLiteral("(device (type sd_card) (bus %1)").arg(bus->currentText());

	if (!pin.isEmpty())
		record += QStringLiteral(" (select %1)").arg(pin);
	if (!from.isEmpty())
		record += QStringLiteral(" (image \"%1\")").arg(from);
	if (!big.isEmpty())
		record += QStringLiteral(" (size \"%1\")").arg(big);
	record += QLatin1Char(')');
	add_record(on_spi, record, board_part_line(record));
}

/* A thermometer on a pin: its kind, the pin as the board's is written -- a
 * number, or PB4 -- its number where it is to have one, and its name. */
void settings_dialog::add_thermometer()
{
	static const QRegularExpression pin_form(QStringLiteral("^([0-9]{1,2}|P[A-L][0-9]{1,2})$"));
	static const QRegularExpression number_form(QStringLiteral("^[0-9a-f]{2}-[0-9a-f]{12}$"));
	static const QRegularExpression name_form(QStringLiteral("^[a-z][a-z0-9_-]*$"));
	QDialog                         ask(this);
	auto                           *rows = new QFormLayout;
	auto                           *kind = new QComboBox;
	auto                           *pin = new QLineEdit;
	auto                           *number = new QLineEdit;
	auto                           *name = new QLineEdit;
	auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);

	ask.setWindowTitle(tr("Add Thermometer"));
	for (unsigned i = 0u; hull_spec_choice("tuning.pc.onewire.type", i) != nullptr; i++)
		kind->addItem(QString::fromLatin1(hull_spec_choice("tuning.pc.onewire.type", i)));
	pin->setPlaceholderText(tr("4, or a port's as PB4"));
	number->setPlaceholderText(tr("one made up, or 28-0123456789ab"));
	name->setPlaceholderText(tr("to set it by, as outdoor"));
	rows->addRow(tr("&Kind:"), kind);
	rows->addRow(tr("&Pin:"), pin);
	rows->addRow(tr("N&umber:"), number);
	rows->addRow(tr("&Name:"), name);
	rows->addRow(buttons);
	ask.setLayout(rows);
	connect(buttons, &QDialogButtonBox::accepted, &ask, &QDialog::accept);
	connect(buttons, &QDialogButtonBox::rejected, &ask, &QDialog::reject);
	if (ask.exec() != QDialog::Accepted)
		return;
	const QString on = pin->text().trimmed();
	const QString own = number->text().trimmed().toLower();
	const QString called = name->text().trimmed();

	if (!pin_form.match(on).hasMatch() || (!own.isEmpty() && !number_form.match(own).hasMatch()) ||
	    (!called.isEmpty() && !name_form.match(called).hasMatch())) {
		error->setText(tr("A thermometer's pin is a number or as PB4, its own number as 28-0123456789ab, its "
		                  "name a word"));
		return;
	}
	QString record = QStringLiteral("(device (type %1) (pin %2)").arg(kind->currentText(), on);

	if (!own.isEmpty())
		record += QStringLiteral(" (address \"%1\")").arg(own);
	if (!called.isEmpty())
		record += QStringLiteral(" (name %1)").arg(called);
	record += QLatin1Char(')');
	add_record(thermometers, record, board_part_line(record));
}

/* A folder of the host's at a path in the machine, as VirtualBox's Shared
 * Folders: read and write, or read-only. */
/* An environment variable, NAME=value, as a record of (env ...). */
void settings_dialog::add_variable()
{
	static const QRegularExpression name_value(QStringLiteral("^([A-Za-z_][A-Za-z0-9_]*)=(.*)$"));
	bool          given = false;
	const QString line = QInputDialog::getText(this, QStringLiteral("Add Variable"),
	                                           QStringLiteral("NAME=value:"), QLineEdit::Normal,
	                                           QString(), &given);
	const QRegularExpressionMatch m = name_value.match(line);

	if (!given)
		return;
	if (!m.hasMatch() || m.captured(2).contains(QRegularExpression(QStringLiteral("[\\x00-\\x1f]")))) {
		error->setText(QStringLiteral("%1: a variable is NAME=value, its name letters, digits and _, "
		                              "its value one line").arg(line));
		return;
	}
	QString value = m.captured(2);

	value.replace(QLatin1Char('\\'), QStringLiteral("\\\\")).replace(QLatin1Char('"'), QStringLiteral("\\\""));
	add_record(env, QStringLiteral("(%1 \"%2\")").arg(m.captured(1), value),
	           QStringLiteral("%1=%2").arg(m.captured(1), m.captured(2)));
}

/* A serial line by its name, a line of hull's, as (segments ...) names a
 * wire: at a port the user picks, or the lowest free. */
void settings_dialog::add_line()
{
	static const QRegularExpression label(QStringLiteral("^[a-z0-9_-]{1,40}$"));
	bool          given = false;
	const QString name = QInputDialog::getText(this, QStringLiteral("Add Line"),
	                                           QStringLiteral("The line's name:"), QLineEdit::Normal,
	                                           QString(), &given)
	                         .trimmed();

	if (!given)
		return;
	if (!label.match(name).hasMatch()) {
		error->setText(QStringLiteral("%1: a line's name is lower-case letters, digits, - and _, at "
		                              "most 40").arg(name));
		return;
	}
	const QString port = QInputDialog::getItem(this, QStringLiteral("Add Line"), QStringLiteral("Its port:"),
	                                           { QStringLiteral("The lowest free"), QStringLiteral("COM1"),
	                                             QStringLiteral("COM2"), QStringLiteral("COM3"),
	                                             QStringLiteral("COM4") },
	                                           0, false, &given);

	if (!given)
		return;
	if (port.startsWith(QStringLiteral("COM")))
		add_record(lines, QStringLiteral("(%1 (port %2))").arg(name, port.mid(3)),
		           QStringLiteral("%1 at %2").arg(name, port));
	else
		add_record(lines, QLatin1Char('"') + name + QLatin1Char('"'),
		           QStringLiteral("%1, the lowest port free").arg(name));
}

/* An IPv4 network as (subnet ...) takes one: a.b.c.d/n, n from 8 to 29,
 * the host bits clear. */
static bool is_subnet(const QString &text)
{
	static const QRegularExpression shape(QStringLiteral("^(\\d{1,3})\\.(\\d{1,3})\\.(\\d{1,3})\\.(\\d{1,3})/(\\d{1,2})$"));
	const QRegularExpressionMatch   m = shape.match(text);
	quint32                         address = 0;

	if (!m.hasMatch())
		return false;
	for (int i = 1; i <= 4; i++) {
		if (m.captured(i).toUInt() > 255 || (m.captured(i).size() > 1 && m.captured(i).startsWith(QLatin1Char('0'))))
			return false;
		address = address << 8 | m.captured(i).toUInt();
	}
	const uint prefix = m.captured(5).toUInt();

	return prefix >= 8 && prefix <= 29 && (address & (0xffffffffu >> prefix)) == 0;
}

/* A network between machines, a segment of hull's, by its name; and its
 * subnet, or none, the machines then addressing themselves. */
void settings_dialog::add_segment()
{
	static const QRegularExpression label(QStringLiteral("^[a-z0-9]([a-z0-9-]{0,61}[a-z0-9])?$"));
	bool          given = false;
	const QString name = QInputDialog::getText(this, tr("Add Network"),
	                                           tr("Its name, the same on every machine on it:"),
	                                           QLineEdit::Normal, QString(), &given)
	                         .trimmed();

	if (!given)
		return;
	if (!label.match(name).hasMatch()) {
		error->setText(tr("%1: a network's name is lower-case letters, digits and inner -, at most 63").arg(name));
		return;
	}
	const QString subnet = QInputDialog::getText(this, tr("Add Network"),
	                                             tr("Its subnet, as 10.77.0.0/24, for hull to address and "
	                                                "name its machines; empty for none:"),
	                                             QLineEdit::Normal, QString(), &given)
	                           .trimmed();

	if (!given)
		return;
	if (subnet.isEmpty()) {
		add_record(segments, QLatin1Char('"') + name + QLatin1Char('"'), name);
		return;
	}
	if (!is_subnet(subnet)) {
		error->setText(tr("%1: a subnet is a.b.c.d/n, n from 8 to 29, with nothing past its first n bits").arg(subnet));
		return;
	}
	add_record(segments, QStringLiteral("(%1 (subnet \"%2\"))").arg(name, subnet),
	           tr("%1, addressed from %2").arg(name, subnet));
}

void settings_dialog::add_folder()
{
	const QString chosen = QFileDialog::getExistingDirectory(this, QStringLiteral("Add Folder"),
	                                                         QFileInfo(file).absolutePath());
	const QString host_path = chosen.isEmpty() ? QString() : folder_path(chosen);
	bool          given = false;

	if (host_path.isEmpty())
		return;
	const QString guest = QInputDialog::getText(this, QStringLiteral("Add Folder"),
	                                            QStringLiteral("Its path in the machine:"),
	                                            QLineEdit::Normal,
	                                            QLatin1Char('/') + QFileInfo(chosen).fileName(), &given)
	                          .trimmed();

	if (!given || !guest.startsWith(QLatin1Char('/')) || guest.contains(QLatin1Char('"')) ||
	    guest.contains(QLatin1Char('\\'))) {
		if (given)
			error->setText(QStringLiteral("%1: a path in the machine starts with / and holds no "
			                              "quote or backslash").arg(guest));
		return;
	}
	const QString mode = QInputDialog::getItem(this, QStringLiteral("Add Folder"),
	                                           QStringLiteral("The machine may:"),
	                                           { QStringLiteral("read and write"),
	                                             QStringLiteral("only read") },
	                                           0, false, &given);

	if (!given)
		return;
	const bool ro = mode == QStringLiteral("only read");

	add_record(folders,
	           QStringLiteral("(volume (host \"%1\") (guest \"%2\")%3)")
	               .arg(host_path, guest, ro ? QStringLiteral(" (mode ro)") : QString()),
	           QStringLiteral("\"%1\" at \"%2\"%3")
	               .arg(host_path, guest, ro ? QStringLiteral(", read-only") : QString()));
}

void settings_dialog::accept()
{
	QString changed = text;
	QString problem;

	for (const field &f : fields) {
		QString chosen = f.box->currentText().trimmed();
		QString value;

		/* A choice shown by a name, "WIZnet W5500", is written by the
		 * value it holds, Default's being none. */
		if (f.box->currentIndex() >= 0 && f.box->currentText() == f.box->itemText(f.box->currentIndex()) &&
		    f.box->currentData().isValid())
			chosen = f.box->currentData().toString();

		/* Untouched, a field keeps its spelling: what is shown is not
		 * always the text the file holds, a string's escapes read and a
		 * comment beside a value no part of a new one. */
		if (f.shown.isEmpty() ? chosen.isEmpty() || chosen == default_choice : chosen == f.shown.trimmed())
			continue;
		if (chosen.isEmpty() || chosen == default_choice)
			value = QString();
		else if (f.words) {
			QStringList written;

			for (const QString &word : command_words(chosen))
				written << string_text(word);
			value = written.join(QLatin1Char(' '));
		} else if (f.quoted)
			value = string_text(chosen);
		else if (chosen.contains(QRegularExpression(QStringLiteral("[\\s()\";]"))))
			problem = QStringLiteral("%1 is not one word").arg(chosen);
		else
			value = chosen;
		/* Untouched, the file keeps what it said, spelling and all. */
		if (value == f.was || (value.isEmpty() && f.was.isEmpty()))
			continue;
		changed = spec_with(changed, f.path, value, &problem);
		if (changed.isNull())
			break;
	}
	/* Each list written only where it changed, whole, a record a line, so
	 * its other records keep their text. */
	for (const records &r : lists) {
		QStringList now;

		if (!problem.isEmpty() || changed.isNull())
			break;
		for (int i = 0; i < r.list->count(); i++)
			now << r.list->item(i)->data(Qt::UserRole).toString();
		if (now != r.was)
			changed = spec_with(changed, r.path, now.join(QStringLiteral("\n    ")), &problem);
	}
	/* A game changed: in the machine's own ./game where it keeps its game
	 * there (New's way) or the game is zipped, which hull's programs do
	 * not read; else played where it is, its folder the source. A file
	 * there already is used as it is. */
	QString game_made;

	if (!game_chosen.isEmpty() && problem.isEmpty() && !changed.isNull()) {
		const QString   dir = QFileInfo(file).absolutePath();
		const game_info info = read_game(game_chosen);
		const bool      here = source_folder(text, file) == QDir::cleanPath(dir + QStringLiteral("/game")) ||
		                  !info.inner.isEmpty();
		QString         source;

		if (here) {
			const QString into = dir + QStringLiteral("/game/") +
			                     (info.inner.isEmpty() ? QFileInfo(game_chosen).fileName() : info.inner);
			QString       why_not;

			if (!QFileInfo::exists(into)) {
				if (!QDir().mkpath(dir + QStringLiteral("/game")) ||
				    (info.inner.isEmpty() ? !QFile::copy(game_chosen, into)
				                          : !extract_game(game_chosen, info.inner, into, &why_not))) {
					error->setText(tr("%1 could not be put in %2 %3").arg(game_chosen, into, why_not));
					return;
				}
				game_made = into;
			}
			source = QStringLiteral("dir:./game");
		} else {
			source = QStringLiteral("dir:") + QFileInfo(game_chosen).absolutePath();
		}
		changed = spec_with(changed, { QStringLiteral("source") },
		                    QLatin1Char('"') + QString(source).replace(QLatin1Char('\\'), QStringLiteral("\\\\"))
		                                           .replace(QLatin1Char('"'), QStringLiteral("\\\"")) +
		                        QLatin1Char('"'),
		                    &problem);
	}
	if (!problem.isEmpty() || changed.isNull()) {
		if (!game_made.isEmpty())
			QFile::remove(game_made);
		error->setText(problem);
		return;
	}
	/* A choice the machine's engine does not have -- a screen a container
	 * cannot show -- refused here, before anything changes, rather than at
	 * Start: only a refusal the change brings, so a field written by hand
	 * that the planner already rejects does not hold up the rest. */
	if (changed != text) {
		const QString dir = QFileInfo(file).absolutePath();
		bool          asked_was = false;
		bool          asked_now = false;
		QStringList   was = planner_refusals(hull, text, dir, &asked_was);
		QStringList   now = planner_refusals(hull, changed, dir, &asked_now);

		for (const QString &refusal : was)
			now.removeAll(refusal);
		if (asked_was && asked_now && !now.isEmpty()) {
			error->setText(QStringLiteral("Its engine does not take this: %1")
			                   .arg(now.join(QStringLiteral("; "))));
			if (!game_made.isEmpty())
				QFile::remove(game_made);
			return;
		}
	}
	/* The file is a person's to edit too, and what they wrote while this
	 * was open would be lost under the text read then. */
	if (changed != text) {
		QFile now(file);

		if (!now.open(QIODevice::ReadOnly) || QString::fromUtf8(now.readAll()) != text) {
			if (!game_made.isEmpty())
				QFile::remove(game_made);
			error->setText(tr("%1 has changed since Settings read it, so nothing is written: "
			                  "open Settings again to change it as it is now").arg(file));
			return;
		}
	}
	/* A vm's new flash or eMMC images, made sparse at their size: never
	 * over a file there, which may be one the user keeps. */
	for (auto at = creates.cbegin(); at != creates.cend(); ++at) {
		QFile image(at.key());
		bool  listed = false;

		/* Only one still listed: added and removed again, it is not made. */
		for (int i = 0; media != nullptr && i < media->count(); i++)
			listed = listed || media->item(i)->data(Qt::UserRole).toString().contains(
			                       QStringLiteral("/") + QFileInfo(at.key()).fileName() + QLatin1Char('"'));
		if (!listed)
			continue;
		if (QFileInfo::exists(at.key()) || !image.open(QIODevice::WriteOnly | QIODevice::NewOnly) ||
		    !image.resize(at.value())) {
			error->setText(QStringLiteral("%1 could not be made").arg(at.key()));
			return;
		}
	}
	creates.clear();
	/* The disks grown first: a file written naming a disk not yet grown
	 * would be no harm, but a failure is said before anything changes. */
	for (auto at = resizes.cbegin(); at != resizes.cend(); ++at) {
		QProcess grow;

		grow.setProcessChannelMode(QProcess::MergedChannels);
		grow.setStandardInputFile(QProcess::nullDevice());
		grow.start(QStringLiteral("qemu-img"),
		           { QStringLiteral("resize"), QStringLiteral("-f"), formats.value(at.key()),
		             at.key(), QString::number(at.value()) });
		if (!grow.waitForFinished(120000) || grow.exitStatus() != QProcess::NormalExit ||
		    grow.exitCode() != 0) {
			error->setText(QStringLiteral("%1 could not grow: %2")
			                   .arg(at.key(), QString::fromUtf8(grow.readAll()).trimmed()));
			return;
		}
	}
	resizes.clear();
	if (changed != text) {
		QSaveFile out(file);

		if (!out.open(QIODevice::WriteOnly) || out.write(changed.toUtf8()) < 0 || !out.commit()) {
			error->setText(QStringLiteral("%1 could not be written").arg(file));
			return;
		}
	}
	QDialog::accept();
}

/* Where a dir: source names, from the machine's folder. */
static QString source_folder(const QString &text, const QString &file)
{
	QString source = spec_value(text, { QStringLiteral("source") });

	if (source.size() >= 2 && source.startsWith(QLatin1Char('"')) && source.endsWith(QLatin1Char('"')))
		source = source.mid(1, source.size() - 2);
	if (!source.startsWith(QStringLiteral("dir:")))
		return QString();
	/* Cleaned: dir:./game is NAME/./game until it is. */
	return QDir::cleanPath(QDir(QFileInfo(file).absolutePath()).absoluteFilePath(source.mid(4)));
}

void settings_dialog::show_game()
{
	if (game_shown == nullptr)
		return;
	const QStringList command = command_in(text);
	const QString     path = !game_chosen.isEmpty() ? game_chosen
	                         : command.isEmpty() ? QString()
	                                             : QDir(source_folder(text, file)).filePath(command.first());
	const game_info   info = read_game(path);

	game_shown->setText(info.kind == game_info::none
	                        ? (path.isEmpty() ? tr("none chosen") : tr("%1, not a game it plays").arg(QFileInfo(path).fileName()))
	                        : tr("%1, %2%3").arg(info.title, info.console(),
	                                             game_chosen.isEmpty() ? QString() : tr(" (on OK)")));
}

bool settings_dialog::set_game(const QString &path)
{
	const game_info info = read_game(path);

	if (info.kind == game_info::none || (!game_backend.isEmpty() && info.backend() != game_backend)) {
		error->setText(tr("%1 is not a game this machine's console plays").arg(QFileInfo(path).fileName()));
		return false;
	}
	game_chosen = QFileInfo(path).absoluteFilePath();
	/* The command's first word the game's file, its flags kept. */
	for (field &f : fields) {
		if (f.path != QStringList{ QStringLiteral("command") })
			continue;
		QStringList words = command_words(f.box->currentText() == default_choice ? QString()
		                                                                        : f.box->currentText());
		const QString name = info.inner.isEmpty() ? QFileInfo(path).fileName() : info.inner;

		if (words.isEmpty())
			words << name;
		else
			words[0] = name;
		f.box->setEditText(command_line(words));
	}
	error->clear();
	show_game();
	return true;
}
