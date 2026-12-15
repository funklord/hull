/*
 * icons.cpp -- see icons.h.
 *
 * Measured on TDE (Qt 6.8, xcb, no platform theme): Qt reports `hicolor`,
 * which holds application icons alone, so QIcon::fromTheme() came back
 * null for every action; with the theme TDE's kdeglobals names
 * (crystalsvg) they draw. hydra's theme.cpp does the same; a second
 * copy, which is what moves a piece into qtkit (harmonization.md).
 */

#include "icons.h"

#include <QDir>
#include <QFile>
#include <QHash>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QSettings>
#include <QStandardPaths>

/* Can the theme draw an ordinary action icon? `hicolor` cannot. */
static bool theme_draws()
{
	if (QIcon::themeName().isEmpty())
		return false;
	const QIcon probe = QIcon::fromTheme(QStringLiteral("document-open"));

	return !probe.isNull() && !probe.availableSizes().isEmpty();
}

/* The theme a KDE 3 or TDE kdeglobals names in [Icons], "" for none. */
static QString kdeglobals_theme()
{
	const QString home = QDir::homePath();

	for (const QString &path : { home + QStringLiteral("/.trinity/share/config/kdeglobals"),
	                             home + QStringLiteral("/.kde/share/config/kdeglobals") }) {
		if (!QFile::exists(path))
			continue;
		QSettings file(path, QSettings::IniFormat);
		const QString name = file.value(QStringLiteral("Icons/Theme")).toString();

		if (!name.isEmpty())
			return name;
	}
	return QString();
}

void icons_follow_desktop()
{
	QStringList paths = QIcon::themeSearchPaths();

	/* Every XDG data directory's icons, which a Qt with no platform
	 * plugin does not all search. */
	for (const QString &dir : QStandardPaths::locateAll(QStandardPaths::GenericDataLocation,
	                                                    QStringLiteral("icons"),
	                                                    QStandardPaths::LocateDirectory))
		if (!paths.contains(dir))
			paths << dir;
	for (const QString &dir : { QStringLiteral("/opt/trinity/share/icons"),
	                            QDir::homePath() + QStringLiteral("/.icons") })
		if (!paths.contains(dir) && QFile::exists(dir))
			paths << dir;
	if (paths != QIcon::themeSearchPaths())
		QIcon::setThemeSearchPaths(paths);
	if (theme_draws())
		return;
	QIcon::setFallbackThemeName(QStringLiteral("hicolor"));
	/* Present is not usable: Adwaita is installed nearly everywhere and
	 * carries symbolic icons alone, so each is set and asked. */
	for (const QString &candidate : { kdeglobals_theme(), QStringLiteral("crystalsvg"),
	                                  QStringLiteral("breeze"), QStringLiteral("oxygen") }) {
		if (candidate.isEmpty())
			continue;
		QIcon::setThemeName(candidate);
		if (theme_draws())
			return;
	}
	QIcon::setThemeName(QString());
}

/* A plain glyph for `kind`, in the palette's text colour's grey. */
static QIcon painted(const QString &kind)
{
	static QHash<QString, QIcon> made;

	if (made.contains(kind))
		return made.value(kind);
	QPixmap  pixmap(32, 32);
	QPainter p;

	pixmap.fill(Qt::transparent);
	p.begin(&pixmap);
	p.setRenderHint(QPainter::Antialiasing);
	p.setPen(Qt::NoPen);
	if (kind == QStringLiteral("start")) {
		QPainterPath path;

		path.moveTo(9, 6);
		path.lineTo(27, 16);
		path.lineTo(9, 26);
		path.closeSubpath();
		p.setBrush(QColor(0x3c, 0xa0, 0x4c));
		p.drawPath(path);
	} else if (kind == QStringLiteral("stop")) {
		p.setBrush(QColor(0xc8, 0x3c, 0x3c));
		p.drawRoundedRect(QRectF(8, 8, 16, 16), 2, 2);
	} else if (kind == QStringLiteral("pause")) {
		p.setBrush(QColor(0xd8, 0x9a, 0x28));
		p.drawRect(QRectF(8, 7, 6, 18));
		p.drawRect(QRectF(18, 7, 6, 18));
	} else if (kind == QStringLiteral("new") || kind == QStringLiteral("add")) {
		p.setBrush(QColor(0x3d, 0x7e, 0xb8));
		p.drawRect(QRectF(14, 6, 4, 20));
		p.drawRect(QRectF(6, 14, 20, 4));
	} else if (kind == QStringLiteral("settings")) {
		p.setBrush(QColor(0x80, 0x80, 0x80));
		p.drawEllipse(QRectF(6, 6, 20, 20));
		p.setBrush(Qt::transparent);
		p.setCompositionMode(QPainter::CompositionMode_Clear);
		p.drawEllipse(QRectF(12, 12, 8, 8));
	} else if (kind == QStringLiteral("phone")) {
		/* A phone: a tall body, its screen lit. */
		p.setBrush(QColor(0x50, 0x50, 0x50));
		p.drawRoundedRect(QRectF(9, 3, 14, 26), 3, 3);
		p.setBrush(QColor(0x3d, 0x7e, 0xb8));
		p.drawRect(QRectF(11, 6, 10, 18));
	} else if (kind == QStringLiteral("folder")) {
		/* A folder: its tab, then its body. */
		p.setBrush(QColor(0xd8, 0xa8, 0x40));
		p.drawRoundedRect(QRectF(4, 7, 11, 6), 2, 2);
		p.drawRoundedRect(QRectF(4, 10, 24, 16), 2, 2);
	} else if (kind == QStringLiteral("game")) {
		/* A pad: its body, a cross on the left, two buttons on the right. */
		p.setBrush(QColor(0x50, 0x50, 0x58));
		p.drawRoundedRect(QRectF(3, 9, 26, 14), 6, 6);
		p.setBrush(QColor(0xe0, 0xe0, 0xe0));
		p.drawRect(QRectF(7, 15, 8, 2));
		p.drawRect(QRectF(10, 12, 2, 8));
		p.setBrush(QColor(0xc8, 0x3c, 0x3c));
		p.drawEllipse(QRectF(19, 16, 4, 4));
		p.drawEllipse(QRectF(23, 12, 4, 4));
	} else if (kind == QStringLiteral("disc")) {
		/* A disc: silver, its hole. */
		p.setBrush(QColor(0xb0, 0xb4, 0xbc));
		p.drawEllipse(QRectF(4, 4, 24, 24));
		p.setCompositionMode(QPainter::CompositionMode_Clear);
		p.drawEllipse(QRectF(13, 13, 6, 6));
	} else if (kind == QStringLiteral("container")) {
		/* A crate, its lid a darker band. */
		p.setBrush(QColor(0xc8, 0x8a, 0x3c));
		p.drawRoundedRect(QRectF(5, 9, 22, 17), 2, 2);
		p.setBrush(QColor(0x8a, 0x5a, 0x22));
		p.drawRect(QRectF(5, 9, 22, 4));
		p.drawRect(QRectF(14, 13, 4, 13));
	} else {
		/* A screen: a machine, a terminal, a board. */
		p.setBrush(QColor(0x80, 0x80, 0x80));
		p.drawRoundedRect(QRectF(4, 6, 24, 16), 2, 2);
		p.setBrush(kind == QStringLiteral("terminal") ? QColor(0x20, 0x20, 0x20)
		                                              : QColor(0x3d, 0x7e, 0xb8));
		p.drawRect(QRectF(6, 8, 20, 12));
		p.setBrush(QColor(0x80, 0x80, 0x80));
		p.drawRect(QRectF(12, 23, 8, 3));
	}
	p.end();
	made.insert(kind, QIcon(pixmap));
	return made.value(kind);
}

QIcon themed_icon(const QString &name, const QString &fallback)
{
	return QIcon::fromTheme(name, painted(fallback));
}

QIcon state_icon(const QString &state)
{
	static QHash<QString, QIcon> made;
	const QString word = state.section(QLatin1Char(' '), 0, 0);  /* "running ROOT" */
	const QColor  colour = word == QStringLiteral("running") ? QColor(0x3c, 0xa0, 0x4c) :
	                       /* On its way, either way: amber, not the grey of a
	                        * machine that is off, which a booting (created) or
	                        * stopping one had looked like. */
	                       word == QStringLiteral("paused") || word == QStringLiteral("starting") ||
	                       word == QStringLiteral("created") || word == QStringLiteral("stopping") ?
	                                                           QColor(0xd8, 0x9a, 0x28) :
	                                                            QColor(0x90, 0x90, 0x90);
	const QString key = colour.name();

	if (made.contains(key))
		return made.value(key);
	QPixmap  pixmap(16, 16);
	QPainter p;

	pixmap.fill(Qt::transparent);
	p.begin(&pixmap);
	p.setRenderHint(QPainter::Antialiasing);
	p.setPen(Qt::NoPen);
	p.setBrush(colour);
	p.drawEllipse(QRectF(3, 3, 10, 10));
	p.end();
	made.insert(key, QIcon(pixmap));
	return made.value(key);
}
