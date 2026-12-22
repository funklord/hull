/*
 * main_window.h -- hull's manager window: the machines on the left, what
 * the selected one is on the right, and what can be done to it above, in
 * the shape VirtualBox's manager taught people to expect.
 *
 * The same QWidgets are the TUI under qtty (main.cpp): nothing here may
 * depend on pixels, icons or a mouse.
 */

#ifndef HULL_GUI_MAIN_WINDOW_H
#define HULL_GUI_MAIN_WINDOW_H

#include <QHash>
#include <QMainWindow>
#include <QPointer>

#include "core_link.h"
#include "machine_list.h"

class QAction;
class QComboBox;
class QLineEdit;
class QLabel;
class QPlainTextEdit;
class QProcess;
class askpass_server;
class QTabWidget;
class QTimer;
class QTreeWidget;
class QTreeWidgetItem;

class main_window : public QMainWindow {
	Q_OBJECT

public:
	explicit main_window(const QString &hull_program, QWidget *parent = nullptr);
	~main_window() override;

	/* The names `file`'s rows take: { "" } for a file of one machine, else
	 * each of a (machines ...) file's. */
	QStringList machine_names(const QString &file) const;

	/* Add `file` (and `name` of its machines) to the list, saved. */
	void add_machine(const QString &file, const QString &name);

	/* The tab named `name`, its mnemonic aside, shown; false where none is. */
	bool show_tab(const QString &name);

	/* The machine `id` selected once the list holds it, for a picture. */
	void select_machine(const QString &id) { wanted = id; }

	/* Ask the core what it holds now; `after` runs once it has answered. */
	/* Whether another host has yet to say what it holds, or that it cannot. */
	bool asking_hosts() const;
	void refresh(std::function<void()> after = nullptr);

protected:
	void closeEvent(QCloseEvent *event) override;
	/* A game's file dropped on the window: New for it, ready to play. */
	void dragEnterEvent(QDragEnterEvent *event) override;
	void dropEvent(QDropEvent *event) override;

private:
	/* Where a run's secret asks for a passphrase (askpass.h). */
	askpass_server *asker = nullptr;

	/* Unattended installs started here, by their install.conf, each to
	 * the system it installs ("Windows", "ReactOS"): one that ends 0 has
	 * its machine.conf made the folder's hull.conf. */
	QHash<QString, QString> installing;
	void                    finish_install(const QString &install);

	/* One row: an added machine, a machine the core holds, or both. */
	struct row {
		added_machine added;       /* file empty where only the core has it */
		QString       host;        /* another host's, ssh://..., "" the window's own core's */
		QString       id;          /* the run's id, by the CLI's rule */
		QString       resolved;    /* `hull plan --resolved`'s line */
		QString       explain;     /* `hull plan --explain`'s, or why not */
		machine_row   held;        /* as the core lists it */
		bool          is_held = false;
		QProcess     *run = nullptr;  /* `hull run` started here */
		QByteArray    output;      /* what that run said */
		QStringList   accepted;    /* --accept tokens agreed to here, this session */
		bool          saved = false;  /* a pc whose disk holds Save State's hull-saved */
	};

	void build_actions();
	void rebuild();
	void selected_changed();
	void update_actions();
	void show_details();
	void show_output();
	void plan_of(int index);
	/* `file`'s one unnamed row made a row for each of `names`, saved. */
	void split_rows(const QString &file, const QStringList &names);
	void saved_of(const QString &file);
	static bool is_pc(const row &r);
	static bool is_played(const row &r);
	int  current() const;
	void start();
	void stop();
	void kill_machine();
	void save_state();
	void pause_machine(bool paused);
	void open_terminal();
	void open_screen();
	void update_screen_tab();
	void commit_machine();
	void change_medium();
	void insert_ctrl_alt_del();
	void take_screenshot();
	void cut_power();
	void install_app();
	void run_for(const QStringList &arguments, const QString &done, const QString &input = QString());
	void edit_spec();
	void edit_settings();
	void remove_machine();
	void clone_machine();
	void power_off(const QString &id, const QString &host);
	void refresh_hosts(bool again);
	void show_core_state();
	void ask_hosts();
	void open_host();
	void export_appliance();
	void show_snapshots();
	void ask_add();
	void ask_import();
	void ask_new(const QString &source = QString());
	/* Play a Game: one chosen from the library (or `path`, given), a
	 * machine made for it by New, filled in, then started. */
	void ask_game(const QString &path = QString());
	void show_images();
	void say(const QString &text);
	void follow_logs();
	void ask_stats();
	QWidget *build_network();
	void     ask_ports();
	void     segment_act(const QString &verb, const QStringList &words);

	QString         hull;
	QList<row>      rows;
	QTreeWidget    *tree;
	QTabWidget     *tabs;
	QWidget        *screen_tab;   /* the selected machine's screen, here */
	QLabel         *screen_note;  /* what the tab says when it shows none */
	QPointer<QWidget> embedded;  /* the screen in it, while shown: a machine's or a phone's */
	QString         embedded_id;
	QString         wanted;       /* select_machine()'s, until it is listed */
	QPlainTextEdit *details;
	QPlainTextEdit *output;
	QPlainTextEdit *usage;
	QWidget        *network;
	QTreeWidget    *ports;
	QLabel         *network_note;
	QComboBox      *segment_verb;
	QComboBox      *segment_target;
	QComboBox      *segment_way;
	QLineEdit      *segment_words;
	int             ports_pending = 0;
	QLabel         *core_state;
	QString         core_says;      /* of the window's own core */
	struct host_state {
		core_request *asking = nullptr;
		bool          answered = false;
		int           machines = 0;
		QString       silent;       /* why it did not answer */
		qint64        again = 0;    /* when one that did not is asked next */
	};
	QHash<QString, host_state> hosts;
	QTimer         *poll;
	QAction        *new_action;
	QAction        *game_action;
	QAction        *add_action;
	QAction        *import_action;
	QAction        *export_action;
	QAction        *save_action;
	QAction        *snapshots_action;
	QAction        *remove_action;
	QAction        *clone_action;
	QAction        *start_action;
	QAction        *stop_action;
	QAction        *kill_action;
	QAction        *cut_action;
	QAction        *pause_action;
	QAction        *resume_action;
	QAction        *refresh_action;
	QAction        *host_action;
	QAction        *terminal_action;
	QAction        *commit_action;
	QAction        *medium_action;
	QAction        *keys_action;
	QAction        *screenshot_action;
	QAction        *install_action;
	QAction        *parts_action;
	QAction        *cuts_action;   /* Power Cuts: hull cuts on a board's file */
	QAction        *fleet_action;  /* Fleet: hull fleet on a board's file */
	QAction        *screen_action;
	QAction        *edit_action;
	QAction        *settings_action;
	core_request   *logs = nullptr;    /* following the selected machine's */
	QString         logs_of;
	bool            listing = false;
	qint64          last_cpu = -1;
	qint64          last_at = 0;
};

#endif
