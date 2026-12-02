//Easy Multi Save Addons - Copyright (C) 2026 by Michael Hegemann.
#pragma once

#include "Misc/Guid.h"

class AActor;

namespace EMSAddonsInstances
{
	FGuid GetOwnerInstanceGuid(const AActor& Actor);
}
