// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "TsRepRPCArchive.h"
#include "Engine/GameViewportClient.h"
#include "Engine/Engine.h"
#include "Engine/NetConnection.h"
#include "Engine/GameInstance.h"

#include "EngineUtils.h"
#include "TsRep.h"
#include "TsRepNetGUID.h"
#include "TsRepProtocal.h"
#include "TsRepThread.h"
#include "Components/ActorComponent.h"
#include "Serialization/BitReader.h"

DECLARE_STATS_GROUP(TEXT("Stat TsRepRPC"), STATGROUP_TsRepRPC, STATCAT_Advanced);
// Memory.
DECLARE_MEMORY_STAT( TEXT( "TsRepRPC Memory" ), STAT_TsRepRPC_Memory, STATGROUP_TsRepRPC );

FString GDebugRPCNameToFind;
FAutoConsoleVariableRef CVarDebugRPCNameToFind(
	TEXT("tsrep.DebugRPCNameToFind"),
	GDebugRPCNameToFind,
	TEXT("Using this Debug name to match the running RPC.")
);

float GRPCAckedTimeoutSeconds = 3.0f;
FAutoConsoleVariableRef CVarRPCAckedTimeoutSeconds(
	TEXT("tsrep.RPCAckedTimeoutSeconds"),
	GRPCAckedTimeoutSeconds,
	TEXT("Will send this Cached RPC data again, if pending Acked RPC timeout by this value.")
	);

float GRPCPushTimeOverdueSeconds = 0.01f;
FAutoConsoleVariableRef CVarRPCPushTimeOverdueSeconds(
	TEXT("tsrep.RPCPushTimeOverdueSeconds"),
	GRPCPushTimeOverdueSeconds,
	TEXT("Will push RPC data to the thread if time overdue by this value, default 0.01 seconds.")
);

int32 GRPCAckedTryCountMax = 3;
FAutoConsoleVariableRef CVarRPCAckedTryCountMax(
	TEXT("tsrep.RPCAckedTryCountMax"),
	GRPCAckedTryCountMax,
	TEXT("Will give up resend RPC for this RPC while try count exceeds this value.")
	);

int32 GIsReliableTsRepLogEnabled = 0;
FAutoConsoleVariableRef CVarIsReliableTsRepLogEnabled(
	TEXT("tsrep.IsReliableTsRepLogEnabled"),
	GIsReliableTsRepLogEnabled,
	TEXT("Enable logging output for reliable TsRep invocations. Set to 0 to disable."),
	ECVF_Default
);

float GRPCDuplicateDetectionWindowSeconds = 1.0f;
FAutoConsoleVariableRef CVarRPCDuplicateDetectionWindowSeconds(
	TEXT("tsrep.RPCDuplicateDetectionWindowSeconds"),
	GRPCDuplicateDetectionWindowSeconds,
	TEXT("Time window in seconds to detect and reject duplicate RPC messages. Set to 0 to disable duplicate detection.")
);

int32 GRPCDuplicateCacheMaxSize = 1000;
FAutoConsoleVariableRef CVarRPCDuplicateCacheMaxSize(
	TEXT("tsrep.RPCDuplicateCacheMaxSize"),
	GRPCDuplicateCacheMaxSize,
	TEXT("Maximum number of recent RPC messages to cache for duplicate detection.")
);

namespace
{
	// Rate-limited diagnostics for the paths that reject a client RPC *silently*. The client
	// escalates an unacknowledged reliable RPC into a whole-connection close
	// (FailClientSecondaryStartup / TsRep.ReliableRPCFailure), so a rejection that leaves no trace
	// in either log costs hours: the client only reports "terminal reliable RPC failure for ID[n]"
	// and the server says nothing at all. One line per (reason, MsgId, class) per window is enough
	// to identify the offending RPC without flooding on every retransmission.
	constexpr double GTsRepRPCDiagWindowSeconds = 60.0;
	constexpr int32 GTsRepRPCDiagMaxKeys = 256;

	struct FTsRepRPCDiagEntry
	{
		double LastLogSeconds = 0.0;
		int32 Suppressed = 0;
	};

	bool ShouldLogTsRepRPCDiag(const FString& InKey, int32& OutSuppressed)
	{
		static FCriticalSection DiagMutex;
		static TMap<FString, FTsRepRPCDiagEntry> DiagEntries;

		const double NowSeconds = FPlatformTime::Seconds();
		FScopeLock Lock(&DiagMutex);

		if (FTsRepRPCDiagEntry* Existing = DiagEntries.Find(InKey))
		{
			if (NowSeconds - Existing->LastLogSeconds < GTsRepRPCDiagWindowSeconds)
			{
				++Existing->Suppressed;
				return false;
			}
			OutSuppressed = Existing->Suppressed;
			Existing->LastLogSeconds = NowSeconds;
			Existing->Suppressed = 0;
			return true;
		}

		// Bounded so an unexpected MsgId flood cannot grow this without limit.
		if (DiagEntries.Num() >= GTsRepRPCDiagMaxKeys)
		{
			DiagEntries.Empty();
		}
		DiagEntries.Add(InKey, FTsRepRPCDiagEntry{ NowSeconds, 0 });
		return true;
	}
}

// When enabled, the RPC deserializer (reader/client side) logs per-property byte accounting:
// property name, type, bytes consumed, and remaining buffer size. Pair with the writer-side
// trace (tsrep.RPCSerializeTraceEnabled) to diff write vs read byte counts and locate the
// exact property where the two streams diverge. Filter shared with the writer via
// tsrep.RPCTraceFunctionFilter (declared in TsRep.cpp).
int32 GRPCDeserializeTraceEnabled = 0;
FAutoConsoleVariableRef CVarRPCDeserializeTraceEnabled(
	TEXT("tsrep.RPCDeserializeTraceEnabled"),
	GRPCDeserializeTraceEnabled,
	TEXT("If non-zero, log per-property byte accounting while DESERIALIZING (reading) RPC params. 0=off, 1=on.")
);
// Shared function-name substring filter, defined alongside the writer trace in TsRep.cpp.
extern FString GRPCTraceFunctionFilter;

struct FRPCMessageCacheEntry
{
	uint32 BufferHash;
	double Timestamp;

	FRPCMessageCacheEntry() : BufferHash(0), Timestamp(0.0) {}
	FRPCMessageCacheEntry(uint32 InHash, double InTime) : BufferHash(InHash), Timestamp(InTime) {}
};

// Key = (ObjectID << 32) | MsgId  — upper 32 bits = ObjID, lower 16 bits = MsgId
static TMap<uint64, FRPCMessageCacheEntry> GRPCMessageCache;
static double GRPCLastCleanupTime = 0.0;

// MsgId -> name registry (see the header comment on RegisterMsgIdName for why this exists).
// Registration happens at startup (game thread); lookups happen from
// SerializeToObject, which can run on either the game thread (obj-bound RPC) or be called with
// bEnableDebug from the client rep thread's bandwidth-profile path. Guarded accordingly.
static TMap<uint16, FString> GRPCMsgIdNameMap;
static FCriticalSection GRPCMsgIdNameMapMutex;

namespace
{
	constexpr SIZE_T MaxRPCDecodedArrayBytes = 64 * 1024;

	// Read-only network archive over a fixed slice of an untrusted RPC payload. FString/FName,
	// enum, and native struct property serializers require an FArchive and may read at bit
	// granularity; this adapter records the exact number of bits consumed and turns every null,
	// malformed, or out-of-range read into an archive error instead of reading past the datagram.
	// The bound is the supplied slice only--it is a memory-safety boundary, not per-property framing.
	class FBoundedRPCBitReader final : public FArchive
	{
	public:
		FBoundedRPCBitReader(const uint8* InData, const SIZE_T InNumBytes)
			: Data(InData)
		{
			SetIsLoading(true);
			SetIsSaving(false);
			SetIsPersistent(true);
			ArIsNetArchive = true;
			ArMaxSerializeSize = static_cast<int64>(InNumBytes);
			if ((Data == nullptr && InNumBytes != 0) ||
				InNumBytes > static_cast<SIZE_T>(MAX_int32) / 8)
			{
				SetError();
				return;
			}
			NumBits = static_cast<int64>(InNumBytes) * 8;
		}

		virtual void Serialize(void* OutData, const int64 LengthBytes) override
		{
			if (LengthBytes < 0 || LengthBytes > MAX_int64 / 8)
			{
				SetError();
				return;
			}
			SerializeBits(OutData, LengthBytes * 8);
		}

		virtual void SerializeBits(void* OutData, const int64 LengthBits) override
		{
			if (IsError() || (OutData == nullptr && LengthBits != 0) || LengthBits < 0 ||
				LengthBits > NumBits - PosBits)
			{
				SetError();
				return;
			}

			if (LengthBits > 0)
			{
				FMemory::Memzero(OutData, static_cast<SIZE_T>((LengthBits + 7) / 8));
				appBitsCpy(static_cast<uint8*>(OutData), 0, const_cast<uint8*>(Data),
					static_cast<int32>(PosBits), static_cast<int32>(LengthBits));
				PosBits += LengthBits;
			}
		}

		virtual void SerializeInt(uint32& OutValue, const uint32 ValueMax) override
		{
			OutValue = 0;
			if (IsError() || ValueMax <= 1)
			{
				return;
			}

			for (uint32 Mask = 1; (OutValue + Mask) < ValueMax && Mask != 0; Mask *= 2)
			{
				if (PosBits >= NumBits)
				{
					SetError();
					OutValue = 0;
					return;
				}
				if ((Data[PosBits >> 3] & (1U << (PosBits & 7))) != 0)
				{
					OutValue |= Mask;
				}
				++PosBits;
			}
		}

		virtual void SerializeIntPacked(uint32& OutValue) override
		{
			OutValue = 0;
			for (uint32 ByteIndex = 0, Shift = 0; ByteIndex < 5; ++ByteIndex, Shift += 7)
			{
				uint8 Byte = 0;
				SerializeBits(&Byte, 8);
				if (IsError())
				{
					OutValue = 0;
					return;
				}
				const uint8 Payload = Byte >> 1;
				if (ByteIndex == 4 && (Payload > 0x0f || (Byte & 1) != 0))
				{
					SetError();
					OutValue = 0;
					return;
				}
				OutValue |= static_cast<uint32>(Payload) << Shift;
				if ((Byte & 1) == 0)
				{
					return;
				}
			}
		}

		virtual void SerializeIntPacked64(uint64& OutValue) override
		{
			OutValue = 0;
			for (uint32 ByteIndex = 0, Shift = 0; ByteIndex < 10; ++ByteIndex, Shift += 7)
			{
				uint8 Byte = 0;
				SerializeBits(&Byte, 8);
				if (IsError())
				{
					OutValue = 0;
					return;
				}
				const uint8 Payload = Byte >> 1;
				if (ByteIndex == 9 && (Payload > 1 || (Byte & 1) != 0))
				{
					SetError();
					OutValue = 0;
					return;
				}
				OutValue |= static_cast<uint64>(Payload) << Shift;
				if ((Byte & 1) == 0)
				{
					return;
				}
			}
		}

		int64 GetPosBits() const
		{
			return PosBits;
		}

	private:
		const uint8* Data = nullptr;
		int64 NumBits = 0;
		int64 PosBits = 0;
	};

	bool GetSerializedStringSize(const uint8* Data, const SIZE_T SizeLeft, SIZE_T& OutSerializedBytes)
	{
		OutSerializedBytes = 0;
		if (Data == nullptr || SizeLeft < sizeof(int32))
		{
			return false;
		}

		int32 SerializedCharacterCount = 0;
		FMemory::Memcpy(&SerializedCharacterCount, Data, sizeof(SerializedCharacterCount));
		if (SerializedCharacterCount == MIN_int32)
		{
			return false;
		}

		const bool bUnicode = SerializedCharacterCount < 0;
		const uint64 CharacterCount = static_cast<uint64>(bUnicode ? -static_cast<int64>(SerializedCharacterCount) : SerializedCharacterCount);
		const uint64 CharacterWidth = bUnicode ? sizeof(UTF16CHAR) : sizeof(ANSICHAR);
		const uint64 RequiredBytes = sizeof(int32) + CharacterCount * CharacterWidth;
		if (RequiredBytes > SizeLeft)
		{
			return false;
		}

		OutSerializedBytes = static_cast<SIZE_T>(RequiredBytes);
		return true;
	}

	bool DeserializeNativeStruct(const FStructProperty* StructProperty, FArchive& Archive,
		UPackageMap* PackageMap, void* Destination)
	{
		if (!StructProperty || !StructProperty->Struct ||
			(StructProperty->Struct->StructFlags & STRUCT_NetSerializeNative) == 0)
		{
			return false;
		}

		UScriptStruct::ICppStructOps* StructOps = StructProperty->Struct->GetCppStructOps();
		if (!StructOps)
		{
			return false;
		}

		bool bSuccess = true;
		// NetSerialize's return value is bMapped, not serialization success. TsRep has
		// no deferred-unmapped path here, matching the old reader, so validate the
		// explicit success output and archive state without rejecting unmapped values.
		StructOps->NetSerialize(Archive, PackageMap, bSuccess, Destination);
		return bSuccess && !Archive.IsError();
	}

	void DestroyRPCParameterValues(const UFunction* Function, void* Data)
	{
		if (!Function || !Data)
		{
			return;
		}

		// Native-class properties are intentionally omitted from UStruct::DestructorLink.
		// RPC parameter blocks are standalone reflected storage, not native class instances,
		// so destroy their non-trivial values directly.
		for (const FProperty* Property = Function->PropertyLink; Property; Property = Property->PropertyLinkNext)
		{
			if (Property->HasAnyPropertyFlags(CPF_Parm) &&
				!Property->HasAnyPropertyFlags(CPF_IsPlainOldData | CPF_NoDestructor))
			{
				Property->DestroyValue_InContainer(Data);
			}
		}
	}

	struct FScopedRPCParameterBlock
	{
		explicit FScopedRPCParameterBlock(UFunction* InFunction)
			: Function(InFunction)
		{
			if (Function->PropertiesSize > 0)
			{
				Data = static_cast<uint8*>(FMemory::Malloc(Function->PropertiesSize, Function->GetMinAlignment()));
				Function->InitializeStruct(Data);
			}
		}

		~FScopedRPCParameterBlock()
		{
			if (Data != nullptr)
			{
				DestroyRPCParameterValues(Function, Data);
				FMemory::Free(Data);
			}
		}

		UFunction* Function = nullptr;
		uint8* Data = nullptr;
	};
}

void FTsRepRPCData::Init(const void* InData, const SIZE_T InDataSize, uint16 InMsgId, const ETsRPCReliability InReliability, bool bInSkipOwner, TSREP_DEBUG_STR_PARAM const double InTimeSeconds, const EServerRawDataType InRawDataType)
{
	EnsureMsgf(Data == nullptr, TEXT("TimeElapsed: %f %s"), TimeElapsed(), TSREP_DEBUG_STR_ARG(InDebugStr));
	Clear();
	Data = FMemory::Malloc(InDataSize);
	INC_MEMORY_STAT_BY(STAT_TsRepRPC_Memory, FMemory::GetAllocSize(Data))
	FMemory::Memcpy(Data, InData, InDataSize);
	DataSize = InDataSize;
	MsgId = InMsgId;
	Reliability = InReliability;
	bSkipOwner = bInSkipOwner;
#if !UE_BUILD_SHIPPING
	DebugStr = InDebugStr;
#endif
	TimeSecondsPendingAcked = InTimeSeconds;
	TimeSecondsInit = InTimeSeconds;
	TryCount = 0;
	RawDataType = InRawDataType;
}

FTsRepRPCData::~FTsRepRPCData()
{
	Clear();
}

bool FTsRepRPCData::IsTimeOut() const
{
	return FPlatformTime::Seconds() - TimeSecondsPendingAcked > FTsRep::Cache().GetTimeoutSecondsByLocalPing(GRPCAckedTimeoutSeconds);
}

bool FTsRepRPCData::IsTryCountExceed() const
{
	return TryCount > GRPCAckedTryCountMax;
}

void FTsRepRPCData::TryCountIncrease()
{
	++TryCount;
	// Reset Time Seconds.
	TimeSecondsPendingAcked = FPlatformTime::Seconds();
}

float FTsRepRPCData::TimeElapsed() const
{
	return FPlatformTime::Seconds() - TimeSecondsInit;
}

void FTsRepRPCData::Clear()
{
	if (Data)
	{
		DEC_MEMORY_STAT_BY(STAT_TsRepRPC_Memory, FMemory::GetAllocSize(Data))
		FMemory::Free(Data);
		Data = nullptr;
	}
	DataSize = 0;
}

FTsRepRPCArchive::FTsRepRPCArchive()
{
}

void FTsRepRPCArchive::ClearData()
{
	for (auto& DataPair : DataListMap)
	{
		DataPair.Clear();
	}
	DataListMap.Empty();
	for (auto& DataPair : DataListMap_Reliable)
	{
		DataPair.Clear();
	}
	DataListMap_Reliable.Empty();
	NetGUIDDataList.Empty();
}

FTsRepRPCArchive::~FTsRepRPCArchive()
{
	ClearData();
}

bool FTsRepRPCArchive::IsValid() const
{
	return HasPendingOutboundWork();
}

bool FTsRepRPCArchive::HasPendingOutboundWork() const
{
	return !DataListMap.IsEmpty() || !DataListMap_Reliable.IsEmpty() || !NetGUIDDataList.IsEmpty();
}

bool FTsRepRPCArchive::CheckTimeOverdue(uint64 InPlayerUniqueId, uint16 InMsgId, float InLODLevelFactor) const
{
	if (InLODLevelFactor < 1.0f)
	{
		if (const TMap<uint64, double>* PlayerPushTimes = PushDataTimeMap.Find(InMsgId))
		{
			if (const double* LastPushSeconds = PlayerPushTimes->Find(InPlayerUniqueId))
			{
				// InLODLevelFactor == 1.0f means don't need to Check.
				const double TimeElapsed = FPlatformTime::Seconds() - *LastPushSeconds;
				if (TimeElapsed * InLODLevelFactor < GRPCPushTimeOverdueSeconds)
				{
					return true;
				}
			}
		}
	}
	return false;
}

void FTsRepRPCArchive::SavePushTimestamp(uint64 InPlayerUniqueId, uint16 InMsgId)
{
	PushDataTimeMap.FindOrAdd(InMsgId).FindOrAdd(InPlayerUniqueId) = FPlatformTime::Seconds();
}

void FTsRepRPCArchive::Push(const EServerRawDataType InType, const uint16 InMsgId, void* InData, const int32 InDataSize, const ETsRPCReliability InReliability, const bool bInSkipOwner TSREP_DEBUG_STR_PARAM_TAIL)
{
	Push(InType, FNetworkGUID(), InMsgId, InData, InDataSize, InReliability, bInSkipOwner TSREP_DEBUG_STR_TAIL(InDebugStr));
}

void FTsRepRPCArchive::PushRPCData(const void* Data, const SIZE_T DataSize, uint16 InMsgId, const ETsRPCReliability InReliability, const bool bInSkipOwner, const EServerRawDataType InRawDataType TSREP_DEBUG_STR_PARAM_TAIL)
{
	const bool bReliable = (InReliability != ETsRPCReliability::Unreliable);
	TArray<FTsRepRPCData>& TargetArray = bReliable ? DataListMap_Reliable : DataListMap;
	TargetArray.AddDefaulted_GetRef().Init(Data, DataSize, InMsgId, InReliability, bInSkipOwner, TSREP_DEBUG_STR(InDebugStr) FPlatformTime::Seconds(), InRawDataType);
}

void FTsRepRPCArchive::PushRPCData(const FTsRepRPCData& OtherTsRepRPCData)
{
	PushRPCData(OtherTsRepRPCData.Data, OtherTsRepRPCData.DataSize, OtherTsRepRPCData.MsgId, OtherTsRepRPCData.Reliability, OtherTsRepRPCData.bSkipOwner, OtherTsRepRPCData.RawDataType TSREP_DEBUG_STR_TAIL(OtherTsRepRPCData.DebugStr));
}

TArray<uint8> FTsRepRPCArchive::GenerateRPCDataBuffer(const EServerRawDataType InType, FNetworkGUID InGUID, uint16 InMsgId, void* InData, const int32 InDataSize)
{
	FTsRepWriter_RPC TsRepWriter(InType, InGUID, InMsgId);
	// The Actual RPC Data.
	for (int32 i = 0; i < InDataSize; ++i)
	{
		uint8 Byte = *(static_cast<uint8*>(InData) + i * sizeof(uint8));
		TsRepWriter << Byte;
	}
	TArray<uint8> RetBuffer;
	RetBuffer.Append(TsRepWriter.GetBuffer(), TsRepWriter.GetDataSize());
	return RetBuffer;
}

void FTsRepRPCArchive::Push(const EServerRawDataType InType, FNetworkGUID InGUID, uint16 InMsgId, void* InData, const int32 InDataSize, const ETsRPCReliability InReliability, const bool bInSkipOwner TSREP_DEBUG_STR_PARAM_TAIL)
{
	FBitWriter Writer(0, true);

	auto Buffer = GenerateRPCDataBuffer(InType, InGUID, InMsgId, InData, InDataSize);

	PushRPCData(Buffer.GetData(), Buffer.Num(), InMsgId, InReliability, bInSkipOwner, InType TSREP_DEBUG_STR_TAIL(InDebugStr));
}

void FTsRepRPCArchive::PushGUID(FTsRepNetGUIDPairData& InGUID)
{
	NetGUIDDataList.AddUnique(InGUID);
}

bool FTsRepRPCArchive::SerializeFromRawData(const void* InData, const uint32 InDataSize, const EServerRawDataType InKnownType, uint16& OutMsgId, TArray<uint8>& OutBuffer, FNetworkGUID& OutObjGUID)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(SerializeFromRawData);
	if (InData == nullptr || InDataSize == 0)
	{
		OutBuffer.Reset();
		return false;
	}
	FTsRepReader_RPC TsRepReader(InData, InDataSize);
	TsRepReader.ExtractHeader(OutObjGUID, OutMsgId, InKnownType);
	if (TsRepReader.HasReadError())
	{
		OutBuffer.Reset();
		return false;
	}
	// Buffer
	OutBuffer.Empty();
	const int32 BufferSizeBytes = TsRepReader.GetSizeLeft();
	if (BufferSizeBytes > 0)
	{
		OutBuffer.Append(TsRepReader.GetCurrentBuffer(), BufferSizeBytes);
	}
	// A zero-parameter RPC is a valid frame: ExtractHeader has consumed the complete
	// object/message header and there is simply no property payload to copy. Returning
	// false here made every reliable zero-argument object RPC permanently unacknowledgeable
	// (ServerInitState/RPCID 3 was the observed login failure).
	return true;
}

bool FTsRepRPCArchive::LocalObjectExec(const uint16 InMsgId, TArray<uint8>& InBuffer, UObject* const Obj, const UClass* const ObjectClass)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LocalObjectExec);
	if (ObjectClass == nullptr)
	{
		int32 Suppressed = 0;
		if (ShouldLogTsRepRPCDiag(TEXT("NoObjectClass"), Suppressed))
		{
			UE_LOG(LogTsRepThread, Warning,
				TEXT("[RPC Reject] No ObjectClass for MsgId[%u] Obj[%s]; RPC DROPPED and NO ACK will be sent. Suppressed[%d]."),
				InMsgId, *GetNameSafe(Obj), Suppressed);
		}
		return false;
	}

	UObject* FoundExecObj = Obj;
	UFunction* FoundFunction = nullptr;
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(LocalObjectExec_GetFunctionByMsgId);
		FoundFunction = GetFunctionByMsgId(Obj, FoundExecObj, InMsgId);
	}
	// MsgId is supplied by a remote client. A missing layout entry is invalid input, not a
	// process invariant, and must not trigger an ensure/stack walk on the game thread.
	if (!FoundFunction)
	{
		// A permanent condition: no amount of retrying will ever make this MsgId resolvable, so the
		// RPC is dropped forever and the client will close the connection after its retry budget.
		int32 Suppressed = 0;
		if (ShouldLogTsRepRPCDiag(FString::Printf(TEXT("NoLayout|%s|%u"), *GetNameSafe(ObjectClass), InMsgId), Suppressed))
		{
			UE_LOG(LogTsRepThread, Warning,
				TEXT("[RPC Reject] No RPC layout entry for MsgId[%u] on class[%s] Obj[%s]; RPC DROPPED and NO ACK will be sent. Suppressed[%d]."),
				InMsgId, *GetNameSafe(ObjectClass), *GetNameSafe(Obj), Suppressed);
		}
		return false;
	}
	const bool bValidDirection =
		(FoundFunction->HasAnyFunctionFlags(FUNC_NetServer) && IsRunningDedicatedServer()) ||
		(FoundFunction->HasAnyFunctionFlags(FUNC_NetClient | FUNC_NetMulticast) && !IsRunningDedicatedServer());
	if (!bValidDirection)
	{
		// Also permanent: the layout index resolved to a function this role may never execute.
		int32 Suppressed = 0;
		if (ShouldLogTsRepRPCDiag(FString::Printf(TEXT("Direction|%s"), *FoundFunction->GetName()), Suppressed))
		{
			UE_LOG(LogTsRepThread, Warning,
				TEXT("[RPC Reject] %s has no valid direction for this role (dedicated server requires FUNC_NetServer); RPC DROPPED and NO ACK will be sent. Flags[0x%llX] IsDedicated[%d] Obj[%s] MsgId[%u] Suppressed[%d]."),
				*FoundFunction->GetName(), static_cast<uint64>(FoundFunction->FunctionFlags),
				IsRunningDedicatedServer() ? 1 : 0, *GetNameSafe(Obj), InMsgId, Suppressed);
		}
		return false;
	}

#if UE_EDITOR
	if (!GDebugRPCNameToFind.IsEmpty() &&
		FoundFunction && FoundFunction->GetName().ToLower().Contains(GDebugRPCNameToFind.ToLower()))
	{
		UE_DEBUG_BREAK();
	}
#endif

	if (FoundExecObj && FoundFunction->HasAnyFunctionFlags(FUNC_NetMulticast | FUNC_NetClient | FUNC_NetServer))
	{
		FTsRepReader BufferReader(InBuffer.GetData(), InBuffer.Num());
		FScopedRPCParameterBlock ParameterBlock(FoundFunction);
		uint8* NewBlock = ParameterBlock.Data;
		// Resolve PackageMap once per RPC call — only used by FObjectProperty and FStructProperty.
		UPackageMap* PackageMap = nullptr;
		if (Obj && Obj->GetWorld())
		{
			if (APlayerController* PC = Obj->GetWorld()->GetFirstPlayerController())
			{
				if (UNetConnection* Conn = PC->GetNetConnection())
				{
					PackageMap = Conn->PackageMap.Get();
				}
			}
		}

		// Use FFieldClass identity checks (pointer compare) instead of IsA() (hierarchy walk)
		// to dispatch property types. For fixed-width scalars, read directly via Memcpy instead
		// of constructing a FBitReader — the underlying FTsRepReader buffer is already byte-aligned.
		auto LambdaFun = [PackageMap](const FProperty* InProperty, FTsRepReader& InTsRepReader,
			uint8* InNewBlock, const int32 InNewBlockPos)
			{
				const FFieldClass* PropClass = InProperty->GetClass();
				if (PropClass == FStrProperty::StaticClass())
				{
					SIZE_T SerializedBytes = 0;
					if (!GetSerializedStringSize(InTsRepReader.GetCurrentBuffer(), InTsRepReader.GetSizeLeft(), SerializedBytes))
					{
						return -1;
					}
					FBoundedRPCBitReader StrBitReader(InTsRepReader.GetCurrentBuffer(), SerializedBytes);
					FString Str;
					StrBitReader << Str;
					if (StrBitReader.IsError() || StrBitReader.GetPosBits() != static_cast<int64>(SerializedBytes) * 8)
					{
						return -1;
					}
					CastField<FStrProperty>(InProperty)->SetPropertyValue(InNewBlock + InNewBlockPos, Str);
					return static_cast<int32>(SerializedBytes);
				}
				if (PropClass == FNameProperty::StaticClass())
				{
					// Symmetric with the writer (FTsRepRPC::SerializeRPCProperties): FName is
					// serialized as a string because name pool indices are per-process and not
					// network-portable. Read it back through the same FBitReader/FString path.
					SIZE_T SerializedBytes = 0;
					if (!GetSerializedStringSize(InTsRepReader.GetCurrentBuffer(), InTsRepReader.GetSizeLeft(), SerializedBytes))
					{
						return -1;
					}
					FBoundedRPCBitReader NameBitReader(InTsRepReader.GetCurrentBuffer(), SerializedBytes);
					FString NameStr;
					NameBitReader << NameStr;
					if (NameBitReader.IsError() || NameBitReader.GetPosBits() != static_cast<int64>(SerializedBytes) * 8)
					{
						return -1;
					}
					CastField<FNameProperty>(InProperty)->SetPropertyValue(InNewBlock + InNewBlockPos, FName(*NameStr));
					return static_cast<int32>(SerializedBytes);
				}
				if (PropClass == FIntProperty::StaticClass())
				{
					if (InProperty->GetElementSize() <= 0 || InTsRepReader.GetSizeLeft() < static_cast<SIZE_T>(InProperty->GetElementSize()))
					{
						return -1;
					}
					int64 Value = 0;
					FMemory::Memcpy(&Value, InTsRepReader.GetCurrentBuffer(), InProperty->GetElementSize());
					CastField<FIntProperty>(InProperty)->SetIntPropertyValue(InNewBlock + InNewBlockPos, Value);
					return static_cast<int32>(InProperty->GetElementSize());
				}
				if (PropClass == FByteProperty::StaticClass())
				{
					if (InTsRepReader.GetSizeLeft() < 1)
					{
						return -1;
					}
					const uint8 Value = *InTsRepReader.GetCurrentBuffer();
					CastField<FByteProperty>(InProperty)->SetPropertyValue(InNewBlock + InNewBlockPos, Value);
					return 1;
				}
				if (PropClass == FUInt16Property::StaticClass())
				{
					if (InTsRepReader.GetSizeLeft() < sizeof(uint16))
					{
						return -1;
					}
					uint16 Value = 0;
					FMemory::Memcpy(&Value, InTsRepReader.GetCurrentBuffer(), sizeof(uint16));
					CastField<FUInt16Property>(InProperty)->SetPropertyValue(InNewBlock + InNewBlockPos, Value);
					return static_cast<int32>(sizeof(uint16));
				}
				if (PropClass == FUInt32Property::StaticClass())
				{
					if (InTsRepReader.GetSizeLeft() < sizeof(uint32))
					{
						return -1;
					}
					uint32 Value = 0;
					FMemory::Memcpy(&Value, InTsRepReader.GetCurrentBuffer(), sizeof(uint32));
					CastField<FUInt32Property>(InProperty)->SetPropertyValue(InNewBlock + InNewBlockPos, Value);
					return static_cast<int32>(sizeof(uint32));
				}
				if (PropClass == FUInt64Property::StaticClass())
				{
					if (InTsRepReader.GetSizeLeft() < sizeof(uint64))
					{
						return -1;
					}
					uint64 Value = 0;
					FMemory::Memcpy(&Value, InTsRepReader.GetCurrentBuffer(), sizeof(uint64));
					CastField<FUInt64Property>(InProperty)->SetPropertyValue(InNewBlock + InNewBlockPos, Value);
					return static_cast<int32>(sizeof(uint64));
				}
				if (const FObjectProperty* ObjectProperty = CastField<FObjectProperty>(InProperty))
				{
					if (InTsRepReader.GetSizeLeft() < sizeof(NETWORK_GUID_TYPE_OVERRIDE))
					{
						return -1;
					}
					NETWORK_GUID_TYPE_OVERRIDE OverrideData = 0;
					FMemory::Memcpy(&OverrideData, InTsRepReader.GetCurrentData(), sizeof(OverrideData));
					FNetworkGUID NetGUID;
					NetGUID.ObjectId = OverrideData;
					UObject* OutObj = nullptr;
					if (NetGUID.IsValid() && FTsRep::Instance().ClientTsRepNetGUID())
					{
						OutObj = FTsRep::Instance().ClientTsRepNetGUID()->GetObjectFromNetGUID(0, NetGUID);
					}
					ObjectProperty->SetObjectPropertyValue(InNewBlock + InNewBlockPos, OutObj);
					return static_cast<int32>(sizeof(NETWORK_GUID_TYPE_OVERRIDE));
				}
				if (const FStructProperty* StructProperty = CastField<FStructProperty>(InProperty))
				{
					if (StructProperty->Struct &&
						(StructProperty->Struct->StructFlags & STRUCT_NetSerializeNative) != 0 &&
						InTsRepReader.GetSizeLeft() > 0)
					{
						FBoundedRPCBitReader StructBitReader(InTsRepReader.GetCurrentBuffer(), InTsRepReader.GetSizeLeft());
						const bool bSerialized = DeserializeNativeStruct(
							StructProperty, StructBitReader, PackageMap, InNewBlock + InNewBlockPos);
						const int64 ConsumedBytes = (StructBitReader.GetPosBits() + 7) / 8;
						if (!bSerialized || StructBitReader.IsError() || ConsumedBytes <= 0 ||
							ConsumedBytes > static_cast<int64>(InTsRepReader.GetSizeLeft()))
						{
							return -1;
						}
						return static_cast<int32>(ConsumedBytes);
					}
					else
					{
						return -1;
					}
				}
				if (const FBoolProperty* BoolProperty = CastField<FBoolProperty>(InProperty))
				{
					if (InTsRepReader.GetSizeLeft() < 1)
					{
						return -1;
					}
					BoolProperty->SetPropertyValue(InNewBlock + InNewBlockPos, *InTsRepReader.GetCurrentBuffer() != 0);
					return 1;
				}
				if (const FEnumProperty* EnumProperty = CastField<FEnumProperty>(InProperty))
				{
					FBoundedRPCBitReader EnumReader(InTsRepReader.GetCurrentBuffer(), InTsRepReader.GetSizeLeft());
					const bool bSerialized = EnumProperty->NetSerializeItem(EnumReader, PackageMap, InNewBlock + InNewBlockPos);
					const int64 ConsumedBytes = (EnumReader.GetPosBits() + 7) / 8;
					if (!bSerialized || EnumReader.IsError() || ConsumedBytes <= 0 ||
						ConsumedBytes > static_cast<int64>(InTsRepReader.GetSizeLeft()))
					{
						return -1;
					}
					return static_cast<int32>(ConsumedBytes);
				}
				const bool bFixedWidthPOD = CastField<FNumericProperty>(InProperty) != nullptr;
				if (!bFixedWidthPOD || InProperty->GetElementSize() <= 0 ||
					InTsRepReader.GetSizeLeft() < static_cast<SIZE_T>(InProperty->GetElementSize()))
				{
					return -1;
				}
				FMemory::Memcpy(InNewBlock + InNewBlockPos, InTsRepReader.GetCurrentData(), InProperty->GetElementSize());
				return static_cast<int32>(InProperty->GetElementSize());
			};
		SIZE_T DecodedArrayBytes = 0;
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(LocalObjectExec_DeserializeProperties);

			// Per-property byte-accounting trace (reader side). Gated so it costs nothing when off.
			const bool bTrace = GRPCDeserializeTraceEnabled != 0 &&
				(GRPCTraceFunctionFilter.IsEmpty() || FoundFunction->GetName().Contains(GRPCTraceFunctionFilter));
			int32 TracePropIndex = 0;
			if (bTrace)
			{
				UE_LOG(LogTsRepThread, Warning, TEXT("[RPCTrace][READ] >>> Begin %s on Obj[%s] (PropertiesSize=%d, NumParms=%d, IncomingBufferBytes=%d, IsDedicatedServer=%d, HasPackageMap=%d)"),
					*FoundFunction->GetName(), *Obj->GetName(), FoundFunction->PropertiesSize, FoundFunction->NumParms,
					InBuffer.Num(), IsRunningDedicatedServer() ? 1 : 0, PackageMap ? 1 : 0);
			}

			for (auto Property = FoundFunction->PropertyLink; Property; Property = Property->PropertyLinkNext)
			{
				// Truncated/empty-payload guard. Every branch of LambdaFun below dereferences the
				// reader's current buffer pointer directly (FMemory::Memcpy from GetCurrentBuffer() /
				// *GetCurrentData()). When the inbound payload is empty or a previous property has
				// already consumed every byte, BufferReader's underlying Buffer is null and
				// GetCurrentBuffer()/GetCurrentData() return null — so the very next property branch
				// would dereference address 0x0 and crash (observed: FObjectProperty at line 370).
				// The existing post-call EnsureMsgf below only runs AFTER LambdaFun, so it cannot
				// save us here. Bail the whole RPC cleanly (same abort path the EnsureMsgf uses)
				// instead of executing it against a zeroed/garbage parameter block.
				if (BufferReader.GetSizeLeft() == 0)
				{
					return false;
				}
				const SIZE_T TraceSizeLeftBefore = bTrace ? BufferReader.GetSizeLeft() : 0;
				const int32 PropertyOffset = Property->GetOffset_ForInternal();
				if (PropertyOffset < 0 || Property->GetElementSize() <= 0 ||
					PropertyOffset > FoundFunction->PropertiesSize - Property->GetElementSize())
				{
					return false;
				}
				if (const FArrayProperty* ArrayProperty = CastField<FArrayProperty>(Property))
				{
					const FProperty* InnerProperty = ArrayProperty->Inner;
					const bool bNumericArray = CastField<FNumericProperty>(InnerProperty) != nullptr;
					const bool bStringArray = InnerProperty && InnerProperty->GetClass() == FStrProperty::StaticClass();
					const FStructProperty* StructInnerProperty = CastField<FStructProperty>(InnerProperty);
					const bool bNativeStructArray = StructInnerProperty && StructInnerProperty->Struct &&
						(StructInnerProperty->Struct->StructFlags & STRUCT_NetSerializeNative) != 0;
					if (BufferReader.GetSizeLeft() < sizeof(uint16) ||
						ArrayProperty->GetElementSize() != sizeof(FScriptArray) || InnerProperty == nullptr ||
						InnerProperty->ArrayDim != 1 || InnerProperty->GetElementSize() <= 0 ||
						(bStringArray && InnerProperty->GetElementSize() != sizeof(FString)) ||
						(bNativeStructArray && StructInnerProperty->Struct->GetStructureSize() != InnerProperty->GetElementSize()) ||
						(!bNumericArray && !bStringArray && !bNativeStructArray))
					{
						return false;
					}
					uint16 ArrCount = 0;
					BufferReader << ArrCount;
					if (BufferReader.HasReadError() || DecodedArrayBytes > MaxRPCDecodedArrayBytes ||
						(ArrCount > 0 && BufferReader.GetSizeLeft() == 0))
					{
						return false;
					}
					const SIZE_T ElementBytes = static_cast<SIZE_T>(InnerProperty->GetElementSize());
					const SIZE_T RemainingAllocationBudget = MaxRPCDecodedArrayBytes - DecodedArrayBytes;
					if (static_cast<SIZE_T>(ArrCount) > RemainingAllocationBudget / ElementBytes)
					{
						return false;
					}
					const SIZE_T AllocationBytes = static_cast<SIZE_T>(ArrCount) * ElementBytes;
					if (bNumericArray && AllocationBytes > BufferReader.GetSizeLeft())
					{
						return false;
					}
					const SIZE_T RemainingDynamicBudget = RemainingAllocationBudget - AllocationBytes;

					// FString elements are individually byte-aligned by the writer. Validate the whole
					// sequence before constructing the destination array, and include their character
					// storage in the aggregate decoded-allocation budget.
					SIZE_T StringWireBytes = 0;
					SIZE_T StringDecodedBytes = 0;
					if (bStringArray)
					{
						const uint8* StringData = BufferReader.GetCurrentBuffer();
						SIZE_T StringBytesLeft = BufferReader.GetSizeLeft();
						for (uint16 Index = 0; Index < ArrCount; ++Index)
						{
							SIZE_T SerializedBytes = 0;
							if (!GetSerializedStringSize(StringData + StringWireBytes, StringBytesLeft, SerializedBytes))
							{
								return false;
							}
							int32 SerializedCharacterCount = 0;
							FMemory::Memcpy(&SerializedCharacterCount, StringData + StringWireBytes, sizeof(SerializedCharacterCount));
							const uint64 CharacterCount = static_cast<uint64>(SerializedCharacterCount < 0
								? -static_cast<int64>(SerializedCharacterCount)
								: SerializedCharacterCount);
							const uint64 DecodedBytes = CharacterCount * sizeof(TCHAR);
							if (StringDecodedBytes > RemainingDynamicBudget ||
								DecodedBytes > RemainingDynamicBudget - StringDecodedBytes)
							{
								return false;
							}
							StringDecodedBytes += static_cast<SIZE_T>(DecodedBytes);
							StringWireBytes += SerializedBytes;
							StringBytesLeft -= SerializedBytes;
						}
					}

					DecodedArrayBytes += AllocationBytes;
					DecodedArrayBytes += StringDecodedBytes;
					FScriptArrayHelper ScriptArr(ArrayProperty, NewBlock + PropertyOffset);
					ScriptArr.Resize(ArrCount);
					if (bNativeStructArray && ArrCount > 0)
					{
						// The writer serializes every struct element into one continuous FBitWriter.
						// Preserve that bit position across elements, then advance the outer byte reader
						// once past the padded final byte.
						FBoundedRPCBitReader ArrayBitReader(BufferReader.GetCurrentBuffer(), BufferReader.GetSizeLeft());
						for (uint16 Index = 0; Index < ArrCount; ++Index)
						{
							const int64 BitsBefore = ArrayBitReader.GetPosBits();
							const bool bSerialized = DeserializeNativeStruct(
								StructInnerProperty, ArrayBitReader, PackageMap, ScriptArr.GetRawPtr(Index));
							if (!bSerialized || ArrayBitReader.IsError() || ArrayBitReader.GetPosBits() <= BitsBefore)
							{
								return false;
							}
						}
						const int64 ConsumedBytes = (ArrayBitReader.GetPosBits() + 7) / 8;
						if (ConsumedBytes <= 0 || ConsumedBytes > static_cast<int64>(BufferReader.GetSizeLeft()))
						{
							return false;
						}
						BufferReader.Jump(static_cast<int32>(ConsumedBytes));
					}
					else
					{
						for (uint16 Index = 0; Index < ArrCount; ++Index)
						{
							const int32 Count = LambdaFun(InnerProperty, BufferReader, ScriptArr.GetRawPtr(Index), 0);
							if (Count <= 0 || BufferReader.GetSizeLeft() < static_cast<SIZE_T>(Count))
							{
								return false;
							}
							BufferReader.Jump(Count);
						}
					}
				}
				else
				{
					const int32 Count = LambdaFun(Property, BufferReader, NewBlock, PropertyOffset);
					if (Count <= 0 || BufferReader.GetSizeLeft() < static_cast<SIZE_T>(Count))
					{
						return false;
					}
					BufferReader.Jump(Count);
				}

				if (bTrace)
				{
					const SIZE_T TraceSizeLeftAfter = BufferReader.GetSizeLeft();
					UE_LOG(LogTsRepThread, Warning, TEXT("[RPCTrace][READ]   [%d] %-24s type=%-18s ElementSize=%-3d consumed=%-4llu sizeLeft %llu->%llu"),
						TracePropIndex++,
						*Property->GetName(),
						*Property->GetClass()->GetName(),
						Property->GetElementSize(),
						(uint64)(TraceSizeLeftBefore - TraceSizeLeftAfter),
						(uint64)TraceSizeLeftBefore,
						(uint64)TraceSizeLeftAfter);
				}
			}

			if (bTrace)
			{
				UE_LOG(LogTsRepThread, Warning, TEXT("[RPCTrace][READ] <<< End %s, leftover unread bytes=%llu"),
					*FoundFunction->GetName(), (uint64)BufferReader.GetSizeLeft());
			}
		}
		if (BufferReader.GetSizeLeft() != 0)
		{
			return false;
		}
		bool bNativeRPCHandled = false;
		if (IRPCNativeExec* RPCNativeExecObj = Cast<IRPCNativeExec>(FoundExecObj))
		{
			// 将 trace 覆盖实际原生派发；旧位置在调用返回后才开始，只统计了空代码块。
			// Cover the actual native dispatch; the old scope started after the call returned and measured an empty block.
			TRACE_CPUPROFILER_EVENT_SCOPE(LocalObjectExec_ExecNativeRPC);
			bNativeRPCHandled = RPCNativeExecObj->ExecNativeRPC(FoundFunction, NewBlock, FoundFunction->PropertiesSize);
		}
		if (!bNativeRPCHandled)
		{
			TRACE_CPUPROFILER_EVENT_SCOPE_TEXT(*FString::Printf(TEXT("LocalObjectExec_ProcessEvent_%s"), *FoundFunction->GetName()));
			FoundExecObj->ProcessEvent(FoundFunction, NewBlock);
		}
		if (GIsReliableTsRepLogEnabled != 0)
		{
			if (FoundFunction->HasAnyFunctionFlags(EFunctionFlags::FUNC_NetReliable))
			{
				UE_LOG(LogTsRepThread, Log, TEXT("[TsRep][Reliable][RPC] %s:%s(%d), Buffer Size: %d"), *Obj->GetName(), *FoundFunction->GetName(), InMsgId, InBuffer.Num());
			}
		}
		return true;
	}
	return false;
}

// Per-class cache of sorted RPC function lists used by debug output. Live execution resolves through
// FTsRepUtils's canonical object/component layout. Access is game-thread only, matching the callers.
static TMap<const UClass*, TArray<UFunction*>> GRPCFunctionListCache;
static uint32 GRPCFunctionListCacheGeneration = 0;

static const TArray<UFunction*>& GetCachedSortedRPCFunctions(const UClass* InClass)
{
	const uint32 CurrentGeneration = FTsRepUtils::GetRPCLayoutGeneration();
	if (GRPCFunctionListCacheGeneration != CurrentGeneration)
	{
		GRPCFunctionListCache.Empty();
		GRPCFunctionListCacheGeneration = CurrentGeneration;
	}

	if (TArray<UFunction*>* Cached = GRPCFunctionListCache.Find(InClass))
	{
		return *Cached;
	}

	TArray<UFunction*>& NewList = GRPCFunctionListCache.Add(InClass);
	for (TFieldIterator<UFunction> It(InClass); It; ++It)
	{
		if (It->HasAnyFunctionFlags(FUNC_NetMulticast | FUNC_NetClient | FUNC_NetServer))
		{
			NewList.Add(*It);
		}
	}
	NewList.Sort([](const UFunction& LHS, const UFunction& RHS)
	{
		return LHS.GetName().Compare(RHS.GetName()) < 0;
	});
	return NewList;
}

void FTsRepRPCArchive::ClearFunctionListCache()
{
	GRPCFunctionListCache.Empty();
	GRPCFunctionListCacheGeneration = FTsRepUtils::GetRPCLayoutGeneration();
}

void FTsRepRPCArchive::RegisterMsgIdName(uint16 InMsgId, const FString& InName)
{
	FScopeLock ScopeLock(&GRPCMsgIdNameMapMutex);
	GRPCMsgIdNameMap.Add(InMsgId, InName);
}

FString FTsRepRPCArchive::GetMsgIdName(uint16 InMsgId)
{
	FScopeLock ScopeLock(&GRPCMsgIdNameMapMutex);
	if (const FString* FoundName = GRPCMsgIdNameMap.Find(InMsgId))
	{
		return *FoundName;
	}
	return FString();
}

FString FTsRepRPCArchive::ObjNetFunctionToString(const UObject* InObj)
{
	FString RetStr;
	int32 Index = 0;
	for (TFieldIterator<UFunction> It(InObj->GetClass()); It; ++It)
	{
		if (!It->HasAnyFunctionFlags(FUNC_NetMulticast | FUNC_NetClient | FUNC_NetServer))
		{
			continue;
		}
		RetStr.Append(FString::Printf(TEXT("\n%s: %d"), *It->GetName(), Index));
		++Index;
	}
	return RetStr;
}

FString FTsRepRPCArchive::ObjNetFunctionListToString(const UClass* InClass)
{
	if (!InClass)
	{
		return FString();
	}

	// Returns a one-word direction tag for the net flags on a function.
	auto DirectionTag = [](const UFunction* InFunc) -> const TCHAR*
	{
		if (InFunc->HasAnyFunctionFlags(FUNC_NetMulticast)) return TEXT("Multicast");
		if (InFunc->HasAnyFunctionFlags(FUNC_NetClient))    return TEXT("Client");
		if (InFunc->HasAnyFunctionFlags(FUNC_NetServer))    return TEXT("Server");
		return TEXT("?");
	};

	// Collect the class's own net functions, sorted by name to match the wire MsgId order
	// used by GetFunctionByMsgId. Duplicate names are skipped so the printed index stays in
	// lockstep with that mapping (which also dedupes by name).
	auto CollectSorted = [](const UClass* TargetClass, TArray<UFunction*>& OutFuncs)
	{
		OutFuncs.Reset();
		for (TFieldIterator<UFunction> It(TargetClass); It; ++It)
		{
			if (It->HasAnyFunctionFlags(FUNC_NetMulticast | FUNC_NetClient | FUNC_NetServer))
			{
				OutFuncs.Add(*It);
			}
		}
		OutFuncs.Sort([](const UFunction& LHS, const UFunction& RHS)
		{
			return LHS.GetName().Compare(RHS.GetName()) < 0;
		});
	};

	FString RetStr;
	uint16 WireIndex = 0;
	TSet<FString> SeenFunctionNames;

	auto AppendFunc = [&](const UFunction* InFunc, const TCHAR* InOwnerName)
	{
		const FString FuncName = InFunc->GetName();
		if (SeenFunctionNames.Contains(FuncName))
		{
			return;
		}
		SeenFunctionNames.Add(FuncName);

		const bool bReliable = InFunc->HasAnyFunctionFlags(FUNC_NetReliable);
		RetStr.Append(FString::Printf(TEXT("\n      [%u] %s (%s, %s%s)"),
			WireIndex,
			*FuncName,
			DirectionTag(InFunc),
			bReliable ? TEXT("Reliable") : TEXT("Unreliable"),
			InOwnerName ? *FString::Printf(TEXT(", on %s"), InOwnerName) : TEXT("")));
		++WireIndex;
	};

	// 1) The class's own net functions.
	{
		TArray<UFunction*> ClassFuncs;
		CollectSorted(InClass, ClassFuncs);
		for (const UFunction* Func : ClassFuncs)
		{
			AppendFunc(Func, nullptr);
		}
	}

	// 2) Net functions contributed by the actor's default components, in the same sorted-by-name
	//    component order the wire mapping uses. We use the CDO because the rep worker thread has no
	//    live actor instance here; this still resolves the components declared on the class.
	if (InClass->IsChildOf(AActor::StaticClass()))
	{
		if (const AActor* DefaultActor = Cast<AActor>(InClass->GetDefaultObject()))
		{
			TArray<UActorComponent*> ActorComponents;
			DefaultActor->GetComponents(ActorComponents);
			ActorComponents.Sort([](UActorComponent& LHS, UActorComponent& RHS)
			{
				return LHS.GetName().Compare(RHS.GetName()) < 0;
			});

			for (const UActorComponent* ActorComp : ActorComponents)
			{
				if (!::IsValid(ActorComp))
				{
					continue;
				}

				TArray<UFunction*> CompFuncs;
				CollectSorted(ActorComp->GetClass(), CompFuncs);
				const FString CompName = ActorComp->GetName();
				for (const UFunction* Func : CompFuncs)
				{
					AppendFunc(Func, *CompName);
				}
			}
		}
	}

	return RetStr;
}


UFunction* FTsRepRPCArchive::GetFunctionByMsgId(UObject* InObj, UObject*& OutObj, const uint16 MsgId)
{
	UFunction* Function = nullptr;
	UObject* ExecutionObject = nullptr;
	if (!FTsRepUtils::GetRPCFunctionByIndex(InObj, MsgId, ExecutionObject, Function))
	{
		return nullptr;
	}
	OutObj = ExecutionObject;
	return Function;
}

UFunction* FTsRepRPCArchive::GetFunctionByMsgId(const UClass* InClass, const uint16 MsgId)
{
	if (!InClass)
	{
		return nullptr;
	}

	// Class-only lookup is used by replay/debug tooling. The CDO shares the canonical class and
	// statically-declared component order, but cannot represent components added only at runtime.
	UObject* ExecutionObject = nullptr;
	UFunction* Function = nullptr;
	UObject* DefaultObject = InClass->GetDefaultObject();
	return FTsRepUtils::GetRPCFunctionByIndex(DefaultObject, MsgId, ExecutionObject, Function) ? Function : nullptr;
}



static bool CheckAndCacheRPCMessage(uint64 CacheKey, const TArray<uint8>& Buffer, uint16 MsgId, uint32 ObjID = 0)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CheckAndCacheRPCMessage);
	if (GRPCDuplicateDetectionWindowSeconds <= 0.0f || IsRunningDedicatedServer())
	{
		return true;
	}

	const double CurrentTime = FPlatformTime::Seconds();

	// Only hash the buffer if we're within the detection window for an existing entry.
	// For new entries we always need the hash for storage, so compute it once lazily.
	uint32 BufferHash = 0;
	bool bHashComputed = false;
	auto GetHash = [&]() -> uint32
	{
		if (!bHashComputed)
		{
			BufferHash = FCrc::MemCrc32(Buffer.GetData(), Buffer.Num());
			bHashComputed = true;
		}
		return BufferHash;
	};

	bool bIsDuplicate = false;
	if (const FRPCMessageCacheEntry* CachedEntry = GRPCMessageCache.Find(CacheKey))
	{
		const double TimeSinceLastReceived = CurrentTime - CachedEntry->Timestamp;
		if (TimeSinceLastReceived < GRPCDuplicateDetectionWindowSeconds && CachedEntry->BufferHash == GetHash())
		{
			bIsDuplicate = true;
			if (ObjID > 0)
			{
				UE_LOG(LogNet, Warning, TEXT("[TsRepRPC] Duplicate message detected and rejected: MsgId=%d, ObjID=%u, TimeDelta=%.3fs, BufferHash=%u"),
					MsgId, ObjID, TimeSinceLastReceived, BufferHash);
			}
			else
			{
				UE_LOG(LogNet, Warning, TEXT("[TsRepRPC] Duplicate GameInstance message detected and rejected: MsgId=%d, TimeDelta=%.3fs, BufferHash=%u"),
					MsgId, TimeSinceLastReceived, BufferHash);
			}
		}
	}

	if (!bIsDuplicate)
	{
		GRPCMessageCache.FindOrAdd(CacheKey) = FRPCMessageCacheEntry(GetHash(), CurrentTime);

		// Rate-limit cleanup to once per detection window to avoid O(N) scan on every insertion.
		if (GRPCMessageCache.Num() > GRPCDuplicateCacheMaxSize &&
			CurrentTime - GRPCLastCleanupTime >= GRPCDuplicateDetectionWindowSeconds)
		{
			GRPCLastCleanupTime = CurrentTime;
			for (auto It = GRPCMessageCache.CreateIterator(); It; ++It)
			{
				if (CurrentTime - It->Value.Timestamp > GRPCDuplicateDetectionWindowSeconds)
				{
					It.RemoveCurrent();
				}
			}
		}
	}

	return !bIsDuplicate;
}

bool FTsRepRPCArchive::SerializeToObject(const void* InData, const uint32 InDataSize, const EServerRawDataType InKnownType, FNetworkGUID& OutObjGUID)
{
	// Forward to the debug-aware overload and discard the summary.
	FString DiscardedDebugInfo;
	return SerializeToObject(InData, InDataSize, InKnownType, OutObjGUID, DiscardedDebugInfo, false);
}

bool FTsRepRPCArchive::ShouldDispatchRPC(const EServerRawDataType Type,
	const bool bReliableTransportDuplicateChecked, const uint64 CacheKey,
	const TArray<uint8>& Buffer, const uint16 MsgId, const uint32 ObjID)
{
	return (bReliableTransportDuplicateChecked && FTsRepUtils::IsReliableType(Type)) ||
		CheckAndCacheRPCMessage(CacheKey, Buffer, MsgId, ObjID);
}

bool FTsRepRPCArchive::SerializeToObject(const void* InData, const uint32 InDataSize, const EServerRawDataType InKnownType, FNetworkGUID& OutObjGUID, FString& OutDebugInfo, bool bEnableDebug, bool bReliableTransportDuplicateChecked, bool* OutExecuted)
{
	if (OutExecuted) *OutExecuted = false;
	OutDebugInfo.Reset();
	if (InData == nullptr || InDataSize == 0)
	{
		return false;
	}
	uint16 OutMsgId;
	TArray<uint8> OutBuffer;
	const bool bRet = SerializeFromRawData(InData, InDataSize, InKnownType, OutMsgId, OutBuffer, OutObjGUID);
	if (!bRet)
	{
		// This early return is the single silent reason a reliable client RPC never gets an ACK:
		// the caller leaves *OutExecuted false, the receipt is completed as failed, and the client
		// burns its retry budget and closes the connection. A header-only frame (a zero-argument
		// RPC) is a VALID frame and must parse - see SerializeFromRawData.
		int32 Suppressed = 0;
		if (ShouldLogTsRepRPCDiag(FString::Printf(TEXT("SerializeToObject|%d"), static_cast<int32>(InKnownType)), Suppressed))
		{
			UE_LOG(LogTsRepThread, Warning,
				TEXT("[RPC Reject] SerializeFromRawData failed; RPC DROPPED and NO ACK will be sent. Type[%s] Bytes[%u] ObjGUID[%llu] Suppressed[%d]."),
				*UEnum::GetValueAsString(InKnownType), InDataSize, OutObjGUID.ObjectId, Suppressed);
		}
		return false;
	}
	if (GEngine && (GEngine->GetCurrentPlayWorld() || GEngine->GameViewport))
	{
		if (const auto GameInstance = GEngine->GameViewport ? GEngine->GameViewport->GetGameInstance() :
			GEngine->GetCurrentPlayWorld()->GetGameInstance();
			GameInstance && OutObjGUID.IsValid() && FTsRep::Cache().NetDriver)
		{
			UObject* Obj = nullptr;
			{
				TRACE_CPUPROFILER_EVENT_SCOPE(NetDriver_GetObject);
				Obj = FTsRep::Cache().NetDriver->GetObject(OutObjGUID.ObjectId);
			}
			{
				if (Obj && ::IsValid(Obj))
				{
					if (auto Actor = Cast<AActor>(Obj); Actor && !Actor->HasActorBegunPlay())
					{
						UE_LOG(LogTsRepThread, Warning, TEXT("Skip RPC execution for not yet BeginPlay Object: %s, MsgId: %d"), *Obj->GetName(), OutMsgId);
						if (bEnableDebug)
						{
							// NOTE: For obj-bound RPCs, OutMsgId is a per-class UFunction index (see
							// GetFunctionByMsgId), NOT a DSMsgConst value, so the MsgId-name registry
							// does not apply here.
							OutDebugInfo = FString::Printf(TEXT("RPC[Type=%s MsgId=%d] Obj[%s, GUID=%llu] SKIPPED(NotBegunPlay) PayloadBytes=%d"),
								*UEnum::GetValueAsString(InKnownType), OutMsgId, *Obj->GetName(), OutObjGUID.ObjectId, OutBuffer.Num());
						}
						return bRet;
					}
					if (FServerRawDataTypeHelper_IsObjBoundRPC(InKnownType))
					{
						const uint64 CacheKey = (static_cast<uint64>(FTsRepUtils::GetUniqueID(Obj)) << 32) | OutMsgId;
						if (ShouldDispatchRPC(InKnownType, bReliableTransportDuplicateChecked, CacheKey, OutBuffer, OutMsgId, FTsRepUtils::GetUniqueID(Obj)))
						{
							const bool bExecuted = LocalObjectExec(OutMsgId, OutBuffer, Obj, Obj->GetClass());
							if (OutExecuted) *OutExecuted = bExecuted;
						}
					}
					if (bEnableDebug)
					{
						const UFunction* RPCFunction = GetFunctionByMsgId(Obj, Obj, OutMsgId);
						OutDebugInfo = FString::Printf(TEXT("%s [NumParms=%d Type=%s MsgId=%d] Obj[%s, GUID=%llu] PayloadBytes=%d"),
							RPCFunction ? *RPCFunction->GetName() : TEXT("<unresolved>"),
							RPCFunction ? RPCFunction->NumParms : 0,
							*UEnum::GetValueAsString(InKnownType), OutMsgId, *Obj->GetName(), OutObjGUID.ObjectId,
							OutBuffer.Num());
					}
				}
				else
				{
					if (bReliableTransportDuplicateChecked)
					{
						int32 Suppressed = 0;
						if (ShouldLogTsRepRPCDiag(FString::Printf(TEXT("Unresolved|%llu|%u"), OutObjGUID.ObjectId, OutMsgId), Suppressed))
						{
							UE_LOG(LogTsRepThread, Warning,
								TEXT("[RPC Reject] NetDriver could not resolve reliable object RPC target ObjGUID[%llu] MsgId[%u] Type[%s] PayloadBytes[%d]; RPC DROPPED and NO ACK will be sent. Suppressed[%d]."),
								OutObjGUID.ObjectId, OutMsgId, *UEnum::GetValueAsString(InKnownType), OutBuffer.Num(), Suppressed);
						}
					}
					if (bEnableDebug)
					{
						OutDebugInfo = FString::Printf(TEXT("RawRPC [Type=%s MsgId=%d] Obj[GUID=%llu] UNRESOLVED PayloadBytes=%d"),
							*UEnum::GetValueAsString(InKnownType), OutMsgId, OutObjGUID.ObjectId, OutBuffer.Num());
					}
				}
			}
		}
		else
		{
			const uint64 CacheKey = OutMsgId;
			if (!FServerRawDataTypeHelper_IsObjBoundRPC(InKnownType) &&
				ShouldDispatchRPC(InKnownType, bReliableTransportDuplicateChecked, CacheKey, OutBuffer, OutMsgId))
			{
				if (ITsRepExecObject* ExecObject = Cast<ITsRepExecObject>(GameInstance))
				{
					const bool bExecuted = ExecObject->ExecuteRPC(OutMsgId, OutBuffer);
					if (OutExecuted) *OutExecuted = bExecuted;
				}
			}
			if (bEnableDebug)
			{
				// Non-obj-bound RPCs routed to the GameInstance (e.g. TsClientRPC/TsServerRPC) carry
				// the script-side DSMsgConst value as OutMsgId, so the registered name applies here.
				const FString MsgName = GetMsgIdName(OutMsgId);
				OutDebugInfo = FString::Printf(TEXT("%s [Type=%s MsgId=%d] Target[GameInstance] PayloadBytes=%d"),
					MsgName.IsEmpty() ? TEXT("?") : *MsgName, *UEnum::GetValueAsString(InKnownType), OutMsgId, OutBuffer.Num());
			}
		}
	}
	return bRet;
}
