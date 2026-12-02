//Easy Multi Save Addons - Copyright (C) 2026 by Michael Hegemann.
#pragma once

#include "CoreMinimal.h"
#include "EMSAutosaveTypes.h"

class UEMSCheckpointSaveGame;
class UWorld;

namespace EMSCheckpoint
{
	/**
	 * Stable asset path of a world, with any PIE prefix removed.
	 * Checkpoint records store this path, so recording and matching must derive it identically.
	 */
	EMSADDONSAUTOSAVE_API FSoftObjectPath GetWorldAssetPath(const UWorld* World);

	/** True when the supplied world matches the world a checkpoint record refers to (including EMS Level Redirects). */
	EMSADDONSAUTOSAVE_API bool IsSameWorld(const UWorld* World, const FSoftObjectPath& WorldPath);

	/** Reads and validates the checkpoint record stored in Save, stripping any PIE prefix from World. */
	EMSADDONSAUTOSAVE_API bool ResolveRecord(const UEMSCheckpointSaveGame* Save, FEMSCheckpointRecord& OutRecord);
}
