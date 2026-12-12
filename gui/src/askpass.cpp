/*
 * askpass.cpp -- a passphrase a run's secret asks for, asked in the window.
 *
 * The helper is plain sockets, with no QApplication: the window asks, so
 * the helper needs no display and draws nothing, on a desktop or under
 * qtty alike. Only with no window to ask (HULL_GUI_ASK unset, as when
 * HULL_ASKPASS is set to hull-gui by hand) does it show a dialog itself.
 */

#include "askpass.h"

#include <QApplication>
#include <QCoreApplication>
#include <QInputDialog>
#include <QLineEdit>
#include <QLocalServer>
#include <QLocalSocket>
#include <QRandomGenerator>
#include <QWidget>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

/* All of `data` to `fd`: whether it went. */
static bool send_all(int fd, const char *data, size_t length)
{
	while (length > 0u) {
		ssize_t sent = write(fd, data, length);

		if (sent < 0 && errno == EINTR)
			continue;
		if (sent <= 0)
			return false;
		data += sent;
		length -= (size_t)sent;
	}
	return true;
}

int askpass_main(int argc, char **argv, const char *given_prompt)
{
	const char *path = getenv("HULL_GUI_ASK");
	const char *token = getenv("HULL_GUI_ASK_TOKEN");
	QByteArray  prompt = given_prompt != nullptr ? QByteArray(given_prompt) : QByteArray("Passphrase:");

	prompt.replace('\n', ' ');
	if (path == NULL || path[0] == '\0') {
		/* Nobody to hand it to: asked here, where there is a display. */
		QApplication application(argc, argv);
		bool         given = false;
		QString      answer = QInputDialog::getText(nullptr, QStringLiteral("hull"),
		                                            QString::fromUtf8(prompt),
		                                            QLineEdit::Password, QString(), &given);

		if (!given)
			return 1;
		const QByteArray bytes = answer.toUtf8();

		fwrite(bytes.constData(), 1u, (size_t)bytes.size(), stdout);
		fputc('\n', stdout);
		return 0;
	}
	struct sockaddr_un address;
	int                fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);

	memset(&address, 0, sizeof address);
	address.sun_family = AF_UNIX;
	if (fd < 0 || strlen(path) >= sizeof address.sun_path) {
		fprintf(stderr, "hull-gui --askpass: no socket for %s\n", path);
		return 1;
	}
	memcpy(address.sun_path, path, strlen(path));
	if (connect(fd, (struct sockaddr *)&address, sizeof address) != 0) {
		fprintf(stderr, "hull-gui --askpass: %s: %s\n", path, strerror(errno));
		close(fd);
		return 1;
	}
	const QByteArray request = QByteArray(token != NULL ? token : "") + '\n' + prompt + '\n';

	if (!send_all(fd, request.constData(), (size_t)request.size())) {
		close(fd);
		return 1;
	}
	/* The answer, to the window's close: 'y' and what was typed, or 'n'. */
	QByteArray reply;
	char       chunk[512];

	for (;;) {
		ssize_t got = read(fd, chunk, sizeof chunk);

		if (got < 0 && errno == EINTR)
			continue;
		if (got <= 0)
			break;
		reply.append(chunk, (qsizetype)got);
		if (reply.size() > 8192)
			break;
	}
	close(fd);
	if (!reply.startsWith('y') || reply.size() > 8192)
		return 1;
	fwrite(reply.constData() + 1, 1u, (size_t)reply.size() - 1u, stdout);
	fputc('\n', stdout);
	reply.fill('\0');
	return 0;
}

askpass_server::askpass_server(QWidget *parent) : QObject(parent), parent_widget(parent) {}

askpass_server::~askpass_server()
{
	if (server != nullptr)
		server->close();
}

QProcessEnvironment askpass_server::environment(const QProcessEnvironment &base)
{
	QProcessEnvironment with = base;

	if (server == nullptr) {
		const QString name = QStringLiteral("hull-gui-ask-%1-%2")
		                         .arg(QCoreApplication::applicationPid())
		                         .arg(QRandomGenerator::system()->generate(), 8, 16,
		                              QLatin1Char('0'));

		server = new QLocalServer(this);
		/* The user's alone: a prompt nobody else may answer or raise. */
		server->setSocketOptions(QLocalServer::UserAccessOption);
		if (!server->listen(name)) {
			delete server;
			server = nullptr;
			return base;
		}
		for (int i = 0; i < 4; i++)
			token += QByteArray::number(QRandomGenerator::system()->generate(), 16);
		connect(server, &QLocalServer::newConnection, this, [this]() {
			while (QLocalSocket *socket = server->nextPendingConnection()) {
				connect(socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater);
				connect(socket, &QLocalSocket::readyRead, this, [this, socket]() { ask(socket); });
			}
		});
	}
	with.insert(QStringLiteral("HULL_ASKPASS"), QCoreApplication::applicationFilePath());
	/* Asked here even where the run has a terminal -- under qtty, this
	 * window's own, which a prompt would write over. */
	with.insert(QStringLiteral("HULL_ASKPASS_REQUIRE"), QStringLiteral("force"));
	with.insert(QStringLiteral("HULL_GUI_ASK"), server->fullServerName());
	with.insert(QStringLiteral("HULL_GUI_ASK_TOKEN"), QString::fromLatin1(token));
	return with;
}

/* A request, once its two lines are in: the token, then the prompt. */
void askpass_server::ask(QLocalSocket *socket)
{
	if (socket->property("asked").toBool())
		return;
	QByteArray had = socket->property("had").toByteArray() + socket->readAll();

	if (had.size() > 8192) {
		socket->abort();
		return;
	}
	if (had.count('\n') < 2) {
		socket->setProperty("had", had);
		return;
	}
	socket->setProperty("asked", true);
	const QList<QByteArray> lines = had.split('\n');

	if (lines[0] != token) {
		socket->abort();
		return;
	}
	bool          given = false;
	const QString answer = QInputDialog::getText(
	    parent_widget, QStringLiteral("Passphrase"),
	    QString::fromUtf8(lines[1]) +
	        QStringLiteral("\n\nAsked by a secret of the machine being started; "
	                       "Cancel stops its start."),
	    QLineEdit::Password, QString(), &given);
	/* The dialog ran the event loop; the helper may have gone. */
	if (socket->state() != QLocalSocket::ConnectedState)
		return;
	QByteArray reply = given ? QByteArray("y") + answer.toUtf8() : QByteArray("n");

	socket->write(reply);
	socket->flush();
	reply.fill('\0');
	socket->disconnectFromServer();
}

void askpass_server::export_environment()
{
	const QProcessEnvironment with = environment(QProcessEnvironment());

	for (const QString &key : with.keys())
		qputenv(key.toLocal8Bit().constData(), with.value(key).toLocal8Bit());
	if (with.contains(QStringLiteral("HULL_ASKPASS"))) {
		qputenv("SSH_ASKPASS", with.value(QStringLiteral("HULL_ASKPASS")).toLocal8Bit());
		qputenv("SSH_ASKPASS_REQUIRE", "force");
	}
}
