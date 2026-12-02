//Easy Multi Save Addons - Copyright (C) 2026 by Michael Hegemann.
#include "EMSAddonsActorBinary.h"

#include "Components/ActorComponent.h"
#include "Components/ChildActorComponent.h"
#include "EMSActorSaveInterface.h"
#include "EMSAsyncLoadGame.h"
#include "EMSAsyncSaveGame.h"
#include "EMSAsyncStream.h"
#include "EMSData.h"
#include "EMSObject.h"
#include "EMSPluginSettings.h"
#include "EMSVersion.h"
#include "Engine/Level.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "UObject/UObjectIterator.h"
#include "WorldPartition/WorldPartition.h"
#include "WorldPartition/WorldPartitionRuntimeLevelStreamingCell.h"
#include "WorldPartition/WorldPartitionRuntimeHash.h"

namespace
{
	constexpr uint32 ActorBinaryMagic = 0x454D5341; // EMSA
	constexpr uint32 ActorBinaryVersion = 1;
}

bool EMSAddons::PackActorSaveData(const FGameObjectSaveData& SaveData, TArray<uint8>& OutBinary)
{
	OutBinary.Reset();
	FMemoryWriter Writer(OutBinary, true);
	uint32 Magic = ActorBinaryMagic;
	uint32 Version = ActorBinaryVersion;
	FGameObjectSaveData MutableSaveData = SaveData;
	Writer << Magic;
	Writer << Version;
	Writer << MutableSaveData;
	if (Writer.IsError())
	{
		OutBinary.Reset();
		return false;
	}
	return true;
}

bool EMSAddons::UnpackActorSaveData(const TArray<uint8>& Binary, FGameObjectSaveData& OutSaveData)
{
	if (Binary.IsEmpty())
	{
		return false;
	}

	FMemoryReader Reader(Binary, true);
	uint32 Magic = 0;
	uint32 Version = 0;
	Reader << Magic;
	Reader << Version;
	if (Reader.IsError() || Magic != ActorBinaryMagic || Version != ActorBinaryVersion)
	{
		return false;
	}

	OutSaveData = FGameObjectSaveData();
	Reader << OutSaveData;
	return !Reader.IsError();
}

void EMSAddons::PrepareActorStructProperties(const AActor* Actor)
{
	if (!Actor || !UEMSPluginSettings::Get()->bAutoSaveStructs)
	{
		return;
	}

	FStructHelpers::SerializeStruct(Actor);

	if (!UEMSObject::HasSaveInterface(Actor))
	{
		return;
	}

	TArray<UActorComponent*> SourceComps;
	IEMSActorSaveInterface::Execute_ComponentsToSave(const_cast<AActor*>(Actor), SourceComps);

	for (UActorComponent* Component : Actor->GetComponents())
	{
		if (UEMSObject::HasComponentSaveInterface(Component))
		{
			SourceComps.AddUnique(Component);
		}
	}

	for (const UActorComponent* Component : SourceComps)
	{
		if (!Component)
		{
			continue;
		}

		FStructHelpers::SerializeStruct(Component);

		if (const UChildActorComponent* ChildActorComp = Cast<UChildActorComponent>(Component))
		{
			if (const AActor* ChildActor = ChildActorComp->GetChildActor())
			{
				FStructHelpers::SerializeStruct(ChildActor);
			}
		}
	}
}

bool EMSAddons::IsLevelPersistenceBusy(const UEMSObject* EMS, const ULevel* StreamingLevel)
{
	if (!EMS)
	{
		return false;
	}

	// Automatic initialization can replace level state before or after an EMS
	// task exists. Once EMS can restore cells from memory, ongoing streaming is
	// independent of this initial load.
	if (EMS->AutoSaveLoadWorldPartition() && !UEMSObject::SkipInitialWorldPartitionLoad()
		&& !EMS->AlwaysAutoLoadWorldPartition())
	{
		const UWorld* World = EMS->GetWorld();
		const UWorldPartition* Partition = World ? World->GetWorldPartition() : nullptr;
		if (Partition && Partition->RuntimeHash
			&& !EMS->WorldPartitionLoadComplete()
			&& FSaveFileIntegrity::DoesSaveExist(FFileContext(0, EMS->ActorSaveFile())))
		{
			// A map with no generated streaming levels cannot trigger EMS's
			// initial-load poll. Do not wait for a callback that will never run.
			bool bCanStartInitialLoad = false;
			Partition->RuntimeHash->ForEachStreamingCells([&bCanStartInitialLoad](const UWorldPartitionRuntimeCell* Cell)
			{
				bCanStartInitialLoad = Cell && !Cell->IsAlwaysLoaded()
					&& Cell->IsA<UWorldPartitionRuntimeLevelStreamingCell>();
				return !bCanStartInitialLoad;
			});
			if (bCanStartInitialLoad)
			{
				return true;
			}
		}
	}

	for (TObjectIterator<UEMSAsyncLoadGame> It; It; ++It)
	{
		if (IsValid(*It) && It->IsActive() && It->Mode != ESaveGameMode::MODE_Player)
		{
			return true;
		}
	}

	for (TObjectIterator<UEMSAsyncSaveGame> It; It; ++It)
	{
		if (IsValid(*It) && It->IsActive() && It->Mode != ESaveGameMode::MODE_Player)
		{
			return true;
		}
	}

	if (StreamingLevel)
	{
		for (TObjectIterator<UEMSAsyncStream> It; It; ++It)
		{
			if (IsValid(*It) && It->IsActive() && It->StreamingLevel == StreamingLevel)
			{
				return true;
			}
		}
	}

	return false;
}
