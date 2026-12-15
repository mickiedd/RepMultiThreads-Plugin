// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS
#include "Async/Async.h"
#include "HAL/Event.h"
#include "HAL/PlatformProcess.h"
#include "TsRep.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepEndpointLifecycle_ConcurrentPublication,
	"RepMultiThreads.IPv6.Lifecycle.ConcurrentPublication",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepEndpointLifecycle_ConcurrentPublication::RunTest(const FString&)
{
	// Race same-primary endpoint publication (T01), then race publication against
	// primary replacement (T03), using the actual lifecycle lock and maps.
	for (int32 Iteration = 0; Iteration != 64; ++Iteration)
	{
		const bool bReplacePrimary = Iteration >= 32;
		const uint64 NewToken = bReplacePrimary ? 20 : 10;
		auto Cache = MakeUnique<FTsRepCache>();
		constexpr uint64 Player = 0xDEADBEEF98765432ull;
		Cache->RegisterPrimarySession(Player, 10, FGuid(1, 2, 3, 4));
		Cache->TryPublishEndpointRoute(Player, 10, 100, 900);
		FEvent* Start = FPlatformProcess::GetSynchEventFromPool(true);
		auto OldPrimary = Async(EAsyncExecution::Thread, [&]
		{
			Start->Wait();
			return Cache->TryPublishEndpointRoute(Player, 10, 101, 901);
		});
		auto NewPrimary = Async(EAsyncExecution::Thread, [&]
		{
			Start->Wait();
			return (!bReplacePrimary || Cache->RegisterPrimarySession(Player, NewToken, FGuid(5, 6, 7, 8))) &&
				Cache->TryPublishEndpointRoute(Player, NewToken, 102, 902);
		});
		Start->Trigger();
		OldPrimary.Get(); // Either ordering is valid; neither may replace the successor.
		TestTrue(TEXT("Newer route always publishes"), NewPrimary.Get());
		FPlatformProcess::ReturnSynchEventToPool(Start);
		uint64 WireSession = 0;
		TestTrue(TEXT("Successor route owns the stored wire session"),
			Cache->TryGetActiveEndpointWireSessionId(Player, 102, NewToken, WireSession));
		TestEqual(TEXT("Admission nonce is stored independently from generation"), WireSession, uint64(902));
		TestFalse(TEXT("Lower generation cannot overwrite the winner"),
			Cache->TryPublishEndpointRoute(Player, NewToken, 101, 901));
		TestFalse(TEXT("Same-generation conflicting wire session is rejected"),
			Cache->TryPublishEndpointRoute(Player, NewToken, 102, 999));
		if (bReplacePrimary)
		{
			TestFalse(TEXT("Old primary cannot publish even a higher generation"),
				Cache->TryPublishEndpointRoute(Player, 10, 103, 903));
			TestFalse(TEXT("Late primary cleanup cannot retire the replacement"),
				Cache->BeginPrimarySessionCleanup(Player, 10));
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepEndpointLifecycle_DelayedWorkAfterFailure,
	"RepMultiThreads.IPv6.Lifecycle.DelayedWorkAfterFailure",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepEndpointLifecycle_DelayedWorkAfterFailure::RunTest(const FString&)
{
	auto Cache = MakeUnique<FTsRepCache>();
	constexpr uint64 Player = 0xF0123456789ABCDEull;
	Cache->RegisterPrimarySession(Player, 70, FGuid(1, 2, 3, 4));
	TestFalse(TEXT("A zero wire session cannot be published"),
		Cache->TryPublishEndpointRoute(Player, 70, 1, 0));
	Cache->TryPublishEndpointRoute(Player, 70, 1, 700);
	TestTrue(TEXT("Partial worker installation tombstones the authoritative route"),
		Cache->BeginEndpointRouteRemoval(Player, 1, 70));
	int32 Effects = 0;
	TestFalse(TEXT("Failed route cannot send queued packets"),
		Cache->TryExecuteEndpointRouteActive(Player, 1, 70, [&] { ++Effects; }));
	TestTrue(TEXT("Retry publishes a fresh generation and wire session"),
		Cache->TryPublishEndpointRoute(Player, 70, 2, 701));
	TestFalse(TEXT("Delayed worker-add/send/resend lease cannot target the successor"),
		Cache->TryExecuteEndpointRouteActive(Player, 1, 70, [&] { ++Effects; }));
	TestFalse(TEXT("Delayed exact socket removal cannot target the successor"),
		Cache->TryExecuteExactEndpointRouteRemoving(Player, 1, 70, [&] { ++Effects; }));
	TestFalse(TEXT("Delayed player-state cleanup cannot target the successor"),
		Cache->TryExecuteEndpointRouteCleanup(Player, 1, 70, 70, [&](uint64) { ++Effects; }));
	TestFalse(TEXT("Delayed timeout cannot tombstone the successor"),
		Cache->BeginEndpointRouteRemoval(Player, 1, 70));
	TestFalse(TEXT("Pre-route RPC cannot cross a same-primary rebind"),
		Cache->TryExecuteTargetedRPCSession(Player, 0, 70, [&](uint64, bool) { ++Effects; }));
	TestFalse(TEXT("Old route RPC cannot cross a same-primary rebind"),
		Cache->TryExecuteTargetedRPCSession(Player, 1, 70, [&](uint64, bool) { ++Effects; }));
	TestEqual(TEXT("No stale effect ran"), Effects, 0);
	TestTrue(TEXT("Current route still executes its own work"),
		Cache->TryExecuteEndpointRouteActive(Player, 2, 70, [&] { ++Effects; }));
	TestEqual(TEXT("Only successor effect ran"), Effects, 1);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepEndpointLifecycle_InvalidRegistryEndpoint,
	"RepMultiThreads.IPv6.Lifecycle.InvalidRegistryEndpoint",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepEndpointLifecycle_InvalidRegistryEndpoint::RunTest(const FString&)
{
	// This type owns a TLS slot; use its production singleton lifetime rather than
	// constructing a stack object whose destructor would invalidate an unowned slot.
	FServerBroadcastClientsData& Clients = FServerBroadcastClientsData::Get();
	const int32 InitialCount = Clients.Num();
	constexpr uint64 Player = 0xEFFE123456789ABCull;
	if (!TestFalse(TEXT("Fixture player is not already registered"), Clients.Contains(Player))) return false;
	TestFalse(TEXT("Invalid typed endpoint fails before inserting a client"),
		Clients.Add(Player, 1, FTsRepEndpointKey(), 1, 1));
	TestEqual(TEXT("Failed endpoint did not pollute registry"), Clients.Num(), InitialCount);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepEndpointLifecycle_RPCDispatchPublicationQuiesce,
	"RepMultiThreads.IPv6.Lifecycle.RPCDispatchPublicationQuiesce",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepEndpointLifecycle_RPCDispatchPublicationQuiesce::RunTest(const FString&)
{
	auto Cache = MakeUnique<FTsRepCache>();
	constexpr uint64 Player = 0xD00D123456789ABCull;
	TestTrue(TEXT("Primary registered"), Cache->RegisterPrimarySession(Player, 10, FGuid(1, 2, 3, 4)));
	TestTrue(TEXT("Initial route published"), Cache->TryPublishEndpointRoute(Player, 10, 100, 900));
	TestTrue(TEXT("First handler begins on exact route"), Cache->TryBeginRPCDispatch(Player, 100, 10));
	TestTrue(TEXT("Second handler begins before quiesce"), Cache->TryBeginRPCDispatch(Player, 100, 10));
	TestTrue(TEXT("Replacement proof is retained while handlers execute"),
		Cache->PrepareEndpointRoutePublication(Player, 10, 101, 100, 10) ==
		FTsRepCache::ERPCPublicationGate::Deferred);
	TestFalse(TEXT("Quiesce denies another old-route handler"), Cache->TryBeginRPCDispatch(Player, 100, 10));
	TestFalse(TEXT("Direct route publication cannot bypass in-flight permits"),
		Cache->TryPublishEndpointRoute(Player, 10, 101, 901));
	TestFalse(TEXT("First handler completion does not release replacement"),
		Cache->EndRPCDispatch(Player, 100, 10));
	TestTrue(TEXT("Replacement remains deferred until every handler exits"),
		Cache->PrepareEndpointRoutePublication(Player, 10, 101, 100, 10) ==
		FTsRepCache::ERPCPublicationGate::Deferred);
	TestTrue(TEXT("Last handler completion makes replacement eligible"),
		Cache->EndRPCDispatch(Player, 100, 10));
	TestTrue(TEXT("Retained exact proof is now ready"),
		Cache->PrepareEndpointRoutePublication(Player, 10, 101, 100, 10) ==
		FTsRepCache::ERPCPublicationGate::Ready);
	TestTrue(TEXT("Successor commits over captured predecessor"),
		Cache->TryPublishEndpointRoute(Player, 10, 101, 901, nullptr, 100, 10));
	TestFalse(TEXT("Queued predecessor handler cannot start after commit"),
		Cache->TryBeginRPCDispatch(Player, 100, 10));
	TestTrue(TEXT("Successor handler can start"), Cache->TryBeginRPCDispatch(Player, 101, 10));
	TestFalse(TEXT("Successor completion has no pending handoff"), Cache->EndRPCDispatch(Player, 101, 10));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepEndpointLifecycle_RPCDispatchRemovalInvalidatesProof,
	"RepMultiThreads.IPv6.Lifecycle.RPCDispatchRemovalInvalidatesProof",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepEndpointLifecycle_RPCDispatchRemovalInvalidatesProof::RunTest(const FString&)
{
	auto Cache = MakeUnique<FTsRepCache>();
	constexpr uint64 Player = 0xC00D123456789ABCull;
	Cache->RegisterPrimarySession(Player, 10, FGuid(1, 2, 3, 4));
	Cache->TryPublishEndpointRoute(Player, 10, 100, 900);
	TestTrue(TEXT("Handler begins"), Cache->TryBeginRPCDispatch(Player, 100, 10));
	TestTrue(TEXT("New proof is retained"),
		Cache->PrepareEndpointRoutePublication(Player, 10, 101, 100, 10) ==
		FTsRepCache::ERPCPublicationGate::Deferred);
	TestTrue(TEXT("Exact route removal tombstones the predecessor"),
		Cache->BeginEndpointRouteRemoval(Player, 100, 10));
	TestTrue(TEXT("Last permit drains"), Cache->EndRPCDispatch(Player, 100, 10));
	TestTrue(TEXT("Removal invalidates retained proof before continuation"),
		Cache->PrepareEndpointRoutePublication(Player, 10, 101, 100, 10) ==
		FTsRepCache::ERPCPublicationGate::Rejected);
	TestFalse(TEXT("Captured proof cannot publish after removal"),
		Cache->TryPublishEndpointRoute(Player, 10, 101, 901, nullptr, 100, 10));

	constexpr uint64 OtherPlayer = 0xB00D123456789ABCull;
	Cache->RegisterPrimarySession(OtherPlayer, 20, FGuid(5, 6, 7, 8));
	Cache->TryPublishEndpointRoute(OtherPlayer, 20, 200, 902);
	TestTrue(TEXT("Other handler begins"), Cache->TryBeginRPCDispatch(OtherPlayer, 200, 20));
	TestTrue(TEXT("Other proof is retained"),
		Cache->PrepareEndpointRoutePublication(OtherPlayer, 20, 201, 200, 20) ==
		FTsRepCache::ERPCPublicationGate::Deferred);
	TestTrue(TEXT("Primary cleanup invalidates retained proof"),
		Cache->BeginPrimarySessionCleanup(OtherPlayer, 20));
	TestFalse(TEXT("Same-ID successor primary cannot register during old handler"),
		Cache->RegisterPrimarySession(OtherPlayer, 21, FGuid(9, 10, 11, 12)));
	Cache->EndRPCDispatch(OtherPlayer, 200, 20);
	TestTrue(TEXT("Cleaned primary proof cannot resume"),
		Cache->PrepareEndpointRoutePublication(OtherPlayer, 20, 201, 200, 20) ==
		FTsRepCache::ERPCPublicationGate::Rejected);
	TestFalse(TEXT("Cleaned primary proof cannot commit"),
		Cache->TryPublishEndpointRoute(OtherPlayer, 20, 201, 903, nullptr, 200, 20));
	TestTrue(TEXT("Fresh primary can register after old handler completes"),
		Cache->RegisterPrimarySession(OtherPlayer, 21, FGuid(9, 10, 11, 12)));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepEndpointLifecycle_RPCDispatchAbortReopensRoute,
	"RepMultiThreads.IPv6.Lifecycle.RPCDispatchAbortReopensRoute",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepEndpointLifecycle_RPCDispatchAbortReopensRoute::RunTest(const FString&)
{
	auto Cache = MakeUnique<FTsRepCache>();
	constexpr uint64 Player = 0xA00D123456789ABCull;
	Cache->RegisterPrimarySession(Player, 10, FGuid(1, 2, 3, 4));
	Cache->TryPublishEndpointRoute(Player, 10, 100, 900);
	TestTrue(TEXT("Old handler starts"), Cache->TryBeginRPCDispatch(Player, 100, 10));
	TestTrue(TEXT("Candidate waits behind old handler"),
		Cache->PrepareEndpointRoutePublication(Player, 10, 101, 100, 10) ==
		FTsRepCache::ERPCPublicationGate::Deferred);
	Cache->CancelEndpointRoutePublication(Player, 100, 10);
	TestTrue(TEXT("Aborted candidate reopens old route without waiting"),
		Cache->TryBeginRPCDispatch(Player, 100, 10));
	TestFalse(TEXT("First completion has no retained publication"),
		Cache->EndRPCDispatch(Player, 100, 10));
	TestFalse(TEXT("Last completion has no retained publication"),
		Cache->EndRPCDispatch(Player, 100, 10));
	TestTrue(TEXT("Route remains usable after abort"), Cache->IsEndpointRouteActive(Player, 100, 10));
	TestTrue(TEXT("Replacement can quiesce again and publish"),
		Cache->PrepareEndpointRoutePublication(Player, 10, 101, 100, 10) ==
		FTsRepCache::ERPCPublicationGate::Ready);
	TestTrue(TEXT("Replacement commits"),
		Cache->TryPublishEndpointRoute(Player, 10, 101, 901, nullptr, 100, 10));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepEndpointLifecycle_PrimaryEndpointLookup,
	"RepMultiThreads.IPv6.Lifecycle.PrimaryEndpointLookup",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepEndpointLifecycle_PrimaryEndpointLookup::RunTest(const FString&)
{
	auto Cache = MakeUnique<FTsRepCache>();
	constexpr uint64 Player = 0xA11CE123456789ABull;
	FTsRepEndpointKey Found;
	TestFalse(TEXT("Unknown player has no primary endpoint"),
		Cache->TryGetPrimaryEndpointForDiagnostics(Player, Found));

	FTsRepEndpointKey IPv4;
	if (!TestTrue(TEXT("IPv4 primary fixture parses"),
		FTsRepEndpointKey::Parse(TEXT("198.51.100.42"), 49152, IPv4))) return false;
	TestTrue(TEXT("IPv4 primary registers"),
		Cache->RegisterPrimarySession(Player, 10, FGuid(1, 2, 3, 4), &IPv4));
	TestTrue(TEXT("Active primary endpoint can be looked up"),
		Cache->TryGetPrimaryEndpointForDiagnostics(Player, Found));
	TestTrue(TEXT("Lookup returns the primary IPv4 address and port"), Found == IPv4);

	constexpr uint64 NoEndpointPlayer = 0xA11CE123456789ACull;
	TestTrue(TEXT("Primary without a captured endpoint still registers"),
		Cache->RegisterPrimarySession(NoEndpointPlayer, 11, FGuid(5, 6, 7, 8)));
	TestFalse(TEXT("Primary without a captured endpoint has no diagnostic address"),
		Cache->TryGetPrimaryEndpointForDiagnostics(NoEndpointPlayer, Found));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepEndpointLifecycle_PrimaryEndpointLookupCleanup,
	"RepMultiThreads.IPv6.Lifecycle.PrimaryEndpointLookupCleanup",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepEndpointLifecycle_PrimaryEndpointLookupCleanup::RunTest(const FString&)
{
	auto Cache = MakeUnique<FTsRepCache>();
	constexpr uint64 Player = 0xA11CE123456789ADull;
	FTsRepEndpointKey IPv4;
	FTsRepEndpointKey IPv6;
	if (!TestTrue(TEXT("First primary fixture parses"),
		FTsRepEndpointKey::Parse(TEXT("203.0.113.9"), 50001, IPv4)) ||
		!TestTrue(TEXT("Successor primary IPv6 fixture parses"),
			FTsRepEndpointKey::Parse(TEXT("2001:db8::9"), 50002, IPv6))) return false;

	TestTrue(TEXT("First primary registers"),
		Cache->RegisterPrimarySession(Player, 10, FGuid(1, 2, 3, 4), &IPv4));
	TestTrue(TEXT("First primary cleanup succeeds"), Cache->BeginPrimarySessionCleanup(Player, 10));
	FTsRepEndpointKey Found;
	TestTrue(TEXT("Recently cleaned primary remains available for diagnostics"),
		Cache->TryGetPrimaryEndpointForDiagnostics(Player, Found));
	TestTrue(TEXT("Cleaned primary lookup retains its original port"), Found == IPv4);

	TestTrue(TEXT("IPv6 successor primary registers"),
		Cache->RegisterPrimarySession(Player, 20, FGuid(5, 6, 7, 8), &IPv6));
	TestFalse(TEXT("Stale primary cleanup cannot retire its successor"),
		Cache->BeginPrimarySessionCleanup(Player, 10));
	TestTrue(TEXT("Successor primary can be looked up"),
		Cache->TryGetPrimaryEndpointForDiagnostics(Player, Found));
	TestTrue(TEXT("Lookup returns successor IPv6 address and port"), Found == IPv6);

	Cache->ResetConnectionLifecycleState();
	TestFalse(TEXT("Lifecycle reset clears retained diagnostic endpoints"),
		Cache->TryGetPrimaryEndpointForDiagnostics(Player, Found));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepEndpointLifecycle_PrimaryEndpointFormatting,
	"RepMultiThreads.IPv6.Lifecycle.PrimaryEndpointFormatting",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepEndpointLifecycle_PrimaryEndpointFormatting::RunTest(const FString&)
{
	constexpr uint64 Player = 0xA11CE123456789AEull;
	FTsRepEndpointKey IPv6;
	if (!TestTrue(TEXT("IPv6 primary fixture parses"),
		FTsRepEndpointKey::Parse(TEXT("2001:db8::42"), 50003, IPv6))) return false;

	FString Address;
	uint16 Port = 999;
	FTsRepUtils::GetIPAndPortFromUniqueNumber(Player, Address, Port);
	TestEqual(TEXT("Unknown player keeps diagnostic fallback"), Address,
		FString::Printf(TEXT("PlayerId=%llu"), Player));
	TestEqual(TEXT("Unknown player has no port"), Port, static_cast<uint16>(0));
	TestEqual(TEXT("Unknown player string keeps diagnostic fallback"),
		FTsRepUtils::GetIPAndPortFromUniqueNumber(Player),
		FString::Printf(TEXT("PlayerId=%llu"), Player));

	FTsRepCache& Cache = FTsRep::Cache();
	if (!TestTrue(TEXT("Primary endpoint registers for helper lookup"),
		Cache.RegisterPrimarySession(Player, 10, FGuid(1, 2, 3, 4), &IPv6))) return false;
	FTsRepUtils::GetIPAndPortFromUniqueNumber(Player, Address, Port);
	TestEqual(TEXT("Split helper brackets IPv6 for existing host:port logs"), Address,
		FString::Printf(TEXT("[%s]"), *IPv6.ToAddressString()));
	TestEqual(TEXT("Split helper returns the actual port"), Port, IPv6.Port);
	TestEqual(TEXT("String helper formats the full endpoint"),
		FTsRepUtils::GetIPAndPortFromUniqueNumber(Player), IPv6.ToString());
	TestTrue(TEXT("Primary cleanup succeeds"), Cache.BeginPrimarySessionCleanup(Player, 10));
	TestEqual(TEXT("Queued disconnect diagnostics retain the primary endpoint"),
		FTsRepUtils::GetIPAndPortFromUniqueNumber(Player), IPv6.ToString());

	constexpr uint64 IPv4Player = 0xA11CE123456789AFull;
	FTsRepEndpointKey IPv4;
	if (!TestTrue(TEXT("IPv4 primary fixture parses"),
		FTsRepEndpointKey::Parse(TEXT("203.0.113.11"), 50004, IPv4))) return false;
	if (!TestTrue(TEXT("IPv4 primary registers for helper lookup"),
		Cache.RegisterPrimarySession(IPv4Player, 11, FGuid(5, 6, 7, 8), &IPv4))) return false;
	FTsRepUtils::GetIPAndPortFromUniqueNumber(IPv4Player, Address, Port);
	TestEqual(TEXT("Split helper returns the bare IPv4 address"), Address, IPv4.ToAddressString());
	TestEqual(TEXT("Split helper returns the IPv4 port"), Port, IPv4.Port);
	TestEqual(TEXT("String helper formats the IPv4 endpoint"),
		FTsRepUtils::GetIPAndPortFromUniqueNumber(IPv4Player), IPv4.ToString());
	TestTrue(TEXT("IPv4 primary cleanup succeeds"), Cache.BeginPrimarySessionCleanup(IPv4Player, 11));
	return true;
}
#endif
