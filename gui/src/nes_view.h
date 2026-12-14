/* nes_view.h -- a NES machine's game in hull-gui's Screen tab (project.md
 * section 5.0, nes): `hull exec ID -- view`, its frames drawn as they
 * come and the keyboard its pad 1, so the game is played wherever the
 * window is -- on the desktop, or on a terminal under qtty, over ssh. */

#ifndef HULL_GUI_NES_VIEW_H
#define HULL_GUI_NES_VIEW_H

#include <QByteArray>
#include <QElapsedTimer>
#include <QImage>
#include <QString>
#include <QWidget>

class QKeyEvent;
class QProcess;
class QTimer;

class nes_view : public QWidget {
	Q_OBJECT

public:
	nes_view(const QString &hull, const QString &id, QWidget *parent = nullptr);
	~nes_view() override;
	/* Starts the view; false, `why` saying why, where it cannot. */
	bool open(QString *why);
	/* For tests: frames drawn, and pad 1 as last sent. */
	int     frames() const { return drawn; }
	quint8  pad() const { return sent; }
	QImage  picture() const { return frame; }
	/* Whether its sound is asked for: on a desktop, not under qtty. */
	bool    hearing() const { return listen != nullptr; }

signals:
	/* The view's stream ended: the machine stopped, or hull could not
	 * reach it. */
	void ended();

protected:
	void paintEvent(QPaintEvent *event) override;
	void keyPressEvent(QKeyEvent *event) override;
	void keyReleaseEvent(QKeyEvent *event) override;
	void focusOutEvent(QFocusEvent *event) override;
	void showEvent(QShowEvent *event) override;
	bool focusNextPrevChild(bool next) override;

private:
	void read_frames();
	void read_sound();
	void expire();
	void send_pad();

	QString   hull;
	QString   id;
	QProcess *view = nullptr;
	QByteArray pending;
	bool      headed = false;
	QImage    frame;
	int       drawn = 0;
	/* Pad 1: the buttons held, and when each lets go where the
	 * keyboard says nothing of releases (a terminal's). */
	quint8    held = 0;
	quint8    sent = 0;
	bool      releases = false;
	qint64    until[8] = {};
	QElapsedTimer clock;
	QTimer   *expiry = nullptr;
	/* Its sound, `hull exec ID -- sound`, played where a device is. */
	QProcess   *listen = nullptr;
	QByteArray  heard;
	bool        heard_header = false;
	void       *speaker = nullptr;   /* ALSA's snd_pcm_t, opened where it can be */
};

#endif
