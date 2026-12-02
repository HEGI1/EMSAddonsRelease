//Easy Multi Save Addons - Copyright (C) 2026 by Michael Hegemann.
#include "EMSAutosaveMapTravel.h"

#include "EMSPluginSettings.h"
#include "Misc/PackageName.h"

FString EMSAutosaveMapTravel::ResolveLevelPackage(const FString& SavedLevel)
{
	const TMap<FString, FString>& Redirects = UEMSPluginSettings::Get()->LevelRedirects;
	if (const FString* Exact = Redirects.Find(SavedLevel); Exact && !Exact->IsEmpty())
	{
		return FPackageName::ObjectPathToPackageName(*Exact);
	}

	const FString SavedPackage = FPackageName::ObjectPathToPackageName(SavedLevel);
	const bool bShortName = FPackageName::IsShortPackageName(SavedPackage);
	FString Target;
	for (const TPair<FString, FString>& Redirect : Redirects)
	{
		if (Redirect.Value.IsEmpty())
		{
			continue;
		}
		const FString SourcePackage = FPackageName::ObjectPathToPackageName(Redirect.Key);
		const FString SourceName = bShortName ? FPackageName::GetShortName(SourcePackage) : SourcePackage;
		if (!SourceName.Equals(SavedPackage, ESearchCase::IgnoreCase))
		{
			continue;
		}
		const FString TargetPackage = FPackageName::ObjectPathToPackageName(Redirect.Value);
		if (!Target.IsEmpty() && !Target.Equals(TargetPackage, ESearchCase::IgnoreCase))
		{
			return FString();
		}
		Target = TargetPackage;
	}
	return Target.IsEmpty() ? SavedPackage : Target;
}

void EMSAutosaveMapTravel::NormalizeReverseLevelRedirects()
{
	UEMSPluginSettings* Settings = GetMutableDefault<UEMSPluginSettings>();
	for (const TPair<FString, FString>& Redirect : Settings->LevelRedirects)
	{
		const FString OldPackage = FPackageName::ObjectPathToPackageName(Redirect.Key);
		const FString NewPackage = FPackageName::ObjectPathToPackageName(Redirect.Value);
		if (OldPackage.IsEmpty() || NewPackage.IsEmpty()
			|| (OldPackage == Redirect.Key && NewPackage == Redirect.Value))
		{
			continue;
		}

		// EMS looks up the world by package and actors by short map name.
		FString& OldName = Settings->ReverseLevelRedirects.FindOrAdd(NewPackage, OldPackage);
		OldName = FPackageName::ObjectPathToPackageName(OldName);
		FString& OldShortName = Settings->ReverseShortLevelRedirects.FindOrAdd(
			FPackageName::GetShortName(NewPackage), FPackageName::GetShortName(OldName));
		OldShortName = FPackageName::ObjectPathToPackageName(OldShortName);
	}
}
