// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "HAL/PlatformTime.h"
#include "Structs/ServerSideStructs.h"

// Ownership and ordering policy for FTsRepRunnable::ServerTickSendingData.
//
// The legacy ready path deep-copied every FServerSideData and then copied each player's pointer
// array before sorting it. The optimized path transfers the already-unique queue allocation into
// the ready batch and sorts that batch in place. Keeping both choices here makes the same-binary A/B
// switch testable and, more importantly, makes the delete contract explicit at every hand-off.
namespace TsRepSendingDataPolicy
{
	// A live full packet prepends a marker, the wire-session id, and (when enabled) CRC16.
	// Always reserve the maximum header so packet classification remains stable across CRC toggles
	// and a cached divided packet follows the same path when it is resent.
	static constexpr SIZE_T MaxLivePacketHeaderBytes =
		sizeof(uint8) + sizeof(uint64) + sizeof(uint16);

	FORCEINLINE constexpr bool FitsSingleDatagram(
		const SIZE_T PayloadBytes,
		const SIZE_T MaxDatagramBytes,
		const bool bReplay)
	{
		return bReplay ||
			(MaxDatagramBytes >= MaxLivePacketHeaderBytes &&
				PayloadBytes <= MaxDatagramBytes - MaxLivePacketHeaderBytes);
	}

	// The router rejects a high-priority datagram exactly as large as the send
	// buffer. Reserve that boundary for all priorities so a retry follows the
	// same path even when promoted to a higher priority.
	FORCEINLINE constexpr bool FitsRoutedDatagram(
		const SIZE_T WireBytes, const SIZE_T BufferBytes, const bool bReplay)
	{
		return bReplay || (BufferBytes > 0 && FitsSingleDatagram(WireBytes, BufferBytes - 1, false));
	}

	// SerializeBunchHeader always writes a type and length. Reliable bunches
	// also carry a uint16 ID, including when the divided carrier uses ID zero.
	FORCEINLINE constexpr SIZE_T BunchHeaderBytes(const bool bReliable)
	{
		return sizeof(EServerRawDataType) + sizeof(uint16) + (bReliable ? sizeof(uint16) : 0);
	}

	struct FMergeBudget
	{
		SIZE_T PayloadBytes = 0;
		SIZE_T WireBytes = 0;

		void Add(const SIZE_T DataBytes, const bool bReliable)
		{
			PayloadBytes += DataBytes;
			WireBytes += DataBytes + BunchHeaderBytes(bReliable);
		}

		bool CanAppend(const SIZE_T DataBytes, const bool bReliable, const SIZE_T BufferBytes) const
		{
			// Keep the existing payload cap, but never let many small bunches
			// overflow the packet once their individual headers are written.
			return (PayloadBytes + DataBytes) * 10 < BufferBytes * 9 &&
				FitsRoutedDatagram(WireBytes + DataBytes + BunchHeaderBytes(bReliable), BufferBytes, false);
		}
	};

	// Promotes one uniquely-owned pending item into a ready-to-send item.
	//
	// Legacy (false): returns a deep clone and leaves InOutPendingData non-null; the caller must delete
	// the original after enqueueing the clone. Optimized (true): returns the original allocation,
	// refreshes the timestamp used as the equal-priority sort tie-break, and nulls the source so the
	// caller's unconditional delete is safe. AddedTimeSeconds deliberately remains the original queue
	// age in transfer mode; the ready send path does not consult IsOverdue/AddedTimeSeconds.
	FORCEINLINE FServerSideData* PromoteToReadyBatch(
		FServerSideData*& InOutPendingData,
		const bool bTransferOwnership)
	{
		check(InOutPendingData);

		if (bTransferOwnership)
		{
			FServerSideData* ReadyData = InOutPendingData;
			ReadyData->TimeSeconds = FPlatformTime::Seconds();
			InOutPendingData = nullptr;
			return ReadyData;
		}

		FServerSideData* ReadyData = new FServerSideData{
			InOutPendingData->ToPlayerId,
			InOutPendingData->RawDataType,
			InOutPendingData->Data,
			InOutPendingData->DataSize,
			InOutPendingData->Priority,
			InOutPendingData->RetryCount,
			InOutPendingData->bIsResend,
			InOutPendingData->OriginalPacketID,
			InOutPendingData->EndpointGeneration,
			InOutPendingData->PrimarySessionToken,
			InOutPendingData->WireSchemaEpoch,
			InOutPendingData->WireSchemaGeneration};
		ReadyData->ReplayRecord = InOutPendingData->ReplayRecord;
		return ReadyData;
	}

	FORCEINLINE bool ShouldSendBefore(const FServerSideData& A, const FServerSideData& B)
	{
		return A.Priority == B.Priority
			? A.TimeSeconds < B.TimeSeconds
			: A.Priority < B.Priority;
	}

	FORCEINLINE void SortReadyBatch(TArray<FServerSideData*>& ReadyBatch)
	{
		ReadyBatch.Sort([](const FServerSideData& A, const FServerSideData& B)
		{
			return ShouldSendBefore(A, B);
		});
	}

	// Returns the exact array production should sort. The disabled path intentionally retains the
	// legacy pointer-array copy; the enabled path returns the map-owned array for an in-place sort.
	FORCEINLINE TArray<FServerSideData*>& SelectBatchForSort(
		TArray<FServerSideData*>& MapOwnedBatch,
		TArray<FServerSideData*>& LegacyBatchScratch,
		const bool bTransferOwnership)
	{
		if (!bTransferOwnership)
		{
			LegacyBatchScratch = MapOwnedBatch;
			return LegacyBatchScratch;
		}
		return MapOwnedBatch;
	}
}
