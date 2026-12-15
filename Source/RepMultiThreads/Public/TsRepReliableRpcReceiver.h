// Copyright 2026 Mickie Zhou. All Rights Reserved.
// Copyright Nova Core. All Rights Reserved.
#pragma once

#include "CoreMinimal.h"
#include "Async/Async.h"

// IDs never wrap within a wire session. Shared with the sender's outstanding span.
inline constexpr uint32 TsRepReliableRPCWindowSize = 4096;
// Same payload budget as the deferred incoming object-RPC queue.
inline constexpr int64 TsRepReliableRPCBufferMaxBytes = 4 * 1024 * 1024;

/** Per-route ordered, at-most-once execution. ACK only after successful completion.
 * A missing or deferred ID blocks successors. Failure releases only that ID for retry;
 * the sender's active lifetime ends the session if the gap cannot be repaired.
 * All state is internally locked. Dispatch callbacks run AFTER unlocking and must
 * execute inline on the game thread. Complete drains at most 128 ready callbacks
 * per task, without recursion; deferred callbacks stop the drain. Buffered callbacks
 * must hold a weak receiver reference, so retiring a route releases its payloads.
 */
class FTsRepReliableRpcReceiver
{
public:
	static constexpr int32 MaxDrainPerTask = 128;
	enum class EAdmission : uint8 { Execute, Buffered, Pending, Executed, Rejected };

	EAdmission Begin(uint32 Id, int64 PayloadBytes = 0, TFunction<void()>&& Dispatch = {})
	{
		FScopeLock Lock(&Mutex);
		if (Id == 0 || PayloadBytes < 0) return EAdmission::Rejected;
		if (Id <= CompletedThrough) return EAdmission::Executed;
		if (uint64(Id) - CompletedThrough > TsRepReliableRPCWindowSize) return EAdmission::Rejected;
		if (Id == InFlight || Buffered.Contains(Id)) return EAdmission::Pending;
		if (Id == CompletedThrough + 1 && InFlight == 0)
		{
			InFlight = Id;
			return EAdmission::Execute;
		}
		if (!Dispatch || PayloadBytes > TsRepReliableRPCBufferMaxBytes - BufferedBytes) return EAdmission::Rejected;
		Buffered.Add(Id, FBufferedRpc{PayloadBytes, MoveTemp(Dispatch)});
		BufferedBytes += PayloadBytes;
		return EAdmission::Buffered;
	}

	void Complete(uint32 Id, bool bExecuted)
	{
		{
			FScopeLock Lock(&Mutex);
			if (Id == 0 || Id != InFlight) return;
			InFlight = 0;
			if (!bExecuted) return;
			CompletedThrough = Id;
			if (CompletedThrough != MAX_uint32)
			{
				const uint32 Next = CompletedThrough + 1;
				if (FBufferedRpc* Entry = Buffered.Find(Next))
				{
					ReadyDispatch = MoveTemp(Entry->Dispatch);
					BufferedBytes -= Entry->PayloadBytes;
					Buffered.Remove(Next);
					InFlight = Next;
				}
			}
			if (bDraining) return; // Reentrant completion only publishes the successor.
			bDraining = true;
		}
		for (int32 Count = 0; ; ++Count)
		{
			TFunction<void()> NextDispatch;
			const bool bYield = Count == MaxDrainPerTask || !IsInGameThread();
			{
				FScopeLock Lock(&Mutex);
				NextDispatch = MoveTemp(ReadyDispatch);
				if (!NextDispatch || bYield) bDraining = false;
			}
			if (!NextDispatch) return;
			if (bYield)
			{
				AsyncTask(ENamedThreads::GameThread, MoveTemp(NextDispatch));
				return;
			}
			NextDispatch();
		}
	}

	uint32 GetCompletedThrough() const { FScopeLock Lock(&Mutex); return CompletedThrough; }
	int32 NumPendingWindow() const { FScopeLock Lock(&Mutex); return Buffered.Num() + (InFlight != 0 ? 1 : 0); }
	int64 GetBufferedBytes() const { FScopeLock Lock(&Mutex); return BufferedBytes; }

private:
	struct FBufferedRpc
	{
		int64 PayloadBytes = 0;
		TFunction<void()> Dispatch;
	};
	mutable FCriticalSection Mutex;
	uint32 CompletedThrough = 0;
	uint32 InFlight = 0;
	int64 BufferedBytes = 0;
	TMap<uint32, FBufferedRpc> Buffered;
	bool bDraining = false;
	TFunction<void()> ReadyDispatch;
};
