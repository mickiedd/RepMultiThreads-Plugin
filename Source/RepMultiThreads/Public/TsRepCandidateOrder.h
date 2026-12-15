// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"

// Candidate ordering for the ObjPlayer property tick (FTsRepRunnable::ServerTickObjPlayerTsRepArchive).
//
// Why this is a header rather than inline in the tick: the per-connection time budget can cut the
// object loop short, so the ORDER objects are visited in decides what a budget-starved player
// actually receives. That makes it a correctness decision, not an implementation detail -- extracted
// here so the automation tests exercise the same code production runs.
//
// The contract:
//   - Objects the player OWNS sort first, unconditionally. A player's own pawn must never be the
//     update that gets dropped.
//   - Everything else sorts nearest-first, so if the budget expires the objects that were cut are
//     the ones furthest away (and therefore least noticeable).
//   - The key is distance SQUARED, not distance. Squared ordering is identical (both values are
//     non-negative and sqrt is monotonic) and saves a sqrt per object -- this runs on every
//     (player, object) candidate pair, ~20k times per tick per tier thread.
//   - The key is stored INLINE on the candidate. The previous implementation kept priorities in a
//     side TMap and the sort comparator did two map lookups per comparison, i.e. O(n log n) hash
//     probes purely to order the list.
namespace TsRepCandidateOrder
{
	// Priority assigned to objects the player owns. Negative so it sorts ahead of every real squared
	// distance, all of which are >= 0.
	static constexpr float OwnedSortKey = -1.0f;

	// Computes the sort key for one (player, object) candidate.
	//
	// bIsOwner            - the object's OwnerPlayerUniqueId equals the querying player.
	// InDistanceSquared   - squared distance player<->object (with the object's location already
	//                       resolved, including any fall back to the parent's location).
	FORCEINLINE float MakeSortKey(const bool bIsOwner, const double InDistanceSquared)
	{
		return bIsOwner ? OwnedSortKey : (float)FMath::Max(0.0, InDistanceSquared);
	}

	// True when A must be visited before B. Kept as a named predicate so production and tests cannot
	// drift apart on the comparator itself.
	FORCEINLINE bool ShouldVisitFirst(const float SortKeyA, const float SortKeyB)
	{
		return SortKeyA < SortKeyB;
	}
}
