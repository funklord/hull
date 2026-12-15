/* icons.h -- the window's icons: the desktop's theme where it draws, a
 * painted fallback where it does not, and a machine's state painted
 * always, as VirtualBox's manager draws its own. */

#ifndef HULL_GUI_ICONS_H
#define HULL_GUI_ICONS_H

#include <QIcon>
#include <QString>

/* The icon theme set where Qt's own draws nothing -- on TDE, where Qt
 * names `hicolor` and every toolbar icon is blank: the theme kdeglobals
 * names, else one installed that carries action icons. Once, at start. */
void icons_follow_desktop();

/* A freedesktop icon by `name`, else a painted `fallback`: "start",
 * "stop", "pause", "new", "add", "settings", "terminal", "screen",
 * "container", "computer", "board", "phone", "folder", "game", "disc". */
QIcon themed_icon(const QString &name, const QString &fallback);

/* A machine's state as a dot: running green, paused or starting amber,
 * else grey. */
QIcon state_icon(const QString &state);

#endif
