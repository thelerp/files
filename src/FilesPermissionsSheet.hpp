#pragma once

#include "fs/directory_entries.h"
#include "lerp/kit/LerpKit.hpp"

#include <functional>
#include <vector>

namespace lerp::files {

void showPermissionsAndAclSheet(lerp::kit::Window* win,
                                std::vector<luciole::DirectoryEntry> entries,
                                std::function<void()> onApplied);

} // namespace lerp::files
