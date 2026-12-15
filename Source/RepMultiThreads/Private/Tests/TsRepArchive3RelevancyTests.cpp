// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "Misc/AutomationTest.h"
#include "TsRep.h"
#include "RepUtils.h"
#include "TsRepThread.h"
#include "TsRepArchive3Relevancy.h"

#if WITH_DEV_AUTOMATION_TESTS
extern bool GIsRelevancyDistanceCalculationEnabled;
extern bool GIsBlockAllRelevancyEnabled;

namespace TsRepArchive3RelevancyTests
{
	constexpr uint64 Player = 0x7fff12345678ull;
	constexpr uint32 Object = 970001, Parent = 970002;
	FNetworkGUID Guid(uint64 Id) { FNetworkGUID G; G.ObjectId = Id; return G; }
	struct FArchive3RelevancyTestState
	{
		bool Distance = GIsRelevancyDistanceCalculationEnabled, Block = GIsBlockAllRelevancyEnabled;
		~FArchive3RelevancyTestState()
		{
			GIsRelevancyDistanceCalculationEnabled = Distance;
			GIsBlockAllRelevancyEnabled = Block;
			FObjGUIDCacheData::Get().Remove(Object);
			FObjGUIDCacheData::Get().Remove(Parent);
			FTsRep::Cache().ObjLocationList.Remove(Object);
			FTsRep::Cache().ObjLocationList.Remove(Parent);
		}
	};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepArchive3_ReasonParity,
	"RepMultiThreads.Archive3.ReasonParity", EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepArchive3_ReasonParity::RunTest(const FString&)
{
	using namespace TsRepArchive3RelevancyTests;
	FArchive3RelevancyTestState State;
	FTsRepNetGUIDPairData Pair;
	Pair.NetGUID = Guid(Object);
	Pair.NetCullDistanceSquared = 100.0;
	const FVector Origin = FVector::ZeroVector;
	const FVector* Location = &Origin;
	uint64 Recipient = Player;
	GIsBlockAllRelevancyEnabled = false;
	GIsRelevancyDistanceCalculationEnabled = true;
	auto Check = [&](ETsRepRelevancyOutcome Expected, bool ExpectedNew)
	{
		bool NormalNew = true, DiagnosticNew = true;
		FTsRepRelevancyDiagnostic Diagnostic;
		const bool Normal = FTsRepUtils::IsRelevancyForCached(Recipient, Object, Pair, Location, NormalNew);
		const bool Instrumented = FTsRepUtils::IsRelevancyForCachedDiagnostic(Recipient, Object, Pair, Location, DiagnosticNew, Diagnostic);
		TestEqual(TEXT("Instrumented decision matches normal API"), Instrumented, Normal);
		TestEqual(TEXT("Newly-relevant flag matches"), DiagnosticNew, NormalNew);
		TestEqual(TEXT("Expected exclusive outcome"), int32(Diagnostic.Outcome), int32(Expected));
		TestEqual(TEXT("Expected newly-relevant flag"), DiagnosticNew, ExpectedNew);
		TestEqual(TEXT("Outcome classification agrees with decision"), TsRepArchive3Relevancy::IsRelevant(Diagnostic.Outcome), Normal);
	};
	GIsBlockAllRelevancyEnabled = true; Recipient = REPLAY_CLIENT_UNIQUE_ID;
	Check(ETsRepRelevancyOutcome::BlockedAll, false);
	GIsBlockAllRelevancyEnabled = false;
	Check(ETsRepRelevancyOutcome::ReplayRelevant, false);
	Recipient = Player; Pair.OwnerPlayerUniqueId = Player;
	Check(ETsRepRelevancyOutcome::EstablishedRelevant, false);
	Pair.OwnerPlayerUniqueId = 0; Pair.bOnlyRelevancyToOwner = true; Pair.bAlwaysRelevant = true;
	Check(ETsRepRelevancyOutcome::OwnerOnlyReject, false); // Only-owner overrides always for non-owner.
	Pair.bOnlyRelevancyToOwner = false; Pair.bAlwaysRelevant = false;
	GIsRelevancyDistanceCalculationEnabled = false; Location = nullptr;
	Check(ETsRepRelevancyOutcome::DistanceDisabledReject, false);
	GIsRelevancyDistanceCalculationEnabled = true;
	Check(ETsRepRelevancyOutcome::MissingPlayerLocationReject, false);
	Location = &Origin;
	FTsRep::Cache().ObjLocationList.Remove(Object);
	Check(ETsRepRelevancyOutcome::MissingObjectLocationReject, false);
	FTsRep::Cache().ObjLocationList.AddOrAssign(Object, FVector_NetQuantize(10, 0, 0));
	Check(ETsRepRelevancyOutcome::OutsideCullReject, false); // Exact strict boundary.
	FTsRep::Cache().ObjLocationList.AddOrAssign(Object, FVector_NetQuantize(9, 0, 0));
	Check(ETsRepRelevancyOutcome::DistanceRelevant, true); // Valid player at origin.
	FTsRepNetGUIDPairData ParentPair;
	ParentPair.NetGUID = Guid(Parent); ParentPair.OwnerPlayerUniqueId = Player;
	FObjGUIDCacheData::Get().Set(Parent, ParentPair);
	Pair.OuterNetGUID = Guid(Parent); Pair.bOnlyRelevancyToOwner = true; Location = nullptr;
	Check(ETsRepRelevancyOutcome::ParentInheritedRelevant, true); // Parent precedes owner-only.
	ParentPair.OwnerPlayerUniqueId = 0; ParentPair.NetCullDistanceSquared = 100;
	FObjGUIDCacheData::Get().Set(Parent, ParentPair);
	Pair.bOnlyRelevancyToOwner = false; Location = &Origin;
	FTsRep::Cache().ObjLocationList.Remove(Object);
	FTsRep::Cache().ObjLocationList.AddOrAssign(Parent, FVector_NetQuantize(9, 0, 0));
	Check(ETsRepRelevancyOutcome::DistanceRelevant, true);
	FTsRepRelevancyDiagnostic Diagnostic; bool Newly = false;
	FTsRepUtils::IsRelevancyForCachedDiagnostic(Player, Object, Pair, Location, Newly, Diagnostic);
	TestTrue(TEXT("Parent context and location fallback recorded"), Diagnostic.bHasValidOuter && Diagnostic.bParentResolved && Diagnostic.bParentLocationFallback);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepArchive3_RootShadowPolicy,
	"RepMultiThreads.Archive3.RootShadowPolicy", EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepArchive3_RootShadowPolicy::RunTest(const FString&)
{
	using namespace TsRepArchive3RelevancyTests;
	FArchive3RelevancyTestState State;
	const FVector Origin = FVector::ZeroVector;
	int32 Predictions = 0;
	for (uint32 Flags = 0; Flags < 512; ++Flags)
	{
		FTsRepNetGUIDPairData Pair;
		Pair.NetGUID = Guid(Object); Pair.NetCullDistanceSquared = 100;
		const bool Replay = !!(Flags & 1), HasLocation = !!(Flags & 2);
		Pair.bOnlyRelevancyToOwner = !!(Flags & 4);
		Pair.bAlwaysRelevant = !!(Flags & 8);
		Pair.OwnerPlayerUniqueId = (Flags & 16) ? Player : 0;
		if (Flags & 32) Pair.PlayersHasRelevancy.Add(Player);
		if (Flags & 64) Pair.OuterNetGUID = Guid(Parent); // Valid but unresolved must fail open.
		GIsRelevancyDistanceCalculationEnabled = !!(Flags & 128);
		GIsBlockAllRelevancyEnabled = !!(Flags & 256);
		FTsRep::Cache().ObjLocationList.AddOrAssign(Object, FVector_NetQuantize(9, 0, 0));
		const uint64 Recipient = Replay ? REPLAY_CLIENT_UNIQUE_ID : Player;
		const auto Predicted = TsRepArchive3Relevancy::PredictRootReject(Replay,
			FObjGUIDCacheData::IsRelevancyPair(Pair, Recipient), Pair.OuterNetGUID.IsValid(), Pair.bOnlyRelevancyToOwner, HasLocation);
		bool Newly = false;
		FTsRepRelevancyDiagnostic Diagnostic;
		const bool Relevant = FTsRepUtils::IsRelevancyForCachedDiagnostic(Recipient, Object, Pair,
			HasLocation ? &Origin : nullptr, Newly, Diagnostic);
		if (Predicted != ETsRepRelevancyOutcome::Count)
		{
			++Predictions;
			TestFalse(TEXT("Predicted root reject must not be relevant"), Relevant);
			TestFalse(TEXT("Predicted root reject must not be newly relevant"), Newly);
		}
	}
	TestTrue(TEXT("Matrix actually exercises predicted rejects"), Predictions > 0);
	TestFalse(TEXT("Mode 2 cannot enforce before live gates"), TsRepArchive3Relevancy::IsShadowMode(2));
	TestFalse(TEXT("Unknown mode fails off"), TsRepArchive3Relevancy::IsShadowMode(-1));
	TestTrue(TEXT("Shadow mode available"), TsRepArchive3Relevancy::IsShadowMode(1));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepArchive3_ShadowLifecycleAndQueue,
	"RepMultiThreads.Archive3.ShadowLifecycleAndQueue", EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepArchive3_ShadowLifecycleAndQueue::RunTest(const FString&)
{
	FTsRepArchive3Shadow Shadow;
	Shadow.BeginTick();
	for (int32 Id = 1; Id <= Shadow.MaxPredictions + 7; ++Id)
		Shadow.Predict(Id, ETsRepRelevancyOutcome::MissingPlayerLocationReject);
	TestEqual(TEXT("Bounded storage"), Shadow.Predictions.Num(), Shadow.MaxPredictions);
	TestEqual(TEXT("Overflow coverage loss is explicit"), Shadow.StorageOverflow, 7);
	Shadow.Observe(1, ETsRepRelevancyOutcome::MissingPlayerLocationReject, false);
	Shadow.Observe(2, ETsRepRelevancyOutcome::BlockedAll, false);
	Shadow.Observe(3, ETsRepRelevancyOutcome::ParentInheritedRelevant, true); // Inject a same-pass false prediction.
	Shadow.Observe(4, ETsRepRelevancyOutcome::Count, false); // Missing/invalid GUID.
	Shadow.FinishPlayer();
	TestTrue(TEXT("Shadow funnel includes every prediction"), Shadow.IsClosed());
	TestEqual(TEXT("Relevant false prediction recorded"), Shadow.ActualRelevant, 1);
	TestEqual(TEXT("Newly-relevant false prediction recorded"), Shadow.ActualNewlyRelevant, 1);
	TestEqual(TEXT("Changed reasons recorded"), Shadow.ReasonChanged, 2);
	Shadow.Predict(3, ETsRepRelevancyOutcome::OwnerOnlyReject); // Same ID, next player/session.
	Shadow.Observe(3, ETsRepRelevancyOutcome::OwnerOnlyReject, false);
	TestTrue(TEXT("No stale prediction crosses player boundary"), Shadow.IsClosed());
	Shadow.BeginTick();
	TestTrue(TEXT("Next tick clears state without retaining object references"), Shadow.IsClosed());
	TestEqual(TEXT("Next tick resets totals"), Shadow.Predicted, 0);

	FTsRepArchiveWriteOutcomeCounts Counts;
	using O = ETsRepArchivePushOutcome;
	Counts.Record(O::SerializedQueued); Counts.Record(O::SerializedDedupSuppressed); Counts.Record(O::SerializedQueueRejected);
	TestTrue(TEXT("Attempt and serialized funnels close with rejection"), Counts.IsAttemptFunnelClosed(3) && Counts.IsSerializedFunnelClosed());
	TestEqual(TEXT("Rejected is not counted queued"), Counts.Queued, 1);
	TestEqual(TEXT("Queue rejection is visible"), Counts.QueueRejected, 1);
	TestEqual(TEXT("Dedup cannot hide rejection"), int32(MergeArchivePushOutcome(O::SerializedQueueRejected, O::SerializedDedupSuppressed)), int32(O::SerializedQueueRejected));
	TestEqual(TEXT("An accepted destination retains attempt-level precedence"), int32(MergeArchivePushOutcome(O::SerializedQueued, O::SerializedQueueRejected)), int32(O::SerializedQueued));
	return true;
}
#endif
