/* vnc_view.h -- a machine's screen by VNC in hull-gui's Screen tab, for
 * a machine with no local display: `(display vnc)` serves it at the
 * machine's address, port 5900 -- a Cuttlefish phone's only way out, its
 * qemu having no D-Bus display (project.md section 5.4). RFB 3.8, no
 * authentication, raw frames; the mouse and keyboard the machine's. */

#ifndef HULL_GUI_VNC_VIEW_H
#define HULL_GUI_VNC_VIEW_H

#include <QByteArray>
#include <QHash>
#include <QImage>
#include <QString>
#include "raster_base.h"

class QSocketNotifier;
class phone_input;

class vnc_view : public raster_base {
	Q_OBJECT

public:
	vnc_view(const QString &address, quint16 port, QWidget *parent = nullptr);
	~vnc_view() override;
	/* Whether a connection could be begun; `why` says why not. */
	bool open(QString *why);
	/* The frame's size, empty before the first. For tests. */
	QSize frame_size() const { return frame.size(); }
	/* A phone's: a click its tap and a drag its swipe, by `input`, where
	 * VNC's pointer would be a mouse it has instead of a touchscreen. */
	void set_touch(phone_input *input) { touch = input; }

protected:
	void paintEvent(QPaintEvent *event) override;
	void mousePressEvent(QMouseEvent *event) override;
	void mouseReleaseEvent(QMouseEvent *event) override;
	void mouseMoveEvent(QMouseEvent *event) override;
	void wheelEvent(QWheelEvent *event) override;
	void keyPressEvent(QKeyEvent *event) override;
	void keyReleaseEvent(QKeyEvent *event) override;
	void focusOutEvent(QFocusEvent *event) override;
	bool focusNextPrevChild(bool next) override;
	bool event(QEvent *event) override;

private:
	enum stage { VERSION, SECURITY, RESULT, INIT, NAME, RUNNING, CLOSED };

	void   readable();
	bool   step();
	void   put(const QByteArray &bytes);
	void   ask(bool incremental);
	void   close_link(const QString &why);
	QRect  shown() const;
	QPoint on_screen(QPoint at) const;
	void   pointer(QPoint at, Qt::MouseButtons buttons, quint8 extra = 0u);
	void   key(QKeyEvent *event, bool down);
	void   send_key(quint32 sym, bool down);

	QString          address;
	quint16          port;
	int              fd = -1;
	QSocketNotifier *reading = nullptr;
	QByteArray       in;
	stage            at_stage = VERSION;
	quint32          name_length = 0;
	/* A frame update being read: its rectangles still to come. */
	int              rects_left = -1;
	QImage           frame;
	QHash<quint32, quint32> pressed_keys;   /* native scan code -> keysym sent */
	phone_input            *touch = nullptr;
	QPoint                  pressed;
	qint64                  pressed_at = 0;
};

#endif
