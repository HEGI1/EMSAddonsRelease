//Easy Multi Save Addons - Copyright (C) 2026 by Michael Hegemann.
#include "EMSLevelSequenceActor.h"

#include "Components/BillboardComponent.h"
#include "Components/SceneComponent.h"
#include "EMSAddonsAuthority.h"
#include "EMSAddonsGameThread.h"
#include "EMSAddonsLevelSequence.h"
#include "EMSLevelSequencePlayer.h"
#include "EMSMisc.h"
#include "EMSObject.h"
#include "EMSTypes.h"
#include "Engine/Level.h"
#include "Engine/Texture2D.h"
#include "Engine/World.h"
#include "LevelSequence.h"
#include "LevelSequencePlayer.h"
#include "MovieScene.h"
#include "MovieSceneObjectBindingID.h"
#include "MovieScenePossessable.h"
#include "MovieSceneSequencePlayer.h"
#include "UObject/ConstructorHelpers.h"

#define LOCTEXT_NAMESPACE "EMSLevelSequenceActor"

AEMSLevelSequenceActor::AEMSLevelSequenceActor(
	const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer.SetDefaultSubobjectClass<UEMSLevelSequencePlayer>(TEXT("AnimationPlayer")))
{
	PrimaryActorTick.bCanEverTick = false;
	LastRestoreResult = FEMSAddonResult::Success();

	if (!GetRootComponent())
	{
		SetRootComponent(
			CreateDefaultSubobject<USceneComponent>(TEXT("SequenceRoot")));
	}

#if WITH_EDITORONLY_DATA
	SequenceSprite = CreateEditorOnlyDefaultSubobject<UBillboardComponent>(
		TEXT("SequenceSprite"));
	if (SequenceSprite)
	{
		static ConstructorHelpers::FObjectFinder<UTexture2D> SequenceSpriteTexture(
			TEXT("/Engine/EditorResources/S_LevelSequence"));
		if (SequenceSpriteTexture.Succeeded())
		{
			SequenceSprite->SetSprite(SequenceSpriteTexture.Object);
		}

		SequenceSprite->SpriteInfo.Category = TEXT("EasyMultiSave");
		SequenceSprite->SpriteInfo.DisplayName =
			LOCTEXT("EMSSpriteCategory", "Easy Multi Save");
		SequenceSprite->bIsScreenSizeScaled = true;
		SequenceSprite->SetupAttachment(GetRootComponent());
	}
#endif
}

void AEMSLevelSequenceActor::BeginPlay()
{
	// A sublevel that is hidden and shown again routes End Play and then Begin
	// Play on the same actor, so this has to clear or the actor can never capture
	// or restore again for the rest of the session.
	bIsEndingPlay = false;
	bRuntimeHasStarted = false;
	bRuntimeFinished = false;
	bRuntimePlaybackActive = false;
	RuntimeRequestedLoopCount = PlaybackSettings.LoopCount.Value;
	RuntimeCompletedLoops = 0;
	LastObservedNativeLoopCount = 0;

	const bool bHasAuthority =
		EMSAddons::HasPersistenceAuthority(this, GetLevelSequenceNetMode());
	if (bHasAuthority)
	{
		InitializeAutoPlayGateForBeginPlay();
	}

	Super::BeginPlay();

	BindSequencePlayerDelegates();
	if (bHasAuthority)
	{
		BindEMSCompletionDelegates();
		ScheduleInitialAutoPlay();
	}
}

void AEMSLevelSequenceActor::InitializeAutoPlayGateForBeginPlay()
{
	if (!bAutoPlaySuppressed)
	{
		bAuthoredAutoPlay = PlaybackSettings.bAutoPlay;
	}
	PlaybackSettings.bAutoPlay = false;
	bAutoPlaySuppressed = true;
	if (!bRestoreRequested)
	{
		bInitialAutoPlayDecisionPending = true;
		bInitialAutoPlayDecisionFinal = false;
		InitialAutoPlayWaitStartSeconds = GetDeferralClockSeconds();
	}
}

double AEMSLevelSequenceActor::GetDeferralClockSeconds() const
{
	const UWorld* World = GetWorld();
	return World ? World->GetTimeSeconds() : 0.0;
}

void AEMSLevelSequenceActor::EndPlay(
	const EEndPlayReason::Type EndPlayReason)
{
	bIsEndingPlay = true;
	CancelPendingRestore(true);

	if (UWorld* World = GetWorld())
	{
		World->GetTimerManager().ClearTimer(InitialAutoPlayTimer);
	}
	bInitialAutoPlayDecisionPending = false;

	// The next Begin Play reads PlaybackSettings.bAutoPlay back as the authored
	// setting, and a hidden sublevel shows again on the same actor. Leaving the
	// suppression placeholder in it would make that read record the placeholder
	// as the designer's choice and turn autoplay off for good.
	ReleaseAutoPlaySuppression();

	// This request belongs to the lifecycle that is ending. Left set, it makes
	// the next Begin Play skip scheduling its autoplay gate at all.
	bRestoreRequested = false;
	bLevelLoadCompletionReceived = false;

	UnbindEMSCompletionDelegates();
	UnbindSequencePlayerDelegates();
	Super::EndPlay(EndPlayReason);
}

void AEMSLevelSequenceActor::Destroyed()
{
	bIsEndingPlay = true;
	CancelPendingRestore(true);
	UnbindEMSCompletionDelegates();
	UnbindSequencePlayerDelegates();
	Super::Destroyed();
}

void AEMSLevelSequenceActor::PlayLooping(const int32 NumLoops)
{
	ULevelSequencePlayer* Player = GetPersistenceSequencePlayer();
	if (!Player)
	{
		InitializePlayer();
		BindSequencePlayerDelegates();
		Player = GetPersistenceSequencePlayer();
	}

	if (!Player || !Player->IsValid())
	{
		return;
	}

	RuntimeRequestedLoopCount = FMath::Max(-1, NumLoops);
	RuntimeCompletedLoops = 0;
	BindSequencePlayerDelegates();
	UEMSLevelSequencePlayer* EMSPlayer = Cast<UEMSLevelSequencePlayer>(Player);
	LastObservedNativeLoopCount = EMSPlayer ? EMSPlayer->GetCompletedLoopCount() : 0;
	if (EMSPlayer)
	{
		// UMovieSceneSequencePlayer::PlayLooping preserves bReversePlayback; reset to forward
		// so PlayLooping matches its documented forward-playback behavior.
		EMSPlayer->RestorePlaybackDirection(false);
	}
	Player->SetPlayRate(FMath::Abs(Player->GetPlayRate()));
	// Play/Pause delegates can be deferred by sequence evaluation. Keep the run
	// active until Stop/Finished instead of relying on a timely pause callback.
	bRuntimePlaybackActive = true;
	Player->PlayLooping(RuntimeRequestedLoopCount);
}

bool AEMSLevelSequenceActor::CanAccessLevelSequence(
	FText& OutReason,
	const bool bRequirePlayer) const
{
	if (!IsInGameThread())
	{
		OutReason = LOCTEXT(
			"LevelSequenceGameThreadOnly",
			"Level Sequence save state must be accessed on the game thread.");
		return false;
	}

	if (HasAnyFlags(RF_ClassDefaultObject) || bIsEndingPlay)
	{
		OutReason = LOCTEXT(
			"LevelSequenceUnavailable",
			"The Level Sequence Actor is unavailable or ending play.");
		return false;
	}

	if (!EMSAddons::HasPersistenceAuthority(this, GetLevelSequenceNetMode()))
	{
		OutReason = LOCTEXT(
			"LevelSequenceAuthorityOnly",
			"Only the authoritative Level Sequence Actor may capture or restore persistent playback state. Persistent state is server-authoritative and is never captured or restored on a client.");
		return false;
	}

	if (!GetSequence())
	{
		OutReason = LOCTEXT(
			"LevelSequenceMissingAsset",
			"The actor has no Level Sequence asset.");
		return false;
	}

	if (bRequirePlayer)
	{
		const ULevelSequencePlayer* Player = GetPersistenceSequencePlayer();
		if (!Player || !Player->IsValid() || Player->GetSequence() != GetSequence())
		{
			OutReason = LOCTEXT(
				"LevelSequenceMissingPlayer",
				"The Level Sequence player is not initialized for the assigned asset.");
			return false;
		}
	}

	OutReason = FText::GetEmpty();
	return true;
}

bool AEMSLevelSequenceActor::CaptureLevelSequenceState()
{
	// EMS can finish its load before delayed bindings become available. Until
	// restoration finishes, the live player is not the state we intend to save,
	// and after a restore that timed out it is the fallback autoplay instead.
	if (bRestoreRequested
		|| IsLevelSequenceRestorePending()
		|| bApplyingRestore
		|| bPreserveUnrestoredState)
	{
		return false;
	}

	FText Reason;
	if (!CanAccessLevelSequence(Reason, true))
	{
		LogRestoreIssue(Reason);
		return false;
	}

	BindSequencePlayerDelegates();
	HandleSequenceLooped();
	ULevelSequencePlayer* Player = GetPersistenceSequencePlayer();
	if (!Player)
	{
		return false;
	}

	const FQualifiedFrameTime CurrentTime = Player->GetCurrentTime();
	if (!CurrentTime.Rate.IsValid()
		|| !FMath::IsFinite(CurrentTime.Time.GetSubFrame())
		|| !FMath::IsFinite(Player->GetPlayRate()))
	{
		LogRestoreIssue(LOCTEXT(
			"LevelSequenceInvalidRuntimeState",
			"The Level Sequence player returned an invalid time or play rate."));
		return false;
	}

	FEMSLevelSequencePlaybackState CapturedState;
	CapturedState.bHasValidData = true;
	CapturedState.SetPosition(CurrentTime.Time);
	CapturedState.SetTickResolution(CurrentTime.Rate);
	CapturedState.PlayRate = Player->GetPlayRate();
	CapturedState.bReversePlayback =
		Player->IsReversed() != (CapturedState.PlayRate < 0.0f);
	const UEMSLevelSequencePlayer* EMSPlayer = Cast<UEMSLevelSequencePlayer>(Player);
	if (EMSPlayer && !bRuntimeFinished && (Player->IsPlaying() || Player->IsPaused()))
	{
		// Native PlayLooping can also change the loop budget of an active run
		// without firing OnPlay again. A restored player holds only its remaining budget.
		const int32 PreviousLoops = FMath::Max(0, RuntimeCompletedLoops - LastObservedNativeLoopCount);
		const int32 NativeRequest = FMath::Max(-1, EMSPlayer->GetRequestedLoopCount());
		const int32 ExpectedRequest = RuntimeRequestedLoopCount < 0
			? -1 : FMath::Max(0, RuntimeRequestedLoopCount - PreviousLoops);
		if (NativeRequest != ExpectedRequest)
		{
			RuntimeRequestedLoopCount = NativeRequest < 0
				? -1 : static_cast<int32>(FMath::Min<int64>(MAX_int32, int64(NativeRequest) + PreviousLoops));
		}
	}
	CapturedState.RequestedLoopCount = FMath::Max(-1, RuntimeRequestedLoopCount);
	CapturedState.CompletedLoops = FMath::Max(0, RuntimeCompletedLoops);
	CapturedState.SequenceAsset = FSoftObjectPath(GetSequence());

	if (bRuntimeFinished)
	{
		CapturedState.PlaybackStatus =
			EEMSLevelSequencePlaybackStatus::Finished;
	}
	else if (Player->IsPlaying())
	{
		CapturedState.PlaybackStatus =
			EEMSLevelSequencePlaybackStatus::Playing;
	}
	else if (Player->IsPaused())
	{
		CapturedState.PlaybackStatus =
			EEMSLevelSequencePlaybackStatus::Paused;
	}
	else
	{
		CapturedState.PlaybackStatus =
			EEMSLevelSequencePlaybackStatus::Stopped;
	}

	CapturedState.bHasStarted =
		bRuntimeHasStarted
		|| (EMSPlayer && EMSPlayer->HasEvaluatedPlaybackPosition())
		|| CapturedState.PlaybackStatus
			!= EEMSLevelSequencePlaybackStatus::Stopped;
	bRuntimePlaybackActive = Player->IsPlaying() || Player->IsPaused();

	PersistedState = MoveTemp(CapturedState);
	LastRestoreResult = FEMSAddonResult::Success();
	return true;
}

bool AEMSLevelSequenceActor::ValidateStateInternal(
	FText& OutReason,
	const bool bRequirePlayer) const
{
	if (!CanAccessLevelSequence(OutReason, bRequirePlayer))
	{
		return false;
	}

	if (!PersistedState.bHasValidData)
	{
		OutReason = LOCTEXT(
			"LevelSequenceEmptyState",
			"No valid Level Sequence playback state has been captured or loaded.");
		return false;
	}

	if (PersistedState.Version < FEMSLevelSequencePlaybackState::MinimumSupportedVersion
		|| PersistedState.Version > FEMSLevelSequencePlaybackState::CurrentVersion)
	{
		OutReason = FText::Format(
			LOCTEXT(
				"LevelSequenceUnsupportedVersion",
				"Unsupported Level Sequence state version {0}."),
			FText::AsNumber(PersistedState.Version));
		return false;
	}

	switch (PersistedState.PlaybackStatus)
	{
	case EEMSLevelSequencePlaybackStatus::Stopped:
	case EEMSLevelSequencePlaybackStatus::Paused:
	case EEMSLevelSequencePlaybackStatus::Playing:
	case EEMSLevelSequencePlaybackStatus::Finished:
		break;
	default:
		OutReason = LOCTEXT(
			"LevelSequenceInvalidPlaybackStatus",
			"The saved Level Sequence state contains an invalid playback status.");
		return false;
	}

	if (PersistedState.SequenceAsset.IsNull()
		|| PersistedState.SequenceAsset != FSoftObjectPath(GetSequence()))
	{
		OutReason = LOCTEXT(
			"LevelSequenceAssetMismatch",
			"The saved and assigned Level Sequence assets differ.");
		return false;
	}

	if (!PersistedState.HasValidTimeScalars()
		|| !FMath::IsFinite(PersistedState.PlayRate)
		|| PersistedState.CompletedLoops < 0
		|| (PersistedState.Version >= 3 && PersistedState.RequestedLoopCount < -1))
	{
		OutReason = LOCTEXT(
			"LevelSequenceInvalidState",
			"The saved Level Sequence state contains an invalid time, rate, or loop count.");
		return false;
	}

	OutReason = FText::GetEmpty();
	return true;
}

bool AEMSLevelSequenceActor::ValidateLevelSequenceState(
	FText& OutReason) const
{
	return ValidateStateInternal(OutReason, true);
}

bool AEMSLevelSequenceActor::AreRootPossessableBindingsReady() const
{
	ULevelSequencePlayer* Player = GetPersistenceSequencePlayer();
	ULevelSequence* Sequence = GetSequence();
	UMovieScene* MovieScene = Sequence ? Sequence->GetMovieScene() : nullptr;
	if (!Player || !MovieScene)
	{
		return false;
	}

	for (int32 Index = 0; Index < MovieScene->GetPossessableCount(); ++Index)
	{
		const FMovieScenePossessable& Possessable =
			MovieScene->GetPossessable(Index);

		// Child possessables owned by a Spawnable (e.g. a Spawnable camera's
		// CameraComponent) have no bound object until playback spawns that actor.
		bool bOwnedBySpawnable = false;
		FGuid ParentGuid = Possessable.GetParent();
		for (int32 Depth = 0; ParentGuid.IsValid() && Depth < 64; ++Depth)
		{
			if (MovieScene->FindSpawnable(ParentGuid) != nullptr)
			{
				bOwnedBySpawnable = true;
				break;
			}
			const FMovieScenePossessable* ParentPossessable =
				MovieScene->FindPossessable(ParentGuid);
			ParentGuid = ParentPossessable ? ParentPossessable->GetParent() : FGuid();
		}
		if (bOwnedBySpawnable)
		{
			continue;
		}

		const FMovieSceneObjectBindingID BindingId(
			UE::MovieScene::FFixedObjectBindingID(
				Possessable.GetGuid(),
				MovieSceneSequenceID::Root));

		if (Player->GetBoundObjects(BindingId).IsEmpty())
		{
			return false;
		}
	}

	return true;
}

bool AEMSLevelSequenceActor::IsLevelSequenceRuntimeReadyForRestore(
	bool& bOutWaitingForBindings) const
{
	bOutWaitingForBindings = false;

	const ULevelSequencePlayer* Player = GetPersistenceSequencePlayer();
	if (!Player || !Player->IsValid() || Player->GetSequence() != GetSequence())
	{
		return false;
	}

	if ((PersistedState.bHasStarted || PersistedState.PlaybackStatus != EEMSLevelSequencePlaybackStatus::Stopped)
		&& !AreRootPossessableBindingsReady())
	{
		bOutWaitingForBindings = true;
		return false;
	}

	return true;
}

bool AEMSLevelSequenceActor::IsRelevantEMSLoadActive() const
{
	const ULevel* OwningLevel = GetLevel();
	if (OwningLevel
		&& FAsyncSaveHelpers::IsStreamAutoLoadActive(OwningLevel))
	{
		return true;
	}

	if (FAsyncSaveHelpers::IsAsyncLoadTaskActive(
		ESaveGameMode::MODE_Level,
		false))
	{
		return true;
	}

	const UEMSObject* EMS = BoundEMSObject
		? BoundEMSObject.Get()
		: UEMSObject::Get(this);
	return EMS
		&& EMS->AutoSaveLoadWorldPartition()
		&& !UEMSObject::SkipInitialWorldPartitionLoad()
		&& !EMS->WorldPartitionLoadComplete();
}

bool AEMSLevelSequenceActor::ApplyPersistedState(FText& OutReason)
{
	if (!ValidateStateInternal(OutReason, true))
	{
		return false;
	}

	ULevelSequencePlayer* Player = GetPersistenceSequencePlayer();
	if (!Player)
	{
		OutReason = LOCTEXT(
			"LevelSequencePlayerLost",
			"The Level Sequence player became unavailable during restoration.");
		return false;
	}

	const FQualifiedFrameTime CurrentTime = Player->GetCurrentTime();
	const FQualifiedFrameTime StartTime = Player->GetStartTime();
	const FQualifiedFrameTime EndTime = Player->GetEndTime();
	if (!CurrentTime.Rate.IsValid()
		|| !StartTime.Rate.IsValid()
		|| !EndTime.Rate.IsValid())
	{
		OutReason = LOCTEXT(
			"LevelSequenceInvalidPlaybackRange",
			"The Level Sequence player has an invalid playback range.");
		return false;
	}

	FFrameTime TargetTime = FFrameRate::TransformTime(
		PersistedState.GetPosition(),
		PersistedState.GetTickResolution(),
		CurrentTime.Rate);

	const FFrameTime RangeStart = FFrameRate::TransformTime(
		StartTime.Time,
		StartTime.Rate,
		CurrentTime.Rate);
	const FFrameTime RangeEnd = FFrameRate::TransformTime(
		EndTime.Time,
		EndTime.Rate,
		CurrentTime.Rate);

	const double TargetDecimal = TargetTime.AsDecimal();
	const double StartDecimal = RangeStart.AsDecimal();
	const double EndDecimal = RangeEnd.AsDecimal();
	if (!FMath::IsFinite(TargetDecimal)
		|| !FMath::IsFinite(StartDecimal)
		|| !FMath::IsFinite(EndDecimal)
		|| StartDecimal > EndDecimal)
	{
		OutReason = LOCTEXT(
			"LevelSequenceInvalidConvertedTime",
			"The saved Level Sequence time could not be converted into the current playback range.");
		return false;
	}

	if (TargetDecimal < StartDecimal || TargetDecimal > EndDecimal)
	{
		TargetTime = FFrameTime::FromDecimal(
			FMath::Clamp(TargetDecimal, StartDecimal, EndDecimal));

		UE_LOG(
			LogEMSAddonsLevelSequence,
			Warning,
			TEXT("Saved Level Sequence position was clamped to the current range. Actor=%s Asset=%s Saved=%s Target=%s Range=[%s,%s]"),
			*GetPathName(),
			*PersistedState.SequenceAsset.ToString(),
			*LexToShortString(PersistedState.GetPosition()),
			*LexToShortString(TargetTime),
			*LexToShortString(RangeStart),
			*LexToShortString(RangeEnd));
	}

	TGuardValue<bool> ApplyingRestore(bApplyingRestore, true);
	const int32 RequestedLoopCount = PersistedState.Version >= 3
		? PersistedState.RequestedLoopCount
		: PlaybackSettings.LoopCount.Value;
	if (!PersistedState.bHasStarted && PersistedState.PlaybackStatus == EEMSLevelSequencePlaybackStatus::Stopped)
	{
		// A pristine player has no evaluation to restore. Seeking would overwrite
		// EMS-restored properties of keep-state bindings, even at the first frame.
		if (Player->IsPlaying() || Player->IsPaused())
		{
			Player->StopAtCurrentTime();
		}
		if (UEMSLevelSequencePlayer* EMSPlayer = Cast<UEMSLevelSequencePlayer>(Player))
		{
			if (bRuntimeHasStarted || EMSPlayer->HasEvaluatedPlaybackPosition() || CurrentTime.Time != TargetTime)
			{
				EMSPlayer->ResetPlaybackPositionWithoutEvaluation(TargetTime);
			}
			EMSPlayer->RestorePlaybackDirection(PersistedState.bReversePlayback);
		}
		Player->SetPlayRate(FMath::Abs(PersistedState.PlayRate));
		bRuntimeHasStarted = false;
		bRuntimePlaybackActive = false;
		bRuntimeFinished = false;
		RuntimeRequestedLoopCount = RequestedLoopCount;
		RuntimeCompletedLoops = 0;
		LastObservedNativeLoopCount = 0;
		OutReason = FText::GetEmpty();
		return true;
	}

	Player->StopAtCurrentTime();
	int32 RemainingLoopCount = RequestedLoopCount;
	if (RemainingLoopCount >= 0)
	{
		RemainingLoopCount = FMath::Max(
			0,
			RemainingLoopCount - PersistedState.CompletedLoops);
	}

	// The player keeps the authored loop count. The remaining budget belongs to
	// the restored run only, so it is passed through PlayLooping below, which the
	// engine reverts when that run stops. Writing it here would shorten every later
	// replay. The seek below is not affected: loops are only counted while playing.
	FMovieSceneSequencePlaybackSettings RestoredSettings = PlaybackSettings;
	RestoredSettings.bAutoPlay = false;
	RestoredSettings.PlayRate = FMath::Abs(PersistedState.PlayRate);

	Player->SetPlaybackSettings(RestoredSettings);
	Player->SetPlayRate(RestoredSettings.PlayRate);
	if (UEMSLevelSequencePlayer* EMSPlayer = Cast<UEMSLevelSequencePlayer>(Player))
	{
		// Stopped/finished states need direction too. ChangePlaybackDirection
		// starts playback, so restore the internal flag without starting play.
		EMSPlayer->RestorePlaybackDirection(PersistedState.bReversePlayback);
	}

	const EUpdatePositionMethod UpdateMethod =
		PositionRestorePolicy
			== EEMSLevelSequencePositionRestorePolicy::JumpAndEvaluate
		? EUpdatePositionMethod::Jump
		: EUpdatePositionMethod::Play;

	FMovieSceneSequencePlaybackParams PlaybackParams(
		TargetTime,
		UpdateMethod);
	PlaybackParams.bHasJumped =
		UpdateMethod == EUpdatePositionMethod::Jump;
	Player->SetPlaybackPosition(PlaybackParams);
	const FFrameTime ExpectedTime = Player->GetCurrentTime().Time;

	const auto PauseAtRestoredTime = [Player, &PlaybackParams, ExpectedTime](
		const int32 LoopCount,
		const bool bReverse)
	{
		Player->PlayLooping(LoopCount);
		if (bReverse != Player->IsReversed())
		{
			Player->ChangePlaybackDirection();
		}
		Player->Pause();
		// PlayInternal wraps a cursor already sitting at LastValidTime (forward) or
		// StartTime (reverse) to the opposite end. Restore the exact saved cursor.
		if (Player->GetCurrentTime().Time != ExpectedTime)
		{
			Player->SetPlaybackPosition(PlaybackParams);
		}
	};

	if (PersistedState.PlaybackStatus == EEMSLevelSequencePlaybackStatus::Finished)
	{
		if (PlaybackSettings.bPauseAtEnd)
		{
			PauseAtRestoredTime(0, PersistedState.bReversePlayback);
		}
		else
		{
			Player->StopAtCurrentTime();
		}
		bRuntimeFinished = true;
	}
	else if (
		PersistedState.PlaybackStatus
			== EEMSLevelSequencePlaybackStatus::Playing
		&& bResumeIfPlaying)
	{
		Player->PlayLooping(RemainingLoopCount);
		if (PersistedState.bReversePlayback != Player->IsReversed())
		{
			Player->ChangePlaybackDirection();
		}

		bRuntimeFinished = false;
	}
	else if (
		PersistedState.PlaybackStatus
			== EEMSLevelSequencePlaybackStatus::Paused
		|| PersistedState.PlaybackStatus
			== EEMSLevelSequencePlaybackStatus::Playing)
	{
		PauseAtRestoredTime(RemainingLoopCount, PersistedState.bReversePlayback);
		bRuntimeFinished = false;
	}
	else
	{
		Player->StopAtCurrentTime();
		bRuntimeFinished = false;
	}

	bRuntimeHasStarted = PersistedState.bHasStarted;
	bRuntimePlaybackActive = Player->IsPlaying() || Player->IsPaused();
	RuntimeRequestedLoopCount = RequestedLoopCount;
	RuntimeCompletedLoops = PersistedState.CompletedLoops;
	const UEMSLevelSequencePlayer* EMSPlayer = Cast<UEMSLevelSequencePlayer>(Player);
	LastObservedNativeLoopCount = EMSPlayer ? EMSPlayer->GetCompletedLoopCount() : 0;
	OutReason = FText::GetEmpty();
	return true;
}

bool AEMSLevelSequenceActor::RestoreLevelSequenceState()
{
	bPreserveUnrestoredState = false;
	FText Reason;
	if (!ValidateStateInternal(Reason, false))
	{
		FailRestore(Reason);
		return false;
	}

	CancelPendingRestore(false);
	SuppressAutoPlay();
	bRestoreRequested = true;
	bLevelLoadCompletionReceived = true;
	RestoreStartSeconds = GetDeferralClockSeconds();
	bRestoreClockStarted = true;
	RestorePhase = EEMSAddonRestorePhase::Pending;
	LastRestoreResult = FEMSAddonResult(
		EEMSAddonResultCode::Pending,
		LOCTEXT(
			"LevelSequenceRestorePending",
			"Level Sequence restoration is pending."));
	OnLevelSequenceRestoreStarted.Broadcast();
	AttemptRestore();

	return RestorePhase != EEMSAddonRestorePhase::Failed
		&& RestorePhase != EEMSAddonRestorePhase::Canceled;
}

void AEMSLevelSequenceActor::QueueRestoreForEMSCompletion()
{
	bPreserveUnrestoredState = false;
	FText Reason;
	if (!ValidateStateInternal(Reason, false))
	{
		FailRestore(Reason);
		return;
	}

	CancelPendingRestore(false);
	SuppressAutoPlay();
	bRestoreRequested = true;
	bLevelLoadCompletionReceived = false;
	RestoreStartSeconds = GetDeferralClockSeconds();
	bRestoreClockStarted = true;
	RestorePhase = EEMSAddonRestorePhase::Pending;
	LastRestoreResult = FEMSAddonResult(
		EEMSAddonResultCode::Pending,
		LOCTEXT(
			"LevelSequenceWaitingForEMS",
			"Waiting for EMS to finish restoring the owning level."));
	OnLevelSequenceRestoreStarted.Broadcast();

	BindEMSCompletionDelegates();
	if (!BoundEMSObject)
	{
		StartDeferredRestore();
		return;
	}

	ScheduleRestoreRetry();
}

void AEMSLevelSequenceActor::StartDeferredRestore()
{
	UnbindEMSCompletionDelegates();
	if (UWorld* World = GetWorld())
	{
		World->GetTimerManager().ClearTimer(RestoreRetryTimer);
	}
	bLevelLoadCompletionReceived = true;
	RestorePhase = EEMSAddonRestorePhase::Pending;
	AttemptRestore();
}

void AEMSLevelSequenceActor::AttemptRestore()
{
	if (bIsEndingPlay)
	{
		CancelPendingRestore(true);
		return;
	}

	if (!bLevelLoadCompletionReceived)
	{
		// Managed children are restored directly from binary and never appear in
		// EMS's loaded-actor list. Wait until its load is idle instead; the retry
		// tick also lets the owning manager finish its synchronous restore pass.
		if (ActorHasTag(EMS::SkipSaveTag) && !IsRelevantEMSLoadActive())
		{
			bLevelLoadCompletionReceived = true;
		}
		else if (HasRestoreWaitExpired())
		{
			// The wait only orders this restore after the rest of the level.
			// Giving up on it would let the fallback autoplay be saved over the
			// saved progress, which is worse than restoring slightly early.
			UE_LOG(
				LogEMSAddonsLevelSequence,
				Warning,
				TEXT("EMS did not report the owning level as loaded within the restore timeout; the saved playback state is restored without waiting further. Actor=%s"),
				*GetPathName());
			bLevelLoadCompletionReceived = true;
		}
		else
		{
			ScheduleRestoreRetry();
			return;
		}
	}

	FText Reason;
	if (!ValidateStateInternal(Reason, false))
	{
		FailRestore(Reason);
		return;
	}

	if (!GetPersistenceSequencePlayer())
	{
		InitializePlayer();
		BindSequencePlayerDelegates();
	}

	bool bWaitingForBindings = false;
	if (!IsLevelSequenceRuntimeReadyForRestore(bWaitingForBindings))
	{
		if (!bWaitingForBindings || !HasRestoreWaitExpired())
		{
			ScheduleRestoreRetry();
			return;
		}

		// The player is ready and only bindings are missing. A possessable can
		// legitimately never bind - its actor sits in an unloaded World Partition
		// cell, or gameplay binds it later - and abandoning the restore for that
		// would lose the saved progress at the next save. Sequencer evaluates the
		// bound tracks now and picks up the rest once their objects resolve.
		UE_LOG(
			LogEMSAddonsLevelSequence,
			Warning,
			TEXT("Level Sequence restore timed out waiting for bindings and was restored without the unresolved bindings. Actor=%s"),
			*GetPathName());
	}

	if (!ApplyPersistedState(Reason))
	{
		FailRestore(Reason);
		return;
	}

	FinalizeRestore();
}

void AEMSLevelSequenceActor::ScheduleRestoreRetry()
{
	const double TimeoutSeconds = FMath::Max(0.05f, RestoreTimeout);
	if (!bRestoreClockStarted)
	{
		RestoreStartSeconds = GetDeferralClockSeconds();
		bRestoreClockStarted = true;
	}

	// Only a restore without a usable player reaches the timeout here; the EMS
	// and binding waits proceed on their own once they expire. The saved state
	// never applied, so it is kept rather than replaced by the fallback autoplay.
	if (GetDeferralClockSeconds() - RestoreStartSeconds >= TimeoutSeconds)
	{
		bPreserveUnrestoredState = true;
		FailRestore(LOCTEXT(
			"LevelSequenceRestoreTimeout",
			"Level Sequence restoration timed out while waiting for the sequence player. The saved state is kept until a later restore."));
		return;
	}

	UWorld* World = GetWorld();
	if (!World)
	{
		bPreserveUnrestoredState = true;
		FailRestore(LOCTEXT(
			"LevelSequenceRestoreNoWorld",
			"Level Sequence restoration cannot retry without a valid world. The saved state is kept until a later restore."));
		return;
	}

	RestorePhase = EEMSAddonRestorePhase::Pending;
	World->GetTimerManager().ClearTimer(RestoreRetryTimer);
	RestoreRetryTimer = World->GetTimerManager().SetTimerForNextTick(
		this,
		&AEMSLevelSequenceActor::AttemptRestore);
}

bool AEMSLevelSequenceActor::HasRestoreWaitExpired() const
{
	return bRestoreClockStarted
		&& GetDeferralClockSeconds() - RestoreStartSeconds
			>= FMath::Max(0.05f, RestoreTimeout);
}

void AEMSLevelSequenceActor::FinalizeRestore()
{
	if (UWorld* World = GetWorld())
	{
		World->GetTimerManager().ClearTimer(RestoreRetryTimer);
	}

	UnbindEMSCompletionDelegates();
	bInitialAutoPlayDecisionPending = false;
	bInitialAutoPlayDecisionFinal = true;
	ReleaseAutoPlaySuppression();
	bRestoreRequested = false;
	RestorePhase = EEMSAddonRestorePhase::Complete;
	LastRestoreResult = FEMSAddonResult::Success();
	OnLevelSequenceRestoreFinished.Broadcast(LastRestoreResult);
}

void AEMSLevelSequenceActor::FailRestore(const FText& Reason)
{
	if (UWorld* World = GetWorld())
	{
		World->GetTimerManager().ClearTimer(RestoreRetryTimer);
	}

	UnbindEMSCompletionDelegates();
	bRestoreRequested = false;
	bApplyingRestore = false;
	RestorePhase = EEMSAddonRestorePhase::Failed;
	LastRestoreResult = FEMSAddonResult(
		EEMSAddonResultCode::RestoreFailed,
		Reason);
	LogRestoreIssue(Reason);
	OnLevelSequenceRestoreFinished.Broadcast(LastRestoreResult);

	if (!bIsEndingPlay)
	{
		bInitialAutoPlayDecisionFinal = false;
		bInitialAutoPlayDecisionPending = false;
		ScheduleInitialAutoPlay();
	}
}

void AEMSLevelSequenceActor::CancelPendingRestore(
	const bool bReportCanceled)
{
	if (UWorld* World = GetWorld())
	{
		World->GetTimerManager().ClearTimer(RestoreRetryTimer);
	}

	UnbindEMSCompletionDelegates();
	bRestoreClockStarted = false;

	if (bReportCanceled && IsLevelSequenceRestorePending())
	{
		RestorePhase = EEMSAddonRestorePhase::Canceled;
		LastRestoreResult = FEMSAddonResult(
			EEMSAddonResultCode::Canceled,
			LOCTEXT(
				"LevelSequenceRestoreCanceled",
				"Level Sequence restoration was canceled during teardown."));
		OnLevelSequenceRestoreFinished.Broadcast(LastRestoreResult);
	}
}

bool AEMSLevelSequenceActor::IsLevelSequenceRestorePending() const
{
	return RestorePhase == EEMSAddonRestorePhase::Pending;
}

EEMSAddonRestorePhase
AEMSLevelSequenceActor::GetLevelSequenceRestorePhase() const
{
	return RestorePhase;
}

FEMSAddonResult AEMSLevelSequenceActor::GetLevelSequenceRestoreResult() const
{
	return LastRestoreResult;
}

/**
 * A client has nothing to do here and is not at fault for it.
 *
 * The authority rule is also enforced inside capture and restore, but reaching
 * it through those reports a failed restore and logs a warning for what is the
 * designed outcome on every client, every load. Leaving early also leaves a
 * playing sequence alone, which the restore path would otherwise stop.
 */
void AEMSLevelSequenceActor::SkipPersistenceWithoutAuthority()
{
	RestorePhase = EEMSAddonRestorePhase::Idle;
	LastRestoreResult = FEMSAddonResult(
		EEMSAddonResultCode::Skipped,
		LOCTEXT(
			"LevelSequenceSkippedWithoutAuthority",
			"Level Sequence playback state is server-authoritative and is neither captured nor restored here."));
}

void AEMSLevelSequenceActor::ActorPreSave_Implementation()
{
	const TWeakObjectPtr<AEMSLevelSequenceActor> WeakThis(this);
	EMSAddons::RunOnGameThread(
		[WeakThis]()
		{
			AEMSLevelSequenceActor* Actor = WeakThis.Get();
			if (!IsValid(Actor))
			{
				return;
			}

			// The net mode is read on the game thread with everything else.
			if (EMSAddons::HasPersistenceAuthority(
				Actor,
				Actor->GetLevelSequenceNetMode()))
			{
				Actor->CaptureLevelSequenceState();
			}
		});
}

void AEMSLevelSequenceActor::ActorPreLoad_Implementation()
{
	if (!EMSAddons::HasPersistenceAuthority(this, GetLevelSequenceNetMode()))
	{
		SkipPersistenceWithoutAuthority();
		return;
	}

	CancelPendingRestore(false);
	SuppressAutoPlay();
	bInitialAutoPlayDecisionPending = false;
	bInitialAutoPlayDecisionFinal = false;
	bRestoreRequested = true;
	bLevelLoadCompletionReceived = false;

	if (ULevelSequencePlayer* Player = GetPersistenceSequencePlayer())
	{
		Player->StopAtCurrentTime();
	}

	RestorePhase = EEMSAddonRestorePhase::Idle;
	LastRestoreResult = FEMSAddonResult(
		EEMSAddonResultCode::Pending,
		LOCTEXT(
			"LevelSequenceWaitingForData",
			"Waiting for Level Sequence save data."));
}

void AEMSLevelSequenceActor::ActorLoaded_Implementation()
{
	if (!EMSAddons::HasPersistenceAuthority(this, GetLevelSequenceNetMode()))
	{
		SkipPersistenceWithoutAuthority();
		return;
	}

	QueueRestoreForEMSCompletion();
}

bool AEMSLevelSequenceActor::IsEMSAddonRestoreComplete() const
{
	return !IsLevelSequenceRestorePending();
}

FEMSAddonResult
AEMSLevelSequenceActor::GetEMSAddonRestoreResult() const
{
	return LastRestoreResult;
}

ULevelSequencePlayer*
AEMSLevelSequenceActor::GetPersistenceSequencePlayer() const
{
	return GetSequencePlayer();
}

void AEMSLevelSequenceActor::BindEMSCompletionDelegates()
{
	UnbindEMSCompletionDelegates();
	BoundEMSObject = UEMSObject::Get(this);
	if (!BoundEMSObject)
	{
		return;
	}

	BoundEMSObject->OnLevelLoaded.AddUniqueDynamic(
		this,
		&AEMSLevelSequenceActor::HandleEMSLevelLoaded);
	BoundEMSObject->OnPartitionLoaded.AddUniqueDynamic(
		this,
		&AEMSLevelSequenceActor::HandleEMSLevelLoaded);
}

void AEMSLevelSequenceActor::UnbindEMSCompletionDelegates()
{
	if (!BoundEMSObject)
	{
		return;
	}

	BoundEMSObject->OnLevelLoaded.RemoveDynamic(
		this,
		&AEMSLevelSequenceActor::HandleEMSLevelLoaded);
	BoundEMSObject->OnPartitionLoaded.RemoveDynamic(
		this,
		&AEMSLevelSequenceActor::HandleEMSLevelLoaded);
	BoundEMSObject = nullptr;
}

void AEMSLevelSequenceActor::HandleEMSLevelLoaded(
	const TArray<TSoftObjectPtr<AActor>>& LoadedActors)
{
	const bool bListContainsThisActor = LoadedActors.ContainsByPredicate(
		[this](const TSoftObjectPtr<AActor>& LoadedActor)
		{
			return LoadedActor.Get() == this;
		});

	if (bRestoreRequested && bListContainsThisActor)
	{
		StartDeferredRestore();
		return;
	}

	if (!bRestoreRequested
		&& bInitialAutoPlayDecisionPending
		&& !IsRelevantEMSLoadActive())
	{
		HandleInitialAutoPlay();
	}
}

void AEMSLevelSequenceActor::BindSequencePlayerDelegates()
{
	ULevelSequencePlayer* Player = GetPersistenceSequencePlayer();
	if (BoundSequencePlayer == Player)
	{
		return;
	}

	UnbindSequencePlayerDelegates();
	BoundSequencePlayer = Player;
	if (!Player)
	{
		return;
	}

	Player->OnPlay.AddUniqueDynamic(
		this,
		&AEMSLevelSequenceActor::HandleSequencePlayed);
	Player->OnPlayReverse.AddUniqueDynamic(
		this,
		&AEMSLevelSequenceActor::HandleSequencePlayedReverse);
	Player->OnPause.AddUniqueDynamic(
		this,
		&AEMSLevelSequenceActor::HandleSequencePaused);
	Player->OnStop.AddUniqueDynamic(
		this,
		&AEMSLevelSequenceActor::HandleSequenceStopped);
	Player->OnFinished.AddUniqueDynamic(
		this,
		&AEMSLevelSequenceActor::HandleSequenceFinished);
	if (UEMSLevelSequencePlayer* EMSPlayer = Cast<UEMSLevelSequencePlayer>(Player))
	{
		EMSPlayer->OnLoopsCompleted().AddUObject(this, &AEMSLevelSequenceActor::HandleSequenceLooped);
	}
}

void AEMSLevelSequenceActor::UnbindSequencePlayerDelegates()
{
	if (!BoundSequencePlayer)
	{
		return;
	}

	BoundSequencePlayer->OnPlay.RemoveDynamic(
		this,
		&AEMSLevelSequenceActor::HandleSequencePlayed);
	BoundSequencePlayer->OnPlayReverse.RemoveDynamic(
		this,
		&AEMSLevelSequenceActor::HandleSequencePlayedReverse);
	BoundSequencePlayer->OnPause.RemoveDynamic(
		this,
		&AEMSLevelSequenceActor::HandleSequencePaused);
	BoundSequencePlayer->OnStop.RemoveDynamic(
		this,
		&AEMSLevelSequenceActor::HandleSequenceStopped);
	BoundSequencePlayer->OnFinished.RemoveDynamic(
		this,
		&AEMSLevelSequenceActor::HandleSequenceFinished);
	if (UEMSLevelSequencePlayer* EMSPlayer = Cast<UEMSLevelSequencePlayer>(BoundSequencePlayer))
	{
		EMSPlayer->OnLoopsCompleted().RemoveAll(this);
	}
	BoundSequencePlayer = nullptr;
}

void AEMSLevelSequenceActor::SuppressAutoPlay()
{
	if (!bAutoPlaySuppressed)
	{
		bAuthoredAutoPlay = PlaybackSettings.bAutoPlay;
	}

	PlaybackSettings.bAutoPlay = false;
	bAutoPlaySuppressed = true;
	bInitialAutoPlayDecisionPending = false;
	if (UWorld* World = GetWorld())
	{
		World->GetTimerManager().ClearTimer(InitialAutoPlayTimer);
	}
}

void AEMSLevelSequenceActor::ReleaseAutoPlaySuppression()
{
	if (!bAutoPlaySuppressed)
	{
		return;
	}

	PlaybackSettings.bAutoPlay = bAuthoredAutoPlay;
	bAutoPlaySuppressed = false;
}

void AEMSLevelSequenceActor::ScheduleInitialAutoPlay()
{
	if (bRestoreRequested || bIsEndingPlay)
	{
		return;
	}

	bInitialAutoPlayDecisionPending = true;
	InitialAutoPlayWaitStartSeconds = GetDeferralClockSeconds();
	BindEMSCompletionDelegates();
	if (UWorld* World = GetWorld())
	{
		InitialAutoPlayTimer = World->GetTimerManager().SetTimerForNextTick(
			this,
			&AEMSLevelSequenceActor::HandleInitialAutoPlay);
	}
}

void AEMSLevelSequenceActor::HandleInitialAutoPlay()
{
	if (bRestoreRequested || bIsEndingPlay)
	{
		return;
	}

	if (!bInitialAutoPlayDecisionFinal)
	{
		const double WaitedSeconds =
			GetDeferralClockSeconds() - InitialAutoPlayWaitStartSeconds;
		const bool bWaitExhausted =
			WaitedSeconds >= MaxInitialAutoPlayWaitSeconds;

		if (IsRelevantEMSLoadActive() && !bWaitExhausted)
		{
			if (UWorld* World = GetWorld())
			{
				InitialAutoPlayTimer =
					World->GetTimerManager().SetTimerForNextTick(
						this,
						&AEMSLevelSequenceActor::HandleInitialAutoPlay);
			}
			return;
		}

		if (bWaitExhausted)
		{
			UE_LOG(
				LogEMSAddonsLevelSequence,
				Warning,
				TEXT("EMS never reported its load as finished, so authored autoplay proceeds ungated. A restore arriving later still takes over. Actor=%s Waited=%.1fs"),
				*GetPathName(),
				WaitedSeconds);
		}

		bInitialAutoPlayDecisionPending = false;
		bInitialAutoPlayDecisionFinal = true;
		InitialAutoPlayStartSeconds = GetDeferralClockSeconds();
		UnbindEMSCompletionDelegates();
	}

	StartAuthoredAutoPlayWhenReady();
}

void AEMSLevelSequenceActor::StartAuthoredAutoPlayWhenReady()
{
	if (bRestoreRequested || bIsEndingPlay)
	{
		return;
	}

	ULevelSequencePlayer* Player = GetPersistenceSequencePlayer();
	if (!Player)
	{
		InitializePlayer();
		BindSequencePlayerDelegates();
		Player = GetPersistenceSequencePlayer();
	}

	if (!Player || !Player->IsValid())
	{
		const double TimeoutSeconds = FMath::Max(0.05f, RestoreTimeout);
		if (GetDeferralClockSeconds() - InitialAutoPlayStartSeconds
			< TimeoutSeconds)
		{
			if (UWorld* World = GetWorld())
			{
				InitialAutoPlayTimer =
					World->GetTimerManager().SetTimerForNextTick(
						this,
						&AEMSLevelSequenceActor::HandleInitialAutoPlay);
			}
		}
		else
		{
			ReleaseAutoPlaySuppression();
		}
		return;
	}

	ReleaseAutoPlaySuppression();
	if (bAuthoredAutoPlay)
	{
		RuntimeRequestedLoopCount = PlaybackSettings.LoopCount.Value;
		RuntimeCompletedLoops = 0;
		LastObservedNativeLoopCount = 0;
		Player->Play();
	}
}

void AEMSLevelSequenceActor::HandleSequencePlayed()
{
	if (!bApplyingRestore)
	{
		if (!bRuntimePlaybackActive)
		{
			const UEMSLevelSequencePlayer* Player = Cast<UEMSLevelSequencePlayer>(GetPersistenceSequencePlayer());
			RuntimeRequestedLoopCount = Player ? Player->GetRequestedLoopCount() : PlaybackSettings.LoopCount.Value;
			RuntimeCompletedLoops = 0;
			LastObservedNativeLoopCount = 0;
		}

		bRuntimeHasStarted = true;
		bRuntimeFinished = false;
		bRuntimePlaybackActive = true;
	}
}

void AEMSLevelSequenceActor::HandleSequencePlayedReverse()
{
	HandleSequencePlayed();
}

void AEMSLevelSequenceActor::HandleSequencePaused()
{
	if (!bApplyingRestore)
	{
		bRuntimeHasStarted = true;
		bRuntimePlaybackActive = true;
	}
}

void AEMSLevelSequenceActor::HandleSequenceStopped()
{
	if (!bApplyingRestore)
	{
		bRuntimeFinished = false;
		bRuntimePlaybackActive = false;
	}
}

void AEMSLevelSequenceActor::HandleSequenceFinished()
{
	if (!bApplyingRestore)
	{
		bRuntimeHasStarted = true;
		bRuntimeFinished = true;
		bRuntimePlaybackActive = false;
	}
}

void AEMSLevelSequenceActor::HandleSequenceLooped()
{
	if (bApplyingRestore)
	{
		return;
	}

	const UEMSLevelSequencePlayer* Player = Cast<UEMSLevelSequencePlayer>(GetPersistenceSequencePlayer());
	if (!Player)
	{
		return;
	}

	// Evaluation ranges restart at the boundary when Sequencer loops, so their
	// direction cannot identify a wrap. The native counter also handles reverse
	// playback and several wraps in one update. Capture samples it too, covering
	// saves raised during evaluation before OnLooped is dispatched.
	const int32 NativeLoops = Player->GetCompletedLoopCount();
	const int32 NewLoops = FMath::Max(0, NativeLoops - LastObservedNativeLoopCount);
	RuntimeCompletedLoops = static_cast<int32>(FMath::Min<int64>(
		TNumericLimits<int32>::Max(), static_cast<int64>(RuntimeCompletedLoops) + NewLoops));
	LastObservedNativeLoopCount = NativeLoops;
}

void AEMSLevelSequenceActor::LogRestoreIssue(const FText& Reason) const
{
	const ULevelSequencePlayer* Player = GetPersistenceSequencePlayer();
	const FQualifiedFrameTime CurrentTime = Player
		? Player->GetCurrentTime()
		: FQualifiedFrameTime();

	// The saved scalars are logged raw. This also runs for states that failed
	// validation, where they cannot be trusted to form a usable FFrameTime.
	UE_LOG(
		LogEMSAddonsLevelSequence,
		Warning,
		TEXT("EMS Level Sequence operation skipped or failed. Actor=%s Level=%s Asset=%s StateVersion=%d SavedPosition=%d.%f SavedRate=%d/%d RequestedLoops=%d CompletedLoops=%d CurrentPosition=%s CurrentRate=%d/%d Status=%d Phase=%d Reason=%s"),
		*GetPathName(),
		GetLevel() ? *GetLevel()->GetPathName() : TEXT("<none>"),
		GetSequence() ? *GetSequence()->GetPathName() : TEXT("<none>"),
		PersistedState.Version,
		PersistedState.PositionFrame,
		PersistedState.PositionSubFrame,
		PersistedState.TickResolutionNumerator,
		PersistedState.TickResolutionDenominator,
		PersistedState.RequestedLoopCount,
		PersistedState.CompletedLoops,
		*LexToShortString(CurrentTime.Time),
		CurrentTime.Rate.Numerator,
		CurrentTime.Rate.Denominator,
		static_cast<int32>(PersistedState.PlaybackStatus),
		static_cast<int32>(RestorePhase),
		*Reason.ToString());
}

#undef LOCTEXT_NAMESPACE
