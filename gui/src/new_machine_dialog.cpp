/*
 * new_machine_dialog.cpp -- see new_machine_dialog.h.
 */

#include "new_machine_dialog.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QPushButton>
#include <QHBoxLayout>
#include <QGuiApplication>
#include <QFileDialog>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QProcess>
#include <QRegularExpression>
#include <QProgressDialog>
#include <QSpinBox>
#include <QStandardItemModel>
#include <QVBoxLayout>

#include <memory>

#include "boards.h"
#include "game_browser.h"
#include "game_info.h"
#include "icons.h"
#include "machine_list.h"

/* Each real phone adb has, phone:SERIAL, by the user's own adb, which
 * starts its server where none runs, as it does for them. */
static QStringList plugged_in()
{
	QProcess    adb;
	QStringList found;

	adb.setStandardInputFile(QProcess::nullDevice());
	adb.setStandardErrorFile(QProcess::nullDevice());
	adb.start(QStringLiteral("adb"), { QStringLiteral("devices") });
	if (!adb.waitForStarted(1000) || !adb.waitForFinished(6000)) {
		adb.kill();
		adb.waitForFinished(1000);
		return found;
	}
	/* SERIAL, a tab and its state; one that has not allowed this host is
	 * listed too, and Start says what to answer on it. An emulator of the
	 * user's is theirs to run, not a phone. */
	for (const QString &line : QString::fromUtf8(adb.readAllStandardOutput()).split(QLatin1Char('\n'))) {
		const int tab = line.indexOf(QLatin1Char('\t'));

		if (tab > 0 && !line.startsWith(QStringLiteral("emulator-")))
			found.append(QStringLiteral("phone:") + line.left(tab));
	}
	return found;
}

/* The phones this host can run, as sources: android:API/TAG/ABI for each
 * x86_64 or x86 system image in the SDKs the android-emulator engine
 * searches -- $ANDROID_SDK_ROOT, $ANDROID_HOME, ~/Android/Sdk and the one
 * `hull android fetch` keeps -- and cuttlefish:DIR for each Cuttlefish
 * `hull cuttlefish fetch` keeps (project.md section 5.4); then the real
 * ones, last, so that none is what Enter takes. */
static QStringList phone_sources()
{
	const QString home  = QDir::homePath();
	const QString cache = qEnvironmentVariableIsEmpty("XDG_CACHE_HOME")
	                          ? home + QStringLiteral("/.cache")
	                          : qEnvironmentVariable("XDG_CACHE_HOME");
	QStringList   roots = { qEnvironmentVariable("ANDROID_SDK_ROOT"), qEnvironmentVariable("ANDROID_HOME"),
		                home + QStringLiteral("/Android/Sdk"), cache + QStringLiteral("/hull/android-sdk") };
	QStringList   found;

	for (const QString &root : roots) {
		if (root.isEmpty())
			continue;
		const QDir images(root + QStringLiteral("/system-images"));

		for (const QString &api : images.entryList({ QStringLiteral("android-*") }, QDir::Dirs, QDir::Name)) {
			const QDir tags(images.filePath(api));

			for (const QString &tag : tags.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
				for (const QString &abi : { QStringLiteral("x86_64"), QStringLiteral("x86") }) {
					if (QFileInfo(tags.filePath(tag + QLatin1Char('/') + abi)).isDir())
						found.append(QStringLiteral("android:%1/%2/%3").arg(api.mid(8), tag, abi));
				}
			}
		}
	}
	const QDir hull(cache + QStringLiteral("/hull"));

	for (const QString &set : hull.entryList({ QStringLiteral("cuttlefish-*") }, QDir::Dirs, QDir::Name)) {
		const QString cf = hull.filePath(set + QStringLiteral("/cf"));

		if (QFileInfo(cf + QStringLiteral("/bin/launch_cvd")).isExecutable())
			found.append(QStringLiteral("cuttlefish:") + cf);
	}
	found += plugged_in();
	found.removeDuplicates();
	return found;
}

new_machine_dialog::new_machine_dialog(const QString &hull_path, const QStringList &images,
                                       const QString &chosen, QWidget *parent)
    : QDialog(parent), hull(hull_path)
{
	setWindowTitle(QStringLiteral("New Machine"));

	name = new QLineEdit;
	name->setPlaceholderText(QStringLiteral("web"));
	/* A machine's folder of its own under ~/hull, named for it, as
	 * VirtualBox keeps ~/VirtualBox VMs/NAME: it follows the name until
	 * the folder is typed in. */
	folder = new QLineEdit(machines_home());
	folder->setToolTip(QStringLiteral("Where hull.conf is written, ~/hull/NAME unless given; a "
	                                  "dir: source is relative to it"));
	connect(name, &QLineEdit::textEdited, this, [this](const QString &text) {
		if (!folder->isModified())
			folder->setText(machines_home() + (text.trimmed().isEmpty() ? QString()
			                                   : QLatin1Char('/') + text.trimmed()));
	});
	source = new QComboBox;
	source->setEditable(true);
	source->addItem(QStringLiteral("dir:./rootfs"));
	for (const QString &image : images)
		source->addItem(image);
	/* A store with nothing in it offers an image to fetch, so a first
	 * machine needs no word of the spec: OK then offers the pull. */
	if (images.isEmpty())
		source->addItem(QStringLiteral("debian:13"));
	source->setToolTip(QStringLiteral("An image, as a registry names it (debian:13, "
	                                  "ghcr.io/owner/name:tag), fetched if the store has "
	                                  "not got it; or dir:PATH, a folder holding a root "
	                                  "filesystem, relative to the machine's folder"));
	if (!chosen.isEmpty())
		source->setCurrentText(chosen);
	backend = new QComboBox;
	/* Each word with what it gives, so the list can be chosen from
	 * without the spec: the word is what the file says. */
	backend->addItem(QStringLiteral("default (ns): a container"), QString());
	static const char *const backends[][2] = {
		{ "ns", "a container, on this host's kernel" },
		{ "vm", "a Linux virtual machine, its own kernel" },
		{ "emu", "a Linux machine of another CPU, emulated" },
		{ "pc", "a whole PC, from its installer: Windows, a BSD..." },
		{ "dos", "a DOS PC" },
		{ "chroot", "ns, by hull's own engine" },
		{ "docker", "ns, by Docker" },
		{ "qemu", "vm or emu, by qemu" },
		{ "virtualbox", "a whole PC, in VirtualBox" },
		{ "mobile", "an Android phone" },
		{ "nes", "a NES game, chosen below" },
		{ "genesis", "a Mega Drive, 32X or Mega CD game, chosen below" },
		{ "apple2", "an Apple II, from its disk image, with your own ROM dumps" },
		/* Not a word of the file's: a board is the pc backend booted
		 * from its firmware, (tuning (pc (machine BOARD))). */
		{ "board", "a microcontroller board, from its firmware: an ESP32, an Arduino, an STM32..." },
	};
	for (const auto &pair : backends)
		backend->addItem(QStringLiteral("%1: %2").arg(QString::fromLatin1(pair[0]), QString::fromLatin1(pair[1])),
		                 QString::fromLatin1(pair[0]));
	command = new QLineEdit;
	command->setPlaceholderText(QStringLiteral("/bin/sh -c \"...\"  (no shell: words, quoted)"));
	memory = new QLineEdit;
	memory->setPlaceholderText(QStringLiteral("the engine's default, or 512M, 2G"));
	cpus = new QSpinBox;
	cpus->setRange(0, 256);
	cpus->setSpecialValueText(QStringLiteral("the engine's default"));
	overlay = new QCheckBox(QStringLiteral("&Keep the source as it is (overlay)"));
	ssh = new QCheckBox(QStringLiteral("&SSH into it (hull ssh)"));
	/* A screen, as VirtualBox's machines have: hull-gui's own window
	 * first, which is near native and the only one with 3D shown here. */
	screen = new QComboBox;
	screen->addItem(QStringLiteral("none"), QString());
	screen->addItem(QStringLiteral("in hull-gui (local)"), QStringLiteral("local"));
	screen->addItem(QStringLiteral("by VNC, at its address"), QStringLiteral("vnc"));
	screen->addItem(QStringLiteral("its emulator's own window (qemu's, DOSBox's, hull-nes's)"),
	                QStringLiteral("window"));
	gpu = new QComboBox;
	gpu->addItem(QStringLiteral("none"), QString());
	gpu->addItem(QStringLiteral("OpenGL on this host's GPU (virgl)"), QStringLiteral("virgl"));
	gpu->addItem(QStringLiteral("Vulkan on this host's GPU (Venus)"), QStringLiteral("venus"));
	sound = new QCheckBox(QStringLiteral("So&und, heard where the screen is shown here"));
	gpu->setToolTip(QStringLiteral("The screen's 3D on a vm or a pc, the guest needing Mesa's driver; Venus needs "
	                               "/dev/udmabuf open to the user"));
	/* A pc as VirtualBox's New makes one: the disc to install from, and
	 * a new disk to install on, both in place of a source. */
	installer = new QLineEdit;
	installer->setPlaceholderText(QStringLiteral("an installer's .iso, to boot from"));
	/* Chosen as VirtualBox's is, from a file dialog; typed under qtty,
	 * where a dialog of files is not drawn. */
	installer_row = new QWidget;
	{
		auto *row = new QHBoxLayout(installer_row);

		row->setContentsMargins(0, 0, 0, 0);
		row->addWidget(installer, 1);
		if (QGuiApplication::platformName() != QStringLiteral("offscreen")) {
			auto *browse = new QPushButton(QStringLiteral("Bro&wse..."));

			connect(browse, &QPushButton::clicked, this, [this]() {
				const QString chosen = QFileDialog::getOpenFileName(
				    this, QStringLiteral("Installer disc"), QDir::homePath(),
				    QStringLiteral("Disc images (*.iso *.ISO *.img);;All files (*)"));

				if (!chosen.isEmpty())
					installer->setText(chosen);
			});
			row->addWidget(browse);
		}
	}
	/* A console's game, chosen from the library rather than typed as a
	 * file in a folder: its title and console shown under it, as the
	 * header says them. */
	game = new QLineEdit;
	game->setPlaceholderText(tr("a NES, Mega Drive, 32X or Mega CD game"));
	game_row = new QWidget;
	{
		auto *row = new QHBoxLayout(game_row);
		auto *choose = new QPushButton(themed_icon(QStringLiteral("input-gaming"), QStringLiteral("game")),
		                               tr("Choose &Game..."));

		row->setContentsMargins(0, 0, 0, 0);
		row->addWidget(game, 1);
		connect(choose, &QPushButton::clicked, this, &new_machine_dialog::choose_game);
		row->addWidget(choose);
	}
	game_about = new QLabel;
	game_about->setWordWrap(true);
	copy_game = new QCheckBox(tr("&Keep a copy in the machine's folder, its saves and snapshots beside it"));
	copy_game->setChecked(true);
	connect(game, &QLineEdit::textChanged, this, [this](const QString &text) {
		const game_info info = read_game(text.trimmed());

		if (text.trimmed().isEmpty()) {
			game_about->clear();
			return;
		}
		if (info.kind == game_info::none) {
			game_about->setText(tr("Not a game hull plays: a NES, Mega Drive, 32X or Mega CD one"));
			return;
		}
		game_about->setText(tr("%1, %2%3")
		                        .arg(info.title, info.console(),
		                             info.region.isEmpty() ? QString() : QStringLiteral(", ") + info.region));
		/* A disc's tracks stay where they are: a .cue names files beside
		 * it, and a disc is large. A cartridge is copied; a zipped one
		 * unzipped, which it must be, hull's programs reading the game
		 * itself. */
		copy_game->setEnabled(info.kind != game_info::mega_cd && info.inner.isEmpty());
		copy_game->setChecked(info.kind != game_info::mega_cd);
		copy_game->setText(info.inner.isEmpty()
		                       ? tr("&Keep a copy in the machine's folder, its saves and snapshots beside it")
		                       : tr("Unzipped into the machine's folder, its saves and snapshots beside it"));
		/* Its backend, and a name from its title until one is typed. */
		const int at = backend->findData(info.backend());

		if (at >= 0 && backend->currentIndex() != at)
			backend->setCurrentIndex(at);
		if (!name->isModified()) {
			name->setText(game_machine_name(info.title));
			if (!folder->isModified())
				folder->setText(machines_home() + QLatin1Char('/') + name->text());
		}
	});
	/* A board, each with its chip, and the firmware it boots: an ELF, a
	 * hex file or an ESP32's whole flash image, as the board takes. */
	board = new QComboBox;
	for (const QString &each : board_names()) {
		const QString family = board_family(each);

		board->addItem(family.isEmpty() ? each : QStringLiteral("%1 (%2)").arg(each, family), each);
	}
	board->setToolTip(tr("The board emulated: its chip, its flash and the parts hull models of it"));
	firmware = new QLineEdit;
	firmware->setPlaceholderText(tr("its firmware: an ELF, a hex file, or an ESP32's whole flash image"));
	firmware_row = new QWidget;
	{
		auto *row = new QHBoxLayout(firmware_row);

		row->setContentsMargins(0, 0, 0, 0);
		row->addWidget(firmware, 1);
		/* None of one's own: MicroPython's, which hull fetches for the
		 * ESP32, S3, C3 and C6, to make a board with at once. */
		micropython = new QPushButton(tr("Micro&Python"));
		micropython->setToolTip(tr("Fetch MicroPython for this board's chip and boot it: "
		                           "hull esp fetch micropython CHIP"));
		connect(micropython, &QPushButton::clicked, this, &new_machine_dialog::fetch_micropython);
		row->addWidget(micropython);
		auto offer = [this]() {
			micropython->setVisible(!board_micropython_chip(board->currentData().toString()).isEmpty());
		};
		connect(board, &QComboBox::currentIndexChanged, this, offer);
		offer();
		if (QGuiApplication::platformName() != QStringLiteral("offscreen")) {
			auto *browse = new QPushButton(QStringLiteral("Bro&wse..."));

			connect(browse, &QPushButton::clicked, this, [this]() {
				const QString chosen = QFileDialog::getOpenFileName(
				    this, tr("Firmware"), QDir::homePath(),
				    tr("Firmware (*.elf *.hex *.ihx *.bin *.fw);;All files (*)"));

				if (!chosen.isEmpty())
					firmware->setText(chosen);
			});
			row->addWidget(browse);
		}
	}
	/* An Apple II's floppy, chosen as the installer is. */
	floppy = new QLineEdit;
	floppy->setPlaceholderText(QStringLiteral("a disk image, .dsk .do .po .nib .woz, for drive 1"));
	floppy_row = new QWidget;
	{
		auto *row = new QHBoxLayout(floppy_row);

		row->setContentsMargins(0, 0, 0, 0);
		row->addWidget(floppy, 1);
		if (QGuiApplication::platformName() != QStringLiteral("offscreen")) {
			/* Bro&wse as the installer's: never shown together. The
			 * library's, as a console's game is chosen, its disks by
			 * their kind. */
			auto *browse = new QPushButton(QStringLiteral("Bro&wse..."));

			connect(browse, &QPushButton::clicked, this, [this]() {
				game_browser library(floppy->text().isEmpty() ? QString()
				                                              : QFileInfo(floppy->text().trimmed()).absolutePath(),
				                     game_info::apple2, this);

				if (library.exec() == QDialog::Accepted)
					floppy->setText(library.chosen());
			});
			row->addWidget(browse);
		}
	}
	/* As VirtualBox's New asks a type, and reads it off the disc: a
	 * Windows of 8 or later wants a PC of UEFI, Secure Boot and a TPM,
	 * and more memory than the engine's default for an older one. */
	guest = new QComboBox;
	guest->addItem(QStringLiteral("another OS, on a plain PC (BIOS)"), QString());
	guest->addItem(QStringLiteral("Windows 8 to 11 (UEFI, Secure Boot, TPM)"), QStringLiteral("windows"));
	connect(installer, &QLineEdit::textChanged, this, [this](const QString &path) {
		if (guest_chosen)
			return;
		const bool windows = is_windows_disc(path.trimmed());

		guest->setCurrentIndex(windows ? 1 : 0);
		/* Shown, as VirtualBox's suggestion is, and the user's to
		 * change: Windows setup refuses less than this. */
		if (windows && memory->text().trimmed().isEmpty())
			memory->setText(QStringLiteral("4G"));
		if (windows && cpus->value() == 0)
			cpus->setValue(2);
		/* Windows 11 refuses a disk under 64 GB; the 32 offered is
		 * moved up while it is still the offer. */
		if (windows && disk->value() == 32)
			disk->setValue(64);
	});
	connect(guest, &QComboBox::activated, this, [this]() { guest_chosen = true; });
	/* Windows installed with nobody at it, by `hull setup windows`: its
	 * Setup answered, an account made that logs on, the disc's edition
	 * 1, and a window on it all; on by default, a beginner having no
	 * reason to sit through Setup's pages. */
	unattended = new QCheckBox(QStringLiteral("Install it unattended: Setup answered, an account "
	                                          "made, the desktop at the end"));
	unattended->setChecked(true);
	account = new QLineEdit;
	{
		/* The user's own login name where Windows takes it. */
		static const QRegularExpression fits(QStringLiteral("^[A-Za-z0-9_-]{1,20}$"));
		const QString login = qEnvironmentVariable("USER");

		account->setText(fits.match(login).hasMatch() ? login : QStringLiteral("hull"));
	}
	account->setToolTip(QStringLiteral("The Windows account made, an administrator; its password "
	                                   "is kept in the folder's password file"));
	drivers = new QLineEdit;
	drivers->setPlaceholderText(QStringLiteral("virtio-win's .iso, for a desktop that follows the "
	                                           "window (optional)"));
	/* virtio-win's disc beside the Windows one, offered. */
	connect(installer, &QLineEdit::textChanged, this, [this](const QString &path) {
		if (!drivers->text().isEmpty() || !is_windows_disc(path.trimmed()))
			return;
		const QStringList found =
		    QDir(QFileInfo(path.trimmed()).absolutePath())
		        .entryList({ QStringLiteral("virtio-win*.iso") }, QDir::Files, QDir::Name);

		if (!found.isEmpty())
			drivers->setText(QFileInfo(path.trimmed()).absolutePath() + QLatin1Char('/') +
			                 found.last());
	});
	disk = new QSpinBox;
	disk->setRange(0, 4096);
	disk->setSuffix(QStringLiteral(" GiB"));
	disk->setSpecialValueText(QStringLiteral("none"));
	disk->setToolTip(QStringLiteral("A new disk in the folder, a qcow2 or for VirtualBox a "
	                                "VDI, taking room only as it is written"));
	problem = new QLabel;
	problem->setWordWrap(true);

	QFormLayout *form = new QFormLayout;
	form->addRow(QStringLiteral("&Name:"), name);
	form->addRow(QStringLiteral("&Folder:"), folder);
	form->addRow(QStringLiteral("S&ource:"), source);
	form->addRow(QStringLiteral("&Backend:"), backend);
	form->addRow(QStringLiteral("&Installer disc:"), installer_row);
	qobject_cast<QLabel *>(form->labelForField(installer_row))->setBuddy(installer);
	form->addRow(tr("Ga&me:"), game_row);
	qobject_cast<QLabel *>(form->labelForField(game_row))->setBuddy(game);
	form->addRow(QString(), game_about);
	form->addRow(QString(), copy_game);
	form->addRow(tr("Boa&rd:"), board);
	form->addRow(tr("Firmwar&e:"), firmware_row);
	qobject_cast<QLabel *>(form->labelForField(firmware_row))->setBuddy(firmware);
	form->addRow(QStringLiteral("Flopp&y:"), floppy_row);
	qobject_cast<QLabel *>(form->labelForField(floppy_row))->setBuddy(floppy);
	form->addRow(QStringLiteral("&Guest:"), guest);
	form->addRow(QStringLiteral("Unatt&ended:"), unattended);
	form->addRow(QStringLiteral("&Account:"), account);
	form->addRow(QStringLiteral("Dri&vers disc:"), drivers);
	form->addRow(QStringLiteral("New &disk:"), disk);
	/* A pc's two rows, shown for a pc alone; its source then unused. */
	auto pc_rows = [this, form]() {
		const bool pc = is_pc_backend(backend->currentData().toString());

		form->setRowVisible(installer_row, pc);
		form->setRowVisible(guest, pc);
		form->setRowVisible(disk, pc);
		/* What a PC does not take, out of its way: it boots its own
		 * media and runs no command of the file's, and has no overlay
		 * or agent for SSH. Its source only where it has no media. */
		form->setRowVisible(source, !pc || (disk->value() == 0 && installer->text().isEmpty()));
		/* A NES or Mega Drive game has no overlay, agent, memory or
		 * processors to choose, and is shown on its program's window. */
		const bool nes = backend->currentData().toString() == QStringLiteral("nes") ||
		                 backend->currentData().toString() == QStringLiteral("genesis");
		/* An Apple II likewise, its disk its own row, no command but
		 * hull-apple2's, and its door to ssh into. */
		const bool apple = backend->currentData().toString() == QStringLiteral("apple2");

		form->setRowVisible(floppy_row, apple);
		/* A board boots its firmware, and has no command, memory,
		 * processors, screen, sound, overlay or agent of the file's. */
		const bool is_board_chosen = backend->currentData().toString() == QStringLiteral("board");

		form->setRowVisible(board, is_board_chosen);
		form->setRowVisible(firmware_row, is_board_chosen);
		if (is_board_chosen)
			form->setRowVisible(source, false);
		/* A console's game its own row, its folder and file name made
		 * from it: no source or command to type. */
		form->setRowVisible(game_row, nes);
		form->setRowVisible(game_about, nes);
		form->setRowVisible(copy_game, nes);
		if (nes)
			form->setRowVisible(source, false);
		form->setRowVisible(command, !pc && !apple && !nes && !is_board_chosen);
		form->setRowVisible(overlay, !pc && !nes && !apple &&
		                             backend->currentData().toString() != QStringLiteral("mobile"));
		form->setRowVisible(ssh, !pc && backend->currentData().toString() != QStringLiteral("mobile"));
		form->setRowVisible(gpu, !apple && !nes);
		form->setRowVisible(sound, !apple && !nes);
		if ((nes || apple) && screen->currentData().toString().isEmpty())
			screen->setCurrentIndex(screen->findData(QStringLiteral("window")));
		if (pc && disk->value() == 0 && installer->text().isEmpty())
			disk->setValue(32);
		/* An unattended install: on qemu's PC, from a disc, Guest
		 * Windows or ReactOS's own CD; setup makes its own disk,
		 * memory and processors. An account and drivers are Windows'. */
		const QString kind = unattended_kind();
		const bool    offered = !kind.isEmpty();
		const bool    taken = offered && unattended->isChecked();
		const bool    windows = kind == QStringLiteral("windows");

		unattended->setText(windows ? QStringLiteral("Install it unattended: Setup answered, an "
		                                             "account made, the desktop at the end")
		                            : QStringLiteral("Install it unattended: its setup answered, "
		                                             "the desktop at the end"));
		form->setRowVisible(unattended, offered);
		form->setRowVisible(account, taken && windows);
		form->setRowVisible(drivers, taken && windows);
		form->setRowVisible(disk, pc && !taken);
		form->setRowVisible(memory, !taken && !nes && !apple && !is_board_chosen);
		form->setRowVisible(cpus, !taken && !nes && !apple && !is_board_chosen);
		form->setRowVisible(screen, !is_board_chosen);
		if (is_board_chosen) {
			form->setRowVisible(gpu, false);
			form->setRowVisible(sound, false);
			form->setRowVisible(overlay, false);
			form->setRowVisible(ssh, false);
		}
		/* An installer is watched: a PC is shown, here, unless told. */
		if (pc && screen->currentData().toString().isEmpty())
			screen->setCurrentIndex(screen->findData(QStringLiteral("local")));
	};
	connect(backend, &QComboBox::currentIndexChanged, this, pc_rows);
	connect(disk, &QSpinBox::valueChanged, this, pc_rows);
	connect(installer, &QLineEdit::textChanged, this, pc_rows);
	connect(guest, &QComboBox::currentIndexChanged, this, pc_rows);
	connect(unattended, &QCheckBox::toggled, this, pc_rows);
	/* A phone's sources in place of the others while mobile is chosen,
	 * the others back after; its screen VNC for a Cuttlefish, which draws
	 * no other. */
	const QStringList others = [this]() {
		QStringList items;

		for (int i = 0; i < source->count(); i++)
			items.append(source->itemText(i));
		return items;
	}();
	/* Whether the sources shown are a phone's, this dialog's own. */
	auto was_phone = std::make_shared<bool>(false);
	auto phone_rows = [this, others, was_phone]() {
		const bool phone = backend->currentData().toString() == QStringLiteral("mobile");

		if (phone != *was_phone) {
			const QString typed = source->currentText();

			/* First: clearing the list calls this again. */
			*was_phone = phone;
			source->clear();
			source->addItems(phone ? phone_sources() : others);
			/* None here: say where one comes from, rather than an
			 * empty list. */
			problem->setText(phone && source->count() == 0
			                     ? QStringLiteral("No phone on this host yet: `hull android fetch` or "
			                                      "`hull cuttlefish fetch` gets one, one on "
			                                      "a cable with USB debugging on is listed, or type "
			                                      "its source")
			                     : QString());
			if (!phone)
				source->setCurrentText(typed.startsWith(QStringLiteral("android:")) ||
				                               typed.startsWith(QStringLiteral("phone:")) ||
				                               typed.startsWith(QStringLiteral("cuttlefish:"))
				                           ? others.value(0) : typed);
		}
		/* The screens a phone's engine draws, the others not offered:
		 * the emulator's own window, or a Cuttlefish's VNC; none for
		 * either, headless. */
		const bool cuttlefish = source->currentText().startsWith(QStringLiteral("cuttlefish:"));
		auto      *items = qobject_cast<QStandardItemModel *>(screen->model());

		for (int i = 0; items && i < screen->count(); i++) {
			const QString kind = screen->itemData(i).toString();

			items->item(i)->setEnabled(!phone || kind.isEmpty() ||
			                           kind == (cuttlefish ? QStringLiteral("vnc")
			                                               : QStringLiteral("window")));
		}
		if (phone && cuttlefish)
			screen->setCurrentIndex(screen->findData(QStringLiteral("vnc")));
		else if (phone && !screen->currentData().toString().isEmpty() &&
		         screen->currentData().toString() != QStringLiteral("window"))
			screen->setCurrentIndex(0);
	};
	connect(backend, &QComboBox::currentIndexChanged, this, phone_rows);
	connect(source, &QComboBox::currentTextChanged, this, phone_rows);
	form->addRow(QStringLiteral("&Command:"), command);
	form->addRow(QStringLiteral("&Memory:"), memory);
	form->addRow(QStringLiteral("C&PUs:"), cpus);
	form->addRow(QStringLiteral("Sc&reen:"), screen);
	form->addRow(QStringLiteral("&3D:"), gpu);
	form->addRow(QString(), sound);
	form->addRow(QString(), overlay);
	form->addRow(QString(), ssh);
	/* A phone has no qemu tuning, no overlay and no SSH of its own: its
	 * rows go. */
	auto phone_hide = [this, form]() {
		const bool phone = backend->currentData().toString() == QStringLiteral("mobile");

		/* A played console's screen is its program's, sound and all; it
		 * has no overlay; and SSH is its door, the game on a terminal. */
		const bool played = backend->currentData().toString() == QStringLiteral("nes") ||
		                    backend->currentData().toString() == QStringLiteral("genesis") ||
		                    backend->currentData().toString() == QStringLiteral("apple2");

		/* Nor a board, which boots its firmware alone. */
		const bool board_chosen = backend->currentData().toString() == QStringLiteral("board");

		form->setRowVisible(gpu, !phone && !played && !board_chosen);
		form->setRowVisible(sound, !phone && !played && !board_chosen);
		const bool pc = is_pc_backend(backend->currentData().toString());

		form->setRowVisible(overlay, !phone && !pc && !played && !board_chosen);
		form->setRowVisible(ssh, !phone && !pc && !board_chosen);
		ssh->setText(played ? tr("&SSH into it: `ssh NAME.hull` plays it on a terminal")
		                    : QStringLiteral("&SSH into it (hull ssh)"));
		if (phone) {
			gpu->setCurrentIndex(0);
			sound->setChecked(false);
			overlay->setChecked(false);
			ssh->setChecked(false);
		}
	};
	connect(backend, &QComboBox::currentIndexChanged, this, phone_hide);
	phone_hide();
	/* After every row is in the form, which it shows and hides. */
	pc_rows();

	QDialogButtonBox *buttons =
	    new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
	connect(buttons, &QDialogButtonBox::accepted, this, &new_machine_dialog::accept);
	connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);

	QVBoxLayout *layout = new QVBoxLayout(this);
	layout->addLayout(form);
	layout->addWidget(problem);
	layout->addWidget(buttons);
}

void new_machine_dialog::fetch_micropython()
{
	const QString   chip = board_micropython_chip(board->currentData().toString());
	QProcess        fetch;
	QProgressDialog progress(tr("Fetching MicroPython for the %1...").arg(chip), tr("Cancel"), 0, 0, this);
	QEventLoop      wait;

	if (chip.isEmpty())
		return;
	problem->clear();
	progress.setWindowTitle(tr("MicroPython"));
	progress.setWindowModality(Qt::WindowModal);
	progress.setMinimumDuration(0);
	fetch.setStandardInputFile(QProcess::nullDevice());
	connect(&fetch, &QProcess::finished, &wait, &QEventLoop::quit);
	connect(&fetch, &QProcess::errorOccurred, &wait, &QEventLoop::quit);
	connect(&progress, &QProgressDialog::canceled, &fetch, &QProcess::kill);
	fetch.start(hull, { QStringLiteral("esp"), QStringLiteral("fetch"), QStringLiteral("micropython"), chip });
	if (fetch.state() != QProcess::NotRunning)
		wait.exec();
	progress.reset();
	/* Its image's path the last line of its output; why it failed its
	 * errors' last. */
	const QString said = QString::fromUtf8(fetch.readAllStandardOutput()).trimmed().section(QLatin1Char('\n'), -1);

	if (fetch.exitStatus() != QProcess::NormalExit || fetch.exitCode() != 0 || !QFileInfo(said).isFile()) {
		problem->setText(tr("hull esp fetch micropython %1 failed: %2")
		                     .arg(chip, QString::fromUtf8(fetch.readAllStandardError()).trimmed().section(QLatin1Char('\n'), -1)));
		return;
	}
	firmware->setText(said);
	if (!name->isModified() && name->text().trimmed().isEmpty()) {
		name->setText(QStringLiteral("micropython"));
		if (!folder->isModified())
			folder->setText(machines_home() + QStringLiteral("/micropython"));
	}
}

bool new_machine_dialog::pull(const QString &image)
{
	problem->clear();
	if (QMessageBox::question(this, QStringLiteral("Pull"),
	                          QStringLiteral("%1 is not in the store yet.\n\nFetch it from its "
	                                         "registry now (hull pull %1)?").arg(image)) !=
	    QMessageBox::Yes)
		return false;

	QProcess        fetch;
	QProgressDialog progress(QStringLiteral("Fetching %1...").arg(image), QStringLiteral("Cancel"),
	                         0, 0, this);
	QEventLoop      wait;
	QByteArray      output;

	progress.setWindowTitle(QStringLiteral("Pull"));
	progress.setWindowModality(Qt::WindowModal);
	progress.setMinimumDuration(0);
	fetch.setProcessChannelMode(QProcess::MergedChannels);
	fetch.setStandardInputFile(QProcess::nullDevice());
	connect(&fetch, &QProcess::readyRead, &progress, [&fetch, &progress, &output, image]() {
		/* Its newest line under the name, as the layers come; the end
		 * of it all kept, which says why where it fails. */
		output = (output + fetch.readAll()).right(4096);

		const QStringList said = QString::fromUtf8(output).trimmed().split(QLatin1Char('\n'));

		if (!said.last().isEmpty())
			progress.setLabelText(QStringLiteral("Fetching %1...\n%2").arg(image, said.last().left(80)));
	});
	connect(&fetch, &QProcess::finished, &wait, &QEventLoop::quit);
	connect(&fetch, &QProcess::errorOccurred, &wait, &QEventLoop::quit);
	connect(&progress, &QProgressDialog::canceled, &fetch, &QProcess::kill);
	fetch.start(hull, { QStringLiteral("pull"), image });
	if (fetch.state() != QProcess::NotRunning)
		wait.exec();
	progress.reset();
	output += fetch.readAll();
	if (fetch.error() == QProcess::FailedToStart || fetch.exitStatus() != QProcess::NormalExit ||
	    fetch.exitCode() != 0) {
		const QString said = QString::fromUtf8(output).trimmed().right(300);

		problem->setText(QStringLiteral("hull pull %1 failed: %2")
		                     .arg(image, said.isEmpty() ? fetch.errorString() : said));
		return false;
	}
	return true;
}

/* Windows of 8 or later as Guest, or ReactOS's CD under a plain PC's
 * Guest, from a disc on qemu's PC. */
QString new_machine_dialog::unattended_kind() const
{
	const QString disc = installer->text().trimmed();
	const QString chosen = guest->currentData().toString();

	if (backend->currentData().toString() != QStringLiteral("pc") || disc.isEmpty())
		return QString();
	if (chosen == QStringLiteral("windows"))
		return chosen;
	if (chosen.isEmpty() && is_reactos_disc(disc))
		return QStringLiteral("reactos");
	return QString();
}

void new_machine_dialog::accept()
{
	new_machine machine;
	QString     why;
	const QString dir = QDir(folder->text().trimmed()).absolutePath();
	const QString path = dir + QStringLiteral("/hull.conf");

	machine.hostname = name->text().trimmed();
	/* No name and no folder of its own would write ~/hull/hull.conf, a
	 * machine named for the home of them all. */
	if (machine.hostname.isEmpty() && dir == QDir(machines_home()).absolutePath()) {
		problem->setText(QStringLiteral("Give the machine a name"));
		name->setFocus();
		return;
	}
	/* Unattended: `hull setup windows` makes the folder, the answer
	 * stick, the disk and both specs, `hull setup reactos` the folder,
	 * its disc's answered copy, the disk and both specs; the window
	 * starts the install and lists the machine when it powers off. */
	const QString kind = unattended_kind();

	if (!kind.isEmpty() && unattended->isChecked()) {
		const bool    windows = kind == QStringLiteral("windows");
		const QString iso = QFileInfo(installer->text().trimmed()).absoluteFilePath();
		const QString driver_disc = drivers->text().trimmed();
		QStringList   arguments = { QStringLiteral("setup"), kind };
		QProcess      setup;

		if (windows)
			arguments << QStringLiteral("--user") << account->text().trimmed();

		/* A window on it where there is a desktop to put one on; on a
		 * terminal (qtty) there is none, and Output shows the boots. */
		if (QGuiApplication::platformName() != QStringLiteral("offscreen"))
			arguments << QStringLiteral("--screen");

		if (!QFileInfo(iso).isFile()) {
			problem->setText(QStringLiteral("%1: no such file").arg(iso));
			return;
		}
		if (QFileInfo::exists(dir)) {
			problem->setText(QStringLiteral("%1 is there already: an unattended install makes "
			                                "its folder itself").arg(dir));
			return;
		}
		if (windows && !driver_disc.isEmpty())
			arguments << QStringLiteral("--drivers") << QFileInfo(driver_disc).absoluteFilePath();
		arguments << iso << dir;
		/* It copies a whole disc, which may take minutes: the window goes on
		 * being drawn, and it can be given up. */
		QProgressDialog progress(QStringLiteral("Making %1...").arg(dir), QStringLiteral("Cancel"), 0, 0,
		                         this);
		QEventLoop      wait;

		progress.setWindowTitle(QStringLiteral("New"));
		progress.setWindowModality(Qt::WindowModal);
		progress.setMinimumDuration(0);
		setup.setProcessChannelMode(QProcess::MergedChannels);
		setup.setStandardInputFile(QProcess::nullDevice());
		connect(&setup, &QProcess::finished, &wait, &QEventLoop::quit);
		connect(&setup, &QProcess::errorOccurred, &wait, &QEventLoop::quit);
		connect(&progress, &QProgressDialog::canceled, &setup, &QProcess::terminate);
		setup.start(hull, arguments);
		if (setup.state() != QProcess::NotRunning)
			wait.exec();
		const bool cancelled = progress.wasCanceled();

		progress.reset();
		if (setup.state() != QProcess::NotRunning) {
			setup.kill();
			setup.waitForFinished(2000);
		}
		if (setup.error() == QProcess::FailedToStart || setup.exitStatus() != QProcess::NormalExit ||
		    setup.exitCode() != 0) {
			const QStringList said =
			    QString::fromUtf8(setup.readAll()).trimmed().split(QLatin1Char('\n'));

			/* Half a folder is its own, there being none before, and would
			 * refuse the next try. */
			QDir(dir).removeRecursively();
			problem->setText(cancelled ? QStringLiteral("Cancelled")
			                 : said.last().isEmpty()
			                     ? QStringLiteral("hull setup %1 failed").arg(kind)
			                     : said.last());
			return;
		}
		file = dir + QStringLiteral("/install.conf");
		installed_system = windows ? QStringLiteral("Windows") : QStringLiteral("ReactOS");
		QDialog::accept();
		return;
	}
	machine.source = source->currentText().trimmed();
	machine.backend = backend->currentData().toString();
	if (machine.backend == QStringLiteral("board")) {
		/* Its hidden rows, whatever was in them before a board was
		 * chosen: it boots its firmware and nothing else of the file's. */
		const QString chosen = firmware->text().trimmed();

		if (chosen.isEmpty()) {
			problem->setText(tr("Choose the firmware it boots"));
			firmware->setFocus();
			return;
		}
		if (!QFileInfo(chosen).isFile()) {
			problem->setText(QStringLiteral("%1: no such file").arg(chosen));
			return;
		}
		machine.backend = QStringLiteral("pc");
		machine.board = board->currentData().toString();
		machine.source = QStringLiteral("image:") + QFileInfo(chosen).absoluteFilePath();
		machine.hostname = name->text().trimmed();
		QString text = spec_text(machine, &why);

		if (text.isEmpty()) {
			problem->setText(why);
			return;
		}
		if (QFileInfo::exists(path)) {
			problem->setText(QStringLiteral("%1 is there already").arg(path));
			return;
		}
		if (!QDir().mkpath(dir)) {
			problem->setText(QStringLiteral("%1 could not be made").arg(dir));
			return;
		}
		bool              asked = false;
		const QStringList refused = planner_refusals(hull, text, dir, &asked);

		if (asked && !refused.isEmpty()) {
			problem->setText(QStringLiteral("Its engine does not take this: %1")
			                     .arg(refused.join(QStringLiteral("; "))));
			QDir().rmdir(dir);
			return;
		}
		QFile out(path);

		if (!out.open(QIODevice::WriteOnly | QIODevice::NewOnly) ||
		    out.write(text.toUtf8()) != text.toUtf8().size() || !out.flush()) {
			problem->setText(QStringLiteral("%1: %2").arg(path, out.errorString()));
			out.remove();
			return;
		}
		out.close();
		file = path;
		QDialog::accept();
		return;
	}
	machine.command = QProcess::splitCommand(command->text());
	machine.memory = memory->text().trimmed();
	machine.cpus = cpus->value();
	machine.overlay = overlay->isChecked();
	machine.ssh = ssh->isChecked();
	machine.display = screen->currentData().toString();
	machine.gpu = gpu->currentData().toString();
	machine.sound = sound->isChecked();
	/* A console's game: its folder the source, its file the command; or a
	 * copy in the machine's own folder, ./game. */
	QString copy_from;

	if (machine.backend == QStringLiteral("nes") || machine.backend == QStringLiteral("genesis")) {
		const QString   chosen = game->text().trimmed();
		const game_info info = read_game(chosen);

		machine.overlay = false;
		machine.memory.clear();
		machine.cpus = 0;
		machine.gpu.clear();
		machine.sound = false;
		if (chosen.isEmpty()) {
			problem->setText(tr("Choose the game it plays"));
			game->setFocus();
			return;
		}
		if (info.kind == game_info::none || info.backend() != machine.backend) {
			problem->setText(tr("%1 is not a game the %2 backend plays").arg(chosen, machine.backend));
			return;
		}
		const QFileInfo file(chosen);

		machine.command = { info.inner.isEmpty() ? file.fileName() : info.inner };
		if (!info.inner.isEmpty() || copy_game->isChecked()) {
			machine.source = QStringLiteral("dir:./game");
			copy_from = file.absoluteFilePath();
		} else {
			machine.source = QStringLiteral("dir:") + file.absolutePath();
		}
	}
	if (machine.backend == QStringLiteral("apple2")) {
		/* Its hidden rows, whatever was in them before apple2 was chosen;
		 * its sound comes with its window. */
		machine.command.clear();
		machine.overlay = false;
		machine.memory.clear();
		machine.cpus = 0;
		machine.gpu.clear();
		machine.sound = false;
		machine.floppy = floppy->text().trimmed();
		if (!machine.floppy.isEmpty())
			machine.floppy = QFileInfo(machine.floppy).absoluteFilePath();
		if (!machine.floppy.isEmpty() && !QFileInfo(machine.floppy).isFile()) {
			problem->setText(QStringLiteral("%1: no such file").arg(machine.floppy));
			return;
		}
	}
	if (is_pc_backend(machine.backend)) {
		/* Its hidden rows, whatever was in them before pc was chosen. */
		machine.command.clear();
		machine.overlay = false;
		machine.ssh = false;
		machine.guest = guest->currentData().toString();
		machine.installer = installer->text().trimmed();
		machine.disk_gigabytes = disk->value();
		if (!machine.installer.isEmpty())
			machine.installer = QFileInfo(machine.installer).absoluteFilePath();
		if (!machine.installer.isEmpty() && !QFileInfo(machine.installer).isFile()) {
			problem->setText(QStringLiteral("%1: no such file").arg(machine.installer));
			return;
		}
	}

	QString text = spec_text(machine, &why);

	if (text.isEmpty()) {
		problem->setText(why);
		return;
	}
	/* Never over a file of the user's: a second machine is a second
	 * directory, or (machines ...) written by hand. */
	if (QFileInfo::exists(path)) {
		problem->setText(QStringLiteral("%1 is there already").arg(path));
		return;
	}
	if (!QDir().mkpath(dir)) {
		problem->setText(QStringLiteral("%1 could not be made").arg(dir));
		return;
	}
	/* The game's copy first, the planner reading the folder it names. */
	const game_info copy_info = copy_from.isEmpty() ? game_info() : read_game(copy_from);
	const QString   copied = copy_from.isEmpty() ? QString()
	                         : dir + QStringLiteral("/game/") +
	                               (copy_info.inner.isEmpty() ? QFileInfo(copy_from).fileName() : copy_info.inner);
	auto undo_copy = [copied, dir]() {
		if (!copied.isEmpty()) {
			QFile::remove(copied);
			QDir().rmdir(dir + QStringLiteral("/game"));
		}
	};

	if (!copied.isEmpty()) {
		QString why_not;

		if (QFileInfo::exists(copied) || !QDir().mkpath(dir + QStringLiteral("/game")) ||
		    (copy_info.inner.isEmpty() ? !QFile::copy(copy_from, copied)
		                               : !extract_game(copy_from, copy_info.inner, copied, &why_not))) {
			problem->setText(why_not.isEmpty() ? tr("%1 could not be copied to %2").arg(copy_from, copied)
			                                   : tr("%1 could not be unzipped: %2").arg(copy_from, why_not));
			QDir().rmdir(dir + QStringLiteral("/game"));
			QDir().rmdir(dir);
			return;
		}
	}
	/* Only what the planner takes every field of: a choice its engine
	 * does not have -- a screen a container cannot show -- said here, with
	 * nothing made, rather than at Start. A planner that cannot be asked
	 * gives no verdict. */
	bool        asked = false;
	QStringList refused = planner_refusals(hull, text, dir, &asked);

	/* An image the store has not got, fetched here on a yes, as Images'
	 * Pull would, rather than sending the user to a terminal for it. */
	if (asked && refused.size() == 1 && refused.first().startsWith(QStringLiteral("source.ref.")) &&
	    refused.first().contains(QStringLiteral("hull pull"))) {
		if (pull(machine.source))
			refused = planner_refusals(hull, text, dir, &asked);
		else if (!problem->text().isEmpty()) {
			/* The pull's own failure, kept on screen. */
			undo_copy();
			QDir().rmdir(dir);
			return;
		}
	}

	if (asked && !refused.isEmpty()) {
		problem->setText(QStringLiteral("Its engine does not take this: %1")
		                     .arg(refused.join(QStringLiteral("; "))));
		undo_copy();
		QDir().rmdir(dir);
		return;
	}
	/* An image whose command is a lone shell would end as it starts, its
	 * input no terminal's: a command that keeps it up in its place, in
	 * the file and said there, so Start gives a machine to open a
	 * Terminal in, as VirtualBox's does. */
	if (machine.command.isEmpty() && is_lone_shell(resolved_command(hull, text, dir))) {
		machine.command = { QStringLiteral("sleep"), QStringLiteral("infinity") };
		machine.kept_up = true;
		text = spec_text(machine, &why);
	}
	/* The new disk first, so a file is written only naming one there;
	 * never over a disk that is. */
	const QString disk_path = dir + QLatin1Char('/') + new_disk_name(machine.backend);

	if (machine.disk_gigabytes > 0) {
		QProcess create;

		if (QFileInfo::exists(disk_path)) {
			problem->setText(QStringLiteral("%1 is there already").arg(disk_path));
			return;
		}
		create.setProcessChannelMode(QProcess::MergedChannels);
		create.setStandardInputFile(QProcess::nullDevice());
		create.start(QStringLiteral("qemu-img"),
		             { QStringLiteral("create"), QStringLiteral("-q"), QStringLiteral("-f"),
		               new_disk_name(machine.backend).section(QLatin1Char('.'), 1), disk_path,
		               QStringLiteral("%1G").arg(machine.disk_gigabytes) });
		if (!create.waitForFinished(60000) || create.exitStatus() != QProcess::NormalExit ||
		    create.exitCode() != 0) {
			problem->setText(QStringLiteral("qemu-img could not make %1: %2")
			                     .arg(disk_path, create.errorString() + QLatin1Char(' ') +
			                                         QString::fromUtf8(create.readAll()).trimmed()));
			QFile::remove(disk_path);
			return;
		}
	}
	QFile out(path);

	if (!out.open(QIODevice::WriteOnly | QIODevice::NewOnly) ||
	    out.write(text.toUtf8()) != text.toUtf8().size() || !out.flush()) {
		problem->setText(QStringLiteral("%1: %2").arg(path, out.errorString()));
		out.remove();
		undo_copy();
		if (machine.disk_gigabytes > 0)
			QFile::remove(disk_path);
		return;
	}
	out.close();
	file = path;
	QDialog::accept();
}

void new_machine_dialog::choose_game()
{
	const QString given = game->text().trimmed();
	game_browser  library(given.isEmpty() ? QString() : QFileInfo(given).absolutePath(), game_info::none, this);

	if (library.exec() != QDialog::Accepted)
		return;
	set_game(library.chosen());
}

void new_machine_dialog::set_game(const QString &path)
{
	const game_info info = read_game(path);

	/* An Apple II's disk: its own backend and row, its name as a game's. */
	if (info.kind == game_info::apple2) {
		backend->setCurrentIndex(backend->findData(QStringLiteral("apple2")));
		floppy->setText(path);
		if (!name->isModified()) {
			name->setText(game_machine_name(info.title));
			if (!folder->isModified())
				folder->setText(machines_home() + QLatin1Char('/') + name->text());
		}
		return;
	}
	game->setText(path);
}
