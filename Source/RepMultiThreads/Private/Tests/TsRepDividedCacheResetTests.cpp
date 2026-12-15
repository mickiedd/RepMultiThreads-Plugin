// Copyright 2026 Mickie Zhou. All Rights Reserved.

// Automation tests for the server-side divided-packet resend cache
// (FServerSideClientInfo::CachedDividedPacketData).
//
// Covers the reconnect hazard behind the shipped crash: FTsRepInstance::GenerateDividedPacketId
// restarts a player's divided-ID watermark at 0 on UndoHandshake / DisconnectNow, but cached
// entries only leave the map on client ACK or a resend fetch. Anything the client never ACKed kept
// its slot, so a post-reset allocation eventually collided with a live key -- which used to trip an
// Ensure() and pay a multi-second FPlatformStackWalk::StackWalkAndDump on the replication thread.
//
// FServerSideClientInfo's constructor only assigns plain fields and the cache methods are pure
// map + FMemory operations, so no socket, world, or handshake is needed here.

#include "Misc/AutomationTest.h"
#include "Structs/ServerSideStructs.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace
{
	// Fills a buffer with a byte pattern derived from Seed so each cached payload is distinguishable.
	TArray<uint8> MakePayload(const uint8 Seed, const int32 Size)
	{
		TArray<uint8> Payload;
		Payload.Reserve(Size);
		for (int32 i = 0; i < Size; ++i)
		{
			Payload.Add(static_cast<uint8>(Seed + i));
		}
		return Payload;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepDividedCacheClearAllDropsEverythingTest,
	"RepMultiThreads.DividedCache.ClearAllDropsEverything",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepDividedCacheClearAllDropsEverythingTest::RunTest(const FString& Parameters)
{
	FServerSideClientInfo Info(1, 12345);

	const TArray<uint8> PayloadA = MakePayload(0x10, 64);
	const TArray<uint8> PayloadB = MakePayload(0x20, 64);
	Info.AddCachedDividedPacketData(1, PayloadA.GetData(), PayloadA.Num(), 0);
	Info.AddCachedDividedPacketData(2, PayloadB.GetData(), PayloadB.Num(), 0);
	TestEqual(TEXT("two packets cached before reset"), Info.GetCachedDividedPacketDataCount(), 2);

	// Mirrors what the watermark reset must now be paired with.
	Info.ClearAllCachedDividedPacketData(/*InUniquePlayerId*/ 12345);
	TestEqual(TEXT("cache empty after ClearAll"), Info.GetCachedDividedPacketDataCount(), 0);

	// The freed IDs must be reusable with no leftover entry, which is the whole point of the pairing:
	// a post-reset allocation of ID 1 now lands on a vacant slot.
	SIZE_T FetchedSize = 0;
	int32 FetchedRetry = 0;
	TestEqual(TEXT("cleared ID 1 no longer fetchable"),
		Info.FetchCachedDividedPacketData(1, FetchedSize, FetchedRetry).Num(), 0);

	// ClearAll on an already-empty cache is a no-op, not a crash (both reset command handlers can
	// reach it for a player that has no divided traffic at all).
	Info.ClearAllCachedDividedPacketData(12345);
	TestEqual(TEXT("ClearAll is idempotent"), Info.GetCachedDividedPacketDataCount(), 0);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepDividedCacheIdCollisionReplacesEntryTest,
	"RepMultiThreads.DividedCache.IdCollisionReplacesEntry",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepDividedCacheIdCollisionReplacesEntryTest::RunTest(const FString& Parameters)
{
	FServerSideClientInfo Info(2, 12346);

	// A watermark wrap (or a reset that skipped the cache purge) can still hand back an ID whose slot
	// is occupied. The add must then replace the stale payload -- not leak it, and not keep serving it.
	const TArray<uint8> StalePayload = MakePayload(0xA0, 32);
	const TArray<uint8> FreshPayload = MakePayload(0x05, 48);

	Info.AddCachedDividedPacketData(7, StalePayload.GetData(), StalePayload.Num(), 0);
	TestEqual(TEXT("stale entry cached"), Info.GetCachedDividedPacketDataCount(), 1);

	Info.AddCachedDividedPacketData(7, FreshPayload.GetData(), FreshPayload.Num(), 0);
	TestEqual(TEXT("collision did not grow the cache"), Info.GetCachedDividedPacketDataCount(), 1);

	// Fetch must return the NEW payload: the resend the client is waiting on is the fresh one.
	SIZE_T FetchedSize = 0;
	int32 FetchedRetry = 0;
	const TArray<uint8> Fetched = Info.FetchCachedDividedPacketData(7, FetchedSize, FetchedRetry);
	TestEqual(TEXT("fetched size matches the fresh payload"), Fetched.Num(), FreshPayload.Num());
	TestEqual(TEXT("OutDataSize matches the fresh payload"), static_cast<int32>(FetchedSize), FreshPayload.Num());
	TestTrue(TEXT("fetched bytes are the fresh payload, not the stale one"), Fetched == FreshPayload);

	// Fetch is fetch-once, so the slot is now free again.
	TestEqual(TEXT("cache empty after fetch"), Info.GetCachedDividedPacketDataCount(), 0);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepDividedCacheAckClearsOnlyThatIdTest,
	"RepMultiThreads.DividedCache.AckClearsOnlyThatId",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepDividedCacheAckClearsOnlyThatIdTest::RunTest(const FString& Parameters)
{
	FServerSideClientInfo Info(3, 12347);

	const TArray<uint8> PayloadA = MakePayload(0x30, 16);
	const TArray<uint8> PayloadB = MakePayload(0x40, 16);
	Info.AddCachedDividedPacketData(11, PayloadA.GetData(), PayloadA.Num(), 0);
	Info.AddCachedDividedPacketData(12, PayloadB.GetData(), PayloadB.Num(), 0);

	// Per-ID ACK clearing must stay narrow -- the ClearAll path added for the watermark reset must not
	// have widened it, or one ACK would drop every other player-pending packet.
	Info.ClearCachedDividedPacketData(999, 11);
	TestEqual(TEXT("only the acked entry was removed"), Info.GetCachedDividedPacketDataCount(), 1);

	SIZE_T FetchedSize = 0;
	int32 FetchedRetry = 0;
	TestEqual(TEXT("acked ID is gone"),
		Info.FetchCachedDividedPacketData(11, FetchedSize, FetchedRetry).Num(), 0);
	TestEqual(TEXT("unacked ID survives"),
		Info.FetchCachedDividedPacketData(12, FetchedSize, FetchedRetry).Num(), PayloadB.Num());

	// ACK for an ID that was never cached must be a silent no-op (duplicate ACKs are normal on a
	// lossy link, and the fetch-once resend path may already have removed the entry).
	Info.ClearCachedDividedPacketData(999, 4242);
	TestEqual(TEXT("unknown-ID ack is a no-op"), Info.GetCachedDividedPacketDataCount(), 0);

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
