/*
 * output_log.c -- a machine's output kept in records (output_log.h).
 *
 * A board's UART gives its bytes a few at a time, and a record to each
 * made hundreds of thousands of them in a full log. They join, so a log
 * is a few hundred records; output that alternates between two streams a
 * few bytes at a time still makes many, which is why a reader keeps its
 * place as well.
 */
#include "output_log.h"

#include <stdlib.h>
#include <string.h>

#define RECORD_ROOM 4096u   /* what small pieces join up to */

struct hull_log_record {
	hull_log_record *next;
	uint64_t         start;    /* the offset of its first byte */
	uint32_t         length;
	uint32_t         room;
	uint8_t          fd;
	uint8_t          bytes[];
};

void hull_log_keep(hull_output_log *log, int fd, const uint8_t *bytes, size_t length, size_t most)
{
	hull_log_record *r = log->tail;

	if (length == 0u)
		return;
	if (r == NULL || r->fd != (uint8_t)fd || r->room - r->length < length) {
		/* Its own size where the stream changes, and twice the last's as
		 * one goes on: room for what does not come is at most as much
		 * again as what did. */
		size_t room = r != NULL && r->fd == (uint8_t)fd ? 2u * (size_t)r->room : 0u;

		room = room > RECORD_ROOM ? RECORD_ROOM : room;
		room = room < length ? length : room;
		if ((r = malloc(sizeof *r + room)) == NULL)
			return;
		r->next   = NULL;
		r->start  = log->end;
		r->length = 0u;
		r->room   = (uint32_t)room;
		r->fd     = (uint8_t)fd;
		if (log->tail != NULL)
			log->tail->next = r;
		else
			log->head = r;
		log->tail = r;
	}
	memcpy(r->bytes + r->length, bytes, length);
	r->length += (uint32_t)length;
	log->size += length;
	log->end  += length;
	while (log->size > most && log->head != log->tail) {
		hull_log_record *old = log->head;

		log->head   = old->next;
		log->size  -= old->length;
		log->start += old->length;
		free(old);
	}
}

void hull_log_drop(hull_output_log *log)
{
	while (log->head != NULL) {
		hull_log_record *next = log->head->next;

		free(log->head);
		log->head = next;
	}
	log->tail  = NULL;
	log->size  = 0u;
	log->start = log->end;
}

uint64_t hull_log_lost(const hull_output_log *log, hull_log_place *place)
{
	uint64_t lost = place->at < log->start ? log->start - place->at : 0u;

	place->at += lost;
	return lost;
}

size_t hull_log_next(const hull_output_log *log, hull_log_place *place, uint64_t until, size_t most, int *fd,
                     const uint8_t **bytes)
{
	const hull_log_record *r = place->record;
	uint64_t               n;

	until = until < log->end ? until : log->end;
	if (place->at < log->start || place->at >= until)
		return 0u;
	/* No record yet, or one the log has let go: found by a walk, once. */
	if (r == NULL || place->record_start < log->start)
		r = place->at >= log->tail->start ? log->tail : log->head;
	while (place->at >= r->start + r->length)
		r = r->next;
	place->record       = r;
	place->record_start = r->start;
	n = r->start + r->length - place->at;
	n = n > until - place->at ? until - place->at : n;
	n = n > most ? most : n;
	*fd    = r->fd;
	*bytes = r->bytes + (place->at - r->start);
	place->at += n;
	return (size_t)n;
}
