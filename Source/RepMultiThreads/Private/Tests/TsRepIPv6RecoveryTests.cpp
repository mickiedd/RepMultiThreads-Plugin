// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "TsRepClientReceiveDrainPolicy.h"
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepIPv6_HeartbeatLossRecovery,
    "RepMultiThreads.IPv6.ClientWire.HeartbeatLossRecovery",
    EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepIPv6_HeartbeatLossRecovery::RunTest(const FString& Parameters)
{
    using namespace TsRepClientReceiveDrainPolicy;
    const float EstablishedTimeout = ResolveReconnectInactivitySeconds(1.0f, true);
    TestEqual(TEXT("Initial admission still retries after one second"),
        ResolveReconnectInactivitySeconds(1.0f, false), 1.0f);
    TestEqual(TEXT("Explicit longer timeout is preserved"),
        ResolveReconnectInactivitySeconds(7.0f, true), 7.0f);
    TestEqual(TEXT("Invalid timeout has a bounded default"),
        ResolveReconnectInactivitySeconds(-1.0f, true), 3.0f);

    // Reproduce the measured 1.2-second heartbeat cadence while gameplay data is
    // blacked out. The old one-second watchdog replaced the wire session before
    // the next valid heartbeat and discarded the missing reliable packet state.
    double LastAccepted = 0;
    int32 Reconnects = 0;
    for (int32 Tick = 1; Tick <= 72; ++Tick)
    {
        const double Now = Tick * 0.05;
        if (Tick % 24 == 0)
        {
            FReceiveBatchRecoveryDecision Decision;
            Decision.NoteAcceptedReceive(7);
            TestTrue(TEXT("Heartbeat commits recovery"), Decision.bShouldCommitRecovery);
            TestEqual(TEXT("Heartbeat retains captured generation"), Decision.AcceptedSessionGeneration, uint32(7));
            LastAccepted = Now;
        }
        else if (Now - LastAccepted > EstablishedTimeout) ++Reconnects;
    }
    TestEqual(TEXT("Heartbeat-only route survives complete gameplay loss"), Reconnects, 0);
    TestFalse(TEXT("One lost heartbeat does not retire the route"), 2.4 > EstablishedTimeout);
    TestTrue(TEXT("Silent route eventually triggers recovery"), 3.1 > EstablishedTimeout);
    return true;
}
#endif
