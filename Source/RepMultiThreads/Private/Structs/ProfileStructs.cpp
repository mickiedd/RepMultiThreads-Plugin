// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "Structs/ProfileStructs.h"
#include "Engine/NetDriver.h"
#include "Engine/World.h"
#include "Misc/Paths.h"
#include "Misc/FileHelper.h"
#include "UObject/TextProperty.h"
#include "RepUtils.h"
#include "TsRep.h"

// Console variable for maximum output string length limit
static TAutoConsoleVariable<int32> CVarBandwidthProfileMaxOutputSize(
	TEXT("rep.BandwidthProfile.MaxOutputSize"),
	2000000000,
	TEXT("Maximum size in characters for bandwidth profile output string before truncation (default: 2000MB)"),
	ECVF_Default
);

// Console variable for large dataset warning threshold
static TAutoConsoleVariable<int32> CVarBandwidthProfileLargeDatasetThreshold(
	TEXT("rep.BandwidthProfile.LargeDatasetThreshold"),
	1000000,
	TEXT("Threshold for warning about very large bandwidth profile datasets that may cause performance issues (default: 1000000)"),
	ECVF_Default
);

// Console variable for maximum records to output in ToString
static TAutoConsoleVariable<int32> CVarBandwidthProfileMaxRecordsOutput(
	TEXT("rep.BandwidthProfile.MaxRecordsOutput"),
	2000000,
	TEXT("Maximum number of records to output in ToString to prevent crashes (default: 2000000)"),
	ECVF_Default
);

FString GNetProfileDestFolder;
FAutoConsoleVariableRef CVarNetProfileDestFolder(
	TEXT("tsrep.NetProfileDestFolder"),
	GNetProfileDestFolder,
	TEXT("Destination folder for network profiling data.")
);

// Since most of these structs are simple data containers without complex logic,
// we only need to provide implementations for any non-trivial functionality.
// Currently, there are no complex implementations required for the profile structs.

FString FTsRepNetProfileInfo::ToString()
{
	FString Result = FString::Printf(TEXT("[NetProfile] \t\t %f"), FPlatformTime::Seconds());

	// Get the structure's type info
	const UScriptStruct* ScriptStruct = StaticStruct();
	// Create a property handle to iterate through properties
	for (TFieldIterator<FProperty> PropIt(ScriptStruct); PropIt; ++PropIt)
	{
		FProperty* Property = *PropIt;
		if (!Property)
			continue;

		// Get property name
		const FString PropName = Property->GetName();
		FString PropValue;

		// Get property value based on its type
		if (const FStrProperty* StrProp = CastField<FStrProperty>(Property))
		{
			PropValue = *StrProp->ContainerPtrToValuePtr<FString>(this, 0);
		}
		else if (const FUInt64Property* UInt64Prop = CastField<FUInt64Property>(Property))
		{
			PropValue = FString::Printf(TEXT("%llu"), *UInt64Prop->ContainerPtrToValuePtr<uint64>(this, 0));
		}
		else if (const FInt64Property* Int64Prop = CastField<FInt64Property>(Property))
		{
			PropValue = FString::Printf(TEXT("%lld"), *Int64Prop->ContainerPtrToValuePtr<int64>(this, 0));
		}
		else if (const FIntProperty* IntProp = CastField<FIntProperty>(Property))
		{
			PropValue = FString::FromInt(*IntProp->ContainerPtrToValuePtr<int32>(this, 0));
		}
		else if (const FFloatProperty* FloatProp = CastField<FFloatProperty>(Property))
		{
			PropValue = FString::SanitizeFloat(*FloatProp->ContainerPtrToValuePtr<float>(this, 0));
		}
		else if (const FBoolProperty* BoolProp = CastField<FBoolProperty>(Property))
		{
			PropValue = *BoolProp->ContainerPtrToValuePtr<bool>(this, 0) ? TEXT("true") : TEXT("false");
		}
		else if (const FNameProperty* NameProp = CastField<FNameProperty>(Property))
		{
			PropValue = NameProp->ContainerPtrToValuePtr<FName>(this, 0)->ToString();
		}
		else if (const FTextProperty* TextProp = CastField<FTextProperty>(Property))
		{
			PropValue = TextProp->ContainerPtrToValuePtr<FText>(this, 0)->ToString();
		}
		// Add more property types as needed

		// Add property name and value to result
		if (!Result.IsEmpty())
		{
			Result += TEXT("\n");
		}
		Result += FString::Printf(TEXT("%s: \t\t %s"), *PropName, *PropValue);
	}

	return Result;
}

void FTsRepNetProfileInfo::SaveToFile()
{
	const FDateTime Now = FDateTime::Now();
	const FString DateTimeString = Now.ToString(TEXT("%Y%m%d_%H%M%s"));
	const FString Filename = FPaths::ProjectSavedDir() / TEXT("Profiling") / TEXT("Rep") / FString::Printf(TEXT("netprofile_%d_%s.log"), FTsRep::Cache().DSPort, *DateTimeString);
	FFileHelper::SaveStringToFile(*ToString(), *Filename);
}


FString FBandwidthProfileSingleData::ToString()
{
	FString Result;
	Result += FString::Printf(TEXT("\nTime: \t\t %f"), TimeSeconds);
	Result += FString::Printf(TEXT("\nFPS: \t\t %f"), FPS);
	if (CPUUsage > 0.f && CPUUsage < 100.0f)
	{
		Result += FString::Printf(TEXT("\nCPUUsage: \t\t %f%%"), CPUUsage);
	}
	Result += FString::Printf(TEXT("\nMemoryUsage: \t\t %f MB"), MemoryUsage);
	Result += FString::Printf(TEXT("\nRawDataType: \t\t %s"), *UEnum::GetValueAsString(RawDataType));
	Result += FString::Printf(TEXT("\nDataSize: \t\t %llu"), (uint64)DataSize);
	if (ParentObjName.IsEmpty())
	{
		if (!ObjName.IsEmpty())
		{
			Result += FString::Printf(TEXT("\nObjName: \t\t %s"), *ObjName);
		}
	}
	else
	{
		Result += FString::Printf(TEXT("\nObjName: \t\t %s - %s"), *ParentObjName, *ObjName);
	}
	if (bHasObjLocation)
	{
		Result += FString::Printf(TEXT("\nObjLocation: \t\t %s"), *ObjLocation.ToString());
	}
	Result += FString::Printf(TEXT("\nToPlayerUniqueId: \t\t %llu"), ToPlayerUniqueId);
	Result += FString::Printf(TEXT("\nFromPlayerUniqueId: \t\t %llu"), FromPlayerUniqueId);
	if (bHasPlayerLocation)
	{
		Result += FString::Printf(TEXT("\nPlayerLocation: \t\t %s"), *ToPlayerLocation.ToString());
	}
	if (bHasObjLocation && bHasPlayerLocation)
	{
		Result += FString::Printf(TEXT("\nDistance: \t\t %f"), Distance);
	}
	if (!DebugStr.IsEmpty())
	{
		Result += FString::Printf(TEXT("\nDebugStr: \t\t %s"), *DebugStr);
	}
	return Result;
}

void FBandwidthProfileData::Add(EServerRawDataType InRawDataType, SIZE_T InDataSize, const uint32& InObjUniqueId, const FString& InObjName, uint64 InToPlayerUniqueId, const FString& InDebugStr)
{
	FBandwidthProfileSingleData NewData;
	NewData.RawDataType = InRawDataType;
	NewData.DataSize = InDataSize;
	NewData.TimeSeconds = FPlatformTime::Seconds();
	if (auto World = Cast<UNetDriver>(FTsRep::Cache().NetDriver)->GetWorld())
	{
		NewData.FPS = 1.0f / World->GetDeltaSeconds();
	}
	NewData.CPUUsage = FTsRepPlatformUtils::GetCurrentProcessCPUUsage();
	NewData.MemoryUsage = FTsRepPlatformUtils::GetCurrentProcessMemoryUsageMB();
	NewData.ObjName = FTsRepUtils::GetShortObjName(InObjName);
	if (FObjGUIDCacheData::Get().Contains(InObjUniqueId))
	{
		check(InRawDataType != EServerRawDataType::DataType_PlayerSpecify && InRawDataType != EServerRawDataType::DataType_PlayerSpecify_Reliable)
		check(InRawDataType != EServerRawDataType::DataType_Global)
		auto& PairData = FObjGUIDCacheData::Get()[InObjUniqueId];
		const FString PendingObjName = FTsRepUtils::GetShortObjName(FObjGUIDCacheData::Get().GetObjName(InObjUniqueId));
		if (!NewData.ObjName.Equals(PendingObjName))
		{
			NewData.ObjName = (FString::Printf(TEXT("%s%s"),
				*PendingObjName,
				NewData.ObjName.IsEmpty() ? TEXT("") : TEXT(" + "))).Append(NewData.ObjName);
		}
		else
		{
			NewData.ObjName = *PendingObjName;
		}
		NewData.ObjName = FString::Printf(TEXT("%s(%llu)"), *NewData.ObjName, FObjGUIDCacheData::Get()[InObjUniqueId].NetGUID.ObjectId);
		// Zero-initialized: Find only writes on a hit and FVector_NetQuantize does not self-initialize.
		// Safe as written (ObjLocation is only consumed under bHasObjLocation), but kept explicit so the
		// uninitialized pattern is not carried into a context where the guard is missing.
		FVector_NetQuantize ObjLocation(FVector::ZeroVector);
		NewData.bHasObjLocation = FTsRep::Cache().ObjLocationList.Find(InObjUniqueId, ObjLocation);
		if (auto ParentObjUniqueId = FObjGUIDCacheData::Get().GetParentObjUniqueId(InObjUniqueId))
		{
			NewData.ParentObjName = FString::Printf(TEXT("%s(%llu)"), *FTsRepUtils::GetShortObjName(FObjGUIDCacheData::Get().GetObjName(ParentObjUniqueId)), FObjGUIDCacheData::Get()[ParentObjUniqueId].NetGUID.ObjectId);
			if (!NewData.bHasObjLocation)
			{
				NewData.bHasObjLocation = FTsRep::Cache().ObjLocationList.Find(ParentObjUniqueId, ObjLocation);
			}
		}
		if (NewData.bHasObjLocation)
		{
			NewData.ObjLocation = ObjLocation;
		}
		NewData.Distance = FObjGUIDCacheData::Get().GetDistance(InObjUniqueId, InToPlayerUniqueId);
		NewData.FromPlayerUniqueId = PairData.OwnerPlayerUniqueId;
	}
	else if (InObjUniqueId == 0 && FServerRawDataTypeHelper_IsRPC(InRawDataType))
	{
		// It's PlayerSpecificRPC
		NewData.FromPlayerUniqueId = InToPlayerUniqueId;
	}
	NewData.ToPlayerUniqueId = InToPlayerUniqueId;
	NewData.bHasPlayerLocation = FTsRep::Cache().PlayerLocationList.Find(InToPlayerUniqueId, NewData.ToPlayerLocation);

	NewData.DebugStr = InDebugStr;

	// Ring-buffer eviction: if we're at capacity, remove the oldest batch of records
	// to make room, ensuring we always retain the most recent data.
	if (BandwidthProfileData.Num() >= MaxRecords)
	{
		// Evict 10% of the oldest records at once to amortize the removal cost.
		const int32 EvictCount = FMath::Max(1, MaxRecords / 10);
		BandwidthProfileData.RemoveAt(0, EvictCount, EAllowShrinking::No);
	}

	BandwidthProfileData.Add(NewData);
}

FString FBandwidthProfileData::ToString()
{
	FString Result = FString::Printf(TEXT("[BandwidthProfileData] \t\t %f"), FPlatformTime::Seconds());
	Result += FString::Printf(TEXT("\nTotal Records: \t\t %d"), BandwidthProfileData.Num());

	// Add safety check to prevent memory issues with very large datasets
	const int32 MaxRecordsToOutput = CVarBandwidthProfileMaxRecordsOutput.GetValueOnAnyThread(); // Limit output to prevent crashes
	const int32 RecordsToProcess = FMath::Min(BandwidthProfileData.Num(), MaxRecordsToOutput);

	if (BandwidthProfileData.Num() > MaxRecordsToOutput)
	{
		Result += FString::Printf(TEXT("\n[WARNING] Only showing first %d records out of %d total"), MaxRecordsToOutput, BandwidthProfileData.Num());
	}

	for (int32 i = 0; i < RecordsToProcess; ++i)
	{
		Result += FString::Printf(TEXT("\n--- Record %d ---"), i + 1);
		Result += BandwidthProfileData[i].ToString();

		// Additional safety check - if string is getting too large, break early
		if (Result.Len() > CVarBandwidthProfileMaxOutputSize.GetValueOnAnyThread()) // ~50MB limit
		{
			Result += FString::Printf(TEXT("\n[WARNING] Output truncated at record %d due to size limitations"), i + 1);
			break;
		}
	}

	return Result;
}

void FBandwidthProfileData::DrainRecentRecords(TArray<FBandwidthProfileSingleData>& OutRecords)
{
	OutRecords = MoveTemp(BandwidthProfileData);
	BandwidthProfileData.Reset();
}

void FBandwidthProfileData::SaveToFile()
{
	// Add safety check before processing
	if (BandwidthProfileData.Num() == 0)
	{
		UE_LOG(LogNet, Warning, TEXT("No bandwidth profile data to save."));
		return;
	}

	if (BandwidthProfileData.Num() > CVarBandwidthProfileLargeDatasetThreshold.GetValueOnAnyThread()) // Warn about very large datasets
	{
		UE_LOG(LogNet, Warning, TEXT("Very large bandwidth profile dataset detected (%d records). This may cause performance issues."), BandwidthProfileData.Num());
	}

	const FString Filename = TEXT("BandwidthProfile");

	// Get string representation with safety checks
	FString OutputString = ToString();

	// Additional check before saving
	if (OutputString.Len() > 0)
	{
		FString SavedTo = FTsRepUtils::SaveToFile(Filename, OutputString, GNetProfileDestFolder);
		if (!SavedTo.IsEmpty())
		{
			UE_LOG(LogNet, Log, TEXT("Successfully saved bandwidth profile data to: %s with %d records."), *SavedTo, BandwidthProfileData.Num());
		}
		else
		{
			UE_LOG(LogNet, Error, TEXT("Failed to save bandwidth profile data to: %s"), *Filename);
		}
	}
	else
	{
		UE_LOG(LogNet, Warning, TEXT("No data to save for bandwidth profile."));
	}

	// Clear
	BandwidthProfileData.Empty();
}

FString FPlayerMissingPacketStats::ToString(uint64 InPlayerUniqueId) const
{
	FString Ip;
	uint16 Port;
	FTsRepUtils::GetIPAndPortFromUniqueNumber(InPlayerUniqueId, Ip, Port);
	return FString::Printf(
		TEXT("[MissingPacketStats] Player[%llu, %s, %u] TotalSent:%llu MissingEvents:%llu ResentPackets:%llu Resets:%llu ResendRatio:%.4f%%"),
		InPlayerUniqueId,
		*Ip,
		Port,
		TotalPacketsSent,
		MissingEventCount,
		ResentPacketCount,
		ConnectionResetCount,
		GetResendRatio() * 100.0f
	);
}

// ---- Client-side (receiver) bandwidth profiling --------------------------------------------------

FString FClientBandwidthRecord::ToString() const
{
	FString Result;
	Result += FString::Printf(TEXT("\nType: \t\t %d"), static_cast<int32>(RawDataType));
	Result += FString::Printf(TEXT("\nSize: \t\t %u"), DataSize);
	Result += FString::Printf(TEXT("\nTime: \t\t %f"), TimeSeconds);
	Result += FString::Printf(TEXT("\nFPS: \t\t %.1f"), FPS);
	Result += FString::Printf(TEXT("\nCPU: \t\t %.2f"), CPUUsage);
	Result += FString::Printf(TEXT("\nMem: \t\t %.1f"), MemoryUsage);
	Result += FString::Printf(TEXT("\nDSPort: \t %u"), FromDSPort);
	Result += FString::Printf(TEXT("\nNetGUID: \t %llu"), NetGUID);
	Result += FString::Printf(TEXT("\nPacketID: \t %u"), BunchPacketID);
	{
		const TCHAR* OwnerStr =
			(OwnerType == 1) ? TEXT("Self") :
			(OwnerType == 2) ? TEXT("Other") :
			(OwnerType == 3) ? TEXT("Unknown") : TEXT("-");
		Result += FString::Printf(TEXT("\nOwner: \t\t %s"), OwnerStr);
	}
	if (!ObjName.IsEmpty())
	{
		Result += FString::Printf(TEXT("\nObjName: \t %s"), *ObjName);
	}
	if (!DebugStr.IsEmpty())
	{
		Result += FString::Printf(TEXT("\nDebugStr: \t %s"), *DebugStr);
	}
	return Result;
}

void FClientBandwidthProfileData::Add(EServerRawDataType InRawDataType, uint32 InDataSize, uint16 InFromDSPort, uint64 InNetGUID, uint16 InBunchPacketID, uint8 InOwnerType, const FString& InObjName, const FString& InDebugStr)
{
	FClientBandwidthRecord NewData;
	NewData.RawDataType = InRawDataType;
	NewData.DataSize = InDataSize;
	NewData.TimeSeconds = FPlatformTime::Seconds();
	// World delta drives FPS; guard against the no-NetDriver / no-World window during connect/teardown.
	if (FTsRep::Cache().NetDriver)
	{
		if (UNetDriver* Driver = Cast<UNetDriver>(FTsRep::Cache().NetDriver))
		{
			if (UWorld* World = Driver->GetWorld())
			{
				const float Delta = World->GetDeltaSeconds();
				if (Delta > 0.0f)
				{
					NewData.FPS = 1.0f / Delta;
				}
			}
		}
	}
	NewData.CPUUsage = FTsRepPlatformUtils::GetCurrentProcessCPUUsage();
	NewData.MemoryUsage = FTsRepPlatformUtils::GetCurrentProcessMemoryUsageMB();
	NewData.FromDSPort = InFromDSPort;
	NewData.NetGUID = InNetGUID;
	NewData.BunchPacketID = InBunchPacketID;
	NewData.OwnerType = InOwnerType;
	NewData.ObjName = FTsRepUtils::GetShortObjName(InObjName);
	if (InNetGUID != 0)
	{
		// Append the NetGUID id to disambiguate same-class instances, mirroring the server's
		// "Name(NetGUID)" convention in FBandwidthProfileData::Add.
		NewData.ObjName = FString::Printf(TEXT("%s(%llu)"), *NewData.ObjName, InNetGUID);
	}
	NewData.DebugStr = InDebugStr;

	// Ring-buffer eviction: drop the oldest 10% at once to amortize the removal cost, keeping
	// the most recent records. Same policy as FBandwidthProfileData::Add. Locked because Add is
	// now called from the game-thread obj-data dispatch lambda while DrainRecentRecords runs on
	// the rep thread.
	FScopeLock Lock(&Mutex);
	if (Records.Num() >= MaxRecords)
	{
		const int32 EvictCount = FMath::Max(1, MaxRecords / 10);
		Records.RemoveAt(0, EvictCount, EAllowShrinking::No);
	}

	Records.Add(MoveTemp(NewData));
}

void FClientBandwidthProfileData::DrainRecentRecords(TArray<FClientBandwidthRecord>& OutRecords)
{
	FScopeLock Lock(&Mutex);
	OutRecords = MoveTemp(Records);
	Records.Reset();
}
