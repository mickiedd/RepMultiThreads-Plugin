// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "TsRep.h"
#include "TsRepThread.h"
#include "HAL/ThreadManager.h"

bool GIsTsRepReplayDebugEnabled = false;
FAutoConsoleVariableRef CVarIsTsRepReplayDebugEnabled(
	TEXT("tsrep.IsTsRepReplayDebugEnabled"),
	GIsTsRepReplayDebugEnabled,
	TEXT("If enabled, will log LogTsRepReplay.")
	);

void FTsRepRunnable::ClientTickReplay()
{
	auto InvalidateReplayEpoch = [this]()
	{
		{
			FScopeLock HandshakeLock(&ClientEndpointHandshakeMutex);
			ActiveWireSessionId.Store(0);
			PendingWireSessionActivationId = 0;
			PendingWireSessionActivationSocketGeneration = 0;
			PendingWireSessionActivationGeneration = 0;
			ClientSessionGeneration.IncrementExchange();
		}
		// ClientTickReplay runs on the rep worker, which owns these receive/reassembly buffers.
		ClientDestroyReceivedBuffer();
		FTsRep::Instance().TsRepDividedPacketManager.Clear();
		FTsRep::Cache().ReliableRPCs.Reset();
	};

	// Replay
	while (const auto* PendingData = PendingReplayRecordOpDataList.Pop())
	{
		if (!PendingData->DemoFileName.IsEmpty())
		{
			// Each playback is a distinct session-less epoch. This invalidates delayed work from a
			// previous live connection or replay before the new file can enqueue any packets.
			InvalidateReplayEpoch();
			// Play Demo Replay File.
			ClientReplayInfo.Init(PendingData->DemoFileName);
		}
		if (PendingData->bStop)
		{
			// Stop Playing Replay on the Client.
			TArray<FReplayRecordOpData*> ReplayPendingList;
			PendingReplayRecordOpDataList.PopAll(ReplayPendingList);
			for (FReplayRecordOpData* ReplayPendingData : ReplayPendingList)
			{
				delete ReplayPendingData;
			}
			InvalidateReplayEpoch();
			ClientReplayInfo.Clear();
			bPlayingReplay = false;
			delete PendingData;
			return;
		}
		if (PendingData->FrameTime > ClientReplayInfo.CurrentFrameTime)
		{
			ClientReplayInfo.CurrentFrameTime = PendingData->FrameTime;
		}
		delete PendingData;
	}
	if (ClientReplayInfo.IsValid())
	{
		for (auto ReadList = ClientReplayInfo.Read();
		     const auto& DataPair : ReadList)
		{
			void* PacketData = DataPair.Key;
			const SIZE_T PacketDataSize = DataPair.Value;
			ClientReceivePacketData(
				PacketDataSize,
				static_cast<uint8*>(PacketData),
				ReceivedObjDataList,
				ReceivedRawDataList,
				true);
			if (GIsTsRepReplayDebugEnabled)
			{
				UE_LOG(LogTsRepReplay, Log, TEXT("%s Received Replay Data [%llu] Bytes, CurrentFrame [%f], ReceivedObjDataList [%d], ReceivedRawDataList [%d]."),
					ANSI_TO_TCHAR(__FUNCTION__),
					PacketDataSize,
					ClientReplayInfo.CurrentFrameTime,
					ReceivedObjDataList.Num(),
					ReceivedRawDataList.Num());
			}
			FMemory::Free(PacketData);
		}
	}
	else if (ClientReplayInfo.IsReplayEnd())
	{
		InvalidateReplayEpoch();
		bPlayingReplay = false;
	}
}

void FTsRepRunnable::RequestPlayDemoRecord(const FString& DemoFileName)
{
	PendingReplayRecordOpDataList.Push(new FReplayRecordOpData { false, false, DemoFileName });
	bPlayingReplay.AtomicSet(true);
}

void FTsRepRunnable::RequestUpdateFrameTime(const float FrameTime)
{
	PendingReplayRecordOpDataList.Push(new FReplayRecordOpData { false, false, TEXT(""), FrameTime });
}

void FTsRepRunnable::StopDemoRecord()
{
	if (bPlayingReplay)
	{
		// Keep replay ticking until the worker drains this stop command and invalidates its epoch.
		PendingReplayRecordOpDataList.Push(new FReplayRecordOpData { false, true });
	}
}

// Server START
void FTsRepRunnable::RequestStartRecording()
{
	PendingReplayRecordOpDataList.Push(new FReplayRecordOpData { true, false });
}

void FTsRepRunnable::RequestStopRecording()
{
	PendingReplayRecordOpDataList.Push(new FReplayRecordOpData { false, true });
}

void FTsRepRunnable::ServerTickReplayPendingData()
{
	IS_TS_REP_THREAD()
	if (IsTriggerEnabled(ERepFun_Replay) && IsTriggerEnabled(ERepFun_Connections))
	while (const auto* PendingData = PendingReplayRecordOpDataList.Pop())
	{
		if (PendingData->bStart)
		{
			// Start Recording.
			AddReplayPlayer();
			// Stat.
			STAT_SET_VALUE(ReplayPacketsCount, 0)
		}
		if (PendingData->bStop)
		{
			if (FServerBroadcastClientsData::Get().Contains(REPLAY_CLIENT_UNIQUE_ID))
			{
				// Stop Recording Replay.
				UE_LOG(LogTsRepThread, Log, TEXT("%s"), *FServerBroadcastClientsData::Get().ToString(REPLAY_CLIENT_UNIQUE_ID));
				// Remove it.
				RemoveClientConnection(REPLAY_CLIENT_UNIQUE_ID);
			}
			// Save NetType Caches.
			NetTypeCachedDataWriter.SaveToFile(TEXT("NetTypeCaches"), TEXT("tsrepbin"));
			// Save ObjectNetGUIDMap Caches.
			FTsRepWriter ObjectGUIDLookupMapWriter;
			for (const auto& Item : CachedObjectGUIDLookupMap)
			{
				ObjectGUIDLookupMapWriter << Item.Key;
				Item.Value.Write(ObjectGUIDLookupMapWriter);
			}
			ObjectGUIDLookupMapWriter.SaveToFile(TEXT("NetGUIDLookupMap"), TEXT("netguidbin"));

			FTsRep::Thread()[ERepFun_Main]->PushCommonPendingData(D_ReplayReaderSaveToFile, nullptr, 0);

			// Stats.
			STAT_SET_VALUE(ReplayPacketsCount, 0)
		}
		delete PendingData;
	}
}

// Server END
