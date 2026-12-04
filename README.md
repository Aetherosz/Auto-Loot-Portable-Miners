# Auto-Loot Portable Miners

A Satisfactory mod (mod ID `AutoLootPortableMiners`) that empties full Portable Miners into your inventory when you get close to them.

A miner counts as full when it can't hold any more ore, which is 100 ore. Miners that are still filling up are left alone.

## Hotkeys
Set the keys in Options -> Keybindings -> Auto-Loot Portable Miners.

- **Pick up Portable Miners** (default `]`) picks up every Portable Miner within the hotkey range, ore included, the same way the game does it.
- **Deploy Portable Miners** (default `[`): with Portable Miners in your hand, packs them onto the ore nodes within the hotkey range (many miners per node, out to the edge of the node), filling the closest node first. When your hand runs out it takes more Portable Miners from your inventory and keeps going until the nodes are full or you have none left. With an empty hand, pressing it takes miners from your inventory first.

## Settings

Open Mods -> Mod Configuration -> Auto-Loot Portable Miners, from the main menu or the pause menu. Changes apply right away.

- **Enabled** turns auto-looting on or off without removing the mod.
- **Range (meters)** is how close you have to be to a miner for auto-loot. 1 - 50, default 5.
- **Hotkey range (meters)** is how far the hotkeys reach. 1 - 50, default 30.

The line at the top of the settings shows whether the mod is active or off.

## Good to know
- If the ore doesn't fit in your inventory, the miner keeps it until you have room.
- Nothing is collected while the game is paused.
- Multiplayer is not tested. It should run on the host and use the host's settings. The pick-up hotkey works only for the host.
- Windows client only for now. No dedicated server builds.

## Requirements
- Satisfactory 1.2.6 (build 520140) or newer
- SML 3.12.1 or newer

## Building
This is a Game Feature mod (it has hotkey assets). Put this repo at `<project>\Mods\GameFeatures\AutoLootPortableMiners` in the SatisfactoryModLoader starter project (SML 3.12.1) and package it with Alpakit, or with `RunUAT.bat ... PackagePlugin -DLCName=AutoLootPortableMiners`.

The assets in `Content` were made with `Scripts/make_input_assets.py` (instructions at the top of the file).
