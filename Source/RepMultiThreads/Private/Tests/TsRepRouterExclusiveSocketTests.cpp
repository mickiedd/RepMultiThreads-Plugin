// Copyright 2026 Mickie Zhou. All Rights Reserved.

#if WITH_DEV_AUTOMATION_TESTS

#include "Misc/AutomationTest.h"
#include "Common/UdpSocketBuilder.h"
#include "SocketSubsystem.h"
#include "Sockets.h"
#include "TsRepRouter.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepRouterExclusiveSocketTest,
	"RepMultiThreads.Router.Election.ExclusiveSocket",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FTsRepRouterExclusiveSocketTest::RunTest(const FString& Parameters)
{
	(void)Parameters;
	auto DestroySocket = [](FSocket*& Socket)
	{
		if (Socket)
		{
			Socket->Close();
			ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM)->DestroySocket(Socket);
			Socket = nullptr;
		}
	};

	// Use an OS-selected port; never compete with the live router on 9527.
	FSocket* Owner = FTsRepRouterRunnable::CreateLordRouterSocket(0);
	if (!TestNotNull(TEXT("First Lord acquires a socket"), Owner)) return false;
	const uint16 Port = static_cast<uint16>(Owner->GetPortNo());
	TestTrue(TEXT("The OS assigned a port"), Port != 0);

	FSocket* Contender = FTsRepRouterRunnable::CreateLordRouterSocket(Port);
	TestNull(TEXT("A second Lord cannot share ownership"), Contender);
	DestroySocket(Contender);

#if PLATFORM_LINUX
	// Linux requires compatible reuse options on both sockets. Windows has
	// different SO_REUSEADDR semantics for a deliberately reusable contender.
	FSocket* LegacyContender = FUdpSocketBuilder(TEXT("TsRep legacy contender"))
		.AsNonBlocking().AsReusable().BoundToPort(Port).Build();
	TestNull(TEXT("A reusable legacy socket cannot share the exclusive port"), LegacyContender);
	DestroySocket(LegacyContender);
#endif
	DestroySocket(Owner);

	Owner = FTsRepRouterRunnable::CreateLordRouterSocket(Port);
	TestNotNull(TEXT("A replacement Lord acquires the port after owner shutdown"), Owner);
	DestroySocket(Owner);

	// During upgrades an old Lord may still own a reusable socket. The new Lord
	// must wait for it to exit instead of creating another independent router.
	FSocket* LegacyOwner = FUdpSocketBuilder(TEXT("TsRep legacy owner"))
		.AsNonBlocking().AsReusable().BoundToPort(0).Build();
	if (!TestNotNull(TEXT("Legacy owner acquires a test port"), LegacyOwner)) return false;
	const uint16 LegacyPort = static_cast<uint16>(LegacyOwner->GetPortNo());
	Contender = FTsRepRouterRunnable::CreateLordRouterSocket(LegacyPort);
	TestNull(TEXT("New Lord waits while a legacy owner is active"), Contender);
	DestroySocket(Contender);
	DestroySocket(LegacyOwner);
	Owner = FTsRepRouterRunnable::CreateLordRouterSocket(LegacyPort);
	TestNotNull(TEXT("New Lord takes over after legacy owner shutdown"), Owner);
	DestroySocket(Owner);
	return true;
}

#endif
