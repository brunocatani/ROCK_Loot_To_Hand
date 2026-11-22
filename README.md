# ROCK Loot to Hand

A Fallout 4 VR addon for ROCK: what you take from a container lands in your hand.

## How it works

Point a hand at a container and take an item from the quick-loot list. The item appears in the hand that points at the container. Take another item while that hand still holds the first one and they swap: the first item goes to your inventory and the new one takes its place in your hand. If the pointing hand is busy with anything else (a weapon, or something you picked up yourself), the other hand takes the item the same way; when neither hand can, it goes to your inventory as usual. A weapon you take is equipped into that hand instead, by the same rule: a free hand, or the hand holding your earlier take, which goes to your inventory first. A gun identical to the one you carry becomes a second gun in the other hand; the one you carry stays where it is. Weapons you hold or carry are never swapped away.

Hold a piece of clothing or armor against your body (chest, belly, shoulders, neck or head) for 2 seconds and you put it on. It works for anything you hold, whether you looted it or picked it up in the world, and with one hand or both. If you already wear an identical piece, the new one goes to your inventory instead.

Only quick-loot takes go to a hand. The full container menu, bartering and items given by scripts go to your inventory. A stack (ammo, for example) puts one item in the hand and the rest in your inventory.

## Requirements and installation

- Fallout 4 VR 1.2.72.0 and F4SEVR.
- ROCK with Grab 2.2, Input 2.1 and Weapon 2.0 and its requirements. With an older ROCK the addon logs the mismatch in `ROCK_Loot_To_Hand.log` and stays off.

Install through your mod manager and launch the game through F4SEVR. The plugin belongs at `Data/F4SE/Plugins/ROCK_Loot_To_Hand.dll`. There are no settings: remove the plugin to turn it off.

<details>
<summary>Building from source</summary>

Requires Windows x64, Visual Studio 2022 with the v143 C++ toolset, CMake 4.2 or newer, vcpkg (`VCPKG_ROOT`), CommonLibF4VR and ROCK's public headers (`include/ROCK/`). The project uses C++23.

Copy [CMakeUserPresets.json.template](CMakeUserPresets.json.template) to `CMakeUserPresets.json`, set your CommonLibF4VR path and the mod folder to deploy to, and set `ROCK_INCLUDE_DIR` to ROCK's `include/` folder when it is not where `CMakeLists.txt` looks by default.

```powershell
cmake --preset custom-fast
cmake --build build-fast --config Release
```

</details>

## Source and license

[GNU GPL v3 only (GPL-3.0-only)](LICENSE).
