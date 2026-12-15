// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "Structs/NetGUIDStructs.h"

// This Write/Read pair is the INTER-THREAD command-queue format (C_AddTsRepNetGUIDPairData, fanned
// to every rep thread in-process), not a network packet layout - nothing sends it over a socket. So
// changing it is not a cross-process compatibility concern, but ObjName still cannot be dropped:
// the receiving threads populate FObjGUIDCacheData from it, and GetClass() / the cross-DS spawn path
// need the archetype path it carries.
void FTsRepNetGUIDPairData::Write(FTsRepWriter& InWriter) const
{
	InWriter << OwnerPlayerUniqueId;
	InWriter << DSPort;
	InWriter << OuterNetGUID;
	InWriter << NetGUID;
	InWriter << ObjName;
	InWriter << NetCullDistanceSquared;
	InWriter << bAlwaysRelevant;
	InWriter << bOnlyRelevancyToOwner;
	EnsureAlwaysMsgf(bAlwaysRelevant || NetCullDistanceSquared > 0, TEXT("%s NetCullDistanceSquared %f <= 0"), ANSI_TO_TCHAR(__FUNCTION__), NetCullDistanceSquared);
	//InWriter << ObjLocation;
	//InWriter << ObjRotation;
}

void FTsRepNetGUIDPairData::Read(FTsRepReader& InReader)
{
	InReader << OwnerPlayerUniqueId;
	InReader << DSPort;
	InReader << OuterNetGUID;
	InReader << NetGUID;
	InReader << ObjName;
	InReader << NetCullDistanceSquared;
	InReader << bAlwaysRelevant;
	InReader << bOnlyRelevancyToOwner;
	EnsureAlwaysMsgf(bAlwaysRelevant || NetCullDistanceSquared > 0, TEXT("%s NetCullDistanceSquared %f <= 0"), ANSI_TO_TCHAR(__FUNCTION__), NetCullDistanceSquared);
	//InReader << ObjLocation;
	//InReader << ObjRotation;
}

UClass* FTsRepNetGUIDPairData::GetClass() const
{
	FString ObjClassPath;
	if (ObjName.Contains(TEXT("/")))
	{
		FString AssetName;
		FString BasePath;
		ObjName.Split(TEXT("/"), &BasePath, &AssetName, ESearchCase::IgnoreCase, ESearchDir::FromEnd);
		ObjClassPath = ObjName + TEXT(".") + AssetName + TEXT("_C");
	}
	return StaticLoadClass(UObject::StaticClass(), nullptr, *ObjClassPath);
}
