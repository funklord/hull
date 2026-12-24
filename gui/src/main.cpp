/*
 * main.cpp -- hull-gui: hull's machine manager, as a window or, built
 * with qtty, the same window on a terminal (`--tui`, or `hull-tui`).
 *
 * One QWidget codebase for both, which is qtty's premise and the reason
 * hull's TUI is not a second program: the list, the details and the
 * actions are main_window's whichever frontend draws them.
 */

#include <QApplication>
#include <QCommandLineParser>
#include <QDir>
#include <QFileInfo>
#include <QIcon>
#include <QProcess>
#include <QStandardPaths>
#include <QTimer>

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <qtkit/qtkit_start.h>
#include <qtkit/qtkit_theme.h>

#include "askpass.h"
#include "core_link.h"
#include "main_window.h"
#include "play_view.h"

#ifdef HULL_QTTY
#include <qtty/qtty.h>
#endif

#include "version_stamp.h"

/* Whether the terminal frontend was asked for: decided before
 * QApplication exists, since qtty chooses the platform it reads. */
static bool asked_for_tui(int argc, char **argv)
{
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--tui") == 0)
			return true;
		if (strcmp(argv[i], "--gui") == 0)
			return false;
	}
	if (QFileInfo(QString::fromLocal8Bit(argv[0])).fileName().endsWith(QStringLiteral("-tui")))
		return true;
#ifdef HULL_QTTY
	/* No display, on a terminal: the terminal is what there is. */
	return !qEnvironmentVariableIsSet("WAYLAND_DISPLAY") &&
	       !qEnvironmentVariableIsSet("DISPLAY") && isatty(1);
#else
	return false;
#endif
}

/* The hull this window runs: --hull, else the one beside it, as `make`
 * and `make install` put them, else hull on PATH. */
static QString hull_program(const QString &given)
{
	if (!given.isEmpty())
		return given;
	const QString beside = QCoreApplication::applicationDirPath() + QStringLiteral("/hull");

	if (QFileInfo(beside).isExecutable())
		return beside;
	const QString found = QStandardPaths::findExecutable(QStringLiteral("hull"));

	return found.isEmpty() ? QStringLiteral("hull") : found;
}

int main(int argc, char **argv)
{
	if (argc == 2 && strcmp(argv[1], "--version") == 0) {
		printf("hull-gui %s\nCopyright (C) 2026 Nabeel Sowan <nabeel@vibes.se>\n",
		       HULL_VERSION);
		return 0;
	}
	/* HULL_ASKPASS for the runs it starts, called as ssh calls its
	 * SSH_ASKPASS, the prompt its one argument: the window asks, this
	 * prints. `--askpass PROMPT` asks by hand. */
	if (argc >= 2 && strcmp(argv[1], "--askpass") == 0)
		return askpass_main(argc, argv, argc > 2 ? argv[2] : nullptr);
	if (argc == 2 && argv[1][0] != '-' && !qEnvironmentVariableIsEmpty("HULL_GUI_ASK"))
		return askpass_main(argc, argv, argv[1]);
	const bool tui = asked_for_tui(argc, argv);
#ifdef HULL_QTTY
	if (tui)
		Qtty::prepare_environment();
#else
	if (tui) {
		fprintf(stderr, "hull-tui: this build has no terminal frontend: it is compiled in where "
		        "the qtty/ submodule is (`make gui` builds it); the window is hull-gui\n");
		return 2;
	}
#endif
	/* A 3D machine's frames are dmabufs imported by EGL (dmabuf_view.cpp),
	 * which Qt's GL on X is only where asked; Wayland's already is. */
	if (qEnvironmentVariableIsEmpty("QT_XCB_GL_INTEGRATION"))
		qputenv("QT_XCB_GL_INTEGRATION", "xcb_egl");
	QApplication application(argc, argv);
#ifdef HULL_QTTY
	/* And a terminal's habits: Enter on the focused control, Up and Down
	 * between controls, Ctrl+PgUp/PgDn between tabs, Alt+letter to jump.
	 * qtty leaves them off for an application that binds those keys
	 * itself; this one binds none of them. */
	if (tui) {
		Qtty::setup(application);
		Qtty::set_keyboard_conventions(true);
	}
#endif
	QApplication::setApplicationName(QStringLiteral("hull-gui"));
	QApplication::setApplicationVersion(QStringLiteral(HULL_VERSION));
	/* Matched to its desktop entry and icon by a taskbar or compositor;
	 * the icon also compiled in, for a desktop that has none installed. */
	QGuiApplication::setDesktopFileName(QStringLiteral("se.vibes.hull-gui"));
	QApplication::setWindowIcon(QIcon(QStringLiteral(":/se.vibes.hull-gui.svg")));
	/* The desktop's dark or light, followed; HULL_THEME=dark|light
	 * overrides. A terminal has its own colours. */
	if (!tui) {
		qtkit_follow_desktop(application, "HULL_THEME");
	}
	/* Whether qtty draws the window: offscreen alone does not say, as
	 * --picture draws on it too. Read by what a cell cannot show. */
	application.setProperty("hull_tui", tui);
	/* Every mend qtkit has for a whole program, and those it gains with
	 * an update: among them a machine, file or host called "<b>..."
	 * shown as named, not as markup -- labels plain unless they say
	 * otherwise, which the game browser's details do, and tooltips as
	 * written. hull-gui does none of them its own way: no list has a
	 * scroller of its own. */
	qtkit_start(application);

	QCommandLineParser parser;
	parser.setApplicationDescription(
	    QStringLiteral("hull's machine manager: the machines you added and those the core runs, "
	                   "started, stopped, paused and watched from one window."));
	parser.addHelpOption();
	QCommandLineOption hull_option(QStringLiteral("hull"),
	                               QStringLiteral("The hull to run machines with."),
	                               QStringLiteral("path"));
	QCommandLineOption tui_option(QStringLiteral("tui"),
	                              QStringLiteral("Draw on the terminal instead of the desktop."));
	QCommandLineOption gui_option(QStringLiteral("gui"),
	                              QStringLiteral("Draw on the desktop."));
	QCommandLineOption snapshot_option(
	    QStringLiteral("snapshot"),
	    QStringLiteral("With --tui: draw the window once the core and the plans have answered, "
	                   "COLSxROWS cells, as text on stdout, and exit. For tests."),
	    QStringLiteral("size"));
	parser.addOption(hull_option);
	parser.addOption(tui_option);
	parser.addOption(gui_option);
	QCommandLineOption picture_option(
	    QStringLiteral("picture"),
	    QStringLiteral("Draw the window once the core and the plans have answered, as a PNG "
	                   "in FILE, and exit. For tests and pictures of it."),
	    QStringLiteral("file"));
	QCommandLineOption tab_option(
	    QStringLiteral("tab"),
	    QStringLiteral("With --picture or --snapshot: the tab shown, Details by default. For tests."),
	    QStringLiteral("name"));
	parser.addOption(snapshot_option);
	parser.addOption(picture_option);
	parser.addOption(tab_option);
	QCommandLineOption select_option(
	    QStringLiteral("select"),
	    QStringLiteral("With --picture or --snapshot: the machine selected, by its id. For tests."),
	    QStringLiteral("id"));
	parser.addOption(select_option);
	QCommandLineOption host_option(
	    QStringList{ QStringLiteral("H"), QStringLiteral("host") },
	    QStringLiteral("The core of another host, ssh://[USER@]HOST[:PORT][/DIR] or fuzznet://HOST[/DIR], reached over "
	                   "ssh as `hull -H` reaches it; HULL_HOST says the same."),
	    QStringLiteral("url"));
	parser.addOption(host_option);
	QCommandLineOption play_option(
	    QStringLiteral("play"),
	    QStringLiteral("A NES's game or an Apple II, by its id, as the whole window: the "
	                   "keyboard the pad, Escape to close, or the Apple II's own, F12 to close. "
	                   "What `ssh NAME.hull` opens on either."),
	    QStringLiteral("id"));
	parser.addOption(play_option);
	parser.addPositionalArgument(QStringLiteral("file"),
	                             QStringLiteral("A hull.conf to add to the list."),
	                             QStringLiteral("[file...]"));
	parser.process(application);

	/* Another host's core: every request of the window's dialled through
	 * ssh, and every hull it runs given HULL_HOST, so the list, Start,
	 * Stop and Terminal all reach that core. */
	const QString host = parser.isSet(host_option) ? parser.value(host_option)
	                                               : qEnvironmentVariable("HULL_HOST");
	if (!host.isEmpty()) {
		QString why;

		if (!core_request::set_remote(host, &why)) {
			fprintf(stderr, "hull-gui: %s\n", why.toLocal8Bit().constData());
			return 2;
		}
		qputenv("HULL_HOST", host.toUtf8());
		/* One ssh connection for the window's many requests, ssh's
		 * ControlMaster, on a socket of the user's own; %C keeps the
		 * path short enough for a socket address. */
		if (qEnvironmentVariableIsEmpty("HULL_SSH_CONTROL")) {
			QString dir = qEnvironmentVariable("XDG_RUNTIME_DIR");

			/* A socket address holds 107 bytes; ssh's %C is 40 and
			 * it adds 17 while it makes the socket. */
			if (!dir.startsWith(QLatin1Char('/')) || dir.toLocal8Bit().size() + 70 > 107)
				dir = QDir::tempPath();
			qputenv("HULL_SSH_CONTROL", (dir + QStringLiteral("/hull-gui-ssh-%C")).toLocal8Bit());
		}
	}

	if (parser.isSet(play_option)) {
		play_view play(hull_program(parser.value(hull_option)), parser.value(play_option));
		QString  why;

		if (!play.open(&why)) {
			fprintf(stderr, "hull-gui: %s\n", why.toLocal8Bit().constData());
			return 1;
		}
		QObject::connect(&play, &play_view::ended, &application, &QApplication::quit);
		play.setWindowTitle(parser.value(play_option));
		play.setFocus();
		int status;
#ifdef HULL_QTTY
		if (tui)
			status = Qtty::exec(application, play);
		else
#endif
		{
			play.showMaximized();
			status = application.exec();
		}
		/* Ended with nothing shown: said once the screen is the shell's
		 * again, where a blank one that closed said nothing. */
		if (!play.refusal().isEmpty()) {
			fprintf(stderr, "hull-gui: %s cannot be played: %s\n",
			        parser.value(play_option).toLocal8Bit().constData(),
			        play.refusal().trimmed().toLocal8Bit().constData());
			return 1;
		}
		return status;
	}

	main_window window(hull_program(parser.value(hull_option)));
	for (const QString &file : parser.positionalArguments())
		window.add_machine(file, QString());
	if (parser.isSet(select_option))
		window.select_machine(parser.value(select_option));
	if (parser.isSet(tab_option) && !window.show_tab(parser.value(tab_option))) {
		fprintf(stderr, "hull-gui: no tab %s\n", parser.value(tab_option).toLocal8Bit().constData());
		return 2;
	}

	if (parser.isSet(picture_option)) {
		const QString file = parser.value(picture_option);
		const int     settle = parser.isSet(tab_option) ? 2000 : 0;
		QTimer       *wait = new QTimer(&window);
		int           waited = 0;

		/* As --snapshot waits: the plans run, and a list asked after. */
		QObject::connect(wait, &QTimer::timeout, &window, [&window, wait, &waited, file, settle]() {
			bool busy = window.asking_hosts();

			for (QProcess *p : window.findChildren<QProcess *>())
				busy = busy || p->state() != QProcess::NotRunning;
			if (busy && ++waited < 100)
				return;
			wait->stop();
			/* A tab asked for is given two seconds to draw: a screen's
			 * first frame comes from qemu after it is connected. */
			window.refresh([&window, file, settle]() {
				QTimer::singleShot(settle, &window, [&window, file]() {
					QCoreApplication::exit(window.grab().save(file, "PNG") ? 0 : 1);
				});
			});
		});
		window.resize(900, 560);
		window.show();
		wait->start(100);
		return application.exec();
	}
	if (parser.isSet(snapshot_option)) {
#ifdef HULL_QTTY
		const QStringList size = parser.value(snapshot_option).split(QLatin1Char('x'));
		const int         cols = size.value(0).toInt();
		const int         rows = size.value(1).toInt();

		if (!tui || cols < 20 || rows < 5) {
			fprintf(stderr, "hull-gui: --snapshot needs --tui and a size such as 100x30\n");
			return 2;
		}
		/* Once nothing this window started is still running -- its plans --
		 * and the core has answered a list asked after them. */
		QTimer *wait = new QTimer(&window);
		int     waited = 0;

		QObject::connect(wait, &QTimer::timeout, &window, [&window, wait, &waited, cols, rows]() {
			bool busy = window.asking_hosts();

			for (QProcess *p : window.findChildren<QProcess *>())
				busy = busy || p->state() != QProcess::NotRunning;
			if (busy && ++waited < 100)
				return;
			wait->stop();
			window.refresh([&window, cols, rows]() {
				window.resize(Qtty::GridMetrics::cells(cols, rows));
				fputs(Qtty::test::snapshot_of(window, cols, rows).toUtf8().constData(), stdout);
				fflush(stdout);
				QCoreApplication::exit(0);
			});
		});
		wait->start(100);
		window.show();
		return application.exec();
#else
		fprintf(stderr, "hull-gui: --snapshot needs a build with qtty\n");
		return 2;
#endif
	}
#ifdef HULL_QTTY
	if (tui)
		return Qtty::exec(application, window);
#endif
	window.resize(900, 560);
	window.show();
	return application.exec();
}
