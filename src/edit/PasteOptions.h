#pragma once

#include <optional>
#include <string>

namespace creatorx {

struct PasteOptions {
    bool skipAir  = false; // -a
    bool original = false; // -o
    bool select   = false; // -s
    bool preview  = false; // -p
    bool entities = false; // -e
    std::optional<std::string> mask;
};

} // namespace creatorx
