// Copyright 2026 Mickie Zhou. All Rights Reserved.

#if WITH_DEV_AUTOMATION_TESTS

#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"
#include "SocketSubsystem.h"
#include "Sockets.h"
#include "TsRepSocket.h"
#include "TsRepThread.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepClientSocketWaitTest,
	"RepMultiThreads.Client.SocketReadinessAndRetirement",
	EAutomationTestFlags::ClientContext | EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FTsRepClientSocketWaitTest::RunTest(const FString&)
{
	auto Runnable = MakeUnique<FTsRepRunnable>();
	TestFalse(TEXT("No socket uses the worker event"), Runnable->WaitForClientRead(1));
	auto MakeSocket = []()
	{
		return TsRepSocket::CreateBound(FNetworkProtocolTypes::IPv4, 0, false, 65536, 65536);
	};
	Runnable->ClientSocket = MakeSocket();
	if (!TestNotNull(TEXT("Bound client socket"), Runnable->ClientSocket)) return false;
	ON_SCOPE_EXIT { Runnable->DestroyClientSocket(); };

	auto Destination = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM)->CreateInternetAddr(FNetworkProtocolTypes::IPv4);
	bool bValid = false;
	Destination->SetIp(TEXT("127.0.0.1"), bValid);
	Destination->SetPort(Runnable->ClientSocket->GetPortNo());
	const uint8 Payload = 17;
	int32 Sent = 0;
	if (!TestTrue(TEXT("Self-addressed loopback send"), bValid &&
		Runnable->ClientSocket->SendTo(&Payload, 1, Sent, *Destination) && Sent == 1)) return false;
	if (!TestTrue(TEXT("Datagram reached the socket"), Runnable->ClientSocket->Wait(
		ESocketWaitConditions::WaitForRead, FTimespan::FromSeconds(1)))) return false;
	TestTrue(TEXT("Readiness wakes the worker"), Runnable->WaitForClientRead(10) && Runnable->bClientReadWakePending);
	TestFalse(TEXT("No receive progress forces a timed yield"), Runnable->WaitForClientRead(10));
	TestTrue(TEXT("Worker can resume after yielding"), Runnable->WaitForClientRead(10) && Runnable->bClientReadWakePending);

	// Exercise the exact interleaving without relying on a scheduler race.
	FSocket* Retired = Runnable->PinClientSocketForWait();
	const int32 OriginalPort = Retired->GetPortNo();
	Runnable->DestroyClientSocket();
	TestNull(TEXT("Revocation immediately hides the endpoint"), Runnable->ClientSocket);
	TestEqual(TEXT("Pinned socket remains usable until the wait finishes"), Retired->GetPortNo(), OriginalPort);
	FSocket* Replacement = MakeSocket();
	Runnable->ClientSocket = Replacement;
	Runnable->ReleaseClientSocketAfterWait(Retired);
	TestNull(TEXT("No wait left pinned"), Runnable->PinnedClientSocket);
	TestTrue(TEXT("Releasing the old socket leaves the successor usable"),
		Replacement && Runnable->ClientSocket == Replacement && Replacement->GetPortNo() > 0);
	return true;
}

#endif
