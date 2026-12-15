// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "TsRepEndpoint.h"

namespace TsRepHandshakeAdmission
{
	static constexpr int32 DefaultMaxOutstanding = 128;
	// Stress clients commonly share one agent/NAT IPv4. Keep half the global window available to
	// one source while reserving the other half for unrelated sources. The per-source key is the
	// endpoint *address* (port excluded), so a client cannot escape the limit by varying its port.
	static constexpr int32 DefaultMaxOutstandingPerSource = 64;
	static constexpr double DefaultStaleAttemptSeconds = 30.0;

	enum class EResult : uint8
	{
		Admitted,
		Duplicate,
		PerSourceLimit,
		GlobalLimit,
		InvalidPrimarySession,
	};

	struct FAttempt
	{
		FTsRepEndpointKey SourceAddress;      // family + address bytes + scope, port ignored
		FTsRepEndpointKey RequestedEndpoint;  // the full DS-observed source endpoint
		uint64 RequestNonce = 0;
		double ExpiresAtSeconds = 0.0;
		double ChallengeExpiresAtSeconds = 0.0;
		uint64 Generation = 0;
		uint64 PrimarySessionToken = 0;
		FGuid Challenge;
		bool bActive = false;
		bool bChallengeSent = false;
		uint64 ClientFeatureBits = 0;
	};

	// Immutable identity for one admitted endpoint-validation attempt. Every delayed callback must
	// carry this complete tuple so it cannot accidentally act on a newer attempt that reused the
	// same player id, endpoint, or generation-independent state.
	struct FHandle
	{
		uint64 ClientKey = 0;
		// The full endpoint key, not a packed IPv4 integer: an IPv6 source must be representable.
		FTsRepEndpointKey SourceEndpoint;
		uint64 RequestNonce = 0;
		uint64 Generation = 0;
		uint64 PrimarySessionToken = 0;

		bool IsValid() const
		{
			return ClientKey != 0 && SourceEndpoint.IsValid(/*bAllowLoopback=*/true) &&
				RequestNonce != 0 && Generation != 0 && PrimarySessionToken != 0;
		}
	};

	// Copy-only state returned for an exact retry of an existing admission. A delayed resend must
	// carry both the complete handle and the exact challenge snapshot: the handle invalidates the
	// retry when the tuple is replaced, while the challenge fields invalidate it after proof is
	// consumed or the original proof window expires. Bound-but-unsent challenges are deliberately
	// not exposed for resend.
	struct FRetryState
	{
		FHandle Handle;
		FGuid Challenge;
		double ChallengeExpiresAtSeconds = 0.0;

		bool HasResendableChallenge(const double NowSeconds) const
		{
			return Handle.IsValid() && Challenge.IsValid() &&
				ChallengeExpiresAtSeconds > NowSeconds;
		}
	};

	// Pure bounded state machine. Callers provide time and synchronization so admission behavior can
	// be tested without sockets, task graph state, or a world. A generation prevents an old async
	// completion from releasing a newer retry, while the primary-session token lets a reconnect
	// replace all pending work associated with the same endpoint-derived client identity.
	class FState
	{
	public:
		EResult TryAdmit(
			const uint64 ClientKey,
			const FTsRepEndpointKey& SourceAddress,
			const FTsRepEndpointKey& RequestedEndpoint,
			const uint64 PrimarySessionToken,
			const uint64 RequestNonce,
			const double NowSeconds,
			const double LifetimeSeconds,
			const int32 MaxOutstanding,
			const int32 MaxOutstandingPerSource,
			uint64& OutGeneration,
			int32* OutExpiredCount = nullptr,
			FRetryState* OutRetryState = nullptr)
		{
			OutGeneration = 0;
			if (OutRetryState)
			{
				*OutRetryState = {};
			}
			const int32 ExpiredCount = Expire(NowSeconds);
			if (OutExpiredCount)
			{
				*OutExpiredCount = ExpiredCount;
			}

			if (!RequestedEndpoint.IsValid(/*bAllowLoopback=*/true) ||
				PrimarySessionToken == 0 || RequestNonce == 0)
			{
				return EResult::InvalidPrimarySession;
			}

			if (const FAttempt* ExistingAttempt = Attempts.Find(ClientKey))
			{
				const bool bExactRetry =
					ExistingAttempt->RequestedEndpoint == RequestedEndpoint &&
					ExistingAttempt->RequestNonce == RequestNonce &&
					ExistingAttempt->PrimarySessionToken == PrimarySessionToken;
				if (bExactRetry)
				{
					if (OutRetryState)
					{
						OutRetryState->Handle = {
							ClientKey,
							ExistingAttempt->RequestedEndpoint,
							ExistingAttempt->RequestNonce,
							ExistingAttempt->Generation,
							ExistingAttempt->PrimarySessionToken};
						if (ExistingAttempt->bChallengeSent &&
							ExistingAttempt->Challenge.IsValid())
						{
							OutRetryState->Challenge = ExistingAttempt->Challenge;
							OutRetryState->ChallengeExpiresAtSeconds =
								ExistingAttempt->ChallengeExpiresAtSeconds;
						}
					}
					return EResult::Duplicate;
				}

				// An authenticated rebind or reconnect may reuse the endpoint-derived client key while
				// async work from the prior tuple is still pending. Invalidate that work before
				// applying the limits to the replacement. Even if the new source is currently capped,
				// the old attempt must not remain eligible to execute callbacks for the new tuple.
				const FTsRepEndpointKey ExistingSourceAddress = ExistingAttempt->SourceAddress;
				const bool bExistingAttemptActive = ExistingAttempt->bActive;
				Attempts.Remove(ClientKey);
				DecrementSource(ExistingSourceAddress);
				if (bExistingAttemptActive)
				{
					ActiveCount = FMath::Max(ActiveCount - 1, 0);
				}
			}
			if (MaxOutstanding <= 0 || Attempts.Num() >= MaxOutstanding)
			{
				return EResult::GlobalLimit;
			}

			const int32 SourceCount = OutstandingBySource.FindRef(SourceAddress);
			if (MaxOutstandingPerSource <= 0 || SourceCount >= MaxOutstandingPerSource)
			{
				return EResult::PerSourceLimit;
			}

			++NextGeneration;
			if (NextGeneration == 0)
			{
				++NextGeneration;
			}
			OutGeneration = NextGeneration;
			FAttempt Attempt;
			Attempt.SourceAddress = SourceAddress;
			Attempt.RequestedEndpoint = RequestedEndpoint;
			Attempt.RequestNonce = RequestNonce;
			Attempt.ExpiresAtSeconds = NowSeconds + FMath::Max(0.0, LifetimeSeconds);
			Attempt.Generation = OutGeneration;
			Attempt.PrimarySessionToken = PrimarySessionToken;
			Attempt.bActive = true;
			Attempts.Add(ClientKey, Attempt);
			OutstandingBySource.FindOrAdd(SourceAddress) = SourceCount + 1;
			++ActiveCount;
			return EResult::Admitted;
		}

		bool Release(
			const FHandle& Handle,
			const double NowSeconds,
			const double CooldownSeconds)
		{
			FAttempt* Attempt = Attempts.Find(Handle.ClientKey);
			if (!Attempt || !Matches(*Attempt, Handle))
			{
				return false;
			}
			if (Attempt->bActive)
			{
				Attempt->bActive = false;
				ActiveCount = FMath::Max(ActiveCount - 1, 0);
			}
			// Retain a bounded cooldown slot after completion. This closes the gap between a fast
			// condition-task completion and the Main-thread CreateClientSocket command drain, and
			// rate-limits a known client repeatedly replaying Msg_Port.
			const double CooldownExpiresAtSeconds =
				NowSeconds + FMath::Max(0.0, CooldownSeconds);
			Attempt->ExpiresAtSeconds = Attempt->bChallengeSent
				? FMath::Max(CooldownExpiresAtSeconds, Attempt->ChallengeExpiresAtSeconds)
				: CooldownExpiresAtSeconds;
			return true;
		}

		int32 Expire(const double NowSeconds)
		{
			int32 ExpiredCount = 0;
			for (auto It = Attempts.CreateIterator(); It; ++It)
			{
				if (It.Value().ExpiresAtSeconds <= NowSeconds)
				{
					const FTsRepEndpointKey SourceAddress = It.Value().SourceAddress;
					if (It.Value().bActive)
					{
						ActiveCount = FMath::Max(ActiveCount - 1, 0);
					}
					It.RemoveCurrent();
					DecrementSource(SourceAddress);
					++ExpiredCount;
				}
			}
			return ExpiredCount;
		}

		bool IsCurrent(const FHandle& Handle) const
		{
			const FAttempt* Attempt = Attempts.Find(Handle.ClientKey);
			return Attempt && Matches(*Attempt, Handle);
		}

		bool IsActive(const FHandle& Handle) const
		{
			const FAttempt* Attempt = Attempts.Find(Handle.ClientKey);
			return Attempt && Matches(*Attempt, Handle) && Attempt->bActive;
		}

		// The caller must hold this state's synchronization across this check and the resend effect.
		// Unlike IsActive, this intentionally accepts a completed admission retained for its proof
		// window, while still rejecting replacement, consumption, and expiry.
		bool CanResendChallenge(
			const FRetryState& RetryState,
			const double NowSeconds) const
		{
			if (!RetryState.HasResendableChallenge(NowSeconds))
			{
				return false;
			}
			const FAttempt* Attempt = Attempts.Find(RetryState.Handle.ClientKey);
			return Attempt && Matches(*Attempt, RetryState.Handle) &&
				Attempt->bChallengeSent && Attempt->Challenge == RetryState.Challenge &&
				Attempt->ChallengeExpiresAtSeconds == RetryState.ChallengeExpiresAtSeconds &&
				Attempt->ChallengeExpiresAtSeconds > NowSeconds;
		}

		// A resend is a fresh delivery opportunity. Extend the proof lease only after the
		// caller has successfully sent the exact same challenge, so a client stalled in
		// level streaming can still prove the endpoint when its queued frame is drained.
		bool RefreshChallengeLease(
			const FRetryState& RetryState,
			const double NowSeconds,
			const double LifetimeSeconds)
		{
			if (!RetryState.HasResendableChallenge(NowSeconds))
			{
				return false;
			}
			FAttempt* Attempt = Attempts.Find(RetryState.Handle.ClientKey);
			if (!Attempt || !Matches(*Attempt, RetryState.Handle) || !Attempt->bChallengeSent ||
				Attempt->Challenge != RetryState.Challenge ||
				Attempt->ChallengeExpiresAtSeconds != RetryState.ChallengeExpiresAtSeconds)
			{
				return false;
			}
			const double NewExpiry = NowSeconds + FMath::Max(0.0, LifetimeSeconds);
			Attempt->ChallengeExpiresAtSeconds = NewExpiry;
			Attempt->ExpiresAtSeconds = FMath::Max(Attempt->ExpiresAtSeconds, NewExpiry);
			return true;
		}

		bool BindChallenge(
			const FHandle& Handle,
			const FGuid& Challenge,
			const uint64 ClientFeatureBits = 0)
		{
			FAttempt* Attempt = Attempts.Find(Handle.ClientKey);
			if (!Attempt || !Matches(*Attempt, Handle) || !Attempt->bActive ||
				!Challenge.IsValid())
			{
				return false;
			}
			Attempt->Challenge = Challenge;
			Attempt->ClientFeatureBits = ClientFeatureBits;
			Attempt->ChallengeExpiresAtSeconds = 0.0;
			Attempt->bChallengeSent = false;
			return true;
		}

		bool MarkChallengeSent(
			const FHandle& Handle,
			const FGuid& Challenge,
			const double NowSeconds,
			const double LifetimeSeconds)
		{
			FAttempt* Attempt = Attempts.Find(Handle.ClientKey);
			if (!Attempt || !Matches(*Attempt, Handle) || !Attempt->bActive ||
				Attempt->Challenge != Challenge)
			{
				return false;
			}
			Attempt->ChallengeExpiresAtSeconds =
				NowSeconds + FMath::Max(0.0, LifetimeSeconds);
			Attempt->ExpiresAtSeconds = FMath::Max(
				Attempt->ExpiresAtSeconds, Attempt->ChallengeExpiresAtSeconds);
			Attempt->bChallengeSent = true;
			return true;
		}

		bool HasPendingChallenge(
			const uint64 ClientKey,
			const FTsRepEndpointKey& SourceEndpoint,
			const uint64 PrimarySessionToken,
			const double NowSeconds) const
		{
			const FAttempt* Attempt = Attempts.Find(ClientKey);
			return Attempt && Attempt->bChallengeSent && Attempt->Challenge.IsValid() &&
				Attempt->RequestedEndpoint == SourceEndpoint &&
				Attempt->RequestNonce != 0 && PrimarySessionToken != 0 &&
				Attempt->PrimarySessionToken == PrimarySessionToken &&
				Attempt->ChallengeExpiresAtSeconds > NowSeconds;
		}

		bool GetRequestNonce(
			const FHandle& Handle,
			uint64& OutRequestNonce) const
		{
			OutRequestNonce = 0;
			const FAttempt* Attempt = Attempts.Find(Handle.ClientKey);
			if (!Attempt || !Matches(*Attempt, Handle) || !Attempt->bActive)
			{
				return false;
			}
			OutRequestNonce = Attempt->RequestNonce;
			return OutRequestNonce != 0;
		}

		bool ConsumeChallenge(
			const uint64 ClientKey,
			const FTsRepEndpointKey& SourceEndpoint,
			const uint64 PrimarySessionToken,
			const uint64 ReceivedWireSessionId,
			const FGuid& Challenge,
			const double NowSeconds,
			FHandle& OutHandle,
			uint64* OutClientFeatureBits = nullptr)
		{
			OutHandle = {};
			if (OutClientFeatureBits) *OutClientFeatureBits = 0;
			FAttempt* Attempt = Attempts.Find(ClientKey);
			if (!Attempt || !Attempt->bChallengeSent || !Challenge.IsValid() ||
				Attempt->RequestedEndpoint != SourceEndpoint ||
				Attempt->ChallengeExpiresAtSeconds <= NowSeconds ||
				Attempt->Challenge != Challenge || Attempt->RequestNonce == 0 ||
				Attempt->RequestNonce != ReceivedWireSessionId ||
				PrimarySessionToken == 0 ||
				Attempt->PrimarySessionToken != PrimarySessionToken)
			{
				return false;
			}
			OutHandle = {
				ClientKey,
				Attempt->RequestedEndpoint,
				Attempt->RequestNonce,
				Attempt->Generation,
				Attempt->PrimarySessionToken};
			if (OutClientFeatureBits) *OutClientFeatureBits = Attempt->ClientFeatureBits;
			Attempt->Challenge.Invalidate();
			Attempt->ChallengeExpiresAtSeconds = 0.0;
			Attempt->bChallengeSent = false;
			return true;
		}

		int32 Num() const { return Attempts.Num(); }
		int32 NumActive() const { return ActiveCount; }
		int32 NumForSource(const FTsRepEndpointKey& SourceAddress) const
		{
			return OutstandingBySource.FindRef(SourceAddress);
		}

		void Reset()
		{
			Attempts.Reset();
			OutstandingBySource.Reset();
			ActiveCount = 0;
		}

	private:
		static bool Matches(const FAttempt& Attempt, const FHandle& Handle)
		{
			return Handle.IsValid() &&
				Attempt.RequestedEndpoint == Handle.SourceEndpoint &&
				Attempt.RequestNonce == Handle.RequestNonce &&
				Attempt.Generation == Handle.Generation &&
				Attempt.PrimarySessionToken == Handle.PrimarySessionToken;
		}

		void DecrementSource(const FTsRepEndpointKey& SourceAddress)
		{
			int32* SourceCount = OutstandingBySource.Find(SourceAddress);
			if (!SourceCount)
			{
				return;
			}
			if (*SourceCount <= 1)
			{
				OutstandingBySource.Remove(SourceAddress);
			}
			else
			{
				--*SourceCount;
			}
		}

		TMap<uint64, FAttempt> Attempts;
		// Keyed by the endpoint *address* (port excluded), so the per-source limit counts hosts
		// rather than sockets and works for IPv6 as well as IPv4.
		TMap<FTsRepEndpointKey, int32> OutstandingBySource;
		uint64 NextGeneration = 0;
		int32 ActiveCount = 0;
	};

	// The caller must hold the synchronization that protects State for the complete call. Keeping
	// the check and effect adjacent makes it difficult for async callbacks to accidentally validate
	// a generation and then perform their side effect after a successor has been admitted or the
	// same attempt has already completed.
	template <typename EffectType>
	bool TryExecuteCurrent(
		const FState& State,
		const FHandle& Handle,
		EffectType&& Effect)
	{
		if (!State.IsActive(Handle))
		{
			return false;
		}
		Forward<EffectType>(Effect)();
		return true;
	}

	// The caller must hold the synchronization that protects State for the complete call, just as
	// for TryExecuteCurrent. This variant is for an exact Msg_Port retry after the original
	// validation task has released its active-work lease but its one-time proof remains pending.
	template <typename EffectType>
	bool TryExecuteChallengeRetry(
		const FState& State,
		const FRetryState& RetryState,
		const double NowSeconds,
		EffectType&& Effect)
	{
		if (!State.CanResendChallenge(RetryState, NowSeconds))
		{
			return false;
		}
		Forward<EffectType>(Effect)();
		return true;
	}
}
