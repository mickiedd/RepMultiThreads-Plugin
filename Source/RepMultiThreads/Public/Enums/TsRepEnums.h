// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once
#include "CoreMinimal.h"
#include "TsRepEnums.generated.h"

// Controls how an RPC is delivered.
// Unreliable      — fire-and-forget, no delivery guarantee.
// ReliableToAll   — guaranteed delivery to every recipient (owner and non-owners).
// ReliableToOwner — guaranteed delivery only for the owning player; non-owners receive it unreliably.
UENUM()
enum class ETsRPCReliability : uint8
{
	Unreliable      = 0,
	ReliableToAll   = 1,
	ReliableToOwner = 2,
};

enum REPMULTITHREADS_API EStatOp : uint8
{
	StatOp_None = 0,
	StatOp_Addition = 1,
	StatOp_Set = 2,
};

enum REPMULTITHREADS_API ETsRepType : uint8
{
	ERep_None = 0,
	ERep_RPC = 1,
};

UENUM(BlueprintType)
enum ETsRepFunType : uint8
{
	ERepFun_GM = 0						UMETA(DisplayName = "Display ALL"),
	ERepFun_Connections = 1,
	ERepFun_UniversalTravel = 2,
	ERepFun_ReceiveMessage = 3,
	ERepFun_ObjRelevancy = 5,
	ERepFun_Profile = 6,
	ERepFun_SocketSending = 7,
	ERepFun_Replay = 8,
	//ERepFun_Client = 10,
	ERepFun_Variables = 9,
	ERepFun_RPCs = 10,
	ERepFun_ObjPlayer_Tier1 = 11,
	ERepFun_ObjPlayer_Tier2 = 12,
	ERepFun_ObjPlayer_Tier3 = 13,
	ERepFun_ObjPlayer_TierMax = 14,
	ERepFun_Main = 15,
};

enum ELordStatus
{
	Ls_Unknown = 0,
	Ls_Alive = 1,
	Ls_Dead = 2,
};

enum ERouterMsgType : uint8
{
	RouterMsg_SlaveHeartbeat = 0,
	RouterMsg_ClientHeartbeat = 1,
	RouterMsg_ClientMessage = 2,
	RouterMsg_SlaveUniversalData = 3,
	RouterMsg_SlaveDeadAlert = 4,
	RouterMsg_UniversalTravelFailedAlert = 5,
	// Slave -> Lord only. Contains length-delimited universal-data records.
	RouterMsg_SlaveUniversalDataBatch = 6,
};

enum ERouterTransferDataType : uint8
{
	RouterTransfer_ObjData = 0,
	RouterTransfer_FullObjData = 1,
	RouterTransfer_ObjNetGUID = 2,
	RouterTransfer_DeNetGUID = 3,
	RouterTransfer_PlayerTravel = 4,
	RouterTransfer_ClientMessage = 5,
};

UENUM()
enum EUniversalTravelStatus : uint8
{
	UniversalTravel_None = 0,
	UniversalTravel_Pending = 1,
	UniversalTravel_Permitted = 2,
	UniversalTravel_Failed = 3,
};

enum REPMULTITHREADS_API EClientSendMessageType : uint8
{
	Msg_None = 0,
	Msg_Heartbeat = 1, // Consider Send 1 bit Only.
	Msg_Port = 2, // C/S Handshake Begin, Request Hello from the Server.
	Msg_HandShake = 3, // C/S Confirm Hello from the Server, Handshake Finish.
	// Property Replication.
	Msg_ObjSpecifyAck = 4,
	Msg_PlayerSpecifyAck = 5,
	Msg_GlobalAck = 6,
	// RPC.
	// !!! This Ack message should be continued.
	// Do not add other type of Msg inside them.
	// Ack Msg Start:
	Msg_ClientRPCAck = 20,
	//Msg_NetMulticastRPCAck = 21,
	Msg_ObjClientRPCAck = 22,
	Msg_ObjNetMulticastRPCAck = 23,
	Msg_ObjServerRPCAck = 24,
	//Msg_SimulatedMulticastRPCAck = 31,
	Msg_ObjSimulatedMulticastRPCAck = 32,
	Msg_NetGUIDAck = 25,
	Msg_NetGUIDNotAck = 26,
	// Ack Msg End.
	Msg_RawDataPacketIDMissingCheck = 27,
	Msg_DividedPacketIDMissing = 30,
	Msg_DividedPacketIDAcked = 31,
	// RPC Big Data
	Msg_ServerRPC = 28,
	Msg_ObjServerRPC = 29,
// Client periodically reports local reliability counters (four uint64 deltas:
// Gap / LargeGap / OutOfOrder / Deadlock).
	Msg_ClientReliabilityReport = 33,
	Msg_Max = 34, // Legacy internal-command anchor; keep its value.
	Msg_ObjResyncRequest = 35, // Appended extension, dispatched explicitly (not a common command).
};

// Server -> Client control markers sent on the secondary UDP channel. Protocol v2
// frames them as [marker:uint8][wire-session:uint64]; legacy bare one-byte controls
// are ignored. These markers do not appear as fields inside gameplay bunches, so
// they do not collide with EClientSendMessageType values.
//
// Watermark mismatch: the server rejected a client->server message because its
// watermark byte did not match this DS instance's ServerWatermark. On receipt, the
// client clears its cached watermark and re-requests a Hello so the server
// re-delivers the correct one (see SendWatermarkMismatchError). Chosen outside the
// EClientSendMessageType range so it cannot be confused with a Msg_Heartbeat (1).
constexpr uint8 ServerMarker_WatermarkMismatch = 200;
constexpr uint8 ServerMarker_ObjResyncAck = 201;

enum REPMULTITHREADS_API ECommonPendingDataType : uint8
{
	CMsg_HandShake = Msg_HandShake,
	CMsg_ObjSpecifyAck = Msg_ObjSpecifyAck,
	CMsg_GlobalAck = Msg_GlobalAck,
	CMsg_PlayerSpecifyAck = Msg_PlayerSpecifyAck,
	CMsg_ClientRPCAck = Msg_ClientRPCAck,
	//CMsg_NetMulticastRPCAck = Msg_NetMulticastRPCAck,
	CMsg_ObjClientRPCAck = Msg_ObjClientRPCAck,
	CMsg_ObjNetMulticastRPCAck = Msg_ObjNetMulticastRPCAck,
	CMsg_ObjServerRPCAck = Msg_ObjServerRPCAck,

	C_RemoveTsRepArchive = Msg_Max + 1,
	C_RemoveObjTsRepArchiveByOwner,
	//C_AddObjGUIDPairData,  // Removed: was a Main-thread relay hop that re-emitted the pair as
	                          // C_AddTsRepNetGUIDPairData. AddObjGUIDPairData now fans directly via
	                          // AddTsRepNetGUIDPairData (PUSH_2_PARAMS_ALL_THREADS), halving Main's
	                          // per-connect queue load. Kept (commented) to preserve enum numbering.
	C_RemoveGridLocation,
	C_SavePlayerGridLocation,
	C_SaveObjGridLocation,
	C_MarkObjBegunPlay,
	C_AddTsRepNetGUIDPairData,
	C_RemoveTsRepNetGUIDPairData,
	C_RemoveNetGUIDObjUniqueIdPairData,
	// Clear a disconnected player from the per-thread (thread_local) ClientTsRepNetGUID map on EVERY
	// rep thread. RemoveClientConnection runs on one thread, so a direct Clear() there only wipes that
	// thread's copy; other threads that ever sent/acked NetGUIDs for the player keep the entry forever
	// (surfaced as the D_RemoveClientConnectionDebugCheck "not removed" error on those threads).
	C_ClearClientNetGUIDForPlayer,
	C_ServerCreateClientSocket,
	C_ServerBroadcastClientsAdd,
	C_ServerBroadcastClientsRemove,
	C_ServerBroadcastClientsClearObj,
	//C_ServerBroadcastObjSaveLocation,
	C_ServerBroadcastClientsUpdateLastActiveTimeSeconds,
	//C_ServerBroadcastClientsUpdatePlayerLocation,
	//C_ServerBroadcastClientsClearObjRelevancy,
	//C_ServerBroadcastClientsAddRelevancyObj,
	//C_ServerBroadcastClientsAddRelevancyObjWithLocation,
	C_ServerBroadcastClientsAcceptConnection,
	C_ServerBroadcastClientsUndoHandshake,
	C_SaveConnectionToObjUniqueId,
	C_PrintObjTsRepArchives,
	C_PrintObjTsRepArchivesHasNeighboring,
	C_PrintRepNetGUIDPairData,
	C_PrintServerBroadcastClients,
	C_PrintPropertyByName,
	C_DumpUniversalGridSystem,
	C_NetTypeCachedDataWriterWrite,
	C_ServerBroadcastClientsDisconnectNow,
	C_RemoveByPlayerUniqueIdToALL,
	C_SavePlayerObjRelevancy,
	C_RemovePlayerSpecificObjRelevancy,
	C_RemovePlayerAllObjsRelevancy,
	C_ResendObjsToOwner,
	C_ClientPendingGlobalAddNetTypes,
	C_ClientPendingPrivateAddNetTypes,
	C_ClientClearPrivateArchiveCaches,
	C_ClientTryToRecoverGlobalArchiveCaches,

	// Resets a player's reliable obj-data stream after a seamless travel (same persistent
	// connection, new world). Purges cached/pending raw packets and resets the reliable PacketID so
	// pre-travel obj-specific packets can neither drain nor be resent to a client that has already
	// torn down the old world. See FTsRepRunnable::ResetClientObjDataStreamOnTravel.
	C_ResetClientObjDataStreamOnTravel,

	// Bridges a game-thread player disconnect into the rep-thread player registry. Pushed from
	// UGameNetConnection::CleanUp on a dedicated server (to ERepFun_Main only) when a player's
	// UNetConnection is torn down outside the rep-thread handshake-timeout path -- an unexpected
	// disconnect, a server kick, or a map travel of an already-handshook player. Without this the
	// per-thread FServerBroadcastClientsData singletons are never told: the handshake-timeout path
	// does not fire (handshake already finished) and the "Found no Client socket" self-heal only
	// fires when Main tries to send to the ghost, which never happens once the player's actors are
	// gone. The entry then lingers as a ghost in every per-thread singleton, keeping players=N and
	// the WS debugger stream alive for a client that is offline. The handler runs the full canonical
	// RemoveClientConnection cleanup on Main, which fans C_ServerBroadcastClientsRemove /
	// C_RemoveTsRepArchive / C_RemoveObjTsRepArchiveByOwner / C_RemovePlayerAllObjsRelevancy out to
	// all rep threads and clears Main-thread per-player state (NetGUID, PacketID, deferred maps).
	C_GameThreadDisconnectClient,

	// Debug Check / Test Case.
	D_RemoveClientConnectionDebugCheck,
	D_RemoveObjTsRepArchiveDebugCheck,
	D_ReplayReaderSaveToFile,
	D_BandwidthData,

	// Zombie-connection census. Fanned from Main to EVERY rep thread; each receiving thread walks
	// its OWN per-thread FServerBroadcastClientsData singleton (the only copy it may legally read)
	// and records which player keys it holds + their validity into the shared, lock-guarded census
	// ledger. Main later reconciles the gathered ledger against the authoritative live-connection
	// set (NetConnectionsLocalPlayerIds) to surface three zombie classes: divergent (present on some
	// threads but not others -> asymmetric Add/Remove fan-out), orphan (present on a rep thread but
	// no live NetConnection), and soft-dead (present but handshake undone). Detection only: this
	// never mutates ServerBroadcastClients, so it cannot mask the underlying leak. See
	// FServerBroadcastClientsCensus / ServerScanZombieConnections.
	D_ServerBroadcastClientsCensus,

	// Reconcile step of the zombie census, pushed to ERepFun_Main only after the scatter above has
	// had kDebugCheckDelayFrames to drain on every thread. Runs on Main so IS_TS_REP_THREAD() holds
	// and the STAT_SET_VALUE profile writes are on the owning thread. Param: uint8 bForceLog.
	D_ServerBroadcastClientsCensusReconcile,

	// Combines all five server diagnostics dumps (ObjTsRepArchives full + neighboring,
	// ServerBroadcastClients, RepNetGUIDPairData, UniversalGridSystem) into ONE merged file.
	// Each rep worker builds its per-thread fragment and marshals it to the game thread, which
	// concatenates all fragments + the global name/location maps and writes a single file via
	// FAllRepDiagnosticsCollector. See Exec_PrintAllRepDiagnostics / TsRepThread_Server.cpp.
	C_PrintAllRepDiagnostics,
};

enum REPMULTITHREADS_API ETsRPCDataType : uint8
{
	// !!! Any Append should also modify Msg that is start from Msg_ClientRPCAck.
	TsRPC_Client = 0,
	//TsRPC_NetMulticast = 1,
	TsRPC_ObjClient = 2,
	TsRPC_ObjNetMulticast = 3,
	TsRPC_ObjServer = 4,
	//TsRPC_SimulatedNetMulticast = 5,
	TsRPC_ObjSimulatedNetMulticast = 6,
	// 1-byte compact NetGUID variants (ObjectId < uint8::Max - 1).
	TsRPC_ObjClient1B = 7,
	TsRPC_ObjNetMulticast1B = 8,
	TsRPC_ObjServer1B = 9,
	TsRPC_ObjSimulatedNetMulticast1B = 10,
	// 2-byte compact NetGUID variants (ObjectId < uint16::Max - 1).
	TsRPC_ObjClient2B = 11,
	TsRPC_ObjNetMulticast2B = 12,
	TsRPC_ObjServer2B = 13,
	TsRPC_ObjSimulatedNetMulticast2B = 14,
};

// Helper functions for RPC type categorization and manipulation
FORCEINLINE bool FTsRPCTypeHelper_IsObjBoundRPC(ETsRPCDataType InType)
{
	return InType == TsRPC_ObjClient || InType == TsRPC_ObjNetMulticast || InType == TsRPC_ObjServer || InType == TsRPC_ObjSimulatedNetMulticast ||
		   InType == TsRPC_ObjClient1B || InType == TsRPC_ObjNetMulticast1B || InType == TsRPC_ObjServer1B || InType == TsRPC_ObjSimulatedNetMulticast1B ||
		   InType == TsRPC_ObjClient2B || InType == TsRPC_ObjNetMulticast2B || InType == TsRPC_ObjServer2B || InType == TsRPC_ObjSimulatedNetMulticast2B;
}

FORCEINLINE bool FTsRPCTypeHelper_Is1Byte(ETsRPCDataType InType)
{
	return InType == TsRPC_ObjClient1B || InType == TsRPC_ObjNetMulticast1B || InType == TsRPC_ObjServer1B || InType == TsRPC_ObjSimulatedNetMulticast1B;
}

FORCEINLINE bool FTsRPCTypeHelper_Is2Byte(ETsRPCDataType InType)
{
	return InType == TsRPC_ObjClient2B || InType == TsRPC_ObjNetMulticast2B || InType == TsRPC_ObjServer2B || InType == TsRPC_ObjSimulatedNetMulticast2B;
}

FORCEINLINE bool FTsRPCTypeHelper_IsCompact(ETsRPCDataType InType)
{
	return FTsRPCTypeHelper_Is1Byte(InType) || FTsRPCTypeHelper_Is2Byte(InType);
}

// Get 1B/2B variant from base type
FORCEINLINE ETsRPCDataType FTsRPCTypeHelper_Get1BVariant(ETsRPCDataType InBaseType)
{
	switch (InBaseType)
	{
		case TsRPC_ObjClient: return TsRPC_ObjClient1B;
		case TsRPC_ObjNetMulticast: return TsRPC_ObjNetMulticast1B;
		case TsRPC_ObjServer: return TsRPC_ObjServer1B;
		case TsRPC_ObjSimulatedNetMulticast: return TsRPC_ObjSimulatedNetMulticast1B;
		default: return InBaseType;
	}
}

FORCEINLINE ETsRPCDataType FTsRPCTypeHelper_Get2BVariant(ETsRPCDataType InBaseType)
{
	switch (InBaseType)
	{
		case TsRPC_ObjClient: return TsRPC_ObjClient2B;
		case TsRPC_ObjNetMulticast: return TsRPC_ObjNetMulticast2B;
		case TsRPC_ObjServer: return TsRPC_ObjServer2B;
		case TsRPC_ObjSimulatedNetMulticast: return TsRPC_ObjSimulatedNetMulticast2B;
		default: return InBaseType;
	}
}

// Tier selection: choose 1B/2B/full based on ObjectId size
FORCEINLINE ETsRPCDataType FTsRPCTypeHelper_SelectCompactTier(ETsRPCDataType InBaseType, uint32 InObjectId)
{
	if (InObjectId < static_cast<uint32>(TNumericLimits<uint8>::Max()) - 1u)
	{
		return FTsRPCTypeHelper_Get1BVariant(InBaseType);
	}
	else if (InObjectId < static_cast<uint32>(TNumericLimits<uint16>::Max()) - 1u)
	{
		return FTsRPCTypeHelper_Get2BVariant(InBaseType);
	}
	return InBaseType;
}

// Check if type is a client-bound or broadcast RPC (not server-bound)
FORCEINLINE bool FTsRPCTypeHelper_IsNonServerObjRPC(ETsRPCDataType InType)
{
	return InType == TsRPC_ObjClient || InType == TsRPC_ObjNetMulticast || InType == TsRPC_ObjSimulatedNetMulticast ||
		   InType == TsRPC_ObjClient1B || InType == TsRPC_ObjNetMulticast1B || InType == TsRPC_ObjSimulatedNetMulticast1B ||
		   InType == TsRPC_ObjClient2B || InType == TsRPC_ObjNetMulticast2B || InType == TsRPC_ObjSimulatedNetMulticast2B;
}

UENUM()
enum class EServerRawDataType : uint8
{
	DataType_None = 0,
	DataType_ObjSpecify, // 4B
	DataType_ObjSpecify_Reliable, // 4B
	DataType_ObjSpecify1B,
	DataType_ObjSpecify1B_Reliable,
	DataType_ObjSpecify2B,
	DataType_ObjSpecify2B_Reliable,
	DataType_Global,
	DataType_PlayerSpecify,
	DataType_PlayerSpecify_Reliable,
	// RPC types: direction + compact tier + reliability encoded in one byte.
	// Non-obj-bound client RPC.
	DataType_RPC_Client,
	DataType_RPC_Client_Reliable,
	// Obj-bound ObjClient (4B / 1B / 2B NetGUID).
	DataType_RPC_ObjClient,
	DataType_RPC_ObjClient_Reliable,
	DataType_RPC_ObjClient1B,
	DataType_RPC_ObjClient1B_Reliable,
	DataType_RPC_ObjClient2B,
	DataType_RPC_ObjClient2B_Reliable,
	// Obj-bound ObjNetMulticast (4B / 1B / 2B NetGUID).
	DataType_RPC_ObjNetMulticast,
	DataType_RPC_ObjNetMulticast_Reliable,
	DataType_RPC_ObjNetMulticast1B,
	DataType_RPC_ObjNetMulticast1B_Reliable,
	DataType_RPC_ObjNetMulticast2B,
	DataType_RPC_ObjNetMulticast2B_Reliable,
	// Obj-bound ObjSimulatedNetMulticast (4B / 1B / 2B NetGUID).
	DataType_RPC_ObjSimulatedNetMulticast,
	DataType_RPC_ObjSimulatedNetMulticast_Reliable,
	DataType_RPC_ObjSimulatedNetMulticast1B,
	DataType_RPC_ObjSimulatedNetMulticast1B_Reliable,
	DataType_RPC_ObjSimulatedNetMulticast2B,
	DataType_RPC_ObjSimulatedNetMulticast2B_Reliable,
	// Obj-bound ObjServer (client→server direction, 4B / 1B / 2B NetGUID).
	DataType_RPC_ObjServer,
	DataType_RPC_ObjServer1B,
	DataType_RPC_ObjServer2B,
	DataType_NetGUID,
	DataType_DeNetGUID,
	DataType_DebugMessageS2C,
	DataType_ServerRPCAcked,
	DataType_ObjServerRPCAcked,
	DataType_MissingPacketID, // Debug only.
	DataType_Max,
};

FORCEINLINE bool FServerRawDataTypeHelper_IsRPC(const EServerRawDataType InType)
{
	return InType >= EServerRawDataType::DataType_RPC_Client && InType <= EServerRawDataType::DataType_RPC_ObjServer2B;
}

FORCEINLINE bool FServerRawDataTypeHelper_IsRPC1B(const EServerRawDataType InType)
{
	return InType == EServerRawDataType::DataType_RPC_ObjClient1B ||
		   InType == EServerRawDataType::DataType_RPC_ObjClient1B_Reliable ||
		   InType == EServerRawDataType::DataType_RPC_ObjNetMulticast1B ||
		   InType == EServerRawDataType::DataType_RPC_ObjNetMulticast1B_Reliable ||
		   InType == EServerRawDataType::DataType_RPC_ObjSimulatedNetMulticast1B ||
		   InType == EServerRawDataType::DataType_RPC_ObjSimulatedNetMulticast1B_Reliable ||
		   InType == EServerRawDataType::DataType_RPC_ObjServer1B;
}

FORCEINLINE bool FServerRawDataTypeHelper_IsRPC2B(const EServerRawDataType InType)
{
	return InType == EServerRawDataType::DataType_RPC_ObjClient2B ||
		   InType == EServerRawDataType::DataType_RPC_ObjClient2B_Reliable ||
		   InType == EServerRawDataType::DataType_RPC_ObjNetMulticast2B ||
		   InType == EServerRawDataType::DataType_RPC_ObjNetMulticast2B_Reliable ||
		   InType == EServerRawDataType::DataType_RPC_ObjSimulatedNetMulticast2B ||
		   InType == EServerRawDataType::DataType_RPC_ObjSimulatedNetMulticast2B_Reliable ||
		   InType == EServerRawDataType::DataType_RPC_ObjServer2B;
}

FORCEINLINE bool FServerRawDataTypeHelper_IsObjBoundRPC(const EServerRawDataType InType)
{
	return (InType >= EServerRawDataType::DataType_RPC_ObjClient && InType <= EServerRawDataType::DataType_RPC_ObjSimulatedNetMulticast2B_Reliable) ||
		   InType == EServerRawDataType::DataType_RPC_ObjServer ||
		   InType == EServerRawDataType::DataType_RPC_ObjServer1B ||
		   InType == EServerRawDataType::DataType_RPC_ObjServer2B;
}

// Convert a client-bound ETsRPCDataType + reliability to the matching EServerRawDataType.
// Only valid for client-bound directions (Client, ObjClient, ObjNetMulticast, ObjSimulatedNetMulticast).
// Considers all params: InType (RPC type), Reliability (unreliable/reliableToAll/reliableToOwner),
// and bIsOwner (whether the target is the owner). For ReliableToOwner, only the owner gets reliable delivery.
FORCEINLINE EServerRawDataType FTsRPCTypeHelper_ToServerRawDataType(const ETsRPCDataType InType, const ETsRPCReliability Reliability, const bool bIsOwner = false)
{
	// Determine if we should use reliable variant:
	// - Unreliable: never reliable
	// - ReliableToAll: always reliable (all clients get reliable delivery)
	// - ReliableToOwner: reliable only for the owner, unreliable for others
	const bool bReliable = (Reliability == ETsRPCReliability::ReliableToAll) ||
	                       (Reliability == ETsRPCReliability::ReliableToOwner && bIsOwner);
	switch (InType)
	{
		case TsRPC_Client:                      return bReliable ? EServerRawDataType::DataType_RPC_Client_Reliable                      : EServerRawDataType::DataType_RPC_Client;
		case TsRPC_ObjClient:                   return bReliable ? EServerRawDataType::DataType_RPC_ObjClient_Reliable                   : EServerRawDataType::DataType_RPC_ObjClient;
		case TsRPC_ObjClient1B:                 return bReliable ? EServerRawDataType::DataType_RPC_ObjClient1B_Reliable                 : EServerRawDataType::DataType_RPC_ObjClient1B;
		case TsRPC_ObjClient2B:                 return bReliable ? EServerRawDataType::DataType_RPC_ObjClient2B_Reliable                 : EServerRawDataType::DataType_RPC_ObjClient2B;
		case TsRPC_ObjNetMulticast:             return bReliable ? EServerRawDataType::DataType_RPC_ObjNetMulticast_Reliable             : EServerRawDataType::DataType_RPC_ObjNetMulticast;
		case TsRPC_ObjNetMulticast1B:           return bReliable ? EServerRawDataType::DataType_RPC_ObjNetMulticast1B_Reliable           : EServerRawDataType::DataType_RPC_ObjNetMulticast1B;
		case TsRPC_ObjNetMulticast2B:           return bReliable ? EServerRawDataType::DataType_RPC_ObjNetMulticast2B_Reliable           : EServerRawDataType::DataType_RPC_ObjNetMulticast2B;
		case TsRPC_ObjSimulatedNetMulticast:    return bReliable ? EServerRawDataType::DataType_RPC_ObjSimulatedNetMulticast_Reliable    : EServerRawDataType::DataType_RPC_ObjSimulatedNetMulticast;
		case TsRPC_ObjSimulatedNetMulticast1B:  return bReliable ? EServerRawDataType::DataType_RPC_ObjSimulatedNetMulticast1B_Reliable  : EServerRawDataType::DataType_RPC_ObjSimulatedNetMulticast1B;
		case TsRPC_ObjSimulatedNetMulticast2B:  return bReliable ? EServerRawDataType::DataType_RPC_ObjSimulatedNetMulticast2B_Reliable  : EServerRawDataType::DataType_RPC_ObjSimulatedNetMulticast2B;
		// Client→server direction (no reliable variants in EServerRawDataType — reliability handled by the client send path).
		case TsRPC_ObjServer:   return EServerRawDataType::DataType_RPC_ObjServer;
		case TsRPC_ObjServer1B: return EServerRawDataType::DataType_RPC_ObjServer1B;
		case TsRPC_ObjServer2B: return EServerRawDataType::DataType_RPC_ObjServer2B;
		default: checkNoEntry(); return EServerRawDataType::DataType_None;
	}
}

// Get the reliable variant of an RPC EServerRawDataType (no-op if already reliable).
FORCEINLINE EServerRawDataType FServerRawDataTypeHelper_GetReliableRPCVariant(const EServerRawDataType InType)
{
	switch (InType)
	{
		case EServerRawDataType::DataType_RPC_Client:                     return EServerRawDataType::DataType_RPC_Client_Reliable;
		case EServerRawDataType::DataType_RPC_ObjClient:                  return EServerRawDataType::DataType_RPC_ObjClient_Reliable;
		case EServerRawDataType::DataType_RPC_ObjClient1B:                return EServerRawDataType::DataType_RPC_ObjClient1B_Reliable;
		case EServerRawDataType::DataType_RPC_ObjClient2B:                return EServerRawDataType::DataType_RPC_ObjClient2B_Reliable;
		case EServerRawDataType::DataType_RPC_ObjNetMulticast:            return EServerRawDataType::DataType_RPC_ObjNetMulticast_Reliable;
		case EServerRawDataType::DataType_RPC_ObjNetMulticast1B:          return EServerRawDataType::DataType_RPC_ObjNetMulticast1B_Reliable;
		case EServerRawDataType::DataType_RPC_ObjNetMulticast2B:          return EServerRawDataType::DataType_RPC_ObjNetMulticast2B_Reliable;
		case EServerRawDataType::DataType_RPC_ObjSimulatedNetMulticast:   return EServerRawDataType::DataType_RPC_ObjSimulatedNetMulticast_Reliable;
		case EServerRawDataType::DataType_RPC_ObjSimulatedNetMulticast1B: return EServerRawDataType::DataType_RPC_ObjSimulatedNetMulticast1B_Reliable;
		case EServerRawDataType::DataType_RPC_ObjSimulatedNetMulticast2B: return EServerRawDataType::DataType_RPC_ObjSimulatedNetMulticast2B_Reliable;
		default: return InType; // Already reliable or not an RPC type.
	}
}

UENUM()
enum class EServerExecCmdType : uint8
{
	Exec_KickAllClients = 0,
	Exec_GetValidClientPort = 1,
	Exec_CheckGUID = 2,
	Exec_ClearObjGUIDRecord = 5,
	Exec_DownloadLoss100 = 6,
	Exec_PrintNetGUIDCache = 8,
	Exec_NoRPCAck = 9,
	Exec_NetLoss = 10,
	Exec_NetLag = 11,
	Exec_SendMessage = 14,
	Exec_PrintProperty = 16,
	Exec_ReplayStartRecording = 17,
	Exec_ReplayStopRecording = 18,
	Exec_FlushNet = 19,
	// Value 21 was reserved for asynchronous socket initialization.
	Exec_DebugTsRepThread = 22,
	Exec_DoStop = 23,
	Exec_PrintObjTsRepArchives = 24,
	Exec_PrintRepNetGUIDPairData = 25,
	Exec_PrintServerBroadcastClients = 26,
	Exec_RequestResendObjsToOwner = 27,
	Exec_RequestUndoHandshake = 28,
	Exec_PrintObjTsRepArchivesHasNeighboring = 29,
	// TEST-ONLY: corrupt the next N received object-specific payloads on the client so that the
	// changed-property mask fails to decode (ETsRepApplyOutcome::DecodeFailed, the
	// SerializeReturnedFalse_NoPropertyApplied_ProtocolMismatchOrCorruptedPayload branch in
	// TsRep.cpp), exercising the client->server resend-request flow. Note that an empty-but-valid
	// delta is NOT a failure and will not exercise that path. CmdValue is the number of payloads to
	// corrupt (default 1).
	Exec_CorruptObjData = 30,
	// Diagnostics that must run ON A REP THREAD: FObjGUIDCacheData / FServerBroadcastClientsData are
	// TThreadSingletons (per-thread), populated only on rep threads. Reading them from the game
	// thread inspects an empty/foreign instance and reports false
	// "not tracked" results. These are dispatched via ExecCommand to a rep thread, which logs the
	// result. CmdValue carries the NetGUID (decimal) for Exec_DumpNetGUIDEntry.
	Exec_DumpNetGUIDEntry = 31,
	Exec_AuditNetGUIDMaps = 32,
	// Dump all five server diagnostics into one merged file (C_PrintAllRepDiagnostics).
	// CmdValue: optional "<ThreadTypeByte>,<DestinationFolder>" (defaults to all threads + Saved/Profiling/Rep).
	Exec_PrintAllRepDiagnostics = 33,
	Exec_Max = 34,
};

struct FServerExecCmdData
{
	FString StrValue;
	double NumberValue;
	bool BoolValue;
};

// Error codes for client-side deserialization in ClientExecReceivedData
// Keep numeric values for backward compatibility with logs/conditions.
enum class REPMULTITHREADS_API EClientExecReceivedError : uint8
{
	None = 0,
	NetDriverInvalid = 1,
	ObjNotReady = 2,
	NetGUIDNotCached = 3,
	ObjNotFound = 4,
	SerializationFailed = 5,
};

// Why FTsRepArchive::SerializeFromReader did or did not apply anything.
//
// "Applied nothing" is NOT the same as "the payload was bad", and conflating the two is what made a
// legitimately empty delta look like corruption: the client rejected it, asked the server to resend
// via Msg_NetGUIDNotAck, and the server regenerated the same empty packet - a closed loop that never
// converged. Callers must branch on the reason, not on a bare bool.
enum class REPMULTITHREADS_API ETsRepApplyOutcome : uint8
{
	// At least one property was applied to the target object.
	Applied = 0,
	// The changed-property mask decoded cleanly and selected zero properties. There was nothing to
	// apply. This is a successful no-op, not an error: retrying or requesting a resend cannot make
	// an empty delta carry data.
	NoChangedProperties = 1,
	// The mask selected one or more properties but none could be applied yet - e.g. an NS_Object
	// reference whose target NetGUID has not reached the client GuidCache. Retrying the same bytes
	// IS the recovery path here; see TsRep.ObjectReference.UnresolvedReliableReplay.
	NothingApplied = 2,
	// The mask or a size header could not be decoded against this archive's layout. The payload is
	// genuinely unusable - a protocol mismatch or damaged packet. Request a resend.
	DecodeFailed = 3,
	// Some properties applied, but at least one NS_Object reference was deferred because its target
	// NetGUID has not reached the client GuidCache. The payload itself was consumed correctly, so
	// this still counts as success for the caller's return value - the deferred property simply
	// never acked, and ProcessObjDataAcknowledgement picks that up via HasAllReliableSync and asks
	// the server to rebuild the object's reliable state. Distinguished from Applied so callers and
	// diagnostics are not told the object is fully in sync when it is not.
	AppliedWithDeferredReferences = 4,
};
