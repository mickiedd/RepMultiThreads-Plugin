// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "TsRepEndpoint.h"
#include "TsRepSocket.h"
#include "TsRepRouterProtocol.h"
#include "Misc/AutomationTest.h"
#include "SocketSubsystem.h"
#include "Sockets.h"
#include "HAL/PlatformMisc.h"

#if WITH_DEV_AUTOMATION_TESTS && (PLATFORM_WINDOWS || PLATFORM_LINUX || PLATFORM_MAC)
#include "BSDSockets/IPAddressBSD.h"
#include "BSDSockets/SocketsBSD.h"

namespace
{
constexpr int32 TestBufferBytes = 64 * 1024;

struct FScopedTestSocket
{
	FSocket* Socket = nullptr;
	explicit FScopedTestSocket(FSocket* InSocket) : Socket(InSocket) {}
	FScopedTestSocket(const FScopedTestSocket&) = delete;
	FScopedTestSocket& operator=(const FScopedTestSocket&) = delete;
	~FScopedTestSocket() { Reset(); }
	void Reset()
	{
		if (Socket)
		{
			Socket->Close();
			ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM)->DestroySocket(Socket);
			Socket = nullptr;
		}
	}
};

bool ExchangeDatagram(FAutomationTestBase& Test, FSocket& Sender, FSocket& Receiver,
	const FTsRepEndpointKey& Destination, const uint8 ExpectedSourceFamily, const int32 PayloadBytes)
{
	TArray<uint8> Payload;
	Payload.SetNumUninitialized(PayloadBytes);
	for (int32 Index = 0; Index < Payload.Num(); ++Index) Payload[Index] = static_cast<uint8>(Index * 29 + 7);
	const TSharedPtr<FInternetAddr> Address = TsRepSocket::Destination(Destination, Sender.GetProtocol());
	if (!Test.TestTrue(TEXT("Socket-compatible destination created"), Address.IsValid())) return false;
	int32 Sent = 0;
	if (!Test.TestTrue(TEXT("Loopback datagram sent"), Sender.SendTo(Payload.GetData(), Payload.Num(), Sent, *Address))) return false;
	Test.TestEqual(TEXT("All payload bytes sent"), Sent, Payload.Num());
	if (!Test.TestTrue(TEXT("Loopback receiver becomes readable"),
		Receiver.Wait(ESocketWaitConditions::WaitForRead, FTimespan::FromSeconds(1)))) return false;
	TArray<uint8> Received;
	Received.SetNumZeroed(PayloadBytes + 1);
	const TSharedRef<FInternetAddr> Source = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM)->CreateInternetAddr(Receiver.GetProtocol());
	int32 Read = 0;
	if (!Test.TestTrue(TEXT("Datagram received"), Receiver.RecvFrom(Received.GetData(), Received.Num(), Read, *Source))) return false;
	Test.TestEqual(TEXT("Datagram not truncated or enlarged"), Read, Payload.Num());
	Test.TestTrue(TEXT("Every payload byte preserved"), Read == Payload.Num() &&
		FMemory::Memcmp(Received.GetData(), Payload.GetData(), Payload.Num()) == 0);
	FTsRepEndpointKey Observed;
	if (!Test.TestTrue(TEXT("Observed local endpoint converts"), FTsRepEndpointKey::FromInternetAddr(*Source, Observed, true))) return false;
	Test.TestEqual(TEXT("Source uses canonical family"), Observed.Family, ExpectedSourceFamily);
	Test.TestEqual(TEXT("Observed source port belongs to sender"), Observed.Port, static_cast<uint16>(Sender.GetPortNo()));
	Test.TestTrue(TEXT("Observed source is loopback"), Observed.IsLoopback());
	Test.TestFalse(TEXT("Local source is rejected by default public-route policy"), Observed.IsValid());
	return true;
}

bool ReadV6Only(FSocket& Socket, int& Value, SOCKLEN& Size)
{
	// Poison untouched bytes to exercise Winsock's one-byte result, independently
	// of the production helper's zero initialization.
	int RawValue = -1;
	Size = sizeof(RawValue);
	if (getsockopt(static_cast<FSocketBSD*>(&Socket)->GetNativeSocket(), IPPROTO_IPV6,
		IPV6_V6ONLY, reinterpret_cast<char*>(&RawValue), &Size) != 0) return false;
	if (Size == sizeof(uint8)) Value = *reinterpret_cast<const uint8*>(&RawValue);
	else if (Size == sizeof(RawValue)) Value = RawValue;
	else return false;
	return true;
}

bool TestControlledMtu(FAutomationTestBase& Test)
{
	const FString Peer = FPlatformMisc::GetEnvironmentVariable(TEXT("TSREP_TEST_MTU_PEER"));
	if (Peer.IsEmpty()) return true;
#if PLATFORM_LINUX
	FTsRepEndpointKey Endpoint;
	if (!Test.TestTrue(TEXT("Controlled-MTU peer is native IPv6"),
		FTsRepEndpointKey::Parse(Peer, 39000, Endpoint) && Endpoint.IsIPv6())) return false;
	FString Error;
	FScopedTestSocket Sender(TsRepSocket::CreateBound(FNetworkProtocolTypes::IPv6, 0, false,
		TestBufferBytes, TestBufferBytes, &Error));
	if (!Test.TestNotNull(*FString::Printf(TEXT("Controlled-MTU production socket: %s"), *Error), Sender.Socket)) return false;
	const auto Native = static_cast<FSocketBSD*>(Sender.Socket)->GetNativeSocket();
	const int Discovery = IP_PMTUDISC_DO;
	const int DontFragment = 1;
	// Linux UAPI linux/in6.h defines option 62; the CentOS7 target libc header omits it.
	// Including that older UAPI header together with netinet/in.h redefines sockaddr_in6.
	constexpr int LinuxIPv6DontFragment = 62;
	if (!Test.TestTrue(TEXT("Force path-MTU discovery without IPv6 fragmentation"),
		setsockopt(Native, IPPROTO_IPV6, IPV6_MTU_DISCOVER, &Discovery, sizeof(Discovery)) == 0 &&
		setsockopt(Native, IPPROTO_IPV6, LinuxIPv6DontFragment, &DontFragment, sizeof(DontFragment)) == 0)) return false;
	const TSharedPtr<FInternetAddr> Destination = TsRepSocket::Destination(Endpoint, Sender.Socket->GetProtocol());
	if (!Test.TestTrue(TEXT("Controlled-MTU destination"), Destination.IsValid())) return false;
	bool Passed = true;
	for (const int32 Size : { 1231, 1232 })
	{
		TArray<uint8> Bytes;
		Bytes.SetNumUninitialized(Size);
		for (int32 Index = 0; Index < Size; ++Index) Bytes[Index] = static_cast<uint8>(Index * 29 + 7);
		int32 Sent = 0;
		Passed &= Test.TestTrue(TEXT("Production socket sends maximum packet over controlled IPv6 path"),
			Sender.Socket->SendTo(Bytes.GetData(), Bytes.Num(), Sent, *Destination) && Sent == Size);
		if (!Test.TestTrue(TEXT("Controlled-MTU peer echoes before timeout"),
			Sender.Socket->Wait(ESocketWaitConditions::WaitForRead, FTimespan::FromSeconds(10)))) return false;
		uint8 Received[1233] = {};
		int32 Read = 0;
		const TSharedRef<FInternetAddr> Source = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM)->CreateInternetAddr(FNetworkProtocolTypes::IPv6);
		FTsRepEndpointKey Observed;
		Passed &= Test.TestTrue(TEXT("Maximum datagram echo preserves payload and endpoint"),
			Sender.Socket->RecvFrom(Received, sizeof(Received), Read, *Source) && Read == Size &&
			FMemory::Memcmp(Received, Bytes.GetData(), Size) == 0 &&
			FTsRepEndpointKey::FromInternetAddr(*Source, Observed) && Observed == Endpoint);
	}
	uint8 Oversized[1233] = {};
	int32 Sent = 0;
	const bool OversizedSent = Sender.Socket->SendTo(Oversized, sizeof(Oversized), Sent, *Destination);
	Passed &= Test.TestFalse(TEXT("1280-MTU path rejects 1233-byte UDP payload without fragmentation"), OversizedSent);
	Passed &= Test.TestEqual(TEXT("Oversized failure is explicitly EMSGSIZE"),
		static_cast<int32>(ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM)->GetLastErrorCode()), static_cast<int32>(SE_EMSGSIZE));
	if (Passed) Test.AddInfo(TEXT("CL84826_CONTROLLED_MTU_PRODUCTION_PASS"));
	return Passed;
#else
	Test.AddError(TEXT("TSREP_TEST_MTU_PEER requires the isolated Linux network-namespace harness"));
	return false;
#endif
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepEndpoint_NativeScopeAndOwnership,
	"RepMultiThreads.Endpoint.NativeScopeAndOwnership",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepEndpoint_NativeScopeAndOwnership::RunTest(const FString&)
{
	ISocketSubsystem* Subsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
	if (!TestNotNull(TEXT("Platform socket subsystem"), Subsystem)) return false;
	FTsRepEndpointKey Scoped;
	if (!TestTrue(TEXT("Numeric scope parses"), FTsRepEndpointKey::Parse(TEXT("[fe80::1234%16909060]"), 9527, Scoped))) return false;
	TestEqual(TEXT("Scope remains in host order"), Scoped.ScopeId, 0x01020304u);
	TestTrue(TEXT("Link-local recognized"), Scoped.IsLinkLocal());
	const TSharedPtr<FInternetAddr> Address = Scoped.ToInternetAddr(Subsystem);
	if (!TestTrue(TEXT("Scoped native address created"), Address.IsValid())) return false;
	const auto* Native = reinterpret_cast<const sockaddr_in6*>(static_cast<FInternetAddrBSD*>(Address.Get())->GetRawAddr());
	TestEqual(TEXT("Native sockaddr interface index is host order"), static_cast<uint32>(Native->sin6_scope_id), Scoped.ScopeId);
	FTsRepEndpointKey RoundTrip;
	TestTrue(TEXT("Native scoped address converts back"), FTsRepEndpointKey::FromInternetAddr(*Address, RoundTrip));
	TestTrue(TEXT("Native scoped round trip is lossless"), RoundTrip == Scoped);
	TestEqual(TEXT("Round-trip hash matches"), GetTypeHash(RoundTrip), GetTypeHash(Scoped));

	// Mutating the originating primary-connection address cannot change an enqueued key.
	Address->SetPort(12345);
	reinterpret_cast<sockaddr_in6*>(static_cast<FInternetAddrBSD*>(Address.Get())->GetRawAddr())->sin6_scope_id = 7;
	TestEqual(TEXT("Endpoint snapshot retains original port"), Scoped.Port, static_cast<uint16>(9527));
	TestEqual(TEXT("Endpoint snapshot retains original scope"), Scoped.ScopeId, 0x01020304u);
	FTsRepEndpointKey Mutated;
	TestTrue(TEXT("Mutated source still converts"), FTsRepEndpointKey::FromInternetAddr(*Address, Mutated));
	TestTrue(TEXT("Different interface/port is a different endpoint"), !(Mutated == Scoped));
	const TSharedPtr<FInternetAddr> ThreadOwned = Scoped.ToInternetAddr(Subsystem);
	TestTrue(TEXT("Rep thread derives a separately owned native address"), ThreadOwned.IsValid() && ThreadOwned.Get() != Address.Get());
	TestEqual(TEXT("Fresh derived address retains original port"), ThreadOwned->GetPort(), 9527);

	for (const TCHAR* Literal : { TEXT("192.0.2.42"), TEXT("2001:db8::42"), TEXT("fe80::42%7") })
	{
		FTsRepEndpointKey Key;
		if (!TestTrue(TEXT("Round-trip input parses"), FTsRepEndpointKey::Parse(Literal, 65535, Key))) continue;
		const TSharedPtr<FInternetAddr> NativeAddress = Key.ToInternetAddr(Subsystem);
		FTsRepEndpointKey Back;
		TestTrue(TEXT("Real platform address preserves bytes, port and scope"), NativeAddress.IsValid() &&
			FTsRepEndpointKey::FromInternetAddr(*NativeAddress, Back) && Back == Key);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepEndpoint_StrictLiteralAndCanonicalPolicy,
	"RepMultiThreads.Endpoint.StrictLiteralAndCanonicalPolicy",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepEndpoint_StrictLiteralAndCanonicalPolicy::RunTest(const FString&)
{
	FTsRepEndpointKey Key;
	for (const TCHAR* Literal : { TEXT(""), TEXT("game.example"), TEXT("192.0.2.1:7777"),
		TEXT("[2001:db8::1"), TEXT("2001:db8::1]"), TEXT("[2001:db8::1]:7777"), TEXT("[192.0.2.1]"),
		TEXT("2001:db8::1%%2"), TEXT("fe80::1%"), TEXT("fe80::1%0"), TEXT("fe80::1%-1"),
		TEXT("fe80::1%+1"), TEXT("fe80::1%1.5"), TEXT("fe80::1%4294967296"), TEXT("fe80::1%eth0"),
		TEXT("192.0.2.1%3"), TEXT("::ffff:192.0.2.1%3"), TEXT("fe80::1"), TEXT("192.0.2.999"),
		TEXT("0.0.0.0"), TEXT("::"), TEXT("224.0.0.1"), TEXT("ff02::1%3"), TEXT("255.255.255.255") })
	{
		TestFalse(FString::Printf(TEXT("Reject unusable literal %s"), Literal), FTsRepEndpointKey::Parse(Literal, 7777, Key));
		TestEqual(TEXT("Rejected parse clears output"), Key.Family, static_cast<uint8>(0));
	}
	for (const int32 Port : { -1, 0, 65536, MAX_int32 })
	{
		TestFalse(TEXT("Reject out-of-range port before narrowing"), FTsRepEndpointKey::Parse(TEXT("192.0.2.1"), Port, Key));
	}
	TestEqual(TEXT("Invalid endpoint never chooses the default IPv4 protocol"), Key.GetProtocolType(), FName(NAME_None));
	TestTrue(TEXT("Max numeric interface index accepted"), FTsRepEndpointKey::Parse(TEXT("fe80::1%4294967295"), 7777, Key));
	TestEqual(TEXT("Max scope retained"), Key.ScopeId, MAX_uint32);
	TestTrue(TEXT("Mapped IPv6 normalizes"), FTsRepEndpointKey::Parse(TEXT("::ffff:192.0.2.1"), 7777, Key));
	FTsRepEndpointKey Native;
	TestTrue(TEXT("Native IPv4 parses"), FTsRepEndpointKey::Parse(TEXT("192.0.2.1"), 7777, Native));
	TestTrue(TEXT("Mapped/native endpoints have one identity"), Key == Native);
	TestEqual(TEXT("Mapped/native hashes match"), GetTypeHash(Key), GetTypeHash(Native));
	Key.Address[15] = 1;
	TestFalse(TEXT("IPv4 unused bytes cannot create aliases"), Key.IsValid());
	Key = Native;
	Key.ScopeId = 1;
	TestFalse(TEXT("IPv4 scope cannot create aliases"), Key.IsValid());
	for (const TCHAR* Literal : { TEXT("127.0.0.1"), TEXT("::1"), TEXT("::ffff:127.0.0.1") })
	{
		TestFalse(TEXT("Public source rejects loopback"), FTsRepEndpointKey::Parse(Literal, 7777, Key));
		TestTrue(TEXT("Explicit local destination accepts loopback"), FTsRepEndpointKey::Parse(Literal, 7777, Key, true));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepSocket_DestinationFamilyPolicy,
	"RepMultiThreads.Socket.DestinationFamilyPolicy",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepSocket_DestinationFamilyPolicy::RunTest(const FString&)
{
	FTsRepEndpointKey V4;
	FTsRepEndpointKey V6;
	TestTrue(TEXT("Mapped client primary endpoint canonicalizes"), FTsRepEndpointKey::Parse(TEXT("::ffff:192.0.2.1"), 7777, V4));
	TestTrue(TEXT("Scoped IPv6 destination parses"), FTsRepEndpointKey::Parse(TEXT("fe80::1%7"), 7777, V6));
	const TSharedPtr<FInternetAddr> Client = TsRepSocket::Destination(V4, V4.GetProtocolType());
	if (!TestTrue(TEXT("Canonical mapped client destination exists"), Client.IsValid())) return false;
	TestEqual(TEXT("Mapped client selects AF_INET"), Client->GetProtocolType(), FName(FNetworkProtocolTypes::IPv4));
	FString SocketError;
	FScopedTestSocket MappedClient(TsRepSocket::CreateBound(V4.GetProtocolType(), 0, false,
		TestBufferBytes, TestBufferBytes, &SocketError));
	if (!TestNotNull(*FString::Printf(TEXT("Mapped client binds canonical family: %s"), *SocketError), MappedClient.Socket)) return false;
	TestEqual(TEXT("Actual mapped-client socket is AF_INET"), MappedClient.Socket->GetProtocol(), FName(FNetworkProtocolTypes::IPv4));
	const TSharedPtr<FInternetAddr> Lord = TsRepSocket::Destination(V4, FNetworkProtocolTypes::IPv6);
	if (!TestTrue(TEXT("Dual-stack Lord can address IPv4 peer"), Lord.IsValid())) return false;
	TestEqual(TEXT("Lord destination is AF_INET6"), Lord->GetProtocolType(), FName(FNetworkProtocolTypes::IPv6));
	const TArray<uint8> Raw = Lord->GetRawIp();
	TestEqual(TEXT("Mapped socket destination has 16 bytes"), Raw.Num(), 16);
	TestTrue(TEXT("Mapped socket destination has ffff prefix"), Raw.Num() == 16 && Raw[10] == 0xff && Raw[11] == 0xff);
	FTsRepEndpointKey Back;
	TestTrue(TEXT("Socket mapping does not change canonical identity"), FTsRepEndpointKey::FromInternetAddr(*Lord, Back) && Back == V4);
	TestFalse(TEXT("IPv6 cannot be sent through IPv4 socket"), TsRepSocket::Destination(V6, FNetworkProtocolTypes::IPv4).IsValid());
	TestFalse(TEXT("Unknown socket family fails closed"), TsRepSocket::Destination(V4, NAME_None).IsValid());
	const TSharedPtr<FInternetAddr> Scoped = TsRepSocket::Destination(V6, FNetworkProtocolTypes::IPv6);
	TestTrue(TEXT("Scoped IPv6 destination preserves interface"), Scoped.IsValid() &&
		FTsRepEndpointKey::FromInternetAddr(*Scoped, Back) && Back == V6);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepSocket_DualStackLoopbackPayloadBoundary,
	"RepMultiThreads.Socket.DualStackLoopbackPayloadBoundary",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepSocket_DualStackLoopbackPayloadBoundary::RunTest(const FString&)
{
	FString Error;
	FScopedTestSocket Lord(TsRepSocket::CreateBound(FNetworkProtocolTypes::IPv6, 0, true, TestBufferBytes, TestBufferBytes, &Error));
	if (!TestNotNull(*FString::Printf(TEXT("Dual-stack ephemeral bind: %s"), *Error), Lord.Socket)) return false;
	FScopedTestSocket Client4(TsRepSocket::CreateBound(FNetworkProtocolTypes::IPv4, 0, false, TestBufferBytes, TestBufferBytes, &Error));
	if (!TestNotNull(*FString::Printf(TEXT("IPv4 ephemeral bind: %s"), *Error), Client4.Socket)) return false;
	FScopedTestSocket Client6(TsRepSocket::CreateBound(FNetworkProtocolTypes::IPv6, 0, false, TestBufferBytes, TestBufferBytes, &Error));
	if (!TestNotNull(*FString::Printf(TEXT("IPv6 ephemeral bind: %s"), *Error), Client6.Socket)) return false;
	int V6Only = -1;
	SOCKLEN OptionSize = 0;
	TestTrue(TEXT("Read dual-stack policy from native socket with poisoned output bytes"), ReadV6Only(*Lord.Socket, V6Only, OptionSize));
	TestEqual(TEXT("Lord explicitly uses IPV6_V6ONLY=0"), V6Only, 0);
	TestTrue(TEXT("Dual-stack native boolean has a supported width"), OptionSize == sizeof(uint8) || OptionSize == sizeof(int));
	V6Only = -1;
	TestTrue(TEXT("Read IPv6 client policy from native socket with poisoned output bytes"), ReadV6Only(*Client6.Socket, V6Only, OptionSize));
	TestEqual(TEXT("Native IPv6 client explicitly uses IPV6_V6ONLY=1"), V6Only, 1);
	TestTrue(TEXT("IPv6-only native boolean has a supported width"), OptionSize == sizeof(uint8) || OptionSize == sizeof(int));
	TestEqual(TEXT("Minimum IPv6 MTU budget includes IPv6/UDP headers"), TsRepRouterProtocol::MaxPublicDatagram + 40u + 8u, 1280u);

	FTsRepEndpointKey Lord4;
	FTsRepEndpointKey Lord6;
	FTsRepEndpointKey Return4;
	FTsRepEndpointKey Return6;
	TestTrue(TEXT("IPv4 Lord destination"), FTsRepEndpointKey::Parse(TEXT("127.0.0.1"), Lord.Socket->GetPortNo(), Lord4, true));
	TestTrue(TEXT("IPv6 Lord destination"), FTsRepEndpointKey::Parse(TEXT("::1"), Lord.Socket->GetPortNo(), Lord6, true));
	TestTrue(TEXT("IPv4 client destination"), FTsRepEndpointKey::Parse(TEXT("127.0.0.1"), Client4.Socket->GetPortNo(), Return4, true));
	TestTrue(TEXT("IPv6 client destination"), FTsRepEndpointKey::Parse(TEXT("::1"), Client6.Socket->GetPortNo(), Return6, true));
	for (const int32 PayloadBytes : { 1, static_cast<int32>(TsRepRouterProtocol::MaxPublicDatagram - 1), static_cast<int32>(TsRepRouterProtocol::MaxPublicDatagram) })
	{
		ExchangeDatagram(*this, *Client4.Socket, *Lord.Socket, Lord4, 4, PayloadBytes);
		ExchangeDatagram(*this, *Lord.Socket, *Client4.Socket, Return4, 4, PayloadBytes);
		ExchangeDatagram(*this, *Client6.Socket, *Lord.Socket, Lord6, 6, PayloadBytes);
		ExchangeDatagram(*this, *Lord.Socket, *Client6.Socket, Return6, 6, PayloadBytes);
	}
	// The external peer is enabled only by the isolated Linux harness, which verifies
	// the interface MTU and captures the real veth path for fragment/header assertions.
	return TestControlledMtu(*this);
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepSocket_ExclusiveBindAndFailureCleanup,
	"RepMultiThreads.Socket.ExclusiveBindAndFailureCleanup",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepSocket_ExclusiveBindAndFailureCleanup::RunTest(const FString&)
{
	FString Error;
	FScopedTestSocket Owner(TsRepSocket::CreateBound(FNetworkProtocolTypes::IPv6, 0, true, TestBufferBytes, TestBufferBytes, &Error));
	if (!TestNotNull(*FString::Printf(TEXT("Election owner acquired: %s"), *Error), Owner.Socket)) return false;
	const int32 OwnedPort = Owner.Socket->GetPortNo();
	TestTrue(TEXT("Election uses an isolated ephemeral port"), OwnedPort != 0);
	TsRepSocket::FCreateBoundTestHooks ContenderHooks;
	FScopedTestSocket Contender(TsRepSocket::CreateBoundForTests(FNetworkProtocolTypes::IPv6, OwnedPort, true,
		TestBufferBytes, TestBufferBytes, ContenderHooks, &Error));
	TestNull(TEXT("Second dual-stack Lord cannot bind same port"), Contender.Socket);
	TestTrue(TEXT("Bind failure supplies a reason"), Error.Contains(TEXT("Bind failed")));
	TestEqual(TEXT("Failed contender releases socket"), ContenderHooks.DestroyedSockets, 1);
	FScopedTestSocket IPv4Contender(TsRepSocket::CreateBound(FNetworkProtocolTypes::IPv4, OwnedPort, false,
		TestBufferBytes, TestBufferBytes, &Error));
	TestNull(TEXT("Dual-stack ownership also reserves IPv4 port"), IPv4Contender.Socket);
	Owner.Reset();

	TsRepSocket::FCreateBoundTestHooks OptionHooks;
	OptionHooks.bFailIPv6Option = true;
	FScopedTestSocket OptionFailure(TsRepSocket::CreateBoundForTests(FNetworkProtocolTypes::IPv6, OwnedPort, true,
		TestBufferBytes, TestBufferBytes, OptionHooks, &Error));
	TestNull(TEXT("Failed dual-stack option cannot create a ready socket"), OptionFailure.Socket);
	TestEqual(TEXT("IPv6 policy attempted once"), OptionHooks.OptionAttempts, 1);
	TestEqual(TEXT("Option failure never reaches bind"), OptionHooks.BindAttempts, 0);
	TestEqual(TEXT("Option failure destroys partial socket"), OptionHooks.DestroyedSockets, 1);
	TestTrue(TEXT("Option failure supplies intended reason"), Error.Contains(TEXT("IPV6_V6ONLY")));
	TsRepSocket::FCreateBoundTestHooks NativeOptionHooks;
	NativeOptionHooks.bFailIPv6OptionWithNativeError = true;
	FScopedTestSocket NativeOptionFailure(TsRepSocket::CreateBoundForTests(FNetworkProtocolTypes::IPv6, OwnedPort, true,
		TestBufferBytes, TestBufferBytes, NativeOptionHooks, &Error));
	TestNull(TEXT("OS-rejected IPV6_V6ONLY call cannot create a ready socket"), NativeOptionFailure.Socket);
	TestEqual(TEXT("Native IPv6 option call attempted once"), NativeOptionHooks.OptionAttempts, 1);
	TestEqual(TEXT("Native OS returned an option failure"), NativeOptionHooks.NativeOptionFailures, 1);
	TestEqual(TEXT("Native option failure precedes bind"), NativeOptionHooks.BindAttempts, 0);
	TestEqual(TEXT("Native option failure destroys partial socket"), NativeOptionHooks.DestroyedSockets, 1);
	TestTrue(TEXT("Native option failure uses production reason"), Error.Contains(TEXT("setting IPV6_V6ONLY failed")));

	TsRepSocket::FCreateBoundTestHooks BindHooks;
	BindHooks.bFailBind = true;
	FScopedTestSocket BindFailure(TsRepSocket::CreateBoundForTests(FNetworkProtocolTypes::IPv6, OwnedPort, true,
		TestBufferBytes, TestBufferBytes, BindHooks, &Error));
	TestNull(TEXT("Injected bind failure cannot become ready"), BindFailure.Socket);
	TestEqual(TEXT("Bind occurs after IPv6 policy"), BindHooks.OptionAttempts, 1);
	TestEqual(TEXT("Bind failure attempted once"), BindHooks.BindAttempts, 1);
	TestEqual(TEXT("Bind failure destroys partial socket"), BindHooks.DestroyedSockets, 1);
	FScopedTestSocket Successor(TsRepSocket::CreateBound(FNetworkProtocolTypes::IPv6, OwnedPort, true,
		TestBufferBytes, TestBufferBytes, &Error));
	TestNotNull(*FString::Printf(TEXT("Successor acquires released ownership: %s"), *Error), Successor.Socket);

	FScopedTestSocket InvalidFamily(TsRepSocket::CreateBound(NAME_None, 0, false, TestBufferBytes, TestBufferBytes, &Error));
	TestNull(TEXT("Unknown family rejected"), InvalidFamily.Socket);
	FScopedTestSocket InvalidPolicy(TsRepSocket::CreateBound(FNetworkProtocolTypes::IPv4, 0, true, TestBufferBytes, TestBufferBytes, &Error));
	TestNull(TEXT("IPv4 cannot claim dual-stack policy"), InvalidPolicy.Socket);
	FScopedTestSocket InvalidPort(TsRepSocket::CreateBound(FNetworkProtocolTypes::IPv4, 65536, false, TestBufferBytes, TestBufferBytes, &Error));
	TestNull(TEXT("Out-of-range bind port rejected"), InvalidPort.Socket);
	FScopedTestSocket InvalidBuffer(TsRepSocket::CreateBound(FNetworkProtocolTypes::IPv4, 0, false, 0, TestBufferBytes, &Error));
	TestNull(TEXT("Invalid buffer request rejected"), InvalidBuffer.Socket);
	return true;
}
#endif
