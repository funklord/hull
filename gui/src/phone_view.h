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
#include <QWidget>

class QProcess;
class QTimer;

class phone_view : public QWidget {
	Q_OBJECT

public:
	/* `link` the engine's hull/phone/ADDRESS; `hull` and `id` to send
	 * touches with. */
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
	QRect  shown() const;
	QPoint on_phone(QPoint at) const;
	void   send(const QStringList &input);
	void   send_next();

	QString        hull;
	QString        id;
	QString        link;
	const uchar   *map = nullptr;
	size_t         map_length = 0;
	quint32        last_count = ~0u;
	QImage         frame;
	QTimer        *timer = nullptr;
	QPoint         pressed;
	qint64         pressed_at = 0;
	/* What is still to be sent, each the words after `input`, and the
	 * `hull exec` sending one: a key's process started before the last
	 * has ended could reach the phone first. */
	QList<QStringList> queue;
	QProcess          *sending = nullptr;
};

#endif
