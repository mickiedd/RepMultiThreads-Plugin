// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once
#include "CoreMinimal.h"
#include "Engine/NetSerialization.h"
#include "TsRepArchive.h"
#include "Enums/TsRepEnums.h"
#include "ProfileStructs.generated.h"

USTRUCT()
struct REPMULTITHREADS_API FTsRepNetProfileInfo
{
	GENERATED_BODY()
	UPROPERTY()
	uint64 NumBytesSent = 0;
	UPROPERTY()
	uint64 NumBytesReceived = 0;
	UPROPERTY()
	uint64 NumBytesOptimized = 0;
	UPROPERTY()
	uint64 NumBytesDrop = 0;
	UPROPERTY()
	uint64 NumPackets = 0;
	UPROPERTY()
	uint64 NumBunches = 0;
	UPROPERTY()
	uint64 NumRPCsDrop = 0;
	UPROPERTY()
	uint64 NumCachedRawData = 0;
	UPROPERTY()
	uint64 NumCachedDividedPacketData = 0;
	UPROPERTY()
	uint64 NumPendingResentRawData = 0;
	UPROPERTY()
	uint64 NumResetClientConnection = 0;
	UPROPERTY()
	uint64 NumPendingResentDividedPacketData = 0;
	UPROPERTY()
	int32 NumDeferredDividedResend = 0;
	UPROPERTY()
	int32 NumDeferredRawResend = 0;
	UPROPERTY()
	int32 NumClients = 0;
	UPROPERTY()
	int32 MSLimitationPerConnection = 0;

	// ---- ServerBroadcastClients zombie-connection census counts (tsrep.ZombieConnectionScan.Enable) ----
	// Set on Main by ServerReconcileZombieConnections each census interval. Non-zero on any of these
	// means a player entry is drifting across the per-thread FServerBroadcastClientsData singletons.
	// Divergent: present on some rep threads but not all (asymmetric Add/Remove fan-out). Orphan:
	// present on a rep thread with no live NetConnection. SoftDead: present but handshake undone.
	UPROPERTY()
	int32 ZombieDivergentConnections = 0;
	UPROPERTY()
	int32 ZombieOrphanConnections = 0;
	UPROPERTY()
	int32 ZombieSoftDeadConnections = 0;

	// ---- Command-queue pressure (per rep thread) --------------------------------------------------
	// The per-thread FServerBroadcastClientsData singletons are kept in sync by C_ServerBroadcastClients
	// Add/Remove commands drained from PendingCommonPendingDataList each tick. That drain is capped at
	// GMaxPendingDataPerTick; when a burst (e.g. mass actor spawn / high bandwidth) exceeds the cap the
	// loop breaks and the leftover commands slip to later ticks, which can reorder an Add ahead of its
	// Remove (or vice-versa) and leave a divergent/orphan entry. These counters expose that pressure so
	// it can be correlated with the zombie census: PendingQueueDepthPeak is the largest pre-drain queue
	// depth observed since the last stat push; PendingQueueTruncations counts drains that hit the cap.
	UPROPERTY()
	int32 PendingQueueDepthPeak = 0;
	UPROPERTY()
	int32 PendingQueueTruncations = 0;

	// ---- Per-connection replication CPU-cost metrics (tsrep.TimeBudgetProfile.Enable) ----------------
	// Measured on the rep thread in ServerTickTsRepArchive() for the main per-connection block
	// (variable + player-specific RPC pass), then set here each tick. Read against
	// MSLimitationPerConnection (the imposed cap) to decide the right TimeSecondsConsumePerConnection.
	// Note: covers the per-player variable/RPC pass, NOT the object-multicast (NetMulticast) RPC pass.

	// Highest single-player block cost observed this tick (ms). The peak drives budget sizing:
	// set the budget so a typical/peak tick completes without deferral. Per-tick value flashes by,
	// so also see PerConnRepCostPeakMs for the persistent high-water-mark.
	UPROPERTY()
	float PerConnRepCostMaxMs = 0.0f;

	// Running high-water-mark of PerConnRepCostMaxMs across ALL ticks since profiling was enabled
	// (never decreases while enabled; reset to 0 when tsrep.TimeBudgetProfile.Enable is off). This is
	// the "boundary" value to size the budget against -- it captures peak ticks the WS snapshot misses.
	UPROPERTY()
	float PerConnRepCostPeakMs = 0.0f;

	// Actual TOTAL wall-clock cost this tick (sum of every connection's block cost), including rejected
	// stall/outlier samples. This is the live elapsed cost observed for all connections; compare it with
	// PerTickSteadyCostMs to identify scheduler/lock/GC stalls rather than steady replication load.
	UPROPERTY()
	float PerTickTotalCostMs = 0.0f;

	// This tick's steady-state total after removing samples above tsrep.TimeBudgetProfile.OutlierMs.
	// This and its peak below drive the budget recommendation; the raw total above remains diagnostic.
	UPROPERTY()
	float PerTickSteadyCostMs = 0.0f;

	// Running high-water-mark of PerTickSteadyCostMs across all ticks. This -- not peak*N -- is the real
	// steady aggregate load the OVERALL budget must cover, since per-connection peaks rarely coincide.
	UPROPERTY()
	float PerTickTotalCostPeakMs = 0.0f;

	// Average per-player block cost across all sampled players this tick (ms).
	UPROPERTY()
	float PerConnRepCostAvgMs = 0.0f;

	// Number of players this tick whose block cost reached/exceeded their per-connection budget,
	// i.e. work was cut off and deferred to a later tick. Sustained non-zero = the cap is throttling.
	UPROPERTY()
	int32 PerConnRepBudgetHitCount = 0;

	// Number of players sampled this tick (denominator for PerConnRepCostAvgMs).
	UPROPERTY()
	int32 PerConnRepSampledPlayers = 0;

	// Transient outliers excluded from the cost stats (tsrep.TimeBudgetProfile.OutlierMs): cumulative
	// count and the largest one seen. A non-zero count with a huge peak = a stall or mass-join burst
	// occurred; it is intentionally kept out of the peaks/suggestion but surfaced here for visibility.
	UPROPERTY()
	int32 PerConnRepSpikeCount = 0;
	UPROPERTY()
	float PerConnRepSpikePeakMs = 0.0f;

	// ---- Suggested budget (derived from the measured peak; drives the tuning decision) --------------
	// Computed on the rep thread each tick while profiling is on, so the dashboard can show a concrete
	// recommended value next to the current config. Model: the per-connection cap covers the worst
	// steady single-connection cost; the overall pool covers the worst steady per-tick aggregate cost;
	// both include headroom and remain bounded by the rep-thread tick period.

	// Rep-thread tick period (ms) = 1000 / NetServerMaxTickRate. The hard ceiling the budget lives under.
	UPROPERTY()
	float RepTickPeriodMs = 0.0f;

	// Currently configured budgets (ms): the three TimeBudget CVars * 1000. Shown alongside the
	// suggestions so the operator sees the delta before applying.
	UPROPERTY()
	float MinBudgetConfiguredMs = 0.0f;
	UPROPERTY()
	float PerConnBudgetConfiguredMs = 0.0f;
	UPROPERTY()
	float OverallBudgetConfiguredMs = 0.0f;

	// Running peak of the per-tick AVERAGE per-connection cost (the "typical connection" basis for the
	// suggested minimum budget), distinct from the single-connection peak.
	UPROPERTY()
	float PerConnRepCostAvgPeakMs = 0.0f;

	// Suggested tsrep.TimeSecondsMinimumTimeBudget (ms): the crowded-regime floor. Covers a typical
	// connection (avgPeak * headroom, normally at least 0.1ms) but capped at
	// min(perConn suggestion, tickCeiling / N) so min * N cannot itself overrun the tick period.
	UPROPERTY()
	float SuggestedMinBudgetMs = 0.0f;

	// Suggested tsrep.TimeSecondsConsumePerConnection (ms): peak cost * headroom, clamped to
	// [min budget, tick period].
	UPROPERTY()
	float SuggestedPerConnBudgetMs = 0.0f;

	// Suggested tsrep.TimeSecondsConsumeOverall (ms): steady per-tick total peak * headroom, bounded by
	// a safe fraction of the tick period.
	UPROPERTY()
	float SuggestedOverallBudgetMs = 0.0f;

	// Ideal steady overall / tick-period ceiling * 100. > 100% means sustained aggregate replication
	// cannot fit in one tick period; reduce per-object cost (LOD) or shard the loop.
	UPROPERTY()
	float RepBudgetSaturationPercent = 0.0f;

	// Active allocation mode and shared-pool pressure. Mode 1 owns one pool per Variables/RPC worker.
	UPROPERTY()
	int32 TimeBudgetMode = 0;
	UPROPERTY()
	int32 BudgetPoolSkippedPlayers = 0;
	UPROPERTY()
	int32 BudgetPartiallyProcessedPlayers = 0;
	UPROPERTY()
	uint64 BudgetUnreliableRPCDrops = 0;
	UPROPERTY()
	uint64 BudgetPropertyDeferrals = 0;
	UPROPERTY()
	uint64 BudgetPropertyDeferredBytes = 0;
	UPROPERTY()
	float SharedPoolSpentMs = 0.0f;
	UPROPERTY()
	float SharedPoolRemainingMs = 0.0f;

	// Worker-qualified snapshots avoid last-writer-wins collisions between the independent Variables
	// and RPC runnables. Each worker enforces its own configured overall pool.
	UPROPERTY()
	float VariablesPerConnRepCostPeakMs = 0.0f;
	UPROPERTY()
	float VariablesPerTickSteadyCostMs = 0.0f;
	UPROPERTY()
	float VariablesPerTickTotalCostPeakMs = 0.0f;
	UPROPERTY()
	float VariablesSuggestedPerConnBudgetMs = 0.0f;
	UPROPERTY()
	float VariablesSuggestedOverallBudgetMs = 0.0f;
	UPROPERTY()
	float VariablesRepBudgetSaturationPercent = 0.0f;
	UPROPERTY()
	int32 VariablesBudgetPoolSkippedPlayers = 0;
	UPROPERTY()
	float VariablesSharedPoolSpentMs = 0.0f;
	UPROPERTY()
	float VariablesSharedPoolRemainingMs = 0.0f;

	UPROPERTY()
	float RPCPerConnRepCostPeakMs = 0.0f;
	UPROPERTY()
	float RPCPerTickSteadyCostMs = 0.0f;
	UPROPERTY()
	float RPCPerTickTotalCostPeakMs = 0.0f;
	UPROPERTY()
	float RPCSuggestedPerConnBudgetMs = 0.0f;
	UPROPERTY()
	float RPCSuggestedOverallBudgetMs = 0.0f;
	UPROPERTY()
	float RPCRepBudgetSaturationPercent = 0.0f;
	UPROPERTY()
	int32 RPCBudgetPoolSkippedPlayers = 0;
	UPROPERTY()
	float RPCSharedPoolSpentMs = 0.0f;
	UPROPERTY()
	float RPCSharedPoolRemainingMs = 0.0f;

	UPROPERTY()
	int32 NumNetworkObjects = 0;
	UPROPERTY()
	int32 NumActiveObjects = 0;
	UPROPERTY()
	int32 SocketEverConnected = 0;
	UPROPERTY()
	int32 SocketEverDisconnected = 0;
	UPROPERTY()
	int32 ObjGUIDCount = 0;
	UPROPERTY()
	int32 ObjTsRepArchiveCount = 0;
	UPROPERTY()
	int32 ActiveObjTsRepArchiveCount = 0;
	UPROPERTY()
	int32 PlayerTsRepArchiveCount = 0;
	/* UPROPERTY()
	int32 ObjPropertiesCount; */
	/* UPROPERTY()
	int32 PlayerPropertiesCount;*/
	/* UPROPERTY()
	int32 GlobalPropertiesCount;*/
	/* UPROPERTY()
	int64 ObjPendingAckedCount;*/
	UPROPERTY()
	int64 ObjAckedCount = 0;
	UPROPERTY()
	int64 InvalidObjAckedCount = 0;
	/* UPROPERTY()
	int64 SendingRetryCount;*/
	UPROPERTY()
	int64 PlayerAckedCount = 0;
	UPROPERTY()
	int64 GlobalAckedCount = 0;
	UPROPERTY()
	uint8 ResendRatioPercent = 0;
	UPROPERTY()
	int64 NetGUIDAckedCount = 0;
	UPROPERTY()
	int64 NetGUIDNotAckedCount = 0;
	/* UPROPERTY()
	int64 RPCEverToAckedCount;*/
	/* UPROPERTY()
	int64 RPCPendingToAckedCount;*/
	/* UPROPERTY()
	int64 RPCAckedCount;*/
	/* UPROPERTY()
	int64 RPCFailedToAckedCount;*/
	UPROPERTY()
	int32 UndoHandshakeCount = 0;
	UPROPERTY()
	int64 SentRPCCount = 0;
	UPROPERTY()
	int64 SentRPCBytes = 0;
	UPROPERTY()
	int64 SentDeNetGUIDBytes = 0;
	UPROPERTY()
	int64 SentRequestNewlyAdded = 0;
	UPROPERTY()
	int64 ReplayPacketsCount = 0;
	UPROPERTY()
	int64 PushingCount = 0;
	UPROPERTY()
	int64 ReplayCachesBytes = 0;
// Total flushes performed by ServerSaveObjGridLocation. Tracks object-grid update frequency.
	UPROPERTY()
	int64 ObjGridLocationSaveCount = 0;
// Total flushes performed by ServerTickSavePlayerLocation. Tracks player-position update frequency.
	UPROPERTY()
	int64 PlayerLocationSaveCount = 0;
// Total flushes performed by ServerTickSavePlayerObjRelevancy. Tracks player/object relevancy updates.
	UPROPERTY()
	int64 PlayerObjRelevancySaveCount = 0;

// Measured average delivery delay while NetLag simulation is enabled (milliseconds, EMA).
// Zero when NetLag simulation is disabled.
	UPROPERTY()
	float NetLagActualAvgDelayMs = 0.0f;

// Measured packet-loss rate while NetLoss simulation is enabled (percent, EMA, 0-100).
// Zero when NetLoss simulation is disabled.
	UPROPERTY()
	float NetLossActualDropRatePercent = 0.0f;

	// ---- Reliability metrics (added for live-ops dashboard) ----
// Server reliability health metrics. The Profile thread writes them through the
// reflection rollup, and the browser dashboard reads them through SerializeStats.
// They let live operations verify the full path: detect -> resend -> deliver.

// Total Msg_RawDataPacketIDMissingCheck reports accepted by the server after the
// handshake and recent-send guards.
	UPROPERTY()
	uint64 NumMissingReportsReceived = 0;

// Total missing-packet reports ignored by a guard (just-finished handshake, recent send,
// or MissingID > ServerCurrent). This should be far below NumMissingReportsReceived on
// a healthy connection.
	UPROPERTY()
	uint64 NumMissingReportsIgnored = 0;

// Total Msg_DividedPacketIDMissing reports accepted by the server.
	UPROPERTY()
	uint64 NumDividedMissingReportsReceived = 0;

// Times a deferred raw resend could not find its packet in the cache
// ("FETCH FAILED: PacketID=N not found in cache"). A persistent non-zero value
// usually means the cache TTL is too short or the player has stalled too long.
	UPROPERTY()
	uint64 NumResendFetchFailed = 0;

// Times a deferred divided resend could not find its packet in the cache.
	UPROPERTY()
	uint64 NumDividedResendFetchFailed = 0;

	// Divided resends abandoned for exceeding GRawDataMissingRetryCountLimitation.
	// The divided cache is fetch-once, so giving up is terminal: the fragment is never re-cached.
	// A sustained > 0 means this player's large-packet fragments never land within the retry budget.
	UPROPERTY()
	uint64 NumDividedResendRetryLimitDropped = 0;

// Total Msg_DividedPacketIDAcked messages received by the server (positive recovery signal).
	UPROPERTY()
	uint64 NumDividedAckedReceived = 0;

// Age in milliseconds of the oldest deferred raw-resend entry seen during the Profile
// rollup period. A sustained non-zero value means ServerTickSendingData is throttled too
// heavily or drains more slowly than work arrives.
	UPROPERTY()
	uint32 MaxDeferredRawResendAgeMs = 0;

// Maximum RetryCount seen during the Profile rollup period. Nearing
// GRawDataMissingRetryCountLimitation means the connection is close to its reset threshold.
	UPROPERTY()
	uint32 MaxResendRetryCountSeen = 0;

	// ---- Per-drain fairness caps (tsrep.RawResendPerDrainCap / DividedResendPerDrainCap / MissingReportPreCheckCap) ----
	// These validate that the fairness fix is engaging under heavy loss. Before the fix, one player's
	// large gap expanded into thousands of fetch+push+send ops in a single tick on shared threads,
	// stalling every OTHER player's replication. After the fix the per-player per-drain work is
	// bounded and the remainder is re-deferred. Non-zero Cap counts = the cap fired (a would-be
	// burst was bounded); ReDeferred = packet volume carried forward to later drains. Validation
	// signal: Cap rate rising during a heavy-loss player's session, correlated with reduced
	// NumResetClientConnection and stable client-uplink Gap/Deadlock for the OTHER players.
	UPROPERTY()
	uint64 NumRawResendFairnessCaps = 0;
	// Raw packets re-deferred (remainder of a capped range carried to the next drain). Exact:
	// MissingPacketIDs.Num() - successes - fetch-fails already seen this drain.
	UPROPERTY()
	uint64 NumRawResendReDeferred = 0;
	UPROPERTY()
	uint64 NumDividedResendFairnessCaps = 0;
	// Divided packets re-deferred. Upper bound (MissingDividedPacketIDs.Num() - successes); does
	// not subtract divided fetch-fails, so it slightly over-counts -- conservative.
	UPROPERTY()
	uint64 NumDividedResendReDeferred = 0;
	// Times the missing-report pre-check fetch loop hit its cap (receive-thread fairness).
	UPROPERTY()
	uint64 NumMissingReportPreCheckCapped = 0;

// Aggregated resend rate across all players (0-100 integer percent):
// sum(ResentPacketCount) / sum(TotalPacketsSent).
// Unlike ResendRatioPercent, this is not overwritten by one player's transient value,
// so it is suitable for dashboard trends.
	UPROPERTY()
	uint8 AggregateResendRatioPercent = 0;

// ---- Fields aggregated from client Msg_ClientReliabilityReport messages ----
// The server adds every client's delta to these uint64 values so the dashboard can
// compare client-detected gaps with reports actually accepted by the server.
	UPROPERTY()
	uint64 ClientReportedGapEvents = 0;

// Total times clients force the cache forward because of a large gap. Any sustained
// increase is an alert.
	UPROPERTY()
	uint64 ClientReportedLargeGapEvents = 0;

// Total out-of-order/resend packets received by clients. Compare with
// NumPendingResentRawData to measure server sends versus client receives.
	UPROPERTY()
	uint64 ClientReportedOutOfOrderReceives = 0;

// Total client deadlock-prevention triggers. Any non-zero value is a serious alert.
	UPROPERTY()
	uint64 ClientReportedDeadlockEvents = 0;

// ---- Client-reported packet-loss numerator and denominator (summed across clients) ----
// Clients report deltas accumulated from expected and missing packet slots; the server
// sums them. The dashboard calculates the global loss rate as
// ClientReportedMissingPackets / ClientReportedExpectedPackets.
// Compare it with AggregateResendRatioPercent: the former is loss detected by clients,
// while the latter is resend work performed by the server. The gap shows recovery coverage.
	UPROPERTY()
	uint64 ClientReportedExpectedPackets = 0;

	UPROPERTY()
	uint64 ClientReportedMissingPackets = 0;

// Maximum live client packet-loss rate (0-100), representing the worst connection.
// FMissingPacketDetector calculates it from a per-packet bitmap window; clients report
// the absolute value and the server keeps the maximum. This is the dashboard's current
// loss rate instead of the cumulative ratio above, which is a session average and can
// become misleading on an out-of-order channel because credit-back is limited by uint16 wrap.
	UPROPERTY()
	uint8 ClientRealTimeLossPercentMax = 0;

	// ---- Seamless-travel obj-data hygiene metrics (added 2026-06-25) ----------------------------
	// Verify the post-travel obj-specific-data fixes close their loop. The "detect -> wait-out-load
	// -> deliver" story for obj-data mirrors the reliability metrics above.

	// Server: times the seamless-travel obj-data stream reset fired (HandleSeamlessTravelPlayer /
	// PostLogin -> ResetClientObjDataStreamOnTravel). Roughly equals (player count * travels).
	UPROPERTY()
	uint64 NumObjDataStreamResetOnTravel = 0;

	// Server: cumulative cached raw packets purged by those resets. Proves the reset is doing real
	// work (a travel with stale packets in flight purges > 0; a clean travel purges 0).
	UPROPERTY()
	uint64 NumObjDataStreamResetPacketsPurged = 0;

	// ---- Client-reported obj-data retry outcomes (aggregated from Msg_ClientReliabilityReport) ----
	// The load-aware retry's closed loop: how often a packet resolved only AFTER waiting out the
	// post-travel async-load spawn lag (data SAVED), vs gave up because the object was stale/destroyed
	// (benign), vs gave up still-unresolved while acked (the bad case worth alarming on).

	// Client: obj-specific packets that resolved on retry attempt > 0 (the spawn-lag bridge worked).
	UPROPERTY()
	uint64 ClientReportedObjDataResolvedAfterWait = 0;

	// Client: obj-specific retries that gave up on a NotAcked GUID (object destroyed / never acked).
	// Benign - the client correctly declined to apply stale data.
	UPROPERTY()
	uint64 ClientReportedObjDataGaveUpStale = 0;

	// Client: obj-specific retries that gave up while still unresolved (NOT the benign NotAcked case).
	// Any sustained non-zero here means real property data is being lost - investigate.
	UPROPERTY()
	uint64 ClientReportedObjDataGaveUpUnresolved = 0;

	// Client: max observed wait-to-resolve for obj-specific data (ms). Drives tuning of
	// tsrep.ObjSpecificDataRetryBudgetSeconds - if this approaches the budget, raise it.
	UPROPERTY()
	uint64 ClientReportedObjDataMaxResolveWaitMs = 0;

	FString ToString();
	void SaveToFile();
};

USTRUCT()
struct REPMULTITHREADS_API FTsRepClientProfileInfo
{
	GENERATED_BODY()
	UPROPERTY()
	uint64 RequestHandshakeCount = 0;
	UPROPERTY()
	uint64 ReliableRPCsCount = 0;
	UPROPERTY()
	uint64 RequestMissingPacketIdCount = 0;
	UPROPERTY()
	uint64 ClientReceivedBytes = 0;
	UPROPERTY()
	uint64 ClientSentBytes = 0;
	UPROPERTY()
	uint32 ClientReceivedTimeSecond = 0;
	UPROPERTY()
	uint32 ClientSentTimeSecond = 0;

	// ---- Per-second bandwidth rates (aggregate socket bytes / s) ----
	// Computed on the client main (ERepFun_Main) thread each tick from deltas of the
	// cumulative ClientReceivedBytes / ClientSentBytes counters, then snapshotted to
	// ClientProfileInfo_GameThread for Blueprint and WS dashboard consumption. Cover all data
	// kinds (RPCs, properties, NetGUID, acks, heartbeats, divided packets, reliability
	// reports) since the source counters are raw RecvFrom/SendTo bytes.
	UPROPERTY()
	float BytesReceivedPerSecond = 0.f; // down rate
	UPROPERTY()
	float BytesSentPerSecond = 0.f;     // up rate
	UPROPERTY()
	FString ReceivedRecord;

	// ---- Client-side reliability metrics ----

// Times a client detected a sequence gap (MissingDetector or divided-gap trigger).
	UPROPERTY()
	uint64 GapEventCount = 0;

// Subset of GapEventCount where gap > GLargePacketGapThreshold forced the cache forward.
// It should be much lower than GapEventCount on a healthy connection; a sustained high
// value means the client is skipping windows that were never resent.
	UPROPERTY()
	uint64 LargeGapEventCount = 0;

// Out-of-order/resend packets received by the client. Compare with GapEventCount to see
// how much detected loss was recovered.
	UPROPERTY()
	uint64 OutOfOrderResentReceiveCount = 0;

// Client deadlock-prevention fallback triggers. Any non-zero value is an alert: a missing
// packet request timed out without a resend, so the client had to force the cache forward.
	UPROPERTY()
	uint64 DeadlockPreventionCount = 0;

	// ---- Packet-missing rate (raw BunchPacketID stream) ----
// Unlike the event counters above, these two values count packet slots and form the
// loss-rate numerator and denominator: MissingRate = MissingPacketCount / ExpectedPacketCount.
// They use a monotonic high-water mark. Advancing PacketID by N adds N expected slots and
// N-1 missing slots; skipped slots count as missing. Out-of-order/resend packets at or below
// the high-water mark are ignored to avoid double counting. This is raw detected loss;
// recovery is shown by OutOfOrderResentReceiveCount.

// Total expected packet slots (the loss-rate denominator).
	UPROPERTY()
	uint64 ExpectedPacketCount = 0;

// Total packet slots detected as missing (the loss-rate numerator).
	UPROPERTY()
	uint64 MissingPacketCount = 0;

// Live loss rate (0-100, worst value in the sliding window). FMissingPacketDetector updates
// its bitmap per packet; Msg_ClientReliabilityReport sends it and the server keeps the max.
// This replaces the cumulative MissingPacketCount/ExpectedPacketCount ratio as the dashboard's
// current loss rate; that ratio is a session average and can be misleading on out-of-order
// channels because credit-back is limited by uint16 wrap. See TsRepThread.h.
	UPROPERTY()
	uint8 RealTimeLossPercent = 0;

	// ---- Obj-specific-data retry outcomes (added 2026-06-25, client-side) -----------------------
	// Closed-loop metrics for the load-aware obj-data retry. Incremented on the game thread at the
	// retry success/give-up sites, reported to the server as deltas via Msg_ClientReliabilityReport,
	// and aggregated into FTsRepNetProfileInfo.ClientReportedObjData* for the dashboard.

	// Obj-specific packets that resolved on retry attempt > 0 - i.e. the object spawned after the
	// data arrived and the retry waited it out (post-travel async-load spawn lag bridged, data SAVED).
	UPROPERTY()
	uint64 ObjDataResolvedAfterWaitCount = 0;

	// Obj-specific retries that gave up because the GUID was NotAcked (object destroyed / never
	// acked). Benign: applying the data would have been wrong.
	UPROPERTY()
	uint64 ObjDataGaveUpStaleCount = 0;

	// Obj-specific retries that gave up while still unresolved and NOT in the benign NotAcked state.
	// Sustained non-zero = real property data lost. Primary alarm signal for the obj-data path.
	UPROPERTY()
	uint64 ObjDataGaveUpUnresolvedCount = 0;

	// Max observed wait-to-resolve for obj-specific data this session (ms). If it approaches
	// tsrep.ObjSpecificDataRetryBudgetSeconds, the budget is too tight for current load times.
	UPROPERTY()
	uint64 ObjDataMaxResolveWaitMs = 0;

// Convenience calculation: raw detected loss rate (0-100 percent). Returns 0 when Expected is 0.
	float GetMissingRatePercent() const
	{
		if (ExpectedPacketCount == 0) return 0.0f;
		return static_cast<float>(MissingPacketCount) / static_cast<float>(ExpectedPacketCount) * 100.0f;
	}
};

// Packet-loss statistics for one player connection, maintained per connection on the server.
struct REPMULTITHREADS_API FPlayerMissingPacketStats
{
// Total BunchPackets sent to this player. Count one after assigning a BunchPacketId and sending it.
	uint64 TotalPacketsSent = 0;

// Total resend events triggered by this player's missing packets. Count one for each actual resend loop.
	uint64 MissingEventCount = 0;

// Total individual packets resent for this player. Count one for each successful FetchCachedRawData and Push.
	uint64 ResentPacketCount = 0;

// Total connection resets caused by exceeding the retry limit.
	uint64 ConnectionResetCount = 0;

// Resend ratio = ResentPacketCount / TotalPacketsSent.
// It means how many packets the server resends on average for every 100 packets sent.
	float GetResendRatio() const
	{
		if (TotalPacketsSent == 0) return 0.0f;
		return static_cast<float>(ResentPacketCount) / static_cast<float>(TotalPacketsSent);
	}

	FString ToString(uint64 InPlayerUniqueId) const;
};

struct REPMULTITHREADS_API FStatOpData
{
    FString PropertyName;
    EStatOp Op;
    double PropertyValue;
};

struct REPMULTITHREADS_API FBandwidthProfileSingleData
{
	EServerRawDataType RawDataType;
	SIZE_T DataSize = 0;
	double TimeSeconds = 0;
	float FPS = 0.0f;
	float CPUUsage = 0;
	float MemoryUsage = 0;
	FString ObjName = TEXT("");
	FString ParentObjName = TEXT("");
	FVector_NetQuantize ObjLocation = FVector::Zero();
	bool bHasObjLocation = false;
	uint64 ToPlayerUniqueId = 0;
	uint64 FromPlayerUniqueId = 0; // Owner connection's player unique ID (set if Obj is an Actor with an owning connection)
	FVector_NetQuantize ToPlayerLocation = FVector::Zero();
	bool bHasPlayerLocation = false;
	double Distance = 0;
	FString DebugStr;
	FString ToString();
};

struct REPMULTITHREADS_API FBandwidthProfileData
{
	/** Maximum number of records kept in the ring buffer. Oldest entries are evicted when exceeded. */
	static constexpr int32 MaxRecords = 50000;

	TArray<FBandwidthProfileSingleData> BandwidthProfileData;
	void Add(EServerRawDataType InRawDataType, SIZE_T InDataSize, const uint32& InObjUniqueId, const FString& InObjName, uint64 InToPlayerUniqueId, const FString& InDebugStr);
	FString ToString();
	void SaveToFile();
	bool IsValid() const { return BandwidthProfileData.Num() > 0; }
	/** Move all records added since the last drain into OutRecords and clear the internal buffer. */
	void DrainRecentRecords(TArray<FBandwidthProfileSingleData>& OutRecords);
};

// ---- Client-side (receiver) bandwidth profiling --------------------------------------------------
// Receiver-oriented analogue of FBandwidthProfileSingleData. Captured per consumed item in
// ClientDispatchReceivedData (obj-specific records on the game thread with the resolved UObject name;
// Global/PlayerSpecify raw-data records on the rep thread; RPC records on the game thread with the
// target object GUID extracted from RPC serialization), gated by tsrep.ClientBandwidthProfile.Enable.
// Distinct from the server struct: there is no to/from-player context on the receiver, but the
// originating DS port, the source NetGUID, and the BunchPacketID are available and worth surfacing.
struct REPMULTITHREADS_API FClientBandwidthRecord
{
	EServerRawDataType RawDataType = EServerRawDataType::DataType_None;
	uint32 DataSize = 0;            // payload size in bytes (serialized property bytes for obj-specific, raw payload bytes for raw-data types)
	double TimeSeconds = 0;         // FPlatformTime::Seconds() at receive
	float FPS = 0.0f;               // client frame rate at receive
	float CPUUsage = 0.0f;          // client process CPU%
	float MemoryUsage = 0.0f;       // client process memory (MB)
	uint16 FromDSPort = 0;          // originating DS port (obj-specific data only; 0 otherwise)
	uint64 NetGUID = 0;             // source ActorGUID.ObjectId (obj-specific data only; 0 otherwise)
	uint16 BunchPacketID = 0;       // per-bunch packet id from the bunch header
	// Receiver-side ownership classification of the resolved object relative to the local player:
	// 0 = indeterminate (no object / non-actor / no local player), 1 = owned by local player (self),
	// 2 = owned by someone/something else. See FTsRepUtils::GetClientRecordOwnerType.
	uint8 OwnerType = 0;
	FString ObjName = TEXT("");     // best-effort resolved object name (obj-specific data only)
	FString DebugStr;
	FString ToString() const;
};

struct REPMULTITHREADS_API FClientBandwidthProfileData
{
	/** Maximum number of records kept in the ring buffer. Oldest entries are evicted when exceeded. */
	static constexpr int32 MaxRecords = 50000;

	TArray<FClientBandwidthRecord> Records;
	// Records are now added from the game-thread obj-data dispatch lambda (ClientDispatchReceivedData)
	// as well as from the rep thread, while DrainRecentRecords runs on the rep thread. The mutex
	// serializes Add/Drain so the cross-thread producer/consumer is safe.
	mutable FCriticalSection Mutex;
	void Add(EServerRawDataType InRawDataType, uint32 InDataSize, uint16 InFromDSPort, uint64 InNetGUID, uint16 InBunchPacketID, uint8 InOwnerType, const FString& InObjName, const FString& InDebugStr);
	bool IsValid() const { return Records.Num() > 0; }
	/** Move all records added since the last drain into OutRecords and clear the internal buffer. */
	void DrainRecentRecords(TArray<FClientBandwidthRecord>& OutRecords);
};
