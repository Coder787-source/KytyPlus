#ifndef KYTY_LOADER_GAME_PATCH_H_
#define KYTY_LOADER_GAME_PATCH_H_

#include "common/common.h"

#include <filesystem>
#include <vector>

namespace Loader {

struct Program;

namespace GamePatch {

bool Apply(const std::filesystem::path& plan_path, Program* main_program,
           const std::vector<Program*>& programs);
bool ApplyPending(Program* program);
// Optional, version-checked plan supplied by the launcher. No explicit patch is replaced.
bool ApplyAstroTimingDefault(Program* main_program);
// Built-in game fixes that need no patch file (KYTY_ASTRO_CB_SCALE). Main program, before it runs.
void ApplyBuiltin(Program* main_program);
void Clear();

} // namespace GamePatch

} // namespace Loader

#endif // KYTY_LOADER_GAME_PATCH_H_
