/* game_info.h -- what a game file is, read from its own header: a NES
 * cartridge's iNES header, a Mega Drive's or 32X's cartridge header, a
 * Mega CD disc's (through its .cue's first track), an Apple II disk by its
 * ending. The game browser (game_browser.h) shows a library by it, and New
 * chooses the backend a game is played on by its kind. Reads at most a few
 * kilobytes of a file, and never trusts a length in one. */

#ifndef HULL_GUI_GAME_INFO_H
#define HULL_GUI_GAME_INFO_H

#include <QString>
#include <QStringList>

struct game_info {
	enum kind_t { none, nes, mega_drive, sega_32x, mega_cd, apple2 };

	kind_t      kind = none;
	QString     title;        /* the header's, or the file's name without its ending */
	QString     region;       /* "USA", "Europe", "Japan" and so on, or empty */
	QStringList details;      /* a line each: mapper, sizes, saves, serial... */
	bool        saves = false;   /* a battery or save RAM the game keeps across power-off */
	qint64      size = 0;
	QString     inner;        /* in a zip: the game's own file in it, else empty */

	/* The backend that plays it: nes, genesis or apple2; empty for none. */
	QString backend() const;
	/* Its console, as a person names it: "NES", "Mega Drive", "32X",
	 * "Mega CD", "Apple II". */
	QString console() const;
};

/* `path` read: kind none where it is not a game hull plays. */
game_info read_game(const QString &path);

/* A zipped game's `inner` file written to `into`, its checksum checked;
 * false, `why` said, where it cannot be. */
bool extract_game(const QString &zip, const QString &inner, const QString &into, QString *why);

/* The endings the browser lists, as name filters ("*.nes" ...). */
QStringList game_name_filters();

/* What a machine made for it is called by default: the title in lower case,
 * words joined by '-', ASCII letters and digits only, 32 at most. */
QString game_machine_name(const QString &title);

#endif
