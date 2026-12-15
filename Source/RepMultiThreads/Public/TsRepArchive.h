// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "UObject/CoreNetTypes.h"
#include "Misc/NetworkGuid.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "GameFramework/OnlineReplStructs.h"
#include "Enums/TsRepEnums.h"
#include "Structs/ISerializableNetData.h"
#include "TsRepBitReader.h"
#include "TsRepDebugStr.h"
#include "Serialization/BitWriter.h"
#include "TsRepArchive.generated.h"

class UNetConnection;

#ifdef REP_DEBUG_ENABLED
#define Ensure(expr) \
ensure(expr)
#define EnsureMsgf(expr, msg, ...) \
ensureMsgf(expr, msg, ##__VA_ARGS__)
#define EnsureAlways(expr) \
ensureAlways(expr)
#define EnsureAlwaysMsgf(expr, msg, ...) \
ensureAlwaysMsgf(expr, msg, ##__VA_ARGS__)
#else
// REP_DEBUG_ENABLED is not defined: the Ensure* macros still evaluate `expr`
// (so control-flow that depends on their result, e.g. `if (!EnsureMsgf(...))`,
// keeps working) but, instead of staying silent, they emit an Error log when
// the check fails. UE_LOG expands to a braced statement, so each macro wraps
// the check in an immediately-invoked lambda to remain usable inside `if (...)`.
//
// LogTemp is used (not LogTsRep) on purpose: this header is included by other
// modules, and LogTsRep is declared without a dll-export
// specifier, so referencing it from a consuming module's inlined code fails to
// link (LNK2001). LogTemp lives in Core and is always available everywhere.
#define Ensure(expr) \
	[&]() -> bool { const bool bResult = (bool)(expr); if (!bResult) { UE_LOG(LogTemp, Error, TEXT("[TsRep] Ensure failed: %s"), TEXT(#expr)); } return bResult; }()
#define EnsureMsgf(expr, msg, ...) \
	[&]() -> bool { const bool bResult = (bool)(expr); if (!bResult) { UE_LOG(LogTemp, Error, msg, ##__VA_ARGS__); } return bResult; }()
#define EnsureAlways(expr) \
	[&]() -> bool { const bool bResult = (bool)(expr); if (!bResult) { UE_LOG(LogTemp, Error, TEXT("[TsRep] EnsureAlways failed: %s"), TEXT(#expr)); } return bResult; }()
#define EnsureAlwaysMsgf(expr, msg, ...) \
	[&]() -> bool { const bool bResult = (bool)(expr); if (!bResult) { UE_LOG(LogTemp, Error, msg, ##__VA_ARGS__); } return bResult; }()
#endif

DECLARE_LOG_CATEGORY_EXTERN(LogTsRep, Log, All);

DECLARE_STATS_GROUP(TEXT("Stat TsRep"), STATGROUP_TSREP, STATCAT_Advanced);

#define NETWORK_GUID_TYPE_OVERRIDE uint32

extern bool GIsNpDebugEnabled;
extern bool GIsNpWorkerThreadEnabled;
extern bool GIsDiffDebugEnabled;

// Shared, thread-safe lifetime token for bytes encoded from an archive schema. A producer captures
// Generation when it frames a payload. AddNetType advances the generation, making every queued or
// reliable-cached payload from the previous layout observably stale without sharing the archive
// itself across replication threads.
struct REPMULTITHREADS_API FTsRepWireSchemaEpoch
{
	uint32 GetGeneration() const
	{
		return Generation.Load();
	}

	void Advance()
	{
		Generation.IncrementExchange();
		FinalizedGeneration.Store(0);
		ConsecutiveEnvelopeFailureCount.Store(0);
	}

	void MarkFinalized()
	{
		FinalizedGeneration.Store(Generation.Load());
	}

	bool IsFinalized() const
	{
		const uint32 CurrentGeneration = Generation.Load();
		return CurrentGeneration != 0 && FinalizedGeneration.Load() == CurrentGeneration;
	}

	bool IsCurrent(const uint32 ExpectedGeneration) const
	{
		return ExpectedGeneration != 0 && Generation.Load() == ExpectedGeneration;
	}

	uint32 IncrementEnvelopeFailureCount()
	{
		return ConsecutiveEnvelopeFailureCount.IncrementExchange() + 1;
	}

	void ResetEnvelopeFailureCount()
	{
		ConsecutiveEnvelopeFailureCount.Store(0);
	}

private:
	TAtomic<uint32> Generation { 1 };
	TAtomic<uint32> FinalizedGeneration { 0 };
	TAtomic<uint32> ConsecutiveEnvelopeFailureCount { 0 };
};

UENUM()
enum ETsNetSerializationParamType : uint8
{
	NS_None = 0,
	NS_Number = 1,
	NS_BigInt = 2,
	NS_String = 3,
	NS_Bool = 4,
	NS_Vector = 5,
	NS_Rotation = 6,
	NS_Struct = 7,
	NS_UStruct = 8,
	NS_BigUInt = 9,
	NS_FRepMovement = 10,
	NS_Object = 11,
};

#if WITH_DEV_AUTOMATION_TESTS
// Tests can observe decoded values without constructing a replicated actor.
DECLARE_DELEGATE_RetVal_FiveParams(bool, FTsRepScalarApplyDelegate, UObject*, const FString&, ETsNetSerializationParamType, const void*, int32);
extern REPMULTITHREADS_API FTsRepScalarApplyDelegate GTsRepScalarApplyDelegate;

// Test-only resolver override used to deterministically reproduce an object-reference/NetGUID
// ordering race without a live socket. The second argument is the real GuidCache result; tests may
// replace it with nullptr for the first delivery and return an object for a later reliable replay.
DECLARE_DELEGATE_RetVal_TwoParams(UObject*, FTsRepObjectReferenceResolverTestDelegate, uint64, UObject*);
extern REPMULTITHREADS_API FTsRepObjectReferenceResolverTestDelegate GTsRepObjectReferenceResolverTestDelegate;
#endif

UENUM()
enum ETsWriteStatus : int32
{
	WriteStatus_None = 0,
	WriteStatus_Unreachable = 1,
	WriteStatus_Success = 2,
	WriteStatus_FirstTimeSuccess = 3,
	WriteStatus_SuccessWithReliableAlways = 4,
};

// Preparation is deliberately separate from LOD/reliability evaluation. The server must preserve
// the legacy order: LOD/reliability first, object GUID validation second, recipient filtering third.
enum class ETsRepWritePreparationStatus : uint8
{
	FallbackToLegacy,
	NoProperties,
	NoChangeAfterLOD,
	AllRecipientFiltered,
	Ready,
};

// Detailed result of the archive serialization stage. Queueing and identical-payload suppression
// happen one layer higher and are reported separately by Archive3 diagnostics.
enum class ETsRepDeltaWriteOutcome : uint8
{
	NotAttempted,
	NoChangeAfterLOD,
	AllRecipientFiltered,
	InitFailedOrNoProperties,
	InnerWriteEmpty,
	EmptyWriter,
	Serialized,
};

UENUM()
enum ETsRepReliableType : int32
{
	Reliable_None = 0,
	Reliable_All = 1,
	Reliable_Autonomous = 2,
	Reliable_Always = 3,	// Ignore comparation, always replicate.
};

UENUM()
enum ETsRepVisibleType : int32
{
	Visible_All = 0,
	Visible_Owner = 1,
	Visible_NotOwner = 2,
};

enum ETsRepNumberDataType : uint8
{
	Tn_Int32 = 0,
	Tn_Uint32 = 1,
	Tn_Float = 2,
	Tn_Double = 3,
	Tn_UInt64 = 4,
	Tn_Int16 = 5,
	Tn_Uint16 = 6,
	Tn_Uint8 = 7,  // 正整数 [1, 255]，1字节payload，总2字节
	Tn_Int8 = 8,   // 负整数 [-128, -1]，1字节payload，总2字节
};

struct REPMULTITHREADS_API FBlueprintVariableRepData
{
	FBlueprintVariableRepData(ETsNetSerializationParamType InType, const FProperty* InProperty, ELifetimeCondition InLifetimeCondition, bool bInNeedCompare);
	ETsNetSerializationParamType Type;
	ELifetimeCondition LifetimeCondition;
	FProperty* Property;
	TArray<uint8> Snapshot;
	FString StringSnapshot;
	uint8 ScalarSnapshot[sizeof(uint64)] = {};
	bool BoolSnapshot = false;
	bool bPublished = false;
	bool bNeedCompare = true;
	TArray<uint8> GetStruct(const UObject* InObj) const;
	double GetNumber(const UObject* InObj) const;
	bool IsIdentical(UObject* InObj) const;
	void Push(UObject* InObj);
	FString GetKey() const;
};

struct REPMULTITHREADS_API FTsRepNumberData
{
	FTsRepNumberData(ETsRepNumberDataType InType, double InDoubleValue)
	{
		Type = InType;
		check(InType != Tn_UInt64);
		DoubleValue = InDoubleValue;
		UInt64Value = InDoubleValue;
	}
	FTsRepNumberData(ETsRepNumberDataType InType, uint64 InUInt64Value)
	{
		Type = InType;
		check(InType == Tn_UInt64);
		DoubleValue = InUInt64Value;
		UInt64Value = InUInt64Value;
	}
	ETsRepNumberDataType Type;
	double DoubleValue;
	uint64 UInt64Value;
	bool operator==(const FTsRepNumberData& Other) const
	{
		return Other.Type == Type && ((Type != Tn_UInt64 && Other.DoubleValue == DoubleValue) || (Type == Tn_UInt64 && Other.UInt64Value == UInt64Value));
	}
	bool operator!=(const FTsRepNumberData& Other) const
	{
		return !this->operator==(Other);
	}
};

struct REPMULTITHREADS_API FChangeListData
{
	TBitArray<> Changed;
	TBitArray<> PendingChange; // For ApplyLOD use...
	// Property indices are dense and stable for the lifetime of an archive. A TMap here paid a
	// hash lookup for every property/player LOD evaluation despite never using sparse keys.
	// Last serialized change per player, or zero before the first send.
	TArray<double> ChangedTimeList;
	// This state always belongs to the same player entry as Changed/PendingChange. Keeping it here
	// avoids the former linear search through FTsRepArchive::HasStateList on every Write attempt.
	bool bHasState = false;
	bool bJustPushed = false;
	// AddNetType limits an archive to fewer than 256 properties, so uint16 leaves ample headroom.
	// Keeping exact set-bit counts turns the per-(player, object) work gate into O(1); previously both
	// predicates scanned their complete bit arrays for every candidate, including the clean case.
	uint16 ChangedCount = 0;
	uint16 PendingChangeCount = 0;
	int32 Num() const
	{
		return Changed.Num();
	}
	bool HasChanged() const
	{
		return ChangedCount != 0;
	}
	bool HasPendingChange() const
	{
		return PendingChangeCount != 0;
	}
	void ReactivatePendingChange(int32 Index)
	{
		check(Index >= 0 && Index < PendingChange.Num());
		if (PendingChange[Index])
		{
			// Resume the original change without restarting its wait.
			Set(Index, true);
		}
	}
	void Add(bool bInChanged)
	{
		Changed.Add(bInChanged);
		PendingChange.Add(false);
		ChangedTimeList.Add(0.0);
		if (bInChanged)
		{
			check(ChangedCount < MAX_uint16);
			++ChangedCount;
		}
		CheckTrackedCountsSlow();
	}
	void Set(int32 Index, bool bInChanged)
	{
		check(Index >= 0 && Index < Changed.Num());
		SetTrackedBit(Changed, ChangedCount, Index, bInChanged);
		SetTrackedBit(PendingChange, PendingChangeCount, Index, false);
		CheckTrackedCountsSlow();
	}
	void MarkSerialized(int32 Index, double Now)
	{
		Set(Index, false);
		ChangedTimeList[Index] = Now;
	}
	bool ShouldDefer(int32 Index, double Now, float Factor, float Interval) const
	{
		// Gate the interval between sends. Waiting from the first dirty mark
		// would add another worker pass even after a long period of inactivity.
		const double LastSent = ChangedTimeList[Index];
		return (LastSent > 0.0 || Factor <= 0.0f) && (Now - LastSent) * Factor < Interval;
	}
	void SetPending(int32 Index, bool bInChanged)
	{
		check(Index >= 0 && Index < PendingChange.Num());
		SetTrackedBit(PendingChange, PendingChangeCount, Index, bInChanged);
		CheckTrackedCountsSlow();
	}
	void MoveChangedToPending(int32 Index)
	{
		check(Index >= 0 && Index < Changed.Num());
		check(Changed[Index]);
		SetTrackedBit(Changed, ChangedCount, Index, false);
		SetTrackedBit(PendingChange, PendingChangeCount, Index, true);
		CheckTrackedCountsSlow();
	}
	bool IsPendingChanged(int32 Index)
	{
		check(Index >= 0 && Index < PendingChange.Num());
		return PendingChange[Index];
	}
	bool operator[](int32 Index)
	{
		check(Index >= 0 && Index < Changed.Num());
		return Changed[Index];
	}
	void Empty(int32 ExpectedNumBits = 0)
	{
		Changed.Empty(ExpectedNumBits);
		PendingChange.Empty(ExpectedNumBits);
		ChangedTimeList.Empty(ExpectedNumBits);
		bHasState = false;
		bJustPushed = false;
		ChangedCount = 0;
		PendingChangeCount = 0;
		CheckTrackedCountsSlow();
	}

#if WITH_DEV_AUTOMATION_TESTS
	bool TrackedCountsMatchBitArraysForTest() const
	{
		return ChangedCount == Changed.CountSetBits() &&
			PendingChangeCount == PendingChange.CountSetBits();
	}
#endif

private:
	static void SetTrackedBit(TBitArray<>& Bits, uint16& SetBitCount, int32 Index, bool bSet)
	{
		const bool bWasSet = Bits[Index];
		if (bWasSet == bSet)
		{
			return;
		}
		if (bSet)
		{
			check(SetBitCount < MAX_uint16);
			++SetBitCount;
		}
		else
		{
			check(SetBitCount > 0);
			--SetBitCount;
		}
		Bits[Index] = bSet;
	}

	void CheckTrackedCountsSlow() const
	{
		checkSlow(ChangedCount == Changed.CountSetBits());
		checkSlow(PendingChangeCount == PendingChange.CountSetBits());
	}
};

struct FTsRepArchive;

// Only valid for one uninterrupted traversal of pinned object archives on
// one player worker. All recipients still run their own filters and ACK logic.
struct FTsRepWriteBatch
{
	struct FDelta
	{
		uint32 Mask = 0;
		uint16 Bits = 0;
		uint8 Bytes[64];
	};
	TMap<const FTsRepArchive*, FDelta> Encoded;
	FBitWriter Scratch{256, true};
	void RewindScratch()
	{
		// Only the written bits change on this dedicated serializer. Keep its
		// archive settings and clear the last recipient's bytes, including padding.
		if (Scratch.IsError()) Scratch.Reset();
		else FBitWriterMark().Pop(Scratch);
	}
};

// Value-only proof that one archive/player change list has already passed the legacy recipient
// filter. Consume it immediately with WritePrepared; it intentionally carries no pointer into the
// ChangedList TMap, whose storage could be invalidated by a later map mutation.
struct REPMULTITHREADS_API FTsRepPreparedWrite
{
	ETsRepWritePreparationStatus Status = ETsRepWritePreparationStatus::FallbackToLegacy;
	const FTsRepArchive* SourceArchive = nullptr;
	uint64 PlayerUniqueId = 0;
	bool bApplyAutonomousReliable = false;

	bool IsReady() const
	{
		return Status == ETsRepWritePreparationStatus::Ready;
	}

	bool IsReadyFor(const FTsRepArchive* InArchive, const uint64 InPlayerUniqueId) const
	{
		return IsReady() && SourceArchive == InArchive && PlayerUniqueId == InPlayerUniqueId;
	}

	bool IsReadyFor(const FTsRepArchive* InArchive, const uint64 InPlayerUniqueId,
		const bool bInApplyAutonomousReliable) const
	{
		return IsReadyFor(InArchive, InPlayerUniqueId) &&
			bApplyAutonomousReliable == bInApplyAutonomousReliable;
	}
};

using FTsRepChangedPropertyIndices = TArray<int32, TInlineAllocator<32>>;

struct FTsRepPropertySimpleInfo
{
	FString Key;
	ETsNetSerializationParamType Type;
	ETsRepReliableType ReliableType;
};

struct FTsRepPropertyInfo
{
	FTsRepPropertyInfo();
	FTsRepPropertyInfo(const FTsRepPropertyInfo& Other);
	FTsRepPropertyInfo(FTsRepPropertyInfo&& Other) noexcept;
	~FTsRepPropertyInfo();
	FTsRepPropertyInfo& operator=(const FTsRepPropertyInfo& Other);
	FTsRepPropertyInfo& operator=(FTsRepPropertyInfo&& Other) noexcept;

	FString Key;
	ETsNetSerializationParamType Type;
	bool bUniversal;
	ETsRepReliableType ReliableType;
	ELifetimeCondition LifetimeCondition;
	ETsRepVisibleType VisibleType;
	void* Data = nullptr;
	// Position of this property in PropertiesMap after hash-sort. Stamped by AddNetType.
	// Identical on server and client — safe to use as a compact wire identifier.
	int32 Index = INDEX_NONE;

	void Clear();
	void Init(const FString& InKey, ETsNetSerializationParamType InType, bool bInUniversal, ETsRepReliableType InReliableType, ELifetimeCondition InLifetimeCondition, ETsRepVisibleType InVisibleType = Visible_All);
	template<class T>
	T* GetValuePtr();
	void* SetAndReturnBufferValuePtr(const SIZE_T InDataSize);
	void SetBufferValue(const void* InData, const SIZE_T InDataSize);
	SIZE_T GetDataSize() const;
	SIZE_T GetSerializedDataSize() const;
	void SetSerializedDataSize(const SIZE_T InDataSize);
	FORCEINLINE bool operator!=(const FTsRepPropertyInfo& Other) const
	{
		return !operator==(Other);
	}
	FORCEINLINE bool operator==(const FTsRepPropertyInfo& Other) const
	{
		if (Key != Other.Key || Type != Other.Type || bUniversal != Other.bUniversal ||
			ReliableType != Other.ReliableType || LifetimeCondition != Other.LifetimeCondition ||
			VisibleType != Other.VisibleType
			// || DataSize != Other.DataSize || SerializedDataSize != Other.SerializedDataSize
			)
		{
			return false;
		}

		// We need not to compare buffer datas.
		return true;
	}
private:
	SIZE_T DataSize = 0;
	SIZE_T SerializedDataSize = 0;
	void CopyBufferFrom(const FTsRepPropertyInfo& Other);
};

struct REPMULTITHREADS_API FTsRepReader
{
	explicit FTsRepReader(const void* InData, const SIZE_T InSize, const bool bCopyData = true)
		: Buffer(nullptr)
		, Pos(0)
		, Size(InSize)
		, bOwnsBuffer(bCopyData)
	{
		if (Size == 0 || InData == nullptr)
		{
			bOwnsBuffer = false;
			return;
		}

		if (bCopyData)
		{
			Buffer = FMemory::Malloc(Size);
			check(Buffer && FMemory::GetAllocSize(Buffer) >= Size);
			FMemory::Memcpy(Buffer, InData, Size);
		}
		else
		{
			Buffer = const_cast<void*>(InData);
		}
	}

	~FTsRepReader()
	{
		if (Buffer && bOwnsBuffer)
		{
			FMemory::Free(Buffer);
		}
		Buffer = nullptr;
	}

	// Delete copy constructor and assignment to prevent double-free
	FTsRepReader(const FTsRepReader&) = delete;
	FTsRepReader& operator=(const FTsRepReader&) = delete;

	/**
	 * Returns true if Count bytes can be safely read starting at the current
	 * position. Guards deserialization against truncated or corrupt buffers
	 * (e.g. a container size prefix larger than the data actually present),
	 * which would otherwise cause an out-of-bounds read / access violation.
	 */
	FORCEINLINE bool CanRead(const SIZE_T Count) const
	{
		// Use subtraction rather than Pos + Count so an attacker-controlled size
		// cannot wrap SIZE_T and turn an oversized read into an apparently valid one.
		return Buffer != nullptr && Pos >= 0 && static_cast<SIZE_T>(Pos) <= Size &&
			Count <= Size - static_cast<SIZE_T>(Pos);
	}

	void SerializableNetData(struct ISerializableNetData& InPairData);

	FTsRepReader& operator<<(FTsRepPropertySimpleInfo& Value)
	{
		FString Key;
		*this << Key;
		uint8 TypeUint8;
		*this << TypeUint8;
		uint8 ReliableTypeUint8;
		*this << ReliableTypeUint8;

		Value.Key = Key;
		Value.Type = static_cast<ETsNetSerializationParamType>(TypeUint8);
		Value.ReliableType = static_cast<ETsRepReliableType>(ReliableTypeUint8);
		return *this;
	}

	FTsRepReader& operator<<(FTsRepPropertyInfo& Value)
	{
		FString Key;
		*this << Key;
		uint8 TypeUint8;
		*this << TypeUint8;
		uint8 ReliableTypeUint8;
		*this << ReliableTypeUint8;

		Value.Key = Key;
		Value.Type = static_cast<ETsNetSerializationParamType>(TypeUint8);
		Value.ReliableType = static_cast<ETsRepReliableType>(ReliableTypeUint8);

		return *this;
	}

	FTsRepReader& operator<<(FNetworkGUID& Value)
	{
		NETWORK_GUID_TYPE_OVERRIDE NetGUIDValue;
		*this << NetGUIDValue;
		Value.ObjectId = NetGUIDValue;
		return *this;
	}

	template<typename T>
	FTsRepReader& operator<<(T& Value)
	{
		using DecayedType = typename std::decay<T>::type;
		if constexpr (std::is_base_of_v<ISerializableNetData, DecayedType>)
		{
			SerializableNetData(Value);
		}
		else
		{
			// bReadError is sticky. Once one field fails, later fields take this
			// cheap branch, receive their safe default, and never touch the buffer.
			if (UNLIKELY(bReadError || !CanRead(sizeof(T))))
			{
				Value = T();
				RecordReadFailure(sizeof(T));
				return *this;
			}
			Value = *static_cast<T*>(static_cast<void*>(static_cast<uint8*>(Buffer) + Pos));
			Pos += sizeof(T);
		}
		return *this;
	}
	template<typename T>
	FTsRepReader& operator<<(TArray<T>& Value)
	{
		uint16 OutSize = 0;
		*this << OutSize;
		if (UNLIKELY(bReadError))
		{
			Value.Reset();
			return *this;
		}
		uint16 Count = OutSize;
		while (Count-- > 0)
		{
			T ElementValue{};
			*this << ElementValue;
			if (UNLIKELY(bReadError))
			{
				// Do not expose a successfully decoded prefix as a complete array.
				Value.Reset();
				return *this;
			}
			Value.Add(ElementValue);
		}
		Ensure(Value.Num() == OutSize);
		return *this;
	}
// Deserialize a TSet: read the element count, then deserialize and add each element.
	template<typename T>
	FTsRepReader& operator<<(TSet<T>& Value)
	{
		uint16 OutSize = 0;
		*this << OutSize;
		if (UNLIKELY(bReadError))
		{
			Value.Reset();
			return *this;
		}
		Value.Reserve(OutSize);
		uint16 Count = OutSize;
		while (Count-- > 0)
		{
			T ElementValue{};
			*this << ElementValue;
			if (UNLIKELY(bReadError))
			{
				Value.Reset();
				return *this;
			}
			Value.Add(MoveTemp(ElementValue));
		}
		Ensure(Value.Num() == OutSize);
		return *this;
	}
	FTsRepReader& operator<<(FString& Value)
	{
		uint16 Num = 0;
		*this << Num;
		if (UNLIKELY(bReadError))
		{
			Value.Empty();
			return *this;
		}
		if (Num == 0)
		{
			Value.Empty();
		}
		else if (UNLIKELY(!CanRead(Num)))
		{
			Value.Empty();
			RecordReadFailure(Num);
		}
		else
		{
			TArray<uint8> MemoryBuffer;
			MemoryBuffer.Append(static_cast<uint8*>(Buffer) + Pos, Num);
			FMemoryReader MemoryReader(MemoryBuffer);
			MemoryReader << Value;
			Pos += Num;
		}
		return *this;
	}
	FTsRepReader& operator<<(struct FTsRepNetGUIDPairData& Value);
	void* GetCurrentData() const;
	uint8* GetCurrentBuffer() const;
	void Jump(int32 Count);
	void* FetchData();
	void* FetchData(SIZE_T Count);
	void ReadBytes(void* OutData, SIZE_T Count);
	// Shrinks the reader's effective end by Count bytes (clamped so Size never drops below Pos).
	// Used by the C2S CRC16 verify gate to hide the 2-byte trailer from downstream parsers that read
	// "the rest of the buffer" as payload (e.g. the RPC uplink's GetSizeLeft()/FetchData()), so they
	// never see the CRC bytes as part of the message body. No-op when the reader is already
	// exhausted or Count <= 0.
	void TrimTrailingBytes(int32 Count);
	SIZE_T GetSizeLeft() const;
	bool IsValid() const;
	// True once any read has hit the truncated-buffer guard and failed closed.
	// Unlike GetSizeLeft()/IsValid(), which both look identical for "read exactly to the end" and
	// "a read was truncated and clamped", this is the only reliable signal for the latter.
	FORCEINLINE bool HasReadError() const { return bReadError; }
#if WITH_DEV_AUTOMATION_TESTS
	FORCEINLINE uint32 GetFirstReadErrorCountForTest() const { return FirstReadErrorCountForTest; }
	FORCEINLINE uint32 GetSuppressedReadCascadeCountForTest() const { return SuppressedReadCascadeCountForTest; }
	FORCEINLINE int32 GetPositionForTest() const { return Pos; }
#endif
protected:
	// Called only from a failed/suppressed path. The first call clamps Pos and
	// records the malformed reader; later calls only count the avoided cascade.
	void RecordReadFailure(SIZE_T RequestedBytes);

	void* Buffer = nullptr;
	int32 Pos = 0;
	SIZE_T Size = 0;
	bool bOwnsBuffer = true;
	bool bReadError = false;
#if WITH_DEV_AUTOMATION_TESTS
	uint32 FirstReadErrorCountForTest = 0;
	uint32 SuppressedReadCascadeCountForTest = 0;
#endif
};

struct REPMULTITHREADS_API FTsRepWriter
{
    explicit FTsRepWriter() = default;
    ~FTsRepWriter() { Clear(); }

public:

	TArray<TSharedPtr<FScriptArray>> TempScriptArray;

	// Structure to track non-trivially-copyable objects in the buffer
	struct ObjectPlacement
	{
		SIZE_T Position;
		SIZE_T Size;
		void (*Destructor)(void*);

		template<typename T>
		static void DestructObject(void* Ptr)
		{
			((T*)Ptr)->~T();
		}
	};
	TArray<ObjectPlacement> PlacedObjects;

	FTsRepWriter& operator<<(const FTsRepPropertySimpleInfo& Other)
	{
		*this << Other.Key;
		*this << (uint8)Other.Type;
		*this << (uint8)Other.ReliableType;
		return *this;
	}

	FTsRepWriter& operator<<(const FTsRepPropertyInfo& Other)
	{
		*this << Other.Key;
		*this << (uint8)Other.Type;
		*this << (uint8)Other.ReliableType;
		return *this;
	}

	template<typename T>
    FTsRepWriter& operator<<(const TArray<T>& Value)
	{
		SerializeArray(Value);
		return *this;
	}

	template<typename T>
	FTsRepWriter& operator<<(TArray<T>& Value)
	{
		SerializeArray(Value);
		return *this;
	}

// Serialize a TSet: write the element count, then serialize each element.
	template<typename T>
	FTsRepWriter& operator<<(const TSet<T>& Value)
	{
		uint16 Count = static_cast<uint16>(Value.Num());
		*this << Count;
		for (const T& Element : Value)
		{
			*this << Element;
		}
		return *this;
	}

	template<typename T>
	FTsRepWriter& operator<<(TSet<T>& Value)
	{
		return operator<<(const_cast<const TSet<T>&>(Value));
	}
	void SerializeNetGUIDPairData(const struct ISerializableNetData& InPairData);

	FTsRepWriter& operator<<(FNetworkGUID& Value)
	{
		return operator<<(const_cast<const FNetworkGUID&>(Value));
	}

	FTsRepWriter& operator<<(const FNetworkGUID& Value)
	{
		checkf(Value.ObjectId < TNumericLimits<NETWORK_GUID_TYPE_OVERRIDE>::Max(), TEXT("ObjectId: %llu"), Value.ObjectId);
		NETWORK_GUID_TYPE_OVERRIDE NetGUIDValue = Value.ObjectId;
		*this << NetGUIDValue;
		return *this;
	}

	// Place a byte-exact in-memory copy of Value into the buffer with NO wire encoding, registering
	// non-trivially-copyable types for destruction. This is the same logic as operator<<'s generic
	// branch, exposed so specialized writers (e.g. the RPC frame writer FTsRepWriter_RPC) can keep
	// the buffer identical to a native memory layout even for types operator<< would otherwise encode
	// specially (FString). The RPC path relies on this: SerializeRPCProperties reads the buffer back
	// at native UFunction property offsets, so the buffer must mirror the native Parms frame.
	template<typename T>
	FTsRepWriter& PlaceNative(const T& Value)
	{
		using DecayedType = typename std::decay<T>::type;
		static constexpr SIZE_T ValueSize = sizeof(DecayedType);
		Reserve(Pos + ValueSize);
		// Reserve may have refused to grow (overflow). Never write past the buffer.
		if (bOverflowed)
		{
			return *this;
		}
		if constexpr (std::is_trivially_copyable_v<DecayedType>)
		{
			FMemory::Memcpy(GetBuffer() + Pos, &Value, ValueSize);
		}
		else
		{
			new (GetBuffer() + Pos) DecayedType(Value);
			ObjectPlacement Placement;
			Placement.Position = Pos;
			Placement.Size = ValueSize;
			Placement.Destructor = &ObjectPlacement::DestructObject<DecayedType>;
			PlacedObjects.Add(Placement);
		}
		Pos += ValueSize;
		return *this;
	}

	template<typename T>
    FTsRepWriter& operator<<(T&& Value)
	{
        using DecayedType = typename std::decay<T>::type;
		// Check if it's string
		if constexpr (std::is_same_v<DecayedType, FString>)
		{
			SerializeString(Value);
		}
		// Check if it's a TCHAR pointer (const TCHAR*, TCHAR*, const TCHAR* const, etc.)
		else if constexpr (std::is_same_v<DecayedType, const TCHAR*> ||
		                   std::is_same_v<DecayedType, TCHAR*>)
		{
			// Convert TCHAR* to FString and serialize
			SerializeString(FString(Value));
		}
		else if constexpr (std::is_base_of_v<ISerializableNetData, DecayedType>)
		{
			SerializeNetGUIDPairData(Value);
		}
		else
		{
			static constexpr SIZE_T ValueSize = sizeof(DecayedType);
			Reserve(Pos + ValueSize);
			// Reserve may have refused to grow (overflow). Never write past the buffer.
			if (bOverflowed)
			{
				return *this;
			}
			if constexpr (std::is_trivially_copyable_v<DecayedType>)
			{
				FMemory::Memcpy(GetBuffer() + Pos, &Value, ValueSize);
			}
			else
			{
				new (GetBuffer() + Pos) DecayedType(std::forward<T>(Value));
				// Track non-trivially-copyable objects for proper destruction
				ObjectPlacement Placement;
				Placement.Position = Pos;
				Placement.Size = ValueSize;
				Placement.Destructor = &ObjectPlacement::DestructObject<DecayedType>;
				PlacedObjects.Add(Placement);
			}
			Pos += ValueSize;
		}
		return *this;
	}
	template<typename T>
	FTsRepWriter& SerializeArray(const TArray<T>& Value)
	{
		uint16 Count = Value.Num();
		*this << Count;
		for (int32 i = 0; i < Count; ++i)
		{
			*this << Value[i];
		}
		return *this;
	}

	FTsRepWriter& SerializeString(const FString& Value)
	{
		// FMemoryWriter encodes a default empty FString as a zero int32.
		// This is the usual object diagnostics field on every outbound update.
		if (Value.GetCharArray().Num() == 0)
		{
			*this << uint16(sizeof(int32)) << int32(0);
			return *this;
		}
		TArray<uint8> MemoryBuffer;
        MemoryBuffer.Reserve(Value.Len() * sizeof(TCHAR));
		FMemoryWriter MemoryWriter(MemoryBuffer);
		FString Str = Value;
		MemoryWriter << Str;

		// Protect against overflow: uint16 max is 65535
		const int32 BufferSize = MemoryBuffer.Num();
		if (BufferSize > 65535)
		{
			UE_LOG(LogTsRep, Warning, TEXT("SerializeString: String too large (%d bytes), truncating to 65535 bytes. Original string length: %d"), BufferSize, Value.Len());
			const uint16 Num = 65535;
			*this << Num;
			CopyFrom(MemoryBuffer.GetData(), Num);
		}
		else
		{
			const uint16 Num = static_cast<uint16>(BufferSize);
			*this << Num;
			CopyFrom(MemoryBuffer.GetData(), Num);
		}
		return *this;
	}
	void Reserve(SIZE_T Count)
	{
        if (Count > Capacity && !bOverflowed)
        {
            ExpandBuffer(Count - Pos);
        }
    }

	bool IsEqual(const void* InOtherData, SIZE_T InOtherDataSize) const;
	// Compares this buffer against Prefix immediately followed by Suffix without allocating a
	// temporary concatenated writer. Used by per-object payload de-duplication.
	bool IsEqualWithSuffix(const void* PrefixData, SIZE_T PrefixSize, const void* SuffixData, SIZE_T SuffixSize) const;

	void Reset();
	FTsRepWriter& CopyFrom(const void* InOtherData, SIZE_T InOtherDataSize);
	void* GetData() const;
	void* GetData(SIZE_T InPosition) const;
	FORCEINLINE uint8* GetBuffer() const
	{
		return HeapBuffer ? HeapBuffer : (Capacity ? InlineBytes : nullptr);
	}
	void* GetClonedData() const;
	SIZE_T GetDataSize() const;
	void SaveToFile(const FString& InFileName, const FString& InFileExt) const;

	// Bit-level writing operations
	void WriteBit(bool bValue);
	void FlushBits();
	int32 GetBitPosition() const { return BitPos; }

	// True once a write was dropped because the buffer would have exceeded the max
	// allocation size. The buffer's existing contents remain valid; subsequent writes
	// are silently dropped until Reset() clears this state. Callers should check this
	// before treating the serialized data as complete.
	bool HasOverflowed() const { return bOverflowed; }

protected:
	void* ExpandBuffer(SIZE_T InSizeToExpand);
	void Clear();
	// Never keep a pointer to our own storage. Writers in the per-peer maps
	// can be relocated when a TMap grows.
	alignas(16) mutable uint8 InlineBytes[64];
	uint8* HeapBuffer = nullptr;
	SIZE_T Capacity = 0;
	int32 Pos = 0;
	uint8 BitBuffer = 0;
	int32 BitPos = 0;  // Current bit position within BitBuffer (0-7)
	bool bOverflowed = false;  // Set when a write was dropped due to the size cap
};

static uint32 BitArrayToUint32(const TBitArray<>& BitArray)
{
    uint32 Result = 0;
    check(BitArray.Num() <= 32);
    const int32 NumBits = BitArray.Num();

    for (int32 i = 0; i < NumBits; i++)
    {
        Result |= (BitArray[i] ? (1U << i) : 0);
    }
    return Result;
}


struct FTsRepCachedBufferInfo
{
	// new logic
	// Use only in dedicated server, no need for client.
	TArray<uint8> LastFrameCachedBuffer;
	TArray<uint8> ThisFrameCachedBuffer;
	double LastFlushTimeSeconds = 0.0f;
	uint8* GetCachedFrameData(int32& OutDataSize);
	uint8* GetThisFrameData()
	{
		check(!IsRunningDedicatedServer())
		return ThisFrameCachedBuffer.GetData();
	}
	void EmptyThisFrameData()
	{
		ThisFrameCachedBuffer.Empty(1024);
		FMemory::Memzero(ThisFrameCachedBuffer.GetData(), ThisFrameCachedBuffer.Max());
	}
	void EmptyLastFrameData()
	{
		LastFrameCachedBuffer.Empty(1024);
		FMemory::Memzero(LastFrameCachedBuffer.GetData(), LastFrameCachedBuffer.Max());
	}
	int32 LastFrameNum() const
	{
		check(IsRunningDedicatedServer())
		return LastFrameCachedBuffer.Num();
	}
	int32 ThisFrameNum() const
	{
		return ThisFrameCachedBuffer.Num();
	}
	void SaveThisFrameCache(const uint8* InPtr, const int32 InDataByteSize)
	{
		EmptyThisFrameData();
		ThisFrameCachedBuffer.Append(InPtr, InDataByteSize);
	}
	void SaveLastFrameCache(const uint8* InPtr, const int32 InDataByteSize)
	{
		check(IsRunningDedicatedServer())
		// First time.
		if (LastFrameCachedBuffer.IsEmpty())
		{
			LastFrameCachedBuffer.Append(InPtr, InDataByteSize);
		}
	}
	bool FlushThisFrame()
	{
		if (ThisFrameCachedBuffer.IsEmpty() && !LastFrameCachedBuffer.IsEmpty())
		{
			// Already Flush.
			return false;
		}
		EmptyLastFrameData();
		LastFrameCachedBuffer.Append(ThisFrameCachedBuffer.GetData(), ThisFrameCachedBuffer.Num());
		EmptyThisFrameData();
		LastFlushTimeSeconds = FPlatformTime::Seconds();
		return true;
	}
	// end
	double LastCachedTimeSeconds = 0.0f;
	bool IsTimeout() const;
	bool bError = false;
};

USTRUCT()
struct REPMULTITHREADS_API FTsRepArchive
{
	GENERATED_USTRUCT_BODY()

	~FTsRepArchive();

	FTsRepArchive();

	void Clear();

	void ClearPropertyMapMemory();

	void PushNumber(const FString& Key, double ValueDouble);

	void PushBigInt(const FString& Key, int64 ValueBigInt);

	void PushStr(const FString& Key, const FString& Value);

	void PushBool(const FString& Key, bool Value);

	void PushVector(const FString& Key, const FVector& Value);

	void PushRotator(const FString& Key, const FRotator& Value);

	void PushStruct(const FString& Key, const TArray<uint8>& Value);

	bool PushRawStruct(const FString& Key, const void* Value, int32 DataByteSize);

	bool PushObject(const FString& Key, const uint64 ObjectId);

	void MarkPropertyDirty(UObject* InObj);

	void Ack(const uint64 InPlayerUniqueId, uint8 PropertyIndex);

	void MarkAcked(const uint64 NewPlayer, bool bInAcked);

	// Deserializes InData into InObject. When debug capture is active (GIsNpDebugEnabled),
	// the per-property deserialization trace is written back into OutDebugInfo; otherwise
	// OutDebugInfo is left empty.
	//
	// Returns true when the payload was consumed successfully. That includes a well-formed delta
	// that selected zero properties (ETsRepApplyOutcome::NoChangedProperties) - there was nothing to
	// apply, which is a no-op, not a failure. Returns false only when the payload carried properties
	// that could not be applied yet, or could not be decoded at all. Pass OutOutcome when the caller
	// needs to tell those apart to choose a recovery action.
	bool SerializeDataToObject(void* InData, uint32 DataSize, UObject* InObject, FString& OutDebugInfo, bool bEnableDebug = false, ETsRepApplyOutcome* OutOutcome = nullptr);

	// Backward-compatible overload: discards the debug trace.
	bool SerializeDataToObject(void* InData, uint32 DataSize, UObject* InObject);

	bool SerializeFromRawData(void* InData, uint32 DataSize);

	bool NeedSentImmediately(uint64 UniqueNetIdRepl) const;

	void InnerDoReliable(uint64 UniqueNetIdRepl, bool bApplyAutonomousReliable, TBitArray<>& CachedBitList);

	bool NeedToAcked(uint64 InPlayerUniqueId) const;

	bool IsChangeListContainsReliable(uint64 InPlayerUniqueId);

	bool IsChangeListContainsReliable(uint64 InPlayerUniqueId, bool bApplyAutonomousReliable);

	int32 GetPendingAckedCount(uint64 InPlayerUniqueId) const;

	void ApplyLODFactor(const uint64 InPlayerUniqueId, float InRepUpdateDeltaFactor, uint32& OutBytesSkipped, int32* OutPropertiesDeferred = nullptr);
	bool ApplyLODFactorAndCheckReliable(const uint64 InPlayerUniqueId, float InRepUpdateDeltaFactor,
		bool bApplyAutonomousReliable, uint32& OutBytesSkipped, int32* OutPropertiesDeferred = nullptr);

	// True only when evaluating this archive can produce work: first-send initialization, a dirty
	// property, or a pending property that LOD may reactivate. PendingChange must be included or a
	// deferred property could be starved forever.
	bool NeedsReplicationEvaluation(uint64 InPlayerUniqueId) const;

	// Call only after the normal LOD/reliability pass and object-GUID validation. Established state
	// is filtered in-place exactly as legacy Write would filter it. First-send state is never touched:
	// Write must initialize its change mask from EverChangedBitList before any recipient filter runs.
	FTsRepPreparedWrite PrepareWriteForRecipient(uint64 InPlayerUniqueId, bool bApplyAutonomousReliable);

	// The trailing debug-string out-param exists in non-Shipping builds only; it collects a
	// human-readable trace of every property written for the Bandwidth Viewer and the per-player
	// LOG_DEBUG_ENABLE_* traces. In Shipping the parameter, the caller's local, and every
	// FString::Printf that would feed it are compiled out. See TsRepDebugStr.h.
	ETsWriteStatus Write(const uint64 UniqueNetIdRepl, FBitWriter& Writer, bool bApplyAutonomousReliable TSREP_DEBUG_STR_OUT_PARAM_TAIL);
	ETsWriteStatus Write(const uint64 UniqueNetIdRepl, FBitWriter& Writer, bool bApplyAutonomousReliable,
		ETsRepDeltaWriteOutcome* OutOutcome TSREP_DEBUG_STR_OUT_PARAM_TAIL);
	ETsWriteStatus WritePrepared(const uint64 UniqueNetIdRepl, FBitWriter& Writer,
		bool bApplyAutonomousReliable, const FTsRepPreparedWrite& PreparedWrite,
		ETsRepDeltaWriteOutcome* OutOutcome TSREP_DEBUG_STR_OUT_PARAM_TAIL, FTsRepWriteBatch* Batch = nullptr);
	bool UniversalWrite(TBitArray<>& InBitList, FBitWriter& Writer TSREP_DEBUG_STR_OUT_PARAM_TAIL);
	FTsRepChangedPropertyIndices InnerWrite(const TBitArray<>& InBitList, FBitWriter& Writer TSREP_DEBUG_STR_OUT_PARAM_TAIL);
	TBitArray<> GenerateFullChangedBits();

	// Writes the full property set for a newly-added/resend delivery. Returns true when at least one
	// property was actually written. Returns false - leaving Writer completely untouched - when the
	// per-player filters (LifetimeCondition / VisibleType / never-changed) removed every property:
	// there is genuinely nothing to send to this player for this object. Callers must not push an
	// empty payload on the wire; a bare change mask still costs bits, so testing Writer.GetNumBytes()
	// after an unguarded call is NOT sufficient to detect this.
	bool WriteFullData(FBitWriter& Writer, bool bInOwner TSREP_DEBUG_STR_OUT_PARAM_TAIL);

	int32 AddNetType(const FString& Key, ETsNetSerializationParamType Type, ETsRepReliableType InReliableType, bool bInUniversal = false, ELifetimeCondition InLifetimeCondition = COND_None, ETsRepVisibleType InVisibleType = Visible_All);

	bool HasNetType(const FString& Key) const;

	bool PropertyCanBeReplicated(const FString& Key) const;

	ETsNetSerializationParamType GetNetType(const FString& Key);

	int32 GetPropertyIndex(const FString& Key) const;

	FString GetPropertyKey(int32 Index) const;

	bool IsValid() const;

	bool IsActive() const;

	bool IsEverSent() const
	{
		return DataBitsSent > 0;
	}

	bool IsEverSent(const uint64 InPlayerUniqueId) const
	{
		if (const FChangeListData* ChangeListData = ChangedList.Find(InPlayerUniqueId))
		{
			return ChangeListData->bHasState;
		}
		return false;
	}

	FString ToString();

	FString CalculatePropertiesHash() const;

	bool HasReceivedSomething(const uint8 InPropertyIndex) const
	{
		return DataBitsReceived.Contains(InPropertyIndex) && DataBitsReceived[InPropertyIndex] > 0;
	}

#if WITH_DEV_AUTOMATION_TESTS
	bool HasPendingObjectReferenceForTest(const FString& Key) const;
	int32 GetPendingObjectReferenceAttemptsForTest(const FString& Key) const;
	bool HasCachedObjectReferenceForTest(const FString& Key);
	bool HasAppliedObjectReferenceForTest(const FString& Key) const;
	void SetReplicationEvaluationStateForTest(uint64 InPlayerUniqueId, bool bInHasState,
		bool bInHashAcked, bool bInChanged, bool bInPendingChange);
	void ClearReplicationEvaluationStateForTest(uint64 InPlayerUniqueId);
#endif


	// Properties that need to Ack.
	bool IsReliable(int32 Index, bool bInAutonomous);

	static bool IsReliable(const FTsRepPropertyInfo& InPropertyInfo, const bool bInAutonomous);

	static bool IsFixedSizeType(ETsNetSerializationParamType Type);

	ETsRepReliableType GetReliableType(int32 Index);

	// bool IsEqual(FTsRepArchive& Other);

	int32 CopyFrom(FTsRepArchive& Other);

	bool RemoveByPlayerUniqueId(const uint64 InPlayerUniqueId);

	bool RequestNewlyAdded(const uint64 InPlayerUniqueId, FBitWriter& Writer, bool bInOwner TSREP_DEBUG_STR_OUT_PARAM_TAIL);

	bool IsUniversal() const
	{
		return bUniversal;
	}

	bool IsUniversal(int32 Index) const
	{
		// Just make the logic simple,
		// we use the outer one.
		return IsUniversal();
	}

	bool HasAnyChanged(TBitArray<>& OutBitList);

	bool HasAnyChanged() const;

	bool HasAnyChanged(uint64 InPlayerUniqueId) const;

	bool IsEverAcked() const;

	bool HasAnyProperty() const
	{
		return PropertiesMap.Num() > 0;
	}

	bool HasPropertyName(const FString& InKey) const
	{
		for (auto& Item : PropertiesMap)
		{
			if (Item.Key == InKey)
			{
				return true;
			}
		}
		return false;
	}

	// Debug
	void ResetChangeList()
	{
		DataBitsSent = 0;
	}

	void DebugCheck(uint64 InUniquePlayerId);

	FString GetPropertyValueByName(const FString& PropertyName);

	int32 GetPropertiesCount() const
	{
		return PropertiesMap.Num();
	}

	void RemoveAcked(const uint64 ExitingPlayerId);

	void MarkBegunPlay()
	{
		bHasbegunPlay = true;
	}

	bool HasBegunPlay()
	{
		return bHasbegunPlay;
	}

	// Try to push any cached values that were pending due to missing NetType
	void RetryPendingPropertyValues();

	bool HasAllReliableSync(bool bSelfIsOwner = false);
	TArray<FString> GetMissSyncProperties(bool bSelfIsOwner = false);

	void GetPropertiesMapCopy(TArray<FTsRepPropertySimpleInfo>& OutPropertiesSimpleMap)
	{
		for (auto& Item : PropertiesMap)
		{
			OutPropertiesSimpleMap.AddDefaulted();
			OutPropertiesSimpleMap.Last().Key = Item.Key;
			OutPropertiesSimpleMap.Last().Type = Item.Type;
			OutPropertiesSimpleMap.Last().ReliableType = Item.ReliableType;
		}
	}

	// That's reasonable but seems messy, consider refactoring...
	uint64 CachingConditionalTaskID = 0;

	FORCEINLINE bool operator!=(const FTsRepArchive& Other) const
	{
		return !this->operator==(Other);
	}
	FORCEINLINE bool operator==(const FTsRepArchive& Other) const
	{
		if (PropertiesMap.Num() != Other.PropertiesMap.Num())
		{
			return false;
		}
		// Fast path: compare a cached fingerprint (computed lazily). If fingerprints match,
		// archives are identical. If not, fall back to element-wise comparison.
		if (GetPropertiesFingerprint() == Other.GetPropertiesFingerprint())
		{
			return true;
		}
		// Fallback to detailed compare when fingerprints differ (rare)
		for (int32 i = 0; i < PropertiesMap.Num(); ++i)
		{
			if (!(PropertiesMap[i] == Other.PropertiesMap[i]))
			{
				return false;
			}
		}
		return true;
	}

	FTsRepArchive& operator=(const FTsRepArchive& Other)
	{
		InvalidateWireSchema();
		PropertiesMap = Other.PropertiesMap;
		// Copy fingerprint from Other to avoid recomputing
		PropertiesFingerprint = Other.PropertiesFingerprint;
		bPropertiesFingerprintDirty = Other.bPropertiesFingerprintDirty;
		WireSchemaFingerprint = Other.WireSchemaFingerprint;
		bWireSchemaFingerprintDirty = Other.bWireSchemaFingerprintDirty;
		return *this;
	}

	// Return a cheap 64-bit fingerprint of the properties (order and content).
	// Computed lazily and cached; invalidated whenever the properties change.
	uint64 GetPropertiesFingerprint() const;
	// Fingerprint of only the ordered fields that determine value decoding. Delivery policy
	// (reliability, lifetime, visibility, universal routing) may legitimately differ in reconstructed
	// client/replay archives and must not reject an otherwise byte-compatible payload.
	uint64 GetWireSchemaFingerprint() const;

	// A payload producer captures both values when it frames property bytes. The shared epoch remains
	// valid if this archive moves between containers, and AddNetType advances it so an older queued or
	// reliable-cached encoding can be rejected before send/resend.
	TSharedPtr<const FTsRepWireSchemaEpoch, ESPMode::ThreadSafe> GetWireSchemaEpoch() const
	{
		return WireSchemaEpoch;
	}

	uint32 GetWireSchemaGeneration() const
	{
		return WireSchemaEpoch.IsValid() ? WireSchemaEpoch->GetGeneration() : 0;
	}

	void MarkWireSchemaFinalized() const
	{
		if (WireSchemaEpoch.IsValid())
		{
			WireSchemaEpoch->MarkFinalized();
		}
	}

	bool IsWireSchemaFinalized() const
	{
		return WireSchemaEpoch.IsValid() && WireSchemaEpoch->IsFinalized();
	}

	uint32 IncrementWireSchemaEnvelopeFailureCount() const
	{
		return WireSchemaEpoch.IsValid() ? WireSchemaEpoch->IncrementEnvelopeFailureCount() : 0;
	}

	void ResetWireSchemaEnvelopeFailureCount() const
	{
		if (WireSchemaEpoch.IsValid())
		{
			WireSchemaEpoch->ResetEnvelopeFailureCount();
		}
	}

private:
	void InvalidateWireSchema();
	void CheckNetConnectionsValid(TArray<TObjectPtr<UNetConnection>>& ClientConnections);
	bool InitChangedList(uint64 UniquePlayerId);
	ETsWriteStatus WriteInternal(const uint64 UniqueNetIdRepl, FBitWriter& Writer,
		bool bApplyAutonomousReliable, bool bRecipientFilterPrepared,
		ETsRepDeltaWriteOutcome* OutOutcome TSREP_DEBUG_STR_OUT_PARAM_TAIL, FTsRepWriteBatch* Batch = nullptr);
	void MarkChanged(int32 Index);
	void MarkEverChanged(int32 Index);
	template<class T>
	FTsRepPropertyInfo* PushT(const FString& Key, const T& Value);

	template<class T>
	T* GetPtrT(const FString& Key);

	void* GetBufferValue(const FString& Key);

	void* GetBufferValue(const FString& Key, SIZE_T& OutDataSize);

	FString GetKey(uint8 Index) const;

	static int32 GetTypeSize(ETsNetSerializationParamType Type);

	int32 GetPropBitSize(const FString& Key);

	// void SetPropBitSize(const FString& Key, const uint16 InDataBitSize);

	void SetPropByteSize(const FString& Key, SIZE_T InDataByteSize);

	// bReadSomething reports whether any property reached the target object. OutOutcome additionally
	// reports why nothing did, which the caller needs in order to pick a recovery action - see
	// ETsRepApplyOutcome.
	void SerializeFromReader(FTsRepBitReader& Reader, UObject* Object, bool& bReadSomething, ETsRepApplyOutcome& OutOutcome);

	void DebugCheck();

	bool PushSerializedDataToObject(UObject* InObj, const FString& InKey, ETsNetSerializationParamType ParamType, auto& InDataValue, int32 InDataSize, int32 InPropertyIndex);

	bool IsPushingIdenticalDataTimeOverdue(const FString& InKey) const;

	double GetPushingIdenticalDataInterval(const FString& InKey) const;

	TMap<FString, double> LastPushedToObjectTimeList;

	// Client-side state for replicated UObject references that arrived before their target NetGUID
	// was imported into GuidCache. These entries are deliberately not written to the normal value
	// buffer and are not acked, so a reliable resend remains eligible for application once the
	// referenced actor becomes resolvable.
	struct FPendingObjectReferenceState
	{
		uint64 ObjectId = 0;
		int32 AttemptCount = 0;
		double FirstSeenTimeSeconds = 0.0;
		double LastLogTimeSeconds = 0.0;
	};
	TMap<FString, FPendingObjectReferenceState> PendingObjectReferenceStates;

	TMap<uint64, bool> HashAcked;

	TMap<uint64, FChangeListData> ChangedList;

	TBitArray<> EverChangedBitList;

	double LastCheckAckedTime;

	double LastActiveTime;

	uint64 DataBitsSent;

	TMap<uint8, uint64> DataBitsReceived;

	TArray<FTsRepPropertyInfo> PropertiesMap;

	// Cache for faster key lookups to reduce repeated FindByPredicate calls
	mutable TSet<FString> PropertyKeyCache;

	// Cached fingerprint to speed up archive comparisons. Computed lazily.
	mutable uint64 PropertiesFingerprint = 0;
	mutable bool bPropertiesFingerprintDirty = true;
	mutable uint64 WireSchemaFingerprint = 0;
	mutable bool bWireSchemaFingerprintDirty = true;
	TSharedPtr<FTsRepWireSchemaEpoch, ESPMode::ThreadSafe> WireSchemaEpoch;

	// Cache for pending values when HasNetType fails
	struct FCachedPropertyValue
	{
		FString Key;
		ETsNetSerializationParamType Type;
		TArray<uint8> Data;
		TOptional<FString> StringValue;
		double CachedTime;

		FCachedPropertyValue()
			: Type(NS_None), CachedTime(0.0)
		{}
	};

	TArray<FCachedPropertyValue> PendingPropertyValues;

	bool WasChanged(const uint64 NewPlayer);

	bool bJustPushed = false;

	bool bUniversal = false;

	bool bHasbegunPlay = false;
};
