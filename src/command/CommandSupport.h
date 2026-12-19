#pragma once

#include "ll/api/command/CommandHandle.h"
#include "ll/api/command/CommandRegistrar.h"
#include "mc/server/commands/CommandRawText.h"
#include <optional>
#include <string_view>
#include <vector>

namespace creatorx {
class Feedback;

enum class CreatorXBlockId {};
using BlockId = ll::command::SoftEnum<CreatorXBlockId>;
struct BlockParams { BlockId block; };
enum class CreatorXMaskId {};
using MaskId = ll::command::SoftEnum<CreatorXMaskId>;
struct MaskParams { MaskId mask; };

struct MaskOptions {
    MaskId mask;
    ll::command::Optional<CommandRawText> tail;

    std::string_view tailText() const {
        return tail ? std::string_view(tail->mText) : std::string_view{};
    }
};

struct BlockWithOptions {
    BlockId block;
    ll::command::Optional<CommandRawText> options;

    std::string arguments() const {
        return options ? block + " " + options->mText : std::string(block);
    }
};

template <class Params = ll::command::EmptyParam>
auto subOverload(ll::command::CommandHandle& handle, std::string_view name, bool subcommand) {
    auto overload = handle.overload<Params>();
    if (subcommand) (void)overload.text(name);
    return overload;
}

template <class T>
void updateSuggestions(std::vector<std::string> values) {
    auto& registrar = ll::command::CommandRegistrar::getServerInstance();
    constexpr auto name = ll::command::enum_name_v<T>;
    if (registrar.hasSoftEnum(name)) registrar.setSoftEnumValues(name, std::move(values));
    else registrar.tryRegisterSoftEnum(name, std::move(values));
}

bool shortCommandAvailable(CommandRegistry& registry, std::string_view name);
bool isConsole(CommandOrigin const& origin);

struct CommandArgs {
    std::vector<std::string_view> positional;
    std::string flags;
    std::optional<std::string_view> mask;

    bool has(char flag) const { return flags.find(flag) != std::string::npos; }
    std::string join(size_t first = 0, size_t end = std::string_view::npos) const;
};

// 返回值引用 raw 和 suppliedMask。表单和补全重载已分离的掩码无需再次分词。
std::optional<CommandArgs> parseFlags(
    std::string_view raw, std::string_view allowed, std::string_view usage, Feedback const& output,
    std::optional<std::string_view> suppliedMask = {}
);
} // namespace creatorx
