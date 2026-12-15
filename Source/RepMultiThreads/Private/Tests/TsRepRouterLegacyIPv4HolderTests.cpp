// Copyright 2026 Mickie Zhou. All Rights Reserved.

#if WITH_DEV_AUTOMATION_TESTS

// A plain IPv4 listener can block the router's dual-stack exclusive bind and swallow
// loopback registration traffic. Exercise wildcard and loopback-only listeners using
// OS-selected ports so the configured live router port remains untouched.

#include "Misc/AutomationTest.h"
#include "Common/UdpSocketBuilder.h"
#include "Interfaces/IPv4/IPv4Address.h"
#include "Interfaces/IPv4/IPv4Endpoint.h"
#include "IPAddress.h"
#include "SocketSubsystem.h"
#include "Sockets.h"
#include "SocketTypes.h"
#include "TsRepRouter.h"
#include "TsRepRouterProtocol.h"
#include "TsRepSocket.h"
#include "TsRepPortOwner.h"
#include "HAL/PlatformProcess.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepRouterLegacyIPv4HolderTest,
	"RepMultiThreads.Router.Election.LegacyIPv4Holder",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FTsRepRouterLegacyIPv4HolderTest::RunTest(const FString& Parameters)
{
	(void)Parameters;
	ISocketSubsystem* Subsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
	if (!TestNotNull(TEXT("Platform socket subsystem"), Subsystem)) return false;

	auto DestroySocket = [Subsystem](FSocket*& Socket)
	{
		if (Socket)
		{
			Socket->Close();
			Subsystem->DestroySocket(Socket);
			Socket = nullptr;
		}
	};

	// Match the legacy IPv4 socket policy (non-blocking, no reuse).
	auto BindLegacyIPv4Lord = [](uint16 Port, bool bLoopbackOnly) -> FSocket*
	{
		FUdpSocketBuilder Builder(TEXT("TsRep legacy IPv4 Lord"));
		Builder.AsNonBlocking()
			.WithReceiveBufferSize(TS_REP_MAX_BUFFER_SIZE_CS * 1024)
			.WithSendBufferSize(TS_REP_MAX_BUFFER_SIZE * 1024)
			.BoundToPort(Port);
		if (bLoopbackOnly)
		{
			Builder.BoundToAddress(FIPv4Address::InternalLoopback);
		}
		return Builder.Build();
	};

	// Pick a port the current Lord policy can own, then release it.
	FSocket* Probe = FTsRepRouterRunnable::CreateLordRouterSocket(0);
	if (!TestNotNull(TEXT("An OS-selected port is available to the current Lord policy"), Probe)) return false;
	const uint16 Port = static_cast<uint16>(Probe->GetPortNo());
	DestroySocket(Probe);
	if (!TestTrue(TEXT("The OS assigned a port"), Port != 0)) return false;

	// 1) Legacy IPv4 holder blocks the current Lord election.
	FSocket* LegacyLord = BindLegacyIPv4Lord(Port, false);
	if (!TestNotNull(TEXT("Legacy IPv4 Lord binds 0.0.0.0 on the router port"), LegacyLord)) return false;

	FString LordBindError;
	FSocket* Contender = FTsRepRouterRunnable::CreateLordRouterSocket(Port, &LordBindError);
	TestNull(TEXT("Current dual-stack exclusive Lord cannot bind while an IPv4 socket owns the port"), Contender);
	TestTrue(TEXT("Lord socket factory preserves the native bind error"), LordBindError.Contains(TEXT("socket_error=")));
#if PLATFORM_WINDOWS
	TestTrue(TEXT("Windows reports WSAEADDRINUSE"), LordBindError.Contains(TEXT("socket_error=10048")));
	bool bFoundOwner = false;
	for (const FTsRepPortOwner& Owner : TsRepPortOwner::FindUdpOwners(Port))
	{
		bFoundOwner |= Owner.Pid == FPlatformProcess::GetCurrentProcessId() && !Owner.bIPv6 && Owner.Address == TEXT("0.0.0.0");
	}
	TestTrue(TEXT("UDP owner enumeration finds this process's legacy IPv4 holder"), bFoundOwner);
#endif
	DestroySocket(Contender);

	FString BindError;
	FSocket* Direct = TsRepSocket::CreateBound(FNetworkProtocolTypes::IPv6, Port, true,
		TS_REP_MAX_BUFFER_SIZE_CS * 1024, TS_REP_MAX_BUFFER_SIZE * 1024, &BindError);
	TestNull(TEXT("TsRepSocket::CreateBound(IPv6, dual-stack) fails"), Direct);
	TestTrue(*FString::Printf(TEXT("The failure is at Bind, not at an option (got: %s)"), *BindError),
		BindError.StartsWith(TEXT("Bind failed")));
	DestroySocket(Direct);

	// 2) The legacy holder receives what the DS slave sends to the Lord: SlaveInitRouterSocket
	//    targets FIPv4Endpoint(InternalLoopback, TS_REP_ROUTER_PORT) from an IPv4 socket.
	{
		FSocket* SlaveLikeSender = Subsystem->CreateSocket(NAME_DGram, TEXT("TsRep slave-like sender"),
			FNetworkProtocolTypes::IPv4);
		if (TestNotNull(TEXT("Slave-like IPv4 sender"), SlaveLikeSender))
		{
			const TSharedRef<FInternetAddr> LordAddress =
				FIPv4Endpoint(FIPv4Address::InternalLoopback, Port).ToInternetAddr();
			static const uint8 Payload[] = { 'T', 's', 'R', 'e', 'p', 'P', 'r', 'o', 'b', 'e' };
			int32 BytesSent = 0;
			TestTrue(TEXT("Registration-shaped datagram sent to 127.0.0.1:<router port>"),
				SlaveLikeSender->SendTo(Payload, sizeof(Payload), BytesSent, *LordAddress) &&
				BytesSent == static_cast<int32>(sizeof(Payload)));

			bool bReceived = false;
			if (LegacyLord->Wait(ESocketWaitConditions::WaitForRead, FTimespan::FromSeconds(2.0)))
			{
				uint8 Buffer[64];
				int32 BytesRead = 0;
				TSharedRef<FInternetAddr> Source = Subsystem->CreateInternetAddr(FNetworkProtocolTypes::IPv4);
				bReceived = LegacyLord->RecvFrom(Buffer, sizeof(Buffer), BytesRead, *Source) &&
					BytesRead == static_cast<int32>(sizeof(Payload)) &&
					FMemory::Memcmp(Buffer, Payload, sizeof(Payload)) == 0;
			}
			TestTrue(TEXT("The stale legacy holder swallows the slave's Lord registration traffic"), bReceived);
		}
		DestroySocket(SlaveLikeSender);
	}

	// 3) Once the legacy holder exits, the retrying Lord (TsRepRouter.cpp: LordInitRouterSocket
	//    each tick while !IsLordAlive) takes the port.
	DestroySocket(LegacyLord);
	FSocket* Successor = FTsRepRouterRunnable::CreateLordRouterSocket(Port);
	TestNotNull(TEXT("Current Lord takes the port after the legacy holder exits"), Successor);
	DestroySocket(Successor);

#if PLATFORM_WINDOWS
	// 4) A loopback-only IPv4 holder (invisible to the client's "netstat | findstr 0.0.0.0"
	//    snapshot) also blocks the wildcard exclusive bind on Windows (WSAEADDRINUSE).
	FSocket* LoopbackHolder = BindLegacyIPv4Lord(Port, true);
	if (TestNotNull(TEXT("Loopback-only IPv4 holder binds 127.0.0.1 on the router port"), LoopbackHolder))
	{
		Contender = FTsRepRouterRunnable::CreateLordRouterSocket(Port);
		TestNull(TEXT("Current Lord cannot bind while a loopback-only IPv4 socket owns the port"), Contender);
		DestroySocket(Contender);
	}
	DestroySocket(LoopbackHolder);
#endif

	// 5) Consequence: with no compatible Lord ACK the slave registration never becomes ready, so
	//    ProcessUniversalDataTransfers returns early and client forwarding stays withheld no matter
	//    how long the DS waits.
	{
		TsRepRouterProtocol::FRegistrationState Registration;
		Registration.BeginRequest();
		const double Now = FPlatformTime::Seconds();
		TestFalse(TEXT("Registration is not ready without a Lord ACK"), Registration.IsReady(Now));
		TestFalse(TEXT("Registration is still not ready long after the request"), Registration.IsReady(Now + 60.0));
	}
	{
		FTsRepRouterRunnable Router;
		Router.ReportIncompatibleLordPacket();
		TestFalse(TEXT("A legacy reply cannot make the router ready"), Router.IsReady());
		TestTrue(TEXT("The readiness failure identifies legacy replies"),
			Router.GetReadinessFailureDetail().Contains(TEXT("legacy_lord_suspected=1")));
		FTsRepPortOwner Owner;
		Owner.Pid = MAX_uint32;
		Owner.ImageName = TEXT("very-long-unicode-测试文件名服务器.exe");
		const FString Detail = TsRepPortOwner::MakeFailureDetail(MAX_uint16, 10048, &Owner, true);
		TestTrue(TEXT("Readiness diagnostics include the port"), Detail.Contains(TEXT("65535")));
		TestTrue(TEXT("Current server image is recognized"), TsRepPortOwner::IsCurrentServerImage(FPlatformProcess::ExecutableName(false)));
		TestFalse(TEXT("Unrelated image is rejected"), TsRepPortOwner::IsCurrentServerImage(TEXT("AnUnrelatedProcess.exe")));
	}
	return true;
}

#endif
