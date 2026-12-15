// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"

struct FTsRepSharedBudgetAllocation
{
	float RemainingSeconds = 0.0f;
	float FairShareSeconds = 0.0f;
	float AssignedSeconds = 0.0f;
	bool bPoolExhausted = true;
};

namespace TsRepTimeBudget
{
	// A recipient can be visited once per multicast object, interleaved with
	// other recipients. Its allowance covers only its own visits.
	struct FPlayerWorkBudget
	{
		double RemainingSeconds = 0.0;

		void Charge(const double Start, const double End)
		{
			RemainingSeconds -= FMath::Max(0.0, End - Start);
		}

		double SliceSeconds(const double Start, const double OverallDeadline) const
		{
			return FMath::Min(RemainingSeconds, OverallDeadline - Start);
		}
	};

	FORCEINLINE FTsRepSharedBudgetAllocation CalculateSharedFairAllocation(
		const float OverallBudgetSeconds,
		const double ElapsedSeconds,
		const int32 RemainingPlayers,
		const float PerConnectionCapSeconds)
	{
		FTsRepSharedBudgetAllocation Result;
		const float SafeOverallBudget = FMath::Max(0.0f, OverallBudgetSeconds);
		const float SafeElapsed = static_cast<float>(FMath::Max(0.0, ElapsedSeconds));
		Result.RemainingSeconds = FMath::Max(0.0f, SafeOverallBudget - SafeElapsed);
		Result.bPoolExhausted = Result.RemainingSeconds <= 0.0f || RemainingPlayers <= 0;
		if (Result.bPoolExhausted)
		{
			return Result;
		}

		Result.FairShareSeconds = Result.RemainingSeconds / RemainingPlayers;
		Result.AssignedSeconds = FMath::Min(
			Result.RemainingSeconds,
			FMath::Min(FMath::Max(0.0f, PerConnectionCapSeconds), Result.FairShareSeconds));
		Result.bPoolExhausted = Result.AssignedSeconds <= 0.0f;
		return Result;
	}
}
