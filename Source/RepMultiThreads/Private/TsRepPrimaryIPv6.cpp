// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "TsRepPrimaryIPv6.h"

#include "HAL/IConsoleManager.h"
#include "Misc/Parse.h"
#include "SocketSubsystem.h"
#include "Sockets.h"
#if PLATFORM_WINDOWS || PLATFORM_LINUX || PLATFORM_MAC
#include "BSDSockets/IPAddressBSD.h"
#endif

namespace TsRepPrimaryIPv6
{
namespace
{
	uint32 ScopeId(const FInternetAddr& Address)
	{
#if PLATFORM_WINDOWS || PLATFORM_LINUX || PLATFORM_MAC
		if (Address.GetProtocolType() == FNetworkProtocolTypes::IPv6)
		{
			const auto* Native = static_cast<FInternetAddrBSD*>(const_cast<FInternetAddr*>(&Address))->GetRawAddr();
			return reinterpret_cast<const sockaddr_in6*>(Native)->sin6_scope_id;
		}
#endif
		return 0;
	}

	bool IsNativeIPv6(const FInternetAddr& Address)
	{
		if (Address.GetProtocolType() != FNetworkProtocolTypes::IPv6) return false;
		const TArray<uint8> Raw = Address.GetRawIp();
		if (Raw.Num() != 16) return false;
		bool bMapped = Raw[10] == 0xff && Raw[11] == 0xff;
		for (int32 Index = 0; Index < 10; ++Index) bMapped &= Raw[Index] == 0;
		return !bMapped;
	}

	TSharedPtr<FInternetAddr> ParseIPv6Bind(const FString& Multihome)
	{
		ISocketSubsystem* Subsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
		if (!Subsystem) return nullptr;
		if (Multihome == TEXT("::") || Multihome == TEXT("[::]"))
		{
			auto Wildcard = Subsystem->CreateInternetAddr(FNetworkProtocolTypes::IPv6);
			Wildcard->SetAnyAddress();
			return Wildcard;
		}
		FTsRepEndpointKey Endpoint;
		if (!FTsRepEndpointKey::Parse(Multihome, 1, Endpoint, true) || !Endpoint.IsIPv6()) return nullptr;
		auto Address = Endpoint.ToInternetAddr(Subsystem);
		if (Address.IsValid()) Address->SetPort(0);
		return Address;
	}

	TSharedPtr<FInternetAddr> ReadLocal(FSocket* Socket)
	{
		ISocketSubsystem* Subsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
		if (!Socket || !Subsystem) return nullptr;
		auto Address = Subsystem->CreateInternetAddr(Socket->GetProtocol());
		Socket->GetAddress(*Address);
		return Address->GetPort() > 0 ? Address.ToSharedPtr() : nullptr;
	}
}

bool ReadMultihome(const TCHAR* CommandLine, FString& OutAddress, FString& OutError)
{
	OutAddress.Reset();
	OutError.Reset();
	FParse::Value(CommandLine, TEXT("Multihome="), OutAddress);
	// The BSD multihome parser calls inet_pton on the entire command-line value.
	// On Windows an invalid literal can leave a stale, non-socket error for UE
	// to translate. Only the plugin's parser should receive the interface index.
	if (OutAddress.Contains(TEXT("%")))
	{
		OutError = TEXT("TsRep.InvalidPrimaryMultihome: pass the numeric interface separately with -TsRepPrimaryScope=<index>");
		return false;
	}
	FString Scope;
	if (!FParse::Value(CommandLine, TEXT("TsRepPrimaryScope="), Scope)) return true;
	const FString Scoped = OutAddress + TEXT("%") + Scope;
	FTsRepEndpointKey Endpoint;
	if (!FTsRepEndpointKey::Parse(Scoped, 1, Endpoint, true) || !Endpoint.IsLinkLocal() || Endpoint.ScopeId == 0)
	{
		OutError = TEXT("TsRep.InvalidPrimaryScope: use a link-local IPv6 -Multihome address and a positive numeric -TsRepPrimaryScope");
		return false;
	}
	OutAddress = Scoped;
	return true;
}

bool PrepareStartup(const bool bRequireIPv6, const bool bInitAsClient,
	const FString& Multihome, FString& OutError)
{
	OutError.Reset();
	if (!bRequireIPv6) return true;
	if ((!bInitAsClient || !Multihome.IsEmpty()) && !ParseIPv6Bind(Multihome).IsValid())
	{
		OutError = TEXT("TsRep.PrimaryIPv6RequiresMultihome: use -Multihome=<numeric-native-IPv6> (link-local requires -TsRepPrimaryScope=<index>)");
		return false;
	}
	IConsoleVariable* DisableIPv6 = IConsoleManager::Get().FindConsoleVariable(TEXT("net.DisableIPv6"));
	if (!DisableIPv6)
	{
		OutError = TEXT("TsRep.PrimaryIPv6Unavailable: net.DisableIPv6 is not registered");
		return false;
	}
	if (DisableIPv6->GetInt() != 0)
	{
		// UE 5.8 reserves constructor defaults. Keep any active override's tag
		// and priority so scoped settings can still be restored by their owner.
		DisableIPv6->ReplaceCurrentPriorityAndTag(0, ECVF_SetByConsole, ECVF_SetByScalability);
	}
	if (DisableIPv6->GetInt() != 0)
	{
		OutError = TEXT("TsRep.PrimaryIPv6Disabled: unable to enable Unreal IPv6 resolution");
		return false;
	}
	return true;
}

bool ApplyMultihome(const FString& Multihome, TSharedRef<FInternetAddr>& InOutBindAddress, FString& OutError)
{
	// Leave existing IPv4 startup semantics alone. All IPv6 literals, including disabled-rollout
	// smoke launches, need the scope correction even when the opt-in validation flag is absent.
	if (!Multihome.Contains(TEXT(":"))) return true;
	const auto ExplicitAddress = ParseIPv6Bind(Multihome);
	if (!ExplicitAddress.IsValid())
	{
		OutError = TEXT("TsRep.InvalidPrimaryMultihome: expected a numeric IPv6 bind address with a numeric link-local scope");
		return false;
	}
	ExplicitAddress->SetPort(InOutBindAddress->GetPort());
	InOutBindAddress = ExplicitAddress.ToSharedRef();
	return true;
}

bool ValidateListen(FSocket* Socket, const FString& Multihome, const bool bRequireIPv6,
	FString& OutError, FString& OutEvidence)
{
	OutError.Reset();
	OutEvidence.Reset();
	const auto Local = ReadLocal(Socket);
	if (!Local.IsValid())
	{
		OutError = TEXT("TsRep.PrimaryListenReadbackFailed");
		return false;
	}
	if (bRequireIPv6 && !IsNativeIPv6(*Local))
	{
		OutError = TEXT("TsRep.PrimaryListenFamilyMismatch: IPv6 requested but bound socket is not native IPv6");
		return false;
	}
	if (Multihome.Contains(TEXT(":")))
	{
		const auto Expected = ParseIPv6Bind(Multihome);
		if (!Expected.IsValid() || !IsNativeIPv6(*Local) || Local->GetRawIp() != Expected->GetRawIp() ||
			ScopeId(*Local) != ScopeId(*Expected))
		{
			OutError = TEXT("TsRep.PrimaryMultihomeMismatch: bound address/scope differs from explicit multihome");
			return false;
		}
	}
	OutEvidence = FString::Printf(TEXT("listen_family=IPv%u listen=[%s] scope=%u"),
		IsNativeIPv6(*Local) ? 6u : 4u, *Local->ToString(true), ScopeId(*Local));
	return true;
}

bool ValidateBeforeBootstrap(FSocket* Socket, const FInternetAddr* RemoteAddress,
	const bool bRequireIPv6Listen, const bool bRequireIPv6Remote,
	FTsRepEndpointKey& OutRemoteEndpoint, FString& OutError, FString& OutEvidence)
{
	OutRemoteEndpoint = {};
	if (!ValidateListen(Socket, FString(), bRequireIPv6Listen, OutError, OutEvidence)) return false;
	if (!RemoteAddress || !FTsRepEndpointKey::FromInternetAddr(*RemoteAddress, OutRemoteEndpoint, true))
	{
		OutError = TEXT("TsRep.InvalidPrimaryRemoteEndpoint");
		return false;
	}
	if (bRequireIPv6Remote && !OutRemoteEndpoint.IsIPv6())
	{
		OutError = TEXT("TsRep.PrimaryRemoteFamilyMismatch: IPv6 requested but GetRemoteAddr is not native IPv6");
		return false;
	}
	OutEvidence += FString::Printf(TEXT(" remote_family=IPv%u remote=[%s]"),
		OutRemoteEndpoint.IsIPv6() ? 6u : 4u, *OutRemoteEndpoint.ToString());
	return true;
}
}
