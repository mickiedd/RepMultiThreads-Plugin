// Copyright 2026 Mickie Zhou. All Rights Reserved.

// TsRepRelevancyPairTests.cpp
// Regression coverage for the ObjPlayer relevancy hot path
// (FTsRepUtils::IsRelevancyFor / ::IsRelevancyForCached and the FObjGUIDCacheData pair-form
// predicates they are built on).
//
// Context: ServerTickObjPlayerTsRepArchive ran ~20k (player, object) relevancy checks per tick, of
// which only ~11% were relevant. The optimization pass collapsed the redundant work:
//   - IsRelevancy did a Contains() plus five operator[] on ONE key -> a single Find().
//   - IsRelevancyFor called ~6 by-id queries per pair, each re-hashing ObjectGUIDLookupMap ->
//     IsRelevancyForCached takes the already-resolved entry.
//   - The player-location lookup (an FRWLock-guarded Find) moved out of the per-object path.
//   - The distance block ran TWICE, resolving the SAME object location, differing only in the
//     threshold (object cull distance vs. parent cull distance) -> one pass against
//     max(objCull, parentCull), which is equivalent because `d<a || d<b` == `d < max(a,b)`.
//   - LambdaFun_SaveRelevancy re-checked a condition every reaching path had already established.
//
// Every one of those is a behavior-preserving claim, so these tests pin the OBSERVABLE contract:
// the returned relevancy AND the bOutNewlyAdded flag, across owner / always-relevant /
// owner-only / parent-inherited / distance / missing-location cases. The distance and
// parent-inheritance tests drive the real FTsRepUtils::IsRelevancyFor against real
// FObjGUIDCacheData + FTsRep::Cache() state, so they cover the production path rather than a
// reimplementation of it.
//
// Run via Session Frontend:  Automation > RepMultiThreads.Relevancy.*
// Console shortcut:          Automation RunTests RepMultiThreads.Relevancy

#include "Misc/AutomationTest.h"
#include "TsRep.h"
#include "RepUtils.h"
#include "TsRepThread.h"

#if WITH_DEV_AUTOMATION_TESTS

// Defined in TsRep.cpp / RepUtils.cpp. The cull-distance fallback and the two relevancy master
// switches are expressed in terms of these.
extern float GDefaultVisibleDistance;
extern bool GIsRelevancyDistanceCalculationEnabled;
extern bool GIsBlockAllRelevancyEnabled;

namespace
{
	// Deliberately NOT REPLAY_CLIENT_UNIQUE_ID (0): that id short-circuits to relevant-for-everything.
	constexpr PLAYER_UNIQUE_TYPE kOwner = 0x1122334455667788ull;
	constexpr PLAYER_UNIQUE_TYPE kOther = 0x8877665544332211ull;

	constexpr OBJECT_UNIQUE_TYPE kObj = 900001;
	constexpr OBJECT_UNIQUE_TYPE kParentObj = 900002;

	// Test geometry is anchored away from the world origin on purpose. Production gates the distance
	// path on `ObjLocation.IsNearlyZero()`, i.e. it treats a zero OBJECT location as "location unknown"
	// rather than as "located at the origin" -- so an object placed at exactly (0,0,0) can never be
	// distance-relevant. That is long-standing behavior (unchanged by the relevancy optimization pass)
	// and RepMultiThreads.Relevancy.OriginTreatedAsUnknownLocation pins it deliberately; every OTHER test must
	// avoid the origin or it would be asserting against that quirk by accident.
	const FVector_NetQuantize kObjAnchor(50000.0, 50000.0, 0.0);

	// Player location at a given distance along +X from the object anchor.
	FVector_NetQuantize PlayerAt(const double DistanceFromObj)
	{
		return FVector_NetQuantize(kObjAnchor.X + DistanceFromObj, kObjAnchor.Y, kObjAnchor.Z);
	}

	FTsRepNetGUIDPairData MakePair(const PLAYER_UNIQUE_TYPE OwnerId, const bool bAlwaysRelevant, const bool bOnlyRelevancyToOwner)
	{
		FTsRepNetGUIDPairData Pair;
		Pair.OwnerPlayerUniqueId = OwnerId;
		Pair.bAlwaysRelevant = bAlwaysRelevant;
		Pair.bOnlyRelevancyToOwner = bOnlyRelevancyToOwner;
		return Pair;
	}

	FNetworkGUID MakeGUID(const uint64 ObjectId)
	{
		FNetworkGUID GUID;
		GUID.ObjectId = ObjectId;
		return GUID;
	}

	// Saves and restores the state these tests mutate.
	//
	// FObjGUIDCacheData is a TThreadSingleton, so the automation thread gets its OWN instance --
	// distinct from every rep worker thread's. Object entries written here therefore cannot disturb a
	// live session's replication state. FTsRep::Cache() is different: it is a process-wide static, so
	// the location maps ARE shared and must be cleaned up.
	//
	// The CVar globals are process-wide too. RAII so an early `return false` on a failed assertion
	// still restores them -- otherwise one failing test would leave relevancy globally disabled for
	// the rest of the editor process, cascading into unrelated failures.
	struct FScopedRelevancyState
	{
		bool bSavedDistanceCalc;
		bool bSavedBlockAll;
		float SavedDefaultVisibleDistance;

		FScopedRelevancyState()
			: bSavedDistanceCalc(GIsRelevancyDistanceCalculationEnabled)
			, bSavedBlockAll(GIsBlockAllRelevancyEnabled)
			, SavedDefaultVisibleDistance(GDefaultVisibleDistance)
		{
			Reset();
		}

		~FScopedRelevancyState()
		{
			Reset();
			GIsRelevancyDistanceCalculationEnabled = bSavedDistanceCalc;
			GIsBlockAllRelevancyEnabled = bSavedBlockAll;
			GDefaultVisibleDistance = SavedDefaultVisibleDistance;
		}

		// Clears only the ids/players these tests touch, so a populated shared location cache keeps
		// its real entries. The test ids are deliberately far outside any real ObjUniqueId range.
		void Reset() const
		{
			FObjGUIDCacheData::Get().Remove(kObj);
			FObjGUIDCacheData::Get().Remove(kParentObj);
			FTsRep::Cache().ObjLocationList.Remove(kObj);
			FTsRep::Cache().ObjLocationList.Remove(kParentObj);
			FTsRep::Cache().PlayerLocationList.Remove(kOwner);
			FTsRep::Cache().PlayerLocationList.Remove(kOther);
		}
	};
}

// ---------------------------------------------------------------------------------------------
// Pair-form predicate contract. These are the exact branch precedences the by-id versions had.
// ---------------------------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepRelevancy_PairOwnerAndExplicitSet,
	"RepMultiThreads.Relevancy.PairOwnerAndExplicitSet",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepRelevancy_PairOwnerAndExplicitSet::RunTest(const FString&)
{
	const FTsRepNetGUIDPairData Owned = MakePair(kOwner, false, false);
	TestTrue(TEXT("Owner is relevant to its own object"),
		FObjGUIDCacheData::IsRelevancyPair(Owned, kOwner));
	TestFalse(TEXT("A non-owner is not relevant without an explicit grant"),
		FObjGUIDCacheData::IsRelevancyPair(Owned, kOther));

	// Explicit relevancy granted from the GameThread side (SaveRelevancy).
	FTsRepNetGUIDPairData Granted = MakePair(kOwner, false, false);
	Granted.PlayersHasRelevancy.Add(kOther);
	TestTrue(TEXT("A player in PlayersHasRelevancy is relevant"),
		FObjGUIDCacheData::IsRelevancyPair(Granted, kOther));
	TestTrue(TEXT("The owner stays relevant when another player is also granted"),
		FObjGUIDCacheData::IsRelevancyPair(Granted, kOwner));

	// An unowned object (OwnerPlayerUniqueId == 0) must not become relevant to everyone. This is why
	// the ownership test is an equality check against the queried player, not a truthiness test on
	// the owner field.
	const FTsRepNetGUIDPairData Unowned = MakePair(0, false, false);
	TestFalse(TEXT("An unowned object is not relevant to an arbitrary player"),
		FObjGUIDCacheData::IsRelevancyPair(Unowned, kOther));

	// The substitute IsRelevancyFor uses for an object with no ObjectGUIDLookupMap entry. It must be
	// relevant to nobody, reproducing the old Contains() guard.
	const FTsRepNetGUIDPairData Empty;
	TestFalse(TEXT("A default-constructed (unknown object) pair is relevant to nobody"),
		FObjGUIDCacheData::IsRelevancyPair(Empty, kOther));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepRelevancy_PairOnlyRelevancyToOwnerWins,
	"RepMultiThreads.Relevancy.PairOnlyRelevancyToOwnerWins",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepRelevancy_PairOnlyRelevancyToOwnerWins::RunTest(const FString&)
{
	// bOnlyRelevancyToOwner is tested FIRST and short-circuits false for non-owners. It must beat both
	// bAlwaysRelevant and an explicit PlayersHasRelevancy entry -- otherwise owner-private state
	// (inventory, private stats) leaks to any client that was ever granted the object.
	FTsRepNetGUIDPairData OwnerOnlyAlways = MakePair(kOwner, /*bAlwaysRelevant*/ true, /*bOnlyRelevancyToOwner*/ true);
	OwnerOnlyAlways.PlayersHasRelevancy.Add(kOther);

	TestTrue(TEXT("Owner-only object is relevant to its owner"),
		FObjGUIDCacheData::IsRelevancyPair(OwnerOnlyAlways, kOwner));
	TestFalse(TEXT("Owner-only beats bAlwaysRelevant AND an explicit grant for a non-owner"),
		FObjGUIDCacheData::IsRelevancyPair(OwnerOnlyAlways, kOther));

	// bAlwaysRelevant short-circuits true before ownership / explicit-set are consulted, so a player
	// with no grant at all is relevant. This is the branch that lets the hot path return before
	// resolving the parent id.
	const FTsRepNetGUIDPairData Always = MakePair(kOwner, true, false);
	TestTrue(TEXT("AlwaysRelevant object is relevant to a player with no grant"),
		FObjGUIDCacheData::IsRelevancyPair(Always, kOther));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepRelevancy_CullDistanceFallback,
	"RepMultiThreads.Relevancy.CullDistanceFallback",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepRelevancy_CullDistanceFallback::RunTest(const FString&)
{
	// Mirror production's expression EXACTLY: GDefaultVisibleDistance is a float, so the square is
	// computed in float and only then widened to double. Computing it as (double)G * (double)G here
	// instead gives 10000200001.0 vs production's 10000199680.0 -- a real ~321 absolute difference
	// that is pure float rounding (sub-centimetre at the 1km scale involved, so production's value is
	// fine; it is the test's expectation that has to match how production computes it).
	const double ExpectedDefault = GDefaultVisibleDistance * GDefaultVisibleDistance;

	FTsRepNetGUIDPairData Explicit;
	Explicit.NetCullDistanceSquared = 12345.0;
	TestEqual(TEXT("A positive NetCullDistanceSquared passes through"),
		FObjGUIDCacheData::GetNetCullDistanceSquaredPair(Explicit), 12345.0);

	// Zero and negative both fall back to the default, matching the old `<= 0.f` guard.
	FTsRepNetGUIDPairData Zero;
	Zero.NetCullDistanceSquared = 0.0;
	TestEqual(TEXT("Zero falls back to the default visible distance squared"),
		FObjGUIDCacheData::GetNetCullDistanceSquaredPair(Zero), ExpectedDefault);

	FTsRepNetGUIDPairData Negative;
	Negative.NetCullDistanceSquared = -1.0;
	TestEqual(TEXT("A negative value falls back to the default visible distance squared"),
		FObjGUIDCacheData::GetNetCullDistanceSquaredPair(Negative), ExpectedDefault);

	// The unknown-object substitute must land on the same default the old
	// GetNetCullDistanceSquared(missing id) produced.
	const FTsRepNetGUIDPairData Empty;
	TestEqual(TEXT("A default-constructed pair yields the default visible distance squared"),
		FObjGUIDCacheData::GetNetCullDistanceSquaredPair(Empty), ExpectedDefault);

	// The by-id form must agree with the pair form for a REGISTERED object, since the by-id version
	// now just delegates.
	FScopedRelevancyState Scoped;
	FTsRepNetGUIDPairData Registered = MakePair(kOwner, false, false);
	Registered.NetGUID = MakeGUID(kObj);
	Registered.NetCullDistanceSquared = 777.0;
	FObjGUIDCacheData::Get().Set(kObj, Registered);
	TestEqual(TEXT("By-id cull distance agrees with the pair form"),
		FObjGUIDCacheData::Get().GetNetCullDistanceSquared(kObj), 777.0);
	TestEqual(TEXT("By-id cull distance for an unregistered id yields the default"),
		FObjGUIDCacheData::Get().GetNetCullDistanceSquared(kParentObj), ExpectedDefault);

	return true;
}

// ---------------------------------------------------------------------------------------------
// Production path: FTsRepUtils::IsRelevancyFor against real FObjGUIDCacheData / FTsRep::Cache()
// state. These are the tests that actually cover the refactor.
// ---------------------------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepRelevancy_DistanceThreshold,
	"RepMultiThreads.Relevancy.DistanceThreshold",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepRelevancy_DistanceThreshold::RunTest(const FString&)
{
	FScopedRelevancyState Scoped;
	GIsBlockAllRelevancyEnabled = false;
	GIsRelevancyDistanceCalculationEnabled = true;

	// Object owned by nobody, no grant, so only distance can make it relevant. Cull radius 1000uu.
	FTsRepNetGUIDPairData Pair = MakePair(0, false, false);
	Pair.NetGUID = MakeGUID(kObj);
	Pair.NetCullDistanceSquared = 1000.0 * 1000.0;
	FObjGUIDCacheData::Get().Set(kObj, Pair);

	FTsRep::Cache().ObjLocationList.AddOrAssign(kObj, kObjAnchor);

	// Inside the radius -> relevant, and newly-added (it had no prior relevancy entry).
	FTsRep::Cache().PlayerLocationList.AddOrAssign(kOther, PlayerAt(500.0));
	bool bNewlyAdded = false;
	TestTrue(TEXT("An object inside its cull radius is relevant"),
		FTsRepUtils::IsRelevancyFor(kOther, kObj, bNewlyAdded));
	TestTrue(TEXT("Distance-acquired relevancy reports bOutNewlyAdded"), bNewlyAdded);

	// Outside the radius -> not relevant, and the flag must be cleared (callers use it to trigger a
	// resend; a stale true would queue spurious work).
	FTsRep::Cache().PlayerLocationList.AddOrAssign(kOther, PlayerAt(5000.0));
	bNewlyAdded = true;
	TestFalse(TEXT("An object outside its cull radius is not relevant"),
		FTsRepUtils::IsRelevancyFor(kOther, kObj, bNewlyAdded));
	TestFalse(TEXT("A non-relevant result clears bOutNewlyAdded"), bNewlyAdded);

	// Distance calculation disabled -> the distance path must not run at all, even though the player
	// is well inside the radius.
	FTsRep::Cache().PlayerLocationList.AddOrAssign(kOther, PlayerAt(500.0));
	GIsRelevancyDistanceCalculationEnabled = false;
	bNewlyAdded = false;
	TestFalse(TEXT("Distance relevancy is skipped when the CVar is off"),
		FTsRepUtils::IsRelevancyFor(kOther, kObj, bNewlyAdded));
	TestFalse(TEXT("The disabled distance path leaves bOutNewlyAdded false"), bNewlyAdded);
	GIsRelevancyDistanceCalculationEnabled = true;

	// Block-all overrides everything, including an in-range object.
	GIsBlockAllRelevancyEnabled = true;
	bNewlyAdded = false;
	TestFalse(TEXT("Block-all suppresses an otherwise-relevant object"),
		FTsRepUtils::IsRelevancyFor(kOther, kObj, bNewlyAdded));
	GIsBlockAllRelevancyEnabled = false;

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepRelevancy_MissingPlayerLocation,
	"RepMultiThreads.Relevancy.MissingPlayerLocation",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepRelevancy_MissingPlayerLocation::RunTest(const FString&)
{
	FScopedRelevancyState Scoped;
	GIsBlockAllRelevancyEnabled = false;
	GIsRelevancyDistanceCalculationEnabled = true;

	FTsRepNetGUIDPairData Pair = MakePair(0, false, false);
	Pair.NetGUID = MakeGUID(kObj);
	Pair.NetCullDistanceSquared = 1000.0 * 1000.0;
	FObjGUIDCacheData::Get().Set(kObj, Pair);
	FTsRep::Cache().ObjLocationList.AddOrAssign(kObj, kObjAnchor);

	// No PlayerLocationList entry at all (the pawn has not saved a location yet). The distance path
	// must be skipped -- NOT run against an uninitialized/zero location, which for an object near the
	// world origin would wrongly report it as relevant.
	bool bNewlyAdded = false;
	TestFalse(TEXT("A player with no cached location gets no distance relevancy"),
		FTsRepUtils::IsRelevancyFor(kOther, kObj, bNewlyAdded));
	TestFalse(TEXT("The missing-location path leaves bOutNewlyAdded false"), bNewlyAdded);

	// The cached form must agree when handed a null location pointer -- this is exactly how
	// ServerTickObjPlayerTsRepArchive calls it for a player with no entry.
	bNewlyAdded = false;
	TestFalse(TEXT("IsRelevancyForCached with a null location matches the by-id result"),
		FTsRepUtils::IsRelevancyForCached(kOther, kObj, Pair, nullptr, bNewlyAdded));
	TestFalse(TEXT("Cached form leaves bOutNewlyAdded false with no location"), bNewlyAdded);

	// A PLAYER standing exactly at the world origin has a valid entry whose value happens to be the
	// zero vector. The player-side check is presence-in-map, not IsZero, so such a player is still
	// evaluated normally: here the origin is ~70km from the object, hence not relevant -- but the
	// reason must be DISTANCE, not a misread "no location". Verified by moving the object next to the
	// origin below, which flips the result.
	FTsRep::Cache().PlayerLocationList.AddOrAssign(kOther, FVector_NetQuantize(0.0, 0.0, 0.0));
	bNewlyAdded = false;
	TestFalse(TEXT("A player at the origin is out of range of a distant object"),
		FTsRepUtils::IsRelevancyFor(kOther, kObj, bNewlyAdded));

	// Same origin-dwelling player, object moved to just beside the origin (non-zero, so the object
	// location is considered known). Now it IS relevant -- proving the previous result came from the
	// distance test rather than the player's location being treated as missing.
	FTsRep::Cache().ObjLocationList.AddOrAssign(kObj, FVector_NetQuantize(10.0, 0.0, 0.0));
	bNewlyAdded = false;
	TestTrue(TEXT("A player at the origin IS relevant to a nearby object (location was not treated as missing)"),
		FTsRepUtils::IsRelevancyFor(kOther, kObj, bNewlyAdded));

	// An OBJECT with no cached location cannot be distance-relevant (there is nothing to measure to).
	FTsRep::Cache().ObjLocationList.Remove(kObj);
	FTsRep::Cache().PlayerLocationList.AddOrAssign(kOther, PlayerAt(10.0));
	bNewlyAdded = false;
	TestFalse(TEXT("An object with no cached location is not distance-relevant"),
		FTsRepUtils::IsRelevancyFor(kOther, kObj, bNewlyAdded));

	// An object not registered in ObjectGUIDLookupMap at all must be relevant to nobody.
	FObjGUIDCacheData::Get().Remove(kObj);
	bNewlyAdded = false;
	TestFalse(TEXT("An unregistered object is relevant to nobody"),
		FTsRepUtils::IsRelevancyFor(kOther, kObj, bNewlyAdded));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepRelevancy_ParentInheritanceAndCullDistance,
	"RepMultiThreads.Relevancy.ParentInheritanceAndCullDistance",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepRelevancy_ParentInheritanceAndCullDistance::RunTest(const FString&)
{
	FScopedRelevancyState Scoped;
	GIsBlockAllRelevancyEnabled = false;
	GIsRelevancyDistanceCalculationEnabled = true;

	// Parent object, owned by kOwner. Child is a component of it (OuterNetGUID -> parent's NetGUID).
	FTsRepNetGUIDPairData ParentPair = MakePair(kOwner, false, false);
	ParentPair.NetGUID = MakeGUID(kParentObj);
	ParentPair.NetCullDistanceSquared = 100.0 * 100.0; // small
	FObjGUIDCacheData::Get().Set(kParentObj, ParentPair);

	FTsRepNetGUIDPairData ChildPair = MakePair(0, false, false);
	ChildPair.NetGUID = MakeGUID(kObj);
	ChildPair.OuterNetGUID = MakeGUID(kParentObj);
	ChildPair.NetCullDistanceSquared = 100.0 * 100.0; // small
	FObjGUIDCacheData::Get().Set(kObj, ChildPair);

	// The child inherits the parent's relevancy: kOwner owns the parent, so the child is relevant to
	// kOwner even with no location data anywhere and no grant of its own. bOutNewlyAdded must be set
	// (this is the path the old LambdaFun_SaveRelevancy handled).
	bool bNewlyAdded = false;
	TestTrue(TEXT("A child inherits its parent's relevancy"),
		FTsRepUtils::IsRelevancyFor(kOwner, kObj, bNewlyAdded));
	TestTrue(TEXT("Parent-inherited relevancy reports bOutNewlyAdded"), bNewlyAdded);

	// A player with no relationship to either is still not relevant.
	bNewlyAdded = false;
	TestFalse(TEXT("An unrelated player does not inherit parent relevancy"),
		FTsRepUtils::IsRelevancyFor(kOther, kObj, bNewlyAdded));

	// Parent cull distance participates in the child's distance test. The merged single-pass check
	// uses max(childCull, parentCull), so widening ONLY the parent must make the child relevant at a
	// distance its own radius would reject. This is the case that would regress if the collapse of
	// the duplicated distance block were wrong.
	FTsRep::Cache().ObjLocationList.AddOrAssign(kObj, kObjAnchor);
	FTsRep::Cache().PlayerLocationList.AddOrAssign(kOther, PlayerAt(500.0));

	bNewlyAdded = false;
	TestFalse(TEXT("At 500uu the child is outside both small cull radii"),
		FTsRepUtils::IsRelevancyFor(kOther, kObj, bNewlyAdded));

	ParentPair.NetCullDistanceSquared = 1000.0 * 1000.0; // widen ONLY the parent
	FObjGUIDCacheData::Get().Set(kParentObj, ParentPair);
	bNewlyAdded = false;
	TestTrue(TEXT("A wider parent cull radius makes the child relevant at 500uu"),
		FTsRepUtils::IsRelevancyFor(kOther, kObj, bNewlyAdded));
	TestTrue(TEXT("Parent-cull-acquired relevancy reports bOutNewlyAdded"), bNewlyAdded);

	// Child location falls back to the PARENT's location when the child has none of its own.
	FTsRep::Cache().ObjLocationList.Remove(kObj);
	FTsRep::Cache().ObjLocationList.AddOrAssign(kParentObj, kObjAnchor);
	bNewlyAdded = false;
	TestTrue(TEXT("A child with no location of its own uses the parent's location"),
		FTsRepUtils::IsRelevancyFor(kOther, kObj, bNewlyAdded));

	// Owner-only on the CHILD blocks a non-owner even though the parent is in range. Owner-only is
	// checked before the distance path, so no radius can override it.
	ChildPair.bOnlyRelevancyToOwner = true;
	FObjGUIDCacheData::Get().Set(kObj, ChildPair);
	bNewlyAdded = false;
	TestFalse(TEXT("Owner-only child is not distance-relevant to a non-owner"),
		FTsRepUtils::IsRelevancyFor(kOther, kObj, bNewlyAdded));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepRelevancy_OriginTreatedAsUnknownLocation,
	"RepMultiThreads.Relevancy.OriginTreatedAsUnknownLocation",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepRelevancy_OriginTreatedAsUnknownLocation::RunTest(const FString&)
{
	FScopedRelevancyState Scoped;
	GIsBlockAllRelevancyEnabled = false;
	GIsRelevancyDistanceCalculationEnabled = true;

	// Documents a real, long-standing quirk (NOT introduced by the relevancy optimization pass):
	// the object-side location check is `ObjLocation.IsNearlyZero()`, which conflates "no location
	// cached" with "located at exactly the world origin". An object sitting at (0,0,0) therefore never
	// becomes distance-relevant, no matter how close the player stands.
	//
	// This is pinned rather than fixed because the fix is a behavior change: distinguishing the two
	// requires using the map's Find() result (as the player-side path already does) instead of testing
	// the value, and that would start replicating origin-located objects that today are silently
	// skipped. Harmless for gameplay actors (nothing meaningful sits exactly at the origin), but if
	// this test ever starts failing, the semantics were changed deliberately -- update it and confirm
	// that origin-located objects becoming relevant is intended.
	FTsRepNetGUIDPairData Pair = MakePair(0, false, false);
	Pair.NetGUID = MakeGUID(kObj);
	Pair.NetCullDistanceSquared = 1000.0 * 1000.0;
	FObjGUIDCacheData::Get().Set(kObj, Pair);

	// Object exactly at the origin, player 1uu away -- unambiguously inside the 1000uu cull radius.
	FTsRep::Cache().ObjLocationList.AddOrAssign(kObj, FVector_NetQuantize(0.0, 0.0, 0.0));
	FTsRep::Cache().PlayerLocationList.AddOrAssign(kOther, FVector_NetQuantize(1.0, 0.0, 0.0));

	bool bNewlyAdded = false;
	TestFalse(TEXT("An object at exactly the world origin is treated as having no known location"),
		FTsRepUtils::IsRelevancyFor(kOther, kObj, bNewlyAdded));
	TestFalse(TEXT("...and reports no newly-added relevancy"), bNewlyAdded);

	// Nudge the object off the origin by 1uu: now its location is "known" and the same player, at the
	// same trivial distance, IS relevant. This isolates the cause to the zero test specifically.
	FTsRep::Cache().ObjLocationList.AddOrAssign(kObj, FVector_NetQuantize(1.0, 0.0, 0.0));
	bNewlyAdded = false;
	TestTrue(TEXT("Moving the object 1uu off the origin makes it relevant"),
		FTsRepUtils::IsRelevancyFor(kOther, kObj, bNewlyAdded));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepRelevancy_CachedFormMatchesByIdForm,
	"RepMultiThreads.Relevancy.CachedFormMatchesByIdForm",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepRelevancy_CachedFormMatchesByIdForm::RunTest(const FString&)
{
	FScopedRelevancyState Scoped;
	GIsBlockAllRelevancyEnabled = false;
	GIsRelevancyDistanceCalculationEnabled = true;

	// The whole optimization rests on IsRelevancyForCached answering identically to IsRelevancyFor.
	// Sweep the flag combinations against a matrix of player locations and assert the two agree on
	// BOTH the return value and bOutNewlyAdded.
	//
	// What this can and cannot catch: IsRelevancyFor DELEGATES to IsRelevancyForCached, so a mutation
	// in the shared decision body moves both forms together and this test stays green (verified by
	// mutation-checking the owner-only short-circuit -- the dedicated tests caught that, not this one).
	// What it does catch is the wrapper resolving its INPUTS differently from what the caller passes --
	// which is the actual refactor risk, since the wrapper reads the player location from
	// PlayerLocationList while ServerTickObjPlayerTsRepArchive passes its own copy. The
	// zero-vector/origin entry below is load-bearing for that: an earlier version of this sweep used
	// only non-zero locations and therefore missed a deliberately injected
	// "treat zero location as missing" wrapper bug.
	const double CullRadius = 1000.0;
	const PLAYER_UNIQUE_TYPE Players[] = { kOwner, kOther };

	// Object anchors to sweep. The NEAR-ORIGIN anchor is load-bearing: it is what lets a player
	// standing at the exact origin be genuinely IN RANGE. With only the far anchor, a player at the
	// origin is ~70km away, so a wrapper that wrongly treats the zero-vector player location as
	// "missing" still returns false -- the right answer for the wrong reason, and the divergence hides.
	const FVector_NetQuantize ObjectAnchors[] =
	{
		kObjAnchor,                            // far from the origin
		FVector_NetQuantize(10.0, 0.0, 0.0),   // just beside the origin (non-zero, so "known")
	};

	// Player locations to sweep, relative to whichever anchor is active, plus the exact world origin
	// (a VALID cached location whose value happens to be the zero vector).
	const double PlayerOffsets[] = { 0.0, 500.0, 999.0, 1000.0, 1001.0, 5000.0 };

	int32 Comparisons = 0;
	for (int32 OwnerCase = 0; OwnerCase < 2; ++OwnerCase)
	{
		for (int32 AlwaysCase = 0; AlwaysCase < 2; ++AlwaysCase)
		{
			for (int32 OwnerOnlyCase = 0; OwnerOnlyCase < 2; ++OwnerOnlyCase)
			{
				for (int32 GrantCase = 0; GrantCase < 2; ++GrantCase)
				{
					FTsRepNetGUIDPairData Pair = MakePair(
						OwnerCase == 1 ? kOwner : 0,
						AlwaysCase == 1,
						OwnerOnlyCase == 1);
					Pair.NetGUID = MakeGUID(kObj);
					Pair.NetCullDistanceSquared = CullRadius * CullRadius;
					if (GrantCase == 1)
					{
						Pair.PlayersHasRelevancy.Add(kOther);
					}
					FObjGUIDCacheData::Get().Set(kObj, Pair);

					for (const FVector_NetQuantize& ObjAnchor : ObjectAnchors)
					{
					FTsRep::Cache().ObjLocationList.AddOrAssign(kObj, ObjAnchor);

					// Player positions for this anchor: offsets along +X, plus the exact world origin.
					TArray<FVector_NetQuantize, TInlineAllocator<8>> PlayerLocations;
					for (const double Offset : PlayerOffsets)
					{
						PlayerLocations.Add(FVector_NetQuantize(ObjAnchor.X + Offset, ObjAnchor.Y, ObjAnchor.Z));
					}
					PlayerLocations.Add(FVector_NetQuantize(0.0, 0.0, 0.0));

					for (const PLAYER_UNIQUE_TYPE Player : Players)
					{
						for (const FVector_NetQuantize& PlayerLoc : PlayerLocations)
						{
							FTsRep::Cache().PlayerLocationList.AddOrAssign(Player, PlayerLoc);

							bool bByIdNewlyAdded = false;
							const bool bById = FTsRepUtils::IsRelevancyFor(Player, kObj, bByIdNewlyAdded);

							// Re-read the entry: Set() above may have rehashed the map.
							const FTsRepNetGUIDPairData* Resolved = FObjGUIDCacheData::Get().Find(kObj);
							if (!Resolved)
							{
								AddError(TEXT("Object entry vanished mid-sweep"));
								return false;
							}
							const FVector PlayerLocAsVector(PlayerLoc);
							bool bCachedNewlyAdded = false;
							const bool bCached = FTsRepUtils::IsRelevancyForCached(
								Player, kObj, *Resolved, &PlayerLocAsVector, bCachedNewlyAdded);

							if (bById != bCached || bByIdNewlyAdded != bCachedNewlyAdded)
							{
								AddError(FString::Printf(
									TEXT("Cached/by-id divergence: owner=%d always=%d ownerOnly=%d grant=%d player=%s loc=%s -> byId=(%d,%d) cached=(%d,%d)"),
									OwnerCase, AlwaysCase, OwnerOnlyCase, GrantCase,
									Player == kOwner ? TEXT("owner") : TEXT("other"), *PlayerLoc.ToString(),
									bById ? 1 : 0, bByIdNewlyAdded ? 1 : 0,
									bCached ? 1 : 0, bCachedNewlyAdded ? 1 : 0));
								return false;
							}
							++Comparisons;
						}
					}
					} // ObjectAnchors
				}
			}
		}
	}

	// Guards against the sweep silently collapsing to zero iterations. Player locations per anchor =
	// one per offset, plus the world origin.
	const int32 ExpectedComparisons = (int32)(2 * 2 * 2 * 2
		* UE_ARRAY_COUNT(ObjectAnchors)
		* UE_ARRAY_COUNT(Players)
		* (UE_ARRAY_COUNT(PlayerOffsets) + 1));
	TestEqual(TEXT("The full flag/anchor/location matrix was compared"), Comparisons, ExpectedComparisons);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
