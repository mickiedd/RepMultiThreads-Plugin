// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "Structs/ServerSideStructs.h"
#include "Misc/Paths.h"
#include "Misc/FileHelper.h"

#include "TsRep.h"
#include "HAL/PlatformTime.h"
#include "RepUtils.h"
#include "TsRepRouter.h"

DECLARE_MEMORY_STAT( TEXT( "TsRepThread Memory1" ), STAT_TsRepThread_Memory1, STATGROUP_TsRepThread );
DECLARE_MEMORY_STAT( TEXT( "TsRepThread Memory8" ), STAT_TsRepThread_Memory8, STATGROUP_TsRepThread );
DECLARE_MEMORY_STAT( TEXT( "TsRepThread Memory9" ), STAT_TsRepThread_Memory9, STATGROUP_TsRepThread );
DECLARE_MEMORY_STAT( TEXT( "TsRepThread Memory10" ), STAT_TsRepThread_Memory10, STATGROUP_TsRepThread );
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickReceivedMessage7"), STAT_TsRepThread_ServerTickReceivedMessage7, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread AddCachedRawData"), STAT_TsRepThread_AddCachedRawData, STATGROUP_TsRepThread);

float GHandshakeValidTimeDelta = 0.5f;
FAutoConsoleVariableRef CVarHandshakeValidTimeDelta(
	TEXT("tsrep.HandshakeValidTimeDelta"),
	GHandshakeValidTimeDelta,
	TEXT("Wait for this time Delta is Confirm it's Valid Handshake.")
	);

int32 GHandshakeTryCountLimitation = 8;
FAutoConsoleVariableRef CVarHandshakeTryCountLimitation(
	TEXT("tsrep.HandshakeTryCountLimitation"),
	GHandshakeTryCountLimitation,
	TEXT("Will give up to Connect with that client, when handshake try count exceed this value.")
	);

float GSentHelloTimeDelta = 5.0f;
FAutoConsoleVariableRef CVarSentHelloTimeDelta(
	TEXT("tsrep.SentHelloTimeDelta"),
	GSentHelloTimeDelta,
	TEXT("Don't Send hello before this time seconds.")
	);

float GClientAliveTolerantTimeSecondsDelta = 15.0f;
FAutoConsoleVariableRef CVarClientAliveTolerantTimeSecondsDelta(
	TEXT("tsrep.ClientAliveTolerantTimeSecondsDelta"),
	GClientAliveTolerantTimeSecondsDelta,
	TEXT("Exceed this value of seconds, will remove client from the Server.")
	);

float GServerSideDataOverdueTimeSeconds = 180.f;
FAutoConsoleVariableRef CVarServerSideDataOverdueTimeSeconds(
	TEXT("tsrep.ServerSideDataOverdueTimeSeconds"),
	GServerSideDataOverdueTimeSeconds,
	TEXT("Server side data is considered overdue after this many seconds.")
	);

int32 GCachedRawDataMaxSize = 1000;
FAutoConsoleVariableRef CVarCachedRawDataMaxSize(
	TEXT("tsrep.CachedRawDataMaxSize"),
	GCachedRawDataMaxSize,
	TEXT("Maximum number of cached raw data entries per client. Oldest entries will be removed when limit is exceeded.")
	);

float GCachedRawDataCleanupIntervalSeconds = 5.f;
FAutoConsoleVariableRef CVarCachedRawDataCleanupIntervalSeconds(
	TEXT("tsrep.CachedRawDataCleanupIntervalSeconds"),
	GCachedRawDataCleanupIntervalSeconds,
	TEXT("Minimum seconds between overdue sweeps of a single client's CachedRawData. The size cap ")
	TEXT("(tsrep.CachedRawDataMaxSize) is what actually bounds the map under load; this sweep only ")
	TEXT("reclaims entries on clients that went quiet before filling the cap. <= 0 sweeps on every add.")
	);

FServerSideBaseData::FServerSideBaseData(const void* InData, const SIZE_T InDataSize)
	: DataSize(InDataSize), TimeSeconds(FPlatformTime::Seconds())
{
	check(InData || DataSize == 0);
	Data = InlineData;
	if (DataSize > sizeof(InlineData))
	{
		Data = FMemory::Malloc(DataSize);
		INC_MEMORY_STAT_BY(STAT_TsRepThread_Memory8, FMemory::GetAllocSize(Data))
	}
	if (DataSize) FMemory::Memcpy(Data, InData, DataSize);
}

SIZE_T FServerSideBaseData::GetPayloadAllocationSize() const
{
	return Data && Data != InlineData ? FMemory::GetAllocSize(Data) : 0;
}

FServerSideBaseData::~FServerSideBaseData()
{
	if (Data && Data != InlineData)
	{
		DEC_MEMORY_STAT_BY(STAT_TsRepThread_Memory8, FMemory::GetAllocSize(Data))
		FMemory::Free(Data);
	}
	Data = nullptr;
	DataSize = 0;
}

FServerSideData::FServerSideData(
	const uint64 InPlayerId,
	const EServerRawDataType InRawDataType,
	const void* InData,
	const SIZE_T InDataSize,
	const int32 InPriority,
	const int32 InRetryCount,
	const bool bInIsResend,
	const uint16 InOriginalPacketID,
	const uint64 InEndpointGeneration,
	const uint64 InPrimarySessionToken,
	TSharedPtr<const FTsRepWireSchemaEpoch, ESPMode::ThreadSafe> InWireSchemaEpoch,
	const uint32 InWireSchemaGeneration)
	: FServerSideBaseData(InData, InDataSize)
{
	ToPlayerId = InPlayerId;
	RawDataType = InRawDataType;
	Priority = InPriority;
	RetryCount = InRetryCount;
	AddedTimeSeconds = FPlatformTime::Seconds();
	bIsResend = bInIsResend;
	OriginalPacketID = InOriginalPacketID;
	EndpointGeneration = InEndpointGeneration;
	PrimarySessionToken = InPrimarySessionToken;
	WireSchemaEpoch = MoveTemp(InWireSchemaEpoch);
	WireSchemaGeneration = InWireSchemaGeneration;
}

bool FServerSideData::IsOverdue() const
{
	return IsOverdue(FPlatformTime::Seconds());
}

bool FServerSideData::IsOverdue(const double InNowSeconds) const
{
	check(AddedTimeSeconds > 0);
	return InNowSeconds - AddedTimeSeconds > GServerSideDataOverdueTimeSeconds;
}

void FServerSideHandshakeStatus::Reset()
{
	bHandshakeFinish = false;
	LastSentHelloTime = 0.0f;
	LastAcceptConnectionTime = 0.0f;
	Endpoint = {};
	TryCount = 0;
}

void FServerSideHandshakeStatus::ResetIfChanged(const FTsRepEndpointKey& InEndpoint)
{
	if (!(Endpoint == InEndpoint))
	{
		Reset();
		Endpoint = InEndpoint;
	}
}

void FServerSideHandshakeStatus::AcceptConnection()
{
	bHandshakeFinish = true;
	LastSentHelloTime = 0.0f;
	LastAcceptConnectionTime = FPlatformTime::Seconds();
	TryCount = 0;
}

bool FServerSideHandshakeStatus::IsValid() const
{
	return IsAcceptConnection() && !IsExceedTryCount() && FPlatformTime::Seconds() - LastAcceptConnectionTime > GHandshakeValidTimeDelta;
}

bool FServerSideHandshakeStatus::IsAcceptConnection() const
{
	return bHandshakeFinish && LastAcceptConnectionTime > 0.0f;
}

bool FServerSideHandshakeStatus::IsExceedTryCount() const
{
	return TryCount > GHandshakeTryCountLimitation;
}

FServerSideDividedPacketData::FServerSideDividedPacketData(const void* InData, const SIZE_T InDataSize, int32 InRetryCount = NO_NEED_RETRY)
	: FServerSideBaseData(InData, InDataSize)
{
	RetryCount = InRetryCount;
}

FServerSideClientInfo::FServerSideClientInfo(
	const int32 InUniqueId,
	const PLAYER_UNIQUE_TYPE InPlayerUniqueId)
	: LastFullDataTimeSeconds(0)
{
	UniqueId = InUniqueId;
	PlayerUniqueId = InPlayerUniqueId;
	HandshakeStatus = {};
	LastActiveTimeSeconds = 0.0f;
}

bool FServerSideClientInfo::IsClientAlive() const
{
	// This Method is Only Available in Main TsRep Thread (ERepFun_Main).
	return LastActiveTimeSeconds == 0 ||
		FPlatformTime::Seconds() - LastActiveTimeSeconds < GClientAliveTolerantTimeSecondsDelta;
}

bool FServerSideClientInfo::IsValid() const
{
	return HandshakeStatus.IsValid() && HasCurrentPrimarySession();
}

bool FServerSideClientInfo::HasCurrentPrimarySession() const
{
	if (PlayerUniqueId == REPLAY_CLIENT_UNIQUE_ID && PrimarySessionToken == 0)
	{
		return true;
	}
	return FTsRep::Cache().IsEndpointRouteActive(
		PlayerUniqueId, EndpointGeneration, PrimarySessionToken);
}

FServerSideClientInfo::~FServerSideClientInfo()
{
	ClearCachedRawData();
	for (const auto& Item : CachedDividedPacketData)
	{
		delete Item.Value;
	}
	CachedDividedPacketData.Empty();
	Destroy();
}

bool FServerSideClientInfo::Reset(
	const FTsRepEndpointKey& InEndpoint,
	const uint64 InEndpointGeneration,
	const uint64 InPrimarySessionToken)
{
	if (InEndpointGeneration < EndpointGeneration ||
		(InEndpointGeneration == EndpointGeneration && EndpointGeneration != 0 &&
			(!HandshakeStatus.OwnsEndpoint(InEndpoint) ||
				PrimarySessionToken != InPrimarySessionToken)) ||
		(InEndpointGeneration != 0 && InPrimarySessionToken == 0))
	{
		return false;
	}
	const bool bRouteChanged = EndpointGeneration != 0 &&
		(InEndpointGeneration != EndpointGeneration ||
			InPrimarySessionToken != PrimarySessionToken);
	if (bRouteChanged)
	{
		// Endpoint generations are session boundaries, even when NAT reuses the exact address.
		// Never let a replacement primary inherit acceptance, packet ids, or resend payloads.
		HandshakeStatus.Reset();
		ClientFeatureBits = 0;
		ClearCachedRawData();
		ClearAllCachedDividedPacketData(PlayerUniqueId);
		ResetPacketId();
		ReliableRPCReceipts = MakeShared<FTsRepReliableRpcReceiver, ESPMode::ThreadSafe>();
		LastActiveTimeSeconds = 0.0;
	}
	EndpointGeneration = InEndpointGeneration;
	PrimarySessionToken = InPrimarySessionToken;
	InitHandshake(InEndpoint);
	// A Reset means this entry is being (re)added because the client's secondary channel is active
	// again. Clear the orphan stamp so the authoritative-liveness GC restarts its grace window from
	// now instead of reusing a stale timestamp from a previous disconnect (which would make a re-added
	// entry look instantly past-grace and get reaped every tick — the observed OrphanGC reap storm).
	FirstSeenOrphanTimeSeconds = 0.0;
	return true;
}

double FServerSideClientInfo::GetHandshakeFinishElaspedTime() const
{
	return  IsValid() ? FPlatformTime::Seconds() - HandshakeStatus.LastAcceptConnectionTime : 0.f;
}

void FServerSideClientInfo::InitHandshake(const FTsRepEndpointKey& InEndpoint)
{
	HandshakeStatus.ResetIfChanged(InEndpoint);
}

int32 FServerSideClientInfo::SendToRouter(uint8 InPriority, uint8* InData, const SIZE_T InDataSize)
{
	if (!HasCurrentPrimarySession() || !InData || InDataSize == 0 ||
        InDataSize > TsRepRouterProtocol::MaxPublicDatagram)
	{
		return 0;
	}
	int32 BytesSent;
	{
		FTsRepWriter ClientMessageWriter;
        FTsRepRouterRunnable* DestinationRouter=FTsRepRouter::GetTsRouterThread();
        if (!DestinationRouter) return 0;
        FTsRepRouterRoute Route;
        Route.DSPort=FTsRep::Cache().DSPort;
        Route.DSInstance=DestinationRouter->GetInstanceId();
        Route.PlayerId=PlayerUniqueId;
        Route.PrimarySessionToken=PrimarySessionToken;
        Route.EndpointGeneration=EndpointGeneration;
        Route.Endpoint=HandshakeStatus.GetEndpoint();
        if (!FTsRep::Cache().TryGetActiveEndpointWireSessionId(PlayerUniqueId,
            EndpointGeneration,PrimarySessionToken,Route.WireSessionId)) return 0;
        if (!Route.IsValid()) return 0;
        TsRepRouterProtocol::WriteRoute(ClientMessageWriter,Route);
		ClientMessageWriter << InPriority;
		ClientMessageWriter.CopyFrom(InData, InDataSize);
        // Bypass Main's generic universal FIFO: client traffic enters the bounded router
        // handoff directly. Final egress on the Lord still aggregates all source DS traffic.
        FTsRepRouterRunnable* Router = FTsRepRouter::GetTsRouterThread();
        if (!Router || !Router->PushUniversalDataToLord(MakeUnique<FServerSideUniversalData>(
            RouterTransfer_ClientMessage, FTsRep::Cache().DSPort, FNetworkGUID(),
            ClientMessageWriter.GetData(), ClientMessageWriter.GetDataSize()))) return 0;
		BytesSent = ClientMessageWriter.GetDataSize();

		DataSent += BytesSent;

		// Stat.
		STAT_ADDITION_G(NumPackets, 1)
		STAT_ADDITION_G(NumBytesSent, BytesSent)
	}
	return BytesSent;
}

void FServerSideClientInfo::UndoHandshake()
{
	HandshakeStatus.bHandshakeFinish = false;
}

bool FServerSideClientInfo::AcceptConnection(const uint64 InEndpointGeneration)
{
	if (InEndpointGeneration != EndpointGeneration)
	{
		return false;
	}
	HandshakeStatus.AcceptConnection();
	return true;
}

bool FServerSideClientInfo::TickHandshake()
{
	// Check if clients need to Handshake.
	if (HandshakeStatus.IsExceedTryCount())
	{
		// If exceed try count for send hello, just remove this connection, and wait for Client request Connection again.
		// When Connection removed from the sever, Client will know that HeartBeat stop, and will send request automatically(unless it's dead.)
		return false;
	}
	if (HandshakeStatus.IsAcceptConnection())
	{
		// If Handshake is already finish, do not need to Send Hello again.
		return true;
	}
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickReceivedMessage7)
	if (FPlatformTime::Seconds() - HandshakeStatus.LastSentHelloTime > GSentHelloTimeDelta)
	{
		// Send hello to the client.
		HandshakeStatus.LastSentHelloTime = FPlatformTime::Seconds();
		// Make a try count to avoid infinity Sending Hello.
		++HandshakeStatus.TryCount;
		// Hello contains ClientPort that Server already Ensure that's Valid.
		uint16 Hello = HandshakeStatus.GetPort();
		const uint8 Priority = HandshakeStatus.TryCount > 1
            ? TsRepClientFlowControl::RecoveryPriority(HIGH_PRIORITY) : HIGH_PRIORITY;
		if (const int32 BytesSent = SendToRouter(Priority, static_cast<uint8*>(static_cast<void*>(&Hello)), sizeof(uint16));
			BytesSent >= sizeof(uint16))
		{
			if (GIsTsRepThreadDebugEnabled)
			{
				UE_LOG(LogTsRepThread, Log, TEXT("[Handshake - Server Step 1.1] Sent [%d] bytes, saying hello[%d] for request a handshake from the client[%s]."),
					   BytesSent,
					   HandshakeStatus.TryCount,
					*HandshakeStatus.ToString());
			}
		}
		else
		{
			UE_LOG(LogTsRepThread, Error, TEXT("%s: Failed to send hello to the client[%s], BytesSent: %d."),
				ANSI_TO_TCHAR(__FUNCTION__),
				*HandshakeStatus.ToString(),
				BytesSent);
		}
	}
	return true;
}
/*
bool FServerSideClientInfo::IsRelevancyFor(const OBJECT_UNIQUE_TYPE InObjUniqueId) const
{
	return ObjHasRelevancy.Contains(InObjUniqueId);
}

bool FServerSideClientInfo::AddRelevancyObj(const OBJECT_UNIQUE_TYPE InObjUniqueId, const uint64 InCurrentFrameCounter)
{
	bool bRet = false;
	if (!ObjHasRelevancy.Contains(InObjUniqueId))
	{
		ObjHasRelevancy.Add(InObjUniqueId);
		bRet = true;
	}
	ObjHasRelevancy[InObjUniqueId] = InCurrentFrameCounter;
	return bRet;
}*/

uint16 FServerSideClientInfo::GeneratePacketId()
{
	if (CurrentPacketId + 1 >= TNumericLimits<uint16>::Max())
	{
		// PacketID Overdue, Reset.
		CurrentPacketId = 0;
	}
	++CurrentPacketId;
	return CurrentPacketId;
}

void FServerSideClientInfo::ResetPacketId()
{
	CurrentPacketId = 0;
}

void FServerSideClientInfo::CleanupOverdueCachedRawData(const double InNowSeconds)
{
	bool bRemovedAny = false;
	for (auto It = CachedRawData.CreateIterator(); It; ++It)
	{
		if (It.Value() && It.Value()->IsOverdue(InNowSeconds))
		{
			delete It.Value();
			It.RemoveCurrent();
			bRemovedAny = true;
		}
	}

	if (bRemovedAny)
	{
		CompactCachedRawDataOrder();
	}
}

void FServerSideClientInfo::CompactCachedRawDataOrder()
{
	int32 Write = 0;
	for (int32 Read = CachedRawDataHead; Read < CachedRawDataOrder.Num(); ++Read)
	{
		const uint16 Id = CachedRawDataOrder[Read];
		FServerSideData* Entry = CachedRawData.FindRef(Id);
		if (Entry && Entry->CacheOrderIndex == Read)
		{
			Entry->CacheOrderIndex = Write;
			CachedRawDataOrder[Write++] = Id;
		}
	}
	checkSlow(Write == CachedRawData.Num());
	CachedRawDataOrder.SetNum(Write, EAllowShrinking::No);
	CachedRawDataHead = 0;
}

void FServerSideClientInfo::EnforceCachedRawDataSizeLimit()
{
	if (GCachedRawDataMaxSize <= 0)
	{
		// Unlimited.
		return;
	}

	// Evict from the front of the insertion-order list until back under the cap. Steady state is a
	// single eviction per add, but this also drains correctly if the cap is lowered at runtime.
	while (CachedRawData.Num() >= GCachedRawDataMaxSize && CachedRawDataHead < CachedRawDataOrder.Num())
	{
		const int32 Index = CachedRawDataHead++;
		const uint16 Id = CachedRawDataOrder[Index];
		FServerSideData* Entry = CachedRawData.FindRef(Id);
		if (Entry && Entry->CacheOrderIndex == Index)
		{
			delete Entry;
			CachedRawData.Remove(Id);
		}
	}
}

void FServerSideClientInfo::AddCachedRawData(
	const EServerRawDataType InRawDataType,
	const uint16 InRawDataPacketID,
	const void* InData,
	const SIZE_T InDataSize,
	const int32 InPriority,
	const int32 InRetryCount,
	TSharedPtr<const FTsRepWireSchemaEpoch, ESPMode::ThreadSafe> InWireSchemaEpoch,
	const uint32 InWireSchemaGeneration)
{
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_AddCachedRawData);

	if (!EnsureMsgf(InRetryCount <= GRawDataMissingRetryCountLimitation,
		TEXT("%s PacketId[%d] RetryCount Exceed: %d"), ANSI_TO_TCHAR(__FUNCTION__), InRawDataPacketID, InRetryCount)) return;

	// Copy while the source is still alive, including when replacing a cached payload.
	auto* Entry = new FServerSideData{
		0, InRawDataType, InData, InDataSize, InPriority, InRetryCount,
		false, 0, 0, 0, MoveTemp(InWireSchemaEpoch), InWireSchemaGeneration };

	// Overdue sweep, throttled per-client on wall-clock time.
	//
	// It is deliberately NOT triggered by "near the size cap": at the cap the map only spans
	// Num()/send-rate seconds of traffic (~20-30s at typical rates) while the overdue window is
	// tsrep.ServerSideDataOverdueTimeSeconds (180s by default), so a sweep there scans every entry
	// and frees nothing -- that was the per-packet O(Num()) cost on the Main rep thread. The cap
	// (enforced below) is what bounds the map under load; this sweep exists to reclaim entries on
	// clients that stopped sending before filling the cap.
	const double NowSeconds = FPlatformTime::Seconds();
	if (GCachedRawDataCleanupIntervalSeconds <= 0.f ||
		NowSeconds - LastCachedRawDataCleanupTimeSeconds >= GCachedRawDataCleanupIntervalSeconds)
	{
		LastCachedRawDataCleanupTimeSeconds = NowSeconds;
		CleanupOverdueCachedRawData(NowSeconds);
	}

	// Replacement frees its own slot before the capacity check. An old order
	// entry cannot evict its successor because their insertion indices differ.
	FServerSideData* Replaced = nullptr;
	if (CachedRawData.RemoveAndCopyValue(InRawDataPacketID, Replaced)) delete Replaced;
	if (GCachedRawDataMaxSize > 0 && CachedRawData.Num() >= GCachedRawDataMaxSize)
	{
		EnforceCachedRawDataSizeLimit();
	}

	// Charge one compaction to a whole batch of dead slots. Count replacements
	// and schema invalidations as well as the consumed prefix, even without a cap.
	const int32 Live = CachedRawData.Num();
	if (CachedRawDataOrder.Num() - Live >= FMath::Max(64, Live))
	{
		CompactCachedRawDataOrder();
	}
	Entry->CacheOrderIndex = CachedRawDataOrder.Add(InRawDataPacketID);
	CachedRawData.Add(InRawDataPacketID, Entry);
}

void FServerSideClientInfo::UpdateCachedRawDataRetryCount(const uint16 InRawDataPacketID, const int32 InRetryCount)
{
// Update the cached RetryCount so the per-packet retry count keeps increasing on resends.
	if (FServerSideData** Entry = CachedRawData.Find(InRawDataPacketID))
	{
		(*Entry)->RetryCount = InRetryCount;
	}
}

TArray<uint8> FServerSideClientInfo::FetchCachedRawData(
	EServerRawDataType& OutRawDataType,
	const uint16 InRawDataPacketID,
	SIZE_T& OutDataSize,
	int32& OutRetryCount,
	TSharedPtr<const FTsRepWireSchemaEpoch, ESPMode::ThreadSafe>* OutWireSchemaEpoch,
	uint32* OutWireSchemaGeneration)
{
	TArray<uint8> BufferValue;
	OutDataSize = 0;
	OutRetryCount = 0;
	if (OutWireSchemaEpoch)
	{
		OutWireSchemaEpoch->Reset();
	}
	if (OutWireSchemaGeneration)
	{
		*OutWireSchemaGeneration = 0;
	}
	if (FServerSideData** Entry = CachedRawData.Find(InRawDataPacketID))
	{
		FServerSideData* CachedData = *Entry;
		if (!CachedData->IsWireSchemaCurrent())
		{
			delete CachedData;
			CachedRawData.Remove(InRawDataPacketID);
			return BufferValue;
		}
		OutRawDataType = CachedData->RawDataType;
		OutDataSize = CachedData->DataSize;
		OutRetryCount = CachedData->RetryCount;
		if (OutWireSchemaEpoch)
		{
			*OutWireSchemaEpoch = CachedData->WireSchemaEpoch;
		}
		if (OutWireSchemaGeneration)
		{
			*OutWireSchemaGeneration = CachedData->WireSchemaGeneration;
		}
		BufferValue.Append(static_cast<uint8*>(CachedData->Data), CachedData->DataSize);
		//// Only Fetch Once.
		//delete CachedRawData[InRawDataPacketID];
		//CachedRawData.Remove(InRawDataPacketID);
	}
	return BufferValue;
}

void FServerSideClientInfo::ClearCachedRawData()
{
	for (auto& It : CachedRawData)
	{
		delete It.Value;
	}
	CachedRawData.Empty();
	CachedRawDataOrder.Empty();
	CachedRawDataHead = 0;
	LastCachedRawDataCleanupTimeSeconds = 0.0;
}

int32 FServerSideClientInfo::GetCachedRawDataCount() const
{
	return CachedRawData.Num();
}

FString FServerSideClientInfo::GetCachedRawDataDetails() const
{
	FString RetStr;
	TArray<uint16> Keys;
	CachedRawData.GetKeys(Keys);

	for (int32 i = 0; i < Keys.Num(); ++i)
	{
		if (i > 0)
		{
			RetStr += TEXT(",");
		}
		RetStr += FString::FromInt(Keys[i]);
	}

	return RetStr;
}

int32 FServerSideClientInfo::GetCachedDividedPacketDataCount() const
{
	return CachedDividedPacketData.Num();
}

void FServerSideClientInfo::ClearAllCachedDividedPacketData(PLAYER_UNIQUE_TYPE InUniquePlayerId)
{
	if (CachedDividedPacketData.Num() == 0)
	{
		return;
	}
	const int32 RemovedCount = CachedDividedPacketData.Num();
	for (const auto& It : CachedDividedPacketData)
	{
		delete It.Value;
	}
	CachedDividedPacketData.Empty();
	UE_LOG(LogTsRepThread, Warning,
		TEXT("%s: Player[%llu] dropped %d cached divided packet(s) - the divided-ID watermark restarts at 0 on reconnect, so entries keyed by pre-reset IDs can never be matched again."),
		ANSI_TO_TCHAR(__FUNCTION__),
		InUniquePlayerId,
		RemovedCount);
}

void FServerSideClientInfo::AddCachedDividedPacketData(const uint16 InDividedPacketID, const void* InData, const SIZE_T InDataSize, int32 InRetryCount)
{
	// An ID collision is expected, not exceptional: GenerateDividedPacketId restarts the per-player
	// watermark at 0 on reconnect (and wraps at uint16 max), while cached entries only leave this map
	// when the client ACKs them or a resend fetches them. Any packet the client never ACKed keeps its
	// slot, so a post-reset allocation eventually lands on a live key. Ensure() here meant one
	// ~1.5s FPlatformStackWalk::StackWalkAndDump on the replication thread per collision, which stalls
	// every player's replication; the recovery below (drop the stale entry, keep the new one) was
	// already correct on its own. ClearAllCachedDividedPacketData on reset makes this rare, but wrap
	// can still reach a stale key, so the guard stays - just silently.
	if (FServerSideDividedPacketData** Existing = CachedDividedPacketData.Find(InDividedPacketID))
	{
		delete *Existing;
		CachedDividedPacketData.Remove(InDividedPacketID);
	}
	if (EnsureMsgf(InRetryCount <= GRawDataMissingRetryCountLimitation, TEXT("%s DividedPacketID[%d] RetryCount Exceed: %d"), ANSI_TO_TCHAR(__FUNCTION__), InDividedPacketID, InRetryCount))
	{
		CachedDividedPacketData.Add(InDividedPacketID) = new FServerSideDividedPacketData { InData, InDataSize, InRetryCount } ;
	}
}

TArray<uint8> FServerSideClientInfo::FetchCachedDividedPacketData(const uint16 InDividedPacketID, SIZE_T& OutDataSize, int32& OutRetryCount)
{
	TArray<uint8> BufferValue;
	if (CachedDividedPacketData.Contains(InDividedPacketID))
	{
		OutDataSize = CachedDividedPacketData[InDividedPacketID]->DataSize;
		OutRetryCount = CachedDividedPacketData[InDividedPacketID]->RetryCount;
		BufferValue.Append(static_cast<uint8*>(CachedDividedPacketData[InDividedPacketID]->Data), CachedDividedPacketData[InDividedPacketID]->DataSize);
		// Only Fetch Once.
		delete CachedDividedPacketData[InDividedPacketID];
		CachedDividedPacketData.Remove(InDividedPacketID);
	}
	return BufferValue;
}

void FServerSideClientInfo::ClearCachedDividedPacketData(PLAYER_UNIQUE_TYPE InUniquePlayerId, uint16 AckedDividedPacketID)
{
	if (CachedDividedPacketData.Contains(AckedDividedPacketID))
	{
		delete CachedDividedPacketData[AckedDividedPacketID];
		CachedDividedPacketData.Remove(AckedDividedPacketID);
		// A successful ACK is the normal hot path. Keep the per-packet trace available for
		// targeted reliability debugging without writing one production log line per ACK.
		UE_LOG(LogTsRepThread, VeryVerbose, TEXT("%s: Player[%llu] Acked DividedPacketID[%d], Removed from CachedDividedPacketData."),
			ANSI_TO_TCHAR(__FUNCTION__),
			InUniquePlayerId,
			AckedDividedPacketID);
	}
}

/*
void FServerSideClientInfo::UpdatePlayerLocation(const FVector& InPlayerLocation)
{
	PlayerLocation = InPlayerLocation;
}
*/
/*
void FServerSideClientInfo::ClearObjRelevancy(const uint64 InCurrentFrameCounter)
{
	for (auto It = ObjHasRelevancy.CreateIterator(); It; ++It)
	{
		if (InCurrentFrameCounter - It.Value() > GClearCachedCurrentFrames)
		{
			It.RemoveCurrent();
		}
	}
}*/
/*
void FServerSideClientInfo::ClearObj(const uint32 InObjUniqueId)
{
	ObjHasRelevancy.Remove(InObjUniqueId);
}

bool FServerSideClientInfo::ContainObj(const uint32 InObjUniqueId) const
{
	return ObjHasRelevancy.Contains(InObjUniqueId);
}*/

bool FServerSideClientInfo::OwnsEndpoint(const FTsRepEndpointKey& InEndpoint) const
{
	// A default-constructed key (family 0) can never match a recorded endpoint, so the previous
	// "nonzero id" guard is inherent; requiring a usable key keeps an empty one from matching.
	return InEndpoint.IsValid(/*bAllowLoopback=*/true) && HandshakeStatus.OwnsEndpoint(InEndpoint);
}

void FServerSideClientInfo::Destroy()
{
	// ObjHasRelevancy.Empty();;
}

FString FServerSideClientInfo::ToString() const
{
	FString RetStr;
	RetStr.Append(FString::Printf(TEXT("UniqueId[%d], Accept[%d, %.2fs Ago], Valid[%d], Address[%s], DataSent[%llu], "),
		UniqueId,
		HandshakeStatus.bHandshakeFinish,
		GetHandshakeFinishElaspedTime(),
		IsValid(),
		*HandshakeStatus.ToString(),
		DataSent));
	return RetStr;
}

SIZE_T FServerSideClientInfo::GetMemoryFootprint() const
{
	SIZE_T TotalMemory = 0;

	// 1. Base struct size
	TotalMemory += sizeof(FServerSideClientInfo);

	// 2. Memory from CachedRawData
	// TMap overhead (buckets and internal structures)
	TotalMemory += CachedRawData.GetAllocatedSize();
	// Insertion-order key list used by the eviction path.
	TotalMemory += CachedRawDataOrder.GetAllocatedSize();
	// Individual entries
	for (const auto& Pair : CachedRawData)
	{
		if (Pair.Value)
		{
			// Pointer to FServerSideData
			TotalMemory += sizeof(FServerSideData);
			TotalMemory += Pair.Value->GetPayloadAllocationSize();
		}
	}

	// 3. Memory from CachedDividedPacketData
	// TMap overhead
	TotalMemory += CachedDividedPacketData.GetAllocatedSize();
	// Individual entries
	for (const auto& Pair : CachedDividedPacketData)
	{
		if (Pair.Value)
		{
			// Pointer to FServerSideDividedPacketData
			TotalMemory += sizeof(FServerSideDividedPacketData);
			TotalMemory += Pair.Value->GetPayloadAllocationSize();
		}
	}

	// 4. Memory from HandshakeStatus (FString allocations)
	// FString uses internal heap allocation for strings longer than small string optimization
	TotalMemory += HandshakeStatus.GetMemoryFootprint();

	return TotalMemory;
}

FServerReceivedPlayerTravelData::~FServerReceivedPlayerTravelData()
{
	if (Data)
	{
		DEC_MEMORY_STAT_BY(STAT_TsRepThread_Memory9, FMemory::GetAllocSize(Data))
		FMemory::Free(Data);
		Data = nullptr;
	}
}

void FServerReceivedPlayerTravelData::Init(const uint16 InFromDSPort, const uint16 InMsgId, const void* InData, uint16 InDataSize)
{

	FromDSPort = InFromDSPort;

	MsgId = InMsgId;
	check(Data == nullptr)
	Data = FMemory::Malloc(InDataSize);
	INC_MEMORY_STAT_BY(STAT_TsRepThread_Memory9, FMemory::GetAllocSize(Data))
	DataSize = InDataSize;
	FMemory::Memzero(Data, DataSize);
	FMemory::Memcpy(Data, InData, DataSize);
}

FCommonPendingData::FCommonPendingData(const ECommonPendingDataType InType, const void* InData, const uint16 InDataSize)
{
	Type = InType;
	DataSize = InDataSize;
	// Stamp on the pushing thread so the draining thread can measure queue wait. Gated to non-Shipping
	// so the production build pays no per-push FPlatformTime::Seconds() cost; the field stays zeroed.
#if !UE_BUILD_SHIPPING
	PushTimeSeconds = FPlatformTime::Seconds();
#endif

	if (InDataSize > 0)
	{
		if (IsUsingInlineData())
		{
			// Use inline buffer for small data
			FMemory::Memcpy(InlineData, InData, DataSize);
		}
		else
		{
			// Use dynamically allocated memory for larger data
			LargeData = FMemory::Malloc(InDataSize);
			check(LargeData);
			FMemory::Memcpy(LargeData, InData, DataSize);
		}
	}
}

FCommonPendingData::~FCommonPendingData()
{
	if (!IsUsingInlineData() && LargeData)
	{
		FMemory::Free(LargeData);
		LargeData = nullptr;
	}
	DataSize = 0;
}

FServerConnectionOp::FServerConnectionOp(
	const bool bInAdd,
	const uint64 InPlayerUniqueId,
	const uint64 InPrimarySessionToken)
{
	bAdd = bInAdd;
	PlayerUniqueId = InPlayerUniqueId;
	PrimarySessionToken = InPrimarySessionToken;
}

FServerRawData::FServerRawData(const EServerRawDataType InRawDataType, const uint64 InObjUniqueID,
                               const void* InRawData, const uint32 InDataSize, const FString& InKey, const ETsNetSerializationParamType InType)
	: FServerRawData(InRawData, InDataSize, InKey, InType)
{
	check(InObjUniqueID > 0);
	RawDataType = InRawDataType;
	UniqueID = InObjUniqueID;
	if (InType == NS_FRepMovement && InRawDataType == EServerRawDataType::DataType_ObjSpecify)
	{
		LocationLifetime = FTsRep::Cache().CaptureObjectLocationLifetime(
			static_cast<OBJECT_UNIQUE_TYPE>(InObjUniqueID));
	}
}

FServerRawData::FServerRawData(const void* InRawData, const uint32 InDataSize, const FString& InKey,
	const ETsNetSerializationParamType InType)
	: RawDataType(EServerRawDataType::DataType_Global), UniqueID(0), DataSize(InDataSize), Key(InKey), Type(InType)
{
	check(InRawData || DataSize == 0);
	RawData = InlineData;
	if (DataSize > sizeof(InlineData))
	{
		RawData = FMemory::Malloc(DataSize);
		INC_MEMORY_STAT_BY(STAT_TsRepThread_Memory1, FMemory::GetAllocSize(RawData))
	}
	if (DataSize) FMemory::Memcpy(RawData, InRawData, DataSize);
}

FServerRawData::~FServerRawData()
{
	if (RawData && RawData != InlineData)
	{
		DEC_MEMORY_STAT_BY(STAT_TsRepThread_Memory1, FMemory::GetAllocSize(RawData))
		FMemory::Free(RawData);
	}
	RawData = nullptr;
}

FServerAddNetTypeData::FServerAddNetTypeData(const EServerRawDataType InRawDataType, const uint64 InUniqueID, const uint64 InOuterUniqueID,
											 FString InKey, uint8 InType, const ETsRepReliableType InReliableType, const bool bInUniversal, const ELifetimeCondition InLifetimeCondition, FString InDebugName, const ETsRepVisibleType InVisibleType)
{
	RawDataType = InRawDataType;
	UniqueID = InUniqueID;
	OuterUniqueID = InOuterUniqueID;
	Key = InKey;
	Type = static_cast<ETsNetSerializationParamType>(InType);
	ReliableType = InReliableType;
	bUniversal = bInUniversal;
	LifetimeCondition = InLifetimeCondition;
	VisibleType = InVisibleType;
	DebugName = InDebugName;
}

FServerAddNetTypeData::FServerAddNetTypeData(const EServerRawDataType InRawDataType, const uint64 InPlayerUniqueID, FString InKey, uint8 InType, const ETsRepReliableType InReliableType, const bool bInUniversal, const ELifetimeCondition InLifetimeCondition, FString InDebugName, const ETsRepVisibleType InVisibleType)
{
	RawDataType = InRawDataType;
	UniqueID = InPlayerUniqueID;
	OuterUniqueID = 0;
	Key = InKey;
	Type = static_cast<ETsNetSerializationParamType>(InType);
	ReliableType = InReliableType;
	bUniversal = bInUniversal;
	LifetimeCondition = InLifetimeCondition;
	VisibleType = InVisibleType;
	DebugName = InDebugName;
}

FServerAddNetTypeData::FServerAddNetTypeData(FString InKey, uint8 InType, const ETsRepReliableType InReliableType,
	const bool bInUniversal, const ELifetimeCondition InLifetimeCondition, FString InDebugName, const ETsRepVisibleType InVisibleType)
{
	RawDataType = EServerRawDataType::DataType_Global;
	UniqueID = 0;
	OuterUniqueID = 0;
	Key = InKey;
	Type = static_cast<ETsNetSerializationParamType>(InType);
	ReliableType = InReliableType;
	bUniversal = bInUniversal;
	LifetimeCondition = InLifetimeCondition;
	VisibleType = InVisibleType;
	DebugName = InDebugName;
}

void FServerAddNetTypeData::Write(FTsRepWriter& Writer) const
{
	Writer << RawDataType;
	Writer << UniqueID;
	Writer << Key;
	Writer << Type;
	Writer << ReliableType;
	Writer << bUniversal;
	Writer << VisibleType;
}

void FServerAddNetTypeData::Read(FTsRepReader& Reader)
{
	Reader << RawDataType;
	Reader << UniqueID;
	Reader << Key;
	Reader << Type;
	Reader << ReliableType;
	Reader << bUniversal;
	Reader << VisibleType;
}

FString FServerAddNetTypeData::ToString() const
{
	return FString::Printf(TEXT("Key:%s Type:%s RawType:%s Reliable:%s ID:%llu bUniversal:%s %s"),
		*Key,
		*UEnum::GetValueAsString(Type),
		*UEnum::GetValueAsString(RawDataType),
		*UEnum::GetValueAsString(ReliableType),
		UniqueID,
		bUniversal ? TEXT("true") : TEXT("false"),
		*DebugName);
}

FServerPlayerIdAckedData::FServerPlayerIdAckedData(const uint32 InObjUniqueID, const uint64 InPlayerUniqueId,
                                                   const bool bInAcked)
{
	ObjUniqueID = InObjUniqueID;
	PlayerUniqueId = InPlayerUniqueId;
	bAcked = bInAcked;
}


FServerSideUniversalData::FServerSideUniversalData(const ERouterTransferDataType InTransferType, uint16 InToDSPort, const FNetworkGUID InNetGUID, const void* InData,
											   const SIZE_T InDataSize)
{
	check(InNetGUID.IsValid() || static_cast<uint8>(InTransferType) > RouterTransfer_DeNetGUID)
	TransferType = InTransferType;
	ToDSPort = InToDSPort; // 0 stand for all Ports.
	NetGUID = InNetGUID;
	// Preserve the requested size even on invalid input. In Shipping, the router can then reject
	// a non-empty/null payload instead of mistaking it for a valid zero-byte record.
	DataSize = InDataSize;
    AddedTimeSeconds = FPlatformTime::Seconds();
    if (InTransferType == RouterTransfer_ClientMessage && InData && InDataSize >= TsRepRouterProtocol::RouteBytes + sizeof(uint8))
    {
        // ReadRoute completes synchronously. The queued record takes its own
        // payload copy below, so the temporary reader can borrow the bytes.
        FTsRepReader Reader(InData, InDataSize, false);
        if (!TsRepRouterProtocol::ReadRoute(Reader,ClientPeerId)) ClientPeerId = {};
    }
	if (InDataSize == 0)
	{
		return;
	}
	checkf(InData != nullptr, TEXT("A non-empty universal payload requires source data."))
	if (!InData)
	{
		// Keep Shipping builds safe if an invalid producer bypasses the development check.
		return;
	}

	Data = FMemory::Malloc(InDataSize);
	check(FMemory::GetAllocSize(Data) >= InDataSize)
	INC_MEMORY_STAT_BY(STAT_TsRepThread_Memory10, FMemory::GetAllocSize(Data))
	FMemory::Memcpy(Data, InData, InDataSize);
}

FServerSideUniversalData::~FServerSideUniversalData()
{
	if (Data)
	{
		DEC_MEMORY_STAT_BY(STAT_TsRepThread_Memory10, FMemory::GetAllocSize(Data))
		FMemory::Free(Data);
	}
	Data = nullptr;
	DataSize = 0;
}

FServerCacheUniversalData::FServerCacheUniversalData()
{
	Data = nullptr;
	DataSize = 0;
}

FServerCacheUniversalData::~FServerCacheUniversalData()
{
	if (Data)
	{
		DEC_MEMORY_STAT_BY(STAT_TsRepThread_Memory, FMemory::GetAllocSize(Data))
		FMemory::Free(Data);
	}
	Data = nullptr;
	DataSize = 0;
}

void FServerCacheUniversalData::Init(const void* InData, const SIZE_T InDataSize)
{
	check(Data == nullptr)
	DataSize = InDataSize;
	if (InDataSize == 0)
	{
		return;
	}
	checkf(InData != nullptr, TEXT("A non-empty cached universal payload requires source data."))
	if (!InData)
	{
		return;
	}

	Data = static_cast<uint8*>(FMemory::Malloc(InDataSize));
	INC_MEMORY_STAT_BY(STAT_TsRepThread_Memory, FMemory::GetAllocSize(Data))
	FMemory::Memcpy(Data, InData, InDataSize);
}



FServerSideReplayClientInfo::FServerSideReplayClientInfo(
	const int32 InUniqueId,
	const PLAYER_UNIQUE_TYPE InPlayerUniqueId)
	: FServerSideClientInfo(InUniqueId, InPlayerUniqueId)
{
    static TsRepClientFlowControl::FReplayRecordingRegistry Recordings;
    ReplayRecording = Recordings.Acquire(InUniqueId);
}

FServerSideReplayClientInfo::~FServerSideReplayClientInfo()
{
	// Serialize & Save Replay File.
	SaveToFile();
	// Clear Memory.
	for (auto& Item : ReplayCachedData)
	{
		for (const auto& ListItem : Item.Value)
		{
			if (ListItem)
			{
				delete ListItem;
			}
		}
	}
	ReplayCachedData.Empty();
}

int32 FServerSideReplayClientInfo::SendToRouter(uint8 InPriority, uint8* InData, const SIZE_T InDataSize)
{
    if (!ReplayRecording->IsRecording()) return 0;
	// Keep Active.
	LastActiveTimeSeconds = FPlatformTime::Seconds();
	check(FTsRep::Cache().GFrameCounter > 0)
	if (InDataSize > sizeof(Msg_Heartbeat))
	{
		check(InDataSize > 8)
		// Do not need to Send Heartbeats.
		auto& List = ReplayCachedData.FindOrAdd(FTsRep::Cache().GFrameCounter);
		List.Add(new FServerSideBaseData(InData, InDataSize));
	}
	return InDataSize;
}

FString FServerSideReplayClientInfo::ToString() const
{
	int32 DataCount = 0;
	for (const auto& Item : ReplayCachedData)
	{
		DataCount += Item.Value.Num();
	}
	return FString::Printf(TEXT("ReplayClient: \n  - Recording: %s \n  - Cached Frame Count:%d \n  - Cached Data Count:%d"), ReplayRecording->IsRecording() ? TEXT("active") : TEXT("failed/closed"), ReplayCachedData.Num(), DataCount);
}

void FServerSideReplayClientInfo::SaveToFile()
{
	FTsRepWriter TsRepWriter;
	if (!EnsureMsgf(ReplayCachedData.Num() < TNumericLimits<uint16>::Max(), TEXT("%s"), ANSI_TO_TCHAR(__FUNCTION__))) return ;
	const uint16 FrameCount = ReplayCachedData.Num();
	if (FrameCount == 0) return; // Producer-thread instances have no frames and must not close the shared state.
    if (!ReplayRecording->Finalize())
    {
        UE_LOG(LogTsRepThread, Error, TEXT("[Replay] Recording failed or still has unsent data; incomplete replay file will not be saved."));
        return;
    }
	// 0. How many frames
	TsRepWriter << FrameCount;
	double StartTime = 0.f;
	for (const auto& Item : ReplayCachedData)
	{
		const uint64 CurrentFrame = Item.Key;
		TsRepWriter << CurrentFrame;
		auto& List = Item.Value;

		// 1. Count of the List
		uint16 FramesCount = List.Num();
		TsRepWriter << FramesCount;

		// 2. Time Seconds Delta
		// The latest time seconds of this frame's packets
		float TimeSecondsDelta = 0.f;
		if (List.Num() > 0)
		{
			const double LatestTimeSeconds = List[List.Num() - 1]->TimeSeconds;
			if (StartTime == 0.f)
			{
				StartTime = List[0]->TimeSeconds;
			}
			// TimeSeconds Delta of This Frame.
			TimeSecondsDelta = LatestTimeSeconds - StartTime;
		}
		TsRepWriter << TimeSecondsDelta;

		// 3. One frame of Data.
		for (const auto* FrameData : List)
		{
			// One packet in that frame.
			// 3.1. DataSize
			TsRepWriter << FrameData->DataSize;
			// 3.2. Data
			TsRepWriter.CopyFrom(FrameData->Data, FrameData->DataSize);
		}
	}
	// Save to Local file within the Folder: Saved/Demos.
	const FDateTime Now = FDateTime::Now();
	const FString DateTimeString = Now.ToString(TEXT("%Y%m%d_%H%M%s"));
	const FString Filename = FPaths::ProjectSavedDir() / TEXT("Demos") / FString::Printf(TEXT("%d_%s.tsrepreplay"), FTsRep::Cache().DSPort, *DateTimeString);
	FFileHelper::SaveArrayToFile(TArrayView<const uint8>(TsRepWriter.GetBuffer(), TsRepWriter.GetDataSize()), *Filename);
}

SIZE_T FServerSideReplayClientInfo::GetMemoryFootprint() const
{
	// Start with base class memory
	SIZE_T TotalMemory = FServerSideClientInfo::GetMemoryFootprint();

	// Add memory from ReplayCachedData
	// TMap overhead
	TotalMemory += ReplayCachedData.GetAllocatedSize();

	// Individual entries
	for (const auto& FramePair : ReplayCachedData)
	{
		// TArray overhead for each frame's data list
		TotalMemory += FramePair.Value.GetAllocatedSize();

		// Each FServerSideBaseData in the array
		for (const auto* BaseData : FramePair.Value)
		{
			if (BaseData)
			{
				// Struct itself
				TotalMemory += sizeof(FServerSideBaseData);
				TotalMemory += BaseData->GetPayloadAllocationSize();
			}
		}
	}

	return TotalMemory;
}
