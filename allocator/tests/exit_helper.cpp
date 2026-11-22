// A library that is set up before N00Balloc, so it is torn down after N00Balloc (see allocate_during_exit)
#include <stdlib.h>

void* free_at_exit;

static struct FreeAtExit {
    ~FreeAtExit() {
        if (free_at_exit) {
            free(free_at_exit);
            free(malloc(64));
        }
    }
} free_at_exit_on_destruction;
