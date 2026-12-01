//Easy Multi Save Addons - Copyright (C) 2026 by Michael Hegemann.
#include "EMSAutosaveSubsystem.h"

#include "Algo/AllOf.h"
#include "EMSAddonsAuthority.h"
#include "EMSAsyncLoadGame.h"
#include "EMSAutosaveMapTravel.h"
#include "EMSAutosaveSettings.h"
#include "EMSCheckpointSaveGame.h"
#include "EMSCheckpointUtils.h"
#include "EMSCustomSaveGame.h"
#include "EMSInfoSaveGame.h"
#include "EMSLevel.h"
#include "EMSMisc.h"
#include "EMSObject.h"
#include "EMSObjectAdv.h"
#include "EMSPaths.h"
#include "EMSPluginSettings.h"
#include "EMSVersion.h"
#include "EMSSaveSlotMetadata.h"
#include "Engine/Engine.h"
#include "Engine/GameInstance.h"
#include "Engine/World.h"
#include "Kismet/GameplayStatics.h"
#include "Misc/PackageName.h"
#include "TimerManager.h"
#include "UObject/UObjectIterator.h"
#include "UObject/Package.h"

/*
Save slots are ordinary EMS slots of one profile:

  <Profile>                          autosave with Autosave Slot Count 0 (1.1 behavior)
  <profile>_autosave_<0..N-1>        rotating autosaves, oldest replaced first
  <profile>_manual_<name>            Manual Save
  <profile>_checkpoint[_<name>]      checkpoint saves, named on the checkpoint actor

A save switches the current EMS slot to its target and runs a normal EMS save there.
EMS keeps its multi-level memory and its streaming cache across any switch, so the new slot
receives the complete session. EMS only keeps restoring streamed World Partition cells and
sub-levels from that cache when the new slot has no Level data; switching to a slot with Level
data stops memory restoration until that slot's Level file is loaded or saved. A save therefore
removes the stale Level data of the slot it replaces before switching to it. Loading switches
the slot the normal way, which makes EMS read the slot from disk.

EMS backups (Get Backup Name: "<slot>_bak0", "bak0_<slot>" on consoles) are read-only. A backup
can be loaded and belongs to the profile of its primary slot, but no addon save ever writes into
one, and no name is accepted that EMS would resolve to one. A save that continues a loaded backup
into the slot it backs up first restores the backup onto that slot, so EMS's auto backup of the
slot's previous files never replaces the loaded backup.
*/

namespace
{
	/** How EMS stores a fixed name part on this platform. Console file systems replace '_'. */
	FString StoredPart(const TCHAR* RawPart)
	{
		const FString Wrapped = FSavePaths::ValidateSaveName(FString(TEXT("A")) + RawPart + TEXT("A"));
		return Wrapped.Len() > 2 ? Wrapped.Mid(1, Wrapped.Len() - 2) : FString();
	}

	/** Leftmost position where Marker is followed by a remainder Accept takes, or INDEX_NONE. */
	int32 FindMarker(const FString& Name, const FString& Marker, TFunctionRef<bool(const FString&)> Accept)
	{
		if (Marker.IsEmpty())
		{
			return INDEX_NONE;
		}

		int32 SearchFrom = 1;
		while (SearchFrom < Name.Len())
		{
			const int32 Found = Name.Find(Marker, ESearchCase::IgnoreCase, ESearchDir::FromStart, SearchFrom);
			if (Found == INDEX_NONE)
			{
				return INDEX_NONE;
			}
			if (Accept(Name.Mid(Found + Marker.Len())))
			{
				return Found;
			}
			SearchFrom = Found + 1;
		}
		return INDEX_NONE;
	}

	int32 GetConfiguredAutosaveSlotCount()
	{
		const UEMSAutosaveSettings* Settings = GetDefault<UEMSAutosaveSettings>();
		return Settings
			? FMath::Clamp(Settings->AutosaveSlotCount, 0, UEMSAutosaveSettings::MaxAutosaveSlots)
			: 0;
	}

	FDateTime GetSlotTime(UEMSObject* EMS, const FString& SlotName)
	{
		const UEMSInfoSaveGame* Info = EMS->GetSlotInfoObject(SlotName);
		return Info ? Info->SlotInfo.TimeStamp : FDateTime::MinValue();
	}

	/**
	 * False when EMS stores nothing of Name, such as "??": it removes characters a file name cannot hold.
	 * A slot ID ending in its marker is not recognized as that profile's save (see Get Slot Profile).
	 */
	bool HasStoredNamePart(const FString& Name)
	{
		return FSavePaths::ValidateSaveName(FString(TEXT("A")) + Name.TrimStartAndEnd()).Len() > 1;
	}

	/** True when EMS reserves the slot ID, for example for a backup. Such a slot is never an addon save target. */
	bool IsReservedSlot(const FString& SlotName)
	{
		return FSavePaths::IsSlotNameReserved(FSavePaths::ValidateSaveName(SlotName));
	}

	FString ResolveExistingSlot(const TArray<FString>& Slots, const FString& SlotName)
	{
		if (Slots.Contains(SlotName))
		{
			return SlotName;
		}
		for (const FString& Slot : Slots)
		{
			if (Slot.Equals(SlotName, ESearchCase::IgnoreCase))
			{
				return Slot;
			}
		}
		return SlotName;
	}
}

bool UEMSAutosaveSubsystem::HasValidSaveDataFlags(const int32 SaveDataFlags)
{
	return SaveDataFlags > 0 && (EMSFLAG::IsPlayer(SaveDataFlags) || EMSFLAG::IsLevel(SaveDataFlags));
}

bool UEMSAutosaveSubsystem::BackUpSaveFileForReplacement(const FString& SavePath)
{
	const FFileContext Target(0, SavePath);
	TArray<uint8> Previous;
	if (FSaveFileIntegrity::LoadFromFile(Target, Previous) != EFileValidity::FILE_VALID)
	{
		return true;
	}

	const FFileContext Backup(Target.Player, FSavePaths::GetBackupSavePath(Target.Path));
	if (FSaveFileIntegrity::VerifyCloudFile(Target.Path, Previous))
	{
		return FSaveFileIntegrity::SaveToFile(Backup, Previous);
	}
	if (!FSaveFileIntegrity::VerifyLocalFile(Target.Path, Previous))
	{
		return true;
	}

	// A headerless primary may be older data or a damaged modern file.
	// Keep a healthy or currently unreadable backup in either case.
	TArray<uint8> Existing;
	const EFileValidity BackupValidity = FSaveFileIntegrity::LoadFromFile(Backup, Existing);
	if (BackupValidity != EFileValidity::FILE_MISSING
		&& (BackupValidity != EFileValidity::FILE_VALID || FSaveFileIntegrity::VerifyCloudFile(Backup.Path, Existing)))
	{
		return true;
	}
	return FSaveFileIntegrity::SaveToFile(Backup, Previous);
}

bool UEMSAutosaveSubsystem::DeleteCustomSaveFile(UEMSObject& EMS, const FString& Slot, const FString& File)
{
	UEMSCheckpointSaveGame* Handle = NewObject<UEMSCheckpointSaveGame>(GetTransientPackage());
	Handle->SaveGameName = File;
	Handle->SlotName = Slot;
	Handle->bUseSaveSlot = true;
	EMS.DeleteCustomSave(Handle);
	return !EMS.DoesCustomSaveExist(Slot, File);
}

FString UEMSAutosaveSubsystem::MakeAutosaveSlotName(const FString& Profile, const int32 Index)
{
	return FSavePaths::ValidateSaveName(FString::Printf(TEXT("%s_autosave_%d"), *Profile, Index)).ToLower();
}

FString UEMSAutosaveSubsystem::MakeManualSlotName(const FString& Profile, const FString& SaveName)
{
	return FSavePaths::ValidateSaveName(Profile + TEXT("_manual_") + SaveName).ToLower();
}

FString UEMSAutosaveSubsystem::MakeCheckpointSlotName(const FString& Profile, const FString& CheckpointSlotName)
{
	// A name EMS stores nothing of selects the default checkpoint slot, like an empty one.
	// So does a name that would make the slot an EMS backup ("..._bak0"), which is read-only.
	const FString Name = CheckpointSlotName.TrimStartAndEnd();
	const FString DefaultSlot = FSavePaths::ValidateSaveName(Profile + TEXT("_checkpoint")).ToLower();
	if (!HasStoredNamePart(Name))
	{
		return DefaultSlot;
	}
	const FString NamedSlot = FSavePaths::ValidateSaveName(Profile + TEXT("_checkpoint_") + Name).ToLower();
	return IsReservedSlot(NamedSlot) ? DefaultSlot : NamedSlot;
}

FString UEMSAutosaveSubsystem::GetPrimarySlotName(const FString& SlotName)
{
	const FString Name = FSavePaths::ValidateSaveName(SlotName);
	FString Primary;
	return FSavePaths::GetBackupBaseName(Name, Primary) ? Primary : Name;
}

bool UEMSAutosaveSubsystem::IsBackupSaveUserSelected(const UEMSObject* EMS)
{
	// Mirrors EMS: a Save User whose folder is a backup is read-only for every write.
	const FString User = EMS ? EMS->GetCurrentSaveUserName() : FString();
	return !User.IsEmpty() && FSavePaths::IsBackupSavePath(FSavePaths::ValidateSaveName(User));
}

bool UEMSAutosaveSubsystem::CanWriteAddonSave(const FString& TargetSlot, const TCHAR* Operation) const
{
	const UEMSObject* EMS = UEMSObject::Get(this);
	if (!EMS)
	{
		return false;
	}
	// Refused before anything is written: preparing a save removes the target's stale Level data and
	// deletes a failed target, which in a backup would destroy the very data the backup protects.
	if (IsBackupSaveUserSelected(EMS))
	{
		LogMessage(FString::Printf(TEXT("%s refused: the current EMS Save User %s is a read-only backup."),
			Operation, *EMS->GetCurrentSaveUserName()), true);
		return false;
	}
	if (TargetSlot.TrimStartAndEnd().IsEmpty() || IsReservedSlot(TargetSlot))
	{
		LogMessage(FString::Printf(TEXT("%s refused: EMS reserves the slot name %s, for example for a read-only backup."),
			Operation, *FSavePaths::ValidateSaveName(TargetSlot)), true);
		return false;
	}
	return true;
}

FString UEMSAutosaveSubsystem::ResolveSaveSlotTarget(const FString& SlotName) const
{
	// Preserve existing spelling on case-sensitive save systems. New IDs are
	// lowercase, but saves made by earlier versions must keep their paths.
	const UEMSObject* EMS = UEMSObject::Get(this);
	return EMS ? ResolveExistingSlot(EMS->GetSortedSaveSlots(), SlotName) : SlotName;
}

FString UEMSAutosaveSubsystem::GetSlotProfile(const FString& SlotName)
{
	// A backup belongs to the profile of the slot it backs up, so a game continued from a
	// loaded backup keeps saving into that profile instead of starting a new one.
	const FString Name = GetPrimarySlotName(SlotName);
	const FString Separator = StoredPart(TEXT("_"));

	const int32 Autosave = FindMarker(Name, StoredPart(TEXT("_Autosave_")), [](const FString& Rest)
	{
		return !Rest.IsEmpty()
			&& Rest.Len() <= 2
			&& Algo::AllOf(Rest, [](const TCHAR Char) { return FChar::IsDigit(Char); })
			&& FCString::Atoi(*Rest) < UEMSAutosaveSettings::MaxAutosaveSlots;
	});
	const int32 Manual = FindMarker(Name, StoredPart(TEXT("_Manual_")), [](const FString& Rest)
	{
		return !Rest.IsEmpty();
	});
	const int32 Checkpoint = FindMarker(Name, StoredPart(TEXT("_Checkpoint")), [&Separator](const FString& Rest)
	{
		return Rest.IsEmpty() || (Rest.StartsWith(Separator) && Rest.Len() > Separator.Len());
	});

	int32 ProfileEnd = INDEX_NONE;
	for (const int32 Found : { Autosave, Manual, Checkpoint })
	{
		if (Found != INDEX_NONE && (ProfileEnd == INDEX_NONE || Found < ProfileEnd))
		{
			ProfileEnd = Found;
		}
	}
	return ProfileEnd == INDEX_NONE ? Name : Name.Left(ProfileEnd);
}

FString UEMSAutosaveSubsystem::GetSaveProfile() const
{
	const UEMSObject* EMS = UEMSObject::Get(this);
	return EMS ? GetSlotProfile(EMS->GetCurrentSaveGameName()) : FString();
}

TArray<FString> UEMSAutosaveSubsystem::GetSaveSlots()
{
	TArray<FString> Result;
	UEMSObject* EMS = UEMSObject::Get(this);
	const FString Profile = GetSaveProfile();
	if (!EMS || Profile.IsEmpty())
	{
		return Result;
	}

	// EMS lists slots newest first.
	for (const FString& Slot : EMS->GetSortedSaveSlots())
	{
		if (GetSlotProfile(Slot).Equals(Profile, ESearchCase::IgnoreCase) && !IsSlotUnavailable(Slot))
		{
			Result.Add(Slot);
		}
	}
	return Result;
}

TArray<FEMSSaveSlotDetails> UEMSAutosaveSubsystem::GetSaveSlotsWithDetails()
{
	TArray<FEMSSaveSlotDetails> Result;
	for (const FString& Slot : GetSaveSlots())
	{
		FEMSSaveSlotDetails Details;
		if (GetSaveSlotDetails(Slot, Details))
		{
			Result.Add(MoveTemp(Details));
		}
	}
	return Result;
}

bool UEMSAutosaveSubsystem::GetSaveSlotDetails(const FString& SlotName, FEMSSaveSlotDetails& Details)
{
	Details = FEMSSaveSlotDetails();
	UEMSObject* EMS = UEMSObject::Get(this);
	const FString Slot = FSavePaths::ValidateSaveName(SlotName);
	if (!EMS || SlotName.TrimStartAndEnd().IsEmpty() || Slot.IsEmpty() || IsSlotUnavailable(Slot) || !EMS->DoesSaveSlotExist(Slot))
	{
		return false;
	}

	Details.SlotName = Slot;
	Details.TimeStamp = GetSlotTime(EMS, Slot);
	// A backup is named like the slot it backs up.
	const FString Named = GetPrimarySlotName(Slot);
	const FString Suffix = Named.Mid(GetSlotProfile(Named).Len());
	const FString ManualMarker = StoredPart(TEXT("_Manual_"));
	const FString CheckpointMarker = StoredPart(TEXT("_Checkpoint"));
	const FString AutosaveMarker = StoredPart(TEXT("_Autosave_"));
	if (Suffix.StartsWith(ManualMarker))
	{
		Details.SaveType = EEMSSaveSlotType::Manual;
		Details.DisplayName = FText::FromString(Suffix.Mid(ManualMarker.Len()));
	}
	else if (Suffix.StartsWith(CheckpointMarker))
	{
		Details.SaveType = EEMSSaveSlotType::Checkpoint;
		const FString NamedMarker = CheckpointMarker + StoredPart(TEXT("_"));
		Details.DisplayName = Suffix.StartsWith(NamedMarker)
			? FText::FromString(Suffix.Mid(NamedMarker.Len()))
			: NSLOCTEXT("EMSAutosave", "CheckpointName", "Checkpoint");
	}
	else
	{
		Details.DisplayName = Suffix.StartsWith(AutosaveMarker)
			? FText::Format(NSLOCTEXT("EMSAutosave", "AutosaveNumber", "Autosave {0}"),
				FText::AsNumber(FCString::Atoi(*Suffix.Mid(AutosaveMarker.Len())) + 1))
			: NSLOCTEXT("EMSAutosave", "AutosaveName", "Autosave");
	}

	const FString& File = GetDefault<UEMSSaveSlotMetadata>()->SaveGameName;
	if (EMS->DoesCustomSaveExist(Slot, File))
	{
		const UEMSSaveSlotMetadata* Metadata = ReadSlotMetadata(*EMS, Slot);
		if (!Metadata && !FSavePaths::IsBackupSavePath(EMS->CustomSaveFile(File, Slot)))
		{
			Metadata = ReadSlotMetadata(*EMS, FSavePaths::GetBackupFileName(Slot));
		}
		if (Metadata)
		{
			Details.SaveType = Metadata->SaveType;
			if (!Metadata->DisplayName.IsEmptyOrWhitespace())
			{
				Details.DisplayName = Metadata->DisplayName;
			}
		}
	}
	else
	{
		// An older checkpoint already has a label. Only use a record naming this slot;
		// later autosaves carry that record but are not themselves the checkpoint.
		const FEMSCheckpointRecord Record = GetCheckpointForSlot(Slot);
		if (Record.IsValid() && FSavePaths::ValidateSaveName(Record.SaveSlot).Equals(Named, ESearchCase::IgnoreCase))
		{
			Details.SaveType = EEMSSaveSlotType::Checkpoint;
			if (!Record.DisplayName.IsEmptyOrWhitespace())
			{
				Details.DisplayName = Record.DisplayName;
			}
		}
	}
	return true;
}

bool UEMSAutosaveSubsystem::SaveCustomWithoutSlotInfoStamp(UEMSObject& EMS, UEMSCustomSaveGame* Save)
{
	if (!Save)
	{
		return false;
	}
	UEMSInfoSaveGame* Info = Save->bUseSaveSlot ? EMS.GetSlotInfoObject(Save->SlotName) : nullptr;
	if (!Info)
	{
		return EMS.SaveCustom(Save);
	}
	// Hold EMS's redundant-write throttle so custom-only updates never bump SlotInfo's
	// timestamp, reorder save menus/rotation, or double-rotate Slot_bak0/Slot.sav.
	TGuardValue<double> SlotInfoThrottle(Info->LastSaveAttemptTime, DBL_MAX);
	return EMS.SaveCustom(Save);
}

const UEMSSaveSlotMetadata* UEMSAutosaveSubsystem::ReadSlotMetadata(UEMSObject& EMS, const FString& Slot)
{
	const FString& File = GetDefault<UEMSSaveSlotMetadata>()->SaveGameName;
	const FString Path = EMS.CustomSaveFile(File, Slot);
	TArray<uint8> Data;
	// Slot metadata was introduced with EMS 1.85. All supported metadata has an integrity header.
	if (FSaveFileIntegrity::LoadFromFile(FFileContext(0, Path), Data) != EFileValidity::FILE_VALID
		|| !FSaveFileIntegrity::VerifyCloudFile(Path, Data))
	{
		return nullptr;
	}

	// GetCustomSave can return cached data even when asked not to cache the result.
	EMS.ClearCachedCustomSave(Slot, File);
	const UEMSSaveSlotMetadata* Metadata = Cast<UEMSSaveSlotMetadata>(
		EMS.GetCustomSave(UEMSSaveSlotMetadata::StaticClass(), Slot, File, false));
	return Metadata && Metadata->HasLoadedMetadata() ? Metadata : nullptr;
}

bool UEMSAutosaveSubsystem::WriteSaveSlotMetadata(
	const FString& SlotName, const FText& DisplayName, const EEMSSaveSlotType SaveType,
	const bool bMarkJournaledSaveComplete)
{
	UEMSObject* EMS = UEMSObject::Get(this);
	if (!EMS || !EMS->GetSlotInfoObject(SlotName))
	{
		return false;
	}
	const FString& File = GetDefault<UEMSSaveSlotMetadata>()->SaveGameName;
	EMS->ClearCachedCustomSave(SlotName, File);
	UEMSSaveSlotMetadata* Metadata = Cast<UEMSSaveSlotMetadata>(
		EMS->GetCustomSave(UEMSSaveSlotMetadata::StaticClass(), SlotName, FString(), false));
	if (!Metadata)
	{
		return false;
	}
	const FText PreviousName = Metadata->DisplayName;
	const EEMSSaveSlotType PreviousType = Metadata->SaveType;
	const FString PreviousSaveId = Metadata->CompletedSaveId;
	Metadata->DisplayName = DisplayName.IsEmptyOrWhitespace() ? FText() : DisplayName;
	Metadata->SaveType = SaveType;
	if (bMarkJournaledSaveComplete
		&& !InterruptedSaveId.IsEmpty()
		&& InterruptedSaveSlot.Equals(FSavePaths::ValidateSaveName(SlotName), ESearchCase::IgnoreCase))
	{
		// This write is the last one of the save. Recovery reads it as proof of completion,
		// so a journal that could not be cleared afterwards never deletes this slot.
		Metadata->CompletedSaveId = InterruptedSaveId;
	}
	if (!SaveCustomWithoutSlotInfoStamp(*EMS, Metadata))
	{
		Metadata->DisplayName = PreviousName;
		Metadata->SaveType = PreviousType;
		Metadata->CompletedSaveId = PreviousSaveId;
		LogMessage(TEXT("The save slot's display metadata could not be written."), true);
		return false;
	}
	return true;
}

bool UEMSAutosaveSubsystem::SetSaveSlotDisplayName(const FString& SlotName, FText DisplayName)
{
	UEMSObject* EMS = UEMSObject::Get(this);
	FEMSSaveSlotDetails Details;
	if (bIsShuttingDown || bSaveActive || ActiveSaveTask || PausedOperation != EEMSPausedOperation::None
		|| IsCheckpointLoadInProgress() || IsSaveLoadInProgress()
		|| !EMS || EMS->IsAsyncTaskActive(false)
		|| !GetWorld() || !EMSAddons::HasPersistenceAuthority(GetWorld()->GetNetMode())
		|| !GetSaveSlotDetails(SlotName, Details)
		|| !CanWriteAddonSave(Details.SlotName, TEXT("Set Save Slot Display Name")))
	{
		return false;
	}
	return WriteSaveSlotMetadata(Details.SlotName, DisplayName, Details.SaveType);
}

void UEMSAutosaveSubsystem::AddCarriedCustomFile(const FString& FileName)
{
	const FString Trimmed = FileName.TrimStartAndEnd();
	if (!Trimmed.IsEmpty())
	{
		RuntimeCarriedCustomFiles.AddUnique(Trimmed);
	}
}

void UEMSAutosaveSubsystem::RemoveCarriedCustomFile(const FString& FileName)
{
	RuntimeCarriedCustomFiles.Remove(FileName.TrimStartAndEnd());
}

TArray<FString> UEMSAutosaveSubsystem::GetCarriedCustomFiles(const bool bIncludeCheckpointRecord) const
{
	const FString& RecordFile = GetDefault<UEMSCheckpointSaveGame>()->SaveGameName;
	const FString& MetadataFile = GetDefault<UEMSSaveSlotMetadata>()->SaveGameName;
	TArray<FString> Files;
	if (bIncludeCheckpointRecord)
	{
		Files.Add(RecordFile);
	}
	// The checkpoint record is handled above only, whatever the project lists.
	const auto AddListed = [&Files, &RecordFile, &MetadataFile](const FString& File)
	{
		const FString Trimmed = File.TrimStartAndEnd();
		if (!Trimmed.IsEmpty() && !Trimmed.Equals(RecordFile, ESearchCase::IgnoreCase)
			&& !Trimmed.Equals(MetadataFile, ESearchCase::IgnoreCase))
		{
			Files.AddUnique(Trimmed);
		}
	};
	if (const UEMSAutosaveSettings* Settings = GetDefault<UEMSAutosaveSettings>())
	{
		for (const FString& File : Settings->CarriedCustomFiles)
		{
			AddListed(File);
		}
	}
	for (const FString& File : RuntimeCarriedCustomFiles)
	{
		AddListed(File);
	}
	return Files;
}

FString UEMSAutosaveSubsystem::ResolveAutosaveTarget(const FString& Profile)
{
	UEMSObject* EMS = UEMSObject::Get(this);
	if (!EMS || Profile.IsEmpty())
	{
		return FString();
	}

	const int32 Count = GetConfiguredAutosaveSlotCount();
	if (Count <= 0)
	{
		// The profile comes from the current slot, which is lowercase after any
		// generated save. Keep writing the caller's original profile slot. From a loaded
		// backup of it, the save restores that backup first (RestoreOwnBackupBeforeSave).
		return ResolveSaveSlotTarget(FSavePaths::ValidateSaveName(Profile));
	}

	// The current slot is the progress being continued. With more than one autosave
	// slot it is never the one replaced, so a failed save can always switch back to it.
	// A loaded backup counts as its primary slot: writing that primary would also replace
	// the backup with the primary's older files (EMS auto backup) while it is still in use.
	const FString CurrentSlot = GetPrimarySlotName(EMS->GetCurrentSaveGameName());
	const TArray<FString> ExistingSlots = EMS->GetSortedSaveSlots();
	FString Oldest;
	FString Incomplete;
	FDateTime OldestTime = FDateTime::MaxValue();
	for (int32 Index = 0; Index < Count; ++Index)
	{
		const FString Name = ResolveExistingSlot(ExistingSlots, MakeAutosaveSlotName(Profile, Index));
		if (Count > 1 && Name.Equals(CurrentSlot, ESearchCase::IgnoreCase))
		{
			continue;
		}
		if (!EMS->DoesSaveSlotExist(Name))
		{
			return Name;
		}
		// A slot known to be incomplete holds no save to lose, whatever its time says: a save that
		// was cut off or canceled may have stamped it last. Replace it before any complete save.
		if (IsSlotUnavailable(Name))
		{
			if (Incomplete.IsEmpty())
			{
				Incomplete = Name;
			}
			continue;
		}

		// Ties keep the lower index, so equal timestamps still rotate predictably.
		const FDateTime Time = GetSlotTime(EMS, Name);
		if (Oldest.IsEmpty() || Time < OldestTime)
		{
			Oldest = Name;
			OldestTime = Time;
		}
	}
	return Incomplete.IsEmpty() ? Oldest : Incomplete;
}

bool UEMSAutosaveSubsystem::BackUpStreamingLevelForSwitch(UEMSObject& EMS, const FString& TargetSlot,
	const FString& SourceSlot, const bool bTargetWasUnavailable, const int32 SaveDataFlags) const
{
	const FString ValidTarget = FSavePaths::ValidateSaveName(TargetSlot);
	if (ValidTarget.IsEmpty()
		|| EMS.GetCurrentSaveGameName().Equals(ValidTarget, ESearchCase::IgnoreCase)
		|| IsReservedSlot(ValidTarget)
		|| !UEMSPluginSettings::Get()->bAutoBackup
		|| bTargetWasUnavailable
		|| GetPrimarySlotName(SourceSlot).Equals(ValidTarget, ESearchCase::IgnoreCase)
		|| !EMSFLAG::IsLevel(SaveDataFlags))
	{
		return true;
	}
	const FString LevelPath = EMS.ActorSaveFile(ValidTarget);
	return !FSaveFileIntegrity::DoesSaveExist(FFileContext(0, LevelPath))
		|| BackUpSaveFileForReplacement(LevelPath);
}

bool UEMSAutosaveSubsystem::SwitchToSaveSlot(const FString& TargetSlot, const EEMSSlotSwitch Switch,
	bool* bOutRemovedLevelData, const bool bBackUpLevel)
{
	if (bOutRemovedLevelData)
	{
		*bOutRemovedLevelData = false;
	}

	UEMSObject* EMS = UEMSObject::Get(this);
	const FString ValidTarget = FSavePaths::ValidateSaveName(TargetSlot);
	if (!EMS || ValidTarget.IsEmpty())
	{
		return false;
	}
	if (EMS->GetCurrentSaveGameName().Equals(ValidTarget, ESearchCase::IgnoreCase))
	{
		return true;
	}

	// A save continues the session into its target. A read-only backup never is one, and the
	// Level data removal below would delete the backup's own files.
	if (Switch == EEMSSlotSwitch::ContinueSession && IsReservedSlot(ValidTarget))
	{
		LogMessage(FString::Printf(TEXT("Save refused: EMS reserves the slot name %s, for example for a read-only backup."), *ValidTarget), true);
		return false;
	}

	const bool bStreamingSession = EMS->AutoSaveLoadWorldPartition() || EMS->AutoSaveLoadStreamingLevels();
	const bool bWorldPartitionRestoring = EMS->AlwaysAutoLoadWorldPartition();
	const FFileContext LevelFile(0, EMS->ActorSaveFile(ValidTarget));

	/*
	EMS keeps restoring streamed cells and sub-levels from its streaming cache only when the new slot
	has no Level data. Otherwise memory restoration stops until that slot's Level file is loaded or
	saved: World Partition reloads the whole level from the file when the next cell streams in, which
	brings the replaced save's older actor state back into the running world, and streamed sub-levels
	come back unrestored. The save rewrites the Level file completely from session memory (EMS never
	merges the old file), so the stale one of the slot being replaced holds nothing the save needs.
	Removing it first lets the running session continue into the new slot.
	This applies to saves without Level data too. Keeping the file would make streamed cells reload
	that older Level data into the running world. The slot's Player data is replaced anyway, so its
	old Level data no longer matches it; the game's next Level save writes the file again.
	*/
	if (Switch == EEMSSlotSwitch::ContinueSession && bStreamingSession)
	{
		const bool bHadLevelData = FSaveFileIntegrity::DoesSaveExist(LevelFile);
		if (bHadLevelData)
		{
			// EMS's replacement write sees no old Level file after this switch.
			// Keep the primary intact if backing up its Level data fails.
			if (bBackUpLevel && !BackUpStreamingLevelForSwitch(*EMS, ValidTarget, EMS->GetCurrentSaveGameName(),
				IsSlotUnavailable(ValidTarget), GetDefault<UEMSAutosaveSettings>()->SaveDataFlags))
			{
				LogMessage(FString::Printf(TEXT("Save refused: the Level data of %s could not be backed up."), *ValidTarget), true);
				return false;
			}
			SetSlotUnavailable(ValidTarget, true);
		}
		EMS->DeleteDataFromSlot(ValidTarget, EDeleteSlotType::Level);
		if (FSaveFileIntegrity::DoesSaveExist(LevelFile))
		{
			LogMessage(FString::Printf(TEXT("Save refused: the old Level data of %s could not be removed; switching would stop streaming restoration."), *ValidTarget), true);
			return false;
		}
		// Removing Level data invalidates the old snapshot. The caller deletes its slot
		// if the save does not start. Nothing was removed when there was no Level file.
		if (bOutRemovedLevelData)
		{
			*bOutRemovedLevelData = bHadLevelData && EMS->DoesSaveSlotExist(ValidTarget);
		}
	}

	EMS->SetCurrentSaveGameName(ValidTarget);
	const bool bSwitched = EMS->GetCurrentSaveGameName().Equals(ValidTarget, ESearchCase::IgnoreCase);

	if (bSwitched && bStreamingSession && Switch != EEMSSlotSwitch::LeaveWorld)
	{
		// World Partition reports whether memory restoration survived. Level streaming does not
		// expose it; there the switch keeps it exactly when the slot had no Level data.
		if (EMS->AutoSaveLoadWorldPartition())
		{
			if (bWorldPartitionRestoring && !EMS->AlwaysAutoLoadWorldPartition())
			{
				LogMessage(FString::Printf(
					TEXT("Switching to %s stopped EMS from restoring World Partition cells from memory. The next streamed cell reloads the level from that slot's saved data."),
					*ValidTarget), true);
			}
		}
		else if (Switch == EEMSSlotSwitch::Return && FSaveFileIntegrity::DoesSaveExist(LevelFile))
		{
			LogMessage(FString::Printf(
				TEXT("Switching to %s stops EMS from restoring streamed levels from memory until that slot is loaded or saved again."),
				*ValidTarget), true);
		}
	}

	return bSwitched;
}

bool UEMSAutosaveSubsystem::ReturnFromAbandonedSave(const FString& PreviousSlot, const FString& AbandonedSlot, const bool bRemovedLevelData)
{
	return bRemovedLevelData
		? ReturnAndDiscardFailedSave(PreviousSlot, AbandonedSlot)
		: ReturnToPreviousSlot(PreviousSlot, AbandonedSlot);
}

bool UEMSAutosaveSubsystem::ReturnToPreviousSlot(const FString& PreviousSlot, const FString& FailedSlot, const EEMSSlotSwitch Switch)
{
	UEMSObject* EMS = GetEMSObject();
	// A start callback can switch EMS users before the task is activated. Never roll
	// back a same-named slot belonging to that other user.
	if (EMS && bSaveActive && !EMS->GetCurrentSaveUserName().Equals(ActiveSaveUser, ESearchCase::IgnoreCase))
	{
		return true;
	}
	if (!EMS
		|| PreviousSlot.IsEmpty()
		|| !EMS->GetCurrentSaveGameName().Equals(FailedSlot, ESearchCase::IgnoreCase)
		|| PreviousSlot.Equals(FailedSlot, ESearchCase::IgnoreCase))
	{
		return true;
	}

	if (!SwitchToSaveSlot(PreviousSlot, Switch))
	{
		LogMessage(FString::Printf(TEXT("The save of %s failed and EMS did not switch back to %s."), *FailedSlot, *PreviousSlot), true);
		return false;
	}
	return true;
}

bool UEMSAutosaveSubsystem::ReturnAndDiscardFailedSave(const FString& PreviousSlot, const FString& FailedSlot,
	const EEMSSlotSwitch Switch)
{
	const UEMSObject* CurrentEMS = UEMSObject::Get(this);
	if (!CurrentEMS || (bSaveActive && !CurrentEMS->GetCurrentSaveUserName().Equals(ActiveSaveUser, ESearchCase::IgnoreCase)))
	{
		return true;
	}
	// Failure callbacks can run before the active state is reset; they must already see the exclusion.
	// A stale start that a callback replaced with other work must not end that work's own target.
	if (FailedSlot.Equals(ActiveSaveSlot, ESearchCase::IgnoreCase))
	{
		bSaveTargetInFlight = false;
	}
	SetSlotUnavailable(FailedSlot, true);
	if (!ReturnToPreviousSlot(PreviousSlot, FailedSlot, Switch))
	{
		// Still on the failed slot; the journal lets the next start recover it.
		return false;
	}

	// EMS writes the slot info before any actor data, so a failed save leaves a slot
	// that Get Save Slots lists and Load Save accepts. An overwritten slot holds a mix
	// of its old save and the failed one. Neither may be offered to the player.
	// Only a slot the game has actually left is deleted: rewriting the current slot
	// in place has nothing earlier to fall back on.
	UEMSObject* EMS = UEMSObject::Get(this);
	const FString Failed = FSavePaths::ValidateSaveName(FailedSlot);
	if (!EMS
		|| Failed.IsEmpty()
		|| Failed.Equals(FSavePaths::ValidateSaveName(PreviousSlot), ESearchCase::IgnoreCase)
		|| EMS->GetCurrentSaveGameName().Equals(Failed, ESearchCase::IgnoreCase)
		|| !DoesSaveSlotRemain(Failed))
	{
		return true;
	}

	// EMS refuses the delete while one of its tasks is running.
	DeleteSaveSlotData(*EMS, Failed);
	if (DoesSaveSlotRemain(Failed))
	{
		LogMessage(FString::Printf(TEXT("The save of %s failed and its incomplete data could not be deleted. Do not load it."), *Failed), true);
	}
	else
	{
		SetSlotUnavailable(Failed, false);
		LogMessage(FString::Printf(TEXT("The save of %s failed; its incomplete data was deleted."), *Failed), true);
	}
	return true;
}

bool UEMSAutosaveSubsystem::HasWrittenActiveSlotInfo() const
{
	UEMSObject* EMS = UEMSObject::Get(this);
	const UEMSInfoSaveGame* Info = EMS ? EMS->GetSlotInfoObject(ActiveSaveSlot) : nullptr;
	// EMS does not propagate this write's result to the actor-save task. It updates this
	// clock only after a successful write and restores the old info on failure.
	if (!Info || Info->LastSaveAttemptTime < ActiveSlotInfoWriteStartSeconds)
	{
		LogMessage(TEXT("The actor save finished, but EMS did not write its slot info. The save is incomplete."), true);
		return false;
	}
	return true;
}

void UEMSAutosaveSubsystem::DeleteSaveSlotData(UEMSObject& EMS, const FString& SlotName) const
{
	const FString ValidSlot = FSavePaths::ValidateSaveName(SlotName);
	if (EMS.IsAsyncTaskActive(false) || !FSavePaths::IsSlotNameAllowed(ValidSlot))
	{
		return;
	}

	EMS.DeleteAllSaveDataForSlot(ValidSlot);
	if (!FSettingHelpers::IsConsoleFileSystem())
	{
		return;
	}

	// On console file systems, EMS cannot enumerate slot directories and DeleteAllSaveDataForSlot
	// only removes cached custom saves. Delete uncached addon metadata, checkpoint records, and
	// carried custom files explicitly so discarded slots do not leave orphaned files behind.
	const FString& MetadataFile = GetDefault<UEMSSaveSlotMetadata>()->SaveGameName;
	if (EMS.DoesCustomSaveExist(ValidSlot, MetadataFile))
	{
		DeleteCustomSaveFile(EMS, ValidSlot, MetadataFile);
	}
	for (const FString& File : GetCarriedCustomFiles(true))
	{
		if (EMS.DoesCustomSaveExist(ValidSlot, File))
		{
			DeleteCustomSaveFile(EMS, ValidSlot, File);
		}
	}
}

bool UEMSAutosaveSubsystem::DoesSaveSlotRemain(const FString& SlotName) const
{
	const UEMSObject* EMS = UEMSObject::Get(this);
	if (!EMS)
	{
		return false;
	}
	// Desktop EMS also lists directories whose Slot Info was removed but whose
	// remaining custom files could not be deleted. Slot Info alone cannot prove cleanup.
	if (EMS->DoesSaveSlotExist(SlotName)
		|| EMS->GetSortedSaveSlots().ContainsByPredicate([&SlotName](const FString& Slot)
		{
			return Slot.Equals(SlotName, ESearchCase::IgnoreCase);
		}))
	{
		return true;
	}
	if (!FSettingHelpers::IsConsoleFileSystem())
	{
		return false;
	}

	// Console EMS lists only slots that have a Slot Info file; check remaining slot and
	// uncached addon/carried custom files directly so partial console slots are still detected.
	if (FSaveFileIntegrity::DoesSaveExist(FFileContext(0, EMS->PlayerSaveFile(SlotName)))
		|| FSaveFileIntegrity::DoesSaveExist(FFileContext(0, EMS->ActorSaveFile(SlotName))))
	{
		return true;
	}
	const FString& MetadataFile = GetDefault<UEMSSaveSlotMetadata>()->SaveGameName;
	if (EMS->DoesCustomSaveExist(SlotName, MetadataFile))
	{
		return true;
	}
	for (const FString& File : GetCarriedCustomFiles(true))
	{
		if (EMS->DoesCustomSaveExist(SlotName, File))
		{
			return true;
		}
	}
	return false;
}

bool UEMSAutosaveSubsystem::IsSlotUnavailable(const FString& SlotName) const
{
	const UEMSObject* EMS = UEMSObject::Get(this);
	const FString Slot = FSavePaths::ValidateSaveName(SlotName);
	// The exclusion is persisted before a save prepares its target, to cover that save ending
	// badly. While the save still runs, its target is the current progress: hiding it would
	// drop the only slot of a single-slot profile from menus and report no current checkpoint
	// for the length of every save. Each way a save ends without completing leaves the
	// exclusion in place, and it applies again as soon as the save has failed or ended.
	if (EMS && bSaveTargetInFlight && !ActiveSaveSlot.IsEmpty()
		&& Slot.Equals(FSavePaths::ValidateSaveName(ActiveSaveSlot), ESearchCase::IgnoreCase)
		&& EMS->GetCurrentSaveUserName().Equals(ActiveSaveUser, ESearchCase::IgnoreCase))
	{
		return false;
	}
	return EMS && UnavailableSlots.ContainsByPredicate([&](const FEMSUnavailableSaveSlot& Entry)
	{
		return Entry.User.Equals(EMS->GetCurrentSaveUserName(), ESearchCase::IgnoreCase)
			&& Entry.Slot.Equals(Slot, ESearchCase::IgnoreCase);
	});
}

void UEMSAutosaveSubsystem::SetSlotUnavailable(const FString& SlotName, const bool bUnavailable)
{
	if (const UEMSObject* EMS = UEMSObject::Get(this))
	{
		SetSlotUnavailableForUser(EMS->GetCurrentSaveUserName(), SlotName, bUnavailable);
	}
}

void UEMSAutosaveSubsystem::SetSlotUnavailableForUser(const FString& UserName, const FString& SlotName, const bool bUnavailable)
{
	if (SlotName.IsEmpty())
	{
		return;
	}
	const FString Slot = FSavePaths::ValidateSaveName(SlotName).ToLower();
	const FString User = UserName.ToLower();
	const auto Matches = [&](const FEMSUnavailableSaveSlot& Entry)
	{
		return Entry.User.Equals(User, ESearchCase::IgnoreCase) && Entry.Slot.Equals(Slot, ESearchCase::IgnoreCase);
	};
	if (bUnavailable)
	{
		if (UnavailableSlots.ContainsByPredicate(Matches)) return;
		FEMSUnavailableSaveSlot& Entry = UnavailableSlots.AddDefaulted_GetRef();
		Entry.User = User;
		Entry.Slot = Slot;
	}
	else
	{
		if (UnavailableSlots.RemoveAll(Matches) == 0) return;
	}
	PersistSaveState();
}

bool UEMSAutosaveSubsystem::PreflightCarriedCustomFiles(const FString& SourceSlot, const FString& TargetSlot,
	const TArray<FString>& CarriedFiles, TArray<FPreparedCarriedFile>& OutFiles) const
{
	OutFiles.Reset();
	const UEMSObject* EMS = UEMSObject::Get(this);
	if (!EMS)
	{
		return false;
	}
	if (SourceSlot.Equals(TargetSlot, ESearchCase::IgnoreCase))
	{
		return true;
	}
	for (const FString& File : CarriedFiles)
	{
		if (!EMS->DoesCustomSaveExist(SourceSlot, File))
		{
			continue;
		}
		const FString Path = EMS->CustomSaveFile(File, SourceSlot);
		FPreparedCarriedFile Prepared;
		Prepared.FileName = File;
		if (FSaveFileIntegrity::LoadFromFile(FFileContext(0, Path), Prepared.Data) != EFileValidity::FILE_VALID
			|| !FSaveFileIntegrity::VerifyLocalFile(Path, Prepared.Data))
		{
			LogMessage(FString::Printf(TEXT("Could not read carried custom file %s from %s."), *File, *SourceSlot), true);
			OutFiles.Reset();
			return false;
		}
		OutFiles.Add(MoveTemp(Prepared));
	}
	return true;
}

bool UEMSAutosaveSubsystem::PrepareSaveTarget(
	const FString& PreviousSlot,
	const FString& TargetSlot,
	const bool bIncludeCheckpointRecord,
	const bool bRefreshCheckpointActors,
	const EEMSSlotSwitch SlotSwitch,
	FPreparedSaveTarget& OutPrepared,
	FString& OutErrorMessage)
{
	OutPrepared = FPreparedSaveTarget();
	OutErrorMessage.Reset();

	const int32 SaveDataFlags = GetDefault<UEMSAutosaveSettings>()->SaveDataFlags;
	if (!HasValidSaveDataFlags(SaveDataFlags))
	{
		OutErrorMessage = TEXT("The save was not started because no EMS save data groups are enabled.");
		return false;
	}

	UEMSObject* EMS = UEMSObject::Get(this);
	if (!EMS)
	{
		return false;
	}

	OutPrepared.PreviousSlot = PreviousSlot;
	OutPrepared.SaveUser = EMS->GetCurrentSaveUserName();
	OutPrepared.bTargetWasUnavailable = IsSlotUnavailable(TargetSlot);

	// Read and verify all carried source files once before touching TargetSlot.
	const TArray<FString> CarriedFiles = GetCarriedCustomFiles(bIncludeCheckpointRecord);
	TArray<FPreparedCarriedFile> PreloadedFiles;
	if (!PreflightCarriedCustomFiles(PreviousSlot, TargetSlot, CarriedFiles, PreloadedFiles))
	{
		OutErrorMessage = TEXT("The save was not started because a carried custom file could not be read. The target was not changed.");
		return false;
	}

	// Continuing a loaded EMS backup into its own slot: restore it there first, so EMS's auto
	// backup of that slot's previous files cannot replace the backup the game came from.
	bool bRestoredOwnBackup = false;
	if (!RestoreOwnBackupBeforeSave(PreviousSlot, TargetSlot, bRestoredOwnBackup))
	{
		return false;
	}

	// In a streaming session, back up the target's existing Level file before any primary file
	// is mutated by checkpoint invalidation or carried-file copies. A backup write failure then
	// leaves TargetSlot completely untouched and available.
	const FString ValidTarget = FSavePaths::ValidateSaveName(TargetSlot);
	const bool bStreamingSession = EMS->AutoSaveLoadWorldPartition() || EMS->AutoSaveLoadStreamingLevels();
	if (SlotSwitch == EEMSSlotSwitch::ContinueSession && bStreamingSession
		&& !BackUpStreamingLevelForSwitch(*EMS, ValidTarget, PreviousSlot, OutPrepared.bTargetWasUnavailable, SaveDataFlags))
	{
		OutErrorMessage = FString::Printf(TEXT("Save refused: the Level data of %s could not be backed up."), *ValidTarget);
		return false;
	}

	// Back up every carried file the new snapshot will replace or remove before touching the primary.
	// The checkpoint record is one of these files when the save carries it forward.
	const bool bBackUpCarriedFiles = UEMSPluginSettings::Get()->bAutoBackup
		&& !OutPrepared.bTargetWasUnavailable && !bRestoredOwnBackup
		&& !PreviousSlot.Equals(ValidTarget, ESearchCase::IgnoreCase);
	if (bBackUpCarriedFiles)
	{
		for (const FString& File : CarriedFiles)
		{
			if (EMS->DoesCustomSaveExist(ValidTarget, File)
				&& !BackUpSaveFileForReplacement(EMS->CustomSaveFile(File, ValidTarget)))
			{
				OutErrorMessage = FString::Printf(TEXT("Could not back up carried custom file %s for %s."), *File, *ValidTarget);
				return false;
			}
		}
	}

	// The target may hold a checkpoint's save (an earlier save of this checkpoint slot, or
	// a 1.1 checkpoint in the profile slot). Retire that record before anything is written,
	// so an interrupted overwrite can never be loaded as that checkpoint. A checkpoint save
	// writes its new record after success.
	const bool bSkipCheckpointBackup = OutPrepared.bTargetWasUnavailable || bRestoredOwnBackup
		|| (bBackUpCarriedFiles && bIncludeCheckpointRecord);
	if (!InvalidateCheckpointStoredIn(TargetSlot, bRefreshCheckpointActors, true, bSkipCheckpointBackup))
	{
		OutErrorMessage = TEXT("The save was not started because the checkpoint record in its target slot could not be cleared.");
		return false;
	}

	if (!CarryCustomFiles(PreviousSlot, TargetSlot, bIncludeCheckpointRecord, CarriedFiles, PreloadedFiles,
		bRestoredOwnBackup))
	{
		OutErrorMessage = TEXT("The save was not started because its carried custom files could not be copied into the target slot.");
		return false;
	}

	// EMS stores the new current slot right away. Until the save ends, the journal names
	// the slot it left, so a game that ends during the save does not continue from it.
	BeginSaveJournal(TargetSlot, PreviousSlot);

	if (!SwitchToSaveSlot(TargetSlot, SlotSwitch, &OutPrepared.bRemovedTargetLevelData, false))
	{
		// The journal stays while the game is still on the target, so the next start recovers it.
		if (SlotSwitch == EEMSSlotSwitch::ContinueSession)
		{
			if (ReturnFromAbandonedSave(PreviousSlot, TargetSlot, OutPrepared.bRemovedTargetLevelData))
			{
				ClearSaveJournal();
			}
		}
		else
		{
			ClearSaveJournal();
		}
		OutErrorMessage = TEXT("The save was not started because EMS did not switch to its target slot.");
		return false;
	}

	OutPrepared.SaveSlot = EMS->GetCurrentSaveGameName();
	return true;
}

bool UEMSAutosaveSubsystem::CarryCustomFiles(const FString& SourceSlot, const FString& TargetSlot,
	const bool bIncludeCheckpointRecord, const TArray<FString>& CarriedFiles, const TArray<FPreparedCarriedFile>& PreloadedFiles,
	const bool bRestoredOwnBackup)
{
	UEMSObject* EMS = UEMSObject::Get(this);
	const FString ValidSource = FSavePaths::ValidateSaveName(SourceSlot);
	const FString ValidTarget = FSavePaths::ValidateSaveName(TargetSlot);
	if (!EMS || EMS->IsAsyncTaskActive(false) || ValidSource.IsEmpty() || ValidTarget.IsEmpty())
	{
		return false;
	}
	if (ValidSource.Equals(ValidTarget, ESearchCase::IgnoreCase))
	{
		return true;
	}

	// A 1.1 record means "this slot is the checkpoint". Name the slot explicitly
	// before the record is copied, or the copy would point at the target instead.
	// An EMS backup is read-only, so its record is upgraded in the target after the copy.
	// It names the backup's primary slot: EMS replaces the backup's files whenever the primary
	// is written again, so only the primary can keep (or invalidate) that checkpoint.
	const FString SourcePrimary = GetPrimarySlotName(ValidSource);
	const bool bBackupSource = !SourcePrimary.Equals(ValidSource, ESearchCase::IgnoreCase);
	const FString& RecordFile = GetDefault<UEMSCheckpointSaveGame>()->SaveGameName;
	bool bUpgradeInTarget = false;
	bool bDropRecord = false;
	bool bUpgradedSourceRecord = false;
	if (bIncludeCheckpointRecord && EMS->DoesCustomSaveExist(ValidSource, RecordFile))
	{
		if (!bBackupSource && !UpgradeLegacyCheckpointRecord(ValidSource, FString(), &bUpgradedSourceRecord))
		{
			return false;
		}
		// A record naming the target names the save this one replaces, so that checkpoint
		// ends here. A continued backup holds its primary's own record, for example.
		UEMSCheckpointSaveGame* SourceSave = ResolveCheckpointSave(ValidSource);
		FEMSCheckpointRecord SourceRecord;
		bDropRecord = EMSCheckpoint::ResolveRecord(SourceSave, SourcePrimary, SourceRecord)
			&& FSavePaths::ValidateSaveName(SourceRecord.SaveSlot).Equals(ValidTarget, ESearchCase::IgnoreCase);
		bUpgradeInTarget = bBackupSource && !bDropRecord && EMSCheckpoint::IsLoadableLegacyRecord(SourceSave);
	}

	// RestoreOwnBackupBeforeSave already copied every carried file (and deleted missing ones)
	// from the backup onto its primary slot. Only drop/upgrade the checkpoint record as needed.
	if (bRestoredOwnBackup)
	{
		for (const FString& File : CarriedFiles)
		{
			EMS->ClearCachedCustomSave(ValidTarget, File);
		}
		if (bIncludeCheckpointRecord && bDropRecord && EMS->DoesCustomSaveExist(ValidTarget, RecordFile))
		{
			SetSlotUnavailable(ValidTarget, true);
			if (!DeleteCustomSaveFile(*EMS, ValidTarget, RecordFile))
			{
				LogMessage(FString::Printf(TEXT("Could not remove the outdated custom file %s from %s."), *RecordFile, *ValidTarget), true);
				return false;
			}
		}
		return !bUpgradeInTarget || UpgradeLegacyCheckpointRecord(ValidTarget, SourcePrimary);
	}

	TArray<const FPreparedCarriedFile*> Present;
	TArray<FString> Outdated;
	Present.Reserve(PreloadedFiles.Num());
	for (const FString& File : CarriedFiles)
	{
		const bool bDropped = bDropRecord && File.Equals(RecordFile, ESearchCase::IgnoreCase);
		const FPreparedCarriedFile* Loaded = !bDropped
			? PreloadedFiles.FindByPredicate([&File](const FPreparedCarriedFile& Entry)
				{
					return Entry.FileName.Equals(File, ESearchCase::IgnoreCase);
				})
			: nullptr;
		if (Loaded)
		{
			Present.Add(Loaded);
			continue;
		}
		if (EMS->DoesCustomSaveExist(ValidTarget, File))
		{
			Outdated.Add(File);
		}
	}

	for (const FString& File : Outdated)
	{
		// The source has no such file, so the target's copy is older data.
		SetSlotUnavailable(ValidTarget, true);
		if (!DeleteCustomSaveFile(*EMS, ValidTarget, File))
		{
			LogMessage(FString::Printf(TEXT("Could not remove the outdated custom file %s from %s."), *File, *ValidTarget), true);
			return false;
		}
	}

	// Write the prepared bytes directly to keep the previous backup and Slot Info stamp.
	for (const FPreparedCarriedFile* File : Present)
	{
		const FFileContext Target(0, EMS->CustomSaveFile(File->FileName, ValidTarget));
		const TArray<uint8>* DataToWrite = &File->Data;
		TArray<uint8> UpgradedRecordData;
		if (bUpgradedSourceRecord && File->FileName.Equals(RecordFile, ESearchCase::IgnoreCase))
		{
			const FFileContext Source(0, EMS->CustomSaveFile(File->FileName, ValidSource));
			if (FSaveFileIntegrity::LoadFromFile(Source, UpgradedRecordData) != EFileValidity::FILE_VALID
				|| !FSaveFileIntegrity::VerifyLocalFile(Source.Path, UpgradedRecordData))
			{
				LogMessage(FString::Printf(TEXT("Could not prepare carried custom file %s for %s."), *File->FileName, *ValidTarget), true);
				return false;
			}
			DataToWrite = &UpgradedRecordData;
		}

		SetSlotUnavailable(ValidTarget, true);
		EMS->ClearCachedCustomSave(ValidTarget, File->FileName);
		if (!FSaveFileIntegrity::SaveToFile(Target, *DataToWrite))
		{
			LogMessage(FString::Printf(TEXT("Could not copy carried custom file %s into %s."), *File->FileName, *ValidTarget), true);
			return false;
		}
	}
	return !bUpgradeInTarget || UpgradeLegacyCheckpointRecord(ValidTarget, SourcePrimary);
}

bool UEMSAutosaveSubsystem::RestoreOwnBackupBeforeSave(const FString& CurrentSlot, const FString& TargetSlot,
	bool& bOutRestored)
{
	bOutRestored = false;
	UGameInstance* GameInstance = GetGameInstance();
	UEMSObject* EMS = UEMSObject::Get(this);
	UEMSObjectAdv* EMSAdv = GameInstance ? GameInstance->GetSubsystem<UEMSObjectAdv>() : nullptr;
	const FString ValidCurrent = FSavePaths::ValidateSaveName(CurrentSlot);
	const FString ValidTarget = FSavePaths::ValidateSaveName(TargetSlot);
	if (ValidCurrent.IsEmpty()
		|| ValidTarget.IsEmpty()
		|| ValidCurrent.Equals(ValidTarget, ESearchCase::IgnoreCase)
		|| !GetPrimarySlotName(ValidCurrent).Equals(ValidTarget, ESearchCase::IgnoreCase))
	{
		return true;
	}
	if (!EMS || !EMSAdv)
	{
		return false;
	}

	/*
	The game continues a loaded EMS backup into the slot it backs up (Autosave Slot Count 0 or 1, or a
	manual or checkpoint save of the same name). With "Auto Backup Previous Data", every file EMS writes
	into that slot first copies the slot's previous file over the backup's. Without this restore, the
	save would replace the loaded backup with the slot's previous save, file by file, and a failed save
	would return the game to that mix. EMS's own restore (Copy Save Slot from a backup onto its slot) keeps the backup
	unchanged, so afterwards those copies write the backup's own data back. The slot's newer save is
	replaced, as the player chose to continue the backup.
	The slot's display metadata is restored as well. It is the save's last write, so without it EMS
	would back up the replaced save's label and save type into the backup.
	*/
	TArray<FString> RestoredCustomFiles = GetCarriedCustomFiles(true);
	const FString& MetadataFile = GetDefault<UEMSSaveSlotMetadata>()->SaveGameName;
	const bool bRestoreMetadata = ReadSlotMetadata(*EMS, ValidCurrent) != nullptr;
	if (bRestoreMetadata)
	{
		RestoredCustomFiles.Add(MetadataFile);
	}

	// Preflight every backup source file EMS CopySaveSlot will read BEFORE excluding ValidTarget,
	// so a corrupt backup file is rejected without hiding the healthy untouched primary slot.
	const auto PreflightBackupSourceFile = [](const FString& SavePath, const bool bRequired, const bool bVerifyIntegrity) -> bool
	{
		const FFileContext SourceContext(0, SavePath);
		if (!FSaveFileIntegrity::DoesSaveExist(SourceContext))
		{
			return !bRequired;
		}
		TArray<uint8> Data;
		if (FSaveFileIntegrity::LoadFromFile(SourceContext, Data) != EFileValidity::FILE_VALID)
		{
			return false;
		}
		return !bVerifyIntegrity || FSaveFileIntegrity::VerifyLocalFile(SavePath, Data);
	};
	const FString SlotInfoPath = EMS->SlotInfoSaveFile(ValidCurrent);
	const FString SlotSuffix(EMS::SlotSuffix);
	const FString ThumbPath = SlotInfoPath.EndsWith(SlotSuffix)
		? SlotInfoPath.Left(SlotInfoPath.Len() - SlotSuffix.Len()) + EMS::ThumbSuffix
		: FString();
	bool bBackupSourcesValid = PreflightBackupSourceFile(SlotInfoPath, true, true)
		&& PreflightBackupSourceFile(EMS->PlayerSaveFile(ValidCurrent), false, true)
		&& PreflightBackupSourceFile(EMS->ActorSaveFile(ValidCurrent), false, true)
		&& (ThumbPath.IsEmpty() || PreflightBackupSourceFile(ThumbPath, false, false));
	for (int32 Index = 0; bBackupSourcesValid && Index < RestoredCustomFiles.Num(); ++Index)
	{
		const FString ValidCustom = FSavePaths::ValidateSaveName(RestoredCustomFiles[Index]);
		if (!ValidCustom.IsEmpty() && !FSavePaths::IsFileNameReserved(ValidCustom))
		{
			bBackupSourcesValid = PreflightBackupSourceFile(EMS->CustomSaveFile(ValidCustom, ValidCurrent), false, true);
		}
	}
	if (!bBackupSourcesValid)
	{
		LogMessage(FString::Printf(TEXT("The save was not started: the backup %s has a damaged or unreadable file; %s was not changed."), *ValidCurrent, *ValidTarget), true);
		return false;
	}

	SetSlotUnavailable(ValidTarget, true);
	if (!EMSAdv->CopySaveSlot(ValidTarget, ValidCurrent, ECopySaveSlotType::FullSlot, RestoredCustomFiles, true))
	{
		LogMessage(FString::Printf(TEXT("The save was not started: EMS could not restore the backup %s onto %s before saving."), *ValidCurrent, *ValidTarget), true);
		return false;
	}

	// A restore keeps the primary files the backup has no copy of. Writing them would back them up
	// into the backup, so remove them now; the save writes its own.
	const auto RefuseKeptData = [this, &ValidTarget, &ValidCurrent]()
	{
		LogMessage(FString::Printf(TEXT("The save was not started: %s keeps data that its backup %s does not have."), *ValidTarget, *ValidCurrent), true);
		return false;
	};
	for (const EDeleteSlotType Type : { EDeleteSlotType::Player, EDeleteSlotType::Level })
	{
		const bool bPlayer = Type == EDeleteSlotType::Player;
		const FFileContext TargetFile(0, bPlayer ? EMS->PlayerSaveFile(ValidTarget) : EMS->ActorSaveFile(ValidTarget));
		const FFileContext BackupFile(0, bPlayer ? EMS->PlayerSaveFile(ValidCurrent) : EMS->ActorSaveFile(ValidCurrent));
		if (FSaveFileIntegrity::DoesSaveExist(BackupFile) || !FSaveFileIntegrity::DoesSaveExist(TargetFile))
		{
			continue;
		}
		EMS->DeleteDataFromSlot(ValidTarget, Type);
		if (FSaveFileIntegrity::DoesSaveExist(TargetFile))
		{
			return RefuseKeptData();
		}
	}
	if (!bRestoreMetadata && EMS->DoesCustomSaveExist(ValidTarget, MetadataFile)
		&& !DeleteCustomSaveFile(*EMS, ValidTarget, MetadataFile))
	{
		return RefuseKeptData();
	}
	for (const FString& File : RestoredCustomFiles)
	{
		if (!EMS->DoesCustomSaveExist(ValidCurrent, File)
			&& EMS->DoesCustomSaveExist(ValidTarget, File)
			&& !DeleteCustomSaveFile(*EMS, ValidTarget, File))
		{
			return RefuseKeptData();
		}
	}

	bOutRestored = true;
	LogMessage(FString::Printf(TEXT("Restored the loaded backup %s onto %s before saving; the newer save in %s was replaced."), *ValidCurrent, *ValidTarget, *ValidTarget), false);
	return true;
}

bool UEMSAutosaveSubsystem::ManualSave(const FString& SaveName, FText DisplayName)
{
	static const FName ManualSaveReason(TEXT("Manual"));

	UWorld* World = GetWorld();
	UEMSObject* EMS = UEMSObject::Get(this);
	const FString Profile = GetSaveProfile();
	if (!SaveName.TrimStartAndEnd().IsEmpty() && !HasStoredNamePart(SaveName))
	{
		// "<profile>_manual_" would be a slot outside the profile, which then becomes the current one.
		LogMessage(FString::Printf(TEXT("Manual Save refused: EMS cannot store any character of the save name \"%s\"."), *SaveName), true);
		return false;
	}
	if (SaveName.TrimStartAndEnd().IsEmpty()
		|| Profile.IsEmpty()
		|| bIsShuttingDown
		|| bSaveActive
		|| ActiveSaveTask
		|| IsCheckpointLoadInProgress()
		|| IsSaveLoadInProgress()
		|| PausedOperation != EEMSPausedOperation::None
		|| !World
		|| !World->IsGameWorld()
		|| World->bIsTearingDown
		|| !EMSAddons::HasPersistenceAuthority(World->GetNetMode())
		|| !EMS
		|| IsLevelStreamingBlockingSave()
		|| IsSavingExcludedOn(World, TEXT("Manual Save"))
		// A name such as "Old_bak0" would make the slot the read-only backup of another save.
		|| !CanWriteAddonSave(MakeManualSlotName(Profile, SaveName.TrimStartAndEnd()), TEXT("Manual Save")))
	{
		return false;
	}
	if (EMS->IsAsyncTaskActive(false))
	{
		// A pause that stopped EMS streaming mid-task: accepted, and saved once that work has finished.
		return WaitForStreamingStuckByPause(EEMSPausedOperation::ManualSave, SaveName, DisplayName);
	}

	StartSave(ManualSaveReason, Profile, ResolveSaveSlotTarget(MakeManualSlotName(Profile, SaveName.TrimStartAndEnd())), nullptr, nullptr,
		DisplayName.IsEmptyOrWhitespace() ? FText::FromString(SaveName.TrimStartAndEnd()) : DisplayName,
		EEMSSaveSlotType::Manual, bRunningPausedOperation);
	return bSaveActive;
}

bool UEMSAutosaveSubsystem::LoadSave(const FString& SlotName)
{
	UWorld* World = GetWorld();
	UEMSObject* EMS = UEMSObject::Get(this);
	if (bIsShuttingDown
		|| bSaveActive
		|| ActiveSaveTask
		|| ActiveLoadTask
		|| IsCheckpointLoadInProgress()
		|| IsSaveLoadInProgress()
		|| PausedOperation != EEMSPausedOperation::None
		|| !World
		|| !World->IsGameWorld()
		|| World->bIsTearingDown
		|| !EMSAddons::HasPersistenceAuthority(World->GetNetMode())
		|| !EMS)
	{
		return false;
	}

	const UEMSAutosaveSettings* Settings = GetDefault<UEMSAutosaveSettings>();
	if (!Settings || !HasValidSaveDataFlags(Settings->SaveDataFlags))
	{
		LogMessage(TEXT("Load Save refused: no EMS save data groups are enabled."), true);
		return false;
	}

	const FString Slot = FSavePaths::ValidateSaveName(SlotName);
	if (Slot.IsEmpty() || IsSlotUnavailable(Slot) || !EMS->DoesSaveSlotExist(Slot))
	{
		LogMessage(FString::Printf(TEXT("Load Save refused %s: the slot does not exist or is known to be incomplete."), *SlotName), true);
		return false;
	}

	const UEMSInfoSaveGame* Info = EMS->GetSlotInfoObject(Slot);
	const FName SavedLevel = Info ? Info->SlotInfo.Level : NAME_None;
	if (SavedLevel.IsNone())
	{
		LogMessage(FString::Printf(TEXT("Load Save refused %s: its slot info names no level."), *Slot), true);
		return false;
	}
	if (FAsyncSaveHelpers::IsAsyncTaskActive(ESaveGameMode::MODE_All, false))
	{
		// A pause that stopped EMS streaming mid-task: accepted, and loaded once that work has finished.
		return WaitForStreamingStuckByPause(EEMSPausedOperation::LoadSave, Slot);
	}

	FString TargetPackage = EMSAutosaveMapTravel::ResolveLevelPackage(SavedLevel.ToString());
	if (TargetPackage.IsEmpty())
	{
		LogMessage(FString::Printf(TEXT("Load Save refused %s: its level %s has conflicting redirects."),
			*Slot, *SavedLevel.ToString()), true);
		return false;
	}
	if (GEngine && FPackageName::IsShortPackageName(TargetPackage))
	{
		// Keep Unreal's travel-failure callback for missing maps. When a short name exists,
		// store the full package Unreal resolves so the arrival check uses the same name.
		GEngine->MakeSureMapNameIsValid(TargetPackage);
	}

	// A request queued before the load describes progress that is about to be replaced.
	if (PendingRequest.IsPending())
	{
		CancelPendingRequest(TEXT("Pending autosave canceled because a save load started."), false);
	}
	ClearCheckpointPlayerPlacement();

	// The normal EMS switch: data comes from the slot's disk files. Clearing user data also
	// drops this session's multi-level and streaming memory, which belongs to the old progress.
	const FString PreviousSlot = EMS->GetCurrentSaveGameName();
	const FString User = EMS->GetCurrentSaveUserName();
	EMS->SetCurrentSaveGameName(Slot);
	if (!EMS->GetCurrentSaveGameName().Equals(Slot, ESearchCase::IgnoreCase))
	{
		LogMessage(FString::Printf(TEXT("Load Save could not make %s the current EMS slot."), *Slot), true);
		return false;
	}
	EMS->ClearUserData();
	SlotBeforeTravelLoad = PreviousSlot;

	SaveBeingLoaded = Slot;
	SaveLoadUser = User;
	SaveLoadLevel = FName(*TargetPackage);
	bSaveLoadAfterTravel = true;
	EMSAutosaveMapTravel::NormalizeReverseLevelRedirects();
	UGameplayStatics::OpenLevel(this, SaveLoadLevel, true);
	return true;
}

void UEMSAutosaveSubsystem::BeginSaveLoad(UWorld* LoadedWorld)
{
	bSaveLoadAfterTravel = false;
	const UEMSAutosaveSettings* Settings = GetDefault<UEMSAutosaveSettings>();
	UEMSObject* EMS = UEMSObject::Get(this);
	if (!Settings || !HasValidSaveDataFlags(Settings->SaveDataFlags)
		|| !EMS || !LoadedWorld || !EMSAddons::HasPersistenceAuthority(LoadedWorld->GetNetMode()))
	{
		FailSaveLoad(TEXT("The save could not be loaded because the new world is not valid for loading."));
		return;
	}
	if (!IsCurrentSaveContext(EMS, SaveBeingLoaded, SaveLoadUser))
	{
		FailSaveLoad(TEXT("Save loading was canceled because the current EMS user or slot changed during travel."));
		return;
	}
	const FName LoadedLevel(*FLevelHelpers::GetWorldLevelName(LoadedWorld, false));
	const FName RedirectedLoadedLevel(*FLevelHelpers::GetWorldLevelName(LoadedWorld, true));
	if (LoadedLevel != SaveLoadLevel && RedirectedLoadedLevel != SaveLoadLevel)
	{
		FailSaveLoad(FString::Printf(TEXT("Save travel ended in a different map than %s."), *SaveLoadLevel.ToString()));
		return;
	}

	EMS->AssignLevelName(LoadedWorld);

	// The game's Begin Play may already have started an EMS load of this slot.
	// Starting a second one would fail, so report that load's own result instead.
	if (IsGameLoadActive(FAsyncSaveHelpers::GetMode(Settings->SaveDataFlags)))
	{
		if (!AdoptRunningLoad())
		{
			FailSaveLoad(TEXT("An EMS load was already running after travel, but it is not one load of the configured Save Data, so Load Save cannot report it."));
		}
		return;
	}

	ActiveLoadTask = UEMSAsyncLoadGame::AsyncLoadActors(this, Settings->SaveDataFlags, true);
	if (!ActiveLoadTask)
	{
		FailSaveLoad(TEXT("The save could not be loaded because EMS could not start a load operation."));
		return;
	}
	bTrackedLoadFinishing = false;
	ActiveLoadTask->OnCompleted.AddUniqueDynamic(this, &UEMSAutosaveSubsystem::HandleLoadCompleted);
	ActiveLoadTask->OnFailed.AddUniqueDynamic(this, &UEMSAutosaveSubsystem::HandleLoadFailed);
	ActiveLoadTask->Activate();
}

bool UEMSAutosaveSubsystem::AdoptRunningLoad()
{
	const UEMSAutosaveSettings* Settings = GetDefault<UEMSAutosaveSettings>();
	if (!Settings)
	{
		return false;
	}

	// Adopt the single running load that can satisfy the request. EMS can also
	// run a disjoint load at the same time, such as Level during a Player load.
	const ESaveGameMode Required = FAsyncSaveHelpers::GetMode(Settings->SaveDataFlags);
	UEMSAsyncLoadGame* Running = nullptr;
	for (TObjectIterator<UEMSAsyncLoadGame> It; It; ++It)
	{
		if (IsValid(*It) && It->IsActive() && (It->Mode == ESaveGameMode::MODE_All || It->Mode == Required))
		{
			if (Running)
			{
				return false;
			}
			Running = *It;
		}
	}

	if (!Running)
	{
		return false;
	}

	AdoptedLoadTask = Running;
	bTrackedLoadFinishing = false;
	Running->OnCompleted.AddUniqueDynamic(this, &UEMSAutosaveSubsystem::HandleLoadCompleted);
	Running->OnFailed.AddUniqueDynamic(this, &UEMSAutosaveSubsystem::HandleLoadFailed);
	LogMessage(TEXT("Reporting the result of the EMS load the game started on arrival."));
	return true;
}

void UEMSAutosaveSubsystem::CompleteSaveLoad()
{
	if (!IsCurrentSaveContext(UEMSObject::Get(this), SaveBeingLoaded, SaveLoadUser))
	{
		FailSaveLoad(TEXT("Save loading completed after the current EMS user or slot changed."));
		return;
	}

	const FString LoadedSlot = SaveBeingLoaded;
	ResetSaveLoadState();
	MarkSessionProgressCurrent();
	MarkCurrentSlotLoaded();
	LogMessage(FString::Printf(TEXT("Loaded save %s."), *LoadedSlot));
	RefreshCheckpointActorsFromSaveData();
	OnSaveLoaded.Broadcast(LoadedSlot);
}

void UEMSAutosaveSubsystem::FailSaveLoad(const FString& Message)
{
	const FString FailedSlot = SaveBeingLoaded;
	ResetSaveLoadState();
	LogMessage(Message, true);
	RefreshCheckpointActorsFromSaveData();
	if (!FailedSlot.IsEmpty())
	{
		bPausedOperationFailureReported |= bRunningPausedOperation;
		OnSaveLoadFailed.Broadcast(FailedSlot);
	}
}

void UEMSAutosaveSubsystem::ResetSaveLoadState()
{
	ReleaseAdoptedLoadTask();
	SaveBeingLoaded.Reset();
	SaveLoadUser.Reset();
	SaveLoadLevel = NAME_None;
	bSaveLoadAfterTravel = false;
	bTrackedLoadFinishing = false;
	if (!bCheckpointLoadAfterTravel)
	{
		SlotBeforeTravelLoad.Reset();
	}
}

bool UEMSAutosaveSubsystem::IsCurrentSaveContext(const UEMSObject* EMS, const FString& Slot, const FString& User)
{
	return EMS
		&& EMS->GetCurrentSaveUserName().Equals(User, ESearchCase::IgnoreCase)
		&& EMS->GetCurrentSaveGameName().Equals(Slot, ESearchCase::IgnoreCase);
}

void UEMSAutosaveSubsystem::ReturnFromFailedTravel(const FString& LoadingSlot, const FString& LoadingUser)
{
	UEMSObject* EMS = UEMSObject::Get(this);
	const FString Previous = SlotBeforeTravelLoad;
	SlotBeforeTravelLoad.Reset();
	if (Previous.IsEmpty() || !IsCurrentSaveContext(EMS, LoadingSlot, LoadingUser))
	{
		return;
	}

	// The old world keeps running, so its progress stays current. Its session memory was
	// already cleared for the load, so EMS reads that slot from disk again.
	EMS->SetCurrentSaveGameName(Previous);
	if (!EMS->GetCurrentSaveGameName().Equals(Previous, ESearchCase::IgnoreCase))
	{
		LogMessage(FString::Printf(TEXT("The load's travel failed and EMS did not switch back to %s."), *Previous), true);
	}
}

void UEMSAutosaveSubsystem::HandleTravelFailure(UWorld* World, ETravelFailure::Type FailureType, const FString& ErrorString)
{
	if (bIsShuttingDown || (World && World->GetGameInstance() != GetGameInstance()))
	{
		return;
	}

	// The map was not opened, so the load cannot start. Without this the load would wait
	// for its map forever and block every later save.
	if (bSaveLoadAfterTravel)
	{
		ReturnFromFailedTravel(SaveBeingLoaded, SaveLoadUser);
		FailSaveLoad(FString::Printf(TEXT("Load Save could not open %s (%s): %s"),
			*SaveLoadLevel.ToString(), ETravelFailure::ToString(FailureType), *ErrorString));
	}
	else if (bCheckpointLoadAfterTravel)
	{
		ReturnFromFailedTravel(CheckpointLoadSlot, CheckpointLoadUser);
		FailCheckpointLoad(FString::Printf(TEXT("Load Last Checkpoint could not open %s (%s): %s"),
			*CheckpointBeingLoaded.World.ToString(), ETravelFailure::ToString(FailureType), *ErrorString));
	}
}
