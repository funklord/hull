/* game_browser_test.cpp -- a game's file read (gui/src/game_info.h), the
 * library that lists them (gui/src/game_browser.h), and New made from a
 * game (gui/src/new_machine_dialog.h): headers of each console's kind,
 * zips stored and deflated, No-Intro's names, the browser's search,
 * consoles and folders, and the machine New writes -- its game copied or
 * unzipped beside it, no hostname. Arguments: hull, whose planner New
 * asks, and a scratch directory, the test's home. Run offscreen by
 * `make check-gui`. */

#include "game_browser.h"
#include "game_info.h"
#include "new_machine_dialog.h"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QThread>
#include <QTreeView>

#include <cstdio>

#include <zlib.h>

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

static void put(const QString &path, const QByteArray &bytes)
{
	QFile file(path);

	file.open(QIODevice::WriteOnly | QIODevice::Truncate);
	file.write(bytes);
}

static QString read(const QString &path)
{
	QFile file(path);
	return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()) : QString();
}

/* A NES cartridge: iNES, 2 x 16K of program, 1 x 8K of character, mapper
 * 4, a battery. */
static QByteArray nes_rom()
{
	QByteArray rom(16 + 2 * 16384 + 8192, '\0');

	rom.replace(0, 4, QByteArray("NES\x1a", 4));
	rom[4] = 2;
	rom[5] = 1;
	rom[6] = char(0x42);    /* mapper low nibble 4, battery */
	return rom;
}

/* A Mega Drive (or 32X) cartridge's header, its names, serial, region
 * and save RAM where asked. */
static QByteArray sega_cartridge(const char *system, const char *title, const char *region, bool saves)
{
	QByteArray rom(0x8000, '\0');
	auto field = [&rom](int at, const char *text, int length) {
		QByteArray padded = QByteArray(text).leftJustified(length, ' ', true);

		rom.replace(at, length, padded);
	};

	field(0x100, system, 16);
	field(0x120, "DOMESTIC NAME", 48);
	field(0x150, title, 48);
	field(0x180, "GM 12345678-00", 14);
	if (saves)
		rom.replace(0x1B0, 2, "RA");
	field(0x1F0, region, 16);
	return rom;
}

/* A zip of one file, stored or deflated, as zip(1) writes it. */
static QByteArray zip_of(const QString &name, const QByteArray &data, bool deflated, quint32 *crc_out = nullptr)
{
	const quint32 crc = crc32(0, reinterpret_cast<const Bytef *>(data.constData()), uInt(data.size()));
	QByteArray    packed = data;

	if (deflated) {
		z_stream z{};

		deflateInit2(&z, 9, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY);
		packed.resize(int(deflateBound(&z, uLong(data.size()))));
		z.next_in   = reinterpret_cast<Bytef *>(const_cast<char *>(data.constData()));
		z.avail_in  = uInt(data.size());
		z.next_out  = reinterpret_cast<Bytef *>(packed.data());
		z.avail_out = uInt(packed.size());
		deflate(&z, Z_FINISH);
		packed.resize(int(z.total_out));
		deflateEnd(&z);
	}
	if (crc_out != nullptr)
		*crc_out = crc;
	auto le16 = [](QByteArray &b, quint16 v) { b.append(char(v)).append(char(v >> 8)); };
	auto le32 = [](QByteArray &b, quint32 v) {
		b.append(char(v)).append(char(v >> 8)).append(char(v >> 16)).append(char(v >> 24));
	};
	const QByteArray file = name.toUtf8();
	const quint16    method = deflated ? 8 : 0;
	QByteArray       out;

	le32(out, 0x04034b50), le16(out, 20), le16(out, 0), le16(out, method), le16(out, 0), le16(out, 0);
	le32(out, crc), le32(out, quint32(packed.size())), le32(out, quint32(data.size()));
	le16(out, quint16(file.size())), le16(out, 0);
	out += file + packed;
	const quint32 central = quint32(out.size());

	le32(out, 0x02014b50), le16(out, 20), le16(out, 20), le16(out, 0), le16(out, method), le16(out, 0);
	le16(out, 0), le32(out, crc), le32(out, quint32(packed.size())), le32(out, quint32(data.size()));
	le16(out, quint16(file.size())), le16(out, 0), le16(out, 0), le16(out, 0), le16(out, 0), le32(out, 0);
	le32(out, 0);
	out += file;
	const quint32 length = quint32(out.size()) - central;

	le32(out, 0x06054b50), le16(out, 0), le16(out, 0), le16(out, 1), le16(out, 1);
	le32(out, length), le32(out, central), le16(out, 0);
	return out;
}

static bool wait_for(const std::function<bool()> &done, int ms)
{
	QElapsedTimer clock;

	clock.start();
	while (!done() && clock.elapsed() < ms) {
		QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
		QThread::msleep(5);
	}
	return done();
}

int main(int argc, char **argv)
{
	if (argc != 3) {
		std::fprintf(stderr, "usage: game_browser_test HULL SCRATCH\n");
		return 2;
	}
	const QString hull = QString::fromLocal8Bit(argv[1]);
	const QString home = QString::fromLocal8Bit(argv[2]);

	/* A home of the test's: the recent folders kept, ~/hull written. */
	qputenv("HOME", home.toLocal8Bit());
	qputenv("XDG_CONFIG_HOME", (home + QStringLiteral("/.config")).toLocal8Bit());
	qputenv("QT_QPA_PLATFORM", "offscreen");
	QApplication app(argc, argv);
	const QString games = home + QStringLiteral("/games");

	QDir().mkpath(games + QStringLiteral("/more"));

	/* --- each console's header ------------------------------------------ */
	put(games + QStringLiteral("/Hull Quest (USA) (Rev 1).nes"), nes_rom());
	put(games + QStringLiteral("/sonic.md"), sega_cartridge("SEGA MEGA DRIVE", "HULL SPEEDSTER", "JUE", true));
	put(games + QStringLiteral("/star.32x"), sega_cartridge("SEGA 32X", "HULL STAR", "4", false));
	put(games + QStringLiteral("/notes.bin"), QByteArray(4096, 'x'));   /* a .bin that is no cartridge */
	put(games + QStringLiteral("/disk.dsk"), QByteArray(143360, '\0'));
	{
		/* A Mega CD disc: its sheet and a raw track, sync first. */
		QByteArray track = QByteArray::fromHex("00ffffffffffffffffffff00") + QByteArray(4, '\0');
		QByteArray sector(2048, '\0');

		sector.replace(0, 16, "SEGADISCSYSTEM  ");
		sector.replace(0x100, 15, "SEGA MEGA DRIVE");
		sector.replace(0x150, 13, "HULL CD QUEST");
		sector.replace(0x1F0, 1, "U");
		track += sector;
		track.resize(2352 * 4);
		put(games + QStringLiteral("/cdgame.bin"), track);
		put(games + QStringLiteral("/cdgame.cue"),
		    "FILE \"cdgame.bin\" BINARY\n  TRACK 01 MODE1/2352\n    INDEX 01 00:00:00\n"
		    "  TRACK 02 AUDIO\n    INDEX 01 00:02:00\n");
	}
	quint32 crc = 0;

	put(games + QStringLiteral("/zipped.zip"),
	    zip_of(QStringLiteral("Zipped Hero (Europe).nes"), nes_rom(), true, &crc));
	put(games + QStringLiteral("/stored.zip"), zip_of(QStringLiteral("Stored Hero.nes"), nes_rom(), false));
	put(games + QStringLiteral("/more/deep.nes"), nes_rom());

	{
		const game_info nes = read_game(games + QStringLiteral("/Hull Quest (USA) (Rev 1).nes"));

		check(nes.kind == game_info::nes && nes.backend() == QStringLiteral("nes"), "an iNES file is a NES game");
		check(nes.title == QStringLiteral("Hull Quest") && nes.region == QStringLiteral("USA"),
		      "its No-Intro name gives title and region", nes.title + QStringLiteral(" / ") + nes.region);
		check(nes.details.join(QLatin1Char('|')).contains(QStringLiteral("Mapper 4")) &&
		          nes.details.join(QLatin1Char('|')).contains(QStringLiteral("Tagged Rev 1")) && nes.saves,
		      "its mapper, battery and other tags", nes.details.join(QLatin1Char('|')));
		const game_info md = read_game(games + QStringLiteral("/sonic.md"));

		check(md.kind == game_info::mega_drive && md.title == QStringLiteral("HULL SPEEDSTER") &&
		          md.region == QStringLiteral("Japan, USA, Europe") && md.saves,
		      "a Mega Drive cartridge's header: overseas title, regions, save RAM",
		      md.title + QStringLiteral(" / ") + md.region);
		const game_info star = read_game(games + QStringLiteral("/star.32x"));

		check(star.kind == game_info::sega_32x && star.backend() == QStringLiteral("genesis") &&
		          star.region == QStringLiteral("USA"),
		      "a 32X cartridge, its region from a hex digit", star.region);
		check(read_game(games + QStringLiteral("/notes.bin")).kind == game_info::none,
		      "a .bin with no Sega header is no game");
		const game_info cd = read_game(games + QStringLiteral("/cdgame.cue"));

		check(cd.kind == game_info::mega_cd && cd.title == QStringLiteral("HULL CD QUEST") &&
		          cd.details.join(QLatin1Char('|')).contains(QStringLiteral("2 tracks")),
		      "a Mega CD sheet read through its raw track", cd.title + QStringLiteral(" / ") + cd.details.join(QLatin1Char('|')));
		check(read_game(games + QStringLiteral("/disk.dsk")).kind == game_info::apple2, "an Apple II disk");
		const game_info zipped = read_game(games + QStringLiteral("/zipped.zip"));

		check(zipped.kind == game_info::nes && zipped.inner == QStringLiteral("Zipped Hero (Europe).nes") &&
		          zipped.title == QStringLiteral("Zipped Hero") && zipped.region == QStringLiteral("Europe"),
		      "a deflated zip's game read inside it", zipped.inner + QStringLiteral(" / ") + zipped.title);
		check(read_game(games + QStringLiteral("/stored.zip")).kind == game_info::nes, "a stored zip's too");
		check(game_machine_name(QStringLiteral("Super Mario Bros. 3")) == QStringLiteral("super-mario-bros-3"),
		      "a machine named from a title");
	}
	/* Unzipped whole, its checksum held; a damaged one refused. */
	{
		QString why;

		check(extract_game(games + QStringLiteral("/zipped.zip"), QStringLiteral("Zipped Hero (Europe).nes"),
		                   home + QStringLiteral("/out.nes"), &why) &&
		          QFile(home + QStringLiteral("/out.nes")).size() == nes_rom().size(),
		      "a zipped game unzipped whole", why);
		QByteArray damaged = zip_of(QStringLiteral("bad.nes"), nes_rom(), false);

		damaged[30 + 7 + 100] = char(damaged[30 + 7 + 100] ^ 0xff);   /* a byte of its data */
		put(home + QStringLiteral("/bad.zip"), damaged);
		check(!extract_game(home + QStringLiteral("/bad.zip"), QStringLiteral("bad.nes"), home + QStringLiteral("/bad.nes"),
		                    &why) && why.contains(QStringLiteral("checksum")) &&
		          !QFile::exists(home + QStringLiteral("/bad.nes")),
		      "a damaged one refused, nothing left behind", why);
	}

	/* --- the library ----------------------------------------------------- */
	{
		game_browser library(games);

		check(wait_for([&library]() { return library.loaded(); }, 5000), "the folder's games are read");
		/* 1 folder and 7 games: the NES, Mega Drive, 32X, disc, disk and
		 * the two zips; notes.bin is none. */
		check(library.shown() == 8, "the folder and its games listed, no non-game",
		      QString::number(library.shown()));
		auto *search = library.findChild<QLineEdit *>(QStringLiteral("search"));

		search->setText(QStringLiteral("hero"));
		check(library.shown() == 2, "a search by title", QString::number(library.shown()));
		/* Down in the search goes into the list, to a row it found,
		 * where no row was current: by Qt it did nothing in a field. */
		library.show();
		auto *rows = library.findChild<QTreeView *>();
		QKeyEvent down(QEvent::KeyPress, Qt::Key_Down, Qt::NoModifier);

		if (rows != nullptr)
			rows->setCurrentIndex(QModelIndex());
		QApplication::sendEvent(search, &down);
		check(rows != nullptr && rows->currentIndex().isValid() &&
		          rows->currentIndex().data().toString().contains(QStringLiteral("Hero")),
		      "Down in the search goes to a row found",
		      rows != nullptr ? rows->currentIndex().data().toString() : QString());
		library.hide();
		search->clear();
		auto *consoles = library.findChild<QComboBox *>(QStringLiteral("console"));

		consoles->setCurrentIndex(consoles->findData(int(game_info::mega_drive)));
		check(library.shown() == 2, "Mega Drive and 32X together", QString::number(library.shown()));
		consoles->setCurrentIndex(consoles->findData(int(game_info::nes)));
		check(library.shown() == 3, "the NES games, zipped ones among them", QString::number(library.shown()));
		consoles->setCurrentIndex(0);
		library.open_folder(games + QStringLiteral("/more"));
		check(wait_for([&library]() { return library.loaded(); }, 5000) && library.shown() == 1,
		      "a folder opened in place", QString::number(library.shown()));
	}
	{
		/* The first game selected on opening: Choose takes it, and its
		 * folder is the first of the recent ones after. */
		game_browser library(games + QStringLiteral("/more"));

		wait_for([&library]() { return library.loaded(); }, 5000);
		library.accept();
		check(library.result() == QDialog::Accepted &&
		          library.chosen() == games + QStringLiteral("/more/deep.nes") &&
		          library.chosen_info().kind == game_info::nes,
		      "Choose takes the game selected", library.chosen());
		check(game_browser::recent_folders().value(0) == games + QStringLiteral("/more"),
		      "its folder kept, first of the recent ones", game_browser::recent_folders().join(QLatin1Char(' ')));
	}

	{
		/* Return in the search chooses what it found, by the search
		 * rather than the default button it had reached. */
		game_browser library(games);

		wait_for([&library]() { return library.loaded(); }, 5000);
		library.show();
		auto *search = library.findChild<QLineEdit *>(QStringLiteral("search"));

		search->setText(QStringLiteral("zipped"));
		QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);

		QApplication::sendEvent(search, &enter);
		check(library.result() == QDialog::Accepted &&
		          library.chosen() == games + QStringLiteral("/zipped.zip"),
		      "Return in the search chooses the game found", library.chosen());
	}

	/* --- New for a game ----------------------------------------------------- */
	{
		new_machine_dialog dialog(hull, {});

		dialog.set_game(games + QStringLiteral("/Hull Quest (USA) (Rev 1).nes"));
		dialog.accept();
		const QString made = home + QStringLiteral("/hull/hull-quest/hull.conf");
		const QString text = read(made);

		check(dialog.result() == QDialog::Accepted && dialog.written() == made,
		      "New for a NES game writes ~/hull/NAME, named from its title", dialog.written());
		check(text.contains(QStringLiteral("(backend nes)")) && text.contains(QStringLiteral("dir:./game")) &&
		          text.contains(QStringLiteral("\"Hull Quest (USA) (Rev 1).nes\"")) &&
		          !text.contains(QStringLiteral("hostname")),
		      "its backend, its copy as the source, no hostname", text);
		check(QFile(home + QStringLiteral("/hull/hull-quest/game/Hull Quest (USA) (Rev 1).nes")).size() ==
		          nes_rom().size(),
		      "the game copied beside it");
	}
	{
		new_machine_dialog dialog(hull, {});

		dialog.set_game(games + QStringLiteral("/zipped.zip"));
		dialog.accept();
		const QString text = read(home + QStringLiteral("/hull/zipped-hero/hull.conf"));

		check(dialog.result() == QDialog::Accepted && text.contains(QStringLiteral("\"Zipped Hero (Europe).nes\"")),
		      "New for a zipped game names the game inside it", text + dialog.written());
		check(QFile(home + QStringLiteral("/hull/zipped-hero/game/Zipped Hero (Europe).nes")).size() ==
		          nes_rom().size(),
		      "unzipped into the machine's folder");
	}
	{
		new_machine_dialog dialog(hull, {});

		dialog.set_game(games + QStringLiteral("/sonic.md"));
		dialog.accept();
		check(read(home + QStringLiteral("/hull/hull-speedster/hull.conf")).contains(QStringLiteral("(backend genesis)")),
		      "a Mega Drive game's machine is genesis's", dialog.written());
	}

	/* --- New for a board ---------------------------------------------------- */
	{
		/* A row by its label, as the form pairs them. */
		auto row = [](const QDialog &dialog, const QString &label) -> QWidget * {
			for (const QLabel *l : dialog.findChildren<QLabel *>())
				if (QString(l->text()).remove(QLatin1Char('&')) == label + QLatin1Char(':'))
					return l->buddy();
			return nullptr;
		};
		new_machine_dialog dialog(hull, {});
		auto              *backend = qobject_cast<QComboBox *>(row(dialog, QStringLiteral("Backend")));
		auto              *board = qobject_cast<QComboBox *>(row(dialog, QStringLiteral("Board")));
		auto              *firmware = qobject_cast<QLineEdit *>(row(dialog, QStringLiteral("Firmware")));
		auto              *name = qobject_cast<QLineEdit *>(row(dialog, QStringLiteral("Name")));
		const QString      image = home + QStringLiteral("/blink.elf");

		put(image, QByteArray("\x7f" "ELF", 4));
		check(backend != nullptr && board != nullptr && firmware != nullptr && name != nullptr,
		      "New has Backend, Board, Firmware and Name rows");
		if (backend != nullptr && board != nullptr && firmware != nullptr && name != nullptr) {
			backend->setCurrentIndex(backend->findData(QStringLiteral("board")));
			check(board->isVisibleTo(&dialog) && firmware->isVisibleTo(&dialog),
			      "a board's rows shown");
			/* Nothing its engine refuses, whichever handler ran last. */
			QStringList shown;

			for (QWidget *w : dialog.findChildren<QWidget *>())
				if (w->isVisibleTo(&dialog))
					if (auto *box = qobject_cast<QCheckBox *>(w))
						shown << box->text();
			for (const char *label : { "Source", "Memory", "CPUs", "Command", "Screen", "3D" })
				if (row(dialog, QString::fromLatin1(label)) != nullptr &&
				    row(dialog, QString::fromLatin1(label))->isVisibleTo(&dialog))
					shown << QString::fromLatin1(label);
			check(shown.isEmpty(), "a board offered nothing its engine refuses", shown.join(QStringLiteral(", ")));
			check(board->findData(QStringLiteral("arduino-uno")) >= 0 &&
			          board->itemText(board->findData(QStringLiteral("arduino-uno"))).contains(QStringLiteral("AVR")),
			      "a board offered with its chip");
			board->setCurrentIndex(board->findData(QStringLiteral("arduino-uno")));
			name->setText(QStringLiteral("uno"));
			emit name->textEdited(name->text());
			dialog.accept();
			check(dialog.result() != QDialog::Accepted, "no firmware, no machine");
			firmware->setText(image);
			dialog.accept();
		}
		const QString text = read(home + QStringLiteral("/hull/uno/hull.conf"));

		check(dialog.result() == QDialog::Accepted && text.contains(QStringLiteral("(backend pc)")) &&
		          text.contains(QStringLiteral("(source \"image:") + image + QLatin1Char('"')) &&
		          text.contains(QStringLiteral("(tuning (pc (machine arduino-uno)))")) &&
		          !text.contains(QStringLiteral("(memory")) && !text.contains(QStringLiteral("(display")),
		      "New writes a board booted from its firmware, nothing it refuses", text + dialog.written());
	}

	/* MicroPython for a board, over a stand-in hull: offered for an
	 * ESP32, its image the firmware; not for an Arduino. */
	{
		auto row = [](const QDialog &dialog, const QString &label) -> QWidget * {
			for (const QLabel *l : dialog.findChildren<QLabel *>())
				if (QString(l->text()).remove(QLatin1Char('&')) == label + QLatin1Char(':'))
					return l->buddy();
			return nullptr;
		};
		const QString fake = home + QStringLiteral("/fake-mp");
		const QString image = home + QStringLiteral("/esp32.bin");

		put(image, QByteArray(4, '\xff'));
		put(fake, QStringLiteral("#!/bin/sh\n[ \"$*\" = 'esp fetch micropython esp32' ] || exit 2\necho '%1'\n")
		              .arg(image)
		              .toUtf8());
		QFile::setPermissions(fake, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
		new_machine_dialog dialog(fake, {});
		auto              *backend = qobject_cast<QComboBox *>(row(dialog, QStringLiteral("Backend")));
		auto              *board = qobject_cast<QComboBox *>(row(dialog, QStringLiteral("Board")));
		auto              *firmware = qobject_cast<QLineEdit *>(row(dialog, QStringLiteral("Firmware")));
		QPushButton       *micropython = nullptr;

		for (QPushButton *b : dialog.findChildren<QPushButton *>())
			if (b->text() == QStringLiteral("Micro&Python"))
				micropython = b;
		check(backend != nullptr && board != nullptr && firmware != nullptr && micropython != nullptr,
		      "New has a MicroPython button by the firmware");
		if (backend != nullptr && board != nullptr && firmware != nullptr && micropython != nullptr) {
			backend->setCurrentIndex(backend->findData(QStringLiteral("board")));
			board->setCurrentIndex(board->findData(QStringLiteral("arduino-uno")));
			check(!micropython->isVisibleTo(&dialog), "no MicroPython offered for an Arduino");
			board->setCurrentIndex(board->findData(QStringLiteral("esp32-devkitc")));
			check(micropython->isVisibleTo(&dialog), "MicroPython offered for an ESP32");
			micropython->click();
			check(firmware->text() == image && qobject_cast<QLineEdit *>(row(dialog, QStringLiteral("Name")))->text() ==
			                                       QStringLiteral("micropython"),
			      "the fetched image its firmware, and a name", firmware->text());
		}
	}

	std::printf("game_browser_test: %d cases, %d failed\n", cases, failures);
	return failures == 0 ? 0 : 1;
}
