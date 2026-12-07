#pragma once

#include "CoreMinimal.h"
#include "HAL/IConsoleManager.h"

class AFGCharacterPlayer;
class AFGPortableMiner;
class AFGResourceNode;
class UInputComponent;
class UConfigManager;
class UConfigProperty;
class UFGInventoryComponent;
class UGameInstance;
class UWorld;

/**
 * Empties full Portable Miners near players into the player's inventory. Runs on the server
 * (single player, host or dedicated server), so in multiplayer only the host's settings should count (multiplayer is untested).
 */
class FAutoLootPortableMiners
{
public:
	static void RegisterHooks();

private:
	enum class EMenuMode { MainMenu, Client, InSave };

	/** How often miners are looked at. */
	static constexpr float ScanInterval = 0.5f;

	/** Input actions of the hotkeys, made in the editor (Content/Input). Keys are set in Options -> Keybindings. */
	static const TCHAR* PickUpActionPath;
	static const TCHAR* DeployActionPath;
	static const TCHAR* PortableMinerItemPath;
	static FAutoConsoleCommandWithWorld PickUpCommand;
	static FAutoConsoleCommandWithWorld DeployCommand;
	static FAutoConsoleCommandWithWorldAndArgs TestDeployCommand;
	static FAutoConsoleCommandWithWorld KeysCommand;
	/** Logs whether the mod's mapping context is active and which keys reach each hotkey action. */
	static void LogHotkeyState(AFGCharacterPlayer* Player, const TCHAR* When);

	static void RegisterConfig(UGameInstance* GameInstance);
	/** Binds the hotkeys on the local player's input component. */
	static void BindHotkeys(AFGCharacterPlayer* Player, UInputComponent* InputComponent);
	/** Hotkey: picks up every Portable Miner in hotkey range with the game's own pick-up. */
	static void PickUpMiners(AFGCharacterPlayer* Player);
	/** Hotkey: with Portable Miners in hand, packs them onto the nodes in hotkey range, closest node first. */
	static void DeployMiners(AFGCharacterPlayer* Player);
	/** Moves Portable Miners from the inventory into a hand slot and equips it. Returns how many moved. */
	static int32 RefillHand(AFGCharacterPlayer* Player);
	/** Runs DeployMiners again shortly, once the refilled stack is equipped. */
	static void DeployAgainSoon(AFGCharacterPlayer* Player);
	/** True if Portable Miners can go on this node (miners already on it don't matter). */
	static bool CanTakeMiners(const AFGResourceNode* Node);
	/** Locations of the Portable Miners on a node. */
	static void GetMinersOnNode(UWorld* World, const AFGResourceNode* Node, TArray<FVector>& OutLocations);
	/** Places to put miners on a node, center first. */
	static void GetDeploySpots(const AFGResourceNode* Node, TArray<FVector>& OutSpots);

	/** Distance between packed miners, in cm. */
	static constexpr double DeploySpacing = 90.0;
	/** Spots are offered out to this distance from the node's center; the game refuses the ones off the node. */
	static constexpr double DeployMaxRadius = 1500.0;
	/** Inside this distance, fully refused rings don't end the search (the center can be crowded). */
	static constexpr double DeployMinRadius = 400.0;
	/** Extra clearance (cm) around the player capsule where Deploy never places a miner. */
	static constexpr double PlayerClearanceMargin = 100.0;
	static void OnWorldCleanup(UWorld* World, bool bSessionEnded, bool bCleanupResources);

	/** Timer on the server: handles the full miners in range of each player. */
	static void Scan(UWorld* World);

	/** True if every slot of the inventory holds a complete stack. */
	static bool IsFull(const UFGInventoryComponent* Inventory);
	/** Moves everything from the miner to the player, or nothing if it doesn't all fit. */
	static bool Collect(AFGPortableMiner* Miner, AFGCharacterPlayer* Player);

	static UConfigProperty* GetConfigProperty(const FString& Key);
	static int32 GetConfigInt(const FString& Key, int32 Fallback);
	static bool GetConfigBool(const FString& Key, bool bFallback);
	static int32 GetRangeMeters();
	static int32 GetHotkeyRangeMeters();
	static void SetStatusText(const FString& Text);
	static void UpdateStatus(EMenuMode Mode);

	static TWeakObjectPtr<UConfigManager> ConfigManager;
	/** The world the scan timer runs in. */
	static TWeakObjectPtr<UWorld> ScannedWorld;
};
