#include "command/CommandSupport.h"
#include "command/Feedback.h"
#include "edit/Pattern.h"
#include "mod/Global.h"
#include "mc/server/commands/CommandOrigin.h"
#include "mc/server/commands/CommandOriginType.h"

namespace creatorx {

bool shortCommandAvailable(CommandRegistry& registry, std::string_view name) {
    if (!config.command.shortCommands) return false;
    if (!registry.findCommand(std::string(name))) return true;
    logger.warn(tr("command.short_conflict", name, name));
    return false;
}

bool isConsole(CommandOrigin const& origin) {
    auto type = origin.getOriginType();
    return (type == CommandOriginType::DedicatedServer || type == CommandOriginType::DevConsole)
        && origin.getPermissionsLevel() >= CommandPermissionLevel::GameDirectors;
}

std::string CommandArgs::join(size_t first, size_t end) const {
    std::string result;
    for (size_t i = first; i < positional.size() && i < end; ++i) {
        if (!result.empty()) result += ' ';
        result += positional[i];
    }
    return result;
}

std::optional<CommandArgs> parseFlags(
    std::string_view raw, std::string_view allowed, std::string_view usage, Feedback const& output,
    std::optional<std::string_view> suppliedMask
) {
    CommandArgs args;
    args.mask = suppliedMask;
    auto tokens = edit::splitTokens(raw);
    for (size_t i = 0; i < tokens.size(); ++i) {
        auto token = tokens[i];
        if (!token.starts_with('-')) {
            args.positional.push_back(token);
            continue;
        }
        auto flags = token.substr(1);
        if (flags.empty() || flags.find_first_not_of(allowed) != std::string_view::npos) {
            output.error(tr(usage));
            return {};
        }
        args.flags += flags;
        for (char flag : flags) {
            if (flag != 'm') continue;
            if (args.mask) {
                output.error(tr(usage));
                return {};
            }
            if (++i == tokens.size() || tokens[i].starts_with('-')) {
                output.error(tr("mask.empty"));
                return {};
            }
            args.mask = tokens[i];
        }
    }
    if (args.mask) {
        auto& mask = *args.mask;
        if (mask.size() >= 2 && (mask.front() == '"' || mask.front() == '\'') && mask.back() == mask.front()) {
            mask = mask.substr(1, mask.size() - 2);
        }
        if (mask.find_first_not_of(" \t") == std::string_view::npos) {
            output.error(tr("mask.empty"));
            return {};
        }
    }
    return args;
}
} // namespace creatorx
