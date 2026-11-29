//Easy Multi Save Addons - Copyright (C) 2026 by Michael Hegemann.
#pragma once

#include "CoreMinimal.h"

class AActor;
class UEMSObject;
class ULevel;
struct FGameObjectSaveData;

namespace EMSAddons
{
	/** Packs EMS actor data using the format historically owned by Actor Spawner. */
	EMSADDONSCORE_API bool PackActorSaveData(const FGameObjectSaveData& SaveData, TArray<uint8>& OutBinary);

	/** Validates and unpacks an EMSAddons actor-data envelope. */
	EMSADDONSCORE_API bool UnpackActorSaveData(const TArray<uint8>& Binary, FGameObjectSaveData& OutSaveData);

	/**
	 * Applies EMS's Auto Save Structs preparation to an actor and its saved
	 * components before calling SaveActorToBinary / LoadActorFromBinary directly.
	 */
	EMSADDONSCORE_API void PrepareActorStructProperties(const AActor* Actor);

	/**
	 * Returns true while an EMS Level save/load (or a streaming load of
	 * StreamingLevel, when supplied) is active. Player-only tasks and unrelated
	 * streaming loads are ignored.
	 */
	EMSADDONSCORE_API bool IsLevelPersistenceBusy(const UEMSObject* EMS, const ULevel* StreamingLevel = nullptr);
}
