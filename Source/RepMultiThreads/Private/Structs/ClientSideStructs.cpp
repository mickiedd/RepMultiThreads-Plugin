// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "Structs/ClientSideStructs.h"
#include "HAL/PlatformFile.h"
#include "Misc/FileHelper.h"
#include "HAL/PlatformFileManager.h"
#include "Misc/Paths.h"
#include "Structs/ServerSideStructs.h"
#include "HAL/PlatformTime.h"

DECLARE_MEMORY_STAT( TEXT( "TsRepThread Memory4" ), STAT_TsRepThread_Memory4, STATGROUP_TsRepThread );

float GClientDataValidMin = 0.0f;
FAutoConsoleVariableRef CVarClientDataValidMin(
	TEXT("tsrep.ClientDataValidMin"),
	GClientDataValidMin,
	TEXT("Will allow to exec Obj data after this value of seconds.")
	);

float GClientDataRetryMax = 5.0f;
FAutoConsoleVariableRef CVarClientDataRetryMax(
	TEXT("tsrep.ClientDataRetryMax"),
	GClientDataRetryMax,
	TEXT("Will give up this data when delta time seconds exceed this value.")
	);

float GReplayTsRepTimeDelay = 0.010f; // 10ms
FAutoConsoleVariableRef CVarReplayTsRepTimeDelay(
	TEXT("tsrep.ReplayTsRepTimeDelay"),
	GReplayTsRepTimeDelay,
	TEXT("Will delay this value to Play TsRepReplay file data buffer.")
	);

void FClientSideReplayInfo::Clear()
{
	if (ReaderAr)
	{
		delete ReaderAr;
	}
	ReaderAr = nullptr;
	CurrentFrameTime = 0.0f;
}void FClientSideReplayInfo::Init(const FString& InDemoFileName)
{
	ReplayFileName = InDemoFileName;
	StartTime = FPlatformTime::Seconds();
	CurrentFrameTime = 0.0f;
	if (IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
		!PlatformFile.FileExists(*ReplayFileName))
	{
		return;
	}
	TArray<uint8> OutData;
	if (!FFileHelper::LoadFileToArray(OutData, *ReplayFileName))
	{
		return;
	}
	if (ReaderAr)
	{
		delete ReaderAr;
	}
	ReaderAr = new FTsRepReader(OutData.GetData(), OutData.Num());
	*ReaderAr << FrameCount;
}

TArray<TPair<void*, SIZE_T>> FClientSideReplayInfo::Read(bool bIgnoreFrameCount) const
{
	TArray<TPair<void*, SIZE_T>> OutList;
	if (ReaderAr->GetSizeLeft() > 0)
	{
		// Read one frame.
		uint64 CurrentFrame;
		*ReaderAr << CurrentFrame;
		uint16 FramesCount;
		*ReaderAr << FramesCount;
		float TimeSecondsDelta;
		*ReaderAr << TimeSecondsDelta;
		if (!bIgnoreFrameCount &&
			TimeSecondsDelta > 0 &&
			CurrentFrameTime < TimeSecondsDelta + GReplayTsRepTimeDelay)
		{
			// Not ready to Read this data
			// Rollback & return empty List
			constexpr int32 JumpCount = sizeof(float) + sizeof(uint16) + sizeof(uint64);
			ReaderAr->Jump(-1 * JumpCount);
			return OutList;
		}
		while (FramesCount -- > 0)
		{
			SIZE_T OutDataSize;
			*ReaderAr << OutDataSize;
			OutList.Add(TPair<void*, SIZE_T>(ReaderAr->FetchData(OutDataSize), OutDataSize));
		}
	}
	return OutList;
}

FClientSideObjData::FClientSideObjData(const uint16 InFromDSPort, const uint16 InPacketID, const FNetworkGUID& InGUID, const void* InData, const SIZE_T InDataSize,
	const EServerRawDataType InRawDataType, const FString& InDebugInfo, const uint64 InWireSessionId)
{
	check(InData)
	Data = FMemory::Malloc(InDataSize);
	INC_MEMORY_STAT_BY(STAT_TsRepThread_Memory4, FMemory::GetAllocSize(Data))
	FMemory::Memcpy(Data, InData, InDataSize);
	FromDSPort = InFromDSPort;
	PacketID = InPacketID;
	ActorGUID = InGUID;
	DataSize = InDataSize;
	RawDataType = InRawDataType;
	WireSessionId = InWireSessionId;
	DebugInfo = InDebugInfo;
	TimeSeconds = FPlatformTime::Seconds();
	RetryCount = 0;
	FirstAttemptTime = FPlatformTime::Seconds();
}

void FClientSideObjData::Clear()
{
	if (Data)
	{
		DEC_MEMORY_STAT_BY(STAT_TsRepThread_Memory4, FMemory::GetAllocSize(Data))
		FMemory::Free(Data);
	}
	Data = nullptr;
}

FClientSideObjData::~FClientSideObjData()
{
	Clear();
}

bool FClientSideObjData::IsReady() const
{
	return FPlatformTime::Seconds() - TimeSeconds > GClientDataValidMin;
}

bool FClientSideObjData::IsTimeOut() const
{
	return FPlatformTime::Seconds() - TimeSeconds > GClientDataRetryMax;
}

bool FClientSideObjData::HasExceededMaxRetries() const
{
	extern int32 GMaxClientObjDataRetryAttempts;
	return RetryCount >= GMaxClientObjDataRetryAttempts;
}

bool FClientSideObjData::HasExceededMaxTime() const
{
	extern float GMaxClientObjDataRetryTimeSeconds;
	return (FPlatformTime::Seconds() - FirstAttemptTime) > GMaxClientObjDataRetryTimeSeconds;
}

void FClientSideObjData::IncrementRetry()
{
	RetryCount++;
}

FClientSideRawData::FClientSideRawData(const void* InData, const SIZE_T InDataSize,
	const EServerRawDataType InRawDataType, const uint16 InPacketID, const uint64 InWireSessionId)
{
	Data = FMemory::Malloc(InDataSize);
	INC_MEMORY_STAT_BY(STAT_TsRepThread_Memory4, FMemory::GetAllocSize(Data))
	FMemory::Memcpy(Data, InData, InDataSize);
	DataSize = InDataSize;
	RawDataType = InRawDataType;
	PacketID = InPacketID;
	WireSessionId = InWireSessionId;
}

FClientSideRawData::~FClientSideRawData()
{
	Clear();
}

void FClientSideRawData::Clear()
{
	if (Data)
	{
		DEC_MEMORY_STAT_BY(STAT_TsRepThread_Memory4, FMemory::GetAllocSize(Data))
		FMemory::Free(Data);
	}
	Data = nullptr;
}
