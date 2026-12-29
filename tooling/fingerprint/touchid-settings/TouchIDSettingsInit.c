// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <stdlib.h>
#include <string.h>

extern void piano_touchid_settings_bootstrap(void);

__attribute__((constructor))
static void piano_touchid_settings_ctor(void) {
    const char *prog = getprogname();
    if (!prog || strcmp(prog, "Touch ID & Password") != 0) return;
    piano_touchid_settings_bootstrap();
}
