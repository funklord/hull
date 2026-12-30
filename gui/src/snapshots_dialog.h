/*
 * snapshots_dialog.h -- a pc machine's snapshots, as VirtualBox's
 * Snapshots pane keeps a machine's: each name and when it was taken, with
 * Take, Restore and Delete. The disks are the machine's files, so the
 * window runs the CLI's `hull snapshot` on its hull.conf, as the user
 * would, one command at a time -- or on its id while it runs, its memory
 * then kept too.
 */

#ifndef HULL_GUI_SNAPSHOTS_DIALOG_H
#define HULL_GUI_SNAPSHOTS_DIALOG_H

#include <QDialog>

class QPlainTextEdit;
class QProcess;
class QPushButton;
class QTreeWidget;

class snapshots_dialog : public QDialog {
	Q_OBJECT

public:
	/* `running`, the machine's id where it runs: its snapshots are then
	 * taken, restored and deleted on it, its memory with its disks.
	 * `played`, a console or an Apple II: a snapshot is its whole state,
	 * kept beside its game, and is taken only while it runs. */
	snapshots_dialog(const QString &hull_program, const QString &file, const QString &title,
	                 const QString &running = QString(), bool played = false,
	                 QWidget *parent = nullptr);
	/* Held while a command runs, and done as it ends: closed under a
	 * restore, the window would end it between two disks. */
	void done(int result) override;

private:
	void ended();
	void reload();
	void run(const QStringList &arguments);
	void selected_changed();

	QString         hull;
	QString         file;
	QString         target;   /* the file, or the running machine's id */
	bool            played;
	QTreeWidget    *list;
	QPlainTextEdit *log;
	QPushButton    *take_button;
	QPushButton    *restore_button;
	QPushButton    *delete_button;
	QProcess       *busy = nullptr;
	bool            closing = false;  /* asked to close while busy */
};

#endif
