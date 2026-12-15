// Copyright 2026 Mickie Zhou. All Rights Reserved.

// TsRepRelevancyBatchTests.cpp
// Automation tests for the player/object relevancy batch (ServerSavePlayerObjRelevancy ->
// ServerTickSavePlayerObjRelevancy).
//
// Regression context: the two batch sets used to be `static thread_local`. Producers run on several
// threads -- the game thread (FTsRepInstance::SavePlayerActorRelevancy, which asserts
// IsInGameThread) and the rep thread handling Msg_NetGUIDNotAck -- while the only flush call site is
// FTsRepRunnable::Tick, which runs on the Variables rep thread. Every non-Variables producer's
// entries were therefore stranded in its own TLS slot: relevancy never reached the obj/player
// threads, NetGUID NotAck recovery never ran, and the sets grew without bound. The check() in
// ServerSavePlayerObjRelevancy did not catch it because IsTriggerEnabled() tests the target
// runnable's FunTriggers bitmask, not the calling thread.
//
// The cross-thread visibility test below is the one that actually pins that bug: it writes from
// worker threads and drains from another, which a thread_local container fails by construction.
//
// Run via Session Frontend:  Automation > RepMultiThreads.RelevancyBatch.*
// Console shortcut:          Automation RunTests RepMultiThreads.RelevancyBatch

#include "Misc/AutomationTest.h"
#include "TsRep.h"
#include "Async/ParallelFor.h"

// Production routing helper (not exported via header).
extern void RouteRelevancyToBatch(
	TThreadSafeSetRW<FTsRepPlayerObjRelevancyRoute>& OrdinaryBatch,
	TThreadSafeSetRW<FTsRepPlayerObjRelevancyRoute>& ForcedBatch,
	const FTsRepPlayerObjRelevancyRoute& RelevancyRoute,
	bool bForceNewlyAdded);
extern bool ShouldQueueObjectPropertyResend(TMap<FUInt96, double>& LastPushTimes, const FUInt96& Key,
	double CurrentTimeSeconds, double CacheThresholdSeconds, bool bBypassResendCache);
extern ETsRepFunType GetTriggerTypeByUniqueId(int32 InUniqueId);
extern void QueueFailedPropertyRetry(
	TArray<TPair<ETsRepFunType, FServerResendObjectPropertiesData>>& Retries,
	TMap<FUInt96, double>& RecentSends,
	ETsRepFunType PlayerTier, FServerResendObjectPropertiesData Failed);

namespace
{
	FUInt96 MakeKey(const uint64 PlayerId, const uint32 ObjId)
	{
		return FUInt96(PlayerId, ObjId);
	}

	FTsRepPlayerObjRelevancyRoute MakeRoute(
		const uint64 PlayerId,
		const uint32 ObjId,
		const uint64 EndpointGeneration = 0,
		const uint64 PrimarySessionToken = 0)
	{
		return { MakeKey(PlayerId, ObjId), EndpointGeneration, PrimarySessionToken };
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepRelevancyBatch_ForcedSupersedesOrdinary,
	"RepMultiThreads.RelevancyBatch.ForcedSupersedesOrdinary",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepRelevancyBatch_ForcedSupersedesOrdinary::RunTest(const FString&)
{
	TThreadSafeSetRW<FTsRepPlayerObjRelevancyRoute> Ordinary(4);
	TThreadSafeSetRW<FTsRepPlayerObjRelevancyRoute> Forced(4);

	const FTsRepPlayerObjRelevancyRoute Key =
		MakeRoute(0x1122334455667788ull, 4242, 17, 23);

	// Ordinary first, then forced: the key must move out of the ordinary batch so it is not sent
	// twice, once with the wrong bForceNewlyAdded flag.
	RouteRelevancyToBatch(Ordinary, Forced, Key, false);
	TestEqual(TEXT("Ordinary holds the key after a non-forced add"), Ordinary.Num(), 1);
	TestEqual(TEXT("Forced is empty after a non-forced add"), Forced.Num(), 0);

	RouteRelevancyToBatch(Ordinary, Forced, Key, true);
	TestEqual(TEXT("Ordinary no longer holds the key after the forced add"), Ordinary.Num(), 0);
	TestEqual(TEXT("Forced holds the key"), Forced.Num(), 1);
	TestTrue(TEXT("Forced contains the exact key"), Forced.Contains(Key));

	// A later ordinary add must NOT downgrade the pending forced entry.
	RouteRelevancyToBatch(Ordinary, Forced, Key, false);
	TestEqual(TEXT("Ordinary stays empty while a forced entry is pending"), Ordinary.Num(), 0);
	TestEqual(TEXT("Forced still holds the key"), Forced.Num(), 1);

	// Repeated forced adds (repeated Msg_NetGUIDNotAck for the same object) dedup.
	RouteRelevancyToBatch(Ordinary, Forced, Key, true);
	TestEqual(TEXT("Repeated forced adds dedup"), Forced.Num(), 1);

	// A different object for the same player is an independent entry.
	RouteRelevancyToBatch(
		Ordinary, Forced, MakeRoute(0x1122334455667788ull, 4243, 17, 23), false);
	TestEqual(TEXT("A different object routes to ordinary independently"), Ordinary.Num(), 1);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepRelevancyBatch_DrainClearsAndPreservesKeys,
	"RepMultiThreads.RelevancyBatch.DrainClearsAndPreservesKeys",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepRelevancyBatch_DrainClearsAndPreservesKeys::RunTest(const FString&)
{
	TThreadSafeSetRW<FTsRepPlayerObjRelevancyRoute> Ordinary(4);
	TThreadSafeSetRW<FTsRepPlayerObjRelevancyRoute> Forced(4);

	// Distinct player/object pairs, including ids above 32 bits so the 96-bit packing is covered.
	TSet<FUInt96> Expected;
	for (uint32 i = 0; i < 64; ++i)
	{
		const FUInt96 Key = MakeKey(0xFFFFFFFF00000000ull + i, 1000 + i);
		Expected.Add(Key);
		RouteRelevancyToBatch(
			Ordinary, Forced,
			FTsRepPlayerObjRelevancyRoute { Key, 100 + i, 200 + i }, false);
	}
	TestEqual(TEXT("All distinct keys are held"), Ordinary.Num(), 64);

	const TArray<FTsRepPlayerObjRelevancyRoute> Drained = Ordinary.DrainToArray();
	TestEqual(TEXT("Drain returns every key"), Drained.Num(), 64);
	TestEqual(TEXT("Drain empties the batch"), Ordinary.Num(), 0);

	// Keys must survive the round-trip intact -- the consumer unpacks player id from Mid<<32|Low and
	// object id from High, so a mangled key would silently target the wrong player or object.
	bool bAllPreserved = true;
	bool bAllRoutesPreserved = true;
	for (const FTsRepPlayerObjRelevancyRoute& Route : Drained)
	{
		if (!Expected.Contains(Route.RelevancyKey))
		{
			bAllPreserved = false;
			break;
		}
		const uint32 ItemIndex = Route.RelevancyKey.GetHigh() - 1000;
		if (Route.EndpointGeneration != 100 + ItemIndex ||
			Route.PrimarySessionToken != 200 + ItemIndex)
		{
			bAllRoutesPreserved = false;
		}
	}
	TestTrue(TEXT("Every drained key matches an expected key"), bAllPreserved);
	TestTrue(TEXT("Every drained key retains its authorizing route"), bAllRoutesPreserved);

	// Re-verify the consumer's unpacking of one known key.
	const FUInt96 Probe = MakeKey(0xFFFFFFFF00000005ull, 1005);
	const uint64 UnpackedPlayer = static_cast<uint64>(Probe.GetMid()) << 32 | Probe.GetLow();
	TestEqual(TEXT("Player id unpacks to the original value"), UnpackedPlayer, 0xFFFFFFFF00000005ull);
	TestEqual(TEXT("Object id unpacks to the original value"), Probe.GetHigh(), 1005u);

	TestEqual(TEXT("Draining an empty batch yields nothing"), Ordinary.DrainToArray().Num(), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepRelevancyBatch_CrossThreadVisibility,
	"RepMultiThreads.RelevancyBatch.CrossThreadVisibility",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepRelevancyBatch_CrossThreadVisibility::RunTest(const FString&)
{
	// The regression guard. Production writes from the game thread and from the NotAck rep thread,
	// then drains from the Variables rep thread. With thread_local storage the drain below sees zero
	// entries; with process-wide storage it sees all of them.
	TThreadSafeSetRW<FTsRepPlayerObjRelevancyRoute> Ordinary(4);
	TThreadSafeSetRW<FTsRepPlayerObjRelevancyRoute> Forced(4);

	constexpr int32 ProducerCount = 8;
	constexpr int32 PerProducer = 32;

	ParallelFor(ProducerCount, [&Ordinary, &Forced](const int32 ProducerIndex)
	{
		for (int32 i = 0; i < PerProducer; ++i)
		{
			const uint64 PlayerId = 0x2000000000000000ull + static_cast<uint64>(ProducerIndex);
			const uint32 ObjId = static_cast<uint32>(ProducerIndex * PerProducer + i);
			// Alternate forced / ordinary so both batches receive cross-thread writes. Keys are
			// disjoint per producer, so no add races with a supersede for the same key.
			RouteRelevancyToBatch(
				Ordinary,
				Forced,
				MakeRoute(PlayerId, ObjId, 1000 + ProducerIndex, 2000 + ProducerIndex),
				(i % 2) == 0);
		}
	});

	const int32 TotalWritten = ProducerCount * PerProducer;
	const TArray<FTsRepPlayerObjRelevancyRoute> DrainedOrdinary = Ordinary.DrainToArray();
	const TArray<FTsRepPlayerObjRelevancyRoute> DrainedForced = Forced.DrainToArray();

	// Every write from every producer thread must be visible to the draining thread. This is the
	// assertion that fails outright (0 == 0 drained) if the batches are ever made thread_local again.
	TestEqual(TEXT("Forced entries written on other threads are all visible to the drain"),
		DrainedForced.Num(), TotalWritten / 2);
	TestEqual(TEXT("Ordinary entries written on other threads are all visible to the drain"),
		DrainedOrdinary.Num(), TotalWritten / 2);
	TestEqual(TEXT("No entry is lost or duplicated across both batches"),
		DrainedOrdinary.Num() + DrainedForced.Num(), TotalWritten);

	TestEqual(TEXT("Both batches are empty after the drain"), Ordinary.Num() + Forced.Num(), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepRelevancyBatch_RetryPreservesPlayerTier,
	"RepMultiThreads.RelevancyBatch.RetryPreservesPlayerTier",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepRelevancyBatch_RetryPreservesPlayerTier::RunTest(const FString&)
{
	constexpr ETsRepFunType Expected[] = { ERepFun_ObjPlayer_Tier1, ERepFun_ObjPlayer_Tier2,
		ERepFun_ObjPlayer_Tier3, ERepFun_ObjPlayer_TierMax, ERepFun_ObjPlayer_Tier1 };
	TArray<TPair<ETsRepFunType, FServerResendObjectPropertiesData>> Retries;
	TMap<FUInt96, double> RecentSends;
	const FUInt96 OtherPair = MakeKey(99, 42);
	RecentSends.Add(OtherPair, 100.0);
	for (int32 Id = 0; Id < UE_ARRAY_COUNT(Expected); ++Id)
	{
		// An opaque player ID and a worker assignment are independent namespaces.
		const uint64 Player = 0x1122334455667788ull + 8 * Id;
		const FUInt96 Key = MakeKey(Player, 42);
		RecentSends.Add(Key, 100.0);
		const FServerResendObjectPropertiesData Failed{ Player, 42, Id, Player + 1, Player + 2 };
		QueueFailedPropertyRetry(Retries, RecentSends, GetTriggerTypeByUniqueId(Id), Failed);
		if (!TestEqual(TEXT("One retry for each failure"), Retries.Num(), Id + 1)) return false;
		const auto& Retry = Retries.Last();
		TestTrue(TEXT("Retry retains the owning worker"), Retry.Key == Expected[Id]);
		TestEqual(TEXT("Player"), Retry.Value.PlayerUniqueId, Player);
		TestEqual(TEXT("Object"), Retry.Value.ObjectUniqueId, Failed.ObjectUniqueId);
		TestEqual(TEXT("Retry budget advances once"), Retry.Value.RetryCount, Id + 1);
		TestEqual(TEXT("Generation"), Retry.Value.EndpointGeneration, Failed.EndpointGeneration);
		TestEqual(TEXT("Session"), Retry.Value.PrimarySessionToken, Failed.PrimarySessionToken);
		TestFalse(TEXT("Failed serialization cannot throttle its own retry"), RecentSends.Contains(Key));
		TestTrue(TEXT("Other recipients stay throttled"), RecentSends.Contains(OtherPair));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepRelevancyBatch_ExplicitRecoveryBypassesResendCache,
	"RepMultiThreads.RelevancyBatch.ExplicitRecoveryBypassesResendCache",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepRelevancyBatch_ExplicitRecoveryBypassesResendCache::RunTest(const FString&)
{
	TMap<FUInt96, double> LastPushTimes;
	const FUInt96 Key = MakeKey(0x1122334455667788ull, 4242);

	TestTrue(TEXT("The initial send is accepted"),
		ShouldQueueObjectPropertyResend(LastPushTimes, Key, 100.0, 10.0, false));
	TestFalse(TEXT("A routine duplicate inside the cache window is suppressed"),
		ShouldQueueObjectPropertyResend(LastPushTimes, Key, 101.0, 10.0, false));
	TestEqual(TEXT("A suppressed duplicate does not move the cache window"), LastPushTimes.FindChecked(Key), 100.0);

	TestTrue(TEXT("An explicit client recovery bypasses the fresh initial-send cache"),
		ShouldQueueObjectPropertyResend(LastPushTimes, Key, 101.0, 10.0, true));
	TestEqual(TEXT("Accepted recovery starts a new duplicate-send window"), LastPushTimes.FindChecked(Key), 101.0);
	TestFalse(TEXT("Routine duplicates remain throttled after recovery"),
		ShouldQueueObjectPropertyResend(LastPushTimes, Key, 105.0, 10.0, false));
	TestTrue(TEXT("Routine resend is accepted after the window expires"),
		ShouldQueueObjectPropertyResend(LastPushTimes, Key, 111.0, 10.0, false));

	return true;
}
