// Copyright 2026 Mickie Zhou. All Rights Reserved.
// Copyright Nova Core. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "TsRepReliableRpcReceiver.h"

#define REL_RPCID_TYPE uint32

/**
 * One in-flight reliable RPC awaiting acknowledgement from the server.
 *
 * Lifecycle: created when a reliable RPC is sent (Track), removed when the
 * server echoes its ack id back (Acknowledge), or resent and re-stamped while
 * it remains un-acked (DrainOldestTimedOut), or retained until session teardown
 * after terminal retry failure.
 */
struct FRPCPendingAckData
{
	// Timestamp when this RPC was last sent (seconds, FPlatformTime clock).
	// Re-stamped on every resend so the timeout is measured from the latest attempt.
	double TimeStamp = 0.0;

	// Number of resend attempts so far. The tracker gives up once this reaches the
	// configured retry ceiling (tsrep.RPCAckedTryCountMax).
	int32 TryCount = 0;
	int32 TotalTryCount = 0;
	double FirstSentSeconds = 0.0;
	uint16 MsgId = 0;

	// The fully serialized RPC packet, cached verbatim so a resend is a byte-for-byte
	// replay (same ack id, same payload).
	TArray<uint8> Buffer;

	FRPCPendingAckData() = default;

	FRPCPendingAckData(double InTimeStamp, const TArray<uint8>& InBuffer)
		: TimeStamp(InTimeStamp)
		, TotalTryCount(1)
		, FirstSentSeconds(InTimeStamp)
		, Buffer(InBuffer)
	{
	}

	FRPCPendingAckData(double InTimeStamp, TArray<uint8>&& InBuffer)
		: TimeStamp(InTimeStamp)
		, TotalTryCount(1)
		, FirstSentSeconds(InTimeStamp)
		, Buffer(MoveTemp(InBuffer))
	{
	}
};

struct FRPCPendingInfo
{
	REL_RPCID_TYPE Id = 0;
	uint16 MsgId = 0;
	int32 TotalTryCount = 0;
	double AgeSeconds = 0.0;
};

/**
 * Client-side reliability layer for client->server RPCs.
 *
 * This is the single owner of the "send -> wait for ack -> resend on timeout ->
 * fail the session" state machine that used to be scattered across FTsRepCache. The
 * server retains a bounded receipt window per endpoint route and acknowledges only
 * executed RPCs. Retransmission must retain the original ID and bytes.
 *
 * Ack ids:
 *   - 32-bit, monotonically allocated, 0 reserved; no reuse within a wire session.
 *   - At most WindowSize IDs beyond the oldest outstanding ID may be issued. This
 *     bounds the receiver's out-of-order state even if an early ACK is lost.
 *   - Exhaustion/retry failure is terminal until a new wire session resets state.
 *
 * Threading:
 *   - The send path (AllocateId + Track), the receive path (Acknowledge) and the
 *     worker-thread retry path (DrainOldestTimedOut) may run on different threads,
 *     so every public method is guarded by a single internal lock. Because the
 *     pending set is small (bounded by the number of in-flight reliable RPCs),
 *     one lock has negligible contention and, unlike a sharded map, lets the
 *     "find oldest then re-stamp it" step in DrainOldestTimedOut run atomically.
 */
class REPMULTITHREADS_API FTsRepReliableRpcTracker
{
public:
	/** The "no ack id" sentinel returned when allocation fails (id space full). */
	static constexpr REL_RPCID_TYPE InvalidId = 0;
	static constexpr uint32 WindowSize = TsRepReliableRPCWindowSize;
	// Give a queued ACK at most this much additional time to pass the client receive cap.
	static constexpr double ReceiveBacklogGraceSeconds = 2.0;

	/**
	 * Allocate the next free ack id and reserve a (placeholder) slot for it.
	 * Call this on the send path before serializing the RPC; write the returned
	 * id into the packet, then pass the finished bytes to Track().
	 *
	 * @return A fresh nonzero id, or 0 for window backpressure/terminal exhaustion.
	 */
	REL_RPCID_TYPE AllocateId();

	/**
	 * Record the serialized packet for an allocated id so it can be resent until
	 * acknowledged. Overwrites any placeholder slot left by AllocateId().
	 */
	void Track(REL_RPCID_TYPE InRPCID, const TArray<uint8>& InPacketBytes, uint16 InMsgId = 0);

	// Remove only an unsent reservation. The caller MUST end the wire session: this leaves an ID hole.
	void Release(REL_RPCID_TYPE Id);
	bool GetOldestPendingInfo(FRPCPendingInfo& OutInfo, double NowSeconds = -1.0) const;
	// Active-age budget excludes explicit stall pauses; retry resumes do not reset it.
	bool CheckLifetimeLimit(double NowSeconds = -1.0);
	bool HasLifetimeFailure() const;

	/**
	 * Mark an id acknowledged by the server, releasing its slot. Safe to call with
	 * an unknown / already-released id (no-op).
	 */
	void Acknowledge(REL_RPCID_TYPE InRPCID);

	/**
	 * Find the single oldest timed-out RPC, re-stamp it for the next timeout
	 * window, bump its retry count, and return its bytes for resending. Reaching
	 * the retry ceiling marks terminal failure; the caller must close that session.
	 *
	 * Must run off the game thread.
	 *
	 * @param InTimeoutSeconds  Age beyond which a pending RPC is considered timed
	 *                          out. The caller resolves this (e.g. ping-scaled) so
	 *                          the tracker stays free of connection-policy concerns.
	 * @param OutRPCID          Set to the id of the resend candidate when true is returned.
	 * @param OutBuffer         Set to the cached packet bytes of that candidate.
	 * @param bReceiveBacklog True only when the client socket still has datagrams
	 *                        queued after the receive batch. A due terminal failure
	 *                        is deferred for at most ReceiveBacklogGraceSeconds;
	 *                        ordinary retransmissions keep their existing deadlines.
	 * @return true if a timed-out packet was found and should be resent.
	 */
        bool DrainOldestTimedOut(float InTimeoutSeconds, REL_RPCID_TYPE& OutRPCID,
                TArray<uint8>& OutBuffer, bool bReceiveBacklog = false);

	/**
	 * Restart ACK timeout windows after the local game thread resumes.
	 *
	 * This preserves every receipt, serialized payload, and retry count while
	 * restarting each pending receipt's timeout window. The retry budget remains
	 * bounded; time spent unable to process ACKs is not charged as peer silence.
	 * Must be called from the owner of the client retry path.
	 */
	void PauseTimeoutWindows(double InNowSeconds);
	void RestartTimeoutWindows(double InNowSeconds);

	/** Number of RPCs currently awaiting acknowledgement. */
	int32 NumPending() const;
	bool HasTerminalFailure() const;

	/**
	 * Clear a terminal retry latch while retaining the pending IDs and packets.
	 * This is used when secondary startup is temporarily unable to execute a
	 * reliable RPC; the primary connection remains valid and the same packets
	 * must be retried on the existing wire session.
	 */
	void ResumeAfterTerminalFailure(double InNowSeconds);

	/** Drop all state only when the wire session ends; an exact handshake retry must retain it. */
	void Reset();

private:
	// Guards CurrentId and PendingAcks. See the threading note above.
	mutable FCriticalSection Mutex;

	// Last id handed out by AllocateId(); the allocator walks forward from here.
	REL_RPCID_TYPE CurrentId = InvalidId;
	REL_RPCID_TYPE OldestPendingId = InvalidId;
	void AdvanceOldestPendingId(); // Mutex held. Each monotonic ID is visited at most once.
	bool CheckLifetimeLimitLocked(double NowSeconds);
	bool bLifetimeFailure = false;
	double PausedAtSeconds = -1.0;

	// id -> pending packet.
	TMap<REL_RPCID_TYPE, FRPCPendingAckData> PendingAcks;
	bool bTerminalFailure = false;
	double ReceiveBacklogGraceStartSeconds = 0.0;
	REL_RPCID_TYPE ReceiveBacklogGraceRPCID = InvalidId;
	friend class FTsRepReliableRPCLifetimeTest;
	friend class FTsRepServerReliableRPCWindowTest;
	friend class FTsRepReliableRPCRetryBacklogTest;
	friend class FTsRepReliableRPCStallPauseTest;
	friend class FTsRepClientReliableRPCStallTest;
};
