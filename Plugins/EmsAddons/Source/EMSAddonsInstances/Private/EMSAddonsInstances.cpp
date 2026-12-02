//Easy Multi Save Addons - Copyright (C) 2026 by Michael Hegemann.
#include "EMSAddonsInstances.h"

#include "EMSAddonsVersion.h"
#include "EMSInstanceOwnerGuid.h"
#include "Modules/ModuleManager.h"
#include "WorldPartition/ActorInstanceGuids.h"

#if !WITH_EDITOR
#include "Engine/Level.h"
#include "Engine/LevelStreaming.h"
#include "GameFramework/Actor.h"
#include "Streaming/LevelStreamingDelegates.h"
#include "UObject/UObjectAnnotation.h"
#endif

DEFINE_LOG_CATEGORY(LogEMSAddonsInstances);

namespace
{
#if !WITH_EDITOR
	struct FOwnerInstanceGuid
	{
		FGuid Guid;
		bool IsDefault() const { return !Guid.IsValid(); }
	};

	// Keep GUIDs while a level is resident: a hidden level can be shown again
	// without being reloaded. Unreal deletes each annotation with its actor.
	FUObjectAnnotationSparse<FOwnerInstanceGuid, true> OwnerInstanceGuids;

	void CaptureOwnerInstanceGuids(UWorld*, const ULevelStreaming* Streaming, ULevel* Level)
	{
		if (!Level || !Streaming || !Streaming->GetWorldPartitionCell())
		{
			return;
		}

		// In cooked builds AActor releases its GUID during component registration.
		for (const AActor* Actor : Level->Actors)
		{
			if (IsValid(Actor) && Actor->HasAnyFlags(RF_WasLoaded)
				&& OwnerInstanceGuids.GetAnnotation(Actor).IsDefault())
			{
				const FActorInstanceGuid Guids = FActorInstanceGuid::GetActorGuids(*Actor);
				if (Guids.ActorGuid.IsValid())
				{
					OwnerInstanceGuids.AddAnnotation(Actor, FOwnerInstanceGuid{Guids.ActorInstanceGuid});
				}
			}
		}
	}
#endif

	class FEMSAddonsInstancesModule : public FDefaultModuleImpl
	{
#if !WITH_EDITOR
		void StartupModule() override
		{
			BeginVisibleHandle = FLevelStreamingDelegates::OnLevelBeginMakingVisible.AddStatic(&CaptureOwnerInstanceGuids);
		}

		void ShutdownModule() override
		{
			FLevelStreamingDelegates::OnLevelBeginMakingVisible.Remove(BeginVisibleHandle);
			OwnerInstanceGuids.RemoveAllAnnotations();
		}

		FDelegateHandle BeginVisibleHandle;
#endif
	};
}

FGuid EMSAddonsInstances::GetOwnerInstanceGuid(const AActor& Actor)
{
#if WITH_EDITOR
	return FActorInstanceGuid::GetActorInstanceGuid(Actor);
#else
	return OwnerInstanceGuids.GetAnnotation(&Actor).Guid;
#endif
}

IMPLEMENT_MODULE(FEMSAddonsInstancesModule, EMSAddonsInstances)
