// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once
#include "CoreMinimal.h"
#include "Misc/NetworkGuid.h"
#include "TsRepArchive.h"
#include "Enums/TsRepEnums.h"

struct REPMULTITHREADS_API FTriggerEnableData
{
	ETsRepFunType Type;
	bool bEnabled;
};

struct REPMULTITHREADS_API FClientSideObjData
{
	FClientSideObjData(const uint16 InFromDSPort, const uint16 InPacketID, const FNetworkGUID& InGUID,
		const void* InData, const SIZE_T InDataSize, const EServerRawDataType InRawDataType,
		const FString& InDebugInfo, uint64 InWireSessionId);
	~FClientSideObjData();
	bool IsReady() const;
	bool IsTimeOut() const;
	bool HasExceededMaxRetries() const;
	bool HasExceededMaxTime() const;
	void IncrementRetry();
	void Clear();
	uint16 PacketID;
	uint16 FromDSPort;
	FNetworkGUID ActorGUID;
	void* Data;
	SIZE_T DataSize;
	// Exact bunch subtype (ObjSpecify / ObjSpecify1B / 2B / *_Reliable). Carried through from the
	// bunch decode so the client bandwidth profiler can record the precise type at consumption time.
	EServerRawDataType RawDataType = EServerRawDataType::DataType_None;
	// Receive-epoch stamp captured before the packet leaves the rep thread. Dispatch rejects entries
	// whose session no longer matches, closing credential-install vs queued-buffer races.
	uint64 WireSessionId = 0;
	FString DebugInfo;
	float TimeSeconds;
	int32 RetryCount = 0;
	double FirstAttemptTime = 0.0;
};
struct REPMULTITHREADS_API FClientSideHelloData
{
	uint16 Port;
	uint64 RequestNonce;
	uint64 SocketGeneration;
	uint8 Watermark;
	FGuid Challenge;
};
struct REPMULTITHREADS_API FClientSideErrorData
{
	EServerRawDataType RawDataType;
	int32 PropertyIndex;
	FNetworkGUID NetGUID;
};
struct REPMULTITHREADS_API FClientSideRawData
{
	FClientSideRawData(const void* InData, const SIZE_T InDataSize,
		const EServerRawDataType InRawDataType, uint16 InPacketID, uint64 InWireSessionId);
	~FClientSideRawData();
	void Clear();
	EServerRawDataType RawDataType;
	uint16 PacketID;
	void* Data;
	uint32 DataSize;
	uint64 WireSessionId = 0;
	// Live reliable RPC identity was checked by the receive transaction. Such calls
	// must not use the legacy equal-payload/time heuristic at game-thread dispatch.
	bool bReliableTransportDuplicateChecked = false;
};

struct REPMULTITHREADS_API FClientSideReplayInfo
{
	void Clear();
	FString ReplayFileName;
	double StartTime = 0.0f;
	FTsRepReader* ReaderAr = nullptr;
	uint16 FrameCount;
	float CurrentFrameTime = 0.0f;
	void Init(const FString& InDemoFileName);
	bool IsValid() const { return ReaderAr && ReaderAr->GetSizeLeft() > 0; }
	bool IsReplayEnd() const { return ReaderAr && ReaderAr->GetSizeLeft() == 0; }
	TArray<TPair<void*, SIZE_T>> Read(bool bIgnoreFrameCount = false) const;
};
