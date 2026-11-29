//Easy Multi Save Addons - Copyright (C) 2026 by Michael Hegemann.
#include "EMSSaveSlotMetadata.h"

#include "Serialization/Archive.h"

UEMSSaveSlotMetadata::UEMSSaveSlotMetadata()
{
	SaveGameName = TEXT("EMSSlotMetadata");
	bUseSaveSlot = true;
}

void UEMSSaveSlotMetadata::Serialize(FArchive& Ar)
{
	if (!Ar.IsLoading())
	{
		Super::Serialize(Ar);
		return;
	}

	// EMS can return the object after a failed load. Its saves always serialize SaveType,
	// including when it equals the class default.
	SaveType = static_cast<EEMSSaveSlotType>(MAX_uint8);
	Super::Serialize(Ar);
	bLoadedMetadata = !Ar.IsError() && !Ar.IsCriticalError()
		&& (SaveType == EEMSSaveSlotType::Autosave || SaveType == EEMSSaveSlotType::Manual || SaveType == EEMSSaveSlotType::Checkpoint);
	if (!bLoadedMetadata)
	{
		SaveType = EEMSSaveSlotType::Autosave;
	}
}
