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
#include <QMouseEvent>
#include <QPainter>
#include <QProcess>
#include <QTimer>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstring>

static const size_t HEADER = 24u;

phone_view::phone_view(const QString &hull_program, const QString &machine_id,
                       const QString &frame_link, QWidget *parent)
    : QWidget(parent), hull(hull_program), id(machine_id), link(frame_link)
{
	setMinimumSize(180, 320);
	setCursor(Qt::PointingHandCursor);
	setAccessibleName(QStringLiteral("%1's screen").arg(machine_id));
	timer = new QTimer(this);
	connect(timer, &QTimer::timeout, this, &phone_view::poll_frame);
}

phone_view::~phone_view()
{
	if (map != nullptr)
		munmap(const_cast<uchar *>(map), map_length);
}

bool phone_view::open(QString *why)
{
	const QByteArray path = link.toLocal8Bit();
	int              fd = ::open(path.constData(), O_RDONLY | O_CLOEXEC);
	struct stat      st;

	if (fd < 0) {
		*why = QStringLiteral("its frame cannot be opened");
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

/* The frame again where its count moved: 20 looks a second. */
void phone_view::poll_frame()
{
	quint32 width;
	quint32 height;
	quint32 count;

	std::memcpy(&width, map, 4u);
	std::memcpy(&height, map + 4, 4u);
	std::memcpy(&count, map + 12, 4u);
	if (width == 0u || height == 0u || width > 8192u || height > 8192u ||
	    HEADER + (size_t)width * height * 4u > map_length || count == last_count)
		return;
	last_count = count;
	frame = QImage(map + HEADER, (int)width, (int)height, (qsizetype)width * 4,
	               QImage::Format_RGBA8888).copy();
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
	return QPoint(qBound(0, (at.x() - where.x()) * frame.width() / where.width(), frame.width() - 1),
	              qBound(0, (at.y() - where.y()) * frame.height() / where.height(),
	                     frame.height() - 1));
}

void phone_view::paintEvent(QPaintEvent *event)
{
	QPainter painter(this);

	(void)event;
	painter.fillRect(rect(), Qt::black);
	if (!frame.isNull())
		painter.drawImage(shown(), frame);
}

void phone_view::mousePressEvent(QMouseEvent *event)
{
	pressed    = event->position().toPoint();
	pressed_at = QDateTime::currentMSecsSinceEpoch();
}

/* A click a tap where it fell; a drag a swipe from where it began, over
 * the time it took. */
void phone_view::mouseReleaseEvent(QMouseEvent *event)
{
	const QPoint from = on_phone(pressed);
	const QPoint to = on_phone(event->position().toPoint());
	QStringList  args = { QStringLiteral("exec"), id, QStringLiteral("--"), QStringLiteral("input") };

	if (from.x() < 0 || to.x() < 0 || event->button() != Qt::LeftButton)
		return;
	if ((to - from).manhattanLength() < 12)
		args << QStringLiteral("tap") << QString::number(to.x()) << QString::number(to.y());
	else
		args << QStringLiteral("swipe") << QString::number(from.x()) << QString::number(from.y())
		     << QString::number(to.x()) << QString::number(to.y())
		     << QString::number(qBound<qint64>(Q_INT64_C(50),
		                                       QDateTime::currentMSecsSinceEpoch() - pressed_at,
		                                       Q_INT64_C(3000)));
	QProcess::startDetached(hull, args);
}
