// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Misc/NetworkGuid.h"
#include "Enums/TsRepEnums.h"
#include "TsRepDebugStr.h"

struct FTsRepNetGUIDPairData;

struct REPMULTITHREADS_API FTsRepRPCData
{
	// InDebugStr (non-Shipping only, see TSREP_DEBUG_STR_PARAM) is stored purely for the
	// D_BandwidthData profile record and the per-player push traces. Pass it via
	// TSREP_DEBUG_STR(...) so Shipping never constructs the string.
	void Init(const void* InData, SIZE_T InDataSize, uint16 InMsgId, ETsRPCReliability InReliability, bool bInSkipOwner, TSREP_DEBUG_STR_PARAM double InTimeSeconds, EServerRawDataType InRawDataType);
	~FTsRepRPCData();
	bool IsTimeOut() const;
	bool IsTryCountExceed() const;
	void TryCountIncrease();
	float TimeElapsed() const;
	uint16 MsgId;
	ETsRPCReliability Reliability = ETsRPCReliability::Unreliable;
	bool bSkipOwner = false;
#if !UE_BUILD_SHIPPING
	// Non-Shipping only. This project sets bUseLoggingInShipping = true, so several UE_LOGs that
	// print this string (the distance-violation and per-player push traces in TsRepThread_Server.cpp)
	// do survive into Shipping - they read it through TSREP_DEBUG_STR_ARG, which substitutes a
	// placeholder rather than touching the field. Any new reader must do the same.
	FString DebugStr;
#endif
	void* Data = nullptr;
	SIZE_T DataSize = 0;
	EServerRawDataType RawDataType = EServerRawDataType::DataType_None;
	void Clear();
private:
	int32 TryCount = 0;
	double TimeSecondsInit = 0.0f;
	double TimeSecondsPendingAcked = 0.0f;
};
struct REPMULTITHREADS_API FTsRepRPCArchive
{
	FTsRepRPCArchive();
	void ClearData();
	~FTsRepRPCArchive();
	bool IsValid() const;
	// True when this archive owns anything that still has to be emitted: either an RPC payload or
	// a prerequisite NetGUID mapping. Keep this separate from GetDataListCount(), whose historical
	// contract is payload records only.
	bool HasPendingOutboundWork() const;
	bool CheckTimeOverdue(uint64 InPlayerUniqueId, uint16 InMsgId, float InLODLevelFactor) const;
	void SavePushTimestamp(uint64 InPlayerUniqueId, uint16 InMsgId);
	// The debug string on every Push* below is development-only tooling data (see FTsRepRPCData::Init).
	// It is the LAST parameter, so these use the _TAIL flavour: the macro supplies the leading comma
	// and the call site must not write one of its own.
	void Push(EServerRawDataType InType, uint16 InMsgId, void* InData, const int32 InDataSize, const ETsRPCReliability InReliability, const bool bInSkipOwner TSREP_DEBUG_STR_PARAM_TAIL);
	void PushRPCData(const void* Data, const SIZE_T DataSize, uint16 InMsgId, ETsRPCReliability InReliability, const bool bInSkipOwner, EServerRawDataType InRawDataType TSREP_DEBUG_STR_PARAM_TAIL);
	void PushRPCData(const FTsRepRPCData& OtherTsRepRPCData);

	void Push(EServerRawDataType InType, FNetworkGUID InGUID, uint16 InMsgId, void* InData, const int32 InDataSize, const ETsRPCReliability InReliability, const bool bInSkipOwner TSREP_DEBUG_STR_PARAM_TAIL);
	void PushGUID(FTsRepNetGUIDPairData& InGUID);

	SIZE_T GetDataListCount() const
	{
		return DataListMap.Num() + DataListMap_Reliable.Num();
	}
	SIZE_T GetNetGUIDDataListCount() const
	{
		return NetGUIDDataList.Num();
	}
	TArray<FTsRepNetGUIDPairData>& GetNetGUIDDataList()
	{
		return NetGUIDDataList;
	}
	const TArray<FTsRepNetGUIDPairData>& GetNetGUIDDataList() const
	{
		return NetGUIDDataList;
	}

	static TArray<uint8> GenerateRPCDataBuffer(EServerRawDataType InType, FNetworkGUID InGUID, uint16 InMsgId, void* InData, int32 InDataSize);

	static bool SerializeFromRawData(const void* InData, uint32 InDataSize, EServerRawDataType InKnownType, uint16& OutMsgId, TArray<uint8>& OutBuffer, FNetworkGUID& OutObjGUID);

	static bool LocalObjectExec(uint16 InMsgId, TArray<uint8>& InBuffer, UObject* const Obj, const UClass* const ObjectClass);

	static FString ObjNetFunctionToString(const UObject* InObj);

	// Lists a class's net RPC functions formatted for debug dumps. Functions are sorted by
	// name and deduplicated, matching the wire MsgId order used by GetFunctionByMsgId.
	// Safe to call from a rep worker thread: it iterates reflection data without touching
	// the game-thread-only function cache.
	static FString ObjNetFunctionListToString(const UClass* InClass);

	// Resolves through FTsRepUtils's canonical wire layout and returns the actor/component execution
	// object in OutObj.
	static UFunction* GetFunctionByMsgId(UObject* InObj, UObject*& OutObj, uint16 MsgId);

	// Replay/debug lookup through the class CDO. Runtime-only components are not represented.
	static UFunction* GetFunctionByMsgId(const UClass* InClass, uint16 MsgId);

	// Deserializes and locally executes an RPC. When bEnableDebug is true, a human-readable
	// summary of the RPC (type, MsgId, target GUID/name, resolved function, payload bytes) is
	// written back into OutDebugInfo so callers (e.g. client bandwidth profiling) can record it.
	// The final flag is reserved for live reliable calls already deduplicated by their
	// authenticated wire session and transport ID. Replay/unreliable callers leave it false.
	static bool SerializeToObject(const void* InData, uint32 InDataSize, EServerRawDataType InKnownType, FNetworkGUID& OutObjGUID, FString& OutDebugInfo, bool bEnableDebug = false, bool bReliableTransportDuplicateChecked = false, bool* OutExecuted = nullptr);

	// Optional diagnostic names for wire message IDs. Registration and lookup are thread-safe.
	static void RegisterMsgIdName(uint16 InMsgId, const FString& InName);

	// Returns the registered name for InMsgId, or an empty string if none was registered.
	static FString GetMsgIdName(uint16 InMsgId);

	// Backward-compatible overload: discards the debug summary.
	static bool SerializeToObject(const void* InData, uint32 InDataSize, EServerRawDataType InKnownType, FNetworkGUID& OutObjGUID);

	// Must be called when a play session ends (PIE stop or dedicated server shutdown) to
	// prevent stale UClass pointers from surviving into the next session.
	static void ClearFunctionListCache();

	TArray<FTsRepRPCData> DataListMap;
	TArray<FTsRepRPCData> DataListMap_Reliable;

	TMap<uint16, TMap<uint64, double>> PushDataTimeMap;
private:
	friend class FTsRepClientRPCReceiveDedupTest;
	static bool ShouldDispatchRPC(EServerRawDataType Type, bool bReliableTransportDuplicateChecked,
		uint64 CacheKey, const TArray<uint8>& Buffer, uint16 MsgId, uint32 ObjID = 0);
	TArray<FTsRepNetGUIDPairData> NetGUIDDataList;
};
