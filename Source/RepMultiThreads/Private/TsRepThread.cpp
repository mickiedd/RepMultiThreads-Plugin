// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "TsRepThread.h"
#include "Engine/NetDriver.h"
#include "TsRepWireCompat.h"
#include "Sockets.h"
#include "SocketSubsystem.h"
#include "TsRep.h"
#include "TsRepNetGUID.h"
#include "Engine/PackageMapClient.h"
#include "Async/TaskGraphInterfaces.h"
#include "HAL/ThreadManager.h"
#include "RepUtils.h"
#include "AllRepDiagnosticsCollector.h"
#if UE_BUILD_DEVELOPMENT
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"

DEFINE_LOG_CATEGORY_STATIC(LogTsRepWorkerTrace, Display, All);

void FTsRepRunnable::TraceWorkerPath(const EWorkerTracePath Path, const uint64 PlayerId) const
{
	if (!ShouldTraceWorkerPath(Path) || (PlayerId == REPLAY_CLIENT_UNIQUE_ID && Path != EWorkerTracePath::RpcProfiled)) return;
	const uint32 CurrentThreadId = FPlatformTLS::GetCurrentThreadId();
	if (CurrentThreadId != GetWorkerThreadId() || IsInGameThread()) return;

	static constexpr const TCHAR* Names[] = {
		TEXT("PropertyQueued"), TEXT("VariablesQueued"), TEXT("RpcQueued"), TEXT("PropertySent"),
		TEXT("RpcSent"), TEXT("PropertyReceived"), TEXT("RpcReceived"), TEXT("RpcProfiled")
	};
	static_assert(UE_ARRAY_COUNT(Names) == static_cast<uint8>(EWorkerTracePath::Count));
	static_assert(UE_ARRAY_COUNT(Names) <= 8);
	const uint8 Index = static_cast<uint8>(Path);
	PendingWorkerTracePaths &= static_cast<uint8>(~(1u << Index));
	UE_LOG(LogTsRepWorkerTrace, Display, TEXT("RMT_TRACE_WORKER path=%s type=%s id=%u player=%llu"),
		Names[Index], *ThreadName, CurrentThreadId, PlayerId);
}
#endif

DEFINE_LOG_CATEGORY(LogTsRepThread);

// CPUS.
DECLARE_CYCLE_STAT(TEXT("TsRepThread Tick"), STAT_TsRepThread_Tick, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread Tick Wait"), STAT_TsRepThread_Tick_Wait, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread Tick 1"), STAT_TsRepThread_Tick1, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread Tick 2"), STAT_TsRepThread_Tick2, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread Tick 3"), STAT_TsRepThread_Tick3, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread Tick 4"), STAT_TsRepThread_Tick4, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread Tick 5"), STAT_TsRepThread_Tick5, STATGROUP_TsRepThread);

float GMaxTsRepTickRate = 0.010f; // 10 ms
FAutoConsoleVariableRef CVarMaxTsRepTickRate(
	TEXT("tsrep.MaxTsRepTickRate"),
	GMaxTsRepTickRate,
	TEXT("Thread will sleep a while for this value.")
	);

float GMaxTsPendingTickRate = 0.100f; //100ms
FAutoConsoleVariableRef CVarMaxTsPendingTickRate(
	TEXT("tsrep.MaxTsPendingTickRate"),
	GMaxTsPendingTickRate,
	TEXT("Limit Tick Rate only for Pending/Sending Data on the Server.")
	);

float GMaxTsRepTickMinimalRate = 0.500f; // 500 ms
FAutoConsoleVariableRef CVarMaxTsRepTickMinimalRate(
	TEXT("tsrep.MaxTsRepTickMinimalRate"),
	GMaxTsRepTickMinimalRate,
	TEXT("If framecounter not changed over this value, will exec tick anyway.")
	);

bool GIsTsRepThreadDebugEnabled = false;
FAutoConsoleVariableRef CVarIsTsRepThreadDebugEnabled(
	TEXT("tsrep.IsTsRepThreadDebugEnabled"),
	GIsTsRepThreadDebugEnabled,
	TEXT("If enabled, will log LogTsRepThread.")
	);

FString GPlayerUniqueIdToDebug;
FAutoConsoleVariableRef CVarPlayerUniqueIdToDebug(
	TEXT("tsrep.PlayerUniqueIdToDebug"),
	GPlayerUniqueIdToDebug,
	TEXT("Will Output Log if Current Player Id equal to This Value.")
	);

bool GIsTsRepThreadStatEnabled = false;
FAutoConsoleVariableRef CVarIsTsRepThreadStatEnabled(
	TEXT("tsrep.IsTsRepThreadStatEnabled"),
	GIsTsRepThreadStatEnabled,
	TEXT("If enabled, will copy Stat info to GameThread.")
	);

float GClientSendHeartBeatTimeDelta = 0.5f;
FAutoConsoleVariableRef CVarClientSendHeartBeatTimeDelta(
	TEXT("tsrep.ClientSendHeartBeatTimeDelta"),
	GClientSendHeartBeatTimeDelta,
	TEXT("Will Send heart between this seconds.")
	);

// Client reliability report interval in seconds. Zero or negative disables reports.
// Reports contain deltas, so the default 5s is enough for minute-level dashboard trends.
float GClientReliabilityReportIntervalSeconds = 5.0f;
FAutoConsoleVariableRef CVarClientReliabilityReportIntervalSeconds(
	TEXT("tsrep.ClientReliabilityReportIntervalSeconds"),
	GClientReliabilityReportIntervalSeconds,
	TEXT("Interval (seconds) for the client to upload reliability counter deltas to the server. <=0 disables.")
	);

int32 GResendObjectPropertiesDataRetryMax = 3;
FAutoConsoleVariableRef CVarResendObjectPropertiesDataRetryMax(
	TEXT("tsrep.ResendObjectPropertiesDataRetryMax"),
	GResendObjectPropertiesDataRetryMax,
	TEXT("Will Stop retry send when RetryCount exceed this value.")
	);

int32 GThresholdToCheckRawDataFIFOList = 1000000;
FAutoConsoleVariableRef CVarThresholdToCheckRawDataFIFOList(
	TEXT("tsrep.ThresholdToCheckRawDataFIFOList"),
	GThresholdToCheckRawDataFIFOList,
	TEXT("Consider bugs for overdue to this value.")
	);

bool GIsReliableMechanismEnabled = true;
FAutoConsoleVariableRef CVarGIsReliableMechanismEnabled(
	TEXT("tsrep.IsReliableMechanismEnabled"),
	GIsReliableMechanismEnabled,
	TEXT("If enabled, will request resend while no ack received.")
);

bool GIsDebugSimulateStuckLooppingEnabled = false;
FAutoConsoleVariableRef CVarIsDebugSimulateStuckLooppingEnabled(
	TEXT("tsrep.IsDebugSimulateStuckLooppingEnabled"),
	GIsDebugSimulateStuckLooppingEnabled,
	TEXT("If enabled, will simulate stuck loopping for debug purpose.")
);

bool FServerResendObjectPropertiesData::IsExceedTryCount() const
{
	return RetryCount > GResendObjectPropertiesDataRetryMax;
}


TAtomic<int32> FTsRepRunnable::DriverTickRate{0};

FTsRepRunnable::~FTsRepRunnable()
{
	// The registry keeps every worker alive until all producers have joined.
	// Drain non-owning engine FIFOs here so late messages are released without
	// running another replication tick against a detached driver.
	auto Release = [](auto& Queue)
	{
		while (auto* Item = Queue.Pop())
		{
			delete Item;
		}
	};
	Release(PendingObjNetGUIDPairDataList);
	Release(PendingTriggerEnableDataList);
	Release(PendingStatOpDataList);
	Release(PendingServerHelloData);
	for (auto& Entry : PendingToSendWhenFinishHandshake)
	{
		for (FServerSideData* Item : Entry.Value)
		{
			delete Item;
		}
	}
}

bool FTsRepRunnable::Init()
{
	CachedThreadId.Store(FPlatformTLS::GetCurrentThreadId());
#if UE_BUILD_DEVELOPMENT
	PendingWorkerTracePaths = FParse::Param(FCommandLine::Get(), TEXT("RmtTraceWorkers")) ? MAX_uint8 : 0;
#endif
	bPlayingReplay.AtomicSet(false);
	bRunning.AtomicSet(true);
	return true;
}

bool FTsRepRunnable::HasPendingRPCs() const
{
	return PendingObjClientRPCDataList.Num() || PendingClientRPCDataList.Num() ||
		PendingObjNetMulticastRPCDataList.Num() || PendingObjSimulatedNetMulticastRPCDataList.Num();
}

void FTsRepRunnable::PublishServerRPCs()
{
	check(IsInGameThread());
	auto& Workers = FTsRep::Thread();
	if (Workers.Num() <= 1) return;
	FTsRepRunnable* RPCs = Workers.Get(ERepFun_RPCs);
	if (RPCs && RPCs->HasPendingRPCs())
	{
		RPCs->bRPCsPublished.Store(true);
		RPCs->WorkerWake->Trigger();
	}
}

void FTsRepRunnable::PublishServerFrame(uint64 Frame)
{
	check(IsInGameThread());
	// Publish only once the frame's producers have finished. A worker that wakes
	// during comparison must not consume the new frame before its inputs arrive.
	FTsRep::Cache().GFrameCounter.Store(Frame);
	FTsRepThread& Workers = FTsRep::Thread();
	for (const auto Type : { ERepFun_Main, ERepFun_Variables, ERepFun_RPCs, ERepFun_ObjPlayer_Tier1,
		ERepFun_ObjPlayer_Tier2, ERepFun_ObjPlayer_Tier3, ERepFun_ObjPlayer_TierMax })
	{
		// Only read the queues' atomic counters here. Maintenance, retries and
		// socket polling still run on a bounded timer when no input arrives.
		if (FTsRepRunnable* Worker = Workers.Get(Type))
		{
			if (Worker->PendingRawDataList.Num() || Worker->HasPendingRPCs() || Worker->PendingTsRepArchiveList.Num() ||
				Worker->PendingToResendObjectPropertiesList.Num() || Worker->PendingToResendObjectsPropertiesList.Num())
			{
				Worker->WorkerWake->Trigger();
			}
		}
		if (Workers.Num() == 1)
		{
			break; // All triggers share Main.
		}
	}
}

uint32 FTsRepRunnable::Run()
{
	double PreviousTick = 0.0;
	while (bRunning)
	{
		// Only the game thread may query the driver. It publishes the tick rate
		// after every worker has been added to the shared registry.
		const int32 NetServerMaxTickRate = DriverTickRate.Load();
		if (NetServerMaxTickRate <= 0)
		{
			PreviousTick = 0.0;
			WorkerWake->Wait(10);
			continue;
		}

		const double StartTime = FPlatformTime::Seconds();
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(FTsRepRunnable);
			// Heartbeats and reports use elapsed seconds, independent of the
			// worker sleep cap and Unreal's configured server tick rate.
			Tick(PreviousTick > 0.0 ? static_cast<float>(StartTime - PreviousTick) : 0.0f);
			PreviousTick = StartTime;
		}
		const double CostTime = FPlatformTime::Seconds() - StartTime;

		// [ReliabilityCostProfile] Roll up this thread's per-tick reliability costs and emit the throttled
		// summary. Done here (not inside Tick) because CostTime measured around Tick() is the thread's
		// true total tick wall time -- the denominator that turns "reliability cost 2ms" into a share.
		// Runs for EVERY rep thread, which is what extends cost visibility to Main: the pre-existing
		// PerConnCostProfile only ever reported for ERepFun_Variables / ERepFun_RPCs.
		// The tick period is passed in so the verdict threshold can be relative to the actual budget
		// rather than a fixed millisecond count (see TickReliabilityCostProfile).
		const double TickPeriod = 1.0 / NetServerMaxTickRate;
		TickReliabilityCostProfile(CostTime * 1000.0, TickPeriod * 1000.0);
		// Producers have no socket to poll. Published frames wake them on
		// input, so only idle maintenance needs the server-frame timer.
		const bool bProducer = IsRunningDedicatedServer() && !IsTriggerEnabled(ERepFun_Connections);
		const double MaxSleep = bProducer ? FMath::Min(TickPeriod, 0.033)
			: FMath::Max(0.0, static_cast<double>(GMaxTsRepTickRate));
		double SleepTime = FMath::Clamp(TickPeriod - CostTime, 0.0, MaxSleep);

		SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Tick_Wait)

		// Avoid paying another full poll period if the next serialization
		// deadline falls between polls. The event also interrupts this wait.
		if (IsRunningDedicatedServer() && GMaxTsPendingTickRate > 0.0f)
		{
			const double Remaining = CachedLastTickTimeSeconds + GMaxTsPendingTickRate - (StartTime + CostTime);
			if (Remaining > 0.0)
			{
				SleepTime = FMath::Min(SleepTime, Remaining);
			}
		}
		const int32 WaitMs = HasQueuedClientSends() ? 1 : FMath::Max(1, FMath::CeilToInt32(SleepTime * 1000.0));
		if (IsRunningDedicatedServer() || !WaitForClientRead(static_cast<uint32>(WaitMs)))
		{
			WorkerWake->Wait(static_cast<uint32>(WaitMs));
		}
	}
	DoStop();
	return 0;
}

void FTsRepRunnable::Stop()
{
	bRunning.AtomicSet(false);
	PendingToSentDataList.Close();
	WorkerWake->Trigger();
}

void FTsRepRunnable::Tick(const float DeltaTimeSeconds)
{
    SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Tick);

	// Debug
	if (GIsDebugSimulateStuckLooppingEnabled)
	{
		return;
	}
	// End

	// Handle Trigger first.
	while (const auto* PendingData = PendingTriggerEnableDataList.Pop())
	{
		DoEnableTrigger(PendingData->Type, PendingData->bEnabled);
		delete PendingData;
	}

	static thread_local uint64 CachedFrameCounter = 0;

	const double StartTimeSeconds = FPlatformTime::Seconds();
	const double TimeSecondsDelta = StartTimeSeconds - CachedLastTickTimeSeconds;
	const uint64 PublishedFrame = FTsRep::Cache().GFrameCounter.Load();
	const bool bShouldForceTickNow = TimeSecondsDelta >= GMaxTsRepTickMinimalRate;
	// On the dedicated RPC worker a published batch may run while the
	// game thread compares properties. Leave the combined worker alone.
	const bool bPublishedRPC = IsRunningDedicatedServer() &&
		IsTriggerEnabled(ERepFun_RPCs) && !IsTriggerEnabled(ERepFun_Connections) &&
		(bRPCsPublished.Exchange(false) || PublishedFrame != CachedFrameCounter) && HasPendingRPCs();
	bool bShouldTickPending = bPublishedRPC || (TimeSecondsDelta >= GMaxTsPendingTickRate &&
		(PublishedFrame != CachedFrameCounter || bShouldForceTickNow));
	if (bShouldTickPending)
	{
		CachedFrameCounter = PublishedFrame;
		CachedLastTickTimeSeconds = StartTimeSeconds;
	}

	bool bIsProfileThread = IsTriggerEnabled(ERepFun_Profile);

	if (IsTriggerEnabled(ERepFun_GM))
	{
		TickExecData();
		if (DebugExecMap.Contains(EServerExecCmdType::Exec_FlushNet))
		{
			// Check Flush Net Command.
			bShouldTickPending = true;
			DebugExecMap.Remove(EServerExecCmdType::Exec_FlushNet);
		}
	}

	if (IsTriggerEnabled(ERepFun_Variables))
	{
		checkf(PendingRawDataList.Num() < GThresholdToCheckRawDataFIFOList, TEXT("%d"), PendingRawDataList.Num())
	}

	if (IsRunningDedicatedServer())
	{
		SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Tick1);

		// handle message From Client, very important.
		ServerTickCommonPendingData(); // This Data may from other Thread.
		ServerTickReceivedMessage();
		// Multiple producer and receive notifications can arrive within a
		// millisecond. Connection maintenance does not need one sweep per packet.
		if (StartTimeSeconds >= NextSocketMaintenance)
		{
			ServerTickClientSockets();
			// This sweep only removes dead/orphaned connections and
			// samples diagnostics. Socket receive still runs every wake.
			NextSocketMaintenance = StartTimeSeconds + 0.1;
		}

		SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Tick2);

		// Frame counter management
		if (bShouldTickPending)
		{

			// will run in Game Thread.
			ServerTickPlayerTravelData();

			// Prepare Data.
			//ServerTickSavingRelevancy();

			ServerTickPendingData();

			// Serialize data.
			ServerTickUniversalObjects();

			ServerTickTsRepArchive();

			// Handle Obj Specify TsRepArchives.
			ServerTickObjPlayerTsRepArchive();

			ServerTickSavePlayerObjRelevancy(false);
			ServerTickSaveObjGridLocation();
			ServerTickSavePlayerLocation();


			SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Tick3);
			// Clear Caches.
			if (IsTriggerEnabled(ERepFun_UniversalTravel))
			{
				ObjsPendingToDestroyUniversally.Empty();
			}
			// Analyze and serialize statistics
			if (GIsTsRepThreadStatEnabled)
			{
				if (IsTriggerEnabled(ERepFun_Connections))
				{
					STAT_SET_VALUE(ObjGUIDCount, FObjGUIDCacheData::Get().Num())
				}
				if (IsTriggerEnabled(ERepFun_Variables))
				{
					STAT_SET_VALUE(PlayerTsRepArchiveCount, TsRepArchiveList_PlayerSpecify.Num())
					// STAT_SET_VALUE(FIFOListCount1, PendingRawDataList.Num())
				}
				if (IsTriggerEnabled(ERepFun_ObjPlayer_Tier1))
				{
					STAT_SET_VALUE(ObjTsRepArchiveCount, TsRepArchiveList_ObjSpecify.Num())
				}
				/* if (!bIsProfileThread)
				{
					if (IsTriggerEnabled(ERepFun_Connections))
					{
						STAT_SET_VALUE(GlobalPropertiesCount, FTsRep::Instance().GlobalRepArchive()->GetPropertiesCount())
					}
					if (IsTriggerEnabled(ERepFun_Variables))
					{
						int32 Count = 0;
						for (const auto& Item : TsRepArchiveList_PlayerSpecify)
						{
							Count += Item.Value->GetPropertiesCount();
						}
						STAT_SET_VALUE(PlayerPropertiesCount, Count)
					}
				}*/
				/*
				if (IsTriggerEnabled(ERepFun_ObjRelevancy))
				{
					STAT_SET_VALUE(FIFOListCount2, PendingRelevancyList.Num())
				}*/
			}

			if (bIsProfileThread)
			{
				ServerTickStatData();
#if UE_BUILD_DEVELOPMENT
				// This aggregate belongs to the server, independent of a particular player.
				if (NetProfileInfo.SentRPCCount > 0) TraceWorkerPath(EWorkerTracePath::RpcProfiled, 0);
#endif
				// Periodic reliability summary log (Log-level, throttled). Profile-thread is
				// the right place: NetProfileInfo was just rolled up by ServerTickStatData()
				// and nothing else mutates it on this thread.
				TickReliabilitySummaryLog();

				if (GIsTsRepThreadStatEnabled)
				{
					// Copy Statistics Data to GameThread.
					FTsRep::Cache().NetProfileInfo_GameThread = NetProfileInfo;

					// Drain bandwidth profile records into the game-thread cache for the WS debug server.
					if (BandwidthProfileData.IsValid())
					{
						TArray<FBandwidthProfileSingleData> Drained;
						BandwidthProfileData.DrainRecentRecords(Drained);
						if (Drained.Num() > 0)
						{
							FScopeLock Lock(&FTsRep::Cache().BandwidthRecordsMutex);
							FTsRep::Cache().BandwidthRecords_GameThread.Append(MoveTemp(Drained));
							// Keep the ring buffer bounded to 2000 most-recent records.
							constexpr int32 MaxCachedRecords = 2000;
							const int32 Excess = FTsRep::Cache().BandwidthRecords_GameThread.Num() - MaxCachedRecords;
							if (Excess > 0)
							{
								FTsRep::Cache().BandwidthRecords_GameThread.RemoveAt(0, Excess, EAllowShrinking::No);
							}
						}
					}
				}

				FTsRep::Cache().GBytesSent = NetProfileInfo.NumBytesSent;

				if (!FTsRep::Cache().bIsNetProfileEnabled && BandwidthProfileData.IsValid())
				{
					// Save Bandwidth Profile Data to file.
					BandwidthProfileData.SaveToFile();
				}
			}

			if (IsTriggerEnabled(ERepFun_Variables) && FTsRep::Thread()[ERepFun_Variables])
			{
				FTsRep::Thread()[ERepFun_Variables]->NumClients = TsRepArchiveList_PlayerSpecify.Num();
			}

			// Send serialized data (lag is handled per-packet inside ServerSend).
			ServerTickSendingData();
			// Send Universal Data to Router.
			ServerTickSendingUniversalData();
			// Flush any NetLag-deferred full packets whose release time has arrived.
			FlushNetLagServerDeferredQueue();
			// Signal at the end of a serializer batch, never per property or
			// player. Main keeps its normal per-peer fairness and drain limits.
			if (FTsRepRunnable* Main = FTsRep::Thread().Get(ERepFun_Main);
				Main && Main != this && Main->PendingToSentDataList.Num() != 0)
			{
				Main->WorkerWake->Trigger();
			}
		}
		else if (HasQueuedClientSends())
		{
			// Other workers can enqueue records between serialization passes.
			// Drain once per worker tick with the usual per-peer fairness and caps.
			ServerTickSendingData();
		}

		SCOPE_CYCLE_COUNTER(STAT_TsRepThread_Tick4);

		if (IsTriggerEnabled(ERepFun_GM))
		{
			while (const auto* PendingData = PendingFlushNetOpDataDataList.Pop())
			{
				// Will FLushNet next Tick.
				if (!DebugExecMap.Contains(EServerExecCmdType::Exec_FlushNet))
				{
					DebugExecMap.Add(EServerExecCmdType::Exec_FlushNet).BoolValue = true;
				}
				delete PendingData;
			}
		}
	}
	else
	{
		// Client-side code
        if (IsTriggerEnabled(ERepFun_Main))
        {
            if (bPlayingReplay)
            {
                ClientTickReplay();
            }
            // No Socket yet.
            while (const auto* PendingData = PendingInitRouterSocketDataList.Pop())
            {
                InitRouterSocket(PendingData->Endpoint, PendingData->DSPort,
					PendingData->ClientSessionGeneration, PendingData->PrimarySessionToken, PendingData->RouterPort);
                delete PendingData;
            }
            bool bClientSentSomething = false;

            // Receive Buffer Data from the Server / Handle Composition of Divided Packets.
            ClientTickReceivingMessage(bClientSentSomething);

			// Handle Client Common Pending Data.
			ClientTickCommonPendingData();

            // Process Received Data.
            ClientDispatchReceivedData();

            // Handle DiffError etc...
            ClientHandlePendingData();

			// Handle RPC reliable mechanism.
			ClientHandlePendingAckedBuffer();

            // Handle client send heartbeat
            if (IsBroadcastSocketAvailable() &&
                GClientSendHeartBeatTimeDelta > 0)
            {
                if (!bClientSentSomething && ClientSentHeartbeatElapsedTime > GClientSendHeartBeatTimeDelta)
                {
                    ClientSentHeartbeatElapsedTime = 0;
                    if (ClientSendHeartbeat() > 0)
                    {
// Log the task result.
                    }
                }

                ClientSentHeartbeatElapsedTime += DeltaTimeSeconds;
            }

            // Periodic client→server reliability report. Cadence is independent of the heartbeat
            // (default 5s vs 0.5s) because per-client deltas don't move that fast. The function
            // is delta-based and self-skips when nothing has changed, so a stable client costs ~0.
            //
            // COMPILED OUT OF SHIPPING CLIENTS: this uplink is pure telemetry for the DS dashboard —
            // nothing on either side feeds resend, ack, liveness or kick decisions — so retail clients
            // don't need to pay for it or put the extra datagram on the wire. Dev/Test/DebugGame clients
            // still report, and the server-side reader stays compiled in every configuration (see
            // TsRepThread_Reliability.cpp::HandleClientReliabilityReport), so a Shipping DS still
            // aggregates reports from non-Shipping clients.
#if !UE_BUILD_SHIPPING
            if (IsBroadcastSocketAvailable() && GClientReliabilityReportIntervalSeconds > 0.0f)
            {
                if (ClientReliabilityReportElapsedTime > GClientReliabilityReportIntervalSeconds)
                {
                    ClientReliabilityReportElapsedTime = 0.0;
                    ClientSendReliabilityReport();
                }
                ClientReliabilityReportElapsedTime += DeltaTimeSeconds;
            }
#endif // !UE_BUILD_SHIPPING
            // Refresh per-second bandwidth rates from the cumulative socket-byte counters so
            // they ride the snapshot below into the game-thread-visible cache.
            UpdateBandwidthRates(FPlatformTime::Seconds());

            if (GIsTsRepThreadStatEnabled)
            {
                FScopeLock Lock(&ReceivedRecordMutex);
                if (bReceivedRecordsDirty)
                {
                    ClientProfileInfo.ReceivedRecord.Reset();
                    for (const auto& Entry : ReceivedRecordCounts)
                    {
                        ClientProfileInfo.ReceivedRecord.Appendf(TEXT("%s(%llu),"), *Entry.Key, Entry.Value);
                    }
                    bReceivedRecordsDirty = false;
                }
            }
            FTsRep::Cache().ClientProfileInfo_GameThread = ClientProfileInfo;

            // Drain client-side bandwidth records into the game-thread cache for the client WS server.
            // Gated by the same CVar as capture; when off, the ring buffer is empty so this is a cheap
            // no-op. Mirrors the server's BandwidthRecords_GameThread hand-off in ServerTick.
            if (GClientBandwidthProfileEnabled && ClientBandwidthProfileData.IsValid())
            {
                TArray<FClientBandwidthRecord> Drained;
                ClientBandwidthProfileData.DrainRecentRecords(Drained);
                if (Drained.Num() > 0)
                {
                    FScopeLock Lock(&FTsRep::Cache().ClientBandwidthRecordsMutex);
                    FTsRep::Cache().ClientBandwidthRecords_GameThread.Append(MoveTemp(Drained));
                    // Keep the cache bounded to the 2000 most-recent records so a paused/absent
                    // dashboard can't grow it unboundedly.
                    constexpr int32 MaxCachedRecords = 2000;
                    const int32 Excess = FTsRep::Cache().ClientBandwidthRecords_GameThread.Num() - MaxCachedRecords;
                    if (Excess > 0)
                    {
                        FTsRep::Cache().ClientBandwidthRecords_GameThread.RemoveAt(0, Excess, EAllowShrinking::No);
                    }
                }
            }
        }
	}
}

void FTsRepRunnable::Clear()
{
	TArray<FNetGUIDResendLimitTestRequest*> NetGUIDTestRequests;
	PendingNetGUIDResendLimitTestRequests.PopAll(NetGUIDTestRequests);
	for (FNetGUIDResendLimitTestRequest* Request : NetGUIDTestRequests)
	{
		delete Request;
	}
	if (bNetGUIDResendLimitTestActive)
	{
		FTsRep::Instance().ClientTsRepNetGUID()->ServerNotAcked(ActiveNetGUIDResendLimitTestPair.DSPort,
			ActiveNetGUIDResendLimitTestPair.NetGUID, ActiveNetGUIDResendLimitTestPlayer);
		ActiveNetGUIDResendLimitTestPlayer = 0;
		ActiveNetGUIDResendLimitTestPair = {};
		NetGUIDResendLimitTestSettleDeadline = 0.0;
		bNetGUIDResendLimitTestActive = false;
		FScopeLock Lock(&NetGUIDResendLimitTestMutex);
		NetGUIDResendLimitTestStatus.bFinished = true;
		NetGUIDResendLimitTestStatus.bPassed = false;
		NetGUIDResendLimitTestStatus.Detail = TEXT("Replication worker cleared during the fixture.");
		bNetGUIDResendLimitTestActive = false;
	}
	// A final tick can re-open sockets or dispatch work after shutdown.
	// Only a live client reconnect drains the pending session operations.
	if (bRunning)
	{
		Tick(0);
	}
	for (const auto& Item : ReceivedRawDataList)
	{
		Item->Clear();
	}
	ReceivedRawDataList.Empty();
	ReceivedObjDataList.Empty();
	CachedObjDataWriterMap.Empty();
	CachedGlobalDataWriterMap.Empty();
	CachedPlayerSpecifyDataWriterMap.Empty();

	// Reset packet ID manager for client-side packet tracking
	PacketIDManager.Reset();

	if (!bPlayingReplay)
	{
		// Replay
		while (FReplayRecordOpData* Pending = PendingReplayRecordOpDataList.Pop())
		{
			delete Pending;
		}
		ClientReplayInfo.Clear();
	}
}

bool FTsRepRunnable::IsTriggerEnabled(const ETsRepFunType InType) const
{
	// Check if this specific trigger is directly enabled
	if (FunTriggers.IsValidIndex(InType) && FunTriggers[InType])
	{
		return true;
	}

	// Hot path in both producer and socket workers. Follow the immutable
	// parent chain directly instead of allocating a list for every query.
	for (const ETsRepFunType* Parent = FTsRepTriggerHierarchy::ParentMap.Find(InType);
		Parent; Parent = FTsRepTriggerHierarchy::ParentMap.Find(*Parent))
	{
		if (FunTriggers.IsValidIndex(*Parent) && FunTriggers[*Parent])
		{
			return true;
		}
	}

	return false;
}

bool FTsRepRunnable::IsTriggerInRange(const ETsRepFunType InTypeStart, const ETsRepFunType InTypeEnd) const
{
	// Early exit if starting index is out of bounds
	if (!FunTriggers.IsValidIndex(InTypeStart))
	{
		return false;
	}

	// Limit the end index to the actual size of the array to prevent out-of-bounds access
	const int32 EndIndex = FMath::Min(static_cast<int32>(InTypeEnd), FunTriggers.Num() - 1);

	// First check the direct range
	for (int32 i = static_cast<int32>(InTypeStart); i <= EndIndex; i++)
	{
		if (IsTriggerEnabled(static_cast<ETsRepFunType>(i)))
		{
			return true;
		}
	}

	return false;
}

void FTsRepRunnable::PushEnableTrigger(const ETsRepFunType InType, const bool bEnabled)
{
	check(IsInGameThread())

	// Before the driver publishes the registry the worker cannot touch
	// FunTriggers. Game-thread registration can therefore target its
	// assigned tier immediately, even on the very first frame.
	if (DriverTickRate.Load() == 0)
	{
		DoEnableTrigger(InType, bEnabled);
		return;
	}
	PendingTriggerEnableDataList.Push(new FTriggerEnableData { InType, bEnabled });
}

void FTsRepRunnable::DoEnableTrigger(const ETsRepFunType InType, const bool bEnabled)
{
	// Ensure the bit array is large enough to hold the trigger
	while (FunTriggers.Num() - 1 < InType)
	{
		FunTriggers.Add(false);
	}

	// Set the trigger state
	FunTriggers[InType] = bEnabled;

	if (bEnabled)
	{
		// When enabling a trigger, no need to handle children specifically
		// They will be found through ancestry checks in IsTriggerEnabled
	}
	else
	{
		// When disabling a trigger, we need to check if any children should also be disabled
		// Get all descendants of this trigger
		TArray<ETsRepFunType> Descendants;
		FTsRepTriggerHierarchy::GetAllDescendants(InType, Descendants);

		// For each child, check if it should remain enabled independently
		for (ETsRepFunType ChildType : Descendants)
		{
			// Check if this child is directly enabled (not through hierarchy)
			if (FunTriggers.IsValidIndex(ChildType) && FunTriggers[ChildType])
			{
				// Check if any other parent of this child is still enabled
				bool bShouldRemainEnabled = false;
				TArray<ETsRepFunType> ChildAncestors;
				FTsRepTriggerHierarchy::GetAllAncestors(ChildType, ChildAncestors);

				for (ETsRepFunType ParentType : ChildAncestors)
				{
					if (ParentType != InType && FunTriggers.IsValidIndex(ParentType) && FunTriggers[ParentType])
					{
						bShouldRemainEnabled = true;
						break;
					}
				}

				// If no other parent is enabled, disable this child as well
				if (!bShouldRemainEnabled)
				{
					FunTriggers[ChildType] = false;
				}
			}
		}
	}
}

void FTsRepRunnable::DoStop()
{
#if UE_BUILD_DEVELOPMENT
	if (LiveFullPacketCount)
	{
		UE_LOG(LogTsRepThread, Display,
			TEXT("RMT_PACKET_COMPRESSION packets=%llu compressed=%llu before=%llu after=%llu"),
			LiveFullPacketCount, CompressedFullPacketCount, FullPayloadBytesBefore, FullPayloadBytesAfter);
		LiveFullPacketCount = 0;
	}
#endif
	// The client reassembly manager and receipt tracker are shared process
	// state. Dedicated workers must never concurrently reset these objects.
	if (!IsRunningDedicatedServer())
	{
		DestroyClientSocket();
	}
	if (ServerReceivedSocket)
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("%s ServerReceivedSocket[%s] Destroyed."), ANSI_TO_TCHAR(__FUNCTION__), *ServerReceivedSocket->GetDescription());
		ServerReceivedSocket->Close();
		ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM)->DestroySocket(ServerReceivedSocket);
		ServerReceivedSocket = nullptr;
	}
	Clear();
	UE_LOG(LogTsRepThread, Warning, TEXT("%s %s Thread Stopped."), ANSI_TO_TCHAR(__FUNCTION__), *ThreadName);
}

void FTsRepRunnable::TickExecData()
{
	if (IsTriggerEnabled(ERepFun_GM))
	while (const FServerExecData* PendingData = PendingExecCommandList.Pop())
	{
		Exec(PendingData->ExecCmd, PendingData->FromPlayerUniqueId, PendingData->CmdValue);
		delete PendingData;
	}
}

void FTsRepRunnable::FlushNetLagServerDeferredQueue()
{
	if (!IsTriggerEnabled(ERepFun_Connections)) return;

	const double Now = FPlatformTime::Seconds();
	bool bFlushedAny = false;

	for (int32 i = 0; i < NetLagServerDeferredQueue.Num(); )
	{
		FNetLagDeferredServerEntry& Entry = NetLagServerDeferredQueue[i];
		if (Now >= Entry.ReleaseTime)
		{
			if (Entry.ToPlayerUniqueId == REPLAY_CLIENT_UNIQUE_ID ||
				FTsRep::Cache().IsEndpointRouteActive(
					Entry.ToPlayerUniqueId,
					Entry.EndpointGeneration,
					Entry.PrimarySessionToken))
			{
				FServerBroadcastClientsData::Get().SendBuffer(
					Entry.ToPlayerUniqueId,
					Entry.Priority,
					Entry.Data.GetData(),
					Entry.Data.Num());
			}

			// Update EMA of actual delivery delay.
			constexpr float Alpha = 0.2f;
			const float SampleMs = static_cast<float>((Now - Entry.EnqueueTime) * 1000.0);
			NetLagMeasuredAvgDelayMs = Alpha * SampleMs + (1.0f - Alpha) * NetLagMeasuredAvgDelayMs;

			NetLagServerDeferredQueue.RemoveAt(i, 1, EAllowShrinking::No);
			bFlushedAny = true;
		}
		else
		{
			++i;
		}
	}

	if (NetLagServerDeferredQueue.IsEmpty() &&
		!(DebugExecMap.Contains(EServerExecCmdType::Exec_NetLag) &&
		  DebugExecMap[EServerExecCmdType::Exec_NetLag].NumberValue > 0.0f))
	{
		// Lag disabled and queue drained — reset metric.
		NetLagMeasuredAvgDelayMs = 0.0f;
		STAT_SET_VALUE(NetLagActualAvgDelayMs, NetLagMeasuredAvgDelayMs)
	}

	if (bFlushedAny || NetLagMeasuredAvgDelayMs > 0.0f)
	{
		STAT_SET_VALUE(NetLagActualAvgDelayMs, NetLagMeasuredAvgDelayMs)
	}

	// NetLoss metric: reset when the feature is disabled, then push every tick.
	const bool bNetLossActive = DebugExecMap.Contains(EServerExecCmdType::Exec_NetLoss) &&
		DebugExecMap[EServerExecCmdType::Exec_NetLoss].NumberValue > 0.0f;
	if (!bNetLossActive)
	{
		NetLossMeasuredDropRatePercent = 0.0f;
	}
	STAT_SET_VALUE(NetLossActualDropRatePercent, NetLossMeasuredDropRatePercent)
}

void FTsRepRunnable::Exec(const EServerExecCmdType Cmd, PLAYER_UNIQUE_TYPE FromPlayerUniqueId, const FString& CmdValue)
{
	IS_TS_REP_THREAD()
	switch (Cmd)
	{
	case EServerExecCmdType::Exec_FlushNet:
		{
			PendingFlushNetOpDataDataList.Push(new FFlushNetOpData { });
			break;
		}
	case EServerExecCmdType::Exec_ReplayStartRecording:
		{
			if (IsRunningDedicatedServer())
			{
				RequestStartRecording();
			}
			break;
		}
	case EServerExecCmdType::Exec_ReplayStopRecording:
		{
			if (IsRunningDedicatedServer())
			{
				RequestStopRecording();
			}
			break;
		}
	case EServerExecCmdType::Exec_SendMessage:
		{
			if (IsRunningDedicatedServer() && !IsInGameThread())
			{
				// CmdValue from llu,d,s to uint64,uint8,string
				TArray<FString> OutArr;
				CmdValue.ParseIntoArray(OutArr, TEXT(","), true);
				if (OutArr.Num() >= 3)
				{
					uint64 PlayerUniqueId = FCString::Atoi64(*OutArr[0]);
					uint8 CmdType = FCString::Atoi(*OutArr[1]);
					FString Message = OutArr[2];
					// Send to Client.
					FTsRepWriter TsRepWriter;
					TsRepWriter << CmdType;
					TsRepWriter << Message;
					// Defaults spelled out (bNeedAcked=false, InPriority=LOW_PRIORITY) because the
					// debug-string macro carries the separating comma and cannot end the arg list.
					FTsRep::Thread()[ERepFun_Main]->PushRawData(TsRepWriter.GetData(), TsRepWriter.GetDataSize(), 0, PlayerUniqueId, EServerRawDataType::DataType_DebugMessageS2C, TSREP_DEBUG_STR(Message) false, LOW_PRIORITY);
				}
			}
			break;
		}
	case EServerExecCmdType::Exec_DoStop:
		{
			DoStop();
		}
		break;
	case EServerExecCmdType::Exec_DebugTsRepThread:
		{
			UE_LOG(LogTsRepThread, Log, TEXT("%s"), *FTsRep::ToString());
		}
		break;
	case EServerExecCmdType::Exec_PrintNetGUIDCache:
		{
			UE_LOG(LogTsRepThread, Log, TEXT("%s"), *FTsRep::Instance().ClientTsRepNetGUID()->ToString());
			break;
		}
	case EServerExecCmdType::Exec_DumpNetGUIDEntry:
		{
			// Runs on this rep thread, where FObjGUIDCacheData is actually populated (the game-thread
			// GM command reads an empty per-thread instance). CmdValue is the NetGUID ObjectId.
			const int64 NetGUIDObjectId = FCString::Atoi64(*CmdValue);
			UE_LOG(LogTsRepThread, Warning, TEXT("%s %s"),
				*ThreadName, *FTsRepUtils::DumpNetGUIDEntryRepThreadPart(NetGUIDObjectId));
			break;
		}
	case EServerExecCmdType::Exec_AuditNetGUIDMaps:
		{
			// Forward/reverse map-drift audit on this rep thread's FObjGUIDCacheData instance.
			UE_LOG(LogTsRepThread, Warning, TEXT("%s %s"),
				*ThreadName, *FTsRepUtils::AuditNetGUIDMaps());
			break;
		}
	case EServerExecCmdType::Exec_DownloadLoss100:
	case EServerExecCmdType::Exec_NoRPCAck:
		{
			if (!DebugExecMap.Contains(Cmd))
			{
				DebugExecMap.Add(Cmd).BoolValue = false;
			}
			DebugExecMap[Cmd].BoolValue = !DebugExecMap[Cmd].BoolValue;
			break;
		}
	case EServerExecCmdType::Exec_NetLoss:
	case EServerExecCmdType::Exec_NetLag:
		{
			DebugExecMap.FindOrAdd(Cmd).NumberValue = FCString::Atof(*CmdValue);
			break;
		}
	case EServerExecCmdType::Exec_CorruptObjData:
		{
			// TEST-ONLY: arm corruption of the next N received object-specific payloads on the
			// client. ClientDispatchReceivedData consumes one unit per corrupted payload. Empty
			// CmdValue defaults to 1. This drives the SerializeReturnedFalse_NoPropertyApplied_
			// ProtocolMismatchOrCorruptedPayload branch in ClientExecReceivedObjSpecificData,
			// which should then request a resend from the server.
			const double Count = CmdValue.IsEmpty() ? 1.0 : FCString::Atof(*CmdValue);
			DebugExecMap.FindOrAdd(Cmd).NumberValue = Count;
			UE_LOG(LogTsRepThread, Warning, TEXT("[Exec_CorruptObjData] Armed corruption for next %d object-specific payload(s)."),
				static_cast<int32>(Count));
			break;
		}
	case EServerExecCmdType::Exec_ClearObjGUIDRecord:
		{
			FObjGUIDCacheData::Get().Empty();
			break;
		}
	case EServerExecCmdType::Exec_KickAllClients:
		if (!IsInGameThread())
		{
			for (const auto PlayerUniqueId : FServerBroadcastClientsData::Get().GetKeys())
			{
				RemoveClientConnection(PlayerUniqueId);
			}
		}
		break;
	case EServerExecCmdType::Exec_GetValidClientPort:
		{
			const uint16 GeneratedPort = FTsRepRunnable::ClientGenerateValidPort();
			UE_LOG(LogTsRepThread, Log, TEXT("%s GeneratedPort[%d]."),
				ANSI_TO_TCHAR(__FUNCTION__),
				GeneratedPort);
		}
		break;
	case EServerExecCmdType::Exec_CheckGUID:
		{
			UE_LOG(LogTsRepThread, Log, TEXT("Exec_CheckGUID, FObjGUIDCacheData::Get() Count[%d]."),
				FObjGUIDCacheData::Get().Num());
			for (const auto& Item : FObjGUIDCacheData::Get().ObjectGUIDLookupMap)
			{
				OBJECT_UNIQUE_TYPE ObjUniqueId = Item.Key;
				FNetworkGUID ObjGUID = Item.Value.NetGUID;
				// Check in GameThread.
				AsyncTask(ENamedThreads::GameThread, [ObjUniqueId, ObjGUID]()
				{
					if (const UNetDriver* Driver = Cast<UNetDriver>(FTsRep::Cache().NetDriver);
						Driver && Driver->GuidCache.IsValid())
					{
						bool bValid = false;
						if (const auto ObjCache = Driver->GuidCache->ObjectLookup.Find(ObjGUID))
						{
							if (ObjCache->Object.IsValid() && ObjUniqueId == FTsRepUtils::GetUniqueID(ObjCache->Object.Get()))
							{
								bValid = true;
							}
						}
						if (!bValid)
						{
							UE_LOG(LogTsRepThread, Error, TEXT("Exec_CheckGUID Found Invalid GUID[%s] ObjUniqueId[%d]"),
								*ObjGUID.ToString(),
								ObjUniqueId);
						}
					}
				});
			}
		}
		break;
	case EServerExecCmdType::Exec_PrintProperty:
	{
		if (IsRunningDedicatedServer())
		{
			uint8 ThreadTypeByte = 255;
			FString PropertyName;
			FString DestinationFolder;
			if (!CmdValue.IsEmpty())
			{
				TArray<FString> OutArr;
				CmdValue.ParseIntoArray(OutArr, TEXT(","), true);
				check(OutArr.Num() >= 2);
				ThreadTypeByte = FCString::Atoi(*OutArr[0]);
				PropertyName = *OutArr[1];
				if (OutArr.Num() == 3)
				{
					DestinationFolder = *OutArr[2];
				}
			}
			FTsRepWriter TsRepWriter;
			TsRepWriter << PropertyName;
			TsRepWriter << DestinationFolder;
			if (ThreadTypeByte != 255 && FTsRep::Thread().GetActiveThreadTypes().Num() > 1)
			{
				if (ThreadTypeByte < ERepFun_Main && FTsRep::Thread()[static_cast<ETsRepFunType>(ThreadTypeByte)])
				{
					FTsRep::Thread()[static_cast<ETsRepFunType>(ThreadTypeByte)]->PushCommonPendingData(C_PrintPropertyByName, TsRepWriter.GetData(), TsRepWriter.GetDataSize());
				}
			}
			else
			{
				for (const auto ThreadType : FTsRep::Thread().GetActiveThreadTypes())
				{
					if (FTsRep::Thread()[ThreadType])
					{
						FTsRep::Thread()[ThreadType]->PushCommonPendingData(C_PrintPropertyByName, TsRepWriter.GetData(), TsRepWriter.GetDataSize());
					}
				}
			}
		}
		break;
	}
	case EServerExecCmdType::Exec_PrintObjTsRepArchives:
		{
			uint8 ThreadTypeByte = 255;
			FString DestinationFolder;
			if (!CmdValue.IsEmpty())
			{
				TArray<FString> OutArr;
				CmdValue.ParseIntoArray(OutArr, TEXT(","), true);
				ThreadTypeByte = FCString::Atoi(*OutArr[0]);
				if (OutArr.Num() == 2)
				{
					DestinationFolder = *OutArr[1];
				}
			}
			FTsRepWriter HelperTsRepWriter;
			HelperTsRepWriter << FromPlayerUniqueId;
			HelperTsRepWriter << DestinationFolder;
			if (ThreadTypeByte != 255 && FTsRep::Thread().GetActiveThreadTypes().Num() > 1)
			{
				if (ThreadTypeByte < ERepFun_Main && FTsRep::Thread()[static_cast<ETsRepFunType>(ThreadTypeByte)])
				{
					FTsRep::Thread()[static_cast<ETsRepFunType>(ThreadTypeByte)]->PushCommonPendingData(C_PrintObjTsRepArchives, HelperTsRepWriter.GetData(), HelperTsRepWriter.GetDataSize());
				}
			}
			else
			{
				for (const auto ThreadType : FTsRep::Thread().GetActiveThreadTypes())
				{
					if (FTsRep::Thread()[ThreadType])
					{
						FTsRep::Thread()[ThreadType]->PushCommonPendingData(C_PrintObjTsRepArchives, HelperTsRepWriter.GetData(), HelperTsRepWriter.GetDataSize());
					}
				}
			}
		}
		break;
	case EServerExecCmdType::Exec_PrintObjTsRepArchivesHasNeighboring:
		{
			uint8 ThreadTypeByte = 255;
			FString DestinationFolder;
			if (!CmdValue.IsEmpty())
			{
				TArray<FString> OutArr;
				CmdValue.ParseIntoArray(OutArr, TEXT(","), true);
				ThreadTypeByte = FCString::Atoi(*OutArr[0]);
				if (OutArr.Num() == 2)
				{
					DestinationFolder = *OutArr[1];
				}
			}
			FTsRepWriter HelperTsRepWriter;
			HelperTsRepWriter << FromPlayerUniqueId;
			HelperTsRepWriter << DestinationFolder;
			if (ThreadTypeByte != 255 && FTsRep::Thread().GetActiveThreadTypes().Num() > 1)
			{
				if (ThreadTypeByte < ERepFun_Main && FTsRep::Thread()[static_cast<ETsRepFunType>(ThreadTypeByte)])
				{
					FTsRep::Thread()[static_cast<ETsRepFunType>(ThreadTypeByte)]->PushCommonPendingData(C_PrintObjTsRepArchivesHasNeighboring, HelperTsRepWriter.GetData(), HelperTsRepWriter.GetDataSize());
				}
			}
			else
			{
				for (const auto ThreadType : FTsRep::Thread().GetActiveThreadTypes())
				{
					if (FTsRep::Thread()[ThreadType])
					{
						FTsRep::Thread()[ThreadType]->PushCommonPendingData(C_PrintObjTsRepArchivesHasNeighboring, HelperTsRepWriter.GetData(), HelperTsRepWriter.GetDataSize());
					}
				}
			}
		}
		break;
	case EServerExecCmdType::Exec_PrintAllRepDiagnostics:
		{
			uint8 ThreadTypeByte = 255;
			FString DestinationFolder;
			if (!CmdValue.IsEmpty())
			{
				TArray<FString> OutArr;
				CmdValue.ParseIntoArray(OutArr, TEXT(","), true);
				ThreadTypeByte = FCString::Atoi(*OutArr[0]);
				if (OutArr.Num() == 2)
				{
					DestinationFolder = *OutArr[1];
				}
			}
			FTsRepWriter HelperTsRepWriter;
			HelperTsRepWriter << FromPlayerUniqueId;
			HelperTsRepWriter << DestinationFolder;

			// Resolve the target thread set: a single thread if specified, otherwise every active
			// non-null thread. Expected = the number of threads we actually push to (the collector
			// writes the merged file once that many fragments arrive).
			TArray<ETsRepFunType> Targets;
			if (ThreadTypeByte != 255 && FTsRep::Thread().GetActiveThreadTypes().Num() > 1)
			{
				if (ThreadTypeByte < ERepFun_Main && FTsRep::Thread()[static_cast<ETsRepFunType>(ThreadTypeByte)])
				{
					Targets.Add(static_cast<ETsRepFunType>(ThreadTypeByte));
				}
			}
			else
			{
				for (const auto ThreadType : FTsRep::Thread().GetActiveThreadTypes())
				{
					if (FTsRep::Thread()[ThreadType])
					{
						Targets.Add(ThreadType);
					}
				}
			}

			if (Targets.Num() > 0)
			{
				// BeginCollect runs on this (Main worker) thread BEFORE any push, so Expected is set
				// before any worker's AsyncTask(GameThread) can call AddFragment.
				FAllRepDiagnosticsCollector::Get().BeginCollect(Targets.Num(), DestinationFolder);
				for (const auto ThreadType : Targets)
				{
					FTsRep::Thread()[ThreadType]->PushCommonPendingData(C_PrintAllRepDiagnostics, HelperTsRepWriter.GetData(), HelperTsRepWriter.GetDataSize());
				}
			}
			else
			{
				UE_LOG(LogTsRepThread, Warning, TEXT("Exec_PrintAllRepDiagnostics: no active rep threads to dump."));
			}
		}
		break;
	case EServerExecCmdType::Exec_PrintRepNetGUIDPairData:
		{
			uint8 ThreadTypeByte = 255;
			FString DestinationFolder;
			if (!CmdValue.IsEmpty())
			{
				TArray<FString> OutArr;
				CmdValue.ParseIntoArray(OutArr, TEXT(","), true);
				ThreadTypeByte = FCString::Atoi(*OutArr[0]);
				if (OutArr.Num() == 2)
				{
					DestinationFolder = *OutArr[1];
				}
			}
			FTsRepWriter HelperTsRepWriter;
			HelperTsRepWriter << DestinationFolder;
			if (ThreadTypeByte != 255 && FTsRep::Thread().GetActiveThreadTypes().Num() > 1)
			{
				if (ThreadTypeByte < ERepFun_Main && FTsRep::Thread()[static_cast<ETsRepFunType>(ThreadTypeByte)])
				{
					FTsRep::Thread()[static_cast<ETsRepFunType>(ThreadTypeByte)]->PushCommonPendingData(C_PrintRepNetGUIDPairData, HelperTsRepWriter.GetData(), HelperTsRepWriter.GetDataSize());
				}
			}
			else
			{
				for (const auto ThreadType : FTsRep::Thread().GetActiveThreadTypes())
				{
					if (FTsRep::Thread()[ThreadType])
					{
						FTsRep::Thread()[ThreadType]->PushCommonPendingData(C_PrintRepNetGUIDPairData, HelperTsRepWriter.GetData(), HelperTsRepWriter.GetDataSize());
					}
				}
			}
		}
		break;
	case EServerExecCmdType::Exec_PrintServerBroadcastClients:
		{
			PLAYER_UNIQUE_TYPE PlayerUniqueId = 0;
			FString DestinationFolder;
			if (!CmdValue.IsEmpty())
			{
				TArray<FString> OutArr;
				CmdValue.ParseIntoArray(OutArr, TEXT(","), true);
				if (OutArr.Num() == 2)
				{
					// ip,port,DSPort
					PlayerUniqueId = FCString::Atoi64(*OutArr[0]);
					DestinationFolder = *OutArr[1];
				}
				else
				{
					PlayerUniqueId = FCString::Atoi64(*CmdValue);
				}
			}
			FTsRepWriter HelperTsRepWriter;
			HelperTsRepWriter << PlayerUniqueId;
			HelperTsRepWriter << DestinationFolder;
			for (const auto ThreadType : FTsRep::Thread().GetActiveThreadTypes())
			{
				FTsRep::Thread()[ThreadType]->PushCommonPendingData(C_PrintServerBroadcastClients, HelperTsRepWriter.GetData(), HelperTsRepWriter.GetDataSize());
			}
		}
		break;
	case EServerExecCmdType::Exec_RequestResendObjsToOwner:
		{
			if (!CmdValue.IsEmpty())
			{
				uint64 PlayerUniqueId = FCString::Atoi64(*CmdValue);
				FTsRepEndpointLifecycleState LifecycleState;
				if (PlayerUniqueId > 0 &&
					FTsRep::Cache().GetEndpointLifecycleState(
						PlayerUniqueId, LifecycleState) &&
					LifecycleState.bRouteActive)
				{
					FTsRepWriter HelperTsRepWriter;
					HelperTsRepWriter << PlayerUniqueId;
					HelperTsRepWriter << LifecycleState.Generation;
					HelperTsRepWriter << LifecycleState.PrimarySessionToken;
					FString Ip;
					uint16 Port;
					FTsRepUtils::GetIPAndPortFromUniqueNumber(PlayerUniqueId, Ip, Port);
					UE_LOG(LogTsRepThread, Log, TEXT("Request Exec_RequestResendObjsToOwner from %llu(%s:%u)."), PlayerUniqueId, *Ip, Port);
					for (const auto ThreadType : FTsRep::Thread().GetActiveObjPlayerThreadTypes())
					{
						FTsRep::Thread()[ThreadType]->PushCommonPendingData(C_ResendObjsToOwner, HelperTsRepWriter.GetData(), HelperTsRepWriter.GetDataSize());
					}
				}
			}
		}
		break;
	case EServerExecCmdType::Exec_RequestUndoHandshake:
		{
			if (!CmdValue.IsEmpty())
			{
				uint64 PlayerUniqueId = FCString::Atoi64(*CmdValue);
				FServerBroadcastClientsData& BroadcastClients =
					FServerBroadcastClientsData::Get();
				if (PlayerUniqueId > 0 && BroadcastClients.Contains(PlayerUniqueId))
				{
					const uint64 EndpointGeneration =
						BroadcastClients.GetEndpointGeneration(PlayerUniqueId);
					const uint64 PrimarySessionToken =
						BroadcastClients.GetPrimarySessionToken(PlayerUniqueId);
					FTsRepWriter HelperTsRepWriter;
					HelperTsRepWriter << PlayerUniqueId;
					HelperTsRepWriter << EndpointGeneration;
					HelperTsRepWriter << PrimarySessionToken;
					for (const auto ThreadType : FTsRep::Thread().GetActiveThreadTypes())
					{
						FTsRep::Thread()[ThreadType]->PushCommonPendingData(C_ServerBroadcastClientsUndoHandshake, HelperTsRepWriter.GetData(), HelperTsRepWriter.GetDataSize());
					}
				}
			}
		}
		break;
	default: ;
	}
}

void FTsRepRunnable::ExecCommand(const EServerExecCmdType InCmdType, const PLAYER_UNIQUE_TYPE FromPlayerUniqueId, const FString& InCmdValue)
{
	PendingExecCommandList.Push(new FServerExecData { InCmdType, FromPlayerUniqueId, InCmdValue });
}

FString FTsRepRunnable::ToString() const
{
	IS_TS_REP_THREAD()
	FString RetStr = FString::Printf(TEXT("%s Connected clients: %d"), ANSI_TO_TCHAR(__FUNCTION__), FServerBroadcastClientsData::Get().Num());
	for (const auto PlayerUniqueId : FServerBroadcastClientsData::Get().GetKeys())
	{
		FString Str = FString::Printf(TEXT(" \n - [%llu] %s"), PlayerUniqueId, *FServerBroadcastClientsData::Get().ToString(PlayerUniqueId));
		RetStr += Str;
	}
	return RetStr;
}

// Static member initialization
TMap<ETsRepFunType, ETsRepFunType> FTsRepTriggerHierarchy::ParentMap;
TMap<ETsRepFunType, TArray<ETsRepFunType>> FTsRepTriggerHierarchy::ChildrenMap;

void FTsRepTriggerHierarchy::Initialize()
{
	// Clear existing mappings
	ParentMap.Empty();
	ChildrenMap.Empty();

	// Define trigger hierarchy relationships
	RegisterHierarchy(ERepFun_Main, ERepFun_Connections);
	RegisterHierarchy(ERepFun_Main, ERepFun_ObjRelevancy);
	RegisterHierarchy(ERepFun_Main, ERepFun_ReceiveMessage);
	RegisterHierarchy(ERepFun_Main, ERepFun_UniversalTravel);
	RegisterHierarchy(ERepFun_Main, ERepFun_SocketSending);
	RegisterHierarchy(ERepFun_Main, ERepFun_Replay);
	RegisterHierarchy(ERepFun_Main, ERepFun_GM);
}

void FTsRepTriggerHierarchy::GetAllDescendants(ETsRepFunType InType, TArray<ETsRepFunType>& OutDescendants)
{
	// Check if this trigger has any direct children
	const TArray<ETsRepFunType>* DirectChildren = ChildrenMap.Find(InType);
	if (!DirectChildren)
	{
		return;
	}

	// Add direct children to result
	for (ETsRepFunType Child : *DirectChildren)
	{
		OutDescendants.AddUnique(Child);

		// Recursively get descendants of each child
		GetAllDescendants(Child, OutDescendants);
	}
}

void FTsRepTriggerHierarchy::GetAllAncestors(ETsRepFunType InType, TArray<ETsRepFunType>& OutAncestors)
{
	// Check if this trigger has a parent
	const ETsRepFunType* Parent = ParentMap.Find(InType);
	if (!Parent)
	{
		return;
	}

	// Add parent to result
	OutAncestors.AddUnique(*Parent);

	// Recursively get ancestors of parent
	GetAllAncestors(*Parent, OutAncestors);
}

void FTsRepTriggerHierarchy::RegisterHierarchy(ETsRepFunType ParentType, ETsRepFunType ChildType)
{
	// Register parent-child relationship
	ParentMap.Add(ChildType, ParentType);

	// Add child to parent's children list
	TArray<ETsRepFunType>& Children = ChildrenMap.FindOrAdd(ParentType);
	Children.AddUnique(ChildType);
}
