/*
 * power_dialog.cpp -- Power Cuts and Fleet, `hull cuts` and `hull fleet`
 * shown: their lines, "cut N: WHAT" and "unit N: alive, ...", a row each
 * as they come, and their last, the counts, under them.
 */

#include "power_dialog.h"

#include <QDialogButtonBox>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QProcess>
#include <QPushButton>
#include <QRegularExpression>
#include <QSpinBox>
#include <QTableWidget>
#include <QTreeWidget>
#include <QVBoxLayout>

power_dialog::power_dialog(kind kind_of, const QString &hull_program, const QString &file_path, QWidget *parent)
    : QDialog(parent), what(kind_of), hull(hull_program), file(file_path)
{
	auto *layout = new QVBoxLayout(this);
	auto *about = new QLabel(
	    what == cuts ? tr("Runs %1 once for each operation on its flash, the power cut in that "
	                      "operation, and names what each run booted after it by the first line of "
	                      "its output to match. A run that matched none booted nothing.")
	                       .arg(QFileInfo(file).absoluteFilePath())
	                 : tr("Runs %1 once for each unit of a fleet, each with a seed of its own for its "
	                      "flash's faults: a life, then its supply cycled, and whether it is up again "
	                      "by a line its output says. A unit not up is dead, and its seed makes it "
	                      "again.")
	                       .arg(QFileInfo(file).absoluteFilePath()));
	auto *form = new QFormLayout;
	auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close);

	setWindowTitle(what == cuts ? tr("Power Cuts") : tr("Fleet"));
	about->setWordWrap(true);
	layout->addWidget(about);
	if (what == fleet) {
		units = new QSpinBox;
		units->setRange(1, 100000);
		units->setValue(100);
		form->addRow(tr("&Units:"), units);
		life = new QSpinBox;
		life->setRange(1, 86400 * 30);
		life->setValue(600);
		life->setSuffix(tr(" s"));
		life->setToolTip(tr("How long each unit runs before its supply is cycled"));
		form->addRow(tr("&Life:"), life);
		alive = new QLineEdit;
		alive->setPlaceholderText(tr("the line a unit that is up says, a pattern: ^up"));
		form->addRow(tr("&Up when it says:"), alive);
		from = new QSpinBox;
		from->setRange(1, 1000000000);
		form->addRow(tr("&First seed:"), from);
		after = new QSpinBox;
		after->setRange(1, 86400);
		after->setValue(60);
		after->setSuffix(tr(" s"));
		after->setToolTip(tr("How long a unit is given after its supply cycled to say it is up"));
		form->addRow(tr("&Wait after the cycle:"), after);
		layout->addLayout(form);
		results = new QTreeWidget;
		results->setHeaderLabels({ tr("Unit"), tr("End"), tr("How") });
	} else {
		boots = new QTableWidget(3, 2);
		boots->setHorizontalHeaderLabels({ tr("Booted"), tr("Its line, a pattern") });
		boots->horizontalHeader()->setStretchLastSection(true);
		boots->verticalHeader()->hide();
		boots->setAccessibleName(tr("What it boots"));
		boots->setToolTip(tr("A name for each thing a run may boot, and an extended regular expression its "
		                     "output's line matches: old, booted old; new, booted new"));
		form->addRow(tr("What it &boots:"), boots);
		from = new QSpinBox;
		from->setRange(1, 1000000000);
		form->addRow(tr("&From cut:"), from);
		to = new QSpinBox;
		to->setRange(0, 1000000000);
		to->setSpecialValueText(tr("the last operation"));
		form->addRow(tr("&To cut:"), to);
		every = new QSpinBox;
		every->setRange(1, 1000000);
		form->addRow(tr("&Every:"), every);
		after = new QSpinBox;
		after->setRange(1, 86400);
		after->setValue(60);
		after->setSuffix(tr(" s"));
		after->setToolTip(tr("How long a run is given after its cut to say what it booted"));
		form->addRow(tr("&Wait after a cut:"), after);
		layout->addLayout(form);
		results = new QTreeWidget;
		results->setHeaderLabels({ tr("Cut"), tr("Booted") });
	}
	results->setRootIsDecorated(false);
	results->setAccessibleName(tr("Runs"));
	layout->addWidget(results, 1);
	summary = new QLabel;
	summary->setWordWrap(true);
	layout->addWidget(summary);

	auto *row = new QHBoxLayout;

	start_button = new QPushButton(tr("&Start"));
	stop_button = new QPushButton(tr("St&op"));
	stop_button->setEnabled(false);
	row->addWidget(start_button);
	row->addWidget(stop_button);
	row->addStretch(1);
	row->addWidget(buttons);
	layout->addLayout(row);
	connect(start_button, &QPushButton::clicked, this, &power_dialog::start);
	connect(stop_button, &QPushButton::clicked, this, &power_dialog::stop);
	connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
	resize(640, 520);
}

power_dialog::~power_dialog()
{
	stop();
}

QStringList power_dialog::arguments(QString *why) const
{
	QStringList words = { what == cuts ? QStringLiteral("cuts") : QStringLiteral("fleet"), QStringLiteral("-f"),
		              QFileInfo(file).absoluteFilePath() };
	static const QRegularExpression name_form(QStringLiteral("^[A-Za-z0-9_-]+$"));

	if (what == fleet) {
		const QRegularExpression pattern(alive->text());

		if (alive->text().isEmpty() || !pattern.isValid()) {
			*why = tr("Say the line a unit that is up says, a pattern");
			return {};
		}
		words << QStringLiteral("--units") << QString::number(units->value()) << QStringLiteral("--for")
		      << QString::number(life->value()) << QStringLiteral("--alive") << alive->text();
		if (from->value() > 1)
			words << QStringLiteral("--first") << QString::number(from->value());
		if (after->value() != 60)
			words << QStringLiteral("--after") << QString::number(after->value());
		return words;
	}

	for (int r = 0; r < boots->rowCount(); r++) {
		const QString name = boots->item(r, 0) != nullptr ? boots->item(r, 0)->text().trimmed() : QString();
		const QString pattern = boots->item(r, 1) != nullptr ? boots->item(r, 1)->text() : QString();

		if (name.isEmpty() && pattern.isEmpty())
			continue;
		if (!name_form.match(name).hasMatch() || pattern.isEmpty()) {
			*why = tr("Each row a name, a word, and the pattern of its line");
			return {};
		}
		words << QStringLiteral("--boots") << name << pattern;
	}
	if (words.size() == 3) {
		*why = tr("Say what a run may boot: a name and the line its output then has");
		return {};
	}
	if (from->value() > 1)
		words << QStringLiteral("--from") << QString::number(from->value());
	if (to->value() > 0) {
		if (to->value() < from->value()) {
			*why = tr("To cut %1 is before From cut %2").arg(to->value()).arg(from->value());
			return {};
		}
		words << QStringLiteral("--to") << QString::number(to->value());
	}
	if (every->value() > 1)
		words << QStringLiteral("--every") << QString::number(every->value());
	if (after->value() != 60)
		words << QStringLiteral("--after") << QString::number(after->value());
	return words;
}

void power_dialog::start()
{
	QString           why;
	const QStringList words = arguments(&why);

	if (words.isEmpty()) {
		summary->setText(why);
		return;
	}
	results->clear();
	pending.clear();
	summary->setText(tr("Running: hull %1").arg(words.join(QLatin1Char(' '))));
	process = new QProcess(this);
	process->setProcessChannelMode(QProcess::MergedChannels);
	process->setStandardInputFile(QProcess::nullDevice());
	process->setWorkingDirectory(QFileInfo(file).absolutePath());
	connect(process, &QProcess::readyRead, this, &power_dialog::take_output);
	connect(process, &QProcess::finished, this, [this](int code, QProcess::ExitStatus how) {
		take_output();
		if (!pending.isEmpty()) {
			pending += '\n';
			take_output();
		}
		/* Its counts are its last line; else why it ended. */
		if (how != QProcess::NormalExit)
			summary->setText(tr("hull %1 ended by a signal").arg(what == cuts ? QStringLiteral("cuts") : QStringLiteral("fleet")));
		else if (summary->text().startsWith(tr("Running: ")))
			summary->setText(code == 0 ? tr("Every run ended well")
			                           : tr("hull %1 exited %2").arg(what == cuts ? QStringLiteral("cuts") : QStringLiteral("fleet")).arg(code));
		start_button->setEnabled(true);
		stop_button->setEnabled(false);
		process->deleteLater();
		process = nullptr;
	});
	/* A hull that cannot be started gives no finished(), and says why. */
	connect(process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
		if (e != QProcess::FailedToStart)
			return;
		summary->setText(tr("%1 could not be started: %2").arg(hull, process->errorString()));
		start_button->setEnabled(true);
		stop_button->setEnabled(false);
		process->deleteLater();
		process = nullptr;
	});
	start_button->setEnabled(false);
	stop_button->setEnabled(true);
	process->start(hull, words);
}

void power_dialog::take_output()
{
	static const QRegularExpression cut(QStringLiteral("^cut (\\d+): (.*)$"));
	static const QRegularExpression unit(QStringLiteral("^unit (\\d+): (alive|dead), (.*)$"));

	if (process != nullptr)
		pending += process->readAll();
	for (qsizetype nl; (nl = pending.indexOf('\n')) >= 0;) {
		const QString line = QString::fromUtf8(pending.left(nl));
		const QRegularExpressionMatch m = (what == cuts ? cut : unit).match(line);
		const QString                 own = what == cuts ? QStringLiteral("hull cuts: ") : QStringLiteral("hull fleet: ");

		pending.remove(0, nl + 1);
		if (m.hasMatch()) {
			auto *item = new QTreeWidgetItem(what == cuts ? QStringList{ m.captured(1), m.captured(2) }
			                                              : QStringList{ m.captured(1), m.captured(2), m.captured(3) });

			results->addTopLevelItem(item);
			results->scrollToItem(item);
		} else if (!line.trimmed().isEmpty()) {
			/* The counts, or why it stopped: the CLI's own words. */
			summary->setText(line.startsWith(own) ? line.mid(own.size()) : line);
		}
	}
}

/* The run under way stopped by hull cuts or fleet itself, on SIGTERM,
 * which stops its machine and removes its spec; waited for, as that takes
 * a moment and leaving would leave them. */
void power_dialog::stop()
{
	if (process == nullptr || process->state() == QProcess::NotRunning)
		return;
	process->terminate();
	if (!process->waitForFinished(65000))
		process->kill();
}

void power_dialog::done(int result)
{
	stop();
	QDialog::done(result);
}
