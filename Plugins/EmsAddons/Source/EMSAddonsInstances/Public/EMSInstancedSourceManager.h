//Easy Multi Save Addons - Copyright (C) 2026 by Michael Hegemann.
#pragma once

#include "CoreMinimal.h"
#include "EMSActorSaveInterface.h"
#include "EMSAddonRestoreParticipant.h"
#include "EMSAddonsTypes.h"
#include "EMSInstancedSourceTypes.h"
#include "EMSInstanceTransformUtils.h"
#include "Engine/Level.h"
#include "GameFramework/Actor.h"
#include "Templates/Function.h"
#include "UObject/ObjectKey.h"
class ULevelStreaming;
enum class ELevelStreamingState : uint8;

#include "EMSInstancedSourceManager.generated.h"

class UBillboardComponent;
class UInstancedStaticMeshComponent;
class ULevel;

/**
 * Shared persistence for instanced static mesh sources.
 *
 * The base owns source bookkeeping, the sparse authored-baseline delta format,
 * capture, validation, current-to-target reconciliation, and the component
 * mutations that reconciliation applies. A subclass supplies only the one thing
 * that actually differs per source type: how sources are discovered. Everything
 * that differs per source after that, such as the space its transforms are
 * keyed in, is derived from the source identity rather than from the manager,
 * so one manager can own several kinds of source at once.
 *
 * Persistent identity is source plus canonical transform plus duplicate
 * ordinal. Moving an instance changes identity. Exact overlapping duplicates
 * retain their layout and state through manager operations, but cannot have
 * durable semantic identity after arbitrary external reordering.
 *
 * Gameplay adds and removes instances on the components directly. A permanent
 * change of state is expressed as two ordinary instance edits, such as removing
 * a tree from the intact source and adding a stump to a second source, and both
 * are captured by the same delta. This manager therefore never creates, owns, or
 * hides actors, and needs no Actor Spawner.
 *
 * Place exactly one manager in the persistent level.
 */
UCLASS(Abstract)
class EMSADDONSINSTANCES_API AEMSInstancedSourceManager
	: public AActor
	, public IEMSActorSaveInterface
	, public IEMSAddonRestoreParticipant
{
	GENERATED_BODY()

public:
	AEMSInstancedSourceManager();

	/**
	 * Restore status for C++ callers.
	 *
	 * Blueprint reads the same values through EMS Addon Restore Participant,
	 * so these are deliberately not exposed a second time.
	 */
	bool IsInstancedRestorePending() const;
	FEMSAddonResult GetInstancedRestoreResult() const;

	/**
	 * Outcome of the most recent capture.
	 *
	 * Skipped reports that at least one loaded source could not be captured and
	 * kept its previous delta. The save itself still succeeds, so this is the
	 * only way to tell a complete capture from a partial one.
	 */
	FEMSAddonResult GetInstancedCaptureResult() const;
	int32 GetSkippedCaptureSourceCount() const;

	/** Finds the active manager of the given kind in the world, if any. */
	UFUNCTION(
		BlueprintPure,
		Category = "EMS Addons|Instanced",
		meta = (
			WorldContext = "WorldContextObject",
			DeterminesOutputType = "ManagerClass",
			DisplayName = "Get EMS Instanced Source Manager"))
	static AEMSInstancedSourceManager* GetInstancedSourceManager(
		const UObject* WorldContextObject,
		UPARAM(meta = (AllowAbstract = "false"))
		TSubclassOf<AEMSInstancedSourceManager> ManagerClass);

	/**
	 * Per-instance gameplay values.
	 *
	 * Instances are addressed the way a line trace reports them, by component
	 * plus current instance index. The index is only used to resolve the current
	 * transform key, so it never has to survive a save and a move changes the
	 * instance's persistent identity.
	 */
	UFUNCTION(BlueprintPure, Category = "EMS Addons|Instanced|Gameplay Values")
	bool GetInstanceGameplayValue(
		const UInstancedStaticMeshComponent* Component,
		int32 InstanceIndex,
		FGameplayTag Tag,
		float& OutValue) const;

	UFUNCTION(BlueprintCallable, Category = "EMS Addons|Instanced|Gameplay Values")
	bool SetInstanceGameplayValue(
		UInstancedStaticMeshComponent* Component,
		int32 InstanceIndex,
		FGameplayTag Tag,
		float Value);

	UFUNCTION(BlueprintCallable, Category = "EMS Addons|Instanced|Gameplay Values")
	bool RemoveInstanceGameplayValue(
		UInstancedStaticMeshComponent* Component,
		int32 InstanceIndex,
		FGameplayTag Tag);

	UFUNCTION(
		BlueprintCallable,
		Category = "EMS Addons|Instanced|Gameplay Values",
		meta = (DisplayName = "Clear Instance Gameplay Values"))
	bool ClearInstanceGameplayData(
		UInstancedStaticMeshComponent* Component,
		int32 InstanceIndex);

	/** Bulk gameplay-data access remains available to C++ but is intentionally hidden from Blueprint. */
	bool GetInstanceGameplayData(
		const UInstancedStaticMeshComponent* Component,
		int32 InstanceIndex,
		FEMSInstanceGameplayData& OutGameplayData) const;

	bool SetInstanceGameplayData(
		UInstancedStaticMeshComponent* Component,
		int32 InstanceIndex,
		const FEMSInstanceGameplayData& GameplayData);

	virtual void ActorPreSave_Implementation() override;
	virtual void ActorPreLoad_Implementation() override;
	virtual void ActorLoaded_Implementation() override;

#if WITH_EDITOR
	/** The manager only works from the persistent level, so the flag is fixed. */
	virtual bool CanChangeIsSpatiallyLoadedFlag() const override
	{
		return false;
	}
#endif

	virtual bool IsEMSAddonRestoreComplete() const override;
	virtual FEMSAddonResult GetEMSAddonRestoreResult() const override;

#if WITH_DEV_AUTOMATION_TESTS
	void SetEMSBusyForTesting(bool bBusy) { bForceEMSBusyForTests = bBusy; }
	void ApplyDeferredSavedDeltasForTesting() { ApplyDeferredSavedDeltas(); }
#endif

protected:
	/** Replacement descriptors are serialized with this manager and cannot change while EMS owns them. */
	bool IsPersistenceOperationInProgress() const { return IsEMSBusy(); }
	UPROPERTY(
		SaveGame,
		VisibleInstanceOnly,
		Category = "EMS Addons|Instanced|Advanced",
		meta = (AdvancedDisplay))
	TArray<FEMSInstanceSourceDelta> SavedDeltas;

#if WITH_EDITORONLY_DATA
	UPROPERTY()
	TObjectPtr<UBillboardComponent> ManagerSprite;
#endif

	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;

	void RefreshLoadedSources();

	/**
	 * Treats every collected source as already matching what a restore produces.
	 *
	 * Sources present at BeginPlay are in their authored state, which is exactly
	 * what reconciling against an empty save would produce. Without this the
	 * first level to stream in reconciles live gameplay changes away before
	 * anything has been saved or loaded, because nothing else marks a source as
	 * settled until a load runs.
	 */
	void MarkLoadedSourcesRestored();

	/** Marks a source created by live gameplay as settled in the current world. */
	void MarkSourceRestored(const FEMSInstanceSourceId& SourceId);

	/** For a subclass that changes instances itself: cached instance keys are dropped at once. */
	void InvalidateInstanceKeys() { InvalidateInstanceKeyCaches(); }

	/**
	 * Captures the current delta for every loaded source.
	 *
	 * Returns false when the capture was refused, which leaves the previous
	 * SavedDeltas in place rather than replacing good data with a partial pass.
	 *
	 * OnlyLevel restricts the pass to the sources that level owns and skips the
	 * discovery pass. Streaming uses this from PreLevelRemovedFromWorld while the
	 * level and its components are still intact, avoiding both a whole-world
	 * foliage scan and capture from partially torn-down component state.
	 * A level-scoped pass is bookkeeping rather than a save, so it also leaves
	 * the reported capture result alone.
	 */
	bool CaptureDeltas(const ULevel* OnlyLevel = nullptr);

	/**
	 * Reconciles every loaded source that is not settled yet.
	 *
	 * A full pass rediscovers the whole world first. A streaming arrival has
	 * already discovered just the arriving level and passes false, because a
	 * whole-world rediscovery per streamed cell is what large worlds cannot afford.
	 */
	void RestoreLoadedSources(bool bRediscoverWorld = true);
	bool ActivateAsWorldManager();
	void RemoveSourcesInLevel(ULevel* Level);

	/**
	 * Registers the sources found in OnlyLevel, or in every level when it is null.
	 *
	 * A null level is a full rediscovery, run on a fresh RefreshLoadedSources pass.
	 * A level-scoped call only adds to what is already registered.
	 */
	virtual void CollectSources(const ULevel* OnlyLevel)
		PURE_VIRTUAL(AEMSInstancedSourceManager::CollectSources, );

	/** Whether a level is assembled enough for its sources to be read. */
	virtual bool CanDiscoverSourcesInLevel(const ULevel* Level) const
	{
		return Level != nullptr;
	}

	/**
	 * Registers one source found outside a discovery pass, such as a replacement
	 * target gameplay just created, and reads its baseline if it has none yet.
	 */
	void RegisterDiscoveredSource(
		const FEMSInstanceSourceId& SourceId,
		UInstancedStaticMeshComponent* Component);

	/**
	 * Whether a source's instances are read and written in world space.
	 *
	 * Painted foliage is authored and keyed in world space; ordinary ISM and
	 * HISM instances are keyed relative to their owner. This is derived from the
	 * kind already stored in the identity rather than being a property of the
	 * manager, so one manager can hold both kinds of source at once.
	 */
	static bool UsesWorldSpaceTransforms(const FEMSInstanceSourceId& SourceId)
	{
		return SourceId.SourceKind == EEMSInstanceSourceKind::Foliage;
	}

	/** Isolated so automation can exercise every net mode from one world. */
	virtual ENetMode GetInstanceNetMode() const;

	void RegisterSource(
		const FEMSInstanceSourceId& SourceId,
		UInstancedStaticMeshComponent* Component);

	/** Returns the currently registered persistent source identity for a component. */
	bool FindRegisteredSourceId(
		const UInstancedStaticMeshComponent* Component,
		FEMSInstanceSourceId& OutSourceId) const;

	/** Whether this machine may change authoritative instance state. */
	bool HasInstanceAuthority() const;

	/** Whether this manager owns persistent mutation in the current world. */
	bool CanMutateInstanceState() const
	{
		return bIsActiveManager && !bIsEndingPlay && HasInstanceAuthority();
	}

	/** A pending saved delta must be reconciled before gameplay replaces it. */
	bool CanMutateSourceState(const FEMSInstanceSourceId& SourceId) const;

	/**
	 * Whether this is a level-placed source with an identity that survives reload.
	 *
	 * World Partition actors use their actor-instance GUID and never a /Memory
	 * object path. Conventional placed actors may fall back to their object path
	 * when Unreal has no actor-instance GUID for that level type. Runtime-spawned
	 * owners are deliberately excluded.
	 */
	bool IsStableSourceOwner(const AActor* SourceOwner);

	/** Stable level identity. World Partition uses the persistent world scope, not a runtime cell GUID. */
	static FName MakeLevelIdentity(ULevel* Level);

	/**
	 * Builds the persistent owner portion of a source identity.
	 *
	 * World Partition requires a valid actor-instance GUID. The soft path is only
	 * populated as a fallback for conventional levels where it is itself stable.
	 */
	static bool BuildStableOwnerIdentity(
		const AActor* SourceOwner,
		FGuid& OutOwnerInstanceGuid,
		FSoftObjectPath& OutOwnerPath);

	void LogSourceIssue(
		const FEMSInstanceSourceId& SourceId,
		const FText& Reason) const;

private:
	TArray<FEMSInstanceSourceDelta> DeferredSavedDeltas;
	bool bHasDeferredSavedDeltas = false;
	bool bCapturingForSave = false;
	FTimerHandle DeferredDeltasTimer;
#if WITH_DEV_AUTOMATION_TESTS
	bool bForceEMSBusyForTests = false;
#endif
	const TArray<FEMSInstanceSourceDelta>& GetEffectiveSavedDeltas() const { return bHasDeferredSavedDeltas ? DeferredSavedDeltas : SavedDeltas; }
	bool IsEMSBusy() const;
	void ApplyDeferredSavedDeltas();
	struct FResolvedInstance
	{
		FTransform Transform = FTransform::Identity;
		EMSAddons::Instances::FCanonicalTransform Canonical;
		FEMSInstanceKey Key;
		TArray<float> CustomData;
		FEMSInstanceGameplayData GameplayData;
		int32 RuntimeIndex = INDEX_NONE;
	};

	struct FResolvedSourceState
	{
		TArray<FResolvedInstance> Instances;
		uint64 BaselineSignature = 0;
		int32 CustomDataFloatCount = 0;
		bool bIsValid = true;
		bool bOrdinalOverflow = false;
	};

	/**
	 * Runtime index to persistent key, built once per component instead of per
	 * lookup.
	 *
	 * The duplicate ordinal is positional, so resolving one instance's key used
	 * to rescan every earlier instance. That made a single Blueprint call on a
	 * large foliage component walk the whole instance list.
	 *
	 * A fast hash of the complete instance buffer detects external edits,
	 * including a different instance moving into or out of this one's duplicate
	 * group. World-space keys also depend on the component transform. The cache
	 * is dropped outright on mutations the manager performs.
	 */
	struct FInstanceKeyCache
	{
		int32 InstanceCount = 0;
		uint64 LayoutHash = 0;
		FTransform ComponentTransform = FTransform::Identity;
		TArray<EMSAddons::Instances::FCanonicalTransform> CanonicalByRuntimeIndex;
		TArray<FEMSInstanceKey> KeysByRuntimeIndex;
	};

	/**
	 * What a source looked like when its delta was last captured and committed.
	 *
	 * A save rebuilds, sorts and diffs every instance of every loaded source. Most
	 * sources do not change between two saves, and one pass over their raw buffers
	 * proves that far more cheaply, so their committed delta is kept as it is.
	 */
	struct FCaptureStamp
	{
		FObjectKey Component;
		uint64 BufferHash = 0;
		uint64 BaselineSignature = 0;
		int32 BaselineCount = 0;
		int32 InstanceCount = 0;
		int32 CustomDataFloatCount = 0;
		FTransform ComponentTransform = FTransform::Identity;

		bool Matches(const FCaptureStamp& Other) const
		{
			return Component == Other.Component
				&& BufferHash == Other.BufferHash
				&& BaselineSignature == Other.BaselineSignature
				&& BaselineCount == Other.BaselineCount
				&& InstanceCount == Other.InstanceCount
				&& CustomDataFloatCount == Other.CustomDataFloatCount
				&& ComponentTransform.Equals(Other.ComponentTransform, 0.0);
		}
	};
	static FCaptureStamp MakeCaptureStamp(
		const UInstancedStaticMeshComponent* Component,
		const FResolvedSourceState& Baseline,
		bool bWorldSpace);
	/** Dropped for a source whenever its gameplay data changes, which no buffer shows. */
	TMap<FEMSInstanceSourceId, FCaptureStamp> CaptureStamps;

	static constexpr int32 MaxSourceDeltas = 4096;
	static constexpr int32 MaxTotalChangedInstances = 500000;
	static constexpr int32 MaxCustomDataFloatsPerInstance = 64;
	static constexpr int32 MaxGameplayValuesPerInstance = 32;

	TMap<FEMSInstanceSourceId, TWeakObjectPtr<UInstancedStaticMeshComponent>>
		LoadedSources;
	TMap<FEMSInstanceSourceId, FResolvedSourceState> SourceBaselines;
	/**
	 * Keeps track of levels that still hold mutated components in memory (e.g.
	 * LoadedNotVisible) so loading an earlier save without their deltas does not
	 * drop their authored baselines before those levels are actually unloaded.
	 */
	TMap<FEMSInstanceSourceId, TWeakObjectPtr<ULevel>> MutatedBaselineLevels;
	/**
	 * Sources already reconciled since the current load began.
	 *
	 * Keyed by identity alone. Tracking the component object here as well would
	 * mean a foliage component swap looked like a source that still needed
	 * restoring, and the reconcile would then revert unsaved gameplay changes.
	 * A source that leaves the loaded world is dropped by ForgetSource.
	 */
	TSet<FEMSInstanceSourceId> RestoredSources;

	/**
	 * Sources whose saved delta was rejected or failed to reconcile since the
	 * current load began.
	 *
	 * Capture keeps the saved delta of any other unsettled source, because that
	 * source still shows authored content rather than the state the save holds.
	 * A rejected delta can never apply, so these are captured instead of letting
	 * it block the source from persisting anything again.
	 */
	TSet<FEMSInstanceSourceId> FailedRestoreSources;
	TSet<FEMSInstanceSourceId> AmbiguousSources;
	TMap<FObjectKey, FEMSInstanceSourceId> SourceIdsByComponent;
	TMap<FEMSInstanceSourceId, TMap<FEMSInstanceKey, FEMSInstanceGameplayData>>
		LiveGameplayData;
	mutable TMap<FObjectKey, FInstanceKeyCache> InstanceKeyCaches;

	FDelegateHandle StreamingStateChangedHandle;
	FDelegateHandle BeginMakingInvisibleHandle;

	FEMSAddonResult LastRestoreResult;
	FEMSAddonResult LastCaptureResult;
	int32 SkippedCaptureSources = 0;
	int32 UnstableSourceOwners = 0;

	/** Frame of the last discovery pass, so a recovery pass runs at most once. */
	uint64 LastSourceRefreshFrame = 0;

	bool bIsActiveManager = false;
	bool bRestorePending = false;
	bool bIsEndingPlay = false;
	bool bHandlingStreamingEvent = false;
	bool bStreamingRestoreQueued = false;

	/** Whether any source was skipped since the current load began. */
	bool bHadSkippedRestoreSource = false;

	FResolvedSourceState BuildResolvedSourceState(
		const UInstancedStaticMeshComponent* Component,
		bool bWorldSpace) const;
	void AttachAndPruneGameplayData(
		const FEMSInstanceSourceId& SourceId,
		FResolvedSourceState& InOutState);
	FEMSInstanceSourceDelta BuildDelta(
		const FEMSInstanceSourceId& SourceId,
		const FResolvedSourceState& Baseline,
		const FResolvedSourceState& Current) const;
	FResolvedSourceState BuildTargetState(
		const FResolvedSourceState& Baseline,
		const FEMSInstanceSourceDelta* Delta) const;
	bool ValidateDelta(
		const FEMSInstanceSourceDelta& Delta,
		const FResolvedSourceState& Baseline,
		int32& InOutTotalChanges) const;
	bool ReconcileSource(
		const FEMSInstanceSourceId& SourceId,
		const FEMSInstanceSourceDelta* Delta,
		UInstancedStaticMeshComponent* Component,
		const FResolvedSourceState& Baseline);
	void RebuildGameplayData(
		const FEMSInstanceSourceId& SourceId,
		const FResolvedSourceState& Target,
		const FResolvedSourceState& Verified);

	/**
	 * Streaming notifications come from the level-streaming delegates rather than
	 * FWorldDelegates. World Partition runtime cells never broadcast
	 * LevelAddedToWorld/LevelComponentsUpdated/PreLevelRemovedFromWorld, so a
	 * handshake built on those never fired for a partitioned world at all. These
	 * cover conventional streaming levels and World Partition cells alike.
	 */
	void HandleLevelStreamingStateChanged(
		UWorld* World,
		const ULevelStreaming* StreamingLevel,
		ULevel* Level,
		ELevelStreamingState PreviousState,
		ELevelStreamingState NewState);

	void HandleLevelBeginMakingInvisible(
		UWorld* World,
		const ULevelStreaming* StreamingLevel,
		ULevel* Level);

	/**
	 * Queues a level that became visible for discovery and restore on the next
	 * tick, or only reschedules the pass when Level is null.
	 */
	void QueueStreamingRestore(ULevel* Level);

	/** Discovers the queued levels and restores what they brought in. */
	void ProcessArrivedLevels();

	/** Reads baselines for registered sources that do not have one yet. */
	void EnsureSourceBaselines();

	void ForgetSource(const FEMSInstanceSourceId& SourceId);

	/** Levels that became visible since the last streaming pass. */
	TArray<TWeakObjectPtr<ULevel>> ArrivedLevels;

	/** Ticks spent waiting for an arrived level to finish assembling. */
	int32 ArrivedLevelWaitTicks = 0;

	/** Whether a full discovery has run, which level-scoped discovery extends. */
	bool bHasDiscoveredWorld = false;

public:
#if WITH_DEV_AUTOMATION_TESTS
	int32 GetBaselineCacheCountForTesting() const { return SourceBaselines.Num(); }
	int32 GetInstanceKeyCacheCountForTesting() const { return InstanceKeyCaches.Num(); }
	void QueueLevelArrivedForTesting(ULevel* Level) { QueueStreamingRestore(Level); }

	/** Runs the streaming-arrival pass for Level synchronously. */
	void SimulateLevelArrivedForTesting(ULevel* Level)
	{
		ArrivedLevels.AddUnique(Level);
		ProcessArrivedLevels();
	}
#endif

private:

	/** Applies one reconciliation pass to a component. */
	bool ApplyInstanceMutations(
		UInstancedStaticMeshComponent* Component,
		const TArray<int32>& InstanceIndicesToRemove,
		const TArray<FTransform>& TransformsToAdd,
		bool bWorldSpace) const;

	const FInstanceKeyCache* GetInstanceKeyCache(
		const UInstancedStaticMeshComponent* Component,
		int32 QueriedInstanceIndex,
		const EMSAddons::Instances::FCanonicalTransform& QueriedCanonical,
		bool bWorldSpace) const;
	void InvalidateInstanceKeyCaches();

	bool ResolveCurrentInstanceKey(
		const UInstancedStaticMeshComponent* Component,
		int32 InstanceIndex,
		FEMSInstanceSourceId& OutSourceId,
		FEMSInstanceKey& OutKey) const;
	bool IsValidGameplayData(const FEMSInstanceGameplayData& GameplayData) const;
	bool WriteInstanceGameplayData(
		UInstancedStaticMeshComponent* Component,
		int32 InstanceIndex,
		TFunctionRef<bool(FEMSInstanceGameplayData&)> Mutator);
};
