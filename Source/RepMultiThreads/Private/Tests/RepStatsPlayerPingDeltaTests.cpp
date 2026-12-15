// Copyright 2026 Mickie Zhou. All Rights Reserved.

// Automation tests for bounded player ping/location delta updates.
// Console shortcut: Automation RunTests RepMultiThreads.PlayerPingDelta

#include "Misc/AutomationTest.h"
#include "RepStatsPlayerPingDelta.h"

namespace
{
	FRepStatsPlayerPingState MakePlayerState(const uint8 Ping, const int32 X = 0, const bool bHasLocation = false)
	{
		FRepStatsPlayerPingState State;
		State.Ping = Ping;
		State.Location = FIntVector(X, X + 1, X + 2);
		State.bHasLocation = bHasLocation;
		return State;
	}

	TMap<uint64, FRepStatsPlayerPingState> MakePlayers(const int32 Count, const uint8 PingOffset = 0)
	{
		TMap<uint64, FRepStatsPlayerPingState> Players;
		for (int32 Index = 1; Index <= Count; ++Index)
		{
			Players.Add(static_cast<uint64>(Index), MakePlayerState(static_cast<uint8>(PingOffset + Index), Index, true));
		}
		return Players;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FRepStatsPlayerPingDelta_BoundedAndCoalesced,
	"RepMultiThreads.PlayerPingDelta.BoundedAndCoalesced",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FRepStatsPlayerPingDelta_BoundedAndCoalesced::RunTest(const FString&)
{
	FRepStatsPlayerPingDeltaState State;
	TMap<uint64, FRepStatsPlayerPingState> Players = MakePlayers(25);
	State.Reconcile(Players);

	FRepStatsPlayerPingDeltaBatch First = State.SelectBatch();
	TestEqual(TEXT("First batch is capped"), First.Num(), 10);
	State.CommitBatch(First);
	TestEqual(TEXT("Deferred players remain"), State.NumPending(), 15);

	Players.FindChecked(25).Ping = 99;
	State.Reconcile(Players);
	TestEqual(TEXT("Repeated dirty player remains coalesced"), State.NumPending(), 15);

	FRepStatsPlayerPingDeltaBatch Second = State.SelectBatch();
	TestEqual(TEXT("Second batch is capped"), Second.Num(), 10);
	State.CommitBatch(Second);
	FRepStatsPlayerPingDeltaBatch Third = State.SelectBatch();
	TestEqual(TEXT("Final batch drains remainder"), Third.Num(), 5);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FRepStatsPlayerPingDelta_LifecycleAndCancellation,
	"RepMultiThreads.PlayerPingDelta.LifecycleAndCancellation",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FRepStatsPlayerPingDelta_LifecycleAndCancellation::RunTest(const FString&)
{
	FRepStatsPlayerPingDeltaState State;
	TMap<uint64, FRepStatsPlayerPingState> Players;
	Players.Add(7, MakePlayerState(10));
	State.Reconcile(Players);
	Players.Reset();
	State.Reconcile(Players);
	TestEqual(TEXT("Unpublished join then leave cancels"), State.NumPending(), 0);

	Players = MakePlayers(3);
	State.CommitSnapshot(Players);
	Players.Remove(2);
	State.Reconcile(Players);
	FRepStatsPlayerPingDeltaBatch Batch = State.SelectBatch();
	TestEqual(TEXT("Published disconnect creates tombstone"), Batch.RemovedPlayerIds.Num(), 1);
	TestEqual(TEXT("Correct player is removed"), Batch.RemovedPlayerIds[0], static_cast<uint64>(2));

	Players.Add(2, MakePlayerState(77));
	State.Reconcile(Players);
	Batch = State.SelectBatch();
	TestEqual(TEXT("Reconnect replaces pending removal"), Batch.RemovedPlayerIds.Num(), 0);
	TestEqual(TEXT("Reconnect becomes upsert"), Batch.Upserts.Num(), 1);
	TestEqual(TEXT("Reconnect carries latest value"), Batch.Upserts[0].State.Ping, static_cast<uint8>(77));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FRepStatsPlayerPingDelta_FairPriorityAndSnapshot,
	"RepMultiThreads.PlayerPingDelta.FairPriorityAndSnapshot",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FRepStatsPlayerPingDelta_FairPriorityAndSnapshot::RunTest(const FString&)
{
	FRepStatsPlayerPingDeltaState State;
	TMap<uint64, FRepStatsPlayerPingState> Baseline = MakePlayers(5);
	State.CommitSnapshot(Baseline);

	TMap<uint64, FRepStatsPlayerPingState> Current = Baseline;
	for (int32 Index = 1; Index <= 5; ++Index)
	{
		Current.FindChecked(Index).Ping += 20;
	}
	for (int32 Index = 100; Index < 110; ++Index)
	{
		Current.Add(Index, MakePlayerState(50));
	}
	State.Reconcile(Current);
	FRepStatsPlayerPingDeltaBatch Batch = State.SelectBatch();
	TestEqual(TEXT("Mixed batch is capped"), Batch.Num(), 10);

	int32 OrdinaryUpdates = 0;
	for (const FRepStatsPlayerPingUpsert& Upsert : Batch.Upserts)
	{
		OrdinaryUpdates += Upsert.PlayerId < 100 ? 1 : 0;
	}
	TestTrue(TEXT("Ordinary updates make progress"), OrdinaryUpdates >= 2);

	int32 NewPlayersInBatch = 0;
	for (const FRepStatsPlayerPingUpsert& Upsert : Batch.Upserts)
	{
		NewPlayersInBatch += Upsert.PlayerId >= 100 ? 1 : 0;
	}
	TestTrue(TEXT("Lifecycle changes retain priority"), NewPlayersInBatch >= 8);

	State.CommitSnapshot(Current);
	TestEqual(TEXT("Snapshot supersedes pending mutations"), State.NumPending(), 0);
	State.Reconcile(Current);
	TestTrue(TEXT("Unchanged snapshot creates no delta"), State.SelectBatch().IsEmpty());
	TestEqual(TEXT("Sequence starts at one"), State.NextSequence(), static_cast<uint64>(1));
	TestEqual(TEXT("Sequence increments per emitted frame"), State.NextSequence(), static_cast<uint64>(2));
	return true;
}
