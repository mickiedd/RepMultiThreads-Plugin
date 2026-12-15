// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "TsRepEndpoint.h"

class FInternetAddr;
class FSocket;

namespace TsRepPrimaryIPv6
{
	// Keep the address passed to Unreal's platform parser free of zone suffixes.
	REPMULTITHREADS_API bool ReadMultihome(const TCHAR* CommandLine, FString& OutAddress, FString& OutError);
	// Opt-in startup enables Unreal IPv6 resolution independently of the TsRep secondary gate.
	REPMULTITHREADS_API bool PrepareStartup(bool bRequireIPv6, bool bInitAsClient,
		const FString& Multihome, FString& OutError);
	// Rebuild the numeric IPv6 address immediately before the engine bind callback. UE 5.8's
	// BSD multihome adapter lookup can otherwise overwrite an explicit numeric scope with zero.
	REPMULTITHREADS_API bool ApplyMultihome(const FString& Multihome,
		TSharedRef<FInternetAddr>& InOutBindAddress, FString& OutError);
	REPMULTITHREADS_API bool ValidateListen(FSocket* Socket, const FString& Multihome,
		bool bRequireIPv6, FString& OutError, FString& OutEvidence);
	REPMULTITHREADS_API bool ValidateBeforeBootstrap(FSocket* Socket, const FInternetAddr* RemoteAddress,
		bool bRequireIPv6Listen, bool bRequireIPv6Remote,
		FTsRepEndpointKey& OutRemoteEndpoint, FString& OutError, FString& OutEvidence);
}
