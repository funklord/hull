/* nes_view_test.cpp -- nes_view (gui/src/nes_view.h) against a stand-in
 * hull: a script answering `exec ID -- view` with the view's header and
 * one frame of $112233, then keeping every byte it is sent. Run offscreen
 * by `make check-nes`; everything is in a temporary directory of its own.
 * Checks the frame drawn, keys to pad 1 with releases reported (a
 * desktop's) and without them (a terminal's, under qtty). */

#include "nes_view.h"

#include <QApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QKeyEvent>
#include <QTemporaryDir>
#include <QThread>

#include <cstdio>

static int cases;
static int failures;

static void check(bool ok, const char *what)
{
	cases++;
	if (!ok) {
		failures++;
		std::printf("FAIL: %s\n", what);
	}
}

/* Events run until `done` or `ms` pass. */
template <typename F> static bool wait_for(F done, int ms)
{
	QElapsedTimer clock;

	clock.start();
	while (!done() && clock.elapsed() < ms) {
		QApplication::processEvents(QEventLoop::AllEvents, 20);
		QThread::msleep(10);
	}
	return done();
}

static void key(QWidget *to, QEvent::Type type, int code, bool repeat = false)
{
	QKeyEvent event(type, code, Qt::NoModifier, QString(), repeat);
	QApplication::sendEvent(to, &event);
}

static QByteArray kept(const QString &path)
{
	QFile file(path);
	return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

int main(int argc, char **argv)
{
	qputenv("QT_QPA_PLATFORM", "offscreen");
	QApplication  app(argc, argv);
	QTemporaryDir dir;

	if (!dir.isValid()) {
		std::printf("nes_view_test: no temporary directory\n");
		return 1;
	}
	{
		QFile frame(dir.filePath("frame"));
		frame.open(QIODevice::WriteOnly);
		for (int i = 0; i < 256 * 240; i++)
			frame.write("\x11\x22\x33", 3);
	}
	/* hull exec ID -- view: the header, the frame, then what it is sent
	 * kept in a file named for the id, until it is killed. */
	const QString hull = dir.filePath("hull");
	{
		QFile script(hull);
		script.open(QIODevice::WriteOnly);
		script.write(QStringLiteral("#!/bin/sh\n"
		                            "if [ \"$1 $3 $4\" = 'exec -- sound' ]; then\n"
		                            "  : > '%1/asked.'\"$2\"\n"
		                            "  printf 'hull-nes sound 1 48000 2 s16le\\n'\n"
		                            "  head -c 19200 /dev/zero\n"
		                            "  exec sleep 30\n"
		                            "fi\n"
		                            "[ \"$1 $3 $4\" = 'exec -- view' ] || exit 2\n"
		                            "printf 'hull-nes view 1 256 240 rgb\\n'\n"
		                            "cat '%1/frame'\n"
		                            "exec cat > '%1/sent.'\"$2\"\n").arg(dir.path()).toUtf8());
		script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
	}

	/* A desktop's: releases reported. */
	{
		nes_view view(hull, QStringLiteral("desk"));
		QString  why;

		check(view.open(&why), "the view starts");
		check(wait_for([&] { return view.frames() == 1; }, 5000), "the frame is read");
		/* Its sound is asked for where Qt finds an output to play it on. */
		wait_for([&] { return !view.hearing() || QFile::exists(dir.filePath("asked.desk")); }, 3000);
		check(view.hearing() == QFile::exists(dir.filePath("asked.desk")),
		      "its sound is asked for where it can be played, and only there");
		std::printf("nes_view_test: sound %s here\n", view.hearing() ? "asked" : "not asked, no output");
		check(view.picture().pixel(0, 0) == qRgb(0x11, 0x22, 0x33) &&
		      view.picture().pixel(255, 239) == qRgb(0x11, 0x22, 0x33), "and drawn as sent");
		key(&view, QEvent::KeyPress, Qt::Key_X);
		check(view.pad() == 0x01, "X is A");
		key(&view, QEvent::KeyPress, Qt::Key_Right);
		check(view.pad() == 0x81, "held with Right");
		key(&view, QEvent::KeyRelease, Qt::Key_X);
		check(view.pad() == 0x80, "and X let go, Right still held");
		key(&view, QEvent::KeyRelease, Qt::Key_Right, true);
		check(view.pad() == 0x80, "a desktop's autorepeat release lets nothing go");
		key(&view, QEvent::KeyRelease, Qt::Key_Right);
		check(view.pad() == 0x00, "a real one does");
		wait_for([&] { return kept(dir.filePath("sent.desk")).size() == 4; }, 3000);
		check(kept(dir.filePath("sent.desk")) == QByteArray("\x01\x81\x80\x00", 4),
		      "each change is one byte on the view's input");
		key(&view, QEvent::KeyPress, Qt::Key_Return);
		wait_for([] { return false; }, 700);
		check(view.pad() == 0x08, "once releases are seen, a press holds until its release");
	}

	/* A terminal's, under qtty: no release ever reported. */
	{
		nes_view view(hull, QStringLiteral("tty"));
		QString  why;

		view.open(&why);
		wait_for([&] { return view.frames() == 1; }, 5000);
		key(&view, QEvent::KeyPress, Qt::Key_Z);
		check(view.pad() == 0x02, "Z is B");
		wait_for([] { return false; }, 300);
		check(view.pad() == 0x02, "with no releases, a press is held past a terminal's repeat delay");
		key(&view, QEvent::KeyPress, Qt::Key_Z);
		wait_for([] { return false; }, 100);
		check(view.pad() == 0x02, "and a repeat keeps it held");
		check(wait_for([&] { return view.pad() == 0x00; }, 1000), "and it is let go once they stop");
		key(&view, QEvent::KeyPress, Qt::Key_F1);
		check(view.pad() == 0x00, "a key that is no button is not the pad's");
	}

	/* Under qtty: a printable comes as its text alone, key code 0, and a
	 * release is made up at once after every press. */
	{
		app.setProperty("hull_tui", true);
		nes_view view(hull, QStringLiteral("qtty"));
		QString  why;

		view.open(&why);
		wait_for([&] { return view.frames() == 1; }, 5000);
		{
			QKeyEvent press(QEvent::KeyPress, 0, Qt::NoModifier, QStringLiteral("x"));
			QApplication::sendEvent(&view, &press);
		}
		check(view.pad() == 0x01, "x as text alone is A");
		{
			QKeyEvent release(QEvent::KeyRelease, 0, Qt::NoModifier, QStringLiteral("x"));
			QApplication::sendEvent(&view, &release);
		}
		check(view.pad() == 0x01, "and qtty's made-up release does not let it go");
		check(wait_for([&] { return view.pad() == 0x00; }, 1500), "the hold does");
		wait_for([] { return false; }, 300);
		check(!view.hearing() && !QFile::exists(dir.filePath("asked.qtty")),
		      "under qtty no sound is asked for");
		app.setProperty("hull_tui", false);
	}

	std::printf("nes_view_test: %d cases, %d failed\n", cases, failures);
	return failures == 0 ? 0 : 1;
}
