// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#include "os_api.h"
#include <stdio.h>

int main(void) {
    // The kernel owns the curses session, network stack and EFS writes.
    if (efi64dos_syscall(SYS_ADD_FEATURES, 0, 0, 0) < 0) {
        fputs("Run /usr/bin/SETUP.EXE from the installed system.\n", stderr);
        return 1;
    }
    return 0;
}
