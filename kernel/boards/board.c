/* Build-time board selection (HONTOH_BOARD_* set by the Makefile). */
#include "board.h"

#ifndef HONTOH_BOARD_ID
#define HONTOH_BOARD_ID 1
#endif

const hontoh_board_t *hontoh_board_current(void) {
#if HONTOH_BOARD_ID == 2
	return &hontoh_board_hiby_r1;
#else
	return &hontoh_board_v1;
#endif
}
