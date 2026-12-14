/* raster_base.h -- the base of hull-gui's views of a machine's screen
 * (play_view, vnc_view, phone_view): qtty's RasterWidget where hull-gui is
 * built with qtty, so a frame reaches a terminal as well as it can draw it
 * -- a picture, or dithered blocks -- and a plain QWidget where it is not.
 * Either way the view paints with QPainter in paintEvent(), and its
 * scaling and where a click lands stay its own. */

#ifndef HULL_GUI_RASTER_BASE_H
#define HULL_GUI_RASTER_BASE_H

#ifdef HULL_QTTY
#include <qtty/raster_widget.h>
using raster_base = Qtty::RasterWidget;
#else
#include <QWidget>
using raster_base = QWidget;
#endif

#endif
