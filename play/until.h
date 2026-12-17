/*
 * until.h -- the addresses an (until (PC ...)) stops at, as many as are
 * asked for, in hull-genesis and hull-32x. Asked before every instruction
 * the machine runs, so they are sorted and searched by halves: a thousand
 * cost ten looks, where the sixteen there once were cost sixteen.
 */
#ifndef HULL_PLAY_UNTIL_H
#define HULL_PLAY_UNTIL_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct until_list {
	uint32_t *pc;        /* ascending */
	int       count;
	int       room;
} until_list;

/* One more address, in its place. 0, or -1 without memory. */
static inline int until_add(until_list *list, uint32_t pc)
{
	int at = list->count;

	if (list->count == list->room) {
		int       room = list->room ? 2 * list->room : 64;
		uint32_t *grown = realloc(list->pc, (size_t)room * sizeof *grown);

		if (grown == NULL)
			return -1;
		list->pc   = grown;
		list->room = room;
	}
	while (at > 0 && list->pc[at - 1] > pc)
		at--;
	memmove(list->pc + at + 1, list->pc + at, (size_t)(list->count - at) * sizeof *list->pc);
	list->pc[at] = pc;
	list->count++;
	return 0;
}

static inline int until_has(const until_list *list, uint32_t pc)
{
	int low = 0, high = list->count;

	while (low < high) {
		int middle = low + (high - low) / 2;

		if (list->pc[middle] < pc)
			low = middle + 1;
		else
			high = middle;
	}
	return low < list->count && list->pc[low] == pc;
}

#endif
