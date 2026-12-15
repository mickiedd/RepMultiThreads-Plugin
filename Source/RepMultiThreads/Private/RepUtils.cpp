#include "RepUtils.h"
#include "TsRepArchive3Relevancy.h"
#include "UObject/StructOnScope.h"

#include "TsRep.h"
#include "TsRepArchive.h"
// FTsRepReader_BunchData / EServerRawDataType for the wire-trace DescribeDatagram helper.
#include "TsRepProtocal.h"
#include "TsRepWireCompat.h"
#include "GameFramework/Pawn.h"
#include "GameFramework/PlayerState.h"
#include "Components/ActorComponent.h"
#include "Interfaces/IPv4/IPv4Address.h"
#include "Interfaces/IPv4/IPv4Endpoint.h"
#include "Engine/PackageMapClient.h"
#include "GameNetDriver.h"

#if PLATFORM_WINDOWS
#include "Windows/AllowWindowsPlatformTypes.h"
#include <Windows.h>
#include <Psapi.h>
#include "Windows/HideWindowsPlatformTypes.h"
#endif
#include <GameNetDriver.h>
#include <TsGameInstanceBase.h>
#include <GameNetConnection.h>

DECLARE_CYCLE_STAT(TEXT("TsRepThread GetUniqueNumberFromObj"), STAT_TsRepThread_GetUniqueNumberFromObj, STATGROUP_TsRepThread);
DECLARE_STATS_GROUP(TEXT("Stat RepUtils"), STATGROUP_RepUtils, STATCAT_Advanced);
DECLARE_CYCLE_STAT(TEXT("RepUtils HasNeighbour"), STAT_RepUtils_HasNeighbour, STATGROUP_RepUtils);
DECLARE_CYCLE_STAT(TEXT("RepUtils GetNeighbourObjs"), STAT_RepUtils_GetNeighbourObjs, STATGROUP_RepUtils);
DECLARE_CYCLE_STAT(TEXT("RepUtils SaveLocation Obj"), STAT_RepUtils_SaveLocation_Obj, STATGROUP_RepUtils);
DECLARE_CYCLE_STAT(TEXT("RepUtils SaveLocation"), STAT_RepUtils_SaveLocation, STATGROUP_RepUtils);
DECLARE_CYCLE_STAT(TEXT("RepUtils Neibour Indexed Lookup"), STAT_RepUtils_NeibourIndexedLookup, STATGROUP_RepUtils);
DECLARE_CYCLE_STAT(TEXT("RepUtils IsNetRelevantFor"), STAT_RepUtils_IsNetRelevantFor, STATGROUP_RepUtils);
DECLARE_CYCLE_STAT(TEXT("RepUtils RemoveLocation"), STAT_RepUtils_RemoveLocation, STATGROUP_RepUtils);
DECLARE_CYCLE_STAT(TEXT("RepUtils GetRPCFunctionIndex"), STAT_RepUtils_GetRPCFunctionIndex, STATGROUP_RepUtils);
DECLARE_CYCLE_STAT(TEXT("TsRepThread TickCompare"), STAT_TsRepThread_TickCompare, STATGROUP_TSREP);
DECLARE_CYCLE_STAT(TEXT("TsRepThread IsRelevancyFor"), STAT_TsRepThread_IsRelevancyFor, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("RepUtils Neibour Broadcast Requests"), STAT_RepUtils_NeibourBroadcastRequests, STATGROUP_RepUtils);
DECLARE_DWORD_COUNTER_STAT(TEXT("RepUtils Neibour Requested IDs"), STAT_RepUtils_NeibourRequestedIds, STATGROUP_RepUtils);
DECLARE_DWORD_COUNTER_STAT(TEXT("RepUtils Neibour Index Hits"), STAT_RepUtils_NeibourIndexHits, STATGROUP_RepUtils);
DECLARE_DWORD_COUNTER_STAT(TEXT("RepUtils Neibour Index Misses"), STAT_RepUtils_NeibourIndexMisses, STATGROUP_RepUtils);
DECLARE_DWORD_COUNTER_STAT(TEXT("RepUtils Neibour NonPawn Filtered"), STAT_RepUtils_NeibourNonPawnFiltered, STATGROUP_RepUtils);
DECLARE_DWORD_COUNTER_STAT(TEXT("RepUtils Neibour Objects Queued"), STAT_RepUtils_NeibourObjectsQueued, STATGROUP_RepUtils);
DECLARE_DWORD_COUNTER_STAT(TEXT("RepUtils Player Location Calls"), STAT_RepUtils_PlayerLocationCalls, STATGROUP_RepUtils);
DECLARE_DWORD_COUNTER_STAT(TEXT("RepUtils Player Location Cache Writes"), STAT_RepUtils_PlayerLocationCacheWrites, STATGROUP_RepUtils);
DECLARE_DWORD_COUNTER_STAT(TEXT("RepUtils Player Location Cache Writes Skipped"), STAT_RepUtils_PlayerLocationCacheWritesSkipped, STATGROUP_RepUtils);
DECLARE_DWORD_COUNTER_STAT(TEXT("RepUtils Player Grid Changed"), STAT_RepUtils_PlayerGridChanged, STATGROUP_RepUtils);
DECLARE_DWORD_COUNTER_STAT(TEXT("RepUtils Player Grid Unchanged"), STAT_RepUtils_PlayerGridUnchanged, STATGROUP_RepUtils);
DECLARE_DWORD_COUNTER_STAT(TEXT("RepUtils Connection ID Cache Hits"), STAT_RepUtils_ConnectionIdCacheHits, STATGROUP_RepUtils);
DECLARE_DWORD_COUNTER_STAT(TEXT("RepUtils Connection ID Slow Parses"), STAT_RepUtils_ConnectionIdSlowParses, STATGROUP_RepUtils);
DECLARE_DWORD_COUNTER_STAT(TEXT("RepUtils Relevancy Connections Scanned"), STAT_RepUtils_RelevancyConnectionsScanned, STATGROUP_RepUtils);
DECLARE_DWORD_COUNTER_STAT(TEXT("RepUtils Relevancy Connection Matches"), STAT_RepUtils_RelevancyConnectionMatches, STATGROUP_RepUtils);
DECLARE_DWORD_COUNTER_STAT(TEXT("RepUtils Relevancy Connection Misses"), STAT_RepUtils_RelevancyConnectionMisses, STATGROUP_RepUtils);

static TAtomic<uint32> GRPCLayoutGeneration { 1 };

bool GIsTickCompareEnabled = true;
FAutoConsoleVariableRef CVarIsTickCompareEnabled(
	TEXT("tsrep.IsTickCompareEnabled"),
	GIsTickCompareEnabled,
	TEXT("If enabled, will call TickCompare() on dedicated server for TsRepObjects.")
);

int32 GSavePlayerObjRelevancyDelayFrames = 5;
FAutoConsoleVariableRef CVarSavePlayerObjRelevancyDelayFrames(
	TEXT("tsrep.SavePlayerObjRelevancyDelayFrames"),
	GSavePlayerObjRelevancyDelayFrames,
	TEXT("Number of frames to delay before saving player object relevancy data to Space Grids System.")
);

float GUniversalRelevancyDistanceSquare = 2500000000.0f;
FAutoConsoleVariableRef CVarUniversalRelevancyDistanceSquare(
	TEXT("tsrep.UniversalRelevancyDistanceSquare"),
	GUniversalRelevancyDistanceSquare,
	TEXT("Will replicate universal object properties within this distance square value.")
);

bool GIsGridSystemDebugEnabled = false;
FAutoConsoleVariableRef CVarIsGridSystemDebugEnabled(
	TEXT("tsrep.IsGridSystemDebugEnabled"),
	GIsGridSystemDebugEnabled,
	TEXT("If enabled, will heavily log.")
);

bool GIsIndividualRelevancyCalculationEnabled = false;
FAutoConsoleVariableRef CVarIsIndividualRelevancyCalculationEnabled(
	TEXT("tsrep.IsIndividualRelevancyCalculationEnabled"),
	GIsIndividualRelevancyCalculationEnabled,
	TEXT("If enabled, Only calculation relevancy inside worker threads, abandon/ignore the use of GameThread's IsNetRelevancyFor methods.")
);

bool GIsRelevancyDistanceCalculationEnabled = true;
FAutoConsoleVariableRef CVarIsRelevancyDistanceCalculationEnabled(
	TEXT("tsrep.IsRelevancyDistanceCalculationEnabled"),
	GIsRelevancyDistanceCalculationEnabled,
	TEXT("If disable, will calculation no distance for each player-object pair.")
);

bool GIsBlockAllRelevancyEnabled = false;
FAutoConsoleVariableRef CVarIsBlockAllRelevancyEnabled(
	TEXT("debug.IsBlockAllRelevancyEnabled"),
	GIsBlockAllRelevancyEnabled,
	TEXT("If enabled, will block all relevancy checks and return false.")
);

// Declared in TsRepThread_Server.cpp (tsrep.ObjPlayerPerObjectStat.Enable). Shared with the
// ServerTickArchive3.3/3.4/3.5/3.5.1 scopes so the whole per-(player, object) stat group -- of which
// STAT_TsRepThread_IsRelevancyFor below is a member -- switches on and off together.
extern int32 GObjPlayerPerObjectStatEnable;

bool GTsRepPropertiesSetDebugEnabled = false;
FAutoConsoleVariableRef CVarTsRepPropertiesSetDebugEnabled(
	TEXT("debug.TsRepPropertiesSetDebugEnabled"),
	GTsRepPropertiesSetDebugEnabled,
	TEXT("If enabled, Log this TsRep Property.")
);

float GRelevancyVisibleDistance = 150000.0; // 155000 units for objects with relevancy
FAutoConsoleVariableRef CVarRelevancyVisibleDistance(
	TEXT("tsrep.RelevancyVisibleDistance"),
	GRelevancyVisibleDistance,
	TEXT("Visible distance for objects that have relevancy or parent relevancy.")
);

// Cached reciprocal for performance optimization (multiplication is faster than division)
static float GGridBoxLengthReciprocal = 1.0f / 1000000.0f;

// Custom setter to update reciprocal when console variable changes
static void OnGridBoxLengthChanged(IConsoleVariable* Var)
{
	const float NewValue = Var->GetFloat();
	if (NewValue != 0.0f)
	{
		GGridBoxLengthReciprocal = 1.0f / NewValue;
	}
	else
	{
		GGridBoxLengthReciprocal = 0.0f;
	}
}

float GGridBoxLength = 1000000.0f; // 10 KM
FAutoConsoleVariableRef CVarGridBoxLength(
	TEXT("tsrep.GridBoxLength"),
	GGridBoxLength,
	TEXT("Base on this value, divided the space with boxes."),
	FConsoleVariableDelegate::CreateStatic(&OnGridBoxLengthChanged)
);

bool GIsReplicationLODEnabled = true;
FAutoConsoleVariableRef CVarIsReplicationLODEnabled(
	TEXT("tsrep.IsReplicationLODEnabled"),
	GIsReplicationLODEnabled,
	TEXT("If enabled, will use Replication LOD system to optimize replication based on distance to player. "
	     "Scales per-object update frequency by distance so far/irrelevant objects cost far less, "
	     "removing most of the load before the per-connection time budget has to drop updates.")
);

// NOTE: thresholds MUST be monotonically increasing (Level2 < Level3 < Level4).
// CalculateReplicationLODFactor cascades Distance <= Level2 -> Level3 -> Level4,
// so a non-monotonic set makes intermediate branches unreachable.
// Distances are in Unreal units (cm): 100000 = 1m*1000 = 1km.
int32 GReplicationLODLevel2Threshold = 100000; // within 1km -> full rate (Level1 factor)
FAutoConsoleVariableRef CVarReplicationLODLevel2Threshold(
	TEXT("tsrep.ReplicationLODLevel2Threshold"),
	GReplicationLODLevel2Threshold,
	TEXT("Distance (uu) below which properties replicate at LOD Level 1 (full rate). Must be < Level3Threshold.")
);

int32 GReplicationLODLevel3Threshold = 300000; // within 3km -> Level2 factor
FAutoConsoleVariableRef CVarReplicationLODLevel3Threshold(
	TEXT("tsrep.ReplicationLODLevel3Threshold"),
	GReplicationLODLevel3Threshold,
	TEXT("Distance (uu) below which properties replicate at LOD Level 2. Must be in (Level2Threshold, Level4Threshold).")
);

int32 GReplicationLODLevel4Threshold = 600000; // within 6km -> Level3 factor, beyond -> Level4 factor
FAutoConsoleVariableRef CVarReplicationLODLevel4Threshold(
	TEXT("tsrep.ReplicationLODLevel4Threshold"),
	GReplicationLODLevel4Threshold,
	TEXT("Distance (uu) below which properties replicate at LOD Level 3; beyond this, LOD Level 4. Must be > Level3Threshold.")
);

int32 GRPCLODLevel2Threshold = 100000; // within 1km -> full rate
FAutoConsoleVariableRef CVarRPCLODLevel2Threshold(
	TEXT("tsrep.RPCLODLevel2Threshold"),
	GRPCLODLevel2Threshold,
	TEXT("Distance (uu) below which RPCs replicate at LOD Level 1 (full rate). Must be < RPCLevel3Threshold.")
);

int32 GRPCLODLevel3Threshold = 300000; // within 3km -> Level2 factor
FAutoConsoleVariableRef CVarRPCLODLevel3Threshold(
	TEXT("tsrep.RPCLODLevel3Threshold"),
	GRPCLODLevel3Threshold,
	TEXT("Distance (uu) below which RPCs replicate at LOD Level 2. Must be in (RPCLevel2Threshold, RPCLevel4Threshold).")
);

int32 GRPCLODLevel4Threshold = 600000; // within 6km -> Level3 factor, beyond -> Level4 factor
FAutoConsoleVariableRef CVarRPCLODLevel4Threshold(
	TEXT("tsrep.RPCLODLevel4Threshold"),
	GRPCLODLevel4Threshold,
	TEXT("Distance (uu) below which RPCs replicate at LOD Level 3; beyond this, LOD Level 4. Must be > RPCLevel3Threshold.")
);

int32 GNeighbourHoodChangedBroadcastDelayFrames = 30;
FAutoConsoleVariableRef CVarNeighbourHoodChangedBroadcastDelayFrames(
	TEXT("tsrep.NeighbourHoodChangedBroadcastDelayFrames"),
	GNeighbourHoodChangedBroadcastDelayFrames,
	TEXT("Number of frames to delay before broadcasting neighbourhood changed events to prevent excessive broadcasts.")
);

bool GNeighbourHoodChangedPawnOnly = true;
FAutoConsoleVariableRef CVarNeighbourHoodChangedPawnOnly(
	TEXT("tsrep.NeighbourHoodChangedPawnOnly"),
	GNeighbourHoodChangedPawnOnly,
	TEXT("Only queue pawn objects for neighbourhood-change notifications.")
);

float GReplicationLODLevel1Factor = 1.0f;
FAutoConsoleVariableRef CVarReplicationLODLevel1Factor(
	TEXT("tsrep.ReplicationLODLevel1Factor"),
	GReplicationLODLevel1Factor,
	TEXT("Replication factor for LOD Level 1. Objects within Level 1 threshold will be replicated at this rate.")
);

float GReplicationLODLevel2Factor = 0.1f;
FAutoConsoleVariableRef CVarReplicationLODLevel2Factor(
	TEXT("tsrep.ReplicationLODLevel2Factor"),
	GReplicationLODLevel2Factor,
	TEXT("Replication factor for LOD Level 2. Objects within Level 2 threshold but beyond Level 1 will be replicated at this rate.")
);

float GReplicationLODLevel3Factor = 0.01f;
FAutoConsoleVariableRef CVarReplicationLODLevel3Factor(
	TEXT("tsrep.ReplicationLODLevel3Factor"),
	GReplicationLODLevel3Factor,
	TEXT("Replication factor for LOD Level 3. Objects beyond Level 2 threshold will be replicated at this rate.")
);

float GReplicationLODLevel4Factor = 0.001f;
FAutoConsoleVariableRef CVarReplicationLODLevel4Factor(
	TEXT("tsrep.ReplicationLODLevel4Factor"),
	GReplicationLODLevel4Factor,
	TEXT("Replication factor for LOD Level 4. Objects beyond Level 3 threshold will be replicated at this rate.")
);

float GRPCLODLevel1Factor = 1.0f;
FAutoConsoleVariableRef CVarRPCLODLevel1Factor(
	TEXT("tsrep.RPCLODLevel1Factor"),
	GRPCLODLevel1Factor,
	TEXT("Replication factor for RPCs at LOD Level 1. Objects within Level 1 threshold will be replicated at this rate.")
);

float GRPCLODLevel2Factor = 0.1f;
FAutoConsoleVariableRef CVarRPCLODLevel2Factor(
	TEXT("tsrep.RPCLODLevel2Factor"),
	GRPCLODLevel2Factor,
	TEXT("Replication factor for RPCs at LOD Level 2. Objects within Level 2 threshold but beyond Level 1 will be replicated at this rate.")
);

float GRPCLODLevel3Factor = 0.01f;
FAutoConsoleVariableRef CVarRPCLODLevel3Factor(
	TEXT("tsrep.RPCLODLevel3Factor"),
	GRPCLODLevel3Factor,
	TEXT("Replication factor for RPCs at LOD Level 3. Objects beyond Level 2 threshold will be replicated at this rate.")
);

float GRPCLODLevel4Factor = 0.001f;
FAutoConsoleVariableRef CVarRPCLODLevel4Factor(
	TEXT("tsrep.RPCLODLevel4Factor"),
	GRPCLODLevel4Factor,
	TEXT("Replication factor for RPCs at LOD Level 4. Objects beyond Level 3 threshold will be replicated at this rate.")
);

struct FLocationFreeObjs final : TThreadSingleton<FLocationFreeObjs>
{
	TSet<uint32> Objs;
	void Add(const uint32 InObjUniqueId)
	{
		Objs.Add(InObjUniqueId);
	}
	void Remove(const uint32 InObjUniqueId)
	{
		Objs.Remove(InObjUniqueId);
	}
	bool Contains(const uint32 InObjUniqueId) const
	{
		return Objs.Contains(InObjUniqueId);
	}
	void Clear()
	{
		Objs.Empty();
	}
};

struct FAllocatedLocationGridsData final : TThreadSingleton<FAllocatedLocationGridsData>
{
	TMap<uint64, FUniversalLocationGridData> PlayersToGridsMap;
	TMap<int64, TMap<int64, TMap<int64, TSet<uint64>>>> GridsToPlayersMap; // 3-D Hash Map (supports negative coordinates).
	TMap<uint32, FUniversalLocationGridData> ObjectsToGridsMap;
	TMap<int64, TMap<int64, TMap<int64, TSet<uint32>>>> GridsToObjectsMap; // 3-D Hash Map (supports negative coordinates).

	template<typename IdType, typename IdMapType, typename GridMapType>
	int32 SaveLocationImpl(IdType InId, const FVector& InLocation, IdMapType& IdsToGridsMap, GridMapType& GridsToIdsMap)
	{
		int32 SavedCount = 0;
		const auto NewGridData = FTsRepUtils::LocationToGrid(InLocation);
		if (IdsToGridsMap.Contains(InId) && IdsToGridsMap[InId] == NewGridData)
		{
			// Don't need to Update Location Grids
			return SavedCount;
		}

		// Add GridData to ID
		IdsToGridsMap.Add(InId, NewGridData);

		// Add ID to GridData - Generate all 27 cells in a 3x3x3 cube
		for (int64 OffsetX = -1; OffsetX <= 1; ++OffsetX)
		{
			for (int64 OffsetY = -1; OffsetY <= 1; ++OffsetY)
			{
				for (int64 OffsetZ = -1; OffsetZ <= 1; ++OffsetZ)
				{
					const int64 GridX = NewGridData.X + OffsetX;
					const int64 GridY = NewGridData.Y + OffsetY;
					const int64 GridZ = NewGridData.Z + OffsetZ;
					GridsToIdsMap.FindOrAdd(GridX).FindOrAdd(GridY).FindOrAdd(GridZ).Add(InId);
					++SavedCount;
				}
			}
		}
		return SavedCount;
	}

	template<typename IdType, typename IdMapType, typename GridMapType>
	int32 RemoveGridImpl(IdType InId, IdMapType& IdsToGridsMap, GridMapType& GridsToIdsMap)
	{
		int32 DeletedCount = 0;
		if (IdsToGridsMap.Contains(InId))
		{
			// Remove ID from grid
			auto& [X, Y, Z] = IdsToGridsMap[InId];

			// Remove ID from all 27 cells in the 3x3x3 cube
			for (int64 OffsetX = -1; OffsetX <= 1; ++OffsetX)
			{
				for (int64 OffsetY = -1; OffsetY <= 1; ++OffsetY)
				{
					for (int64 OffsetZ = -1; OffsetZ <= 1; ++OffsetZ)
					{
						const int64 GridX = X + OffsetX;
						const int64 GridY = Y + OffsetY;
						const int64 GridZ = Z + OffsetZ;

						// Remove ID from the set
						if (auto* YMapPtr = GridsToIdsMap.Find(GridX))
						{
							if (auto* ZMapPtr = YMapPtr->Find(GridY))
							{
								if (auto* IdSetPtr = ZMapPtr->Find(GridZ))
								{
									IdSetPtr->Remove(InId);
									++DeletedCount;

									// Clean up empty containers to prevent memory leak
									if (IdSetPtr->Num() == 0)
									{
										ZMapPtr->Remove(GridZ);
										if (ZMapPtr->Num() == 0)
										{
											YMapPtr->Remove(GridY);
											if (YMapPtr->Num() == 0)
											{
												GridsToIdsMap.Remove(GridX);
											}
										}
									}
								}
							}
						}
					}
				}
			}

			// Remove GridData
			IdsToGridsMap.Remove(InId);
		}
		return DeletedCount;
	}

	void SaveObjLocation(const uint32 InObjUniqueId, const FVector& InLocation)
	{
		if (ObjectsToGridsMap.Contains(InObjUniqueId) &&
			ObjectsToGridsMap[InObjUniqueId] == FTsRepUtils::LocationToGrid(InLocation))
		{
			// Don't need to Update Location Grids
			return;
		}
		// Remove existing grid data for this ID
		RemoveGridImpl<uint32,
			TMap<uint32, FUniversalLocationGridData>,
			TMap<int64, TMap<int64, TMap<int64, TSet<uint32>>>>
		>(InObjUniqueId, ObjectsToGridsMap, GridsToObjectsMap);
		SaveLocationImpl<uint32,
			TMap<uint32, FUniversalLocationGridData>,
			TMap<int64, TMap<int64, TMap<int64, TSet<uint32>>>>
		>(InObjUniqueId, InLocation, ObjectsToGridsMap, GridsToObjectsMap);
	}

	int32 SavePlayerLocation(const uint64 InPlayerUniqueId, const FVector& InLocation)
	{
		if (PlayersToGridsMap.Contains(InPlayerUniqueId) &&
			PlayersToGridsMap[InPlayerUniqueId] == FTsRepUtils::LocationToGrid(InLocation))
		{
			// Don't need to Update Location Grids
			return 0;
		}
		int32 RemovedCount = RemoveGridImpl<uint64,
			TMap<uint64, FUniversalLocationGridData>,
			TMap<int64, TMap<int64, TMap<int64, TSet<uint64>>>>
		>(InPlayerUniqueId, PlayersToGridsMap, GridsToPlayersMap);
		if (RemovedCount > 0 && GIsGridSystemDebugEnabled)
		{
			UE_LOG(LogNet, Log, TEXT("%s [Thread:%d] %llu [%d] Location Removed (%d Left)."),
				ANSI_TO_TCHAR(__FUNCTION__),
				FPlatformTLS::GetCurrentThreadId(),
				InPlayerUniqueId,
				RemovedCount,
				DebugGetPlayerOccupiedCount(InPlayerUniqueId));
		}
		return SaveLocationImpl<uint64,
			TMap<uint64, FUniversalLocationGridData>,
			TMap<int64, TMap<int64, TMap<int64, TSet<uint64>>>>
		>(InPlayerUniqueId, InLocation, PlayersToGridsMap, GridsToPlayersMap);
	}

	int32 RemoveGrid(const uint32 InObjUniqueId)
	{
		return RemoveGridImpl<uint32,
			TMap<uint32, FUniversalLocationGridData>,
			TMap<int64, TMap<int64, TMap<int64, TSet<uint32>>>>
		>(InObjUniqueId, ObjectsToGridsMap, GridsToObjectsMap);
	}

	int32 RemoveGrid(const uint64 InPlayerUniqueId)
	{
		return RemoveGridImpl<uint64,
			TMap<uint64, FUniversalLocationGridData>,
			TMap<int64, TMap<int64, TMap<int64, TSet<uint64>>>>
		>(InPlayerUniqueId, PlayersToGridsMap, GridsToPlayersMap);
	}

	bool IsObjectOccupied(const FVector& InLocation) const
	{
		const auto [X, Y, Z] = FTsRepUtils::LocationToGrid(InLocation);
		return GridsToObjectsMap.Contains(X) && GridsToObjectsMap[X].Contains(Y) && GridsToObjectsMap[X][Y].Contains(Z) && GridsToObjectsMap[X][Y][Z].Num() > 0;
	}

	bool IsPlayerOccupied(const FVector& InLocation) const
	{
		const auto [X, Y, Z] = FTsRepUtils::LocationToGrid(InLocation);
		return GridsToPlayersMap.Contains(X) && GridsToPlayersMap[X].Contains(Y) && GridsToPlayersMap[X][Y].Contains(Z) && GridsToPlayersMap[X][Y][Z].Num() > 0;
	}

	int32 DebugGetPlayerOccupiedCount(uint64 InPlayerUniqueId)
	{
		// Iterate through GridsToPlayersMap to find out how many grid cells this player occupies
		// This method can only be triggered while debugging.
		int32 OccupiedCount = 0;

		for (const auto& XPair : GridsToPlayersMap)
		{
			for (const auto& YPair : XPair.Value)
			{
				for (const auto& ZPair : YPair.Value)
				{
					if (ZPair.Value.Contains(InPlayerUniqueId))
					{
						++OccupiedCount;
					}
				}
			}
		}

		return OccupiedCount;
	}

	bool IsOccupiedBy(const FVector& InLocation, const uint64 InPlayerUniqueId)
	{
		const auto [X, Y, Z] = FTsRepUtils::LocationToGrid(InLocation);
		return GridsToPlayersMap.Contains(X) &&
			GridsToPlayersMap[X].Contains(Y) &&
			GridsToPlayersMap[X][Y].Contains(Z) &&
			GridsToPlayersMap[X][Y][Z].Contains(InPlayerUniqueId);
	}

	void OccupiedByObjects(const FVector& InLocation, TSet<uint32>& Result)
	{
		const auto [X, Y, Z] = FTsRepUtils::LocationToGrid(InLocation);

		// OPTIMIZATION: Only check the single grid cell at this location.
		// Objects already register themselves in 26 surrounding grids during SaveLocation,
		// so checking just this cell will find all objects within range.
		// This reduces 27 map lookups to just 3 (X->Y->Z chain).
		const auto* YMapPtr = GridsToObjectsMap.Find(X);
		if (!YMapPtr) return;

		const auto* ZMapPtr = YMapPtr->Find(Y);
		if (!ZMapPtr) return;

		const auto* ObjectSetPtr = ZMapPtr->Find(Z);
		if (ObjectSetPtr && ObjectSetPtr->Num() > 0)
		{
			Result.Append(*ObjectSetPtr);
		}
	}

	FVector GetLocationInCenter(uint32 InObjUniqueId)
	{
		if (ObjectsToGridsMap.Contains(InObjUniqueId))
		{
			const auto& Grid = ObjectsToGridsMap[InObjUniqueId];
			const FBox Bounds = FTsRepUtils::GridToLocationBounds(Grid);
			// Return the center point of the grid cell
			return Bounds.GetCenter();
		}
		return FVector::Zero();
	}

	FUniversalLocationGridData GetPlayerGrid(uint64 InPlayerUniqueId)
	{
		if (PlayersToGridsMap.Contains(InPlayerUniqueId))
		{
			return PlayersToGridsMap[InPlayerUniqueId];
		}
		return { 0, 0, 0 };
	}

	FUniversalLocationGridData GetObjGrid(uint32 InObjUniqueId)
	{
		if (ObjectsToGridsMap.Contains(InObjUniqueId))
		{
			return ObjectsToGridsMap[InObjUniqueId];
		}
		return { 0, 0, 0 };
	}

	FString PlayersToString() const
	{
		FString Result;
		int32 TotalPlayers = 0;
		int32 TotalGridCells = 0;
		TSet<uint64> UniquePlayers;

		Result.Append(FString::Printf(TEXT("=== Players Grid Map Debug Info ===\n")));
		Result.Append(FString::Printf(TEXT("Total Player Entries: %d\n"), PlayersToGridsMap.Num()));

		// Iterate through all grid cells
		for (const auto& XPair : GridsToPlayersMap)
		{
			const int64 X = XPair.Key;
			for (const auto& YPair : XPair.Value)
			{
				const int64 Y = YPair.Key;
				for (const auto& ZPair : YPair.Value)
				{
					const int64 Z = ZPair.Key;
					const TSet<uint64>& Players = ZPair.Value;

					if (Players.Num() > 0)
					{
						TotalGridCells++;
						TotalPlayers += Players.Num();

						// Add to unique players set
						UniquePlayers.Append(Players);

						Result.Append(FString::Printf(TEXT("Grid[%lld, %lld, %lld] -> %d player(s): "), X, Y, Z, Players.Num()));

						// List all player IDs in this grid cell
						int32 PlayerIndex = 0;
						for (const uint64 PlayerID : Players)
						{
							if (PlayerIndex > 0)
							{
								Result.Append(TEXT(", "));
							}

							// Convert player unique ID to IP:Port format if possible
							FString IPPort = FTsRepUtils::GetIPAndPortFromUniqueNumber(PlayerID);
							Result.Append(FString::Printf(TEXT("%llu(%s)"), PlayerID, *IPPort));

							PlayerIndex++;
						}
						Result.Append(TEXT("\n"));
					}
				}
			}
		}

		Result.Append(FString::Printf(TEXT("\n=== Summary ===\n")));
		Result.Append(FString::Printf(TEXT("Occupied Grid Cells: %d\n"), TotalGridCells));
		Result.Append(FString::Printf(TEXT("Unique Players: %d\n"), UniquePlayers.Num()));
		Result.Append(FString::Printf(TEXT("Total Player Instances: %d\n"), TotalPlayers));
		Result.Append(FString::Printf(TEXT("Grid Box Length: %.2f\n"), GGridBoxLength));

		return Result;
	}

	FString ObjectsToString() const
	{
		FString Result;
		int32 TotalObjects = 0;
		int32 TotalGridCells = 0;
		TSet<uint32> UniqueObjects;

		Result.Append(FString::Printf(TEXT("=== Objects Grid Map Debug Info ===\n")));
		Result.Append(FString::Printf(TEXT("Total Object Entries: %d\n"), ObjectsToGridsMap.Num()));

		// Iterate through all grid cells
		for (const auto& XPair : GridsToObjectsMap)
		{
			const int64 X = XPair.Key;
			for (const auto& YPair : XPair.Value)
			{
				const int64 Y = YPair.Key;
				for (const auto& ZPair : YPair.Value)
				{
					const int64 Z = ZPair.Key;
					const TSet<uint32>& Objects = ZPair.Value;

					if (Objects.Num() > 0)
					{
						TotalGridCells++;
						TotalObjects += Objects.Num();

						// Add to unique objects set
						UniqueObjects.Append(Objects);

						Result.Append(FString::Printf(TEXT("Grid[%lld, %lld, %lld] -> %d object(s): "), X, Y, Z, Objects.Num()));

						// List all object IDs in this grid cell
						int32 ObjectIndex = 0;
						for (const uint32 ObjectID : Objects)
						{
							if (ObjectIndex > 0)
							{
								Result.Append(TEXT(", "));
							}

							Result.Append(FString::Printf(TEXT("%u"), ObjectID));

							ObjectIndex++;
						}
						Result.Append(TEXT("\n"));
					}
				}
			}
		}

		Result.Append(FString::Printf(TEXT("\n=== Summary ===\n")));
		Result.Append(FString::Printf(TEXT("Occupied Grid Cells: %d\n"), TotalGridCells));
		Result.Append(FString::Printf(TEXT("Unique Objects: %d\n"), UniqueObjects.Num()));
		Result.Append(FString::Printf(TEXT("Total Object Instances: %d\n"), TotalObjects));
		Result.Append(FString::Printf(TEXT("Grid Box Length: %.2f\n"), GGridBoxLength));

		return Result;
	}

	FString AnalyzeObjectPlayerNeighbours() const
	{
		FString Result;
		TMap<uint32, TSet<uint64>> ObjectToPlayersMap; // Map object ID to set of neighboring player IDs

		Result.Append(FString::Printf(TEXT("=== Object-Player Neighbour Analysis ===\n")));
		Result.Append(FString::Printf(TEXT("Analyzing %d objects for player neighbours...\n\n"), ObjectsToGridsMap.Num()));

		// For each object, find all neighboring players
		for (const auto& ObjPair : ObjectsToGridsMap)
		{
			const uint32 ObjectID = ObjPair.Key;
			const FUniversalLocationGridData& ObjGrid = ObjPair.Value;

			TSet<uint64> NeighbouringPlayers;

			// Check all 27 neighboring grid cells (including the object's own cell)
			for (int64 XOffset = -1; XOffset <= 1; ++XOffset)
			{
				const int64 CheckX = ObjGrid.X + XOffset;
				if (!GridsToPlayersMap.Contains(CheckX)) continue;

				for (int64 YOffset = -1; YOffset <= 1; ++YOffset)
				{
					const int64 CheckY = ObjGrid.Y + YOffset;
					if (!GridsToPlayersMap[CheckX].Contains(CheckY)) continue;

					for (int64 ZOffset = -1; ZOffset <= 1; ++ZOffset)
					{
						const int64 CheckZ = ObjGrid.Z + ZOffset;
						if (!GridsToPlayersMap[CheckX][CheckY].Contains(CheckZ)) continue;

						// Add all players in this neighboring grid cell
						const TSet<uint64>& PlayersInCell = GridsToPlayersMap[CheckX][CheckY][CheckZ];
						NeighbouringPlayers.Append(PlayersInCell);
					}
				}
			}

			// Store the result
			if (NeighbouringPlayers.Num() > 0)
			{
				ObjectToPlayersMap.Add(ObjectID, NeighbouringPlayers);
			}
		}

		// Sort objects by number of neighboring players (descending)
		TArray<TPair<uint32, TSet<uint64>>> SortedObjects;
		for (const auto& Pair : ObjectToPlayersMap)
		{
			SortedObjects.Add(Pair);
		}
		SortedObjects.Sort([](const TPair<uint32, TSet<uint64>>& A, const TPair<uint32, TSet<uint64>>& B)
		{
			return A.Value.Num() > B.Value.Num();
		});

		// Generate detailed report
		Result.Append(FString::Printf(TEXT("Objects with Player Neighbours: %d / %d\n"), SortedObjects.Num(), ObjectsToGridsMap.Num()));
		Result.Append(FString::Printf(TEXT("Objects without Player Neighbours: %d\n\n"), ObjectsToGridsMap.Num() - SortedObjects.Num()));

		// Statistics
		int32 TotalNeighbourConnections = 0;
		TMap<int32, int32> NeighbourCountDistribution; // Count -> Number of objects with that count

		for (const auto& Pair : SortedObjects)
		{
			const int32 NeighbourCount = Pair.Value.Num();
			TotalNeighbourConnections += NeighbourCount;

			int32& Count = NeighbourCountDistribution.FindOrAdd(NeighbourCount, 0);
			Count++;
		}

		Result.Append(FString::Printf(TEXT("=== Statistics ===\n")));
		Result.Append(FString::Printf(TEXT("Total Object-Player Neighbour Connections: %d\n"), TotalNeighbourConnections));
		if (SortedObjects.Num() > 0)
		{
			Result.Append(FString::Printf(TEXT("Average Players per Object: %.2f\n"),
				static_cast<float>(TotalNeighbourConnections) / static_cast<float>(SortedObjects.Num())));
		}

		Result.Append(FString::Printf(TEXT("\n=== Distribution ===\n")));
		TArray<int32> Keys;
		NeighbourCountDistribution.GetKeys(Keys);
		Keys.Sort();
		for (const int32 NeighbourCount : Keys)
		{
			Result.Append(FString::Printf(TEXT("%d player(s): %d object(s)\n"),
				NeighbourCount, NeighbourCountDistribution[NeighbourCount]));
		}

		// Detailed object information
		Result.Append(FString::Printf(TEXT("\n=== Detailed Object Information ===\n")));
		for (const auto& Pair : SortedObjects)
		{
			const uint32 ObjectID = Pair.Key;
			const TSet<uint64>& Players = Pair.Value;
			const FUniversalLocationGridData& ObjGrid = ObjectsToGridsMap[ObjectID];

			Result.Append(FString::Printf(TEXT("\nObject ID: %u\n"), ObjectID));
			Result.Append(FString::Printf(TEXT("  Grid Position: [%lld, %lld, %lld]\n"), ObjGrid.X, ObjGrid.Y, ObjGrid.Z));
			Result.Append(FString::Printf(TEXT("  Player Neighbours: %d\n"), Players.Num()));
			Result.Append(FString::Printf(TEXT("  Players: ")));

			int32 PlayerIndex = 0;
			for (const uint64 PlayerID : Players)
			{
				if (PlayerIndex > 0)
				{
					Result.Append(TEXT(", "));
				}

				FString IPPort = FTsRepUtils::GetIPAndPortFromUniqueNumber(PlayerID);
				Result.Append(FString::Printf(TEXT("%llu(%s)"), PlayerID, *IPPort));

				PlayerIndex++;

				// Line break for readability if too many players
				if (PlayerIndex % 5 == 0 && PlayerIndex < Players.Num())
				{
					Result.Append(TEXT("\n           "));
				}
			}
			Result.Append(TEXT("\n"));
		}

		return Result;
	}

	void Clear()
	{
		PlayersToGridsMap.Empty();
		GridsToPlayersMap.Empty();
		ObjectsToGridsMap.Empty();
		GridsToPlayersMap.Empty();
	}
};

FUniversalLocationGridData FTsRepUtils::LocationToGrid(const FVector& InLocation)
{
	// Use multiplication instead of division for better performance
	// Division by a constant can be 3-10x slower than multiplication on modern CPUs
	const FVector SmallerLocation = InLocation * GGridBoxLengthReciprocal;

	// Use fast float-to-int conversion (truncation towards zero)
	// For better performance, we could use platform-specific intrinsics here if needed
	// But static_cast is generally well-optimized by modern compilers
	return {
		static_cast<int64>(SmallerLocation.X),
		static_cast<int64>(SmallerLocation.Y),
		static_cast<int64>(SmallerLocation.Z)
	};
}

FBox FTsRepUtils::GridToLocationBounds(const FUniversalLocationGridData& InGridData)
{
	// Convert grid coordinates back to world location bounds
	// Returns the bounding box (range) of the grid cell
	// Each grid coordinate represents a box of size GGridBoxLength
	const FVector MinPoint(
		static_cast<double>(InGridData.X) * GGridBoxLength,
		static_cast<double>(InGridData.Y) * GGridBoxLength,
		static_cast<double>(InGridData.Z) * GGridBoxLength
	);

	const FVector MaxPoint(
		static_cast<double>(InGridData.X + 1) * GGridBoxLength,
		static_cast<double>(InGridData.Y + 1) * GGridBoxLength,
		static_cast<double>(InGridData.Z + 1) * GGridBoxLength
	);

	return FBox(MinPoint, MaxPoint);
}

void FTsRepUtils::SaveAlwaysRelevancy(uint32 InObjUniqueId)
{
	SCOPE_CYCLE_COUNTER(STAT_RepUtils_SaveLocation)
	FLocationFreeObjs::Get().Add(InObjUniqueId);
}

void FTsRepUtils::RemoveAlwaysRelevancy(uint32 InObjUniqueId)
{
	SCOPE_CYCLE_COUNTER(STAT_RepUtils_RemoveLocation)
	FLocationFreeObjs::Get().Remove(InObjUniqueId);
}

const TSet<uint32>& FTsRepUtils::GetAlwaysRelevancyObjs()
{
	// The singleton is thread-local; callers must consume this view synchronously on this thread.
	return FLocationFreeObjs::Get().Objs;
}

FVector FTsRepUtils::GetGridLocationInCenter(uint32 InObjUniqueId)
{
	return FAllocatedLocationGridsData::Get().GetLocationInCenter(InObjUniqueId);
}

FUniversalLocationGridData FTsRepUtils::GetPlayerGrid(uint64 InPlayerUniqueId)
{
	return FAllocatedLocationGridsData::Get().GetPlayerGrid(InPlayerUniqueId);
}

FUniversalLocationGridData FTsRepUtils::GetObjGrid(uint32 InObjUniqueId)
{
	return FAllocatedLocationGridsData::Get().GetObjGrid(InObjUniqueId);
}

void FTsRepUtils::BroadcastNeibourHoodChanged(UWorld* InWorld, const TSet<uint32>& InObjUniqueIds)
{
	INC_DWORD_STAT(STAT_RepUtils_NeibourBroadcastRequests);
	INC_DWORD_STAT_BY(STAT_RepUtils_NeibourRequestedIds, InObjUniqueIds.Num());
	if (!IsInGameThread())
	{
		return;
	}
	if (!InWorld || InObjUniqueIds.Num() == 0)
	{
		return;
	}
	if (UTsGameInstanceBase* GameInstance = Cast<UTsGameInstanceBase>(InWorld->GetGameInstance()))
	{
		SCOPE_CYCLE_COUNTER(STAT_RepUtils_NeibourIndexedLookup);
		TArray<UObject*> ResolvedObjs;
		ResolvedObjs.Reserve(InObjUniqueIds.Num());
		for (const uint32 ObjUniqueId : InObjUniqueIds)
		{
			UObject* Obj = FTsRep::Instance().GetTsRepObjectByUniqueId(ObjUniqueId).Get();
			if (!Obj)
			{
				INC_DWORD_STAT(STAT_RepUtils_NeibourIndexMisses);
				continue;
			}
			INC_DWORD_STAT(STAT_RepUtils_NeibourIndexHits);
			if (GNeighbourHoodChangedPawnOnly && !Obj->IsA<APawn>())
			{
				INC_DWORD_STAT(STAT_RepUtils_NeibourNonPawnFiltered);
				continue;
			}
			ResolvedObjs.Add(Obj);
		}
		if (ResolvedObjs.Num() > 0)
		{
			INC_DWORD_STAT_BY(STAT_RepUtils_NeibourObjectsQueued, ResolvedObjs.Num());
			GameInstance->QueueNeibourHoodChanged(ResolvedObjs, GNeighbourHoodChangedBroadcastDelayFrames);
		}
	}
}

void FTsRepUtils::BroadcastPawnRepMovement(APawn* InPawn)
{
	if (!InPawn)
	{
		return;
	}
	if (UWorld* World = InPawn->GetWorld())
	{
		if (auto GameInstance = Cast<UTsGameInstanceBase>(World->GetGameInstance()))
		{
			GameInstance->BroadcastPawnRepMovement(InPawn);
		}
	}
}

void FTsRepUtils::SaveObjLocation(UObject* InObj, const FVector& InLocation, bool& OutNeighbourHoodChanged)
{
	if (InObj->Implements<UTsRepExecObject>())
	{
		uint32 InObjUniqueId = FTsRepUtils::GetUniqueID(InObj);
		SaveObjLocation(InObjUniqueId, InLocation, OutNeighbourHoodChanged);
	}
}

void FTsRepUtils::SaveObjLocation(uint32 InObjUniqueId, const FVector& InLocation, bool& OutNeighbourHoodChanged)
{
	SCOPE_CYCLE_COUNTER(STAT_RepUtils_SaveLocation_Obj);
	if (InObjUniqueId == 0) return;
	// Use likely hint for branch prediction optimization - most of the time GGridBoxLength won't be zero
	if (UNLIKELY(GGridBoxLength == 0)) return;
	bool bHasNeighbourBefore = FAllocatedLocationGridsData::Get().IsPlayerOccupied(FAllocatedLocationGridsData::Get().GetLocationInCenter(InObjUniqueId));
	FAllocatedLocationGridsData::Get().SaveObjLocation(InObjUniqueId, InLocation);
	bool bHasNeighbourAfter = FAllocatedLocationGridsData::Get().IsPlayerOccupied(FAllocatedLocationGridsData::Get().GetLocationInCenter(InObjUniqueId));
	OutNeighbourHoodChanged = bHasNeighbourBefore != bHasNeighbourAfter;
}

void FTsRepUtils::SaveObjLocation(UObject* InObj, const FVector& InLocation, bool& OutNeighbourHoodChanged, TSet<uint32>& OutOpObjs)
{
	if (InObj->Implements<UTsRepExecObject>())
	{
		uint32 InObjUniqueId = FTsRepUtils::GetUniqueID(InObj);
		SaveObjLocation(InObjUniqueId, InLocation, OutNeighbourHoodChanged, OutOpObjs);
	}
}

void FTsRepUtils::SaveObjLocation(uint32 InObjUniqueId, const FVector& InLocation, bool& OutNeighbourHoodChanged, TSet<uint32>& OutOpObjs)
{
	SCOPE_CYCLE_COUNTER(STAT_RepUtils_SaveLocation_Obj);
	if (InObjUniqueId == 0) return;
	if (UNLIKELY(GGridBoxLength == 0)) return;
	const FVector LocationBefore = FAllocatedLocationGridsData::Get().GetLocationInCenter(InObjUniqueId);
	bool bHasNeighbourBefore = FAllocatedLocationGridsData::Get().IsPlayerOccupied(LocationBefore);
	FAllocatedLocationGridsData::Get().SaveObjLocation(InObjUniqueId, InLocation);
	const FVector LocationAfter = FAllocatedLocationGridsData::Get().GetLocationInCenter(InObjUniqueId);
	bool bHasNeighbourAfter = FAllocatedLocationGridsData::Get().IsPlayerOccupied(LocationAfter);
	OutNeighbourHoodChanged = bHasNeighbourBefore != bHasNeighbourAfter;
	if (OutNeighbourHoodChanged)
	{
		OutOpObjs.Empty();
		FAllocatedLocationGridsData::Get().OccupiedByObjects(LocationBefore, OutOpObjs);
		FAllocatedLocationGridsData::Get().OccupiedByObjects(InLocation, OutOpObjs);
	}
}

void FTsRepUtils::SavePlayerLocation(const uint64 InPlayerUniqueId, const FVector& InLocation, bool& OutNeighbourHoodChanged, TSet<uint32>& OutOpObjs)
{
	SCOPE_CYCLE_COUNTER(STAT_RepUtils_SaveLocation);
	INC_DWORD_STAT(STAT_RepUtils_PlayerLocationCalls);
	OutNeighbourHoodChanged = false;
	if (InPlayerUniqueId == 0) return;
	// Keep the relevancy-distance cache coherent with the grid. IsRelevancyFor reads
	// PlayerLocationList to compute player<->object distance; previously that map was only
	// written by the (conditional) worker-thread ServerSavePlayerLocation path, so players
	// whose pawn wasn't an ATsCharacterBase, or whose owner link wasn't set in
	// ObjectGUIDLookupMap, never got a location entry and failed EVERY distance relevancy
	// check for the whole session (spamming "PlayerLocation not found" and silently dropping
	// proximity-based replication). This hot per-tick path always has the player's fresh
	// location, so write it here too. PlayerLocationList is a thread-safe map, so this is
	// safe from any thread that drives location saves.
	FVector_NetQuantize CachedPlayerLocation(FVector::ZeroVector);
	if (!FTsRep::Cache().PlayerLocationList.Find(InPlayerUniqueId, CachedPlayerLocation) || CachedPlayerLocation != InLocation)
	{
		FTsRep::Cache().PlayerLocationList.AddOrAssign(InPlayerUniqueId, InLocation);
		INC_DWORD_STAT(STAT_RepUtils_PlayerLocationCacheWrites);
	}
	else
	{
		INC_DWORD_STAT(STAT_RepUtils_PlayerLocationCacheWritesSkipped);
	}
	// Use likely hint for branch prediction optimization - most of the time GGridBoxLength won't be zero
	if (UNLIKELY(GGridBoxLength == 0)) return;
	auto PlayerGridBefore = FAllocatedLocationGridsData::Get().GetPlayerGrid(InPlayerUniqueId);
	int32 SavedCount = FAllocatedLocationGridsData::Get().SavePlayerLocation(InPlayerUniqueId, InLocation);
	auto PlayerGridAfter = FAllocatedLocationGridsData::Get().GetPlayerGrid(InPlayerUniqueId);
	OutNeighbourHoodChanged = !(PlayerGridBefore == PlayerGridAfter);
	if (OutNeighbourHoodChanged)
	{
		INC_DWORD_STAT(STAT_RepUtils_PlayerGridChanged);
		const FBox Bounds = FTsRepUtils::GridToLocationBounds(PlayerGridBefore);
		// Return Objs that's being(maybe) affected.
		OutOpObjs.Empty();
		FAllocatedLocationGridsData::Get().OccupiedByObjects(Bounds.GetCenter(), OutOpObjs);
		FAllocatedLocationGridsData::Get().OccupiedByObjects(InLocation, OutOpObjs);
	}
	else
	{
		INC_DWORD_STAT(STAT_RepUtils_PlayerGridUnchanged);
	}
	if (SavedCount > 0 && GIsGridSystemDebugEnabled)
	{
		UE_LOG(LogNet, Log, TEXT("%s [Thread:%d] %llu [%d] Location Saved (Count: %d)."),
			ANSI_TO_TCHAR(__FUNCTION__),
			FPlatformTLS::GetCurrentThreadId(),
			InPlayerUniqueId,
			SavedCount,
			FAllocatedLocationGridsData::Get().DebugGetPlayerOccupiedCount(InPlayerUniqueId));
	}
}

int32 FTsRepUtils::DebugGetPlayerOccupiedCount(uint64 InPlayerUniqueId)
{
	return FAllocatedLocationGridsData::Get().DebugGetPlayerOccupiedCount(InPlayerUniqueId);
}

void FTsRepUtils::RemoveLocation(uint32 InObjUniqueId)
{
	SCOPE_CYCLE_COUNTER(STAT_RepUtils_RemoveLocation)
	FAllocatedLocationGridsData::Get().RemoveGrid(InObjUniqueId);
}

void FTsRepUtils::RemoveLocation(const uint64 InPlayerUniqueId)
{
	SCOPE_CYCLE_COUNTER(STAT_RepUtils_RemoveLocation)
	int32 DeletedCount = FAllocatedLocationGridsData::Get().RemoveGrid(InPlayerUniqueId);
	if (DeletedCount > 0 && GIsGridSystemDebugEnabled)
	{
		UE_LOG(LogNet, Log, TEXT("%s [Thread:%d] %llu [%d] Grids Removed (%d Left)."),
			ANSI_TO_TCHAR(__FUNCTION__),
			FPlatformTLS::GetCurrentThreadId(),
			InPlayerUniqueId,
			DeletedCount,
			FAllocatedLocationGridsData::Get().DebugGetPlayerOccupiedCount(InPlayerUniqueId));
	}
}

void FTsRepUtils::ClearLocations()
{
	FAllocatedLocationGridsData::Get().Clear();
	FLocationFreeObjs::Get().Clear();
}

FString FTsRepUtils::GetPlayersGridDebugInfo()
{
	return FAllocatedLocationGridsData::Get().PlayersToString();
}

FString FTsRepUtils::GetObjectsGridDebugInfo()
{
	return FAllocatedLocationGridsData::Get().ObjectsToString();
}

FString FTsRepUtils::GetObjectPlayerNeighboursInfo()
{
	return FAllocatedLocationGridsData::Get().AnalyzeObjectPlayerNeighbours();
}

FString FTsRepUtils::GetAlwaysRelevancyObjsInfo()
{
	TSet<uint32> Objs = FTsRepUtils::GetAlwaysRelevancyObjs();
	FString Result;

	Result.Append(FString::Printf(TEXT("=== Always Relevancy Objects UniqueIDs ===\n")));
	for (auto UniqueID : Objs)
	{
		Result.Append(FString::Printf(TEXT("%u,"), UniqueID));
	}

	Result.Append(TEXT("\n"));

	return Result;
}

TMap<uint64, FString> FTsRepUtils::GetObjectUniqueIdsNamesMap()
{
	TMap<uint64, FString> RetMap;
	for (TObjectIterator<UObject> It; It; ++It)
	{
		if (const auto NetObj = Cast<UObject>(*It))
		{
			if (NetObj->Implements<UTsRepExecObject>() || FLocationFreeObjs::Get().Contains(FTsRepUtils::GetUniqueID(NetObj)))
			{
				RetMap.Add(FTsRepUtils::GetUniqueID(NetObj), NetObj->GetName());
			}
		}
	}
	return RetMap;
}

TMap<uint64, FVector> FTsRepUtils::GetObjectUniqueIdsLocationsMap()
{
	TMap<uint64, FVector> RetMap;
	for (TObjectIterator<UObject> It; It; ++It)
	{
		if (const auto NetObj = Cast<UObject>(*It);
			NetObj && (NetObj->Implements<UTsRepExecObject>() || FLocationFreeObjs::Get().Contains(FTsRepUtils::GetUniqueID(NetObj))))
		{
			FVector Location;
			if (auto NetActor = Cast<AActor>(NetObj))
			{
				Location = NetActor->GetActorLocation();
			}
			else if (auto OuterActor = Cast<AActor>(NetObj->GetOuter()))
			{
				Location = OuterActor->GetActorLocation();
			}
			RetMap.Add(FTsRepUtils::GetUniqueID(NetObj), Location);
		}
	}
	return RetMap;
}

TMap<uint64, FVector> FTsRepUtils::GetPlayerUniqueIdsLocationsMap()
{
	TMap<uint64, FVector> RetMap;
	const auto Driver = Cast<UGameNetDriver>(FTsRep::Cache().NetDriver);
	for (auto Client : Driver->ClientConnections)
	{
		UGameNetConnection* ClientConnection = Cast<UGameNetConnection>(Client);
		if (ClientConnection && Client->PlayerController)
		{
			const uint64 PlayerUniqueId = ClientConnection->LocalPlayerId;
			if (PlayerUniqueId != 0)
			{
				FVector Location;
				if (auto Pawn = Client->PlayerController->GetPawn())
				{
					Location = Pawn->GetActorLocation();
				}
				RetMap.Add(PlayerUniqueId, Location);
			}
		}
	}
	return RetMap;
}

void FTsRepUtils::DumpUniversalGridSystem(const FString& InDestinationPath, const FString& InThreadName)
{
	// Preserve the exact historical output: per-thread grid parts, then the global name/location maps.
	FString Content = FString::Printf(TEXT("%s\n\n%s"), *BuildUniversalGridSystemString(), *BuildUniversalGridGlobalMapsString());
	FString Filename = FString::Printf(TEXT("UniversalGridSystemDebug_%s"), *InThreadName);
	FTsRepUtils::SaveToFile(Filename, Content, InDestinationPath);
}

FString FTsRepUtils::BuildUniversalGridSystemString()
{
	// Per-thread parts: reads FAllocatedLocationGridsData / FObjGUIDCacheData TThreadSingletons.
	auto PlayersDebugInfo = FTsRepUtils::GetPlayersGridDebugInfo();
	auto ObjectsDebugInfo = FTsRepUtils::GetObjectsGridDebugInfo();
	auto RelationshipsInfo = FTsRepUtils::GetObjectPlayerNeighboursInfo();
	auto AlwaysRelevancyInfo = FTsRepUtils::GetAlwaysRelevancyObjsInfo();
	return FString::Printf(TEXT("%s\n\n%s\n\n%s\n\n%s"), *PlayersDebugInfo, *ObjectsDebugInfo, *RelationshipsInfo, *AlwaysRelevancyInfo);
}

FString FTsRepUtils::BuildUniversalGridGlobalMapsString()
{
	// Global maps: read from FTsRep::Cache() (TThreadSafeMapRW, game-thread-callable). Emitted once.
	auto ObjectNamesMap = FTsRepUtils::GetObjectUniqueIdsNamesMap();
	auto ObjectLocationsMap = FTsRepUtils::GetObjectUniqueIdsLocationsMap();
	auto PlayerLocationsMap = FTsRepUtils::GetPlayerUniqueIdsLocationsMap();

	FString ObjectNamesInfo = TEXT("=== Object Names Map (UniqueID -> Name) ===\n");
	for (const auto& Pair : ObjectNamesMap)
	{
		ObjectNamesInfo += FString::Printf(TEXT("UniqueID: %llu -> %s\n"), Pair.Key, *Pair.Value);
	}

	FString ObjectLocationsInfo = TEXT("=== Object Locations Map (UniqueID -> Location) ===\n");
	for (const auto& Pair : ObjectLocationsMap)
	{
		ObjectLocationsInfo += FString::Printf(TEXT("UniqueID: %llu -> (X=%.2f, Y=%.2f, Z=%.2f)\n"), Pair.Key, Pair.Value.X, Pair.Value.Y, Pair.Value.Z);
	}

	ObjectLocationsInfo += TEXT("\n=== Player Locations Map (UniqueID -> Location) ===\n");
	for (const auto& Pair : PlayerLocationsMap)
	{
		ObjectLocationsInfo += FString::Printf(TEXT("UniqueID: %llu -> (X=%.2f, Y=%.2f, Z=%.2f)\n"), Pair.Key, Pair.Value.X, Pair.Value.Y, Pair.Value.Z);
	}

	return FString::Printf(TEXT("%s\n\n%s"), *ObjectNamesInfo, *ObjectLocationsInfo);
}

bool FTsRepUtils::HasNeighbour(const FVector& InLocation)
{
	SCOPE_CYCLE_COUNTER(STAT_RepUtils_HasNeighbour)

	if (UNLIKELY(GGridBoxLength == 0)) return true;

	return FAllocatedLocationGridsData::Get().IsPlayerOccupied(InLocation);
}

bool FTsRepUtils::IsNeighbourWith(const FVector& InLocation, const uint64 InPlayerUniqueId)
{
	SCOPE_CYCLE_COUNTER(STAT_RepUtils_HasNeighbour)

	if (UNLIKELY(GGridBoxLength == 0)) return true;

	return FAllocatedLocationGridsData::Get().IsOccupiedBy(InLocation, InPlayerUniqueId);
}

void FTsRepUtils::GetNeighbourObjs(const FVector& InLocation, TSet<uint32>& OutObjs)
{
	SCOPE_CYCLE_COUNTER(STAT_RepUtils_GetNeighbourObjs)

	if (UNLIKELY(GGridBoxLength == 0)) return;

	FAllocatedLocationGridsData::Get().OccupiedByObjects(InLocation, OutObjs);
}

bool FTsRepUtils::HasNetConnection(UObject* InObj)
{
	if (const auto Actor = Cast<AActor>(InObj))
	{
		return Actor->GetNetConnection() ? true : false;
	}
	if (const auto ActorComponent = Cast<UActorComponent>(InObj))
	{
		return ActorComponent->GetOwner() && ActorComponent->GetOwner()->GetNetConnection();
	}
	return false;
}

FVector FTsRepUtils::GetActorLocation(UObject* InObj)
{
	if (const auto Actor = Cast<AActor>(InObj))
	{
		return Actor->GetActorLocation();
	}
	if (const auto ActorComponent = Cast<UActorComponent>(InObj))
	{
		return ActorComponent->GetOwner() ? ActorComponent->GetOwner()->GetActorLocation() : FVector::Zero();
	}
	return FVector::Zero();
}

FTransform FTsRepUtils::GetActorTransform(UObject* InObj)
{
	if (const auto Actor = Cast<AActor>(InObj))
	{
		if (const auto PlayerController = Cast<APlayerController>(InObj))
		{
			// Special Case for PlayerController
			// PC should use Pawn's transform.
			if (const auto Pawn = PlayerController->GetPawn())
			{
				return Pawn->GetActorTransform();
			}
		}
		return Actor->GetActorTransform();
	}
	if (const auto ActorComponent = Cast<UActorComponent>(InObj))
	{
		return ActorComponent->GetOwner() ? ActorComponent->GetOwner()->GetActorTransform() : FTransform::Identity;
	}
	return FTransform::Identity;
}

bool FTsRepUtils::IsCDO(const UObject* InObj)
{
	if (InObj == nullptr)
	{
		return false;
	}
	return InObj->HasAnyFlags(RF_ArchetypeObject | RF_ClassDefaultObject);
}

FString FTsRepUtils::StackToString(const FFrame& Stack, const UFunction* Function)
{
	FString RetStr = TEXT(" \t") + Function->GetName();
	for (auto Property = Function->PropertyLink; Property; Property = Property->PropertyLinkNext)
	{
		const int32 Offset = Property->GetOffset_ForInternal();
		if (Property->IsA(FArrayProperty::StaticClass()))
		{
			if (FScriptArray* BlockArray = reinterpret_cast<FScriptArray*>(Stack.Locals + Offset))
			{
				void* RawValue = BlockArray->GetData();
				int32 RawValueCount = BlockArray->Num();
				RetStr.Append(FString::Printf(TEXT("\n \t %s: %d#"), *CastField<FArrayProperty>(Property)->Inner->GetName(), RawValueCount));
				while (RawValueCount-- > 0)
				{
					if (CastField<FArrayProperty>(Property)->Inner->IsA(FStrProperty::StaticClass()))
					{
						const FString* StrValue = reinterpret_cast<FString*>(static_cast<uint8*>(RawValue) + RawValueCount * sizeof(FString));
						RetStr.Append(FString::Printf(TEXT("\n \t - [%d] = %s "), RawValueCount, **StrValue));
					}
					else if (CastField<FArrayProperty>(Property)->Inner->IsA(FFloatProperty::StaticClass()))
					{
						const auto RawValueFloat = reinterpret_cast<float*>(static_cast<uint8*>(RawValue) + RawValueCount * sizeof(float));
						RetStr.Append(FString::Printf(TEXT("\n \t - [%d] = %f "), RawValueCount, *RawValueFloat));
					}
					else if (CastField<FArrayProperty>(Property)->Inner->IsA(FByteProperty::StaticClass()))
					{
						const auto RawValueByte = reinterpret_cast<uint8*>(static_cast<uint8*>(RawValue) + RawValueCount * sizeof(uint8));
						RetStr.Append(FString::Printf(TEXT("\n \t - [%d] = %hhu "), RawValueCount, *RawValueByte));
					}
					if (CastField<FArrayProperty>(Property)->Inner->IsA(FDoubleProperty::StaticClass()))
					{
						const auto RawValueDouble = reinterpret_cast<double*>(static_cast<uint8*>(RawValue) + RawValueCount * sizeof(double));
						RetStr.Append(FString::Printf(TEXT("\n \t - [%d] = %f "), RawValueCount, *RawValueDouble));
					}
					if (CastField<FArrayProperty>(Property)->Inner->IsA(FInt64Property::StaticClass()))
					{
						const auto RawValueInt64 = reinterpret_cast<int64*>(static_cast<uint8*>(RawValue) + RawValueCount * sizeof(int64));
						RetStr.Append(FString::Printf(TEXT("\n \t - [%d] = %lld "), RawValueCount, *RawValueInt64));
					}
					if (CastField<FArrayProperty>(Property)->Inner->IsA(FStructProperty::StaticClass()))
					{
						const FStructProperty* StructProperty = CastField<FStructProperty>(CastField<FArrayProperty>(Property)->Inner);
						const auto RawValueStruct = reinterpret_cast<void*>(static_cast<uint8*>(RawValue) + RawValueCount * StructProperty->Struct->GetStructureSize());
						RetStr.Append(FString::Printf(TEXT("\n \t - [%p] %s:%d Bytes "), RawValueStruct, *StructProperty->Struct->GetName(), StructProperty->Struct->GetStructureSize()));
					}
				}
			}
		}
		else if (Property->IsA(FFloatProperty::StaticClass()))
		{
			const float* FloatValue = reinterpret_cast<float*>(Stack.Locals + Offset);
			RetStr.Append(FString::Printf(TEXT("\n \t %s(%s) = %f"), *Property->GetName(), *Property->GetClass()->GetName(), *FloatValue));
		}
		else if (Property->IsA(FDoubleProperty::StaticClass()))
		{
			const double* DoubleValue = reinterpret_cast<double*>(Stack.Locals + Offset);
			RetStr.Append(FString::Printf(TEXT("\n \t %s(%s) = %lf"), *Property->GetName(), *Property->GetClass()->GetName(), *DoubleValue));
		}
		else if (Property->IsA(FInt64Property::StaticClass()))
		{
			const int64* Int64Value = reinterpret_cast<int64*>(Stack.Locals + Offset);
			RetStr.Append(FString::Printf(TEXT("\n \t %s(%s) = %lld"), *Property->GetName(), *Property->GetClass()->GetName(), *Int64Value));
		}
		else if (Property->IsA(FBoolProperty::StaticClass()))
		{
			const bool* BoolValue = reinterpret_cast<bool*>(Stack.Locals + Offset);
			RetStr.Append(FString::Printf(TEXT("\n \t %s(%s) = %d"), *Property->GetName(), *Property->GetClass()->GetName(), *BoolValue));
		}
		else if (Property->IsA(FObjectProperty::StaticClass()))
		{
			const UObject* ObjectValue = reinterpret_cast<UObject*>(Stack.Locals + Offset);
			RetStr.Append(FString::Printf(TEXT("\n \t %s(%s) = %p"), *Property->GetName(), *Property->GetClass()->GetName(), ObjectValue));
		}
		else if (Property->IsA(FStrProperty::StaticClass()))
		{
			const FString* StrValue = reinterpret_cast<FString*>(Stack.Locals + Offset);
			FString Str = CastField<FStrProperty>(Property)->GetPropertyValue(StrValue);
			RetStr.Append(FString::Printf(TEXT("\n \t %s(%s) = %s"), *Property->GetName(), *Property->GetClass()->GetName(), *Str));
		}
		else if (Property->IsA(FStructProperty::StaticClass()))
		{
			const FStructProperty* StructProperty = CastField<FStructProperty>(Property);
			if (StructProperty->Struct->GetName() == "Vector")
			{
				const FVector* ValuePtr = reinterpret_cast<FVector*>(Stack.Locals + Offset);
				RetStr.Append(FString::Printf(TEXT("\n \t %s(Vector) = %s"), *Property->GetName(), *ValuePtr->ToString()));
			}
			else if (StructProperty->Struct->GetName() == "Rotator")
			{
				const FRotator* ValuePtr = reinterpret_cast<FRotator*>(Stack.Locals + Offset);
				RetStr.Append(FString::Printf(TEXT("\n \t %s(Rotation) = %s"), *Property->GetName(), *ValuePtr->ToString()));
			}
		}
		else
		{
			RetStr.Append(FString::Printf(TEXT("\n \t Property: %s(%s), ArrayDim: %d, ElementSize: %d, Offset: %d"),
				*Property->GetName(),
				*Property->GetClass()->GetName(),
				Property->ArrayDim,
				Property->GetElementSize(),
				Offset));
		}
	}
	return RetStr;
}

FString FTsRepUtils::GetShortObjName(const FString& InObjName)
{
	if (InObjName.IsEmpty())
	{
		return TEXT("");
	}

	int32 DashIndex;
	if (InObjName.FindChar(TEXT('-'), DashIndex))
	{
		return InObjName.Left(DashIndex).TrimStartAndEnd();
	}

	int32 LastSlashIndex;
	if (InObjName.FindLastChar(TEXT('/'), LastSlashIndex))
	{
		return InObjName.RightChop(LastSlashIndex + 1);
	}

	return InObjName;
}

uint8 FTsRepUtils::GetClientRecordOwnerType(const UObject* InObj)
{
	if (!InObj)
	{
		return 0; // N/A: no object at all (Global / PlayerSpecify payloads carry none).
	}

	// Only actors carry an ownership hierarchy. Components resolve to their owning actor first.
	const AActor* Actor = Cast<AActor>(InObj);
	if (!Actor)
	{
		if (const UActorComponent* Component = Cast<UActorComponent>(InObj))
		{
			Actor = Component->GetOwner();
		}
	}
	if (!Actor)
	{
		return 3; // Unknown: object exists but has no actor to anchor an ownership chain.
	}

	const UWorld* World = Actor->GetWorld();
	if (!World)
	{
		return 3; // Unknown: actor not in a world (mid-teardown / not yet added).
	}

	// Resolve the local player's controller and its current pawn. On a client there is exactly one
	// local player controller; if it is not available yet we cannot classify ownership.
	const APlayerController* LocalPC = World->GetFirstPlayerController();
	if (!LocalPC)
	{
		return 3; // Unknown: no local PlayerController yet, so ownership can't be decided.
	}
	const APawn* LocalPawn = LocalPC->GetPawn();

	// Walk the GetOwner() chain to the top, checking each hop against the local PC / pawn. This
	// covers the object being the local pawn/PC itself, as well as anything ultimately owned by them
	// (e.g. a weapon owned by the local pawn, a component's actor owned by the local controller).
	// A visited set guards against pathological cyclic ownership.
	TSet<const AActor*> Visited;
	for (const AActor* Current = Actor; Current; Current = Current->GetOwner())
	{
		if (Visited.Contains(Current))
		{
			break;
		}
		Visited.Add(Current);

		if (Current == LocalPC || (LocalPawn && Current == LocalPawn))
		{
			return 1; // Self: in the local player's ownership hierarchy.
		}
	}

	return 2; // Other: a valid actor, but not owned by the local player.
}

uint8 FTsRepUtils::GetClientRecordOwnerType(const EServerRawDataType& InRawDataType)
{
	// Object-less payloads addressed to this specific client are Self by definition:
	//  - PlayerSpecify: per-player private state routed to this client.
	//  - RPC_Client: non-object-bound client RPC pushed onto this player's archive
	//    (GetPlayerSpecifyTsRPCArchive); server-side label is "PlayerSpecificRPC_...".
	// Global is broadcast to every client and carries no ownership, so it stays n/a, as does any
	// other object-less type (object-bound RPCs resolve their owner by walking the actor instead).
	switch (InRawDataType)
	{
	case EServerRawDataType::DataType_PlayerSpecify:
	case EServerRawDataType::DataType_PlayerSpecify_Reliable:
	case EServerRawDataType::DataType_RPC_Client:
	case EServerRawDataType::DataType_RPC_Client_Reliable:
		return 1; // Self
	default:
		return 0; // N/A
	}
}

// Wire-format trace master switch. See RepUtils.h DescribeDatagram/ComputeDatagramCRC for the
// cross-process correlation scheme. Off by default; enable on BOTH the DS and the client to trace
// a corrupt-marker desync (`tsrep.WireTrace.Enable 1`).
bool GTsRepWireTraceEnabled = false;
static FAutoConsoleVariableRef CVarTsRepWireTraceEnabled(
	TEXT("tsrep.WireTrace.Enable"),
	GTsRepWireTraceEnabled,
	TEXT("If enabled, logs each outgoing (server SendBuffer) and incoming (client ClientReceivePacketData) ")
	TEXT("wire datagram with a CRC32 correlation key + decoded packet/bunch headers. Enable on both DS and ")
	TEXT("client, then match the client's corrupt-datagram CRC against the server log. 0=off, 1=on.")
);

uint32 TsRepWireCompat::GetProtocolCompatibilityWindow()
{
	// No version skew is safe without a selected codec. Keep the API for diagnostic callers.
	return TsRepWireCompat::TsRepDefaultProtocolCompatibilityWindow;
}

// Whole-message CRC16 integrity checking, covering BOTH directions and BOTH S2C wire paths:
//   - S2C: Full single datagrams and reassembled divided packets share one verification point in
//     ClientReceivePacketData (the client recomputes the CRC16 the server stamped into the bunch
//     header).
//   - C2S: router messages (acks, handshake, missing-packet reports, RPC uplink, reliability
//     report, heartbeat) carry a 2-byte CRC16 TRAILER the client stamps in FinalizeC2SDatagram;
//     the slave DS verifies it at the single chokepoint in ServerTickReceivedMessage after
//     ExtractData. Presence is self-describing via the high bit of the RouterMsgType byte, so a
//     CVar- or version-skew between the two ends can never desync the header.
// Two independent gates (one master switch PER PROCESS governing both directions it participates in):
//
//   tsrep.PacketCRC.Validate (master) — if off, the receiver does NOT recompute/compare the CRC16 at
//     all (zero receive-side cost) AND the sender does NOT stamp it. On the client this gates
//     C2S-stamp + S2C-check; on the server it gates S2C-stamp + C2S-check. The CRC16 field's
//     PRESENCE on the wire rides on a self-describing flag bit (bunch marker high bit for S2C,
//     RouterMsgType high bit for C2C), never on this CVar, so a skew never desyncs the header.
//     Default on.
//
//   tsrep.PacketCRC.Enforce (policy) — when validating, a mismatch DROPS the packet. Default on: a
//     mismatch means the payload is corrupt and parsing its bunches would feed garbage into the
//     stream. Set 0 to log-only (process anyway) if a false-positive is ever suspected in the field.
//
// Both are receiver-side policy — they need not match the sender. Enforce has no effect when Validate is 0.
bool GTsRepPacketCRCValidate = true;
static FAutoConsoleVariableRef CVarTsRepPacketCRCValidate(
	TEXT("tsrep.PacketCRC.Validate"),
	GTsRepPacketCRCValidate,
	TEXT("Master switch for whole-message CRC16 integrity checking in BOTH directions. ")
	TEXT("S2C: client recomputes/compares the CRC16 the server stamped in the bunch header (Full + ")
	TEXT("reassembled divided packets). C2S: client stamps a 2-byte CRC16 trailer on router messages ")
	TEXT("and the DS recomputes/compares it. Per process: on the client this gates C2S-stamp + S2C-check; ")
	TEXT("on the server it gates S2C-stamp + C2S-check. 1=enabled (default), 0=skip entirely (no stamp, ")
	TEXT("no check). CRC field presence is self-describing on the wire, so a skew never desyncs the header. ")
	TEXT("See tsrep.PacketCRC.Enforce for the mismatch action.")
);

bool GTsRepPacketCRCEnforce = true;
static FAutoConsoleVariableRef CVarTsRepPacketCRCEnforce(
	TEXT("tsrep.PacketCRC.Enforce"),
	GTsRepPacketCRCEnforce,
	TEXT("When tsrep.PacketCRC.Validate is on, controls the action on a CRC16 mismatch in either direction: ")
	TEXT("1=drop the packet (default), 0=log the mismatch but process anyway. No effect when ")
	TEXT("tsrep.PacketCRC.Validate is 0.")
);

// Circuit-breaker threshold for the CRC16 enforcement (see ConsecutiveCRC16MismatchCount for S2C and
// ConsecutiveC2SCRC16MismatchCount for C2S). A systemic mismatch — most commonly a binary that predates the
// CRC16 wire field, or a tsrep.PacketCRC misconfiguration between ends — fails on ~100% of packets in a row.
// Dropping them all would starve NetGUID acks forever and spam Msg_NetGUIDNotAck. After this many CONSECUTIVE
// mismatches with no intervening success, the receiver stops dropping (fails open) so traffic can flow; a
// later success re-arms it. Set 0 to disable the breaker (enforce strictly, never fail open). Genuine
// corruption is interspersed with good packets so it never accumulates to the threshold — the breaker only
// trips on systemic skew.
int32 GTsRepPacketCRCBreakerThreshold = 32;
static FAutoConsoleVariableRef CVarTsRepPacketCRCBreakerThreshold(
	TEXT("tsrep.PacketCRC.BreakerThreshold"),
	GTsRepPacketCRCBreakerThreshold,
	TEXT("Consecutive CRC16 mismatches (with no success in between) after which the receiver stops dropping ")
	TEXT("packets and fails open — guards against a version-skewed/misconfigured peer dropping all traffic ")
	TEXT("forever. Applies to both S2C (client) and C2S (DS) verify gates. A later CRC success re-arms ")
	TEXT("enforcement. Default 32. 0=disable (strict enforce).")
);

// Corrupt-marker kick threshold. When the client connects to a server whose wire format it can't parse
// (most often an OLD server that predates the current header layout — every datagram's first byte is read
// as a kind marker that is neither Full nor Divided), every incoming packet is dropped as corrupt and the
// session is bricked: nothing replicates, NetGUID acks starve, and TickReliable "gave up limit" warnings
// loop forever. Unlike a CRC mismatch, a corrupt marker leaves no valid header to fall back on, so there
// is nothing to "fail open" on — the only sane recovery is to abandon the session. After this many
// consecutive corrupt markers with no good packet in between, the client returns to the login/main menu
// (ClientReturnToMainMenu) so the player isn't stuck on a dead connection. Default 50. 0=disable (never
// kick; drop corrupt packets forever). Reset to 0 by any successfully-parsed packet.
int32 GTsRepCorruptMarkerKickThreshold = 50;
static FAutoConsoleVariableRef CVarTsRepCorruptMarkerKickThreshold(
	TEXT("tsrep.CorruptMarkerKickThreshold"),
	GTsRepCorruptMarkerKickThreshold,
	TEXT("Consecutive corrupt header markers (kind neither Full nor Divided — usually an old-version server ")
	TEXT("the client can't parse) after which the client gives up and returns to login instead of staying ")
	TEXT("stuck. A good packet resets the count. Default 50. 0=disable (never kick).")
);

// Send-direction incompatible-server kick. The receive-direction kick (CorruptMarkerKickThreshold) catches
// a server the client can't PARSE; this one catches a server the client can't TALK to — every reliable
// bunch goes unacked for the full retry window (Msg_NetGUIDNotAck give-up). That happens when the server
// is old enough that it drops the client's flagged wire packets as corrupt, so it never acks anything
// while the client still receives fine (the receive-direction watchdog never fires). The client appears
// "connected" (raw packets flow) but is functionally dead, looping the "gave up limit" storm. After this
// many consecutive give-ups with no intervening ack, return the player to login.
//
// NOTE: this counts SAMPLES, not raw give-up events — at most one give-up per
// tsrep.NotAckedKickSampleWindowSeconds is counted. Retry tasks for every relevant actor are armed at
// roughly the same moment (the post-travel spawn burst) and therefore expire in the same Task::Tick, so a
// raw event count reaches any threshold in milliseconds. That is exactly how a healthy DS (answering every
// heartbeat at 17ms RTT) was misdiagnosed as incompatible: 181 give-ups inside a 25ms window tripped the
// old threshold of 80. With the sample window the threshold is a count of independent ~1s observations, so
// the default drops from 80 to 20 while representing a much longer stall. 0=disable.
// See UGameNetDriver::TickReliable and TsRepNotAckedKick::Evaluate.
int32 GTsRepNotAckedKickThreshold = 20;
static FAutoConsoleVariableRef CVarTsRepNotAckedKickThreshold(
	TEXT("tsrep.NotAckedKickThreshold"),
	GTsRepNotAckedKickThreshold,
	TEXT("Msg_NetGUIDNotAck give-up SAMPLES (at most one per tsrep.NotAckedKickSampleWindowSeconds) with no ")
	TEXT("intervening ack after which the client returns to login — a server the client can't talk to, e.g. an ")
	TEXT("old server dropping its flagged packets. Any ack resets the count. Default 20. 0=disable (never kick).")
);

// Sample window for the send-direction kick. Retry tasks armed together expire together, so without this
// every actor in the batch would advance the counter independently and a single Task::Tick could satisfy any
// threshold. Counting at most one give-up per window turns the counter into a coarse clock: reaching
// Threshold samples necessarily took at least (Threshold-1) * SampleWindowSeconds of real time.
// 0 = count every give-up (legacy burst-prone behavior — not recommended).
float GTsRepNotAckedKickSampleWindowSeconds = 1.0f;
static FAutoConsoleVariableRef CVarTsRepNotAckedKickSampleWindowSeconds(
	TEXT("tsrep.NotAckedKickSampleWindowSeconds"),
	GTsRepNotAckedKickSampleWindowSeconds,
	TEXT("Min seconds between two give-up events that both count toward the incompatible-server kick. ")
	TEXT("Collapses a batch of simultaneously-expiring retry tasks into a single sample so a burst cannot ")
	TEXT("trip the threshold. Default 1.0. 0 = count every give-up (legacy behavior).")
);

// Minimum wall-clock duration of the no-ack streak before the kick may fire. A belt-and-braces companion to
// the sample window: even if a future change made samples cheap again, the kick still cannot fire until the
// client has genuinely been unable to reach the server for this long. Sized well above the worst observed
// post-travel spawn stall (~13s) plus the obj-data retry budget, so a legitimate load spike can never reach
// it. 0 = no duration requirement.
float GTsRepNotAckedKickMinStreakSeconds = 30.0f;
static FAutoConsoleVariableRef CVarTsRepNotAckedKickMinStreakSeconds(
	TEXT("tsrep.NotAckedKickMinStreakSeconds"),
	GTsRepNotAckedKickMinStreakSeconds,
	TEXT("Min wall-clock seconds the unacked streak must span before the incompatible-server kick fires, on ")
	TEXT("top of the sample threshold. Prevents a burst of expiring retry tasks — or a post-travel load ")
	TEXT("spike — from ever reaching the kick. Default 30.0. 0 = no duration requirement.")
);

// Sustained-stall window for the send-direction incompatible-server kick. A give-up alone does NOT prove the
// server is incompatible: on a busy server many actors go unacked for benign reasons (out of relevance,
// destroyed server-side, or a transient divided-packet reassembly stall), and a whole batch of retry tasks
// can time out in the same Task::Tick (~40ms — see tsrep.NotAckedKickSampleWindowSeconds, which collapses
// such a batch into one sample). A give-up only counts toward the kick when the LOCAL player's
// own actors — which a healthy server acks every frame — have been silent for longer than this window.
// The IsObjAcked success path in TickReliable refreshes LastNetGUIDAckTime every frame on a live connection,
// so while the player's own actors are being acked, irrelevant/distant give-ups reset the counter and never
// accumulate. Only a genuine whole-connection stall (no ack on the player's own actors for this long) lets
// give-ups accumulate toward the threshold. Default 5 seconds. 0 = always count (legacy burst-prone
// behavior — not recommended). See UGameNetDriver::TickReliable.
float GTsRepNotAckedKickStallSeconds = 5.0f;
static FAutoConsoleVariableRef CVarTsRepNotAckedKickStallSeconds(
	TEXT("tsrep.NotAckedKickStallSeconds"),
	GTsRepNotAckedKickStallSeconds,
	TEXT("Min seconds with zero ack activity on the local player's own actors before a Msg_NetGUIDNotAck give-up ")
	TEXT("counts toward the incompatible-server kick. Gates the kick on a sustained stall rather than a burst of ")
	TEXT("simultaneously-expiring retry tasks. Refreshed by every ack observed in TickReliable. Default 5.0. ")
	TEXT("0 = always count (legacy behavior).")
);

// Distance filter for the send-direction incompatible-server kick. Actors far beyond the relevance radius
// the server legitimately stops acking (out of sight, destroyed, or never relevant to this client); their
// give-ups must not accumulate toward "server incompatible". A give-up for an actor farther than this from
// the local player's pawn is still recorded (GaveUpNotAckedGuids + Msg_NetGUIDNotAck) but skipped by the kick
// watchdog. Distance is measured in meters in-world. Default 500.0 (well beyond the typical ship cull radius
// of ~200m, but close enough that a truly-incompatible server — which fails to ack the player's OWN actors
// at distance ~0 — still trips). 0 = disable (count every actor regardless of distance).
float GTsRepNotAckedKickMaxDistance = 500.0f;
static FAutoConsoleVariableRef CVarTsRepNotAckedKickMaxDistance(
	TEXT("tsrep.NotAckedKickMaxDistance"),
	GTsRepNotAckedKickMaxDistance,
	TEXT("Max distance (meters, in-world, 0=disable) from the local player's pawn at which an unacked give-up ")
	TEXT("still counts toward the incompatible-server kick. Actors beyond this the server legitimately stops ")
	TEXT("acking. The player's own actors (distance ~0) always count, so a truly-incompatible server still ")
	TEXT("trips. Default 500.0.")
);

uint32 FTsRepUtils::ComputeDatagramCRC(const void* InData, const SIZE_T InSize)
{
	if (InData == nullptr || InSize == 0)
	{
		return 0;
	}
	return FCrc::MemCrc32(InData, InSize);
}

uint16 FTsRepUtils::ComputeDatagramCRC16(const void* InData, const SIZE_T InSize)
{
	if (InData == nullptr || InSize == 0)
	{
		return 0;
	}
	const uint32 Crc32 = FCrc::MemCrc32(InData, InSize);
	// Fold both 16-bit halves together so the whole CRC32 contributes to the 16-bit result.
	return static_cast<uint16>((Crc32 >> 16) ^ (Crc32 & 0xFFFF));
}

FString FTsRepUtils::DescribeDatagram(const void* InData, const SIZE_T InSize, const int32 MaxHexBytes)
{
	if (InData == nullptr || InSize == 0)
	{
		return FString::Printf(TEXT("Size=0 CRC=0 <empty>"));
	}

	const uint32 CRC = ComputeDatagramCRC(InData, InSize);
	FString Out = FString::Printf(TEXT("Size=%llu CRC=0x%08X"), (uint64)InSize, CRC);

	// Decode the packet header + bunches with a bounds-checked reader. The reader copies the buffer
	// internally (default ctor behaviour) and only ever reads, so the caller's buffer is never
	// mutated — safe to call on a live send/receive buffer.
	FTsRepReader_BunchData Reader(InData, InSize);
	ETsRepPacketKind PacketKind = ETsRepPacketKind::Full;
	uint16 DividedPacketsID = 0;
	uint8 DividedPacketsPosition = 0;
	uint8 DividedPacketsCount = 0;
	uint16 FullPacketCRC16 = 0;
	bool bHasCRC = false;
	Reader.ExtractPacketHeader(PacketKind, DividedPacketsID, DividedPacketsPosition, DividedPacketsCount, FullPacketCRC16, bHasCRC);

	if (IsCorruptPacketKind(PacketKind))
	{
		// The exact failure the client hit: neither Full nor Divided. Everything after is untrustworthy.
		Out.Append(FString::Printf(TEXT(" [CORRUPT_MARKER PacketKind=%u]"), (uint32)static_cast<uint8>(PacketKind)));
	}
	else if (PacketKind == ETsRepPacketKind::Divided)
	{
		if (bHasCRC)
		{
			Out.Append(FString::Printf(TEXT(" [DIVIDED ID=%u Pos=%u/%u FullCRC16=0x%04X]"),
				(uint32)DividedPacketsID, (uint32)DividedPacketsPosition, (uint32)DividedPacketsCount, (uint32)FullPacketCRC16));
		}
		else
		{
			Out.Append(FString::Printf(TEXT(" [DIVIDED ID=%u Pos=%u/%u NoCRC]"),
				(uint32)DividedPacketsID, (uint32)DividedPacketsPosition, (uint32)DividedPacketsCount));
		}
	}
	else
	{
		// Full packet: walk the merged bunches exactly as ClientReceivePacketData does.
		if (bHasCRC)
		{
			Out.Append(FString::Printf(TEXT(" [FULL CRC16=0x%04X"), (uint32)FullPacketCRC16));
		}
		else
		{
			Out.Append(TEXT(" [FULL NoCRC"));
		}
		int32 BunchIdx = 0;
		while (Reader.GetSizeLeft() > 0)
		{
			EServerRawDataType RawDataType;
			uint16 BunchDataSize = 0;
			uint16 BunchPacketID = 0;
			Reader.ExtractBunchHeader(RawDataType, BunchDataSize, BunchPacketID);
			const SIZE_T SizeLeft = Reader.GetSizeLeft();
			Out.Append(FString::Printf(TEXT(" (b%d Type=%d Size=%u PktId=%u Left=%llu)"),
				BunchIdx++, (int32)RawDataType, (uint32)BunchDataSize, (uint32)BunchPacketID, (uint64)SizeLeft));
			if (BunchDataSize > SizeLeft)
			{
				// Claimed payload overruns what remains: the stream is desynced from here on.
				Out.Append(TEXT(" DESYNC!"));
				break;
			}
			Reader.Jump(BunchDataSize);
			if (!Reader.IsValid())
			{
				break;
			}
		}
		Out.Append(TEXT("]"));
	}

	// Always append a hex head so the raw leading bytes are visible regardless of decode outcome.
	const int32 HexCount = FMath::Min<int32>(MaxHexBytes, (int32)FMath::Min<SIZE_T>(InSize, (SIZE_T)MAX_int32));
	FString Hex;
	const uint8* Bytes = static_cast<const uint8*>(InData);
	for (int32 i = 0; i < HexCount; ++i)
	{
		Hex.Append(FString::Printf(TEXT("%02X "), Bytes[i]));
	}
	Out.Append(FString::Printf(TEXT(" Head[%d]=%s"), HexCount, *Hex.TrimEnd()));

	return Out;
}

bool FTsRepUtils::IsReliableType(const EServerRawDataType& InRawDataType)
{
	return InRawDataType == EServerRawDataType::DataType_ObjSpecify_Reliable ||
		InRawDataType == EServerRawDataType::DataType_ObjSpecify1B_Reliable ||
		InRawDataType == EServerRawDataType::DataType_ObjSpecify2B_Reliable ||
		InRawDataType == EServerRawDataType::DataType_PlayerSpecify_Reliable ||
		InRawDataType == EServerRawDataType::DataType_RPC_Client_Reliable ||
		InRawDataType == EServerRawDataType::DataType_RPC_ObjClient_Reliable ||
		InRawDataType == EServerRawDataType::DataType_RPC_ObjClient1B_Reliable ||
		InRawDataType == EServerRawDataType::DataType_RPC_ObjClient2B_Reliable ||
		InRawDataType == EServerRawDataType::DataType_RPC_ObjNetMulticast_Reliable ||
		InRawDataType == EServerRawDataType::DataType_RPC_ObjNetMulticast1B_Reliable ||
		InRawDataType == EServerRawDataType::DataType_RPC_ObjNetMulticast2B_Reliable ||
		InRawDataType == EServerRawDataType::DataType_RPC_ObjSimulatedNetMulticast_Reliable ||
		InRawDataType == EServerRawDataType::DataType_RPC_ObjSimulatedNetMulticast1B_Reliable ||
		InRawDataType == EServerRawDataType::DataType_RPC_ObjSimulatedNetMulticast2B_Reliable;
}

bool FTsRepUtils::IsOtherGameNetConnectionRunning(const UNetConnection* InConn)
{
	for (TObjectIterator<UNetConnection> It; It; ++It)
	{
		if (*It != InConn)
		{
			// this means we're going create a new Connection.
			// like changing dedicated server.
			return true;
		}
	}
	return false;
}

bool FTsRepUtils::HasConnection(const UObject* InObj)
{
	bool bHasConnection = false;
	if (const auto InActor = Cast<AActor>(InObj))
	{
		bHasConnection = InActor->GetNetConnection() != nullptr;
	}
	else if (const auto InOuterActor = Cast<AActor>(InObj->GetOuter()))
	{
		bHasConnection = InOuterActor->GetNetConnection() != nullptr;
	}
	return bHasConnection;
}

bool FTsRepUtils::IsUniversalRelevancy(const FVector& InLocation1, const FVector& InLocation2)
{
	return FVector::DistSquared(InLocation1, InLocation2) < GUniversalRelevancyDistanceSquare;
}

FString FTsRepUtils::GetObjReplicatedName(UObject* InObj)
{
	FString ObjName = InObj->GetName();
	if (InObj->IsA(AActor::StaticClass()))
	{
		const AActor* InActor = Cast<AActor>(InObj);
		// Check if this is a Blueprint-derived class
		UClass* ObjClass = InActor->GetClass();
		if (Cast<UBlueprintGeneratedClass>(ObjClass) != nullptr)
		{
			// This is a Blueprint class, get the archetype package name
			const auto Archetype = InActor->GetArchetype()->GetPackage();
			ObjName = Archetype->GetName();
			// The '/' is a functional contract, not cosmetic: downstream code keys on it to decide
			// this name is an archetype path it can spawn a class from.
			check(ObjName.Contains(TEXT("/")));
		}
		// Otherwise, it's a pure C++ class, return the name directly
	}
	return ObjName;
}

void FTsRepUtils::ExecToGameInstance(const FString& InCmd)
{
	check(IsInGameThread());
	UNetDriver* NetDriver = Cast<UNetDriver>(FTsRep::Cache().NetDriver);
	ExecToGameInstance(InCmd, NetDriver ? NetDriver->GetWorld() : nullptr);
}

void FTsRepUtils::ExecToGameInstance(const FString& InCmd, UWorld* InWorld)
{
	check(IsInGameThread());
	if (UGameInstance* Instance = InWorld ? InWorld->GetGameInstance() : nullptr)
	{
		if (!Instance->Exec(InWorld, *InCmd) && !IsRunningDedicatedServer() &&
			(InCmd.StartsWith(TEXT("ClientReturnToMainMenu")) || InCmd.StartsWith(TEXT("ClientDisconnectNow"))))
		{
			Instance->ReturnToMainMenu();
		}
	}
}

// Process-global one-shot guard for IncompatibleServer kicks (see header doc). File-static so it
// outlives game instance recreation during the return-to-login restart.
static TAtomic<bool> GIncompatibleServerKickSent{ false };

bool FTsRepUtils::IsIncompatibleServerKickSent()
{
	return GIncompatibleServerKickSent.Load();
}

bool FTsRepUtils::TryMarkIncompatibleServerKickSent()
{
	return !GIncompatibleServerKickSent.Exchange(true);
}

void FTsRepUtils::MarkIncompatibleServerKickSent()
{
	GIncompatibleServerKickSent.Store(true);
}

void FTsRepUtils::ClearIncompatibleServerKickSent()
{
	GIncompatibleServerKickSent.Store(false);
}

// Cache for storing unique numbers for objects to avoid recalculating
static TMap<uint32, PLAYER_UNIQUE_TYPE> GUniqueNumberCache;
// Maximum size for the cache to prevent unbounded growth
static constexpr int32 MaxCacheSize = 1000;

// Console variable to enable/disable unique number cache optimization
bool GIsUniqueNumberCacheEnabled = true;
FAutoConsoleVariableRef CVarIsUniqueNumberCacheEnabled(
	TEXT("tsrep.IsUniqueNumberCacheEnabled"),
	GIsUniqueNumberCacheEnabled,
	TEXT("If enabled, will cache unique numbers for objects to avoid recalculating. Default is true.")
);

// Number of bits per byte for bit/byte conversions
static constexpr int32 kBitsPerByte = 8;

PLAYER_UNIQUE_TYPE FTsRepUtils::GetUniqueNumberFromObj(UObject* InObj)
{
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_GetUniqueNumberFromObj)
	if (!InObj)
	{
		return 0;
	}

	// Client identity belongs to the current primary bootstrap. Do not cache it by object across
	// reconnect/travel, and never manufacture an identity from the machine's local IP address.
	if (!IsRunningDedicatedServer()) return GetUniqueNumberFromClient();
	// Check cache first to avoid recalculation
	const uint32 ObjUniqueId = FTsRepUtils::GetUniqueID(InObj);
	if (GIsUniqueNumberCacheEnabled)
	{
		if (PLAYER_UNIQUE_TYPE* CachedResult = GUniqueNumberCache.Find(ObjUniqueId))
		{
			return *CachedResult;
		}
	}

	PLAYER_UNIQUE_TYPE Result = 0;

	const AActor* Actor = Cast<AActor>(InObj);
	if (!Actor)
	{
		// Maybe ActorComponent
		Actor = Cast<AActor>(InObj->GetOuter());
	}
	if (!Actor)
	{
		return 0;
	}

	UNetConnection* NetConnection = Actor->GetNetConnection();
	if (!NetConnection)
	{
		auto PlayerState = Cast<APlayerState>(InObj);
		if (!PlayerState)
		{
			// Find it from PlayerController
			if (const auto PlayerController = Cast<APlayerController>(InObj))
			{
				PlayerState = PlayerController->PlayerState;
			}
			else if (const auto Pawn = Cast<APawn>(InObj))
			{
				// Find it from Pawn
				PlayerState = Pawn->GetPlayerState();
			}
		}

		if (PlayerState)
		{
			// Maybe PlayerState
			const auto Driver = InObj->GetWorld()->NetDriver;
			for (auto Client : Driver->ClientConnections)
			{
				if (Client.Get()->PlayerId == PlayerState->GetUniqueId())
				{
					NetConnection = Client;
					break;
				}
			}
		}
	}

	Result = NetConnection ? GetUniqueNumberFromNetConnection(NetConnection) : 0;

	// Cache the result
	if (GIsUniqueNumberCacheEnabled)
	{
		if (GUniqueNumberCache.Num() >= MaxCacheSize)
		{
			// If cache is full, remove a random entry
			// For better performance, we could implement LRU eviction instead
			GUniqueNumberCache.Reset();
		}
		if (Result)
		{
			GUniqueNumberCache.Add(ObjUniqueId, Result);
		}
	}
	return Result;
}

PLAYER_UNIQUE_TYPE FTsRepUtils::GetUniqueNumberFromNetConnection(UNetConnection* InConnection)
{
	check(IsRunningDedicatedServer())
	if (InConnection == nullptr)
	{
		return 0;
	}
	if (const UGameNetConnection* GameConnection = Cast<UGameNetConnection>(InConnection);
		GameConnection && GameConnection->LocalPlayerId != 0)
	{
		INC_DWORD_STAT(STAT_RepUtils_ConnectionIdCacheHits);
		return GameConnection->LocalPlayerId;
	}
	INC_DWORD_STAT(STAT_RepUtils_ConnectionIdSlowParses);
	// No address fallback: a non-TsRep/unregistered connection has no opaque identity.
	return 0;
}

void FTsRepUtils::GetIPAndPortFromUniqueNumber(const PLAYER_UNIQUE_TYPE UniqueNumber, FString& OutIP, uint16& OutPort)
{
	FTsRepEndpointKey PrimaryEndpoint;
	if (FTsRep::Cache().TryGetPrimaryEndpointForDiagnostics(UniqueNumber, PrimaryEndpoint))
	{
		const FString Address = PrimaryEndpoint.ToAddressString();
		// Existing diagnostic callers append ":port" to OutIP. Bracket IPv6 so that
		// those logs remain unambiguous without touching the transport or every caller.
		OutIP = PrimaryEndpoint.IsIPv6()
			? FString::Printf(TEXT("[%s]"), *Address)
			: Address;
		OutPort = PrimaryEndpoint.Port;
		return;
	}
	OutIP = FString::Printf(TEXT("PlayerId=%llu"), UniqueNumber);
	OutPort = 0;
}

FString FTsRepUtils::GetIPAndPortFromUniqueNumber(const PLAYER_UNIQUE_TYPE UniqueNumber)
{
	FTsRepEndpointKey PrimaryEndpoint;
	if (FTsRep::Cache().TryGetPrimaryEndpointForDiagnostics(UniqueNumber, PrimaryEndpoint))
	{
		return PrimaryEndpoint.ToString();
	}
	return FString::Printf(TEXT("PlayerId=%llu"), UniqueNumber);
}

float FTsRepUtils::CalculateReplicationLODFactor(PLAYER_UNIQUE_TYPE InPlayerUniqueId, OBJECT_UNIQUE_TYPE InObjectUniqueId, bool bIsRPC)
{
	if (!GIsReplicationLODEnabled || InObjectUniqueId == 0)
	{
		return bIsRPC ? GRPCLODLevel1Factor : GReplicationLODLevel1Factor; // Default factor for RPCs or properties if LOD is not enabled
	}

	// Check bAlwaysRelevant if data is provided
	if (!FObjGUIDCacheData::Get().Contains(InObjectUniqueId) ||
		(FObjGUIDCacheData::Get()[InObjectUniqueId].bAlwaysRelevant || FObjGUIDCacheData::Get()[InObjectUniqueId].OwnerPlayerUniqueId == InPlayerUniqueId))
	{
		return bIsRPC ? GRPCLODLevel1Factor : GReplicationLODLevel1Factor; // Always relevant, use LOD level 1 factor
	}

	const double Distance = FObjGUIDCacheData::Get().GetDistance(InObjectUniqueId, InPlayerUniqueId);

	if (bIsRPC)
	{
		if (Distance <= GRPCLODLevel2Threshold)
		{
			return GRPCLODLevel1Factor;
		}
		else if (Distance <= GRPCLODLevel3Threshold)
		{
			return GRPCLODLevel2Factor;
		}
		else if (Distance <= GRPCLODLevel4Threshold)
		{
			return GRPCLODLevel3Factor;
		}
		else
		{
			return GRPCLODLevel4Factor;
		}
	}
	else // Properties
	{
		if (Distance <= GReplicationLODLevel2Threshold)
		{
			return GReplicationLODLevel1Factor;
		}
		else if (Distance <= GReplicationLODLevel3Threshold)
		{
			return GReplicationLODLevel2Factor;
		}
		else if (Distance <= GReplicationLODLevel4Threshold)
		{
			return GReplicationLODLevel3Factor;
		}
		else
		{
			return GReplicationLODLevel4Factor;
		}
	}
}

bool FTsRepUtils::IsRelevancyFor(const PLAYER_UNIQUE_TYPE PlayerUniqueID, const OBJECT_UNIQUE_TYPE InObjUniqueId, bool& bOutNewlyAdded)
{
	bOutNewlyAdded = false;

	// Checked before touching the maps so a blocked/replay caller pays nothing.
	if (GIsBlockAllRelevancyEnabled)
	{
		return false;
	}
	if (PlayerUniqueID == REPLAY_CLIENT_UNIQUE_ID)
	{
		return true;
	}

	// Unknown object: the per-object queries all answered "false / default" for a missing entry, and
	// a default-constructed pair reproduces exactly that (no relevancy, no owner, no parent, and
	// GetNetCullDistanceSquaredPair falls back to GDefaultVisibleDistance just as the old
	// GetNetCullDistanceSquared(missing id) did), so the cached form needs no separate branch.
	static const FTsRepNetGUIDPairData sEmptyPair;
	const FTsRepNetGUIDPairData* ObjPair = FObjGUIDCacheData::Get().Find(InObjUniqueId);

	FVector_NetQuantize PlayerLocation(FVector::ZeroVector);
	const bool bHasPlayerLocation = FTsRep::Cache().PlayerLocationList.Find(PlayerUniqueID, PlayerLocation);
	return IsRelevancyForCached(PlayerUniqueID, InObjUniqueId, ObjPair ? *ObjPair : sEmptyPair,
		bHasPlayerLocation ? &PlayerLocation : nullptr, bOutNewlyAdded);
}

template<bool bDiagnostic>
static bool IsRelevancyForCachedImpl(const PLAYER_UNIQUE_TYPE PlayerUniqueID, const OBJECT_UNIQUE_TYPE InObjUniqueId,
	const FTsRepNetGUIDPairData& InObjPair, const FVector* InPlayerLocation, bool& bOutNewlyAdded,
	FTsRepRelevancyDiagnostic* Diagnostic)
{
	// Gated for the same reason as the ServerTickArchive3.x per-object scopes: this fires once per
	// (player, object) pair -- ~20k times per tick per tier thread -- so leaving it on inflates the
	// measured cost of the very loop it sits in. It compiles out in Shipping either way.
	CONDITIONAL_SCOPE_CYCLE_COUNTER(STAT_TsRepThread_IsRelevancyFor, GObjPlayerPerObjectStatEnable != 0);

	bOutNewlyAdded = false;
	if constexpr (bDiagnostic)
	{
		*Diagnostic = {};
		Diagnostic->bHasValidOuter = InObjPair.OuterNetGUID.IsValid();
	}
	const auto Finish = [&](ETsRepRelevancyOutcome Outcome, bool bRelevant)
	{
		if constexpr (bDiagnostic) Diagnostic->Outcome = Outcome;
		return bRelevant;
	};

	if (GIsBlockAllRelevancyEnabled)
	{
		return Finish(ETsRepRelevancyOutcome::BlockedAll, false);
	}

	if (PlayerUniqueID == REPLAY_CLIENT_UNIQUE_ID)
	{
		return Finish(ETsRepRelevancyOutcome::ReplayRelevant, true);
	}

	auto& ObjCache = FObjGUIDCacheData::Get();

	// Relevancy already established on the GameThread side. Checked first, and the parent id is
	// resolved lazily below, because this branch is the common hit and used to pay for
	// GetParentObjUniqueId (2-3 map lookups) before ever testing it.
	if (FObjGUIDCacheData::IsRelevancyPair(InObjPair, PlayerUniqueID))
	{
		return Finish(ETsRepRelevancyOutcome::EstablishedRelevant, true);
	}

	const OBJECT_UNIQUE_TYPE ParentObjUniqueId = ObjCache.GetParentObjUniqueIdPair(InObjPair);
	if constexpr (bDiagnostic) Diagnostic->bParentResolved = ParentObjUniqueId > 0;

	// Every remaining path reaches this having already established IsRelevancyPair == false above,
	// so what the old LambdaFun_SaveRelevancy re-checked (ObjectGUIDLookupMap is a TThreadSingleton;
	// no other thread can flip the answer mid-call) was always true. Assign directly.
	if (ParentObjUniqueId > 0 && ObjCache.IsRelevancy(PlayerUniqueID, ParentObjUniqueId))
	{
		// Inherit the parent's relevancy.
		bOutNewlyAdded = true;
		return Finish(ETsRepRelevancyOutcome::ParentInheritedRelevant, true);
	}
	if (InObjPair.bOnlyRelevancyToOwner)
	{
		// Owner-only object whose owner check (inside IsRelevancyPair) already failed, and whose
		// parent -- if any -- is not relevant either. Distance can never make it relevant.
		return Finish(ETsRepRelevancyOutcome::OwnerOnlyReject, false);
	}

	if (!GIsRelevancyDistanceCalculationEnabled)
	{
		return Finish(ETsRepRelevancyOutcome::DistanceDisabledReject, false);
	}

	if (!InPlayerLocation)
	{
		// No cached location for this player yet (e.g. first frame before the pawn's
		// PreReplication/PossessedBy has run). SavePlayerLocation keeps that map coherent every
		// tick, so a persistent miss indicates the player's pawn is not yet saving location -- not
		// relevant this frame. Verbose-level only; this used to be an EnsureAlwaysMsgf that flooded
		// the log with Errors on every check.
		UE_LOG(LogTsRep, Verbose, TEXT("PlayerUniqueID: %llu has no cached location yet; skipping distance relevancy this frame."), PlayerUniqueID);
		return Finish(ETsRepRelevancyOutcome::MissingPlayerLocationReject, false);
	}

	// Resolve the object location once. The old code ran this whole block twice -- once against the
	// object's own cull distance and once against the parent's -- resolving the SAME location both
	// times, because the fallback-to-parent-location logic is identical either way. Only the
	// threshold differed, so testing against the larger of the two is equivalent.
	//
	// Explicitly zero-initialized: FVector_NetQuantize's default ctor leaves the components
	// UNINITIALIZED, and TThreadSafeMapRW::Find only writes OutValue on a hit -- so on a miss the
	// IsNearlyZero() test below read indeterminate stack memory. Zero is what the miss path already
	// meant to express ("no known location, not relevant by distance").
	FVector_NetQuantize ObjLocation(FVector::ZeroVector);
	FTsRep::Cache().ObjLocationList.Find(InObjUniqueId, ObjLocation);
	if (ObjLocation.IsNearlyZero() && ParentObjUniqueId > 0)
	{
		// Try Parent.
		if constexpr (bDiagnostic) Diagnostic->bParentLocationFallback = true;
		FTsRep::Cache().ObjLocationList.Find(ParentObjUniqueId, ObjLocation);
	}
	if (ObjLocation.IsNearlyZero())
	{
		return Finish(ETsRepRelevancyOutcome::MissingObjectLocationReject, false);
	}

	double VisibleDistanceSqrd = FObjGUIDCacheData::GetNetCullDistanceSquaredPair(InObjPair);
	if (ParentObjUniqueId > 0)
	{
		VisibleDistanceSqrd = FMath::Max(VisibleDistanceSqrd, ObjCache.GetNetCullDistanceSquared(ParentObjUniqueId));
	}

	if (FVector::DistSquared(*InPlayerLocation, ObjLocation) < VisibleDistanceSqrd)
	{
		bOutNewlyAdded = true;
		return Finish(ETsRepRelevancyOutcome::DistanceRelevant, true);
	}
	return Finish(ETsRepRelevancyOutcome::OutsideCullReject, false);
}

bool FTsRepUtils::IsRelevancyForCached(PLAYER_UNIQUE_TYPE PlayerUniqueID, OBJECT_UNIQUE_TYPE InObjUniqueId,
	const FTsRepNetGUIDPairData& InObjPair, const FVector* InPlayerLocation, bool& bOutNewlyAdded)
{
	return IsRelevancyForCachedImpl<false>(PlayerUniqueID, InObjUniqueId, InObjPair, InPlayerLocation, bOutNewlyAdded, nullptr);
}

bool FTsRepUtils::IsRelevancyForCachedDiagnostic(PLAYER_UNIQUE_TYPE PlayerUniqueID, OBJECT_UNIQUE_TYPE InObjUniqueId,
	const FTsRepNetGUIDPairData& InObjPair, const FVector* InPlayerLocation, bool& bOutNewlyAdded,
	FTsRepRelevancyDiagnostic& OutDiagnostic)
{
	return IsRelevancyForCachedImpl<true>(PlayerUniqueID, InObjUniqueId, InObjPair, InPlayerLocation, bOutNewlyAdded, &OutDiagnostic);
}

bool FTsRepUtils::IsNetRelevantFor(const AActor* Actor, PLAYER_UNIQUE_TYPE InPlayerUniqueId)
{
	SCOPE_CYCLE_COUNTER(STAT_RepUtils_IsNetRelevantFor);
	if (!IsValid(Actor))
	{
		return false;
	}

// Find the matching NetConnection in ClientConnections by InPlayerUniqueId.
	const auto NetDriver = Cast<UGameNetDriver>(FTsRep::Cache().NetDriver);
	if (!NetDriver)
	{
		return false;
	}

	APlayerController* PlayerController = nullptr;
	for (UNetConnection* Client : NetDriver->ClientConnections)
	{
		if (!IsValid(Client))
		{
			continue;
		}
		INC_DWORD_STAT(STAT_RepUtils_RelevancyConnectionsScanned);
		// Compare against the id already cached on the connection instead of recomputing it.
		// GetUniqueNumberFromNetConnection allocates an FString (RemoteAddr->ToString) and parses it
		// back with FIPv4Address::Parse on every call, uncached -- so this scan used to cost
		// O(connections) string allocations per call, and callers invoke it once per player, making
		// the registration path O(players^2) in string parsing. A profile capture showed three
		// TsRep_SaveRelevancy tasks at ~15ms each almost entirely from this.
		//
		// UGameNetConnection::LocalPlayerId is assigned from that exact function in
		// InitRemoteConnection, so the cached value is identical by construction. It is deliberately
		// reset to 0 on a restarted handshake / cleanup; a 0 id can never match a caller's non-zero
		// InPlayerUniqueId, and matching a stale post-reset connection would be wrong anyway, so
		// skipping those is the correct behaviour rather than a regression.
		//
		// Non-UGameNetConnection clients keep the old slow path so behaviour is unchanged for them.
		const UGameNetConnection* GameClient = Cast<UGameNetConnection>(Client);
		const PLAYER_UNIQUE_TYPE ClientPlayerId = GameClient
			? GameClient->LocalPlayerId
			: GetUniqueNumberFromNetConnection(Client);
		if (ClientPlayerId == InPlayerUniqueId)
		{
			INC_DWORD_STAT(STAT_RepUtils_RelevancyConnectionMatches);
			PlayerController = Client->PlayerController;
			break;
		}
	}

	if (!PlayerController)
	{
		INC_DWORD_STAT(STAT_RepUtils_RelevancyConnectionMisses);
		return false;
	}

// Get the ViewTarget, usually the player's Pawn.
	AActor* ViewTarget = PlayerController->GetViewTarget();
	if (!ViewTarget)
	{
		ViewTarget = PlayerController;
	}

	return Actor->IsNetRelevantFor(PlayerController, ViewTarget, ViewTarget->GetActorLocation());
}

void FTsRepUtils::Debug(const FString& InStr)
{
	UE_LOG(LogNet, Log, TEXT("%s"), *InStr);
}

FString FTsRepUtils::SaveToFile(const FString& InFileName, const FString& InContent, const FString& InDestinationPath)
{
	const FDateTime Now = FDateTime::Now();
	const FString DateTimeString = Now.ToString(TEXT("%Y%m%d_%H%M%s"));

	// Use custom destination path if provided, otherwise use default location
	FString BaseDir;
	if (!InDestinationPath.IsEmpty())
	{
		BaseDir = InDestinationPath;
	}
	else
	{
		BaseDir = FPaths::ProjectSavedDir() / TEXT("Profiling") / TEXT("Rep");
	}

	const FString Filename = BaseDir / FString::Printf(TEXT("%s_%s.txt"), *InFileName, *DateTimeString);
	return FFileHelper::SaveStringToFile(InContent, *Filename) ? Filename : TEXT("");
}

FNetworkGUID FTsRepUtils::GetOuterNetGUID(const FNetworkGUID& InNetGUID)
{
	if (auto NetDriver = Cast<UGameNetDriver>(FTsRep::Cache().NetDriver))
	{
		if (auto GuidCache = NetDriver->GuidCache)
		{
			return GuidCache->GetOuterNetGUID(InNetGUID);
		}
	}
	return FNetworkGUID();
}

UPackageMap* FTsRepUtils::GetPackageMap(UObject* InObj)
{
	check(IsInGameThread());
	UPackageMap* RetPackageMap = nullptr;
	if (auto NetDriver = Cast<UGameNetDriver>(FTsRep::Cache().NetDriver))
	{
		if (InObj &&
			InObj->GetWorld() &&
			InObj->GetWorld()->NetDriver)
		{
			for (auto NetConnection : NetDriver->ClientConnections)
			{
				if (IsValid(NetConnection) && IsValid(NetConnection->PackageMap))
				{
					RetPackageMap = NetConnection->PackageMap.Get();
				}
			}
		}
	}
	return RetPackageMap;
}

FNetworkGUID FTsRepUtils::GetNetGUID(UObject* InObj)
{
	if (!IsValid(InObj) || InObj->IsUnreachable())
	{
		return FNetworkGUID();
	}
	UNetDriver* NetDriver = Cast<UNetDriver>(FTsRep::Cache().NetDriver);
	if (!IsValid(NetDriver))
	{
		UE_LOG(LogNet, Warning, TEXT("GetNetGUID: NetDriver == null or Invalid. Object: %s"), *InObj->GetName());
		return FNetworkGUID();
	}
	if (NetDriver->GetWorld() != InObj->GetWorld())
	{
		return FNetworkGUID();
	}
	if (!NetDriver->GuidCache.IsValid())
	{
		return FNetworkGUID();
	}
	return NetDriver->GuidCache->GetNetGUID(InObj);
}

TArray<FTsRepNetGUIDPairData> FTsRepUtils::GetNetGUIDsBy(UObject* InObj)
{
	TArray<FTsRepNetGUIDPairData> RetNetGUIDs;
	auto NetDriver = Cast<UGameNetDriver>(FTsRep::Cache().NetDriver);
	UPackageMap* PackageMap = FTsRepUtils::GetPackageMap(InObj);
	FNetworkGUID OutGUID;
	if (NetDriver && PackageMap)
	{
		auto LambdaFindNetGUID = [PackageMap, NetDriver](TArray<FTsRepNetGUIDPairData>& OutNetGUIDs, UObject* InToFindObj) -> FNetworkGUID
			{
				if (!InToFindObj)
				{
					return FNetworkGUID();
				}
				FNetworkGUID ObjNetGUID;
				FBitWriter NetGUIDWriter(0, true);
				PackageMap->SerializeObject(NetGUIDWriter, InToFindObj ? InToFindObj->GetClass() : nullptr, InToFindObj, &ObjNetGUID);
				// Send NetGUID to Player.
				const FNetworkGUID OuterGUID = NetDriver->GuidCache.Get()->GetOuterNetGUID(ObjNetGUID);
				const FString ObjName = InToFindObj ? InToFindObj->GetName() : TEXT("");
				OutNetGUIDs.Add(
					FTsRepNetGUIDPairData
					{
						FTsRepUtils::GetUniqueNumberFromObj(InToFindObj),
						0,
						OuterGUID,
						ObjNetGUID
						,ObjName
					}
				);
				return ObjNetGUID;
			};
		OutGUID = LambdaFindNetGUID(RetNetGUIDs, InObj);
		UObject* OuterObj = InObj;
		while (OuterObj && OuterObj->GetOuter())
		{
			OuterObj = OuterObj->GetOuter();
			// Try to Find the Outer.
			LambdaFindNetGUID(RetNetGUIDs, OuterObj);
		}
	}
	return RetNetGUIDs;
}

// Helper function to collect and sort RPC functions for a class
static void CollectSortedRPCFunctions(const UClass* TargetClass, TArray<UFunction*>& OutRPCFunctions)
{
	OutRPCFunctions.Reset();
	if (!TargetClass)
	{
		return;
	}

	for (TFieldIterator<UFunction> It(TargetClass); It; ++It)
	{
		if (It->HasAnyFunctionFlags(FUNC_NetMulticast | FUNC_NetClient | FUNC_NetServer))
		{
			OutRPCFunctions.Add(*It);
		}
	}

	OutRPCFunctions.Sort([](UFunction& LHS, UFunction& RHS)
		{
			return LHS.GetName().Compare(RHS.GetName()) < 0;
		});
}

namespace
{
	// One entry in a class's RPC wire layout. Function is stable per layout generation. ComponentName
	// is NAME_None when the function is executed on the object itself, otherwise it is the (unique)
	// name of the owning component, resolved to a live instance lazily at lookup time.
	struct FRPCLayoutSlot
	{
		UFunction* Function = nullptr;
		FName ComponentName = NAME_None;
	};

	// Per-class cache of sorted net-RPC functions. The sorted list depends only on the class layout,
	// which is static at runtime, so it is safe to reuse across RPCs. Dynamic RPC registration bumps
	// the shared layout generation (FTsRepUtils::InvalidateRPCFunctionLayout), which lazily clears the
	// cache. Storage is thread_local so each caller thread owns its map without locking, matching the
	// send-path cache pattern in TsRep.cpp.
	static const TArray<UFunction*>& GetCachedSortedRPCFunctions(const UClass* TargetClass)
	{
		static thread_local TMap<const UClass*, TArray<UFunction*>> Cache;
		static thread_local uint32 CachedGeneration = 0;
		static const TArray<UFunction*> EmptyList;

		if (!TargetClass)
		{
			return EmptyList;
		}

		const uint32 CurrentGeneration = FTsRepUtils::GetRPCLayoutGeneration();
		if (CachedGeneration != CurrentGeneration)
		{
			Cache.Reset();
			CachedGeneration = CurrentGeneration;
		}

		if (const TArray<UFunction*>* Found = Cache.Find(TargetClass))
		{
			return *Found;
		}

		TArray<UFunction*>& NewList = Cache.Add(TargetClass);
		CollectSortedRPCFunctions(TargetClass, NewList);
		return NewList;
	}

	// Appends the source object's sorted net-RPC functions into the recipe, deduplicating by name.
	// ComponentName identifies where each slot executes: NAME_None for the actor/object itself, or the
	// component's unique name for a component-contributed function.
	static void AppendUniqueRPCFunctionSlots(const UClass* SourceClass, FName ComponentName,
		TSet<FString>& SeenFunctionNames, TArray<FRPCLayoutSlot>& OutSlots)
	{
		const TArray<UFunction*>& RPCFunctions = GetCachedSortedRPCFunctions(SourceClass);
		for (UFunction* Function : RPCFunctions)
		{
			const FString FunctionName = Function->GetName();
			if (SeenFunctionNames.Contains(FunctionName))
			{
				continue;
			}
			SeenFunctionNames.Add(FunctionName);
			OutSlots.Add({ Function, ComponentName });
		}
	}

	static void BuildRPCLayoutRecipe(UObject* InObj, TArray<FRPCLayoutSlot>& OutSlots)
	{
		OutSlots.Reset();
		if (!IsValid(InObj))
		{
			return;
		}

		TSet<FString> SeenFunctionNames;
		AppendUniqueRPCFunctionSlots(InObj->GetClass(), NAME_None, SeenFunctionNames, OutSlots);

		if (const AActor* Actor = Cast<AActor>(InObj))
		{
			TArray<UActorComponent*> ActorComponents;
			Actor->GetComponents(ActorComponents);
			ActorComponents.Sort([](UActorComponent& LHS, UActorComponent& RHS)
			{
				return LHS.GetName().Compare(RHS.GetName()) < 0;
			});
			for (const UActorComponent* ActorComp : ActorComponents)
			{
				if (!::IsValid(ActorComp))
				{
					continue;
				}
				AppendUniqueRPCFunctionSlots(ActorComp->GetClass(), ActorComp->GetFName(), SeenFunctionNames, OutSlots);
			}
		}
	}

	// Per-class cache of the RPC wire layout recipe. Like the function-list cache above, the layout is a
	// pure function of the class: the send path (GetRPCFunctionIndex) already caches the wire index per
	// (class, function) and reuses it across every instance, so the wire contract is per-class. Caching
	// the receive-side layout the same way cannot desync sender and receiver. thread_local, generation-
	// gated, matching the send-path cache pattern in TsRep.cpp.
	static const TArray<FRPCLayoutSlot>& GetCachedRPCLayout(UObject* InObj)
	{
		static thread_local TMap<const UClass*, TArray<FRPCLayoutSlot>> Cache;
		static thread_local uint32 CachedGeneration = 0;
		static const TArray<FRPCLayoutSlot> EmptyLayout;

		if (!IsValid(InObj))
		{
			return EmptyLayout;
		}

		const uint32 CurrentGeneration = FTsRepUtils::GetRPCLayoutGeneration();
		if (CachedGeneration != CurrentGeneration)
		{
			Cache.Reset();
			CachedGeneration = CurrentGeneration;
		}

		const UClass* ObjClass = InObj->GetClass();
		if (const TArray<FRPCLayoutSlot>* Found = Cache.Find(ObjClass))
		{
			return *Found;
		}

		TArray<FRPCLayoutSlot>& NewLayout = Cache.Add(ObjClass);
		BuildRPCLayoutRecipe(InObj, NewLayout);
		return NewLayout;
	}

	// Resolves the live object a layout slot executes on. NAME_None slots run on InObj itself; component
	// slots find the one live component with the matching unique name (no copy, no sort, no allocation).
	static UObject* ResolveSlotExecutionObject(UObject* InObj, FName ComponentName)
	{
		if (ComponentName.IsNone())
		{
			return InObj;
		}
		const AActor* Actor = Cast<AActor>(InObj);
		if (!Actor)
		{
			return nullptr;
		}
		for (UActorComponent* ActorComp : Actor->GetComponents())
		{
			if (::IsValid(ActorComp) && ActorComp->GetFName() == ComponentName)
			{
				return ActorComp;
			}
		}
		return nullptr;
	}
}

uint16 FTsRepUtils::GetRPCFunctionIndex(UObject* InObj, const UFunction* RPCFunction, bool& bOutFound)
{
	SCOPE_CYCLE_COUNTER(STAT_RepUtils_GetRPCFunctionIndex);
	bOutFound = false;
	if (!IsValid(InObj) || !IsValid(RPCFunction))
	{
		return 0;
	}

	const TArray<FRPCLayoutSlot>& Layout = GetCachedRPCLayout(InObj);
	if (!EnsureMsgf(static_cast<uint64>(Layout.Num()) <= static_cast<uint64>(MAX_uint16) + 1,
		TEXT("RPC layout exceeds uint16 wire index capacity. Obj:%s Count:%d"), *InObj->GetName(), Layout.Num()))
	{
		return 0;
	}

	// Match by FName index (no string allocation), consistent with the name-based dedup used to build
	// the layout. Sort order is still by string compare inside CollectSortedRPCFunctions, so the wire
	// index for a given function is unchanged.
	const FName TargetFunctionName = RPCFunction->GetFName();
	for (int32 Index = 0; Index < Layout.Num(); ++Index)
	{
		if (Layout[Index].Function->GetFName() == TargetFunctionName)
		{
			bOutFound = true;
			return static_cast<uint16>(Index);
		}
	}
	return 0;
}

bool FTsRepUtils::GetRPCFunctionByIndex(UObject* InObj, uint32 InFunctionIndex, UObject*& OutExecutionObject,
	UFunction*& OutFunction)
{
	OutExecutionObject = nullptr;
	OutFunction = nullptr;

	const TArray<FRPCLayoutSlot>& Layout = GetCachedRPCLayout(InObj);
	if (!Layout.IsValidIndex(static_cast<int32>(InFunctionIndex)))
	{
		return false;
	}

	const FRPCLayoutSlot& Slot = Layout[InFunctionIndex];
	OutExecutionObject = ResolveSlotExecutionObject(InObj, Slot.ComponentName);
	OutFunction = Slot.Function;
	return IsValid(OutExecutionObject) && IsValid(OutFunction);
}

UFunction* FTsRepUtils::GetRPCFunctionByIndex(UObject* InObj, uint32 InFunctionIndex)
{
	UObject* ExecutionObject = nullptr;
	UFunction* Function = nullptr;
	return GetRPCFunctionByIndex(InObj, InFunctionIndex, ExecutionObject, Function) ? Function : nullptr;
}

uint32 FTsRepUtils::GetRPCLayoutGeneration()
{
	return GRPCLayoutGeneration.Load();
}

void FTsRepUtils::InvalidateRPCFunctionLayout()
{
	++GRPCLayoutGeneration;
}

UObject* FTsRepUtils::GetObjectFromNetGUID(int64 InNetGUID)
{
	const UGameNetDriver* NetDriver = static_cast<UGameNetDriver*>(FTsRep::Cache().NetDriver);
	if (!NetDriver)
	{
		return nullptr;
	}
	if (!NetDriver->GuidCache.IsValid())
	{
		return nullptr;
	}
	FNetworkGUID NetGUID;
	NetGUID.ObjectId = InNetGUID;
	UObject* Object = NetDriver->GuidCache->GetObjectFromNetGUID(NetGUID, false);
	return Object;
}

FString FTsRepUtils::DumpNetGUIDEntry(int64 InNetGUID)
{
	// GAME-THREAD part: engine GuidCache + live UObject only. The project-side FObjGUIDCacheData view
	// (Relevancy/PerPlayer/Outer) is per-thread and lives on the rep threads — see
	// DumpNetGUIDEntryRepThreadPart, dispatched via Exec_DumpNetGUIDEntry.
	FNetworkGUID NetGUID;
	NetGUID.ObjectId = InNetGUID;

	FString Out = FString::Printf(TEXT("DumpNetGUIDEntry[GameThread]: NetGUID[%lld]"), InNetGUID);

	UNetDriver* NetDriver = (FTsRep::IsValid() && FTsRep::Cache().NetDriver)
		? Cast<UNetDriver>(FTsRep::Cache().NetDriver) : nullptr;
	if (!NetDriver || !NetDriver->GuidCache.IsValid())
	{
		Out += TEXT(" GuidCache[<unavailable>]");
		Out += TEXT(" GetObject[<null>, Valid=false]");
		return Out;
	}

	const TSharedRef<FNetGUIDCache>& GuidCache = NetDriver->GuidCache.ToSharedRef();
	const bool bRegistered = GuidCache->IsGUIDRegistered(NetGUID);
	const bool bPending = GuidCache->IsGUIDPending(NetGUID);
	const bool bAcked = FTsRep::Cache().IsObjAcked(NetGUID);
	Out += FString::Printf(TEXT(" Acked[%s] GuidCache[Registered=%s, Pending=%s"),
		bAcked ? TEXT("true") : TEXT("false"),
		bRegistered ? TEXT("true") : TEXT("false"),
		bPending ? TEXT("true") : TEXT("false"));

	if (const FNetGuidCacheObject* CacheObj = GuidCache->ObjectLookup.Find(NetGUID))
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
			GuidCache->ImportedNetGuids.Contains(NetGUID) ? TEXT("true") : TEXT("false"),
			GuidCache->PendingOuterNetGuids.Contains(NetGUID) ? TEXT("true") : TEXT("false"));
	}
	Out += TEXT("]");

	UObject* ResolvedObj = GuidCache->GetObjectFromNetGUID(NetGUID, false);
	Out += FString::Printf(TEXT(" GetObject[%s, Valid=%s]"),
		ResolvedObj ? *ResolvedObj->GetName() : TEXT("<null>"),
		(ResolvedObj && ::IsValid(ResolvedObj)) ? TEXT("true") : TEXT("false"));

	// If the queried object is itself a live component, log its owning actor explicitly (name,
	// class, NetGUID). Game-thread only (touches UObjects).
	if (ResolvedObj && ResolvedObj->IsA<UActorComponent>())
	{
		if (AActor* OwningActor = Cast<AActor>(ResolvedObj->GetOuter()))
		{
			const FNetworkGUID OwnerNetGUID = GetNetGUID(OwningActor);
			Out += FString::Printf(TEXT(" ComponentOwner[Name=%s, Class=%s, NetGUID=%llu]"),
				*OwningActor->GetName(),
				*OwningActor->GetClass()->GetName(),
				OwnerNetGUID.ObjectId);
		}
	}

	Out += TEXT(" | RepThread relevancy view logged separately (Exec_DumpNetGUIDEntry)");
	return Out;
}

FString FTsRepUtils::DumpNetGUIDEntryRepThreadPart(int64 InNetGUID)
{
	// REP-THREAD part: the project's per-NetGUID tracking table (FObjGUIDCacheData, a per-thread
	// singleton populated only on rep threads — and the same instance the send paths consult). This
	// is the authoritative relevancy/tracking view; reading it on the game thread reports false
	// "not tracked" because that thread's instance is empty. Pure thread-local data only (no live
	// UObject access).
	FNetworkGUID NetGUID;
	NetGUID.ObjectId = InNetGUID;

	FString Out = FString::Printf(TEXT("DumpNetGUIDEntry[RepThread]: NetGUID[%lld]"), InNetGUID);

	// Non-const ref: GetObjName / GetDistance are non-const members, so we can't hold this as const.
	FObjGUIDCacheData& ObjGUIDCache = FObjGUIDCacheData::Get();
	// Primary lookup: NetGUID -> ObjUniqueId via the reverse map, then forward map. The send paths
	// gate on the forward map only, while the two maps can drift, so a reverse-map miss does NOT mean
	// the object is untracked. Fall back to a forward-map scan by NetGUID to report the real state.
	OBJECT_UNIQUE_TYPE ObjUniqueId = ObjGUIDCache.GetObjUniqueId(NetGUID);
	const FTsRepNetGUIDPairData* Pair = ObjGUIDCache.ObjectGUIDLookupMap.Find(ObjUniqueId);
	bool bFoundViaForwardScan = false;
	if (!Pair)
	{
		for (auto& It : ObjGUIDCache.ObjectGUIDLookupMap)
		{
			if (It.Value.NetGUID == NetGUID)
			{
				ObjUniqueId = It.Key;
				Pair = &It.Value;
				bFoundViaForwardScan = true;
				break;
			}
		}
	}
	if (Pair)
	{
		if (bFoundViaForwardScan)
		{
			Out += FString::Printf(TEXT(" ReverseMapMiss[forwardMapObjUniqueId=%u, ObjectUniqueIdLookupMap missing this NetGUID]"),
				ObjUniqueId);
		}
		const double NetCullDistM = FMath::Sqrt(FMath::Max(0.0, Pair->NetCullDistanceSquared)) / 100.0;
		Out += FString::Printf(TEXT(" Relevancy[ObjUniqueId=%u, ObjName=%s, OwnerPlayer=%llu, AlwaysRelevant=%s, OnlyToOwner=%s, NetCull=%.2fm, PlayersHasRelevancy=%d]"),
			ObjUniqueId,
			*ObjGUIDCache.GetObjName(ObjUniqueId),
			Pair->OwnerPlayerUniqueId,
			Pair->bAlwaysRelevant ? TEXT("true") : TEXT("false"),
			Pair->bOnlyRelevancyToOwner ? TEXT("true") : TEXT("false"),
			NetCullDistM,
			Pair->PlayersHasRelevancy.Num());

		// Per-player distance + relevancy for every connected player. Distance is 0 when either the
		// object's or the player's cached location is unavailable (e.g. object destroyed).
		const TArray<PLAYER_UNIQUE_TYPE> PlayerIds = FServerBroadcastClientsData::Get().GetValidKeys();
		for (PLAYER_UNIQUE_TYPE PlayerUniqueId : PlayerIds)
		{
			const double DistM = ObjGUIDCache.GetDistance(ObjUniqueId, PlayerUniqueId) / 100.0;
			const bool bRelevant = ObjGUIDCache.IsRelevancy(PlayerUniqueId, ObjUniqueId);
			const bool bOwner = ObjGUIDCache.IsOwner(PlayerUniqueId, ObjUniqueId);
			Out += FString::Printf(TEXT(" PerPlayer[Player=%llu, Owner=%s, Relevant=%s, Distance=%.2fm]"),
				PlayerUniqueId,
				bOwner ? TEXT("true") : TEXT("false"),
				bRelevant ? TEXT("true") : TEXT("false"),
				DistM);
		}

		// Outer object (project-cache only; the live UObject is dumped by the game-thread part).
		if (Pair->OuterNetGUID.IsValid())
		{
			Out += FString::Printf(TEXT(" Outer[NetGUID=%llu, ObjName=%s]"),
				Pair->OuterNetGUID.ObjectId,
				*ObjGUIDCache.GetObjName(Pair->OuterNetGUID));
		}
	}
	else
	{
		Out += TEXT(" Relevancy[<not tracked by FObjGUIDCacheData — absent from BOTH ObjectGUIDLookupMap and ObjectUniqueIdLookupMap on THIS rep thread>]");
	}

	return Out;
}

FString FTsRepUtils::AuditNetGUIDMaps(int32 InMaxSamples)
{
	FObjGUIDCacheData& Cache = FObjGUIDCacheData::Get();

	int32 ForwardCount = Cache.ObjectGUIDLookupMap.Num();
	int32 ReverseCount = Cache.ObjectUniqueIdLookupMap.Num();
	int32 ForwardWithoutReverse = 0;   // ObjectGUIDLookupMap entry whose NetGUID isn't mapped back to it
	int32 ReverseWithoutForward = 0;   // ObjectUniqueIdLookupMap entry pointing at an absent ObjUniqueId
	TArray<FString> Samples;

	// Forward -> reverse: each tracked object's NetGUID must resolve back to the same ObjUniqueId.
	for (const auto& It : Cache.ObjectGUIDLookupMap)
	{
		const uint32 ObjUniqueId = It.Key;
		const FNetworkGUID NetGUID = It.Value.NetGUID;
		const uint32* BackPtr = NetGUID.IsValid() ? Cache.ObjectUniqueIdLookupMap.Find(NetGUID) : nullptr;
		if (!BackPtr || *BackPtr != ObjUniqueId)
		{
			++ForwardWithoutReverse;
			if (Samples.Num() < InMaxSamples)
			{
				Samples.Add(FString::Printf(TEXT("FWD->REV miss: ObjUniqueId=%u NetGUID=%llu ObjName=%s back=%s"),
					ObjUniqueId, NetGUID.ObjectId, *It.Value.ObjName,
					BackPtr ? *FString::Printf(TEXT("%u"), *BackPtr) : TEXT("<none>")));
			}
		}
	}

	// Reverse -> forward: each NetGUID->ObjUniqueId entry must point at a live forward entry.
	for (const auto& It : Cache.ObjectUniqueIdLookupMap)
	{
		const FNetworkGUID NetGUID = It.Key;
		const uint32 ObjUniqueId = It.Value;
		if (!Cache.ObjectGUIDLookupMap.Contains(ObjUniqueId))
		{
			++ReverseWithoutForward;
			if (Samples.Num() < InMaxSamples)
			{
				Samples.Add(FString::Printf(TEXT("REV->FWD miss: NetGUID=%llu -> ObjUniqueId=%u (absent from forward map)"),
					NetGUID.ObjectId, ObjUniqueId));
			}
		}
	}

	const int32 TotalDrift = ForwardWithoutReverse + ReverseWithoutForward;
	FString Out = FString::Printf(
		TEXT("AuditNetGUIDMaps: Forward[%d] Reverse[%d] Drift[%d] (FwdWithoutRev=%d, RevWithoutFwd=%d) -> %s"),
		ForwardCount, ReverseCount, TotalDrift, ForwardWithoutReverse, ReverseWithoutForward,
		TotalDrift == 0 ? TEXT("CONSISTENT") : TEXT("DRIFT DETECTED"));
	for (const FString& S : Samples)
	{
		Out += TEXT("\n  ") + S;
	}
	if (TotalDrift > Samples.Num())
	{
		Out += FString::Printf(TEXT("\n  ... (%d more not shown)"), TotalDrift - Samples.Num());
	}
	return Out;
}

uint32 FTsRepUtils::GetUniqueID(UObject* InObj)
{
	return InObj ? InObj->GetUniqueID() : 0;
}

uint32 FTsRepUtils::GetUniqueID(const UObject* InObj)
{
	return GetUniqueID(const_cast<UObject*>(InObj));
}

namespace
{
const FBPRepPropertiesData* FindRegisteredProperty(UClass* Class, const FString& Key)
{
	for (; Class; Class = Class->GetSuperClass())
	{
		if (const auto* Entries = FTsRep::Cache().BPRepProperties.Find(Class))
		{
			if (const auto* Entry = Entries->FindByPredicate([&](const FBPRepPropertiesData& Item) { return Item.Key == Key; }))
			{
				return Entry;
			}
		}
	}
	return nullptr;
}

ETsNetSerializationParamType NativePropertyType(const FProperty* Property)
{
	if (!Property || Property->ArrayDim != 1) return NS_None;
	if (Property->IsA<FInt64Property>() || Property->IsA<FUInt64Property>()) return NS_BigInt;
	if (Property->IsA<FNumericProperty>() || Property->IsA<FEnumProperty>()) return NS_Number;
	if (Property->IsA<FBoolProperty>()) return NS_Bool;
	if (Property->IsA<FStrProperty>()) return NS_String;
	if (const FStructProperty* Struct = CastField<FStructProperty>(Property))
	{
		const auto* Ops = Struct->Struct->GetCppStructOps();
		if (Ops && Ops->HasNetSerializer())
		{
			return Struct->Struct == TBaseStructure<FRepMovement>::Get() ? NS_FRepMovement : NS_UStruct;
		}
	}
	return NS_None;
}
}

void FTsRepBpUtils::PropertyRegister(UObject* InObj)
{
	check(IsInGameThread());
	ITsRepExecObject* Target = Cast<ITsRepExecObject>(InObj);
	if (!Target || !Target->IsReplicated() || Target->IsPropertyFinishRegistered() || InObj->IsTemplate()) return;

	// Use reflection order on both ends, independent of the order in which instances were spawned.
	for (TFieldIterator<FProperty> It(InObj->GetClass()); It; ++It)
	{
		const FProperty* Field = *It;
		const FString Key = Field->GetName();
		const auto* Entry = FindRegisteredProperty(InObj->GetClass(), Key);
		if (!Entry) continue;
		const ETsNetSerializationParamType Type = NativePropertyType(Field);
		if (Type == NS_None)
		{
			UE_LOG(LogNet, Error, TEXT("Unsupported asynchronous property %s.%s (%s)"),
				*InObj->GetClass()->GetName(), *Key, *Field->GetCPPType());
			continue;
		}
		FTsRep::AddNetType(InObj, Key, Type, Reliable_None, false, Entry->Lifetime, Visible_All);
		// The server publishes one initial snapshot even for explicit-push fields.
		// The client tracks first delivery separately from subsequent retries.
		Target->GetBPReps().Emplace(Type, Field, Entry->Lifetime, Entry->bNeedCompare);
	}
	Target->SetPropertyFinishRegistered();
}

bool FTsRepBpUtils::ApplyProperty(UObject* Target, const FString& Key, const void* Value, ETsNetSerializationParamType Type)
{
	check(IsInGameThread());
	if (!IsValid(Target) || !Value || Type == NS_None) return false;
	ITsRepExecObject* Interface = Cast<ITsRepExecObject>(Target);
	if (!Interface) return false;
	const FName Name(Key);
	auto* Entry = Interface->GetBPReps().FindByPredicate([Name](const FBlueprintVariableRepData& Item)
	{
		return Item.Property->GetFName() == Name;
	});
	if (!Entry || Entry->Type != Type) return false;

	FProperty* Field = Entry->Property;
	const bool bFirst = !Entry->bPublished;
	void* Dest = Field->ContainerPtrToValuePtr<void>(Target);
	switch (Type)
	{
	case NS_Number:
	{
		const FEnumProperty* Enum = CastField<FEnumProperty>(Field);
		const FNumericProperty* Number = Enum ? Enum->GetUnderlyingProperty() : CastFieldChecked<FNumericProperty>(Field);
		const double Input = *static_cast<const double*>(Value);
		if (!FMath::IsFinite(Input)) return false;
		if (Number->IsFloatingPoint())
		{
			const double Rounded = Field->IsA<FFloatProperty>() ? double(float(Input)) : Input;
			if (!bFirst && Number->GetFloatingPointPropertyValue(Dest) == Rounded) return true;
			Number->SetFloatingPointPropertyValue(Dest, Rounded);
		}
		else
		{
			if (Input < MIN_int32 || Input > MAX_uint32 || !Number->CanHoldValue(static_cast<int64>(Input))) return false;
			if (!bFirst && Number->GetSignedIntPropertyValue(Dest) == static_cast<int64>(Input)) return true;
			Number->SetIntPropertyValue(Dest, static_cast<int64>(Input));
		}
		break;
	}
	case NS_BigInt:
		// The wire carries the complete bit pattern for both signed and unsigned 64-bit fields.
		if (!bFirst && FMemory::Memcmp(Dest, Value, sizeof(uint64)) == 0) return true;
		FMemory::Memcpy(Dest, Value, sizeof(uint64));
		break;
	case NS_Bool:
		if (!bFirst && CastFieldChecked<FBoolProperty>(Field)->GetPropertyValue(Dest) == (*static_cast<const uint8*>(Value) != 0)) return true;
		CastFieldChecked<FBoolProperty>(Field)->SetPropertyValue(Dest, *static_cast<const uint8*>(Value) != 0);
		break;
	case NS_String:
		if (!bFirst && *static_cast<FString*>(Dest) == *static_cast<const FString*>(Value)) return true;
		CastFieldChecked<FStrProperty>(Field)->SetPropertyValue(Dest, *static_cast<const FString*>(Value));
		break;
	case NS_UStruct:
	case NS_FRepMovement:
	{
		const TArray<uint8>& Bytes = *static_cast<const TArray<uint8>*>(Value);
		if (Bytes.IsEmpty()) return false;
		UScriptStruct* Struct = CastFieldChecked<FStructProperty>(Field)->Struct;
		FStructOnScope Decoded(Struct);
		FBitReader Reader(const_cast<uint8*>(Bytes.GetData()), int64(Bytes.Num()) * 8);
		bool bSuccess = false;
		if (!Struct->GetCppStructOps()->NetSerialize(Reader, nullptr, bSuccess, Decoded.GetStructMemory()) ||
			Reader.IsError() || !bSuccess) return false;
		if (!bFirst && Field->Identical(Dest, Decoded.GetStructMemory())) return true;
		Struct->CopyScriptStruct(Dest, Decoded.GetStructMemory());
		break;
	}
	default:
		return false;
	}

	Entry->bPublished = true;
	if (GTsRepPropertiesSetDebugEnabled)
	{
		UE_LOG(LogNet, Log, TEXT("Applied async property %s.%s"), *Target->GetName(), *Key);
	}
	if (UFunction* Notify = Target->FindFunction(FName(TEXT("OnRep_") + Key)))
	{
		if (ensureMsgf(Notify->NumParms == 0 && !Notify->HasAnyFunctionFlags(FUNC_Net),
			TEXT("Async property callback %s must be a local parameterless function"), *Notify->GetName()))
		{
			Target->ProcessEvent(Notify, nullptr);
		}
	}
	return true;
}

void FTsRepBpUtils::DoTickCompare(UObject* InObj, TArray<FBlueprintVariableRepData>& BPReps)
{
	if (IsRunningDedicatedServer()) {
		SCOPE_CYCLE_COUNTER(STAT_TsRepThread_TickCompare)
		AActor* InActor = Cast<AActor>(InObj);
		if (!InActor) InActor = InObj->GetTypedOuter<AActor>();
		if ((InActor && InActor->bAlwaysRelevant) || FTsRepUtils::HasNetConnection(InObj) || FTsRepUtils::HasNeighbour(FTsRepUtils::GetActorLocation(InObj)))
		{
			for (auto& Item : BPReps) {
				if (!Item.bPublished ||
					(Item.bNeedCompare && !Item.IsIdentical(InObj))) {
					Item.Push(InObj);
				}
			}
		}
	}
}

void FTsRepBpUtils::DoPush(UObject* InObj, const FString& InKey)
{
	if (ITsRepExecObject* InTsRepObj = Cast<ITsRepExecObject>(InObj))
	{
		TArray<FBlueprintVariableRepData>& BPReps = InTsRepObj->GetBPReps();
		for (auto& RepProperty : BPReps)
		{
			if (InKey == RepProperty.GetKey())
			{
				RepProperty.Push(InObj);
				break;
			}
		}
	}
}

void FTsRepBpUtils::DoNoComparePush(UObject* InObj, const FString& InKey)
{
	if (IsRunningDedicatedServer() && FTsRep::IsValid()) DoPush(InObj, InKey);
}

void FTsRepBpUtils::DoHandlePlayerLogin(UObject* InObj, APlayerController* NewPlayerController)
{
	if (const uint64 PlayerUniqueId = FTsRepUtils::GetUniqueNumberFromNetConnection(NewPlayerController->NetConnection); PlayerUniqueId > 0)
	{
		// Handle Relevancy for AlwaysRelevant Actor.
		const AActor* InActor = Cast<AActor>(InObj);
		bool bHasRelevancy = FTsRepUtils::GetUniqueNumberFromObj(Cast<UObject>(InObj)) == PlayerUniqueId;
		// Check Actor's Relevancy.
		if (!InActor)
		{
			InActor = Cast<AActor>(Cast<UObject>(InObj)->GetOuter());
		}
		if (InActor &&
			InActor->GetInstigatorController() == NewPlayerController)
		{
			bHasRelevancy = true;
		}
		else if (NewPlayerController->GetPawn() &&
			InActor &&
			InActor->IsNetRelevantFor(NewPlayerController->GetPawn(), NewPlayerController, NewPlayerController->GetPawn()->GetActorLocation()))
		{
			bHasRelevancy = true;
		}
		if (bHasRelevancy)
		{
			// const auto PlayerLocation = NewPlayerController->GetViewTarget() ? NewPlayerController->GetViewTarget()->GetActorLocation() : FVector::Zero();
			// FTsRep::Cache().PlayerLocationList.FindOrAdd(PlayerUniqueId) = PlayerLocation;
			if (InObj == NewPlayerController)
			{
				// It's PlayerControll itself.
				for (const auto NetType : FTsRep::Thread().GetActiveObjPlayerThreadTypes())
				{
					FTsRep::Thread()[NetType]->MarkAllObjsAcked(PlayerUniqueId, false);
				}
				// Seamless-travel guard: this fires on (re)login of the player's own controller. On a
				// seamless travel the persistent connection survives, so obj-specific packets queued /
				// cached for the PREVIOUS world keep draining and being resent to a client that has
				// already torn down that world (they target old-world NetGUIDs that never resolve there).
				// Reset the player's obj-data reliable stream now so those stale packets are purged.
				// On a first login this is a harmless no-op (caches are empty).
				FTsRepRunnable::RequestResetClientObjDataStreamOnTravel(PlayerUniqueId);
			}
			FTsRep::Thread()[ERepFun_Variables]->ServerSavePlayerObjRelevancy(PlayerUniqueId, FTsRepUtils::GetUniqueID(Cast<UObject>(InObj)), true);
		}
	}
}

PLAYER_UNIQUE_TYPE FTsRepUtils::GetUniqueNumberFromClient()
{
	check(!IsRunningDedicatedServer())
	FTsRepRunnable* MainRunnable = FTsRep::Thread()[ERepFun_Main];
	return MainRunnable ? MainRunnable->ClientPlayerId.Load() : 0;
}

void FTsRepUtils::ClearPlayerUniqueIdCaches(const PLAYER_UNIQUE_TYPE InPlayerUnqieuId)
{
	if (!GIsUniqueNumberCacheEnabled)
	{
		return;
	}

	// Clear the cache for the specified player unique ID
	for (auto It = GUniqueNumberCache.CreateIterator(); It; ++It)
	{
		if (It.Value() == InPlayerUnqieuId)
		{
			It.RemoveCurrent();
		}
	}

	// Clear the cache for all players if needed
	if (GUniqueNumberCache.Num() >= MaxCacheSize)
	{
		GUniqueNumberCache.Reset();
	}
}

void FTsRepUtils::ClearCachesByObjUniqueId(const uint32 InObjUniqueId)
{
	if (!GIsUniqueNumberCacheEnabled)
	{
		return;
	}

	GUniqueNumberCache.Remove(InObjUniqueId);
}

PLAYER_UNIQUE_TYPE FTsRepUtils::GetPlayerUniqueId(UObject* InObj)
{
	return GetUniqueNumberFromObj(InObj);
}

float FTsRepPlatformUtils::GetCurrentProcessCPUUsage()
{
#if PLATFORM_WINDOWS
	static ULARGE_INTEGER LastCPU, LastSysCPU, LastUserCPU;
	static int NumProcessors = 0;
	static HANDLE Self = GetCurrentProcess();
	static bool bFirstCall = true;
	static float CachedCPUUsage = 0.0f;
	static bool bHasCachedValue = false;
	static uint64 LastSampleAttemptTickMs = 0;
	static constexpr uint64 CacheIntervalMs = 250; // Re-sample at most 4 times per second

	const uint64 NowTickMs = GetTickCount64();
	if (!bFirstCall && bHasCachedValue)
	{
		const uint64 ElapsedMs = NowTickMs - LastSampleAttemptTickMs;
		if (ElapsedMs < CacheIntervalMs)
		{
			return CachedCPUUsage;
		}
	}

	if (bFirstCall)
	{
		SYSTEM_INFO SysInfo;
		FILETIME FTSys, FTCreation, FTExit, FTKernel, FTUser;

		GetSystemInfo(&SysInfo);
		NumProcessors = SysInfo.dwNumberOfProcessors;

		// Ensure we have at least 1 processor to avoid division by zero
		if (NumProcessors <= 0)
		{
			NumProcessors = 1;
		}

		GetSystemTimeAsFileTime(&FTSys);
		memcpy(&LastCPU, &FTSys, sizeof(FILETIME));

		GetProcessTimes(Self, &FTCreation, &FTExit, &FTKernel, &FTUser);
		memcpy(&LastSysCPU, &FTKernel, sizeof(FILETIME));
		memcpy(&LastUserCPU, &FTUser, sizeof(FILETIME));

		CachedCPUUsage = 0.0f;
		bHasCachedValue = true;
		LastSampleAttemptTickMs = NowTickMs;
		bFirstCall = false;
		return CachedCPUUsage; // First call returns baseline cache value
	}

	LastSampleAttemptTickMs = NowTickMs;

	FILETIME FTSys, FTCreation, FTExit, FTKernel, FTUser;
	ULARGE_INTEGER Now, Sys, User;

	GetSystemTimeAsFileTime(&FTSys);
	memcpy(&Now, &FTSys, sizeof(FILETIME));

	GetProcessTimes(Self, &FTCreation, &FTExit, &FTKernel, &FTUser);
	memcpy(&Sys, &FTKernel, sizeof(FILETIME));
	memcpy(&User, &FTUser, sizeof(FILETIME));

	// Check for valid time differences to avoid division by zero or negative values
	const uint64 TimeDiff = Now.QuadPart - LastCPU.QuadPart;
	const uint64 SysDiff = Sys.QuadPart - LastSysCPU.QuadPart;
	const uint64 UserDiff = User.QuadPart - LastUserCPU.QuadPart;

	// Update static variables for next call (sampling baseline)
	LastCPU = Now;
	LastUserCPU = User;
	LastSysCPU = Sys;

	if (TimeDiff == 0)
	{
		// Invalid sample, keep using last valid cached value
		return CachedCPUUsage;
	}

	const uint64 CPUTimeDiff = SysDiff + UserDiff;

	// Calculate percentage with safety checks
	double Percent = static_cast<double>(CPUTimeDiff) / static_cast<double>(TimeDiff);
	Percent /= static_cast<double>(NumProcessors);
	Percent *= 100.0;

	// If sample invalid, keep using cached value
	if (!FMath::IsFinite(Percent) || Percent < 0.0)
	{
		return CachedCPUUsage;
	}

	// Clamp to reasonable bounds (multi-core normalized to 0-100%)
	if (Percent > 100.0)
	{
		Percent = 100.0;
	}

	CachedCPUUsage = static_cast<float>(Percent);
	bHasCachedValue = true;
	return CachedCPUUsage;
#else
	// Non-Windows platforms - return 0 or implement platform-specific code
	return 0.0f;
#endif
}

float FTsRepPlatformUtils::GetCurrentProcessMemoryUsageMB()
{
#if PLATFORM_WINDOWS
	PROCESS_MEMORY_COUNTERS_EX PMC;
	if (GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&PMC, sizeof(PMC)))
	{
		// Return working set size (physical memory currently used by the process) in MB
		return static_cast<float>(PMC.WorkingSetSize) / (1024.0f * 1024.0f);
	}
	return 0.0f;
#else
	// Non-Windows platforms - return 0 or implement platform-specific code
	return 0.0f;
#endif
}

float FTsRepPlatformUtils::GetCurrentProcessMemoryUsageGB()
{
	return GetCurrentProcessMemoryUsageMB() / 1024.0f;
}

float FTsRepPlatformUtils::GetCurrentProcessPeakMemoryUsageMB()
{
#if PLATFORM_WINDOWS
	PROCESS_MEMORY_COUNTERS_EX PMC;
	if (GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&PMC, sizeof(PMC)))
	{
		// Return peak working set size (maximum physical memory used by the process) in MB
		return static_cast<float>(PMC.PeakWorkingSetSize) / (1024.0f * 1024.0f);
	}
	return 0.0f;
#else
	// Non-Windows platforms - return 0 or implement platform-specific code
	return 0.0f;
#endif
}

void FTsRepStatUtils::UpdateReceivedRecordCount(const FString& MessageType)
{
	FTsRepRunnable* Main = FTsRep::Thread()[ERepFun_Main];
	if (!Main) return;
	FString& ReceivedRecord = Main->ClientProfileInfo.ReceivedRecord;
	if (!ReceivedRecord.Contains(MessageType))
	{
		ReceivedRecord += FString::Printf(TEXT("%s(1),"), *MessageType);
	}
	else
	{
		// Extract the current count from the string
		FRegexPattern CountPattern(FString::Printf(TEXT("%s\\((\\d+)\\)"), *MessageType));
		FRegexMatcher CountMatcher(CountPattern, ReceivedRecord);

		if (CountMatcher.FindNext())
		{
			// Get the current count value and increment it
			const FString CountStr = CountMatcher.GetCaptureGroup(1);
			const int32 CurrentCount = FCString::Atoi(*CountStr);
			const int32 NewCount = CurrentCount + 1;

			// Replace MessageType(n) with MessageType(n+1)
			const FString OldCountStr = FString::Printf(TEXT("%s(%s)"), *MessageType, *CountStr);
			const FString NewCountStr = FString::Printf(TEXT("%s(%d)"), *MessageType, NewCount);
			ReceivedRecord.ReplaceInline(*OldCountStr, *NewCountStr);
		}
	}
}
