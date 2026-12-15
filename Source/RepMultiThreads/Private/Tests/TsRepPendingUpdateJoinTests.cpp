// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "Misc/AutomationTest.h"
#include "TsRepPendingUpdateJoin.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace
{
struct FPendingCandidate
{
	double LastNetUpdateTimestamp = 0.0;
	bool bPending = false;
};

struct FTestChannel
{
	double LastUpdateTime = 0.0;
};

using FCandidateMap = TMap<int32, FPendingCandidate*>;
using FChannelMap = TMap<int32, FTestChannel>;

TsRepPendingUpdateJoin::FJoinStats ResolveOne(FCandidateMap& Candidates, const FChannelMap& Channels)
{
	return TsRepPendingUpdateJoin::Resolve(
	    Candidates,
	    Channels,
	    [](const FPendingCandidate* Candidate, const FTestChannel& Channel)
	    { return Channel.LastUpdateTime < Candidate->LastNetUpdateTimestamp; },
	    [](FPendingCandidate* Candidate) { Candidate->bPending = true; });
}
} // namespace

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepPendingUpdateJoin_SmallerSideAndEarlyResolution,
                                 "RepMultiThreads.PendingUpdateJoin.SmallerSideAndEarlyResolution",
                                 EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepPendingUpdateJoin_SmallerSideAndEarlyResolution::RunTest(const FString&)
{
	FPendingCandidate Candidate1{10.0, false};
	FPendingCandidate Candidate2{20.0, false};
	FPendingCandidate Candidate3{30.0, false};
	TArray<FPendingCandidate*> ConsideredCandidates{&Candidate1, &Candidate2, &Candidate3};
	FCandidateMap Candidates;
	Candidate3.bPending = true; // The serviced prefix saturates before the tail.
	TsRepPendingUpdateJoin::BuildUnresolved(
	    Candidates,
	    ConsideredCandidates,
	    [](const FPendingCandidate* Candidate) { return !Candidate->bPending; },
	    [&](const FPendingCandidate* Candidate) { return ConsideredCandidates.IndexOfByKey(Candidate) + 1; });
	TestFalse(TEXT("A candidate made pending by the serviced prefix is excluded "
	               "from the lazy snapshot"),
	          Candidates.Contains(3));
	Candidate3.bPending = false;
	Candidates.Add(3, &Candidate3);

	FChannelMap SmallChannelMap;
	SmallChannelMap.Add(2, FTestChannel{19.0});
	SmallChannelMap.Add(99, FTestChannel{0.0});
	const TsRepPendingUpdateJoin::FJoinStats ChannelSideStats = ResolveOne(Candidates, SmallChannelMap);
	TestEqual(TEXT("The smaller channel side is visited"), ChannelSideStats.ChannelEntriesVisited, 2);
	TestEqual(TEXT("The candidate side is not probed in the channel-side branch"),
	          ChannelSideStats.CandidateEntriesProbed,
	          0);
	TestTrue(TEXT("A stale matching channel marks the candidate pending"), Candidate2.bPending);
	TestFalse(TEXT("An unresolved candidate remains clear"), Candidate1.bPending);
	TestFalse(TEXT("A second unresolved candidate remains clear"), Candidate3.bPending);
	TestFalse(TEXT("A resolved candidate is removed from future joins"), Candidates.Contains(2));

	FChannelMap LargeChannelMap;
	LargeChannelMap.Add(1, FTestChannel{10.0});
	LargeChannelMap.Add(4, FTestChannel{0.0});
	LargeChannelMap.Add(5, FTestChannel{0.0});
	LargeChannelMap.Add(6, FTestChannel{0.0});
	const TsRepPendingUpdateJoin::FJoinStats CandidateSideStats = ResolveOne(Candidates, LargeChannelMap);
	TestEqual(TEXT("The smaller candidate side is probed"), CandidateSideStats.CandidateEntriesProbed, 2);
	TestEqual(TEXT("An up-to-date channel does not resolve a candidate"), CandidateSideStats.ResolvedCandidates, 0);

	FChannelMap LaterStaleChannel;
	LaterStaleChannel.Add(1, FTestChannel{9.0});
	ResolveOne(Candidates, LaterStaleChannel);
	TestTrue(TEXT("A stale channel on a later skipped connection still resolves "
	              "the actor"),
	         Candidate1.bPending);
	TestFalse(TEXT("An actor with no skipped channel is never falsely marked"), Candidate3.bPending);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepPendingUpdateJoin_EquivalentToCartesianPredicate,
                                 "RepMultiThreads.PendingUpdateJoin.EquivalentToCartesianPredicate",
                                 EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepPendingUpdateJoin_EquivalentToCartesianPredicate::RunTest(const FString&)
{
	constexpr int32 CandidateCount = 64;
	constexpr int32 ConnectionCount = 11;
	TArray<FPendingCandidate> ActualCandidates;
	TArray<bool> ExpectedPending;
	ActualCandidates.Reserve(CandidateCount);
	ExpectedPending.Reserve(CandidateCount);
	for (int32 CandidateIndex = 0; CandidateIndex < CandidateCount; ++CandidateIndex)
	{
		const bool bInitiallyPending = CandidateIndex % 13 == 0;
		ActualCandidates.Add({100.0 + CandidateIndex, bInitiallyPending});
		ExpectedPending.Add(bInitiallyPending);
	}

	TArray<FChannelMap> SkippedConnectionChannels;
	SkippedConnectionChannels.SetNum(ConnectionCount);
	for (int32 ConnectionIndex = 0; ConnectionIndex < ConnectionCount; ++ConnectionIndex)
	{
		FChannelMap& Channels = SkippedConnectionChannels[ConnectionIndex];
		for (int32 CandidateIndex = 0; CandidateIndex < CandidateCount; ++CandidateIndex)
		{
			if ((CandidateIndex * 7 + ConnectionIndex * 5) % 9 != 0)
			{
				continue;
			}
			const double ChannelTime = 92.0 + CandidateIndex + (ConnectionIndex % 4) * 4.0;
			Channels.Add(CandidateIndex, FTestChannel{ChannelTime});
			if (!ExpectedPending[CandidateIndex] &&
			    ChannelTime < ActualCandidates[CandidateIndex].LastNetUpdateTimestamp)
			{
				ExpectedPending[CandidateIndex] = true;
			}
		}
	}

	FCandidateMap Unresolved;
	for (int32 CandidateIndex = 0; CandidateIndex < CandidateCount; ++CandidateIndex)
	{
		if (!ActualCandidates[CandidateIndex].bPending)
		{
			Unresolved.Add(CandidateIndex, &ActualCandidates[CandidateIndex]);
		}
	}
	for (const FChannelMap& Channels : SkippedConnectionChannels)
	{
		ResolveOne(Unresolved, Channels);
	}

	for (int32 CandidateIndex = 0; CandidateIndex < CandidateCount; ++CandidateIndex)
	{
		TestEqual(FString::Printf(TEXT("Candidate %d matches the original Cartesian predicate"), CandidateIndex),
		          ActualCandidates[CandidateIndex].bPending,
		          ExpectedPending[CandidateIndex]);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepPendingUpdateJoin_StatsFreeSpecialization,
	"RepMultiThreads.PendingUpdateJoin.StatsFreeSpecialization",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepPendingUpdateJoin_StatsFreeSpecialization::RunTest(const FString&)
{
	FPendingCandidate Candidate{20.0, false};
	FCandidateMap Candidates;
	Candidates.Add(7, &Candidate);
	FChannelMap Channels;
	Channels.Add(7, FTestChannel{19.0});

	const TsRepPendingUpdateJoin::FJoinStats Stats = TsRepPendingUpdateJoin::Resolve<false>(
		Candidates,
		Channels,
		[](const FPendingCandidate* PendingCandidate, const FTestChannel& Channel)
		{
			return Channel.LastUpdateTime < PendingCandidate->LastNetUpdateTimestamp;
		},
		[](FPendingCandidate* PendingCandidate)
		{
			PendingCandidate->bPending = true;
		});

	TestTrue(TEXT("The stats-free specialization preserves the join mutation"), Candidate.bPending);
	TestTrue(TEXT("A resolved candidate is still removed"), Candidates.IsEmpty());
	TestEqual(TEXT("The stats-free specialization performs no channel bookkeeping"),
		Stats.ChannelEntriesVisited, 0);
	TestEqual(TEXT("The stats-free specialization performs no candidate bookkeeping"),
		Stats.CandidateEntriesProbed, 0);
	TestEqual(TEXT("The stats-free specialization performs no match bookkeeping"), Stats.ChannelMatches, 0);
	TestEqual(TEXT("The stats-free specialization performs no resolution bookkeeping"), Stats.ResolvedCandidates, 0);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
