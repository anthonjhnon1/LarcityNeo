// `larp lib-exports`: list the `dll!export` pairs an import library describes
// (port of apps/larp/src/inspect.rs `lib_exports`, synced to 06c7b857).
#pragma once

#include <cstdio>

#include "cli.h"

namespace larp::app::lib_exports {

[[nodiscard]] int run(const LibExportsArgs& args, std::FILE* out = stdout, std::FILE* err = stderr);

}  // namespace larp::app::lib_exports
