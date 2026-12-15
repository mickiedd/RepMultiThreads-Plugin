// Copyright 2026 Mickie Zhou. All Rights Reserved.
// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "TsRepArchive.h"
#include "GameFramework/Pawn.h"
#include <Structs/ServerSideStructs.h>

extern bool GIsTickCompareEnabled;

// Wire-format trace master switch (tsrep.WireTrace.Enable). Defined in RepUtils.cpp. Exported so the
// server send path (TsRep.cpp) and the client receive path (TsRepThread_Client.cpp) can gate on it.
REPMULTITHREADS_API extern bool GTsRepWireTraceEnabled;

// Whole-message CRC16 integrity gates (tsrep.PacketCRC.Validate / tsrep.PacketCRC.Enforce). Defined in
// RepUtils.cpp. Exported so the client receive path (TsRepThread_Client.cpp) can gate the checking (Validate)
// and the drop-on-mismatch decision (Enforce). Cover both Full and reassembled divided packets.
REPMULTITHREADS_API extern bool GTsRepPacketCRCValidate;
REPMULTITHREADS_API extern bool GTsRepPacketCRCEnforce;
// Consecutive-mismatch circuit breaker threshold (tsrep.PacketCRC.BreakerThreshold). 0 disables the breaker.
REPMULTITHREADS_API extern int32 GTsRepPacketCRCBreakerThreshold;
// Consecutive corrupt-marker kick threshold (tsrep.CorruptMarkerKickThreshold). After this many packets
// whose header marker is neither Full nor Divided (a byte the receiver cannot parse — almost always a
// server binary that predates the current wire format), the client gives up and returns to the login/main
// menu instead of staying stuck on a dead session. 0 disables the kick (drop corrupt packets forever).
REPMULTITHREADS_API extern int32 GTsRepCorruptMarkerKickThreshold;
// Unacked-reliable-bunch kick threshold (tsrep.NotAckedKickThreshold). After this many Msg_NetGUIDNotAck
// give-up SAMPLES with no intervening ack (a server the client can't talk to — e.g. an old server that can't
// parse the client's flagged wire packets), the client returns to login. Samples, not raw events: see
// GTsRepNotAckedKickSampleWindowSeconds. 0 disables.
REPMULTITHREADS_API extern int32 GTsRepNotAckedKickThreshold;
// Min seconds between two give-ups that both count toward the kick (tsrep.NotAckedKickSampleWindowSeconds).
// Retry tasks armed together expire together, so without this a single Task::Tick can satisfy any threshold.
// 0 = count every give-up (legacy burst-prone behavior).
REPMULTITHREADS_API extern float GTsRepNotAckedKickSampleWindowSeconds;
// Min wall-clock seconds the no-ack streak must span before the kick fires (tsrep.NotAckedKickMinStreakSeconds),
// on top of the sample threshold. 0 = no duration requirement.
REPMULTITHREADS_API extern float GTsRepNotAckedKickMinStreakSeconds;
// Min no-ack window (tsrep.NotAckedKickStallSeconds, seconds) that must elapse with zero ack activity on the
// local player's own actors before a Msg_NetGUIDNotAck give-up counts toward the incompatible-server kick.
// Gates the kick on a SUSTAINED stall rather than a burst of simultaneously-expiring retry tasks (which a
// healthy server hits for irrelevant/distant/destroyed actors). 0 = always count (legacy behavior).
REPMULTITHREADS_API extern float GTsRepNotAckedKickStallSeconds;
// Max distance (tsrep.NotAckedKickMaxDistance, in meters, 0=disable) from the local player at which an
// unacked give-up still counts toward the kick. Actors far beyond relevance the server legitimately stops
// acking, so they should not accumulate toward "server incompatible". Distance is measured in-world.
REPMULTITHREADS_API extern float GTsRepNotAckedKickMaxDistance;

enum class EServerRawDataType : uint8;
enum ETsNetSerializationParamType : uint8;

struct REPMULTITHREADS_API FUniversalLocationGridData
{
	int64 X;
	int64 Y;
	int64 Z;
	bool operator==(const FUniversalLocationGridData& Other) const
	{
		return X == Other.X && Y == Other.Y && Z == Other.Z;
	}
};

class REPMULTITHREADS_API FTsRepUtils
{
public:
	static FUniversalLocationGridData LocationToGrid(const FVector& InLocation);
	static FBox GridToLocationBounds(const FUniversalLocationGridData& InGridData);
	static void SaveAlwaysRelevancy(uint32 InObjUniqueId);
	static void RemoveAlwaysRelevancy(uint32 InObjUniqueId);
	// The set is thread-local and callers use it synchronously on the current thread. Returning a
	// const view avoids copying the full always-relevant set once per connection.
	static const TSet<uint32>& GetAlwaysRelevancyObjs();
	static FVector GetGridLocationInCenter(uint32 InObjUniqueId);
	static FUniversalLocationGridData GetPlayerGrid(uint64 InPlayerUniqueId);
	static FUniversalLocationGridData GetObjGrid(uint32 InObjUniqueId);
	static void BroadcastNeibourHoodChanged(UWorld* InWorld, const TSet<uint32>& InObjUniqueIds);
	static void BroadcastPawnRepMovement(APawn* InPawn);
	static void SaveObjLocation(UObject* InObj, const FVector& InLocation, bool& OutNeighbourHoodChanged);
	static void SaveObjLocation(uint32 InObjUniqueId, const FVector& InLocation, bool& OutNeighbourHoodChanged);
	static void SaveObjLocation(UObject* InObj, const FVector& InLocation, bool& OutNeighbourHoodChanged, TSet<uint32>& OutOpObjs);
	static void SaveObjLocation(uint32 InObjUniqueId, const FVector& InLocation, bool& OutNeighbourHoodChanged, TSet<uint32>& OutOpObjs);
	static void SavePlayerLocation(uint64 InPlayerUniqueId, const FVector& InLocation, bool& OutNeighbourHoodChanged, TSet<uint32>& OutOpObjs);
	static int32 DebugGetPlayerOccupiedCount(uint64 InPlayerUniqueId);
	static void RemoveLocation(uint32 InObjUniqueId);
	static void RemoveLocation(uint64 InPlayerUniqueId);
	static void ClearLocations();
	static FString GetPlayersGridDebugInfo();
	static FString GetObjectsGridDebugInfo();
	static FString GetObjectPlayerNeighboursInfo();
	static FString GetAlwaysRelevancyObjsInfo();
	static TMap<uint64, FString> GetObjectUniqueIdsNamesMap();
	static TMap<uint64, FVector> GetObjectUniqueIdsLocationsMap();
	static TMap<uint64, FVector> GetPlayerUniqueIdsLocationsMap();
	static void DumpUniversalGridSystem(const FString& InDestinationPath, const FString& InThreadName);
	// Per-thread grid parts only (Players/Objects grid, neighbours, always-relevancy). Reads the
	// FAllocatedLocationGridsData / FObjGUIDCacheData TThreadSingletons, so it MUST be called on a
	// rep thread; the game thread's instances are empty/foreign. Reused by DumpUniversalGridSystem
	// and the combined C_PrintAllRepDiagnostics worker handler.
	static FString BuildUniversalGridSystemString();
	// Global name/location maps read from FTsRep::Cache() (thread-safe, game-thread-callable).
	// Emitted once at the tail of the combined dump so they aren't duplicated per worker.
	static FString BuildUniversalGridGlobalMapsString();
	static bool HasNeighbour(const FVector& InLocation);
	static bool IsNeighbourWith(const FVector& InLocation, const uint64 InPlayerUniqueId);
	static void GetNeighbourObjs(const  FVector& InLocation, TSet<uint32>& OutObjs);
	static bool HasNetConnection(UObject* InObj);
	static FVector GetActorLocation(UObject* InObj);
	static FTransform GetActorTransform(UObject* InObj);
	static bool IsCDO(const UObject* InObj);
	static FString StackToString(const FFrame& Stack, const UFunction* Function);

	static FString GetShortObjName(const FString& InObjName);

	// Client-only: classify a resolved object's ownership relative to the local player by walking the
	// AActor::GetOwner() chain up to its root. Returns 1 (self) if the object is, or is ultimately
	// owned by, the local PlayerController or its Pawn; 2 (other) if it is an actor owned by something
	// else; 3 (unknown) if an object is present but ownership can't be decided (non-actor, no world,
	// or no local PlayerController yet); 0 (n/a) if there is no object at all. Must be called on the
	// game thread — it touches UWorld / actor state.
	static uint8 GetClientRecordOwnerType(const UObject* InObj);

	// Client-only: classify ownership for raw-data payloads that carry no resolvable UObject to walk.
	// Payloads addressed to this specific client are Self (1): PlayerSpecify (per-player private state)
	// and RPC_Client (non-object-bound client RPC on this player's archive). Global is broadcast to all
	// clients and has no ownership meaning, so it stays n/a (0); any other object-less type is 0 too.
	// Same threading rule as the object overload (game thread), though this variant does no actor walking.
	static uint8 GetClientRecordOwnerType(const EServerRawDataType& InRawDataType);

	static bool IsReliableType(const EServerRawDataType& InRawDataType);

	// --- Wire-format trace helpers (gated by tsrep.WireTrace.Enable / GTsRepWireTraceEnabled) ---
	//
	// The router relays the inner packet payload verbatim, so the byte buffer the server hands to
	// FServerBroadcastClientsData::SendBuffer is bit-identical to the buffer the client hands to
	// FTsRepRunnable::ClientReceivePacketData. That makes a CRC32 over the payload a stable
	// cross-process correlation key: log it on both ends and a corrupt datagram observed on the
	// client can be matched to the exact bytes (and the exact bunch composition) the server emitted.
	//
	// ComputeDatagramCRC: FCrc::MemCrc32 over [InData, InSize). Cheap; safe on any buffer.
	static uint32 ComputeDatagramCRC(const void* InData, SIZE_T InSize);

	// ComputeDatagramCRC16: whole-message integrity checksum for the divided-packet path. Reuses UE's
	// proven CRC32 (no hand-rolled table) folded to 16 bits so it fits the 2-byte divided header field.
	// The fold XORs the high and low halves so both contribute — plain truncation would discard half the
	// bits. Server stamps this over the pre-division buffer; client recomputes over the reassembled buffer
	// and compares. Returns 0 for empty input (matches ComputeDatagramCRC). ~1-in-65536 miss rate.
	static uint16 ComputeDatagramCRC16(const void* InData, SIZE_T InSize);

	// DescribeDatagram: decode a *wire* datagram (packet-header byte first, then merged bunches) into
	// a single human-readable line for logging. Emits Size + CRC32, the ETsRepPacketKind marker, and:
	//   - marker == Full (0): walks every bunch, printing [idx Type=.. Size=.. PacketId=..].
	//     Stops and flags DESYNC if a bunch's claimed size overruns the remaining buffer.
	//   - marker == Divided (1): prints DividedID / Position / Count.
	//   - marker  >= 2: flags CORRUPT_MARKER (the exact failure the client hit) — the rest of the
	//     buffer is untrustworthy, so only the hex head is shown.
	// A hex dump of the first MaxHexBytes bytes is always appended so the raw leading bytes can be
	// eyeballed. Purely read-only; never mutates the buffer. Call the same function on both ends so
	// the decoded breakdown is directly comparable.
	static FString DescribeDatagram(const void* InData, SIZE_T InSize, int32 MaxHexBytes = 32);

	static bool IsOtherGameNetConnectionRunning(const UNetConnection* InConn);
	static bool HasConnection(const UObject* InObj);
	static bool IsUniversalRelevancy(const FVector& InLocation1, const FVector& InLocation2);
	static FString GetObjReplicatedName(UObject* InObj);
	static void ExecToGameInstance(const FString& InCmd);
	static void ExecToGameInstance(const FString& InCmd, UWorld* InWorld);

	// Player ID Management
	static void ClearPlayerUniqueIdCaches(const PLAYER_UNIQUE_TYPE InPlayerUnqieuId);
	static void ClearCachesByObjUniqueId(const uint32 InObjUniqueId);
	static PLAYER_UNIQUE_TYPE GetPlayerUniqueId(UObject* InObj);
	static PLAYER_UNIQUE_TYPE GetUniqueNumberFromObj(UObject* InObj);
	static PLAYER_UNIQUE_TYPE GetUniqueNumberFromNetConnection(UNetConnection* InConnection);
	static PLAYER_UNIQUE_TYPE GetUniqueNumberFromClient();
	// Diagnostic lookup of the primary peer endpoint captured when its session registered.
	// The split form brackets IPv6 addresses for callers that append ":<port>".
	// Unknown IDs fall back to "PlayerId=<id>" with port zero.
	static void GetIPAndPortFromUniqueNumber(const PLAYER_UNIQUE_TYPE UniqueNumber, FString& OutIP, uint16& OutPort);
	static FString GetIPAndPortFromUniqueNumber(const PLAYER_UNIQUE_TYPE UniqueNumber);

	// Process-global one-shot guard shared by every IncompatibleServer kick path (corrupt-marker,
	// bunch-desync in TsRepThread_Client, unacked-reliable in GameNetDriver). Guarantees only the
	// FIRST kick fires `ClientReturnToMainMenu IncompatibleServer` per Main runnable lifecycle so the client doesn't
	// get a second popup replacing the first (the three paths each had their own per-connection guard,
	// so a second path could still fire after the first). Re-armed only when a new Main runnable is
	// initialized. Process-global (file-static) so it survives game instance destruction/recreation
	// during the return-to-login restart.
	static bool IsIncompatibleServerKickSent();
	// Atomically claims the process-wide one-shot. Returns true only to the thread that changed the
	// state from clear to sent; callers must queue the return-to-menu action only on true.
	static bool TryMarkIncompatibleServerKickSent();
	static void MarkIncompatibleServerKickSent();
	static void ClearIncompatibleServerKickSent();

	// Replications LOD
	static float CalculateReplicationLODFactor(PLAYER_UNIQUE_TYPE InPlayerUniqueId, OBJECT_UNIQUE_TYPE InObjectUniqueId, bool bIsRPC);

	static bool IsRelevancyFor(const PLAYER_UNIQUE_TYPE PlayerUniqueID, const OBJECT_UNIQUE_TYPE InObjUniqueId, bool& bOutNewlyAdded);
	// Same implementation as the normal API; compile-time specialization removes diagnostic
	// writes from the normal path. Caller owns the result and aggregates it once per worker tick.
	static bool IsRelevancyForCachedDiagnostic(PLAYER_UNIQUE_TYPE PlayerUniqueID, OBJECT_UNIQUE_TYPE InObjUniqueId,
		const FTsRepNetGUIDPairData& InObjPair, const FVector* InPlayerLocation, bool& bOutNewlyAdded,
		struct FTsRepRelevancyDiagnostic& OutDiagnostic);

	// Hot-loop form of IsRelevancyFor for callers that already hold the object's
	// FObjGUIDCacheData entry and the player's location. Identical result to the by-id version;
	// it just avoids re-resolving inputs the caller already has:
	//   - InObjPair replaces ~6 ObjectGUIDLookupMap lookups (relevancy / parent / cull distance).
	//   - InPlayerLocation replaces a PlayerLocationList RWLock-guarded Find per call (the value is
	//     loop-invariant per player, so the per-object lookup was pure overhead). Pass nullptr when
	//     the player has no cached location; distance relevancy is then skipped exactly as the by-id
	//     version does on a PlayerLocationList miss.
	// The pointer must not outlive an insertion into ObjectGUIDLookupMap - see FObjGUIDCacheData::Find.
	static bool IsRelevancyForCached(const PLAYER_UNIQUE_TYPE PlayerUniqueID, const OBJECT_UNIQUE_TYPE InObjUniqueId,
		const FTsRepNetGUIDPairData& InObjPair, const FVector* InPlayerLocation, bool& bOutNewlyAdded);

	static bool IsNetRelevantFor(const AActor* Actor, PLAYER_UNIQUE_TYPE InPlayerUniqueId);

	static void Debug(const FString& InStr);

	static FString SaveToFile(const FString& InFileName, const FString& InContent, const FString& InDestinationPath = TEXT(""));

	static FNetworkGUID GetOuterNetGUID(const FNetworkGUID& InNetGUID);

	static UPackageMap* GetPackageMap(UObject* InObj);

	static FNetworkGUID GetNetGUID(UObject* InObj);

	static TArray<FTsRepNetGUIDPairData> GetNetGUIDsBy(UObject* InObj);

	// Builds the canonical TsRep wire layout: object RPCs sorted by name, followed by actor
	// components sorted by object name, with one global first-name-wins deduplication set.
	static uint16 GetRPCFunctionIndex(UObject* InObj, const UFunction* RPCFunction, bool& bOutFound);

	// Resolves both the function and the actor/component that must execute it.
	static bool GetRPCFunctionByIndex(UObject* InObj, uint32 InFunctionIndex, UObject*& OutExecutionObject, UFunction*& OutFunction);

	// Compatibility wrapper for callers that only need the function.
	static UFunction* GetRPCFunctionByIndex(UObject* InObj, uint32 InFunctionIndex);

	// Dynamic RPC registration changes every alphabetically later wire index. Thread-local caches
	// compare this generation and clear themselves lazily after invalidation.
	static uint32 GetRPCLayoutGeneration();
	static void InvalidateRPCFunctionLayout();

	static UObject* GetObjectFromNetGUID(int64 InNetGUID);

	// Dumps what the engine GuidCache + the live UObject know about a NetGUID (acked/registered/
	// pending + ObjectLookup PathName + resolved UObject + ComponentOwner). UObject-touching, so it
	// must run on the GAME THREAD. The project-side relevancy/tracking view lives in the per-thread
	// FObjGUIDCacheData and is NOT included here — call DumpNetGUIDEntryRepThreadPart on a rep thread
	// for the matching replication worker data.
	static FString DumpNetGUIDEntry(int64 InNetGUID);

	// The FObjGUIDCacheData (per-thread singleton) portion of the dump: Relevancy / PerPlayer /
	// Outer. MUST be invoked on a rep thread (where FObjGUIDCacheData is populated and where the
	// send paths run) — invoked from the Exec_DumpNetGUIDEntry handler. Reading it on the game thread
	// inspects an empty/foreign instance and falsely reports "not tracked".
	static FString DumpNetGUIDEntryRepThreadPart(int64 InNetGUID);

	// Audits FObjGUIDCacheData for forward/reverse map drift: every ObjectGUIDLookupMap entry must
	// have a matching ObjectUniqueIdLookupMap[NetGUID]==ObjUniqueId and vice-versa. Returns a
	// summary string with the drift count and a sample of offenders. After the symmetric-Remove fix
	// this should report 0 drift even after heavy spawn/destroy churn; a non-zero count is a
	// regression. MUST run on a rep thread (per-thread singleton) — invoked from the
	// Exec_AuditNetGUIDMaps handler, not directly from the game thread.
	static FString AuditNetGUIDMaps(int32 InMaxSamples = 20);

	static uint32 GetUniqueID(UObject* InObj);

	static uint32 GetUniqueID(const UObject* InObj);
};

class REPMULTITHREADS_API FTsRepBpUtils
{
public:
	// Rep Extends.
	static void PropertyRegister(UObject* InObj);
	static bool ApplyProperty(UObject* Target, const FString& Key, const void* Value, ETsNetSerializationParamType Type);
	static void DoTickCompare(UObject* InObj, TArray<FBlueprintVariableRepData>& BPReps);
	static void DoPush(UObject* InObj, const FString& InKey);
	static void DoNoComparePush(UObject* InObj, const FString& InKey);
	static void DoHandlePlayerLogin(UObject* InObj, APlayerController* NewPlayerController);
};

class REPMULTITHREADS_API FTsRepPlatformUtils
{
public:
	static float GetCurrentProcessCPUUsage();
	static float GetCurrentProcessMemoryUsageMB();
	static float GetCurrentProcessMemoryUsageGB();
	static float GetCurrentProcessPeakMemoryUsageMB();
};

class REPMULTITHREADS_API FTsRepStatUtils
{
public:
	static void UpdateReceivedRecordCount(const FString& MessageType);
};
