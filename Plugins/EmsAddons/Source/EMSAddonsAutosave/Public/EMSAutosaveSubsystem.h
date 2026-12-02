//Easy Multi Save Addons - Copyright (C) 2026 by Michael Hegemann.
#pragma once

#include "CoreMinimal.h"
#include "EMSAutosaveRequest.h"
#include "EMSAutosaveTypes.h"
#include "EMSTypes.h"
#include "Engine/EngineBaseTypes.h"
#include "Engine/TimerHandle.h"
#include "Engine/World.h"
#include "Subsystems/GameInstanceSubsystem.h"
#include "EMSAutosaveSubsystem.generated.h"

class AEMSCheckpoint;
class APlayerController;
class UEMSAsyncLoadGame;
class UEMSAsyncSaveGame;
class UEMSCheckpointSaveGame;
class UEMSCustomSaveGame;
class UEMSInfoSaveGame;
class UEMSObject;
class UEMSSaveSlotMetadata;
class UWorld;

DECLARE_DYNAMIC_MULTICAST_DELEGATE_OneParam(FEMSAutosaveEvent, FName, Reason);
DECLARE_DYNAMIC_MULTICAST_DELEGATE_OneParam(FEMSCheckpointEvent, FEMSCheckpointRecord, Checkpoint);
DECLARE_DYNAMIC_MULTICAST_DELEGATE_OneParam(FEMSSaveSlotEvent, const FString&, SlotName);

/**
 * Game-instance subsystem providing autosaves, named manual saves, save-slot menus, and checkpoints
 * on top of Easy Multi Save (EMS).
 *
 * Uses a single explicit operation state machine so only one save or load can own EMS at a time.
 * Always executes authoritative save/load operations on standalone or server worlds.
 */
UCLASS()
class EMSADDONSAUTOSAVE_API UEMSAutosaveSubsystem : public UGameInstanceSubsystem
{
	GENERATED_BODY()

public:
	virtual void Initialize(FSubsystemCollectionBase& Collection) override;
	virtual void Deinitialize() override;

	UPROPERTY(BlueprintAssignable, Category = "EMS Addons|Autosave and Checkpoints|Events")
	FEMSAutosaveEvent OnAutosaveStarted;

	UPROPERTY(BlueprintAssignable, Category = "EMS Addons|Autosave and Checkpoints|Events")
	FEMSAutosaveEvent OnAutosaveCompleted;

	UPROPERTY(BlueprintAssignable, Category = "EMS Addons|Autosave and Checkpoints|Events")
	FEMSAutosaveEvent OnAutosaveFailed;

	UPROPERTY(BlueprintAssignable, Category = "EMS Addons|Autosave and Checkpoints|Events")
	FEMSCheckpointEvent OnCheckpointActivated;

	UPROPERTY(BlueprintAssignable, Category = "EMS Addons|Autosave and Checkpoints|Events")
	FEMSCheckpointEvent OnCheckpointCommitted;

	UPROPERTY(BlueprintAssignable, Category = "EMS Addons|Autosave and Checkpoints|Events")
	FEMSCheckpointEvent OnCheckpointLoaded;

	UPROPERTY(BlueprintAssignable, Category = "EMS Addons|Autosave and Checkpoints|Events")
	FEMSCheckpointEvent OnCheckpointLoadFailed;

	UPROPERTY(BlueprintAssignable, Category = "EMS Addons|Autosave and Checkpoints|Events")
	FEMSSaveSlotEvent OnSaveLoaded;

	UPROPERTY(BlueprintAssignable, Category = "EMS Addons|Autosave and Checkpoints|Events")
	FEMSSaveSlotEvent OnSaveLoadFailed;

	/**
	 * Requests an addon autosave using the configured EMS Save Data Flags.
	 * Returns true when accepted (queued or started immediately). Refused on Excluded Maps,
	 * when autosaving is disabled, or while a save/checkpoint load is running.
	 */
	UFUNCTION(BlueprintCallable, Category = "EMS Addons|Autosave and Checkpoints|Autosave", meta = (DisplayName = "Request Autosave"))
	bool RequestAutosave(FName Reason = NAME_None, FText DisplayName = FText());

	/** Sets the default save-menu display name for subsequent autosaves in this session. Empty clears it. */
	UFUNCTION(BlueprintCallable, Category = "EMS Addons|Autosave and Checkpoints|Autosave")
	void SetAutosaveDisplayName(FText DisplayName) { AutosaveDisplayName = DisplayName.IsEmptyOrWhitespace() ? FText() : DisplayName; }

	UFUNCTION(BlueprintPure, Category = "EMS Addons|Autosave and Checkpoints|Autosave")
	FText GetAutosaveDisplayName() const { return AutosaveDisplayName; }

	/**
	 * Saves the configured EMS data immediately into lowercase "<profile>_manual_<savename>".
	 * Ignores Enable Autosave, blockers, and the minimum interval. Returns false on Excluded Maps,
	 * when busy, when level streaming is not ready, or when the name is invalid/reserved.
	 */
	UFUNCTION(BlueprintCallable, Category = "EMS Addons|Autosave and Checkpoints|Saves", meta = (DisplayName = "Manual Save"))
	bool ManualSave(const FString& SaveName, FText DisplayName = FText());

	/**
	 * Loads an existing EMS slot: switches EMS to that slot, opens its saved map (honoring EMS Level
	 * Redirects), and loads the configured EMS data. Unsaved progress is discarded.
	 */
	UFUNCTION(BlueprintCallable, Category = "EMS Addons|Autosave and Checkpoints|Saves", meta = (DisplayName = "Load Save"))
	bool LoadSave(const FString& SlotName);

	/** Returns true from an accepted Load Save call until On Save Loaded or On Save Load Failed. */
	UFUNCTION(BlueprintPure, Category = "EMS Addons|Autosave and Checkpoints|Saves", meta = (DisplayName = "Is Save Load In Progress"))
	bool IsSaveLoadInProgress() const { return Op.IsSaveLoad(); }

	/** Returns the current profile's existing save slots, newest first. */
	UFUNCTION(BlueprintCallable, Category = "EMS Addons|Autosave and Checkpoints|Saves", meta = (DisplayName = "Get Save Slots"))
	TArray<FString> GetSaveSlots();

	/** Returns the current profile's saves, newest first, with display metadata for save menus. */
	UFUNCTION(BlueprintCallable, Category = "EMS Addons|Autosave and Checkpoints|Saves")
	TArray<FEMSSaveSlotDetails> GetSaveSlotsWithDetails();

	/** Reads an existing save's menu details without switching the current EMS slot. */
	UFUNCTION(BlueprintCallable, Category = "EMS Addons|Autosave and Checkpoints|Saves")
	bool GetSaveSlotDetails(const FString& SlotName, FEMSSaveSlotDetails& Details);

	/** Renames an existing save's display label without changing its timestamp or EMS backup. Refuses while busy. */
	UFUNCTION(BlueprintCallable, Category = "EMS Addons|Autosave and Checkpoints|Saves")
	bool SetSaveSlotDisplayName(const FString& SlotName, FText DisplayName);

	/** Returns the profile of the current EMS slot. */
	UFUNCTION(BlueprintPure, Category = "EMS Addons|Autosave and Checkpoints|Saves", meta = (DisplayName = "Get Save Profile"))
	FString GetSaveProfile() const;

	/** Returns the profile an EMS slot belongs to. Unrecognized slot names are their own profile. */
	UFUNCTION(BlueprintPure, Category = "EMS Addons|Autosave and Checkpoints|Saves", meta = (DisplayName = "Get Slot Profile"))
	static FString GetSlotProfile(const FString& SlotName);

	/** Adds a slot-bound custom save file carried from the previous slot into every new addon save this session. */
	UFUNCTION(BlueprintCallable, Category = "EMS Addons|Autosave and Checkpoints|Saves", meta = (DisplayName = "Add Carried Custom File"))
	void AddCarriedCustomFile(const FString& FileName);

	/** Removes a session carried custom save file added with Add Carried Custom File. */
	UFUNCTION(BlueprintCallable, Category = "EMS Addons|Autosave and Checkpoints|Saves", meta = (DisplayName = "Remove Carried Custom File"))
	void RemoveCarriedCustomFile(const FString& FileName);

	/** Lowercase ID of autosave slot Index (0-based) of a profile, as EMS stores it. */
	static FString MakeAutosaveSlotName(const FString& Profile, int32 Index);

	/** Lowercase ID of a manual save slot of a profile, as EMS stores it. */
	static FString MakeManualSlotName(const FString& Profile, const FString& SaveName);

	/** Lowercase ID of a checkpoint slot of a profile. Empty, invalid, or reserved names use "<profile>_checkpoint". */
	static FString MakeCheckpointSlotName(const FString& Profile, const FString& CheckpointSlotName);

	/** Overrides the periodic autosave interval for this session (0 disables it). Does not modify project config. */
	UFUNCTION(BlueprintCallable, Category = "EMS Addons|Autosave and Checkpoints|Autosave", meta = (DisplayName = "Set Periodic Autosave Interval", ClampMin = "0.0", Units = "s"))
	void SetPeriodicAutosaveInterval(float IntervalSeconds);

	/** Returns the active periodic autosave interval in seconds (0 means disabled). */
	UFUNCTION(BlueprintPure, Category = "EMS Addons|Autosave and Checkpoints|Autosave", meta = (DisplayName = "Get Periodic Autosave Interval", Units = "s"))
	float GetPeriodicAutosaveInterval() const;

	/** C++ entry used by AEMSCheckpoint actors. Blueprint activates the checkpoint actor directly. */
	bool ActivateCheckpoint(AEMSCheckpoint* Checkpoint);

	/**
	 * Loads the checkpoint belonging to the current progress: switches to the checkpoint slot, opens its
	 * map if needed, loads configured EMS data, and places the player at the checkpoint trigger center.
	 * Refused on the same map while paused (EMS cannot load during pause).
	 */
	UFUNCTION(BlueprintCallable, Category = "EMS Addons|Autosave and Checkpoints|Checkpoint", meta = (DisplayName = "Load Last Checkpoint"))
	bool LoadLastCheckpoint();

	/** Returns true when the current progress has a valid, existing checkpoint. */
	UFUNCTION(BlueprintPure, Category = "EMS Addons|Autosave and Checkpoints|Checkpoint", meta = (DisplayName = "Has Checkpoint"))
	bool HasCheckpoint();

	/** Returns the latest checkpoint record for the current progress, or an invalid record if none exists. */
	UFUNCTION(BlueprintPure, Category = "EMS Addons|Autosave and Checkpoints|Checkpoint", meta = (DisplayName = "Get Current Checkpoint"))
	FEMSCheckpointRecord GetCurrentCheckpoint();

	/** Returns true while Load Last Checkpoint is travelling or running its EMS load. */
	UFUNCTION(BlueprintPure, Category = "EMS Addons|Autosave and Checkpoints|Checkpoint", meta = (DisplayName = "Is Checkpoint Load In Progress"))
	bool IsCheckpointLoadInProgress() const { return Op.IsCheckpointLoad(); }

	/** Adds a named blocker that pauses addon autosaves on the current map until removed. */
	UFUNCTION(BlueprintCallable, Category = "EMS Addons|Autosave and Checkpoints|Autosave", meta = (DisplayName = "Add Autosave Blocker"))
	void AddAutosaveBlocker(FName Blocker);

	/** Removes a previously added autosave blocker and starts any pending autosave when unblocked. */
	UFUNCTION(BlueprintCallable, Category = "EMS Addons|Autosave and Checkpoints|Autosave", meta = (DisplayName = "Remove Autosave Blocker"))
	void RemoveAutosaveBlocker(FName Blocker);

	/** Returns true while at least one named autosave blocker is active. */
	UFUNCTION(BlueprintPure, Category = "EMS Addons|Autosave and Checkpoints|Autosave", meta = (DisplayName = "Is Autosave Blocked"))
	bool IsAutosaveBlocked() const { return !AutosaveBlockers.IsEmpty(); }

	/** Returns true while an addon-requested EMS save (autosave, manual, or checkpoint) is running. */
	UFUNCTION(BlueprintPure, Category = "EMS Addons|Autosave and Checkpoints|Autosave", meta = (DisplayName = "Is Autosave Active"))
	bool IsAutosaveActive() const { return Op.IsSaving() || Op.Kind == EEMSOperationKind::FinishingPausedSave; }

	/** True when SaveDataFlags enables at least one EMS data group (Player or Level). */
	static bool HasValidSaveDataFlags(int32 SaveDataFlags);

	/** True when active level streaming or incomplete initial World Partition load blocks saving SaveDataFlags. */
	bool IsStreamingSaveBlocked(int32 SaveDataFlags) const;

	/** Detaches a reset checkpoint actor from any pending or in-flight activation. */
	void DisassociateCheckpointActor(AEMSCheckpoint* Checkpoint);

	/** True while a game-data EMS Load Game Actors task matching Mode is active (ignoring streaming auto-loads). */
	static bool IsGameLoadActive(ESaveGameMode Mode = ESaveGameMode::MODE_All);

	/** True once this session has completed loading the current EMS user and slot. */
	bool HasLoadedCurrentSlot() const;

	/** Claims the one-shot restored-player placement handoff for a late-streaming checkpoint actor. */
	bool ConsumeCheckpointPlayerPlacement(const AEMSCheckpoint* Checkpoint);

protected:
	struct FSaveFileSnapshot
	{
		FString Path;
		FString CustomFile;
		TArray<uint8> Data;
		bool bExisted = false;
	};

	enum class EEMSOperationKind : uint8
	{
		Idle,
		Saving,
		FinishingPausedSave,
		TravelingToLoadSave,
		LoadingSave,
		TravelingToLoadCheckpoint,
		LoadingCheckpoint
	};

	/** Single active operation payload; all transient save/load state resets together in ClearActiveOperation(). */
	struct FActiveOperation
	{
		EEMSOperationKind Kind = EEMSOperationKind::Idle;

		// Active save fields (Kind == Saving)
		FName SaveReason;
		FText SaveDisplayName;
		EEMSSaveSlotType SaveType = EEMSSaveSlotType::Autosave;
		FString TargetSlot;
		FString PreviousSlot;
		FString SaveUser;
		TArray<FSaveFileSnapshot> TargetFilesBeforeSave;
		double SlotInfoWriteStartSeconds = DBL_MAX;
		bool bIsCheckpointSave = false;
		bool bSaveStartedPaused = false;
		FEMSCheckpointRecord CheckpointToCommit;
		TWeakObjectPtr<AEMSCheckpoint> CheckpointActor;

		// Active load fields (Kind == Traveling* / Loading*)
		FString LoadSlot;
		FString LoadUser;
		FName LoadLevel;
		FString SlotBeforeLoad;
		FEMSCheckpointRecord CheckpointToLoad;
		bool bTaskFinishing = false;
		uint64 TaskFinishingFrame = 0;

		bool IsIdle() const { return Kind == EEMSOperationKind::Idle; }
		bool IsSaving() const { return Kind == EEMSOperationKind::Saving; }
		bool IsSaveLoad() const { return Kind == EEMSOperationKind::TravelingToLoadSave || Kind == EEMSOperationKind::LoadingSave; }
		bool IsCheckpointLoad() const { return Kind == EEMSOperationKind::TravelingToLoadCheckpoint || Kind == EEMSOperationKind::LoadingCheckpoint; }
		bool IsTraveling() const { return Kind == EEMSOperationKind::TravelingToLoadSave || Kind == EEMSOperationKind::TravelingToLoadCheckpoint; }
		bool IsLoading() const { return Kind == EEMSOperationKind::LoadingSave || Kind == EEMSOperationKind::LoadingCheckpoint; }

		void Reset() { *this = FActiveOperation(); }
	};

	FActiveOperation Op;

	/** One-shot placement handoff for a checkpoint actor that streams in after Load Last Checkpoint finishes. */
	FEMSCheckpointRecord CheckpointAwaitingPlayerPlacement;
	FString CheckpointPlacementSlot;
	FString CheckpointPlacementUser;
	bool bHasCheckpointPlacementContext = false;

	/** Protected test hooks matching the real production transitions. */
	void PrepareCheckpointActorForLoad();
	void CompleteCheckpointLoad(const FEMSCheckpointRecord& LoadedCheckpoint, const FString& LoadedSlot, const FString& LoadedUser = FString());
	void FailActiveLoad(const FString& Message, bool bBroadcastFailure = true, bool bRestoreSlotBeforeLoad = false);
	FString ResolveAutosaveTarget(const FString& Profile);
	bool SwitchSlotForSave(const FString& TargetSlot, bool bRemoveStaleStreamingLevel, bool bBackupStaleLevel = false);
	bool StartSave(
		FName Reason,
		const FString& Profile,
		const FString& TargetSlot,
		const FEMSCheckpointRecord* CheckpointRecord,
		AEMSCheckpoint* CheckpointActor,
		const FText& DisplayName = FText(),
		EEMSSaveSlotType SaveType = EEMSSaveSlotType::Autosave,
		bool bBroadcastSyncFailure = true);

private:
	struct FPreparedCarriedFile
	{
		FString FileName;
		TArray<uint8> Data;
	};

	/** Direct (non-addon) EMS save observed while active so slot/user switches in OnCompleted cannot misattribute it. */
	struct FObservedDirectSave
	{
		TWeakObjectPtr<UEMSAsyncSaveGame> Task;
		ESaveGameMode Mode = ESaveGameMode::MODE_All;
		FString SlotName;
		FString UserName;
		FString CheckpointPath;
		bool bFinishing = false;
	};

	/** Failed/interrupted save rollback deferred while another EMS task blocks slot switches or deletion. */
	struct FPendingSaveRollback
	{
		FString PreviousSlot;
		FString FailedSlot;
		FString SaveUser;
		bool bDeleteFailedSlot = false;
		TArray<FSaveFileSnapshot> FilesToRestore;
		double RetryAfterSeconds = 0.0;
	};

	UPROPERTY(Transient)
	TObjectPtr<UEMSAsyncSaveGame> ActiveSaveTask;

	UPROPERTY(Transient)
	TObjectPtr<UEMSAsyncLoadGame> ActiveLoadTask;

	FEMSAutosavePendingRequest PendingRequest;
	TWeakObjectPtr<AEMSCheckpoint> PendingCheckpointActor;
	TArray<FObservedDirectSave> ObservedDirectSaves;
	TArray<FPendingSaveRollback> PendingRollbacks;
	TSet<FName> AutosaveBlockers;
	TArray<FString> RuntimeCarriedCustomFiles;
	FText AutosaveDisplayName;

	FTimerHandle RetryTimer;
	FTimerHandle PeriodicTimer;
	FTimerHandle MapLoadTimer;
	FTimerHandle TaskWatchTimer;

	double LastSuccessfulSaveSeconds = -1.0e9;
	double MapLoadAutosaveWaitStartSeconds = -1.0;
	float PeriodicIntervalOverride = -1.0f;
	int32 DeferPendingSaveStartDepth = 0;
	int32 IgnoredAddonActorsSavedCount = 0;
	bool bIsShuttingDown = false;
	bool bReportedUnloadedProgressSkip = false;

	FString SessionProgressUser;
	FString SessionProgressProfile;
	FString SessionLoadedUser;
	FString SessionLoadedSlot;

	// Core state transitions & cleanup
	void ClearActiveOperation(EEMSOperationKind NextKind = EEMSOperationKind::Idle);
	void StopActiveTasks();
	void ClearCheckpointPlayerPlacement();
	bool StartLoadTask(UWorld* World, EEMSOperationKind LoadingKind);
	void StartTaskWatch(UWorld* World);
	void CheckActiveTask();
	void CompleteSaveFailure(bool bExpectActorsSavedBroadcast);
	void BroadcastSaveResult(FName Reason, bool bSucceeded, const FEMSCheckpointRecord& Checkpoint = FEMSCheckpointRecord());
	bool FlushPendingRollbacks(bool bIgnoreRetryBackoff = false);
	void QueuePendingRollback(const FString& PreviousSlot, const FString& FailedSlot, const FString& SaveUser,
		bool bDeleteFailedSlot, TArray<FSaveFileSnapshot> FilesToRestore = {});
	void ClearPendingRollbackFor(const FString& SaveUser, const FString& SlotName);
	bool HasPendingRollbackForCurrentUser() const;
	bool IsPendingRollbackSlot(const UEMSObject* EMS, const FString& SlotName) const;

	// Save preparation, metadata, and slot helpers
	UEMSObject* GetEMSObject() const;
	static bool IsCurrentSaveContext(const UEMSObject* EMS, const FString& Slot, const FString& User);
	static bool IsBackupSaveUserSelected(const UEMSObject* EMS);
	static bool IsReservedSlotName(const FString& SlotName);
	static void BackupFileIfEnabled(const FString& Path);
	static bool DeleteCustomSaveFile(UEMSObject& EMS, const FString& Slot, const FString& File);
	static UEMSInfoSaveGame* ReadSlotInfoSafe(UEMSObject& EMS, const FString& SlotName, bool bAllowBackupFallback);
	static bool SaveCustomWithoutSlotInfoStamp(UEMSObject& EMS, UEMSCustomSaveGame* Save, bool bPreserveExistingBackup = false);
	static const UEMSSaveSlotMetadata* ReadSlotMetadata(UEMSObject& EMS, const FString& Slot);
	static UEMSCheckpointSaveGame* ReadCheckpointSave(UEMSObject& EMS, const FString& SaveSlot, bool* bOutUsedBackup = nullptr);
	static bool WriteCheckpointSave(UEMSObject& EMS, const FString& SaveSlot, const FEMSCheckpointRecord& Record);

	bool CanWriteAddonSave(const FString& TargetSlot, const TCHAR* Operation) const;
	bool CanOpenSlotArchives(UEMSObject& EMS, const FString& Slot, int32 SaveDataFlags) const;
	FString ResolveSaveSlotTarget(const FString& SlotName) const;
	TArray<FString> GetCarriedCustomFiles(bool bIncludeCheckpointRecord) const;
	bool PreflightCarriedCustomFiles(const FString& SourceSlot, const FString& TargetSlot,
		const TArray<FString>& CarriedFiles, TArray<FPreparedCarriedFile>& OutFiles) const;
	bool PrepareSaveTarget(const FString& PreviousSlot, const FString& TargetSlot, const FString& SaveUser,
		bool bIncludeCheckpointRecord, int32 SaveDataFlags, FString& OutSaveSlot, TArray<FSaveFileSnapshot>& OutTargetFiles);
	bool CaptureOverwriteFiles(UEMSObject& EMS, const FString& TargetSlot, bool bSlotSwitch, int32 SaveDataFlags,
		const TArray<FString>& CarriedFiles, TArray<FSaveFileSnapshot>& OutFiles) const;
	bool RestoreOverwriteFiles(UEMSObject& EMS, FPendingSaveRollback& Rollback);
	void RollbackFailedSave(const FString& PreviousSlot, const FString& FailedSlot, const FString& SaveUser,
		TArray<FSaveFileSnapshot> TargetFilesBeforeSave);
	void DeleteSaveSlotData(UEMSObject& EMS, const FString& SlotName) const;
	bool HasWrittenSlotInfo(const FString& SlotName, double WriteStartSeconds) const;
	bool WriteSaveSlotMetadata(const FString& SlotName, const FText& DisplayName, EEMSSaveSlotType SaveType, bool bPreserveExistingBackup = false);

	// Checkpoint helpers
	FString FindOwnedCheckpointPath(UEMSObject& EMS, const FString& SaveSlot) const;
	FEMSCheckpointRecord GetCheckpointForSlot(const FString& SaveSlot, bool* bOutUsedBackup = nullptr);
	bool CommitCheckpoint(const FEMSCheckpointRecord& Record, const FString& SaveSlot);
	bool InvalidateCheckpointOwnedBy(const FString& SlotName);
	void NotifyCheckpointActorsLoaded(const FEMSCheckpointRecord& LoadedCheckpoint);
	void RefreshCheckpointActorsFromSaveData();

	// Queueing, progress tracking, and timers
	bool IsSavingExcludedOn(const UWorld* World, const TCHAR* Operation) const;
	bool IsProgressLoadActive() const;
	bool WouldOverwriteUnloadedProgress();
	void MarkSessionProgress(const FString& SlotName, const FString& UserName);
	void MarkSessionProgressCurrent();
	void MarkSlotLoaded(const FString& SlotName, const FString& UserName);
	void MarkCurrentSlotLoaded();
	bool TakeCompletedDirectSave(ESaveGameMode Mode, FObservedDirectSave& OutSave);
	bool QueueRequest(FName Reason, const FString& Profile, const FEMSCheckpointRecord* CheckpointRecord,
		AEMSCheckpoint* CheckpointActor, const FText& DisplayName = FText());
	bool EnqueueRequest(FName Reason, const FString& Profile, const FEMSCheckpointRecord* CheckpointRecord,
		AEMSCheckpoint* CheckpointActor, const FText& DisplayName = FText());
	bool CanStartSave(const FString& RequestedProfile, float& OutRetryDelay) const;
	void TryStartPendingSave();
	void ScheduleRetry(float DelaySeconds);
	void CancelPendingRequest(const FString& Message, bool bBroadcastFailure);
	void ConfigureWorldTimers(UWorld* World);
	void BeginSaveLoad(UWorld* LoadedWorld);
	void BeginCheckpointLoad(UWorld* LoadedWorld, bool bBroadcastSyncFailure);
	float ResolvePeriodicAutosaveInterval() const;
	void LogMessage(const FString& Message, bool bWarning = false) const;

	// Delegate callbacks
	UFUNCTION() void HandleSaveCompleted();
	UFUNCTION() void HandleSaveFailed();
	UFUNCTION() void HandleLoadCompleted();
	UFUNCTION() void HandleLoadFailed();
	UFUNCTION() void HandleEMSPlayerLoaded(const APlayerController* LoadedPlayer);
	UFUNCTION() void HandleEMSLevelLoaded(const TArray<TSoftObjectPtr<AActor>>& LoadedActors);
	UFUNCTION() void HandleEMSActorsSaved(ESaveGameMode Mode, bool bSuccess);

	void ObserveDirectEMSSaves(UWorld* World, ELevelTick TickType, float DeltaSeconds);
	void HandlePreWorldInit(UWorld* World, const UWorld::InitializationValues IVS);
	void HandlePostLoadMap(UWorld* LoadedWorld);
	void HandleWorldCleanup(UWorld* World, bool bSessionEnded, bool bCleanupResources);
	void HandlePostWorldCleanup(UWorld* World, bool bSessionEnded, bool bCleanupResources);
	void HandleTravelFailure(UWorld* World, ETravelFailure::Type FailureType, const FString& ErrorString);
	void HandlePeriodicAutosave();
	void HandleMapLoadAutosave();
};
