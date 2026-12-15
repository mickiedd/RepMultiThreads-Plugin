// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once
#include "TsRepObjResyncPolicy.h"
#include "HAL/ThreadSafeBool.h"
#include "Misc/NetworkGuid.h"
#include "CoreMinimal.h"
// Defines WITH_EDITOR / UE_SERVER. CoreMinimal.h does not pull Misc/Build.h in, and the
// LogTsRepThread verbosity gate below depends on both, so include it explicitly rather
// than relying on a transitive include from a neighbouring header.
#include "Misc/Build.h"
#include "Misc/ScopeLock.h"
#include "TsRepArchive.h"
#include "TsRepArchive3Relevancy.h"
#include "IPAddress.h"
#include "TsRepRPCArchive.h"
#include "Containers/LockFreeList.h"
#include "HAL/Event.h"
#include "HAL/PlatformAtomics.h"
#include "HAL/Runnable.h"
#include "HAL/ThreadManager.h"
#include "Enums/TsRepEnums.h"
#include "Structs/ClientSideStructs.h"
#include "Structs/ProfileStructs.h"
#include "Structs/RPCStructs.h"
#include "Structs/ServerSideStructs.h"
#include "TsRepClientHandshakePolicy.h"
#include "TsRepReliableRpcTracker.h"
#include "TsRepSendingDataPolicy.h"
#include "TsRepClientFlowControl.h"
#include "TsRepReliableRPCReceiveHistory.h"

DECLARE_DWORD_COUNTER_STAT_EXTERN(TEXT("Num Space Grid Skipped"), STAT_Space_Grid_Skipped, STATGROUP_TsRepThread, );
DECLARE_DWORD_COUNTER_STAT_EXTERN(TEXT("Num Request Resend Objects Properties"), STAT_RequestResendObjectsProperties, STATGROUP_TsRepThread, );

class FTsRepStatUtils;
class UGameNetConnection;
struct FTsRepInstance;
struct FTsRepThreadPair;
extern bool GIsWaterMarkEnabled;
extern bool GIsTsRepThreadDebugEnabled;
extern FString GPlayerUniqueIdToDebug;
extern bool GIsObjSpecifyBufferDebugEnabled;
extern bool GIsTsRepThreadStatEnabled;
extern bool GIsTsRepThreadClientDebugEnabled;
// Client-only: master switch for receiver-side per-bunch bandwidth profiling (tsrep.ClientBandwidthProfile.Enable).
// Defined in TsRepThread_Client.cpp. Exported so the client tick (TsRepThread.cpp) and the module
// ticker (RepMultiThreads.cpp) can gate on it.
REPMULTITHREADS_API extern bool GClientBandwidthProfileEnabled;
REPMULTITHREADS_API extern bool GIsReliableMechanismEnabled;

// Maximum UDP datagram payload size (65535 - 20 IP header - 8 UDP header = 65507)
static constexpr uint32 kMaxUDPPacketSize = 65507u;

// Exported retry count for AsyncConditionTask usage across modules
extern REPMULTITHREADS_API int32 GRPCAsyncConditionTaskRetryCount;

#define IS_TS_REP_THREAD() checkf(GetWorkerThreadId() == FPlatformTLS::GetCurrentThreadId(), TEXT("%s(%u) != %s(%u)"), \
	*FThreadManager::GetThreadName(FPlatformTLS::GetCurrentThreadId()), FPlatformTLS::GetCurrentThreadId(), \
	*FThreadManager::GetThreadName(GetWorkerThreadId()), GetWorkerThreadId())

#define IS_IN_SAME_THREAD() static uint32 _ThreadIdCached = 0; if (_ThreadIdCached == 0) { _ThreadIdCached = FPlatformTLS::GetCurrentThreadId(); } else { check(_ThreadIdCached == FPlatformTLS::GetCurrentThreadId()); }

#define TS_REP_MAX_BUFFER_SIZE 1024

#if UE_EDITOR
#define TS_REP_MAX_BUFFER_SIZE_CS 10240
#else
#define TS_REP_MAX_BUFFER_SIZE_CS 1024
#endif

#define TS_REP_SERVER_PORT_DELTA 10000


#define REPLAY_CLIENT_UNIQUE_ID 0

// Match the native property queues. Object archives are local to each player tier.
#define PUBLIC_SET_VALUE(n, t, v) \
	do { \
		check(IsInGameThread()); \
		const auto RmtObjectId = FTsRepUtils::GetUniqueID(this); \
		const auto& RmtValue = (v); \
		for (const auto RmtTier : FTsRep::Thread().GetActiveObjPlayerThreadTypes()) \
		{ \
			FTsRep::Thread()[RmtTier]->Push##t(RmtObjectId, TEXT(#n), RmtValue); \
		} \
	} while (false)

#define PRIVATE_SET_VALUE(n, t, v) \
	do { \
		check(IsInGameThread()); \
		const auto RmtPlayerId = FTsRepUtils::GetPlayerUniqueId(this); \
		auto* RmtWorker = FTsRep::Thread()[ERepFun_Variables]; \
		if (RmtPlayerId && RmtWorker) \
		{ \
			RmtWorker->Push##t(TEXT(#n), (v), RmtPlayerId); \
		} \
	} while (false)

#define STAT_ADDITION_G(nn, v) \
	if (FTsRep::Thread()[ERepFun_Profile]) FTsRep::Thread()[ERepFun_Profile]->PushStatOpData(#nn, StatOp_Addition, v);

#define STAT_ADDITION(nn, v) \
if (GIsTsRepThreadStatEnabled) { if (IsTriggerEnabled(ERepFun_Profile)) NetProfileInfo.nn += v; else STAT_ADDITION_G(nn, v) }

#define STAT_SET_VALUE_G(nn, v) \
	if (FTsRep::Thread()[ERepFun_Profile]) { FTsRep::Thread()[ERepFun_Profile]->PushStatOpData(#nn, StatOp_Set, v);} else { NetProfileInfo.nn += v; }

#define STAT_SET_VALUE(nn, v) \
if (GIsTsRepThreadStatEnabled) { if (IsTriggerEnabled(ERepFun_Profile)) NetProfileInfo.nn = v; else STAT_SET_VALUE_G(nn, v) }

#define LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID(p) \
	GIsTsRepThreadDebugEnabled || (!GPlayerUniqueIdToDebug.IsEmpty() && FCString::Atoi64(*GPlayerUniqueIdToDebug) == p)

// TSREP_DEBUG_STR* macros used by PushObjData / PushRawData and the RPC push path now live in
// TsRepDebugStr.h (included via TsRepRPCArchive.h) so both layers share one definition.

#if !UE_BUILD_SHIPPING
// Shared, lock-guarded ledger for the ServerBroadcastClients zombie census.
//
// FServerBroadcastClientsData is a per-thread TThreadSingleton, so a thread may only legally read
// its OWN copy of the ServerBroadcastClients map. To detect zombies (entries that survive on some
// threads' copies after the client is gone) we scatter D_ServerBroadcastClientsCensus to every rep
// thread; each thread reports the keys IT holds into this single shared ledger, and Main reconciles
// the gathered picture against the authoritative live-connection set. This struct is the only piece
// of shared state involved -- every access is guarded by Mutex. Detection only; never mutates the
// singletons, so it cannot hide the leak it is measuring.
struct FServerBroadcastClientsCensus
{
	struct FPresence
	{
		// Rep threads (ETsRepFunType) whose per-thread singleton currently holds this player key.
		TArray<ETsRepFunType> PresentOnThreads;
		// Threads on which the entry is present but !IsValid() (handshake undone / soft-dead).
		TArray<ETsRepFunType> InvalidOnThreads;
	};

	// Process-wide singleton. Lives for the lifetime of the module; there is exactly one DS.
	static FServerBroadcastClientsCensus& Get()
	{
		static FServerBroadcastClientsCensus Instance;
		return Instance;
	}

	// Called by Main before scattering the census: clear the ledger and stamp the run parameters
	// so the reconcile pass can tell how many threads were expected to report.
	void BeginGather(int32 InExpectedThreadCount)
	{
		FScopeLock Lock(&Mutex);
		Presence.Reset();
		ExpectedThreadCount = InExpectedThreadCount;
		ReportedThreadCount = 0;
		MaxQueueDepthPeak = 0;
		MaxQueueDepthThread = ERepFun_Main;
		TotalQueueTruncations = 0;
	}

	// Called by each rep thread's census handler with the keys held in its own singleton copy plus
	// that thread's command-queue pressure since the last census (peak pre-drain depth + truncation
	// count). The queue pressure is what reorders C_ServerBroadcastClients Add/Remove under load, so
	// reporting it alongside the presence map lets one census line show cause (backpressure) next to
	// effect (divergent/orphan entries).
	void ReportThread(ETsRepFunType InThreadType, const TArray<PLAYER_UNIQUE_TYPE>& InKeys, const TSet<PLAYER_UNIQUE_TYPE>& InInvalidKeys,
		int32 InQueueDepthPeak, int32 InQueueTruncations)
	{
		FScopeLock Lock(&Mutex);
		for (const PLAYER_UNIQUE_TYPE Key : InKeys)
		{
			FPresence& P = Presence.FindOrAdd(Key);
			P.PresentOnThreads.AddUnique(InThreadType);
			if (InInvalidKeys.Contains(Key))
			{
				P.InvalidOnThreads.AddUnique(InThreadType);
			}
		}
		if (InQueueDepthPeak > MaxQueueDepthPeak)
		{
			MaxQueueDepthPeak = InQueueDepthPeak;
			MaxQueueDepthThread = InThreadType;
		}
		TotalQueueTruncations += InQueueTruncations;
		++ReportedThreadCount;
	}

	FCriticalSection Mutex;
	TMap<PLAYER_UNIQUE_TYPE, FPresence> Presence;
	int32 ExpectedThreadCount = 0;
	int32 ReportedThreadCount = 0;
	// Queue-pressure aggregates gathered this census (across all reporting threads).
	int32 MaxQueueDepthPeak = 0;
	ETsRepFunType MaxQueueDepthThread = ERepFun_Main;
	int32 TotalQueueTruncations = 0;
	// Throttle for the periodic reconcile Error log (seconds); mirrors GNoClientSocketErrorThrottleInterval.
	double LastZombieReportTimeSeconds = 0.0;
};
#endif // !UE_BUILD_SHIPPING

#define PUSH_1_PARAMS_ALL_THREADS(t,v1) \
	for (const auto ThreadType : FTsRep::Thread().GetActiveThreadTypes()) { PushCommonPendingDataWith1Params(t,v1,ThreadType); } \

#define PUSH_1_PARAMS_OBJ_PLAYER_THREADS(t,v1) \
	for (const auto ThreadType : FTsRep::Thread().GetActiveObjPlayerThreadTypes()) { PushCommonPendingDataWith1Params(t,v1,ThreadType); } \

#define PUSH_1_PARAMS_OBJ_PLAYER_RPC_THREADS(t,v1) \
	for (const auto ThreadType : FTsRep::Thread().GetActiveObjPlayerRPCThreadTypes()) { PushCommonPendingDataWith1Params(t,v1,ThreadType); } \

#define PUSH_1_PARAMS_REPLICATIONS_THREADS(t,v1) \
	for (const auto ThreadType : FTsRep::Thread().GetActiveReplicationVariablesThreadTypes()) { PushCommonPendingDataWith1Params(t,v1,ThreadType); } \

// Forward declarations for template functions (implementations at end of file after FTsRep is fully defined)
template<typename T1>
void PushCommonPendingDataWith1Params(const ECommonPendingDataType ClientMsgType, const T1 & Param1, const ETsRepFunType RepFunType = ERepFun_Main);

template<typename T1, typename T2>
void PushCommonPendingDataWith2Params(const ECommonPendingDataType ClientMsgType, const T1 & Param1, const T2 & Param2, const ETsRepFunType RepFunType = ERepFun_Main);

#define PUSH_2_PARAMS_ALL_THREADS(t,v1,v2) \
	for (const auto ThreadType : FTsRep::Thread().GetActiveThreadTypes()) { PushCommonPendingDataWith2Params(t,v1,v2,ThreadType); } \

#define PUSH_2_PARAMS_OBJ_PLAYER_THREADS(t,v1,v2) \
	for (const auto ThreadType : FTsRep::Thread().GetActiveObjPlayerThreadTypes()) { PushCommonPendingDataWith2Params(t,v1,v2,ThreadType); } \

#define PUSH_2_PARAMS_OBJ_PLAYER_RPC_THREADS(t,v1,v2) \
	PushCommonPendingDataWith2Params(t,v1,v2,ERepFun_RPCs);\
	for (const auto ThreadType : FTsRep::Thread().GetActiveObjPlayerThreadTypes()) { PushCommonPendingDataWith2Params(t,v1,v2,ThreadType); } \

template<typename T1, typename T2, typename T3>
void RouterPushCommonPendingDataWith3Params(const ECommonPendingDataType ClientMsgType, const T1 & Param1, const T2 & Param2, const T3 & Param3);

template<typename T1, typename T2, typename T3>
void PushCommonPendingDataWith3Params(const ECommonPendingDataType ClientMsgType, const T1& Param1, const T2& Param2, const T3& Param3, const ETsRepFunType RepFunType = ERepFun_Main);

#define ROUTER_PUSH_3_PARAMS_ALL_THREADS(t,v1,v2,v3) \
	RouterPushCommonPendingDataWith3Params(t,v1,v2,v3); \

#define PUSH_3_PARAMS_ALL_THREADS(t,v1,v2,v3) \
	for (const auto ThreadType : FTsRep::Thread().GetActiveThreadTypes()) { PushCommonPendingDataWith3Params(t,v1,v2,v3,ThreadType); } \

#define PUSH_3_PARAMS_OBJ_PLAYER_THREADS(t,v1,v2,v3) \
	for (const auto ThreadType : FTsRep::Thread().GetActiveObjPlayerThreadTypes()) { PushCommonPendingDataWith3Params(t,v1,v2,v3,ThreadType); } \

#define PUSH_3_PARAMS_OBJ_PLAYER_RPC_THREADS(t,v1,v2,v3) \
	PushCommonPendingDataWith3Params(t,v1,v2,v3,ERepFun_RPCs);\
	for (const auto ThreadType : FTsRep::Thread().GetActiveObjPlayerThreadTypes()) { PushCommonPendingDataWith3Params(t,v1,v2,v3,ThreadType); } \

template<typename T1, typename T2, typename T3, typename T4>
void RouterPushCommonPendingDataWith4Params(const ECommonPendingDataType ClientMsgType, const T1 & Param1, const T2 & Param2, const T3 & Param3, const T4 & Param4);

template<typename T1, typename T2, typename T3, typename T4>
void PushCommonPendingDataWith4Params(const ECommonPendingDataType ClientMsgType, const T1& Param1, const T2& Param2, const T3& Param3, const T4& Param4, const ETsRepFunType RepFunType = ERepFun_Main);

#define ROUTER_PUSH_4_PARAMS_ALL_THREADS(t,v1,v2,v3,v4) \
	RouterPushCommonPendingDataWith4Params(t,v1,v2,v3,v4); \

#define PUSH_4_PARAMS_ALL_THREADS(t,v1,v2,v3,v4) \
	for (const auto ThreadType : FTsRep::Thread().GetActiveThreadTypes()) { PushCommonPendingDataWith4Params(t,v1,v2,v3,v4,ThreadType); } \

#define PUSH_4_PARAMS_OBJ_PLAYER_THREADS(t,v1,v2,v3,v4) \
	for (const auto ThreadType : FTsRep::Thread().GetActiveObjPlayerThreadTypes()) { PushCommonPendingDataWith4Params(t,v1,v2,v3,v4,ThreadType); } \

#define PUSH_4_PARAMS_OBJ_PLAYER_RPC_THREADS(t,v1,v2,v3,v4) \
	PushCommonPendingDataWith4Params(t,v1,v2,v3,v4,ERepFun_RPCs);\
	for (const auto ThreadType : FTsRep::Thread().GetActiveObjPlayerThreadTypes()) { PushCommonPendingDataWith4Params(t,v1,v2,v3,v4,ThreadType); } \

template<typename T1, typename T2, typename T3, typename T4, typename T5>
void PushCommonPendingDataWith5Params(const ECommonPendingDataType ClientMsgType, const T1 & Param1, const T2 & Param2, const T3 & Param3, const T4 & Param4, const T5 & Param5, const ETsRepFunType RepFunType = ERepFun_Main);

template<typename T1, typename T2, typename T3, typename T4, typename T5, typename T6>
void PushCommonPendingDataWith6Params(const ECommonPendingDataType ClientMsgType, const T1& Param1, const T2& Param2, const T3& Param3, const T4& Param4, const T5& Param5, const T6& Param6, const ETsRepFunType RepFunType = ERepFun_Main);

template<typename T1, typename T2, typename T3, typename T4, typename T5>
void RouterPushCommonPendingDataWith5Params(const ECommonPendingDataType ClientMsgType, const T1& Param1, const T2& Param2, const T3& Param3, const T4& Param4, const T5& Param5);

#define ROUTER_PUSH_5_PARAMS_ALL_THREADS(t,v1,v2,v3,v4,v5) \
	RouterPushCommonPendingDataWith5Params(t,v1,v2,v3,v4,v5); \

#define PUSH_5_PARAMS_ALL_THREADS(t,v1,v2,v3,v4,v5) \
	for (const auto ThreadType : FTsRep::Thread().GetActiveThreadTypes()) { PushCommonPendingDataWith5Params(t,v1,v2,v3,v4,v5,ThreadType); } \

#define PUSH_5_PARAMS_OBJ_PLAYER_THREADS(t,v1,v2,v3,v4,v5) \
	for (const auto ThreadType : FTsRep::Thread().GetActiveObjPlayerThreadTypes()) { PushCommonPendingDataWith5Params(t,v1,v2,v3,v4,v5,ThreadType); } \

#define PUSH_6_PARAMS_ALL_THREADS(t,v1,v2,v3,v4,v5,v6) \
	for (const auto ThreadType : FTsRep::Thread().GetActiveThreadTypes()) { PushCommonPendingDataWith6Params(t,v1,v2,v3,v4,v5,v6,ThreadType); } \

template<class T, int TPaddingForCacheContention>
class REPMULTITHREADS_API TLockFreePointerListFIFOWithCounter
{
	TLockFreePointerListFIFO<T, TPaddingForCacheContention> List;
	TAtomic<int32> Counter{ 0 };

public:
	// Every producer transfers a heap allocation to the queue. Some workers
	// may finish before their siblings enqueue the final control messages.
	~TLockFreePointerListFIFOWithCounter()
	{
		while (T* Element = List.Pop())
		{
			delete Element;
		}
	}

	void Push(T* Element)
	{
		List.Push(Element);
		++Counter;
	}

	T* Pop()
	{
		T* Element = List.Pop();
		if (Element)
		{
			--Counter;
		}
		return Element;
	}

	void PopAll(TArray<T*>& OutArray) { List.PopAll(OutArray); Counter.Store(0); }

	int32 Num() const { return Counter.Load(); }
};

class FTsRep;
struct FTsRepArchive;
class FSocket;

struct REPMULTITHREADS_API FNetGUIDResendLimitTestStatus
{
	bool bStarted = false;
	bool bFinished = false;
	bool bPassed = false;
	bool bRemovedAtLimit = false;
	bool bAckReceived = false;
	int32 ExpectedSendCount = 0;
	int32 ObservedSendCount = 0;
	FString Detail;
};

struct FNetGUIDResendLimitTestRequest
{
	PLAYER_UNIQUE_TYPE PlayerUniqueId = 0;
	FTsRepNetGUIDPairData PairData;
	bool bCancel = false;
};

/**
 * Compile-time verbosity ceiling for LogTsRepThread.
 *
 * LogTsRepThread is the TsRep hot path's diagnostic channel, and a packaged client emits a large
 * volume of Display/Log/Verbose lines per replication tick that nothing on the client consumes.
 * On a packaged (non-editor) client we clamp the category's *compile-time* verbosity to Warning.
 * UE_PRIVATE_LOG gates every call with
 * `if constexpr (Verbosity <= Category.GetCompileTimeVerbosity())`, so each call below Warning is
 * dropped at compile time: the format string, the argument expressions (e.g. `*Obj->GetName()`)
 * and the static log record are all removed, not merely filtered at runtime. Warning/Error/Fatal
 * are unaffected.
 *
 * The ceiling is hard: FLogCategoryBase::SetVerbosity() clamps to CompileTimeVerbosity, so neither
 * `[Core.Log] LogTsRepThread=...` nor `-LogCmds="LogTsRepThread Verbose"` can raise it back on such
 * a build.
 *
 * UE_SERVER is deliberately excluded. A packaged dedicated server is non-editor too, and its
 * LogTsRepThread output is the primary diagnostic source for replication problems; editor builds
 * keep the full range as well.
 *
 * Define TSREP_THREAD_LOG_FULL_ON_CLIENT=1 (a Target.cs GlobalDefinitions entry) to opt a packaged
 * client back into the full range, e.g. when chasing a client-side replication bug.
 *
 * All translation units must agree on this value:
 * FLogSuppressionImplementation::AssociateSuppressImpl() fatals on a category declared twice with
 * different compile-time verbosity. WITH_EDITOR/UE_SERVER are per-target constants, so that holds.
 */
#ifndef TSREP_THREAD_LOG_FULL_ON_CLIENT
	#define TSREP_THREAD_LOG_FULL_ON_CLIENT 0
#endif

#if !WITH_EDITOR && !UE_SERVER && !TSREP_THREAD_LOG_FULL_ON_CLIENT
	DECLARE_LOG_CATEGORY_EXTERN(LogTsRepThread, Warning, Warning);
#else
	DECLARE_LOG_CATEGORY_EXTERN(LogTsRepThread, Log, All);
#endif

DECLARE_LOG_CATEGORY_EXTERN(LogTsRepReplay, Log, All);

/**
 * Hierarchical trigger structure that defines parent-child relationships between triggers
 * This allows for more efficient trigger management where enabling/disabling a parent
 * affects all its children automatically
 */
struct REPMULTITHREADS_API FTsRepTriggerHierarchy
{
	/** Maps a trigger to its parent trigger */
	static TMap<ETsRepFunType, ETsRepFunType> ParentMap;

	/** Maps a parent trigger to all its immediate children */
	static TMap<ETsRepFunType, TArray<ETsRepFunType>> ChildrenMap;

	/**
	 * Initializes the trigger hierarchy relationships
	 * Should be called during module startup
	 */
	static void Initialize();

	/**
	 * Gets all descendants (children, grandchildren, etc.) of a trigger
	 *
	 * @param InType The parent trigger type
	 * @param OutDescendants Array to be filled with all descendants
	 */
	static void GetAllDescendants(ETsRepFunType InType, TArray<ETsRepFunType>& OutDescendants);

	/**
	 * Gets all ancestors (parent, grandparent, etc.) of a trigger
	 *
	 * @param InType The child trigger type
	 * @param OutAncestors Array to be filled with all ancestors
	 */
	static void GetAllAncestors(ETsRepFunType InType, TArray<ETsRepFunType>& OutAncestors);

	/**
	 * Registers a parent-child relationship between triggers
	 *
	 * @param ParentType The parent trigger type
	 * @param ChildType The child trigger type
	 */
	static void RegisterHierarchy(ETsRepFunType ParentType, ETsRepFunType ChildType);
};

// Refactored packet detection classes
struct FMissingPacketResult
{
	bool bShouldSendReport = false;
	bool bPacketWasMissing = false;
	uint16 MissingPacketID = 0;
	bool bShouldUpdateCache = true;  // NEW: control cache updates
	// Reliability metric deltas surfaced to ClientProfileInfo by the caller.
	uint32 GapEvents = 0;
	uint32 LargeGapEvents = 0;
	uint32 OutOfOrderReceives = 0;
	uint32 DeadlockPreventionEvents = 0;
	// Packet-missing-rate deltas (raw BunchPacketID stream). ExpectedSlots is the number
	// of packet slots this forward advance spanned; MissingSlots is how many of them were
	// skipped (gap). Only set when the cache high-water-mark actually advances, so retransmits
	// and out-of-order packets don't double-count. See FTsRepClientProfileInfo::GetMissingRatePercent.
	uint32 ExpectedSlots = 0;
	uint32 MissingSlots = 0;
	// Credit-back: how many packet slots that were PREVIOUSLY booked as missing have now
	// arrived (late / out-of-order / in-sequence catch-up). The caller subtracts this from
	// the cumulative MissingPacketCount (floored at 0) so that a heavily-reordering channel
	// is not permanently scored as loss. Without this, a packet that merely arrives late is
	// counted missing on the forward jump and never credited when it shows up. See
	// FMissingPacketDetector::PendingMissingSlots.
	uint32 RecoveredSlots = 0;
};
class FMissingPacketDetector
{
private:
	double LastSendTime = 0.0;
	uint16 LastReportedMissingID = 0;
	// Total recovery age must be independent from LastSendTime. LastSendTime is refreshed on every
	// periodic NAK and is only a resend-cadence clock; using it for deadlock detection means a retry
	// cadence shorter than the deadlock timeout can keep an ordered stream blocked forever.
	double FirstMissingReportTime = -1.0;
	uint16 RecoveryMissingID = 0;

	// Monotonic high-water-mark used ONLY for the packet-missing-rate accounting.
	// Kept separate from the cache-update gating (CachedLastPacketID) so that a gap
	// whose cache update is deferred (waiting for resend) is measured exactly once,
	// not re-counted on every subsequent packet. 0 means "no packet seen yet".
	uint16 RateHighWaterMark = 0;

	// Packet slots that were counted as missing on a forward jump but have not yet
	// arrived. When a packet whose ID is in this set later arrives (out-of-order,
	// resend, or normal catch-up), it is credited back via RecoveredSlots and removed.
	// Bounded by GMissingRatePendingSlotCap: on overflow we drop the oldest tracked
	// slot (it stays counted as missing — the conservative direction) so this can never
	// grow without limit on a pathological stream. Purely a metric-accuracy structure;
	// it does NOT influence resend/cache-gating decisions.
	TSet<uint16> PendingMissingSlots;

	// ---- Real-time loss gauge (sliding bitmap window) ----------------------------------------
	// Replaces the cumulative MissingPacketCount/ExpectedPacketCount ratio as the dashboard's
	// "current loss" number. The cumulative ratio was a session average that stayed polluted by
	// early loss and whose credit-back (PendingMissingSlots, a TSet<uint16>) is fundamentally
	// capped by the uint16 ID space + wrap, so it could not credit heavy reordering and read as a
	// confusing ~60% on a lossless-but-reordering channel.
	//
	// This gauge tracks the last GMissingRateWindowSlots packet IDs in a packed bitmap (bit = that
	// ID has been received). Loss = (windowSize - setBits) / windowSize. It naturally handles
	// reordering (a late packet sets its bit, reducing loss) and EXCLUDES in-flight packets (they
	// are ahead of the high-water-mark, outside the window). IDs behind the window (very late) are
	// counted as lost once the window slides past them -- appropriate for a live-ops gauge.
	// Memory: GMissingRateWindowSlots/8 bytes (1 KB at default 8192) per client. Metric-only.
	TArray<uint8> RealTimeLossBitmap;   // packed bits, indexed by (PacketID % WindowSlots)
	uint16 RealTimeLossHWM = 0;          // highest packet ID received so far
	uint16 RealTimeLossStart = 0;        // first packet ID seen (window's left edge until it slides)
	int32  RealTimeLossSetBits = 0;      // count of set bits == received-in-window count
	int32  RealTimeLossAllocatedW = 0;   // power-of-two W the bitmap was sized for (detect runtime CVar change)
	bool   bRealTimeLossInitialized = false;

public:

	FMissingPacketResult CheckForMissingPackets(uint16 CurrentPacketID, uint16 LastKnownPacketID,
		double NowSeconds = -1.0);

	// Commit resend throttling state only after the caller has actually put the report on the
	// wire. CheckForMissingPackets merely proposes a report because the caller's socket send may
	// still fail.
	void MarkMissingReportSent(uint16 MissingPacketID, double NowSeconds = -1.0);

	void Reset();

	// Feeds one received packet ID into the sliding-window loss gauge. Call per received packet.
	void UpdateRealTimeLossGauge(uint16 PacketID);

	// Current real-time loss within the sliding window, 0..100. 0 until the stream starts.
	uint8 GetRealTimeLossPercent() const;

	// 是否应该通过 periodic check 重新上报缺包：
	// 条件1：有待确认的缺包（LastReportedMissingID > 0）
	// 条件2：距上次上报已超过 TimeoutSeconds（说明上报消息可能在网络中丢失，需要重试）
	// TimeoutSeconds <= 0 时忽略超时条件，只要有待确认缺包就返回 true
// Whether periodic checking should report the gap again:
// 1. A gap is waiting for confirmation (LastReportedMissingID > 0).
// 2. More than TimeoutSeconds have passed since the last report, so the report may have been lost.
// When TimeoutSeconds <= 0, ignore the timeout and return true whenever a gap is pending.
	bool ShouldRetryMissingReport(double TimeoutSeconds = 0.0) const
	{
		if (LastReportedMissingID == 0) return false;
		if (TimeoutSeconds <= 0.0) return true;
		return (FPlatformTime::Seconds() - LastSendTime) > TimeoutSeconds;
	}

	// Exposed for deterministic automation coverage and recovery diagnostics.
	double GetRecoveryAgeSeconds(double NowSeconds = -1.0) const;
};

struct FDiscontinuityResult
{
	bool bFoundDiscontinuity = false;
	int32 FirstDiscontinuityIndex = -1;
	uint16 LastValidPacketID = 0;
	int32 TotalGaps = 0;
	bool bShouldRequestMissing = false;  // Should we request missing packets from server?
	uint16 RequestMissingPacketID = 0;   // Which packet ID to request
};

class FPacketDiscontinuityDetector
{
private:
	TArray<uint16> PacketCache;
	// Received evidence has the same bounded lifetime as PacketCache. Counts preserve a
	// newer duplicate when an older occurrence is evicted or the cache prefix is trimmed.
	// Extended sequence keys distinguish retained receipts from different wraps of the
	// valid 1..65534 wire domain. Serial interpretation requires advances/reordering
	// strictly within half a cycle; an arbitrarily ancient wire duplicate is ambiguous.
	static constexpr int64 InvalidReceivedSequence = MIN_int64;
	static constexpr int64 ReceivedSequenceModulus = 65534;
	static constexpr int64 ReceivedSequenceHalfRange = ReceivedSequenceModulus / 2;
	TArray<int64> ReceivedPacketSequences;
	TMap<int64, int32> ReceivedPacketCounts;
	int64 ReceivedSequenceHighWater = InvalidReceivedSequence;
	int64 LastRequestedSequence = InvalidReceivedSequence;
	int64 PendingRequestSequence = InvalidReceivedSequence;
	double LastRequestTime = 0.0;       // Time of last missing packet request
	uint16 LastRequestedPacketID = 0;   // Last packet ID requested to prevent duplicates

public:

	void AddPacket(uint16 PacketID);

	FDiscontinuityResult DetectDiscontinuities(uint16 CurrentPacketID);

	// Detection and successful transmission are separate operations so a startup-suppressed or
	// failed request remains eligible on the next check.
	void MarkMissingRequestSent(uint16 MissingPacketID);

	void CleanupCache(int32 FirstDiscontinuityIndex);

	void ClearCache();

	int32 GetCacheSize() const { return PacketCache.Num(); }

private:
	int64 ExtendReceivedPacketID(uint16 PacketID);
	static uint16 PacketIDFromReceivedSequence(int64 Sequence);

	void RemoveCachedPacketPrefix(int32 Count);

	bool IsSequenceDiscontinuous(uint16 Previous, uint16 Current) const;

	void LogDiscontinuity(uint16 Previous, uint16 Current, int32 PrevIndex, int32 CurrIndex, uint16 CurrentPacketID) const;
};

struct FPacketProcessResult
{
	bool bShouldSendMissingReport = false;
	bool bPacketWasMissing = false;
	bool bShouldUpdateCachedID = true;
	uint16 NewCachedID = 0;
	uint16 MissingPacketID = 0;
	bool bDiscontinuityRequestMissing = false;  // Discontinuity detector found historical gap
	uint16 DiscontinuityMissingPacketID = 0;    // Packet ID to request from discontinuity
	// 客户端反馈给上层 reliability 指标的事件计数（per-call delta）。
	// 由 FMissingPacketDetector / FPacketDiscontinuityDetector 设置，
	// 上层调用方负责累加到 ClientProfileInfo 对应字段。
// Per-call delta event counters reported by the client reliability layer.
// FMissingPacketDetector and FPacketDiscontinuityDetector set them; the caller adds
// them to the corresponding ClientProfileInfo fields.
	uint32 GapEvents = 0;
	uint32 LargeGapEvents = 0;
	uint32 OutOfOrderReceives = 0;
	uint32 DeadlockPreventionEvents = 0;
	// Packet-missing-rate deltas, propagated from FMissingPacketResult. See that struct.
	uint32 ExpectedSlots = 0;
	uint32 MissingSlots = 0;
	// Credit-back for previously-missing slots that arrived late. Propagated from
	// FMissingPacketResult::RecoveredSlots. See that struct.
	uint32 RecoveredSlots = 0;
};

class FPacketIDManager
{
private:
	FMissingPacketDetector MissingDetector;
	FPacketDiscontinuityDetector DiscontinuityDetector;

public:

	// Per-session reliability state.
	// Previously these lived as `static thread_local` variables inside
	// FTsRepRunnable::ProcessMissingBunchPacketIdCheck, which leaked state
	// across (re)connects because the client thread persists. Owning them
	// here means Reset() (called on disconnect/Hello) clears them too.
	uint64 BunchDataSizeSum = 0;
	uint64 NumReliableGapAbandoned = 0;
	uint64 NumReliableGapDropped = 0;
	// Main rep thread only. A completed handoff does not reset either reliable stream.
	bool bObjResyncNeeded = false;
	bool bObjResyncSuperseded = false;
	uint32 ObjResyncWorldEpoch = 0;
	bool bHasObjResyncWorldEpoch = false;
	void ObserveObjResyncWorldEpoch(uint32 Epoch);
	uint64 ObjResyncWireSession = 0;
	uint64 SkippedRevision = 0;
	uint64 ObjResyncRevision = 0;
	uint32 ObjResyncRequestId = 0;
	// Never reset on a proof refresh: an exact-wire refresh can have delayed old ACKs.
	uint32 NextObjResyncRequestId = 0;
	int32 ObjResyncAttempts = 0;
	double LastObjResyncRequestTime = -1.0;
	uint64 LastObjResyncRequestWireSession = 0;
	// Reset() may be a same-wire proof refresh. Only a distinct active wire clears these.
	uint64 ObjResyncBudgetWireSession = 0;
	int32 ObjResyncSessionRequests = 0;
	int32 ObjResyncCompleted = 0;
	double LastObjResyncCompletedTime = -1.0;
	bool bObjResyncBudgetExhausted = false;
	uint64 NumClientObjResyncBudgetExhausted = 0;
	uint8 ObjResyncExpectedTiers = 0;
	uint8 ObjResyncAckedTiers = 0;
	uint32 PrepareObjResyncRequest(uint64 WireSession, double NowSeconds, PLAYER_UNIQUE_TYPE PlayerId = 0);
	bool ObserveObjResyncAck(uint64 WireSession, uint32 RequestId, uint8 ExpectedTiers, uint8 AckedTiers, double NowSeconds = -1.0);
	struct FSkippedRange
	{
		uint16 First;
		uint16 Last;
		bool bDivided;
		double CreatedSeconds;
		int32 Attempts = 0;
		int32 NextOffset = 0;
		TBitArray<> Pending;
	};
	TArray<FSkippedRange> SkippedRanges; // At most 16 recovery obligations, each bounded in age and attempts.
	uint16 FirstSkippedRawID = 0;
	uint16 FirstSkippedDividedID = 0;
	double LastSkippedRawRequestTime = -1.0;
	double LastDividedRequestTime = -1.0;
	void RecordSkippedRange(uint16 First, uint16 Last, bool bDivided, double NowSeconds = -1.0);
	void ObserveSkippedPacket(uint16 Id, bool bDivided);
	// Reserves one attempt before sending, including failed sends. Never returns unsafe serial distances.
	uint16 PrepareSkippedRequest(bool bDivided, uint16 CachedID, double NowSeconds);
	void RefreshSkippedHeads();
	void DropSkippedRange(int32 Index, const TCHAR* Reason);
	double LastPeriodicCheckTime = 0.0;
	double FirstCallTime = -1.0;
	uint16 LastReportedDividedMissingID = 0;
	// Fully parsed divided envelopes received ahead of the outer high-water mark. Their payloads
	// have already been consumed and ACKed, so retaining the IDs lets a later missing envelope
	// close the hole and coalesce the watermark without asking the server to resend those payloads.
	TSet<uint16> ReceivedDividedPacketIDsAhead;

	FPacketProcessResult ProcessPacket(uint16 PacketID, uint16 CurrentCachedLastID,
		double NowSeconds = -1.0);

	void Reset();

	// 是否应该通过 periodic check 重新上报缺包（上报消息可能丢失，需要重试）
// Whether periodic checking should report the gap again; the previous report may have been lost.
	bool ShouldRetryMissingReport(double TimeoutSeconds) const { return MissingDetector.ShouldRetryMissingReport(TimeoutSeconds); }
	void MarkMissingReportSent(uint16 MissingPacketID, double NowSeconds = -1.0)
	{
		MissingDetector.MarkMissingReportSent(MissingPacketID, NowSeconds);
	}
	void MarkDiscontinuityRequestSent(uint16 MissingPacketID) { DiscontinuityDetector.MarkMissingRequestSent(MissingPacketID); }
	double GetMissingRecoveryAgeSeconds(double NowSeconds = -1.0) const
	{
		return MissingDetector.GetRecoveryAgeSeconds(NowSeconds);
	}

	// Real-time sliding-window loss gauge (0..100). See FMissingPacketDetector::RealTimeLossBitmap.
	uint8 GetRealTimeLossPercent() const { return MissingDetector.GetRealTimeLossPercent(); }
};

// Final disposition of one WriteToArchiveAndPush attempt. Serialized outcomes are exclusive:
// Serialized = DedupSuppressed + Queued + QueueRejected. This is not a delivery/ACK receipt.
enum class ETsRepArchivePushOutcome : uint8
{
	NoChangeAfterLOD,
	AllRecipientFiltered,
	InitFailedOrNoProperties,
	InnerWriteEmpty,
	EmptyWriter,
	InvalidGuid,
	Unreachable,
	OtherFailure,
	SerializedDedupSuppressed,
	SerializedQueued,
	SerializedQueueRejected,
};

inline ETsRepArchivePushOutcome MergeArchivePushOutcome(ETsRepArchivePushOutcome Current, ETsRepArchivePushOutcome Next)
{
	// One attempt may target both player and replay. Accepted work wins; without any accepted
	// destination, a rejected enqueue must not be hidden by another destination's dedup result.
	if (Current == ETsRepArchivePushOutcome::SerializedQueued || Next == ETsRepArchivePushOutcome::SerializedQueued)
		return ETsRepArchivePushOutcome::SerializedQueued;
	if (Current == ETsRepArchivePushOutcome::SerializedQueueRejected || Next == ETsRepArchivePushOutcome::SerializedQueueRejected)
		return ETsRepArchivePushOutcome::SerializedQueueRejected;
	return Next;
}

// Per-worker-tick aggregate only. Archive3 records one enum locally per attempted write and emits
// these fields once at the end of the tick; no per-pair stat messages are generated.
struct FTsRepArchiveWriteOutcomeCounts
{
	int32 NoChangeAfterLOD = 0;
	int32 AllRecipientFiltered = 0;
	int32 InitFailedOrNoProperties = 0;
	int32 InnerWriteEmpty = 0;
	int32 EmptyWriter = 0;
	int32 InvalidGuid = 0;
	int32 Unreachable = 0;
	int32 OtherFailures = 0;
	int32 Serialized = 0;
	int32 DedupSuppressed = 0;
	int32 Queued = 0;
	int32 QueueRejected = 0;

	void Record(const ETsRepArchivePushOutcome Outcome)
	{
		switch (Outcome)
		{
		case ETsRepArchivePushOutcome::NoChangeAfterLOD:
			++NoChangeAfterLOD;
			break;
		case ETsRepArchivePushOutcome::AllRecipientFiltered:
			++AllRecipientFiltered;
			break;
		case ETsRepArchivePushOutcome::InitFailedOrNoProperties:
			++InitFailedOrNoProperties;
			break;
		case ETsRepArchivePushOutcome::InnerWriteEmpty:
			++InnerWriteEmpty;
			break;
		case ETsRepArchivePushOutcome::EmptyWriter:
			++EmptyWriter;
			break;
		case ETsRepArchivePushOutcome::InvalidGuid:
			++InvalidGuid;
			break;
		case ETsRepArchivePushOutcome::Unreachable:
			++Unreachable;
			break;
		case ETsRepArchivePushOutcome::SerializedDedupSuppressed:
			++Serialized;
			++DedupSuppressed;
			break;
		case ETsRepArchivePushOutcome::SerializedQueued:
			++Serialized;
			++Queued;
			break;
		case ETsRepArchivePushOutcome::SerializedQueueRejected:
			++Serialized;
			++QueueRejected;
			break;
		case ETsRepArchivePushOutcome::OtherFailure:
		default:
			++OtherFailures;
			break;
		}
	}

	int32 GetClassifiedAttempts() const
	{
		return NoChangeAfterLOD + AllRecipientFiltered + InitFailedOrNoProperties +
			InnerWriteEmpty + EmptyWriter + InvalidGuid + Unreachable + OtherFailures + Serialized;
	}

	bool IsAttemptFunnelClosed(const int32 Attempts) const
	{
		return Attempts == GetClassifiedAttempts();
	}

	bool IsSerializedFunnelClosed() const
	{
		return Serialized == DedupSuppressed + Queued + QueueRejected;
	}
};

class REPMULTITHREADS_API FTsRepRunnable final : public FRunnable
{
public:

	virtual ~FTsRepRunnable() override;
	FString ThreadName;

	// Builds the per-thread ObjTsRepArchives dump string (server side). Reused by both the
	// standalone C_PrintObjTsRepArchives / C_PrintObjTsRepArchivesHasNeighboring handlers and the
	// combined C_PrintAllRepDiagnostics handler. bNeighbouringOnly restricts the object set to the
	// grid neighbours of FromPlayerUniqueId (matching the replication Tick relevancy filter).
	FString BuildObjTsRepArchivesString(PLAYER_UNIQUE_TYPE FromPlayerUniqueId, bool bNeighbouringOnly);

	virtual uint32 Run() override;
	virtual bool Init() override;

	void ServerTickCommonPendingData();
	void ServerTickStatData();
	int32 ServerSend(uint64 ToPlayerUniqueId, bool bHasReliableBunch, uint8 InPriority,
		const void* PendingData, SIZE_T PendingDataSize, uint64 EndpointGeneration,
		uint64 PrimarySessionToken, int32 InRetryCount = NO_NEED_RETRY,
		uint16 InPreservedDividedPacketID = 0);
	void ClientTickReceivingMessage(bool& bClientSentSomething);
	void ClientTickCommonPendingData();
	// For GameThread
	void Tick(float DeltaTimeSeconds);
	void Clear();

	// Server Side.
	void ServerTickReceivedMessage();
	void TickExecData();
	bool RemoveClientConnection(PLAYER_UNIQUE_TYPE PlayerUniqueId,
		bool bDeepRemove = false,
		uint64 ExpectedEndpointGeneration = 0,
		uint64 ExpectedPrimarySessionToken = 0,
		uint64 CleanedPrimarySessionToken = 0);
	bool RemovePrimarySessionStateWithoutEndpoint(
		PLAYER_UNIQUE_TYPE PlayerUniqueId, bool bDeepRemove,
		uint64 CleanedPrimarySessionToken);
	void RunPlayerWideConnectionCleanup(
		PLAYER_UNIQUE_TYPE PlayerUniqueId, bool bDeepRemove,
		uint64 CleanupEndpointGeneration, uint64 EndpointPrimarySessionToken,
		uint64 CleanupPrimarySessionToken);
	void ServerTickPendingData();
	//void ServerTickSavingRelevancy();
	//void ServerTickClearingRelevancy(uint64 InCurrentFrameCounter);
	void ServerTickTsRepArchive();
	void ServerTickSendingData();
	bool HasQueuedClientSends();
	void ServerTickSendingUniversalData();
	void FlushNetLagServerDeferredQueue();
	void ServerTickClientSockets();
#if !UE_BUILD_SHIPPING
	// Zombie-connection census (DS, Main thread only, gated by tsrep.ZombieConnectionScan.Enable).
	// Throttled to tsrep.ZombieConnectionScanIntervalSeconds: scatters D_ServerBroadcastClientsCensus
	// to every rep thread and schedules ServerReconcileZombieConnections kDebugCheckDelayFrames later.
	void ServerScanZombieConnections();
	// Runs on Main after the scatter has drained: compares the gathered per-thread presence ledger
	// against the live-connection set (NetConnectionsLocalPlayerIds) and reports divergent / orphan /
	// soft-dead zombies. bForceLog dumps the full presence matrix regardless of count (console cmd).
	void ServerReconcileZombieConnections(bool bForceLog);
	double LastZombieScanTimeSeconds = 0.0;
#endif // !UE_BUILD_SHIPPING

	// Command-queue pressure counters for this thread's ServerTickCommonPendingData drain. Written only
	// on this rep thread (from the drain loop), read+reset by the census on this same thread, so no
	// synchronization is needed. PendingQueueDepthPeak = largest pre-drain PendingCommonPendingDataList
	// depth since last reset; PendingQueueTruncationCount = drains that hit GMaxPendingDataPerTick.
	// These expose the backpressure that reorders C_ServerBroadcastClients Add/Remove under load and so
	// likely drives the zombie census counts. See TsRepThread_Server.cpp ServerTickCommonPendingData.
	int32 PendingQueueDepthPeak = 0;
	int32 PendingQueueTruncationCount = 0;

#if !UE_BUILD_SHIPPING
	// Queue-backpressure window metrics, reset each census window alongside PendingQueueDepthPeak.
	// Written only on this rep thread's ServerTickCommonPendingData drain, read+reset on the same
	// thread by the census handler, so no synchronization is needed. Indexed by uint8(ECommonPendingDataType).
	//
	// PendingProcessedByType / PendingMaxWaitByType: drain-side histogram + per-type max queue-wait.
	// The histogram shows which command type is saturating the per-tick drain budget under a burst
	// (expected: C_ServerBroadcastClientsUpdateLastActiveTimeSeconds dominates ~90%). The max-wait
	// shows how long each type sat in the queue before being processed.
	//
	// PendingControlCmd*: connection-lifecycle commands (Add/Remove/Disconnect/Accept/UndoHandshake/
	// RemoveByPlayerUniqueIdToALL/GameThreadDisconnectClient) tracked as a group -- these are the ops
	// the orphan GC / CleanUp bridge / handshake-timeout enqueue to clean zombies, so their queue-wait
	// is the direct measure of "did the bandwidth burst halt cleanup". If PendingControlCmdMaxWaitSeconds
	// is large while the drain is dominated by a data type, the causality is confirmed.
	uint32 PendingProcessedByType[256] = {};
	float PendingMaxWaitByType[256] = {};
	uint32 PendingControlCmdProcessed = 0;
	float PendingControlCmdMaxWaitSeconds = 0.f;
	float PendingControlCmdSumWaitSeconds = 0.f;
	double PendingBackpressureLastLogTimeSeconds = 0.0;
#endif // !UE_BUILD_SHIPPING

	void ServerTickReplayPendingData();
	void ServerTickPlayerTravelData();
	void ReadMessageFromClient(FTsRepReader& TsRepReader, const FTsRepEndpointKey& SourceEndpoint,
		uint64 WireSessionId, bool bHasWireSession, uint64 AcceptanceDatagramHash);
	void SendWatermarkMismatchError(const FTsRepEndpointKey& SourceEndpoint, uint16 OutServerPort, uint8 ReceivedWaterMark, uint64 WireSessionId, uint64 PlayerId);
	void HandleRawDataPacketIDMissingCheck(FTsRepReader& TsRepReader, PLAYER_UNIQUE_TYPE OutUniquePlayerId);
	void HandleDividedPacketIDMissing(FTsRepReader& TsRepReader, PLAYER_UNIQUE_TYPE OutUniquePlayerId);
	void HandleDividedPacketIDAcked(FTsRepReader& TsRepReader, PLAYER_UNIQUE_TYPE OutUniquePlayerId);
	// Reads 4×uint64 deltas and adds them to the corresponding aggregate fields on FTsRepNetProfileInfo.
	void HandleClientReliabilityReport(FTsRepReader& TsRepReader, PLAYER_UNIQUE_TYPE OutUniquePlayerId);
	// Emits a single Log-level line summarising the current reliability counters.
	// Throttled by tsrep.ReliabilitySummaryLogIntervalSeconds; meant to run from the Profile
	// thread right after ServerTickStatData() so NetProfileInfo is freshly rolled up.
	void TickReliabilitySummaryLog();
	void ResetClientConnection(PLAYER_UNIQUE_TYPE InPlayerUniqueId, uint16 InPendingMissingPacketID, int32 InRetryCount);
	// A raw reliable-stream gap this large is treated as a broken client network path. The
	// connection is closed on the game thread so the client returns to login and can retry cleanly.
	// The observation gate lets one transient burst recover; the immediate threshold remains
	// available for clearly unrecoverable backlogs.
	bool ObserveLargeRawGapAndShouldKick(PLAYER_UNIQUE_TYPE InPlayerUniqueId, int32 InMissingPacketCount, uint16 InMissingPacketID);
	bool ShouldKickObservedLargeRawGap(PLAYER_UNIQUE_TYPE InPlayerUniqueId, int32 InMissingPacketCount);
	void ClearLargeRawGapObservation(PLAYER_UNIQUE_TYPE InPlayerUniqueId);
	void KickClientForLargeRawGap(PLAYER_UNIQUE_TYPE InPlayerUniqueId, int32 InMissingPacketCount, uint16 InMissingPacketID);

	// Seamless-travel reset (rep thread). On a seamless travel the persistent connection survives, so
	// RemoveClientConnection never runs and pre-travel obj-specific packets keep draining / being
	// resent to a client that has already torn down the old world (they reference old-world NetGUIDs
	// that will never resolve there). This purges the player's cached raw packets and pending raw/
	// divided resends and resets the reliable PacketID, WITHOUT kicking the client or force-resending
	// objects (the new world replicates fresh). Triggered from DoHandlePlayerLogin via
	// C_ResetClientObjDataStreamOnTravel.
	void ResetClientObjDataStreamOnTravel(PLAYER_UNIQUE_TYPE InPlayerUniqueId);
	void RequestClientStreamRestart(PLAYER_UNIQUE_TYPE PlayerId);
	void TickClientStreamRestarts();
	void ClientTickObjResync(double NowSeconds);
	bool ClientReceiveObjResyncAck(const void* Data, SIZE_T Size);
	bool ServerHandleObjResyncRequest(PLAYER_UNIQUE_TYPE PlayerId, uint64 Generation,
		uint64 PrimaryToken, uint64 WireSession, uint32 RequestId, double NowSeconds);
	void ServerSendObjResyncAck(PLAYER_UNIQUE_TYPE PlayerId, uint64 Generation,
		uint64 PrimaryToken, uint64 WireSession, uint32 RequestId, uint8 ExpectedTiers, uint8 AckedTiers);
	struct FObjResyncServerLimit
	{
		double LastRequestSeconds = -1.0;
		uint64 PrimaryToken = 0;
		uint64 WireSession = 0;
		int32 Fanouts = 0;
		bool bExhausted = false;
	};
	uint64 NumServerObjResyncBudgetExhausted = 0;
	// Main owns session state; only retired primary sessions are pruned on requests.
	TMap<PLAYER_UNIQUE_TYPE, FObjResyncServerLimit> ObjResyncServerLimits;
	struct FPendingStreamRestart { uint64 Generation; uint64 PrimaryToken; };
	TMap<PLAYER_UNIQUE_TYPE, FPendingStreamRestart> PendingStreamRestarts; // Main rep thread only.
	void DoDeNetGUIDByDSPort(uint16 OutDeadDSPort);
	void ReadUniversalMessageFromLord(FTsRepReader& TsRepReader);
	// Non-lock-free.
	void PushNetGUIDRawData(const uint64 InPlayerUniqueId, uint16 InFromDSPort, FNetworkGUID InOuterNetGUID, FNetworkGUID InNetGUID, const FString& InObjName, FVector InObjLocation = FVector::Zero(), FRotator InObjRotation = FRotator::ZeroRotator);
	// Lock free Interface
	void ServerSavePlayerObjRelevancy(const PLAYER_UNIQUE_TYPE InPlayerUniqueId,
		const OBJECT_UNIQUE_TYPE InObjUniqueId, bool bForceNewlyAdded,
		uint64 InEndpointGeneration = 0, uint64 InPrimarySessionToken = 0);
	void ServerTickSavePlayerObjRelevancy(bool bForceNewlyAdded);
	void ServerRemovePlayerObjRelevancy(const PLAYER_UNIQUE_TYPE InPlayerUniqueId, const OBJECT_UNIQUE_TYPE InObjUniqueId);
	void ServerSaveObjGridLocation(OBJECT_UNIQUE_TYPE InObjUniqueId, const FVector& InLocation);
	void ServerTickSaveObjGridLocation();
	void ServerSavePlayerLocation(PLAYER_UNIQUE_TYPE InPlayerUniqueId, const OBJECT_UNIQUE_TYPE InObjUniqueId, const FVector& InLocation);
	void ServerTickSavePlayerLocation();
	void ServerMarkObjBegunPlay(OBJECT_UNIQUE_TYPE InObjUniqueId);
	void ServerTickUniversalObjects();
	static void AddObjGUIDPairData(const OBJECT_UNIQUE_TYPE InUniqueObjID, const FTsRepNetGUIDPairData& InObjGUIDPairData);
	void RegisterTsRepArchive(const OBJECT_UNIQUE_TYPE InUniqueObjID, const FTsRepArchive& TemplateArchive);
	void RemoveObjRelevancy(const PLAYER_UNIQUE_TYPE InPlayerUniqueId, const OBJECT_UNIQUE_TYPE InUniqueObjID);
	static void SaveConnectionToObjUniqueId(const PLAYER_UNIQUE_TYPE InPlayerUniqueId, const OBJECT_UNIQUE_TYPE InUniqueObjID);

	// Game-thread entry point: schedule a seamless-travel obj-data stream reset for this player on the
	// Main rep thread (where the reliability/cached-raw state lives). Called from DoHandlePlayerLogin
	// when a player's controller re-logs in after a seamless travel on the persistent connection.
	static void RequestResetClientObjDataStreamOnTravel(const PLAYER_UNIQUE_TYPE InPlayerUniqueId);
	//static void SavedObjConnectionRelevancy(const PLAYER_UNIQUE_TYPE PlayerUniqueID, const OBJECT_UNIQUE_TYPE InObjUniqueId, uint64 InCurrentFrameCounter, const FVector& InLocation);
	//static void SavePlayerLocation(const PLAYER_UNIQUE_TYPE PlayerUniqueID, const FVector& InLocation);
	static void RemovePlayerLocation(PLAYER_UNIQUE_TYPE PlayerUniqueID,
		uint64 EndpointGeneration, uint64 EndpointPrimarySessionToken,
		uint64 CleanupPrimarySessionToken);
	static void AddTsRepNetGUIDPairData(const uint32 InObjUniqueId, const FTsRepNetGUIDPairData& InTsRepNetGUIDPairData);
	static void RemoveTsRepNetGUIDPairData(const uint32 InObjUniqueId);
	static void RemoveNetGUIDObjUniqueIdPairData(const FNetworkGUID& InNetGUID);

    static TArray<uint16> GenerateMissingPacketIds(uint16 InCurrentPacketId, uint16 InMissingPacketIdStart,
        uint32 MaxItems = 65534)
    {
        TArray<uint16> OutPacketIds;
        const uint32 Count = FMath::Min(MaxItems,
            TsRepClientFlowControl::MissingPacketCount(InCurrentPacketId, InMissingPacketIdStart));
        OutPacketIds.Reserve(Count);
        for (uint32 Index = 0; Index < Count; ++Index)
            OutPacketIds.Add(TsRepClientFlowControl::MissingPacketAt(InMissingPacketIdStart, Index));
        return OutPacketIds;
    }

	// Client Side.
	void ClientTickReplay();
	int32 ClientRequestHelloFromServer(const uint16 PendingClientPort);
	int32 ClientResponseHelloToServer(uint16 ReceivedCode, uint64 RequestNonce,
		uint64 SocketGeneration, uint8 Watermark, const FGuid& Challenge);
	bool ClientReceivePacketData(int32 BytesReceived, uint8* Data, TArray<TSharedPtr<FClientSideObjData>>& OutReceivedObjDataList, TArray<TSharedPtr<FClientSideRawData>>& OutReceivedRawDataList, bool bReplay = false, bool bWithDebug = false, uint16 InDividedPacketID = 0, uint32* OutAcceptedSessionGeneration = nullptr);
	void ProcessMissingBunchPacketIdCheck(uint16 InDividedPacketID, uint16 BunchPacketID, uint16 BunchDataSize, EServerRawDataType RawDataType);
	// Use the target resolved by the payload's DS namespace, including delayed applications.
	void ProcessObjDataAcknowledgement(uint16 BunchPacketID, const FNetworkGUID& ActorGUID, SIZE_T InDataSize, uint16 FromDSPort, UObject* AppliedObject);
	static UObject* GetObjectFromNetGUID(const FNetworkGUID& InNetGUID);
	static void HandleNetGUIDProcessing(uint16 OutDSPort, FNetworkGUID OutOuterNetGUID, FNetworkGUID OutNetGUID, FVector OutObjLocation, FRotator OutObjRotation, const FString& OutObjName);
	void ClientDispatchReceivedData();
	void ClientHandlePendingData();
	void ClientDestroyReceivedBuffer();
	void ClientHandlePendingAckedBuffer();
	// Preserve the proven wire while its bounded C2S reliable RPC retry window drains.
	bool ClientDeferReconnectForPendingReliableRPCs();
	bool ClientDeferReconnectForPendingReliableRPCsLocked();
	// Retransmit an unconfirmed proof with its original nonce/challenge on its original socket.
	// Returns false only after the bounded retry budget fails the captured primary.
	bool ClientTickUnconfirmedProof(double NowSeconds, bool& bClientSentSomething);
	void ClientHandleReconnectWatchdog(bool bHadPendingData, bool& bClientSentSomething);
	static uint16 ClientGenerateValidPort();
	// Canonical router endpoint for this client, set once by the typed router-init snapshot and
	// never re-derived from a string. Replaces the former FString ServerIp (plan section 7).
	FTsRepEndpointKey ServerEndpoint;
	TAtomic<PLAYER_UNIQUE_TYPE> ClientPlayerId = 0;
	// Use as ID in TsRepThread to identify difference Clients on the Server.
	TAtomic<uint16> ServerPort = 0;

	// Public Interfaces
	FString ToString() const;
	// Published by the driver after the worker registry is ready. Zero pauses work.
	static TAtomic<int32> DriverTickRate;
	// Called once on the game thread after enqueuing comparison and relevancy updates.
	static void PublishServerFrame(uint64 Frame);
	static void PublishServerRPCs();
	void WakeForNetwork() { WorkerWake->Trigger(); }
	struct FObjectSendBatch;
	uint32 GetWorkerThreadId() const { return CachedThreadId.Load(); }
	bool IsRunning() const
	{
		return bRunning;
	}
	bool IsValid() const
	{
		return (IsReceivingSocketAvailable() || IsBroadcastSocketAvailable() || bPlayingReplay) && bRunning;
	}
	bool IsReceivingSocketAvailable() const
	{
		return IsRunningDedicatedServer() && ServerReceivedSocket != nullptr;
	}
	bool IsBroadcastSocketAvailable() const
	{
		if (IsRunningDedicatedServer()) return false;
		FScopeLock Lock(&ClientEndpointHandshakeMutex);
		return ClientSocket != nullptr;
	}
	// Bind the loopback inbox on the game thread, before publishing DriverTickRate.
	bool InitServerSockets(const uint16 Port, const uint16 InServerPort);
	// Non-Lock free
	void PushPlayerTravelData(uint16 InFromDSPort, uint16 MsgId, const void* Data, uint16 DataSize);
	TArray<FServerReceivedPlayerTravelData> ServerReceivedPlayerTravelDataList;
	// Lock free Interface
	void PushCommonPendingData(ECommonPendingDataType InType, const void* InData, uint16 InDataSize);
	// Handle one connection-lifecycle control command popped from either the priority lane
	// (PendingControlPendingDataList) or the data lane fallback. Single source of truth for the
	// Add/Remove/AcceptConnection/UndoHandshake/DisconnectNow/RemoveByPlayerUniqueIdToALL/
	// GameThreadDisconnectClient handlers so the priority lane and the main switch cannot drift.
	void ProcessControlLifecycleCommand(const FCommonPendingData* PendingData);
	void RouterPushCommonPendingData(ECommonPendingDataType InType, const void* InData, uint16 InDataSize);
	void PushUniversalData(ERouterTransferDataType InDataType, uint16 InToDSPort, const FNetworkGUID& InNetGUID, const void* InData, const SIZE_T InDataSize);
	void PushDeNetGUIDData(const uint16 InFromDSPort, const FNetworkGUID& InNetGUID, const PLAYER_UNIQUE_TYPE InPlayerUniqueId);
	void PushServerRPCAckedData(const PLAYER_UNIQUE_TYPE InPlayerUniqueId, uint16 InRPCMsgId, REL_RPCID_TYPE InRPCIDPendingAcked);
	void PushObjServerRPCAckedData(const PLAYER_UNIQUE_TYPE InPlayerUniqueId, uint16 InRPCMsgId, REL_RPCID_TYPE InRPCIDPendingAcked);
	// InDebugStr (non-Shipping only, see TSREP_DEBUG_STR_PARAM) feeds the D_BandwidthData profile
	// record only; pass it via TSREP_DEBUG_STR(...) so Shipping builds never construct the string.
	SIZE_T PushObjData(const void* Data, SIZE_T DataSizeBytes, const PLAYER_UNIQUE_TYPE InPlayerUniqueId, const uint16 InDSPort, const FNetworkGUID& InGUID, TSREP_DEBUG_STR_PARAM int32 InPriority = 10, bool bInNeedAck = false, bool bEnforceLocalTracking = true,
		TSharedPtr<const FTsRepWireSchemaEpoch, ESPMode::ThreadSafe> InWireSchemaEpoch = nullptr,
		uint32 InWireSchemaGeneration = 0, FObjectSendBatch* Sends = nullptr) const;
	SIZE_T PushRawData(const void* Data, SIZE_T DataSizeBytes, const OBJECT_UNIQUE_TYPE InObjUniqueID, const PLAYER_UNIQUE_TYPE InPlayerUniqueId, const EServerRawDataType InRawDataType, TSREP_DEBUG_STR_PARAM bool bNeedAcked = false, int32 InPriority = 10,
		TSharedPtr<const FTsRepWireSchemaEpoch, ESPMode::ThreadSafe> InWireSchemaEpoch = nullptr,
		uint32 InWireSchemaGeneration = 0) const;
	void PushDataAfterHandshakeFinish(FServerSideData*& PendingData);
	void PushNumber(OBJECT_UNIQUE_TYPE InObjUniqueID, const FString& Key, double Value);
	void PushBigInt(OBJECT_UNIQUE_TYPE InObjUniqueID, const FString& Key, int64 Value, ETsNetSerializationParamType InType = NS_BigInt);
	void PushStr(OBJECT_UNIQUE_TYPE InObjUniqueID, const FString& Key, FString Value);
	void PushBool(OBJECT_UNIQUE_TYPE InObjUniqueID, const FString& Key, bool Value);
	void PushVector(OBJECT_UNIQUE_TYPE InObjUniqueID, const FString& Key, const FVector& Value);
	void PushRotator(OBJECT_UNIQUE_TYPE InObjUniqueID, const FString& Key, const FRotator& Value);
	void PushStruct(OBJECT_UNIQUE_TYPE InObjUniqueID, const FString& Key, const TArray<uint8>& Value);
	void PushUStruct(OBJECT_UNIQUE_TYPE InObjUniqueID, const FString& Key, const TArray<uint8>& Value, const ETsNetSerializationParamType InType);
	void PushObject(OBJECT_UNIQUE_TYPE InObjUniqueID, const FString& Key, const uint64& Value);
	void PushObject(OBJECT_UNIQUE_TYPE InObjUniqueID, const FString& Key, const FNetworkGUID& Value);
	void PushNumber(const FString& Key, double Value);
	void PushBigInt(const FString& Key, int64 Value);
	void PushStr(const FString& Key, const FString& Value);
	void PushBool(const FString& Key, bool Value);
	void PushVector(const FString& Key, const FVector& Value);
	void PushRotator(const FString& Key, const FRotator& Value);
	void PushStruct(const FString& Key, const TArray<uint8>& Value);
	void PushNumber(const FString& Key, double Value, const PLAYER_UNIQUE_TYPE PlayerUniqueId);
	void PushBigInt(const FString& Key, int64 Value, const PLAYER_UNIQUE_TYPE PlayerUniqueId);
	void PushStr(const FString& Key, const FString& Value, const PLAYER_UNIQUE_TYPE PlayerUniqueId);
	void PushBool(const FString& Key, bool Value, const PLAYER_UNIQUE_TYPE PlayerUniqueId);
	void PushVector(const FString& Key, const FVector& Value, const PLAYER_UNIQUE_TYPE PlayerUniqueId);
	void PushRotator(const FString& Key, const FRotator& Value, const PLAYER_UNIQUE_TYPE PlayerUniqueId);
	void PushStruct(const FString& Key, const TArray<uint8>& Value, const PLAYER_UNIQUE_TYPE PlayerUniqueId);
	void PushUStruct(const FString& Key, const TArray<uint8>& Value, const PLAYER_UNIQUE_TYPE PlayerUniqueId);
	void AddNetType(OBJECT_UNIQUE_TYPE InObjUniqueID, OBJECT_UNIQUE_TYPE InOuterObjUniqueID, const FString& Key, uint8 Type, ETsRepReliableType InReliableType, bool bInUniversal, const ELifetimeCondition InLifetimeCondition, const FString& DebugName, ETsRepVisibleType InVisibleType = Visible_All);
	void AddNetType(const FString& Key, uint8 Type, ETsRepReliableType InReliableType);
	void AddNetType(PLAYER_UNIQUE_TYPE InPlayerUniqueId, const FString& Key, uint8 Type, ETsRepReliableType InReliableType, bool bInUniversal);

	void HandleHelloFromServer(uint16 InPort, uint64 InRequestNonce,
		uint8 InWatermark, const FGuid& Challenge);
	// Called by the primary UNetConnection receiver. A changed credential invalidates every
	// pending secondary-channel request/proof; periodic delivery of the same credential is a no-op.
	bool InstallEndpointBootstrapSecret(const FGuid& InBootstrapSecret);
	bool BeginClientPrimarySession(UGameNetConnection* PrimaryConnection);
	void SetClientPlayerId(PLAYER_UNIQUE_TYPE InPlayerId) { ClientPlayerId.Store(InPlayerId); }
	// Commits the one incompatible-server logout decision for this runnable lifecycle. Generation
	// validation, the canonical lifecycle gate, and the process-wide one-shot are claimed together
	// under ClientEndpointHandshakeMutex. Callers must release any gameplay locks before invoking
	// the actual logout command.
	bool TryCommitIncompatibleServerKick(uint32 ExpectedClientSessionGeneration,
		bool bRequireActiveWireSession = true);
	uint32 GetClientSessionGeneration() const
	{
		return ClientSessionGeneration.Load();
	}
	uint64 GetActiveWireSessionId() const
	{
		return ActiveWireSessionId.Load();
	}
	bool IsPlayingReplay() const
	{
		return bPlayingReplay;
	}
	// Generation-only admission is used inside an already exact-session-admitted object payload.
	// Keep the generation/session-presence observation atomic with endpoint lifecycle changes.
	bool IsDeferredClientPayloadGenerationCurrent(bool bReplay,
		uint32 ExpectedClientSessionGeneration) const;
	// Exact admission check for work deferred from the secondary receive thread to the game thread.
	// The mutex makes generation and active-session validation one atomic observation; callers must
	// release it before invoking gameplay/property/RPC delegates.
	bool IsDeferredClientPayloadSessionCurrent(bool bReplay,
		uint32 ExpectedClientSessionGeneration, uint64 ExpectedWireSessionId) const;

	void MarkAcked(PLAYER_UNIQUE_TYPE InPlayerUniqueId, bool bInAcked);
	void MarkAllObjsAcked(PLAYER_UNIQUE_TYPE InPlayerUniqueId, bool bInAcked);
	void CacheNetConnection(UNetConnection* InNetConnection, bool bAdd = true);
	void ClearObj(const OBJECT_UNIQUE_TYPE InObjUniqueId);
	void ExecCommand(EServerExecCmdType InCmdType, const PLAYER_UNIQUE_TYPE FromPlayerUniqueId = 0, const FString& InCmdValue = FString());
	// A zero/zero route is reserved for server-authoritative work. Client-triggered recovery must
	// carry the exact endpoint route through every queue and retry hop.
	void RequestResendObjectProperties(const PLAYER_UNIQUE_TYPE InPlayerUniqueId, const OBJECT_UNIQUE_TYPE InObjectUniqueId,
		const int32 InRetryCount, const uint64 InEndpointGeneration, const uint64 InPrimarySessionToken,
		bool bBypassResendCache = false);
	void RequestResendObjectsProperties(const PLAYER_UNIQUE_TYPE InPlayerUniqueId, const TArray<OBJECT_UNIQUE_TYPE> InObjectUniqueIds,
		const int32 InRetryCount, const uint64 InEndpointGeneration, const uint64 InPrimarySessionToken,
		bool bBypassResendCache = false);
	// Thread1, Save Obj-NetGUID
	void PushObjNetGUIDPairData(const OBJECT_UNIQUE_TYPE ObjectUniqueId, const FTsRepNetGUIDPairData& InObjNetGUIDPairData);
	// RPC
	// The trailing debug string on the Obj* variants is development-only (see TsRepDebugStr.h): it is
	// stored on FTsRPCData -> FTsRepRPCData and only ever read by profile/trace tooling. Pass it via
	// TSREP_DEBUG_STR_TAIL(...) and write no comma of your own before it.
	void PushClientRPCData(const PLAYER_UNIQUE_TYPE PlayerUniqueId, uint16 InMsgId, const TArray<uint8>& Value, ETsRPCReliability InReliability);
	void PushObjClientRPCData(const PLAYER_UNIQUE_TYPE PlayerUniqueId, const OBJECT_UNIQUE_TYPE ObjectUniqueId, uint16 InMsgId, const void* Value, const SIZE_T InValueSize, ETsRPCReliability InReliability, const TArray<FTsRepNetGUIDPairData>& InNetGUIDs TSREP_DEBUG_STR_PARAM_TAIL);
	void PushObjNetMulticastRPCData(const OBJECT_UNIQUE_TYPE ObjectUniqueId, uint16 InMsgId, const void* Value, const SIZE_T InValueSize, ETsRPCReliability InReliability, const TArray<FTsRepNetGUIDPairData>& InNetGUIDs TSREP_DEBUG_STR_PARAM_TAIL);
	void PushObjSimulatedNetMulticastRPCData(const OBJECT_UNIQUE_TYPE ObjectUniqueId, uint16 InMsgId, const void* Value, const SIZE_T InValueSize, ETsRPCReliability InReliability, const TArray<FTsRepNetGUIDPairData>& InNetGUIDs TSREP_DEBUG_STR_PARAM_TAIL);

	bool WriteToArchiveAndPush(const EServerRawDataType RawDataType, FTsRepArchive* InTsRepArchive,
		const PLAYER_UNIQUE_TYPE InPlayerUniqueId, const FTsRepNetGUIDPairData& InObjGUIDPairData,
		const OBJECT_UNIQUE_TYPE InObjectUniqueId = 0, bool bIgnoreLOD = false,
		bool bUsePreparedWrite = false, ETsRepArchivePushOutcome* OutPushOutcome = nullptr,
		uint64* OutPreparationCycles = nullptr, FTsRepWriteBatch* Batch = nullptr, FObjectSendBatch* Sends = nullptr);
	void ServerTickObjPlayerTsRepArchive();

	// Send ServerPRC Message
	int32 ClientSendServerRPC(const uint16 InClientConnectionPort, const EClientSendMessageType RPCType, const FNetworkGUID InObjGUID, const uint16 InMsgId, const TArray<uint8>& InBuffer, ETsRPCReliability InReliability);
	void RegisterNetGUIDsToObjSpecificRPC(const OBJECT_UNIQUE_TYPE ObjectUniqueId, TArray<FTsRepNetGUIDPairData>& InNetGUIDs);
	// For Stat Thread
	void PushStatOpData(const FString& InPropertyName, EStatOp InOp, double InValue);
	// Replay
	void RequestStartRecording();
	void RequestStopRecording();
	void RequestPlayDemoRecord(const FString& DemoFileName);
	void RequestUpdateFrameTime(float FrameTime);
	void StopDemoRecord();
	static void AddReplayPlayer();
	static void RemoveClientPlayer(PLAYER_UNIQUE_TYPE InPlayerUniqueId,
		uint64 EndpointGeneration, uint64 PrimarySessionToken);
	// Client Side Only.
	void ServerAck(FNetworkGUID InObjGUID, uint8 PropertyIndex) const;
	// For Obj Free.
	void ServerAck_RawData(const EServerRawDataType RawDataType, uint8 PropertyIndex) const;
	void DestroyClientSocket();
	bool ReCreateClientSocket(const FTsRepEndpointKey& Endpoint, uint64 ExpectedPrimarySessionToken);
	void FailClientSecondaryStartup(const FString& Reason);
	// TsRepRouter. The snapshot is immutable once enqueued; the Rep thread derives its own
	// socket address from it, so reconnect/travel teardown cannot invalidate a shared object.
	void InitRouterSocket(const FTsRepEndpointKey& Endpoint, uint16 DSPort,
		uint32 ExpectedClientSessionGeneration, uint64 ExpectedPrimarySessionToken, uint16 RouterPort = 0);
	// Enqueues a typed router-initialization snapshot from the game thread. Replaces the former
	// Exec_InitRouterSocket text command, which round-tripped the endpoint through a string
	// parsed by an IPv4-only reader (plan section 7).
	void PushInitRouterSocket(const FTsRepEndpointKey& Endpoint, uint16 DSPort,
		UGameNetConnection* PrimaryConnection, uint16 RouterPort = 0);
	// END

	void PushEnableTrigger(ETsRepFunType InType, bool bEnabled = true);

	void RemovePlayerTsRepArchive(const PLAYER_UNIQUE_TYPE InPlayerUniqueId);

	bool StartNetGUIDResendLimitTest(PLAYER_UNIQUE_TYPE InPlayerUniqueId, const FTsRepNetGUIDPairData& InPairData);
	FNetGUIDResendLimitTestStatus GetNetGUIDResendLimitTestStatus(PLAYER_UNIQUE_TYPE InPlayerUniqueId) const;
	void CancelNetGUIDResendLimitTest(PLAYER_UNIQUE_TYPE InPlayerUniqueId);

#if !UE_BUILD_SHIPPING
	// Debug
	int32 ClientSendInvalidMessage(const FString& ErrorMessage) const;
#endif

	// ERepFun_Variable
	TAtomic<uint16> NumClients = 0;
	// 当前活跃对象数量，用于动态调整批量推送阈值
// Current active-object count, used to adjust the batch-send threshold dynamically.
	TAtomic<int32> NumActiveObjs = 0;

	bool IsTriggerEnabled(ETsRepFunType InType) const;

private:

	friend FTsRep;
	friend FTsRepInstance;
	friend FTsRepStatUtils;
	friend FTsRepThreadPair;
#if WITH_DEV_AUTOMATION_TESTS
	friend class FTsRepWireCompat_RouterDispatch_TargetedRPCPreRouteArchiveOwnership;
	friend class FTsRepObjResyncProductionTest;
	TFunction<int32(const FTsRepWriter&)> ObjResyncSendForTests;
	TFunction<void(ETsRepFunType, const FTsRepWriter&)> ObjResyncDispatchForTests;
	TArray<ETsRepFunType> ObjResyncThreadTypesForTests;
	friend class FTsRepClientProductionStartupRollbackTest;
	friend class FTsRepClientPendingReliableRebindTest;
	friend class FTsRepClientReliableRPCStallTest;
	friend class FTsRepClientLostProofProductionRetryTest;
	friend class FTsRepClientIPv6GateStartupTest;
	friend class FTsRepClientDatagramLossRecoveryTest;
	friend class FTsRepPacketCompressionReceiveTest;
	friend class FTsRepClientSocketWaitTest;
	friend class FTsRepClientRPCReceiveDedupTest;
	friend class FTsRepClientBufferedEndpointChallengeTest;
	friend class FTsRepServerReliableRPCWindowTest;
	// Per-runnable close-effect injection. The failure path still retires real socket/handshake
	// state; automation intercepts only scheduling of the exact primary connection close.
	TFunction<void(uint64, const FString&)> ClientStartupFailureCloseForTests;
	// Focused automation replaces only the external socket send effect.
	TFunction<int32(EClientSendMessageType)> ClientControlSendForTests;
	TFunction<int32(const TArray<uint8>&)> ClientReliableResendForTests;
	TFunction<bool()> ClientReliableReceiveBacklogForTests;
	// An empty hook uses the production factory. Tests can fail this one runnable's creation
	// after destination setup, exercising the real startup rollback without a global override.
	TFunction<FSocket*(const FName&, FString&)> ClientSocketFactoryForTests;
	// Exercises the production receive transaction with an isolated packet-ID manager,
	// without starting global worker threads or sending recovery traffic during automation.
	TFunction<void(uint16, uint16, uint16, EServerRawDataType)> ClientPacketCommitForTests;
	TFunction<void(uint16)> ClientDividedAckForTests;
#endif
	// Mutated only during a fully validated receive transaction under the handshake mutex.
	FTsRepReliableRPCReceiveHistory ClientRawRPCReceipts;
	FTsRepReliableRPCReceiveHistory ClientDividedRPCReceipts;

	FThreadSafeBool bRunning;

	TBitArray<> FunTriggers;

	// Helper method for client message sending - returns true if can proceed with sending
	bool CanSendClientMessage(uint64 WireSessionId,
		bool bAllowSessionless = false, bool bAllowStaleReceive = false) const;

	bool IsTriggerInRange(ETsRepFunType InTypeStart, ETsRepFunType InTypeEnd) const;
	void DoEnableTrigger(ETsRepFunType InType, bool bEnabled);

	FEventRef WorkerWake;
	double NextSocketMaintenance = 0;
	TAtomic<bool> bRPCsPublished{false};
	bool HasPendingRPCs() const;
	double CachedLastTickTimeSeconds = 0;
	// Throttle for the [CandidateProfile] summary in ServerTickObjPlayerTsRepArchive
	// (tsrep.ObjPlayerCandidateProfile.*). Per-runnable so each tier thread logs on its own cadence.
	double CachedLastCandidateProfileLogSeconds = 0;

	void DoStop();

	// Server Side
	// Obj Specify, Rely on to UObject.
	bool AddObjSpecifyTsRepArchive(OBJECT_UNIQUE_TYPE InObjUniqueID);
	// Player Specify, Only replicate to Specify Player.
	bool AddPlayerSpecifyTsRepArchive(PLAYER_UNIQUE_TYPE InPlayerUniqueId);
	bool DoRemoveTsRepArchive(PLAYER_UNIQUE_TYPE InPlayerUniqueId,
		uint64 EndpointGeneration, uint64 EndpointPrimarySessionToken,
		uint64 CleanupPrimarySessionToken);
	// A newer primary connection can replace an older one before the old connection's teardown
	// reaches the rep threads. In that case the stale teardown is (correctly) rejected, so the Add
	// command itself must discard state that is scoped to the predecessor session.
	void ResetPlayerSessionStateForReplacement(
		PLAYER_UNIQUE_TYPE InPlayerUniqueId, uint64 InPrimarySessionToken);
	// Every authenticated secondary-endpoint generation is a new wire epoch, even when the primary
	// UNetConnection is unchanged. Clear per-recipient ACK/dedup/relevancy state on each worker so its
	// first writes for the new route are full baselines rather than deltas from the previous epoch.
	void ResetPlayerWireSessionReplicationState(PLAYER_UNIQUE_TYPE InPlayerUniqueId);
	void ClearPlayerRouteBoundRPCArchive(PLAYER_UNIQUE_TYPE InPlayerUniqueId);
	void PreparePlayerRouteBoundRPCState(
		PLAYER_UNIQUE_TYPE InPlayerUniqueId, uint64 InPrimarySessionToken,
		uint64 InEndpointGeneration, bool bAllowPreRoutePromotion);
	// Must run inside a validated player-wide lifecycle cleanup lease. The lease, not a potentially
	// stale worker-local binding tuple, is the authority for retiring the archive.
	void ResetPlayerRouteBoundRPCStateForCleanup(
		PLAYER_UNIQUE_TYPE InPlayerUniqueId, uint64 InEndpointGeneration,
		uint64 InEndpointPrimarySessionToken, uint64 InCleanupPrimarySessionToken);
	void HandleRemoveByPlayerUniqueIdToAll(const PLAYER_UNIQUE_TYPE UniquePlayerId);
	void RemoveObjTsRepArchive(const OBJECT_UNIQUE_TYPE InObjUniqueId);
	FTsRepArchive* GetObjSpecifyTsRepArchive(OBJECT_UNIQUE_TYPE InObjUniqueID);
	FTsRepArchive* GetPlayerSpecifyTsRepArchive(PLAYER_UNIQUE_TYPE InPlayerUniqueId);

	bool CreateClientSocket(const FTsRepEndpointKey& Endpoint, uint64 UniquePlayerId,
		uint64 AdmissionGeneration, uint64 PrimarySessionToken, uint64 WireSessionId,
		uint64 ExpectedPreviousGeneration = 0,
		uint64 ExpectedPreviousPrimarySessionToken = 0,
		uint64 ClientFeatureBits = 0);
	void DrainDeferredEndpointPublications();
	static void ResetPortValidationAdmissionRuntime();
	//void ClearBroadcastClientsObjRelevancy(uint64 InCurrentFrameCounter) const;

	// heartbeat to keep alive.
	void ServerSendHeartBeat(const PLAYER_UNIQUE_TYPE UniquePlayerId);
	double ServerLastSentHeartBeatTime = 0.0f;

	void Exec(EServerExecCmdType Cmd, PLAYER_UNIQUE_TYPE FromPlayerUniqueId, const FString& CmdValue);
	void PrintPropertyByName(const FString& InPropertyName, TArray<uint64>& OutObjNetGUIDValue) const;


	// Thread4
	// Variables
	// Rely on to Specify UObject, also use Relevancy of Unreal Engine Replication System.
	TMap<OBJECT_UNIQUE_TYPE, TSharedPtr<FTsRepArchive>> TsRepArchiveList_ObjSpecify;
	// Reused Archive3 scratch. Pin each archive once per complete player pass, allowing the much
	// larger per-(player, object) candidate array to carry a raw pointer without lifetime risk.
	TArray<TSharedPtr<FTsRepArchive>> ObjPlayerArchiveLifetimePins;
	FTsRepArchive3Shadow ObjPlayerEarlyCullShadow;
	void FetchTsRepArchiveList_ObjSpecify(TMap<OBJECT_UNIQUE_TYPE, TSharedPtr<FTsRepArchive>>& OutList);
	// Reply to Specify Player, use Custom relevancy, the Key is Player's PlayerController's ObjUniqueId.
	TMap<OBJECT_UNIQUE_TYPE, TSharedPtr<FTsRepArchive>> TsRepArchiveList_PlayerSpecify;
	TMap<PLAYER_UNIQUE_TYPE, OBJECT_UNIQUE_TYPE> HashmapPlayerUniqueId2ObjUniqueId;
	// No rely on to UObject.
	// Only available on the Server.
	// FTsRepArchive ObjFreeTsRepArchive;
	// Re-use of Player Specify TsRepArchive.
	// TMap<OBJECT_UNIQUE_TYPE, TSet<PLAYER_UNIQUE_TYPE>> HashmapUniquePlayerId2ObjUniqueId;
	// END

	// Thread2
	// RPC
	FTsRepRPCArchive* GetPlayerSpecifyTsRPCArchive(PLAYER_UNIQUE_TYPE InPlayerUniqueId);
	FTsRepRPCArchive* GetPlayerSpecifyTsRPCArchiveForRoute(
		PLAYER_UNIQUE_TYPE InPlayerUniqueId, uint64 InPrimarySessionToken,
		uint64 InEndpointGeneration, bool bAllowPreRoutePromotion);
	FTsRepRPCArchive* GetObjSpecifyTsRPCArchive(OBJECT_UNIQUE_TYPE InObjUniqueID);
	// Client RPC.
	TMap<PLAYER_UNIQUE_TYPE, TSharedPtr<FTsRepRPCArchive>> TsRPCArchiveList_PlayerSpecify;
	TMap<PLAYER_UNIQUE_TYPE, FTsRPCArchivePrimarySessionBinding>
		TsRPCArchivePrimarySessionBindings;
	// NetMulticast RPC.
	TMap<OBJECT_UNIQUE_TYPE, TSharedPtr<FTsRepRPCArchive>> TsRPCArchiveList_ObjSpecify;
	// Object archives are persistent because PushDataTimeMap carries per-player LOD timestamps.
	// Track only archives whose producer-facing getter has been used since the last successful
	// drain; Archive5 resolves and sorts these IDs by the registry's current sparse-array order.
	TSet<OBJECT_UNIQUE_TYPE> ActiveObjSpecifyRPCArchiveIds;
	// End

	TLockFreePointerListFIFO<FObjNetGUIDPairData, 0> PendingObjNetGUIDPairDataList;

	TLockFreePointerListFIFO<FTriggerEnableData, 0> PendingTriggerEnableDataList;

	// Thread2
	// RPC Data.
	TLockFreePointerListFIFOWithCounter<FTsRPCData, 0> PendingClientRPCDataList;
	TLockFreePointerListFIFOWithCounter<FTsRPCData2, 0> PendingObjClientRPCDataList;
	TLockFreePointerListFIFOWithCounter<FTsRPCData, 0> PendingObjNetMulticastRPCDataList;
	TLockFreePointerListFIFOWithCounter<FTsRPCData, 0> PendingObjSimulatedNetMulticastRPCDataList;
	TLockFreePointerListFIFOWithCounter<FObjNetGUIDBatchPairData, 0> PendingRegisterNetGUIDForObjSpecificRPC;
	TLockFreePointerListFIFOWithCounter<FNetGUIDResendLimitTestRequest, 0> PendingNetGUIDResendLimitTestRequests;
	mutable FCriticalSection NetGUIDResendLimitTestMutex;
	FNetGUIDResendLimitTestStatus NetGUIDResendLimitTestStatus;
	PLAYER_UNIQUE_TYPE NetGUIDResendLimitTestStatusPlayer = 0;
	FTsRepNetGUIDPairData ActiveNetGUIDResendLimitTestPair;
	PLAYER_UNIQUE_TYPE ActiveNetGUIDResendLimitTestPlayer = 0;
	double NetGUIDResendLimitTestSettleDeadline = 0.0;
	bool bNetGUIDResendLimitTestActive = false;
	void ProcessNetGUIDResendLimitTestRequests();
	void TickNetGUIDResendLimitTest();
	void ObserveNetGUIDResendLimitTestSend(PLAYER_UNIQUE_TYPE InPlayerUniqueId, const FTsRepNetGUIDPairData& InPairData, int32 InTryCount, bool bRemovedAtLimit);
	void FinishNetGUIDResendLimitTest(bool bPassed, const FString& InDetail, bool bAckReceived = false);
	void CleanupNetGUIDResendLimitTestState();
	bool IsActiveNetGUIDResendLimitTest(PLAYER_UNIQUE_TYPE InPlayerUniqueId, uint16 InDSPort, FNetworkGUID InNetGUID) const;
	// Thread2 End

	// Thread3
	TLockFreePointerListFIFO<FStatOpData, 0> PendingStatOpDataList;
	// Thread3 End

	// Data that waiting to send
	TsRepClientFlowControl::TBoundedFairQueue<FServerSideData> PendingToSentDataList;
	bool EnqueueClientSend(PLAYER_UNIQUE_TYPE PlayerId, EServerRawDataType RawDataType,
		const void* Data, SIZE_T DataSize, int32 Priority, int32 RetryCount, bool bIsResend,
		uint16 OriginalPacketID, uint64 EndpointGeneration, uint64 PrimarySessionToken,
		TSharedPtr<const FTsRepWireSchemaEpoch, ESPMode::ThreadSafe> WireSchemaEpoch,
		uint32 WireSchemaGeneration);
	void ReportClientSendOverflow(PLAYER_UNIQUE_TYPE PlayerId, uint64 EndpointGeneration, uint64 PrimarySessionToken);
	FCriticalSection ClientSendOverflowMutex;
	// One small notification per active player; never one control task per rejected payload.
	TMap<PLAYER_UNIQUE_TYPE, TPair<uint64, uint64>> ClientSendOverflows;
	// Client Messages.
	TLockFreePointerListFIFOWithCounter<FCommonPendingData, 0> PendingCommonPendingDataList;
	// Connection-lifecycle control commands (Add/Remove/AcceptConnection/UndoHandshake/DisconnectNow/
	// RemoveByPlayerUniqueIdToALL/GameThreadDisconnectClient) routed here at push time and drained
	// FULLY every tick BEFORE PendingCommonPendingDataList. This is the priority lane that guarantees
	// zombie-cleanup ops process within one tick of being pushed, regardless of how badly the data
	// lane is backed up (measured: data lane depthPeak 210k under the type-50 flood stalled control
	// commands up to 112s). Control commands are O(players), so an unbounded full drain costs nothing.
	TLockFreePointerListFIFOWithCounter<FCommonPendingData, 0> PendingControlPendingDataList;
	// Push to A specific Thread and Then router to Others.
	TLockFreePointerListFIFOWithCounter<FCommonPendingData, 0> PendingRouterCommonPendingDataList;
	// Universal Data that waiting to send, contain object NetGUID.
	TLockFreePointerListFIFOWithCounter<FServerSideUniversalData, 0> PendingToSentUniversalDataList;
	// Send after Client finish Handshake
	TMap<PLAYER_UNIQUE_TYPE, TArray<FServerSideData*>> PendingToSendWhenFinishHandshake;
	// Main rep-thread-owned continuations for consumed endpoint proofs. A proof
	// cannot publish over a game-thread RPC that holds a route execution permit.
	// One candidate per player and a hard global cap bound retained state.
	struct FDeferredEndpointPublication
	{
		FTsRepEndpointKey Endpoint;
		PLAYER_UNIQUE_TYPE PlayerId = 0;
		uint64 AdmissionGeneration = 0;
		uint64 PrimarySessionToken = 0;
		uint64 WireSessionId = 0;
		uint64 PreviousGeneration = 0;
		uint64 PreviousPrimarySessionToken = 0;
		uint64 ClientFeatureBits = 0;
	};
	static constexpr int32 MaxDeferredEndpointPublications = 256;
	TMap<PLAYER_UNIQUE_TYPE, FDeferredEndpointPublication> DeferredEndpointPublications;
	// For TsRepArchive Registration.
	TLockFreePointerListFIFOWithCounter<FServerTsRepArchiveInitData, 0> PendingTsRepArchiveList;
	// Un-Registration for Object.
	TLockFreePointerListFIFOWithCounter<FServerRemoveObjRelevancyData, 0> PendingRemovalObjRelevancyList;
	// For DeNetGUID (Destroy Object from Client).
	TLockFreePointerListFIFOWithCounter<FTsRepDeNetGUIDData, 0> PendingClearObjFromClientList;
	// For Object to remove.
	TLockFreePointerListFIFOWithCounter<FServerObjectToRemoveData, 0> PendingRemoveTsRepArchiveList;
	// For Relevancy
	//TLockFreePointerListFIFOWithCounter<FServerRelevancyInitData, 0> PendingRelevancyList;
	// For Connection
	TLockFreePointerListFIFOWithCounter<FServerConnectionOp, 0> PendingConnectionOpList;

	// Thread4
	// For raw data, waiting to Push
	// Raw values arrive in bursts, often many fields from one game tick.
	// Detach a whole FIFO at once. Producers keep writing into the other
	// array while the sole consumer applies the detached records.
	class FRawInbox
	{
		FCriticalSection Guard;
		TArray<TUniquePtr<FServerRawData>> Incoming;
		TArray<TUniquePtr<FServerRawData>> Drain;
		TAtomic<int32> Count{0};
	public:
		void Push(FServerRawData* Record)
		{
			FScopeLock Lock(&Guard);
			Incoming.Emplace(Record);
			Count.Store(Incoming.Num());
		}
		int32 Num() const { return Count.Load(); }
		TArray<TUniquePtr<FServerRawData>>& Detach()
		{
			check(Drain.IsEmpty());
			if (Num())
			{
				FScopeLock Lock(&Guard);
				Swap(Drain, Incoming);
				Count.Store(0);
			}
			return Drain;
		}
	};
	FRawInbox PendingRawDataList;
	TLockFreePointerListFIFOWithCounter<FServerAddNetTypeData, 0> PendingAddNetTypeList;
	TLockFreePointerListFIFOWithCounter<FServerPlayerSpecifyAckedData, 0> PendingPlayerSpecifyAckedDataList;
	TLockFreePointerListFIFOWithCounter<FServerObjectsAllAckedData, 0> PendingObjectsAllAckedDataList;
	// END

	// For GM Command.
	TLockFreePointerListFIFOWithCounter<FServerExecData, 0> PendingExecCommandList;
	// Resume Relevancy for Object, need to Send Properties again.
	TLockFreePointerListFIFOWithCounter<FServerResendObjectPropertiesData, 0> PendingToResendObjectPropertiesList;
	TLockFreePointerListFIFOWithCounter<FServerResendObjectsPropertiesData, 0> PendingToResendObjectsPropertiesList;

	// Flush Net
	TLockFreePointerListFIFOWithCounter<FFlushNetOpData, 0> PendingFlushNetOpDataDataList;
	// Create Router Socket for Client
	TLockFreePointerListFIFOWithCounter<FInitRouterSocketData, 0> PendingInitRouterSocketDataList;
	// Replay Recording.
	TLockFreePointerListFIFOWithCounter<FReplayRecordOpData, 0> PendingReplayRecordOpDataList;

	// Non-lock free.
	TSet<FNetworkGUID> ObjsPendingToDestroyUniversally;

	TArray<uint64> RecentlyDisconnectClientConnections;

	// Per-player last-log wall-clock time for the throttled "Found no Client socket" Error in
	// ServerTickSendingData. Mirrors CachedPlayerWatermarkErrors' throttle pattern. Cleared on
	// disconnect (RemoveClientConnection) so a reconnect with the same id starts clean.
	TMap<uint64, double> CachedPlayerNoSocketErrorLastLog;
	// Per-player last-log wall-clock time for the throttled "PendingToSendWhenFinishHandshake cap hit"
	// Warning in PushDataAfterHandshakeFinish. Without throttling, a player stuck in !IsValid forever
	// would spam the cap-dropped Warning every push. Cleared on disconnect (RemoveClientConnection).
	TMap<uint64, double> CachedPlayerPendingHandshakeCapLastLog;
	// Players for whom Main has already (re)broadcast C_ServerBroadcastClientsRemove to heal a
	// per-thread FServerBroadcastClientsData desync where a tier/obj-player thread still holds the
	// ghost entry and keeps producing data Main has to discard. One-shot per disconnect: cleared on
	// re-add (RecentlyDisconnectClientConnections.Remove sites) and on disconnect cleanup.
	TSet<uint64> NoSocketResyncDispatched;

	// To Receive Handshake respond.
	FSocket* ServerReceivedSocket = nullptr;

	// Client Side
	FSocket* ClientSocket = nullptr;
	// Only the receive worker can hold a pin. The handshake lock protects
	// both pointers, but is never held during an OS readiness wait.
	FSocket* PinnedClientSocket = nullptr;
	FSocket* PinClientSocketForWait();
	void ReleaseClientSocketAfterWait(FSocket* Socket);
	bool WaitForClientRead(uint32 WaitMs);
	bool bClientReadWakePending = false; // receive worker only
	// Whole-message CRC16 circuit breaker. A genuine bit-flip is rare and interspersed with good packets;
	// a SYSTEMIC mismatch (the server binary predates the CRC16 wire field, or its tsrep.PacketCRC is
	// misconfigured) fails ~100% consecutively and would otherwise drop every packet forever — starving
	// NetGUID acks and spamming Msg_NetGUIDNotAck endlessly. After GTsRepPacketCRCBreakerThreshold
	// consecutive mismatches with zero intervening successes, the client concludes its CRC checking is out
	// of sync with this server and FAILS OPEN (stops dropping, logs once). Any later CRC success resets the
	// counter and re-arms enforcement, so real corruption on a healthy connection is still caught. Receive
	// updates and credential/session resets are serialized by ClientEndpointHandshakeMutex.
	uint32 ConsecutiveCRC16MismatchCount = 0;
	bool bCRC16BreakerTripped = false;
	// C2S mirror of the above, driven from the single server rep receive thread in
	// ServerTickReceivedMessage after ExtractData. The slave DS recomputes the CRC16 trailer the
	// client stamped (FinalizeC2SDatagram) and drops on mismatch per GTsRepPacketCRCEnforce; after
	// GTsRepPacketCRCBreakerThreshold consecutive mismatches it fails OPEN so a version-skewed /
	// misconfigured client can't starve the uplink forever. A later CRC success re-arms it. Touched
	// only from the single rep receive thread — no synchronization needed.
	uint32 ConsecutiveC2SCRC16MismatchCount = 0;
	bool bC2SCRC16BreakerTripped = false;
	// Consecutive corrupt-header-marker counter for the kick-to-login watchdog (see
	// GTsRepCorruptMarkerKickThreshold). A server whose wire format the client can't parse (most often an
	// old-version server) produces a corrupt marker on ~every datagram; after the threshold the client
	// returns to login via ClientReturnToMainMenu. Any successfully-parsed packet resets this to 0. Receive
	// updates and credential/session resets are serialized by ClientEndpointHandshakeMutex.
	uint32 ConsecutiveCorruptMarkerCount = 0;
	bool bCorruptMarkerKickSent = false;
	// Protected by ClientEndpointHandshakeMutex. Once a generation-validated game-thread kick commits,
	// credential/proof installation stays blocked until top-level socket teardown starts a new lifecycle.
	bool bIncompatibleKickCommitted = false;
	TSharedPtr<FInternetAddr> RemoteServerAddress;
	TWeakObjectPtr<UGameNetConnection> ClientPrimaryConnection;
	uint64 ClientPrimarySessionToken = 0;
	// 每个主连接单独记录成功的次通道证明，掉线重连不会被当作初次握手失败。
	bool bEverHandshakedThisPrimarySession = false;
	uint16 ClientRouterPort = 0;
	uint64 ClientSocketPrimarySessionToken = 0;
	// The worker owns ServerEndpoint and this captured token; a new primary does not reuse its
	// predecessor's address while its typed initialization item is still waiting in the queue.
	uint64 ServerEndpointPrimarySessionToken = 0;
	uint16 ClientListenPort = 0;
	// Primary credential + exact request/socket-generation state are changed by the primary
	// connection's game-thread receive callback and read by the client rep thread.
	mutable FCriticalSection ClientEndpointHandshakeMutex;
	TsRepClientHandshakePolicy::FEndpointHandshakeState ClientEndpointHandshakeState;
	// Incremented for both a replacement primary and every completed secondary-channel proof.
	// Queued game-thread tasks from an older endpoint generation can then be discarded.
	TAtomic<uint32> ClientSessionGeneration = 0;
	// RequestNonce of the currently proven secondary endpoint. Zero blocks all live gameplay
	// datagrams while a fresh proof is pending; every live packet/fragment must carry an exact match.
	TAtomic<uint64> ActiveWireSessionId = 0;
	// Successful proof reserves an epoch on the rep thread, then publishes ActiveWireSessionId on
	// the game thread. These mutex-protected fields close that short window so another rep tick cannot
	// create a second port request before the first proof's publication task commits or is invalidated.
	uint64 PendingWireSessionActivationId = 0;
	uint64 PendingWireSessionActivationSocketGeneration = 0;
	uint32 PendingWireSessionActivationGeneration = 0;
	// Global and player archives are independent schemas. Count repeated invalid envelopes per scope;
	// atomics let connection teardown reset the streak while a queued game-thread apply is draining.
	TAtomic<uint32> ConsecutiveGlobalSchemaEnvelopeFailureCount = 0;
	TAtomic<uint32> ConsecutivePlayerSchemaEnvelopeFailureCount = 0;
	int32 FailToRequestHandshakeCount = 0;
	bool ReconnectFailedSent = false;
	bool bReconnectWatchdogPausedForMapLoad = false;
	// Protected by ClientEndpointHandshakeMutex. While set, reliable-RPC retries
	// are suspended. Recovery restarts ACK deadlines once, preserving spent retries.
	bool bClientReliableRPCStallPauseActive = false;
	double ClientCreateSocketTime = 0.0f;
	double ClientTryReconnectTime = 0.0f;
	double ClientSentHeartbeatElapsedTime = 0.0f;

	TSet<OBJECT_UNIQUE_TYPE> InvalidArchiveObjs;

	// Handle Server Message.
	TLockFreePointerListFIFO<FClientSideHelloData, 0> PendingServerHelloData;
	// Within GUID, bind to UObject in the Game World.
	TArray<TSharedPtr<FClientSideObjData>> ReceivedObjDataList;

	// Without GUID, global data that do not need UObject.
	TArray<TSharedPtr<FClientSideRawData>> ReceivedRawDataList;
	// Replay
	FClientSideReplayInfo ClientReplayInfo;
	// Must set it false before Clear Replay Data.
	FThreadSafeBool bPlayingReplay;

	TAtomic<uint32> CachedThreadId{0};

#if UE_BUILD_DEVELOPMENT
	// Worker-owned. Only trace the first live, accepted payload on each path.
	enum class EWorkerTracePath : uint8
	{
		PropertyQueued, VariablesQueued, RpcQueued, PropertySent, RpcSent, PropertyReceived, RpcReceived, RpcProfiled, Count
	};
	bool ShouldTraceWorkerPath(EWorkerTracePath Path) const
	{
		return (PendingWorkerTracePaths & (1u << static_cast<uint8>(Path))) != 0;
	}
	void TraceWorkerPath(EWorkerTracePath Path, uint64 PlayerId) const;
	mutable uint8 PendingWorkerTracePaths = 0;
	// Written and reported by the sender worker only, before router admission.
	uint64 LiveFullPacketCount = 0;
	uint64 CompressedFullPacketCount = 0;
	uint64 FullPayloadBytesBefore = 0;
	uint64 FullPayloadBytesAfter = 0;
#endif

	// Client-side packet ID manager for missing packet detection
	FPacketIDManager PacketIDManager;

	// Server-side cache for recent missing divided packet requests (PlayerUniqueId -> (PacketID -> LastRequestTime))
	// Used to prevent frequent resend requests for the same missing packet
	TMap<uint64, TMap<uint16, double>> CachedPlayerMissingDividedPackets;

	// Server-side 延迟重发队列：收到 Msg_DividedPacketIDMissing 后延迟 N 秒再执行重发
	// 延迟期间若收到更新的请求，会合并（取最小 MissingID）
// Server-side delayed resend queue: run Msg_DividedPacketIDMissing resends after N seconds.
// Merge newer requests that arrive during the delay by keeping the smallest MissingID.
	struct FDeferredDividedResend
	{
		uint64 EndpointGeneration;
		uint64 PrimarySessionToken;
		uint16 MissingDividedPacketID; // 待重发的起始 PacketID
		double ExecuteAtTime;          // 到期执行时间
		TsRepClientFlowControl::FRecoveryCursor Cursor;
	};
	TMap<uint64, FDeferredDividedResend> DeferredDividedResendMap; // PlayerUniqueId -> 待执行任务

	// Server-side 延迟重发队列：收到 Msg_RawDataPacketIDMissingCheck 后延迟 N 秒再执行重发
	// 延迟期间若收到更早的 MissingID，合并（取最小值）
// Server-side delayed resend queue: run Msg_RawDataPacketIDMissingCheck resends after N seconds.
// Merge an earlier MissingID that arrives during the delay by keeping the smaller value.
	struct FDeferredRawResend
	{
		uint64 EndpointGeneration;
		uint64 PrimarySessionToken;
		uint16 MissingRawDataPacketID; // 待重发的起始 PacketID
		double ExecuteAtTime;          // 到期执行时间
		TsRepClientFlowControl::FRecoveryCursor Cursor;
	};
	TMap<uint64, FDeferredRawResend> DeferredRawResendMap; // PlayerUniqueId -> 待执行任务

	// Server-side 记录每个玩家最后一次成功发包的时间（用于过滤过早到达的缺包报告）
// Server-side time of the last successful send for each player, used to filter reports that arrive too early.
	TMap<uint64, double> PlayerLastPacketSentTimeMap; // PlayerUniqueId -> 最后发包时间（FPlatformTime::Seconds()）

	// Server-side cache for watermark error throttling (PlayerUniqueId -> LastErrorTime)
	// Used to prevent sending watermark mismatch errors too frequently to the same player
	TMap<uint64, double> CachedPlayerWatermarkErrors;

	// 服务端 per-connection 丢包率统计（PlayerUniqueId -> 统计数据）
	// 仅在 Connection 线程上访问，无需额外同步
// Server per-connection loss statistics (PlayerUniqueId -> stats).
// Accessed only on the Connection thread, so no extra synchronization is needed.
	TMap<uint64, FPlayerMissingPacketStats> PlayerMissingPacketStatsMap;
	using FLargeRawGapObservation = TsRepClientFlowControl::FRawGapObservation;
	TMap<uint64, FLargeRawGapObservation> LargeRawGapObservations;
	TMap<uint64, uint64> LargeRawGapKickPending; // Player -> primary session token.

public:
	// 获取指定玩家的丢包统计（调试/监控用）
// Get loss statistics for a player for debugging and monitoring.
	const FPlayerMissingPacketStats* GetPlayerMissingPacketStats(uint64 InPlayerUniqueId) const
	{
		return PlayerMissingPacketStatsMap.Find(InPlayerUniqueId);
	}

	// 打印所有玩家的丢包率统计到日志
// Log loss statistics for all players.
	void LogAllPlayerMissingPacketStats() const
	{
		for (const auto& Pair : PlayerMissingPacketStatsMap)
		{
			UE_LOG(LogTsRepThread, Log, TEXT("%s"), *Pair.Value.ToString(Pair.Key));
		}
	}

private:

	// Send Message from Client
	friend class UGameNetDriver;
	int32 ClientSendMessage(EClientSendMessageType Type, uint16 InClientConnectionPort,
		int32 Code = -1, FNetworkGUID InObjGUID = FNetworkGUID(),
		const FGuid& HandshakeChallenge = FGuid(),
		uint64 EndpointRequestNonce = 0,
		const FGuid& EndpointBootstrapSecret = FGuid()) const;
	// Same operation for proof/request paths that already own ClientEndpointHandshakeMutex.
	int32 ClientSendMessageLocked(EClientSendMessageType Type, uint16 InClientConnectionPort,
		int32 Code = -1, FNetworkGUID InObjGUID = FNetworkGUID(),
		const FGuid& HandshakeChallenge = FGuid(),
		uint64 EndpointRequestNonce = 0,
		const FGuid& EndpointBootstrapSecret = FGuid()) const;

	// Stamps the C2S CRC16 trailer + sets the RouterMsgType high-bit flag (TSREP_ROUTERMSG_HASCRC_FLAG)
	// when tsrep.PacketCRC.Validate is on. Call AFTER the datagram is fully built and BEFORE SendTo —
	// and, for ClientSendServerRPC, BEFORE the reliable-RPC cache (ReliableRPCs.Track) so the cached
	// resend buffer already contains the trailer and the resend path replays it verbatim without
	// re-stamping. Byte 0 of a C2S datagram is always the RouterMsgType, so setting its high bit is
	// safe regardless of which send function built the buffer. No-op when Validate is off (old wire).
	void FinalizeC2SDatagram(FTsRepWriter& Writer) const;

	// Keep Client alive.
	int32 ClientSendHeartbeat() const;

	// Periodically uplinks the 4 client-side reliability counters (Gap / LargeGap / OutOfOrder / Deadlock)
	// to the server. Sends *deltas vs the last-reported snapshot* so the server can sum across clients
	// without double-counting. Returns bytes sent (0 if nothing to report or transport unavailable).
	//
	// Telemetry only — nothing it feeds affects resend/ack/liveness/kick — so it is compiled out of
	// Shipping clients along with its caller in FTsRepRunnable::Tick. The server-side reader
	// (HandleClientReliabilityReport) is NOT gated: a Shipping DS still aggregates reports from
	// dev/test clients.
#if !UE_BUILD_SHIPPING
	int32 ClientSendReliabilityReport();
#endif

	// Recompute BytesReceivedPerSecond / BytesSentPerSecond on the client main thread from
	// cumulative ClientReceivedBytes / ClientSentBytes deltas over a ~1s sample window.
	// First call baselines the counters; subsequent calls emit a rate once the window elapses.
	void UpdateBandwidthRates(double NowSeconds);

	// Net Profile.
	FTsRepNetProfileInfo NetProfileInfo;

	// [PerConnCostProfile] Running high-water-mark of the highest single-connection replication-block
	// cost (ms) seen across ALL ticks since profiling was enabled. Tracked here (rep thread only) rather
	// than derived on the dashboard because the WS snapshot samples far slower than the tick rate and
	// would miss peak ticks. Reset to 0 whenever tsrep.TimeBudgetProfile.Enable is off, so toggling the
	// CVar off then on restarts the measurement window. Published each tick as PerConnRepCostPeakMs.
	double PerConnRepCostPeakMs = 0.0;

	// [PerConnCostProfile] Running high-water-mark of the TOTAL per-tick cost (sum across all
	// connections in a single tick), not the sum of per-connection peaks. This is what the OVERALL
	// budget must cover: per-connection peaks rarely align in the same tick, so peak*N wildly
	// overestimates aggregate load. Reset with PerConnRepCostPeakMs when profiling is off.
	double PerTickTotalCostPeakMs = 0.0;

	// [PerConnCostProfile] Running high-water-mark of the per-tick AVERAGE per-connection cost. This is
	// the "typical connection" basis for the suggested minimum budget (the min floor guarantees each
	// connection at least this much when the server is crowded), distinct from the single-connection
	// peak used for the per-connection cap. Reset with the peaks when profiling is off.
	double PerConnRepCostAvgPeakMs = 0.0;

	// [PerConnCostProfile] Transient outliers rejected from the cost stats (tsrep.TimeBudgetProfile.OutlierMs):
	// cumulative count and the largest one seen. Surfaced so a stall/join-burst is visible without letting
	// it poison the steady-state peaks/suggestion. Reset with the peaks when profiling is off.
	int64 PerConnRepSpikeCountTotal = 0;
	double PerConnRepSpikePeakMs = 0.0;

	// [PerConnCostProfile] Last time the per-connection cost summary was written to the server log.
	// The rep thread ticks at ~net-tick-rate, so the log summary is throttled to ~1 Hz to avoid flooding.
	double LastPerConnProfileLogSeconds = 0.0;

	// ---- [ReliabilityCostProfile] Reliability-path CPU cost accounting -------------------------------
	// The NAK/resend machinery (missing-report handling, the pre-check fetch loop, and the deferred
	// raw/divided resend drains) all run on the Main rep thread, gated on ERepFun_Connections which is
	// a CHILD of ERepFun_Main in the trigger hierarchy -- so there is no separate reliability thread.
	// Until now that path had ZERO timing instrumentation, so "reliability is heavy" could not be
	// confirmed or sized: the existing PerConnCostProfile only samples ERepFun_Variables / ERepFun_RPCs.
	// These counters close that gap. Gated by tsrep.ReliabilityCostProfile.Enable (independent of the
	// time-budget profiler so it can be enabled on its own in a live test).
	//
	// Accounting model: each site accumulates wall time into a per-tick bucket (*ThisTickMs), which is
	// rolled into a cumulative total + high-water-mark at the end of the tick and then cleared. All of
	// these are touched ONLY on the owning rep thread (Main), so plain doubles are correct -- no atomics
	// needed. Measurement-only: never changes resend decisions, so enabling it cannot alter behavior
	// beyond the cost of the FPlatformTime::Seconds() calls themselves.

	// Per-tick accumulators (reset every tick after being rolled up).
	double RelCostMissingReportThisTickMs = 0.0; // HandleRawDataPacketIDMissingCheck (incl. pre-check loop)
	double RelCostPreCheckThisTickMs      = 0.0; // just the pre-check FetchCachedRawData loop (subset of above)
	double RelCostRawDrainThisTickMs      = 0.0; // deferred raw resend drain in ServerTickSendingData
	double RelCostDividedDrainThisTickMs  = 0.0; // deferred divided resend drain in ServerTickSendingData
	double RelCostDividedMissingThisTickMs = 0.0; // HandleDividedPacketIDMissing
	double RelCostAckThisTickMs           = 0.0; // HandleDividedPacketIDAcked
	double RelCostClientReportThisTickMs  = 0.0; // HandleClientReliabilityReport

	// Per-tick operation counts, so cost can be read as per-operation not just totals.
	int32 RelOpsMissingReportThisTick = 0;
	int32 RelOpsPreCheckFetchThisTick = 0;
	int32 RelOpsRawResendThisTick     = 0;
	int32 RelOpsDividedResendThisTick = 0;

	// Cumulative totals since profiling was enabled (ms), for computing session averages.
	double RelCostTotalMs             = 0.0; // sum of ALL reliability sites
	double RelCostMissingReportTotalMs = 0.0;
	double RelCostPreCheckTotalMs      = 0.0;
	double RelCostRawDrainTotalMs      = 0.0;
	double RelCostDividedDrainTotalMs  = 0.0;
	double RelCostOtherTotalMs         = 0.0; // divided-missing + ack + client-report

	// Cumulative operation counts since profiling was enabled.
	int64 RelOpsMissingReportTotal = 0;
	int64 RelOpsPreCheckFetchTotal = 0;
	int64 RelOpsRawResendTotal     = 0;
	int64 RelOpsDividedResendTotal = 0;

	// High-water-marks: worst single tick's combined reliability cost, and worst single tick per site.
	// The combined peak is the number that matters for "would a dedicated thread help" -- it is the
	// most reliability has ever cost the Main thread in one tick, directly comparable to the tick period.
	double RelCostPerTickPeakMs             = 0.0;
	double RelCostMissingReportPerTickPeakMs = 0.0;
	double RelCostRawDrainPerTickPeakMs      = 0.0;

	// Total Main-thread tick wall time, measured in Tick() itself. Without this the reliability cost has
	// no denominator: 2ms of resend work means something very different in a 3ms tick than a 30ms one.
	// Tracked for every rep thread (not just Main) so all threads become comparable in one place --
	// this is the "extend the cost profiler to Main" piece that PerConnCostProfile never covered.
	double ThreadTickCostThisTickMs = 0.0;
	double ThreadTickCostTotalMs    = 0.0;
	double ThreadTickCostPeakMs     = 0.0;
	int64  ThreadTickCountProfiled  = 0;

	// Throttle for the [ReliabilityCostProfile] summary log (~1 Hz, same cadence as PerConnCostProfile).
	double LastReliabilityCostProfileLogSeconds = 0.0;

	// Rolls the per-tick reliability/tick-cost accumulators into the cumulative totals and peaks, emits
	// the throttled summary log, and clears the per-tick buckets. Called once per tick at the end of
	// Tick(). Safe to call when profiling is disabled (it resets state so re-enabling starts clean).
	void TickReliabilityCostProfile(double InTickCostMs, double InTickPeriodMs);

	// Scoped timer helper: adds its lifetime (in ms) to the supplied accumulator. Used by the
	// reliability sites so the instrumentation is one line and exception/early-return safe (the many
	// `return`s in HandleRawDataPacketIDMissingCheck's guard chain would otherwise each need a manual
	// stop). Only ever constructed on the owning rep thread.
	struct FRelCostScope
	{
		FRelCostScope(double* InAccumulatorMs, bool bInEnabled)
			: AccumulatorMs(bInEnabled ? InAccumulatorMs : nullptr)
			, StartSeconds(bInEnabled ? FPlatformTime::Seconds() : 0.0)
		{
		}
		~FRelCostScope()
		{
			if (AccumulatorMs)
			{
				*AccumulatorMs += (FPlatformTime::Seconds() - StartSeconds) * 1000.0;
			}
		}
		FRelCostScope(const FRelCostScope&) = delete;
		FRelCostScope& operator=(const FRelCostScope&) = delete;
	private:
		double* AccumulatorMs;
		double StartSeconds;
	};

	// Client Profile
	FTsRepClientProfileInfo ClientProfileInfo;
	FCriticalSection ReceivedRecordMutex;
	TMap<FString, uint64> ReceivedRecordCounts;
	bool bReceivedRecordsDirty = false;

	// 上次成功上报到服务端时各计数器的快照。delta = current - snapshot。
	// 仅在 ClientSendReliabilityReport 内读写，不需要同步。
// Counter snapshot from the last successful report to the server. delta = current - snapshot.
// Read and written only inside ClientSendReliabilityReport; no synchronization is needed.
	uint64 LastReportedGapEventCount = 0;
	uint64 LastReportedLargeGapEventCount = 0;
	uint64 LastReportedOutOfOrderResentReceiveCount = 0;
	uint64 LastReportedDeadlockPreventionCount = 0;
	uint64 LastReportedExpectedPacketCount = 0;
	uint64 LastReportedMissingPacketCount = 0;

	// ---- Obj-specific-data retry outcome counters (added 2026-06-25) -----------------------------
	// The obj-data retry success/give-up sites run on the GAME thread, but ClientProfileInfo and the
	// reliability report run on the Main rep thread. These atomics are the cross-thread hand-off:
	// incremented game-thread-side at the retry outcome, drained rep-thread-side in
	// ClientSendReliabilityReport (delta vs the LastReported* snapshots below). Plain relaxed atomics
	// are sufficient - they are monotonic counters and exact ordering across the boundary is irrelevant.
	TAtomic<uint64> ObjDataResolvedAfterWaitCounter{0};
	TAtomic<uint64> ObjDataGaveUpStaleCounter{0};
	TAtomic<uint64> ObjDataGaveUpUnresolvedCounter{0};
	TAtomic<uint64> ObjDataMaxResolveWaitMsAtomic{0}; // monotonic max, updated via CAS-free max-store
	uint64 LastReportedObjDataResolvedAfterWait = 0;
	uint64 LastReportedObjDataGaveUpStale = 0;
	uint64 LastReportedObjDataGaveUpUnresolved = 0;
	uint64 LastReportedObjDataMaxResolveWaitMs = 0;
	// Real-time loss gauge is an absolute value (0..100), not a delta: uplink it whenever it
	// changes so the server's max-aggregate stays current.
	uint8 LastReportedRealTimeLossPercent = 0;

	// True after the first successful Msg_ClientReliabilityReport upload of this session.
	// Used to log a single confirmation line at Log level so ops can grep "Reliability uplink active"
	// and verify the new uplink is alive without enabling Verbose.
	bool bClientReliabilityUplinkLogged = false;

	// Server side: set once HandleClientReliabilityReport sees a report too short to contain the
	// appended field groups (i.e. a client binary older than this DS). One Warning per DS lifetime
	// is enough — with a stale client build connected this would otherwise fire every report
	// interval, per client. Touched only from the single Main rep receive thread.
	bool bLegacyClientReliabilityReportLogged = false;

	// 控制 Msg_ClientReliabilityReport 发送节流：累计经过的 DeltaTimeSeconds，达到阈值后尝试上报。
// Throttle Msg_ClientReliabilityReport: accumulate DeltaTimeSeconds and try to report at the threshold.
	double ClientReliabilityReportElapsedTime = 0.0;

	// Per-second bandwidth rate sampling scratch (client main thread only).
	// Updated by UpdateBandwidthRates; results land in ClientProfileInfo.Bytes*PerSecond.
	uint64 LastBandwidthSampleReceivedBytes = 0;
	uint64 LastBandwidthSampleSentBytes = 0;
	double LastBandwidthSampleTimeSeconds = 0.0;

	// Profile-thread throttle for TickReliabilitySummaryLog. Plain double; only written from the
	// Profile thread, never read elsewhere.
	double LastReliabilitySummaryLogTime = 0.0;

	// Bandwidth Profile
	FBandwidthProfileData BandwidthProfileData;

	// Client-side (receiver) bandwidth profile ring buffer. Captured per consumed item in
	// ClientDispatchReceivedData (obj-specific records on the game thread via the AddDelayTask lambda
	// with the resolved UObject name; Global/PlayerSpecify raw-data records on the rep thread; RPC
	// records on the game thread with the target object GUID from RPC serialization), gated by
	// tsrep.ClientBandwidthProfile.Enable, and drained to FTsRepCache::ClientBandwidthRecords_GameThread
	// in the client tick. Add runs on both the rep thread and the game thread, while Drain runs on the
	// rep thread, so Add/Drain take the struct's mutex.
	FClientBandwidthProfileData ClientBandwidthProfileData;

	// Debug
	FTsRepWriter NetTypeCachedDataWriter;
	TMap<uint32, FTsRepNetGUIDPairData> CachedObjectGUIDLookupMap;
	TMap<EServerExecCmdType, FServerExecCmdData> DebugExecMap;

	// Per-packet deferred send entry for server-side NetLag simulation.
	struct FNetLagDeferredServerEntry
	{
		double ReleaseTime;   // FPlatformTime::Seconds() at which to actually send
		double EnqueueTime;   // FPlatformTime::Seconds() when this entry was created
		uint64 ToPlayerUniqueId;
		uint64 EndpointGeneration;
		uint64 PrimarySessionToken;
		uint8  Priority;
		TArray<uint8> Data;  // fully serialized packet bytes (header + payload)
	};
	TArray<FNetLagDeferredServerEntry> NetLagServerDeferredQueue;
	// EMA of actual per-packet delivery delay (ms) while NetLag is active.
	float NetLagMeasuredAvgDelayMs = 0.0f;
	// EMA of actual server-side drop rate (0–100 %) while NetLoss is active.
	float NetLossMeasuredDropRatePercent = 0.0f;

	// Per-packet deferred receive entry for client-side NetLag simulation.
	TArray<TPair<double, TSharedPtr<FClientSideObjData>>> NetLagClientObjDeferredQueue;
	// Cache object replication payloads to avoid resending identical data
	TMap<PLAYER_UNIQUE_TYPE, TMap<OBJECT_UNIQUE_TYPE, FTsRepWriter>> CachedObjDataWriterMap;
	// Cache global replication payloads per player to avoid resending identical data
	TMap<PLAYER_UNIQUE_TYPE, FTsRepWriter> CachedGlobalDataWriterMap;
	// Cache player-specific replication payloads per player & reliable state
	TMap<PLAYER_UNIQUE_TYPE, FTsRepWriter> CachedPlayerSpecifyDataWriterMap;

	virtual void Stop() override;

	// Helper methods to replace frequently created lambdas for better performance
	bool ApplyLODAndCheckHasChanges(FTsRepArchive* InTsRepArchive, uint64 InPlayerUniqueId);
	bool ClearRPCArchiveAndReturnTrue(FTsRepRPCArchive* InArchive, uint64 InPlayerUniqueId);

	// Helper method to determine if a live packet plus its largest possible header can fit without
	// division. The live header is marker + WireSessionId + optional CRC16. Replay is not sent over
	// the live UDP endpoint and remains unbounded here.
	FORCEINLINE bool IsFullPacket(SIZE_T DataSize, PLAYER_UNIQUE_TYPE PlayerUniqueId) const
	{
		return TsRepSendingDataPolicy::FitsRoutedDatagram(
			DataSize,
			TS_REP_MAX_BUFFER_SIZE,
			PlayerUniqueId == REPLAY_CLIENT_UNIQUE_ID);
	}

	// Process pending add net type data list
	void ProcessPendingAddNetTypeList(FServerAddNetTypeData* PendingData);
};
