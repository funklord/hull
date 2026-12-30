/*
 * vnc_view.cpp -- see vnc_view.h.
 *
 * RFC 6143's client, as little of it as a screen needs: version 3.8,
 * security None, a 32-bit true-colour format the frame is stored in as
 * it comes (blue, green, red, pad: QImage's RGB32 on a little-endian
 * host), the raw encoding every server speaks and the DesktopSize
 * pseudo-encoding, a guest changing its mode. A frame update asks for the
 * next, incremental, so the server sends what changes as it changes.
 */

#include "vnc_view.h"

#include "phone_view.h"

#include <QDateTime>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QSocketNotifier>
#include <QWheelEvent>

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstring>

static const qint32 RAW = 0;
static const qint32 DESKTOP_SIZE = -223;

static quint16 u16(const QByteArray &b, int at)
{
	return (quint16)(((quint8)b[at] << 8) | (quint8)b[at + 1]);
}

static quint32 u32(const QByteArray &b, int at)
{
	return ((quint32)(quint8)b[at] << 24) | ((quint32)(quint8)b[at + 1] << 16) |
	       ((quint32)(quint8)b[at + 2] << 8) | (quint32)(quint8)b[at + 3];
}

static void add16(QByteArray &b, quint16 v)
{
	b.append((char)(v >> 8));
	b.append((char)v);
}

static void add32(QByteArray &b, quint32 v)
{
	add16(b, (quint16)(v >> 16));
	add16(b, (quint16)v);
}

vnc_view::vnc_view(const QString &host, quint16 at_port, QWidget *parent)
    : raster_base(parent), address(host), port(at_port)
{
	setMinimumSize(320, 240);
	setFocusPolicy(Qt::StrongFocus);
	setMouseTracking(true);
	setAccessibleName(QStringLiteral("The screen at %1:%2").arg(host).arg(at_port));
}

vnc_view::~vnc_view()
{
	if (fd >= 0)
		::close(fd);
}

bool vnc_view::open(QString *why)
{
	struct sockaddr_in to;

	memset(&to, 0, sizeof to);
	to.sin_family = AF_INET;
	to.sin_port = htons(port);
	if (inet_pton(AF_INET, address.toLatin1().constData(), &to.sin_addr) != 1) {
		*why = QStringLiteral("its address is not IPv4");
		return false;
	}
	fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0 || ::connect(fd, (struct sockaddr *)&to, sizeof to) != 0) {
		*why = QStringLiteral("nothing answers VNC at %1:%2").arg(address).arg(port);
		if (fd >= 0)
			::close(fd);
		fd = -1;
		return false;
	}
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
	reading = new QSocketNotifier((qintptr)fd, QSocketNotifier::Read, this);
	connect(reading, &QSocketNotifier::activated, this, &vnc_view::readable);
	return true;
}

void vnc_view::close_link(const QString &why)
{
	if (reading != nullptr)
		reading->setEnabled(false);
	if (fd >= 0)
		::close(fd);
	fd = -1;
	at_stage = CLOSED;
	setToolTip(why);
	update();
}

/* Whole writes: what is sent is small, and a socket on loopback takes it. */
void vnc_view::put(const QByteArray &bytes)
{
	for (qsizetype done = 0; fd >= 0 && done < bytes.size();) {
		ssize_t n = ::send(fd, bytes.constData() + done, (size_t)(bytes.size() - done), MSG_NOSIGNAL);

		if (n < 0 && (errno == EAGAIN || errno == EINTR))
			continue;
		if (n <= 0) {
			close_link(QStringLiteral("the server went away"));
			return;
		}
		done += n;
	}
}

void vnc_view::ask(bool incremental)
{
	QByteArray b;

	b.append((char)3);
	b.append((char)(incremental ? 1 : 0));
	add16(b, 0);
	add16(b, 0);
	add16(b, (quint16)frame.width());
	add16(b, (quint16)frame.height());
	put(b);
}

void vnc_view::readable()
{
	char buffer[65536];

	for (;;) {
		ssize_t n = ::recv(fd, buffer, sizeof buffer, 0);

		if (n > 0) {
			in.append(buffer, (qsizetype)n);
			continue;
		}
		if (n == 0) {
			close_link(QStringLiteral("the server closed the connection"));
			return;
		}
		if (errno == EINTR)
			continue;
		break;
	}
	while (at_stage != CLOSED && step())
		;
}

/* One step of the protocol from what has come: true while it moved. */
bool vnc_view::step()
{
	switch (at_stage) {
	case VERSION:
		if (in.size() < 12)
			return false;
		if (!in.startsWith("RFB ")) {
			close_link(QStringLiteral("not a VNC server"));
			return false;
		}
		in.remove(0, 12);
		put(QByteArrayLiteral("RFB 003.008\n"));
		at_stage = SECURITY;
		return true;
	case SECURITY: {
		if (in.size() < 1 || in.size() < 1 + (quint8)in[0])
			return false;
		const int count = (quint8)in[0];

		if (!in.mid(1, count).contains((char)1)) {
			close_link(QStringLiteral("the server asks for a password, which hull-gui has none of"));
			return false;
		}
		in.remove(0, 1 + count);
		put(QByteArray(1, (char)1));
		at_stage = RESULT;
		return true;
	}
	case RESULT:
		if (in.size() < 4)
			return false;
		if (u32(in, 0) != 0u) {
			close_link(QStringLiteral("the server refused the connection"));
			return false;
		}
		in.remove(0, 4);
		put(QByteArray(1, (char)1));   /* shared: other viewers stay */
		at_stage = INIT;
		return true;
	case INIT:
		if (in.size() < 24)
			return false;
		frame = QImage(u16(in, 0), u16(in, 2), QImage::Format_RGB32);
		frame.fill(Qt::black);
		name_length = u32(in, 20);
		in.remove(0, 24);
		at_stage = NAME;
		return true;
	case NAME: {
		if ((quint32)in.size() < name_length)
			return false;
		in.remove(0, (qsizetype)name_length);
		QByteArray b;

		/* SetPixelFormat: 32 bits, depth 24, little-endian, true colour,
		 * 255 each, red at 16, green 8, blue 0. */
		b.append((char)0);
		b.append(QByteArray(3, 0));
		b.append((char)32);
		b.append((char)24);
		b.append((char)0);
		b.append((char)1);
		add16(b, 255);
		add16(b, 255);
		add16(b, 255);
		b.append((char)16);
		b.append((char)8);
		b.append((char)0);
		b.append(QByteArray(3, 0));
		/* SetEncodings: raw, and DesktopSize. */
		b.append((char)2);
		b.append((char)0);
		add16(b, 2);
		add32(b, (quint32)RAW);
		add32(b, (quint32)DESKTOP_SIZE);
		put(b);
		at_stage = RUNNING;
		updateGeometry();
		ask(false);
		return true;
	}
	case RUNNING:
		if (rects_left < 0) {
			if (in.isEmpty())
				return false;
			switch ((quint8)in[0]) {
			case 0:   /* FramebufferUpdate */
				if (in.size() < 4)
					return false;
				rects_left = u16(in, 2);
				in.remove(0, 4);
				return true;
			case 1:   /* SetColourMapEntries: not in true colour */
				if (in.size() < 6 || in.size() < 6 + 6 * u16(in, 4))
					return false;
				in.remove(0, 6 + 6 * u16(in, 4));
				return true;
			case 2:   /* Bell */
				in.remove(0, 1);
				return true;
			case 3:   /* ServerCutText */
				if (in.size() < 8 || (quint32)in.size() < 8u + u32(in, 4))
					return false;
				in.remove(0, 8 + (qsizetype)u32(in, 4));
				return true;
			default:
				close_link(QStringLiteral("the server sent a message of no known kind"));
				return false;
			}
		}
		if (rects_left == 0) {
			rects_left = -1;
			screen_cap(this, shown(), frame);
			update();
			ask(true);
			return true;
		}
		if (in.size() < 12)
			return false;
		{
			const int    x = u16(in, 0);
			const int    y = u16(in, 2);
			const int    w = u16(in, 4);
			const int    h = u16(in, 6);
			const qint32 encoding = (qint32)u32(in, 8);

			if (encoding == DESKTOP_SIZE) {
				in.remove(0, 12);
				frame = QImage(w, h, QImage::Format_RGB32);
				frame.fill(Qt::black);
				rects_left--;
				updateGeometry();
				return true;
			}
			if (encoding != RAW) {
				close_link(QStringLiteral("the server sent an encoding not asked for"));
				return false;
			}
			const qsizetype bytes = (qsizetype)w * h * 4;

			if (in.size() < 12 + bytes)
				return false;
			for (int row = 0; row < h; row++) {
				if (y + row >= frame.height())
					break;
				const int copy = qMin(w, frame.width() - x);

				if (copy > 0)
					memcpy(frame.scanLine(y + row) + x * 4, in.constData() + 12 + (qsizetype)row * w * 4,
					       (size_t)copy * 4u);
			}
			in.remove(0, 12 + bytes);
			rects_left--;
			return true;
		}
	case CLOSED:
		return false;
	}
	return false;
}

/* Where the frame is drawn: as large as fits, its shape kept, centred. */
QRect vnc_view::shown() const
{
	if (frame.isNull())
		return QRect();
	QSize size = frame.size().scaled(this->size(), Qt::KeepAspectRatio);

	return QRect(QPoint((width() - size.width()) / 2, (height() - size.height()) / 2), size);
}

QPoint vnc_view::on_screen(QPoint at) const
{
	const QRect where = shown();

	if (where.isEmpty())
		return QPoint(-1, -1);
	return QPoint(qBound(0, (at.x() - where.x()) * frame.width() / where.width(), frame.width() - 1),
	              qBound(0, (at.y() - where.y()) * frame.height() / where.height(),
	                     frame.height() - 1));
}

void vnc_view::paintEvent(QPaintEvent *event)
{
	QPainter painter(this);

	(void)event;
	painter.fillRect(rect(), Qt::black);
	if (!frame.isNull())
		screen_draw(painter, shown(), frame);
	if (at_stage == CLOSED) {
		painter.setPen(Qt::white);
		painter.drawText(rect(), Qt::AlignCenter, toolTip());
	}
}

/* PointerEvent: buttons as RFB's mask -- left 1, middle 2, right 4, the
 * wheel 8 up and 16 down, pressed and let go. */
void vnc_view::pointer(QPoint at, Qt::MouseButtons buttons, quint8 extra)
{
	const QPoint p = on_screen(at);
	quint8       mask = extra;
	QByteArray   b;

	if (at_stage != RUNNING || p.x() < 0)
		return;
	if (buttons & Qt::LeftButton)
		mask |= 1u;
	if (buttons & Qt::MiddleButton)
		mask |= 2u;
	if (buttons & Qt::RightButton)
		mask |= 4u;
	b.append((char)5);
	b.append((char)mask);
	add16(b, (quint16)p.x());
	add16(b, (quint16)p.y());
	put(b);
}

void vnc_view::mousePressEvent(QMouseEvent *event)
{
	setFocus(Qt::MouseFocusReason);
	if (touch != nullptr) {
		pressed    = event->position().toPoint();
		pressed_at = QDateTime::currentMSecsSinceEpoch();
		return;
	}
	pointer(event->position().toPoint(), event->buttons());
}

void vnc_view::mouseReleaseEvent(QMouseEvent *event)
{
	if (touch != nullptr) {
		const QPoint from = on_screen(pressed);
		const QPoint to = on_screen(event->position().toPoint());

		if (event->button() == Qt::LeftButton && from.x() >= 0 && to.x() >= 0)
			touch->touch(from, to, QDateTime::currentMSecsSinceEpoch() - pressed_at);
		return;
	}
	pointer(event->position().toPoint(), event->buttons());
}

void vnc_view::mouseMoveEvent(QMouseEvent *event)
{
	if (touch == nullptr)
		pointer(event->position().toPoint(), event->buttons());
}

void vnc_view::wheelEvent(QWheelEvent *event)
{
	const QPoint  at = event->position().toPoint();
	const quint8  notch = event->angleDelta().y() > 0 ? 8u : 16u;

	if (event->angleDelta().y() == 0)
		return;
	pointer(at, event->buttons(), notch);
	pointer(at, event->buttons());
}

/* KeyEvent by X keysym: the named keys by table, a character by its own
 * code (Latin-1 as it is, the rest Unicode's keysyms, 0x01000000 and
 * the code); a release sends what its press sent. */
void vnc_view::key(QKeyEvent *event, bool down)
{
	static const struct {
		int     key;
		quint32 sym;
	} named[] = {
		{ Qt::Key_Backspace, 0xff08 }, { Qt::Key_Tab, 0xff09 },      { Qt::Key_Return, 0xff0d },
		{ Qt::Key_Enter, 0xff0d },     { Qt::Key_Escape, 0xff1b },   { Qt::Key_Insert, 0xff63 },
		{ Qt::Key_Delete, 0xffff },    { Qt::Key_Home, 0xff50 },     { Qt::Key_End, 0xff57 },
		{ Qt::Key_PageUp, 0xff55 },    { Qt::Key_PageDown, 0xff56 }, { Qt::Key_Left, 0xff51 },
		{ Qt::Key_Up, 0xff52 },        { Qt::Key_Right, 0xff53 },    { Qt::Key_Down, 0xff54 },
		{ Qt::Key_Shift, 0xffe1 },     { Qt::Key_Control, 0xffe3 },  { Qt::Key_Alt, 0xffe9 },
		{ Qt::Key_Meta, 0xffeb },      { Qt::Key_CapsLock, 0xffe5 }, { Qt::Key_F1, 0xffbe },
		{ Qt::Key_F2, 0xffbf },        { Qt::Key_F3, 0xffc0 },       { Qt::Key_F4, 0xffc1 },
		{ Qt::Key_F5, 0xffc2 },        { Qt::Key_F6, 0xffc3 },       { Qt::Key_F7, 0xffc4 },
		{ Qt::Key_F8, 0xffc5 },        { Qt::Key_F9, 0xffc6 },       { Qt::Key_F10, 0xffc7 },
		{ Qt::Key_F11, 0xffc8 },       { Qt::Key_F12, 0xffc9 },
	};
	const quint32 code = event->nativeScanCode();
	quint32       sym = 0u;

	if (at_stage != RUNNING)
		return;
	if (!down && pressed_keys.contains(code)) {
		sym = pressed_keys.take(code);
	} else {
		for (const auto &one : named)
			if (event->key() == one.key)
				sym = one.sym;
		if (sym == 0u && !event->text().isEmpty()) {
			const char32_t c = event->text().toUcs4().value(0);

			sym = c < 0x100u ? (quint32)c : 0x01000000u | (quint32)c;
		}
		if (sym == 0u && event->key() >= 0x20 && event->key() < 0x7f)
			sym = (quint32)QChar((char16_t)event->key()).toLower().unicode();
		if (sym == 0u)
			return;
		if (down)
			pressed_keys.insert(code, sym);
	}
	send_key(sym, down);
}

void vnc_view::send_key(quint32 sym, bool down)
{
	QByteArray b;

	if (at_stage != RUNNING)
		return;
	b.append((char)4);
	b.append((char)(down ? 1 : 0));
	add16(b, 0);
	add32(b, sym);
	put(b);
}

void vnc_view::keyPressEvent(QKeyEvent *event)
{
	key(event, true);
}

void vnc_view::keyReleaseEvent(QKeyEvent *event)
{
	if (!event->isAutoRepeat())
		key(event, false);
}

/* A key still down as the keyboard goes elsewhere is let go of here, its
 * release coming to whatever has the keyboard then: Alt+Tab away left Alt
 * down in the machine, and every key after it a menu's. */
void vnc_view::focusOutEvent(QFocusEvent *event)
{
	const QList<quint32> down = pressed_keys.values();

	pressed_keys.clear();
	for (const quint32 sym : down)
		send_key(sym, false);
	raster_base::focusOutEvent(event);
}

/* Tab is the machine's, not focus's. */
bool vnc_view::focusNextPrevChild(bool next)
{
	(void)next;
	return false;
}

/* While it has the keyboard, the manager's shortcuts are not the keys':
 * as the screen window has it. */
bool vnc_view::event(QEvent *event)
{
	if (event->type() == QEvent::ShortcutOverride && at_stage == RUNNING) {
		event->accept();
		return true;
	}
	return raster_base::event(event);
}
