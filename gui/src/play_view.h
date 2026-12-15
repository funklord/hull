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
#include <QList>
#include <QMap>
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
	/* For tests: pictures held for their sound, and shown when it was
	 * heard rather than as they came. */
	int          synced() const { return held_for_sound; }
	quint16      pad() const { return sent; }
	quint8       stick() const { return stick_sent; }
	QImage       picture() const { return frame; }
	bool         hearing() const { return listen != nullptr; }
	machine_kind kind() const { return machine; }
	/* Where frame `number`'s sound starts, given where each frame's
	 * started and a frame's length in sample frames; -1 where no sound is
	 * known near it. */
	static qint64 position_for(const QMap<quint64, qint64> &starts, qint64 per_frame, quint64 number);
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
	bool focusNextPrevChild(bool next) override;

private:
	void read_frames();
	void read_sound();
	void show_picture(const QImage &image, quint64 number);
	qint64 sound_position(quint64 number) const { return position_for(sound_starts, per_frame, number); }
	void show_heard();
	void expire();
	void send_pad();
	void send_stick();
	void read_keys();
	bool closing_key(const QKeyEvent *event) const;

	QString      hull;
	QString      id;
	QProcess    *view = nullptr;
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
	/* The two streams' common clock, the frame numbers both carry: where
	 * each frame's sound starts in what was given to the speaker or the
	 * terminal, in sample frames, and how many that is so far. A picture
	 * is shown when its frame's sound is heard: on a terminal by qtty
	 * holding it (Qtty::audio_sync_next_frame), on a desktop by holding
	 * it here until ALSA has played that far. */
	QMap<quint64, qint64> sound_starts;
	qint64      given = 0;
	qint64      per_frame = 0;
	struct waiting_picture {
		QImage  image;
		qint64  position;
		qint64  since;
	};
	QList<waiting_picture> waiting;
	QTimer     *pacer = nullptr;
	int         held_for_sound = 0;
};

#endif
