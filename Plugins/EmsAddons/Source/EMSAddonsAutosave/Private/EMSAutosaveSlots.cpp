//Easy Multi Save Addons - Copyright (C) 2026 by Michael Hegemann.
#include "EMSAutosaveSubsystem.h"

#include "Algo/AllOf.h"
#include "EMSAddonsAuthority.h"
#include "EMSAutosaveMapTravel.h"
#include "EMSAutosaveSettings.h"
#include "EMSCheckpointSaveGame.h"
#include "EMSCheckpointUtils.h"
#include "EMSCustomSaveGame.h"
#include "EMSInfoSaveGame.h"
#include "EMSLevel.h"
#include "EMSMisc.h"
#include "EMSObject.h"
#include "EMSPaths.h"
#include "EMSPluginSettings.h"
#include "EMSSaveSlotMetadata.h"
#include "EMSVersion.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformTime.h"
#include "Kismet/GameplayStatics.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "PlatformFeatures.h"
#include "SaveGameSystem.h"
#include "Serialization/MemoryReader.h"
#include "UObject/ObjectVersion.h"
#include "UObject/Package.h"

/*
Save slots are ordinary EMS slots grouped by profile:

  <Profile>                          autosave with Autosave Slot Count 0
  <profile>_autosave_<0..N-1>        rotating autosaves, oldest replaced first
  <profile>_manual_<name>            Manual Save
  <profile>_checkpoint[_<name>]      checkpoint saves

EMS reserved slot names (such as read-only "_bak0" backups) and backup users are never written to
or loaded by addon operations; EMS manages auto-backups transparently on disk.
*/

namespace EMSAutosaveSlotsPrivate
{
	const FName ManualSaveReason(TEXT("Manual"));

	/** How EMS stores a fixed name part on this platform. Console file systems replace '_'. */
	FString StoredPart(const TCHAR* RawPart)
	{
		const FString Wrapped = FSavePaths::ValidateSaveName(FString(TEXT("A")) + RawPart + TEXT("A"));
		return Wrapped.Len() > 2 ? Wrapped.Mid(1, Wrapped.Len() - 2) : FString();
	}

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
		return Settings ? FMath::Clamp(Settings->AutosaveSlotCount, 0, UEMSAutosaveSettings::MaxAutosaveSlots) : 0;
	}

	bool HasStoredNamePart(const FString& Name)
	{
		return FSavePaths::ValidateSaveName(FString(TEXT("A")) + Name.TrimStartAndEnd()).Len() > 1;
	}

	bool IsReservedSlot(const FString& SlotName)
	{
		return FSavePaths::IsSlotNameReserved(FSavePaths::ValidateSaveName(SlotName));
	}

	bool IsReservedCustomFile(const FString& ValidFileName)
	{
		// Matches FSavePaths::IsFileNameReserved without emitting an EMS Error log on every save.
		return ValidFileName.Equals(EMS::PlayerSuffix, ESearchCase::IgnoreCase)
			|| ValidFileName.Equals(EMS::ActorSuffix, ESearchCase::IgnoreCase)
			|| ValidFileName.Equals(EMS::SlotSuffix, ESearchCase::IgnoreCase)
			|| ValidFileName.Equals(EMS::ThumbSuffix, ESearchCase::IgnoreCase);
	}

	uint32 ReadArchiveTag(const TArray<uint8>& Data)
	{
		uint32 Tag = 0;
		if (Data.Num() >= sizeof(Tag))
		{
			FMemory::Memcpy(&Tag, Data.GetData(), sizeof(Tag));
		}
		return Tag;
	}

	bool HasMinimalArchiveHeader(const TArray<uint8>& Data)
	{
		// Matches FSaveFileIntegrity::IsZeroData so rollback knows whether SaveToFile will accept Data.
		constexpr int32 MinSize = sizeof(uint32) * 3;
		return Data.Num() >= MinSize && ReadArchiveTag(Data) != 0;
	}

	bool IsLegacyArchive(const FString& Path, const TArray<uint8>& Data)
	{
		if (FSettingHelpers::IsConsoleFileSystem())
		{
			// A modern footer can still identify a modern file whose header tag is damaged.
			constexpr int32 FooterSize = 2 * sizeof(uint32);
			uint32 FooterTag = 0;
			if (Data.Num() >= FooterSize)
			{
				FMemory::Memcpy(&FooterTag, Data.GetData() + Data.Num() - FooterSize, sizeof(FooterTag));
			}
			return FooterTag != EMS::FOOTER_TAG && FSaveFileIntegrity::VerifyLocalFile(Path, Data);
		}
		// Desktop archives predating the EMS header start with Unreal's compressed archive tag.
		// A damaged EMS header must never be treated as legacy compressed data.
		const uint32 Tag = ReadArchiveTag(Data);
		return Data.Num() >= 3 * sizeof(uint64) && (Tag == PACKAGE_FILE_TAG || Tag == PACKAGE_FILE_TAG_SWAPPED);
	}

	bool HasCompatibleMultiLevelHeader(const FString& Path, const TArray<uint8>& Data)
	{
		FSaveHeader Header;
		FMemoryReader Reader(Data);
		Reader << Header;
		return !Reader.IsError() && FSaveFileIntegrity::HasMultiLevelCompatibility(FFileContext(0, Path), Header);
	}

	bool CanOpenArchive(const FString& Path)
	{
		TArray<uint8> Data;
		const EFileValidity Status = FSaveFileIntegrity::LoadFromFile(FFileContext(0, Path), Data);
		if (Status == EFileValidity::FILE_MISSING)
		{
			return true;
		}
		if (Status == EFileValidity::FILE_VALID)
		{
			if (FSaveFileIntegrity::VerifyCloudFile(Path, Data))
			{
				// EMS stops without trying a backup when a valid primary has an incompatible Multi-Level mode.
				return HasCompatibleMultiLevelHeader(Path, Data);
			}
			if (IsLegacyArchive(Path, Data))
			{
				return true;
			}
			if (ReadArchiveTag(Data) != EMS::HEADER_TAG)
			{
				// EMS would decompress it as a legacy file before attempting any backup.
				return false;
			}
		}

		const FString BackupPath = FSavePaths::GetBackupSavePath(Path);
		const EFileValidity BackupStatus = FSaveFileIntegrity::LoadFromFile(FFileContext(0, BackupPath), Data);
		// EMS can report a combined load as successful when only one data group loaded.
		// Require a usable fallback for a damaged file before starting the load.
		return BackupStatus == EFileValidity::FILE_VALID
			&& ((FSaveFileIntegrity::VerifyCloudFile(BackupPath, Data) && HasCompatibleMultiLevelHeader(BackupPath, Data))
				|| IsLegacyArchive(BackupPath, Data));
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

bool UEMSAutosaveSubsystem::IsCurrentSaveContext(const UEMSObject* EMS, const FString& Slot, const FString& User)
{
	return EMS
		&& EMS->GetCurrentSaveUserName().Equals(User, ESearchCase::IgnoreCase)
		&& EMS->GetCurrentSaveGameName().Equals(Slot, ESearchCase::IgnoreCase);
}

bool UEMSAutosaveSubsystem::IsBackupSaveUserSelected(const UEMSObject* EMS)
{
	const FString User = EMS ? EMS->GetCurrentSaveUserName() : FString();
	return !User.IsEmpty() && FSavePaths::IsBackupSavePath(FSavePaths::ValidateSaveName(User));
}

bool UEMSAutosaveSubsystem::IsReservedSlotName(const FString& SlotName)
{
	return EMSAutosaveSlotsPrivate::IsReservedSlot(SlotName);
}

void UEMSAutosaveSubsystem::BackupFileIfEnabled(const FString& Path)
{
	if (UEMSPluginSettings::Get()->bAutoBackup && !Path.IsEmpty())
	{
		FSaveFileIntegrity::PerformAutoBackup(FFileContext(0, Path));
	}
}

bool UEMSAutosaveSubsystem::CanWriteAddonSave(const FString& TargetSlot, const TCHAR* Operation) const
{
	const UEMSObject* EMS = GetEMSObject();
	if (!EMS)
	{
		return false;
	}
	if (IsBackupSaveUserSelected(EMS))
	{
		LogMessage(FString::Printf(
			TEXT("%s refused: the current EMS Save User %s is a read-only backup."),
			Operation,
			*EMS->GetCurrentSaveUserName()), true);
		return false;
	}
	if (EMSAutosaveSlotsPrivate::IsReservedSlot(EMS->GetCurrentSaveGameName()))
	{
		LogMessage(FString::Printf(
			TEXT("%s refused: the current EMS Save Slot %s is a read-only backup or reserved slot."),
			Operation,
			*EMS->GetCurrentSaveGameName()), true);
		return false;
	}
	if (TargetSlot.TrimStartAndEnd().IsEmpty() || EMSAutosaveSlotsPrivate::IsReservedSlot(TargetSlot))
	{
		LogMessage(FString::Printf(
			TEXT("%s refused: EMS reserves the slot name %s."),
			Operation,
			*FSavePaths::ValidateSaveName(TargetSlot)), true);
		return false;
	}
	return true;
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

UEMSInfoSaveGame* UEMSAutosaveSubsystem::ReadSlotInfoSafe(
	UEMSObject& EMS, const FString& SlotName, const bool bAllowBackupFallback)
{
	const FString ValidSlot = FSavePaths::ValidateSaveName(SlotName.IsEmpty() ? EMS.GetCurrentSaveGameName() : SlotName);
	if (ValidSlot.IsEmpty())
	{
		return nullptr;
	}

	const FString PrimaryPath = EMS.SlotInfoSaveFile(ValidSlot);
	TArray<uint8> PrimaryData;
	const EFileValidity PrimaryValidity = FSaveFileIntegrity::LoadFromFile(FFileContext(0, PrimaryPath), PrimaryData);
	if (PrimaryValidity == EFileValidity::FILE_MISSING)
	{
		return nullptr;
	}
	if (PrimaryValidity == EFileValidity::FILE_VALID
		&& (FSaveFileIntegrity::VerifyCloudFile(PrimaryPath, PrimaryData)
			|| EMSAutosaveSlotsPrivate::IsLegacyArchive(PrimaryPath, PrimaryData)))
	{
		return EMS.GetSlotInfoObject(ValidSlot);
	}

	// Primary Slot.sav exists on disk but failed integrity verification. Evict any stale cache entry
	// and never feed unverified/headerless bytes into EMS's pre-177 Desktop decompressor (fatal assert).
	EMS.ClearCachedSaveSlot(ValidSlot);

	if (bAllowBackupFallback && !EMSAutosaveSlotsPrivate::IsReservedSlot(ValidSlot))
	{
		const FString BackupSlot = FSavePaths::GetBackupFileName(ValidSlot);
		const FString BackupPath = EMS.SlotInfoSaveFile(BackupSlot);
		TArray<uint8> BackupData;
		if (FSaveFileIntegrity::LoadFromFile(FFileContext(0, BackupPath), BackupData) == EFileValidity::FILE_VALID
			&& (FSaveFileIntegrity::VerifyCloudFile(BackupPath, BackupData)
				|| EMSAutosaveSlotsPrivate::IsLegacyArchive(BackupPath, BackupData)))
		{
			EMS.ClearCachedSaveSlot(BackupSlot);
			return EMS.GetSlotInfoObject(BackupSlot);
		}
	}

	return nullptr;
}

bool UEMSAutosaveSubsystem::SaveCustomWithoutSlotInfoStamp(
	UEMSObject& EMS, UEMSCustomSaveGame* Save, const bool bPreserveExistingBackup)
{
	if (!Save)
	{
		return false;
	}
	bool bDummyAutoBackup = false;
	UEMSPluginSettings* PluginSettings = GetMutableDefault<UEMSPluginSettings>();
	TGuardValue<bool> KeepBackup(
		PluginSettings ? PluginSettings->bAutoBackup : bDummyAutoBackup,
		(PluginSettings && !bPreserveExistingBackup) ? PluginSettings->bAutoBackup : false);

	if (!Save->bUseSaveSlot)
	{
		return EMS.SaveCustom(Save);
	}

	const FString ValidSlot = FSavePaths::ValidateSaveName(Save->SlotName);
	if (ValidSlot.IsEmpty())
	{
		return false;
	}

	if (!EMS.DoesSaveSlotExist(ValidSlot))
	{
		return EMS.SaveCustom(Save);
	}

	UEMSInfoSaveGame* Info = ReadSlotInfoSafe(EMS, ValidSlot, /*bAllowBackupFallback=*/false);
	if (!Info)
	{
		// EMS.SaveCustom() calls SaveSlotInfoObject() -> GetSlotInfoObject(), which would crash on
		// header-corrupted primary Slot.sav. Refuse cleanly instead of triggering EMS's legacy path.
		return false;
	}
	// Hold EMS's redundant-write throttle so custom-only updates never bump SlotInfo's timestamp.
	TGuardValue<double> SlotInfoThrottle(Info->LastSaveAttemptTime, DBL_MAX);
	return EMS.SaveCustom(Save);
}

const UEMSSaveSlotMetadata* UEMSAutosaveSubsystem::ReadSlotMetadata(UEMSObject& EMS, const FString& Slot)
{
	const FString ValidSlot = FSavePaths::ValidateSaveName(Slot);
	if (ValidSlot.IsEmpty())
	{
		return nullptr;
	}

	const FString& File = GetDefault<UEMSSaveSlotMetadata>()->SaveGameName;
	const FString PrimaryPath = EMS.CustomSaveFile(File, ValidSlot);
	TArray<uint8> PrimaryData;
	const EFileValidity PrimaryValidity = FSaveFileIntegrity::LoadFromFile(FFileContext(0, PrimaryPath), PrimaryData);
	if (PrimaryValidity == EFileValidity::FILE_MISSING)
	{
		return nullptr;
	}

	auto TryLoadVerified = [&EMS, &File](const FString& CandidateSlot, const FString& Path, const TArray<uint8>& Data) -> const UEMSSaveSlotMetadata*
	{
		if (!FSaveFileIntegrity::VerifyCloudFile(Path, Data))
		{
			return nullptr;
		}
		EMS.ClearCachedCustomSave(CandidateSlot, File);
		const UEMSSaveSlotMetadata* Metadata = Cast<UEMSSaveSlotMetadata>(
			EMS.GetCustomSave(UEMSSaveSlotMetadata::StaticClass(), CandidateSlot, File, false));
		return Metadata && Metadata->HasLoadedMetadata() ? Metadata : nullptr;
	};

	// Pre-verify with VerifyCloudFile before GetCustomSave so garbage bytes without an EMS header
	// never hit EMS's pre-177 legacy decompressor (which asserts fatally on invalid compressed headers).
	if (PrimaryValidity == EFileValidity::FILE_VALID)
	{
		if (const UEMSSaveSlotMetadata* Primary = TryLoadVerified(ValidSlot, PrimaryPath, PrimaryData))
		{
			return Primary;
		}
	}

	if (EMSAutosaveSlotsPrivate::IsReservedSlot(ValidSlot))
	{
		return nullptr;
	}

	const FString BackupSlot = FSavePaths::GetBackupFileName(ValidSlot);
	const FString BackupPath = EMS.CustomSaveFile(File, BackupSlot);
	TArray<uint8> BackupData;
	if (FSaveFileIntegrity::LoadFromFile(FFileContext(0, BackupPath), BackupData) != EFileValidity::FILE_VALID)
	{
		return nullptr;
	}
	return TryLoadVerified(BackupSlot, BackupPath, BackupData);
}

UEMSCheckpointSaveGame* UEMSAutosaveSubsystem::ReadCheckpointSave(UEMSObject& EMS, const FString& SaveSlot, bool* bOutUsedBackup)
{
	if (bOutUsedBackup)
	{
		*bOutUsedBackup = false;
	}
	const FString ResolvedSlot = FSavePaths::ValidateSaveName(SaveSlot.IsEmpty() ? EMS.GetCurrentSaveGameName() : SaveSlot);
	if (ResolvedSlot.IsEmpty())
	{
		return nullptr;
	}

	const FString& RecordFile = GetDefault<UEMSCheckpointSaveGame>()->SaveGameName;
	const FString PrimaryPath = EMS.CustomSaveFile(RecordFile, ResolvedSlot);
	TArray<uint8> PrimaryData;
	const EFileValidity PrimaryValidity = FSaveFileIntegrity::LoadFromFile(FFileContext(0, PrimaryPath), PrimaryData);
	if (PrimaryValidity == EFileValidity::FILE_MISSING)
	{
		return nullptr;
	}

	auto TryLoadVerified = [&EMS, &RecordFile, &ResolvedSlot](const FString& CandidateSlot, const FString& Path, const TArray<uint8>& Data) -> UEMSCheckpointSaveGame*
	{
		if (!FSaveFileIntegrity::VerifyCloudFile(Path, Data))
		{
			return nullptr;
		}
		// Never leave internal checkpoint records in EMS's CachedCustomSaves map.
		EMS.ClearCachedCustomSave(CandidateSlot, RecordFile);
		UEMSCheckpointSaveGame* Loaded = Cast<UEMSCheckpointSaveGame>(
			EMS.GetCustomSave(UEMSCheckpointSaveGame::StaticClass(), CandidateSlot, RecordFile, false));
		if (Loaded)
		{
			Loaded->SlotName = ResolvedSlot;
		}
		return Loaded;
	};

	// Pre-verify with VerifyCloudFile before GetCustomSave so header-corrupted EMSCheckpoint.sav
	// falls back cleanly to _bak0 instead of crashing inside EMS's pre-177 legacy decompressor.
	if (PrimaryValidity == EFileValidity::FILE_VALID)
	{
		if (UEMSCheckpointSaveGame* Primary = TryLoadVerified(ResolvedSlot, PrimaryPath, PrimaryData))
		{
			return Primary;
		}
	}

	if (EMSAutosaveSlotsPrivate::IsReservedSlot(ResolvedSlot))
	{
		return nullptr;
	}

	const FString BackupSlot = FSavePaths::GetBackupFileName(ResolvedSlot);
	const FString BackupPath = EMS.CustomSaveFile(RecordFile, BackupSlot);
	TArray<uint8> BackupData;
	if (FSaveFileIntegrity::LoadFromFile(FFileContext(0, BackupPath), BackupData) != EFileValidity::FILE_VALID)
	{
		return nullptr;
	}
	UEMSCheckpointSaveGame* Backup = TryLoadVerified(BackupSlot, BackupPath, BackupData);
	if (bOutUsedBackup)
	{
		*bOutUsedBackup = Backup != nullptr;
	}
	return Backup;
}

bool UEMSAutosaveSubsystem::WriteCheckpointSave(
	UEMSObject& EMS,
	const FString& SaveSlot,
	const FEMSCheckpointRecord& Record)
{
	const FString ValidSlot = FSavePaths::ValidateSaveName(SaveSlot);
	if (!Record.IsValid() || ValidSlot.IsEmpty() || EMSAutosaveSlotsPrivate::IsReservedSlot(ValidSlot))
	{
		return false;
	}

	UEMSCheckpointSaveGame* Save = NewObject<UEMSCheckpointSaveGame>(GetTransientPackage());
	if (!Save)
	{
		return false;
	}
	Save->SlotName = ValidSlot;
	Save->bHasCheckpoint = true;
	Save->LatestCheckpoint = Record;

	EMS.ClearCachedCustomSave(ValidSlot, Save->SaveGameName);
	return SaveCustomWithoutSlotInfoStamp(EMS, Save);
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
	const FString Name = CheckpointSlotName.TrimStartAndEnd();
	const FString DefaultSlot = FSavePaths::ValidateSaveName(Profile + TEXT("_checkpoint")).ToLower();
	if (!EMSAutosaveSlotsPrivate::HasStoredNamePart(Name))
	{
		return DefaultSlot;
	}
	const FString NamedSlot = FSavePaths::ValidateSaveName(Profile + TEXT("_checkpoint_") + Name).ToLower();
	return EMSAutosaveSlotsPrivate::IsReservedSlot(NamedSlot) ? DefaultSlot : NamedSlot;
}

FString UEMSAutosaveSubsystem::ResolveSaveSlotTarget(const FString& SlotName) const
{
	const UEMSObject* EMS = GetEMSObject();
	return EMS ? EMSAutosaveSlotsPrivate::ResolveExistingSlot(EMS->GetSortedSaveSlots(), SlotName) : SlotName;
}

FString UEMSAutosaveSubsystem::GetSlotProfile(const FString& SlotName)
{
	const FString Name = FSavePaths::ValidateSaveName(SlotName);
	const FString Separator = EMSAutosaveSlotsPrivate::StoredPart(TEXT("_"));

	const int32 Autosave = EMSAutosaveSlotsPrivate::FindMarker(Name, EMSAutosaveSlotsPrivate::StoredPart(TEXT("_Autosave_")), [](const FString& Rest)
	{
		return !Rest.IsEmpty()
			&& Rest.Len() <= 2
			&& Algo::AllOf(Rest, [](const TCHAR Char) { return FChar::IsDigit(Char); })
			&& FCString::Atoi(*Rest) < UEMSAutosaveSettings::MaxAutosaveSlots;
	});
	const int32 Manual = EMSAutosaveSlotsPrivate::FindMarker(Name, EMSAutosaveSlotsPrivate::StoredPart(TEXT("_Manual_")), [](const FString& Rest)
	{
		return !Rest.IsEmpty();
	});
	const int32 Checkpoint = EMSAutosaveSlotsPrivate::FindMarker(Name, EMSAutosaveSlotsPrivate::StoredPart(TEXT("_Checkpoint")), [&Separator](const FString& Rest)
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
	const UEMSObject* EMS = GetEMSObject();
	return EMS ? GetSlotProfile(EMS->GetCurrentSaveGameName()) : FString();
}

TArray<FString> UEMSAutosaveSubsystem::GetSaveSlots()
{
	FlushPendingRollbacks();

	UEMSObject* EMS = GetEMSObject();
	const FString Profile = GetSaveProfile();
	if (!EMS || Profile.IsEmpty() || IsBackupSaveUserSelected(EMS)
		|| EMSAutosaveSlotsPrivate::IsReservedSlot(EMS->GetCurrentSaveGameName()))
	{
		return {};
	}

	TArray<FSaveSlotInfo> ProfilesSlots;
	for (const FString& Slot : EMS->GetSortedSaveSlots())
	{
		if (!EMSAutosaveSlotsPrivate::IsReservedSlot(Slot)
			&& !IsPendingRollbackSlot(EMS, Slot)
			&& EMS->DoesSaveSlotExist(Slot)
			&& GetSlotProfile(Slot).Equals(Profile, ESearchCase::IgnoreCase))
		{
			// Restoring a failed overwrite changes the file's modification time, but the
			// saved timestamp still identifies where that slot belongs in the Continue list.
			const UEMSInfoSaveGame* Info = ReadSlotInfoSafe(*EMS, Slot, /*bAllowBackupFallback=*/true);
			FSaveSlotInfo& SlotEntry = ProfilesSlots.AddDefaulted_GetRef();
			SlotEntry.Name = Slot;
			SlotEntry.TimeStamp = Info ? Info->SlotInfo.TimeStamp : FDateTime::MinValue();
		}
	}
	return FSavePaths::GetSortedSaveSlots(ProfilesSlots);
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
	FlushPendingRollbacks();

	Details = FEMSSaveSlotDetails();
	UEMSObject* EMS = GetEMSObject();
	const FString Slot = FSavePaths::ValidateSaveName(SlotName);
	if (!EMS || IsBackupSaveUserSelected(EMS) || SlotName.TrimStartAndEnd().IsEmpty() || Slot.IsEmpty()
		|| EMSAutosaveSlotsPrivate::IsReservedSlot(Slot)
		|| IsPendingRollbackSlot(EMS, Slot)
		|| !EMS->DoesSaveSlotExist(Slot))
	{
		return false;
	}

	Details.SlotName = Slot;
	const UEMSInfoSaveGame* SlotInfo = ReadSlotInfoSafe(*EMS, Slot, /*bAllowBackupFallback=*/true);
	Details.TimeStamp = SlotInfo ? SlotInfo->SlotInfo.TimeStamp : FDateTime::MinValue();

	const FString Suffix = Slot.Mid(GetSlotProfile(Slot).Len());
	const FString ManualMarker = EMSAutosaveSlotsPrivate::StoredPart(TEXT("_Manual_"));
	const FString CheckpointMarker = EMSAutosaveSlotsPrivate::StoredPart(TEXT("_Checkpoint"));
	const FString AutosaveMarker = EMSAutosaveSlotsPrivate::StoredPart(TEXT("_Autosave_"));
	if (Suffix.StartsWith(ManualMarker))
	{
		Details.SaveType = EEMSSaveSlotType::Manual;
		Details.DisplayName = FText::FromString(Suffix.Mid(ManualMarker.Len()));
	}
	else if (Suffix.StartsWith(CheckpointMarker))
	{
		Details.SaveType = EEMSSaveSlotType::Checkpoint;
		const FString NamedMarker = CheckpointMarker + EMSAutosaveSlotsPrivate::StoredPart(TEXT("_"));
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
		if (const UEMSSaveSlotMetadata* Metadata = ReadSlotMetadata(*EMS, Slot))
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
		const FEMSCheckpointRecord Record = GetCheckpointForSlot(Slot);
		if (Record.IsValid() && FSavePaths::ValidateSaveName(Record.SaveSlot).Equals(Slot, ESearchCase::IgnoreCase))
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

bool UEMSAutosaveSubsystem::WriteSaveSlotMetadata(
	const FString& SlotName,
	const FText& DisplayName,
	const EEMSSaveSlotType SaveType,
	const bool bPreserveExistingBackup)
{
	UEMSObject* EMS = GetEMSObject();
	const FString ValidSlot = FSavePaths::ValidateSaveName(SlotName);
	if (!EMS || ValidSlot.IsEmpty() || EMSAutosaveSlotsPrivate::IsReservedSlot(ValidSlot)
		|| !ReadSlotInfoSafe(*EMS, ValidSlot, /*bAllowBackupFallback=*/false))
	{
		return false;
	}

	// Construct a fresh metadata object rather than loading the old file via GetCustomSave,
	// so a corrupt/headerless EMSSlotMetadata.sav cannot crash before being overwritten.
	UEMSSaveSlotMetadata* Metadata = NewObject<UEMSSaveSlotMetadata>(GetTransientPackage());
	if (!Metadata)
	{
		return false;
	}
	Metadata->SlotName = ValidSlot;
	Metadata->DisplayName = DisplayName.IsEmptyOrWhitespace() ? FText() : DisplayName;
	Metadata->SaveType = SaveType;

	EMS->ClearCachedCustomSave(ValidSlot, Metadata->SaveGameName);
	if (!SaveCustomWithoutSlotInfoStamp(*EMS, Metadata, bPreserveExistingBackup))
	{
		LogMessage(TEXT("The save slot's display metadata could not be written."), true);
		return false;
	}
	return true;
}

bool UEMSAutosaveSubsystem::SetSaveSlotDisplayName(const FString& SlotName, FText DisplayName)
{
	FlushPendingRollbacks();

	UEMSObject* EMS = GetEMSObject();
	FEMSSaveSlotDetails Details;
	if (bIsShuttingDown
		|| !Op.IsIdle()
		|| HasPendingRollbackForCurrentUser()
		|| !EMS
		|| EMS->IsAsyncTaskActive(false)
		|| !GetWorld()
		|| !EMSAddons::HasPersistenceAuthority(GetWorld()->GetNetMode())
		|| !GetSaveSlotDetails(SlotName, Details)
		|| !CanWriteAddonSave(Details.SlotName, TEXT("Set Save Slot Display Name")))
	{
		return false;
	}
	return WriteSaveSlotMetadata(Details.SlotName, DisplayName, Details.SaveType, /*bPreserveExistingBackup=*/true);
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
	const FString ValidRecordFile = FSavePaths::ValidateSaveName(RecordFile);
	const FString ValidMetadataFile = FSavePaths::ValidateSaveName(MetadataFile);
	TArray<FString> Files;
	TSet<FString> SeenCanonical;
	if (bIncludeCheckpointRecord)
	{
		Files.Add(RecordFile);
		SeenCanonical.Add(ValidRecordFile.ToLower());
	}

	const auto AddListed = [&Files, &SeenCanonical, &ValidRecordFile, &ValidMetadataFile](const FString& File)
	{
		const FString Trimmed = File.TrimStartAndEnd();
		if (Trimmed.IsEmpty())
		{
			return;
		}
		const FString ValidName = FSavePaths::ValidateSaveName(Trimmed);
		if (ValidName.IsEmpty()
			|| EMSAutosaveSlotsPrivate::IsReservedCustomFile(ValidName)
			|| ValidName.Equals(ValidRecordFile, ESearchCase::IgnoreCase)
			|| ValidName.Equals(ValidMetadataFile, ESearchCase::IgnoreCase))
		{
			return;
		}
		const FString Canonical = ValidName.ToLower();
		if (!SeenCanonical.Contains(Canonical))
		{
			SeenCanonical.Add(Canonical);
			Files.Add(ValidName);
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
	UEMSObject* EMS = GetEMSObject();
	if (!EMS || Profile.IsEmpty())
	{
		return FString();
	}

	const int32 Count = EMSAutosaveSlotsPrivate::GetConfiguredAutosaveSlotCount();
	if (Count <= 0)
	{
		return ResolveSaveSlotTarget(FSavePaths::ValidateSaveName(Profile));
	}

	const FString CurrentSlot = EMS->GetCurrentSaveGameName();
	const TArray<FString> ExistingSlots = EMS->GetSortedSaveSlots();
	FString Oldest;
	FDateTime OldestTime = FDateTime::MaxValue();
	for (int32 Index = 0; Index < Count; ++Index)
	{
		const FString Name = EMSAutosaveSlotsPrivate::ResolveExistingSlot(ExistingSlots, MakeAutosaveSlotName(Profile, Index));
		// With 2+ rotating slots, never overwrite the currently active slot so a failure can return to it.
		if (Count > 1 && Name.Equals(CurrentSlot, ESearchCase::IgnoreCase))
		{
			continue;
		}
		if (!EMS->DoesSaveSlotExist(Name))
		{
			return Name;
		}

		const UEMSInfoSaveGame* Info = ReadSlotInfoSafe(*EMS, Name, /*bAllowBackupFallback=*/true);
		const FDateTime Time = Info ? Info->SlotInfo.TimeStamp : FDateTime::MinValue();
		if (Oldest.IsEmpty() || Time < OldestTime)
		{
			Oldest = Name;
			OldestTime = Time;
		}
	}
	return Oldest;
}

bool UEMSAutosaveSubsystem::PreflightCarriedCustomFiles(
	const FString& SourceSlot,
	const FString& TargetSlot,
	const TArray<FString>& CarriedFiles,
	TArray<FPreparedCarriedFile>& OutFiles) const
{
	OutFiles.Reset();
	UEMSObject* EMS = GetEMSObject();
	const FString ValidSource = FSavePaths::ValidateSaveName(SourceSlot);
	const FString ValidTarget = FSavePaths::ValidateSaveName(TargetSlot);
	if (!EMS || ValidSource.IsEmpty() || ValidTarget.IsEmpty())
	{
		return false;
	}
	if (ValidSource.Equals(ValidTarget, ESearchCase::IgnoreCase))
	{
		return true;
	}

	const FString& RecordFile = GetDefault<UEMSCheckpointSaveGame>()->SaveGameName;
	for (const FString& File : CarriedFiles)
	{
		if (!EMS->DoesCustomSaveExist(ValidSource, File))
		{
			continue;
		}
		const FFileContext Source(0, EMS->CustomSaveFile(File, ValidSource));
		TArray<uint8> Data;
		const bool bPrimaryRead = (FSaveFileIntegrity::LoadFromFile(Source, Data) == EFileValidity::FILE_VALID);
		bool bLoaded = bPrimaryRead && FSaveFileIntegrity::VerifyCloudFile(Source.Path, Data);
		if (!bLoaded)
		{
			// Prefer a hash-valid _bak0 backup over a corrupt or unverified primary (mirrors PerformAutoBackup).
			const FFileContext BackupSource(0, FSavePaths::GetBackupSavePath(Source.Path));
			TArray<uint8> BackupData;
			if (FSaveFileIntegrity::LoadFromFile(BackupSource, BackupData) == EFileValidity::FILE_VALID
				&& FSaveFileIntegrity::VerifyCloudFile(BackupSource.Path, BackupData))
			{
				Data = MoveTemp(BackupData);
				bLoaded = true;
			}
			else if (!File.Equals(RecordFile, ESearchCase::IgnoreCase)
				&& bPrimaryRead
				&& EMSAutosaveSlotsPrivate::IsLegacyArchive(Source.Path, Data))
			{
				bLoaded = true;
			}
		}
		if (!bLoaded)
		{
			if (File.Equals(RecordFile, ESearchCase::IgnoreCase))
			{
				// A corrupt internal checkpoint record with no valid backup is already treated as
				// absent by GetCurrentCheckpoint; drop it instead of locking out future saves.
				LogMessage(FString::Printf(
					TEXT("Ignoring unreadable checkpoint record in %s while preparing save to %s."),
					*ValidSource,
					*ValidTarget), true);
				continue;
			}
			LogMessage(FString::Printf(
				TEXT("The save was not started because carried custom file %s in %s could not be read."),
				*File,
				*ValidSource), true);
			return false;
		}
		OutFiles.Add({ File, MoveTemp(Data) });
	}
	return true;
}

bool UEMSAutosaveSubsystem::SwitchSlotForSave(
	const FString& TargetSlot,
	const bool bRemoveStaleStreamingLevel,
	const bool bBackupStaleLevel)
{
	UEMSObject* EMS = GetEMSObject();
	const FString ValidTarget = FSavePaths::ValidateSaveName(TargetSlot);
	if (!EMS || ValidTarget.IsEmpty())
	{
		return false;
	}
	if (EMS->GetCurrentSaveGameName().Equals(ValidTarget, ESearchCase::IgnoreCase))
	{
		return true;
	}

	const bool bStreamingSession = EMS->AutoSaveLoadWorldPartition() || EMS->AutoSaveLoadStreamingLevels();
	if (bRemoveStaleStreamingLevel && bStreamingSession)
	{
		// EMS keeps restoring streamed cells/sublevels from session memory only when the target
		// slot has no stale Level file on disk. Back up the old Level file before removing it when
		// the new save will write Level data.
		const FFileContext LevelFile(0, EMS->ActorSaveFile(ValidTarget));
		if (FSaveFileIntegrity::DoesSaveExist(LevelFile))
		{
			if (bBackupStaleLevel)
			{
				BackupFileIfEnabled(LevelFile.Path);
			}
			EMS->DeleteDataFromSlot(ValidTarget, EDeleteSlotType::Level);
			if (FSaveFileIntegrity::DoesSaveExist(LevelFile))
			{
				LogMessage(FString::Printf(
					TEXT("Save refused: could not clear stale Level data in %s before switching."),
					*ValidTarget), true);
				return false;
			}
		}
	}

	EMS->SetCurrentSaveGameName(ValidTarget);
	return EMS->GetCurrentSaveGameName().Equals(ValidTarget, ESearchCase::IgnoreCase);
}

bool UEMSAutosaveSubsystem::PrepareSaveTarget(
	const FString& PreviousSlot,
	const FString& TargetSlot,
	const FString& SaveUser,
	const bool bIncludeCheckpointRecord,
	const int32 SaveDataFlags,
	FString& OutSaveSlot,
	TArray<FSaveFileSnapshot>& OutTargetFiles)
{
	OutSaveSlot.Reset();
	OutTargetFiles.Reset();
	UEMSObject* EMS = GetEMSObject();
	const FString ValidTarget = FSavePaths::ValidateSaveName(TargetSlot);
	const FString ValidPrevious = FSavePaths::ValidateSaveName(PreviousSlot);
	if (!EMS || !CanWriteAddonSave(ValidTarget, TEXT("The save")))
	{
		return false;
	}

	const TArray<FString> CarriedFiles = GetCarriedCustomFiles(bIncludeCheckpointRecord);
	TArray<FPreparedCarriedFile> PreloadedFiles;
	if (!PreflightCarriedCustomFiles(ValidPrevious, ValidTarget, CarriedFiles, PreloadedFiles))
	{
		return false;
	}

	const bool bSlotSwitch = !ValidPrevious.Equals(ValidTarget, ESearchCase::IgnoreCase);
	if (EMS->DoesSaveSlotExist(ValidTarget)
		&& !CaptureOverwriteFiles(*EMS, ValidTarget, bSlotSwitch, SaveDataFlags, CarriedFiles, OutTargetFiles))
	{
		LogMessage(FString::Printf(TEXT("The save was not started because the existing slot %s could not be preserved."), *ValidTarget), true);
		return false;
	}

	const FFileContext SlotInfo(0, EMS->SlotInfoSaveFile(ValidTarget));
	if (!EMSAutosaveSlotsPrivate::CanOpenArchive(SlotInfo.Path))
	{
		// EMS reads Slot.sav before stamping an overwrite. Remove the unreadable primary
		// only after capturing its bytes so it can be restored if the save fails.
		if (!FSaveFileIntegrity::DeleteSaveFile(SlotInfo))
		{
			LogMessage(FString::Printf(TEXT("The save was not started because damaged slot info in %s could not be replaced."), *ValidTarget), true);
			return false;
		}
		EMS->ClearCachedSaveSlot(ValidTarget);
	}

	if (bSlotSwitch)
	{
		const FString& RecordFile = GetDefault<UEMSCheckpointSaveGame>()->SaveGameName;
		bool bDropCheckpointRecord = false;
		if (bIncludeCheckpointRecord && EMS->DoesCustomSaveExist(ValidPrevious, RecordFile))
		{
			bool bUsedBackup = false;
			const FEMSCheckpointRecord SourceRecord = GetCheckpointForSlot(ValidPrevious, &bUsedBackup);
			const FString RecordSlot = SourceRecord.IsValid() ? FSavePaths::ValidateSaveName(SourceRecord.SaveSlot) : FString();
			// Never carry an invalid record, a record for a reserved slot or the slot being overwritten,
			// or a backup record from its own checkpoint slot (which GetCurrentCheckpoint already rejects).
			bDropCheckpointRecord = !SourceRecord.IsValid()
				|| EMSAutosaveSlotsPrivate::IsReservedSlot(RecordSlot)
				|| RecordSlot.Equals(ValidTarget, ESearchCase::IgnoreCase)
				|| (bUsedBackup && RecordSlot.Equals(ValidPrevious, ESearchCase::IgnoreCase));
		}

		// Switch slots first so any stale streaming Level refusal happens before mutating carried files.
		if (!SwitchSlotForSave(ValidTarget, /*bRemoveStaleStreamingLevel=*/true, EMSFLAG::IsLevel(SaveDataFlags)))
		{
			if (!OutTargetFiles.IsEmpty())
			{
				RollbackFailedSave(ValidPrevious, ValidTarget, SaveUser, MoveTemp(OutTargetFiles));
			}
			LogMessage(FString::Printf(
				TEXT("The save was not started because EMS did not switch to %s."),
				*ValidTarget), true);
			return false;
		}

		for (const FString& File : CarriedFiles)
		{
			const bool bDropped = bDropCheckpointRecord && File.Equals(RecordFile, ESearchCase::IgnoreCase);
			const FPreparedCarriedFile* Loaded = !bDropped
				? PreloadedFiles.FindByPredicate([&File](const FPreparedCarriedFile& Entry)
					{
						return Entry.FileName.Equals(File, ESearchCase::IgnoreCase);
					})
				: nullptr;

			if (Loaded)
			{
				EMS->ClearCachedCustomSave(ValidTarget, File);
				const FFileContext TargetContext(0, EMS->CustomSaveFile(File, ValidTarget));
				BackupFileIfEnabled(TargetContext.Path);
				if (!FSaveFileIntegrity::SaveToFile(TargetContext, Loaded->Data))
				{
					RollbackFailedSave(ValidPrevious, ValidTarget, SaveUser, MoveTemp(OutTargetFiles));
					LogMessage(FString::Printf(
						TEXT("The save was not started: could not copy carried file %s into %s."),
						*File,
						*ValidTarget), true);
					return false;
				}
			}
			else if (EMS->DoesCustomSaveExist(ValidTarget, File))
			{
				BackupFileIfEnabled(EMS->CustomSaveFile(File, ValidTarget));
				if (!DeleteCustomSaveFile(*EMS, ValidTarget, File))
				{
					RollbackFailedSave(ValidPrevious, ValidTarget, SaveUser, MoveTemp(OutTargetFiles));
					LogMessage(FString::Printf(
						TEXT("The save was not started: could not clear outdated carried file %s in %s."),
						*File,
						*ValidTarget), true);
					return false;
				}
			}
		}
	}

	OutSaveSlot = EMS->GetCurrentSaveGameName();
	return true;
}

bool UEMSAutosaveSubsystem::CaptureOverwriteFiles(
	UEMSObject& EMS,
	const FString& TargetSlot,
	const bool bSlotSwitch,
	const int32 SaveDataFlags,
	const TArray<FString>& CarriedFiles,
	TArray<FSaveFileSnapshot>& OutFiles) const
{
	ISaveGameSystem* SaveSystem = IPlatformFeaturesModule::Get().GetSaveGameSystem();
	if (!SaveSystem)
	{
		return false;
	}
	const bool bAutoBackup = UEMSPluginSettings::Get()->bAutoBackup;
	const auto Capture = [&OutFiles, SaveSystem, bAutoBackup](const FString& Path, const FString& CustomFile = FString())
	{
		auto Read = [&OutFiles, SaveSystem, &CustomFile](const FString& FilePath)
		{
			FSaveFileSnapshot Snapshot;
			Snapshot.Path = FilePath;
			Snapshot.CustomFile = CustomFile;
			if (!SaveSystem->DoesSaveGameExist(*FilePath, 0))
			{
				Snapshot.bExisted = false;
				OutFiles.Add(MoveTemp(Snapshot));
				return true;
			}
			// Read raw bytes via ISaveGameSystem so 0-byte or zero-leading corrupt files can still
			// be snapshotted and overwritten instead of failing FSaveFileIntegrity::IsZeroData forever.
			if (!SaveSystem->LoadGame(false, *FilePath, 0, Snapshot.Data))
			{
				return false;
			}
			Snapshot.bExisted = true;
			OutFiles.Add(MoveTemp(Snapshot));
			return true;
		};
		return Read(Path) && (!bAutoBackup || Read(FSavePaths::GetBackupSavePath(Path)));
	};

	// Only snapshot files the addon or its EMS task can change. Backups may be rotated by either.
	if (!Capture(EMS.SlotInfoSaveFile(TargetSlot))
		|| (EMSFLAG::IsPlayer(SaveDataFlags) && !Capture(EMS.PlayerSaveFile(TargetSlot)))
		|| ((EMSFLAG::IsLevel(SaveDataFlags)
				|| (bSlotSwitch && (EMS.AutoSaveLoadWorldPartition() || EMS.AutoSaveLoadStreamingLevels())))
			&& !Capture(EMS.ActorSaveFile(TargetSlot))))
	{
		return false;
	}

	TArray<FString> CustomFiles = bSlotSwitch ? CarriedFiles : TArray<FString>();
	CustomFiles.AddUnique(GetDefault<UEMSCheckpointSaveGame>()->SaveGameName);
	CustomFiles.AddUnique(GetDefault<UEMSSaveSlotMetadata>()->SaveGameName);
	for (const FString& File : CustomFiles)
	{
		if (!Capture(EMS.CustomSaveFile(File, TargetSlot), File))
		{
			return false;
		}
	}
	return true;
}

bool UEMSAutosaveSubsystem::RestoreOverwriteFiles(UEMSObject& EMS, FPendingSaveRollback& Rollback)
{
	ISaveGameSystem* SaveSystem = IPlatformFeaturesModule::Get().GetSaveGameSystem();
	const bool bMatchesCurrentUser = EMS.GetCurrentSaveUserName().Equals(Rollback.SaveUser, ESearchCase::IgnoreCase);
	const FString BackupSlot = FSavePaths::GetBackupFileName(Rollback.FailedSlot);
	if (bMatchesCurrentUser)
	{
		// Drop slot info cached during the failed save, including its write timestamp.
		EMS.ClearCachedSaveSlot(Rollback.FailedSlot);
		EMS.ClearCachedSaveSlot(BackupSlot);
	}

	Rollback.FilesToRestore.RemoveAllSwap([&EMS, &Rollback, &BackupSlot, SaveSystem, bMatchesCurrentUser](const FSaveFileSnapshot& File)
	{
		if (bMatchesCurrentUser && !File.CustomFile.IsEmpty())
		{
			EMS.ClearCachedCustomSave(Rollback.FailedSlot, File.CustomFile);
			EMS.ClearCachedCustomSave(BackupSlot, File.CustomFile);
		}
		const FFileContext Context(0, File.Path);
		if (!File.bExisted)
		{
			return !FSaveFileIntegrity::DoesSaveExist(Context) || FSaveFileIntegrity::DeleteSaveFile(Context);
		}

		// Avoid replacing files that the failed save never touched, including files still locked by the OS.
		if (SaveSystem && SaveSystem->DoesSaveGameExist(*File.Path, 0))
		{
			TArray<uint8> CurrentData;
			if (SaveSystem->LoadGame(false, *File.Path, 0, CurrentData) && CurrentData == File.Data)
			{
				return true;
			}
		}

		if (EMSAutosaveSlotsPrivate::HasMinimalArchiveHeader(File.Data))
		{
			return FSaveFileIntegrity::SaveToFile(Context, File.Data);
		}
		return SaveSystem && SaveSystem->SaveGame(false, *File.Path, 0, File.Data);
	});
	return Rollback.FilesToRestore.IsEmpty();
}

void UEMSAutosaveSubsystem::QueuePendingRollback(
	const FString& PreviousSlot,
	const FString& FailedSlot,
	const FString& SaveUser,
	const bool bDeleteFailedSlot,
	TArray<FSaveFileSnapshot> FilesToRestore)
{
	const FString ValidFailed = FSavePaths::ValidateSaveName(FailedSlot);
	if (ValidFailed.IsEmpty())
	{
		return;
	}
	// A user cannot start another addon operation until their pending rollback has been flushed.
	PendingRollbacks.Add({ PreviousSlot, ValidFailed, SaveUser, bDeleteFailedSlot, MoveTemp(FilesToRestore) });
}

void UEMSAutosaveSubsystem::ClearPendingRollbackFor(const FString& SaveUser, const FString& SlotName)
{
	const FString ValidSlot = FSavePaths::ValidateSaveName(SlotName);
	if (ValidSlot.IsEmpty() || PendingRollbacks.IsEmpty())
	{
		return;
	}
	PendingRollbacks.RemoveAllSwap([&SaveUser, &ValidSlot](const FPendingSaveRollback& Entry)
	{
		return Entry.SaveUser.Equals(SaveUser, ESearchCase::IgnoreCase)
			&& Entry.FailedSlot.Equals(ValidSlot, ESearchCase::IgnoreCase);
	});
}

bool UEMSAutosaveSubsystem::HasPendingRollbackForCurrentUser() const
{
	if (PendingRollbacks.IsEmpty())
	{
		return false;
	}
	const UEMSObject* EMS = GetEMSObject();
	if (!EMS)
	{
		return false;
	}
	const FString CurrentUser = EMS->GetCurrentSaveUserName();
	return PendingRollbacks.ContainsByPredicate([&CurrentUser](const FPendingSaveRollback& Entry)
	{
		return Entry.SaveUser.Equals(CurrentUser, ESearchCase::IgnoreCase);
	});
}

bool UEMSAutosaveSubsystem::IsPendingRollbackSlot(const UEMSObject* EMS, const FString& SlotName) const
{
	if (PendingRollbacks.IsEmpty() || !EMS)
	{
		return false;
	}
	const FString ValidSlot = FSavePaths::ValidateSaveName(SlotName);
	if (ValidSlot.IsEmpty())
	{
		return false;
	}
	const FString CurrentUser = EMS->GetCurrentSaveUserName();
	return PendingRollbacks.ContainsByPredicate([&CurrentUser, &ValidSlot](const FPendingSaveRollback& Entry)
	{
		return (Entry.bDeleteFailedSlot || !Entry.FilesToRestore.IsEmpty())
			&& Entry.SaveUser.Equals(CurrentUser, ESearchCase::IgnoreCase)
			&& Entry.FailedSlot.Equals(ValidSlot, ESearchCase::IgnoreCase);
	});
}

bool UEMSAutosaveSubsystem::FlushPendingRollbacks(const bool bIgnoreRetryBackoff)
{
	if (PendingRollbacks.IsEmpty())
	{
		return true;
	}

	UEMSObject* EMS = GetEMSObject();
	if (!EMS || EMS->IsAsyncTaskActive(false))
	{
		return false;
	}

	const FString CurrentUser = EMS->GetCurrentSaveUserName();
	const double Now = FPlatformTime::Seconds();
	for (int32 Index = PendingRollbacks.Num() - 1; Index >= 0; --Index)
	{
		FPendingSaveRollback& Rollback = PendingRollbacks[Index];
		if (!bIgnoreRetryBackoff && Now < Rollback.RetryAfterSeconds)
		{
			continue;
		}
		if (!Rollback.SaveUser.Equals(CurrentUser, ESearchCase::IgnoreCase))
		{
			// Restore or delete another user's failed save immediately without changing CurrentSaveUserName
			// in config (snapshot paths are already user-qualified; Save Users are desktop-only in EMS).
			if (!Rollback.FilesToRestore.IsEmpty() && !RestoreOverwriteFiles(*EMS, Rollback))
			{
				Rollback.RetryAfterSeconds = Now + 1.0;
				LogMessage(FString::Printf(TEXT("Rollback of %s could not restore every overwritten file. Retrying."),
					*Rollback.FailedSlot), true);
				continue;
			}
			if (Rollback.bDeleteFailedSlot && !FSettingHelpers::IsConsoleFileSystem()
				&& !EMSAutosaveSlotsPrivate::IsReservedSlot(Rollback.FailedSlot))
			{
				const FString UserBaseDir = Rollback.SaveUser.IsEmpty()
					? (FPaths::ProjectSavedDir() + EMS::SaveGamesFolder)
					: (FPaths::ProjectSavedDir() + EMS::SaveGamesFolder + EMS::UserDir + EMS::Slash
						+ FSavePaths::ValidateSaveName(Rollback.SaveUser) + EMS::Slash);
				const FString SlotDir = FPaths::Combine(UserBaseDir, Rollback.FailedSlot);
				if (IFileManager::Get().DirectoryExists(*SlotDir))
				{
					FSavePaths::DeleteSaveDirectory(UserBaseDir, Rollback.FailedSlot, TEXT("Save Slot"));
				}
				if (IFileManager::Get().DirectoryExists(*SlotDir))
				{
					Rollback.RetryAfterSeconds = Now + 1.0;
					continue;
				}
				Rollback.bDeleteFailedSlot = false;
			}
			if (Rollback.FilesToRestore.IsEmpty() && !Rollback.bDeleteFailedSlot
				&& (bIsShuttingDown || Rollback.PreviousSlot.Equals(Rollback.FailedSlot, ESearchCase::IgnoreCase)))
			{
				PendingRollbacks.RemoveAtSwap(Index);
			}
			continue;
		}

		if (!Rollback.PreviousSlot.Equals(Rollback.FailedSlot, ESearchCase::IgnoreCase)
			&& IsCurrentSaveContext(EMS, Rollback.FailedSlot, Rollback.SaveUser))
		{
			EMS->SetCurrentSaveGameName(Rollback.PreviousSlot);
			if (!EMS->GetCurrentSaveGameName().Equals(Rollback.PreviousSlot, ESearchCase::IgnoreCase))
			{
				Rollback.RetryAfterSeconds = Now + 1.0;
				LogMessage(FString::Printf(TEXT("Rollback of %s could not switch EMS back to %s."),
					*Rollback.FailedSlot, *Rollback.PreviousSlot), true);
				continue;
			}
		}

		if (!Rollback.FilesToRestore.IsEmpty() && !RestoreOverwriteFiles(*EMS, Rollback))
		{
			Rollback.RetryAfterSeconds = Now + 1.0;
			LogMessage(FString::Printf(TEXT("Rollback of %s could not restore every overwritten file. Retrying."),
				*Rollback.FailedSlot), true);
			continue;
		}

		if (Rollback.bDeleteFailedSlot)
		{
			DeleteSaveSlotData(*EMS, Rollback.FailedSlot);
			bool bHasLeftoverFiles = EMS->DoesSaveSlotExist(Rollback.FailedSlot)
				|| FSaveFileIntegrity::DoesSaveExist(FFileContext(0, EMS->PlayerSaveFile(Rollback.FailedSlot)))
				|| FSaveFileIntegrity::DoesSaveExist(FFileContext(0, EMS->ActorSaveFile(Rollback.FailedSlot)))
				|| EMS->DoesCustomSaveExist(Rollback.FailedSlot, GetDefault<UEMSSaveSlotMetadata>()->SaveGameName);
			if (!bHasLeftoverFiles)
			{
				for (const FString& File : GetCarriedCustomFiles(true))
				{
					if (EMS->DoesCustomSaveExist(Rollback.FailedSlot, File))
					{
						bHasLeftoverFiles = true;
						break;
					}
				}
			}
			if (bHasLeftoverFiles)
			{
				// Keep an incomplete slot out of Continue while a file lock delays cleanup.
				Rollback.RetryAfterSeconds = Now + 1.0;
				continue;
			}
		}
		PendingRollbacks.RemoveAtSwap(Index);
	}

	return !HasPendingRollbackForCurrentUser();
}

void UEMSAutosaveSubsystem::RollbackFailedSave(
	const FString& PreviousSlot,
	const FString& FailedSlot,
	const FString& SaveUser,
	TArray<FSaveFileSnapshot> TargetFilesBeforeSave)
{
	const bool bDeleteFailedSlot = TargetFilesBeforeSave.IsEmpty();
	QueuePendingRollback(PreviousSlot, FailedSlot, SaveUser, bDeleteFailedSlot, MoveTemp(TargetFilesBeforeSave));
	FlushPendingRollbacks();
}

void UEMSAutosaveSubsystem::DeleteSaveSlotData(UEMSObject& EMS, const FString& SlotName) const
{
	const FString ValidSlot = FSavePaths::ValidateSaveName(SlotName);
	if (EMS.IsAsyncTaskActive(false) || ValidSlot.IsEmpty() || EMSAutosaveSlotsPrivate::IsReservedSlot(ValidSlot))
	{
		return;
	}

	EMS.DeleteAllSaveDataForSlot(ValidSlot);
	if (!FSettingHelpers::IsConsoleFileSystem())
	{
		return;
	}

	// Console file systems cannot enumerate slot directories; explicitly delete uncached addon files.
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

bool UEMSAutosaveSubsystem::HasWrittenSlotInfo(const FString& SlotName, const double WriteStartSeconds) const
{
	UEMSObject* EMS = GetEMSObject();
	const UEMSInfoSaveGame* Info = EMS ? ReadSlotInfoSafe(*EMS, SlotName, /*bAllowBackupFallback=*/false) : nullptr;
	if (!Info || Info->LastSaveAttemptTime < WriteStartSeconds)
	{
		LogMessage(TEXT("The actor save finished, but EMS did not write its slot info. The save is incomplete."), true);
		return false;
	}
	return true;
}

bool UEMSAutosaveSubsystem::ManualSave(const FString& SaveName, FText DisplayName)
{
	FlushPendingRollbacks();

	UWorld* World = GetWorld();
	UEMSObject* EMS = GetEMSObject();
	const UEMSAutosaveSettings* Settings = GetDefault<UEMSAutosaveSettings>();
	if (bIsShuttingDown
		|| !Op.IsIdle()
		|| HasPendingRollbackForCurrentUser()
		|| IsProgressLoadActive()
		|| !World
		|| !World->IsGameWorld()
		|| World->bIsTearingDown
		|| !EMSAddons::HasPersistenceAuthority(World->GetNetMode())
		|| !EMS
		|| !Settings
		|| IsSavingExcludedOn(World, TEXT("Manual Save")))
	{
		return false;
	}
	if (!HasValidSaveDataFlags(Settings->SaveDataFlags))
	{
		LogMessage(TEXT("Manual Save refused: no EMS save data groups are enabled."), true);
		return false;
	}

	const FString TrimmedName = SaveName.TrimStartAndEnd();
	const FString Profile = GetSaveProfile();
	if (Profile.IsEmpty() || !EMSAutosaveSlotsPrivate::HasStoredNamePart(TrimmedName))
	{
		LogMessage(TEXT("Manual Save refused: Save Name is empty or contains no characters EMS can store."), true);
		return false;
	}

	const FString TargetSlot = ResolveSaveSlotTarget(MakeManualSlotName(Profile, TrimmedName));
	if (!CanWriteAddonSave(TargetSlot, TEXT("Manual Save")))
	{
		return false;
	}
	if (EMS->IsAsyncTaskActive(false) || IsStreamingSaveBlocked(Settings->SaveDataFlags))
	{
		LogMessage(TEXT("Manual Save refused: EMS is busy or level streaming is not ready."), true);
		return false;
	}

	return StartSave(
		EMSAutosaveSlotsPrivate::ManualSaveReason,
		Profile,
		TargetSlot,
		nullptr,
		nullptr,
		DisplayName.IsEmptyOrWhitespace() ? FText::FromString(TrimmedName) : DisplayName,
		EEMSSaveSlotType::Manual,
		/*bBroadcastSyncFailure=*/false);
}

bool UEMSAutosaveSubsystem::LoadSave(const FString& SlotName)
{
	FlushPendingRollbacks();

	UWorld* World = GetWorld();
	UEMSObject* EMS = GetEMSObject();
	const UEMSAutosaveSettings* Settings = GetDefault<UEMSAutosaveSettings>();
	if (bIsShuttingDown
		|| !Op.IsIdle()
		|| HasPendingRollbackForCurrentUser()
		|| !World
		|| !World->IsGameWorld()
		|| World->bIsTearingDown
		|| !EMSAddons::HasPersistenceAuthority(World->GetNetMode())
		|| !EMS
		|| !Settings)
	{
		return false;
	}
	if (!HasValidSaveDataFlags(Settings->SaveDataFlags))
	{
		LogMessage(TEXT("Load Save refused: no EMS save data groups are enabled."), true);
		return false;
	}

	const FString Slot = FSavePaths::ValidateSaveName(SlotName);
	if (Slot.IsEmpty()
		|| IsBackupSaveUserSelected(EMS)
		|| EMSAutosaveSlotsPrivate::IsReservedSlot(Slot)
		|| IsPendingRollbackSlot(EMS, Slot)
		|| !EMS->DoesSaveSlotExist(Slot))
	{
		LogMessage(FString::Printf(TEXT("Load Save refused %s: the slot does not exist or is reserved."), *SlotName), true);
		return false;
	}

	if (!CanOpenSlotArchives(*EMS, Slot, Settings->SaveDataFlags))
	{
		return false;
	}

	const UEMSInfoSaveGame* Info = ReadSlotInfoSafe(*EMS, Slot, /*bAllowBackupFallback=*/true);
	const FName SavedLevel = Info ? Info->SlotInfo.Level : NAME_None;
	if (SavedLevel.IsNone())
	{
		LogMessage(FString::Printf(TEXT("Load Save refused %s: its slot info names no level."), *Slot), true);
		return false;
	}
	if (FAsyncSaveHelpers::IsAsyncTaskActive(ESaveGameMode::MODE_All, false))
	{
		LogMessage(TEXT("Load Save refused: another EMS save or load is already active."), true);
		return false;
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
		GEngine->MakeSureMapNameIsValid(TargetPackage);
	}

	if (PendingRequest.IsPending())
	{
		CancelPendingRequest(TEXT("Pending autosave canceled because a save load started."), false);
	}
	ClearCheckpointPlayerPlacement();

	const FString PreviousSlot = EMS->GetCurrentSaveGameName();
	const FString User = EMS->GetCurrentSaveUserName();
	EMS->SetCurrentSaveGameName(Slot);
	if (!EMS->GetCurrentSaveGameName().Equals(Slot, ESearchCase::IgnoreCase))
	{
		LogMessage(FString::Printf(TEXT("Load Save could not make %s the current EMS slot."), *Slot), true);
		return false;
	}
	EMSAutosaveMapTravel::NormalizeReverseLevelRedirects();

	Op.Kind = EEMSOperationKind::TravelingToLoadSave;
	Op.LoadSlot = Slot;
	Op.LoadUser = User;
	Op.LoadLevel = FName(*TargetPackage);
	Op.SlotBeforeLoad = PreviousSlot;

	UGameplayStatics::OpenLevel(this, Op.LoadLevel, true);
	return true;
}

bool UEMSAutosaveSubsystem::CanOpenSlotArchives(UEMSObject& EMS, const FString& Slot, const int32 SaveDataFlags) const
{
	// Streaming startup can read Level data on arrival even for Player-only loads.
	const bool bMayReadLevel = EMSFLAG::IsLevel(SaveDataFlags) || (FSettingHelpers::IsContainingStreamMultiLevelSave()
		&& UEMSPluginSettings::Get()->LevelStreamSaving != EAutoSaveStreamMethod::Disabled);
	if (!EMSAutosaveSlotsPrivate::CanOpenArchive(EMS.SlotInfoSaveFile(Slot))
		|| (EMSFLAG::IsPlayer(SaveDataFlags) && !EMSAutosaveSlotsPrivate::CanOpenArchive(EMS.PlayerSaveFile(Slot)))
		|| (bMayReadLevel && !EMSAutosaveSlotsPrivate::CanOpenArchive(EMS.ActorSaveFile(Slot))))
	{
		LogMessage(FString::Printf(TEXT("Load refused: Slot, Player, or Level data in %s cannot be safely read or recovered."), *Slot), true);
		return false;
	}
	return true;
}

void UEMSAutosaveSubsystem::BeginSaveLoad(UWorld* LoadedWorld)
{
	const UEMSAutosaveSettings* Settings = GetDefault<UEMSAutosaveSettings>();
	UEMSObject* EMS = GetEMSObject();
	if (!Settings
		|| !HasValidSaveDataFlags(Settings->SaveDataFlags)
		|| !EMS
		|| !LoadedWorld
		|| !EMSAddons::HasPersistenceAuthority(LoadedWorld->GetNetMode()))
	{
		FailActiveLoad(TEXT("The save could not be loaded because the new world is not valid for loading."));
		return;
	}
	if (!IsCurrentSaveContext(EMS, Op.LoadSlot, Op.LoadUser))
	{
		FailActiveLoad(TEXT("Save loading was canceled because the current EMS user or slot changed during travel."));
		return;
	}

	const FString TargetLevelName = Op.LoadLevel.ToString();
	const FString LoadedLevelName = FLevelHelpers::GetWorldLevelName(LoadedWorld, false);
	const FString RedirectedLevelName = FLevelHelpers::GetWorldLevelName(LoadedWorld, true);
	const bool bShortTarget = FPackageName::IsShortPackageName(TargetLevelName);
	const bool bMatchesLoaded = bShortTarget
		? FPackageName::GetShortName(LoadedLevelName).Equals(TargetLevelName, ESearchCase::IgnoreCase)
		: LoadedLevelName.Equals(TargetLevelName, ESearchCase::IgnoreCase);
	const bool bMatchesRedirected = bShortTarget
		? FPackageName::GetShortName(RedirectedLevelName).Equals(TargetLevelName, ESearchCase::IgnoreCase)
		: RedirectedLevelName.Equals(TargetLevelName, ESearchCase::IgnoreCase);
	if (!bMatchesLoaded && !bMatchesRedirected)
	{
		FailActiveLoad(FString::Printf(TEXT("Save travel ended in a different map than %s."), *TargetLevelName));
		return;
	}

	EMS->AssignLevelName(LoadedWorld);
	if (!StartLoadTask(LoadedWorld, EEMSOperationKind::LoadingSave))
	{
		FailActiveLoad(TEXT("The save could not be loaded because EMS could not start a load operation."));
	}
}
