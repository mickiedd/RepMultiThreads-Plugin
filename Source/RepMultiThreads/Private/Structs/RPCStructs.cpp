// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "Structs/RPCStructs.h"
#include "Structs/ServerSideStructs.h"

FTsRPCData::FTsRPCData(const uint64 InUniqueId, const uint16 InMsgId, const void* InData,
                       const SIZE_T InDataSize, const ETsRPCReliability InReliability, const TArray<FTsRepNetGUIDPairData>& InNetGUIDs TSREP_DEBUG_STR_PARAM_TAIL)
{
	UniqueId = InUniqueId;
	MsgId = InMsgId;
	check(Data == nullptr)
	Data = static_cast<uint8*>(FMemory::Malloc(InDataSize));
	INC_MEMORY_STAT_BY(STAT_TsRepThread_Memory, FMemory::GetAllocSize(Data))
	FMemory::Memzero(Data, InDataSize);
	FMemory::Memcpy(Data, InData, InDataSize);
	DataSize = InDataSize;
	Reliability = InReliability;
	NetGUIDs.Append(InNetGUIDs);
#if !UE_BUILD_SHIPPING
	DebugStr = InDebugStr;
#endif
}

FTsRPCData::~FTsRPCData()
{
	DEC_MEMORY_STAT_BY(STAT_TsRepThread_Memory, FMemory::GetAllocSize(Data))
	FMemory::Free(Data);
}

FTsRPCData2::FTsRPCData2(const uint64 InPlayerUniqueId, const uint64 InObjectUniqueId, const uint16 InMsgId,
	const void* InData, const SIZE_T InDataSize, const ETsRPCReliability InReliability, const TArray<FTsRepNetGUIDPairData>& InNetGUIDs TSREP_DEBUG_STR_PARAM_TAIL)
		: FTsRPCData(InObjectUniqueId, InMsgId, InData, InDataSize, InReliability, InNetGUIDs TSREP_DEBUG_STR_TAIL(InDebugStr))
{
	PlayerUniqueId = InPlayerUniqueId;
}
