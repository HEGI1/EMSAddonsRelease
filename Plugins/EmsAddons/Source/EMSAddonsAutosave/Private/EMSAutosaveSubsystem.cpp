//Easy Multi Save Addons - Copyright (C) 2026 by Michael Hegemann.
#include "EMSAutosaveSubsystem.h"

#include "EMSAddonsAuthority.h"
#include "EMSAddonsAutosave.h"
#include "EMSAsyncLoadGame.h"
#include "EMSAsyncSaveGame.h"
#include "EMSAutosaveMapTravel.h"
#include "EMSAutosaveSettings.h"
#include "EMSCheckpoint.h"
#include "EMSCheckpointSaveGame.h"
#include "EMSCheckpointUtils.h"
#include "EMSInfoSaveGame.h"
#include "EMSMisc.h"
#include "EMSObject.h"
#include "EMSPaths.h"
#include "EMSPluginSettings.h"
#include "EMSVersion.h"
#include "Engine/Engine.h"
#include "Engine/GameInstance.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "EMSSaveSlotMetadata.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/Guid.h"
#include "Misc/Paths.h"
#include "Kismet/GameplayStatics.h"
#include "TimerManager.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectHash.h"

namespace
{
	const FName DefaultAutosaveReason(TEXT("Autosave"));
	const FName CheckpointAutosaveReason(TEXT("Checkpoint"));
	const FName PeriodicAutosaveReason(TEXT("Periodic"));
	const FName MapLoadAutosaveReason(TEXT("MapLoad"));
	const FName ManualSaveReason(TEXT("Manual"));
	constexpr float MapLoadAutosaveRetryDelay = 0.1f;
	/** How long Autosave After Map Load waits for the game to load existing progress. */
	constexpr double MaxUnloadedProgressWaitSeconds = 10.0;
	constexpr float UnloadedProgressRetryDelay = 0.25f;

	bool IsWaitingForWorldPartitionStartup(const UEMSObject* EMS)
	{
		return EMS && EMS->AutoSaveLoadWorldPartition()
			&& !UEMSObject::SkipInitialWorldPartitionLoad() && !EMS->WorldPartitionLoadComplete();
	}

	/**
	 * An interrupted save is recovered once per game session, by the first live game instance.
	 * Tracking live subsystems lets a new PIE session in the same Editor process recover again
	 * once the previous session's game instances have all shut down.
	 */
	int32 ActiveAutosaveSubsystemCount = 0;
	bool bInterruptedSaveChecked = false;
}

void UEMSAutosaveSubsystem::Initialize(FSubsystemCollectionBase& Collection)
{
	Super::Initialize(Collection);
	Collection.InitializeDependency<UEMSObject>();
	EMSAutosaveMapTravel::NormalizeReverseLevelRedirects();
	LoadConfig();
	bIsShuttingDown = false;
	++ActiveAutosaveSubsystemCount;
	FCoreUObjectDelegates::PostLoadMapWithWorld.AddUObject(this, &UEMSAutosaveSubsystem::HandlePostLoadMap);
	FWorldDelegates::OnWorldCleanup.AddUObject(this, &UEMSAutosaveSubsystem::HandleWorldCleanup);
	FWorldDelegates::OnWorldTickEnd.AddUObject(this, &UEMSAutosaveSubsystem::ObserveDirectEMSSaves);
	if (GEngine)
	{
		GEngine->OnTravelFailure().AddUObject(this, &UEMSAutosaveSubsystem::HandleTravelFailure);
	}

	if (UGameInstance* GameInstance = GetGameInstance())
	{
		if (UEMSObject* EMS = GameInstance->GetSubsystem<UEMSObject>())
		{
			EMS->OnPlayerLoaded.AddUniqueDynamic(this, &UEMSAutosaveSubsystem::HandleEMSPlayerLoaded);
			EMS->OnLevelLoaded.AddUniqueDynamic(this, &UEMSAutosaveSubsystem::HandleEMSLevelLoaded);
			EMS->OnActorsSaved.AddUniqueDynamic(this, &UEMSAutosaveSubsystem::HandleEMSActorsSaved);
		}
	}

	if (!bInterruptedSaveChecked)
	{
		bInterruptedSaveChecked = true;
		RecoverInterruptedSave();
	}

	if (UWorld* World = GetWorld())
	{
		ConfigureWorldTimers(World);
	}
}

void UEMSAutosaveSubsystem::Deinitialize()
{
	bIsShuttingDown = true;
	CancelPausedOperation(TEXT("The save or load requested while paused was canceled because the game is shutting down."));
	FCoreUObjectDelegates::PostLoadMapWithWorld.RemoveAll(this);
	FWorldDelegates::OnWorldCleanup.RemoveAll(this);
	FWorldDelegates::OnWorldTickEnd.RemoveAll(this);
	ObservedDirectSaves.Reset();
	if (GEngine)
	{
		GEngine->OnTravelFailure().RemoveAll(this);
	}

	if (UGameInstance* GameInstance = GetGameInstance())
	{
		if (UEMSObject* EMS = GameInstance->GetSubsystem<UEMSObject>())
		{
			EMS->OnPlayerLoaded.RemoveDynamic(this, &UEMSAutosaveSubsystem::HandleEMSPlayerLoaded);
			EMS->OnLevelLoaded.RemoveDynamic(this, &UEMSAutosaveSubsystem::HandleEMSLevelLoaded);
			EMS->OnActorsSaved.RemoveDynamic(this, &UEMSAutosaveSubsystem::HandleEMSActorsSaved);
		}
	}

	if (UWorld* World = GetWorld())
	{
		World->GetTimerManager().ClearAllTimersForObject(this);
	}
	if (PendingCheckpointActor.IsValid())
	{
		PendingCheckpointActor->MarkActivationFailed();
	}
	if (ActiveCheckpointActor.IsValid())
	{
		ActiveCheckpointActor->MarkActivationFailed();
	}
	// Shutting down mid-save: EMS remembers the current slot for the next start,
	// so point it back at the last complete save. While the EMS task still runs EMS
	// refuses the switch; the journal then lets the next start recover.
	const bool bReturned = !bSaveActive || ReturnToPreviousSlot(ActivePreviousSlot, ActiveSaveSlot, EEMSSlotSwitch::LeaveWorld);
	if (ActiveSaveTask)
	{
		ActiveSaveTask->OnCompleted.RemoveDynamic(this, &UEMSAutosaveSubsystem::HandleSaveCompleted);
		ActiveSaveTask->OnFailed.RemoveDynamic(this, &UEMSAutosaveSubsystem::HandleSaveFailed);
	}
	ReleaseActiveLoadTask();
	AutosaveBlockers.Empty();
	PendingRequest.Reset();
	PendingCheckpointActor.Reset();
	ResetActiveSaveState(bReturned);
	CheckpointBeingLoaded = FEMSCheckpointRecord();
	ClearCheckpointPlayerPlacement();
	SlotBeforeTravelLoad.Reset();
	ExpectedActorsSavedEvents.Reset();
	bCheckpointLoadAfterTravel = false;
	bTrackedLoadFinishing = false;
	bReportedUnloadedProgressSkip = false;
	SlotBeforeSameMapCheckpointLoad.Reset();
	ResetSaveLoadState();
	if (ActiveAutosaveSubsystemCount > 0 && --ActiveAutosaveSubsystemCount == 0)
	{
		bInterruptedSaveChecked = false;
	}
	Super::Deinitialize();
}

bool UEMSAutosaveSubsystem::RequestAutosave(FName Reason, FText DisplayName)
{
	const UEMSAutosaveSettings* Settings = GetDefault<UEMSAutosaveSettings>();
	if (!Settings
		|| !Settings->bEnableAutosave
		|| bIsShuttingDown
		|| IsCheckpointLoadInProgress()
		|| IsSaveLoadInProgress()
		|| IsProgressLoadActive())
	{
		return false;
	}

	UWorld* World = GetWorld();
	UEMSObject* EMS = UEMSObject::Get(this);
	if (!World
		|| !World->IsGameWorld()
		|| World->bIsTearingDown
		|| !EMSAddons::HasPersistenceAuthority(World->GetNetMode())
		|| !EMS
		|| IsSavingExcludedOn(World, TEXT("Request Autosave")))
	{
		return false;
	}

	// Requests belong to the profile, not to one slot: every save moves the current slot.
	const FString Profile = GetSaveProfile();
	return !Profile.IsEmpty()
		&& QueueRequest(Reason.IsNone() ? DefaultAutosaveReason : Reason, Profile, nullptr, nullptr,
			DisplayName.IsEmptyOrWhitespace() ? AutosaveDisplayName : DisplayName);
}

bool UEMSAutosaveSubsystem::ActivateCheckpoint(AEMSCheckpoint* Checkpoint)
{
	if (bIsShuttingDown
		|| IsCheckpointLoadInProgress()
		|| IsSaveLoadInProgress()
		|| IsProgressLoadActive()
		|| !IsValid(Checkpoint)
		|| Checkpoint->IsActivationPending()
		|| !EMSAddons::HasPersistenceAuthority(Checkpoint)
		|| Checkpoint->GetWorld() != GetWorld()
		|| !Checkpoint->CheckpointId.IsValid())
	{
		return false;
	}
	if (IsSavingExcludedOn(GetWorld(), TEXT("Checkpoint activation")))
	{
		return false;
	}
	if (!Checkpoint->HasUniqueCheckpointId())
	{
		LogMessage(FString::Printf(TEXT("Checkpoint activation rejected because ID %s is duplicated. Actor=%s"), *Checkpoint->CheckpointId.ToString(), *Checkpoint->GetPathName()), true);
		return false;
	}

	UEMSObject* EMS = GetEMSObject();
	if (!EMS)
	{
		return false;
	}
	const FString Profile = GetSaveProfile();
	if (Profile.IsEmpty())
	{
		return false;
	}

	FEMSCheckpointRecord Record;
	Record.CheckpointId = Checkpoint->CheckpointId;
	Record.DisplayName = Checkpoint->DisplayName;
	Record.World = EMSCheckpoint::GetWorldAssetPath(Checkpoint->GetWorld());
	Record.ActivatedAt = FDateTime::UtcNow();
	Record.SaveSlot = ResolveSaveSlotTarget(MakeCheckpointSlotName(Profile, Checkpoint->CheckpointSlotName));
	if (!Record.IsValid())
	{
		return false;
	}

	// Close re-entrancy before Blueprint callbacks can activate this actor again.
	Checkpoint->MarkActivationPending();

	// Re-entering the current checkpoint does not save again, as long as its save still exists.
	const FEMSCheckpointRecord Existing = GetCurrentCheckpoint();
	if (Existing.IsValid()
		&& Checkpoint->MatchesCheckpointRecord(Existing)
		&& EMS->DoesSaveSlotExist(Existing.SaveSlot)
		&& !Checkpoint->bForceSaveNextActivation)
	{
		if (Checkpoint->bTriggerOnce)
		{
			// The actor may have been reconstructed by a respawn or a streamed-level
			// lifecycle after the checkpoint save. The committed slot metadata is the
			// durable source of truth in that case; do not let the reconstructed actor
			// broadcast a second one-shot activation.
			Checkpoint->MarkActivationCommitted();
			return false;
		}

		Checkpoint->MarkActivationCommitted();
		const TWeakObjectPtr<AEMSCheckpoint> WeakCheckpoint(Checkpoint);
		OnCheckpointActivated.Broadcast(Record);
		if (WeakCheckpoint.IsValid())
		{
			WeakCheckpoint->OnCheckpointActivated.Broadcast();
		}
		return true;
	}

	// A checkpoint is a saved restore point by definition. The general autosave
	// enable switch only controls Request Autosave and the automatic helper timers;
	// it never turns a checkpoint into an event-only trigger.
	// Queue without starting so accepted activation is observable before the EMS
	// save begins, matching the public delegate contract.
	const TWeakObjectPtr<AEMSCheckpoint> WeakCheckpoint(Checkpoint);
	{
		// Enqueue can notify listeners that the previous request was superseded.
		// Defer starts from that failure callback and both activation callbacks.
		TGuardValue<int32> DeferStart(DeferPendingSaveStartDepth, DeferPendingSaveStartDepth + 1);
		if (!EnqueueRequest(CheckpointAutosaveReason, Profile, &Record, Checkpoint))
		{
			Checkpoint->MarkActivationFailed();
			return false;
		}
		OnCheckpointActivated.Broadcast(Record);
		if (WeakCheckpoint.IsValid())
		{
			WeakCheckpoint->OnCheckpointActivated.Broadcast();
		}
	}
	TryStartPendingSave();
	return true;
}

void UEMSAutosaveSubsystem::DisassociateCheckpointActor(AEMSCheckpoint* Checkpoint)
{
	if (!Checkpoint)
	{
		return;
	}
	if (PendingCheckpointActor.Get() == Checkpoint)
	{
		PendingCheckpointActor.Reset();
		if (PendingRequest.IsCheckpoint())
		{
			CancelPendingRequest(TEXT("Pending checkpoint autosave canceled because the checkpoint actor was reset."), false);
		}
	}
	if (ActiveCheckpointActor.Get() == Checkpoint)
	{
		ActiveCheckpointActor.Reset();
	}
}

bool UEMSAutosaveSubsystem::QueueRequest(
	FName Reason,
	const FString& Profile,
	const FEMSCheckpointRecord* CheckpointRecord,
	AEMSCheckpoint* CheckpointActor,
	const FText& DisplayName)
{
	if (!EnqueueRequest(Reason, Profile, CheckpointRecord, CheckpointActor, DisplayName))
	{
		return false;
	}

	TryStartPendingSave();
	return true;
}

bool UEMSAutosaveSubsystem::EnqueueRequest(
	FName Reason,
	const FString& Profile,
	const FEMSCheckpointRecord* CheckpointRecord,
	AEMSCheckpoint* CheckpointActor,
	const FText& DisplayName)
{
	const UEMSObject* EMS = UEMSObject::Get(this);
	if (!EMS || Profile.IsEmpty() || (CheckpointRecord && !IsValid(CheckpointActor)))
	{
		return false;
	}

	FName CanceledReason;
	if (PendingRequest.IsPending()
		&& (!PendingRequest.IsForSlot(Profile)
			|| !PendingRequest.IsForUser(EMS->GetCurrentSaveUserName())
			|| (CheckpointRecord && PendingRequest.IsCheckpoint()
				&& PendingCheckpointActor.Get() != CheckpointActor)))
	{
		CanceledReason = PendingRequest.GetReason();
		CancelPendingRequest(TEXT("Pending autosave was superseded by a new request."), false);
	}

	if (CheckpointRecord)
	{
		PendingCheckpointActor = CheckpointActor;
		CheckpointActor->MarkActivationPending();
	}

	PendingRequest.Enqueue(Reason, Profile, CheckpointRecord, DisplayName, EMS->GetCurrentSaveUserName());
	// Publish the replacement before user code can retry the canceled checkpoint.
	// A nested request may supersede this one, but nothing overwrites it afterward.
	if (!CanceledReason.IsNone())
	{
		bPausedOperationFailureReported |= bRunningPausedOperation;
		OnAutosaveFailed.Broadcast(CanceledReason);
	}
	return true;
}

bool UEMSAutosaveSubsystem::IsStreamingSaveBlocked(const int32 SaveDataFlags) const
{
	UEMSObject* EMS = UEMSObject::Get(this);
	if (!EMS || !EMSFLAG::IsLevel(SaveDataFlags) || !EMS->HasAnyLevelStreaming())
	{
		return false;
	}

	const bool bWorldPartitionBlocked = IsWaitingForWorldPartitionStartup(EMS);
	const bool bStreamingBlocked = !EMS->AutoSaveLoadWorldPartition() && EMS->IsLevelStreaming();
	return bWorldPartitionBlocked || bStreamingBlocked;
}

bool UEMSAutosaveSubsystem::IsLevelStreamingBlockingSave() const
{
	const UEMSAutosaveSettings* Settings = GetDefault<UEMSAutosaveSettings>();
	return Settings && IsStreamingSaveBlocked(Settings->SaveDataFlags);
}

bool UEMSAutosaveSubsystem::IsSavingExcludedOn(const UWorld* World, const TCHAR* Operation) const
{
	const UEMSAutosaveSettings* Settings = GetDefault<UEMSAutosaveSettings>();
	if (!Settings || !Settings->IsMapExcluded(World))
	{
		return false;
	}
	if (Operation)
	{
		LogMessage(FString::Printf(TEXT("%s refused: %s is one of the Excluded Maps, where the addon never saves."),
			Operation, *World->GetMapName()));
	}
	return true;
}

bool UEMSAutosaveSubsystem::CanStartSave(
	const FString& RequestedProfile,
	float& OutRetryDelay) const
{
	OutRetryDelay = -1.0f;
	const UEMSAutosaveSettings* Settings = GetDefault<UEMSAutosaveSettings>();
	UWorld* World = GetWorld();
	if (!Settings
		|| bIsShuttingDown
		|| !World
		|| !World->IsGameWorld()
		|| World->bIsTearingDown
		|| !EMSAddons::HasPersistenceAuthority(World->GetNetMode()))
	{
		return false;
	}
	if (!Settings->bEnableAutosave && !PendingRequest.IsCheckpoint())
	{
		return false;
	}
	if (IsAutosaveBlocked())
	{
		return false;
	}

	UEMSObject* EMS = UEMSObject::Get(this);
	if (!EMS
		|| RequestedProfile.IsEmpty()
		|| !GetSaveProfile().Equals(RequestedProfile, ESearchCase::IgnoreCase))
	{
		return false;
	}

	// An active EMS task also blocks the slot switch the save needs.
	if (FAsyncSaveHelpers::IsAsyncLoadTaskActive(ESaveGameMode::MODE_All, false) || EMS->IsAsyncTaskActive(false))
	{
		OutRetryDelay = 0.1f;
		return false;
	}

	if (IsLevelStreamingBlockingSave())
	{
		OutRetryDelay = 0.1f;
		return false;
	}

	const float MinimumIntervalDelay = FEMSAutosavePendingRequest::GetMinimumIntervalDelay(
		LastSuccessfulSaveSeconds,
		FPlatformTime::Seconds(),
		Settings->MinimumTimeBetweenSaves);
	if (MinimumIntervalDelay > 0.0f)
	{
		OutRetryDelay = MinimumIntervalDelay;
		return false;
	}
	return true;
}

void UEMSAutosaveSubsystem::TryStartPendingSave()
{
	if (!PendingRequest.IsPending() || bSaveActive || DeferPendingSaveStartDepth > 0)
	{
		return;
	}

	// Loading a save supersedes pending work. Streaming and automatic World Partition
	// startup only delay it through CanStartSave.
	if (IsCheckpointLoadInProgress()
		|| IsSaveLoadInProgress()
		|| IsProgressLoadActive())
	{
		CancelPendingRequest(TEXT("Pending autosave canceled because an EMS load started."), false);
		return;
	}

	UEMSObject* EMS = UEMSObject::Get(this);
	if (!EMS || !PendingRequest.IsForSlot(GetSaveProfile()) || !PendingRequest.IsForUser(EMS->GetCurrentSaveUserName()))
	{
		CancelPendingRequest(TEXT("Pending autosave canceled because its EMS user or save profile is no longer active."), true);
		return;
	}

	// A Manual Save requested while paused is waiting for EMS streaming; it goes first.
	if (PausedOperation != EEMSPausedOperation::None)
	{
		ScheduleRetry(0.1f);
		return;
	}

	float RetryDelay = -1.0f;
	if (!CanStartSave(PendingRequest.GetSaveSlot(), RetryDelay))
	{
		if (RetryDelay >= 0.0f)
		{
			ScheduleRetry(RetryDelay);
		}
		return;
	}

	FName Reason;
	FString Profile;
	bool bIsCheckpoint = false;
	FEMSCheckpointRecord Checkpoint;
	FText DisplayName;
	PendingRequest.Consume(Reason, Profile, bIsCheckpoint, Checkpoint, &DisplayName);
	AEMSCheckpoint* CheckpointActor = bIsCheckpoint ? PendingCheckpointActor.Get() : nullptr;
	PendingCheckpointActor.Reset();
	const FString TargetSlot = bIsCheckpoint ? Checkpoint.SaveSlot : ResolveAutosaveTarget(Profile);
	StartSave(Reason, Profile, TargetSlot, bIsCheckpoint ? &Checkpoint : nullptr, CheckpointActor, DisplayName);
}

void UEMSAutosaveSubsystem::ScheduleRetry(const float DelaySeconds)
{
	if (UWorld* World = GetWorld())
	{
		World->GetTimerManager().ClearTimer(RetryTimer);
		World->GetTimerManager().SetTimer(RetryTimer, this, &UEMSAutosaveSubsystem::TryStartPendingSave, FMath::Max(0.01f, DelaySeconds), false);
	}
}

void UEMSAutosaveSubsystem::StartSave(
	FName Reason,
	const FString& Profile,
	const FString& TargetSlot,
	const FEMSCheckpointRecord* CheckpointRecord,
	AEMSCheckpoint* CheckpointActor,
	const FText& DisplayName,
	const EEMSSaveSlotType SaveType,
	const bool bBroadcastSyncFailure)
{
	const UEMSAutosaveSettings* Settings = GetDefault<UEMSAutosaveSettings>();
	UEMSObject* EMS = UEMSObject::Get(this);
	const auto FailBeforeStart = [this, Reason, CheckpointActor, bBroadcastSyncFailure](const TCHAR* Message)
	{
		if (IsValid(CheckpointActor))
		{
			CheckpointActor->MarkActivationFailed();
		}
		if (Message)
		{
			LogMessage(Message, true);
		}
		if (bBroadcastSyncFailure)
		{
			bPausedOperationFailureReported |= bRunningPausedOperation;
			OnAutosaveFailed.Broadcast(Reason);
		}
	};

	if (!Settings
		|| !EMS
		|| TargetSlot.IsEmpty()
		|| !GetSaveProfile().Equals(Profile, ESearchCase::IgnoreCase)
		|| IsSavingExcludedOn(GetWorld(), TEXT("The save")))
	{
		FailBeforeStart(nullptr);
		return;
	}
	// Nothing below may touch an EMS backup: it is read-only, and preparing the target
	// (carried files, Level data removal, cleanup after failure) would delete its files.
	if (!CanWriteAddonSave(TargetSlot, TEXT("The save")))
	{
		FailBeforeStart(nullptr);
		return;
	}

	// Carried custom saves (and the checkpoint record) go with the progress into the
	// target before it becomes current, so the game reads current data from it.
	// EMS actor saves never write custom saves, so the save itself cannot overwrite them.
	// A checkpoint slot keeps its own record until the checkpoint commits a new one.
	const int32 SaveDataFlags = Settings->SaveDataFlags;
	const FString PreviousSlot = EMS->GetCurrentSaveGameName();
	FPreparedSaveTarget Prepared;
	FString PrepError;
	if (!PrepareSaveTarget(PreviousSlot, TargetSlot, CheckpointRecord == nullptr, false,
		EEMSSlotSwitch::ContinueSession, Prepared, PrepError))
	{
		FailBeforeStart(PrepError.IsEmpty() ? nullptr : *PrepError);
		return;
	}
	const FString& SaveSlot = Prepared.SaveSlot;
	const FString& SaveUser = Prepared.SaveUser;
	const bool bRemovedTargetLevelData = Prepared.bRemovedTargetLevelData;

	// EMS unpauses a paused game when it creates the task, and only the activated
	// task pauses it again. A task abandoned below is never activated.
	const bool bGameWasPaused = UGameplayStatics::IsGamePaused(this);
	ActiveSaveTask = UEMSAsyncSaveGame::AsyncSaveActors(this, SaveDataFlags);
	if (!ActiveSaveTask)
	{
		if (ReturnFromAbandonedSave(PreviousSlot, SaveSlot, bRemovedTargetLevelData))
		{
			ClearSaveJournal();
		}
		if (Reason == ManualSaveReason)
		{
			// Manual saves are never queued; report failure only when a prior true return
			// (paused-streaming wait) committed to delivering an event.
			if (bBroadcastSyncFailure)
			{
				bPausedOperationFailureReported |= bRunningPausedOperation;
				OnAutosaveFailed.Broadcast(Reason);
			}
			return;
		}
		// Enqueue without starting. QueueRequest would call TryStartPendingSave,
		// which reaches StartSave again with bSaveActive still false and recurses
		// for as long as task creation keeps failing. The retry timer is the only
		// thing that may drive the next attempt.
		if (!EnqueueRequest(Reason, Profile, CheckpointRecord, CheckpointActor, DisplayName))
		{
			// A checkpoint whose actor has gone cannot be queued again. Report it
			// rather than letting the request disappear without a callback.
			if (IsValid(CheckpointActor))
			{
				CheckpointActor->MarkActivationFailed();
			}
			if (bBroadcastSyncFailure)
			{
				bPausedOperationFailureReported |= bRunningPausedOperation;
				OnAutosaveFailed.Broadcast(Reason);
			}
			return;
		}
		ScheduleRetry(0.1f);
		return;
	}

	const auto RestorePauseForAbandonedTask = [this, bGameWasPaused]()
	{
		if (bGameWasPaused && !bSaveActive && GetWorld() && !GetWorld()->bIsTearingDown
			&& !UGameplayStatics::IsGamePaused(this))
		{
			UGameplayStatics::SetGamePaused(this, true);
		}
	};

	const bool bInPlace = SaveSlot.Equals(PreviousSlot, ESearchCase::IgnoreCase);
	const bool bWasUnavailable = bInPlace && IsSlotUnavailable(SaveSlot);
	bSaveActive = true;
	bSaveTargetInFlight = true;
	ActiveReason = Reason;
	ActiveDisplayName = CheckpointRecord ? CheckpointRecord->DisplayName : DisplayName;
	ActiveSaveType = CheckpointRecord ? EEMSSaveSlotType::Checkpoint : SaveType;
	ActiveSaveSlot = SaveSlot;
	ActiveSaveUser = SaveUser;
	ActiveSlotInfoWriteStartSeconds = FPlatformTime::Seconds();
	ActivePreviousSlot = PreviousSlot;
	bActiveRequestIsCheckpoint = CheckpointRecord != nullptr;
	ActiveCheckpoint = CheckpointRecord ? *CheckpointRecord : FEMSCheckpointRecord();
	ActiveCheckpointActor = CheckpointActor;

	UEMSAsyncSaveGame* const SaveTask = ActiveSaveTask;
	SaveTask->OnCompleted.AddUniqueDynamic(this, &UEMSAutosaveSubsystem::HandleSaveCompleted);
	SaveTask->OnFailed.AddUniqueDynamic(this, &UEMSAutosaveSubsystem::HandleSaveFailed);
	OnAutosaveStarted.Broadcast(ActiveReason);

	// User callbacks are arbitrary code. World cleanup can reset ActiveSaveTask,
	// and callbacks can also switch save slots, install a blocker, or start an EMS
	// operation before the unactivated task begins. Never activate stale work.
	if (!bSaveActive || ActiveSaveTask != SaveTask)
	{
		// World cleanup owns the slot in that case; a callback that started other work leaves it to that work.
		// Custom files may already have changed; the persisted exclusion still protects this target.
		// A target left without its Level data is no save any more, unless it is
		// current again (a later save writes it). EMS refuses the delete while other work runs.
		if (bRemovedTargetLevelData)
		{
			if (UEMSObject* CurrentEMS = UEMSObject::Get(this);
				CurrentEMS && CurrentEMS->GetCurrentSaveUserName().Equals(SaveUser, ESearchCase::IgnoreCase)
				&& !CurrentEMS->GetCurrentSaveGameName().Equals(SaveSlot, ESearchCase::IgnoreCase))
			{
				ReturnAndDiscardFailedSave(PreviousSlot, SaveSlot);
			}
		}
		RestorePauseForAbandonedTask();
		return;
	}

	UWorld* World = GetWorld();
	EMS = UEMSObject::Get(this);
	if (bIsShuttingDown
		|| !World
		|| !World->IsGameWorld()
		|| World->bIsTearingDown
		|| !EMSAddons::HasPersistenceAuthority(World->GetNetMode())
		|| !EMS
		|| !EMS->GetCurrentSaveUserName().Equals(SaveUser, ESearchCase::IgnoreCase)
		|| !EMS->GetCurrentSaveGameName().Equals(SaveSlot, ESearchCase::IgnoreCase)
		|| EMS->IsAsyncTaskActive(false)
		|| IsStreamingSaveBlocked(SaveDataFlags)
		|| IsCheckpointLoadInProgress()
		|| IsSaveLoadInProgress()
		|| (IsAutosaveBlocked() && Reason != ManualSaveReason))
	{
		const TWeakObjectPtr<AEMSCheckpoint> AbortedActor = ActiveCheckpointActor;
		// EMS refuses the switch back while a callback's EMS task runs. Then the journal
		// stays, so the next start returns to the previous slot.
		const bool bReturned = ReturnFromAbandonedSave(PreviousSlot, SaveSlot, bRemovedTargetLevelData);
		ResetActiveSaveState(bReturned);
		RestorePauseForAbandonedTask();
		if (AbortedActor.IsValid())
		{
			AbortedActor->MarkActivationFailed();
		}
		LogMessage(TEXT("Autosave was canceled because its start callback changed the save context or EMS readiness."), true);
		// OnAutosaveStarted already fired above, so OnAutosaveFailed always pairs with it.
		bPausedOperationFailureReported |= bRunningPausedOperation;
		OnAutosaveFailed.Broadcast(Reason);
		return;
	}

	// Persist the exclusion before EMS can write, including when there is no previous slot
	// to recover. The active subsystem still lists its in-flight target.
	SetSlotUnavailableForUser(SaveUser, SaveSlot, true);
	SaveTask->Activate();
	if (bInPlace && !bWasUnavailable && ActiveSaveTask == SaveTask && !SaveTask->IsActive())
	{
		// EMS rejected activation before writing. Keep the existing in-place save available.
		SetSlotUnavailableForUser(SaveUser, SaveSlot, false);
	}
}

void UEMSAutosaveSubsystem::ResetActiveSaveState(const bool bClearJournal)
{
	bSaveActive = false;
	bSaveTargetInFlight = false;
	ActiveSaveTask = nullptr;
	ActiveReason = NAME_None;
	ActiveDisplayName = FText();
	ActiveSaveType = EEMSSaveSlotType::Autosave;
	ActiveSaveSlot.Reset();
	ActiveSaveUser.Reset();
	ActiveSlotInfoWriteStartSeconds = DBL_MAX;
	ActivePreviousSlot.Reset();
	bActiveRequestIsCheckpoint = false;
	ActiveCheckpoint = FEMSCheckpointRecord();
	ActiveCheckpointActor.Reset();
	// Every end of an addon save passes here, after any switch back to the previous slot.
	if (bClearJournal)
	{
		ClearSaveJournal();
	}
}

void UEMSAutosaveSubsystem::BeginSaveJournal(const FString& TargetSlot, const FString& PreviousSlot)
{
	UEMSObject* EMS = UEMSObject::Get(this);
	const FString Target = FSavePaths::ValidateSaveName(TargetSlot);
	const FString Previous = FSavePaths::ValidateSaveName(PreviousSlot);
	if (!EMS || Target.IsEmpty() || Target.Equals(Previous, ESearchCase::IgnoreCase))
	{
		// Writing the current slot again leaves no other slot to return to. It supersedes a
		// journal whose owner has exited, but never one another running instance still owns.
		ClearSaveJournal(EMS && !Target.IsEmpty() && !IsSaveJournalOwnedByAnotherProcess());
		return;
	}

	InterruptedSaveUser = EMS->GetCurrentSaveUserName();
	InterruptedSaveSlot = Target;
	InterruptedSavePreviousSlot = Previous;
	InterruptedSaveId = FGuid::NewGuid().ToString(EGuidFormats::Digits);
	InterruptedSaveProcessId = static_cast<int32>(FPlatformProcess::GetCurrentProcessId());
	PersistSaveState();
}

void UEMSAutosaveSubsystem::PersistSaveState()
{
	if (SaveStateWriteBatchDepth > 0)
	{
		bSaveStateWritePending = true;
		return;
	}
	bSaveStateWritePending = false;
	SaveConfig();

	// The journal only protects a save if it reaches disk. SaveConfig reports nothing, so the
	// write that opens a journal is read back. Platforms without a persistent config folder
	// and locked or full disks would otherwise lose the protection without a trace.
	static bool bReportedUnwrittenState = false;
	if (bReportedUnwrittenState || InterruptedSaveSlot.IsEmpty())
	{
		return;
	}
	FConfigFile OnDisk;
	OnDisk.Read(GetClass()->GetConfigName());
	FString StoredId;
	OnDisk.GetString(*GetClass()->GetPathName(), TEXT("InterruptedSaveId"), StoredId);
	if (!StoredId.Equals(InterruptedSaveId, ESearchCase::IgnoreCase))
	{
		bReportedUnwrittenState = true;
		LogMessage(FString::Printf(
			TEXT("The save journal could not be written to %s. Saves still work, but a game that ends during a save cannot be recovered automatically on the next start."),
			*GetClass()->GetConfigName()), true);
	}
}

void UEMSAutosaveSubsystem::ClearSaveJournal(const bool bAllowForeignOwner)
{
	// A second instance may have read the owner's journal at startup. Its idle
	// shutdown/reset never owns that journal, even if the owner has since died.
	// Only completed recovery or a new save can retire a foreign journal.
	if (!bAllowForeignOwner && InterruptedSaveProcessId != 0
		&& static_cast<uint32>(InterruptedSaveProcessId) != FPlatformProcess::GetCurrentProcessId())
	{
		return;
	}
	if (InterruptedSaveSlot.IsEmpty() && InterruptedSavePreviousSlot.IsEmpty() && InterruptedSaveUser.IsEmpty())
	{
		return;
	}
	InterruptedSaveUser.Reset();
	InterruptedSaveSlot.Reset();
	InterruptedSavePreviousSlot.Reset();
	InterruptedSaveId.Reset();
	InterruptedSaveProcessId = 0;
	PersistSaveState();
}

bool UEMSAutosaveSubsystem::CoversAddonSaveData(const ESaveGameMode Mode) const
{
	const UEMSAutosaveSettings* Settings = GetDefault<UEMSAutosaveSettings>();
	if (!Settings)
	{
		return false;
	}
	const ESaveTypeFlags Flags = static_cast<ESaveTypeFlags>(Settings->SaveDataFlags);
	return Mode == ESaveGameMode::MODE_All
		|| (Mode == ESaveGameMode::MODE_Player && !EnumHasAnyFlags(Flags, ESaveTypeFlags::SF_Level))
		|| (Mode == ESaveGameMode::MODE_Level && !EnumHasAnyFlags(Flags, ESaveTypeFlags::SF_Player));
}

void UEMSAutosaveSubsystem::ClearJournalCompletedBy(const FExpectedActorsSavedEvent& Save, const ESaveGameMode Mode)
{
	// An addon save still owns its target until it ends.
	if (Save.SlotName.IsEmpty() || !CoversAddonSaveData(Mode)
		|| (bSaveActive && Save.SlotName.Equals(ActiveSaveSlot, ESearchCase::IgnoreCase)
			&& Save.UserName.Equals(ActiveSaveUser, ESearchCase::IgnoreCase)))
	{
		return;
	}

	// A later successful EMS save of the same slot that writes all the addon's data has
	// rewritten whatever an interrupted or failed addon save may have left half written,
	// so the slot is complete again and the next start must not delete or hide it.
	FScopedSaveStateWriteBatch StateBatch(*this);
	SetSlotUnavailableForUser(Save.UserName, Save.SlotName, false);
	if (!InterruptedSaveSlot.IsEmpty()
		&& FSavePaths::ValidateSaveName(Save.SlotName).Equals(InterruptedSaveSlot, ESearchCase::IgnoreCase)
		&& Save.UserName.Equals(InterruptedSaveUser, ESearchCase::IgnoreCase))
	{
		ClearSaveJournal(true);
	}
}

bool UEMSAutosaveSubsystem::IsSaveJournalOwnedByAnotherProcess() const
{
	// A process id can be reused after exit; only this executable counts as an owner.
	const uint32 JournalProcess = static_cast<uint32>(InterruptedSaveProcessId);
	return JournalProcess != 0
		&& JournalProcess != FPlatformProcess::GetCurrentProcessId()
		&& FPlatformProcess::IsApplicationRunning(JournalProcess)
		&& FPaths::GetBaseFilename(FPlatformProcess::GetApplicationName(JournalProcess)).Equals(
			FPaths::GetBaseFilename(FPlatformProcess::ExecutableName(false)), ESearchCase::IgnoreCase);
}

bool UEMSAutosaveSubsystem::RecoverInterruptedSave()
{
	// Another game instance of this process may have written the journal since this one was created.
	LoadConfig();
	const FString User = InterruptedSaveUser;
	const FString Slot = InterruptedSaveSlot;
	const FString Previous = InterruptedSavePreviousSlot;
	const FString SaveId = InterruptedSaveId;
	if (Slot.IsEmpty())
	{
		return false;
	}
	UEMSObject* EMS = GetEMSObject();
	if (!EMS)
	{
		return false;
	}

	// Another running instance of the game wrote this journal and may still be saving.
	// Its slot is not interrupted; that instance clears the journal itself.
	if (IsSaveJournalOwnedByAnotherProcess())
	{
		LogMessage(FString::Printf(TEXT("The save journal of %s belongs to another running instance of the game and was left alone."), *Slot));
		return false;
	}
	if (!EMS->GetCurrentSaveUserName().Equals(User, ESearchCase::IgnoreCase)
		|| !EMS->GetCurrentSaveGameName().Equals(Slot, ESearchCase::IgnoreCase))
	{
		// The game already moved on to another slot or user; the journal no longer applies.
		ClearSaveJournal(true);
		return false;
	}
	// The slot's metadata is the last write of a save and repeats the journal's id. A match
	// proves the save completed and only the journal's own removal was lost, so the slot
	// holds the newest progress and must be kept.
	if (!SaveId.IsEmpty()
		&& !Slot.Equals(ActiveSaveSlot, ESearchCase::IgnoreCase))
	{
		const UEMSSaveSlotMetadata* Metadata = ReadSlotMetadata(*EMS, Slot);
		if (Metadata && Metadata->CompletedSaveId.Equals(SaveId, ESearchCase::IgnoreCase))
		{
			FScopedSaveStateWriteBatch StateBatch(*this);
			SetSlotUnavailable(Slot, false);
			ClearSaveJournal(true);
			LogMessage(FString::Printf(TEXT("The save journal of %s was stale: that save had completed. The slot is kept."), *Slot));
			return false;
		}
	}

	// Recovery declares this target incomplete, also for a reservation this instance still holds.
	if (Slot.Equals(ActiveSaveSlot, ESearchCase::IgnoreCase))
	{
		bSaveTargetInFlight = false;
	}
	SetSlotUnavailable(Slot, true);
	if (Previous.IsEmpty() || !EMS->DoesSaveSlotExist(Previous) || IsSlotUnavailable(Previous))
	{
		LogMessage(FString::Printf(TEXT("The game ended while saving %s, which may be incomplete. There is no earlier save to continue from."), *Slot), true);
		return false;
	}

	EMS->SetCurrentSaveGameName(Previous);
	if (!EMS->GetCurrentSaveGameName().Equals(Previous, ESearchCase::IgnoreCase))
	{
		LogMessage(FString::Printf(TEXT("The game ended while saving %s, and EMS could not return to %s."), *Slot, *Previous), true);
		return false;
	}

	// The slot was being overwritten, so it holds neither its old save nor a complete new one.
	// Once the switch succeeded, later progress in Previous supersedes this journal. Do not
	// retain a stale deletion instruction that could delete a legitimate future save of Slot.
	DeleteSaveSlotData(*EMS, Slot);
	const bool bDeleted = !DoesSaveSlotRemain(Slot);
	SetSlotUnavailable(Slot, !bDeleted);
	ClearSaveJournal(true);
	LogMessage(FString::Printf(TEXT("The game ended while saving %s. Continuing from %s; the incomplete save %s."),
		*Slot, *Previous, bDeleted ? TEXT("was deleted") : TEXT("could not be deleted and remains unavailable across restarts")), true);
	return true;
}

void UEMSAutosaveSubsystem::CancelPendingRequest(const FString& Message, const bool bBroadcastFailure)
{
	if (!PendingRequest.IsPending())
	{
		return;
	}

	if (UWorld* World = GetWorld())
	{
		World->GetTimerManager().ClearTimer(RetryTimer);
	}

	const FName CanceledReason = PendingRequest.GetReason();
	if (PendingCheckpointActor.IsValid())
	{
		PendingCheckpointActor->MarkActivationFailed();
	}
	PendingCheckpointActor.Reset();
	PendingRequest.Reset();
	LogMessage(Message, true);
	if (bBroadcastFailure && !CanceledReason.IsNone())
	{
		bPausedOperationFailureReported |= bRunningPausedOperation;
		OnAutosaveFailed.Broadcast(CanceledReason);
	}
}

bool UEMSAutosaveSubsystem::IsProgressLoadActive() const
{
	// With automatic World Partition startup enabled, EMS uses a Level-only
	// task to initialize streaming. Manual Level loads require Skip Initial Load.
	return IsGameLoadActive()
		&& (!IsWaitingForWorldPartitionStartup(UEMSObject::Get(this)) || IsGameLoadActive(ESaveGameMode::MODE_Player));
}

void UEMSAutosaveSubsystem::CancelPendingRequestAfterEMSLoad()
{
	if (PendingRequest.IsPending())
	{
		CancelPendingRequest(TEXT("Pending autosave canceled because EMS restored saved state."), false);
	}
}

void UEMSAutosaveSubsystem::RefreshCheckpointActorsFromSaveData()
{
	if (!GetWorld())
	{
		return;
	}

	for (TActorIterator<AEMSCheckpoint> It(GetWorld()); It; ++It)
	{
		It->RefreshTriggerCollisionFromSaveData(this);
	}
}

void UEMSAutosaveSubsystem::HandleSaveCompleted()
{
	const FName CompletedReason = ActiveReason;
	const FString CompletedSlot = ActiveSaveSlot;
	const FString CompletedUser = ActiveSaveUser;
	const FString PreviousSlot = ActivePreviousSlot;
	const FText CompletedDisplayName = ActiveDisplayName;
	const EEMSSaveSlotType CompletedSaveType = ActiveSaveType;
	const bool bCheckpointSave = bActiveRequestIsCheckpoint;
	const FEMSCheckpointRecord CompletedCheckpoint = ActiveCheckpoint;
	const TWeakObjectPtr<AEMSCheckpoint> CompletedActor = ActiveCheckpointActor;

	UEMSObject* EMS = UEMSObject::Get(this);
	if (!EMS || !EMS->GetCurrentSaveUserName().Equals(CompletedUser, ESearchCase::IgnoreCase)
		|| !EMS->GetCurrentSaveGameName().Equals(CompletedSlot, ESearchCase::IgnoreCase))
	{
		ExpectedActorsSavedEvents.Add({ CompletedSlot, CompletedUser, false, true });
		ResetActiveSaveState();
		if (CompletedActor.IsValid())
		{
			CompletedActor->MarkActivationFailed();
		}
		LogMessage(TEXT("Autosave completed after the current EMS save slot changed; its metadata was not written."), true);
		bPausedOperationFailureReported |= bRunningPausedOperation;
		OnAutosaveFailed.Broadcast(CompletedReason);
		return;
	}

	// Metadata is the completion proof recovery reads from disk. Write it only after
	// the checkpoint record is durable too, or a failed commit could look complete
	// after a crash (or when EMS refuses the rollback to the previous slot).
	bool bCommitted = HasWrittenActiveSlotInfo();
	UEMSCheckpointSaveGame* CommittedCheckpointSave = nullptr;
	bool bPreviousHasCheckpoint = false;
	FEMSCheckpointRecord PreviousCheckpointRecord;
	FGuid PreviousSaveGeneration;
	FGuid PreviousCheckpointGeneration;
	if (bCommitted && bCheckpointSave)
	{
		UEMSCheckpointSaveGame* CheckpointSave = ResolveCheckpointSave(CompletedSlot);
		if (CheckpointSave)
		{
			bPreviousHasCheckpoint = CheckpointSave->bHasCheckpoint;
			PreviousCheckpointRecord = CheckpointSave->LatestCheckpoint;
			PreviousSaveGeneration = CheckpointSave->SaveGeneration;
			PreviousCheckpointGeneration = CheckpointSave->CheckpointGeneration;
		}
		bCommitted = CommitCheckpoint(CompletedCheckpoint, CompletedSlot);
		CommittedCheckpointSave = bCommitted ? CheckpointSave : nullptr;
	}
	bCommitted = bCommitted && WriteSaveSlotMetadata(CompletedSlot, CompletedDisplayName, CompletedSaveType, true);
	if (!bCommitted && CommittedCheckpointSave)
	{
		// The record is durable but the save is not complete. When EMS refuses the return to
		// the previous slot, later saves would carry this failed checkpoint along instead of
		// the progress's real one, so the record written above is undone.
		CommittedCheckpointSave->bHasCheckpoint = bPreviousHasCheckpoint;
		CommittedCheckpointSave->LatestCheckpoint = PreviousCheckpointRecord;
		CommittedCheckpointSave->SaveGeneration = PreviousSaveGeneration;
		CommittedCheckpointSave->CheckpointGeneration = PreviousCheckpointGeneration;
		const bool bReverted = bPreviousHasCheckpoint
			? SaveCustomWithoutSlotInfoStamp(*EMS, CommittedCheckpointSave)
			: DeleteCustomSaveFile(*EMS, CompletedSlot, CommittedCheckpointSave->SaveGameName);
		if (!bReverted)
		{
			LogMessage(TEXT("The incomplete checkpoint's record could not be reverted on disk; its slot stays unavailable."), true);
		}
	}
	if (bCommitted)
	{
		// The exclusion and the journal end together; one config write covers both.
		{
			FScopedSaveStateWriteBatch StateBatch(*this);
			SetSlotUnavailable(CompletedSlot, false);
			ResetActiveSaveState();
		}
		LastSuccessfulSaveSeconds = FPlatformTime::Seconds();
		MarkSessionProgressCurrent();
		// UEMSAsyncSaveGame broadcasts OnActorsSaved immediately after this node
		// callback returns. Queue the expected event on the LIFO stack so a re-entrant
		// synchronous map-leave save inside user callbacks cannot consume it.
		ExpectedActorsSavedEvents.Add({ CompletedSlot, CompletedUser, bCheckpointSave, false });
		if (bCheckpointSave)
		{
			if (CompletedActor.IsValid())
			{
				CompletedActor->MarkActivationCommitted();
			}
			OnCheckpointCommitted.Broadcast(CompletedCheckpoint);
		}
		OnAutosaveCompleted.Broadcast(CompletedReason);
	}
	else
	{
		// Only a complete save stays current.
		ExpectedActorsSavedEvents.Add({ CompletedSlot, CompletedUser, false, true });
		ResetActiveSaveState(ReturnAndDiscardFailedSave(PreviousSlot, CompletedSlot));
		if (CompletedActor.IsValid())
		{
			CompletedActor->MarkActivationFailed();
		}
		bPausedOperationFailureReported |= bRunningPausedOperation;
		OnAutosaveFailed.Broadcast(CompletedReason);
	}
}

void UEMSAutosaveSubsystem::HandleSaveFailed()
{
	const FName FailedReason = ActiveReason;
	const FString FailedSlot = ActiveSaveSlot;
	const FString FailedUser = ActiveSaveUser;
	const FString PreviousSlot = ActivePreviousSlot;
	const TWeakObjectPtr<AEMSCheckpoint> FailedActor = ActiveCheckpointActor;
	ExpectedActorsSavedEvents.Add({ FailedSlot, FailedUser, false, true });

	// In-place availability was decided at activation. A failed SlotInfo write does
	// not prove that the subsequent actor writes left the slot untouched.
	const bool bClearJournal = FailedSlot.Equals(PreviousSlot, ESearchCase::IgnoreCase)
		|| ReturnAndDiscardFailedSave(PreviousSlot, FailedSlot);
	ResetActiveSaveState(bClearJournal);
	if (FailedActor.IsValid())
	{
		FailedActor->MarkActivationFailed();
	}
	bPausedOperationFailureReported |= bRunningPausedOperation;
	OnAutosaveFailed.Broadcast(FailedReason);
}

bool UEMSAutosaveSubsystem::CommitCheckpoint(
	const FEMSCheckpointRecord& Record,
	const FString& SaveSlot)
{
	if (!Record.IsValid() || SaveSlot.IsEmpty())
	{
		return false;
	}
	UEMSObject* EMS = UEMSObject::Get(this);
	UEMSCheckpointSaveGame* Save = ResolveCheckpointSave(SaveSlot);
	if (!Save
		|| !EMS
		|| !EMS->GetCurrentSaveGameName().Equals(SaveSlot, ESearchCase::IgnoreCase))
	{
		return false;
	}

	// The checkpoint slot now names itself. Later saves carry this record along.
	const bool bPreviousHasCheckpoint = Save->bHasCheckpoint;
	const FEMSCheckpointRecord PreviousRecord = Save->LatestCheckpoint;
	const FGuid PreviousSaveGeneration = Save->SaveGeneration;
	const FGuid PreviousCheckpointGeneration = Save->CheckpointGeneration;
	Save->bHasCheckpoint = true;
	Save->LatestCheckpoint = Record;
	Save->SaveGeneration.Invalidate();
	Save->CheckpointGeneration.Invalidate();
	if (!SaveCustomWithoutSlotInfoStamp(*EMS, Save))
	{
		Save->bHasCheckpoint = bPreviousHasCheckpoint;
		Save->LatestCheckpoint = PreviousRecord;
		Save->SaveGeneration = PreviousSaveGeneration;
		Save->CheckpointGeneration = PreviousCheckpointGeneration;
		LogMessage(TEXT("The checkpoint's EMS save succeeded, but its checkpoint record could not be written."), true);
		return false;
	}

	return true;
}

bool UEMSAutosaveSubsystem::UpgradeLegacyCheckpointRecord(const FString& Slot, const FString& HolderSlot, bool* bOutUpgraded)
{
	if (bOutUpgraded)
	{
		*bOutUpgraded = false;
	}
	UEMSObject* EMS = UEMSObject::Get(this);
	const FString& RecordFile = GetDefault<UEMSCheckpointSaveGame>()->SaveGameName;
	if (!EMS || !EMS->DoesCustomSaveExist(Slot, RecordFile))
	{
		return true;
	}
	UEMSCheckpointSaveGame* Save = ResolveCheckpointSave(Slot);
	if (!EMSCheckpoint::IsLoadableLegacyRecord(Save))
	{
		return true;
	}

	FEMSCheckpointRecord Upgraded;
	EMSCheckpoint::ResolveRecord(Save, FSavePaths::ValidateSaveName(HolderSlot.IsEmpty() ? Slot : HolderSlot), Upgraded);
	const FEMSCheckpointRecord Legacy = Save->LatestCheckpoint;
	const FGuid LegacySaveGeneration = Save->SaveGeneration;
	const FGuid LegacyCheckpointGeneration = Save->CheckpointGeneration;
	Save->LatestCheckpoint = Upgraded;
	Save->SaveGeneration.Invalidate();
	Save->CheckpointGeneration.Invalidate();
	if (!SaveCustomWithoutSlotInfoStamp(*EMS, Save))
	{
		Save->LatestCheckpoint = Legacy;
		Save->SaveGeneration = LegacySaveGeneration;
		Save->CheckpointGeneration = LegacyCheckpointGeneration;
		LogMessage(FString::Printf(TEXT("The 1.1 checkpoint record in %s could not be upgraded."), *Slot), true);
		return false;
	}
	if (bOutUpgraded)
	{
		*bOutUpgraded = true;
	}
	return true;
}

FString UEMSAutosaveSubsystem::FindOwnedCheckpointPath(const UEMSObject& EMS, const FString& Slot)
{
	const FString& RecordFile = GetDefault<UEMSCheckpointSaveGame>()->SaveGameName;
	if (Slot.IsEmpty() || !EMS.DoesCustomSaveExist(Slot, RecordFile))
	{
		return FString();
	}

	FEMSCheckpointRecord Record;
	if (!EMSCheckpoint::ResolveRecord(ResolveCheckpointSave(Slot), Slot, Record)
		|| !FSavePaths::ValidateSaveName(Record.SaveSlot).Equals(Slot, ESearchCase::IgnoreCase))
	{
		return FString();
	}
	return EMS.CustomSaveFile(RecordFile, Slot);
}

bool UEMSAutosaveSubsystem::BackUpCheckpointForReplacement(const FString& Slot, const FString& Path)
{
	// Deleting the primary lets the next checkpoint save keep this backup.
	if (UEMSPluginSettings::Get()->bAutoBackup && !BackUpSaveFileForReplacement(Path))
	{
		LogMessage(FString::Printf(TEXT("The checkpoint record in %s could not be backed up."), *Slot), true);
		return false;
	}
	return true;
}

bool UEMSAutosaveSubsystem::InvalidateCheckpointStoredIn(const FString& Slot, const bool bRefreshActors,
	const bool bMarkUnavailable, const bool bSkipBackup)
{
	UEMSObject* EMS = UEMSObject::Get(this);
	const FString ValidSlot = FSavePaths::ValidateSaveName(Slot);
	const FString Path = EMS ? FindOwnedCheckpointPath(*EMS, ValidSlot) : FString();
	if (Path.IsEmpty())
	{
		return true;
	}
	if (!bSkipBackup && !BackUpCheckpointForReplacement(ValidSlot, Path))
	{
		return false;
	}

	if (bMarkUnavailable)
	{
		SetSlotUnavailable(ValidSlot, true);
	}
	if (!DeleteCustomSaveFile(*EMS, ValidSlot, GetDefault<UEMSCheckpointSaveGame>()->SaveGameName))
	{
		LogMessage(FString::Printf(TEXT("The checkpoint record in %s could not be cleared."), *ValidSlot), true);
		return false;
	}
	if (bRefreshActors)
	{
		RefreshCheckpointActorsFromSaveData();
	}
	return true;
}

void UEMSAutosaveSubsystem::ClearCheckpointOverwrittenBy(const UEMSObject& EMS, const FExpectedActorsSavedEvent& Save)
{
	if (EMS.GetCurrentSaveUserName().Equals(Save.UserName, ESearchCase::IgnoreCase))
	{
		InvalidateCheckpointStoredIn(Save.SlotName, true);
		return;
	}

	// Switching users cleared EMS's custom-save cache. Operate on the original checkpoint file.
	if (!Save.CheckpointPath.IsEmpty())
	{
		const FFileContext CheckpointFile(0, Save.CheckpointPath);
		if (FSaveFileIntegrity::DoesSaveExist(CheckpointFile)
			&& BackUpCheckpointForReplacement(Save.SlotName, Save.CheckpointPath)
			&& !FSaveFileIntegrity::DeleteSaveFile(CheckpointFile))
		{
			LogMessage(FString::Printf(TEXT("The checkpoint record in %s could not be cleared."), *Save.SlotName), true);
		}
	}
}

UEMSCheckpointSaveGame* UEMSAutosaveSubsystem::ResolveCheckpointSave(const FString& SaveSlot)
{
	UEMSObject* EMS = UEMSObject::Get(this);
	if (!EMS)
	{
		return nullptr;
	}
	const FString ResolvedSlot = SaveSlot.IsEmpty() ? EMS->GetCurrentSaveGameName() : SaveSlot;
	const FString& RecordFile = GetDefault<UEMSCheckpointSaveGame>()->SaveGameName;
	// Internal addon metadata must never enter EMS's cached custom saves (where Save All Custom Saves
	// would write phantom slots, clobber backups, or fail on read-only backup slots).
	EMS->ClearCachedCustomSave(ResolvedSlot, RecordFile);
	return Cast<UEMSCheckpointSaveGame>(
		EMS->GetCustomSave(UEMSCheckpointSaveGame::StaticClass(), ResolvedSlot, FString(), false));
}

FEMSCheckpointRecord UEMSAutosaveSubsystem::GetCheckpointForSlot(const FString& SaveSlot)
{
	const UEMSObject* EMS = UEMSObject::Get(this);
	const FString Slot = FSavePaths::ValidateSaveName(SaveSlot);
	const FString& RecordFile = GetDefault<UEMSCheckpointSaveGame>()->SaveGameName;
	FEMSCheckpointRecord Record;
	if (EMS && !Slot.IsEmpty() && !IsSlotUnavailable(Slot) && EMS->DoesCustomSaveExist(Slot, RecordFile))
	{
		EMSCheckpoint::ResolveRecord(ResolveCheckpointSave(Slot), Slot, Record);
	}
	return Record;
}

bool UEMSAutosaveSubsystem::HasCheckpoint()
{
	return GetCurrentCheckpoint().IsValid();
}

FEMSCheckpointRecord UEMSAutosaveSubsystem::GetCurrentCheckpoint()
{
	UEMSObject* EMS = UEMSObject::Get(this);
	if (!EMS)
	{
		return FEMSCheckpointRecord();
	}

	const FString CurrentSlot = EMS->GetCurrentSaveGameName();
	const FEMSCheckpointRecord Current = GetCheckpointForSlot(CurrentSlot);
	if (!Current.IsValid())
	{
		return FEMSCheckpointRecord();
	}

	// A loaded backup of a checkpoint slot holds that checkpoint's own record, which names the primary.
	const FString RecordSlot = FSavePaths::ValidateSaveName(Current.SaveSlot);
	if (RecordSlot.Equals(CurrentSlot, ESearchCase::IgnoreCase)
		|| RecordSlot.Equals(GetPrimarySlotName(CurrentSlot), ESearchCase::IgnoreCase))
	{
		return EMS->DoesSaveSlotExist(CurrentSlot) ? Current : FEMSCheckpointRecord();
	}

	// Only while the checkpoint slot still exists and holds this checkpoint. A later checkpoint
	// sharing the slot, a deletion, or an overwrite that cleared it ends it for this progress.
	if (!EMS->DoesSaveSlotExist(RecordSlot))
	{
		return FEMSCheckpointRecord();
	}
	const FEMSCheckpointRecord Stored = GetCheckpointForSlot(RecordSlot);
	return Stored.IsValid() && Stored.HasSameActivation(Current) ? Current : FEMSCheckpointRecord();
}

void UEMSAutosaveSubsystem::PrepareCheckpointActorForLoad()
{
	if (!CheckpointBeingLoaded.IsValid() || !GetWorld())
	{
		return;
	}

	for (TActorIterator<AEMSCheckpoint> It(GetWorld()); It; ++It)
	{
		if (It->MatchesCheckpointRecord(CheckpointBeingLoaded))
		{
			// This happens before the EMS async load task is even created. The
			// restored pawn therefore cannot generate a checkpoint overlap while
			// EMS is applying its saved state.
			It->DisableTriggerForCheckpointLoad();
			return;
		}
	}
}

void UEMSAutosaveSubsystem::RefreshCheckpointActorAfterLoad(const bool bLoadSucceeded)
{
	if (!CheckpointBeingLoaded.IsValid() || !GetWorld())
	{
		return;
	}

	for (TActorIterator<AEMSCheckpoint> It(GetWorld()); It; ++It)
	{
		if (!It->MatchesCheckpointRecord(CheckpointBeingLoaded))
		{
			continue;
		}

		if (bLoadSucceeded)
		{
			// Mark the restored checkpoint current before collision comes back.
			It->MarkActivationCommitted();
			It->RestoreTriggerCollision();
		}
		else
		{
			// A failed load does not make matching checkpoint metadata disappear.
			// Keep collision disabled while that checkpoint is still the committed
			// checkpoint for this slot; restore it only when no such data remains.
			It->RefreshTriggerCollisionFromSaveData(this);
		}
		return;
	}
}

void UEMSAutosaveSubsystem::AddAutosaveBlocker(FName Blocker)
{
	if (!Blocker.IsNone())
	{
		AutosaveBlockers.Add(Blocker);
	}
}

void UEMSAutosaveSubsystem::RemoveAutosaveBlocker(FName Blocker)
{
	if (!Blocker.IsNone())
	{
		AutosaveBlockers.Remove(Blocker);
	}
	if (!IsAutosaveBlocked())
	{
		TryStartPendingSave();
	}
}

bool UEMSAutosaveSubsystem::LoadLastCheckpoint()
{
	UWorld* World = GetWorld();
	if (bIsShuttingDown
		|| bSaveActive
		|| IsSaveLoadInProgress()
		|| IsCheckpointLoadInProgress()
		|| PausedOperation != EEMSPausedOperation::None
		|| !World
		|| !EMSAddons::HasPersistenceAuthority(World->GetNetMode())
		|| ActiveLoadTask)
	{
		return false;
	}
	const UEMSAutosaveSettings* Settings = GetDefault<UEMSAutosaveSettings>();
	if (!Settings || !HasValidSaveDataFlags(Settings->SaveDataFlags))
	{
		LogMessage(TEXT("Load Last Checkpoint refused: no EMS save data groups are enabled."), true);
		return false;
	}
	UEMSObject* EMS = GetEMSObject();
	if (!EMS)
	{
		return false;
	}

	// A new explicit checkpoint load supersedes any late-stream placement left
	// behind by an earlier completed load.
	ClearCheckpointPlayerPlacement();

	const FEMSCheckpointRecord Current = GetCurrentCheckpoint();
	if (!Current.IsValid())
	{
		return false;
	}

	// The checkpoint slot must still hold this checkpoint. Another checkpoint
	// sharing its Checkpoint Slot Name may have saved over it since.
	// While a backup of the checkpoint slot is the current slot, that backup is reloaded.
	FString CheckpointSlot = FSavePaths::ValidateSaveName(Current.SaveSlot);
	if (const FString CurrentSlot = EMS->GetCurrentSaveGameName();
		!CurrentSlot.Equals(CheckpointSlot, ESearchCase::IgnoreCase)
		&& GetPrimarySlotName(CurrentSlot).Equals(CheckpointSlot, ESearchCase::IgnoreCase))
	{
		CheckpointSlot = CurrentSlot;
	}
	const FEMSCheckpointRecord Stored = EMS->DoesSaveSlotExist(CheckpointSlot)
		? GetCheckpointForSlot(CheckpointSlot)
		: FEMSCheckpointRecord();
	if (!Stored.IsValid() || !Stored.HasSameActivation(Current))
	{
		LogMessage(FString::Printf(TEXT("Load Last Checkpoint refused: slot %s no longer holds this checkpoint."), *CheckpointSlot), true);
		return false;
	}

	const FString TargetPackage = EMSAutosaveMapTravel::ResolveLevelPackage(Stored.World.ToString());
	if (TargetPackage.IsEmpty())
	{
		LogMessage(TEXT("Load Last Checkpoint refused because the saved map has conflicting redirects."), true);
		return false;
	}

	// EMS does not start a load while the game is paused. On the current map nothing travels
	// (which would end the pause), so refuse before the slot or session data change.
	const bool bSameWorld = EMSCheckpoint::IsSameWorld(World, Stored.World);
	if (FAsyncSaveHelpers::IsAsyncTaskActive(ESaveGameMode::MODE_All, false))
	{
		// A pause that stopped EMS streaming mid-task: a travelling load is accepted and starts once
		// that work has finished. On the current map a paused load is refused below in any case.
		return !bSameWorld && WaitForStreamingStuckByPause(EEMSPausedOperation::LoadLastCheckpoint, FString(), FText(), Stored);
	}
	if (bSameWorld && World->IsPaused())
	{
		LogMessage(TEXT("Load Last Checkpoint refused: EMS cannot load while the game is paused. Unpause the game first."), true);
		return false;
	}

	// Loading wins over queued helper work. A pending request represents state
	// from before the restore and must never run immediately after the checkpoint.
	if (PendingRequest.IsPending())
	{
		CancelPendingRequest(TEXT("Pending autosave canceled because a checkpoint load started."), false);
	}

	// The normal EMS switch: the checkpoint slot is read from disk. Clearing user data
	// drops this session's multi-level and streaming memory, which belongs to other progress.
	const FString PreviousSlot = EMS->GetCurrentSaveGameName();
	const FString User = EMS->GetCurrentSaveUserName();
	if (!PreviousSlot.Equals(CheckpointSlot, ESearchCase::IgnoreCase))
	{
		EMS->SetCurrentSaveGameName(CheckpointSlot);
		if (!EMS->GetCurrentSaveGameName().Equals(CheckpointSlot, ESearchCase::IgnoreCase))
		{
			LogMessage(FString::Printf(TEXT("Load Last Checkpoint could not make %s the current EMS slot."), *CheckpointSlot), true);
			return false;
		}
	}
	EMS->ClearUserData();
	SlotBeforeTravelLoad = PreviousSlot;
	CheckpointLoadSlot = CheckpointSlot;
	CheckpointLoadUser = User;
	CheckpointBeingLoaded = Stored;
	EMSAutosaveMapTravel::NormalizeReverseLevelRedirects();

	if (!bSameWorld)
	{
		bCheckpointLoadAfterTravel = true;
		UGameplayStatics::OpenLevel(this, FName(*TargetPackage), true);
		return true;
	}

	BeginCheckpointLoad(bRunningPausedOperation);
	return ActiveLoadTask != nullptr;
}

void UEMSAutosaveSubsystem::BeginCheckpointLoad(const bool bBroadcastSyncFailure)
{
	const bool bArrivedByTravel = bCheckpointLoadAfterTravel;
	const FString SlotBeforeLoad = SlotBeforeTravelLoad;
	bCheckpointLoadAfterTravel = false;
	SlotBeforeTravelLoad.Reset();
	const UEMSAutosaveSettings* Settings = GetDefault<UEMSAutosaveSettings>();
	UEMSObject* EMS = UEMSObject::Get(this);
	UWorld* World = GetWorld();
	if (!Settings
		|| !HasValidSaveDataFlags(Settings->SaveDataFlags)
		|| !CheckpointBeingLoaded.IsValid()
		|| !EMS
		|| !World
		|| !EMSAddons::HasPersistenceAuthority(World->GetNetMode()))
	{
		FailCheckpointLoad(TEXT("The last checkpoint could not be loaded because its state is invalid."), bBroadcastSyncFailure);
		return;
	}
	if (!IsCurrentSaveContext(EMS, CheckpointLoadSlot, CheckpointLoadUser))
	{
		FailCheckpointLoad(TEXT("Checkpoint loading was canceled because the current EMS user or slot changed."), bBroadcastSyncFailure);
		return;
	}

	EMS->AssignLevelName(World);
	PrepareCheckpointActorForLoad();

	// After cross-map travel, the destination map's BeginPlay may already have started an EMS
	// load of this checkpoint slot. Adopt it instead of failing a duplicate AsyncLoadActors call.
	if (bArrivedByTravel && IsGameLoadActive(FAsyncSaveHelpers::GetMode(Settings->SaveDataFlags)))
	{
		if (!AdoptRunningLoad())
		{
			FailCheckpointLoad(
				TEXT("An EMS load was already running after checkpoint travel, but it is not one load of the configured Save Data."),
				bBroadcastSyncFailure);
		}
		return;
	}

	ActiveLoadTask = UEMSAsyncLoadGame::AsyncLoadActors(this, Settings->SaveDataFlags, true);
	if (!ActiveLoadTask)
	{
		// On the current map the old progress is still running, so it stays current.
		if (!bArrivedByTravel)
		{
			SlotBeforeTravelLoad = SlotBeforeLoad;
			ReturnFromFailedTravel(CheckpointLoadSlot, CheckpointLoadUser);
		}
		FailCheckpointLoad(TEXT("The last checkpoint could not be loaded because EMS could not start a load operation."), bBroadcastSyncFailure);
		return;
	}
	// The same holds when EMS reports the load as failed; see HandleLoadFailed.
	SlotBeforeSameMapCheckpointLoad = bArrivedByTravel ? FString() : SlotBeforeLoad;
	bTrackedLoadFinishing = false;
	ActiveLoadTask->OnCompleted.AddUniqueDynamic(this, &UEMSAutosaveSubsystem::HandleLoadCompleted);
	ActiveLoadTask->OnFailed.AddUniqueDynamic(this, &UEMSAutosaveSubsystem::HandleLoadFailed);
	ActiveLoadTask->Activate();
}

void UEMSAutosaveSubsystem::HandleLoadCompleted()
{
	ReleaseActiveLoadTask();
	ReleaseAdoptedLoadTask();
	bTrackedLoadFinishing = false;
	SlotBeforeSameMapCheckpointLoad.Reset();
	if (!SaveBeingLoaded.IsEmpty())
	{
		CompleteSaveLoad();
		return;
	}

	if (!IsCurrentSaveContext(UEMSObject::Get(this), CheckpointLoadSlot, CheckpointLoadUser))
	{
		FailCheckpointLoad(TEXT("Checkpoint loading completed after the current EMS user or slot changed."));
		return;
	}

	// EMS has already restored the player state, including its saved transform.
	// Completion then hands off to the matching checkpoint actor, which places the
	// player at its trigger center on the delayed arm step and keeps the restored
	// rotation. The checkpoint actor is the restore point, so moving it in the level
	// also moves where a loaded checkpoint puts the player.
	CompleteCheckpointLoad();
}

void UEMSAutosaveSubsystem::HandleLoadFailed()
{
	ReleaseActiveLoadTask();
	ReleaseAdoptedLoadTask();
	bTrackedLoadFinishing = false;
	if (!SaveBeingLoaded.IsEmpty())
	{
		FailSaveLoad(TEXT("EMS failed to load the save."));
		return;
	}
	// On the current map the old progress is still running, so its slot becomes current again.
	// Otherwise later saves would carry the checkpoint slot's custom files into that progress.
	if (!SlotBeforeSameMapCheckpointLoad.IsEmpty())
	{
		SlotBeforeTravelLoad = SlotBeforeSameMapCheckpointLoad;
		ReturnFromFailedTravel(CheckpointLoadSlot, CheckpointLoadUser);
	}
	FailCheckpointLoad(TEXT("EMS failed to load the last checkpoint."));
}

void UEMSAutosaveSubsystem::HandleEMSPlayerLoaded(const APlayerController* LoadedPlayer)
{
	if (LoadedPlayer)
	{
		MarkSessionProgressCurrent();
		MarkCurrentSlotLoaded();
		CancelPendingRequestAfterEMSLoad();
	}
}

void UEMSAutosaveSubsystem::MarkCurrentSlotLoaded()
{
	if (const UEMSObject* EMS = GetEMSObject())
	{
		SessionLoadedUser = EMS->GetCurrentSaveUserName();
		SessionLoadedSlot = FSavePaths::ValidateSaveName(EMS->GetCurrentSaveGameName());
	}
}

bool UEMSAutosaveSubsystem::HasLoadedCurrentSlot() const
{
	const UEMSObject* EMS = GetEMSObject();
	if (!EMS || SessionLoadedSlot.IsEmpty())
	{
		return false;
	}
	return EMS->GetCurrentSaveUserName().Equals(SessionLoadedUser, ESearchCase::IgnoreCase)
		&& FSavePaths::ValidateSaveName(EMS->GetCurrentSaveGameName()).Equals(SessionLoadedSlot, ESearchCase::IgnoreCase);
}

UEMSObject* UEMSAutosaveSubsystem::GetEMSObject() const
{
	if (UGameInstance* GameInstance = GetGameInstance())
	{
		if (UEMSObject* EMS = GameInstance->GetSubsystem<UEMSObject>())
		{
			return EMS;
		}
	}
	return UEMSObject::Get(const_cast<UEMSAutosaveSubsystem*>(this));
}

void UEMSAutosaveSubsystem::ReleaseActiveLoadTask()
{
	if (ActiveLoadTask)
	{
		ActiveLoadTask->OnCompleted.RemoveDynamic(this, &UEMSAutosaveSubsystem::HandleLoadCompleted);
		ActiveLoadTask->OnFailed.RemoveDynamic(this, &UEMSAutosaveSubsystem::HandleLoadFailed);
		ActiveLoadTask = nullptr;
	}
}

void UEMSAutosaveSubsystem::ReleaseAdoptedLoadTask()
{
	if (UEMSAsyncLoadGame* Adopted = AdoptedLoadTask.Get())
	{
		Adopted->OnCompleted.RemoveDynamic(this, &UEMSAutosaveSubsystem::HandleLoadCompleted);
		Adopted->OnFailed.RemoveDynamic(this, &UEMSAutosaveSubsystem::HandleLoadFailed);
	}
	AdoptedLoadTask.Reset();
}

void UEMSAutosaveSubsystem::MarkSessionProgressCurrent()
{
	if (const UEMSObject* EMS = UEMSObject::Get(this))
	{
		MarkSessionProgress(EMS->GetCurrentSaveGameName(), EMS->GetCurrentSaveUserName());
	}
}

void UEMSAutosaveSubsystem::MarkSessionProgress(const FString& Slot, const FString& User)
{
	SessionProgressUser = User;
	SessionProgressProfile = GetSlotProfile(Slot);
	bReportedUnloadedProgressSkip = false;
}

bool UEMSAutosaveSubsystem::WouldOverwriteUnloadedProgress()
{
	const UEMSAutosaveSettings* Settings = GetDefault<UEMSAutosaveSettings>();
	const UEMSObject* EMS = UEMSObject::Get(this);
	if (!Settings || !Settings->bAutomaticSavesRequireLoadedProgress || !EMS)
	{
		return false;
	}
	const FString Profile = GetSaveProfile();
	if (Profile.IsEmpty()
		|| (Profile.Equals(SessionProgressProfile, ESearchCase::IgnoreCase)
			&& EMS->GetCurrentSaveUserName().Equals(SessionProgressUser, ESearchCase::IgnoreCase)))
	{
		return false;
	}
	// Saved progress exists that this session has neither loaded nor written. An automatic
	// save now would store the freshly opened map as the newest save of that profile.
	// An unavailable (incomplete/crashed) current slot is hidden from menus and refused by Load Save;
	// if no other valid save exists in the profile, allow automatic saves to recover it.
	const FString CurrentSlot = EMS->GetCurrentSaveGameName();
	return (!IsSlotUnavailable(CurrentSlot) && EMS->DoesSaveSlotExist(CurrentSlot)) || !GetSaveSlots().IsEmpty();
}

void UEMSAutosaveSubsystem::HandleEMSLevelLoaded(const TArray<TSoftObjectPtr<AActor>>& LoadedActors)
{
	// Keep automatic saves blocked after World Partition's automatic startup Level load
	// (even when the slot has no Player.sav), and whenever the slot still has unloaded Player data.
	const UEMSObject* EMS = UEMSObject::Get(this);
	const UEMSAutosaveSettings* Settings = GetDefault<UEMSAutosaveSettings>();
	if (IsWaitingForWorldPartitionStartup(EMS) && !IsSaveLoadInProgress() && !IsCheckpointLoadInProgress())
	{
		return;
	}
	const bool bAwaitingPlayerLoad = EMS
		&& (!Settings || EMSFLAG::IsPlayer(Settings->SaveDataFlags))
		&& FSaveFileIntegrity::DoesSaveExist(FFileContext(0, EMS->PlayerSaveFile()));
	if (!bAwaitingPlayerLoad)
	{
		MarkSessionProgressCurrent();
		MarkCurrentSlotLoaded();
		if (!IsSaveLoadInProgress() && !IsCheckpointLoadInProgress())
		{
			RefreshCheckpointActorsFromSaveData();
		}
	}
	CancelPendingRequestAfterEMSLoad();
}

void UEMSAutosaveSubsystem::CheckTrackedLoadTask(const UWorld* World)
{
	const bool bTrackingLoad = (!bSaveLoadAfterTravel && !SaveBeingLoaded.IsEmpty())
		|| (!bCheckpointLoadAfterTravel && CheckpointBeingLoaded.IsValid());
	if (!bTrackingLoad)
	{
		bTrackedLoadFinishing = false;
		return;
	}

	UEMSAsyncLoadGame* TrackedTask = ActiveLoadTask ? ActiveLoadTask.Get() : AdoptedLoadTask.Get();
	if (!TrackedTask)
	{
		// An adopted load was destroyed and collected without delivering a result.
		bTrackedLoadFinishing = false;
		HandleLoadFailed();
		return;
	}
	if (TrackedTask->IsActive())
	{
		bTrackedLoadFinishing = false;
		return;
	}
	if (!World->GetTimerManager().HasBeenTickedThisFrame())
	{
		return;
	}
	// EMS clears bIsActive one timer tick before broadcasting OnCompleted/OnFailed.
	// Surviving past that next timer tick means the task was ForceDestroy()-ed silently
	// (for example, EMS::WorldPartitionSaveLevel aborting an initial WP load on cell unload).
	if (bTrackedLoadFinishing)
	{
		bTrackedLoadFinishing = false;
		LogMessage(TEXT("The EMS load task ended without reporting completion (for example, canceled by World Partition streaming)."), true);
		HandleLoadFailed();
		return;
	}
	bTrackedLoadFinishing = true;
}

void UEMSAutosaveSubsystem::ObserveDirectEMSSaves(UWorld* World, ELevelTick, float)
{
	if (bIsShuttingDown || !World || World != GetWorld() || !EMSAddons::HasPersistenceAuthority(World->GetNetMode()))
	{
		return;
	}

	CheckTrackedLoadTask(World);

	const bool bTimersTicked = World->GetTimerManager().HasBeenTickedThisFrame();
	ObservedDirectSaves.RemoveAllSwap([bTimersTicked](FObservedDirectSave& Save)
	{
		const UEMSAsyncSaveGame* Task = Save.Task.Get();
		if (!Task)
		{
			return true;
		}
		// EMS delivers completion on the next timer tick. Memory-only streaming
		// saves never broadcast OnActorsSaved and expire here after that tick.
		if (Task->IsActive() || !bTimersTicked)
		{
			return false;
		}
		const bool bExpired = Save.bFinishing;
		Save.bFinishing = true;
		return bExpired;
	});

	TArray<UEMSAsyncSaveGame*, TInlineAllocator<2>> NewTasks;
	ForEachObjectOfClass(UEMSAsyncSaveGame::StaticClass(), [&](UObject* Object)
	{
		UEMSAsyncSaveGame* Task = CastChecked<UEMSAsyncSaveGame>(Object);
		if (Task != ActiveSaveTask && Task->IsActive() && Task->GetWorld() == World
			&& !ObservedDirectSaves.ContainsByPredicate([Task](const FObservedDirectSave& Save) { return Save.Task == Task; }))
		{
			NewTasks.Add(Task);
		}
	});
	UEMSObject* EMS = NewTasks.IsEmpty() ? nullptr : UEMSObject::Get(this);
	if (!EMS)
	{
		return;
	}

	// EMS locks selection while a task is active. It releases that lock before
	// the node's Completed callback, and the global result only carries the mode.
	const FString Slot = FSavePaths::ValidateSaveName(EMS->GetCurrentSaveGameName());
	if (FSavePaths::IsBackupSavePath(Slot) || IsBackupSaveUserSelected(EMS))
	{
		return;
	}
	const FString User = EMS->GetCurrentSaveUserName();
	const FString CheckpointPath = FindOwnedCheckpointPath(*EMS, Slot);
	for (UEMSAsyncSaveGame* Task : NewTasks)
	{
		FObservedDirectSave& Save = ObservedDirectSaves.AddDefaulted_GetRef();
		Save.Task = Task;
		Save.Result.SlotName = Slot;
		Save.Result.UserName = User;
		Save.Result.CheckpointPath = CheckpointPath;
	}
}

UEMSAutosaveSubsystem::FExpectedActorsSavedEvent UEMSAutosaveSubsystem::TakeCompletedDirectSave(ESaveGameMode Mode)
{
	const int32 Index = ObservedDirectSaves.IndexOfByPredicate([Mode](const FObservedDirectSave& Save)
	{
		const UEMSAsyncSaveGame* Task = Save.Task.Get();
		return Task && !Task->IsActive() && Task->Mode == Mode;
	});
	if (Index == INDEX_NONE)
	{
		return {};
	}

	FExpectedActorsSavedEvent Result = MoveTemp(ObservedDirectSaves[Index].Result);
	ObservedDirectSaves.RemoveAtSwap(Index);
	return Result;
}

void UEMSAutosaveSubsystem::HandleEMSActorsSaved(ESaveGameMode Mode, bool bSuccess)
{
	const bool bAddonSave = !ExpectedActorsSavedEvents.IsEmpty();
	const FExpectedActorsSavedEvent Saved = bAddonSave ? ExpectedActorsSavedEvents.Pop() : TakeCompletedDirectSave(Mode);

	UWorld* World = GetWorld();
	if (!World || !EMSAddons::HasPersistenceAuthority(World->GetNetMode()))
	{
		return;
	}

	UEMSObject* EMS = UEMSObject::Get(this);
	if (!EMS || !bSuccess || Saved.bFailedAddonSave || Saved.SlotName.IsEmpty())
	{
		TryStartPendingSave();
		return;
	}

	if (!bAddonSave)
	{
		ClearJournalCompletedBy(Saved, Mode);
		LastSuccessfulSaveSeconds = FPlatformTime::Seconds();
		MarkSessionProgress(Saved.SlotName, Saved.UserName);
	}

	if (!Saved.bIgnoreCheckpointClear)
	{
		// A later save supersedes a player placement still waiting for the checkpoint to stream in.
		if (CheckpointAwaitingPlayerPlacement.IsValid()
			&& IsCurrentSaveContext(EMS, Saved.SlotName, Saved.UserName))
		{
			ClearCheckpointPlayerPlacement();
		}
		ClearCheckpointOverwrittenBy(*EMS, Saved);
	}
	TryStartPendingSave();
}

void UEMSAutosaveSubsystem::ClearCheckpointPlayerPlacement()
{
	CheckpointAwaitingPlayerPlacement = FEMSCheckpointRecord();
	CheckpointLoadSlot.Reset();
	CheckpointLoadUser.Reset();
}

bool UEMSAutosaveSubsystem::ConsumeCheckpointPlayerPlacement(const AEMSCheckpoint* Checkpoint)
{
	if (!Checkpoint || !CheckpointAwaitingPlayerPlacement.IsValid())
	{
		return false;
	}

	// The handoff belongs to the original EMS user and slot until it is consumed.
	if (const UEMSObject* EMS = UEMSObject::Get(this);
		EMS && !IsCurrentSaveContext(EMS, CheckpointLoadSlot, CheckpointLoadUser))
	{
		ClearCheckpointPlayerPlacement();
		return false;
	}

	if (!Checkpoint->MatchesCheckpointRecord(CheckpointAwaitingPlayerPlacement))
	{
		return false;
	}

	// One shot. The same checkpoint streaming out and back in later must not
	// teleport the player a second time.
	ClearCheckpointPlayerPlacement();
	return true;
}

void UEMSAutosaveSubsystem::CompleteCheckpointLoad()
{
	const FEMSCheckpointRecord LoadedCheckpoint = CheckpointBeingLoaded;

	// Recorded before the broadcast. A checkpoint that is already loaded claims
	// this during RefreshCheckpointActorAfterLoad or its On Checkpoint Loaded
	// handler; one that streams in later claims it from Begin Play.
	CheckpointAwaitingPlayerPlacement = LoadedCheckpoint;
	MarkSessionProgressCurrent();
	MarkCurrentSlotLoaded();

	RefreshCheckpointActorAfterLoad(true);
	CheckpointBeingLoaded = FEMSCheckpointRecord();
	// Keep CheckpointLoadSlot until the matching checkpoint consumes the
	// one-shot placement. It also binds a late-stream handoff to its save slot.
	bCheckpointLoadAfterTravel = false;
	OnCheckpointLoaded.Broadcast(LoadedCheckpoint);
}

void UEMSAutosaveSubsystem::FailCheckpointLoad(const FString& Message, const bool bBroadcastFailure)
{
	const FEMSCheckpointRecord FailedCheckpoint = CheckpointBeingLoaded;
	RefreshCheckpointActorAfterLoad(false);
	ReleaseActiveLoadTask();
	ReleaseAdoptedLoadTask();
	bTrackedLoadFinishing = false;
	CheckpointBeingLoaded = FEMSCheckpointRecord();
	ClearCheckpointPlayerPlacement();
	bCheckpointLoadAfterTravel = false;
	SlotBeforeTravelLoad.Reset();
	SlotBeforeSameMapCheckpointLoad.Reset();
	LogMessage(Message, true);
	if (bBroadcastFailure && FailedCheckpoint.IsValid())
	{
		bPausedOperationFailureReported |= bRunningPausedOperation;
		OnCheckpointLoadFailed.Broadcast(FailedCheckpoint);
	}
}

void UEMSAutosaveSubsystem::HandlePostLoadMap(UWorld* LoadedWorld)
{
	if (bIsShuttingDown || !LoadedWorld || !LoadedWorld->IsGameWorld() || LoadedWorld->GetGameInstance() != GetGameInstance())
	{
		return;
	}
	ConfigureWorldTimers(LoadedWorld);
	if (bSaveLoadAfterTravel)
	{
		BeginSaveLoad(LoadedWorld);
		return;
	}
	if (bCheckpointLoadAfterTravel)
	{
		if (!IsCurrentSaveContext(UEMSObject::Get(this), CheckpointLoadSlot, CheckpointLoadUser))
		{
			FailCheckpointLoad(TEXT("Checkpoint travel completed after the current EMS user or slot changed."));
		}
		else if (EMSCheckpoint::IsSameWorld(LoadedWorld, CheckpointBeingLoaded.World))
		{
			BeginCheckpointLoad();
		}
		else
		{
			FailCheckpointLoad(TEXT("Checkpoint travel completed in a world that does not match the checkpoint record."));
		}
		return;
	}
	TryStartPendingSave();
}

void UEMSAutosaveSubsystem::HandleWorldCleanup(
	UWorld* World,
	bool bSessionEnded,
	bool bCleanupResources)
{
	if (!World || !World->IsGameWorld() || World->GetGameInstance() != GetGameInstance())
	{
		return;
	}

	World->GetTimerManager().ClearAllTimersForObject(this);
	ObservedDirectSaves.Reset();
	CancelPausedOperation(TEXT("The save or load requested while paused was canceled because its world was cleaned up."));
	AutosaveBlockers.Empty();
	SlotBeforeSameMapCheckpointLoad.Reset();

	// A completed load may still be waiting for its checkpoint cell to appear.
	// Leaving this world ends that placement request. During checkpoint travel
	// the handoff does not exist yet, so CheckpointLoadSlot is preserved below.
	if (CheckpointAwaitingPlayerPlacement.IsValid())
	{
		ClearCheckpointPlayerPlacement();
	}

	if (bSaveActive || ActiveSaveTask)
	{
		const FName InterruptedReason = ActiveReason;
		const FString InterruptedSlot = ActiveSaveSlot;
		const FString PreviousSlot = ActivePreviousSlot;
		const TWeakObjectPtr<AEMSCheckpoint> InterruptedActor = ActiveCheckpointActor;
		if (ActiveSaveTask)
		{
			ActiveSaveTask->OnCompleted.RemoveDynamic(this, &UEMSAutosaveSubsystem::HandleSaveCompleted);
			ActiveSaveTask->OnFailed.RemoveDynamic(this, &UEMSAutosaveSubsystem::HandleSaveFailed);
		}
		// The interrupted slot may hold a partial save. Continue from the last complete one.
		// If EMS still runs the task and refuses, the journal stays for the next start.
		// The slot is kept, never deleted: EMS reports a save's result one tick after it
		// has written everything, on this world's timer, so a save that finished in the
		// frame this world was torn down never reports at all and may well be complete.
		ResetActiveSaveState(ReturnToPreviousSlot(PreviousSlot, InterruptedSlot, EEMSSlotSwitch::LeaveWorld));
		if (InterruptedActor.IsValid())
		{
			InterruptedActor->MarkActivationFailed();
		}
		if (!InterruptedReason.IsNone())
		{
			bPausedOperationFailureReported |= bRunningPausedOperation;
			OnAutosaveFailed.Broadcast(InterruptedReason);
		}
		LogMessage(TEXT("Autosave state was cleared because its world was cleaned up before the EMS task completed."), true);
	}

	if (PendingRequest.IsPending())
	{
		CancelPendingRequest(TEXT("Pending autosave canceled because its world was cleaned up."), true);
	}

	ReleaseActiveLoadTask();
	ReleaseAdoptedLoadTask();
	bTrackedLoadFinishing = false;
	if (!bCheckpointLoadAfterTravel && CheckpointBeingLoaded.IsValid())
	{
		const FEMSCheckpointRecord InterruptedCheckpoint = CheckpointBeingLoaded;
		CheckpointBeingLoaded = FEMSCheckpointRecord();
		ClearCheckpointPlayerPlacement();
		bPausedOperationFailureReported |= bRunningPausedOperation;
		OnCheckpointLoadFailed.Broadcast(InterruptedCheckpoint);
		LogMessage(TEXT("Checkpoint loading was interrupted by world cleanup."), true);
	}

	// Leaving the world on the way to the save's map is expected. Losing the
	// world while its load is running is not.
	if (!bSaveLoadAfterTravel && !SaveBeingLoaded.IsEmpty())
	{
		FailSaveLoad(TEXT("Save loading was interrupted by world cleanup."));
	}
}

void UEMSAutosaveSubsystem::ConfigureWorldTimers(UWorld* World)
{
	if (!World || !EMSAddons::HasPersistenceAuthority(World->GetNetMode()))
	{
		return;
	}
	const UEMSAutosaveSettings* Settings = GetDefault<UEMSAutosaveSettings>();
	if (!Settings)
	{
		return;
	}

	World->GetTimerManager().ClearTimer(PeriodicTimer);
	World->GetTimerManager().ClearTimer(MapLoadTimer);
	MapLoadAutosaveWaitStartSeconds = -1.0;
	// Menu and loading maps never save, so their automatic triggers are not armed at all.
	if (Settings->IsMapExcluded(World))
	{
		return;
	}
	const float PeriodicInterval = ResolvePeriodicAutosaveInterval();
	if (Settings->bEnableAutosave && PeriodicInterval > 0.0f)
	{
		World->GetTimerManager().SetTimer(PeriodicTimer, this, &UEMSAutosaveSubsystem::HandlePeriodicAutosave, PeriodicInterval, true);
	}
	if (Settings->bEnableAutosave
		&& Settings->bAutosaveAfterMapLoad
		&& !bCheckpointLoadAfterTravel
		&& !bSaveLoadAfterTravel)
	{
		World->GetTimerManager().SetTimer(MapLoadTimer, this, &UEMSAutosaveSubsystem::HandleMapLoadAutosave, FMath::Max(0.01f, Settings->MapLoadAutosaveDelay), false);
	}
}

void UEMSAutosaveSubsystem::HandlePeriodicAutosave()
{
	if (WouldOverwriteUnloadedProgress())
	{
		if (!bReportedUnloadedProgressSkip)
		{
			bReportedUnloadedProgressSkip = true;
			LogMessage(TEXT("Periodic autosave skipped: this profile has saved progress that has not been loaded in this session. It resumes after the first load or save. See Automatic Saves Require Loaded Progress."), true);
		}
		return;
	}
	RequestAutosave(PeriodicAutosaveReason);
}

void UEMSAutosaveSubsystem::HandleMapLoadAutosave()
{
	UWorld* World = GetWorld();
	if (bIsShuttingDown
		|| IsCheckpointLoadInProgress()
		|| IsSaveLoadInProgress()
		|| !World
		|| !World->IsGameWorld()
		|| World->bIsTearingDown
		|| !EMSAddons::HasPersistenceAuthority(World->GetNetMode()))
	{
		return;
	}

	if (FAsyncSaveHelpers::IsAsyncLoadTaskActive(ESaveGameMode::MODE_All, false))
	{
		World->GetTimerManager().SetTimer(
			MapLoadTimer,
			this,
			&UEMSAutosaveSubsystem::HandleMapLoadAutosave,
			MapLoadAutosaveRetryDelay,
			false);
		return;
	}

	// The game's own load usually starts within Begin Play, but may be a few frames or a
	// menu choice away. Wait for it briefly instead of saving the unloaded map over it.
	if (WouldOverwriteUnloadedProgress())
	{
		const double Now = FPlatformTime::Seconds();
		if (MapLoadAutosaveWaitStartSeconds < 0.0)
		{
			MapLoadAutosaveWaitStartSeconds = Now;
		}
		if (Now - MapLoadAutosaveWaitStartSeconds < MaxUnloadedProgressWaitSeconds)
		{
			World->GetTimerManager().SetTimer(
				MapLoadTimer,
				this,
				&UEMSAutosaveSubsystem::HandleMapLoadAutosave,
				UnloadedProgressRetryDelay,
				false);
			return;
		}
		MapLoadAutosaveWaitStartSeconds = -1.0;
		LogMessage(TEXT("Autosave After Map Load skipped: this profile has saved progress that has not been loaded in this session. See Automatic Saves Require Loaded Progress."), true);
		return;
	}
	MapLoadAutosaveWaitStartSeconds = -1.0;

	RequestAutosave(MapLoadAutosaveReason);
}

void UEMSAutosaveSubsystem::LogMessage(const FString& Message, const bool bWarning) const
{
	if (bWarning)
	{
		UE_LOG(LogEMSAddonsAutosave, Warning, TEXT("%s"), *Message);
	}
	else
	{
		UE_LOG(LogEMSAddonsAutosave, Log, TEXT("%s"), *Message);
	}
}
