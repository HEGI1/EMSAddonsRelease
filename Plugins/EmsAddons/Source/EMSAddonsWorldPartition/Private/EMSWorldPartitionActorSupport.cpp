//Easy Multi Save Addons - Copyright (C) 2026 by Michael Hegemann.
#include "EMSWorldPartitionActorSupport.h"
#include "CollisionQueryParams.h"
#include "Components/PrimitiveComponent.h"
#include "EMSAddonsActorBinary.h"
#include "EMSData.h"
#include "EMSObject.h"
#include "EMSPhysicsStreamingGuardComponent.h"
#include "EMSWorldPartitionCellResolver.h"
#include "Engine/EngineTypes.h"
#include "Engine/HitResult.h"
#include "Engine/LevelStreaming.h"
#include "Engine/World.h"
#include "Engine/Level.h"
#include "GameFramework/Pawn.h"
#include "UObject/StrongObjectPtr.h"
#include "WorldPartition/WorldPartitionLevelStreamingDynamic.h"
#include "WorldPartition/WorldPartitionRuntimeLevelStreamingCell.h"

namespace
{
	/** Levels that can support the actor: a pawn's movement base and a simulating body's resting contact. */
	void GetSupportLevels(UWorld* World, AActor* Actor, const ULevel*& OutBaseLevel, const ULevel*& OutContactLevel)
	{
		OutBaseLevel = nullptr;
		OutContactLevel = nullptr;

		//A Pawn riding a moving base (lift, vehicle) is supported by that base's Level.
		if (const APawn* Pawn = Cast<APawn>(Actor))
		{
			if (const AActor* BaseActor = APawn::GetMovementBaseActor(Pawn))
			{
				OutBaseLevel = BaseActor->GetLevel();
			}
			else if (const UPrimitiveComponent* BaseComponent =
				Cast<UPrimitiveComponent>(Pawn->GetMovementBaseObject()))
			{
				// Level-owned collision has no base actor (for example a model
				// component). Its level still supplies the character's support.
				OutBaseLevel = BaseComponent->GetComponentLevel();
			}
		}

		const UPrimitiveComponent* RootPrimitive = Cast<UPrimitiveComponent>(Actor->GetRootComponent());
		if (!RootPrimitive || !RootPrimitive->IsSimulatingPhysics())
		{
			return;
		}

		//Otherwise, trace a short distance below the bounds for resting contact: start
		//from at least the bounds center so sloped terrain or tilted bodies do not start
		//the downward ray underneath single-sided Landscape collision.
		FVector BoundsOrigin;
		FVector BoundsExtent;
		Actor->GetActorBounds(true, BoundsOrigin, BoundsExtent, false);
		const FVector Start(
			BoundsOrigin.X,
			BoundsOrigin.Y,
			FMath::Max(BoundsOrigin.Z, BoundsOrigin.Z - BoundsExtent.Z + 2.0));
		const FVector End(
			BoundsOrigin.X,
			BoundsOrigin.Y,
			BoundsOrigin.Z - BoundsExtent.Z - 20.0);
		TArray<FHitResult> Hits;
		const FCollisionQueryParams QueryParams(NAME_None, false, Actor);
		// Supporting geometry may use Vehicle, Destructible, or a custom object channel.
		// Multi-trace + mutual blocking + physics collision skips overlap triggers/volumes
		// and finds the actual supporting floor beneath them.
		const FCollisionObjectQueryParams ObjectParams(FCollisionObjectQueryParams::AllObjects);
		World->LineTraceMultiByObjectType(Hits, Start, End, ObjectParams, QueryParams);
		for (const FHitResult& Hit : Hits)
		{
			UPrimitiveComponent* HitComponent = Hit.GetComponent();
			if (!HitComponent
				|| RootPrimitive->GetCollisionResponseToComponent(HitComponent) != ECR_Block
				|| !CollisionEnabledHasPhysics(HitComponent->GetCollisionEnabled()))
			{
				continue;
			}
			OutContactLevel = HitComponent->GetComponentLevel();
			break;
		}
	}
}

FGuid EMSAddonsWorldPartition::GetCurrentSupportCell(UWorld* World, AActor* Actor)
{
	if (!IsValid(World) || !IsValid(Actor)) return FGuid();
	const UPrimitiveComponent* Root = Cast<UPrimitiveComponent>(Actor->GetRootComponent());
	if (!Actor->IsA<APawn>() && (!Root || !Root->IsSimulatingPhysics())) return FGuid();
	// Resolve support once, then match it to a cell. Runtime capture runs for every
	// managed actor on each save, so a trace per visible cell would scale poorly.
	const ULevel* BaseLevel;
	const ULevel* ContactLevel;
	GetSupportLevels(World, Actor, BaseLevel, ContactLevel);
	if (!BaseLevel && !ContactLevel) return FGuid();
	for (const ULevelStreaming* Streaming : World->GetStreamingLevels())
	{
		const auto* WPStreaming = Cast<UWorldPartitionLevelStreamingDynamic>(Streaming);
		const auto* Cell = WPStreaming
			? Cast<UWorldPartitionRuntimeLevelStreamingCell>(WPStreaming->GetWorldPartitionRuntimeCell()) : nullptr;
		const ULevel* Level = WPStreaming ? WPStreaming->GetLoadedLevel() : nullptr;
		if (IsSupportedCell(Cell) && Cell->IsVisible() && IsValid(Level)
			&& (Level == BaseLevel || Level == ContactLevel)) return Cell->GetGuid();
	}
	return FGuid();
}

bool EMSAddonsWorldPartition::IsActorSupportedByLevel(UWorld* World, AActor* Actor, const ULevel* Level)
{
	if (!IsValid(World) || !IsValid(Actor) || !IsValid(Level))
	{
		return false;
	}
	const ULevel* BaseLevel;
	const ULevel* ContactLevel;
	GetSupportLevels(World, Actor, BaseLevel, ContactLevel);
	return Level == BaseLevel || Level == ContactLevel;
}

bool EMSAddonsWorldPartition::SaveActorToBinaryPreservingGravity(AActor* Actor, TArray<uint8>& OutBinary)
{
	OutBinary.Reset();
	if (!IsValid(Actor))
	{
		return false;
	}
	UEMSObject* EMSObject = UEMSObject::Get(Actor);
	if (!IsValid(EMSObject))
	{
		return false;
	}
	struct FGravityRestore
	{
		TArray<TPair<TWeakObjectPtr<UPrimitiveComponent>, bool>> Flags;
		TWeakObjectPtr<const UEMSPhysicsStreamingGuardComponent> Guard;
		uint64 HoldGeneration = 0;
		~FGravityRestore()
		{
			const UEMSPhysicsStreamingGuardComponent* CurrentGuard = Guard.Get();
			if (!CurrentGuard || CurrentGuard->GetStreamingHoldGeneration() != HoldGeneration)
			{
				return;
			}
			for (const TPair<TWeakObjectPtr<UPrimitiveComponent>, bool>& Flag : Flags)
			{
				if (UPrimitiveComponent* Body = Flag.Key.Get())
				{
					Body->SetEnableGravity(Flag.Value);
				}
			}
		}
	} Restore;
	if (const UEMSPhysicsStreamingGuardComponent* Guard = Actor->FindComponentByClass<UEMSPhysicsStreamingGuardComponent>())
	{
		Restore.Guard = Guard;
		Restore.HoldGeneration = Guard->GetStreamingHoldGeneration();
		for (UActorComponent* Component : Actor->GetComponents())
		{
			UPrimitiveComponent* Body = Cast<UPrimitiveComponent>(Component);
			bool bGravity = false;
			if (Body && Guard->GetGravityBeforeStreamingHold(Body, bGravity))
			{
				Restore.Flags.Emplace(Body, bool(Body->BodyInstance.bEnableGravity));
				Body->SetEnableGravity(bGravity);
			}
		}
	}
	// User callbacks may destroy the owner and explicitly collect garbage.
	TStrongObjectPtr<AActor> ActorScope(Actor);
	FGameObjectSaveData Data;
	EMSAddons::PrepareActorStructProperties(Actor);
	EMSObject->SaveActorToBinary(Actor, Data);
	return IsValid(Actor) && EMSAddons::PackActorSaveData(Data, OutBinary);
}
