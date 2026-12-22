/*
 * new_machine_dialog.h -- New: a machine's few common keys asked for, and
 * its hull.conf written into a directory, as VirtualBox's New writes a
 * machine's settings. What it does not ask, the spec's defaults decide,
 * and the file is plain text for anything more.
 */

#ifndef HULL_GUI_NEW_MACHINE_DIALOG_H
#define HULL_GUI_NEW_MACHINE_DIALOG_H

#include <QDialog>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QSpinBox;

class new_machine_dialog : public QDialog {
	Q_OBJECT

public:
	/* `images`, the store's refs, offered as sources beside a directory;
	 * `source`, where given, chosen; `hull` the CLI whose planner a file is
	 * checked by before it is kept. */
	new_machine_dialog(const QString &hull, const QStringList &images,
	                   const QString &source = QString(), QWidget *parent = nullptr);

	/* The hull.conf written, once accepted; or, for an unattended
	 * install, the install.conf `hull setup windows` or `hull setup
	 * reactos` wrote beside its machine.conf, the window's to start. */
	QString written() const { return file; }

	/* The system written() installs unattended, to start at once --
	 * "Windows" or "ReactOS" -- or empty for a plain hull.conf. */
	QString installs() const { return installed_system; }

	void accept() override;
	/* A game's file, chosen before the dialog opens (Play a Game, a ROM
	 * dropped on the window): its backend, game and name filled in. */
	void set_game(const QString &path);

private:
	/* The library (game_browser.h), its choice put in the Game row. */
	void choose_game();
	/* `image` fetched into the store, once the user agrees, its progress
	 * shown; whether the store has it now. */
	bool pull(const QString &image);
	/* MicroPython for the board chosen, fetched by `hull esp fetch
	 * micropython CHIP` under a progress dialog, its image the firmware. */
	void fetch_micropython();

	/* What `hull setup` installs from the rows as they stand: "windows"
	 * or "reactos", or empty where it offers nothing. */
	QString unattended_kind() const;

	QString    hull;
	QLineEdit *name;
	QLineEdit *folder;
	QComboBox *source;
	QComboBox *backend;
	QLineEdit *command;
	QLineEdit *memory;
	QSpinBox  *cpus;
	QCheckBox *overlay;
	QCheckBox *ssh;
	QComboBox *screen;
	QComboBox *gpu;
	QCheckBox *sound;
	QLineEdit *installer;
	QWidget   *installer_row;
	QLineEdit *game;          /* a console's ROM or disc, its file */
	QWidget   *game_row;
	QCheckBox *copy_game;     /* kept in the machine's folder, its saves beside it */
	QLabel    *game_about;    /* the game's title and console, read from it */
	QComboBox *board;         /* a microcontroller board's name (boards.h) */
	QLineEdit *firmware;      /* its firmware, the image it boots */
	QWidget   *firmware_row;
	QPushButton *micropython;  /* offered for the chips MicroPython is fetched for */
	QLineEdit *floppy;        /* an Apple II's disk image */
	QWidget   *floppy_row;
	QComboBox *guest;
	bool       guest_chosen = false;  /* the user picked a guest: not read off the disc */
	QSpinBox  *disk;
	QCheckBox *unattended;
	QLineEdit *account;
	QLineEdit *drivers;
	QString    installed_system;
	QLabel    *problem;
	QString    file;
};

#endif
