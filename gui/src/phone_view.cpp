/*
 * phone_view.cpp -- see phone_view.h.
 *
 * The emulator's -share-vid frame, measured 2026-12-01: a file in
 * /dev/shm of 24 bytes of header and then the screen as RGBA, the header
 * the width and height as little-endian 32-bit words, then 60, then a
 * count that moves with each frame, then a time. It is read as it is
 * mapped; a frame the emulator is half way through writing shows torn
 * for one tick at worst, which a person never sees.
 */

#include "phone_view.h"

#include <QDateTime>
#include <QFile>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QProcess>
#include <QTimer>

#include <cerrno>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstring>

static const size_t HEADER = 24u;

phone_view::phone_view(const QString &hull_program, const QString &machine_id,
                       const QString &frame_link, QWidget *parent)
    : raster_base(parent), hull(hull_program), id(machine_id), link(frame_link)
{
	setMinimumSize(180, 320);
	setCursor(Qt::PointingHandCursor);
	setFocusPolicy(Qt::StrongFocus);
	setAccessibleName(QStringLiteral("%1's screen").arg(machine_id));
	input = new phone_input(hull_program, machine_id, this);
	timer = new QTimer(this);
	connect(timer, &QTimer::timeout, this,
	        frame_link.isEmpty() ? &phone_view::ask_picture : &phone_view::poll_frame);
}

phone_view::~phone_view()
{
	if (asking != nullptr) {
		asking->disconnect(this);
		asking->kill();
		asking->waitForFinished(1000);
	}
	if (map != nullptr)
		munmap(const_cast<uchar *>(map), map_length);
}

bool phone_view::open(QString *why)
{
	if (link.isEmpty()) {
		timer->setSingleShot(true);
		ask_picture();
		return true;
	}
	const QByteArray path = link.toLocal8Bit();
	int              fd = ::open(path.constData(), O_RDONLY | O_CLOEXEC);
	struct stat      st;

	if (fd < 0) {
		*why = errno == ENOENT ? QStringLiteral("the phone is starting, and its emulator "
		                                        "draws no frame yet")
		                       : QStringLiteral("its frame cannot be opened");
		return false;
	}
	if (fstat(fd, &st) != 0 || (size_t)st.st_size < HEADER) {
		::close(fd);
		*why = QStringLiteral("its frame is not there yet");
		return false;
	}
	map_length = (size_t)st.st_size;
	void *at = mmap(nullptr, map_length, PROT_READ, MAP_SHARED, fd, 0);

	::close(fd);
	if (at == MAP_FAILED) {
		*why = QStringLiteral("its frame cannot be mapped");
		return false;
	}
	map = static_cast<const uchar *>(at);
	poll_frame();
	timer->start(50);
	return true;
}

/* A real phone's screen, its own PNG of it: the next asked for a fifth of
 * a second after the last came, so a slow line is asked no faster than it
 * answers, and a phone that gave none a second later. */
void phone_view::ask_picture()
{
	asking = new QProcess(this);
	asking->setStandardErrorFile(QProcess::nullDevice());
	connect(asking, &QProcess::finished, this, [this] {
		QImage picture;
		const bool good = picture.loadFromData(asking->readAllStandardOutput(), "PNG");

		asking->deleteLater();
		asking = nullptr;
		if (good) {
			frame = picture;
			points = picture.size();
			screen_cap(this, shown(), frame);
			update();
		}
		timer->start(good ? 200 : 1000);
	});
	connect(asking, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
		if (error != QProcess::FailedToStart)
			return;
		asking->deleteLater();
		asking = nullptr;
		timer->start(1000);
	});
	asking->start(hull, { QStringLiteral("screenshot"), id, QStringLiteral("-") });
}

/* The display's part of a frame of `whole`, which is all of it but on a
 * folded phone: the engine then leaves the outer screen's size, WxH,
 * beside the frame's link, and Android draws it as large as fits in the
 * middle. What is drawn here is that part, and a click in it is in the
 * outer screen's own `points`. */
QRect phone_view::folded(QSize whole, QSize *points) const
{
	QFile size(link + QStringLiteral(".size"));

	*points = whole;
	if (size.open(QIODevice::ReadOnly)) {
		const QList<QByteArray> sides = size.read(32).trimmed().split('x');
		const QSize             outer(sides.value(0).toInt(), sides.value(1).toInt());

		if (!outer.isEmpty()) {
			const QSize drawn = outer.scaled(whole, Qt::KeepAspectRatio);

			*points = outer;
			return QRect(QPoint((whole.width() - drawn.width()) / 2,
			                    (whole.height() - drawn.height()) / 2), drawn);
		}
	}
	return QRect(QPoint(0, 0), whole);
}

/* The frame again where its count moved, or the phone folded: 20 looks a
 * second. */
void phone_view::poll_frame()
{
	quint32 width;
	quint32 height;
	quint32 count;

	std::memcpy(&width, map, 4u);
	std::memcpy(&height, map + 4, 4u);
	std::memcpy(&count, map + 12, 4u);
	if (width == 0u || height == 0u || width > 8192u || height > 8192u ||
	    HEADER + (size_t)width * height * 4u > map_length)
		return;
	const QRect now = folded(QSize((int)width, (int)height), &points);

	if (count == last_count && now == part)
		return;
	last_count = count;
	part = now;
	frame = QImage(map + HEADER, (int)width, (int)height, (qsizetype)width * 4,
	               QImage::Format_RGBA8888).copy(part);
	screen_cap(this, shown(), frame);
	update();
}

/* Where the frame is drawn: as large as fits, its shape kept, centred. */
QRect phone_view::shown() const
{
	if (frame.isNull())
		return QRect();
	QSize size = frame.size().scaled(this->size(), Qt::KeepAspectRatio);

	return QRect(QPoint((width() - size.width()) / 2, (height() - size.height()) / 2), size);
}

QPoint phone_view::on_phone(QPoint at) const
{
	const QRect where = shown();

	if (where.isEmpty())
		return QPoint(-1, -1);
	return QPoint(qBound(0, (at.x() - where.x()) * points.width() / where.width(), points.width() - 1),
	              qBound(0, (at.y() - where.y()) * points.height() / where.height(),
	                     points.height() - 1));
}

void phone_view::paintEvent(QPaintEvent *event)
{
	QPainter painter(this);

	(void)event;
	painter.fillRect(rect(), Qt::black);
	if (!frame.isNull())
		screen_draw(painter, shown(), frame);
}

void phone_view::mousePressEvent(QMouseEvent *event)
{
	setFocus(Qt::MouseFocusReason);
	pressed    = event->position().toPoint();
	pressed_at = QDateTime::currentMSecsSinceEpoch();
}

/* A click a tap where it fell; a drag a swipe from where it began, over
 * the time it took. */
void phone_view::mouseReleaseEvent(QMouseEvent *event)
{
	const QPoint from = on_phone(pressed);
	const QPoint to = on_phone(event->position().toPoint());

	if (from.x() < 0 || to.x() < 0 || event->button() != Qt::LeftButton)
		return;
	input->touch(from, to, QDateTime::currentMSecsSinceEpoch() - pressed_at);
}

void phone_view::keyPressEvent(QKeyEvent *event)
{
	if (!input->key(event))
		raster_base::keyPressEvent(event);
}

/* Tab is the phone's, not focus's. */
bool phone_view::focusNextPrevChild(bool next)
{
	(void)next;
	return false;
}

phone_input::phone_input(const QString &hull_program, const QString &machine_id, QObject *parent)
    : QObject(parent), hull(hull_program), id(machine_id)
{
}

void phone_input::touch(QPoint from, QPoint to, qint64 ms)
{
	if ((to - from).manhattanLength() < 12)
		send({ QStringLiteral("tap"), QString::number(to.x()), QString::number(to.y()) });
	else
		send({ QStringLiteral("swipe"), QString::number(from.x()), QString::number(from.y()),
		       QString::number(to.x()), QString::number(to.y()),
		       QString::number(qBound<qint64>(Q_INT64_C(50), ms, Q_INT64_C(3000))) });
}

/* A key typed into the phone: text by Android's `input text`, a key with
 * a meaning of its own by `input keyevent` -- Escape is Back, as on a
 * phone with a keyboard. A chord with Ctrl, Alt or Meta stays the
 * manager's. */
bool phone_input::key(QKeyEvent *event)
{
	static const struct {
		int         key;
		const char *code;
	} named[] = {
		{ Qt::Key_Return, "KEYCODE_ENTER" },       { Qt::Key_Enter, "KEYCODE_ENTER" },
		{ Qt::Key_Backspace, "KEYCODE_DEL" },      { Qt::Key_Delete, "KEYCODE_FORWARD_DEL" },
		{ Qt::Key_Tab, "KEYCODE_TAB" },            { Qt::Key_Escape, "KEYCODE_BACK" },
		{ Qt::Key_Left, "KEYCODE_DPAD_LEFT" },     { Qt::Key_Right, "KEYCODE_DPAD_RIGHT" },
		{ Qt::Key_Up, "KEYCODE_DPAD_UP" },         { Qt::Key_Down, "KEYCODE_DPAD_DOWN" },
		{ Qt::Key_Home, "KEYCODE_MOVE_HOME" },     { Qt::Key_End, "KEYCODE_MOVE_END" },
		{ Qt::Key_PageUp, "KEYCODE_PAGE_UP" },     { Qt::Key_PageDown, "KEYCODE_PAGE_DOWN" },
	};
	QString text;

	if (event->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier))
		return false;
	for (const auto &one : named)
		if (event->key() == one.key) {
			send({ QStringLiteral("keyevent"), QString::fromLatin1(one.code) });
			return true;
		}
	/* `input text` takes ASCII, a space written %s. */
	for (const QChar c : event->text())
		if (c.unicode() >= 0x20u && c.unicode() < 0x7fu)
			text += c == QLatin1Char(' ') ? QStringLiteral("%s") : QString(c);
	if (text.isEmpty())
		return false;
	/* Typing on before the last has gone: one `input text` for the run. */
	if (!queue.isEmpty() && queue.last().size() == 2 && queue.last().first() == QStringLiteral("text"))
		queue.last()[1] += text;
	else
		queue.append({ QStringLiteral("text"), text });
	send_next();
	return true;
}

void phone_input::send(const QStringList &input)
{
	queue.append(input);
	send_next();
}

/* The first of what is waiting, once the one before it has ended. */
void phone_input::send_next()
{
	if (queue.isEmpty() || (sending != nullptr && sending->state() != QProcess::NotRunning))
		return;
	if (sending == nullptr) {
		sending = new QProcess(this);
		sending->setProcessChannelMode(QProcess::ForwardedErrorChannel);
		sending->setStandardOutputFile(QProcess::nullDevice());
		connect(sending, &QProcess::finished, this, &phone_input::send_next);
		connect(sending, &QProcess::errorOccurred, this, [this](QProcess::ProcessError) {
			if (sending->state() == QProcess::NotRunning)
				QTimer::singleShot(0, this, &phone_input::send_next);
		});
	}
	sending->start(hull, QStringList { QStringLiteral("exec"), id, QStringLiteral("--"),
	                                   QStringLiteral("input") } + queue.takeFirst());
}
