/*
 * main_window.cpp -- see main_window.h.
 *
 * What it asks the core it asks in the protocol, through core_link: what
 * runs, stop, kill, pause, stats and logs. A machine is started by `hull
 * run`, the CLI, as the window's child, because planning is the
 * frontend's (section 4.7): the spec read, the capability matrix applied,
 * the secrets resolved as the user. A second planner in the GUI would be a
 * second reading of hull.conf, which is exactly what one codebase is for
 * not having. So the run is that child's, and the machine lives as long
 * as it does, unless its spec says `(on_disconnect keep)`.
 */

#include "main_window.h"
#include "askpass.h"
#include "boards.h"
#include "power_dialog.h"
#include "images_dialog.h"
#include "pools_dialog.h"
#include "parts_dialog.h"
#include "runs_dialog.h"
#include "new_machine_dialog.h"
#include "settings_dialog.h"
#include "snapshots_dialog.h"
#include "screen_window.h"
#include "phone_view.h"
#include "play_view.h"
#include "vnc_view.h"
#include "icons.h"
#include "game_browser.h"
#include "game_info.h"

#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QHBoxLayout>
#include <QLineEdit>
#include <QLocale>
#include <QPushButton>
#include <QVBoxLayout>
#include <QCloseEvent>
#include <QDateTime>
#include <QDesktopServices>
#include <QUrl>
#include <QMimeData>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontDatabase>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPointer>
#include <QProcess>
#include <QRegularExpression>
#include <QScrollBar>
#include <QSplitter>
#include <QStandardPaths>
#include <QStatusBar>
#include <QTabWidget>
#include <QTimer>
#include <QToolBar>
#include <QTreeWidget>

#include <arpa/inet.h>
#include <errno.h>
#include <string.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifdef HULL_QTTY
#include <qtty/qtty.h>
#endif

/* Under qtty there is no window system: a file dialog of icons and a
 * mouse is the wrong question to put on a terminal, so a path is asked. */
/* Whether `file` is a machine's hull.conf in a folder of its own in the
 * machines' home, as New, Import and Clone make. */
static bool in_own_folder(const QString &file)
{
	return !file.isEmpty() && QFileInfo(file).fileName() == QStringLiteral("hull.conf") &&
	       QFileInfo(QFileInfo(file).absolutePath()).absolutePath() == machines_home();
}

/* "core", or "core on HOST" for another host's: the status bar's word for
 * it, which a terminal shows where it has no title bar. */
static QString core_word()
{
	QString host = core_request::remote();

	if (host.isEmpty())
		return QStringLiteral("core");
	host.remove(0, host.indexOf(QStringLiteral("://")) + 3);
	return QStringLiteral("core on ") + host.section(QLatin1Char('/'), 0, 0);
}

/* A machine as it is said: "web", or "web on nas" for another host's. */
static QString machine_word(const QString &id, const QString &host)
{
	return host.isEmpty() ? id : QStringLiteral("%1 on %2").arg(id, host_word(host));
}

static bool on_terminal()
{
	return QGuiApplication::platformName() == QStringLiteral("offscreen");
}

main_window::main_window(const QString &hull_program, QWidget *parent)
    : QMainWindow(parent), hull(hull_program)
{
	setWindowTitle(QStringLiteral("hull"));
	setAcceptDrops(true);
	/* Another host's core: named in the title, and ssh's own questions, a
	 * password or a host key not yet known, asked here in a dialog. */
	if (!core_request::remote().isEmpty()) {
		setWindowTitle(QStringLiteral("hull -- %1").arg(core_request::remote()));
		asker = new askpass_server(this);
		asker->export_environment();
	}

	tree = new QTreeWidget;
	tree->setColumnCount(4);
	tree->setHeaderLabels({ QStringLiteral("Machine"), QStringLiteral("State"),
	                        QStringLiteral("Backend"), tr("Host") });
	tree->setRootIsDecorated(false);
	tree->setUniformRowHeights(true);
	tree->header()->moveSection(3, 2);
	tree->header()->setStretchLastSection(true);
	/* Its three columns whole beside details that do not wrap, which
	 * would otherwise take the width: about 36 characters, cells under
	 * qtty. */
	tree->setMinimumWidth(tree->fontMetrics().horizontalAdvance(QString(36, QLatin1Char('x'))));
	connect(tree, &QTreeWidget::currentItemChanged, this, &main_window::selected_changed);

	details = new QPlainTextEdit;
	details->setReadOnly(true);
	/* Its keys are a column, which a proportional font does not keep. */
	details->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
	details->setLineWrapMode(QPlainTextEdit::NoWrap);
	output = new QPlainTextEdit;
	output->setReadOnly(true);
	output->setMaximumBlockCount(5000);
	usage = new QPlainTextEdit;
	usage->setReadOnly(true);
	usage->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
	tabs = new QTabWidget;
	tabs->addTab(details, QStringLiteral("&Details"));
	tabs->addTab(output, QStringLiteral("&Output"));
	tabs->addTab(usage, QStringLiteral("&Usage"));
	tabs->addTab(build_network(), QStringLiteral("&Network"));
	/* The screen beside the list, as the holder asked of VirtualBox's
	 * layout (project.md section 4.14): shown while this tab is, and only
	 * then connected, so a screen nobody looks at costs qemu nothing;
	 * Detach gives it a window of its own, which F8 opens too. */
	screen_tab = new QWidget;
	{
		auto *layout = new QVBoxLayout(screen_tab);
		auto *row = new QHBoxLayout;
		auto *detach = new QPushButton(QStringLiteral("De&tach"));
		/* Alt+T: &Details, the first tab, holds Alt+D. */

		screen_note = new QLabel;
		screen_note->setWordWrap(true);
		row->addWidget(screen_note, 1);
		row->addWidget(detach);
		layout->addLayout(row);
		layout->setContentsMargins(0, 0, 0, 0);
		connect(detach, &QPushButton::clicked, this, [this]() {
			delete embedded;
			embedded_id.clear();
			tabs->setCurrentIndex(0);
			open_screen();
		});
	}
	if (!on_terminal())
		tabs->addTab(screen_tab, QStringLiteral("Scr&een"));
	connect(tabs, &QTabWidget::currentChanged, this, [this]() {
		ask_ports();
		update_screen_tab();
	});

	QSplitter *split = new QSplitter;
	split->addWidget(tree);
	split->addWidget(tabs);
	split->setStretchFactor(0, 1);
	split->setStretchFactor(1, 2);
	setCentralWidget(split);

	core_state = new QLabel;
	statusBar()->addPermanentWidget(core_state);

	build_actions();

	/* The machines' home's folders join the list, as VirtualBox's own
	 * folder's machines are in its manager. */
	{
		QList<added_machine>       added = load_added();
		const QList<added_machine> found = found_in(machines_home(), added, load_removed());

		/* A (machines ...) file's machines become a row each when its
		 * plan comes (split_rows), not before the window is up. */
		if (!found.isEmpty()) {
			added.append(found);
			save_added(added);
		}
	}
	for (const added_machine &machine : load_added()) {
		row r;

		r.added = machine;
		r.id = machine_id_of(machine, QString());
		rows.append(r);
	}
	for (int i = 0; i < rows.size(); i++)
		plan_of(i);
	rebuild();

	poll = new QTimer(this);
	connect(poll, &QTimer::timeout, this, [this]() {
		refresh();
		refresh_hosts(false);
		ask_stats();
		ask_ports();
	});
	poll->start(2000);
	refresh();
	refresh_hosts(true);
}

main_window::~main_window()
{
	for (row &r : rows)
		if (r.run != nullptr) {
			r.run->disconnect(this);
			r.run->kill();
			r.run->waitForFinished(2000);
		}
	/* Every other process of the window's -- a plan, a segment's counters
	 * read -- told nothing more before it goes: a QProcess killed in its
	 * destructor still says it finished, and its handler would reach
	 * widgets already gone, which quitting while the Network tab read a
	 * segment did. */
	for (QProcess *process : findChildren<QProcess *>(Qt::FindDirectChildrenOnly)) {
		process->disconnect(this);
		if (process->state() != QProcess::NotRunning) {
			process->kill();
			process->waitForFinished(2000);
		}
	}
}

/*
 * The actions carry no mnemonic. Under qtty a menu action's Alt+letter
 * answers with its menu closed and beats a tab's or a button's, so
 * Alt+N opened New where the Network tab was meant; the actions have
 * shortcuts, and the menus' own titles keep theirs.
 *
 * The shortcuts keep off the keys qtty gives text editing on a terminal,
 * Ctrl+A, E, K, U, W and D, and Ctrl+L, its redraw: bound here, they would
 * answer differently by where the focus is, or never. Hence F6 to F9.
 */
void main_window::build_actions()
{
	new_action = new QAction(QStringLiteral("New..."), this);
	new_action->setIcon(themed_icon(QStringLiteral("document-new"), QStringLiteral("new")));
	new_action->setShortcut(QKeySequence(QStringLiteral("Ctrl+N")));
	new_action->setToolTip(QStringLiteral("Write a new machine's hull.conf and add it"));
	connect(new_action, &QAction::triggered, this, [this]() { ask_new(); });
	/* A game in two steps: chosen from the library, then New filled in
	 * for it -- the console, the game, a name from its title. Ctrl+G,
	 * off qtty's editing keys. */
	game_action = new QAction(tr("Play a Game..."), this);
	game_action->setIcon(themed_icon(QStringLiteral("input-gaming"), QStringLiteral("game")));
	game_action->setShortcut(QKeySequence(QStringLiteral("Ctrl+G")));
	game_action->setToolTip(tr("Choose a NES, Mega Drive, 32X, Mega CD or Apple II game, make "
	                           "a machine for it and start it; a game's file dropped on the window "
	                           "does the same"));
	connect(game_action, &QAction::triggered, this, [this]() { ask_game(); });
	add_action = new QAction(QStringLiteral("Add..."), this);
	add_action->setIcon(themed_icon(QStringLiteral("list-add"), QStringLiteral("add")));
	add_action->setShortcut(QKeySequence(QStringLiteral("Ctrl+O")));
	add_action->setToolTip(QStringLiteral("Add a machine's hull.conf to the list"));
	connect(add_action, &QAction::triggered, this, &main_window::ask_add);
	import_action = new QAction(QStringLiteral("Import..."), this);
	import_action->setShortcut(QKeySequence(QStringLiteral("Ctrl+I")));
	import_action->setToolTip(QStringLiteral("Copy a VirtualBox or VMware machine or an "
	                                         "appliance into a folder of its own in ~/hull"));
	connect(import_action, &QAction::triggered, this, &main_window::ask_import);
	export_action = new QAction(QStringLiteral("Export Appliance..."), this);
	export_action->setShortcut(QKeySequence(QStringLiteral("Ctrl+X")));
	export_action->setToolTip(QStringLiteral("The machine as an .ova, which VirtualBox and "
	                                         "VMware import"));
	connect(export_action, &QAction::triggered, this, &main_window::export_appliance);
	edit_action = new QAction(QStringLiteral("Edit hull.conf"), this);
	edit_action->setShortcut(QKeySequence(QStringLiteral("F4")));
	edit_action->setToolTip(QStringLiteral("The machine's file in an editor, planned again after"));
	connect(edit_action, &QAction::triggered, this, &main_window::edit_spec);
	settings_action = new QAction(QStringLiteral("Settings..."), this);
	settings_action->setIcon(themed_icon(QStringLiteral("configure"), QStringLiteral("settings")));
	settings_action->setShortcut(QKeySequence(QStringLiteral("F3")));
	settings_action->setToolTip(QStringLiteral("The machine's hardware in a form, written back "
	                                           "into its hull.conf"));
	connect(settings_action, &QAction::triggered, this, &main_window::edit_settings);
	snapshots_action = new QAction(QStringLiteral("Snapshots..."), this);
	snapshots_action->setShortcut(QKeySequence(QStringLiteral("F2")));
	snapshots_action->setToolTip(tr("A pc machine's disks, or a played console's whole state, "
	                                "kept as they are, to go back to"));
	connect(snapshots_action, &QAction::triggered, this, &main_window::show_snapshots);
	clone_action = new QAction(QStringLiteral("Clone..."), this);
	clone_action->setToolTip(QStringLiteral("Copy a machine in ~/hull, its disks with it, "
	                                        "into a folder of its own"));
	connect(clone_action, &QAction::triggered, this, &main_window::clone_machine);
	remove_action = new QAction(QStringLiteral("Remove..."), this);
	connect(remove_action, &QAction::triggered, this, &main_window::remove_machine);
	start_action = new QAction(QStringLiteral("Start"), this);
	start_action->setIcon(themed_icon(QStringLiteral("media-playback-start"), QStringLiteral("start")));
	start_action->setShortcut(QKeySequence(QStringLiteral("Ctrl+S")));
	connect(start_action, &QAction::triggered, this, &main_window::start);
	stop_action = new QAction(QStringLiteral("Stop"), this);
	stop_action->setIcon(themed_icon(QStringLiteral("media-playback-stop"), QStringLiteral("stop")));
	stop_action->setShortcut(QKeySequence(QStringLiteral("Ctrl+T")));
	stop_action->setToolTip(QStringLiteral("Stop: TERM, then KILL after the machine's grace"));
	connect(stop_action, &QAction::triggered, this, &main_window::stop);
	save_action = new QAction(QStringLiteral("Save State"), this);
	save_action->setShortcut(QKeySequence(QStringLiteral("F11")));
	save_action->setToolTip(QStringLiteral("A running PC's memory and disks kept, then off: its "
	                                       "next start carries on where it was"));
	connect(save_action, &QAction::triggered, this, &main_window::save_state);
	kill_action = new QAction(QStringLiteral("Power Off"), this);
	kill_action->setToolTip(QStringLiteral("KILL the workload at once"));
	connect(kill_action, &QAction::triggered, this, &main_window::kill_machine);
	cut_action = new QAction(QStringLiteral("C&ut Power"), this);
	cut_action->setToolTip(QStringLiteral("The machine ended at once, its guest told nothing, as a power "
	                                      "cut to a flash or a disk: hull stop --power-cut ID"));
	connect(cut_action, &QAction::triggered, this, &main_window::cut_power);
	pause_action = new QAction(QStringLiteral("Pause"), this);
	pause_action->setIcon(themed_icon(QStringLiteral("media-playback-pause"), QStringLiteral("pause")));
	pause_action->setShortcut(QKeySequence(QStringLiteral("Ctrl+P")));
	connect(pause_action, &QAction::triggered, this, [this]() { pause_machine(true); });
	resume_action = new QAction(QStringLiteral("Resume"), this);
	resume_action->setIcon(themed_icon(QStringLiteral("media-playback-start"), QStringLiteral("start")));
	resume_action->setShortcut(QKeySequence(QStringLiteral("Ctrl+R")));
	connect(resume_action, &QAction::triggered, this, [this]() { pause_machine(false); });
	terminal_action = new QAction(QStringLiteral("Terminal"), this);
	terminal_action->setIcon(themed_icon(QStringLiteral("utilities-terminal"), QStringLiteral("terminal")));
	terminal_action->setShortcut(QKeySequence(QStringLiteral("F7")));
	terminal_action->setToolTip(tr("A shell in the machine, hull exec -t ID /bin/sh; a PC's or a board's "
	                               "serial console, Ctrl-] leaving it; a console's game, played on a "
	                               "terminal"));
	connect(terminal_action, &QAction::triggered, this, &main_window::open_terminal);
	screen_action = new QAction(QStringLiteral("Screen"), this);
	screen_action->setIcon(themed_icon(QStringLiteral("video-display"), QStringLiteral("screen")));
	screen_action->setShortcut(QKeySequence(QStringLiteral("F8")));
	screen_action->setToolTip(QStringLiteral("The machine's screen, where (display vnc) gives "
	                                         "one, in a VNC client; a NES's game, played"));
	connect(screen_action, &QAction::triggered, this, &main_window::open_screen);
	commit_action = new QAction(QStringLiteral("Commit to Image..."), this);
	commit_action->setShortcut(QKeySequence(QStringLiteral("F6")));
	commit_action->setToolTip(QStringLiteral("The running machine's tree as it is now, into the "
	                                         "store: hull commit ID REF"));
	connect(commit_action, &QAction::triggered, this, &main_window::commit_machine);
	medium_action = new QAction(QStringLiteral("Change Medium..."), this);
	medium_action->setShortcut(QKeySequence(QStringLiteral("F9")));
	medium_action->setToolTip(QStringLiteral("A running pc machine's floppy or CD swapped, or "
	                                         "taken out: hull media change ID DRIVE [IMAGE]"));
	connect(medium_action, &QAction::triggered, this, &main_window::change_medium);
	/* VirtualBox's Input > Keyboard > Insert Ctrl-Alt-Del and View > Take
	 * Screenshot: the chord is the desktop's own before any window sees
	 * it, and a screen to keep is wanted where no VNC client is open. */
	keys_action = new QAction(QStringLiteral("Insert Ctrl-Alt-Del"), this);
	keys_action->setShortcut(QKeySequence(QStringLiteral("Ctrl+Alt+End")));
	keys_action->setToolTip(QStringLiteral("Ctrl-Alt-Del pressed on a running pc machine's "
	                                       "keyboard: hull key ID ctrl-alt-delete"));
	connect(keys_action, &QAction::triggered, this, &main_window::insert_ctrl_alt_del);
	screenshot_action = new QAction(QStringLiteral("Take Screenshot..."), this);
	screenshot_action->setShortcut(QKeySequence(QStringLiteral("F12")));
	screenshot_action->setToolTip(QStringLiteral("A running pc machine's or phone's screen, a PNG: "
	                                             "hull screenshot ID FILE"));
	connect(screenshot_action, &QAction::triggered, this, &main_window::take_screenshot);
	install_action = new QAction(QStringLiteral("Install App..."), this);
	install_action->setShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+I")));
	install_action->setToolTip(QStringLiteral("An .apk installed on a running phone, its permissions "
	                                          "granted: hull exec ID -- pm install -r -g -S SIZE < FILE"));
	connect(install_action, &QAction::triggered, this, &main_window::install_app);
	parts_action = new QAction(tr("Board Parts..."), this);
	parts_action->setToolTip(tr("The parts on a running board's I2C and SPI buses and 1-Wire lines: a "
	                            "display as it shows, a sensor's measures set to the world it should "
	                            "see, as hull exec ID -- i2c, spi and onewire do"));
	cuts_action = new QAction(tr("Power C&uts..."), this);
	cuts_action->setToolTip(tr("A board's file run once for each operation on its flash, the power cut in "
	                           "it, and what each run booted: hull cuts -f FILE --boots NAME PATTERN"));
	connect(cuts_action, &QAction::triggered, this, [this]() {
		const int i = current();

		if (i < 0 || i >= rows.size() || rows[i].added.file.isEmpty())
			return;
		auto *dialog = new power_dialog(power_dialog::cuts, hull, rows[i].added.file, this);

		dialog->setAttribute(Qt::WA_DeleteOnClose);
		dialog->show();
	});
	fleet_action = new QAction(tr("F&leet..."), this);
	fleet_action->setToolTip(tr("A board's file run once for each unit of a fleet, each its own seed: a "
	                            "life, its supply cycled, and whether it came up: hull fleet -f FILE"));
	connect(fleet_action, &QAction::triggered, this, [this]() {
		const int i = current();

		if (i < 0 || i >= rows.size() || rows[i].added.file.isEmpty())
			return;
		auto *dialog = new power_dialog(power_dialog::fleet, hull, rows[i].added.file, this);

		dialog->setAttribute(Qt::WA_DeleteOnClose);
		dialog->show();
	});
	connect(parts_action, &QAction::triggered, this, [this]() {
		const int i = current();

		if (i < 0 || i >= rows.size() || !rows[i].is_held)
			return;
		auto *dialog = new parts_dialog(hull, rows[i].held.id, this);

		dialog->setAttribute(Qt::WA_DeleteOnClose);
		dialog->show();
	});
	refresh_action = new QAction(QStringLiteral("Refresh"), this);
	refresh_action->setShortcut(QKeySequence(QStringLiteral("F5")));
	connect(refresh_action, &QAction::triggered, this, [this]() {
		for (int i = 0; i < rows.size(); i++)
			if (!rows[i].added.file.isEmpty())
				plan_of(i);
		refresh();
		refresh_hosts(true);
	});
	host_action = new QAction(tr("Open Its Host"), this);
	host_action->setToolTip(tr("Another host's machine: a window on that host's hull, with its images, "
	                           "pools and everything else: hull-gui -H URL"));
	connect(host_action, &QAction::triggered, this, &main_window::open_host);
	QAction *hosts_action = new QAction(tr("Other Hosts..."), this);
	hosts_action->setToolTip(tr("Hosts whose machines are listed beside this one's, over your ssh"));
	connect(hosts_action, &QAction::triggered, this, &main_window::ask_hosts);
	QAction *quit = new QAction(QStringLiteral("Quit"), this);
	quit->setShortcut(QKeySequence(QStringLiteral("Ctrl+Q")));
	connect(quit, &QAction::triggered, this, &QWidget::close);

	QMenu *machine = menuBar()->addMenu(QStringLiteral("&Machine"));
	machine->addAction(new_action);
	machine->addAction(game_action);
	machine->addAction(add_action);
	machine->addAction(import_action);
	machine->addAction(export_action);
	machine->addAction(settings_action);
	machine->addAction(edit_action);
	machine->addAction(snapshots_action);
	machine->addAction(clone_action);
	machine->addAction(remove_action);
	machine->addSeparator();
	machine->addAction(start_action);
	machine->addAction(stop_action);
	machine->addAction(save_action);
	machine->addAction(kill_action);
	machine->addAction(cut_action);
	machine->addAction(pause_action);
	machine->addAction(resume_action);
	machine->addAction(terminal_action);
	machine->addAction(screen_action);
	machine->addAction(commit_action);
	machine->addAction(medium_action);
	machine->addAction(keys_action);
	machine->addAction(screenshot_action);
	machine->addAction(install_action);
	machine->addAction(parts_action);
	machine->addAction(cuts_action);
	machine->addAction(fleet_action);
	machine->addSeparator();
	machine->addAction(hosts_action);
	machine->addAction(host_action);
	machine->addAction(refresh_action);
	machine->addSeparator();
	machine->addAction(quit);

	/* The list's own menu and its double-click, as VirtualBox's: the
	 * selected machine's actions on a right click; a stopped machine
	 * started, a running one's screen shown, by a double click or Enter. */
	QMenu *context = new QMenu(this);

	context->addAction(start_action);
	context->addAction(stop_action);
	context->addAction(save_action);
	context->addAction(kill_action);
	context->addAction(pause_action);
	context->addAction(resume_action);
	context->addSeparator();
	context->addAction(terminal_action);
	context->addAction(screen_action);
	context->addSeparator();
	context->addAction(settings_action);
	context->addAction(edit_action);
	context->addAction(snapshots_action);
	context->addAction(clone_action);
	context->addAction(remove_action);
	context->addSeparator();
	context->addAction(host_action);
	context->addAction(refresh_action);
	tree->setContextMenuPolicy(Qt::CustomContextMenu);
	connect(tree, &QWidget::customContextMenuRequested, this, [this, context](const QPoint &at) {
		/* A click's row; a key's (Menu, Shift+F10) comes at the list's
		 * centre, often below its last row, so the selected row's. */
		QTreeWidgetItem *item = tree->itemAt(at);
		QPoint           where = at;

		if (item == nullptr && tree->currentItem() != nullptr) {
			item = tree->currentItem();
			where = tree->visualItemRect(item).center();
		}
		if (item != nullptr)
			context->popup(tree->viewport()->mapToGlobal(where));
	});
	connect(tree, &QTreeWidget::itemActivated, this, [this]() {
		if (start_action->isEnabled())
			start_action->trigger();
		else if (screen_action->isEnabled())
			screen_action->trigger();
		else if (host_action->isEnabled())
			host_action->trigger();
	});

	QMenu   *store = menuBar()->addMenu(QStringLiteral("&Store"));
	QAction *images = store->addAction(QStringLiteral("Images..."));

	images->setToolTip(QStringLiteral("The store's images: pull, remove, a machine from one"));
	connect(images, &QAction::triggered, this, &main_window::show_images);

	QMenu   *pool_menu = menuBar()->addMenu(QStringLiteral("&Pools"));
	QAction *pools = pool_menu->addAction(QStringLiteral("Pools and Leases..."));

	pools->setToolTip(QStringLiteral("The core's pools and leases: reserve, release"));
	connect(pools, &QAction::triggered, this, [this]() {
		pools_dialog dialog(hull, this);

		dialog.resize(760, 480);
		dialog.exec();
	});
	/* A window beside this one, left open to watch. No letter of its own:
	 * on a terminal an entry's is taken with its menu closed, and Alt+R is
	 * the Network tab's. */
	QAction *runs = pool_menu->addAction(tr("Runs..."));
	runs->setToolTip(tr("What runs, whose it is, and how the last runs ended: hull runs"));
	connect(runs, &QAction::triggered, this, [this]() {
		auto *dialog = new runs_dialog(hull, this);

		dialog->setAttribute(Qt::WA_DeleteOnClose);
		dialog->show();
	});

	QMenu   *help = menuBar()->addMenu(QStringLiteral("&Help"));
	QAction *guide = help->addAction(QStringLiteral("&Guide (README)"));
	QAction *about = help->addAction(QStringLiteral("About hull-gui..."));

	/* hull's README, the one guide there is: the package's copy, else a
	 * build tree's beside the program; on a desktop opened by its viewer,
	 * under qtty named. */
	connect(guide, &QAction::triggered, this, [this]() {
		const QString here = QCoreApplication::applicationDirPath();

		for (const QString &path : { QStringLiteral("/usr/share/doc/hull/README.md"),
		                             here + QStringLiteral("/../share/doc/hull/README.md"),
		                             here + QStringLiteral("/../../README.md") }) {
			if (!QFileInfo(path).isFile())
				continue;
			const QString found = QFileInfo(path).canonicalFilePath();

			if (on_terminal() || !QDesktopServices::openUrl(QUrl::fromLocalFile(found)))
				say(QStringLiteral("the guide: %1").arg(found));
			return;
		}
		say(QStringLiteral("no README found: /usr/share/doc/hull/README.md comes with the "
		                   "hull package"));
	});

	connect(about, &QAction::triggered, this, [this]() {
		/* Rich text: the address escaped, or it is read as a tag and
		 * dropped (project-attribution). */
		QMessageBox::about(this, QStringLiteral("About hull-gui"),
		                   QStringLiteral("<p><b>hull-gui %1</b></p><p>hull's machine manager: "
		                                  "containers, virtual machines and emulated systems "
		                                  "from one spec, started and watched from one window."
		                                  "</p><p>%2</p>")
		                       .arg(QApplication::applicationVersion(),
		                            QStringLiteral("Copyright (C) 2026 Nabeel Sowan "
		                                           "<nabeel@vibes.se>").toHtmlEscaped()));
	});

	QToolBar *bar = addToolBar(QStringLiteral("Machine"));
	bar->setObjectName(QStringLiteral("machine"));
	/* One row, each action its icon with its word beside it, Settings
	 * beside New and Add: under it, as VirtualBox's manager has it, the
	 * bar was twice as tall as the desktop's own (the holder, 2026-12-17). */
	bar->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
	bar->setIconSize(QSize(22, 22));
	bar->setMovable(false);
	bar->addAction(new_action);
	bar->addAction(game_action);
	bar->addAction(add_action);
	bar->addAction(settings_action);
	bar->addSeparator();
	bar->addAction(start_action);
	bar->addAction(stop_action);
	bar->addAction(pause_action);
	bar->addAction(resume_action);
	bar->addAction(terminal_action);
	bar->addAction(screen_action);
	update_actions();
}

void main_window::say(const QString &text)
{
	statusBar()->showMessage(text, 8000);
}

int main_window::current() const
{
	QTreeWidgetItem *item = tree->currentItem();

	return item != nullptr ? item->data(0, Qt::UserRole).toInt() : -1;
}

/* The tree again from `rows`, the selection kept by what it names. */
/* The machine an item shows, kept on it: rows may be replaced before a
 * rebuild -- the core's list answered, a plan merged -- so an index into
 * them names whichever machine is there now, and the selection jumped
 * to another (measured 2026-12-01: --select scr-k showed scr-v). */
enum { role_file = Qt::UserRole + 1, role_name, role_id, role_host };

void main_window::rebuild()
{
	QTreeWidgetItem *was = tree->currentItem();
	const QString    keep_file = was != nullptr ? was->data(0, role_file).toString() : QString();
	const QString    keep_name = was != nullptr ? was->data(0, role_name).toString() : QString();
	const QString    keep_id = was != nullptr ? was->data(0, role_id).toString() : QString();
	const QString    keep_host = was != nullptr ? was->data(0, role_host).toString() : QString();
	QTreeWidgetItem *select = nullptr;

	tree->blockSignals(true);
	tree->clear();
	for (int i = 0; i < rows.size(); i++) {
		const row &r = rows[i];
		QString    state = r.is_held ? r.held.state :
		                   !r.host.isEmpty() ? tr("no answer") :
		                   r.saved ? QStringLiteral("saved") : QStringLiteral("stopped");
		QString    backend;

		if (r.is_held)
			backend = r.held.engine + QStringLiteral(" (") + r.held.machine_class +
			          QStringLiteral(")");
		else if (r.run != nullptr)
			state = QStringLiteral("starting");
		if (r.is_held && r.held.root)
			state += QStringLiteral(" ROOT");
		if (backend.isEmpty()) {
			static const QRegularExpression on(QStringLiteral(" on (\\S+) \\((\\S+)\\): (ok|rejected, .*)$"),
			                                   QRegularExpression::MultilineOption);
			const QRegularExpressionMatch match = on.match(r.explain);

			if (match.hasMatch())
				backend = match.captured(1) + QStringLiteral(" (") + match.captured(2) +
				          QStringLiteral(")");
		}
		QTreeWidgetItem *item = new QTreeWidgetItem(
		    { r.id.isEmpty() ? QFileInfo(r.added.file).fileName() : r.id, state, backend,
		      host_word(r.host) });
		item->setData(0, Qt::UserRole, i);
		item->setData(0, role_file, r.added.file);
		item->setData(0, role_name, r.added.name);
		item->setData(0, role_id, r.id);
		item->setData(0, role_host, r.host);
		/* Its kind by its class, its state as a dot, as VirtualBox's list
		 * marks each machine running, paused or off. On a desktop: a
		 * terminal's cell is worth more than a picture. */
		if (!qApp->property("hull_tui").toBool()) {
			/* An emulated board is the pc class's, known by its machine. */
			const bool    emulated_board = is_board(spec_value(r.resolved, { QStringLiteral("tuning"), QStringLiteral("pc"),
			                                                                QStringLiteral("machine") }));
			const QString kind = backend.endsWith(QStringLiteral("(ns)"))     ? QStringLiteral("container") :
			                     backend.endsWith(QStringLiteral("(hw)")) || emulated_board ? QStringLiteral("board") :
			                     backend.endsWith(QStringLiteral("(mobile)")) ? QStringLiteral("phone") :
			                                                                    QStringLiteral("computer");

			item->setIcon(0, themed_icon(kind == QStringLiteral("container") ? QStringLiteral("package-x-generic") :
			                             kind == QStringLiteral("board") ? QStringLiteral("cpu") :
			                             kind == QStringLiteral("phone") ? QStringLiteral("phone") :
			                             QStringLiteral("computer"),
			                             kind));
			item->setIcon(1, state_icon(state));
		}
		item->setToolTip(0, r.added.file.isEmpty() ? machine_word(QStringLiteral("held by the core"), r.host)
		                                          : r.added.file);
		tree->addTopLevelItem(item);
		/* By its file and name; one the core alone held, by its id -- a
		 * row of the core's own first, else the added one it merged into. */
		if ((!keep_file.isEmpty() && r.added.file == keep_file && r.added.name == keep_name) ||
		    (keep_file.isEmpty() && !keep_id.isEmpty() && r.id == keep_id && r.host == keep_host &&
		     (select == nullptr || r.added.file.isEmpty())))
			select = item;
		if (!wanted.isEmpty() && r.id == wanted) {
			select = item;
			wanted.clear();
		}
	}
	/* Where other hosts are listed, which one is beside the state, and
	 * the list wide enough to show it. */
	tree->setColumnHidden(3, hosts.isEmpty());
	tree->setMinimumWidth(tree->fontMetrics().horizontalAdvance(
	    QString(hosts.isEmpty() || on_terminal() ? 36 : 46, QLatin1Char('x'))));
	for (int c : { 0, 1, 3 })
		if (!tree->isColumnHidden(c))
			tree->resizeColumnToContents(c);
	if (select == nullptr && tree->topLevelItemCount() > 0)
		select = tree->topLevelItem(0);
	tree->setCurrentItem(select);
	tree->blockSignals(false);
	if (was == nullptr || select == nullptr || select->data(0, role_file) != keep_file ||
	    select->data(0, role_name) != keep_name || select->data(0, role_id) != keep_id ||
	    select->data(0, role_host) != keep_host)
		selected_changed();
	else {
		update_actions();
		show_details();
		update_screen_tab();
	}
}

void main_window::refresh(std::function<void()> after)
{
	if (listing) {
		if (after)
			QTimer::singleShot(200, this, [this, after]() { refresh(after); });
		return;
	}
	listing = true;
	core_request *request = core_request::send(this, "(4:list", QString(), QByteArray(), 5000);

	connect(request, &core_request::machines, this, [this](const QList<machine_row> &held) {
		QList<row> next;

		for (row r : rows) {
			if (r.added.file.isEmpty())
				continue;  /* the core's own rows come back from its answer */
			r.is_held = false;
			for (const machine_row &m : held)
				if (m.id == r.id) {
					r.held = m;
					r.is_held = true;
				}
			next.append(r);
		}
		for (const machine_row &m : held) {
			bool known = false;

			for (const row &r : next)
				known = known || (r.is_held && r.held.id == m.id);
			if (!known) {
				row r;

				r.id = m.id;
				r.held = m;
				r.is_held = true;
				next.append(r);
			}
		}
		for (const row &r : rows)
			if (!r.host.isEmpty())
				next.append(r);
		rows = next;
		core_says = QStringLiteral("%1: %2 machine%3")
		                .arg(core_word())
		                .arg(held.size())
		                .arg(held.size() == 1 ? QString() : QStringLiteral("s"));
		show_core_state();
		rebuild();
	});
	connect(request, &core_request::finished, this,
	        [this, after](core_request::outcome how, const QString &reason) {
		        listing = false;
		        if (how == core_request::no_core) {
			        bool changed = false;

			        for (int i = rows.size() - 1; i >= 0; i--) {
				        if (!rows[i].host.isEmpty())
					        continue;
				        changed = changed || rows[i].is_held;
				        rows[i].is_held = false;
				        if (rows[i].added.file.isEmpty())
					        rows.removeAt(i);
			        }
			        core_says = core_word() + QStringLiteral(": not running");
			        show_core_state();
			        if (changed)
				        rebuild();
		        } else if (how != core_request::done) {
			        core_says = core_word() + QStringLiteral(": ") + reason;
			        show_core_state();
		        }
		        if (after)
			        after();
	        });
}

bool main_window::asking_hosts() const
{
	for (const QString &host : other_hosts())
		if (!hosts.value(host).answered && hosts.value(host).silent.isEmpty())
			return true;
	return false;
}

/* The window's own core, then each other host: how many machines, or
 * that it did not answer, the reason in the tooltip. */
void main_window::show_core_state()
{
	QStringList words { core_says };
	QStringList whys;

	for (const QString &host : other_hosts()) {
		const host_state state = hosts.value(host);

		if (!state.silent.isEmpty()) {
			words << tr("%1: no answer").arg(host_word(host));
			whys << QStringLiteral("%1: %2").arg(host_word(host), state.silent);
		} else if (state.answered) {
			words << QStringLiteral("%1: %2").arg(host_word(host)).arg(state.machines);
		} else {
			words << tr("%1: asked").arg(host_word(host));
		}
	}
	core_state->setText(words.join(QStringLiteral("; ")));
	core_state->setToolTip(whys.join(QLatin1Char('\n')));
}

/* Each other host's core asked what it holds, but one still answering the
 * last time, and one that did not answer half a minute later or on
 * Refresh (`again`): a host that is off holds up no other. Its machines
 * stay listed while it is silent, with nothing to press. */
void main_window::refresh_hosts(bool again)
{
	const QStringList wanted_hosts = other_hosts();
	bool              gone = false;

	for (const QString &host : hosts.keys()) {
		if (wanted_hosts.contains(host))
			continue;
		if (core_request *request = hosts.take(host).asking) {
			request->disconnect(this);
			request->deleteLater();
		}
		for (int i = rows.size() - 1; i >= 0; i--)
			if (rows[i].host == host)
				rows.removeAt(i);
		gone = true;
	}
	if (gone) {
		rebuild();
		show_core_state();
	}
	for (const QString &host : wanted_hosts) {
		const bool  first = !hosts.contains(host);
		host_state &state = hosts[host];

		if (state.asking != nullptr || (!again && QDateTime::currentMSecsSinceEpoch() < state.again))
			continue;
		core_request *request = core_request::send(this, "(4:list", QString(), QByteArray(), 15000, host);

		state.asking = request;
		if (first)
			show_core_state();
		connect(request, &core_request::machines, this, [this, host](const QList<machine_row> &held) {
			for (int i = rows.size() - 1; i >= 0; i--)
				if (rows[i].host == host)
					rows.removeAt(i);
			for (const machine_row &m : held) {
				row r;

				r.host = host;
				r.id = m.id;
				r.held = m;
				r.is_held = true;
				rows.append(r);
			}
			hosts[host].answered = true;
			hosts[host].machines = int(held.size());
			rebuild();
		});
		connect(request, &core_request::finished, this,
		        [this, host](core_request::outcome how, const QString &reason) {
			        host_state &asked = hosts[host];

			        asked.asking = nullptr;
			        asked.silent = how == core_request::done ? QString() : reason;
			        asked.again = how == core_request::done ? 0 : QDateTime::currentMSecsSinceEpoch() + 30000;
			        if (how != core_request::done) {
				        for (row &r : rows)
					        if (r.host == host)
						        r.is_held = false;
				        rebuild();
			        }
			        show_core_state();
		        });
	}
}

void main_window::ask_hosts()
{
	QStringList words;
	bool        ok = false;

	for (const QString &host : other_hosts())
		words << host_word(host);
	const QString typed = QInputDialog::getText(
	    this, tr("Other Hosts"),
	    tr("Hosts whose machines are listed here too, as ssh names them, with a space between.\n"
	       "Each needs hull, and a key ssh uses without asking:"),
	    QLineEdit::Normal, words.join(QLatin1Char(' ')), &ok);

	if (!ok)
		return;
	save_other_hosts(typed);
	refresh_hosts(true);
	rebuild();
	show_core_state();
}

/* A window of its own on the selected machine's host, for what this one
 * does not do from afar: screens, images, pools, a start. */
void main_window::open_host()
{
	const int i = current();

	if (i < 0 || i >= rows.size() || rows[i].host.isEmpty())
		return;
	if (QProcess::startDetached(QCoreApplication::applicationFilePath(),
	                            { QStringLiteral("--hull"), hull, QStringLiteral("-H"), rows[i].host,
	                              QStringLiteral("--select"), rows[i].id }))
		say(tr("a window on %1").arg(host_word(rows[i].host)));
}

/*
 * The tokens a refused plan says would honour its refusals, "(--accept
 * TOKEN honours it)", each once. Root mode's are left out: the window
 * never makes root a click away (section 7), and its grant needs the host
 * owner's listing anyway, which the CLI's refusal explains.
 */
static QStringList tokens_wanted(const QString &explain)
{
	static const QRegularExpression honours(QStringLiteral("\\(--accept (\\S+) honours it\\)"));
	QStringList                     tokens;
	QRegularExpressionMatchIterator it = honours.globalMatch(explain);

	while (it.hasNext()) {
		const QString token = it.next().captured(1);

		if (!token.startsWith(QStringLiteral("root:")) && !tokens.contains(token))
			tokens << token;
	}
	return tokens;
}

/* `--accept TOKEN` for each of `accepted`. */
static QStringList accept_arguments(const QStringList &accepted)
{
	QStringList arguments;

	for (const QString &token : accepted)
		arguments << QStringLiteral("--accept") << token;
	return arguments;
}

/* `hull plan --explain --resolved` for an added machine: its backend, its
 * hostname and so its id, and what the matrix says of each field. plan
 * takes no machine's name, so a file of (machines ...) is planned whole
 * and a named row keeps its own lines: "...: NAME on ..." of the explain,
 * and the resolved form whose hostname is the name, which the plan writes
 * in for each machine of such a file. */
static QStringList planned_names(const QString &said);

void main_window::plan_of(int index)
{
	QProcess     *plan = new QProcess(this);
	const QString file = rows[index].added.file;
	const QString name = rows[index].added.name;
	QStringList   arguments = { QStringLiteral("plan"), QStringLiteral("-f"), file,
		                        QStringLiteral("--explain"), QStringLiteral("--resolved") };

	/* A file deleted outside the window, as VirtualBox's inaccessible
	 * machine: said so, with the way off the list, not as a planner that
	 * could not start in a folder that is gone. */
	if (!QFileInfo::exists(file)) {
		delete plan;
		rows[index].resolved.clear();
		rows[index].explain = QStringLiteral("Its file is gone, deleted or moved.\n"
		                                     "Remove takes it off the list; Add lists it where it is now.");
		return;
	}
	arguments << accept_arguments(rows[index].accepted);
	plan->setProcessChannelMode(QProcess::MergedChannels);
	plan->setStandardInputFile(QProcess::nullDevice());
	plan->setWorkingDirectory(QFileInfo(file).absolutePath());
	connect(plan, &QProcess::finished, this, [this, plan, file, name](int code) {
		const QString said = QString::fromUtf8(plan->readAll());

		plan->deleteLater();
		for (row &r : rows)
			if (r.added.file == file && r.added.name == name) {
				QString resolved;
				QString own;

				for (const QString &line : said.split(QLatin1Char('\n'))) {
					if (line.startsWith(QStringLiteral("(machine "))) {
						if (resolved.isEmpty() &&
						    (name.isEmpty() || hostname_in(line) == name))
							resolved = line;
					} else if (name.isEmpty() ||
					           line.contains(QStringLiteral(": ") + name + QStringLiteral(" on "))) {
						own += line + QLatin1Char('\n');
					}
				}
				r.resolved = resolved;
				r.explain = code == 0 ? own : own + QStringLiteral("\n(refused: hull plan "
				                                                    "exited %1)\n")
				                                        .arg(code);
				r.id = machine_id_of(r.added, hostname_in(resolved));
				if (name.isEmpty() && (is_pc(r) || is_played(r)))
					saved_of(file);
			}
		/* A file of several machines on one row: a row each, now. */
		if (name.isEmpty() && planned_names(said).size() >= 2)
			split_rows(file, planned_names(said));
		rebuild();
	});
	connect(plan, &QProcess::errorOccurred, this, [this, plan, file](QProcess::ProcessError) {
		for (row &r : rows)
			if (r.added.file == file)
				r.explain = QStringLiteral("could not run %1: %2").arg(hull, plan->errorString());
		plan->deleteLater();
		rebuild();
	});
	plan->start(hull, arguments);
}

/* Whether a row's machine is of the pc class, as its plan says on each of
 * its lines, "machine on ENGINE (pc): ...", whichever engine runs it:
 * qemu-pc, 86box or virtualbox-pc, which (backend virtualbox) names. */
bool main_window::is_pc(const row &r)
{
	return r.explain.contains(QStringLiteral(" (pc): "));
}

/* Whether a row's machine is a played one whose state `hull snapshot`
 * keeps: an NES or a Mega Drive, "machine on nes (console): ...", or an
 * Apple II, "machine on apple2 (micro): ...". */
bool main_window::is_played(const row &r)
{
	return r.explain.contains(QStringLiteral("machine on nes (console): ")) ||
	       r.explain.contains(QStringLiteral("machine on genesis (console): ")) ||
	       r.explain.contains(QStringLiteral("machine on apple2 (micro): "));
}

/* Whether a pc machine's file names a disk holding a saved state, as
 * VirtualBox lists a machine Saved: `hull snapshot ls`'s hull-saved,
 * which its next Start resumes. */
void main_window::saved_of(const QString &file)
{
	QProcess *listing = new QProcess(this);

	listing->setStandardInputFile(QProcess::nullDevice());
	connect(listing, &QProcess::finished, this, [this, listing, file](int code) {
		const bool saved = code == 0 &&
		                   QString::fromUtf8(listing->readAllStandardOutput())
		                       .split(QLatin1Char('\n'))
		                       .indexOf(QRegularExpression(QStringLiteral("^hull-saved\t.*"))) >= 0;

		listing->deleteLater();
		for (row &r : rows)
			if (r.added.file == file && r.added.name.isEmpty() && r.saved != saved) {
				r.saved = saved;
				rebuild();
			}
	});
	connect(listing, &QProcess::errorOccurred, listing, &QObject::deleteLater);
	listing->start(hull, { QStringLiteral("snapshot"), QStringLiteral("ls"), file });
}

void main_window::selected_changed()
{
	last_cpu = -1;
	update_actions();
	show_details();
	show_output();
	usage->clear();
	ask_stats();
	ports->clear();
	ask_ports();
	update_screen_tab();
}

bool main_window::show_tab(const QString &name)
{
	for (int t = 0; t < tabs->count(); t++)
		if (tabs->tabText(t).remove(QLatin1Char('&')).compare(name, Qt::CaseInsensitive) == 0) {
			tabs->setCurrentIndex(t);
			return true;
		}
	return false;
}

/* The Screen tab follows the selection while it is the tab shown; any
 * other time it holds no screen, its listener dropped with it. */
static bool answers(const QString &address, quint16 port);

void main_window::update_screen_tab()
{
	const int     i = current();
	const bool    showing = tabs->currentWidget() == screen_tab;
	/* Live, not merely listed: an exited machine the core still lists
	 * has no screen, and a view kept for it -- a phone's frame mapped
	 * from its last run, a VNC link the server closed -- was kept on
	 * through the next Start of the same id, the new run never shown. */
	/* A NES has no address, having no network: its game is reached by
	 * its id. */
	/* A NES, a Mega Drive or an Apple II: played by its view, whatever
	 * its address. */
	const bool    far = i >= 0 && i < rows.size() && !rows[i].host.isEmpty();
	const bool    nes = i >= 0 && i < rows.size() && rows[i].is_held &&
	                    (rows[i].held.engine == QStringLiteral("nes") ||
	                     rows[i].held.engine == QStringLiteral("genesis") ||
	                     rows[i].held.engine == QStringLiteral("apple2"));
	const bool    running = i >= 0 && i < rows.size() && rows[i].is_held && !far &&
	                        state_live(rows[i].held.state) &&
	                        (nes || !rows[i].held.address.isEmpty());
	const QString id = running ? rows[i].id : QString();

	if (embedded != nullptr && (!showing || id != embedded_id)) {
		delete embedded;
		embedded_id.clear();
	}
	if (!showing || embedded != nullptr)
		return;
	if (!running) {
		screen_note->setText(far ? tr("On %1: Machine, then Open Its Host, is a window there.").arg(host_word(rows[i].host))
		                         : QStringLiteral("The machine is not running."));
		return;
	}
	/* A NES's game or an Apple II, by `hull exec ID -- view`: the
	 * keyboard its pad, or its own. */
	if (nes) {
		auto   *view = new play_view(hull, id, screen_tab);
		QString why;

		if (!view->open(&why)) {
			delete view;
			screen_note->setText(QStringLiteral("%1 cannot be shown: %2").arg(id, why));
			return;
		}
		embedded = view;
		embedded_id = id;
		screen_note->setText(QStringLiteral("%1 -- %2").arg(id, play_view::keys_note(rows[i].held.engine)));
		static_cast<QVBoxLayout *>(screen_tab->layout())->addWidget(view, 1);
		view->show();
		view->setFocus();
		return;
	}
	const QString runtime = QString::fromLocal8Bit(qgetenv("XDG_RUNTIME_DIR"));
	const QString local = runtime + QStringLiteral("/hull/display/") + rows[i].held.address;
	const QString phone = runtime + QStringLiteral("/hull/phone/") + rows[i].held.address;

	/* A phone's screen: its frame in shared memory, touched by input. */
	/* The link is made as the phone starts, before its frame is there. */
	const bool real = rows[i].held.engine == QStringLiteral("android-device");

	if (real || (!runtime.isEmpty() && (QFileInfo(phone).isSymLink() || QFileInfo::exists(phone)))) {
		auto   *view = new phone_view(hull, id, real ? QString() : phone, screen_tab);
		QString why;

		if (!view->open(&why)) {
			delete view;
			screen_note->setText(QStringLiteral("%1's screen cannot be shown: %2").arg(id, why));
			return;
		}
		embedded = view;
		embedded_id = id;
		screen_note->setText(QStringLiteral("%1 -- a click is a tap, a drag a swipe").arg(id));
		static_cast<QVBoxLayout *>(screen_tab->layout())->addWidget(view, 1);
		view->show();
		return;
	}
	/* A screen by VNC alone -- (display vnc) on an engine with no local
	 * display, a Cuttlefish phone's -- drawn here as a client of it. */
	if ((runtime.isEmpty() || !QFileInfo::exists(local)) && answers(rows[i].held.address, 5900)) {
		auto   *view = new vnc_view(rows[i].held.address, 5900, screen_tab);
		QString why;

		if (!view->open(&why)) {
			delete view;
			screen_note->setText(QStringLiteral("%1's screen cannot be shown: %2").arg(id, why));
			return;
		}
		embedded = view;
		embedded_id = id;
		if (rows[i].held.machine_class == QStringLiteral("mobile")) {
			view->set_touch(new phone_input(hull, id, view));
			screen_note->setText(QStringLiteral("%1 -- by VNC at %2:5900; a click is a tap, a drag a "
			                                    "swipe").arg(id, rows[i].held.address));
		} else
			screen_note->setText(QStringLiteral("%1 -- by VNC at %2:5900; a click gives it the keyboard")
			                         .arg(id, rows[i].held.address));
		static_cast<QVBoxLayout *>(screen_tab->layout())->addWidget(view, 1);
		view->show();
		return;
	}
	if (runtime.isEmpty() || !QFileInfo::exists(local)) {
		screen_note->setText(QStringLiteral("%1 has no screen shown here: (display local) or "
		                                    "(display window) gives one; (display vnc) is a VNC "
		                                    "client's, F8").arg(id));
		return;
	}
	auto   *screen = new screen_window(id, local, screen_tab);
	QString why;

	if (!screen->open(&why)) {
		delete screen;
		screen_note->setText(QStringLiteral("%1's screen cannot be shown: %2").arg(id, why));
		return;
	}
	embedded = screen;
	embedded_id = id;
	screen_note->setText(QStringLiteral("%1 -- a click captures the keyboard, Right Ctrl "
	                                    "gives it back").arg(id));
	static_cast<QVBoxLayout *>(screen_tab->layout())->addWidget(screen, 1);
	screen->show();
}

void main_window::update_actions()
{
	const int  i = current();
	const bool any = i >= 0 && i < rows.size();
	const QString state = any && rows[i].is_held ? rows[i].held.state : QString();
	/* Held and not yet ended, whatever the engine is doing with it:
	 * booting (created), running, paused or stopping -- each one a user
	 * may need to stop or power off, a guest stuck booting or ignoring
	 * its shutdown above all. An exited or stopped machine stays listed
	 * until its run's frontend has gone, and there is nothing to stop. */
	const bool held = state_live(state);
	/* What reads or writes files of this side, or a screen, is for this
	 * window's own core. */
	const bool far = any && !rows[i].host.isEmpty();

	host_action->setEnabled(far && !on_terminal());
	remove_action->setEnabled(any && !rows[i].added.file.isEmpty());
	clone_action->setEnabled(any && in_own_folder(rows[i].added.file) &&
	                         rows[i].added.name.isEmpty() && !held && rows[i].run == nullptr);
	edit_action->setEnabled(any && !rows[i].added.file.isEmpty());
	/* A pc machine's disks, stopped, or running with its memory, as
	 * VirtualBox takes either; the CLI says why where its disks keep
	 * none. A paused one cannot answer. */
	snapshots_action->setEnabled(any && !rows[i].added.file.isEmpty() && rows[i].added.name.isEmpty() &&
	                             (is_pc(rows[i]) || is_played(rows[i])) &&
	                             state != QStringLiteral("paused"));
	/* A stopped machine's disks: a running one's are being written. */
	export_action->setEnabled(any && !rows[i].added.file.isEmpty() && !held &&
	                          rows[i].run == nullptr);
	/* A running machine keeps the hardware it started with: changed
	 * after it stops, as VirtualBox greys its own out. */
	/* Nor a saved one, as VirtualBox greys its settings: its state
	 * resumes only into the hardware it was saved from. Discarding it,
	 * Snapshots' Delete of hull-saved, gives them back. */
	settings_action->setEnabled(any && !rows[i].added.file.isEmpty() && rows[i].added.name.isEmpty() &&
	                            !held && rows[i].run == nullptr && !rows[i].saved);
	/* An exited machine the core still lists is started again: the core
	 * takes a new run of the id beside it, as `hull run` does. */
	start_action->setEnabled(any && (!rows[i].is_held || state_ended(rows[i].held.state)) &&
	                         rows[i].run == nullptr && !rows[i].added.file.isEmpty());
	/* Stop asks the guest; one already stopping is past asking. */
	stop_action->setEnabled(held && state != QStringLiteral("stopping"));
	/* A running PC on qemu: its monitor saves the state. */
	save_action->setEnabled(state == QStringLiteral("running") && !far &&
	                        rows[i].held.engine == QStringLiteral("qemu-pc"));
	kill_action->setEnabled(held);
	/* The engines with a power to cut (section 3.15): a vm's or emu's
	 * qemu, a PC's emulator. */
	static const QStringList cuttable = { QStringLiteral("qemu"), QStringLiteral("qemu-pc"),
		                              QStringLiteral("virtualbox-pc"), QStringLiteral("86box") };
	cut_action->setEnabled(held && cuttable.contains(rows[i].held.engine));
	pause_action->setEnabled(state == QStringLiteral("running"));
	resume_action->setEnabled(held && state == QStringLiteral("paused"));
	terminal_action->setEnabled(state == QStringLiteral("running") && !(far && rows[i].held.machine_class != QStringLiteral("ns") &&
	                              rows[i].held.machine_class != QStringLiteral("vm")));
	/* Not where the engine keeps no tree of hull's -- a PC's disk, a
	 * board's flash, a phone's images -- which `hull commit` refuses. */
	static const QStringList treeless = { QStringLiteral("qemu-pc"), QStringLiteral("virtualbox-pc"),
		                              QStringLiteral("86box"), QStringLiteral("board"),
		                              QStringLiteral("android-emulator"), QStringLiteral("cuttlefish"),
		                              QStringLiteral("android-device") };
	commit_action->setEnabled(state == QStringLiteral("running") && !far &&
	                          !treeless.contains(rows[i].held.engine));
	medium_action->setEnabled(state == QStringLiteral("running") && !far &&
	                          rows[i].held.engine == QStringLiteral("qemu-pc"));
	screen_action->setEnabled(state == QStringLiteral("running") && !far && !rows[i].held.address.isEmpty());
	keys_action->setEnabled(medium_action->isEnabled());
	screenshot_action->setEnabled(medium_action->isEnabled() ||
	                              (state == QStringLiteral("running") && !far &&
	                               rows[i].held.machine_class == QStringLiteral("mobile")));
	/* A board's parts, of a board on this host: a PC's bus is said to have
	 * none by the CLI, in the window. */
	parts_action->setEnabled(state == QStringLiteral("running") && !far &&
	                         rows[i].held.engine == QStringLiteral("qemu-pc"));
	install_action->setEnabled(state == QStringLiteral("running") && !far &&
	                           rows[i].held.machine_class == QStringLiteral("mobile"));
	/* Its runs are its own, each under the file's name: a board of this
	 * host's file, not running already. */
	fleet_action->setEnabled(any && !held && rows[i].host.isEmpty() && !rows[i].added.file.isEmpty() &&
	                         is_board(spec_value(rows[i].resolved, { QStringLiteral("tuning"), QStringLiteral("pc"),
	                                                                  QStringLiteral("machine") })));
	cuts_action->setEnabled(any && !held && rows[i].host.isEmpty() && !rows[i].added.file.isEmpty() &&
	                        is_board(spec_value(rows[i].resolved, { QStringLiteral("tuning"), QStringLiteral("pc"),
	                                                                 QStringLiteral("machine") })));
}

void main_window::show_details()
{
	const int i = current();
	QString   text;

	if (i < 0 || i >= rows.size()) {
		/* What a first start sees: lines short enough for the pane, which
		 * does not wrap, and the first step first. */
		details->setPlainText(QStringLiteral(
		    "No machine yet.\n"
		    "\n"
		    "New (Ctrl+N) makes one, from an image or a folder:\n"
		    "  an image such as debian:13 is fetched when New asks,\n"
		    "  or under Store > Images > Pull;\n"
		    "  a folder holding a root filesystem is dir:PATH.\n"
		    "Add (Ctrl+O) lists a hull.conf you have already.\n"
		    "A machine started by `hull run` is listed here too."));
		return;
	}
	const row &r = rows[i];
	/* As VirtualBox's Details: the machine in sections, what it is and
	 * what it has, read from the plan's form -- or its file before one --
	 * each line only where the machine says something; the plan's
	 * verdicts after, the way hull reads it. */
	auto line = [&text](const char *key, const QString &value) {
		if (!value.isEmpty())
			text += QStringLiteral("  %1 %2\n").arg(QString::fromLatin1(key), -12).arg(value);
	};
	auto section = [&text](const char *title) {
		text += (text.isEmpty() ? QString() : QStringLiteral("\n")) + QString::fromLatin1(title) +
		        QLatin1Char('\n');
	};
	QString spec = r.resolved;
	if (spec.isEmpty() && !r.added.file.isEmpty()) {
		QFile file(r.added.file);

		if (file.open(QIODevice::ReadOnly))
			spec = QString::fromUtf8(file.readAll());
	}
	auto value = [&spec](const QStringList &path) {
		QString v = spec_value(spec, path);

		if (v.size() >= 2 && v.startsWith(QLatin1Char('"')) && v.endsWith(QLatin1Char('"')))
			v = v.mid(1, v.size() - 2);
		return v;
	};
	/* A record's field -- a (medium ...)'s (type ...) -- read as its
	 * machine's, spec_value reading from a machine down. */
	auto of = [](const QString &form, const QStringList &path) {
		const QString head = form.mid(1).section(QLatin1Char(' '), 0, 0).section(QLatin1Char('('), 0, 0);
		QString       v = spec_value(QStringLiteral("(machine ") + form + QLatin1Char(')'),
		                             QStringList{ head } + path);

		if (v.size() >= 2 && v.startsWith(QLatin1Char('"')) && v.endsWith(QLatin1Char('"')))
			v = v.mid(1, v.size() - 2);
		return v;
	};
	/* The engine and class the plan chose, from its last line. */
	QString engine;
	{
		static const QRegularExpression summary(
		    QStringLiteral("^.*: \\S+ on (\\S+ \\(\\S+\\)): \\S.*$"));

		for (const QString &l : r.explain.split(QLatin1Char('\n'))) {
			QRegularExpressionMatch m = summary.match(l);

			if (m.hasMatch() && !l.contains(QStringLiteral(": native")) &&
			    !l.contains(QStringLiteral(": emulated")) && !l.contains(QStringLiteral(": rejected")))
				engine = m.captured(1);
		}
	}
	section("General");
	line("Name", r.id);
	line("Host", host_word(r.host));
	if (r.is_held)
		line("Engine", r.held.engine + QStringLiteral(" (") + r.held.machine_class +
		               QLatin1Char(')'));
	else
		line("Engine", engine);
	{
		const QString source = value({ QStringLiteral("source") });
		const QString mutability = value({ QStringLiteral("mutable") });

		line("Source", source.isEmpty() || mutability.isEmpty() ? source
		                                                        : source + QStringLiteral(", ") +
		                                                              mutability);
	}
	/* Under the home, as ~/..., the way a person names it. */
	{
		const QString home = QDir::homePath() + QLatin1Char('/');

		line("File", r.added.file.startsWith(home) ? QStringLiteral("~/") + r.added.file.mid(home.size())
		                                           : r.added.file);
	}
	line("State", r.is_held ? r.held.state : r.host.isEmpty() ? QStringLiteral("stopped")
	                                                          : hosts.value(r.host).silent);
	if (r.is_held) {
		line("Address", r.held.address);
		line("Arch", r.held.arch);
		if (r.held.root)
			line("Root", QStringLiteral("yes: root mode granted this machine (section 7)"));
	}
	section("System");
	line("Memory", value({ QStringLiteral("memory") }));
	line("Processors", value({ QStringLiteral("cpus") }));
	/* A board's machine type is the board, with its chip; a PC's its
	 * chipset. */
	{
		const QString machine = value({ QStringLiteral("tuning"), QStringLiteral("pc"), QStringLiteral("machine") });
		const QString family = board_family(machine);

		if (is_board(machine))
			line("Board", family.isEmpty() ? machine : QStringLiteral("%1 (%2)").arg(machine, family));
		else
			line("Chipset", machine);
	}
	line("Firmware", value({ QStringLiteral("tuning"), QStringLiteral("pc"), QStringLiteral("firmware") }));
	line("TPM", value({ QStringLiteral("tuning"), QStringLiteral("pc"), QStringLiteral("tpm") }));
	/* An Apple II's model and cards, and the folders it reads its ROMs
	 * from and keeps written disks in. */
	{
		const QStringList a2 = { QStringLiteral("tuning"), QStringLiteral("apple2") };
		QStringList       cards;

		line("Model", value(a2 + QStringList{ QStringLiteral("model") }));
		for (const char *slot : { "slot3", "slot4", "slot5", "slot7" }) {
			const QString card = value(a2 + QStringList{ QString::fromLatin1(slot) });

			if (!card.isEmpty())
				cards << QStringLiteral("%1 %2").arg(QString::fromLatin1(slot).mid(4), card);
		}
		line("Cards", cards.join(QStringLiteral(", ")));
		line("ROMs", value(a2 + QStringList{ QStringLiteral("roms") }));
		line("Disks kept", value(a2 + QStringList{ QStringLiteral("state") }));
	}
	{
		/* Its words, each a string as written, shown as a shell line. */
		static const QRegularExpression word(QStringLiteral("\"((?:[^\"\\\\]|\\\\.)*)\""));
		QStringList words;
		auto        it = word.globalMatch(spec_value(spec, { QStringLiteral("command") }));

		while (it.hasNext())
			words << it.next().captured(1);
		line("Command", words.join(QLatin1Char(' ')));
	}
	{
		const QString screen = value({ QStringLiteral("display") });
		const QString vga = value({ QStringLiteral("tuning"), QStringLiteral("pc"), QStringLiteral("vga") });
		QString       gpu = value({ QStringLiteral("tuning"), QStringLiteral("pc"), QStringLiteral("gpu") });

		if (gpu.isEmpty())
			gpu = value({ QStringLiteral("tuning"), QStringLiteral("qemu"), QStringLiteral("gpu") });
		if (!screen.isEmpty() || !vga.isEmpty() || !gpu.isEmpty()) {
			section("Display");
			line("Screen", screen);
			line("Graphics", vga);
			line("3D", gpu);
		}
	}
	{
		const QStringList media = spec_forms(spec, { QStringLiteral("media") });

		if (!media.isEmpty()) {
			section("Storage");
			for (const QString &m : media) {
				const QString type = of(m, { QStringLiteral("type") });

				line(type == QStringLiteral("cdrom") ? "Optical" : type == QStringLiteral("floppy") ?
				     "Floppy" : type == QStringLiteral("usb") ? "USB stick" : "Disk",
				     of(m, { QStringLiteral("source") }));
			}
		}
	}
	{
		const QString card = value({ QStringLiteral("tuning"), QStringLiteral("pc"), QStringLiteral("sound") });
		const QString vm_sound = value({ QStringLiteral("tuning"), QStringLiteral("qemu"), QStringLiteral("sound") });

		if (!card.isEmpty() || !vm_sound.isEmpty()) {
			section("Audio");
			line("Card", card);
			line("Sound", vm_sound);
		}
	}
	{
		const QString     network = value({ QStringLiteral("network") });
		const QString     nic = value({ QStringLiteral("tuning"), QStringLiteral("pc"), QStringLiteral("nic") });
		const QStringList ports = spec_forms(spec, { QStringLiteral("ports") });
		const QStringList segments = segments_in(spec);
		const QStringList lines = names_in(spec, QStringLiteral("lines"));
		/* A board's: the network its firmware joins, and the air its
		 * radio is on. */
		const QStringList wifi = { QStringLiteral("tuning"), QStringLiteral("pc"), QStringLiteral("wifi") };
		const QString     ssid = value(wifi + QStringList{ QStringLiteral("ssid") });
		const QString     wifi_shown = ssid.isEmpty() ? QString()
		                               : value(wifi + QStringList{ QStringLiteral("password") }).isEmpty()
		                                   ? tr("%1, open").arg(ssid)
		                                   : tr("%1, WPA2").arg(ssid);
		const QString     lora = value({ QStringLiteral("tuning"), QStringLiteral("pc"), QStringLiteral("lora") });
		QStringList       shown;

		for (const QString &p : ports) {
			const QString proto = of(p, { QStringLiteral("proto") });

			shown << QStringLiteral("%1 -> %2%3").arg(of(p, { QStringLiteral("host") }),
			                                          of(p, { QStringLiteral("guest") }),
			                                          proto.isEmpty() ? QString()
			                                                          : QLatin1Char('/') + proto);
		}
		if (!network.isEmpty() || !nic.isEmpty() || !shown.isEmpty() || !segments.isEmpty() ||
		    !lines.isEmpty() || !wifi_shown.isEmpty() || !lora.isEmpty()) {
			section("Network");
			line("Network", network);
			line("Card", nic);
			line("WiFi", wifi_shown);
			line("LoRa air", lora);
			line("Ports", shown.join(QStringLiteral(", ")));
			line("Segments", segments.join(QStringLiteral(", ")));
			line("Serial lines", lines.join(QStringLiteral(", ")));
		}
	}
	/* A board's parts on its buses and its pins, as Settings lists them. */
	{
		QStringList parts;

		for (const char *bus : { "i2c", "spi", "onewire" })
			for (const QString &record :
			     spec_forms(spec, { QStringLiteral("tuning"), QStringLiteral("pc"), QString::fromLatin1(bus) }))
				if (!board_part_line(record).isEmpty())
					parts << board_part_line(record);
		if (!parts.isEmpty()) {
			section("Parts");
			for (const QString &part : parts)
				text += QStringLiteral("  %1\n").arg(part);
		}
	}
	if (!r.accepted.isEmpty()) {
		section("Accepted");
		line("Tokens", r.accepted.join(QLatin1Char(' ')));
	}
	if (!r.explain.isEmpty()) {
		/* "FILE:LINE:COL: NAME on ENGINE (CLASS): FIELD: VERDICT" as
		 * "LINE:COL  FIELD: VERDICT": the file and the machine are above. */
		static const QRegularExpression field(
		    QStringLiteral("^.*:(\\d+:\\d+): \\S+ on \\S+ \\(\\S+\\): (.*)$"));
		static const QRegularExpression summary(
		    QStringLiteral("^.*: \\S+ on \\S+ \\(\\S+\\): (.*)$"));
		QString explain;

		for (const QString &l : r.explain.split(QLatin1Char('\n'))) {
			QRegularExpressionMatch m;

			if (l.startsWith(QStringLiteral("(machine ")))
				continue;
			if ((m = field.match(l)).hasMatch())
				explain += QStringLiteral("%1 %2\n").arg(m.captured(1), -7).arg(m.captured(2));
			else if ((m = summary.match(l)).hasMatch())
				explain += QStringLiteral("=> %1\n").arg(m.captured(1));
			else
				explain += l + QLatin1Char('\n');
		}
		/* hull's own reading, after the machine's: each field's verdict. */
		text += QStringLiteral("\nPlan\n");
		for (const QString &l : explain.trimmed().split(QLatin1Char('\n')))
			text += QStringLiteral("  ") + l + QLatin1Char('\n');
	}
	if (r.added.file.isEmpty() && r.host.isEmpty())
		text += QStringLiteral("\nStarted outside this window; add its hull.conf to start it "
		                       "again from here.\n");
	if (details->toPlainText() != text)
		details->setPlainText(text);
}

/* The Output tab: a run started here, as it said it; else, for a machine
 * the core holds, its log from the core, followed. */
void main_window::show_output()
{
	const int i = current();

	if (logs != nullptr) {
		logs->disconnect(this);
		logs->deleteLater();
		logs = nullptr;
		logs_of.clear();
	}
	output->clear();
	if (i < 0 || i >= rows.size())
		return;
	if (rows[i].run != nullptr || !rows[i].output.isEmpty()) {
		output->setPlainText(QString::fromUtf8(rows[i].output));
		output->verticalScrollBar()->setValue(output->verticalScrollBar()->maximum());
		return;
	}
	if (rows[i].is_held)
		follow_logs();
}

void main_window::follow_logs()
{
	const int i = current();

	if (i < 0 || i >= rows.size() || !rows[i].is_held)
		return;
	logs_of = rows[i].id;
	logs = core_request::send(this, "(4:logs", logs_of, QByteArray("(6:follow4:true)"), 0, rows[i].host);
	connect(logs, &core_request::output, this, [this](int, const QByteArray &bytes) {
		output->moveCursor(QTextCursor::End);
		output->insertPlainText(QString::fromUtf8(bytes));
		output->verticalScrollBar()->setValue(output->verticalScrollBar()->maximum());
	});
	connect(logs, &core_request::finished, this,
	        [this](core_request::outcome how, const QString &reason) {
		        logs = nullptr;
		        if (how != core_request::done || !reason.isEmpty())
			        output->appendPlainText(QStringLiteral("[%1]").arg(
			            reason.isEmpty() ? QStringLiteral("ended") : reason));
	        });
}

void main_window::ask_stats()
{
	const int i = current();

	if (i < 0 || i >= rows.size())
		return;
	/* A stopped machine's last figures would read as its present ones. */
	if (!rows[i].is_held || rows[i].held.state != QStringLiteral("running")) {
		usage->setPlainText(QStringLiteral("Shown while the machine runs."));
		return;
	}
	const QString id = rows[i].id;
	const QString host = rows[i].host;
	core_request *request = core_request::send(this, "(5:stats", id, QByteArray(), host.isEmpty() ? 5000 : 15000, host);

	connect(request, &core_request::stats, this, [this, id, host](qint64 cpu, qint64 io, qint64 memory) {
		const int       now_i = current();
		struct timespec now;
		QString         rate;

		if (now_i < 0 || now_i >= rows.size() || rows[now_i].id != id || rows[now_i].host != host)
			return;
		clock_gettime(CLOCK_MONOTONIC, &now);
		const qint64 at = (qint64)now.tv_sec * 1000000 + now.tv_nsec / 1000;
		if (last_cpu >= 0 && at > last_at)
			rate = QStringLiteral(" (%1 % of one CPU)")
			           .arg(100.0 * (double)(cpu - last_cpu) / (double)(at - last_at), 0, 'f', 1);
		last_cpu = cpu;
		last_at = at;
		/* Sizes as a person reads them, the exact count after. */
		auto size = [](qint64 bytes) {
			return QStringLiteral("%1 (%2 bytes)").arg(QLocale().formattedDataSize(bytes)).arg(bytes);
		};
		usage->setPlainText(QStringLiteral("CPU     %1 s%2\nIO      %3\nMemory  %4 "
		                                   "resident (Pss)\n")
		                        .arg((double)cpu / 1e6, 0, 'f', 2)
		                        .arg(rate)
		                        .arg(size(io))
		                        .arg(size(memory)));
	});
	connect(request, &core_request::finished, this,
	        [this](core_request::outcome how, const QString &reason) {
		        if (how == core_request::refused)
			        usage->setPlainText(reason);
	        });
}

/* A file's machines, as rows name them: { "" } for a file of one, else
 * each of a (machines ...) file's, as `hull plan` names them: "FILE: NAME
 * on ENGINE (CLASS): ok". */
/* The machines `hull plan` names in what it said, each once: a refused
 * one is named again on the line of each field refused. */
static QStringList planned_names(const QString &said)
{
	static const QRegularExpression line(QStringLiteral("^[^(\\n][^\\n]*: (\\S+) on \\S+ \\(\\S+\\)"),
	                                     QRegularExpression::MultilineOption);
	QRegularExpressionMatchIterator it = line.globalMatch(said);
	QStringList                     names;

	while (it.hasNext()) {
		const QString found = it.next().captured(1);

		if (!names.contains(found))
			names << found;
	}
	return names;
}

QStringList main_window::machine_names(const QString &file) const
{
	QProcess    plan;
	QStringList names;

	plan.setStandardInputFile(QProcess::nullDevice());
	plan.setWorkingDirectory(QFileInfo(file).absolutePath());
	plan.start(hull, { QStringLiteral("plan"), QStringLiteral("-f"), file });
	if (plan.waitForFinished(10000))
		names = planned_names(QString::fromUtf8(plan.readAllStandardOutput()));
	return names.size() < 2 ? QStringList{ QString() } : names;
}

/* A file's one row, its machines unnamed, made a row for each of them once
 * its plan has named two or more: a (machines ...) file found in the
 * machines' home, or saved so before rows were split. Saved so too. */
void main_window::split_rows(const QString &file, const QStringList &names)
{
	QList<added_machine> added = load_added();
	const added_machine  whole{ file, QString() };

	added.removeAll(whole);
	for (int i = (int)rows.size() - 1; i >= 0; i--)
		if (rows[i].added == whole && !rows[i].is_held && rows[i].run == nullptr)
			rows.removeAt(i);
	for (const QString &n : names) {
		const added_machine machine{ file, n };
		row                 r;

		if (added.contains(machine))
			continue;
		added.append(machine);
		r.added = machine;
		r.id = machine_id_of(machine, QString());
		rows.append(r);
		plan_of((int)rows.size() - 1);
	}
	save_added(added);
}

void main_window::add_machine(const QString &given, const QString &name)
{
	const QString file = QFileInfo(given).absoluteFilePath();
	QList<added_machine> added = load_added();
	QStringList names;

	/* Added again after being taken off: no longer a removal to keep. */
	{
		QStringList removed = load_removed();

		if (removed.removeAll(file) > 0)
			save_removed(removed);
	}
	names = name.isEmpty() ? machine_names(file) : QStringList{ name };
	for (const QString &n : names) {
		added_machine machine{ file, n };
		row           r;

		if (added.contains(machine))
			continue;
		added.append(machine);
		r.added = machine;
		r.id = machine_id_of(machine, QString());
		rows.append(r);
		plan_of((int)rows.size() - 1);
	}
	save_added(added);
	rebuild();
	/* What was added, selected, as VirtualBox selects the machine its New
	 * made: Start then starts it, not the row that was selected before. */
	for (int k = 0; k < tree->topLevelItemCount(); k++)
		if (tree->topLevelItem(k)->data(0, role_file).toString() == file) {
			tree->setCurrentItem(tree->topLevelItem(k));
			break;
		}
	refresh();
}

void main_window::ask_add()
{
	QString file;

	if (on_terminal()) {
		bool given = false;

		file = QInputDialog::getText(this, QStringLiteral("Add Machine"),
		                             QStringLiteral("A machine's hull.conf, a compose file or "
		                                            "a Vagrantfile:"),
		                             QLineEdit::Normal,
		                             QDir::currentPath() + QStringLiteral("/hull.conf"), &given);
		if (!given)
			return;
	} else {
		/* From the machines' folder where there is one; a VirtualBox or
		 * VMware machine's own file or appliance is a machine too, which
		 * the CLI runs as the pc class (project.md section 3.13). */
		file = QFileDialog::getOpenFileName(this, QStringLiteral("Add Machine"),
		                                    QDir(machines_home()).exists() ? machines_home()
		                                                                   : QDir::currentPath(),
		                                    QStringLiteral("Machines (hull.conf *.conf compose.yaml "
		                                                   "compose.yml docker-compose.yaml "
		                                                   "docker-compose.yml *.yaml *.yml "
		                                                   "Vagrantfile *.vbox *.vmx *.ovf *.ova);;"
		                                                   "All files (*)"));
	}
	if (file.isEmpty())
		return;
	if (!QFileInfo(file).isFile()) {
		say(QStringLiteral("%1: no such file").arg(file));
		return;
	}
	add_machine(file, QString());
}

/* Import, as VirtualBox's Import Appliance: another hypervisor's machine
 * copied into ~/hull/NAME by `hull import --machine`, its disks converted
 * to qcow2 there, then added. Add runs such a file where it stands;
 * Import gives hull its own copy. The conversion can take minutes, so
 * the CLI runs beside the window and what it says is the status line. */
void main_window::ask_import()
{
	QString file;
	bool    given = false;

	if (on_terminal()) {
		file = QInputDialog::getText(this, QStringLiteral("Import Machine"),
		                             QStringLiteral("A .vbox, .vmx, .ovf or .ova:"),
		                             QLineEdit::Normal, QString(), &given);
		if (!given)
			return;
	} else {
		file = QFileDialog::getOpenFileName(this, QStringLiteral("Import Machine"),
		                                    QDir::homePath(),
		                                    QStringLiteral("Virtual machines (*.vbox *.vmx *.ovf "
		                                                   "*.ova);;All files (*)"));
	}
	if (file.isEmpty())
		return;
	if (!QFileInfo(file).isFile()) {
		say(QStringLiteral("%1: no such file").arg(file));
		return;
	}
	/* The folder named as the machine's file is, which for VirtualBox and
	 * VMware is the machine's own name. */
	const QString name = QInputDialog::getText(this, QStringLiteral("Import Machine"),
	                                           QStringLiteral("Its folder in %1:")
	                                               .arg(machines_home()),
	                                           QLineEdit::Normal,
	                                           QFileInfo(file).completeBaseName(), &given)
	                         .trimmed();

	if (!given || name.isEmpty())
		return;
	if (name.contains(QLatin1Char('/')) || name == QStringLiteral(".") ||
	    name == QStringLiteral("..")) {
		say(QStringLiteral("%1: a folder's name, not a path").arg(name));
		return;
	}
	const QString dir = machines_home() + QLatin1Char('/') + name;

	if (QFileInfo::exists(dir + QStringLiteral("/hull.conf"))) {
		say(QStringLiteral("%1 holds a machine already").arg(dir));
		return;
	}
	QDir().mkpath(machines_home());

	QProcess *import = new QProcess(this);

	import->setProperty("work", QStringLiteral("the import of %1").arg(name));
	import->setStandardInputFile(QProcess::nullDevice());
	import->setProcessChannelMode(QProcess::MergedChannels);
	connect(import, &QProcess::readyRead, this, [this, import]() {
		const QList<QByteArray> lines = import->readAll().trimmed().split('\n');

		if (!lines.isEmpty())
			say(QString::fromUtf8(lines.last()));
		import->setProperty("said", QString::fromUtf8(lines.last()));
	});
	connect(import, &QProcess::finished, this, [this, import, dir, name](int code,
	                                                                     QProcess::ExitStatus how) {
		import->deleteLater();
		if (how != QProcess::NormalExit || code != 0) {
			QMessageBox::warning(this, QStringLiteral("Import Machine"),
			                     QStringLiteral("%1 was not imported: %2")
			                         .arg(name, import->property("said").toString()));
			return;
		}
		add_machine(dir + QStringLiteral("/hull.conf"), QString());
		say(QStringLiteral("imported into %1").arg(dir));
	});
	say(QStringLiteral("importing %1 into %2").arg(file, dir));
	import->start(hull, { QStringLiteral("import"), QStringLiteral("--machine"), file, dir });
}

/* Snapshots, as VirtualBox's pane: a pc machine's disks taken, restored
 * and deleted together by `hull snapshot` on its file, or on its id
 * while it runs, its memory with them. */
void main_window::show_snapshots()
{
	const int i = current();

	if (i < 0 || i >= rows.size() || rows[i].added.file.isEmpty())
		return;
	QString title = hostname_in(rows[i].resolved);

	if (title.isEmpty())
		title = QFileInfo(rows[i].added.file).absoluteDir().dirName();
	const bool       running = rows[i].is_held && rows[i].held.state == QStringLiteral("running");
	snapshots_dialog dialog(hull, rows[i].added.file, title, running ? rows[i].id : QString(),
	                        is_played(rows[i]), this);

	dialog.exec();
}

/* Export Appliance, as VirtualBox's: the machine as an .ova by `hull
 * export --bootable -f FILE [NAME] X.ova` -- a PC's own disks, or a
 * directory's tree made bootable -- for VirtualBox, VMware or Import to
 * read. The CLI says why where a machine cannot be one, a board's say;
 * the copy takes a while for a large disk, so it runs beside the window
 * as Import does. */
void main_window::export_appliance()
{
	const int i = current();

	if (i < 0 || i >= rows.size() || rows[i].added.file.isEmpty())
		return;
	const added_machine machine = rows[i].added;
	QString             base = machine.name;

	if (base.isEmpty())
		base = hostname_in(rows[i].resolved);
	if (base.isEmpty())
		base = QFileInfo(machine.file).absoluteDir().dirName();
	const QString suggested = QDir::homePath() + QLatin1Char('/') + base + QStringLiteral(".ova");
	QString       ova;
	bool          given = false;

	if (on_terminal()) {
		ova = QInputDialog::getText(this, QStringLiteral("Export Appliance"),
		                            QStringLiteral("The .ova to write:"), QLineEdit::Normal,
		                            suggested, &given)
		          .trimmed();
		if (!given)
			return;
	} else {
		ova = QFileDialog::getSaveFileName(this, QStringLiteral("Export Appliance"), suggested,
		                                   QStringLiteral("Appliances (*.ova)"));
	}
	if (ova.isEmpty())
		return;
	if (!ova.endsWith(QStringLiteral(".ova")))
		ova += QStringLiteral(".ova");

	QProcess   *exporting = new QProcess(this);
	QStringList arguments = { QStringLiteral("export"), QStringLiteral("--bootable"),
	                          QStringLiteral("-f"), machine.file };

	if (!machine.name.isEmpty())
		arguments << machine.name;
	arguments << ova;
	exporting->setProperty("work", QStringLiteral("the export to %1").arg(QFileInfo(ova).fileName()));
	exporting->setStandardInputFile(QProcess::nullDevice());
	exporting->setProcessChannelMode(QProcess::MergedChannels);
	connect(exporting, &QProcess::readyRead, this, [this, exporting]() {
		const QList<QByteArray> lines = exporting->readAll().trimmed().split('\n');

		if (!lines.isEmpty() && !lines.last().isEmpty()) {
			say(QString::fromUtf8(lines.last()));
			exporting->setProperty("said", QString::fromUtf8(lines.last()));
		}
	});
	connect(exporting, &QProcess::finished, this, [this, exporting, ova](int code,
	                                                                    QProcess::ExitStatus how) {
		exporting->deleteLater();
		if (how != QProcess::NormalExit || code != 0) {
			QMessageBox::warning(this, QStringLiteral("Export Appliance"),
			                     QStringLiteral("%1 was not written: %2")
			                         .arg(ova, exporting->property("said").toString()));
			return;
		}
		say(QStringLiteral("exported to %1").arg(ova));
	});
	say(QStringLiteral("exporting to %1").arg(ova));
	exporting->start(hull, arguments);
}

/* New: the store's refs offered as sources, `hull images`' first column,
 * then the file the dialog wrote added as any other. */
void main_window::show_images()
{
	images_dialog dialog(hull, this);

	connect(&dialog, &images_dialog::new_machine_from, this, [this, &dialog](const QString &ref) {
		dialog.accept();
		QTimer::singleShot(0, this, [this, ref]() { ask_new(ref); });
	});
	dialog.resize(760, 480);
	dialog.exec();
}

void main_window::ask_new(const QString &source)
{
	QStringList images;
	QProcess    list;

	list.setStandardInputFile(QProcess::nullDevice());
	list.start(hull, { QStringLiteral("images") });
	if (list.waitForFinished(10000) && list.exitCode() == 0)
		for (const QString &line :
		     QString::fromUtf8(list.readAllStandardOutput()).split(QLatin1Char('\n')).mid(1))
			if (!line.trimmed().isEmpty())
				images << line.section(QLatin1Char(' '), 0, 0);

	new_machine_dialog dialog(hull, images, source, this);

	if (dialog.exec() == QDialog::Accepted && !dialog.installs().isEmpty()) {
		/* Started at once: its setup on the Screen tab, nobody needed
		 * at it, and the machine listed when it powers off. */
		const QString install = QFileInfo(dialog.written()).absoluteFilePath();
		const QString system = dialog.installs();

		installing.insert(install, system);
		add_machine(install, QString());
		start();
		say(QStringLiteral("Installing %1 unattended, %2: it powers off when done, and %3 is "
		                   "then listed, ready to start")
		        .arg(system,
		             system == QStringLiteral("Windows") ? QStringLiteral("an hour or so")
		                                                 : QStringLiteral("some minutes"),
		             QFileInfo(install).absolutePath()));
	} else if (dialog.result() == QDialog::Accepted) {
		say(QStringLiteral("wrote %1").arg(dialog.written()));
		add_machine(dialog.written(), QString());
	}
}

void main_window::ask_game(const QString &given)
{
	QString path = given;

	if (path.isEmpty()) {
		game_browser library(QString(), game_info::none, this);

		if (library.exec() != QDialog::Accepted)
			return;
		path = library.chosen();
	}
	new_machine_dialog dialog(hull, {}, QString(), this);

	dialog.setWindowTitle(tr("New Machine for a Game"));
	dialog.set_game(path);
	if (dialog.exec() != QDialog::Accepted || !dialog.installs().isEmpty())
		return;
	say(tr("wrote %1; starting it").arg(dialog.written()));
	add_machine(dialog.written(), QString());
	/* Selected by add_machine: started, its game on the Screen tab. */
	start();
}

void main_window::dragEnterEvent(QDragEnterEvent *event)
{
	const QList<QUrl> urls = event->mimeData()->urls();

	if (urls.size() == 1 && urls.first().isLocalFile() &&
	    read_game(urls.first().toLocalFile()).kind != game_info::none)
		event->acceptProposedAction();
}

void main_window::dropEvent(QDropEvent *event)
{
	const QList<QUrl> urls = event->mimeData()->urls();

	if (urls.size() != 1 || !urls.first().isLocalFile())
		return;
	const QString path = urls.first().toLocalFile();

	event->acceptProposedAction();
	/* After the drop has returned to its source. */
	QTimer::singleShot(0, this, [this, path]() { ask_game(path); });
}

/* An unattended install that ended 0, powered off by its first logon's
 * script: its machine.conf, the system from its disk, made the folder's
 * hull.conf and listed, and the install's own row taken off. */
void main_window::finish_install(const QString &install)
{
	const QString dir = QFileInfo(install).absolutePath();
	const QString machine = dir + QStringLiteral("/machine.conf");
	const QString made = dir + QStringLiteral("/hull.conf");
	QList<added_machine> added = load_added();

	const QString system = installing.take(install);

	if (!QFileInfo::exists(made) && !QFile::copy(machine, made)) {
		say(QStringLiteral("%1 is installed, but %2 could not be made from %3")
		        .arg(system, made, machine));
		return;
	}
	for (int k = added.size() - 1; k >= 0; k--)
		if (added[k].file == install)
			added.removeAt(k);
	save_added(added);
	{
		QStringList removed = load_removed();

		if (!removed.contains(install))
			save_removed(removed << install);
	}
	for (int k = rows.size() - 1; k >= 0; k--)
		if (rows[k].added.file == install && rows[k].run == nullptr)
			rows.removeAt(k);
	add_machine(made, QString());
	/* Windows' setup made an account, its password in the folder. */
	if (QFileInfo::exists(dir + QStringLiteral("/password")))
		say(QStringLiteral("%1 is installed: %2, its account's password in %3/password")
		        .arg(system, QFileInfo(dir).fileName(), dir));
	else
		say(QStringLiteral("%1 is installed: %2").arg(system, QFileInfo(dir).fileName()));
}

/* Clone, VirtualBox's full clone: the machine's folder in ~/hull copied
 * whole, its disks with it -- reflinked where the filesystem can, so a
 * clone costs nothing until it writes -- its hostname the clone's name,
 * so the two have different ids and both can run, then added. A copy
 * runs beside the window, a disk taking minutes. */
void main_window::clone_machine()
{
	const int i = current();

	if (i < 0 || i >= rows.size() || !in_own_folder(rows[i].added.file))
		return;
	/* Taken before the dialog, which runs the event loop: a refresh in it
	 * may build the rows again, and rows[i] be another machine. */
	const QString file = rows[i].added.file;
	const QString from = QFileInfo(file).absolutePath();
	bool          given = false;
	const QString name = QInputDialog::getText(this, QStringLiteral("Clone Machine"),
	                                           QStringLiteral("The clone's name, its folder "
	                                                          "in %1:").arg(machines_home()),
	                                           QLineEdit::Normal,
	                                           QFileInfo(from).fileName() +
	                                               QStringLiteral("-clone"), &given)
	                         .trimmed();

	if (!given || name.isEmpty())
		return;
	if (name.contains(QLatin1Char('/')) || name == QStringLiteral(".") ||
	    name == QStringLiteral("..")) {
		say(QStringLiteral("%1: a folder's name, not a path").arg(name));
		return;
	}
	const QString to = machines_home() + QLatin1Char('/') + name;
	QFile         original(file);
	QString       text;

	if (QFileInfo::exists(to)) {
		say(QStringLiteral("%1 is there already").arg(to));
		return;
	}
	if (!original.open(QIODevice::ReadOnly)) {
		say(QStringLiteral("%1 cannot be read").arg(original.fileName()));
		return;
	}
	text = with_hostname(QString::fromUtf8(original.readAll()), name);
	if (text.isEmpty()) {
		say(QStringLiteral("%1 names several hostnames, so its clone's cannot be chosen; "
		                   "copy it by hand").arg(original.fileName()));
		return;
	}

	QProcess *copy = new QProcess(this);

	copy->setProperty("work", QStringLiteral("the clone %1").arg(name));
	copy->setStandardInputFile(QProcess::nullDevice());
	copy->setProcessChannelMode(QProcess::MergedChannels);
	connect(copy, &QProcess::finished, this, [this, copy, to, text](int code,
	                                                               QProcess::ExitStatus how) {
		const QString said = QString::fromUtf8(copy->readAll()).trimmed();
		QFile         conf(to + QStringLiteral("/hull.conf"));

		copy->deleteLater();
		if (how != QProcess::NormalExit || code != 0) {
			QMessageBox::warning(this, QStringLiteral("Clone Machine"),
			                     QStringLiteral("The copy into %1 failed: %2").arg(to, said));
			return;
		}
		if (!conf.open(QIODevice::WriteOnly | QIODevice::Truncate) ||
		    conf.write(text.toUtf8()) < 0 || !conf.flush()) {
			say(QStringLiteral("%1 could not be written").arg(conf.fileName()));
			return;
		}
		conf.close();
		add_machine(conf.fileName(), QString());
		say(QStringLiteral("cloned into %1").arg(to));
	});
	say(QStringLiteral("cloning %1 into %2").arg(from, to));
	/* --no-target-directory: `to` is the copy, never a folder inside it. */
	copy->start(QStringLiteral("cp"), { QStringLiteral("-a"), QStringLiteral("--reflink=auto"),
	                                    QStringLiteral("--no-target-directory"), from, to });
}

/* Settings: the hardware in a form, written into the file in place, and
 * the machine planned again, as after Edit. */
void main_window::edit_settings()
{
	const int i = current();

	if (i < 0 || i >= rows.size() || rows[i].added.file.isEmpty())
		return;
	const bool      pc = is_pc(rows[i]);
	const QString   file = rows[i].added.file;
	settings_dialog dialog(file, pc, hull, this);

	if (!dialog.usable()) {
		say(dialog.problem());
		return;
	}
	if (dialog.exec() == QDialog::Accepted) {
		/* By its file: the rows may have moved while the window was
		 * open, an install ended or a file of several split. */
		for (int k = 0; k < rows.size(); k++)
			if (rows[k].added.file == file)
				plan_of(k);
		refresh();
	}
}

void main_window::remove_machine()
{
	int i = current();

	if (i < 0 || i >= rows.size() || rows[i].added.file.isEmpty())
		return;
	const added_machine which = rows[i].added;
	const QString       id = rows[i].id;
	const QString       file = which.file;
	const QString       folder = QFileInfo(file).absolutePath();
	/* A machine in a folder of its own in the home, as New and Import
	 * make: VirtualBox's question, its files kept or deleted. Deleted is
	 * to the desktop's trash, which gives them back. */
	const bool own_folder = in_own_folder(file);
	bool       deleted = false;

	if (own_folder) {
		QMessageBox ask(QMessageBox::Question, QStringLiteral("Remove Machine"),
		                QStringLiteral("Remove %1 from the list, or delete its folder, %2, "
		                               "with its disks?")
		                    .arg(id, folder),
		                QMessageBox::Cancel, this);
		QPushButton *remove_only = ask.addButton(QStringLiteral("Remove Only"),
		                                         QMessageBox::AcceptRole);
		QPushButton *delete_all = ask.addButton(QStringLiteral("Delete All Files"),
		                                        QMessageBox::DestructiveRole);

		ask.setDefaultButton(remove_only);
		ask.exec();
		/* The question ran the event loop, and a refresh may have built
		 * the rows again: the machine found anew, by its file and name. */
		i = -1;
		for (int k = 0; k < rows.size(); k++)
			if (rows[k].added == which)
				i = k;
		if (i < 0)
			return;
		if (ask.clickedButton() == delete_all) {
			/* Live only: an ended machine the core still lists, until its
			 * frontend goes, has nothing running on its files. */
			if (rows[i].run != nullptr ||
			    (rows[i].is_held && !state_ended(rows[i].held.state))) {
				say(QStringLiteral("%1 is running: stop it before deleting its files")
				        .arg(id));
				return;
			}
			if (!QFile::moveToTrash(folder)) {
				say(QStringLiteral("%1 could not be moved to the trash").arg(folder));
				return;
			}
			deleted = true;
		} else if (ask.clickedButton() != remove_only) {
			return;
		}
	}
	QList<added_machine> added = load_added();

	added.removeAll(rows[i].added);
	save_added(added);
	/* Kept, it would be found again at the next start: the choice is
	 * remembered, as the file's own removal does by itself. */
	if (own_folder && !deleted) {
		QStringList removed = load_removed();

		if (!removed.contains(file))
			save_removed(removed << file);
	}
	if (rows[i].run != nullptr || rows[i].is_held) {
		/* Still running: the core's row it stays, until it ends. */
		rows[i].added = added_machine();
	} else {
		rows.removeAt(i);
	}
	rebuild();
}

void main_window::start()
{
	const int i = current();

	if (i < 0 || i >= rows.size() || rows[i].added.file.isEmpty() || rows[i].run != nullptr)
		return;
	/* Its saved state is spent as it starts. */
	rows[i].saved = false;
	const added_machine which = rows[i].added;
	const QStringList   wanted = tokens_wanted(rows[i].explain);
	const QString       explain = rows[i].explain;
	QStringList         asked;
	int                 at = i;

	/* A plan refused where a token would honour it: asked, with the lines
	 * that say why, once a session; the run then carries --accept. */
	for (const QString &token : wanted)
		if (!rows[i].accepted.contains(token))
			asked << token;
	if (!asked.isEmpty()) {
		QStringList lines;

		for (const QString &line : explain.split(QLatin1Char('\n')))
			for (const QString &token : asked)
				if (line.contains(QStringLiteral("--accept ") + token + QLatin1Char(' ')))
					lines << line.section(QStringLiteral(": "), 1);
		if (QMessageBox::question(
		        this, QStringLiteral("Accept"),
		        QStringLiteral("This machine's plan refuses what the backend can only "
		                       "approximate:\n\n%1\n\nRun it with %2?")
		            .arg(lines.join(QLatin1Char('\n')),
		                 accept_arguments(asked).join(QLatin1Char(' ')))) != QMessageBox::Yes)
			return;
		/* The dialog ran the event loop, and a refresh may have built the
		 * rows again: found anew, by what it names. */
		at = -1;
		for (int k = 0; k < rows.size(); k++)
			if (rows[k].added == which)
				at = k;
		if (at < 0 || (rows[at].is_held && !state_ended(rows[at].held.state)) ||
		    rows[at].run != nullptr)
			return;
		rows[at].accepted << asked;
		plan_of(at);
	}
	row        &r = rows[at];
	QProcess   *run = new QProcess(this);

	/* A view of the id's last run, if one is still up, is not this one's. */
	if (embedded != nullptr && embedded_id == r.id) {
		delete embedded;
		embedded_id.clear();
	}
	QStringList arguments = { QStringLiteral("run"), QStringLiteral("-f"), r.added.file };

	arguments << accept_arguments(r.accepted);
	if (!r.added.name.isEmpty())
		arguments << r.added.name;
	run->setProcessChannelMode(QProcess::MergedChannels);
	run->setStandardInputFile(QProcess::nullDevice());
	run->setWorkingDirectory(QFileInfo(r.added.file).absolutePath());
	/* A secret's passphrase, an age file's, asked in a dialog here: the
	 * run has no terminal to ask on. */
	if (asker == nullptr)
		asker = new askpass_server(this);
	run->setProcessEnvironment(asker->environment(QProcessEnvironment::systemEnvironment()));
	r.run = run;
	r.output = QByteArray("$ hull ") + arguments.join(QLatin1Char(' ')).toUtf8() + "\n";
	auto row_of = [this, which]() -> row * {
		for (row &each : rows)
			if (each.added == which)
				return &each;
		return nullptr;
	};
	connect(run, &QProcess::readyRead, this, [this, run, row_of]() {
		const QByteArray said = run->readAll();
		row             *r = row_of();

		if (r == nullptr)
			return;
		r->output += said;
		if (r->output.size() > 1 << 20)
			r->output = r->output.right(1 << 20);
		if (current() >= 0 && current() < rows.size() && &rows[current()] == r) {
			output->moveCursor(QTextCursor::End);
			output->insertPlainText(QString::fromUtf8(said));
			output->verticalScrollBar()->setValue(output->verticalScrollBar()->maximum());
		}
	});
	connect(run, &QProcess::finished, this, [this, run, row_of](int code, QProcess::ExitStatus) {
		row *r = row_of();
		/* A signal's status said as what it was, so Stop's 143 does not
		 * read as a failure. */
		QByteArray said = QStringLiteral("[hull run exited %1%2]\n")
		                      .arg(code)
		                      .arg(code == 143   ? QStringLiteral(": stopped")
		                           : code == 137 ? QStringLiteral(": powered off")
		                                         : QString())
		                      .toUtf8();

		run->deleteLater();
		if (r != nullptr) {
			r->run = nullptr;
			r->output += said;
			/* A shell as the command reads no terminal's input, and so
			 * ends as it starts: said, with the way to a machine that
			 * stays up. New writes that way for an image of one. */
			if (code == 0 && is_lone_shell(command_in(r->resolved))) {
				const QByteArray why =
				    "Its command, a shell, ended at once: a machine's command has no terminal. "
				    "Give it one that stays up, (command \"sleep\" \"infinity\") in hull.conf "
				    "(Edit, F4), then Start and Terminal (F7).\n";

				r->output += why;
				said += why;
			}
			if (current() >= 0 && current() < rows.size() && &rows[current()] == r)
				output->appendPlainText(QString::fromUtf8(said).trimmed());
			/* An unattended install done: its machine made and listed,
			 * once this row's run is let go of. */
			if (code == 0 && installing.contains(r->added.file)) {
				const QString install = r->added.file;

				QTimer::singleShot(0, this, [this, install]() { finish_install(install); });
			}
		}
		refresh();
	});
	connect(run, &QProcess::errorOccurred, this, [this, run, row_of](QProcess::ProcessError e) {
		row *r = row_of();

		if (e != QProcess::FailedToStart)
			return;
		say(QStringLiteral("could not run %1: %2").arg(hull, run->errorString()));
		if (r != nullptr)
			r->run = nullptr;
		run->deleteLater();
		rebuild();
	});
	run->start(hull, arguments);
	show_output();
	/* A machine whose screen is shown here, as VirtualBox's opens its
	 * window: its Screen tab, the run's output a tab away -- where the
	 * holder's Windows XP had shown only its sound card's complaints and
	 * looked like a machine that had not started (2026-12-06). */
	if (!on_terminal() && (explain.contains(QStringLiteral(": display.local: ")) ||
	                       explain.contains(QStringLiteral(": display.vnc: ")) ||
	                       /* A phone, whose screen hull-gui always shows. */
	                       explain.contains(QStringLiteral(" (mobile): "))))
		tabs->setCurrentWidget(screen_tab);
	else
		tabs->setCurrentWidget(output);
	rebuild();
	/* The core lists it once the run has reached it. */
	QTimer::singleShot(500, this, [this]() { refresh(); });
}

/* How long a stop may wait on its guest before the window says so. */
static const int stop_patience_ms = 3000;

void main_window::stop()
{
	const int i = current();

	if (i < 0 || i >= rows.size() || !rows[i].is_held)
		return;
	const QString machine = rows[i].id;
	const QString host = rows[i].host;
	const QString id = machine_word(machine, host);
	/* -1: the machine's own grace, as `hull stop` without --timeout. */
	QPointer<core_request> request =
	    core_request::send(this, "(4:stop", machine, QByteArray("(10:timeout_ms2:-1)"), 0, host);
	/* Stop is the guest's to act on -- a PC's power button, a workload's
	 * TERM -- and its grace can be minutes, so a stop still waiting after
	 * a moment says so, and offers Power Off, which does not wait; the
	 * question goes when the machine does. */
	say(QStringLiteral("stopping %1").arg(id));
	QTimer::singleShot(stop_patience_ms, this, [this, id, machine, host, request]() {
		if (request.isNull())
			return;
		QMessageBox *box = new QMessageBox(QMessageBox::Question, QStringLiteral("Stop"),
		                                   QStringLiteral("%1 is still stopping: its guest has "
		                                                  "not acted on it yet, and is given "
		                                                  "until its grace runs out. Power it "
		                                                  "off now?").arg(id),
		                                   QMessageBox::NoButton, this);
		QPushButton *off = box->addButton(QStringLiteral("Power Off"), QMessageBox::DestructiveRole);

		box->addButton(QStringLiteral("Keep Waiting"), QMessageBox::RejectRole);
		box->setAttribute(Qt::WA_DeleteOnClose);
		box->setDefaultButton(off);
		say(QStringLiteral("%1: waiting for its guest to stop").arg(id));
		connect(box, &QMessageBox::buttonClicked, this, [this, machine, host, off](QAbstractButton *button) {
			if (button == off)
				power_off(machine, host);
		});
		connect(request.data(), &QObject::destroyed, box, &QWidget::close);
		box->open();
	});
	connect(request.data(), &core_request::finished, this,
	        [this, id](core_request::outcome how, const QString &reason) {
		        say(how == core_request::done ? QStringLiteral("%1 stopped").arg(id)
		                                      : QStringLiteral("%1: %2").arg(id, reason));
		        refresh();
		        refresh_hosts(false);
	        });
}

/* Save State, as VirtualBox's Close > Save the machine state: `hull stop
 * --save ID`, the running PC's memory and disks kept as hull-saved and
 * the machine off; Start carries on from there. Beside the window, as a
 * large memory takes a while to write. */
void main_window::save_state()
{
	const int i = current();

	if (i < 0 || i >= rows.size() || !rows[i].is_held)
		return;
	const QString id = rows[i].id;
	QProcess     *saving = new QProcess(this);

	saving->setProperty("work", QStringLiteral("the saved state of %1").arg(id));
	saving->setStandardInputFile(QProcess::nullDevice());
	saving->setProcessChannelMode(QProcess::MergedChannels);
	connect(saving, &QProcess::finished, this, [this, saving, id](int code, QProcess::ExitStatus how) {
		const QString said = QString::fromUtf8(saving->readAll()).trimmed().section(QLatin1Char('\n'), -1);

		saving->deleteLater();
		say(how == QProcess::NormalExit && code == 0
		        ? QStringLiteral("%1 saved: Start carries on where it was").arg(id)
		        : QStringLiteral("%1 was not saved: %2").arg(id, said));
		for (const row &r : rows)
			if (r.id == id && !r.added.file.isEmpty() && r.added.name.isEmpty())
				saved_of(r.added.file);
		refresh();
	});
	say(QStringLiteral("saving %1").arg(id));
	saving->start(hull, { QStringLiteral("stop"), QStringLiteral("--save"), id });
}

void main_window::kill_machine()
{
	const int i = current();

	if (i < 0 || i >= rows.size() || !rows[i].is_held)
		return;
	power_off(rows[i].id, rows[i].host);
}

/* KILL, the plug pulled: the workload, or a PC's emulator, at once. */
void main_window::power_off(const QString &machine, const QString &host)
{
	const QString id = machine_word(machine, host);
	core_request *request =
	    core_request::send(this, "(4:kill", machine, QByteArray("(6:signal4:KILL)"), 10000, host);

	connect(request, &core_request::finished, this,
	        [this, id](core_request::outcome how, const QString &reason) {
		        say(how == core_request::done ? QStringLiteral("%1 powered off").arg(id)
		                                      : QStringLiteral("%1: %2").arg(id, reason));
		        refresh();
		        refresh_hosts(false);
	        });
}

/* `hull stop --power-cut`: the machine's power cut, its guest told
 * nothing, where Power Off KILLs the workload and Stop has the guest sync
 * and power off -- what a flash's power-cut test means (section 3.15). */
void main_window::cut_power()
{
	const int i = current();

	if (i < 0 || i >= rows.size() || !rows[i].is_held)
		return;
	const QString machine = rows[i].id;
	const QString host = rows[i].host;
	const QString id = machine_word(machine, host);
	core_request *request = core_request::send(this, "(3:cut", machine, QByteArray(), 10000, host);

	connect(request, &core_request::finished, this,
	        [this, id](core_request::outcome how, const QString &reason) {
		        say(how == core_request::done ? QStringLiteral("%1's power cut").arg(id)
		                                      : QStringLiteral("%1: %2").arg(id, reason));
		        refresh();
		        refresh_hosts(false);
	        });
}

void main_window::pause_machine(bool paused)
{
	const int i = current();

	if (i < 0 || i >= rows.size() || !rows[i].is_held)
		return;
	const QString machine = rows[i].id;
	const QString host = rows[i].host;
	const QString id = machine_word(machine, host);
	core_request *request =
	    core_request::send(this, paused ? "(5:pause" : "(7:unpause", machine, QByteArray(), 10000, host);

	connect(request, &core_request::finished, this,
	        [this, id, paused](core_request::outcome how, const QString &reason) {
		        say(how == core_request::done
		                ? QStringLiteral("%1 %2").arg(id, paused ? QStringLiteral("paused")
		                                                         : QStringLiteral("resumed"))
		                : QStringLiteral("%1: %2").arg(id, reason));
		        refresh();
		        refresh_hosts(false);
	        });
}

#ifdef HULL_QTTY
/* `argv` run on the terminal qtty draws on, handed over to it until it
 * exits, as a shell's job in the foreground has it. */
static void on_this_terminal(const QStringList &command)
{
	Qtty::shell_out([&command]() {
		QByteArrayList bytes;
		QList<char *>  argv;
		pid_t          child;

		for (const QString &arg : command)
			bytes.append(arg.toLocal8Bit());
		for (QByteArray &arg : bytes)
			argv.append(arg.data());
		argv.append(nullptr);
		child = fork();
		if (child == 0) {
			execv(argv[0], argv.data());
			_exit(127);
		}
		if (child > 0)
			while (waitpid(child, nullptr, 0) < 0 && errno == EINTR)
				;
	});
}
#endif

/*
 * The selected machine's tree, as it is while it runs, into the store as
 * REF: `hull commit ID REF`, VirtualBox's Take Snapshot in hull's terms.
 * The engine writes it from inside the machine, so a write in an
 * overlay's memory or a vm's guest is in it and a volume is not
 * (section 3). The ref offered is the machine's name and the time, so
 * a second commit does not move the first's ref unless asked to.
 */
void main_window::commit_machine()
{
	const int i = current();

	if (i < 0 || i >= rows.size() || !rows[i].is_held)
		return;
	const QString id = rows[i].id;
	bool          ok = false;
	const QString ref = QInputDialog::getText(
	    this, QStringLiteral("Commit to Image"),
	    QStringLiteral("%1's tree, as it is now, stored as:").arg(id), QLineEdit::Normal,
	    id + QStringLiteral("/") +
	        QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss")),
	    &ok)
	                        .trimmed();

	if (!ok || ref.isEmpty())
		return;
	QProcess *process = new QProcess(this);

	process->setProcessChannelMode(QProcess::MergedChannels);
	process->setStandardInputFile(QProcess::nullDevice());
	say(QStringLiteral("committing %1 as %2...").arg(id, ref));
	connect(process, &QProcess::finished, this, [this, process, id, ref](int code) {
		const QString said = QString::fromUtf8(process->readAll()).trimmed();

		process->deleteLater();
		say(code == 0 ? QStringLiteral("%1 committed as %2").arg(id, ref)
		              : said.isEmpty() ? QStringLiteral("hull commit exited %1").arg(code) : said);
	});
	connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError e) {
		if (e != QProcess::FailedToStart)
			return;
		say(process->errorString());
		process->deleteLater();
	});
	process->start(hull, { QStringLiteral("commit"), id, ref });
}

/*
 * A running pc machine's floppy or CD swapped, as VirtualBox's Devices
 * menu does it: `hull media change ID DRIVE [IMAGE]`, an empty image
 * taking the medium out. The drive is one its (media ...) gave it,
 * floppy or cdrom and floppy2 or cdrom2 for the next; the CLI says
 * which it lacks. A path typed rather than a file dialog's, on the
 * desktop as on a terminal, since an empty answer is how a medium is
 * taken out and a file dialog has no such answer; a relative one is the
 * window's directory's.
 */
void main_window::change_medium()
{
	const int i = current();

	if (i < 0 || i >= rows.size() || !rows[i].is_held)
		return;
	const QString id = rows[i].id;
	bool          ok = false;
	const QString drive = QInputDialog::getItem(
	    this, QStringLiteral("Change Medium"), QStringLiteral("%1's drive:").arg(id),
	    { QStringLiteral("floppy"), QStringLiteral("cdrom"), QStringLiteral("floppy2"),
	      QStringLiteral("cdrom2") },
	    0, true, &ok);

	if (!ok || drive.trimmed().isEmpty())
		return;
	const QString image = QInputDialog::getText(
	    this, QStringLiteral("Change Medium"),
	    QStringLiteral("The image for %1, or nothing to take it out:").arg(drive.trimmed()),
	    QLineEdit::Normal, QString(), &ok)
	                          .trimmed();

	if (!ok)
		return;
	QStringList arguments = { QStringLiteral("media"), QStringLiteral("change"), id,
		                      drive.trimmed() };
	/* A relative path is the window's own directory's, made whole. */
	const QString path = image.isEmpty() ? QString() : QFileInfo(image).absoluteFilePath();
	const bool    out = path.isEmpty();

	if (!out)
		arguments << path;
	QProcess *process = new QProcess(this);

	process->setProcessChannelMode(QProcess::MergedChannels);
	process->setStandardInputFile(QProcess::nullDevice());
	connect(process, &QProcess::finished, this,
	        [this, process, id, drive, path, out](int code) {
		        const QString said = QString::fromUtf8(process->readAll()).trimmed();

		        process->deleteLater();
		        say(code != 0 ? (said.isEmpty() ? QStringLiteral("hull media change exited %1")
		                                                  .arg(code)
		                                        : said)
		            : out ? QStringLiteral("%1's %2 taken out").arg(id, drive.trimmed())
		                  : QStringLiteral("%1's %2 holds %3").arg(id, drive.trimmed(), path));
	        });
	connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError e) {
		if (e != QProcess::FailedToStart)
			return;
		say(process->errorString());
		process->deleteLater();
	});
	process->start(hull, arguments);
}

void main_window::insert_ctrl_alt_del()
{
	const int i = current();

	if (i < 0 || i >= rows.size() || !rows[i].is_held)
		return;
	run_for({ QStringLiteral("key"), rows[i].id, QStringLiteral("ctrl-alt-delete") },
	        QStringLiteral("Ctrl-Alt-Del pressed on %1").arg(rows[i].id));
}

void main_window::take_screenshot()
{
	const int i = current();

	if (i < 0 || i >= rows.size() || !rows[i].is_held)
		return;
	const QString id = rows[i].id;
	bool          ok = false;
	const QString file = QInputDialog::getText(
	    this, QStringLiteral("Take Screenshot"), QStringLiteral("%1's screen, as a PNG, to:").arg(id),
	    QLineEdit::Normal, QStringLiteral("%1-screen.png").arg(id), &ok)
	                         .trimmed();

	if (!ok || file.isEmpty())
		return;
	/* A relative path is the window's own directory's, as for a medium. */
	const QString path = QFileInfo(file).absoluteFilePath();

	run_for({ QStringLiteral("screenshot"), id, path },
	        QStringLiteral("%1's screen is in %2").arg(id, path));
}

/*
 * An app, an .apk, installed on the selected running phone: streamed into
 * `pm install -S SIZE` by `hull exec`, so neither adb nor the phone's
 * address is needed here; -r replaces an installed one and -g grants the
 * permissions it asks for, as a test run wants (project.md section 5.4).
 */
void main_window::install_app()
{
	const int i = current();

	if (i < 0 || i >= rows.size() || !rows[i].is_held)
		return;
	const QString id = rows[i].id;
	QString       file;

	/* A path typed on a terminal, as Add's, whose file dialog is a
	 * desktop's. */
	if (on_terminal())
		file = QInputDialog::getText(this, QStringLiteral("Install App"),
		                             QStringLiteral("An .apk to install on %1:").arg(id)).trimmed();
	else
		file = QFileDialog::getOpenFileName(this, QStringLiteral("Install App"), QString(),
		                                    QStringLiteral("Android apps (*.apk);;All files (*)"));
	if (file.isEmpty())
		return;
	const QFileInfo app(file);

	if (!app.isFile() || app.size() <= 0) {
		say(QStringLiteral("%1: not a file to install").arg(file));
		return;
	}
	say(QStringLiteral("installing %1 on %2...").arg(app.fileName(), id));
	run_for({ QStringLiteral("exec"), id, QStringLiteral("--"), QStringLiteral("pm"),
	          QStringLiteral("install"), QStringLiteral("-r"), QStringLiteral("-g"), QStringLiteral("-S"),
	          QString::number(app.size()) },
	        QStringLiteral("%1 installed on %2").arg(app.fileName(), id), app.absoluteFilePath());
}

/* `hull ARGUMENTS...`, its word or `done` on the status line; its standard
 * input `input`, a file, where one is given. */
void main_window::run_for(const QStringList &arguments, const QString &done, const QString &input)
{
	QProcess *process = new QProcess(this);

	process->setProcessChannelMode(QProcess::MergedChannels);
	process->setStandardInputFile(input.isEmpty() ? QProcess::nullDevice() : input);
	connect(process, &QProcess::finished, this, [this, process, arguments, done](int code) {
		const QString said = QString::fromUtf8(process->readAll()).trimmed();

		process->deleteLater();
		say(code != 0 ? (said.isEmpty() ? QStringLiteral("hull %1 exited %2")
		                                      .arg(arguments.first())
		                                      .arg(code)
		                                : said)
		              : done);
	});
	connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError e) {
		if (e != QProcess::FailedToStart)
			return;
		say(process->errorString());
		process->deleteLater();
	});
	process->start(hull, arguments);
}

/*
 * A shell in the selected machine, `hull exec -t ID /bin/sh`, the CLI's,
 * on a terminal of its own: on the desktop a terminal emulator's window,
 * $TERMINAL's, else x-terminal-emulator's, else xterm's; under qtty this
 * terminal, handed over for as long as the shell runs. A shell that cannot
 * start leaves its reason on the screen until Enter, rather than a window
 * that closes before it can be read. A machine with no agent -- a pc --
 * has no exec, and says so there.
 */
void main_window::open_terminal()
{
	const int i = current();

	if (i < 0 || i >= rows.size() || !rows[i].is_held)
		return;
	const QString id = rows[i].id;
	/* A played console has no shell: a terminal on it is its game, drawn
	 * there as `ssh NAME.hull` draws it -- on this one, what F8 opens. */
	const QString engine = rows[i].held.engine;
	const bool    played = engine == QStringLiteral("nes") || engine == QStringLiteral("genesis") ||
	                    engine == QStringLiteral("apple2");

	if (played && on_terminal()) {
		open_screen();
		return;
	}
	/* A PC or a board on qemu runs nothing of hull's: its serial port
	 * is the one way in, its console, which Ctrl-] leaves. */
	const bool    serial = engine == QStringLiteral("qemu-pc");
	const QString script =
	    (played   ? QStringLiteral("\"$2\" --hull \"$0\" --tui --play \"$1\"")
	     : serial ? QStringLiteral("\"$0\" ${3:+-H \"$3\"} exec -t \"$1\" -- console")
	              : QStringLiteral("\"$0\" ${3:+-H \"$3\"} exec -t \"$1\" /bin/sh")) +
	    QStringLiteral(" || { echo; echo 'press Enter to close'; read x; }");
	const QStringList shell = { QStringLiteral("/bin/sh"), QStringLiteral("-c"), script, hull, id,
		                    QCoreApplication::applicationFilePath(), rows[i].host };

	if (on_terminal()) {
#ifdef HULL_QTTY
		on_this_terminal(shell);
#endif
		return;
	}
	QStringList candidates;

	if (!qEnvironmentVariableIsEmpty("TERMINAL"))
		candidates << qEnvironmentVariable("TERMINAL");
	/* A game wants a terminal that draws pictures and plays sound, which
	 * BeerSSH does; another draws it in coloured blocks, silent. */
	if (played)
		candidates << QStringLiteral("beerssh");
	candidates << QStringLiteral("x-terminal-emulator") << QStringLiteral("xterm");
	for (const QString &candidate : candidates) {
		const QString found = QStandardPaths::findExecutable(candidate);

		if (!found.isEmpty() && QProcess::startDetached(found, QStringList{ QStringLiteral("-e") } + shell)) {
			say(serial ? tr("%1's console on a terminal; Ctrl-] leaves it").arg(machine_word(id, rows[i].host))
			           : QStringLiteral("a terminal on %1").arg(machine_word(id, rows[i].host)));
			return;
		}
	}
	say(QStringLiteral("no terminal emulator found: set $TERMINAL, or run `hull exec -t %1 "
	                   "/bin/sh`").arg(id));
}

/* Whether something answers TCP at `address`:`port` within a second. */
static bool answers(const QString &address, quint16 port)
{
	struct sockaddr_in to;
	struct pollfd      ready;
	int                error = 0;
	socklen_t          length = sizeof error;
	int                fd;
	bool               open = false;

	memset(&to, 0, sizeof to);
	to.sin_family = AF_INET;
	to.sin_port = htons(port);
	if (inet_pton(AF_INET, address.toLatin1().constData(), &to.sin_addr) != 1)
		return false;
	fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return false;
	if (::connect(fd, (struct sockaddr *)&to, sizeof to) == 0) {
		open = true;
	} else if (errno == EINPROGRESS) {
		ready.fd = fd;
		ready.events = POLLOUT;
		open = poll(&ready, 1, 1000) == 1 &&
		       getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) == 0 && error == 0;
	}
	close(fd);
	return open;
}

/*
 * The selected machine's screen: `(display vnc)` serves it on port 5900
 * of the machine's address (section 5.0's pc), for any VNC client. On the
 * desktop, a vm's is shown here first, by qemu's D-Bus display where the
 * machine is this host's and has one (section 5.2), its link at
 * hull/display/ADDRESS; otherwise the first VNC client found is started
 * on it. Under qtty there is no screen to show one on, so the address is
 * said. A machine with no screen says so rather than a client that fails
 * to connect.
 */
void main_window::open_screen()
{
	const int i = current();

	if (i < 0 || i >= rows.size() || !rows[i].is_held || rows[i].held.address.isEmpty())
		return;
	const QString id = rows[i].id;
	const QString address = rows[i].held.address;
	const QString at = address + QStringLiteral(":5900");

	/* A NES's or a Mega Drive's game or an Apple II, a window of its own
	 * on the desktop or the terminal alike: hull-tui has no Screen tab, so
	 * this is its way to play. */
	const QString engine = rows[i].held.engine;
	if (engine == QStringLiteral("nes") || engine == QStringLiteral("genesis") ||
	    engine == QStringLiteral("apple2")) {
		const bool apple = engine == QStringLiteral("apple2");
		auto      *window = new play_view(hull, id);
		QString    why;

		if (!window->open(&why)) {
			delete window;
			say(QStringLiteral("%1 cannot be shown: %2").arg(id, why));
			return;
		}
		window->setAttribute(Qt::WA_DeleteOnClose);
		window->setWindowTitle(QStringLiteral("%1 -- hull").arg(id));
		connect(window, &play_view::ended, window, &QWidget::close);
		window->resize(apple ? 1120 : 768, apple ? 768 : 720);
		window->show();
		say(QStringLiteral("%1: %2; %3 closes it").arg(id, play_view::keys_note(engine),
		                                              apple ? QStringLiteral("F12") : QStringLiteral("Escape")));
		return;
	}

	/* Here first: (display local) has no VNC at all. */
	const QString runtime = QString::fromLocal8Bit(qgetenv("XDG_RUNTIME_DIR"));
	const QString local = runtime + QStringLiteral("/hull/display/") + address;
	if (!on_terminal() && !runtime.isEmpty() && QFileInfo::exists(local)) {
		auto   *window = new screen_window(id, local);
		QString why;

		if (window->open(&why)) {
			window->show();
			say(QStringLiteral("%1's screen, here").arg(id));
			return;
		}
		delete window;
		say(QStringLiteral("%1's screen is not shown here (%2); by VNC instead").arg(id, why));
	}
	if (!answers(address, 5900)) {
		say(QStringLiteral("%1 shows no screen at %2: a machine gives one with (display vnc), "
		                   "or with (display local) here only")
		        .arg(id, at));
		return;
	}
	if (on_terminal()) {
		say(QStringLiteral("%1's screen is at %2, for a VNC client").arg(id, at));
		return;
	}
	/* A window of hull-gui's own on it, as for a D-Bus display; another
	 * VNC client where that cannot connect. */
	{
		auto   *window = new vnc_view(address, 5900);
		QString why;

		if (window->open(&why)) {
			window->setAttribute(Qt::WA_DeleteOnClose);
			window->setWindowTitle(QStringLiteral("%1 -- hull").arg(id));
			window->resize(800, 600);
			window->show();
			say(QStringLiteral("%1's screen, here, by VNC").arg(id));
			return;
		}
		delete window;
	}
	const QList<QStringList> clients = {
		{ QStringLiteral("vncviewer"), address + QStringLiteral("::5900") },
		{ QStringLiteral("xtigervncviewer"), address + QStringLiteral("::5900") },
		{ QStringLiteral("remmina"), QStringLiteral("-c"), QStringLiteral("vnc://") + at },
		{ QStringLiteral("krdc"), QStringLiteral("vnc://") + at },
		{ QStringLiteral("xdg-open"), QStringLiteral("vnc://") + at },
	};
	for (const QStringList &client : clients) {
		const QString found = QStandardPaths::findExecutable(client.first());

		if (!found.isEmpty() && QProcess::startDetached(found, client.mid(1))) {
			say(QStringLiteral("%1's screen, %2, in %3").arg(id, at, client.first()));
			return;
		}
	}
	say(QStringLiteral("no VNC client found: %1's screen is at %2").arg(id, at));
}

/*
 * The Network tab: hull's own wires (section 8, Appendix D) as the
 * selected machine's plan names them, each port's counters as `hull
 * segment NAME` reads them, and what `hull segment NAME` does to a link
 * or the wire: impair a way, tamper with the frames crossing it, inject
 * frames of the switch's own, or capture a way to a pcap file. The CLI
 * is asked, as the counters, netem's names and the faults are its words,
 * and parsing them a second time here would drift.
 */

/* The counters shown, as `hull segment NAME` names them: what a link
 * carries, then what an impairment, a fault and an injector did. */
static const char *const counted[] = { "frames", "bytes", "passed", "lost",
	                                   "matched", "tampered", "replayed", "injected" };

/* What each verb's words are, shown in the field until it is typed in. */
static QString words_hint(const QString &verb)
{
	if (verb == QLatin1String("tamper"))
		return QStringLiteral("match=0:0800 drop=1 | rewrite=1 set=4:ff | flip=0.1 | "
		                      "replay=1 copies=3 every=100");
	if (verb == QLatin1String("inject"))
		return QStringLiteral("frame=HEX | size=60 [count=N] [every=MS] [seed=N]");
	if (verb == QLatin1String("capture"))
		return QStringLiteral("FILE.pcap [frames=N]");
	return QStringLiteral("loss=10% delay=50ms rate=1mbit");
}

QWidget *main_window::build_network()
{
	network = new QWidget;
	ports = new QTreeWidget;
	QStringList headers = { QStringLiteral("Segment"), QStringLiteral("Machine"),
		                    QStringLiteral("Way") };

	for (const char *count : counted) {
		QString header = QString::fromLatin1(count);

		header[0] = header[0].toUpper();
		headers << header;
	}
	ports->setHeaderLabels(headers);
	ports->setRootIsDecorated(false);
	network_note = new QLabel;
	network_note->setWordWrap(true);
	segment_verb = new QComboBox;
	segment_verb->addItems({ QStringLiteral("impair"), QStringLiteral("tamper"),
	                         QStringLiteral("inject"), QStringLiteral("capture") });
	segment_verb->setToolTip(QStringLiteral("impair: netem's faults on a way; tamper: frames "
	                                        "matched and dropped, rewritten, flipped or "
	                                        "replayed; inject: the switch's own frames; "
	                                        "capture: a way's frames to a pcap file"));
	segment_target = new QComboBox;
	segment_target->addItem(QStringLiteral("this machine"), QString());
	segment_target->addItem(QStringLiteral("all ports"), QStringLiteral("all"));
	segment_way = new QComboBox;
	segment_way->addItems({ QStringLiteral("both"), QStringLiteral("in"), QStringLiteral("out") });
	segment_words = new QLineEdit;
	segment_words->setPlaceholderText(words_hint(QStringLiteral("impair")));
	connect(segment_verb, &QComboBox::currentTextChanged, this, [this](const QString &verb) {
		/* One verb's words are never another's. */
		segment_words->clear();
		segment_words->setPlaceholderText(words_hint(verb));
		/* An injector has no way, and a capture is one way. */
		segment_way->setEnabled(verb != QLatin1String("inject"));
		if (verb == QLatin1String("capture") && segment_way->currentText() == QLatin1String("both"))
			segment_way->setCurrentText(QStringLiteral("out"));
	});
	QPushButton *apply = new QPushButton(QStringLiteral("&Apply"));
	QPushButton *clear = new QPushButton(QStringLiteral("C&lear"));
	QPushButton *down = new QPushButton(QStringLiteral("Link Do&wn"));

	apply->setToolTip(QStringLiteral("hull segment NAME VERB TARGET [WAY] WORDS"));
	clear->setToolTip(QStringLiteral("The verb undone: an impairment or fault cleared, the "
	                                 "target's injectors removed, the capture stopped"));
	connect(apply, &QPushButton::clicked, this, [this]() {
		segment_act(segment_verb->currentText(), QProcess::splitCommand(segment_words->text()));
	});
	connect(clear, &QPushButton::clicked, this, [this]() {
		const QString verb = segment_verb->currentText();

		segment_act(verb, verb == QLatin1String("inject")    ? QStringList{ QStringLiteral("count=0") }
		                  : verb == QLatin1String("capture") ? QStringList{ QStringLiteral("stop") }
		                                                     : QStringList());
	});
	connect(down, &QPushButton::clicked, this,
	        [this]() { segment_act(QStringLiteral("impair"), { QStringLiteral("down") }); });

	/* Labels with buddies, so each control has an Alt+letter on a
	 * terminal as well, none of them the menus', the tabs' or a
	 * button's. Two rows, so the tab is no wider than an 80-column
	 * terminal's window allows. */
	QHBoxLayout *choices = new QHBoxLayout;
	QHBoxLayout *controls = new QHBoxLayout;
	const struct {
		const char  *label;
		QWidget     *buddy;
		QHBoxLayout *row;
	} fields[] = {
		{ "Ac&tion:", segment_verb, choices },
		{ "&For:", segment_target, choices },
		{ "Wa&y:", segment_way, choices },
		{ "Wo&rds:", segment_words, controls },
	};

	for (const auto &field : fields) {
		QLabel *label = new QLabel(QString::fromLatin1(field.label));

		label->setBuddy(field.buddy);
		field.row->addWidget(label);
		field.row->addWidget(field.buddy, field.buddy == segment_words ? 1 : 0);
	}
	choices->addStretch(1);
	controls->addWidget(apply);
	controls->addWidget(clear);
	controls->addWidget(down);
	QVBoxLayout *layout = new QVBoxLayout(network);
	layout->addWidget(ports, 1);
	layout->addWidget(network_note);
	layout->addLayout(choices);
	layout->addLayout(controls);
	return network;
}

/* Each segment of the selected machine, its ports read again, while the
 * tab is the one shown. A machine started elsewhere has no plan here, so
 * its segments are not known. */
void main_window::ask_ports()
{
	const int i = current();

	if (tabs->currentWidget() != network || ports_pending > 0)
		return;
	if (i < 0 || i >= rows.size()) {
		ports->clear();
		network_note->setText(QString());
		return;
	}
	const QStringList segments = network_segments(rows[i].resolved);

	if (segments.isEmpty()) {
		ports->clear();
		network_note->setText(rows[i].resolved.isEmpty()
		                          ? QStringLiteral("Its plan is not known here: add its hull.conf "
		                                           "to see its segments.")
		                          : tr("On no network with other machines: Settings, on its "
		                             "Network page, puts it on one."));
		return;
	}
	network_note->setText(rows[i].is_held ? QString()
	                                      : QStringLiteral("Not running: the counters are "
	                                                       "a running machine's."));
	if (!rows[i].is_held) {
		ports->clear();
		return;
	}
	ports->clear();
	for (const QString &segment : segments) {
		QProcess *read = new QProcess(this);

		ports_pending++;
		read->setStandardInputFile(QProcess::nullDevice());
		connect(read, &QProcess::finished, this, [this, read, segment]() {
			static const QRegularExpression line(QStringLiteral("^(\\S+)\\s+(in|out)\\s+(.*)$"));

			ports_pending--;
			read->deleteLater();
			for (const QString &text : QString::fromUtf8(read->readAllStandardOutput())
			                               .split(QLatin1Char('\n'))) {
				const QRegularExpressionMatch m = line.match(text);
				QHash<QString, QString>       counts;

				if (!m.hasMatch())
					continue;
				for (const QString &pair : m.captured(3).split(QLatin1Char(' '), Qt::SkipEmptyParts))
					counts.insert(pair.section(QLatin1Char('='), 0, 0),
					              pair.section(QLatin1Char('='), 1));
				QStringList cells = { segment, m.captured(1), m.captured(2) };

				for (const char *count : counted)
					cells << counts.value(QString::fromLatin1(count));
				ports->addTopLevelItem(new QTreeWidgetItem(cells));
			}
			for (int c = 0; c < ports->columnCount(); c++)
				ports->resizeColumnToContents(c);
		});
		connect(read, &QProcess::errorOccurred, this, [this, read](QProcess::ProcessError e) {
			if (e != QProcess::FailedToStart)
				return;
			ports_pending--;
			read->deleteLater();
		});
		read->start(hull, { QStringLiteral("segment"), segment });
	}
}

/* `hull segment NAME VERB ...` on the segment of the selected port, else
 * the selected machine's first, aimed at that machine or at every port:
 * impair and tamper with a way (both being each in turn, as the CLI does
 * it), inject with none, capture with one, and `capture stop` with no
 * target. What the CLI says is the status line's. */
void main_window::segment_act(const QString &verb, const QStringList &words)
{
	const int i = current();

	if (i < 0 || i >= rows.size() || !rows[i].is_held)
		return;
	const QStringList segments = network_segments(rows[i].resolved);
	QString           segment = segments.value(0);

	if (ports->currentItem() != nullptr)
		segment = ports->currentItem()->text(0);
	if (segment.isEmpty()) {
		say(QStringLiteral("%1 is on no segment known here").arg(rows[i].id));
		return;
	}
	const QString id = rows[i].id;
	const QString target =
	    segment_target->currentData().toString().isEmpty() ? id : QStringLiteral("all");
	const bool    stopping = verb == QLatin1String("capture") && words == QStringList{ QStringLiteral("stop") };
	QStringList   arguments = { QStringLiteral("segment"), segment, verb };

	if (verb == QLatin1String("capture") && !stopping) {
		if (segment_way->currentText() == QLatin1String("both")) {
			say(QStringLiteral("a capture is one way: in or out"));
			return;
		}
		if (words.isEmpty()) {
			say(QStringLiteral("a capture names its file: FILE.pcap [frames=N]"));
			return;
		}
	}
	if (verb == QLatin1String("inject") && words.isEmpty()) {
		say(QStringLiteral("an injection is frame=HEX or size=N"));
		return;
	}
	if (!stopping)
		arguments << target;
	if (verb != QLatin1String("inject") && !stopping)
		arguments << segment_way->currentText();
	arguments << words;

	QProcess *process = new QProcess(this);

	process->setProcessChannelMode(QProcess::MergedChannels);
	process->setStandardInputFile(QProcess::nullDevice());
	connect(process, &QProcess::finished, this, [this, process, verb, target, segment](int code) {
		const QString said = QString::fromUtf8(process->readAll()).trimmed();

		process->deleteLater();
		say(code == 0 ? QStringLiteral("%1 on %2: %3 done").arg(target, segment, verb)
		              : said.isEmpty() ? QStringLiteral("hull segment exited %1").arg(code) : said);
		ask_ports();
	});
	process->start(hull, arguments);
}

/*
 * The selected machine's hull.conf in an editor: under qtty $VISUAL, else
 * $EDITOR, else vi, on the window's own terminal until it exits; on the
 * desktop whatever the desktop opens a text file with. The file is
 * planned again after, at once under qtty, and on the desktop at the
 * next Refresh, there being no end of an editor's window to wait for.
 */
void main_window::edit_spec()
{
	const int i = current();

	if (i < 0 || i >= rows.size() || rows[i].added.file.isEmpty())
		return;
	const QString file = rows[i].added.file;

	if (on_terminal()) {
#ifdef HULL_QTTY
		QString editor = qEnvironmentVariable("VISUAL");

		if (editor.isEmpty())
			editor = qEnvironmentVariable("EDITOR");
		if (editor.isEmpty())
			editor = QStringLiteral("vi");
		/* As a shell reads $EDITOR: it may carry arguments. */
		const QStringList shell = { QStringLiteral("/bin/sh"), QStringLiteral("-c"),
			                        editor + QStringLiteral(" \"$0\""), file };

		on_this_terminal(shell);
		for (int k = 0; k < rows.size(); k++)
			if (rows[k].added.file == file)
				plan_of(k);
#endif
		return;
	}
	if (!QDesktopServices::openUrl(QUrl::fromLocalFile(file)))
		say(QStringLiteral("nothing opens %1 here: edit it, then Refresh").arg(file));
	else
		say(QStringLiteral("%1 opened: Refresh plans it again").arg(file));
}

void main_window::closeEvent(QCloseEvent *event)
{
	int running = 0;

	for (const row &r : rows)
		running += r.run != nullptr;
	if (running > 0 &&
	    QMessageBox::question(
	        this, QStringLiteral("Quit"),
	        QStringLiteral("%1 machine%2 started from this window %3 still running. A run ends "
	                       "with the window, and its machine then does what its "
	                       "(on_disconnect ...) says: it stops, unless it says keep. Quit?")
	            .arg(running)
	            .arg(running == 1 ? QString() : QStringLiteral("s"))
	            .arg(running == 1 ? QStringLiteral("is") : QStringLiteral("are"))) !=
	        QMessageBox::Yes) {
		event->ignore();
		return;
	}
	/* Those that write something, which ending with the window leaves half
	 * written. */
	QStringList writing;

	for (const QProcess *process : findChildren<QProcess *>(Qt::FindDirectChildrenOnly))
		if (process->state() != QProcess::NotRunning && process->property("work").isValid())
			writing << process->property("work").toString();
	if (!writing.isEmpty() &&
	    QMessageBox::question(this, QStringLiteral("Quit"),
	                          QStringLiteral("Not finished: %1. It ends with the window, half done. Quit?")
	                              .arg(writing.join(QStringLiteral(", ")))) != QMessageBox::Yes) {
		event->ignore();
		return;
	}
	event->accept();
}
