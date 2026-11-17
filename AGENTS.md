# AGENTS.md — ROCK_Loot_To_Hand

ROCK_Loot_To_Hand is a Fallout 4 VR F4SE plugin, an addon for ROCK: an item taken through the quick-loot view (a wand pointing at a container, no container or barter menu open) lands in a hand instead of the inventory.

- Source: `src/Plugin.cpp` (Query/Load, F4SE messages), `src/LootToHand.cpp` (container-changed sink, admission, hand choice, ROCK binding). `src/LootToHand.h` states the thread model: everything runs on the game's main thread.
- ROCK boundary: the addon owns admission (which takes count as quick loot) and hand choice (the pointing hand, else the other free hand, else the item stays in the inventory). ROCK owns the physical transfer through Grab `requestInventoryItemGrab` (drop the exact stack at the hand, grab it, return it to the inventory on failure) and reports each wand's target through Input `getWandPickReference`. It binds Core 2.0 (Read, Callbacks), Grab 2.1 (Read, Write) and Input 2.1 (Read); with a ROCK that lacks them it logs the refusal and stays off.
- ROCK's public headers come from `ROCK_INCLUDE_DIR` (default: ROCK's `include/` beside this workspace). Nothing of ROCK is linked.
- Build and deploy: `cmake --preset custom-fast`, then `cmake --build build-fast --config Release`. Deploys `ROCK_Loot_To_Hand.dll` and its PDB to `F4SE/Plugins` under the mod folder set by `COPY_PLUGIN_BASE_PATH` in `CMakeUserPresets.json`.
- Tests: `cmake --build build-fast --config Release --target build_tests`, then `ctest --test-dir build-fast -C Release --output-on-failure`.
- Runtime identity: DLL and F4SE registration `ROCK_Loot_To_Hand`; log `Documents\My Games\Fallout4VR\F4SE\ROCK_Loot_To_Hand.log`. No settings file.
