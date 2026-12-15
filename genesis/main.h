/*
 * main.h -- what Genesis Plus GX's SDL port's osd.h asks of its frontend,
 * hull-genesis being the frontend (genesis/main.c).
 */
#ifndef HULL_GENESIS_MAIN_H
#define HULL_GENESIS_MAIN_H

#define MAX_INPUTS 8

extern int debug_on;
extern int log_error;
extern int sdl_input_update(void);

#endif
