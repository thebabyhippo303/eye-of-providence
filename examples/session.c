// SPDX-License-Identifier: GPL-3.0-only
// Minimal host. No game, firmware, ROM, or capture is needed.
#include <providence/session.h>
#include <stdio.h>

int main(int argc, char** argv) {
    if (argc != 2) {
        fprintf(stderr, "Usage: %s OUTPUT_DIRECTORY\n", argv[0]);
        return 2;
    }
    void* session = sagas_gx_graphics_open(NULL, 0, argv[1], "vulkan");
    if (!session) {
        fputs("Could not open a graphics session.\n", stderr);
        return 1;
    }
    int ready = sagas_gx_loading_wait(session);
    // A real host would submit frames here using its console's interface.
    sagas_gx_graphics_close(session);
    if (!ready) {
        fputs("The session closed before initialization finished.\n", stderr);
        return 1;
    }
    puts("Renderer initialized and closed successfully.");
    return 0;
}
