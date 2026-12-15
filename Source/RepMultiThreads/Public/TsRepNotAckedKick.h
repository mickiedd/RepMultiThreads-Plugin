// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"

// Send-direction incompatible-server kick decision logic, extracted so it can be unit-tested without a
// socket-owning UGameNetDriver. See UGameNetDriver::TickReliable for the production call site.
//
// A Msg_NetGUIDNotAck give-up means one client reliable bunch went unacked for the whole retry window.
// A give-up ALONE proves nothing: the retry tasks for every relevant actor are armed at roughly the same
// moment (the post-travel spawn burst), so they all expire in the SAME Task::Tick. A raw "consecutive
// give-ups" counter therefore reaches any threshold within a few milliseconds of the first expiry, which
// is how a healthy server got misdiagnosed as incompatible (181 give-ups inside a 25ms window tripped a
// threshold of 80 while the DS was answering every heartbeat at 17ms RTT).
//
// So the counter is deliberately made a clock rather than a tally:
//   * at most ONE give-up counts per SampleWindowSeconds — a whole batch is one sample;
//   * the kick additionally requires the no-ack streak to have lasted MinStreakSeconds of wall clock.
// Together these mean the threshold can only be reached by a genuinely sustained inability to talk to the
// server, never by a burst. Any observed ack resets the streak.
//
// Two situations are excluded outright, because the client — not the server — is the reason nothing acks:
//   * the post-travel window, where actors are still spawning and obj-data cannot apply until BeginPlay;
//   * active async loading, where the awaited actor spawn may still be in flight.
namespace TsRepNotAckedKick
{
	struct FConfig
	{
		// Give-up samples with no intervening ack required before the kick (tsrep.NotAckedKickThreshold).
		// 0 disables the kick entirely.
		int32 Threshold = 20;
		// Min seconds of zero ack activity on the local player's own actors before a give-up counts at all
		// (tsrep.NotAckedKickStallSeconds). 0 = always count.
		float StallSeconds = 5.0f;
		// Max distance (meters) from the local player at which a give-up counts (tsrep.NotAckedKickMaxDistance).
		// 0 = count every actor regardless of distance.
		float MaxDistanceMeters = 500.0f;
		// Min seconds between two counted samples (tsrep.NotAckedKickSampleWindowSeconds). Collapses a batch
		// of simultaneously-expiring retry tasks into one sample. 0 = count every give-up (burst-prone).
		float SampleWindowSeconds = 1.0f;
		// Min wall-clock seconds the streak must span before the kick may fire
		// (tsrep.NotAckedKickMinStreakSeconds). 0 = no duration requirement.
		float MinStreakSeconds = 30.0f;
	};

	struct FState
	{
		// Counted give-up samples in the current streak (NOT raw give-up events — see SampleWindowSeconds).
		uint32 SampleCount = 0;
		// FPlatformTime::Seconds() when the current streak's first sample was counted. 0 when idle.
		double StreakStartSeconds = 0.0;
		// FPlatformTime::Seconds() of the most recently counted sample. Drives the sample-window dedupe.
		double LastSampleSeconds = 0.0;

		void Reset()
		{
			SampleCount = 0;
			StreakStartSeconds = 0.0;
			LastSampleSeconds = 0.0;
		}
	};

	struct FInput
	{
		// Current clock (FPlatformTime::Seconds()).
		double NowSeconds = 0.0;
		// Clock of the last ack observed on the local player's own actors. 0 = none observed yet this
		// connection (the caller lazy-inits it on the first client TickFlush, giving a fresh connection a
		// grace period equal to StallSeconds).
		double LastAckSeconds = 0.0;
		// Distance from the local player's pawn to the actor whose bunch was given up on, in centimetres
		// (the unit UGameNetDriver::TickReliable already computes).
		double DistanceToSelfCm = 0.0;
		// True while the client cannot possibly apply obj-data yet: inside the post-travel grace window, or
		// the engine is still async-loading the assets a pending actor spawn is gated behind.
		bool bClientNotReady = false;
		// True once a kick has been queued for this session (one-shot guard). Suppresses further kicks but
		// still lets the streak bookkeeping run.
		bool bKickAlreadySent = false;
	};

	enum class EAction : uint8
	{
		// A recent ack proves the server is hearing us — streak reset.
		ResetRecentAck,
		// The client itself is not ready to apply data — streak reset (this give-up says nothing about the
		// server). This is the gate that the post-travel spawn storm trips.
		ResetClientNotReady,
		// Actor is beyond relevance range; the server legitimately stops acking it. Streak left untouched.
		IgnoreDistance,
		// Another give-up inside the current sample window — already represented by the previous sample.
		IgnoreSampleWindow,
		// Counted as a new sample; not yet enough to kick.
		Accumulate,
		// Counted, and both the sample threshold and the minimum streak duration are now satisfied.
		Kick,
	};

	// Evaluates one Msg_NetGUIDNotAck give-up against the streak state and mutates InOutState accordingly.
	// Pure apart from that mutation: no engine access, no clock reads (the caller supplies NowSeconds).
	FORCEINLINE EAction Evaluate(const FConfig& Config, const FInput& Input, FState& InOutState)
	{
		// 1. Recent ack activity on the local player's own actors — the server IS hearing us, so this give-up
		//    is for an actor it legitimately isn't acking (irrelevant / destroyed / distant).
		if (Config.StallSeconds > 0.0f &&
			Input.LastAckSeconds > 0.0 &&
			(Input.NowSeconds - Input.LastAckSeconds) < static_cast<double>(Config.StallSeconds))
		{
			InOutState.Reset();
			return EAction::ResetRecentAck;
		}

		// 2. The client cannot apply obj-data yet (post-travel spawn burst / async loading). Nothing acks
		//    because of us, not the server. Reset rather than merely skip: if the server really is
		//    incompatible, accumulation restarts as soon as the client is ready again.
		if (Input.bClientNotReady)
		{
			InOutState.Reset();
			return EAction::ResetClientNotReady;
		}

		// 3. Distance filter. The give-up itself is still recorded by the caller (GaveUpNotAckedGuids +
		//    Msg_NetGUIDNotAck); only the kick watchdog ignores it. The streak is left as-is so a far actor
		//    neither advances nor clears a stall in progress.
		if (Config.MaxDistanceMeters > 0.0f &&
			Input.DistanceToSelfCm > static_cast<double>(Config.MaxDistanceMeters) * 100.0)
		{
			return EAction::IgnoreDistance;
		}

		// 4. Sample-window dedupe. This is what makes a batch of simultaneously-expiring retry tasks count
		//    once instead of once per actor.
		if (Config.SampleWindowSeconds > 0.0f &&
			InOutState.SampleCount > 0 &&
			(Input.NowSeconds - InOutState.LastSampleSeconds) < static_cast<double>(Config.SampleWindowSeconds))
		{
			return EAction::IgnoreSampleWindow;
		}

		// 5. Count a new sample.
		if (InOutState.SampleCount == 0)
		{
			InOutState.StreakStartSeconds = Input.NowSeconds;
		}
		++InOutState.SampleCount;
		InOutState.LastSampleSeconds = Input.NowSeconds;

		// 6. Kick only when BOTH the sample count and the wall-clock duration say the stall is sustained.
		const bool bThresholdMet = Config.Threshold > 0 &&
			InOutState.SampleCount >= static_cast<uint32>(Config.Threshold);
		const bool bDurationMet = Config.MinStreakSeconds <= 0.0f ||
			(Input.NowSeconds - InOutState.StreakStartSeconds) >= static_cast<double>(Config.MinStreakSeconds);
		if (bThresholdMet && bDurationMet && !Input.bKickAlreadySent)
		{
			return EAction::Kick;
		}
		return EAction::Accumulate;
	}

	// Seconds the current streak has spanned, for logging. 0 when idle.
	FORCEINLINE double GetStreakSeconds(const FState& State, const double NowSeconds)
	{
		return State.StreakStartSeconds > 0.0 ? (NowSeconds - State.StreakStartSeconds) : 0.0;
	}
}
