//Easy Multi Save Addons - Copyright (C) 2026 by Michael Hegemann.
#include "EMSCheckpointUtils.h"

#include "EMSAutosaveMapTravel.h"
#include "EMSCheckpointSaveGame.h"
#include "EMSPaths.h"
#include "Engine/World.h"
#include "Misc/PackageName.h"
#include "UObject/Package.h"

FSoftObjectPath EMSCheckpoint::GetWorldAssetPath(const UWorld* World)
{
	if (!World)
	{
		return FSoftObjectPath();
	}

	const FString PackageName = UWorld::RemovePIEPrefix(World->GetOutermost()->GetName());
	const FString AssetName = FPackageName::GetShortName(PackageName);
	return FSoftObjectPath(PackageName + TEXT(".") + AssetName);
}

bool EMSCheckpoint::IsSameWorld(const UWorld* World, const FSoftObjectPath& WorldPath)
{
	if (!World || WorldPath.IsNull())
	{
		return false;
	}

	const FSoftObjectPath CurrentPath = GetWorldAssetPath(World);
	const FString CurrentPackage = CurrentPath.GetLongPackageName();
	const FString TargetPackage = WorldPath.GetLongPackageName();
	if (CurrentPath.GetAssetPath() == WorldPath.GetAssetPath()
		|| (!TargetPackage.IsEmpty() && CurrentPackage.Equals(TargetPackage, ESearchCase::IgnoreCase)))
	{
		return true;
	}

	// Honor EMS Level Redirects so checkpoints saved before a map rename still match the renamed world.
	const FString ResolvedPackage = EMSAutosaveMapTravel::ResolveLevelPackage(WorldPath.ToString());
	if (!ResolvedPackage.IsEmpty() && CurrentPackage.Equals(ResolvedPackage, ESearchCase::IgnoreCase))
	{
		return true;
	}

	const FString ReversedCurrent = FPackageName::ObjectPathToPackageName(FRedirectHelpers::ResolveWorldLevel(CurrentPackage));
	return !ReversedCurrent.IsEmpty()
		&& !ReversedCurrent.Equals(CurrentPackage, ESearchCase::IgnoreCase)
		&& (ReversedCurrent.Equals(ResolvedPackage, ESearchCase::IgnoreCase)
			|| ReversedCurrent.Equals(TargetPackage, ESearchCase::IgnoreCase));
}

bool EMSCheckpoint::ResolveRecord(const UEMSCheckpointSaveGame* Save, FEMSCheckpointRecord& OutRecord)
{
	OutRecord = FEMSCheckpointRecord();
	if (!Save || !Save->bHasCheckpoint)
	{
		return false;
	}

	FEMSCheckpointRecord Record = Save->LatestCheckpoint;
	// Loading a soft object path in PIE adds the PIE prefix to it; keep records PIE-free.
	if (!Record.World.IsNull())
	{
		Record.World = FSoftObjectPath(UWorld::RemovePIEPrefix(Record.World.ToString()));
	}

	if (!Record.IsValid())
	{
		return false;
	}
	OutRecord = Record;
	return true;
}
