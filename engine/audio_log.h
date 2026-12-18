/*
 * audio_log.h -- what a machine's sound sources play, logged as it plays
 * (project.md section 5.0): for a test, where nobody hears it, and beside
 * the speakers, where somebody does. Each source -- a PC's speaker, its FM
 * synthesis, its card -- is a sound device of its own, captured to a file of
 * its own (qemu's wavcapture, 16-bit stereo), which this follows: a line
 * when a source begins to play, one when what it plays changes -- a tone's
 * frequency, silence, a level -- and one when it stops, close to when it
 * happens. Each stream may be kept as a WAV file of its own.
 */

#ifndef HULL_AUDIO_LOG_H
#define HULL_AUDIO_LOG_H

#include <stddef.h>

#define HULL_AUDIO_SOURCES 4u

typedef struct hull_audio_log hull_audio_log;

/* What each line is also given to, a line without its newline. */
typedef void hull_audio_say(void *context, const char *line);

/* `count` sources, `names[i]` captured to `paths[i]` (made by the capture,
 * perhaps after this starts): followed on a thread of their own, each line
 * appended to `log_path` where it is not NULL and given to `say`, each
 * stream kept in `record_dir` where that is not NULL. NULL and why. */
hull_audio_log *hull_audio_log_start(const char *const *names, const char *const *paths, unsigned count,
                                     const char *log_path, const char *record_dir, hull_audio_say *say,
                                     void *context, char *why, size_t cap);

/* The machine is about to be killed: what each capture holds now is still
 * read, and nothing written after it, which is the emulator's flush as it
 * goes and nothing the machine played. */
void hull_audio_log_hush(hull_audio_log *log);

/* What was captured last read and said, the thread ended. */
void hull_audio_log_stop(hull_audio_log *log);

/* A played machine's sound socket (play/serve.h: a line "NAME sound 2 RATE
 * CHANNELS s16le", then blocks of a frame number, a count of sample frames
 * and the samples) copied to `wav_path` as it comes, as qemu's wavcapture
 * writes one, for a log to follow: the socket waited for up to ten seconds,
 * read on a thread of its own until it ends or the tap is stopped. NULL and
 * why. */
typedef struct hull_audio_tap hull_audio_tap;

hull_audio_tap *hull_audio_tap_start(const char *socket_path, const char *wav_path, char *why, size_t cap);
void hull_audio_tap_stop(hull_audio_tap *tap);

#endif
