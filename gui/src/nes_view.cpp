/* nes_view.cpp -- a NES machine's game in the Screen tab; nes_view.h. */

#include "nes_view.h"

#include <QApplication>
#include <QKeyEvent>
#include <QPainter>
#include <QProcess>
#include <QTimer>

#include <alsa/asoundlib.h>

namespace {

constexpr int frame_bytes = 256 * 240 * 3;
const char    header[] = "hull-nes view 1 256 240 rgb";

/* A key's button, its bit in pad 1 (nes/nes.h's NES_A ... NES_RIGHT), or
 * -1: the window's own keys stay the window's. qtty gives a typed
 * printable as its text alone, the key code 0, so that is read too. */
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

/* Where no release is reported, a press holds this long -- past a
 * terminal's delay before it repeats a key -- and each repeat this much
 * more. */
constexpr qint64 first_hold_ms  = 550;
constexpr qint64 repeat_hold_ms = 150;

}

nes_view::nes_view(const QString &hull, const QString &id, QWidget *parent)
    : QWidget(parent), hull(hull), id(id)
{
	setFocusPolicy(Qt::StrongFocus);
	setMinimumSize(256, 240);
	setAttribute(Qt::WA_OpaquePaintEvent);
	clock.start();
	expiry = new QTimer(this);
	expiry->setInterval(30);
	connect(expiry, &QTimer::timeout, this, &nes_view::expire);
}

nes_view::~nes_view()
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
}

bool nes_view::open(QString *why)
{
	view = new QProcess(this);
	view->setStandardErrorFile(QProcess::nullDevice());
	connect(view, &QProcess::readyReadStandardOutput, this, &nes_view::read_frames);
	connect(view, &QProcess::finished, this, &nes_view::ended);
	view->start(hull, { QStringLiteral("exec"), id, QStringLiteral("--"), QStringLiteral("view") });
	if (!view->waitForStarted(5000)) {
		if (why != nullptr)
			*why = QStringLiteral("%1 could not be started").arg(hull);
		return false;
	}
	/* Its sound on a desktop where ALSA's default device opens -- the
	 * sound server's, by its ALSA plugin, or the card's; a tenth of a
	 * second of delay past the frames' own jitter. A terminal under qtty,
	 * over ssh above all, has nowhere to play it. */
	snd_pcm_t *pcm = nullptr;
	if (!qApp->property("hull_tui").toBool() &&
	    snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK) == 0) {
		if (snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, 48000,
		                       1, 100000) != 0) {
			snd_pcm_close(pcm);
			pcm = nullptr;
		}
	}
	if (pcm != nullptr) {
		speaker = pcm;
		listen = new QProcess(this);
		listen->setStandardErrorFile(QProcess::nullDevice());
		connect(listen, &QProcess::readyReadStandardOutput, this, &nes_view::read_sound);
		listen->start(hull, { QStringLiteral("exec"), id, QStringLiteral("--"),
		                      QStringLiteral("sound") });
	}
	return true;
}

void nes_view::read_sound()
{
	heard += listen->readAllStandardOutput();
	if (!heard_header) {
		const qsizetype end = heard.indexOf('\n');
		if (end < 0)
			return;
		if (heard.left(end) != "hull-nes sound 1 48000 2 s16le") {
			listen->kill();
			return;
		}
		heard.remove(0, end + 1);
		heard_header = true;
	}
	/* Whole frames of samples, and only what the device has room for:
	 * behind, it drops rather than lags; an underrun is recovered. */
	auto *pcm = static_cast<snd_pcm_t *>(speaker);
	const snd_pcm_uframes_t frames = static_cast<snd_pcm_uframes_t>(heard.size() / 4);
	if (frames > 0) {
		snd_pcm_sframes_t wrote = snd_pcm_writei(pcm, heard.constData(), frames);
		if (wrote == -EPIPE || wrote == -ESTRPIPE)
			snd_pcm_recover(pcm, static_cast<int>(wrote), 1);
	}
	heard.remove(0, heard.size() / 4 * 4);
}

void nes_view::read_frames()
{
	pending += view->readAllStandardOutput();
	if (!headed) {
		const qsizetype end = pending.indexOf('\n');
		if (end < 0)
			return;
		if (pending.left(end) != header) {
			pending.clear();
			view->kill();
			return;
		}
		pending.remove(0, end + 1);
		headed = true;
	}
	if (pending.size() < frame_bytes)
		return;
	/* The newest whole frame; any before it are passed over. */
	const qsizetype whole = pending.size() / frame_bytes * frame_bytes;
	frame = QImage(reinterpret_cast<const uchar *>(pending.constData()) + whole - frame_bytes,
	               256, 240, 256 * 3, QImage::Format_RGB888).copy();
	pending.remove(0, whole);
	drawn++;
	update();
}

void nes_view::paintEvent(QPaintEvent *)
{
	QPainter painter(this);

	painter.fillRect(rect(), Qt::black);
	if (frame.isNull())
		return;
	/* The largest whole multiple that fits, else the largest fit: a
	 * NES's pixels stay square and sharp where they can. */
	const int whole = qMin(width() / 256, height() / 240);
	QSize     size = whole >= 1 ? QSize(256 * whole, 240 * whole) :
	                 QSize(256, 240).scaled(this->size(), Qt::KeepAspectRatio);
	QRect     at(QPoint((width() - size.width()) / 2, (height() - size.height()) / 2), size);

	painter.drawImage(at, frame);
}

void nes_view::keyPressEvent(QKeyEvent *event)
{
	const int b = button(event);

	/* Escape closes a view that is a window of its own, `--play`'s. */
	if (b < 0 && event->key() == Qt::Key_Escape && isWindow()) {
		close();
		return;
	}
	if (b < 0) {
		QWidget::keyPressEvent(event);
		return;
	}
	if (!releases) {
		const bool again = held & (1u << b);
		until[b] = clock.elapsed() + (again ? repeat_hold_ms : first_hold_ms);
		if (!expiry->isActive())
			expiry->start();
	}
	held = static_cast<quint8>(held | (1u << b));
	send_pad();
}

void nes_view::keyReleaseEvent(QKeyEvent *event)
{
	const int b = button(event);

	if (b < 0) {
		QWidget::keyReleaseEvent(event);
		return;
	}
	/* A desktop's autorepeat is a release and a press together; only a
	 * real release lets go, and says releases are reported here. Under
	 * qtty none is real: a terminal reports none, and qtty makes one up
	 * right after each press (its section 5.5), which would end every
	 * press before the game had read it. */
	if (event->isAutoRepeat() || qApp->property("hull_tui").toBool())
		return;
	releases = true;
	expiry->stop();
	held = static_cast<quint8>(held & ~(1u << b));
	send_pad();
}

void nes_view::focusOutEvent(QFocusEvent *event)
{
	held = 0;
	send_pad();
	QWidget::focusOutEvent(event);
}

/* The keyboard is the pad's from the start: a window of its own, as
 * `--play`'s under qtty, is given the focus only once shown. */
void nes_view::showEvent(QShowEvent *event)
{
	QWidget::showEvent(event);
	setFocus();
}

/* Arrows and Tab are the pad's while the game has the focus. */
bool nes_view::focusNextPrevChild(bool)
{
	return false;
}

void nes_view::expire()
{
	const qint64 now = clock.elapsed();

	for (int b = 0; b < 8; b++)
		if ((held & (1u << b)) && until[b] <= now)
			held = static_cast<quint8>(held & ~(1u << b));
	if (held == 0)
		expiry->stop();
	send_pad();
}

void nes_view::send_pad()
{
	if (held == sent || view == nullptr || view->state() != QProcess::Running)
		return;
	sent = held;
	const char byte = static_cast<char>(sent);
	view->write(&byte, 1);
}
