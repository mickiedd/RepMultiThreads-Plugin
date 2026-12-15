// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "TsRepClientFlowControl.h"
#include "Engine/NetSerialization.h"
#include "Misc/NetworkGuid.h"

// Macro to indicate no retry is needed for certain operations
#define OBJECT_UNIQUE_TYPE uint32
#define PLAYER_UNIQUE_TYPE uint64

#define HIGH_PRIORITY 0
#define MIDDLE_PRIORITY 1
#define LOW_PRIORITY 10

DECLARE_STATS_GROUP(TEXT("Stat TsRepThread"),STATGROUP_TsRepThread, STATCAT_Advanced);
DECLARE_MEMORY_STAT( TEXT( "TsRepThread Memory" ), STAT_TsRepThread_Memory, STATGROUP_TsRepThread );

#include "CoreMinimal.h"
#include "TsRepArchive.h"
#include "TsRepEndpoint.h"
#include "TsRepRouterProtocol.h"
#include "TsRepReliableRpcReceiver.h"
#include "IPAddress.h"
#include "NetGUIDStructs.h"
#include "Containers/LockFreeList.h"
#include "HAL/PlatformAtomics.h"
#include "Enums/TsRepEnums.h"
#include "Structs/ISerializableNetData.h"

extern int32 GRawDataMissingRetryCountLimitation;

struct FObjUniqueIdVectorPair
{
	OBJECT_UNIQUE_TYPE ObjUniqueId;
	FVector_NetQuantize Location;

	FObjUniqueIdVectorPair() : ObjUniqueId(0), Location(FVector::ZeroVector) {}
	FObjUniqueIdVectorPair(OBJECT_UNIQUE_TYPE InObjUniqueId, const FVector& InLocation)
		: ObjUniqueId(InObjUniqueId), Location(InLocation) {
	}

	FORCEINLINE bool operator==(const FObjUniqueIdVectorPair& Other) const
	{
		return ObjUniqueId == Other.ObjUniqueId && Location == Other.Location;
	}
};

// Immutable router-initialization snapshot handed from the game thread to the Rep thread.
// The endpoint carries the host, family and router connection port; the Rep thread derives its
// own mutable FInternetAddr from this value, so no string is parsed and no address is shared.
struct FInitRouterSocketData
{
	FTsRepEndpointKey Endpoint;
	uint16 DSPort;
	uint32 ClientSessionGeneration = 0;
	uint64 PrimarySessionToken = 0;
	uint16 RouterPort = 0;
};


struct FReplayRecordOpData
{
	bool bStart;
	bool bStop;
	FString DemoFileName;
	float FrameTime;
};

struct REPMULTITHREADS_API FServerTsRepArchiveInitData
{
	OBJECT_UNIQUE_TYPE UniqueObjID;
	FTsRepArchive TsRepArchive;
};

struct REPMULTITHREADS_API FServerReceivedPlayerTravelData
{
	~FServerReceivedPlayerTravelData();
	void Init(uint16 InFromDSPort, uint16 InMsgId, const void* InData, uint16 InDataSize);
	uint16 FromDSPort = 0;
	uint16 MsgId = 0;
	void* Data = nullptr;
	uint16 DataSize = 0;
};

struct REPMULTITHREADS_API FCommonPendingData
{
	// Add small buffer optimization with a reasonable inline buffer size
	static constexpr uint16 INLINE_BUFFER_SIZE = 128;

	FCommonPendingData(ECommonPendingDataType InType, const void* InData, uint16 InDataSize);
	~FCommonPendingData();

	ECommonPendingDataType Type;
	uint16 DataSize = 0;

	// Wall-clock time this command was pushed onto the queue (set in the constructor on the pushing
	// thread). The lock-free FIFO's push/pop ordering gives a happens-before edge to the draining
	// thread, so it can compute QueueWaitSeconds = FPlatformTime::Seconds() - PushTimeSeconds without
	// synchronization. Used by the queue-backpressure metric to measure how long connection-lifecycle
	// commands (C_ServerBroadcastClients Remove/Add/Disconnect ...) wait behind high-volume data
	// commands (e.g. C_ServerBroadcastClientsUpdateLastActiveTimeSeconds) under a bandwidth burst --
	// the wait that halts zombie cleanup. Zero in Shipping (unused there).
	double PushTimeSeconds = 0.0;

	// Union to either use inline buffer or dynamically allocated memory
	union {
		void* LargeData = nullptr;
		uint8 InlineData[INLINE_BUFFER_SIZE];
	};

	// Helper to check if we're using inline data
	bool IsUsingInlineData() const { return DataSize <= INLINE_BUFFER_SIZE; }

	// Helper to get the actual data pointer
	void* GetData() const { return IsUsingInlineData() ? (void*)InlineData : LargeData; }
};

struct FFlushNetOpData
{

};

struct REPMULTITHREADS_API FServerSideHandshakeStatus
{
    FServerSideHandshakeStatus() { Reset(); }
    void Reset();
	// Records the canonical DS-observed source endpoint. Ownership, change detection and the
	// client identity all compare the full key, so an IPv6 source is representable (plan section 4).
	void ResetIfChanged(const FTsRepEndpointKey& InEndpoint);
    void AcceptConnection();
    bool IsValid() const;
    bool IsAcceptConnection() const;
    bool IsExceedTryCount() const;

	uint16 GetPort() const
	{
		return Endpoint.Port;
	}

	FString ToString() const
	{
		return FString::Printf(TEXT("Endpoint:%s, HandshakeFinish:%s, LastSentHelloTime:%.3f, LastAcceptConnectionTime:%.3f, TryCount:%d"),
			*Endpoint.ToString(), bHandshakeFinish ? TEXT("True") : TEXT("False"), LastSentHelloTime, LastAcceptConnectionTime, TryCount);
	}

	const FTsRepEndpointKey& GetEndpoint() const
	{
		return Endpoint;
	}

	// True when this handshake owns exactly the given endpoint.
	bool OwnsEndpoint(const FTsRepEndpointKey& InEndpoint) const
	{
		return Endpoint == InEndpoint;
	}

	// Legacy packed IPv4 endpoint id, retained only for the DS-to-Lord client-message tag, whose
	// consumer still unpacks an IPv4 address. Returns zero for an IPv6 endpoint so that path fails
	// closed instead of misrouting; see the router egress note in the IPv6 refactor plan.


	SIZE_T GetMemoryFootprint() const
	{
		return sizeof(FServerSideHandshakeStatus);
	}

    bool bHandshakeFinish;
    double LastSentHelloTime;
    double LastAcceptConnectionTime;
    int32 TryCount = 0;
private:
	FTsRepEndpointKey Endpoint;
};

struct REPMULTITHREADS_API FServerSideUniversalData
{
	FServerSideUniversalData(ERouterTransferDataType InTransferType, uint16 InToDSPort, const FNetworkGUID InNetGUID, const void* InData, const SIZE_T InDataSize);
	~FServerSideUniversalData();
    ERouterTransferDataType TransferType;
	// 0 Stand for All ports.
	uint16 ToDSPort;
	FNetworkGUID NetGUID;
	void* Data = nullptr;
	SIZE_T DataSize = 0;
    // Local queue metadata only; never serialized into the universal wire envelope.
    FTsRepRouterRoute ClientPeerId;
    double AddedTimeSeconds = 0;
};

#define NO_NEED_RETRY -1
struct REPMULTITHREADS_API FServerSideBaseData
{
	FServerSideBaseData(const void* InData, const SIZE_T InDataSize);
	~FServerSideBaseData();
	// Queue ownership moves by pointer. A shallow copy would alias the source's payload.
	FServerSideBaseData(const FServerSideBaseData&) = delete;
	FServerSideBaseData& operator=(const FServerSideBaseData&) = delete;
	SIZE_T GetPayloadAllocationSize() const;
	void* Data = nullptr;
	SIZE_T DataSize;
	double TimeSeconds;
private:
	alignas(uint64) uint8 InlineData[64];
};
struct REPMULTITHREADS_API FServerSideData : FServerSideBaseData
{
	FServerSideData(PLAYER_UNIQUE_TYPE InPlayerId, EServerRawDataType InRawDataType,
		const void* InData, SIZE_T InDataSize, int32 InPriority,
		int32 InRetryCount = NO_NEED_RETRY, bool bInIsResend = false,
		uint16 InOriginalPacketID = 0, uint64 InEndpointGeneration = 0,
		uint64 InPrimarySessionToken = 0,
		TSharedPtr<const FTsRepWireSchemaEpoch, ESPMode::ThreadSafe> InWireSchemaEpoch = nullptr,
		uint32 InWireSchemaGeneration = 0);
	std::shared_ptr<TsRepClientFlowControl::FReplayRecord> ReplayRecord;
	PLAYER_UNIQUE_TYPE ToPlayerId;
	EServerRawDataType RawDataType;
	int32 Priority;
	int32 RetryCount;
	double AddedTimeSeconds;
	bool bIsResend = false;       // 是否为重发包（缺包补发）
	uint16 OriginalPacketID = 0;  // 重发时的原始 PacketID
	// Route identity captured when the work item is created. A player id can be reused by a fast
	// reconnect; queued bytes from the predecessor must never resolve to the replacement route.
	uint64 EndpointGeneration = 0;
	uint64 PrimarySessionToken = 0;
	TSharedPtr<const FTsRepWireSchemaEpoch, ESPMode::ThreadSafe> WireSchemaEpoch;
	uint32 WireSchemaGeneration = 0;
	bool IsWireSchemaCurrent() const
	{
		return !WireSchemaEpoch.IsValid() ||
			WireSchemaEpoch->IsCurrent(WireSchemaGeneration);
	}
	bool IsOverdue() const;
	// Same test against a caller-supplied timestamp, so a sweep over many entries only pays for one
	// FPlatformTime::Seconds() call instead of one per entry.
	bool IsOverdue(double InNowSeconds) const;
private:
	friend struct FServerSideClientInfo;
	// Only the current insertion of a reused packet ID may be evicted.
	int32 CacheOrderIndex = INDEX_NONE;
};

struct REPMULTITHREADS_API FServerSideDividedPacketData : FServerSideBaseData
{
	FServerSideDividedPacketData(const void* InData, const SIZE_T InDataSize, int32 InRetryCount);
	int32 RetryCount;
};

struct REPMULTITHREADS_API FServerSideClientInfo
{
	std::shared_ptr<TsRepClientFlowControl::FReplayRecordingState> ReplayRecording;
	explicit FServerSideClientInfo(int32 InUniqueId, PLAYER_UNIQUE_TYPE InPlayerUniqueId);
	virtual ~FServerSideClientInfo();
	virtual bool IsClientAlive() const;
	virtual bool IsValid() const;
	virtual int32 SendToRouter(uint8 InPriority, uint8* InData, SIZE_T InDataSize);
	//virtual bool IsRelevancyFor(const OBJECT_UNIQUE_TYPE InObjUniqueId) const;
	virtual FString ToString() const;
	virtual void SaveToFile() { }
	virtual SIZE_T GetMemoryFootprint() const;
	double GetHandshakeFinishElaspedTime() const;
	void InitHandshake(const FTsRepEndpointKey& InEndpoint);
	bool Reset(const FTsRepEndpointKey& InEndpoint, uint64 InEndpointGeneration,
		uint64 InPrimarySessionToken);
	void UndoHandshake();
	bool AcceptConnection(uint64 InEndpointGeneration);
	virtual bool TickHandshake();
	bool AddRelevancyObj(const OBJECT_UNIQUE_TYPE InObjUniqueId, uint64 InCurrentFrameCounter);
	virtual void AddCachedRawData(const EServerRawDataType InRawDataType, uint16 InRawDataPacketID,
		const void* InData, SIZE_T InDataSize, int32 InPriority = 10,
		int32 InRetryCount = NO_NEED_RETRY,
		TSharedPtr<const FTsRepWireSchemaEpoch, ESPMode::ThreadSafe> InWireSchemaEpoch = nullptr,
		uint32 InWireSchemaGeneration = 0);
	void UpdateCachedRawDataRetryCount(uint16 InRawDataPacketID, int32 InRetryCount);
	TArray<uint8> FetchCachedRawData(EServerRawDataType& OutRawDataType, uint16 InRawDataPacketID,
		SIZE_T& OutDataSize, int32& OutRetryCount,
		TSharedPtr<const FTsRepWireSchemaEpoch, ESPMode::ThreadSafe>* OutWireSchemaEpoch = nullptr,
		uint32* OutWireSchemaGeneration = nullptr);
	void ClearCachedRawData();
	int32 GetCachedRawDataCount() const;
	FString GetCachedRawDataDetails() const;
	int32 GetCachedDividedPacketDataCount() const;
	void AddCachedDividedPacketData(uint16 InDividedPacketID, const void* InData, SIZE_T InDataSize, int32 InRetryCount);
	TArray<uint8> FetchCachedDividedPacketData(uint16 InDividedPacketID, SIZE_T& OutDataSize, int32& OutRetryCount);
	void ClearCachedDividedPacketData(PLAYER_UNIQUE_TYPE InUniquePlayerId, uint16 AckedDividedPacketID);
	// Drops every cached divided packet for this client. Called when the divided-ID watermark is
	// reset (UndoHandshake / DisconnectNow), because after the reset the surviving entries are keyed
	// by IDs the client will never reference again - they are pure leak plus a source of key
	// collisions against freshly allocated low IDs.
	void ClearAllCachedDividedPacketData(PLAYER_UNIQUE_TYPE InUniquePlayerId);
	//void UpdatePlayerLocation(const FVector& InPlayerLocation);
	//void ClearObjRelevancy(uint64 InCurrentFrameCounter);
	//void ClearObj(const OBJECT_UNIQUE_TYPE InObjUniqueId);
	// bool ContainObj(const OBJECT_UNIQUE_TYPE InObjUniqueId) const;
	bool OwnsEndpoint(const FTsRepEndpointKey& InEndpoint) const;
	bool HasCurrentPrimarySession() const;
	bool IsHandshakeAccepted() const { return HandshakeStatus.IsAcceptConnection(); }
	// For Main only, immediately after validating the queued record against the live route.
	bool IsReadyForValidatedRoute(uint64 Generation, uint64 Session) const
	{
		return EndpointGeneration == Generation && PrimarySessionToken == Session && HandshakeStatus.IsValid();
	}
	uint64 GetEndpointGeneration() const { return EndpointGeneration; }
	const FTsRepEndpointKey& GetEndpoint() const { return HandshakeStatus.GetEndpoint(); }
	uint64 GetPrimarySessionToken() const { return PrimarySessionToken; }
	// Only Main sends gameplay packets. Each proven replacement route installs its own capabilities.
	uint64 ClientFeatureBits = 0;
	// Shared ownership keeps queued game-thread work on its original route's receipt state.
	TSharedRef<FTsRepReliableRpcReceiver, ESPMode::ThreadSafe> ReliableRPCReceipts =
		MakeShared<FTsRepReliableRpcReceiver, ESPMode::ThreadSafe>();
	void Destroy();
	// Cached Relevancy from GameThread.
	// TMap<OBJECT_UNIQUE_TYPE, uint64> ObjHasRelevancy;
	// Cached Raw Data,
	// Waiting to Send Again.
	TMap<uint16, FServerSideData*> CachedRawData;
	// Insertion order, including stale slots from replaced or invalidated packet IDs.
	TArray<uint16> CachedRawDataOrder;
	TMap<uint16, FServerSideDividedPacketData*> CachedDividedPacketData;
	// Make sure handshake finish, before sending any data.
	double LastActiveTimeSeconds;
	double LastFullDataTimeSeconds;
	// Wall-clock time (FPlatformTime::Seconds) this entry was FIRST observed with no matching live
	// UNetConnection in NetConnectionsLocalPlayerIds. 0 = currently backed by a live connection.
	// Drives the authoritative-liveness GC in ServerTickClientSockets: the age-based IsClientAlive()
	// heartbeat stays true while a disconnected client keeps re-handshaking the secondary channel, so
	// orphans are instead reaped once this has aged past the grace window. Reset to 0 the moment the
	// id reappears in the live set (handshake completing / legitimate relogin with the same IP:port).
	double FirstSeenOrphanTimeSeconds = 0.0;
	// From Game Thread.
	//FVector PlayerLocation;
	// Generated by the Owner.
	int32 UniqueId = -1;
	PLAYER_UNIQUE_TYPE PlayerUniqueId = 0;
	uint64 DataSent = 0;

	uint16 CurrentPacketId = 0;
	uint16 GeneratePacketId();
	void ResetPacketId();
private:
	FServerSideHandshakeStatus HandshakeStatus;
	// Monotonic admission generation of the installed secondary endpoint. Per-thread add commands
	// can be delayed independently; rejecting an older generation prevents a late fan-out from
	// rolling one thread back to a superseded route.
	uint64 EndpointGeneration = 0;
	// Stable identity of the authenticated primary UNetConnection that received this route's
	// challenge. It prevents cleanup from a superseded same-id primary session removing this route.
	uint64 PrimarySessionToken = 0;
	// Wall-clock time (FPlatformTime::Seconds) of the last overdue sweep for THIS client. The sweep
	// used to be throttled by a function-local static call counter shared by every client on the
	// thread, so with N clients each client was only swept every N*100 adds. Per-client + time-based
	// makes the cadence independent of the connection count.
	double LastCachedRawDataCleanupTimeSeconds = 0.0;
	int32 CachedRawDataHead = 0;

	// Helper methods for cache management
	// InNowSeconds: shared timestamp for the whole sweep (see FServerSideData::IsOverdue(double)).
	void CleanupOverdueCachedRawData(double InNowSeconds);
	void EnforceCachedRawDataSizeLimit();
	void CompactCachedRawDataOrder();
};

struct REPMULTITHREADS_API FServerSideReplayClientInfo final : FServerSideClientInfo
{
	FServerSideReplayClientInfo(int32 InUniqueId, PLAYER_UNIQUE_TYPE InPlayerUniqueId);
	virtual ~FServerSideReplayClientInfo() override;
	virtual bool IsClientAlive() const override { return true; } // Always Alive.
	virtual bool IsValid() const override { return true; } // Always Valid for HandshakeStatus.
	virtual void AddCachedRawData(const EServerRawDataType InRawDataType, uint16 InRawDataPacketID,
		const void* InData, SIZE_T InDataSize, int32 InPriority, int32 InRetryCount,
		TSharedPtr<const FTsRepWireSchemaEpoch, ESPMode::ThreadSafe> InWireSchemaEpoch = nullptr,
		uint32 InWireSchemaGeneration = 0) override { } // Do Nothing.
	virtual int32 SendToRouter(uint8 InPriority, uint8* InData, SIZE_T InDataSize) override;
	virtual bool TickHandshake() override { return true; };
	//virtual bool IsRelevancyFor(const uint32 InObjUniqueId) const override { return true; } // Relevancy to All.
	virtual FString ToString() const override;
	virtual void SaveToFile() override;
	virtual SIZE_T GetMemoryFootprint() const override;
private:
	TMap<uint64, TArray<FServerSideBaseData*>> ReplayCachedData;
};

struct REPMULTITHREADS_API FServerCacheObjLocationData
{
	TArray<uint32> ObjUniqueIdList;
	TArray<FVector> ObjLocationList;
};

struct REPMULTITHREADS_API FServerRemoveObjRelevancyData
{
	PLAYER_UNIQUE_TYPE PlayerUniqueId;
	OBJECT_UNIQUE_TYPE UniqueObjID;
};

struct REPMULTITHREADS_API FServerObjectToRemoveData
{
	uint64 UniqueID;
	EServerRawDataType RawDataType;
};

struct REPMULTITHREADS_API FServerCacheUniversalData
{
	FServerCacheUniversalData();
	~FServerCacheUniversalData();
	void Init(const void* InData, SIZE_T InDataSize);
	void* Data = nullptr;
	SIZE_T DataSize = 0;
};

struct REPMULTITHREADS_API FServerRelevancyInitData
{
	PLAYER_UNIQUE_TYPE PlayerUniqueId;
	OBJECT_UNIQUE_TYPE ObjUniqueId;
	// Cache current frame counter to Implement UObject relevancy update.
	uint64 CurrentFrameCounter;
	FVector PlayerLocation;
};

struct REPMULTITHREADS_API FServerConnectionOp
{
	FServerConnectionOp(bool bInAdd, PLAYER_UNIQUE_TYPE InPlayerUniqueId,
		uint64 InPrimarySessionToken);
	bool bAdd;
	PLAYER_UNIQUE_TYPE PlayerUniqueId;
	uint64 PrimarySessionToken;
};

// Local queue metadata only; never serialized onto the replication wire.
struct FTsRepObjectLocationLifetime
{
	uint64 Generation = 0;
	uint64 RegistrationSerial = 0;
};

struct REPMULTITHREADS_API FServerRawData
{
	// Object Specify or Player Specify.
	FServerRawData(const EServerRawDataType InRawDataType, const uint64 InObjUniqueID, const void* InRawData, const uint32 InDataSize, const FString& InKey, const ETsNetSerializationParamType InType);
	// For Global Only.
	FServerRawData(const void* InRawData, const uint32 InDataSize, const FString& InKey, const ETsNetSerializationParamType InType);
	~FServerRawData();
	FServerRawData(const FServerRawData&) = delete;
	FServerRawData& operator=(const FServerRawData&) = delete;
	EServerRawDataType RawDataType;
	uint64 UniqueID;
	void* RawData = nullptr;
	uint32 DataSize;
	FString Key;
	ETsNetSerializationParamType Type;
	FTsRepObjectLocationLifetime LocationLifetime;
private:
	// The consumer reads doubles and 64-bit integers directly from RawData.
	alignas(uint64) uint8 InlineData[sizeof(uint64)];
};

struct REPMULTITHREADS_API FServerAddNetTypeData : public ISerializableNetData
{
	FServerAddNetTypeData(): RawDataType(), UniqueID(0), Type(), ReliableType(), bUniversal(false), LifetimeCondition(COND_None), VisibleType(Visible_All) { }
	FServerAddNetTypeData(const EServerRawDataType InRawDataType, const uint64 InUniqueID, const uint64 InOuterUniqueID, FString InKey, uint8 InType, const ETsRepReliableType InReliableType, const bool bInUniversal, const ELifetimeCondition InLifetimeCondition, FString InDebugName, const ETsRepVisibleType InVisibleType = Visible_All);
	FServerAddNetTypeData(const EServerRawDataType InRawDataType, const uint64 InPlayerUniqueID, FString InKey, uint8 InType, const ETsRepReliableType InReliableType, const bool bInUniversal, const ELifetimeCondition InLifetimeCondition, FString InDebugName, const ETsRepVisibleType InVisibleType = Visible_All);
	FServerAddNetTypeData(FString InKey, uint8 InType, const ETsRepReliableType InReliableType, const bool bInUniversal, const ELifetimeCondition InLifetimeCondition, FString InDebugName, const ETsRepVisibleType InVisibleType = Visible_All);
	void Write(FTsRepWriter& Writer) const;
	void Read(FTsRepReader& Reader);
	FString ToString() const;
	EServerRawDataType RawDataType;
	uint64 UniqueID;
	uint64 OuterUniqueID;
	FString Key;
	ETsNetSerializationParamType Type;
	ETsRepReliableType ReliableType;
	bool bUniversal;
	ELifetimeCondition LifetimeCondition;
	ETsRepVisibleType VisibleType;
	FString DebugName;
	FServerAddNetTypeData& operator=(const FServerAddNetTypeData& Other)
	{
		RawDataType = Other.RawDataType;
		UniqueID = Other.UniqueID;
		Key = Other.Key;
		Type = Other.Type;
		ReliableType = Other.ReliableType;
		bUniversal = Other.bUniversal;
		VisibleType = Other.VisibleType;
		return *this;
	};
};

struct REPMULTITHREADS_API FServerPlayerIdAckedData
{
	FServerPlayerIdAckedData(const OBJECT_UNIQUE_TYPE InObjUniqueID, const PLAYER_UNIQUE_TYPE InPlayerUniqueId, const bool bInAcked);
	OBJECT_UNIQUE_TYPE ObjUniqueID;
	PLAYER_UNIQUE_TYPE PlayerUniqueId;
	bool bAcked;
};

struct REPMULTITHREADS_API FServerPlayerSpecifyAckedData
{
	PLAYER_UNIQUE_TYPE PlayerUniqueId;
	bool bAcked;
	uint64 EndpointGeneration;
	uint64 PrimarySessionToken;
};

struct REPMULTITHREADS_API FServerObjectsAllAckedData
{
	PLAYER_UNIQUE_TYPE PlayerUniqueId;
	bool bAcked;
	uint64 EndpointGeneration;
	uint64 PrimarySessionToken;
};

struct REPMULTITHREADS_API FObjRelevancyInfo
{
	PLAYER_UNIQUE_TYPE PlayerUniqueId;
	uint64 CachedFrameCounter;
};

struct REPMULTITHREADS_API FServerExecData
{
	EServerExecCmdType ExecCmd;
	PLAYER_UNIQUE_TYPE FromPlayerUniqueId;
	FString CmdValue;
};

struct REPMULTITHREADS_API FServerResendObjectPropertiesData
{
	PLAYER_UNIQUE_TYPE PlayerUniqueId;
	OBJECT_UNIQUE_TYPE ObjectUniqueId;
	int32 RetryCount;
	uint64 EndpointGeneration;
	uint64 PrimarySessionToken;
	bool IsExceedTryCount() const;
};

struct REPMULTITHREADS_API FServerResendObjectsPropertiesData
{
	PLAYER_UNIQUE_TYPE PlayerUniqueId;
	TArray<OBJECT_UNIQUE_TYPE> ObjectUniqueIds;
	uint64 EndpointGeneration;
	uint64 PrimarySessionToken;
};
