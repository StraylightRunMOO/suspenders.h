/* Regression for a normal coroutine return and the modern nonblocking pump.
 * Use the native implementation with the caller's selected backend. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdio.h>
#include <stdlib.h>
#define MEMENTO_IMPLEMENTATION
#include "memento.h"
#define SUSPENDERS_IMPLEMENTATION
#include "suspenders.h"

static unsigned completed;
static void run(void *arg) {
    unsigned *n = arg;
    ++*n;
    suspenders_yield();
    ++completed;
}
int main(void) {
    unsigned entered = 0;
    if (suspenders_init(1, 0) != SUSPENDERS_OK) return 1;
    for (unsigned i = 0; i < 64; ++i) {
        if (!suspenders_spawn_local(run, &entered, SUSPENDERS_QOS_NORMAL)) {
            suspenders_shutdown();
            return 2;
        }
    }
    unsigned turns = 0;
    while (suspenders_pump(0) && ++turns < 4096u) {}
    suspenders_shutdown();
    if (entered != 64u || completed != 64u || turns >= 4096u) return 3;
    puts("legacy coroutine entry / pump: OK");
    return 0;
}
