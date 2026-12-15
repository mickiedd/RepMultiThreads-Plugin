// Copyright 2026 Mickie Zhou. All Rights Reserved.

#if WITH_DEV_AUTOMATION_TESTS

#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"
#include "Misc/CommandLine.h"
#include "HAL/IConsoleManager.h"
#include "TsRepPrimaryIPv6.h"
#include "TsRepSocket.h"
#include "GameNetDriver.h"
#include "GameNetConnection.h"
#include "SocketSubsystem.h"
#include "Sockets.h"
#include "UObject/StrongObjectPtr.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepPrimaryStartupScopeTest,
	"RepMultiThreads.IPv6.Primary.StartupAndScope", EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepPrimaryStartupScopeTest::RunTest(const FString& Parameters)
{
	IConsoleVariable* DisableIPv6 = IConsoleManager::Get().FindConsoleVariable(TEXT("net.DisableIPv6"));
	if (!TestNotNull(TEXT("engine IPv6 resolution gate exists"), DisableIPv6)) return false;
	const FName GateTag(TEXT("RepMultiThreads.PrimaryIPv6Startup"));
	const bool bSavedSecondaryIPv6 = TsRepSocket::IsIPv6Enabled();
	ON_SCOPE_EXIT { DisableIPv6->Unset(ECVF_SetByTemp, GateTag); };
	FString Error;
	DisableIPv6->Set(1, ECVF_SetByTemp, GateTag);
	TestTrue(TEXT("default startup keeps rollout unchanged"), TsRepPrimaryIPv6::PrepareStartup(false, false, FString(), Error));
	TestEqual(TEXT("default startup does not enable engine IPv6"), DisableIPv6->GetInt(), 1);
	for (const TCHAR* InvalidMultihome : {TEXT(""), TEXT("127.0.0.1"), TEXT("localhost"), TEXT("fe80::1"), TEXT("::ffff:127.0.0.1"), TEXT("fe80::1%eth0")})
	{
		TestFalse(TEXT("IPv6 DS requires explicit usable native bind"), TsRepPrimaryIPv6::PrepareStartup(true, false, InvalidMultihome, Error));
		TestTrue(TEXT("invalid startup has primary-specific reason"), Error.StartsWith(TEXT("TsRep.PrimaryIPv6RequiresMultihome")));
	}
	for (const TCHAR* Multihome : {TEXT("::"), TEXT("::1"), TEXT("fd00:c0de::1"), TEXT("fe80::1%7")})
	{
		TestTrue(TEXT("explicit numeric native IPv6 bind accepted"), TsRepPrimaryIPv6::PrepareStartup(true, false, Multihome, Error));
		TestEqual(TEXT("explicit primary startup enables engine IPv6"), DisableIPv6->GetInt(), 0);
	}
	TestTrue(TEXT("client may let resolver select local IPv6 bind"), TsRepPrimaryIPv6::PrepareStartup(true, true, FString(), Error));
	TestEqual(TEXT("primary startup leaves secondary rollout independent"), TsRepSocket::IsIPv6Enabled(), bSavedSecondaryIPv6);
	ISocketSubsystem* Subsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
	if (!TestNotNull(TEXT("platform subsystem exists"), Subsystem)) return false;

	// Exercise the same command line on both parsers. Unreal sees a valid
	// address and the plugin restores the explicit scope after adapter lookup.
	FString ScopedAddress;
	for (const TCHAR* Invalid : { TEXT("-Multihome=fe80::1%7"), TEXT("-Multihome=fe80::1 -TsRepPrimaryScope=0"),
		TEXT("-Multihome=fe80::1 -TsRepPrimaryScope=eth0"), TEXT("-Multihome=::1 -TsRepPrimaryScope=7"),
		TEXT("-Multihome=127.0.0.1 -TsRepPrimaryScope=7"), TEXT("-TsRepPrimaryScope=7") })
	{
		TestFalse(TEXT("invalid primary scope rejected before engine parsing"), TsRepPrimaryIPv6::ReadMultihome(Invalid, ScopedAddress, Error));
	}
	TSharedRef<FInternetAddr> EngineBind = Subsystem->CreateInternetAddr(FNetworkProtocolTypes::IPv4);
	{
		const FString SavedCommandLine(FCommandLine::Get());
		ON_SCOPE_EXIT { FCommandLine::Set(*SavedCommandLine); };
		FCommandLine::Set(TEXT("-Multihome=fe80::1 -TsRepPrimaryScope=7"));
		TestTrue(TEXT("numeric scope parsed separately"), TsRepPrimaryIPv6::ReadMultihome(FCommandLine::Get(), ScopedAddress, Error));
		TestEqual(TEXT("scope included in plugin bind address"), ScopedAddress, FString(TEXT("fe80::1%7")));
		TestTrue(TEXT("engine parses unscoped link-local address"), Subsystem->GetMultihomeAddress(EngineBind));
	}
	EngineBind->SetPort(7777);
	TestTrue(TEXT("numeric multihome scope restored"), TsRepPrimaryIPv6::ApplyMultihome(ScopedAddress, EngineBind, Error));
	FTsRepEndpointKey Restored;
	TestTrue(TEXT("restored bind converts to canonical endpoint"), FTsRepEndpointKey::FromInternetAddr(*EngineBind, Restored, true));
	TestEqual(TEXT("native interface index survives engine bind boundary"), Restored.ScopeId, uint32(7));
	TestEqual(TEXT("bind override preserves selected port"), Restored.Port, uint16(7777));
	TestTrue(TEXT("wildcard IPv6 is valid for listener only"), TsRepPrimaryIPv6::ApplyMultihome(TEXT("::"), EngineBind, Error));
	TestTrue(TEXT("wildcard selects IPv6 socket"), EngineBind->GetProtocolType() == FNetworkProtocolTypes::IPv6);
	TestFalse(TEXT("wildcard never becomes public endpoint"), FTsRepEndpointKey::FromInternetAddr(*EngineBind, Restored, true));
	TestFalse(TEXT("malformed scoped bind fails closed"), TsRepPrimaryIPv6::ApplyMultihome(TEXT("fe80::1%0"), EngineBind, Error));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepPrimarySocketSmokeTest,
	"RepMultiThreads.IPv6.Primary.DriverSocketAndConnectionSmoke",
	EAutomationTestFlags::ClientContext | EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)
bool FTsRepPrimarySocketSmokeTest::RunTest(const FString& Parameters)
{
	IConsoleVariable* DisableIPv6 = IConsoleManager::Get().FindConsoleVariable(TEXT("net.DisableIPv6"));
	if (!TestNotNull(TEXT("engine IPv6 gate exists"), DisableIPv6)) return false;
	const FName GateTag(TEXT("RepMultiThreads.PrimaryIPv6Socket"));
	ON_SCOPE_EXIT { DisableIPv6->Unset(ECVF_SetByTemp, GateTag); };
	DisableIPv6->Set(1, ECVF_SetByTemp, GateTag);
	FString Error, Evidence;
	if (!TestTrue(TEXT("primary IPv6 startup setting"), TsRepPrimaryIPv6::PrepareStartup(true, false, TEXT("::1"), Error))) return false;
	ISocketSubsystem* Subsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
	if (!TestNotNull(TEXT("platform socket subsystem"), Subsystem)) return false;
	TStrongObjectPtr<UGameNetDriver> Driver(NewObject<UGameNetDriver>());
	// Initialize engine connection bookkeeping/metrics without starting TsRep workers.
	if (!TestTrue(TEXT("engine connection bookkeeping initialized"),
		Driver->UNetDriver::InitBase(true, nullptr, FURL(), false, Error))) return false;
	Driver->PrimaryMultihomeAddress = TEXT("::1");
	Driver->bRequireTsRepPrimaryIPv6 = true;
	Driver->bExitOnBindFailure = false;
	// Start from the engine's default family to prove the project override selects IPv6 before
	// the real UIpNetDriver socket creation/bind, rather than testing a secondary socket helper.
	auto DefaultBind = Subsystem->CreateInternetAddr(FNetworkProtocolTypes::IPv4);
	DefaultBind->SetAnyAddress();
	FUniqueSocket Bound = Driver->CreateAndBindSocket(DefaultBind, 0, false, 65536, 65536, Error);
	if (!TestNotNull(*FString::Printf(TEXT("engine primary IPv6 bind: %s"), *Error), Bound.Get())) return false;
	// UIpConnection::InitBase takes a shared reference through FSocket::AsShared().
	// Match the IP driver's ownership transfer and preserve the socket subsystem deleter.
	const TSharedPtr<FSocket> Listener(Bound.Release(), FSocketDeleter(Bound.GetDeleter()));
	TestTrue(TEXT("DS listen address readback proves IPv6 before bootstrap"),
		TsRepPrimaryIPv6::ValidateListen(Listener.Get(), TEXT("::1"), true, Error, Evidence));
	TestTrue(TEXT("listen evidence contains actual IPv6 family"), Evidence.Contains(TEXT("listen_family=IPv6")));
	FUniqueSocket Peer = Driver->CreateAndBindSocket(DefaultBind, 0, false, 65536, 65536, Error);
	if (!TestNotNull(TEXT("isolated primary peer socket"), Peer.Get())) return false;
	auto Destination = Subsystem->CreateInternetAddr(FNetworkProtocolTypes::IPv6);
	Listener->GetAddress(*Destination);
	if (!TestTrue(TEXT("listener has real OS assigned address"), Destination->GetPort() > 0)) return false;
	const uint8 Probe[] = {0x54, 0x73, 0x50, 0x72, 0x69, 0x6d, 0x61, 0x72, 0x79};
	int32 BytesSent = 0;
	TestTrue(TEXT("primary IPv6 peer sends to listener"), Peer->SendTo(Probe, sizeof(Probe), BytesSent, *Destination));
	TestEqual(TEXT("entire primary probe sent"), BytesSent, int32(sizeof(Probe)));
	if (!TestTrue(TEXT("primary listener receives IPv6 traffic"), Listener->Wait(ESocketWaitConditions::WaitForRead, FTimespan::FromSeconds(2)))) return false;
	uint8 Received[64] = {};
	int32 BytesRead = 0;
	auto Source = Subsystem->CreateInternetAddr(FNetworkProtocolTypes::IPv6);
	if (!TestTrue(TEXT("primary receiver returns observed IPv6 source"), Listener->RecvFrom(Received, sizeof(Received), BytesRead, *Source))) return false;
	TestEqual(TEXT("primary probe length preserved"), BytesRead, int32(sizeof(Probe)));
	TestTrue(TEXT("primary probe contents preserved"), BytesRead == sizeof(Probe) && FMemory::Memcmp(Received, Probe, sizeof(Probe)) == 0);

	// Invoke the actual accepted-connection initialization with the address observed by the OS.
	// A full Unreal control-channel login is covered by the separate process acceptance harness.
	TStrongObjectPtr<UGameNetConnection> Connection(NewObject<UGameNetConnection>());
	Connection->InitRemoteConnection(Driver.Get(), Listener.Get(), FURL(), *Source, USOCK_Open, 0, 0);
	Driver->AddClientConnection(Connection.Get());
	ON_SCOPE_EXIT { Connection->CleanUp(); };
	if (!TestTrue(TEXT("primary connection remains open before bootstrap"), Connection->GetConnectionState() == USOCK_Open) ||
		!TestTrue(TEXT("primary connection captured a remote address"), Connection->GetRemoteAddr().IsValid())) return false;
	TestTrue(TEXT("GetRemoteAddr is IPv6 before bootstrap"), Connection->GetRemoteAddr()->GetProtocolType() == FNetworkProtocolTypes::IPv6);
	TestEqual(TEXT("GetRemoteAddr retains observed peer port"), Connection->GetRemoteAddr()->GetPort(), Peer->GetPortNo());
	FTsRepEndpointKey Remote;
	TestTrue(TEXT("production prebootstrap primary validator passes"), TsRepPrimaryIPv6::ValidateBeforeBootstrap(
		Listener.Get(), Connection->GetRemoteAddr().Get(), true, true, Remote, Error, Evidence));
	TestTrue(TEXT("canonical remote remains native IPv6"), Remote.IsIPv6());
	TestEqual(TEXT("test has not allocated a secondary bootstrap identity"), Connection->LocalPlayerId, uint64(0));
	TestFalse(TEXT("test has not installed a secondary bootstrap secret"), Connection->TsRepEndpointBootstrapSecret.IsValid());
	FTsRepEndpointKey IPv4Remote;
	FTsRepEndpointKey::Parse(TEXT("192.0.2.8"), 7777, IPv4Remote);
	const auto IPv4Address = IPv4Remote.ToInternetAddr(Subsystem);
	TestTrue(TEXT("dual-stack IPv6 DS permits canonical IPv4 remote"), TsRepPrimaryIPv6::ValidateBeforeBootstrap(
		Listener.Get(), IPv4Address.Get(), true, false, Remote, Error, Evidence));
	TestFalse(TEXT("IPv6 client oracle rejects IPv4 remote fallback"), TsRepPrimaryIPv6::ValidateBeforeBootstrap(
		Listener.Get(), IPv4Address.Get(), true, true, Remote, Error, Evidence));
	TestTrue(TEXT("remote mismatch has explicit primary reason"), Error.StartsWith(TEXT("TsRep.PrimaryRemoteFamilyMismatch")));
	return true;
}

#endif
