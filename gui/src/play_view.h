/* play_view.h -- a played machine in hull-gui's Screen tab, its F8 window
 * and `--play`: a NES's or a Mega Drive's game (project.md section 5.0,
 * nes; #genesis) or an Apple II (#apple2). `hull exec ID -- view` gives its frames, drawn as they
 * come, and takes its keyboard; `-- sound` its sound, played on a
 * desktop. The header the view opens with says which machine it is, so
 * the keyboard is a console's pad 1 or an Apple II's keys -- wherever the
 * window is, on the desktop or on a terminal under qtty, over ssh. */

#ifndef HULL_GUI_PLAY_VIEW_H
#define HULL_GUI_PLAY_VIEW_H

#include <QByteArray>
#include <QElapsedTimer>
#include <QImage>
#include <QString>

#include "raster_base.h"

class QKeyEvent;
class QProcess;
class QTimer;
#ifdef HULL_QTTY
namespace Qtty {
class KeyboardState;
}
#endif

class play_view : public raster_base {
	Q_OBJECT

public:
	/* Which machine the view said it is, from its header. */
	enum machine_kind { unknown, nes, apple2, genesis };

	play_view(const QString &hull, const QString &id, QWidget *parent = nullptr);
	~play_view() override;
	/* Starts the view; false, `why` saying why, where it cannot. */
	bool open(QString *why);
	/* For tests: frames drawn, pad 1 as last sent, the picture, and
	 * whether its sound is asked for (on a desktop, not under qtty). */
	int          frames() const { return drawn; }
	/* A desktop's speaker: it plays once it holds sound_start_ms, and a
	 * block is given it unless it is playing and holds sound_limit_ms.
	 * One not playing yet is always given more, or it never would: 0.90-035
	 * dropped at 50 ms what had to reach 64 ms to start, and was silent. */
	static constexpr unsigned sound_start_ms = 40;
	static constexpr unsigned sound_limit_ms = 80;
	static bool takes_sound(bool playing, qint64 queued, unsigned rate)
	{
		return !playing || queued <= qint64(rate) * sound_limit_ms / 1000;
	}
	/* For tests: sound blocks dropped on a desktop. */
	int          sound_drops() const { return sound_dropped; }
	quint16      pad() const { return sent; }
	quint8       stick() const { return stick_sent; }
	QImage       picture() const { return frame; }
	bool         hearing() const { return listen != nullptr; }
	machine_kind kind() const { return machine; }
	/* Why the view ended having shown nothing, hull's own words for it --
	 * the machine is not running, most often -- or empty. */
	QString      refusal() const { return drawn > 0 ? QString() : said; }
	/* What a machine's keyboard is, for the window that shows it. */
	static QString keys_note(const QString &engine);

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
	void resizeEvent(QResizeEvent *event) override;
	bool focusNextPrevChild(bool next) override;

private:
	void read_frames();
	void read_sound();
	void show_picture(const QImage &image, quint64 number);
	QRect picture_rect() const;
	void expire();
	void send_pad();
	void send_stick();
	void read_keys();
	bool closing_key(const QKeyEvent *event) const;

	QString      hull;
	QString      id;
	QProcess    *view = nullptr;
	QString      said;            /* the view's stderr, for refusal() */
	QByteArray   pending;
	bool         headed = false;
	machine_kind machine = unknown;
	int          columns = 0, rows = 0;   /* the frame's size, from the header */
	QImage       frame;
	int          drawn = 0;
#ifdef HULL_QTTY
	/* Built with qtty, the keys held are its keyboard state's: real
	 * releases where the terminal reports them (kitty's protocol) or the
	 * desktop does, a hold where it does not. */
	Qtty::KeyboardState *keys = nullptr;
#endif
	/* A console's pad 1: the buttons held -- a NES's eight, or a Mega
	 * Drive's twelve, Genesis Plus GX's INPUT_ bits -- and, built without
	 * qtty, when each lets go where the keyboard says nothing of
	 * releases. */
	quint16   held = 0;
	quint16   sent = 0;
	/* An Apple II's joystick (hull-apple2's (stick N) bits): its buttons
	 * the Alt keys, its stick the keypad's arrows. */
	quint8    stick_held = 0;
	quint8    stick_sent = 0;
	bool      releases = false;
	qint64    until[12] = {};
	QElapsedTimer clock;
	QTimer   *expiry = nullptr;
	/* Its sound, `hull exec ID -- sound`, played where a device is. */
	QProcess   *listen = nullptr;
	QByteArray  heard;
	bool        heard_header = false;
	void       *speaker = nullptr;   /* ALSA's snd_pcm_t, opened where it can be */
	/* Or, under qtty, the terminal's: a stream of qtty's audio, where the
	 * terminal plays sound (BeerSSH's media APC), the person being at it
	 * rather than at this host. 0: none. */
	int         terminal_stream = 0;
	void        listen_to_terminal();
	/* The frame the picture shown is, by the number the view stream
	 * carries (play/serve.h). */
	quint64     shown_frame = 0;
	unsigned    sound_rate = 0;
	int         sound_dropped = 0;
};

#endif
