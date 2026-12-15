// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"

// The downstream wire uses nonzero uint16 sequence IDs (65534 -> 1; 0 and 65535 reserved). Track the
// whole reliable stream, not just RPCs, so long property-only runs still advance
// the wrap epoch. A half-range window is the unambiguous serial-number domain.
// Late unseen IDs in that window remain deliverable; a watermark is not an ACK
// for every preceding RPC. Storage is fixed at 256 KiB, allocated only on use.
class FTsRepReliableRPCReceiveHistory
{
public:
	static constexpr int32 WindowSize = 32768;

	void Observe(uint64 InWireSession, uint16 PacketID)
	{
		if (InWireSession == 0 || PacketID == 0) return;
		if (WireSession != InWireSession)
		{
			WireSession = InWireSession;
			LatestSequence = 0;
			LatestPacketID = 0;
			QueuedSequences.Reset();
		}
		if (LatestSequence == 0)
		{
			LatestSequence = PacketID;
			LatestPacketID = PacketID;
			return;
		}
		const uint32 Forward = (uint32(PacketID) + MAX_uint16 - LatestPacketID) % MAX_uint16;
		if (Forward <= MAX_uint16 / 2)
		{
			LatestSequence += Forward;
			LatestPacketID = PacketID;
		}
	}

	bool QueueOnce(uint64 InWireSession, uint16 PacketID)
	{
		if (InWireSession == 0 || PacketID == 0) return false;
		Observe(InWireSession, PacketID);
		const uint32 Behind = (uint32(LatestPacketID) + MAX_uint16 - PacketID) % MAX_uint16;
		if (Behind >= uint32(WindowSize) || LatestSequence <= Behind) return false;
		const uint64 Sequence = LatestSequence - Behind;
		if (QueuedSequences.IsEmpty()) QueuedSequences.SetNumZeroed(WindowSize);
		uint64& Previous = QueuedSequences[int32(Sequence % WindowSize)];
		if (Previous == Sequence) return false;
		Previous = Sequence;
		return true;
	}

private:
	uint64 WireSession = 0;
	uint64 LatestSequence = 0;
	uint16 LatestPacketID = 0;
	TArray<uint64> QueuedSequences;
};
