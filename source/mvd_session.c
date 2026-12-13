/* Only a matching installed title can retain MVD through process exit.
 * A 3DSX must return its resources to the loader. */
#ifdef TWVIEWER_MVD_SESSION
#include <3ds.h>
#include "mvd_session.h"

static bool process_session;

bool mvd_session_enable(void) {
    u64 title = 0;
    process_session = !envIsHomebrew() && APT_GetProgramID(&title) == 0 &&
                      title == TWVIEWER_TITLE_ID;
    return process_session;
}

/* libctru's __ctru_exit has already called __appExit (including aptExit)
 * and switched stacks. Its final routine normally unmaps both heaps
 * before the APT callback. For a retained MVD session keep those mappings
 * through that callback and let process teardown reclaim them together
 * with the service handle. Preserve the rest of libctru's exit order.
 * See libctru/source/system/ctru_exit.c. */
extern void __real___libctru_exit(int rc) __attribute__((noreturn));
extern void envDestroyHandles(void);
extern Result __sync_fini(void);
extern void (*__system_retAddr)(void);

void __attribute__((noreturn)) __wrap___libctru_exit(int rc) {
    if (!process_session) __real___libctru_exit(rc);
    envDestroyHandles();
    __sync_fini();
    if (__system_retAddr) __system_retAddr();
    svcExitProcess();
}
#endif
