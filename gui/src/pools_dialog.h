/*
 * pools_dialog.h -- the core's pools and leases (project.md section 4.12):
 * each pool's capacity, what is held and what waits, each lease and when
 * it ends, with Reserve and Release, as a CI job's `hull reserve` and
 * `hull release` do them; and the members of the pool chosen -- boards,
 * slots and each place on its hosts -- a broken board put back with Fix,
 * as `hull board fix` does it. Read through `hull pool ls --json`, `hull
 * pool ls POOL --json` and `hull lease ls --json`, the CLI's interface for
 * scripts. And pools.conf changed from here, as `hull pool host` and
 * `hull pool remove` change it: a host added to a pool or changed, a
 * member or a pool taken out, the rest of the file as it was.
 */

#ifndef HULL_GUI_POOLS_DIALOG_H
#define HULL_GUI_POOLS_DIALOG_H

#include <QDialog>

class QLabel;
class QLineEdit;
class QPushButton;
class QSpinBox;
class QTimer;
class QTreeWidget;

class pools_dialog : public QDialog {
	Q_OBJECT

public:
	pools_dialog(const QString &hull_program, QWidget *parent = nullptr);

private:
	void reload();
	void act(const QStringList &arguments);
	void update_buttons();
	void reload_boards();
	void add_host();
	void remove_chosen(bool whole_pool);

	QString      hull;
	QTreeWidget *pools;
	QTreeWidget *leases;
	QTreeWidget *boards;
	QSpinBox    *count;
	QLineEdit   *span;
	QPushButton *reserve_button;
	QPushButton *release_button;
	QPushButton *fix_button;
	QPushButton *host_button;
	QPushButton *remove_button;
	QPushButton *remove_pool_button;
	QLabel      *said;
	QTimer      *poll;
	bool         busy = false;
};

#endif
