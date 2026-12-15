/* play_view.cpp -- a played machine in the Screen tab; play_view.h. */

#include "play_view.h"

#include <QApplication>
#include <QKeyEvent>
#include <QPainter>
#include <QProcess>
#include <QTimer>

#include <alsa/asoundlib.h>

#ifdef HULL_QTTY
#include <qtty/audio.h>
#include <qtty/keyboard.h>
#endif

namespace {

/* A key's button, its bit in a NES's pad 1 (nes/nes.h's NES_A ...
 * NES_RIGHT), or -1: the window's own keys stay the window's. qtty gives
 * a typed printable as its text alone, the key code 0, so that is read
 * too. */
int button(const QKeyEvent *event)
{
	int key = event->key();

	if (key == 0 && event->text().size() == 1) {
		const QChar c = event->text().at(0).toLower();
		key = c == QLatin1Char('x') ? Qt::Key_X : c == QLatin1Char('z') ? Qt::Key_Z :
		      c == QLatin1Char(' ') ? Qt::Key_Space : 0;
	}
	switch (key) {
	case Qt::Key_X:      return 0;          /* A */
	case Qt::Key_Z:      return 1;          /* B */
	case Qt::Key_Space:
	case Qt::Key_Shift:  return 2;          /* Select */
	case Qt::Key_Return:
	case Qt::Key_Enter:  return 3;          /* Start */
	case Qt::Key_Up:     return 4;
	case Qt::Key_Down:   return 5;
	case Qt::Key_Left:   return 6;
	case Qt::Key_Right:  return 7;
	default:             return -1;
	}
}

/* A key's button on a Mega Drive's pad 1, its bit in hull-genesis's pad
 * (Genesis Plus GX's INPUT_UP ... INPUT_MODE), or -1: Z X C its A B C,
 * Enter Start, A S D its X Y Z, Shift Mode, as hull-genesis's own window
 * has them. */
int genesis_button(const QKeyEvent *event)
{
	int key = event->key();

	if (key == 0 && event->text().size() == 1) {
		const QChar c = event->text().at(0).toLower();
		key = c == QLatin1Char('z') ? Qt::Key_Z : c == QLatin1Char('x') ? Qt::Key_X :
		      c == QLatin1Char('c') ? Qt::Key_C : c == QLatin1Char('a') ? Qt::Key_A :
		      c == QLatin1Char('s') ? Qt::Key_S : c == QLatin1Char('d') ? Qt::Key_D : 0;
	}
	switch (key) {
	case Qt::Key_Up:     return 0;
	case Qt::Key_Down:   return 1;
	case Qt::Key_Left:   return 2;
	case Qt::Key_Right:  return 3;
	case Qt::Key_X:      return 4;          /* B */
	case Qt::Key_C:      return 5;          /* C */
	case Qt::Key_Z:      return 6;          /* A */
	case Qt::Key_Return:
	case Qt::Key_Enter:  return 7;          /* Start */
	case Qt::Key_D:      return 8;          /* Z */
	case Qt::Key_S:      return 9;          /* Y */
	case Qt::Key_A:      return 10;         /* X */
	case Qt::Key_Shift:  return 11;         /* Mode */
	default:             return -1;
	}
}

/* A key as an Apple II's code, what hull-apple2 types; -1 for none. Its
 * keyboard is ASCII: the text a key gives, or a control code. */
int apple_key(const QKeyEvent *event)
{
	switch (event->key()) {
	case Qt::Key_Return:
	case Qt::Key_Enter:     return 0x0d;
	case Qt::Key_Backspace:
	case Qt::Key_Left:      return 0x08;
	case Qt::Key_Right:     return 0x15;
	case Qt::Key_Up:        return 0x0b;
	case Qt::Key_Down:      return 0x0a;
	case Qt::Key_Escape:    return 0x1b;
	case Qt::Key_Tab:       return 0x09;
	case Qt::Key_Delete:    return 0x7f;
	default:                break;
	}
	if ((event->modifiers() & Qt::ControlModifier) && event->key() >= Qt::Key_A &&
	    event->key() <= Qt::Key_Z)
		return event->key() - Qt::Key_A + 1;
	if (event->text().size() == 1) {
		const ushort c = event->text().at(0).unicode();
		if (c < 0x7f && c != 0)
			return c;
	}
	return -1;
}

/* A key's bit in an Apple II's joystick, hull-apple2's (stick N): the
 * Alt keys its buttons, the Open and Solid Apple keys, as AppleWin's own
 * window has them; the keypad's arrows its stick. 0 for any other key,
 * the main arrows staying the Apple II's own arrow keys. */
quint8 stick_bit(const QKeyEvent *event)
{
	switch (event->key()) {
	case Qt::Key_Alt:   return 1;
	case Qt::Key_AltGr: return 2;
	default:            break;
	}
	if (!(event->modifiers() & Qt::KeypadModifier))
		return 0;
	switch (event->key()) {
	case Qt::Key_Left:  return 4;
	case Qt::Key_Right: return 8;
	case Qt::Key_Up:    return 16;
	case Qt::Key_Down:  return 32;
	default:            return 0;
	}
}

/* Where no release is reported, a press holds this long -- past a
 * terminal's delay before it repeats a key -- and each repeat this much
 * more. */
constexpr qint64 first_hold_ms  = 550;
constexpr qint64 repeat_hold_ms = 150;

}

QString play_view::keys_note(const QString &engine)
{
	if (engine == QStringLiteral("apple2"))
		return QStringLiteral("the keyboard is the Apple II's, the Alt keys its Apple keys and the "
		                      "keypad its joystick");
	if (engine == QStringLiteral("genesis"))
		return QStringLiteral("arrows, Z X C for A B C, Enter Start, A S D for X Y Z, Shift Mode");
	return QStringLiteral("arrows, X for A, Z for B, Enter Start, Space Select");
}

play_view::play_view(const QString &hull, const QString &id, QWidget *parent)
    : raster_base(parent), hull(hull), id(id)
{
	setFocusPolicy(Qt::StrongFocus);
	setMinimumSize(256, 192);
	setAttribute(Qt::WA_OpaquePaintEvent);
	clock.start();
	expiry = new QTimer(this);
	expiry->setInterval(30);
	connect(expiry, &QTimer::timeout, this, &play_view::expire);
#ifdef HULL_QTTY
	keys = new Qtty::KeyboardState(this);
	connect(keys, &Qtty::KeyboardState::pressed, this, &play_view::read_keys);
	connect(keys, &Qtty::KeyboardState::released, this, &play_view::read_keys);
#endif
}

/* A console's pad as qtty's keyboard state holds it. */
void play_view::read_keys()
{
#ifdef HULL_QTTY
	static const int nes_keys[8][2] = {
		{ Qt::Key_X, 0 }, { Qt::Key_Z, 0 }, { Qt::Key_Space, Qt::Key_Shift },
		{ Qt::Key_Return, Qt::Key_Enter }, { Qt::Key_Up, 0 }, { Qt::Key_Down, 0 },
		{ Qt::Key_Left, 0 }, { Qt::Key_Right, 0 },
	};
	static const int genesis_keys[12][2] = {
		{ Qt::Key_Up, 0 }, { Qt::Key_Down, 0 }, { Qt::Key_Left, 0 }, { Qt::Key_Right, 0 },
		{ Qt::Key_X, 0 }, { Qt::Key_C, 0 }, { Qt::Key_Z, 0 }, { Qt::Key_Return, Qt::Key_Enter },
		{ Qt::Key_D, 0 }, { Qt::Key_S, 0 }, { Qt::Key_A, 0 }, { Qt::Key_Shift, 0 },
	};
	const int (*pad_keys)[2] = machine == genesis ? genesis_keys : nes_keys;
	const int buttons = machine == genesis ? 12 : 8;
	quint16   now = 0;

	if (machine != nes && machine != genesis)
		return;
	for (int b = 0; b < buttons; b++)
		if (keys->is_down(pad_keys[b][0]) || (pad_keys[b][1] != 0 && keys->is_down(pad_keys[b][1])))
			now = static_cast<quint16>(now | (1u << b));
	held = now;
	send_pad();
#endif
}

play_view::~play_view()
{
	if (listen != nullptr) {
		listen->disconnect(this);
		listen->kill();
		listen->waitForFinished(2000);
	}
	if (view != nullptr) {
		view->disconnect(this);
		view->kill();
		view->waitForFinished(2000);
	}
	if (speaker != nullptr)
		snd_pcm_close(static_cast<snd_pcm_t *>(speaker));
#ifdef HULL_QTTY
	if (terminal_stream != 0)
		Qtty::audio_close(terminal_stream);
#endif
}

bool play_view::open(QString *why)
{
	view = new QProcess(this);
	view->setStandardErrorFile(QProcess::nullDevice());
	connect(view, &QProcess::readyReadStandardOutput, this, &play_view::read_frames);
	connect(view, &QProcess::finished, this, &play_view::ended);
	view->start(hull, { QStringLiteral("exec"), id, QStringLiteral("--"), QStringLiteral("view") });
	if (!view->waitForStarted(5000)) {
		if (why != nullptr)
			*why = QStringLiteral("%1 could not be started").arg(hull);
		return false;
	}
	/* Its sound on a desktop where ALSA's default device opens -- the
	 * sound server's, by its ALSA plugin, or the card's -- its rate set
	 * once the sound says it. A terminal under qtty, over ssh above all,
	 * has nowhere to play it. */
	snd_pcm_t *pcm = nullptr;
	if (!qApp->property("hull_tui").toBool() &&
	    snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK) == 0) {
		speaker = pcm;
		listen = new QProcess(this);
		listen->setStandardErrorFile(QProcess::nullDevice());
		connect(listen, &QProcess::readyReadStandardOutput, this, &play_view::read_sound);
		listen->start(hull, { QStringLiteral("exec"), id, QStringLiteral("--"),
		                      QStringLiteral("sound") });
	}
#ifdef HULL_QTTY
	/* Under qtty its sound goes to the terminal, where that plays it:
	 * asked once qtty drives the terminal and it has answered, not now. */
	if (qApp->property("hull_tui").toBool())
		QTimer::singleShot(500, this, &play_view::listen_to_terminal);
#endif
	return true;
}

/* The machine's sound to the terminal, through qtty's audio, where the
 * terminal plays sound; nothing where it does not. */
void play_view::listen_to_terminal()
{
#ifdef HULL_QTTY
	if (listen != nullptr || !Qtty::audio_available())
		return;
	listen = new QProcess(this);
	listen->setStandardErrorFile(QProcess::nullDevice());
	connect(listen, &QProcess::readyReadStandardOutput, this, &play_view::read_sound);
	listen->start(hull, { QStringLiteral("exec"), id, QStringLiteral("--"), QStringLiteral("sound") });
#endif
}

void play_view::read_sound()
{
	heard += listen->readAllStandardOutput();
	if (!heard_header) {
		const qsizetype end = heard.indexOf('\n');
		if (end < 0)
			return;
		/* "PROGRAM sound 2 RATE 2 s16le", then blocks (play/serve.h). */
		const QList<QByteArray> words = heard.left(end).split(' ');
		bool                    ok = false;
		const unsigned          rate = words.size() == 6 ? words[3].toUInt(&ok) : 0u;
		bool                    opened = false;
		if (ok && words[1] == "sound" && words[2] == "2" && words[4] == "2" && words[5] == "s16le" &&
		    (words[0] == "hull-nes" || words[0] == "hull-apple2" || words[0] == "hull-genesis" ||
		     words[0] == "hull-32x") &&
		    rate >= 8000 && rate <= 192000) {
#ifdef HULL_QTTY
			/* To the terminal, under qtty: its stream at the sound's own
			 * rate. */
			if (speaker == nullptr)
				opened = (terminal_stream = Qtty::audio_open(int(rate), 2)) != 0;
			else
#endif
			/* A tenth of a second of delay past the frames' own jitter. */
			opened = snd_pcm_set_params(static_cast<snd_pcm_t *>(speaker), SND_PCM_FORMAT_S16_LE,
			                            SND_PCM_ACCESS_RW_INTERLEAVED, 2, rate, 1, 100000) == 0;
		}
		if (!opened) {
			listen->kill();
			return;
		}
		heard.remove(0, end + 1);
		heard_header = true;
	}
	/* Each whole block: where its frame's sound starts noted, then its
	 * samples given out. Behind, the speaker or qtty takes less, and the
	 * rest is dropped rather than left to lag; what was taken is the
	 * clock the pictures are held to. */
	qsizetype at = 0;
	while (heard.size() - at >= 12) {
		const auto *head = reinterpret_cast<const uchar *>(heard.constData() + at);
		quint64     number = 0;
		quint32     count = 0;
		for (int i = 0; i < 8; i++)
			number |= quint64(head[i]) << (8 * i);
		for (int i = 0; i < 4; i++)
			count |= quint32(head[8 + i]) << (8 * i);
		if (heard.size() - at - 12 < qsizetype(count) * 4)
			break;
		const char *pcm_bytes = heard.constData() + at + 12;
		sound_starts.insert(number, given);
		while (sound_starts.size() > 240)
			sound_starts.erase(sound_starts.begin());
		per_frame = count;
		qint64 took = 0;
#ifdef HULL_QTTY
		if (speaker == nullptr) {
			took = Qtty::audio_write(terminal_stream, QByteArray::fromRawData(pcm_bytes, qsizetype(count) * 4)) / 4;
		} else
#endif
		if (count > 0) {
			auto             *pcm = static_cast<snd_pcm_t *>(speaker);
			snd_pcm_sframes_t wrote = snd_pcm_writei(pcm, pcm_bytes, count);
			if (wrote == -EPIPE || wrote == -ESTRPIPE) {
				snd_pcm_recover(pcm, static_cast<int>(wrote), 1);
				wrote = snd_pcm_writei(pcm, pcm_bytes, count);
			}
			took = wrote > 0 ? qint64(wrote) : 0;
		}
		given += took;
		at += 12 + qsizetype(count) * 4;
	}
	heard.remove(0, at);
}

void play_view::read_frames()
{
	pending += view->readAllStandardOutput();
	if (!headed) {
		const qsizetype end = pending.indexOf('\n');
		if (end < 0)
			return;
		/* "hull-nes view 2 256 240 rgb", or hull-apple2's with its size:
		 * then each frame after its number (play/serve.h). */
		const QList<QByteArray> words = pending.left(end).split(' ');
		bool                    w_ok = false, h_ok = false;
		if (words.size() == 6) {
			columns = words[3].toInt(&w_ok);
			rows = words[4].toInt(&h_ok);
		}
		machine = words.value(0) == "hull-nes" ? nes : words.value(0) == "hull-apple2" ? apple2 :
		          words.value(0) == "hull-genesis" || words.value(0) == "hull-32x" ? genesis : unknown;
		if (machine == unknown || !w_ok || !h_ok || words[1] != "view" || words[2] != "2" ||
		    words[5] != "rgb" || columns < 1 || rows < 1 || columns > 4096 || rows > 4096 ||
		    (machine == nes && (columns != 256 || rows != 240)) ||
		    (machine == genesis && (columns != 320 || rows != 240))) {
			machine = unknown;
			pending.clear();
			view->kill();
			return;
		}
		pending.remove(0, end + 1);
		headed = true;
	}
	const qsizetype record = 8 + qsizetype(columns) * rows * 3;
	if (pending.size() < record)
		return;
	/* The newest whole frame; any before it are passed over. */
	const qsizetype whole = pending.size() / record * record;
	const uchar    *at = reinterpret_cast<const uchar *>(pending.constData()) + whole - record;
	quint64         number = 0;
	for (int i = 0; i < 8; i++)
		number |= quint64(at[i]) << (8 * i);
	const QImage image = QImage(at + 8, columns, rows, columns * 3, QImage::Format_RGB888).copy();
	pending.remove(0, whole);
	show_picture(image, number);
}

/* Where frame `number`'s sound starts in what was given out, or -1 where
 * no sound is known near it: a frame whose sound has not come yet is
 * reckoned on from the last that has, a frame's worth a frame. */
qint64 play_view::position_for(const QMap<quint64, qint64> &starts, qint64 per_frame, quint64 number)
{
	if (starts.isEmpty() || per_frame <= 0)
		return -1;
	const auto found = starts.constFind(number);
	if (found != starts.constEnd())
		return found.value();
	const quint64 last = starts.lastKey();
	if (number < starts.firstKey() || number > last + 30)
		return -1;
	return number > last ? starts.last() + qint64(number - last) * per_frame : -1;
}

void play_view::show_picture(const QImage &image, quint64 number)
{
	const qint64 position = sound_position(number);
#ifdef HULL_QTTY
	/* On a terminal that plays the sound, the terminal holds the picture
	 * until it has played the frame's: qtty says when, on the frame it
	 * writes next. */
	if (terminal_stream != 0) {
		if (position >= 0) {
			Qtty::audio_sync_next_frame(terminal_stream, position);
			held_for_sound++;
		}
		frame = image;
		drawn++;
		update();
		return;
	}
#endif
	if (speaker == nullptr || position < 0) {
		frame = image;
		drawn++;
		update();
		return;
	}
	/* On a desktop: held here until ALSA has played that far, a quarter
	 * of a second at most, so a stalled sound does not stall the game. */
	waiting.append({ image, position, clock.isValid() ? clock.elapsed() : 0 });
	if (waiting.size() > 30)
		waiting.removeFirst();
	if (pacer == nullptr) {
		pacer = new QTimer(this);
		pacer->setInterval(4);
		connect(pacer, &QTimer::timeout, this, &play_view::show_heard);
	}
	if (!pacer->isActive())
		pacer->start();
	show_heard();
}

/* The newest held picture whose sound ALSA has played, or that has
 * waited its quarter of a second; those before it passed over. */
void play_view::show_heard()
{
	auto             *pcm = static_cast<snd_pcm_t *>(speaker);
	snd_pcm_sframes_t queued = 0;
	if (pcm == nullptr || snd_pcm_delay(pcm, &queued) != 0)
		queued = 0;
	const qint64 heard_to = given - qint64(queued);
	const qint64 now = clock.isValid() ? clock.elapsed() : 0;
	int          shown = -1;
	for (int i = 0; i < waiting.size(); i++)
		if (waiting[i].position <= heard_to || now - waiting[i].since >= 250)
			shown = i;
	if (shown >= 0) {
		frame = waiting[shown].image;
		waiting.erase(waiting.begin(), waiting.begin() + shown + 1);
		held_for_sound++;
		drawn++;
		update();
	}
	if (waiting.isEmpty() && pacer != nullptr)
		pacer->stop();
}

void play_view::paintEvent(QPaintEvent *)
{
	QPainter painter(this);

	painter.fillRect(rect(), Qt::black);
	if (frame.isNull())
		return;
	/* The largest whole multiple that fits, else the largest fit: the
	 * machine's pixels stay square and sharp where they can. */
	const int whole = qMin(width() / frame.width(), height() / frame.height());
	QSize     size = whole >= 1 ? frame.size() * whole : frame.size().scaled(this->size(), Qt::KeepAspectRatio);
	QRect     at(QPoint((width() - size.width()) / 2, (height() - size.height()) / 2), size);

	painter.drawImage(at, frame);
}

/* The key that closes a view that is a window of its own, `--play`'s:
 * Escape for a console, which has none; F12 for an Apple II, whose Escape
 * is its own. */
bool play_view::closing_key(const QKeyEvent *event) const
{
	if (!isWindow())
		return false;
	return machine == apple2 ? event->key() == Qt::Key_F12 : event->key() == Qt::Key_Escape;
}

void play_view::keyPressEvent(QKeyEvent *event)
{
	if (closing_key(event)) {
		close();
		return;
	}
	if (machine == apple2 && stick_bit(event) != 0) {
		stick_held = static_cast<quint8>(stick_held | stick_bit(event));
		send_stick();
		return;
	}
	if (machine == apple2) {
		const int key = apple_key(event);
		if (key < 0 || view == nullptr || view->state() != QProcess::Running) {
			raster_base::keyPressEvent(event);
			return;
		}
		const char byte = static_cast<char>(key);
		view->write(&byte, 1);
		return;
	}
	const int b = machine == nes ? button(event) : machine == genesis ? genesis_button(event) : -1;

	if (b < 0) {
		raster_base::keyPressEvent(event);
		return;
	}
#ifdef HULL_QTTY
	/* The keyboard state has it, and read_keys() the pad. */
	return;
#endif
	if (!releases) {
		const bool again = held & (1u << b);
		until[b] = clock.elapsed() + (again ? repeat_hold_ms : first_hold_ms);
		if (!expiry->isActive())
			expiry->start();
	}
	held = static_cast<quint16>(held | (1u << b));
	send_pad();
}

void play_view::keyReleaseEvent(QKeyEvent *event)
{
	/* An Apple II's keyboard sends a key as it is pressed, letting go
	 * saying nothing; its joystick is let go of as a NES's pad is. */
	if (machine == apple2 && stick_bit(event) != 0) {
		if (!event->isAutoRepeat()) {
			stick_held = static_cast<quint8>(stick_held & ~stick_bit(event));
			send_stick();
		}
		return;
	}
	const int b = machine == nes ? button(event) : machine == genesis ? genesis_button(event) : -1;

	if (b < 0) {
		raster_base::keyReleaseEvent(event);
		return;
	}
#ifdef HULL_QTTY
	return;
#endif
	/* A desktop's autorepeat is a release and a press together; only a
	 * real release lets go, and says releases are reported here. Under
	 * qtty none is real: a terminal reports none, and qtty makes one up
	 * right after each press (its section 5.5), which would end every
	 * press before the game had read it. */
	if (event->isAutoRepeat() || qApp->property("hull_tui").toBool())
		return;
	releases = true;
	expiry->stop();
	held = static_cast<quint16>(held & ~(1u << b));
	send_pad();
}

void play_view::focusOutEvent(QFocusEvent *event)
{
#ifdef HULL_QTTY
	keys->clear();
#endif
	held = 0;
	send_pad();
	stick_held = 0;
	send_stick();
	raster_base::focusOutEvent(event);
}

/* The keyboard is the machine's from the start: a window of its own, as
 * `--play`'s under qtty, is given the focus only once shown. */
void play_view::showEvent(QShowEvent *event)
{
	raster_base::showEvent(event);
	setFocus();
}

/* Arrows and Tab are the machine's while it has the focus. */
bool play_view::focusNextPrevChild(bool)
{
	return false;
}

void play_view::expire()
{
	const qint64 now = clock.elapsed();

	for (int b = 0; b < 12; b++)
		if ((held & (1u << b)) && until[b] <= now)
			held = static_cast<quint16>(held & ~(1u << b));
	if (held == 0)
		expiry->stop();
	send_pad();
}

/* An Apple II's joystick as hull-apple2's view takes it: a byte from $80,
 * the low six bits held. */
void play_view::send_stick()
{
	if (machine != apple2 || stick_held == stick_sent || view == nullptr ||
	    view->state() != QProcess::Running)
		return;
	stick_sent = stick_held;
	const char byte = static_cast<char>(0x80 | stick_sent);
	view->write(&byte, 1);
}

/* Pad 1 as the view takes it: a NES's a byte; a Mega Drive's two halves,
 * each a byte -- under $80 up, down, left, right, B, C and A, from $80
 * Start, Z, Y, X and Mode -- only the half that changed sent. */
void play_view::send_pad()
{
	if ((machine != nes && machine != genesis) || held == sent || view == nullptr ||
	    view->state() != QProcess::Running)
		return;
	if (machine == nes) {
		sent = held;
		const char byte = static_cast<char>(sent);
		view->write(&byte, 1);
		return;
	}
	if ((held ^ sent) & 0x7Fu) {
		const char low = static_cast<char>(held & 0x7Fu);
		view->write(&low, 1);
	}
	if ((held ^ sent) & 0xF80u) {
		const char high = static_cast<char>(0x80u | ((held >> 7) & 0x1Fu));
		view->write(&high, 1);
	}
	sent = held;
}
