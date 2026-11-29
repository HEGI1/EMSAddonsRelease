//Easy Multi Save Addons - Copyright (C) 2026 by Michael Hegemann.
#include "EMSAutosaveMapTravel.h"

#include "EMSAddonsAuthority.h"
#include "EMSAddonsAutosave.h"
#include "EMSAutosaveSettings.h"
#include "EMSAutosaveSubsystem.h"
#include "EMSMisc.h"
#include "EMSObject.h"
#include "EMSPluginSettings.h"
#include "EMSTypes.h"

#include "Engine/Engine.h"
#include "Engine/GameInstance.h"
#include "Engine/World.h"
#include "Misc/PackageName.h"
#include "UObject/UObjectGlobals.h"

namespace
{
	const FName MapLeaveAutosaveReason(TEXT("MapLeave"));

	void LogSkip(const FString& MapName, const TCHAR* Reason)
	{
		UE_LOG(
			LogEMSAddonsAutosave,
			Log,
			TEXT("Autosave When Leaving Map skipped before travelling to %s: %s"),
			*MapName,
			Reason);
	}
}

FString EMSAutosaveMapTravel::ResolveLevelPackage(const FString& SavedLevel)
{
	const TMap<FString, FString>& Redirects = UEMSPluginSettings::Get()->LevelRedirects;
	if (const FString* Exact = Redirects.Find(SavedLevel); Exact && !Exact->IsEmpty())
	{
		return FPackageName::ObjectPathToPackageName(*Exact);
	}

	const FString SavedPackage = FPackageName::ObjectPathToPackageName(SavedLevel);
	const bool bShortName = FPackageName::IsShortPackageName(SavedPackage);
	FString Target;
	for (const TPair<FString, FString>& Redirect : Redirects)
	{
		if (Redirect.Value.IsEmpty())
		{
			continue;
		}
		const FString SourcePackage = FPackageName::ObjectPathToPackageName(Redirect.Key);
		const FString SourceName = bShortName ? FPackageName::GetShortName(SourcePackage) : SourcePackage;
		if (!SourceName.Equals(SavedPackage, ESearchCase::IgnoreCase))
		{
			continue;
		}
		const FString TargetPackage = FPackageName::ObjectPathToPackageName(Redirect.Value);
		if (!Target.IsEmpty() && !Target.Equals(TargetPackage, ESearchCase::IgnoreCase))
		{
			return FString();
		}
		Target = TargetPackage;
	}
	return Target.IsEmpty() ? SavedPackage : Target;
}

void EMSAutosaveMapTravel::NormalizeReverseLevelRedirects()
{
	UEMSPluginSettings* Settings = GetMutableDefault<UEMSPluginSettings>();
	for (const TPair<FString, FString>& Redirect : Settings->LevelRedirects)
	{
		const FString OldPackage = FPackageName::ObjectPathToPackageName(Redirect.Key);
		const FString NewPackage = FPackageName::ObjectPathToPackageName(Redirect.Value);
		if (OldPackage.IsEmpty() || NewPackage.IsEmpty()
			|| (OldPackage == Redirect.Key && NewPackage == Redirect.Value))
		{
			continue;
		}

		// EMS looks up the world by package and actors by short map name. Keep the
		// existing reverse choice when there is a package entry for this destination.
		FString& OldName = Settings->ReverseLevelRedirects.FindOrAdd(NewPackage, OldPackage);
		OldName = FPackageName::ObjectPathToPackageName(OldName);
		FString& OldShortName = Settings->ReverseShortLevelRedirects.FindOrAdd(
			FPackageName::GetShortName(NewPackage), FPackageName::GetShortName(OldName));
		OldShortName = FPackageName::ObjectPathToPackageName(OldShortName);
	}
}

void EMSAutosaveMapTravel::HandlePreLoadMap(const FWorldContext& WorldContext, const FString& MapName)
{
	UWorld* World = WorldContext.World();
	if (!World
		|| !World->IsGameWorld()
		|| World->bIsTearingDown
		|| !EMSAddons::HasPersistenceAuthority(World->GetNetMode()))
	{
		return;
	}

	UGameInstance* GameInstance = World->GetGameInstance();
	if (!GameInstance)
	{
		return;
	}

	UEMSAutosaveSubsystem* Autosave = GameInstance->GetSubsystem<UEMSAutosaveSubsystem>();
	const UEMSAutosaveSettings* Settings = GetDefault<UEMSAutosaveSettings>();
	if (!Autosave || !Settings || !Settings->bEnableAutosave || !Settings->bAutosaveWhenLeavingMap)
	{
		return;
	}

	// The map being left decides: leaving a menu map must never save the menu into the profile.
	if (Settings->IsMapExcluded(World))
	{
		LogSkip(MapName, TEXT("the map being left is one of the Excluded Maps."));
		return;
	}

	// The synchronous operation must use one coherent configuration even if a
	// user callback mutates project settings while OnAutosaveStarted is running.
	const int32 SaveDataFlags = Settings->SaveDataFlags;

	if (Autosave->IsCheckpointLoadInProgress())
	{
		LogSkip(MapName, TEXT("a checkpoint load is travelling to its restore map."));
		return;
	}

	// Load Save already made the selected save the current slot. Saving the
	// outgoing world now would overwrite it.
	if (Autosave->IsSaveLoadInProgress())
	{
		LogSkip(MapName, TEXT("a save load is travelling to its map."));
		return;
	}

	if (Autosave->IsAutosaveBlocked())
	{
		LogSkip(MapName, TEXT("an autosave blocker is active."));
		return;
	}

	UEMSObject* EMS = GameInstance->GetSubsystem<UEMSObject>();
	if (!EMS || FAsyncSaveHelpers::ShouldCancelSaveTask(EMS))
	{
		LogSkip(MapName, TEXT("the outgoing EMS world is no longer valid for saving."));
		return;
	}

	const FString CurrentSlot = EMS->GetCurrentSaveGameName();
	const FString CurrentUser = EMS->GetCurrentSaveUserName();
	if (CurrentSlot.IsEmpty())
	{
		LogSkip(MapName, TEXT("no current EMS save slot is set."));
		return;
	}

	if (!UEMSAutosaveSubsystem::HasValidSaveDataFlags(SaveDataFlags))
	{
		LogSkip(MapName, TEXT("no EMS save data groups are enabled."));
		return;
	}

	if (Autosave->IsAutosaveActive() || EMS->IsAsyncTaskActive(false))
	{
		LogSkip(MapName, TEXT("another EMS save or load is still active."));
		return;
	}

	if (Autosave->IsStreamingSaveBlocked(SaveDataFlags))
	{
		LogSkip(MapName, TEXT("level streaming is not ready for a complete save."));
		return;
	}

	// Switches the current slot to the next autosave slot; SaveSlot is where this save writes.
	FString SaveSlot;
	if (!Autosave->BeginSynchronousAutosave(MapLeaveAutosaveReason, CurrentSlot, SaveSlot))
	{
		LogSkip(MapName, TEXT("the autosave subsystem could not reserve the map-leave save."));
		return;
	}

	// OnAutosaveStarted is user code. It may request another autosave, change the
	// save slot, add a blocker, start a direct EMS operation, or initiate travel.
	// Revalidate every assumption that must still hold before writing anything.
	const bool bStillValid =
		IsValid(World)
		&& World->IsGameWorld()
		&& !World->bIsTearingDown
		&& World->GetGameInstance() == GameInstance
		&& EMSAddons::HasPersistenceAuthority(World->GetNetMode())
		&& IsValid(EMS)
		&& !FAsyncSaveHelpers::ShouldCancelSaveTask(EMS)
		&& Autosave->IsAutosaveActive()
		&& !Autosave->IsAutosaveBlocked()
		&& EMS->GetCurrentSaveUserName().Equals(CurrentUser, ESearchCase::IgnoreCase)
		&& EMS->GetCurrentSaveGameName().Equals(SaveSlot, ESearchCase::IgnoreCase)
		&& !EMS->IsAsyncTaskActive(false)
		&& !Autosave->IsStreamingSaveBlocked(SaveDataFlags);
	if (!bStillValid)
	{
		Autosave->AbortSynchronousAutosave();
		LogSkip(MapName, TEXT("an autosave start callback invalidated the outgoing save operation."));
		return;
	}

	// Mirror UEMSAsyncSaveGame's normal save path before the outgoing world is torn down.
	Autosave->MarkSynchronousAutosaveWriting();
	EMS->SaveSlotInfoObject(SaveSlot, true);
	EMS->PrepareLoadAndSaveActors(
		SaveDataFlags,
		EAsyncCheckType::CT_Save,
		EPrepareType::PT_Default);

	bool bSuccess = true;

	if (EMSFLAG::IsPlayer(SaveDataFlags))
	{
		bSuccess &= EMS->SavePlayerActors(EMS->GetPlayerController(), EMS->PlayerSaveFile());
	}

	if (EMSFLAG::IsLevel(SaveDataFlags))
	{
		// Streamed-out actor data lives in EMS's session streaming cache, which a failed
		// disk write leaves untouched, so nothing has to be handed back on failure.
		const FLevelSnapshot Snapshot = EMS->CaptureActorSnapshot(false);
		bSuccess &= EMS->SaveLevelActors(false, Snapshot);
	}

	const FName SavedLevelName = EMS->GetLevelName();
	// Completion keeps the synchronous reservation through both the addon event
	// and EMS OnActorsSaved broadcast, so neither callback surface can start a
	// fresh async addon save immediately before LoadMap tears this world down.
	bSuccess = Autosave->CompleteSynchronousAutosave(bSuccess, SaveDataFlags);

	if (bSuccess)
	{
		UE_LOG(
			LogEMSAddonsAutosave,
			Log,
			TEXT("Autosave When Leaving Map saved %s before travelling to %s."),
			*SavedLevelName.ToString(),
			*MapName);
	}
	else
	{
		UE_LOG(
			LogEMSAddonsAutosave,
			Warning,
			TEXT("Autosave When Leaving Map failed before travelling to %s."),
			*MapName);
	}
}
