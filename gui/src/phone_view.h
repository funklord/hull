/* phone_view.h -- a phone's screen in hull-gui's Screen tab (project.md
 * section 5.4): the emulator's frame in shared memory, read through the
 * engine's hull/phone/ADDRESS link and drawn as it changes; a click is a
 * tap on the phone, a drag a swipe and a key typed the phone's, by `hull
 * exec ID -- input ...`, one at a time and in order. */

#ifndef HULL_GUI_PHONE_VIEW_H
#define HULL_GUI_PHONE_VIEW_H

#include <QImage>
#include <QList>
#include <QPoint>
#include <QString>
#include <QStringList>
#include "raster_base.h"

class QKeyEvent;
class QProcess;
class QTimer;

/* A phone's touches and keys by `hull exec ID -- input ...`: a tap, a
 * swipe, text and key codes, sent one after another -- two processes
 * started together can reach the phone in either order -- and a
 * character typed while the last is on its way joining the next text.
 * The phone's own touchscreen events, where a VNC pointer would be a
 * mouse (a Cuttlefish phone has no touchscreen but WebRTC's). */
class phone_input : public QObject {
	Q_OBJECT

public:
	phone_input(const QString &hull, const QString &id, QObject *parent);
	/* A click, from and to the same place, a tap; else a swipe over
	 * `ms`. Points in the phone's screen. */
	void touch(QPoint from, QPoint to, qint64 ms);
	/* A key as phone_view takes it: false where it is not the phone's
	 * (a chord with Ctrl, Alt or Meta, or nothing typable). */
	bool key(QKeyEvent *event);

private:
	void send(const QStringList &input);
	void send_next();

	QString            hull;
	QString            id;
	QList<QStringList> queue;
	QProcess          *sending = nullptr;
};

class phone_view : public raster_base {
	Q_OBJECT

public:
	/* `link` the engine's hull/phone/ADDRESS; `hull` and `id` to send
	 * touches with. Empty for a real phone, which has no frame here: its
	 * own, by `hull screenshot ID -`, one after another while the view is
	 * there, a picture or two a second, and nothing asked of it after. */
	phone_view(const QString &hull, const QString &id, const QString &link,
	           QWidget *parent = nullptr);
	~phone_view() override;
	/* Whether the frame could be mapped; `why` says why not. */
	bool open(QString *why);
	/* The frame's size, empty before the first. For tests. */
	QSize frame_size() const { return frame.size(); }

protected:
	void paintEvent(QPaintEvent *event) override;
	void mousePressEvent(QMouseEvent *event) override;
	void mouseReleaseEvent(QMouseEvent *event) override;
	void keyPressEvent(QKeyEvent *event) override;
	bool focusNextPrevChild(bool next) override;

private:
	void   poll_frame();
	void   ask_picture();
	QRect  folded(QSize whole, QSize *points) const;
	QRect  shown() const;
	QPoint on_phone(QPoint at) const;

	QString        hull;
	QString        id;
	QString        link;
	const uchar   *map = nullptr;
	size_t         map_length = 0;
	quint32        last_count = ~0u;
	QRect          part;       /* of the frame, the display's: all but when folded */
	QSize          points;     /* that display's own size, which touches are in */
	QImage         frame;
	QTimer        *timer = nullptr;
	QPoint         pressed;
	qint64         pressed_at = 0;
	phone_input   *input = nullptr;
	QProcess      *asking = nullptr;
};

#endif
