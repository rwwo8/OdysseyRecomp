// Builds the game code library (runtime/gamelib.h) on the player's machine, from their own game files: the generator
// (tools/gen.py; shipped frozen as odysseygen/) turns exefs/main, exefs/sdk and exefs/subsdk0 into C, the bundled
// compiler (zig/) builds that into a private staging directory. Setup publishes the library and ID together.
#pragma once
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    // now and then, from the calling thread: how far the whole build is (0..1) and what it's doing
    void (*progress)(double fraction, const char *step);
    int jobs;  // compiler processes at once (>= 1)
} GameBuildOpts;

// Reads game_dir/exefs and builds into a fresh stage owned and cleaned up by setup.
bool gamebuild_run(const char *game_dir, const char *stage, const GameBuildOpts *opts, char *why, size_t why_size);
// The generator and the compiler are there (shipped builds; a source checkout with tools/venv and ODYSSEY_CC).
bool gamebuild_available(void);

#ifdef __cplusplus
}
#endif
