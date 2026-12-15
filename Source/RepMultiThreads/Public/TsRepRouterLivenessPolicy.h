// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

// Keep the heartbeat eviction policy independent from the router transport so it
// can be covered by a small automation test.  A heartbeat pass that resumes
// after this interval cannot distinguish a paused router from a lost slave.
namespace TsRepRouterLivenessPolicy
{
	inline double GetEffectiveToleranceSeconds(const double ActiveToleranceSeconds)
	{
		return ActiveToleranceSeconds > 0.0 ? ActiveToleranceSeconds : 0.1;
	}

	inline bool ShouldDeferDeadSlaveSweep(
		const double LastSweepSeconds,
		const double CurrentSeconds,
		const double ActiveToleranceSeconds)
	{
		if (LastSweepSeconds <= 0.0 || CurrentSeconds <= LastSweepSeconds)
		{
			return false;
		}

		// Preserve a usable guard even if an operator temporarily sets the
		// heartbeat tolerance to zero or a negative value.
		const double EffectiveToleranceSeconds = GetEffectiveToleranceSeconds(ActiveToleranceSeconds);
		return CurrentSeconds - LastSweepSeconds > EffectiveToleranceSeconds;
	}

	// Owned by the Lord router thread. Only received slave traffic may rearm
	// grace; a local stall must never masquerade as a received heartbeat.
	class FSlaveLiveness
	{
	public:
		void RecordActivity(const double CurrentSeconds)
		{
			LastActivitySeconds = CurrentSeconds;
			bHasActivity = true;
			bStallGraceUsed = false;
			StallGraceUntilSeconds = 0.0;
		}

		bool TryGrantStallGrace(const double CurrentSeconds, const double ActiveToleranceSeconds)
		{
			if (!bHasActivity || bStallGraceUsed || IsAlive(CurrentSeconds, ActiveToleranceSeconds))
			{
				return false;
			}
			bStallGraceUsed = true;
			StallGraceUntilSeconds = CurrentSeconds + GetEffectiveToleranceSeconds(ActiveToleranceSeconds);
			return true;
		}

		bool IsAlive(const double CurrentSeconds, const double ActiveToleranceSeconds) const
		{
			return !bHasActivity
				|| CurrentSeconds - LastActivitySeconds <= GetEffectiveToleranceSeconds(ActiveToleranceSeconds)
				|| (bStallGraceUsed && CurrentSeconds <= StallGraceUntilSeconds);
		}

	private:
		double LastActivitySeconds = 0.0;
		double StallGraceUntilSeconds = 0.0;
		bool bHasActivity = false;
		bool bStallGraceUsed = false;
	};
}
