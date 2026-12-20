// Copyright 2026 Mickie Zhou. All Rights Reserved.
// Copyright Nova Core. All Rights Reserved.

#include "TsRepReliableRpcTracker.h"
#include "TsRepThread.h"
#include "HAL/IConsoleManager.h"

float GRPCAckedMaxLifetimeSeconds = 60.0f;
static FAutoConsoleVariableRef CVarRPCAckedMaxLifetimeSeconds(
	TEXT("tsrep.RPCAckedMaxLifetimeSeconds"), GRPCAckedMaxLifetimeSeconds,
	TEXT("Active lifetime (excluding stall/map-load pauses) of an unacknowledged reliable RPC across retry resumes. Minimum 1 second; default 60."));

// Configurable max resend attempts before the owning wire session fails closed.
// Defined in TsRepRPCArchive.cpp, exposed via tsrep.RPCAckedTryCountMax.
extern int32 GRPCAckedTryCountMax;

REL_RPCID_TYPE FTsRepReliableRpcTracker::AllocateId()
{
	FScopeLock Lock(&Mutex);

	if (bTerminalFailure) return InvalidId;
	// Allocation uses one oldest-ID lookup, not a scan of the window. The retry
	// tick checks every lifetime; this guard also diagnoses expiry before WindowFull.
	if (const FRPCPendingAckData* Oldest = PendingAcks.Find(OldestPendingId))
	{
		if (!Oldest->Buffer.IsEmpty() && (PausedAtSeconds >= 0.0 ? PausedAtSeconds : FPlatformTime::Seconds()) - Oldest->FirstSentSeconds >= FMath::Max(1.0f, GRPCAckedMaxLifetimeSeconds))
		{
			bLifetimeFailure = bTerminalFailure = true;
			return InvalidId;
		}
	}
	if (CurrentId == MAX_uint32)
	{
		bTerminalFailure = true;
		return InvalidId;
	}
	const REL_RPCID_TYPE NewId = CurrentId + 1;
	if (OldestPendingId != InvalidId && uint64(NewId) - OldestPendingId >= WindowSize) return InvalidId;
	CurrentId = NewId;
	PendingAcks.Add(NewId, FRPCPendingAckData());
	if (OldestPendingId == InvalidId) OldestPendingId = NewId;
	return NewId;
}

void FTsRepReliableRpcTracker::Track(REL_RPCID_TYPE InRPCID, const TArray<uint8>& InPacketBytes, uint16 InMsgId)
{
	FScopeLock Lock(&Mutex);
	if (FRPCPendingAckData* Pending = PendingAcks.Find(InRPCID))
	{
		*Pending = FRPCPendingAckData(FPlatformTime::Seconds(), InPacketBytes);
		Pending->MsgId = InMsgId;
	}
}

void FTsRepReliableRpcTracker::Acknowledge(REL_RPCID_TYPE InRPCID)
{
	FScopeLock Lock(&Mutex);
	PendingAcks.Remove(InRPCID);
	if (InRPCID == OldestPendingId) AdvanceOldestPendingId();
	if (ReceiveBacklogGraceRPCID == InRPCID)
	{
		ReceiveBacklogGraceRPCID = InvalidId;
		ReceiveBacklogGraceStartSeconds = 0.0;
	}
}

bool FTsRepReliableRpcTracker::DrainOldestTimedOut(float InTimeoutSeconds, REL_RPCID_TYPE& OutRPCID,
	TArray<uint8>& OutBuffer, const bool bReceiveBacklog)
{
	check(!IsInGameThread());

	const double CurrentTime = FPlatformTime::Seconds();

	FScopeLock Lock(&Mutex);

	if (CheckLifetimeLimitLocked(CurrentTime) || bTerminalFailure) return false;
	// Do not abandon an ID hole and allow a later window to forget its obligation.
	// A receive batch can stop at its packet cap with this RPC's ACK still queued
	// in the socket. Select one stable (oldest) terminal candidate before applying
	// the grace period. Iterating every terminal receipt and resetting the grace
	// timestamp per entry lets two overdue receipts keep each other alive forever.
	REL_RPCID_TYPE OldestTerminalId = InvalidId;
	double OldestTerminalTime = TNumericLimits<double>::Max();
	for (auto It = PendingAcks.CreateIterator(); It; ++It)
	{
		if (!It->Value.Buffer.IsEmpty() && It->Value.TryCount >= GRPCAckedTryCountMax &&
			CurrentTime - It->Value.TimeStamp > InTimeoutSeconds)
		{
			if (It->Value.TimeStamp < OldestTerminalTime ||
				(It->Value.TimeStamp == OldestTerminalTime && It->Key < OldestTerminalId))
			{
				OldestTerminalTime = It->Value.TimeStamp;
				OldestTerminalId = It->Key;
			}
		}
	}

	bool bTerminalDeferredForBacklog = false;
	if (OldestTerminalId != InvalidId)
	{
		if (bReceiveBacklog)
		{
			if (ReceiveBacklogGraceRPCID != OldestTerminalId)
			{
				ReceiveBacklogGraceRPCID = OldestTerminalId;
				ReceiveBacklogGraceStartSeconds = CurrentTime;
				UE_LOG(LogTsRepThread, Log,
					TEXT("DrainOldestTimedOut: deferring terminal ID[%u] while client receive backlog drains (grace %.3fs)."),
					OldestTerminalId, ReceiveBacklogGraceSeconds);
			}
			if (CurrentTime - ReceiveBacklogGraceStartSeconds < ReceiveBacklogGraceSeconds)
			{
				bTerminalDeferredForBacklog = true;
			}
		}

		if (!bTerminalDeferredForBacklog)
		{
			UE_LOG(LogTsRepThread, Warning,
				TEXT("DrainOldestTimedOut: terminal reliable RPC failure for ID[%u] after %d retries; elapsed=%.3fs timeout=%.3fs clock=%.6f."),
				OldestTerminalId, PendingAcks[OldestTerminalId].TryCount,
				CurrentTime - PendingAcks[OldestTerminalId].TimeStamp,
				static_cast<double>(InTimeoutSeconds), CurrentTime);
			bTerminalFailure = true;
			return false;
		}
	}
	else
	{
		// No terminal candidate remains, including when the retry ceiling is raised.
		ReceiveBacklogGraceRPCID = InvalidId;
		ReceiveBacklogGraceStartSeconds = 0.0;
	}

	// Second pass: pick the single oldest entry that has timed out.
	REL_RPCID_TYPE OldestId = InvalidId;
	double OldestTime = TNumericLimits<double>::Max();
	FRPCPendingAckData* OldestEntry = nullptr;
	for (auto& Pair : PendingAcks)
	{
		if (Pair.Value.Buffer.IsEmpty() || Pair.Value.TryCount >= GRPCAckedTryCountMax)
		{
			continue; // Reserved, or already awaiting the last retry's ACK.
		}
		const double ElapsedTime = CurrentTime - Pair.Value.TimeStamp;
		if (ElapsedTime > InTimeoutSeconds && Pair.Value.TimeStamp < OldestTime)
		{
			OldestTime = Pair.Value.TimeStamp;
			OldestId = Pair.Key;
			OldestEntry = &Pair.Value;
		}
	}

	if (!OldestEntry)
	{
		return false;
	}

	// Re-stamp for the next timeout window and count this resend attempt. Holding
	// the lock across select-and-mutate makes this atomic - the entry cannot be
	// acknowledged out from under us between selection and update.
	OutRPCID = OldestId;
	OutBuffer = OldestEntry->Buffer;
	UE_LOG(LogTsRepThread, Log,
		TEXT("DrainOldestTimedOut: retry ID[%u] attempt=%d/%d elapsed=%.3fs timeout=%.3fs clock=%.6f."),
		OldestId, OldestEntry->TryCount + 1, GRPCAckedTryCountMax,
		CurrentTime - OldestTime, static_cast<double>(InTimeoutSeconds), CurrentTime);
	OldestEntry->TimeStamp = CurrentTime;
	++OldestEntry->TryCount;
	++OldestEntry->TotalTryCount;
	return true;
}

void FTsRepReliableRpcTracker::PauseTimeoutWindows(double InNowSeconds)
{
	FScopeLock Lock(&Mutex);
	if (PausedAtSeconds < 0.0) PausedAtSeconds = InNowSeconds;
}

void FTsRepReliableRpcTracker::RestartTimeoutWindows(const double InNowSeconds)
{
	FScopeLock Lock(&Mutex);
	if (bLifetimeFailure)
	{
		return;
	}

	// Keep the receipt namespace, serialized bytes, and retry budget intact. A
	// stalled game thread cannot consume the ACK queue, so elapsed wall time during
	// the stall must not immediately turn a healthy pending receipt into a terminal
	// failure when the worker resumes.
	for (auto& Pair : PendingAcks)
	{
		if (!Pair.Value.Buffer.IsEmpty())
		{
			if (PausedAtSeconds >= 0.0)
			{
				Pair.Value.FirstSentSeconds += FMath::Max(0.0,
					InNowSeconds - FMath::Max(PausedAtSeconds, Pair.Value.FirstSentSeconds));
			}
			Pair.Value.TimeStamp = InNowSeconds;
		}
	}

	PausedAtSeconds = -1.0;

	// A stall can overlap the receive-backlog grace window. Restart that bounded
	// grace period after the game thread resumes instead of carrying stale wall time
	// into the first post-stall retry decision.
	ReceiveBacklogGraceRPCID = InvalidId;
	ReceiveBacklogGraceStartSeconds = 0.0;
}

int32 FTsRepReliableRpcTracker::NumPending() const
{
	FScopeLock Lock(&Mutex);
	return PendingAcks.Num();
}

bool FTsRepReliableRpcTracker::HasTerminalFailure() const
{
	FScopeLock Lock(&Mutex);
	return bTerminalFailure;
}

void FTsRepReliableRpcTracker::ResumeAfterTerminalFailure(const double InNowSeconds)
{
	FScopeLock Lock(&Mutex);
	if (CheckLifetimeLimitLocked(InNowSeconds) || !bTerminalFailure || CurrentId == MAX_uint32)
	{
		return;
	}

	// The secondary route can temporarily reject an object RPC while its target is
	// being replaced during travel. Keep the receipt namespace and serialized bytes
	// intact so the server can retry the same RPC and acknowledge it later.
	bTerminalFailure = false;
	for (auto& Pair : PendingAcks)
	{
		Pair.Value.TimeStamp = InNowSeconds;
		Pair.Value.TryCount = 0;
	}
	ReceiveBacklogGraceRPCID = InvalidId;
	ReceiveBacklogGraceStartSeconds = 0.0;
}

void FTsRepReliableRpcTracker::Reset()
{
	FScopeLock Lock(&Mutex);
	PausedAtSeconds = -1.0;
	CurrentId = InvalidId;
	OldestPendingId = InvalidId;
	bLifetimeFailure = false;
	PendingAcks.Empty();
	bTerminalFailure = false;
	ReceiveBacklogGraceRPCID = InvalidId;
	ReceiveBacklogGraceStartSeconds = 0.0;
}

void FTsRepReliableRpcTracker::AdvanceOldestPendingId()
{
	if (PendingAcks.IsEmpty()) { OldestPendingId = InvalidId; return; }
	while (OldestPendingId < CurrentId && !PendingAcks.Contains(OldestPendingId)) ++OldestPendingId;
}

void FTsRepReliableRpcTracker::Release(REL_RPCID_TYPE Id)
{
	FScopeLock Lock(&Mutex);
	const FRPCPendingAckData* Entry = PendingAcks.Find(Id);
	if (!Entry || !Entry->Buffer.IsEmpty()) return;
	PendingAcks.Remove(Id);
	if (Id == OldestPendingId) AdvanceOldestPendingId();
}

bool FTsRepReliableRpcTracker::GetOldestPendingInfo(FRPCPendingInfo& OutInfo, double NowSeconds) const
{
	FScopeLock Lock(&Mutex);
	OutInfo = {};
	const FRPCPendingAckData* Oldest = nullptr;
	for (const auto& Pair : PendingAcks)
	{
		if (!Pair.Value.Buffer.IsEmpty() && (!Oldest || Pair.Value.FirstSentSeconds < Oldest->FirstSentSeconds))
		{
			Oldest = &Pair.Value;
			OutInfo.Id = Pair.Key;
		}
	}
	if (!Oldest) return false;
	OutInfo.MsgId = Oldest->MsgId;
	OutInfo.TotalTryCount = Oldest->TotalTryCount;
	OutInfo.AgeSeconds = (NowSeconds < 0.0 ? FPlatformTime::Seconds() : NowSeconds) - Oldest->FirstSentSeconds;
	return true;
}

bool FTsRepReliableRpcTracker::CheckLifetimeLimitLocked(double NowSeconds)
{
	if (bLifetimeFailure) return true;
	if (PausedAtSeconds >= 0.0) NowSeconds = FMath::Min(NowSeconds, PausedAtSeconds);
	for (const auto& Pair : PendingAcks)
	{
		const FRPCPendingAckData& Entry = Pair.Value;
		if (!Entry.Buffer.IsEmpty() && NowSeconds - Entry.FirstSentSeconds >= FMath::Max(1.0f, GRPCAckedMaxLifetimeSeconds))
		{
			bLifetimeFailure = bTerminalFailure = true;
			UE_LOG(LogTsRepThread, Warning,
				TEXT("Reliable RPC lifetime exceeded: ID[%u] MsgId[%u] total_tries[%d] age[%.3fs]."),
				Pair.Key, Entry.MsgId, Entry.TotalTryCount, NowSeconds - Entry.FirstSentSeconds);
			return true;
		}
	}
	return false;
}

bool FTsRepReliableRpcTracker::CheckLifetimeLimit(double NowSeconds)
{
	FScopeLock Lock(&Mutex);
	return CheckLifetimeLimitLocked(NowSeconds < 0.0 ? FPlatformTime::Seconds() : NowSeconds);
}

bool FTsRepReliableRpcTracker::HasLifetimeFailure() const
{
	FScopeLock Lock(&Mutex);
	return bLifetimeFailure;
}
