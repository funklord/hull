/*
 * runs_dialog.h -- the Runs window: what runs, whose it is and how the
 * last runs ended, from `hull runs --json` here and on each other host
 * named (project.md section 4.14). Grouped by a label the runs carry, so
 * by session or by tree, or by host. Nothing is asked while it is closed.
 */

#ifndef HULL_GUI_RUNS_DIALOG_H
#define HULL_GUI_RUNS_DIALOG_H

#include <QDialog>
#include <QHash>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>

class QComboBox;
class QLabel;
class QLineEdit;
class QProcess;
class QPushButton;
class QTimer;
class QTreeWidget;

class runs_dialog : public QDialog {
	Q_OBJECT

public:
	runs_dialog(const QString &hull_program, QWidget *parent = nullptr);
	~runs_dialog() override;

private:
	/* One run of `hull runs --json`. */
	struct run {
		QString                host;     /* "" this one, else the ssh:// URL */
		QString                id, why, command, pool;
		double                 cpu = 0, peak = 0;   /* seconds and bytes, 0 unmeasured */
		double                 disk = 0, disk_of = 0;   /* of its scratch, 0 without one */
		bool                   running = false;
		qint64                 started = 0, ended = 0;
		int                    status = 0;
		QMap<QString, QString> labels;
	};

	QStringList hosts() const;
	void        reload();
	void        answered(const QString &host, QProcess *asked);
	void        show_runs();
	void        stop_chosen();
	void        show_output();
	qint64      usual(const run &r) const;
	static QString what(const run &r);

	QString                   hull;
	QTreeWidget              *tree;
	QComboBox                *group;
	QLineEdit                *others;
	QLabel                   *summary;
	QPushButton              *stop_button;
	QPushButton              *output_button;
	QTimer                   *poll;
	QHash<QString, QProcess *> asking;         /* a question under way, by its host */
	QHash<QString, QList<run>> runs;           /* the last answer, by its host */
	QHash<QString, QString>    silent;         /* a host that did not answer, and its words */
};

#endif
