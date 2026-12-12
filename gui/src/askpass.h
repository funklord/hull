/*
 * askpass.h -- a passphrase a run's secret asks for, asked in the window.
 *
 * A run hull-gui starts has no terminal of its own, so `hull run` asks
 * $HULL_ASKPASS for what a secret's command reads with echo off (an age
 * file's passphrase). hull-gui names itself: `hull-gui --askpass PROMPT`
 * hands the prompt to the window that started the run, over a socket
 * only that window listens on, and prints what was typed there.
 */

#ifndef HULL_GUI_ASKPASS_H
#define HULL_GUI_ASKPASS_H

#include <QByteArray>
#include <QObject>
#include <QProcessEnvironment>

class QLocalServer;
class QWidget;

/* HULL_ASKPASS's call, `hull-gui PROMPT`, or `hull-gui --askpass PROMPT`:
 * 0 having printed the answer, 1 where it was cancelled or nobody could
 * be asked. */
int askpass_main(int argc, char **argv, const char *prompt);

/* The window's end: listens once asked for an environment, and shows each
 * prompt that comes with its token as a password dialog over `parent`. */
class askpass_server : public QObject {
	Q_OBJECT

public:
	explicit askpass_server(QWidget *parent);
	~askpass_server() override;

	/* `base` with HULL_ASKPASS naming this program and the socket and its
	 * token, for a run; `base` alone where the socket cannot be had. */
	QProcessEnvironment environment(const QProcessEnvironment &base);

	/* The same into this process's own environment, with ssh's
	 * SSH_ASKPASS, for what it forks without a QProcess: a remote core's
	 * ssh, whose password or new host key is then asked in the window. */
	void export_environment();

private:
	void ask(class QLocalSocket *socket);

	QWidget      *parent_widget;
	QLocalServer *server = nullptr;
	QByteArray    token;
};

#endif
