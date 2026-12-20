// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "TsRepEndpoint.h"
#include "Interfaces/IPv4/IPv4Address.h"
#include "SocketSubsystem.h"
#if PLATFORM_WINDOWS || PLATFORM_LINUX || PLATFORM_MAC
#include "BSDSockets/IPAddressBSD.h"
#endif

namespace
{
static bool IsMappedIPv6(const TArray<uint8>& Bytes)
{
	if (Bytes.Num() != 16) return false;
	for (int32 Index = 0; Index < 10; ++Index) if (Bytes[Index] != 0) return false;
	return Bytes[10] == 0xff && Bytes[11] == 0xff;
}
}

bool FTsRepEndpointKey::FromInternetAddr(const FInternetAddr& InAddress, FTsRepEndpointKey& OutKey, const bool bAllowLoopback)
{
	OutKey = {};
	if (!InAddress.IsValid() || InAddress.GetPort() <= 0 || InAddress.GetPort() > 65535) return false;
	const FName Protocol = InAddress.GetProtocolType();
	if (Protocol != FNetworkProtocolTypes::IPv4 && Protocol != FNetworkProtocolTypes::IPv6) return false;
	TArray<uint8> Raw = InAddress.GetRawIp();
	// An IPv4-mapped source is normalized to the family-IPv4 form immediately, so a dual-stack
	// socket can never create a second identity for the same IPv4 client.
	if (IsMappedIPv6(Raw)) Raw.RemoveAt(0, 12);
	if (Raw.Num() != 4 && Raw.Num() != 16) return false;
	OutKey.Family = Raw.Num() == 4 ? 4 : 6;
	for (int32 Index = 0; Index < Raw.Num(); ++Index) OutKey.Address[Index] = Raw[Index];
	OutKey.Port = static_cast<uint16>(InAddress.GetPort());
#if PLATFORM_WINDOWS || PLATFORM_LINUX || PLATFORM_MAC
	// Only platform BSD IP addresses cross this boundary. UE 5.8 ToString strips scope,
	// and GetScopeId/SetScopeId byte-swap sockaddr's host-order interface index.
	if (OutKey.IsIPv6())
	{
		const auto* Native = static_cast<FInternetAddrBSD*>(const_cast<FInternetAddr*>(&InAddress))->GetRawAddr();
		OutKey.ScopeId = reinterpret_cast<const sockaddr_in6*>(Native)->sin6_scope_id;
	}
#endif
	// IsValid owns the unspecified / multicast / loopback policy so this path and every other
	// producer of a key cannot drift apart.
	if (!OutKey.IsValid(bAllowLoopback)) { OutKey={}; return false; }
	return true;
}

bool FTsRepEndpointKey::Parse(const FString& Text, const int32 InPort, FTsRepEndpointKey& OutKey, const bool bAllowLoopback)
{
	OutKey = {};
	if (InPort <= 0 || InPort > MAX_uint16 || Text.IsEmpty()) return false;
	ISocketSubsystem* Subsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
	if (!Subsystem) return false;

	// Accept a bracketed IPv6 host, but never an embedded port or mismatched brackets.
	FString Host = Text;
	if (Host.StartsWith(TEXT("[")))
	{
		if (!Host.EndsWith(TEXT("]")) || !Host.Contains(TEXT(":"))) return false;
		Host = Host.Mid(1, Host.Len() - 2);
	}
	if (Host.Contains(TEXT("[")) || Host.Contains(TEXT("]"))) return false;

	uint32 Scope = 0;
	int32 Percent = INDEX_NONE;
	if (Host.FindChar(TEXT('%'), Percent))
	{
		const FString Suffix = Host.Mid(Percent + 1);
		if (Suffix.IsEmpty() || Suffix.Len() > 10) return false;
		for (const TCHAR Character : Suffix)
		{
			if (Character < TEXT('0') || Character > TEXT('9')) return false;
		}
		const uint64 Value = FCString::Strtoui64(*Suffix, nullptr, 10);
		if (Value == 0 || Value > MAX_uint32) return false;
		Scope = static_cast<uint32>(Value);
		Host.LeftInline(Percent);
	}
	// Pick the family from the literal itself before creating the address. CreateInternetAddr()
	// with no argument returns an IPv4-typed address, so an IPv6 literal handed to that object
	// would be rejected as invalid rather than parsed.
	const FName Protocol = Host.Contains(TEXT(":")) ? FNetworkProtocolTypes::IPv6 : FNetworkProtocolTypes::IPv4;
	TSharedRef<FInternetAddr> InternetAddress = Subsystem->CreateInternetAddr(Protocol);
#if PLATFORM_WINDOWS || PLATFORM_LINUX || PLATFORM_MAC
	// inet_pton accepts numeric addresses only and never resolves DNS or accepts a port.
	TArray<uint8> Bytes;
	Bytes.SetNumZeroed(Protocol == FNetworkProtocolTypes::IPv6 ? 16 : 4);
	if (inet_pton(Protocol == FNetworkProtocolTypes::IPv6 ? AF_INET6 : AF_INET,
		TCHAR_TO_ANSI(*Host), Bytes.GetData()) != 1) return false;
	InternetAddress->SetRawIp(Bytes);
	if (Scope)
	{
		if (Protocol != FNetworkProtocolTypes::IPv6 || IsMappedIPv6(Bytes)) return false;
		reinterpret_cast<sockaddr_in6*>(static_cast<FInternetAddrBSD*>(&InternetAddress.Get())->GetRawAddr())->sin6_scope_id = Scope;
	}
#else
	// The native scope bridge is intentionally supported only on the tested platforms.
	if (Scope) return false;
	for (const TCHAR Character : Host)
	{
		if (!FChar::IsHexDigit(Character) && Character != TEXT(':') && Character != TEXT('.')) return false;
	}
	bool bValid = false;
	InternetAddress->SetIp(*Host, bValid);
	if (!bValid) return false;
#endif
	InternetAddress->SetPort(InPort);
	return FromInternetAddr(*InternetAddress, OutKey, bAllowLoopback);
}

bool FTsRepEndpointKey::IsValid(const bool bAllowLoopback) const
{
	if ((Family != 4 && Family != 6) || Port == 0) return false;
	if (Family == 4)
	{
		if (ScopeId) return false;
		for (int32 Index = 4; Index < 16; ++Index) if (Address[Index]) return false;
	}
	else
	{
		bool bMapped = true;
		for (int32 Index = 0; Index < 10; ++Index) bMapped &= Address[Index] == 0;
		if (bMapped && Address[10] == 0xff && Address[11] == 0xff) return false;
		// A link-local destination without an interface is ambiguous and cannot round-trip
		// through sendto reliably. The receiving interface is retained for source keys too.
		if (IsLinkLocal() && ScopeId == 0) return false;
	}
	const int32 Count = Family == 4 ? 4 : 16;
	bool bZero = true;
	for (int32 Index = 0; Index < Count; ++Index) bZero &= Address[Index] == 0;
	if (bZero || (Family == 4 && Address[0] >= 224 && Address[0] <= 239) || (Family == 6 && Address[0] == 0xff)) return false;
	// A limited broadcast address is never a usable endpoint, and it is not covered by the
	// multicast range above. The IPv4 Msg_Port admission used to reject it explicitly; keeping
	// the rule here means every producer of a key inherits it.
	if (Family == 4 && Address[0] == 255 && Address[1] == 255 && Address[2] == 255 && Address[3] == 255) return false;
	// Only the exact loopback address is loopback. Testing IPv6 by its last byte alone rejected
	// every legitimate address ending in :1, such as 2001:db8::1, so ask IsLoopback instead.
	if (!bAllowLoopback && IsLoopback()) return false;
	return true;
}

FString FTsRepEndpointKey::ToAddressString() const
{
	if (Family == 4)
	{
		return FString::Printf(TEXT("%u.%u.%u.%u"), Address[0], Address[1], Address[2], Address[3]);
	}
	FString Text;
	for (int32 Group = 0; Group < 8; ++Group)
	{
		if (Group) Text += TEXT(":");
		Text += FString::Printf(TEXT("%x"), (Address[Group * 2] << 8) | Address[Group * 2 + 1]);
	}
	if (ScopeId) Text += FString::Printf(TEXT("%%%u"), ScopeId);
	return Text;
}

FString FTsRepEndpointKey::ToString() const
{
	return Family == 4
		? FString::Printf(TEXT("%s:%u"), *ToAddressString(), Port)
		: FString::Printf(TEXT("[%s]:%u"), *ToAddressString(), Port);
}

FName FTsRepEndpointKey::GetProtocolType() const
{
	if (IsIPv6()) return FNetworkProtocolTypes::IPv6;
	if (IsIPv4()) return FNetworkProtocolTypes::IPv4;
	return NAME_None;
}

bool FTsRepEndpointKey::IsLinkLocal() const
{
	return IsIPv6() && Address[0] == 0xfe && (Address[1] & 0xc0) == 0x80;
}

bool FTsRepEndpointKey::IsLoopback() const
{
	if (Family == 4)
	{
		return Address[0] == 127;
	}
	if (Family != 6)
	{
		return false;
	}
	for (int32 Index = 0; Index < 15; ++Index)
	{
		if (Address[Index] != 0) return false;
	}
	return Address[15] == 1;
}

TSharedPtr<FInternetAddr> FTsRepEndpointKey::ToInternetAddr(ISocketSubsystem* Subsystem) const
{
	if (!Subsystem || !IsValid(true)) return nullptr;
	// Create the address in this endpoint's own family, then set the bytes directly.
	// FInternetAddr::SetRawIp derives the family from the byte count, so this avoids the
	// string round trip entirely and never inherits CreateInternetAddr()'s IPv4 default.
	TSharedRef<FInternetAddr> InternetAddress = Subsystem->CreateInternetAddr(GetProtocolType());
	const int32 Count = IsIPv6() ? 16 : 4;
	TArray<uint8> Raw;
	Raw.SetNumUninitialized(Count);
	for (int32 Index = 0; Index < Count; ++Index)
	{
		Raw[Index] = Address[Index];
	}
	InternetAddress->SetRawIp(Raw);
	InternetAddress->SetPort(Port);
#if PLATFORM_WINDOWS || PLATFORM_LINUX || PLATFORM_MAC
	if (IsIPv6())
	{
		reinterpret_cast<sockaddr_in6*>(static_cast<FInternetAddrBSD*>(&InternetAddress.Get())->GetRawAddr())->sin6_scope_id = ScopeId;
	}
#else
	if (ScopeId) return nullptr;
#endif
	return InternetAddress;
}
