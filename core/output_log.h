/*
 * output_log.h -- a machine's output as the core keeps it (project.md
 * section 4.10): its newest bytes, in records of one stream each, and a
 * place in it for each reader, by the offset of every byte the machine
 * has written. Keeping a piece and reading the next cost the same however
 * many records there are. Used from the core's loop alone.
 */
#ifndef HULL_CORE_OUTPUT_LOG_H
#define HULL_CORE_OUTPUT_LOG_H

#include <stddef.h>
#include <stdint.h>

typedef struct hull_log_record hull_log_record;

typedef struct {
	hull_log_record *head;
	hull_log_record *tail;
	size_t           size;
	uint64_t         start;   /* the offset of the first byte kept */
	uint64_t         end;     /* and of the byte after the last */
} hull_output_log;

/* A reader's place: `at` its next byte, and the record that was in, so
 * that the next is found without a walk. `record` is looked into only
 * while `record_start` is not before the log's start: records go from the
 * front alone, and offsets are never used again. */
typedef struct {
	uint64_t               at;
	const hull_log_record *record;
	uint64_t               record_start;
} hull_log_place;

/* `length` bytes of stream `fd` kept, and no more than `most` in all, the
 * oldest records going, but for the newest. Small pieces of one stream
 * join in one record. */
void hull_log_keep(hull_output_log *log, int fd, const uint8_t *bytes, size_t length, size_t most);

/* Every byte let go; the offsets go on from here. */
void hull_log_drop(hull_output_log *log);

/* How many bytes went before `place` read them, and `place` past them. */
uint64_t hull_log_lost(const hull_output_log *log, hull_log_place *place);

/* The next bytes at `place`, of one stream, `most` at most and none from
 * offset `until` on: how many, `*fd` and `*bytes` set, and `place` past
 * them; 0 where there are none. They stand until the log is next changed. */
size_t hull_log_next(const hull_output_log *log, hull_log_place *place, uint64_t until, size_t most, int *fd,
                     const uint8_t **bytes);

#endif
