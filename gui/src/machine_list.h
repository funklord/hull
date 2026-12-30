/*
 * machine_list.h -- the machines the GUI shows: those the user added, a
 * spec file each and the name of one of its machines where it holds
 * several, and those the core holds now, whoever started them.
 *
 * The added ones are saved, `QSettings` under hull/hull-gui, and they
 * are the user's choices. The one place a file is found rather than
 * added is the machines' home, ~/hull, as VirtualBox's manager shows the
 * machines of its own folder: a NAME/hull.conf there is listed, and
 * added, unless the user removed it from the list, which is remembered
 * as that choice. A machine the core holds is shown for as long as it
 * does, saved by nobody.
 */

#ifndef HULL_GUI_MACHINE_LIST_H
#define HULL_GUI_MACHINE_LIST_H

#include <QList>
#include <QString>
#include <QStringList>

/* One added machine: `file`, its hull.conf, and `name` where the file's
 * (machines ...) holds more than one, as `hull run -f FILE NAME` takes. */
struct added_machine {
	QString file;
	QString name;

	bool operator==(const added_machine &other) const
	{
		return file == other.file && name == other.name;
	}
};

/* Where machines are kept, one folder each: ~/hull, as VirtualBox keeps
 * ~/VirtualBox VMs. */
QString machines_home();

QList<added_machine> load_added();
void                 save_added(const QList<added_machine> &list);

/* The machines' home's files the user took off the list, by path. */
QStringList load_removed();
void        save_removed(const QStringList &files);

/* The other hosts whose machines and runs are shown beside this one's,
 * each ssh://[USER@]HOST[:PORT][/DIR]; given without ssh:// too;
 * or fuzznet://HOST. */
QStringList other_hosts();
void        save_other_hosts(const QString &typed);

/* A host as a person names it: its URL with no ssh://. */
QString host_word(const QString &host);

/* Each HOME/NAME/hull.conf, in name order, neither in `added` nor in
 * `removed`: the machines found in the home. */
QList<added_machine> found_in(const QString &home, const QList<added_machine> &added,
                              const QStringList &removed);

/*
 * The id a run of `machine` gets, by the CLI's rule (cli/hull.c,
 * machine_id()): its name where given, else its hostname, else its file's
 * directory's name, lowercased into a DNS label. `hostname` is the spec's,
 * "" where it has none. "" where nothing is left of any.
 */
QString machine_id_of(const added_machine &machine, const QString &hostname);

/* A clone's hull.conf: `text` with its one `(hostname "...")` saying
 * `hostname`, so the copy's id is not the original's; `text` as it is
 * where it names none, its id then its folder's. "" where it names more
 * than one, a file of several machines, which Clone does not copy. */
QString with_hostname(const QString &text, const QString &hostname);

/*
 * Settings' editor, a file of one (machine ...) changed in one place and
 * nowhere else, its comments and layout kept: `path` the forms' heads
 * from the machine down, {"memory"} or {"tuning", "pc", "nic"}.
 *
 * spec_value: what follows the head of the form at `path`, as written --
 * `"2G"`, `e1000` -- or "" where the file says nothing there, the
 * default holding.
 *
 * spec_with: `text` with that form saying `value`, made with the forms
 * above it where they are missing; with `value` "" the form taken out,
 * so the default holds again. "" with `why` said where the file is not
 * one machine's.
 */
QString spec_value(const QString &text, const QStringList &path);

/* The forms inside the form at `path`, each its text as written -- a
 * (media ...)'s (medium ...) records -- in order; none where it is absent.
 * With `atoms`, its strings and symbols too, as a (lines ...)'s bare
 * names, so a list written back keeps them. */
QStringList spec_forms(const QString &text, const QStringList &path, bool atoms = false);
QString spec_with(const QString &text, const QStringList &path, const QString &value,
                  QString *why);

/* The hostname a `hull plan --resolved` line says, "" where none. */
QString hostname_in(const QString &resolved);

/* The names a `hull plan --resolved` line's form `key` holds, as
 * `(segments "a" (b ...))` or `(lines "a" (b (port 3)))`, each once, in
 * order; none where it has no such form. */
QStringList names_in(const QString &resolved, const QString &key);
QStringList segments_in(const QString &resolved);

/* The core's segments a machine is on: its (segments ...), then a board's
 * LoRa air, the core's segment lora-NAME, whose counters and impairments
 * `hull segment` reads and sets as any other's. */
QStringList network_segments(const QString &resolved);

/* A machine as New writes it: each field left empty, 0 or false is left
 * out of the file, so the spec's default holds and says so in the plan. */
struct new_machine {
	QString     hostname;
	QString     source;
	QString     backend;   /* a class or an engine, "" for the default */
	QStringList command;
	QString     memory;
	int         cpus = 0;
	bool        overlay = false;
	bool        ssh = false;
	QString     display;   /* "", window, vnc or local: (display ...) */
	QString     gpu;       /* "", virgl or venus: (tuning (qemu (gpu ...))) */
	bool        sound = false;  /* a pc's (sound hda), else qemu's (sound virtio) */
	/* A pc as VirtualBox's New makes one: an installer disc it boots
	 * from, and a new disk of this many GiB, ./disk.qcow2 beside its
	 * file, which the caller makes. Either replaces `source`. */
	QString     installer;
	int         disk_gigabytes = 0;
	/* An Apple II's floppy, a disk image in drive 1, the machine's
	 * written disks kept beside its file (#apple2). */
	QString     floppy;
	/* `command` is New's, written to keep up a machine whose image's own
	 * command is a lone shell (is_lone_shell), and the file says why. */
	bool        kept_up = false;
	/* A pc's guest, as VirtualBox's New asks its type: "windows" for
	 * Windows 8 to 11 -- q35, UEFI with Secure Boot and a TPM, its state
	 * kept, as hull setup windows writes it -- or "" for the plain PC. */
	QString     guest;
	/* A microcontroller board's name, (tuning (pc (machine BOARD))), on
	 * the pc backend, `source` its firmware's image: (boards.h). */
	QString     board;
};

/* Whether the disc image at `path` is a Windows installer of 8 or later,
 * by its volume label, as Microsoft names them: CENA_X64FREE_EN-US_DV9. */
bool is_windows_disc(const QString &path);

/* Whether the disc image at `path` is ReactOS's boot CD, by its volume
 * label: "ReactOS" on the project's own. */
bool is_reactos_disc(const QString &path);

/*
 * `machine` as a hull.conf's text, in the readable syntax of section 4.1:
 * strings with the reader's four escapes, `\\`, `\"`, `\n` and `\t`. ""
 * where a field could not be written as the spec's type -- a backend or
 * memory that is not a word, a control character in a string -- and
 * `why` then says which.
 */
QString spec_text(const new_machine &machine, QString *why);

/*
 * The fields `hull plan --explain` rejects in `text`, a hull.conf's,
 * planned from a file of its own in `dir` so that its relative paths are
 * that folder's: each "FIELD: rejected: WHY", empty where none is.
 * `*asked` false where the planner could not be asked -- no `hull`, no
 * room for the file, no answer in 30 s -- which a caller takes as no
 * verdict rather than a refusal.
 */
QStringList planner_refusals(const QString &hull, const QString &text, const QString &dir, bool *asked);

/*
 * The command `text` would run, as `hull plan --resolved` finds it in a
 * file in `dir` -- an image's own where the file names none -- each word
 * as the machine is given it; empty where the planner cannot be asked or
 * names none.
 */
QStringList resolved_command(const QString &hull, const QString &text, const QString &dir);

/* A spec's string by what it says, its quotes off and its escapes read;
 * anything else as it is. And back: a value as the string that says it. */
QString string_value(const QString &written);
QString string_text(const QString &value);

/*
 * A command's words as one line to edit, and the words of such a line: a
 * word that is empty or has a space is in quotes, and a quote in a word is
 * three, as QProcess::splitCommand has it -- which drops an empty word, so
 * the line is read here.
 */
QString command_line(const QStringList &words);
QStringList command_words(const QString &line);

/* The words of `text`'s (command ...), as the machine is given them; empty
 * for none. */
QStringList command_in(const QString &text);

/*
 * Whether `command` is a shell given no script: sh, bash and the like,
 * alone or with -l or -i. A machine's command has no terminal, so such a
 * one reads its end of input and ends at once -- debian:13's `bash`.
 */
bool is_lone_shell(const QStringList &command);

/* A PC's backend, whose machine New makes of its own media: pc, qemu's,
 * or virtualbox, VirtualBox's (virtualbox-pc). */
bool is_pc_backend(const QString &backend);

/*
 * A held machine's state as the core reports it, the engines' words: live
 * while it is created (booting), running, paused or stopping, so it may be
 * stopped, powered off or cut; ended once stopped or exited, so it may be
 * started again. Anything else is neither, and offers nothing.
 */
bool state_live(const QString &state);
bool state_ended(const QString &state);

/* The new disk New makes for `backend`'s PC, beside its file: a qcow2,
 * or for VirtualBox, which cannot open qemu's, a VDI. */
QString new_disk_name(const QString &backend);

#endif
