/*
 * Wasm/Emscripten smoke: init, pump(0), spawn-refused, shutdown.
 * Compiles natively too (spawn runs a no-op cr via pump).
 *
 *   emcc -O2 -Iinclude -I/path/to/memento/include \
 *        tests/test_wasm_smoke.c -o /tmp/suspenders_wasm.js
 *   node /tmp/suspenders_wasm.js
 */
#define MEMENTO_IMPLEMENTATION
#include "memento.h"
#define SUSPENDERS_IMPLEMENTATION
#include "suspenders.h"

#include <stdio.h>
#include <string.h>

static void hello(void *arg) {
    int *n = (int *)arg;
    *n = 1;
}

int main(void) {
    if (strcmp(SUSPENDERS_VERSION, "1.2.2") != 0) {
        fprintf(stderr, "version %s\n", SUSPENDERS_VERSION);
        return 1;
    }
    if (suspenders_init(0, 0) != SUSPENDERS_OK) {
        fprintf(stderr, "init failed\n");
        return 1;
    }

#if defined(SUSPENDERS_PLATFORM_WASM)
    if (suspenders_go(hello, NULL) != NULL) {
        fprintf(stderr, "spawn should fail on wasm\n");
        suspenders_shutdown();
        return 1;
    }
    if (suspenders_errno != SUSPENDERS_PERM) {
        fprintf(stderr, "spawn errno %d\n", suspenders_errno);
        suspenders_shutdown();
        return 1;
    }
    if (suspenders_pump(0) != 0) {
        fprintf(stderr, "idle pump should drain\n");
        suspenders_shutdown();
        return 1;
    }
#else
    int n = 0;
    if (!suspenders_go(hello, &n)) {
        fprintf(stderr, "spawn failed\n");
        suspenders_shutdown();
        return 1;
    }
    int steps = 0;
    while (suspenders_pump(0)) {
        if (++steps > 16) {
            fprintf(stderr, "pump did not drain\n");
            suspenders_shutdown();
            return 1;
        }
    }
    if (n != 1) {
        fprintf(stderr, "cr did not run\n");
        suspenders_shutdown();
        return 1;
    }
#endif

    suspenders_shutdown();
    printf("suspenders wasm smoke ok (%s)\n", SUSPENDERS_VERSION);
    return 0;
}
