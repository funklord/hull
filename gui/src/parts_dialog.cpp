/*
 * parts_dialog.cpp -- see parts_dialog.h.
 */

#include "parts_dialog.h"

#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QImage>
#include <QLabel>
#include <QPixmap>
#include <QProcess>
#include <QPushButton>
#include <QSignalBlocker>
#include <QTemporaryDir>
#include <QTimer>
#include <QTreeWidget>
#include <QVBoxLayout>

/* What a sensor measures, as `i2c NAME` says it, and the range the engine
 * takes when it is set. */
struct measure_range {
	const char *name;
	double      least;
	double      most;
};

static const measure_range ranges[] = {
	{ "temperature", -55.0, 130.0 },
	{ "humidity", 0.0, 100.0 },
	{ "pressure", 300.0, 1100.0 },
	{ "angle", 0.0, 360.0 },
	{ "speed", -10000.0, 10000.0 },
	{ "magnet", 0.0, 1000.0 },
	{ "coil0", 0.0, 40e6 },
	{ "coil1", 0.0, 40e6 },
	{ "coil2", 0.0, 40e6 },
	{ "coil3", 0.0, 40e6 },
};

parts_dialog::parts_dialog(const QString &hull_program, const QString &machine, QWidget *parent)
    : QDialog(parent), hull(hull_program), id(machine)
{
	setWindowTitle(tr("Parts of %1").arg(machine));
	parts = new QTreeWidget;
	parts->setHeaderLabels({ tr("Part"), tr("Kind"), tr("On"), tr("Address") });
	parts->setRootIsDecorated(false);
	connect(parts, &QTreeWidget::currentItemChanged, this, &parts_dialog::reload_chosen);
	picture = new QLabel;
	picture->setAccessibleName(QStringLiteral("Picture"));
	picture->setAlignment(Qt::AlignCenter);
	measures_box = new QWidget;
	measures = new QFormLayout(measures_box);
	said = new QLabel;
	said->setWordWrap(true);
	plug = new QPushButton;
	plug->setVisible(false);
	connect(plug, &QPushButton::clicked, this, [this]() {
		QString out;
		QString error;

		if (parts->currentItem() != nullptr &&
		    !ask(QStringLiteral("spi"), { parts->currentItem()->text(0), plug->property("does").toString() }, &out, &error))
			said->setText(error);
		else
			reload_chosen();
	});
	QDialogButtonBox *close = new QDialogButtonBox(QDialogButtonBox::Close);
	connect(close, &QDialogButtonBox::rejected, this, &QDialog::reject);

	QVBoxLayout *layout = new QVBoxLayout(this);
	layout->addWidget(new QLabel(tr("On the board's I2C and SPI buses and 1-Wire lines:")));
	layout->addWidget(parts, 1);
	layout->addWidget(picture);
	layout->addWidget(measures_box);
	layout->addWidget(said);
	layout->addWidget(plug, 0, Qt::AlignLeft);
	layout->addWidget(close);

	poll = new QTimer(this);
	connect(poll, &QTimer::timeout, this, &parts_dialog::reload_chosen);
	poll->start(1000);
	reload_parts();
}

/* `hull exec ID -- BUS WORDS...`: its output, or what it said was wrong. */
bool parts_dialog::ask(const QString &bus, const QStringList &words, QString *out, QString *error)
{
	QProcess exec;

	exec.setStandardInputFile(QProcess::nullDevice());
	exec.start(hull, QStringList{ QStringLiteral("exec"), id, QStringLiteral("--"), bus } + words);
	if (!exec.waitForFinished(10000) || exec.exitStatus() != QProcess::NormalExit || exec.exitCode() != 0) {
		*error = QString::fromUtf8(exec.readAllStandardError()).trimmed();
		if (error->isEmpty())
			*error = tr("hull exec %1 -- %2 did not answer").arg(id, bus);
		return false;
	}
	*out = QString::fromUtf8(exec.readAllStandardOutput());
	return true;
}

/* The parts, a line each: NAME KIND ADDRESS, and a 1-Wire line's NAME KIND
 * PIN NUMBER. A board without a bus's parts refuses its command, which is
 * told where it has none at all. */
void parts_dialog::reload_parts()
{
	QString out;
	QString error;

	parts->clear();
	for (const char *word : { "i2c", "spi", "onewire" }) {
		const QString bus = QString::fromLatin1(word);

		if (!ask(bus, {}, &out, &error)) {
			if (said->text().isEmpty())
				said->setText(error);
			continue;
		}
		for (const QString &line : out.split(QLatin1Char('\n'), Qt::SkipEmptyParts)) {
			const QStringList cells = line.split(QLatin1Char(' '), Qt::SkipEmptyParts);
			const bool        on_pin = cells.size() == 4;

			if (cells.size() != 3 && !on_pin)
				continue;
			auto *part = new QTreeWidgetItem({ cells[0], cells[1],
			                                   on_pin           ? tr("pin %1").arg(cells[2]) :
			                                   bus == QLatin1String("i2c") ? tr("I2C") : tr("SPI"),
			                                   cells.last() });

			part->setData(0, Qt::UserRole, bus);
			parts->addTopLevelItem(part);
		}
	}
	for (int c = 0; c < parts->columnCount(); c++)
		parts->resizeColumnToContents(c);
	if (parts->topLevelItemCount() > 0)
		parts->setCurrentItem(parts->topLevelItem(0));
}

/* The chosen part: its picture where it shows one, drawn a pixel to four;
 * its measures, each with a box to set it, a box left alone while it has
 * the focus and once it is changed, until Set: what was typed is not
 * written over on the way from the box to its button. */
void parts_dialog::reload_chosen()
{
	QTreeWidgetItem *chosen = parts->currentItem();
	QString          out;
	QString          error;

	plug->setVisible(chosen != nullptr && chosen->text(1) == QLatin1String("sd_card"));
	if (chosen == nullptr) {
		picture->clear();
		return;
	}
	const QString name = chosen->text(0);
	const QString bus = chosen->data(0, Qt::UserRole).toString();

	if (!ask(bus, { name }, &out, &error)) {
		said->setText(error);
		return;
	}
	said->clear();
	/* The measures, `WHAT VALUE UNIT` a line; a display's own lines are
	 * its picture in half blocks, which the picture below draws. */
	QStringList                   names;
	QList<QPair<double, QString>> values;
	bool                          shows = false;

	for (const QString &line : out.split(QLatin1Char('\n'), Qt::SkipEmptyParts)) {
		const QStringList cells = line.split(QLatin1Char(' '), Qt::SkipEmptyParts);
		bool              number = false;
		bool              known = false;
		const double      value = cells.size() == 3 ? cells[1].toDouble(&number) : 0.0;

		for (const measure_range &r : ranges)
			if (number && cells[0] == QLatin1String(r.name)) {
				names << cells[0];
				values << qMakePair(value, cells[2]);
				known = true;
			}
		shows |= !known;
	}
	if (bus + QLatin1Char(' ') + name != shown || names != measured) {
		while (measures->rowCount() > 0)
			measures->removeRow(0);
		for (int i = 0; i < names.size(); i++) {
			const QString   what = names[i];
			QDoubleSpinBox *box = new QDoubleSpinBox;
			QPushButton    *set = new QPushButton(tr("Set"));
			QWidget        *row = new QWidget;
			QHBoxLayout    *pair = new QHBoxLayout(row);

			for (const measure_range &r : ranges)
				if (what == QLatin1String(r.name))
					box->setRange(r.least, r.most);
			box->setDecimals(2);
			box->setSuffix(QLatin1Char(' ') + values[i].second);
			box->setAccessibleName(what);
			box->setValue(values[i].first);
			pair->setContentsMargins(0, 0, 0, 0);
			pair->addWidget(box, 1);
			pair->addWidget(set);
			connect(box, &QDoubleSpinBox::valueChanged, box, [box]() { box->setProperty("changed", true); });
			connect(set, &QPushButton::clicked, this, [this, what, box]() {
				if (set_measure(what, box->value()))
					box->setProperty("changed", false);
			});
			measures->addRow(what + QLatin1Char(':'), row);
		}
		shown    = bus + QLatin1Char(' ') + name;
		measured = names;
	} else {
		for (int i = 0; i < names.size(); i++)
			for (QDoubleSpinBox *box : measures_box->findChildren<QDoubleSpinBox *>())
				if (box->accessibleName() == names[i] && !box->hasFocus() &&
				    !box->property("changed").toBool()) {
					const QSignalBlocker blocked(box);

					box->setValue(values[i].first);
				}
	}
	/* An SD card: what it is, what it has done, and its socket. */
	if (chosen->text(1) == QLatin1String("sd_card")) {
		const bool absent = out.contains(QLatin1String("state absent"));

		picture->clear();
		said->setText(out.trimmed().replace(QLatin1Char('\n'), QLatin1String(", ")));
		plug->setVisible(out.contains(QLatin1String("state ")));
		plug->setText(absent ? tr("Put &In") : tr("Take &Out"));
		plug->setProperty("does", absent ? QStringLiteral("in") : QStringLiteral("out"));
		return;
	}
	/* A display on SPI, seen as the board is held: a PNG of hull's. */
	if (chosen->text(1) == QLatin1String("st7789") || chosen->text(1) == QLatin1String("ili9341") ||
	    chosen->text(1) == QLatin1String("ssd1680")) {
		QTemporaryDir place;
		QProcess      take;
		const QString file = place.filePath(QStringLiteral("screen.png"));

		said->setText(out.trimmed().replace(QLatin1Char('\n'), QLatin1String(", ")));
		take.setStandardInputFile(QProcess::nullDevice());
		take.start(hull, { QStringLiteral("screenshot"), id, file });
		if (take.waitForFinished(10000) && take.exitStatus() == QProcess::NormalExit && take.exitCode() == 0) {
			picture->setPixmap(QPixmap(file));
		} else {
			picture->clear();
			said->setText(QString::fromUtf8(take.readAllStandardError()).trimmed());
		}
		return;
	}
	/* A display, which said its picture in half blocks: its pixels. */
	if (!shows || !ask(bus, { name, QStringLiteral("picture") }, &out, &error)) {
		picture->clear();
		return;
	}
	const QStringList rows = out.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
	const QStringList size = rows.isEmpty() ? QStringList() : rows[0].split(QLatin1Char(' '));
	const int         width = size.size() == 2 ? size[0].toInt() : 0;
	const int         height = size.size() == 2 ? size[1].toInt() : 0;

	if (width <= 0 || height <= 0 || rows.size() != height + 1) {
		picture->clear();
		return;
	}
	QImage image(width, height, QImage::Format_RGB32);

	for (int y = 0; y < height; y++)
		for (int x = 0; x < width; x++)
			image.setPixel(x, y, x < rows[y + 1].size() && rows[y + 1][x] == QLatin1Char('1') ? qRgb(255, 255, 255)
			                                                                                  : qRgb(0, 0, 0));
	picture->setPixmap(QPixmap::fromImage(image.scaled(width * 4, height * 4)));
}

/* `BUS NAME WHAT VALUE`: the world the sensor measures changed; false,
 * and said, where it was not. */
bool parts_dialog::set_measure(const QString &what, double value)
{
	QString out;
	QString error;

	if (parts->currentItem() == nullptr)
		return false;
	if (!ask(parts->currentItem()->data(0, Qt::UserRole).toString(),
	         { parts->currentItem()->text(0), what, QString::number(value, 'f', 2) }, &out, &error)) {
		said->setText(error);
		return false;
	}
	said->setText(tr("%1 set to %2").arg(what, QString::number(value, 'f', 2)));
	return true;
}
