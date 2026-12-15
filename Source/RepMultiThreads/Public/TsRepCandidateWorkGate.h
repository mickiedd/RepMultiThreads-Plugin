// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"

// A clean archive can be skipped only after relevancy is already established. A previously
// irrelevant object still has work to do: distance or parent relevancy may make it newly relevant,
// which requests a full-state resend even though no property is currently dirty. Replay clients are
// always relevant and IsRelevancyForCached has no newly-added side effect for them, so clean replay
// archives retain the fast path.
namespace TsRepCandidateWorkGate
{
	FORCEINLINE bool ShouldEvaluate(
		const bool bArchiveNeedsWork,
		const bool bHasEstablishedRelevancy,
		const bool bIsReplayClient)
	{
		return bArchiveNeedsWork || (!bHasEstablishedRelevancy && !bIsReplayClient);
	}
}
