// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "Sockets.h"
#include "SocketSubsystem.h"
#include "Common/UdpSocketBuilder.h"
#include "Interfaces/IPv4/IPv4Address.h"
#include "Interfaces/IPv4/IPv4Endpoint.h"
#include "TsRepRouter.h"
#include "TsRepThread.h"
#include "TsRepTimeBudget.h"
#include "TsRepCandidateOrder.h"
#include "TsRepCandidateWorkGate.h"
#include "TsRepHandshakeAdmission.h"
#include "TsRepPacketCompression.h"
#include "TsRepSendingDataPolicy.h"
#include "TsRepWireCompat.h"
#include "RepUtils.h"
#include "AllRepDiagnosticsCollector.h"
#include <functional>
#include "Engine/PackageMapClient.h"
#include "GameNetConnection.h"
#include "GameNetDriver.h"
#include "GameFramework/Actor.h"
#include "Engine/GameInstance.h"
#include "Engine/World.h"
#include "HAL/ThreadManager.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Stats/Stats.h"
#include "TsRepNetGUID.h"
#include "TsRepProtocal.h"
#include "TsRepReplay.h"
#include "GameFramework/PlayerState.h"
#include "Misc/ScopeExit.h"

// Include template implementations after FTsRep is fully defined
#include "TsRepThread.inl"

// Packet-loss resend priorities; keep them consistent with TsRepThread_Reliability.cpp.
static constexpr int kMissingPacketResendPriority = 10;

extern bool GIsBlockAllRelevancyEnabled;
extern bool GIsDebugSpecificObjectNameEnabled;
extern FString GDebugSpecificObjectName;
// Defined in TsRepThread_Reliability.cpp. Used by the deferred raw-resend
// drain below to re-validate the resend-count limit at execute time.
extern int32 GRawDataMissingCountLimitation;
// Defined in TsRepThread_Reliability.cpp. Used by the deferred drains' age
// calculation (compute "how long has this entry been waiting").
extern float GDividedMissingResendDelay;
extern float GRawMissingResendDelay;
// Defined in TsRepThread_Reliability.cpp. Per-player per-drain fairness caps that prevent one
// player's heavy packet loss from monopolizing the shared send queue / receive thread and
// stalling other players' replication. <=0 disables (legacy unbounded).
extern int32 GRawResendPerDrainCap;
extern int32 GDividedResendPerDrainCap;
extern int32 GMissingReportPreCheckCap;
extern bool GKickOnLargeRawPacketGap;
extern int32 GLargePacketGapThreshold;

namespace
{
#if WITH_DEV_AUTOMATION_TESTS
	uint64 TsRepAcceptanceDatagramHash(const uint8* Data, const int32 Size)
	{
		uint64 Hash = 14695981039346656037ull;
		for (int32 Index = 0; Index < Size; ++Index)
		{
			Hash = (Hash ^ Data[Index]) * 1099511628211ull;
		}
		return Hash;
	}
#endif

	// Native games may use the stock UGameInstance. Cross-server messages
	// are optional and their callbacks can outlive the current net driver.
	ITsRepExecObject* GetReplicationGameInstance()
	{
		check(IsInGameThread());
		const UNetDriver* Driver = Cast<UNetDriver>(FTsRep::Cache().NetDriver);
		UWorld* World = Driver ? Driver->GetWorld() : nullptr;
		return World ? Cast<ITsRepExecObject>(World->GetGameInstance()) : nullptr;
	}

	bool CaptureTargetedRPCSession(
		const PLAYER_UNIQUE_TYPE PlayerUniqueId,
		uint64& OutEndpointGeneration,
		uint64& OutPrimarySessionToken)
	{
		OutEndpointGeneration = 0;
		OutPrimarySessionToken = 0;
		if (!FTsRep::Cache().GetActivePrimarySessionToken(
			PlayerUniqueId, OutPrimarySessionToken))
		{
			return false;
		}

		FTsRepEndpointLifecycleState RouteState;
		if (FTsRep::Cache().GetEndpointLifecycleState(PlayerUniqueId, RouteState) &&
			RouteState.bRouteActive &&
			RouteState.PrimarySessionToken == OutPrimarySessionToken &&
			FTsRep::Cache().IsEndpointRouteActive(
				PlayerUniqueId, RouteState.Generation, OutPrimarySessionToken))
		{
			OutEndpointGeneration = RouteState.Generation;
		}
		return true;
	}

	template <typename EffectType>
	bool ExecuteTargetedRPCForCapturedSession(
		const PLAYER_UNIQUE_TYPE PlayerUniqueId,
		const FTsRPCData& PendingData,
		EffectType&& Effect)
	{
		return FTsRep::Cache().TryExecuteTargetedRPCSession(
			PlayerUniqueId,
			PendingData.EndpointGeneration,
			PendingData.PrimarySessionToken,
			Forward<EffectType>(Effect));
	}

	// A reliable client->server object RPC can arrive after the client has learned the
	// object's GUID but before the server's NetDriver has published that GUID (or before
	// the actor has begun play).  Keep the receipt pending while the game thread catches
	// up.  The old path completed the receipt with false immediately, so the client spent
	// its retry budget and closed an otherwise healthy connection.
	struct FDeferredIncomingObjServerRPC
	{
		PLAYER_UNIQUE_TYPE PlayerUniqueId = 0;
		EClientSendMessageType ClientMsgType = Msg_ObjServerRPC;
		EServerRawDataType RawDataType = EServerRawDataType::DataType_None;
		FNetworkGUID ObjectGuid;
		uint16 MsgId = 0;
		uint16 AckMsgId = 0;
		REL_RPCID_TYPE RPCId = 0;
		uint64 EndpointGeneration = 0;
		uint64 PrimarySessionToken = 0;
		TSharedPtr<FTsRepReliableRpcReceiver, ESPMode::ThreadSafe> Receipts;
		TFunction<void(uint16)> Acknowledge;
		TArray<uint8> Buffer;
		int32 BufferedBytes = 0;
		double FirstQueuedSeconds = 0.0;
		uint32 Attempts = 0;
		bool bFinished = false;

		~FDeferredIncomingObjServerRPC();
	};

	// One frame is enough to let NetGUID/archive publication and BeginPlay callbacks
	// drain without adding another transport timeout.  The wall-clock cap prevents a
	// permanently stale GUID from retaining a receipt forever; after it expires the
	// existing client retry/terminal-failure policy still applies.
	static constexpr int32 DeferredIncomingObjRPCRetryDelayFrames = 1;
	static constexpr double DeferredIncomingObjRPCMaxWaitSeconds = 8.0;
	static constexpr int32 DeferredIncomingObjRPCMaxCount = 256;
	static constexpr int64 DeferredIncomingObjRPCMaxBytes = TsRepReliableRPCBufferMaxBytes;
	static int32 DeferredIncomingObjRPCCount = 0;
	static int64 DeferredIncomingObjRPCBytes = 0;

	void ReleaseDeferredIncomingObjRPCBudget(FDeferredIncomingObjServerRPC& State)
	{
		if (State.BufferedBytes > 0)
		{
			--DeferredIncomingObjRPCCount;
			DeferredIncomingObjRPCBytes -= State.BufferedBytes;
			State.BufferedBytes = 0;
		}
	}

	FDeferredIncomingObjServerRPC::~FDeferredIncomingObjServerRPC()
	{
		ReleaseDeferredIncomingObjRPCBudget(*this);
		if (!bFinished && Receipts)
		{
			// Task-manager cancellation can destroy a deferred state without invoking its
			// callback. Release the pending receipt so the client may retry on the active route.
			Receipts->Complete(RPCId, false);
		}
	}

	bool IsDeferredIncomingObjRPCReady(const FNetworkGUID& ObjectGuid, const uint16 MsgId = MAX_uint16)
	{
		if (!ObjectGuid.IsValid() || !FTsRep::IsValid() || !FTsRep::Cache().NetDriver)
		{
			return false;
		}
		UObject* Object = FTsRep::Cache().NetDriver->GetObject(ObjectGuid.ObjectId);
		if (!Object || !::IsValid(Object))
		{
			return false;
		}
		if (const AActor* Actor = Cast<AActor>(Object))
		{
			if (!Actor->HasActorBegunPlay())
			{
				return false;
			}
		}
		if (MsgId != MAX_uint16)
		{
			UObject* ResolvedObject = Object;
			UFunction* Function = FTsRepRPCArchive::GetFunctionByMsgId(Object, ResolvedObject, MsgId);
			if (!Function || !ResolvedObject || !::IsValid(ResolvedObject))
			{
				return false;
			}
			const bool bValidDirection =
				(Function->HasAnyFunctionFlags(FUNC_NetServer) && IsRunningDedicatedServer()) ||
				(Function->HasAnyFunctionFlags(FUNC_NetClient | FUNC_NetMulticast) && !IsRunningDedicatedServer());
			if (!bValidDirection)
			{
				return false;
			}
		}
		return true;
	}

	void AcknowledgeDeferredIncomingObjRPC(const FDeferredIncomingObjServerRPC& State)
	{
		if (State.Acknowledge)
		{
			// The closure is created in the member-function context where the existing
			// route-bound EnqueueClientSend access is valid.  Keeping it with the state
			// also preserves the outer message id used by the wire ACK.
			State.Acknowledge(State.AckMsgId);
		}
	}

	void FinishDeferredIncomingObjRPC(
		const TSharedRef<FDeferredIncomingObjServerRPC, ESPMode::ThreadSafe>& State,
		const bool bExecuted)
	{
		if (State->bFinished)
		{
			return;
		}
		State->bFinished = true;
		ReleaseDeferredIncomingObjRPCBudget(*State);
		if (State->Receipts)
		{
			State->Receipts->Complete(State->RPCId, bExecuted);
			if (bExecuted)
			{
				AcknowledgeDeferredIncomingObjRPC(*State);
			}
		}
	}

	void ScheduleDeferredIncomingObjRPC(
		const TSharedRef<FDeferredIncomingObjServerRPC, ESPMode::ThreadSafe>& State);

	void TryDeferredIncomingObjRPC(
		const TSharedRef<FDeferredIncomingObjServerRPC, ESPMode::ThreadSafe>& State)
	{
		if (State->bFinished)
		{
			return;
		}
		if (!FTsRep::IsValid())
		{
			FinishDeferredIncomingObjRPC(State, false);
			return;
		}
		if (!FTsRep::Cache().TryBeginRPCDispatch(
			State->PlayerUniqueId, State->EndpointGeneration, State->PrimarySessionToken))
		{
			FinishDeferredIncomingObjRPC(State, false);
			return;
		}

		bool bSuccess = false;
		bool bRetry = false;
		bool bFinishedUnderDispatchPermit = false;
		{
			// Publication quiesces this route under the lifecycle mutex and waits for this
			// permit to drain.  The RPC itself runs without that mutex held.
			ON_SCOPE_EXIT
			{
				if (FTsRep::IsValid())
				{
					FTsRep::Cache().EndRPCDispatch(
						State->PlayerUniqueId,
						State->EndpointGeneration,
						State->PrimarySessionToken);
				}
			};

			if (!IsDeferredIncomingObjRPCReady(State->ObjectGuid, State->MsgId))
			{
				bRetry = true;
			}
			else
			{
				FNetworkGUID ParsedObjectGuid;
				FString IgnoredDebugInfo;
				FTsRepRPCArchive::SerializeToObject(
					State->Buffer.GetData(), State->Buffer.Num(), State->RawDataType,
					ParsedObjectGuid, IgnoredDebugInfo, false, true, &bSuccess);
				// If the object disappeared between the readiness check and decode, retain
				// the receipt for the same bounded wait.  A malformed/unknown function on a
				// live object remains a real execution failure and is not retried forever.
				bRetry = !bSuccess && !IsDeferredIncomingObjRPCReady(State->ObjectGuid, State->MsgId);
			}
			if (!bRetry)
			{
				// Keep receipt completion and ACK enqueue inside the route permit. A route
				// publication cannot supersede this generation between execution and the
				// reliable ACK becoming send-queue owned.
				FinishDeferredIncomingObjRPC(State, bSuccess);
				bFinishedUnderDispatchPermit = true;
			}
		}
		if (bFinishedUnderDispatchPermit)
		{
			return;
		}

		if (bRetry && FPlatformTime::Seconds() - State->FirstQueuedSeconds < DeferredIncomingObjRPCMaxWaitSeconds)
		{
			++State->Attempts;
			ScheduleDeferredIncomingObjRPC(State);
			return;
		}
		if (bRetry)
		{
			UE_LOG(LogTsRepThread, Warning,
				TEXT("[RPC Deferred] Giving up unresolved reliable object RPC Player[%llu] Obj[%llu] MsgId[%u] RPCID[%u] after %u attempts."),
				State->PlayerUniqueId, State->ObjectGuid.ObjectId, State->MsgId, State->RPCId, State->Attempts);
		}
		FinishDeferredIncomingObjRPC(State, bSuccess);
	}

	void ScheduleDeferredIncomingObjRPC(
		const TSharedRef<FDeferredIncomingObjServerRPC, ESPMode::ThreadSafe>& State)
	{
		FTsRep::Task().AddDelayTask(
			[State]()
			{
				TryDeferredIncomingObjRPC(State);
			}
#if !UE_BUILD_SHIPPING
			, FString::Printf(TEXT("DeferredIncomingObjRPC_%llu_%u"), State->ObjectGuid.ObjectId, State->RPCId)
#endif
			, DeferredIncomingObjRPCRetryDelayFrames);
	}
}

float GMaxTsRepTickFixedRate = 0.100f; // 100 ms
FAutoConsoleVariableRef CVarMaxTsRepTickFixedRate(
	TEXT("tsrep.MaxTsRepTickFixedRate"),
	GMaxTsRepTickFixedRate,
	TEXT("Thread will sleep a while for this value.")
	);

float GServerSendHeartBeatTimeDelta = 1.0f;
FAutoConsoleVariableRef CVarServerSendHeartBeatTimeDelta(
	TEXT("tsrep.ServerSendHeartBeatTimeDelta"),
	GServerSendHeartBeatTimeDelta,
	TEXT("Will Send heart between this seconds.")
	);

int32 GRawDataMissingRetryCountLimitation = 5;
FAutoConsoleVariableRef CVarRawDataMissingRetryCountLimitation(
	TEXT("tsrep.RawDataMissingRetryCountLimitation"),
	GRawDataMissingRetryCountLimitation,
	TEXT("Will give up Retry to Send Raw Data to Player Again if Retry Count Exceed this Value.")
	);

int32 GConnectionValidationTimeoutFrames = 100000;
FAutoConsoleVariableRef CVarConnectionValidationTimeoutFrames(
	TEXT("tsrep.ConnectionValidationTimeoutFrames"),
	GConnectionValidationTimeoutFrames,
	TEXT("Hard frame ceiling (backstop only) for connection validation tasks. The task now gives up on a "
	     "wall-clock budget (tsrep.ConnectionValidationTimeoutSeconds); this frame count is a very high final "
	     "safety net so a runaway task cannot poll forever. NOT the primary timeout - do not tune this to change "
	     "how long validation waits, tune the seconds CVar instead.")
);

float GConnectionValidationTimeoutSeconds = 5.0f;
FAutoConsoleVariableRef CVarConnectionValidationTimeoutSeconds(
	TEXT("tsrep.ConnectionValidationTimeoutSeconds"),
	GConnectionValidationTimeoutSeconds,
	TEXT("Wall-clock budget (seconds) a client's secondary-channel port handshake is given to be matched against "
	     "a live NetConnection before the server tears its pending validation down. Frame-rate independent on "
	     "purpose: the previous frame-count budget expired far sooner on a high-FPS Shipping DS than on a low-FPS "
	     "DebugGame DS, so a client whose UDP source port was remapped mid-handshake (NAT) could complete on "
	     "DebugGame but never on Shipping.")
);

int32 GPortValidationMaxOutstanding = TsRepHandshakeAdmission::DefaultMaxOutstanding;
FAutoConsoleVariableRef CVarPortValidationMaxOutstanding(
	TEXT("tsrep.PortValidationMaxOutstanding"),
	GPortValidationMaxOutstanding,
	TEXT("Maximum tracked public Msg_Port admission slots (active plus cooldown) across all source addresses (default and hard maximum 128; minimum 1).")
);

int32 GPortValidationMaxOutstandingPerSource = TsRepHandshakeAdmission::DefaultMaxOutstandingPerSource;
FAutoConsoleVariableRef CVarPortValidationMaxOutstandingPerSource(
	TEXT("tsrep.PortValidationMaxOutstandingPerSource"),
	GPortValidationMaxOutstandingPerSource,
	TEXT("Maximum tracked public Msg_Port admission slots (active plus cooldown) from one source IPv4 address (default 64; minimum 1).")
);

float GPortValidationStaleAttemptSeconds = static_cast<float>(TsRepHandshakeAdmission::DefaultStaleAttemptSeconds);
FAutoConsoleVariableRef CVarPortValidationStaleAttemptSeconds(
	TEXT("tsrep.PortValidationStaleAttemptSeconds"),
	GPortValidationStaleAttemptSeconds,
	TEXT("Failsafe expiry for a Msg_Port admission lease (default 30 seconds; clamped above the connection-validation timeout).")
);

float GPortValidationRetryCooldownSeconds = 1.0f;
FAutoConsoleVariableRef CVarPortValidationRetryCooldownSeconds(
	TEXT("tsrep.PortValidationRetryCooldownSeconds"),
	GPortValidationRetryCooldownSeconds,
	TEXT("Seconds a completed Msg_Port attempt retains its bounded dedup slot before the same claimed client may retry (default 1).")
);

int32 GPendingHandshakeMaxPerPlayer = 256;
FAutoConsoleVariableRef CVarPendingHandshakeMaxPerPlayer(
	TEXT("tsrep.PendingHandshakeMaxPerPlayer"),
	GPendingHandshakeMaxPerPlayer,
	TEXT("Hard cap on the number of deferred sends buffered per player in PendingToSendWhileHandshake while the")
	TEXT(" player's handshake is incomplete. Without this, a player stuck in !IsValid (half-open connection,")
	TEXT(" NAT-remapped source port that never re-completes, ghost that lingers without explicit disconnect, or")
	TEXT(" IsExceedTryCount flipping IsValid permanently false) accumulates every outgoing packet forever,")
	TEXT(" and each push does an O(n) memcmp dedup scan -- O(n^2) cumulative, stalling Main's send loop. The")
	TEXT(" endpoint is retired on overflow to avoid continuing with missing essential state. Default 256.")
	TEXT(" <=0 still enforces SendQueuePeerItems, SendQueuePeerBytes and SendQueueMaxAgeSeconds.")
);

int32 GTier1MaxUniqueId = 50;
FAutoConsoleVariableRef CVarTier1MaxUniqueId(
	TEXT("tsrep.Tier1MaxUniqueId"),
	GTier1MaxUniqueId,
	TEXT("Maximum unique ID for Tier1 thread assignment (default: 66)")
);

int32 GTier2MaxUniqueId = 100;
FAutoConsoleVariableRef CVarTier2MaxUniqueId(
	TEXT("tsrep.Tier2MaxUniqueId"),
	GTier2MaxUniqueId,
	TEXT("Maximum unique ID for Tier2 thread assignment (default: 132)")
);

int32 GTier3MaxUniqueId = 150;
FAutoConsoleVariableRef CVarTier3MaxUniqueId(
	TEXT("tsrep.Tier3MaxUniqueId"),
	GTier3MaxUniqueId,
	TEXT("Maximum unique ID for Tier3 thread assignment (default: 200)")
);

float GMaxObjDistanceThreshold = 2000000.0f;
FAutoConsoleVariableRef CVarMaxObjDistanceThreshold(
	TEXT("tsrep.MaxObjDistanceThreshold"),
	GMaxObjDistanceThreshold,
	TEXT("Maximum distance threshold for object relevancy checking.")
);

int32 GIrregularDistanceResendThreshold = 3;
FAutoConsoleVariableRef CVarIrregularDistanceResendThreshold(
	TEXT("tsrep.IrregularDistanceResendThreshold"),
	GIrregularDistanceResendThreshold,
	TEXT("Number of consecutive distance-threshold violations for a (ObjId, PlayerId) pair before forcing a relevancy resend.")
);

int32 GPlayerObjRelevancyBatchSize = 5;
FAutoConsoleVariableRef CVarPlayerObjRelevancyBatchSize(
	TEXT("tsrep.PlayerObjRelevancyBatchSize"),
	GPlayerObjRelevancyBatchSize,
	TEXT("Batch size for saving player object relevancy data before sending to threads.")
);

int32 GPlayerObjRelevancyBatchSizeMax = 50;
FAutoConsoleVariableRef CVarPlayerObjRelevancyBatchSizeMax(
	TEXT("tsrep.PlayerObjRelevancyBatchSizeMax"),
	GPlayerObjRelevancyBatchSizeMax,
	TEXT("Maximum Batch size for saving player object relevancy data before sending to threads.")
);

// Divide active-object count by this value to get the dynamic BatchSize increase. Default
// 50 means one extra BatchSize slot per 50 active objects.
int32 GObjBatchScaleDivisor = 50;
// Maximum batch-cache wait in seconds; flush forcibly when it expires.
float GObjBatchMaxFlushInterval = 0.1f;
FAutoConsoleVariableRef CVarObjBatchMaxFlushInterval(
	TEXT("tsrep.ObjBatchMaxFlushInterval"),
	GObjBatchMaxFlushInterval,
	TEXT("Max time in seconds a batch can wait before being force-flushed to threads, regardless of batch size.")
);
FAutoConsoleVariableRef CVarObjBatchScaleDivisor(
	TEXT("tsrep.ObjBatchScaleDivisor"),
	GObjBatchScaleDivisor,
	TEXT("Divisor for computing dynamic batch size from active object count. EffectiveBatchSize = Max(PlayerObjRelevancyBatchSize, NumActiveObjs / ObjBatchScaleDivisor).")
);

int32 GMinClientThresholdForRelevancy = 100;
FAutoConsoleVariableRef CVarMinClientThresholdForRelevancy(
	TEXT("tsrep.MinClientThresholdForRelevancy"),
	GMinClientThresholdForRelevancy,
	TEXT("Minimum client threshold used in relevancy batch processing calculations.")
);

float GResendObjectPropertiesThreshold = 0.500f;
FAutoConsoleVariableRef CVarResendObjectPropertiesThreshold(
	TEXT("tsrep.ResendObjectPropertiesThreshold"),
	GResendObjectPropertiesThreshold,
	TEXT("Minimum time interval in seconds between resending object properties to prevent too frequent requests.")
);

float GWatermarkErrorThrottleInterval = 5.0f;
FAutoConsoleVariableRef CVarWatermarkErrorThrottleInterval(
	TEXT("tsrep.WatermarkErrorThrottleInterval"),
	GWatermarkErrorThrottleInterval,
	TEXT("Minimum time interval in seconds between sending watermark mismatch errors to the same player to prevent spam.")
);

// Throttle for the "Found no Client socket" Error in ServerTickSendingData. Producers on other
// rep threads (whose per-thread FServerBroadcastClientsData may still hold a freshly-disconnected
// player due to async Add/Remove command reordering under load) keep pushing into Main's
// PendingToSentDataList; without a throttle this floods the log (observed 345k lines / 40 min for
// one player). 0 disables throttling (log every occurrence).
float GNoClientSocketErrorThrottleInterval = 5.0f;
FAutoConsoleVariableRef CVarNoClientSocketErrorThrottleInterval(
	TEXT("tsrep.NoClientSocketErrorThrottleInterval"),
	GNoClientSocketErrorThrottleInterval,
	TEXT("Min seconds between 'Found no Client socket' Error logs for the same player. "
		 "The expected post-disconnect case (player in RecentlyDisconnectClientConnections) logs at Verbose; "
		 "this throttles the genuinely-unexpected case. 0 disables throttling.")
);

int32 GObjectPropertyResendDelayFrames = 10;
FAutoConsoleVariableRef CVarObjectPropertyResendDelayFrames(
	TEXT("tsrep.ObjectPropertyResendDelayFrames"),
	GObjectPropertyResendDelayFrames,
	TEXT("Delay in frames before retrying object property resend operations.")
);

// Authoritative-liveness GC for ServerBroadcastClients (Main thread, DS). The age-based dead-key GC
// (IsClientAlive / LastActiveTimeSeconds) does not reap an entry whose primary UNetConnection has
// closed but whose secondary rep channel keeps re-handshaking -- the heartbeat stays fresh, so the
// orphan lingers on every per-thread singleton (observed as census orphan=N). This GC reaps any
// entry absent from the authoritative live set (NetConnectionsLocalPlayerIds) once it has been
// orphaned longer than this grace window. The grace protects two legitimate transients: (1) the
// handshake window before InitRemoteConnection populates the live set, and (2) a relogin/map-travel
// with the same IP:port id, which briefly removes then re-adds the live entry. 0 disables the GC.
float GOrphanBroadcastClientGraceSeconds = 20.0f;
FAutoConsoleVariableRef CVarOrphanBroadcastClientGraceSeconds(
	TEXT("tsrep.OrphanBroadcastClientGraceSeconds"),
	GOrphanBroadcastClientGraceSeconds,
	TEXT("Seconds a ServerBroadcastClients entry may have no matching live UNetConnection before the "
		 "authoritative-liveness GC reaps it. Guards the handshake window and same-id relogin. "
		 "0 disables the GC (fall back to age-based dead-key GC only). Default 20.")
);

// Connection-lifecycle commands routed to the priority lane (PendingControlPendingDataList) at push
// time and drained fully every tick before the data lane. A delay/reorder of any of these relative
// to high-volume data commands is what produces divergent/orphan ServerBroadcastClients entries --
// measured: under the type-50 UpdateLastActiveTime flood these waited up to 112s in the data lane.
// Unconditional (used by PushCommonPendingData routing in Shipping). Keep in sync with the
// ProcessControlLifecycleCommand handler set. Also used by the QueueBackpressure metric drain block.
static bool IsQueueControlLifecycleCommand(const ECommonPendingDataType T)
{
	switch (T)
	{
	case C_ServerCreateClientSocket:
	case C_ServerBroadcastClientsAdd:
	case C_ServerBroadcastClientsRemove:
	case C_ServerBroadcastClientsAcceptConnection:
	case C_ServerBroadcastClientsUndoHandshake:
	case C_ServerBroadcastClientsDisconnectNow:
	case C_RemoveByPlayerUniqueIdToALL:
	case C_GameThreadDisconnectClient:
		return true;
	default:
		return false;
	}
}

#if !UE_BUILD_SHIPPING
// Master gate for the periodic ServerBroadcastClients zombie-connection census (see
// FServerBroadcastClientsCensus / ServerScanZombieConnections). Detection only -- never mutates the
// per-thread singletons -- so it is safe to leave enabled; it surfaces divergent / orphan / soft-dead
// entries as throttled Error logs and via tsrep.PrintZombieConnections. Compiled out of Shipping.
int32 GZombieConnectionScanEnabled = 1;
FAutoConsoleVariableRef CVarZombieConnectionScanEnabled(
	TEXT("tsrep.ZombieConnectionScan.Enable"),
	GZombieConnectionScanEnabled,
	TEXT("Enable the periodic ServerBroadcastClients zombie-connection census on the DS (non-Shipping). "
		 "1=on (default), 0=off. Detection only; does not heal.")
);

// Cadence (seconds) of the periodic census. The scatter runs on Main in ServerTickClientSockets and
// the reconcile is deferred kDebugCheckDelayFrames later so every thread has drained its report.
float GZombieConnectionScanIntervalSeconds = 30.0f;
FAutoConsoleVariableRef CVarZombieConnectionScanIntervalSeconds(
	TEXT("tsrep.ZombieConnectionScanIntervalSeconds"),
	GZombieConnectionScanIntervalSeconds,
	TEXT("Seconds between automatic ServerBroadcastClients zombie censuses. Lower = faster detection, "
		 "more cross-thread command traffic. Default 30.")
);

// Set by the tsrep.PrintZombieConnections console command (game thread) and consumed by Main's
// ServerScanZombieConnections: forces an immediate census that bypasses the interval throttle and
// dumps the full per-thread presence matrix regardless of whether any zombie was found.
TAtomic<bool> GForceZombieConnectionCensus{ false };
static FAutoConsoleCommand CmdPrintZombieConnections(
	TEXT("tsrep.PrintZombieConnections"),
	TEXT("DS only: force an immediate ServerBroadcastClients zombie census across all rep threads and "
		 "log the full per-thread presence matrix (divergent / orphan / soft-dead). Detection only."),
	FConsoleCommandDelegate::CreateLambda([]()
	{
		if (!IsRunningDedicatedServer())
		{
			UE_LOG(LogTsRepThread, Log, TEXT("tsrep.PrintZombieConnections is a dedicated-server-only command."));
			return;
		}
		GForceZombieConnectionCensus = true;
	})
);

// Queue-backpressure metric: when the per-tick command-queue drain hits GMaxPendingDataPerTick (the
// "pushing data number is overdue" condition), emit a richer snapshot so the bandwidth burst can be
// correlated with halted zombie-cleanup ops. Logs the drain histogram (which command type is filling
// the budget) and the queue-wait of connection-lifecycle control commands (the Remove/Add/Disconnect
// ops that the orphan GC / CleanUp bridge enqueue). See FCommonPendingData::PushTimeSeconds.
int32 GQueueBackpressureLogEnabled = 1;
FAutoConsoleVariableRef CVarQueueBackpressureLogEnabled(
	TEXT("tsrep.QueueBackpressureLog.Enable"),
	GQueueBackpressureLogEnabled,
	TEXT("1 (default): when ServerTickCommonPendingData hits GMaxPendingDataPerTick, log the drain "
		 "histogram + connection-lifecycle command queue-wait to confirm whether a bandwidth burst "
		 "halts zombie cleanup. 0 = only the legacy single-line Warning. Non-Shipping.")
);
float GQueueBackpressureLogThrottleSeconds = 1.0f;
FAutoConsoleVariableRef CVarQueueBackpressureLogThrottleSeconds(
	TEXT("tsrep.QueueBackpressureLog.ThrottleSeconds"),
	GQueueBackpressureLogThrottleSeconds,
	TEXT("Min seconds between per-thread QueueBackpressure limit-hit logs (the storm can hit the limit "
		 "every tick). 0 = log every hit. The periodic census summary is unaffected. Default 1.0.")
);
#endif // !UE_BUILD_SHIPPING

// Name for the diagnostic log. Covers the high-volume and control types; falls back to "(other)" for
// the rest (ECommonPendingDataType is not a UENUM, so no reflection-backed name exists).
// Kept OUT of the !UE_BUILD_SHIPPING guard above: the legacy single-line QueueBackpressure Warning
// (logged at the GMaxPendingDataPerTick limit in ServerTickCommonPendingData) is emitted in all
// builds, so the name helper must be available in Shipping too.
static const TCHAR* LexQueueCommandName(const ECommonPendingDataType T)
{
	switch (T)
	{
	case C_ServerBroadcastClientsUpdateLastActiveTimeSeconds: return TEXT("UpdateLastActiveTime");
	case C_ServerBroadcastClientsAdd:                        return TEXT("ClientsAdd");
	case C_ServerBroadcastClientsRemove:                     return TEXT("ClientsRemove");
	case C_ServerBroadcastClientsAcceptConnection:           return TEXT("AcceptConnection");
	case C_ServerBroadcastClientsUndoHandshake:              return TEXT("UndoHandshake");
	case C_ServerBroadcastClientsDisconnectNow:              return TEXT("DisconnectNow");
	case C_RemoveByPlayerUniqueIdToALL:                      return TEXT("RemoveByPlayerUniqueIdToALL");
	case C_GameThreadDisconnectClient:                       return TEXT("GameThreadDisconnectClient");
	case C_AddTsRepNetGUIDPairData:                          return TEXT("AddTsRepNetGUIDPairData");
	case C_RemoveTsRepNetGUIDPairData:                       return TEXT("RemoveTsRepNetGUIDPairData");
	case C_ClearClientNetGUIDForPlayer:                      return TEXT("ClearClientNetGUIDForPlayer");
	case C_SavePlayerObjRelevancy:                           return TEXT("SavePlayerObjRelevancy");
	case C_RemovePlayerAllObjsRelevancy:                     return TEXT("RemovePlayerAllObjsRelevancy");
	case C_RemoveTsRepArchive:                               return TEXT("RemoveTsRepArchive");
	case C_RemoveObjTsRepArchiveByOwner:                     return TEXT("RemoveObjTsRepArchiveByOwner");
	case C_ServerCreateClientSocket:                         return TEXT("CreateClientSocket");
	case C_ServerBroadcastClientsClearObj:                   return TEXT("ClearObj");
	case C_SaveConnectionToObjUniqueId:                      return TEXT("SaveConnectionToObjUniqueId");
	case C_NetTypeCachedDataWriterWrite:                     return TEXT("NetTypeCachedDataWriterWrite");
	default:                                                 return TEXT("(other)");
	}
}

float GObjectResendCacheTimeThreshold = 10.0f;
FAutoConsoleVariableRef CVarObjectResendCacheTimeThreshold(
	TEXT("tsrep.ObjectResendCacheTimeThreshold"),
	GObjectResendCacheTimeThreshold,
	TEXT("Time threshold in seconds for caching object resend requests to prevent too frequent resending to the same player-object combination.")
);

extern int32 GSavePlayerObjRelevancyDelayFrames;

bool GIsArchiveHashVerificationEnabled = false;
FAutoConsoleVariableRef CVarIsArchiveHashVerificationEnabled(
	TEXT("tsrep.IsArchiveHashVerificationEnabled"),
	GIsArchiveHashVerificationEnabled,
	TEXT("If enabled, will send Archive Hash of each Objects & private & global TsRepArchives, and will Verify Archive Hash on the Client.")
);

bool GIsWaterMarkEnabled = true;
FAutoConsoleVariableRef CVarIsWaterMarkEnabled(
	TEXT("tsrep.IsWaterMarkEnabled"),
	GIsWaterMarkEnabled,
	TEXT("If enabled, validate the fixed client watermark byte on the Server.")
);

bool GIsKeepPlayerTsRepArchiveWhenDisconnectedEnabled = true;
FAutoConsoleVariableRef CVarIsKeepPlayerTsRepArchiveWhenDisconnectedEnabled(
	TEXT("tsrep.IsKeepPlayerTsRepArchiveWhenDisconnectedEnabled"),
	GIsKeepPlayerTsRepArchiveWhenDisconnectedEnabled,
	TEXT("See the variable's name.")
);

bool GIsTsDebugTsRepArchiveEnabled = false;
FAutoConsoleVariableRef CVarIsTsDebugTsRepArchiveEnabled(
	TEXT("tsrep.IsTsDebugTsRepArchiveEnabled"),
	GIsTsDebugTsRepArchiveEnabled,
	TEXT("If enabled, will add more debug log in details While Ticking TsRepThread.")
	);

bool GIsObjSpecifyBufferDebugEnabled = false;
FAutoConsoleVariableRef CVarIsObjSpecifyBufferDebugEnabled(
	TEXT("tsrep.IsObjSpecifyBufferDebugEnabled"),
	GIsObjSpecifyBufferDebugEnabled,
	TEXT("If enabled, populate the fixed obj-specific debug-info field.")
	);

// When enabled, the server logs every obj-specific property payload it queues for a client, with the
// NetGUID, owner, outer, relevancy and object name from FObjGUIDCacheData. Pair with the engine-side
// net.ServerSpawnExportTraceEnabled (spawn export) and the client [ObjSpecificData][ResolveTimeline]:
// if the server logs a send here for a NetGUID but never exported its spawn, that is the smoking gun
// for "client received property data for an object it was never told to spawn". 0=off, 1=on.
int32 GObjSpecificDataSendTraceEnabled = 0;
FAutoConsoleVariableRef CVarObjSpecificDataSendTraceEnabled(
	TEXT("tsrep.ObjSpecificDataSendTraceEnabled"),
	GObjSpecificDataSendTraceEnabled,
	TEXT("If non-zero, the server logs each obj-specific property payload it sends (NetGUID, owner, relevancy, name) to correlate against spawn export. 0=off, 1=on.")
);

// Optional NetGUID filter for the send trace: when > 0, only payloads for this exact NetGUID are
// logged, to avoid log flooding while chasing a single object. 0 = log all NetGUIDs.
int32 GObjSpecificDataSendTraceNetGUIDFilter = 0;
FAutoConsoleVariableRef CVarObjSpecificDataSendTraceNetGUIDFilter(
	TEXT("tsrep.ObjSpecificDataSendTraceNetGUIDFilter"),
	GObjSpecificDataSendTraceNetGUIDFilter,
	TEXT("If > 0, the obj-specific send trace only logs payloads for this NetGUID ObjectId. 0 = all.")
);

bool GIsAlwaysResendObjPropertiesWhenAddRelevancyDebugEnabled = false;
FAutoConsoleVariableRef CVarIsAlwaysResendObjPropertiesWhenAddRelevancyDebugEnabled(
	TEXT("tsrep.IsAlwaysResendObjPropertiesWhenAddRelevancyDebugEnabled"),
	GIsAlwaysResendObjPropertiesWhenAddRelevancyDebugEnabled,
	TEXT("If enabled, will resend object properties weather it's newly added.")
	);

int32 GEnableObjDataWriterOptimization = 1;
FAutoConsoleVariableRef CVarEnableObjDataWriterOptimization(
	TEXT("tsrep.EnableObjDataWriterOptimization"),
	GEnableObjDataWriterOptimization,
	TEXT("Enables caching of object-specific, player-specific, and global replication payloads to avoid re-sending identical data. Set to 0 to disable the optimization.")
);

bool GIsPacketMergingEnabled = true;
FAutoConsoleVariableRef CVarIsPacketMergingEnabled(
	TEXT("tsrep.IsPacketMergingEnabled"),
	GIsPacketMergingEnabled,
	TEXT("If enabled, will merge bunches into a Packet.")
	);

bool GIsDestroyPawnControllerEnabled = true;
FAutoConsoleVariableRef CVarIsDestroyPawnControllerEnabled(
	TEXT("tsrep.IsDestroyPawnControllerEnabled"),
	GIsDestroyPawnControllerEnabled,
	TEXT("If enabled, will also destroy the Controller and PlayerState when destroying a Pawn actor.")
	);

bool GIsSecurityCheckEnabled = false;
FAutoConsoleVariableRef CVarIsSecurityCheckEnabled(
	TEXT("tsrep.IsSecurityCheckEnabled"),
	GIsSecurityCheckEnabled,
	TEXT("If enabled, will check if this Client Connection Exists before pending buffer datas.")
);

bool GIsPendingResendWhenRequestNewlyAddedFailedEnabled = false;
FAutoConsoleVariableRef CVarIsPendingResendWhenRequestNewlyAddedFailedEnabled(
	TEXT("tsrep.IsPendingResendWhenRequestNewlyAddedFailedEnabled"),
	GIsPendingResendWhenRequestNewlyAddedFailedEnabled,
	TEXT("If enabled, will resend object properties when request newly added failed.")
);

bool GIsSendHeartbeatToIllegalClientEnabled = false;
FAutoConsoleVariableRef CVarIsSendHeartbeatToIllegalClientEnabled(
	TEXT("tsrep.IsSendHeartbeatToIllegalClientEnabled"),
	GIsSendHeartbeatToIllegalClientEnabled,
	TEXT("If enabled, will send illegal packet to Client that not Match with ServerPort(Geberate by NetConnection)."
	  "Also Enable this will Also optimize CPU performance a little bit because of the RWLock that use to Check illegal ServerPort.")
	);

float GTimeSecondsConsumePerConnection = 0.010f; // 10 ms
FAutoConsoleVariableRef CVarTimeSecondsConsumePerConnection(
	TEXT("tsrep.TimeSecondsConsumePerConnection"),
	GTimeSecondsConsumePerConnection,
	TEXT("Limitation of CPU Time Seconds per one Connection.")
	);

float GTimeSecondsConsumeOverall = 0.025f; // 25 ms
FAutoConsoleVariableRef CVarTimeSecondsConsumeOverall(
	TEXT("tsrep.TimeSecondsConsumeOverall"),
	GTimeSecondsConsumeOverall,
	TEXT("Limitation of CPU Time Seconds to all Connections.")
	);

float GTimeSecondsMinimumTimeBudget = 0.002f; // 2 ms (mode 0 only)
FAutoConsoleVariableRef CVarTimeSecondsMinimumTimeBudget(
	TEXT("tsrep.TimeSecondsMinimumTimeBudget"),
	GTimeSecondsMinimumTimeBudget,
	TEXT("Minimum per-connection slice in fixed-slice mode. Shared-pool mode ignores this floor so it cannot exceed the remaining pool.")
	);

// 0 = per-connection fixed slice (legacy): each player gets clamp(Overall/N, Min, PerConnection).
// 1 = fair shared pool: each player receives RemainingPool / RemainingPlayers, capped per connection.
//     Early finishers donate unused time to later players and no assignment exceeds the actual remainder.
int32 GTimeBudgetMode = 1;
FAutoConsoleVariableRef CVarTimeBudgetMode(
	TEXT("tsrep.TimeBudgetMode"),
	GTimeBudgetMode,
	TEXT("0 = fixed per-connection slice  |  1 = fair shared overall pool with carry-over.")
	);

// When enabled, ServerTickTsRepArchive() measures each player's actual wall-clock cost for the
// main replication block (variable + player-specific RPC pass) every tick and rolls the per-tick
// max / average / budget-hit-count into FTsRepNetProfileInfo for the live-ops dashboard.
//
// Purpose: data-drive tsrep.TimeSecondsConsumePerConnection / ...Overall instead of guessing.
// Under a normal (capped) budget the measured cost is bounded by the budget, so a high
// PerConnRepBudgetHitCount tells you the cap is throttling players. To capture the *true* uncapped
// per-connection cost, raise the budget CVars high on a CANARY / soak DS (never on a loaded prod
// server -- an unbounded budget can push a single tick past the rep-thread tick period, collapsing
// the tick rate and distorting the measurement) and read PerConnRepCostMaxMs / ...AvgMs here.
int32 GTimeBudgetProfileEnable = 0;
FAutoConsoleVariableRef CVarTimeBudgetProfileEnable(
	TEXT("tsrep.TimeBudgetProfile.Enable"),
	GTimeBudgetProfileEnable,
	TEXT("If enabled, measure per-connection replication CPU cost each tick into the profile stats "
	     "(PerConnRepCostMaxMs / PerConnRepCostAvgMs / PerConnRepBudgetHitCount / PerConnRepSampledPlayers).")
	);

// Per-connection cost samples above this (ms) are treated as transient outliers -- a one-tick thread
// stall (descheduling / GC / lock wait) or a mass-join initial-replication burst -- NOT steady-state
// cost. They are excluded from the avg/max/peak/total that feed the budget suggestion (otherwise a
// single spike poisons the cumulative high-water-mark forever) and counted separately as spikes.
// Set to 0 to disable filtering. Default 10ms: at 30-60Hz a single connection legitimately costs well
// under this, so a value in the tens of ms is pathological for steady state.
float GTimeBudgetProfileOutlierMs = 10.0f;
FAutoConsoleVariableRef CVarTimeBudgetProfileOutlierMs(
	TEXT("tsrep.TimeBudgetProfile.OutlierMs"),
	GTimeBudgetProfileOutlierMs,
	TEXT("Per-connection cost samples above this many ms are excluded from the cost stats as transient "
	     "stalls/join-bursts and counted as spikes instead. 0 disables filtering.")
	);

// Measures the CPU cost of the reliability (NAK/resend) path on the rep thread that owns it.
//
// Why this exists: the whole reliability machinery -- missing-report handling, the pre-check fetch loop,
// and the deferred raw/divided resend drains -- runs on the Main rep thread (ERepFun_Connections is a
// CHILD of ERepFun_Main in the trigger hierarchy, and no separate Connections thread is ever created).
// That path had no timing instrumentation at all, and the existing PerConnCostProfile only samples
// ERepFun_Variables / ERepFun_RPCs, so there was no way to size reliability's actual cost or to tell
// whether moving it to a dedicated thread would pay for itself. Under packet loss the volume is
// undeniably large (observed AggResend 34-43%, tens of thousands of resends per window), but volume is
// not cost -- this CVar turns it into milliseconds.
//
// Deliberately independent of tsrep.TimeBudgetProfile.Enable so it can be switched on by itself during a
// live load test. Overhead is a pair of FPlatformTime::Seconds() calls per instrumented site; the
// per-packet inner loops are timed as whole loops, not per iteration, so the probe cost stays bounded
// even under heavy loss. Measurement only -- it never changes resend behavior.
int32 GReliabilityCostProfileEnable = 0;
FAutoConsoleVariableRef CVarReliabilityCostProfileEnable(
	TEXT("tsrep.ReliabilityCostProfile.Enable"),
	GReliabilityCostProfileEnable,
	TEXT("If enabled, measure the reliability/resend path's CPU cost on its owning rep thread and emit a ")
	TEXT("~1Hz [ReliabilityCostProfile] summary (per-site ms, per-op us, per-tick peak, and the share of ")
	TEXT("the thread's total tick time). Use this to decide whether reliability warrants its own thread.")
	);

// Interval (seconds) between [ReliabilityCostProfile] summary log lines. Matches the PerConnCostProfile
// ~1Hz default; raise it on a long soak to cut log volume.
float GReliabilityCostProfileLogIntervalSeconds = 1.0f;
FAutoConsoleVariableRef CVarReliabilityCostProfileLogInterval(
	TEXT("tsrep.ReliabilityCostProfile.LogIntervalSeconds"),
	GReliabilityCostProfileLogIntervalSeconds,
	TEXT("Interval (seconds) between [ReliabilityCostProfile] summary lines. <=0 disables the log line ")
	TEXT("while still accumulating the stats.")
	);

int32 GMaxPendingDataPerTick = 1000;
FAutoConsoleVariableRef CVarMaxPendingDataPerTick(
	TEXT("tsrep.MaxPendingDataPerTick"),
	GMaxPendingDataPerTick,
	TEXT("Maximum number of pending data items to process per tick. Set to 0 for unlimited.")
);

// Conversion factor from seconds to milliseconds
static constexpr int32 kMillisecondsPerSecond = 1000;

// Batch size for time-overdue iteration checks to reduce overhead
static constexpr int32 kTimeOverdueBatchSize = 15;

// Per-OBJECT cycle scopes in ServerTickObjPlayerTsRepArchive (3.3 / 3.4 / 3.5 / 3.5.1). These fire
// once per (player, object) pair -- ~20k times per tick per tier thread at 44 players -- so three
// nested FScopeCycleCounters per pair show up as a meaningful share of the very loop they are
// measuring. They cost nothing in Shipping (SCOPE_CYCLE_COUNTER compiles out), but they distort every
// Development/Test capture of this loop. Off by default so a plain `stat TsRepThread` measures the
// loop; switch on when you specifically need the per-object breakdown.
int32 GObjPlayerPerObjectStatEnable = 0;
FAutoConsoleVariableRef CVarObjPlayerPerObjectStatEnable(
	TEXT("tsrep.ObjPlayerPerObjectStat.Enable"),
	GObjPlayerPerObjectStatEnable,
	TEXT("If enabled, emit the per-object cycle scopes (ServerTickArchive3.3/3.4/3.5/3.5.1) inside the "
	     "ObjPlayer property tick. They fire once per (player, object) pair, so leaving them on inflates "
	     "the measured cost of the loop itself. No effect in Shipping (stats are compiled out).")
);

// Candidate-funnel instrumentation for ServerTickObjPlayerTsRepArchive. Counts how many
// (player, object) pairs the tick considered vs. how many were actually relevant, so the ratio of
// wasted relevancy work is measurable rather than inferred from a profiler capture.
int32 GObjPlayerCandidateProfileEnable = 0;
FAutoConsoleVariableRef CVarObjPlayerCandidateProfileEnable(
	TEXT("tsrep.ObjPlayerCandidateProfile.Enable"),
	GObjPlayerCandidateProfileEnable,
	TEXT("If enabled, emit a throttled [CandidateProfile] line per ObjPlayer tier thread with the "
	     "per-tick candidate/relevant counts and how many players were treated as spectators for "
	     "lack of a cached location.")
);

float GObjPlayerCandidateProfileLogIntervalSeconds = 1.0f;
FAutoConsoleVariableRef CVarObjPlayerCandidateProfileLogInterval(
	TEXT("tsrep.ObjPlayerCandidateProfile.LogIntervalSeconds"),
	GObjPlayerCandidateProfileLogIntervalSeconds,
	TEXT("Interval (seconds) between [CandidateProfile] lines.")
);

// Low-overhead Archive3 phase diagnostics. Unlike the legacy 3.3/3.4/3.5 scopes, this records
// five totals per worker tick rather than emitting several stat messages for every player/object
// pair. Mode 1 is intended only for a focused Unreal Stats capture; mode 0 has no timestamp reads.
int32 GArchive3ProfileMode = 0;
static TAutoConsoleVariable<int32> CVarArchive3RelevancyReasonsMode(
	TEXT("tsrep.Archive3RelevancyReasons.Mode"), 0,
	TEXT("0=off, 1=exclusive authoritative relevancy outcomes during Archive3Profile and UE Stats capture."));
static TAutoConsoleVariable<int32> CVarArchive3EarlyRelevancyCullMode(
	TEXT("tsrep.Archive3EarlyRelevancyCull.Mode"), 0,
	TEXT("0=off, 1=bounded root-policy shadow during Archive3Profile and UE Stats capture. ")
	TEXT("2=enforcement RESERVED/unavailable; unsupported values fail off. No candidates are removed."));
FAutoConsoleVariableRef CVarArchive3ProfileMode(
	TEXT("tsrep.Archive3Profile.Mode"),
	GArchive3ProfileMode,
	TEXT("Archive3 aggregate diagnostics: 0=off, 1=record pin/gather/filter/sort/visit time and funnel counters while UE stats collect.")
);

// Same-binary A/B switch for the ready-send ownership path. Sampled once per SendingData tick so
// neither the pending-item loop nor the per-player loop performs a console-variable lookup.
static TAutoConsoleVariable<int32> CVarSendingDataOwnershipTransferEnable(
	TEXT("tsrep.SendingDataOwnershipTransfer.Enable"),
	1,
	TEXT("ServerTickSendingData ready path: 0=legacy deep clone plus pointer-array copy, ")
	TEXT("1=transfer unique FServerSideData ownership plus in-place pointer-array sort (default)."),
	ECVF_Default);

// Focused, low-overhead SendingData diagnostics. Mode 1 emits five coarse scopes per tick and
// flushes local funnel totals once per tick, but only while UE Stats is actively collecting.
static TAutoConsoleVariable<int32> CVarSendingDataProfileMode(
	TEXT("tsrep.SendingDataProfile.Mode"),
	0,
	TEXT("ServerTickSendingData aggregate diagnostics: 0=off, 1=phase scopes and exact funnel counters while UE stats collect."),
	ECVF_Default);

// Default-on prepared-write path for object/player archives. This is sampled once per Archive3
// worker tick, making 0/1 a same-binary A/B switch with no per-candidate console-variable lookup.
static TAutoConsoleVariable<int32> CVarArchive3PreparedWriteEnable(
	TEXT("tsrep.Archive3PreparedWrite.Enable"),
	1,
	TEXT("Prepare established Archive3 writes after LOD and GUID validation, filter recipient-only ")
	TEXT("properties before constructing the writer, and retain legacy first-send behavior. 0=legacy, 1=prepared."),
	ECVF_Default);

static ETsRepArchivePushOutcome ToArchivePushFailureOutcome(const ETsRepDeltaWriteOutcome Outcome)
{
	switch (Outcome)
	{
	case ETsRepDeltaWriteOutcome::NoChangeAfterLOD:
		return ETsRepArchivePushOutcome::NoChangeAfterLOD;
	case ETsRepDeltaWriteOutcome::AllRecipientFiltered:
		return ETsRepArchivePushOutcome::AllRecipientFiltered;
	case ETsRepDeltaWriteOutcome::InitFailedOrNoProperties:
		return ETsRepArchivePushOutcome::InitFailedOrNoProperties;
	case ETsRepDeltaWriteOutcome::InnerWriteEmpty:
		return ETsRepArchivePushOutcome::InnerWriteEmpty;
	case ETsRepDeltaWriteOutcome::EmptyWriter:
		return ETsRepArchivePushOutcome::EmptyWriter;
	case ETsRepDeltaWriteOutcome::NotAttempted:
	case ETsRepDeltaWriteOutcome::Serialized:
	default:
		return ETsRepArchivePushOutcome::OtherFailure;
	}
}

// Archive5 (object multicast RPC) funnel diagnostics. The mode is snapshotted once per tick and
// counters inside the archive x recipient loops are touched only when both this mode and UE's stat
// collection are active. This matters on large servers where the pair funnel can reach hundreds of
// millions of iterations in a capture. Mode 2 additionally retains bounded object/player IDs for a
// throttled correlation line; normal stat captures should use mode 1.
int32 GArchive5ProfileMode = 0;
FAutoConsoleVariableRef CVarArchive5ProfileMode(
	TEXT("tsrep.Archive5Profile.Mode"),
	GArchive5ProfileMode,
	TEXT("Object-multicast RPC diagnostics: 0=off, 1=aggregate counters/cycle buckets while UE stats collect, ")
	TEXT("2=mode 1 plus a throttled bounded list of active object and admitted player IDs.")
);

float GArchive5ProfileLogIntervalSeconds = 1.0f;
FAutoConsoleVariableRef CVarArchive5ProfileLogInterval(
	TEXT("tsrep.Archive5Profile.LogIntervalSeconds"),
	GArchive5ProfileLogIntervalSeconds,
	TEXT("Seconds between Archive5 mode-2 ID correlation lines. <=0 disables the line.")
);

int32 GArchive5ProfileMaxDetailedIds = 64;
FAutoConsoleVariableRef CVarArchive5ProfileMaxDetailedIds(
	TEXT("tsrep.Archive5Profile.MaxDetailedIds"),
	GArchive5ProfileMaxDetailedIds,
	TEXT("Maximum active object IDs and admitted player IDs retained in each Archive5 mode-2 line.")
);

// One replication candidate for a single (player, object) pair, built by the filter-and-score pass
// in ServerTickObjPlayerTsRepArchive. Keeps the sort key inline so the comparator is a plain float
// compare with no map access.
//
// Deliberately does NOT cache the FObjGUIDCacheData entry pointer across the two passes: the inner
// loop calls SaveNewlyAddedObjRelevancy, whose SaveRelevancy does a FindOrAdd on
// ObjectGUIDLookupMap, and an insert there can rehash and invalidate every pointer into the map --
// including the ones belonging to candidates not yet processed. The entry is re-resolved once per
// candidate instead, which still collapses the ~6 per-pair lookups the old code performed down to 1.
struct FObjCandidate
{
	// Distance-SQUARED from the player, or -1 for objects the player owns (sorted first). Squared is
	// deliberate: it orders identically to distance and avoids a sqrt per object.
	float SortKey;
	uint32 ObjUniqueId;
	// Raw only to keep the hot candidate array compact and avoid one reference-count operation per
	// admitted (player, object) pair. Archive-map mutation is serialized outside Archive3, and the
	// pass pins every current archive once. A future re-entrant mutation path must make candidate
	// lookup use the same pinned snapshot before relaxing that invariant.
	FTsRepArchive* Archive;
};

// A player admitted by ServerTickTsRepArchive's main shuffled pass. Archive5 used to rediscover
// these values through two TMap probes plus a broadcast-client lookup for every (object, player)
// pair. The command drain cannot run re-entrantly inside this function, so connection validity and
// the route's worker UniqueId are stable for the remainder of this worker tick.
struct FArchive5AdmittedPlayer
{
	PLAYER_UNIQUE_TYPE PlayerUniqueId = 0;
	TsRepTimeBudget::FPlayerWorkBudget WorkBudget;
	int32 WorkerUniqueId = -1;
};

// Delay in frames for debug check tasks
static constexpr int32 kDebugCheckDelayFrames = 30;

static thread_local TMap<FUInt96, double> sCachedPlayerObjsLastPushingTime;
static thread_local TMap<FUInt96, double> sRecentResendObjPropertiesMap;

// CPU.

DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickPlayerTravelData"), STAT_TsRepThread_ServerTickPlayerTravelData, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickReceivedMessage"), STAT_TsRepThread_ServerTickReceivedMessage, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickCommonPendingData"), STAT_TsRepThread_ServerTickCommonPendingData, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickReceivedMessage1"), STAT_TsRepThread_ServerTickReceivedMessage1, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickReceivedMessage2"), STAT_TsRepThread_ServerTickReceivedMessage2, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickReceivedMessage3"), STAT_TsRepThread_ServerTickReceivedMessage3, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickReceivedMessage4"), STAT_TsRepThread_ServerTickReceivedMessage4, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickReceivedMessage4.1"), STAT_TsRepThread_ServerTickReceivedMessage4_1, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickReceivedMessage4.2"), STAT_TsRepThread_ServerTickReceivedMessage4_2, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickReceivedMessage4.2.1"), STAT_TsRepThread_ServerTickReceivedMessage4_2_1, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickReceivedMessage4.2.2"), STAT_TsRepThread_ServerTickReceivedMessage4_2_2, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickReceivedMessage4.2.3"), STAT_TsRepThread_ServerTickReceivedMessage4_2_3, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickReceivedMessage4.2.4"), STAT_TsRepThread_ServerTickReceivedMessage4_2_4, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickReceivedMessage4.2.5"), STAT_TsRepThread_ServerTickReceivedMessage4_2_5, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickReceivedMessage4.2.6"), STAT_TsRepThread_ServerTickReceivedMessage4_2_6, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickReceivedMessage4.2.7"), STAT_TsRepThread_ServerTickReceivedMessage4_2_7, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickReceivedMessage4.2.8"), STAT_TsRepThread_ServerTickReceivedMessage4_2_8, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickReceivedMessage4.2.9"), STAT_TsRepThread_ServerTickReceivedMessage4_2_9, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickReceivedMessage4.2.10"), STAT_TsRepThread_ServerTickReceivedMessage4_2_10, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickReceivedMessage4.2.11"), STAT_TsRepThread_ServerTickReceivedMessage4_2_11, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickReceivedMessage4.2.12"), STAT_TsRepThread_ServerTickReceivedMessage4_2_12, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickReceivedMessage4.2.13"), STAT_TsRepThread_ServerTickReceivedMessage4_2_13, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickReceivedMessage4.2.14"), STAT_TsRepThread_ServerTickReceivedMessage4_2_14, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickReceivedMessage4.2.15"), STAT_TsRepThread_ServerTickReceivedMessage4_2_15, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickReceivedMessage4.3"), STAT_TsRepThread_ServerTickReceivedMessage4_3, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickReceivedMessage4.4"), STAT_TsRepThread_ServerTickReceivedMessage4_4, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickReceivedMessage4.5"), STAT_TsRepThread_ServerTickReceivedMessage4_5, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickReceivedMessage4.6"), STAT_TsRepThread_ServerTickReceivedMessage4_6, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickReceivedMessage5"), STAT_TsRepThread_ServerTickReceivedMessage5, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickReceivedMessage6"), STAT_TsRepThread_ServerTickReceivedMessage6, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickReceivedMessage8"), STAT_TsRepThread_ServerTickReceivedMessage8, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickReceivedMessage9"), STAT_TsRepThread_ServerTickReceivedMessage9, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickPendingData1"), STAT_TsRepThread_ServerTickPendingData1, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickPendingData2"), STAT_TsRepThread_ServerTickPendingData2, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickPendingData3"), STAT_TsRepThread_ServerTickPendingData3, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickPendingData4"), STAT_TsRepThread_ServerTickPendingData4, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickRelecancy"), STAT_TsRepThread_ServerTickRelecancy, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickRelecancy1"), STAT_TsRepThread_ServerTickRelecancy1, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickRelecancy2"), STAT_TsRepThread_ServerTickRelecancy2, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickRelecancy3"), STAT_TsRepThread_ServerTickRelecancy3, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickRelecancy4"), STAT_TsRepThread_ServerTickRelecancy4, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickRelecancy5"), STAT_TsRepThread_ServerTickRelecancy5, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickPendingData6"), STAT_TsRepThread_ServerTickPendingData6, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickPendingData Variables"), STAT_TsRepThread_ServerTickPendingDataVariables, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickPendingData RPCs"), STAT_TsRepThread_ServerTickPendingDataRPCs, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickSendingData"), STAT_TsRepThread_ServerTickSendingData, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread SendingData Deferred Resend Drain"), STAT_TsRepThread_SendingDataDeferredResendDrain, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread SendingData Handshake Drain"), STAT_TsRepThread_SendingDataHandshakeDrain, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread SendingData Pending Drain"), STAT_TsRepThread_SendingDataPendingDrain, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread SendingData Player Batch Send"), STAT_TsRepThread_SendingDataPlayerBatchSend, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread SendingData Post Send"), STAT_TsRepThread_SendingDataPostSend, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread SendingData Pending Items Popped"), STAT_TsRepThread_SendingDataPendingItemsPopped, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread SendingData Pending Payload Bytes Popped"), STAT_TsRepThread_SendingDataPendingPayloadBytesPopped, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread SendingData Pending Route-Stale Drops"), STAT_TsRepThread_SendingDataPendingRouteStaleDrops, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread SendingData Pending Known-Disconnect Drops"), STAT_TsRepThread_SendingDataPendingKnownDisconnectDrops, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread SendingData Pending Unexpected-No-Socket Drops"), STAT_TsRepThread_SendingDataPendingUnexpectedNoSocketDrops, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread SendingData Pending Handshake-Deferred Attempts"), STAT_TsRepThread_SendingDataPendingHandshakeDeferredAttempts, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread SendingData Pending Ready"), STAT_TsRepThread_SendingDataPendingReady, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread SendingData Handshake Items Drained"), STAT_TsRepThread_SendingDataHandshakeItemsDrained, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread SendingData Handshake Route-Stale Drops"), STAT_TsRepThread_SendingDataHandshakeRouteStaleDrops, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread SendingData Handshake Ready"), STAT_TsRepThread_SendingDataHandshakeReady, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread SendingData Ready Legacy Cloned"), STAT_TsRepThread_SendingDataReadyLegacyCloned, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread SendingData Ready Ownership Transferred"), STAT_TsRepThread_SendingDataReadyOwnershipTransferred, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread SendingData Ready Batch Items"), STAT_TsRepThread_SendingDataReadyBatchItems, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread SendingData Ready Batch Payload Bytes"), STAT_TsRepThread_SendingDataReadyBatchPayloadBytes, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread SendingData Player Batches"), STAT_TsRepThread_SendingDataPlayerBatches, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickStatData"), STAT_TsRepThread_ServerTickStatData, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickArchive"), STAT_TsRepThread_ServerTickArchive, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickArchive1"), STAT_TsRepThread_ServerTickArchive1, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickArchive2"), STAT_TsRepThread_ServerTickArchive2, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickArchive3"), STAT_TsRepThread_ServerTickArchive3, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickArchive3.1"), STAT_TsRepThread_ServerTickArchive3_1, STATGROUP_TsRepThread);
// 3.2 previously scoped the per-object archive-validity check inside the send loop. That check now
// runs in ServerTickObjPlayerTsRepArchive's candidate-build pass (inside 3.1), so nothing emits it.
// Kept declared so an existing stat capture / dashboard filter referencing the name still resolves.
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickArchive3.2"), STAT_TsRepThread_ServerTickArchive3_2, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickArchive3.3"), STAT_TsRepThread_ServerTickArchive3_3, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickArchive3.4"), STAT_TsRepThread_ServerTickArchive3_4, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickArchive3.5"), STAT_TsRepThread_ServerTickArchive3_5, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickArchive3.5.1"), STAT_TsRepThread_ServerTickArchive3_5_1, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickArchive3.6"), STAT_TsRepThread_ServerTickArchive3_6, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickArchive4"), STAT_TsRepThread_ServerTickArchive4, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickArchive5"), STAT_TsRepThread_ServerTickArchive5, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread Archive5 Recipient Eligibility"), STAT_TsRepThread_Archive5RecipientEligibility, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread Archive5 NetGUID Push"), STAT_TsRepThread_Archive5NetGUIDPush, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread Archive5 Payload Push"), STAT_TsRepThread_Archive5PayloadPush, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread FetchTsRepArchiveList_ObjSpecify"), STAT_TsRepThread_FetchTsRepArchiveList_ObjSpecify, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread Disconnect Archive Cleanup"), STAT_TsRepThread_DisconnectArchiveCleanup, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Disconnect Archives Scanned"), STAT_TsRepThread_DisconnectArchivesScanned, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Disconnect Archive Acks Removed"), STAT_TsRepThread_DisconnectArchiveAcksRemoved, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Disconnect Player Archives Removed"), STAT_TsRepThread_DisconnectPlayerArchivesRemoved, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread Stat_Addition"), STAT_TsRepThread_stat_addition, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickArchive PushData"), STAT_TsRepThread_ServerTickArchive_PushData, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread Push"), STAT_TsRepThread_Push, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive Work Gate Checks"), STAT_TsRepThread_ArchiveWorkGateChecks, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive Work Gate Clean Culls"), STAT_TsRepThread_ArchiveWorkGateCleanCulls, STATGROUP_TsRepThread);
DECLARE_FLOAT_COUNTER_STAT(TEXT("TsRepThread Archive3 Pin ms"), STAT_TsRepThread_Archive3PinMs, STATGROUP_TsRepThread);
DECLARE_FLOAT_COUNTER_STAT(TEXT("TsRepThread Archive3 Player Gather ms"), STAT_TsRepThread_Archive3PlayerGatherMs, STATGROUP_TsRepThread);
DECLARE_FLOAT_COUNTER_STAT(TEXT("TsRepThread Archive3 Filter Score ms"), STAT_TsRepThread_Archive3FilterScoreMs, STATGROUP_TsRepThread);
DECLARE_FLOAT_COUNTER_STAT(TEXT("TsRepThread Archive3 Sort ms"), STAT_TsRepThread_Archive3SortMs, STATGROUP_TsRepThread);
DECLARE_FLOAT_COUNTER_STAT(TEXT("TsRepThread Archive3 Visit ms"), STAT_TsRepThread_Archive3VisitMs, STATGROUP_TsRepThread);
DECLARE_FLOAT_COUNTER_STAT(TEXT("TsRepThread Archive3 Prepare Write ms"), STAT_TsRepThread_Archive3PrepareWriteMs, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive3 Players"), STAT_TsRepThread_Archive3Players, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive3 Archives Pinned"), STAT_TsRepThread_Archive3ArchivesPinned, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive3 Spectators"), STAT_TsRepThread_Archive3Spectators, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive3 Players Missing Location"), STAT_TsRepThread_Archive3NoLocationPlayers, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive3 Objects Gathered"), STAT_TsRepThread_Archive3ObjectsGathered, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive3 Missing Archive Rejects"), STAT_TsRepThread_Archive3MissingArchiveRejects, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive3 Invalid Archive Rejects"), STAT_TsRepThread_Archive3InvalidArchiveRejects, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive3 Missing GUID Rejects"), STAT_TsRepThread_Archive3MissingGuidRejects, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive3 Invalid GUID Rejects"), STAT_TsRepThread_Archive3InvalidGuidRejects, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive3 Candidates"), STAT_TsRepThread_Archive3Candidates, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive3 Visit Missing GUID Rejects"), STAT_TsRepThread_Archive3VisitMissingGuidRejects, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive3 Visit Invalid GUID Rejects"), STAT_TsRepThread_Archive3VisitInvalidGuidRejects, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive3 Not Relevant"), STAT_TsRepThread_Archive3NotRelevant, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive3 Relevant"), STAT_TsRepThread_Archive3Relevant, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive3 Over-Budget No-Change Skips"), STAT_TsRepThread_Archive3OverBudgetNoChangeSkips, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive3 Write Attempts"), STAT_TsRepThread_Archive3WriteAttempts, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive3 Write Successes"), STAT_TsRepThread_Archive3WriteSuccesses, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive3 Prepared Write Enabled Attempts"), STAT_TsRepThread_Archive3PreparedWriteEnabledAttempts, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive3 Write No Change After LOD"), STAT_TsRepThread_Archive3WriteNoChangeAfterLOD, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive3 Write All Recipient Filtered"), STAT_TsRepThread_Archive3WriteAllRecipientFiltered, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive3 Write Init Failed Or No Properties"), STAT_TsRepThread_Archive3WriteInitFailedOrNoProperties, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive3 Write Inner Empty"), STAT_TsRepThread_Archive3WriteInnerEmpty, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive3 Write Empty Writer"), STAT_TsRepThread_Archive3WriteEmptyWriter, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive3 Write Invalid GUID"), STAT_TsRepThread_Archive3WriteInvalidGuid, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive3 Write Unreachable"), STAT_TsRepThread_Archive3WriteUnreachable, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive3 Write Other Failures"), STAT_TsRepThread_Archive3WriteOtherFailures, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive3 Write Serialized"), STAT_TsRepThread_Archive3WriteSerialized, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive3 Write Dedup Suppressed"), STAT_TsRepThread_Archive3WriteDedupSuppressed, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive3 Write Queued"), STAT_TsRepThread_Archive3WriteQueued, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive3 Write Queue Rejected"), STAT_TsRepThread_Archive3WriteQueueRejected, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("Archive3 Relevancy BlockedAll"), STAT_TsRepThread_Archive3RelBlockedAll, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("Archive3 Relevancy ReplayRelevant"), STAT_TsRepThread_Archive3RelReplayRelevant, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("Archive3 Relevancy EstablishedRelevant"), STAT_TsRepThread_Archive3RelEstablishedRelevant, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("Archive3 Relevancy ParentInheritedRelevant"), STAT_TsRepThread_Archive3RelParentInheritedRelevant, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("Archive3 Relevancy OwnerOnlyReject"), STAT_TsRepThread_Archive3RelOwnerOnlyReject, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("Archive3 Relevancy DistanceDisabledReject"), STAT_TsRepThread_Archive3RelDistanceDisabledReject, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("Archive3 Relevancy MissingPlayerLocationReject"), STAT_TsRepThread_Archive3RelMissingPlayerLocationReject, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("Archive3 Relevancy MissingObjectLocationReject"), STAT_TsRepThread_Archive3RelMissingObjectLocationReject, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("Archive3 Relevancy OutsideCullReject"), STAT_TsRepThread_Archive3RelOutsideCullReject, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("Archive3 Relevancy DistanceRelevant"), STAT_TsRepThread_Archive3RelDistanceRelevant, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("Archive3 Shadow Predicted"), STAT_TsRepThread_Archive3ShadowPredicted, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("Archive3 Shadow ActualReject"), STAT_TsRepThread_Archive3ShadowActualReject, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("Archive3 Shadow ActualRelevant"), STAT_TsRepThread_Archive3ShadowActualRelevant, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("Archive3 Shadow ActualNewlyRelevant"), STAT_TsRepThread_Archive3ShadowActualNewlyRelevant, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("Archive3 Shadow ReasonChanged"), STAT_TsRepThread_Archive3ShadowReasonChanged, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("Archive3 Shadow NoAuthoritativeDecision"), STAT_TsRepThread_Archive3ShadowNoAuthoritativeDecision, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("Archive3 Shadow StorageOverflow"), STAT_TsRepThread_Archive3ShadowStorageOverflow, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("Archive3 Relevancy Has Valid Outer"), STAT_TsRepThread_Archive3RelHasValidOuter, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("Archive3 Relevancy Parent Resolved"), STAT_TsRepThread_Archive3RelParentResolved, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("Archive3 Relevancy Parent Location Fallback"), STAT_TsRepThread_Archive3RelParentLocationFallback, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive3 Newly Relevant"), STAT_TsRepThread_Archive3NewlyRelevant, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive5 Archives Visited"), STAT_TsRepThread_Archive5ArchivesVisited, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive5 Archives Active"), STAT_TsRepThread_Archive5ArchivesActive, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive5 Active Index Visited"), STAT_TsRepThread_Archive5ActiveIndexVisited, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive5 Active Index Stale"), STAT_TsRepThread_Archive5ActiveIndexStale, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive5 Player Pairs Tested"), STAT_TsRepThread_Archive5PlayerPairsTested, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive5 Player Pairs Relevant"), STAT_TsRepThread_Archive5PlayerPairsRelevant, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive5 NetGUID Records Visited"), STAT_TsRepThread_Archive5NetGUIDRecordsVisited, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive5 NetGUID Records Pushed"), STAT_TsRepThread_Archive5NetGUIDRecordsPushed, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive5 Reliable Records Visited"), STAT_TsRepThread_Archive5ReliableRecordsVisited, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive5 Reliable Records Pushed"), STAT_TsRepThread_Archive5ReliableRecordsPushed, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive5 Regular Records Visited"), STAT_TsRepThread_Archive5RegularRecordsVisited, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive5 Regular Records Pushed"), STAT_TsRepThread_Archive5RegularRecordsPushed, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive5 Owner Record Skips"), STAT_TsRepThread_Archive5OwnerRecordSkips, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive5 LOD Record Skips"), STAT_TsRepThread_Archive5LODRecordSkips, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive5 Budget Pair Skips"), STAT_TsRepThread_Archive5BudgetPairSkips, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Archive5 Budget Record Skips"), STAT_TsRepThread_Archive5BudgetRecordSkips, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Port Validation Admission Slots"), STAT_TsRepThread_PortValidationOutstanding, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Port Validation Admitted"), STAT_TsRepThread_PortValidationAdmitted, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Port Validation Duplicate Drops"), STAT_TsRepThread_PortValidationDuplicateDrops, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Port Validation Per-Source Limit Drops"), STAT_TsRepThread_PortValidationPerSourceLimitDrops, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Port Validation Global Limit Drops"), STAT_TsRepThread_PortValidationGlobalLimitDrops, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Port Validation Invalid Drops"), STAT_TsRepThread_PortValidationInvalidDrops, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Port Validation Expired Attempts"), STAT_TsRepThread_PortValidationExpiredAttempts, STATGROUP_TsRepThread);

namespace
{
	struct FPortValidationAdmissionRuntime
	{
		FCriticalSection Mutex;
		TsRepHandshakeAdmission::FState State;
		FCriticalSection DropLogMutex;
		uint64 DropsSinceLastLog = 0;
		double LastDropLogSeconds = 0.0;
	};

	TSharedRef<FPortValidationAdmissionRuntime, ESPMode::ThreadSafe> GetPortValidationAdmissionRuntime()
	{
		static TSharedRef<FPortValidationAdmissionRuntime, ESPMode::ThreadSafe> Runtime =
			MakeShared<FPortValidationAdmissionRuntime, ESPMode::ThreadSafe>();
		return Runtime;
	}

	bool IsPrimarySessionActive(
		const PLAYER_UNIQUE_TYPE UniquePlayerId,
		const uint64 PrimarySessionToken)
	{
		return FTsRep::Cache().IsPrimarySessionActive(
			UniquePlayerId, PrimarySessionToken);
	}

	bool IsEndpointRouteActive(
		const PLAYER_UNIQUE_TYPE UniquePlayerId,
		const uint64 EndpointGeneration,
		const uint64 PrimarySessionToken)
	{
		if (UniquePlayerId == REPLAY_CLIENT_UNIQUE_ID &&
			EndpointGeneration == 0 && PrimarySessionToken == 0)
		{
			return true;
		}
		return FTsRep::Cache().IsEndpointRouteActive(
			UniquePlayerId, EndpointGeneration, PrimarySessionToken);
	}

	bool BeginEndpointRemoval(
		const PLAYER_UNIQUE_TYPE UniquePlayerId,
		const uint64 EndpointGeneration,
		const uint64 PrimarySessionToken)
	{
		if (UniquePlayerId == REPLAY_CLIENT_UNIQUE_ID &&
			EndpointGeneration == 0 && PrimarySessionToken == 0)
		{
			return true;
		}
		return FTsRep::Cache().BeginEndpointRouteRemoval(
			UniquePlayerId, EndpointGeneration, PrimarySessionToken);
	}

	template <typename EffectType>
	bool WithEndpointRouteActive(
		const PLAYER_UNIQUE_TYPE UniquePlayerId,
		const uint64 EndpointGeneration,
		const uint64 PrimarySessionToken,
		EffectType&& Effect)
	{
		if (UniquePlayerId == REPLAY_CLIENT_UNIQUE_ID &&
			EndpointGeneration == 0 && PrimarySessionToken == 0)
		{
			Forward<EffectType>(Effect)();
			return true;
		}
		return FTsRep::Cache().TryExecuteEndpointRouteActive(
			UniquePlayerId,
			EndpointGeneration,
			PrimarySessionToken,
			Forward<EffectType>(Effect));
	}

	template <typename EffectType>
	bool WithExactEndpointRouteRemoving(
		const PLAYER_UNIQUE_TYPE UniquePlayerId,
		const uint64 EndpointGeneration,
		const uint64 PrimarySessionToken,
		EffectType&& Effect)
	{
		if (UniquePlayerId == REPLAY_CLIENT_UNIQUE_ID &&
			EndpointGeneration == 0 && PrimarySessionToken == 0)
		{
			Forward<EffectType>(Effect)();
			return true;
		}
		return FTsRep::Cache().TryExecuteExactEndpointRouteRemoving(
			UniquePlayerId,
			EndpointGeneration,
			PrimarySessionToken,
			Forward<EffectType>(Effect));
	}

	template <typename EffectType>
	bool WithEndpointRouteCleanup(
		const PLAYER_UNIQUE_TYPE UniquePlayerId,
		const uint64 EndpointGeneration,
		const uint64 EndpointPrimarySessionToken,
		const uint64 CleanupPrimarySessionToken,
		EffectType&& Effect)
	{
		if (UniquePlayerId == REPLAY_CLIENT_UNIQUE_ID &&
			EndpointGeneration == 0 && EndpointPrimarySessionToken == 0 &&
			CleanupPrimarySessionToken == 0)
		{
			Forward<EffectType>(Effect)();
			return true;
		}
		return FTsRep::Cache().TryExecuteEndpointRouteCleanup(
			UniquePlayerId,
			EndpointGeneration,
			EndpointPrimarySessionToken,
			CleanupPrimarySessionToken,
			[&](const uint64) { Forward<EffectType>(Effect)(); });
	}

	template <typename EffectType>
	bool WithEndpointRouteCleanupAuthority(
		const PLAYER_UNIQUE_TYPE UniquePlayerId,
		const uint64 EndpointGeneration,
		const uint64 EndpointPrimarySessionToken,
		const uint64 CleanupPrimarySessionToken,
		EffectType&& Effect)
	{
		if (UniquePlayerId == REPLAY_CLIENT_UNIQUE_ID &&
			EndpointGeneration == 0 && EndpointPrimarySessionToken == 0 &&
			CleanupPrimarySessionToken == 0)
		{
			Forward<EffectType>(Effect)(0);
			return true;
		}
		return FTsRep::Cache().TryExecuteEndpointRouteCleanup(
			UniquePlayerId,
			EndpointGeneration,
			EndpointPrimarySessionToken,
			CleanupPrimarySessionToken,
			Forward<EffectType>(Effect));
	}

	UGameNetConnection* FindGameNetConnectionForPlayerOnGameThread(
		const PLAYER_UNIQUE_TYPE UniquePlayerId,
		const uint64 PrimarySessionToken)
	{
		check(IsInGameThread());
		if (!FTsRep::Cache().IsPrimarySessionActive(
			UniquePlayerId, PrimarySessionToken))
		{
			return nullptr;
		}
		if (const UNetDriver* NetDriver = Cast<UNetDriver>(FTsRep::Cache().NetDriver))
		{
			for (const auto& Item : NetDriver->ClientConnections)
			{
				if (const auto NetConnection = Cast<UGameNetConnection>(Item.Get());
					NetConnection && NetConnection->LocalPlayerId == UniquePlayerId &&
					NetConnection->TsRepPrimarySessionToken == PrimarySessionToken &&
					NetConnection->GetConnectionState() != USOCK_Closed)
				{
					return NetConnection;
				}
			}
		}
		return nullptr;
	}

	bool SendValidPortToClientOnGameThread(
		const PLAYER_UNIQUE_TYPE UniquePlayerId,
		const uint16 Port,
		const uint64 RequestNonce,
		const FGuid& Challenge,
		const uint64 PrimarySessionToken)
	{
		check(IsInGameThread());
		if (UGameNetConnection* NetConnection =
			FindGameNetConnectionForPlayerOnGameThread(
				UniquePlayerId, PrimarySessionToken))
		{
			return NetConnection->SendValidPortToClient(
				Port, RequestNonce, Challenge);
		}
		return false;
	}

	template <typename EffectType>
	bool WithCurrentAdmission(
		const TSharedRef<FPortValidationAdmissionRuntime, ESPMode::ThreadSafe>& Runtime,
		const TsRepHandshakeAdmission::FHandle& Handle,
		EffectType&& Effect)
	{
		FScopeLock Lock(&Runtime->Mutex);
		if (!FTsRep::Cache().IsPrimarySessionActive(
			Handle.ClientKey, Handle.PrimarySessionToken))
		{
			return false;
		}
		return TsRepHandshakeAdmission::TryExecuteCurrent(
			Runtime->State,
			Handle,
			Forward<EffectType>(Effect));
	}

	bool IsCurrentAdmission(
		const TSharedRef<FPortValidationAdmissionRuntime, ESPMode::ThreadSafe>& Runtime,
		const TsRepHandshakeAdmission::FHandle& Handle)
	{
		FScopeLock Lock(&Runtime->Mutex);
		return Runtime->State.IsActive(Handle) &&
			FTsRep::Cache().IsPrimarySessionActive(
				Handle.ClientKey, Handle.PrimarySessionToken);
	}

	void ReleaseAdmission(
		const TSharedRef<FPortValidationAdmissionRuntime, ESPMode::ThreadSafe>& Runtime,
		const TsRepHandshakeAdmission::FHandle& Handle,
		const double CooldownSeconds)
	{
		FScopeLock Lock(&Runtime->Mutex);
		if (Runtime->State.Release(
			Handle,
			FPlatformTime::Seconds(),
			FMath::Max(0.0, CooldownSeconds)))
		{
			SET_DWORD_STAT(STAT_TsRepThread_PortValidationOutstanding, Runtime->State.Num());
		}
	}

	void RecordPortValidationAdmissionResult(
		const TSharedRef<FPortValidationAdmissionRuntime, ESPMode::ThreadSafe>& Runtime,
		const TsRepHandshakeAdmission::EResult Result,
		const int32 Outstanding,
		const int32 ExpiredCount,
		const double NowSeconds)
	{
		SET_DWORD_STAT(STAT_TsRepThread_PortValidationOutstanding, Outstanding);
		if (ExpiredCount > 0)
		{
			INC_DWORD_STAT_BY(STAT_TsRepThread_PortValidationExpiredAttempts, ExpiredCount);
		}

		switch (Result)
		{
		case TsRepHandshakeAdmission::EResult::Admitted:
			INC_DWORD_STAT(STAT_TsRepThread_PortValidationAdmitted);
			return;
		case TsRepHandshakeAdmission::EResult::Duplicate:
			INC_DWORD_STAT(STAT_TsRepThread_PortValidationDuplicateDrops);
			break;
		case TsRepHandshakeAdmission::EResult::PerSourceLimit:
			INC_DWORD_STAT(STAT_TsRepThread_PortValidationPerSourceLimitDrops);
			break;
		case TsRepHandshakeAdmission::EResult::GlobalLimit:
			INC_DWORD_STAT(STAT_TsRepThread_PortValidationGlobalLimitDrops);
			break;
		case TsRepHandshakeAdmission::EResult::InvalidPrimarySession:
			INC_DWORD_STAT(STAT_TsRepThread_PortValidationInvalidDrops);
			break;
		}

		FScopeLock DropLogLock(&Runtime->DropLogMutex);
		++Runtime->DropsSinceLastLog;
		if (Runtime->LastDropLogSeconds == 0.0 ||
			NowSeconds - Runtime->LastDropLogSeconds >= 60.0)
		{
			UE_LOG(LogTsRepThread, Warning,
				TEXT("Msg_Port admission dropped %llu request(s) since the last report; latest reason[%u], outstanding[%d]."),
				Runtime->DropsSinceLastLog,
				static_cast<uint8>(Result),
				Outstanding);
			Runtime->DropsSinceLastLog = 0;
			Runtime->LastDropLogSeconds = NowSeconds;
		}
	}
}

void FTsRepRunnable::ResetPortValidationAdmissionRuntime()
{
	const TSharedRef<FPortValidationAdmissionRuntime, ESPMode::ThreadSafe> Runtime =
		GetPortValidationAdmissionRuntime();
	{
		FScopeLock Lock(&Runtime->Mutex);
		Runtime->State.Reset();
		SET_DWORD_STAT(STAT_TsRepThread_PortValidationOutstanding, 0);
	}
	{
		FScopeLock LogLock(&Runtime->DropLogMutex);
		Runtime->DropsSinceLastLog = 0;
		Runtime->LastDropLogSeconds = 0.0;
	}
}

DEFINE_STAT(STAT_Space_Grid_Skipped)

DEFINE_STAT(STAT_RequestResendObjectsProperties)

// Memory.
DECLARE_MEMORY_STAT( TEXT( "TsRepThread Memory2" ), STAT_TsRepThread_Memory2, STATGROUP_TsRepThread );

// Batch cache for player grid location updates before sending to threads
thread_local static TArray<FPlayerUniqueIdVectorPair> CachedBatchPlayerGridLocations;
// Timestamp of the last player-grid-position flush.
thread_local static double CachedBatchPlayerGridLocationsLastFlushTime = 0.0;

static thread_local double sLastFlushTime_SavePlayerObjRelevancy = 0.0;
static thread_local double sLastFlushTime_SaveObjGridLocation = 0.0;

ETsRepFunType GetTriggerTypeByUniqueId(const int32 InUniqueId)
{
	// Distribute players evenly across tiers using modulo operation
	// This ensures balanced distribution regardless of how many players connect
	constexpr int32 TiersCount = (int32)(ERepFun_ObjPlayer_TierMax) - (int32)(ERepFun_ObjPlayer_Tier1) + 1;
	const int32 TierIndex = InUniqueId % TiersCount; // 4 tiers total

	switch (TierIndex)
	{
	case 0: return ERepFun_ObjPlayer_Tier1;
	case 1: return ERepFun_ObjPlayer_Tier2;
	case 2: return ERepFun_ObjPlayer_Tier3;
	case 3: return ERepFun_ObjPlayer_TierMax;
	default: return ERepFun_ObjPlayer_TierMax; // Should never happen
	}
}

void FTsRepRunnable::SendWatermarkMismatchError(const FTsRepEndpointKey& SourceEndpoint, uint16 OutServerPort, uint8 ReceivedWaterMark, const uint64 WireSessionId, const uint64 OutUniquePlayerId)
{
	if (WireSessionId == 0)
	{
		return;
	}
	// Check throttling - prevent sending error multiple times in a short period for the same player
	const double CurrentTime = FPlatformTime::Seconds();
	if (const double* LastErrorTime = CachedPlayerWatermarkErrors.Find(OutUniquePlayerId))
	{
		const double TimeSinceLastError = CurrentTime - *LastErrorTime;
		if (TimeSinceLastError < GWatermarkErrorThrottleInterval)
		{
			// Too soon, skip sending error
			UE_LOG(LogTsRepThread, Verbose, TEXT("%s WaterMark Mismatched[%d != %d] from Client[%s] throttled (%.2fs since last error, threshold: %.2fs)"),
				*ThreadName,
				ReceivedWaterMark,
				FTsRep::Cache().ServerWatermark.Load(),
				*SourceEndpoint.ToString(),
				TimeSinceLastError,
				GWatermarkErrorThrottleInterval);
			return;
		}
	}

	// Update last error time for this player
	CachedPlayerWatermarkErrors.Add(OutUniquePlayerId, CurrentTime);

	UE_LOG(LogTsRepThread, Error, TEXT("%s WaterMark Mismatched[%d != %d] from Client[%s], Socket Port[%d]. Sending error message back to client."),
		*ThreadName,
		ReceivedWaterMark,
		FTsRep::Cache().ServerWatermark.Load(),
		*SourceEndpoint.ToString(),
		OutServerPort);

    // Control replies share the same Lord egress allowance as gameplay and recovery. A
    // temporary direct socket would bypass that allowance and allocate a socket per error.
    FTsRepWriter ErrorFrame;
    uint8 ErrorMarker = ServerMarker_WatermarkMismatch;
    ErrorFrame << ErrorMarker;
    ErrorFrame << WireSessionId;
    FTsRepWriter ClientMessage;
    const auto& Clients=FServerBroadcastClientsData::Get();
    FTsRepRouterRunnable* DestinationRouter=FTsRepRouter::GetTsRouterThread();
    if (!DestinationRouter) return;
    FTsRepRouterRoute Route;
    Route.DSPort=FTsRep::Cache().DSPort; Route.DSInstance=DestinationRouter->GetInstanceId();
    Route.PlayerId=OutUniquePlayerId; Route.PrimarySessionToken=Clients.GetPrimarySessionToken(OutUniquePlayerId);
    Route.EndpointGeneration=Clients.GetEndpointGeneration(OutUniquePlayerId);
    Route.WireSessionId=WireSessionId; Route.Endpoint=SourceEndpoint;
    uint64 ActiveWireSession = 0;
    if (!Route.IsValid() || !FTsRep::Cache().TryGetActiveEndpointWireSessionId(OutUniquePlayerId,
        Route.EndpointGeneration,Route.PrimarySessionToken,ActiveWireSession) || ActiveWireSession != WireSessionId) return;
    TsRepRouterProtocol::WriteRoute(ClientMessage,Route);
    const uint8 Priority=HIGH_PRIORITY;
    ClientMessage << Priority;
    ClientMessage.CopyFrom(ErrorFrame.GetData(), ErrorFrame.GetDataSize());
    if (FTsRepRouterRunnable* Router = FTsRepRouter::GetTsRouterThread())
    {
        Router->PushUniversalDataToLord(MakeUnique<FServerSideUniversalData>(
            RouterTransfer_ClientMessage, FTsRep::Cache().DSPort, FNetworkGUID(),
            ClientMessage.GetData(), ClientMessage.GetDataSize()));
    }

}


// Only the console manager writes the backing value; replication reads the atomic mirror.
static int32 GServerObjResyncRequestEnabled = 1;
static TAtomic<int32> GServerObjResyncRequestEnabledAtomic{1};
static FAutoConsoleVariableRef CVarServerObjResyncRequestEnabled(
	TEXT("tsrep.ServerObjResyncRequestEnabled"), GServerObjResyncRequestEnabled, TEXT("Accept authenticated client owner-object resync requests."),
	FConsoleVariableDelegate::CreateLambda([](IConsoleVariable* Variable)
	{
		GServerObjResyncRequestEnabledAtomic.Store(Variable->GetInt());
	}));
// Only the console manager writes the backing value; replication reads the atomic mirror.
static float GServerObjResyncRequestIntervalSeconds = 5.0f;
static TAtomic<float> GServerObjResyncRequestIntervalSecondsAtomic{5.0f};
static FAutoConsoleVariableRef CVarServerObjResyncRequestIntervalSeconds(
	TEXT("tsrep.ServerObjResyncRequestIntervalSeconds"), GServerObjResyncRequestIntervalSeconds, TEXT("Minimum seconds between resend-all fanouts per client (minimum 0.1, default 5s). Client interval must exceed this; locally clamped with a 0.5s margin. Successive fanouts back off."),
	FConsoleVariableDelegate::CreateLambda([](IConsoleVariable* Variable)
	{
		GServerObjResyncRequestIntervalSecondsAtomic.Store(Variable->GetFloat());
	}));

static int32 GServerObjResyncMaxPerSession = 10;
static TAtomic<int32> GServerObjResyncMaxPerSessionAtomic{10};
static FAutoConsoleVariableRef CVarServerObjResyncMaxPerSession(
	TEXT("tsrep.ServerObjResyncMaxPerSession"), GServerObjResyncMaxPerSession, TEXT("Maximum admitted resend-all fanouts per player/wire (minimum 0), including retries. Exhaustion uses the existing large-gap restart policy or stops resync."),
	FConsoleVariableDelegate::CreateLambda([](IConsoleVariable* Variable)
	{
		GServerObjResyncMaxPerSessionAtomic.Store(Variable->GetInt());
	}));

static float GServerObjResyncBackoffMaxSeconds = 60.0f;
static TAtomic<float> GServerObjResyncBackoffMaxSecondsAtomic{60.0f};
static FAutoConsoleVariableRef CVarServerObjResyncBackoffMaxSeconds(
	TEXT("tsrep.ServerObjResyncBackoffMaxSeconds"), GServerObjResyncBackoffMaxSeconds, TEXT("Fanout cooldown doubles from server interval, capped here (at least server interval). New wire/primary resets; elapsed time and same-wire proof do not."),
	FConsoleVariableDelegate::CreateLambda([](IConsoleVariable* Variable)
	{
		GServerObjResyncBackoffMaxSecondsAtomic.Store(Variable->GetFloat());
	}));

static const bool GServerObjResyncCVarsInitialized = []()
{
	GServerObjResyncMaxPerSessionAtomic.Store(GServerObjResyncMaxPerSession);
	GServerObjResyncBackoffMaxSecondsAtomic.Store(GServerObjResyncBackoffMaxSeconds);
	GServerObjResyncRequestEnabledAtomic.Store(GServerObjResyncRequestEnabled);
	GServerObjResyncRequestIntervalSecondsAtomic.Store(GServerObjResyncRequestIntervalSeconds);
	return true;
}();

double TsRepObjResyncPolicy::ServerIntervalSeconds()
{
	return FMath::Max(0.1, double(GServerObjResyncRequestIntervalSecondsAtomic.Load()));
}

DECLARE_DWORD_ACCUMULATOR_STAT(TEXT("NumServerObjResyncBudgetExhausted"), STAT_NumServerObjResyncBudgetExhausted, STATGROUP_TsRepThread);

bool FTsRepRunnable::ServerHandleObjResyncRequest(PLAYER_UNIQUE_TYPE PlayerId, uint64 Generation,
	uint64 PrimaryToken, uint64 WireSession, uint32 RequestId, double NowSeconds)
{
	IS_TS_REP_THREAD();
	uint64 ActiveWire = 0;
	if (!RequestId || !GServerObjResyncRequestEnabledAtomic.Load() ||
		!FTsRep::Cache().TryGetActiveEndpointWireSessionId(PlayerId, Generation, PrimaryToken, ActiveWire) ||
		!WireSession || ActiveWire != WireSession || PendingStreamRestarts.Contains(PlayerId)) return false;
	// Never expire an active session's budget with wall-clock time. A hostile peer
	// cannot bypass this by cycling IDs or retrying one ID indefinitely.
	for (auto It = ObjResyncServerLimits.CreateIterator(); It; ++It)
	{
		if (!FTsRep::Cache().IsPrimarySessionActive(It.Key(), It.Value().PrimaryToken)) It.RemoveCurrent();
	}
	FObjResyncServerLimit& Limit = ObjResyncServerLimits.FindOrAdd(PlayerId);
	if (Limit.PrimaryToken != PrimaryToken || Limit.WireSession != WireSession)
	{
		Limit = FObjResyncServerLimit{};
		Limit.PrimaryToken = PrimaryToken;
		Limit.WireSession = WireSession;
	}
	if (Limit.bExhausted) return false;
	const int32 Budget = FMath::Max(0, GServerObjResyncMaxPerSessionAtomic.Load());
	if (Limit.Fanouts >= Budget)
	{
		Limit.bExhausted = true;
		++NumServerObjResyncBudgetExhausted;
		INC_DWORD_STAT(STAT_NumServerObjResyncBudgetExhausted);
		UE_LOG(LogTsRepThread, Warning, TEXT("[Reliability] Server object resync budget exhausted: player=%llu primary=%llu generation=%llu wire=%llu fanouts=%d budget=%d request=%u restartPolicy=%d."),
			PlayerId, PrimaryToken, Generation, WireSession, Limit.Fanouts, Budget, RequestId, GKickOnLargeRawPacketGap ? 1 : 0);
		if (GKickOnLargeRawPacketGap) RequestClientStreamRestart(PlayerId);
		return false;
	}
	const double Interval = TsRepObjResyncPolicy::BackoffSeconds(TsRepObjResyncPolicy::ServerIntervalSeconds(),
		GServerObjResyncBackoffMaxSecondsAtomic.Load(), Limit.Fanouts);
	if (Limit.LastRequestSeconds >= 0.0 && !(NowSeconds - Limit.LastRequestSeconds >= Interval)) return false;
	auto ThreadTypes = FTsRep::Thread().GetActiveObjPlayerThreadTypes();
#if WITH_DEV_AUTOMATION_TESTS
	if (!ObjResyncThreadTypesForTests.IsEmpty()) ThreadTypes = ObjResyncThreadTypesForTests;
#endif
	uint8 ExpectedTiers = 0;
	for (const auto Type : ThreadTypes) ExpectedTiers |= uint8(1 << (Type - ERepFun_ObjPlayer_Tier1));
	if (!ExpectedTiers) return false;
	Limit.LastRequestSeconds = NowSeconds;
	++Limit.Fanouts; // Reserve before dispatch, including repeats of the same request ID.
	FTsRepWriter Writer;
	Writer << PlayerId; Writer << Generation; Writer << PrimaryToken;
	Writer << WireSession; Writer << RequestId; Writer << ExpectedTiers;
	for (const auto Type : ThreadTypes)
	{
#if WITH_DEV_AUTOMATION_TESTS
		if (ObjResyncDispatchForTests) { ObjResyncDispatchForTests(Type, Writer); continue; }
#endif
		FTsRep::Thread()[Type]->PushCommonPendingData(C_ResendObjsToOwner, Writer.GetData(), Writer.GetDataSize());
	}
	return true;
}

void FTsRepRunnable::ServerSendObjResyncAck(PLAYER_UNIQUE_TYPE PlayerId, uint64 Generation,
	uint64 PrimaryToken, uint64 WireSession, uint32 RequestId, uint8 ExpectedTiers, uint8 AckedTiers)
{
	IS_TS_REP_THREAD();
	uint64 ActiveWire = 0;
	if (!RequestId || !FTsRep::Cache().TryGetActiveEndpointWireSessionId(PlayerId, Generation, PrimaryToken, ActiveWire) ||
		ActiveWire != WireSession) return;
	FTsRepWriter Ack;
	const uint8 Marker = ServerMarker_ObjResyncAck;
	Ack << Marker; Ack << WireSession; Ack << RequestId; Ack << ExpectedTiers; Ack << AckedTiers;
	const uint16 CRC = FTsRepUtils::ComputeDatagramCRC16(Ack.GetData(), Ack.GetDataSize());
	Ack << CRC;
#if WITH_DEV_AUTOMATION_TESTS
	if (ObjResyncSendForTests) { ObjResyncSendForTests(Ack); return; }
#endif
	FTsRepRouterRunnable* Router = FTsRepRouter::GetTsRouterThread();
	const auto* Client = FServerBroadcastClientsData::Get().ServerBroadcastClients.Find(PlayerId);
	if (!Router || !Client) return;
	FTsRepRouterRoute Route;
	Route.DSPort = FTsRep::Cache().DSPort; Route.DSInstance = Router->GetInstanceId();
	Route.PlayerId = PlayerId; Route.PrimarySessionToken = PrimaryToken;
	Route.EndpointGeneration = Generation; Route.WireSessionId = WireSession;
	Route.Endpoint = (*Client)->GetEndpoint();
	if (!Route.IsValid()) return;
	FTsRepWriter Message;
	TsRepRouterProtocol::WriteRoute(Message, Route);
	const uint8 Priority = HIGH_PRIORITY;
	Message << Priority;
	Message.CopyFrom(Ack.GetData(), Ack.GetDataSize());
	Router->PushUniversalDataToLord(MakeUnique<FServerSideUniversalData>(
		RouterTransfer_ClientMessage, Route.DSPort, FNetworkGUID(), Message.GetData(), Message.GetDataSize()));
}

void FTsRepRunnable::ReadMessageFromClient(
	FTsRepReader& TsRepReader,
	const FTsRepEndpointKey& SourceEndpoint,
	const uint64 WireSessionId,
	const bool bHasWireSession,
	const uint64 AcceptanceDatagramHash)
{
	IS_TS_REP_THREAD();
	// Ignore DSPort. sizeof(uint16)
	uint16 DSPort;
	TsRepReader << DSPort;
	// Protocol v2 always carries this byte; the CVar controls validation only.
	uint8 WaterMark = 0;
	TsRepReader << WaterMark;
	uint8 OutClientMsgType;
	TsRepReader << OutClientMsgType;
	uint16 OutServerPort;
	TsRepReader << OutServerPort;
	PLAYER_UNIQUE_TYPE OutUniquePlayerId = 0;
	TsRepReader << OutUniquePlayerId;
	if (OutUniquePlayerId == 0 || TsRepReader.HasReadError())
	{
		return;
	}
	const auto ClientMsgType = static_cast<EClientSendMessageType>(OutClientMsgType);
	const FServerBroadcastClientsData& BroadcastClients = FServerBroadcastClientsData::Get();
	const bool bKnownClient = BroadcastClients.Contains(OutUniquePlayerId);
	uint64 ActivePrimarySessionToken = 0;
	const bool bHasActivePrimarySession =
		FTsRep::Cache().GetActivePrimarySessionToken(
			OutUniquePlayerId, ActivePrimarySessionToken);
	const uint64 InstalledEndpointGeneration =
		BroadcastClients.GetEndpointGeneration(OutUniquePlayerId);
	const FDeferredEndpointPublication* PendingEndpointPublication =
		DeferredEndpointPublications.Find(OutUniquePlayerId);
	const bool bDeferredEndpointRoute = PendingEndpointPublication && bHasActivePrimarySession &&
		bHasWireSession && WireSessionId != 0 &&
		PendingEndpointPublication->Endpoint == SourceEndpoint &&
		PendingEndpointPublication->PrimarySessionToken == ActivePrimarySessionToken &&
		PendingEndpointPublication->WireSessionId == WireSessionId &&
		PendingEndpointPublication->AdmissionGeneration != InstalledEndpointGeneration;
	if (bDeferredEndpointRoute && ClientMsgType != Msg_Port)
	{
		// The proof was consumed, but the new route is waiting for the old route's
		// in-flight RPC permits to drain. Do not classify the packet as an unknown
		// endpoint or execute it against the predecessor route; reliable callers
		// will retry after the deferred accept is published.
		return;
	}
	bool bEndpointAuthenticated = bHasActivePrimarySession &&
		BroadcastClients.OwnsEndpoint(SourceEndpoint, OutUniquePlayerId) &&
		BroadcastClients.OwnsRoute(
			OutUniquePlayerId,
			InstalledEndpointGeneration,
			ActivePrimarySessionToken) &&
		IsEndpointRouteActive(
			OutUniquePlayerId,
			InstalledEndpointGeneration,
			ActivePrimarySessionToken);
	uint64 ExpectedWireSessionId = 0;
	const TSharedRef<FPortValidationAdmissionRuntime, ESPMode::ThreadSafe> AdmissionRuntime =
		GetPortValidationAdmissionRuntime();
	bool bPendingChallenge = false;
	if (ClientMsgType == Msg_HandShake)
	{
		FScopeLock Lock(&AdmissionRuntime->Mutex);
		bPendingChallenge = AdmissionRuntime->State.HasPendingChallenge(
			OutUniquePlayerId,
			SourceEndpoint,
			bHasActivePrimarySession ? ActivePrimarySessionToken : 0,
			FPlatformTime::Seconds());
	}
	const bool bWireSessionMatches = !bPendingChallenge && bHasWireSession && WireSessionId != 0 &&
		FTsRep::Cache().TryGetActiveEndpointWireSessionId(
			OutUniquePlayerId,
			InstalledEndpointGeneration,
			ActivePrimarySessionToken,
			ExpectedWireSessionId) &&
		WireSessionId == ExpectedWireSessionId;
	if (!TsRepWireCompat::CanDispatchClientMessage(
		ClientMsgType,
		bKnownClient,
		bEndpointAuthenticated,
		bPendingChallenge,
		bHasWireSession,
		bWireSessionMatches))
	{
#if WITH_DEV_AUTOMATION_TESTS
		if (bKnownClient && bHasActivePrimarySession && bHasWireSession && WireSessionId != 0 &&
			ExpectedWireSessionId != 0 && WireSessionId != ExpectedWireSessionId &&
			ClientMsgType != Msg_Port && ClientMsgType != Msg_HandShake &&
			FParse::Param(FCommandLine::Get(), TEXT("TsRepIPv6Acceptance")))
		{
			UE_LOG(LogTsRepThread, Display,
				TEXT("TsRep.Acceptance.StaleWireReject player=%llu observed_wire=%llu active_wire=%llu ds_port=%u endpoint_authenticated=%d datagram_hash=%llu"),
				OutUniquePlayerId, WireSessionId, ExpectedWireSessionId, FTsRep::Cache().DSPort,
				bEndpointAuthenticated, AcceptanceDatagramHash);
		}
#endif
		// This socket is public. Aggregate the warning so spoofed datagrams cannot turn the
		// rejection path itself into a logging/stack-formatting denial of service.
		static FCriticalSection UnknownClientDropLogMutex;
		FScopeLock DropLogLock(&UnknownClientDropLogMutex);
		static uint64 DroppedUnknownClientMessages = 0;
		static double LastUnknownClientDropLogSeconds = 0.0;
		++DroppedUnknownClientMessages;
		const double NowSeconds = FPlatformTime::Seconds();
		if (LastUnknownClientDropLogSeconds == 0.0 ||
			NowSeconds - LastUnknownClientDropLogSeconds >= 60.0)
		{
			UE_LOG(LogTsRepThread, Warning,
				TEXT("%s Dropped %llu message(s) from an unknown or unauthenticated client endpoint; latest type[%u] source[%s], claimed primary port[%u]."),
				*ThreadName,
				DroppedUnknownClientMessages,
				OutClientMsgType,
				*SourceEndpoint.ToString(),
				OutServerPort);
			DroppedUnknownClientMessages = 0;
			LastUnknownClientDropLogSeconds = NowSeconds;
		}
		return;
	}

	// Msg_Port and Msg_HandShake are both handshake messages that may be sent
	// before the client has reliably learned this DS instance's watermark (the
	// watermark is delivered on the main socket via the nonce-correlated challenge frame, while these
	// handshake frames travel on the secondary channel and can win the race).
	// Rejecting them on a watermark mismatch stalls the handshake silently. They
	// are exempted; every other message type must carry the correct watermark.
	if (GIsWaterMarkEnabled &&
		ClientMsgType != Msg_Port &&
		ClientMsgType != Msg_HandShake &&
		WaterMark != FTsRep::Cache().ServerWatermark)
	{
		SendWatermarkMismatchError(
			SourceEndpoint, OutServerPort, WaterMark, WireSessionId, OutUniquePlayerId);
		return;
	}

	const auto CommonPendingDataType = static_cast<ECommonPendingDataType>(ClientMsgType);
	bool bReceivedValidMessage = true;
	switch (ClientMsgType)
	{
	case Msg_ObjResyncRequest:
		{
			uint32 RequestId = 0;
			TsRepReader << RequestId;
			if (TsRepReader.HasReadError() || TsRepReader.GetSizeLeft() != 0 || !RequestId) return;
			ServerHandleObjResyncRequest(OutUniquePlayerId, InstalledEndpointGeneration,
				ActivePrimarySessionToken, WireSessionId, RequestId, FPlatformTime::Seconds());
		}
		break;
	case Msg_Port:
		{
			SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickReceivedMessage4_2_4)
			uint16 OutClientCode;
			TsRepReader << OutClientCode; // Deprecated advertised port; the observed source port is authoritative.
			(void)OutClientCode;
			uint64 ClientRequestNonce = 0;
			TsRepReader << ClientRequestNonce;
			FGuid EndpointBootstrapSecret;
			TsRepReader << EndpointBootstrapSecret;
			uint32 ClientProtocolVersion = 0;
			uint64 ClientFeatureBits = 0;
			TsRepReader << ClientProtocolVersion;
			TsRepReader << ClientFeatureBits;
			// Msg_Port is only a challenge request. The observed source endpoint remains untrusted until
			// this client echoes a one-time challenge delivered over its primary UNetConnection.
			// The endpoint arrives as a canonical family-neutral key, so the unspecified, broadcast,
			// multicast and zero-port rejections are all owned by FTsRepEndpointKey::IsValid. The old
			// TryParseIPv4(FromIp) re-parse could not represent an IPv6 source at all.
			if (DSPort != FTsRep::Cache().ServerDSPort ||
				!SourceEndpoint.IsValid(/*bAllowLoopback=*/true) ||
				ClientRequestNonce == 0 ||
				!EndpointBootstrapSecret.IsValid() ||
				!TsRepWireCompat::IsCompatibleProtocol(
					ClientProtocolVersion, ClientFeatureBits) ||
				TsRepReader.HasReadError() || TsRepReader.GetSizeLeft() != 0)
			{
				INC_DWORD_STAT(STAT_TsRepThread_PortValidationInvalidDrops);
				return;
			}

			const double NowSeconds = FPlatformTime::Seconds();
			const double AdmissionLifetimeSeconds = FMath::Max(
				static_cast<double>(FMath::Max(GPortValidationStaleAttemptSeconds, 1.0f)),
				static_cast<double>(FMath::Max(GConnectionValidationTimeoutSeconds, 0.0f)) + 1.0);
			const int32 MaxOutstanding = FMath::Clamp(
				GPortValidationMaxOutstanding,
				1,
				TsRepHandshakeAdmission::DefaultMaxOutstanding);
			const int32 MaxOutstandingPerSource = FMath::Clamp(
				GPortValidationMaxOutstandingPerSource, 1, MaxOutstanding);
			if (!bHasActivePrimarySession ||
				!FTsRep::Cache().ValidateEndpointBootstrapSecret(
					OutUniquePlayerId,
					ActivePrimarySessionToken,
					EndpointBootstrapSecret))
			{
				INC_DWORD_STAT(STAT_TsRepThread_PortValidationInvalidDrops);
				return;
			}
			FGuid Challenge;
			uint64 AdmissionGeneration = 0;
			TsRepHandshakeAdmission::FHandle AdmissionHandle;
			TsRepHandshakeAdmission::FRetryState RetryState;
			int32 ExpiredCount = 0;
			int32 Outstanding = 0;
			TsRepHandshakeAdmission::EResult AdmissionResult;
			{
				FScopeLock Lock(&AdmissionRuntime->Mutex);
				AdmissionResult = AdmissionRuntime->State.TryAdmit(
					OutUniquePlayerId,
					SourceEndpoint.GetAddressOnly(),
					SourceEndpoint,
					ActivePrimarySessionToken,
					ClientRequestNonce,
					NowSeconds,
					AdmissionLifetimeSeconds,
					MaxOutstanding,
					MaxOutstandingPerSource,
					AdmissionGeneration,
					&ExpiredCount,
					&RetryState);
				if (AdmissionResult == TsRepHandshakeAdmission::EResult::Admitted)
				{
					do
					{
						Challenge = FGuid::NewGuid();
					}
					while (!Challenge.IsValid());
					AdmissionHandle = {
						OutUniquePlayerId,
						SourceEndpoint,
						ClientRequestNonce,
						AdmissionGeneration,
						ActivePrimarySessionToken};
				}
				if (AdmissionResult == TsRepHandshakeAdmission::EResult::Admitted &&
					!AdmissionRuntime->State.BindChallenge(
						AdmissionHandle,
						Challenge,
						ClientFeatureBits))
				{
					AdmissionRuntime->State.Release(
						AdmissionHandle, NowSeconds, 0.0);
					AdmissionResult = TsRepHandshakeAdmission::EResult::Duplicate;
					AdmissionGeneration = 0;
				}
				Outstanding = AdmissionRuntime->State.Num();
			}
			RecordPortValidationAdmissionResult(
				AdmissionRuntime, AdmissionResult, Outstanding, ExpiredCount, NowSeconds);
			if (AdmissionResult != TsRepHandshakeAdmission::EResult::Admitted)
			{
				if (AdmissionResult == TsRepHandshakeAdmission::EResult::Duplicate &&
					RetryState.HasResendableChallenge(NowSeconds))
				{
					AsyncTask(ENamedThreads::GameThread,
						[AdmissionRuntime, RetryState, SourceEndpoint]()
						{
							if (!FTsRep::Cache().IsPrimarySessionActive(
								RetryState.Handle.ClientKey,
								RetryState.Handle.PrimarySessionToken))
							{
								return;
							}
							FScopeLock Lock(&AdmissionRuntime->Mutex);
							TsRepHandshakeAdmission::TryExecuteChallengeRetry(
								AdmissionRuntime->State,
								RetryState,
								FPlatformTime::Seconds(),
								[&RetryState, SourceEndpoint, AdmissionRuntime]()
								{
									const bool bRetried = SendValidPortToClientOnGameThread(
										RetryState.Handle.ClientKey,
										SourceEndpoint.Port,
										RetryState.Handle.RequestNonce,
										RetryState.Challenge,
										RetryState.Handle.PrimarySessionToken);
									if (bRetried)
									{
										AdmissionRuntime->State.RefreshChallengeLease(
											RetryState,
											FPlatformTime::Seconds(),
											FMath::Max(1.0f, GConnectionValidationTimeoutSeconds));
									}
#if !UE_BUILD_SHIPPING
									if (bRetried &&
										FParse::Param(FCommandLine::Get(), TEXT("TsRepIPv6Acceptance")) &&
										FParse::Param(FCommandLine::Get(), TEXT("TsRepAcceptanceDropFirstPrimaryChallenge")))
									{
										UE_LOG(LogTsRepThread, Display,
											TEXT("TsRep.Acceptance.PrimaryChallengeRetry player=%llu primary=%llu nonce=%llu generation=%llu"),
											RetryState.Handle.ClientKey,
											RetryState.Handle.PrimarySessionToken,
											RetryState.Handle.RequestNonce,
											RetryState.Handle.Generation);
									}
#else
									(void)bRetried;
#endif
								});
						});
				}
				return;
			}

			AsyncTask(ENamedThreads::GameThread,
				[AdmissionRuntime, AdmissionHandle, SourceEndpoint, Challenge]()
				{
					if (!IsCurrentAdmission(AdmissionRuntime, AdmissionHandle))
					{
						return;
					}
					// Wall-clock start of this validation, shared with the early-abort predicate below.
					const TSharedPtr<double> ValidationStartSeconds = MakeShared<double>(FPlatformTime::Seconds());
					FConditionTask* ValidationTask = FTsRep::Task().AddConditionTask(
						[AdmissionRuntime, AdmissionHandle]()
						{
							return IsCurrentAdmission(
								AdmissionRuntime, AdmissionHandle) &&
								FindGameNetConnectionForPlayerOnGameThread(
									AdmissionHandle.ClientKey,
									AdmissionHandle.PrimarySessionToken) != nullptr;
						},
						[AdmissionRuntime, AdmissionHandle, SourceEndpoint, Challenge]()
						{
							WithCurrentAdmission(
								AdmissionRuntime,
								AdmissionHandle,
								[AdmissionRuntime, AdmissionHandle, SourceEndpoint, Challenge]()
								{
									bool bChallengeSent = false;
#if !UE_BUILD_SHIPPING
									// Model a primary-path datagram loss after admission, not a send failure:
									// MarkChallengeSent must retain this exact challenge/generation so the
									// client's next identical Msg_Port can recover through the real retry path.
									static bool bDroppedFirstPrimaryChallenge = false; // Game thread only.
									if (!bDroppedFirstPrimaryChallenge &&
										FParse::Param(FCommandLine::Get(), TEXT("TsRepIPv6Acceptance")) &&
										FParse::Param(FCommandLine::Get(), TEXT("TsRepAcceptanceDropFirstPrimaryChallenge")) &&
										FindGameNetConnectionForPlayerOnGameThread(
											AdmissionHandle.ClientKey, AdmissionHandle.PrimarySessionToken))
									{
										bDroppedFirstPrimaryChallenge = true;
										bChallengeSent = true;
										UE_LOG(LogTsRepThread, Display,
											TEXT("TsRep.Acceptance.PrimaryChallengeDrop player=%llu primary=%llu nonce=%llu generation=%llu"),
											AdmissionHandle.ClientKey,
											AdmissionHandle.PrimarySessionToken,
											AdmissionHandle.RequestNonce,
											AdmissionHandle.Generation);
									}
									else
#endif
									{
										bChallengeSent = SendValidPortToClientOnGameThread(
											AdmissionHandle.ClientKey,
											SourceEndpoint.Port,
											AdmissionHandle.RequestNonce,
											Challenge,
											AdmissionHandle.PrimarySessionToken);
									}
									const double ChallengeSentAtSeconds = FPlatformTime::Seconds();
									if (bChallengeSent &&
										AdmissionRuntime->State.MarkChallengeSent(
											AdmissionHandle,
											Challenge,
											ChallengeSentAtSeconds,
											FMath::Max(1.0f, GConnectionValidationTimeoutSeconds)))
									{
										AdmissionRuntime->State.Release(
											AdmissionHandle,
											ChallengeSentAtSeconds,
											FMath::Max(0.0f, GPortValidationRetryCooldownSeconds));
									}
									else
									{
										AdmissionRuntime->State.Release(
											AdmissionHandle,
											FPlatformTime::Seconds(),
											0.0);
									}
									SET_DWORD_STAT(
										STAT_TsRepThread_PortValidationOutstanding,
										AdmissionRuntime->State.Num());
								});
						},
						[AdmissionRuntime, AdmissionHandle]()
						{
							ReleaseAdmission(
								AdmissionRuntime,
								AdmissionHandle,
								GPortValidationRetryCooldownSeconds);
						}
#if !UE_BUILD_SHIPPING
						, FString::Printf(TEXT("FTsRepRunnable::ReadMessageFromClient_Msg_Port_PlayerUniqueId_%llu"), AdmissionHandle.ClientKey)
#endif
						, GConnectionValidationTimeoutFrames);

					if (ValidationTask)
					{
						ValidationTask->ShouldAbortFunc =
							[AdmissionRuntime, AdmissionHandle,
								ValidationStartSeconds]() -> bool
						{
							return !IsCurrentAdmission(
								AdmissionRuntime, AdmissionHandle) ||
								(FPlatformTime::Seconds() - *ValidationStartSeconds) >=
								GConnectionValidationTimeoutSeconds;
						};
					}
					else
					{
						ReleaseAdmission(
							AdmissionRuntime,
							AdmissionHandle,
							0.0);
					}
				});
		}
		break;
	case Msg_HandShake:
		{
			FGuid Challenge;
			TsRepReader << Challenge;
			if (TsRepReader.HasReadError())
			{
				bReceivedValidMessage = false;
				break;
			}

			uint64 AdmissionGeneration = 0;
			uint64 PrimarySessionToken = 0;
			TsRepHandshakeAdmission::FHandle ConsumedAdmissionHandle;
			uint64 ProvenClientFeatureBits = 0;
			bool bConsumedChallenge = false;
			if (bPendingChallenge && bHasActivePrimarySession)
			{
				FScopeLock Lock(&AdmissionRuntime->Mutex);
				bConsumedChallenge = AdmissionRuntime->State.ConsumeChallenge(
					OutUniquePlayerId,
					SourceEndpoint,
					ActivePrimarySessionToken,
					WireSessionId,
					Challenge,
					FPlatformTime::Seconds(),
					ConsumedAdmissionHandle,
					&ProvenClientFeatureBits);
				if (bConsumedChallenge)
				{
					AdmissionGeneration = ConsumedAdmissionHandle.Generation;
					PrimarySessionToken = ConsumedAdmissionHandle.PrimarySessionToken;
					AdmissionRuntime->State.Release(
						ConsumedAdmissionHandle,
						FPlatformTime::Seconds(),
						FMath::Max(0.0f, GPortValidationRetryCooldownSeconds));
					SET_DWORD_STAT(
						STAT_TsRepThread_PortValidationOutstanding,
						AdmissionRuntime->State.Num());
				}
			}

			if (bConsumedChallenge)
			{
				const FServerBroadcastClientsData::EEndpointOwnership EndpointOwnership =
					BroadcastClients.GetEndpointOwnership(SourceEndpoint, OutUniquePlayerId);
				if (EndpointOwnership ==
					FServerBroadcastClientsData::EEndpointOwnership::OwnedByOtherClient ||
					!IsPrimarySessionActive(OutUniquePlayerId, PrimarySessionToken) ||
					!CreateClientSocket(
						SourceEndpoint,
						OutUniquePlayerId,
						AdmissionGeneration,
						PrimarySessionToken,
						ConsumedAdmissionHandle.RequestNonce,
						0, 0, ProvenClientFeatureBits))
				{
					INC_DWORD_STAT(STAT_TsRepThread_PortValidationInvalidDrops);
					bReceivedValidMessage = false;
					break;
				}
				if (const FDeferredEndpointPublication* Pending =
					DeferredEndpointPublications.Find(OutUniquePlayerId);
					Pending && Pending->AdmissionGeneration == AdmissionGeneration &&
					Pending->PrimarySessionToken == PrimarySessionToken &&
					Pending->WireSessionId == ConsumedAdmissionHandle.RequestNonce)
				{
					// The proof is consumed and retained. Accept/fanout belongs to
					// the continuation after the old route's RPCs finish.
					break;
				}
				bEndpointAuthenticated = true;
			}

			const TsRepWireCompat::EEndpointProofAction ProofAction =
				TsRepWireCompat::ClassifyEndpointProof(
					bConsumedChallenge, bEndpointAuthenticated, bWireSessionMatches);
			if (ProofAction == TsRepWireCompat::EEndpointProofAction::Reject)
			{
				INC_DWORD_STAT(STAT_TsRepThread_PortValidationInvalidDrops);
				bReceivedValidMessage = false;
				break;
			}
			if (ProofAction == TsRepWireCompat::EEndpointProofAction::DuplicateNoOp)
			{
				// A retry after the original proof was accepted is a no-op. Re-enqueuing
				// AcceptConnection would repeat the post-accept fanout and mutate its
				// handshake timestamp even though no route or receipt owner changed.
#if WITH_DEV_AUTOMATION_TESTS
				if (FParse::Param(FCommandLine::Get(), TEXT("TsRepIPv6Acceptance")))
				{
					UE_LOG(LogTsRepThread, Display,
						TEXT("TsRep.Acceptance.ProofDuplicateNoOp player=%llu wire=%llu ds_port=%u"),
						OutUniquePlayerId, WireSessionId, FTsRep::Cache().DSPort);
				}
#endif
				break;
			}
			// A fresh proof always publishes its admission generation, even when the endpoint did not
			// change. This binds the route to the primary session that received this exact challenge.
			if (bEndpointAuthenticated)
			{
				AdmissionGeneration = BroadcastClients.GetEndpointGeneration(OutUniquePlayerId);
				PrimarySessionToken = BroadcastClients.GetPrimarySessionToken(OutUniquePlayerId);
			}
			if (AdmissionGeneration == 0 || PrimarySessionToken == 0)
			{
				INC_DWORD_STAT(STAT_TsRepThread_PortValidationInvalidDrops);
				bReceivedValidMessage = false;
				break;
			}
#if WITH_DEV_AUTOMATION_TESTS
			if (FParse::Param(FCommandLine::Get(), TEXT("TsRepIPv6Acceptance")))
			{
			UE_LOG(LogTsRepThread, Display,
					TEXT("TsRep.Acceptance.ProofAcceptFanout player=%llu wire=%llu ds_port=%u generation=%llu"),
					OutUniquePlayerId, WireSessionId, FTsRep::Cache().DSPort, AdmissionGeneration);
			}
#endif
			PushCommonPendingDataWith3Params(
				CommonPendingDataType,
				OutUniquePlayerId,
				AdmissionGeneration,
				PrimarySessionToken);
		}
		break;
	case Msg_RawDataPacketIDMissingCheck:
		{
			if (GIsSecurityCheckEnabled && !FServerBroadcastClientsData::Get().Contains(OutUniquePlayerId))
			{
				bReceivedValidMessage = false;
				FString Ip;
				uint16 Port;
				FTsRepUtils::GetIPAndPortFromUniqueNumber(OutUniquePlayerId, Ip, Port);
				UE_LOG(LogTsRepThread, Warning, TEXT("%s [RawData] Received RawDataPacketIDMissing from Player[%llu](%s:%u) but not found in ServerBroadcastClientsData."), *ThreadName, OutUniquePlayerId, *Ip, Port);
				check(IsTriggerEnabled(ERepFun_Main));
				ExecCommand(EServerExecCmdType::Exec_RequestUndoHandshake, 0, FString::Printf(TEXT("%llu"), OutUniquePlayerId));
				return;
			}
			HandleRawDataPacketIDMissingCheck(TsRepReader, OutUniquePlayerId);
		}
		break;
	case Msg_DividedPacketIDMissing:
		{
			if (GIsSecurityCheckEnabled && !FServerBroadcastClientsData::Get().Contains(OutUniquePlayerId))
			{
				bReceivedValidMessage = false;
				FString Ip;
				uint16 Port;
				FTsRepUtils::GetIPAndPortFromUniqueNumber(OutUniquePlayerId, Ip, Port);
				UE_LOG(LogTsRepThread, Warning, TEXT("%s [Divided-Packet] Received DividedPacketIDMissing from Player[%llu](%s:%u) but not found in ServerBroadcastClientsData."), *ThreadName, OutUniquePlayerId, *Ip, Port);
				break;
			}
			HandleDividedPacketIDMissing(TsRepReader, OutUniquePlayerId);
		}
		break;
	case Msg_DividedPacketIDAcked:
		{
			if (GIsSecurityCheckEnabled && !FServerBroadcastClientsData::Get().Contains(OutUniquePlayerId))
			{
				bReceivedValidMessage = false;
				FString Ip;
				uint16 Port;
				FTsRepUtils::GetIPAndPortFromUniqueNumber(OutUniquePlayerId, Ip, Port);
				UE_LOG(LogTsRepThread, Warning, TEXT("%s [Divided-Packet] Received Msg_DividedPacketIDAcked from Player[%llu](%s:%u) but not found in ServerBroadcastClientsData."), *ThreadName, OutUniquePlayerId, *Ip, Port);
				return;
			}
			HandleDividedPacketIDAcked(TsRepReader, OutUniquePlayerId);
		}
		break;
	case Msg_ClientReliabilityReport:
		{
			if (GIsSecurityCheckEnabled && !FServerBroadcastClientsData::Get().Contains(OutUniquePlayerId))
			{
				bReceivedValidMessage = false;
				FString Ip;
				uint16 Port;
				FTsRepUtils::GetIPAndPortFromUniqueNumber(OutUniquePlayerId, Ip, Port);
				UE_LOG(LogTsRepThread, Warning, TEXT("%s [Reliability] Received Msg_ClientReliabilityReport from Player[%llu](%s:%u) but not found in ServerBroadcastClientsData."), *ThreadName, OutUniquePlayerId, *Ip, Port);
				return;
			}
			HandleClientReliabilityReport(TsRepReader, OutUniquePlayerId);
		}
		break;
	case Msg_ObjSpecifyAck:
		{
			const auto* AckClient = FServerBroadcastClientsData::Get().ServerBroadcastClients.Find(OutUniquePlayerId);
			if (GIsSecurityCheckEnabled && !AckClient)
			{
				bReceivedValidMessage = false;
				FString Ip;
				uint16 Port;
				FTsRepUtils::GetIPAndPortFromUniqueNumber(OutUniquePlayerId, Ip, Port);
				UE_LOG(LogTsRepThread, Warning, TEXT("%s [ObjSpecifyAck] Received ObjSpecifyAck from Player[%llu](%s:%u) but not found in ServerBroadcastClientsData."), *ThreadName, OutUniquePlayerId, *Ip, Port);
				break;
			}
			SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickReceivedMessage4_2_7)
			uint16 OutClientCode;
			TsRepReader << OutClientCode;
			// Msg Ack will have extra data for ObjGUID.
			FNetworkGUID OutObjGUID;
			TsRepReader << OutObjGUID;
			bool bAckSent = false;
			if (OutObjGUID.IsValid())
			{
				if (FObjGUIDCacheData::Get().Contains(OutObjGUID))
				{
					// Main already knows the player's worker shard. Avoid forwarding
					// each initial field ACK through the shared variables worker.
					// The destination still checks the endpoint generation and token.
					const ETsRepFunType AckTarget = AckClient
						? GetTriggerTypeByUniqueId((*AckClient)->UniqueId) : ERepFun_Variables;
					PushCommonPendingDataWith5Params(
						CommonPendingDataType,
						FObjGUIDCacheData::Get()[OutObjGUID],
						OutUniquePlayerId,
						OutClientCode,
						InstalledEndpointGeneration,
						ActivePrimarySessionToken,
						AckTarget);
					bAckSent = true;
				}
			}
			if (!bAckSent)
			{
				STAT_ADDITION(InvalidObjAckedCount, 1)
				if (LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID(OutUniquePlayerId))
				{
					if (!OutObjGUID.IsValid())
					{
						UE_LOG(LogTsRepThread, Error, TEXT("%s [ObjSpecifyAck] Received invalid (zero) ObjGUID for property index[%d], client[%llu]."),
							*ThreadName, OutClientCode, OutUniquePlayerId);
					}
					else
					{
						// Object was destroyed or unregistered before the ack arrived -- expected race condition.
						UE_LOG(LogTsRepThread, Warning, TEXT("%s [ObjSpecifyAck] GUID [%s] not found in cache for property index[%d], client[%llu]. Object may have been destroyed before ack arrived."),
							*ThreadName, *OutObjGUID.ToString(), OutClientCode, OutUniquePlayerId);
					}
				}
			}
		}
		break;
	case Msg_GlobalAck:
		{
			if (GIsSecurityCheckEnabled && !FServerBroadcastClientsData::Get().Contains(OutUniquePlayerId))
			{
				bReceivedValidMessage = false;
				FString Ip;
				uint16 Port;
				FTsRepUtils::GetIPAndPortFromUniqueNumber(OutUniquePlayerId, Ip, Port);
				UE_LOG(LogTsRepThread, Warning, TEXT("%s [GlobalAck] Received GlobalAck from Player[%llu](%s:%u) but not found in ServerBroadcastClientsData."), *ThreadName, OutUniquePlayerId, *Ip, Port);
				break;
			}
			SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickReceivedMessage4_2_8)
			uint16 OutClientCode;
			TsRepReader << OutClientCode;
			PushCommonPendingDataWith4Params(
				CommonPendingDataType,
				OutUniquePlayerId,
				OutClientCode,
				InstalledEndpointGeneration,
				ActivePrimarySessionToken,
				ERepFun_Variables);
		}
		break;
	case Msg_PlayerSpecifyAck:
		{
			if (GIsSecurityCheckEnabled && !FServerBroadcastClientsData::Get().Contains(OutUniquePlayerId))
			{
				bReceivedValidMessage = false;
				FString Ip;
				uint16 Port;
				FTsRepUtils::GetIPAndPortFromUniqueNumber(OutUniquePlayerId, Ip, Port);
				UE_LOG(LogTsRepThread, Warning, TEXT("%s [PlayerSpecifyAck] Received PlayerSpecifyAck from Player[%llu](%s:%u) but not found in ServerBroadcastClientsData."), *ThreadName, OutUniquePlayerId, *Ip, Port);
				break;
			}
			SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickReceivedMessage4_2_9)
			uint16 OutClientCode;
			TsRepReader << OutClientCode;
			PushCommonPendingDataWith4Params(
				CommonPendingDataType,
				OutUniquePlayerId,
				OutClientCode,
				InstalledEndpointGeneration,
				ActivePrimarySessionToken,
				ERepFun_Variables);
		}
		break;
	case Msg_NetGUIDAck:
		{
			if (GIsSecurityCheckEnabled && !FServerBroadcastClientsData::Get().Contains(OutUniquePlayerId))
			{
				bReceivedValidMessage = false;
				FString Ip;
				uint16 Port;
				FTsRepUtils::GetIPAndPortFromUniqueNumber(OutUniquePlayerId, Ip, Port);
				UE_LOG(LogTsRepThread, Warning, TEXT("%s [NetGUIDAck] Received NetGUIDAck from Player[%llu](%s:%u) but not found in ServerBroadcastClientsData."), *ThreadName, OutUniquePlayerId, *Ip, Port);
				break;
			}
			SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickReceivedMessage4_2_10)
			uint16 OutDSPort;
			TsRepReader << OutDSPort;
			FNetworkGUID OutNetGUID;
			TsRepReader << OutNetGUID;
			// Drop acks from a player whose connection is gone. Clear() wipes the player on disconnect,
			// but a late/stale inbound ack can still arrive afterward; letting it reach ServerAcked
			// re-adds the player to a surviving (shared) NetGUID entry and leaves a permanent residual
			// in ClientTsRepNetGUID (the "not removed" debug-check error). The ack is meaningless once
			// the connection is gone — nothing is pending to mark acked. This runs regardless of
			// GIsSecurityCheckEnabled (that gate is opt-in and off by default).
			if (!FServerBroadcastClientsData::Get().Contains(OutUniquePlayerId))
			{
				break;
			}
			const bool bAckedTestMapping = IsActiveNetGUIDResendLimitTest(OutUniquePlayerId, OutDSPort, OutNetGUID);
			FTsRep::Instance().ClientTsRepNetGUID()->ServerAcked(OutDSPort, OutNetGUID, OutUniquePlayerId);
			if (bAckedTestMapping)
			{
				FinishNetGUIDResendLimitTest(false, TEXT("Synthetic mapping unexpectedly received an ACK."), true);
			}
			STAT_ADDITION(NetGUIDAckedCount, 1)
		}
		break;
	case Msg_NetGUIDNotAck:
		{
			if (GIsSecurityCheckEnabled && !FServerBroadcastClientsData::Get().Contains(OutUniquePlayerId))
			{
				bReceivedValidMessage = false;
				FString Ip;
				uint16 Port;
				FTsRepUtils::GetIPAndPortFromUniqueNumber(OutUniquePlayerId, Ip, Port);
				UE_LOG(LogTsRepThread, Warning, TEXT("%s [NetGUIDNotAck] Received NetGUIDNotAck from Player[%llu](%s:%u) but not found in ServerBroadcastClientsData."), *ThreadName, OutUniquePlayerId, *Ip, Port);
				break;
			}
			SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickReceivedMessage4_2_11)
			uint16 OutDSPort; // OutClientCode
			TsRepReader << OutDSPort;
			FNetworkGUID OutNetGUID;
			TsRepReader << OutNetGUID;
			UE_LOG(LogTsRepThread, Log,
				TEXT("[NetGUIDNotAck][Server] Received reliable resend request. Player[%llu] DSPort[%u] NetGUID[%llu] EndpointGeneration[%llu] PrimarySession[%llu]."),
				OutUniquePlayerId, OutDSPort, OutNetGUID.ObjectId,
				InstalledEndpointGeneration, ActivePrimarySessionToken);
			// We only need to marked as Not Acked,
			// Let the Engine handle Object NetGUID Replication.
			FTsRep::Instance().ClientTsRepNetGUID()->ServerNotAcked(OutDSPort, OutNetGUID, OutUniquePlayerId);
			bool bRepairedReverseIndex = false;
			if (auto ObjUniqueId = FObjGUIDCacheData::Get().ResolveObjUniqueIdForResend(OutNetGUID, bRepairedReverseIndex);
				ObjUniqueId > 0)
			{
				if (bRepairedReverseIndex)
				{
					UE_LOG(LogTsRepThread, Warning,
						TEXT("[NetGUIDNotAck] Repaired reverse index for resend. Player[%llu] DSPort[%u] NetGUID[%llu] ObjectId[%u]."),
						OutUniquePlayerId, OutDSPort, OutNetGUID.ObjectId, ObjUniqueId);
				}
				// FTsRep::Thread()[ERepFun_Variables]->ServerRemovePlayerObjRelevancy(OutUniquePlayerId, ObjUniqueId);
				FTsRep::Thread()[ERepFun_Variables]->ServerSavePlayerObjRelevancy(
					OutUniquePlayerId,
					ObjUniqueId,
					true,
					InstalledEndpointGeneration,
					ActivePrimarySessionToken);
				UE_LOG(LogTsRepThread, Log,
					TEXT("[NetGUIDNotAck][Server] Queued forced property resend. Player[%llu] DSPort[%u] NetGUID[%llu] ObjectID[%u] Object[%s] EndpointGeneration[%llu] PrimarySession[%llu]."),
					OutUniquePlayerId, OutDSPort, OutNetGUID.ObjectId, ObjUniqueId,
					*FObjGUIDCacheData::Get().GetObjName(ObjUniqueId),
					InstalledEndpointGeneration, ActivePrimarySessionToken);
			}
			else
			{
				UE_LOG(LogTsRepThread, Warning,
					TEXT("[NetGUIDNotAck] Cannot queue property resend: no unambiguous registered object. Player[%llu] DSPort[%u] NetGUID[%llu]."),
					OutUniquePlayerId, OutDSPort, OutNetGUID.ObjectId);
			}
			STAT_ADDITION(NetGUIDNotAckedCount, 1)
		}
		break;
	case Msg_ServerRPC:
	case Msg_ObjServerRPC:
		{
			if (GIsSecurityCheckEnabled && !FServerBroadcastClientsData::Get().Contains(OutUniquePlayerId))
			{
				bReceivedValidMessage = false;
				FString Ip;
				uint16 Port;
				FTsRepUtils::GetIPAndPortFromUniqueNumber(OutUniquePlayerId, Ip, Port);
				UE_LOG(LogTsRepThread, Warning, TEXT("%s [RPC] Received RPC from Player[%llu](%s:%u) but not found in ServerBroadcastClientsData."), *ThreadName, OutUniquePlayerId, *Ip, Port);
				break;
			}
			SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickReceivedMessage4_2_13)
			FNetworkGUID OutObjNetGUID;
			TsRepReader << OutObjNetGUID;
			uint16 OutMsgId;
			TsRepReader << OutMsgId;
			ETsRPCReliability OutReliability;
			TsRepReader << OutReliability;
			const bool bOutReliable = (OutReliability != ETsRPCReliability::Unreliable);
			REL_RPCID_TYPE RPCIDPendingAcked = 0;
			if (bOutReliable)
			{
				TsRepReader << RPCIDPendingAcked;
			}
			if (TsRepReader.HasReadError() || (bOutReliable && RPCIDPendingAcked == 0)) break;
			auto Acknowledge = [OutUniquePlayerId, OutClientMsgType, RPCIDPendingAcked,
				InstalledEndpointGeneration, ActivePrimarySessionToken](const uint16 AckMsgId)
			{
				if (!FTsRep::IsValid() || !FTsRep::Cache().IsEndpointRouteActive(
					OutUniquePlayerId, InstalledEndpointGeneration, ActivePrimarySessionToken)) return;
				FTsRepRunnable* Main = FTsRep::Thread()[ERepFun_Main];
				if (!Main) return;
				FTsRepWriter Ack;
				Ack << AckMsgId << RPCIDPendingAcked;
				// The callback runs on the game thread. Queue an immutable route-bound
				// ACK directly; PushRawData owns rep-thread-local state and would also
				// recapture a successor route after an endpoint replacement.
				Main->EnqueueClientSend(OutUniquePlayerId,
					OutClientMsgType == Msg_ServerRPC ? EServerRawDataType::DataType_ServerRPCAcked : EServerRawDataType::DataType_ObjServerRPCAcked,
					Ack.GetData(), Ack.GetDataSize(), HIGH_PRIORITY, NO_NEED_RETRY, false, 0,
					InstalledEndpointGeneration, ActivePrimarySessionToken, nullptr, 0);
			};
			TSharedPtr<FTsRepReliableRpcReceiver, ESPMode::ThreadSafe> Receipts;
			if (bOutReliable)
			{
				const auto* Client = BroadcastClients.ServerBroadcastClients.Find(OutUniquePlayerId);
				if (!Client) break;
				Receipts = (*Client)->ReliableRPCReceipts;
			}
			const int32 BufferDataSize = TsRepReader.GetSizeLeft();
			TArray<uint8> OutBuffer;
			void* NewBlock = TsRepReader.FetchData();
			OutBuffer.Append(static_cast<uint8*>(NewBlock), BufferDataSize);
			// Move buffer to avoid copying potentially large RPC data
			// The source endpoint was authenticated against this exact route above. Carry that route
			// through the game-thread hop: a same-id reconnect/rebind can otherwise replace the client
			// before this callback runs and let delayed work from the superseded session execute.
			const uint64 AuthenticatedEndpointGeneration = InstalledEndpointGeneration;
			const uint64 AuthenticatedPrimarySessionToken = ActivePrimarySessionToken;
			const TWeakPtr<FTsRepReliableRpcReceiver, ESPMode::ThreadSafe> WeakReceipts = Receipts;
			TFunction<void()> Dispatch = [OutUniquePlayerId, OutClientMsgType, OutObjNetGUID, OutMsgId, bOutReliable,
				RPCIDPendingAcked, AuthenticatedEndpointGeneration, AuthenticatedPrimarySessionToken,
				WeakReceipts, Acknowledge, OutBuffer = MoveTemp(OutBuffer)]() mutable
			{
				const auto Receipts = WeakReceipts.Pin();
				if (bOutReliable && !Receipts) return;
				auto Execute = [OutUniquePlayerId, OutClientMsgType, OutObjNetGUID, OutMsgId, bOutReliable,
						RPCIDPendingAcked, AuthenticatedEndpointGeneration,
						AuthenticatedPrimarySessionToken, Receipts, Acknowledge, Buffer = MoveTemp(OutBuffer)]() mutable
				{
					if (!FTsRep::IsValid() || !FTsRep::Cache().TryBeginRPCDispatch(
						OutUniquePlayerId,
						AuthenticatedEndpointGeneration,
						AuthenticatedPrimarySessionToken))
					{
						if (Receipts) Receipts->Complete(RPCIDPendingAcked, false);
						return;
					}
					// Publication quiesces this route under the lifecycle mutex and
					// waits for this permit to drain. Gameplay runs with no mutex held.
					ON_SCOPE_EXIT
					{
						if (FTsRep::IsValid())
						{
							FTsRep::Cache().EndRPCDispatch(
								OutUniquePlayerId,
								AuthenticatedEndpointGeneration,
								AuthenticatedPrimarySessionToken);
						}
					};
					bool bSuccess = false;
					if (OutClientMsgType == Msg_ServerRPC)
					{
						ITsRepExecObject* Target = GetReplicationGameInstance();
						bSuccess = Target && Target->ExecuteRPC(OutObjNetGUID, OutMsgId, Buffer);
					}
					else
					{
						check(OutClientMsgType == Msg_ObjServerRPC)
						FNetworkGUID OutObjGUID;
						const ETsRPCDataType ObjServerRPCType = FTsRPCTypeHelper_SelectCompactTier(TsRPC_ObjServer, OutObjNetGUID.ObjectId);
						const EServerRawDataType ObjServerRawType = FTsRPCTypeHelper_ToServerRawDataType(ObjServerRPCType, ETsRPCReliability::Unreliable);
						if (bOutReliable)
						{
							// The payload contains the same compact RPC frame that the client
							// wrapped in the public message.  Parse only its header here so a
							// not-yet-published target can be retried on the game thread while
							// the receiver keeps this RPC receipt in Pending state.
							FNetworkGUID DeferredObjectGuid;
							uint16 DeferredMsgId = 0;
							TArray<uint8> DeferredPayload;
							if (FTsRepRPCArchive::SerializeFromRawData(
								Buffer.GetData(), Buffer.Num(), ObjServerRawType,
								DeferredMsgId, DeferredPayload, DeferredObjectGuid) &&
								!IsDeferredIncomingObjRPCReady(DeferredObjectGuid, DeferredMsgId))
							{
								const int32 DeferredPayloadBytes = Buffer.Num();
								if (DeferredIncomingObjRPCCount >= DeferredIncomingObjRPCMaxCount ||
									DeferredIncomingObjRPCBytes + DeferredPayloadBytes > DeferredIncomingObjRPCMaxBytes)
								{
									UE_LOG(LogTsRepThread, Warning,
										TEXT("[RPC Deferred] Queue limit reached; completing unresolved RPC as failed Player[%llu] Obj[%llu] MsgId[%u] RPCID[%u] Count[%d] Bytes[%lld]."),
										OutUniquePlayerId, DeferredObjectGuid.ObjectId, DeferredMsgId, RPCIDPendingAcked,
										DeferredIncomingObjRPCCount, DeferredIncomingObjRPCBytes);
								}
								else
								{
									TSharedRef<FDeferredIncomingObjServerRPC, ESPMode::ThreadSafe> Deferred =
										MakeShared<FDeferredIncomingObjServerRPC, ESPMode::ThreadSafe>();
									Deferred->PlayerUniqueId = OutUniquePlayerId;
									Deferred->ClientMsgType = static_cast<EClientSendMessageType>(OutClientMsgType);
									Deferred->RawDataType = ObjServerRawType;
									Deferred->ObjectGuid = DeferredObjectGuid;
									Deferred->MsgId = DeferredMsgId;
									Deferred->AckMsgId = OutMsgId;
									Deferred->RPCId = RPCIDPendingAcked;
									Deferred->EndpointGeneration = AuthenticatedEndpointGeneration;
									Deferred->PrimarySessionToken = AuthenticatedPrimarySessionToken;
									Deferred->Receipts = Receipts;
									Deferred->Acknowledge = Acknowledge;
									Deferred->Buffer = MoveTemp(Buffer);
									Deferred->BufferedBytes = DeferredPayloadBytes;
									Deferred->FirstQueuedSeconds = FPlatformTime::Seconds();
									++DeferredIncomingObjRPCCount;
									DeferredIncomingObjRPCBytes += DeferredPayloadBytes;
									UE_LOG(LogTsRepThread, Log,
										TEXT("[RPC Deferred] Reliable object RPC delayed until target is ready Player[%llu] Obj[%llu] MsgId[%u] AckMsgId[%u] RPCID[%u]."),
										Deferred->PlayerUniqueId, Deferred->ObjectGuid.ObjectId,
										Deferred->MsgId, Deferred->AckMsgId, Deferred->RPCId);
									ScheduleDeferredIncomingObjRPC(Deferred);
									return;
								}
							}
						}
						FString IgnoredDebugInfo;
						// Parse success is not execution: unresolved/not-yet-ready objects must
						// remain retryable instead of receiving a false successful ACK.
						FTsRepRPCArchive::SerializeToObject(Buffer.GetData(), Buffer.Num(), ObjServerRawType,
							OutObjGUID, IgnoredDebugInfo, false, bOutReliable, &bSuccess);
					}
					if (Receipts)
					{
						Receipts->Complete(RPCIDPendingAcked, bSuccess);
						if (bSuccess)
						{
							Acknowledge(OutMsgId);
						}
						else if (bOutReliable)
						{
							// The server-side anchor for the client's "terminal reliable RPC failure for
							// ID[n]". Without this line a withheld ACK is invisible: the client names an
							// RPCID that appears nowhere in this log, and the reason (unresolved target,
							// bad layout index, wrong direction) is only logged by TsRepRPCArchive.
							// Throttled globally rather than per RPC so a storm cannot flood the log.
							static double LastNoAckLogSeconds = 0.0;
							static int32 NoAckSuppressed = 0;
							const double NowSeconds = FPlatformTime::Seconds();
							if (NowSeconds - LastNoAckLogSeconds >= 60.0)
							{
								UE_LOG(LogTsRepThread, Warning,
									TEXT("[RPC Reject] Reliable object RPC NOT executed; NO ACK sent. Player[%llu] RPCID[%u] MsgId[%u] ObjGUID[%llu] Suppressed[%d]."),
									OutUniquePlayerId, RPCIDPendingAcked, OutMsgId, OutObjNetGUID.ObjectId, NoAckSuppressed);
								LastNoAckLogSeconds = NowSeconds;
								NoAckSuppressed = 0;
							}
							else
							{
								++NoAckSuppressed;
							}
						}
					}
				};
				if (IsInGameThread()) Execute();
				else AsyncTask(ENamedThreads::GameThread, MoveTemp(Execute));
			};
			if (Receipts)
			{
				// Begin and payload retention are one locked admission; completion cannot
				// race a second Store operation and strand the next executable ID.
				const auto Admission = Receipts->Begin(RPCIDPendingAcked, BufferDataSize, MoveTemp(Dispatch));
				if (Admission == FTsRepReliableRpcReceiver::EAdmission::Executed) Acknowledge(OutMsgId);
				else if (Admission == FTsRepReliableRpcReceiver::EAdmission::Execute)
				{
#if UE_BUILD_DEVELOPMENT
					TraceWorkerPath(EWorkerTracePath::RpcReceived, OutUniquePlayerId);
#endif
					Dispatch();
				}
			}
			else
			{
#if UE_BUILD_DEVELOPMENT
				TraceWorkerPath(EWorkerTracePath::RpcReceived, OutUniquePlayerId);
#endif
				Dispatch();
			}
			FMemory::Free(NewBlock);
		}
		break;
	default: bReceivedValidMessage = false; break;
	}
	if (bReceivedValidMessage && bEndpointAuthenticated && IsTriggerEnabled(ERepFun_Connections))
	{
		// Direct update on Main instead of queuing C_ServerBroadcastClientsUpdateLastActiveTimeSeconds.
		// This recv path is Main-only (only Main owns ServerReceivedSocket) and liveness lives on
		// Main's own FServerBroadcastClientsData singleton, so the queue hop was pure indirection.
		// Queuing it per-packet flooded Main's PendingCommonPendingDataList (~90% of the drain under a
		// storm; measured depthPeak 210k, control-cmd queue-wait up to 112s) and starved the
		// C_ServerBroadcastClientsRemove cleanup. Updating inline costs no queue slot and is fresher.
		FServerBroadcastClientsData::Get().UpdateLastActiveTimeSeconds(OutUniquePlayerId);
	}
}

// Iterate through all Object from Other DS,
// Send DeNetGUID to remove Objects from Local DS.
void FTsRepRunnable::DoDeNetGUIDByDSPort(const uint16 OutDeadDSPort)
{
	if (!IsTriggerEnabled(ERepFun_Connections)) return;

	for (const auto InPlayerUniqueId : FServerBroadcastClientsData::Get().GetValidKeys())
	{
		PushDeNetGUIDData(OutDeadDSPort, FTsRep::Cache().AnyNetGUID, InPlayerUniqueId);
	}
	FTsRep::Instance().ClientTsRepNetGUID()->ServerNotAcked(OutDeadDSPort);
}

// First Client: create a Socket to Communicate with the Server(to finish Handshake process, also use for Ack), with a fix Port,
// Server: also create a Socket with that fix Port.
// 4 steps to finish Handshake between Client / Server.
// Port => Hello => Handshake => Accept.
// Client: 1.Generate Port, send it to the server, create a Listen Socket for the Server,
// Server: 1.Received Port, Create Broadcast Socket for this Client, Async Send Hello(255) to The client, also check for respond,
// Client: 2.Received Hello(255) from the server, respond Handshake,
// Server: 2.Received Handshake from the Client, Accept Client(marked handshake complete)
void FTsRepRunnable::DrainDeferredEndpointPublications()
{
	IS_TS_REP_THREAD()
	if (DeferredEndpointPublications.IsEmpty()) return;

	TArray<FDeferredEndpointPublication> Ready;
	for (auto It = DeferredEndpointPublications.CreateIterator(); It; ++It)
	{
		const FDeferredEndpointPublication Candidate = It.Value();
		const FTsRepCache::ERPCPublicationGate Gate =
			FTsRep::Cache().PrepareEndpointRoutePublication(
				Candidate.PlayerId, Candidate.PrimarySessionToken,
				Candidate.AdmissionGeneration, Candidate.PreviousGeneration,
				Candidate.PreviousPrimarySessionToken);
		if (Gate == FTsRepCache::ERPCPublicationGate::Deferred)
		{
			continue;
		}
		It.RemoveCurrent();
		if (Gate == FTsRepCache::ERPCPublicationGate::Ready)
		{
			Ready.Add(Candidate);
		}
		else
		{
			FTsRep::Cache().CancelEndpointRoutePublication(
				Candidate.PlayerId, Candidate.PreviousGeneration,
				Candidate.PreviousPrimarySessionToken);
		}
	}
	for (const FDeferredEndpointPublication& Candidate : Ready)
	{
		if (CreateClientSocket(
			Candidate.Endpoint, Candidate.PlayerId, Candidate.AdmissionGeneration,
			Candidate.PrimarySessionToken, Candidate.WireSessionId,
			Candidate.PreviousGeneration, Candidate.PreviousPrimarySessionToken,
			Candidate.ClientFeatureBits))
		{
			// A lifecycle race may retain the same proof again; only a locally
			// installed route may fan out the accept command.
			if (!DeferredEndpointPublications.Contains(Candidate.PlayerId))
			{
#if WITH_DEV_AUTOMATION_TESTS
				if (FParse::Param(FCommandLine::Get(), TEXT("TsRepIPv6Acceptance")))
				{
					UE_LOG(LogTsRepThread, Display,
						TEXT("TsRep.Acceptance.ProofAcceptFanout player=%llu wire=%llu ds_port=%u generation=%llu"),
						Candidate.PlayerId, Candidate.WireSessionId,
						FTsRep::Cache().DSPort, Candidate.AdmissionGeneration);
				}
#endif
				PushCommonPendingDataWith3Params(
					CMsg_HandShake, Candidate.PlayerId,
					Candidate.AdmissionGeneration, Candidate.PrimarySessionToken);
			}
		}
		else
		{
			FTsRep::Cache().CancelEndpointRoutePublication(
				Candidate.PlayerId, Candidate.PreviousGeneration,
				Candidate.PreviousPrimarySessionToken);
		}
	}
}

void FTsRepRunnable::ServerTickReceivedMessage()
{
	IS_TS_REP_THREAD()
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickReceivedMessage)

	if (!IsTriggerEnabled(ERepFun_ReceiveMessage) || !IsReceivingSocketAvailable()) return;

	if (!IsTriggerEnabled(ERepFun_Connections)) return;
	DrainDeferredEndpointPublications();

	// Confirm  Handshake status.
	int32 BytesReceived = 0;
	const TSharedRef<FInternetAddr> SenderAddress = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM)->CreateInternetAddr();
	uint32 PendingDataSize = 0;
	FTsRepRouterRunnable* Router = FTsRepRouter::GetPublishedRouter();
	// Keep socket control traffic moving during local bursts. Check it after
	// each group of 32 local frames, then finish the normal UDP drain.
	int32 LocalBudget = 512;
	int32 LocalRun = 0;
	while (true)
	{
		SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickReceivedMessage1)
		TArray<uint8> ReceivedPacketData;
		const bool bCheckSocket = LocalRun >= 32 && ServerReceivedSocket->HasPendingData(PendingDataSize);
		if (!bCheckSocket && LocalBudget > 0 && Router && Router->PopLocalClientPacket(ReceivedPacketData))
		{
			BytesReceived = ReceivedPacketData.Num();
			--LocalBudget;
			// A single receive wake may represent thousands of ACKs. Yield to
			// the rest of Main's tasks but resume promptly after a full batch.
			if (LocalBudget == 0) WakeForNetwork();
			LocalRun = (LocalRun % 32) + 1;
		}
		else
		{
			if (!bCheckSocket && !ServerReceivedSocket->HasPendingData(PendingDataSize)) break;
			LocalRun = 0;
			ReceivedPacketData.SetNumUninitialized(FMath::Min(PendingDataSize, kMaxUDPPacketSize));
			if (!ServerReceivedSocket->RecvFrom(ReceivedPacketData.GetData(), ReceivedPacketData.Num(), BytesReceived, *SenderAddress)) break;
			if (BytesReceived == 0) continue;
			// Only the private in-process queue can supply a trusted source envelope.
			FTsRepEndpointKey RouterSource;
			if (!FTsRepEndpointKey::FromInternetAddr(*SenderAddress,RouterSource,true) ||
				!TsRepWireCompat::IsAllowedSlaveSource(RouterSource) || RouterSource.Port!=TS_REP_ROUTER_PORT) continue;
		}
		STAT_ADDITION(NumBytesReceived, BytesReceived);
		// Client-side: Extract and store watermark from the first byte if present
		uint8* ActualData = static_cast<uint8*>(ReceivedPacketData.GetData());
		int32 ActualCount = BytesReceived;

        {
            FTsRepEndpointKey SourceEndpoint;
            ERouterMsgType RouterMsgType;
            FTsRepReader_RouterData TsRepReader(ActualData,ActualCount);
            if (!TsRepReader.ExtractData(SourceEndpoint,RouterMsgType))
            {
                if (Router) Router->ReportIncompatibleLordPacket();
                continue;
            }
            const bool bLordHeartbeat=RouterMsgType==RouterMsg_SlaveHeartbeat && SourceEndpoint==FTsRepEndpointKey();
            if (bLordHeartbeat && TsRepReader.GetSizeLeft()!=sizeof(uint64)+sizeof(uint16))
            {
                if (Router) Router->ReportIncompatibleLordPacket();
                continue;
            }
            uint64 RegistrationSequence = 0;
            if (bLordHeartbeat) TsRepReader << RegistrationSequence;
            if (!Router || !Router->AcceptLordEnvelope(TsRepReader.Instance,TsRepReader.LordInstance,
                bLordHeartbeat,RegistrationSequence))
            {
                if (Router) Router->ReportIncompatibleLordPacket();
                continue;
            }
            if (bLordHeartbeat)
            {
                Router->PushLordStatusToSlave(FPlatformTime::Seconds());
                uint16 Count=0; TsRepReader << Count;
                FTsRep::Cache().NumClientsAccumulated=Count;
                continue;
            }
			// C2S CRC16 verify gate — the mirror of the client's S2C gate in ClientReceivePacketData.
			// A CRC-enabled client sets the high bit of the RouterMsgType byte
			// (TSREP_ROUTERMSG_HASCRC_FLAG) and appends a 2-byte CRC16 TRAILER covering the entire
			// client datagram (RouterMsgType + DSPort + WaterMark + inner message body). The Lord
			// Router prepends the route envelope (version/family/port/scope/address) so on the DS the
			// client datagram starts at RouterEndpointEnvelopeBytes and the trailer is the last 2
			// bytes; the CRC input is ActualData[RouterEndpointEnvelopeBytes .. ActualCount-3].
			// Presence is read from the flag bit, NOT from any local
			// CVar, so a CRC-on/CRC-off skew between client and DS can never desync the header: an
			// un-flagged datagram (old client, or an intra-cluster Lord->Slave message that is never
			// stamped) has no trailer and the verify is skipped silently. Mask the bit off after
			// reading it so the switch below matches the real kind. This single chokepoint covers
			// every C2S message type (heartbeat + all ReadMessageFromClient cases).
			const uint8 RawRouterMsgType = static_cast<uint8>(RouterMsgType);
			const bool bC2SHasCRC = (RawRouterMsgType & TSREP_ROUTERMSG_HASCRC_FLAG) != 0;
			const bool bC2SHasWireSession =
				(RawRouterMsgType & TSREP_ROUTERMSG_HAS_WIRE_SESSION_FLAG) != 0;
			RouterMsgType = static_cast<ERouterMsgType>(RawRouterMsgType & TSREP_ROUTERMSG_KIND_MASK);
			if (bC2SHasCRC)
			{
				// Min flagged size = route envelope + 1 (RouterMsgType) + 2 (CRC trailer).
				constexpr SIZE_T MinFlaggedC2SBytes =
					RouterEndpointEnvelopeBytes + sizeof(uint8) + sizeof(uint16);
				if (ActualCount >= static_cast<int32>(MinFlaggedC2SBytes))
				{
					FTsRepReader TrailerReader(ActualData + ActualCount - 2, 2);
					uint16 WireCRC16 = 0;
					TrailerReader << WireCRC16;
					const uint16 ActualCRC16 = FTsRepUtils::ComputeDatagramCRC16(
						ActualData + RouterEndpointEnvelopeBytes,
						ActualCount - RouterEndpointEnvelopeBytes - 2);
					if (ActualCRC16 != WireCRC16)
					{
						// Advance the consecutive-mismatch counter and decide whether the circuit
						// breaker has tripped. The breaker fails open on SYSTEMIC mismatch (a
						// version-skewed/misconfigured client) so we don't drop every uplink packet
						// forever and starve acks. threshold<=0 disables it (strict enforce).
						++ConsecutiveC2SCRC16MismatchCount;
						const bool bC2SBreakerEnabled = GTsRepPacketCRCBreakerThreshold > 0;
						if (bC2SBreakerEnabled && !bC2SCRC16BreakerTripped &&
							ConsecutiveC2SCRC16MismatchCount >= static_cast<uint32>(GTsRepPacketCRCBreakerThreshold))
						{
							bC2SCRC16BreakerTripped = true;
							UE_LOG(LogTsRepThread, Error,
								TEXT("[WireTrace][Server][C2S-CRC16] CIRCUIT BREAKER TRIPPED after %u consecutive mismatches — ")
								TEXT("failing OPEN (processing uplink packets despite CRC mismatch). ")
								TEXT("This almost always means the CLIENT predates the CRC16 trailer or has a mismatched ")
								TEXT("tsrep.PacketCRC config. A later CRC success will re-arm enforcement."),
								ConsecutiveC2SCRC16MismatchCount);
						}
						// Drop only while enforcing AND the breaker has not tripped. Once tripped (or
						// when Enforce is off) we fall through and process the packet.
						const bool bC2SShouldDrop = GTsRepPacketCRCEnforce && !bC2SCRC16BreakerTripped;
						UE_LOG(LogTsRepThread, Error,
							TEXT("[WireTrace][Server][C2S-CRC16] MISMATCH Expected[0x%04X] Actual[0x%04X] Size=%d Source=%s Consecutive=%u — %s"),
							static_cast<uint32>(WireCRC16), static_cast<uint32>(ActualCRC16), ActualCount,
							*SourceEndpoint.ToString(), ConsecutiveC2SCRC16MismatchCount,
							bC2SShouldDrop ? TEXT("dropping (tsrep.PacketCRC.Enforce 1)")
								: (bC2SCRC16BreakerTripped ? TEXT("processing anyway (breaker open)") : TEXT("processing anyway (tsrep.PacketCRC.Enforce 0)")));
						if (bC2SShouldDrop)
						{
							continue;
						}
					}
					else if (ConsecutiveC2SCRC16MismatchCount > 0 || bC2SCRC16BreakerTripped)
					{
						// A good packet: reset the streak and re-arm the breaker so genuine corruption
						// on a healthy connection is still enforced.
						if (bC2SCRC16BreakerTripped)
						{
							UE_LOG(LogTsRepThread, Log,
								TEXT("[WireTrace][Server][C2S-CRC16] Circuit breaker RE-ARMED after a valid CRC (had %u consecutive mismatches)."),
								ConsecutiveC2SCRC16MismatchCount);
						}
						ConsecutiveC2SCRC16MismatchCount = 0;
						bC2SCRC16BreakerTripped = false;
					}
				}
				else
				{
					UE_LOG(LogTsRepThread, Warning,
						TEXT("[WireTrace][Server][C2S-CRC16] Flagged datagram too small (%d bytes, need >= %d) from %s — dropping."),
						ActualCount, static_cast<int32>(MinFlaggedC2SBytes), *SourceEndpoint.ToString());
					continue;
				}
			}
			// Hide the 2-byte CRC trailer from the dispatch parsers below. Readers that consume "the
			// rest of the buffer" as payload (e.g. the RPC uplink's GetSizeLeft()/FetchData()) would
			// otherwise include the CRC bytes in the message body. Only reached for flagged packets
			// that were NOT dropped (match, or process-anyway via breaker-open / Enforce 0) — the drop
			// and too-small paths `continue` above and never get here.
			if (bC2SHasCRC)
			{
				TsRepReader.TrimTrailingBytes(2);
			}
			uint64 ClientWireSessionId = 0;
			if (bC2SHasWireSession)
			{
				TsRepReader << ClientWireSessionId;
				if (TsRepReader.HasReadError() || ClientWireSessionId == 0)
				{
					continue;
				}
			}
			SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickReceivedMessage4)
			switch (RouterMsgType)
			{
				// From Clients.
			case RouterMsg_ClientHeartbeat:
				{
					SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickReceivedMessage4_1)
					// It's a Heartbeat from Client.
					// Tell the server that, It's alive.
					uint16 OutDSPort;
					TsRepReader << OutDSPort;
					uint16 OutServerPort;
					TsRepReader << OutServerPort;
					PLAYER_UNIQUE_TYPE OutUniquePlayerId = 0;
					TsRepReader << OutUniquePlayerId;
					if (OutUniquePlayerId == 0 || TsRepReader.HasReadError())
					{
						break;
					}
					// Direct update on Main (see the matching site in ReadMessageFromClient): queuing this
					// per-heartbeat was the bulk of the type-50 flood that backed up Main's command queue
					// and stalled zombie cleanup. Only the installed full UDP endpoint may refresh liveness;
					// a same-NAT peer that knows the primary port is not the client.
					FServerBroadcastClientsData& BroadcastClients = FServerBroadcastClientsData::Get();
					uint64 ActivePrimarySessionToken = 0;
					const uint64 EndpointGeneration =
						BroadcastClients.GetEndpointGeneration(OutUniquePlayerId);
					uint64 ExpectedWireSessionId = 0;
					if (bC2SHasWireSession &&
						FTsRep::Cache().GetActivePrimarySessionToken(
							OutUniquePlayerId, ActivePrimarySessionToken) &&
						BroadcastClients.OwnsEndpoint(SourceEndpoint, OutUniquePlayerId) &&
						BroadcastClients.OwnsRoute(
							OutUniquePlayerId,
							EndpointGeneration,
							ActivePrimarySessionToken) &&
						FTsRep::Cache().TryGetActiveEndpointWireSessionId(
							OutUniquePlayerId,
							EndpointGeneration,
							ActivePrimarySessionToken,
							ExpectedWireSessionId) &&
						ClientWireSessionId == ExpectedWireSessionId)
					{
						WithEndpointRouteActive(
							OutUniquePlayerId,
							EndpointGeneration,
							ActivePrimarySessionToken,
							[&]()
							{
								BroadcastClients.UpdateLastActiveTimeSeconds(OutUniquePlayerId);
							});
					}
					break;
				}
			case RouterMsg_ClientMessage:
				{
					SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickReceivedMessage4_2)
					uint64 AcceptanceDatagramHash = 0;
#if WITH_DEV_AUTOMATION_TESTS
					if (FParse::Param(FCommandLine::Get(), TEXT("TsRepIPv6Acceptance")) &&
						FParse::Param(FCommandLine::Get(), TEXT("TsRepAcceptanceI03SamePlayerId")))
					{
						AcceptanceDatagramHash = TsRepAcceptanceDatagramHash(
							ActualData + RouterEndpointEnvelopeBytes,
							ActualCount - RouterEndpointEnvelopeBytes);
					}
#endif
					ReadMessageFromClient(
						TsRepReader,
						SourceEndpoint,
						ClientWireSessionId,
						bC2SHasWireSession,
						AcceptanceDatagramHash);
					break;
				}
				// From Lord Router.
			case RouterMsg_SlaveUniversalData:
				{
					SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickReceivedMessage4_3)
					ReadUniversalMessageFromLord(TsRepReader);
					break;
				}
			case RouterMsg_SlaveDeadAlert:
				{
					SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickReceivedMessage4_4)
					// From Lord that alert Slave DS some other Slave DS is Dead.
					uint16 OutDeadDSPort;
					TsRepReader << OutDeadDSPort;
					DoDeNetGUIDByDSPort(OutDeadDSPort);
					UE_LOG(LogTsRepThread, Log, TEXT("%s %s Slave DS[%d] is Dead."),
						*ThreadName,
					   ANSI_TO_TCHAR(__FUNCTION__),
					   OutDeadDSPort);
					break;
				}
			case RouterMsg_UniversalTravelFailedAlert:
				{
					uint16 PendingToDSPort;
					TsRepReader << PendingToDSPort;
					TArray<uint8> Buffer;
					const SIZE_T DataSizeLeft = TsRepReader.GetSizeLeft();
					Buffer.Append(static_cast<uint8*>(TsRepReader.FetchData()), DataSizeLeft);
					// Move buffer to avoid copying
					AsyncTask(ENamedThreads::GameThread, [PendingToDSPort, Buf = MoveTemp(Buffer)]()
					{
						UE_LOG(LogTsRepThread, Warning, TEXT("%s Failed Exec Universal Travel."), ANSI_TO_TCHAR(__FUNCTION__));
						if (ITsRepExecObject* Target = GetReplicationGameInstance())
						{
							Target->ExecuteRawData(PendingToDSPort, UniversalTravel_Failed, Buf);
						}
					});

					break;
				}
			default:
				{
					check(0)
					break;
				};
			}
		}
	}
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickReceivedMessage5)
	// Handle Connection with Client sockets.
	TickClientStreamRestarts();
	TArray<PLAYER_UNIQUE_TYPE> PendingToRemove;
	for (const auto& PlayerItr : FServerBroadcastClientsData::Get().ServerBroadcastClients)
	{
		SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickReceivedMessage6)
		if (const PLAYER_UNIQUE_TYPE PlayerUniqueId = PlayerItr.Key;
			!FServerBroadcastClientsData::Get().TickHandshake(PlayerUniqueId))
		{
			if (LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID(PlayerUniqueId))
			{
				UE_LOG(LogTsRepThread, Warning, TEXT("%s %s Client[%llu]'s Handshake process Exceed Try Count.Client Broadcast Socket Going to removed."),
					*ThreadName,
					   ANSI_TO_TCHAR(__FUNCTION__),
					   PlayerUniqueId);
			}
			PendingToRemove.Add(PlayerUniqueId);
		}
	}
	while (PendingToRemove.Num() > 0)
	{
		const int32 Index = PendingToRemove.Num() - 1;
		RemoveClientConnection(PendingToRemove[Index]);
		PendingToRemove.RemoveAt(Index);
	}
}

#define TIME_OVERDUE_ALGORITHM \
	[&]() -> float { \
		const int32 _NumClients = FServerBroadcastClientsData::Get().Num(); \
		const float _PerClient = _NumClients > 0 ? GTimeSecondsConsumeOverall / _NumClients : GTimeSecondsConsumePerConnection; \
		return FMath::Max(GTimeSecondsMinimumTimeBudget, FMath::Min(GTimeSecondsConsumePerConnection, _PerClient)); \
	}()

// Optimized macros that use cached time budget and batched time checks
#define TIME_OVERDUE_CONTINUE_BATCHED(method, p1, p2, iteration_counter, batch_size, time_budget) \
	{ \
	if ((iteration_counter % batch_size) == 0) { \
		const double TimeSecondsElapsed = FPlatformTime::Seconds() - TimeSecondsLoopStart; \
		if (TimeSecondsElapsed > time_budget) { \
			const bool bShouldContinue = method(p1, p2); \
			if (bShouldContinue) { \
				++iteration_counter; \
				continue; \
			} \
		} \
	} \
	++iteration_counter; \
	}

#define TIME_OVERDUE_BREAK_BATCHED(method, p1, p2, iteration_counter, batch_size, time_budget) \
	{ \
	if ((iteration_counter % batch_size) == 0) { \
		const double TimeSecondsElapsed = FPlatformTime::Seconds() - TimeSecondsLoopStart; \
		if (TimeSecondsElapsed > time_budget) { \
			const bool bShouldBreak = method(p1, p2); \
			if (bShouldBreak) { \
				++iteration_counter; \
				break; \
			} \
		} \
	} \
	++iteration_counter; \
	}

// Shared-archive variants: skip this player without clearing the archive.
// Use these when the archive is owned by the outer object loop and must survive
// to serve all remaining players (e.g. multicast / NetMulticast RPC archives).
#define TIME_OVERDUE_CONTINUE_BATCHED_SHARED(iteration_counter, batch_size, time_budget) \
	{ \
	if ((iteration_counter % batch_size) == 0) { \
		const double TimeSecondsElapsed = FPlatformTime::Seconds() - TimeSecondsLoopStart; \
		if (TimeSecondsElapsed > time_budget) { \
			++iteration_counter; \
			continue; \
		} \
	} \
	++iteration_counter; \
	}

#define TIME_OVERDUE_BREAK_BATCHED_SHARED(iteration_counter, batch_size, time_budget) \
	{ \
	if ((iteration_counter % batch_size) == 0) { \
		const double TimeSecondsElapsed = FPlatformTime::Seconds() - TimeSecondsLoopStart; \
		if (TimeSecondsElapsed > time_budget) { \
			++iteration_counter; \
			break; \
		} \
	} \
	++iteration_counter; \
	}

// Legacy macros kept for compatibility (non-optimized)
#define TIME_OVERDUE_CONTINUE(method, p1, p2) \
	{ \
	auto TimeSecondsElapsed = FPlatformTime::Seconds() - TimeSecondsLoopStart; \
	if (TimeSecondsElapsed > TIME_OVERDUE_ALGORITHM) { if (method(p1, p2)){ continue;} } }
#define TIME_OVERDUE_BREAK(method, p1, p2) \
	{ \
	auto TimeSecondsElapsed = FPlatformTime::Seconds() - TimeSecondsLoopStart; \
	if (TimeSecondsElapsed > TIME_OVERDUE_ALGORITHM) { if (method(p1, p2)){ break; } } }

DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep PacketId Mirror Fresh IDs"), STAT_TsRepThread_PacketIdMirrorFreshIds, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep PacketId Mirror Players Published"), STAT_TsRepThread_PacketIdMirrorPlayersPublished, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep PacketId Mirror IDs Coalesced"), STAT_TsRepThread_PacketIdMirrorIdsCoalesced, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep PacketId Mirror Batch Tasks"), STAT_TsRepThread_PacketIdMirrorBatchTasks, STATGROUP_TsRepThread);

void FTsRepRunnable::ServerTickClientSockets()
{
	IS_TS_REP_THREAD()

	if (!IsTriggerEnabled(ERepFun_Connections) || !IsReceivingSocketAvailable()) return;

	for (const auto InvalidUniquePlayerId : FServerBroadcastClientsData::Get().GetDeadKeys())
	{
		RemoveClientConnection(InvalidUniquePlayerId);
	}

	// Authoritative-liveness GC. The age-based dead-key GC above misses an orphan whose primary
	// UNetConnection has closed but whose secondary rep channel keeps re-handshaking (IsClientAlive
	// stays true). Reconcile against the authoritative live set (NetConnectionsLocalPlayerIds,
	// game-thread maintained) and reap entries orphaned past the grace window. Runs on Main only
	// (this block is gated on ERepFun_Connections); RemoveClientConnection fans the remove to all
	// per-thread singletons, so it heals the leak on every thread.
	if (GOrphanBroadcastClientGraceSeconds > 0.f)
	{
		TSet<PLAYER_UNIQUE_TYPE> LivePlayers;
		for (const PLAYER_UNIQUE_TYPE LiveId : FTsRep::Cache().NetConnectionsLocalPlayerIds.GetKeys())
		{
			LivePlayers.Add(LiveId);
		}
		for (const auto OrphanUniquePlayerId : FServerBroadcastClientsData::Get().GetOrphanedKeys(LivePlayers, GOrphanBroadcastClientGraceSeconds))
		{
			// Skip players whose removal is already in flight. RemoveClientConnection fans
			// C_ServerBroadcastClientsRemove via the pending-data queue (to Main too), so under heavy
			// backpressure the queued Destroy can take many ticks to drain while Main's own copy still
			// shows the entry. Without this guard the GC re-reaps the same orphan every tick until the
			// queue clears (observed reap storm: one player reaped 10x). RecentlyDisconnectClientConnections
			// is added by RemoveClientConnection and cleared on re-add, so "still present" == remove
			// already dispatched and not yet superseded by a genuine reconnect.
			if (RecentlyDisconnectClientConnections.Contains(OrphanUniquePlayerId))
			{
				continue;
			}
			UE_LOG(LogTsRepThread, Warning,
				TEXT("%s [OrphanGC] Reaping ServerBroadcastClients entry Player[%llu(%s)] with no live UNetConnection past %.0fs grace."),
				*ThreadName, OrphanUniquePlayerId, *FTsRepUtils::GetIPAndPortFromUniqueNumber(OrphanUniquePlayerId), GOrphanBroadcastClientGraceSeconds);
			RemoveClientConnection(OrphanUniquePlayerId);
		}
	}

	if (FServerBroadcastClientsData::Get().IsOnlyReplayClientLeft() &&
		FServerBroadcastClientsData::Get().IsReplayClientInactive())
	{
		// Clear All if no Real Player Left.
		RemoveClientConnection(REPLAY_CLIENT_UNIQUE_ID);
		STAT_SET_VALUE(ReplayPacketsCount, 0)
	}
	if (GIsTsRepThreadStatEnabled && IsTriggerEnabled(ERepFun_Connections))
	{
		STAT_SET_VALUE(NumClients, FServerBroadcastClientsData::Get().Num())
		// Sampled once per tick (was once per cached packet in the send-merge loop, which is
		// O(clients) per packet since it sums over every client's cache).
		STAT_SET_VALUE(NumCachedRawData, FServerBroadcastClientsData::Get().GetCachedRawDataCount())
		// At least 1 ms.
		const int32 MSLimitationPerConnection = static_cast<int32>(TIME_OVERDUE_ALGORITHM * kMillisecondsPerSecond);
		STAT_SET_VALUE(MSLimitationPerConnection, MSLimitationPerConnection);
	}

#if !UE_BUILD_SHIPPING
	// Periodic zombie-connection census. Runs here because this block is Main-only (ERepFun_Connections
	// is a child of ERepFun_Main) and is the same place the authoritative dead-key GC lives.
	ServerScanZombieConnections();
#endif
}

#if !UE_BUILD_SHIPPING
extern int32 GZombieConnectionScanEnabled;
extern float GZombieConnectionScanIntervalSeconds;
extern TAtomic<bool> GForceZombieConnectionCensus;

// Main owns both ends of the census. The other workers report asynchronously
// and may straddle a normal join or disconnect during the gather window.
static TSet<PLAYER_UNIQUE_TYPE> LiveAtCensusStart;

void FTsRepRunnable::ServerScanZombieConnections()
{
	IS_TS_REP_THREAD()

	// A console-forced census bypasses both the enable gate and the interval throttle.
	const bool bForced = GForceZombieConnectionCensus.Exchange(false);

	if (!bForced && !GZombieConnectionScanEnabled) return;

	const double NowSeconds = FPlatformTime::Seconds();
	if (!bForced && GZombieConnectionScanIntervalSeconds > 0.f &&
		NowSeconds - LastZombieScanTimeSeconds < GZombieConnectionScanIntervalSeconds)
	{
		return;
	}
	LastZombieScanTimeSeconds = NowSeconds;

	// Scatter: ask every rep thread to report its own per-thread singleton contents. The target
	// ETsRepFunType is stamped into the payload so the receiver knows which bucket it is reporting as.
	const TArray<ETsRepFunType> ActiveThreads = FTsRep::Thread().GetActiveThreadTypes();
	LiveAtCensusStart.Reset();
	for (const PLAYER_UNIQUE_TYPE Id : FTsRep::Cache().NetConnectionsLocalPlayerIds.GetKeys())
	{
		LiveAtCensusStart.Add(Id);
	}
	FServerBroadcastClientsCensus::Get().BeginGather(ActiveThreads.Num());
	for (const ETsRepFunType ThreadType : ActiveThreads)
	{
		const uint8 ThreadTypeRaw = static_cast<uint8>(ThreadType);
		PushCommonPendingDataWith1Params(D_ServerBroadcastClientsCensus, ThreadTypeRaw, ThreadType);
	}

	// Gather + reconcile happens after the scattered commands have had time to drain on every
	// thread. The delay task runs on the GAME thread (FTsRep::Task().Tick()), so it only PUSHES the
	// reconcile command to Main -- the reconcile itself must run on Main (IS_TS_REP_THREAD + the
	// STAT_SET_VALUE profile writes). Mirrors how the post-disconnect debug checks defer their work.
	const uint8 ForceLogRaw = bForced ? 1 : 0;
	FTsRep::Task().AddDelayTask([ForceLogRaw]()
	{
		PushCommonPendingDataWith1Params(D_ServerBroadcastClientsCensusReconcile, ForceLogRaw, ERepFun_Main);
	}
	, TEXT("ServerBroadcastClientsCensusReconcile")
	, kDebugCheckDelayFrames);
}

void FTsRepRunnable::ServerReconcileZombieConnections(const bool bForceLog)
{
	IS_TS_REP_THREAD()

	FServerBroadcastClientsCensus& Census = FServerBroadcastClientsCensus::Get();

	// Snapshot the authoritative live-connection set (game-thread maintained, thread-safe).
	TSet<PLAYER_UNIQUE_TYPE> LivePlayers;
	for (const PLAYER_UNIQUE_TYPE LiveId : FTsRep::Cache().NetConnectionsLocalPlayerIds.GetKeys())
	{
		LivePlayers.Add(LiveId);
	}

	int32 DivergentCount = 0;   // present on some threads but not all
	int32 OrphanCount = 0;      // present on a rep thread but no live NetConnection
	int32 SoftDeadCount = 0;    // present but !IsValid() on at least one thread
	FString Details;
	// Queue-pressure aggregates, captured from the census ledger under the lock below.
	int32 QueueDepthPeak = 0;
	ETsRepFunType QueueDepthThread = ERepFun_Main;
	int32 QueueTruncations = 0;

	{
		FScopeLock Lock(&Census.Mutex);

		// If not every thread reported, the picture is incomplete. Divergence cannot be distinguished
		// from "this thread simply hasn't drained its census command yet", so the divergent test is
		// suppressed while incomplete (orphan/soft-dead reconcile against the live set, which is still
		// valid). The incompleteness itself is surfaced in the details line.
		const bool bIncomplete = Census.ReportedThreadCount < Census.ExpectedThreadCount;

		for (const auto& It : Census.Presence)
		{
			const PLAYER_UNIQUE_TYPE PlayerId = It.Key;
			const FServerBroadcastClientsCensus::FPresence& P = It.Value;

			// REPLAY_CLIENT_UNIQUE_ID (0) is a pseudo-connection with no live NetConnection by design.
			const bool bIsReplay = (PlayerId == REPLAY_CLIENT_UNIQUE_ID);

			// Compare the same population at both ends. A stale entry for a
			// disconnected player will still fail the next stable census.
			if (!bIsReplay && LiveAtCensusStart.Contains(PlayerId) != LivePlayers.Contains(PlayerId))
			{
				UE_LOG(LogTsRepThread, Verbose,
					TEXT("[ZombieConnectionCensus] Player[%llu] changed membership during gather."), PlayerId);
				continue;
			}

			const bool bDivergent = !bIncomplete && P.PresentOnThreads.Num() != Census.ExpectedThreadCount;
			const bool bOrphan = !bIsReplay && !LivePlayers.Contains(PlayerId);
			// Soft-dead only counts as a zombie when the player is NOT live: a live player is
			// legitimately !IsValid() during the handshake window (min-age not elapsed / AcceptConnection
			// command not yet drained on that thread) or after a ResetClientConnection soft-reset that
			// expects re-handshake. A soft-dead entry with no live NetConnection is the real leak (Gap C).
			const bool bSoftDead = !bIsReplay && bOrphan && P.InvalidOnThreads.Num() > 0;

			if (bDivergent) ++DivergentCount;
			if (bOrphan) ++OrphanCount;
			if (bSoftDead) ++SoftDeadCount;

			if (bForceLog || bDivergent || bOrphan || bSoftDead)
			{
				FString PresentList;
				for (const ETsRepFunType T : P.PresentOnThreads)
				{
					PresentList += FString::Printf(TEXT("%s "), *UEnum::GetValueAsString(T));
				}
				Details += FString::Printf(
					TEXT("\n  Player[%llu(%s)] present-on[%d/%d]: %s%s%s%s"),
					PlayerId, *FTsRepUtils::GetIPAndPortFromUniqueNumber(PlayerId),
					P.PresentOnThreads.Num(), Census.ExpectedThreadCount, *PresentList,
					bDivergent ? TEXT("[DIVERGENT]") : TEXT(""),
					bOrphan ? TEXT("[ORPHAN]") : TEXT(""),
					bSoftDead ? TEXT("[SOFT-DEAD]") : TEXT(""));
			}
		}

		if (bIncomplete)
		{
			Details += FString::Printf(TEXT("\n  (INCOMPLETE: %d/%d threads reported)"),
				Census.ReportedThreadCount, Census.ExpectedThreadCount);
		}

		// Capture queue-pressure aggregates while still under the lock.
		QueueDepthPeak = Census.MaxQueueDepthPeak;
		QueueDepthThread = Census.MaxQueueDepthThread;
		QueueTruncations = Census.TotalQueueTruncations;
	}

	// Backpressure summary: the command-queue depth/truncations that reorder C_ServerBroadcastClients
	// Add/Remove under load. High values next to a non-zero zombie count corroborate the "high
	// bandwidth / mass actor spawn causes zombies" hypothesis.
	const FString QueuePressureStr = FString::Printf(
		TEXT(" | QueuePressure: peakDepth=%d(on %s, cap=%d) truncations=%d"),
		QueueDepthPeak, *UEnum::GetValueAsString(QueueDepthThread), GMaxPendingDataPerTick, QueueTruncations);

	// Expose the counts on the profiler stat pipeline (rides the existing RepStats surface).
	if (GIsTsRepThreadStatEnabled)
	{
		STAT_SET_VALUE(ZombieDivergentConnections, DivergentCount)
		STAT_SET_VALUE(ZombieOrphanConnections, OrphanCount)
		STAT_SET_VALUE(ZombieSoftDeadConnections, SoftDeadCount)
		STAT_SET_VALUE(PendingQueueDepthPeak, QueueDepthPeak)
		STAT_SET_VALUE(PendingQueueTruncations, QueueTruncations)
	}

	const int32 ZombieTotal = DivergentCount + OrphanCount + SoftDeadCount;
	if (ZombieTotal > 0)
	{
		// Throttle the Error log the same way the "Found no Client socket" flood is throttled.
		const double NowSeconds = FPlatformTime::Seconds();
		const bool bThrottled = !bForceLog && GNoClientSocketErrorThrottleInterval > 0.f &&
			NowSeconds - Census.LastZombieReportTimeSeconds < GNoClientSocketErrorThrottleInterval;
		if (!bThrottled)
		{
			Census.LastZombieReportTimeSeconds = NowSeconds;
			UE_LOG(LogTsRepThread, Error,
				TEXT("[ZombieConnectionCensus] Detected zombie ServerBroadcastClients entries: divergent=%d orphan=%d soft-dead=%d.%s%s"),
				DivergentCount, OrphanCount, SoftDeadCount, *QueuePressureStr, *Details);
		}
	}
	else if (bForceLog)
	{
		UE_LOG(LogTsRepThread, Log,
			TEXT("[ZombieConnectionCensus] No zombie ServerBroadcastClients entries. players=%d threads=%d.%s%s"),
			LivePlayers.Num(), Census.ExpectedThreadCount, *QueuePressureStr, *Details);
	}
}
#endif // !UE_BUILD_SHIPPING

void FTsRepRunnable::ServerTickPlayerTravelData()
{
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickPlayerTravelData)

	if (!IsTriggerEnabled(ERepFun_UniversalTravel)) return;

	for (const auto& [FromDSPort, MsgId, Data, DataSize] : ServerReceivedPlayerTravelDataList)
	{
		TArray<uint8> Buffer;
		Buffer.Append(static_cast<uint8*>(Data), DataSize);
		// Move buffer to avoid copying
		AsyncTask(ENamedThreads::GameThread, [FromDSPort, MsgId, Buf = MoveTemp(Buffer)]()
		{
			UE_LOG(LogTsRepThread, Log, TEXT("%s Received %d Buffer of MsgId[%d] from other Server."), TEXT("GameThread"), Buf.Num(), MsgId)
			if (ITsRepExecObject* Target = GetReplicationGameInstance())
			{
				Target->ExecuteRawData(FromDSPort, MsgId, Buf);
			}
		});
	}
	ServerReceivedPlayerTravelDataList.Empty();
}

#define DEBUG_CHECK_TS_REP_ARCHIVE(t,p) \
	if (t.Contains(p)) { \
		UE_LOG(LogTsRepThread, Error, TEXT("[Thread: %d]UniqueId[%llu] not removed from %s."), FPlatformTLS::GetCurrentThreadId(), p, TEXT(#t)); \
	} \

#define DEBUG_CHECK_TS_REP_ARCHIVE_U32(t,p) \
	if (t.Contains(p)) { \
		UE_LOG(LogTsRepThread, Error, TEXT("[Thread: %d]UniqueId[%u] not removed from %s."), FPlatformTLS::GetCurrentThreadId(), p, TEXT(#t)); \
	} \

#if !UE_BUILD_SHIPPING
DECLARE_CYCLE_STAT(TEXT("ServerTickCommonPendingData_AddTsRepNetGUIDPairData1"), STAT_TsRepThread_AddTsRepNetGUIDPairData1, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("ServerTickCommonPendingData_AddTsRepNetGUIDPairData2"), STAT_TsRepThread_AddTsRepNetGUIDPairData2, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("ServerTickCommonPendingData_AddTsRepNetGUIDPairData3"), STAT_TsRepThread_AddTsRepNetGUIDPairData3, STATGROUP_TsRepThread);
#endif

void SaveNewlyAddedObjRelevancy(const uint64 PlayerUniqueId, const uint32 ObjUniqueId, bool bForceNewlyAdded, TArray<uint32>& OutPendingResendObjectIds)
{
	if (!FObjGUIDCacheData::Get().SaveRelevancy(PlayerUniqueId, ObjUniqueId) || bForceNewlyAdded)
	{
		// Request Resend...
		/* FTsRep::Task().AddDelayTask([PlayerUniqueId, ObjUniqueId]()
			{
				// Delay to Next frame
				FTsRep::Thread()[ERepFun_ObjPlayer_Tier1]->RequestResendObjectProperties(PlayerUniqueId, ObjUniqueId, 0, 0, 0);
			}, GSavePlayerObjRelevancyDelayFrames);*/
		OutPendingResendObjectIds.Add(ObjUniqueId);
		// Handle Children Compoenents.
		TSet<OBJECT_UNIQUE_TYPE> OutComponentObjects;
		FObjGUIDCacheData::Get().GetComponentObjects(ObjUniqueId, OutComponentObjects);
		for (auto& OutComponentUniqueId : OutComponentObjects)
		{
			SaveNewlyAddedObjRelevancy(PlayerUniqueId, OutComponentUniqueId, bForceNewlyAdded, OutPendingResendObjectIds);
		}
	}
}

// Builds the per-thread ObjTsRepArchives dump string. Shared by the standalone
// C_PrintObjTsRepArchives / C_PrintObjTsRepArchivesHasNeighboring handlers (which then SaveToFile)
// and the combined C_PrintAllRepDiagnostics handler (which folds the returned string into its
// per-thread fragment). bNeighbouringOnly restricts the object set to the grid neighbours of
// FromPlayerUniqueId (matching the replication Tick relevancy filter); spectators see all objects.
FString FTsRepRunnable::BuildObjTsRepArchivesString(PLAYER_UNIQUE_TYPE FromPlayerUniqueId, bool bNeighbouringOnly)
{
	const TCHAR* DumpLabel = bNeighbouringOnly ? TEXT("PrintObjTsRepArchivesHasNeighboring") : TEXT("PrintObjTsRepArchives");

	FString Str;
	Str += TEXT("=============================================================================\n");
	Str += FString::Printf(TEXT("Thread: %d - %s\n"), FPlatformTLS::GetCurrentThreadId(), DumpLabel);
	Str += TEXT("=============================================================================\n\n");

	// Need the player location for both branches.
	// Zero-initialized: Find only writes on a hit and FVector_NetQuantize does not self-initialize. The
	// bIsSpectator classification below tests PlayerLocation.IsZero(), so without this a player with no
	// cached location was classified from stack garbage -- flipping the dump between "all objects" and
	// "neighbours only" nondeterministically.
	FVector_NetQuantize PlayerLocation(FVector::ZeroVector);
	FTsRep::Cache().PlayerLocationList.Find(FromPlayerUniqueId, PlayerLocation);

	// Collect the object keys to print.
	TSet<uint32> ObjKeys;
	if (bNeighbouringOnly)
	{
		bool bIsSpectator = PlayerLocation.IsZero() || FromPlayerUniqueId == REPLAY_CLIENT_UNIQUE_ID;
		if (bIsSpectator)
		{
			ObjKeys.Append(FObjGUIDCacheData::Get().GetObjKeys());
			Str += TEXT("[Info] Player is Spectator -- showing all objects.\n\n");
		}
		else
		{
			FTsRepUtils::GetNeighbourObjs(PlayerLocation, ObjKeys);
			ObjKeys.Append(FObjGUIDCacheData::Get().ObjectUniqueIdAlwaysRelevancyList);
			if (FObjGUIDCacheData::Get().PlayerAlwaysRelevancyObjUniqueIdLookupMap.Contains(FromPlayerUniqueId))
			{
				ObjKeys.Append(FObjGUIDCacheData::Get().PlayerAlwaysRelevancyObjUniqueIdLookupMap[FromPlayerUniqueId]);
			}
		}
		Str += FString::Printf(TEXT("Player Location   : %s\n"), *PlayerLocation.ToString());
		Str += FString::Printf(TEXT("Neighbouring Keys : %d\n\n"), ObjKeys.Num());
	}
	else
	{
		// Full dump: every registered object on this thread.
		for (const auto& Item : TsRepArchiveList_ObjSpecify)
		{
			ObjKeys.Add(Item.Key);
		}
	}

	auto FormatPropertiesStr = [](FString& InStr)
	{
		InStr.TrimStartAndEndInline();
		InStr = InStr.Replace(TEXT(",\n"), TEXT("\n"));
		InStr = InStr.Replace(TEXT("\n\n"), TEXT("\n"));
		InStr = InStr.Replace(TEXT("\n"), TEXT("\n      "));
	};

	auto AppendObjEntry = [&](int32& InCount, uint32 InObjUniqueId)
	{
		if (!TsRepArchiveList_ObjSpecify.Contains(InObjUniqueId)) return;
		auto TsRepArchive = TsRepArchiveList_ObjSpecify[InObjUniqueId];

		// Zero-initialized: Find only writes on a hit, and the bHasNeighbour line below both tests
		// IsZero() and passes this into HasNeighbour() -- a grid lookup on garbage coordinates.
		FVector_NetQuantize ObjLocation(FVector::ZeroVector);
		FTsRep::Cache().ObjLocationList.Find(InObjUniqueId, ObjLocation);
		FString ArchiveHash = TsRepArchive->CalculatePropertiesHash();
		FString PropertiesStr = TsRepArchive->ToString();
		int32 PropertiesCount = TsRepArchive->GetPropertiesCount();
		bool bIsValid = TsRepArchive->IsValid();
		bool bHasNeighbour = ObjLocation.IsZero() ? true : FTsRepUtils::HasNeighbour(ObjLocation);
		bool bOutNewlyAdded = false;
		bool bIsRelevant = FTsRepUtils::IsRelevancyFor(FromPlayerUniqueId, InObjUniqueId, bOutNewlyAdded);
		float Distance = FVector::Dist(PlayerLocation, ObjLocation);

		const FTsRepNetGUIDPairData* GUIDPair = FObjGUIDCacheData::Get().ObjectGUIDLookupMap.Find(InObjUniqueId);

		Str += FString::Printf(TEXT("[%d] "), ++InCount);
		Str += TEXT("─────────────────────────────────────────────────────────────────────────────\n");

		if (GUIDPair)
		{
			Str += FString::Printf(TEXT("  Object Name       : %s\n"), *GUIDPair->ObjName);
		}
		else
		{
			Str += TEXT("  ⚠ WARNING: ObjUniqueId not found in ObjectGUIDLookupMap\n");
		}

		Str += FString::Printf(TEXT("  IsValid           : %s\n"), bIsValid ? TEXT("✓ true") : TEXT("✗ false"));
		Str += FString::Printf(TEXT("  HasNeighbour      : %s\n"), bHasNeighbour ? TEXT("✓ true") : TEXT("✗ false"));
		Str += FString::Printf(TEXT("  IsRelevant        : %s\n"), bIsRelevant ? TEXT("✓ true") : TEXT("✗ false"));
		Str += FString::Printf(TEXT("  Distance          : %.f\n"), Distance);
		Str += TEXT("  ─────────────────────────────────────────────────────────────────────\n");
		Str += FString::Printf(TEXT("  ObjUniqueId       : %d\n"), InObjUniqueId);
		Str += FString::Printf(TEXT("  ClassIndex        : %d\n"), FTsRep::Cache().GetClassIndex(InObjUniqueId));

		if (GUIDPair)
		{
			Str += FString::Printf(TEXT("  NetGUID           : %llu\n"), GUIDPair->NetGUID.ObjectId);
			Str += FString::Printf(TEXT("  OuterNetGUID      : %llu\n"), GUIDPair->OuterNetGUID.ObjectId);
			const OBJECT_UNIQUE_TYPE* OuterUniqueIdPtr = FObjGUIDCacheData::Get().ObjectUniqueIdLookupMap.Find(GUIDPair->OuterNetGUID);
			Str += FString::Printf(TEXT("  OuterObjUniqueId  : %d\n"), OuterUniqueIdPtr ? *OuterUniqueIdPtr : 0);
		}

		Str += TEXT("  ─────────────────────────────────────────────────────────────────────\n");
		Str += FString::Printf(TEXT("  Location          : %s\n"), *ObjLocation.ToString());
		Str += FString::Printf(TEXT("  ArchiveHash       : %s\n"), ArchiveHash.IsEmpty() ? TEXT("<empty>") : *ArchiveHash);
		Str += FString::Printf(TEXT("  PropertiesCount   : %d\n"), PropertiesCount);

		bool bHasMeaningfulContent = !PropertiesStr.IsEmpty() && PropertiesStr.TrimStartAndEnd() != TEXT("PropertiesMap(0)");
		if (bHasMeaningfulContent)
		{
			FormatPropertiesStr(PropertiesStr);
			Str += TEXT("  ─────────────────────────────────────────────────────────────────────\n");
			Str += TEXT("  Properties        :\n");
			Str += FString::Printf(TEXT("      %s\n"), *PropertiesStr);
		}
		else
		{
			Str += TEXT("  ─────────────────────────────────────────────────────────────────────\n");
			Str += TEXT("  Properties        : <empty>\n");
		}

		// RPC Functions of the corresponding Object (indexed to match the wire MsgId).
		Str += TEXT("  ─────────────────────────────────────────────────────────────────────\n");
		UClass* RPCObjClass = nullptr;
		if (FTsRep::Cache().ObjIdToClassMap.Find(InObjUniqueId, RPCObjClass) && RPCObjClass)
		{
			FString RPCFuncStr = FTsRepRPCArchive::ObjNetFunctionListToString(RPCObjClass);
			if (RPCFuncStr.IsEmpty())
			{
				Str += TEXT("  RPC Functions     : <none declared>\n");
			}
			else
			{
				Str += TEXT("  RPC Functions     :");
				Str += RPCFuncStr;
				Str += TEXT("\n");
			}
		}
		else
		{
			Str += TEXT("  RPC Functions     : <class unknown>\n");
		}

		// Pending (queued, not yet flushed) per-object RPCs for this object, if any.
		if (const TSharedPtr<FTsRepRPCArchive>* PendingRPCArchivePtr = TsRPCArchiveList_ObjSpecify.Find(InObjUniqueId))
		{
			const TSharedPtr<FTsRepRPCArchive>& PendingRPCArchive = *PendingRPCArchivePtr;
			if (PendingRPCArchive.IsValid())
			{
				const int32 PendingUnreliable = PendingRPCArchive->DataListMap.Num();
				const int32 PendingReliable = PendingRPCArchive->DataListMap_Reliable.Num();
				if (PendingUnreliable + PendingReliable > 0)
				{
					Str += FString::Printf(TEXT("  Pending RPCs      : %d (Reliable: %d, Unreliable: %d)\n"),
						PendingUnreliable + PendingReliable, PendingReliable, PendingUnreliable);
					for (const FTsRepRPCData& RPCItem : PendingRPCArchive->DataListMap_Reliable)
					{
						Str += FString::Printf(TEXT("      [Reliable]   MsgId=%u Size=%llu %s\n"),
							RPCItem.MsgId, static_cast<uint64>(RPCItem.DataSize), TSREP_DEBUG_STR_ARG(RPCItem.DebugStr));
					}
					for (const FTsRepRPCData& RPCItem : PendingRPCArchive->DataListMap)
					{
						Str += FString::Printf(TEXT("      [Unreliable] MsgId=%u Size=%llu %s\n"),
							RPCItem.MsgId, static_cast<uint64>(RPCItem.DataSize), TSREP_DEBUG_STR_ARG(RPCItem.DebugStr));
					}
				}
			}
		}
		Str += TEXT("\n");
	};

	// OBJECT SPECIFIC ARCHIVES section.
	const FString SectionSuffix = bNeighbouringOnly ? TEXT(" [Neighbouring Filter]") : TEXT("");
	Str += TEXT("\n");
	Str += TEXT("┌─────────────────────────────────────────────────────────────────────────────┐\n");
	Str += FString::Printf(TEXT("│ OBJECT SPECIFIC ARCHIVES (Total: %d)%s\n"), ObjKeys.Num(), *SectionSuffix);
	Str += TEXT("└─────────────────────────────────────────────────────────────────────────────┘\n\n");

	int32 Count = 0;
	for (const uint32 ObjUniqueId : ObjKeys)
	{
		AppendObjEntry(Count, ObjUniqueId);
	}

	if (Count == 0)
	{
		Str += TEXT("  < No Object Specific Archives >\n\n");
	}

	if (!bNeighbouringOnly)
	{
		// Global/Free Archive
		Str += TEXT("\n");
		Str += TEXT("┌─────────────────────────────────────────────────────────────────────────────┐\n");
		Str += TEXT("│ GLOBAL/FREE ARCHIVE\n");
		Str += TEXT("└─────────────────────────────────────────────────────────────────────────────┘\n\n");

		FString GlobalArchiveHash = FTsRep::Instance().GlobalRepArchive()->CalculatePropertiesHash();
		FString GlobalPropertiesStr = FTsRep::Instance().GlobalRepArchive()->ToString();
		int32 GlobalPropertiesCount = FTsRep::Instance().GlobalRepArchive()->GetPropertiesCount();

		Str += FString::Printf(TEXT("  ArchiveHash       : %s\n"), GlobalArchiveHash.IsEmpty() ? TEXT("<empty>") : *GlobalArchiveHash);
		Str += FString::Printf(TEXT("  PropertiesCount   : %d\n"), GlobalPropertiesCount);

		if (GlobalPropertiesCount > 0 && !GlobalPropertiesStr.IsEmpty() && !GlobalPropertiesStr.Contains(TEXT("PropertiesMap(0)")))
		{
			FormatPropertiesStr(GlobalPropertiesStr);
			Str += TEXT("  ─────────────────────────────────────────────────────────────────────\n");
			Str += TEXT("  Properties        :\n");
			Str += FString::Printf(TEXT("      %s\n"), *GlobalPropertiesStr);
		}
		else
		{
			Str += TEXT("  ─────────────────────────────────────────────────────────────────────\n");
			Str += TEXT("  Properties        : <empty>\n");
		}

		// Player Specific Archives
		Str += TEXT("\n\n");
		Str += TEXT("┌─────────────────────────────────────────────────────────────────────────────┐\n");
		Str += FString::Printf(TEXT("│ PLAYER SPECIFIC ARCHIVES (Total: %d)\n"), TsRepArchiveList_PlayerSpecify.Num());
		Str += TEXT("└─────────────────────────────────────────────────────────────────────────────┘\n\n");

		Count = 0;
		for (auto& Item : TsRepArchiveList_PlayerSpecify)
		{
			auto TsRepArchive = Item.Value;
			FString PlayerArchiveHash = TsRepArchive->CalculatePropertiesHash();
			FString PlayerPropertiesStr = TsRepArchive->ToString();
			int32 PlayerPropertiesCount = TsRepArchive->GetPropertiesCount();

			Str += FString::Printf(TEXT("[%d] "), ++Count);
			Str += TEXT("─────────────────────────────────────────────────────────────────────────────\n");
			Str += FString::Printf(TEXT("  PlayerUniqueId    : %u\n"), Item.Key);
			Str += FString::Printf(TEXT("  ArchiveHash       : %s\n"), PlayerArchiveHash.IsEmpty() ? TEXT("<empty>") : *PlayerArchiveHash);
			Str += FString::Printf(TEXT("  PropertiesCount   : %d\n"), PlayerPropertiesCount);

			if (PlayerPropertiesCount > 0 && !PlayerPropertiesStr.IsEmpty() && !PlayerPropertiesStr.Contains(TEXT("PropertiesMap(0)")))
			{
				FormatPropertiesStr(PlayerPropertiesStr);
				Str += TEXT("  ─────────────────────────────────────────────────────────────\n");
				Str += TEXT("  Properties        :\n");
				Str += FString::Printf(TEXT("      %s\n"), *PlayerPropertiesStr);
			}
			else
			{
				Str += TEXT("  ─────────────────────────────────────────────────────────────\n");
				Str += TEXT("  Properties        : <empty>\n");
			}
			Str += TEXT("\n");
		}

		if (Count == 0)
		{
			Str += TEXT("  < No Player Specific Archives >\n\n");
		}
	}

	Str += TEXT("=============================================================================\n");
	return Str;
}

// Single source of truth for the connection-lifecycle control command handlers. Called from the
// priority-lane drain (PendingControlPendingDataList) and -- as a fallback -- from the main data-lane
// switch cases below. Builds its own reader from PendingData so it is self-contained. Unconditional so
// the priority lane works in Shipping; the metric/logging around it is non-Shipping.
void FTsRepRunnable::ProcessControlLifecycleCommand(const FCommonPendingData* PendingData)
{
	FTsRepReader TsRepReader(PendingData->GetData(), PendingData->DataSize, false);
	switch (PendingData->Type)
	{
	case C_ServerCreateClientSocket:
		{
			// Deprecated: endpoint creation now occurs synchronously only after consuming the exact
			// challenge handle in Msg_HandShake. No producer emits this id-only delayed command.
		}
		break;
	case C_ServerBroadcastClientsAdd:
		{
			PLAYER_UNIQUE_TYPE UniquePlayerId; TsRepReader << UniquePlayerId;
			int32 UniqueId; TsRepReader << UniqueId;
			FTsRepEndpointKey Endpoint;
            if (!TsRepRouterProtocol::ReadEndpoint(TsRepReader,Endpoint,
                UniquePlayerId == REPLAY_CLIENT_UNIQUE_ID)) break;
			uint64 AdmissionGeneration; TsRepReader << AdmissionGeneration;
			uint64 PrimarySessionToken; TsRepReader << PrimarySessionToken;
            if (TsRepReader.HasReadError() || TsRepReader.GetSizeLeft() != 0) break;
			const bool bAllowPreRoutePromotion =
				FTsRep::Cache().IsFirstEndpointRouteForPrimary(
					UniquePlayerId, AdmissionGeneration, PrimarySessionToken);
            bool bProjectionFailed = false;
			WithEndpointRouteActive(
				UniquePlayerId,
				AdmissionGeneration,
				PrimarySessionToken,
				[&]()
				{
					FServerBroadcastClientsData& BroadcastClients =
						FServerBroadcastClientsData::Get();
					ResetPlayerWireSessionReplicationState(UniquePlayerId);
					PreparePlayerRouteBoundRPCState(
						UniquePlayerId,
						PrimarySessionToken,
						AdmissionGeneration,
						bAllowPreRoutePromotion);
					if (BroadcastClients.Contains(UniquePlayerId))
					{
						const uint64 PreviousPrimarySessionToken =
							BroadcastClients.GetPrimarySessionToken(UniquePlayerId);
						if (PreviousPrimarySessionToken != PrimarySessionToken)
						{
							ResetPlayerSessionStateForReplacement(
								UniquePlayerId, PrimarySessionToken);
						}
					}
                    bProjectionFailed = !BroadcastClients.Add(
					UniquePlayerId,
					UniqueId,
					Endpoint,
					AdmissionGeneration,
					PrimarySessionToken);
				});
            // TryExecuteEndpointRouteActive holds the lifecycle lock. Reacquire only after
            // it returns, and compare the captured tuple again so a newer publication wins.
            if (bProjectionFailed && FTsRep::Cache().BeginEndpointRouteRemoval(
                UniquePlayerId,AdmissionGeneration,PrimarySessionToken))
            {
                RemoveClientPlayer(UniquePlayerId,AdmissionGeneration,PrimarySessionToken);
                UE_LOG(LogTsRepThread, Error, TEXT("[EndpointRoute] Worker projection failed; retired player=%llu session=%llu generation=%llu."),
                    UniquePlayerId,PrimarySessionToken,AdmissionGeneration);
            }
		}
		break;
	case C_ServerBroadcastClientsRemove:
		{
			PLAYER_UNIQUE_TYPE UniquePlayerId; TsRepReader << UniquePlayerId;
			uint64 EndpointGeneration; TsRepReader << EndpointGeneration;
			uint64 PrimarySessionToken; TsRepReader << PrimarySessionToken;
			WithExactEndpointRouteRemoving(
				UniquePlayerId,
				EndpointGeneration,
				PrimarySessionToken,
				[&]()
				{
					FServerBroadcastClientsData::Get().Destroy(
						UniquePlayerId, EndpointGeneration, PrimarySessionToken);
				});
		}
		break;
	case C_GameThreadDisconnectClient:
		{
			// Pushed from UGameNetConnection::CleanUp (to ERepFun_Main only) when a player's
			// UNetConnection is torn down outside the rep-thread handshake-timeout path. Runs the
			// full canonical disconnect cleanup here; RemoveClientConnection fans the per-thread
			// removes out to all rep threads and clears Main-thread per-player state. The cleanup token
			// atomically authorizes whichever exact endpoint Main still owns, including a predecessor
			// route when this primary disconnected before publishing its own endpoint.
			PLAYER_UNIQUE_TYPE UniquePlayerId; TsRepReader << UniquePlayerId;
			uint64 PrimarySessionToken; TsRepReader << PrimarySessionToken;
			FServerBroadcastClientsData& BroadcastClients =
				FServerBroadcastClientsData::Get();
			bool bCleanupDispatched = false;
			if (BroadcastClients.Contains(UniquePlayerId))
			{
				const uint64 EndpointGeneration =
					BroadcastClients.GetEndpointGeneration(UniquePlayerId);
				const uint64 EndpointPrimarySessionToken =
					BroadcastClients.GetPrimarySessionToken(UniquePlayerId);
				bCleanupDispatched = RemoveClientConnection(
					UniquePlayerId,
					true,
					EndpointGeneration,
					EndpointPrimarySessionToken,
					PrimarySessionToken);
			}
			if (!bCleanupDispatched)
			{
				// The predecessor endpoint may already be tombstoned or gone by the time a
				// replacement primary that never published an endpoint disconnects. Clean that
				// primary under its own zero-generation lease; never retarget the predecessor
				// tombstone, whose already-queued commands must retain their old authority.
				RemovePrimarySessionStateWithoutEndpoint(
					UniquePlayerId, true, PrimarySessionToken);
			}
			#if WITH_DEV_AUTOMATION_TESTS
			if (FParse::Param(FCommandLine::Get(), TEXT("TsRepIPv6Acceptance")) &&
				FParse::Param(FCommandLine::Get(), TEXT("TsRepAcceptanceI03SamePlayerId")))
			{
				FTsRepEndpointLifecycleState Current;
				const bool bHasCurrent = FTsRep::Cache().GetEndpointLifecycleState(
					UniquePlayerId, Current);
				UE_LOG(LogTsRepThread, Display,
					TEXT("TsRep.Acceptance.I03CleanupEvaluated player=%llu cleaned_primary=%llu dispatched=%d current_primary=%llu current_generation=%llu current_wire=%llu route_active=%d"),
					UniquePlayerId, PrimarySessionToken, bCleanupDispatched,
					bHasCurrent ? Current.PrimarySessionToken : uint64(0),
					bHasCurrent ? Current.Generation : uint64(0),
					bHasCurrent ? Current.WireSessionId : uint64(0),
					bHasCurrent && Current.bRouteActive);
			}
			#endif
		}
		break;
	case C_ServerBroadcastClientsAcceptConnection:
		{
			PLAYER_UNIQUE_TYPE UniquePlayerId; TsRepReader << UniquePlayerId;
			uint64 EndpointGeneration; TsRepReader << EndpointGeneration;
			uint64 PrimarySessionToken; TsRepReader << PrimarySessionToken;
			WithEndpointRouteActive(
				UniquePlayerId,
				EndpointGeneration,
				PrimarySessionToken,
				[&]()
				{
			if (!FServerBroadcastClientsData::Get().AcceptConnection(
				UniquePlayerId, EndpointGeneration, PrimarySessionToken))
			{
				// A stale accept must not run any of the post-accept side effects below.
				return;
			}
			if (IsTriggerEnabled(ERepFun_Connections))
			{
				RecentlyDisconnectClientConnections.Remove(UniquePlayerId);
				NoSocketResyncDispatched.Remove(UniquePlayerId);
				STAT_ADDITION(SocketEverConnected, 1)
				if (LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID(UniquePlayerId))
				{
					UE_LOG(LogTsRepThread, Log,
						TEXT("%s [Handshake - Server Step 2] Client [%llu] accepted for endpoint generation [%llu]."),
						*ThreadName, UniquePlayerId, EndpointGeneration);
				}
			}
			if (IsTriggerEnabled(ERepFun_Variables) && GIsArchiveHashVerificationEnabled)
			{
				// Try to verify ArchiveHash for Global & Private. The player-specific archive
				// getter can return null (player not yet in the id->obj hashmap), so guard it.
				if (FTsRepArchive* PlayerSpecifyArchive = GetPlayerSpecifyTsRepArchive(UniquePlayerId))
				{
					FTsRep::Thread()[ERepFun_Main]->ExecCommand(
						EServerExecCmdType::Exec_SendMessage, 0,
						FString::Printf(TEXT("%llu,%d,%s"),
							UniquePlayerId,
							static_cast<int32>(EServerRawDataType::DataType_PlayerSpecify),
							*PlayerSpecifyArchive->CalculatePropertiesHash()));
				}
				FTsRep::Thread()[ERepFun_Main]->ExecCommand(
					EServerExecCmdType::Exec_SendMessage, 0,
					FString::Printf(TEXT("%llu,%d,%s"),
						UniquePlayerId,
						static_cast<int32>(EServerRawDataType::DataType_Global),
						*FTsRep::Instance().GlobalRepArchive()->CalculatePropertiesHash()));
			}
				});
		}
		break;
	case C_ServerBroadcastClientsUndoHandshake:
		{
			PLAYER_UNIQUE_TYPE UniquePlayerId; TsRepReader << UniquePlayerId;
			uint64 EndpointGeneration; TsRepReader << EndpointGeneration;
			uint64 PrimarySessionToken; TsRepReader << PrimarySessionToken;
			WithEndpointRouteActive(
				UniquePlayerId,
				EndpointGeneration,
				PrimarySessionToken,
				[&]()
				{
			if (!FServerBroadcastClientsData::Get().UndoHandshake(
				UniquePlayerId, EndpointGeneration, PrimarySessionToken))
			{
				return;
			}
			// Client resets CachedLastDividedPacketID to 0 on every server Hello it responds to
			// (ClientResponseHelloToServer), which is what follows an UndoHandshake. Mirror that on
			// the server so the divided-packet watermark stays in lockstep across reconnect.
			FTsRep::Instance().RequestDividedPacketIdReset(UniquePlayerId);
			// The watermark reset makes every cached divided packet unreachable (the client will never
			// report a pre-reset ID as missing) while its key still blocks the ID the next allocation
			// hands out. Drop them here so the reset leaves no stale keys behind.
			FServerBroadcastClientsData::Get().ClearAllCachedDividedPacketData(UniquePlayerId);
				});
		}
		break;
	case C_ServerBroadcastClientsDisconnectNow:
		{
			PLAYER_UNIQUE_TYPE UniquePlayerId; TsRepReader << UniquePlayerId;
			uint64 EndpointGeneration; TsRepReader << EndpointGeneration;
			uint64 PrimarySessionToken; TsRepReader << PrimarySessionToken;
			WithEndpointRouteActive(
				UniquePlayerId,
				EndpointGeneration,
				PrimarySessionToken,
				[&]()
				{
			if (!FServerBroadcastClientsData::Get().UndoHandshake(
				UniquePlayerId, EndpointGeneration, PrimarySessionToken))
			{
				return;
			}
			// To Server.
			FTsRep::Instance().RequestDividedPacketIdReset(UniquePlayerId);
			// Same pairing as C_ServerBroadcastClientsUndoHandshake: watermark reset invalidates the
			// cached divided packets, so they go with it.
			FServerBroadcastClientsData::Get().ClearAllCachedDividedPacketData(UniquePlayerId);
				});
		}
		break;
	case C_RemoveByPlayerUniqueIdToALL:
		{
			PLAYER_UNIQUE_TYPE UniquePlayerId; TsRepReader << UniquePlayerId;
			uint64 EndpointGeneration; TsRepReader << EndpointGeneration;
			uint64 EndpointPrimarySessionToken; TsRepReader << EndpointPrimarySessionToken;
			uint64 CleanupPrimarySessionToken; TsRepReader << CleanupPrimarySessionToken;
			WithExactEndpointRouteRemoving(
				UniquePlayerId,
				EndpointGeneration,
				EndpointPrimarySessionToken,
				[&]()
				{
					// 1. Undo Handshake so that this Client will Not receive any more data.
					FServerBroadcastClientsData::Get().Destroy(
						UniquePlayerId, EndpointGeneration, EndpointPrimarySessionToken);
				});
			WithEndpointRouteCleanup(
				UniquePlayerId,
				EndpointGeneration,
				EndpointPrimarySessionToken,
				CleanupPrimarySessionToken,
				[&]()
				{
					// Player-wide archive state belongs to the cleanup primary, not merely the
					// predecessor's local route. A successor registration revokes this half.
					HandleRemoveByPlayerUniqueIdToAll(UniquePlayerId);
				});
		}
		break;
	default:
		// Not a control-lifecycle command; should not be routed to the priority lane. Ignore --
		// the data lane handles non-control types. A control type landing here would mean
		// IsQueueControlLifecycleCommand and this switch drifted out of sync.
		break;
	}
}

void FTsRepRunnable::ServerTickCommonPendingData()
{
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickCommonPendingData);
	if (IsTriggerEnabled(ERepFun_Variables))
	{
		// Limit router pending data processing
		int32 routerItemsProcessed = 0;
		while (const auto* PendingData = PendingRouterCommonPendingDataList.Pop())
		{
			auto PendingDataType = PendingData->Type;
			auto PendingDataSize = PendingData->DataSize;
			for (const auto ThreadType : FTsRep::Thread().GetActiveThreadTypes())
			{
				auto* Thread = FTsRep::Thread()[ThreadType];
				if (LIKELY(Thread != nullptr)) {
					Thread->PushCommonPendingData(PendingDataType, PendingData->GetData(), PendingDataSize);
				}
			}
			delete PendingData;

			// Check execution count limit
			if (GMaxPendingDataPerTick > 0 && ++routerItemsProcessed >= GMaxPendingDataPerTick)
			{
				// Router-relay drain truncated: this is the stage that fans C_ServerBroadcastClients
				// commands out to every thread, so a truncation here directly delays that fan-out.
				++PendingQueueTruncationCount;
				UE_LOG(LogTsRepThread, Warning, TEXT("%s Router pending data (%d) processing limit reached: %d"), *ThreadName, PendingDataType, GMaxPendingDataPerTick);
				break;
			}
		}
	}

	// Priority lane: drain connection-lifecycle control commands FULLY every tick, before the data
	// lane. These are O(players) (Add/Remove/AcceptConnection/UndoHandshake/DisconnectNow/
	// RemoveByPlayerUniqueIdToALL/GameThreadDisconnectClient -- a few per second), so an unbounded
	// drain costs nothing and guarantees each one processes within a tick of being pushed, never
	// stalled behind the data lane (measured 112s control-cmd wait when the data lane backed up to
	// 210k under the type-50 flood). Routed here at push time by PushCommonPendingData.
	while (const auto* PendingData = PendingControlPendingDataList.Pop())
	{
		ProcessControlLifecycleCommand(PendingData);
		delete PendingData;
	}

	// Limit common pending data processing
	// Sample the pre-drain queue depth so the zombie census can correlate backpressure (mass actor
	// spawn / high bandwidth) with divergent/orphan entries. This is the queue whose truncation
	// reorders C_ServerBroadcastClients Add/Remove commands across the per-thread singletons.
	if (const int32 PreDrainDepth = PendingCommonPendingDataList.Num(); PreDrainDepth > PendingQueueDepthPeak)
	{
		PendingQueueDepthPeak = PreDrainDepth;
	}
	int32 itemsProcessed = 0;
	while (const auto* PendingData = PendingCommonPendingDataList.Pop())
	{
		FTsRepReader TsRepReader(PendingData->GetData(), PendingData->DataSize, false);
		auto PendingDataType = PendingData->Type;
#if !UE_BUILD_SHIPPING
		// Backpressure metric: how long this command waited in the queue, and which type is spending
		// the drain budget. Single-threaded on this drain loop -> no synchronization needed.
		{
			const float WaitSeconds = static_cast<float>(FPlatformTime::Seconds() - PendingData->PushTimeSeconds);
			const uint8 TypeIdx = static_cast<uint8>(PendingDataType);
			++PendingProcessedByType[TypeIdx];
			if (WaitSeconds > PendingMaxWaitByType[TypeIdx])
			{
				PendingMaxWaitByType[TypeIdx] = WaitSeconds;
			}
			if (IsQueueControlLifecycleCommand(PendingDataType))
			{
				++PendingControlCmdProcessed;
				PendingControlCmdSumWaitSeconds += WaitSeconds;
				if (WaitSeconds > PendingControlCmdMaxWaitSeconds)
				{
					PendingControlCmdMaxWaitSeconds = WaitSeconds;
				}
			}
		}
#endif // !UE_BUILD_SHIPPING
		switch (PendingDataType)
		{
		case CMsg_HandShake:
			{
				PLAYER_UNIQUE_TYPE UniquePlayerId;
				TsRepReader << UniquePlayerId;
				uint64 EndpointGeneration;
				TsRepReader << EndpointGeneration;
				uint64 PrimarySessionToken;
				TsRepReader << PrimarySessionToken;
				if (IsTriggerEnabled(ERepFun_Connections))
				{
					WithEndpointRouteActive(
						UniquePlayerId,
						EndpointGeneration,
						PrimarySessionToken,
						[&]()
						{
					if (!FServerBroadcastClientsData::Get().OwnsRoute(
						UniquePlayerId, EndpointGeneration, PrimarySessionToken))
					{
						return;
					}
					SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickReceivedMessage4_2_5)
					// Received Handshake respond from the Client.
					PUSH_3_PARAMS_ALL_THREADS(
						C_ServerBroadcastClientsAcceptConnection,
						UniquePlayerId,
						EndpointGeneration,
						PrimarySessionToken);
					// Remove All Relevancies.
					// PUSH_1_PARAMS_OBJ_PLAYER_RPC_THREADS(C_RemovePlayerAllObjsRelevancy, UniquePlayerId);
					// Don't remember to add to Connections.
						});
				}
			}
			break;
		case CMsg_ObjSpecifyAck:
		{
			OBJECT_UNIQUE_TYPE ObjUniqueId;
			TsRepReader << ObjUniqueId;
			PLAYER_UNIQUE_TYPE UniquePlayerId;
			TsRepReader << UniquePlayerId;
			uint16 PropertyIndex;
			TsRepReader << PropertyIndex;
			uint64 EndpointGeneration;
			TsRepReader << EndpointGeneration;
			uint64 PrimarySessionToken;
			TsRepReader << PrimarySessionToken;
			WithEndpointRouteActive(
				UniquePlayerId,
				EndpointGeneration,
				PrimarySessionToken,
				[&]()
				{
					if (IsTriggerInRange(ERepFun_ObjPlayer_Tier1, ERepFun_ObjPlayer_TierMax))
					{
						GetObjSpecifyTsRepArchive(ObjUniqueId)->Ack(UniquePlayerId, PropertyIndex);
						if (LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID(UniquePlayerId))
						{
							FString Ip;
							uint16 Port;
							FTsRepUtils::GetIPAndPortFromUniqueNumber(UniquePlayerId, Ip, Port);
							UE_LOG(LogTsRepThread, Log, TEXT("%s [Ack] Obj[%d] property index[%d] acked by the client[%llu](%s:%u)."),
								*ThreadName,
								ObjUniqueId,
								PropertyIndex,
								UniquePlayerId,
								*Ip, Port);
						}
						STAT_ADDITION(ObjAckedCount, 1)
					}
					else
					{
						// This runs on the router (Variables) thread, which is not in ObjPlayer range. The ack
						// only matters on the ONE tier that owns this player: players are sharded across tiers by
						// UniqueId % TiersCount (GetTriggerTypeByUniqueId), ack state is per-player on the obj
						// archive, and only the owning tier ever sends this obj to this player. Fanning to ALL
						// obj-player tiers (the old PUSH_3_PARAMS_OBJ_PLAYER_THREADS) was a 4x queue amplification
						// and made the 3 non-owning tiers create phantom obj archives via GetObjSpecifyTsRepArchive
						// -> AddObjSpecifyTsRepArchive that they never send. Under ack load this dominated the
						// data-lane drain (QueueBackpressure topDrained ObjSpecifyAck). Route to the owner only.
						if (const auto* Client = FServerBroadcastClientsData::Get().ServerBroadcastClients.Find(UniquePlayerId))
						{
							const ETsRepFunType RepFunToPlayer = GetTriggerTypeByUniqueId((*Client)->UniqueId);
							PushCommonPendingDataWith5Params(
								CMsg_ObjSpecifyAck,
								ObjUniqueId,
								UniquePlayerId,
								PropertyIndex,
								EndpointGeneration,
								PrimarySessionToken,
								RepFunToPlayer);
						}
					}
				});
			break;
		}
		case CMsg_GlobalAck:
			check(IsTriggerEnabled(ERepFun_Variables))
			{
				PLAYER_UNIQUE_TYPE UniquePlayerId;
				TsRepReader << UniquePlayerId;
				uint16 PropertyIndex;
				TsRepReader << PropertyIndex;
				uint64 EndpointGeneration;
				TsRepReader << EndpointGeneration;
				uint64 PrimarySessionToken;
				TsRepReader << PrimarySessionToken;
				WithEndpointRouteActive(
					UniquePlayerId,
					EndpointGeneration,
					PrimarySessionToken,
					[&]()
					{
						// It's Obj Free.
						FTsRep::Instance().GlobalRepArchive()->Ack(UniquePlayerId, PropertyIndex);
						STAT_ADDITION(GlobalAckedCount, 1)
						if (LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID(UniquePlayerId))
						{
							FString Ip;
							uint16 Port;
							FTsRepUtils::GetIPAndPortFromUniqueNumber(UniquePlayerId, Ip, Port);
							UE_LOG(LogTsRepThread, Log, TEXT("%s [Ack] [Global Scope] property index[%d] acked by the client[%llu](%s:%u)."),
								*ThreadName,
								PropertyIndex,
								UniquePlayerId,
								*Ip, Port);
						}
					});
			}
			break;
		case CMsg_PlayerSpecifyAck:
			check(IsTriggerEnabled(ERepFun_Variables))
			{
				PLAYER_UNIQUE_TYPE UniquePlayerId;
				TsRepReader << UniquePlayerId;
				uint16 PropertyIndex;
				TsRepReader << PropertyIndex;
				uint64 EndpointGeneration;
				TsRepReader << EndpointGeneration;
				uint64 PrimarySessionToken;
				TsRepReader << PrimarySessionToken;
				WithEndpointRouteActive(
					UniquePlayerId,
					EndpointGeneration,
					PrimarySessionToken,
					[&]()
					{
						if (auto TsRepArchive = GetPlayerSpecifyTsRepArchive(UniquePlayerId))
						{
							TsRepArchive->Ack(UniquePlayerId, PropertyIndex);
						}
						STAT_ADDITION(PlayerAckedCount, 1)
						if (LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID(UniquePlayerId))
						{
							FString Ip;
							uint16 Port;
							FTsRepUtils::GetIPAndPortFromUniqueNumber(UniquePlayerId, Ip, Port);
							UE_LOG(LogTsRepThread, Log, TEXT("%s [Ack] [Player Specify] property index[%d] acked by the client[%llu](%s:%u)."),
								*ThreadName,
								PropertyIndex,
								UniquePlayerId,
								*Ip, Port);
						}
					});
			}
			break;
		case C_RemoveTsRepArchive:
			{
				PLAYER_UNIQUE_TYPE UniquePlayerId;
				TsRepReader << UniquePlayerId;
				uint64 EndpointGeneration; TsRepReader << EndpointGeneration;
				uint64 EndpointPrimarySessionToken; TsRepReader << EndpointPrimarySessionToken;
				uint64 CleanupPrimarySessionToken; TsRepReader << CleanupPrimarySessionToken;
				WithEndpointRouteCleanupAuthority(
					UniquePlayerId,
					EndpointGeneration,
					EndpointPrimarySessionToken,
					CleanupPrimarySessionToken,
					[&](const uint64 AuthorizedCleanupPrimarySessionToken)
					{
				// Remove from Variables.
				if (IsTriggerEnabled(ERepFun_Variables) &&
					DoRemoveTsRepArchive(
						UniquePlayerId, EndpointGeneration,
						EndpointPrimarySessionToken,
						AuthorizedCleanupPrimarySessionToken))
				{
					if (LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID(UniquePlayerId))
					{
						FString Ip;
						uint16 Port;
						FTsRepUtils::GetIPAndPortFromUniqueNumber(UniquePlayerId, Ip, Port);
						UE_LOG(LogTsRepThread, Log, TEXT("%s Obj TsRepArchive for [%llu](%s:%u) has Removed."), *ThreadName, UniquePlayerId, *Ip, Port);
					}
				}
				// Clean.
				for (const auto& ItrObjSpecify : TsRepArchiveList_ObjSpecify)
				{
					ItrObjSpecify.Value->RemoveAcked(UniquePlayerId);
				}
				// Remove Relevancy Caches.
				FObjGUIDCacheData::Get().RemoveRelevancy(UniquePlayerId);
				// Remove from RPC.
				ResetPlayerRouteBoundRPCStateForCleanup(
					UniquePlayerId,
					EndpointGeneration,
					EndpointPrimarySessionToken,
					AuthorizedCleanupPrimarySessionToken);
				// Remove Caches.
				CachedObjDataWriterMap.Remove(UniquePlayerId);
				CachedGlobalDataWriterMap.Remove(UniquePlayerId);
				CachedPlayerSpecifyDataWriterMap.Remove(UniquePlayerId);
					});
			}
			break;
		case C_RemoveObjTsRepArchiveByOwner:
			{
				PLAYER_UNIQUE_TYPE UniquePlayerId;
				TsRepReader << UniquePlayerId;
				uint64 EndpointGeneration; TsRepReader << EndpointGeneration;
				uint64 EndpointPrimarySessionToken; TsRepReader << EndpointPrimarySessionToken;
				uint64 CleanupPrimarySessionToken; TsRepReader << CleanupPrimarySessionToken;
				WithEndpointRouteCleanup(
					UniquePlayerId,
					EndpointGeneration,
					EndpointPrimarySessionToken,
					CleanupPrimarySessionToken,
					[&]()
					{
				TSet<OBJECT_UNIQUE_TYPE> ObjsUniqueIdsPendingToRemoved;
				for (const auto& ItrObjSpecify : TsRepArchiveList_ObjSpecify)
				{
					if (FObjGUIDCacheData::Get().ObjectGUIDLookupMap.Contains(ItrObjSpecify.Key))
					{
						auto OwnerPlayerUniqueId = FObjGUIDCacheData::Get().ObjectGUIDLookupMap[ItrObjSpecify.Key].OwnerPlayerUniqueId;
						if (OwnerPlayerUniqueId == UniquePlayerId)
						{
							// Owner is this Player.
							ObjsUniqueIdsPendingToRemoved.Add(ItrObjSpecify.Key);
						}
					}
				}
				for (auto FoundObjUniqueId : ObjsUniqueIdsPendingToRemoved)
				{
					if (FObjGUIDCacheData::Get().ObjectGUIDLookupMap.Contains(FoundObjUniqueId))
					{
						auto ObjNetGUID = FObjGUIDCacheData::Get().ObjectGUIDLookupMap[FoundObjUniqueId].NetGUID;
						if (ObjNetGUID.IsValid())
						{
							AsyncTask(ENamedThreads::GameThread,
								[ObjNetGUID, UniquePlayerId, EndpointGeneration,
									EndpointPrimarySessionToken,
									CleanupPrimarySessionToken]()
								{
									// Validate the teardown lease, then release the global lifecycle lock before
									// invoking engine actor destruction. Primary-session registration is also
									// game-thread-only, so it cannot interleave between this check and destruction.
									if (!FTsRep::Cache().IsEndpointRouteCleanupAuthorized(
										UniquePlayerId,
										EndpointGeneration,
										EndpointPrimarySessionToken,
										CleanupPrimarySessionToken))
									{
										return;
									}
									if (auto NetDriver = Cast<UGameNetDriver>(FTsRep::Cache().NetDriver);
										NetDriver && NetDriver->GuidCache.IsValid())
									{
										if (auto Actor = Cast<AActor>(NetDriver->GuidCache->GetObjectFromNetGUID(ObjNetGUID, true)))
										{
											if (GIsDestroyPawnControllerEnabled)
											{
												if (auto Pawn = Cast<APawn>(Actor))
												{
													// Destroy the controller if it exists
													if (AController* Controller = Pawn->GetController())
													{
														// Destroy the player state if it exists
														if (APlayerState* PS = Controller->PlayerState)
														{
															UE_LOG(LogTsRepThread, Log, TEXT("Destroying PlayerState[%s] for Pawn[%s] with Controller[%s]."),
																*PS->GetName(),
																*Pawn->GetName(),
																*Controller->GetName());
															Controller->PlayerState = nullptr;
															Actor->GetWorld()->DestroyActor(PS);
														}
														UE_LOG(LogTsRepThread, Log, TEXT("Destroying Controller[%s] for Pawn[%s]."),
															*Controller->GetName(),
															*Pawn->GetName());
														Pawn->Controller = nullptr;
														Actor->GetWorld()->DestroyActor(Controller);
													}
												}
											}
											Actor->GetWorld()->DestroyActor(Actor);
										}
									}
								});
						}
					}
					FTsRepUtils::RemoveLocation(FoundObjUniqueId);
					if (TsRepArchiveList_ObjSpecify.Remove(FoundObjUniqueId) > 0)
					{
// Object removed; update the active count.
						--NumActiveObjs;
					}
					TsRepArchiveList_PlayerSpecify.Remove(FoundObjUniqueId);
					InvalidArchiveObjs.Remove(FoundObjUniqueId);
				}
					});
			}
			break;
		/*case C_SavePlayerLocation:
			{
				PLAYER_UNIQUE_TYPE UniquePlayerId;
				TsRepReader << UniquePlayerId;
				FVector Location;
				TsRepReader << Location;
				FTsRepUtils::SaveLocation(UniquePlayerId, Location);
			}
			break;*/
		case C_RemoveGridLocation:
			{
				PLAYER_UNIQUE_TYPE UniquePlayerId;
				TsRepReader << UniquePlayerId;
				uint64 EndpointGeneration; TsRepReader << EndpointGeneration;
				uint64 EndpointPrimarySessionToken; TsRepReader << EndpointPrimarySessionToken;
				uint64 CleanupPrimarySessionToken; TsRepReader << CleanupPrimarySessionToken;
				WithEndpointRouteCleanup(
					UniquePlayerId,
					EndpointGeneration,
					EndpointPrimarySessionToken,
					CleanupPrimarySessionToken,
					[&]()
					{
						FTsRepUtils::RemoveLocation(UniquePlayerId);
						// Also remove this player from the cached batch to prevent stale location updates.
						CachedBatchPlayerGridLocations.RemoveAll(
							[UniquePlayerId](const FPlayerUniqueIdVectorPair& Pair)
							{
								return Pair.PlayerUniqueId == UniquePlayerId;
							});
					});
			}
			break;
		case C_AddTsRepNetGUIDPairData:
			{
				SCOPE_CYCLE_COUNTER(STAT_TsRepThread_AddTsRepNetGUIDPairData1)
				OBJECT_UNIQUE_TYPE UniqueObjId;
				TsRepReader << UniqueObjId;
				FTsRepNetGUIDPairData TsRepNetGUIDPairData;
				TsRepReader << TsRepNetGUIDPairData;
				check(TsRepNetGUIDPairData.NetGUID.IsValid())
				FObjGUIDCacheData::Get().Set(UniqueObjId, TsRepNetGUIDPairData);
				SCOPE_CYCLE_COUNTER(STAT_TsRepThread_AddTsRepNetGUIDPairData2)
				// Debug for Replay.
				if (IsTriggerEnabled(ERepFun_Replay))
				{
					CachedObjectGUIDLookupMap.FindOrAdd(UniqueObjId) = TsRepNetGUIDPairData;
				}
				SCOPE_CYCLE_COUNTER(STAT_TsRepThread_AddTsRepNetGUIDPairData3);
				if (TsRepNetGUIDPairData.OuterNetGUID.ObjectId > 0)
				{
					FObjGUIDCacheData::Get().AddChild(TsRepNetGUIDPairData.OuterNetGUID, TsRepNetGUIDPairData.NetGUID);
				}
				if (GIsTsRepThreadDebugEnabled)
				{
					UE_LOG(LogTsRepThread, Log, TEXT("%s [C_AddTsRepNetGUIDPairData] GUIDPairData[%s] for ObjUniqueId[%d] %s has Cached to LookUpList."),
						*ThreadName,
						*TsRepNetGUIDPairData.ToString(),
						UniqueObjId,
						*FObjGUIDCacheData::Get().GetObjName(UniqueObjId));
				}
			}
			break;
		case C_RemoveTsRepNetGUIDPairData:
			{
				OBJECT_UNIQUE_TYPE UniqueObjId;
				TsRepReader << UniqueObjId;
				FObjGUIDCacheData::Get().Remove(UniqueObjId);
			}
			break;
		case C_RemoveNetGUIDObjUniqueIdPairData:
			{
				FNetworkGUID NetGUID;
				TsRepReader << NetGUID;
				FObjGUIDCacheData::Get().Remove(NetGUID);
			}
			break;
		case C_ClearClientNetGUIDForPlayer:
			{
				// Runs on every rep thread. ClientTsRepNetGUID is
				// thread_local, so each thread must clear its own copy of this player's NetGUID acks/try-counts.
				PLAYER_UNIQUE_TYPE UniquePlayerId;
				TsRepReader << UniquePlayerId;
				uint64 EndpointGeneration; TsRepReader << EndpointGeneration;
				uint64 EndpointPrimarySessionToken; TsRepReader << EndpointPrimarySessionToken;
				uint64 CleanupPrimarySessionToken; TsRepReader << CleanupPrimarySessionToken;
				WithEndpointRouteCleanup(
					UniquePlayerId,
					EndpointGeneration,
					EndpointPrimarySessionToken,
					CleanupPrimarySessionToken,
					[&]()
					{
						FTsRep::Instance().ClientTsRepNetGUID()->Clear(UniquePlayerId);
					});
			}
			break;
		case C_ServerBroadcastClientsAdd:
			// Control command: routed to the priority lane at push time; this fallback delegates to the shared handler (ProcessControlLifecycleCommand) for single-source-of-truth handling.
			ProcessControlLifecycleCommand(PendingData);
			break;
		case C_ServerBroadcastClientsRemove:
			// Control command: routed to the priority lane at push time; this fallback delegates to the shared handler (ProcessControlLifecycleCommand) for single-source-of-truth handling.
			ProcessControlLifecycleCommand(PendingData);
			break;
		case C_GameThreadDisconnectClient:
			// Control command: routed to the priority lane at push time; this fallback delegates to the shared handler (ProcessControlLifecycleCommand) for single-source-of-truth handling.
			ProcessControlLifecycleCommand(PendingData);
			break;
		case C_ServerBroadcastClientsClearObj:
			{
				PLAYER_UNIQUE_TYPE UniquePlayerId;
				TsRepReader << UniquePlayerId;
				OBJECT_UNIQUE_TYPE ObjUniqueId;
				TsRepReader << ObjUniqueId;

				// Remove this Obj from Grid System.
				FTsRepUtils::RemoveLocation(ObjUniqueId);

				if (IsTriggerEnabled(ERepFun_Variables))
				{
					// Find if it's any caches with this ObjUniqueId
					/*
					for (auto& Item : HashmapUniquePlayerId2ObjUniqueId)
					{
						if (Item.Key == ObjUniqueId)
						{
							// Do remove this PlayerTsRepArchive now because this Pawn Obj is deleted.
							for (auto& Pair : Item.Value)
							{
								auto PlayerUniqueIdToRemove = Pair.Key;
								// Marked as Killed.
								Pair.Value = true;
								if (TsRepArchiveList_PlayerSpecify.Remove(PlayerUniqueIdToRemove))
								{
									FString Ip;
									uint16 Port;
									FTsRepUtils::GetIPAndPortFromUniqueNumber(PlayerUniqueIdToRemove, Ip, Port);
									UE_LOG(LogTsRepThread, Warning, TEXT("%s PlayerUniqueId[%llu](%s:%u) removed because of Ref. ObjTsReparchive[%u] removed."),
										*ThreadName,
										PlayerUniqueIdToRemove,
										*Ip, Port,
										ObjUniqueId);
								}
							}
						}
					}*/
					// Remove from Caches.
					// HashmapUniquePlayerId2ObjUniqueId.Remove(ObjUniqueId);
					// Remove Archive of Player.
					TsRepArchiveList_PlayerSpecify.Remove(ObjUniqueId);
				}
				/*
				if (UniquePlayerId > 0)
				{
					FServerBroadcastClientsData::Get().ClearObj(UniquePlayerId, ObjUniqueId);
				}
				else
				{
					FServerBroadcastClientsData::Get().ClearObj(ObjUniqueId);
				}*/
				if (TsRepArchiveList_ObjSpecify.Remove(ObjUniqueId) > 0)
				{
// Object removed; update the active count.
					--NumActiveObjs;
				}
				InvalidArchiveObjs.Remove(ObjUniqueId);
			}
			break;
		case C_SavePlayerGridLocation:
			{
				TArray<FPlayerUniqueIdVectorPair> BatchPlayerGridLocations;
				TsRepReader << BatchPlayerGridLocations;
				bool OutNeibourHoodChanged = false;
				TSet<uint32> OutOpObjs;
				for (auto& Item : BatchPlayerGridLocations)
				{
					// Save Space Grids System.
					FTsRepUtils::SavePlayerLocation(Item.PlayerUniqueId, Item.Location, OutNeibourHoodChanged, OutOpObjs);
					if (Item.ObjUniqueId > 0)
					{
						FTsRepUtils::SaveObjLocation(Item.ObjUniqueId, Item.Location, OutNeibourHoodChanged);
						// Also save to Related Component's Locations.
						TSet<OBJECT_UNIQUE_TYPE> OutComponentObjects;
						FObjGUIDCacheData::Get().GetComponentObjects(Item.ObjUniqueId, OutComponentObjects);
						for (auto& OutComponentUniqueId : OutComponentObjects)
						{
							FTsRepUtils::SaveObjLocation(OutComponentUniqueId, Item.Location, OutNeibourHoodChanged);
						}
					}
				}
			}
			break;
		case C_MarkObjBegunPlay:
			{
				IsTriggerInRange(ERepFun_ObjPlayer_Tier1, ERepFun_ObjPlayer_TierMax);
				OBJECT_UNIQUE_TYPE OutObjUniqueId;
				TsRepReader << OutObjUniqueId;
				if (GIsInvalidAddNetTypeOptimizationEnabled)
				{
					TMap<FString, FServerAddNetTypeData> AddNetTypeDataList;
					FTsRep::Cache().ObjsPendingAddNetType.Find(OutObjUniqueId, AddNetTypeDataList);
					for (auto& Entry : AddNetTypeDataList)
					{
						ProcessPendingAddNetTypeList(&Entry.Value);
					}
					const FString OutObjName = FObjGUIDCacheData::Get().GetObjName(OutObjUniqueId);
					if (TsRepArchiveList_ObjSpecify.Contains(OutObjUniqueId)) // TEXT("%s C_MarkObjBegunPlay %u(%s) Not Exists."), *ThreadName, OutObjUniqueId, *OutObjName
					{
						TsRepArchiveList_ObjSpecify[OutObjUniqueId]->MarkBegunPlay();
					}
					else
					{
						// This should consider as a invalid Archive, just remove it.
						if (!InvalidArchiveObjs.Contains(OutObjUniqueId))
						{
							UE_LOG(LogTsRep, Warning, TEXT("%s Archive for Obj[%u(%s)] not exists yet."), ANSI_TO_TCHAR(__FUNCTION__), OutObjUniqueId, *OutObjName);
						}
						InvalidArchiveObjs.Add(OutObjUniqueId);
					}
				}
				else
				{
					GetObjSpecifyTsRepArchive(OutObjUniqueId)->MarkBegunPlay();
				}
			}
			break;
		case C_SaveObjGridLocation:
			{
				TArray<FObjUniqueIdVectorPair> CachedBatchObjGridLocations;
				TsRepReader << CachedBatchObjGridLocations;
				check(CachedBatchObjGridLocations.Num() > 0);
				for (auto& Item : CachedBatchObjGridLocations)
				{
					// Save Space Grids System.
					bool OutNeibourHoodChanged = false;
					FTsRepUtils::SaveObjLocation(Item.ObjUniqueId, Item.Location, OutNeibourHoodChanged);
					// Also save to Related Component's Locations.
					TSet<OBJECT_UNIQUE_TYPE> OutComponentObjects;
					FObjGUIDCacheData::Get().GetComponentObjects(Item.ObjUniqueId, OutComponentObjects);
					for (auto& OutComponentUniqueId : OutComponentObjects)
					{
						FTsRepUtils::SaveObjLocation(OutComponentUniqueId, Item.Location, OutNeibourHoodChanged);
					}
				}
			}
			break;
		case C_ServerBroadcastClientsUpdateLastActiveTimeSeconds:
			{
				check(IsTriggerEnabled(ERepFun_Connections));
				PLAYER_UNIQUE_TYPE UniquePlayerId;
				TsRepReader << UniquePlayerId;
				FServerBroadcastClientsData::Get().UpdateLastActiveTimeSeconds(UniquePlayerId);
			}
			break;
		/*case C_ServerBroadcastClientsUpdatePlayerLocation:
			{
				PLAYER_UNIQUE_TYPE UniquePlayerId;
				TsRepReader << UniquePlayerId;
				FVector Location;
				TsRepReader << Location;
				FServerBroadcastClientsData::Get().UpdatePlayerLocation(UniquePlayerId, Location);
			}
			break;
		case C_ServerBroadcastClientsClearObjRelevancy:
			{
				uint64 CurrentFrameCounter;
				TsRepReader << CurrentFrameCounter;
				FServerBroadcastClientsData::Get().ClearObjRelevancy(CurrentFrameCounter);
			}
			break;
		case C_ServerBroadcastClientsAddRelevancyObj:
		case C_ServerBroadcastClientsAddRelevancyObjWithLocation:
			{
				PLAYER_UNIQUE_TYPE UniquePlayerId;
				TsRepReader << UniquePlayerId;
				OBJECT_UNIQUE_TYPE ObjUniqueId;
				TsRepReader << ObjUniqueId;
				uint64 CurrentFrameCounter;
				TsRepReader << CurrentFrameCounter;

				SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickRelecancy1)

				// Save Relevancy.
				if (FServerBroadcastClientsData::Get().AddRelevancyObj(UniquePlayerId, ObjUniqueId, CurrentFrameCounter) ||
					GIsAlwaysResendObjPropertiesWhenAddRelevancyDebugEnabled)
				{
					if (IsTriggerEnabled(ERepFun_ObjRelevancy))
					{
						SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickRelecancy2)
						// Return true means it's a newly added Relevancy.
						FTsRep::GetTsThread(ERepFun_Variables)->RequestResendObjectProperties(UniquePlayerId, ObjUniqueId, 0, 0, 0);
					}
				}

				SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickRelecancy3)

				if (PendingDataType == C_ServerBroadcastClientsAddRelevancyObjWithLocation)
				{
					FVector Location;
					TsRepReader << Location;
					// Save to Client Caches.
					FServerBroadcastClientsData::Get().UpdatePlayerLocation(UniquePlayerId, Location);
					// Save Space Grids System.
					FTsRepUtils::SaveLocation(UniquePlayerId, Location);
				}
			}
			break;*/
		case C_ServerBroadcastClientsAcceptConnection:
			// Control command: routed to the priority lane at push time; this fallback delegates to the shared handler (ProcessControlLifecycleCommand) for single-source-of-truth handling.
			ProcessControlLifecycleCommand(PendingData);
			break;
		case C_ServerBroadcastClientsUndoHandshake:
			// Control command: routed to the priority lane at push time; this fallback delegates to the shared handler (ProcessControlLifecycleCommand) for single-source-of-truth handling.
			ProcessControlLifecycleCommand(PendingData);
			break;
		case C_ServerBroadcastClientsDisconnectNow:
			// Control command: routed to the priority lane at push time; this fallback delegates to the shared handler (ProcessControlLifecycleCommand) for single-source-of-truth handling.
			ProcessControlLifecycleCommand(PendingData);
			break;
		case C_ServerCreateClientSocket:
			ProcessControlLifecycleCommand(PendingData);
			break;
		case C_RemoveByPlayerUniqueIdToALL:
			// Control command: routed to the priority lane at push time; this fallback delegates to the shared handler (ProcessControlLifecycleCommand) for single-source-of-truth handling.
			ProcessControlLifecycleCommand(PendingData);
			break;
		case C_ResetClientObjDataStreamOnTravel:
			{
				PLAYER_UNIQUE_TYPE UniquePlayerId;
				TsRepReader << UniquePlayerId;
				ResetClientObjDataStreamOnTravel(UniquePlayerId);
			}
			break;
		case C_SaveConnectionToObjUniqueId:
			{
				check(IsTriggerEnabled(ERepFun_Variables))
				PLAYER_UNIQUE_TYPE UniquePlayerId;
				TsRepReader << UniquePlayerId;
				OBJECT_UNIQUE_TYPE ObjUniqueId;
				TsRepReader << ObjUniqueId;
				// HashmapUniquePlayerId2ObjUniqueId.FindOrAdd(ObjUniqueId).Remove(TPair<uint64, bool>(UniquePlayerId, true));
				// HashmapUniquePlayerId2ObjUniqueId.FindOrAdd(ObjUniqueId).Add(TPair<uint64, bool>(UniquePlayerId, false));
				HashmapPlayerUniqueId2ObjUniqueId.FindOrAdd(UniquePlayerId) = ObjUniqueId;
			}
			break;
		case C_PrintObjTsRepArchives:
		case C_PrintObjTsRepArchivesHasNeighboring:
			{
				PLAYER_UNIQUE_TYPE FromPlayerUniqueId;
				TsRepReader << FromPlayerUniqueId;
				FString DestinationFolder;
				TsRepReader << DestinationFolder;

				const bool bNeighbouringOnly = (PendingDataType == C_PrintObjTsRepArchivesHasNeighboring);
				const FString Str = BuildObjTsRepArchivesString(FromPlayerUniqueId, bNeighbouringOnly);
				const FString FileName = bNeighbouringOnly
					? FString::Printf(TEXT("ObjTsRepArchives_Neighboring_%s"), *ThreadName)
					: FString::Printf(TEXT("ObjTsRepArchives_%s"), *ThreadName);
				FTsRepUtils::SaveToFile(FileName, Str, DestinationFolder);
			}
			break;
		case C_PrintRepNetGUIDPairData:
			{
				FString DestinationFolder;
				TsRepReader << DestinationFolder;
				FTsRepUtils::SaveToFile(FString::Printf(TEXT("RepNetGUIDPairData_%s"), *ThreadName), FObjGUIDCacheData::Get().ToString(), DestinationFolder);
			}
			break;
		case C_PrintServerBroadcastClients:
			{
				PLAYER_UNIQUE_TYPE PlayerUniqueId;
				TsRepReader << PlayerUniqueId;
				FString DestinationFolder;
				TsRepReader << DestinationFolder;
				FString Str;
				if (PlayerUniqueId == 0)
				{
					for (auto& TargetPlayerUniqueId : FServerBroadcastClientsData::Get().GetKeys())
					{
						Str.Append(TEXT("\n===========================================================\n"));
						Str.Append(FServerBroadcastClientsData::Get().ToString(TargetPlayerUniqueId));
					}
				}
				else
				{
					Str.Append(FServerBroadcastClientsData::Get().ToString(PlayerUniqueId));
				}
				UE_LOG(LogTsRepThread, Log, TEXT("%s %s"), *ThreadName, *Str);
				FTsRepUtils::SaveToFile(FString::Printf(TEXT("ServerBroadcastClients_%s"), *ThreadName), Str, DestinationFolder);
			}
			break;
		case C_PrintPropertyByName:
			{
				FString CmdValue;
				TsRepReader << CmdValue;
				FString DestinationFolder;
				TsRepReader << DestinationFolder;
				TArray<uint64> OutObjNetGUIDValue;
				PrintPropertyByName(CmdValue, OutObjNetGUIDValue);
				TArray<FString> Guids;
				Guids.Reserve(OutObjNetGUIDValue.Num());
				for (const uint64 Number : OutObjNetGUIDValue)
				{
					Guids.Add(LexToString(Number));
				}
				UE_LOG(LogTsRepThread, Log, TEXT("Property %s GUIDs: %s"), *CmdValue, *FString::Join(Guids, TEXT(",")));
			}
			break;
		case C_DumpUniversalGridSystem:
			{
				FString InDestinationPath;
				TsRepReader << InDestinationPath;

				FTsRepUtils::DumpUniversalGridSystem(InDestinationPath, ThreadName);
			}
			break;
		case C_PrintAllRepDiagnostics:
			{
				PLAYER_UNIQUE_TYPE FromPlayerUniqueId;
				TsRepReader << FromPlayerUniqueId;
				FString DestinationFolder;
				TsRepReader << DestinationFolder;

				// Build this thread's fragment containing all five datasets. Per-thread singletons
				// (FServerBroadcastClientsData, FObjGUIDCacheData, FAllocatedLocationGridsData) and the
				// per-runnable TsRepArchiveList_ObjSpecify are only readable here, on the worker thread
				// that owns them - the game thread's TThreadSingleton instances are empty/foreign.
				FString Fragment;
				Fragment += FString::Printf(TEXT("########## BEGIN THREAD: %s ##########\n"), *ThreadName);
				Fragment += BuildObjTsRepArchivesString(FromPlayerUniqueId, /*bNeighbouringOnly=*/false);
				Fragment += BuildObjTsRepArchivesString(FromPlayerUniqueId, /*bNeighbouringOnly=*/true);
				// ServerBroadcastClients: dump ALL clients (only the Main/connection thread populates
				// this singleton; other workers emit an empty block, which is fine). Mirrors the
				// PlayerUniqueId==0 branch of the C_PrintServerBroadcastClients handler.
				{
					FString BroadcastStr;
					for (auto& TargetPlayerUniqueId : FServerBroadcastClientsData::Get().GetKeys())
					{
						BroadcastStr.Append(TEXT("\n===========================================================\n"));
						BroadcastStr.Append(FServerBroadcastClientsData::Get().ToString(TargetPlayerUniqueId));
					}
					Fragment += BroadcastStr;
				}
				// NetGUID pair cache (FObjGUIDCacheData TThreadSingleton - per thread).
				Fragment += FObjGUIDCacheData::Get().ToString();
				// Per-thread grid parts (Players/Objects/Neighbours/AlwaysRelevancy). The global
				// name/location maps are emitted once by the collector on the game thread.
				Fragment += FTsRepUtils::BuildUniversalGridSystemString();
				Fragment += FString::Printf(TEXT("########## END THREAD: %s ##########\n\n"), *ThreadName);

				// Marshal the fragment to the game thread. All AsyncTask(GameThread) lambdas run
				// serially on the game thread, so the collector's append/check is race-free.
				// Copy ThreadName to a local: it is a member, which cannot be captured directly.
				// Capture by mutable value so AddFragment can move both args.
				FString LocalThreadName = ThreadName;
				AsyncTask(ENamedThreads::GameThread, [LocalThreadName = MoveTemp(LocalThreadName), Fragment = MoveTemp(Fragment)]() mutable
				{
					FAllRepDiagnosticsCollector::Get().AddFragment(MoveTemp(LocalThreadName), MoveTemp(Fragment));
				});
			}
			break;
		case C_NetTypeCachedDataWriterWrite:
			{
				check(IsTriggerEnabled(ERepFun_Replay));
				static thread_local TMap<uint64, TSet<FString>> sCachedUniqueIds;
				FServerAddNetTypeData ServerAddNetTypeData;
				TsRepReader << ServerAddNetTypeData;
				FString IdKey = FString::Printf(TEXT("%s_%u"), *ServerAddNetTypeData.Key, static_cast<uint32>(ServerAddNetTypeData.RawDataType));
				if (ServerAddNetTypeData.UniqueID == 0
					|| !(sCachedUniqueIds.Contains(ServerAddNetTypeData.UniqueID) && sCachedUniqueIds[ServerAddNetTypeData.UniqueID].Contains(IdKey))
					)
				{
					ServerAddNetTypeData.Write(NetTypeCachedDataWriter);
// Update server statistics.
					STAT_SET_VALUE(ReplayCachesBytes, NetTypeCachedDataWriter.GetDataSize());
					// Stats END
					sCachedUniqueIds.FindOrAdd(ServerAddNetTypeData.UniqueID).Add(IdKey);
				}
			}
			break;
		case C_SavePlayerObjRelevancy:
			{
				check(IsTriggerInRange(ERepFun_ObjPlayer_Tier1, ERepFun_ObjPlayer_TierMax) || IsTriggerEnabled(ERepFun_RPCs));
				TArray<FTsRepPlayerObjRelevancyRoute> BatchPlayerObjRelevancies;
				TsRepReader << BatchPlayerObjRelevancies;
				bool bForceNewlyAdded;
				TsRepReader << bForceNewlyAdded;
				for (const FTsRepPlayerObjRelevancyRoute& Item : BatchPlayerObjRelevancies)
				{
					const PLAYER_UNIQUE_TYPE UniquePlayerId =
						static_cast<uint64>(Item.RelevancyKey.GetMid()) << 32 |
						Item.RelevancyKey.GetLow();
					const OBJECT_UNIQUE_TYPE ObjUniqueId = Item.RelevancyKey.GetHigh();
					auto ApplyRelevancy = [&]()
					{
						TArray<uint32> OutPendingResendObjectIds;
						SaveNewlyAddedObjRelevancy(UniquePlayerId, ObjUniqueId, bForceNewlyAdded, OutPendingResendObjectIds);
						if (OutPendingResendObjectIds.Num() > 0 && FServerBroadcastClientsData::Get().ServerBroadcastClients.Contains(UniquePlayerId))
						{
							ETsRepFunType RepFunToPlayer = GetTriggerTypeByUniqueId(FServerBroadcastClientsData::Get().ServerBroadcastClients[UniquePlayerId]->UniqueId);
							if (IsTriggerEnabled(RepFunToPlayer))
							{
								// A forced relevancy update is an explicit recovery request (normally
								// Msg_NetGUIDNotAck). The object's initial send has just populated the
								// ordinary 10-second resend cache, so applying that cache here would drop
								// the only recovery response for a missing reliable property.
								FTsRep::Thread()[RepFunToPlayer]->RequestResendObjectsProperties(
									UniquePlayerId, OutPendingResendObjectIds, 0,
									Item.EndpointGeneration, Item.PrimarySessionToken, bForceNewlyAdded);
							}
						}
					};
					if (Item.EndpointGeneration != 0 && Item.PrimarySessionToken != 0)
					{
						WithEndpointRouteActive(
							UniquePlayerId,
							Item.EndpointGeneration,
							Item.PrimarySessionToken,
							ApplyRelevancy);
					}
					else if (Item.EndpointGeneration == 0 && Item.PrimarySessionToken == 0)
					{
						// Server-authoritative producers are intentionally session-independent.
						ApplyRelevancy();
					}
				}
			}
			break;
		case C_RemovePlayerSpecificObjRelevancy:
			{
				check(IsTriggerInRange(ERepFun_ObjPlayer_Tier1, ERepFun_ObjPlayer_TierMax) || IsTriggerEnabled(ERepFun_RPCs));
				PLAYER_UNIQUE_TYPE UniquePlayerId;
				TsRepReader << UniquePlayerId;
				OBJECT_UNIQUE_TYPE ObjUniqueId;
				TsRepReader << ObjUniqueId;
				FObjGUIDCacheData::Get().RemoveRelevancy(UniquePlayerId, ObjUniqueId);
				TSet<OBJECT_UNIQUE_TYPE> OutComponentObjects;
				FObjGUIDCacheData::Get().GetComponentObjects(ObjUniqueId, OutComponentObjects);
				for (auto& OutComponentUniqueId : OutComponentObjects)
				{
					FObjGUIDCacheData::Get().RemoveRelevancy(UniquePlayerId, OutComponentUniqueId);
				}
				// Clear Caches.
				FUInt96 KeyToRemove = { UniquePlayerId, ObjUniqueId };
				sCachedPlayerObjsLastPushingTime.Remove(KeyToRemove);
				sRecentResendObjPropertiesMap.Remove(KeyToRemove);
			}
			break;
		case C_RemovePlayerAllObjsRelevancy:
			{
				check(IsTriggerInRange(ERepFun_ObjPlayer_Tier1, ERepFun_ObjPlayer_TierMax) || IsTriggerEnabled(ERepFun_RPCs));
				PLAYER_UNIQUE_TYPE UniquePlayerId;
				TsRepReader << UniquePlayerId;
				uint64 EndpointGeneration; TsRepReader << EndpointGeneration;
				uint64 EndpointPrimarySessionToken; TsRepReader << EndpointPrimarySessionToken;
				uint64 CleanupPrimarySessionToken; TsRepReader << CleanupPrimarySessionToken;
				WithEndpointRouteCleanup(
					UniquePlayerId,
					EndpointGeneration,
					EndpointPrimarySessionToken,
					CleanupPrimarySessionToken,
					[&]()
					{
				for (const auto& ItrObjSpecify : TsRepArchiveList_ObjSpecify)
				{
					ItrObjSpecify.Value->RemoveAcked(UniquePlayerId);
				}
				FObjGUIDCacheData::Get().RemoveRelevancy(UniquePlayerId);
					});
			}
			break;
		case D_RemoveClientConnectionDebugCheck:
			{
				PLAYER_UNIQUE_TYPE UniquePlayerId;
				TsRepReader << UniquePlayerId;
				uint64 EndpointGeneration; TsRepReader << EndpointGeneration;
				uint64 EndpointPrimarySessionToken; TsRepReader << EndpointPrimarySessionToken;
				uint64 CleanupPrimarySessionToken; TsRepReader << CleanupPrimarySessionToken;
				WithEndpointRouteCleanup(
					UniquePlayerId,
					EndpointGeneration,
					EndpointPrimarySessionToken,
					CleanupPrimarySessionToken,
					[&]()
					{
				// This check is scheduled kDebugCheckDelayFrames after disconnect cleanup. The
				// UniquePlayerId is IP:port-derived, so a seamless travel / relogin reuses the SAME
				// id and legitimately repopulates every map inside the delay window (broadcast client
				// re-added, NetGUIDs re-acked, PlayerSpecify archive rebuilt). If the id is live again
				// by the time this fires, the maps are SUPPOSED to hold data — skip the check instead
				// of reporting a false "not removed" error.
				if (FServerBroadcastClientsData::Get().Contains(UniquePlayerId))
				{
					return;
				}
				for (const auto& Itr : TsRepArchiveList_ObjSpecify)
				{
					Itr.Value->DebugCheck(UniquePlayerId);
				}
				DEBUG_CHECK_TS_REP_ARCHIVE(TsRepArchiveList_PlayerSpecify, UniquePlayerId)
				DEBUG_CHECK_TS_REP_ARCHIVE(TsRepArchiveList_ObjSpecify, UniquePlayerId)
				DEBUG_CHECK_TS_REP_ARCHIVE(TsRPCArchiveList_PlayerSpecify, UniquePlayerId)
				DEBUG_CHECK_TS_REP_ARCHIVE(TsRPCArchivePrimarySessionBindings, UniquePlayerId)
				DEBUG_CHECK_TS_REP_ARCHIVE(FServerBroadcastClientsData::Get(), UniquePlayerId)
				DEBUG_CHECK_TS_REP_ARCHIVE(HashmapPlayerUniqueId2ObjUniqueId, UniquePlayerId)
				DEBUG_CHECK_TS_REP_ARCHIVE(DeferredDividedResendMap, UniquePlayerId)
				DEBUG_CHECK_TS_REP_ARCHIVE(DeferredRawResendMap, UniquePlayerId)
				if (FTsRep::Instance().ClientTsRepNetGUID()->ContainsPlayer(UniquePlayerId)) {
					UE_LOG(LogTsRepThread, Error, TEXT("[Thread: %d]UniqueId[%llu] not removed from ClientTsRepNetGUID."), FPlatformTLS::GetCurrentThreadId(), UniquePlayerId);
				}
					});
			}
			break;
		case D_RemoveObjTsRepArchiveDebugCheck:
			{
				OBJECT_UNIQUE_TYPE ObjUniqueId;
				TsRepReader << ObjUniqueId;
				DEBUG_CHECK_TS_REP_ARCHIVE_U32(FObjGUIDCacheData::Get(), ObjUniqueId)
				// if (FServerBroadcastClientsData::Get().ContainsObj(ObjUniqueId))
				// {
				//	UE_LOG(LogTsRepThread, Error, TEXT("[Thread: %d]UniqueId[%u] not removed from %s."), FPlatformTLS::GetCurrentThreadId(), ObjUniqueId, TEXT("FServerBroadcastClientsData"));
				// }
				DEBUG_CHECK_TS_REP_ARCHIVE_U32(TsRepArchiveList_ObjSpecify, ObjUniqueId)
				// DEBUG_CHECK_TS_REP_ARCHIVE(HashmapUniquePlayerId2ObjUniqueId, ObjUniqueId)
				DEBUG_CHECK_TS_REP_ARCHIVE_U32(TsRepArchiveList_PlayerSpecify, ObjUniqueId)
				DEBUG_CHECK_TS_REP_ARCHIVE_U32(FTsRep::Cache().ObjLocationList, ObjUniqueId)
				DEBUG_CHECK_TS_REP_ARCHIVE_U32(FTsRep::Cache().ObjNetGUIDList, ObjUniqueId)
				// Verify the REVERSE map too: no NetGUID may still point at this removed ObjUniqueId.
				// The old asymmetric Remove left dangling reverse entries here (forward gone, reverse
				// kept) — the exact drift that made the DS keep sending a NetGUID DumpNetGUIDEntry
				// reported as "not tracked". With symmetric Remove (the fix) this must find nothing;
				// an Error here means the fix regressed on this thread.
				for (const auto& ReverseIt : FObjGUIDCacheData::Get().ObjectUniqueIdLookupMap)
				{
					if (ReverseIt.Value == ObjUniqueId)
					{
						UE_LOG(LogTsRepThread, Error,
							TEXT("[Thread: %d] ObjUniqueId[%u] still referenced by ObjectUniqueIdLookupMap NetGUID[%llu] after removal (reverse-map drift — symmetric Remove regressed)."),
							FPlatformTLS::GetCurrentThreadId(), ObjUniqueId, ReverseIt.Key.ObjectId);
					}
				}
			}
			break;
#if !UE_BUILD_SHIPPING
		case D_ServerBroadcastClientsCensus:
			{
				// Zombie census: this handler runs on whichever rep thread the command was fanned to.
				// Main stamped the intended ETsRepFunType into the payload (a thread has a trigger
				// bit-array, not a single self-type, so it cannot derive its own bucket otherwise).
				// Walk ONLY this thread's own per-thread singleton copy and report the keys it holds
				// plus which of them are !IsValid() into the shared census ledger. Read-only.
				uint8 ReportingThreadTypeRaw;
				TsRepReader << ReportingThreadTypeRaw;
				const ETsRepFunType ReportingThreadType = static_cast<ETsRepFunType>(ReportingThreadTypeRaw);

				const TArray<PLAYER_UNIQUE_TYPE> Keys = FServerBroadcastClientsData::Get().GetKeys();
				TSet<PLAYER_UNIQUE_TYPE> InvalidKeys;
				for (const PLAYER_UNIQUE_TYPE Key : Keys)
				{
					if (!FServerBroadcastClientsData::Get().IsValid(Key))
					{
						InvalidKeys.Add(Key);
					}
				}
				// Report this thread's queue pressure alongside its presence, then reset the counters so
				// each census window measures fresh backpressure. Reads/writes are on this thread only.
				FServerBroadcastClientsCensus::Get().ReportThread(ReportingThreadType, Keys, InvalidKeys,
					PendingQueueDepthPeak, PendingQueueTruncationCount);
				// Periodic window summary (~GZombieConnectionScanIntervalSeconds). Complements the
				// per-limit-hit snapshot: confirms whether a bandwidth burst filled the drain budget
				// (topDrained dominated by a data type) and halted connection-lifecycle cleanup
				// (control-cmd maxWait/avgWait) across the whole window.
				if (GQueueBackpressureLogEnabled)
				{
					uint32 TotalProcessed = 0;
					uint8 TopIdx[3] = { 0, 0, 0 };
					uint32 TopCnt[3] = { 0, 0, 0 };
					for (uint16 Idx = 0; Idx < 256; ++Idx)
					{
						const uint32 Cnt = PendingProcessedByType[Idx];
						TotalProcessed += Cnt;
						if (Cnt > TopCnt[0])
						{
							TopCnt[2] = TopCnt[1]; TopIdx[2] = TopIdx[1];
							TopCnt[1] = TopCnt[0]; TopIdx[1] = TopIdx[0];
							TopCnt[0] = Cnt;        TopIdx[0] = static_cast<uint8>(Idx);
						}
						else if (Cnt > TopCnt[1])
						{
							TopCnt[2] = TopCnt[1]; TopIdx[2] = TopIdx[1];
							TopCnt[1] = Cnt;        TopIdx[1] = static_cast<uint8>(Idx);
						}
						else if (Cnt > TopCnt[2])
						{
							TopCnt[2] = Cnt;        TopIdx[2] = static_cast<uint8>(Idx);
						}
					}
					const float ControlAvgWait = PendingControlCmdProcessed > 0
						? PendingControlCmdSumWaitSeconds / static_cast<float>(PendingControlCmdProcessed) : 0.f;
					UE_LOG(LogTsRepThread, Log,
						TEXT("%s [QueueBackpressure] window summary: depthPeak=%d truncs=%d totalProcessed=%u | control-cmd processed=%u maxWait=%.3fs avgWait=%.3fs | topDrained: %s:%u %s:%u %s:%u"),
						*ThreadName, PendingQueueDepthPeak, PendingQueueTruncationCount, TotalProcessed,
						PendingControlCmdProcessed, PendingControlCmdMaxWaitSeconds, ControlAvgWait,
						LexQueueCommandName(static_cast<ECommonPendingDataType>(TopIdx[0])), TopCnt[0],
						LexQueueCommandName(static_cast<ECommonPendingDataType>(TopIdx[1])), TopCnt[1],
						LexQueueCommandName(static_cast<ECommonPendingDataType>(TopIdx[2])), TopCnt[2]);
				}
				// Reset window counters so the next census measures fresh backpressure.
				PendingQueueDepthPeak = 0;
				PendingQueueTruncationCount = 0;
				FMemory::Memzero(PendingProcessedByType, sizeof(PendingProcessedByType));
				FMemory::Memzero(PendingMaxWaitByType, sizeof(PendingMaxWaitByType));
				PendingControlCmdProcessed = 0;
				PendingControlCmdMaxWaitSeconds = 0.f;
				PendingControlCmdSumWaitSeconds = 0.f;
			}
			break;
		case D_ServerBroadcastClientsCensusReconcile:
			{
				// Runs on Main (pushed to ERepFun_Main by the deferred scatter task). Safe to assert
				// the thread and touch the profile stats here.
				uint8 bForceLogRaw;
				TsRepReader << bForceLogRaw;
				ServerReconcileZombieConnections(bForceLogRaw != 0);
			}
			break;
#endif // !UE_BUILD_SHIPPING
		case D_ReplayReaderSaveToFile:
			{
				AsyncTask(ENamedThreads::GameThread, []()
				{
					// Save Stat file.
					FTsRepReplayReader ReplayReader;
					ReplayReader.SaveToFile();
				});
			}
			break;
		case D_BandwidthData:
			{
				check(IsTriggerEnabled(ERepFun_Profile));
				EServerRawDataType RawDataType;
				TsRepReader << RawDataType;
				SIZE_T DataSize;
				TsRepReader << DataSize;
				OBJECT_UNIQUE_TYPE OutObjectUniqueId;
				TsRepReader << OutObjectUniqueId;
				PLAYER_UNIQUE_TYPE OutPlayerUniqueId;
				TsRepReader << OutPlayerUniqueId;
				FString OutObjectName;
				TsRepReader << OutObjectName;
				FString OutDebugStr;
				TsRepReader << OutDebugStr;
				// Always record: evict oldest entries when the ring buffer is full.
				BandwidthProfileData.Add(RawDataType, DataSize, OutObjectUniqueId, OutObjectName, OutPlayerUniqueId, OutDebugStr);
			}
			break;
		case C_ResendObjsToOwner:
			{
				check(IsTriggerInRange(ERepFun_ObjPlayer_Tier1, ERepFun_ObjPlayer_TierMax));
				PLAYER_UNIQUE_TYPE OutPlayerUniqueId; TsRepReader << OutPlayerUniqueId;
				uint64 EndpointGeneration; TsRepReader << EndpointGeneration;
				uint64 PrimarySessionToken; TsRepReader << PrimarySessionToken;
				// Optional extension exists only for client resync; legacy server-local commands retain their layout.
				uint64 ResyncWire = 0;
				uint32 ResyncId = 0;
				uint8 ExpectedTiers = 0;
				if (TsRepReader.GetSizeLeft())
				{
					TsRepReader << ResyncWire; TsRepReader << ResyncId; TsRepReader << ExpectedTiers;
					uint64 ActiveWire = 0;
					if (TsRepReader.HasReadError() || TsRepReader.GetSizeLeft() || !ResyncId || !ExpectedTiers ||
						GIsBlockAllRelevancyEnabled ||
						!FServerBroadcastClientsData::Get().OwnsRoute(OutPlayerUniqueId, EndpointGeneration, PrimarySessionToken) ||
						!FTsRep::Cache().TryGetActiveEndpointWireSessionId(OutPlayerUniqueId, EndpointGeneration, PrimarySessionToken, ActiveWire) ||
						ActiveWire != ResyncWire) break;
				}
				const bool bHandedOff = WithEndpointRouteActive(
					OutPlayerUniqueId,
					EndpointGeneration,
					PrimarySessionToken,
					[&]()
					{
						auto ObjUniqueIds = FObjGUIDCacheData::Get().GetObjUniqueIds(OutPlayerUniqueId);
						TArray<uint32> OutPendingResendObjectIds;
						for (auto ObjUniqueId : ObjUniqueIds)
						{
							SaveNewlyAddedObjRelevancy(OutPlayerUniqueId, ObjUniqueId, true, OutPendingResendObjectIds);
						}
						if (OutPendingResendObjectIds.Num() > 0 && FServerBroadcastClientsData::Get().ServerBroadcastClients.Contains(OutPlayerUniqueId))
						{
							ETsRepFunType RepFunToPlayer = GetTriggerTypeByUniqueId(FServerBroadcastClientsData::Get().ServerBroadcastClients[OutPlayerUniqueId]->UniqueId);
							if (IsTriggerEnabled(RepFunToPlayer))
							{
								if (LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID(OutPlayerUniqueId))
								{
									for (OBJECT_UNIQUE_TYPE OutObjectId : OutPendingResendObjectIds)
									{
										const FString& OutObjName = FObjGUIDCacheData::Get().GetObjName(OutObjectId);
										UE_LOG(LogTsRepThread, Log, TEXT("%s Pending to Resend Obj: %s, %lu ."), ANSI_TO_TCHAR(__FUNCTION__), *OutObjName, OutObjectId);
									}
								}
								FTsRep::Thread()[RepFunToPlayer]->RequestResendObjectsProperties(
									OutPlayerUniqueId, OutPendingResendObjectIds, 0,
									EndpointGeneration, PrimarySessionToken, ResyncId != 0);
							}
						}
					});
				if (bHandedOff && ResyncId)
				{
					uint8 AckedTiers = 0;
					for (int32 Type = ERepFun_ObjPlayer_Tier1; Type <= ERepFun_ObjPlayer_TierMax; ++Type)
						if (IsTriggerEnabled(static_cast<ETsRepFunType>(Type))) AckedTiers |= uint8(1 << (Type - ERepFun_ObjPlayer_Tier1));
					ServerSendObjResyncAck(OutPlayerUniqueId, EndpointGeneration, PrimarySessionToken,
						ResyncWire, ResyncId, ExpectedTiers, AckedTiers & ExpectedTiers);
				}
			}
			break;
		default: check(0);
		}
		delete PendingData;
		// Check execution count limit
		if (GMaxPendingDataPerTick > 0 && ++itemsProcessed >= GMaxPendingDataPerTick)
		{
			// Truncated drain: leftover commands (possibly C_ServerBroadcastClients Add/Remove) slip to
			// a later tick and may reorder relative to their pair -> a zombie. Count it for the census.
			++PendingQueueTruncationCount;
			UE_LOG(LogTsRepThread, Warning, TEXT("%s Common pending data(%d/%s) processing limit reached: %d"), *ThreadName, PendingDataType, LexQueueCommandName(PendingDataType), GMaxPendingDataPerTick);
#if !UE_BUILD_SHIPPING
			// Detailed backpressure snapshot: prove (or refute) that a bandwidth burst is halting
			// zombie cleanup. The headline causal signal is control-cmd maxWait -- if Remove/Add/
			// Disconnect commands sat in the queue for seconds while the drain was dominated by a data
			// type (topDrained), the burst is the cause. Throttled per-thread so a per-tick storm does
			// not flood the log; the periodic census summary carries the full window.
			if (GQueueBackpressureLogEnabled)
			{
				const double NowSeconds = FPlatformTime::Seconds();
				const bool bThrottleOk = GQueueBackpressureLogThrottleSeconds <= 0.f ||
					(NowSeconds - PendingBackpressureLastLogTimeSeconds) >= GQueueBackpressureLogThrottleSeconds;
				if (bThrottleOk)
				{
					PendingBackpressureLastLogTimeSeconds = NowSeconds;
					// Top-3 drain types this census window (256-entry scan, only on a throttled limit-hit).
					uint8 TopIdx[3] = { 0, 0, 0 };
					uint32 TopCnt[3] = { 0, 0, 0 };
					for (uint16 Idx = 0; Idx < 256; ++Idx)
					{
						const uint32 Cnt = PendingProcessedByType[Idx];
						if (Cnt > TopCnt[0])
						{
							TopCnt[2] = TopCnt[1]; TopIdx[2] = TopIdx[1];
							TopCnt[1] = TopCnt[0]; TopIdx[1] = TopIdx[0];
							TopCnt[0] = Cnt;        TopIdx[0] = static_cast<uint8>(Idx);
						}
						else if (Cnt > TopCnt[1])
						{
							TopCnt[2] = TopCnt[1]; TopIdx[2] = TopIdx[1];
							TopCnt[1] = Cnt;        TopIdx[1] = static_cast<uint8>(Idx);
						}
						else if (Cnt > TopCnt[2])
						{
							TopCnt[2] = Cnt;        TopIdx[2] = static_cast<uint8>(Idx);
						}
					}
					const int32 RemainDepth = PendingCommonPendingDataList.Num();
					UE_LOG(LogTsRepThread, Warning,
						TEXT("%s [QueueBackpressure] limit-hit on %s(%d): processedThisTick=%d remainDepth=%d | window truncs=%d depthPeak=%d | control-cmd processed=%u maxWait=%.3fs sumWait=%.3fs | topDrained: %s:%u %s:%u %s:%u"),
						*ThreadName, LexQueueCommandName(PendingDataType), static_cast<int32>(PendingDataType),
						itemsProcessed, RemainDepth,
						PendingQueueTruncationCount, PendingQueueDepthPeak,
						PendingControlCmdProcessed, PendingControlCmdMaxWaitSeconds, PendingControlCmdSumWaitSeconds,
						LexQueueCommandName(static_cast<ECommonPendingDataType>(TopIdx[0])), TopCnt[0],
						LexQueueCommandName(static_cast<ECommonPendingDataType>(TopIdx[1])), TopCnt[1],
						LexQueueCommandName(static_cast<ECommonPendingDataType>(TopIdx[2])), TopCnt[2]);
				}
			}
#endif // !UE_BUILD_SHIPPING
			break;
		}
	}
}

void FTsRepRunnable::HandleRemoveByPlayerUniqueIdToAll(const PLAYER_UNIQUE_TYPE UniquePlayerId)
{
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_DisconnectArchiveCleanup);
	const double CleanupStartSeconds = FPlatformTime::Seconds();
	const int32 ArchivesScanned = TsRepArchiveList_ObjSpecify.Num();
	int32 ArchiveAcksRemoved = 0;
	int32 PlayerArchivesRemoved = 0;

	for (const auto& Item : TsRepArchiveList_ObjSpecify)
	{
		if (Item.Value->RemoveByPlayerUniqueId(UniquePlayerId))
		{
			++ArchiveAcksRemoved;
		}
	}

	// The player-specific archive has a direct reverse index. The previous implementation probed and
	// removed TsRepArchiveList_PlayerSpecify once per object archive, which was both O(objects) extra
	// hash work and could erase unrelated players whose object ids happened to be in the object list.
	if (const OBJECT_UNIQUE_TYPE* PlayerObjectId = HashmapPlayerUniqueId2ObjUniqueId.Find(UniquePlayerId))
	{
		PlayerArchivesRemoved += TsRepArchiveList_PlayerSpecify.Remove(*PlayerObjectId);
		// Erase the reverse lookup too. Previously this map was only ever written (FindOrAdd in
		// C_SaveConnectionToObjUniqueId) and never removed, so the entry leaked per unique IP:port
		// and D_RemoveClientConnectionDebugCheck reported it "not removed" on every disconnect.
		HashmapPlayerUniqueId2ObjUniqueId.Remove(UniquePlayerId);
	}

	INC_DWORD_STAT_BY(STAT_TsRepThread_DisconnectArchivesScanned, ArchivesScanned);
	INC_DWORD_STAT_BY(STAT_TsRepThread_DisconnectArchiveAcksRemoved, ArchiveAcksRemoved);
	INC_DWORD_STAT_BY(STAT_TsRepThread_DisconnectPlayerArchivesRemoved, PlayerArchivesRemoved);

	// One summary per disconnect replaces tens of thousands of per-object lines while preserving the
	// operational evidence needed to spot a cleanup regression in a production server log.
	UE_LOG(LogTsRepThread, Log,
		TEXT("%s [DisconnectCleanup] Player[%llu] scanned=%d archiveAcksRemoved=%d playerArchivesRemoved=%d remainingPlayerRoutes=%d durationMs=%.3f"),
		*ThreadName,
		UniquePlayerId,
		ArchivesScanned,
		ArchiveAcksRemoved,
		PlayerArchivesRemoved,
		HashmapPlayerUniqueId2ObjUniqueId.Num(),
		(FPlatformTime::Seconds() - CleanupStartSeconds) * 1000.0);
}

// Routes one relevancy key into either the ordinary or the forced batch. Split out of
// ServerSavePlayerObjRelevancy so the automation tests can exercise the exact production routing
// (see Tests/TsRepRelevancyBatchTests.cpp). Deliberately NOT static: the tests extern-declare it.
void RouteRelevancyToBatch(
	TThreadSafeSetRW<FTsRepPlayerObjRelevancyRoute>& OrdinaryBatch,
	TThreadSafeSetRW<FTsRepPlayerObjRelevancyRoute>& ForcedBatch,
	const FTsRepPlayerObjRelevancyRoute& RelevancyRoute,
	const bool bForceNewlyAdded)
{
	if (bForceNewlyAdded)
	{
		// A forced entry supersedes an ordinary one for the same player/object. The sets deduplicate
		// repeated NotAck messages received before the batch is flushed.
		OrdinaryBatch.Remove(RelevancyRoute);
		ForcedBatch.Add(RelevancyRoute);
	}
	else if (!ForcedBatch.Contains(RelevancyRoute))
	{
		// Racing against a concurrent forced add for the same key can leave the key in both sets
		// (the Contains/Add pair is not one atomic step). Benign: the forced entry is applied first
		// and marks the object relevant, so the ordinary duplicate is a no-op in
		// SaveNewlyAddedObjRelevancy. Worth one redundant entry to avoid a cross-set lock.
		OrdinaryBatch.Add(RelevancyRoute);
	}
}

void FTsRepRunnable::ServerSavePlayerObjRelevancy(
	const PLAYER_UNIQUE_TYPE InPlayerUniqueId,
	const OBJECT_UNIQUE_TYPE InObjUniqueId,
	const bool bForceNewlyAdded,
	const uint64 InEndpointGeneration,
	const uint64 InPrimarySessionToken)
{
	// NOTE: this only asserts that the call targets the Variables *runnable*; it says nothing about
	// the calling thread. Producers legitimately run on the game thread and on the rep thread that
	// handles Msg_NetGUIDNotAck, so the batches below must be process-wide, not thread_local.
	check(IsTriggerEnabled(ERepFun_Variables));
	RouteRelevancyToBatch(
		FTsRep::Cache().sCachedBatchPlayerObjRelevancies,
		FTsRep::Cache().sCachedBatchForcedPlayerObjRelevancies,
		FTsRepPlayerObjRelevancyRoute {
			FUInt96(InPlayerUniqueId, InObjUniqueId),
			InEndpointGeneration,
			InPrimarySessionToken },
		bForceNewlyAdded);
}

void FTsRepRunnable::ServerTickSavePlayerObjRelevancy(bool bForceNewlyAdded)
{
	if (!IsTriggerEnabled(ERepFun_Variables)) return;
	auto& OrdinaryBatch = FTsRep::Cache().sCachedBatchPlayerObjRelevancies;
	auto& ForcedBatch = FTsRep::Cache().sCachedBatchForcedPlayerObjRelevancies;
	const int32 PendingCount = OrdinaryBatch.Num() + ForcedBatch.Num();
	if (PendingCount == 0) return;
	const int32 ActiveObjs = FTsRep::Cache().ObjNetGUIDList.Num();
	const int32 EffectiveBatchSize = FMath::Min(GPlayerObjRelevancyBatchSizeMax, FMath::Max(GPlayerObjRelevancyBatchSize, ActiveObjs / FMath::Max(1, GObjBatchScaleDivisor)));
	const bool bTimeout = (FPlatformTime::Seconds() - sLastFlushTime_SavePlayerObjRelevancy) >= static_cast<double>(GObjBatchMaxFlushInterval);
	if (bForceNewlyAdded || bTimeout || PendingCount >= EffectiveBatchSize)
	{
		// Drain under each container's own lock: entries added by a producer thread mid-flush are
		// retained for the next drain instead of being dropped by a blind Empty().
		{
			const TArray<FTsRepPlayerObjRelevancyRoute> OrdinaryRelevancies = OrdinaryBatch.DrainToArray();
			if (OrdinaryRelevancies.Num() > 0)
			{
				PUSH_2_PARAMS_OBJ_PLAYER_RPC_THREADS(C_SavePlayerObjRelevancy, OrdinaryRelevancies, false);
			}
		}
		{
			const TArray<FTsRepPlayerObjRelevancyRoute> ForcedRelevancies = ForcedBatch.DrainToArray();
			if (ForcedRelevancies.Num() > 0)
			{
				PUSH_2_PARAMS_OBJ_PLAYER_RPC_THREADS(C_SavePlayerObjRelevancy, ForcedRelevancies, true);
			}
		}
		sLastFlushTime_SavePlayerObjRelevancy = FPlatformTime::Seconds();
// Record flushes to monitor player/object relevancy update frequency.
		STAT_ADDITION(PlayerObjRelevancySaveCount, 1)
	}
}

void FTsRepRunnable::ServerRemovePlayerObjRelevancy(const PLAYER_UNIQUE_TYPE InPlayerUniqueId, const OBJECT_UNIQUE_TYPE InObjUniqueId)
{
	check(IsTriggerEnabled(ERepFun_Variables));
	PUSH_2_PARAMS_OBJ_PLAYER_RPC_THREADS(C_RemovePlayerSpecificObjRelevancy, InPlayerUniqueId, InObjUniqueId);
}

void FTsRepRunnable::ServerSaveObjGridLocation(OBJECT_UNIQUE_TYPE InObjUniqueId, const FVector& InLocation)
{
	// Also update Space Grids System.
	FTsRep::Cache().sCachedBatchObjGridLocations.Add(FObjUniqueIdVectorPair(InObjUniqueId, InLocation));
}

void FTsRepRunnable::ServerTickSaveObjGridLocation()
{
	if (!IsTriggerEnabled(ERepFun_Variables)) return;
	if (FTsRep::Cache().sCachedBatchObjGridLocations.Num() == 0) return;
	const int32 EffectiveBatchSize = FMath::Min(GPlayerObjRelevancyBatchSizeMax, FMath::Max(GPlayerObjRelevancyBatchSize, NumActiveObjs.Load() / FMath::Max(1, GObjBatchScaleDivisor)));
	const bool bTimeout = (FPlatformTime::Seconds() - sLastFlushTime_SaveObjGridLocation) >= static_cast<double>(GObjBatchMaxFlushInterval);
	if (bTimeout || FTsRep::Cache().sCachedBatchObjGridLocations.Num() >= EffectiveBatchSize)
	{
		TArray<FObjUniqueIdVectorPair> CachedBatchObjGridLocations = FTsRep::Cache().sCachedBatchObjGridLocations.DrainToArray();
		if (CachedBatchObjGridLocations.Num() == 0) return;
		PUSH_1_PARAMS_ALL_THREADS(C_SaveObjGridLocation, CachedBatchObjGridLocations);
		sLastFlushTime_SaveObjGridLocation = FPlatformTime::Seconds();
// Record flushes to monitor object-grid-position update frequency.
		STAT_ADDITION(ObjGridLocationSaveCount, 1)
	}
}

void FTsRepRunnable::ServerSavePlayerLocation(PLAYER_UNIQUE_TYPE InPlayerUniqueId, const OBJECT_UNIQUE_TYPE InObjUniqueId, const FVector& InLocation)
{
	// Update Related Player's Location.
	FTsRep::Cache().PlayerLocationList.AddOrAssign(InPlayerUniqueId, InLocation);
	// Also update Space Grids System.
	CachedBatchPlayerGridLocations.Add(FPlayerUniqueIdVectorPair(InPlayerUniqueId, InObjUniqueId, InLocation));
}

void FTsRepRunnable::ServerTickSavePlayerLocation()
{
	if (CachedBatchPlayerGridLocations.Num() == 0) return;
	const int32 EffectiveBatchSize = FMath::Min(GPlayerObjRelevancyBatchSizeMax, FMath::Max(GPlayerObjRelevancyBatchSize, NumActiveObjs.Load() / FMath::Max(1, GObjBatchScaleDivisor)));
	const bool bTimeout = (FPlatformTime::Seconds() - CachedBatchPlayerGridLocationsLastFlushTime) >= static_cast<double>(GObjBatchMaxFlushInterval);
	if (bTimeout || CachedBatchPlayerGridLocations.Num() >= EffectiveBatchSize)
	{
		PUSH_1_PARAMS_ALL_THREADS(C_SavePlayerGridLocation, CachedBatchPlayerGridLocations);
		CachedBatchPlayerGridLocations.Empty();
		CachedBatchPlayerGridLocationsLastFlushTime = FPlatformTime::Seconds();
// Record flushes to monitor player-position update frequency.
		STAT_ADDITION(PlayerLocationSaveCount, 1)
	}
}

void FTsRepRunnable::ServerMarkObjBegunPlay(OBJECT_UNIQUE_TYPE InObjUniqueId)
{
	PUSH_1_PARAMS_OBJ_PLAYER_THREADS(C_MarkObjBegunPlay, InObjUniqueId);
}

bool FTsRepRunnable::StartNetGUIDResendLimitTest(const PLAYER_UNIQUE_TYPE InPlayerUniqueId, const FTsRepNetGUIDPairData& InPairData)
{
#if UE_BUILD_SHIPPING
	return false;
#else
	if (InPlayerUniqueId == 0 || !InPairData.NetGUID.IsValid() || !InPairData.OuterNetGUID.IsValid())
	{
		return false;
	}
	{
		FScopeLock Lock(&NetGUIDResendLimitTestMutex);
		if (NetGUIDResendLimitTestStatus.bStarted && !NetGUIDResendLimitTestStatus.bFinished)
		{
			return false;
		}
		NetGUIDResendLimitTestStatus = {};
		NetGUIDResendLimitTestStatusPlayer = InPlayerUniqueId;
		NetGUIDResendLimitTestStatus.bStarted = true;
		NetGUIDResendLimitTestStatus.ExpectedSendCount = FTsRepNetGUID::GetTryCountMax();
		NetGUIDResendLimitTestStatus.Detail = TEXT("Queued on the RPC worker.");
	}
	PendingNetGUIDResendLimitTestRequests.Push(new FNetGUIDResendLimitTestRequest { InPlayerUniqueId, InPairData, false });
	return true;
#endif
}

FNetGUIDResendLimitTestStatus FTsRepRunnable::GetNetGUIDResendLimitTestStatus(const PLAYER_UNIQUE_TYPE InPlayerUniqueId) const
{
	FScopeLock Lock(&NetGUIDResendLimitTestMutex);
	if (NetGUIDResendLimitTestStatusPlayer != InPlayerUniqueId)
	{
		FNetGUIDResendLimitTestStatus Status;
		Status.bFinished = true;
		Status.Detail = TEXT("No fixture status exists for this player.");
		return Status;
	}
	return NetGUIDResendLimitTestStatus;
}

void FTsRepRunnable::CancelNetGUIDResendLimitTest(const PLAYER_UNIQUE_TYPE InPlayerUniqueId)
{
	{
		FScopeLock Lock(&NetGUIDResendLimitTestMutex);
		if (NetGUIDResendLimitTestStatus.bStarted && !NetGUIDResendLimitTestStatus.bFinished)
		{
			NetGUIDResendLimitTestStatus.bFinished = true;
			NetGUIDResendLimitTestStatus.bPassed = false;
			NetGUIDResendLimitTestStatus.Detail = TEXT("Cancelled.");
		}
	}
	PendingNetGUIDResendLimitTestRequests.Push(new FNetGUIDResendLimitTestRequest { InPlayerUniqueId, {}, true });
}

void FTsRepRunnable::ProcessNetGUIDResendLimitTestRequests()
{
	while (const FNetGUIDResendLimitTestRequest* Request = PendingNetGUIDResendLimitTestRequests.Pop())
	{
		if (Request->bCancel)
		{
			if (bNetGUIDResendLimitTestActive && ActiveNetGUIDResendLimitTestPlayer == Request->PlayerUniqueId)
			{
				CleanupNetGUIDResendLimitTestState();
			}
			delete Request;
			continue;
		}
		if (bNetGUIDResendLimitTestActive)
		{
			delete Request;
			continue;
		}
		const int32 TryCountMax = FTsRepNetGUID::GetTryCountMax();
		if (TryCountMax <= 0 || TryCountMax > 300)
		{
			{
				FScopeLock Lock(&NetGUIDResendLimitTestMutex);
				NetGUIDResendLimitTestStatus.bFinished = true;
				NetGUIDResendLimitTestStatus.Detail = FString::Printf(TEXT("Unsupported tsrep.NetGUIDAckedTryCountMax value: %d."), TryCountMax);
			}
			delete Request;
			continue;
		}
		ActiveNetGUIDResendLimitTestPlayer = Request->PlayerUniqueId;
		ActiveNetGUIDResendLimitTestPair = Request->PairData;
		bNetGUIDResendLimitTestActive = true;
		NetGUIDResendLimitTestSettleDeadline = 0.0;
		FTsRep::Instance().ClientTsRepNetGUID()->ServerNotAcked(Request->PairData.DSPort, Request->PairData.NetGUID, Request->PlayerUniqueId);
		GetPlayerSpecifyTsRPCArchive(Request->PlayerUniqueId)->PushGUID(ActiveNetGUIDResendLimitTestPair);
		{
			FScopeLock Lock(&NetGUIDResendLimitTestMutex);
			NetGUIDResendLimitTestStatus.ExpectedSendCount = TryCountMax;
			NetGUIDResendLimitTestStatus.Detail = TEXT("Synthetic mapping queued.");
		}
		delete Request;
	}
}

bool FTsRepRunnable::IsActiveNetGUIDResendLimitTest(const PLAYER_UNIQUE_TYPE InPlayerUniqueId, const uint16 InDSPort, const FNetworkGUID InNetGUID) const
{
	return bNetGUIDResendLimitTestActive && ActiveNetGUIDResendLimitTestPlayer == InPlayerUniqueId &&
		ActiveNetGUIDResendLimitTestPair.DSPort == InDSPort && ActiveNetGUIDResendLimitTestPair.NetGUID == InNetGUID;
}

void FTsRepRunnable::ObserveNetGUIDResendLimitTestSend(const PLAYER_UNIQUE_TYPE InPlayerUniqueId, const FTsRepNetGUIDPairData& InPairData,
	const int32 InTryCount, const bool bRemovedAtLimit)
{
	if (!IsActiveNetGUIDResendLimitTest(InPlayerUniqueId, InPairData.DSPort, InPairData.NetGUID))
	{
		return;
	}
	FScopeLock Lock(&NetGUIDResendLimitTestMutex);
	NetGUIDResendLimitTestStatus.ObservedSendCount = InTryCount;
	if (InTryCount > NetGUIDResendLimitTestStatus.ExpectedSendCount)
	{
		NetGUIDResendLimitTestStatus.Detail = TEXT("Observed more sends than the configured limit.");
	}
	if (bRemovedAtLimit)
	{
		NetGUIDResendLimitTestStatus.bRemovedAtLimit = true;
		NetGUIDResendLimitTestStatus.Detail = TEXT("Removed at the configured limit; settling.");
		NetGUIDResendLimitTestSettleDeadline = FPlatformTime::Seconds() + 0.25;
	}
}

void FTsRepRunnable::TickNetGUIDResendLimitTest()
{
	if (!bNetGUIDResendLimitTestActive || NetGUIDResendLimitTestSettleDeadline <= 0.0 ||
		FPlatformTime::Seconds() < NetGUIDResendLimitTestSettleDeadline)
	{
		return;
	}
	FTsRepRPCArchive* Archive = GetPlayerSpecifyTsRPCArchive(ActiveNetGUIDResendLimitTestPlayer);
	const bool bStillQueued = Archive->GetNetGUIDDataList().Contains(ActiveNetGUIDResendLimitTestPair);
	FNetGUIDResendLimitTestStatus Status;
	{
		FScopeLock Lock(&NetGUIDResendLimitTestMutex);
		Status = NetGUIDResendLimitTestStatus;
	}
	const bool bPassed = Status.ObservedSendCount == Status.ExpectedSendCount && Status.bRemovedAtLimit &&
		!Status.bAckReceived && !bStillQueued;
	FinishNetGUIDResendLimitTest(bPassed, bPassed ? TEXT("Mapping stopped at the configured limit.") :
		FString::Printf(TEXT("Settle validation failed: observed=%d expected=%d removed=%s ack=%s queued=%s."),
			Status.ObservedSendCount, Status.ExpectedSendCount, Status.bRemovedAtLimit ? TEXT("true") : TEXT("false"),
			Status.bAckReceived ? TEXT("true") : TEXT("false"), bStillQueued ? TEXT("true") : TEXT("false")));
}

void FTsRepRunnable::CleanupNetGUIDResendLimitTestState()
{
	if (ActiveNetGUIDResendLimitTestPlayer != 0 && ActiveNetGUIDResendLimitTestPair.NetGUID.IsValid())
	{
		if (TSharedPtr<FTsRepRPCArchive>* Archive = TsRPCArchiveList_PlayerSpecify.Find(ActiveNetGUIDResendLimitTestPlayer))
		{
			Archive->Get()->GetNetGUIDDataList().Remove(ActiveNetGUIDResendLimitTestPair);
		}
		FTsRep::Instance().ClientTsRepNetGUID()->ServerNotAcked(ActiveNetGUIDResendLimitTestPair.DSPort,
			ActiveNetGUIDResendLimitTestPair.NetGUID, ActiveNetGUIDResendLimitTestPlayer);
	}
	ActiveNetGUIDResendLimitTestPlayer = 0;
	ActiveNetGUIDResendLimitTestPair = {};
	NetGUIDResendLimitTestSettleDeadline = 0.0;
	bNetGUIDResendLimitTestActive = false;
}

void FTsRepRunnable::FinishNetGUIDResendLimitTest(const bool bPassed, const FString& InDetail, const bool bAckReceived)
{
	{
		FScopeLock Lock(&NetGUIDResendLimitTestMutex);
		NetGUIDResendLimitTestStatus.bFinished = true;
		NetGUIDResendLimitTestStatus.bPassed = bPassed;
		NetGUIDResendLimitTestStatus.bAckReceived |= bAckReceived;
		NetGUIDResendLimitTestStatus.Detail = InDetail;
	}
	CleanupNetGUIDResendLimitTestState();
}

// A failed snapshot must return to the worker that owns this player's archive.
// Preserve its session fence, even when splitting a batch into individual retries.
void QueueFailedPropertyRetry(
	TArray<TPair<ETsRepFunType, FServerResendObjectPropertiesData>>& Retries,
	TMap<FUInt96, double>& RecentSends,
	const ETsRepFunType PlayerTier, FServerResendObjectPropertiesData Failed)
{
	// The receive-side throttle recorded this attempt before serialization failed.
	RecentSends.Remove(FUInt96(Failed.PlayerUniqueId, Failed.ObjectUniqueId));
	++Failed.RetryCount;
	Retries.Emplace(PlayerTier, Failed);
}

void FTsRepRunnable::ServerTickPendingData()
{
	IS_TS_REP_THREAD()
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickPendingData1)
	// Server Side, send data.
	if (IsTriggerEnabled(ERepFun_UniversalTravel))
	while (const auto* PendingData = PendingClearObjFromClientList.Pop())
	{
		FNetworkGUID NetGUID;
		if (FTsRep::Cache().ObjNetGUIDList.Find(PendingData->ObjUniqueId, NetGUID.ObjectId))
		{
			// Pending to Send to Client,
			// Alert it to Destroy this Actor/Remove NetGUID Cache of this one.
			ObjsPendingToDestroyUniversally.Add(NetGUID);
		}
		delete PendingData;
	}
	if (IsTriggerEnabled(ERepFun_Variables) || IsTriggerInRange(ERepFun_ObjPlayer_Tier1, ERepFun_ObjPlayer_TierMax))
	{
		while (const FServerObjectToRemoveData* PendingData = PendingRemoveTsRepArchiveList.Pop())
		{
			switch (PendingData->RawDataType)
			{
			case EServerRawDataType::DataType_ObjSpecify:
			case EServerRawDataType::DataType_ObjSpecify_Reliable:
			case EServerRawDataType::DataType_ObjSpecify1B:
			case EServerRawDataType::DataType_ObjSpecify1B_Reliable:
			case EServerRawDataType::DataType_ObjSpecify2B:
			case EServerRawDataType::DataType_ObjSpecify2B_Reliable:
				{
					TSet<uint32> ChildrenObjUniqueIds;
					FObjGUIDCacheData::Get().GetComponentObjects(static_cast<uint32>(PendingData->UniqueID), ChildrenObjUniqueIds);
					auto LambdaRemoveFun = [&](uint32 InObjUniqueID)
						{
							uint64 NetGUIDObjectId;
							if (FTsRep::Cache().ObjNetGUIDList.Find(InObjUniqueID, NetGUIDObjectId))
							{
								FNetworkGUID NetGUID;
								NetGUID.ObjectId = NetGUIDObjectId;
								RemoveNetGUIDObjUniqueIdPairData(NetGUID);
							}

							RemoveTsRepNetGUIDPairData(InObjUniqueID);

							FTsRep::Cache().RemoveRetiredObjectLocation(InObjUniqueID);

							FTsRep::Cache().ObjNetGUIDList.Remove(InObjUniqueID);

							constexpr PLAYER_UNIQUE_TYPE ZeroUint64 = 0;
							PUSH_2_PARAMS_ALL_THREADS(C_ServerBroadcastClientsClearObj, ZeroUint64, InObjUniqueID);
						};
					// Remove The Father
					LambdaRemoveFun(static_cast<uint32>(PendingData->UniqueID));
					// Also Remove Children
					for (auto& ChildNetGUID : ChildrenObjUniqueIds)
					{
						LambdaRemoveFun(ChildNetGUID);
					}
#if !UE_BUILD_SHIPPING
					uint32 TempObjUniqueId = static_cast<uint32>(PendingData->UniqueID);
					FTsRep::Task().AddDelayTask([TempObjUniqueId]()
					{
						// Debug Check
						PUSH_1_PARAMS_ALL_THREADS(D_RemoveObjTsRepArchiveDebugCheck, TempObjUniqueId);
					}
					, FString::Printf(TEXT("D_RemoveObjTsRepArchiveDebugCheck_%u"), TempObjUniqueId)
					, kDebugCheckDelayFrames);
#endif
				}
			break;
			case EServerRawDataType::DataType_PlayerSpecify:
			case EServerRawDataType::DataType_PlayerSpecify_Reliable:
				{
					check(IsTriggerEnabled(ERepFun_Variables));
					checkf(0, TEXT("These Logics should not Triggered, because no Calling Happen if everything normal."));
					PLAYER_UNIQUE_TYPE PlayerUniqueId = PendingData->UniqueID;
					if (!FServerBroadcastClientsData::Get().Contains(PlayerUniqueId))
					{
						if (HashmapPlayerUniqueId2ObjUniqueId.Contains(PlayerUniqueId))
						{
							OBJECT_UNIQUE_TYPE ObjUniqueId = HashmapPlayerUniqueId2ObjUniqueId[PlayerUniqueId];
							TsRepArchiveList_PlayerSpecify.Remove(ObjUniqueId);
							FString Ip;
							uint16 Port;
							FTsRepUtils::GetIPAndPortFromUniqueNumber(PlayerUniqueId, Ip, Port);
							UE_LOG(LogTsRepThread, Log, TEXT("%s PlayerUniqueId[%llu](%s:%u) ObUniqueId[%u] TsRepArchive removed because of no connection exists."),
								*ThreadName,
								PlayerUniqueId,
								*Ip, Port,
								ObjUniqueId);
						}
#if !UE_BUILD_SHIPPING
						auto TempUniqueId = PendingData->UniqueID;
						FTsRep::Task().AddDelayTask([TempUniqueId]()
						{
							FTsRepEndpointLifecycleState LifecycleState;
							if (FTsRep::Cache().GetEndpointLifecycleState(
									TempUniqueId, LifecycleState) &&
								!LifecycleState.bRouteActive &&
								LifecycleState.CleanupPrimarySessionToken != 0)
							{
								PUSH_4_PARAMS_ALL_THREADS(
									D_RemoveClientConnectionDebugCheck,
									TempUniqueId,
									LifecycleState.Generation,
									LifecycleState.PrimarySessionToken,
									LifecycleState.CleanupPrimarySessionToken);
							}
						}
						, FString::Printf(TEXT("D_RemoveClientConnectionDebugCheck_%llu"), TempUniqueId)
						, kDebugCheckDelayFrames);
#endif
					}
					else
					{
						FString Ip;
						uint16 Port;
						FTsRepUtils::GetIPAndPortFromUniqueNumber(PendingData->UniqueID, Ip, Port);
						UE_LOG(LogTsRepThread, Warning, TEXT("%s !!! PlayerUniqueId[%llu](%s:%u) still connected, so cannot remove its PlayerSpecify TsRepArchive."), *ThreadName, PendingData->UniqueID, *Ip, Port);
					}
				}
				break;
			default:;
			}
			delete PendingData;
		}
		SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickPendingData2)
		while (FServerAddNetTypeData* PendingData = PendingAddNetTypeList.Pop())
		{
			ProcessPendingAddNetTypeList(PendingData);
			delete PendingData;
		}
		SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickPendingData3)
		while (const auto* PendingData = PendingPlayerSpecifyAckedDataList.Pop())
		{
			auto ApplyAck = [&]()
			{
				if (auto* TsRepArchive =
					GetPlayerSpecifyTsRepArchive(PendingData->PlayerUniqueId))
				{
					TsRepArchive->MarkAcked(
						PendingData->PlayerUniqueId, PendingData->bAcked);
				}
			};
			if (PendingData->PlayerUniqueId == REPLAY_CLIENT_UNIQUE_ID)
			{
				ApplyAck();
			}
			else
			{
				WithEndpointRouteActive(
					PendingData->PlayerUniqueId,
					PendingData->EndpointGeneration,
					PendingData->PrimarySessionToken,
					ApplyAck);
			}
			delete PendingData;
		}
		if (IsTriggerInRange(ERepFun_ObjPlayer_Tier1, ERepFun_ObjPlayer_TierMax))
		{
			TMap<OBJECT_UNIQUE_TYPE, TSharedPtr<FTsRepArchive>>
				TsRepArchiveList_ObjSpecify_HasChanged;
			FetchTsRepArchiveList_ObjSpecify(TsRepArchiveList_ObjSpecify_HasChanged);
			STAT_SET_VALUE(ActiveObjTsRepArchiveCount, TsRepArchiveList_ObjSpecify_HasChanged.Num())
			while (const auto* PendingData = PendingObjectsAllAckedDataList.Pop())
			{
				auto ApplyAck = [&]()
				{
					for (auto& Item : TsRepArchiveList_ObjSpecify_HasChanged)
					{
						Item.Value->MarkAcked(
							PendingData->PlayerUniqueId, PendingData->bAcked);
					}
				};
				if (PendingData->PlayerUniqueId == REPLAY_CLIENT_UNIQUE_ID)
				{
					ApplyAck();
				}
				else
				{
					WithEndpointRouteActive(
						PendingData->PlayerUniqueId,
						PendingData->EndpointGeneration,
						PendingData->PrimarySessionToken,
						ApplyAck);
				}
				delete PendingData;
			}
			while (FServerTsRepArchiveInitData* PendingData = PendingTsRepArchiveList.Pop())
			{
				// Add later...
				if (PendingData->TsRepArchive.IsValid())
				{
					FTsRepArchive* TsRepArchive = GetObjSpecifyTsRepArchive(PendingData->UniqueObjID);
					auto AddedCount = TsRepArchive->CopyFrom(PendingData->TsRepArchive);
					// STAT_ADDITION(ObjPropertiesCount, AddedCount)
				}
				delete PendingData;
			}
		}
	}
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickPendingData4)
	if (IsTriggerEnabled(ERepFun_ObjRelevancy))
	{
		if (IsTriggerEnabled(ERepFun_Connections))
		{
			while (auto* PendingData = PendingRemovalObjRelevancyList.Pop())
			{
				PUSH_2_PARAMS_ALL_THREADS(C_ServerBroadcastClientsClearObj, PendingData->PlayerUniqueId, PendingData->UniqueObjID);
				delete PendingData;
			}
		}
	}
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickPendingData6)
	if (IsTriggerEnabled(ERepFun_Connections))
	while (const FServerConnectionOp* PendingData = PendingConnectionOpList.Pop())
	{
		if (PendingData->bAdd)
		{
			if (FTsRep::Cache().IsPrimarySessionActive(
				PendingData->PlayerUniqueId, PendingData->PrimarySessionToken))
			{
				RecentlyDisconnectClientConnections.Remove(PendingData->PlayerUniqueId);
				// Re-arm the one-shot desync-resync guard for a future disconnect of this player.
				NoSocketResyncDispatched.Remove(PendingData->PlayerUniqueId);
			}
		}
		else
		{
			// This should be trigger only after a netconnection cleanup.
			RemoveClientConnection(
				PendingData->PlayerUniqueId,
				true,
				0,
				PendingData->PrimarySessionToken);
		}
		delete PendingData;
	}
	// Obj-Specify / Private / Global Replications.
	{
		SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickPendingDataVariables)
		if ((IsTriggerEnabled(ERepFun_Variables) && FTsRep::Instance().SharedPrivateRepArchive()->IsValid() && FTsRep::Instance().GlobalRepArchive()->IsValid())
			 || IsTriggerInRange(ERepFun_ObjPlayer_Tier1, ERepFun_ObjPlayer_TierMax))
		{
			const bool bObjectWorker = IsTriggerInRange(ERepFun_ObjPlayer_Tier1, ERepFun_ObjPlayer_TierMax);
			FTsRepArchive* LastArchive = nullptr;
			OBJECT_UNIQUE_TYPE LastObject = 0;
			auto& Updates = PendingRawDataList.Detach();
			for (const auto& Update : Updates)
			{
				const FServerRawData* PendingData = Update.Get();
#if !UE_BUILD_SHIPPING
				if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && PendingData->Key == GDebugSpecificObjectName)
				{
					UE_LOG(LogTsRepThread, Warning, TEXT("%s %s, Pending to Push Archive, Debug: Processing object '%s' that Buffer Size = '%d'"),
						*ThreadName,
						ANSI_TO_TCHAR(__FUNCTION__),
						*PendingData->Key, PendingData->DataSize);
				}
#endif
				FTsRepArchive* TsRepArchive = nullptr;
				switch (PendingData->RawDataType)
				{
				case EServerRawDataType::DataType_ObjSpecify:
				case EServerRawDataType::DataType_ObjSpecify_Reliable:
				case EServerRawDataType::DataType_ObjSpecify1B:
				case EServerRawDataType::DataType_ObjSpecify1B_Reliable:
				case EServerRawDataType::DataType_ObjSpecify2B:
				case EServerRawDataType::DataType_ObjSpecify2B_Reliable:
				{
					if (bObjectWorker)
					{
						// Consecutive fields usually belong to the same object. Object
						// removal commands are drained outside this raw-value loop.
						if (!LastArchive || LastObject != PendingData->UniqueID)
						{
							LastObject = static_cast<OBJECT_UNIQUE_TYPE>(PendingData->UniqueID);
							LastArchive = GetObjSpecifyTsRepArchive(LastObject);
						}
						TsRepArchive = LastArchive;
					}
					break;
				}
				case EServerRawDataType::DataType_PlayerSpecify:
				case EServerRawDataType::DataType_PlayerSpecify_Reliable:
					{
						// Specify PlayerUniqueId.
						TsRepArchive = GetPlayerSpecifyTsRepArchive(PendingData->UniqueID);
					}
					break;
				default:
					{
						// No UObject Rely on.
						TsRepArchive = FTsRep::Instance().GlobalRepArchive();
					}
					break;
				}
				if (TsRepArchive)
				{
					switch (PendingData->Type)
					{
					case NS_Number:
						TsRepArchive->PushNumber(PendingData->Key, *static_cast<double*>(PendingData->RawData));
						break;
					case NS_BigInt:case NS_BigUInt:
						TsRepArchive->PushBigInt(PendingData->Key, *static_cast<int64*>(PendingData->RawData));
						break;
					case NS_Bool:
						TsRepArchive->PushBool(PendingData->Key, *static_cast<bool*>(PendingData->RawData));
						break;
					case NS_Vector:
						TsRepArchive->PushVector(PendingData->Key, *static_cast<FVector*>(PendingData->RawData));
						break;
					case NS_Rotation:
						TsRepArchive->PushRotator(PendingData->Key, *static_cast<FRotator*>(PendingData->RawData));
						break;
					case NS_String:
						{
							FString Str;
							if (PendingData->DataSize > 0 && PendingData->RawData)
							{
								Str = FString(static_cast<TCHAR*>(PendingData->RawData));
							}
							TsRepArchive->PushStr(PendingData->Key, Str);
						}
						break;
					case NS_Struct:case NS_UStruct:case NS_FRepMovement:
					{
						if (IsTriggerEnabled(ERepFun_ObjPlayer_Tier1) &&
							PendingData->Type == NS_FRepMovement && PendingData->DataSize > 0)
						{
							static thread_local FRepMovement sTmpFRepMovement;
							sTmpFRepMovement.LocationQuantizationLevel = EVectorQuantization::RoundTwoDecimals;
							FBitReader RepMovementReader(static_cast<uint8*>(PendingData->RawData), PendingData->DataSize * 8);
							bool bOutSuccess = false;
							sTmpFRepMovement.NetSerialize(RepMovementReader, nullptr, bOutSuccess);
							auto ObjLocation = sTmpFRepMovement.Location;
							auto ObjUniqueId = PendingData->UniqueID;
							TSet<OBJECT_UNIQUE_TYPE> ComponentObjects;
							FObjGUIDCacheData::Get().GetComponentObjects(ObjUniqueId, ComponentObjects);
							if (bOutSuccess && ObjUniqueId > 0 && !ObjLocation.IsZero() &&
								FTsRep::Cache().TrySaveObjectLocation(ObjUniqueId,
									PendingData->LocationLifetime, ObjLocation, ComponentObjects))
							{
								// The actor and live components were updated atomically with teardown.
								bool bSaved = false;
								if (FObjGUIDCacheData::Get().ObjectGUIDLookupMap.Contains(ObjUniqueId))
								{
									auto OwnerPlayerUniqueId = FObjGUIDCacheData::Get().ObjectGUIDLookupMap[ObjUniqueId].OwnerPlayerUniqueId;
									if (OwnerPlayerUniqueId > 0)
									{
										ServerSavePlayerLocation(OwnerPlayerUniqueId, ObjUniqueId, ObjLocation);
										bSaved = true;
									}
								}
								if (!bSaved)
								{
									// Grid.
									ServerSaveObjGridLocation(ObjUniqueId, ObjLocation);
								}
							}
						}
						const uint8* RawData = static_cast<uint8*>(PendingData->RawData);
						TArray<uint8> Buffer;
						Buffer.Append(RawData, PendingData->DataSize);
						TsRepArchive->PushStruct(PendingData->Key, Buffer);
#if !UE_BUILD_SHIPPING
						if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && PendingData->Key == GDebugSpecificObjectName)
						{
							UE_LOG(LogTsRepThread, Warning, TEXT("%s, PushStruct[%s] to Archive[%s] Buffer Size = '%d' or '%d'"),
								ANSI_TO_TCHAR(__FUNCTION__),
								*PendingData->Key,
								*TsRepArchive->ToString(),
								PendingData->DataSize,
								Buffer.Num());
						}
#endif
					}
					break;
					case NS_Object:
						TsRepArchive->PushObject(PendingData->Key, *static_cast<uint64*>(PendingData->RawData));
						break;
					default:
						// Discard.
						check(0);
						;
					}
				}
			}
			Updates.Reset();
		}
	}
	if (IsTriggerInRange(ERepFun_ObjPlayer_Tier1, ERepFun_ObjPlayer_TierMax))
	{
		// Handle Resend Request.
		TArray<TPair<ETsRepFunType, FServerResendObjectPropertiesData>> NextRoundRetryList;
		// Bandwidth Control Helper.
		auto LambdaIsRecentSent = [](PLAYER_UNIQUE_TYPE InPlayerUniqueId, OBJECT_UNIQUE_TYPE InObjUniqueId)
			{
				FUInt96 HashPlayerObjUniqueId(InPlayerUniqueId, InObjUniqueId);
				if (sRecentResendObjPropertiesMap.Contains(HashPlayerObjUniqueId) && FPlatformTime::Seconds() - sRecentResendObjPropertiesMap[HashPlayerObjUniqueId] < GResendObjectPropertiesThreshold)
				{
					// Skip, because too frequent.
					return true;
				}
				// Record Time.
				sRecentResendObjPropertiesMap.FindOrAdd(HashPlayerObjUniqueId) = FPlatformTime::Seconds();
				return false;
			};
		auto ExecuteResendForRoute = [](const auto* PendingData, auto&& Effect)
			{
				if (PendingData->EndpointGeneration == 0 && PendingData->PrimarySessionToken == 0)
				{
					// Periodic relevancy/replication work originates on the server and deliberately
					// applies to whichever session currently owns this player id.
					Forward<decltype(Effect)>(Effect)();
					return true;
				}
				if (PendingData->EndpointGeneration == 0 || PendingData->PrimarySessionToken == 0)
				{
					// A partially scoped route is never authoritative and must fail closed.
					return false;
				}
				return WithEndpointRouteActive(
					PendingData->PlayerUniqueId,
					PendingData->EndpointGeneration,
					PendingData->PrimarySessionToken,
					Forward<decltype(Effect)>(Effect));
			};
		while (const auto* PendingData = PendingToResendObjectPropertiesList.Pop())
		{
			auto ProcessPendingData = [&]()
			{
			INC_DWORD_STAT(STAT_RequestResendObjectsProperties);
			// Check Bandwidth Control, avoid too frequent Resend.
			if (LambdaIsRecentSent(PendingData->PlayerUniqueId, PendingData->ObjectUniqueId))
			{
				return;
			}
			if (const auto ObjTsRepArchive = GetObjSpecifyTsRepArchive(PendingData->ObjectUniqueId);
				ObjTsRepArchive)
			{
				if (!GIsBlockAllRelevancyEnabled &&
					FServerBroadcastClientsData::Get().ServerBroadcastClients.Contains(PendingData->PlayerUniqueId))
				{
					ETsRepFunType RepFunToPlayer = GetTriggerTypeByUniqueId(FServerBroadcastClientsData::Get().ServerBroadcastClients[PendingData->PlayerUniqueId]->UniqueId);
					if (IsTriggerEnabled(RepFunToPlayer))
					{
						TSREP_DEBUG_STR_LOCAL(OutDebugStr);
						FBitWriter NewlyAddedWriter(0, true);
						if (const auto* PairData = FObjGUIDCacheData::Get().Contains(PendingData->ObjectUniqueId) ? &FObjGUIDCacheData::Get()[PendingData->ObjectUniqueId] : nullptr;
							PairData && PairData->NetGUID.IsValid() &&
							ObjTsRepArchive->RequestNewlyAdded(PendingData->PlayerUniqueId, NewlyAddedWriter, PairData->OwnerPlayerUniqueId == PendingData->PlayerUniqueId TSREP_DEBUG_STR_TAIL(OutDebugStr)))
						{
							// Every property may have been filtered out for this player, leaving the writer
							// empty. Pushing that produces a payload with no property in it, which the client
							// decodes cleanly, applies nothing from, and then reports as a corrupt packet -
							// prompting a resend request that regenerates this same empty payload. Skip it.
							if (NewlyAddedWriter.GetNumBits() <= 0)
							{
								if (LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID(PendingData->PlayerUniqueId))
								{
									UE_LOG(LogTsRepThread, Verbose, TEXT("%s [ -- Step.1 -- ] - [RequestNewlyAdded] Nothing to send for Player:%llu, ObjectUniqueId:%u, NetGUID:%llu - every property filtered out for this player. Skipping push."),
										*ThreadName,
										PendingData->PlayerUniqueId,
										PendingData->ObjectUniqueId,
										PairData->NetGUID.ObjectId);
								}
							}
							else
							{
								FTsRepWriter FramedNewlyAddedWriter;
								if (!TsRepWireCompat::WriteSchemaEnvelope(
									*ObjTsRepArchive,
									NewlyAddedWriter.GetData(),
									NewlyAddedWriter.GetNumBytes(),
									FramedNewlyAddedWriter))
								{
									UE_LOG(LogTsRepThread, Error,
										TEXT("%s Failed to frame RequestNewlyAdded payload for Player[%llu] Object[%u]."),
										*ThreadName,
										PendingData->PlayerUniqueId,
										PendingData->ObjectUniqueId);
									return;
								}
								PushObjData(
									FramedNewlyAddedWriter.GetData(),
									FramedNewlyAddedWriter.GetDataSize(),
									PendingData->PlayerUniqueId,
									0,
									PairData->NetGUID,
									TSREP_DEBUG_STR(OutDebugStr)
									PairData->OwnerPlayerUniqueId == PendingData->PlayerUniqueId ? HIGH_PRIORITY : MIDDLE_PRIORITY,
									true,
									true,
									ObjTsRepArchive->GetWireSchemaEpoch(),
									ObjTsRepArchive->GetWireSchemaGeneration());
								if (GIsArchiveHashVerificationEnabled)
								{
									// Try to Verify archivehash with the Client.
									FTsRep::Thread()[ERepFun_Main]->ExecCommand(
										EServerExecCmdType::Exec_SendMessage, 0,
										FString::Printf(TEXT("%llu,%d,%llu:%s"),
											PendingData->PlayerUniqueId,
											static_cast<int32>(EServerRawDataType::DataType_ObjSpecify),
											PairData->NetGUID.ObjectId,
											*ObjTsRepArchive->CalculatePropertiesHash()));
								}
								UE_LOG(LogTsRepThread, Warning, TEXT("%s [ -- Step.1 -- ] - [RequestNewlyAdded] Player:%llu, ObjectUniqueId:%u, NetGUID:%llu, Outer:%llu, DataSize:%zu %s%s."),
									*ThreadName,
									PendingData->PlayerUniqueId,
									PendingData->ObjectUniqueId,
									PairData->NetGUID.ObjectId,
									PairData->OuterNetGUID.ObjectId,
									FramedNewlyAddedWriter.GetDataSize(),
									TSREP_DEBUG_STR_ARG(OutDebugStr), *PairData->ObjName);
								STAT_ADDITION(SentRequestNewlyAdded, 1)
							}
						}
						else
						{
							if ((GIsPendingResendWhenRequestNewlyAddedFailedEnabled || ObjTsRepArchive->IsValid()) && !PendingData->IsExceedTryCount() && FServerBroadcastClientsData::Get().Contains(PendingData->PlayerUniqueId))
							{
								QueueFailedPropertyRetry(NextRoundRetryList, sRecentResendObjPropertiesMap, RepFunToPlayer, *PendingData);
							}
							else if (!ObjTsRepArchive->IsValid())
							{
								UE_LOG(LogTsRepThread, Warning,
									TEXT("%s [ -- Step.1 -- ] - Obj[%d, %s] Player:%llu(%s) TsRepArchive is Invalid, cannot resend properties.%s"),
									*ThreadName,
									PendingData->ObjectUniqueId,
									*FObjGUIDCacheData::Get().GetObjName(PendingData->ObjectUniqueId),
									PendingData->PlayerUniqueId,
									*FTsRepUtils::GetIPAndPortFromUniqueNumber(PendingData->PlayerUniqueId),
									*ObjTsRepArchive->ToString());
							}
							else
							{
								UE_LOG(LogTsRepThread, Error,
									TEXT("%s [ -- Step.1 -- ] - Failed to RequestNewlyAdded Obj[%d, %s] Player:%llu(%s), RetryCount: %d.%s"),
									*ThreadName,
									PendingData->ObjectUniqueId,
									*FObjGUIDCacheData::Get().GetObjName(PendingData->ObjectUniqueId),
									PendingData->PlayerUniqueId,
									*FTsRepUtils::GetIPAndPortFromUniqueNumber(PendingData->PlayerUniqueId), PendingData->RetryCount,
									*ObjTsRepArchive->ToString());
							}
						}
					}
					else
					{
						check(RepFunToPlayer >= ERepFun_ObjPlayer_Tier1 && RepFunToPlayer <= ERepFun_ObjPlayer_TierMax)
					}
				}
			}
			else
			{
				UE_LOG(LogTsRepThread, Error, TEXT("%s Found no ObjUniqueId for [%u]."),
					ANSI_TO_TCHAR(__FUNCTION__),
					PendingData->ObjectUniqueId);
			}
			};
			ExecuteResendForRoute(PendingData, ProcessPendingData);
			delete PendingData;
		}
		while (const auto* PendingData = PendingToResendObjectsPropertiesList.Pop())
		{
			auto ProcessPendingData = [&]()
			{
			INC_DWORD_STAT(STAT_RequestResendObjectsProperties);
			for (auto ObjectUniqueId : PendingData->ObjectUniqueIds)
			{
				// Check Bandwidth Control, avoid too frequent Resend.
				if (LambdaIsRecentSent(PendingData->PlayerUniqueId, ObjectUniqueId))
				{
					continue;
				}
				if (const auto ObjTsRepArchive = GetObjSpecifyTsRepArchive(ObjectUniqueId);
					ObjTsRepArchive)
				{
					if (!GIsBlockAllRelevancyEnabled &&
						FServerBroadcastClientsData::Get().ServerBroadcastClients.Contains(PendingData->PlayerUniqueId))
					{
						ETsRepFunType RepFunToPlayer = GetTriggerTypeByUniqueId(FServerBroadcastClientsData::Get().ServerBroadcastClients[PendingData->PlayerUniqueId]->UniqueId);
						if (IsTriggerEnabled(RepFunToPlayer))
						{
							const auto* PairData = FObjGUIDCacheData::Get().Contains(ObjectUniqueId) ? &FObjGUIDCacheData::Get()[ObjectUniqueId] : nullptr;
							if (!GDebugSpecificObjectName.IsEmpty() && PairData && PairData->ObjName.Contains(GDebugSpecificObjectName))
							{
								UE_LOG(LogTsRepThread, Warning, TEXT("%s Pending to RequestNewlyAdded to: %s, %lu."),
									*ThreadName,
									*PairData->ObjName,
									ObjectUniqueId);
							}
							TSREP_DEBUG_STR_LOCAL(OutDebugStr);
							FBitWriter NewlyAddedWriter(0, true);
							if (PairData && PairData->NetGUID.IsValid() &&
								ObjTsRepArchive->RequestNewlyAdded(PendingData->PlayerUniqueId, NewlyAddedWriter, PairData->OwnerPlayerUniqueId == PendingData->PlayerUniqueId TSREP_DEBUG_STR_TAIL(OutDebugStr)))
							{
								// See the matching guard on the batch path above: an empty writer means every
								// property was filtered out for this player, and pushing it would send a
								// payload the client reads as corrupt and asks to have resent.
								if (NewlyAddedWriter.GetNumBits() <= 0)
								{
									if (LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID(PendingData->PlayerUniqueId))
									{
										UE_LOG(LogTsRepThread, Verbose, TEXT("%s [ -- Step.1 -- ] - [RequestNewlyAdded] Nothing to send for Player:%llu, ObjectUniqueId:%u, NetGUID:%llu - every property filtered out for this player. Skipping push."),
											*ThreadName,
											PendingData->PlayerUniqueId,
											ObjectUniqueId,
											PairData->NetGUID.ObjectId);
									}
								}
								else
								{
									FTsRepWriter FramedNewlyAddedWriter;
									if (!TsRepWireCompat::WriteSchemaEnvelope(
										*ObjTsRepArchive,
										NewlyAddedWriter.GetData(),
										NewlyAddedWriter.GetNumBytes(),
										FramedNewlyAddedWriter))
									{
										UE_LOG(LogTsRepThread, Error,
											TEXT("%s Failed to frame RequestNewlyAdded payload for Player[%llu] Object[%u]."),
											*ThreadName,
											PendingData->PlayerUniqueId,
											ObjectUniqueId);
										continue;
									}
									PushObjData(
										FramedNewlyAddedWriter.GetData(),
										FramedNewlyAddedWriter.GetDataSize(),
										PendingData->PlayerUniqueId,
										0,
										PairData->NetGUID,
										TSREP_DEBUG_STR(OutDebugStr)
										PairData->OwnerPlayerUniqueId == PendingData->PlayerUniqueId ? HIGH_PRIORITY : MIDDLE_PRIORITY,
										true,
										true,
										ObjTsRepArchive->GetWireSchemaEpoch(),
										ObjTsRepArchive->GetWireSchemaGeneration());
									if (GIsArchiveHashVerificationEnabled)
									{
										// Try to Verify archivehash with the Client.
										FTsRep::Thread()[ERepFun_Main]->ExecCommand(
											EServerExecCmdType::Exec_SendMessage, 0,
											FString::Printf(TEXT("%llu,%d,%llu:%s"),
												PendingData->PlayerUniqueId,
												static_cast<int32>(EServerRawDataType::DataType_ObjSpecify),
												PairData->NetGUID.ObjectId,
												*ObjTsRepArchive->CalculatePropertiesHash()));
									}
									if (LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID(PendingData->PlayerUniqueId))
									{
										UE_LOG(LogTsRepThread, Warning, TEXT("%s [ -- Step.1 -- ] - [RequestNewlyAdded] Player:%llu, ObjectUniqueId:%u, NetGUID:%llu, Outer:%llu, DataSize:%zu %s%s."),
											*ThreadName,
											PendingData->PlayerUniqueId,
											ObjectUniqueId,
											PairData->NetGUID.ObjectId,
											PairData->OuterNetGUID.ObjectId,
											FramedNewlyAddedWriter.GetDataSize(),
											TSREP_DEBUG_STR_ARG(OutDebugStr), *PairData->ObjName);
									}
									STAT_ADDITION(SentRequestNewlyAdded, 1)
								}
							}
							else
							{
								if (ObjTsRepArchive->IsValid())
								{
									QueueFailedPropertyRetry(NextRoundRetryList, sRecentResendObjPropertiesMap, RepFunToPlayer,
										{PendingData->PlayerUniqueId, ObjectUniqueId, 0,
										 PendingData->EndpointGeneration, PendingData->PrimarySessionToken});
								}
								else
								{
									if (LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID(PendingData->PlayerUniqueId))
									{
										UE_LOG(LogTsRepThread, Warning,
											TEXT("%s [ -- Step.1 -- ] - Obj[%d, %s] Player:%llu(%s) TsRepArchive is Invalid, cannot resend properties.%s"),
											*ThreadName,
											ObjectUniqueId,
											*FObjGUIDCacheData::Get().GetObjName(ObjectUniqueId),
											PendingData->PlayerUniqueId,
											*FTsRepUtils::GetIPAndPortFromUniqueNumber(PendingData->PlayerUniqueId),
											*ObjTsRepArchive->ToString());
									}
								}
							}
						}
						else
						{
							check(RepFunToPlayer >= ERepFun_ObjPlayer_Tier1 && RepFunToPlayer <= ERepFun_ObjPlayer_TierMax)
						}
					}
				}
				else
				{
					UE_LOG(LogTsRepThread, Error, TEXT("%s Found no ObjUniqueId for [%u]."),
						ANSI_TO_TCHAR(__FUNCTION__),
						ObjectUniqueId);
				}
			}
			};
			ExecuteResendForRoute(PendingData, ProcessPendingData);
			delete PendingData;
		}
		if (!NextRoundRetryList.IsEmpty())
		{
			FTsRep::Task().AddDelayTask([RetryList = MoveTemp(NextRoundRetryList)]()
				{
					for (const auto& Retry : RetryList)
					{
						const auto& Data = Retry.Value;
						// A scheduled retry is already bounded by the retry count. The
						// enqueue cache would otherwise discard it as a routine duplicate.
						FTsRep::Thread()[Retry.Key]->RequestResendObjectProperties(
							Data.PlayerUniqueId, Data.ObjectUniqueId, Data.RetryCount,
							Data.EndpointGeneration, Data.PrimarySessionToken, true);
					}
				}
#if !UE_BUILD_SHIPPING
				, FString::Printf(TEXT("RetryResendObjectProperties_Task_%u"), FPlatformTime::Cycles())
#endif
				, GObjectPropertyResendDelayFrames);
		}
	}
	if (IsTriggerEnabled(ERepFun_ObjRelevancy))
	{
		// Prepare Data for RPC replication.
		while (const auto* PendingData = PendingObjNetGUIDPairDataList.Pop())
		{
			if (PendingData->PairData.IsValid())
			{
				AddTsRepNetGUIDPairData(PendingData->ObjUniqueId, PendingData->PairData);
			}
			delete PendingData;
		}
	}
	if (IsTriggerEnabled(ERepFun_RPCs))
	{
		SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickPendingDataRPCs)
		ProcessNetGUIDResendLimitTestRequests();
		// RPC
		while (const auto* PendingData = PendingClientRPCDataList.Pop())
		{
			ExecuteTargetedRPCForCapturedSession(
				PendingData->UniqueId,
				*PendingData,
				[&](const uint64 ResolvedEndpointGeneration,
					const bool bAllowPreRoutePromotion)
				{
					GetPlayerSpecifyTsRPCArchiveForRoute(
						PendingData->UniqueId,
						PendingData->PrimarySessionToken,
						ResolvedEndpointGeneration,
						bAllowPreRoutePromotion)->Push(
						FTsRPCTypeHelper_ToServerRawDataType(
							TsRPC_Client, PendingData->Reliability),
						PendingData->MsgId,
						PendingData->Data,
						PendingData->DataSize,
						PendingData->Reliability,
						false TSREP_DEBUG_STR_TAIL(PendingData->DebugStr));
				});
			delete PendingData;
		}
		// For RPC that Bind to UObject in the Form of UFunction, and send to Owner only.
		while (auto* PendingData = PendingObjClientRPCDataList.Pop())
		{
			ExecuteTargetedRPCForCapturedSession(
				PendingData->PlayerUniqueId,
				*PendingData,
				[&](const uint64 ResolvedEndpointGeneration,
					const bool bAllowPreRoutePromotion)
				{
			//if (FObjGUIDCacheData::Get().Contains(PendingData->UniqueId))
#if UE_EDITOR
			EnsureMsgf(FObjGUIDCacheData::Get().Contains(PendingData->UniqueId) == FTsRep::Cache().ObjNetGUIDList.Contains(PendingData->UniqueId), TEXT("RPC Player:%llu, Object:%s%llu"),
				PendingData->PlayerUniqueId,
				*FObjGUIDCacheData::Get().GetObjName(PendingData->UniqueId),
				PendingData->UniqueId);
#endif
			uint64 NetGUIDObjectId;
			if (FTsRep::Cache().ObjNetGUIDList.Find(PendingData->UniqueId, NetGUIDObjectId))
			{
				FTsRepRPCArchive* PlayerRPCArchive =
					GetPlayerSpecifyTsRPCArchiveForRoute(
						PendingData->PlayerUniqueId,
						PendingData->PrimarySessionToken,
						ResolvedEndpointGeneration,
						bAllowPreRoutePromotion);
				for (int i = 0; i < PendingData->NetGUIDs.Num(); ++i)
				{
					PlayerRPCArchive->PushGUID(PendingData->NetGUIDs[i]);
				}
				FNetworkGUID ObjClientNetGUID;
				ObjClientNetGUID.ObjectId = static_cast<uint32>(NetGUIDObjectId);
				const ETsRPCDataType ObjClientRPCType = FTsRPCTypeHelper_SelectCompactTier(TsRPC_ObjClient, ObjClientNetGUID.ObjectId);
				const EServerRawDataType ObjClientServerType = FTsRPCTypeHelper_ToServerRawDataType(ObjClientRPCType, PendingData->Reliability);
				PlayerRPCArchive->Push(ObjClientServerType, ObjClientNetGUID, PendingData->MsgId, PendingData->Data, PendingData->DataSize, PendingData->Reliability, false TSREP_DEBUG_STR_TAIL(PendingData->DebugStr));
			}
			else
			{
				UE_LOG(LogTsRepThread, Error, TEXT("%s Found no ObjGUID for [Player:%llu, Object:%llu]."),
					ANSI_TO_TCHAR(__FUNCTION__),
					PendingData->PlayerUniqueId,
					PendingData->UniqueId);
			}
				});
			delete PendingData;
		}
		// For RPC that Bind to UObject in the Form of UFunction.
		auto LambdaFuncRPCDataPushing = [&](FTsRPCData* PendingData, ETsRPCDataType InRPCDataType, bool bInSkipOwner)
		{
			//if (FObjGUIDCacheData::Get().Contains(PendingData->UniqueId))
			uint64 NetGUIDObjectId;
			if (FTsRep::Cache().ObjNetGUIDList.Find(PendingData->UniqueId, NetGUIDObjectId))
			{
				for (int i = 0; i < PendingData->NetGUIDs.Num(); ++i)
				{
					GetObjSpecifyTsRPCArchive(PendingData->UniqueId)->PushGUID(PendingData->NetGUIDs[i]);
				}
				FNetworkGUID NetGUID;
				NetGUID.ObjectId = static_cast<uint32>(NetGUIDObjectId);
				const ETsRPCDataType ActualRPCType = FTsRPCTypeHelper_SelectCompactTier(InRPCDataType, NetGUID.ObjectId);
				const EServerRawDataType ActualServerType = FTsRPCTypeHelper_ToServerRawDataType(ActualRPCType, PendingData->Reliability);
				GetObjSpecifyTsRPCArchive(PendingData->UniqueId)->Push(ActualServerType, NetGUID, PendingData->MsgId, PendingData->Data, PendingData->DataSize, PendingData->Reliability, bInSkipOwner TSREP_DEBUG_STR_TAIL(PendingData->DebugStr));
			}
			else
			{
				FString NetGUIDsInfoStr;
				for (auto& Pair : PendingData->NetGUIDs)
				{
					NetGUIDsInfoStr.Append(FString::Printf(TEXT("%s:%llu %llu,"), *Pair.DebugStr, Pair.NetGUID.ObjectId, Pair.OuterNetGUID.ObjectId));
				}
				UE_LOG(LogTsRepThread, Error, TEXT("%s Found no ObjGUID for [%llu]. %s %s"),
					ANSI_TO_TCHAR(__FUNCTION__),
					PendingData->UniqueId,
					*NetGUIDsInfoStr, TSREP_DEBUG_STR_ARG(PendingData->DebugStr));
			}
			delete PendingData;
		};
		while (auto* PendingData = PendingObjNetMulticastRPCDataList.Pop())
		{
			LambdaFuncRPCDataPushing(PendingData, TsRPC_ObjNetMulticast, false);
		}
		while (auto* PendingData = PendingObjSimulatedNetMulticastRPCDataList.Pop())
		{
			LambdaFuncRPCDataPushing(PendingData, TsRPC_ObjSimulatedNetMulticast, true);
		}
		while (auto* PendingData = PendingRegisterNetGUIDForObjSpecificRPC.Pop())
		{
			for (auto& PairData : PendingData->PairDatas)
			{
				GetObjSpecifyTsRPCArchive(PendingData->ObjUniqueId)->PushGUID(PairData);
			}
			delete PendingData;
		}
	}
	// Replay.
	ServerTickReplayPendingData();
}

/*void FTsRepRunnable::ServerTickSavingRelevancy()
{
	IS_TS_REP_THREAD()
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickRelecancy)

	if (!IsTriggerEnabled(ERepFun_ObjRelevancy)) return;
	if (!IsTriggerEnabled(ERepFun_Connections)) return;

	while (const FServerRelevancyInitData* PendingData = PendingRelevancyList.Pop())
	{
		SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickRelecancy1)
		FTsRep::CurrentFrameCounter = PendingData->CurrentFrameCounter > FTsRep::CurrentFrameCounter ?
			PendingData->CurrentFrameCounter : FTsRep::CurrentFrameCounter;
		if (FServerBroadcastClientsData::Get().Contains(PendingData->PlayerUniqueId))
		{
			SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickRelecancy2)
			if (FServerBroadcastClientsData::Get().AddRelevancyObj(PendingData->PlayerUniqueId, PendingData->ObjUniqueId, PendingData->CurrentFrameCounter) ||
				GIsAlwaysResendObjPropertiesWhenAddRelevancyDebugEnabled)
			{
				// Return true means it's a newly added Relevancy.
				FTsRep::GetTsThread(ERepFun_Variables)->RequestResendObjectProperties(
					PendingData->PlayerUniqueId, PendingData->ObjUniqueId, 0, 0, 0);
			}
			SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickRelecancy3)
			// Broadcast to Other Threads & Update Player's Location for Universal Replication.
			PUSH_4_PARAMS_ALL_THREADS(C_ServerBroadcastClientsAddRelevancyObj, PendingData->PlayerUniqueId, PendingData->ObjUniqueId, PendingData->CurrentFrameCounter, PendingData->PlayerLocation);
			// For Universal Grids System.
			// Save to ALL TsRep Threads.
			SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickRelecancy4)
			SavePlayerLocation(PendingData->PlayerUniqueId, PendingData->PlayerLocation);
		}
		delete PendingData;
	}
}

void FTsRepRunnable::ServerTickClearingRelevancy(const uint64 InCurrentFrameCounter)
{
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickClearingRelevancy)
	//ClearBroadcastClientsObjRelevancy(InCurrentFrameCounter);
	//FServerBroadcastClientsData::Get().ClearObjRelevancy(InCurrentFrameCounter);
}*/

void FTsRepRunnable::PushNetGUIDRawData(const uint64 InPlayerUniqueId, const uint16 InFromDSPort, const FNetworkGUID InOuterNetGUID, const FNetworkGUID InNetGUID, const FString& InObjName, FVector InObjLocation, FRotator InObjRotation)
{
	check(InPlayerUniqueId != FTsRepRouter::GetTsRouterThread()->GetSlaveDSPort())
	const FTsRepNetGUIDData TsRepNetGUIDData { InFromDSPort, InOuterNetGUID, InNetGUID, InObjName, InObjLocation, InObjRotation };
	const auto AddedBytes = PushRawData(
		TsRepNetGUIDData.GetData(),
		TsRepNetGUIDData.GetDataSize(),
		0,
		InPlayerUniqueId,
		EServerRawDataType::DataType_NetGUID, TSREP_DEBUG_STR(InObjName) false, HIGH_PRIORITY);
}

void FTsRepRunnable::PushStatOpData(const FString& InPropertyName, const EStatOp InOp, const double InValue)
{
	PendingStatOpDataList.Push(new FStatOpData { InPropertyName, InOp, InValue });
}

// A single 300-actor snapshot for 60 peers can enqueue 18,000 small records
// before packet coalescing. Leave room for in-flight recovery, retaining byte and age caps.
static TAutoConsoleVariable<int32> CVarSendQueuePeerItems(TEXT("tsrep.SendQueuePeerItems"), 1024, TEXT("Maximum Main outgoing queue items per player; minimum 1."));
static TAutoConsoleVariable<int32> CVarSendQueuePeerBytes(TEXT("tsrep.SendQueuePeerBytes"), 512 * 1024, TEXT("Maximum Main outgoing payload bytes per player; minimum 65535."));
static TAutoConsoleVariable<int32> CVarSendQueueTotalItems(TEXT("tsrep.SendQueueTotalItems"), 65536, TEXT("Maximum Main outgoing queue items; minimum per-player cap."));
static TAutoConsoleVariable<int32> CVarSendQueueTotalBytes(TEXT("tsrep.SendQueueTotalBytes"), 64 * 1024 * 1024, TEXT("Maximum Main outgoing payload bytes; minimum per-player cap."));
static TAutoConsoleVariable<float> CVarSendQueueMaxAge(TEXT("tsrep.SendQueueMaxAgeSeconds"), 5.0f, TEXT("Maximum outgoing/handshake item age; expired essential state retires that endpoint."));

static TsRepClientFlowControl::FQueueLimits GetClientSendQueueLimits()
{
    TsRepClientFlowControl::FQueueLimits Limits;
    Limits.PeerItems = FMath::Max(1, CVarSendQueuePeerItems.GetValueOnAnyThread());
    Limits.PeerBytes = FMath::Max(65535, CVarSendQueuePeerBytes.GetValueOnAnyThread());
    Limits.TotalItems = FMath::Max<int64>(Limits.PeerItems, CVarSendQueueTotalItems.GetValueOnAnyThread());
    Limits.TotalBytes = FMath::Max<int64>(Limits.PeerBytes, CVarSendQueueTotalBytes.GetValueOnAnyThread());
    Limits.MaxAgeSeconds = FMath::Max(0.1f, CVarSendQueueMaxAge.GetValueOnAnyThread());
    return Limits;
}

// Confined to one tier's traversal of one player. No references to the
// archive's scratch buffer or to a client's UObject survive staging. The
// shared queue still owns each record separately and drains round-robin.
struct FTsRepRunnable::FObjectSendBatch
{
	struct FRecord
	{
		TSharedPtr<const FTsRepWireSchemaEpoch, ESPMode::ThreadSafe> Epoch;
		uint32 Generation;
		int32 Priority;
		EServerRawDataType Type;
		uint8 Size;
		uint8 Bytes[64];
	};
	FRecord Records[32];
	int32 Count = 0;
	double FirstAdded = 0;
	FTsRepRunnable& Producer;
	FTsRepRunnable& Main;
	const TsRepClientFlowControl::FQueueLimits& Limits;
	const uint64 Player;
	const uint64 Endpoint;
	const uint64 Session;

	FObjectSendBatch(FTsRepRunnable& Owner, FTsRepRunnable& Sender,
		const TsRepClientFlowControl::FQueueLimits& InLimits, uint64 PlayerId)
		: Producer(Owner), Main(Sender), Limits(InLimits), Player(PlayerId),
		  Endpoint(FServerBroadcastClientsData::Get().GetEndpointGeneration(Player)),
		  Session(FServerBroadcastClientsData::Get().GetPrimarySessionToken(Player)) {}
	~FObjectSendBatch() { Flush(); }

	void Flush()
	{
		if (!Count) return;
		const size_t Accepted = Main.PendingToSentDataList.TryPushBatch(Player, Count, FirstAdded, Limits,
			[this](size_t I) { return Records[I].Size; },
			[this](size_t I)
			{
				FRecord& Record = Records[I];
				return new FServerSideData(Player, Record.Type, Record.Bytes, Record.Size,
					Record.Priority, NO_NEED_RETRY, false, 0, Endpoint, Session,
					MoveTemp(Record.Epoch), Record.Generation);
			});
		if (Accepted != static_cast<size_t>(Count))
		{
			Main.ReportClientSendOverflow(Player, Endpoint, Session);
		}
#if UE_BUILD_DEVELOPMENT
		if (Accepted) Producer.TraceWorkerPath(EWorkerTracePath::PropertyQueued, Player);
#endif
		Count = 0;
	}

	bool Stage(EServerRawDataType Type, const void* Bytes, SIZE_T Size, int32 Priority,
		TSharedPtr<const FTsRepWireSchemaEpoch, ESPMode::ThreadSafe>& Epoch, uint32 Generation)
	{
		if (Size > sizeof(Records[0].Bytes))
		{
			Flush(); // Preserve FIFO before passing a large payload to the normal sender.
			return false;
		}
		if (!Count) FirstAdded = FPlatformTime::Seconds();
		FRecord& Record = Records[Count++];
		Record.Type = Type;
		Record.Size = static_cast<uint8>(Size);
		Record.Priority = Priority;
		Record.Epoch = MoveTemp(Epoch);
		Record.Generation = Generation;
		FMemory::Memcpy(Record.Bytes, Bytes, Size);
		if (Count == UE_ARRAY_COUNT(Records)) Flush();
		return true;
	}
};

bool FTsRepRunnable::WriteToArchiveAndPush(const EServerRawDataType RawDataType,
	FTsRepArchive* InTsRepArchive, const PLAYER_UNIQUE_TYPE InPlayerUniqueId,
	const FTsRepNetGUIDPairData& InObjGUIDPairData, const OBJECT_UNIQUE_TYPE InObjectUniqueId,
	const bool bIgnoreLOD, const bool bUsePreparedWrite,
	ETsRepArchivePushOutcome* OutPushOutcome, uint64* OutPreparationCycles, FTsRepWriteBatch* Batch, FObjectSendBatch* Sends)
{
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickArchive_PushData)
	if (OutPushOutcome)
	{
		*OutPushOutcome = ETsRepArchivePushOutcome::OtherFailure;
	}
	if (OutPreparationCycles)
	{
		*OutPreparationCycles = 0;
	}
	const bool bApplyAutonomousReliable = InObjGUIDPairData.OwnerPlayerUniqueId == InPlayerUniqueId;
	// Development-only replication trace. The seed string below is what switches the per-property
	// tracing inside FTsRepArchive::InnerWrite on (it tests the string for emptiness), so leaving
	// it unseeded is what keeps that path quiet. In Shipping the local does not exist at all and
	// every argument macro below drops it from the call - see TsRepDebugStr.h.
	TSREP_DEBUG_STR_LOCAL(DebugStr);
#if !UE_BUILD_SHIPPING
	if (LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID(InPlayerUniqueId))
	{
		DebugStr = !InTsRepArchive->IsEverSent(InPlayerUniqueId)
			// First time, print what's going been sent.
			? FString::Printf(TEXT("[ -- Step.1 -- ] - [WriteToArchiveAndPush] First Time for Player: [%llu], DataType: [%s]:\n"),
				InPlayerUniqueId,
				*UEnum::GetValueAsString(RawDataType))
			: FString::Printf(TEXT("[ -- Step.1 -- ] - [WriteToArchiveAndPush] RawDataType[%s] "),
				*UEnum::GetValueAsString(RawDataType));
	}
#endif
	const bool bFullRate = bIgnoreLOD || InObjGUIDPairData.bAlwaysRelevant || bApplyAutonomousReliable;
	const float RepLODLevelFactor = FTsRepUtils::CalculateReplicationLODFactor(
		InPlayerUniqueId, bFullRate ? 0 : InObjectUniqueId, false);
	uint32 OutBytesSkipped = 0;
	// Reliability and LOD used to traverse the same property list separately. Compute both before
	// Write mutates the change list, using one archive/player lookup and one property traversal.
	bool bNeedAck = InTsRepArchive->ApplyLODFactorAndCheckReliable(
		InPlayerUniqueId, RepLODLevelFactor, bApplyAutonomousReliable, OutBytesSkipped);
	if (OutBytesSkipped > 0)
	{
		STAT_ADDITION(NumBytesOptimized, OutBytesSkipped)
	}
	if (RawDataType == EServerRawDataType::DataType_ObjSpecify ||
		RawDataType == EServerRawDataType::DataType_ObjSpecify_Reliable ||
		RawDataType == EServerRawDataType::DataType_ObjSpecify1B ||
		RawDataType == EServerRawDataType::DataType_ObjSpecify1B_Reliable ||
		RawDataType == EServerRawDataType::DataType_ObjSpecify2B ||
		RawDataType == EServerRawDataType::DataType_ObjSpecify2B_Reliable)
	{
		if (!InObjGUIDPairData.NetGUID.IsValid())
		{
			if (OutPushOutcome)
			{
				*OutPushOutcome = ETsRepArchivePushOutcome::InvalidGuid;
			}
			return false;
		}
	}

	FTsRepPreparedWrite PreparedWrite;
	if (bUsePreparedWrite)
	{
		const uint64 PreparationStartCycles = OutPreparationCycles ? FPlatformTime::Cycles64() : 0;
		PreparedWrite = InTsRepArchive->PrepareWriteForRecipient(
			InPlayerUniqueId, bApplyAutonomousReliable);
		if (OutPreparationCycles)
		{
			*OutPreparationCycles = FPlatformTime::Cycles64() - PreparationStartCycles;
		}

		switch (PreparedWrite.Status)
		{
		case ETsRepWritePreparationStatus::FallbackToLegacy:
		case ETsRepWritePreparationStatus::Ready:
			break;
		case ETsRepWritePreparationStatus::NoProperties:
			if (OutPushOutcome)
			{
				*OutPushOutcome = ETsRepArchivePushOutcome::InitFailedOrNoProperties;
			}
			return false;
		case ETsRepWritePreparationStatus::NoChangeAfterLOD:
			if (OutPushOutcome)
			{
				*OutPushOutcome = ETsRepArchivePushOutcome::NoChangeAfterLOD;
			}
			return false;
		case ETsRepWritePreparationStatus::AllRecipientFiltered:
			if (OutPushOutcome)
			{
				*OutPushOutcome = ETsRepArchivePushOutcome::AllRecipientFiltered;
			}
			return false;
		default:
			return false;
		}
	}

	// The common no-change / fully-filtered prepared outcomes return above, so only writes that can
	// serialize (plus exact first-send fallback) pay for a writer allocation.
	// The sender copies the framed bytes before returning. Reuse a bounded
	// scratch writer so small deltas do not grow a fresh bit buffer per player.
	TOptional<FBitWriter> LocalWriter;
	const bool bUseScratch = Batch && Batch->Scratch.GetMaxBits() <= 8192;
	FBitWriter& Writer = bUseScratch ? Batch->Scratch : LocalWriter.Emplace(256, true);
	if (bUseScratch) Batch->RewindScratch();
	ETsRepDeltaWriteOutcome DeltaWriteOutcome = ETsRepDeltaWriteOutcome::NotAttempted;
	ETsRepDeltaWriteOutcome* DeltaWriteOutcomePtr = OutPushOutcome ? &DeltaWriteOutcome : nullptr;
	const ETsWriteStatus WriteStatus = PreparedWrite.IsReady()
		? InTsRepArchive->WritePrepared(InPlayerUniqueId, Writer, bApplyAutonomousReliable,
			PreparedWrite, DeltaWriteOutcomePtr TSREP_DEBUG_STR_TAIL(DebugStr), Batch)
		: InTsRepArchive->Write(InPlayerUniqueId, Writer, bApplyAutonomousReliable,
			DeltaWriteOutcomePtr TSREP_DEBUG_STR_TAIL(DebugStr));
	if (WriteStatus >= WriteStatus_Success)
	{
		if (WriteStatus == WriteStatus_FirstTimeSuccess)
		{
			// Make Sure Initialization Data Intact.
			bNeedAck = true;
		}
#if !UE_BUILD_SHIPPING
		if (!FTsRep::Cache().bIsNetProfileEnabled && !DebugStr.IsEmpty())
		{
			UE_LOG(LogTsRepThread, Log, TEXT("%s"), *DebugStr);
		}
#endif
		auto RecordDeliveryOutcome = [&](const ETsRepArchivePushOutcome Outcome)
		{
			if (OutPushOutcome)
			{
				*OutPushOutcome = MergeArchivePushOutcome(*OutPushOutcome, Outcome);
			}
		};
		FTsRepWriter FramedWriter;
		if (!TsRepWireCompat::WriteSchemaEnvelope(
			*InTsRepArchive,
			Writer.GetData(),
			Writer.GetNumBytes(),
			FramedWriter))
		{
			UE_LOG(LogTsRepThread, Error,
				TEXT("%s Failed to frame %s property payload for Player[%llu]. RawBytes[%lld] Properties[%d]."),
				ANSI_TO_TCHAR(__FUNCTION__),
				*UEnum::GetValueAsString(RawDataType),
				InPlayerUniqueId,
				Writer.GetNumBytes(),
				InTsRepArchive->GetPropertiesCount());
			return false;
		}
		const void* WireData = FramedWriter.GetData();
		const SIZE_T WireDataSize = FramedWriter.GetDataSize();
		switch (RawDataType)
		{
		case EServerRawDataType::DataType_ObjSpecify:
		case EServerRawDataType::DataType_ObjSpecify_Reliable:
		case EServerRawDataType::DataType_ObjSpecify1B:
		case EServerRawDataType::DataType_ObjSpecify1B_Reliable:
		case EServerRawDataType::DataType_ObjSpecify2B:
		case EServerRawDataType::DataType_ObjSpecify2B_Reliable:
			{
				check(InObjectUniqueId > 0)
				auto SendObjData = [&]()
				{
					const SIZE_T AcceptedBytes = PushObjData(
						WireData,
						WireDataSize,
						InPlayerUniqueId, 0,
						InObjGUIDPairData.NetGUID,
						TSREP_DEBUG_STR(DebugStr)
						InObjGUIDPairData.OwnerPlayerUniqueId == InPlayerUniqueId ? HIGH_PRIORITY :
							((RawDataType == EServerRawDataType::DataType_ObjSpecify_Reliable || RawDataType == EServerRawDataType::DataType_ObjSpecify1B_Reliable || RawDataType == EServerRawDataType::DataType_ObjSpecify2B_Reliable) ? MIDDLE_PRIORITY : LOW_PRIORITY),
						bNeedAck,
						true,
						InTsRepArchive->GetWireSchemaEpoch(),
						InTsRepArchive->GetWireSchemaGeneration(), Sends);
					RecordDeliveryOutcome(AcceptedBytes > 0 ? ETsRepArchivePushOutcome::SerializedQueued :
						ETsRepArchivePushOutcome::SerializedQueueRejected);
				};

				if (GEnableObjDataWriterOptimization > 0 && WriteStatus != WriteStatus_SuccessWithReliableAlways)
				{
					auto& CachedObjDataWriter = CachedObjDataWriterMap.FindOrAdd(InPlayerUniqueId).FindOrAdd(InObjectUniqueId);
					const uint64 ObjectId = InObjGUIDPairData.NetGUID.ObjectId;
					if (CachedObjDataWriter.GetDataSize() > 0 && CachedObjDataWriter.IsEqualWithSuffix(
						WireData, WireDataSize, &ObjectId, sizeof(ObjectId)))
					{
						RecordDeliveryOutcome(ETsRepArchivePushOutcome::SerializedDedupSuppressed);
						if (!GDebugSpecificObjectName.IsEmpty() && InObjGUIDPairData.ObjName.Contains(GDebugSpecificObjectName))
						{
							// Is Identical, Just Push, So we ignore it.
							UE_LOG(LogTsRepThread, Warning, TEXT("%s Detected Identical Obj Data for Object[%s:%llu] to Player[%llu], Skip Sending It Again."),
								*ThreadName,
								*InObjGUIDPairData.ObjName,
								InObjGUIDPairData.NetGUID.ObjectId,
								InPlayerUniqueId);
						}
					}
					else
					{
						SendObjData();
						// Cache to Later Compare.
						CachedObjDataWriter.Reset();
						CachedObjDataWriter.CopyFrom(WireData, WireDataSize);
						CachedObjDataWriter << ObjectId;
					}
				}
				else
				{
					SendObjData();
				}
				break;
			}
		case EServerRawDataType::DataType_Global:
			{
				check(InObjectUniqueId == 0)
				auto SendGlobalData = [&]()
				{
					PushRawData(WireData, WireDataSize, 0, InPlayerUniqueId, RawDataType,
						TSREP_DEBUG_STR(DebugStr) false, LOW_PRIORITY,
						InTsRepArchive->GetWireSchemaEpoch(),
						InTsRepArchive->GetWireSchemaGeneration());
					RecordDeliveryOutcome(ETsRepArchivePushOutcome::SerializedQueued);
				};
				if (GEnableObjDataWriterOptimization > 0 && WriteStatus != WriteStatus_SuccessWithReliableAlways)
				{
					auto& CachedGlobalDataWriter = CachedGlobalDataWriterMap.FindOrAdd(InPlayerUniqueId);
					if (CachedGlobalDataWriter.GetDataSize() > 0 && CachedGlobalDataWriter.IsEqual(WireData, WireDataSize))
					{
						RecordDeliveryOutcome(ETsRepArchivePushOutcome::SerializedDedupSuppressed);
						if (GIsTsRepThreadDebugEnabled)
						{
							UE_LOG(LogTsRepThread, Warning, TEXT("%s Detected Identical Global Data to Player[%llu], Skip Sending It Again."),
								*ThreadName,
								InPlayerUniqueId);
						}
					}
					else
					{
						SendGlobalData();
						CachedGlobalDataWriter.Reset();
						CachedGlobalDataWriter.CopyFrom(WireData, WireDataSize);
					}
				}
				else
				{
					SendGlobalData();
				}
			}
			break;
		case EServerRawDataType::DataType_PlayerSpecify:
		case EServerRawDataType::DataType_PlayerSpecify_Reliable:
			{
				check(InObjectUniqueId == 0)
				auto ProcessPlayerSpecifyData = [&](const PLAYER_UNIQUE_TYPE TargetPlayerId)
				{
					const bool bTreatAsReliable = bNeedAck || RawDataType == EServerRawDataType::DataType_PlayerSpecify_Reliable;
					const EServerRawDataType ResolvedRawDataType = bTreatAsReliable ? EServerRawDataType::DataType_PlayerSpecify_Reliable : EServerRawDataType::DataType_PlayerSpecify;
					auto SendPlayerSpecifyData = [&]()
					{
						PushRawData(
							WireData,
							WireDataSize,
							0,
							TargetPlayerId,
							ResolvedRawDataType,
							TSREP_DEBUG_STR(DebugStr)
							bNeedAck,
							bTreatAsReliable ? HIGH_PRIORITY : MIDDLE_PRIORITY,
							InTsRepArchive->GetWireSchemaEpoch(),
							InTsRepArchive->GetWireSchemaGeneration());
						RecordDeliveryOutcome(ETsRepArchivePushOutcome::SerializedQueued);
					};

					if (GEnableObjDataWriterOptimization > 0 && WriteStatus != WriteStatus_SuccessWithReliableAlways)
					{
						auto& CachedPlayerDataWriter = CachedPlayerSpecifyDataWriterMap.FindOrAdd(TargetPlayerId);
						if (CachedPlayerDataWriter.GetDataSize() > 0 && CachedPlayerDataWriter.IsEqual(WireData, WireDataSize))
						{
							RecordDeliveryOutcome(ETsRepArchivePushOutcome::SerializedDedupSuppressed);
							if (LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID(TargetPlayerId))
							{
								UE_LOG(LogTsRepThread, Warning, TEXT("%s Detected Identical PlayerSpecify Data for Player[%llu], Skip Sending It Again."),
									*ThreadName,
									TargetPlayerId);
							}
						}
						else
						{
							SendPlayerSpecifyData();
							CachedPlayerDataWriter.Reset();
							CachedPlayerDataWriter.CopyFrom(WireData, WireDataSize);
						}
					}
					else
					{
						SendPlayerSpecifyData();
					}
				};

				ProcessPlayerSpecifyData(InPlayerUniqueId);
				if (FServerBroadcastClientsData::Get().Contains(REPLAY_CLIENT_UNIQUE_ID))
				{
					// Special Case, Replay Client also Need this.
					ProcessPlayerSpecifyData(REPLAY_CLIENT_UNIQUE_ID);
				}
				break;
			}
		default:;
		}
		return true;
	}
	else if (WriteStatus == WriteStatus_Unreachable)
	{
		if (OutPushOutcome)
		{
			*OutPushOutcome = ETsRepArchivePushOutcome::Unreachable;
		}
		const uint64 EndpointGeneration =
			FServerBroadcastClientsData::Get().GetEndpointGeneration(InPlayerUniqueId);
		const uint64 PrimarySessionToken =
			FServerBroadcastClientsData::Get().GetPrimarySessionToken(InPlayerUniqueId);
		WithEndpointRouteActive(
			InPlayerUniqueId,
			EndpointGeneration,
			PrimarySessionToken,
			[&]()
		{
			InTsRepArchive->RemoveByPlayerUniqueId(InPlayerUniqueId);
			if (IsTriggerEnabled(ERepFun_Connections))
			{
				// Exceed try count, consider disconnected.
				PUSH_3_PARAMS_ALL_THREADS(
					C_ServerBroadcastClientsUndoHandshake,
					InPlayerUniqueId,
					EndpointGeneration,
					PrimarySessionToken);
				STAT_ADDITION(UndoHandshakeCount, 1)
			}
		});
		if (LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID(InPlayerUniqueId))
		{
			UE_LOG(LogTsRepThread, Error, TEXT("%s Exceed try count for Client[%llu] while writing Data, Marked this Client as Handshake unfinish, will try to re-connection."),
				ANSI_TO_TCHAR(__FUNCTION__),
				InPlayerUniqueId);
		}
	}
	else if (OutPushOutcome)
	{
		*OutPushOutcome = ToArchivePushFailureOutcome(DeltaWriteOutcome);
	}
	return false;
}

void FTsRepRunnable::ServerTickObjPlayerTsRepArchive()
{
	if (IsTriggerInRange(ERepFun_ObjPlayer_Tier1, ERepFun_ObjPlayer_TierMax))
	{
		SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickArchive3)
		// Release the prior pass's lifetime references even on the no-player early return below.
		// Reset retains capacity, so the steady-state pass does not reallocate this scratch array.
		ObjPlayerArchiveLifetimePins.Reset();
		ObjPlayerEarlyCullShadow.BeginTick();
		TArray<PLAYER_UNIQUE_TYPE> PlayerKeys;
		for (const auto& PlayerItr : FServerBroadcastClientsData::Get().ServerBroadcastClients)
		{
			if (!IsTriggerEnabled(GetTriggerTypeByUniqueId(PlayerItr.Value->UniqueId)))
			{
				continue;
			}
			PlayerKeys.Add(PlayerItr.Key);
		}

		// Early exit if no players to process
		if (PlayerKeys.Num() == 0)
		{
			return;
		}

		// Budget divisor fix (Option C): this object/property tick is sharded across the
		// ObjPlayer tier threads (player UniqueId % tier-count), so this thread only handles
		// PlayerKeys.Num() players (~globalN / tierCount). Those tier threads run in parallel
		// on separate cores, each with its own ~tick-length wall-clock window. The global
		// TIME_OVERDUE_ALGORITHM divides the overall budget by the *global* client count, which
		// over-throttles each tier thread by ~tierCount and needlessly drops nearby-object
		// updates. Divide by the tier-local player count instead so each thread uses its full
		// share. Clamp stays identical to TIME_OVERDUE_ALGORITHM (Min PerConnection, Max Minimum),
		// so low player counts behave exactly as before.
		const int32 NumTierPlayers = PlayerKeys.Num();
		const float PerTierPlayerBudget = NumTierPlayers > 0
			? GTimeSecondsConsumeOverall / NumTierPlayers
			: GTimeSecondsConsumePerConnection;
		const float TierTimeBudget = FMath::Max(GTimeSecondsMinimumTimeBudget,
			FMath::Min(GTimeSecondsConsumePerConnection, PerTierPlayerBudget));

		// Bound once per tick: FObjGUIDCacheData::Get() is a TThreadSingleton fetch (TLS lookup), and
		// the inner loops called it ~10x per (player, object) pair.
		auto& ObjCache = FObjGUIDCacheData::Get();
		const bool bPerObjectStat = GObjPlayerPerObjectStatEnable != 0;
		const bool bPreparedWriteEnabled =
			CVarArchive3PreparedWriteEnable.GetValueOnAnyThread() != 0;

#if STATS
		const bool bStatsCollecting = FThreadStats::IsCollectingData();
		const bool bCollectArchive3Diagnostics = GArchive3ProfileMode > 0 && bStatsCollecting;
#else
		constexpr bool bStatsCollecting = false;
		constexpr bool bCollectArchive3Diagnostics = false;
#endif
		const bool bShadowEarlyCull = bCollectArchive3Diagnostics &&
			TsRepArchive3Relevancy::IsShadowMode(CVarArchive3EarlyRelevancyCullMode.GetValueOnAnyThread());
		const bool bCollectRelevancyReasons = bCollectArchive3Diagnostics &&
			(bShadowEarlyCull || CVarArchive3RelevancyReasonsMode.GetValueOnAnyThread() == 1);
#if !UE_BUILD_SHIPPING
		const bool bCollectCandidateProfile = GObjPlayerCandidateProfileEnable != 0;
#else
		constexpr bool bCollectCandidateProfile = false;
#endif
		// Detailed funnel counters are opt-in. The small summary subset is also needed by the
		// throttled text profile, while the work-gate pair count is needed only during stat capture.
		const bool bCollectArchive3Summary =
			bCollectArchive3Diagnostics || bCollectCandidateProfile;
		const bool bCollectArchive3GateCounts =
			bStatsCollecting || bCollectCandidateProfile;
		uint64 ProfPinCycles = 0;
		uint64 ProfGatherCycles = 0;
		uint64 ProfFilterScoreCycles = 0;
		uint64 ProfSortCycles = 0;
		uint64 ProfVisitCycles = 0;
		uint64 ProfPreparationCycles = 0;

		// Pin every archive once for this complete pass. FObjCandidate can then carry a compact raw
		// pointer instead of copying a shared pointer for every admitted player/object pair. The
		// command drain and archive-map mutation are serialized outside this pass. If future code makes
		// those mutations re-entrant, candidate lookup must also use a pinned snapshot of the map.
		const uint64 PinStartCycles =
			bCollectArchive3Diagnostics ? FPlatformTime::Cycles64() : 0;
		ObjPlayerArchiveLifetimePins.Reserve(TsRepArchiveList_ObjSpecify.Num());
		for (const auto& ArchivePair : TsRepArchiveList_ObjSpecify)
		{
			if (ArchivePair.Value.IsValid())
			{
				ObjPlayerArchiveLifetimePins.Add(ArchivePair.Value);
			}
		}
		if (bCollectArchive3Diagnostics)
		{
			ProfPinCycles = FPlatformTime::Cycles64() - PinStartCycles;
		}

		// Hoisted out of the player loop: these were allocated and freed once per player (44x/tick on
		// a loaded tier thread) purely to be refilled with the same order of magnitude of entries.
		TSet<uint32> FoundObjKeys;
		TArray<uint32> AllObjKeys;
		TArray<FObjCandidate> Candidates;
		FTsRepWriteBatch WriteBatch;
		FTsRepRunnable* Main = FTsRep::Thread().Get(ERepFun_Main);
		const auto QueueLimits = GetClientSendQueueLimits();

		// [CandidateProfile] Aggregates how many (player, object) pairs this tick actually considered
		// vs. how many survived relevancy, and how many players were treated as spectators for lack of
		// a cached location. A player with no cached location currently falls into the spectator branch
		// (whole-world iteration) and then fails EVERY distance relevancy check, because the distance
		// path needs the very location that is missing -- pure waste. These counters make that visible
		// instead of inferrable. Counting is a handful of increments; the log line is gated behind
		// tsrep.ObjPlayerCandidateProfile.Enable and compiled out of Shipping entirely.
		int32 ProfPlayers = 0;
		int32 ProfSpectators = 0;
		int32 ProfNoLocationPlayers = 0;
		int32 ProfObjectsGathered = 0;
		int32 ProfMissingArchiveRejects = 0;
		int32 ProfInvalidArchiveRejects = 0;
		int32 ProfMissingGuidRejects = 0;
		int32 ProfInvalidGuidRejects = 0;
		int32 ProfCandidates = 0;
		int32 ProfCleanCulled = 0;
		int32 ProfVisitMissingGuidRejects = 0;
		int32 ProfVisitInvalidGuidRejects = 0;
		int32 ProfNotRelevant = 0;
		int32 ProfRelevant = 0;
		int32 ProfOverBudgetNoChangeSkips = 0;
		int32 ProfWriteAttempts = 0;
		int32 ProfWriteSuccesses = 0;
		FTsRepArchiveWriteOutcomeCounts ProfWriteOutcomes;
		int32 ProfNewlyRelevant = 0;
		int32 ProfRelevancyOutcomes[static_cast<int32>(ETsRepRelevancyOutcome::Count)] = {};
		int32 ProfHasValidOuter = 0, ProfParentResolved = 0, ProfParentLocationFallback = 0;
		auto ApplyLODAndTrackBudgetSkip = [&](FTsRepArchive* Archive, PLAYER_UNIQUE_TYPE PlayerUniqueId)
		{
			const bool bSkip = ApplyLODAndCheckHasChanges(Archive, PlayerUniqueId);
			if (bSkip && bCollectArchive3Diagnostics)
			{
				++ProfOverBudgetNoChangeSkips;
			}
			return bSkip;
		};

		for (const PLAYER_UNIQUE_TYPE PlayerUniqueId : PlayerKeys)
		{
			SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickArchive3_1)
			// Time Seconds Limitation for One Connection.
			auto TimeSecondsLoopStart = FPlatformTime::Seconds();
			// Tier-local per-connection budget (see NumTierPlayers comment above).
			const float TimeBudget = TierTimeBudget;
			int32 ObjIterationCounter = 0;
			// Logics...
			const uint64 GatherStartCycles =
				bCollectArchive3Diagnostics ? FPlatformTime::Cycles64() : 0;
			FoundObjKeys.Reset();
			// bHasPlayerLocation mirrors what IsRelevancyFor's own PlayerLocationList.Find returned --
			// i.e. "is there an entry", NOT "is the location non-zero". The two differ only for a
			// player genuinely standing at the world origin, and conflating them there would silently
			// disable that player's distance relevancy. bIsSpectator keeps its original IsZero() test
			// (which is how a missing entry surfaces through GetPlayerLocation).
			FVector_NetQuantize CachedPlayerLocation(FVector::ZeroVector);
			const bool bHasPlayerLocation = FTsRep::Cache().PlayerLocationList.Find(PlayerUniqueId, CachedPlayerLocation);
			FVector PlayerLocation = FServerBroadcastClientsData::Get().GetPlayerLocation(PlayerUniqueId);
			bool bIsSpectator = PlayerLocation.IsZero() || PlayerUniqueId == REPLAY_CLIENT_UNIQUE_ID;
			if (bCollectArchive3Summary)
			{
				++ProfPlayers;
			}
			if (bIsSpectator)
			{
				if (bCollectArchive3Summary)
				{
					++ProfSpectators;
				}
				// The case worth surfacing: a real player with no cached location. It lands in this
				// whole-world branch and then fails every distance check, because the distance path
				// needs the location that is missing.
				if (!bHasPlayerLocation && PlayerUniqueId != REPLAY_CLIENT_UNIQUE_ID)
				{
					if (bCollectArchive3Summary)
					{
						++ProfNoLocationPlayers;
					}
				}
				// Use the map's existing key order, without building and hashing
				// the same whole-world set for every spectator.
				if (AllObjKeys.Num() != ObjCache.ObjectGUIDLookupMap.Num())
				{
					ObjCache.ObjectGUIDLookupMap.GenerateKeyArray(AllObjKeys);
				}
			}
			else
			{
				FTsRepUtils::GetNeighbourObjs(PlayerLocation, FoundObjKeys);
				// Also append Always Relevancy Objects.
				FoundObjKeys.Append(ObjCache.ObjectUniqueIdAlwaysRelevancyList);
				if (const TSet<OBJECT_UNIQUE_TYPE>* PlayerAlwaysRelevancy = ObjCache.PlayerAlwaysRelevancyObjUniqueIdLookupMap.Find(PlayerUniqueId))
				{
					// Append Player's Always Relevancy Objects.
					FoundObjKeys.Append(*PlayerAlwaysRelevancy);
				}
			}
			if (bCollectArchive3Diagnostics)
			{
				ProfObjectsGathered += bIsSpectator ? AllObjKeys.Num() : FoundObjKeys.Num();
			}
			if (bCollectArchive3Diagnostics)
			{
				ProfGatherCycles += FPlatformTime::Cycles64() - GatherStartCycles;
			}

			// Graceful-degradation ordering (Option B): the per-connection time budget can break
			// out of this loop before every object is processed. With raw TSet iteration the
			// objects that get dropped are in hash order — i.e. random — so a player's own pawn
			// is as likely to be cut as a distant prop. Build a priority-ordered list so that if
			// the budget runs out we have already sent what matters most: the player's owned
			// objects first, then nearest-to-farthest.
			//
			// Filter-then-sort: the archive/GUID-cache gates used to run AFTER the sort, so every
			// neighbour object without a replication archive still paid for priority computation and
			// sort participation. They are cheap rejections, so applying them while building the
			// candidate list shrinks what gets sorted. Each surviving candidate also carries its
			// archive pointer so the inner loop below does not look that up again.
			//
			// Sort key is DISTANCE SQUARED, not distance: it orders identically (both are
			// non-negative and sqrt is monotonic) and skips a sqrt per object. Owned objects get -1
			// so they always sort first. The key is stored inline so the comparator touches no map
			// at all -- the old comparator did two TMap lookups per comparison, i.e. O(n log n)
			// hash probes just to order the list.
			const uint64 FilterScoreStartCycles =
				bCollectArchive3Diagnostics ? FPlatformTime::Cycles64() : 0;
			Candidates.Reset();
			Candidates.Reserve(bIsSpectator ? AllObjKeys.Num() : FoundObjKeys.Num());
			auto Gather = [&](const auto& Keys)
			{
				for (const uint32 ObjUniqueId : Keys)
				{
					const TSharedPtr<FTsRepArchive>* ArchivePtr = TsRepArchiveList_ObjSpecify.Find(ObjUniqueId);
					if (!ArchivePtr)
					{
						if (bCollectArchive3Diagnostics)
						{
							++ProfMissingArchiveRejects;
						}
						continue;
					}
					FTsRepArchive* TsRepArchive = ArchivePtr->Get();
					if (!TsRepArchive || !TsRepArchive->IsValid() || !TsRepArchive->HasBegunPlay())
					{
						if (bCollectArchive3Diagnostics)
						{
							++ProfInvalidArchiveRejects;
						}
						// ClearObj(ObjUniqueId);
						continue;
					}
					const FTsRepNetGUIDPairData* ObjPair = ObjCache.Find(ObjUniqueId);
					if (!ObjPair)
					{
						if (bCollectArchive3Diagnostics)
						{
							++ProfMissingGuidRejects;
						}
						continue;
					}
					if (!ObjPair->NetGUID.IsValid())
					{
						if (bCollectArchive3Diagnostics)
						{
							++ProfInvalidGuidRejects;
						}
						continue;
					}
					// Dirty/first-send archives always run. A clean archive may still need the relevancy
					// check when this player is not currently relevant: entering distance (or inheriting
					// parent relevancy) sets bOutNewlyAdded and schedules the required full-state resend.
					// Once relevancy is established, clean archives retain the fast path.
					const bool bArchiveNeedsWork = TsRepArchive->NeedsReplicationEvaluation(PlayerUniqueId);
					if (!bArchiveNeedsWork)
					{
						// Keep the common dirty path at one gate lookup. Established-relevancy membership
						// is needed only to decide whether a clean candidate can be culled safely.
						const bool bHasEstablishedRelevancy =
							FObjGUIDCacheData::IsRelevancyPair(*ObjPair, PlayerUniqueId);
						if (!TsRepCandidateWorkGate::ShouldEvaluate(
							bArchiveNeedsWork,
							bHasEstablishedRelevancy,
							PlayerUniqueId == REPLAY_CLIENT_UNIQUE_ID))
						{
							if (bCollectArchive3GateCounts)
							{
								++ProfCleanCulled;
							}
							continue;
						}
					}
					if (bShadowEarlyCull)
					{
						ObjPlayerEarlyCullShadow.Predict(ObjUniqueId, TsRepArchive3Relevancy::PredictRootReject(
							PlayerUniqueId == REPLAY_CLIENT_UNIQUE_ID,
							FObjGUIDCacheData::IsRelevancyPair(*ObjPair, PlayerUniqueId),
							ObjPair->OuterNetGUID.IsValid(), ObjPair->bOnlyRelevancyToOwner, bHasPlayerLocation));
					}
					// Ordering rules live in TsRepCandidateOrder so the automation tests
					// (TsRep.CandidateOrder.*) cover the same code production runs. Spectators are left
					// unscored -- see the sort guard below.
					float SortKey = 0.0f;
					if (!bIsSpectator)
					{
						// Matches FObjGUIDCacheData::IsOwner, without the map lookup.
						const bool bIsOwner = PlayerUniqueId > 0 && ObjPair->OwnerPlayerUniqueId == PlayerUniqueId;
						double DistanceSquared = 0.0;
						if (!bIsOwner)
						{
							// Mirrors GetDistance's parent fallback, minus the sqrt. Zero-initialized
							// because FVector_NetQuantize's default ctor does not initialize and Find only
							// writes on a hit (the same trap GetDistance itself still has).
							FVector_NetQuantize ObjLocation(FVector::ZeroVector);
							if (!FTsRep::Cache().ObjLocationList.Find(ObjUniqueId, ObjLocation))
							{
								if (const OBJECT_UNIQUE_TYPE ParentObjUniqueId = ObjCache.GetParentObjUniqueIdPair(*ObjPair))
								{
									FTsRep::Cache().ObjLocationList.Find(ParentObjUniqueId, ObjLocation);
								}
							}
							// CachedPlayerLocation, not PlayerLocation: same source GetDistance reads, so
							// the ordering matches the distance the relevancy check will compute.
							DistanceSquared = FVector::DistSquared(CachedPlayerLocation, ObjLocation);
						}
						SortKey = TsRepCandidateOrder::MakeSortKey(bIsOwner, DistanceSquared);
					}
					Candidates.Add(FObjCandidate { SortKey, ObjUniqueId, TsRepArchive });
				}
			};
			if (bIsSpectator) Gather(AllObjKeys);
			else Gather(FoundObjKeys);
			if (bCollectArchive3GateCounts)
			{
				ProfCandidates += Candidates.Num();
			}
			if (bCollectArchive3Diagnostics)
			{
				ProfFilterScoreCycles += FPlatformTime::Cycles64() - FilterScoreStartCycles;
			}
			// Spectators have no meaningful location (and FoundObjKeys may be the entire world), so
			// their keys were left unscored above; skip the sort for them as before.
			const uint64 SortStartCycles =
				bCollectArchive3Diagnostics ? FPlatformTime::Cycles64() : 0;
			if (!bIsSpectator && Candidates.Num() > 1)
			{
				Candidates.Sort([](const FObjCandidate& A, const FObjCandidate& B)
				{
					return TsRepCandidateOrder::ShouldVisitFirst(A.SortKey, B.SortKey);
				});
			}
			if (bCollectArchive3Diagnostics)
			{
				ProfSortCycles += FPlatformTime::Cycles64() - SortStartCycles;
			}

			TOptional<FObjectSendBatch> Sends;
			// Detailed diagnostics need immediate per-item admission results.
			// Replay admission also acquires a recording lease per item.
			if (Main && !bCollectArchive3Diagnostics && PlayerUniqueId != REPLAY_CLIENT_UNIQUE_ID &&
				!FTsRep::Cache().bIsNetProfileEnabled && !GIsTsRepThreadDebugEnabled &&
				GPlayerUniqueIdToDebug.IsEmpty() && !GObjSpecificDataSendTraceEnabled)
			{
				Sends.Emplace(*this, *Main, QueueLimits, PlayerUniqueId);
			}
			const uint64 VisitStartCycles =
				bCollectArchive3Diagnostics ? FPlatformTime::Cycles64() : 0;
			for (const FObjCandidate& Candidate : Candidates)
			{
				const uint32 ObjUniqueId = Candidate.ObjUniqueId;
				FTsRepArchive* TsRepArchive = Candidate.Archive;
				// Per-object scopes below are gated -- see GObjPlayerPerObjectStatEnable.
				CONDITIONAL_SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickArchive3_3, bPerObjectStat)
				// STAT_ADDITION(ObjPendingAckedCount, TsRepArchive->GetPendingAckedCount(PlayerUniqueId))
				// Re-resolved per candidate rather than cached in FObjCandidate -- see the note there.
				// The reason is POINTER INVALIDATION, not removal: SaveNewlyAddedObjRelevancy ->
				// SaveRelevancy does a FindOrAdd on ObjectGUIDLookupMap, and inserting a child
				// component's missing entry can rehash the map, dangling every pointer a previous
				// iteration handed out. Entries are only ever REMOVED by the pending-data command
				// drain, which does not run reentrantly inside this tick, so the null branch below is
				// defensive rather than reachable today. Still one lookup for the whole iteration: it
				// feeds the NetGUID gate, the relevancy check, and the logs.
				const FTsRepNetGUIDPairData* ObjPairPtr = ObjCache.Find(ObjUniqueId);
				if (!ObjPairPtr)
				{
					if (bShadowEarlyCull) ObjPlayerEarlyCullShadow.Observe(ObjUniqueId, ETsRepRelevancyOutcome::Count, false);
					if (bCollectArchive3Diagnostics)
					{
						++ProfVisitMissingGuidRejects;
					}
					continue;
				}
				if (const auto& ObjPair = *ObjPairPtr;
						ObjPair.NetGUID.IsValid())
				{
					CONDITIONAL_SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickArchive3_4, bPerObjectStat);
					// Check Connection Relevancy
					// Handle Property Replication.
					bool bOutNewlyAdded = false;
					bool bRelevant;
					if (bCollectRelevancyReasons)
					{
						FTsRepRelevancyDiagnostic Diagnostic;
						bRelevant = FTsRepUtils::IsRelevancyForCachedDiagnostic(PlayerUniqueId, ObjUniqueId, ObjPair,
							bHasPlayerLocation ? &CachedPlayerLocation : nullptr, bOutNewlyAdded, Diagnostic);
						++ProfRelevancyOutcomes[static_cast<int32>(Diagnostic.Outcome)];
						ProfHasValidOuter += Diagnostic.bHasValidOuter;
						ProfParentResolved += Diagnostic.bParentResolved;
						ProfParentLocationFallback += Diagnostic.bParentLocationFallback;
						if (bShadowEarlyCull) ObjPlayerEarlyCullShadow.Observe(ObjUniqueId, Diagnostic.Outcome, bOutNewlyAdded);
					}
					else
					{
						bRelevant = FTsRepUtils::IsRelevancyForCached(PlayerUniqueId, ObjUniqueId, ObjPair,
							bHasPlayerLocation ? &CachedPlayerLocation : nullptr, bOutNewlyAdded);
					}
					if (bRelevant)
					{
						CONDITIONAL_SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickArchive3_5, bPerObjectStat);
						if (bCollectArchive3Summary)
						{
							++ProfRelevant;
						}
						if (bOutNewlyAdded)
						{
							if (bCollectArchive3Diagnostics)
							{
								++ProfNewlyRelevant;
							}
						}
						// Batched time check: only check every kTimeOverdueBatchSize objects to reduce overhead
						TIME_OVERDUE_CONTINUE_BATCHED(ApplyLODAndTrackBudgetSkip, TsRepArchive, PlayerUniqueId, ObjIterationCounter, kTimeOverdueBatchSize, TimeBudget);
						CONDITIONAL_SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickArchive3_5_1, bPerObjectStat);
#if !UE_BUILD_SHIPPING
						if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() &&
							(TsRepArchive->HasPropertyName(GDebugSpecificObjectName) || ObjPair.ObjName.Contains(GDebugSpecificObjectName)))
						{
							if (TsRepArchive->HasAnyChanged(PlayerUniqueId))
							{
								UE_LOG(LogTsRepThread, Warning, TEXT("%s %s = %s PushObjData to Player[%llu] with Archive[%s]."),
									ANSI_TO_TCHAR(__FUNCTION__),
									*GDebugSpecificObjectName,
									*TsRepArchive->GetPropertyValueByName(GDebugSpecificObjectName),
									PlayerUniqueId,
									*ObjPair.ObjName);
							}
							else
							{
								UE_LOG(LogTsRepThread, Log, TEXT("%s %s = %s PushObjData to Player[%llu] with Archive[%s]."),
									ANSI_TO_TCHAR(__FUNCTION__),
									*GDebugSpecificObjectName,
									*TsRepArchive->GetPropertyValueByName(GDebugSpecificObjectName),
									PlayerUniqueId,
									*ObjPair.ObjName);
							}
						}
#endif
						if (bCollectArchive3Diagnostics)
						{
							++ProfWriteAttempts;
						}
						ETsRepArchivePushOutcome PushOutcome = ETsRepArchivePushOutcome::OtherFailure;
						uint64 PreparationCycles = 0;
						const bool bWriteSucceeded = WriteToArchiveAndPush(
							EServerRawDataType::DataType_ObjSpecify,
							TsRepArchive,
							PlayerUniqueId,
							ObjPair,
							ObjUniqueId,
							bOutNewlyAdded,
							bPreparedWriteEnabled,
							bCollectArchive3Diagnostics ? &PushOutcome : nullptr,
							bCollectArchive3Diagnostics ? &PreparationCycles : nullptr,
							NumTierPlayers > 1 ? &WriteBatch : nullptr, Sends.IsSet() ? &Sends.GetValue() : nullptr);
						if (bCollectArchive3Diagnostics)
						{
							ProfWriteOutcomes.Record(PushOutcome);
							ProfPreparationCycles += PreparationCycles;
						}
						if (bWriteSucceeded)
						{
							if (bCollectArchive3Diagnostics)
							{
								++ProfWriteSuccesses;
							}
							// Copied out before SaveNewlyAddedObjRelevancy below: its recursion into child
							// components can FindOrAdd entries that ObjectGUIDLookupMap does not have yet,
							// and that insert can rehash the map and dangle ObjPair -- which the debug log
							// further down still reads.
							const FNetworkGUID LoggedNetGUID = ObjPair.NetGUID;
							const PLAYER_UNIQUE_TYPE LoggedOwnerPlayerUniqueId = ObjPair.OwnerPlayerUniqueId;
							if (bOutNewlyAdded)
							{
								TArray<uint32> OutPendingResendObjectIds;
								SaveNewlyAddedObjRelevancy(PlayerUniqueId, ObjUniqueId, false, OutPendingResendObjectIds);
								if (OutPendingResendObjectIds.Num() > 0 && FServerBroadcastClientsData::Get().ServerBroadcastClients.Contains(PlayerUniqueId))
								{
									ETsRepFunType RepFunToPlayer = GetTriggerTypeByUniqueId(FServerBroadcastClientsData::Get().ServerBroadcastClients[PlayerUniqueId]->UniqueId);
									if (IsTriggerEnabled(RepFunToPlayer))
									{
										FTsRep::Thread()[RepFunToPlayer]->RequestResendObjectsProperties(
											PlayerUniqueId, OutPendingResendObjectIds, 0, 0, 0);
									}
								}
							}
							if (LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID(PlayerUniqueId))
							{
								UE_LOG(LogTsRepThread, Log, TEXT("%s [ -- Step.2.1 -- ] Pending to Send Data to Player[%llu] for Object[%d,%s,%s,OwnerPuid:%llu%s]."),
									*ThreadName,
									PlayerUniqueId,
									ObjUniqueId,
									*LoggedNetGUID.ToString(),
									*FObjGUIDCacheData::Get().GetObjName(ObjUniqueId),
									LoggedOwnerPlayerUniqueId,
									LoggedOwnerPlayerUniqueId == PlayerUniqueId ? TEXT("<Self>") : TEXT("")
								);
							}
						}
					}
					else
					{
						if (bCollectArchive3Diagnostics)
						{
							++ProfNotRelevant;
						}
					}
				}
				else
				{
					if (bCollectArchive3Diagnostics)
					{
						++ProfVisitInvalidGuidRejects;
					}
					if (bShadowEarlyCull) ObjPlayerEarlyCullShadow.Observe(ObjUniqueId, ETsRepRelevancyOutcome::Count, false);
					if (LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID(PlayerUniqueId))
					{
						UE_LOG(LogTsRepThread, Error, TEXT("%s Player[%llu] is found no Object NetGUID [%d, %s]."),
							*ThreadName,
							PlayerUniqueId,
							ObjUniqueId,
							*FObjGUIDCacheData::Get().GetObjName(ObjUniqueId)
						);
					}
				}
			}
			if (bCollectArchive3Diagnostics)
			{
				ProfVisitCycles += FPlatformTime::Cycles64() - VisitStartCycles;
			}
			if (bShadowEarlyCull) ObjPlayerEarlyCullShadow.FinishPlayer();
		}

		// ProfCandidates contains every archive that passed the work gate; ProfCleanCulled contains
		// every archive rejected by it. Emit the two capture counters once per worker tick rather than
		// from the per-(player, object) hot loop. In Mode 1 the funnel is deliberately closed:
		// Gathered = pre-gate rejects + CleanCulled + Candidates; Candidates = visit rejects +
		// NotRelevant + Relevant; Relevant = OverBudgetNoChangeSkips + WriteAttempts;
		// WriteAttempts = exclusive write failures + Serialized; Serialized = DedupSuppressed + Queued + QueueRejected.
		INC_DWORD_STAT_BY(STAT_TsRepThread_ArchiveWorkGateChecks, ProfCandidates + ProfCleanCulled);
		INC_DWORD_STAT_BY(STAT_TsRepThread_ArchiveWorkGateCleanCulls, ProfCleanCulled);
		if (bCollectArchive3Diagnostics)
		{
			checkSlow(ProfWriteOutcomes.IsAttemptFunnelClosed(ProfWriteAttempts));
			checkSlow(ProfWriteOutcomes.IsSerializedFunnelClosed());
			checkSlow(ProfWriteSuccesses == ProfWriteOutcomes.Serialized);
			INC_FLOAT_STAT_BY(STAT_TsRepThread_Archive3PinMs,
				static_cast<float>(FPlatformTime::ToMilliseconds64(ProfPinCycles)));
			INC_FLOAT_STAT_BY(STAT_TsRepThread_Archive3PlayerGatherMs,
				static_cast<float>(FPlatformTime::ToMilliseconds64(ProfGatherCycles)));
			INC_FLOAT_STAT_BY(STAT_TsRepThread_Archive3FilterScoreMs,
				static_cast<float>(FPlatformTime::ToMilliseconds64(ProfFilterScoreCycles)));
			INC_FLOAT_STAT_BY(STAT_TsRepThread_Archive3SortMs,
				static_cast<float>(FPlatformTime::ToMilliseconds64(ProfSortCycles)));
			INC_FLOAT_STAT_BY(STAT_TsRepThread_Archive3VisitMs,
				static_cast<float>(FPlatformTime::ToMilliseconds64(ProfVisitCycles)));
			INC_FLOAT_STAT_BY(STAT_TsRepThread_Archive3PrepareWriteMs,
				static_cast<float>(FPlatformTime::ToMilliseconds64(ProfPreparationCycles)));
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3Players, ProfPlayers);
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3ArchivesPinned,
				ObjPlayerArchiveLifetimePins.Num());
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3Spectators, ProfSpectators);
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3NoLocationPlayers, ProfNoLocationPlayers);
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3ObjectsGathered, ProfObjectsGathered);
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3MissingArchiveRejects, ProfMissingArchiveRejects);
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3InvalidArchiveRejects, ProfInvalidArchiveRejects);
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3MissingGuidRejects, ProfMissingGuidRejects);
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3InvalidGuidRejects, ProfInvalidGuidRejects);
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3Candidates, ProfCandidates);
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3VisitMissingGuidRejects, ProfVisitMissingGuidRejects);
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3VisitInvalidGuidRejects, ProfVisitInvalidGuidRejects);
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3NotRelevant, ProfNotRelevant);
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3Relevant, ProfRelevant);
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3OverBudgetNoChangeSkips,
				ProfOverBudgetNoChangeSkips);
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3WriteAttempts, ProfWriteAttempts);
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3WriteSuccesses, ProfWriteSuccesses);
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3PreparedWriteEnabledAttempts,
				bPreparedWriteEnabled ? ProfWriteAttempts : 0);
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3WriteNoChangeAfterLOD,
				ProfWriteOutcomes.NoChangeAfterLOD);
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3WriteAllRecipientFiltered,
				ProfWriteOutcomes.AllRecipientFiltered);
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3WriteInitFailedOrNoProperties,
				ProfWriteOutcomes.InitFailedOrNoProperties);
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3WriteInnerEmpty,
				ProfWriteOutcomes.InnerWriteEmpty);
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3WriteEmptyWriter,
				ProfWriteOutcomes.EmptyWriter);
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3WriteInvalidGuid,
				ProfWriteOutcomes.InvalidGuid);
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3WriteUnreachable,
				ProfWriteOutcomes.Unreachable);
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3WriteOtherFailures,
				ProfWriteOutcomes.OtherFailures);
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3WriteSerialized,
				ProfWriteOutcomes.Serialized);
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3WriteDedupSuppressed,
				ProfWriteOutcomes.DedupSuppressed);
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3WriteQueued,
				ProfWriteOutcomes.Queued);
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3WriteQueueRejected, ProfWriteOutcomes.QueueRejected);
			if (bCollectRelevancyReasons)
			{
				int32 Classified = 0, ClassifiedRelevant = 0;
				for (int32 Index = 0; Index < static_cast<int32>(ETsRepRelevancyOutcome::Count); ++Index)
				{
					Classified += ProfRelevancyOutcomes[Index];
					if (TsRepArchive3Relevancy::IsRelevant(static_cast<ETsRepRelevancyOutcome>(Index)))
						ClassifiedRelevant += ProfRelevancyOutcomes[Index];
				}
				checkSlow(Classified == ProfRelevant + ProfNotRelevant);
				checkSlow(ClassifiedRelevant == ProfRelevant);
				checkSlow(ProfNewlyRelevant ==
					ProfRelevancyOutcomes[static_cast<int32>(ETsRepRelevancyOutcome::ParentInheritedRelevant)] +
					ProfRelevancyOutcomes[static_cast<int32>(ETsRepRelevancyOutcome::DistanceRelevant)]);
				INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3RelBlockedAll, ProfRelevancyOutcomes[static_cast<int32>(ETsRepRelevancyOutcome::BlockedAll)]);
				INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3RelReplayRelevant, ProfRelevancyOutcomes[static_cast<int32>(ETsRepRelevancyOutcome::ReplayRelevant)]);
				INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3RelEstablishedRelevant, ProfRelevancyOutcomes[static_cast<int32>(ETsRepRelevancyOutcome::EstablishedRelevant)]);
				INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3RelParentInheritedRelevant, ProfRelevancyOutcomes[static_cast<int32>(ETsRepRelevancyOutcome::ParentInheritedRelevant)]);
				INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3RelOwnerOnlyReject, ProfRelevancyOutcomes[static_cast<int32>(ETsRepRelevancyOutcome::OwnerOnlyReject)]);
				INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3RelDistanceDisabledReject, ProfRelevancyOutcomes[static_cast<int32>(ETsRepRelevancyOutcome::DistanceDisabledReject)]);
				INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3RelMissingPlayerLocationReject, ProfRelevancyOutcomes[static_cast<int32>(ETsRepRelevancyOutcome::MissingPlayerLocationReject)]);
				INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3RelMissingObjectLocationReject, ProfRelevancyOutcomes[static_cast<int32>(ETsRepRelevancyOutcome::MissingObjectLocationReject)]);
				INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3RelOutsideCullReject, ProfRelevancyOutcomes[static_cast<int32>(ETsRepRelevancyOutcome::OutsideCullReject)]);
				INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3RelDistanceRelevant, ProfRelevancyOutcomes[static_cast<int32>(ETsRepRelevancyOutcome::DistanceRelevant)]);
				INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3RelHasValidOuter, ProfHasValidOuter);
				INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3RelParentResolved, ProfParentResolved);
				INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3RelParentLocationFallback, ProfParentLocationFallback);
			}
			if (bShadowEarlyCull)
			{
				checkSlow(ObjPlayerEarlyCullShadow.IsClosed());
				INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3ShadowPredicted, ObjPlayerEarlyCullShadow.Predicted);
				INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3ShadowActualReject, ObjPlayerEarlyCullShadow.ActualReject);
				INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3ShadowActualRelevant, ObjPlayerEarlyCullShadow.ActualRelevant);
				INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3ShadowActualNewlyRelevant, ObjPlayerEarlyCullShadow.ActualNewlyRelevant);
				INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3ShadowReasonChanged, ObjPlayerEarlyCullShadow.ReasonChanged);
				INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3ShadowNoAuthoritativeDecision, ObjPlayerEarlyCullShadow.NoAuthoritativeDecision);
				INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3ShadowStorageOverflow, ObjPlayerEarlyCullShadow.StorageOverflow);
			}
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive3NewlyRelevant, ProfNewlyRelevant);
		}

		// [CandidateProfile] ~1Hz summary of the candidate funnel (see the counters' declaration).
		// Read Relevant/Candidates as the hit rate of this tick's relevancy work: a low ratio means
		// most of the thread's time went into deciding NOT to send. NoLocPlayers > 0 means at least
		// one non-replay player was iterating the whole world and could not pass any distance check.
#if !UE_BUILD_SHIPPING
		if (GObjPlayerCandidateProfileEnable != 0 && ProfPlayers > 0)
		{
			const double NowSeconds = FPlatformTime::Seconds();
			if (NowSeconds - CachedLastCandidateProfileLogSeconds >= (double)GObjPlayerCandidateProfileLogIntervalSeconds)
			{
				CachedLastCandidateProfileLogSeconds = NowSeconds;
				UE_LOG(LogTsRepThread, Log, TEXT("%s [CandidateProfile] Players=%d (Spectators=%d, NoLocPlayers=%d) Candidates=%d CleanCulled=%d Relevant=%d (%.1f%%) PerPlayerCandidates=%.1f"),
					*ThreadName,
					ProfPlayers,
					ProfSpectators,
					ProfNoLocationPlayers,
					ProfCandidates,
					ProfCleanCulled,
					ProfRelevant,
					ProfCandidates > 0 ? 100.0f * (float)ProfRelevant / (float)ProfCandidates : 0.0f,
					(float)ProfCandidates / (float)ProfPlayers);
			}
		}
#endif
		ObjPlayerArchiveLifetimePins.Reset();
	}
}

void FTsRepRunnable::ServerTickTsRepArchive()
{
	IS_TS_REP_THREAD()
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickArchive)

	if (!IsTriggerEnabled(ERepFun_Variables) && !IsTriggerEnabled(ERepFun_RPCs)) return ;

	// STAT_SET_VALUE(ObjPendingAckedCount, 0)
	// Build the eligible player list before calculating fair shares so invalid connections do not dilute
	// the denominator or get counted as skipped when the shared pool expires.
	TArray<PLAYER_UNIQUE_TYPE> ShuffledPlayerIds;
	FServerBroadcastClientsData::Get().ServerBroadcastClients.GetKeys(ShuffledPlayerIds);
	ShuffledPlayerIds.RemoveAll([](const PLAYER_UNIQUE_TYPE PlayerUniqueId)
	{
		const auto* PlayerData = FServerBroadcastClientsData::Get().ServerBroadcastClients.Find(PlayerUniqueId);
		return !PlayerData || !(*PlayerData)->IsValid();
	});
	const int32 NumBroadcastClients = ShuffledPlayerIds.Num();
	// Shuffle player iteration order each tick so no single player is always last when budget expires.
	for (int32 i = ShuffledPlayerIds.Num() - 1; i > 0; --i)
	{
		ShuffledPlayerIds.Swap(i, FMath::RandRange(0, i));
	}
	// Compact, shuffled-order contexts consumed by Archive5. Only players actually admitted before
	// the shared pool expires are appended, so multicast cannot re-enter a skipped player.
	TArray<FArchive5AdmittedPlayer> Archive5AdmittedPlayers;
	Archive5AdmittedPlayers.Reserve(NumBroadcastClients);
	// Mode 1: shared pool — track overall wall-time across all players.
	const double OverallLoopStart = FPlatformTime::Seconds();

	// [PerConnCostProfile] Per-tick aggregation of each player's main replication-block wall time
	// (variable + player-specific RPC pass). Gated by tsrep.TimeBudgetProfile.Enable. A player's
	// cost is measured as the delta between consecutive loop-iteration start timestamps, so the
	// measurement is immune to the mid-loop `continue`s the budget macros can trigger. The final
	// player is closed out right after the loop, before the object-multicast RPC pass runs.
	const bool bPerConnCostProfile = GTimeBudgetProfileEnable != 0 && GIsTsRepThreadStatEnabled;
	// Samples above this are transient outliers (thread stall / mass-join burst), excluded from the
	// steady-state stats and counted as spikes. <= 0 disables filtering.
	const double ProfOutlierMs = (double)GTimeBudgetProfileOutlierMs;
	// Raw total includes every measured connection (including stalls/outliers) and represents the actual
	// wall-clock CPU cost observed this tick. The filtered sum below represents steady-state work and
	// alone feeds the running peak / budget suggestions.
	double ProfConnRawCostSumMs = 0.0;
	double ProfConnCostSumMs = 0.0;
	double ProfConnCostMaxMs = 0.0;
	int32 ProfConnSampledPlayers = 0;
	int32 ProfConnBudgetHitCount = 0;
	int32 ProfConnSpikeCount = 0;      // outlier samples this tick (excluded from cost stats)
	double ProfConnSpikeMaxMs = 0.0;   // largest outlier this tick
	double PrevPlayerStartSeconds = 0.0;
	double PrevPlayerBudgetMs = 0.0;
	bool bHasPrevPlayerSample = false;
	auto AccumulateConnCostMs = [&](const double InStartSeconds, const double InEndSeconds, const double InBudgetMs)
	{
		const double ElapsedMs = (InEndSeconds - InStartSeconds) * 1000.0;
		ProfConnRawCostSumMs += ElapsedMs;
		// Budget hits remain diagnostic even when a sample is rejected from steady-state cost stats.
		if (InBudgetMs > 0.0 && ElapsedMs >= InBudgetMs) { ++ProfConnBudgetHitCount; }
		// Outlier rejection: a single stall/join-burst sample must not poison the cumulative peak.
		if (ProfOutlierMs > 0.0 && ElapsedMs > ProfOutlierMs)
		{
			++ProfConnSpikeCount;
			ProfConnSpikeMaxMs = FMath::Max(ProfConnSpikeMaxMs, ElapsedMs);
			return;
		}
		ProfConnCostSumMs += ElapsedMs;
		ProfConnCostMaxMs = FMath::Max(ProfConnCostMaxMs, ElapsedMs);
		++ProfConnSampledPlayers;
	};

	int32 PoolSkippedPlayers = 0;
	float SharedPoolSpentMs = 0.0f;
	float SharedPoolRemainingMs = FMath::Max(0.0f, GTimeSecondsConsumeOverall) * 1000.0f;
	for (int32 PlayerIndex = 0; PlayerIndex < ShuffledPlayerIds.Num(); ++PlayerIndex)
	{
		const PLAYER_UNIQUE_TYPE PlayerUniqueId = ShuffledPlayerIds[PlayerIndex];
		SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickArchive1);
		// Time Seconds Limitation for One Connection.
		auto TimeSecondsLoopStart = FPlatformTime::Seconds();
		// [PerConnCostProfile] Close out the previous player's timing sample using this iteration's
		// start as the previous player's end. Done at loop-top (not loop-bottom) so mid-loop
		// `continue`s in the budget macros can't bypass the measurement. Cleared here so a mode-1
		// hard-stop `break` below does not double-count the (no-work) breaking player after the loop.
		if (bPerConnCostProfile && bHasPrevPlayerSample)
		{
			AccumulateConnCostMs(PrevPlayerStartSeconds, TimeSecondsLoopStart, PrevPlayerBudgetMs);
			bHasPrevPlayerSample = false;
		}
		// Compute per-connection budget based on the active mode.
		float TimeBudget;
		if (GTimeBudgetMode == 1)
		{
			// Mode 1 (fair shared pool): reserve an equal share for every player still waiting. Because the
			// remainder uses actual elapsed time, unused work from early players automatically increases the
			// shares of later players. The assignment is always capped by the real remainder and per-player cap.
			const int32 RemainingPlayers = ShuffledPlayerIds.Num() - PlayerIndex;
			const FTsRepSharedBudgetAllocation Allocation = TsRepTimeBudget::CalculateSharedFairAllocation(
				GTimeSecondsConsumeOverall,
				TimeSecondsLoopStart - OverallLoopStart,
				RemainingPlayers,
				GTimeSecondsConsumePerConnection);
			SharedPoolSpentMs = (FMath::Max(0.0f, GTimeSecondsConsumeOverall) - Allocation.RemainingSeconds) * 1000.0f;
			SharedPoolRemainingMs = Allocation.RemainingSeconds * 1000.0f;
			if (Allocation.bPoolExhausted)
			{
				PoolSkippedPlayers = RemainingPlayers;
				break;
			}
			TimeBudget = Allocation.AssignedSeconds;
		}
		else
		{
			// Mode 0 (legacy fixed slice): clamp(Overall/N, Min, PerConnection).
			TimeBudget = TIME_OVERDUE_ALGORITHM;
		}
		// [PerConnCostProfile] Arm this player as the pending sample; it is closed out at the top of
		// the next iteration or right after the loop.
		if (bPerConnCostProfile)
		{
			PrevPlayerStartSeconds = TimeSecondsLoopStart;
			PrevPlayerBudgetMs = TimeBudget * 1000.0;
			bHasPrevPlayerSample = true;
		}
		int32 RPCIterationCounter = 0;
		const auto* PlayerData = FServerBroadcastClientsData::Get().ServerBroadcastClients.Find(PlayerUniqueId);
		if (!PlayerData || !(*PlayerData)->IsValid())
		{
			// Player not ready or removed, skip.
			continue;
		}
		FArchive5AdmittedPlayer& Admitted = Archive5AdmittedPlayers.Add_GetRef(FArchive5AdmittedPlayer {
			PlayerUniqueId,
			{TimeBudget},
			(*PlayerData)->UniqueId
		});
		ON_SCOPE_EXIT
		{
			// Include the initial per-player pass, even on an early continue.
			if (IsTriggerEnabled(ERepFun_RPCs))
			{
				Admitted.WorkBudget.Charge(TimeSecondsLoopStart, FPlatformTime::Seconds());
			}
		};
		// DeNetGUID.
		if (IsTriggerEnabled(ERepFun_UniversalTravel))
		{
			for (auto& DeNetGUID : ObjsPendingToDestroyUniversally)
			{
				if (DeNetGUID.IsValid())
				{
					PushDeNetGUIDData(0, DeNetGUID, PlayerUniqueId);
				}
			}
		}
		if (IsTriggerEnabled(ERepFun_Variables))
		{
			// Global.
			if (FTsRep::Instance().GlobalRepArchive()->IsValid() &&
				WriteToArchiveAndPush(EServerRawDataType::DataType_Global, FTsRep::Instance().GlobalRepArchive(), PlayerUniqueId, FTsRepNetGUIDPairData::Empty()))
			{
// Log the replication result.
			}

			SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickArchive2)
			// For Specify Player.
			FTsRepArchive* TsRepArchive = GetPlayerSpecifyTsRepArchive(PlayerUniqueId);
			if (TsRepArchive && TsRepArchive->IsValid() &&
				WriteToArchiveAndPush(
				EServerRawDataType::DataType_PlayerSpecify,
				TsRepArchive, PlayerUniqueId, FTsRepNetGUIDPairData::Empty()))
			{
// Log the replication result.
			}
		}
		if (IsTriggerEnabled(ERepFun_RPCs))
		{
			SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickArchive4)
			// RPC.
			auto LambdaSendRPCDataToPlayer = [this](const PLAYER_UNIQUE_TYPE InPlayerUniqueId, const FTsRepRPCData& InRPCData, const bool bNeedToAcked)
			{
				auto RawDataType = bNeedToAcked ? FServerRawDataTypeHelper_GetReliableRPCVariant(InRPCData.RawDataType) : InRPCData.RawDataType;
				const auto PendingBytes = PushRawData(
					InRPCData.Data,
					InRPCData.DataSize,
					0,
					InPlayerUniqueId,
					RawDataType,
					TSREP_DEBUG_STR(InRPCData.DebugStr)
					bNeedToAcked,
					bNeedToAcked ? MIDDLE_PRIORITY : LOW_PRIORITY);

				if (LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID(InPlayerUniqueId))
				{
					FString Ip;
					uint16 Port;
					FTsRepUtils::GetIPAndPortFromUniqueNumber(InPlayerUniqueId, Ip, Port);
					UE_LOG(LogTsRepThread, Log, TEXT("%s [ -- Step.2.1 -- ] - [PushRawData][Reliable:%s] to PlayerUniqueId[%llu](%s:%u) PendingBytes[%zu] %s."),
						*ThreadName,
						InRPCData.Reliability != ETsRPCReliability::Unreliable ? TEXT("True") : TEXT("False"),
						InPlayerUniqueId,
						*Ip, Port,
						PendingBytes,
						TSREP_DEBUG_STR_ARG(InRPCData.DebugStr));
				}
			};
			// For Client RPC. Do not create/touch an archive for the steady-state no-RPC case.
			const TSharedPtr<FTsRepRPCArchive>* PlayerArchivePtr =
				TsRPCArchiveList_PlayerSpecify.Find(PlayerUniqueId);
			if (!PlayerArchivePtr || !PlayerArchivePtr->IsValid() ||
				!(*PlayerArchivePtr)->HasPendingOutboundWork())
			{
				continue;
			}
			FTsRepRPCArchive* PlayerSpecifyTsRPCArchive = PlayerArchivePtr->Get();
			auto& NetGUIDDataList = PlayerSpecifyTsRPCArchive->GetNetGUIDDataList();
			int32 NetGUIDDataListIndex = NetGUIDDataList.Num();
			while (NetGUIDDataListIndex-- > 0)
			{
				// First handle NetGUID mapping.
				const FTsRepNetGUIDPairData PairData = NetGUIDDataList[NetGUIDDataListIndex];
				FTsRepNetGUID* ClientNetGUID = FTsRep::Instance().ClientTsRepNetGUID();
				if (ClientNetGUID->IsAcked(PairData.DSPort, PairData.NetGUID, PlayerUniqueId) ||
					ClientNetGUID->IsTryCountLimitReached(PairData.DSPort, PairData.NetGUID, PlayerUniqueId))
				{
					NetGUIDDataList.RemoveAt(NetGUIDDataListIndex, 1, EAllowShrinking::No);
					continue;
				}
				if (!PairData.OuterNetGUID.IsValid())
				{
					UE_LOG(LogTsRepThread, Warning, TEXT("%s - Dropping NetGUID mapping with invalid OuterNetGUID. Player[%llu], DSPort[%u], NetGUID[%llu], ObjName[%s]."),
						ANSI_TO_TCHAR(__FUNCTION__), PlayerUniqueId, PairData.DSPort, PairData.NetGUID.ObjectId, *PairData.ObjName);
					NetGUIDDataList.RemoveAt(NetGUIDDataListIndex, 1, EAllowShrinking::No);
					continue;
				}
				PushNetGUIDRawData(PlayerUniqueId, PairData.DSPort, PairData.OuterNetGUID, PairData.NetGUID, PairData.ObjName);
				const int32 TryCount = ClientNetGUID->IncreaseTryCount(PairData.DSPort, PairData.NetGUID, PlayerUniqueId);
				const bool bRemovedAtLimit = TryCount >= FTsRepNetGUID::GetTryCountMax();
				if (bRemovedAtLimit)
				{
					UE_LOG(LogTsRepThread, Warning, TEXT("%s - NetGUID mapping reached its send limit. Player[%llu], DSPort[%u], NetGUID[%llu], OuterNetGUID[%llu], ObjName[%s], TryCount[%d]."),
						ANSI_TO_TCHAR(__FUNCTION__), PlayerUniqueId, PairData.DSPort, PairData.NetGUID.ObjectId,
						PairData.OuterNetGUID.ObjectId, *PairData.ObjName, TryCount);
					NetGUIDDataList.RemoveAt(NetGUIDDataListIndex, 1, EAllowShrinking::No);
				}
				ObserveNetGUIDResendLimitTestSend(PlayerUniqueId, PairData, TryCount, bRemovedAtLimit);
			}
			// Process reliable RPCs.
			for (auto& Itr : PlayerSpecifyTsRPCArchive->DataListMap_Reliable)
			{
				// Then handle RPC data.
				LambdaSendRPCDataToPlayer(PlayerUniqueId, Itr, Itr.Reliability != ETsRPCReliability::Unreliable);
				if (FServerBroadcastClientsData::Get().Contains(REPLAY_CLIENT_UNIQUE_ID))
				{
					// Special Case for Player Specify RPC.
					LambdaSendRPCDataToPlayer(REPLAY_CLIENT_UNIQUE_ID, Itr, Itr.Reliability != ETsRPCReliability::Unreliable);
				}
				// Clear Data.
				Itr.Clear();
			}
			PlayerSpecifyTsRPCArchive->DataListMap_Reliable.Empty();
			// Process Regular RPCs.
			// int32 ProcessedPlayerSpecificRPCCount = 0;
			// Batched time check: only check every kTimeOverdueBatchSize RPCs to reduce overhead.
			// Pre-loop gate: skip entire DataListMap if budget already exhausted.
			TIME_OVERDUE_CONTINUE_BATCHED(ClearRPCArchiveAndReturnTrue, PlayerSpecifyTsRPCArchive, PlayerUniqueId, RPCIterationCounter, kTimeOverdueBatchSize, TimeBudget);
			// Reset counter so BREAK_BATCHED inside the loop counts from 0 independently of the
			// one-shot pre-loop check above; otherwise the first in-loop batch fires one iteration early.
			RPCIterationCounter = 0;
			for (auto& Itr : PlayerSpecifyTsRPCArchive->DataListMap)
			{
				TIME_OVERDUE_BREAK_BATCHED(ClearRPCArchiveAndReturnTrue, PlayerSpecifyTsRPCArchive, PlayerUniqueId, RPCIterationCounter, kTimeOverdueBatchSize, TimeBudget);
				// ++ProcessedPlayerSpecificRPCCount;
				// Then handle RPC data.
				LambdaSendRPCDataToPlayer(PlayerUniqueId, Itr, Itr.Reliability != ETsRPCReliability::Unreliable);
				if (FServerBroadcastClientsData::Get().Contains(REPLAY_CLIENT_UNIQUE_ID))
				{
					// Special Case for Player Specify RPC.
					LambdaSendRPCDataToPlayer(REPLAY_CLIENT_UNIQUE_ID, Itr, Itr.Reliability != ETsRPCReliability::Unreliable);
				}
				// Clear Data.
				Itr.Clear();
			}
			PlayerSpecifyTsRPCArchive->DataListMap.Empty();
		}
	}

	// [PerConnCostProfile] Close out the final player's sample (no next iteration to do it), then roll
	// the per-tick aggregates into the profile stats. Done here, before the object-multicast RPC pass,
	// so the last player's cost reflects only the per-connection variable/RPC block. STAT_SET_VALUE is
	// self-gating on GIsTsRepThreadStatEnabled, so nothing is published when profiling stats are off.
	if (bPerConnCostProfile)
	{
		if (bHasPrevPlayerSample)
		{
			AccumulateConnCostMs(PrevPlayerStartSeconds, FPlatformTime::Seconds(), PrevPlayerBudgetMs);
			bHasPrevPlayerSample = false;
		}
		const float ProfMaxMs = (float)ProfConnCostMaxMs;
		const float ProfAvgMs = ProfConnSampledPlayers > 0 ? (float)(ProfConnCostSumMs / ProfConnSampledPlayers) : 0.0f;
		// Running high-water-marks across all ticks (never decrease while profiling is on) so the
		// "boundary" is visible on the dashboard even though the per-tick values flash by and the WS
		// snapshot samples slower than the tick rate. Two distinct peaks:
		//  - PerConnRepCostPeakMs : worst SINGLE connection in any tick  -> sizes the per-connection cap.
		//  - PerTickTotalCostPeakMs: worst TOTAL (sum over all conns) in any tick -> sizes the overall pool.
		PerConnRepCostPeakMs = FMath::Max(PerConnRepCostPeakMs, ProfConnCostMaxMs);
		PerTickTotalCostPeakMs = FMath::Max(PerTickTotalCostPeakMs, ProfConnCostSumMs);
		PerConnRepCostAvgPeakMs = FMath::Max(PerConnRepCostAvgPeakMs, (double)ProfAvgMs);
		// Track rejected outliers separately so a stall/join-burst is visible but doesn't poison the peaks.
		PerConnRepSpikeCountTotal += ProfConnSpikeCount;
		PerConnRepSpikePeakMs = FMath::Max(PerConnRepSpikePeakMs, ProfConnSpikeMaxMs);
		STAT_SET_VALUE(PerConnRepCostMaxMs, ProfMaxMs);
		STAT_SET_VALUE(PerConnRepCostAvgMs, ProfAvgMs);
		STAT_SET_VALUE(PerConnRepCostAvgPeakMs, (float)PerConnRepCostAvgPeakMs);
		STAT_SET_VALUE(PerConnRepCostPeakMs, (float)PerConnRepCostPeakMs);
		STAT_SET_VALUE(PerTickTotalCostMs, (float)ProfConnRawCostSumMs);
		STAT_SET_VALUE(PerTickSteadyCostMs, (float)ProfConnCostSumMs);
		STAT_SET_VALUE(PerTickTotalCostPeakMs, (float)PerTickTotalCostPeakMs);
		STAT_SET_VALUE(PerConnRepSpikeCount, (int32)PerConnRepSpikeCountTotal);
		STAT_SET_VALUE(PerConnRepSpikePeakMs, (float)PerConnRepSpikePeakMs);
		STAT_SET_VALUE(PerConnRepBudgetHitCount, ProfConnBudgetHitCount);
		STAT_SET_VALUE(PerConnRepSampledPlayers, ProfConnSampledPlayers);

		// ---- Suggested budget: turn the measured peaks into a concrete recommended config. ----------
		// perConn cap must cover the worst single-connection cost (+headroom) -- a lone connection CAN
		// hit its peak, so its cap is sized from PerConnRepCostPeakMs.
		// overall pool must cover the worst TOTAL tick (+headroom), NOT peak*N: per-connection peaks
		// rarely coincide, so peak*N overestimates. Sized from PerTickTotalCostPeakMs and bounded by a
		// safe fraction of the tick period so the thread keeps headroom to sleep between ticks.
		const float NetTickRate = static_cast<float>(DriverTickRate.Load());
		const double RepTickPeriodMs = NetTickRate > 0.0f ? 1000.0 / NetTickRate : 33.3; // ~30Hz fallback
		constexpr double kHeadroom = 1.5;      // 50% slack above the observed peak (headroom for load growth)
		constexpr double kOverallSafeFrac = 0.7; // keep 30% of the tick period free for the rest of the tick
		constexpr double kMinSuggestMs = 1.0;  // never recommend a sub-1ms budget
		const double IdealOverallMs = PerTickTotalCostPeakMs * kHeadroom;
		const double OverallCeilingMs = RepTickPeriodMs * kOverallSafeFrac;
		// Size the pool first, then cap a single player to that pool. This preserves perConn <= overall even
		// when a single observed connection exceeds the 70% tick-period safety ceiling.
		const double SuggestedOverallMs = FMath::Min(FMath::Max(IdealOverallMs, kMinSuggestMs), OverallCeilingMs);
		const double SuggestedPerConnMs = FMath::Min(
			FMath::Max(PerConnRepCostPeakMs * kHeadroom, kMinSuggestMs),
			SuggestedOverallMs);
		const double SaturationPercent = OverallCeilingMs > 0.0 ? (IdealOverallMs / OverallCeilingMs * 100.0) : 0.0;
		// Suggested minimum (crowded-regime floor). min only bites when overall/N < min, so it governs the
		// per-connection budget at high N. Cover a typical connection (avgPeak+headroom), but cap so min*N
		// stays within the safe tick budget at the current player count -- a min above that turns the whole
		// budget into a no-op (observed live: min=100ms >> 33ms tick). Never exceed the per-conn suggestion.
		const int32 NSuggestClients = FMath::Max(1, NumBroadcastClients);
		constexpr double kAbsoluteMinSuggestMs = 0.1; // avoid timer-noise-scale recommendations
		const double MinCeilingMs = FMath::Min(SuggestedPerConnMs, OverallCeilingMs / NSuggestClients);
		const double SuggestedMinMs = GTimeBudgetMode == 1
			? kAbsoluteMinSuggestMs
			: FMath::Min(
				FMath::Max(PerConnRepCostAvgPeakMs * kHeadroom, kAbsoluteMinSuggestMs),
				MinCeilingMs);
		if (GTimeBudgetMode == 1)
		{
			const float FinalElapsedSeconds = static_cast<float>(FPlatformTime::Seconds() - OverallLoopStart);
			SharedPoolSpentMs = FMath::Min(FMath::Max(0.0f, GTimeSecondsConsumeOverall), FMath::Max(0.0f, FinalElapsedSeconds)) * 1000.0f;
			SharedPoolRemainingMs = FMath::Max(0.0f, GTimeSecondsConsumeOverall - FinalElapsedSeconds) * 1000.0f;
		}
		STAT_SET_VALUE(TimeBudgetMode, GTimeBudgetMode);
		STAT_SET_VALUE(BudgetPoolSkippedPlayers, PoolSkippedPlayers);
		STAT_SET_VALUE(SharedPoolSpentMs, SharedPoolSpentMs);
		STAT_SET_VALUE(SharedPoolRemainingMs, SharedPoolRemainingMs);
		STAT_SET_VALUE(RepTickPeriodMs, (float)RepTickPeriodMs);
		STAT_SET_VALUE(MinBudgetConfiguredMs, GTimeSecondsMinimumTimeBudget * 1000.0f);
		STAT_SET_VALUE(PerConnBudgetConfiguredMs, GTimeSecondsConsumePerConnection * 1000.0f);
		STAT_SET_VALUE(OverallBudgetConfiguredMs, GTimeSecondsConsumeOverall * 1000.0f);
		STAT_SET_VALUE(SuggestedMinBudgetMs, (float)SuggestedMinMs);
		STAT_SET_VALUE(SuggestedPerConnBudgetMs, (float)SuggestedPerConnMs);
		STAT_SET_VALUE(SuggestedOverallBudgetMs, (float)SuggestedOverallMs);
		STAT_SET_VALUE(RepBudgetSaturationPercent, (float)SaturationPercent);
		if (IsTriggerEnabled(ERepFun_Variables))
		{
			STAT_SET_VALUE(VariablesPerConnRepCostPeakMs, (float)PerConnRepCostPeakMs);
			STAT_SET_VALUE(VariablesPerTickSteadyCostMs, (float)ProfConnCostSumMs);
			STAT_SET_VALUE(VariablesPerTickTotalCostPeakMs, (float)PerTickTotalCostPeakMs);
			STAT_SET_VALUE(VariablesSuggestedPerConnBudgetMs, (float)SuggestedPerConnMs);
			STAT_SET_VALUE(VariablesSuggestedOverallBudgetMs, (float)SuggestedOverallMs);
			STAT_SET_VALUE(VariablesRepBudgetSaturationPercent, (float)SaturationPercent);
			STAT_SET_VALUE(VariablesBudgetPoolSkippedPlayers, PoolSkippedPlayers);
			STAT_SET_VALUE(VariablesSharedPoolSpentMs, SharedPoolSpentMs);
			STAT_SET_VALUE(VariablesSharedPoolRemainingMs, SharedPoolRemainingMs);
		}
		else if (IsTriggerEnabled(ERepFun_RPCs))
		{
			STAT_SET_VALUE(RPCPerConnRepCostPeakMs, (float)PerConnRepCostPeakMs);
			STAT_SET_VALUE(RPCPerTickSteadyCostMs, (float)ProfConnCostSumMs);
			STAT_SET_VALUE(RPCPerTickTotalCostPeakMs, (float)PerTickTotalCostPeakMs);
			STAT_SET_VALUE(RPCSuggestedPerConnBudgetMs, (float)SuggestedPerConnMs);
			STAT_SET_VALUE(RPCSuggestedOverallBudgetMs, (float)SuggestedOverallMs);
			STAT_SET_VALUE(RPCRepBudgetSaturationPercent, (float)SaturationPercent);
			STAT_SET_VALUE(RPCBudgetPoolSkippedPlayers, PoolSkippedPlayers);
			STAT_SET_VALUE(RPCSharedPoolSpentMs, SharedPoolSpentMs);
			STAT_SET_VALUE(RPCSharedPoolRemainingMs, SharedPoolRemainingMs);
		}

		// Also write a throttled (~1 Hz) summary to the server log so the mechanism can be verified
		// without the WS dashboard, and independently of GIsTsRepThreadStatEnabled (STAT_SET_VALUE above
		// silently no-ops when stats are off; this log does not). Reports the per-tick avg/max, the
		// cumulative peak "boundary", how many connections were throttled this tick, and the active
		// budget config so cost can be read directly against the cap.
		const double NowSeconds = FPlatformTime::Seconds();
		if (NowSeconds - LastPerConnProfileLogSeconds >= 1.0)
		{
			LastPerConnProfileLogSeconds = NowSeconds;
			UE_LOG(LogTsRepThread, Log,
				TEXT("%s [PerConnCostProfile] players=%d  cost(ms): avg=%.3f max=%.3f connPeak=%.3f rawTickTotal=%.3f steadyTickTotal=%.3f steadyTickTotalPeak=%.3f  budgetHit=%d  ")
				TEXT("spikes=%lld(peak=%.1fms,thisTick=%d)  ")
				TEXT("budget mode=%d cur(perConn=%.1f overall=%.1f min=%.1f)ms tickPeriod=%.1fms pool(spent=%.2f remaining=%.2f skipped=%d)  ")
				TEXT("SUGGEST(min=%.2f perConn=%.1f overall=%.1f)ms saturation=%.0f%%%s"),
				*ThreadName,
				ProfConnSampledPlayers, ProfAvgMs, ProfMaxMs, (float)PerConnRepCostPeakMs,
				(float)ProfConnRawCostSumMs, (float)ProfConnCostSumMs, (float)PerTickTotalCostPeakMs, ProfConnBudgetHitCount,
				PerConnRepSpikeCountTotal, (float)PerConnRepSpikePeakMs, ProfConnSpikeCount,
				GTimeBudgetMode,
				GTimeSecondsConsumePerConnection * 1000.0f,
				GTimeSecondsConsumeOverall * 1000.0f,
				GTimeSecondsMinimumTimeBudget * 1000.0f,
				(float)RepTickPeriodMs,
				SharedPoolSpentMs, SharedPoolRemainingMs, PoolSkippedPlayers,
				(float)SuggestedMinMs, (float)SuggestedPerConnMs, (float)SuggestedOverallMs, (float)SaturationPercent,
				SaturationPercent > 100.0 ? TEXT(" [OVER-SATURATED: reduce per-object cost (LOD) or shard]") : TEXT(""));
		}
	}
	else
	{
		// Profiling off: reset the high-water-marks and spike counters so re-enabling starts fresh.
		PerConnRepCostPeakMs = 0.0;
		PerTickTotalCostPeakMs = 0.0;
		PerConnRepCostAvgPeakMs = 0.0;
		PerConnRepSpikeCountTotal = 0;
		PerConnRepSpikePeakMs = 0.0;
	}

	if (IsTriggerEnabled(ERepFun_RPCs))
	{
		SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickArchive5)
		// Keep the global wall-clock deadline in shared mode. Fixed slices
		// remain independent per connection.
		const double OverallDeadline = GTimeBudgetMode == 1
			? OverallLoopStart + FMath::Max(0.0f, GTimeSecondsConsumeOverall)
			: TNumericLimits<double>::Max();
		const int32 Archive5ProfileMode = GArchive5ProfileMode;
#if STATS
		const bool bCollectArchive5Diagnostics =
			Archive5ProfileMode > 0 && FThreadStats::IsCollectingData();
#else
		constexpr bool bCollectArchive5Diagnostics = false;
#endif
		const bool bCollectArchive5Ids =
			bCollectArchive5Diagnostics && Archive5ProfileMode >= 2;
		uint64 ProfArchivesVisited = 0;
		uint64 ProfArchivesActive = 0;
		uint64 ProfActiveIndexVisited = 0;
		uint64 ProfActiveIndexStale = 0;
		uint64 ProfPlayerPairsTested = 0;
		uint64 ProfPlayerPairsRelevant = 0;
		uint64 ProfNetGUIDRecordsVisited = 0;
		uint64 ProfNetGUIDRecordsPushed = 0;
		uint64 ProfReliableRecordsVisited = 0;
		uint64 ProfReliableRecordsPushed = 0;
		uint64 ProfRegularRecordsVisited = 0;
		uint64 ProfRegularRecordsPushed = 0;
		uint64 ProfRegularRecordsOffered = 0;
		uint64 ProfOwnerRecordSkips = 0;
		uint64 ProfLODRecordSkips = 0;
		uint64 ProfBudgetPairSkips = 0;
		uint64 ProfBudgetRecordSkips = 0;
		TArray<OBJECT_UNIQUE_TYPE> ProfActiveObjectIds;
		if (bCollectArchive5Ids)
		{
			ProfActiveObjectIds.Reserve(FMath::Min(
				ActiveObjSpecifyRPCArchiveIds.Num(), FMath::Max(0, GArchive5ProfileMaxDetailedIds)));
		}
		if (bCollectArchive5Diagnostics)
		{
			// Preserve the old counter's meaning for controlled A/B captures: it is the number
			// of registry entries the former full scan would have visited this tick.
			ProfArchivesVisited = static_cast<uint64>(TsRPCArchiveList_ObjSpecify.Num());
		}

		struct FArchive5ActiveArchive
		{
			int32 RegistryIndex;
			OBJECT_UNIQUE_TYPE ObjectId;
		};
		TArray<FArchive5ActiveArchive, TInlineAllocator<64>> OrderedActiveArchives;
		OrderedActiveArchives.Reserve(ActiveObjSpecifyRPCArchiveIds.Num());
		for (auto ActiveItr = ActiveObjSpecifyRPCArchiveIds.CreateIterator(); ActiveItr; ++ActiveItr)
		{
			if (bCollectArchive5Diagnostics)
			{
				++ProfActiveIndexVisited;
			}
			const auto RegistryItr =
				TsRPCArchiveList_ObjSpecify.CreateConstKeyIterator(*ActiveItr);
			if (!RegistryItr)
			{
				if (bCollectArchive5Diagnostics)
				{
					++ProfActiveIndexStale;
				}
				ActiveItr.RemoveCurrent();
				continue;
			}
			OrderedActiveArchives.Add({ RegistryItr.GetId().AsInteger(), *ActiveItr });
		}
		// TMap's ranged iteration follows its sparse-array index. Sorting the compact active
		// subset by that same index preserves the previous cross-object budget fairness/order.
		OrderedActiveArchives.Sort([](const FArchive5ActiveArchive& A, const FArchive5ActiveArchive& B)
		{
			return A.RegistryIndex < B.RegistryIndex;
		});

		// For Object Specify RPC ika. NetMulticast RPC.
		for (const FArchive5ActiveArchive& ActiveArchive : OrderedActiveArchives)
		{
			const FSetElementId RegistryId =
				FSetElementId::FromInteger(ActiveArchive.RegistryIndex);
			if (!TsRPCArchiveList_ObjSpecify.IsValidId(RegistryId) ||
				TsRPCArchiveList_ObjSpecify.Get(RegistryId).Key != ActiveArchive.ObjectId)
			{
				if (bCollectArchive5Diagnostics)
				{
					++ProfActiveIndexStale;
				}
				ActiveObjSpecifyRPCArchiveIds.Remove(ActiveArchive.ObjectId);
				continue;
			}
			const auto& ObjItr = TsRPCArchiveList_ObjSpecify.Get(RegistryId);
			const TSharedPtr<FTsRepRPCArchive>& TsRPCArchive = ObjItr.Value;
			if (!TsRPCArchive.IsValid())
			{
				if (bCollectArchive5Diagnostics)
				{
					++ProfActiveIndexStale;
				}
				ActiveObjSpecifyRPCArchiveIds.Remove(ObjItr.Key);
				continue;
			}
			// Snapshot the three producer-owned arrays once. No pending-data drain runs re-entrantly
			// during this tick, and ClearData is called only after the recipient loop, so these
			// references and work-kind predicates remain stable for the whole archive visit.
			const TArray<FTsRepRPCData>& ReliableRPCDataList =
				TsRPCArchive->DataListMap_Reliable;
			const TArray<FTsRepRPCData>& RegularRPCDataList = TsRPCArchive->DataListMap;
			const TArray<FTsRepNetGUIDPairData>& NetGUIDDataList =
				TsRPCArchive->GetNetGUIDDataList();
			const bool bHasReliableRecords = !ReliableRPCDataList.IsEmpty();
			const bool bHasRegularRecords = !RegularRPCDataList.IsEmpty();
			const bool bHasNetGUIDRecords = !NetGUIDDataList.IsEmpty();
			const bool bHasPayloadRecords = bHasReliableRecords || bHasRegularRecords;
			// Test pending work before touching the object GUID map. NetGUID-only archives count.
			if (!bHasPayloadRecords && !bHasNetGUIDRecords)
			{
				if (bCollectArchive5Diagnostics)
				{
					++ProfActiveIndexStale;
				}
				ActiveObjSpecifyRPCArchiveIds.Remove(ObjItr.Key);
				continue;
			}
			if (bCollectArchive5Diagnostics)
			{
				++ProfArchivesActive;
			}
			if (bCollectArchive5Ids &&
				ProfActiveObjectIds.Num() < FMath::Max(0, GArchive5ProfileMaxDetailedIds))
			{
				ProfActiveObjectIds.Add(ObjItr.Key);
			}
			uint64 NetGUIDObjectId = 0;
			bool bOutNewlyAdded = false;
			if (FTsRep::Cache().ObjNetGUIDList.Find(ObjItr.Key, NetGUIDObjectId) && NetGUIDObjectId > 0)
			{
				if (bCollectArchive5Diagnostics)
				{
					ProfBudgetPairSkips += static_cast<uint64>(FMath::Max(0, PoolSkippedPlayers));
				}
				// Copy only stable scalar fields. SaveRelevancy may rehash the source map later.
				uint64 OwnerPlayerUniqueId = 0;
				bool bAlwaysRelevant = false;
				double NetCullDistanceSquared = 0.0;
				if (const FTsRepNetGUIDPairData* ObjPair = FObjGUIDCacheData::Get().Find(ObjItr.Key))
				{
					OwnerPlayerUniqueId = ObjPair->OwnerPlayerUniqueId;
					bAlwaysRelevant = ObjPair->bAlwaysRelevant;
					NetCullDistanceSquared = ObjPair->NetCullDistanceSquared;
				}
				// Reused for every newly-relevant recipient of this archive. RequestResendObjectsProperties
				// takes its array by value, so Reset() after the call cannot alias queued work.
				TArray<uint32> PendingResendObjectIds;
				FTsRepNetGUID* ClientNetGUID = bHasNetGUIDRecords
					? FTsRep::Instance().ClientTsRepNetGUID()
					: nullptr;
				for (FArchive5AdmittedPlayer& PlayerContext : Archive5AdmittedPlayers)
				{
					const PLAYER_UNIQUE_TYPE PlayerUniqueId = PlayerContext.PlayerUniqueId;
					const double TimeSecondsLoopStart = FPlatformTime::Seconds();
					const double TimeBudget = PlayerContext.WorkBudget.SliceSeconds(TimeSecondsLoopStart, OverallDeadline);
					ON_SCOPE_EXIT
					{
						PlayerContext.WorkBudget.Charge(TimeSecondsLoopStart, FPlatformTime::Seconds());
					};
					int32 ObjRPCIterationCounter = 0;
					if (bCollectArchive5Diagnostics)
					{
						++ProfPlayerPairsTested;
					}
					// Skip players whose connection is gone. Without this, a multicast NetGUID resend
					// still queued for a just-disconnected player reaches IncreaseTryCount below, whose
					// FindOrAdd resurrects the PlayerTryCounts entry that disconnect-time Clear() already
					// removed — leaving a permanent residual in ClientTsRepNetGUID (the "not removed"
					// debug-check error). Mirrors the per-player guard in ServerTickTsRepArchive.
					{
						CONDITIONAL_SCOPE_CYCLE_COUNTER(
							STAT_TsRepThread_Archive5RecipientEligibility,
							bCollectArchive5Diagnostics);
						if (!FTsRepUtils::IsRelevancyFor(PlayerUniqueId, ObjItr.Key, bOutNewlyAdded))
						{
							continue;
						}
					}
					if (bCollectArchive5Diagnostics)
					{
						++ProfPlayerPairsRelevant;
						ProfRegularRecordsOffered +=
							static_cast<uint64>(RegularRPCDataList.Num());
					}
					if (bOutNewlyAdded)
					{
						PendingResendObjectIds.Reset();
						SaveNewlyAddedObjRelevancy(
							PlayerUniqueId, ObjItr.Key, false, PendingResendObjectIds);
						if (!PendingResendObjectIds.IsEmpty())
						{
							const ETsRepFunType RepFunToPlayer =
								GetTriggerTypeByUniqueId(PlayerContext.WorkerUniqueId);
							FTsRep::Thread()[RepFunToPlayer]->RequestResendObjectsProperties(
								PlayerUniqueId, PendingResendObjectIds, 0, 0, 0);
						}
					}
					// PushRPCData routes every Unreliable record to RegularRPCDataList. Reliable-only
					// archives therefore have no LOD decision to make for this recipient.
					const float RepLODLevelFactor = bHasRegularRecords
						? FTsRepUtils::CalculateReplicationLODFactor(PlayerUniqueId, ObjItr.Key, true)
						: 1.0f;
					const bool bIsOwner =
						PlayerUniqueId > 0 && OwnerPlayerUniqueId == PlayerUniqueId;
					const double DistanceToPlayer =
						bHasPayloadRecords && !bIsOwner && !bAlwaysRelevant
						? FObjGUIDCacheData::Get().GetDistance(ObjItr.Key, PlayerUniqueId)
						: 0.0;
					// NetGUID mappings are rare in steady state (zero records in the validation
					// capture), so do not enter an empty per-recipient scope/list traversal.
					if (bHasNetGUIDRecords)
					{
						CONDITIONAL_SCOPE_CYCLE_COUNTER(
							STAT_TsRepThread_Archive5NetGUIDPush,
							bCollectArchive5Diagnostics);
						SIZE_T NetGUIDDataListCount = NetGUIDDataList.Num();
						while (NetGUIDDataListCount-- > 0)
						{
							if (bCollectArchive5Diagnostics)
							{
								++ProfNetGUIDRecordsVisited;
							}
							// First handle NetGUID mapping.
							const auto& PairData = NetGUIDDataList[NetGUIDDataListCount];
							if (ClientNetGUID->IsAcked(PairData.DSPort, PairData.NetGUID, PlayerUniqueId) ||
								ClientNetGUID->IsTryCountLimitReached(PairData.DSPort, PairData.NetGUID, PlayerUniqueId) ||
								!PairData.OuterNetGUID.IsValid())
							{
								continue;
							}
							PushNetGUIDRawData(PlayerUniqueId, PairData.DSPort, PairData.OuterNetGUID, PairData.NetGUID, PairData.ObjName);
							if (bCollectArchive5Diagnostics)
							{
								++ProfNetGUIDRecordsPushed;
							}
							const int32 TryCount = ClientNetGUID->IncreaseTryCount(PairData.DSPort, PairData.NetGUID, PlayerUniqueId);
							if (TryCount >= FTsRepNetGUID::GetTryCountMax())
							{
								UE_LOG(LogTsRepThread, Warning, TEXT("%s - NetGUID mapping reached its send limit. Player[%llu], DSPort[%u], NetGUID[%llu], OuterNetGUID[%llu], ObjName[%s], TryCount[%d]."),
									ANSI_TO_TCHAR(__FUNCTION__), PlayerUniqueId, PairData.DSPort, PairData.NetGUID.ObjectId,
									PairData.OuterNetGUID.ObjectId, *PairData.ObjName, TryCount);
							}
						}
					}
					if (!bHasPayloadRecords)
					{
						continue;
					}
					CONDITIONAL_SCOPE_CYCLE_COUNTER(
						STAT_TsRepThread_Archive5PayloadPush,
						bCollectArchive5Diagnostics);
					// Process reliable RPCs
					for (const FTsRepRPCData& TsRepRPCDataPair : ReliableRPCDataList)
					{
						if (bCollectArchive5Diagnostics)
						{
							++ProfReliableRecordsVisited;
						}
						// Check if SkipOwner.
						if (TsRepRPCDataPair.bSkipOwner && bIsOwner)
						{
							if (bCollectArchive5Diagnostics)
							{
								++ProfOwnerRecordSkips;
							}
							continue;
						}
						// Check Time Seconds Limitation for One Connection.
						if (TsRepRPCDataPair.Reliability == ETsRPCReliability::Unreliable && // Only check for Unreliable RPCs.
							TsRPCArchive->CheckTimeOverdue(PlayerUniqueId, TsRepRPCDataPair.MsgId, RepLODLevelFactor))
						{
							STAT_ADDITION(NumBytesOptimized, TsRepRPCDataPair.DataSize)
							if (bCollectArchive5Diagnostics)
							{
								++ProfLODRecordSkips;
							}
							continue;
						}

						// Then handle RPC data.
						// ReliableToOwner: ack only for the owner; non-owners receive it unreliably.
						bool bNeedToAck = PlayerUniqueId > 0 &&
							(TsRepRPCDataPair.Reliability == ETsRPCReliability::ReliableToAll ||
							(TsRepRPCDataPair.Reliability == ETsRPCReliability::ReliableToOwner && bIsOwner));
						auto RawDataType = bNeedToAck ? FServerRawDataTypeHelper_GetReliableRPCVariant(TsRepRPCDataPair.RawDataType) : TsRepRPCDataPair.RawDataType;
						auto DataSizePush = PushRawData(
							TsRepRPCDataPair.Data,
							TsRepRPCDataPair.DataSize,
							ObjItr.Key,
							PlayerUniqueId,
							RawDataType,
							TSREP_DEBUG_STR(TsRepRPCDataPair.DebugStr)
							false,
							bIsOwner ? (bNeedToAck ? HIGH_PRIORITY : MIDDLE_PRIORITY) : LOW_PRIORITY);

						if (DataSizePush > 0)
						{
							if (bCollectArchive5Diagnostics)
							{
								++ProfReliableRecordsPushed;
							}
							TsRPCArchive->SavePushTimestamp(PlayerUniqueId, TsRepRPCDataPair.MsgId);
						}

						// Plain condition, deliberately NOT EnsureAlways: a distance violation is a
						// relevancy-accounting anomaly the block below both logs in full and repairs
						// (IrregularDistance accumulate -> forced relevancy resend). It is data-driven and
						// fires in bursts - 109 hits in one observed session - and each ensure wrote a crash
						// dump plus an FPlatformStackWalk::StackWalkAndDump on the replication thread
						// (up to 4.5s in that session), stalling replication for every player. The
						// callstack was never the useful part: this is the only site that reaches here,
						// and the log already names obj, player, both locations, and the distance delta.
						if (!(bIsOwner ||
							bAlwaysRelevant ||
							DistanceToPlayer < GMaxObjDistanceThreshold))
						{
							bool bRelevancy = FTsRepUtils::IsRelevancyFor(PlayerUniqueId, ObjItr.Key, bOutNewlyAdded);
							FString Ip;
							uint16 Port;
							FTsRepUtils::GetIPAndPortFromUniqueNumber(PlayerUniqueId, Ip, Port);

							// Resolve Obj & Player locations so the violation log is self-explanatory.
							// Mirror GetDistance(): fall back to the parent obj location when the obj
							// itself has no cached location (e.g. sub-object that rides its outer).
							FVector_NetQuantize ObjLoc(FVector::ZeroVector);
							bool bObjLocFound = FTsRep::Cache().ObjLocationList.Find(ObjItr.Key, ObjLoc);
							if (!bObjLocFound)
							{
								if (auto ParentObjUniqueId = FObjGUIDCacheData::Get().GetParentObjUniqueId(ObjItr.Key))
								{
									bObjLocFound = FTsRep::Cache().ObjLocationList.Find(ParentObjUniqueId, ObjLoc);
								}
							}
							FVector_NetQuantize PlayerLoc(FVector::ZeroVector);
							bool bPlayerLocFound = FTsRep::Cache().PlayerLocationList.Find(PlayerUniqueId, PlayerLoc);

							const double VisibleDistanceSqrd = NetCullDistanceSquared;

							UE_LOG(LogTsRepThread, Error,
								TEXT("%s [Step.2.1] PushRawData distance violation (Reliable RPC):\n")
								TEXT("  Obj    : %s(%u) NetCullDistance=%.2f AlwaysRelevant=%s Loc=(%.2f, %.2f, %.2f)%s\n")
								TEXT("  Player : UniqueId=%llu %s:%u Loc=(%.2f, %.2f, %.2f)%s\n")
								TEXT("  RPC    : Reliable=%s Relevancy=%s DataSizePush=%zu DebugStr=%s\n")
								TEXT("  Result : Distance=%f  Threshold=%f  Delta=%f"),
								*ThreadName,
								*FObjGUIDCacheData::Get().GetObjName(ObjItr.Key), ObjItr.Key,
								FMath::InvSqrt(VisibleDistanceSqrd),
								bAlwaysRelevant ? TEXT("Y") : TEXT("N"),
								ObjLoc.X, ObjLoc.Y, ObjLoc.Z,
								bObjLocFound ? TEXT("") : TEXT(" [loc unknown - used parent/fallback]"),
								PlayerUniqueId, *Ip, Port,
								PlayerLoc.X, PlayerLoc.Y, PlayerLoc.Z,
								bPlayerLocFound ? TEXT("") : TEXT(" [loc unknown]"),
								TsRepRPCDataPair.Reliability != ETsRPCReliability::Unreliable ? TEXT("Y") : TEXT("N"),
								bRelevancy ? TEXT("Y") : TEXT("N"),
								DataSizePush,
								TSREP_DEBUG_STR_ARG(TsRepRPCDataPair.DebugStr),
								DistanceToPlayer,
								(double)GMaxObjDistanceThreshold,
								DistanceToPlayer - (double)GMaxObjDistanceThreshold);

							// Accumulate irregularity count (rep thread is the sole writer — safe without outer lock).
							auto& InnerMap = FTsRep::Cache().IrregularDistanceCountMap.FindOrAdd(ObjItr.Key);
							int32& IrregCount = InnerMap.FindOrAdd(PlayerUniqueId);
							++IrregCount;
							UE_LOG(LogTsRepThread, Warning,
								TEXT("%s [IrregularDistance] ObjId:%u PlayerUniqueId:%llu count:%d/%d - distance far violation accumulated."),
								*ThreadName, ObjItr.Key, PlayerUniqueId, IrregCount, GIrregularDistanceResendThreshold);
							if (IrregCount >= GIrregularDistanceResendThreshold)
							{
								FTsRep::Cache().IrregularDistancePendingResendQueue.Enqueue(
									TPair<OBJECT_UNIQUE_TYPE, PLAYER_UNIQUE_TYPE>(ObjItr.Key, PlayerUniqueId));
								InnerMap.Remove(PlayerUniqueId);
								if (InnerMap.Num() == 0)
								{
									FTsRep::Cache().IrregularDistanceCountMap.Remove(ObjItr.Key);
								}
								UE_LOG(LogTsRepThread, Warning,
									TEXT("%s [IrregularDistance] ObjId:%u PlayerUniqueId:%llu reached threshold(%d) - enqueued for relevancy resend."),
									*ThreadName, ObjItr.Key, PlayerUniqueId, GIrregularDistanceResendThreshold);
							}
						}

						if (LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID(PlayerUniqueId))
						{
							FString Ip;
							uint16 Port;
							FTsRepUtils::GetIPAndPortFromUniqueNumber(PlayerUniqueId, Ip, Port);
							UE_LOG(LogTsRepThread, Log, TEXT("%s [ -- Step.2.1 -- ] - [PushRawData][Reliable:%s, DataSizePush:%zu] to PlayerUniqueId[%llu](%s:%u) %s."),
								*ThreadName,
								TsRepRPCDataPair.Reliability != ETsRPCReliability::Unreliable ? TEXT("True") : TEXT("False"),
								DataSizePush,
								PlayerUniqueId,
								*Ip, Port,
								TSREP_DEBUG_STR_ARG(TsRepRPCDataPair.DebugStr));
						}
					}
					if (!bHasRegularRecords)
					{
						continue;
					}
					// Process Regular RPCs.
					// int32 Count = 0;
					// Batched time check: only check every kTimeOverdueBatchSize RPCs to reduce overhead.
					// Use _SHARED variants — TsRPCArchive is shared across all players; clearing it here
					// would silently drop RPCs for every player still pending in this inner loop.
					// Cleanup is handled by TsRPCArchive->ClearData() after the player loop exits.
					TIME_OVERDUE_CONTINUE_BATCHED_SHARED(ObjRPCIterationCounter, kTimeOverdueBatchSize, TimeBudget);
					for (const FTsRepRPCData& TsRepRPCDataPair : RegularRPCDataList)
					{
						TIME_OVERDUE_BREAK_BATCHED_SHARED(ObjRPCIterationCounter, kTimeOverdueBatchSize, TimeBudget);
						if (bCollectArchive5Diagnostics)
						{
							++ProfRegularRecordsVisited;
						}
						// ++Count;
						// Check if SkipOwner.
						if (TsRepRPCDataPair.bSkipOwner && bIsOwner)
						{
							if (bCollectArchive5Diagnostics)
							{
								++ProfOwnerRecordSkips;
							}
							continue;
						}
						// Check Time Seconds Limitation for One Connection.
						if (TsRepRPCDataPair.Reliability == ETsRPCReliability::Unreliable && // Only check for Unreliable RPCs.
							TsRPCArchive->CheckTimeOverdue(PlayerUniqueId, TsRepRPCDataPair.MsgId, RepLODLevelFactor))
						{
							STAT_ADDITION(NumBytesOptimized, TsRepRPCDataPair.DataSize);
							if (bCollectArchive5Diagnostics)
							{
								++ProfLODRecordSkips;
							}
							continue;
						}

						// Then handle RPC data.
						// ReliableToOwner: ack only for the owner; non-owners receive it unreliably.
						bool bNeedToAck = PlayerUniqueId > 0 &&
							(TsRepRPCDataPair.Reliability == ETsRPCReliability::ReliableToAll ||
							(TsRepRPCDataPair.Reliability == ETsRPCReliability::ReliableToOwner && bIsOwner));
						auto RawDataType = bNeedToAck ? FServerRawDataTypeHelper_GetReliableRPCVariant(TsRepRPCDataPair.RawDataType) : TsRepRPCDataPair.RawDataType;
						auto DataSizePush = PushRawData(
							TsRepRPCDataPair.Data,
							TsRepRPCDataPair.DataSize,
							ObjItr.Key,
							PlayerUniqueId,
							RawDataType,
							TSREP_DEBUG_STR(TsRepRPCDataPair.DebugStr)
							false,
							bIsOwner ? (bNeedToAck ? HIGH_PRIORITY : MIDDLE_PRIORITY) : LOW_PRIORITY);

						if (DataSizePush > 0)
						{
							if (bCollectArchive5Diagnostics)
							{
								++ProfRegularRecordsPushed;
							}
							TsRPCArchive->SavePushTimestamp(PlayerUniqueId, TsRepRPCDataPair.MsgId);
						}

						// Plain condition, not EnsureAlways - see the Reliable-RPC site above for why
						// (bursty data-driven anomaly, self-repairing, stack walk stalls replication).
						if (!(bIsOwner ||
							bAlwaysRelevant ||
							DistanceToPlayer < GMaxObjDistanceThreshold))
						{
							bool bRelevancy = FTsRepUtils::IsRelevancyFor(PlayerUniqueId, ObjItr.Key, bOutNewlyAdded);
							FString Ip;
							uint16 Port;
							FTsRepUtils::GetIPAndPortFromUniqueNumber(PlayerUniqueId, Ip, Port);

							// Resolve Obj & Player locations so the violation log is self-explanatory.
							// Mirror GetDistance(): fall back to the parent obj location when the obj
							// itself has no cached location (e.g. sub-object that rides its outer).
							FVector_NetQuantize ObjLoc(FVector::ZeroVector);
							bool bObjLocFound = FTsRep::Cache().ObjLocationList.Find(ObjItr.Key, ObjLoc);
							if (!bObjLocFound)
							{
								if (auto ParentObjUniqueId = FObjGUIDCacheData::Get().GetParentObjUniqueId(ObjItr.Key))
								{
									bObjLocFound = FTsRep::Cache().ObjLocationList.Find(ParentObjUniqueId, ObjLoc);
								}
							}
							FVector_NetQuantize PlayerLoc(FVector::ZeroVector);
							bool bPlayerLocFound = FTsRep::Cache().PlayerLocationList.Find(PlayerUniqueId, PlayerLoc);

							const double VisibleDistanceSqrd = NetCullDistanceSquared;

							UE_LOG(LogTsRepThread, Error,
								TEXT("%s [Step.2.1] PushRawData distance violation (Regular RPC):\n")
								TEXT("  Obj    : %s(%u) NetCullDistance=%.2f AlwaysRelevant=%s Loc=(%.2f, %.2f, %.2f)%s\n")
								TEXT("  Player : UniqueId=%llu %s:%u Loc=(%.2f, %.2f, %.2f)%s\n")
								TEXT("  RPC    : Reliable=%s Relevancy=%s DataSizePush=%zu DebugStr=%s\n")
								TEXT("  Result : Distance=%f  Threshold=%f  Delta=%f"),
								*ThreadName,
								*FObjGUIDCacheData::Get().GetObjName(ObjItr.Key), ObjItr.Key,
								FMath::InvSqrt(VisibleDistanceSqrd),
								bAlwaysRelevant ? TEXT("Y") : TEXT("N"),
								ObjLoc.X, ObjLoc.Y, ObjLoc.Z,
								bObjLocFound ? TEXT("") : TEXT(" [loc unknown - used parent/fallback]"),
								PlayerUniqueId, *Ip, Port,
								PlayerLoc.X, PlayerLoc.Y, PlayerLoc.Z,
								bPlayerLocFound ? TEXT("") : TEXT(" [loc unknown]"),
								TsRepRPCDataPair.Reliability != ETsRPCReliability::Unreliable ? TEXT("Y") : TEXT("N"),
								bRelevancy ? TEXT("Y") : TEXT("N"),
								DataSizePush,
								TSREP_DEBUG_STR_ARG(TsRepRPCDataPair.DebugStr),
								DistanceToPlayer,
								(double)GMaxObjDistanceThreshold,
								DistanceToPlayer - (double)GMaxObjDistanceThreshold);

							// Accumulate irregularity count (rep thread is the sole writer — safe without outer lock).
							auto& InnerMap = FTsRep::Cache().IrregularDistanceCountMap.FindOrAdd(ObjItr.Key);
							int32& IrregCount = InnerMap.FindOrAdd(PlayerUniqueId);
							++IrregCount;
							UE_LOG(LogTsRepThread, Warning,
								TEXT("%s [IrregularDistance] ObjId:%u PlayerUniqueId:%llu count:%d/%d - distance far violation accumulated."),
								*ThreadName, ObjItr.Key, PlayerUniqueId, IrregCount, GIrregularDistanceResendThreshold);
							if (IrregCount >= GIrregularDistanceResendThreshold)
							{
								// Threshold reached: notify the game thread to force a relevancy resend.
								FTsRep::Cache().IrregularDistancePendingResendQueue.Enqueue(
									TPair<OBJECT_UNIQUE_TYPE, PLAYER_UNIQUE_TYPE>(ObjItr.Key, PlayerUniqueId));
								InnerMap.Remove(PlayerUniqueId);
								if (InnerMap.Num() == 0)
								{
									FTsRep::Cache().IrregularDistanceCountMap.Remove(ObjItr.Key);
								}
								UE_LOG(LogTsRepThread, Warning,
									TEXT("%s [IrregularDistance] ObjId:%u PlayerUniqueId:%llu reached threshold(%d) - enqueued for relevancy resend."),
									*ThreadName, ObjItr.Key, PlayerUniqueId, GIrregularDistanceResendThreshold);
							}
						}

						if (LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID(PlayerUniqueId))
						{
							FString Ip;
							uint16 Port;
							FTsRepUtils::GetIPAndPortFromUniqueNumber(PlayerUniqueId, Ip, Port);
							UE_LOG(LogTsRepThread, Log, TEXT("%s [ -- Step.2.1 -- ] - [PushRawData][Reliable:%s, DataSizePush:%zu] to PlayerUniqueId[%llu](%s:%u) %s."),
								*ThreadName,
								TsRepRPCDataPair.Reliability != ETsRPCReliability::Unreliable ? TEXT("True") : TEXT("False"),
								DataSizePush,
								PlayerUniqueId,
								*Ip, Port,
								TSREP_DEBUG_STR_ARG(TsRepRPCDataPair.DebugStr));
						}
					}
				}
				// Clear RPC DataList.
				TsRPCArchive->ClearData();
				ActiveObjSpecifyRPCArchiveIds.Remove(ObjItr.Key);
			}
		}
		if (bCollectArchive5Diagnostics)
		{
			ProfBudgetRecordSkips = ProfRegularRecordsOffered > ProfRegularRecordsVisited
				? ProfRegularRecordsOffered - ProfRegularRecordsVisited
				: 0;
			auto ToStatValue = [](const uint64 Value)
			{
				return static_cast<uint32>(FMath::Min<uint64>(Value, MAX_uint32));
			};
			// A game stats frame may contain multiple RPC-worker ticks. These are workload totals,
			// not gauges, so accumulate every tick instead of retaining only the last value seen in
			// the frame. This keeps capture-wide normalization exact after CSV conversion.
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive5ArchivesVisited, ToStatValue(ProfArchivesVisited));
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive5ArchivesActive, ToStatValue(ProfArchivesActive));
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive5ActiveIndexVisited, ToStatValue(ProfActiveIndexVisited));
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive5ActiveIndexStale, ToStatValue(ProfActiveIndexStale));
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive5PlayerPairsTested, ToStatValue(ProfPlayerPairsTested));
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive5PlayerPairsRelevant, ToStatValue(ProfPlayerPairsRelevant));
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive5NetGUIDRecordsVisited, ToStatValue(ProfNetGUIDRecordsVisited));
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive5NetGUIDRecordsPushed, ToStatValue(ProfNetGUIDRecordsPushed));
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive5ReliableRecordsVisited, ToStatValue(ProfReliableRecordsVisited));
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive5ReliableRecordsPushed, ToStatValue(ProfReliableRecordsPushed));
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive5RegularRecordsVisited, ToStatValue(ProfRegularRecordsVisited));
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive5RegularRecordsPushed, ToStatValue(ProfRegularRecordsPushed));
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive5OwnerRecordSkips, ToStatValue(ProfOwnerRecordSkips));
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive5LODRecordSkips, ToStatValue(ProfLODRecordSkips));
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive5BudgetPairSkips, ToStatValue(ProfBudgetPairSkips));
			INC_DWORD_STAT_BY(STAT_TsRepThread_Archive5BudgetRecordSkips, ToStatValue(ProfBudgetRecordSkips));

			static thread_local double LastArchive5DetailedLogSeconds = 0.0;
			const double NowSeconds = FPlatformTime::Seconds();
			if (bCollectArchive5Ids && GArchive5ProfileLogIntervalSeconds > 0.0f &&
				NowSeconds - LastArchive5DetailedLogSeconds >= GArchive5ProfileLogIntervalSeconds)
			{
				LastArchive5DetailedLogSeconds = NowSeconds;
				FString ObjectIds;
				for (const OBJECT_UNIQUE_TYPE ObjectId : ProfActiveObjectIds)
				{
					ObjectIds += FString::Printf(TEXT("%s%u"), ObjectIds.IsEmpty() ? TEXT("") : TEXT(","), ObjectId);
				}
				FString PlayerIds;
				const int32 MaxIds = FMath::Max(0, GArchive5ProfileMaxDetailedIds);
				for (int32 Index = 0; Index < Archive5AdmittedPlayers.Num() && Index < MaxIds; ++Index)
				{
					PlayerIds += FString::Printf(TEXT("%s%llu"), PlayerIds.IsEmpty() ? TEXT("") : TEXT(","),
						Archive5AdmittedPlayers[Index].PlayerUniqueId);
				}
				UE_LOG(LogTsRepThread, Log,
					TEXT("%s [Archive5Profile] ActiveObjIds=[%s]%s AdmittedPlayerIds=[%s]%s"),
					*ThreadName, *ObjectIds,
					ProfArchivesActive > static_cast<uint64>(ProfActiveObjectIds.Num()) ? TEXT("...") : TEXT(""),
					*PlayerIds,
					Archive5AdmittedPlayers.Num() > MaxIds ? TEXT("...") : TEXT(""));
			}
		}
	}
	TickNetGUIDResendLimitTest();
}

void FTsRepRunnable::ServerTickStatData()
{
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickStatData)

	if (!IsTriggerEnabled(ERepFun_Profile)) return;

	while (const auto* PendingData = PendingStatOpDataList.Pop())
	{
        // After engine exit is requested release diagnostic updates without reflection.
        if (IsEngineExitRequested())
        {
            delete PendingData;
            continue;
        }
		const auto* TargetClass = NetProfileInfo.StaticStruct();
		if (const FNumericProperty* NumberProperty = CastField<FNumericProperty>(TargetClass->FindPropertyByName(FName(PendingData->PropertyName))))
		{
			if (const FUInt64Property* Uint64Property = CastField<FUInt64Property>(NumberProperty))
			{
				int64 IntValue = static_cast<int64>(PendingData->PropertyValue);
				if (PendingData->Op == StatOp_Addition)
				{
					IntValue += Uint64Property->GetPropertyValue_InContainer(&NetProfileInfo);
				}
				Uint64Property->SetPropertyValue_InContainer(&NetProfileInfo, IntValue);
			}
			else if (const FInt64Property* Int64Property = CastField<FInt64Property>(NumberProperty))
			{
				int64 IntValue = static_cast<int64>(PendingData->PropertyValue);
				if (PendingData->Op == StatOp_Addition)
				{
					IntValue += Int64Property->GetPropertyValue_InContainer(&NetProfileInfo);
				}
				Int64Property->SetPropertyValue_InContainer(&NetProfileInfo, IntValue);
			}
			else if (const FIntProperty* IntProperty = CastField<FIntProperty>(NumberProperty))
			{
				int64 IntValue = static_cast<int64>(PendingData->PropertyValue);
				if (PendingData->Op == StatOp_Addition)
				{
					IntValue += IntProperty->GetPropertyValue_InContainer(&NetProfileInfo);
				}
				IntProperty->SetPropertyValue_InContainer(&NetProfileInfo, IntValue);
			}
			else if (const FUInt32Property* UInt32Property = CastField<FUInt32Property>(NumberProperty))
			{
				uint32 IntValue = static_cast<uint32>(PendingData->PropertyValue);
				if (PendingData->Op == StatOp_Addition)
				{
					IntValue += UInt32Property->GetPropertyValue_InContainer(&NetProfileInfo);
				}
				UInt32Property->SetPropertyValue_InContainer(&NetProfileInfo, IntValue);
			}
			else if (const FFloatProperty* FloatProperty = CastField<FFloatProperty>(NumberProperty))
			{
				double FloatingPointValue = PendingData->PropertyValue;
				if (PendingData->Op == StatOp_Addition)
				{
					FloatingPointValue += FloatProperty->GetPropertyValue_InContainer(&NetProfileInfo);
				}
				FloatProperty->SetPropertyValue_InContainer(&NetProfileInfo, FloatingPointValue);
			}
			else if (const FByteProperty* ByteProperty = CastField<FByteProperty>(NumberProperty))
			{
				uint8 ByteValue = static_cast<uint8>(PendingData->PropertyValue);
				if (PendingData->Op == StatOp_Addition)
				{
					ByteValue += ByteProperty->GetPropertyValue_InContainer(&NetProfileInfo);
				}
				ByteProperty->SetPropertyValue_InContainer(&NetProfileInfo, ByteValue);
			}
			else
			{
				checkf(0, TEXT("%s,%s"), *PendingData->PropertyName, *NumberProperty->GetName())
			}
		}
		delete PendingData;
	}
}

static TAutoConsoleVariable<bool> CVarTsRepPacketCompression(
	TEXT("tsrep.PacketCompression"), true,
	TEXT("Compress live full packets when the client advertises LZ4 and the compressed frame saves at least 16 bytes."));
static TAutoConsoleVariable<int32> CVarSendDrainItems(TEXT("tsrep.SendDrainItems"), 4096, TEXT("Maximum outgoing plus handshake items promoted per Main tick; minimum 1."));
static TAutoConsoleVariable<int32> CVarSendDrainBytes(TEXT("tsrep.SendDrainBytes"), 4 * 1024 * 1024, TEXT("Maximum payload bytes promoted per Main tick, plus at most one item; minimum 65535."));
static TAutoConsoleVariable<int32> CVarRecoveryDrainWork(TEXT("tsrep.RecoveryDrainWork"), 256, TEXT("Maximum deferred-entry checks and retry cache lookups across all clients per sending tick; minimum 4."));
static TAutoConsoleVariable<int32> CVarRecoveryPeerWork(TEXT("tsrep.RecoveryPeerWork"), 32, TEXT("Maximum retry cache lookups per player per send tick across raw and divided recovery. Minimum 1."));

static void FailReplayRecording(const std::shared_ptr<TsRepClientFlowControl::FReplayRecordingState>& State)
{
    if (State && State->Fail())
        UE_LOG(LogTsRepThread, Error, TEXT("[Replay] Outgoing data overflowed, expired or was discarded. Recording failed; no replay file will be saved."));
}

void FTsRepRunnable::ReportClientSendOverflow(const PLAYER_UNIQUE_TYPE PlayerId,
    const uint64 EndpointGeneration, const uint64 PrimarySessionToken)
{
    if (PlayerId == REPLAY_CLIENT_UNIQUE_ID)
    {
        FailReplayRecording(FServerBroadcastClientsData::Get().GetReplayRecording());
        return;
    }
    if (!FTsRep::Cache().IsEndpointRouteActive(
        PlayerId, EndpointGeneration, PrimarySessionToken)) return;
    FScopeLock Lock(&ClientSendOverflowMutex);
    auto& Pending = ClientSendOverflows.FindOrAdd(PlayerId);
    if (Pending.Key <= EndpointGeneration) Pending = {EndpointGeneration, PrimarySessionToken};
}

bool FTsRepRunnable::EnqueueClientSend(const PLAYER_UNIQUE_TYPE PlayerId, const EServerRawDataType RawDataType,
    const void* Data, const SIZE_T DataSize, const int32 Priority, const int32 RetryCount, const bool bIsResend,
    const uint16 OriginalPacketID, const uint64 EndpointGeneration, const uint64 PrimarySessionToken,
    TSharedPtr<const FTsRepWireSchemaEpoch, ESPMode::ThreadSafe> WireSchemaEpoch, const uint32 WireSchemaGeneration)
{
    std::shared_ptr<TsRepClientFlowControl::FReplayRecord> ReplayRecord;
    if (PlayerId == REPLAY_CLIENT_UNIQUE_ID)
    {
        ReplayRecord = TsRepClientFlowControl::FReplayRecord::TryCreate(
            FServerBroadcastClientsData::Get().GetReplayRecording());
        if (!ReplayRecord) return false; // Failed/stopped recording: do not keep allocating payloads.
    }
    if (!Data || DataSize > MAX_uint16 || !PendingToSentDataList.TryPush(PlayerId, DataSize, FPlatformTime::Seconds(),
        GetClientSendQueueLimits(), [&]() {
            auto* Item = new FServerSideData{PlayerId, RawDataType, Data, DataSize,
                Priority, RetryCount, bIsResend, OriginalPacketID, EndpointGeneration, PrimarySessionToken,
                MoveTemp(WireSchemaEpoch), WireSchemaGeneration};
            Item->ReplayRecord = ReplayRecord;
            return Item;
        }))
    {
        ReportClientSendOverflow(PlayerId, EndpointGeneration, PrimarySessionToken);
        return false;
    }
    return true;
}

int32 FTsRepRunnable::ServerSend(const uint64 ToPlayerUniqueId, const bool bHasReliableBunch,
	uint8 InPriority, const void* PendingData, const SIZE_T PendingDataSize,
	const uint64 EndpointGeneration, const uint64 PrimarySessionToken, int32 InRetryCount,
	const uint16 InPreservedDividedPacketID)
{
	check(IsTriggerEnabled(ERepFun_Connections));
	if (InRetryCount > 0 || InPreservedDividedPacketID > 0)
        InPriority = TsRepClientFlowControl::RecoveryPriority(InPriority);
	uint64 WireSessionId = 0;
	if (ToPlayerUniqueId != REPLAY_CLIENT_UNIQUE_ID &&
		!FTsRep::Cache().TryGetActiveEndpointWireSessionId(
			ToPlayerUniqueId, EndpointGeneration, PrimarySessionToken, WireSessionId))
	{
		return 0;
	}
	bool bShouldDropData = false;
	// Debug
	if (DebugExecMap.Contains(EServerExecCmdType::Exec_NetLoss) &&
		FMath::RandRange(1, 100) <= DebugExecMap[EServerExecCmdType::Exec_NetLoss].NumberValue)
	{
		bShouldDropData = true;
	}
	// Update EMA of actual server-side drop rate (alpha=0.05 → smooth over ~20 packets).
	constexpr float NetLossEmaAlpha = 0.05f;
	NetLossMeasuredDropRatePercent =
		NetLossEmaAlpha * (bShouldDropData ? 100.0f : 0.0f)
		+ (1.0f - NetLossEmaAlpha) * NetLossMeasuredDropRatePercent;
	// Debug End.
	// Debug: NetLag — defer full packets until ReleaseTime. Divided packets are sent immediately
	// to avoid sequence-ID bookkeeping complexity; their deferral is omitted by design.
	const float NetLagMs = DebugExecMap.Contains(EServerExecCmdType::Exec_NetLag)
		? DebugExecMap[EServerExecCmdType::Exec_NetLag].NumberValue : 0.0f;
	// Debug End.

	const bool bIsFullPacket = IsFullPacket(PendingDataSize, ToPlayerUniqueId);
	int32 BunchesSent = 0;
	if (bIsFullPacket)
	{
		// It's not Divided-Packet.
		// Replay Client Don't need to Divide.
		// No, it's not.
		if (!bShouldDropData)
		{
			FTsRepWriter_BunchData FinalPacket;
			const void* WirePayload = PendingData;
			SIZE_T WirePayloadSize = PendingDataSize;
			TsRepPacketCompression::FBlock Compressed;
			if (WireSessionId != 0 && PendingDataSize >= TsRepPacketCompression::MinPayloadBytes &&
				CVarTsRepPacketCompression.GetValueOnAnyThread())
			{
				const auto* Client = FServerBroadcastClientsData::Get().ServerBroadcastClients.Find(ToPlayerUniqueId);
				if (Client && (*Client)->GetEndpointGeneration() == EndpointGeneration &&
					(*Client)->GetPrimarySessionToken() == PrimarySessionToken)
				{
					const SIZE_T Encoded = TsRepPacketCompression::Encode(
						(*Client)->ClientFeatureBits, PendingData, PendingDataSize, Compressed);
					if (Encoded)
					{
						WirePayload = Compressed.Data;
						WirePayloadSize = Encoded;
					}
				}
			}
#if UE_BUILD_DEVELOPMENT
			if (WireSessionId != 0)
			{
				++LiveFullPacketCount;
				CompressedFullPacketCount += WirePayloadSize < PendingDataSize;
				FullPayloadBytesBefore += PendingDataSize;
				FullPayloadBytesAfter += WirePayloadSize;
			}
#endif
			// Whole-datagram integrity checksum over the merged bunch payload, verified on the client
				// after the marker is stripped. When tsrep.PacketCRC.Validate is off we OMIT the 2 CRC bytes
				// (bWriteCRC=false) to save bandwidth; the marker's flag bit tells the receiver they're
				// absent, so no header desync. Compute the value only when we're actually going to write it.
				const bool bWriteCRC = GTsRepPacketCRCValidate;
				const uint16 FullPacketCRC16 = bWriteCRC ? FTsRepUtils::ComputeDatagramCRC16(WirePayload, WirePayloadSize) : 0;
				if (WireSessionId != 0)
				{
					FinalPacket.SerializePacketHeader(WireSessionId, FullPacketCRC16, bWriteCRC);
				}
				else
				{
					// Replay is not a live endpoint and intentionally retains the session-less header.
					FinalPacket.SerializePacketHeader(FullPacketCRC16, bWriteCRC);
				}
			FinalPacket.CopyFrom(WirePayload, WirePayloadSize);
			// Wire trace: PayloadCRC is the CRC of the merged-bunch buffer BEFORE the leading marker
			// byte is prepended — the same buffer the merge loop describes below. WireCRC (logged at
			// SendBuffer) covers the buffer WITH the marker. Together they let you follow one datagram:
			// merge-loop breakdown → PayloadCRC here → WireCRC at SendBuffer → client WireCRC.
			if (GTsRepWireTraceEnabled)
			{
				UE_LOG(LogTsRepThread, Log, TEXT("[WireTrace][Server][ServerSend] FULL Player=%llu PayloadCRC=0x%08X PayloadSize=%llu -> WirePacket %s"),
					ToPlayerUniqueId,
					FTsRepUtils::ComputeDatagramCRC(PendingData, PendingDataSize),
					(uint64)PendingDataSize,
					*FTsRepUtils::DescribeDatagram(FinalPacket.GetBuffer(), FinalPacket.GetDataSize()));
			}
			if (NetLagMs > 0.0f)
			{
				// Queue for deferred send; FlushNetLagServerDeferredQueue() will release it.
				FNetLagDeferredServerEntry& Entry = NetLagServerDeferredQueue.AddDefaulted_GetRef();
				Entry.EnqueueTime = FPlatformTime::Seconds();
				Entry.ReleaseTime = Entry.EnqueueTime + NetLagMs / 1000.0;
				Entry.ToPlayerUniqueId = ToPlayerUniqueId;
				Entry.EndpointGeneration = EndpointGeneration;
				Entry.PrimarySessionToken = PrimarySessionToken;
				Entry.Priority = InPriority;
				Entry.Data.Append(static_cast<const uint8*>(FinalPacket.GetBuffer()), FinalPacket.GetDataSize());
				ensureMsgf(NetLagServerDeferredQueue.Num() < 2000,
					TEXT("NetLag deferred queue exceeded 2000 entries — consider reducing NetLag value."));
			}
			else
			{
				BunchesSent = FServerBroadcastClientsData::Get().SendBuffer(ToPlayerUniqueId, InPriority, FinalPacket.GetBuffer(), FinalPacket.GetDataSize());
			}
		}
	}
	else
	{
		// It's.
		// A resend belongs to the original outer reliability slot. Generating a new divided ID here
		// makes the client wait forever for the requested ID while receiving its payload under a later
		// ID. New traffic still allocates normally; divided resends pass the cached ID explicitly.
		const uint16 DividedPacketID = InPreservedDividedPacketID > 0
			? InPreservedDividedPacketID
			: FTsRep::Instance().GenerateDividedPacketId(ToPlayerUniqueId);
		check(DividedPacketID > 0)
		// Wire trace: PayloadCRC of the full merged buffer that is about to be split into fragments.
		// The client reassembles the fragments back into this exact buffer (minus the per-fragment
		// headers) before ClientReceivePacketData re-parses it, so this CRC matches the reassembled
		// full-packet CRC on the client's recovery path.
		if (GTsRepWireTraceEnabled)
		{
			UE_LOG(LogTsRepThread, Log, TEXT("[WireTrace][Server][ServerSend] DIVIDED Player=%llu DividedID=%u PayloadCRC=0x%08X PayloadSize=%llu"),
				ToPlayerUniqueId,
				(uint32)DividedPacketID,
				FTsRepUtils::ComputeDatagramCRC(PendingData, PendingDataSize),
				(uint64)PendingDataSize);
		}
		if (!bShouldDropData)
		{
			BunchesSent = FTsRep::Instance().SendDividedPacketToClient(
				ToPlayerUniqueId, PendingData, PendingDataSize, DividedPacketID, WireSessionId,
                TsRepClientFlowControl::IsRecovery(InPriority) ? TsRepClientFlowControl::RecoveryPriority(LOW_PRIORITY) : LOW_PRIORITY);
		}
		if (bHasReliableBunch)
		{
			// Save this Divided-Packet to Later fetch.
			FServerBroadcastClientsData::Get().AddCachedDividedPacketData(ToPlayerUniqueId, DividedPacketID, PendingData, PendingDataSize, InRetryCount);
			// Stats.
			STAT_SET_VALUE(NumCachedDividedPacketData, FServerBroadcastClientsData::Get().GetCachedDividedPacketDataCount())
		}
	}
	return BunchesSent;
}

bool FTsRepRunnable::HasQueuedClientSends()
{
	return IsRunningDedicatedServer() && IsTriggerEnabled(ERepFun_SocketSending) &&
		IsTriggerEnabled(ERepFun_Connections) && PendingToSentDataList.Num() != 0;
}

void FTsRepRunnable::ServerTickSendingData()
{
	IS_TS_REP_THREAD()
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickSendingData)

	if (!IsTriggerEnabled(ERepFun_SocketSending)) return;
	if (!IsTriggerEnabled(ERepFun_Connections)) return;

    // Coalesced, route-fenced overflow notifications are processed on the connection-owning
    // thread. Do not silently lose committed properties/RPCs and keep the connection alive.
    TArray<TPair<PLAYER_UNIQUE_TYPE, TPair<uint64, uint64>>> Overloaded;
    {
        FScopeLock Lock(&ClientSendOverflowMutex);
        for (auto It = ClientSendOverflows.CreateIterator(); It && Overloaded.Num() < 64; ++It)
        {
            Overloaded.Emplace(It.Key(), It.Value());
            It.RemoveCurrent();
        }
    }
    for (const auto& Entry : Overloaded)
    {
        UE_LOG(LogTsRepThread, Warning, TEXT("[ClientFlow] Retiring overloaded endpoint Player=%llu Generation=%llu"), Entry.Key, Entry.Value.Key);
        RemoveClientConnection(Entry.Key, false, Entry.Value.Key, Entry.Value.Value);
    }
    const auto SendQueueLimits = GetClientSendQueueLimits();
    int32 PendingItemsRemaining = FMath::Max(1, CVarSendDrainItems.GetValueOnAnyThread());
    int64 PendingBytesRemaining = FMath::Max(65535, CVarSendDrainBytes.GetValueOnAnyThread());
    int32 HandshakeItemsRemaining = FMath::Max(1, PendingItemsRemaining / 4);
    int32 RecoveryWorkRemaining = TsRepClientFlowControl::RecoveryDrainWork(CVarRecoveryDrainWork.GetValueOnAnyThread());
    int32 DividedWorkRemaining = RecoveryWorkRemaining / 2;
    TMap<PLAYER_UNIQUE_TYPE, int32> RecoveryPeerWork;
    const int32 MaxRecoveryPeerWork = FMath::Max(1, CVarRecoveryPeerWork.GetValueOnAnyThread());

	const bool bTransferReadyOwnership =
		CVarSendingDataOwnershipTransferEnable.GetValueOnAnyThread() != 0;
#if STATS
	const int32 SendingDataProfileMode = CVarSendingDataProfileMode.GetValueOnAnyThread();
	const bool bCollectSendingDataProfile =
		SendingDataProfileMode > 0 && FThreadStats::IsCollectingData();
#else
	constexpr bool bCollectSendingDataProfile = false;
#endif

	// These locals are updated only in focused profile mode and emitted once at the end of the tick.
	// The exact funnels are checked and documented beside the flush below.
	uint64 ProfPendingItemsPopped = 0;
	uint64 ProfPendingPayloadBytesPopped = 0;
	uint64 ProfPendingRouteStaleDrops = 0;
	uint64 ProfPendingKnownDisconnectDrops = 0;
	uint64 ProfPendingUnexpectedNoSocketDrops = 0;
	uint64 ProfPendingHandshakeDeferredAttempts = 0;
	uint64 ProfPendingReady = 0;
	uint64 ProfHandshakeItemsDrained = 0;
	uint64 ProfHandshakeRouteStaleDrops = 0;
	uint64 ProfHandshakeReady = 0;
	uint64 ProfReadyLegacyCloned = 0;
	uint64 ProfReadyOwnershipTransferred = 0;
	uint64 ProfReadyBatchItems = 0;
	uint64 ProfReadyBatchPayloadBytes = 0;
	uint64 ProfPlayerBatches = 0;

	// MaxDeferredRawResendAgeMs is the *combined* peak across both deferred queues this tick.
	// Both drains contribute via FMath::Max into this local; we emit a single STAT_SET_VALUE
	// after both drains finish so the divided queue's age cannot be silently overwritten by
	// the raw drain (and vice-versa).
	uint32 MaxCombinedDeferredAgeMsThisTick = 0;

	{
		CONDITIONAL_SCOPE_CYCLE_COUNTER(
			STAT_TsRepThread_SendingDataDeferredResendDrain,
			bCollectSendingDataProfile);

// Process the delayed resend queue: run due Msg_DividedPacketIDMissing tasks.
	if (DeferredDividedResendMap.Num() > 0)
	{
		// [ReliabilityCostProfile] Divided resends are fewer but individually much larger (a full
		// pre-division buffer) and go out via a direct ServerSend on this thread, so their per-op cost is
		// expected to dwarf raw resends. Measured separately to keep the two from being averaged together.
		const bool bRelCostProfileDivDrain = GReliabilityCostProfileEnable != 0;
		FRelCostScope RelScope_DivDrain(&RelCostDividedDrainThisTickMs, bRelCostProfileDivDrain);

		STAT_SET_VALUE(NumDeferredDividedResend, DeferredDividedResendMap.Num())
		const double CurrentTime = FPlatformTime::Seconds();
		uint32 MaxDividedAgeMsThisTick = 0;
		for (const auto& Pair : DeferredDividedResendMap)
		{
			const double AgeSeconds = CurrentTime - (Pair.Value.ExecuteAtTime - GDividedMissingResendDelay);
			if (AgeSeconds > 0.0)
			{
				MaxDividedAgeMsThisTick = FMath::Max(MaxDividedAgeMsThisTick, static_cast<uint32>(AgeSeconds * 1000.0));
			}
		}
		// Fold into the function-scope max; final STAT_SET_VALUE happens after both drains.
		MaxCombinedDeferredAgeMsThisTick = FMath::Max(MaxCombinedDeferredAgeMsThisTick, MaxDividedAgeMsThisTick);
		TArray<TPair<uint64, FDeferredDividedResend>> Continuations;
		for (auto It = DeferredDividedResendMap.CreateIterator(); It; ++It)
		{
            if (!TsRepClientFlowControl::TryBeginRecoveryEntry(RecoveryWorkRemaining, &DividedWorkRemaining)) break;
			if (!FTsRep::Cache().IsEndpointRouteActive(
				It->Key,
				It->Value.EndpointGeneration,
				It->Value.PrimarySessionToken))
			{
				It.RemoveCurrent();
				continue;
			}
			if (CurrentTime < It->Value.ExecuteAtTime)
			{
				continue;
			}
			const PLAYER_UNIQUE_TYPE PlayerId = It->Key;
			const uint16 MissingDividedPacketID = It->Value.MissingDividedPacketID;
			auto Deferred = It->Value;
			Deferred.Cursor.Begin(FTsRep::Instance().GetPlayerDividedPacketId(PlayerId), MissingDividedPacketID);
			It.RemoveCurrent();
			int32 DividedResentThisDrain = 0;

			UE_LOG(LogTsRepThread, Warning,
				TEXT("[Reliability][Server][Divided] DEFERRED EXECUTE: resending for Player=%llu MissingID=%d ServerCurrentDividedID=%d"),
				PlayerId, MissingDividedPacketID, FTsRep::Instance().GetPlayerDividedPacketId(PlayerId));

			SIZE_T OutRawDataSize = 0;
			int32 OutRetryCount = 0;
			TArray<uint16> MissingDividedPacketIDs = GenerateMissingPacketIds(Deferred.Cursor.End, Deferred.Cursor.Next,
                FMath::Min(MaxRecoveryPeerWork, FMath::Min(RecoveryWorkRemaining, DividedWorkRemaining)));
			UE_LOG(LogTsRepThread, Warning,
				TEXT("[Reliability][Server][Divided] Generated %d divided PacketIDs to resend for Player=%llu (MissingStart=%d, ServerCurrent=%d)"),
				MissingDividedPacketIDs.Num(), PlayerId, MissingDividedPacketID,
				FTsRep::Instance().GetPlayerDividedPacketId(PlayerId));
			if (MissingDividedPacketIDs.Num() == 0)
			{
				UE_LOG(LogTsRepThread, Log,
					TEXT("[Reliability][Server][Divided] DEFERRED EXECUTE: no missing divided packets (MissingStart=%d > ServerCurrent=%d) for Player=%llu - skipping"),
					MissingDividedPacketID, FTsRep::Instance().GetPlayerDividedPacketId(PlayerId), PlayerId);
				continue;
			}
			for (uint16 PendingMissingDividedPacketID : MissingDividedPacketIDs)
			{
                int32& PeerWork = RecoveryPeerWork.FindOrAdd(PlayerId);
                if (PeerWork >= MaxRecoveryPeerWork || RecoveryWorkRemaining <= 0 || DividedWorkRemaining <= 0) break;
                if (GDividedResendPerDrainCap > 0 && DividedResentThisDrain >= GDividedResendPerDrainCap)
                {
                    STAT_ADDITION(NumDividedResendFairnessCaps, 1);
                    break;
                }
                --RecoveryWorkRemaining;
                --DividedWorkRemaining;
                ++PeerWork;
                Deferred.Cursor.Advance();
				if (TArray<uint8> OutData = FServerBroadcastClientsData::Get().FetchCachedDividedPacketData(PlayerId, PendingMissingDividedPacketID, OutRawDataSize, OutRetryCount);
					OutData.Num() > 0)
				{
					// Enforce the per-packet retry limit, mirroring the raw drain's execute-time
					// re-validation further below. Without it this loop fed OutRetryCount + 1 straight
					// back into ServerSend -> AddCachedDividedPacketData, where RetryCount climbed
					// unbounded past GRawDataMissingRetryCountLimitation and tripped that function's
					// EnsureMsgf -- another ~1.5s stack walk on the replication thread per occurrence.
					// Unlike the raw drain this does NOT reset the connection: the fetch above already
					// removed the entry (divided cache is fetch-once), so dropping the fragment is
					// terminal on the server side and the client abandons that divided ID on its own.
					if (OutRetryCount + 1 > GRawDataMissingRetryCountLimitation)
					{
						STAT_ADDITION(NumDividedResendRetryLimitDropped, 1);
						UE_LOG(LogTsRepThread, Warning,
							TEXT("[Reliability][Server][Divided] RETRY LIMIT: dropping DividedPacketID=%d for Player=%llu (RetryCount=%d > limit=%d) - not re-cached."),
							PendingMissingDividedPacketID, PlayerId, OutRetryCount + 1, GRawDataMissingRetryCountLimitation);
						continue;
					}
					STAT_ADDITION(NumPendingResentDividedPacketData, 1);
					// The live header consumes up to 11 bytes, so payloads from 1014 through
					// 1023 bytes are correctly divided even though they are smaller than the
					// raw datagram limit. Validate with the same classifier ServerSend uses.
					check(!IsFullPacket(OutData.Num(), PlayerId))
					const uint64 EndpointGeneration =
						FServerBroadcastClientsData::Get().GetEndpointGeneration(PlayerId);
					const uint64 PrimarySessionToken =
						FServerBroadcastClientsData::Get().GetPrimarySessionToken(PlayerId);
					int32 ResentDataSize = ServerSend(
						PlayerId,
						true,
						LOW_PRIORITY,
						OutData.GetData(),
						OutData.Num(),
						EndpointGeneration,
						PrimarySessionToken,
						OutRetryCount + 1,
						PendingMissingDividedPacketID);
					// Per-packet: downgraded Warning -> Verbose. Under heavy loss this fired per
					// resent packet and flooded the log (hundreds of MB). Counts are in STAT
					// NumPendingResentDividedPacketData; re-enable with -logTsRepThread=Verbose.
					UE_LOG(LogTsRepThread, Verbose,
						TEXT("[Reliability][Server][Divided] >>> RESENDING DividedPacketID=%d to Player=%llu | CachedDataSize=%zu SentBytes=%d RetryCount=%d"),
						PendingMissingDividedPacketID, PlayerId,
						OutRawDataSize, ResentDataSize, OutRetryCount + 1);
					++DividedResentThisDrain;
					if (bRelCostProfileDivDrain)
					{
						// [ReliabilityCostProfile] Successful divided resends only (matches the cap's
						// denominator, same convention as the raw drain).
						++RelOpsDividedResendThisTick;
					}
				}
				else
				{
					STAT_ADDITION(NumDividedResendFetchFailed, 1);
					// Per-packet: downgraded Error -> Verbose (floods under heavy loss; count is in
					// STAT NumDividedResendFetchFailed).
					UE_LOG(LogTsRepThread, Verbose,
						TEXT("[Reliability][Server][Divided] FETCH FAILED: DividedPacketID=%d not in cache for Player=%llu"),
						PendingMissingDividedPacketID, PlayerId);
				}
			}
            if (Deferred.Cursor.Remaining > 0)
            {
                // Continue a finite snapshot at the first unattempted ID, paced by the request delay.
                Deferred.ExecuteAtTime = CurrentTime + FMath::Max(0.001, static_cast<double>(GDividedMissingResendDelay));
                Continuations.Emplace(PlayerId, Deferred);
                STAT_ADDITION(NumDividedResendReDeferred, static_cast<uint64>(Deferred.Cursor.Remaining));
            }
		}
		for (auto& Entry : Continuations) DeferredDividedResendMap.Add(Entry.Key, MoveTemp(Entry.Value));
	}

// Process the delayed resend queue: run due Msg_RawDataPacketIDMissingCheck tasks.
	if (DeferredRawResendMap.Num() > 0)
	{
		// [ReliabilityCostProfile] The deferred raw-resend drain is the single heaviest reliability site:
		// per matured player it regenerates the missing range, fetches each cached packet, and pushes it
		// onto Main's shared PendingToSentDataList (bounded by tsrep.RawResendPerDrainCap). If reliability
		// ever justifies its own thread, this is the work that would move -- so it is measured on its own.
		const bool bRelCostProfileRawDrain = GReliabilityCostProfileEnable != 0;
		FRelCostScope RelScope_RawDrain(&RelCostRawDrainThisTickMs, bRelCostProfileRawDrain);

		STAT_SET_VALUE(NumDeferredRawResend, DeferredRawResendMap.Num())
		const double CurrentTime = FPlatformTime::Seconds();
// Scan the table for the oldest wait time, take the maximum with the divided-queue value,
// and write one combined result.
		uint32 MaxRawAgeMsThisTick = 0;
		for (const auto& Pair : DeferredRawResendMap)
		{
			const double AgeSeconds = CurrentTime - (Pair.Value.ExecuteAtTime - GRawMissingResendDelay);
			if (AgeSeconds > 0.0)
			{
				MaxRawAgeMsThisTick = FMath::Max(MaxRawAgeMsThisTick, static_cast<uint32>(AgeSeconds * 1000.0));
			}
		}
		MaxCombinedDeferredAgeMsThisTick = FMath::Max(MaxCombinedDeferredAgeMsThisTick, MaxRawAgeMsThisTick);
		uint32 MaxRetryCountThisDrain = 0;
		TArray<TPair<uint64, FDeferredRawResend>> Continuations;
		for (auto It = DeferredRawResendMap.CreateIterator(); It; ++It)
		{
            if (!TsRepClientFlowControl::TryBeginRecoveryEntry(RecoveryWorkRemaining)) break;
			if (!FTsRep::Cache().IsEndpointRouteActive(
				It->Key,
				It->Value.EndpointGeneration,
				It->Value.PrimarySessionToken))
			{
				It.RemoveCurrent();
				continue;
			}
			if (CurrentTime < It->Value.ExecuteAtTime)
			{
				continue;
			}
			const PLAYER_UNIQUE_TYPE PlayerId = It->Key;
			const uint16 MissingRawDataPacketID = It->Value.MissingRawDataPacketID;
			auto Deferred = It->Value;
			check(Deferred.Cursor.Started);
            // Divided recovery may already have spent this player's shared lookup allowance.
            // Keep an entirely unattempted request queued until a later tick.
            const int32 PeerWorkRemaining = MaxRecoveryPeerWork - RecoveryPeerWork.FindOrAdd(PlayerId);
            if (PeerWorkRemaining <= 0) continue;
			It.RemoveCurrent();
			int32 RawResentThisDrain = 0;

			UE_LOG(LogTsRepThread, Warning,
				TEXT("[Reliability][Server] DEFERRED EXECUTE: resending for Player=%llu MissingID=%d ReportEnd=%d Next=%d"),
				PlayerId, MissingRawDataPacketID, Deferred.Cursor.End, Deferred.Cursor.Next);

			SIZE_T OutRawDataSize = 0;
			int32 OutRetryCount = 0;
			TSharedPtr<const FTsRepWireSchemaEpoch, ESPMode::ThreadSafe> OutWireSchemaEpoch;
			uint32 OutWireSchemaGeneration = 0;
			EServerRawDataType RawDataType = EServerRawDataType::DataType_None;
			TArray<uint16> MissingPacketIDs_FailedFetching;
			const uint32 MissingPacketCount = Deferred.Cursor.Total;
			// Only fresh reports can advance or clear the no-progress streak. A
			// continuation rechecks the original bounded range without changing it.
			if (TsRepClientFlowControl::ShouldKickForRawGap(GKickOnLargeRawPacketGap, MissingPacketCount, GLargePacketGapThreshold) &&
				ShouldKickObservedLargeRawGap(PlayerId, static_cast<int32>(MissingPacketCount)))
			{
				FPlayerMissingPacketStats& Stats = PlayerMissingPacketStatsMap.FindOrAdd(PlayerId);
				++Stats.MissingEventCount;
				KickClientForLargeRawGap(PlayerId, static_cast<int32>(MissingPacketCount), MissingRawDataPacketID);
				continue;
			}
			TArray<uint16> MissingPacketIDs = GenerateMissingPacketIds(Deferred.Cursor.End, Deferred.Cursor.Next,
				FMath::Min(PeerWorkRemaining, RecoveryWorkRemaining));
			UE_LOG(LogTsRepThread, Warning,
				TEXT("[Reliability][Server] Generated %d missing PacketIDs to resend for Player=%llu (MissingStart=%d, ReportEnd=%d)"),
				MissingPacketIDs.Num(), PlayerId, Deferred.Cursor.Next, Deferred.Cursor.End);
			if (MissingPacketIDs.Num() == 0)
			{
				UE_LOG(LogTsRepThread, Log,
					TEXT("[Reliability][Server] DEFERRED EXECUTE: no missing packets (MissingStart=%d, ReportEnd=%d) for Player=%llu - skipping"),
					Deferred.Cursor.Next, Deferred.Cursor.End, PlayerId);
				continue;
			}

			// The configured limit may have changed since admission.
			if (MissingPacketCount > static_cast<uint32>(FMath::Max(0, GRawDataMissingCountLimitation)))
			{
				FPlayerMissingPacketStats& Stats = PlayerMissingPacketStatsMap.FindOrAdd(PlayerId);
				++Stats.MissingEventCount;
				++Stats.ConnectionResetCount;
				UE_LOG(LogTsRepThread, Error,
					TEXT("[Reliability][Server] *** RESET TRIGGER (deferred): Too many missing PacketIDs %d > limit %d for Player=%llu - resetting connection"),
					MissingPacketCount, GRawDataMissingCountLimitation, PlayerId);
				UE_LOG(LogTsRepThread, Warning, TEXT("%s %s"),
					*ThreadName, *Stats.ToString(PlayerId));
				ResetClientConnection(PlayerId, MissingPacketIDs[0], 0);
				STAT_ADDITION(NumResetClientConnection, 1);
				continue;
			}

			FPlayerMissingPacketStats& ResendStats = PlayerMissingPacketStatsMap.FindOrAdd(PlayerId);
			bool bAnyResentThisCheck = false;
			bool bResetTriggered = false;
			for (uint16 PendingMissingPacketID : MissingPacketIDs)
			{
                int32& PeerWork = RecoveryPeerWork.FindOrAdd(PlayerId);
                if (PeerWork >= MaxRecoveryPeerWork || RecoveryWorkRemaining <= 0) break;
                if (GRawResendPerDrainCap > 0 && RawResentThisDrain >= GRawResendPerDrainCap)
                {
                    STAT_ADDITION(NumRawResendFairnessCaps, 1);
                    break;
                }
                --RecoveryWorkRemaining;
                ++PeerWork;
                Deferred.Cursor.Advance();
				if (TArray<uint8> OutData = FServerBroadcastClientsData::Get().FetchCachedRawData(
						PlayerId, RawDataType, PendingMissingPacketID, OutRawDataSize,
						OutRetryCount, &OutWireSchemaEpoch, &OutWireSchemaGeneration);
					OutData.Num() > 0)
				{
					// Re-validate the per-packet retry limit at execute time. The
					// pre-check is only authoritative for the original request;
					// without this guard, the limit is effectively never enforced
					// once the pre-check passes (the deferred path just keeps
					// bumping RetryCount without re-checking it).
					if (OutRetryCount + 1 > GRawDataMissingRetryCountLimitation)
					{
						++ResendStats.MissingEventCount;
						++ResendStats.ConnectionResetCount;
						UE_LOG(LogTsRepThread, Error,
							TEXT("[Reliability][Server] *** RESET TRIGGER (deferred): PacketID=%d for Player=%llu exceeded retry limit (RetryCount=%d > limit=%d) - resetting connection"),
							PendingMissingPacketID, PlayerId, OutRetryCount + 1, GRawDataMissingRetryCountLimitation);
						UE_LOG(LogTsRepThread, Warning, TEXT("%s %s"),
							*ThreadName, *ResendStats.ToString(PlayerId));
						ResetClientConnection(PlayerId, PendingMissingPacketID, OutRetryCount + 1);
						STAT_ADDITION(NumResetClientConnection, 1);
						bResetTriggered = true;
						break;
					}
					const uint64 EndpointGeneration =
						FServerBroadcastClientsData::Get().GetEndpointGeneration(PlayerId);
					const uint64 PrimarySessionToken =
						FServerBroadcastClientsData::Get().GetPrimarySessionToken(PlayerId);
					if (!FTsRep::Thread()[ERepFun_Main]->EnqueueClientSend(
							PlayerId,
							RawDataType,
							OutData.GetData(),
							OutRawDataSize,
							kMissingPacketResendPriority,
							OutRetryCount + 1,
							/*bIsResend=*/true,
							/*OriginalPacketID=*/PendingMissingPacketID,
							EndpointGeneration,
							PrimarySessionToken,
							OutWireSchemaEpoch,
							OutWireSchemaGeneration)) { continue; }
// Update cached RetryCount so the per-packet retry limit increases correctly in later pre-checks.
					FServerBroadcastClientsData::Get().UpdateCachedRawDataRetryCount(PlayerId, PendingMissingPacketID, OutRetryCount + 1);
					MaxRetryCountThisDrain = FMath::Max(MaxRetryCountThisDrain, static_cast<uint32>(OutRetryCount + 1));
					// Only record the resend into the bandwidth profile when the Bandwidth Viewer
					// stream (bit2) is enabled; otherwise the record is discarded at WS broadcast
					// time anyway, so skip the push/serialize/queue work.
					if (FTsRep::Cache().bIsNetProfileEnabled && FTsRep::Cache().bBandwidthRecordsStreamEnabled)
					{
						PushCommonPendingDataWith6Params(D_BandwidthData, EServerRawDataType::DataType_MissingPacketID, static_cast<SIZE_T>(0), static_cast<OBJECT_UNIQUE_TYPE>(0), PlayerId, FString::Printf(TEXT("PacketID:%u, Size:%zu"), PendingMissingPacketID, OutRawDataSize), FString::Printf(TEXT("%s, %s"), *ThreadName, *UEnum::GetValueAsString(RawDataType)), ERepFun_Profile);
					}
					STAT_ADDITION(NumPendingResentRawData, 1);
					++ResendStats.ResentPacketCount;
					bAnyResentThisCheck = true;
					++RawResentThisDrain;
					if (bRelCostProfileRawDrain)
					{
						// [ReliabilityCostProfile] Count only SUCCESSFUL resends, matching what the
						// fairness cap counts, so per-op cost divides by the same denominator.
						++RelOpsRawResendThisTick;
					}
					// Per-packet: downgraded Warning -> Verbose (floods under heavy loss; count is in
					// STAT NumPendingResentRawData). Re-enable with -logTsRepThread=Verbose.
					UE_LOG(LogTsRepThread, Verbose,
						TEXT("[Reliability][Server] >>> RESENDING PacketID=%d to Player=%llu | Type=%s DataSize=%zu RetryCount=%d/%d Priority=%d"),
						PendingMissingPacketID, PlayerId,
						*UEnum::GetValueAsString(RawDataType),
						OutRawDataSize, OutRetryCount + 1, GRawDataMissingRetryCountLimitation,
						kMissingPacketResendPriority);
				}
				else
				{
					STAT_ADDITION(NumResendFetchFailed, 1);
					// Per-packet: downgraded Error -> Verbose (floods under heavy loss; count is in
					// STAT NumResendFetchFailed). Re-enable with -logTsRepThread=Verbose.
					UE_LOG(LogTsRepThread, Verbose,
						TEXT("[Reliability][Server] FETCH FAILED: PacketID=%d not found in cache for Player=%llu (already evicted or never cached)"),
						PendingMissingPacketID, PlayerId);
					MissingPacketIDs_FailedFetching.Add(PendingMissingPacketID);
				}
			}
			if (bResetTriggered)
			{
				// Connection is being reset; skip any further bookkeeping for this entry.
				continue;
			}
            if (Deferred.Cursor.Remaining > 0)
            {
                // Continue a finite snapshot at the first unattempted ID, paced by the request delay.
                Deferred.ExecuteAtTime = CurrentTime + FMath::Max(0.001, static_cast<double>(GRawMissingResendDelay));
                Continuations.Emplace(PlayerId, Deferred);
                STAT_ADDITION(NumRawResendReDeferred, static_cast<uint64>(Deferred.Cursor.Remaining));
            }
			if (bAnyResentThisCheck)
			{
				++ResendStats.MissingEventCount;
				UE_LOG(LogTsRepThread, Log, TEXT("%s %s"), *ThreadName, *ResendStats.ToString(PlayerId));
			}
			if (MissingPacketIDs_FailedFetching.Num() > 0)
			{
				FString ErrorStr;
				for (int32 i = 0; i < MissingPacketIDs_FailedFetching.Num(); ++i)
				{
					if (i > 0) ErrorStr += TEXT(", ");
					ErrorStr += FString::FromInt(MissingPacketIDs_FailedFetching[i]);
				}
				UE_LOG(LogTsRepThread, Warning, TEXT("%s [RawData] PacketID[%d] for Player[%llu] is Missing, Failed Fetching: %s."),
					*ThreadName, MissingRawDataPacketID, PlayerId, *ErrorStr);
			}
		}
		for (auto& Entry : Continuations) DeferredRawResendMap.Add(Entry.Key, MoveTemp(Entry.Value));
		// Always emit, including zero, so dashboard doesn't keep a stale non-zero peak.
		STAT_SET_VALUE(MaxResendRetryCountSeen, MaxRetryCountThisDrain);
	}
	}

	// Cached PlayerId that just sent something.
	TSet<PLAYER_UNIQUE_TYPE> DidSentMsgPlayerList;
	// Cached to Merge together.
	TMap<PLAYER_UNIQUE_TYPE, TArray<FServerSideData*>> PendingToSendToClients;
	{
		CONDITIONAL_SCOPE_CYCLE_COUNTER(
			STAT_TsRepThread_SendingDataHandshakeDrain,
			bCollectSendingDataProfile);

		if (!PendingToSendWhenFinishHandshake.IsEmpty())
		for (PLAYER_UNIQUE_TYPE OutPlayerUniqueId : FServerBroadcastClientsData::Get().GetKeys())
		{
            if (PendingItemsRemaining <= 0 || PendingBytesRemaining <= 0) break;
            if (const auto* Waiting = PendingToSendWhenFinishHandshake.Find(OutPlayerUniqueId))
            {
                if (!Waiting->IsEmpty() && TsRepClientFlowControl::IsExpired((*Waiting)[0]->AddedTimeSeconds,
                    FPlatformTime::Seconds(), SendQueueLimits.MaxAgeSeconds))
                {
                    ReportClientSendOverflow(OutPlayerUniqueId, (*Waiting)[0]->EndpointGeneration, (*Waiting)[0]->PrimarySessionToken);
                    continue;
                }
            }
			if (FServerBroadcastClientsData::Get().IsValid(OutPlayerUniqueId))
			{
				// Use Find (read-only), not FindOrAdd: FindOrAdd would insert an empty TArray for EVERY
				// valid player every tick, so the map would accumulate one entry per connected player and
				// re-hash every tick even when nothing was deferred. Only drain when there is actually
				// pending data; Remove the entry once emptied so the map stays tight.
				if (TArray<FServerSideData*>* DataListPtr = PendingToSendWhenFinishHandshake.Find(OutPlayerUniqueId))
				{
					auto& DataList = *DataListPtr;
					int32 HandshakeDrained = 0;
					for (auto* PendingData : DataList)
					{
                        if (PendingItemsRemaining <= 0 || PendingBytesRemaining <= 0 || HandshakeItemsRemaining <= 0 || HandshakeDrained >= 64) break;
                        ++HandshakeDrained;
                        --HandshakeItemsRemaining;
                        --PendingItemsRemaining;
                        PendingBytesRemaining -= PendingData->DataSize;
                        if (TsRepClientFlowControl::IsExpired(PendingData->AddedTimeSeconds, FPlatformTime::Seconds(), SendQueueLimits.MaxAgeSeconds))
                        {
                            ReportClientSendOverflow(PendingData->ToPlayerId, PendingData->EndpointGeneration, PendingData->PrimarySessionToken);
                            delete PendingData;
                            continue;
                        }
						if (bCollectSendingDataProfile)
						{
							++ProfHandshakeItemsDrained;
						}
						if (PendingData->ToPlayerId == REPLAY_CLIENT_UNIQUE_ID ||
							FTsRep::Cache().IsEndpointRouteActive(
								PendingData->ToPlayerId,
								PendingData->EndpointGeneration,
								PendingData->PrimarySessionToken))
						{
							FServerSideData* ReadyData = TsRepSendingDataPolicy::PromoteToReadyBatch(
								PendingData, bTransferReadyOwnership);
							PendingToSendToClients.FindOrAdd(ReadyData->ToPlayerId).Add(ReadyData);
							if (bCollectSendingDataProfile)
							{
								++ProfHandshakeReady;
								ProfReadyBatchPayloadBytes += ReadyData->DataSize;
								if (bTransferReadyOwnership)
								{
									++ProfReadyOwnershipTransferred;
								}
								else
								{
									++ProfReadyLegacyCloned;
								}
							}
						}
						else if (bCollectSendingDataProfile)
						{
							++ProfHandshakeRouteStaleDrops;
						}
						delete PendingData;
					}
					DataList.RemoveAt(0, HandshakeDrained, EAllowShrinking::No);
					if (DataList.IsEmpty()) PendingToSendWhenFinishHandshake.Remove(OutPlayerUniqueId);
				}
			}
		}
	}
	{
		CONDITIONAL_SCOPE_CYCLE_COUNTER(
			STAT_TsRepThread_SendingDataPendingDrain,
			bCollectSendingDataProfile);

		decltype(PendingToSentDataList)::FDelivery Deliveries[32];
		int32 NextDelivery = 0;
		int32 NumDeliveries = 0;
		while (PendingItemsRemaining > 0 && PendingBytesRemaining > 0)
		{
		if (NextDelivery == NumDeliveries)
		{
			NumDeliveries = static_cast<int32>(PendingToSentDataList.PopBatch(Deliveries,
				FMath::Min<int32>(UE_ARRAY_COUNT(Deliveries), PendingItemsRemaining), PendingBytesRemaining));
			if (NumDeliveries == 0) break;
			NextDelivery = 0;
		}
		const auto& Delivery = Deliveries[NextDelivery++];
		FServerSideData* PendingData = Delivery.Data;
		const bool bExpired = TsRepClientFlowControl::IsExpired(
			Delivery.Added, FPlatformTime::Seconds(), SendQueueLimits.MaxAgeSeconds);
        --PendingItemsRemaining;
        PendingBytesRemaining -= PendingData->DataSize;
        if (bExpired)
        {
            if (PendingData->ReplayRecord) FailReplayRecording(PendingData->ReplayRecord->State);
            else ReportClientSendOverflow(PendingData->ToPlayerId, PendingData->EndpointGeneration, PendingData->PrimarySessionToken);
            delete PendingData;
            continue;
        }
		if (bCollectSendingDataProfile)
		{
			++ProfPendingItemsPopped;
			ProfPendingPayloadBytesPopped += PendingData->DataSize;
		}
		if (PendingData->ToPlayerId != REPLAY_CLIENT_UNIQUE_ID &&
			!FTsRep::Cache().IsEndpointRouteActive(
				PendingData->ToPlayerId,
				PendingData->EndpointGeneration,
				PendingData->PrimarySessionToken))
		{
			if (bCollectSendingDataProfile)
			{
				++ProfPendingRouteStaleDrops;
			}
			delete PendingData;
			continue;
		}
        if (PendingData->ToPlayerId == REPLAY_CLIENT_UNIQUE_ID &&
            (!PendingData->ReplayRecord ||
             PendingData->ReplayRecord->State != FServerBroadcastClientsData::Get().GetReplayRecording() ||
             !PendingData->ReplayRecord->State->IsRecording()))
        {
            if (PendingData->ReplayRecord) FailReplayRecording(PendingData->ReplayRecord->State);
            delete PendingData;
            continue;
        }
		const auto* Recipient = FServerBroadcastClientsData::Get().ServerBroadcastClients.Find(PendingData->ToPlayerId);
		if (!Recipient)
		{
			const PLAYER_UNIQUE_TYPE ToPlayerId = PendingData->ToPlayerId;
			if (RecentlyDisconnectClientConnections.Contains(ToPlayerId))
			{
				if (bCollectSendingDataProfile)
				{
					++ProfPendingKnownDisconnectDrops;
				}
				// Expected post-disconnect discard: this player is known to be gone from Main, but a
				// producer on another rep thread whose per-thread FServerBroadcastClientsData still
				// holds the ghost entry (Add/Remove async commands reordered/delayed under load) is
				// still pushing into Main's PendingToSentDataList. Verbose only — this path is normal,
				// just expensive, so we heal it once (below) instead of logging per packet.
				UE_LOG(LogTsRepThread, Verbose, TEXT("%s Found no Client socket[%llu] on the Server (post-disconnect). Discarding %zu Bytes Data."),
					*ThreadName, ToPlayerId, PendingData->DataSize);

				// Self-heal the per-thread desync: re-broadcast the same idempotent Destroy that
				// RemoveClientPlayer already issued. The tier/obj-player thread still holding this
				// player will drop the stale entry and stop producing for it. Safe because membership
				// in RecentlyDisconnectClientConnections is cleared on re-add, so "still here" means no
				// successful reconnect occurred. One-shot per disconnect via NoSocketResyncDispatched so
				// straggler packets don't re-issue the command every tick.
				if (!NoSocketResyncDispatched.Contains(ToPlayerId))
				{
					NoSocketResyncDispatched.Add(ToPlayerId);
					FTsRepEndpointLifecycleState LifecycleState;
					if (FTsRep::Cache().GetEndpointLifecycleState(
							ToPlayerId, LifecycleState) &&
						!LifecycleState.bRouteActive)
					{
						PUSH_3_PARAMS_ALL_THREADS(
							C_ServerBroadcastClientsRemove,
							ToPlayerId,
							LifecycleState.Generation,
							LifecycleState.PrimarySessionToken);
						UE_LOG(LogTsRepThread, Log, TEXT("%s Found no Client socket[%llu] (post-disconnect): re-broadcast generation-scoped C_ServerBroadcastClientsRemove to heal per-thread desync."),
							*ThreadName, ToPlayerId);
					}
				}
			}
			else
			{
				if (bCollectSendingDataProfile)
				{
					++ProfPendingUnexpectedNoSocketDrops;
				}
				// Genuinely unexpected: player is neither in Main's map nor known-disconnected. Throttle
				// the Error to once per interval per player so a runaway producer can't flood the log.
				bool bLogThis = true;
				if (GNoClientSocketErrorThrottleInterval > 0.0f)
				{
					const double CurrentTime = FPlatformTime::Seconds();
					if (const double* LastLogTime = CachedPlayerNoSocketErrorLastLog.Find(ToPlayerId))
					{
						if (CurrentTime - *LastLogTime < static_cast<double>(GNoClientSocketErrorThrottleInterval))
						{
							bLogThis = false;
						}
					}
					if (bLogThis)
					{
						CachedPlayerNoSocketErrorLastLog.Add(ToPlayerId, CurrentTime);
					}
				}
				if (bLogThis)
				{
					UE_LOG(LogTsRepThread, Error, TEXT("%s Found no Client socket[%llu] on the Server. Failed to broadcast %zu Bytes Data, will discard this Data."),
						*ThreadName, ToPlayerId, PendingData->DataSize);
				}
			}
			delete PendingData;
			continue;
		}
        const auto* HandshakeBacklog = PendingToSendWhenFinishHandshake.Find(PendingData->ToPlayerId);
        // The record's route already passed IsEndpointRouteActive above. Match
        // Main's own handshake to that exact route without taking the lifecycle
        // locks twice. ServerSend still checks the route before transmission.
        const bool bReady = PendingData->ToPlayerId == REPLAY_CLIENT_UNIQUE_ID ||
            Recipient->Get().IsReadyForValidatedRoute(PendingData->EndpointGeneration, PendingData->PrimarySessionToken);
        if (TsRepClientFlowControl::MustWaitForHandshake(
            bReady,
            HandshakeBacklog && !HandshakeBacklog->IsEmpty()))
		{
			if (bCollectSendingDataProfile)
			{
				++ProfPendingHandshakeDeferredAttempts;
			}
            // Preserve FIFO across the partially drained handshake backlog and fresh traffic.
            PushDataAfterHandshakeFinish(PendingData);
		}
		else
		{
			FServerSideData* ReadyData = TsRepSendingDataPolicy::PromoteToReadyBatch(
				PendingData, bTransferReadyOwnership);
			PendingToSendToClients.FindOrAdd(ReadyData->ToPlayerId).Add(ReadyData);
			if (bCollectSendingDataProfile)
			{
				++ProfPendingReady;
				ProfReadyBatchPayloadBytes += ReadyData->DataSize;
				if (bTransferReadyOwnership)
				{
					++ProfReadyOwnershipTransferred;
				}
				else
				{
					++ProfReadyLegacyCloned;
				}
			}
		}
		delete PendingData;
		}
	}
	// GeneratePacketId is authoritative on this Main replication thread. Keep only the last fresh
	// id per player for this tick, then publish the diagnostic game-thread mirror in one task.
	TArray<FTsRepPacketIdMirrorUpdate> PacketIdMirrorBatch;
	PacketIdMirrorBatch.Reserve(PendingToSendToClients.Num());
	int32 FreshPacketIdsThisTick = 0;
	{
		CONDITIONAL_SCOPE_CYCLE_COUNTER(
			STAT_TsRepThread_SendingDataPlayerBatchSend,
			bCollectSendingDataProfile);

		for (auto& Item : PendingToSendToClients)
		{
			if (bCollectSendingDataProfile)
			{
				++ProfPlayerBatches;
				ProfReadyBatchItems += Item.Value.Num();
			}
			PLAYER_UNIQUE_TYPE ToPlayerUniqueId = Item.Key;
			if (!Ensure(FServerBroadcastClientsData::Get().Contains(ToPlayerUniqueId)))
			{
				continue;
			}
			TArray<FServerSideData*> LegacyPendingToSentToPlayerDataList;
			TArray<FServerSideData*>& PendingToSentToPlayerDataList =
				TsRepSendingDataPolicy::SelectBatchForSort(
					Item.Value,
					LegacyPendingToSentToPlayerDataList,
					bTransferReadyOwnership);
			// Sort based on priority, then by ready time within the priority.
			TsRepSendingDataPolicy::SortReadyBatch(PendingToSentToPlayerDataList);
		TsRepSendingDataPolicy::FMergeBudget MergeBudget;
		int32 DataStartIndex = 0;
		FString DebugStr;
		TOptional<FTsRepPacketIdMirrorUpdate> LastPacketIdMirrorUpdate;
		// Use for Replay Client.
		for (int32 i = 0;i < PendingToSentToPlayerDataList.Num(); ++i)
		{
			int32 CurrentPriority = PendingToSentToPlayerDataList[i]->Priority;
            // Replay never merges: retain the admission lease until this exact record is sent.
            const auto ReplayRecord = PendingToSentToPlayerDataList[i]->ReplayRecord;

			const FServerSideData* CurrentItem = PendingToSentToPlayerDataList[i];
			MergeBudget.Add(CurrentItem->DataSize, FTsRepUtils::IsReliableType(CurrentItem->RawDataType));

			// Replay Client Do not Need to Merge.
			if (GIsPacketMergingEnabled && ToPlayerUniqueId != REPLAY_CLIENT_UNIQUE_ID)
			{
				if (i + 1 < PendingToSentToPlayerDataList.Num() && // Next Round Exists
					MergeBudget.CanAppend(PendingToSentToPlayerDataList[i + 1]->DataSize,
						FTsRepUtils::IsReliableType(PendingToSentToPlayerDataList[i + 1]->RawDataType),
						TS_REP_MAX_BUFFER_SIZE) &&
					PendingToSentToPlayerDataList[i + 1]->Priority == CurrentPriority && // And the Next Round has the same Priority.
					PendingToSentToPlayerDataList[i + 1]->EndpointGeneration ==
						PendingToSentToPlayerDataList[i]->EndpointGeneration &&
					PendingToSentToPlayerDataList[i + 1]->PrimarySessionToken ==
						PendingToSentToPlayerDataList[i]->PrimarySessionToken
					)
				{
					// To Next Round.
					continue;
				}
			}

			// Send Immediately.
			FTsRepWriter_BunchData MergeWriter;
			if (MergeBudget.WireBytes <= MAX_uint16) MergeWriter.Reserve(MergeBudget.WireBytes);
			// Classify the whole carrier before assigning any raw IDs. A single
			// oversized item uses divided reliability. Resends keep their original ID.
			const bool bIsFullPacket = IsFullPacket(MergeBudget.WireBytes, ToPlayerUniqueId);
			MergeBudget = {};
#if UE_BUILD_DEVELOPMENT
			bool bContainsObjectProperty = false;
			bool bContainsRPC = false;
#endif
			bool bHasReliableBunch = false;
			bool bHasFreshRawId = false;
            bool bHasRecoveryBunch = false;
			const uint64 SendEndpointGeneration =
				PendingToSentToPlayerDataList[DataStartIndex]->EndpointGeneration;
			const uint64 SendPrimarySessionToken =
				PendingToSentToPlayerDataList[DataStartIndex]->PrimarySessionToken;
			for (int32 j = DataStartIndex; j <= i; ++j)
			{
				const auto* PendingData = PendingToSentToPlayerDataList[j];
                bHasRecoveryBunch |= PendingData->bIsResend;
				if (!PendingData->IsWireSchemaCurrent())
				{
					// AddNetType advanced after these bytes were framed. Do not assign a reliability
					// packet id or send/cache a payload whose envelope describes the previous layout.
					delete PendingData;
					continue;
				}
				EServerRawDataType LastRawDataType = PendingData->RawDataType;
				if (!bHasReliableBunch &&
					FTsRepUtils::IsReliableType(LastRawDataType))
				{
					// Marked As Reliable,
					// maybe used later in the Divided-Packet Sending.
					bHasReliableBunch = true;
				}

				// The BunchDataSize field on the wire is uint16 (see SerializeBunchHeader).
				// A single bunch whose payload exceeds 0xFFFF cannot be represented:
				// SerializeBunchHeader would silently narrow DataSize (SIZE_T->uint16) and
				// truncate the size field, while CopyFrom below still writes the full payload
				// — the client would read the truncated size, Jump() short, and parse the
				// rest of the payload as a bogus next bunch header, desyncing the stream.
				// The divided-packet mechanism can carry a >64KB *aggregated* buffer (many
				// bunches merged), but each individual bunch is still capped at 64KB by this
				// header field, so an oversize single bunch is dropped here rather than
				// emitted as a corrupt header. For reliable bunches the client will detect
				// the missing PacketId and request a resend; if the payload is genuinely
				// >64KB the resend keeps failing and the connection resets — a loud failure
				// preferable to silent stream corruption.
				if (!EnsureMsgf(PendingData->DataSize <= 0xFFFF,
					TEXT("Single bunch payload %llu bytes exceeds uint16 BunchDataSize max (65535) for Player=%llu Type=%s — dropping to avoid stream desync"),
					(uint64)PendingData->DataSize, ToPlayerUniqueId, *UEnum::GetValueAsString(LastRawDataType)))
				{
					delete PendingData;
					continue;
				}

				uint16 BunchPacketId = 0;
				if (PendingData->bIsResend && PendingData->OriginalPacketID > 0)
				{
					// A raw resend must retain its original reliability ID even when the merged
					// response crosses the datagram limit and is carried by divided fragments.
					BunchPacketId = PendingData->OriginalPacketID;
					MergeWriter.SerializeBunchHeader(PendingData->RawDataType, PendingData->DataSize, BunchPacketId);
					// Per-packet: downgraded Warning -> Verbose. This was the dominant log-flood
					// source (275k+ lines / 14min under heavy loss -- one line per resent packet
					// in the send-merge loop). Re-enable with -logTsRepThread=Verbose.
					UE_LOG(LogTsRepThread, Verbose,
						TEXT("[Reliability][Server][Resend] Sending resend packet with ORIGINAL PacketID=%d (not generating new ID) for Player=%llu | Type=%s DataSize=%zu RetryCount=%d DividedCarrier=%s"),
						BunchPacketId, ToPlayerUniqueId, *UEnum::GetValueAsString(PendingData->RawDataType), PendingData->DataSize, PendingData->RetryCount,
						bIsFullPacket ? TEXT("NO") : TEXT("YES"));
				}
				else if (bIsFullPacket)
				{
					MergeWriter.SerializeBunchHeader(PendingData->RawDataType, PendingData->DataSize, ToPlayerUniqueId, BunchPacketId);
				}
				else
				{
					// It's Divided-Packet, no need to generate BunchPacketId.
					MergeWriter.SerializeBunchHeader(PendingData->RawDataType, PendingData->DataSize);
				}
				// Actual Data.
				MergeWriter.CopyFrom(PendingData->Data, PendingData->DataSize);

				if (FTsRepPacketIdMirror::ShouldPublishFreshPacketId(
					ToPlayerUniqueId, BunchPacketId, PendingData->bIsResend))
				{
					++FreshPacketIdsThisTick;
					FTsRepPacketIdMirrorUpdate MirrorUpdate;
					MirrorUpdate.PlayerUniqueId = ToPlayerUniqueId;
					MirrorUpdate.PacketId = BunchPacketId;
					MirrorUpdate.EndpointGeneration = PendingData->EndpointGeneration;
					MirrorUpdate.PrimarySessionToken = PendingData->PrimarySessionToken;
					LastPacketIdMirrorUpdate = MirrorUpdate;
				}

				// Cache for Later send again (maybe).
				// Do not cache a resend again; keep the original cached data intact.
				if (BunchPacketId > 0 && !PendingData->bIsResend)
				{
					bHasFreshRawId |= ToPlayerUniqueId != REPLAY_CLIENT_UNIQUE_ID;
					if (IsTriggerEnabled(ERepFun_Connections))
					{
						FServerBroadcastClientsData::Get().AddCachedRawData(
							ToPlayerUniqueId,
							PendingData->RawDataType,
							BunchPacketId,
							PendingData->Data,
							PendingData->DataSize,
							PendingData->Priority,
							PendingData->RetryCount,
							PendingData->WireSchemaEpoch,
							PendingData->WireSchemaGeneration);
						// NumCachedRawData is sampled once per tick in ServerTickClientSockets instead of
						// here: GetCachedRawDataCount() walks every client, so per-packet sampling made it
						// O(clients^2) per tick on the Main rep thread.
// Count one packet for the player after assigning BunchPacketId and sending it successfully.
						++PlayerMissingPacketStatsMap.FindOrAdd(ToPlayerUniqueId).TotalPacketsSent;
// Record the last send time to filter missing-packet reports that arrive too early.
						PlayerLastPacketSentTimeMap.FindOrAdd(ToPlayerUniqueId) = FPlatformTime::Seconds();
						// Stats.
						STAT_SET_VALUE(ResendRatioPercent, static_cast<uint8>(PlayerMissingPacketStatsMap[ToPlayerUniqueId].GetResendRatio() * 255.f));
					}
					if (LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID(ToPlayerUniqueId))
					{
						UE_LOG(LogTsRepThread, Log, TEXT("%s Pending to Send BunchPacketId[%d] RawDataType[%s] DataSize[%zu]"),
							*ThreadName, BunchPacketId, *UEnum::GetValueAsString(PendingData->RawDataType), PendingData->DataSize)
					}
				}

				// Debug
				// Per-bunch detail for the Step.3 send log below. The guard must match that log's
				// guard exactly (LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID only): it previously also
				// built the string when GIsTsRepThreadStatEnabled was set, but nothing reads
				// DebugStr in that case, so with stats on and player-debug off every merged bunch
				// paid for a Printf + append that was then discarded. The payload reader that used
				// to be constructed here was never referenced at all.
				if (LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID(ToPlayerUniqueId))
				{
					DebugStr.Append(FString::Printf(TEXT("\n    -- Index[%d], RawPacketID[%d], RawType[%s], DataSize[%zu] "),
						j, BunchPacketId, *UEnum::GetValueAsString(LastRawDataType),  PendingData->DataSize));
				}
				// Debug End

				// Stat.
				STAT_ADDITION(NumBunches, 1)

#if UE_BUILD_DEVELOPMENT
				// Only count bunches committed to this packet, after schema/size checks.
				bContainsObjectProperty |= LastRawDataType >= EServerRawDataType::DataType_ObjSpecify &&
					LastRawDataType <= EServerRawDataType::DataType_ObjSpecify2B_Reliable;
#endif
				if (FServerRawDataTypeHelper_IsRPC(LastRawDataType))
				{
#if UE_BUILD_DEVELOPMENT
					bContainsRPC = true;
#endif
					STAT_ADDITION(SentRPCBytes, PendingData->DataSize)
					STAT_ADDITION(SentRPCCount, 1)
				}

				delete PendingData;
			}

			if (MergeWriter.GetDataSize() == 0)
			{
				DataStartIndex = i + 1;
				continue;
			}

			// Prioritize before assigning IDs. After assignment, keep the raw
			// stream in one router FIFO so later properties cannot overtake RPCs.
			const uint8 RoutePriority = bHasFreshRawId ? HIGH_PRIORITY : CurrentPriority;
			const int32 BunchesSent = ServerSend(
				ToPlayerUniqueId,
				bHasReliableBunch,
				bHasRecoveryBunch ? TsRepClientFlowControl::RecoveryPriority(RoutePriority) : RoutePriority,
				MergeWriter.GetData(),
				MergeWriter.GetDataSize(),
				SendEndpointGeneration,
				SendPrimarySessionToken);
            if (ReplayRecord)
            {
                if (BunchesSent <= 0) FailReplayRecording(ReplayRecord->State);
                ReplayRecord->Complete(BunchesSent > 0);
            }
            if (BunchesSent > 0)
			{
#if UE_BUILD_DEVELOPMENT
				if (bContainsObjectProperty) TraceWorkerPath(EWorkerTracePath::PropertySent, ToPlayerUniqueId);
				if (bContainsRPC) TraceWorkerPath(EWorkerTracePath::RpcSent, ToPlayerUniqueId);
#endif
				// Keep the Client Alive.
				DidSentMsgPlayerList.Add(ToPlayerUniqueId);
				if (LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID(ToPlayerUniqueId) && BunchesSent > 0)
				{
					UE_LOG(LogTsRepThread, Log, TEXT("%s [ -- Step.3 -- ] Sent[%d] bunches (DataSize: %zu) to Player[%llu].%s"),
						*ThreadName, BunchesSent, MergeWriter.GetDataSize(), ToPlayerUniqueId, *DebugStr);
				}
				DebugStr.Empty();
				// Stat.
				if (ToPlayerUniqueId == REPLAY_CLIENT_UNIQUE_ID)
				{
					STAT_ADDITION(ReplayPacketsCount, 1)
				}
			}
			else
			{
				const bool bNetLagActive = DebugExecMap.Contains(EServerExecCmdType::Exec_NetLag) &&
					DebugExecMap[EServerExecCmdType::Exec_NetLag].NumberValue > 0.0f;
				if (!bNetLagActive)
				{
					UE_LOG(LogTsRepThread, Error, TEXT("%s Failed to Send Data to Player[%llu(%s)]."),
						ANSI_TO_TCHAR(__FUNCTION__),
						ToPlayerUniqueId, *FTsRepUtils::GetIPAndPortFromUniqueNumber(ToPlayerUniqueId));
				}
			}
			// Start with next round.
			DataStartIndex = i + 1;
		}
		if (LastPacketIdMirrorUpdate.IsSet())
		{
			FTsRepPacketIdMirrorUpdate& Update = LastPacketIdMirrorUpdate.GetValue();
			Update.Serial = FTsRepPacketIdMirror::AllocateSerial();
			Update.Epoch = FTsRepPacketIdMirror::GetEpoch();
			PacketIdMirrorBatch.Add(Update);
		}
	}
	}
	{
		CONDITIONAL_SCOPE_CYCLE_COUNTER(
			STAT_TsRepThread_SendingDataPostSend,
			bCollectSendingDataProfile);

	if (PacketIdMirrorBatch.Num() > 0)
	{
		const int32 PublishedPlayerCount = PacketIdMirrorBatch.Num();
		const int32 CoalescedIdCount = FreshPacketIdsThisTick - PublishedPlayerCount;
		checkSlow(CoalescedIdCount >= 0);
		INC_DWORD_STAT_BY(STAT_TsRepThread_PacketIdMirrorFreshIds, FreshPacketIdsThisTick);
		INC_DWORD_STAT_BY(STAT_TsRepThread_PacketIdMirrorPlayersPublished, PublishedPlayerCount);
		INC_DWORD_STAT_BY(STAT_TsRepThread_PacketIdMirrorIdsCoalesced, CoalescedIdCount);
		INC_DWORD_STAT(STAT_TsRepThread_PacketIdMirrorBatchTasks);
		AsyncTask(ENamedThreads::GameThread,
			[Updates = MoveTemp(PacketIdMirrorBatch)]() mutable
			{
				FTsRep::Instance().ApplyPacketIdMirrorBatchInGameThread(MoveTemp(Updates));
			});
	}

	if (FPlatformTime::Seconds() - ServerLastSentHeartBeatTime > GServerSendHeartBeatTimeDelta)
	{
		for (const auto& PlayerItr : FServerBroadcastClientsData::Get().ServerBroadcastClients)
		{
			if (const PLAYER_UNIQUE_TYPE PlayerUniqueId = PlayerItr.Key;
				PlayerItr.Value->IsValid() &&
				!DidSentMsgPlayerList.Contains(PlayerUniqueId) &&
				PlayerUniqueId != REPLAY_CLIENT_UNIQUE_ID)
			{
				// Send Heart Beat.
				ServerSendHeartBeat(PlayerUniqueId);
			}
		}
	}

	if (!DidSentMsgPlayerList.IsEmpty())
	{
		if (FTsRepRouterRunnable* Router = FTsRepRouter::GetTsRouterThread())
		{
			Router->WakeForClientSends();
		}
	}

	// Per-player → global aggregate for the dashboard.
	// Runs on the Connection thread (same thread that owns PlayerMissingPacketStatsMap),
	// then STAT_SET_VALUE hands the result to the Profile thread via the queue.
	// Cost: O(NumPlayers) every tick — comfortable up to a few thousand players.
	if (GIsTsRepThreadStatEnabled && PlayerMissingPacketStatsMap.Num() > 0)
	{
		uint64 TotalSentSum = 0;
		uint64 TotalResentSum = 0;
		for (const auto& Pair : PlayerMissingPacketStatsMap)
		{
			TotalSentSum   += Pair.Value.TotalPacketsSent;
			TotalResentSum += Pair.Value.ResentPacketCount;
		}
		if (TotalSentSum > 0)
		{
			const uint64 PercentRaw = (TotalResentSum * 100ull) / TotalSentSum;
			const uint8 PercentClamped = static_cast<uint8>(FMath::Min<uint64>(PercentRaw, 100));
			STAT_SET_VALUE(AggregateResendRatioPercent, PercentClamped);
		}
	}

	// Emit the combined deferred-queue age (max across both raw and divided drains) exactly once.
	// We always emit, even when 0, so the dashboard sees the queue draining instead of a stuck
	// stale value from a previous tick.
	STAT_SET_VALUE(MaxDeferredRawResendAgeMs, MaxCombinedDeferredAgeMsThisTick);
	}

	if (bCollectSendingDataProfile)
	{
		// Exact source/disposition funnels. HandshakeDeferredAttempts is intentionally an attempt
		// disposition: PushDataAfterHandshakeFinish can deduplicate or replace a capped snapshot, but
		// it consumes this popped original in every case, so the pending-source equation still closes.
		const uint64 PendingDispositions =
			ProfPendingRouteStaleDrops +
			ProfPendingKnownDisconnectDrops +
			ProfPendingUnexpectedNoSocketDrops +
			ProfPendingHandshakeDeferredAttempts +
			ProfPendingReady;
		const uint64 HandshakeDispositions =
			ProfHandshakeRouteStaleDrops + ProfHandshakeReady;
		const uint64 ReadyFromSources = ProfPendingReady + ProfHandshakeReady;
		const uint64 ReadyByOwnership =
			ProfReadyLegacyCloned + ProfReadyOwnershipTransferred;
		checkSlow(ProfPendingItemsPopped == PendingDispositions);
		checkSlow(ProfHandshakeItemsDrained == HandshakeDispositions);
		checkSlow(ProfReadyBatchItems == ReadyFromSources);
		checkSlow(ProfReadyBatchItems == ReadyByOwnership);

		INC_DWORD_STAT_BY(STAT_TsRepThread_SendingDataPendingItemsPopped, ProfPendingItemsPopped);
		INC_DWORD_STAT_BY(STAT_TsRepThread_SendingDataPendingPayloadBytesPopped, ProfPendingPayloadBytesPopped);
		INC_DWORD_STAT_BY(STAT_TsRepThread_SendingDataPendingRouteStaleDrops, ProfPendingRouteStaleDrops);
		INC_DWORD_STAT_BY(STAT_TsRepThread_SendingDataPendingKnownDisconnectDrops, ProfPendingKnownDisconnectDrops);
		INC_DWORD_STAT_BY(STAT_TsRepThread_SendingDataPendingUnexpectedNoSocketDrops, ProfPendingUnexpectedNoSocketDrops);
		INC_DWORD_STAT_BY(STAT_TsRepThread_SendingDataPendingHandshakeDeferredAttempts, ProfPendingHandshakeDeferredAttempts);
		INC_DWORD_STAT_BY(STAT_TsRepThread_SendingDataPendingReady, ProfPendingReady);
		INC_DWORD_STAT_BY(STAT_TsRepThread_SendingDataHandshakeItemsDrained, ProfHandshakeItemsDrained);
		INC_DWORD_STAT_BY(STAT_TsRepThread_SendingDataHandshakeRouteStaleDrops, ProfHandshakeRouteStaleDrops);
		INC_DWORD_STAT_BY(STAT_TsRepThread_SendingDataHandshakeReady, ProfHandshakeReady);
		INC_DWORD_STAT_BY(STAT_TsRepThread_SendingDataReadyLegacyCloned, ProfReadyLegacyCloned);
		INC_DWORD_STAT_BY(STAT_TsRepThread_SendingDataReadyOwnershipTransferred, ProfReadyOwnershipTransferred);
		INC_DWORD_STAT_BY(STAT_TsRepThread_SendingDataReadyBatchItems, ProfReadyBatchItems);
		INC_DWORD_STAT_BY(STAT_TsRepThread_SendingDataReadyBatchPayloadBytes, ProfReadyBatchPayloadBytes);
		INC_DWORD_STAT_BY(STAT_TsRepThread_SendingDataPlayerBatches, ProfPlayerBatches);
	}
}

void FTsRepRunnable::PushNumber(const OBJECT_UNIQUE_TYPE InObjUniqueID, const FString& Key, double Value)
{
#if !UE_BUILD_SHIPPING
	if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && Key == GDebugSpecificObjectName)
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("%s Debug: Processing object '%s' that equal to debug string '%s' = %f"),
			ANSI_TO_TCHAR(__FUNCTION__),
			*Key, *GDebugSpecificObjectName,
			Value);
	}
#endif
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Push)
	PendingRawDataList.Push(new FServerRawData { EServerRawDataType::DataType_ObjSpecify, InObjUniqueID, &Value, sizeof(double), Key, NS_Number });
	STAT_ADDITION(PushingCount, 1)
}

void FTsRepRunnable::PushBigInt(OBJECT_UNIQUE_TYPE InObjUniqueID, const FString& Key, int64 Value, ETsNetSerializationParamType InType)
{
#if !UE_BUILD_SHIPPING
	if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && Key == GDebugSpecificObjectName)
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("%s Debug: Processing object '%s' that equal to debug string '%s' = %lld"),
			ANSI_TO_TCHAR(__FUNCTION__),
			*Key, *GDebugSpecificObjectName,
			Value);
	}
#endif
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Push)
	PendingRawDataList.Push(new FServerRawData{ EServerRawDataType::DataType_ObjSpecify, InObjUniqueID, &Value, sizeof(int64), Key, InType });
	STAT_ADDITION(PushingCount, 1)
}

void FTsRepRunnable::PushStr(const OBJECT_UNIQUE_TYPE InObjUniqueID, const FString& Key, FString Value)
{
#if !UE_BUILD_SHIPPING
	if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && Key == GDebugSpecificObjectName)
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("%s Debug: Processing object '%s' that equal to debug string '%s' = %s"),
			ANSI_TO_TCHAR(__FUNCTION__),
			*Key, *GDebugSpecificObjectName,
			*Value);
	}
#endif
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Push)
	const uint32 ValueSize = Value.GetCharArray().Num() * sizeof(TCHAR);
	const auto NewData = new FServerRawData { EServerRawDataType::DataType_ObjSpecify, InObjUniqueID, GetData(Value), ValueSize, Key, NS_String };
	PendingRawDataList.Push(NewData);
	STAT_ADDITION(PushingCount, 1)
}

void FTsRepRunnable::PushBool(const OBJECT_UNIQUE_TYPE InObjUniqueID, const FString& Key, const bool Value)
{
#if !UE_BUILD_SHIPPING
	if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && Key == GDebugSpecificObjectName)
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("%s Debug: Processing object '%s' that equal to debug string '%s' = %d"),
			ANSI_TO_TCHAR(__FUNCTION__),
			*Key, *GDebugSpecificObjectName,
			Value);
	}
#endif
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Push)
	PendingRawDataList.Push(new FServerRawData { EServerRawDataType::DataType_ObjSpecify, InObjUniqueID, &Value, sizeof(bool), Key, NS_Bool });
	STAT_ADDITION(PushingCount, 1)
}

void FTsRepRunnable::PushVector(const OBJECT_UNIQUE_TYPE InObjUniqueID, const FString& Key, const FVector& Value)
{
#if !UE_BUILD_SHIPPING
	if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && Key == GDebugSpecificObjectName)
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("%s Debug: Processing object '%s' that equal to debug string '%s' = %s"),
			ANSI_TO_TCHAR(__FUNCTION__),
			*Key, *GDebugSpecificObjectName,
			*Value.ToString());
	}
#endif
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Push)
	PendingRawDataList.Push(new FServerRawData { EServerRawDataType::DataType_ObjSpecify, InObjUniqueID, &Value, sizeof(FVector), Key, NS_Vector });
	STAT_ADDITION(PushingCount, 1)
}

void FTsRepRunnable::PushRotator(const OBJECT_UNIQUE_TYPE InObjUniqueID, const FString& Key, const FRotator& Value)
{
#if !UE_BUILD_SHIPPING
	if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && Key == GDebugSpecificObjectName)
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("%s Debug: Processing object '%s' that equal to debug string '%s' = %s"),
			ANSI_TO_TCHAR(__FUNCTION__),
			*Key, *GDebugSpecificObjectName,
			*Value.ToString());
	}
#endif
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Push)
	PendingRawDataList.Push(new FServerRawData { EServerRawDataType::DataType_ObjSpecify, InObjUniqueID, &Value, sizeof(FRotator), Key, NS_Rotation });
	STAT_ADDITION(PushingCount, 1)
}

void FTsRepRunnable::PushStruct(const OBJECT_UNIQUE_TYPE InObjUniqueID, const FString& Key, const TArray<uint8>& Value)
{
#if !UE_BUILD_SHIPPING
	if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && Key == GDebugSpecificObjectName)
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("%s: Struct '%s' contains %d bytes."),
			ANSI_TO_TCHAR(__FUNCTION__), *Key, Value.Num());
	}
#endif
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Push)
	PendingRawDataList.Push(new FServerRawData { EServerRawDataType::DataType_ObjSpecify, InObjUniqueID, Value.GetData(), static_cast<uint32>(Value.Num() * sizeof(uint8)), Key, NS_Struct });
	STAT_ADDITION(PushingCount, 1)
}

void FTsRepRunnable::PushUStruct(uint32 InObjUniqueID, const FString& Key, const TArray<uint8>& Value, const ETsNetSerializationParamType InType)
{
#if !UE_BUILD_SHIPPING
	if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && Key == GDebugSpecificObjectName)
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("%s: Struct '%s' contains %d bytes."),
			ANSI_TO_TCHAR(__FUNCTION__), *Key, Value.Num());
	}
#endif
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Push)
	PendingRawDataList.Push(new FServerRawData { EServerRawDataType::DataType_ObjSpecify, InObjUniqueID, Value.GetData(), static_cast<uint32>(Value.Num() * sizeof(uint8)), Key, InType });
	STAT_ADDITION(PushingCount, 1)
}

void FTsRepRunnable::PushObject(OBJECT_UNIQUE_TYPE InObjUniqueID, const FString& Key, const uint64& Value)
{
#if !UE_BUILD_SHIPPING
	if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && Key == GDebugSpecificObjectName)
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("%s Debug: Processing object '%s' that equal to debug string '%s' = %llu"),
			ANSI_TO_TCHAR(__FUNCTION__),
			*Key, *GDebugSpecificObjectName,
			Value);
	}
#endif
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Push)
	PendingRawDataList.Push(new FServerRawData{ EServerRawDataType::DataType_ObjSpecify, InObjUniqueID, &Value, sizeof(uint64), Key, NS_Object });
	STAT_ADDITION(PushingCount, 1)
}

void FTsRepRunnable::PushObject(OBJECT_UNIQUE_TYPE InObjUniqueID, const FString& Key, const FNetworkGUID& Value)
{
	PushObject(InObjUniqueID, Key, Value.ObjectId);
}

void FTsRepRunnable::PushNumber(const FString& Key, double Value)
{
#if !UE_BUILD_SHIPPING
	if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && Key == GDebugSpecificObjectName)
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("%s Debug: Processing object '%s' that equal to debug string '%s' = %f"),
			ANSI_TO_TCHAR(__FUNCTION__),
			*Key, *GDebugSpecificObjectName,
			Value);
	}
#endif
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Push)
	PendingRawDataList.Push(new FServerRawData { &Value, sizeof(double), Key, NS_Number });
	STAT_ADDITION(PushingCount, 1)
}

void FTsRepRunnable::PushBigInt(const FString& Key, int64 Value)
{
#if !UE_BUILD_SHIPPING
	if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && Key == GDebugSpecificObjectName)
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("%s Debug: Processing object '%s' that equal to debug string '%s' = %lld"),
			ANSI_TO_TCHAR(__FUNCTION__),
			*Key, *GDebugSpecificObjectName,
			Value);
	}
#endif
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Push)
	PendingRawDataList.Push(new FServerRawData{ &Value, sizeof(int64), Key, NS_BigInt });
	STAT_ADDITION(PushingCount, 1)
}

void FTsRepRunnable::PushStr(const FString& Key, const FString& Value)
{
#if !UE_BUILD_SHIPPING
	if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && Key == GDebugSpecificObjectName)
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("%s Debug: Processing object '%s' that equal to debug string '%s' = %s"),
			ANSI_TO_TCHAR(__FUNCTION__),
			*Key, *GDebugSpecificObjectName,
			*Value);
	}
#endif
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Push)
	const uint32 ValueSize = Value.GetCharArray().Num() * sizeof(TCHAR);
	const auto NewData = new FServerRawData { GetData(Value), ValueSize, Key, NS_String };
	PendingRawDataList.Push(NewData);
	STAT_ADDITION(PushingCount, 1)
}

void FTsRepRunnable::PushBool(const FString& Key, const bool Value)
{
#if !UE_BUILD_SHIPPING
	if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && Key == GDebugSpecificObjectName)
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("%s Debug: Processing object '%s' that equal to debug string '%s' = %d"),
			ANSI_TO_TCHAR(__FUNCTION__),
			*Key, *GDebugSpecificObjectName,
			Value);
	}
#endif
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Push)
	PendingRawDataList.Push(new FServerRawData { &Value, sizeof(bool), Key, NS_Bool });
	STAT_ADDITION(PushingCount, 1)
}

void FTsRepRunnable::PushVector(const FString& Key, const FVector& Value)
{
#if !UE_BUILD_SHIPPING
	if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && Key == GDebugSpecificObjectName)
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("%s Debug: Processing object '%s' that equal to debug string '%s' = %s"),
			ANSI_TO_TCHAR(__FUNCTION__),
			*Key, *GDebugSpecificObjectName,
			*Value.ToString());
	}
#endif
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Push)
	PendingRawDataList.Push(new FServerRawData { &Value, sizeof(FVector), Key, NS_Vector });
	STAT_ADDITION(PushingCount, 1)
}

void FTsRepRunnable::PushRotator(const FString& Key, const FRotator& Value)
{
#if !UE_BUILD_SHIPPING
	if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && Key == GDebugSpecificObjectName)
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("%s Debug: Processing object '%s' that equal to debug string '%s' = %s"),
			ANSI_TO_TCHAR(__FUNCTION__),
			*Key, *GDebugSpecificObjectName,
			*Value.ToString());
	}
#endif
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Push)
	PendingRawDataList.Push(new FServerRawData { &Value, sizeof(FRotator), Key, NS_Rotation });
	STAT_ADDITION(PushingCount, 1)
}

void FTsRepRunnable::PushStruct(const FString& Key, const TArray<uint8>& Value)
{
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Push)
	PendingRawDataList.Push(new FServerRawData { Value.GetData(), static_cast<uint32>(Value.Num() * sizeof(uint8)), Key, NS_Struct });
	STAT_ADDITION(PushingCount, 1)
}

void FTsRepRunnable::PushBigInt(const FString& Key, int64 Value, const PLAYER_UNIQUE_TYPE PlayerUniqueId)
{
#if !UE_BUILD_SHIPPING
	if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && Key == GDebugSpecificObjectName)
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("%s Debug: Processing object '%s' that equal to debug string '%s' = %lld"),
			ANSI_TO_TCHAR(__FUNCTION__),
			*Key, *GDebugSpecificObjectName,
			Value);
	}
#endif
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Push)
	PendingRawDataList.Push(new FServerRawData{ EServerRawDataType::DataType_PlayerSpecify, PlayerUniqueId, &Value, sizeof(int64), Key, NS_BigInt });
	STAT_ADDITION(PushingCount, 1)
}

void FTsRepRunnable::PushNumber(const FString& Key, double Value, const uint64 PlayerUniqueId)
{
#if !UE_BUILD_SHIPPING
	if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && Key == GDebugSpecificObjectName)
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("%s Debug: Processing object '%s' that equal to debug string '%s' = %f"),
			ANSI_TO_TCHAR(__FUNCTION__),
			*Key, *GDebugSpecificObjectName,
			Value);
	}
#endif
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Push)
	PendingRawDataList.Push(new FServerRawData { EServerRawDataType::DataType_PlayerSpecify, PlayerUniqueId, &Value, sizeof(double), Key, NS_Number });
	STAT_ADDITION(PushingCount, 1)
}

void FTsRepRunnable::PushStr(const FString& Key, const FString& Value, const uint64 PlayerUniqueId)
{
#if !UE_BUILD_SHIPPING
	if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && Key == GDebugSpecificObjectName)
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("%s Debug: Processing object '%s' that equal to debug string '%s' = %s"),
			ANSI_TO_TCHAR(__FUNCTION__),
			*Key, *GDebugSpecificObjectName,
			*Value);
	}
#endif
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Push)
	const uint32 ValueSize = Value.GetCharArray().Num() * sizeof(TCHAR);
	const auto NewData = new FServerRawData { EServerRawDataType::DataType_PlayerSpecify, PlayerUniqueId, GetData(Value), ValueSize, Key, NS_String };
	PendingRawDataList.Push(NewData);
	STAT_ADDITION(PushingCount, 1)
}

void FTsRepRunnable::PushBool(const FString& Key, bool Value, const uint64 PlayerUniqueId)
{
#if !UE_BUILD_SHIPPING
	if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && Key == GDebugSpecificObjectName)
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("%s Debug: Processing object '%s' that equal to debug string '%s' = %d"),
			ANSI_TO_TCHAR(__FUNCTION__),
			*Key, *GDebugSpecificObjectName,
			Value);
	}
#endif
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Push)
	PendingRawDataList.Push(new FServerRawData { EServerRawDataType::DataType_PlayerSpecify, PlayerUniqueId, &Value, sizeof(bool), Key, NS_Bool });
	STAT_ADDITION(PushingCount, 1)
}

void FTsRepRunnable::PushVector(const FString& Key, const FVector& Value, const uint64 PlayerUniqueId)
{
#if !UE_BUILD_SHIPPING
	if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && Key == GDebugSpecificObjectName)
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("%s Debug: Processing object '%s' that equal to debug string '%s' = %s"),
			ANSI_TO_TCHAR(__FUNCTION__),
			*Key, *GDebugSpecificObjectName,
			*Value.ToString());
	}
#endif
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Push)
	PendingRawDataList.Push(new FServerRawData { EServerRawDataType::DataType_PlayerSpecify, PlayerUniqueId, &Value, sizeof(FVector), Key, NS_Vector });
	STAT_ADDITION(PushingCount, 1)
}

void FTsRepRunnable::PushRotator(const FString& Key, const FRotator& Value, const uint64 PlayerUniqueId)
{
#if !UE_BUILD_SHIPPING
	if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && Key == GDebugSpecificObjectName)
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("%s Debug: Processing object '%s' that equal to debug string '%s' = %s"),
			ANSI_TO_TCHAR(__FUNCTION__),
			*Key, *GDebugSpecificObjectName,
			*Value.ToString());
	}
#endif
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Push)
	PendingRawDataList.Push(new FServerRawData { EServerRawDataType::DataType_PlayerSpecify, PlayerUniqueId, &Value, sizeof(FRotator), Key, NS_Rotation });
	STAT_ADDITION(PushingCount, 1)
}

void FTsRepRunnable::PushStruct(const FString& Key, const TArray<uint8>& Value, const uint64 PlayerUniqueId)
{
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Push)
	PendingRawDataList.Push(new FServerRawData { EServerRawDataType::DataType_PlayerSpecify, PlayerUniqueId, Value.GetData(), static_cast<uint32>(Value.Num() * sizeof(uint8)), Key, NS_Struct });
	STAT_ADDITION(PushingCount, 1)
}

void FTsRepRunnable::PushUStruct(const FString& Key, const TArray<uint8>& Value, const uint64 PlayerUniqueId)
{
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Push)
	check(PlayerUniqueId > 0)
	PendingRawDataList.Push(new FServerRawData { EServerRawDataType::DataType_PlayerSpecify, PlayerUniqueId, Value.GetData(), static_cast<uint32>(Value.Num() * sizeof(uint8)), Key, NS_UStruct });
	STAT_ADDITION(PushingCount, 1)
}

SIZE_T FTsRepRunnable::PushObjData(const void* Data, const SIZE_T DataSizeBytes, const PLAYER_UNIQUE_TYPE InPlayerUniqueId, const uint16 InDSPort, const FNetworkGUID& InGUID, TSREP_DEBUG_STR_PARAM int32 InPriority, bool bInNeedAck, bool bEnforceLocalTracking,
	TSharedPtr<const FTsRepWireSchemaEpoch, ESPMode::ThreadSafe> InWireSchemaEpoch,
	const uint32 InWireSchemaGeneration, FObjectSendBatch* Sends) const
{
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Push)
	IS_TS_REP_THREAD()

	check(InDSPort != FTsRep::Cache().ServerDSPort)
	check(InGUID.IsValid())

	// Read-only lookups. Do NOT use operator[] here: it FindOrAdd-mutates both maps, which (a)
	// corrupts FObjGUIDCacheData with garbage entries for untracked NetGUIDs and (b) defeated the
	// old EnsureMsgf(Contains(InGUID)) check — by the time it ran, operator[] had already inserted
	// InGUID, so Contains was always true and the ensure never fired.
	//
	// For local sends (bEnforceLocalTracking, the default) an untracked NetGUID means the client
	// never imported it, so shipping ObjSpecificData would leave it NotAcked forever — skip and
	// log. Cross-DS forwarding (RouterTransfer) legitimately sends remote NetGUIDs that are not in
	// the local FObjGUIDCacheData (they live in ClientTsRepNetGUID), so it passes false and falls
	// back to an empty pair without mutating the maps.
	FObjGUIDCacheData& ObjGUIDCache = FObjGUIDCacheData::Get();
	const uint32* ObjUniqueIdPtr = ObjGUIDCache.ObjectUniqueIdLookupMap.Find(InGUID);
	const FTsRepNetGUIDPairData* ObjPairDataPtr = ObjUniqueIdPtr
		? ObjGUIDCache.ObjectGUIDLookupMap.Find(*ObjUniqueIdPtr) : nullptr;

	if (bEnforceLocalTracking && (!ObjUniqueIdPtr || !ObjPairDataPtr || !ObjPairDataPtr->NetGUID.IsValid()))
	{
		UE_LOG(LogTsRepThread, Error,
			TEXT("[PushObjData] SKIP send to Player[%llu] NetGUID[%llu]: not tracked in FObjGUIDCacheData (reverseMap=%s, forwardMap=%s, pairNetGUIDValid=%s). Shipping ObjSpecificData for an unimported NetGUID leaves the client NotAcked."),
			InPlayerUniqueId, InGUID.ObjectId,
			ObjUniqueIdPtr ? TEXT("yes") : TEXT("no"),
			ObjPairDataPtr ? TEXT("yes") : TEXT("no"),
			(ObjPairDataPtr && ObjPairDataPtr->NetGUID.IsValid()) ? TEXT("yes") : TEXT("no"));
		return 0;
	}

#if !UE_BUILD_SHIPPING
	// Only read by the D_BandwidthData record below, which is compiled out in Shipping.
	const uint32 ObjUniqueId = ObjUniqueIdPtr ? *ObjUniqueIdPtr : 0;
#endif
	static const FTsRepNetGUIDPairData ObjPairDataFallback = FTsRepNetGUIDPairData::Empty();
	const FTsRepNetGUIDPairData& ObjPairData = ObjPairDataPtr ? *ObjPairDataPtr : ObjPairDataFallback;

	FTsRepWriter_ServerSideData TsRepWriter(InDSPort, InGUID);

	auto RawDataType = bInNeedAck ? EServerRawDataType::DataType_ObjSpecify_Reliable : EServerRawDataType::DataType_ObjSpecify;
	if (TsRepWriter.Is1ByteNetGUID())
	{
		RawDataType = bInNeedAck ? EServerRawDataType::DataType_ObjSpecify1B_Reliable : EServerRawDataType::DataType_ObjSpecify1B;
	}
	else if (TsRepWriter.Is2ByteNetGUID())
	{
		RawDataType = bInNeedAck ? EServerRawDataType::DataType_ObjSpecify2B_Reliable : EServerRawDataType::DataType_ObjSpecify2B;
	}

	// Obj-specific send trace: records exactly what the server queued for this client, keyed by
	// NetGUID. Cross-reference with engine net.ServerSpawnExportTraceEnabled (spawn export) and the
	// client [ObjSpecificData][ResolveTimeline]. A send logged here without a matching spawn export
	// to the same client is the root cause of "client got property data for an un-imported object".
	if (GObjSpecificDataSendTraceEnabled &&
		(GObjSpecificDataSendTraceNetGUIDFilter <= 0 || static_cast<int32>(InGUID.ObjectId) == GObjSpecificDataSendTraceNetGUIDFilter))
	{
		UE_LOG(LogTsRepThread, Warning,
			TEXT("[ObjSpecificData][SendTrace] %s pending to Player[%llu] NetGUID[%llu] Outer[%llu] Owner[%llu] AlwaysRelevant[%s] HasRelevancyToPlayer[%s] NeedAck[%s] Size[%zu] Obj[%s] DSPort[%d]."),
			*ThreadName,
			InPlayerUniqueId,
			InGUID.ObjectId,
			ObjPairData.OuterNetGUID.ObjectId,
			ObjPairData.OwnerPlayerUniqueId,
			ObjPairData.bAlwaysRelevant ? TEXT("true") : TEXT("false"),
			ObjPairData.PlayersHasRelevancy.Contains(InPlayerUniqueId) ? TEXT("true") : TEXT("false"),
			bInNeedAck ? TEXT("true") : TEXT("false"),
			DataSizeBytes,
			*ObjPairData.ObjName,
			InDSPort);
	}
	// const uint16 RawDataPacketID = FTsRep::GeneratePacketId(InPlayerUniqueId);
	// ensure(RawDataPacketID > 0);
	// Protocol v2 always serializes the FString field. The CVar controls whether it
	// carries diagnostics, not whether the following payload starts at this offset.
	FString DebugInfo;
	if (GIsObjSpecifyBufferDebugEnabled)
	{
		// Match prior behavior: formatted DebugInfo when tracked, empty when untracked (cross-DS).
		if (ObjPairDataPtr)
		{
			DebugInfo = FString::Printf(TEXT("%d_%llu_%s_%s"),
				ObjPairData.DSPort,
				ObjPairData.OwnerPlayerUniqueId,
				*ObjPairData.ObjName,
				*ObjPairData.DebugStr);
		}
	}
	TsRepWriter << DebugInfo;

	if (LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID(InPlayerUniqueId))
	{
		UE_LOG(LogTsRepThread, Log, TEXT("%s [ -- Step.2 -- ] - [PushObjData] pending to Player[%llu] Send Data(Size:%zu, NetGUID[%llu], %s) from DSPort[%d]."),
		   *ThreadName,
		   InPlayerUniqueId,
		   DataSizeBytes,
		   InGUID.ObjectId,
		   *ObjGUIDCache.GetObjName(InGUID),
		   InDSPort);
	}

	TsRepWriter.CopyFrom(Data, DataSizeBytes);
	if (Sends && Sends->Stage(RawDataType, TsRepWriter.GetData(), TsRepWriter.GetDataSize(),
		InPriority, InWireSchemaEpoch, InWireSchemaGeneration))
	{
		check(Sends->Player == InPlayerUniqueId);
		return TsRepWriter.GetDataSize();
	}
	const FServerBroadcastClientsData& ProducerClients =
		FServerBroadcastClientsData::Get();
	const uint64 EndpointGeneration =
		ProducerClients.GetEndpointGeneration(InPlayerUniqueId);
	const uint64 PrimarySessionToken =
		ProducerClients.GetPrimarySessionToken(InPlayerUniqueId);
	if (!FTsRep::Thread()[ERepFun_Main]->EnqueueClientSend(
		InPlayerUniqueId,
		RawDataType,
		TsRepWriter.GetData(),
		TsRepWriter.GetDataSize(),
		InPriority,
		NO_NEED_RETRY,
		false,
		0,
		EndpointGeneration,
		PrimarySessionToken,
		MoveTemp(InWireSchemaEpoch),
		InWireSchemaGeneration
	)) return 0;

#if UE_BUILD_DEVELOPMENT
	// Per-player payload after serialization and queue admission, not the initial
	// game-thread value broadcast to every tier.
	if (InDSPort == 0 && bEnforceLocalTracking)
	{
		TraceWorkerPath(EWorkerTracePath::PropertyQueued, InPlayerUniqueId);
	}
#endif
#if !UE_BUILD_SHIPPING
	if (FTsRep::Cache().bIsNetProfileEnabled && FTsRep::Cache().bBandwidthRecordsStreamEnabled)
	{
		PushCommonPendingDataWith6Params(D_BandwidthData, RawDataType, TsRepWriter.GetDataSize(), ObjUniqueId, InPlayerUniqueId, FTsRepUtils::GetShortObjName(ObjPairData.ObjName), FString::Printf(TEXT("%s %s"), *ThreadName, *InDebugStr), ERepFun_Profile);
	}
#endif

	return TsRepWriter.GetDataSize();
}

SIZE_T FTsRepRunnable::PushRawData(const void* Data, const SIZE_T DataSizeBytes, const OBJECT_UNIQUE_TYPE InObjUniqueID, const uint64 InPlayerUniqueId, const EServerRawDataType InRawDataType, TSREP_DEBUG_STR_PARAM const bool bNeedAcked, int32 InPriority,
	TSharedPtr<const FTsRepWireSchemaEpoch, ESPMode::ThreadSafe> InWireSchemaEpoch,
	const uint32 InWireSchemaGeneration) const
{
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Push)
	IS_TS_REP_THREAD()

	checkf(InRawDataType != EServerRawDataType::DataType_ObjSpecify &&
		InRawDataType != EServerRawDataType::DataType_ObjSpecify_Reliable &&
		InRawDataType != EServerRawDataType::DataType_ObjSpecify1B &&
		InRawDataType != EServerRawDataType::DataType_ObjSpecify1B_Reliable &&
		InRawDataType != EServerRawDataType::DataType_ObjSpecify2B &&
		InRawDataType != EServerRawDataType::DataType_ObjSpecify2B_Reliable, TEXT("%d"), static_cast<int32>(InRawDataType))

	if (LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID(InPlayerUniqueId))
	{
		UE_LOG(LogTsRepThread, Log, TEXT("%s [ -- Step.2 -- ] - [PushRawData] pending to Player[%llu] Send Data(Size:%zu)."),
			*ThreadName,
		   InPlayerUniqueId,
		   DataSizeBytes);
	}

	const FServerBroadcastClientsData& ProducerClients =
		FServerBroadcastClientsData::Get();
	if (!FTsRep::Thread()[ERepFun_Main]->EnqueueClientSend(
			InPlayerUniqueId,
			InRawDataType,
			Data,
			DataSizeBytes,
			InPriority,
			bNeedAcked ? 0 : NO_NEED_RETRY,
			false,
			0,
			ProducerClients.GetEndpointGeneration(InPlayerUniqueId),
			ProducerClients.GetPrimarySessionToken(InPlayerUniqueId),
			MoveTemp(InWireSchemaEpoch),
			InWireSchemaGeneration)) return 0;

#if UE_BUILD_DEVELOPMENT
	if (FServerRawDataTypeHelper_IsRPC(InRawDataType))
	{
		TraceWorkerPath(EWorkerTracePath::RpcQueued, InPlayerUniqueId);
	}
	else if (InRawDataType == EServerRawDataType::DataType_Global ||
		InRawDataType == EServerRawDataType::DataType_PlayerSpecify ||
		InRawDataType == EServerRawDataType::DataType_PlayerSpecify_Reliable)
	{
		TraceWorkerPath(EWorkerTracePath::VariablesQueued, InPlayerUniqueId);
	}
#endif
#if !UE_BUILD_SHIPPING
	if (FTsRep::Cache().bIsNetProfileEnabled && FTsRep::Cache().bBandwidthRecordsStreamEnabled)
	{
		FString ObjName = TEXT("RawData");
		FString DebugStr = InDebugStr;
		if (FServerRawDataTypeHelper_IsRPC1B(InRawDataType) || FServerRawDataTypeHelper_IsRPC2B(InRawDataType))
		{
			ObjName = InDebugStr;
			DebugStr = TEXT("");
			if (DataSizeBytes == 11 || DataSizeBytes == 12)
			{
				// 1/2 + 2 + 8, so the last 8 B should be a BigInt or Double.
				int64 AsInt64 = 0;
				double AsDouble = 0.0;
				FMemory::Memcpy(&AsInt64, static_cast<const uint8*>(Data) + DataSizeBytes - 8, 8);
				FMemory::Memcpy(&AsDouble, static_cast<const uint8*>(Data) + DataSizeBytes - 8, 8);
				DebugStr.Append(FString::Printf(TEXT("[%lld,%.6f]"), AsInt64, AsDouble));
			}
		}
		PushCommonPendingDataWith6Params(D_BandwidthData, InRawDataType, DataSizeBytes, InObjUniqueID, InPlayerUniqueId,
			FTsRepUtils::GetShortObjName(ObjName),
			FString::Printf(TEXT("%s %s"), *ThreadName, *DebugStr), ERepFun_Profile);
	}
#endif

	return DataSizeBytes;
}

void FTsRepRunnable::PushDataAfterHandshakeFinish(FServerSideData*& PendingData)
{
    SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Push)
    const auto Limits = GetClientSendQueueLimits();
    auto& DataList = PendingToSendWhenFinishHandshake.FindOrAdd(PendingData->ToPlayerId);
    uint64 QueuedBytes = 0;
    for (const auto* Item : DataList) QueuedBytes += Item->DataSize;
    const uint64 MaxItems = GPendingHandshakeMaxPerPlayer > 0
        ? FMath::Min<uint64>(Limits.PeerItems, GPendingHandshakeMaxPerPlayer) : Limits.PeerItems;
    if ((!DataList.IsEmpty() && TsRepClientFlowControl::IsExpired(DataList[0]->AddedTimeSeconds,
            FPlatformTime::Seconds(), Limits.MaxAgeSeconds)) ||
        !TsRepClientFlowControl::CanAdmit(DataList.Num(), QueuedBytes, PendingData->DataSize, MaxItems, Limits.PeerBytes))
    {
        ReportClientSendOverflow(PendingData->ToPlayerId, PendingData->EndpointGeneration, PendingData->PrimarySessionToken);
        return;
    }
    // Transfer the entire record: retry ID, schema epoch and original age must survive.
    // Equal payloads may be distinct RPC invocations, so do not deduplicate them.
    DataList.Add(PendingData);
    PendingData = nullptr;
}

void FTsRepRunnable::AddNetType(const OBJECT_UNIQUE_TYPE InObjUniqueID, OBJECT_UNIQUE_TYPE InOuterObjUniqueID, const FString& Key, const uint8 Type, const ETsRepReliableType InReliableType, const bool bInUniversal, const ELifetimeCondition InLifetimeCondition, const FString& DebugName, ETsRepVisibleType InVisibleType)
{
	check(!Key.IsEmpty())
	PendingAddNetTypeList.Push(new FServerAddNetTypeData { EServerRawDataType::DataType_ObjSpecify, InObjUniqueID, InOuterObjUniqueID, Key, Type, InReliableType, bInUniversal, InLifetimeCondition, DebugName, InVisibleType });
}

void FTsRepRunnable::AddNetType(const FString& Key, const uint8 Type, ETsRepReliableType InReliableType)
{
	check(!Key.IsEmpty())
	PendingAddNetTypeList.Push(new FServerAddNetTypeData { Key, Type, InReliableType, false, COND_None, TEXT("") });
}

void FTsRepRunnable::AddNetType(const PLAYER_UNIQUE_TYPE InPlayerUniqueId, const FString& Key, const uint8 Type, ETsRepReliableType InReliableType, const bool bInUniversal)
{
	check(!Key.IsEmpty())
	PendingAddNetTypeList.Push(new FServerAddNetTypeData { EServerRawDataType::DataType_PlayerSpecify, InPlayerUniqueId, Key, Type, InReliableType, bInUniversal, COND_None, TEXT("") });
}

void FTsRepRunnable::MarkAcked(const uint64 InPlayerUniqueId, const bool bInAcked)
{
	if (InPlayerUniqueId == REPLAY_CLIENT_UNIQUE_ID)
	{
		PendingPlayerSpecifyAckedDataList.Push(
			new FServerPlayerSpecifyAckedData {
				InPlayerUniqueId, bInAcked, 0, 0 });
		return;
	}

	FTsRepEndpointLifecycleState LifecycleState;
	if (!FTsRep::Cache().GetEndpointLifecycleState(
			InPlayerUniqueId, LifecycleState) ||
		!LifecycleState.bRouteActive)
	{
		return;
	}
	// Hold the lifecycle lock through the enqueue so the captured route cannot be replaced between
	// the snapshot check and publishing this mutation. The consumer validates the same tuple again.
	WithEndpointRouteActive(
		InPlayerUniqueId,
		LifecycleState.Generation,
		LifecycleState.PrimarySessionToken,
		[&]()
		{
			PendingPlayerSpecifyAckedDataList.Push(
				new FServerPlayerSpecifyAckedData {
					InPlayerUniqueId,
					bInAcked,
					LifecycleState.Generation,
					LifecycleState.PrimarySessionToken });
		});
}

void FTsRepRunnable::MarkAllObjsAcked(const uint64 InPlayerUniqueId, const bool bInAcked)
{
	check(IsTriggerInRange(ERepFun_ObjPlayer_Tier1, ERepFun_ObjPlayer_TierMax));
	if (InPlayerUniqueId == REPLAY_CLIENT_UNIQUE_ID)
	{
		PendingObjectsAllAckedDataList.Push(
			new FServerObjectsAllAckedData {
				InPlayerUniqueId, bInAcked, 0, 0 });
		return;
	}

	FTsRepEndpointLifecycleState LifecycleState;
	if (!FTsRep::Cache().GetEndpointLifecycleState(
			InPlayerUniqueId, LifecycleState) ||
		!LifecycleState.bRouteActive)
	{
		return;
	}
	// See MarkAcked: enqueue and drain are both exact-route guarded.
	WithEndpointRouteActive(
		InPlayerUniqueId,
		LifecycleState.Generation,
		LifecycleState.PrimarySessionToken,
		[&]()
		{
			PendingObjectsAllAckedDataList.Push(
				new FServerObjectsAllAckedData {
					InPlayerUniqueId,
					bInAcked,
					LifecycleState.Generation,
					LifecycleState.PrimarySessionToken });
		});
}

bool FTsRepRunnable::CreateClientSocket(
	const FTsRepEndpointKey& Endpoint,
	const uint64 UniquePlayerId,
	const uint64 AdmissionGeneration,
	const uint64 PrimarySessionToken,
	const uint64 WireSessionId,
	const uint64 ExpectedPreviousGeneration,
	const uint64 ExpectedPreviousPrimarySessionToken,
	const uint64 ClientFeatureBits)
{
	IS_TS_REP_THREAD()

	if (!IsTriggerEnabled(ERepFun_Connections) || !Endpoint.IsValid(true)) return false;
	FServerBroadcastClientsData& BroadcastClients = FServerBroadcastClientsData::Get();
	if (BroadcastClients.GetEndpointOwnership(Endpoint, UniquePlayerId) ==
		FServerBroadcastClientsData::EEndpointOwnership::OwnedByOtherClient)
	{
		return false;
	}

	{
		const FDeferredEndpointPublication* Existing = DeferredEndpointPublications.Find(UniquePlayerId);
		if (Existing && Existing->AdmissionGeneration >= AdmissionGeneration)
		{
			return false;
		}
		FTsRepEndpointLifecycleState PreviousState;
		const bool bHadPrevious = FTsRep::Cache().GetEndpointLifecycleState(
			UniquePlayerId, PreviousState);
		const uint64 RequiredPreviousGeneration = ExpectedPreviousGeneration != 0
			? ExpectedPreviousGeneration
			: bHadPrevious && PreviousState.bRouteActive ? PreviousState.Generation : 0;
		const uint64 RequiredPreviousPrimarySessionToken = ExpectedPreviousGeneration != 0
			? ExpectedPreviousPrimarySessionToken
			: RequiredPreviousGeneration != 0 ? PreviousState.PrimarySessionToken : 0;
		const FTsRepCache::ERPCPublicationGate Gate =
			FTsRep::Cache().PrepareEndpointRoutePublication(
				UniquePlayerId, PrimarySessionToken, AdmissionGeneration,
				RequiredPreviousGeneration, RequiredPreviousPrimarySessionToken);
		if (Gate == FTsRepCache::ERPCPublicationGate::Rejected)
		{
			return false;
		}
		if (Gate == FTsRepCache::ERPCPublicationGate::Deferred)
		{
			if (!Existing && DeferredEndpointPublications.Num() >= MaxDeferredEndpointPublications)
			{
				// Do not retain an unbounded number of consumed proofs.
				FTsRep::Cache().CancelEndpointRoutePublication(
					UniquePlayerId, RequiredPreviousGeneration,
					RequiredPreviousPrimarySessionToken);
				return false;
			}
			FDeferredEndpointPublication Candidate;
			Candidate.Endpoint = Endpoint;
			Candidate.PlayerId = UniquePlayerId;
			Candidate.AdmissionGeneration = AdmissionGeneration;
			Candidate.PrimarySessionToken = PrimarySessionToken;
			Candidate.WireSessionId = WireSessionId;
			Candidate.PreviousGeneration = RequiredPreviousGeneration;
			Candidate.PreviousPrimarySessionToken = RequiredPreviousPrimarySessionToken;
			Candidate.ClientFeatureBits = ClientFeatureBits;
			DeferredEndpointPublications.Add(UniquePlayerId, MoveTemp(Candidate));
			return true;
		}
		if (!FTsRep::Cache().TryPublishEndpointRoute(
			UniquePlayerId, PrimarySessionToken, AdmissionGeneration, WireSessionId,
			&Endpoint, RequiredPreviousGeneration,
			RequiredPreviousPrimarySessionToken))
		{
			if (!Existing && bHadPrevious)
			{
				FTsRep::Cache().CancelEndpointRoutePublication(
					UniquePlayerId, PreviousState.Generation, PreviousState.PrimarySessionToken);
			}
			return false;
		}
#if WITH_DEV_AUTOMATION_TESTS
		if (FParse::Param(FCommandLine::Get(), TEXT("TsRepIPv6Acceptance")))
		{
			UE_LOG(LogTsRepThread, Display,
				TEXT("TsRep.Acceptance.RouteCommit player=%llu primary=%llu generation=%llu wire=%llu endpoint_family=IPv%u"),
				UniquePlayerId, PrimarySessionToken, AdmissionGeneration, WireSessionId,
				Endpoint.IsIPv6() ? 6u : 4u);
		}
#endif
		// The successful generation supersedes any older retained proof.
		DeferredEndpointPublications.Remove(UniquePlayerId);
		ResetPlayerWireSessionReplicationState(UniquePlayerId);
		// Connect means can be sent.
		// Add to Local Thread.
		const bool bAllowPreRoutePromotion =
			FTsRep::Cache().IsFirstEndpointRouteForPrimary(
				UniquePlayerId, AdmissionGeneration, PrimarySessionToken);
		PreparePlayerRouteBoundRPCState(
			UniquePlayerId,
			PrimarySessionToken,
			AdmissionGeneration,
			bAllowPreRoutePromotion);
		if (BroadcastClients.Contains(UniquePlayerId))
		{
			const uint64 PreviousPrimarySessionToken =
				BroadcastClients.GetPrimarySessionToken(UniquePlayerId);
			if (PreviousPrimarySessionToken != PrimarySessionToken)
			{
				ResetPlayerSessionStateForReplacement(
					UniquePlayerId, PrimarySessionToken);
			}
		}
		int32 UniqueId = BroadcastClients.GenerateUniqueId();
		if (!BroadcastClients.Add(
			UniquePlayerId,
			UniqueId,
			Endpoint,
			AdmissionGeneration,
			PrimarySessionToken))
		{
			// Publication succeeded but the owning thread could not install the local route. Leave a
			// removal tombstone so no worker can accept the partially-published generation.
			TsRepIPv6Diagnostics::Record(TsRepIPv6Diagnostics::EEvent::StartupRollback, TEXT("secondary_route_projection"));
			FTsRep::Cache().BeginEndpointRouteRemoval(
				UniquePlayerId, AdmissionGeneration, PrimarySessionToken);
			return false;
		}
		BroadcastClients.ServerBroadcastClients.FindChecked(UniquePlayerId)->ClientFeatureBits = ClientFeatureBits;
		RecentlyDisconnectClientConnections.Remove(UniquePlayerId);
		NoSocketResyncDispatched.Remove(UniquePlayerId);
		// A fresh endpoint proof is a reliability-session boundary. The client clears both packet
		// watermarks when it answers the challenge, so reset the server's divided sequence and purge
		// delayed work derived from the superseded route before publishing data for this one.
		FTsRep::Instance().RequestDividedPacketIdReset(UniquePlayerId);
		CachedPlayerMissingDividedPackets.Remove(UniquePlayerId);
		DeferredDividedResendMap.Remove(UniquePlayerId);
		DeferredRawResendMap.Remove(UniquePlayerId);
		PlayerLastPacketSentTimeMap.Remove(UniquePlayerId);
		CachedPlayerWatermarkErrors.Remove(UniquePlayerId);
		PlayerMissingPacketStatsMap.Remove(UniquePlayerId);
		LargeRawGapObservations.Remove(UniquePlayerId);
		LargeRawGapKickPending.Remove(UniquePlayerId);
        FTsRepWriter RouteProjection;
        RouteProjection << UniquePlayerId << UniqueId;
        TsRepRouterProtocol::WriteEndpoint(RouteProjection,Endpoint);
        RouteProjection << AdmissionGeneration << PrimarySessionToken;
		// The immutable endpoint snapshot crosses threads without a string/address object.
		for (const auto ThreadType : FTsRep::Thread().GetActiveThreadTypes())
		{
			if (ThreadType != ERepFun_Main)
			{
                FTsRep::Thread()[ThreadType]->PushCommonPendingData(C_ServerBroadcastClientsAdd,
                    RouteProjection.GetData(),RouteProjection.GetDataSize());
			}
		}

		if (LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID(UniquePlayerId))
		{
			UE_LOG(LogTsRepThread, Log, TEXT("%s New Client[%llu] Socket.IP[%s], Port[%d]"),
				ANSI_TO_TCHAR(__FUNCTION__),
				UniquePlayerId,
				*Endpoint.ToAddressString(),
				Endpoint.Port);
		}
	}
	return true;
}

/*void FTsRepRunnable::ClearBroadcastClientsObjRelevancy(const uint64 InCurrentFrameCounter) const
{
	IS_TS_REP_THREAD()

	if (!IsTriggerEnabled(ERepFun_Connections)) return;

	PUSH_1_PARAMS_ALL_THREADS(C_ServerBroadcastClientsClearObjRelevancy, InCurrentFrameCounter);
}*/

void FTsRepRunnable::ServerSendHeartBeat(const uint64 UniquePlayerId)
{
	IS_TS_REP_THREAD()

	if (!IsTriggerEnabled(ERepFun_Connections)) return;

	if (!EnsureMsgf(UniquePlayerId != REPLAY_CLIENT_UNIQUE_ID, TEXT("Replay Client don't need to Receive Heartbeat from Server.")))
	{
		return;
	}

	if (!GIsSendHeartbeatToIllegalClientEnabled && !FTsRep::Cache().NetConnectionsLocalPlayerIds.Contains(UniquePlayerId)) return;

	FServerBroadcastClientsData& BroadcastClients = FServerBroadcastClientsData::Get();
	const uint64 EndpointGeneration = BroadcastClients.GetEndpointGeneration(UniquePlayerId);
	const uint64 PrimarySessionToken = BroadcastClients.GetPrimarySessionToken(UniquePlayerId);
	uint64 WireSessionId = 0;
	if (!FTsRep::Cache().TryGetActiveEndpointWireSessionId(
			UniquePlayerId,
			EndpointGeneration,
			PrimarySessionToken,
			WireSessionId))
	{
		return;
	}
	FTsRepWriter HeartbeatFrame;
	uint8 HeartbeatMarker = Msg_Heartbeat;
	HeartbeatFrame << HeartbeatMarker;
	HeartbeatFrame << WireSessionId;
	if (const SIZE_T BytesSent = BroadcastClients.SendBuffer(
		UniquePlayerId,
		MIDDLE_PRIORITY,
		HeartbeatFrame.GetBuffer(),
		HeartbeatFrame.GetDataSize()))
	{
		ServerLastSentHeartBeatTime = FPlatformTime::Seconds();
	}
	else
	{
		UE_LOG(LogTsRepThread, Error, TEXT("%s Failed to send Heartbeat to Player[%llu(%s)]"), ANSI_TO_TCHAR(__FUNCTION__), UniquePlayerId, *FTsRepUtils::GetIPAndPortFromUniqueNumber(UniquePlayerId));
	}
}

bool FTsRepRunnable::InitServerSockets(const uint16 Port, const uint16 InServerPort)
{
	check(IsInGameThread());
	if (!IsRunningDedicatedServer() || !Port || !InServerPort || DriverTickRate.Load() != 0)
	{
		return false;
	}

	// The game driver must be able to report a bind failure synchronously.
	// Only the worker will receive from or destroy this socket once published.
	if (!ServerReceivedSocket)
	{
		ServerReceivedSocket = FUdpSocketBuilder(TEXT("RepMultiThreads router inbox"))
			.AsNonBlocking()
			.BoundToAddress(FIPv4Address::InternalLoopback)
			.BoundToPort(Port)
			.WithReceiveBufferSize(TS_REP_MAX_BUFFER_SIZE_CS * 1024);
	}
	if (!ServerReceivedSocket || ServerReceivedSocket->GetPortNo() != Port)
	{
		UE_LOG(LogTsRepThread, Error, TEXT("Failed to bind router inbox on 127.0.0.1:%u."), Port);
		return false;
	}

	FTsRep::Cache().ServerDSPort = InServerPort;
	UE_LOG(LogTsRepThread, Log, TEXT("Listening for router traffic on 127.0.0.1:%u."), Port);
	return true;
}

void FTsRepRunnable::PushPlayerTravelData(const uint16 InFromDSPort, const uint16 MsgId, const void* Data, const uint16 DataSize)
{
	IS_TS_REP_THREAD()

	if (!IsTriggerEnabled(ERepFun_UniversalTravel)) return;

	ServerReceivedPlayerTravelDataList.AddDefaulted();
	ServerReceivedPlayerTravelDataList[ServerReceivedPlayerTravelDataList.Num() - 1].Init(InFromDSPort, MsgId, Data, DataSize);
}

void FTsRepRunnable::PushCommonPendingData(const ECommonPendingDataType InType, const void* InData, const uint16 InDataSize)
{
	FCommonPendingData* NewData = new FCommonPendingData(InType, InData, InDataSize);
	// Route connection-lifecycle control commands to the priority lane, drained fully every tick
	// before the data lane, so cleanup ops (Add/Remove/Disconnect) never stall behind high-volume
	// data commands. See IsQueueControlLifecycleCommand / PendingControlPendingDataList.
	if (IsQueueControlLifecycleCommand(InType))
	{
		PendingControlPendingDataList.Push(NewData);
	}
	else
	{
		PendingCommonPendingDataList.Push(NewData);
	}
}

void FTsRepRunnable::RouterPushCommonPendingData(ECommonPendingDataType InType, const void* InData, uint16 InDataSize)
{
	PendingRouterCommonPendingDataList.Push(new FCommonPendingData(InType, InData, InDataSize));
}

void FTsRepRunnable::PushUniversalData(const ERouterTransferDataType InDataType, uint16 InToDSPort, const FNetworkGUID& InNetGUID, const void* InData, const SIZE_T InDataSize)
{
	PendingToSentUniversalDataList.Push(
		new FServerSideUniversalData
		{
			InDataType,
			InToDSPort,
			InNetGUID,
			InData,
			InDataSize
		});
}

void FTsRepRunnable::PushDeNetGUIDData(const uint16 InFromDSPort, const FNetworkGUID& InNetGUID, const uint64 InPlayerUniqueId)
{
	if (!EnsureAlwaysMsgf(InNetGUID.ObjectId < TNumericLimits<NETWORK_GUID_TYPE_OVERRIDE>::Max(), TEXT("ObjectId: %llu"), InNetGUID.ObjectId)) return;
	FTsRepWriter TsRepWriterDeNetGUID;
	TsRepWriterDeNetGUID << InFromDSPort;
	TsRepWriterDeNetGUID << InNetGUID;
	check(InNetGUID.IsValid());
	const auto AddedBytes = PushRawData(TsRepWriterDeNetGUID.GetData(), TsRepWriterDeNetGUID.GetDataSize(), 0, InPlayerUniqueId, EServerRawDataType::DataType_DeNetGUID, TSREP_DEBUG_STR(FObjGUIDCacheData::Get().GetObjName(InNetGUID)) true, HIGH_PRIORITY);
	STAT_ADDITION(SentDeNetGUIDBytes, AddedBytes)
}

void FTsRepRunnable::PushServerRPCAckedData(const PLAYER_UNIQUE_TYPE InPlayerUniqueId, uint16 InRPCMsgId, REL_RPCID_TYPE InRPCIDPendingAcked)
{
	FTsRepWriter TsRepWriterServerRPCAcked;
	TsRepWriterServerRPCAcked << InRPCMsgId;
	TsRepWriterServerRPCAcked << InRPCIDPendingAcked;
	PushRawData(TsRepWriterServerRPCAcked.GetData(), TsRepWriterServerRPCAcked.GetDataSize(), 0, InPlayerUniqueId, EServerRawDataType::DataType_ServerRPCAcked, TSREP_DEBUG_STR(FString::Printf(TEXT("%u"), InRPCMsgId)) false, HIGH_PRIORITY);
}

void FTsRepRunnable::PushObjServerRPCAckedData(const PLAYER_UNIQUE_TYPE InPlayerUniqueId, uint16 InRPCMsgId, REL_RPCID_TYPE InRPCIDPendingAcked)
{
	FTsRepWriter TsRepWriterObjServerRPCAcked;
	TsRepWriterObjServerRPCAcked << InRPCMsgId;
	TsRepWriterObjServerRPCAcked << InRPCIDPendingAcked;
	PushRawData(TsRepWriterObjServerRPCAcked.GetData(), TsRepWriterObjServerRPCAcked.GetDataSize(), 0, InPlayerUniqueId, EServerRawDataType::DataType_ObjServerRPCAcked, TSREP_DEBUG_STR(FString::Printf(TEXT("%u"), InRPCMsgId)) false, HIGH_PRIORITY);
}

// Returns true when a property resend should enter the worker queue and records the accepted send.
// Explicit client recovery must bypass the routine duplicate-send cache: the initial replication
// populated this cache only moments before the client could discover a missing reliable property.
// Kept as a small free function so automation tests exercise the production decision directly.
bool ShouldQueueObjectPropertyResend(TMap<FUInt96, double>& LastPushTimes, const FUInt96& Key,
	const double CurrentTimeSeconds, const double CacheThresholdSeconds, const bool bBypassResendCache)
{
	double* LastPushTime = LastPushTimes.Find(Key);
	if (!LastPushTime || bBypassResendCache ||
		CurrentTimeSeconds - *LastPushTime >= CacheThresholdSeconds)
	{
		LastPushTimes.Add(Key, CurrentTimeSeconds);
		return true;
	}
	return false;
}

void FTsRepRunnable::RequestResendObjectProperties(const PLAYER_UNIQUE_TYPE InPlayerUniqueId, const uint32 InObjectUniqueId,
	const int32 InRetryCount, const uint64 InEndpointGeneration, const uint64 InPrimarySessionToken,
	const bool bBypassResendCache)
{
	if ((InEndpointGeneration == 0) != (InPrimarySessionToken == 0))
	{
		return;
	}
	auto QueueRequest = [&]()
	{
		if (IsTriggerInRange(ERepFun_ObjPlayer_Tier1, ERepFun_ObjPlayer_TierMax) || IsTriggerEnabled(ERepFun_RPCs))
		{
			const double CurrentTimeSeconds = FPlatformTime::Seconds();
			const FUInt96 Key{ InPlayerUniqueId, InObjectUniqueId };
			if (!ShouldQueueObjectPropertyResend(sCachedPlayerObjsLastPushingTime, Key, CurrentTimeSeconds,
				GObjectResendCacheTimeThreshold, bBypassResendCache))
			{
				return;
			}
			PendingToResendObjectPropertiesList.Push(new FServerResendObjectPropertiesData{
				InPlayerUniqueId, InObjectUniqueId, InRetryCount,
				InEndpointGeneration, InPrimarySessionToken });
			UE_LOG(LogTsRepThread, Log, TEXT("%s Resend Obj(%s) to Player: %llu(%s), ObjId: %d, RetryCount: %d, ExplicitRecovery: %s"), ANSI_TO_TCHAR(__FUNCTION__),
				*FObjGUIDCacheData::Get().GetObjName(InObjectUniqueId),
				InPlayerUniqueId,
				*FTsRepUtils::GetIPAndPortFromUniqueNumber(InPlayerUniqueId),
				InObjectUniqueId,
				InRetryCount,
				bBypassResendCache ? TEXT("true") : TEXT("false"));
		}
	};
	if (InEndpointGeneration == 0)
	{
		QueueRequest();
	}
	else
	{
		WithEndpointRouteActive(
			InPlayerUniqueId, InEndpointGeneration, InPrimarySessionToken, QueueRequest);
	}
}

void FTsRepRunnable::RequestResendObjectsProperties(const PLAYER_UNIQUE_TYPE InPlayerUniqueId,
	const TArray<OBJECT_UNIQUE_TYPE> InObjectUniqueIds, const int32 InRetryCount,
	const uint64 InEndpointGeneration, const uint64 InPrimarySessionToken,
	const bool bBypassResendCache)
{
	if ((InEndpointGeneration == 0) != (InPrimarySessionToken == 0))
	{
		return;
	}
	auto QueueRequest = [&]()
	{
		if (IsTriggerInRange(ERepFun_ObjPlayer_Tier1, ERepFun_ObjPlayer_TierMax) || IsTriggerEnabled(ERepFun_RPCs))
		{
			const double CurrentTimeSeconds = FPlatformTime::Seconds();
			TArray<OBJECT_UNIQUE_TYPE> FinalObjectUniqueIds = InObjectUniqueIds;
			for (int32 i = FinalObjectUniqueIds.Num() - 1; i >= 0; --i)
			{
				if (InvalidArchiveObjs.Contains(FinalObjectUniqueIds[i]))
				{
					FinalObjectUniqueIds.RemoveAt(i);
					continue;
				}
				const FUInt96 Key{ InPlayerUniqueId, FinalObjectUniqueIds[i]};
				if (!ShouldQueueObjectPropertyResend(sCachedPlayerObjsLastPushingTime, Key, CurrentTimeSeconds,
					GObjectResendCacheTimeThreshold, bBypassResendCache))
				{
					FinalObjectUniqueIds.RemoveAt(i);
				}
			}
			if (FinalObjectUniqueIds.Num() > 0)
			{
				PendingToResendObjectsPropertiesList.Push(new FServerResendObjectsPropertiesData{
					InPlayerUniqueId, FinalObjectUniqueIds,
					InEndpointGeneration, InPrimarySessionToken });
				if (LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID(InPlayerUniqueId))
				{
					UE_LOG(LogTsRepThread, Log, TEXT("%s %s Resend %d Objs to Player: %llu(%s), RetryCount: %d, ExplicitRecovery: %s"),
						*ThreadName, ANSI_TO_TCHAR(__FUNCTION__), FinalObjectUniqueIds.Num(), InPlayerUniqueId,
						*FTsRepUtils::GetIPAndPortFromUniqueNumber(InPlayerUniqueId), InRetryCount,
						bBypassResendCache ? TEXT("true") : TEXT("false"))
				}
			}
		}
	};
	if (InEndpointGeneration == 0)
	{
		QueueRequest();
	}
	else
	{
		WithEndpointRouteActive(
			InPlayerUniqueId, InEndpointGeneration, InPrimarySessionToken, QueueRequest);
	}
}

void FTsRepRunnable::PushObjNetGUIDPairData(const uint32 ObjectUniqueId,
	const FTsRepNetGUIDPairData& InObjNetGUIDPairData)
{
	PendingObjNetGUIDPairDataList.Push(new FObjNetGUIDPairData { ObjectUniqueId, InObjNetGUIDPairData });
}

void FTsRepRunnable::PushClientRPCData(const uint64 PlayerUniqueId, uint16 InMsgId, const TArray<uint8>& Value, const ETsRPCReliability InReliability)
{
	uint64 EndpointGeneration = 0;
	uint64 PrimarySessionToken = 0;
	if (!CaptureTargetedRPCSession(
		PlayerUniqueId, EndpointGeneration, PrimarySessionToken))
	{
		return;
	}
	const TArray<FTsRepNetGUIDPairData> InNetGUIDs;
	// GetMsgIdName takes a lock and the label is tooling-only, so both stay out of Shipping.
	auto* PendingData = new FTsRPCData { PlayerUniqueId, InMsgId, Value.GetData(), static_cast<uint32>(Value.Num()), InReliability, InNetGUIDs
		TSREP_DEBUG_STR_TAIL(FString::Printf(TEXT("PlayerSpecificRPC_%s(%u)_%s"), *FTsRepRPCArchive::GetMsgIdName(InMsgId), InMsgId, InReliability != ETsRPCReliability::Unreliable ? TEXT("Rel") : TEXT("Unrel")))
	};
	PendingData->EndpointGeneration = EndpointGeneration;
	PendingData->PrimarySessionToken = PrimarySessionToken;
	PendingClientRPCDataList.Push(PendingData);
}

void FTsRepRunnable::PushObjClientRPCData(const uint64 PlayerUniqueId, const uint32 ObjectUniqueId, const uint16 InMsgId, const void* Value, const SIZE_T InValueSize, const ETsRPCReliability InReliability,
	const TArray<FTsRepNetGUIDPairData>& InNetGUIDs TSREP_DEBUG_STR_PARAM_TAIL)
{
	uint64 EndpointGeneration = 0;
	uint64 PrimarySessionToken = 0;
	if (!CaptureTargetedRPCSession(
		PlayerUniqueId, EndpointGeneration, PrimarySessionToken))
	{
		return;
	}
	auto* PendingData = new FTsRPCData2 { PlayerUniqueId, ObjectUniqueId, InMsgId, Value, InValueSize, InReliability, InNetGUIDs TSREP_DEBUG_STR_TAIL(InDebugStr) };
	PendingData->EndpointGeneration = EndpointGeneration;
	PendingData->PrimarySessionToken = PrimarySessionToken;
	PendingObjClientRPCDataList.Push(PendingData);
}

void FTsRepRunnable::PushObjNetMulticastRPCData(const uint32 ObjectUniqueId, const uint16 InMsgId, const void* Value, const SIZE_T InValueSize,
	const ETsRPCReliability InReliability,
	const TArray<FTsRepNetGUIDPairData>& InNetGUIDs TSREP_DEBUG_STR_PARAM_TAIL)
{
	PendingObjNetMulticastRPCDataList.Push(new FTsRPCData { ObjectUniqueId, InMsgId, Value, InValueSize, InReliability, InNetGUIDs TSREP_DEBUG_STR_TAIL(InDebugStr) });
}

void FTsRepRunnable::PushObjSimulatedNetMulticastRPCData(const OBJECT_UNIQUE_TYPE ObjectUniqueId, uint16 InMsgId, const void* Value, const SIZE_T InValueSize, ETsRPCReliability InReliability, const TArray<FTsRepNetGUIDPairData>& InNetGUIDs TSREP_DEBUG_STR_PARAM_TAIL)
{
	PendingObjSimulatedNetMulticastRPCDataList.Push(new FTsRPCData{ ObjectUniqueId, InMsgId, Value, InValueSize, InReliability, InNetGUIDs TSREP_DEBUG_STR_TAIL(InDebugStr) });
}

void FTsRepRunnable::RegisterNetGUIDsToObjSpecificRPC(const OBJECT_UNIQUE_TYPE ObjectUniqueId, TArray<FTsRepNetGUIDPairData>& InNetGUIDs)
{
	PendingRegisterNetGUIDForObjSpecificRPC.Push(new FObjNetGUIDBatchPairData{ ObjectUniqueId, InNetGUIDs });
}

void FTsRepRunnable::AddObjGUIDPairData(const uint32 InUniqueObjID, const FTsRepNetGUIDPairData& InObjGUIDPairData)
{
	// Remove Existing...
	FTsRep::Instance().ClientTsRepNetGUID()->Remove(InObjGUIDPairData.NetGUID);
	// Fan directly to all threads. The old path pushed C_AddObjGUIDPairData to the Main thread only,
	// and Main's case handler re-emitted the same pair as C_AddTsRepNetGUIDPairData via
	// PUSH_2_PARAMS_ALL_THREADS. That relay doubled Main's queue load (N C_AddObjGUIDPairData +
	// N self-fan C_AddTsRepNetGUIDPairData) at every connect/map-load and was the depthPeak=1462
	// AddTsRepNetGUIDPairData:5620 spike root cause. The game thread already holds the pair data and
	// the fan macro is safe to call here (it just serializes into each thread's lock-free queue), so
	// skip the Main relay hop entirely. See AddTsRepNetGUIDPairData for the fan.
	AddTsRepNetGUIDPairData(InUniqueObjID, InObjGUIDPairData);
}

void FTsRepRunnable::RegisterTsRepArchive(const OBJECT_UNIQUE_TYPE InUniqueObjID, const FTsRepArchive& TemplateArchive)
{
	check(IsTriggerInRange(ERepFun_ObjPlayer_Tier1, ERepFun_ObjPlayer_TierMax))
	{
		PendingTsRepArchiveList.Push(new FServerTsRepArchiveInitData{ InUniqueObjID, TemplateArchive });
	}
}

void FTsRepRunnable::RemoveObjRelevancy(const uint64 InPlayerUniqueId, const uint32 InUniqueObjID)
{
	PendingRemovalObjRelevancyList.Push(new FServerRemoveObjRelevancyData { InPlayerUniqueId, InUniqueObjID });
}

void FTsRepRunnable::SaveConnectionToObjUniqueId(const uint64 InPlayerUniqueId, const uint32 InUniqueObjID)
{
	PushCommonPendingDataWith2Params(C_SaveConnectionToObjUniqueId, InPlayerUniqueId, InUniqueObjID, ERepFun_Variables);
}

void FTsRepRunnable::RequestResetClientObjDataStreamOnTravel(const PLAYER_UNIQUE_TYPE InPlayerUniqueId)
{
	// Reliability / cached-raw state lives on the Main rep thread, so route there exclusively.
	PushCommonPendingDataWith1Params(C_ResetClientObjDataStreamOnTravel, InPlayerUniqueId, ERepFun_Main);
}

/*void FTsRepRunnable::SavedObjConnectionRelevancy(const uint64 PlayerUniqueID, const uint32 InObjUniqueId,
	uint64 InCurrentFrameCounter, const FVector& InLocation)
{
	FTsRep::CurrentFrameCounter = InCurrentFrameCounter > FTsRep::CurrentFrameCounter ? InCurrentFrameCounter : FTsRep::CurrentFrameCounter;
	// Broadcast to ALL Threads.
	ROUTER_PUSH_4_PARAMS_ALL_THREADS(C_ServerBroadcastClientsAddRelevancyObjWithLocation, PlayerUniqueID, InObjUniqueId, InCurrentFrameCounter, InLocation);
}

void FTsRepRunnable::SavePlayerLocation(const uint64 PlayerUniqueID, const FVector& InLocation)
{
	PUSH_2_PARAMS_ALL_THREADS(C_SavePlayerLocation, PlayerUniqueID, InLocation)
}*/

void FTsRepRunnable::RemovePlayerLocation(
	const uint64 PlayerUniqueID,
	const uint64 EndpointGeneration,
	const uint64 EndpointPrimarySessionToken,
	const uint64 CleanupPrimarySessionToken)
{
	PUSH_4_PARAMS_ALL_THREADS(
		C_RemoveGridLocation, PlayerUniqueID, EndpointGeneration,
		EndpointPrimarySessionToken, CleanupPrimarySessionToken)
}

void FTsRepRunnable::AddTsRepNetGUIDPairData(const uint32 InObjUniqueId, const FTsRepNetGUIDPairData& InTsRepNetGUIDPairData)
{
	check(InTsRepNetGUIDPairData.NetGUID.IsValid())
	PUSH_2_PARAMS_ALL_THREADS(C_AddTsRepNetGUIDPairData, InObjUniqueId, InTsRepNetGUIDPairData)
}

void FTsRepRunnable::RemoveTsRepNetGUIDPairData(const uint32 InObjUniqueId)
{
	PUSH_1_PARAMS_ALL_THREADS(C_RemoveTsRepNetGUIDPairData, InObjUniqueId)
}

void FTsRepRunnable::RemoveNetGUIDObjUniqueIdPairData(const FNetworkGUID& InNetGUID)
{
	PUSH_1_PARAMS_ALL_THREADS(C_RemoveNetGUIDObjUniqueIdPairData, InNetGUID)
}

// GenerateMissingPacketIds is now defined in the header file as a template function

void FTsRepRunnable::CacheNetConnection(UNetConnection* InNetConnection, bool bAdd)
{
	check(IsRunningDedicatedServer());
	const UGameNetConnection* GameNetConnection = Cast<UGameNetConnection>(InNetConnection);
	const PLAYER_UNIQUE_TYPE UniquePlayerId = GameNetConnection ? GameNetConnection->LocalPlayerId : 0;
	if (UniquePlayerId == 0)
	{
		UE_LOG(LogTsRepThread, Error, TEXT("Refusing to cache a primary connection without an opaque PlayerId."));
		return;
	}
	const uint64 PrimarySessionToken = GameNetConnection
		? GameNetConnection->TsRepPrimarySessionToken
		: 0;
	PendingConnectionOpList.Push(new FServerConnectionOp(
		bAdd, UniquePlayerId, PrimarySessionToken));
}

void FTsRepRunnable::ClearObj(const uint32 InObjUniqueId)
{
	if (IsRunningDedicatedServer())
	{
		if (IsTriggerEnabled(ERepFun_UniversalTravel))
		{
			PendingClearObjFromClientList.Push(new FTsRepDeNetGUIDData { InObjUniqueId });
		}
		for (const auto NetType : FTsRep::Thread().GetActiveObjPlayerThreadTypes())
		{
			FTsRep::Thread()[NetType]->RemoveObjTsRepArchive(InObjUniqueId);
		}
	}
}

bool FTsRepRunnable::AddObjSpecifyTsRepArchive(OBJECT_UNIQUE_TYPE InObjUniqueID)
{
	check(IsTriggerInRange(ERepFun_ObjPlayer_Tier1, ERepFun_ObjPlayer_TierMax))
	if (!TsRepArchiveList_ObjSpecify.Contains(InObjUniqueID))
	{
		TsRepArchiveList_ObjSpecify.Add(InObjUniqueID, MakeShareable(new FTsRepArchive()));
// Add an active object and update the count used to adjust the batch threshold.
		++NumActiveObjs;
	}
	return true;
}

bool FTsRepRunnable::AddPlayerSpecifyTsRepArchive(const PLAYER_UNIQUE_TYPE InPlayerUniqueId)
{
	check(IsTriggerEnabled(ERepFun_Variables));
	if (!HashmapPlayerUniqueId2ObjUniqueId.Contains(InPlayerUniqueId))
	{
		return false;
	}
	OBJECT_UNIQUE_TYPE ObjUniqueId = HashmapPlayerUniqueId2ObjUniqueId[InPlayerUniqueId];
	if (!TsRepArchiveList_PlayerSpecify.Contains(ObjUniqueId))
	{
		/*
		TArray<PLAYER_UNIQUE_TYPE> Keys;
		// Get PlayerUniqueIds from the Existing Data Set.
		TsRepArchiveList_PlayerSpecify.GetKeys(Keys);
		// Iterate through Caching infos.
		for (auto& Item : HashmapUniquePlayerId2ObjUniqueId)
		{
			if (Item.Value.Contains(TPair<uint64, bool>(InPlayerUniqueId, false)))
			{
				// Found Caching relevancy.
				for (auto& Pair : Item.Value)
				{
					auto CachesPlayerUniqueId = Pair.Key;
					if (Keys.Contains(CachesPlayerUniqueId) && CachesPlayerUniqueId != InPlayerUniqueId)
					{
						// Found old Data for TsRepArchive.
						// Don't need to Create new One.
						// Just replace it with The Old data.
						TsRepArchiveList_PlayerSpecify.Add(InPlayerUniqueId) = TsRepArchiveList_PlayerSpecify[CachesPlayerUniqueId];
						// Remove the Old one's Ref.
						const int32 OldCount = TsRepArchiveList_PlayerSpecify.Num();
						FTsRep::Task().AddDelayTask([CachesPlayerUniqueId]()
							{
								FTsRep::Thread()[ERepFun_Variables]->RemovePlayerTsRepArchive(CachesPlayerUniqueId);
							});
						// Marked as Killed.
						Pair.Value = true;
						FString Ip1, Ip2;
						uint16 Port1, Port2;
						FTsRepUtils::GetIPAndPortFromUniqueNumber(InPlayerUniqueId, Ip1, Port1);
						FTsRepUtils::GetIPAndPortFromUniqueNumber(CachesPlayerUniqueId, Ip2, Port2);
						UE_LOG(LogTsRepThread, Warning, TEXT("%s Found Ref ObjUniqueId[%d] for PlayerUniqueId[%llu](%s:%u), Re-use the Old TsRepArchive, and also try to Remove old PlayerUniqueId[%llu](%s:%u). TsRepArchiveList_PlayerSpecify Count %d > %d."),
							ANSI_TO_TCHAR(__FUNCTION__),
							Item.Key,
							InPlayerUniqueId,
							*Ip1, Port1,
							CachesPlayerUniqueId,
							*Ip2, Port2,
							OldCount,
							TsRepArchiveList_PlayerSpecify.Num());
						return true;
					}
				}
			}
			else if (Item.Value.Contains(TPair<uint64, bool>(InPlayerUniqueId, true)))
			{
				return false;
			}
		}*/
		const auto TsRepArchive = new FTsRepArchive();
		TsRepArchive->CopyFrom(*FTsRep::Instance().SharedPrivateRepArchive());
		// TsRepArchiveList_PlayerSpecify.Add(InPlayerUniqueId) = MakeShareable(TsRepArchive);
		TsRepArchiveList_PlayerSpecify.Add(ObjUniqueId) = MakeShareable(TsRepArchive);
	}
	return true;
}

void FTsRepRunnable::ClearPlayerRouteBoundRPCArchive(
	const PLAYER_UNIQUE_TYPE InPlayerUniqueId)
{
	if (TSharedPtr<FTsRepRPCArchive>* PlayerRPCArchive =
		TsRPCArchiveList_PlayerSpecify.Find(InPlayerUniqueId))
	{
		(*PlayerRPCArchive)->ClearData();
	}
	TsRPCArchiveList_PlayerSpecify.Remove(InPlayerUniqueId);
}

void FTsRepRunnable::PreparePlayerRouteBoundRPCState(
	const PLAYER_UNIQUE_TYPE InPlayerUniqueId,
	const uint64 InPrimarySessionToken,
	const uint64 InEndpointGeneration,
	const bool bAllowPreRoutePromotion)
{
	if (InPrimarySessionToken == 0)
	{
		return;
	}

	FTsRPCArchivePrimarySessionBinding& Binding =
		TsRPCArchivePrimarySessionBindings.FindOrAdd(InPlayerUniqueId);
	Binding.PrepareForRoute(
		InPrimarySessionToken,
		InEndpointGeneration,
		bAllowPreRoutePromotion,
		[&]()
		{
			ClearPlayerRouteBoundRPCArchive(InPlayerUniqueId);
		});
}

void FTsRepRunnable::ResetPlayerWireSessionReplicationState(
	const PLAYER_UNIQUE_TYPE InPlayerUniqueId)
{
	for (const auto& Item : TsRepArchiveList_ObjSpecify)
	{
		Item.Value->RemoveAcked(InPlayerUniqueId);
	}
	if (const OBJECT_UNIQUE_TYPE* PlayerObjUniqueId =
		HashmapPlayerUniqueId2ObjUniqueId.Find(InPlayerUniqueId))
	{
		if (const TSharedPtr<FTsRepArchive>* PlayerArchive =
			TsRepArchiveList_PlayerSpecify.Find(*PlayerObjUniqueId))
		{
			(*PlayerArchive)->RemoveAcked(InPlayerUniqueId);
		}
	}
	if (IsTriggerEnabled(ERepFun_Variables))
	{
		FTsRep::Instance().GlobalRepArchive()->RemoveAcked(InPlayerUniqueId);
	}

	CachedObjDataWriterMap.Remove(InPlayerUniqueId);
	CachedGlobalDataWriterMap.Remove(InPlayerUniqueId);
	CachedPlayerSpecifyDataWriterMap.Remove(InPlayerUniqueId);
	FObjGUIDCacheData::Get().RemoveRelevancy(InPlayerUniqueId);
	FTsRep::Instance().ClientTsRepNetGUID()->Clear(InPlayerUniqueId);
}

void FTsRepRunnable::ResetPlayerRouteBoundRPCStateForCleanup(
	const PLAYER_UNIQUE_TYPE InPlayerUniqueId,
	const uint64 InEndpointGeneration,
	const uint64 InEndpointPrimarySessionToken,
	const uint64 InCleanupPrimarySessionToken)
{
	if (const FTsRPCArchivePrimarySessionBinding* Binding =
		TsRPCArchivePrimarySessionBindings.Find(InPlayerUniqueId))
	{
		if (!Binding->CanResetForCleanup(
			InEndpointPrimarySessionToken,
			InEndpointGeneration,
			InCleanupPrimarySessionToken))
		{
			// C_RemoveTsRepArchive invokes this function only inside
			// WithEndpointRouteCleanupAuthority. That outer lease holds the lifecycle mutex and
			// proves that the cleanup primary is still latest, so a binding that does not match
			// the authorized route cannot belong to a live successor. Treat it as stale diagnostic
			// state instead of retaining both maps forever. A successor registering before this
			// command drains revokes the outer lease and never reaches this function.
			UE_LOG(LogTsRepThread, VeryVerbose,
				TEXT("%s Retiring stale player RPC archive binding for PlayerUniqueId[%llu]: "
					 "binding primary[%llu] generation[%llu], cleanup endpoint primary[%llu] "
					 "generation[%llu], cleanup primary[%llu]."),
				ANSI_TO_TCHAR(__FUNCTION__),
				InPlayerUniqueId,
				Binding->GetPrimarySessionToken(),
				Binding->GetEndpointGeneration(),
				InEndpointPrimarySessionToken,
				InEndpointGeneration,
				InCleanupPrimarySessionToken);
		}
	}
	ClearPlayerRouteBoundRPCArchive(InPlayerUniqueId);
	TsRPCArchivePrimarySessionBindings.Remove(InPlayerUniqueId);
}

void FTsRepRunnable::ResetPlayerSessionStateForReplacement(
	const PLAYER_UNIQUE_TYPE InPlayerUniqueId,
	const uint64 InPrimarySessionToken)
{
	// The new Add runs in the priority lane. It can therefore overtake the predecessor's data-lane
	// teardown; publishing this route replaces the predecessor's exact removal tombstone. Reset all
	// player/session-scoped producer state here, before installing the replacement client, so the new
	// client cannot inherit "already acked/sent" state from the old one.
	if (const OBJECT_UNIQUE_TYPE* PlayerObjUniqueId =
		HashmapPlayerUniqueId2ObjUniqueId.Find(InPlayerUniqueId))
	{
		TsRepArchiveList_PlayerSpecify.Remove(*PlayerObjUniqueId);
		HashmapPlayerUniqueId2ObjUniqueId.Remove(InPlayerUniqueId);
	}

	for (const auto& Item : TsRepArchiveList_ObjSpecify)
	{
		Item.Value->RemoveAcked(InPlayerUniqueId);
	}
	if (IsTriggerEnabled(ERepFun_Variables))
	{
		FTsRep::Instance().GlobalRepArchive()->RemoveAcked(InPlayerUniqueId);
	}
	FObjGUIDCacheData::Get().RemoveRelevancy(InPlayerUniqueId);

	// The caller prepares the generation-aware RPC binding before entering this broad reset. That
	// preserves pre-route/early-new-route records while discarding only the predecessor archive.
	CachedObjDataWriterMap.Remove(InPlayerUniqueId);
	CachedGlobalDataWriterMap.Remove(InPlayerUniqueId);
	CachedPlayerSpecifyDataWriterMap.Remove(InPlayerUniqueId);
	FTsRep::Instance().ClientTsRepNetGUID()->Clear(InPlayerUniqueId);

	// Deep teardown normally removes objects owned by the disconnected player. When a newer primary
	// wins first, discard the predecessor's worker-side archives now. Unreal's connection/channel
	// cleanup remains responsible for the actual actor lifetime on the game thread.
	TArray<OBJECT_UNIQUE_TYPE> OwnedObjectIds;
	for (const auto& Pair : FObjGUIDCacheData::Get().ObjectGUIDLookupMap)
	{
		if (Pair.Value.OwnerPlayerUniqueId == InPlayerUniqueId)
		{
			OwnedObjectIds.Add(Pair.Key);
		}
	}
	for (const OBJECT_UNIQUE_TYPE OwnedObjectId : OwnedObjectIds)
	{
		if (TsRepArchiveList_ObjSpecify.Remove(OwnedObjectId) > 0 && NumActiveObjs > 0)
		{
			--NumActiveObjs;
		}
		TsRepArchiveList_PlayerSpecify.Remove(OwnedObjectId);
		if (TSharedPtr<FTsRepRPCArchive>* ObjRPCArchive =
			TsRPCArchiveList_ObjSpecify.Find(OwnedObjectId))
		{
			(*ObjRPCArchive)->ClearData();
		}
		ActiveObjSpecifyRPCArchiveIds.Remove(OwnedObjectId);
		TsRPCArchiveList_ObjSpecify.Remove(OwnedObjectId);
		InvalidArchiveObjs.Remove(OwnedObjectId);
		FTsRepUtils::RemoveLocation(OwnedObjectId);
		FObjGUIDCacheData::Get().Remove(OwnedObjectId);
	}

	auto IsForPlayer = [InPlayerUniqueId](const FUInt96& Key)
	{
		return (static_cast<uint64>(Key.GetMid()) << 32 | Key.GetLow()) ==
			InPlayerUniqueId;
	};
	for (auto It = sCachedPlayerObjsLastPushingTime.CreateIterator(); It; ++It)
	{
		if (IsForPlayer(It.Key()))
		{
			It.RemoveCurrent();
		}
	}
	for (auto It = sRecentResendObjPropertiesMap.CreateIterator(); It; ++It)
	{
		if (IsForPlayer(It.Key()))
		{
			It.RemoveCurrent();
		}
	}
	CachedBatchPlayerGridLocations.RemoveAll(
		[InPlayerUniqueId](const FPlayerUniqueIdVectorPair& Pair)
		{
			return Pair.PlayerUniqueId == InPlayerUniqueId;
		});

	if (TArray<FServerSideData*>* DeferredData =
		PendingToSendWhenFinishHandshake.Find(InPlayerUniqueId))
	{
		for (int32 Index = DeferredData->Num() - 1; Index >= 0; --Index)
		{
			FServerSideData* Item = (*DeferredData)[Index];
			if (Item->PrimarySessionToken != InPrimarySessionToken)
			{
				delete Item;
				DeferredData->RemoveAtSwap(Index, 1, EAllowShrinking::No);
			}
		}
		if (DeferredData->IsEmpty())
		{
			PendingToSendWhenFinishHandshake.Remove(InPlayerUniqueId);
		}
	}
	NetLagServerDeferredQueue.RemoveAll(
		[InPlayerUniqueId, InPrimarySessionToken](const FNetLagDeferredServerEntry& Entry)
		{
			return Entry.ToPlayerUniqueId == InPlayerUniqueId &&
				Entry.PrimarySessionToken != InPrimarySessionToken;
		});

	CachedPlayerMissingDividedPackets.Remove(InPlayerUniqueId);
	DeferredDividedResendMap.Remove(InPlayerUniqueId);
	DeferredRawResendMap.Remove(InPlayerUniqueId);
	PlayerLastPacketSentTimeMap.Remove(InPlayerUniqueId);
	CachedPlayerWatermarkErrors.Remove(InPlayerUniqueId);
	PlayerMissingPacketStatsMap.Remove(InPlayerUniqueId);
	LargeRawGapObservations.Remove(InPlayerUniqueId);
	LargeRawGapKickPending.Remove(InPlayerUniqueId);
	CachedPlayerNoSocketErrorLastLog.Remove(InPlayerUniqueId);
	NoSocketResyncDispatched.Remove(InPlayerUniqueId);
	CachedPlayerPendingHandshakeCapLastLog.Remove(InPlayerUniqueId);
	RecentlyDisconnectClientConnections.Remove(InPlayerUniqueId);
}

bool FTsRepRunnable::DoRemoveTsRepArchive(
	const PLAYER_UNIQUE_TYPE InPlayerUniqueId,
	const uint64 EndpointGeneration,
	const uint64 EndpointPrimarySessionToken,
	const uint64 CleanupPrimarySessionToken)
{
	int32 Count = 0;
	if (IsTriggerEnabled(ERepFun_Variables))
	{
		// Find Player Specify...
		// Don't need to remove for Re-Login.
		if (!GIsKeepPlayerTsRepArchiveWhenDisconnectedEnabled || FServerBroadcastClientsData::Get().GetPlayerLocation(InPlayerUniqueId).IsZero())
		{
			if (HashmapPlayerUniqueId2ObjUniqueId.Contains(InPlayerUniqueId))
			{
				TsRepArchiveList_PlayerSpecify.Remove(HashmapPlayerUniqueId2ObjUniqueId[InPlayerUniqueId]);
			}
			// TsRepArchiveList_PlayerSpecify.Remove(InPlayerUniqueId);
		}
	}
	// Obj Specify.
	PUSH_4_PARAMS_ALL_THREADS(
		C_RemoveByPlayerUniqueIdToALL,
		InPlayerUniqueId,
		EndpointGeneration,
		EndpointPrimarySessionToken,
		CleanupPrimarySessionToken);
	// Remove from Grids.
	FTsRepUtils::RemoveLocation(InPlayerUniqueId);
	CachedBatchPlayerGridLocations.RemoveAll([InPlayerUniqueId](const FPlayerUniqueIdVectorPair& Pair)
	{
		return Pair.PlayerUniqueId == InPlayerUniqueId;
	});
	// Game Thread.
	AsyncTask(ENamedThreads::GameThread,
		[InPlayerUniqueId, EndpointGeneration, EndpointPrimarySessionToken,
			CleanupPrimarySessionToken]()
	{
		WithEndpointRouteCleanup(
			InPlayerUniqueId,
			EndpointGeneration,
			EndpointPrimarySessionToken,
			CleanupPrimarySessionToken,
			[&]()
			{
				// Clear Caches.
				FTsRepUtils::ClearPlayerUniqueIdCaches(InPlayerUniqueId);
				// Remove from Grids.
				FTsRepUtils::RemoveLocation(InPlayerUniqueId);
			});
	});
	// No need to Find Obj Free.
	return Count > 0;
}

void FTsRepRunnable::RemoveObjTsRepArchive(const uint32 InObjUniqueId)
{
	check(IsTriggerInRange(ERepFun_ObjPlayer_Tier1, ERepFun_ObjPlayer_TierMax))
	PendingRemoveTsRepArchiveList.Push(new FServerObjectToRemoveData { InObjUniqueId, EServerRawDataType::DataType_ObjSpecify });
}

void FTsRepRunnable::RemovePlayerTsRepArchive(const PLAYER_UNIQUE_TYPE InPlayerUniqueId)
{
	PendingRemoveTsRepArchiveList.Push(new FServerObjectToRemoveData{ InPlayerUniqueId, EServerRawDataType::DataType_PlayerSpecify });
}

FTsRepArchive* FTsRepRunnable::GetObjSpecifyTsRepArchive(const OBJECT_UNIQUE_TYPE InObjUniqueID)
{
	IS_TS_REP_THREAD()
	check(IsTriggerInRange(ERepFun_ObjPlayer_Tier1, ERepFun_ObjPlayer_TierMax))
	AddObjSpecifyTsRepArchive(InObjUniqueID);
// C_MarkObjBegunPlay can arrive before the Archive is created, leaving the object in
// InvalidArchiveObjs. Once the Archive exists, call MarkBegunPlay again and clear the
// invalid flag; otherwise the data would never be sent to the client.
	if (InvalidArchiveObjs.Contains(InObjUniqueID))
	{
		TsRepArchiveList_ObjSpecify[InObjUniqueID]->MarkBegunPlay();
		InvalidArchiveObjs.Remove(InObjUniqueID);
	}
	return TsRepArchiveList_ObjSpecify[InObjUniqueID].Get();
}

FTsRepArchive* FTsRepRunnable::GetPlayerSpecifyTsRepArchive(const PLAYER_UNIQUE_TYPE InPlayerUniqueId)
{
	IS_TS_REP_THREAD();
	check(IsTriggerEnabled(ERepFun_Variables));
	if (!HashmapPlayerUniqueId2ObjUniqueId.Contains(InPlayerUniqueId))
	{
		return nullptr;
	}
	OBJECT_UNIQUE_TYPE ObjUniqueId = HashmapPlayerUniqueId2ObjUniqueId[InPlayerUniqueId];
	if (!TsRepArchiveList_PlayerSpecify.Contains(ObjUniqueId))
	{
		if (!AddPlayerSpecifyTsRepArchive(InPlayerUniqueId))
		{
			return nullptr;
		}
	}
	return TsRepArchiveList_PlayerSpecify[ObjUniqueId].Get();
}

FTsRepRPCArchive* FTsRepRunnable::GetPlayerSpecifyTsRPCArchive(const uint64 InPlayerUniqueId)
{
	check(IsRunningDedicatedServer() && IsTriggerEnabled(ERepFun_RPCs))
	TSharedPtr<FTsRepRPCArchive>& Archive =
		TsRPCArchiveList_PlayerSpecify.FindOrAdd(InPlayerUniqueId);
	if (!Archive.IsValid())
	{
		Archive = MakeShareable(new FTsRepRPCArchive());
	}
	return Archive.Get();
}

FTsRepRPCArchive* FTsRepRunnable::GetPlayerSpecifyTsRPCArchiveForRoute(
	const uint64 InPlayerUniqueId,
	const uint64 InPrimarySessionToken,
	const uint64 InEndpointGeneration,
	const bool bAllowPreRoutePromotion)
{
	PreparePlayerRouteBoundRPCState(
		InPlayerUniqueId,
		InPrimarySessionToken,
		InEndpointGeneration,
		bAllowPreRoutePromotion);
	return GetPlayerSpecifyTsRPCArchive(InPlayerUniqueId);
}

FTsRepRPCArchive* FTsRepRunnable::GetObjSpecifyTsRPCArchive(const uint32 InObjUniqueID)
{
	check(IsRunningDedicatedServer() && IsTriggerEnabled(ERepFun_RPCs))
	TSharedPtr<FTsRepRPCArchive>& Archive =
		TsRPCArchiveList_ObjSpecify.FindOrAdd(InObjUniqueID);
	if (!Archive.IsValid())
	{
		Archive = MakeShareable(new FTsRepRPCArchive());
	}
	// This private getter is used only by the three immediate Push/PushGUID producer sites in
	// ServerTickPendingData. A future read-only caller may over-mark an empty archive (which
	// Archive5 cleans), but every supported write necessarily marks before adding outbound work.
	ActiveObjSpecifyRPCArchiveIds.Add(InObjUniqueID);
	return Archive.Get();
}

bool FTsRepRunnable::RemoveClientConnection(
	const PLAYER_UNIQUE_TYPE PlayerUniqueId,
	const bool bDeepRemove,
	const uint64 ExpectedEndpointGeneration,
	const uint64 ExpectedPrimarySessionToken,
	const uint64 CleanedPrimarySessionToken)
{
	IS_TS_REP_THREAD()
	if (!IsTriggerEnabled(ERepFun_Connections)) return false;

	FServerBroadcastClientsData& BroadcastClients = FServerBroadcastClientsData::Get();
	if (!BroadcastClients.Contains(PlayerUniqueId))
	{
		return false;
	}
	const uint64 EndpointGeneration =
		BroadcastClients.GetEndpointGeneration(PlayerUniqueId);
	const uint64 PrimarySessionToken =
		BroadcastClients.GetPrimarySessionToken(PlayerUniqueId);
	if ((ExpectedEndpointGeneration != 0 &&
			ExpectedEndpointGeneration != EndpointGeneration) ||
		(ExpectedPrimarySessionToken != 0 &&
			ExpectedPrimarySessionToken != PrimarySessionToken))
	{
		return false;
	}
	const bool bBeganEndpointRemoval = CleanedPrimarySessionToken != 0
		? FTsRep::Cache().BeginEndpointRouteRemovalForPrimaryCleanup(
			PlayerUniqueId,
			EndpointGeneration,
			PrimarySessionToken,
			CleanedPrimarySessionToken)
		: BeginEndpointRemoval(
			PlayerUniqueId, EndpointGeneration, PrimarySessionToken);
	if (!bBeganEndpointRemoval)
	{
		return false;
	}

	// The old per-thread BroadcastClients entry is tuple-owned and must be retired even if a newer
	// primary registers before delayed cleanup drains. This exact-local fan-out is the only teardown
	// effect allowed to survive that registration.
	WithExactEndpointRouteRemoving(
		PlayerUniqueId,
		EndpointGeneration,
		PrimarySessionToken,
		[&]()
		{
			RemoveClientPlayer(PlayerUniqueId, EndpointGeneration, PrimarySessionToken);
		});

	// Every other mutation is player-wide. The tombstone's cleanup authority is compared with the
	// latest primary atomically at execution, so successor pre-route state cannot be erased.
	const uint64 CleanupPrimarySessionToken = CleanedPrimarySessionToken != 0
		? CleanedPrimarySessionToken
		: PrimarySessionToken;
	return WithEndpointRouteCleanup(
		PlayerUniqueId,
		EndpointGeneration,
		PrimarySessionToken,
		CleanupPrimarySessionToken,
		[&]()
		{
			RunPlayerWideConnectionCleanup(
				PlayerUniqueId, bDeepRemove,
				EndpointGeneration, PrimarySessionToken,
				CleanupPrimarySessionToken);
		});
}

bool FTsRepRunnable::RemovePrimarySessionStateWithoutEndpoint(
	const PLAYER_UNIQUE_TYPE PlayerUniqueId,
	const bool bDeepRemove,
	const uint64 CleanedPrimarySessionToken)
{
	IS_TS_REP_THREAD()
	if (!IsTriggerEnabled(ERepFun_Connections) || CleanedPrimarySessionToken == 0)
	{
		return false;
	}

	// Zero generation is a separate cleanup namespace: it can retire state owned by the latest
	// inactive primary without changing the predecessor endpoint tombstone or authorizing any
	// commands that were queued under that predecessor's route tuple.
	return WithEndpointRouteCleanup(
		PlayerUniqueId,
		0,
		0,
		CleanedPrimarySessionToken,
		[&]()
		{
			RunPlayerWideConnectionCleanup(
				PlayerUniqueId, bDeepRemove,
				0, 0, CleanedPrimarySessionToken);
		});
}

void FTsRepRunnable::RunPlayerWideConnectionCleanup(
	const PLAYER_UNIQUE_TYPE PlayerUniqueId,
	const bool bDeepRemove,
	const uint64 CleanupEndpointGeneration,
	const uint64 EndpointPrimarySessionToken,
	const uint64 CleanupPrimarySessionToken)
{
	if (IsActiveNetGUIDResendLimitTest(PlayerUniqueId, ActiveNetGUIDResendLimitTestPair.DSPort, ActiveNetGUIDResendLimitTestPair.NetGUID))
	{
		FinishNetGUIDResendLimitTest(false, TEXT("Player disconnected during the fixture."));
	}

	RecentlyDisconnectClientConnections.Add(PlayerUniqueId);
	// Clear Caching Data for this Client.
	if (PendingToSendWhenFinishHandshake.Contains(PlayerUniqueId))
	{
		auto& DataList = PendingToSendWhenFinishHandshake[PlayerUniqueId];
		for (auto* Item : DataList)
		{
			delete Item;
		}
		DataList.Empty();
	}
	// Remove Reliable Recent PacketId.
	FTsRep::Instance().ResetPacketId(PlayerUniqueId);
	// Remove from TsRepArchives (ALL Threads).
	PUSH_4_PARAMS_ALL_THREADS(
		C_RemoveTsRepArchive, PlayerUniqueId,
		CleanupEndpointGeneration, EndpointPrimarySessionToken,
		CleanupPrimarySessionToken);
	if (bDeepRemove)
	{
		// This will also remove Objs Archives that's owned by this Player.
		PUSH_4_PARAMS_ALL_THREADS(
			C_RemoveObjTsRepArchiveByOwner,
			PlayerUniqueId,
			CleanupEndpointGeneration,
			EndpointPrimarySessionToken,
			CleanupPrimarySessionToken);
	}
	// Remove All Relevancies related to this player.
	PUSH_4_PARAMS_OBJ_PLAYER_RPC_THREADS(
		C_RemovePlayerAllObjsRelevancy,
		PlayerUniqueId,
		CleanupEndpointGeneration,
		EndpointPrimarySessionToken,
		CleanupPrimarySessionToken);
	// Remove from NetGUID. ClientTsRepNetGUID is thread_local, so clear it on EVERY rep thread —
	// a direct Clear() here would only wipe the calling thread's copy, leaving stale entries on any
	// other thread that ever sent/acked NetGUIDs for this player (the "not removed" debug-check error).
	PUSH_4_PARAMS_ALL_THREADS(
		C_ClearClientNetGUIDForPlayer,
		PlayerUniqueId,
		CleanupEndpointGeneration,
		EndpointPrimarySessionToken,
		CleanupPrimarySessionToken);
	// Remove from Girds.
	RemovePlayerLocation(
		PlayerUniqueId, CleanupEndpointGeneration,
		EndpointPrimarySessionToken, CleanupPrimarySessionToken);
	// Also for GameThread.
	// Moved to GameNetConnection::CleanUp
	// Remove from Location Caches.
	FTsRep::Cache().PlayerLocationList.Remove(PlayerUniqueId);
	// Clear missing divided packet cache for this player
	CachedPlayerMissingDividedPackets.Remove(PlayerUniqueId);
	// Clear deferred divided resend task for this player
	DeferredDividedResendMap.Remove(PlayerUniqueId);
	// Clear deferred raw resend task for this player
	DeferredRawResendMap.Remove(PlayerUniqueId);
	// Clear last packet sent time for this player
	PlayerLastPacketSentTimeMap.Remove(PlayerUniqueId);
	// Clear watermark error cache for this player
	CachedPlayerWatermarkErrors.Remove(PlayerUniqueId);
	// Drop any not-yet-consumed divided-packet-id reset request so it doesn't accumulate for a
	// player who never reconnects (see RequestDividedPacketIdReset).
	FTsRep::Instance().CancelDividedPacketIdReset(PlayerUniqueId);
	// Clear "Found no Client socket" throttle + desync-resync guard so a reconnect with the same
	// id starts clean.
	CachedPlayerNoSocketErrorLastLog.Remove(PlayerUniqueId);
	NoSocketResyncDispatched.Remove(PlayerUniqueId);
	// Clear the PendingToSendWhenFinishHandshake cap-hit throttle so a reconnect with the same id
	// starts clean.
	CachedPlayerPendingHandshakeCapLastLog.Remove(PlayerUniqueId);
// Log final packet-loss statistics on disconnect, then clear them.
	if (const FPlayerMissingPacketStats* FinalStats = PlayerMissingPacketStatsMap.Find(PlayerUniqueId))
	{
		UE_LOG(LogTsRepThread, Log, TEXT("%s [Disconnect] Final %s"),
			*ThreadName, *FinalStats->ToString(PlayerUniqueId));
	}
	PlayerMissingPacketStatsMap.Remove(PlayerUniqueId);
	LargeRawGapObservations.Remove(PlayerUniqueId);
	LargeRawGapKickPending.Remove(PlayerUniqueId);
	// Stat.
	STAT_ADDITION(SocketEverDisconnected, 1)
#if !UE_BUILD_SHIPPING
	FTsRep::Task().AddDelayTask(
		[PlayerUniqueId, CleanupEndpointGeneration, EndpointPrimarySessionToken,
			CleanupPrimarySessionToken]()
	{
		// Debug Check.
		PUSH_4_PARAMS_ALL_THREADS(
			D_RemoveClientConnectionDebugCheck,
			PlayerUniqueId,
			CleanupEndpointGeneration,
			EndpointPrimarySessionToken,
			CleanupPrimarySessionToken)
	}
	, FString::Printf(TEXT("D_RemoveClientConnectionDebugCheck_Player_%llu"), PlayerUniqueId)
	, kDebugCheckDelayFrames);
#endif
}

// Helper methods to replace frequently created lambdas for better performance
bool FTsRepRunnable::ApplyLODAndCheckHasChanges(FTsRepArchive* InTsRepArchive, uint64 InPlayerUniqueId)
{
	uint32 OutBytesSkipped = 0;
	int32 OutPropertiesDeferred = 0;
	InTsRepArchive->ApplyLODFactor(InPlayerUniqueId, 0, OutBytesSkipped, &OutPropertiesDeferred);
	if (OutPropertiesDeferred > 0)
	{
		STAT_ADDITION(NumBytesDrop, OutBytesSkipped);
		STAT_ADDITION(BudgetPropertyDeferredBytes, OutBytesSkipped);
		STAT_ADDITION(BudgetPropertyDeferrals, OutPropertiesDeferred);
		STAT_ADDITION(BudgetPartiallyProcessedPlayers, 1);
	}
	// If there's no Changes at all, Just Continue to Next Iteration.
	return !InTsRepArchive->HasAnyChanged(InPlayerUniqueId);
}

bool FTsRepRunnable::ClearRPCArchiveAndReturnTrue(FTsRepRPCArchive* InArchive, uint64 InPlayerUniqueId)
{
	int32 Count = 0;
	for (auto& Itr : InArchive->DataListMap)
	{
		// Processed entries have already been cleared and must not be reported as dropped.
		if (Itr.Data && Itr.DataSize > 0)
		{
			++Count;
		}
		Itr.Clear();
	}
	InArchive->DataListMap.Empty();
	if (Count > 0)
	{
		STAT_ADDITION(NumRPCsDrop, Count);
		STAT_ADDITION(BudgetUnreliableRPCDrops, Count);
		STAT_ADDITION(BudgetPartiallyProcessedPlayers, 1);
	}
	return true;
}

// Debug Util Functions.
void FTsRepRunnable::PrintPropertyByName(const FString& InPropertyName, TArray<uint64>& OutObjNetGUIDValue) const
{
	// check(IsTriggerEnabled(ERepFun_ObjPlayer_Tier1))
	for (auto& Itr : TsRepArchiveList_ObjSpecify)
	{
		FTsRepArchive* TsRepArchive = Itr.Value.Get();
		if (FString PropertyValue = TsRepArchive->GetPropertyValueByName(InPropertyName);
			!PropertyValue.IsEmpty())
		{
			EnsureMsgf(FObjGUIDCacheData::Get().Contains(Itr.Key), TEXT("ObjUniqueId[%u] %s:%s"), Itr.Key, *InPropertyName, *TsRepArchive->ToString());
			if (FObjGUIDCacheData::Get().Contains(Itr.Key))
			{
				auto& ObjectInfo = FObjGUIDCacheData::Get()[Itr.Key];
				UE_LOG(LogTsRepThread, Log, TEXT("%s: %s = %s, %s ObjUniqueId[%u] %s"),
					*ThreadName,
					*InPropertyName,
					*PropertyValue,
					*ObjectInfo.ObjName,
					Itr.Key,
					*ObjectInfo.DebugStr);
				OutObjNetGUIDValue.Add(ObjectInfo.NetGUID.ObjectId);
			}
		}
	}
}

void FTsRepRunnable::FetchTsRepArchiveList_ObjSpecify(TMap<uint32, TSharedPtr<FTsRepArchive>>& OutList)
{
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_FetchTsRepArchiveList_ObjSpecify)
	OutList.Empty();
	for (const auto& Pair : TsRepArchiveList_ObjSpecify)
	{
		// Zero-initialized: FVector_NetQuantize's default ctor leaves the components UNINITIALIZED and
		// TThreadSafeMapRW::Find only writes OutValue on a hit. The IsZero() gate below therefore used
		// to read indeterminate stack memory for any object with no cached location -- so whether such
		// an object was skipped (and thus whether its acks were processed) depended on stack garbage.
		FVector_NetQuantize ObjLocation(FVector::ZeroVector);
		if (FObjGUIDCacheData::Get().Contains(Pair.Key) &&
			FObjGUIDCacheData::Get().ObjectGUIDLookupMap[Pair.Key].NetGUID.IsValid())
		{
			FTsRep::Cache().ObjLocationList.Find(Pair.Key, ObjLocation);

			if (!ObjLocation.IsZero() && !FObjGUIDCacheData::Get()[Pair.Key].HasConnection() && !FTsRepUtils::HasNeighbour(ObjLocation))
			{
				// Ignore this Obj.
				continue;
			}
			OutList.Add(Pair);
		}
	}
}

// End.

void FTsRepRunnable::ProcessPendingAddNetTypeList(FServerAddNetTypeData* PendingData)
{
	{
		bool bAdded = false;
		switch (PendingData->RawDataType)
		{
		case EServerRawDataType::DataType_ObjSpecify:
		case EServerRawDataType::DataType_ObjSpecify_Reliable:
		case EServerRawDataType::DataType_ObjSpecify1B:
		case EServerRawDataType::DataType_ObjSpecify1B_Reliable:
		case EServerRawDataType::DataType_ObjSpecify2B:
		case EServerRawDataType::DataType_ObjSpecify2B_Reliable:
			if (IsTriggerInRange(ERepFun_ObjPlayer_Tier1, ERepFun_ObjPlayer_TierMax))
			{
				uint32 ObjUniqueID = PendingData->UniqueID;
				uint32 OuterObjUniqueID = PendingData->OuterUniqueID;
				if (auto* TsRepArchive = GetObjSpecifyTsRepArchive(ObjUniqueID))
				{
					if (const FTsRepNetGUIDPairData* Pair = FObjGUIDCacheData::Get().Find(ObjUniqueID))
					{
						// NetGUIDs and UObject IDs are separate identities. Non-TsRep outers
						// such as ULevel may not have an entry in this worker's object cache.
						const OBJECT_UNIQUE_TYPE CachedOuterUniqueID =
							FObjGUIDCacheData::Get().GetObjUniqueId(Pair->OuterNetGUID);
						if (CachedOuterUniqueID != 0)
						{
							EnsureMsgf(CachedOuterUniqueID == OuterObjUniqueID,
								TEXT("OuterUniqueID: %u != %u (OuterNetGUID=%llu) for Object[%s]"),
								CachedOuterUniqueID, OuterObjUniqueID, Pair->OuterNetGUID.ObjectId, *Pair->ObjName);
						}
					}
					// Only Obj Specify will Use LifetimeCondition, currently.
					if (!TsRepArchive->HasNetType(PendingData->Key))
					{
						TsRepArchive->AddNetType(PendingData->Key, PendingData->Type, PendingData->ReliableType, PendingData->bUniversal, PendingData->LifetimeCondition, PendingData->VisibleType);
						bAdded = true;
						// STAT_ADDITION(ObjPropertiesCount, 1)
					}
				}
			}
			break;
		case EServerRawDataType::DataType_PlayerSpecify:
		case EServerRawDataType::DataType_PlayerSpecify_Reliable:
			{
			check(IsTriggerEnabled(ERepFun_Variables));
				// Private Variables Replication.
				FTsRep::Instance().SharedPrivateRepArchive()->AddNetType(PendingData->Key, PendingData->Type, PendingData->ReliableType);

				if (PendingData->UniqueID == 0)
				{
					// Means apply to All Player.
					for (const auto& PlayerItr : FServerBroadcastClientsData::Get().ServerBroadcastClients)
					{
						const PLAYER_UNIQUE_TYPE PlayerUniqueId = PlayerItr.Key;
						if (auto* TsRepArchive = GetPlayerSpecifyTsRepArchive(PlayerUniqueId))
						{
							if (!TsRepArchive->HasNetType(PendingData->Key))
							{
								TsRepArchive->AddNetType(PendingData->Key, PendingData->Type, PendingData->ReliableType);
								// Do Nothing...
								bAdded = true;
							}
						}
					}
				}
				else if (auto* TsRepArchive = GetPlayerSpecifyTsRepArchive(PendingData->UniqueID))
				{
					if (!TsRepArchive->HasNetType(PendingData->Key))
					{
						TsRepArchive->AddNetType(PendingData->Key, PendingData->Type, PendingData->ReliableType);
						// Do Nothing...
						bAdded = true;
					}
				}
			}
			break;
		case EServerRawDataType::DataType_Global:
			{
				check(IsTriggerEnabled(ERepFun_Variables));
				// Private Variables Replication.
				FTsRep::Instance().GlobalRepArchive()->AddNetType(PendingData->Key, PendingData->Type, PendingData->ReliableType);

				if (!FTsRep::Instance().GlobalRepArchive()->HasNetType(PendingData->Key))
				{
					FTsRep::Instance().GlobalRepArchive()->AddNetType(PendingData->Key, PendingData->Type, PendingData->ReliableType);
					// Do Nothing...
					bAdded = true;
				}
			}
			break;
		default: ;
		}
		if (bAdded
			 && IsTriggerEnabled(ERepFun_ObjPlayer_Tier1)
			)
		{
			// Debug
			// Serialize & Cache NetType Data.
			PushCommonPendingDataWith1Params(C_NetTypeCachedDataWriterWrite, *PendingData);
			// Debug END
		}
	}
}

void FTsRepRunnable::AddReplayPlayer()
{
	constexpr PLAYER_UNIQUE_TYPE PlayerUniqueId = REPLAY_CLIENT_UNIQUE_ID;
	int32 UniqueId = FServerBroadcastClientsData::Get().GenerateUniqueId();
    FTsRepWriter RouteProjection;
    RouteProjection << PlayerUniqueId << UniqueId;
    TsRepRouterProtocol::WriteEndpoint(RouteProjection,FTsRepEndpointKey());
    RouteProjection << uint64(0) << uint64(0);
    for (const auto ThreadType : FTsRep::Thread().GetActiveThreadTypes())
        FTsRep::Thread()[ThreadType]->PushCommonPendingData(C_ServerBroadcastClientsAdd,
            RouteProjection.GetData(),RouteProjection.GetDataSize());
}

void FTsRepRunnable::RemoveClientPlayer(
	const uint64 InPlayerUniqueId,
	const uint64 EndpointGeneration,
	const uint64 PrimarySessionToken)
{
	PUSH_3_PARAMS_ALL_THREADS(
		C_ServerBroadcastClientsRemove,
		InPlayerUniqueId,
		EndpointGeneration,
		PrimarySessionToken)
}
