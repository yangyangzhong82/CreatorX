#include "I18n/Errors.h"
#include "ui/AdvancedMenu.h"
#include "ui/Menu.h"
#include "command/AdvancedCommands.h"
#include "command/EditCommands.h"
#include "command/SelectionCommands.h"
#include "mod/Global.h"
#include "schematic/Schematic.h"
#include "session/PlayerSession.h"
#include "ll/api/form/CustomForm.h"
#include "ll/api/form/ModalForm.h"
#include "ll/api/form/SimpleForm.h"
#include "mc/world/actor/player/Player.h"
#include <charconv>
#include <array>
#include <algorithm>
#include <cmath>

namespace creatorx::ui {
namespace {
std::string text(std::string_view key) {return std::string(tr(key));}
using Values=std::unordered_map<std::string,ll::form::CustomFormElementResult>;
std::string input(Values const& values,std::string const& key) {
    if(auto it=values.find(key);it!=values.end()) if(auto value=std::get_if<std::string>(&it->second)) return *value;
    return {};
}
size_t number(Values const& values,std::string const& key) {
    if(auto it=values.find(key);it!=values.end()) {
        if(auto value=std::get_if<uint64>(&it->second)) return *value;
        if(auto value=std::get_if<double>(&it->second)) return size_t(*value);
    }
    return 0;
}
void showTransform(Player& player, std::string const& error = {}) {
    static constexpr std::array axes{core::Direction::me, core::Direction::east, core::Direction::up, core::Direction::south};
    auto const& options = getSession(player).menu.transform;
    ll::form::CustomForm form(text("menu.transform"));
    if (!error.empty()) form.appendLabel("§c" + error + "§r");
    form.appendDropdown("mode", text("menu.action"), {text("menu.rotate"), text("menu.flip")}, options.flip);
    form.appendInput("y", text("menu.rotation_y"), "90", options.y);
    form.appendInput("x", text("menu.rotation_x"), "0", options.x);
    form.appendInput("z", text("menu.rotation_z"), "0", options.z);
    form.appendDropdown("axis", text("menu.resize_direction"),
        {text("menu.dir_me"), text("menu.dir_east"), text("menu.dir_up"), text("menu.dir_south")}, options.axis);
    form.sendTo(player, [](Player& target, ll::form::CustomFormResult const& result, ll::form::FormCancelReason) {
        if (!result) return openClipboardRoot(target);
        auto& options = getSession(target).menu.transform;
        options = {number(*result, "mode") == 1, std::min(number(*result, "axis"), axes.size() - 1),
                   input(*result, "y"), input(*result, "x"), input(*result, "z")};
        std::string message;
        Feedback out(target, &message);
        if (options.flip) {
            if (!flipClipboard(target, out, axes[options.axis])) showTransform(target, message);
            return;
        }
        std::array<int, 3> values{};
        std::array<std::string_view, 3> raw{options.y, options.x, options.z};
        for (size_t i = 0; i < raw.size(); ++i) {
            auto [end, ec] = std::from_chars(raw[i].data(), raw[i].data() + raw[i].size(), values[i]);
            if (ec != std::errc{} || end != raw[i].data() + raw[i].size())
                return showTransform(target, text("clipboard.rotation_invalid"));
        }
        if (!rotateClipboard(target, out, values[0], values[1], values[2])) showTransform(target, message);
    });
}

void openSchematicBrowser(Player& player, std::string filter = {}, size_t page = 0, SchematicList list = SchematicList::all);
void openSchematicFile(Player& player, std::string name, std::string filter, size_t page);

void openSchematicSearch(Player& player, std::string filter) {
    ll::form::CustomForm form(text("menu.schem_search"));
    form.appendInput("filter", text("menu.schem_name"), "", filter);
    form.sendTo(player, [filter = std::move(filter)](
        Player& target, ll::form::CustomFormResult const& result, ll::form::FormCancelReason
    ) {
        openSchematicBrowser(target, result ? input(*result, "filter") : filter);
    });
}

void openSchematicPlace(
    Player& player, std::string name, std::string filter, size_t page,
    SchematicList list = SchematicList::all, std::string const& error = {}
) {
    auto const& menu = getSession(player).menu;
    ll::form::CustomForm form(text("menu.schem_place"));
    if (!error.empty()) form.appendLabel("§c" + error + "§r");
    form.appendLabel(name);
    form.appendToggle("skip_air", text("menu.paste_skip_air"), menu.placeSkipAir);
    form.appendToggle("entities", text("menu.copy_entities"), menu.placeEntities);
    form.setSubmitButton(text("menu.apply"));
    form.sendTo(player, [name = std::move(name), filter = std::move(filter), page, list](
        Player& target, ll::form::CustomFormResult const& result, ll::form::FormCancelReason
    ) {
        if (!result) {
            if (list == SchematicList::all) return openSchematicFile(target, name, filter, page);
            return openSchematicBrowser(target, filter, page, list);
        }
        auto& menu = getSession(target).menu;
        menu.placeSkipAir = number(*result, "skip_air") != 0;
        menu.placeEntities = number(*result, "entities") != 0;
        std::string message;
        if (!executeSchematic(target, Feedback(target, &message), "place", name, "mcstructure",
                              menu.placeSkipAir, menu.placeEntities))
            return openSchematicPlace(target, name, filter, page, list, message);
        if (list == SchematicList::all) openSchematicBrowser(target, filter, page);
    });
}

void openSchematicFile(Player& player, std::string name, std::string filter, size_t page) {
    ll::form::SimpleForm form(name);
    form.appendButton(text("menu.schem_load"));
    form.appendButton(text("menu.schem_place"));
    auto const& favorites = getSession(player).menu.favoriteSchematics;
    auto favorite = std::ranges::find(favorites, name) != favorites.end();
    form.appendButton(text(favorite ? "menu.schem_unfavorite" : "menu.schem_favorite"));
    form.appendButton(text("menu.schem_delete"));
    form.appendButton(text("menu.schem_browse"));
    form.sendTo(player, [name = std::move(name), filter = std::move(filter), page](
        Player& target, int selected, ll::form::FormCancelReason
    ) {
        if (selected == 0) {
            if (executeSchematic(target, Feedback(target), "load", name)) return;
            return openSchematicFile(target, name, filter, page);
        }
        if (selected == 1) return openSchematicPlace(target, name, filter, page);
        if (selected == 2) {
            auto& favorites = getSession(target).menu.favoriteSchematics;
            if (!std::erase(favorites, name)) favorites.push_front(name);
            saveSession(target.getUuid());
            return openSchematicFile(target, name, filter, page);
        }
        if (selected != 3) return openSchematicBrowser(target, filter, page);
        ll::form::ModalForm confirm(
            text("menu.schem_delete"), tr("menu.schem_delete_confirm", name),
            text("menu.confirm_yes"), text("menu.confirm_no")
        );
        confirm.sendTo(target, [name, filter, page](Player& p, ll::form::ModalFormResult result, ll::form::FormCancelReason) {
            if (result == ll::form::ModalFormSelectedButton::Upper
                && executeSchematic(p, Feedback(p), "delete", name, "cxs", false, false, /*confirmed=*/true)) {
                openSchematicBrowser(p, filter, page);
            } else {
                openSchematicFile(p, name, filter, page);
            }
        });
    });
}

void openSchematicBrowser(Player& player, std::string filter, size_t page, SchematicList list) {
    std::vector<std::string> files;
    try {
        files = schematic::listFiles(filter);
    } catch (std::filesystem::filesystem_error const&) {
        Feedback(player).error(currentErrorMessage());
        return openSchematicMenu(player);
    }

    bool quick = list != SchematicList::all;
    auto title = "menu.schem_browse";
    auto empty = "menu.schem_no_results";
    if (quick) {
        auto& menu = getSession(player).menu;
        bool recent = list == SchematicList::recent;
        title = recent ? "menu.schem_recent" : "menu.schem_favorites";
        empty = recent ? "menu.schem_recent_empty" : "menu.schem_favorites_empty";
        auto& names = recent ? menu.recentSchematics : menu.favoriteSchematics;
        std::erase_if(names, [&](auto const& name) { return !std::ranges::binary_search(files, name); });
        files.assign(names.begin(), names.end());
    }

    constexpr size_t pageSize = 12;
    auto last = files.empty() ? size_t{0} : (files.size() - 1) / pageSize;
    page = std::min(page, last);
    ll::form::SimpleForm form(text(title),
        files.empty() ? text(empty) : tr(quick ? "menu.schem_quick_page" : "menu.schem_page", page + 1, last + 1));
    auto begin = std::min(page * pageSize, files.size());
    auto end = std::min(begin + pageSize, files.size());
    std::vector<std::string> entries;
    for (size_t i = begin; i < end; ++i) {
        form.appendButton(files[i]);
        entries.push_back(std::move(files[i]));
    }
    int previous = -2, next = -2;
    auto row = int(entries.size());
    if (page > 0) {
        previous = row++;
        form.appendButton(text("menu.block_previous"));
    }
    if (page < last) {
        next = row++;
        form.appendButton(text("menu.block_next"));
    }
    auto search = row;
    form.appendButton(text(quick ? "menu.schem_browse" : "menu.schem_search"));
    form.appendButton(text(quick ? "menu.back" : "menu.schematics"));
    form.sendTo(player, [entries = std::move(entries), filter = std::move(filter), page, previous, next, search, list, quick](
        Player& target, int selected, ll::form::FormCancelReason
    ) {
        if (selected >= 0 && size_t(selected) < entries.size()) {
            if (quick) return openSchematicPlace(target, entries[size_t(selected)], filter, page, list);
            return openSchematicFile(target, entries[size_t(selected)], filter, page);
        }
        if (selected == previous && page > 0) return openSchematicBrowser(target, filter, page - 1, list);
        if (selected >= 0 && selected == next) return openSchematicBrowser(target, filter, page + 1, list);
        if (quick) {
            if (selected == search) return openSchematicBrowser(target);
            return openMainMenu(target);
        }
        if (selected == search) return openSchematicSearch(target, filter);
        openSchematicMenu(target);
    });
}

void openSchematicSave(
    Player& player, bool selection, std::string name, size_t format, bool entities = false, std::string const& error = {}
) {
    static const std::vector<std::string> formats{"cxs", "mcstructure", "schem", "litematic"};
    ll::form::CustomForm form(text(selection ? "menu.schem_export" : "menu.schem_save"));
    if (!error.empty()) form.appendLabel("§c" + error + "§r");
    form.appendInput("name", text("menu.schem_name"), "house", name);
    form.appendDropdown("format", text("menu.schem_format"), formats, format);
    if (selection) form.appendToggle("entities", text("menu.copy_entities"), entities);
    form.sendTo(player, [selection](Player& target, ll::form::CustomFormResult const& result, ll::form::FormCancelReason) {
        if (!result) return openSchematicMenu(target);
        auto name = input(*result, "name");
        auto format = std::min(number(*result, "format"), formats.size() - 1);
        std::string message;
        bool entities = selection && number(*result, "entities") != 0;
        if (!executeSchematic(
                target, Feedback(target, &message), selection ? "export" : "save", name, formats[format], false, entities
            )) {
            openSchematicSave(target, selection, std::move(name), format, entities, message);
        }
    });
}
} // namespace

void openSchematicShortcuts(Player& player, SchematicList list) {
    openSchematicBrowser(player, {}, 0, list);
}

void openSchematicMenu(Player& player) {
    ll::form::SimpleForm form(text("menu.schematics"));
    bool canSave = bool(getSession(player).clipboard);
    form.appendButton(text("menu.schem_browse"));
    form.appendButton(text("menu.schem_export"));
    if (canSave) form.appendButton(text("menu.schem_save"));
    form.appendButton(text("menu.clipboard"));
    form.sendTo(player, [canSave](Player& target, int selected, ll::form::FormCancelReason) {
        if (selected == 0) return openSchematicBrowser(target);
        if (selected == 1) return openSchematicSave(target, true, {}, 1);
        if (selected == 2 && canSave) return openSchematicSave(target, false, {}, 0);
        openClipboardRoot(target);
    });
}

namespace {
void showAdjust(Player& player, Values const& saved = {}, std::string const& error = {}) {
    static constexpr std::array directions{core::Direction::me, core::Direction::up, core::Direction::down,
        core::Direction::north, core::Direction::south, core::Direction::east, core::Direction::west};
    ll::form::CustomForm form(text("menu.adjust_selection"));
    if (!error.empty()) form.appendLabel("§c" + error + "§r");
    form.appendDropdown("mode", text("menu.action"),
        {text("command.shift"), text("command.outset"), text("command.inset")}, number(saved, "mode"));
    form.appendInput("amount", text("menu.resize_amount"), "1", saved.empty() ? "1" : input(saved, "amount"));
    form.appendDropdown("direction", text("menu.resize_direction"),
        {text("menu.dir_me"), text("menu.dir_up"), text("menu.dir_down"), text("menu.dir_north"),
         text("menu.dir_south"), text("menu.dir_east"), text("menu.dir_west")}, number(saved, "direction"));
    form.sendTo(player, [](Player& target, ll::form::CustomFormResult const& result, ll::form::FormCancelReason) {
        if (!result) return openSelectionRoot(target);
        auto raw = input(*result, "amount");
        int amount = 0;
        auto [end, ec] = std::from_chars(raw.data(), raw.data() + raw.size(), amount);
        if (ec != std::errc{} || end != raw.data() + raw.size() || amount < 0)
            return showAdjust(target, *result, text("selection.resize_amount"));
        auto mode = number(*result, "mode");
        std::string message;
        Feedback out(target, &message);
        bool ok;
        if (mode == 1) ok = outsetSelection(target, out, amount, true, true);
        else if (mode == 2) ok = insetSelection(target, out, amount);
        else {
            auto direction = directions[std::min(number(*result, "direction"), directions.size() - 1)];
            if (direction == core::Direction::me) direction = facingDirection(target);
            ok = shiftSelection(target, out, amount, direction);
        }
        if (!ok) showAdjust(target, *result, message);
    });
}

void showCopyOptions(Player& player, Values const& saved = {}, std::string const& error = {}) {
    ll::form::CustomForm form(text("menu.copy_options"));
    if (!error.empty()) form.appendLabel("§c" + error + "§r");
    form.appendToggle("cut", text("menu.cut"), number(saved, "cut") != 0);
    form.appendToggle("entities", text("menu.copy_entities"), number(saved, "entities") != 0);
    form.appendInput("mask", text("menu.mask_input"), "#existing", input(saved, "mask"));
    form.appendInput("pattern", text("menu.cut_pattern"), "air", saved.empty() ? "air" : input(saved, "pattern"));
    form.sendTo(player, [](Player& target, ll::form::CustomFormResult const& result, ll::form::FormCancelReason) {
        if (!result) return openClipboardRoot(target);
        auto mask = input(*result, "mask"), pattern = input(*result, "pattern");
        std::string message;
        if (!copySelection(target, Feedback(target, &message), number(*result, "cut") != 0,
                           pattern.empty() ? std::nullopt : std::optional<std::string_view>(pattern),
                           mask.empty() ? std::nullopt : std::optional<std::string_view>(mask), number(*result, "entities") != 0))
            showCopyOptions(target, *result, message);
    });
}
} // namespace

void openTransformMenu(Player& player) { showTransform(player); }
void openAdjustMenu(Player& player) { showAdjust(player); }
void openCopyOptions(Player& player) { showCopyOptions(player); }
} // namespace creatorx::ui
