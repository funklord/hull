/* play_view_test.cpp -- play_view (gui/src/play_view.h) against a
 * stand-in hull: a script answering `exec ID -- view` with the view's
 * header and one frame of $112233, a NES's or, for an id starting a2, an
 * Apple II's, or md, a Mega Drive's, then keeping every byte it is sent. Run offscreen by `make
 * check-nes`; everything is in a temporary directory of its own. Checks
 * the frame drawn, keys to a NES's pad 1 with releases reported (a
 * desktop's) and without them (a terminal's, under qtty), keys typed
 * into an Apple II, and a Mega Drive's pad sent in its two halves. */

#include "play_view.h"

#include <QApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QKeyEvent>
#include <QPaintEvent>
#include <QPainter>
#include <QTemporaryDir>
#include <QThread>

#include <cstdio>
#include <utility>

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
		std::printf("play_view_test: no temporary directory\n");
		return 1;
	}
	{
		QFile frame(dir.filePath("frame"));
		frame.open(QIODevice::WriteOnly);
		frame.write("\x07\0\0\0\0\0\0\0", 8);   /* its frame number, 7 */
		for (int i = 0; i < 256 * 240; i++)
			frame.write("\x11\x22\x33", 3);
	}
	{
		QFile frame(dir.filePath("frame2"));
		frame.open(QIODevice::WriteOnly);
		frame.write("\x07\0\0\0\0\0\0\0", 8);   /* its frame number, 7 */
		for (int i = 0; i < 560 * 384; i++)
			frame.write("\x11\x22\x33", 3);
	}
	{
		QFile frame(dir.filePath("frame3"));
		frame.open(QIODevice::WriteOnly);
		frame.write("\x07\0\0\0\0\0\0\0", 8);   /* its frame number, 7 */
		for (int i = 0; i < 320 * 240; i++)
			frame.write("\x11\x22\x33", 3);
	}
	{
		QFile frame(dir.filePath("frame4"));
		frame.open(QIODevice::WriteOnly);
		frame.write("\x08\0\0\0\0\0\0\0", 8);
		for (int i = 0; i < 256 * 240; i++)
			frame.write("\x44\x55\x66", 3);
	}
	/* hull exec ID -- view: the header, the frame, then what it is sent
	 * kept in a file named for the id, until it is killed. */
	const QString hull = dir.filePath("hull");
	{
		QFile script(hull);
		script.open(QIODevice::WriteOnly);
		script.write(QStringLiteral("#!/bin/sh\n"
		                            "case $2 in\n"
		                            "a2*)\n"
		                            "  if [ \"$1 $3 $4\" = 'exec -- sound' ]; then\n"
		                            "    : > '%1/asked.'\"$2\"\n"
		                            "    printf 'hull-apple2 sound 2 44100 2 s16le\\n'\n"
		                            "    exec sleep 30\n"
		                            "  fi\n"
		                            "  printf 'hull-apple2 view 2 560 384 rgb\\n'\n"
		                            "  cat '%1/frame2'\n"
		                            "  exec cat > '%1/sent.'\"$2\" ;;\n"
		                            "md*)\n"
		                            "  [ \"$1 $3 $4\" = 'exec -- view' ] || exec sleep 30\n"
		                            "  printf 'hull-genesis view 2 320 240 rgb\\n'\n"
		                            "  cat '%1/frame3'\n"
		                            "  exec cat > '%1/sent.'\"$2\" ;;\n"
		                            "two*)\n"
		                            "  [ \"$1 $3 $4\" = 'exec -- view' ] || exec sleep 30\n"
		                            "  printf 'hull-nes view 2 256 240 rgb\\n'\n"
		                            "  cat '%1/frame'\n"
		                            "  sleep 1\n"
		                            "  cat '%1/frame4'\n"
		                            "  exec sleep 30 ;;\n"
		                            "bad*)\n"
		                            "  printf 'hull-nes view 2 999 240 rgb\\n'\n"
		                            "  exec sleep 30 ;;\n"
		                            "esac\n"
		                            "if [ \"$1 $3 $4\" = 'exec -- sound' ]; then\n"
		                            "  : > '%1/asked.'\"$2\"\n"
		                            "  printf 'hull-nes sound 2 48000 2 s16le\\n'\n"
		                            "  head -c 19200 /dev/zero\n"
		                            "  exec sleep 30\n"
		                            "fi\n"
		                            "[ \"$1 $3 $4\" = 'exec -- view' ] || exit 2\n"
		                            "printf 'hull-nes view 2 256 240 rgb\\n'\n"
		                            "cat '%1/frame'\n"
		                            "exec cat > '%1/sent.'\"$2\"\n").arg(dir.path()).toUtf8());
		script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
	}

	/* The speaker's queue, a second of frames at each program's own block
	 * sizes -- a NES's 804 and 805, not 800, were what never started --
	 * given at their own rate, then a tenth faster: playing within three
	 * blocks, never dry, never past the limit and a block. */
	for (const auto &feed : { std::pair<unsigned, int>{ 48000, 800 }, { 48000, 805 }, { 48000, 960 },
	                          { 44100, 735 }, { 44100, 737 }, { 44100, 882 } }) {
		for (const double played_share : { 1.0, 0.9 }) {
			const unsigned rate = feed.first;
			const int      block = feed.second;
			double         queued = 0, most = 0;
			bool           playing = false, dry = false;
			int            started = -1, dropped = 0;

			for (int i = 0; i < 600; i++) {
				if (play_view::takes_sound(playing, qint64(queued), rate))
					queued += block;
				else
					dropped++;
				if (!playing && queued >= rate * play_view::sound_start_ms / 1000) {
					playing = true;
					started = i;
				}
				most = qMax(most, queued);
				if (playing)
					queued -= block * played_share;
				dry = dry || queued < 0;
			}
			check(started >= 0 && started <= 3 && !dry, "the speaker starts on its sound and is kept fed");
			check(most <= rate * play_view::sound_limit_ms / 1000.0 + block && (played_share < 1) == (dropped > 0),
			      "its lag bounded, a block dropped only where it grows");
		}
	}

	/* A desktop's: releases reported. */
	{
		play_view view(hull, QStringLiteral("desk"));
		QString  why;

		check(view.open(&why), "the view starts");
		check(wait_for([&] { return view.frames() == 1; }, 5000), "the frame is read");
		/* Its sound is asked for where Qt finds an output to play it on. */
		wait_for([&] { return !view.hearing() || QFile::exists(dir.filePath("asked.desk")); }, 3000);
		check(view.hearing() == QFile::exists(dir.filePath("asked.desk")),
		      "its sound is asked for where it can be played, and only there");
		std::printf("play_view_test: sound %s here\n", view.hearing() ? "asked" : "not asked, no output");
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
		play_view view(hull, QStringLiteral("tty"));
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
		play_view view(hull, QStringLiteral("qtty"));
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

	/* An Apple II: its own size, and the keyboard typing into it, a key
	 * as an Apple II's code as it is pressed. */
	{
		play_view view(hull, QStringLiteral("a2desk"));
		QString   why;

		view.open(&why);
		check(wait_for([&] { return view.frames() == 1; }, 5000), "an Apple II's frame is read");
		check(view.kind() == play_view::apple2, "the header says it is an Apple II");
		check(view.picture().size() == QSize(560, 384) &&
		      view.picture().pixel(559, 383) == qRgb(0x11, 0x22, 0x33), "at its own size");
		wait_for([&] { return !view.hearing() || QFile::exists(dir.filePath("asked.a2desk")); }, 3000);
		check(view.hearing() == QFile::exists(dir.filePath("asked.a2desk")),
		      "its sound, at its own rate, is asked for where it can be played");
		{
			QKeyEvent a(QEvent::KeyPress, Qt::Key_A, Qt::ShiftModifier, QStringLiteral("A"));
			QApplication::sendEvent(&view, &a);
			QKeyEvent b(QEvent::KeyPress, Qt::Key_B, Qt::NoModifier, QStringLiteral("b"));
			QApplication::sendEvent(&view, &b);
			QKeyEvent c(QEvent::KeyPress, Qt::Key_C, Qt::ControlModifier, QStringLiteral("\x03"));
			QApplication::sendEvent(&view, &c);
		}
		key(&view, QEvent::KeyRelease, Qt::Key_A);
		key(&view, QEvent::KeyPress, Qt::Key_Return);
		key(&view, QEvent::KeyPress, Qt::Key_Left);
		key(&view, QEvent::KeyPress, Qt::Key_Escape);
		key(&view, QEvent::KeyPress, Qt::Key_F1);
		{
			QKeyEvent typed(QEvent::KeyPress, 0, Qt::NoModifier, QStringLiteral("!"));
			QApplication::sendEvent(&view, &typed);
		}
		wait_for([&] { return kept(dir.filePath("sent.a2desk")).size() == 7; }, 3000);
		check(kept(dir.filePath("sent.a2desk")) == QByteArray("Ab\x03\x0d\x08\x1b!", 7),
		      "keys are typed as an Apple II's codes, letting go says nothing, F1 is no key of its");
		check(view.pad() == 0x00, "and no pad is sent");
		/* Its joystick: Alt the Open Apple key, the keypad's arrows the
		 * stick, a byte from $80 for each change; a main arrow stays a
		 * key typed. */
		key(&view, QEvent::KeyPress, Qt::Key_Alt);
		{
			QKeyEvent left(QEvent::KeyPress, Qt::Key_Left, Qt::KeypadModifier);
			QApplication::sendEvent(&view, &left);
			QKeyEvent repeat(QEvent::KeyRelease, Qt::Key_Left, Qt::KeypadModifier, QString(), true);
			QApplication::sendEvent(&view, &repeat);
		}
		check(view.stick() == 0x05, "Alt and the keypad's left hold the button and the stick");
		key(&view, QEvent::KeyRelease, Qt::Key_Alt);
		{
			QKeyEvent left(QEvent::KeyRelease, Qt::Key_Left, Qt::KeypadModifier);
			QApplication::sendEvent(&view, &left);
		}
		check(view.stick() == 0x00, "and let go, they are released");
		wait_for([&] { return kept(dir.filePath("sent.a2desk")).size() == 11; }, 3000);
		check(kept(dir.filePath("sent.a2desk")).mid(7) == QByteArray("\x81\x85\x84\x80", 4),
		      "each change one byte from $80, an autorepeat's release none");
		view.show();
		key(&view, QEvent::KeyPress, Qt::Key_Escape);
		check(view.isVisible(), "a window of its own, Escape is the Apple II's and does not close it");
		key(&view, QEvent::KeyPress, Qt::Key_F12);
		check(!view.isVisible(), "F12 does");
	}

	/* A Mega Drive: its 320 x 240, and its twelve buttons sent as two
	 * halves, a byte under $80 for up, down, left, right, B, C and A and
	 * one from $80 for Start, Z, Y, X and Mode, each only as it changes. */
	{
		play_view view(hull, QStringLiteral("mddesk"));
		QString   why;

		view.open(&why);
		check(wait_for([&] { return view.frames() == 1; }, 5000), "a Mega Drive's frame is read");
		check(view.kind() == play_view::genesis, "the header says it is a Mega Drive");
		check(view.picture().size() == QSize(320, 240), "at 320 x 240");
		key(&view, QEvent::KeyPress, Qt::Key_Z);
		check(view.pad() == 0x40, "Z is A");
		key(&view, QEvent::KeyPress, Qt::Key_Return);
		check(view.pad() == 0xC0, "Enter Start, with A held");
		key(&view, QEvent::KeyPress, Qt::Key_A);
		check(view.pad() == 0x4C0, "A is X");
		key(&view, QEvent::KeyRelease, Qt::Key_Z);
		key(&view, QEvent::KeyRelease, Qt::Key_Return);
		key(&view, QEvent::KeyRelease, Qt::Key_A);
		check(view.pad() == 0x000, "and all let go");
		wait_for([&] { return kept(dir.filePath("sent.mddesk")).size() == 6; }, 3000);
		check(kept(dir.filePath("sent.mddesk")) == QByteArray("\x40\x81\x89\x00\x88\x80", 6),
		      "each change the half it touched: A, Start, X, then each let go");
		view.show();
		key(&view, QEvent::KeyPress, Qt::Key_Escape);
		check(!view.isVisible(), "a window of its own, Escape closes it");
	}

	/* A frame after the first draws the picture's own rectangle alone,
	 * black still around it: 256 x 240 in the middle of 400 x 300. */
	{
		struct : QObject {
			QRegion last;
			bool eventFilter(QObject *, QEvent *event) override
			{
				if (event->type() == QEvent::Paint)
					last = static_cast<QPaintEvent *>(event)->region();
				return false;
			}
		} paints;
		play_view view(hull, QStringLiteral("two"));
		QString   why;

		view.resize(400, 300);
		view.installEventFilter(&paints);
		view.open(&why);
		view.show();
		check(wait_for([&] { return view.frames() == 1; }, 5000), "the first of two frames is read");
		wait_for([] { return false; }, 200);
		check(wait_for([&] { return view.frames() == 2; }, 5000), "and the second");
		wait_for([] { return false; }, 100);
		check(paints.last == QRegion(72, 30, 256, 240), "only the picture is drawn again");
		const QImage whole = view.grab().toImage();
		check(whole.pixelColor(72, 30) == QColor(0x44, 0x55, 0x66)
		      && whole.pixelColor(327, 269) == QColor(0x44, 0x55, 0x66), "the second picture from corner to corner");
		check(whole.pixelColor(71, 30) == QColor(Qt::black) && whole.pixelColor(328, 269) == QColor(Qt::black)
		      && whole.pixelColor(0, 0) == QColor(Qt::black), "and black around it");
	}

	/* Painted at a scale that brings the picture to its own size but for
	 * a rounding, as a terminal's capped picture is, each of its pixels
	 * comes out once: 256 x 240 in 771 x 723 drawn on 258 x 242. */
	{
		QImage checks(256, 240, QImage::Format_RGB888);
		for (int y = 0; y < 240; y++)
			for (int x = 0; x < 256; x++)
				checks.setPixelColor(x, y, (x ^ y) & 1 ? QColor(Qt::white) : QColor(0x20, 0x40, 0x60));
		QImage sent(258, 242, QImage::Format_RGB32);
		sent.fill(Qt::black);
		{
			QPainter painter(&sent);
			painter.scale(258.0 / 771, 242.0 / 723);
			screen_draw(painter, QRect(1, 1, 768, 720), checks);
			painter.fillRect(QRect(768, 720, 3, 3), Qt::red);
		}
		check(sent.copy(0, 0, 256, 240) == checks.convertToFormat(QImage::Format_RGB32),
		      "a capped picture is the machine's, pixel for pixel");
		check(sent.pixelColor(257, 241) == QColor(Qt::red), "and the painter's scale as it was after it");
	}

	/* A header that is not a view's it knows ends the view. */
	{
		play_view view(hull, QStringLiteral("bad"));
		QString   why;

		view.open(&why);
		wait_for([] { return false; }, 500);
		check(view.frames() == 0 && view.kind() == play_view::unknown, "a NES of another size is refused");
	}

	std::printf("play_view_test: %d cases, %d failed\n", cases, failures);
	return failures == 0 ? 0 : 1;
}
