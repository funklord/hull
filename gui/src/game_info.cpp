/*
 * game_info.cpp -- see game_info.h.
 */

#include "game_info.h"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>

#include <functional>

#include <zlib.h>

QString game_info::backend() const
{
	switch (kind) {
	case nes:
		return QStringLiteral("nes");
	case mega_drive:
	case sega_32x:
	case mega_cd:
		return QStringLiteral("genesis");
	case apple2:
		return QStringLiteral("apple2");
	default:
		return QString();
	}
}

QString game_info::console() const
{
	switch (kind) {
	case nes:
		return QStringLiteral("NES");
	case mega_drive:
		return QStringLiteral("Mega Drive");
	case sega_32x:
		return QStringLiteral("32X");
	case mega_cd:
		return QStringLiteral("Mega CD");
	case apple2:
		return QStringLiteral("Apple II");
	default:
		return QString();
	}
}

QStringList game_name_filters()
{
	/* QDir matches them without regard to case. */
	return { QStringLiteral("*.nes"), QStringLiteral("*.md"),  QStringLiteral("*.gen"), QStringLiteral("*.bin"),
		 QStringLiteral("*.smd"), QStringLiteral("*.32x"), QStringLiteral("*.cue"), QStringLiteral("*.iso"),
		 QStringLiteral("*.chd"), QStringLiteral("*.dsk"), QStringLiteral("*.do"),  QStringLiteral("*.po"),
		 QStringLiteral("*.nib"), QStringLiteral("*.woz"), QStringLiteral("*.zip") };
}

QString game_machine_name(const QString &title)
{
	QString name;

	for (const QChar c : title.toLower()) {
		if ((c >= QLatin1Char('a') && c <= QLatin1Char('z')) || (c >= QLatin1Char('0') && c <= QLatin1Char('9')))
			name += c;
		else if (!name.isEmpty() && !name.endsWith(QLatin1Char('-')))
			name += QLatin1Char('-');
	}
	while (name.endsWith(QLatin1Char('-')))
		name.chop(1);
	if (name.size() > 32) {
		name.truncate(32);
		while (name.endsWith(QLatin1Char('-')))
			name.chop(1);
	}
	return name.isEmpty() ? QStringLiteral("game") : name;
}

/* The file's first `length` bytes, or fewer where it is shorter. */
static QByteArray head(const QString &path, qint64 length, qint64 at = 0)
{
	QFile file(path);

	if (!file.open(QIODevice::ReadOnly) || (at > 0 && !file.seek(at)))
		return QByteArray();
	return file.read(length);
}

/* A header's text field: printable ASCII, runs of spaces made one. */
static QString text_at(const QByteArray &bytes, int at, int length)
{
	QString text;

	for (int i = at; i < at + length && i < bytes.size(); i++) {
		const char c = bytes[i];

		text += c >= 0x20 && c < 0x7f ? QLatin1Char(c) : QLatin1Char(' ');
	}
	return text.simplified();
}

/* A Sega header's region field, at 0x1F0: letters (J, U, E) or, in later
 * cartridges, one hex digit of bits (1 Japan, 4 USA, 8 Europe). */
static QString sega_region(const QByteArray &header)
{
	const QString field = text_at(header, 0x1F0, 3);
	QStringList   regions;

	if (field.size() == 1 && field[0].isLetterOrNumber() && QStringLiteral("0123456789ABCDEF").contains(field[0]) &&
	    !QStringLiteral("JUE").contains(field[0])) {
		const int bits = field.toInt(nullptr, 16);

		if (bits & 1)
			regions << QStringLiteral("Japan");
		if (bits & 4)
			regions << QStringLiteral("USA");
		if (bits & 8)
			regions << QStringLiteral("Europe");
	} else {
		if (field.contains(QLatin1Char('J')))
			regions << QStringLiteral("Japan");
		if (field.contains(QLatin1Char('U')))
			regions << QStringLiteral("USA");
		if (field.contains(QLatin1Char('E')))
			regions << QStringLiteral("Europe");
	}
	return regions.join(QStringLiteral(", "));
}

/* The title of a Sega header: its overseas name, else its domestic one,
 * else the file's own name. */
static QString sega_title(const QByteArray &header, const QString &fallback)
{
	QString title = text_at(header, 0x150, 48);

	if (title.isEmpty())
		title = text_at(header, 0x120, 48);
	return title.isEmpty() ? fallback : title;
}

/* An SMD dump's first 16K block back in the cartridge's order: after its
 * 512-byte header, each block's odd bytes first, then its even ones. */
static QByteArray smd_block(const QByteArray &file)
{
	QByteArray block(0x4000, '\0');

	if (file.size() < 512 + 0x4000)
		return QByteArray();
	for (int i = 0; i < 0x2000; i++) {
		block[2 * i + 1] = file[512 + i];
		block[2 * i]     = file[512 + 0x2000 + i];
	}
	return block;
}

/* NES: the iNES header (and NES 2.0's), "NES" and $1A, then the sizes in
 * 16K and 8K units, then flags 6 and 7: mapper, battery, mirroring. */
static void read_nes(const QByteArray &header, game_info &info)
{
	const auto byte = [&header](int i) { return static_cast<unsigned char>(header[i]); };
	const bool nes2 = (byte(7) & 0x0c) == 0x08;
	int        prg = byte(4), chr = byte(5);
	int        mapper = (byte(6) >> 4) | (byte(7) & 0xf0);

	if (nes2) {
		prg |= (byte(9) & 0x0f) << 8;
		chr |= (byte(9) & 0xf0) << 4;
		mapper |= (byte(8) & 0x0f) << 8;
		static const char *const timings[] = { "NTSC", "PAL", "NTSC and PAL", "Dendy" };
		info.details << QStringLiteral("%1 timing").arg(QString::fromLatin1(timings[byte(12) & 3]));
	} else if (byte(9) & 1) {
		info.details << QStringLiteral("PAL timing");
	}
	info.kind  = game_info::nes;
	info.saves = byte(6) & 2;
	info.details << QStringLiteral("Mapper %1%2").arg(mapper).arg(nes2 ? QStringLiteral(" (NES 2.0 header)") : QString());
	info.details << QStringLiteral("Program ROM %1 KiB, character %2")
	                    .arg(prg * 16)
	                    .arg(chr ? QStringLiteral("ROM %1 KiB").arg(chr * 8) : QStringLiteral("RAM"));
	info.details << (byte(6) & 8 ? QStringLiteral("Four-screen mirroring")
	                 : byte(6) & 1 ? QStringLiteral("Vertical mirroring")
	                               : QStringLiteral("Horizontal mirroring"));
	if (info.saves)
		info.details << QStringLiteral("Battery-backed saves");
}

/* A Mega Drive or 32X cartridge: "SEGA" at 0x100, its names, serial,
 * region and whether it has save RAM ("RA" at 0x1B0). */
static bool read_cartridge(const QByteArray &header, const QString &suffix, game_info &info,
                           const QString &fallback)
{
	const QString system = text_at(header, 0x100, 16);

	if (!system.startsWith(QStringLiteral("SEGA")))
		return false;
	info.kind   = system.contains(QStringLiteral("32X")) || suffix == QStringLiteral("32x") ? game_info::sega_32x
	                                                                                        : game_info::mega_drive;
	info.title  = sega_title(header, fallback);
	info.region = sega_region(header);
	info.saves  = header.mid(0x1B0, 2) == "RA";
	const QString serial = text_at(header, 0x180, 14);

	if (!serial.isEmpty())
		info.details << QStringLiteral("Serial %1").arg(serial);
	info.details << QStringLiteral("Cartridge of %1 KiB").arg(info.size / 1024);
	if (info.saves)
		info.details << QStringLiteral("Save RAM, kept beside the game");
	return true;
}

/* A Mega CD disc's header: "SEGADISCSYSTEM" at the start of its first
 * data sector, a cartridge's header after it at 0x100. A raw track
 * (2352-byte sectors) has its sync and header first. */
static bool read_disc_header(const QString &path, game_info &info, const QString &fallback)
{
	QByteArray sector = head(path, 2352);
	static const QByteArray sync = QByteArray::fromHex("00ffffffffffffffffffff00");

	if (sector.startsWith(sync))
		sector = sector.mid(16);
	if (!sector.startsWith("SEGADISCSYSTEM"))
		return false;
	info.kind   = game_info::mega_cd;
	info.title  = sega_title(sector, fallback);
	info.region = sega_region(sector);
	return true;
}

/* A .cue: its first FILE's header read, its tracks counted. */
static void read_cue(const QString &path, game_info &info, const QString &fallback)
{
	QFile file(path);

	if (!file.open(QIODevice::ReadOnly) || file.size() > 65536)
		return;
	static const QRegularExpression file_line(QStringLiteral("^\\s*FILE\\s+\"([^\"]+)\"|^\\s*FILE\\s+(\\S+)"),
	                                          QRegularExpression::CaseInsensitiveOption);
	static const QRegularExpression track_line(QStringLiteral("^\\s*TRACK\\s"),
	                                           QRegularExpression::CaseInsensitiveOption);
	QString first;
	int     tracks = 0;

	for (const QString &line : QString::fromUtf8(file.readAll()).split(QLatin1Char('\n'))) {
		const QRegularExpressionMatch m = file_line.match(line);

		if (m.hasMatch() && first.isEmpty())
			first = m.captured(1).isEmpty() ? m.captured(2) : m.captured(1);
		if (track_line.match(line).hasMatch())
			tracks++;
	}
	/* Only a name beside the sheet: never a path out of its folder. */
	if (first.isEmpty() || first.contains(QLatin1Char('/')))
		return;
	if (!read_disc_header(QFileInfo(path).dir().filePath(first), info, fallback))
		return;
	info.details << QStringLiteral("%1 track%2, from %3").arg(tracks).arg(tracks == 1 ? "" : "s").arg(first);
	info.details << QStringLiteral("Needs your Mega CD BIOS, in ~/.local/share/hull/megacd-bios");
}

/* A game from its name (for its ending), its size and a reader of its
 * first bytes; `beside`, the folder of a file on disk, where a .cue's
 * tracks are -- none for a zip's. */
static game_info read_bytes(const QString &name, qint64 size, const std::function<QByteArray(qint64)> &read,
                            const QDir &beside = QDir(), bool on_disk = false)
{
	const QFileInfo file(name);
	const QString   suffix = file.suffix().toLower();
	const QString   fallback = file.completeBaseName();
	const QString   path = beside.filePath(name);
	game_info       info;

	info.size  = size;
	info.title = fallback;
	if (suffix == QStringLiteral("nes")) {
		const QByteArray header = read(16);

		if (header.size() == 16 && header.startsWith("NES\x1a"))
			read_nes(header, info);
	} else if (suffix == QStringLiteral("md") || suffix == QStringLiteral("gen") || suffix == QStringLiteral("bin") ||
	           suffix == QStringLiteral("32x")) {
		const QByteArray header = read(0x200);

		/* A disc's track named .bin is the .cue's to show. */
		if (!read_cartridge(header, suffix, info, fallback) && suffix == QStringLiteral("32x")) {
			info.kind = game_info::sega_32x;
			info.details << QStringLiteral("Cartridge of %1 KiB").arg(info.size / 1024);
		}
	} else if (suffix == QStringLiteral("smd")) {
		read_cartridge(smd_block(read(512 + 0x4000)), suffix, info, fallback);
		if (info.kind != game_info::none)
			info.details << QStringLiteral("SMD dump, its blocks interleaved");
	} else if (suffix == QStringLiteral("cue") && on_disk) {
		read_cue(path, info, fallback);
	} else if (suffix == QStringLiteral("iso") && on_disk) {
		if (read_disc_header(path, info, fallback))
			info.details << QStringLiteral("Needs your Mega CD BIOS, in ~/.local/share/hull/megacd-bios");
	} else if (suffix == QStringLiteral("chd") && on_disk) {
		/* Compressed: its header is not read here; hull-genesis says
		 * whether it is a Mega CD's when it starts. */
		if (read(8) == "MComprHD") {
			info.kind = game_info::mega_cd;
			info.details << QStringLiteral("Compressed disc image (CHD)");
			info.details << QStringLiteral("Needs your Mega CD BIOS, in ~/.local/share/hull/megacd-bios");
		}
	} else if (suffix == QStringLiteral("dsk") || suffix == QStringLiteral("do") || suffix == QStringLiteral("po") ||
	           suffix == QStringLiteral("nib") || suffix == QStringLiteral("woz")) {
		const QByteArray header = read(8);

		if (suffix == QStringLiteral("woz") && !header.startsWith("WOZ1") && !header.startsWith("WOZ2"))
			return info;
		info.kind = game_info::apple2;
		info.details << (info.size == 143360 ? QStringLiteral("5.25-inch disk, 140 KiB")
		                 : info.size == 819200 ? QStringLiteral("3.5-inch disk, 800 KiB")
		                 : suffix == QStringLiteral("woz") ? QStringLiteral("WOZ disk image, flux level")
		                 : suffix == QStringLiteral("nib") ? QStringLiteral("Nibble disk image")
		                                                   : QStringLiteral("Disk image of %1 KiB").arg(info.size / 1024));
	}
	return info;
}

/* --- zips, one game in each as No-Intro packs them ----------------------- */

namespace {

struct zip_entry {
	QString name;
	quint32 crc = 0;
	qint64  packed = 0, size = 0, local = 0;
	int     method = 0;
};

quint16 le16(const QByteArray &b, int at)
{
	return quint16(uchar(b[at]) | uchar(b[at + 1]) << 8);
}

quint32 le32(const QByteArray &b, int at)
{
	return quint32(uchar(b[at])) | quint32(uchar(b[at + 1])) << 8 | quint32(uchar(b[at + 2])) << 16 |
	       quint32(uchar(b[at + 3])) << 24;
}

/* The central directory's entries, from the end record found in the
 * file's last 64K: at most 4096, no zip64 (a game is far smaller). Every
 * length read is checked against the file before it is used. */
QList<zip_entry> zip_entries(QFile &file)
{
	QList<zip_entry> entries;
	const qint64     total = file.size();
	QByteArray       end;
	int              at = -1;

	/* The end record is the file's last 22 bytes where the zip has no
	 * comment, as nearly every one has none; only then the last 64K. */
	if (total < 22 || !file.seek(total - 22))
		return entries;
	end = file.read(22);
	if (end.startsWith(QByteArray("PK\x05\x06", 4))) {
		at = 0;
	} else {
		const qint64 tail = qMin<qint64>(total, 65536 + 22);

		if (!file.seek(total - tail))
			return entries;
		end = file.read(tail);
		at  = end.lastIndexOf(QByteArray("PK\x05\x06", 4));
	}

	if (at < 0 || at + 22 > end.size())
		return entries;
	const quint16 count = le16(end, at + 10);
	const quint32 length = le32(end, at + 12), offset = le32(end, at + 16);

	if (count > 4096 || qint64(offset) + length > total || length > 4u << 20 || !file.seek(offset))
		return entries;
	const QByteArray dir = file.read(length);

	for (int i = 0, p = 0; i < count; i++) {
		if (p + 46 > dir.size() || le32(dir, p) != 0x02014b50)
			break;
		zip_entry e;
		const int name_length = le16(dir, p + 28), extra = le16(dir, p + 30), comment = le16(dir, p + 32);

		if (p + 46 + name_length > dir.size())
			break;
		e.method = le16(dir, p + 10);
		e.crc    = le32(dir, p + 16);
		e.packed = le32(dir, p + 20);
		e.size   = le32(dir, p + 24);
		e.local  = le32(dir, p + 42);
		e.name   = QString::fromUtf8(dir.mid(p + 46, name_length));
		entries << e;
		p += 46 + name_length + extra + comment;
	}
	return entries;
}

/* Up to `want` bytes of an entry, stored or deflated; all of it with
 * `want` < 0, its CRC then checked. Empty where it cannot be read. */
QByteArray zip_read(QFile &file, const zip_entry &e, qint64 want, QString *why = nullptr)
{
	const auto fail = [why](const QString &text) {
		if (why != nullptr)
			*why = text;
		return QByteArray();
	};
	const bool whole = want < 0;

	if (whole)
		want = e.size;
	if (e.size > (64 << 20) || e.packed > (64 << 20))
		return fail(QStringLiteral("larger than a game hull plays"));
	if (!file.seek(e.local))
		return fail(QStringLiteral("its entry is past the file's end"));
	const QByteArray local = file.read(30);

	if (local.size() != 30 || le32(local, 0) != 0x04034b50)
		return fail(QStringLiteral("its entry has no local header"));
	if (!file.seek(e.local + 30 + le16(local, 26) + le16(local, 28)))
		return fail(QStringLiteral("its entry is past the file's end"));
	QByteArray out;

	if (e.method == 0) {
		out = file.read(qMin(e.packed, want));
	} else if (e.method == 8) {
		/* Inflated a piece at a time, until as much as is wanted is out:
		 * a header is a few hundred bytes of a game's start. */
		z_stream z{};
		qint64   left = e.packed;
		int      got = Z_OK;

		if (inflateInit2(&z, -MAX_WBITS) != Z_OK)
			return fail(QStringLiteral("zlib would not start"));
		out.resize(qMin(want, e.size));
		z.next_out  = reinterpret_cast<Bytef *>(out.data());
		z.avail_out = uInt(out.size());
		while (z.avail_out > 0 && got == Z_OK) {
			const QByteArray piece = file.read(qMin<qint64>(left, 4096));

			left -= piece.size();
			if (piece.isEmpty())
				break;
			z.next_in  = reinterpret_cast<Bytef *>(const_cast<char *>(piece.constData()));
			z.avail_in = uInt(piece.size());
			while (z.avail_in > 0 && z.avail_out > 0 && got == Z_OK)
				got = inflate(&z, Z_NO_FLUSH);
		}
		out.resize(int(z.total_out));
		inflateEnd(&z);
		if (got != Z_OK && got != Z_STREAM_END)
			return fail(QStringLiteral("its data is damaged"));
	} else {
		return fail(QStringLiteral("packed in a way hull does not read (method %1)").arg(e.method));
	}
	if (whole && (out.size() != e.size || crc32(0, reinterpret_cast<const Bytef *>(out.constData()),
	                                             uInt(out.size())) != e.crc))
		return fail(QStringLiteral("its data does not match its checksum"));
	return out;
}

/* The game in a zip: its first entry with a game's ending. */
bool zip_game(QFile &file, zip_entry *found)
{
	for (const zip_entry &e : zip_entries(file)) {
		const QString suffix = QFileInfo(e.name).suffix().toLower();

		if (e.name.contains(QLatin1Char('/')) || suffix == QStringLiteral("zip") || suffix == QStringLiteral("cue") ||
		    suffix == QStringLiteral("iso") || suffix == QStringLiteral("chd"))
			continue;
		for (const QString &pattern : game_name_filters())
			if (pattern.mid(2) == suffix) {
				*found = e;
				return true;
			}
	}
	return false;
}

/* No-Intro's and GoodTools' names: the title, then tags in brackets --
 * the region among them -- each kept apart. */
void name_tags(game_info &info)
{
	static const QRegularExpression tag(QStringLiteral("\\s*[(\\[]([^)\\]]*)[)\\]]"));
	static const QStringList        regions = { QStringLiteral("World"),  QStringLiteral("USA"),    QStringLiteral("Europe"),
	                                            QStringLiteral("Japan"),  QStringLiteral("Asia"),   QStringLiteral("Korea"),
	                                            QStringLiteral("Brazil"), QStringLiteral("Australia"), QStringLiteral("Germany"),
	                                            QStringLiteral("France"), QStringLiteral("Spain"),  QStringLiteral("Italy"),
	                                            QStringLiteral("Sweden"), QStringLiteral("China"),  QStringLiteral("Taiwan") };
	const int first = info.title.indexOf(tag);

	if (first <= 0)
		return;
	QStringList others;
	auto        it = tag.globalMatch(info.title, first);

	while (it.hasNext()) {
		const QString     text = it.next().captured(1);
		const QStringList parts = text.split(QStringLiteral(", "));
		bool              region = true;

		for (const QString &part : parts)
			region = region && regions.contains(part);
		if (region && info.region.isEmpty())
			info.region = text;
		else if (!region)
			others << text;
	}
	info.title = info.title.left(first).trimmed();
	if (!others.isEmpty())
		info.details << QStringLiteral("Tagged %1").arg(others.join(QStringLiteral(", ")));
}

} // namespace

bool extract_game(const QString &zip, const QString &inner, const QString &into, QString *why)
{
	QFile     file(zip);
	zip_entry found;

	if (!file.open(QIODevice::ReadOnly)) {
		*why = file.errorString();
		return false;
	}
	for (const zip_entry &e : zip_entries(file))
		if (e.name == inner)
			found = e;
	if (found.name.isEmpty()) {
		*why = QStringLiteral("%1 holds no %2").arg(zip, inner);
		return false;
	}
	const QByteArray bytes = zip_read(file, found, -1, why);

	if (bytes.isEmpty())
		return false;
	QFile out(into + QStringLiteral(".new"));

	if (!out.open(QIODevice::WriteOnly) || out.write(bytes) != bytes.size() || !out.flush()) {
		*why = out.errorString();
		out.remove();
		return false;
	}
	out.close();
	if (!QFile::rename(out.fileName(), into)) {
		*why = QStringLiteral("%1 could not be put in place").arg(into);
		out.remove();
		return false;
	}
	return true;
}

game_info read_game(const QString &path)
{
	const QFileInfo file(path);
	game_info       info;

	if (!file.isFile() || !file.isReadable())
		return info;
	if (file.suffix().toLower() == QStringLiteral("zip")) {
		QFile     zip(path);
		zip_entry found;

		if (!zip.open(QIODevice::ReadOnly) || !zip_game(zip, &found))
			return info;
		info = read_bytes(QFileInfo(found.name).fileName(), found.size,
		                  [&zip, &found](qint64 length) { return zip_read(zip, found, length); });
		if (info.kind == game_info::none)
			return info;
		info.inner = QFileInfo(found.name).fileName();
		info.details << QStringLiteral("Zipped, as %1").arg(info.inner);
	} else {
		info = read_bytes(file.fileName(), file.size(),
		                  [&path](qint64 length) { return head(path, length); }, file.dir(), true);
	}
	name_tags(info);
	return info;
}
