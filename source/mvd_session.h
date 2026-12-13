#pragma once
#include <stdbool.h>

/* Called once, only after the video subsystem has initialized. */
#ifdef TWVIEWER_MVD_SESSION
#define TWVIEWER_TITLE_ID 0x000400000ECA1100ULL
bool mvd_session_enable(void);
#else
static inline bool mvd_session_enable(void) { return false; }
#endif
