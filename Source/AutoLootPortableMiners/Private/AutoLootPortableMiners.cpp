#include "AutoLootPortableMiners.h"

#include "AutoLootPortableMinersConfig.h"

#include "Configuration/ConfigManager.h"
#include "Configuration/Properties/ConfigPropertyBool.h"
#include "Configuration/Properties/ConfigPropertyInteger.h"
#include "Configuration/Properties/ConfigPropertySection.h"
#include "EnhancedInputComponent.h"
#include "EnhancedInputSubsystems.h"
#include "InputMappingContext.h"
#include "Engine/GameInstance.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "Components/CapsuleComponent.h"
#include "Equipment/FGEquipment.h"
#include "Equipment/FGPortableMinerDispenser.h"
#include "FGCharacterPlayer.h"
#include "HAL/IConsoleManager.h"
#include "FGInventoryComponent.h"
#include "FGInventoryComponentEquipment.h"
#include "FGPlayerController.h"
#include "FGPortableMiner.h"
#include "InputAction.h"
#include "Patching/NativeHookManager.h"
#include "Resources/FGResourceDeposit.h"
#include "Resources/FGResourceDescriptor.h"
#include "Resources/FGResourceNode.h"
#include "TimerManager.h"

DEFINE_LOG_CATEGORY_STATIC(LogAutoLootPortableMiners, Log, All);

TWeakObjectPtr<UConfigManager> FAutoLootPortableMiners::ConfigManager;
TWeakObjectPtr<UWorld> FAutoLootPortableMiners::ScannedWorld;
const TCHAR* FAutoLootPortableMiners::PickUpActionPath = TEXT("/AutoLootPortableMiners/Input/IA_ALPM_PickUpMiners.IA_ALPM_PickUpMiners");
const TCHAR* FAutoLootPortableMiners::PortableMinerItemPath = TEXT("/Game/FactoryGame/Resource/Equipment/PortableMiner/BP_ItemDescriptorPortableMiner.BP_ItemDescriptorPortableMiner_C");
const TCHAR* FAutoLootPortableMiners::DeployActionPath = TEXT("/AutoLootPortableMiners/Input/IA_ALPM_DeployMiners.IA_ALPM_DeployMiners");

// ---------------------------------------------------------------------------
// Hooks
// ---------------------------------------------------------------------------

void FAutoLootPortableMiners::RegisterHooks()
{
	// Register the mod config as soon as the game instance exists, so it is
	// listed in the main menu's Mods -> Mod Configuration before any save loads.
	FWorldDelegates::OnStartGameInstance.AddStatic(&FAutoLootPortableMiners::RegisterConfig);
	FWorldDelegates::OnWorldCleanup.AddStatic(&FAutoLootPortableMiners::OnWorldCleanup);

#if !WITH_EDITOR
	// Hotkeys. The keys come from the mod's input mapping context (a child of the game's
	// MC_PlayerActions), which the game binds and lists in Options -> Keybindings on its own.
	AFGCharacterPlayer::OnPlayerInputInitialized.AddStatic(&FAutoLootPortableMiners::BindHotkeys);

	// Write config changes right away. SML otherwise saves on a timer that doesn't run while the
	// game is paused, and its flush at shutdown crashes, so "change a value in the pause menu,
	// then Exit to Desktop" would crash the game.
	SUBSCRIBE_METHOD_AFTER(UConfigManager::MarkConfigurationDirty,
		[](UConfigManager* Self, const FConfigId& Id)
		{
			if (Id == UAutoLootPortableMinersConfig::GetId())
			{
				Self->FlushPendingSaves();
				// The scan timer is paused with the game, so refresh the status line here too.
				if (ScannedWorld.IsValid())
				{
					UpdateStatus(EMenuMode::InSave);
				}
			}
		});

	// On the first player spawn in a world: start scanning.
	SUBSCRIBE_METHOD_VIRTUAL_AFTER(AFGCharacterPlayer::BeginPlay, GetMutableDefault<AFGCharacterPlayer>(),
		[](AFGCharacterPlayer* Self)
		{
			UWorld* World = Self->GetWorld();
			if (!World)
			{
				return;
			}
			if (!ConfigManager.IsValid())
			{
				RegisterConfig(Self->GetGameInstance()); // fallback if OnStartGameInstance fired before we loaded
			}
			if (World->GetNetMode() == NM_Client)
			{
				UpdateStatus(EMenuMode::Client);
				return;
			}
			if (ScannedWorld.Get() != World)
			{
				ScannedWorld = World;
				// World timers stop while single player is paused, so nothing is collected behind a menu.
				FTimerHandle Handle;
				World->GetTimerManager().SetTimer(Handle,
					FTimerDelegate::CreateWeakLambda(World, [World]() { Scan(World); }),
					ScanInterval, true);
				UpdateStatus(EMenuMode::InSave);
			}
		});
#endif
}

void FAutoLootPortableMiners::OnWorldCleanup(UWorld* World, bool bSessionEnded, bool bCleanupResources)
{
	if (!World || !World->IsGameWorld())
	{
		return;
	}
	if (ScannedWorld.Get() == World)
	{
		ScannedWorld.Reset();
	}
	UpdateStatus(EMenuMode::MainMenu);
}

// ---------------------------------------------------------------------------
// Scanning
// ---------------------------------------------------------------------------

void FAutoLootPortableMiners::Scan(UWorld* World)
{
	if (!World || World->GetNetMode() == NM_Client)
	{
		return;
	}
	UpdateStatus(EMenuMode::InSave);

	if (!GetConfigBool(UAutoLootPortableMinersConfig::EnabledKey, true))
	{
		return;
	}
	const double RangeSquared = FMath::Square(100.0 * GetRangeMeters());

	// Players who are in the game right now. The bodies of offline players stay in the world
	// and are skipped; a player driving a vehicle has no controller on the body but counts.
	TArray<AFGCharacterPlayer*, TInlineAllocator<8>> Players;
	for (TActorIterator<AFGCharacterPlayer> It(World); It; ++It)
	{
		AFGCharacterPlayer* Player = *It;
		if (IsValid(Player) && Player->HasAuthority() && Player->IsAliveAndWell() && Player->GetInventory()
			&& (Player->GetController() || Player->IsDrivingVehicle()))
		{
			Players.Add(Player);
		}
	}
	if (Players.Num() == 0)
	{
		return;
	}

	for (TActorIterator<AFGPortableMiner> It(World); It; ++It)
	{
		AFGPortableMiner* Miner = *It;
		if (!IsValid(Miner) || !IsFull(Miner->GetOutputInventory()))
		{
			continue;
		}
		const FVector Location = Miner->GetActorLocation();
		for (AFGCharacterPlayer* Player : Players)
		{
			if (FVector::DistSquared(Location, Player->GetActorLocation()) <= RangeSquared && Collect(Miner, Player))
			{
				break; // otherwise (no room) the next player in range gets a turn
			}
		}
	}
}

bool FAutoLootPortableMiners::IsFull(const UFGInventoryComponent* Inventory)
{
	if (!Inventory || Inventory->GetSizeLinear() <= 0)
	{
		return false;
	}
	// Full = no slot can take another item. Capacity comes from the game (slot count of the
	// miner, stack size of the ore), nothing is assumed here.
	for (int32 Index = 0; Index < Inventory->GetSizeLinear(); ++Index)
	{
		FInventoryStack Stack;
		if (!Inventory->GetStackFromIndex(Index, Stack) || !Stack.HasItems()
			|| Stack.NumItems < Inventory->GetSlotSize(Index, Stack.Item.GetItemClass()))
		{
			return false;
		}
	}
	return true;
}

bool FAutoLootPortableMiners::Collect(AFGPortableMiner* Miner, AFGCharacterPlayer* Player)
{
	UFGInventoryComponent* From = Miner->GetOutputInventory();
	UFGInventoryComponent* To = Player->GetInventory();
	if (!From || !To)
	{
		return false;
	}
	TArray<FInventoryStack> Stacks;
	From->GetInventoryStacks(Stacks);
	if (Stacks.Num() == 0 || !To->HasEnoughSpaceForStacks(Stacks))
	{
		return false; // all or nothing: the miner stays full until there is room
	}
	To->AddStacks(Stacks);
	From->Empty();
	UE_LOG(LogAutoLootPortableMiners, Verbose, TEXT("Collected %d stack(s) from %s"), Stacks.Num(), *Miner->GetName());
	return true;
}

// ---------------------------------------------------------------------------
// Hotkeys
// ---------------------------------------------------------------------------

namespace
{
	/** Console versions of the hotkeys, for automated tests: ALPM.PickUp and ALPM.Deploy. */
	AFGCharacterPlayer* GetLocalPlayer(UWorld* World)
	{
		APlayerController* Controller = World ? World->GetFirstPlayerController() : nullptr;
		return Controller ? Cast<AFGCharacterPlayer>(Controller->GetPawn()) : nullptr;
	}
}

FAutoConsoleCommandWithWorld FAutoLootPortableMiners::PickUpCommand(TEXT("ALPM.PickUp"),
	TEXT("Auto-Loot Portable Miners: same as the pick-up hotkey"),
	FConsoleCommandWithWorldDelegate::CreateLambda([](UWorld* World)
	{
		if (AFGCharacterPlayer* Player = GetLocalPlayer(World))
		{
			PickUpMiners(Player);
		}
	}));

FAutoConsoleCommandWithWorld FAutoLootPortableMiners::DeployCommand(TEXT("ALPM.Deploy"),
	TEXT("Auto-Loot Portable Miners: same as the deploy hotkey"),
	FConsoleCommandWithWorldDelegate::CreateLambda([](UWorld* World)
	{
		if (AFGCharacterPlayer* Player = GetLocalPlayer(World))
		{
			DeployMiners(Player);
		}
	}));

FAutoConsoleCommandWithWorld FAutoLootPortableMiners::KeysCommand(TEXT("ALPM.Keys"),
	TEXT("Auto-Loot Portable Miners: logs whether the hotkey mapping context is active and which keys are mapped"),
	FConsoleCommandWithWorldDelegate::CreateLambda([](UWorld* World)
	{
		if (AFGCharacterPlayer* Player = GetLocalPlayer(World))
		{
			LogHotkeyState(Player, TEXT("ALPM.Keys"));
		}
	}));

void FAutoLootPortableMiners::LogHotkeyState(AFGCharacterPlayer* Player, const TCHAR* When)
{
	APlayerController* PC = Player ? Cast<APlayerController>(Player->GetController()) : nullptr;
	ULocalPlayer* LP = PC ? PC->GetLocalPlayer() : nullptr;
	UEnhancedInputLocalPlayerSubsystem* Sub = LP ? LP->GetSubsystem<UEnhancedInputLocalPlayerSubsystem>() : nullptr;
	if (!Sub)
	{
		UE_LOG(LogAutoLootPortableMiners, Warning, TEXT("Hotkey state (%s): no Enhanced Input subsystem for the local player"), When);
		return;
	}
	const UInputMappingContext* Own = LoadObject<UInputMappingContext>(nullptr, TEXT("/AutoLootPortableMiners/Input/MC_ALPM.MC_ALPM"));
	const UInputMappingContext* Parent = LoadObject<UInputMappingContext>(nullptr, TEXT("/Game/FactoryGame/Inputs/Player/MC_PlayerActions.MC_PlayerActions"));
	int32 Prio = -1;
	const bool bOwn = Own && Sub->HasMappingContext(Own, Prio);
	int32 PPrio = -1;
	const bool bParent = Parent && Sub->HasMappingContext(Parent, PPrio);
	UE_LOG(LogAutoLootPortableMiners, Log, TEXT("Hotkey state (%s): MC_ALPM loaded=%d active=%d prio=%d; MC_PlayerActions loaded=%d active=%d prio=%d"),
		When, Own != nullptr, bOwn, Prio, Parent != nullptr, bParent, PPrio);
	if (Own)
	{
		for (const FEnhancedActionKeyMapping& M : Own->GetMappings())
		{
			UE_LOG(LogAutoLootPortableMiners, Log, TEXT("Hotkey state (%s): MC_ALPM default %s -> %s"), When,
				M.Action ? *M.Action->GetName() : TEXT("null"), *M.Key.ToString());
		}
	}
	for (const TCHAR* Path : {PickUpActionPath, DeployActionPath})
	{
		const UInputAction* Action = LoadObject<UInputAction>(nullptr, Path);
		if (!Action)
		{
			continue;
		}
		TArray<FString> Names;
		for (const FKey& K : Sub->QueryKeysMappedToAction(Action))
		{
			Names.Add(FString::Printf(TEXT("%s (valid=%d)"), *K.ToString(), K.IsValid()));
		}
		UE_LOG(LogAutoLootPortableMiners, Log, TEXT("Hotkey state (%s): %s keys=[%s]"), When, *Action->GetName(), *FString::Join(Names, TEXT(", ")));
	}
}

FAutoConsoleCommandWithWorldAndArgs FAutoLootPortableMiners::TestDeployCommand(TEXT("ALPM.TestDeploy"),
	TEXT("Auto-Loot Portable Miners test: ALPM.TestDeploy [N in hand, default 20] [M in inventory]. Teleports next to the nearest empty non-radioactive node, runs Deploy at +2 s and +4 s, logs the count at +6 s"),
	FConsoleCommandWithWorldAndArgsDelegate::CreateLambda([](const TArray<FString>& Args, UWorld* World)
	{
		AFGCharacterPlayer* Player = GetLocalPlayer(World);
		if (!Player || !Player->HasAuthority())
		{
			UE_LOG(LogAutoLootPortableMiners, Error, TEXT("TestDeploy: needs a local player in single player"));
			return;
		}
		const int32 Count = Args.Num() > 0 ? FMath::Max(1, FCString::Atoi(*Args[0])) : 20;
		const FVector From = Player->GetActorLocation();

		AFGResourceNode* Best = nullptr;
		double BestDist = TNumericLimits<double>::Max();
		for (TActorIterator<AFGResourceNode> It(World); It; ++It)
		{
			if (!CanTakeMiners(*It) || UFGItemDescriptor::GetRadioactiveDecay(It->GetResourceClass()) > 0.f)
			{
				continue;
			}
			TArray<FVector> OnNode;
			GetMinersOnNode(World, *It, OnNode);
			const double Dist = FVector::DistSquared(It->GetActorLocation(), From);
			if (OnNode.Num() == 0 && Dist < BestDist)
			{
				Best = *It;
				BestDist = Dist;
			}
		}
		if (!Best)
		{
			UE_LOG(LogAutoLootPortableMiners, Error, TEXT("TestDeploy: no suitable node found"));
			return;
		}
		const FVector Target = Best->GetActorLocation() + FVector(600.0, 0.0, 200.0);
		const bool bTeleported = Player->TeleportTo(Target, Player->GetActorRotation());
		UE_LOG(LogAutoLootPortableMiners, Log, TEXT("TestDeploy: node %s (%s) at %s, %.0f m away; teleport %s"),
			*Best->GetName(), Best->GetResourceClass() ? *Best->GetResourceClass()->GetName() : TEXT("?"),
			*Best->GetActorLocation().ToCompactString(), FMath::Sqrt(BestDist) / 100.0, bTeleported ? TEXT("ok") : TEXT("FAILED"));

		UClass* MinerItem = LoadClass<UFGItemDescriptor>(nullptr, PortableMinerItemPath);
		UFGInventoryComponentEquipment* Hand = Player->GetEquipmentSlot(EEquipmentSlot::ES_ARMS);
		if (!MinerItem || !Hand)
		{
			UE_LOG(LogAutoLootPortableMiners, Error, TEXT("TestDeploy: miner item (%d) or hand slot (%d) missing"), MinerItem ? 1 : 0, Hand ? 1 : 0);
			return;
		}
		int32 Index = INDEX_NONE;
		for (int32 i = 0; i < Hand->GetSizeLinear(); ++i)
		{
			FInventoryStack Stack;
			if (!Hand->GetStackFromIndex(i, Stack) || !Stack.HasItems() || Stack.Item.GetItemClass() == MinerItem)
			{
				Index = i;
				break;
			}
		}
		if (Index == INDEX_NONE)
		{
			UE_LOG(LogAutoLootPortableMiners, Error, TEXT("TestDeploy: no free hand slot (%d slots)"), Hand->GetSizeLinear());
			return;
		}
		const int32 Added = Hand->AddStackToIndex(Index, FInventoryStack(Count, MinerItem), true);
		if (UFunction* SetIndex = Hand->FindFunction(TEXT("SetActiveEquipmentIndex")))
		{
			Hand->ProcessEvent(SetIndex, &Index);
		}
		UE_LOG(LogAutoLootPortableMiners, Log, TEXT("TestDeploy: added %d miner(s) to hand slot %d, hand now holds %d"), Added, Index, Hand->GetNumItems(MinerItem));
		if (Args.Num() > 1 && Player->GetInventory())
		{
			const int32 Extra = Player->GetInventory()->AddStack(FInventoryStack(FMath::Max(0, FCString::Atoi(*Args[1])), MinerItem), true);
			UE_LOG(LogAutoLootPortableMiners, Log, TEXT("TestDeploy: added %d miner(s) to the inventory, inventory now holds %d"),
				Extra, Player->GetInventory()->GetNumItems(MinerItem));
		}

		TWeakObjectPtr<AFGCharacterPlayer> WeakPlayer = Player;
		TWeakObjectPtr<AFGResourceNode> WeakNode = Best;
		for (const float Delay : {2.f, 4.f})
		{
			FTimerHandle Handle;
			World->GetTimerManager().SetTimer(Handle, FTimerDelegate::CreateWeakLambda(World, [WeakPlayer]()
			{
				if (AFGCharacterPlayer* P = WeakPlayer.Get())
				{
					UE_LOG(LogAutoLootPortableMiners, Log, TEXT("TestDeploy: running Deploy"));
					DeployMiners(P);
				}
			}), Delay, false);
		}
		FTimerHandle Final;
		World->GetTimerManager().SetTimer(Final, FTimerDelegate::CreateWeakLambda(World, [WeakNode, World]()
		{
			TArray<FVector> OnNode;
			if (WeakNode.IsValid())
			{
				GetMinersOnNode(World, WeakNode.Get(), OnNode);
			}
			UE_LOG(LogAutoLootPortableMiners, Log, TEXT("TestDeploy: RESULT %d miner(s) on the test node"), OnNode.Num());
		}), 6.f, false);
	}));

void FAutoLootPortableMiners::BindHotkeys(AFGCharacterPlayer* Player, UInputComponent* InputComponent)
{
	UEnhancedInputComponent* Input = Cast<UEnhancedInputComponent>(InputComponent);
	if (!Player || !Input)
	{
		return;
	}
	// SetupPlayerInputComponent can run more than once for the same component; bind only once.
	static TSet<TWeakObjectPtr<UEnhancedInputComponent>> BoundComponents;
	for (auto It = BoundComponents.CreateIterator(); It; ++It)
	{
		if (!It->IsValid())
		{
			It.RemoveCurrent();
		}
	}
	if (BoundComponents.Contains(Input))
	{
		return;
	}

	const UInputAction* PickUp = LoadObject<UInputAction>(nullptr, PickUpActionPath);
	const UInputAction* Deploy = LoadObject<UInputAction>(nullptr, DeployActionPath);
	if (!PickUp || !Deploy)
	{
		UE_LOG(LogAutoLootPortableMiners, Error, TEXT("Hotkey input actions not found; the hotkeys won't work"));
		return;
	}
	BoundComponents.Add(Input);

	const TWeakObjectPtr<AFGCharacterPlayer> WeakPlayer = Player;
	Input->BindActionValueLambda(PickUp, ETriggerEvent::Started, [WeakPlayer](const FInputActionValue&)
	{
		if (AFGCharacterPlayer* P = WeakPlayer.Get())
		{
			PickUpMiners(P);
		}
	});
	Input->BindActionValueLambda(Deploy, ETriggerEvent::Started, [WeakPlayer](const FInputActionValue&)
	{
		if (AFGCharacterPlayer* P = WeakPlayer.Get())
		{
			DeployMiners(P);
		}
	});
	UE_LOG(LogAutoLootPortableMiners, Log, TEXT("Hotkeys bound for %s"), *Player->GetName());

	// Diagnostic: once the game has applied its mapping contexts, log what reaches the hotkey actions.
	if (UWorld* World = Player->GetWorld())
	{
		FTimerHandle Handle;
		World->GetTimerManager().SetTimer(Handle, FTimerDelegate::CreateWeakLambda(Player, [WeakPlayer]()
		{
			if (AFGCharacterPlayer* P = WeakPlayer.Get())
			{
				LogHotkeyState(P, TEXT("5 s after load"));
			}
		}), 5.f, false);
	}
}

void FAutoLootPortableMiners::PickUpMiners(AFGCharacterPlayer* Player)
{
	UWorld* World = Player->GetWorld();
	UFGInventoryComponent* Inventory = Player->GetInventory();
	AFGPlayerController* Controller = Cast<AFGPlayerController>(Player->GetController());
	if (!World || !Inventory || !Controller)
	{
		return;
	}
	if (!Player->HasAuthority())
	{
		// The game's pick-up runs on the server. Multiplayer clients aren't supported yet.
		UE_LOG(LogAutoLootPortableMiners, Warning, TEXT("Pick-up hotkey only works in single player or for the host"));
		return;
	}
	UFunction* Dismantle = Controller->FindFunction(TEXT("OnDismantlePortableMiner"));
	FProperty* MinerParam = Dismantle ? Dismantle->FindPropertyByName(TEXT("PortableMiner")) : nullptr;
	if (!MinerParam)
	{
		UE_LOG(LogAutoLootPortableMiners, Error, TEXT("Pick-up hotkey: the game's pick-up function wasn't found"));
		return;
	}
	uint8* DismantleParams = static_cast<uint8*>(FMemory_Alloca(Dismantle->ParmsSize));
	const double RangeSquared = FMath::Square(100.0 * GetHotkeyRangeMeters());
	const FVector From = Player->GetActorLocation();

	TArray<AFGPortableMiner*> Miners;
	for (TActorIterator<AFGPortableMiner> It(World); It; ++It)
	{
		if (IsValid(*It) && !It->IsActorBeingDestroyed() && FVector::DistSquared(It->GetActorLocation(), From) <= RangeSquared)
		{
			Miners.Add(*It);
		}
	}

	int32 PickedUp = 0, NoRoom = 0, Failed = 0;
	for (AFGPortableMiner* Miner : Miners)
	{
		// Room for the miner and everything in it. Counts the ore twice if the game's returns
		// already include it, which only makes the check stricter.
		TArray<FInventoryStack> Stacks = Miner->GetDismantleInventoryReturns();
		if (UFGInventoryComponent* Output = Miner->GetOutputInventory())
		{
			TArray<FInventoryStack> Ore;
			Output->GetInventoryStacks(Ore);
			Stacks.Append(Ore);
		}
		if (!Inventory->HasEnoughSpaceForStacks(Stacks))
		{
			++NoRoom;
			continue;
		}
		// The game's own pick-up. It's a protected Blueprint event, so call it by reflection.
		FMemory::Memzero(DismantleParams, Dismantle->ParmsSize);
		*MinerParam->ContainerPtrToValuePtr<AFGPortableMiner*>(DismantleParams) = Miner;
		Controller->ProcessEvent(Dismantle, DismantleParams);
		if (!IsValid(Miner) || Miner->IsActorBeingDestroyed())
		{
			++PickedUp;
		}
		else
		{
			++Failed;
		}
	}
	UE_LOG(LogAutoLootPortableMiners, Log, TEXT("Pick-up hotkey: %d in range, %d picked up, %d no room, %d failed"),
		Miners.Num(), PickedUp, NoRoom, Failed);
}

void FAutoLootPortableMiners::GetMinersOnNode(UWorld* World, const AFGResourceNode* Node, TArray<FVector>& OutLocations)
{
	OutLocations.Reset();
	for (TActorIterator<AFGPortableMiner> It(World); It; ++It)
	{
		if (IsValid(*It) && !It->IsActorBeingDestroyed() && It->mExtractResourceNode.Get() == Node)
		{
			OutLocations.Add(It->GetActorLocation());
		}
	}
}

bool FAutoLootPortableMiners::CanTakeMiners(const AFGResourceNode* Node)
{
	// A plain node (not a deposit rock), solid ore, not under a miner building. The game lets
	// many Portable Miners share one node, so miners already on it don't count.
	return IsValid(Node)
		&& !Node->IsA<AFGResourceDeposit>()
		&& !Node->IsOccupied()
		&& Node->GetResourceForm() == EResourceForm::RF_SOLID
		&& Node->HasAnyResources();
}

void FAutoLootPortableMiners::GetDeploySpots(const AFGResourceNode* Node, TArray<FVector>& OutSpots)
{
	// Hex grid around the node's center, center first, then ring by ring outwards. Each spot's
	// height comes from a trace down onto the ground there. (Not GetPlacementLocation: it
	// returns the node's center for every point, confirmed in a test on 2026-12-03.)
	OutSpots.Reset();
	UWorld* World = Node->GetWorld();
	const FVector Center = Node->GetActorLocation();
	const double Row = DeploySpacing * 0.8660254; // sqrt(3)/2
	const int32 Steps = FMath::CeilToInt(DeployMaxRadius / DeploySpacing) + 1;
	FCollisionQueryParams Query(SCENE_QUERY_STAT(ALPMDeploySpot), false);
	for (int32 Y = -Steps; Y <= Steps; ++Y)
	{
		for (int32 X = -Steps; X <= Steps; ++X)
		{
			const FVector Offset((X + (Y & 1) * 0.5) * DeploySpacing, Y * Row, 0.0);
			if (Offset.Size2D() > DeployMaxRadius)
			{
				continue;
			}
			FVector Spot = Center + Offset;
			FHitResult Hit;
			if (World && World->LineTraceSingleByChannel(Hit, Spot + FVector(0, 0, 300.0), Spot - FVector(0, 0, 300.0), ECC_Visibility, Query))
			{
				Spot = Hit.ImpactPoint;
			}
			OutSpots.Add(Spot);
		}
	}
	OutSpots.Sort([&Center](const FVector& A, const FVector& B)
	{
		return FVector::DistSquared2D(A, Center) < FVector::DistSquared2D(B, Center);
	});
	if (OutSpots.Num() > 1)
	{
		UE_LOG(LogAutoLootPortableMiners, Verbose, TEXT("Deploy: spot 2 at %s; the game's GetPlacementLocation would give %s"),
			*OutSpots[1].ToCompactString(), *Node->GetPlacementLocation(OutSpots[1]).ToCompactString());
	}
}

int32 FAutoLootPortableMiners::RefillHand(AFGCharacterPlayer* Player)
{
	UClass* MinerItem = LoadClass<UFGItemDescriptor>(nullptr, PortableMinerItemPath);
	UFGInventoryComponent* Inventory = Player->GetInventory();
	UFGInventoryComponentEquipment* Hand = Player->GetEquipmentSlot(EEquipmentSlot::ES_ARMS);
	if (!MinerItem || !Inventory || !Hand || !Player->HasAuthority())
	{
		return 0;
	}
	const int32 Have = Inventory->GetNumItems(MinerItem);
	if (Have <= 0)
	{
		return 0;
	}
	// A hand slot that already holds miners, else an empty one.
	int32 Index = INDEX_NONE;
	for (int32 i = 0; i < Hand->GetSizeLinear() && Index == INDEX_NONE; ++i)
	{
		FInventoryStack Stack;
		if (Hand->GetStackFromIndex(i, Stack) && Stack.HasItems() && Stack.Item.GetItemClass() == MinerItem)
		{
			Index = i;
		}
	}
	for (int32 i = 0; i < Hand->GetSizeLinear() && Index == INDEX_NONE; ++i)
	{
		FInventoryStack Stack;
		if (!Hand->GetStackFromIndex(i, Stack) || !Stack.HasItems())
		{
			Index = i;
		}
	}
	if (Index == INDEX_NONE)
	{
		UE_LOG(LogAutoLootPortableMiners, Log, TEXT("Deploy hotkey: no free hand slot for Portable Miners"));
		return 0;
	}
	FInventoryStack Current;
	const int32 InHand = (Hand->GetStackFromIndex(Index, Current) && Current.HasItems()) ? Current.NumItems : 0;
	const int32 Move = FMath::Min(Have, Hand->GetSlotSize(Index, MinerItem) - InHand);
	if (Move <= 0)
	{
		return 0;
	}
	// Moved, never created: take from the inventory first, give back whatever the hand refuses.
	Inventory->Remove(MinerItem, Move);
	const int32 Added = Hand->AddStackToIndex(Index, FInventoryStack(Move, MinerItem), true);
	if (Added < Move)
	{
		Inventory->AddStack(FInventoryStack(Move - Added, MinerItem), true);
	}
	if (UFunction* SetIndex = Hand->FindFunction(TEXT("SetActiveEquipmentIndex")))
	{
		Hand->ProcessEvent(SetIndex, &Index);
	}
	UE_LOG(LogAutoLootPortableMiners, Log, TEXT("Deploy hotkey: moved %d Portable Miner(s) from the inventory to hand slot %d"), Added, Index);
	return Added;
}

void FAutoLootPortableMiners::DeployAgainSoon(AFGCharacterPlayer* Player)
{
	// Equipping the refilled stack takes a moment before the dispenser exists.
	TWeakObjectPtr<AFGCharacterPlayer> WeakPlayer = Player;
	FTimerHandle Handle;
	Player->GetWorld()->GetTimerManager().SetTimer(Handle, FTimerDelegate::CreateWeakLambda(Player, [WeakPlayer]()
	{
		if (AFGCharacterPlayer* P = WeakPlayer.Get())
		{
			DeployMiners(P);
		}
	}), 0.5f, false);
}

void FAutoLootPortableMiners::DeployMiners(AFGCharacterPlayer* Player)
{
	UWorld* World = Player->GetWorld();
	AFGPortableMinerDispenser* Dispenser = Cast<AFGPortableMinerDispenser>(Player->GetEquipmentInSlot(EEquipmentSlot::ES_ARMS));
	if (!World)
	{
		return;
	}
	if (!Dispenser)
	{
		// Say exactly what the game reports in the hand, so a "nothing in hand" with a stack
		// visibly in hand can be explained.
		{
			UFGInventoryComponentEquipment* Hand = Player->GetEquipmentSlot(EEquipmentSlot::ES_ARMS);
			AFGEquipment* Equipped = Player->GetEquipmentInSlot(EEquipmentSlot::ES_ARMS);
			const TSubclassOf<UFGItemDescriptor> ActiveItem = Player->GetActiveEquipmentItem(EEquipmentSlot::ES_ARMS).GetItemClass();
			FString Slots;
			for (int32 i = 0; Hand && i < Hand->GetSizeLinear(); ++i)
			{
				FInventoryStack Stack;
				if (Hand->GetStackFromIndex(i, Stack) && Stack.HasItems())
				{
					Slots += FString::Printf(TEXT(" [%d] %d x %s;"), i, Stack.NumItems, *Stack.Item.GetItemClass()->GetName());
				}
			}
			FString Active;
			for (AFGEquipment* E : Player->GetActiveEquipments())
			{
				Active += E ? E->GetClass()->GetName() + TEXT(" ") : TEXT("null ");
			}
			UE_LOG(LogAutoLootPortableMiners, Log, TEXT("Deploy hotkey: arms equipment=%s, active item=%s, active index=%d, hand slots:%s active equipments: %s"),
				Equipped ? *Equipped->GetClass()->GetName() : TEXT("none"), ActiveItem ? *ActiveItem->GetName() : TEXT("none"),
				Hand ? Hand->GetActiveIndex() : -1, Slots.IsEmpty() ? TEXT(" none") : *Slots, *Active);
		}
		// Nothing in hand: take Portable Miners from the inventory, then deploy them.
		if (RefillHand(Player) > 0)
		{
			DeployAgainSoon(Player);
		}
		else
		{
			UE_LOG(LogAutoLootPortableMiners, Log, TEXT("Deploy hotkey: no Portable Miners in hand or inventory"));
		}
		return;
	}
	if (!Player->HasAuthority())
	{
		// Needs to see each result to pack a node. Multiplayer clients aren't supported yet.
		UE_LOG(LogAutoLootPortableMiners, Warning, TEXT("Deploy hotkey only works in single player or for the host"));
		return;
	}
	// The game's own placement call (what a click does), so each miner is set up and paid for
	// the same way. It's a server RPC: on the host it runs right away.
	UFunction* Spawn = Dispenser->FindFunction(TEXT("Server_SpawnPortableMiner"));
	FProperty* LocationParam = Spawn ? Spawn->FindPropertyByName(TEXT("location")) : nullptr;
	FProperty* NodeParam = Spawn ? Spawn->FindPropertyByName(TEXT("resourceNode")) : nullptr;
	if (!LocationParam || !NodeParam)
	{
		UE_LOG(LogAutoLootPortableMiners, Error, TEXT("Deploy hotkey: the game's placement function wasn't found"));
		return;
	}
	const double RangeSquared = FMath::Square(100.0 * GetHotkeyRangeMeters());
	const FVector From = Player->GetActorLocation();
	// Never place a miner where the player stands: it traps them. Keep spots clear of the
	// player's capsule plus a margin for the miner's own footprint.
	float CapsuleRadius = 34.f, CapsuleHalfHeight = 88.f;
	if (const UCapsuleComponent* Capsule = Player->GetCapsuleComponent())
	{
		Capsule->GetScaledCapsuleSize(CapsuleRadius, CapsuleHalfHeight);
	}
	const double PlayerClearance = CapsuleRadius + PlayerClearanceMargin;
	const double PlayerClearanceHeight = CapsuleHalfHeight + PlayerClearanceMargin;
	int32 SkippedAtPlayer = 0;

	TArray<AFGResourceNode*> Nodes;
	for (TActorIterator<AFGResourceNode> It(World); It; ++It)
	{
		if (FVector::DistSquared(It->GetActorLocation(), From) <= RangeSquared && CanTakeMiners(*It))
		{
			Nodes.Add(*It);
		}
	}
	Nodes.Sort([&From](const AFGResourceNode& A, const AFGResourceNode& B)
	{
		return FVector::DistSquared(A.GetActorLocation(), From) < FVector::DistSquared(B.GetActorLocation(), From);
	});

	uint8* Params = static_cast<uint8*>(FMemory_Alloca(Spawn->ParmsSize));
	TArray<FVector> Spots;
	TArray<FVector> Existing;
	int32 Placed = 0, Refused = 0, NodesUsed = 0;
	bool bOutOfMiners = false;
	// Fill the closest node completely, then the next one, until the hand runs out.
	for (AFGResourceNode* Node : Nodes)
	{
		GetDeploySpots(Node, Spots);
		GetMinersOnNode(World, Node, Existing);
		UE_LOG(LogAutoLootPortableMiners, Verbose, TEXT("Deploy: node %s at %s, %.1f m from player, %d miner(s) on it, %d spot(s), canPlacePortable=%d"),
			*Node->GetName(), *Node->GetActorLocation().ToCompactString(), FVector::Dist(Node->GetActorLocation(), From) / 100.0,
			Existing.Num(), Spots.Num(), Node->mCanPlacePortableMiner ? 1 : 0);
		int32 PlacedHere = 0;
		// Spots go ring by ring outwards. The game refuses spots off the node, so the node's
		// edge is found by the game itself: stop after two rings in a row where every spot
		// tried was refused (only past DeployMinRadius, where the node may already end).
		int32 Ring = -1, RingTried = 0, RingPlaced = 0, EmptyRings = 0;
		for (const FVector& Spot : Spots)
		{
			const double FromCenter = FVector::Dist2D(Spot, Node->GetActorLocation());
			const int32 SpotRing = FMath::FloorToInt(FromCenter / DeploySpacing);
			if (SpotRing != Ring)
			{
				if (RingTried > 0 && RingPlaced == 0 && Ring * DeploySpacing >= DeployMinRadius)
				{
					++EmptyRings;
				}
				else if (RingTried > 0)
				{
					EmptyRings = 0;
				}
				if (EmptyRings >= 2)
				{
					UE_LOG(LogAutoLootPortableMiners, Verbose, TEXT("Deploy: edge of %s reached at %.1f m"), *Node->GetName(), FromCenter / 100.0);
					break;
				}
				Ring = SpotRing;
				RingTried = 0;
				RingPlaced = 0;
			}
			if (Existing.ContainsByPredicate([&Spot](const FVector& M) { return FVector::DistSquared2D(M, Spot) < FMath::Square(DeploySpacing * 0.5); }))
			{
				continue; // a miner already stands here
			}
			if (FVector::DistSquared2D(Spot, From) < FMath::Square(PlayerClearance) && FMath::Abs(Spot.Z - From.Z) < PlayerClearanceHeight)
			{
				++SkippedAtPlayer;
				UE_LOG(LogAutoLootPortableMiners, Verbose, TEXT("Deploy: spot %s skipped, too close to the player"), *Spot.ToCompactString());
				continue;
			}
			if (!IsValid(Dispenser) || Dispenser->IsActorBeingDestroyed() || Player->GetEquipmentInSlot(EEquipmentSlot::ES_ARMS) != Dispenser)
			{
				UE_LOG(LogAutoLootPortableMiners, Verbose, TEXT("Deploy: stop, dispenser gone or changed (valid=%d)"), IsValid(Dispenser) ? 1 : 0);
				bOutOfMiners = true;
				break;
			}
			UFGInventoryComponent* Hand = Player->GetEquipmentSlot(EEquipmentSlot::ES_ARMS);
			const TSubclassOf<UFGItemDescriptor> MinerItem = Player->GetActiveEquipmentItem(EEquipmentSlot::ES_ARMS).GetItemClass();
			const int32 Before = (Hand && MinerItem) ? Hand->GetNumItems(MinerItem) : 0;
			if (Before <= 0)
			{
				UE_LOG(LogAutoLootPortableMiners, Verbose, TEXT("Deploy: stop, hand count 0 (hand=%d item=%s)"),
					Hand ? 1 : 0, MinerItem ? *MinerItem->GetName() : TEXT("none"));
				bOutOfMiners = true;
				break;
			}

			const int32 CountBefore = Existing.Num();
			++RingTried;
			FMemory::Memzero(Params, Spawn->ParmsSize);
			*LocationParam->ContainerPtrToValuePtr<FVector>(Params) = Spot;
			*NodeParam->ContainerPtrToValuePtr<AFGResourceNode*>(Params) = Node;
			Dispenser->ProcessEvent(Spawn, Params);

			GetMinersOnNode(World, Node, Existing);
			const int32 After = (Hand && MinerItem) ? Hand->GetNumItems(MinerItem) : -1;
			UE_LOG(LogAutoLootPortableMiners, Verbose, TEXT("Deploy: spot %s (%.1f m from center, %.1f m from player) -> miners on node %d -> %d, hand %d -> %d"),
				*Spot.ToCompactString(), FVector::Dist2D(Spot, Node->GetActorLocation()) / 100.0, FVector::Dist(Spot, From) / 100.0,
				CountBefore, Existing.Num(), Before, After);
			if (Existing.Num() <= CountBefore)
			{
				++Refused;
				continue;
			}
			++RingPlaced;
			++Placed;
			++PlacedHere;
			// The game pays one miner from the hand slot. If this path didn't, pay it here, so
			// the hotkey never makes free miners.
			if (Hand && MinerItem && Hand->GetNumItems(MinerItem) >= Before)
			{
				Hand->Remove(MinerItem, 1);
				UE_LOG(LogAutoLootPortableMiners, Log, TEXT("Deploy hotkey: took the miner item from the hand slot"));
			}
		}
		if (PlacedHere > 0)
		{
			++NodesUsed;
		}
		if (bOutOfMiners)
		{
			break;
		}
	}
	// Recount a second later, in case the game spawns miners after a delay.
	if (Nodes.Num() > 0)
	{
		TWeakObjectPtr<AFGResourceNode> FirstNode = Nodes[0];
		TWeakObjectPtr<UWorld> WeakWorld = World;
		FTimerHandle Handle;
		World->GetTimerManager().SetTimer(Handle, FTimerDelegate::CreateWeakLambda(World, [FirstNode, WeakWorld]()
		{
			TArray<FVector> Later;
			if (FirstNode.IsValid() && WeakWorld.IsValid())
			{
				GetMinersOnNode(WeakWorld.Get(), FirstNode.Get(), Later);
				UE_LOG(LogAutoLootPortableMiners, Verbose, TEXT("Deploy: 1 s later, %d miner(s) on %s"), Later.Num(), *FirstNode->GetName());
			}
		}), 1.0f, false);
	}
	UE_LOG(LogAutoLootPortableMiners, Log, TEXT("Deploy hotkey: %d node(s) in range, %d miner(s) placed on %d node(s), %d spot(s) refused, %d skipped at the player%s"),
		Nodes.Num(), Placed, NodesUsed, Refused, SkippedAtPlayer, bOutOfMiners ? TEXT(", out of miners") : TEXT(""));
	// Hand ran out while there was still room: refill from the inventory and carry on. Stops by
	// itself once a round places nothing or the inventory has no miners left.
	if (bOutOfMiners && Placed > 0 && RefillHand(Player) > 0)
	{
		DeployAgainSoon(Player);
	}
}

// ---------------------------------------------------------------------------
// Mod config
// ---------------------------------------------------------------------------

void FAutoLootPortableMiners::RegisterConfig(UGameInstance* GameInstance)
{
	if (!GameInstance || ConfigManager.IsValid())
	{
		return;
	}
	UConfigManager* Manager = GameInstance->GetSubsystem<UConfigManager>();
	if (!Manager)
	{
		UE_LOG(LogAutoLootPortableMiners, Error, TEXT("SML config manager not found; using default settings"));
		return;
	}
	UAutoLootPortableMinersConfig::UseMenuWidgets();
	Manager->RegisterModConfiguration(UAutoLootPortableMinersConfig::StaticClass());
	ConfigManager = Manager;
	UpdateStatus(EMenuMode::MainMenu);
}

UConfigProperty* FAutoLootPortableMiners::GetConfigProperty(const FString& Key)
{
	UConfigManager* Manager = ConfigManager.Get();
	UConfigPropertySection* Root = Manager ? Manager->GetConfigurationRootSection(UAutoLootPortableMinersConfig::GetId()) : nullptr;
	const TObjectPtr<UConfigProperty>* Property = Root ? Root->SectionProperties.Find(Key) : nullptr;
	return Property ? Property->Get() : nullptr;
}

int32 FAutoLootPortableMiners::GetConfigInt(const FString& Key, int32 Fallback)
{
	const UConfigPropertyInteger* Property = Cast<UConfigPropertyInteger>(GetConfigProperty(Key));
	return Property ? Property->Value : Fallback;
}

bool FAutoLootPortableMiners::GetConfigBool(const FString& Key, bool bFallback)
{
	const UConfigPropertyBool* Property = Cast<UConfigPropertyBool>(GetConfigProperty(Key));
	return Property ? Property->Value : bFallback;
}

int32 FAutoLootPortableMiners::GetRangeMeters()
{
	return FMath::Clamp(GetConfigInt(UAutoLootPortableMinersConfig::RangeKey, UAutoLootPortableMinersConfig::DefaultRange),
		UAutoLootPortableMinersConfig::MinRange, UAutoLootPortableMinersConfig::MaxRange);
}

int32 FAutoLootPortableMiners::GetHotkeyRangeMeters()
{
	return FMath::Clamp(GetConfigInt(UAutoLootPortableMinersConfig::HotkeyRangeKey, UAutoLootPortableMinersConfig::DefaultHotkeyRange),
		UAutoLootPortableMinersConfig::MinRange, UAutoLootPortableMinersConfig::MaxRange);
}

void FAutoLootPortableMiners::SetStatusText(const FString& Text)
{
	// The label (UAutoLootPortableMinersLabel) redraws its DisplayName every frame.
	if (UConfigProperty* Status = GetConfigProperty(UAutoLootPortableMinersConfig::StatusKey))
	{
		Status->DisplayName = FText::FromString(Text);
	}
}

void FAutoLootPortableMiners::UpdateStatus(EMenuMode Mode)
{
	switch (Mode)
	{
	case EMenuMode::MainMenu:
		SetStatusText(TEXT("Load a save to see the status."));
		return;
	case EMenuMode::Client:
		SetStatusText(TEXT("Multiplayer is untested. The host's settings should be the ones that count."));
		return;
	case EMenuMode::InSave:
		break;
	}

	if (!GetConfigBool(UAutoLootPortableMinersConfig::EnabledKey, true))
	{
		SetStatusText(TEXT("Off."));
	}
	else
	{
		SetStatusText(FString::Printf(TEXT("Active. Full Portable Miners within %d m are emptied into your inventory."), GetRangeMeters()));
	}
}
