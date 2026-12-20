// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "TsRepSocket.h"
#include "TsRepIPv6Diagnostics.h"
#include "SocketSubsystem.h"
#include "Sockets.h"
#include "HAL/IConsoleManager.h"
#if PLATFORM_WINDOWS || PLATFORM_LINUX || PLATFORM_MAC
#include "BSDSockets/SocketsBSD.h"
#endif

namespace
{
TAutoConsoleVariable<int32> CVarTsRepIPv6(TEXT("tsrep.EnableIPv6"), 0,
	TEXT("Enable native IPv6 secondary routes after v3 deployment validation. Does not enable legacy v2."));

FSocket* CreateBoundImpl(const FName& Protocol, const int32 Port, const bool bDualStack,
	const int32 ReceiveBytes, const int32 SendBytes, FString* OutError
#if WITH_DEV_AUTOMATION_TESTS
	, TsRepSocket::FCreateBoundTestHooks* Hooks = nullptr
#endif
)
{
	if (OutError) OutError->Reset();
	ISocketSubsystem* Subsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
	bool bAtBind = false;
	auto Fail = [&](const TCHAR* Stage, FSocket* Socket = nullptr) -> FSocket*
	{
		// Capture the native error before cleanup changes it. Bind failures are normal during
		// Lord election, so the owning state machine decides when to log this reason.
		if (OutError)
		{
			// UE 的 ESocketErrors 是枚举序号，并非 WSA 错误码；原生错误必须在清理前读取。
#if PLATFORM_WINDOWS
			const int32 NativeError = WSAGetLastError();
#elif PLATFORM_LINUX || PLATFORM_MAC
			const int32 NativeError = errno;
#else
			const int32 NativeError = Subsystem ? static_cast<int32>(Subsystem->GetLastErrorCode()) : 0;
#endif
			*OutError = FString::Printf(TEXT("%s (family=%s, port=%d, socket_error=%d, ue_socket_error=%d)"),
				Stage, *Protocol.ToString(), Port, NativeError, Subsystem ? static_cast<int32>(Subsystem->GetLastErrorCode()) : 0);
		}
		if (Socket)
		{
			TsRepIPv6Diagnostics::Record(TsRepIPv6Diagnostics::EEvent::PartialSocketRollback, Stage);
			Socket->Close();
			Subsystem->DestroySocket(Socket);
#if WITH_DEV_AUTOMATION_TESTS
			if (Hooks) ++Hooks->DestroyedSockets;
#endif
		}
		if (Protocol == FNetworkProtocolTypes::IPv6)
			TsRepIPv6Diagnostics::Record(bAtBind ? TsRepIPv6Diagnostics::EEvent::IPv6SocketBindFailure :
				TsRepIPv6Diagnostics::EEvent::IPv6SocketCreateFailure, Stage);
		return nullptr;
	};
	if (!Subsystem) return Fail(TEXT("platform socket subsystem unavailable"));
	if ((Protocol != FNetworkProtocolTypes::IPv4 && Protocol != FNetworkProtocolTypes::IPv6) ||
		(Protocol == FNetworkProtocolTypes::IPv4 && bDualStack) || Port < 0 || Port > MAX_uint16 ||
		ReceiveBytes <= 0 || SendBytes <= 0)
	{
		if (Protocol != FNetworkProtocolTypes::IPv4 && Protocol != FNetworkProtocolTypes::IPv6)
			TsRepIPv6Diagnostics::Record(TsRepIPv6Diagnostics::EEvent::UnsupportedFamily, TEXT("socket_create"));
		return Fail(TEXT("invalid family, port, dual-stack policy or buffer size"));
	}
	FSocket* Socket = Subsystem->CreateSocket(NAME_DGram, TEXT("TsRep family-aware UDP"), Protocol);
	if (!Socket) return Fail(TEXT("CreateSocket failed"));
	if (Socket->GetProtocol() != Protocol) return Fail(TEXT("CreateSocket returned the wrong family"), Socket);
	if (!Socket->SetNonBlocking(true)) return Fail(TEXT("SetNonBlocking failed"), Socket);
#if PLATFORM_WINDOWS
	// A wildcard Lord owns both families. SO_EXCLUSIVEADDRUSE also prevents a later
	// SO_REUSEADDR socket from stealing that ownership on Windows.
	const int Exclusive = 1;
	if (setsockopt(static_cast<FSocketBSD*>(Socket)->GetNativeSocket(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
		reinterpret_cast<const char*>(&Exclusive), sizeof(Exclusive)) != 0)
	{
		return Fail(TEXT("SO_EXCLUSIVEADDRUSE failed"), Socket);
	}
#endif
	if (Protocol == FNetworkProtocolTypes::IPv6)
	{
#if WITH_DEV_AUTOMATION_TESTS
		if (Hooks)
		{
			++Hooks->OptionAttempts;
			if (Hooks->bFailIPv6Option) return Fail(TEXT("injected IPV6_V6ONLY failure"), Socket);
		}
#endif
#if PLATFORM_WINDOWS || PLATFORM_LINUX || PLATFORM_MAC
		// The platform subsystem on these targets owns FSocketBSD objects.
		// UE 5.8 exposes only a destructive ReleaseNativeSocket() on FSocket.
		const int OnlyV6 = bDualStack ? 0 : 1;
		const auto Native = static_cast<FSocketBSD*>(Socket)->GetNativeSocket();
		int OptionLength = sizeof(OnlyV6);
#if WITH_DEV_AUTOMATION_TESTS
		if (Hooks && Hooks->bFailIPv6OptionWithNativeError) OptionLength = 0;
#endif
		if (setsockopt(Native, IPPROTO_IPV6, IPV6_V6ONLY,
			reinterpret_cast<const char*>(&OnlyV6), OptionLength) != 0)
		{
#if WITH_DEV_AUTOMATION_TESTS
			if (Hooks && Hooks->bFailIPv6OptionWithNativeError) ++Hooks->NativeOptionFailures;
#endif
			return Fail(TEXT("setting IPV6_V6ONLY failed"), Socket);
		}
#if WITH_DEV_AUTOMATION_TESTS
		// Do not let an OS that accepts the malformed test call install a route.
		if (Hooks && Hooks->bFailIPv6OptionWithNativeError)
			return Fail(TEXT("zero-length IPV6_V6ONLY unexpectedly succeeded"), Socket);
#endif
		// Winsock can return a one-byte boolean even when given an int buffer. Decode
		// exactly the reported width; otherwise an initial -1 retains three 0xff bytes.
		int Actual = 0;
		SOCKLEN Size = sizeof(Actual);
		if (getsockopt(Native, IPPROTO_IPV6, IPV6_V6ONLY,
			reinterpret_cast<char*>(&Actual), &Size) != 0 ||
			(Size != sizeof(uint8) && Size != sizeof(Actual)))
		{
			return Fail(TEXT("verifying IPV6_V6ONLY failed"), Socket);
		}
		if (Size == sizeof(uint8)) Actual = *reinterpret_cast<const uint8*>(&Actual);
		if (Actual != OnlyV6) return Fail(TEXT("IPV6_V6ONLY readback did not match requested policy"), Socket);
#else
		return Fail(TEXT("explicit IPv6 socket policy unsupported on this platform"), Socket);
#endif
	}
	int32 ActualSize = 0;
	if (!Socket->SetReceiveBufferSize(ReceiveBytes, ActualSize)) return Fail(TEXT("receive buffer setup failed"), Socket);
	if (!Socket->SetSendBufferSize(SendBytes, ActualSize)) return Fail(TEXT("send buffer setup failed"), Socket);
	TSharedRef<FInternetAddr> Bind = Subsystem->CreateInternetAddr(Protocol);
	Bind->SetAnyAddress();
	Bind->SetPort(Port);
	bAtBind = true;
#if WITH_DEV_AUTOMATION_TESTS
	if (Hooks)
	{
		++Hooks->BindAttempts;
		if (Hooks->bFailBind) return Fail(TEXT("injected Bind failure"), Socket);
	}
#endif
	// No SO_REUSEADDR/SO_REUSEPORT: bind is the cross-process Lord election.
#if PLATFORM_MAC
	// Darwin permits IPv4 and dual-stack wildcard binds on the same UDP port.
	// Probe fixed ports first. After the dual-stack bind our own socket blocks the probe.
	if (bDualStack && Port != 0)
	{
		const int Probe = socket(AF_INET, SOCK_DGRAM, 0);
		if (Probe < 0) return Fail(TEXT("IPv4 ownership probe creation failed"), Socket);
		sockaddr_in Address{};
		Address.sin_len = sizeof(Address);
		Address.sin_family = AF_INET;
		Address.sin_port = htons(Port);
		const int Result = bind(Probe, reinterpret_cast<const sockaddr*>(&Address), sizeof(Address));
		const int BindError = errno;
		close(Probe);
		if (Result != 0)
		{
			errno = BindError;
			return Fail(TEXT("Bind failed (IPv4 ownership probe)"), Socket);
		}
	}
#endif
	if (!Socket->Bind(*Bind)) return Fail(TEXT("Bind failed"), Socket);
	return Socket;
}
}

bool TsRepSocket::IsIPv6Enabled() { return CVarTsRepIPv6.GetValueOnAnyThread() != 0; }

FSocket* TsRepSocket::CreateBound(const FName& Protocol, const int32 Port,
	const bool bDualStack, const int32 ReceiveBytes, const int32 SendBytes, FString* OutError)
{
	return CreateBoundImpl(Protocol, Port, bDualStack, ReceiveBytes, SendBytes, OutError);
}

TSharedPtr<FInternetAddr> TsRepSocket::Destination(const FTsRepEndpointKey& Endpoint, const FName& SocketProtocol)
{
	ISocketSubsystem* Subsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
	if (!Subsystem || !Endpoint.IsValid(true)) return nullptr;
	if (Endpoint.GetProtocolType() == SocketProtocol) return Endpoint.ToInternetAddr(Subsystem);
	if (!Endpoint.IsIPv4() || SocketProtocol != FNetworkProtocolTypes::IPv6)
	{
		TsRepIPv6Diagnostics::Record(TsRepIPv6Diagnostics::EEvent::UnsupportedFamily, TEXT("socket_destination"));
		return nullptr;
	}
	TSharedRef<FInternetAddr> Address = Subsystem->CreateInternetAddr(FNetworkProtocolTypes::IPv6);
	TArray<uint8> Bytes;
	Bytes.SetNumZeroed(16);
	Bytes[10] = Bytes[11] = 0xff;
	for (int32 Index = 0; Index < 4; ++Index) Bytes[12 + Index] = Endpoint.Address[Index];
	Address->SetRawIp(Bytes);
	Address->SetPort(Endpoint.Port);
	return Address;
}

#if WITH_DEV_AUTOMATION_TESTS
FSocket* TsRepSocket::CreateBoundForTests(const FName& Protocol, const int32 Port,
	const bool bDualStack, const int32 ReceiveBytes, const int32 SendBytes,
	FCreateBoundTestHooks& Hooks, FString* OutError)
{
	return CreateBoundImpl(Protocol, Port, bDualStack, ReceiveBytes, SendBytes, OutError, &Hooks);
}
#endif
