/* game_browser.h -- a game chosen from a library rather than a file
 * dialog: a folder's games listed by their own titles (game_info.h), with
 * their console, region and size, searched and sorted, a game's details
 * beside the list, and folders browsed in place. It is made of the same
 * widgets as the window, so it is drawn under hull-tui on a terminal too,
 * where a desktop's file dialog is not; the folders it was last used in
 * are kept, so the next game is a click away. */

#ifndef HULL_GUI_GAME_BROWSER_H
#define HULL_GUI_GAME_BROWSER_H

#include <QDialog>
#include <QString>

#include "game_info.h"

class QCheckBox;
class QComboBox;
class QDialogButtonBox;
class QLabel;
class QLineEdit;
class QModelIndex;
class QPushButton;
class QStandardItemModel;
class QTimer;
class QTreeView;
class game_filter;

class game_browser : public QDialog {
	Q_OBJECT

public:
	/* Opened in `folder` (the one last used, else the first of the places
	 * that has games); `only` a console's games, or none for all. */
	explicit game_browser(const QString &folder = QString(), game_info::kind_t only = game_info::none,
	                      QWidget *parent = nullptr);

	/* The game chosen, once accepted. */
	QString   chosen() const { return chosen_path; }
	game_info chosen_info() const { return chosen_game; }
	/* The folder shown, for tests. */
	QString   folder() const { return current; }
	/* Rows shown after the search and console filter, folders included. */
	int       shown() const;
	/* Whether the folder's games are all read, for tests. */
	bool      loaded() const { return pending.isEmpty(); }

	void accept() override;

	/* The folders a game was chosen from, newest first, kept between runs. */
	static QStringList recent_folders();

public slots:
	/* `path` listed, its games read. */
	void open_folder(const QString &path);

private:
	void fill_places();
	/* A batch of the folder's files read, their games listed. */
	void read_some();
	void finish_reading();
	void say_count();
	void selected();
	void activated(const QModelIndex &index);
	QModelIndex current_row() const;

	QComboBox          *places;
	QPushButton        *up;
	QLineEdit          *search;
	QComboBox          *console;
	QCheckBox          *deep;
	QTreeView          *list;
	QStandardItemModel *model;
	game_filter        *filter;
	QLabel             *title;
	QLabel             *details;
	QLabel             *status;
	QDialogButtonBox   *buttons;
	QString             current;
	QStringList         pending;          /* files still to read, in this folder */
	int                 listed_games = 0;
	bool                more_games = false;
	QTimer             *reader;
	QString             chosen_path;
	game_info           chosen_game;
};

#endif
