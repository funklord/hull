/*
 * power_dialog.h -- a board's file run over and over, its power taken
 * away (project.md, Microcontroller boards), the runs shown as they come
 * and the counts at the end:
 *
 *   Power Cuts, `hull cuts`: once for each operation on its flash, the
 *   power cut in it, and what each run booted;
 *   Fleet, `hull fleet`: once for each unit of a fleet, each its own seed,
 *   a life, then its supply cycled, and whether it came up.
 *
 * Stop stops the run under way, its machine and its spec with it.
 */

#ifndef HULL_GUI_POWER_DIALOG_H
#define HULL_GUI_POWER_DIALOG_H

#include <QDialog>
#include <QStringList>

class QLabel;
class QLineEdit;
class QProcess;
class QPushButton;
class QSpinBox;
class QTableWidget;
class QTreeWidget;

class power_dialog : public QDialog {
	Q_OBJECT

public:
	enum kind { cuts, fleet };

	/* `file`, a board's hull.conf; `hull` the CLI that runs it. */
	power_dialog(kind what, const QString &hull_program, const QString &file, QWidget *parent = nullptr);
	~power_dialog() override;

	/* The CLI's arguments from the rows as they stand, or empty with
	 * `why` said where they cannot make a run. For tests. */
	QStringList arguments(QString *why) const;

	void done(int result) override;

private:
	void start();
	void stop();
	void take_output();

	kind          what;
	QString       hull;
	QString       file;
	QTableWidget *boots = nullptr;  /* cuts: a name and a pattern a row */
	QSpinBox     *from = nullptr;   /* cuts: the first cut; fleet: the first seed */
	QSpinBox     *to = nullptr;     /* cuts: 0, until the board has no more */
	QSpinBox     *every = nullptr;
	QSpinBox     *units = nullptr;  /* fleet */
	QSpinBox     *life = nullptr;   /* fleet: seconds before its supply is cycled */
	QLineEdit    *alive = nullptr;  /* fleet: the line a unit that is up says */
	QSpinBox     *after;            /* seconds a run is given after its cut or cycle */
	QTreeWidget  *results;
	QLabel       *summary;
	QPushButton  *start_button;
	QPushButton  *stop_button;
	QProcess     *process = nullptr;
	QByteArray    pending;          /* output not yet a whole line */
};

#endif
