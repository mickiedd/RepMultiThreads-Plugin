// Copyright 2026 Mickie Zhou. All Rights Reserved.

// TsRepCandidateOrderTests.cpp
// Regression coverage for the ObjPlayer candidate ordering (TsRepCandidateOrder), which decides what
// a budget-starved connection actually receives.
//
// Context: FTsRepRunnable::ServerTickObjPlayerTsRepArchive's per-connection time budget can break out
// of the object loop before every candidate is processed, so visit order is a correctness property,
// not a cosmetic one. Owned objects must go first (a player's own pawn must never be the dropped
// update), then nearest-first.
//
// The optimization pass changed the sort key from distance to distance SQUARED and moved it from a
// side TMap into the candidate struct (the old comparator did two map lookups per comparison). Both
// changes are only safe if the resulting ORDER is unchanged, which is what these tests pin -- the
// squared-vs-linear equivalence test in particular.
//
// Run via Session Frontend:  Automation > RepMultiThreads.CandidateOrder.*
// Console shortcut:          Automation RunTests RepMultiThreads.CandidateOrder

#include "Misc/AutomationTest.h"
#include "TsRepCandidateOrder.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace
{
	// Mirrors the production FObjCandidate fields the sort actually touches.
	struct FTestCandidate
	{
		float SortKey;
		uint32 ObjUniqueId;
	};

	void SortLikeProduction(TArray<FTestCandidate>& Candidates)
	{
		Candidates.Sort([](const FTestCandidate& A, const FTestCandidate& B)
		{
			return TsRepCandidateOrder::ShouldVisitFirst(A.SortKey, B.SortKey);
		});
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepCandidateOrder_OwnedSortsFirst,
	"RepMultiThreads.CandidateOrder.OwnedSortsFirst",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepCandidateOrder_OwnedSortsFirst::RunTest(const FString&)
{
	// An owned object must outrank every non-owned one, including an object at distance zero (a prop
	// sitting exactly on the player). This is why the owned key is negative rather than 0.
	const float OwnedKey = TsRepCandidateOrder::MakeSortKey(/*bIsOwner*/ true, 999999.0);
	const float CoincidentKey = TsRepCandidateOrder::MakeSortKey(/*bIsOwner*/ false, 0.0);

	TestTrue(TEXT("An owned object outranks a non-owned object at distance zero"),
		TsRepCandidateOrder::ShouldVisitFirst(OwnedKey, CoincidentKey));
	TestFalse(TEXT("The relation is not symmetric"),
		TsRepCandidateOrder::ShouldVisitFirst(CoincidentKey, OwnedKey));

	// The owned key ignores distance entirely: a far-away owned object still sorts ahead of a near
	// non-owned one.
	TestEqual(TEXT("Owned key is distance-independent"),
		TsRepCandidateOrder::MakeSortKey(true, 0.0), TsRepCandidateOrder::MakeSortKey(true, 1.0e12));

	// End-to-end through the same comparator production uses.
	TArray<FTestCandidate> Candidates;
	Candidates.Add({ TsRepCandidateOrder::MakeSortKey(false, 100.0 * 100.0), 10 });
	Candidates.Add({ TsRepCandidateOrder::MakeSortKey(true,  9000.0 * 9000.0), 20 }); // owned, very far
	Candidates.Add({ TsRepCandidateOrder::MakeSortKey(false, 1.0 * 1.0), 30 });
	SortLikeProduction(Candidates);

	TestEqual(TEXT("The owned object is visited first despite being farthest"), Candidates[0].ObjUniqueId, 20u);
	TestEqual(TEXT("Then the nearest non-owned object"), Candidates[1].ObjUniqueId, 30u);
	TestEqual(TEXT("Then the farther non-owned object"), Candidates[2].ObjUniqueId, 10u);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepCandidateOrder_NearestFirst,
	"RepMultiThreads.CandidateOrder.NearestFirst",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepCandidateOrder_NearestFirst::RunTest(const FString&)
{
	// Non-owned objects sort nearest-first, so a budget cut drops the farthest work.
	TArray<FTestCandidate> Candidates;
	const double DistancesUU[] = { 5000.0, 100.0, 900.0, 25.0, 1200.0 };
	for (int32 i = 0; i < UE_ARRAY_COUNT(DistancesUU); ++i)
	{
		const double D = DistancesUU[i];
		Candidates.Add({ TsRepCandidateOrder::MakeSortKey(false, D * D), (uint32)i });
	}
	SortLikeProduction(Candidates);

	// Expected id order by ascending distance: 25(3), 100(1), 900(2), 1200(4), 5000(0).
	TestEqual(TEXT("Nearest first"),  Candidates[0].ObjUniqueId, 3u);
	TestEqual(TEXT("Second nearest"), Candidates[1].ObjUniqueId, 1u);
	TestEqual(TEXT("Third nearest"),  Candidates[2].ObjUniqueId, 2u);
	TestEqual(TEXT("Fourth nearest"), Candidates[3].ObjUniqueId, 4u);
	TestEqual(TEXT("Farthest last"),  Candidates[4].ObjUniqueId, 0u);

	// A negative squared distance is not physically meaningful, but floating-point subtraction upstream
	// could produce a tiny negative. It must not be mistaken for an owned object -- that would promote
	// an arbitrary distant prop ahead of the player's own pawn.
	const float ClampedKey = TsRepCandidateOrder::MakeSortKey(false, -50.0);
	const float OwnedKey = TsRepCandidateOrder::MakeSortKey(true, 0.0);
	TestTrue(TEXT("A negative squared distance is clamped to zero, not treated as owned"),
		TsRepCandidateOrder::ShouldVisitFirst(OwnedKey, ClampedKey));
	TestEqual(TEXT("The clamp produces exactly zero"), ClampedKey, 0.0f);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepCandidateOrder_SquaredMatchesLinearOrdering,
	"RepMultiThreads.CandidateOrder.SquaredMatchesLinearOrdering",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepCandidateOrder_SquaredMatchesLinearOrdering::RunTest(const FString&)
{
	// The refactor replaced GetDistance (which calls sqrt) with squared distance as the sort key. That
	// is only valid if the resulting order is identical for every pair. Verify across a range spanning
	// sub-unit to multi-kilometre distances -- the regime the game actually uses (grid box is 10km).
	//
	// Note on precision: squaring into a float coarsens resolution at long range (at ~1e6 uu the
	// squared magnitude is ~1e12, where float granularity is ~65536). So two objects separated by a
	// small fraction of a unit at extreme range could tie on the squared key where they would not on
	// the linear one. That is harmless -- a tie only means unspecified relative order between two
	// effectively co-located distant objects -- and the distances below are separated well beyond that
	// threshold, which is what the game's actual object spacing looks like.
	const double Distances[] =
	{
		0.0, 0.5, 1.0, 25.0, 99.9, 100.0, 100.1, 999.0, 1000.0,
		5000.0, 12345.6, 100000.0, 600000.0, 1000000.0
	};

	int32 Comparisons = 0;
	for (int32 i = 0; i < UE_ARRAY_COUNT(Distances); ++i)
	{
		for (int32 j = 0; j < UE_ARRAY_COUNT(Distances); ++j)
		{
			const double Di = Distances[i];
			const double Dj = Distances[j];

			// What the OLD code compared: linear distance, as GetDistance returned it.
			const bool bLinearFirst = (float)Di < (float)Dj;
			// What the NEW code compares.
			const bool bSquaredFirst = TsRepCandidateOrder::ShouldVisitFirst(
				TsRepCandidateOrder::MakeSortKey(false, Di * Di),
				TsRepCandidateOrder::MakeSortKey(false, Dj * Dj));

			if (bLinearFirst != bSquaredFirst)
			{
				AddError(FString::Printf(
					TEXT("Squared ordering diverges from linear ordering at %.1f vs %.1f (linear=%d squared=%d)"),
					Di, Dj, bLinearFirst ? 1 : 0, bSquaredFirst ? 1 : 0));
				return false;
			}
			++Comparisons;
		}
	}

	TestEqual(TEXT("The full distance matrix was compared"),
		Comparisons, (int32)(UE_ARRAY_COUNT(Distances) * UE_ARRAY_COUNT(Distances)));

	// Equal keys must compare false in both directions: TArray::Sort is not stable, and a comparator
	// that reports true for equal elements is an invalid strict-weak ordering (it can drive the
	// underlying sort out of bounds).
	const float Key = TsRepCandidateOrder::MakeSortKey(false, 4242.0);
	TestFalse(TEXT("Equal keys do not compare as strictly-before (a<a)"),
		TsRepCandidateOrder::ShouldVisitFirst(Key, Key));

	const float OwnedA = TsRepCandidateOrder::MakeSortKey(true, 1.0);
	const float OwnedB = TsRepCandidateOrder::MakeSortKey(true, 2.0);
	TestFalse(TEXT("Two owned objects do not compare as strictly-before each other"),
		TsRepCandidateOrder::ShouldVisitFirst(OwnedA, OwnedB));
	TestFalse(TEXT("...in either direction"),
		TsRepCandidateOrder::ShouldVisitFirst(OwnedB, OwnedA));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepCandidateOrder_BudgetCutKeepsWhatMatters,
	"RepMultiThreads.CandidateOrder.BudgetCutKeepsWhatMatters",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepCandidateOrder_BudgetCutKeepsWhatMatters::RunTest(const FString&)
{
	// The point of the ordering: simulate a budget that only allows the first N candidates and assert
	// the survivors are the owned objects plus the nearest others -- never a distant prop at the
	// expense of the player's own pawn. This is the property that raw TSet (hash-order) iteration
	// violated.
	// Geometry note: BOTH owned objects are deliberately placed FARTHER than every non-owned one.
	// An earlier version of this test had the owned objects at moderate distances, which meant
	// distance-only ordering produced the same survivor set -- so the test passed even with the
	// ownership rule removed (caught by mutation-checking MakeSortKey). Ownership must be the ONLY
	// reason these two survive.
	TArray<FTestCandidate> Candidates;
	Candidates.Add({ TsRepCandidateOrder::MakeSortKey(false, 8000.0 * 8000.0),   1 }); // prop
	Candidates.Add({ TsRepCandidateOrder::MakeSortKey(false, 300.0 * 300.0),     2 }); // nearest prop
	Candidates.Add({ TsRepCandidateOrder::MakeSortKey(true,  60000.0 * 60000.0), 3 }); // own pawn, farthest
	Candidates.Add({ TsRepCandidateOrder::MakeSortKey(false, 20000.0 * 20000.0), 4 }); // distant prop
	Candidates.Add({ TsRepCandidateOrder::MakeSortKey(true,  45000.0 * 45000.0), 5 }); // own component, far
	SortLikeProduction(Candidates);

	// Sanity-check the discriminating property: without the ownership rule, the two owned objects
	// (60000uu and 45000uu) would be the LAST two visited and therefore the first two cut.
	TestTrue(TEXT("Both owned objects are farther than every non-owned one (so ownership is the only reason they survive)"),
		60000.0 > 20000.0 && 45000.0 > 20000.0);

	// Budget allows 3 of 5.
	constexpr int32 BudgetAllows = 3;
	TSet<uint32> Survivors;
	for (int32 i = 0; i < BudgetAllows; ++i)
	{
		Survivors.Add(Candidates[i].ObjUniqueId);
	}

	TestTrue(TEXT("The player's own (farthest) pawn survives a budget cut"), Survivors.Contains(3));
	TestTrue(TEXT("The player's own (far) component survives a budget cut"), Survivors.Contains(5));
	TestTrue(TEXT("The nearest prop survives"), Survivors.Contains(2));
	TestFalse(TEXT("A mid-distance prop is cut in favour of the owned objects"), Survivors.Contains(1));
	TestFalse(TEXT("A distant prop is cut"), Survivors.Contains(4));

	// The owned objects must also be visited BEFORE the nearest prop, not merely survive.
	TestEqual(TEXT("An owned object is visited first"),
		Candidates[0].ObjUniqueId == 3u || Candidates[0].ObjUniqueId == 5u, true);
	TestEqual(TEXT("An owned object is visited second"),
		Candidates[1].ObjUniqueId == 3u || Candidates[1].ObjUniqueId == 5u, true);
	TestEqual(TEXT("The nearest prop is only third"), Candidates[2].ObjUniqueId, 2u);

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
