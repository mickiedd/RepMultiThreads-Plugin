#include "TsRep.h"
#include "Async/Async.h"
#include "TsRepClientObjectReadiness.h"
#include "Sockets.h"
#include "TsRepProtocal.h"
#include "TsRepWireCompat.h"
#include "Engine/DemoNetDriver.h"
#include <GameNetDriver.h>
#include "GameFramework/PlayerState.h"
#include "GameNetConnection.h"
#include "GameNetDriver.h"
#include <TsPlayerControllerBase.h>
// Engine NetGUID cache internals (FNetGUIDCache / FNetGuidCacheObject) for resolve diagnostics.
#include "Engine/PackageMapClient.h"
// IsLoading() / GetNumAsyncPackages() for the load-aware obj-data retry budget.
#include "UObject/UObjectGlobals.h"
#include "UObject/GCObject.h"
// High resolution time functions
#include "HAL/PlatformTime.h"

// Initialize static task ID counter
std::atomic<uint64> FConditionTask::NextTaskID(1);

// ---------------------------------------------------------------------------
// FConditionTask block pool
//
// FConditionTask is allocated on a hot path (every AddDelayTask + every retry) and is a small,
// fixed-size, non-polymorphic type. Rather than round-trip the global heap on every task, raw
// blocks are recycled through a capped free list. Allocation happens on producer threads (network
// threads) and the game thread; deallocation happens on the game thread. A single critical section
// guards the list - the work under the lock is one pointer push/pop, so contention is negligible.
//
// The cap bounds steady-state memory: once the free list is full, surplus blocks are returned to
// the heap. On shutdown the retained blocks are freed by FConditionTaskBlockPool's destructor.
// ---------------------------------------------------------------------------
namespace
{
	class FConditionTaskBlockPool
	{
	public:
		/** Max retained free blocks. Sized for a generous per-frame task burst; surplus goes back to the heap. */
		static constexpr int32 MaxFreeBlocks = 4096;

		void* Allocate(size_t Size)
		{
			{
				FScopeLock Lock(&PoolCS);
				if (FreeList.Num() > 0)
				{
					return FreeList.Pop(EAllowShrinking::No);
				}
			}
			return FMemory::Malloc(Size);
		}

		void Free(void* Ptr)
		{
			if (!Ptr)
			{
				return;
			}
			{
				FScopeLock Lock(&PoolCS);
				if (FreeList.Num() < MaxFreeBlocks)
				{
					FreeList.Add(Ptr);
					return;
				}
			}
			FMemory::Free(Ptr);
		}

		~FConditionTaskBlockPool()
		{
			for (void* Ptr : FreeList)
			{
				FMemory::Free(Ptr);
			}
			FreeList.Empty();
		}

	private:
		FCriticalSection PoolCS;
		TArray<void*> FreeList;
	};

	// Function-local static: constructed on first use (thread-safe in C++11), avoids any static
	// init-order dependency with the rest of the module.
	FConditionTaskBlockPool& GetConditionTaskPool()
	{
		static FConditionTaskBlockPool Pool;
		return Pool;
	}
}

void* FConditionTask::operator new(size_t Size)
{
	return GetConditionTaskPool().Allocate(Size);
}

void FConditionTask::operator delete(void* Ptr)
{
	GetConditionTaskPool().Free(Ptr);
}

// ---------------------------------------------------------------------------
// ObjSpecificData resolve diagnostics
//
// The ObjSpecificData client retry path waits (via a condition task) for a replicated object to
// become resolvable before applying its payload. When it gives up after GObjSpecificDataMaxRetryFrames
// the original log only said "object never became available" - it could not distinguish:
//   * the object was never imported into the client GuidCache (never spawned / not relevant yet),
//   * the object was imported but is still pending-load or broke while loading,
//   * the object was destroyed / explicitly marked not-acked,
//   * the object resolved but is pending-kill (GC) so ::IsValid() rejects it.
// These helpers classify the live state and dump a full engine-GuidCache snapshot so the failure
// log says exactly which of the above happened for a given NetGUID.
// ---------------------------------------------------------------------------

// Defined further down with the other ObjSpecificData console variables; forward-declared here
// because the diagnostic helpers below sit next to FConditionTask (a hot-path leaf type) but the
// cvars live with their siblings in the cvar block.
extern int32 GObjSpecificDataResolveDiagEnabled;
extern int32 GObjSpecificDataResolveDiagHeartbeatFrames;

namespace TsRepObjResolveDiag
{
	// Mirrors the three abort branches of the ObjSpecificData condition lambda, plus finer-grained
	// sub-states pulled from the engine GuidCache so a stuck resolve is self-explanatory.
	enum class EState : uint8
	{
		NetDriverNull,        // FTsRep::Cache().NetDriver is gone (world teardown / travel)
		NotAcked,             // GUID is not in ClientAckedNetGUIDs (destroyed or never acked)
		NotRegistered,        // Acked, but GuidCache has no entry for this GUID at all
		PendingLoad,          // GuidCache entry exists and is flagged bIsPending (async load in flight)
		Broken,               // GuidCache entry exists and is flagged bIsBroken (load failed)
		WeakPtrStale,         // GuidCache entry exists but its weak Object ptr is null (collected)
		PendingKill,          // GetObject() returned an object, but ::IsValid() rejects it (GC pending)
		ResolvedNotBegunPlay,// Object resolved, but applying properties is not lifecycle-safe yet
		Resolved              // Object is fully resolvable - condition would pass this frame
	};

	const TCHAR* StateToString(EState InState)
	{
		switch (InState)
		{
		case EState::NetDriverNull:  return TEXT("NetDriverNull");
		case EState::NotAcked:       return TEXT("NotAcked(destroyed-or-never-acked)");
		case EState::NotRegistered:  return TEXT("NotRegistered(never-imported-to-GuidCache)");
		case EState::PendingLoad:    return TEXT("PendingLoad(async-load-in-flight)");
		case EState::Broken:         return TEXT("Broken(load-failed)");
		case EState::WeakPtrStale:   return TEXT("WeakPtrStale(object-collected)");
		case EState::PendingKill:    return TEXT("PendingKill(GC-pending)");
		case EState::ResolvedNotBegunPlay: return TEXT("ResolvedNotBegunPlay(waiting-for-BeginPlay)");
		case EState::Resolved:       return TEXT("Resolved");
		default:                     return TEXT("Unknown");
		}
	}

	// Classify the current resolve state of a NetGUID. FromDSPort==0 is the local DS path that uses
	// the engine GuidCache directly; other ports go through the universal NetGUID cache.
	EState ClassifyState(const FNetworkGUID& InNetGUID)
	{
		if (!FTsRep::IsValid() || !FTsRep::Cache().NetDriver)
		{
			return EState::NetDriverNull;
		}
		if (!FTsRep::Cache().IsObjAcked(InNetGUID))
		{
			return EState::NotAcked;
		}

		UNetDriver* NetDriver = Cast<UNetDriver>(FTsRep::Cache().NetDriver);
		if (NetDriver && NetDriver->GuidCache.IsValid())
		{
			const TSharedRef<FNetGUIDCache>& GuidCache = NetDriver->GuidCache.ToSharedRef();
			if (const FNetGuidCacheObject* CacheObj = GuidCache->ObjectLookup.Find(InNetGUID))
			{
				if (CacheObj->bIsBroken)
				{
					return EState::Broken;
				}
				if (CacheObj->bIsPending)
				{
					return EState::PendingLoad;
				}
				if (!CacheObj->Object.IsValid())
				{
					return EState::WeakPtrStale;
				}
			}
			else if (!GuidCache->IsGUIDRegistered(InNetGUID))
			{
				return EState::NotRegistered;
			}
		}

		UObject* Obj = FTsRep::Cache().NetDriver->GetObject(InNetGUID.ObjectId);
		if (!Obj)
		{
			return EState::NotRegistered;
		}
		if (!::IsValid(Obj))
		{
			return EState::PendingKill;
		}
		if (!TsRepClientObjectReadiness::IsReadyForApply(Obj))
		{
			return EState::ResolvedNotBegunPlay;
		}
		return EState::Resolved;
	}

	// Build a verbose one-line snapshot of everything the engine GuidCache knows about this GUID.
	FString BuildSnapshot(const FNetworkGUID& InNetGUID, uint16 InFromDSPort)
	{
		FString Out = FString::Printf(TEXT("NetGUID[%llu] FromDSPort[%d] State[%s]"),
			InNetGUID.ObjectId, InFromDSPort, StateToString(ClassifyState(InNetGUID)));

		Out += FString::Printf(TEXT(" Acked[%s]"),
			(FTsRep::IsValid() && FTsRep::Cache().NetDriver && FTsRep::Cache().IsObjAcked(InNetGUID)) ? TEXT("true") : TEXT("false"));

		UNetDriver* NetDriver = (FTsRep::IsValid() && FTsRep::Cache().NetDriver) ? Cast<UNetDriver>(FTsRep::Cache().NetDriver) : nullptr;
		if (NetDriver && NetDriver->GuidCache.IsValid())
		{
			const TSharedRef<FNetGUIDCache>& GuidCache = NetDriver->GuidCache.ToSharedRef();
			const bool bRegistered = GuidCache->IsGUIDRegistered(InNetGUID);
			const bool bPending = GuidCache->IsGUIDPending(InNetGUID);
			Out += FString::Printf(TEXT(" GuidCache[Registered=%s, Pending=%s"),
				bRegistered ? TEXT("true") : TEXT("false"),
				bPending ? TEXT("true") : TEXT("false"));

			if (const FNetGuidCacheObject* CacheObj = GuidCache->ObjectLookup.Find(InNetGUID))
			{
				UObject* WeakObj = CacheObj->Object.Get();
				Out += FString::Printf(TEXT(", Entry={Path=%s, OuterGUID=%llu, bIsPending=%d, bIsBroken=%d, bNoLoad=%d, WeakObj=%s, WeakObjValid=%s}"),
					*CacheObj->PathName.ToString(),
					CacheObj->OuterGUID.ObjectId,
					(int32)CacheObj->bIsPending,
					(int32)CacheObj->bIsBroken,
					(int32)CacheObj->bNoLoad,
					WeakObj ? *WeakObj->GetName() : TEXT("<null>"),
					(WeakObj && ::IsValid(WeakObj)) ? TEXT("true") : TEXT("false"));
			}
			else
			{
				Out += FString::Printf(TEXT(", Entry=<none> (ImportedNetGuids contains=%s, PendingOuter contains=%s)"),
					GuidCache->ImportedNetGuids.Contains(InNetGUID) ? TEXT("true") : TEXT("false"),
					GuidCache->PendingOuterNetGuids.Contains(InNetGUID) ? TEXT("true") : TEXT("false"));
			}
			Out += TEXT("]");
		}
		else
		{
			Out += TEXT(" GuidCache[<unavailable>]");
		}

		// Whichever path GetObject resolves through (local DS or universal cache).
		UObject* ResolvedObj = (FTsRep::IsValid() && FTsRep::Cache().NetDriver) ? FTsRep::Cache().NetDriver->GetObject(InNetGUID.ObjectId) : nullptr;
		Out += FString::Printf(TEXT(" GetObject[%s, Valid=%s]"),
			ResolvedObj ? *ResolvedObj->GetName() : TEXT("<null>"),
			(ResolvedObj && ::IsValid(ResolvedObj)) ? TEXT("true") : TEXT("false"));

		return Out;
	}

	// Shared per-task timeline state, so the condition lambda (which is re-created every retry frame)
	// can detect transitions and throttle heartbeats across the whole polling window. Game-thread only.
	struct FTimeline
	{
		EState LastState = EState::Resolved;   // forces a transition log on first poll
		int32  FrameCount = 0;
		bool   bInitialized = false;
	};

	// Called once per condition poll. Logs on every state transition and on a throttled heartbeat.
	void TickTimeline(const TSharedPtr<FTimeline>& Timeline, const FNetworkGUID& InNetGUID, uint16 InFromDSPort, uint16 InPacketID)
	{
		if (!GObjSpecificDataResolveDiagEnabled || !Timeline.IsValid())
		{
			return;
		}

		const EState CurrentState = ClassifyState(InNetGUID);
		Timeline->FrameCount++;

		const bool bTransition = !Timeline->bInitialized || CurrentState != Timeline->LastState;
		const int32 Heartbeat = FMath::Max(1, GObjSpecificDataResolveDiagHeartbeatFrames);
		const bool bHeartbeat = (Timeline->FrameCount % Heartbeat) == 0;

		if (bTransition || bHeartbeat)
		{
			UE_LOG(LogTsRepThread, Warning,
				TEXT("[ObjSpecificData][ResolveTimeline] PacketID[%d] Frame[%d] %s%s"),
				InPacketID,
				Timeline->FrameCount,
				bTransition ? TEXT("TRANSITION -> ") : TEXT("heartbeat: "),
				*BuildSnapshot(InNetGUID, InFromDSPort));
		}

		Timeline->bInitialized = true;
		Timeline->LastState = CurrentState;
	}
}


// CPU cycle stats for relevancy operations
DECLARE_CYCLE_STAT(TEXT("TsRep SavePlayerObjRelevancy"), STAT_TsRep_SavePlayerObjRelevancy, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRep RemovePlayerObjRelevancy"), STAT_TsRep_RemovePlayerObjRelevancy, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep Registered Object Index"), STAT_TsRep_RegisteredObjectIndex, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep Component Lookup Requests"), STAT_TsRep_ComponentLookupRequests, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep Component Lookup Items"), STAT_TsRep_ComponentLookupItems, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep Actors Relevancy Saved"), STAT_TsRep_ActorsRelevancySaved, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep Components Relevancy Saved"), STAT_TsRep_ComponentsRelevancySaved, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRep RPC Exec"), STAT_TsRep_RPC_Exec, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRep RPC Serialize"), STAT_TsRep_RPC_Serialize, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRep RPC Push"), STAT_TsRep_RPC_Push, STATGROUP_TsRepThread);
// Sub-stats to break down the "Self" time inside TsRep RPC Exec
DECLARE_CYCLE_STAT(TEXT("TsRep RPC Exec - CheckReady"), STAT_TsRep_RPC_CheckReady, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRep RPC Exec - ScheduleRetry"), STAT_TsRep_RPC_Schedule, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRep RPC Exec - DoExec Call"), STAT_TsRep_RPC_DoExec, STATGROUP_TsRepThread);

// Sub-stats to break down DoTsRepExec internal operations
DECLARE_CYCLE_STAT(TEXT("TsRep RPC DoExec - Validation"), STAT_TsRep_RPC_DoExec_Validation, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRep RPC DoExec - NetMulticast"), STAT_TsRep_RPC_DoExec_NetMulticast, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRep RPC DoExec - NetClient"), STAT_TsRep_RPC_DoExec_NetClient, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRep RPC DoExec - NetServer"), STAT_TsRep_RPC_DoExec_NetServer, STATGROUP_TsRepThread);

// AsyncTaskManager stats
DECLARE_CYCLE_STAT(TEXT("AsyncTaskManager Tick Total"), STAT_AsyncTaskManager_Tick_Total, STATGROUP_Net);
DECLARE_CYCLE_STAT(TEXT("AsyncTaskManager TaskOnGameThread Pop"), STAT_AsyncTaskManager_TaskPop, STATGROUP_Net);
DECLARE_CYCLE_STAT(TEXT("AsyncTaskManager DoTask Execution"), STAT_AsyncTaskManager_DoTask, STATGROUP_Net);
DECLARE_CYCLE_STAT(TEXT("AsyncTaskManager Task Condition Check"), STAT_AsyncTaskManager_TaskCondition, STATGROUP_Net);
DECLARE_CYCLE_STAT(TEXT("AsyncTaskManager Task Execute"), STAT_AsyncTaskManager_TaskExecute, STATGROUP_Net);
DECLARE_CYCLE_STAT(TEXT("AsyncTaskManager Task Cleanup"), STAT_AsyncTaskManager_TaskCleanup, STATGROUP_Net);
DECLARE_CYCLE_STAT(TEXT("AsyncTaskManager PendingTask Pop"), STAT_AsyncTaskManager_PendingPop, STATGROUP_Net);
DECLARE_CYCLE_STAT(TEXT("AsyncTaskManager PendingTask Push"), STAT_AsyncTaskManager_PendingPush, STATGROUP_Net);
DECLARE_DWORD_COUNTER_STAT(TEXT("AsyncTaskManager Active Tasks"), STAT_AsyncTaskManager_ActiveTaskCount, STATGROUP_Net);
DECLARE_DWORD_COUNTER_STAT(TEXT("AsyncTaskManager Tasks Processed"), STAT_AsyncTaskManager_TasksProcessed, STATGROUP_Net);
DECLARE_DWORD_COUNTER_STAT(TEXT("AsyncTaskManager Tasks Retried"), STAT_AsyncTaskManager_TasksRetried, STATGROUP_Net);
DECLARE_DWORD_COUNTER_STAT(TEXT("AsyncTaskManager Incoming Backlog"), STAT_AsyncTaskManager_IncomingBacklog, STATGROUP_Net);
// Optimization-verification stats. Read these to confirm the frame gate and the drain budget are
// actually doing something rather than assuming the change took effect:
//   "Tasks Frame Gated"    > 0  => AddDelayTask's InDelayFrames now really defers (was always 0
//                                 before the fix, because the delay was routed into MaxTryCount).
//   "Tasks Budget Deferred" > 0 => the per-tick time budget clipped this tick's drain; the spike
//                                 was spread across frames instead of paid in one.
//   "Deferred Backlog"          => carry-over depth. Should hover near 0 and must not trend upward;
//                                 a persistent climb means the budget is set below the steady-state
//                                 task load and work is accumulating faster than it drains.
//   "Drain Seconds (us)"        => wall-clock spent draining ready tasks this tick. This is the
//                                 headline number for the 64ms spike in the TickFlush capture.
DECLARE_DWORD_COUNTER_STAT(TEXT("AsyncTaskManager Tasks Frame Gated"), STAT_AsyncTaskManager_TasksFrameGated, STATGROUP_Net);
DECLARE_DWORD_COUNTER_STAT(TEXT("AsyncTaskManager Tasks Budget Deferred"), STAT_AsyncTaskManager_TasksBudgetDeferred, STATGROUP_Net);
DECLARE_DWORD_COUNTER_STAT(TEXT("AsyncTaskManager Deferred Backlog"), STAT_AsyncTaskManager_DeferredBacklog, STATGROUP_Net);
DECLARE_DWORD_COUNTER_STAT(TEXT("AsyncTaskManager Drain Seconds (us)"), STAT_AsyncTaskManager_DrainMicroseconds, STATGROUP_Net);
DECLARE_DWORD_COUNTER_STAT(TEXT("AsyncTaskManager Delay Tasks Scheduled"), STAT_AsyncTaskManager_DelayTasksScheduled, STATGROUP_Net);
DECLARE_DWORD_COUNTER_STAT(TEXT("AsyncTaskManager Delay Tasks Executed"), STAT_AsyncTaskManager_DelayTasksExecuted, STATGROUP_Net);
DECLARE_DWORD_COUNTER_STAT(TEXT("AsyncTaskManager Delay Frames Requested"), STAT_AsyncTaskManager_DelayFramesRequested, STATGROUP_Net);
DECLARE_DWORD_COUNTER_STAT(TEXT("AsyncTaskManager Delay Tasks Late"), STAT_AsyncTaskManager_DelayTasksLate, STATGROUP_Net);
DECLARE_DWORD_COUNTER_STAT(TEXT("AsyncTaskManager Delay Frames Late"), STAT_AsyncTaskManager_DelayFramesLate, STATGROUP_Net);

DECLARE_DWORD_COUNTER_STAT(TEXT("ObjsPendingToRemove Cooldown Filtered"), STAT_ObjsPendingToRemove_CooldownFiltered, STATGROUP_Net);
DECLARE_DWORD_COUNTER_STAT(TEXT("ObjsPendingToRemove Actually Removed"), STAT_ObjsPendingToRemove_ActuallyRemoved, STATGROUP_Net);

bool GKickOutTheClientIfDecodeFailed = false;
FAutoConsoleVariableRef CVarKickOutTheClientIfDecodeFailed(
	TEXT("tsrep.KickOutTheClientIfDecodeFailed"),
	GKickOutTheClientIfDecodeFailed,
	TEXT("")
);

// Per-tick wall-clock budget for draining ready async tasks, in milliseconds. The drain used to run
// the whole ready queue to completion unconditionally, so whatever landed in a frame was paid in that
// frame -- a profile capture showed a single TickFlush paying 64ms for five tasks. Once the budget is
// spent, the remaining tasks carry over to the next tick with FIFO order intact.
//
// A task already in flight is never interrupted: the budget is checked BETWEEN tasks, so one
// pathological task can still overshoot. This bounds queue-depth spikes, not single-task cost.
// 0 or negative disables the budget and restores the old drain-everything behaviour.
float GAsyncTaskDrainBudgetMs = 4.0f;
FAutoConsoleVariableRef CVarAsyncTaskDrainBudgetMs(
	TEXT("tsrep.AsyncTaskDrainBudgetMs"),
	GAsyncTaskDrainBudgetMs,
	TEXT("Per-tick wall-clock budget (ms) for draining TsRep async tasks. Remaining tasks carry over to the next tick, FIFO order preserved. <=0 disables (drain everything, pre-optimization behaviour). Default: 4.0")
);

// Hard ceiling on tasks executed per tick, as a backstop for the case where individual tasks are
// cheap enough that the time budget never trips but the queue is enormous. 0 or negative disables.
int32 GAsyncTaskMaxPerTick = 512;
FAutoConsoleVariableRef CVarAsyncTaskMaxPerTick(
	TEXT("tsrep.AsyncTaskMaxPerTick"),
	GAsyncTaskMaxPerTick,
	TEXT("Maximum TsRep async tasks executed per tick. Remaining tasks carry over, FIFO order preserved. <=0 disables. Default: 512")
);

bool GIsInvalidAddNetTypeOptimizationEnabled = false;
FAutoConsoleVariableRef CVarIsInvalidAddNetTypeOptimizationEnabled(
	TEXT("tsrep.IsInvalidAddNetTypeOptimizationEnabled"),
	GIsInvalidAddNetTypeOptimizationEnabled,
	TEXT("If enabled, will avoid create TsRepArchive that's no use.")
);

// When enabled, the RPC serializer (writer/server side) logs per-property byte accounting:
// property name, type, bytes written, and cumulative buffer position. Pair with the reader-side
// trace (tsrep.RPCDeserializeTraceEnabled) to diff write vs read byte counts and locate the
// exact property where the two streams diverge. Optionally filter to a single function with
// tsrep.RPCTraceFunctionFilter.
int32 GRPCSerializeTraceEnabled = 0;
FAutoConsoleVariableRef CVarRPCSerializeTraceEnabled(
	TEXT("tsrep.RPCSerializeTraceEnabled"),
	GRPCSerializeTraceEnabled,
	TEXT("If non-zero, log per-property byte accounting while SERIALIZING (writing) RPC params. 0=off, 1=on.")
);

// Substring filter shared by both the serialize (writer) and deserialize (reader) RPC traces.
// Empty = trace every RPC function. Set to e.g. "ClientVeryShortAdjustPosition" to isolate one.
FString GRPCTraceFunctionFilter;
FAutoConsoleVariableRef CVarRPCTraceFunctionFilter(
	TEXT("tsrep.RPCTraceFunctionFilter"),
	GRPCTraceFunctionFilter,
	TEXT("Case-insensitive substring; only RPC functions whose name contains it are traced. Empty = all.")
);

// External variable for tracking redundant removal operations
extern bool GTrackRedundantRemovalOps;

bool GIsTsRepThreadMultiThreadsEnabled = true;
FAutoConsoleVariableRef CVarIsTsRepThreadMultiThreadsEnabled(
	TEXT("tsrep.IsTsRepThreadMultiThreadsEnabled"),
	GIsTsRepThreadMultiThreadsEnabled,
	TEXT("Use distinct server replication workers. Set before starting a session.")
	);

int32 GClearCachedCurrentFrames = 75;
FAutoConsoleVariableRef CVarClearCachedCurrentFrames(
	TEXT("tsrep.ClearCachedCurrentFrames"),
	GClearCachedCurrentFrames,
	TEXT("Will clear relevancies of all the Broadcast Clients when frame counter bigger than that value.")
	);

float GReplayMinActiveTimeDelta = 10.0f;
FAutoConsoleVariableRef CVarReplayMinActiveTimeDelta(
	TEXT("tsrep.ReplayMinActiveTimeDelta"),
	GReplayMinActiveTimeDelta,
	TEXT("Will Terminate Replay Client Connection when no Data Saving for this value's seconds.")
	);

int32 GRPCAsyncConditionTaskRetryCount = 100;
FAutoConsoleVariableRef CVarRPCAsyncConditionTaskRetryCount(
	TEXT("Stat.RPCAsyncConditionTaskRetryCount"),
	GRPCAsyncConditionTaskRetryCount,
	TEXT("Controls how many times AsyncConditionTask will retry before giving up.")
);

int32 GObjSpecificDataMaxRetryFrames = 300;
FAutoConsoleVariableRef CVarObjSpecificDataMaxRetryFrames(
	TEXT("tsrep.ObjSpecificDataMaxRetryFrames"),
	GObjSpecificDataMaxRetryFrames,
	TEXT("Maximum number of frames to retry waiting for object to be available before giving up.")
);

int32 GObjSpecificDataMaxRetryCount = 3;
FAutoConsoleVariableRef CVarObjSpecificDataMaxRetryCount(
	TEXT("tsrep.ObjSpecificDataMaxRetryCount"),
	GObjSpecificDataMaxRetryCount,
	TEXT("Maximum number of retry attempts for processing object-specific data before giving up.")
);

// When non-zero, the ObjSpecificData condition task emits a per-NetGUID resolve timeline while it
// polls (which of the three abort reasons it is stuck on, on every transition + periodically), and
// dumps a full engine-GuidCache state snapshot when it finally gives up. Use this to tell apart
// "object was never spawned / never imported" from "object was destroyed/unacked" from
// "object exists but is pending-load/broken". 0=off, 1=on.
int32 GObjSpecificDataResolveDiagEnabled = 1;
FAutoConsoleVariableRef CVarObjSpecificDataResolveDiagEnabled(
	TEXT("tsrep.ObjSpecificDataResolveDiagEnabled"),
	GObjSpecificDataResolveDiagEnabled,
	TEXT("If non-zero, log a detailed resolve timeline + final GuidCache snapshot for stuck ObjSpecificData condition tasks. 0=off, 1=on.")
);

// Throttle for the per-frame resolve timeline: log a periodic heartbeat every N condition-poll
// frames (in addition to logging every state transition). Keeps the timeline informative without
// flooding the log across the full GObjSpecificDataMaxRetryFrames window.
int32 GObjSpecificDataResolveDiagHeartbeatFrames = 60;
FAutoConsoleVariableRef CVarObjSpecificDataResolveDiagHeartbeatFrames(
	TEXT("tsrep.ObjSpecificDataResolveDiagHeartbeatFrames"),
	GObjSpecificDataResolveDiagHeartbeatFrames,
	TEXT("How often (in condition-poll frames) to emit a heartbeat line for a stuck ObjSpecificData resolve. State transitions are always logged.")
);

// Post-seamless-travel grace window (seconds). After the client resets its world (epoch bump), any
// obj-specific packet that cannot resolve (NotAcked / not-imported) within this window is treated as
// an expected pre-travel straggler and given up immediately instead of spinning the full retry
// window. Sized to comfortably cover the reliability-resend tail observed after travel (~a few s).
float GObjSpecificDataClientTravelGraceSeconds = 8.0f;
FAutoConsoleVariableRef CVarObjSpecificDataClientTravelGraceSeconds(
	TEXT("tsrep.ObjSpecificDataClientTravelGraceSeconds"),
	GObjSpecificDataClientTravelGraceSeconds,
	TEXT("Seconds after a client world reset (seamless travel) during which un-resolvable obj-specific packets are dropped immediately as stale-travel stragglers instead of retried. 0 disables the fast-fail.")
);

// Wall-clock budget (seconds) for the obj-specific-data retry. The previous GObjSpecificDataMaxRetryFrames
// budget is frame-based, so during a post-travel async-load spike (long, sparse frames) it burns through
// in real-time LONG before the actor spawn arrives (spawns are gated behind asset streaming, observed
// 30s+ after the property data). This wall-clock budget, combined with the "still async-loading" check
// below, keeps the retry alive across the load window so eventually-spawning objects don't lose their
// property data. The retry only gives up once BOTH this budget has elapsed AND the engine is no longer
// async-loading (see the ShouldAbort predicate at the obj-data retry site).
float GObjSpecificDataRetryBudgetSeconds = 45.0f;
FAutoConsoleVariableRef CVarObjSpecificDataRetryBudgetSeconds(
	TEXT("tsrep.ObjSpecificDataRetryBudgetSeconds"),
	GObjSpecificDataRetryBudgetSeconds,
	TEXT("Wall-clock seconds to keep retrying an obj-specific packet whose object has not spawned yet. The retry only aborts after this budget AND once async loading is idle. Bridges post-travel spawn lag.")
);

// Hard ceiling (seconds) for the obj-specific-data retry, regardless of async-loading state. Backstop so
// a genuinely-never-spawning object cannot retry forever if the engine reports perpetual loading activity.
float GObjSpecificDataRetryHardCeilingSeconds = 120.0f;
FAutoConsoleVariableRef CVarObjSpecificDataRetryHardCeilingSeconds(
	TEXT("tsrep.ObjSpecificDataRetryHardCeilingSeconds"),
	GObjSpecificDataRetryHardCeilingSeconds,
	TEXT("Absolute wall-clock cap for an obj-specific retry; aborts even if async loading is still active. Backstop against never-spawning objects.")
);

float GDefaultVisibleDistance = 100001.0; // 100000 units for default objects
FAutoConsoleVariableRef CVarDefaultVisibleDistance(
	TEXT("tsrep.DefaultVisibleDistance"),
	GDefaultVisibleDistance,
	TEXT("Default visible distance for objects without specific relevancy.")
);

extern float GRelevancyVisibleDistance; // Defined in RepUtils.cpp

int32 GMaxClientObjDataRetryAttempts = 5;
FAutoConsoleVariableRef CVarMaxClientObjDataRetryAttempts(
	TEXT("tsrep.MaxClientObjDataRetryAttempts"),
	GMaxClientObjDataRetryAttempts,
	TEXT("Maximum number of retry attempts for failed client object data before giving up.")
);

float GMaxClientObjDataRetryTimeSeconds = 30.0f;
FAutoConsoleVariableRef CVarMaxClientObjDataRetryTimeSeconds(
	TEXT("tsrep.MaxClientObjDataRetryTimeSeconds"),
	GMaxClientObjDataRetryTimeSeconds,
	TEXT("Maximum time in seconds to retry failed client object data before giving up.")
);

float GPlayerObjRelevancyRemovalCooldownSeconds = 3.0f;
FAutoConsoleVariableRef CVarPlayerObjRelevancyRemovalCooldownSeconds(
	TEXT("tsrep.PlayerObjRelevancyRemovalCooldownSeconds"),
	GPlayerObjRelevancyRemovalCooldownSeconds,
	TEXT("Minimum time in seconds between consecutive RemovePlayerObjRelevancy calls for the same player-object pair to prevent redundant operations.")
);

float GForceRepMovementUpdateIntervalSeconds = 15.0f;
FAutoConsoleVariableRef CVarForceRepMovementUpdateIntervalSeconds(
	TEXT("tsrep.ForceRepMovementUpdateIntervalSeconds"),
	GForceRepMovementUpdateIntervalSeconds,
	TEXT("Time interval in seconds to force SaveRepMovement update even when actor location hasn't changed.")
);

// Console switch to control saving relevancy for owned TsRep components
bool GSaveComponentsRelevancyEnabled = true;
FAutoConsoleVariableRef CVarSaveComponentsRelevancyEnabled(
	TEXT("tsrep.SaveComponentsRelevancyEnabled"),
	GSaveComponentsRelevancyEnabled,
	TEXT("If enabled, when saving actor relevancy (non-individual mode), also save relevancy for TsRep components owned by that actor.")
);

extern bool GIsDebugSpecificObjectNameEnabled;
extern FString GDebugSpecificObjectName;

// Thread stack size for replication worker threads (16 MB)
static constexpr SIZE_T kThreadStackSize = 16 * 1024 * 1024;

TSet<ObjectsIteratorMethodPtr> UTsRepExecObject::ObjectsIteratorMethodPtr;

TMap<ETsRepFunType, FTsRepThreadPair> TsRepThreadList;
int32 FTsRepThread::Num()
{
	return TsRepThreadList.Num();
}

FTsRepRunnable* FTsRepThread::Get(ETsRepFunType InType)
{
	if (!GIsTsRepThreadMultiThreadsEnabled)
	{
		InType = ERepFun_Main;
	}
	// Reads during startup, diagnostics and shutdown must not create a worker.
	// Only the driver (or an explicit test fixture) owns Init and Stop.
	FTsRepThreadPair* Pair = TsRepThreadList.Find(InType);
	return Pair ? Pair->Get() : nullptr;
}

TArray<ETsRepFunType> FTsRepThread::GetActiveThreadTypes()
{
	TArray<ETsRepFunType> RetList;
	TsRepThreadList.GetKeys(RetList);
	return RetList;
}

TArray<ETsRepFunType> FTsRepThread::GetActiveObjPlayerThreadTypes()
{
	if (!GIsTsRepThreadMultiThreadsEnabled && TsRepThreadList.Contains(ERepFun_Main)) return { ERepFun_Main };
	TArray<ETsRepFunType> RetList;
	for (const auto& Itr : TsRepThreadList)
	{
		if (Itr.Key >= ERepFun_ObjPlayer_Tier1 && Itr.Key <= ERepFun_ObjPlayer_TierMax)
		{
			RetList.Add(Itr.Key);
		}
	}
	return RetList;
}

TArray<ETsRepFunType> FTsRepThread::GetActiveObjPlayerRPCThreadTypes()
{
	if (!GIsTsRepThreadMultiThreadsEnabled && TsRepThreadList.Contains(ERepFun_Main)) return { ERepFun_Main };
	TArray<ETsRepFunType> RetList;
	for (const auto& Itr : TsRepThreadList)
	{
		if (Itr.Key >= ERepFun_RPCs && Itr.Key <= ERepFun_ObjPlayer_TierMax)
		{
			RetList.Add(Itr.Key);
		}
	}
	return RetList;
}


TArray<ETsRepFunType> FTsRepThread::GetActiveReplicationVariablesThreadTypes()
{
	if (!GIsTsRepThreadMultiThreadsEnabled && TsRepThreadList.Contains(ERepFun_Main)) return { ERepFun_Main };
	TArray<ETsRepFunType> RetList;
	for (const auto& Itr : TsRepThreadList)
	{
		if (Itr.Key >= ERepFun_Variables && Itr.Key <= ERepFun_ObjPlayer_TierMax)
		{
			RetList.Add(Itr.Key);
		}
	}
	return RetList;
}

void FTsRepThread::Stop()
{
	// Signal every worker before waiting for any one of them. All runnable objects and shared
	// replication state remain alive until every worker has left Run()/DoStop(), so a worker that
	// is unwinding cannot dereference a sibling or global cache already destroyed by this shutdown.
	for (auto& Pair : TsRepThreadList)
	{
		Pair.Value.RequestStop();
	}
	for (auto& Pair : TsRepThreadList)
	{
		Pair.Value.Join();
	}
	TsRepThreadList.Empty();
}

// Global TsRepArchive on The Client.
FTsRepArchive* FTsRepInstance::GlobalRepArchive()
{
	// check(!IsInGameThread() || !IsRunningDedicatedServer());
	// IS_IN_SAME_THREAD();
	return &ObjFreeTsRepArchive;
}
// Private TsRepArchive on The Client (On the Server, is the Player Specify TsRepArchive.)
FTsRepArchive* FTsRepInstance::SharedPrivateRepArchive()
{
	// check(!IsInGameThread() || !IsRunningDedicatedServer());
	// IS_IN_SAME_THREAD();
	return &PrivateTsRepArchive;
}

// NetGUID
FTsRepNetGUID* FTsRepInstance::ClientTsRepNetGUID()
{
	return &TsRepNetGUID;
}

void FTsRep::Stop()
{
	// Workers read Instance/Cache and can call sibling runnables during Run()/DoStop(). They must
	// all be stopped and joined before any shared state is cleared.
	Thread().Stop();

	// Reject any packet-id mirror tasks already queued to the game thread before clearing their
	// route/lifecycle dependencies. A later Start captures the new epoch.
	FTsRepPacketIdMirror::InvalidateEpoch();
	Instance().Clear();
	Cache().ResetConnectionLifecycleState();
	// Reliable RPC IDs belong to the wire session, not the world/object caches.
	// All workers are joined here, so teardown may safely restart that namespace.
	Cache().ReliableRPCs.Reset();
	Cache().Clear();
	Task().Clear();
	FTsRepRunnable::ResetPortValidationAdmissionRuntime();
}

FString FTsRep::ToString()
{
	if (!Thread()[ERepFun_Main]) return TEXT("Replication is stopped");
	FString RetStr;
	if (const auto GameNetDriver = Cast<UNetDriver>(Cache().NetDriver);
		Thread()[ERepFun_Main]->IsValid() && GameNetDriver && GameNetDriver->GetWorld())
	{
		RetStr = FString::Printf(TEXT("[Threads:%d]"), Thread().Num());
	}
	else
	{
		RetStr = TEXT("Threads Invalid");
	}
	if (Thread()[ERepFun_Main]->ServerReceivedSocket)
	{
		RetStr.Append(FString::Printf(TEXT(", ServerReceivedSocket: Port[%d], ServerDSPort: %d"),
			Thread()[ERepFun_Main]->ServerReceivedSocket->GetPortNo(),
			Cache().DSPort));
		RetStr.Append(FString::Printf(TEXT(", NumClients: [%d]"), Cache().NumClientsAccumulated.Load()));
	}
	if (Thread()[ERepFun_Main]->ClientSocket)
	{
		RetStr.Append(FString::Printf(TEXT(", ClientSocket: Port[%d], ServerIP: [%s], ClientServerPort: %d, ServerDSPort: %d"),
			Thread()[ERepFun_Main]->ClientSocket->GetPortNo(),
			*Thread()[ERepFun_Main]->ServerEndpoint.ToString(),
			Thread()[ERepFun_Main]->ServerPort.Load(),
			Cache().DSPort));
	}
	return RetStr;
}

void FTsRepThread::ClientInit(UNetConnection* InConn, const uint16 InSocketPort, const FURL& InCachedURL)
{
	if (FTsRepUtils::IsOtherGameNetConnectionRunning(InConn))
	{
		// If other running, Stop the old one.
		// And then start the new one.
		Get()->ExecCommand(EServerExecCmdType::Exec_DoStop);
	}
	if (!IsRunningDedicatedServer())
	{
		Get()->BeginClientPrimarySession(Cast<UGameNetConnection>(InConn));
		// A new client connection means a new server-side NetGUID space: the DS assigns GUIDs from
		// scratch, so every entry cached from the previous session is now a wrong mapping waiting to
		// be hit. Exec_DoStop only clears the rep-thread queues / PacketIDManager (FTsRepRunnable::Clear);
		// NetGUIDObjLookup is only emptied by FTsRep::Stop, which a reconnect does not go through.
		// Leaving it populated let a fresh session's packet for GUID N resolve to the PREVIOUS session's
		// object and be deserialized with that object's (different) property layout - the change mask is
		// decoded against PropertiesMap.Num(), so a layout mismatch misparses the mask itself and reads
		// garbage sizes. Clear here, on the game thread, before any packet of the new session arrives.
		FTsRep::Instance().ClientTsRepNetGUID()->Clear();
		UE_LOG(LogTsRepThread, Warning,
			TEXT("[NetGUID - Client] Cleared client NetGUID cache on new connection (stale entries from the previous session would resolve to wrong objects)."));

		// Unreal resolves hostnames for the primary connection. Do not resolve them again
		// here (a second DNS result could select another server), and never invent an
		// IPv4-only identity for an IPv6 host. Bootstrap initializes the router from the
		// primary connection's selected numeric endpoint; this early path only covers the
		// case where the URL already carries a literal address.
		// Loopback is permitted for the same reason as in the bootstrap path: this is the
		// client's own destination, not an admitted source endpoint.
		FTsRepEndpointKey RouterEndpoint;
		if (FTsRepEndpointKey::Parse(InCachedURL.Host, InSocketPort, RouterEndpoint, /*bAllowLoopback=*/true))
		{
			Get()->PushInitRouterSocket(RouterEndpoint, InCachedURL.Port, Cast<UGameNetConnection>(InConn));
		}
		else
		{
			UE_LOG(LogTsRepThread, Log,
				TEXT("Router initialization for host [%s] awaits the primary connection's resolved endpoint."),
				*InCachedURL.Host);
		}
	}
}

void FTsRepInstance::PrevAddTsRepObj(UObject* InObj)
{
	check(IsInGameThread());
	IS_IN_SAME_THREAD();
	if (!InObj)
	{
		return;
	}
	const OBJECT_UNIQUE_TYPE ObjUniqueId = FTsRepUtils::GetUniqueID(InObj);
	TsRepObjectLookUpMap.Add(ObjUniqueId, InObj);
	FTsRep::Cache().RegisterObjectLocationLifetime(ObjUniqueId);
	SET_DWORD_STAT(STAT_TsRep_RegisteredObjectIndex, TsRepObjectLookUpMap.Num());
#if UE_EDITOR
	// Check if we should debug this specific object
	if (GIsDebugSpecificObjectNameEnabled && !GDebugSpecificObjectName.IsEmpty() && InObj && InObj->GetName().Contains(GDebugSpecificObjectName))
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("%s Debug: Processing object '%s' that contains debug string '%s'"),
			ANSI_TO_TCHAR(__FUNCTION__),
			*InObj->GetName(), *GDebugSpecificObjectName);
	}
#endif
	if (InObj && !InObj->IsA(AActor::StaticClass()))
	{
		if (AActor* OwnerActor = Cast<AActor>(InObj->GetOuter()))
		{
			const OBJECT_UNIQUE_TYPE OwnerUniqueId = FTsRepUtils::GetUniqueID(OwnerActor);
			bool bAlreadyRegistered = false;
			TsInterfaceLookUpMap.FindOrAdd(OwnerUniqueId).Add(InObj, &bAlreadyRegistered);
			if (!bAlreadyRegistered)
			{
				OwnerComponentRevisions.FindOrAdd(OwnerUniqueId) = ++OwnerComponentRevisionCounter;
			}
		}
	}
	if (IsRunningDedicatedServer())
	{
		// First Time we should force to Update Location, in case that's a stationary Actor.
		AActor* InActor = Cast<AActor>(InObj);
		if (!InActor) InActor = Cast<AActor>(InObj->GetOuter());
		if (InActor)
		{
			TsInterfaceLookUpMap.FindOrAdd(FTsRepUtils::GetUniqueID(InObj));
			auto InPlayerController = Cast<APlayerController>(InObj);
			auto InPlayerState = Cast<APlayerState>(InObj);
			FVector ObjLocation = (InPlayerController && InPlayerController->GetPawn()) ?
				InPlayerController->GetPawn()->GetActorLocation() :
				((InPlayerState && InPlayerState->GetPawn()) ? InPlayerState->GetPawn()->GetActorLocation() :
					InActor->GetActorLocation());
			bool OutNeibourHoodChanged = false;
			FTsRepUtils::SaveObjLocation(InObj, ObjLocation, OutNeibourHoodChanged);
			if (InActor->bAlwaysRelevant)
			{
				FTsRepUtils::SaveAlwaysRelevancy(FTsRepUtils::GetUniqueID(InObj));
			}
		}
		// To all Worker Threads.
		FTsRep::Thread()[ERepFun_Main]->ServerMarkObjBegunPlay(FTsRepUtils::GetUniqueID(InObj));
	}
	else if (auto TsRepArchive = Cast<ITsRepExecObject>(InObj)->GetTsRepArchive())
	{
		// On Client.
		TsRepArchive->MarkBegunPlay();
	}
	FTsRep::Cache().AddCachedClass(InObj->GetClass());
	FTsRep::Cache().ObjIdToClassMap.Add(FTsRepUtils::GetUniqueID(InObj), InObj->GetClass());
	UE_LOG(LogTsRepThread, Log, TEXT("%s Obj[%s, %u] BegunPlay."), ANSI_TO_TCHAR(__FUNCTION__), *InObj->GetName(), FTsRepUtils::GetUniqueID(InObj));
}

void FTsRepInstance::PostRemoveTsRepObj(UObject* InObj)
{
	check(IsInGameThread());
	IS_IN_SAME_THREAD();
	if (!InObj)
	{
		return;
	}
	const OBJECT_UNIQUE_TYPE ObjUniqueId = FTsRepUtils::GetUniqueID(InObj);
	AActor* InActor = Cast<AActor>(InObj);
	// Invalidate queued movement before any asynchronous worker cleanup can run.
	FTsRep::Cache().RetireObjectLocationLifetime(ObjUniqueId);
	TsRepObjectLookUpMap.Remove(ObjUniqueId);
	SET_DWORD_STAT(STAT_TsRep_RegisteredObjectIndex, TsRepObjectLookUpMap.Num());
	// A destroyed UObject's UniqueID can be reused later. Remove it from the game-thread
	// relevancy index now so ensure mode cannot mistake the replacement object for the old one.
	for (auto PlayerIt = ActivePlayerObjRelevancies.CreateIterator(); PlayerIt; ++PlayerIt)
	{
		PlayerIt.Value().Remove(ObjUniqueId);
		if (PlayerIt.Value().IsEmpty())
		{
			PlayerIt.RemoveCurrent();
		}
	}
	// Only actor ids are keys in this cache. Avoid a second all-player scan for every component
	// or actor-owned subobject teardown; their owner revision is invalidated below instead.
	if (InActor)
	{
		for (auto PlayerRevisionIt = PlayerActorComponentRevisions.CreateIterator(); PlayerRevisionIt; ++PlayerRevisionIt)
		{
			PlayerRevisionIt.Value().Remove(ObjUniqueId);
			if (PlayerRevisionIt.Value().IsEmpty())
			{
				PlayerRevisionIt.RemoveCurrent();
			}
		}
	}
	// Mirror PrevAddTsRepObj's ownership rule exactly. TsRep actor-owned entries are not
	// restricted to UActorComponent, so every non-actor with an actor outer must invalidate
	// the owner's component revision when it leaves the lookup set.
	const AActor* OwnerActor = InActor ? nullptr : Cast<AActor>(InObj->GetOuter());
	const bool bLogLifecycle = UE_LOG_ACTIVE(LogTsRepThread, VeryVerbose);
	int32 OwnerSetCountBefore = INDEX_NONE;
	int32 OwnerSetCountAfter = INDEX_NONE;
	int32 OwnerSetRemovedCount = 0;
	if (OwnerActor)
	{
		if (TSet<TWeakObjectPtr<>>* OwnerComponents = TsInterfaceLookUpMap.Find(FTsRepUtils::GetUniqueID(OwnerActor)))
		{
			if (bLogLifecycle)
			{
				OwnerSetCountBefore = OwnerComponents->Num();
			}
			OwnerSetRemovedCount = OwnerComponents->Remove(TWeakObjectPtr<>(InObj));
			if (OwnerSetRemovedCount > 0)
			{
				OwnerComponentRevisions.FindOrAdd(FTsRepUtils::GetUniqueID(OwnerActor)) =
					++OwnerComponentRevisionCounter;
			}
			if (bLogLifecycle)
			{
				OwnerSetCountAfter = OwnerComponents->Num();
			}
		}
	}
	if (bLogLifecycle)
	{
		uint64 CachedNetGUID = 0;
		const bool bHadCachedNetGUID = FTsRep::Cache().ObjNetGUIDList.Find(ObjUniqueId, CachedNetGUID);
		UE_LOG(LogTsRepThread, VeryVerbose,
			TEXT("[TsRepLifecycle][Remove] Object[Ptr=%p Name=%s Class=%s UniqueId=%u CachedNetGUID=%llu HadCachedNetGUID=%s] Owner[Name=%s UniqueId=%u] OwnerSet[Before=%d Removed=%d After=%d] DedicatedServer=%s."),
			InObj, *GetNameSafe(InObj), *GetNameSafe(InObj->GetClass()), ObjUniqueId, CachedNetGUID,
			bHadCachedNetGUID ? TEXT("true") : TEXT("false"), *GetNameSafe(OwnerActor),
			OwnerActor ? FTsRepUtils::GetUniqueID(OwnerActor) : 0,
			OwnerSetCountBefore, OwnerSetRemovedCount, OwnerSetCountAfter,
			IsRunningDedicatedServer() ? TEXT("true") : TEXT("false"));
	}
	if (GIsInvalidAddNetTypeOptimizationEnabled)
	{
		// Remove from AddNetType Caches.
		FTsRep::Cache().ObjsPendingAddNetType.Remove(FTsRepUtils::GetUniqueID(InObj));
		// Also remove it's Components.
		if (InActor)
		{
			for (auto& Comp : FTsRep::Instance().GetTsInterfaceByOwnerActor(InActor))
			{
				if (Comp.IsValid())
				{
					FTsRep::Cache().ObjsPendingAddNetType.Remove(FTsRepUtils::GetUniqueID(Comp.Get()));
				}
			}
		}
	}
	// Remove Space Grid Caches.
	FTsRepUtils::RemoveLocation(FTsRepUtils::GetUniqueID(InObj));
	FTsRep::Cache().ObjIdToClassMap.Remove(FTsRepUtils::GetUniqueID(InObj));
	if (InActor && InActor->bAlwaysRelevant)
	{
		FTsRepUtils::RemoveAlwaysRelevancy(FTsRepUtils::GetUniqueID(InActor));
	}
	if (!IsRunningDedicatedServer())
	{
		ITsRepExecObject* Interface = Cast<ITsRepExecObject>(InObj);
		Interface->GetTsRepArchive()->ClearPropertyMapMemory();
		auto NetGUID = FTsRepUtils::GetNetGUID(InObj);
		auto* NetDriver = Cast<UGameNetDriver>(FTsRep::Cache().NetDriver);
		if (NetDriver)
		{
// Clear abandoned-retry state when the object is removed so a reused GUID is not affected by an old count.
			NetDriver->ClearGaveUpNotAckedGuid(NetGUID);
		}
		if (InActor && NetDriver)
		{
			for (auto& Comp : FTsRep::Instance().GetTsInterfaceByOwnerActor(InActor))
			{
				auto CompNetGUID = FTsRepUtils::GetNetGUID(Comp.Get());
				NetDriver->ClearGaveUpNotAckedGuid(CompNetGUID);
			}
		}
		if (FTsRep::Cache().MarkObjAcked(NetGUID, false))
		{
			UE_LOG(LogTsRepThread, Log, TEXT("%s Obj[%s, NetGUID: %llu] marked as not Acked."), ANSI_TO_TCHAR(__FUNCTION__), *InObj->GetName(), NetGUID.ObjectId);
			if (InActor)
			{
				for (auto& Comp : FTsRep::Instance().GetTsInterfaceByOwnerActor(InActor))
				{
					auto CompNetGUID = FTsRepUtils::GetNetGUID(Comp.Get());
					if (Comp.IsValid() && FTsRep::Cache().MarkObjAcked(CompNetGUID, false))
					{
						UE_LOG(LogTsRepThread, Log, TEXT("%s \t\t - Component[%s, NetGUID: %llu] marked as not Acked."), ANSI_TO_TCHAR(__FUNCTION__), *Comp->GetName(), CompNetGUID.ObjectId);
					}
				}
			}
		}
	}
	// Clear Interface Caches.
	if (TsInterfaceLookUpMap.Remove(ObjUniqueId) > 0)
	{
		// Advance the process-wide generation before dropping the per-owner value. A future actor
		// that reuses this UniqueID receives a later revision on its first component registration.
		++OwnerComponentRevisionCounter;
	}
	OwnerComponentRevisions.Remove(ObjUniqueId);
	// Clear Location Caches.
	FTsRep::Cache().RemoveRetiredObjectLocation(ObjUniqueId);
	// Clear NetGUID Caches.
	FTsRep::Cache().ObjNetGUIDList.Remove(FTsRepUtils::GetUniqueID(InObj));
	// Clear UniqueNumber Caches.
	FTsRepUtils::ClearCachesByObjUniqueId(FTsRepUtils::GetUniqueID(InObj));
	if (InObj->IsA(APlayerController::StaticClass()))
	{
		// Remove from Grids.
		FTsRepUtils::RemoveLocation(FTsRepUtils::GetUniqueNumberFromObj(InObj));
	}
	FTsRep::Instance().ClientTsRepNetGUID()->RemoveByObject(InObj);
}

const TSet<TWeakObjectPtr<>>& FTsRepInstance::GetTsInterfaceByOwnerActor(AActor* InActor) const
{
	check(IsInGameThread());
	IS_IN_SAME_THREAD();
	static const TSet<TWeakObjectPtr<>> EmptySet;
	INC_DWORD_STAT(STAT_TsRep_ComponentLookupRequests);
	if (!InActor)
	{
		return EmptySet;
	}
	const TSet<TWeakObjectPtr<>>* Found = TsInterfaceLookUpMap.Find(FTsRepUtils::GetUniqueID(InActor));
	if (!Found)
	{
		return EmptySet;
	}
	INC_DWORD_STAT_BY(STAT_TsRep_ComponentLookupItems, Found->Num());
	return *Found;
}

TWeakObjectPtr<UObject> FTsRepInstance::GetTsRepObjectByUniqueId(const OBJECT_UNIQUE_TYPE InObjUniqueId) const
{
	check(IsInGameThread());
	IS_IN_SAME_THREAD();
	if (const TWeakObjectPtr<UObject>* Found = TsRepObjectLookUpMap.Find(InObjUniqueId))
	{
		return *Found;
	}
	return nullptr;
}

bool FTsRepInstance::IsTsRepObj(AActor* InActor) const
{
	check(IsInGameThread());
	IS_IN_SAME_THREAD();
	return TsInterfaceLookUpMap.Contains(FTsRepUtils::GetUniqueID(InActor));
}

FTsRepThreadPair::FTsRepThreadPair()
{
	check(Runnable == nullptr && Thread == nullptr)

	Runnable = MakeUnique<FTsRepRunnable>();
}

void FTsRepThreadPair::Init(ETsRepFunType InType)
{
	static int32 WorkerTheadCount = 0;
	Thread.Reset(FRunnableThread::Create(Runnable.Get(),
		*FString::Printf(TEXT("%s [%d]"), *UEnum::GetValueAsString(InType), WorkerTheadCount++), kThreadStackSize));
}

FTsRepRunnable* FTsRepThreadPair::Get() const
{
	return Runnable.Get();
}

void FTsRepThreadPair::Stop()
{
	RequestStop();
	Join();
	Runnable.Reset();
}

void FTsRepThreadPair::RequestStop()
{
	if (Runnable)
	{
		Runnable->Stop();
	}
}

void FTsRepThreadPair::Join()
{
	if (Thread)
	{
		Thread->WaitForCompletion();
		Thread.Reset();
	}
}

bool FTsRepThread::IsValid()
{
	if (TsRepThreadList.IsEmpty())
	{
		return false;
	}
	for (auto& Pair : TsRepThreadList)
	{
		if (!Pair.Value.IsValid())
		{
			return false;
		}
	}
	return true;
}

bool FTsRepThreadPair::IsValid() const
{
	return Runnable.IsValid() && Thread.IsValid();
}

FTsRepDividedPacketDataBuffer::~FTsRepDividedPacketDataBuffer()
{
	if (Data)
	{
		FMemory::Free(Data);
	}
	DataSize = 0;
}

void FTsRepDividedPacketDataBuffer::Init(const void* InData, const SIZE_T InDataSize)
{
	if (Data)
	{
		FMemory::Free(Data);
	}
	DataSize = InDataSize;
	Data = FMemory::Malloc(DataSize);
	FMemory::Memzero(Data, FMemory::GetAllocSize(Data));
	FMemory::Memcpy(Data, InData, InDataSize);
}

bool FTsRepDividedPacketData::Add(
	const uint64 InWireSessionId,
	const bool bInHasWireSession,
	const uint8 InPosition,
	const uint8 InCount,
	const void* InData,
	const SIZE_T InDataSize,
	const uint16 InFullPacketCRC16,
	const bool bInHasCRC)
{
	check(InDataSize <= TS_REP_MAX_BUFFER_SIZE);
	if (!InData || InDataSize == 0 || InCount == 0 || InPosition >= InCount)
	{
		return false;
	}
	if (DividedPacketCount != 0 &&
		(DividedPacketCount != InCount || WireSessionId != InWireSessionId ||
		 bHasWireSession != bInHasWireSession || bHasCRC != bInHasCRC ||
		 (bHasCRC && FullPacketCRC16 != InFullPacketCRC16)))
	{
		return false;
	}
	if (DividedPacketBufferList.Contains(InPosition))
	{
		// Duplicate fragments are harmless only when byte-identical. Reject a conflicting duplicate so
		// it cannot silently replace part of an already-validated reassembly.
		const FTsRepDividedPacketDataBuffer& Existing = DividedPacketBufferList[InPosition];
		return Existing.DataSize == InDataSize &&
			FMemory::Memcmp(Existing.Data, InData, InDataSize) == 0;
	}
	if (Ensure(DividedPacketCount == 0 || DividedPacketCount == InCount))
	{
		DividedPacketCount = InCount;
		WireSessionId = InWireSessionId;
		bHasWireSession = bInHasWireSession;
		// Every fragment carries the same whole-message checksum + presence flag; record once (harmless to
		// overwrite with the identical value on subsequent fragments).
		FullPacketCRC16 = InFullPacketCRC16;
		bHasCRC = bInHasCRC;
		DividedPacketBufferList.FindOrAdd(InPosition).Init(InData, InDataSize);
		return true;
	}
	return false;
}

SIZE_T FTsRepDividedPacketData::GetFullPacketData(FTsRepWriter& OutWriter)
{
	constexpr ETsRepPacketKind FullPacketMarker = ETsRepPacketKind::Full;

    // Pre-calculate total size to avoid reallocations
    SIZE_T TotalSize = 0;
    for (const auto& Pair : DividedPacketBufferList)
    {
        TotalSize += Pair.Value.DataSize;
    }
    OutWriter.Reserve(
        TotalSize + sizeof(FullPacketMarker) +
        (bHasWireSession ? sizeof(WireSessionId) : 0) +
        (bHasCRC ? sizeof(FullPacketCRC16) : 0));

	// 1. Mark as FULL Packet + (if the fragments carried one) stamp the whole-message CRC16. Re-emitting it
	// into a well-formed Full header means the recovered datagram is verified by the SAME Full-path CRC check
	// in ClientReceivePacketData when it is re-parsed: the stored (server) CRC is compared against the CRC
	// recomputed over the reassembled payload, so a corrupt/misordered/truncated reassembly is caught there.
	// If the sender omitted the CRC (bHasCRC=false) the Full header omits it too and leaves the flag bit
	// clear — keeping the wire layout consistent with FTsRepWriter_BunchData::SerializePacketHeader. OutWriter
	// is a base FTsRepWriter (no SerializePacketHeader), so write the flagged marker byte inline here.
	uint8 FullMarker = static_cast<uint8>(FullPacketMarker);
	if (bHasCRC)
	{
		FullMarker |= TSREP_PACKET_HASCRC_FLAG;
	}
	if (bHasWireSession)
	{
		FullMarker |= TSREP_PACKET_HAS_WIRE_SESSION_FLAG;
	}
	OutWriter << FullMarker;
	if (bHasWireSession)
	{
		OutWriter << WireSessionId;
	}
	if (bHasCRC)
	{
		OutWriter << FullPacketCRC16;
	}

    // 2. Copy Data from Divided - Packets to this Buffer in sorted order.
    // Use a fixed-size array for small packet counts to avoid heap allocation
    static constexpr int32 MAX_STACK_KEYS = 32;
    uint8 StackKeys[MAX_STACK_KEYS];
    TArray<uint8> HeapKeys;
    uint8* SortedKeys;
    int32 KeyCount = DividedPacketBufferList.Num();

    if (KeyCount <= MAX_STACK_KEYS)
    {
        SortedKeys = StackKeys;
    }
    else
    {
        HeapKeys.SetNumUninitialized(KeyCount);
        SortedKeys = HeapKeys.GetData();
    }

    // Get keys and check if sorting is needed
    int32 KeyIndex = 0;
    bool bNeedsSorting = false;
    for (const auto& Pair : DividedPacketBufferList)
    {
        SortedKeys[KeyIndex] = Pair.Key;
        if (KeyIndex > 0 && SortedKeys[KeyIndex] < SortedKeys[KeyIndex - 1])
        {
            bNeedsSorting = true;
        }
        ++KeyIndex;
    }

    if (bNeedsSorting)
    {
        if (KeyCount <= MAX_STACK_KEYS)
        {
            // Use insertion sort for small arrays
            for (int32 i = 1; i < KeyCount; ++i)
            {
                uint8 Key = SortedKeys[i];
                int32 j = i - 1;
                while (j >= 0 && SortedKeys[j] > Key)
                {
                    SortedKeys[j + 1] = SortedKeys[j];
                    --j;
                }
                SortedKeys[j + 1] = Key;
            }
        }
        else
        {
            // Use quick sort for larger arrays
            HeapKeys.Sort();
        }
        UE_LOG(LogTsRepThread, Warning, TEXT("%s Packet keys were not in order, sorting required"), ANSI_TO_TCHAR(__FUNCTION__));
    }

    // Copy data in sorted order
    for (int32 i = 0; i < KeyCount; ++i)
    {
        const auto& Item = DividedPacketBufferList[SortedKeys[i]];
        OutWriter.CopyFrom(Item.Data, Item.DataSize);
		if (GIsObjSpecifyBufferDebugEnabled)
		{
			UE_LOG(LogTsRepThread, Warning, TEXT("[Divided-Packet] Copying [%d] Size [%d/%d]."), SortedKeys[i], Item.DataSize, OutWriter.GetDataSize());
		}
    }

    // 3. Clear the buffer list
    DividedPacketBufferList.Empty();

    return OutWriter.GetDataSize();
}

SIZE_T FTsRepDividedPacketManager::GetValidPacket(FTsRepWriter& OutWriter, uint16& OutDividedPacketID)
{
	for (auto& Item : DividedPacketDataList)
	{
		if (Item.Value.IsReadyToExtract())
		{
			OutDividedPacketID = Item.Key;
			// GetFullPacketData re-emits the stored (server) CRC16 into a well-formed Full header. The
			// recovered datagram is fed back through ClientReceivePacketData, whose Full-path CRC check
			// recomputes the checksum over the reassembled payload and compares — so a corrupt/misordered/
			// truncated reassembly is caught there, in the single unified verification point. No separate
			// check here.
			const SIZE_T Ret = Item.Value.GetFullPacketData(OutWriter);
			DividedPacketDataList.Remove(Item.Key);
			return Ret;
		}
	}
	return 0;
}

bool FTsRepDividedPacketManager::Add(
	const uint64 InWireSessionId,
	const bool bInHasWireSession,
	const uint16 InDividedPacketID,
	const uint8 InPosition,
	const uint8 InCount,
	void* InData,
	const SIZE_T InDataSize,
	const uint16 InFullPacketCRC16,
	const bool bInHasCRC)
{
	if (!bInHasWireSession || InWireSessionId == 0 ||
		ActiveWireSessionId == 0 || InWireSessionId != ActiveWireSessionId)
	{
		return false;
	}
	if (!DividedPacketDataList.FindOrAdd(InDividedPacketID).Add(
		InWireSessionId,
		bInHasWireSession,
		InPosition,
		InCount,
		InData,
		InDataSize,
		InFullPacketCRC16,
		bInHasCRC))
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("%s Failed to Add DividedPacketID[%d] Position[%d/%d] Size[%d]"), ANSI_TO_TCHAR(__FUNCTION__), InDividedPacketID, InPosition, InCount, InDataSize);
		return false;
	}
	return true;
}

void FTsRepDividedPacketManager::ResetForSession(const uint64 InWireSessionId)
{
	DividedPacketDataList.Empty();
	ActiveWireSessionId = InWireSessionId;
}

void FTsRepDividedPacketManager::Remove(uint16 InDividedPacketID)
{
	DividedPacketDataList.Remove(InDividedPacketID);
}

void FTsRepDividedPacketManager::Clear()
{
	DividedPacketDataList.Empty();
	ActiveWireSessionId = 0;
}

bool FServerBroadcastClientsData::Contains(const uint64 InUniquePlayerId) const
{
	return ServerBroadcastClients.Contains(InUniquePlayerId);
}
/*
bool FServerBroadcastClientsData::ContainsObj(const uint32 InObjUniqueId) const
{
	for (auto& Item : ServerBroadcastClients)
	{
		if (Item.Value.Get().ContainObj(InObjUniqueId))
		{
			return true;
		}
	}
	return false;
}*/

bool FServerBroadcastClientsData::IsValid(PLAYER_UNIQUE_TYPE InUniquePlayerId) const
{
	return Contains(InUniquePlayerId) && ServerBroadcastClients[InUniquePlayerId].Get().IsValid();
}

bool FServerBroadcastClientsData::IsEndpointOccupied(const FTsRepEndpointKey& InEndpoint) const
{
	for (const auto& Item : ServerBroadcastClients)
	{
		if (Item.Value.Get().OwnsEndpoint(InEndpoint))
		{
			return true;
		}
	}
	return false;
}

bool FServerBroadcastClientsData::OwnsEndpoint(
	const FTsRepEndpointKey& InEndpoint,
	const PLAYER_UNIQUE_TYPE InUniquePlayerId) const
{
	const TSharedRef<FServerSideClientInfo>* ClientInfo = ServerBroadcastClients.Find(InUniquePlayerId);
	return ClientInfo && ClientInfo->Get().OwnsEndpoint(InEndpoint);
}

bool FServerBroadcastClientsData::OwnsPrimarySession(
	const PLAYER_UNIQUE_TYPE InUniquePlayerId,
	const uint64 InPrimarySessionToken) const
{
	const TSharedRef<FServerSideClientInfo>* ClientInfo = ServerBroadcastClients.Find(InUniquePlayerId);
	return ClientInfo && InPrimarySessionToken != 0 &&
		ClientInfo->Get().GetPrimarySessionToken() == InPrimarySessionToken;
}

uint64 FServerBroadcastClientsData::GetEndpointGeneration(
	const PLAYER_UNIQUE_TYPE InUniquePlayerId) const
{
	const TSharedRef<FServerSideClientInfo>* ClientInfo = ServerBroadcastClients.Find(InUniquePlayerId);
	return ClientInfo ? ClientInfo->Get().GetEndpointGeneration() : 0;
}

uint64 FServerBroadcastClientsData::GetPrimarySessionToken(
	const PLAYER_UNIQUE_TYPE InUniquePlayerId) const
{
	const TSharedRef<FServerSideClientInfo>* ClientInfo = ServerBroadcastClients.Find(InUniquePlayerId);
	return ClientInfo ? ClientInfo->Get().GetPrimarySessionToken() : 0;
}

bool FServerBroadcastClientsData::OwnsRoute(
	const PLAYER_UNIQUE_TYPE InUniquePlayerId,
	const uint64 InEndpointGeneration,
	const uint64 InPrimarySessionToken) const
{
	const TSharedRef<FServerSideClientInfo>* ClientInfo = ServerBroadcastClients.Find(InUniquePlayerId);
	return ClientInfo &&
		ClientInfo->Get().GetEndpointGeneration() == InEndpointGeneration &&
		ClientInfo->Get().GetPrimarySessionToken() == InPrimarySessionToken;
}

bool FServerBroadcastClientsData::IsHandshakeAccepted(
	const PLAYER_UNIQUE_TYPE InUniquePlayerId) const
{
	const TSharedRef<FServerSideClientInfo>* ClientInfo = ServerBroadcastClients.Find(InUniquePlayerId);
	return ClientInfo && ClientInfo->Get().IsHandshakeAccepted();
}

FServerBroadcastClientsData::EEndpointOwnership FServerBroadcastClientsData::GetEndpointOwnership(
	const FTsRepEndpointKey& InEndpoint,
	const PLAYER_UNIQUE_TYPE InUniquePlayerId) const
{
	bool bOwnedByClient = false;
	for (const auto& Item : ServerBroadcastClients)
	{
		if (!Item.Value.Get().OwnsEndpoint(InEndpoint))
		{
			continue;
		}
		if (Item.Key != InUniquePlayerId)
		{
			return EEndpointOwnership::OwnedByOtherClient;
		}
		bOwnedByClient = true;
	}
	return bOwnedByClient ? EEndpointOwnership::OwnedByClient : EEndpointOwnership::Available;
}

bool FServerBroadcastClientsData::IsRelevancyFor(const PLAYER_UNIQUE_TYPE InUniquePlayerId, const uint32 InObjUniqueId) const
{
	return ServerBroadcastClients.Contains(InUniquePlayerId) &&
			ServerBroadcastClients[InUniquePlayerId].Get().IsValid();
			//&& ServerBroadcastClients[InUniquePlayerId].Get().IsRelevancyFor(InObjUniqueId);
}

bool FServerBroadcastClientsData::IsOnlyReplayClientLeft() const
{
	bool Ret = false;
	for (auto& Item : ServerBroadcastClients)
	{
		if (Item.Value.Get().IsValid())
		{
			if (Item.Key != REPLAY_CLIENT_UNIQUE_ID)
			{
				return false;
			}
			Ret = true;
		}
	}
	return Ret;
}

bool FServerBroadcastClientsData::IsReplayClientInactive() const
{
	return Contains(REPLAY_CLIENT_UNIQUE_ID) &&
		FPlatformTime::Seconds() - ServerBroadcastClients[REPLAY_CLIENT_UNIQUE_ID].Get().LastActiveTimeSeconds > GReplayMinActiveTimeDelta;
}

/*
void FServerBroadcastClientsData::ClearObj(const uint32 InObjUniqueId)
{
	for (auto& Item : ServerBroadcastClients)
	{
		Item.Value.Get().ClearObj(InObjUniqueId);
	}
}

void FServerBroadcastClientsData::ClearObj(const uint64 InUniquePlayerId, const uint32 InObjUniqueId)
{
	if (Contains(InUniquePlayerId))
	{
		ServerBroadcastClients[InUniquePlayerId].Get().ClearObj(InObjUniqueId);
	}
}*/

void FServerBroadcastClientsData::AddCachedRawData(
	const uint64 InUniquePlayerId,
	const EServerRawDataType InRawDataType,
	const uint16 InRawDataPacketID,
	const void* InData,
	const SIZE_T InDataSize,
	const int32 InPriority,
	int32 InRetryCount,
	TSharedPtr<const FTsRepWireSchemaEpoch, ESPMode::ThreadSafe> InWireSchemaEpoch,
	const uint32 InWireSchemaGeneration)
{
	if (Contains(InUniquePlayerId))
	{
		ServerBroadcastClients[InUniquePlayerId].Get().AddCachedRawData(
			InRawDataType, InRawDataPacketID, InData, InDataSize, InPriority,
			InRetryCount, MoveTemp(InWireSchemaEpoch), InWireSchemaGeneration);
	}
}

void FServerBroadcastClientsData::UpdateCachedRawDataRetryCount(const PLAYER_UNIQUE_TYPE InUniquePlayerId, const uint16 InRawDataPacketID, const int32 InRetryCount)
{
// Update the cache entry's RetryCount so the per-packet retry limit increases after each resend.
	if (Contains(InUniquePlayerId))
	{
		ServerBroadcastClients[InUniquePlayerId].Get().UpdateCachedRawDataRetryCount(InRawDataPacketID, InRetryCount);
	}
}

void FServerBroadcastClientsData::AddCachedDividedPacketData(const uint64 InUniquePlayerId, const uint16 InDividedPacketId,
	const void* InData, const SIZE_T InDataSize, int32 InRetryCount)
{
	if (Contains(InUniquePlayerId))
	{
		ServerBroadcastClients[InUniquePlayerId].Get().AddCachedDividedPacketData(InDividedPacketId, InData, InDataSize, InRetryCount);
	}
}

TArray<uint8> FServerBroadcastClientsData::FetchCachedRawData(
	const PLAYER_UNIQUE_TYPE InUniquePlayerId,
	EServerRawDataType& OutRawDataType,
	const uint16 InMissingRawDataPacketID,
	SIZE_T& OutRawDataSize,
	int32& OutRetryCount,
	TSharedPtr<const FTsRepWireSchemaEpoch, ESPMode::ThreadSafe>* OutWireSchemaEpoch,
	uint32* OutWireSchemaGeneration)
{
	if (Contains(InUniquePlayerId))
	{
		return ServerBroadcastClients[InUniquePlayerId].Get().FetchCachedRawData(
			OutRawDataType, InMissingRawDataPacketID, OutRawDataSize, OutRetryCount,
			OutWireSchemaEpoch, OutWireSchemaGeneration);
	}
	OutRawDataSize = 0;
	OutRetryCount = 0;
	if (OutWireSchemaEpoch)
	{
		OutWireSchemaEpoch->Reset();
	}
	if (OutWireSchemaGeneration)
	{
		*OutWireSchemaGeneration = 0;
	}
	static TArray<uint8> EmptyBufferValue;
	return EmptyBufferValue;
}

void FServerBroadcastClientsData::ClearCachedRawData(PLAYER_UNIQUE_TYPE InUniquePlayerId)
{
	if (Contains(InUniquePlayerId))
	{
		ServerBroadcastClients[InUniquePlayerId].Get().ClearCachedRawData();
	}
}

TArray<uint8> FServerBroadcastClientsData::FetchCachedDividedPacketData(const uint64 InUniquePlayerId, const uint16 InMissingDividedPacketID,
	SIZE_T& OutRawDataSize, int32& OutRetryCount)
{
	if (Contains(InUniquePlayerId))
	{
		return ServerBroadcastClients[InUniquePlayerId].Get().FetchCachedDividedPacketData(InMissingDividedPacketID, OutRawDataSize, OutRetryCount);
	}
	OutRawDataSize = 0;
	static TArray<uint8> EmptyBufferValue;
	return EmptyBufferValue;
}

void FServerBroadcastClientsData::ClearCachedDividedPacketData(PLAYER_UNIQUE_TYPE InUniquePlayerId, uint16 AckedDividedPacketID)
{
	if (Contains(InUniquePlayerId))
	{
		ServerBroadcastClients[InUniquePlayerId].Get().ClearCachedDividedPacketData(InUniquePlayerId, AckedDividedPacketID);
	}
}

void FServerBroadcastClientsData::ClearAllCachedDividedPacketData(PLAYER_UNIQUE_TYPE InUniquePlayerId)
{
	if (Contains(InUniquePlayerId))
	{
		ServerBroadcastClients[InUniquePlayerId].Get().ClearAllCachedDividedPacketData(InUniquePlayerId);
	}
}

int32 FServerBroadcastClientsData::GetCachedRawDataCount() const
{
	int32 RetCount = 0;
	for (auto& Item : ServerBroadcastClients)
	{
		RetCount += Item.Value->GetCachedRawDataCount();
	}
	return RetCount;
}

int32 FServerBroadcastClientsData::GetCachedRawDataCount(PLAYER_UNIQUE_TYPE InUniquePlayerId) const
{
	if (Contains(InUniquePlayerId))
	{
		return ServerBroadcastClients[InUniquePlayerId].Get().GetCachedRawDataCount();
	}
	return 0;
}

int32 FServerBroadcastClientsData::GetCachedDividedPacketDataCount() const
{
	int32 RetCount = 0;
	for (auto& Item : ServerBroadcastClients)
	{
		RetCount += Item.Value->GetCachedDividedPacketDataCount();
	}
	return RetCount;
}

void FServerBroadcastClientsData::UpdateLastActiveTimeSeconds(const uint64 InUniquePlayerId)
{
	if (Contains(InUniquePlayerId))
	{
		ServerBroadcastClients[InUniquePlayerId].Get().LastActiveTimeSeconds = FPlatformTime::Seconds();
	}
}

bool FServerBroadcastClientsData::Destroy(
	const uint64 InUniquePlayerId,
	const uint64 InEndpointGeneration,
	const uint64 InPrimarySessionToken)
{
	if (!OwnsRoute(InUniquePlayerId, InEndpointGeneration, InPrimarySessionToken))
	{
		return false;
	}
	ServerBroadcastClients[InUniquePlayerId].Get().Destroy();
	ServerBroadcastClients.Remove(InUniquePlayerId);
	return true;
}

bool FServerBroadcastClientsData::Add(
	const uint64 InUniquePlayerId,
	const int32 InUniqueId,
	const FString& InIp,
	const uint16 InPort,
	const uint64 InEndpointGeneration,
	const uint64 InPrimarySessionToken)
{
	FTsRepEndpointKey Endpoint;
	if (InUniquePlayerId != REPLAY_CLIENT_UNIQUE_ID &&
		!FTsRepEndpointKey::Parse(InIp, InPort, Endpoint, /*bAllowLoopback=*/true))
	{
		return false;
	}
	return Add(InUniquePlayerId, InUniqueId, Endpoint, InEndpointGeneration, InPrimarySessionToken);
}

bool FServerBroadcastClientsData::Add(
	const uint64 InUniquePlayerId,
	const int32 InUniqueId,
	const FTsRepEndpointKey& InEndpoint,
	const uint64 InEndpointGeneration,
	const uint64 InPrimarySessionToken)
{
	// Validate before changing the registry. A failed worker publication must not leave an
	// empty entry which can subsequently be mistaken for an admitted client.
	if (InUniquePlayerId != REPLAY_CLIENT_UNIQUE_ID &&
		!InEndpoint.IsValid(/*bAllowLoopback=*/true))
	{
		return false;
	}
	if (!Contains(InUniquePlayerId))
	{
		if (InUniquePlayerId == REPLAY_CLIENT_UNIQUE_ID)
		{
			ServerBroadcastClients.Add(InUniquePlayerId, MakeShareable(
				new FServerSideReplayClientInfo { InUniqueId, InUniquePlayerId }));
		}
		else
		{
			ServerBroadcastClients.Add(InUniquePlayerId, MakeShareable(
				new FServerSideClientInfo { InUniqueId, InUniquePlayerId }));
		}
		UE_LOG(LogTsRepThread, Log, TEXT("%s UniqueId[%d] PlayerId[%llu] Endpoint[%s]"),
			ANSI_TO_TCHAR(__FUNCTION__), InUniqueId, InUniquePlayerId, *InEndpoint.ToString());
	}
	return ServerBroadcastClients[InUniquePlayerId].Get().Reset(
		InEndpoint, InEndpointGeneration, InPrimarySessionToken);
}

bool FServerBroadcastClientsData::AcceptConnection(
	const uint64 InUniquePlayerId,
	const uint64 InEndpointGeneration,
	const uint64 InPrimarySessionToken)
{
	if (OwnsRoute(InUniquePlayerId, InEndpointGeneration, InPrimarySessionToken))
	{
		return ServerBroadcastClients[InUniquePlayerId].Get().AcceptConnection(
			InEndpointGeneration);
	}
	return false;
}

bool FServerBroadcastClientsData::UndoHandshake(
	const uint64 InUniquePlayerId,
	const uint64 InEndpointGeneration,
	const uint64 InPrimarySessionToken)
{
	if (OwnsRoute(InUniquePlayerId, InEndpointGeneration, InPrimarySessionToken))
	{
		ServerBroadcastClients[InUniquePlayerId].Get().UndoHandshake();
		return true;
	}
	return false;
}

int32 FServerBroadcastClientsData::SendBuffer(const uint64 InUniquePlayerId, uint8 InPriority, void* InData, const SIZE_T InDataSize)
{
	if (Contains(InUniquePlayerId))
	{
		// Wire trace: this is the single chokepoint for every datagram leaving the server (full packets
		// and divided fragments alike). InData/InDataSize is exactly what the client will receive (the
		// router relays the inner payload verbatim), so the CRC here is the correlation key to match
		// against the client's ClientReceivePacketData log. See FTsRepUtils::DescribeDatagram.
		if (GTsRepWireTraceEnabled)
		{
			UE_LOG(LogTsRepThread, Log, TEXT("[WireTrace][Server][SendBuffer] Player=%llu(%s) Prio=%u %s"),
				InUniquePlayerId,
				*FTsRepUtils::GetIPAndPortFromUniqueNumber(InUniquePlayerId),
				(uint32)InPriority,
				*FTsRepUtils::DescribeDatagram(InData, InDataSize));
		}
		return ServerBroadcastClients[InUniquePlayerId].Get().SendToRouter(InPriority, static_cast<uint8*>(InData), InDataSize);
	}
	EnsureAlwaysMsgf(false, TEXT("%s: UniquePlayerId[%llu(%s)] Not Found!"),
		ANSI_TO_TCHAR(__FUNCTION__), InUniquePlayerId, *FTsRepUtils::GetIPAndPortFromUniqueNumber(InUniquePlayerId));
	return false;
}
/*
bool FServerBroadcastClientsData::AddRelevancyObj(const uint64 InUniquePlayerId, const uint32 InObjUniqueId,
                                                  const uint64 InCurrentFrameCounter)
{
	if (Contains(InUniquePlayerId))
	{
		return ServerBroadcastClients[InUniquePlayerId].Get().AddRelevancyObj(InObjUniqueId, InCurrentFrameCounter);
	}
	return false;
}*/

/*
void FServerBroadcastClientsData::ClearObjRelevancy(const uint64 InCurrentFrameCounter)
{
	for (auto& Item : ServerBroadcastClients)
	{
		Item.Value.Get().ClearObjRelevancy(InCurrentFrameCounter);
	}
}*/

/*
void FServerBroadcastClientsData::UpdatePlayerLocation(const uint64 InUniquePlayerId, const FVector& InLocation)
{
	if (Contains(InUniquePlayerId))
	{
		ServerBroadcastClients[InUniquePlayerId].Get().UpdatePlayerLocation(InLocation);
	}
}
*/

FVector FServerBroadcastClientsData::GetPlayerLocation(const uint64 InUniquePlayerId)
{
	// Zero-initialized for consistency with the rest of these call sites. Safe as written (the value is
	// only read inside the successful-Find branch), but the uninitialized form is the pattern that bit
	// GetDistance and the universal wire, so it should not be left around to be copied.
	FVector_NetQuantize PlayerLocation(FVector::ZeroVector);
	if (Contains(InUniquePlayerId) && FTsRep::Cache().PlayerLocationList.Find(InUniquePlayerId, PlayerLocation))
	{
		return PlayerLocation; //ServerBroadcastClients[InUniquePlayerId].Get().PlayerLocation;
	}
	return FVector::Zero();
}

TArray<uint64> FServerBroadcastClientsData::GetKeys() const
{
	TArray<uint64> OutKeys;
	ServerBroadcastClients.GetKeys(OutKeys);
	return OutKeys;
}

TArray<uint64> FServerBroadcastClientsData::GetValidKeys() const
{
	TArray<uint64> OutKeys;
	for (auto& Item : ServerBroadcastClients)
	{
		if (Item.Value.Get().IsValid())
		{
			OutKeys.Add(Item.Key);
		}
	}
	return OutKeys;
}

TArray<uint64> FServerBroadcastClientsData::GetDeadKeys() const
{
	TArray<uint64> OutKeys;
	for (auto& Item : ServerBroadcastClients)
	{
		if (!Item.Value.Get().IsClientAlive())
		{
			OutKeys.Add(Item.Key);
		}
	}
	return OutKeys;
}

TArray<uint64> FServerBroadcastClientsData::GetOrphanedKeys(const TSet<PLAYER_UNIQUE_TYPE>& InLivePlayerIds, const double InGraceSeconds)
{
	TArray<uint64> OutKeys;
	const double NowSeconds = FPlatformTime::Seconds();
	for (auto& Item : ServerBroadcastClients)
	{
		// The replay pseudo-client has no UNetConnection; never treat it as orphaned.
		if (Item.Key == REPLAY_CLIENT_UNIQUE_ID)
		{
			continue;
		}
		FServerSideClientInfo& Info = Item.Value.Get();
		if (InLivePlayerIds.Contains(Item.Key))
		{
			// Backed by a live connection (fresh handshake or same-id relogin): clear the orphan stamp.
			Info.FirstSeenOrphanTimeSeconds = 0.0;
			continue;
		}
		// No live connection. Stamp the first time we notice, then reap once past the grace window.
		if (Info.FirstSeenOrphanTimeSeconds == 0.0)
		{
			Info.FirstSeenOrphanTimeSeconds = NowSeconds;
		}
		else if (NowSeconds - Info.FirstSeenOrphanTimeSeconds >= InGraceSeconds)
		{
			OutKeys.Add(Item.Key);
		}
	}
	return OutKeys;
}

FString FServerBroadcastClientsData::ToString(const PLAYER_UNIQUE_TYPE InUniquePlayerId)
{
	if (Contains(InUniquePlayerId))
	{
		FString RetStr;
		auto& Item = ServerBroadcastClients[InUniquePlayerId].Get();

		// Header
		RetStr.Append(TEXT("========================================\n"));
		RetStr.Append(FString::Printf(TEXT("Client ID: %llu\n"), InUniquePlayerId));
		RetStr.Append(FString::Printf(TEXT("Endpoint: %s\n"), *Item.GetEndpoint().ToString()));
		RetStr.Append(*Item.ToString());
		RetStr.Append(TEXT("\n"));

		// Location
		// Zero-initialized: Find only writes on a hit and FVector_NetQuantize does not self-initialize,
		// so a player with no cached location used to print stack garbage as its position.
		FVector_NetQuantize PlayerLocation(FVector::ZeroVector);
		FTsRep::Cache().PlayerLocationList.Find(InUniquePlayerId, PlayerLocation);
		RetStr.Append(FString::Printf(TEXT("Location: X=%.2f, Y=%.2f, Z=%.2f (UU)\n"),
			PlayerLocation.X, PlayerLocation.Y, PlayerLocation.Z));

		// Memory Statistics
		const SIZE_T MemoryFootprint = Item.GetMemoryFootprint();
		const int32 CachedRawDataCount = Item.GetCachedRawDataCount();
		const FString CachedRawDataDetails = Item.GetCachedRawDataDetails();
		const int32 CachedDividedPacketDataCount = Item.GetCachedDividedPacketDataCount();
		RetStr.Append(FString::Printf(TEXT("Memory Footprint: %.2f KB (%llu bytes)\n"), MemoryFootprint / 1024.0, MemoryFootprint));
		RetStr.Append(FString::Printf(TEXT("Cached Raw Data: %d packets\n"), CachedRawDataCount));
		if (!CachedRawDataDetails.IsEmpty())
		{
			RetStr.Append(FString::Printf(TEXT("  Packet IDs: %s\n"), *CachedRawDataDetails));
		}
		RetStr.Append(FString::Printf(TEXT("Cached Divided Packet Data: %d packets\n"), CachedDividedPacketDataCount));
		RetStr.Append(FString::Printf(TEXT("Relevancy Visible Distance: %.2f meters\n"), GRelevancyVisibleDistance / 100.0));

		// Relevancy Players
		RetStr.Append(TEXT("\n[Relevancy Players]\n"));
		for (auto& ObjItem : FObjGUIDCacheData::Get().GetRelevancyPlayers_Debug(InUniquePlayerId))
		{
			RetStr.Append(FString::Printf(TEXT("  %s\n"), *ObjItem));
		}

		// Relevancy Objects
		RetStr.Append(TEXT("\n[Relevancy Objects]\n"));
		for (auto& ObjItem : FObjGUIDCacheData::Get().GetRelevancyObjs_Debug(InUniquePlayerId))
		{
			RetStr.Append(FString::Printf(TEXT("  %s\n"), *ObjItem));
		}

		return RetStr;
	}
	return TEXT("");
}

FString FServerBroadcastClientsData::ToString()
{
	FString RetStr;
	SIZE_T TotalMemoryFootprint = 0;
	int32 TotalCachedRawData = 0;
	int32 TotalCachedDividedPacketData = 0;
	for (auto& Item : ServerBroadcastClients)
	{
		RetStr.Append(TEXT("\n"));
		RetStr.Append(ToString(Item.Key));
		TotalMemoryFootprint += Item.Value->GetMemoryFootprint();
		TotalCachedRawData += Item.Value->GetCachedRawDataCount();
		TotalCachedDividedPacketData += Item.Value->GetCachedDividedPacketDataCount();
	}
	RetStr.Append(FString::Printf(TEXT("\n\n=== Total Memory Summary ===\n")));
	RetStr.Append(FString::Printf(TEXT("Total Clients: %d\n"), ServerBroadcastClients.Num()));
	RetStr.Append(FString::Printf(TEXT("Total Memory Footprint: %.2f MB (%.2f KB, %llu bytes)\n"),
		TotalMemoryFootprint / (1024.0 * 1024.0),
		TotalMemoryFootprint / 1024.0,
		TotalMemoryFootprint));
	RetStr.Append(FString::Printf(TEXT("Total Cached Raw Data: %d\n"), TotalCachedRawData));
	RetStr.Append(FString::Printf(TEXT("Total Cached Divided Packet Data: %d\n"), TotalCachedDividedPacketData));
	if (ServerBroadcastClients.Num() > 0)
	{
		RetStr.Append(FString::Printf(TEXT("Average per Client: %.2f KB, %.2f Raw Data, %.2f Divided Packets\n"),
			(TotalMemoryFootprint / ServerBroadcastClients.Num()) / 1024.0,
			TotalCachedRawData / (float)ServerBroadcastClients.Num(),
			TotalCachedDividedPacketData / (float)ServerBroadcastClients.Num()));
	}
	return RetStr;
}

double FServerBroadcastClientsData::GetHandshakeFinishElapsedSeconds(PLAYER_UNIQUE_TYPE InUniquePlayerId) const
{
	if (Contains(InUniquePlayerId))
	{
		return ServerBroadcastClients[InUniquePlayerId].Get().GetHandshakeFinishElaspedTime();
	}
	return 0.0f;
}

bool FServerBroadcastClientsData::TickHandshake(const uint64 InUniquePlayerId)
{
	if (Contains(InUniquePlayerId))
	{
		return ServerBroadcastClients[InUniquePlayerId].Get().TickHandshake();
	}
	return false;
}

int32 FServerBroadcastClientsData::GenerateUniqueId()
{
	// Use a static counter for sequential ID generation (thread-safe since single thread)
	static int32 NextAvailableId = 0;

	// Fast path: try the next sequential ID first
	int32 CandidateId = NextAvailableId;

	// Check if the candidate ID is already in use
	while (IsUniqueIdInUse(CandidateId))
	{
		CandidateId++;

		// Handle overflow case - wrap around to 0
		if (CandidateId >= TNumericLimits<int32>::Max())
		{
			CandidateId = 0;
		}

		// Prevent infinite loop in case all IDs are somehow used
		if (CandidateId == NextAvailableId)
		{
			checkf(0, TEXT("FServerBroadcastClientsData: All unique IDs are exhausted!"));
			return -1; // Error case - no available IDs
		}
	}

	// Update the next available ID for next call
	NextAvailableId = CandidateId + 1;

	return CandidateId;
}

uint16 FServerBroadcastClientsData::GeneratePacketId(const uint64 InPlayerUniqueId)
{
	return ServerBroadcastClients[InPlayerUniqueId].Get().GeneratePacketId();
}

uint16 FServerBroadcastClientsData::GetPacketId(const uint64 InPlayerUniqueId) const
{
	return ServerBroadcastClients[InPlayerUniqueId].Get().CurrentPacketId;
}

void FServerBroadcastClientsData::SetPacketIdInGameThread(const uint64 InPlayerUniqueId, uint16 InPacketId)
{
	check(IsInGameThread());
	ServerBroadcastClients[InPlayerUniqueId].Get().CurrentPacketId = InPacketId;
}

void FServerBroadcastClientsData::ResetPacketId(const uint64 InPlayerUniqueId)
{
	if (ServerBroadcastClients.Contains(InPlayerUniqueId))
	{
		ServerBroadcastClients[InPlayerUniqueId].Get().ResetPacketId();
	}
}

bool FServerBroadcastClientsData::IsUniqueIdInUse(int32 InUniqueId) const
{
	for (const auto& Item : ServerBroadcastClients)
	{
		if (Item.Value->UniqueId == InUniqueId)
		{
			return true;
		}
	}
	return false;
}

FTsRepNetGUIDPairData& FObjGUIDCacheData::operator[](const uint32 InObjUniqueId)
{
	return ObjectGUIDLookupMap[InObjUniqueId];
}

void FObjGUIDCacheData::Set(const uint32 InObjUniqueId, const FTsRepNetGUIDPairData& InTsRepNetGUIDPairData)
{
	// Keep every derived index in lockstep when an existing object is refreshed. The old code only
	// overwrote the forward entry, leaving the previous NetGUID and owner buckets behind.
	if (const FTsRepNetGUIDPairData* ExistingPair = ObjectGUIDLookupMap.Find(InObjUniqueId))
	{
		if (ExistingPair->NetGUID != InTsRepNetGUIDPairData.NetGUID)
		{
			for (auto ReverseIt = ObjectUniqueIdLookupMap.CreateIterator(); ReverseIt; ++ReverseIt)
			{
				if (ReverseIt.Value() == InObjUniqueId)
				{
					ReverseIt.RemoveCurrent();
				}
			}
		}

		if (ExistingPair->OwnerPlayerUniqueId != InTsRepNetGUIDPairData.OwnerPlayerUniqueId)
		{
			if (TSet<OBJECT_UNIQUE_TYPE>* PreviousOwnerObjects =
				PlayerAlwaysRelevancyObjUniqueIdLookupMap.Find(ExistingPair->OwnerPlayerUniqueId))
			{
				PreviousOwnerObjects->Remove(InObjUniqueId);
				if (PreviousOwnerObjects->IsEmpty())
				{
					PlayerAlwaysRelevancyObjUniqueIdLookupMap.Remove(ExistingPair->OwnerPlayerUniqueId);
				}
			}
		}
	}

	// A NetGUID is a unique reverse key. Retire a stale prior owner first so the forward and reverse
	// maps cannot disagree about which object owns it.
	if (const OBJECT_UNIQUE_TYPE* ExistingObjectId = ObjectUniqueIdLookupMap.Find(InTsRepNetGUIDPairData.NetGUID);
		ExistingObjectId && *ExistingObjectId != InObjUniqueId)
	{
		// A stale reverse alias must not retire an unrelated live object with a different GUID.
		const FTsRepNetGUIDPairData* ExistingPair = ObjectGUIDLookupMap.Find(*ExistingObjectId);
		if (ExistingPair && ExistingPair->NetGUID == InTsRepNetGUIDPairData.NetGUID)
		{
			Remove(*ExistingObjectId);
		}
		else
		{
			ObjectUniqueIdLookupMap.Remove(InTsRepNetGUIDPairData.NetGUID);
		}
	}

	ObjectGUIDLookupMap.FindOrAdd(InObjUniqueId) = InTsRepNetGUIDPairData;
	ObjectUniqueIdLookupMap.FindOrAdd(InTsRepNetGUIDPairData.NetGUID) = InObjUniqueId;
	PlayerAlwaysRelevancyObjUniqueIdLookupMap.FindOrAdd(InTsRepNetGUIDPairData.OwnerPlayerUniqueId).Add(InObjUniqueId);
	if (InTsRepNetGUIDPairData.bAlwaysRelevant)
	{
		ObjectUniqueIdAlwaysRelevancyList.Add(InObjUniqueId);
	}
	else
	{
		ObjectUniqueIdAlwaysRelevancyList.Remove(InObjUniqueId);
	}
	if (const TSet<FNetworkGUID>* PendingChildren = PendingChildNetGUIDMap.Find(InTsRepNetGUIDPairData.NetGUID))
	{
		// Copy before AddChild: it can mutate PendingChildNetGUIDMap when input state is inconsistent.
		const TSet<FNetworkGUID> ChildrenToAttach = *PendingChildren;
		for (const FNetworkGUID& ChildNetGUID : ChildrenToAttach)
		{
			AddChild(InTsRepNetGUIDPairData.NetGUID, ChildNetGUID);
		}
		PendingChildNetGUIDMap.Remove(InTsRepNetGUIDPairData.NetGUID);
	}
}

bool FObjGUIDCacheData::Contains(const uint32 InObjUniqueId) const
{
	return ObjectGUIDLookupMap.Contains(InObjUniqueId);
}

void FObjGUIDCacheData::Remove(const uint32 InObjUniqueId)
{
	// Symmetric cleanup: also drop the NetGUID->ObjUniqueId reverse entry so the two maps can't
	// drift. Previously this only cleaned ObjectGUIDLookupMap, leaving ObjectUniqueIdLookupMap
	// pointing at a stale/removed ObjUniqueId — which made NetGUID-keyed lookups (DumpNetGUIDEntry,
	// GetObjUniqueId) fail while the send paths (which gate on the forward map) kept replicating the
	// object. That is the root cause of "client NotAcked for a NetGUID the DS still sends".
	if (const FTsRepNetGUIDPairData* Pair = ObjectGUIDLookupMap.Find(InObjUniqueId))
	{
		for (auto ReverseIt = ObjectUniqueIdLookupMap.CreateIterator(); ReverseIt; ++ReverseIt)
		{
			if (ReverseIt.Value() == InObjUniqueId)
			{
				ReverseIt.RemoveCurrent();
			}
		}

		if (TSet<OBJECT_UNIQUE_TYPE>* OwnerObjects =
			PlayerAlwaysRelevancyObjUniqueIdLookupMap.Find(Pair->OwnerPlayerUniqueId))
		{
			OwnerObjects->Remove(InObjUniqueId);
			if (OwnerObjects->IsEmpty())
			{
				PlayerAlwaysRelevancyObjUniqueIdLookupMap.Remove(Pair->OwnerPlayerUniqueId);
			}
		}
	}
	ObjectGUIDLookupMap.Remove(InObjUniqueId);
	ObjectUniqueIdAlwaysRelevancyList.Remove(InObjUniqueId);
}

uint32& FObjGUIDCacheData::Add(const FNetworkGUID& InNetGUID)
{
	return ObjectUniqueIdLookupMap.Add(InNetGUID);
}

uint32& FObjGUIDCacheData::operator[](const FNetworkGUID& InNetGUID)
{
	return ObjectUniqueIdLookupMap[InNetGUID];
}

bool FObjGUIDCacheData::Contains(const FNetworkGUID& InNetGUID) const
{
	return ObjectUniqueIdLookupMap.Contains(InNetGUID);
}

void FObjGUIDCacheData::AddChild(const FNetworkGUID& InOuterNetGUID, const FNetworkGUID& InChildNetGUID)
{
	if (Contains(InOuterNetGUID) && ObjectUniqueIdLookupMap.Contains(InOuterNetGUID))
	{
		FTsRepNetGUIDPairData& Outer = ObjectGUIDLookupMap[ObjectUniqueIdLookupMap[InOuterNetGUID]];
		Outer.ChildNetGUIDs.Add(InChildNetGUID);
	}
	else
	{
		PendingChildNetGUIDMap.FindOrAdd(InOuterNetGUID).Add(InChildNetGUID);
	}
}

void FObjGUIDCacheData::Remove(const FNetworkGUID& InNetGUID)
{
	// Symmetric cleanup: also drop the forward-map entry (and always-relevancy lists) so the two
	// maps can't drift. Previously this only cleaned ObjectUniqueIdLookupMap, leaving the object in
	// ObjectGUIDLookupMap — so the send paths (which gate on the forward map) kept replicating it
	// while NetGUID-keyed lookups failed. Idempotent with Remove(uint32); the destroy path calls
	// both, which is now safe (removing absent keys is a no-op).
	if (const uint32* ObjUniqueIdPtr = ObjectUniqueIdLookupMap.Find(InNetGUID))
	{
		const uint32 ObjUniqueId = *ObjUniqueIdPtr;
		const FTsRepNetGUIDPairData* Pair = ObjectGUIDLookupMap.Find(ObjUniqueId);
		if (Pair && Pair->NetGUID == InNetGUID)
		{
			Remove(ObjUniqueId);
		}
	}
	ObjectUniqueIdLookupMap.Remove(InNetGUID);
}

FString FObjGUIDCacheData::GetObjName(const uint32 InObjUniqueId)
{
	FString RetStr;
	if (ObjectGUIDLookupMap.Contains(InObjUniqueId))
	{
		auto& PairData = ObjectGUIDLookupMap[InObjUniqueId];
		if (PairData.DebugStr.IsEmpty())
		{
			return FString::Printf(TEXT("%s"), *PairData.ObjName);
		}
		return FString::Printf(TEXT("%s(%s)"), *PairData.DebugStr, *PairData.ObjName);
	}
	return RetStr;
}

FString FObjGUIDCacheData::GetObjName(const FNetworkGUID& InNetGUID)
{
	if (ObjectUniqueIdLookupMap.Contains(InNetGUID))
	{
		return GetObjName(ObjectUniqueIdLookupMap[InNetGUID]);
	}
	return TEXT("");
}

OBJECT_UNIQUE_TYPE FObjGUIDCacheData::GetObjUniqueId(const FNetworkGUID& InNetGUID) const
{
	if (ObjectUniqueIdLookupMap.Contains(InNetGUID))
	{
		return ObjectUniqueIdLookupMap[InNetGUID];
	}
	return 0;
}

OBJECT_UNIQUE_TYPE FObjGUIDCacheData::ResolveObjUniqueIdForResend(const FNetworkGUID& InNetGUID, bool& bOutRepaired)
{
	bOutRepaired = false;
	if (!InNetGUID.IsValid())
	{
		return 0;
	}
	if (const OBJECT_UNIQUE_TYPE* ObjectId = ObjectUniqueIdLookupMap.Find(InNetGUID))
	{
		if (const FTsRepNetGUIDPairData* Pair = ObjectGUIDLookupMap.Find(*ObjectId);
			Pair && Pair->NetGUID == InNetGUID)
		{
			return *ObjectId;
		}
	}
	// Only an inconsistent recovery lookup pays for a scan; normal destruction and registration
	// stay O(1). An ambiguous match is not safe to send and is reported by the caller.
	OBJECT_UNIQUE_TYPE FoundObjectId = 0;
	for (const auto& Entry : ObjectGUIDLookupMap)
	{
		if (Entry.Key != 0 && Entry.Value.NetGUID == InNetGUID)
		{
			if (FoundObjectId != 0)
			{
				return 0;
			}
			FoundObjectId = Entry.Key;
		}
	}
	if (FoundObjectId != 0)
	{
		ObjectUniqueIdLookupMap.Add(InNetGUID, FoundObjectId);
		bOutRepaired = true;
	}
	else
	{
		ObjectUniqueIdLookupMap.Remove(InNetGUID);
	}
	return FoundObjectId;
}

double FObjGUIDCacheData::GetDistance(OBJECT_UNIQUE_TYPE InObjUniqueId, PLAYER_UNIQUE_TYPE InPlayerUniqueId)
{
	// Zero-initialized: FVector_NetQuantize's default ctor leaves components UNINITIALIZED and
	// TThreadSafeMapRW::Find only writes OutValue on a hit, so an object with no cached location
	// previously fed indeterminate stack memory into the Dist() below -- yielding a garbage distance
	// (and, through CalculateReplicationLODFactor, a garbage LOD tier) instead of the intended 0.
	FVector_NetQuantize OutObjLocation(FVector::ZeroVector);
	FVector_NetQuantize OutPlayerLocation(FVector::ZeroVector);
	if (!FTsRep::Cache().ObjLocationList.Find(InObjUniqueId, OutObjLocation))
	{
		if (auto ParentObjUniqueId = FObjGUIDCacheData::Get().GetParentObjUniqueId(InObjUniqueId))
		{
			FTsRep::Cache().ObjLocationList.Find(ParentObjUniqueId, OutObjLocation);
		}
	}
	if (FTsRep::Cache().PlayerLocationList.Find(InPlayerUniqueId, OutPlayerLocation))
	{
		return FVector::Dist(OutObjLocation, OutPlayerLocation);
	}

	return 0.f;
}

bool FObjGUIDCacheData::SaveRelevancy(PLAYER_UNIQUE_TYPE InPlayerUniquId, OBJECT_UNIQUE_TYPE InObjUniqueId)
{
	bool bIsAlreadyInSet = true;
	ObjectGUIDLookupMap.FindOrAdd(InObjUniqueId).PlayersHasRelevancy.Add(InPlayerUniquId, &bIsAlreadyInSet);
	return bIsAlreadyInSet;
}

void FObjGUIDCacheData::RemoveRelevancy(PLAYER_UNIQUE_TYPE InPlayerUniqueId, OBJECT_UNIQUE_TYPE InObjUniqueId)
{
	if (ObjectGUIDLookupMap.Contains(InObjUniqueId))
	{
		ObjectGUIDLookupMap[InObjUniqueId].PlayersHasRelevancy.Remove(InPlayerUniqueId);
	}
}

void FObjGUIDCacheData::RemoveRelevancy(PLAYER_UNIQUE_TYPE InPlayerUniqueId)
{
	for (auto& Pair : ObjectGUIDLookupMap)
	{
		Pair.Value.PlayersHasRelevancy.Remove(InPlayerUniqueId);
	}
}

TArray<OBJECT_UNIQUE_TYPE> FObjGUIDCacheData::GetObjUniqueIds(PLAYER_UNIQUE_TYPE InPlayerUniqueId) const
{
	bool bOutNewlyAdded;
	TArray<OBJECT_UNIQUE_TYPE> Ret;
	for (auto& Pair : ObjectGUIDLookupMap)
	{
		if (FTsRepUtils::IsRelevancyFor(InPlayerUniqueId, Pair.Key, bOutNewlyAdded))
		{
			Ret.Add(Pair.Key);
		}
	}
	return Ret;
}

bool FObjGUIDCacheData::IsOwner(PLAYER_UNIQUE_TYPE InPlayerUniqueId, OBJECT_UNIQUE_TYPE InObjUniqueId) const
{
	return InPlayerUniqueId > 0 &&
		ObjectGUIDLookupMap.Contains(InObjUniqueId) &&
		ObjectGUIDLookupMap[InObjUniqueId].OwnerPlayerUniqueId == InPlayerUniqueId;
}

bool FObjGUIDCacheData::IsRelevancy(PLAYER_UNIQUE_TYPE InPlayerUniqueId, OBJECT_UNIQUE_TYPE InObjUniqueId) const
{
	// One lookup instead of Contains() + five operator[] on the same key.
	const FTsRepNetGUIDPairData* PairData = ObjectGUIDLookupMap.Find(InObjUniqueId);
	return PairData && IsRelevancyPair(*PairData, InPlayerUniqueId);
}

bool FObjGUIDCacheData::IsAlwaysRelevant(const OBJECT_UNIQUE_TYPE InObjUniqueId) const
{
	check(InObjUniqueId > 0)
	if (ObjectGUIDLookupMap.Contains(InObjUniqueId))
	{
		return (!ObjectGUIDLookupMap[InObjUniqueId].bOnlyRelevancyToOwner && ObjectGUIDLookupMap[InObjUniqueId].bAlwaysRelevant) ||
			ObjectGUIDLookupMap[InObjUniqueId].OwnerPlayerUniqueId == InObjUniqueId;
	}
	return false;
}

bool FObjGUIDCacheData::IsOnlyRelevancyToOwner(OBJECT_UNIQUE_TYPE InObjUniqueId) const
{
	check(InObjUniqueId > 0);
	if (ObjectGUIDLookupMap.Contains(InObjUniqueId))
	{
		return ObjectGUIDLookupMap[InObjUniqueId].bOnlyRelevancyToOwner;
	}
	return false;
}

TArray<FString> FObjGUIDCacheData::GetRelevancyObjs_Debug(PLAYER_UNIQUE_TYPE InPlayerUniqueId) const
{
	// Zero-initialized: Find only writes on a hit, so without this the reported distances below were
	// computed against uninitialized stack memory whenever the player had no cached location.
	FVector_NetQuantize SelfPlayerLocation(FVector::ZeroVector);
	FTsRep::Cache().PlayerLocationList.Find(InPlayerUniqueId, SelfPlayerLocation);
	TArray<FString> RetArr;
	int32 RelevantCount = 0;
	int32 HasRelevantCount = 0;
	for (auto& Item : ObjectGUIDLookupMap)
	{
		bool bOutNewlyAdded;
		bool bHasRelevant = IsRelevancy(InPlayerUniqueId, Item.Key);
		if (FTsRepUtils::IsRelevancyFor(InPlayerUniqueId, Item.Key, bOutNewlyAdded))
		{
			++RelevantCount;
			if (bHasRelevant)
			{
				++HasRelevantCount;
			}
			// Zero-initialized -- see SelfPlayerLocation above.
			FVector_NetQuantize ObjLocation(FVector::ZeroVector);
			FTsRep::Cache().ObjLocationList.Find(Item.Key, ObjLocation);
			auto DistanceToSelf = FVector::Dist(ObjLocation, SelfPlayerLocation);
			auto PropertyLODFactor = FTsRepUtils::CalculateReplicationLODFactor(InPlayerUniqueId, Item.Key, false);
			auto RPCLODFactor = FTsRepUtils::CalculateReplicationLODFactor(InPlayerUniqueId, Item.Key, true);
			double NetCullDistanceSquared = GetNetCullDistanceSquared(Item.Key);
			double NetCullDistance = FMath::Sqrt(FMath::Max(0.0, NetCullDistanceSquared));
			RetArr.Add(FString::Printf(TEXT("ObjID=%d, Path=%s%s, NetGUID=%llu, Outer=%llu, %sDistance=%.2fm, LOD=%.4f, NetCull=%.2fm (Props) / %.4f (RPCs)"),
				Item.Key,
				*Item.Value.ObjName,
				Item.Value.DebugStr.IsEmpty() ? TEXT("") : *FString::Printf(TEXT(" [%s]"), *Item.Value.DebugStr),
				Item.Value.NetGUID.ObjectId,
				Item.Value.OuterNetGUID.ObjectId,
				bHasRelevant ? TEXT("HasRelevancy=true, ") : TEXT(""),
				DistanceToSelf / 100.0,
				PropertyLODFactor,
				NetCullDistance / 100.0,
				RPCLODFactor));
		}
	}
	RetArr.Insert(FString::Printf(TEXT("ObjsCount: %d, RelevantCount: %d, HasRelevantCount: %d"), ObjectGUIDLookupMap.Num(), RelevantCount, HasRelevantCount), 0);
	return RetArr;
}

TArray<FString> FObjGUIDCacheData::GetRelevancyPlayers_Debug(PLAYER_UNIQUE_TYPE InPlayerUniqueId) const
{
	// Zero-initialized: Find only writes on a hit, so the distances reported below were otherwise
	// computed against uninitialized stack memory when the player had no cached location.
	FVector_NetQuantize SelfPlayerLocation(FVector::ZeroVector);
	FTsRep::Cache().PlayerLocationList.Find(InPlayerUniqueId, SelfPlayerLocation);
	TArray<FString> RetArr;
	for (auto& Item : ObjectGUIDLookupMap)
	{
		bool bOutNewlyAdded = false;
		if (Item.Value.OwnerPlayerUniqueId > 0 &&
			Item.Value.OwnerPlayerUniqueId != InPlayerUniqueId &&
			//Item.Value.PlayersHasRelevancy.Contains(InPlayerUniqueId)
			FTsRepUtils::IsRelevancyFor(InPlayerUniqueId, Item.Key, bOutNewlyAdded))
		{
			// Zero-initialized -- see SelfPlayerLocation above.
			FVector_NetQuantize PlayerLocation(FVector::ZeroVector);
			FTsRep::Cache().PlayerLocationList.Find(Item.Value.OwnerPlayerUniqueId, PlayerLocation);
			auto DistanceToSelf = FVector::Dist(PlayerLocation, SelfPlayerLocation);
			auto PropertyLODFactor = FTsRepUtils::CalculateReplicationLODFactor(InPlayerUniqueId, Item.Key, false);
			auto RPCLODFactor = FTsRepUtils::CalculateReplicationLODFactor(InPlayerUniqueId, Item.Key, true);
			double NetCullDistanceSquared = GetNetCullDistanceSquared(Item.Key);
			double NetCullDistance = FMath::Sqrt(FMath::Max(0.0, NetCullDistanceSquared));
			RetArr.Add(FString::Printf(TEXT("PlayerID=%llu, ObjID=%d, Path=%s%s, Distance=%.2fm, LOD=%.4f, NetCull=%.2fm (Props) / %.4f (RPCs)"),
				Item.Value.OwnerPlayerUniqueId,
				Item.Key,
				*Item.Value.ObjName,
				Item.Value.DebugStr.IsEmpty() ? TEXT("") : *FString::Printf(TEXT(" [%s]"), *Item.Value.DebugStr),
				DistanceToSelf / 100.0,
				PropertyLODFactor,
				NetCullDistance / 100.0,
				RPCLODFactor));
		}
	}
	return RetArr;
}

void FObjGUIDCacheData::Empty()
{
	ObjectUniqueIdLookupMap.Empty();
	ObjectGUIDLookupMap.Empty();
	PlayerAlwaysRelevancyObjUniqueIdLookupMap.Empty();
	ObjectUniqueIdAlwaysRelevancyList.Empty();
	PendingChildNetGUIDMap.Empty();
}

//void FObjGUIDCacheData::SaveLocation(const OBJECT_UNIQUE_TYPE InObjUniqueId, const FVector& InLocation)
//{
//	FTsRep::Cache().ObjLocationList.FindOrAdd(InObjUniqueId) = InLocation;
//	if (auto PairData = ObjectGUIDLookupMap.Find(InObjUniqueId))
//	{
//		PairData->SaveObjLocation(InLocation);
//	}
//	TSet<OBJECT_UNIQUE_TYPE> OutComponentObjects;
//	GetComponentObjects(InObjUniqueId, OutComponentObjects);
//	for (auto& OutComponentUniqueId : OutComponentObjects)
//	{
//		FObjGUIDCacheData::Get().SaveLocation(OutComponentUniqueId, InLocation);
//		if (auto PairData = ObjectGUIDLookupMap.Find(OutComponentUniqueId))
//		{
//			PairData->SaveObjLocation(InLocation);
//		}
//	}
//}

//FVector FObjGUIDCacheData::GetLocation(const OBJECT_UNIQUE_TYPE InObjUniqueId)
//{
//	FVector_NetQuantize OutLocation;
//	GetLocation(InObjUniqueId, OutLocation);
//	return static_cast<FVector>(OutLocation);
//}

//bool FObjGUIDCacheData::GetLocation(const OBJECT_UNIQUE_TYPE InObjUniqueId, FVector_NetQuantize& OutLocation)
//{
//	if (auto PairData = ObjectGUIDLookupMap.Find(InObjUniqueId);
//		PairData && PairData->bHasObjLocation)
//	{
//		// If cached.
//		OutLocation = PairData->GetObjLocation();
//		return true;
//	}
//	if (FTsRep::Cache().ObjLocationList.Find(InObjUniqueId, OutLocation))
//	{
//		return true;
//	}
//	else
//	{
//		// Try Outer Object.
//		if (auto OuterObjUniqueId = GetParentObjUniqueId(InObjUniqueId))
//		{
//			return FTsRep::Cache().ObjLocationList.Find(OuterObjUniqueId, OutLocation);
//		}
//	}
//	return false;
//}

double FObjGUIDCacheData::GetNetCullDistanceSquared(const OBJECT_UNIQUE_TYPE InObjUniqueId) const
{
	if (const FTsRepNetGUIDPairData* PairData = ObjectGUIDLookupMap.Find(InObjUniqueId))
	{
		return GetNetCullDistanceSquaredPair(*PairData);
	}
	return GDefaultVisibleDistance * GDefaultVisibleDistance;
}

double FObjGUIDCacheData::GetNetCullDistanceSquaredPair(const FTsRepNetGUIDPairData& InPair)
{
	const double VisibleDistanceSqrd = InPair.NetCullDistanceSquared;
	return VisibleDistanceSqrd > 0.f ? VisibleDistanceSqrd : GDefaultVisibleDistance * GDefaultVisibleDistance;
}

void FObjGUIDCacheData::GetComponentObjects(const OBJECT_UNIQUE_TYPE InObjUniqueId, TSet<OBJECT_UNIQUE_TYPE>& OutCompnentObjects)
{
	if (ObjectGUIDLookupMap.Contains(InObjUniqueId) && ObjectGUIDLookupMap[InObjUniqueId].NetGUID.ObjectId > 0)
	{
		for (auto& ChildNetGUID : ObjectGUIDLookupMap[InObjUniqueId].ChildNetGUIDs)
		{
			if (ObjectUniqueIdLookupMap.Contains(ChildNetGUID) &&
				ObjectUniqueIdLookupMap[ChildNetGUID] != InObjUniqueId)
			{
				// This is a component of the object.
				OutCompnentObjects.Add(ObjectUniqueIdLookupMap[ChildNetGUID]);
			}
		}
	}
}

FString FObjGUIDCacheData::ToString() const
{
	FString RetStr = TEXT("\n========== FObjGUIDCacheData ==========\n");

	// ObjectGUIDLookupMap: Maps ObjUniqueId -> NetGUID with Parent-Child relationships
	RetStr.Append(FString::Printf(TEXT("ObjectGUIDLookupMap (Count: %d)\n"), ObjectGUIDLookupMap.Num()));
	RetStr.Append(TEXT("  [ObjUniqueId -> Object Details]\n\n"));
	for (const auto& Item : ObjectGUIDLookupMap)
	{
		const auto& PairData = Item.Value;

		// Basic info with full details
		RetStr.Append(FString::Printf(TEXT("    ┌─ [%d] %s\n"), Item.Key, *PairData.ObjName));
		// Zero-initialized: Find only writes on a hit, so an object with no cached location used to be
		// dumped with stack garbage as its position.
		FVector_NetQuantize OutLocation(FVector::ZeroVector);
		FTsRep::Cache().ObjLocationList.Find(Item.Key, OutLocation);
		RetStr.Append(FString::Printf(TEXT("    │  Location: %s\n"), *OutLocation.ToString()));
		RetStr.Append(FString::Printf(TEXT("    │  Details: %s\n"), *PairData.ToString()));

		// Parent relationship with details
		if (PairData.OuterNetGUID.IsValid())
		{
			OBJECT_UNIQUE_TYPE ParentUniqueId = 0;
			if (ObjectUniqueIdLookupMap.Contains(PairData.OuterNetGUID))
			{
				ParentUniqueId = ObjectUniqueIdLookupMap[PairData.OuterNetGUID];
			}
			RetStr.Append(FString::Printf(TEXT("    │  ▲ Parent: [%d]\n"), ParentUniqueId));

			// Show parent details if found
			if (const auto* ParentData = ObjectGUIDLookupMap.Find(ParentUniqueId))
			{
				RetStr.Append(FString::Printf(TEXT("    │     %s\n"), *ParentData->ToString()));
			}
		}

		// Children relationships with details
		if (PairData.ChildNetGUIDs.Num() > 0)
		{
			RetStr.Append(FString::Printf(TEXT("    │  ▼ Children (%d):\n"), PairData.ChildNetGUIDs.Num()));
			int32 ChildIndex = 0;
			for (const auto& ChildGUID : PairData.ChildNetGUIDs)
			{
				OBJECT_UNIQUE_TYPE ChildUniqueId = 0;
				if (ObjectUniqueIdLookupMap.Contains(ChildGUID))
				{
					ChildUniqueId = ObjectUniqueIdLookupMap[ChildGUID];
				}

				const bool bIsLastChild = (ChildIndex == PairData.ChildNetGUIDs.Num() - 1);
				const TCHAR* Prefix = bIsLastChild ? TEXT("└") : TEXT("├");

				RetStr.Append(FString::Printf(TEXT("    │     %s─ [%d]\n"), Prefix, ChildUniqueId));

				// Show child details if found
				if (const auto* ChildData = ObjectGUIDLookupMap.Find(ChildUniqueId))
				{
					const TCHAR* LinePrefix = bIsLastChild ? TEXT("      ") : TEXT("│     ");
					RetStr.Append(FString::Printf(TEXT("    │     %s   %s\n"), LinePrefix, *ChildData->ToString()));
				}

				++ChildIndex;
			}
		}

		RetStr.Append(TEXT("    └─\n\n"));
	}

	// ObjectUniqueIdLookupMap: Maps NetGUID -> ObjUniqueId
	RetStr.Append(FString::Printf(TEXT("ObjectUniqueIdLookupMap (Count: %d)\n"), ObjectUniqueIdLookupMap.Num()));
	RetStr.Append(TEXT("  [NetGUID -> ObjUniqueId]\n"));
	for (const auto& Item : ObjectUniqueIdLookupMap)
	{
		RetStr.Append(FString::Printf(TEXT("    %s -> %d\n"), *Item.Key.ToString(), Item.Value));
	}

	RetStr.Append(TEXT("======================================\n"));
	return RetStr;
}

bool FTsRep::IsValid()
{
	return Thread().IsValid();
}

FTsRepRunnable* FTsRepThread::Init(ETsRepFunType InType)
{
	check(IsInGameThread());
	// 工作线程跨切图保留；先解析实际线程，单线程模式下所有逻辑类型共用 Main。
	const ETsRepFunType WorkerType = GIsTsRepThreadMultiThreadsEnabled ? InType : ERepFun_Main;
	if (FTsRepThreadPair* Existing = TsRepThreadList.Find(WorkerType))
	{
		if (!EnsureAlwaysMsgf(Existing->IsValid() && Existing->Get()->IsRunning(),
			TEXT("[ThreadLifecycle] Cannot reuse invalid or stopped worker type=%d"), int32(WorkerType))) return nullptr;
		// 单线程仍需启用请求的逻辑功能；复用线程时不重置会话状态。
		if (WorkerType != InType) Existing->Get()->PushEnableTrigger(InType);
		return Existing->Get();
	}

	// 仅创建新的 Main 生命周期时清除一次性踢出标志，切图复用不能重新允许旧回调踢出。
	if (WorkerType == ERepFun_Main)
	{
		FTsRepUtils::ClearIncompatibleServerKickSent();
	}

	FTsRepThreadPair& Pair = TsRepThreadList.Add(WorkerType);
	Pair.Init(WorkerType);
	if (!EnsureAlwaysMsgf(Pair.IsValid() && Pair.Get()->IsRunning(),
		TEXT("[ThreadLifecycle] Failed to initialize worker type=%d"), int32(WorkerType))) return nullptr;
	Pair.Get()->PushEnableTrigger(WorkerType);
	if (WorkerType != InType) Pair.Get()->PushEnableTrigger(InType);
	Pair.Get()->ThreadName = UEnum::GetValueAsString(WorkerType);
	return Pair.Get();
}

//void FTsRepInstance::TickGameThread(IGameNetDriverInterface* InNetDriver)
//{
//	check(IsInGameThread());
//	IS_IN_SAME_THREAD();
//	if (InNetDriver)
//	{
//		for (int32 i = ObjDataListPendingToResolved.Num() - 1; i >= 0; --i)
//		{
//			const auto Item =  ObjDataListPendingToResolved[i];
//			if (!Item->IsReady()) continue;
//
//			// Increment retry count for this attempt
//			Item->IncrementRetry();
//
//			bool bValidObjData = false;
//			bool bShouldRemove = false;
//
//			// Check if we should give up on this item
//			if (Item->HasExceededMaxRetries() || Item->HasExceededMaxTime())
//			{
//				UE_LOG(LogTsRepThread, Warning, TEXT("Giving up on PacketId: %u for %s after %d retries (%.2f seconds)"),
//					Item->PacketID, *Item->DebugInfo, Item->RetryCount, FPlatformTime::Seconds() - Item->FirstAttemptTime);
//				bShouldRemove = true;
//			}
//			else if (const auto Obj = InNetDriver->GetObject(Item->ActorGUID.ObjectId); Item->FromDSPort == 0 && Obj)
//			{
//				// Check if object implements the required interface before attempting serialization
//				if (!Cast<ITsRepExecObject>(Obj))
//				{
//					UE_LOG(LogTsRepThread, Error, TEXT("PacketId: %u - Object %s doesn't implement ITsRepExecObject. Discarding."),
//						Item->PacketID, *Obj->GetName());
//					bShouldRemove = true;
//				}
//				else
//				{
//					TArray<uint8> InBuffer;
//					InBuffer.Append(static_cast<uint8*>(Item->Data), Item->DataSize);
//					if (ClientExecReceivedObjSpecificData(Item->PacketID, InBuffer, Item->DataSize, Item->FromDSPort, Item->ActorGUID, 0, Item->DebugInfo))
//					{
//						// Clear
//						bValidObjData = true;
//						UE_LOG(LogTsRepThread, Log, TEXT("Successfully fixed PacketId: %u for %s after %d retries"),
//							Item->PacketID, *Obj->GetName(), Item->RetryCount);
//					}
//					else
//					{
//						UE_LOG(LogTsRepThread, Verbose, TEXT("Retry %d failed for PacketId: %u for %s"),
//							Item->RetryCount, Item->PacketID, *Obj->GetName());
//					}
//				}
//				UE_LOG(LogTsRepThread, Log, TEXT("Try to Fix PacketId: %u for %s"), Item->PacketID, *Obj->GetName());
//			}
//
//			if (bValidObjData || bShouldRemove ||
//				(Item->IsTimeOut() && !Cast<UDemoNetDriver>(InNetDriver))) // Replay Demo do not time out.
//			{
//				if (!bValidObjData && !bShouldRemove)
//				{
//					UE_LOG(LogTsRepThread, Error, TEXT("Failed to Resolve PacketId: %u for %s after %d attempts"),
//						Item->PacketID, *Item->DebugInfo, Item->RetryCount);
//				}
//				// Remove it when timeout or max retries reached.
//				delete Item;
//				ObjDataListPendingToResolved.RemoveAt(i);
//			}
//		}
//	}
//}

void FTsRepInstance::RegisterActor(class UGameNetDriver* InNetDriver, AActor* InObj)
{
	check(IsInGameThread());
	IS_IN_SAME_THREAD();
	const bool bAlwaysRelevancy = InObj->IsA<AActor>() ? Cast<AActor>(InObj)->bAlwaysRelevant : false;
	auto OwnerPlayerUniqueId = FTsRepUtils::GetUniqueNumberFromObj(InObj);
	auto OuterObjLocation = InObj->GetActorLocation();
	double NetCullDistanceSquared = InObj->GetNetCullDistanceSquared();
	bool bOnlyRelevancyToOwner = false;
	if (InObj->bOnlyRelevantToOwner)
	{
		bOnlyRelevancyToOwner = true;
	}
	// Special Case
	auto LambdaFunRegisterArchive = [&](UObject* Obj)->bool
		{
			// Do not rely on to NetConnection.
			const FNetworkGUID ObjGUID = InNetDriver->GuidCache->GetNetGUID(Obj);
			const uint32 ObjUniqueId = FTsRepUtils::GetUniqueID(Obj);
			uint64 NetGUIDObjectId;
			if (FTsRep::Cache().ObjNetGUIDList.Find(ObjUniqueId, NetGUIDObjectId) && NetGUIDObjectId == ObjGUID.ObjectId)
			{
				return false;
			}
			ITsRepExecObject* Interface = Cast<ITsRepExecObject>(Obj);
			if (!Interface)
			{
				return false;
			}
			if (ObjGUID.IsValid())
			{
				// Use ObjectId instead of the deprecated Value property
				{
					Interface->SetReplayNetGUID(ObjGUID);
					FTsRep::Cache().ObjNetGUIDList.AddOrAssign(ObjUniqueId, ObjGUID.ObjectId);
					// Move expensive logging operations outside of critical path
					FTsRepArchive TemplateTsRepArchive;
					TemplateTsRepArchive.CopyFrom(*Interface->GetTsRepArchive());
					FString ObjName;
					ObjName = FTsRepUtils::GetObjReplicatedName(Obj);
					const FNetworkGUID OuterGUID = InNetDriver->GuidCache->GetNetGUID(Obj->GetOuter());
					const auto NetGUIDPairData = FTsRepNetGUIDPairData
					{
						OwnerPlayerUniqueId,
						0,
						OuterGUID,
						ObjGUID,
						ObjName,
						bAlwaysRelevancy,
						bOnlyRelevancyToOwner,
						NetCullDistanceSquared
	#if UE_EDITOR || UE_BUILD_DEBUG
						,Obj->GetName()
	#endif
					};
					EnsureAlwaysMsgf(bAlwaysRelevancy || NetCullDistanceSquared > 0, TEXT("%s NetCullDistanceSquared %f <= 0"), ANSI_TO_TCHAR(__FUNCTION__), NetCullDistanceSquared);
#if !UE_BUILD_SHIPPING
					if (UE_LOG_ACTIVE(LogNet, VeryVerbose))
					{
						UE_LOG(LogNet, VeryVerbose,
							TEXT("[TsRepLifecycle][Register] Object[Ptr=%p Name=%s ReplicatedName=%s Class=%s UniqueId=%u NetGUID=%s] Outer[Name=%s NetGUID=%s] OwnerPlayer[%llu] AlwaysRelevant[%s] OnlyRelevantToOwner[%s] NetCull[%f] Location[%s]."),
							Obj, *GetNameSafe(Obj), *ObjName, *GetNameSafe(Obj->GetClass()), ObjUniqueId, *ObjGUID.ToString(),
							*GetNameSafe(Obj->GetOuter()), *OuterGUID.ToString(), OwnerPlayerUniqueId,
							bAlwaysRelevancy ? TEXT("true") : TEXT("false"), bOnlyRelevancyToOwner ? TEXT("true") : TEXT("false"),
							NetCullDistanceSquared, *OuterObjLocation.ToString());
					}
#endif
					for (const auto NetType : FTsRep::Thread().GetActiveObjPlayerThreadTypes())
					{
						FTsRep::Thread()[NetType]->RegisterTsRepArchive(ObjUniqueId,
							TemplateTsRepArchive);
					}
					FTsRepRunnable::AddObjGUIDPairData(ObjUniqueId, NetGUIDPairData);
					if (InObj->GetOuter() == nullptr || !InObj->GetOuter()->Implements<UTsRepExecObject>() || InObj->IsA(AActor::StaticClass()))
					{
						// Make sure it's a Component.
						// Also save Locations for Obj for the first time.
						FTsRep::Cache().TrySaveObjectLocation(ObjUniqueId,
							FTsRep::Cache().CaptureObjectLocationLifetime(ObjUniqueId), OuterObjLocation);
					}
					// Grid, Save to Worker Threads.
					FTsRep::Thread()[ERepFun_Main]->ServerSaveObjGridLocation(ObjUniqueId, OuterObjLocation);
					// if (Obj->IsA(AActor::StaticClass()))
					{
						// Save to Game Thread.
						bool OutNeibourHoodChanged = false;
						FTsRepUtils::SaveObjLocation(Obj, OuterObjLocation, OutNeibourHoodChanged);
					}
				}
				return true;
			}
			return false;
		};
	if (Cast<ITsRepExecObject>(InObj)->IsRegisterFinish() == false)
	{
		// OuterObj
		if (LambdaFunRegisterArchive(InObj))
		{
			// Marked as Finish Register.
		}
		bool bChildsAllFinishRegister = true;
		for (const auto& WeakObj : FTsRep::Instance().GetTsInterfaceByOwnerActor(InObj))
		{
			if (WeakObj.IsValid())
			{
				auto SubObj = WeakObj.Get();
				if (Cast<ITsRepExecObject>(SubObj)->IsRegisterFinish())
				{
#if UE_EDITOR
					uint64 NetGUIDObjectId;
					check(FTsRep::Cache().ObjNetGUIDList.Find(FTsRepUtils::GetUniqueID(SubObj), NetGUIDObjectId) && NetGUIDObjectId == InNetDriver->GuidCache->GetNetGUID(SubObj).ObjectId)
#endif
						continue; // Already registered.
				}
				if (LambdaFunRegisterArchive(SubObj))
				{
					// Marked as Finish Register.
					Cast<ITsRepExecObject>(SubObj)->MarkRegisterFinish();
				}
				else
				{
					bChildsAllFinishRegister = false;
				}
			}
		}
		if (bChildsAllFinishRegister)
		{
			bool OutNeibourHoodChanged = false;
			TSet<uint32> OutOpObjs;
			Cast<ITsRepExecObject>(InObj)->MarkRegisterFinish();
			if (auto InPawn = Cast<APawn>(InObj))
			{
				// GameThread Save Space Grid Location.
				FTsRepUtils::SavePlayerLocation(OwnerPlayerUniqueId, OuterObjLocation, OutNeibourHoodChanged, OutOpObjs);
				if (OutNeibourHoodChanged)
				{
					FTsRepUtils::BroadcastNeibourHoodChanged(InObj->GetWorld(), OutOpObjs);
				}
			}
			else if (auto InPlayerController = Cast<APlayerController>(InObj);
				InPlayerController && InPlayerController->GetPawn())
			{
				FTsRepUtils::SavePlayerLocation(OwnerPlayerUniqueId, InPlayerController->GetPawn()->GetActorLocation(), OutNeibourHoodChanged, OutOpObjs);
				if (OutNeibourHoodChanged)
				{
					FTsRepUtils::BroadcastNeibourHoodChanged(InPlayerController->GetWorld(), OutOpObjs);
				}
			}
		}
	}
}

void FTsRepInstance::SavePlayerActorRelevancy(const PLAYER_UNIQUE_TYPE InPlayerUniqueId, AActor* InActor, bool bForceNewlyAdded)
{
	SavePlayerActorRelevancyInternal(
		InPlayerUniqueId,
		InActor,
		bForceNewlyAdded,
		TsRepRelevancySavePolicy::EMode::DispatchAlways,
		nullptr);
}

void FTsRepInstance::EnsurePlayerActorRelevancy(
	const PLAYER_UNIQUE_TYPE InPlayerUniqueId,
	AActor* InActor,
	FTsRepRelevancyEnsureCounters* OutCounters)
{
	SavePlayerActorRelevancyInternal(
		InPlayerUniqueId,
		InActor,
		false,
		TsRepRelevancySavePolicy::EMode::EnsureActive,
		OutCounters);
}

void FTsRepInstance::SavePlayerActorRelevancyInternal(
	const PLAYER_UNIQUE_TYPE InPlayerUniqueId,
	AActor* InActor,
	const bool bForceNewlyAdded,
	const TsRepRelevancySavePolicy::EMode Mode,
	FTsRepRelevancyEnsureCounters* OutCounters)
{
	SCOPE_CYCLE_COUNTER(STAT_TsRep_SavePlayerObjRelevancy);
	check(IsInGameThread());
	IS_IN_SAME_THREAD();
	if (!InActor) return;
	if (OutCounters)
	{
		++OutCounters->Calls;
	}

	const OBJECT_UNIQUE_TYPE ObjUniqueId = FTsRepUtils::GetUniqueID(InActor);
	TSet<OBJECT_UNIQUE_TYPE>& ActiveRelevancies = ActivePlayerObjRelevancies.FindOrAdd(InPlayerUniqueId);
	bool bActorAlreadyActive = false;
	ActiveRelevancies.Add(ObjUniqueId, &bActorAlreadyActive);

	const uint64 CurrentComponentRevision = OwnerComponentRevisions.FindRef(ObjUniqueId);
	const TMap<OBJECT_UNIQUE_TYPE, uint64>* PlayerComponentRevisions =
		PlayerActorComponentRevisions.Find(InPlayerUniqueId);
	const uint64* CachedComponentRevision = PlayerComponentRevisions
		? PlayerComponentRevisions->Find(ObjUniqueId)
		: nullptr;
	const TsRepRelevancySavePolicy::FOwnerDecision OwnerDecision =
		TsRepRelevancySavePolicy::EvaluateOwner(
			Mode,
			bActorAlreadyActive,
			CachedComponentRevision != nullptr,
			CachedComponentRevision ? *CachedComponentRevision : 0,
			CurrentComponentRevision);

	if (OwnerDecision.bDispatchActor)
	{
		FTsRep::Thread()[ERepFun_Variables]->ServerSavePlayerObjRelevancy(
			InPlayerUniqueId, ObjUniqueId, bForceNewlyAdded);
		INC_DWORD_STAT(STAT_TsRep_ActorsRelevancySaved);
		if (OutCounters)
		{
			++OutCounters->ActorDispatches;
		}
	}
	else if (OutCounters)
	{
		++OutCounters->ActorAlreadyActiveSkips;
	}

	if (GSaveComponentsRelevancyEnabled)
	{
		if (!OwnerDecision.bScanComponents)
		{
			if (OutCounters)
			{
				++OutCounters->StableComponentScansSkipped;
			}
			return;
		}
		if (OutCounters)
		{
			++OutCounters->ComponentScans;
		}

		for (const TWeakObjectPtr<>& Comp : GetTsInterfaceByOwnerActor(InActor))
		{
			if (Comp.IsValid())
			{
				const OBJECT_UNIQUE_TYPE ComponentUniqueId = FTsRepUtils::GetUniqueID(Comp.Get());
				bool bComponentAlreadyActive = false;
				ActiveRelevancies.Add(ComponentUniqueId, &bComponentAlreadyActive);
				if (TsRepRelevancySavePolicy::ShouldDispatchComponent(Mode, bComponentAlreadyActive))
				{
					FTsRep::Thread()[ERepFun_Variables]->ServerSavePlayerObjRelevancy(
						InPlayerUniqueId, ComponentUniqueId, bForceNewlyAdded);
					INC_DWORD_STAT(STAT_TsRep_ComponentsRelevancySaved);
					if (OutCounters)
					{
						++OutCounters->ComponentDispatches;
					}
				}
				else if (OutCounters)
				{
					++OutCounters->ComponentAlreadyActiveSkips;
				}
			}
		}

		// Store the revision observed by this complete scan. All owner-set mutations are game-thread
		// only, so it cannot change during the loop above.
		PlayerActorComponentRevisions.FindOrAdd(InPlayerUniqueId).Add(
			ObjUniqueId, CurrentComponentRevision);
	}
}

void FTsRepInstance::RemovePlayerObjRelevancy(UGameNetConnection* InConnection, AActor* InActor)
{
	RemovePlayerObjRelevancy(InConnection->LocalPlayerId, FTsRepUtils::GetUniqueID(InActor));
}

void FTsRepInstance::RemovePlayerObjRelevancy(const PLAYER_UNIQUE_TYPE InPlayerUniqueId, OBJECT_UNIQUE_TYPE InObjUniqueId)
{
	check(IsInGameThread());
	IS_IN_SAME_THREAD();
	SCOPE_CYCLE_COUNTER(STAT_TsRep_RemovePlayerObjRelevancy);
	static thread_local TMap<PLAYER_UNIQUE_TYPE, TMap<OBJECT_UNIQUE_TYPE, double>> CachedPlayerObjUniqueIdSecondTimes;
	double CurrentTimeSeconds = FPlatformTime::Seconds();

	// Do not suppress a real close just because this channel closed and reopened recently.
	const auto* Active = ActivePlayerObjRelevancies.Find(InPlayerUniqueId);
	if (auto* ObjMap = CachedPlayerObjUniqueIdSecondTimes.Find(InPlayerUniqueId);
		ObjMap && (!Active || !Active->Contains(InObjUniqueId)))
	{
		if (auto* LastTime = ObjMap->Find(InObjUniqueId))
		{
			double TimeSinceLastRemoval = CurrentTimeSeconds - *LastTime;
			if (TimeSinceLastRemoval < GPlayerObjRelevancyRemovalCooldownSeconds)
			{
				INC_DWORD_STAT(STAT_ObjsPendingToRemove_CooldownFiltered);

				// Log detailed info about cooldown filtering
				if (GTrackRedundantRemovalOps)
				{
					UE_LOG(LogTsRepThread, VeryVerbose,
						TEXT("[Cooldown] Filtered RemovePlayerObjRelevancy for Player %llu, Object %u. Time since last: %.3fs (cooldown: %.3fs)"),
						InPlayerUniqueId, InObjUniqueId, TimeSinceLastRemoval, GPlayerObjRelevancyRemovalCooldownSeconds);
				}
				return;
			}
		}
	}

	FTsRep::Thread()[ERepFun_Variables]->ServerRemovePlayerObjRelevancy(InPlayerUniqueId, InObjUniqueId);
	if (auto* ObjSet = ActivePlayerObjRelevancies.Find(InPlayerUniqueId))
	{
		ObjSet->Remove(InObjUniqueId);
		// SavePlayerActorRelevancy records child component ids in the same set. Clear those local
		// memberships with their owner so a later ensure after relevancy re-entry submits the current
		// component set even if the worker-thread removal has not yet recycled its bookkeeping.
		if (const TSet<TWeakObjectPtr<>>* Components = TsInterfaceLookUpMap.Find(InObjUniqueId))
		{
			for (const TWeakObjectPtr<>& Component : *Components)
			{
				if (Component.IsValid())
				{
					ObjSet->Remove(FTsRepUtils::GetUniqueID(Component.Get()));
				}
			}
		}
		if (ObjSet->Num() == 0)
		{
			ActivePlayerObjRelevancies.Remove(InPlayerUniqueId);
		}
	}
	if (TMap<OBJECT_UNIQUE_TYPE, uint64>* PlayerRevisions =
		PlayerActorComponentRevisions.Find(InPlayerUniqueId))
	{
		PlayerRevisions->Remove(InObjUniqueId);
		if (PlayerRevisions->IsEmpty())
		{
			PlayerActorComponentRevisions.Remove(InPlayerUniqueId);
		}
	}
	CachedPlayerObjUniqueIdSecondTimes.FindOrAdd(InPlayerUniqueId).FindOrAdd(InObjUniqueId) = CurrentTimeSeconds;
	INC_DWORD_STAT(STAT_ObjsPendingToRemove_ActuallyRemoved);

	// Log successful removal
	if (GTrackRedundantRemovalOps)
	{
		UE_LOG(LogTsRepThread, VeryVerbose,
			TEXT("[Removal] RemovePlayerObjRelevancy executed for Player %llu, Object %u."),
			InPlayerUniqueId, InObjUniqueId);
	}
}

void FTsRepInstance::ClearPlayerRelevancyTracking(const PLAYER_UNIQUE_TYPE InPlayerUniqueId)
{
	check(IsInGameThread());
	IS_IN_SAME_THREAD();
	ActivePlayerObjRelevancies.Remove(InPlayerUniqueId);
	PlayerActorComponentRevisions.Remove(InPlayerUniqueId);
}

const TSet<OBJECT_UNIQUE_TYPE>* FTsRepInstance::GetActivePlayerObjRelevancies(const PLAYER_UNIQUE_TYPE InPlayerUniqueId) const
{
	return ActivePlayerObjRelevancies.Find(InPlayerUniqueId);
}

bool FTsRepInstance::SendTo(FSocket* InSocket, const uint8* Data, int32 Count, int32& BytesSent, const FInternetAddr& Destination, bool bWithWatermark)
{
	// On dedicated server, prepend watermark byte to all outgoing packets
	if (bWithWatermark &&
		FTsRep::Cache().ServerWatermark != 0)
	{
		const int32 CountBytes = Count;
		const int32 NewSize = CountBytes + 1; // +1 for watermark

		// Allocate buffer with watermark at front
		uint8* NewBuffer = (uint8*)FMemory::Malloc(NewSize);
		NewBuffer[0] = FTsRep::Cache().ServerWatermark;
		FMemory::Memcpy(NewBuffer + 1, Data, CountBytes);

		bool Ret = InSocket->SendTo(NewBuffer, NewSize, BytesSent, Destination);

		// Clean up
		FMemory::Free(NewBuffer);

		return Ret;
	}
	return InSocket->SendTo(Data, Count, BytesSent, Destination);
}

DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep PacketId Mirror Entries"), STAT_TsRep_PacketIdMirrorEntries, STATGROUP_TsRepThread);

void FTsRepInstance::Clear()
{
	IS_IN_SAME_THREAD();
	/*for (const auto* Item : ObjDataListPendingToResolved)
	{
		delete Item;
	}
	ObjDataListPendingToResolved.Empty();*/

	ClientTsRepNetGUID()->Clear();

	// Don't Clear Global Obj Free on the Client.
	// Business logic will only AddNetType once.
	if (IsRunningDedicatedServer())
	{
		ObjFreeTsRepArchive.Clear();
		PrivateTsRepArchive.Clear();
	}

	TsRepDividedPacketManager.Clear();
	ActivePlayerObjRelevancies.Empty();
	PlayerActorComponentRevisions.Empty();
	if (IsInGameThread())
	{
		PlayerPacketIds.Empty();
		SET_DWORD_STAT(STAT_TsRep_PacketIdMirrorEntries, 0);
		TsRepObjectLookUpMap.Empty();
		SET_DWORD_STAT(STAT_TsRep_RegisteredObjectIndex, 0);
	}
}

DECLARE_CYCLE_STAT(TEXT("TsRep PacketId Mirror Apply"), STAT_TsRep_PacketIdMirrorApply, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep PacketId Mirror Applied"), STAT_TsRep_PacketIdMirrorApplied, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep PacketId Mirror Route Drops"), STAT_TsRep_PacketIdMirrorRouteDrops, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep PacketId Mirror Epoch Drops"), STAT_TsRep_PacketIdMirrorEpochDrops, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep PacketId Mirror Serial Drops"), STAT_TsRep_PacketIdMirrorSerialDrops, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep PacketId Mirror Reset Tasks"), STAT_TsRep_PacketIdMirrorResetTasks, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep PacketId Mirror Resets Applied"), STAT_TsRep_PacketIdMirrorResetsApplied, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep PacketId Mirror Retired Route Removes"), STAT_TsRep_PacketIdMirrorRetiredRouteRemoves, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep PacketId Mirror Reset Stale Drops"), STAT_TsRep_PacketIdMirrorResetStaleDrops, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRep PacketId Mirror Read Stale Drops"), STAT_TsRep_PacketIdMirrorReadStaleDrops, STATGROUP_TsRepThread);

namespace
{
	TAtomic<uint64> GPacketIdMirrorSerial{0};
	TAtomic<uint64> GPacketIdMirrorEpoch{1};
}

uint64 FTsRepPacketIdMirror::AllocateSerial()
{
	uint64 Serial = GPacketIdMirrorSerial.IncrementExchange() + 1;
	if (Serial == 0)
	{
		Serial = GPacketIdMirrorSerial.IncrementExchange() + 1;
	}
	return Serial;
}

uint64 FTsRepPacketIdMirror::GetEpoch()
{
	return GPacketIdMirrorEpoch.Load();
}

void FTsRepPacketIdMirror::InvalidateEpoch()
{
	uint64 Epoch = GPacketIdMirrorEpoch.IncrementExchange() + 1;
	if (Epoch == 0)
	{
		GPacketIdMirrorEpoch.IncrementExchange();
	}
}

ETsRepPacketIdMirrorDecision FTsRepPacketIdMirror::ClassifyUpdate(
	const FTsRepPacketIdMirrorUpdate* InExisting,
	const FTsRepPacketIdMirrorUpdate& InUpdate,
	const uint64 InCurrentEpoch,
	const bool bInRouteActive)
{
	if (InUpdate.Epoch != InCurrentEpoch)
	{
		return ETsRepPacketIdMirrorDecision::EpochStale;
	}
	if (InUpdate.PlayerUniqueId == REPLAY_CLIENT_UNIQUE_ID ||
		InUpdate.EndpointGeneration == 0 || InUpdate.PrimarySessionToken == 0 ||
		!bInRouteActive)
	{
		return ETsRepPacketIdMirrorDecision::RouteStale;
	}

	const FTsRepPacketIdMirrorUpdate* CurrentExisting =
		InExisting && InExisting->Epoch == InCurrentEpoch ? InExisting : nullptr;
	if (CurrentExisting &&
		CurrentExisting->EndpointGeneration == InUpdate.EndpointGeneration &&
		CurrentExisting->PrimarySessionToken == InUpdate.PrimarySessionToken &&
		CurrentExisting->Serial >= InUpdate.Serial)
	{
		return ETsRepPacketIdMirrorDecision::SerialStale;
	}
	return ETsRepPacketIdMirrorDecision::Apply;
}

ETsRepPacketIdMirrorDecision FTsRepPacketIdMirror::ClassifyReset(
	const FTsRepPacketIdMirrorUpdate* InExisting,
	const FTsRepPacketIdMirrorUpdate& InReset,
	const uint64 InCurrentEpoch,
	const bool bInRouteActive)
{
	if (InReset.Epoch != InCurrentEpoch)
	{
		return ETsRepPacketIdMirrorDecision::EpochStale;
	}
	if (InReset.PlayerUniqueId == REPLAY_CLIENT_UNIQUE_ID ||
		InReset.EndpointGeneration == 0 || InReset.PrimarySessionToken == 0)
	{
		return ETsRepPacketIdMirrorDecision::RouteStale;
	}

	const FTsRepPacketIdMirrorUpdate* CurrentExisting =
		InExisting && InExisting->Epoch == InCurrentEpoch ? InExisting : nullptr;
	const bool bSameRoute = CurrentExisting &&
		CurrentExisting->EndpointGeneration == InReset.EndpointGeneration &&
		CurrentExisting->PrimarySessionToken == InReset.PrimarySessionToken;
	if (bSameRoute)
	{
		// Once this exact route is retired, every delayed publish is rejected by the route check.
		// Let its reset remove the mirror even if a newer publish task happened to run first;
		// retaining that newer entry would leak one diagnostic record per disconnected player.
		if (!bInRouteActive)
		{
			return ETsRepPacketIdMirrorDecision::Apply;
		}
		return CurrentExisting->Serial >= InReset.Serial
			? ETsRepPacketIdMirrorDecision::SerialStale
			: ETsRepPacketIdMirrorDecision::Apply;
	}
	if (!bInRouteActive)
	{
		return ETsRepPacketIdMirrorDecision::RouteStale;
	}
	if (CurrentExisting && CurrentExisting->Serial >= InReset.Serial)
	{
		return ETsRepPacketIdMirrorDecision::SerialStale;
	}
	return ETsRepPacketIdMirrorDecision::Apply;
}

bool FTsRepPacketIdMirror::IsReadable(
	const FTsRepPacketIdMirrorUpdate& InUpdate,
	const uint64 InCurrentEpoch,
	const bool bInRouteActive)
{
	return InUpdate.Epoch == InCurrentEpoch &&
		InUpdate.PlayerUniqueId != REPLAY_CLIENT_UNIQUE_ID &&
		InUpdate.EndpointGeneration != 0 && InUpdate.PrimarySessionToken != 0 &&
		bInRouteActive;
}

void FTsRepInstance::ResetPacketId(const uint64 InPlayerUniqueId)
{
	check(!IsInGameThread());
	IS_IN_SAME_THREAD();
	FServerBroadcastClientsData& BroadcastClients = FServerBroadcastClientsData::Get();
	// Capture route identity before resetting the authoritative entry. It lets the game-thread
	// mirror distinguish an old endpoint's delayed reset from a newly connected replacement.
	const uint64 EndpointGeneration = BroadcastClients.GetEndpointGeneration(InPlayerUniqueId);
	const uint64 PrimarySessionToken = BroadcastClients.GetPrimarySessionToken(InPlayerUniqueId);
	BroadcastClients.ResetPacketId(InPlayerUniqueId);
	if (InPlayerUniqueId != REPLAY_CLIENT_UNIQUE_ID &&
		EndpointGeneration != 0 && PrimarySessionToken != 0)
	{
		const uint64 Serial = FTsRepPacketIdMirror::AllocateSerial();
		const uint64 Epoch = FTsRepPacketIdMirror::GetEpoch();
		INC_DWORD_STAT(STAT_TsRep_PacketIdMirrorResetTasks);
		AsyncTask(ENamedThreads::GameThread,
			[InPlayerUniqueId, EndpointGeneration, PrimarySessionToken, Serial, Epoch]()
			{
				FTsRep::Instance().ResetPacketIdInGameThread(
					InPlayerUniqueId, EndpointGeneration, PrimarySessionToken, Serial, Epoch);
			});
	}
	FString Ip;
	uint16 Port;
	FTsRepUtils::GetIPAndPortFromUniqueNumber(InPlayerUniqueId, Ip, Port);
	UE_LOG(LogTsRepThread, Warning, TEXT("!!! BunchPacketId for %llu(%s:%u) Reset."), InPlayerUniqueId, *Ip, Port);
}

void FTsRepInstance::ResetPacketIdInGameThread(
	const PLAYER_UNIQUE_TYPE InPlayerUniqueId,
	const uint64 InEndpointGeneration,
	const uint64 InPrimarySessionToken,
	const uint64 InSerial,
	const uint64 InEpoch)
{
	check(IsInGameThread());
	const uint64 CurrentEpoch = FTsRepPacketIdMirror::GetEpoch();
	FTsRepPacketIdMirrorUpdate* Existing = PlayerPacketIds.Find(InPlayerUniqueId);
	const bool bCanQueryRoute = InEpoch == CurrentEpoch &&
		InPlayerUniqueId != REPLAY_CLIENT_UNIQUE_ID &&
		InEndpointGeneration != 0 && InPrimarySessionToken != 0;
	const bool bRouteActive = bCanQueryRoute &&
		FTsRep::Cache().IsEndpointRouteActive(
			InPlayerUniqueId, InEndpointGeneration, InPrimarySessionToken);

	FTsRepPacketIdMirrorUpdate ResetUpdate;
	ResetUpdate.PlayerUniqueId = InPlayerUniqueId;
	ResetUpdate.PacketId = 0;
	ResetUpdate.EndpointGeneration = InEndpointGeneration;
	ResetUpdate.PrimarySessionToken = InPrimarySessionToken;
	ResetUpdate.Serial = InSerial;
	ResetUpdate.Epoch = InEpoch;
	if (FTsRepPacketIdMirror::ClassifyReset(
			Existing, ResetUpdate, CurrentEpoch, bRouteActive) !=
		ETsRepPacketIdMirrorDecision::Apply)
	{
		// In particular, an old-route reset must never erase a newer route's mirror.
		INC_DWORD_STAT(STAT_TsRep_PacketIdMirrorResetStaleDrops);
		return;
	}

	if (FTsRepPacketIdMirror::ShouldRetainResetTombstone(bRouteActive))
	{
		// An active route needs a serial-bearing zero tombstone. If an older batch task is delivered
		// after this reset, the serial check cannot let it resurrect the old packet id.
		PlayerPacketIds.FindOrAdd(InPlayerUniqueId) = ResetUpdate;
	}
	else
	{
		// A retired route rejects every delayed publish through the route-identity check, so retaining
		// one tombstone per disconnected player would only make this diagnostic mirror grow forever.
		PlayerPacketIds.Remove(InPlayerUniqueId);
		INC_DWORD_STAT(STAT_TsRep_PacketIdMirrorRetiredRouteRemoves);
	}
	SET_DWORD_STAT(STAT_TsRep_PacketIdMirrorEntries, PlayerPacketIds.Num());
	INC_DWORD_STAT(STAT_TsRep_PacketIdMirrorResetsApplied);
}

uint16 FTsRepInstance::GetPacketId(const uint64 InPlayerUniqueId)
{
	//check(!IsInGameThread());
	//IS_IN_SAME_THREAD();
	// return DoGetPacketId(InPlayerUniqueId);
	if (!IsInGameThread())
	{
		return FServerBroadcastClientsData::Get().GetPacketId(InPlayerUniqueId);
	}
	else
	{
		if (FTsRepPacketIdMirrorUpdate* Mirror = PlayerPacketIds.Find(InPlayerUniqueId))
		{
			const uint64 CurrentEpoch = FTsRepPacketIdMirror::GetEpoch();
			const bool bCanQueryRoute = Mirror->Epoch == CurrentEpoch &&
				InPlayerUniqueId != REPLAY_CLIENT_UNIQUE_ID &&
				Mirror->EndpointGeneration != 0 && Mirror->PrimarySessionToken != 0;
			const bool bRouteActive = bCanQueryRoute &&
				FTsRep::Cache().IsEndpointRouteActive(
					InPlayerUniqueId, Mirror->EndpointGeneration, Mirror->PrimarySessionToken);
			if (FTsRepPacketIdMirror::IsReadable(*Mirror, CurrentEpoch, bRouteActive))
			{
				return Mirror->PacketId;
			}
			PlayerPacketIds.Remove(InPlayerUniqueId);
			SET_DWORD_STAT(STAT_TsRep_PacketIdMirrorEntries, PlayerPacketIds.Num());
			INC_DWORD_STAT(STAT_TsRep_PacketIdMirrorReadStaleDrops);
		}
	}
	return 0;
}

uint16 FTsRepInstance::GeneratePacketId(const uint64 InPlayerUniqueId)
{
	check(!IsInGameThread());
	IS_IN_SAME_THREAD();
	return FServerBroadcastClientsData::Get().GeneratePacketId(InPlayerUniqueId);
}

void FTsRepInstance::ApplyPacketIdMirrorBatchInGameThread(
	TArray<FTsRepPacketIdMirrorUpdate>&& InUpdates)
{
	check(IsInGameThread());
	SCOPE_CYCLE_COUNTER(STAT_TsRep_PacketIdMirrorApply);

	int32 AppliedCount = 0;
	int32 RouteDropCount = 0;
	int32 EpochDropCount = 0;
	int32 SerialDropCount = 0;
	const uint64 CurrentEpoch = FTsRepPacketIdMirror::GetEpoch();
	for (FTsRepPacketIdMirrorUpdate& Update : InUpdates)
	{
		FTsRepPacketIdMirrorUpdate* Existing = PlayerPacketIds.Find(Update.PlayerUniqueId);
		const bool bCanQueryRoute = Update.Epoch == CurrentEpoch &&
			Update.PlayerUniqueId != REPLAY_CLIENT_UNIQUE_ID &&
			Update.EndpointGeneration != 0 && Update.PrimarySessionToken != 0;
		const bool bRouteActive = bCanQueryRoute &&
			FTsRep::Cache().IsEndpointRouteActive(
				Update.PlayerUniqueId, Update.EndpointGeneration, Update.PrimarySessionToken);
		switch (FTsRepPacketIdMirror::ClassifyUpdate(
			Existing, Update, CurrentEpoch, bRouteActive))
		{
		case ETsRepPacketIdMirrorDecision::EpochStale:
			++EpochDropCount;
			continue;
		case ETsRepPacketIdMirrorDecision::RouteStale:
			++RouteDropCount;
			continue;
		case ETsRepPacketIdMirrorDecision::SerialStale:
			++SerialDropCount;
			continue;
		case ETsRepPacketIdMirrorDecision::Apply:
			break;
		}

		PlayerPacketIds.FindOrAdd(Update.PlayerUniqueId) = MoveTemp(Update);
		++AppliedCount;
	}

	INC_DWORD_STAT_BY(STAT_TsRep_PacketIdMirrorApplied, AppliedCount);
	INC_DWORD_STAT_BY(STAT_TsRep_PacketIdMirrorRouteDrops, RouteDropCount);
	INC_DWORD_STAT_BY(STAT_TsRep_PacketIdMirrorEpochDrops, EpochDropCount);
	INC_DWORD_STAT_BY(STAT_TsRep_PacketIdMirrorSerialDrops, SerialDropCount);
	SET_DWORD_STAT(STAT_TsRep_PacketIdMirrorEntries, PlayerPacketIds.Num());
}

void FTsRepInstance::RequestDividedPacketIdReset(const uint64 InPlayerUniqueId)
{
	FScopeLock Lock(&DividedPacketIdResetLock);
	PendingDividedPacketIdResets.Add(InPlayerUniqueId);
}

void FTsRepInstance::CancelDividedPacketIdReset(const uint64 InPlayerUniqueId)
{
	FScopeLock Lock(&DividedPacketIdResetLock);
	PendingDividedPacketIdResets.Remove(InPlayerUniqueId);
}

uint16 FTsRepInstance::GenerateDividedPacketId(const uint64 InPlayerUniqueId)
{
	check(!IsInGameThread());
	IS_IN_SAME_THREAD();
	{
		FScopeLock Lock(&DividedPacketIdResetLock);
		if (PendingDividedPacketIdResets.Remove(InPlayerUniqueId) > 0)
		{
			PlayerDividedPacketIds.Remove(InPlayerUniqueId);
			UE_LOG(LogTsRepThread, Warning,
				TEXT("[Reliability][Server][Divided] PlayerDividedPacketIds watermark for Player[%llu] reset (mirrors client CachedLastDividedPacketID reset on Hello)."),
				InPlayerUniqueId);
		}
	}
	uint16 CurrentDividedPacketId = PlayerDividedPacketIds.Contains(InPlayerUniqueId) ? PlayerDividedPacketIds[InPlayerUniqueId] : 0;
	if (CurrentDividedPacketId + 1 >= TNumericLimits<uint16>::Max())
	{
		// PacketID Overdue, Reset.
		CurrentDividedPacketId = 0;
	}
	return PlayerDividedPacketIds.FindOrAdd(InPlayerUniqueId) = CurrentDividedPacketId + 1;
}

//uint16 FTsRepInstance::GetPacketIdInGameThread(PLAYER_UNIQUE_TYPE InPlayerUniqueId)
//{
//	check(IsInGameThread());
//	IS_IN_SAME_THREAD();
//	return 0;// DoGetPacketId(InPlayerUniqueId);
//}

FTsRepInstance::~FTsRepInstance()
{
}

namespace
{
	bool IsClientPayloadGenerationCurrent(
		const uint32 ExpectedClientSessionGeneration,
		const bool bReplay)
	{
		if (!FTsRep::IsValid())
		{
			return false;
		}
		FTsRepRunnable* MainRunnable = FTsRep::Thread()[ERepFun_Main];
		if (!MainRunnable)
		{
			return false;
		}
		return MainRunnable->IsDeferredClientPayloadGenerationCurrent(
			bReplay, ExpectedClientSessionGeneration);
	}
}

//uint16 FTsRepInstance::DoGetPacketId(PLAYER_UNIQUE_TYPE InPlayerUniqueId)
//{
//	//check(!IsInGameThread());
//	IS_IN_SAME_THREAD();
//	if (PlayerPacketIds.Contains(InPlayerUniqueId))
//	{
//		return PlayerPacketIds[InPlayerUniqueId];
//	}
//	return 0;
//}

bool FTsRepInstance::ClientExecReceivedObjSpecificData(EServerRawDataType RawDataType, const uint16 InPacketID, TArray<uint8> InBuffer, const int32 RawDataSize, const uint16 FromDSPort, const FNetworkGUID& ActorGUID, int32 InTryCount, const FString& DebugInfo, const uint32 ExpectedClientSessionGeneration, const bool bReplay, FString* OutResolvedObjName, const uint64 ExpectedWireSessionId)
{
	check(IsInGameThread());
	IS_IN_SAME_THREAD();
	if (!IsClientPayloadGenerationCurrent(ExpectedClientSessionGeneration, bReplay))
	{
		FTsRepRunnable* GenerationRunnable = FTsRep::Thread()[ERepFun_Main];
		UE_LOG(LogTsRepThread, Warning,
			TEXT("[ReliableTrace][Client] Dropped object payload before generation admission. NetGUID[%llu] PacketId[%u] DSPort[%u] ExpectedGeneration[%u] CurrentGeneration[%u] ExpectedWireSession[%llu] ActiveWireSession[%llu] Replay[%s] Try[%d]."),
			ActorGUID.ObjectId, InPacketID, FromDSPort,
			ExpectedClientSessionGeneration,
			GenerationRunnable ? GenerationRunnable->GetClientSessionGeneration() : 0,
			ExpectedWireSessionId,
			GenerationRunnable ? GenerationRunnable->GetActiveWireSessionId() : 0,
			bReplay ? TEXT("true") : TEXT("false"), InTryCount);
		return false;
	}
	bool bRet = false;
	ETsRepApplyOutcome ApplyOutcome = ETsRepApplyOutcome::NothingApplied;
	TsRepWireCompat::ESchemaEnvelopeResult SchemaResult =
		TsRepWireCompat::ESchemaEnvelopeResult::Valid;
	uint32 SchemaEnvelopeFailureCount = 0;
	bool bLocalSchemaFinalizedForFailure = true;
	UObject* InObj = nullptr;
	EClientExecReceivedError ErrorCode = EClientExecReceivedError::None;
	FString ResendRequestReason;
	if (GIsObjSpecifyBufferDebugEnabled && InPacketID > 0)
	{
		UE_LOG(LogTsRepThread, Log, TEXT("%s Handling Obj Specific Data of PacketId[%d].%s"),
			ANSI_TO_TCHAR(__FUNCTION__),
			InPacketID,
			*DebugInfo);
	}
	if (FTsRep::IsValid() && FTsRep::Cache().NetDriver)
	{
		if (InObj = FTsRep::Cache().NetDriver->GetObject(ActorGUID.ObjectId); FromDSPort == 0 && InObj)
		{
			// Guard: object may be pending GC (destroyed but not yet collected) — its UClass* could be null.
			if (!::IsValid(InObj))
			{
				UE_LOG(LogTsRepThread, Warning, TEXT("%s Skipping packet for destroyed/GC-pending object [%s, NetGUID: %llu]. PacketID[%d]."),
					ANSI_TO_TCHAR(__FUNCTION__), *InObj->GetName(), ActorGUID.ObjectId, InPacketID);
				return false;
			}
			// FromDSPort == 0 Means it's Local Dedicated Server (Not Universal Replication).
#if UE_EDITOR
			ClientTsRepNetGUID()->Check(FromDSPort, ActorGUID, InObj);
#endif
			ClientTsRepNetGUID()->CacheNetGUID(FromDSPort, ActorGUID, InObj);
			// Surface the resolved object name for the client bandwidth profiler. Written while
			// InObj is guaranteed valid, before any later branch can null it.
			if (OutResolvedObjName)
			{
				*OutResolvedObjName = InObj->GetName();
			}
		}
		// FromDSPort == 0 is the local DS: the engine GuidCache above is authoritative for it, so a
		// failed lookup there must fall through to NetGUIDNotCached (resend/retry), NOT to the TsRep
		// cache. The TsRep map is keyed only by (DSPort, GUID) and the local DS reuses the same low
		// GUID values every session, so consulting it here could hand back an object from a previous
		// connection and deserialize the new session's payload with the wrong property layout.
		// The cached branch exists for universal replication (FromDSPort > 0), where objects are
		// spawned by TsRep itself and never appear in the engine GuidCache.
		else if (const auto ObjCached = FromDSPort > 0 ? ClientTsRepNetGUID()->GetObjectFromNetGUID(FromDSPort, ActorGUID) : nullptr)
		{
			// Here we try to find Object that from Other Dedicated Server.
			// Guard: object may be pending GC — its UClass* could be null.
			if (!::IsValid(ObjCached))
			{
				UE_LOG(LogTsRepThread, Warning, TEXT("%s Skipping packet for destroyed/GC-pending Universal object [NetGUID: %llu, DSPort: %d]. PacketID[%d]."),
					ANSI_TO_TCHAR(__FUNCTION__), ActorGUID.ObjectId, FromDSPort, InPacketID);
				return false;
			}
			InObj = ObjCached;
			// Surface the resolved object name before the relevancy check below may null InObj.
			if (OutResolvedObjName)
			{
				*OutResolvedObjName = InObj->GetName();
			}
			UE_LOG(LogTsRepThread, Log, TEXT("Found Object from Dedicated Server[%d] with GUID[%s] for Object[%s] PacketId[%d]."),
				FromDSPort,
				*ActorGUID.ToString(),
				InObj ? *InObj->GetName() : TEXT("nullptr"),
				InPacketID);
			// Check if this Object beyond relevancy.
			const auto LocalPlayerController = InObj->GetWorld()->GetFirstPlayerController();
			if (const AActor* InActor = Cast<AActor>(InObj);
				InActor && LocalPlayerController && LocalPlayerController->GetViewTarget() &&
				!FTsRepUtils::IsUniversalRelevancy(InActor->GetActorLocation(), LocalPlayerController->GetViewTarget()->GetActorLocation()))
			{
				// Beyond Relevancy,
				// Just remove it.
				if (FTsRepRunnable* MainRunnable = FTsRep::Thread()[ERepFun_Main])
				{
					ClientTsRepNetGUID()->RemoveForSession(
						FromDSPort, ActorGUID, ExpectedClientSessionGeneration,
						MainRunnable->GetActiveWireSessionId(), bReplay);
				}
				// Do not need to serialize it.
				InObj = nullptr;
			}
		}
		else
		{
			// InObj may still hold whatever GuidCache returned for this GUID value: for FromDSPort > 0
			// that is a LOCAL object that happens to share the remote GUID number, which must never be
			// used as the target. Drop it so the caller takes the retry/resend path.
			InObj = nullptr;
			ErrorCode = EClientExecReceivedError::NetGUIDNotCached;
		}
	}
	else
	{
		ErrorCode = EClientExecReceivedError::NetDriverInvalid;
	}
	const auto Interface = Cast<ITsRepExecObject>(InObj);
	if (Interface)
	{
		const UActorComponent* ActorComponent = Cast<UActorComponent>(InObj);
		const AActor* Actor = Cast<AActor>(InObj);
		if (TsRepClientObjectReadiness::IsReadyForApply(InObj) &&
			Interface->IsPropertyFinishRegistered() && Interface->GetTsRepArchive())
		{
			if (FTsRepArchive* ClassTsRepArchive = FTsRep::Cache().GetTsRepArchive(InObj->GetClass()))
			{
				// Check if it's identical.
				if (*Interface->GetTsRepArchive() != *ClassTsRepArchive)
				{
					auto BuildArchiveDebugSummary = [](FTsRepArchive* InArchive) -> FString
					{
						if (!InArchive)
						{
							return TEXT("<null archive>");
						}

						TArray<FTsRepPropertySimpleInfo> Properties;
						InArchive->GetPropertiesMapCopy(Properties);

						FString Summary = FString::Printf(TEXT("Count=%d, Hash=%s"),
							InArchive->GetPropertiesCount(),
							*InArchive->CalculatePropertiesHash());
						for (int32 Index = 0; Index < Properties.Num(); ++Index)
						{
							const FTsRepPropertySimpleInfo& Info = Properties[Index];
							Summary += FString::Printf(TEXT("\n  [%d] Key=%s, Type=%s, Reliable=%s"),
								Index,
								*Info.Key,
								*UEnum::GetValueAsString(Info.Type),
								*UEnum::GetValueAsString(Info.ReliableType));
						}
						return Summary;
					};

					auto BuildDiffSummary = [](FTsRepArchive* InObjArchive, FTsRepArchive* InClassArchive) -> FString
					{
						if (!InObjArchive || !InClassArchive)
						{
							return TEXT("<diff unavailable>");
						}

						TArray<FTsRepPropertySimpleInfo> ObjProperties;
						TArray<FTsRepPropertySimpleInfo> ClassProperties;
						InObjArchive->GetPropertiesMapCopy(ObjProperties);
						InClassArchive->GetPropertiesMapCopy(ClassProperties);

						TSet<FString> ObjKeys;
						TSet<FString> ClassKeys;
						for (const FTsRepPropertySimpleInfo& Info : ObjProperties)
						{
							ObjKeys.Add(Info.Key);
						}
						for (const FTsRepPropertySimpleInfo& Info : ClassProperties)
						{
							ClassKeys.Add(Info.Key);
						}

						TArray<FString> OnlyInObj;
						TArray<FString> OnlyInClass;
						for (const FString& Key : ObjKeys)
						{
							if (!ClassKeys.Contains(Key))
							{
								OnlyInObj.Add(Key);
							}
						}
						for (const FString& Key : ClassKeys)
						{
							if (!ObjKeys.Contains(Key))
							{
								OnlyInClass.Add(Key);
							}
						}

						OnlyInObj.Sort();
						OnlyInClass.Sort();

						const FString ObjOnly = OnlyInObj.Num() > 0 ? FString::Join(OnlyInObj, TEXT(", ")) : TEXT("<none>");
						const FString ClassOnly = OnlyInClass.Num() > 0 ? FString::Join(OnlyInClass, TEXT(", ")) : TEXT("<none>");
						return FString::Printf(TEXT("OnlyInObj=[%s], OnlyInClass=[%s]"), *ObjOnly, *ClassOnly);
					};

					FTsRepArchive* ObjTsRepArchive = Interface->GetTsRepArchive();
					UE_LOG(LogTsRepThread, Warning, TEXT("Obj[%s, %llu] TsRepArchive different from Class Archive(Old: %d, New: %d). Copying from Class Archive. PacketId [%d]."),
						*(Actor ? Actor->GetName() : (ActorComponent ? ActorComponent->GetName() : TEXT(""))),
						ActorGUID.ObjectId,
						ObjTsRepArchive->GetPropertiesCount(),
						ClassTsRepArchive->GetPropertiesCount(),
						InPacketID);
					UE_LOG(LogTsRepThread, Warning, TEXT("Obj[%s, %llu] TsRepArchive mismatch details. PacketId [%d]. %s\nObjArchive:\n%s\nClassArchive:\n%s"),
						*(Actor ? Actor->GetName() : (ActorComponent ? ActorComponent->GetName() : TEXT(""))),
						ActorGUID.ObjectId,
						InPacketID,
						*BuildDiffSummary(ObjTsRepArchive, ClassTsRepArchive),
						*BuildArchiveDebugSummary(ObjTsRepArchive),
						*BuildArchiveDebugSummary(ClassTsRepArchive));
					// Copy from Class Archive.
					ObjTsRepArchive->CopyFrom(*ClassTsRepArchive);
				}
			}
			FTsRepArchive* ObjArchiveForDecode = Interface->GetTsRepArchive();
			TsRepWireCompat::FSchemaEnvelopeView SchemaView;
			SchemaResult = ObjArchiveForDecode
				? TsRepWireCompat::ValidateSchemaEnvelope(
					*ObjArchiveForDecode, InBuffer.GetData(), RawDataSize, SchemaView)
				: TsRepWireCompat::ESchemaEnvelopeResult::Malformed;
			FString OutDebugInfo;
			if (SchemaResult != TsRepWireCompat::ESchemaEnvelopeResult::Valid)
			{
				bLocalSchemaFinalizedForFailure = ObjArchiveForDecode &&
					TsRepWireCompat::IsLocalSchemaFinalizedForEnvelopeFailure(
						*ObjArchiveForDecode, SchemaView);
				SchemaEnvelopeFailureCount = bLocalSchemaFinalizedForFailure
					? ObjArchiveForDecode->IncrementWireSchemaEnvelopeFailureCount()
					: 0;
				if (!bLocalSchemaFinalizedForFailure && ObjArchiveForDecode)
				{
					ObjArchiveForDecode->ResetWireSchemaEnvelopeFailureCount();
				}
				ApplyOutcome = bLocalSchemaFinalizedForFailure
					? ETsRepApplyOutcome::DecodeFailed
					: ETsRepApplyOutcome::NothingApplied;
				ErrorCode = EClientExecReceivedError::SerializationFailed;
				ResendRequestReason = SchemaResult == TsRepWireCompat::ESchemaEnvelopeResult::Mismatch
					? TEXT("SchemaEnvelopeMismatch") : TEXT("MalformedSchemaEnvelope");
				UE_LOG(LogTsRepThread, Warning,
					TEXT("Dropped object payload before decode: mandatory schema envelope %s. Object[%s] NetGUID[%llu] PacketID[%u] Attempt[%d/%d] Remote[Version=%u Count=%u Fingerprint=0x%016llX] Local[Count=%d Fingerprint=0x%016llX]."),
					SchemaResult == TsRepWireCompat::ESchemaEnvelopeResult::Mismatch
						? TEXT("does not match") : TEXT("is malformed"),
					*InObj->GetName(), ActorGUID.ObjectId, InPacketID,
					InTryCount + 1, TsRepWireCompat::DecodeFailureKickTryCount + 1,
					SchemaView.FormatVersion, SchemaView.PropertyCount,
					SchemaView.Fingerprint,
					ObjArchiveForDecode ? ObjArchiveForDecode->GetPropertiesCount() : 0,
					ObjArchiveForDecode ? ObjArchiveForDecode->GetWireSchemaFingerprint() : 0);
			}
			else
			{
				FTsRepRunnable* MainRunnable = FTsRep::Thread()[ERepFun_Main];
				if (!MainRunnable)
				{
					return false;
				}
				// Validate under the endpoint epoch lock, but never hold that lock while applying
				// properties: SerializeDataToObject can invoke arbitrary gameplay delegates, and a
				// delegate may synchronously stop the rep worker. Teardown needs the same lock.
				{
					FScopeLock HandshakeLock(&MainRunnable->ClientEndpointHandshakeMutex);
					if (!TsRepWireCompat::IsDeferredClientPayloadGenerationAccepted(
							bReplay,
							ExpectedClientSessionGeneration,
							MainRunnable->ClientSessionGeneration.Load(),
							MainRunnable->ActiveWireSessionId.Load()))
					{
						return false;
					}
				}
				bRet = ObjArchiveForDecode->SerializeDataToObject(
					const_cast<uint8*>(SchemaView.Payload),
					static_cast<uint32>(SchemaView.PayloadBytes),
					InObj,
					OutDebugInfo,
					GClientBandwidthProfileEnabled,
					&ApplyOutcome);
			}
			if (bRet)
			{
				// Client-side bandwidth capture: record this received obj-specific data with the
				// resolved UObject name. DataSize is the serialized property payload for this object
				// (InBuffer.Num()), which is what "this data is" actually consumed. Gated by the CVar;
				// Add is mutex-protected because it runs on the game thread while the rep thread drains
				// the same buffer. Recorded regardless of resolution success — a failed resolve still
				// carries the NetGUID, so the dashboard can show which actor failed to apply.
				if (GClientBandwidthProfileEnabled)
				{
					// Runs on the game thread (obj-data dispatch), so it is safe to walk the actor
					// ownership chain to classify this object relative to the local player.
					const uint8 OwnerType = FTsRepUtils::GetClientRecordOwnerType(InObj);
					FTsRep::Thread()[ERepFun_Main]->ClientBandwidthProfileData.Add(
						RawDataType, static_cast<uint32>(InBuffer.Num()), FromDSPort,
						ActorGUID.ObjectId, InPacketID, OwnerType, InObj->GetName(), OutDebugInfo);
				}
			}
			else
			{
				ErrorCode = EClientExecReceivedError::SerializationFailed;
				const FNetworkGUID CachedNetGUID = ClientTsRepNetGUID()->GetNetGUIDFromObject(FromDSPort, InObj);
				FTsRepArchive* ObjArchive = Interface->GetTsRepArchive();
				const TCHAR* ErrorCodeStr = [](const EClientExecReceivedError InErrorCode) -> const TCHAR*
				{
					switch (InErrorCode)
					{
					case EClientExecReceivedError::None:
						return TEXT("None");
					case EClientExecReceivedError::NetDriverInvalid:
						return TEXT("NetDriverInvalid");
					case EClientExecReceivedError::ObjNotReady:
						return TEXT("ObjNotReady");
					case EClientExecReceivedError::NetGUIDNotCached:
						return TEXT("NetGUIDNotCached");
					case EClientExecReceivedError::ObjNotFound:
						return TEXT("ObjNotFound");
					case EClientExecReceivedError::SerializationFailed:
						return TEXT("SerializationFailed");
					default:
						return TEXT("Unknown");
					}
				}(ErrorCode);

				FString FailureCause = TEXT("Unknown");
				if (SchemaResult == TsRepWireCompat::ESchemaEnvelopeResult::Malformed)
				{
					FailureCause = TEXT("MalformedSchemaEnvelope");
				}
				else if (SchemaResult == TsRepWireCompat::ESchemaEnvelopeResult::Mismatch)
				{
					FailureCause = TEXT("SchemaEnvelopeMismatch");
				}
				else if (RawDataSize <= 0)
				{
					FailureCause = TEXT("RawDataSizeIsZeroOrNegative");
				}
				else if (!ObjArchive)
				{
					FailureCause = TEXT("TsRepArchiveIsNull");
				}
				else if (ObjArchive->GetPropertiesCount() <= 0)
				{
					FailureCause = TEXT("TsRepArchiveHasNoProperties");
				}
				else if (InBuffer.Num() < RawDataSize)
				{
					FailureCause = TEXT("RawDataSizeExceedsBufferNum");
				}
				else if (ApplyOutcome == ETsRepApplyOutcome::NothingApplied)
				{
					FailureCause = TEXT("NoPropertyApplied_TemporaryDependencyOrNoDelta");
				}
				else
				{
					FailureCause = TEXT("SerializeReturnedFalse_NoPropertyApplied_ProtocolMismatchOrCorruptedPayload");
				}

				const UObject* OuterObject = InObj ? InObj->GetOuter() : nullptr;
				const AActor* OwnerActor = Actor;
				if (!OwnerActor && ActorComponent)
				{
					OwnerActor = ActorComponent->GetOwner();
				}

				const int32 PreviewBytes = FMath::Clamp(RawDataSize, 0, 24);
				FString RawDataHexPreview;
				RawDataHexPreview.Reserve(PreviewBytes * 3);
				for (int32 Index = 0; Index < PreviewBytes && Index < InBuffer.Num(); ++Index)
				{
					RawDataHexPreview += FString::Printf(TEXT("%02X"), InBuffer[Index]);
					if (Index + 1 < PreviewBytes)
					{
						RawDataHexPreview += TEXT(" ");
					}
				}
				if (RawDataHexPreview.IsEmpty())
				{
					RawDataHexPreview = TEXT("<empty>");
				}
				ResendRequestReason = FailureCause;

				UE_LOG(LogTsRepThread, Error,
					TEXT("Failed to serialize object-specific payload. Cause[%s]. PacketId[%d] DSPort[%d] ErrorCode[%s]. TargetObj[Name=%s, Class=%s, Path=%s, NetGUID=%llu, CachedNetGUID=%llu, UniqueId=%u]. RelatedObj[Outer=%s, OwnerActor=%s]. Archive[Valid=%s, PropertiesCount=%d, PropertiesHash=%s]. Data[RawDataSize=%d, BufferNum=%d, HexPreview(First24B)=%s]. DebugInfo[%s]"),
					*FailureCause,
					InPacketID,
					FromDSPort,
					ErrorCodeStr,
					InObj ? *InObj->GetName() : TEXT("<null>"),
					InObj && InObj->GetClass() ? *InObj->GetClass()->GetName() : TEXT("<null>"),
					InObj ? *InObj->GetPathName() : TEXT("<null>"),
					ActorGUID.ObjectId,
					CachedNetGUID.ObjectId,
					InObj ? InObj->GetUniqueID() : 0,
					OuterObject ? *OuterObject->GetPathName() : TEXT("<null>"),
					OwnerActor ? *OwnerActor->GetPathName() : TEXT("<null>"),
					ObjArchive ? TEXT("true") : TEXT("false"),
					ObjArchive ? ObjArchive->GetPropertiesCount() : 0,
					ObjArchive ? *ObjArchive->CalculatePropertiesHash() : TEXT("<null>"),
					RawDataSize,
					InBuffer.Num(),
					*RawDataHexPreview,
					*DebugInfo);
			}
		}
		else
		{
			ErrorCode = EClientExecReceivedError::ObjNotReady;
			// BeginPlay and property registration are both transient readiness gates.
			UE_LOG(LogTsRepThread, Warning, TEXT("Deferred data for object [%s, %llu] - BeginPlay or property registration is not complete."),
				*(Actor ? Actor->GetName() : (ActorComponent ? ActorComponent->GetName() : TEXT(""))),
				ActorGUID.ObjectId);
		}
	}
	else
	{
		// Preserve NetGUIDNotCached: it is what selects mapping/property recovery below.
		if (ErrorCode == EClientExecReceivedError::None)
		{
			ErrorCode = EClientExecReceivedError::ObjNotFound;
		}
		auto ErrorMsg = FString::Printf(TEXT("Failed to serialize data for object [%llu] - Invalid Object %s."),
			ActorGUID.ObjectId,
			InObj ? *InObj->GetName() : TEXT(""));

		// Check if object exists but doesn't implement ITsRepExecObject
		if (InObj && !Interface)
		{
			// Object exists but doesn't implement the required interface - this will never work
			UE_LOG(LogTsRepThread, Error, TEXT("%s Object exists but doesn't implement ITsRepExecObject interface. Discarding packet."), *ErrorMsg);
			return false; // Don't retry this
		}

		if (ActorGUID.IsValid() && RawDataSize > 0)
		{
			if (GIsObjSpecifyBufferDebugEnabled)
			{
				UE_LOG(LogTsRepThread, Warning, TEXT("%s Trying to Fix it[PacketId:%u, NetGUID:%llu] Later..."), *ErrorMsg, InPacketID, ActorGUID.ObjectId);
			}
		}
		else
		{
			// Log Error for invalid object
			UE_LOG(LogTsRepThread, Error, TEXT("%s"), *ErrorMsg);
		}
	}
	if (bRet)
	{
		if (GIsObjSpecifyBufferDebugEnabled)
		{
			UE_LOG(LogTsRepThread, Log, TEXT("%s Serialized Obj[%llu] Data: %s, DebugInfo[%s]"),
				ANSI_TO_TCHAR(__FUNCTION__),
				ActorGUID.ObjectId,
				*InObj->GetName(),
				*DebugInfo);
		}
		else if (InTryCount > 0)
		{
			UE_LOG(LogTsRepThread, Log, TEXT("!!! Successfully %s Serialized Obj[%llu] after TryCount[%d] Data: %s, DebugInfo[%s]"),
				ANSI_TO_TCHAR(__FUNCTION__),
				ActorGUID.ObjectId,
				InTryCount,
				*InObj->GetName(),
				*DebugInfo);
		}
	}
	if (ErrorCode != EClientExecReceivedError::None)
	{
		if (GIsTsRepThreadClientDebugEnabled || GIsObjSpecifyBufferDebugEnabled)
		{
			UE_LOG(LogTsRepThread, Error, TEXT("Failed[%d] to Serialization, DataSize[%d] ActorGUID[%llu]."),
				static_cast<int32>(ErrorCode),
				RawDataSize,
				ActorGUID.ObjectId);
		}

		// Retrying the identical buffer is useful for a transient object-readiness race, but a payload
		// that has reached the decoder and failed three times is deterministic protocol corruption.
		// Stop the legacy 20-attempt loop and use the existing incompatible-server return path.
		if (ErrorCode == EClientExecReceivedError::SerializationFailed &&
			((SchemaResult != TsRepWireCompat::ESchemaEnvelopeResult::Valid &&
				TsRepWireCompat::ShouldEscalateSchemaEnvelopeFailure(
					SchemaResult,
					bLocalSchemaFinalizedForFailure,
					SchemaEnvelopeFailureCount)) ||
			 (SchemaResult == TsRepWireCompat::ESchemaEnvelopeResult::Valid &&
				TsRepWireCompat::ShouldEscalateApplyFailure(ApplyOutcome, InTryCount))))
		{
			UE_LOG(LogTsRepThread, Error,
				TEXT("Object payload failed protocol decode %d consecutive times. NetGUID[%llu] PacketID[%u]. Returning player to login."),
				InTryCount + 1, ActorGUID.ObjectId, InPacketID);
			// Replay data is session-less and cannot prove that the live server is incompatible.
			if (!bReplay)
			{
				FTsRepRunnable* ExpectedMainRunnable = FTsRep::Thread()[ERepFun_Main];
				AsyncTask(ENamedThreads::GameThread,
					[ExpectedMainRunnable, ExpectedClientSessionGeneration]()
					{
						if (!FTsRep::IsValid())
						{
							return;
						}
						FTsRepRunnable* MainRunnable = FTsRep::Thread()[ERepFun_Main];
						if (!MainRunnable || MainRunnable != ExpectedMainRunnable ||
							MainRunnable->bPlayingReplay ||
							!MainRunnable->TryCommitIncompatibleServerKick(
								ExpectedClientSessionGeneration))
						{
							return;
						}
						if (GKickOutTheClientIfDecodeFailed)
						{
							// TryCommit releases the endpoint lock before gameplay delegates can tear down TsRep.
							FTsRepUtils::ExecToGameInstance(TEXT("ClientReturnToMainMenu IncompatibleServer"));
						}
					});
			}
			return false;
		}

		const bool bShouldRequestResendByNotAck =
			ErrorCode == EClientExecReceivedError::NetGUIDNotCached ||
			(ErrorCode == EClientExecReceivedError::SerializationFailed && RawDataSize > 0 && InBuffer.Num() >= RawDataSize);
		if (bShouldRequestResendByNotAck && ActorGUID.IsValid() && ClientTsRepNetGUID()->IsNetGUIDRecentlyNotAcked(FromDSPort, ActorGUID))
		{
			const TCHAR* RequestReason = ErrorCode == EClientExecReceivedError::SerializationFailed
				? (ResendRequestReason.IsEmpty() ? TEXT("SerializationFailed") : *ResendRequestReason)
				: TEXT("NetGUIDNotCached");

			// Tell the server this GUID should be treated as not-acked, forcing server-side re-send path.
			if (const int32 BytesSent = FTsRep::Thread()[ERepFun_Main]->ClientSendMessage(
					Msg_NetGUIDNotAck,
					FTsRep::Thread()[ERepFun_Main]->ServerPort.Load(),
					FromDSPort,
					ActorGUID
				); BytesSent > 0)
			{
				UE_LOG(LogTsRepThread, Warning, TEXT("[NetGUID - Client] Sent [%d] bytes, request re-send by NotAck. Reason[%s], Client[%d], DSPort[%d], NetGUID[%llu], PacketId[%d]."),
					BytesSent,
					RequestReason,
					FTsRep::Thread()[ERepFun_Main]->ServerPort.Load(),
					FromDSPort,
					ActorGUID.ObjectId,
					InPacketID);
				// A failed send must not start the request throttle.
				ClientTsRepNetGUID()->ClientNotAcked(FromDSPort, ActorGUID);
			}
		}
		if (EnsureMsgf(ActorGUID.IsValid() && RawDataSize > 0, TEXT("RawDataSize Error[%d], InPacketID[%d], BufferSize[%d]."), RawDataSize, InPacketID, InBuffer.Num()))
		{
			// Handle Retry ObjData, Handle on GameThread.
			if (InPacketID > 0)
			{
				// NOTE: an earlier "post-travel grace window fast-fail" was removed here. Logs showed
				// the majority (~77%) of un-resolved obj-data packets after a seamless travel DO spawn
				// later (30s+) once async asset streaming completes - dropping them on a short grace
				// window discarded real property updates. The load-aware retry budget installed below
				// (ShouldAbortFunc) handles both cases correctly: it waits out the spawn lag for real
				// objects and only gives up for genuinely-stale GUIDs once async loading is idle.
				// Check if retry count exceeds the limit
				if (InTryCount >= GObjSpecificDataMaxRetryCount)
				{
					// Count this as real data loss. This branch returns before the condition task is
					// created, so it never reaches the give-up callback below where ObjDataGaveUp* is
					// normally incremented - which meant attempt-budget give-ups were absent from
					// ClientSendReliabilityReport entirely and read as zero on the server dashboard,
					// even while the client was dropping property updates on the floor.
					if (FTsRepRunnable* MainThread = FTsRep::Thread()[ERepFun_Main])
					{
						MainThread->ObjDataGaveUpUnresolvedCounter.IncrementExchange();
					}
					UE_LOG(LogTsRepThread, Error,
						TEXT("[ObjSpecificData] ⚠️ RETRY LIMIT EXCEEDED: Gave up after %d attempts. PacketID[%d], ActorGUID[%llu], DataSize[%d], FromDSPort[%d]"),
						InTryCount,
						InPacketID,
						ActorGUID.ObjectId,
						RawDataSize,
						FromDSPort);
					return false;
				}

				if (InTryCount >= GObjSpecificDataMaxRetryCount * 0.5)
				{
					UE_LOG(LogTsRepThread, Error,
						TEXT("[ObjSpecificData] ⚠️ RETRY LIMIT ALMOST EXCEEDED: Almost Gave up at %d attempts. PacketID[%d], ActorGUID[%llu], DataSize[%d], FromDSPort[%d]"),
						InTryCount,
						InPacketID,
						ActorGUID.ObjectId,
						RawDataSize,
						FromDSPort);
				}

				/*ObjDataListPendingToResolved.Add(new FClientSideObjData(
					FromDSPort,
					InPacketID,
					ActorGUID,
					InBuffer.GetData(),
					RawDataSize,
					DebugInfo));*/
				// Shared resolve timeline, captured by both the condition poll and the give-up callback,
				// so we can log which abort reason the resolve is stuck on across the full retry window
				// and dump a final snapshot when it gives up. Game-thread only; no locking needed.
				TSharedPtr<TsRepObjResolveDiag::FTimeline> ResolveTimeline = MakeShared<TsRepObjResolveDiag::FTimeline>();
				// Wall-clock start of this retry, shared with the early-abort predicate below. The retry is
				// governed by a time budget (+ async-load awareness), NOT the frame count - so the frame
				// ceiling is set very high and only acts as a final backstop. This bridges the post-travel
				// spawn lag (actor spawns gated behind async asset streaming, observed 30s+ after the data).
				const TSharedPtr<double> RetryStartSeconds = MakeShared<double>(FPlatformTime::Seconds());
				FConditionTask* ObjDataRetryTask = FTsRep::Task().AddConditionTask(
					[ActorGUID, FromDSPort, InPacketID, ResolveTimeline, ExpectedClientSessionGeneration, bReplay]()
					{
						if (!IsClientPayloadGenerationCurrent(ExpectedClientSessionGeneration, bReplay))
						{
							return false;
						}
						// Diagnostic-only: classify and log the current resolve state (transitions + heartbeat).
						// Has no effect on the resolve decision below.
						TsRepObjResolveDiag::TickTimeline(ResolveTimeline, ActorGUID, FromDSPort, InPacketID);

						if (!FTsRep::Cache().NetDriver)
						{
							return false;
						}
						// ClientAckedNetGUIDs is a reliable-property completeness marker, not an object
						// lifetime marker. ProcessObjDataAcknowledgement clears it as soon as any required
						// property is missing, including the normal partial-snapshot case. Waiting for it here
						// therefore deadlocks the retry: the queued full snapshot is the operation that would
						// restore the marker. Object lifetime is guarded by the generation admission below,
						// the live GUID lookup, IsValid, and the BeginPlay/property-registration gates.
						auto Obj = FromDSPort == 0
							? FTsRep::Cache().NetDriver->GetObject(ActorGUID.ObjectId)
							: FTsRep::Instance().ClientTsRepNetGUID()->GetObjectFromNetGUID(FromDSPort, ActorGUID);
						// Resolution alone is insufficient: applying before BeginPlay fails and recursively
						// consumes the retry-attempt budget. Wait for the exact lifecycle gate used by the
						// serialization path above.
						ITsRepExecObject* ResolvedInterface = Cast<ITsRepExecObject>(Obj);
						return TsRepClientObjectReadiness::IsReadyForObjSpecificRetry(
							Obj, ResolvedInterface && ResolvedInterface->IsPropertyFinishRegistered());
					}
					,
					[RawDataType, InPacketID, RawDataSize, FromDSPort, ActorGUID, InTryCount, DebugInfo, RetryStartSeconds, ExpectedClientSessionGeneration, bReplay, ExpectedWireSessionId, Buffer = MoveTemp(InBuffer)]()
					{
						if (!IsClientPayloadGenerationCurrent(ExpectedClientSessionGeneration, bReplay))
						{
							return;
						}
						// The condition was met (object resolved). Record that this packet resolved only
						// after waiting (the load-aware retry bridged the post-travel spawn lag), plus the
						// wait time, for the closed-loop metric. This ExecuteFunc only runs on the retry
						// path, so reaching here always means at least one poll cycle elapsed.
						if (FTsRepRunnable* MainThread = FTsRep::Thread()[ERepFun_Main])
						{
							MainThread->ObjDataResolvedAfterWaitCounter.IncrementExchange();
							const uint64 WaitMs = static_cast<uint64>((FPlatformTime::Seconds() - *RetryStartSeconds) * 1000.0);
							// Monotonic max-store (game thread is the only writer of the max, rep thread only reads).
							if (WaitMs > MainThread->ObjDataMaxResolveWaitMsAtomic.Load())
							{
								MainThread->ObjDataMaxResolveWaitMsAtomic.Store(WaitMs);
							}
						}
						FTsRep::Instance().ClientExecReceivedObjSpecificData(
							RawDataType, InPacketID, Buffer, RawDataSize, FromDSPort, ActorGUID,
							InTryCount + 1, DebugInfo, ExpectedClientSessionGeneration, bReplay, nullptr, ExpectedWireSessionId);
					},
					[InPacketID, ActorGUID, RawDataSize, InTryCount, FromDSPort, DebugInfo, ResolveTimeline, ExpectedClientSessionGeneration, bReplay]()
					{
						if (!IsClientPayloadGenerationCurrent(ExpectedClientSessionGeneration, bReplay))
						{
							return;
						}
						// Classify the final resolve state. A NotAcked GUID is an *expected* outcome - the
						// actor was destroyed or was never acked, so the client correctly chose not to apply
						// stale property data. That is not an error, so log it at Warning. Any other terminal
						// state (still pending-load, broken, GC-pending, or genuinely never-imported while
						// still acked) is unexpected and stays at Error.
						const TsRepObjResolveDiag::EState FinalState = TsRepObjResolveDiag::ClassifyState(ActorGUID);
						const bool bExpectedNotAcked = FinalState == TsRepObjResolveDiag::EState::NotAcked;

						// Metrics: split give-ups into benign (stale/NotAcked) vs unresolved (real data
						// loss). Drained by ClientSendReliabilityReport and aggregated server-side.
						if (FTsRepRunnable* MainThread = FTsRep::Thread()[ERepFun_Main])
						{
							if (bExpectedNotAcked)
							{
								MainThread->ObjDataGaveUpStaleCounter.IncrementExchange();
							}
							else
							{
								MainThread->ObjDataGaveUpUnresolvedCounter.IncrementExchange();
							}
						}
#if !UE_BUILD_SHIPPING
						// Condition task failed - object never became available.
						if (bExpectedNotAcked)
						{
							UE_LOG(LogTsRepThread, Warning,
								TEXT("[ObjSpecificData] CONDITION TASK GAVE UP (expected: object not acked / destroyed). PacketID[%d], ActorGUID[%llu], DataSize[%d], FromDSPort[%d].\n\t\tTry GM [ServerJsExec DumpNetGUIDEntry:%llu]."),
								InPacketID,
								ActorGUID.ObjectId,
								RawDataSize,
								FromDSPort,
								ActorGUID.ObjectId);
						}
						else
						{
							UE_LOG(LogTsRepThread, Error,
								TEXT("[ObjSpecificData] ⚠️ CONDITION TASK FAILED: Object never became available (retry budget elapsed + async loading idle). PacketID[%d], ActorGUID[%llu], DataSize[%d], FromDSPort[%d].\n\t\tTry GM [ServerJsExec DumpNetGUIDEntry:%llu]."),
								InPacketID,
								ActorGUID.ObjectId,
								RawDataSize,
								FromDSPort,
								ActorGUID.ObjectId);
						}
#endif
						// Dump the full final resolve state so we can tell whether the object was never
						// imported (never spawned / not relevant), destroyed/unacked, pending-load, broken,
						// or GC-pending. Matches the severity of the give-up line above.
						if (GObjSpecificDataResolveDiagEnabled)
						{
							const FString Snapshot = TsRepObjResolveDiag::BuildSnapshot(ActorGUID, FromDSPort);
							const int32 PolledFrames = ResolveTimeline.IsValid() ? ResolveTimeline->FrameCount : -1;
							if (bExpectedNotAcked)
							{
								UE_LOG(LogTsRepThread, Warning,
									TEXT("[ObjSpecificData][ResolveTimeline] FINAL give-up snapshot. PacketID[%d] PolledFrames[%d] DebugInfo[%s] %s"),
									InPacketID, PolledFrames, *DebugInfo, *Snapshot);
							}
							else
							{
								UE_LOG(LogTsRepThread, Error,
									TEXT("[ObjSpecificData][ResolveTimeline] FINAL give-up snapshot. PacketID[%d] PolledFrames[%d] DebugInfo[%s] %s"),
									InPacketID, PolledFrames, *DebugInfo, *Snapshot);
							}
						}
					}
#if !UE_BUILD_SHIPPING
					, FString::Printf(TEXT("ObjSpecificData_Retry_PacketID_%d_ActorGUID_%llu"), InPacketID, ActorGUID.ObjectId)
#endif
					, MAX_int32); // Frame ceiling disabled; the wall-clock / load-aware ShouldAbort predicate below governs giving up.

				// Time + load-aware early-abort predicate. Keep retrying while the actor's spawn may still
				// be in flight (the engine is async-loading the assets it is gated behind). Give up only
				// once we have spent the wall-clock budget AND async loading is idle, or we hit the hard
				// ceiling. Replaces the old fixed frame budget that expired during post-travel load spikes.
				if (ObjDataRetryTask)
				{
					ObjDataRetryTask->ShouldAbortFunc = [RetryStartSeconds, ExpectedClientSessionGeneration, bReplay]() -> bool
					{
						if (!IsClientPayloadGenerationCurrent(ExpectedClientSessionGeneration, bReplay))
						{
							return true;
						}
						const double Elapsed = FPlatformTime::Seconds() - *RetryStartSeconds;
						// Hard ceiling: always give up past this, regardless of loading state.
						if (Elapsed >= GObjSpecificDataRetryHardCeilingSeconds)
						{
							return true;
						}
						// Within the normal budget: keep going.
						if (Elapsed < GObjSpecificDataRetryBudgetSeconds)
						{
							return false;
						}
						// Past the budget: only abort once the engine is no longer streaming assets in.
						// While async loading is active the awaited actor spawn may still be pending, so
						// extend the retry rather than dropping real property data.
						const bool bStillLoading = IsLoading() || GetNumAsyncPackages() > 0;
						return !bStillLoading;
					};
				}

				UE_LOG(LogTsRepThread, Warning, TEXT("[ObjSpecificData] Retry scheduled (attempt %d/%d). PacketID[%d], ActorGUID[%llu], DataSize[%d]"),
					InTryCount + 1,
					GObjSpecificDataMaxRetryCount,
					InPacketID,
					ActorGUID.ObjectId,
					RawDataSize);
			}
		}
		else
		{
			UE_LOG(LogTsRepThread, Error, TEXT("Error Happens, Will Give Up...PacketID[%d], ActorGUID[%llu], DataSize[%d]"),
				InPacketID, ActorGUID.ObjectId, RawDataSize);
		}
	}
	else // if (GIsObjSpecifyBufferDebugEnabled)
	{
		check(bRet);
	}
	// Every successful application, including condition-task retries, must check the reliable
	// barrier. Re-resolving through the local GuidCache here would select the wrong object for
	// universal replication, whose GUIDs belong to FromDSPort instead.
	if (bRet && IsClientPayloadGenerationCurrent(ExpectedClientSessionGeneration, bReplay))
	{
		if (FTsRepRunnable* MainRunnable = FTsRep::Thread()[ERepFun_Main])
		{
			if (ExpectedWireSessionId == 0 || MainRunnable->IsDeferredClientPayloadSessionCurrent(
				bReplay, ExpectedClientSessionGeneration, ExpectedWireSessionId))
			{
				MainRunnable->ProcessObjDataAcknowledgement(
					InPacketID, ActorGUID, RawDataSize, FromDSPort, InObj);
			}
			else
			{
				UE_LOG(LogTsRepThread, Warning,
					TEXT("[ReliableTrace][Client] Applied object payload but skipped reliable acknowledgement because wire session changed. Obj[Name=%s ObjectID=%u] NetGUID[%llu] PacketId[%u] DSPort[%u] ExpectedGeneration[%u] CurrentGeneration[%u] ExpectedWireSession[%llu] ActiveWireSession[%llu]."),
					*GetNameSafe(InObj), InObj ? InObj->GetUniqueID() : 0,
					ActorGUID.ObjectId, InPacketID, FromDSPort,
					ExpectedClientSessionGeneration, MainRunnable->GetClientSessionGeneration(),
					ExpectedWireSessionId, MainRunnable->GetActiveWireSessionId());
			}
		}
	}
	return bRet;
}

bool FTsRepInstance::SaveRepMovement(AActor* InActor, const FVector& InLocation, bool bForceUpdate/* = false*/)
{
	check(IsInGameThread());
	IS_IN_SAME_THREAD();
	const FRepMovement& ThisReplicatedMovement = InActor->GetReplicatedMovement();
	FRepMovement& MutableRepMovement = (FRepMovement&)ThisReplicatedMovement;
	auto bLocationChanged = MutableRepMovement.Location != InLocation || bForceUpdate;
	// We still need to Update location for update Relevancy.
	MutableRepMovement.Location = InLocation;

	// Force an update periodically even if location did not change.
	static TMap<uint32, double> LastRepMovementSavedTime;
	const double NowSeconds = FPlatformTime::Seconds();
	const uint32 ActorUniqueId = FTsRepUtils::GetUniqueID(InActor);
	bool bWasForced = false;
	if (!bLocationChanged)
	{
		double* PrevTime = LastRepMovementSavedTime.Find(ActorUniqueId);
		const double LastTime = PrevTime ? *PrevTime : 0.0;
		if (NowSeconds - LastTime >= GForceRepMovementUpdateIntervalSeconds)
		{
			bForceUpdate = true;
			bWasForced = true;
		}
	}
	if (bLocationChanged || bForceUpdate)
	{
		// record when we saved movement so we can force again later if needed
		LastRepMovementSavedTime.Add(ActorUniqueId, NowSeconds);

		// Log SaveRepMovement details if tracking is enabled
		if (GTrackRedundantRemovalOps)
		{
			UE_LOG(LogTsRepThread, VeryVerbose,
				TEXT("[SaveRepMovement] Actor %s (ID: %u), LocationChanged: %s, Forced: %s"),
				InActor ? *InActor->GetName() : TEXT("NULL"),
				ActorUniqueId,
				bLocationChanged ? TEXT("Yes") : TEXT("No"),
				bWasForced ? TEXT("Yes") : TEXT("No"));
		}
		// Save to Space Grid System.
		bool OutNeibourHoodChanged = false;
		TSet<uint32> OutOpObjs;
		FTsRepUtils::SaveObjLocation(InActor, InLocation, OutNeibourHoodChanged, OutOpObjs);
		if (OutNeibourHoodChanged && InActor->GetNetConnection() == nullptr)
		{
			// Check for NPCs.
			FTsRepUtils::BroadcastNeibourHoodChanged(InActor->GetWorld(), OutOpObjs);
		}
		if (auto Pawn = Cast<APawn>(InActor))
		{
			// Also Save to PlayerController & PlayerState
			if (auto PlayerController = static_cast<ATsPlayerControllerBase*>(Pawn->GetController()))
			{
				// Save to PlayerController.
				FTsRepUtils::SaveObjLocation(PlayerController, InLocation, OutNeibourHoodChanged);
				if (auto PlayerState = PlayerController->PlayerState)
				{
					// Save to PlayerState.
					FTsRepUtils::SaveObjLocation(PlayerState, InLocation, OutNeibourHoodChanged);
				}
				if (auto NetConnection = static_cast<UGameNetConnection*>(PlayerController->GetNetConnection()))
				{
					// Save as Player.
					FTsRepUtils::SavePlayerLocation(NetConnection->LocalPlayerId, InLocation, OutNeibourHoodChanged, OutOpObjs);
					if (OutNeibourHoodChanged)
					{
						FTsRepUtils::BroadcastNeibourHoodChanged(InActor->GetWorld(), OutOpObjs);
					}
				}
			}
			if (bLocationChanged)
			{
				FTsRepUtils::BroadcastPawnRepMovement(Pawn);
			}
		}
	}
	return bLocationChanged;
}

int32 FTsRep::AddNetType(UObject* NSObj, const FString& Key, const ETsNetSerializationParamType Type, const ETsRepReliableType ReliableType, const bool bUniversal, const ELifetimeCondition InLifetimeCondition, const ETsRepVisibleType InVisibleType)
{
	if (!::IsValid(NSObj))
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("%s Skip invalid object for key [%s]."), ANSI_TO_TCHAR(__FUNCTION__), *Key);
		return INDEX_NONE;
	}

	UClass* ObjClass = NSObj->GetClass();
	if (!::IsValid(ObjClass))
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("%s Skip object [%s] with invalid class for key [%s]."), ANSI_TO_TCHAR(__FUNCTION__), *NSObj->GetName(), *Key);
		return INDEX_NONE;
	}

	if (IsRunningDedicatedServer())
	{
		// Client side do not need to Run in worker thread.
		if (GIsInvalidAddNetTypeOptimizationEnabled)
		{
			TMap<FString, FServerAddNetTypeData> PendingList;
			FTsRep::Cache().ObjsPendingAddNetType.Fetch(FTsRepUtils::GetUniqueID(NSObj), PendingList);
			if (!PendingList.Contains(Key))
			{
				PendingList.Add(Key, { EServerRawDataType::DataType_ObjSpecify, FTsRepUtils::GetUniqueID(NSObj), NSObj->GetOuter() ? FTsRepUtils::GetUniqueID(NSObj->GetOuter()) : 0, Key, Type, ReliableType, bUniversal, InLifetimeCondition, "", InVisibleType });
				if (GIsTsRepThreadDebugEnabled)
				{
					UE_LOG(LogTsRepThread, Log, TEXT("Adding NetType: %s, Object: %s, Type: %s, ReliableType: %s, LifetimeCondition: %s, VisibleType: %s."),
						*Key,
						*NSObj->GetName(),
						*UEnum::GetValueAsString(Type),
						*UEnum::GetValueAsString(ReliableType),
						*UEnum::GetValueAsString(InLifetimeCondition),
						*UEnum::GetValueAsString(InVisibleType));
				}
			}
			FTsRep::Cache().ObjsPendingAddNetType.Add(FTsRepUtils::GetUniqueID(NSObj), PendingList);
		}
		else
		{
			for (const auto NetType : FTsRep::Thread().GetActiveObjPlayerThreadTypes())
			{
				FTsRep::Thread()[NetType]->AddNetType(FTsRepUtils::GetUniqueID(NSObj), NSObj->GetOuter() ? FTsRepUtils::GetUniqueID(NSObj->GetOuter()) : 0, Key, Type, ReliableType, bUniversal, InLifetimeCondition, NSObj->GetName(), InVisibleType);
			}
		}
	}
	else
	{
		if (FTsRepArchive* ClassTsRepArchive = FTsRep::Cache().GetTsRepArchive(ObjClass))
		{
			ClassTsRepArchive->AddNetType(Key, Type, ReliableType, bUniversal, InLifetimeCondition, InVisibleType);
		}
	}
	const auto Interface = Cast<ITsRepExecObject>(NSObj);
	checkf(Interface, TEXT("%s: %s"), *NSObj->GetName(), *Key);
	FTsRepArchive* ObjTsRepArchive = Interface ? Interface->GetTsRepArchive() : nullptr;
	if (!ObjTsRepArchive)
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("%s Skip object [%s] without TsRepArchive for key [%s]."), ANSI_TO_TCHAR(__FUNCTION__), *NSObj->GetName(), *Key);
		return INDEX_NONE;
	}

	return ObjTsRepArchive->AddNetType(Key, Type, ReliableType, bUniversal, InLifetimeCondition, InVisibleType);
}

void FTsRep::AddNetTypeGlobal(const FString& Key, const ETsNetSerializationParamType Type, ETsRepReliableType InReliableType)
{
	if (!FTsRep::IsValid()) return;
	if (IsRunningDedicatedServer())
	{
		// Client side do not need to Run in worker thread.
		FTsRep::Thread()[ERepFun_Variables]->AddNetType(Key, Type, InReliableType);
	}
	else
	{
		// Client.
		FTsRepWriter HelperTsRepWriter;
		HelperTsRepWriter << Key;
		HelperTsRepWriter << static_cast<uint8>(Type);
		HelperTsRepWriter << InReliableType;
		FTsRep::Thread()[ERepFun_Main]->PushCommonPendingData(C_ClientPendingGlobalAddNetTypes, HelperTsRepWriter.GetData(), HelperTsRepWriter.GetDataSize());
		// Game Thread.
		AsyncTask(ENamedThreads::Type::GameThread, [Key, Type, InReliableType]()
			{
				FTsRep::Instance().GlobalRepArchive()->AddNetType(Key, Type, InReliableType);
			});
	}
}

void FTsRep::AddNetTypePrivate(const FString& Key, const ETsNetSerializationParamType Type, ETsRepReliableType InReliableType)
{
	if (!FTsRep::IsValid()) return;
	if (IsRunningDedicatedServer())
	{
		// Add Dynamic when Pushing Data.
		FTsRep::Thread()[ERepFun_Variables]->AddNetType(0, Key, Type, InReliableType, false);
	}
	else
	{
		// Client.
		FTsRepWriter HelperTsRepWriter;
		HelperTsRepWriter << Key;
		HelperTsRepWriter << static_cast<uint8>(Type);
		HelperTsRepWriter << InReliableType;
		FTsRep::Thread()[ERepFun_Main]->PushCommonPendingData(C_ClientPendingPrivateAddNetTypes, HelperTsRepWriter.GetData(), HelperTsRepWriter.GetDataSize());
		// Game Thread.
		AsyncTask(ENamedThreads::Type::GameThread, [Key, Type, InReliableType]()
			{
				FTsRep::Instance().SharedPrivateRepArchive()->AddNetType(Key, Type, InReliableType);
			});
	}
}

FTsRepInstance& FTsRep::Instance()
{
	static thread_local FTsRepInstance sInstance;
	return sInstance;
}

FTsRepRPC& FTsRep::RPC()
{
	static FTsRepRPC sRPC;
	return sRPC;
}

FTsRepCache& FTsRep::Cache()
{
	static FTsRepCache sCache;
	return sCache;
}

FTsRepThread& FTsRep::Thread()
{
	static FTsRepThread sThread;
	return sThread;
}

FAsyncTaskManager& FTsRep::Task()
{
	static FAsyncTaskManager sTask;
	return sTask;
}

int32 FTsRepInstance::SendDividedPacketToClient(
	const uint64 InPlayerUniqueId,
	const void* InData,
	const SIZE_T InDataSize,
	const uint16 InDividedPacketsID,
	const uint64 InWireSessionId, const uint8 InPriority)
{
	check(!IsInGameThread());
	IS_IN_SAME_THREAD();
    // Early return for empty data
    if (InDataSize == 0 || !InData)
    {
        return 0;
    }
	if (!EnsureMsgf(InWireSessionId != 0,
		TEXT("Live divided packets require a non-zero wire session.")))
	{
		return 0;
	}

    int32 DataSentCount = 0;
    FTsRepReader PacketReader(InData, InDataSize);
    uint8 Position = 0;
    constexpr ETsRepPacketKind DividedMarker = ETsRepPacketKind::Divided;
    uint8 DividedPacketsCount;
    // Whole-message checksum over the ENTIRE pre-division buffer, computed once and stamped identically
    // into every fragment header. The client recomputes it over the reassembled buffer to prove the whole
    // transfer (all fragments, correct order, no truncation, no corruption) is intact. When
    // tsrep.PacketCRC.Validate is off we OMIT the 2 CRC bytes to save bandwidth (2 bytes PER FRAGMENT here);
    // the marker's flag bit tells the receiver they're absent. HeaderSize — which drives the per-fragment
    // payload budget below — must reflect that choice. See FTsRepWriter_BunchData::SerializePacketHeader.
    const bool bWriteCRC = GTsRepPacketCRCValidate;
    const uint16 FullPacketCRC16 = bWriteCRC ? FTsRepUtils::ComputeDatagramCRC16(InData, InDataSize) : 0;
    const SIZE_T HeaderSize = sizeof(DividedMarker) + sizeof(InWireSessionId) +
        sizeof(InDividedPacketsID) + sizeof(Position) + sizeof(DividedPacketsCount) +
        (bWriteCRC ? sizeof(FullPacketCRC16) : 0);

    // Pre-calculate total packets needed
    DividedPacketsCount = (InDataSize + (TS_REP_MAX_BUFFER_SIZE - HeaderSize - 1)) / (TS_REP_MAX_BUFFER_SIZE - HeaderSize);

    // Pre-allocate buffers for better performance
    TArray<uint8> TempBuffer;
    TempBuffer.SetNumUninitialized(TS_REP_MAX_BUFFER_SIZE);

    // Pre-allocate final packet to reduce reallocations
    FTsRepWriter_BunchData FinalPacket;
    FinalPacket.Reserve(TS_REP_MAX_BUFFER_SIZE);

    // Cache server broadcast clients reference
    auto& ServerBroadcastClients = FServerBroadcastClientsData::Get();

	int32 TotalSizeWrote = 0;
    while (PacketReader.GetSizeLeft() > 0)
    {
        // Reset the packet for reuse
        FinalPacket.Reset();

        // 1. Write Header Infos.
        // NOTE: SerializePacketHeader() has a side effect (it writes the 5-byte divided-packet header).
        // It MUST be called outside check(): in Shipping DO_CHECK==0 expands check(expr) to CA_ASSUME(expr)
        // (MSVC __assume), which does NOT evaluate its argument at runtime — so the header was never written
        // and every fragment shipped as raw payload, making the client read the payload's first byte as the
        // IsDividedPacket marker (corrupt-marker desync, Shipping-only). Evaluate first, then assert.
        const int32 HeaderBytesWritten = FinalPacket.SerializePacketHeader(
            DividedMarker,
            InWireSessionId,
            InDividedPacketsID,
            Position,
            DividedPacketsCount,
            FullPacketCRC16,
            bWriteCRC);
        check(HeaderBytesWritten == HeaderSize);

        // 2. Calculate this Divided - Packet Size.
        const int32 ExtraDataSizeToSent = FMath::Min(TS_REP_MAX_BUFFER_SIZE - HeaderSize, PacketReader.GetSizeLeft());

        // 3. Copy Data directly into pre-allocated buffer
        PacketReader.ReadBytes(TempBuffer.GetData(), ExtraDataSizeToSent);
        FinalPacket.CopyFrom(TempBuffer.GetData(), ExtraDataSizeToSent);

		check(FinalPacket.GetDataSize() <= TS_REP_MAX_BUFFER_SIZE)

        // 4. Send this Divided - Packet
        DataSentCount += ServerBroadcastClients.SendBuffer(InPlayerUniqueId, InPriority, FinalPacket.GetBuffer(), FinalPacket.GetDataSize());

		FString DebugInfo;
		if (Position == 0 && GIsObjSpecifyBufferDebugEnabled)
		{
			FTsRepReader_BunchData BunchDataReader(TempBuffer.GetData(), ExtraDataSizeToSent);
			EServerRawDataType RawDataType;
			uint16 BunchDataSize;
			uint16 BunchPacketID;
			BunchDataReader.ExtractBunchHeader(RawDataType, BunchDataSize, BunchPacketID);
			DebugInfo.Append(FString::Printf(TEXT(" RawDataType: [%s], BunchDataSize: [%d], BunchPacketID: [%u]"),
				*UEnum::GetValueAsString(RawDataType),
				BunchDataSize,
				BunchPacketID));
			if (RawDataType == EServerRawDataType::DataType_ObjSpecify ||
				RawDataType == EServerRawDataType::DataType_ObjSpecify_Reliable ||
				RawDataType == EServerRawDataType::DataType_ObjSpecify1B ||
				RawDataType == EServerRawDataType::DataType_ObjSpecify1B_Reliable ||
				RawDataType == EServerRawDataType::DataType_ObjSpecify2B ||
				RawDataType == EServerRawDataType::DataType_ObjSpecify2B_Reliable)
			{
				SIZE_T ServerSideDataSize = BunchDataReader.GetSizeLeft();
				FTsRepReader_ServerSideData ServerSideDataReader(BunchDataReader.GetCurrentData(), ServerSideDataSize);
				uint16 FromDSPort;
				FNetworkGUID ActorGUID;
				if (RawDataType == EServerRawDataType::DataType_ObjSpecify1B ||
					RawDataType == EServerRawDataType::DataType_ObjSpecify1B_Reliable)
				{
					ServerSideDataReader.ExtractData1B(FromDSPort, ActorGUID);
				}
				else if (RawDataType == EServerRawDataType::DataType_ObjSpecify2B ||
					RawDataType == EServerRawDataType::DataType_ObjSpecify2B_Reliable)
				{
					ServerSideDataReader.ExtractData2B(FromDSPort, ActorGUID);
				}
				else
				{
					ServerSideDataReader.ExtractData(FromDSPort, ActorGUID);
				}
				DebugInfo.Append(FString::Printf(TEXT(" FromDSPort: [%u], ActorGUID: [%s]"),
					FromDSPort,
					*ActorGUID.ToString()));
			}
		}
		if (GIsObjSpecifyBufferDebugEnabled)
		{
			FString IPAndPort = FTsRepUtils::GetIPAndPortFromUniqueNumber(InPlayerUniqueId);
			UE_LOG(LogTsRepThread, Log, TEXT("%s Sent Divided-Packet: [%u] Position: [%d/%d] Size: [%d] to Client: [%llu](%s).%s"), ANSI_TO_TCHAR(__FUNCTION__),
				InDividedPacketsID,
				Position,
				DividedPacketsCount,
				FinalPacket.GetDataSize(), InPlayerUniqueId, *IPAndPort, *DebugInfo);
		}
		TotalSizeWrote += FinalPacket.GetDataSize();

        // 5. Move to next packet
        ++Position;
    }

	EnsureAlways(DividedPacketsCount == Position && TotalSizeWrote == HeaderSize * DividedPacketsCount + InDataSize);

    return DataSentCount;
}

void FTsRepCache::Clear()
{
	ResetObjectLocationLifetimes();
	CachedLastPacketID.Store(0);
	CachedLastDividedPacketID.Store(0);
	// This Should be Run on the Client.
	ClientAckedNetGUIDs.Empty();
	ClientCachedTsRepArchives.Empty();
	// Reliable RPC IDs and pending receipts survive object/world cache resets.
	// Only the owning wire-session lifecycle (or joined Stop above) may reset them.
	// TsRepArchive Related.
	ObjsPendingAddNetType.Empty();
}

void FTsRepCache::AddRepProperty(UClass* InClass, const FString& InKey, ELifetimeCondition InCond, bool bInNeedCompare)
{
	BPRepProperties.FindOrAdd(InClass).AddUnique({ InKey, InCond, bInNeedCompare });
}

FTsRepArchive* FTsRepCache::GetTsRepArchive(UClass* InClass)
{
	if (!::IsValid(InClass))
	{
		return nullptr;
	}

	if (!ClientCachedTsRepArchives.Contains(InClass))
	{
		ClientCachedTsRepArchives.Add(InClass);
	}
	return &ClientCachedTsRepArchives[InClass];
}

TMap<uint64, uint8> FTsRepCache::GetPlayerPings() const
{
	TMap<uint64, uint8> RetMap;

	const UGameNetDriver* Driver = Cast<UGameNetDriver>(NetDriver);
	if (!Driver)
	{
		return RetMap;
	}

	for (const UNetConnection* Client : Driver->ClientConnections)
	{
		const UGameNetConnection* ClientConnection = Cast<UGameNetConnection>(Client);
		if (!ClientConnection || ClientConnection->LocalPlayerId == 0)
		{
			continue;
		}

		uint8 CompressedPing = 0;
		if (const APlayerController* PlayerController = ClientConnection->PlayerController)
		{
			if (const APlayerState* PlayerState = PlayerController->PlayerState)
			{
				CompressedPing = PlayerState->GetCompressedPing();
			}
		}

		RetMap.Add(ClientConnection->LocalPlayerId, CompressedPing);
	}

	return RetMap;
}

TMap<uint64, FIntVector> FTsRepCache::GetPlayerLocationsForDebug() const
{
	TMap<uint64, FIntVector> RetMap;

	const UGameNetDriver* Driver = Cast<UGameNetDriver>(NetDriver);
	if (!Driver)
	{
		return RetMap;
	}

	for (const UNetConnection* Client : Driver->ClientConnections)
	{
		const UGameNetConnection* ClientConnection = Cast<UGameNetConnection>(Client);
		if (!ClientConnection || ClientConnection->LocalPlayerId == 0)
		{
			continue;
		}

		// Zero-initialized for consistency: safe as written (only read inside the successful-Find
		// branch), but FVector_NetQuantize does not self-initialize and Find only writes on a hit.
		FVector_NetQuantize PlayerLocation(FVector::ZeroVector);
		if (PlayerLocationList.Find(ClientConnection->LocalPlayerId, PlayerLocation))
		{
			RetMap.Add(
				ClientConnection->LocalPlayerId,
				FIntVector(
					FMath::TruncToInt(PlayerLocation.X),
					FMath::TruncToInt(PlayerLocation.Y),
					FMath::TruncToInt(PlayerLocation.Z)
				)
			);
		}
	}

	return RetMap;
}

bool FTsRepCache::IsObjAcked(const FNetworkGUID& InNetGUID)
{
	return ClientAckedNetGUIDs.Contains(InNetGUID.ObjectId);
}

bool FTsRepCache::MarkObjAcked(const FNetworkGUID& InNetGUID, bool bAcked)
{
	int32 Count = ClientAckedNetGUIDs.Num();
	if (bAcked)
	{
		ClientAckedNetGUIDs.AddOrAssign(InNetGUID.ObjectId, FPlatformTime::Seconds());
	}
	else
	{
		ClientAckedNetGUIDs.Remove(InNetGUID.ObjectId);
	}
	return ClientAckedNetGUIDs.Num() != Count;
}

TArray<UObject*> FTsRepCache::GetAckedObjs() const
{
	TArray<UObject*> RetArr;
	for (uint64 NetGUID : ClientAckedNetGUIDs.GetKeys())
	{
		if (FTsRep::IsValid() && FTsRep::Cache().NetDriver)
		{
			if (UObject* Obj = FTsRep::Cache().NetDriver->GetObject(NetGUID); Obj)
			{
				RetArr.Add(Obj);
			}
		}
	}
	return RetArr;
}

extern float GObjSpecificDataClientTravelGraceSeconds;

// A single logical travel/teardown tears down many worlds at once (the level, its streaming sublevels,
// and — on PIE exit — every remaining world), so FWorldDelegates::OnWorldCleanup fires in a tight burst.
// Each firing used to bump the epoch and log, producing the "epoch -> 5,6,...,24" spam seen during
// shutdown. Bumping the epoch more than once per burst is pointless: the epoch only needs to change once
// to invalidate packets addressed to the pre-travel world. Coalesce firings closer together than this
// window into one bump — we still refresh the reset timestamp (so the grace window extends across the
// whole burst) but skip the redundant increment and log line.
static constexpr double ClientWorldResetCoalesceWindowSeconds = 0.5;

void FTsRepCache::OnClientWorldReset()
{
	// FPlatformTime::Seconds() is monotonic on this platform; the stamp is only ever compared against
	// later reads of the same clock.
	const double Now = FPlatformTime::Seconds();
	const double LastReset = ClientWorldEpochResetTimeSeconds.Load();

	// Always refresh the timestamp so the grace window is measured from the LAST teardown in the burst.
	ClientWorldEpochResetTimeSeconds = Now;

	// Coalesce: if we just bumped the epoch moments ago, this is another world from the same teardown
	// burst — extend the window (done above) but don't bump/log again. LastReset > 0 guards the first
	// reset of the session (stamp starts at 0.0).
	if (LastReset > 0.0 && (Now - LastReset) <= ClientWorldResetCoalesceWindowSeconds)
	{
		return;
	}

	const uint32 NewEpoch = ClientWorldEpoch.IncrementExchange() + 1;
	UE_LOG(LogTsRepThread, Warning,
		TEXT("[ObjSpecificData][ClientWorldReset] Client world epoch -> %u; obj-specific packets that cannot resolve within %.1fs will be dropped as stale-travel stragglers."),
		NewEpoch, GObjSpecificDataClientTravelGraceSeconds);
}

bool FTsRepCache::IsWithinClientWorldResetGrace() const
{
	if (GObjSpecificDataClientTravelGraceSeconds <= 0.0f)
	{
		return false;
	}
	const double ResetTime = ClientWorldEpochResetTimeSeconds.Load();
	if (ResetTime <= 0.0)
	{
		// No world reset has happened yet this session.
		return false;
	}
	return (FPlatformTime::Seconds() - ResetTime) <= GObjSpecificDataClientTravelGraceSeconds;
}

// Static helper method for RPC property serialization
#if WITH_DEV_AUTOMATION_TESTS
void FTsRepRPC::SerializeRPCPropertiesForTest(const UFunction* InRPCFoundFunction, uint8* InParamMemoryBlock,
	FTsRepWriter& TsRepWriter, UPackageMap* PackageMap, UGameNetDriver* NetDriver,
	TArray<FTsRepNetGUIDPairData>& OutNetGUIDs)
{
	SerializeRPCProperties(InRPCFoundFunction, InParamMemoryBlock, TsRepWriter, PackageMap, NetDriver, OutNetGUIDs);
}
#endif

void FTsRepRPC::SerializeRPCProperties(const UFunction* InRPCFoundFunction, uint8* InParamMemoryBlock,
                                       FTsRepWriter& TsRepWriter, UPackageMap* PackageMap,
                                       UGameNetDriver* NetDriver, TArray<FTsRepNetGUIDPairData>& OutNetGUIDs)
{
	SCOPE_CYCLE_COUNTER(STAT_TsRep_RPC_Serialize);

	// Per-property byte-accounting trace (writer side). Gated so it costs nothing when off.
	const bool bTrace = GRPCSerializeTraceEnabled != 0 &&
		(GRPCTraceFunctionFilter.IsEmpty() || InRPCFoundFunction->GetName().Contains(GRPCTraceFunctionFilter));
	int32 TracePropIndex = 0;
	if (bTrace)
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("[RPCTrace][WRITE] >>> Begin %s (PropertiesSize=%d, NumParms=%d, IsDedicatedServer=%d, HasPackageMap=%d)"),
			*InRPCFoundFunction->GetName(), InRPCFoundFunction->PropertiesSize, InRPCFoundFunction->NumParms,
			IsRunningDedicatedServer() ? 1 : 0, PackageMap ? 1 : 0);
	}

	for (auto Property = InRPCFoundFunction->PropertyLink; Property; Property = Property->PropertyLinkNext)
	{
		const SIZE_T TraceBytesBefore = bTrace ? TsRepWriter.GetDataSize() : 0;

		uint8* SourcePtr = Property->ContainerPtrToValuePtr<uint8>(InParamMemoryBlock);
		if (const FFloatProperty* FloatProperty = CastField<FFloatProperty>(Property))
		{
			float FloatValue = FloatProperty->GetFloatingPointPropertyValue(SourcePtr);
			TsRepWriter << FloatValue;
		}
		else if (const FDoubleProperty* DoubleProperty = CastField<FDoubleProperty>(Property))
		{
			double DoubleValue = DoubleProperty->GetFloatingPointPropertyValue(SourcePtr);
			TsRepWriter << DoubleValue;
		}
		else if (const FInt64Property* Int64Property = CastField<FInt64Property>(Property))
		{
			int64 Int64Value = Int64Property->GetSignedIntPropertyValue(SourcePtr);
			TsRepWriter << Int64Value;
		}
		else if (const FArrayProperty* ArrayProperty = CastField<FArrayProperty>(Property))
		{
			FScriptArrayHelper Helper(ArrayProperty, SourcePtr);
			uint16 ArrCount = Helper.Num();
			TsRepWriter << ArrCount;
			if (ArrayProperty->Inner->IsA(FNumericProperty::StaticClass()))
			{
				// Special case for byte arrays (ika. TArray<uint8>)
				TsRepWriter.CopyFrom(Helper.GetRawPtr(0), ArrCount * ArrayProperty->Inner->GetElementSize());
			}
			else
			{
				// Original handling for other array types
				FBitWriter Writer(0, true);
				for (int32 i = 0; i < ArrCount; ++i)
				{
					ArrayProperty->Inner->NetSerializeItem(Writer, PackageMap, Helper.GetRawPtr(i));
				}
				TsRepWriter.CopyFrom(Writer.GetData(), Writer.GetNumBytes());
			}
		}
		else if (const FObjectProperty* ObjProperty = CastField<FObjectProperty>(Property);
			ObjProperty)
		{
			UObject* OutObj = ObjProperty->GetObjectPropertyValue(SourcePtr);
			FNetworkGUID OutGUID;

			// Referenced RPC objects need a stable NetGUID just like the RPC target. Assign it
			// immediately on the dedicated server before PackageMap gathers the export chain.
			OutGUID = EnsureNetGUID(OutObj);

			if (PackageMap)
			{
				TArray<FTsRepNetGUIDPairData> ReferencedNetGUIDs = FTsRepUtils::GetNetGUIDsBy(OutObj);
				OutNetGUIDs.Append(MoveTemp(ReferencedNetGUIDs));
				if (!OutGUID.IsValid() && NetDriver && NetDriver->GuidCache.IsValid())
				{
					OutGUID = NetDriver->GuidCache->GetNetGUID(OutObj);
				}
			}
			else if (Ensure(!IsRunningDedicatedServer()))
			{
				OutGUID = NetDriver->GuidCache->GetNetGUID(OutObj);
			}
			if (OutObj && !OutGUID.IsValid())
			{
				UE_LOG(LogTsRepThread, Error, TEXT("RPC:%s, Failed to get NetGUID for object: %s"), *InRPCFoundFunction->GetName(), *GetNameSafe(OutObj));
			}
			TsRepWriter << OutGUID;
		}
		else if (const FStrProperty* StrProperty = CastField<FStrProperty>(Property))
		{
			// FString is serialized through FBitWriter's FString operator (length-prefixed), so the
			// byte layout matches the reader (FTsRepRPCArchive::LocalObjectExec's FStrProperty branch).
			// Make this explicit rather than relying on the NetSerializeItem fallback below: a bare
			// FBitWriter's operator<<(FString&) is well-defined, but keeping an explicit branch guarantees
			// writer/reader symmetry and mirrors the FName handling. The frame writer (FTsRepWriter_RPC)
			// places a native FString into InParamMemoryBlock, so GetPropertyValue reads a valid object here.
			FString StrValue = StrProperty->GetPropertyValue(SourcePtr);
			FBitWriter Writer(0, true);
			Writer << StrValue;
			TsRepWriter.CopyFrom(Writer.GetData(), Writer.GetNumBytes());
		}
		else if (const FNameProperty* NameProperty = CastField<FNameProperty>(Property))
		{
			// FName must be serialized as a string: name pool indices are per-process and
			// not network-portable. The default NetSerializeItem path below would emit 0
			// bytes here, because a bare FBitWriter's operator<<(FName&) is the inherited
			// FArchive no-op. The reader would then over-consume sizeof(FName) bytes and
			// desync the stream. Use FBitWriter's FString operator so the byte layout
			// matches the reader (FTsRepRPCArchive::LocalObjectExec's FName branch).
			const FName NameValue = NameProperty->GetPropertyValue(SourcePtr);
			FString NameStr = NameValue.ToString();
			FBitWriter Writer(0, true);
			Writer << NameStr;
			TsRepWriter.CopyFrom(Writer.GetData(), Writer.GetNumBytes());
		}
		else
		{
			FBitWriter Writer(0, true);
			Property->NetSerializeItem(Writer, PackageMap, SourcePtr);
			TsRepWriter.CopyFrom(Writer.GetData(), Writer.GetNumBytes());
		}

		if (bTrace)
		{
			const SIZE_T TraceBytesAfter = TsRepWriter.GetDataSize();
			UE_LOG(LogTsRepThread, Warning, TEXT("[RPCTrace][WRITE]   [%d] %-24s type=%-18s ElementSize=%-3d wrote=%-4llu pos %llu->%llu"),
				TracePropIndex++,
				*Property->GetName(),
				*Property->GetClass()->GetName(),
				Property->GetElementSize(),
				(uint64)(TraceBytesAfter - TraceBytesBefore),
				(uint64)TraceBytesBefore,
				(uint64)TraceBytesAfter);
		}
	}

	if (bTrace)
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("[RPCTrace][WRITE] <<< End %s total payload bytes=%llu"),
			*InRPCFoundFunction->GetName(), (uint64)TsRepWriter.GetDataSize());
	}
}

// Cache key for function index lookup - must include actor class because different actors have different components/function indices
struct FFunctionIndexCacheKey
{
	const UClass* ActorClass;
	const UFunction* Function;

	bool operator==(const FFunctionIndexCacheKey& Other) const
	{
		return ActorClass == Other.ActorClass && Function == Other.Function;
	}

	friend uint32 GetTypeHash(const FFunctionIndexCacheKey& Key)
	{
		return HashCombine(GetTypeHash(Key.ActorClass), GetTypeHash(Key.Function));
	}
};

// Static core RPC execution method extracted from lambda for performance
void FTsRepRPC::DoTsRepExec(UObject* Obj, const UFunction* InRPCFoundFunction, uint8* InParamMemoryBlock, ERPCCondition LifetimeCondition)
{
	SCOPE_CYCLE_COUNTER(STAT_TsRep_RPC_DoExec_Validation);

	UGameNetDriver* NetDriver = Cast<UGameNetDriver>(FTsRep::Cache().NetDriver);
	if (!NetDriver)
	{
		return;
	}

	AActor* InActor = Cast<AActor>(Obj);
	if (!InActor)
	{
		// Try component.
		InActor = Cast<AActor>(Obj->GetOuter());
	}
	check(InActor);

	// Cache expensive function index lookup per (ActorClass, Function) pair. Dynamic RPC registration
	// increments the shared layout generation, so each thread clears its own cache lazily.
	static thread_local TMap<FFunctionIndexCacheKey, uint16> FunctionIndexCache;
	static thread_local uint32 CachedLayoutGeneration = 0;
	const uint32 CurrentLayoutGeneration = FTsRepUtils::GetRPCLayoutGeneration();
	if (CachedLayoutGeneration != CurrentLayoutGeneration)
	{
		FunctionIndexCache.Reset();
		CachedLayoutGeneration = CurrentLayoutGeneration;
	}
	const FFunctionIndexCacheKey CacheKey { InActor->GetClass(), InRPCFoundFunction };

	uint16 FunctionIndex = 0;
	if (uint16* CachedIndex = FunctionIndexCache.Find(CacheKey))
	{
		FunctionIndex = *CachedIndex;
	}
	else
	{
		bool bFound = false;
		FunctionIndex = FTsRepUtils::GetRPCFunctionIndex(InActor, InRPCFoundFunction, bFound);
		if (!ensure(bFound)) return;
		FunctionIndexCache.Add(CacheKey, FunctionIndex);
	}

	FTsRepWriter TsRepWriter;
	UPackageMap* PackageMap = FTsRepUtils::GetPackageMap(Obj);

	const auto GUIDCache = NetDriver->GuidCache;
	ETsRPCReliability Reliability = InRPCFoundFunction->HasAnyFunctionFlags(FUNC_NetReliable)
		? ETsRPCReliability::ReliableToAll
		: ETsRPCReliability::Unreliable;
	if (InRPCFoundFunction->HasAnyFunctionFlags((EFunctionFlags)FUNC_NetReliableOwner))
	{
		Reliability = ETsRPCReliability::ReliableToOwner;
	}
	TArray<FTsRepNetGUIDPairData> NetGUIDs;
	const FVector ActorLocation = InActor->GetActorLocation();
	const FRotator ActorRotation = InActor->GetActorRotation();

	if (!EnsureMsgf(GUIDCache->NetGUIDLookup.Contains(InActor), TEXT("Actor[%s] is not Ready for Replicated(NetGUID no Exists)."), *InActor->GetName()))
	{
		return;
	}

	// Cache expensive NetGUID lookups and string operations (these are used 2-3 times below)
	const PLAYER_UNIQUE_TYPE OwnerPlayerUniqueId = FTsRepUtils::GetUniqueNumberFromObj(InActor);
	const FNetworkGUID ActorNetGUID = GUIDCache->GetNetGUID(InActor);
	const FNetworkGUID OuterNetGUID = GUIDCache->GetNetGUID(InActor->GetOuter());
	const FString ObjName = FTsRepUtils::GetObjReplicatedName(InActor);
	const bool bAlwaysRelevant = static_cast<bool>(InActor->bAlwaysRelevant);

	// Serialize RPC properties
	SerializeRPCProperties(InRPCFoundFunction, InParamMemoryBlock, TsRepWriter, PackageMap, NetDriver, NetGUIDs);

	// Local variable to avoid static data race issues
	FTsRepNetGUIDPairData GUIDPairData;

	if (InRPCFoundFunction->HasAnyFunctionFlags(FUNC_NetMulticast))
	{
		SCOPE_CYCLE_COUNTER(STAT_TsRep_RPC_DoExec_NetMulticast);

		// Reuse cached values instead of recalculating
		GUIDPairData.OwnerPlayerUniqueId = OwnerPlayerUniqueId;
		GUIDPairData.DSPort = 0;
		GUIDPairData.OuterNetGUID = OuterNetGUID;
		GUIDPairData.NetGUID = ActorNetGUID;
		GUIDPairData.ObjName = *ObjName;
		GUIDPairData.bAlwaysRelevant = bAlwaysRelevant;
		GUIDPairData.NetCullDistanceSquared = InActor ? InActor->GetNetCullDistanceSquared() : 0;

		if (ITsRepExecObject* TsRepExecObj = Cast<ITsRepExecObject>(InActor);
			!TsRepExecObj || !TsRepExecObj->IsRegisterFinish())
		{
			FTsRep::Thread()[ERepFun_Main]->PushObjNetGUIDPairData(FTsRepUtils::GetUniqueID(InActor), GUIDPairData);
		}

		if (LifetimeCondition == RPCCOND_SkipOwner || LifetimeCondition == RPCCOND_SkipDSOwner)
		{
			SCOPE_CYCLE_COUNTER(STAT_TsRep_RPC_Push);
			FTsRep::Thread()[ERepFun_RPCs]->PushObjSimulatedNetMulticastRPCData(
				FTsRepUtils::GetUniqueID(InActor),
				FunctionIndex,
				TsRepWriter.GetData(),
				TsRepWriter.GetDataSize(),
				Reliability,
				NetGUIDs
				TSREP_DEBUG_STR_TAIL(FString::Printf(TEXT("%s(%llu):%s"), *ObjName, ActorNetGUID.ObjectId, *InRPCFoundFunction->GetName())));
		}
		else
		{
			SCOPE_CYCLE_COUNTER(STAT_TsRep_RPC_Push);
			FTsRep::Thread()[ERepFun_RPCs]->PushObjNetMulticastRPCData(
				FTsRepUtils::GetUniqueID(InActor),
				FunctionIndex,
				TsRepWriter.GetData(),
				TsRepWriter.GetDataSize(),
				Reliability,
				NetGUIDs
				TSREP_DEBUG_STR_TAIL(FString::Printf(TEXT("%s(%llu):%s"), *ObjName, ActorNetGUID.ObjectId, *InRPCFoundFunction->GetName())));
		}
		return;
	}

	if (InRPCFoundFunction->HasAnyFunctionFlags(FUNC_NetClient))
	{
		SCOPE_CYCLE_COUNTER(STAT_TsRep_RPC_DoExec_NetClient);

		// Reuse cached values instead of recalculating
		GUIDPairData.OwnerPlayerUniqueId = OwnerPlayerUniqueId;
		GUIDPairData.DSPort = 0;
		GUIDPairData.OuterNetGUID = OuterNetGUID;
		GUIDPairData.NetGUID = ActorNetGUID;
		GUIDPairData.ObjName = *ObjName;
		GUIDPairData.bAlwaysRelevant = bAlwaysRelevant;
		GUIDPairData.NetCullDistanceSquared = InActor ? InActor->GetNetCullDistanceSquared() : 0;

		if (ITsRepExecObject* TsRepExecObj = Cast<ITsRepExecObject>(InActor);
			!TsRepExecObj || !TsRepExecObj->IsRegisterFinish())
		{
			FTsRep::Thread()[ERepFun_Main]->PushObjNetGUIDPairData(FTsRepUtils::GetUniqueID(InActor), GUIDPairData);
		}

		{
			SCOPE_CYCLE_COUNTER(STAT_TsRep_RPC_Push);
			if (EnsureAlwaysMsgf(OwnerPlayerUniqueId > 0, TEXT("%s(%s) have no valid Owner(OwnerPlayerUniqueId == %d) while pending to send ClientRPC to %s."),
				*InRPCFoundFunction->GetName(),
				InActor ? *InActor->GetName() : TEXT("NAN"),
				OwnerPlayerUniqueId, InActor ? *InActor->GetName() : TEXT("NAN")))
			{
				FTsRep::Thread()[ERepFun_RPCs]->PushObjClientRPCData(
					OwnerPlayerUniqueId,  // Reuse cached value instead of calling GetUniqueNumberFromObj(Obj) again
					FTsRepUtils::GetUniqueID(InActor),
					FunctionIndex,
					TsRepWriter.GetData(),
					TsRepWriter.GetDataSize(),
					Reliability,
					NetGUIDs
					TSREP_DEBUG_STR_TAIL(FString::Printf(TEXT("%s(%llu):%s"), *ObjName, ActorNetGUID.ObjectId, *InRPCFoundFunction->GetName())));
			}
		}
		return;
	}

	if (InRPCFoundFunction->HasAnyFunctionFlags(FUNC_NetServer))
	{
		SCOPE_CYCLE_COUNTER(STAT_TsRep_RPC_DoExec_NetServer);

		SCOPE_CYCLE_COUNTER(STAT_TsRep_RPC_Push);
		// Reuse cached ActorNetGUID instead of calling GUIDCache->GetNetGUID twice
		const ETsRPCDataType ServerRPCType = FTsRPCTypeHelper_SelectCompactTier(TsRPC_ObjServer, ActorNetGUID.ObjectId);
		const EServerRawDataType ServerRawType = FTsRPCTypeHelper_ToServerRawDataType(ServerRPCType, Reliability);
		TArray<uint8> BufferValue = FTsRepRPCArchive::GenerateRPCDataBuffer(ServerRawType, ActorNetGUID, FunctionIndex, TsRepWriter.GetBuffer(), TsRepWriter.GetDataSize());
		FTsRep::Thread()[ERepFun_Main]->ClientSendServerRPC(FTsRep::Thread()[ERepFun_Main]->ServerPort.Load(), Msg_ObjServerRPC, ActorNetGUID, FunctionIndex, BufferValue, Reliability);
		return;
	}

	check(0)
}

FNetworkGUID FTsRepRPC::EnsureNetGUID(UObject* Obj)
{
	if (!IsRunningDedicatedServer() || !IsValid(Obj))
	{
		return FNetworkGUID();
	}

	UGameNetDriver* NetDriver = Cast<UGameNetDriver>(FTsRep::Cache().NetDriver);
	if (!NetDriver || !NetDriver->GuidCache.IsValid())
	{
		return FNetworkGUID();
	}

	return NetDriver->GuidCache->GetOrAssignNetGUID(Obj);
}

namespace
{
	void DestroyDeferredRPCParameterValues(const UFunction* Function, void* Data)
	{
		if (!Function || !Data)
		{
			return;
		}

		for (const FProperty* Property = Function->PropertyLink; Property; Property = Property->PropertyLinkNext)
		{
			if (Property->HasAnyPropertyFlags(CPF_Parm) &&
				!Property->HasAnyPropertyFlags(CPF_IsPlainOldData | CPF_NoDestructor))
			{
				Property->DestroyValue_InContainer(Data);
			}
		}
	}

	// Condition-task retries outlive the caller's parameter block. A byte copy is not
	// sufficient for FString, TArray, or other owning reflected values because it only
	// copies their headers. Keep a fully initialized, property-wise deep copy alive until
	// the retry executes or is discarded.
	class FDeferredRPCParameterBlock final : public FGCObject
	{
	public:
		FDeferredRPCParameterBlock(const UFunction* InFunction, const uint8* InSource)
			: Function(const_cast<UFunction*>(InFunction))
		{
			if (!Function || Function->PropertiesSize <= 0)
			{
				return;
			}

			Data = static_cast<uint8*>(FMemory::Malloc(Function->PropertiesSize, Function->GetMinAlignment()));
			Function->InitializeStruct(Data);
			if (InSource)
			{
				for (const FProperty* Property = Function->PropertyLink; Property; Property = Property->PropertyLinkNext)
				{
					if (Property->HasAnyPropertyFlags(CPF_Parm))
					{
						Property->CopyCompleteValue_InContainer(Data, InSource);
					}
				}
			}
		}

		~FDeferredRPCParameterBlock()
		{
			if (Data)
			{
				DestroyDeferredRPCParameterValues(Function.Get(), Data);
				FMemory::Free(Data);
			}
		}

		uint8* GetData() const
		{
			return Data;
		}

		UFunction* GetFunction() const
		{
			return Function.Get();
		}

		virtual void AddReferencedObjects(FReferenceCollector& Collector) override
		{
			Collector.AddReferencedObject(Function);
			if (Function && Data)
			{
				Collector.AddPropertyReferences(Function.Get(), Data);
			}
		}

		virtual FString GetReferencerName() const override
		{
			return TEXT("FDeferredRPCParameterBlock");
		}

	private:
		TObjectPtr<UFunction> Function = nullptr;
		uint8* Data = nullptr;
	};
}

void FTsRepRPC::QueueNative(UObject* Object, UFunction* Function, ERPCCondition Condition,
	const void* const* Sources, int32 Count)
{
	if (!FTsRep::IsValid() || !ensure(Count == Function->NumParms)) return;
	// Reflection supplies the true offsets and alignment. Copy owning values before
	// returning to the caller and keep referenced objects alive through dispatch.
	auto Frame = MakeShared<FDeferredRPCParameterBlock>(Function, nullptr);
	int32 Index = 0;
	for (TFieldIterator<FProperty> It(Function, EFieldIterationFlags::None); It; ++It)
	{
		const FProperty* Field = *It;
		if (!Field->HasAnyPropertyFlags(CPF_Parm)) continue;
		if (!ensure(Index < Count && !Field->HasAnyPropertyFlags(CPF_ReturnParm))) return;
		void* Dest = Field->ContainerPtrToValuePtr<void>(Frame->GetData());
		Field->CopyCompleteValue(Dest, Sources[Index++]);
	}
	if (!ensure(Index == Count)) return;

	AsyncTask(ENamedThreads::GameThread, [Target = TWeakObjectPtr<UObject>(Object), Frame, Condition]()
	{
		if (UObject* Live = Target.Get(); Live && FTsRep::IsValid())
		{
			FTsRep::RPC().Exec(Live, Frame->GetFunction(), Frame->GetData(), Condition);
		}
	});
}

void FTsRepRPC::Exec(UObject* Obj, const UFunction* InRPCFoundFunction, uint8* InParamMemoryBlock, ERPCCondition LifetimeCondition)
{
	SCOPE_CYCLE_COUNTER(STAT_TsRep_RPC_Exec);
	check(IsInGameThread());
	if (!IsValid(Obj) || !InRPCFoundFunction || (InRPCFoundFunction->ParmsSize > 0 && !InParamMemoryBlock))
	{
		ensureMsgf(false, TEXT("Invalid RPC execution input. Object:%p Function:%p Params:%p"), Obj, InRPCFoundFunction, InParamMemoryBlock);
		return;
	}

	// Check if object is ready for replication (small scope to measure check cost)
	{
		SCOPE_CYCLE_COUNTER(STAT_TsRep_RPC_CheckReady);
		auto IsObjectReady = [](UObject* InObj) -> bool
		{
			UGameNetDriver* NetDriver = Cast<UGameNetDriver>(FTsRep::Cache().NetDriver);
			return NetDriver && NetDriver->GuidCache->NetGUIDLookup.Contains(InObj);
		};

		if (!IsObjectReady(Obj))
		{
			// A dedicated server can assign the object's stable NetGUID immediately. This updates
			// both GuidCache lookup maps, allowing the RPC to execute in the same frame instead
			// of unnecessarily waiting for a condition-task retry.
			EnsureNetGUID(Obj);

			if (IsObjectReady(Obj))
			{
				SCOPE_CYCLE_COUNTER(STAT_TsRep_RPC_DoExec);
				DoTsRepExec(Obj, InRPCFoundFunction, InParamMemoryBlock, LifetimeCondition);
				return;
			}

			// The NetGUID still cannot be resolved - schedule a retry via condition task.
			SCOPE_CYCLE_COUNTER(STAT_TsRep_RPC_Schedule);
			TSharedPtr<FDeferredRPCParameterBlock> BlockData =
				MakeShared<FDeferredRPCParameterBlock>(InRPCFoundFunction, InParamMemoryBlock);
			TWeakObjectPtr<UObject> WeakObj = Obj;
			const FString FunctionName = InRPCFoundFunction->GetName();

			FTsRep::Task().AddConditionTask(
				[WeakObj, IsObjectReady]() { return WeakObj.IsValid() ? IsObjectReady(WeakObj.Get()) : false; },
				[WeakObj, BlockData, LifetimeCondition]()
				{
					if (WeakObj.IsValid())
					{
						if (UFunction* DeferredFunction = BlockData->GetFunction(); IsValid(DeferredFunction))
						{
							DoTsRepExec(WeakObj.Get(), DeferredFunction, BlockData->GetData(), LifetimeCondition);
						}
					}
				},
				[WeakObj, FunctionName]()
				{
					if (WeakObj.IsValid())
					{
						UE_LOG(LogTsRepThread, Error, TEXT("RPC:%s, Object [%s,%p,IsValid:%d] is not Ready for Replicated(NetGUID no Exists)."),
							*FunctionName, *WeakObj->GetName(), WeakObj.Get(), IsValid(WeakObj.Get()));
					}
				}
#if !UE_BUILD_SHIPPING
				, FString::Printf(TEXT("FTsRepRPC::Exec Retry RPC:%s for Object:%s"), *FunctionName, WeakObj.IsValid() ? *WeakObj->GetName() : TEXT("InvalidObj"))
#endif
				, GRPCAsyncConditionTaskRetryCount);
			return;
		}
	}

	// Object ready - execute immediately (separate stat to attribute time spent calling DoTsRepExec vs other Exec overhead)
	{
		SCOPE_CYCLE_COUNTER(STAT_TsRep_RPC_DoExec);
		DoTsRepExec(Obj, InRPCFoundFunction, InParamMemoryBlock, LifetimeCondition);
	}
}

void FTsRepRPC::RegisterNetGUID(UObject* TargetObj, UObject* OpObj)
{
	if (TargetObj && OpObj)
	{
		ITsRepExecObject* InTsRepObj = Cast<ITsRepExecObject>(TargetObj);
		if (!InTsRepObj || InTsRepObj->IsObjNetGUIDRegistered(OpObj))
		{
			return;
		}
		auto NetGUIDs = FTsRepUtils::GetNetGUIDsBy(OpObj);
		if (NetGUIDs.Num() > 0)
		{
			FTsRep::Thread()[ERepFun_RPCs]->RegisterNetGUIDsToObjSpecificRPC(FTsRepUtils::GetUniqueID(TargetObj), NetGUIDs);
		}
		// Record this Obj.
		InTsRepObj->SetObjNetGUIDRegistered(OpObj);
	}
}

void FAsyncTaskManager::Tick()
{
	SCOPE_CYCLE_COUNTER(STAT_AsyncTaskManager_Tick_Total);
	TRACE_CPUPROFILER_EVENT_SCOPE(AsyncTaskManager_Tick_Total);
	check(IsInGameThread());

	if (!FTsRep::IsValid()) return;

	UNetDriver* NetDriver = Cast<UNetDriver>(FTsRep::Cache().NetDriver);
	// Do not need to Tick when there's no Client Connections.
	if (!NetDriver || (IsRunningDedicatedServer() && NetDriver->ClientConnections.Num() == 0)) return;
	if (!ensureMsgf(!bIsTicking, TEXT("Reentrant FAsyncTaskManager::Tick is not supported."))) return;

	int32 TasksProcessedThisTick = 0;
	int32 TasksRetriedThisTick = 0;
	int32 TasksFrameGatedThisTick = 0;
	int32 TasksBudgetDeferredThisTick = 0;
	double DrainSecondsThisTick = 0.0;

	{
		TGuardValue<bool> TickingGuard(bIsTicking, true);

		// Drain the cross-thread inbox into the game-thread-local ready queue.
		// The lock is held only for an O(1) array swap, so producer contention is negligible
		// even when AddDelayTask is called at high frequency. Tasks staged here are executed
		// this tick; retries and newly submitted tasks land back in the inbox and run next tick,
		// preserving the previous one-tick staging cadence.
		{
			SCOPE_CYCLE_COUNTER(STAT_AsyncTaskManager_PendingPop);
			TRACE_CPUPROFILER_EVENT_SCOPE(AsyncTaskManager_PendingPop);
			{
				FScopeLock Lock(&IncomingTasksCS);
				Swap(IncomingTasks, IncomingDrainBuffer);
			}
			for (FConditionTask* Task : IncomingDrainBuffer)
			{
				// Idempotent for tasks already tracked at submission time on the game thread.
				TrackTaskID(Task->TaskID);
				ReadyTasks.Add(Task);
			}
			IncomingDrainBuffer.Reset();
		}

		// Null each slot before invoking callbacks so a deferred clear never owns the active task.
		{
			SCOPE_CYCLE_COUNTER(STAT_AsyncTaskManager_TaskPop);
			TRACE_CPUPROFILER_EVENT_SCOPE(AsyncTaskManager_TaskPop);

			// Per-tick drain budget. Checked BETWEEN tasks, so a task already running is never
			// interrupted and a single pathological task can still overshoot the budget; this bounds
			// queue-depth spikes, not per-task cost. Anything not reached carries over via
			// DeferredTasks with FIFO order preserved.
			const double DrainStartSeconds = FPlatformTime::Seconds();
			const double DrainBudgetSeconds = (GAsyncTaskDrainBudgetMs > 0.0f)
				? static_cast<double>(GAsyncTaskDrainBudgetMs) / 1000.0
				: -1.0;
			const int32 MaxTasksThisTick = (GAsyncTaskMaxPerTick > 0) ? GAsyncTaskMaxPerTick : MAX_int32;
			const uint64 CurrentFrame = GFrameCounter;
			bool bBudgetSpent = false;

			DeferredTasks.Reset();
			for (int32 TaskIndex = 0; TaskIndex < ReadyTasks.Num(); ++TaskIndex)
			{
				if (bBudgetSpent)
				{
					// Preserve FIFO and ownership in one copy. Frame gates and
					// lateness stats are evaluated when we resume this suffix.
					const int32 Remaining = ReadyTasks.Num() - TaskIndex;
					DeferredTasks.Append(ReadyTasks.GetData() + TaskIndex, Remaining);
					TasksBudgetDeferredThisTick += Remaining;
					break;
				}
				FConditionTask* Task = ReadyTasks[TaskIndex];
				ReadyTasks[TaskIndex] = nullptr;
				if (!Task)
				{
					continue;
				}

				// Frame gate: a delay task that has not reached its ReadyFrame yet is carried over
				// untouched -- its condition is not evaluated and no try is consumed. This is what
				// makes AddDelayTask's InDelayFrames a real coalescing window.
				if (Task->ReadyFrame > CurrentFrame)
				{
					TasksFrameGatedThisTick++;
					DeferredTasks.Add(Task);
					continue;
				}
				if (Task->bIsDelayTask)
				{
					INC_DWORD_STAT(STAT_AsyncTaskManager_DelayTasksExecuted);
					const uint64 ElapsedFrames = CurrentFrame - Task->SubmittedFrame;
					const uint64 RequestedFrames = static_cast<uint64>(Task->RequestedDelayFrames);
					if (ElapsedFrames > RequestedFrames)
					{
						INC_DWORD_STAT(STAT_AsyncTaskManager_DelayTasksLate);
						INC_DWORD_STAT_BY(STAT_AsyncTaskManager_DelayFramesLate,
							static_cast<int32>(FMath::Min<uint64>(ElapsedFrames - RequestedFrames, MAX_int32)));
					}
				}

				TasksProcessedThisTick++;
				const uint64 TaskID = Task->TaskID;
				bool bTaskCompleted = false;

				{
#if STATS && !UE_BUILD_SHIPPING
					if (FThreadStats::IsCollectingData())
					{
						const FString StatName = FString::Printf(TEXT("AsyncTaskManager DoTask %s"), *Task->DebugName);
						FScopeCycleCounter Counter(FDynamicStats::CreateStatId<FStatGroup_STATGROUP_Game>(StatName));
						bTaskCompleted = Task->DoTask();
					}
					else
#endif
					{
						bTaskCompleted = Task->DoTask();
					}
				}

				// A retry re-enqueues a fresh task with the same ID, so it remains tracked.
				if (bTaskCompleted)
				{
					SCOPE_CYCLE_COUNTER(STAT_AsyncTaskManager_TaskCleanup);
					TRACE_CPUPROFILER_EVENT_SCOPE(AsyncTaskManager_TaskCleanup);
					UntrackTaskID(TaskID);
				}
				else
				{
					TasksRetriedThisTick++;
				}

				delete Task;
				if (bClearRequested)
				{
					break;
				}

				// Re-evaluate the budget for the NEXT task.
				if (TasksProcessedThisTick >= MaxTasksThisTick)
				{
					bBudgetSpent = true;
				}
				else if (DrainBudgetSeconds >= 0.0
					&& (FPlatformTime::Seconds() - DrainStartSeconds) >= DrainBudgetSeconds)
				{
					bBudgetSpent = true;
				}
			}

			DrainSecondsThisTick = FPlatformTime::Seconds() - DrainStartSeconds;

			if (!bClearRequested)
			{
				// Carried-over tasks go back to the head of the ready queue so they stay ahead of
				// anything the inbox stages next tick. ClearInternal owns DeferredTasks too, so a
				// clear requested mid-drain still disposes of them.
				ReadyTasks.Reset();
				Swap(ReadyTasks, DeferredTasks);
			}
		}

		// Process unended tasks only while no callback has requested cancellation.
		if (!bClearRequested)
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(AsyncTaskManager_Final);
			for (int32 i = UnendedConditionalTaskOnGameThread.Num() - 1; i >= 0; --i)
			{
				FConditionTask* Task = UnendedConditionalTaskOnGameThread[i];
				const bool bConditionMet = Task && Task->ConditionFunc && Task->ConditionFunc();
				if (bClearRequested)
				{
					break;
				}
				if (bConditionMet)
				{
					if (Task->ExecuteFunc)
					{
						Task->ExecuteFunc();
					}
					if (bClearRequested)
					{
						break;
					}
					UntrackTaskID(Task->TaskID);
					UnendedConditionalTaskOnGameThread.RemoveAt(i);
					delete Task;
				}
			}
		}
	}

	if (bClearRequested)
	{
		ClearInternal();
	}

	// Update stats after deferred cleanup so canceled tasks are not reported as active.
	SET_DWORD_STAT(STAT_AsyncTaskManager_ActiveTaskCount, ActiveTaskIDs.Num());
	INC_DWORD_STAT_BY(STAT_AsyncTaskManager_TasksProcessed, TasksProcessedThisTick);
	INC_DWORD_STAT_BY(STAT_AsyncTaskManager_TasksRetried, TasksRetriedThisTick);
	INC_DWORD_STAT_BY(STAT_AsyncTaskManager_TasksFrameGated, TasksFrameGatedThisTick);
	INC_DWORD_STAT_BY(STAT_AsyncTaskManager_TasksBudgetDeferred, TasksBudgetDeferredThisTick);
	SET_DWORD_STAT(STAT_AsyncTaskManager_DeferredBacklog, ReadyTasks.Num());
	SET_DWORD_STAT(STAT_AsyncTaskManager_DrainMicroseconds, static_cast<uint32>(DrainSecondsThisTick * 1000000.0));
	{
		FScopeLock Lock(&IncomingTasksCS);
		SET_DWORD_STAT(STAT_AsyncTaskManager_IncomingBacklog, IncomingTasks.Num());
	}
}

void FAsyncTaskManager::EnqueueTask(FConditionTask* Task)
{
	if (!Task)
	{
		return;
	}
	FScopeLock Lock(&IncomingTasksCS);
	IncomingTasks.Add(Task);
}

FConditionTask* FAsyncTaskManager::AddDelayTask(TFunction<void()> InTask
#if !UE_BUILD_SHIPPING
	, const FString& InDebug
#endif
	, int32 InDelayFrames)
{
	// MaxTryCount stays MAX_int32: a delay task's condition is a constant `true`, so it can never
	// take the retry path where MaxTryCount is read. Passing InDelayFrames there (as this used to)
	// was inert and silently discarded the requested delay. The frame gate below is what defers it.
	auto Task = new FConditionTask([](){ return true; }, MoveTemp(InTask), MAX_int32
		, nullptr, 0
#if !UE_BUILD_SHIPPING
		, InDebug
#endif
	);
	const int32 RequestedDelayFrames = FMath::Max(0, InDelayFrames);
	Task->bIsDelayTask = true;
	Task->SubmittedFrame = GFrameCounter;
	Task->RequestedDelayFrames = RequestedDelayFrames;
	Task->ReadyFrame = Task->SubmittedFrame + static_cast<uint64>(RequestedDelayFrames);
	INC_DWORD_STAT(STAT_AsyncTaskManager_DelayTasksScheduled);
	INC_DWORD_STAT_BY(STAT_AsyncTaskManager_DelayFramesRequested, RequestedDelayFrames);
	if (IsInGameThread())
	{
		TrackTaskID(Task->TaskID);
	}
	EnqueueTask(Task);
	return Task;
}

FConditionTask* FAsyncTaskManager::AddConditionTask(TFunction<bool()> InConditionTask, TFunction<void()> InTask, TFunction<void()> InFailedTask
#if !UE_BUILD_SHIPPING
	, const FString& InDebug
#endif
	, int32 InMaxTryCount)
{
	auto Task = new FConditionTask(MoveTemp(InConditionTask), MoveTemp(InTask), InMaxTryCount, MoveTemp(InFailedTask)
		, 0
#if !UE_BUILD_SHIPPING
		, InDebug
#endif
	);
	if (IsInGameThread())
	{
		TrackTaskID(Task->TaskID);
	}
	EnqueueTask(Task);
	return Task;
}

FConditionTask* FAsyncTaskManager::AddConditionTask(TFunction<bool()> InConditionTask, TFunction<void()> InTask
#if !UE_BUILD_SHIPPING
	, const FString& InDebug
#endif
	, int32 InMaxTryCount)
{
	auto Task = new FConditionTask(MoveTemp(InConditionTask), MoveTemp(InTask), InMaxTryCount
		, nullptr, 0
#if !UE_BUILD_SHIPPING
		, InDebug
#endif
	);
	if (IsInGameThread())
	{
		TrackTaskID(Task->TaskID);
	}
	EnqueueTask(Task);
	return Task;
}

FConditionTask* FAsyncTaskManager::AddConditionTask(TFunction<bool()> InConditionTask, TFunction<void()> InTask, TFunction<void()> InFailedTask
#if !UE_BUILD_SHIPPING
	, const FString& InDebug
#endif
	, float InMaxTrySeconds)
{
	// Deadline-based: poll every tick (no throttle), give up once the wall-clock deadline elapses.
	// Frame budget disabled (MAX_int32); the deadline is the sole give-up condition.
	auto Task = new FConditionTask(MoveTemp(InConditionTask), MoveTemp(InTask), MAX_int32, MoveTemp(InFailedTask)
		, 0
#if !UE_BUILD_SHIPPING
		, InDebug
#endif
		);
	Task->DeadlineSeconds = FPlatformTime::Seconds() + static_cast<double>(InMaxTrySeconds);
	if (IsInGameThread())
	{
		TrackTaskID(Task->TaskID);
	}
	EnqueueTask(Task);
	return Task;
}

FConditionTask* FAsyncTaskManager::AddConditionTask(TFunction<bool()> InConditionTask, TFunction<void()> InTask
#if !UE_BUILD_SHIPPING
	, const FString& InDebug
#endif
	, float InMaxTrySeconds)
{
	auto Task = new FConditionTask(MoveTemp(InConditionTask), MoveTemp(InTask), MAX_int32
		, nullptr, 0
#if !UE_BUILD_SHIPPING
		, InDebug
#endif
		);
	Task->DeadlineSeconds = FPlatformTime::Seconds() + static_cast<double>(InMaxTrySeconds);
	if (IsInGameThread())
	{
		TrackTaskID(Task->TaskID);
	}
	EnqueueTask(Task);
	return Task;
}

FConditionTask* FAsyncTaskManager::AddConditionTask(TFunction<bool()> InConditionTask, TFunction<void()> InTask, TFunction<void()> InFailedTask
#if !UE_BUILD_SHIPPING
	, const FString& InDebug
#endif
	, float InMaxTrySeconds, int32 InMaxTryCount)
{
	// Spread InMaxTryCount tries evenly across InMaxTrySeconds (one try every seconds/count).
	// Degenerate count (<=0) disables throttling; the MaxTryCount give-up still fires immediately.
	auto Task = new FConditionTask(MoveTemp(InConditionTask), MoveTemp(InTask), InMaxTryCount, MoveTemp(InFailedTask)
		, 0
#if !UE_BUILD_SHIPPING
		, InDebug
#endif
		);
	Task->TryIntervalSeconds = (InMaxTryCount > 0) ? (static_cast<double>(InMaxTrySeconds) / static_cast<double>(InMaxTryCount)) : -1.0;
	if (IsInGameThread())
	{
		TrackTaskID(Task->TaskID);
	}
	EnqueueTask(Task);
	return Task;
}

FConditionTask* FAsyncTaskManager::AddConditionTask(TFunction<bool()> InConditionTask, TFunction<void()> InTask
#if !UE_BUILD_SHIPPING
	, const FString& InDebug
#endif
	, float InMaxTrySeconds, int32 InMaxTryCount)
{
	auto Task = new FConditionTask(MoveTemp(InConditionTask), MoveTemp(InTask), InMaxTryCount
		, nullptr, 0
#if !UE_BUILD_SHIPPING
		, InDebug
#endif
		);
	Task->TryIntervalSeconds = (InMaxTryCount > 0) ? (static_cast<double>(InMaxTrySeconds) / static_cast<double>(InMaxTryCount)) : -1.0;
	if (IsInGameThread())
	{
		TrackTaskID(Task->TaskID);
	}
	EnqueueTask(Task);
	return Task;
}

FConditionTask* FAsyncTaskManager::AddUnendedConditionTask(TFunction<bool()> InConditionTask, TFunction<void()> InTask
#if !UE_BUILD_SHIPPING
	, const FString& InDebug
#endif
)
{
	check(IsInGameThread());
	auto Task = new FConditionTask(MoveTemp(InConditionTask), MoveTemp(InTask), MAX_int32
		, nullptr, 0
#if !UE_BUILD_SHIPPING
		, InDebug
#endif
	);
	TrackTaskID(Task->TaskID);
	UnendedConditionalTaskOnGameThread.Add(Task);
	return Task;
}

void FAsyncTaskManager::Clear()
{
	check(IsInGameThread());
	if (bIsTicking)
	{
		bClearRequested = true;
		return;
	}
	ClearInternal();
}

void FAsyncTaskManager::ClearInternal()
{
	check(IsInGameThread());
	check(!bIsTicking);

	// Drain the cross-thread inbox under the lock, then dispose everything on the game thread.
	TArray<FConditionTask*> Pending;
	{
		FScopeLock Lock(&IncomingTasksCS);
		Swap(IncomingTasks, Pending);
	}

	auto DeleteTasks = [this](TArray<FConditionTask*>& Tasks)
	{
		for (FConditionTask* Task : Tasks)
		{
			if (Task)
			{
				UntrackTaskID(Task->TaskID);
				delete Task;
			}
		}
		Tasks.Reset();
	};

	DeleteTasks(Pending);
	DeleteTasks(IncomingDrainBuffer);
	DeleteTasks(ReadyTasks);
	DeleteTasks(DeferredTasks);
	DeleteTasks(UnendedConditionalTaskOnGameThread);
	ActiveTaskIDs.Reset();
	bClearRequested = false;
}

bool FAsyncTaskManager::IsTaskRunning(uint64 InTaskID) const
{
	check(IsInGameThread());
	return ActiveTaskIDs.Contains(InTaskID);
}

void FAsyncTaskManager::TrackTaskID(uint64 InTaskID)
{
	check(IsInGameThread());
	ActiveTaskIDs.Add(InTaskID);
}

void FAsyncTaskManager::UntrackTaskID(uint64 InTaskID)
{
	check(IsInGameThread());
	ActiveTaskIDs.Remove(InTaskID);
}

bool FConditionTask::DoTask()
{
	// Rate-limit throttle (optional, FPS-independent): when a try interval is set, spread tries
	// evenly across the time window (InMaxTryCount tries over InMaxTrySeconds => one try every
	// seconds/count). The first try is immediate because LastTryTimeSeconds starts at 0. Paid
	// ONLY when TryIntervalSeconds >= 0; non-throttled tasks skip the clock read entirely, so
	// existing frame-budget callers see zero added cost.
	if (TryIntervalSeconds >= 0.0 && LastTryTimeSeconds > 0.0)
	{
		const double NowSec = FPlatformTime::Seconds();
		if (NowSec - LastTryTimeSeconds < TryIntervalSeconds)
		{
			// Too soon since the last real try. Re-enqueue without consuming a try, invoking the
			// condition, or touching any callback this tick. The manager deletes this moved-from
			// instance; the fresh task will re-check the throttle next tick.
			RecreateForRetry();
			return false;  // will retry, still throttled
		}
	}

	// Increment try counter
	CurrentTryCount++;

	// Record the wall-clock time of this real try so the next one is throttled to the interval.
	if (TryIntervalSeconds >= 0.0)
	{
		LastTryTimeSeconds = FPlatformTime::Seconds();
	}

	bool bConditionMet = false;
	{
		SCOPE_CYCLE_COUNTER(STAT_AsyncTaskManager_TaskCondition);
		TRACE_CPUPROFILER_EVENT_SCOPE(AsyncTaskManager_TaskCondition);
		bConditionMet = ConditionFunc();
	}

	// A condition callback may synchronously request Clear(); do not execute or retry afterward.
	if (FTsRep::Task().IsClearRequested())
	{
		return true;
	}

	if (bConditionMet)
	{
		// Condition met, execute the function
		SCOPE_CYCLE_COUNTER(STAT_AsyncTaskManager_TaskExecute);
		TRACE_CPUPROFILER_EVENT_SCOPE(AsyncTaskManager_TaskExecute);
		ExecuteFunc();
		return true;  // Task completed
	}

	// Do not evaluate another callback or create a retry after cancellation was requested.
	if (FTsRep::Task().IsClearRequested())
	{
		return true;
	}

	// Early-abort predicate (optional): lets a retry give up on a time/load-aware deadline rather
	// than only the frame-count budget. Checked AFTER the condition (so a task that became ready on
	// the same poll still runs) but BEFORE the MaxTryCount / re-enqueue logic.
	const bool bShouldAbortEarly = ShouldAbortFunc && ShouldAbortFunc();
	if (FTsRep::Task().IsClearRequested())
	{
		return true;
	}

	// Wall-clock deadline (optional, FPS-independent): give up once the current time reaches the
	// absolute DeadlineSeconds timestamp. Paid ONLY when DeadlineSeconds >= 0; tasks without a
	// deadline skip the clock read entirely, so existing frame-budget callers see zero added cost.
	bool bDeadlineExpired = false;
	if (DeadlineSeconds >= 0.0)
	{
		bDeadlineExpired = FPlatformTime::Seconds() >= DeadlineSeconds;
	}

	if (bShouldAbortEarly || bDeadlineExpired || CurrentTryCount >= MaxTryCount)
	{
		// We've reached the abort condition (early predicate or max tries), abandon further attempts.
		if (MaxTriesReachedFunc)
		{
			SCOPE_CYCLE_COUNTER(STAT_AsyncTaskManager_TaskExecute);
			TRACE_CPUPROFILER_EVENT_SCOPE(AsyncTaskManager_TaskExecut);
			MaxTriesReachedFunc();
		}
		return true;  // Task completed (failed)
	}

	TRACE_CPUPROFILER_EVENT_SCOPE(AsyncTaskManager_NewTask);
	// Re-enqueue for the next retry, preserving all invariants (ID, try count, throttle state).
	RecreateForRetry();
	return false;  // Task will retry
}

FConditionTask* FConditionTask::RecreateForRetry()
{
	auto NewTask = new FConditionTask(
		MoveTemp(ConditionFunc),
		MoveTemp(ExecuteFunc),
		MaxTryCount,
		MoveTemp(MaxTriesReachedFunc),
		Priority,
#if !UE_BUILD_SHIPPING
		DebugName,
#endif
		CurrentTryCount,
		TaskID);  // Preserve the original task ID
	// Preserve the optional predicates / throttle / deadline state across the retry re-create.
	NewTask->ShouldAbortFunc = MoveTemp(ShouldAbortFunc);
	NewTask->TryIntervalSeconds = TryIntervalSeconds;
	NewTask->LastTryTimeSeconds = LastTryTimeSeconds;
	NewTask->DeadlineSeconds = DeadlineSeconds;
	NewTask->ReadyFrame = ReadyFrame;
	NewTask->SubmittedFrame = SubmittedFrame;
	NewTask->RequestedDelayFrames = RequestedDelayFrames;
	NewTask->bIsDelayTask = bIsDelayTask;
	FTsRep::Task().EnqueueTask(NewTask);
	return NewTask;
}
