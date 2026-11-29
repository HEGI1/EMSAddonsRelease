//Easy Multi Save Addons - Copyright (C) 2026 by Michael Hegemann.
#pragma once

#include "CoreMinimal.h"

struct FWorldContext;

namespace EMSAutosaveMapTravel
{
	/** Resolves a saved map to a travel package. An empty result means the redirects conflict. */
	FString ResolveLevelPackage(const FString& SavedLevel);

	/** Adds canonical package and short-name aliases to EMS's derived reverse maps. */
	void NormalizeReverseLevelRedirects();

	/** Handles the engine's pre-load-map boundary while the outgoing world is still valid. */
	void HandlePreLoadMap(const FWorldContext& WorldContext, const FString& MapName);
}
