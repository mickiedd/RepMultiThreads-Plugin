// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "TsRep.h"
#include "TsRepNetGUID.h"
#include "TsRepRouter.h"
#include "TsRepRouterQueuePolicy.h"
#include "TsRepThread.h"
#include "TsRepWireCompat.h"
#include <TsRepProtocal.h>

DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickUniversalObjects"), STAT_TsRepThread_ServerTickUniversalObjects, STATGROUP_TsRepThread);
DECLARE_CYCLE_STAT(TEXT("TsRepThread ServerTickSendingUniversalData"), STAT_TsRepThread_ServerTickSendingUniversalData, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Universal Router Handoff Messages"), STAT_TsRepThread_UniversalRouterHandoffMessages, STATGROUP_TsRepThread);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepThread Universal Router Handoff Batches"), STAT_TsRepThread_UniversalRouterHandoffBatches, STATGROUP_TsRepThread);

bool GIsObjectUniversalReplicationEnabled = false;
FAutoConsoleVariableRef CVarIsObjectUniversalReplicationEnabled(
	TEXT("tsrep.IsObjectUniversalReplicationEnabled"),
	GIsObjectUniversalReplicationEnabled,
	TEXT("If enabled, will replicate Object Data from one World to All others.")
	);

#define TO_ALL_DSPORTS 0

void FTsRepRunnable::ServerTickUniversalObjects()
{
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickUniversalObjects)
	if (!GIsObjectUniversalReplicationEnabled) return;
	if (IsTriggerEnabled(ERepFun_ObjPlayer_Tier1))
	{
		// Universal Data.
		for (const uint32 ObjUniqueId : FObjGUIDCacheData::Get().GetObjKeys())
		{
			if (!TsRepArchiveList_ObjSpecify.Contains(ObjUniqueId) || !FObjGUIDCacheData::Get().Contains(ObjUniqueId))
			{
				continue;
			}
			FTsRepArchive* TsRepArchive = TsRepArchiveList_ObjSpecify[ObjUniqueId].Get();
			if (!TsRepArchive || !TsRepArchive->IsValid())
			{
				continue;
			}
			if (const FNetworkGUID InObjGUID = FObjGUIDCacheData::Get()[ObjUniqueId].NetGUID;
				InObjGUID.IsValid())
			{
				if (TsRepArchive->IsUniversal())
				{
					auto InObjGUIDPairData = FObjGUIDCacheData::Get()[ObjUniqueId];
					if (!InObjGUIDPairData.HasConnection())
					{
						// Only Replicate Real Player.
						continue;
					}

					// Object NetGUID
					{
						auto OuterObjUniqueId = FObjGUIDCacheData::Get().Contains(InObjGUIDPairData.OuterNetGUID) ? FObjGUIDCacheData::Get()[InObjGUIDPairData.OuterNetGUID] : 0;
						const bool bHasOuterNetGUID = OuterObjUniqueId > 0 && FObjGUIDCacheData::Get().Contains(OuterObjUniqueId);
						auto InOuterObjGUIDPairData = bHasOuterNetGUID ? FObjGUIDCacheData::Get()[OuterObjUniqueId] : FTsRepNetGUIDPairData::Empty();
						//auto ObjTransform = FObjGUIDCacheData::Get().GetTransform(Itr.Key);
						// Zero-initialized: FVector_NetQuantize's default ctor leaves the components
						// UNINITIALIZED and TThreadSafeMapRW::Find only writes OutValue on a hit. This
						// location is SERIALIZED onto the universal (cross-DS) wire below, so for an object
						// with no cached location the old code transmitted whatever happened to be on the
						// stack. FTsRepWriter memcpy's the FVector at fixed size, so the packet stays
						// well-formed -- the damage is a garbage POSITION arriving on the peer DS (and
						// NaN/inf are representable, which poisons any distance math downstream).
						// Zero is the intended "location unknown" value.
						FVector_NetQuantize ObjLocation(FVector::ZeroVector);
						FTsRep::Cache().ObjLocationList.Find(ObjUniqueId, ObjLocation);
						auto ObjRotation = FRotator::ZeroRotator;//ObjTransform.GetRotation().Rotator();
						if (bHasOuterNetGUID)
						{
							//auto OuterObjTransform = FObjGUIDCacheData::Get().GetTransform(OuterObjUniqueId);
							//OuterObjTransform.GetLocation();
							//OuterObjTransform.GetRotation().Rotator();
						}
						FTsRepWriter_Universal_ObjNetGUID OutTsRepWriter(
							InObjGUIDPairData.ObjName,
							InObjGUIDPairData.OuterNetGUID,
							ObjLocation,
							InOuterObjGUIDPairData.ObjName,
							bHasOuterNetGUID,
							ObjRotation,
							InOuterObjGUIDPairData.OuterNetGUID);
						FTsRep::Thread()[ERepFun_Main]->PushUniversalData(RouterTransfer_ObjNetGUID,
							TO_ALL_DSPORTS,
							InObjGUIDPairData.NetGUID,
							OutTsRepWriter.GetData(),
							OutTsRepWriter.GetDataSize());
					}

					// Full Data.
					if (TsRepArchive->IsEverAcked())
					{
						// Will Check if we need to Send on the Slave.
						FBitWriter FullDataWriter(0, true);
						TSREP_DEBUG_STR_LOCAL(OutDebugStr);
						const bool bWroteFullData = TsRepArchive->WriteFullData(FullDataWriter, false TSREP_DEBUG_STR_TAIL(OutDebugStr));
						if (GIsTsRepThreadDebugEnabled)
						{
							UE_LOG(LogTsRepThread, Log, TEXT("[WriteFullData] %s."),
								TSREP_DEBUG_STR_ARG(OutDebugStr));
						}
						// Push to Router - but only when a property was actually written. Forwarding an
						// empty payload makes the receiving client decode it cleanly, apply nothing, and
						// report it as a corrupt packet.
						if (bWroteFullData)
						{
							FTsRepWriter FramedFullDataWriter;
							if (TsRepWireCompat::WriteSchemaEnvelope(
								*TsRepArchive,
								FullDataWriter.GetData(),
								FullDataWriter.GetNumBytes(),
								FramedFullDataWriter))
							{
								FTsRep::Thread()[ERepFun_Main]->PushUniversalData(RouterTransfer_FullObjData,
									TO_ALL_DSPORTS,
									InObjGUIDPairData.NetGUID,
									FramedFullDataWriter.GetData(),
									FramedFullDataWriter.GetDataSize());
							}
							else
							{
								UE_LOG(LogTsRepThread, Error,
									TEXT("Failed to frame universal full property payload for NetGUID[%llu]."),
									InObjGUIDPairData.NetGUID.ObjectId);
							}
						}
					}
					// Normal Data.
					if (TBitArray<> BitListPartial;
						TsRepArchive->HasAnyChanged(BitListPartial))
					{
						// Now Partial Changed Data.
						FBitWriter PartialWriter(0, true);
						TSREP_DEBUG_STR_LOCAL(DebugStr);
						// UniversalWrite returns false when every property was filtered out for the
						// universal recipients (e.g. only COND_AutonomousOnly properties changed, which
						// UniversalWrite clears). InnerWrite still emits the change mask before it knows
						// no value follows, so the writer holds a bare mask - pushing that is exactly the
						// empty delta the WriteFullData guard above exists to avoid. Skip the push; the
						// local writer is discarded.
						if (TsRepArchive->UniversalWrite(BitListPartial, PartialWriter TSREP_DEBUG_STR_TAIL(DebugStr)))
						{
							FTsRepWriter FramedPartialWriter;
							if (TsRepWireCompat::WriteSchemaEnvelope(
								*TsRepArchive,
								PartialWriter.GetData(),
								PartialWriter.GetNumBytes(),
								FramedPartialWriter))
							{
								FTsRep::Thread()[ERepFun_Main]->PushUniversalData(RouterTransfer_ObjData,
									TO_ALL_DSPORTS,
									InObjGUIDPairData.NetGUID,
									FramedPartialWriter.GetData(),
									FramedPartialWriter.GetDataSize());
							}
							else
							{
								UE_LOG(LogTsRepThread, Error,
									TEXT("Failed to frame universal delta property payload for NetGUID[%llu]."),
									InObjGUIDPairData.NetGUID.ObjectId);
							}
						}
					}
				}
			}
		}
	}
	if (IsTriggerEnabled(ERepFun_Variables))
	{
		// DeNetGUID.
		// Transfer to Other Server.
		for (auto& DeNetGUID : ObjsPendingToDestroyUniversally)
		{
			FTsRepWriter TsRepWriterDeNetGUID;
			TsRepWriterDeNetGUID << FTsRepRouter::GetTsRouterThread()->GetSlaveDSPort();
			TsRepWriterDeNetGUID << DeNetGUID;
			// Push to Router.
			FTsRep::Thread()[ERepFun_Main]->PushUniversalData(
				RouterTransfer_DeNetGUID,
				TO_ALL_DSPORTS,
				DeNetGUID,
				TsRepWriterDeNetGUID.GetData(),
				TsRepWriterDeNetGUID.GetDataSize());
		}
	}
}

void FTsRepRunnable::ServerTickSendingUniversalData()
{
	SCOPE_CYCLE_COUNTER(STAT_TsRepThread_ServerTickSendingUniversalData)

	if (!IsTriggerEnabled(ERepFun_UniversalTravel)) return;

	int32 HandoffMessages = 0;
	int32 HandoffBatches = 0;
	FTsRepRouterRunnable* Router = nullptr;
	TArray<
		TUniquePtr<FServerSideUniversalData>,
		TInlineAllocator<TsRepRouterQueuePolicy::UniversalHandoffBatchMaxMessages>> HandoffBatch;
	auto FlushHandoffBatch = [&]()
	{
		if (HandoffBatch.IsEmpty())
		{
			return;
		}
		if (!Router)
		{
			// The published runnable is retained as a closed sink until replication producers join,
			// so caching it for this bounded drain cannot race normal shutdown finalization.
			Router = FTsRepRouter::GetTsRouterThread();
		}
		if (Router)
		{
			Router->PushUniversalDataBatchToLord(HandoffBatch.GetData(), HandoffBatch.Num());
			++HandoffBatches;
		}
		// PushUniversalDataBatchToLord consumes every entry. If lifecycle was already finalized in
		// violation of the producer-join contract, Reset still destroys the payloads safely.
		HandoffBatch.Reset();
	};
	while (auto* PendingData = PendingToSentUniversalDataList.Pop())
	{
		// The router consumes the existing payload on both success and rejection. This avoids
		// allocating and copying a second universal-data node solely to cross the queue boundary.
		++HandoffMessages;
		HandoffBatch.Emplace(PendingData);
		if (HandoffBatch.Num() == TsRepRouterQueuePolicy::UniversalHandoffBatchMaxMessages)
		{
			FlushHandoffBatch();
		}
	}
	FlushHandoffBatch();
	INC_DWORD_STAT_BY(STAT_TsRepThread_UniversalRouterHandoffMessages, HandoffMessages);
	INC_DWORD_STAT_BY(STAT_TsRepThread_UniversalRouterHandoffBatches, HandoffBatches);
}

void FTsRepRunnable::ReadUniversalMessageFromLord(FTsRepReader& TsRepReader)
{
	check(!IsInGameThread())
	uint16 FromDSPort;
	TsRepReader << FromDSPort;
	check(FromDSPort != FTsRep::Cache().ServerDSPort)
	ERouterTransferDataType TransferType;
	TsRepReader << TransferType;
	uint16 ToDSPort;
	TsRepReader << ToDSPort;
	check(ToDSPort == 0 || ToDSPort == FTsRep::Cache().ServerDSPort)
	FNetworkGUID OutNetGUID;
	TsRepReader << OutNetGUID;
	const SIZE_T DataSize = TsRepReader.GetSizeLeft();

	// Exclude data from Self.
	if (FromDSPort == FTsRepRouter::GetTsRouterThread()->GetSlaveDSPort())
	{
		return;
	}

	void* Data = TsRepReader.FetchData();
	if (GIsTsRepThreadDebugEnabled)
	{
		UE_LOG(LogTsRepThread, Log, TEXT("[Universal Data] Got [%llu] Bytes Universal Object(%d, %llu) Data From Lord."),
		       DataSize,
		       FromDSPort,
		       OutNetGUID.ObjectId);
	}
	// Lambda Function to Check Object to Player is Relevancy or not.
	auto LambdaIsRelevancyCheck = [&](const FVector& InObjLocation, const FVector& InPlayerLocation, const PLAYER_UNIQUE_TYPE InPlayerUniqueId)
	{
		EnsureMsgf(InObjLocation != FVector::Zero() && InPlayerLocation != FVector::Zero(), TEXT("%d,%llu"), FromDSPort, OutNetGUID.ObjectId);
		if (InObjLocation != FVector::Zero() &&
			!FTsRepUtils::IsUniversalRelevancy(InObjLocation, InPlayerLocation)) // Check relevancy.
		{
			// Not relevancy,
			// Do not need to replicate it to the Client.
			if (FTsRep::Instance().ClientTsRepNetGUID()->IsAcked(FromDSPort, OutNetGUID, InPlayerUniqueId))
			{
				TSet<FNetworkGUID> NetGUIDSet;
				NetGUIDSet.Add(OutNetGUID);
				for (auto& Item : FObjGUIDCacheData::Get().ObjectGUIDLookupMap)
				{
					// Find sub-objects.
					if (Item.Value.OuterNetGUID == OutNetGUID)
					{
						NetGUIDSet.Add(Item.Value.NetGUID);
					}
				}
				for (auto& PendingNetGUID : NetGUIDSet)
				{
					// Mark not acked,
					// So it can be replicated later.
					FTsRep::Instance().ClientTsRepNetGUID()->ServerNotAcked(FromDSPort, PendingNetGUID, InPlayerUniqueId);
					// Also tell the Client to Destroy this Object.
					if (PendingNetGUID.IsValid())
					{
						PushDeNetGUIDData(FromDSPort, PendingNetGUID, InPlayerUniqueId);
					}
				}
			}
			return false;
		}
		return true;
	};
	int32 BytesSent = 0;
	// Message that don't rely on Player Clients
	if (TransferType == RouterTransfer_PlayerTravel)
	{
		FTsRepReader PlayerTravelTsRepReader(Data, DataSize);
		uint16 TravelToDSPort;
		PlayerTravelTsRepReader << TravelToDSPort;
		if (FTsRep::Cache().DSPort == TravelToDSPort)
		{
			uint16 MsgId;
			PlayerTravelTsRepReader << MsgId;
			const uint16 LeftDataSize = PlayerTravelTsRepReader.GetSizeLeft();
			void* NewBlock = PlayerTravelTsRepReader.FetchData();
			PushPlayerTravelData(FromDSPort, MsgId, NewBlock, LeftDataSize);
			FMemory::Free(NewBlock);
		}
	}
	else
	{
		// Message that will Send to Specific player client.
		for (const auto PlayerUniqueId : FServerBroadcastClientsData::Get().GetValidKeys())
		{
			switch (TransferType)
			{
			case RouterTransfer_ObjNetGUID:
				{
					// Fetch NetGUID info from this Data.
					FTsRepReader_Universal_ObjNetGUID ReaderWithinNetGUID(Data, DataSize);

					FString ObjName;
					FNetworkGUID OuterNetGUID;
					FVector ObjLocation;
					FString OuterObjName;
					FRotator ObjRotation;
					FNetworkGUID OuterOuterNetGUID;

					ReaderWithinNetGUID.ExtractHeader(ObjName, OuterNetGUID, ObjLocation, OuterObjName, ObjRotation, OuterOuterNetGUID);

					// Will use this Location in ObjData/FullObjData.
					FTsRep::Instance().ClientTsRepNetGUID()->SaveLocation(FromDSPort, OutNetGUID, ObjLocation);

					if (!FTsRep::Instance().ClientTsRepNetGUID()->IsAcked(FromDSPort, OutNetGUID, PlayerUniqueId) &&
						LambdaIsRelevancyCheck(FTsRep::Instance().ClientTsRepNetGUID()->GetLocation(FromDSPort, OutNetGUID), FServerBroadcastClientsData::Get().GetPlayerLocation(PlayerUniqueId), PlayerUniqueId))
					{
						// Push NetGUID to Player from other world.
						PushNetGUIDRawData(PlayerUniqueId, FromDSPort, OuterNetGUID, OutNetGUID, ObjName, ObjLocation, ObjRotation);
					}
					break;
				}
			case RouterTransfer_FullObjData:
				{
					// 1 Check if this player have NetGUID.
					if (!FTsRep::Instance().ClientTsRepNetGUID()->IsAcked(FromDSPort, OutNetGUID, PlayerUniqueId) &&
						LambdaIsRelevancyCheck(FTsRep::Instance().ClientTsRepNetGUID()->GetLocation(FromDSPort, OutNetGUID), FServerBroadcastClientsData::Get().GetPlayerLocation(PlayerUniqueId), PlayerUniqueId))
					{
						// 2. Transfer The actual Buffer to this Player.
						// Cross-DS forward: OutNetGUID belongs to a remote DS, so it is intentionally
						// NOT in the local FObjGUIDCacheData (it lives in ClientTsRepNetGUID). Pass
						// bEnforceLocalTracking=false so PushObjData doesn't skip it.
						BytesSent += PushObjData(Data, DataSize, PlayerUniqueId, FromDSPort, OutNetGUID, TSREP_DEBUG_STR(FString()) LOW_PRIORITY, false, false);
					}
					break;
				}
			case RouterTransfer_ObjData:
				{
					if (LambdaIsRelevancyCheck(FTsRep::Instance().ClientTsRepNetGUID()->GetLocation(FromDSPort, OutNetGUID), FServerBroadcastClientsData::Get().GetPlayerLocation(PlayerUniqueId), PlayerUniqueId))
					{
						// Cross-DS forward: see RouterTransfer_FullObjData above.
						BytesSent += PushObjData(Data, DataSize, PlayerUniqueId, FromDSPort, OutNetGUID, TSREP_DEBUG_STR(FString()) LOW_PRIORITY, false, false);
					}
					break;
				}
			case RouterTransfer_DeNetGUID:
				{
					if (OutNetGUID.IsValid())
					{
						PushDeNetGUIDData(FromDSPort, OutNetGUID, PlayerUniqueId);
					}
					break;
				}
			default: ;
			}
		}
	}
	FMemory::Free(Data);
}
