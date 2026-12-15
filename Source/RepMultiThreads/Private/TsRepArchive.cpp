// Copyright 2026 Mickie Zhou. All Rights Reserved.

#ifdef _WIN32
#pragma warning(push)
#pragma warning(disable: 4702) // unreachable code
#endif
#include "TsRepArchive.h"
#include "Engine/GameViewportClient.h"
#include "Engine/GameInstance.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "Engine/NetDriver.h"
#include "Engine/NetConnection.h"
#include "Misc/Paths.h"
#include "Misc/FileHelper.h"
#include "TsRepThread.h"
#include "RepUtils.h"
#include "TsRep.h"
#include "Structs/NetGUIDStructs.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformStackWalk.h"
#include "Misc/ScopeExit.h"
#include "UObject/Stack.h"
#include "Engine/PackageMapClient.h"

#ifdef _WIN32
#pragma warning(pop)
#endif

DEFINE_LOG_CATEGORY(LogTsRep);

// Per-frame work denominators for normalizing the inclusive InnerWrite/Serialize cycle aggregates.
// These are counter stats (ClearEveryFrame), not accumulators, so converted .uestats captures can
// compare cost per call/source bit/value byte/mask rather than relying on uncontrolled frame workload.
DECLARE_CYCLE_STAT(TEXT("TsRep InnerWrite"), STAT_TsRep_InnerWrite, STATGROUP_TSREP);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep InnerWrite Calls"), STAT_TsRep_InnerWriteCalls, STATGROUP_TSREP);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep InnerWrite Source Bits"), STAT_TsRep_InnerWriteSourceBits, STATGROUP_TSREP);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep InnerWrite Source Set Bits"), STAT_TsRep_InnerWriteSourceSetBits, STATGROUP_TSREP);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep Serialized Value Bytes"), STAT_TsRep_SerializedValueBytes, STATGROUP_TSREP);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep Dense Change Masks"), STAT_TsRep_DenseChangeMasks, STATGROUP_TSREP);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep Sparse Change Masks"), STAT_TsRep_SparseChangeMasks, STATGROUP_TSREP);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep Change Mask Wire Bits"), STAT_TsRep_ChangeMaskWireBits, STATGROUP_TSREP);
DECLARE_CYCLE_STAT(TEXT("TsRep Struct Zero Scan"), STAT_TsRep_StructZeroScan, STATGROUP_TSREP);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep Struct Zero Scan Properties"), STAT_TsRep_StructZeroScanProperties, STATGROUP_TSREP);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep Struct Zero Scan Bytes Examined"), STAT_TsRep_StructZeroScanBytesExamined, STATGROUP_TSREP);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep Struct Zero All-Zero Properties"), STAT_TsRep_StructZeroAllZeroProperties, STATGROUP_TSREP);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep Mark Dirty Calls"), STAT_TsRep_MarkDirtyCalls, STATGROUP_TSREP);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep Connection Validity Sweeps"), STAT_TsRep_ConnectionValiditySweeps, STATGROUP_TSREP);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep Connection Validity Comparisons"), STAT_TsRep_ConnectionValidityComparisons, STATGROUP_TSREP);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep LOD Changed To Pending Properties"), STAT_TsRep_LODChangedToPendingProperties, STATGROUP_TSREP);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep LOD Pending To Changed Properties"), STAT_TsRep_LODPendingToChangedProperties, STATGROUP_TSREP);
// Increment-only diagnostics: the first counter measures malformed readers,
// while the second measures field reads cheaply rejected after the sticky error.
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep Reader First Read Errors"), STAT_TsRepReader_FirstReadErrors, STATGROUP_TSREP);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep Reader Suppressed Read Cascades"), STAT_TsRepReader_SuppressedReadCascades, STATGROUP_TSREP);

static TAutoConsoleVariable<int32> CVarTsRepReaderLogMalformedReads(
	TEXT("tsrep.Reader.LogMalformedReads"),
	0,
	TEXT("Log the first malformed read for each FTsRepReader. Disabled by default because reader input can be remote controlled.\n")
	TEXT("0: disabled (use stats counters); 1: warning, at most once per reader."),
	ECVF_Default);

namespace
{
// Returns the number of bits needed to represent values in [0, MaxValue].
static int32 BitsNeededFor(const int32 MaxValue)
{
	if (MaxValue <= 0) return 1;
	int32 Bits = 0;
	int32 V = MaxValue;
	while (V > 0) { V >>= 1; ++Bits; }
	return Bits;
}

// Sparse change mask encoding.
//
// Wire format (chosen per-packet based on which is smaller):
//   Mode bit = 0 → dense:  N bits (one per property, existing format)
//   Mode bit = 1 → sparse: CountBits bits for K, then K × IndexBits bits for each changed index
//
// IndexBits = BitsNeededFor(N-1)  — encodes a property index in [0, N-1]
// CountBits = BitsNeededFor(N)    — encodes changed count in [0, N]
// Both derived from PropertiesMap.Num() — same on both sides, not transmitted.
// Sparse wins when (1 + CountBits + K*IndexBits) < N.
void SerializeChangedBitListCompact(FBitWriter& Writer, const TBitArray<>& InBitList,
	const FTsRepChangedPropertyIndices& ChangedIndices)
{
	const int32 NumBits = InBitList.Num();

	if (NumBits <= 0)
	{
		return;
	}

	const int32 IndexBits = BitsNeededFor(NumBits - 1); // bits to encode a property index [0, N-1]
	const int32 CountBits = BitsNeededFor(NumBits);     // bits to encode changed count [0, N]
	// Cost: 1 mode bit + CountBits for count + K * IndexBits per index.
	const int32 SparseCost = 1 + CountBits + ChangedIndices.Num() * IndexBits;
	const int32 DenseCost = 1 + NumBits;
	const bool bUseSparse = SparseCost < DenseCost;
	INC_DWORD_STAT_BY(STAT_TsRep_ChangeMaskWireBits, bUseSparse ? SparseCost : DenseCost);

	Writer.WriteBit(bUseSparse ? 1u : 0u);

	if (bUseSparse)
	{
		INC_DWORD_STAT(STAT_TsRep_SparseChangeMasks);
		// Write count, then each index.
		checkf(ChangedIndices.Num() <= (1 << CountBits) - 1,
			TEXT("SerializeChangedBitListCompact: changed count %d overflows %d-bit count field (N=%d)"),
			ChangedIndices.Num(), CountBits, NumBits);
		uint32 Count = static_cast<uint32>(ChangedIndices.Num());
		Writer.SerializeBits(&Count, CountBits);
		for (const int32 Idx : ChangedIndices)
		{
			checkf(Idx >= 0 && Idx < NumBits,
				TEXT("SerializeChangedBitListCompact: index %d out of range [0, %d)"), Idx, NumBits);
			uint32 IdxVal = static_cast<uint32>(Idx);
			Writer.SerializeBits(&IdxVal, IndexBits);
		}
	}
	else
	{
		INC_DWORD_STAT(STAT_TsRep_DenseChangeMasks);
		// Dense: pack all N bits into bytes (existing format).
		const int32 NumBytes = FMath::DivideAndRoundUp(NumBits, 8);
		// AddNetType caps an archive at 255 properties, so its dense mask is at most 32 bytes.
		// The inline allocator preserves the exact wire representation without a heap allocation.
		TArray<uint8, TInlineAllocator<32>> PackedBytes;
		PackedBytes.Init(0, NumBytes);
		for (const int32 Idx : ChangedIndices)
		{
			PackedBytes[Idx >> 3] |= (1u << (Idx & 7));
		}
		Writer.SerializeBits(PackedBytes.GetData(), NumBits);
	}
}

// True when the reader sits at the end of a canonical payload: everything left is sub-byte padding
// and every padding bit is zero.
//
// Used to qualify the "empty delta" outcome. A zero mask only accounts for the leading bits of the
// payload; without this check, any longer payload whose first bits happen to decode to a zero mask -
// one written against a different property layout, or a damaged one - would be accepted as a
// well-formed empty delta and acknowledged, discarding whatever followed. Consumes the padding,
// which is fine because the caller is done reading either way.
bool IsAtCanonicalPayloadEnd(FBitReader& Reader)
{
	const int64 RemainingBits = Reader.GetNumBits() - Reader.GetPosBits();
	// A whole spare byte or more means real content follows the mask, not padding.
	if (RemainingBits < 0 || RemainingBits >= 8)
	{
		return false;
	}
	for (int64 BitIndex = 0; BitIndex < RemainingBits; ++BitIndex)
	{
		if (Reader.ReadBit() != 0)
		{
			return false;
		}
	}
	return !Reader.IsError();
}

// Returns false when the mask cannot be decoded from this payload. Every field here comes off the
// wire, so an out-of-range count/index means the payload was written against a different property
// layout (or is corrupt) — a recoverable network condition, not a broken local invariant. Report it
// and let the caller bail so the resend path engages; asserting here would crash the client on a
// mismatched or damaged packet.
bool DeserializeChangedBitListCompact(FBitReader& Reader, TBitArray<>& OutBitList, const int32 ExpectedNumBits)
{
	OutBitList.Init(false, ExpectedNumBits);
	if (ExpectedNumBits <= 0)
	{
		return true;
	}

	const bool bSparse = Reader.ReadBit() != 0;
	const int32 IndexBits = BitsNeededFor(ExpectedNumBits - 1);
	const int32 CountBits = BitsNeededFor(ExpectedNumBits);

	if (bSparse)
	{
		uint32 Count = 0;
		Reader.SerializeBits(&Count, CountBits);
		if (Reader.IsError() || static_cast<int32>(Count) > ExpectedNumBits)
		{
			UE_LOG(LogTsRep, Error, TEXT("DeserializeChangedBitListCompact: sparse count %u > NumBits %d (ReaderError=%s) — protocol mismatch or corrupt data."),
				Count, ExpectedNumBits, Reader.IsError() ? TEXT("true") : TEXT("false"));
			Reader.SetError();
			return false;
		}
		for (uint32 i = 0; i < Count; ++i)
		{
			uint32 Idx = 0;
			Reader.SerializeBits(&Idx, IndexBits);
			if (Reader.IsError() || static_cast<int32>(Idx) >= ExpectedNumBits)
			{
				UE_LOG(LogTsRep, Error, TEXT("DeserializeChangedBitListCompact: sparse index %u out of range [0, %d) (ReaderError=%s) — protocol mismatch or corrupt data."),
					Idx, ExpectedNumBits, Reader.IsError() ? TEXT("true") : TEXT("false"));
				Reader.SetError();
				return false;
			}
			OutBitList[static_cast<int32>(Idx)] = true;
		}
	}
	else
	{
		// Dense: read N bits.
		const int32 NumBytes = FMath::DivideAndRoundUp(ExpectedNumBits, 8);
		TArray<uint8> PackedBytes;
		PackedBytes.Init(0, NumBytes);
		Reader.SerializeBits(PackedBytes.GetData(), ExpectedNumBits);
		if (Reader.IsError())
		{
			UE_LOG(LogTsRep, Error, TEXT("DeserializeChangedBitListCompact: dense mask of %d bits does not fit the payload — protocol mismatch or corrupt data."),
				ExpectedNumBits);
			return false;
		}
		for (int32 Index = 0; Index < ExpectedNumBits; ++Index)
		{
			OutBitList[Index] = (PackedBytes[Index >> 3] & (1u << (Index & 7))) != 0;
		}
	}
	return true;
}

// This is the exact recipient predicate historically embedded in FTsRepArchive::Write. Both the
// legacy and prepared paths call this helper so runtime A/B switching cannot drift their behavior.
bool ShouldReplicatePropertyToRecipient(const FTsRepPropertyInfo& Property,
	const bool bApplyAutonomousReliable, const bool bIsReplayClient)
{
	return bIsReplayClient ||
		!((Property.LifetimeCondition == COND_AutonomousOnly && !bApplyAutonomousReliable) ||
		  (Property.LifetimeCondition == COND_SkipOwner && bApplyAutonomousReliable) ||
		  Property.LifetimeCondition == COND_Never ||
		  (Property.VisibleType == Visible_Owner && !bApplyAutonomousReliable) ||
		  (Property.VisibleType == Visible_NotOwner && bApplyAutonomousReliable));
}
} // namespace

DECLARE_CYCLE_STAT(TEXT("TsRepThread IsIdentical"), STAT_TsRepThread_IsIdentical, STATGROUP_TSREP);
DECLARE_CYCLE_STAT(TEXT("TsRepThread Push RepData"), STAT_TsRepThread_Push_RepData, STATGROUP_TSREP);
DECLARE_CYCLE_STAT(TEXT("TsRepThread GetStruct"), STAT_TsRepThread_GetStruct, STATGROUP_TSREP);
DECLARE_CYCLE_STAT(TEXT("TsRepThread GetString"), STAT_TsRepThread_GetString, STATGROUP_TSREP);

DECLARE_CYCLE_STAT(TEXT("TsRep Push"), STAT_TsRep_Push, STATGROUP_TSREP);
DECLARE_CYCLE_STAT(TEXT("TsRep Push Raw Struct"), STAT_TsRep_PushRawStruct, STATGROUP_TSREP);
DECLARE_CYCLE_STAT(TEXT("TsRep Read"), STAT_TsRep_Read, STATGROUP_TSREP);
DECLARE_CYCLE_STAT(TEXT("TsRep Write"), STAT_TsRep_Write, STATGROUP_TSREP);
DECLARE_CYCLE_STAT(TEXT("TsRep Mark Dirty"), STAT_TsRep_MarkDirty, STATGROUP_TSREP);
DECLARE_CYCLE_STAT(TEXT("TsRep Serialize"), STAT_TsRep_Serialize, STATGROUP_TSREP);
DECLARE_CYCLE_STAT(TEXT("TsRep OnRep"), STAT_TsRep_OnRep, STATGROUP_TSREP);
DECLARE_CYCLE_STAT(TEXT("TsRep InitChangedList"), STAT_TsRep_InitChangedList, STATGROUP_TSREP);
DECLARE_CYCLE_STAT(TEXT("TsRep InitChangedList0"), STAT_TsRep_InitChangedList0, STATGROUP_TSREP);
DECLARE_CYCLE_STAT(TEXT("TsRep InitChangedList1"), STAT_TsRep_InitChangedList1, STATGROUP_TSREP);
DECLARE_CYCLE_STAT(TEXT("TsRep InitChangedList2"), STAT_TsRep_InitChangedList2, STATGROUP_TSREP);
DECLARE_CYCLE_STAT(TEXT("TsRep InitChangedList3"), STAT_TsRep_InitChangedList3, STATGROUP_TSREP);
DECLARE_CYCLE_STAT(TEXT("TsRep GetPendingAckedCount"), STAT_TsRep_GetPendingAckedCount, STATGROUP_TSREP);
DECLARE_MEMORY_STAT( TEXT( "TsRepArchive Memory2" ), STAT_TsRepArchive_Memory2, STATGROUP_TSREP );
DECLARE_MEMORY_STAT( TEXT( "TsRepArchive Memory3" ), STAT_TsRepArchive_Memory3, STATGROUP_TSREP );
DECLARE_MEMORY_STAT( TEXT( "TsRepArchive Memory4" ), STAT_TsRepArchive_Memory4, STATGROUP_TSREP );
DECLARE_MEMORY_STAT( TEXT( "TsRepArchive Memory5" ), STAT_TsRepArchive_Memory5, STATGROUP_TSREP );
DECLARE_MEMORY_STAT( TEXT( "TsRepArchive Memory6" ), STAT_TsRepArchive_Memory6, STATGROUP_TSREP );
DECLARE_MEMORY_STAT( TEXT( "TsRepArchive Memory7" ), STAT_TsRepArchive_Memory7, STATGROUP_TSREP );
DECLARE_MEMORY_STAT( TEXT( "TsRepArchive Memory8" ), STAT_TsRepArchive_Memory8, STATGROUP_TSREP );
DECLARE_MEMORY_STAT( TEXT( "TsRepArchive Memory9" ), STAT_TsRepArchive_Memory9, STATGROUP_TSREP );
DECLARE_MEMORY_STAT( TEXT( "TsRepArchive Memory" ), STAT_TsRepArchive_Memory, STATGROUP_TSREP );


bool GIsTsRepThreadAlwaysPushEnabled = false;
FAutoConsoleVariableRef CVarIsTsRepThreadAlwaysPushEnabled(
	TEXT("tsrep.IsTsRepThreadAlwaysPushEnabled"),
	GIsTsRepThreadAlwaysPushEnabled,
	TEXT("If enabled, will always push without Compare Memory.")
);

bool GIsNpDebugEnabled = false;
FAutoConsoleVariableRef CVarIsNpDebugEnabled(
	TEXT("tsrep.IsNPDebugEnabled"),
	GIsNpDebugEnabled,
	TEXT("If enabled, will log LogTsRep.")
	);
bool GIsNpExtraDebugEnabled = false;
FAutoConsoleVariableRef CVarIsNpExtraDebugEnabled(
	TEXT("tsrep.IsNPExtraDebugEnabled"),
	GIsNpExtraDebugEnabled,
	TEXT("If enabled, will log LogTsRep more, for DebugCheck.")
	);
bool GIsDiffDebugEnabled = false;
FAutoConsoleVariableRef CVarIsDiffDebugEnabled(
	TEXT("tsrep.IsDiffDebugEnabled"),
	GIsDiffDebugEnabled,
	TEXT("If enabled, will log Diff relative infos, for DebugCheck.")
	);
bool GIsBandwidthOptimizationEnabled = true;
FAutoConsoleVariableRef CVarIsBandwidthOptimizationEnabled(
	TEXT("tsrep.IsBandwidthOptimizationEnabled"),
	GIsBandwidthOptimizationEnabled,
	TEXT("If enabled, will only send modified data buffer.")
	);
float GStructDataDeltaReplicateTimeout = 1.0f;
FAutoConsoleVariableRef CVarStructDataDeltaReplicateTimeout(
	TEXT("tsrep.StructDataDeltaReplicateTimeout"),
	GStructDataDeltaReplicateTimeout,
	TEXT("When reach this timeout value when sending delta data to client continuously, will send a full data to clients forcely.")
);
float GMaxValidArchiveTimeoutDelta = 10.0f;
FAutoConsoleVariableRef CVarMaxValidArchiveTimeoutDelta(
	TEXT("tsrep.MaxValidArchiveTimeoutDelta"),
	GMaxValidArchiveTimeoutDelta,
	TEXT("Use to Check if it's ok to remove this Archive from List when it's invalid.")
);
float GPropertyUpdateFrequency = 0.01f;
FAutoConsoleVariableRef CVarPropertyUpdateFrequency(
	TEXT("tsrep.PropertyUpdateFrequency"),
	GPropertyUpdateFrequency,
	TEXT("How often to update the change list, default 0.01 seconds, means 100 times per second.")
);
static float GAckTimeSecondsCheckingDelta = 2.0f;
static FAutoConsoleVariableRef CVarAckTimeSecondsCheckingDelta(
	TEXT("tsrep.AckTimeSecondsCheckingDelta"),
	GAckTimeSecondsCheckingDelta,
	TEXT("Every 5 seconds will check if there're any properties that are not acked, if so, send again.")
	);
static int32 GMaximumReliableResendCount = 5;
static FAutoConsoleVariableRef CVarMaximumReliableResendCount(
	TEXT("tsrep.MaximumReliableResendCount"),
	GMaximumReliableResendCount,
	TEXT("Limit the counter to this maximum value, if exceed, stop resend reliable variables.")
);
static float GDoubleDeltaTolerance = 0.0001f;
static FAutoConsoleVariableRef CVarDoubleDeltaTolerance(
	TEXT("tsrep.DoubleDeltaTolerance"),
	GDoubleDeltaTolerance,
	TEXT("Double to Float's delta less than this tolerance will be alowed and send as float.")
	);
static float GWriteFrameTimeLimitation = 0.05f;
static FAutoConsoleVariableRef CVarWriteFrameTimeLimitation(
	TEXT("tsrep.WriteFrameTimeLimitation"),
	GWriteFrameTimeLimitation,
	TEXT("Whenever the Write time accumulation overdue this value, stop writing data to replication system, wait for the next frame.")
	);
bool GNeedAckForInitializeEnabled = false;
FAutoConsoleVariableRef CVarNeedAckForInitializeEnabled(
	TEXT("tsrep.NeedAckForInitializeEnabled"),
	GNeedAckForInitializeEnabled,
	TEXT("If enabled, will need to ack for all properties that first time replicated.")
);
bool GAlwaysMarkedChangedWhenInitChangedList = false;
FAutoConsoleVariableRef CVarAlwaysMarkedChangedWhenInitChangedList(
	TEXT("tsrep.AlwaysMarkedChangedWhenInitChangedList"),
	GAlwaysMarkedChangedWhenInitChangedList,
	TEXT("If enabled, mark changed list true, when init changlist for a specific player.")
);
float GTsRepCachedBufferMaxDeltaTime = 0.5f;
FAutoConsoleVariableRef CVarTsRepCachedBufferMaxDeltaTime(
	TEXT("tsrep.TsRepCachedBufferMaxDeltaTime"),
	GTsRepCachedBufferMaxDeltaTime,
	TEXT("If delta time is overdue this value, will use current buffer.")
);
#if WITH_DEV_AUTOMATION_TESTS
FTsRepScalarApplyDelegate GTsRepScalarApplyDelegate;
FTsRepObjectReferenceResolverTestDelegate GTsRepObjectReferenceResolverTestDelegate;
#endif
bool GAvoidPushingIdenticalBufferDataEnabled = true;
FAutoConsoleVariableRef CVarAvoidPushingIdenticalBufferDataEnabled(
	TEXT("tsrep.AvoidPushingIdenticalBufferDataEnabled"),
	GAvoidPushingIdenticalBufferDataEnabled,
	TEXT("If enabled, will not push identical buffer data to the thread, only push when data is changed.")
);
bool GIsReplicationFrequencyLimitationEnabled = true;
FAutoConsoleVariableRef CVarIsReplicationFrequencyLimitationEnabled(
	TEXT("tsrep.IsReplicationFrequencyLimitationEnabled"),
	GIsReplicationFrequencyLimitationEnabled,
	TEXT("If enabled, will limit the replication frequency to GPropertyUpdateFrequency seconds.")
);
bool GIsLODDebugEnabled = false;
FAutoConsoleVariableRef CVarIsLODDebugEnabled(
	TEXT("tsrep.IsLODDebugEnabled"),
	GIsLODDebugEnabled,
	TEXT("If enabled, will log LOD skip and revert operations for debugging.")
);
bool GIsSendEverChangedPropertiesWhenNewlyAddedEnabled = true;
FAutoConsoleVariableRef CVarIsSendEverChangedPropertiesWhenNewlyAddedEnabled(
	TEXT("tsrep.IsSendEverChangedPropertiesWhenNewlyAddedEnabled"),
	GIsSendEverChangedPropertiesWhenNewlyAddedEnabled,
	TEXT("If enabled, will send properties that're not ever changed.")
);
float GIdenticalDataPushTimeoutDelta = 3.0f;
FAutoConsoleVariableRef CVarIdenticalDataPushTimeoutDelta(
	TEXT("tsrep.IdenticalDataPushTimeoutDelta"),
	GIdenticalDataPushTimeoutDelta,
	TEXT("How long to wait (in seconds) before allowing identical data to be pushed again.")
);

// Maximum buffer allocation size limit (approximately 100MB)
static constexpr SIZE_T kMaxBufferAllocationSize = 100 * 1024 * 1024;

// Default initial capacity for property maps
static constexpr int32 kDefaultPropertyCapacity = 8;

bool GIsDebugSpecificObjectNameEnabled = false;
FAutoConsoleVariableRef CVarIsDebugSpecificObjectNameEnabled(
	TEXT("tsrep.IsDebugSpecificObjectNameEnabled"),
	GIsDebugSpecificObjectNameEnabled,
	TEXT("We can Continue to Check GDebugSpecificObjectName only This Value Enabled.")
);

FString GDebugSpecificObjectName = TEXT("");
FAutoConsoleVariableRef CVarDebugSpecificObjectName(
	TEXT("tsrep.DebugSpecificObjectName"),
	GDebugSpecificObjectName,
	TEXT("Debug specific object name. When InObject->GetName() contains this string, will log a warning for debugging purposes.")
);

bool GIsDoCompareAlwaysEnabled = false;
FAutoConsoleVariableRef CVarIsDoCompareAlwaysEnabled(
	TEXT("tsrep.IsDoCompareAlwaysEnabled"),
	GIsDoCompareAlwaysEnabled,
	TEXT("Will always compare properties whether bNeedCompare true or false.")
);

void FTsRepReader::RecordReadFailure(const SIZE_T RequestedBytes)
{
	if (bReadError)
	{
		INC_DWORD_STAT(STAT_TsRepReader_SuppressedReadCascades);
#if WITH_DEV_AUTOMATION_TESTS
		++SuppressedReadCascadeCountForTest;
#endif
		return;
	}

	const int32 FailurePos = Pos;
	bReadError = true;
	// Preserve the established scalar-read contract: malformed and exactly
	// consumed readers are both exhausted/IsValid(), with HasReadError() as the
	// discriminator. Never advance beyond Size on a malformed read.
	Pos = static_cast<int32>(Size);
	INC_DWORD_STAT(STAT_TsRepReader_FirstReadErrors);
#if WITH_DEV_AUTOMATION_TESTS
	++FirstReadErrorCountForTest;
#endif

	// Logging is opt-in and happens only on the first transition for this reader.
	// The default-off policy prevents a remote packet stream from amplifying disk
	// and output-device work; the counters above remain available in stats captures.
	if (CVarTsRepReaderLogMalformedReads.GetValueOnAnyThread() != 0)
	{
		UE_LOG(LogTsRep, Warning,
			TEXT("FTsRepReader: rejected read of %llu byte(s) at Pos %d (Size %llu)"),
			static_cast<uint64>(RequestedBytes), FailurePos, static_cast<uint64>(Size));
	}
}

void FTsRepReader::SerializableNetData(ISerializableNetData& InPairData)
{
	if (UNLIKELY(bReadError))
	{
		RecordReadFailure(0);
		return;
	}
	InPairData.Read(*this);
}

FTsRepReader& FTsRepReader::operator<<(FTsRepNetGUIDPairData& Value)
{
	if (UNLIKELY(bReadError))
	{
		RecordReadFailure(0);
		return *this;
	}
	Value.Read(*this);
	return *this;
}

void* FTsRepReader::GetCurrentData() const
{
	return GetCurrentBuffer();
}

uint8* FTsRepReader::GetCurrentBuffer() const
{
	return static_cast<uint8*>(Buffer) + Pos;
}

void FTsRepReader::Jump(const int32 Count)
{
	if (UNLIKELY(bReadError))
	{
		RecordReadFailure(Count > 0 ? static_cast<SIZE_T>(Count) : 0);
		return;
	}

	const int64 NewPos = static_cast<int64>(Pos) + static_cast<int64>(Count);
	if (UNLIKELY(NewPos < 0 || static_cast<uint64>(NewPos) > static_cast<uint64>(Size)))
	{
		RecordReadFailure(Count > 0 ? static_cast<SIZE_T>(Count) : 0);
		return;
	}
	Pos = static_cast<int32>(NewPos);
}

void FTsRepReader::TrimTrailingBytes(const int32 Count)
{
	if (Count <= 0)
	{
		return;
	}
	// Never let the effective end drop below the current read position — clamping here keeps
	// GetSizeLeft() >= 0 and prevents any downstream reader from advancing past the trimmed end.
	if (static_cast<SIZE_T>(Count) >= static_cast<SIZE_T>(Size - Pos))
	{
		Size = Pos;
	}
	else
	{
		Size -= Count;
	}
}

void* FTsRepReader::FetchData()
{
	return FetchData(GetSizeLeft());
}

void* FTsRepReader::FetchData(const SIZE_T Count)
{
	if (UNLIKELY(bReadError))
	{
		RecordReadFailure(Count);
		return nullptr;
	}
	if (Count == 0)
	{
		return FMemory::Malloc(0);
	}
	if (UNLIKELY(!CanRead(Count)))
	{
		RecordReadFailure(Count);
		return nullptr;
	}

	void* NewBlock = FMemory::Malloc(Count);
	check(NewBlock && FMemory::GetAllocSize(NewBlock) >= Count);
	FMemory::Memcpy(NewBlock, static_cast<uint8*>(Buffer) + Pos, Count);
	Pos += Count;
	return NewBlock;
}

void FTsRepReader::ReadBytes(void* OutData, const SIZE_T Count)
{
	if (UNLIKELY(bReadError))
	{
		if (OutData != nullptr && Count > 0)
		{
			FMemory::Memzero(OutData, Count);
		}
		RecordReadFailure(Count);
		return;
	}
	if (Count == 0)
	{
		return;
	}
	if (UNLIKELY(OutData == nullptr || !CanRead(Count)))
	{
		// A caller-provided destination remains deterministic, but no bytes from a
		// malformed packet are exposed and the cursor never advances past Size.
		if (OutData != nullptr)
		{
			FMemory::Memzero(OutData, Count);
		}
		RecordReadFailure(Count);
		return;
	}
	FMemory::Memcpy(OutData, static_cast<uint8*>(Buffer) + Pos, Count);
	Pos += Count;
}

SIZE_T FTsRepReader::GetSizeLeft() const
{
	Ensure(Size >= Pos);
	return Size >= Pos ? Size - Pos : 0;
}

bool FTsRepReader::IsValid() const
{
	return Size >= Pos;
}

void FTsRepWriter::Clear()
{
	Reset();
	if (HeapBuffer)
	{
		DEC_MEMORY_STAT_BY(STAT_TsRepArchive_Memory2, FMemory::GetAllocSize(HeapBuffer))
		FMemory::Free(HeapBuffer);
		HeapBuffer = nullptr;
	}
	Capacity = 0;
	TempScriptArray.Empty();
}

SIZE_T FTsRepPropertyInfo::GetDataSize() const
{
	return DataSize;
}

SIZE_T FTsRepPropertyInfo::GetSerializedDataSize() const
{
	// check(SerializedDataSize <= DataSize || Type == NS_String) // Special for String.
	return SerializedDataSize;
}

void FTsRepPropertyInfo::SetSerializedDataSize(const SIZE_T InDataSize)
{
	if (GIsDiffDebugEnabled && SerializedDataSize != InDataSize)
		UE_LOG(LogTsRep, Warning, TEXT("%s: Key[%s] SerializedDataSize[%zu -> %zu]."),
		   ANSI_TO_TCHAR(__FUNCTION__),
		   *Key,
		   SerializedDataSize,
		   InDataSize);

	SerializedDataSize = InDataSize;

	// check((Type != NS_BigInt && Type != NS_BigUInt) || SerializedDataSize == sizeof(int64));
	// check(SerializedDataSize == 0 || Data)
	// check(SerializedDataSize <= DataSize || Type == NS_String) // Special for String.
}

uint8* FTsRepCachedBufferInfo::GetCachedFrameData(int32& OutDataSize)
{
	check(IsRunningDedicatedServer())
	if (LastFrameCachedBuffer.Num() > 0 || FPlatformTime::Seconds() - LastFlushTimeSeconds < GTsRepCachedBufferMaxDeltaTime)
	{
		OutDataSize = LastFrameCachedBuffer.Num();
		return LastFrameCachedBuffer.GetData();
	}
	OutDataSize = ThisFrameCachedBuffer.Num();
	return  ThisFrameCachedBuffer.GetData();
}

bool FTsRepWriter::IsEqual(const void* InOtherData, SIZE_T InOtherDataSize) const
{
	if (GetDataSize() == InOtherDataSize)
	{
		if (FMemory::Memcmp(GetBuffer(), InOtherData, InOtherDataSize) == 0)
		{
			return true;
		}
	}
	return false;
}

bool FTsRepWriter::IsEqualWithSuffix(const void* PrefixData, const SIZE_T PrefixSize, const void* SuffixData, const SIZE_T SuffixSize) const
{
	if (GetDataSize() != PrefixSize + SuffixSize)
	{
		return false;
	}
	if (PrefixSize > 0 && FMemory::Memcmp(GetBuffer(), PrefixData, PrefixSize) != 0)
	{
		return false;
	}
	return SuffixSize == 0 ||
		FMemory::Memcmp(static_cast<const uint8*>(GetBuffer()) + PrefixSize, SuffixData, SuffixSize) == 0;
}

void FTsRepWriter::Reset()
{
	// Destruct all non-trivially-copyable objects in reverse order
	if (PlacedObjects.Num() > 0)
	{
		for (int32 i = PlacedObjects.Num() - 1; i >= 0; --i)
		{
			const auto& Placement = PlacedObjects[i];
			void* ObjectPtr = GetBuffer() + Placement.Position;
			Placement.Destructor(ObjectPtr);
		}
	}
	PlacedObjects.Empty();
	Pos = 0;
	BitBuffer = 0;
	BitPos = 0;
	bOverflowed = false;
}

FTsRepWriter& FTsRepWriter::CopyFrom(const void* InOtherData, const SIZE_T InOtherDataSize)
{
	if (InOtherDataSize == 0 || bOverflowed) return *this;
	if (InOtherDataSize > Capacity - Pos)
	{
		ExpandBuffer(InOtherDataSize);
		if (bOverflowed) return *this;
	}
	FMemory::Memcpy(GetBuffer() + Pos, InOtherData, InOtherDataSize);
	Pos += InOtherDataSize;
	return *this;
}

void* FTsRepWriter::GetData() const
{
	return GetBuffer();
}

void* FTsRepWriter::GetData(const SIZE_T InPosition) const
{
	return GetBuffer() + InPosition;
}

void* FTsRepWriter::GetClonedData() const
{
	void* NewBlock = FMemory::Malloc(GetDataSize());
	if (Pos > 0) FMemory::Memcpy(NewBlock, GetBuffer(), Pos);
	return NewBlock;
}

SIZE_T FTsRepWriter::GetDataSize() const
{
	return Pos;
}

void FTsRepWriter::SaveToFile(const FString& InFileName, const FString& InFileExt) const
{
	const FDateTime Now = FDateTime::Now();
	const FString DateTimeString = Now.ToString(TEXT("%Y%m%d_%H%M%s"));
	const FString Filename = FPaths::ProjectSavedDir() / TEXT("Profiling") / TEXT("Rep") / FString::Printf(TEXT("%s_%s.%s"), *InFileName, *DateTimeString, *InFileExt);
	FFileHelper::SaveArrayToFile(TArrayView<const uint8>(GetBuffer(), GetDataSize()), *Filename);
}

void* FTsRepWriter::ExpandBuffer(const SIZE_T InSizeToExpand)
{
	// The original growth policy capped writes at half the allocation limit.
	// Validate before either the addition or the doubling can wrap.
	if (bOverflowed) return GetBuffer();
	if (InSizeToExpand >= kMaxBufferAllocationSize / 2 - SIZE_T(Pos))
	{
		if (!bOverflowed)
		{
			UE_LOG(LogTsRep, Error,
				TEXT("FTsRepWriter overflow: refusing to grow buffer. Pos=%d, InSizeToExpand=%llu. Further writes will be dropped until Reset()."),
				Pos, static_cast<uint64>(InSizeToExpand));

			// Dump the C++ call stack so we can see WHICH serialization path triggered the
			// overflow (only on the first occurrence, to avoid log spam).
			{
				ANSICHAR StackTrace[8192];
				StackTrace[0] = '\0';
				FPlatformStackWalk::StackWalkAndDump(StackTrace, sizeof(StackTrace), /*IgnoreCount*/ 1);
				UE_LOG(LogTsRep, Error, TEXT("FTsRepWriter overflow C++ callstack:\n%s"), ANSI_TO_TCHAR(StackTrace));
			}

			// If the overflow originated from a Blueprint/script serialization path, this names
			// the script frame; it is empty for pure native call paths.
			const FString ScriptStack = FFrame::GetScriptCallstack();
			if (!ScriptStack.IsEmpty())
			{
				UE_LOG(LogTsRep, Error, TEXT("FTsRepWriter overflow script callstack:\n%s"), *ScriptStack);
			}
		}
		bOverflowed = true;
		return GetBuffer();
	}

	const SIZE_T Required = Pos + InSizeToExpand;
	if (Required <= sizeof(InlineBytes))
	{
		Capacity = sizeof(InlineBytes);
		return InlineBytes;
	}
	// Placement records are offsets. Relocate the bytes once and leave
	// destructors to Reset, including when the first allocation spills inline data.
	const SIZE_T NewCapacity = FMath::Min(kMaxBufferAllocationSize / 2 - 1, Required * 2);
	if (HeapBuffer)
	{
		DEC_MEMORY_STAT_BY(STAT_TsRepArchive_Memory2, FMemory::GetAllocSize(HeapBuffer))
		HeapBuffer = static_cast<uint8*>(FMemory::Realloc(HeapBuffer, NewCapacity));
	}
	else
	{
		HeapBuffer = static_cast<uint8*>(FMemory::Malloc(NewCapacity));
		if (Pos > 0) FMemory::Memcpy(HeapBuffer, InlineBytes, Pos);
	}
	Capacity = NewCapacity;
	INC_MEMORY_STAT_BY(STAT_TsRepArchive_Memory2, FMemory::GetAllocSize(HeapBuffer))
	return HeapBuffer;
}

void FTsRepWriter::WriteBit(bool bValue)
{
	// Set the bit in the current bit buffer
	if (bValue)
	{
		BitBuffer |= (1 << BitPos);
	}

	// Move to next bit position
	BitPos++;

	// If we've filled 8 bits, flush the byte to the buffer
	if (BitPos >= 8)
	{
		FlushBits();
	}
}

void FTsRepWriter::FlushBits()
{
	// Only flush if we have bits to write
	if (BitPos > 0)
	{
		// Write the current bit buffer to the main buffer
		*this << BitBuffer;

		// Reset bit buffer and position
		BitBuffer = 0;
		BitPos = 0;
	}
}

bool FTsRepCachedBufferInfo::IsTimeout() const
{
	return FPlatformTime::Seconds() - LastCachedTimeSeconds > GStructDataDeltaReplicateTimeout;
}

FTsRepArchive::~FTsRepArchive()
{
	// Member destructors release every property buffer. Do not advance the shared schema epoch here:
	// an archive copy may share the token, and destroying that copy is not a schema mutation.
}


FTsRepArchive::FTsRepArchive()
	: WireSchemaEpoch(MakeShared<FTsRepWireSchemaEpoch, ESPMode::ThreadSafe>())
{
	Clear();
	LastActiveTime = FPlatformTime::Seconds();
}

void FTsRepArchive::Clear()
{
	if (PropertiesMap.Num() > 0)
	{
		InvalidateWireSchema();
	}
	LastCheckAckedTime = 0;
	DataBitsSent = 0;
	DataBitsReceived.Empty();
	LastPushedToObjectTimeList.Empty();
	ChangedList.Empty();
	bJustPushed = false;
	EverChangedBitList.Empty();
	HashAcked.Empty();
	PropertiesMap.Empty();
	PropertyKeyCache.Empty();
	PendingPropertyValues.Empty();

	// Invalidate cached fingerprint
	PropertiesFingerprint = 0;
	bPropertiesFingerprintDirty = true;
	WireSchemaFingerprint = 0;
	bWireSchemaFingerprintDirty = true;
}

void FTsRepArchive::InvalidateWireSchema()
{
	if (!WireSchemaEpoch.IsValid())
	{
		WireSchemaEpoch = MakeShared<FTsRepWireSchemaEpoch, ESPMode::ThreadSafe>();
		return;
	}
	WireSchemaEpoch->Advance();
}

void FTsRepArchive::ClearPropertyMapMemory()
{
	for (auto& Item : PropertiesMap)
	{
		Item.Clear();
	}
	PropertyKeyCache.Empty();
}

bool FTsRepArchive::SerializeDataToObject(void* InData, const uint32 DataSize, UObject* InObject)
{
	// Forward to the debug-aware overload and discard the trace.
	FString DiscardedDebugInfo;
	return SerializeDataToObject(InData, DataSize, InObject, DiscardedDebugInfo);
}

bool FTsRepArchive::SerializeDataToObject(void* InData, const uint32 DataSize, UObject* InObject, FString& OutDebugInfo, bool bEnableDebug, ETsRepApplyOutcome* OutOutcome)
{
	OutDebugInfo.Reset();
	// Default to the failure outcome. NoChangedProperties is the one outcome that makes this function
	// return success, so it must only ever be reached by an explicit, validated classification in
	// SerializeFromReader - never by falling through. In particular a zero-length payload skips the
	// block below entirely and returns false, so it has to report DecodeFailed to stay consistent
	// with that return value (RawDataSizeIsZeroOrNegative on the caller's side).
	ETsRepApplyOutcome Outcome = ETsRepApplyOutcome::DecodeFailed;
	ON_SCOPE_EXIT
	{
		if (OutOutcome)
		{
			*OutOutcome = Outcome;
		}
	};
	if (DataSize > 0)
	{
#if !UE_BUILD_SHIPPING
		// Check if we should debug this specific object
		if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && InObject && InObject->GetName().Contains(GDebugSpecificObjectName))
		{
			UE_LOG(LogTsRep, Warning, TEXT("%s Debug: Processing object '%s' that contains debug string '%s', Object: %s"),
				ANSI_TO_TCHAR(__FUNCTION__),
				*InObject->GetName(), *GDebugSpecificObjectName, *InObject->GetName());
		}
#endif
		bool bReadSomething;
		// Use the custom reader so that, when debug capture is on, the full per-property
		// deserialization trace is recorded in TsThreadReader.DebugInfo.
		FTsRepBitReader TsThreadReader(static_cast<uint8*>(InData), DataSize * 8, bEnableDebug);
		SerializeFromReader(TsThreadReader, InObject, bReadSomething, Outcome);
		// Hand the captured trace back to the caller regardless of the read outcome.
		OutDebugInfo = TsThreadReader.DebugInfo;
		if (bReadSomething)
		{
			if (TsThreadReader.HasDebugInfo() && TsThreadReader.DebugInfo.Len() > 0)
			{
				UE_LOG(LogTsRep, Log, TEXT("%s: SerializeFromReader debug trace for Object[%s]:\n%s"),
					ANSI_TO_TCHAR(__FUNCTION__),
					InObject ? *InObject->GetName() : TEXT("<null>"),
					*TsThreadReader.DebugInfo);
			}
			// Deliberately still true when Outcome is AppliedWithDeferredReferences. The payload was
			// decoded and consumed; only the reference target is missing. Returning false here would
			// skip ProcessObjDataAcknowledgement, and that is precisely the code that notices the
			// deferred property never acked (HasAllReliableSync) and asks the server to rebuild the
			// object's reliable state - so "failing" the packet would disable its own recovery.
			// Callers wanting to distinguish the two pass OutOutcome.
			return true;
		}

		if (Outcome == ETsRepApplyOutcome::NoChangedProperties)
		{
			// The mask decoded cleanly and selected no properties, so there was nothing to apply.
			// Consumed successfully - do not log an error and do not let the caller request a resend.
			// A resend cannot conjure data that the sender never had; when this was treated as a
			// failure the client's Msg_NetGUIDNotAck made the server regenerate the identical empty
			// packet, looping until the retry budget ran out and the object stayed desynced.
			if (GIsNpDebugEnabled)
			{
				UE_LOG(LogTsRep, Verbose, TEXT("%s: Empty delta for Object[%s] (no property selected). Treated as a no-op."),
					ANSI_TO_TCHAR(__FUNCTION__),
					InObject ? *InObject->GetName() : TEXT("<null>"));
			}
			return true;
		}

		const int32 PreviewBytes = FMath::Clamp(static_cast<int32>(DataSize), 0, 24);
		FString RawDataHexPreview;
		RawDataHexPreview.Reserve(PreviewBytes * 3);
		for (int32 Index = 0; Index < PreviewBytes; ++Index)
		{
			RawDataHexPreview += FString::Printf(TEXT("%02X"), static_cast<uint8*>(InData)[Index]);
			if (Index + 1 < PreviewBytes)
			{
				RawDataHexPreview += TEXT(" ");
			}
		}
		if (RawDataHexPreview.IsEmpty())
		{
			RawDataHexPreview = TEXT("<empty>");
		}

		UE_LOG(LogTsRep, Error,
			TEXT("%s: SerializeFromReader applied no property. Object[Name=%s, Class=%s, Path=%s, Outer=%s]. Archive[PropertiesCount=%d, PropertiesHash=%s]. Reader[PosBits=%lld, NumBits=%lld, IsError=%s]. Data[Size=%u, HexPreview(First24B)=%s]. DebugTrace:\n%s"),
			ANSI_TO_TCHAR(__FUNCTION__),
			InObject ? *InObject->GetName() : TEXT("<null>"),
			InObject && InObject->GetClass() ? *InObject->GetClass()->GetName() : TEXT("<null>"),
			InObject ? *InObject->GetPathName() : TEXT("<null>"),
			InObject && InObject->GetOuter() ? *InObject->GetOuter()->GetPathName() : TEXT("<null>"),
			GetPropertiesCount(),
			*CalculatePropertiesHash(),
			TsThreadReader.GetPosBits(),
			TsThreadReader.GetNumBits(),
			TsThreadReader.IsError() ? TEXT("true") : TEXT("false"),
			DataSize,
			*RawDataHexPreview,
			TsThreadReader.HasDebugInfo() ? *TsThreadReader.DebugInfo : TEXT("<disabled>"));
	}
	return false;
}

bool FTsRepArchive::SerializeFromRawData(void* InData, const uint32 DataSize)
{
	check(!IsRunningDedicatedServer())
	return GEngine->GameViewport != nullptr ? SerializeDataToObject(InData, DataSize, GEngine->GameViewport->GetGameInstance()) : false;
}

bool FTsRepArchive::InitChangedList(const uint64 UniquePlayerId)
{
	check(IsRunningDedicatedServer())
	SCOPE_CYCLE_COUNTER(STAT_TsRep_InitChangedList);
	if (PropertiesMap.Num() == 0)
	{
		UE_LOG(LogTsRep, Verbose, TEXT("InitChangedList deferred: archive has no registered properties. Player[%llu]."), UniquePlayerId);
		return false;
	}
	if (DataBitsSent == 0)
	{
		SCOPE_CYCLE_COUNTER(STAT_TsRep_InitChangedList0);
	}
	ChangedList.FindOrAdd(UniquePlayerId).Empty(PropertiesMap.Num());
	HashAcked.FindOrAdd(UniquePlayerId) = false;
	SCOPE_CYCLE_COUNTER(STAT_TsRep_InitChangedList1);
	for (int32 Index = 0; Index < PropertiesMap.Num(); ++Index)
	{
		SCOPE_CYCLE_COUNTER(STAT_TsRep_InitChangedList2);
		bool bChanged = EverChangedBitList.Num() > Index ? EverChangedBitList[Index] : false;
		if (GAlwaysMarkedChangedWhenInitChangedList)
		{
			// If enabled,
			// will send this property whether it's changed or not,
			// will send its default value,
			// For example 0 for number properties.
			bChanged = true;
		}
		ChangedList[UniquePlayerId].Add(bChanged);
		SCOPE_CYCLE_COUNTER(STAT_TsRep_InitChangedList3);
	}
	if (GIsNpDebugEnabled)
	{
		UE_LOG(LogTsRep, Log, TEXT("%s : Changed list reset."),
			ANSI_TO_TCHAR(__FUNCTION__));
	}
	return true;
}

void FTsRepArchive::MarkChanged(const int32 Index)
{
	if (!IsRunningDedicatedServer())
	{
		// Do not need to Mark changed on the Client
		return;
	}
	if (!IsValid())
	{
		// Only Mark not change when Packet sent.
		return;
	}
	MarkEverChanged(Index);
	// Mark Changed for whole.
	bJustPushed = true;
	// Mark Changed for Specific Player.
	for (auto& Pair : ChangedList)
	{
		FChangeListData& List = Pair.Value;
		while (List.Num() <= Index)
		{
			List.Add(true);
		}
		List.Set(Index, true);
		List.bJustPushed = true;
	}
	if (GIsNpDebugEnabled)
	{
		UE_LOG(LogTsRep, Log, TEXT("%s : Properties[%s] marked as Changed."),
			ANSI_TO_TCHAR(__FUNCTION__),
			*GetKey(Index));
	}
}

void FTsRepArchive::MarkEverChanged(const int32 Index)
{
	// If ever changed, cached it.
	// For we should send all ever changed value to player if some networking errors happened.
	while (EverChangedBitList.Num() <= Index)
	{
		EverChangedBitList.Add(false);
	}
	// !bChanged also marked as Ever Changed.
	EverChangedBitList[Index] = true;
}

// Returns the minimum number of bits required to represent Value (minimum 1).
inline int32 CountBits(uint64 Value)
{
	if (Value == 0) return 1;
	// FPlatformMath::CountLeadingZeros64 is available on all UE platforms.
	return 64 - static_cast<int32>(FPlatformMath::CountLeadingZeros64(Value));
}

FTsRepPropertyInfo::FTsRepPropertyInfo()
	: Type(NS_None)
	, bUniversal(false)
	, ReliableType(Reliable_None)
	, LifetimeCondition(COND_None)
	, VisibleType(Visible_All)
	, Data(nullptr)
	, DataSize(0)
	, SerializedDataSize(0)
{
}

FTsRepPropertyInfo::FTsRepPropertyInfo(const FTsRepPropertyInfo& Other)
	: Key(Other.Key)
	, Type(Other.Type)
	, bUniversal(Other.bUniversal)
	, ReliableType(Other.ReliableType)
	, LifetimeCondition(Other.LifetimeCondition)
	, VisibleType(Other.VisibleType)
	, Data(nullptr)
	, Index(Other.Index)
	, DataSize(0)
	, SerializedDataSize(0)
{
	CopyBufferFrom(Other);
}

FTsRepPropertyInfo::FTsRepPropertyInfo(FTsRepPropertyInfo&& Other) noexcept
	: Key(MoveTemp(Other.Key))
	, Type(Other.Type)
	, bUniversal(Other.bUniversal)
	, ReliableType(Other.ReliableType)
	, LifetimeCondition(Other.LifetimeCondition)
	, VisibleType(Other.VisibleType)
	, Data(Other.Data)
	, Index(Other.Index)
	, DataSize(Other.DataSize)
	, SerializedDataSize(Other.SerializedDataSize)
{
	// check((Type != NS_BigInt && Type != NS_BigUInt) || SerializedDataSize == sizeof(int64));
	Other.Data = nullptr;
	Other.DataSize = 0;
	Other.SerializedDataSize = 0;
	Other.Type = NS_None;
	Other.bUniversal = false;
	Other.ReliableType = Reliable_None;
	Other.LifetimeCondition = COND_None;
	Other.VisibleType = Visible_All;
}

FTsRepPropertyInfo& FTsRepPropertyInfo::operator=(const FTsRepPropertyInfo& Other)
{
	if (this != &Other)
	{
		Clear();
		Key = Other.Key;
		Type = Other.Type;
		bUniversal = Other.bUniversal;
		ReliableType = Other.ReliableType;
		LifetimeCondition = Other.LifetimeCondition;
		VisibleType = Other.VisibleType;
		Index = Other.Index;
		CopyBufferFrom(Other);
	}
	return *this;
}

FTsRepPropertyInfo& FTsRepPropertyInfo::operator=(FTsRepPropertyInfo&& Other) noexcept
{
	if (this != &Other)
	{
		Clear();
		Key = MoveTemp(Other.Key);
		Type = Other.Type;
		bUniversal = Other.bUniversal;
		ReliableType = Other.ReliableType;
		LifetimeCondition = Other.LifetimeCondition;
		VisibleType = Other.VisibleType;
		Index = Other.Index;
		Data = Other.Data;
		DataSize = Other.DataSize;
		SerializedDataSize = Other.SerializedDataSize;

		// check((Type != NS_BigInt && Type != NS_BigUInt) || SerializedDataSize == sizeof(int64));

		Other.Data = nullptr;
		Other.DataSize = 0;
		Other.SerializedDataSize = 0;
		Other.Type = NS_None;
		Other.bUniversal = false;
		Other.ReliableType = Reliable_None;
		Other.LifetimeCondition = COND_None;
		Other.VisibleType = Visible_All;
	}
	return *this;
}

void FTsRepPropertyInfo::CopyBufferFrom(const FTsRepPropertyInfo& Other)
{
	check(!Data);

	SerializedDataSize = Other.SerializedDataSize;

	// check((Type != NS_BigInt && Type != NS_BigUInt) || SerializedDataSize == sizeof(int64));

	if (Other.Data == nullptr)
	{
		return;
	}

	if (Other.Type == NS_String)
	{
		// The property owns its character storage. A copy must survive a
		// subsequent write or destruction of the source archive.
		*GetValuePtr<FString>() = *static_cast<const FString*>(Other.Data);
		SerializedDataSize = Other.SerializedDataSize;
		return;
	}

	const SIZE_T SourceSize = Other.DataSize > 0 ? Other.DataSize : Other.SerializedDataSize;
	if (SourceSize == 0)
	{
		return;
	}

	void* Dest = SetAndReturnBufferValuePtr(SourceSize);
	check(Dest);
	FMemory::Memcpy(Dest, Other.Data, SourceSize);

	SerializedDataSize = Other.SerializedDataSize > 0 ? Other.SerializedDataSize : SourceSize;

	// check((Type != NS_BigInt && Type != NS_BigUInt) || SerializedDataSize == sizeof(int64));
}

void FTsRepPropertyInfo::Clear()
{
	if (Data)
	{
		if (Type == NS_String)
		{
			static_cast<FString*>(Data)->~FString();
		}
		FMemory::Free(Data);
	}
	Data = nullptr;
	DataSize = 0;
	SerializedDataSize = 0;
}

FTsRepPropertyInfo::~FTsRepPropertyInfo()
{
	Clear();
}

void FTsRepPropertyInfo::Init(const FString& InKey, ETsNetSerializationParamType InType, bool bInUniversal, ETsRepReliableType InReliableType, ELifetimeCondition InLifetimeCondition, ETsRepVisibleType InVisibleType)
{
	Key = InKey;
	Type = InType;
	bUniversal = bInUniversal;
	ReliableType = InReliableType;
	LifetimeCondition = InLifetimeCondition;
	VisibleType = InVisibleType;
}

void* FTsRepPropertyInfo::SetAndReturnBufferValuePtr(const SIZE_T InDataSize)
{
	if (Type == NS_String)
	{
		// Never resize an owning FString as an untyped byte array.
		return InDataSize == sizeof(FString) ? GetValuePtr<FString>() : nullptr;
	}
	if (Data == nullptr || DataSize != InDataSize)
	{
		FTsRepWriter TsRepWriter;
		// Retain old Buffer.
		TsRepWriter.CopyFrom(Data, DataSize);

		if (GIsDiffDebugEnabled && SerializedDataSize != InDataSize)
			UE_LOG(LogTsRep, Warning, TEXT("%s: Key[%s] SerializedDataSize[%zu -> %zu]."),
				   ANSI_TO_TCHAR(__FUNCTION__),
				   *Key,
				   SerializedDataSize,
				   InDataSize);

		Clear();

		Data = FMemory::Malloc(InDataSize);
		DataSize = FMemory::GetAllocSize(Data);
		FMemory::Memzero(Data, DataSize);
		// checkf((Type != NS_BigInt && Type != NS_BigUInt) || InDataSize == sizeof(int64), TEXT("%s,%d,%d"), *Key, DataSize, InDataSize);
		SerializedDataSize = InDataSize;
		checkf(Type != NS_Vector || DataSize >= sizeof(FVector), TEXT("%s,%zu,%zu"), *Key, DataSize, SerializedDataSize);

		check(InDataSize <= DataSize)

		// Restore old Buffer.
		FMemory::Memcpy(Data, TsRepWriter.GetData(), FMath::Min(TsRepWriter.GetDataSize(), InDataSize));
	}
	return Data;
}

void FTsRepPropertyInfo::SetBufferValue(const void* InData, const SIZE_T InDataSize)
{
	if (Type == NS_String)
	{
		if (InData && InDataSize == sizeof(FString))
		{
			*GetValuePtr<FString>() = *static_cast<const FString*>(InData);
			SerializedDataSize = InDataSize;
		}
		return;
	}
	FMemory::Memcpy(SetAndReturnBufferValuePtr(InDataSize), InData, InDataSize);
	SerializedDataSize = InDataSize;
}

template <class T>
T* FTsRepPropertyInfo::GetValuePtr()
{
	if (Data == nullptr)
	{
		Data = FMemory::Malloc(sizeof(T));
		SerializedDataSize = DataSize = FMemory::GetAllocSize(Data);
		SerializedDataSize = FTsRepArchive::IsFixedSizeType(Type) ? sizeof(T) : DataSize;
		FMemory::Memzero(Data, DataSize);
		if constexpr (std::is_same_v<T, FString>)
		{
			new (Data) FString();
			DataSize = sizeof(FString);
		}
		// checkf((Type != NS_BigInt && Type != NS_BigUInt) || sizeof(T) == sizeof(int64), TEXT("%s,%d,%d"), *Key, sizeof(T), SerializedDataSize);
		checkf(Type != NS_Vector || sizeof(T) == sizeof(FVector), TEXT("%s,%zu,%zu"), *Key, sizeof(T), SerializedDataSize);
	}
	return static_cast<T*>(Data);
}

template<class T>
FTsRepPropertyInfo* FTsRepArchive::PushT(const FString& Key, const T& Value)
{
	LastActiveTime = FPlatformTime::Seconds();
	// AddNetType guarantees unique keys. Reuse the same lookup for policy,
	// comparison, dirty bits and the caller's serialized-size update.
	const int32 Index = GetPropertyIndex(Key);
	if (Index == INDEX_NONE)
	{
		// Cache the value for later retry when type becomes available
		FCachedPropertyValue CachedValue;
		CachedValue.Key = Key;
		CachedValue.Type = NS_None; // Will be determined when retrying
		CachedValue.CachedTime = FPlatformTime::Seconds();
		if constexpr (std::is_same_v<T, FString>)
		{
			// Registration can happen after the source string has gone away.
			CachedValue.StringValue = Value;
		}
		else
		{
			static_assert(std::is_trivially_copyable_v<T>);
			CachedValue.Data.SetNumUninitialized(sizeof(T));
			FMemory::Memcpy(CachedValue.Data.GetData(), &Value, sizeof(T));
		}

		// Remove old cached value with same key if exists
		for (int32 i = PendingPropertyValues.Num() - 1; i >= 0; --i)
		{
			if (PendingPropertyValues[i].Key == Key)
			{
				PendingPropertyValues.RemoveAt(i);
				break;
			}
		}

		PendingPropertyValues.Add(MoveTemp(CachedValue));

		// if (GIsNpDebugEnabled)
		{
			UE_LOG(LogTsRep, Log, TEXT("%s: Cached value for Key[%s] due to missing NetType. Total cached: %d"),
				ANSI_TO_TCHAR(__FUNCTION__), *Key, PendingPropertyValues.Num());
		}

		return nullptr;
	}
	FTsRepPropertyInfo& Property = PropertiesMap[Index];
	const bool bMatchesType =
		(std::is_same_v<T, FTsRepNumberData> && Property.Type == NS_Number) ||
		(std::is_same_v<T, int64> && (Property.Type == NS_BigInt || Property.Type == NS_BigUInt)) ||
		(std::is_same_v<T, uint64> && Property.Type == NS_Object) ||
		(std::is_same_v<T, bool> && Property.Type == NS_Bool) ||
		(std::is_same_v<T, FString> && Property.Type == NS_String);
	if (!bMatchesType || Property.LifetimeCondition == COND_Never)
	{
		return nullptr;
	}
	SCOPE_CYCLE_COUNTER(STAT_TsRep_Push);
	T* Stored = Property.GetValuePtr<T>();
	if (Property.ReliableType == ETsRepReliableType::Reliable_Always || *Stored != Value ||
		!EverChangedBitList.IsValidIndex(Index) || !EverChangedBitList[Index] || !GIsBandwidthOptimizationEnabled)
	{
		MarkChanged(Index);
		*Stored = Value;
		return &Property;
	}
	return nullptr;
}

template <class T>
T* FTsRepArchive::GetPtrT(const FString& Key)
{
	if (auto FoundProp = PropertiesMap.FindByPredicate([&](const FTsRepPropertyInfo& Pair) { return Pair.Key == Key; }))
	{
		return FoundProp->template GetValuePtr<T>();
	}
	return nullptr;
}

void* FTsRepArchive::GetBufferValue(const FString& Key)
{
	SIZE_T OutDataSize;
	return GetBufferValue(Key, OutDataSize);
}

void* FTsRepArchive::GetBufferValue(const FString& Key, SIZE_T& OutDataSize)
{
	if (auto FoundProp = PropertiesMap.FindByPredicate([&](const FTsRepPropertyInfo& Pair) { return Pair.Key == Key; }))
	{
		OutDataSize = FoundProp->GetDataSize();
		return !!OutDataSize ? FoundProp->SetAndReturnBufferValuePtr(OutDataSize) : nullptr;
	}
	return nullptr;
}

double RoundToDecimalPlaces(double Value, int32 DecimalPlaces)
{
	double Scale = std::pow(10.0, DecimalPlaces);
	return std::round(Value * Scale) / Scale;
}

int32 GetNumberTypeActualSize(FTsRepNumberData& OutNumberData)
{
	const double ValueDouble = OutNumberData.DoubleValue;
	int32 ActualValueSize = sizeof(double);

	// Choose by wire cost, including the size header on variable-width integers.
	// Zero is intentionally treated as int8 so the common default-value case stays at a 1-byte payload.
	if (ValueDouble == 0.0)
	{
		OutNumberData.Type = Tn_Int8;
		ActualValueSize = sizeof(int8);
		const uint16 TotalDataSize = sizeof(ETsRepNumberDataType) + ActualValueSize;
		return TotalDataSize;
	}

	// Fast integer check: cast to uint64 and compare back without floating-point rounding.
	if (ValueDouble > 0.0 && ValueDouble < 18446744073709551616.0)
	{
		const uint64 ValueUInt64 = static_cast<uint64>(ValueDouble);
		if (static_cast<double>(ValueUInt64) == ValueDouble)
		{
// [1, 255] -> Tn_Uint8: one-byte payload, two bytes total.
			if (ValueUInt64 <= static_cast<uint64>(TNumericLimits<uint8>::Max()))
			{
				OutNumberData.Type = Tn_Uint8;
				ActualValueSize = sizeof(uint8);
				const uint16 TotalDataSize = sizeof(ETsRepNumberDataType) + ActualValueSize;
				return TotalDataSize;
			}

			if (ValueUInt64 >= 256 && ValueUInt64 <= static_cast<uint64>(TNumericLimits<uint16>::Max()))
			{
				OutNumberData.Type = Tn_Uint16;
				ActualValueSize = sizeof(uint16);
				const uint16 TotalDataSize = sizeof(ETsRepNumberDataType) + ActualValueSize;
				return TotalDataSize;
			}

			// Above uint16, a variable value takes at least 17 bits plus
			// a 16-bit size field. Reuse the existing signed tag when it fits.
			if (ValueUInt64 <= static_cast<uint64>(MAX_uint32))
			{
				OutNumberData.Type = ValueUInt64 <= static_cast<uint64>(MAX_int32) ? Tn_Int32 : Tn_Uint32;
				return sizeof(ETsRepNumberDataType) + sizeof(int32);
			}
			OutNumberData.Type = Tn_UInt64;
			const int32 ActualBitSize = CountBits(ValueUInt64);
			check(ActualBitSize > 0 && ActualBitSize <= static_cast<int32>(sizeof(uint64) * 8))
			ActualValueSize = (ActualBitSize + 7) / 8;
			const uint16 TotalDataSize = sizeof(ETsRepNumberDataType) + ActualValueSize;
			return TotalDataSize;
		}
	}

	// --- Negative whole-number that fits int8/int16/int32: shrink from 8 bytes when possible. ---
	if (ValueDouble < 0.0)
	{
// [-128, -1] -> Tn_Int8: one-byte payload, two bytes total.
		const int8 ValueInt8 = static_cast<int8>(ValueDouble);
		if (static_cast<double>(ValueInt8) == ValueDouble)
		{
			OutNumberData.Type = Tn_Int8;
			ActualValueSize = sizeof(int8);
			const uint16 TotalDataSize = sizeof(ETsRepNumberDataType) + ActualValueSize;
			return TotalDataSize;
		}

		const int16 ValueInt16 = static_cast<int16>(ValueDouble);
		if (static_cast<double>(ValueInt16) == ValueDouble)
		{
			OutNumberData.Type = Tn_Int16;
			ActualValueSize = sizeof(int16);
			const uint16 TotalDataSize = sizeof(ETsRepNumberDataType) + ActualValueSize;
			return TotalDataSize;
		}

		const int32 ValueInt32 = static_cast<int32>(ValueDouble);
		if (static_cast<double>(ValueInt32) == ValueDouble)
		{
			OutNumberData.Type = Tn_Int32;
			ActualValueSize = sizeof(int32);
			const uint16 TotalDataSize = sizeof(ETsRepNumberDataType) + ActualValueSize;
			return TotalDataSize;
		}
	}

	// --- Fractional / large-negative: try float downcast before falling back to double. ---
	const float ValueFloat = static_cast<float>(ValueDouble);
	if (FMath::Abs(ValueDouble - static_cast<double>(ValueFloat)) < GDoubleDeltaTolerance)
	{
		OutNumberData.Type = Tn_Float;
		ActualValueSize = sizeof(float);
	}
	// else: keep Tn_Double / sizeof(double)

	check(OutNumberData.Type != Tn_Float || ActualValueSize == sizeof(float))

	const uint16 TotalDataSize = sizeof(ETsRepNumberDataType) + ActualValueSize;
	return TotalDataSize;
}

// Returns the payload byte size for a given ETsRepNumberDataType tag (excludes the tag byte itself).
// Used on the read side when the uint16 size header was omitted (non-UInt64 subtypes). Zero means
// the tag is invalid for this fixed-size path; wire data must fail decoding instead of asserting.
static int32 GetNumberValueSizeFromType(const ETsRepNumberDataType Type)
{
	switch (Type)
	{
	case Tn_Int8:   return sizeof(int8);
	case Tn_Uint8:  return sizeof(uint8);
	case Tn_Int16:  return sizeof(int16);
	case Tn_Uint16: return sizeof(uint16);
	case Tn_Int32:  return sizeof(int32);
	case Tn_Uint32: return sizeof(uint32);
	case Tn_Float:  return sizeof(float);
	case Tn_Double: return sizeof(double);
	case Tn_UInt64:
	default:
		return 0;
	}
}

void FTsRepArchive::PushNumber(const FString& Key, double ValueDouble)
{
	FTsRepNumberData NumberData { Tn_Double, ValueDouble };

	const auto TotalDataSize = GetNumberTypeActualSize(NumberData);

	if (FTsRepPropertyInfo* Property = PushT<FTsRepNumberData>(Key, NumberData))
	{
#if !UE_BUILD_SHIPPING
		if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && Key == GDebugSpecificObjectName)
		{
			UE_LOG(LogTsRep, Warning, TEXT("%s Debug: Processing object '%s' that equal to debug string '%s' = %f"),
				ANSI_TO_TCHAR(__FUNCTION__),
				*Key, *GDebugSpecificObjectName, ValueDouble);
		}
#endif
		Property->SetSerializedDataSize(TotalDataSize);
		if (GIsNpDebugEnabled)
		{
			UE_LOG(LogTsRep, Log, TEXT("%s: Key[%s] Value[%f]."),
				   ANSI_TO_TCHAR(__FUNCTION__),
				   *Key, ValueDouble);
		}
	}
#if UE_EDITOR
	DebugCheck();
#endif
}

void FTsRepArchive::PushBigInt(const FString& Key, int64 ValueBigInt)
{
	if (FTsRepPropertyInfo* Property = PushT<int64>(Key, ValueBigInt))
	{
#if !UE_BUILD_SHIPPING
		if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && Key == GDebugSpecificObjectName)
		{
			UE_LOG(LogTsRep, Warning, TEXT("%s Debug: Processing object '%s' that equal to debug string '%s' = %lld"),
				ANSI_TO_TCHAR(__FUNCTION__),
				*Key, *GDebugSpecificObjectName, ValueBigInt);
		}
#endif
		Property->SetSerializedDataSize(sizeof(int64));
		if (GIsNpDebugEnabled)
		{
			UE_LOG(LogTsRep, Log, TEXT("%s: Key[%s] Value[%lld]."),
				ANSI_TO_TCHAR(__FUNCTION__),
				*Key, ValueBigInt);
		}
	}
}

void FTsRepArchive::PushStr(const FString& Key, FString const& Value)
{
	if (FTsRepPropertyInfo* Property = PushT<FString>(Key, Value))
	{
#if !UE_BUILD_SHIPPING
		if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && Key == GDebugSpecificObjectName)
		{
			UE_LOG(LogTsRep, Warning, TEXT("%s Debug: Processing object '%s' that equal to debug string '%s' = %s"),
				ANSI_TO_TCHAR(__FUNCTION__),
				*Key, *GDebugSpecificObjectName, *Value);
		}
#endif
		if (Value.IsEmpty())
		{
			// Optimize: Write 0 Bit for Empty string.
			Property->SetSerializedDataSize(0);
		}
		else
		{
			FBitWriter TempWriter(0, true);
			TempWriter << *Property->GetValuePtr<FString>();
			SIZE_T BufferSize = TempWriter.GetNumBytes();
			Property->SetSerializedDataSize(BufferSize);
		}
	}
}

void FTsRepArchive::PushBool(const FString& Key, bool Value)
{
	if (FTsRepPropertyInfo* Property = PushT<bool>(Key, Value))
	{
#if !UE_BUILD_SHIPPING
		if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && Key == GDebugSpecificObjectName)
		{
			UE_LOG(LogTsRep, Warning, TEXT("%s Debug: Processing object '%s' that equal to debug string '%s' = %d"),
				ANSI_TO_TCHAR(__FUNCTION__),
				*Key, *GDebugSpecificObjectName, Value);
		}
#endif
		Property->SetSerializedDataSize(sizeof(bool));
	}
}

void FTsRepArchive::PushVector(const FString& Key, const FVector& Value)
{
	if (PushRawStruct(Key, &Value, sizeof(FVector)))
	{
#if !UE_BUILD_SHIPPING
		if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && Key == GDebugSpecificObjectName)
		{
			UE_LOG(LogTsRep, Warning, TEXT("%s Debug: Processing object '%s' that equal to debug string '%s' = %s"),
				ANSI_TO_TCHAR(__FUNCTION__),
				*Key, *GDebugSpecificObjectName, *Value.ToString());
		}
#endif
	}
}

void FTsRepArchive::PushRotator(const FString& Key, const FRotator& Value)
{
	if (PushRawStruct(Key, &Value, sizeof(FRotator)))
	{
#if !UE_BUILD_SHIPPING
		if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && Key == GDebugSpecificObjectName)
		{
			UE_LOG(LogTsRep, Warning, TEXT("%s Debug: Processing object '%s' that equal to debug string '%s' = %s"),
				ANSI_TO_TCHAR(__FUNCTION__),
				*Key, *GDebugSpecificObjectName, *Value.ToString());
		}
#endif
	}
}

void FTsRepArchive::PushStruct(const FString& Key, const TArray<uint8>& Value)
{
	int32 BufferByteSize = Value.Num();
#if !UE_BUILD_SHIPPING
	if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && Key == GDebugSpecificObjectName)
	{
		UE_LOG(LogTsRep, Warning, TEXT("%s Debug: PushStruct key '%s' Buffer Size = %d"),
			ANSI_TO_TCHAR(__FUNCTION__),
			*Key,
			BufferByteSize);
	}
#endif
	if (!HasNetType(Key))
	{
		UE_LOG(LogTsRep, Error, TEXT("%s: Failed to Push Struct, Key[%s] Not Register."),
			   ANSI_TO_TCHAR(__FUNCTION__),
			   *Key);
		return;
	}
	if (!PropertyCanBeReplicated(Key))
	{
		return;
	}
	auto RawData = Value.GetData();
	// Limit to 65535
	constexpr int32 SizeLimit = std::numeric_limits<uint16>::max();
	bool bOverflow;
	bOverflow = BufferByteSize >= SizeLimit;
	EnsureMsgf(!bOverflow, TEXT("Key:%s, BufferByteSize:%d >= SizeLimit:%d"), *Key, BufferByteSize, SizeLimit);
	if (bOverflow)
	{
		// Empty Data.
		static thread_local TArray<uint8> EmptyValueData;
		RawData = EmptyValueData.GetData();
		BufferByteSize = 0;
	}

	// The legacy blob format uses an empty payload for all-zero bytes.
	// Native NetSerialize can use a real zero value to clear prior state.
	if (GetNetType(Key) == NS_Struct)
	{
		bool bIsAllZero = true;
		for (int32 i = 0; i < Value.Num(); i++)
		{
			if (Value[i] != 0)
			{
				bIsAllZero = false;
				break;
			}
		}
		if (bIsAllZero)
		{
			BufferByteSize = 0;
		}
	}
	PushRawStruct(Key, RawData, BufferByteSize);
}

bool FTsRepArchive::PushRawStruct(const FString& Key, const void* Value, const int32 DataByteSize)
{
	SCOPE_CYCLE_COUNTER(STAT_TsRep_PushRawStruct);
	const int32 Index = GetPropertyIndex(Key);
	if (Index == INDEX_NONE || !Value || DataByteSize <= 0)
	{
		return false;
	}
	FTsRepPropertyInfo& Property = PropertiesMap[Index];
	if (Property.LifetimeCondition == COND_Never || Property.Type == NS_String)
	{
		return false;
	}
	LastActiveTime = FPlatformTime::Seconds();
	// Compare payload lengths, not the allocator's rounded-up block size.
	const SIZE_T Size = static_cast<SIZE_T>(DataByteSize);
	if (!Property.Data || Property.GetSerializedDataSize() != Size ||
		Property.GetDataSize() < Size || FMemory::Memcmp(Property.Data, Value, Size) != 0)
	{
		MarkChanged(Index);
		Property.SetBufferValue(Value, Size);
		if (GIsNpDebugEnabled)
		{
			// Checking...
			auto LambdaCheckZero = [](const uint8* ValuePtr, const int32 InSize)
			{
				bool bIsAllZero = true;
				for (int32 i = 0;i < InSize; ++i)
				{
					if (*(ValuePtr + i) != 0)
					{
						bIsAllZero = false;
						break;
					}
				}
				return bIsAllZero;
			};
			check(Property.Type != NS_Struct || !LambdaCheckZero(static_cast<const uint8*>(Value), DataByteSize))
			UE_LOG(LogTsRep, Log, TEXT("%s: DataSize:%d %s"),
				ANSI_TO_TCHAR(__FUNCTION__),
				DataByteSize,
				*ToString());
		}
		return true;
	}
	return false;
}

bool FTsRepArchive::PushObject(const FString& Key, const uint64 ObjectId)
{
	void* OldBuffer = GetBufferValue(Key);
	uint64 OldValue = OldBuffer ? *static_cast<uint64*>(OldBuffer) : 0;
	if (FTsRepPropertyInfo* Property = PushT<uint64>(Key, ObjectId))
	{
#if !UE_BUILD_SHIPPING
		if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && Key == GDebugSpecificObjectName)
		{
			UE_LOG(LogTsRep, Warning, TEXT("%s Debug: Processing object '%s' that equal to debug string '%s' = %llu"),
				ANSI_TO_TCHAR(__FUNCTION__),
				*Key, *GDebugSpecificObjectName, ObjectId);
		}
#endif
		Property->SetSerializedDataSize(sizeof(uint64));
	}
	else
	{
		UE_LOG(LogTsRep, Error, TEXT("%s Failed to Push Obj: '%s' that equal to '%s' = %llu"),
			ANSI_TO_TCHAR(__FUNCTION__),
			*Key, *GDebugSpecificObjectName, ObjectId);
	}
	return OldValue != ObjectId;
}

void FTsRepArchive::CheckNetConnectionsValid(TArray<TObjectPtr<UNetConnection>>& ClientConnections)
{
	// Without Engine's Event, we need to iterate ClientConnections to check.
	uint64 ConnectionComparisons = 0;
	if (ClientConnections.Num() < HashAcked.Num())
	{
		INC_DWORD_STAT(STAT_TsRep_ConnectionValiditySweeps);
		if (GIsNpDebugEnabled)
		{
			UE_LOG(LogTsRep, Log, TEXT("%s: ClientConnections Count changed, need to check bAcked.%d != %d."),
			       ANSI_TO_TCHAR(__FUNCTION__), HashAcked.Num(), ClientConnections.Num());
		}
		for (auto Item : HashAcked)
		{
			bool bFound = false;
			for (const auto& Conn : ClientConnections)
			{
				++ConnectionComparisons;
				if (Item.Key == FTsRepUtils::GetUniqueNumberFromNetConnection(Conn))
				{
					bFound = true;
					break;
				}
			}
			if (!bFound)
			{
				RemoveAcked(Item.Key);
				break;
			}
		}
	}
	INC_DWORD_STAT_BY(STAT_TsRep_ConnectionValidityComparisons, ConnectionComparisons);
}

// Must place after Push.
void FTsRepArchive::MarkPropertyDirty(UObject* InObj)
{
	SCOPE_CYCLE_COUNTER(STAT_TsRep_MarkDirty);
	INC_DWORD_STAT(STAT_TsRep_MarkDirtyCalls);
	if (InObj && IsRunningDedicatedServer())
	{
		CheckNetConnectionsValid(InObj->GetWorld()->NetDriver->ClientConnections);
		if (HasAnyChanged())
		{
			if (GIsNpDebugEnabled)
			{
				UE_LOG(LogTsRep, Log, TEXT("%s : [%s], CurrentTime:%f."),
					ANSI_TO_TCHAR(__FUNCTION__),
					*InObj->GetName(),
					InObj->GetWorld()->GetTimeSeconds());
			}
		}
	}
}

void FTsRepArchive::Ack(const uint64 InPlayerUniqueId, const uint8 PropertyIndex)
{
	if (!GIsReliableMechanismEnabled) return;

	if (!HashAcked.Contains(InPlayerUniqueId))
	{
		return;
	}
	MarkAcked(InPlayerUniqueId, true);
	// Delay ack time checking.
	LastCheckAckedTime += GAckTimeSecondsCheckingDelta;
	if (GIsNpDebugEnabled)
	{
		FString IPAndPort = FTsRepUtils::GetIPAndPortFromUniqueNumber(InPlayerUniqueId);
		UE_LOG(LogTsRep, Log, TEXT("%ls : [%s] received ack from[%llu](%s)."),
			ANSI_TO_TCHAR(__FUNCTION__), *GetKey(PropertyIndex), InPlayerUniqueId, *IPAndPort);
	}
}

void FTsRepArchive::MarkAcked(const uint64 NewPlayer, bool bInAcked)
{
	if (HashAcked.Contains(NewPlayer))
	{
		HashAcked[NewPlayer] = bInAcked;
	}
}

bool FTsRepArchive::IsReliable(const int32 Index, const bool bInAutonomous)
{
	return IsReliable(PropertiesMap[Index], bInAutonomous);
}

bool FTsRepArchive::IsReliable(const FTsRepPropertyInfo& InPropertyInfo, const bool bInAutonomous)
{
	return InPropertyInfo.ReliableType == Reliable_All ||
		(InPropertyInfo.ReliableType == Reliable_Autonomous && bInAutonomous);
}

ETsRepReliableType FTsRepArchive::GetReliableType(const int32 Index)
{
	return PropertiesMap[Index].ReliableType;
}

//bool FTsRepArchive::IsEqual(FTsRepArchive& Other)
//{
//	if (PropertiesMap.Num() != Other.PropertiesMap.Num())
//	{
//		return false;
//	}
//
//	// Compare each property in the map
//	for (int32 i = 0; i < PropertiesMap.Num(); ++i)
//	{
//		if (!(PropertiesMap[i] == Other.PropertiesMap[i]))
//		{
//			return false;
//		}
//	}
//
//	return true;
//}

int32 FTsRepArchive::CopyFrom(FTsRepArchive& Other)
{
	int32 PropertyIndex = 0;
	int32 AddedCount = 0;
	for (auto& Item : Other.PropertiesMap)
	{
		if (!HasNetType(Item.Key))
		{
			AddNetType(Item.Key, Item.Type, Other.GetReliableType(PropertyIndex), Other.IsUniversal(PropertyIndex), Item.LifetimeCondition, Item.VisibleType);
			++AddedCount;
		}
		++PropertyIndex;
	}
	// Verify index table integrity after copy.
	for (int32 i = 0; i < PropertiesMap.Num(); ++i)
	{
		checkf(PropertiesMap[i].Index == i,
			TEXT("FTsRepArchive::CopyFrom: PropertiesMap[%d].Index=%d after copy — index table corrupted"), i, PropertiesMap[i].Index);
	}
	return AddedCount;
}

bool FTsRepArchive::RemoveByPlayerUniqueId(const uint64 InPlayerUniqueId)
{
	const int32 Count = HashAcked.Num();
	RemoveAcked((InPlayerUniqueId));
	return Count != HashAcked.Num();
}

bool FTsRepArchive::RequestNewlyAdded(const uint64 InPlayerUniqueId, FBitWriter& Writer, bool bInOwner TSREP_DEBUG_STR_OUT_PARAM_TAIL)
{
	if (!IsValid())
	{
		// Not ready.
		return false;
	}

	// Need full data for Newly Added.
	//
	// A false return means every property was filtered out for this player, leaving Writer empty. That
	// is still a successful request - there is simply nothing to send - so we keep returning true to
	// the caller, whose false branch means "failed, queue another attempt" and would otherwise retry
	// a request that can never produce data. Callers must test Writer before pushing; see the
	// GetNumBits() guards at the PushObjData sites.
	WriteFullData(Writer, bInOwner || InPlayerUniqueId == REPLAY_CLIENT_UNIQUE_ID TSREP_DEBUG_STR_TAIL(OutDebugStr));

	if (Writer.GetNumBits() > 0)
	{
		// Will resend when no reply.
		// To SimulatedProxy
		auto TempChangeList = GenerateFullChangedBits();
		InnerDoReliable(InPlayerUniqueId, bInOwner, TempChangeList);
	}

	if (GIsNpDebugEnabled)
	{
		FString IPAndPort = FTsRepUtils::GetIPAndPortFromUniqueNumber(InPlayerUniqueId);
		UE_LOG(LogTsRep, Log, TEXT("%s: %llu(%s) is pending to InitChangeList for NewlyAdded."),
			ANSI_TO_TCHAR(__FUNCTION__),
			InPlayerUniqueId,
			*IPAndPort);
	}
	return true;
}

void FTsRepArchive::RemoveAcked(const uint64 ExitingPlayerId)
{
	if (GIsNpDebugEnabled)
	{
		FString IPAndPort = FTsRepUtils::GetIPAndPortFromUniqueNumber(ExitingPlayerId);
		UE_LOG(LogTsRep, Log, TEXT("%s: %llu(%s) is pending removed from Changelist."),
			ANSI_TO_TCHAR(__FUNCTION__),
			ExitingPlayerId,
			*IPAndPort);
	}
	HashAcked.Remove(ExitingPlayerId);
	ChangedList.Remove(ExitingPlayerId);
}

// This should be exec on the client.
bool FTsRepArchive::HasAllReliableSync(bool bSelfIsOwner)
{
	for (auto& Prop : PropertiesMap)
	{
		const FString& Key = Prop.Key;
		if (Prop.ReliableType == Reliable_All && !LastPushedToObjectTimeList.Contains(Key))
		{
			return false;
		}
		if (bSelfIsOwner && Prop.ReliableType == Reliable_Autonomous && !LastPushedToObjectTimeList.Contains(Key))
		{
			return false;
		}
	}
	return true;
}

TArray<FString> FTsRepArchive::GetMissSyncProperties(bool bSelfIsOwner)
{
	TArray<FString> MissedProps;
	for (auto& Prop : PropertiesMap)
	{
		const FString& Key = Prop.Key;
		if (Prop.ReliableType == Reliable_All && !LastPushedToObjectTimeList.Contains(Key))
		{
			MissedProps.Add(Key);
		}
		else if (bSelfIsOwner && Prop.ReliableType == Reliable_Autonomous && !LastPushedToObjectTimeList.Contains(Key))
		{
			MissedProps.Add(Key);
		}
	}
	return MissedProps;
}

int32 FTsRepArchive::AddNetType(const FString& Key, const ETsNetSerializationParamType Type, const ETsRepReliableType InReliableType, const bool bInUniversal, const ELifetimeCondition InLifetimeCondition, const ETsRepVisibleType InVisibleType)
{
	if (HasNetType(Key))
	{
		return GetPropertyIndex(Key);
	}
	// Save history by key before sorting moves indices. Rebuilding per-player state below is
	// intentional: queued encodings of the old schema are invalidated and need fresh sends.
	TSet<FString> EverChangedKeys;
	for (const FTsRepPropertyInfo& Property : PropertiesMap)
	{
		if (EverChangedBitList.IsValidIndex(Property.Index) && EverChangedBitList[Property.Index])
		{
			EverChangedKeys.Add(Property.Key);
		}
	}
	// Invalidate any queued or reliable-cached encoding made from the old property layout before the
	// map changes. Consumers carry this epoch across threads and will discard stale bytes rather than
	// replaying them under the new fingerprint.
	InvalidateWireSchema();
	if (bInUniversal)
	{
		// In order to make the logic simple currently, we make the whole Archive mark as Universal if bInUniversal == true.
		bUniversal = true;
	}
	// Marked as Reliable or not.
	check(PropertiesMap.Num() + 1 < (1 << (sizeof(uint8) * 8)))

	// Reserve capacity to reduce allocations - typical property count is around 8-16
	if (PropertiesMap.GetSlack() == 0)
	{
		PropertiesMap.Reserve(FMath::Max(PropertiesMap.Num() * 2, kDefaultPropertyCapacity));
	}

	PropertiesMap.AddDefaulted();
	PropertiesMap[PropertiesMap.Num() - 1].Init(Key, Type, bInUniversal, InReliableType, InLifetimeCondition, InVisibleType);

	// Update the cache with the new key
	PropertyKeyCache.Add(Key);

	PropertiesMap.Sort([](const FTsRepPropertyInfo& Pair1, const FTsRepPropertyInfo& Pair2)
		{
			const uint32 Hash1 = GetTypeHash(Pair1.Key);
			const uint32 Hash2 = GetTypeHash(Pair2.Key);
			if (Hash1 != Hash2)
			{
				return Hash1 < Hash2;
			}
			// Tie-break with key string to keep ordering deterministic across peers.
			return Pair1.Key < Pair2.Key;
		});
	// Stamp each property's position so callers can use Index directly instead of searching by key.
	for (int32 i = 0; i < PropertiesMap.Num(); ++i)
	{
		PropertiesMap[i].Index = i;
	}
	ChangedList.Empty();
	EverChangedBitList.Init(false, PropertiesMap.Num());
	for (const FTsRepPropertyInfo& Property : PropertiesMap)
	{
		EverChangedBitList[Property.Index] = EverChangedKeys.Contains(Property.Key);
	}
	HashAcked.Empty();

	// Mark fingerprint dirty because properties changed
	PropertiesFingerprint = 0;
	bPropertiesFingerprintDirty = true;
	WireSchemaFingerprint = 0;
	bWireSchemaFingerprintDirty = true;

	if (IsFixedSizeType(Type))
	{
		SetPropByteSize(Key, GetTypeSize(Type));
	}

	int32 RetIndex = GetPropertyIndex(Key);
	// RetIndex must match the stamped Index field — if they disagree the sort or stamp logic is broken.
	checkf(RetIndex != INDEX_NONE && PropertiesMap[RetIndex].Index == RetIndex,
		TEXT("FTsRepArchive::AddNetType: key[%s] RetIndex=%d but PropertiesMap[RetIndex].Index=%d — stamp/sort mismatch"),
		*Key, RetIndex, RetIndex != INDEX_NONE ? PropertiesMap[RetIndex].Index : -1);

	// Try to push any cached values that were waiting for this type
	if (PendingPropertyValues.Num() > 0)
	{
		RetryPendingPropertyValues();
	}

	return RetIndex;
}

bool FTsRepArchive::HasNetType(const FString& Key) const
{
	// Use cache for faster lookups
	if (PropertyKeyCache.Contains(Key))
	{
		return true;
	}

	// If not in cache, do the expensive search
	const bool bFound = PropertiesMap.FindByPredicate([&](const FTsRepPropertyInfo& Pair) { return Pair.Key == Key; }) != nullptr;

	// Update cache if found
	if (bFound)
	{
		PropertyKeyCache.Add(Key);
	}

	return bFound;
}

bool FTsRepArchive::PropertyCanBeReplicated(const FString& Key) const
{
	return PropertiesMap.FindByPredicate([&](const FTsRepPropertyInfo& Pair) { return Pair.Key == Key && Pair.LifetimeCondition != COND_Never; }) != nullptr;
}

ETsNetSerializationParamType FTsRepArchive::GetNetType(const FString& Key)
{
	const auto Found = PropertiesMap.FindByPredicate([&](const FTsRepPropertyInfo& Pair) { return Pair.Key == Key; });
	return Found->Type;
}

int32 FTsRepArchive::GetPropertyIndex(const FString& Key) const
{
	return PropertiesMap.IndexOfByPredicate([&](const FTsRepPropertyInfo& Pair) { return Pair.Key == Key; });
}

FString FTsRepArchive::GetPropertyKey(int32 Index) const
{
	if (PropertiesMap.IsValidIndex(Index))
	{
		return PropertiesMap[Index].Key;
	}
	return FString();
}

bool FTsRepArchive::IsValid() const
{
	return PropertiesMap.Num() > 0;
}

bool FTsRepArchive::IsActive() const
{
	return FPlatformTime::Seconds() - LastActiveTime < GMaxValidArchiveTimeoutDelta;
}

FString FTsRepArchive::ToString()
{
	FString Result;

	// Header: DataBitsSent and Hash
	FString PropertiesHash = CalculatePropertiesHash();
	Result += FString::Printf(TEXT("HasBegunPlay: %s\n"), bHasbegunPlay ? TEXT("true") : TEXT("false"));
	Result += FString::Printf(TEXT("DataBitsSent: %llu\n"), DataBitsSent);
	Result += FString::Printf(TEXT("Hash        : %s\n"), PropertiesHash.IsEmpty() ? TEXT("<empty>") : *PropertiesHash);
	Result += FString::Printf(TEXT("Properties  : %d\n"), PropertiesMap.Num());

	if (PropertiesMap.Num() == 0)
	{
		return Result;
	}

	// Sort properties by name for consistent output
	TArray<FTsRepPropertyInfo> SortedProps = PropertiesMap;
	SortedProps.Sort([](const FTsRepPropertyInfo& A, const FTsRepPropertyInfo& B)
	{
		return A.Key < B.Key;
	});

	// Format each property with clear structure
	int32 Count = 0;
	for (const FTsRepPropertyInfo& Prop : SortedProps)
	{
		// Check if property was ever synced
		FString EverSyncStr;
		if (LastPushedToObjectTimeList.Contains(Prop.Key))
		{
			double SecondsSinceLastPush = GetPushingIdenticalDataInterval(Prop.Key);
			EverSyncStr = FString::Printf(TEXT("Yes (%.2fs ago)"), SecondsSinceLastPush);
		}
		else
		{
			EverSyncStr = TEXT("No");
		}

		// Property header
		Result += FString::Printf(TEXT("\n  [%d] %s\n"), Count++, *Prop.Key);

		// Property details with consistent alignment
		Result += FString::Printf(TEXT("      Type              : %s\n"), *UEnum::GetValueAsString(Prop.Type));
		Result += FString::Printf(TEXT("      Index             : %d\n"), GetPropertyIndex(Prop.Key));
		Result += FString::Printf(TEXT("      Size              : %zu bytes\n"), Prop.GetSerializedDataSize());
		Result += FString::Printf(TEXT("      Reliable          : %s\n"), *UEnum::GetValueAsString(Prop.ReliableType));
		Result += FString::Printf(TEXT("      LifetimeCondition : %s\n"), *UEnum::GetValueAsString(Prop.LifetimeCondition));
		Result += FString::Printf(TEXT("      VisibleType       : %s\n"), *UEnum::GetValueAsString(Prop.VisibleType));
		Result += FString::Printf(TEXT("      EverSync          : %s\n"), *EverSyncStr);
	}

	return Result;
}

// Calculate an MD5 hash based on property names and types
FString FTsRepArchive::CalculatePropertiesHash() const
{
	// Create a string that combines all property names and types
	FString PropertiesString;

	// Sort properties by key to ensure consistent hash regardless of addition order
	TArray<FString> PropertyKeys;
	for (const auto& Prop : PropertiesMap)
	{
		PropertyKeys.Add(Prop.Key);
	}
	PropertyKeys.Sort();

	// Combine property information
	for (const auto& Key : PropertyKeys)
	{
		for (const auto& Prop : PropertiesMap)
		{
			if (Prop.Key == Key)
			{
				// Format: PropertyName_PropertyType_ReliableType_LifetimeCondition_VisibleType
				PropertiesString += FString::Printf(TEXT("%s_%d_%d_%d_%d|"),
					*Prop.Key,
					static_cast<int32>(Prop.Type),
					static_cast<int32>(Prop.ReliableType),
					static_cast<int32>(Prop.LifetimeCondition),
					static_cast<int32>(Prop.VisibleType));
				break;
			}
		}
	}
	FString HashString;
	// Calculate MD5 hash from the PropertiesString
	if (!PropertiesString.IsEmpty())
	{
		// Generate the MD5 hash from the properties string
		FMD5 MD5Gen;
		MD5Gen.Update((const uint8*)TCHAR_TO_ANSI(*PropertiesString), PropertiesString.Len());
		uint8 Digest[16];
		MD5Gen.Final(Digest);

		// Convert the MD5 hash to a string
		HashString = BytesToHex(Digest, 16);
	}

	return HashString;
}

FString FTsRepArchive::GetKey(uint8 Index) const
{
	if (!PropertiesMap.IsValidIndex(Index))
	{
		UE_LOG(LogTsRep, Error, TEXT("FTsRepArchive::GetKey: index %d out of range [0, %d)"), Index, PropertiesMap.Num());
		return FString();
	}
	checkf(PropertiesMap[Index].Index == Index,
		TEXT("FTsRepArchive::GetKey: PropertiesMap[%d].Index=%d — index table is stale"), Index, PropertiesMap[Index].Index);
	return PropertiesMap[Index].Key;
}

int32 FTsRepArchive::GetTypeSize(const ETsNetSerializationParamType Type)
{
	switch (Type)
	{
	case NS_Number:
		return sizeof(FTsRepNumberData);
	case NS_String:
		return sizeof(FString);
	case NS_Vector:
		return sizeof(FVector);
	case NS_Rotation:
		return sizeof(FRotator);
	case NS_BigInt:case NS_BigUInt:case NS_Object:
		return sizeof(int64);
	case NS_Bool:
		return sizeof(uint8);
	case NS_Struct:
		return 0;
	case NS_UStruct:case NS_FRepMovement:
		return 0;
	default: ;
	}
	return 0;
}

bool FTsRepArchive::IsFixedSizeType(ETsNetSerializationParamType Type)
{
	return // Type == NS_Number ||
		Type == NS_Bool ||
		Type == NS_Vector ||
		Type == NS_Rotation ||
		Type == NS_BigInt ||
		Type == NS_BigUInt
		 || Type == NS_Object
		;
}

int32 FTsRepArchive::GetPropBitSize(const FString& Key)
{
	int32 Count = 0;
	for (auto& Prop : PropertiesMap)
	{
		if (Prop.Key == Key)
		{
			const uint16 Value = Prop.GetSerializedDataSize();
			return Value * 8;
		}
		++Count;
	}
	return 0;
}

/*void FTsRepArchive::SetPropBitSize(const FString& Key, const uint16 InDataBitSize)
{
	int32 Count = 0;
	for (auto& Prop : PropertiesMap)
	{
		if (Prop.Key == Key)
		{
			auto ByteSize = (InDataBitSize + 7) / 8;
			Prop.SetSerializedDataSize(ByteSize);
		}
		++Count;
	}
}*/

void FTsRepArchive::SetPropByteSize(const FString& Key, SIZE_T InDataByteSize)
{
	for (auto& Prop : PropertiesMap)
	{
		if (Prop.Key == Key)
		{
			Prop.SetSerializedDataSize(InDataByteSize);
		}
	}
}

FString FTsRepArchive::GetPropertyValueByName(const FString& PropertyName)
{
	FString RetStr;
	for (auto& Item : PropertiesMap)
	{
		if (Item.Key == PropertyName)
		{
			switch (Item.Type)
			{
			case NS_String:
				{
					RetStr = *GetPtrT<FString>(PropertyName);
					break;
				}
			case NS_Number:
				{
					const FTsRepNumberData NumberData = *GetPtrT<FTsRepNumberData>(PropertyName);
					RetStr = FString::Printf(TEXT("%f"), NumberData.DoubleValue);
					break;
				}
			case NS_BigInt:
				{
					const int64 BigIntValue = *GetPtrT<int64>(PropertyName);
					RetStr = FString::Printf(TEXT("%lld"), BigIntValue);
					break;
				}
			case NS_BigUInt:
				{
					const uint64 BigUIntValue = *GetPtrT<uint64>(PropertyName);
					RetStr = FString::Printf(TEXT("%llu"), BigUIntValue);
					break;
				}
			case NS_Bool:
				{
					const bool BoolValue = *GetPtrT<bool>(PropertyName);
					RetStr = FString::Printf(TEXT("%s"), BoolValue ? TEXT("true") : TEXT("false"));
					break;
				}
			case NS_Vector:
				{
					RetStr = FString::Printf(TEXT("%s"), *GetPtrT<FVector>(PropertyName)->ToString());
					break;
				}
			case NS_Rotation:
				{
					RetStr = FString::Printf(TEXT("%s"), *GetPtrT<FRotator>(PropertyName)->ToString());
					break;
				}
			case NS_Object:
				{
					const uint64 ObjectIdValue = *GetPtrT<uint64>(PropertyName);
					RetStr = FString::Printf(TEXT("%llu"), ObjectIdValue);
					break;
				}
			default:
				RetStr = FString::Printf(TEXT("(BitSize:%d)"), GetPropBitSize(PropertyName));
			}
		}
	}
	return RetStr;
}

void FTsRepArchive::SerializeFromReader(FTsRepBitReader& Reader, UObject* Object, bool& bReadSomething, ETsRepApplyOutcome& OutOutcome)
{
	check(IsInGameThread())
	bReadSomething = false;
	// Every early return below is a decode failure; the two success outcomes are resolved at the end
	// from whether the mask selected anything and whether any selected property was applied.
	OutOutcome = ETsRepApplyOutcome::DecodeFailed;
	if (PropertiesMap.Num() <= 0)
	{
		// This archive has no layout yet, so there is nothing to decode the payload against.
		// DeserializeChangedBitListCompact answers "success" for a zero-length mask without consuming
		// a single bit, which would make any payload look like a well-formed empty delta and get it
		// acknowledged - silently discarding real property data. An uninitialized archive is
		// recoverable (it is populated later, e.g. by CopyFrom(ClassArchive)), so report a decode
		// failure and let the caller's TsRepArchiveHasNoProperties path request a resend.
		return;
	}
	if (!Object)
	{
		UE_LOG(LogTsRep, Error, TEXT("%s: Invalid target object (nullptr). Reader[PosBits=%lld, NumBits=%lld, IsError=%s]. Archive[PropertiesCount=%d, PropertiesHash=%s]"),
			ANSI_TO_TCHAR(__FUNCTION__),
			Reader.GetPosBits(),
			Reader.GetNumBits(),
			Reader.IsError() ? TEXT("true") : TEXT("false"),
			PropertiesMap.Num(),
			*CalculatePropertiesHash());
		return;
	}

	// Pos 1: ChangeList.
	//uint32 ChangedBitListNumber;
	/*if (GIsUint32ChangeListEnabled)
	{
		Reader << ChangedBitListNumber;
	}
	else*/
	TBitArray<> ChangedBitList;
	{
		if (!DeserializeChangedBitListCompact(Reader, ChangedBitList, PropertiesMap.Num()))
		{
			// Mask is unusable — the payload was not written against this archive's layout. Bail with
			// bReadSomething=false so the caller logs the failure and requests a resend.
			UE_LOG(LogTsRep, Error, TEXT("%s: Failed to decode the changed-property mask for Object[%s]. Archive[PropertiesCount=%d, PropertiesHash=%s]. Reader[PosBits=%lld, NumBits=%lld]. Aborting deserialize."),
				ANSI_TO_TCHAR(__FUNCTION__),
				*Object->GetName(),
				PropertiesMap.Num(),
				*CalculatePropertiesHash(),
				Reader.GetPosBits(),
				Reader.GetNumBits());
			return;
		}
		//ChangedBitListNumber = BitArrayToUint64(ChangedBitList);
	}
	// Maybe not Finish Initialize.
	/*int32 MaxChangedBitIndex = -1;
	for (int32 i = 0; i < sizeof(uint32) * 8; ++i)
	{
		if (ChangedBitListNumber & 1 << i)
		{
			MaxChangedBitIndex = i;
		}
	}
	if (MaxChangedBitIndex > PropertiesMap.Num() - 1)
	{
		UE_LOG(LogTsRep, Error, TEXT("%ls: Object[%s,%s], Replication Properties is Not finish Initilized.(MaxChangedBitIndex:%d, ALl:%d) %s"),
			   ANSI_TO_TCHAR(__FUNCTION__),
			   *Object->GetName(),
			   Object->GetOuter() ? *Object->GetOuter()->GetName() : TEXT(""),
			   MaxChangedBitIndex,
			   PropertiesMap.Num(),
			   *ToString());
		return;
	}*/
	int32 MaxChangedBitIndex = -1;
	for (int32 i = 0; i < ChangedBitList.Num(); ++i)
	{
		if (ChangedBitList[i])
		{
			MaxChangedBitIndex = i;
		}
	}
	if (MaxChangedBitIndex > PropertiesMap.Num() - 1)
	{
		UE_LOG(LogTsRep, Error, TEXT("%ls: Object[%s(NetGUID:%llu, UniqueID:%u), %s(NetGUID:%llu, UniqueID:%u)], Replication Properties is Not finish Initilized.(MaxChangedBitIndex:%d, ALl:%d, ChangedBits:%d, ReaderPosBits:%lld, ReaderNumBits:%lld, ReaderError:%s) %s"),
			ANSI_TO_TCHAR(__FUNCTION__),
			*Object->GetName(),
			FTsRepUtils::GetNetGUID(Object).ObjectId,
			FTsRepUtils::GetUniqueID(Object),
			Object->GetOuter() ? *Object->GetOuter()->GetName() : TEXT(""),
			FTsRepUtils::GetNetGUID(Object->GetOuter()).ObjectId,
			FTsRepUtils::GetUniqueID(Object),
			MaxChangedBitIndex,
			PropertiesMap.Num(),
			ChangedBitList.Num(),
			Reader.GetPosBits(),
			Reader.GetNumBits(),
			Reader.IsError() ? TEXT("true") : TEXT("false"),
			*ToString());
		return;
	}
	// PropBitSizes[i] = bit size for PropertiesMap[i]. 0 means not changed or not yet known.
	TArray<uint32> PropBitSizes;
	PropBitSizes.SetNumZeroed(PropertiesMap.Num());
	// Tracks which NS_Number properties need PropBitSize derived from the type tag in Pos 3.
	TBitArray<> NumberNeedsSizeFromTag;
	NumberNeedsSizeFromTag.Init(false, PropertiesMap.Num());
	int32 PropertyIndex = 0;
	// Pos 2: ChangeSize (variable-size properties only).
	// NS_Number optimization: a 1-bit flag replaces the uint16 size for non-UInt64 subtypes.
	//   flag=0 → fixed-size subtype, size derived from type tag in Pos 3
	//   flag=1 → Tn_UInt64, uint16 size follows
	for (auto& Prop : PropertiesMap)
	{
		checkf(Prop.Index == PropertyIndex,
			TEXT("SerializeFromReader: PropertiesMap[%d].Index=%d mismatch — index table is stale"), PropertyIndex, Prop.Index);
		int32 PropBitSize = 0;
		const bool bChanged = PropertyIndex < ChangedBitList.Num() && ChangedBitList[PropertyIndex];
		if (bChanged)
		{
			if (Prop.Type == NS_Number)
			{
				const bool bIsUInt64 = Reader.ReadBit() != 0;
				if (bIsUInt64)
				{
					uint16 Number = 0;
					Reader << Number;
					if (Reader.IsError() ||
						!(Number > static_cast<uint16>(sizeof(ETsRepNumberDataType)) &&
						  Number <= static_cast<uint16>(sizeof(uint64) + sizeof(ETsRepNumberDataType))))
					{
						// Untrusted wire data: a misaligned/corrupt payload, or one written against a
						// different property layout, can produce an out-of-range size header. Bail in every
						// configuration (leaving bReadSomething=false) so the caller's resend path engages.
						// This used to assert outside shipping, which turned a recoverable network condition
						// into a client crash — the same failure mode as the NS_BigInt bit-size assert below.
						UE_LOG(LogTsRep, Error, TEXT("%ls: NS_Number Tn_UInt64 size header out of range for key[%s]: %u (ReaderError=%s) — possible write/read protocol mismatch. Object[%s], ReaderPosBits:%lld, ReaderNumBits:%lld. Aborting deserialize.\n\t\t%s"),
							ANSI_TO_TCHAR(__FUNCTION__), *Prop.Key, Number,
							Reader.IsError() ? TEXT("true") : TEXT("false"),
							*Object->GetName(), Reader.GetPosBits(), Reader.GetNumBits(), *ToString());
						Reader.SetError();
						bReadSomething = false;
						return;
					}
					PropBitSize = Number * 8;
				}
				else
				{
					// Size will be derived after reading the type tag in Pos 3.
					NumberNeedsSizeFromTag[Prop.Index] = true;
					PropBitSize = 0;
				}
			}
			else if (IsFixedSizeType(Prop.Type))
			{
				PropBitSize = GetTypeSize(Prop.Type) * 8;
			}
			else
			{
				uint16 Number = 0;
				Reader << Number;
				PropBitSize = Number * 8;
			}
		}
		PropBitSizes[Prop.Index] = static_cast<uint32>(PropBitSize);
		++PropertyIndex;
	}
	// The size headers above are wire data too: if reading them ran past the end of the payload, every
	// PropBitSize derived from here on is garbage. Stop before Pos 3 tries to use them.
	if (Reader.IsError())
	{
		UE_LOG(LogTsRep, Error, TEXT("%ls: Reader overflowed while reading property size headers for Object[%s]. Archive[PropertiesCount=%d, PropertiesHash=%s]. Reader[PosBits=%lld, NumBits=%lld]. Aborting deserialize."),
			ANSI_TO_TCHAR(__FUNCTION__),
			*Object->GetName(),
			PropertiesMap.Num(),
			*CalculatePropertiesHash(),
			Reader.GetPosBits(),
			Reader.GetNumBits());
		return;
	}
	PropertyIndex = 0;
	for (auto& Prop : PropertiesMap)
	{
		if (IsFixedSizeType(Prop.Type) && GetTypeSize(Prop.Type) * 8 < static_cast<int32>(PropBitSizes[Prop.Index]))
		{
			UE_LOG(LogTsRep, Error, TEXT("%ls: Object[%s,%s], Replication Properties Size (%d < %u) Error.(Index:%d, Key:%s, Type:%s, ReaderPosBits:%lld, ReaderNumBits:%lld, ReaderError:%s) %s"),
				ANSI_TO_TCHAR(__FUNCTION__),
				*Object->GetName(),
				Object->GetOuter() ? *Object->GetOuter()->GetName() : TEXT(""),
				GetTypeSize(Prop.Type) * 8,
				PropBitSizes[Prop.Index],
				Prop.Index,
				*Prop.Key,
				*UEnum::GetValueAsString(Prop.Type),
				Reader.GetPosBits(),
				Reader.GetNumBits(),
				Reader.IsError() ? TEXT("true") : TEXT("false"),
				*ToString());
			return;
		}
		++PropertyIndex;
	}
	PropertyIndex = 0;
	// Survives the loop below, unlike the per-iteration flag: a deferred reference on property N must
	// still be visible after property N+1 applies, or a payload that mixes an applied scalar with a
	// deferred NS_Object reports itself as fully Applied and the pending reference is never
	// mentioned again.
	bool bAnyDeferredObjectReference = false;
	// Pos 3: Actual Values.
	for (auto& Prop : PropertiesMap)
	{
		bool bDeferredObjectReference = false;
		// Pos 3 must iterate in the same order as Pos 2 — verify index consistency.
		checkf(Prop.Index == PropertyIndex,
			TEXT("SerializeFromReader Pos3: PropertiesMap[%d].Index=%d mismatch — index table is stale"), PropertyIndex, Prop.Index);
		checkf(Prop.Index < PropBitSizes.Num(),
			TEXT("SerializeFromReader Pos3: Prop.Index=%d out of PropBitSizes range [0,%d)"), Prop.Index, PropBitSizes.Num());
		checkf(Prop.Index < NumberNeedsSizeFromTag.Num(),
			TEXT("SerializeFromReader Pos3: Prop.Index=%d out of NumberNeedsSizeFromTag range [0,%d)"), Prop.Index, NumberNeedsSizeFromTag.Num());
		const FString Key = Prop.Key;
		const ETsNetSerializationParamType Type = Prop.Type;
		int32 PropBitSize = static_cast<int32>(PropBitSizes[Prop.Index]);
		int32 PropByteSize = (PropBitSize + 7) / 8;
		const bool bChanged = PropertyIndex < ChangedBitList.Num() && ChangedBitList[PropertyIndex]; //ChangedBitListNumber & 1 << PropertyIndex;
		if (GIsNpDebugEnabled && bChanged)
		{
			const AActor* OwnerActor = Cast<AActor>(Object);
			if (OwnerActor == nullptr)
			{
				OwnerActor = Cast<AActor>(Object->GetOuter());
			}
			FString RoleStr;
			if (OwnerActor)
			{
				RoleStr = UEnum::GetValueAsString(OwnerActor->GetLocalRole());
			}
			UE_LOG(LogTsRep, Log, TEXT("%s: [%s,%s] Key[%s], PropBitSize[%d]."),
			       ANSI_TO_TCHAR(__FUNCTION__),
			       *Object->GetName(),
			       *RoleStr,
			       *Prop.Key, PropBitSize);
		}
		const auto CurrentReaderNumBits = Reader.GetPosBits();
		// Fail before reading, not after. Every value read below is sized by a header that came off the
		// wire against THIS archive's layout; if the payload was written for a different layout (or is
		// truncated) the remaining bits won't cover PropBitSize, FBitReader::SetOverflowed fires, the
		// read consumes nothing, and the tail check at the end of this loop used to turn that into a
		// fatal assert. Bail here instead so SerializeDataToObject reports the failure and the caller
		// requests a resend. NS_Number is excluded because its size is only known after its type tag is
		// read inside the case; the post-read reader-error check below covers it.
		if (bChanged && Prop.Type != NS_Number)
		{
			const int64 BitsLeft = Reader.GetBitsLeft();
			if (Reader.IsError() || BitsLeft < PropBitSize)
			{
				UE_LOG(LogTsRep, Error, TEXT("%ls: Payload too short for property. Key[%s], Type[%s], Object[%s], NeedBits[%d], BitsLeft[%lld], ReaderError[%s], PropertyIndex[%d]. Archive[PropertiesCount=%d, PropertiesHash=%s]. Aborting deserialize — payload does not match this archive's layout."),
					ANSI_TO_TCHAR(__FUNCTION__),
					*Key,
					*UEnum::GetValueAsString(Type),
					*Object->GetName(),
					PropBitSize,
					BitsLeft,
					Reader.IsError() ? TEXT("true") : TEXT("false"),
					PropertyIndex,
					PropertiesMap.Num(),
					*CalculatePropertiesHash());
				Reader.SetError();
				// Earlier properties in this payload may already have been applied, but the payload as a
				// whole is untrustworthy: report failure so the caller requests a resend rather than
				// acking a partially-decoded packet.
				bReadSomething = false;
				return;
			}
		}
		switch (Prop.Type)
		{
		case NS_Number:
			{
				double Number = 0;
				const bool bNeedsSizeFromTag = NumberNeedsSizeFromTag[Prop.Index];
				if (PropBitSize > 0 || bNeedsSizeFromTag)
				{
					uint8 NumberDataType = 0;
					Reader << NumberDataType;
					const ETsRepNumberDataType DecodedNumberType = static_cast<ETsRepNumberDataType>(NumberDataType);
					if (bNeedsSizeFromTag)
					{
						// The write side set flag=0, meaning this is NOT Tn_UInt64.
						// If we see Tn_UInt64 here the write/read protocol is out of sync — data is corrupt.
						// Bail in every configuration: the type tag is wire data, so disagreement means a
						// mismatched or corrupt payload, not a local bug. Asserting outside shipping crashed
						// the client on a recoverable condition.
						if (Reader.IsError() || DecodedNumberType == Tn_UInt64)
						{
							UE_LOG(LogTsRep, Error, TEXT("%ls: NS_Number protocol mismatch for key[%s]: flag=0 (fixed-size) but type tag is %d (ReaderError=%s) — write/read sides disagree. Object[%s], ReaderPosBits:%lld. Aborting deserialize."),
								ANSI_TO_TCHAR(__FUNCTION__), *Prop.Key, NumberDataType,
								Reader.IsError() ? TEXT("true") : TEXT("false"),
								*Object->GetName(), Reader.GetPosBits());
							Reader.SetError();
							bReadSomething = false;
							return;
						}
						// Derive PropBitSize from the type tag now that we've read it.
						const int32 ValueBytes = GetNumberValueSizeFromType(DecodedNumberType);
						const int32 ValueBits = ValueBytes * 8;
						if (ValueBytes <= 0 || Reader.GetBitsLeft() < ValueBits)
						{
							UE_LOG(LogTsRep, Error, TEXT("%ls: NS_Number type tag %d is unknown or the payload is too short for key[%s]. Object[%s], ValueBytes[%d], NeedValueBits[%d], BitsLeft[%lld]. Aborting deserialize."),
								ANSI_TO_TCHAR(__FUNCTION__), NumberDataType, *Prop.Key, *Object->GetName(),
								ValueBytes, ValueBits, Reader.GetBitsLeft());
							Reader.SetError();
							bReadSomething = false;
							return;
						}
						PropBitSize = (static_cast<int32>(sizeof(ETsRepNumberDataType)) + ValueBytes) * 8;
						PropByteSize = (PropBitSize + 7) / 8;
						PropBitSizes[Prop.Index] = static_cast<uint32>(PropBitSize);
					}
					else
					{
						// flag=1 means a Tn_UInt64 size header was present in Pos 2. A different tag means
						// the sender and receiver disagree about the number layout, so fail in every build.
						const int32 TagBits = static_cast<int32>(sizeof(ETsRepNumberDataType) * 8);
						if (Reader.IsError() || DecodedNumberType != Tn_UInt64 || PropBitSize <= TagBits ||
							Reader.GetBitsLeft() < PropBitSize - TagBits)
						{
							UE_LOG(LogTsRep, Error, TEXT("%ls: NS_Number protocol mismatch for key[%s]: flag=1 (size header) requires Tn_UInt64, but type tag is %d. Object[%s], PropBitSize[%d], BitsLeft[%lld], ReaderError[%s]. Aborting deserialize."),
								ANSI_TO_TCHAR(__FUNCTION__), *Prop.Key, NumberDataType, *Object->GetName(),
								PropBitSize, Reader.GetBitsLeft(), Reader.IsError() ? TEXT("true") : TEXT("false"));
							Reader.SetError();
							bReadSomething = false;
							return;
						}
					}
					switch (DecodedNumberType)
					{
						case Tn_Float:
						{
							// Read as float.
							float NumberFloat;
							Reader << NumberFloat;
							Number = NumberFloat;
							if (Reader.HasDebugInfo())
							{
								Reader.AppendDebugInfo(FString::Printf(
									TEXT("%s=%f"),
									*Key,
									NumberFloat));
							}
						}
						break;
						case Tn_Uint8:
						{
// Read as uint8, range [0, 255].
							uint8 NumberUint8;
							Reader << NumberUint8;
							Number = NumberUint8;
							if (Reader.HasDebugInfo())
							{
								Reader.AppendDebugInfo(FString::Printf(
									TEXT("%s=%u"),
									*Key,
									NumberUint8));
							}
						}
						break;
						case Tn_Int8:
						{
// Read as int8, range [-128, -1].
							int8 NumberInt8;
							Reader << NumberInt8;
							Number = NumberInt8;
							if (Reader.HasDebugInfo())
							{
								Reader.AppendDebugInfo(FString::Printf(
									TEXT("%s=%d"),
									*Key,
									NumberInt8));
							}
						}
						break;
						case Tn_Int16:
						{
							int16 NumberInt16;
							Reader << NumberInt16;
							Number = NumberInt16;
							if (Reader.HasDebugInfo())
							{
								Reader.AppendDebugInfo(FString::Printf(
									TEXT("%s=%d"),
									*Key,
									NumberInt16));
							}
						}
						break;
					case Tn_Uint16:
						{
							uint16 NumberUint16;
							Reader << NumberUint16;
							Number = NumberUint16;
							if (Reader.HasDebugInfo())
							{
								Reader.AppendDebugInfo(FString::Printf(
									TEXT("%s=%u"),
									*Key,
									NumberUint16));
							}
						}
						break;
					case Tn_Int32:
						{
							// Read as int32.
							int32 NumberInt32;
							Reader << NumberInt32;
							Number = NumberInt32;
							if (Reader.HasDebugInfo())
							{
								Reader.AppendDebugInfo(FString::Printf(
									TEXT("%s=%d"),
									*Key,
									NumberInt32));
							}
						}
						break;
					case Tn_Uint32:
						{
							// Read as uint32.
							uint32 NumberUint32;
							Reader << NumberUint32;
							Number = NumberUint32;
							if (Reader.HasDebugInfo())
							{
								Reader.AppendDebugInfo(FString::Printf(
									TEXT("%s=%u"),
									*Key,
									NumberUint32));
							}
						}
						break;
					case Tn_Double:
						{
							// Read as double.
							Reader << Number;
							if (Reader.HasDebugInfo())
							{
								Reader.AppendDebugInfo(FString::Printf(
									TEXT("%s=%f"),
									*Key,
									Number));
							}
							break;
						}
					case Tn_UInt64:
						{
							// flag=1 must have been written, so this key must NOT be in NumberSizeFromTypeTag.
							// Untrusted wire data: a flag/size mismatch means the stream is desynced, so bail
							// in every configuration and force a full resend.
							if (bNeedsSizeFromTag || PropBitSize <= static_cast<int32>(sizeof(ETsRepNumberDataType) * 8))
							{
								UE_LOG(LogTsRep, Error, TEXT("%ls: NS_Number Tn_UInt64 desync for key[%s]: bNeedsSizeFromTag=%d, PropBitSize=%d. Object[%s], ReaderPosBits:%lld. Aborting deserialize."),
									ANSI_TO_TCHAR(__FUNCTION__), *Prop.Key, bNeedsSizeFromTag ? 1 : 0, PropBitSize, *Object->GetName(), Reader.GetPosBits());
								Reader.SetError();
								bReadSomething = false;
								return;
							}
							// Read as uint64.
							uint64 ValueUInt64 = 0;
							for (int32 i = 0; i < PropBitSize - sizeof(ETsRepNumberDataType) * 8; ++i)
							{
								ValueUInt64 <<= 1;
								if (Reader.ReadBit())
								{
									ValueUInt64 |= 1;
								}
							}
							Number = ValueUInt64;
							if (Reader.HasDebugInfo())
							{
								Reader.AppendDebugInfo(FString::Printf(
									TEXT("%s=%llu"),
									*Key,
									ValueUInt64));
							}
							break;
						}
					default:
						// Untrusted wire data: unknown NS_Number type tag means the stream is desynced.
						// Bail in every configuration and force a full resend.
						UE_LOG(LogTsRep, Error, TEXT("%ls: NS_Number unknown type tag for Object[%s] Key[%s], NumberDataType:%d. Aborting deserialize. - <Properties Details> - %s"),
							ANSI_TO_TCHAR(__FUNCTION__), *Object->GetName(), *Prop.Key, NumberDataType, *ToString());
						Reader.SetError();
						bReadSomething = false;
						return;
					}
					if (GIsNpDebugEnabled)
					{
						UE_LOG(LogTsRep, Log, TEXT(" - Optimized[%s = %f]: PropBitSize[%zu] > ActualBitSize[%d]."),
							   *Prop.Key, Number,
							   sizeof(Number) * 8, PropBitSize);
					}
				}
				if (bChanged)
				{
					bReadSomething |= PushSerializedDataToObject(Object, Key, Type, Number, (PropBitSize + 7) / 8, PropertyIndex);
				}
				break;
			}
		case NS_String:
			{
				FString Str;
				//if (ChangedBitListNumber & 1 << PropertyIndex)
				if (PropertyIndex < ChangedBitList.Num() && ChangedBitList[PropertyIndex])
				{
					if (PropBitSizes[Prop.Index] == 0)
					{
						// Empty String.
					}
					else
					{
						Reader << Str;
						if (Reader.HasDebugInfo())
						{
							Reader.AppendDebugInfo(FString::Printf(
								TEXT("%s=%s"),
								*Key,
								*Str));
						}
					}
				}
				if (bChanged)
				{
					bReadSomething |= PushSerializedDataToObject(Object, Key, Type, Str, (PropBitSize + 7) / 8, PropertyIndex);
				}
				break;
			}
		case NS_BigInt:case NS_BigUInt:
			{
				if (PropBitSize > 0)
				{
					int64 BigInt = 0;
					Reader << BigInt;
					if (Reader.HasDebugInfo())
					{
						Reader.AppendDebugInfo(FString::Printf(
							TEXT("%s=%lld"),
							*Key,
							BigInt));
					}
					if (bChanged)
					{
						bReadSomething |= PushSerializedDataToObject(Object, Key, Type, BigInt, (PropBitSize + 7) / 8, PropertyIndex);
					}
				}
				break;
			}
		case NS_Bool:
			{
				uint8 Bool = false;
				if (PropBitSize > 0)
				{
					Reader << Bool;
					if (Reader.HasDebugInfo())
					{
						Reader.AppendDebugInfo(FString::Printf(
							TEXT("%s=%s"),
							*Key,
							Bool ? TEXT("true") : TEXT("false")));
					}
				}
				if (bChanged)
				{
					bReadSomething |= PushSerializedDataToObject(Object, Key, Type, Bool, (PropBitSize + 7) / 8, PropertyIndex);
				}
				break;
			}
		case NS_Vector:
			{
				if (PropBitSize > 0)
				{
					FVector Vector;
					Reader << Vector;
					if (Reader.HasDebugInfo())
					{
						Reader.AppendDebugInfo(FString::Printf(
							TEXT("%s=%s"),
							*Key,
							*Vector.ToString()));
					}
					if (bChanged)
					{
						if (GAvoidPushingIdenticalBufferDataEnabled &&
							!PushRawStruct(Key, &Vector, sizeof(FVector)) &&
							!IsPushingIdenticalDataTimeOverdue(Key)) // Only check on short time interval.
						{
							UE_LOG(LogTsRep, Warning, TEXT("Ignore this Pushing [%s], for Key:[%s]'s New Value is Identical to The Old One, Delta Time:[%.2f]."),
								*UEnum::GetValueAsString(Prop.Type),
								*Key, GetPushingIdenticalDataInterval(Key));
						}
						else
						{
							bReadSomething |= PushSerializedDataToObject(Object, Key, Type, Vector, (PropBitSize + 7) / 8, PropertyIndex);
						}
					}
				}
				break;
			}
		case NS_Rotation:
			{
				FRotator Rotation;
				if (PropBitSize > 0)
				{
					Reader << Rotation;
					if (Reader.HasDebugInfo())
					{
						Reader.AppendDebugInfo(FString::Printf(
							TEXT("%s=%s"),
							*Key,
							*Rotation.ToString()));
					}
				}
				if (bChanged)
				{
					if (GAvoidPushingIdenticalBufferDataEnabled &&
						!PushRawStruct(Key, &Rotation, sizeof(Rotation)) &&
						!IsPushingIdenticalDataTimeOverdue(Key)) // Only check on short time interval.
					{
						UE_LOG(LogTsRep, Warning, TEXT("Ignore this Pushing [%s], for Key:[%s]'s New Value is Identical to The Old One, Delta Time:[%.2f]."),
							*UEnum::GetValueAsString(Prop.Type),
							*Key, GetPushingIdenticalDataInterval(Key));
					}
					else
					{
						bReadSomething |= PushSerializedDataToObject(Object, Key, Type, Rotation, (PropBitSize + 7) / 8, PropertyIndex);
					}
				}
				break;
			}
		case NS_Struct:case NS_UStruct:case NS_FRepMovement:
			{
				if (PropBitSize > 0 && bChanged)
				{
					auto PropByteSizeLeft = PropByteSize - (Reader.GetPosBits() - CurrentReaderNumBits + 7) / 8;
					TArray<uint8> TempBuffer;
					while (TempBuffer.Num() < PropByteSizeLeft)
					{
						uint8 Byte;
						Reader << Byte;
						TempBuffer.Add(Byte);
					}
					if (Reader.HasDebugInfo())
					{
						Reader.AppendDebugInfo(FString::Printf(
							TEXT("%s=<Size:%d>"),
							*Key,
							TempBuffer.Num()));
					}
					// Native structs check equality against decoded object state. Even
					// a repeated payload must acknowledge a successful application.
					if (Type == NS_Struct && GAvoidPushingIdenticalBufferDataEnabled &&
						!PushRawStruct(Key, TempBuffer.GetData(), TempBuffer.Num()) &&
						!IsPushingIdenticalDataTimeOverdue(Key)) // Only check on short time interval.
					{
						UE_LOG(LogTsRep, Warning, TEXT("Ignore this Pushing [%s], for Key:[%s]'s New Value is Identical to The Old One, Delta Time:[%.2f]."),
							*UEnum::GetValueAsString(Prop.Type),
							*Key, GetPushingIdenticalDataInterval(Key));
					}
					else
					{
						bReadSomething |= PushSerializedDataToObject(Object, Key, Type, TempBuffer, TempBuffer.Num(), PropertyIndex);
					}
				}
				break;
			}
		case NS_Object:
		{
			if (PropByteSize == sizeof(uint64))
			{
				uint64 ObjectId = 0;
				Reader << ObjectId;
				if (Reader.HasDebugInfo())
				{
					Reader.AppendDebugInfo(FString::Printf(
						TEXT("%s=%llu"),
						*Key,
						ObjectId));
				}
				if (bChanged)
				{
					// A nonzero object reference is not successfully applied until its target exists in
					// the client GuidCache. Previously the null resolution was dispatched and acked, and
					// PushObject cached the raw ObjectId; later reliable resends were then discarded as
					// identical. That converted a normal actor/NetGUID ordering race into a permanent null.
					UNetDriver* NetDriver = Cast<UNetDriver>(FTsRep::Cache().NetDriver);
					FNetworkGUID ObjectNetGUID;
					ObjectNetGUID.ObjectId = ObjectId;
					UObject* ResolvedObject = nullptr;
					const bool bGuidCacheAvailable = NetDriver && NetDriver->GuidCache.IsValid();
					if (ObjectId > 0 && bGuidCacheAvailable)
					{
						ResolvedObject = NetDriver->GuidCache->GetObjectFromNetGUID(ObjectNetGUID, false);
					}
#if WITH_DEV_AUTOMATION_TESTS
					if (ObjectId > 0 && GTsRepObjectReferenceResolverTestDelegate.IsBound())
					{
						ResolvedObject = GTsRepObjectReferenceResolverTestDelegate.Execute(ObjectId, ResolvedObject);
					}
#endif

					if (ObjectId > 0 && !ResolvedObject)
					{
						bDeferredObjectReference = true;
						bAnyDeferredObjectReference = true;
						const double NowSeconds = FPlatformTime::Seconds();
						FPendingObjectReferenceState& PendingState = PendingObjectReferenceStates.FindOrAdd(Key);
						if (PendingState.ObjectId != ObjectId)
						{
							PendingState = FPendingObjectReferenceState();
							PendingState.ObjectId = ObjectId;
							PendingState.FirstSeenTimeSeconds = NowSeconds;
						}
						++PendingState.AttemptCount;

						// Log the first miss immediately, then once per second while reliable resend waits.
						if (PendingState.AttemptCount == 1 || NowSeconds - PendingState.LastLogTimeSeconds >= 1.0)
						{
							const bool bRegistered = bGuidCacheAvailable && NetDriver->GuidCache->IsGUIDRegistered(ObjectNetGUID);
							const bool bPending = bGuidCacheAvailable && NetDriver->GuidCache->IsGUIDPending(ObjectNetGUID);
							UE_LOG(LogTsRep, Warning,
								TEXT("[ObjectRef][ClientPending] Owner[%s] Key[%s] TargetGUID[%llu] Attempt[%d] WaitMs[%.0f] GuidCache[Available=%s Registered=%s Pending=%s]. Not applied or acked; reliable resend remains pending."),
								Object ? *Object->GetName() : TEXT("<null>"),
								*Key,
								ObjectId,
								PendingState.AttemptCount,
								(NowSeconds - PendingState.FirstSeenTimeSeconds) * 1000.0,
								bGuidCacheAvailable ? TEXT("true") : TEXT("false"),
								bRegistered ? TEXT("true") : TEXT("false"),
								bPending ? TEXT("true") : TEXT("false"));
							PendingState.LastLogTimeSeconds = NowSeconds;
						}
						break;
					}

					if (FPendingObjectReferenceState* PendingState = PendingObjectReferenceStates.Find(Key))
					{
						const double WaitMilliseconds = (FPlatformTime::Seconds() - PendingState->FirstSeenTimeSeconds) * 1000.0;
						UE_LOG(LogTsRep, Warning,
							TEXT("[ObjectRef][ClientResolved] Owner[%s] Key[%s] TargetGUID[%llu] Target[%s] Attempts[%d] WaitMs[%.0f]. Applying and acknowledging now."),
							Object ? *Object->GetName() : TEXT("<null>"),
							*Key,
							ObjectId,
							ResolvedObject ? *ResolvedObject->GetName() : TEXT("<null>"),
							PendingState->AttemptCount,
							WaitMilliseconds);
						PendingObjectReferenceStates.Remove(Key);
					}

					if (GAvoidPushingIdenticalBufferDataEnabled &&
						!PushObject(Key, ObjectId) &&
						!IsPushingIdenticalDataTimeOverdue(Key)) // Only check on short time interval.
					{
						UE_LOG(LogTsRep, Warning, TEXT("Ignore this Pushing [%s], for Key:[%s]'s New Value is Identical to The Old One, Delta Time:[%.2f]."),
							*UEnum::GetValueAsString(Prop.Type),
							*Key, GetPushingIdenticalDataInterval(Key));
					}
					else
					{
						bReadSomething |= PushSerializedDataToObject(Object, Key, Type, ObjectId, PropByteSize, PropertyIndex);
					}
				}
			}
			break;
		}
		default: ;
		}
		if (bChanged && !bDeferredObjectReference && (PropByteSize > 0 || !IsFixedSizeType(Type)))
		{
			LastPushedToObjectTimeList.FindOrAdd(Key) = FPlatformTime::Seconds();
		}
		DataBitsReceived.FindOrAdd(PropertyIndex) += PropBitSize;
		++PropertyIndex;

		// Validate PropertyIndex hasn't overflowed
		checkf(PropertyIndex < TNumericLimits<uint8>::Max(),
			TEXT("PropertyIndex overflow! PropertyIndex=%d, Object=%s, Key=%s, Type=%s, TotalProperties=%d"),
			PropertyIndex,
			*Object->GetName(),
			*Key,
			*UEnum::GetValueAsString(Type),
			PropertiesMap.Num())

		// Validate that we read exactly the expected number of bits. This was a checkf, which crashed the
		// client whenever a payload disagreed with the archive layout it was decoded against — a network
		// condition (wrong-object resolve, corruption, truncation), not a local invariant. The pre-read
		// guard above catches the common case before any bits are consumed; this is the backstop for the
		// paths whose size is only known mid-read (NS_Number's type tag, NS_String's inner length). Report
		// and bail so the caller's resend path engages.
		const int64 ActualBitsRead = Reader.GetPosBits() - CurrentReaderNumBits;
		if (Reader.IsError() || ActualBitsRead != PropBitSize)
		{
			UE_LOG(LogTsRep, Error,
				TEXT("%ls: Bit size mismatch — aborting deserialize. Property=%s, Object=%s, Type=%s, Expected=%d bits, ActualRead=%lld bits, Difference=%lld, PropertyIndex=%d, ReaderPos=%lld, CurrentReaderPos=%lld, ReaderNumBits=%lld, ReaderError=%s. Archive[PropertiesCount=%d, PropertiesHash=%s]. The payload was written against a different property layout, or is truncated/corrupt."),
				ANSI_TO_TCHAR(__FUNCTION__),
				*Key,
				*Object->GetName(),
				*UEnum::GetValueAsString(Type),
				PropBitSize,
				ActualBitsRead,
				ActualBitsRead - PropBitSize,
				PropertyIndex,
				Reader.GetPosBits(),
				CurrentReaderNumBits,
				Reader.GetNumBits(),
				Reader.IsError() ? TEXT("true") : TEXT("false"),
				PropertiesMap.Num(),
				*CalculatePropertiesHash());
			Reader.SetError();
			bReadSomething = false;
			return;
		}
	}

	// Reached the end without a decode error, so classify the successful outcomes. MaxChangedBitIndex
	// is -1 exactly when the mask selected no property at all: the payload was well-formed and simply
	// had nothing in it. That must not be reported as a failure - see ETsRepApplyOutcome.
	if (bReadSomething)
	{
		// Applied means "this object is now in sync with the payload". If a reference was deferred
		// along the way that is not true, and saying so would hide a half-applied object behind a
		// clean success. The caller still treats this as consumed - see AppliedWithDeferredReferences.
		OutOutcome = bAnyDeferredObjectReference
			? ETsRepApplyOutcome::AppliedWithDeferredReferences
			: ETsRepApplyOutcome::Applied;
	}
	else if (MaxChangedBitIndex < 0)
	{
		// A zero mask is only a genuine empty delta if the mask *is* the whole payload. Anything
		// beyond it means the sender wrote against a different layout, or the packet is damaged -
		// accepting that would acknowledge and discard the trailing data.
		OutOutcome = IsAtCanonicalPayloadEnd(Reader)
			? ETsRepApplyOutcome::NoChangedProperties
			: ETsRepApplyOutcome::DecodeFailed;
	}
	else
	{
		// Properties were selected but none reached the object - e.g. an NS_Object reference awaiting
		// its NetGUID. Retrying these same bytes is the recovery path.
		OutOutcome = ETsRepApplyOutcome::NothingApplied;
	}

	// Final summary line: how many bits were consumed in total.
	if (Reader.HasDebugInfo())
	{
		Reader.AppendDebugInfo(FString::Printf(
			TEXT("BitsConsumed=%lld ReaderPos=%lld ReaderNumBits=%lld"),
			Reader.GetPosBits(),
			Reader.GetPosBits(),
			Reader.GetNumBits()));
	}
}

bool FTsRepArchive::PushSerializedDataToObject(UObject* InObj, const FString& InKey, const ETsNetSerializationParamType ParamType, auto& InDataValue, int32 InDataSize, const int32 InPropertyIndex)
{
	if (!InObj)
	{
		return false;
	}

	bool bApplied = false;
#if WITH_DEV_AUTOMATION_TESTS
	if (GTsRepScalarApplyDelegate.IsBound())
	{
		bApplied = GTsRepScalarApplyDelegate.Execute(InObj, InKey, ParamType, &InDataValue, InDataSize);
	}
#endif
	if (!bApplied)
	{
		ITsRepExecObject* Target = Cast<ITsRepExecObject>(InObj);
		bApplied = Target && Target->ExecuteDelegate(InKey, &InDataValue, ParamType, InDataSize);
	}
	if (bApplied)
	{
		if (!IsRunningDedicatedServer())
		{
			// Don't need to Ack on the Server.
			if (const uint64 PlayerId = FTsRepUtils::GetUniqueNumberFromClient();
				PlayerId > 0) // Is valid Connection.
			{
				if (const auto Interface = Cast<ITsRepExecObject>(InObj))
				{
					Interface->Ack(this, PlayerId, InPropertyIndex);
				}
				else
				{
					UE_LOG(LogTsRep, Log, TEXT("[%s:%s] Don't have Net Serialization Interface."),
						*InKey,
						*InObj->GetName());
				}
			}
		}
		return true;
	}
	return false;
}

int32 CountDecimalPlaces(double Value)
{
	int32 Count = 0;
	while (Value != static_cast<int64>(Value))
	{
		Value *= 10;
		++Count;
	}
	return Count;
}

bool FTsRepArchive::NeedSentImmediately(const uint64 UniqueNetIdRepl) const
{
	const FChangeListData* ChangeListData = ChangedList.Find(UniqueNetIdRepl);
	return !ChangeListData || (!ChangeListData->bHasState && !HashAcked.FindRef(UniqueNetIdRepl));
}

FTsRepPreparedWrite FTsRepArchive::PrepareWriteForRecipient(const uint64 InPlayerUniqueId,
	const bool bApplyAutonomousReliable)
{
	FTsRepPreparedWrite Result;
	Result.SourceArchive = this;
	Result.PlayerUniqueId = InPlayerUniqueId;
	Result.bApplyAutonomousReliable = bApplyAutonomousReliable;

	// InitChangedList rebuilds Changed from EverChangedBitList. Filtering before that rebuild would
	// either be discarded or, worse, let WritePrepared serialize newly-created unfiltered bits.
	if (NeedSentImmediately(InPlayerUniqueId))
	{
		return Result;
	}

#if UE_EDITOR
	// Legacy Write runs this after LOD/GUID validation and before recipient filtering. Prepared
	// failures do not enter Write, so keep that diagnostic ordering here and avoid running it twice.
	DebugCheck();
#endif

	FChangeListData* ChangeListData = ChangedList.Find(InPlayerUniqueId);
	if (!ChangeListData)
	{
		// Defensive fallback. NeedSentImmediately above makes this unreachable without re-entrant
		// mutation, but legacy initialization remains the only safe recovery if it ever occurs.
		return Result;
	}
	if (PropertiesMap.Num() <= 0)
	{
		Result.Status = ETsRepWritePreparationStatus::NoProperties;
		return Result;
	}
	if (!ChangeListData->HasChanged())
	{
		// Do not run the filter over a pending-only list: FChangeListData::Set also clears PendingChange,
		// whereas legacy Write returns here and leaves that deferred work eligible for reactivation.
		Result.Status = ETsRepWritePreparationStatus::NoChangeAfterLOD;
		return Result;
	}

	const bool bIsReplayClient = InPlayerUniqueId == REPLAY_CLIENT_UNIQUE_ID;
	int32 PropertyIndex = 0;
	for (const FTsRepPropertyInfo& Property : PropertiesMap)
	{
		if (!ShouldReplicatePropertyToRecipient(Property, bApplyAutonomousReliable, bIsReplayClient))
		{
			// Use the tracked transition, exactly like legacy Write. Direct bit writes would corrupt
			// ChangedCount and would fail to clear the corresponding pending bit.
			ChangeListData->Set(PropertyIndex, false);
		}
		++PropertyIndex;
	}

	Result.Status = ChangeListData->HasChanged()
		? ETsRepWritePreparationStatus::Ready
		: ETsRepWritePreparationStatus::AllRecipientFiltered;
	return Result;
}

bool FTsRepArchive::NeedsReplicationEvaluation(const uint64 InPlayerUniqueId) const
{
	const FChangeListData* ChangeListData = ChangedList.Find(InPlayerUniqueId);
	if (!ChangeListData)
	{
		return true;
	}
	if (!ChangeListData->bHasState && !HashAcked.FindRef(InPlayerUniqueId))
	{
		return true;
	}
	return ChangeListData->HasChanged() || ChangeListData->HasPendingChange();
}

void FTsRepArchive::InnerDoReliable(const uint64 UniqueNetIdRepl, const bool bApplyAutonomousReliable, TBitArray<>& CachedBitList)
{
}

void FTsRepArchive::ApplyLODFactor(const uint64 InPlayerUniqueId, float InRepUpdateDeltaFactor, uint32& OutBytesSkipped, int32* OutPropertiesDeferred)
{
	ApplyLODFactorAndCheckReliable(InPlayerUniqueId, InRepUpdateDeltaFactor, true, OutBytesSkipped, OutPropertiesDeferred);
}

bool FTsRepArchive::ApplyLODFactorAndCheckReliable(const uint64 InPlayerUniqueId, const float InRepUpdateDeltaFactor,
	const bool bApplyAutonomousReliable, uint32& OutBytesSkipped, int32* OutPropertiesDeferred)
{
	OutBytesSkipped = 0;
	if (OutPropertiesDeferred)
	{
		*OutPropertiesDeferred = 0;
	}
	FChangeListData* CachedBitListPtr = ChangedList.Find(InPlayerUniqueId);
	if (!CachedBitListPtr)
	{
		return false;
	}
	FChangeListData& CachedBitList = *CachedBitListPtr;
	const bool bApplyLOD = GIsReplicationFrequencyLimitationEnabled;
	const double CurrentTimeSeconds = bApplyLOD ? FPlatformTime::Seconds() : 0.0;
	int32 OutBitListCount = CachedBitList.Changed.Num();
	int32 DeferredCount = 0;
	int32 ReactivatedCount = 0;
	bool bContainsReliable = false;
	while (OutBitListCount--)
	{
		bool bChanged = CachedBitList.Changed[OutBitListCount];
		bool bPending = CachedBitList.PendingChange[OutBitListCount];
		if (!bApplyLOD && bPending)
		{
			// Disabling frequency limiting must flush work that was deferred while it was enabled.
			// Otherwise PendingChange stays set forever while Write sees no changed property.
			CachedBitList.ReactivatePendingChange(OutBitListCount);
			++ReactivatedCount;
			bChanged = true;
			bPending = false;
		}
		if (!bChanged && !bPending)
		{
			continue;
		}

		const FTsRepPropertyInfo& Property = PropertiesMap[OutBitListCount];
		if (bChanged &&
			((Property.ReliableType == Reliable_Autonomous && bApplyAutonomousReliable) ||
			 Property.ReliableType == Reliable_All))
		{
			bContainsReliable = true;
		}

		if (!bApplyLOD || Property.ReliableType != Reliable_None)
		{
			// Ignore Reliable Properties.
			continue;
		}

		const bool bShouldApplyLOD = CachedBitList.ShouldDefer(OutBitListCount, CurrentTimeSeconds, InRepUpdateDeltaFactor, GPropertyUpdateFrequency);
		// Don't need to send if the bit is not changed.
		if (bChanged && bShouldApplyLOD)
		{
			// Don't need to send.
			// Waiting to revert. Change both tracked bitsets through one transition so their O(1)
			// counts cannot diverge from the underlying data.
			CachedBitList.MoveChangedToPending(OutBitListCount);
			// Cumulate BytesSkipped.
			OutBytesSkipped += Property.GetSerializedDataSize();
			++DeferredCount;
			if (GIsLODDebugEnabled)
			{
				FString IPAndPort = FTsRepUtils::GetIPAndPortFromUniqueNumber(InPlayerUniqueId);
				UE_LOG(LogTsRep, Log, TEXT("[LOD Skip] Property: %s, Player: [%llu](%s), TimeSinceSend: %.3fs, DeltaFactor: %.2f, Threshold: %.3fs, BytesSkipped: %zu"),
					*Property.Key,
					InPlayerUniqueId,
					*IPAndPort,
					CurrentTimeSeconds - CachedBitList.ChangedTimeList[OutBitListCount],
					InRepUpdateDeltaFactor,
					GPropertyUpdateFrequency,
					Property.GetSerializedDataSize());
			}
		}
		// Revert to Changed from last LOD factor applied.
		if (InRepUpdateDeltaFactor > 0 && // If there's no LOD Configuration, do not apply Revertings.
			CachedBitList.IsPendingChanged(OutBitListCount) && !bShouldApplyLOD)
		{
			// Revert.
			CachedBitList.Set(OutBitListCount, true);
			++ReactivatedCount;
			// Clear Pending.
			CachedBitList.SetPending(OutBitListCount, false);
			if (GIsLODDebugEnabled)
			{
				FString IPAndPort = FTsRepUtils::GetIPAndPortFromUniqueNumber(InPlayerUniqueId);
				UE_LOG(LogTsRep, Log, TEXT("[LOD Revert] Property: %s, Player: [%llu](%s), TimeSinceSend: %.3fs, DeltaFactor: %.2f, Threshold: %.3fs"),
					*Property.Key,
					InPlayerUniqueId,
					*IPAndPort,
					CurrentTimeSeconds - CachedBitList.ChangedTimeList[OutBitListCount],
					InRepUpdateDeltaFactor,
					GPropertyUpdateFrequency);
			}
		}
	}
	if (OutPropertiesDeferred)
	{
		*OutPropertiesDeferred = DeferredCount;
	}
	// Emit once per archive/player LOD pass, never once per property in the hot traversal.
	INC_DWORD_STAT_BY(STAT_TsRep_LODChangedToPendingProperties, DeferredCount);
	INC_DWORD_STAT_BY(STAT_TsRep_LODPendingToChangedProperties, ReactivatedCount);
	return bContainsReliable;
}

ETsWriteStatus FTsRepArchive::Write(const uint64 UniqueNetIdRepl, FBitWriter& Writer, const bool bApplyAutonomousReliable TSREP_DEBUG_STR_OUT_PARAM_TAIL)
{
	return Write(UniqueNetIdRepl, Writer, bApplyAutonomousReliable, nullptr
		TSREP_DEBUG_STR_TAIL(OutDebugStr));
}

ETsWriteStatus FTsRepArchive::Write(const uint64 UniqueNetIdRepl, FBitWriter& Writer,
	const bool bApplyAutonomousReliable, ETsRepDeltaWriteOutcome* OutOutcome TSREP_DEBUG_STR_OUT_PARAM_TAIL)
{
	return WriteInternal(UniqueNetIdRepl, Writer, bApplyAutonomousReliable, false, OutOutcome
		TSREP_DEBUG_STR_TAIL(OutDebugStr));
}

ETsWriteStatus FTsRepArchive::WritePrepared(const uint64 UniqueNetIdRepl, FBitWriter& Writer,
	const bool bApplyAutonomousReliable, const FTsRepPreparedWrite& PreparedWrite,
	ETsRepDeltaWriteOutcome* OutOutcome TSREP_DEBUG_STR_OUT_PARAM_TAIL, FTsRepWriteBatch* Batch)
{
	const bool bValidPreparedTarget = PreparedWrite.IsReadyFor(this, UniqueNetIdRepl);
	checkf(bValidPreparedTarget,
		TEXT("WritePrepared received a token for a different archive/player or a non-ready result."));
	if (!bValidPreparedTarget)
	{
		// Shipping-safe recovery for an invalid caller: applying the legacy filter twice is harmless,
		// while skipping it for the wrong archive/player could put recipient-only data on the wire.
		return Write(UniqueNetIdRepl, Writer, bApplyAutonomousReliable, OutOutcome
			TSREP_DEBUG_STR_TAIL(OutDebugStr));
	}
	checkf(PreparedWrite.bApplyAutonomousReliable == bApplyAutonomousReliable,
		TEXT("WritePrepared received a recipient-filter selector that differs from its token."));
	// Archive3's command drain and archive-map mutation cannot run re-entrantly between Prepare and
	// this immediate consume. If that invariant changes, fall back at the caller instead of retaining
	// prepared tokens across an intervening operation. Use the selector captured by preparation so
	// Shipping also remains safe if a future caller accidentally passes a mismatched value.
	checkSlow(!NeedSentImmediately(UniqueNetIdRepl));
	return WriteInternal(UniqueNetIdRepl, Writer, PreparedWrite.bApplyAutonomousReliable, true, OutOutcome
		TSREP_DEBUG_STR_TAIL(OutDebugStr), Batch);
}

ETsWriteStatus FTsRepArchive::WriteInternal(const uint64 UniqueNetIdRepl, FBitWriter& Writer,
	const bool bApplyAutonomousReliable, const bool bRecipientFilterPrepared,
	ETsRepDeltaWriteOutcome* OutOutcome TSREP_DEBUG_STR_OUT_PARAM_TAIL, FTsRepWriteBatch* Batch)
{
	SCOPE_CYCLE_COUNTER(STAT_TsRep_Write);
#if UE_EDITOR
	if (!bRecipientFilterPrepared)
	{
		DebugCheck();
	}
#endif
	if (OutOutcome)
	{
		*OutOutcome = ETsRepDeltaWriteOutcome::NotAttempted;
	}
	ETsWriteStatus RetValue = WriteStatus_Success;
	bool bFirstSend = false;
	if (!bRecipientFilterPrepared)
	{
		bFirstSend = NeedSentImmediately(UniqueNetIdRepl);
		if (bFirstSend)
		{
			// First time, check net connections.
			// First time, must send.
			if (!InitChangedList(UniqueNetIdRepl))
			{
				if (OutOutcome)
				{
					*OutOutcome = ETsRepDeltaWriteOutcome::InitFailedOrNoProperties;
				}
				return WriteStatus_None;
			}
			RetValue = WriteStatus_FirstTimeSuccess;
			ChangedList.FindChecked(UniqueNetIdRepl).bHasState = true;
		}
	}
	FChangeListData* CachedBitListPtr = ChangedList.Find(UniqueNetIdRepl);
	check(CachedBitListPtr);
	if (PropertiesMap.Num() <= 0 || !CachedBitListPtr->HasChanged())
	{
		if (OutOutcome)
		{
			*OutOutcome = PropertiesMap.Num() <= 0 || bFirstSend
				? ETsRepDeltaWriteOutcome::InitFailedOrNoProperties
				: ETsRepDeltaWriteOutcome::NoChangeAfterLOD;
		}
		// Early return.
		return WriteStatus_None;
	}
	FChangeListData& CachedBitList = *CachedBitListPtr;
	if (!bRecipientFilterPrepared)
	{
		const bool bIsReplayClient = UniqueNetIdRepl == REPLAY_CLIENT_UNIQUE_ID;
		int32 PropertyIndex = 0;
		for (const FTsRepPropertyInfo& Property : PropertiesMap)
		{
			if (!ShouldReplicatePropertyToRecipient(Property, bApplyAutonomousReliable, bIsReplayClient))
			{
				CachedBitList.Set(PropertyIndex, false);
			}
			++PropertyIndex;
		}
	}
	if (!CachedBitList.HasChanged())
	{
		if (OutOutcome)
		{
			*OutOutcome = bRecipientFilterPrepared
				? ETsRepDeltaWriteOutcome::NoChangeAfterLOD
				: ETsRepDeltaWriteOutcome::AllRecipientFiltered;
		}
		// No Changed, don't need to write.
		return WriteStatus_None;
	}
	// Compare the exact post-filter mask, never the pre-filter dirtiness. A
	// different owner or LOD may need a different set of fields on the same actor.
	FTsRepWriteBatch::FDelta* Cached = nullptr;
	uint32 Mask = 0;
	const int32 FieldCount = CachedBitList.Changed.Num();
	if (Batch && FieldCount > 0 && FieldCount <= 32 && Writer.GetNumBits() == 0
#if !UE_BUILD_SHIPPING
		&& OutDebugStr.IsEmpty() && !FTsRep::Cache().bIsNetProfileEnabled
#endif
	)
	{
		Mask = CachedBitList.Changed.GetData()[0] & (MAX_uint32 >> (32 - FieldCount));
		Cached = &Batch->Encoded.FindOrAdd(this);
	}
	FTsRepChangedPropertyIndices ChangedProperties;
	if (Cached && Cached->Bits && Cached->Mask == Mask)
	{
		Writer.SerializeBits(Cached->Bytes, Cached->Bits);
		for (uint32 Pending = Mask; Pending; Pending &= Pending - 1)
		{
			ChangedProperties.Add(FMath::CountTrailingZeros(Pending));
		}
	}
	else
	{
		ChangedProperties = InnerWrite(CachedBitList.Changed, Writer TSREP_DEBUG_STR_TAIL(OutDebugStr));
		if (Cached && !Writer.IsError() && Writer.GetNumBytes() <= sizeof(Cached->Bytes))
		{
			Cached->Mask = Mask;
			Cached->Bits = static_cast<uint16>(Writer.GetNumBits());
			FMemory::Memcpy(Cached->Bytes, Writer.GetData(), Writer.GetNumBytes());
		}
	}
	if (ChangedProperties.Num() == 0)
	{
		if (OutOutcome)
		{
			*OutOutcome = ETsRepDeltaWriteOutcome::InnerWriteEmpty;
		}
		return WriteStatus_None;
	}
	// Save the changed bit and detect whether a Reliable_Always property was written.
	const double SerializedAt = FPlatformTime::Seconds();
	for (int32 ChangedIndex : ChangedProperties)
	{
		CachedBitList.MarkSerialized(ChangedIndex, SerializedAt);
		if (RetValue == WriteStatus_Success && GetReliableType(ChangedIndex) == ETsRepReliableType::Reliable_Always)
		{
			RetValue = WriteStatus_SuccessWithReliableAlways;
		}
	}
	InnerDoReliable(UniqueNetIdRepl, bApplyAutonomousReliable, CachedBitList.Changed);
	DataBitsSent += Writer.GetNumBits();
	CachedBitList.bJustPushed = false;
	bJustPushed = false;
	if (Writer.GetNumBits() == 0)
	{
		if (OutOutcome)
		{
			*OutOutcome = ETsRepDeltaWriteOutcome::EmptyWriter;
		}
		RetValue = WriteStatus_None;
	}
	else if (OutOutcome)
	{
		*OutOutcome = ETsRepDeltaWriteOutcome::Serialized;
	}
	return RetValue;
}

bool FTsRepArchive::UniversalWrite(TBitArray<>& InBitList, FBitWriter& Writer TSREP_DEBUG_STR_OUT_PARAM_TAIL)
{
	int32 Count = 0;
	for (const auto& Item : PropertiesMap)
	{
		if (Item.LifetimeCondition == COND_AutonomousOnly)
		{
			// Only Replicated to Self, do not need to Replicate Universally.
			InBitList[Count] = false;
		}
		++Count;
	}
	return InnerWrite(InBitList, Writer TSREP_DEBUG_STR_TAIL(OutDebugStr)).Num() > 0;
}

// Appends one property's value trace to the current DebugValueStr. Shipping compiles the whole
// statement away - no Printf, no FString temporary, no branch - so the trace costs nothing there.
// Only valid inside InnerWrite, where bBuildDebugStr and DebugValueStr are in scope.
#if UE_BUILD_SHIPPING
#define TSREP_DBG_VAL(...)
#else
#define TSREP_DBG_VAL(...) if (bBuildDebugStr) { DebugValueStr.Append(FString::Printf(__VA_ARGS__)); }
#endif

FTsRepChangedPropertyIndices FTsRepArchive::InnerWrite(const TBitArray<>& InBitList, FBitWriter& Writer TSREP_DEBUG_STR_OUT_PARAM_TAIL)
{
	SCOPE_CYCLE_COUNTER(STAT_TsRep_InnerWrite);
	INC_DWORD_STAT(STAT_TsRep_InnerWriteCalls);
	INC_DWORD_STAT_BY(STAT_TsRep_InnerWriteSourceBits, InBitList.Num());
	FTsRepChangedPropertyIndices ChangedIndices;
	// Property indices are uint8 on the wire and AddNetType caps the archive below 256 entries.
	// Keep the common struct subset inline so enabling the conditional scan scope adds no heap work.
	TArray<uint8, TInlineAllocator<32>> ChangedStructIndices;
	for (TConstSetBitIterator<> It(InBitList); It; ++It)
	{
		const int32 Index = It.GetIndex();
		ChangedIndices.Add(Index);
		if (PropertiesMap[Index].Type == NS_Struct)
		{
			ChangedStructIndices.Add(static_cast<uint8>(Index));
		}
	}
	INC_DWORD_STAT_BY(STAT_TsRep_InnerWriteSourceSetBits, ChangedIndices.Num());
#if !UE_BUILD_SHIPPING
	// Whether to build the per-property trace at all. Hoisted out of the serialize loop so the
	// FString::IsEmpty / atomic-load pair is evaluated once per call instead of once per property.
	const bool bBuildDebugStr = !OutDebugStr.IsEmpty() || FTsRep::Cache().bIsNetProfileEnabled;
#endif
	uint32 StructZeroScanProperties = 0;
	uint64 StructZeroScanBytesExamined = 0;
	uint32 StructZeroAllZeroProperties = 0;
	{
		CONDITIONAL_SCOPE_CYCLE_COUNTER(STAT_TsRep_StructZeroScan, ChangedStructIndices.Num() > 0);
		// Check Zero
		for (const uint8 Index : ChangedStructIndices)
		{
			FTsRepPropertyInfo& Prop = PropertiesMap[Index];
			// Special Logic for TsStruct.
			bool bIsAllZero = true;
			const int32 PropByteSize = Prop.GetDataSize();
			++StructZeroScanProperties;
			for (int32 i = 0; i < PropByteSize; i++)
			{
				++StructZeroScanBytesExamined;
				if (const uint8* Buffer = static_cast<uint8*>(static_cast<void*>(static_cast<uint8*>(Prop.Data) + sizeof(uint8) * i));
					*Buffer != 0)
				{
					bIsAllZero = false;
					break;
				}
			}
			if (bIsAllZero)
			{
				++StructZeroAllZeroProperties;
				// SetPropBitSize(Prop.Key, 0);
				SetPropByteSize(Prop.Key, 0);
			}
		}
	}
	if (StructZeroScanProperties > 0)
	{
		INC_DWORD_STAT_BY(STAT_TsRep_StructZeroScanProperties, StructZeroScanProperties);
		INC_DWORD_STAT_BY(STAT_TsRep_StructZeroScanBytesExamined, StructZeroScanBytesExamined);
		INC_DWORD_STAT_BY(STAT_TsRep_StructZeroAllZeroProperties, StructZeroAllZeroProperties);
	}
	{
		// Pos 1: ChangeList.
		/*if (GIsUint32ChangeListEnabled)
		{
			uint32 ChangeListNumber = BitArrayToUint32(InBitList);
			Writer << ChangeListNumber;
		}
		else*/
		{
			SerializeChangedBitListCompact(Writer, InBitList, ChangedIndices);
		}
		// Pos 2: ChangeSize (variable-size properties only).
		// NS_Number optimization: instead of a uint16 size, write a 1-bit flag.
		//   0 = fixed-size subtype (receiver derives size from the type tag in Pos 3)
		//   1 = Tn_UInt64 variable-width (follow with uint16 size as before)
		// This saves 15 bits per changed non-UInt64 numeric property.
		for (const int32 Index : ChangedIndices)
		{
			FTsRepPropertyInfo& Prop = PropertiesMap[Index];
			if (Prop.Type == NS_Number)
			{
				FTsRepNumberData& NumberData = *Prop.GetValuePtr<FTsRepNumberData>();
				Prop.SetSerializedDataSize(GetNumberTypeActualSize(NumberData));
				const bool bIsUInt64 = NumberData.Type == Tn_UInt64;
				// Sanity: size must never equal the raw FTsRepNumberData struct size (would mean
				// GetNumberTypeActualSize didn't shrink it, which is a logic error).
				checkf(Prop.GetSerializedDataSize() != sizeof(FTsRepNumberData),
					TEXT("NS_Number size header equals raw struct size for key[%s] — GetNumberTypeActualSize failed to shrink"), *Prop.Key);
				// Sanity: the flag we're about to write must agree with the stored type tag.
				checkf(bIsUInt64 == (NumberData.Type == Tn_UInt64),
					TEXT("NS_Number UInt64 flag mismatch for key[%s]: bIsUInt64=%d, NumberData.Type=%d"), *Prop.Key, bIsUInt64, static_cast<int32>(NumberData.Type));
				Writer.WriteBit(bIsUInt64 ? 1u : 0u);
				if (bIsUInt64)
				{
					uint16 Value = Prop.GetSerializedDataSize();
					checkf(Value > 0 && Value <= sizeof(uint64) + sizeof(ETsRepNumberDataType),
						TEXT("NS_Number Tn_UInt64 size out of range for key[%s]: %u"), *Prop.Key, Value);
					Writer << Value;
				}
			}
			else if (!IsFixedSizeType(Prop.Type))
			{
				uint16 Value = Prop.GetSerializedDataSize();
				Writer << Value;
			}
		}
		if (PropertiesMap.Num() <= 0)
		{
			// Don't need to send.
			return {};
		}
	}
	uint64 SerializedValueBytes = 0;
	{
		SCOPE_CYCLE_COUNTER(STAT_TsRep_Serialize);
		// Pos 3 : Actual Values.
		for (const int32 Index : ChangedIndices)
		{
			FTsRepPropertyInfo& Prop = PropertiesMap[Index];
#if !UE_BUILD_SHIPPING
			FString DebugValueStr;
#endif
			const uint32 PropByteSize = Prop.GetSerializedDataSize();
				// const uint32 PropBitSize = Prop.GetSerializedDataSize() * 8;
				// const auto CurrentWriterNumBits = Writer.GetNumBits();
				const auto CurrentWriterNumBytes = Writer.GetNumBytes();
				switch (Prop.Type)
				{
				case NS_Number:
					{
						if (PropByteSize > 0)
						{
							FTsRepNumberData NumberData = *Prop.GetValuePtr<FTsRepNumberData>();
							auto Byte = static_cast<uint8>(NumberData.Type);
							Writer << Byte;
							switch (NumberData.Type)
							{
							case Tn_Float:
								{
									// Store as float.
									float ValueFloat = static_cast<float>(RoundToDecimalPlaces(NumberData.DoubleValue, 7));
									check(NumberData.DoubleValue - ValueFloat < GDoubleDeltaTolerance)
									Writer << ValueFloat;
									TSREP_DBG_VAL(TEXT("%s:%f"), *Prop.Key, ValueFloat)
								}
								break;
							case Tn_Uint8:
								{
// Write as uint8, range [0, 255].
									uint8 ValueUint8 = static_cast<uint8>(NumberData.DoubleValue);
									Writer << ValueUint8;
									TSREP_DBG_VAL(TEXT("%s:%u"), *Prop.Key, static_cast<uint32>(ValueUint8))
								}
								break;
							case Tn_Int8:
								{
// Write as int8, range [-128, -1].
									int8 ValueInt8 = static_cast<int8>(NumberData.DoubleValue);
									Writer << ValueInt8;
									TSREP_DBG_VAL(TEXT("%s:%d"), *Prop.Key, static_cast<int32>(ValueInt8))
								}
								break;
							case Tn_Int16:
								{
									int16 ValueInt16 = static_cast<int16>(NumberData.DoubleValue);
									Writer << ValueInt16;
									TSREP_DBG_VAL(TEXT("%s:%d"), *Prop.Key, static_cast<int32>(ValueInt16))
								}
								break;
							case Tn_Uint16:
								{
									uint16 ValueUint16 = static_cast<uint16>(NumberData.DoubleValue);
									Writer << ValueUint16;
									TSREP_DBG_VAL(TEXT("%s:%u"), *Prop.Key, static_cast<uint32>(ValueUint16))
								}
								break;
							case Tn_Int32:
								{
									int32 ValueInt32 = static_cast<int32>(NumberData.DoubleValue);
									Writer << ValueInt32;
									TSREP_DBG_VAL(TEXT("%s:%d"), *Prop.Key, ValueInt32)
								}
								break;
							case Tn_Uint32:
								{
									uint32 ValueUint32 = static_cast<uint32>(NumberData.DoubleValue);
									Writer << ValueUint32;
									TSREP_DBG_VAL(TEXT("%s:%d"), *Prop.Key, ValueUint32)
								}
								break;
							case Tn_Double:
								{
									Writer << NumberData.DoubleValue;
									TSREP_DBG_VAL(TEXT("%s:%f"), *Prop.Key, NumberData.DoubleValue)
									break;
								}
							case Tn_UInt64:
								{
									uint64 ValueUInt64 = static_cast<uint64>(NumberData.DoubleValue);
									if (PropByteSize - sizeof(ETsRepNumberDataType) == sizeof(uint64))
									{
										Writer << ValueUInt64;
									}
									else
									{
										const auto PropBitValueSize = (PropByteSize - sizeof(ETsRepNumberDataType)) * 8;
										for (int32 i = PropBitValueSize - 1; i >= 0; --i)
										{
											Writer.WriteBit(ValueUInt64 >> i & 1);
										}
									}
									/*
									if (PropBitValueSize / 8 * 8 != PropBitValueSize)
									{
										auto ModValue = (PropBitValueSize + 7) / 8 * 8 - PropBitValueSize;
										while (ModValue -- > 0)
										{
											Writer.WriteBit(ValueUInt64 >> (ModValue + PropBitValueSize) & 0);
										}
									}*/
									TSREP_DBG_VAL(TEXT("%s:%llu"), *Prop.Key, ValueUInt64)
								}
								break;
							default:
								check(0)
								break;
							}
							auto DeltaSize = Writer.GetNumBytes() - CurrentWriterNumBytes;
							if (DeltaSize > 0)
							{
								TSREP_DBG_VAL(TEXT("(%lld),"), DeltaSize)
							}
							// check(Writer.GetNumBits() - CurrentWriterNumBits <= (sizeof(ETsRepNumberDataType) + sizeof(double)) * 8)
							check(DeltaSize <= sizeof(ETsRepNumberDataType) + sizeof(double))

							if (GIsNpDebugEnabled)
							{
								UE_LOG(LogTsRep, Log, TEXT("%s : Key[%s]:%f, Type[%d], Bits[%lld]"),
									ANSI_TO_TCHAR(__FUNCTION__),
									*Prop.Key,
									NumberData.DoubleValue,
									static_cast<int32>(NumberData.Type),
									Writer.GetNumBits());
							}
						}
						break;
					}
				case NS_String:
					{
						if (PropByteSize == 0)
						{
							// Write Nothing.
							TSREP_DBG_VAL(TEXT("%s:,"), *Prop.Key)
						}
						else
						{
							if (PropByteSize > 0)
							{
								FString& StrValue = *Prop.GetValuePtr<FString>();
								Writer << StrValue;
								TSREP_DBG_VAL(TEXT("%s:%s,"), *Prop.Key, *StrValue)
							}
						}
						break;
					}
				case NS_BigInt:case NS_BigUInt:
					{
						if (PropByteSize > 0)
						{
							int64 BigIntValue = *Prop.GetValuePtr<int64>();
							{
								Writer << BigIntValue;
							}
							TSREP_DBG_VAL(TEXT("%s:%lld,"), *Prop.Key, BigIntValue)
						}
						break;
					}
				case NS_Bool:
					{
						if (PropByteSize > 0)
						{
							bool BoolValue = *Prop.GetValuePtr<bool>();
							{
								uint8 Byte = static_cast<uint8>(BoolValue);
								Writer << Byte;
							}
							TSREP_DBG_VAL(TEXT("%s:%d,"), *Prop.Key, BoolValue)
						}
						break;
					}
				case NS_Vector:
					{
						if (PropByteSize > 0)
						{
							FVector VectorValue = *Prop.GetValuePtr<FVector>();
							{
								Writer << VectorValue;
							}
							TSREP_DBG_VAL(TEXT("%s:%s,"), *Prop.Key, *VectorValue.ToString())
						}
						break;
					}
				case NS_Rotation:
					{
						if (PropByteSize > 0)
						{
							FRotator RotationValue = *Prop.GetValuePtr<FRotator>();
							{
								Writer << RotationValue;
							}
							TSREP_DBG_VAL(TEXT("%s:%s,"), *Prop.Key, *RotationValue.ToString())
						}
						break;
					}
				case NS_Struct:case NS_UStruct:case NS_FRepMovement:
					{
						bool bIsAllZero = Prop.Type == NS_Struct && PropByteSize > 0;
						void* BufferPtr = Prop.Data;
						for (uint32 i = 0; i < PropByteSize; i++)
						{
							uint8* Buffer = static_cast<uint8*>(static_cast<void*>(static_cast<uint8*>(BufferPtr) + i * sizeof(uint8)));
							if (*Buffer != 0)
							{
								bIsAllZero = false;
							}
							Writer << *Buffer;
						}
						if (bIsAllZero)
						{
							UE_LOG(LogTsRep, Error, TEXT("%s Buffer is All zero [%s]."),
								ANSI_TO_TCHAR(__FUNCTION__),
								*Prop.Key);
						}
						TSREP_DBG_VAL(TEXT("%s:%uB,"), *Prop.Key, PropByteSize)
						break;
					}
				case NS_Object:
				{
					if (PropByteSize == sizeof(uint64))
					{
						uint64 ObjectIdValue = *Prop.GetValuePtr<uint64>();
						{
							Writer << ObjectIdValue;
						}
						TSREP_DBG_VAL(TEXT("%s:%llu,"), *Prop.Key, ObjectIdValue)
					}
					break;
				}
				default: ;
				}
				const uint64 WrittenValueBytes = static_cast<uint64>(Writer.GetNumBytes() - CurrentWriterNumBytes);
#if !UE_BUILD_SHIPPING
				// Diagnostic-only invariant: if a trace was requested for THIS call and this property
				// actually serialized bytes, one of the TSREP_DBG_VAL branches must have run. It is a
				// log rather than a check() for two reasons, both of which made the old check() fire
				// on a healthy server:
				//   * It must test the SAME bBuildDebugStr the serialize switch saw. Re-reading the
				//     bIsNetProfileEnabled atomic here races with EnableNetProfile on the game thread:
				//     a false->true flip between the hoist at the top of InnerWrite and this line left
				//     DebugValueStr legitimately empty and took the DS down mid-frame.
				//   * A zero-byte property writes nothing at all (every type branch guards on
				//     PropByteSize > 0, and the all-zero sweep above forces NS_Struct sizes to 0), so
				//     an empty trace is the correct outcome there.
				//
				// Throttled to once per (key, type) per thread. This sits on the per-property write
				// path, so an actually-missing TSREP_DBG_VAL would otherwise log once per property per
				// object per player for as long as tracing is on -- the same log flood that forced the
				// divided-resend messages down to Verbose. One line per distinct offender is the whole
				// diagnostic; the repeats carry nothing. thread_local rather than a shared set because
				// InnerWrite runs on every replication thread and this must not take a lock; the set is
				// bounded by the number of distinct property keys, which is fixed at load time.
				if (bBuildDebugStr && DebugValueStr.IsEmpty() && WrittenValueBytes != 0)
				{
					static thread_local TSet<uint32> ReportedMissingTraceKeys;
					const uint32 OffenderHash = HashCombine(GetTypeHash(Prop.Key), GetTypeHash(static_cast<int32>(Prop.Type)));
					if (!ReportedMissingTraceKeys.Contains(OffenderHash))
					{
						ReportedMissingTraceKeys.Add(OffenderHash);
						UE_LOG(LogTsRep, Warning,
							TEXT("%s: serialized %llu bytes for key[%s] type[%d] but emitted no debug trace - missing TSREP_DBG_VAL in that type branch? (logged once per key+type per thread)"),
							ANSI_TO_TCHAR(__FUNCTION__),
							WrittenValueBytes,
							*Prop.Key,
							static_cast<int32>(Prop.Type));
					}
				}
#endif
				// checkf((Writer.GetNumBits() - CurrentWriterNumBits) / 8 * 8 == Writer.GetNumBits() - CurrentWriterNumBits, TEXT("%s(%d Bits) Wrote:%d Bits, PropBitSize:%d"), *Prop.Key, PropBitSize, Writer.GetNumBits() - CurrentWriterNumBits, PropBitSize)
				// checkf(Writer.GetNumBits() - CurrentWriterNumBits == PropBitSize, TEXT("%s(%d Bits) Wrote:%d Bits"), *Prop.Key, PropBitSize, Writer.GetNumBits() - CurrentWriterNumBits)
				checkf(WrittenValueBytes == PropByteSize, TEXT("%s(%u Bytes) Wrote:%llu Bytes"), *Prop.Key, PropByteSize, WrittenValueBytes)
				SerializedValueBytes += WrittenValueBytes;
#if !UE_BUILD_SHIPPING
			OutDebugStr.Append(DebugValueStr);
#endif
		}
	}
	INC_DWORD_STAT_BY(STAT_TsRep_SerializedValueBytes, SerializedValueBytes);
	return ChangedIndices;
}

#undef TSREP_DBG_VAL

TBitArray<> FTsRepArchive::GenerateFullChangedBits()
{
	return TBitArray<>(true, PropertiesMap.Num());
}

bool FTsRepArchive::WriteFullData(FBitWriter& Writer, const bool bInOwner TSREP_DEBUG_STR_OUT_PARAM_TAIL)
{
	// If replicated Replay Client,
	// Will treat as Owner.
	TBitArray<> FullDataChangedBits = GenerateFullChangedBits();
	int32 Count = 0;
	for (const auto& Item : PropertiesMap)
	{
		if ((Item.LifetimeCondition == COND_AutonomousOnly && !bInOwner) || // Only Replicated to Self.
			(Item.LifetimeCondition == COND_SkipOwner && bInOwner) || // Only Replicated to SimulatedProxy.
			Item.LifetimeCondition == COND_Never || // Don't need to Replicated.
			(Item.VisibleType == Visible_Owner && !bInOwner) || // Only visible to owner.
			(Item.VisibleType == Visible_NotOwner && bInOwner) || // Only visible to non-owner.
			 (!GIsSendEverChangedPropertiesWhenNewlyAddedEnabled && Count < EverChangedBitList.Num() && !EverChangedBitList[Count]) // Never Changed.
			)
		{
			FullDataChangedBits[Count] = false;
		}
		else
		{
#if !UE_BUILD_SHIPPING
			if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && Item.Key == GDebugSpecificObjectName)
			{
				UE_LOG(LogTsRep, Warning, TEXT("%s, Pending to Write Default Value[index:%d], Debug: Processing object '%s' that equal to debug string '%s'"),
					ANSI_TO_TCHAR(__FUNCTION__),
					Count,
					*Item.Key, *GDebugSpecificObjectName);
			}
#endif
		}
		++Count;
	}
	// Every property was filtered out for this player, so there is nothing to replicate. Return
	// without touching Writer: InnerWrite would still emit the change mask (a mode bit plus the mask
	// itself, which rounds up to at least one byte), and that byte-sized "empty" packet is exactly
	// what the receiver cannot distinguish from a damaged payload. Mirrors the ChangedCount == 0
	// early-out in Write().
	if (FullDataChangedBits.Find(true) == INDEX_NONE)
	{
		return false;
	}
	if (InnerWrite(FullDataChangedBits, Writer TSREP_DEBUG_STR_TAIL(OutDebugStr)).Num() > 0)
	{
		return true;
	}
	// InnerWrite emits the change mask before it knows whether any value follows, so a no-property
	// result still leaves those bits behind. Clear them so "the writer is empty" is an equivalent
	// test to "this returned false" - the PushObjData sites check the writer, not the return value.
	// Safe because every caller passes a freshly constructed writer.
	Writer.Reset();
	return false;
}

void FTsRepArchive::DebugCheck()
{
	if (!GIsNpDebugEnabled || !GIsNpExtraDebugEnabled)
	{
		return;
	}
	// bAcked
	for (const auto& Item : HashAcked)
	{
		if (Item.Value == false)
		{
			FString IPAndPort = FTsRepUtils::GetIPAndPortFromUniqueNumber(Item.Key);
			UE_LOG(LogTsRep, Log, TEXT("%s : PlayerId[%llu](%s) still not acked."),
				ANSI_TO_TCHAR(__FUNCTION__), Item.Key, *IPAndPort);
		}
	}
	// ChangedList
	for (auto& Item : ChangedList)
	{
		FString RetStr;
		for (int32 i = 0;i < Item.Value.Num(); ++i)
		{
			if (Item.Value[i])
			{
				RetStr += FString::Printf(TEXT("%s,"), *GetKey(i));
			}
		}
		if (!RetStr.IsEmpty())
		{
			FString IPAndPort = FTsRepUtils::GetIPAndPortFromUniqueNumber(Item.Key);
			UE_LOG(LogTsRep, Log, TEXT("%s : PlayerId[%llu](%s) Properties[%s] marked as Changed."),
				ANSI_TO_TCHAR(__FUNCTION__), Item.Key,
				*IPAndPort,
				*RetStr);
		}
	}
}

bool FTsRepArchive::IsPushingIdenticalDataTimeOverdue(const FString& InKey) const
{
	return GetPushingIdenticalDataInterval(InKey) > GIdenticalDataPushTimeoutDelta;
}

double FTsRepArchive::GetPushingIdenticalDataInterval(const FString& InKey) const
{
	if (LastPushedToObjectTimeList.Contains(InKey))
	{
		double CurrentTimeSeconds = FPlatformTime::Seconds();
		return CurrentTimeSeconds - LastPushedToObjectTimeList[InKey];
	}
	return TNumericLimits<double>::Max();
}

#if WITH_DEV_AUTOMATION_TESTS
bool FTsRepArchive::HasPendingObjectReferenceForTest(const FString& Key) const
{
	return PendingObjectReferenceStates.Contains(Key);
}

int32 FTsRepArchive::GetPendingObjectReferenceAttemptsForTest(const FString& Key) const
{
	if (const FPendingObjectReferenceState* State = PendingObjectReferenceStates.Find(Key))
	{
		return State->AttemptCount;
	}
	return 0;
}

bool FTsRepArchive::HasCachedObjectReferenceForTest(const FString& Key)
{
	return GetBufferValue(Key) != nullptr;
}

bool FTsRepArchive::HasAppliedObjectReferenceForTest(const FString& Key) const
{
	return LastPushedToObjectTimeList.Contains(Key);
}

void FTsRepArchive::SetReplicationEvaluationStateForTest(const uint64 InPlayerUniqueId, const bool bInHasState,
	const bool bInHashAcked, const bool bInChanged, const bool bInPendingChange)
{
	FChangeListData& ChangeListData = ChangedList.FindOrAdd(InPlayerUniqueId);
	const int32 NumFields = FMath::Max(1, PropertiesMap.Num());
	ChangeListData.Empty(NumFields);
	for (int32 Index = 0; Index < NumFields; ++Index)
	{
		ChangeListData.Add(bInChanged);
		ChangeListData.SetPending(Index, bInPendingChange);
	}
	ChangeListData.bHasState = bInHasState;
	HashAcked.FindOrAdd(InPlayerUniqueId) = bInHashAcked;
}

void FTsRepArchive::ClearReplicationEvaluationStateForTest(const uint64 InPlayerUniqueId)
{
	ChangedList.Remove(InPlayerUniqueId);
	HashAcked.Remove(InPlayerUniqueId);
}
#endif

void FTsRepArchive::DebugCheck(const uint64 InUniquePlayerId)
{
	if (HashAcked.Contains(InUniquePlayerId) ||
		ChangedList.Contains(InUniquePlayerId))
	{
		const uint64 ThreadId = FPlatformTLS::GetCurrentThreadId();
		FString IPAndPort = FTsRepUtils::GetIPAndPortFromUniqueNumber(InUniquePlayerId);
		UE_LOG(LogTsRep, Error, TEXT("[Thread: %llu] PlayerUniqueId[%llu](%s) not removed from this TsRepArchive."),
			ThreadId,
			InUniquePlayerId,
			*IPAndPort);
	}
}

bool FTsRepArchive::WasChanged(const uint64 NewPlayer)
{
	return ChangedList.FindChecked(NewPlayer).HasChanged();
}

bool FTsRepArchive::HasAnyChanged() const
{
	if (bJustPushed) return true;

	for (const auto& Pair : ChangedList)
	{
		if (Pair.Value.bJustPushed)
		{
			return true;
		}
	}
	return false;
}

bool FTsRepArchive::HasAnyChanged(uint64 InPlayerUniqueId) const
{
	if (const FChangeListData* CachedBitList = ChangedList.Find(InPlayerUniqueId))
	{
		return CachedBitList->HasChanged();
	}
	return false;
}

bool FTsRepArchive::HasAnyChanged(TBitArray<>& OutBitList)
{
	bool bRet = false;
	for (auto ListIter : ChangedList)
	{
		for (int32 i = 0;i < ListIter.Value.Num(); ++i)
		{
			if (i >= OutBitList.Num())
			{
				OutBitList.Add(false);
			}
			if (ListIter.Value[i])
			{
				OutBitList[i] = true;
				bRet = true;
			}
		}
	}
	return bRet;
}

bool FTsRepArchive::IsEverAcked() const
{
	for (const auto& Item: HashAcked)
	{
		if (Item.Value)
		{
			return true;
		}
	}
	return false;
}

bool FTsRepArchive::NeedToAcked(const uint64 InPlayerUniqueId) const
{
	return false;
}

bool FTsRepArchive::IsChangeListContainsReliable(const uint64 InPlayerUniqueId)
{
	return IsChangeListContainsReliable(InPlayerUniqueId, true);
}

bool FTsRepArchive::IsChangeListContainsReliable(const uint64 InPlayerUniqueId, const bool bApplyAutonomousReliable)
{
	const FChangeListData* CachedBitList = ChangedList.Find(InPlayerUniqueId);
	if (!CachedBitList)
	{
		return false;
	}
	for (TConstSetBitIterator<> It(CachedBitList->Changed); It; ++It)
	{
		const FTsRepPropertyInfo& Item = PropertiesMap[It.GetIndex()];
		if (Item.ReliableType == Reliable_Autonomous && bApplyAutonomousReliable)
		{
			// Only Replicated to Self.
			return true;
		}
		if (Item.ReliableType == Reliable_All)
		{
			return true;
		}
	}
	return false;
}

int32 FTsRepArchive::GetPendingAckedCount(const uint64 InPlayerUniqueId) const
{
	SCOPE_CYCLE_COUNTER(STAT_TsRep_GetPendingAckedCount)
	return 0;
}

FBlueprintVariableRepData::FBlueprintVariableRepData(ETsNetSerializationParamType InType, const FProperty* InProperty, const ELifetimeCondition InLifetimeCondition, bool bInNeedCompare)
{
	Type = InType;
	Property = const_cast<FProperty*>(InProperty);
	LifetimeCondition = InLifetimeCondition;
	bNeedCompare = GIsDoCompareAlwaysEnabled ? true : bInNeedCompare;
}

TArray<uint8> FBlueprintVariableRepData::GetStruct(const UObject* InObj) const
{
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_GetStruct);
	const auto* StructProperty = CastFieldChecked<FStructProperty>(Property);
	auto* Ops = StructProperty->Struct->GetCppStructOps();
	void* Address = const_cast<void*>(StructProperty->ContainerPtrToValuePtr<void>(InObj));
	FBitWriter Writer(0, true);
	bool bSuccess = false;
	if (!Ops || !Ops->NetSerialize(Writer, nullptr, bSuccess, Address) || !bSuccess || Writer.IsError()) return {};
	return TArray<uint8>(Writer.GetData(), static_cast<int32>(Writer.GetNumBytes()));
}

double FBlueprintVariableRepData::GetNumber(const UObject* InObj) const
{
	const FEnumProperty* Enum = CastField<FEnumProperty>(Property);
	const FNumericProperty* Number = Enum ? Enum->GetUnderlyingProperty() : CastFieldChecked<FNumericProperty>(Property);
	const void* Address = Property->ContainerPtrToValuePtr<void>(InObj);
	if (Number->IsFloatingPoint()) return Number->GetFloatingPointPropertyValue(Address);
	return double(Number->GetSignedIntPropertyValue(Address));
}

bool FBlueprintVariableRepData::IsIdentical(UObject* InObj) const
{
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_IsIdentical);
	if (LifetimeCondition == COND_AutonomousOnly && !FTsRepUtils::GetUniqueNumberFromObj(InObj)) return true;
	if (GIsTsRepThreadAlwaysPushEnabled) return false;
	if (Type == NS_UStruct || Type == NS_FRepMovement) return Snapshot == GetStruct(InObj);
	if (Type == NS_String) return StringSnapshot == *Property->ContainerPtrToValuePtr<FString>(InObj);
	if (Type == NS_Bool) return BoolSnapshot == CastFieldChecked<FBoolProperty>(Property)->GetPropertyValue_InContainer(InObj);
	return FMemory::Memcmp(ScalarSnapshot, Property->ContainerPtrToValuePtr<void>(InObj), Property->GetSize()) == 0;
}

void FBlueprintVariableRepData::Push(UObject* InObj)
{
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Push_RepData);
	check(IsRunningDedicatedServer() && IsInGameThread());
	const auto& Workers = FTsRep::Thread().GetActiveObjPlayerThreadTypes();
	if (Workers.IsEmpty()) return;
	const auto Id = FTsRepUtils::GetUniqueID(InObj);
	const FString Key = Property->GetName();
	switch (Type)
	{
	case NS_UStruct:
	case NS_FRepMovement:
		Snapshot = GetStruct(InObj);
		if (Snapshot.IsEmpty()) return;
		for (const auto Worker : Workers) FTsRep::Thread()[Worker]->PushUStruct(Id, Key, Snapshot, Type);
		break;
	case NS_Bool:
		BoolSnapshot = CastFieldChecked<FBoolProperty>(Property)->GetPropertyValue_InContainer(InObj);
		for (const auto Worker : Workers) FTsRep::Thread()[Worker]->PushBool(Id, Key, BoolSnapshot);
		break;
	case NS_String:
		StringSnapshot = *Property->ContainerPtrToValuePtr<FString>(InObj);
		for (const auto Worker : Workers) FTsRep::Thread()[Worker]->PushStr(Id, Key, StringSnapshot);
		break;
	case NS_Number:
	case NS_BigInt:
	{
		check(Property->GetSize() <= sizeof(ScalarSnapshot));
		FMemory::Memcpy(ScalarSnapshot, Property->ContainerPtrToValuePtr<void>(InObj), Property->GetSize());
		if (Type == NS_Number)
		{
			const double Value = GetNumber(InObj);
			for (const auto Worker : Workers) FTsRep::Thread()[Worker]->PushNumber(Id, Key, Value);
		}
		else
		{
			int64 Value;
			FMemory::Memcpy(&Value, ScalarSnapshot, sizeof(Value));
			for (const auto Worker : Workers) FTsRep::Thread()[Worker]->PushBigInt(Id, Key, Value, Type);
		}
		break;
	}
	default:
		return;
	}
	bPublished = true;
}

FString FBlueprintVariableRepData::GetKey() const
{
	return Property->GetName();
}

void FTsRepWriter::SerializeNetGUIDPairData(const ISerializableNetData& InPairData)
{
	InPairData.Write(*this);
}

uint64 FTsRepArchive::GetPropertiesFingerprint() const
{
	if (!bPropertiesFingerprintDirty)
	{
		return PropertiesFingerprint;
	}

	// Stable FNV-1a over the exact ordered schema. Do not use GetTypeHash(FString): that is an
	// in-process container hash, not a cross-build wire identity. Scalar values are folded a byte at
	// a time in a fixed order so the result is independent of host endianness and enum width.
	constexpr uint64 FNV_OFFSET = 14695981039346656037ULL;
	constexpr uint64 FNV_PRIME = 1099511628211ULL;
	uint64 Hash = FNV_OFFSET;
	auto HashByte = [&](const uint8 Byte)
	{
		Hash ^= Byte;
		Hash *= FNV_PRIME;
	};
	auto HashUInt64 = [&](const uint64 Value)
	{
		for (uint32 ByteIndex = 0; ByteIndex < sizeof(Value); ++ByteIndex)
		{
			HashByte(static_cast<uint8>((Value >> (ByteIndex * 8)) & 0xff));
		}
	};

	HashUInt64(static_cast<uint64>(PropertiesMap.Num()));
	for (int32 PropertyIndex = 0; PropertyIndex < PropertiesMap.Num(); ++PropertyIndex)
	{
		const FTsRepPropertyInfo& Prop = PropertiesMap[PropertyIndex];
		HashUInt64(static_cast<uint64>(PropertyIndex));
		FTCHARToUTF8 KeyUtf8(*Prop.Key);
		HashUInt64(static_cast<uint64>(KeyUtf8.Length()));
		for (int32 ByteIndex = 0; ByteIndex < KeyUtf8.Length(); ++ByteIndex)
		{
			HashByte(static_cast<uint8>(KeyUtf8.Get()[ByteIndex]));
		}
		HashUInt64(static_cast<uint64>(Prop.Type));
		HashUInt64(static_cast<uint64>(Prop.ReliableType));
		HashUInt64(static_cast<uint64>(Prop.LifetimeCondition));
		HashUInt64(static_cast<uint64>(Prop.VisibleType));
		HashByte(Prop.bUniversal ? 1 : 0);
	}

	PropertiesFingerprint = Hash;
	bPropertiesFingerprintDirty = false;
	return PropertiesFingerprint;
}

uint64 FTsRepArchive::GetWireSchemaFingerprint() const
{
	if (!bWireSchemaFingerprintDirty)
	{
		return WireSchemaFingerprint;
	}

	// Stable FNV-1a over the ordered decode layout only. Replication policy changes which recipients
	// receive a property, but does not change how a selected property's bytes are decoded.
	constexpr uint64 FNV_OFFSET = 14695981039346656037ULL;
	constexpr uint64 FNV_PRIME = 1099511628211ULL;
	uint64 Hash = FNV_OFFSET;
	auto HashByte = [&](const uint8 Byte)
	{
		Hash ^= Byte;
		Hash *= FNV_PRIME;
	};
	auto HashUInt64 = [&](const uint64 Value)
	{
		for (uint32 ByteIndex = 0; ByteIndex < sizeof(Value); ++ByteIndex)
		{
			HashByte(static_cast<uint8>((Value >> (ByteIndex * 8)) & 0xff));
		}
	};

	HashUInt64(static_cast<uint64>(PropertiesMap.Num()));
	for (int32 PropertyIndex = 0; PropertyIndex < PropertiesMap.Num(); ++PropertyIndex)
	{
		const FTsRepPropertyInfo& Prop = PropertiesMap[PropertyIndex];
		HashUInt64(static_cast<uint64>(PropertyIndex));
		FTCHARToUTF8 KeyUtf8(*Prop.Key);
		HashUInt64(static_cast<uint64>(KeyUtf8.Length()));
		for (int32 ByteIndex = 0; ByteIndex < KeyUtf8.Length(); ++ByteIndex)
		{
			HashByte(static_cast<uint8>(KeyUtf8.Get()[ByteIndex]));
		}
		HashUInt64(static_cast<uint64>(Prop.Type));
	}

	WireSchemaFingerprint = Hash;
	bWireSchemaFingerprintDirty = false;
	return WireSchemaFingerprint;
}

void FTsRepArchive::RetryPendingPropertyValues()
{
	if (PendingPropertyValues.Num() == 0)
	{
		return;
	}

	SCOPE_CYCLE_COUNTER(STAT_TsRep_Push);

	const double CurrentTime = FPlatformTime::Seconds();
	const double MaxCacheTime = 60.0; // Remove cached values older than 60 seconds

	int32 NumSuccessfulRetries = 0;
	int32 NumExpiredEntries = 0;

	// Iterate backwards so we can safely remove elements
	for (int32 i = PendingPropertyValues.Num() - 1; i >= 0; --i)
	{
		FCachedPropertyValue& CachedValue = PendingPropertyValues[i];

		// Remove expired cached values
		if (CurrentTime - CachedValue.CachedTime > MaxCacheTime)
		{
			if (GIsNpDebugEnabled)
			{
				UE_LOG(LogTsRep, Warning, TEXT("%s: Removing expired cached value for Key[%s] (cached for %.2f seconds)"),
					ANSI_TO_TCHAR(__FUNCTION__), *CachedValue.Key, CurrentTime - CachedValue.CachedTime);
			}
			PendingPropertyValues.RemoveAt(i);
			++NumExpiredEntries;
			continue;
		}

		// Check if NetType is now available
		if (!HasNetType(CachedValue.Key))
		{
			continue;
		}

		// Get the type to determine how to push the value
		ETsNetSerializationParamType NetType = GetNetType(CachedValue.Key);
		bool bPushSuccess = false;

		// Push the cached value based on its type
		switch (NetType)
		{
	case NS_Number:
			if (CachedValue.Data.Num() == sizeof(FTsRepNumberData))
			{
				FTsRepNumberData NumberData = *reinterpret_cast<const FTsRepNumberData*>(CachedValue.Data.GetData());
				PushT<FTsRepNumberData>(CachedValue.Key, NumberData);
				SetPropByteSize(CachedValue.Key, GetNumberTypeActualSize(NumberData));
				bPushSuccess = true;
			}
			else if (CachedValue.Data.Num() == sizeof(double))
			{
				double Value = *reinterpret_cast<const double*>(CachedValue.Data.GetData());
				PushNumber(CachedValue.Key, Value);
				bPushSuccess = true;
			}
			else if (CachedValue.Data.Num() == sizeof(float))
			{
				float Value = *reinterpret_cast<const float*>(CachedValue.Data.GetData());
				PushNumber(CachedValue.Key, static_cast<double>(Value));
				bPushSuccess = true;
			}
			else if (CachedValue.Data.Num() == sizeof(int32))
			{
				int32 Value = *reinterpret_cast<const int32*>(CachedValue.Data.GetData());
				PushNumber(CachedValue.Key, static_cast<double>(Value));
				bPushSuccess = true;
			}
			break;

		case NS_BigInt:
			if (CachedValue.Data.Num() == sizeof(int64))
			{
				int64 Value = *reinterpret_cast<const int64*>(CachedValue.Data.GetData());
				PushBigInt(CachedValue.Key, Value);
				bPushSuccess = true;
			}
			break;

		case NS_BigUInt:
			if (CachedValue.Data.Num() == sizeof(uint64))
			{
				uint64 Value = *reinterpret_cast<const uint64*>(CachedValue.Data.GetData());
				PushBigInt(CachedValue.Key, static_cast<int64>(Value));
				bPushSuccess = true;
			}
			break;

		case NS_String:
			if (CachedValue.StringValue.IsSet())
			{
				PushStr(CachedValue.Key, CachedValue.StringValue.GetValue());
				bPushSuccess = true;
			}
			break;

		case NS_Bool:
			if (CachedValue.Data.Num() == sizeof(bool))
			{
				bool Value = *reinterpret_cast<const bool*>(CachedValue.Data.GetData());
				PushBool(CachedValue.Key, Value);
				bPushSuccess = true;
			}
			break;

		case NS_Vector:
			if (CachedValue.Data.Num() == sizeof(FVector))
			{
				FVector Value = *reinterpret_cast<const FVector*>(CachedValue.Data.GetData());
				PushVector(CachedValue.Key, Value);
				bPushSuccess = true;
			}
			break;

		case NS_Rotation:
			if (CachedValue.Data.Num() == sizeof(FRotator))
			{
				FRotator Value = *reinterpret_cast<const FRotator*>(CachedValue.Data.GetData());
				PushRotator(CachedValue.Key, Value);
				bPushSuccess = true;
			}
			break;

		case NS_Struct:
		case NS_UStruct:
			{
				PushStruct(CachedValue.Key, CachedValue.Data);
				bPushSuccess = true;
			}
			break;

		case NS_Object:
			if (CachedValue.Data.Num() == sizeof(uint64))
			{
				uint64 ObjectId = *reinterpret_cast<const uint64*>(CachedValue.Data.GetData());
				PushObject(CachedValue.Key, ObjectId);
				bPushSuccess = true;
			}
			break;

		default:
			if (GIsNpDebugEnabled)
			{
				UE_LOG(LogTsRep, Warning, TEXT("%s: Unsupported NetType %d for cached Key[%s]"),
					ANSI_TO_TCHAR(__FUNCTION__), static_cast<int32>(NetType), *CachedValue.Key);
			}
			break;
		}

		if (bPushSuccess)
		{
			// if (GIsNpDebugEnabled)
			{
				UE_LOG(LogTsRep, Log, TEXT("%s: Successfully pushed cached value for Key[%s] with NetType %d"),
					ANSI_TO_TCHAR(__FUNCTION__), *CachedValue.Key, static_cast<int32>(NetType));
			}
			PendingPropertyValues.RemoveAt(i);
			++NumSuccessfulRetries;
		}
	}

	if (/*GIsNpDebugEnabled && */(NumSuccessfulRetries > 0 || NumExpiredEntries > 0))
	{
		UE_LOG(LogTsRep, Log, TEXT("%s: Processed cached values - Success: %d, Expired: %d, Remaining: %d"),
			ANSI_TO_TCHAR(__FUNCTION__), NumSuccessfulRetries, NumExpiredEntries, PendingPropertyValues.Num());
	}
}
