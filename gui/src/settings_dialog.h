/*
 * settings_dialog.h -- Settings, as VirtualBox's: a machine's hardware on
 * its pages -- System, Display, Storage, Audio, Network, Shared Folders,
 * those it has nothing on left out -- written back into its hull.conf in
 * place. Each field
 * offers Default, which follows the spec's default and is written as the
 * key's absence; only what was changed is written, so a choice the file
 * did not make stays unmade (working-practice.md, a config file records
 * choices). Comments and layout are kept (spec_with, machine_list.h).
 */

#ifndef HULL_GUI_SETTINGS_DIALOG_H
#define HULL_GUI_SETTINGS_DIALOG_H

#include <QDialog>
#include <QList>
#include <QMap>
#include <QStringList>

#include <functional>

class QComboBox;
class QFormLayout;
class QLabel;
class QListWidget;
class QPushButton;
class QTabWidget;

class settings_dialog : public QDialog {
	Q_OBJECT

public:
	/* `file`'s machine; `pc` whether it is the pc class, which adds its
	 * card, sound and pointer; `hull` the CLI whose planner a change is
	 * checked by before it is written. */
	settings_dialog(const QString &file, bool pc, const QString &hull, QWidget *parent = nullptr);

	/* Whether the file was opened as one machine; else `problem()` says why. */
	bool usable() const { return ok; }
	QString problem() const { return why; }

	void accept() override;

private:
	struct field {
		QStringList path;
		QComboBox  *box;
		QString     was;      /* the value as the file wrote it, "" for none */
		bool        quoted;   /* a string in the file, "2G" */
		bool        words = false;  /* strings, shown as a shell line: (command ...) */
		QString     shown;    /* for words, the line first shown */
	};

	/* The page `title` the rows after it go on, as VirtualBox's Settings
	 * groups them: System, Display, Storage, Audio, Network, Serial
	 * Ports, Shared Folders. */
	void page(const QString &title);
	void add(const QString &label, const QStringList &path, const QStringList &choices,
	         bool editable, bool quoted, bool words = false);
	/* A form of records, `key`'s -- (media ...), (ports ...), (volumes
	 * ...) -- listed one a line as `describe` says, with `adds` and a
	 * Remove beside it; written back whole where the list changed. */
	QListWidget *record_list(const QString &label, const QString &key,
	                         const std::function<QString(const QString &)> &describe,
	                         const QList<QPushButton *> &adds, bool atoms = false);
	void         add_record(QListWidget *list, const QString &record, const QString &shown);
	QString      folder_path(const QString &chosen);
	void add_medium(const QString &type);
	void add_storage(const QString &type);
	void resize_medium();
	void add_port();
	void add_folder();
	void add_variable();
	void add_line();

	QString      file;
	QString      text;
	QString      hull;
	QTabWidget  *pages = nullptr;
	QFormLayout *form = nullptr;      /* the page being filled */
	QList<field> fields;
	struct records {
		QString      key;
		QListWidget *list;
		QStringList  was;
	};
	QList<records> lists;
	QListWidget   *media = nullptr;    /* a pc's disks and discs */
	QMap<QString, qint64>  resizes;    /* a disk's path, and the bytes it grows to on OK */
	QMap<QString, QString> formats;    /* and its format, as qemu-img named it */
	QMap<QString, qint64>  creates;    /* a vm's new flash or eMMC image, made this large on OK */
	QListWidget   *ports = nullptr;    /* its forwarded ports */
	QListWidget   *env = nullptr;      /* its environment, NAME=value */
	QListWidget   *folders = nullptr;  /* its shared folders, (volumes ...) */
	QListWidget   *lines = nullptr;    /* its serial lines, (lines ...) */
	QLabel      *error;
	bool         ok = false;
	QString      why;
};

#endif
