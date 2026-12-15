// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once
#include "TsRepEndpoint.h"

class FSocket;
namespace TsRepSocket
{
	// IPv6 public traffic is independently gated; v3 over IPv4 always remains available.
	REPMULTITHREADS_API bool IsIPv6Enabled();
	/**
	 * Creates and binds exclusively in the requested family. IPv6 sets AND verifies
	 * IPV6_V6ONLY before Bind. All failures close/destroy the socket; no partial ownership
	 * escapes. Port zero requests an ephemeral port. The caller destroys a successful socket.
	 */
	REPMULTITHREADS_API FSocket* CreateBound(const FName& Protocol, int32 Port,
		bool bDualStack, int32 ReceiveBytes, int32 SendBytes, FString* OutError = nullptr);
	// IPv4 destinations on the dual-stack AF_INET6 Lord socket must be explicitly mapped.
	// The client's mapped primary address is canonical IPv4 and uses AF_INET instead.
	REPMULTITHREADS_API TSharedPtr<FInternetAddr> Destination(
		const FTsRepEndpointKey& Endpoint, const FName& SocketProtocol);

#if WITH_DEV_AUTOMATION_TESTS
	/** Per-call fault injection: never changes the behavior of other threads' sockets. */
	struct FCreateBoundTestHooks
	{
		bool bFailIPv6Option = false;
		// Pass a zero-length option value through the real IPV6_V6ONLY setsockopt call.
		// Unlike bFailIPv6Option, this must receive a native OS error to count.
		bool bFailIPv6OptionWithNativeError = false;
		bool bFailBind = false;
		int32 OptionAttempts = 0;
		int32 NativeOptionFailures = 0;
		int32 BindAttempts = 0;
		int32 DestroyedSockets = 0;
	};
	REPMULTITHREADS_API FSocket* CreateBoundForTests(const FName& Protocol, int32 Port,
		bool bDualStack, int32 ReceiveBytes, int32 SendBytes,
		FCreateBoundTestHooks& Hooks, FString* OutError = nullptr);
#endif
}
