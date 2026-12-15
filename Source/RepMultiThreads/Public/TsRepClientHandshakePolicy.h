// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"

// Pure client-side endpoint-handshake state. FTsRepRunnable protects one instance with
// ClientEndpointHandshakeMutex; keeping the transitions here makes retry/rebind races testable
// without constructing a runnable or a socket.
namespace TsRepClientHandshakePolicy
{
	enum class EBeginPortRequestResult : uint8
	{
		Unavailable,
		Fresh,
		Retry,
		ProofPending,
	};

	struct FPortRequest
	{
		uint64 RequestNonce = 0;
		uint64 SocketGeneration = 0;
		FGuid BootstrapSecret;

		bool IsValid() const
		{
			return RequestNonce != 0 && SocketGeneration != 0 &&
				BootstrapSecret.IsValid();
		}
	};

	// A UDP proof send is only tentative. Keep its exact bytes' identity until a
	// downstream frame stamped with this wire session confirms server adoption.
	struct FProofRetry
	{
		uint64 RequestNonce = 0;
		uint64 SocketGeneration = 0;
		FGuid Challenge;
		uint32 Attempt = 0;
	};

	enum class EProofRetryResult : uint8
	{
		None,
		Retry,
		Exhausted,
	};

	static constexpr double ProofRetryIntervalSeconds = 1.0;
	static constexpr uint32 MaxProofRetries = 8;

	// A stale game-thread heartbeat means the local process is blocked, not that the peer went away.
	// The retry budget exists to detect an unresponsive *peer*, and peer liveness is unobservable
	// while our own game thread is stalled (level streaming, GC, a long hitch) — so the budget is
	// paused rather than expired. Kept as a free predicate instead of inline in the rep worker so
	// the pause decision is unit-testable.
	//   HeartbeatSeconds <= 0  -> never stamped (startup, or a build with no client ticker) -> no pause
	//   PauseSeconds    <= 0   -> pause disabled
	static bool ShouldPauseProofRetryForStall(
		const double HeartbeatSeconds, const double NowSeconds, const double PauseSeconds)
	{
		return HeartbeatSeconds > 0.0 && PauseSeconds > 0.0 &&
			NowSeconds - HeartbeatSeconds > PauseSeconds;
	}

	struct FEndpointHandshakeState
	{
		// Returns true only when a new primary credential was installed. Periodic delivery of the
		// same bootstrap frame is intentionally idempotent and must not interrupt an established route.
		bool InstallBootstrapSecret(const FGuid& InBootstrapSecret)
		{
			if (!InBootstrapSecret.IsValid() || BootstrapSecret == InBootstrapSecret)
			{
				return false;
			}
			BootstrapSecret = InBootstrapSecret;
			ClearHandshake();
			return true;
		}

		void OnSocketDestroyed()
		{
			bSocketActive = false;
			ClearHandshake();
		}

		uint64 OnSocketCreated()
		{
			do
			{
				++SocketGeneration;
			}
			while (SocketGeneration == 0);
			bSocketActive = true;
			ClearHandshake();
			return SocketGeneration;
		}

		EBeginPortRequestResult BeginOrReusePortRequest(
			const uint64 FreshRequestNonce,
			FPortRequest& OutRequest)
		{
			OutRequest = FPortRequest{};
			if (!bSocketActive || SocketGeneration == 0 || !BootstrapSecret.IsValid())
			{
				return EBeginPortRequestResult::Unavailable;
			}
			if (bProofQueued || AwaitingProof.RequestNonce != 0)
			{
				return EBeginPortRequestResult::ProofPending;
			}
			if (PendingRequestNonce != 0)
			{
				if (PendingRequestSocketGeneration != SocketGeneration)
				{
					ClearPendingRequest();
					return EBeginPortRequestResult::Unavailable;
				}
				OutRequest = {
					PendingRequestNonce,
					PendingRequestSocketGeneration,
					BootstrapSecret };
				return EBeginPortRequestResult::Retry;
			}
			if (FreshRequestNonce == 0)
			{
				return EBeginPortRequestResult::Unavailable;
			}
			PendingRequestNonce = FreshRequestNonce;
			PendingRequestSocketGeneration = SocketGeneration;
			OutRequest = {
				PendingRequestNonce,
				PendingRequestSocketGeneration,
				BootstrapSecret };
			return EBeginPortRequestResult::Fresh;
		}

		bool HasReusablePortRequest(FPortRequest& OutRequest) const
		{
			OutRequest = FPortRequest{};
			if (!bSocketActive || bProofQueued || AwaitingProof.RequestNonce != 0 ||
				PendingRequestNonce == 0 ||
				PendingRequestSocketGeneration != SocketGeneration ||
				!BootstrapSecret.IsValid())
			{
				return false;
			}
			OutRequest = {
				PendingRequestNonce,
				PendingRequestSocketGeneration,
				BootstrapSecret };
			return true;
		}

		bool TryQueueChallenge(
			const uint64 RequestNonce,
			const FGuid& Challenge,
			uint64& OutSocketGeneration)
		{
			OutSocketGeneration = 0;
			if (!bSocketActive || RequestNonce == 0 || !Challenge.IsValid() ||
				SocketGeneration == 0)
			{
				return false;
			}
			const bool bPendingRequestMatches = PendingRequestNonce == RequestNonce &&
				PendingRequestSocketGeneration == SocketGeneration;
			const bool bUnconfirmedProofMatches = AwaitingProof.RequestNonce == RequestNonce &&
				AwaitingProof.SocketGeneration == SocketGeneration;
			if ((!bPendingRequestMatches && !bUnconfirmedProofMatches) ||
				(bProofQueued && QueuedChallenge == Challenge) ||
				(bUnconfirmedProofMatches && AwaitingProof.Challenge == Challenge))
			{
				return false;
			}
			// Primary frames are ordered, but a long game-thread stall can buffer several
			// generations of the same nonce's challenge. Only the last queued challenge
			// may be proved; a newer one may also supersede an unconfirmed UDP proof.
			bProofQueued = true;
			QueuedChallenge = Challenge;
			OutSocketGeneration = SocketGeneration;
			return true;
		}

		bool CanSendProof(
			const uint64 RequestNonce,
			const uint64 InSocketGeneration,
			const FGuid& Challenge) const
		{
			return bSocketActive && bProofQueued && RequestNonce != 0 &&
				InSocketGeneration != 0 && Challenge.IsValid() &&
				SocketGeneration == InSocketGeneration &&
				((PendingRequestNonce == RequestNonce &&
					PendingRequestSocketGeneration == InSocketGeneration) ||
					(AwaitingProof.RequestNonce == RequestNonce &&
					AwaitingProof.SocketGeneration == InSocketGeneration)) &&
				QueuedChallenge == Challenge;
		}

		bool IsProofRefresh(
			const uint64 RequestNonce,
			const uint64 InSocketGeneration,
			const FGuid& Challenge) const
		{
			return CanSendProof(RequestNonce, InSocketGeneration, Challenge) &&
				AwaitingProof.RequestNonce == RequestNonce &&
				AwaitingProof.SocketGeneration == InSocketGeneration;
		}

		// An exact failed send re-opens the same request for retry. A successful send consumes the
		// port request but retains its proof for bounded retransmission until an authenticated
		// downstream frame confirms this wire. Stale queued items cannot mutate either state.
		bool CompleteProof(
			const uint64 RequestNonce,
			const uint64 InSocketGeneration,
			const FGuid& Challenge,
			const bool bSent,
			const double NowSeconds)
		{
			if (!CanSendProof(RequestNonce, InSocketGeneration, Challenge))
			{
				return false;
			}
			if (bSent)
			{
				const bool bRefreshingProof = AwaitingProof.RequestNonce != 0;
				AwaitingProof = { RequestNonce, InSocketGeneration, Challenge, 0 };
				LastProofSentAtSeconds = NowSeconds;
				if (bRefreshingProof)
				{
					bProofQueued = false;
					QueuedChallenge.Invalidate();
				}
				else
				{
					ClearPendingRequest();
				}
			}
			else
			{
				bProofQueued = false;
				QueuedChallenge.Invalidate();
			}
			return true;
		}

		EProofRetryResult BeginProofRetry(
			const uint64 ActiveWireSessionId,
			const double NowSeconds,
			FProofRetry& OutRetry)
		{
			OutRetry = FProofRetry{};
			if (!bSocketActive || AwaitingProof.RequestNonce == 0 ||
				AwaitingProof.SocketGeneration != SocketGeneration ||
				AwaitingProof.RequestNonce != ActiveWireSessionId ||
				bProofQueued ||
				NowSeconds - LastProofSentAtSeconds < ProofRetryIntervalSeconds)
			{
				return EProofRetryResult::None;
			}
			if (AwaitingProof.Attempt >= MaxProofRetries)
			{
				return EProofRetryResult::Exhausted;
			}
			LastProofSentAtSeconds = NowSeconds;
			OutRetry = AwaitingProof;
			OutRetry.Attempt = ++AwaitingProof.Attempt;
			return EProofRetryResult::Retry;
		}

		// The retry budget is a wall clock, but a local game-thread stall makes the peer's liveness
		// unobservable without meaning the peer is gone. The caller pauses the budget while stalled
		// (see FTsRepCache::ClientGameThreadHeartbeatSeconds) and restarts it afterwards, so the
		// handshake gets a full fresh budget instead of resuming one attempt short of Exhausted.
		void ResetProofAttempts()
		{
			AwaitingProof.Attempt = 0;
			// Allow the next tick to send immediately rather than waiting out the retry interval.
			LastProofSentAtSeconds = 0.0;
		}

		uint32 GetProofAttempt() const { return AwaitingProof.Attempt; }

		bool ConfirmProof(const uint64 ActiveWireSessionId, const uint64 InSocketGeneration)
		{
			if (!bSocketActive || AwaitingProof.RequestNonce == 0 ||
				AwaitingProof.RequestNonce != ActiveWireSessionId ||
				AwaitingProof.SocketGeneration != InSocketGeneration ||
				InSocketGeneration != SocketGeneration)
			{
				return false;
			}
			AwaitingProof = FProofRetry{};
			LastProofSentAtSeconds = 0.0;
			bProofQueued = false;
			QueuedChallenge.Invalidate();
			return true;
		}

		bool HasUnconfirmedProof() const { return AwaitingProof.RequestNonce != 0; }

		bool HasBootstrapSecret() const { return BootstrapSecret.IsValid(); }
		bool IsSocketActive() const { return bSocketActive; }
		uint64 GetSocketGeneration() const { return SocketGeneration; }

	private:
		void ClearPendingRequest()
		{
			PendingRequestNonce = 0;
			PendingRequestSocketGeneration = 0;
			bProofQueued = false;
			QueuedChallenge.Invalidate();
		}

		void ClearHandshake()
		{
			ClearPendingRequest();
			AwaitingProof = FProofRetry{};
			LastProofSentAtSeconds = 0.0;
		}

		FGuid BootstrapSecret;
		uint64 SocketGeneration = 0;
		uint64 PendingRequestNonce = 0;
		uint64 PendingRequestSocketGeneration = 0;
		FGuid QueuedChallenge;
		bool bSocketActive = false;
		bool bProofQueued = false;
		FProofRetry AwaitingProof;
		double LastProofSentAtSeconds = 0.0;
	};
}
