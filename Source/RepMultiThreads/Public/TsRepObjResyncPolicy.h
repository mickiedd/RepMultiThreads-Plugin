// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"

namespace TsRepObjResyncPolicy
{
	// Atomic server cvar snapshot: remote overrides are not negotiated on the wire.
	double ServerIntervalSeconds();
	inline double ClientIntervalSeconds(double Client, double Server)
	{
		return FMath::Max(FMath::Max(0.1, Client), FMath::Max(0.1, Server) + 0.5);
	}
	inline double BackoffSeconds(double Interval, double Cap, int32 Completed)
	{
		// Never let a configured cap undercut the minimum admission/retry interval.
		Cap = FMath::Max(Interval, Cap);
		double Delay = Interval;
		for (int32 Step = 1; Step < Completed && Delay < Cap; ++Step)
			Delay = FMath::Min(Cap, Delay * 2.0);
		return Delay;
	}
}
