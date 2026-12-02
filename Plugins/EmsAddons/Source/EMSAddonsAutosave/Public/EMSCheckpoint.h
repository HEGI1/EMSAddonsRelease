//Easy Multi Save Addons - Copyright (C) 2026 by Michael Hegemann.
#pragma once

#include "CoreMinimal.h"
#include "EMSActorSaveInterface.h"
#include "EMSAutosaveTypes.h"
#include "GameFramework/Actor.h"
#include "EMSCheckpoint.generated.h"

class APawn;
class APlayerController;
class UBillboardComponent;
class UBoxComponent;
class UEMSAutosaveSubsystem;

DECLARE_DYNAMIC_MULTICAST_DELEGATE(FEMSCheckpointActorActivated);

/** Level-placed checkpoint actor that can activate from player overlap or an explicit Blueprint call. */
UCLASS(Blueprintable, ClassGroup = (EasyMultiSave), meta = (DisplayName = "EMS Checkpoint"))
class EMSADDONSAUTOSAVE_API AEMSCheckpoint : public AActor, public IEMSActorSaveInterface
{
	GENERATED_BODY()

public:
	AEMSCheckpoint();

	/** Trigger volume used for optional player-overlap activation. Resize it to define the checkpoint area. */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "EMS Addons|Autosave and Checkpoints|Components")
	TObjectPtr<UBoxComponent> Trigger;

#if WITH_EDITORONLY_DATA
	UPROPERTY()
	TObjectPtr<UBillboardComponent> CheckpointSprite;
#endif

	/** Persistent checkpoint identity. IDs must be unique within a world and are generated automatically. */
	UPROPERTY(VisibleInstanceOnly, BlueprintReadOnly, Category = "EMS Addons|Autosave and Checkpoints|Identity")
	FGuid CheckpointId;

	/** Optional save-menu display name, copied into this checkpoint's record and slot details. Does not change its EMS slot. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "EMS Addons|Autosave and Checkpoints|Identity")
	FText DisplayName;

	/**
	 * Names the EMS slot this checkpoint saves into: "<profile>_checkpoint" when empty, otherwise
	 * "<profile>_checkpoint_<checkpoint slot name>". Generated IDs are lowercase; existing saves keep
	 * their original spelling. Checkpoints sharing a name replace each other's save.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "EMS Addons|Autosave and Checkpoints|Identity")
	FString CheckpointSlotName;

	/**
	 * Automatically activates this checkpoint when a player's pawn genuinely enters the Trigger volume after
	 * startup/loading. Any player-controlled pawn counts; activation itself only happens on the server.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "EMS Addons|Autosave and Checkpoints|Activation")
	bool bActivateOnPlayerOverlap = true;

	/**
	 * Prevents this checkpoint from activating more than once until Reset Checkpoint is called. The
	 * already-activated state is part of the saved game, so it survives any save/load, not only a
	 * checkpoint load - walking back into a passed checkpoint after an unrelated normal save still refuses.
	 * When disabled, every accepted re-entry is treated as a fresh checkpoint capture and can save again.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "EMS Addons|Autosave and Checkpoints|Activation")
	bool bTriggerOnce = true;

	/** Fired after this actor successfully activates a checkpoint request. */
	UPROPERTY(BlueprintAssignable, Category = "EMS Addons|Autosave and Checkpoints|Events")
	FEMSCheckpointActorActivated OnCheckpointActivated;

	/**
	 * Activates this checkpoint explicitly and saves the configured EMS data.
	 * Returns true when the checkpoint system accepts the activation. Trigger Once and pending-state rules still apply.
	 * Always false on Excluded Maps.
	 */
	UFUNCTION(BlueprintCallable, Category = "EMS Addons|Autosave and Checkpoints|Checkpoint", meta = (DisplayName = "Activate Checkpoint"))
	bool ActivateCheckpoint();

	/** Clears this actor's transient activation state and forces its next accepted activation to save again. */
	UFUNCTION(BlueprintCallable, Category = "EMS Addons|Autosave and Checkpoints|Checkpoint", meta = (DisplayName = "Reset Checkpoint"))
	void ResetCheckpoint();

	/** Becomes true when this checkpoint's save starts and returns to its prior value if that save fails. */
	UFUNCTION(BlueprintPure, Category = "EMS Addons|Autosave and Checkpoints|Checkpoint", meta = (DisplayName = "Was Activated This Session"))
	bool WasActivatedThisSession() const { return bActivatedThisSession; }

	/** Returns true while this checkpoint is waiting for its EMS save/metadata commit to finish. */
	UFUNCTION(BlueprintPure, Category = "EMS Addons|Autosave and Checkpoints|Checkpoint", meta = (DisplayName = "Is Activation Pending"))
	bool IsActivationPending() const { return bActivationPending; }

	/**
	 * Returns true when no other EMS Checkpoint in this world uses the same
	 * persistent ID.
	 *
	 * Authoring validation, reported through the Begin Play log rather than a
	 * Blueprint node. It iterates every checkpoint in the world, which is not a
	 * cost gameplay should be able to pay per frame.
	 */
	bool HasUniqueCheckpointId() const;

#if WITH_DEV_AUTOMATION_TESTS
	/** Drives the same restore path a completed checkpoint load drives. */
	void SimulateCheckpointRestoreForTesting(const FEMSCheckpointRecord& Checkpoint) { HandleCheckpointLoaded(Checkpoint); }

	/** True while a restored player still has to be placed at this checkpoint. */
	bool IsPlayerPlacementPendingForTesting() const { return bRestorePlayerToCenterOnArm; }

	bool PlaceRestoredPlayerForTesting(APawn* PlayerPawn) { return PlaceRestoredPlayer(PlayerPawn); }

	bool IsActivatingActorForTesting(const AActor* Actor) const { return IsPlayerPawn(Actor); }
#endif

#if WITH_EDITOR
	/** Generates a new persistent checkpoint ID. Use this to resolve an intentionally duplicated ID. */
	UFUNCTION(CallInEditor, Category = "EMS Addons|Autosave and Checkpoints|Identity", meta = (DisplayName = "Regenerate Checkpoint ID"))
	void RegenerateCheckpointId();

	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
	virtual void PostDuplicate(EDuplicateMode::Type DuplicateMode) override;
	virtual void PostEditImport() override;
#endif

	virtual void PostActorCreated() override;
	virtual void PostLoad() override;

protected:
	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;

private:
	friend class UEMSAutosaveSubsystem;

	//Deliberately not Transient: this has to survive a normal (non-checkpoint) save/load too,
	//otherwise a checkpoint the player already passed forgets that fact the moment any later,
	//unrelated save supersedes the stored checkpoint record, and can be triggered again.
	UPROPERTY(SaveGame)
	bool bActivatedThisSession = false;

	UPROPERTY(Transient)
	bool bActivationPending = false;

	UPROPERTY(Transient)
	bool bActivationSaving = false;

	UPROPERTY(Transient)
	bool bActivatedBeforePending = false;

	UPROPERTY(Transient)
	bool bForceSaveNextActivation = false;

	/** True while collision is deliberately disabled so EMS restoration cannot activate the checkpoint. */
	UPROPERTY(Transient)
	bool bWaitingForCheckpointLoad = false;

	/** One-shot request to place the restored local player at this checkpoint's trigger center before overlap is rearmed. */
	UPROPERTY(Transient)
	bool bRestorePlayerToCenterOnArm = false;

	/** Short-lived fallbacks used while EMS/player startup state is settling. */
	bool bLoadWatchScheduled = false;
	bool bArmWatchScheduled = false;
	bool bWaitingForPlayerPawn = false;
	FTimerHandle CheckpointMetadataWatchTimer;
	FTimerHandle ArmWatchTimer;
	ECollisionEnabled::Type SavedTriggerCollision = ECollisionEnabled::QueryOnly;

	void EnsureCheckpointId();
	void MarkActivationPending();
	void MarkActivationSaving();
	void MarkActivationCommitted();
	void MarkActivationFailed();
	bool MatchesCheckpointRecord(const FEMSCheckpointRecord& Checkpoint) const;
	void DisableTriggerForCheckpointLoad();
	void RestoreTriggerCollision();
	void ArmTriggerWhenPlayerReady();
	bool PlaceRestoredPlayer(APawn* PlayerPawn);

	/** Whether an actor is a pawn possessed by any player, local or remote. */
	static bool IsPlayerPawn(const AActor* Actor);

	/** The pawn of the player whose state EMS restores, which a load places here. */
	APawn* GetRestoredPlayerPawn() const;
	void ResolveArmWatch();
	void RefreshTriggerCollisionFromSaveData(UEMSAutosaveSubsystem* Autosave);
	void ScheduleLoadWatch();
	void ResolveLoadWatch();
	void ScheduleCheckpointMetadataWatch();
	void ResolveCheckpointMetadataWatch();

	/** Called by EMS after normal player state, including pawn transform, has been applied. */
	UFUNCTION()
	void HandleEMSPlayerLoaded(const APlayerController* LoadedPlayer);

	/** Invoked directly by UEMSAutosaveSubsystem before OnCheckpointLoaded broadcasts. */
	void HandleCheckpointLoaded(const FEMSCheckpointRecord& Checkpoint);

	UFUNCTION()
	void HandleTriggerBeginOverlap(
		UPrimitiveComponent* OverlappedComponent,
		AActor* OtherActor,
		UPrimitiveComponent* OtherComponent,
		int32 OtherBodyIndex,
		bool bFromSweep,
		const FHitResult& SweepResult);
};
