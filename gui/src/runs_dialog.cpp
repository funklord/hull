/*
 * runs_dialog.cpp -- see runs_dialog.h.
 */

#include "runs_dialog.h"

#include <QComboBox>
#include <QDateTime>
#include <QDialogButtonBox>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProcess>
#include <QPushButton>
#include <QSettings>
#include <QSignalBlocker>
#include <QTimer>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <algorithm>

/* Seconds as `hull runs` prints them: 9s, 4m05s, 2h10m, 3d04h. */
static QString span_text(qint64 s)
{
	const auto two = [](qint64 n) { return QStringLiteral("%1").arg(n, 2, 10, QLatin1Char('0')); };

	s = qMax<qint64>(s, 0);
	if (s < 60)
		return QStringLiteral("%1s").arg(s);
	if (s < 3600)
		return QStringLiteral("%1m%2s").arg(s / 60).arg(two(s % 60));
	if (s < 86400)
		return QStringLiteral("%1h%2m").arg(s / 3600).arg(two(s / 60 % 60));
	return QStringLiteral("%1d%2h").arg(s / 86400).arg(two(s / 3600 % 24));
}

/* hull-gui's own settings, where its list of machines is. */
static QSettings &stored()
{
	static QSettings settings(QStringLiteral("hull"), QStringLiteral("hull-gui"));

	return settings;
}

static QString host_name(const QString &host)
{
	return host.isEmpty() ? runs_dialog::tr("this host") : host.mid(host.startsWith(QStringLiteral("ssh://")) ? 6 : 0);
}

runs_dialog::runs_dialog(const QString &hull_program, QWidget *parent)
    : QDialog(parent), hull(hull_program)
{
	QSettings &settings = stored();

	setWindowTitle(tr("Runs"));
	summary = new QLabel;
	summary->setWordWrap(true);
	summary->setAccessibleName(tr("Summary"));
	tree = new QTreeWidget;
	tree->setHeaderLabels({ tr("Run"), tr("State"), tr("Time"), tr("Usual"), tr("Ago"), tr("Host"), tr("CPU"), tr("Memory"), tr("Disk"), tr("Command") });
	tree->setAccessibleName(tr("Runs"));
	connect(tree, &QTreeWidget::currentItemChanged, this, [this]() {
		const QTreeWidgetItem *item = tree->currentItem();
		const bool             one = item != nullptr && !item->data(0, Qt::UserRole).toString().isEmpty();

		stop_button->setEnabled(one && item->data(1, Qt::UserRole).toBool());
		output_button->setEnabled(one);
	});

	group = new QComboBox;
	group->setAccessibleName(tr("Group by"));
	group->addItem(tr("No groups"), QString());
	group->addItem(tr("By host"), QStringLiteral("@host"));
	{
		const QString chosen = settings.value(QStringLiteral("runs/group")).toString();

		if (!chosen.isEmpty() && group->findData(chosen) < 0)
			group->addItem(tr("By %1").arg(chosen), chosen);
		group->setCurrentIndex(qMax(0, group->findData(chosen)));
	}
	connect(group, &QComboBox::activated, this, [this]() {
		stored().setValue(QStringLiteral("runs/group"), group->currentData());
		show_runs();
	});
	others = new QLineEdit(settings.value(QStringLiteral("runs/hosts")).toString());
	others->setPlaceholderText(tr("other hosts: ssh://nas, with a space between"));
	others->setAccessibleName(tr("Other hosts"));
	others->setToolTip(tr("Asked by hull -H URL runs, over your ssh, while this window is open"));
	connect(others, &QLineEdit::editingFinished, this, [this]() {
		stored().setValue(QStringLiteral("runs/hosts"), others->text().simplified());
		reload();
	});

	stop_button = new QPushButton(tr("&Stop"));
	stop_button->setEnabled(false);
	connect(stop_button, &QPushButton::clicked, this, &runs_dialog::stop_chosen);
	output_button = new QPushButton(tr("&Output"));
	output_button->setEnabled(false);
	output_button->setToolTip(tr("What it has written, hull logs: kept until its name runs again or the core goes"));
	connect(output_button, &QPushButton::clicked, this, &runs_dialog::show_output);

	auto *controls = new QHBoxLayout;
	controls->addWidget(group);
	controls->addWidget(others, 1);
	controls->addWidget(output_button);
	controls->addWidget(stop_button);
	auto *close = new QDialogButtonBox(QDialogButtonBox::Close);
	connect(close, &QDialogButtonBox::rejected, this, &QDialog::close);

	auto *layout = new QVBoxLayout(this);
	layout->addWidget(summary);
	layout->addWidget(tree, 1);
	layout->addLayout(controls);
	layout->addWidget(close);
	resize(900, 480);

	poll = new QTimer(this);
	connect(poll, &QTimer::timeout, this, &runs_dialog::reload);
	poll->start(2000);
	reload();
}

runs_dialog::~runs_dialog()
{
	for (QProcess *asked : std::as_const(asking)) {
		asked->disconnect(this);
		asked->kill();
		asked->waitForFinished(1000);
	}
}

QStringList runs_dialog::hosts() const
{
	QStringList all = { QString() };

	for (QString host : others->text().split(QLatin1Char(' '), Qt::SkipEmptyParts)) {
		if (!host.startsWith(QStringLiteral("ssh://")))
			host.prepend(QStringLiteral("ssh://"));
		if (!all.contains(host))
			all << host;
	}
	return all;
}

/* Each host asked, but one still answering the last time: a host that is
 * off holds up no other, and is not asked twice over. */
void runs_dialog::reload()
{
	const QStringList all = hosts();

	for (const QString &gone : runs.keys())
		if (!all.contains(gone))
			runs.remove(gone);
	for (const QString &gone : silent.keys())
		if (!all.contains(gone))
			silent.remove(gone);
	for (const QString &host : all) {
		if (asking.contains(host))
			continue;
		auto       *asked = new QProcess(this);
		QStringList arguments;

		if (!host.isEmpty())
			arguments << QStringLiteral("-H") << host;
		arguments << QStringLiteral("runs") << QStringLiteral("--json");
		asking.insert(host, asked);
		asked->setStandardInputFile(QProcess::nullDevice());
		connect(asked, &QProcess::finished, this, [this, host, asked]() { answered(host, asked); });
		connect(asked, &QProcess::errorOccurred, this, [this, host, asked](QProcess::ProcessError error) {
			if (error == QProcess::FailedToStart)
				answered(host, asked);
		});
		/* A host that says nothing: ssh's own patience is minutes. */
		QTimer::singleShot(10000, asked, [asked]() { asked->kill(); });
		asked->start(hull, arguments);
	}
}

void runs_dialog::answered(const QString &host, QProcess *asked)
{
	asking.remove(host);
	asked->deleteLater();
	if (asked->exitStatus() != QProcess::NormalExit || asked->exitCode() != 0 ||
	    asked->error() == QProcess::FailedToStart) {
		const QString words = QString::fromUtf8(asked->readAllStandardError()).trimmed();

		silent[host] = words.isEmpty() ? tr("no answer") : words.section(QLatin1Char('\n'), -1);
		show_runs();
		return;
	}
	silent.remove(host);
	QList<run> &list = runs[host];

	list.clear();
	for (const QJsonValue &value : QJsonDocument::fromJson(asked->readAllStandardOutput()).array()) {
		const QJsonObject o = value.toObject();
		const QJsonObject labels = o.value(QStringLiteral("labels")).toObject();
		QStringList       words;
		run               r;

		r.host = host;
		r.id = o.value(QStringLiteral("id")).toString();
		r.why = o.value(QStringLiteral("why")).toString();
		r.running = o.value(QStringLiteral("state")).toString() == QStringLiteral("running");
		r.started = qint64(o.value(QStringLiteral("started")).toDouble());
		r.ended = qint64(o.value(QStringLiteral("ended")).toDouble());
		r.status = o.value(QStringLiteral("status")).toInt();
		for (const QJsonValue &word : o.value(QStringLiteral("command")).toArray())
			words << word.toString();
		r.command = words.join(QLatin1Char(' '));
		r.pool = o.value(QStringLiteral("pool")).toString();
		r.cpu = o.value(QStringLiteral("cpu")).toDouble();
		r.peak = o.value(QStringLiteral("peak")).toDouble();
		r.disk = o.value(QStringLiteral("disk")).toDouble();
		r.disk_of = o.value(QStringLiteral("disk_of")).toDouble();
		if (o.value(QStringLiteral("state")).toString() == QStringLiteral("waiting"))
			r.running = true;
		for (auto it = labels.begin(); it != labels.end(); ++it)
			r.labels.insert(it.key(), it.value().toString());
		list << r;
	}
	show_runs();
}

/* What a run is of, for its usual time: its labels but the ones that name
 * this run of it -- whose, and of which commit -- or its command. */
QString runs_dialog::what(const run &r)
{
	QStringList words;

	for (auto it = r.labels.begin(); it != r.labels.end(); ++it)
		if (it.key() != QStringLiteral("session") && it.key() != QStringLiteral("commit") &&
		    it.key() != QStringLiteral("branch"))
			words << it.key() + QLatin1Char('=') + it.value();
	return words.isEmpty() ? r.id + QLatin1Char(' ') + r.command : words.join(QLatin1Char(' '));
}

/* The median of the last runs of the same thing on the same host that
 * ended by themselves and well, or -1 with fewer than two. */
qint64 runs_dialog::usual(const run &r) const
{
	QList<qint64> took;
	const QString same = what(r);

	for (const run &other : runs.value(r.host))
		if (!other.running && other.status == 0 && other.why == QStringLiteral("ended") && took.size() < 15 &&
		    what(other) == same)
			took << other.ended - other.started;
	if (took.size() < 2)
		return -1;
	std::sort(took.begin(), took.end());
	return took[took.size() / 2];
}

void runs_dialog::show_runs()
{
	const QSignalBlocker quiet(tree);
	const qint64         now = QDateTime::currentSecsSinceEpoch();
	const QTreeWidgetItem *had = tree->currentItem();
	const QString          keep = had != nullptr ? had->data(2, Qt::UserRole).toString() : QString();
	const bool             many = hosts().size() > 1;
	QHash<QString, QTreeWidgetItem *> groups;
	QStringList            wrong;
	int                    running = 0, waiting = 0, failed = 0;

	/* Every label seen is something to group by. */
	for (const QList<run> &list : std::as_const(runs))
		for (const run &r : list)
			for (auto it = r.labels.begin(); it != r.labels.end(); ++it)
				if (group->findData(it.key()) < 0)
					group->addItem(tr("By %1").arg(it.key()), it.key());
	const QString by = group->currentData().toString();

	tree->clear();
	tree->setRootIsDecorated(!by.isEmpty());
	tree->setColumnHidden(5, !many);
	/* What runs first, then what ended, the latest first; of those the
	 * last twenty a host, as `hull runs` has it. */
	for (const bool live : { true, false }) {
		for (const QString &host : hosts()) {
			int shown = 0;

			for (const run &r : runs.value(host)) {
				if (r.running != live || (!live && ++shown > 20))
					continue;
				const qint64 took = (r.running ? now : r.ended) - r.started;
				const qint64 normal = usual(r);
				const bool   over = r.running && r.pool.isEmpty() && normal >= 0 && took > normal * 3 / 2 + 10;
				QString      name = r.id;
				QStringList  labels;

				for (auto it = r.labels.begin(); it != r.labels.end(); ++it)
					if (it.key() != by)
						labels << it.value();
				if (!labels.isEmpty())
					name += QStringLiteral("  ") + labels.join(QStringLiteral(", "));
				auto *item = new QTreeWidgetItem(
				    { name,
				      !r.pool.isEmpty() ? tr("waiting for %1").arg(r.pool) : r.running ? (over ? tr("running, long") : tr("running"))
				                : r.why == QStringLiteral("ended") || r.why.isEmpty()
				                      ? (r.status == 0 ? tr("done") : tr("failed, %1").arg(r.status))
				                      : QStringLiteral("%1, %2").arg(r.why).arg(r.status),
				      span_text(took), normal >= 0 ? span_text(normal) : QString(),
				      r.running ? QString() : span_text(now - r.ended), host_name(host),
				      r.cpu > 0 ? span_text(qint64(r.cpu)) : QString(),
				      r.peak > 0 ? tr("%1 MiB").arg(qint64(r.peak / 1048576) + 1) : QString(),
				      r.disk_of > 0 ? tr("%1 of %2 MiB").arg(qint64(r.disk / 1048576)).arg(qint64(r.disk_of / 1048576))
				                    : QString(),
				      r.command });

				item->setData(0, Qt::UserRole, r.id);
				item->setData(1, Qt::UserRole, r.running && r.pool.isEmpty());
				item->setTextAlignment(7, Qt::AlignRight | Qt::AlignVCenter);
				item->setTextAlignment(8, Qt::AlignRight | Qt::AlignVCenter);
				item->setData(2, Qt::UserRole, host + QLatin1Char('\n') + r.id + QLatin1Char('\n') +
				                                   QString::number(r.started));
				item->setData(3, Qt::UserRole, host);
				if (over || (!r.running && r.status != 0)) {
					QFont bold = item->font(1);

					bold.setBold(true);
					item->setFont(1, bold);
				}
				running += r.running && r.pool.isEmpty();
				waiting += !r.pool.isEmpty();
				failed += !r.running && r.status != 0 && now - r.ended < 3600;
				if (over)
					wrong << tr("%1 has run %2, usually %3").arg(name, span_text(took), span_text(normal));
				/* A scratch all but full explains what it then fails by. */
				if (r.disk_of > 0 && r.disk >= r.disk_of * 0.98 &&
				    (r.running || (r.status != 0 && now - r.ended < 3600)))
					wrong << tr("%1 has filled its disk").arg(name);
				if (by.isEmpty()) {
					tree->addTopLevelItem(item);
				} else {
					const QString of = by == QStringLiteral("@host") ? host_name(host) :
					                   r.labels.contains(by) ? r.labels.value(by) : tr("no %1").arg(by);
					QTreeWidgetItem *&parent = groups[of];

					if (parent == nullptr) {
						parent = new QTreeWidgetItem({ of });
						tree->addTopLevelItem(parent);
						parent->setExpanded(true);
					}
					parent->addChild(item);
				}
				if (item->data(2, Qt::UserRole).toString() == keep)
					tree->setCurrentItem(item);
			}
		}
	}
	for (int c = 0; c < tree->columnCount() - 1; c++)
		tree->resizeColumnToContents(c);

	/* Is anything wrong, before how much there is. */
	for (auto it = silent.begin(); it != silent.end(); ++it)
		wrong.prepend(tr("%1: %2").arg(host_name(it.key()), it.value()));
	summary->setText((wrong.isEmpty() ? QString() : wrong.join(QStringLiteral(". ")) + QStringLiteral(". ")) +
	                 tr("%n running", nullptr, running) + QStringLiteral(", ") +
	                 (waiting > 0 ? tr("%n waiting", nullptr, waiting) + QStringLiteral(", ") : QString()) +
	                 tr("%n failed in the last hour", nullptr, failed) + QLatin1Char('.'));
	const QTreeWidgetItem *item = tree->currentItem();
	const bool             one = item != nullptr && !item->data(0, Qt::UserRole).toString().isEmpty();

	stop_button->setEnabled(one && item->data(1, Qt::UserRole).toBool());
	output_button->setEnabled(one);
}

/* Asked first, naming it and whose it is: it may be another session's. */
void runs_dialog::stop_chosen()
{
	const QTreeWidgetItem *item = tree->currentItem();

	if (item == nullptr)
		return;
	const QString host = item->data(3, Qt::UserRole).toString();
	const QString id = item->data(0, Qt::UserRole).toString();

	if (QMessageBox::question(this, tr("Stop"), tr("Stop %1, on %2?").arg(item->text(0), host_name(host))) !=
	    QMessageBox::Yes)
		return;
	QStringList arguments = { QStringLiteral("stop"), id };

	if (!host.isEmpty())
		arguments = QStringList { QStringLiteral("-H"), host } + arguments;
	auto *asked = new QProcess(this);

	asked->setStandardInputFile(QProcess::nullDevice());
	connect(asked, &QProcess::finished, this, [this, asked]() {
		if (asked->exitCode() != 0)
			summary->setText(QString::fromUtf8(asked->readAllStandardError()).trimmed());
		asked->deleteLater();
		reload();
	});
	asked->start(hull, arguments);
}

void runs_dialog::show_output()
{
	const QTreeWidgetItem *item = tree->currentItem();

	if (item == nullptr)
		return;
	const QString host = item->data(3, Qt::UserRole).toString();
	QStringList   arguments = { QStringLiteral("logs"), item->data(0, Qt::UserRole).toString() };

	if (!host.isEmpty())
		arguments = QStringList { QStringLiteral("-H"), host } + arguments;
	auto *window = new QDialog(this);
	auto *text = new QPlainTextEdit;
	auto *asked = new QProcess(window);
	auto *layout = new QVBoxLayout(window);

	window->setAttribute(Qt::WA_DeleteOnClose);
	window->setWindowTitle(tr("Output of %1").arg(item->text(0)));
	window->resize(800, 480);
	text->setReadOnly(true);
	text->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
	text->setMaximumBlockCount(20000);
	layout->addWidget(text);
	asked->setStandardInputFile(QProcess::nullDevice());
	asked->setProcessChannelMode(QProcess::MergedChannels);
	connect(asked, &QProcess::finished, window, [asked, text]() {
		text->setPlainText(QString::fromUtf8(asked->readAll()));
		text->moveCursor(QTextCursor::End);
	});
	asked->start(hull, arguments);
	window->show();
}
