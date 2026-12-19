#pragma once
class Player;
namespace creatorx::ui {
void openBuildMenu(Player& player);
void openSchematicMenu(Player& player);
enum class SchematicList { all, recent, favorites };
void openSchematicShortcuts(Player& player, SchematicList list);
void openTransformMenu(Player& player);
void openAdjustMenu(Player& player);
void openCopyOptions(Player& player);
}
