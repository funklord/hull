/*
 * game_browser.cpp -- see game_browser.h.
 */

#include "game_browser.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QTimer>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSettings>
#include <QSortFilterProxyModel>
#include <QSplitter>
#include <QStandardItemModel>
#include <QTreeView>
#include <QVBoxLayout>

#include <qtkit/qtkit_list.h>

#include "icons.h"

namespace {

enum column { title_column, console_column, region_column, size_column, file_column, columns };

enum role {
	path_role = Qt::UserRole,
	folder_role,      /* a folder, browsed into rather than chosen */
	kind_role,        /* game_info::kind_t */
	size_role,        /* bytes, for sorting */
};

/* At most these games listed: a folder of a whole No-Intro set is about
 * 5,200, and reads in half a second; only a search of subfolders from
 * too high up reaches this. */
constexpr int most_listed = 50000;
constexpr int most_recent = 8;

QSettings &settings()
{
	static QSettings stored(QStringLiteral("hull"), QStringLiteral("hull-gui"));

	return stored;
}

/* `path` as the user reads it: their home as ~. */
QString shown_path(const QString &path)
{
	const QString home = QDir::homePath();

	return path == home ? QStringLiteral("~")
	       : path.startsWith(home + QLatin1Char('/')) ? QLatin1Char('~') + path.mid(home.size())
	                                                   : path;
}

/* A path the user typed: ~ for their home, relative to it otherwise. */
QString typed_path(const QString &text)
{
	QString path = text.trimmed();

	if (path == QStringLiteral("~") || path.startsWith(QStringLiteral("~/")))
		path = QDir::homePath() + path.mid(1);
	return QDir(QDir::homePath()).absoluteFilePath(path);
}

QString human_size(qint64 bytes)
{
	if (bytes >= 1024 * 1024)
		return QStringLiteral("%1 MiB").arg(double(bytes) / (1024 * 1024), 0, 'f', 1);
	if (bytes >= 1024)
		return QStringLiteral("%1 KiB").arg((bytes + 1023) / 1024);
	return QStringLiteral("%1 bytes").arg(bytes);
}

QIcon kind_icon(game_info::kind_t kind)
{
	if (kind == game_info::mega_cd)
		return themed_icon(QStringLiteral("media-optical"), QStringLiteral("disc"));
	if (kind == game_info::apple2)
		return themed_icon(QStringLiteral("media-floppy"), QStringLiteral("computer"));
	return themed_icon(QStringLiteral("input-gaming"), QStringLiteral("game"));
}

/* What a game has kept beside it: its save (GAME.sav a NES's, GAME.srm a
 * cartridge's, GAME.brm a Mega CD's) and its snapshots (GAME.snapshots). */
QStringList kept_beside(const QString &path)
{
	const QFileInfo file(path);
	const QString   base = file.dir().filePath(file.completeBaseName());
	QStringList     kept;

	for (const char *ending : { ".sav", ".srm", ".brm" })
		if (QFileInfo(base + QLatin1String(ending)).isFile()) {
			kept << QStringLiteral("A saved game beside it (%1)").arg(file.completeBaseName() + QLatin1String(ending));
			break;
		}
	const QStringList states =
	    QDir(base + QStringLiteral(".snapshots")).entryList({ QStringLiteral("*.state") }, QDir::Files);
	if (!states.isEmpty())
		kept << (states.contains(QStringLiteral("hull-saved.state"))
		             ? QStringLiteral("Saved where it was stopped; %1 snapshot(s)").arg(states.size() - 1)
		             : QStringLiteral("%1 snapshot(s)").arg(states.size()));
	return kept;
}

} // namespace

/* The search and the console chosen, and folders before games whatever
 * the column sorted on. */
class game_filter : public QSortFilterProxyModel {
public:
	using QSortFilterProxyModel::QSortFilterProxyModel;

	void set(const QString &text, int kind)
	{
		words = text.simplified();
		only  = kind;
		invalidateFilter();
	}

protected:
	bool filterAcceptsRow(int row, const QModelIndex &parent) const override
	{
		const QModelIndex first = sourceModel()->index(row, title_column, parent);

		if (first.data(folder_role).toBool())
			return words.isEmpty() && only == game_info::none;
		if (only != game_info::none && first.data(kind_role).toInt() != only &&
		    !(only == game_info::mega_drive && first.data(kind_role).toInt() == game_info::sega_32x))
			return false;
		if (words.isEmpty())
			return true;
		for (const QString &word : words.split(QLatin1Char(' ')))
			if (!first.data().toString().contains(word, Qt::CaseInsensitive) &&
			    !sourceModel()->index(row, file_column, parent).data().toString().contains(word, Qt::CaseInsensitive))
				return false;
		return true;
	}

	bool lessThan(const QModelIndex &left, const QModelIndex &right) const override
	{
		const bool left_folder = left.siblingAtColumn(title_column).data(folder_role).toBool();
		const bool right_folder = right.siblingAtColumn(title_column).data(folder_role).toBool();

		/* Folders first in either order of the sort. */
		if (left_folder != right_folder)
			return sortOrder() == Qt::AscendingOrder ? left_folder : right_folder;
		if (left.column() == size_column)
			return left.data(size_role).toLongLong() < right.data(size_role).toLongLong();
		return QString::localeAwareCompare(left.data().toString(), right.data().toString()) < 0;
	}

private:
	QString words;
	int     only = game_info::none;
};

QStringList game_browser::recent_folders()
{
	return settings().value(QStringLiteral("games/recent")).toStringList();
}

game_browser::game_browser(const QString &folder_given, game_info::kind_t only, QWidget *parent)
    : QDialog(parent)
{
	setWindowTitle(tr("Choose a Game"));

	places = new QComboBox;
	places->setEditable(true);
	places->setInsertPolicy(QComboBox::NoInsert);
	places->setToolTip(tr("Where games are looked for: your recent game folders and the usual "
	                      "places; or type a folder and press Enter"));
	up = new QPushButton(themed_icon(QStringLiteral("go-up"), QStringLiteral("folder")), tr("&Up"));
	up->setAutoDefault(false);
	search = new QLineEdit;
	search->setObjectName(QStringLiteral("search"));
	search->setPlaceholderText(tr("Part of a title or file name"));
	search->setClearButtonEnabled(true);
	console = new QComboBox;
	console->setObjectName(QStringLiteral("console"));
	console->addItem(tr("All consoles"), int(game_info::none));
	console->addItem(QStringLiteral("NES"), int(game_info::nes));
	console->addItem(tr("Mega Drive and 32X"), int(game_info::mega_drive));
	console->addItem(QStringLiteral("32X"), int(game_info::sega_32x));
	console->addItem(QStringLiteral("Mega CD"), int(game_info::mega_cd));
	console->addItem(QStringLiteral("Apple II"), int(game_info::apple2));
	console->setCurrentIndex(qMax(0, console->findData(int(only))));
	deep = new QCheckBox(tr("Include sub&folders"));

	reader = new QTimer(this);
	reader->setSingleShot(true);
	reader->setInterval(0);
	connect(reader, &QTimer::timeout, this, &game_browser::read_some);
	model = new QStandardItemModel(0, columns, this);
	model->setHorizontalHeaderLabels({ tr("Title"), tr("Console"), tr("Region"), tr("Size"), tr("File") });
	filter = new game_filter(this);
	filter->setSourceModel(model);
	filter->setSortCaseSensitivity(Qt::CaseInsensitive);
	list = new QTreeView;
	list->setModel(filter);
	list->setRootIsDecorated(false);
	list->setUniformRowHeights(true);
	list->setAllColumnsShowFocus(true);
	list->setSortingEnabled(true);
	list->sortByColumn(title_column, Qt::AscendingOrder);
	list->setEditTriggers(QAbstractItemView::NoEditTriggers);
	list->header()->setStretchLastSection(true);

	title = new QLabel;
	title->setWordWrap(true);
	{
		QFont big = title->font();

		big.setBold(true);
		big.setPointSizeF(big.pointSizeF() * 1.3);
		title->setFont(big);
	}
	details = new QLabel;
	details->setWordWrap(true);
	details->setTextFormat(Qt::RichText);
	details->setAlignment(Qt::AlignTop | Qt::AlignLeft);
	details->setTextInteractionFlags(Qt::TextSelectableByMouse);
	status = new QLabel;

	buttons = new QDialogButtonBox(QDialogButtonBox::Open | QDialogButtonBox::Cancel);
	buttons->button(QDialogButtonBox::Open)->setText(tr("&Choose"));
	/* Enter is the list's: a folder opened, a game chosen -- never a
	 * default button's as well, which would take the next row too. */
	for (QAbstractButton *b : buttons->buttons())
		if (auto *push = qobject_cast<QPushButton *>(b))
			push->setAutoDefault(false);
	connect(buttons, &QDialogButtonBox::accepted, this, &game_browser::accept);
	connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);

	auto *where = new QHBoxLayout;
	where->addWidget(new QLabel(tr("Look &in:")));
	qobject_cast<QLabel *>(where->itemAt(0)->widget())->setBuddy(places);
	where->addWidget(places, 1);
	where->addWidget(up);
	/* A desktop's own folder dialog where there is a desktop; under
	 * hull-tui the list browses folders itself. */
	if (QGuiApplication::platformName() != QStringLiteral("offscreen") &&
	    QGuiApplication::platformName() != QStringLiteral("qtty")) {
		auto *other = new QPushButton(themed_icon(QStringLiteral("folder-open"), QStringLiteral("folder")),
		                              tr("Other &Folder..."));

		other->setAutoDefault(false);
		connect(other, &QPushButton::clicked, this, [this]() {
			const QString chosen = QFileDialog::getExistingDirectory(this, tr("Folder of Games"), current);

			if (!chosen.isEmpty())
				open_folder(chosen);
		});
		where->addWidget(other);
	}
	auto *find = new QHBoxLayout;
	auto *search_label = new QLabel(tr("&Search:"));
	auto *console_label = new QLabel(tr("C&onsole:"));

	search_label->setBuddy(search);
	console_label->setBuddy(console);
	find->addWidget(search_label);
	find->addWidget(search, 1);
	find->addWidget(console_label);
	find->addWidget(console);
	find->addWidget(deep);

	auto *about = new QWidget;
	auto *about_layout = new QVBoxLayout(about);

	about_layout->addWidget(title);
	about_layout->addWidget(details, 1);
	auto *split = new QSplitter;

	split->addWidget(list);
	split->addWidget(about);
	split->setStretchFactor(0, 3);
	split->setStretchFactor(1, 1);
	split->setSizes({ 640, 300 });
	about->setMinimumWidth(220);

	auto *layout = new QVBoxLayout(this);

	layout->addLayout(where);
	layout->addLayout(find);
	layout->addWidget(split, 1);
	auto *bottom = new QHBoxLayout;

	bottom->addWidget(status, 1);
	bottom->addWidget(buttons);
	layout->addLayout(bottom);
	resize(960, 560);

	connect(up, &QPushButton::clicked, this, [this]() {
		QDir dir(current);

		if (dir.cdUp())
			open_folder(dir.absolutePath());
	});
	connect(places, &QComboBox::activated, this, [this](int i) {
		const QString path = places->itemData(i).toString();

		open_folder(path.isEmpty() ? typed_path(places->itemText(i)) : path);
	});
	connect(places->lineEdit(), &QLineEdit::returnPressed, this,
	        [this]() { open_folder(typed_path(places->currentText())); });
	connect(search, &QLineEdit::textChanged, this, [this]() {
		filter->set(search->text(), console->currentData().toInt());
		say_count();
		selected();
	});
	/* Down in the search goes into the list, to the row chosen or the
	 * first found; Return chooses that row, a game or a folder. */
	qtkit_find_by_keys(search, list, [this](const QModelIndex &row) {
		list->setCurrentIndex(row);
		accept();
	});
	connect(console, &QComboBox::currentIndexChanged, this, [this]() {
		filter->set(search->text(), console->currentData().toInt());
		say_count();
		selected();
	});
	connect(deep, &QCheckBox::toggled, this, [this]() { open_folder(current); });
	connect(list->selectionModel(), &QItemSelectionModel::currentChanged, this, &game_browser::selected);
	connect(list, &QTreeView::activated, this, &game_browser::activated);

	QString start = folder_given;

	if (start.isEmpty() && !recent_folders().isEmpty())
		start = recent_folders().first();
	if (start.isEmpty() || !QFileInfo(start).isDir())
		start = QDir::homePath();
	open_folder(start);
	list->setFocus();
}

void game_browser::fill_places()
{
	const QString home = QDir::homePath();
	QStringList   paths = recent_folders();

	/* Where games usually are, those that exist. */
	for (const QString &place : { home + QStringLiteral("/Games"), home + QStringLiteral("/games"),
	                              home + QStringLiteral("/ROMs"), home + QStringLiteral("/roms"),
	                              home + QStringLiteral("/.config/retroarch/downloads"),
	                              home + QStringLiteral("/Downloads"), home })
		if (QFileInfo(place).isDir())
			paths << place;
	if (!paths.contains(current))
		paths.prepend(current);
	paths.removeDuplicates();
	const QSignalBlocker quiet(places);

	places->clear();
	for (const QString &path : paths)
		places->addItem(themed_icon(QStringLiteral("folder"), QStringLiteral("folder")), shown_path(path), path);
	places->setCurrentIndex(places->findData(current));
}

/* A game's row: its title and what it is, its path kept for the
 * choosing. */
static QList<QStandardItem *> game_row(const QString &path, const game_info &game, const QString &file_shown)
{
	QList<QStandardItem *> row;

	for (int c = 0; c < columns; c++)
		row << new QStandardItem;
	row[title_column]->setText(game.title);
	row[title_column]->setIcon(kind_icon(game.kind));
	row[title_column]->setData(path, path_role);
	row[title_column]->setData(int(game.kind), kind_role);
	row[console_column]->setText(game.console());
	row[region_column]->setText(game.region);
	row[size_column]->setText(human_size(game.size));
	row[size_column]->setData(game.size, size_role);
	row[size_column]->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
	row[file_column]->setText(file_shown);
	return row;
}

void game_browser::open_folder(const QString &path)
{
	const QFileInfo info(path);

	if (!info.isDir()) {
		status->setText(tr("%1 is not a folder").arg(shown_path(path)));
		return;
	}
	current = info.absoluteFilePath();
	fill_places();
	up->setEnabled(!QDir(current).isRoot());
	model->removeRows(0, model->rowCount());
	pending.clear();
	listed_games = 0;
	more_games = false;
	/* Its folders now, its games read a batch at a time: a folder of
	 * thousands of zips stays a window that answers, saying how far it
	 * has got. */
	if (deep->isChecked()) {
		QDirIterator walk(current, game_name_filters(), QDir::Files | QDir::Readable, QDirIterator::Subdirectories);

		while (walk.hasNext() && pending.size() < 4 * most_listed)
			pending << walk.next();
	} else {
		const QDir dir(current);

		for (const QFileInfo &sub : dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Readable)) {
			QList<QStandardItem *> row;

			for (int c = 0; c < columns; c++)
				row << new QStandardItem;
			row[title_column]->setText(sub.fileName());
			row[title_column]->setIcon(themed_icon(QStringLiteral("folder"), QStringLiteral("folder")));
			row[title_column]->setData(sub.absoluteFilePath(), path_role);
			row[title_column]->setData(true, folder_role);
			row[console_column]->setText(tr("Folder"));
			row[file_column]->setText(sub.fileName() + QLatin1Char('/'));
			model->appendRow(row);
		}
		for (const QFileInfo &file : dir.entryInfoList(game_name_filters(), QDir::Files | QDir::Readable, QDir::Name))
			pending << file.absoluteFilePath();
	}
	filter->setDynamicSortFilter(false);
	if (pending.isEmpty())
		finish_reading();
	else
		read_some();
}

void game_browser::read_some()
{
	QElapsedTimer spent;

	spent.start();
	/* As many as a fiftieth of a second reads, then the window again. */
	while (!pending.isEmpty() && spent.elapsed() < 20) {
		const QString   file = pending.takeFirst();
		const game_info game = read_game(file);

		if (game.kind == game_info::none)
			continue;
		if (listed_games == most_listed) {
			more_games = true;
			pending.clear();
			break;
		}
		model->appendRow(game_row(file, game, QDir(current).relativeFilePath(file)));
		listed_games++;
	}
	if (pending.isEmpty()) {
		finish_reading();
		return;
	}
	status->setText(tr("Reading games: %1 found, %2 files to go").arg(listed_games).arg(pending.size()));
	reader->start();
}

void game_browser::finish_reading()
{
	filter->setDynamicSortFilter(true);
	filter->set(search->text(), console->currentData().toInt());
	list->sortByColumn(list->header()->sortIndicatorSection(), list->header()->sortIndicatorOrder());
	for (int c = 0; c < file_column; c++)
		list->resizeColumnToContents(c);
	say_count();
	/* The first game chosen, so Enter plays it and the details show. */
	if (!current_row().isValid() || current_row().data(folder_role).toBool())
		for (int r = 0; r < filter->rowCount(); r++)
			if (!filter->index(r, 0).data(folder_role).toBool()) {
				list->setCurrentIndex(filter->index(r, 0));
				break;
			}
	selected();
}

/* How many games there are, and how many the search and console show. */
void game_browser::say_count()
{
	if (!pending.isEmpty())
		return;
	int shown_games = 0;

	for (int r = 0; r < filter->rowCount(); r++)
		shown_games += !filter->index(r, 0).data(folder_role).toBool();
	if (listed_games == 0)
		status->setText(tr("No games here that hull plays: NES, Mega Drive, 32X, Mega CD or Apple II"));
	else if (more_games)
		status->setText(tr("The first %1 games under this folder; search a folder further down").arg(most_listed));
	else if (shown_games < listed_games)
		status->setText(tr("%1 of %n game(s) shown", nullptr, listed_games).arg(shown_games));
	else
		status->setText(tr("%n game(s)", nullptr, listed_games));
}

int game_browser::shown() const
{
	return filter->rowCount();
}

QModelIndex game_browser::current_row() const
{
	const QModelIndex at = list->currentIndex();

	return at.isValid() ? at.siblingAtColumn(title_column) : QModelIndex();
}

void game_browser::selected()
{
	const QModelIndex row = current_row();
	const bool        game = row.isValid() && !row.data(folder_role).toBool();

	buttons->button(QDialogButtonBox::Open)->setEnabled(game);
	if (!row.isValid()) {
		title->clear();
		details->clear();
		return;
	}
	if (row.data(folder_role).toBool()) {
		title->setText(row.data().toString());
		details->setText(tr("A folder: Enter or a double click opens it."));
		return;
	}
	const QString   path = row.data(path_role).toString();
	const game_info info = read_game(path);
	QString         html = QStringLiteral("<p><b>%1</b>%2</p><p>").arg(info.console().toHtmlEscaped(),
	                                      info.region.isEmpty() ? QString()
	                                                            : QStringLiteral(", ") + info.region.toHtmlEscaped());

	for (const QString &line : info.details)
		html += line.toHtmlEscaped() + QStringLiteral("<br>");
	html += QStringLiteral("</p>");
	const QStringList kept = kept_beside(path);

	if (!kept.isEmpty()) {
		QStringList lines;

		for (const QString &line : kept)
			lines << line.toHtmlEscaped();
		html += QStringLiteral("<p>") + lines.join(QStringLiteral("<br>")) + QStringLiteral("</p>");
	}
	html += QStringLiteral("<p><small>%1<br>in %2</small></p>")
	            .arg(QFileInfo(path).fileName().toHtmlEscaped(), shown_path(QFileInfo(path).absolutePath()).toHtmlEscaped());
	title->setText(info.title);
	details->setText(html);
}

void game_browser::activated(const QModelIndex &)
{
	accept();
}

/* Choose: a folder is opened, a game is the answer. */
void game_browser::accept()
{
	const QModelIndex row = current_row();

	if (!row.isValid())
		return;
	if (row.data(folder_role).toBool()) {
		open_folder(row.data(path_role).toString());
		return;
	}
	chosen_path = row.data(path_role).toString();
	chosen_game = read_game(chosen_path);
	if (chosen_game.kind == game_info::none)
		return;
	/* Its folder first among the recent ones, kept for next time. */
	QStringList recent = recent_folders();
	const QString folder_of = QFileInfo(chosen_path).absolutePath();

	recent.removeAll(folder_of);
	recent.prepend(folder_of);
	while (recent.size() > most_recent)
		recent.removeLast();
	settings().setValue(QStringLiteral("games/recent"), recent);
	QDialog::accept();
}
