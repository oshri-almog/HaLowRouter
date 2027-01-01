// The HaLow driver's own messages (mmosal_printf, linker --wrap in build.ps1). The driver prints its
// errors ("Command 00:06 timed out", "Health check failed") to stdout, which nothing reads while the
// console is on the USB network port, so a radio chip that stopped answering left no trace. They are
// queued without a lock that the loop holds, and the loop writes them to the log; what is still queued
// when a stuck loop restarts the unit goes to the lines the next boot prints.
#pragma once

void halowLogLoop();        // loop task: queued messages -> log
void halowLogLastWords();   // restart path (no lock is waited for): queued messages -> next boot's log
