// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"

// Resolves the engine's skipped-connection pending-update predicate without
// probing every (connection, consider-list actor) pair. The candidate map
// contains only actors that are not already pending. For each skipped
// connection we join it with that connection's existing actor channels and
// remove candidates as soon as one stale channel proves they need another
// update.
//
// Kept as a generic helper so the production join can be equivalence-tested
// without constructing UActors, UNetConnections, or UActorChannels.
namespace TsRepPendingUpdateJoin
{
struct FJoinStats
{
	int32 ChannelEntriesVisited = 0;
	int32 CandidateEntriesProbed = 0;
	int32 ChannelMatches = 0;
	int32 ResolvedCandidates = 0;
};

template <typename CandidateMapType,
          typename CandidateRangeType,
          typename IsUnresolvedPredicate,
          typename GetKeyFunction>
void BuildUnresolved(CandidateMapType& OutUnresolvedCandidates,
                     const CandidateRangeType& Candidates,
                     IsUnresolvedPredicate&& IsUnresolved,
                     GetKeyFunction&& GetKey)
{
	OutUnresolvedCandidates.Reserve(Candidates.Num());
	for (auto Candidate : Candidates)
	{
		if (IsUnresolved(Candidate))
		{
			OutUnresolvedCandidates.Add(GetKey(Candidate), Candidate);
		}
	}
}

// The production path instantiates bCollectStats=false whenever Unreal Stats is not actively
// collecting. Keeping this a compile-time policy is important: the join runs once per skipped
// connection and its inner loop can visit thousands of entries, so even unconditional integer
// increments materially reduce the benefit of replacing the Cartesian scan. Tests use the
// default, instrumented specialization.
template <bool bCollectStats = true,
          typename CandidateMapType,
          typename ChannelMapType,
          typename IsStalePredicate,
          typename MarkPendingFunction>
FJoinStats Resolve(CandidateMapType& UnresolvedCandidates,
                   const ChannelMapType& ActorChannels,
                   IsStalePredicate&& IsStale,
                   MarkPendingFunction&& MarkPending)
{
	FJoinStats Stats;
	if (UnresolvedCandidates.IsEmpty() || ActorChannels.IsEmpty())
	{
		return Stats;
	}

	// Probe the smaller side. Loaded connections normally have hundreds of actor
	// channels while the global consider list can contain thousands; the opposite
	// is possible during startup.
	if (ActorChannels.Num() <= UnresolvedCandidates.Num())
	{
		for (const auto& ChannelPair : ActorChannels)
		{
			if constexpr (bCollectStats)
			{
				++Stats.ChannelEntriesVisited;
			}
			auto* Candidate = UnresolvedCandidates.Find(ChannelPair.Key);
			if (!Candidate)
			{
				continue;
			}
			if constexpr (bCollectStats)
			{
				++Stats.ChannelMatches;
			}
			if (IsStale(*Candidate, ChannelPair.Value))
			{
				MarkPending(*Candidate);
				UnresolvedCandidates.Remove(ChannelPair.Key);
				if constexpr (bCollectStats)
				{
					++Stats.ResolvedCandidates;
				}
			}
		}
	}
	else
	{
		for (auto CandidateIt = UnresolvedCandidates.CreateIterator(); CandidateIt; ++CandidateIt)
		{
			if constexpr (bCollectStats)
			{
				++Stats.CandidateEntriesProbed;
			}
			const auto* Channel = ActorChannels.Find(CandidateIt.Key());
			if (!Channel)
			{
				continue;
			}
			if constexpr (bCollectStats)
			{
				++Stats.ChannelMatches;
			}
			if (IsStale(CandidateIt.Value(), *Channel))
			{
				MarkPending(CandidateIt.Value());
				CandidateIt.RemoveCurrent();
				if constexpr (bCollectStats)
				{
					++Stats.ResolvedCandidates;
				}
			}
		}
	}

	return Stats;
}
} // namespace TsRepPendingUpdateJoin
