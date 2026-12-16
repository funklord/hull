/* raster_base.h -- the base of hull-gui's views of a machine's screen
 * (play_view, vnc_view, phone_view): qtty's RasterWidget where hull-gui is
 * built with qtty, so a frame reaches a terminal as well as it can draw it
 * -- a picture, or dithered blocks -- and a plain QWidget where it is not.
 * Either way the view paints with QPainter in paintEvent(), and its
 * scaling and where a click lands stay its own.
 *
 * A machine's screen drawn larger than it is goes to a terminal at its own
 * pixels, the terminal enlarging it: screen_cap() asks qtty for a picture
 * of the whole view in which the screen comes out at its own size, and
 * screen_draw() then draws it pixel for pixel. */

#ifndef HULL_GUI_RASTER_BASE_H
#define HULL_GUI_RASTER_BASE_H

#ifdef HULL_QTTY
#include <qtty/raster_widget.h>
using raster_base = Qtty::RasterWidget;
#else
#include <QWidget>
using raster_base = QWidget;
#endif

#include <QImage>
#include <QPainter>
#include <QRect>

#include <cmath>

/* The picture a terminal is sent of `view`, no larger than has `frame`,
 * shown at `at` in it, at its own size. A pixel over on each axis, qtty
 * rounding down; the same cap again is not set, since setting it paints. */
inline void screen_cap(raster_base *view, const QRect &at, const QImage &frame)
{
#ifdef HULL_QTTY
	int cap = 0;

	if (!frame.isNull() && !at.isEmpty()) {
		const double across = std::ceil(double(view->width()) * frame.width() / at.width()) + 1;
		const double down   = std::ceil(double(view->height()) * frame.height() / at.height()) + 1;
		if (across * down < 1e8)
			cap = int(across * down);
	}
	if (view->max_picture_pixels() != cap)
		view->set_max_picture_pixels(cap);
#else
	(void)view;
	(void)at;
	(void)frame;
#endif
}

/* `frame` at `at`: where that comes to within a few of the frame's own
 * pixels on what is painted, pixel for pixel, so that none is doubled or
 * left out by a scale of 1.003. */
inline void screen_draw(QPainter &painter, const QRect &at, const QImage &frame)
{
	const QRectF on = painter.deviceTransform().mapRect(QRectF(at));

	if (painter.deviceTransform().isIdentity() || std::abs(on.width() - frame.width()) > 3 ||
	    std::abs(on.height() - frame.height()) > 3) {
		painter.drawImage(at, frame);
		return;
	}
	const QTransform was = painter.worldTransform();

	painter.setWorldTransform(QTransform::fromTranslate(std::floor(on.x()), std::floor(on.y())) *
	                          painter.deviceTransform().inverted() * was);
	painter.drawImage(0, 0, frame);
	painter.setWorldTransform(was);
}

#endif
