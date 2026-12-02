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
#include "EMSSaveSlotMetadata.h"
#include "EMSVersion.h"
#include "Containers/Ticker.h"
#include "Engine/Engine.h"
#include "Engine/GameInstance.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "HAL/PlatformTime.h"
#include "Kismet/GameplayStatics.h"
#include "TimerManager.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectHash.h"
#include "UObject/UObjectIterator.h"

namespace EMSAutosaveSubsystemPrivate
{
	const FName DefaultAutosaveReason(TEXT("Autosave"));
	const FName CheckpointAutosaveReason(TEXT("Checkpoint"));
	const FName PeriodicAutosaveReason(TEXT("Periodic"));
	const FName MapLoadAutosaveReason(TEXT("MapLoad"));
	constexpr float MapLoadAutosaveRetryDelay = 0.1f;
	constexpr double MaxUnloadedProgressWaitSeconds = 10.0;
	constexpr float UnloadedProgressRetryDelay = 0.25f;
	constexpr float TaskWatchIntervalSeconds = 0.1f;

	bool IsWaitingForWorldPartitionStartup(const UEMSObject* EMS)
	{
		return EMS && EMS->AutoSaveLoadWorldPartition()
			&& !UEMSObject::SkipInitialWorldPartitionLoad() && !EMS->WorldPartitionLoadComplete();
	}
}

void UEMSAutosaveSubsystem::Initialize(FSubsystemCollectionBase& Collection)
{
	Super::Initialize(Collection);
	Collection.InitializeDependency<UEMSObject>();
	EMSAutosaveMapTravel::NormalizeReverseLevelRedirects();
	bIsShuttingDown = false;

	FWorldDelegates::OnPreWorldInitialization.AddUObject(this, &UEMSAutosaveSubsystem::HandlePreWorldInit);
	FCoreUObjectDelegates::PostLoadMapWithWorld.AddUObject(this, &UEMSAutosaveSubsystem::HandlePostLoadMap);
	FWorldDelegates::OnWorldCleanup.AddUObject(this, &UEMSAutosaveSubsystem::HandleWorldCleanup);
	FWorldDelegates::OnPostWorldCleanup.AddUObject(this, &UEMSAutosaveSubsystem::HandlePostWorldCleanup);
	FWorldDelegates::OnWorldTickEnd.AddUObject(this, &UEMSAutosaveSubsystem::ObserveDirectEMSSaves);
	if (GEngine)
	{
		GEngine->OnTravelFailure().AddUObject(this, &UEMSAutosaveSubsystem::HandleTravelFailure);
	}

	if (UEMSObject* EMS = GetEMSObject())
	{
		EMS->OnPlayerLoaded.AddUniqueDynamic(this, &UEMSAutosaveSubsystem::HandleEMSPlayerLoaded);
		EMS->OnLevelLoaded.AddUniqueDynamic(this, &UEMSAutosaveSubsystem::HandleEMSLevelLoaded);
		EMS->OnActorsSaved.AddUniqueDynamic(this, &UEMSAutosaveSubsystem::HandleEMSActorsSaved);
	}

	if (UWorld* World = GetWorld())
	{
		ConfigureWorldTimers(World);
	}
}

void UEMSAutosaveSubsystem::Deinitialize()
{
	bIsShuttingDown = true;
	FWorldDelegates::OnPreWorldInitialization.RemoveAll(this);
	FCoreUObjectDelegates::PostLoadMapWithWorld.RemoveAll(this);
	FWorldDelegates::OnWorldCleanup.RemoveAll(this);
	FWorldDelegates::OnPostWorldCleanup.RemoveAll(this);
	FWorldDelegates::OnWorldTickEnd.RemoveAll(this);
	if (GEngine)
	{
		GEngine->OnTravelFailure().RemoveAll(this);
	}

	if (UEMSObject* EMS = GetEMSObject())
	{
		EMS->OnPlayerLoaded.RemoveDynamic(this, &UEMSAutosaveSubsystem::HandleEMSPlayerLoaded);
		EMS->OnLevelLoaded.RemoveDynamic(this, &UEMSAutosaveSubsystem::HandleEMSLevelLoaded);
		EMS->OnActorsSaved.RemoveDynamic(this, &UEMSAutosaveSubsystem::HandleEMSActorsSaved);
	}

	if (UWorld* World = GetWorld())
	{
		World->GetTimerManager().ClearAllTimersForObject(this);
	}
	if (PendingCheckpointActor.IsValid())
	{
		PendingCheckpointActor->MarkActivationFailed();
	}
	if (Op.CheckpointActor.IsValid())
	{
		Op.CheckpointActor->MarkActivationFailed();
	}

	const bool bWasSaving = Op.IsSaving();
	const FString PreviousSlot = Op.PreviousSlot;
	const FString TargetSlot = Op.TargetSlot;
	const FString SaveUser = Op.SaveUser;
	TArray<FSaveFileSnapshot> TargetFilesBeforeSave = MoveTemp(Op.TargetFilesBeforeSave);

	StopActiveTasks();
	ClearActiveOperation();
	if (bWasSaving)
	{
		RollbackFailedSave(PreviousSlot, TargetSlot, SaveUser, MoveTemp(TargetFilesBeforeSave));
	}
	FlushPendingRollbacks(/*bIgnoreRetryBackoff=*/true);

	AutosaveBlockers.Empty();
	ObservedDirectSaves.Reset();
	PendingRollbacks.Reset();
	PendingRequest.Reset();
	PendingCheckpointActor.Reset();
	ClearCheckpointPlayerPlacement();
	IgnoredAddonActorsSavedCount = 0;
	bReportedUnloadedProgressSkip = false;
	Super::Deinitialize();
}

void UEMSAutosaveSubsystem::ClearActiveOperation(const EEMSOperationKind NextKind)
{
	if (UWorld* World = GetWorld())
	{
		World->GetTimerManager().ClearTimer(TaskWatchTimer);
	}
	if (ActiveSaveTask)
	{
		ActiveSaveTask->OnCompleted.RemoveDynamic(this, &UEMSAutosaveSubsystem::HandleSaveCompleted);
		ActiveSaveTask->OnFailed.RemoveDynamic(this, &UEMSAutosaveSubsystem::HandleSaveFailed);
		ActiveSaveTask = nullptr;
	}
	if (ActiveLoadTask)
	{
		ActiveLoadTask->OnCompleted.RemoveDynamic(this, &UEMSAutosaveSubsystem::HandleLoadCompleted);
		ActiveLoadTask->OnFailed.RemoveDynamic(this, &UEMSAutosaveSubsystem::HandleLoadFailed);
		ActiveLoadTask = nullptr;
	}
	Op.Reset();
	Op.Kind = NextKind;
}

void UEMSAutosaveSubsystem::StopActiveTasks()
{
	if (ActiveSaveTask)
	{
		UEMSAsyncSaveGame* SaveTask = ActiveSaveTask;
		SaveTask->OnCompleted.RemoveDynamic(this, &UEMSAutosaveSubsystem::HandleSaveCompleted);
		SaveTask->OnFailed.RemoveDynamic(this, &UEMSAutosaveSubsystem::HandleSaveFailed);
		ActiveSaveTask = nullptr;
		// UEMSAutosaveSubsystem binds cleanup after UEMSObject, so UE's LIFO broadcast reaches us
		// before UEMSObject destroys tasks. Stop our task first so EMS accepts slot switches now.
		if (SaveTask->IsActive())
		{
			SaveTask->ForceDestroy();
		}
		else
		{
			if (UEMSObject* EMS = GetEMSObject())
			{
				EMS->GetTimerManager().ClearAllTimersForObject(SaveTask);
			}
			SaveTask->SetReadyToDestroy();
		}
	}

	if (ActiveLoadTask)
	{
		UEMSAsyncLoadGame* LoadTask = ActiveLoadTask;
		LoadTask->OnCompleted.RemoveDynamic(this, &UEMSAutosaveSubsystem::HandleLoadCompleted);
		LoadTask->OnFailed.RemoveDynamic(this, &UEMSAutosaveSubsystem::HandleLoadFailed);
		ActiveLoadTask = nullptr;
		LoadTask->ForceDestroy();
	}
}

bool UEMSAutosaveSubsystem::RequestAutosave(FName Reason, FText DisplayName)
{
	FlushPendingRollbacks();

	const UEMSAutosaveSettings* Settings = GetDefault<UEMSAutosaveSettings>();
	if (!Settings
		|| !Settings->bEnableAutosave
		|| bIsShuttingDown
		|| Op.IsCheckpointLoad()
		|| Op.IsSaveLoad()
		|| IsProgressLoadActive())
	{
		return false;
	}

	UWorld* World = GetWorld();
	UEMSObject* EMS = GetEMSObject();
	if (!World
		|| !World->IsGameWorld()
		|| World->bIsTearingDown
		|| !EMSAddons::HasPersistenceAuthority(World->GetNetMode())
		|| !EMS
		|| IsSavingExcludedOn(World, TEXT("Request Autosave")))
	{
		return false;
	}

	if (IsBackupSaveUserSelected(EMS) || IsReservedSlotName(EMS->GetCurrentSaveGameName()))
	{
		LogMessage(TEXT("Request Autosave refused: the current EMS user or slot is a read-only backup or reserved slot."), true);
		return false;
	}

	const FString Profile = GetSaveProfile();
	return !Profile.IsEmpty()
		&& QueueRequest(
			Reason.IsNone() ? EMSAutosaveSubsystemPrivate::DefaultAutosaveReason : Reason,
			Profile,
			nullptr,
			nullptr,
			DisplayName.IsEmptyOrWhitespace() ? AutosaveDisplayName : DisplayName);
}

bool UEMSAutosaveSubsystem::ActivateCheckpoint(AEMSCheckpoint* Checkpoint)
{
	FlushPendingRollbacks();

	UWorld* World = GetWorld();
	if (bIsShuttingDown
		|| Op.IsCheckpointLoad()
		|| Op.IsSaveLoad()
		|| IsProgressLoadActive()
		|| !World
		|| !World->IsGameWorld()
		|| World->bIsTearingDown
		|| !IsValid(Checkpoint)
		|| Checkpoint->IsActivationPending()
		|| !EMSAddons::HasPersistenceAuthority(Checkpoint)
		|| Checkpoint->GetWorld() != World
		|| !Checkpoint->CheckpointId.IsValid())
	{
		return false;
	}
	if (IsSavingExcludedOn(World, TEXT("Checkpoint activation")))
	{
		return false;
	}
	if (!Checkpoint->HasUniqueCheckpointId())
	{
		LogMessage(FString::Printf(
			TEXT("Checkpoint activation rejected because ID %s is duplicated. Actor=%s"),
			*Checkpoint->CheckpointId.ToString(),
			*Checkpoint->GetPathName()), true);
		return false;
	}

	UEMSObject* EMS = GetEMSObject();
	const FString Profile = GetSaveProfile();
	if (!EMS || Profile.IsEmpty())
	{
		return false;
	}

	FEMSCheckpointRecord Record;
	Record.CheckpointId = Checkpoint->CheckpointId;
	Record.DisplayName = Checkpoint->DisplayName;
	Record.World = EMSCheckpoint::GetWorldAssetPath(Checkpoint->GetWorld());
	Record.ActivatedAt = FDateTime::UtcNow();
	Record.SaveSlot = ResolveSaveSlotTarget(MakeCheckpointSlotName(Profile, Checkpoint->CheckpointSlotName));
	if (!Record.IsValid() || !CanWriteAddonSave(Record.SaveSlot, TEXT("Checkpoint activation")))
	{
		return false;
	}

	Checkpoint->MarkActivationPending();

	// Re-entering the already-committed current checkpoint does not save again unless forced (Reset or repeatable).
	const FEMSCheckpointRecord Existing = GetCurrentCheckpoint();
	if (Existing.IsValid()
		&& Checkpoint->MatchesCheckpointRecord(Existing)
		&& EMS->DoesSaveSlotExist(Existing.SaveSlot)
		&& !Checkpoint->bForceSaveNextActivation)
	{
		if (Checkpoint->bTriggerOnce)
		{
			Checkpoint->MarkActivationCommitted();
			return false;
		}

		Checkpoint->MarkActivationCommitted();
		const TWeakObjectPtr<AEMSCheckpoint> WeakCheckpoint(Checkpoint);
		OnCheckpointActivated.Broadcast(Existing);
		if (WeakCheckpoint.IsValid())
		{
			WeakCheckpoint->OnCheckpointActivated.Broadcast();
		}
		return true;
	}

	// Queue first so OnCheckpointActivated always fires before OnAutosaveStarted.
	const TWeakObjectPtr<AEMSCheckpoint> WeakCheckpoint(Checkpoint);
	{
		TGuardValue<int32> DeferStart(DeferPendingSaveStartDepth, DeferPendingSaveStartDepth + 1);
		if (!EnqueueRequest(EMSAutosaveSubsystemPrivate::CheckpointAutosaveReason, Profile, &Record, Checkpoint))
		{
			Checkpoint->MarkActivationFailed();
			return false;
		}
		// Only broadcast activation if a re-entrant OnAutosaveFailed listener did not cancel or supersede it.
		if (WeakCheckpoint.IsValid() && PendingCheckpointActor.Get() == Checkpoint)
		{
			OnCheckpointActivated.Broadcast(Record);
			if (WeakCheckpoint.IsValid())
			{
				WeakCheckpoint->OnCheckpointActivated.Broadcast();
			}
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
	if (Op.CheckpointActor.Get() == Checkpoint)
	{
		Op.CheckpointActor.Reset();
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
	const UEMSObject* EMS = GetEMSObject();
	if (!EMS || Profile.IsEmpty() || (CheckpointRecord && !IsValid(CheckpointActor)))
	{
		return false;
	}

	FName CanceledReason;
	if (PendingRequest.IsPending()
		&& (!PendingRequest.IsForSlot(Profile)
			|| !PendingRequest.IsForUser(EMS->GetCurrentSaveUserName())
			|| (CheckpointRecord && PendingRequest.IsCheckpoint() && PendingCheckpointActor.Get() != CheckpointActor)))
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
	if (!CanceledReason.IsNone())
	{
		OnAutosaveFailed.Broadcast(CanceledReason);
	}
	return true;
}

bool UEMSAutosaveSubsystem::IsStreamingSaveBlocked(const int32 SaveDataFlags) const
{
	UEMSObject* EMS = GetEMSObject();
	if (!EMS || !EMSFLAG::IsLevel(SaveDataFlags) || !EMS->HasAnyLevelStreaming())
	{
		return false;
	}

	const bool bWorldPartitionBlocked = EMSAutosaveSubsystemPrivate::IsWaitingForWorldPartitionStartup(EMS);
	const bool bStreamingBlocked = !EMS->AutoSaveLoadWorldPartition() && EMS->IsLevelStreaming();
	return bWorldPartitionBlocked || bStreamingBlocked;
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
		LogMessage(FString::Printf(
			TEXT("%s refused: %s is one of the Excluded Maps, where the addon never saves."),
			Operation,
			*World->GetMapName()));
	}
	return true;
}

bool UEMSAutosaveSubsystem::CanStartSave(const FString& RequestedProfile, float& OutRetryDelay) const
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

	UEMSObject* EMS = GetEMSObject();
	if (!EMS
		|| RequestedProfile.IsEmpty()
		|| !GetSaveProfile().Equals(RequestedProfile, ESearchCase::IgnoreCase))
	{
		return false;
	}

	if (HasPendingRollbackForCurrentUser()
		|| FAsyncSaveHelpers::IsAsyncLoadTaskActive(ESaveGameMode::MODE_All, false)
		|| EMS->IsAsyncTaskActive(false))
	{
		OutRetryDelay = 0.1f;
		return false;
	}

	if (IsStreamingSaveBlocked(Settings->SaveDataFlags))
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
	FlushPendingRollbacks();

	if (!PendingRequest.IsPending() || !Op.IsIdle() || DeferPendingSaveStartDepth > 0)
	{
		return;
	}

	if (IsProgressLoadActive())
	{
		CancelPendingRequest(TEXT("Pending autosave canceled because an EMS load started."), false);
		return;
	}

	UEMSObject* EMS = GetEMSObject();
	if (!EMS || !PendingRequest.IsForSlot(GetSaveProfile()) || !PendingRequest.IsForUser(EMS->GetCurrentSaveUserName()))
	{
		CancelPendingRequest(TEXT("Pending autosave canceled because its EMS user or save profile is no longer active."), true);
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
		World->GetTimerManager().SetTimer(
			RetryTimer,
			this,
			&UEMSAutosaveSubsystem::TryStartPendingSave,
			FMath::Max(0.01f, DelaySeconds),
			false);
	}
}

bool UEMSAutosaveSubsystem::StartSave(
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
	UWorld* World = GetWorld();
	UEMSObject* EMS = GetEMSObject();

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
			OnAutosaveFailed.Broadcast(Reason);
		}
	};

	if (bIsShuttingDown
		|| !Op.IsIdle()
		|| HasPendingRollbackForCurrentUser()
		|| !Settings
		|| !World
		|| !World->IsGameWorld()
		|| World->bIsTearingDown
		|| !EMSAddons::HasPersistenceAuthority(World->GetNetMode())
		|| !EMS
		|| TargetSlot.IsEmpty()
		|| !GetSaveProfile().Equals(Profile, ESearchCase::IgnoreCase)
		|| IsSavingExcludedOn(World, TEXT("The save")))
	{
		FailBeforeStart(nullptr);
		return false;
	}

	const int32 SaveDataFlags = Settings->SaveDataFlags;
	if (!HasValidSaveDataFlags(SaveDataFlags))
	{
		FailBeforeStart(TEXT("The save was not started because no EMS save data groups are enabled."));
		return false;
	}
	if (EMS->IsAsyncTaskActive(false) || IsStreamingSaveBlocked(SaveDataFlags))
	{
		FailBeforeStart(TEXT("The save was not started because EMS is busy or level streaming is not ready."));
		return false;
	}

	// Create the EMS task before touching disk or switching slots, so a busy/paused refusal leaves state untouched.
	const bool bSaveStartedPaused = World->IsPaused();
	ActiveSaveTask = UEMSAsyncSaveGame::AsyncSaveActors(this, SaveDataFlags);
	if (!ActiveSaveTask)
	{
		if (SaveType == EEMSSaveSlotType::Manual)
		{
			FailBeforeStart(TEXT("Manual Save failed because EMS could not create a save task."));
			return false;
		}
		if (!EnqueueRequest(Reason, Profile, CheckpointRecord, CheckpointActor, DisplayName))
		{
			FailBeforeStart(TEXT("The save could not be requeued after EMS refused task creation."));
			return false;
		}
		ScheduleRetry(0.1f);
		return false;
	}

	const FString PreviousSlot = EMS->GetCurrentSaveGameName();
	const FString SaveUser = EMS->GetCurrentSaveUserName();
	FString SaveSlot;
	TArray<FSaveFileSnapshot> TargetFilesBeforeSave;
	if (!PrepareSaveTarget(PreviousSlot, TargetSlot, SaveUser, CheckpointRecord == nullptr, SaveDataFlags, SaveSlot, TargetFilesBeforeSave))
	{
		// Task has not been activated yet; SetReadyToDestroy restores pause state cleanly if needed.
		ActiveSaveTask->SetReadyToDestroy();
		ActiveSaveTask = nullptr;
		FailBeforeStart(nullptr);
		return false;
	}

	Op.Kind = EEMSOperationKind::Saving;
	Op.SaveReason = Reason;
	Op.SaveDisplayName = CheckpointRecord ? CheckpointRecord->DisplayName : DisplayName;
	Op.SaveType = CheckpointRecord ? EEMSSaveSlotType::Checkpoint : SaveType;
	Op.TargetSlot = SaveSlot;
	Op.PreviousSlot = PreviousSlot;
	Op.SaveUser = SaveUser;
	Op.TargetFilesBeforeSave = MoveTemp(TargetFilesBeforeSave);
	Op.SlotInfoWriteStartSeconds = FPlatformTime::Seconds();
	Op.bIsCheckpointSave = CheckpointRecord != nullptr;
	Op.bSaveStartedPaused = bSaveStartedPaused;
	Op.CheckpointToCommit = CheckpointRecord ? *CheckpointRecord : FEMSCheckpointRecord();
	Op.CheckpointActor = CheckpointActor;
	Op.bTaskFinishing = false;

	if (CheckpointActor)
	{
		// Mark activated only once this checkpoint's own save owns EMS so intervening saves
		// while queued never serialize an uncommitted Trigger Once checkpoint as spent.
		CheckpointActor->MarkActivationSaving();
	}

	ActiveSaveTask->OnCompleted.AddUniqueDynamic(this, &UEMSAutosaveSubsystem::HandleSaveCompleted);
	ActiveSaveTask->OnFailed.AddUniqueDynamic(this, &UEMSAutosaveSubsystem::HandleSaveFailed);
	ActiveSaveTask->RegisterWithGameInstance(World);
	ActiveSaveTask->Activate();
	if (!Op.IsIdle())
	{
		StartTaskWatch(World);
	}

	// Broadcast after activation so EMS is already active and listeners see the committed running state.
	OnAutosaveStarted.Broadcast(Reason);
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
		OnAutosaveFailed.Broadcast(CanceledReason);
	}
}

bool UEMSAutosaveSubsystem::IsProgressLoadActive() const
{
	return IsGameLoadActive()
		&& (!EMSAutosaveSubsystemPrivate::IsWaitingForWorldPartitionStartup(GetEMSObject()) || IsGameLoadActive(ESaveGameMode::MODE_Player));
}

void UEMSAutosaveSubsystem::RefreshCheckpointActorsFromSaveData()
{
	UWorld* World = GetWorld();
	if (!World || World->bIsTearingDown)
	{
		return;
	}

	for (TActorIterator<AEMSCheckpoint> It(World); It; ++It)
	{
		It->RefreshTriggerCollisionFromSaveData(this);
	}
}

void UEMSAutosaveSubsystem::HandleSaveCompleted()
{
	if (!Op.IsSaving())
	{
		return;
	}

	const FName CompletedReason = Op.SaveReason;
	const FString CompletedSlot = Op.TargetSlot;
	const FString CompletedUser = Op.SaveUser;
	const FString PreviousSlot = Op.PreviousSlot;
	const FText CompletedDisplayName = Op.SaveDisplayName;
	const EEMSSaveSlotType CompletedSaveType = Op.SaveType;
	const double WriteStartSeconds = Op.SlotInfoWriteStartSeconds;
	const bool bCheckpointSave = Op.bIsCheckpointSave;
	const FEMSCheckpointRecord CompletedCheckpoint = Op.CheckpointToCommit;
	const TWeakObjectPtr<AEMSCheckpoint> CompletedActor = Op.CheckpointActor;
	TArray<FSaveFileSnapshot> TargetFilesBeforeSave = MoveTemp(Op.TargetFilesBeforeSave);

	ClearActiveOperation(Op.bSaveStartedPaused ? EEMSOperationKind::FinishingPausedSave : EEMSOperationKind::Idle);
	// UEMSAsyncSaveGame broadcasts EMS->OnActorsSaved right after OnCompleted returns.
	++IgnoredAddonActorsSavedCount;

	UEMSObject* EMS = GetEMSObject();
	if (!IsCurrentSaveContext(EMS, CompletedSlot, CompletedUser))
	{
		if (CompletedActor.IsValid())
		{
			CompletedActor->MarkActivationFailed();
		}
		RollbackFailedSave(PreviousSlot, CompletedSlot, CompletedUser, MoveTemp(TargetFilesBeforeSave));
		LogMessage(TEXT("Autosave completed after the current EMS user or slot changed; metadata was not written."), true);
		BroadcastSaveResult(CompletedReason, false);
		return;
	}

	const bool bCommitted = HasWrittenSlotInfo(CompletedSlot, WriteStartSeconds)
		&& (bCheckpointSave ? CommitCheckpoint(CompletedCheckpoint, CompletedSlot) : InvalidateCheckpointOwnedBy(CompletedSlot))
		&& WriteSaveSlotMetadata(CompletedSlot, CompletedDisplayName, CompletedSaveType);

	if (bCommitted)
	{
		TargetFilesBeforeSave.Reset();
		ClearPendingRollbackFor(CompletedUser, CompletedSlot);
		ClearCheckpointPlayerPlacement();
		LastSuccessfulSaveSeconds = FPlatformTime::Seconds();
		MarkSessionProgressCurrent();
		MarkCurrentSlotLoaded();
		if (bCheckpointSave && CompletedActor.IsValid())
		{
			CompletedActor->MarkActivationCommitted();
		}
		RefreshCheckpointActorsFromSaveData();
	}
	else
	{
		RollbackFailedSave(PreviousSlot, CompletedSlot, CompletedUser, MoveTemp(TargetFilesBeforeSave));
		if (CompletedActor.IsValid())
		{
			CompletedActor->MarkActivationFailed();
		}
	}
	BroadcastSaveResult(CompletedReason, bCommitted, CompletedCheckpoint);
}

void UEMSAutosaveSubsystem::HandleSaveFailed()
{
	CompleteSaveFailure(/*bExpectActorsSavedBroadcast=*/true);
}

void UEMSAutosaveSubsystem::CompleteSaveFailure(const bool bExpectActorsSavedBroadcast)
{
	if (!Op.IsSaving())
	{
		return;
	}

	const FName FailedReason = Op.SaveReason;
	const FString FailedSlot = Op.TargetSlot;
	const FString FailedUser = Op.SaveUser;
	const FString PreviousSlot = Op.PreviousSlot;
	const TWeakObjectPtr<AEMSCheckpoint> FailedActor = Op.CheckpointActor;
	TArray<FSaveFileSnapshot> TargetFilesBeforeSave = MoveTemp(Op.TargetFilesBeforeSave);

	const bool bAwaitPauseRestore = bExpectActorsSavedBroadcast && Op.bSaveStartedPaused;
	ClearActiveOperation(bAwaitPauseRestore ? EEMSOperationKind::FinishingPausedSave : EEMSOperationKind::Idle);
	if (bExpectActorsSavedBroadcast)
	{
		++IgnoredAddonActorsSavedCount;
	}

	RollbackFailedSave(PreviousSlot, FailedSlot, FailedUser, MoveTemp(TargetFilesBeforeSave));
	if (FailedActor.IsValid())
	{
		FailedActor->MarkActivationFailed();
	}
	BroadcastSaveResult(FailedReason, false);

	if (!bExpectActorsSavedBroadcast)
	{
		// No EMS OnActorsSaved callback will follow a silently destroyed task; drain any queued save/checkpoint now.
		TryStartPendingSave();
	}
}

void UEMSAutosaveSubsystem::BroadcastSaveResult(
	const FName Reason, const bool bSucceeded, const FEMSCheckpointRecord& Checkpoint)
{
	const auto Notify = [Reason, bSucceeded, Checkpoint](UEMSAutosaveSubsystem& Autosave)
	{
		if (!bSucceeded)
		{
			Autosave.OnAutosaveFailed.Broadcast(Reason);
			return;
		}

		Autosave.OnAutosaveCompleted.Broadcast(Reason);
		if (Checkpoint.IsValid() && !Autosave.bIsShuttingDown)
		{
			Autosave.OnCheckpointCommitted.Broadcast(Checkpoint);
		}
	};

	if (Op.Kind == EEMSOperationKind::FinishingPausedSave)
	{
		// EMS restores pause after its save callbacks return. Wait before allowing another
		// operation to start, or the previous EMS task can pause it in mid-save.
		const TWeakObjectPtr<UEMSAutosaveSubsystem> WeakThis(this);
		FTSTicker::GetCoreTicker().AddTicker(TEXT("EMSAutosave.PausedSaveResult"), 0.0f, [WeakThis, Notify](float)
		{
			UEMSAutosaveSubsystem* Autosave = WeakThis.Get();
			if (Autosave && Autosave->Op.Kind == EEMSOperationKind::FinishingPausedSave)
			{
				Autosave->ClearActiveOperation();
				Notify(*Autosave);
				Autosave->TryStartPendingSave();
			}
			return false;
		});
		return;
	}

	Notify(*this);
}

bool UEMSAutosaveSubsystem::CommitCheckpoint(const FEMSCheckpointRecord& Record, const FString& SaveSlot)
{
	if (!Record.IsValid() || SaveSlot.IsEmpty())
	{
		return false;
	}
	UEMSObject* EMS = GetEMSObject();
	if (!EMS || !EMS->GetCurrentSaveGameName().Equals(SaveSlot, ESearchCase::IgnoreCase))
	{
		return false;
	}

	if (!WriteCheckpointSave(*EMS, SaveSlot, Record))
	{
		LogMessage(TEXT("The checkpoint's EMS save succeeded, but its checkpoint record could not be written."), true);
		return false;
	}
	return true;
}

bool UEMSAutosaveSubsystem::InvalidateCheckpointOwnedBy(const FString& SlotName)
{
	UEMSObject* EMS = GetEMSObject();
	const FString ValidSlot = FSavePaths::ValidateSaveName(SlotName);
	const FString& RecordFile = GetDefault<UEMSCheckpointSaveGame>()->SaveGameName;
	if (!EMS || ValidSlot.IsEmpty() || !EMS->DoesCustomSaveExist(ValidSlot, RecordFile))
	{
		return true;
	}

	FEMSCheckpointRecord Record;
	if (!EMSCheckpoint::ResolveRecord(ReadCheckpointSave(*EMS, ValidSlot), Record)
		|| !FSavePaths::ValidateSaveName(Record.SaveSlot).Equals(ValidSlot, ESearchCase::IgnoreCase))
	{
		return true;
	}

	BackupFileIfEnabled(EMS->CustomSaveFile(RecordFile, ValidSlot));
	if (!DeleteCustomSaveFile(*EMS, ValidSlot, RecordFile))
	{
		LogMessage(FString::Printf(TEXT("Could not clear the old checkpoint record in %s."), *ValidSlot), true);
		return false;
	}

	return true;
}

FString UEMSAutosaveSubsystem::FindOwnedCheckpointPath(UEMSObject& EMS, const FString& SaveSlot) const
{
	const FString ValidSlot = FSavePaths::ValidateSaveName(SaveSlot);
	const FString& RecordFile = GetDefault<UEMSCheckpointSaveGame>()->SaveGameName;
	if (ValidSlot.IsEmpty() || !EMS.DoesCustomSaveExist(ValidSlot, RecordFile))
	{
		return FString();
	}

	FEMSCheckpointRecord Record;
	if (!EMSCheckpoint::ResolveRecord(ReadCheckpointSave(EMS, ValidSlot), Record)
		|| !FSavePaths::ValidateSaveName(Record.SaveSlot).Equals(ValidSlot, ESearchCase::IgnoreCase))
	{
		return FString();
	}
	return EMS.CustomSaveFile(RecordFile, ValidSlot);
}

FEMSCheckpointRecord UEMSAutosaveSubsystem::GetCheckpointForSlot(const FString& SaveSlot, bool* bOutUsedBackup)
{
	UEMSObject* EMS = GetEMSObject();
	const FString Slot = FSavePaths::ValidateSaveName(SaveSlot);
	const FString& RecordFile = GetDefault<UEMSCheckpointSaveGame>()->SaveGameName;
	FEMSCheckpointRecord Record;
	if (EMS && !Slot.IsEmpty() && EMS->DoesCustomSaveExist(Slot, RecordFile))
	{
		EMSCheckpoint::ResolveRecord(ReadCheckpointSave(*EMS, Slot, bOutUsedBackup), Record);
	}
	return Record;
}

bool UEMSAutosaveSubsystem::HasCheckpoint()
{
	return GetCurrentCheckpoint().IsValid();
}

FEMSCheckpointRecord UEMSAutosaveSubsystem::GetCurrentCheckpoint()
{
	FlushPendingRollbacks();

	UEMSObject* EMS = GetEMSObject();
	if (!EMS)
	{
		return FEMSCheckpointRecord();
	}

	const FString CurrentSlot = EMS->GetCurrentSaveGameName();
	if (IsBackupSaveUserSelected(EMS) || IsReservedSlotName(CurrentSlot) || IsPendingRollbackSlot(EMS, CurrentSlot))
	{
		return FEMSCheckpointRecord();
	}
	bool bUsedBackup = false;
	const FEMSCheckpointRecord Current = GetCheckpointForSlot(CurrentSlot, &bUsedBackup);
	if (!Current.IsValid())
	{
		return FEMSCheckpointRecord();
	}

	const FString RecordSlot = FSavePaths::ValidateSaveName(Current.SaveSlot);
	if (RecordSlot.IsEmpty() || IsReservedSlotName(RecordSlot) || IsPendingRollbackSlot(EMS, RecordSlot))
	{
		return FEMSCheckpointRecord();
	}
	if (RecordSlot.Equals(CurrentSlot, ESearchCase::IgnoreCase))
	{
		// A recovered record may name an older activation than the primary Player and Level files.
		return !bUsedBackup && EMS->DoesSaveSlotExist(CurrentSlot) ? Current : FEMSCheckpointRecord();
	}

	if (!EMS->DoesSaveSlotExist(RecordSlot))
	{
		return FEMSCheckpointRecord();
	}
	const FEMSCheckpointRecord Stored = GetCheckpointForSlot(RecordSlot, &bUsedBackup);
	return !bUsedBackup && Stored.IsValid() && Stored.HasSameActivation(Current) ? Current : FEMSCheckpointRecord();
}

void UEMSAutosaveSubsystem::PrepareCheckpointActorForLoad()
{
	if (!Op.CheckpointToLoad.IsValid() || !GetWorld())
	{
		return;
	}

	for (TActorIterator<AEMSCheckpoint> It(GetWorld()); It; ++It)
	{
		if (It->MatchesCheckpointRecord(Op.CheckpointToLoad))
		{
			It->DisableTriggerForCheckpointLoad();
			return;
		}
	}
}

void UEMSAutosaveSubsystem::NotifyCheckpointActorsLoaded(const FEMSCheckpointRecord& LoadedCheckpoint)
{
	UWorld* World = GetWorld();
	if (!LoadedCheckpoint.IsValid() || !World || World->bIsTearingDown)
	{
		return;
	}

	for (TActorIterator<AEMSCheckpoint> It(World); It; ++It)
	{
		It->HandleCheckpointLoaded(LoadedCheckpoint);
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
	FlushPendingRollbacks();

	UWorld* World = GetWorld();
	UEMSObject* EMS = GetEMSObject();
	const UEMSAutosaveSettings* Settings = GetDefault<UEMSAutosaveSettings>();
	if (bIsShuttingDown
		|| !Op.IsIdle()
		|| HasPendingRollbackForCurrentUser()
		|| !World
		|| !World->IsGameWorld()
		|| World->bIsTearingDown
		|| !EMSAddons::HasPersistenceAuthority(World->GetNetMode())
		|| !EMS
		|| !Settings)
	{
		return false;
	}
	if (!HasValidSaveDataFlags(Settings->SaveDataFlags))
	{
		LogMessage(TEXT("Load Last Checkpoint refused: no EMS save data groups are enabled."), true);
		return false;
	}
	if (FAsyncSaveHelpers::IsAsyncTaskActive(ESaveGameMode::MODE_All, false))
	{
		LogMessage(TEXT("Load Last Checkpoint refused: another EMS save or load is already active."), true);
		return false;
	}

	ClearCheckpointPlayerPlacement();

	const FEMSCheckpointRecord Current = GetCurrentCheckpoint();
	if (!Current.IsValid())
	{
		return false;
	}

	const FString CheckpointSlot = FSavePaths::ValidateSaveName(Current.SaveSlot);
	bool bUsedBackup = false;
	const FEMSCheckpointRecord Stored = EMS->DoesSaveSlotExist(CheckpointSlot)
		? GetCheckpointForSlot(CheckpointSlot, &bUsedBackup)
		: FEMSCheckpointRecord();
	if (bUsedBackup || !Stored.IsValid() || !Stored.HasSameActivation(Current))
	{
		LogMessage(FString::Printf(TEXT("Load Last Checkpoint refused: slot %s no longer holds this checkpoint."), *CheckpointSlot), true);
		return false;
	}

	if (!CanOpenSlotArchives(*EMS, CheckpointSlot, Settings->SaveDataFlags))
	{
		return false;
	}

	const FString TargetPackage = EMSAutosaveMapTravel::ResolveLevelPackage(Stored.World.ToString());
	if (TargetPackage.IsEmpty())
	{
		LogMessage(TEXT("Load Last Checkpoint refused because the saved map has conflicting redirects."), true);
		return false;
	}

	const bool bSameWorld = EMSCheckpoint::IsSameWorld(World, Stored.World);
	if (bSameWorld && World->IsPaused())
	{
		LogMessage(TEXT("Load Last Checkpoint refused: EMS cannot load while the game is paused. Unpause first."), true);
		return false;
	}

	if (PendingRequest.IsPending())
	{
		CancelPendingRequest(TEXT("Pending autosave canceled because a checkpoint load started."), false);
	}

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
	EMSAutosaveMapTravel::NormalizeReverseLevelRedirects();

	Op.LoadSlot = CheckpointSlot;
	Op.LoadUser = User;
	Op.SlotBeforeLoad = PreviousSlot;
	Op.CheckpointToLoad = Stored;

	if (!bSameWorld)
	{
		Op.Kind = EEMSOperationKind::TravelingToLoadCheckpoint;
		UGameplayStatics::OpenLevel(this, FName(*TargetPackage), true);
		return true;
	}

	BeginCheckpointLoad(World, /*bBroadcastSyncFailure=*/false);
	return Op.Kind == EEMSOperationKind::LoadingCheckpoint;
}

void UEMSAutosaveSubsystem::BeginCheckpointLoad(UWorld* LoadedWorld, const bool bBroadcastSyncFailure)
{
	const bool bSameMapLoad = (Op.Kind != EEMSOperationKind::TravelingToLoadCheckpoint);
	if (!bSameMapLoad)
	{
		// Travel already replaced the old world, so a load failure here must not restore its slot.
		Op.SlotBeforeLoad.Reset();
	}
	const UEMSAutosaveSettings* Settings = GetDefault<UEMSAutosaveSettings>();
	UEMSObject* EMS = GetEMSObject();
	if (!Settings
		|| !HasValidSaveDataFlags(Settings->SaveDataFlags)
		|| !Op.CheckpointToLoad.IsValid()
		|| !EMS
		|| !LoadedWorld
		|| !EMSAddons::HasPersistenceAuthority(LoadedWorld->GetNetMode()))
	{
		FailActiveLoad(TEXT("The last checkpoint could not be loaded because its state is invalid."), bBroadcastSyncFailure, bSameMapLoad);
		return;
	}
	if (!IsCurrentSaveContext(EMS, Op.LoadSlot, Op.LoadUser))
	{
		FailActiveLoad(TEXT("Checkpoint loading was canceled because the current EMS user or slot changed."), bBroadcastSyncFailure, false);
		return;
	}
	if (!EMSCheckpoint::IsSameWorld(LoadedWorld, Op.CheckpointToLoad.World))
	{
		FailActiveLoad(TEXT("Checkpoint travel completed in a world that does not match the checkpoint record."), bBroadcastSyncFailure, false);
		return;
	}

	EMS->AssignLevelName(LoadedWorld);
	PrepareCheckpointActorForLoad();

	if (!StartLoadTask(LoadedWorld, EEMSOperationKind::LoadingCheckpoint))
	{
		FailActiveLoad(
			TEXT("The last checkpoint could not be loaded because EMS could not start a load operation."),
			bBroadcastSyncFailure,
			bSameMapLoad);
	}
}

bool UEMSAutosaveSubsystem::StartLoadTask(UWorld* World, const EEMSOperationKind LoadingKind)
{
	const UEMSAutosaveSettings* Settings = GetDefault<UEMSAutosaveSettings>();
	if (!Settings || !World)
	{
		return false;
	}

	ActiveLoadTask = UEMSAsyncLoadGame::AsyncLoadActors(this, Settings->SaveDataFlags, true);
	if (!ActiveLoadTask)
	{
		return false;
	}

	// Clear cached multi-level / user data only once we know the EMS load task is starting.
	// ClearUserData()->ClearMultiSaveLevels() loads and empties the current slot's cached
	// SlotInfo.Levels, so evict that entry immediately to keep on-disk level history intact.
	if (UEMSObject* EMS = GetEMSObject())
	{
		EMS->ClearUserData();
		EMS->ClearCachedSaveSlot(EMS->GetCurrentSaveGameName());
	}

	Op.Kind = LoadingKind;
	Op.bTaskFinishing = false;
	ActiveLoadTask->OnCompleted.AddUniqueDynamic(this, &UEMSAutosaveSubsystem::HandleLoadCompleted);
	ActiveLoadTask->OnFailed.AddUniqueDynamic(this, &UEMSAutosaveSubsystem::HandleLoadFailed);
	ActiveLoadTask->RegisterWithGameInstance(World);
	ActiveLoadTask->Activate();
	if (!Op.IsIdle())
	{
		StartTaskWatch(World);
	}
	return true;
}

void UEMSAutosaveSubsystem::StartTaskWatch(UWorld* World)
{
	if (!World)
	{
		return;
	}
	// Lightweight watchdog active only while an addon save or load task is running, catching
	// EMS silently ForceDestroy()-ing a task without broadcasting (e.g. World Partition cell unload
	// or multi-PIE cleanup).
	World->GetTimerManager().SetTimer(
		TaskWatchTimer,
		this,
		&UEMSAutosaveSubsystem::CheckActiveTask,
		EMSAutosaveSubsystemPrivate::TaskWatchIntervalSeconds,
		true);
}

void UEMSAutosaveSubsystem::CheckActiveTask()
{
	if (Op.IsLoading())
	{
		if (!IsValid(ActiveLoadTask))
		{
			HandleLoadFailed();
			return;
		}
		if (ActiveLoadTask->IsActive())
		{
			Op.bTaskFinishing = false;
			return;
		}
		// EMS clears bIsActive one tick before broadcasting OnCompleted/OnFailed.
		// Require a later frame (GFrameCounter > TaskFinishingFrame) so long frame hitches never false-fail.
		if (!Op.bTaskFinishing)
		{
			Op.bTaskFinishing = true;
			Op.TaskFinishingFrame = GFrameCounter;
			return;
		}
		if (GFrameCounter == Op.TaskFinishingFrame)
		{
			return;
		}
		LogMessage(TEXT("The EMS load task ended without reporting completion (for example, canceled by World Partition streaming)."), true);
		HandleLoadFailed();
		return;
	}

	if (Op.IsSaving())
	{
		if (!IsValid(ActiveSaveTask))
		{
			CompleteSaveFailure(/*bExpectActorsSavedBroadcast=*/false);
			return;
		}
		if (ActiveSaveTask->IsActive())
		{
			Op.bTaskFinishing = false;
			return;
		}
		if (!Op.bTaskFinishing)
		{
			Op.bTaskFinishing = true;
			Op.TaskFinishingFrame = GFrameCounter;
			return;
		}
		if (GFrameCounter == Op.TaskFinishingFrame)
		{
			return;
		}
		LogMessage(TEXT("The EMS save task ended without reporting completion."), true);
		CompleteSaveFailure(/*bExpectActorsSavedBroadcast=*/false);
	}
}

void UEMSAutosaveSubsystem::HandleLoadCompleted()
{
	if (!Op.IsLoading())
	{
		return;
	}

	const EEMSOperationKind WasKind = Op.Kind;
	const FString LoadedSlot = Op.LoadSlot;
	const FString LoadedUser = Op.LoadUser;
	const FEMSCheckpointRecord LoadedCheckpoint = Op.CheckpointToLoad;

	ClearActiveOperation();

	UEMSObject* EMS = GetEMSObject();
	if (!IsCurrentSaveContext(EMS, LoadedSlot, LoadedUser))
	{
		ClearCheckpointPlayerPlacement();
		RefreshCheckpointActorsFromSaveData();
		LogMessage(TEXT("Loading completed after the current EMS user or slot changed."), true);
		if (WasKind == EEMSOperationKind::LoadingSave && !LoadedSlot.IsEmpty())
		{
			OnSaveLoadFailed.Broadcast(LoadedSlot);
		}
		else if (WasKind == EEMSOperationKind::LoadingCheckpoint && LoadedCheckpoint.IsValid())
		{
			OnCheckpointLoadFailed.Broadcast(LoadedCheckpoint);
		}
		return;
	}

	if (WasKind == EEMSOperationKind::LoadingSave)
	{
		MarkSessionProgressCurrent();
		MarkCurrentSlotLoaded();
		LogMessage(FString::Printf(TEXT("Loaded save %s."), *LoadedSlot));
		RefreshCheckpointActorsFromSaveData();
		OnSaveLoaded.Broadcast(LoadedSlot);
		return;
	}

	CompleteCheckpointLoad(LoadedCheckpoint, LoadedSlot, LoadedUser);
}

void UEMSAutosaveSubsystem::HandleLoadFailed()
{
	if (!Op.IsLoading())
	{
		return;
	}

	const bool bRestoreSlot = (Op.Kind == EEMSOperationKind::LoadingCheckpoint && !Op.SlotBeforeLoad.IsEmpty());
	const FString Message = (Op.Kind == EEMSOperationKind::LoadingSave)
		? TEXT("EMS failed to load the save.")
		: TEXT("EMS failed to load the last checkpoint.");
	FailActiveLoad(Message, /*bBroadcastFailure=*/true, bRestoreSlot);
}

void UEMSAutosaveSubsystem::CompleteCheckpointLoad(
	const FEMSCheckpointRecord& LoadedCheckpoint,
	const FString& LoadedSlot,
	const FString& LoadedUser)
{
	// Seed one-shot placement handoff and update every loaded checkpoint actor before broadcasting
	// so user OnCheckpointLoaded listeners (e.g. ResetCheckpoint) are never clobbered by actor callbacks.
	CheckpointAwaitingPlayerPlacement = LoadedCheckpoint;
	CheckpointPlacementSlot = LoadedSlot;
	CheckpointPlacementUser = LoadedUser;
	bHasCheckpointPlacementContext = !LoadedSlot.IsEmpty();
	MarkSessionProgressCurrent();
	MarkCurrentSlotLoaded();

	NotifyCheckpointActorsLoaded(LoadedCheckpoint);
	OnCheckpointLoaded.Broadcast(LoadedCheckpoint);
}

void UEMSAutosaveSubsystem::FailActiveLoad(const FString& Message, const bool bBroadcastFailure, const bool bRestoreSlotBeforeLoad)
{
	const bool bWasSaveLoad = Op.IsSaveLoad();
	const bool bWasCheckpointLoad = Op.IsCheckpointLoad();
	const FString FailedSlot = Op.LoadSlot;
	const FString FailedUser = Op.LoadUser;
	const FString SlotBeforeLoad = Op.SlotBeforeLoad;
	const FEMSCheckpointRecord FailedCheckpoint = Op.CheckpointToLoad;

	ClearActiveOperation();
	ClearCheckpointPlayerPlacement();

	if (bRestoreSlotBeforeLoad && !SlotBeforeLoad.IsEmpty())
	{
		UEMSObject* EMS = GetEMSObject();
		if (IsCurrentSaveContext(EMS, FailedSlot, FailedUser))
		{
			EMS->SetCurrentSaveGameName(SlotBeforeLoad);
			if (!EMS->GetCurrentSaveGameName().Equals(SlotBeforeLoad, ESearchCase::IgnoreCase)
				&& EMS->IsAsyncTaskActive(false))
			{
				QueuePendingRollback(SlotBeforeLoad, FailedSlot, FailedUser, /*bDeleteFailedSlot=*/false);
			}
		}
	}

	// Refresh after clearing operation state so checkpoints never still observe load-in-progress.
	RefreshCheckpointActorsFromSaveData();
	LogMessage(Message, true);

	if (!bBroadcastFailure)
	{
		return;
	}
	if (bWasSaveLoad && !FailedSlot.IsEmpty())
	{
		OnSaveLoadFailed.Broadcast(FailedSlot);
	}
	else if (bWasCheckpointLoad && FailedCheckpoint.IsValid())
	{
		OnCheckpointLoadFailed.Broadcast(FailedCheckpoint);
	}
}

void UEMSAutosaveSubsystem::ClearCheckpointPlayerPlacement()
{
	CheckpointAwaitingPlayerPlacement = FEMSCheckpointRecord();
	CheckpointPlacementSlot.Reset();
	CheckpointPlacementUser.Reset();
	bHasCheckpointPlacementContext = false;
}

bool UEMSAutosaveSubsystem::ConsumeCheckpointPlayerPlacement(const AEMSCheckpoint* Checkpoint)
{
	if (!Checkpoint || !CheckpointAwaitingPlayerPlacement.IsValid())
	{
		return false;
	}

	if (bHasCheckpointPlacementContext)
	{
		const UEMSObject* EMS = GetEMSObject();
		if (!IsCurrentSaveContext(EMS, CheckpointPlacementSlot, CheckpointPlacementUser))
		{
			ClearCheckpointPlayerPlacement();
			return false;
		}
	}

	if (!Checkpoint->MatchesCheckpointRecord(CheckpointAwaitingPlayerPlacement))
	{
		return false;
	}

	ClearCheckpointPlayerPlacement();
	return true;
}

void UEMSAutosaveSubsystem::HandleEMSPlayerLoaded(const APlayerController* LoadedPlayer)
{
	if (LoadedPlayer)
	{
		if (Op.IsIdle())
		{
			ClearCheckpointPlayerPlacement();
		}
		FlushPendingRollbacks();
		MarkSessionProgressCurrent();
		MarkCurrentSlotLoaded();
		if (PendingRequest.IsPending())
		{
			CancelPendingRequest(TEXT("Pending autosave canceled because EMS restored saved state."), false);
		}
	}
}

void UEMSAutosaveSubsystem::HandleEMSLevelLoaded(const TArray<TSoftObjectPtr<AActor>>& LoadedActors)
{
	const UEMSObject* EMS = GetEMSObject();
	const UEMSAutosaveSettings* Settings = GetDefault<UEMSAutosaveSettings>();
	if (EMSAutosaveSubsystemPrivate::IsWaitingForWorldPartitionStartup(EMS) && Op.IsIdle())
	{
		return;
	}

	if (Op.IsIdle() && bHasCheckpointPlacementContext
		&& !IsCurrentSaveContext(EMS, CheckpointPlacementSlot, CheckpointPlacementUser))
	{
		ClearCheckpointPlayerPlacement();
	}
	FlushPendingRollbacks();

	const bool bAwaitingPlayerLoad = EMS
		&& (!Settings || EMSFLAG::IsPlayer(Settings->SaveDataFlags))
		&& FSaveFileIntegrity::DoesSaveExist(FFileContext(0, EMS->PlayerSaveFile()));
	if (!bAwaitingPlayerLoad)
	{
		MarkSessionProgressCurrent();
		MarkCurrentSlotLoaded();
		if (Op.IsIdle())
		{
			RefreshCheckpointActorsFromSaveData();
		}
	}
	if (PendingRequest.IsPending())
	{
		CancelPendingRequest(TEXT("Pending autosave canceled because EMS restored saved state."), false);
	}
}

void UEMSAutosaveSubsystem::ObserveDirectEMSSaves(UWorld* World, ELevelTick TickType, float DeltaSeconds)
{
	if (bIsShuttingDown || !World || World != GetWorld() || !EMSAddons::HasPersistenceAuthority(World->GetNetMode()))
	{
		return;
	}

	FlushPendingRollbacks();

	if (bHasCheckpointPlacementContext)
	{
		if (const UEMSObject* EMS = GetEMSObject();
			!IsCurrentSaveContext(EMS, CheckpointPlacementSlot, CheckpointPlacementUser))
		{
			ClearCheckpointPlayerPlacement();
		}
	}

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
	if (NewTasks.IsEmpty())
	{
		return;
	}

	UEMSObject* EMS = GetEMSObject();
	if (!EMS || IsBackupSaveUserSelected(EMS))
	{
		return;
	}

	// EMS locks slot/user selection while a save task is active, releasing the lock before OnCompleted.
	// Capture the real save destination and owned checkpoint path now so slot/user switches inside
	// OnCompleted cannot redirect checkpoint invalidation onto the newly selected slot or user.
	const FString Slot = FSavePaths::ValidateSaveName(EMS->GetCurrentSaveGameName());
	if (Slot.IsEmpty() || IsReservedSlotName(Slot))
	{
		return;
	}

	const FString User = EMS->GetCurrentSaveUserName();
	const FString CheckpointPath = FindOwnedCheckpointPath(*EMS, Slot);
	for (UEMSAsyncSaveGame* Task : NewTasks)
	{
		FObservedDirectSave& Save = ObservedDirectSaves.AddDefaulted_GetRef();
		Save.Task = Task;
		Save.Mode = Task->Mode;
		Save.SlotName = Slot;
		Save.UserName = User;
		Save.CheckpointPath = CheckpointPath;
	}
}

bool UEMSAutosaveSubsystem::TakeCompletedDirectSave(const ESaveGameMode Mode, FObservedDirectSave& OutSave)
{
	const int32 Index = ObservedDirectSaves.IndexOfByPredicate([Mode](const FObservedDirectSave& Save)
	{
		const UEMSAsyncSaveGame* Task = Save.Task.Get();
		return Task && !Task->IsActive() && Save.Mode == Mode;
	});
	if (Index == INDEX_NONE)
	{
		return false;
	}

	OutSave = MoveTemp(ObservedDirectSaves[Index]);
	ObservedDirectSaves.RemoveAtSwap(Index);
	return true;
}

void UEMSAutosaveSubsystem::HandleEMSActorsSaved(const ESaveGameMode Mode, const bool bSuccess)
{
	if (IgnoredAddonActorsSavedCount > 0)
	{
		--IgnoredAddonActorsSavedCount;
		FlushPendingRollbacks();
		TryStartPendingSave();
		return;
	}

	UWorld* World = GetWorld();
	if (!World || !EMSAddons::HasPersistenceAuthority(World->GetNetMode()))
	{
		return;
	}

	FObservedDirectSave Saved;
	const bool bHasObservedSave = TakeCompletedDirectSave(Mode, Saved);
	UEMSObject* EMS = GetEMSObject();
	if (bSuccess && bHasObservedSave && EMS && !Saved.SlotName.IsEmpty())
	{
		ClearPendingRollbackFor(Saved.UserName, Saved.SlotName);
		LastSuccessfulSaveSeconds = FPlatformTime::Seconds();
		MarkSessionProgress(Saved.SlotName, Saved.UserName);
		MarkSlotLoaded(Saved.SlotName, Saved.UserName);

		if (CheckpointAwaitingPlayerPlacement.IsValid()
			&& (!bHasCheckpointPlacementContext
				|| (CheckpointPlacementSlot.Equals(Saved.SlotName, ESearchCase::IgnoreCase)
					&& CheckpointPlacementUser.Equals(Saved.UserName, ESearchCase::IgnoreCase))
				|| !IsCurrentSaveContext(EMS, CheckpointPlacementSlot, CheckpointPlacementUser)))
		{
			ClearCheckpointPlayerPlacement();
		}

		if (!Saved.CheckpointPath.IsEmpty())
		{
			// Invalidate ONLY the checkpoint path owned by the saved (User, Slot), even if OnCompleted
			// switched EMS to a different slot or user before OnActorsSaved fired.
			BackupFileIfEnabled(Saved.CheckpointPath);
			FSaveFileIntegrity::DeleteSaveFile(FFileContext(0, Saved.CheckpointPath));
			if (EMS->GetCurrentSaveUserName().Equals(Saved.UserName, ESearchCase::IgnoreCase))
			{
				const FString& RecordFile = GetDefault<UEMSCheckpointSaveGame>()->SaveGameName;
				EMS->ClearCachedCustomSave(Saved.SlotName, RecordFile);
			}
		}

		if (Op.IsIdle())
		{
			RefreshCheckpointActorsFromSaveData();
		}
	}

	FlushPendingRollbacks();
	TryStartPendingSave();
}

void UEMSAutosaveSubsystem::MarkSlotLoaded(const FString& SlotName, const FString& UserName)
{
	SessionLoadedUser = UserName;
	SessionLoadedSlot = FSavePaths::ValidateSaveName(SlotName);
}

void UEMSAutosaveSubsystem::MarkCurrentSlotLoaded()
{
	if (const UEMSObject* EMS = GetEMSObject())
	{
		MarkSlotLoaded(EMS->GetCurrentSaveGameName(), EMS->GetCurrentSaveUserName());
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

void UEMSAutosaveSubsystem::MarkSessionProgress(const FString& SlotName, const FString& UserName)
{
	SessionProgressUser = UserName;
	SessionProgressProfile = GetSlotProfile(SlotName);
	bReportedUnloadedProgressSkip = false;
}

void UEMSAutosaveSubsystem::MarkSessionProgressCurrent()
{
	if (const UEMSObject* EMS = GetEMSObject())
	{
		MarkSessionProgress(EMS->GetCurrentSaveGameName(), EMS->GetCurrentSaveUserName());
	}
}

bool UEMSAutosaveSubsystem::WouldOverwriteUnloadedProgress()
{
	FlushPendingRollbacks();

	const UEMSAutosaveSettings* Settings = GetDefault<UEMSAutosaveSettings>();
	const UEMSObject* EMS = GetEMSObject();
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
	const FString CurrentSlot = EMS->GetCurrentSaveGameName();
	return (!IsPendingRollbackSlot(EMS, CurrentSlot) && EMS->DoesSaveSlotExist(CurrentSlot))
		|| !GetSaveSlots().IsEmpty();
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

bool UEMSAutosaveSubsystem::IsGameLoadActive(const ESaveGameMode Mode)
{
	for (TObjectIterator<UEMSAsyncLoadGame> It; It; ++It)
	{
		if (!IsValid(*It) || !It->IsActive())
		{
			continue;
		}
		if (Mode == ESaveGameMode::MODE_All || It->Mode == ESaveGameMode::MODE_All || It->Mode == Mode)
		{
			return true;
		}
	}
	return false;
}

void UEMSAutosaveSubsystem::HandlePreWorldInit(UWorld* World, const UWorld::InitializationValues IVS)
{
	if (bIsShuttingDown || !World || !World->IsGameWorld() || World->GetGameInstance() != GetGameInstance())
	{
		return;
	}

	FlushPendingRollbacks();
}

void UEMSAutosaveSubsystem::HandlePostLoadMap(UWorld* LoadedWorld)
{
	if (bIsShuttingDown || !LoadedWorld || !LoadedWorld->IsGameWorld() || LoadedWorld->GetGameInstance() != GetGameInstance())
	{
		return;
	}

	FlushPendingRollbacks();
	ConfigureWorldTimers(LoadedWorld);

	if (Op.Kind == EEMSOperationKind::TravelingToLoadSave)
	{
		BeginSaveLoad(LoadedWorld);
		return;
	}
	if (Op.Kind == EEMSOperationKind::TravelingToLoadCheckpoint)
	{
		BeginCheckpointLoad(LoadedWorld, /*bBroadcastSyncFailure=*/true);
		return;
	}
	TryStartPendingSave();
}

void UEMSAutosaveSubsystem::HandleWorldCleanup(UWorld* World, bool bSessionEnded, bool bCleanupResources)
{
	if (!World || !World->IsGameWorld() || World->GetGameInstance() != GetGameInstance())
	{
		return;
	}

	World->GetTimerManager().ClearAllTimersForObject(this);
	AutosaveBlockers.Empty();
	ObservedDirectSaves.Reset();
	IgnoredAddonActorsSavedCount = 0;

	if (CheckpointAwaitingPlayerPlacement.IsValid())
	{
		ClearCheckpointPlayerPlacement();
	}

	if (Op.IsSaving())
	{
		const FName InterruptedReason = Op.SaveReason;
		const FString InterruptedSlot = Op.TargetSlot;
		const FString PreviousSlot = Op.PreviousSlot;
		const FString SaveUser = Op.SaveUser;
		const TWeakObjectPtr<AEMSCheckpoint> InterruptedActor = Op.CheckpointActor;
		TArray<FSaveFileSnapshot> TargetFilesBeforeSave = MoveTemp(Op.TargetFilesBeforeSave);

		StopActiveTasks();
		ClearActiveOperation();
		RollbackFailedSave(PreviousSlot, InterruptedSlot, SaveUser, MoveTemp(TargetFilesBeforeSave));
		if (InterruptedActor.IsValid())
		{
			InterruptedActor->MarkActivationFailed();
		}
		if (!InterruptedReason.IsNone())
		{
			OnAutosaveFailed.Broadcast(InterruptedReason);
		}
		LogMessage(TEXT("Autosave was interrupted because its world was cleaned up before the EMS task completed."), true);
	}
	else if (Op.IsLoading())
	{
		const bool bRestoreSlot = (Op.Kind == EEMSOperationKind::LoadingCheckpoint && !Op.SlotBeforeLoad.IsEmpty());
		StopActiveTasks();
		const FString Message = (Op.Kind == EEMSOperationKind::LoadingSave)
			? TEXT("Save loading was interrupted by world cleanup.")
			: TEXT("Checkpoint loading was interrupted by world cleanup.");
		FailActiveLoad(Message, /*bBroadcastFailure=*/true, bRestoreSlot);
	}
	// TravelingToLoadSave / TravelingToLoadCheckpoint intentionally stays active across old-world cleanup.

	if (PendingRequest.IsPending())
	{
		CancelPendingRequest(TEXT("Pending autosave canceled because its world was cleaned up."), true);
	}
}

void UEMSAutosaveSubsystem::HandlePostWorldCleanup(UWorld* World, bool bSessionEnded, bool bCleanupResources)
{
	if (!World || !World->IsGameWorld() || World->GetGameInstance() != GetGameInstance())
	{
		return;
	}

	// UEMSObject::OnWorldCleanup runs after HandleWorldCleanup (LIFO broadcast) and destroys all
	// remaining EMS tasks. Flush any rollback that another EMS task blocked during HandleWorldCleanup.
	FlushPendingRollbacks(/*bIgnoreRetryBackoff=*/true);
}

void UEMSAutosaveSubsystem::HandleTravelFailure(UWorld* World, ETravelFailure::Type FailureType, const FString& ErrorString)
{
	if (bIsShuttingDown || (World && World->GetGameInstance() != GetGameInstance()))
	{
		return;
	}

	if (Op.Kind == EEMSOperationKind::TravelingToLoadSave)
	{
		FailActiveLoad(
			FString::Printf(TEXT("Load Save could not open %s (%s): %s"),
				*Op.LoadLevel.ToString(), ETravelFailure::ToString(FailureType), *ErrorString),
			/*bBroadcastFailure=*/true,
			/*bRestoreSlotBeforeLoad=*/true);
	}
	else if (Op.Kind == EEMSOperationKind::TravelingToLoadCheckpoint)
	{
		FailActiveLoad(
			FString::Printf(TEXT("Load Last Checkpoint could not open %s (%s): %s"),
				*Op.CheckpointToLoad.World.ToString(), ETravelFailure::ToString(FailureType), *ErrorString),
			/*bBroadcastFailure=*/true,
			/*bRestoreSlotBeforeLoad=*/true);
	}
}

float UEMSAutosaveSubsystem::ResolvePeriodicAutosaveInterval() const
{
	if (PeriodicIntervalOverride >= 0.0f)
	{
		return PeriodicIntervalOverride;
	}
	const UEMSAutosaveSettings* Settings = GetDefault<UEMSAutosaveSettings>();
	return Settings ? FMath::Max(0.0f, Settings->PeriodicAutosaveInterval) : 0.0f;
}

void UEMSAutosaveSubsystem::SetPeriodicAutosaveInterval(const float IntervalSeconds)
{
	if (bIsShuttingDown)
	{
		return;
	}

	PeriodicIntervalOverride = FMath::Max(0.0f, IntervalSeconds);

	UWorld* World = GetWorld();
	if (!World || !World->IsGameWorld() || World->bIsTearingDown || !EMSAddons::HasPersistenceAuthority(World->GetNetMode()))
	{
		return;
	}

	const UEMSAutosaveSettings* Settings = GetDefault<UEMSAutosaveSettings>();
	World->GetTimerManager().ClearTimer(PeriodicTimer);
	if (Settings && Settings->bEnableAutosave && PeriodicIntervalOverride > 0.0f && !Settings->IsMapExcluded(World))
	{
		World->GetTimerManager().SetTimer(
			PeriodicTimer,
			this,
			&UEMSAutosaveSubsystem::HandlePeriodicAutosave,
			PeriodicIntervalOverride,
			true);
	}
}

float UEMSAutosaveSubsystem::GetPeriodicAutosaveInterval() const
{
	return ResolvePeriodicAutosaveInterval();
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

	if (Settings->IsMapExcluded(World))
	{
		return;
	}
	const float PeriodicInterval = ResolvePeriodicAutosaveInterval();
	if (Settings->bEnableAutosave && PeriodicInterval > 0.0f)
	{
		World->GetTimerManager().SetTimer(
			PeriodicTimer,
			this,
			&UEMSAutosaveSubsystem::HandlePeriodicAutosave,
			PeriodicInterval,
			true);
	}
	if (Settings->bEnableAutosave && Settings->bAutosaveAfterMapLoad && !Op.IsTraveling())
	{
		World->GetTimerManager().SetTimer(
			MapLoadTimer,
			this,
			&UEMSAutosaveSubsystem::HandleMapLoadAutosave,
			FMath::Max(0.01f, Settings->MapLoadAutosaveDelay),
			false);
	}
}

void UEMSAutosaveSubsystem::HandlePeriodicAutosave()
{
	if (WouldOverwriteUnloadedProgress())
	{
		if (!bReportedUnloadedProgressSkip)
		{
			bReportedUnloadedProgressSkip = true;
			LogMessage(TEXT("Periodic autosave skipped: this profile has saved progress that has not been loaded in this session. It resumes after the first load or save."), true);
		}
		return;
	}
	RequestAutosave(EMSAutosaveSubsystemPrivate::PeriodicAutosaveReason);
}

void UEMSAutosaveSubsystem::HandleMapLoadAutosave()
{
	UWorld* World = GetWorld();
	if (bIsShuttingDown
		|| !Op.IsIdle()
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
			EMSAutosaveSubsystemPrivate::MapLoadAutosaveRetryDelay,
			false);
		return;
	}

	if (WouldOverwriteUnloadedProgress())
	{
		const double Now = FPlatformTime::Seconds();
		if (MapLoadAutosaveWaitStartSeconds < 0.0)
		{
			MapLoadAutosaveWaitStartSeconds = Now;
		}
		if (Now - MapLoadAutosaveWaitStartSeconds < EMSAutosaveSubsystemPrivate::MaxUnloadedProgressWaitSeconds)
		{
			World->GetTimerManager().SetTimer(
				MapLoadTimer,
				this,
				&UEMSAutosaveSubsystem::HandleMapLoadAutosave,
				EMSAutosaveSubsystemPrivate::UnloadedProgressRetryDelay,
				false);
			return;
		}
		MapLoadAutosaveWaitStartSeconds = -1.0;
		LogMessage(TEXT("Autosave After Map Load skipped: this profile has saved progress that has not been loaded in this session."), true);
		return;
	}
	MapLoadAutosaveWaitStartSeconds = -1.0;

	RequestAutosave(EMSAutosaveSubsystemPrivate::MapLoadAutosaveReason);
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
