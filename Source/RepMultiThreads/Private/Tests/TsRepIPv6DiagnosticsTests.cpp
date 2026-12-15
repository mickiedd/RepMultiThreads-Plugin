// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS
#include "Async/Async.h"
#include "TsRep.h"
#include "TsRepIPv6Diagnostics.h"
#include "TsRepRouter.h"
#include "TsRepSocket.h"

using TsRepIPv6Diagnostics::EEvent;

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepIPv6RouterPortOverrideTest,
    "RepMultiThreads.IPv6.Diagnostics.IsolatedRouterPort",
    EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepIPv6RouterPortOverrideTest::RunTest(const FString&)
{
    uint16 Port = 0;
    for (const TCHAR* Invalid : {TEXT(""),TEXT("0"),TEXT("65536"),TEXT("4294967297"),TEXT("-1"),TEXT("+9527"),TEXT("9527x"),TEXT(" 9527")})
    {
        Port = 99;
        TestFalse(TEXT("Invalid launch override rejects rather than selecting an ephemeral/shared port"), TryParseTsRepRouterPort(Invalid,Port));
        TestEqual(TEXT("Failed parse clears output"), Port, uint16(0));
    }
    TestTrue(TEXT("Lowest explicit port supported"), TryParseTsRepRouterPort(TEXT("1"),Port));
    TestEqual(TEXT("Lowest explicit port preserved"), Port, uint16(1));
    TestTrue(TEXT("Highest explicit port supported"), TryParseTsRepRouterPort(TEXT("65535"),Port));
    TestEqual(TEXT("Highest explicit port preserved"), Port, uint16(65535));
    TestTrue(TEXT("Legacy default value supported"), TryParseTsRepRouterPort(TEXT("9527"),Port));
    TestEqual(TEXT("Default port value preserved"), Port, uint16(9527));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepIPv6DiagnosticsSnapshotTest,
    "RepMultiThreads.IPv6.Diagnostics.SnapshotAndConcurrency",
    EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepIPv6DiagnosticsSnapshotTest::RunTest(const FString&)
{
    const auto Before = TsRepIPv6Diagnostics::Snapshot();
    TArray<TFuture<void>> Workers;
    for (int32 Worker = 0; Worker < 4; ++Worker)
        Workers.Add(Async(EAsyncExecution::Thread, []()
        {
            for (int32 Index = 0; Index < 250; ++Index)
                TsRepIPv6Diagnostics::Record(EEvent::EndpointLookupMiss, TEXT("diagnostic_concurrency_test"));
        }));
    for (auto& Worker : Workers) Worker.Get();
    const auto After = TsRepIPv6Diagnostics::Snapshot();
    TestEqual(TEXT("Concurrent events are never lost"),
        After.Get(EEvent::EndpointLookupMiss)-Before.Get(EEvent::EndpointLookupMiss), uint64(1000));
    const FString Json = After.ToJson();
    TestTrue(TEXT("Snapshot declares event semantics rather than active gauges"), Json.Contains(TEXT("\"semantics\":\"process_lifetime_events\"")));
    TestTrue(TEXT("Snapshot carries current router capability revision"), Json.Contains(
        FString::Printf(TEXT("\"router_revision\":%u"), TsRepRouterProtocol::Revision)));
    TSet<FString> Names;
    for (int32 Index = 0; Index < TsRepIPv6Diagnostics::EventCount; ++Index)
    {
        const TCHAR* Name = TsRepIPv6Diagnostics::EventName(static_cast<EEvent>(Index));
        TestFalse(TEXT("Every metric has a unique stable name"), Names.Contains(Name));
        Names.Add(Name);
        TestTrue(TEXT("Every metric is present even when zero"), Json.Contains(FString::Printf(TEXT("\"%s\":"), Name)));
    }
    TestFalse(TEXT("Snapshot never contains bootstrap secret fields"), Json.Contains(TEXT("secret")));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepIPv6DiagnosticsLifecycleTest,
    "RepMultiThreads.IPv6.Diagnostics.ProductionLifecycle",
    EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepIPv6DiagnosticsLifecycleTest::RunTest(const FString&)
{
    FTsRepEndpointKey V4, V6, Mapped;
    TestTrue(TEXT("IPv4 fixture"), FTsRepEndpointKey::Parse(TEXT("203.0.113.4"), 7777, V4));
    TestTrue(TEXT("IPv6 fixture"), FTsRepEndpointKey::Parse(TEXT("2001:db8::4"), 7777, V6));
    TestTrue(TEXT("Mapped fixture canonicalizes"), FTsRepEndpointKey::Parse(TEXT("::ffff:203.0.113.4"), 7777, Mapped));
    const auto Before = TsRepIPv6Diagnostics::Snapshot();
    TsRepIPv6Diagnostics::RecordPrimarySession(V4);
    TsRepIPv6Diagnostics::RecordPrimarySession(V6);
    TsRepIPv6Diagnostics::RecordPrimarySession(Mapped);
    auto Cache = MakeUnique<FTsRepCache>();
    Cache->RegisterPrimarySession(123, 10, FGuid(1,2,3,4));
    TestTrue(TEXT("Real publication counts an IPv4 route"), Cache->TryPublishEndpointRoute(123,10,1,100,&V4));
    TestFalse(TEXT("Duplicate commit rejected before family event"), Cache->TryPublishEndpointRoute(123,10,1,100,&V4));
    TestFalse(TEXT("Superseded primary commit rejected"), Cache->TryPublishEndpointRoute(123,9,2,101,&V6));
    TestTrue(TEXT("Authenticated replacement counts IPv6 commit"), Cache->TryPublishEndpointRoute(123,10,2,101,&V6));
    uint64 WireSession = 0;
    TestFalse(TEXT("Retired route fails authoritative lookup"), Cache->TryGetActiveEndpointWireSessionId(123,1,10,WireSession));
    TestTrue(TEXT("Current route lookup succeeds"), Cache->TryGetActiveEndpointWireSessionId(123,2,10,WireSession));
    TsRepIPv6Diagnostics::RecordHeartbeatRecovery(V4, 100, 0);
    TsRepIPv6Diagnostics::RecordHeartbeatRecovery(V6, 0, 0);
    TsRepIPv6Diagnostics::RecordHeartbeatRecovery(V6, 100, 1);
    TsRepIPv6Diagnostics::RecordHeartbeatRecovery(V6, 100, 0);
    const auto After = TsRepIPv6Diagnostics::Snapshot();
    auto Delta = [&](EEvent Event) { return After.Get(Event)-Before.Get(Event); };
    TestEqual(TEXT("Mapped primary counts only IPv4"), Delta(EEvent::PrimaryIPv4), uint64(2));
    TestEqual(TEXT("Native primary counts IPv6"), Delta(EEvent::PrimaryIPv6), uint64(1));
    TestEqual(TEXT("Rejected retry does not double-count IPv4 commit"), Delta(EEvent::SecondaryIPv4), uint64(1));
    TestEqual(TEXT("Only accepted IPv6 commit counted"), Delta(EEvent::SecondaryIPv6), uint64(1));
    TestEqual(TEXT("Generation rejection recorded"), Delta(EEvent::StaleGenerationReject), uint64(1));
    TestEqual(TEXT("Both stale publication reasons recorded"), Delta(EEvent::StaleRouteCommitReject), uint64(2));
    TestEqual(TEXT("Failed authoritative lookup recorded"), Delta(EEvent::EndpointLookupMiss), uint64(1));
    TestEqual(TEXT("Only first recovery for established IPv6 route counts loss"), Delta(EEvent::IPv6HeartbeatLoss), uint64(1));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepIPv6DiagnosticsSocketTest,
    "RepMultiThreads.IPv6.Diagnostics.ProductionSocketFailures",
    EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepIPv6DiagnosticsSocketTest::RunTest(const FString&)
{
    const auto Before = TsRepIPv6Diagnostics::Snapshot();
    TsRepSocket::FCreateBoundTestHooks OptionFailure;
    OptionFailure.bFailIPv6Option = true;
    FString Error;
    TestNull(TEXT("Real socket option failure rejects startup"), TsRepSocket::CreateBoundForTests(
        FNetworkProtocolTypes::IPv6,0,true,4096,4096,OptionFailure,&Error));
    TestTrue(TEXT("Option failure diagnosed at its actual stage"), Error.Contains(TEXT("injected IPV6_V6ONLY")));
    TsRepSocket::FCreateBoundTestHooks BindFailure;
    BindFailure.bFailBind = true;
    TestNull(TEXT("Real bind failure rejects startup"), TsRepSocket::CreateBoundForTests(
        FNetworkProtocolTypes::IPv6,0,true,4096,4096,BindFailure,&Error));
    TestTrue(TEXT("Bind failure diagnosed at its actual stage"), Error.Contains(TEXT("injected Bind")));
    TestNull(TEXT("Unsupported family rejects before creation"), TsRepSocket::CreateBound(NAME_None,0,false,4096,4096,&Error));
    const auto After = TsRepIPv6Diagnostics::Snapshot();
    TestEqual(TEXT("IPv6 option/setup failure counted"), After.Get(EEvent::IPv6SocketCreateFailure)-Before.Get(EEvent::IPv6SocketCreateFailure), uint64(1));
    TestEqual(TEXT("IPv6 bind failure counted separately"), After.Get(EEvent::IPv6SocketBindFailure)-Before.Get(EEvent::IPv6SocketBindFailure), uint64(1));
    TestEqual(TEXT("Each partially created socket counted and destroyed"), After.Get(EEvent::PartialSocketRollback)-Before.Get(EEvent::PartialSocketRollback), uint64(2));
    TestEqual(TEXT("Unsupported family counted"), After.Get(EEvent::UnsupportedFamily)-Before.Get(EEvent::UnsupportedFamily), uint64(1));
    TestEqual(TEXT("Option failure released ownership"), OptionFailure.DestroyedSockets, 1);
    TestEqual(TEXT("Bind failure released ownership"), BindFailure.DestroyedSockets, 1);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepIPv6DiagnosticsRouterTest,
    "RepMultiThreads.IPv6.Diagnostics.ProductionRouterDecisions",
    EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepIPv6DiagnosticsRouterTest::RunTest(const FString&)
{
    FTsRepRouterRunnable Router;
    Router.Init();
    FTsRepEndpointKey Source;
    FTsRepEndpointKey::Parse(TEXT("127.0.0.1"), 9000, Source, true);
    const auto Before = TsRepIPv6Diagnostics::Snapshot();
    auto Dispatch = [&](FTsRepWriter& Writer)
    {
        FTsRepReader Reader(Writer.GetData(),Writer.GetDataSize(),false);
        ERouterMsgType Kind;
        Reader << Kind;
        Router.ProcessRouterMessage(Kind,Reader,Source,Writer.GetData(),Writer.GetDataSize());
    };
    FTsRepWriter OldRegistration;
    OldRegistration << RouterMsg_SlaveHeartbeat << uint16(7001) << uint16(7002) << uint16(0);
    Dispatch(OldRegistration);
    FTsRepWriter Registration;
    TsRepRouterProtocol::WriteSlaveHeader(Registration,RouterMsg_SlaveHeartbeat,7001,7002,FGuid(1,2,3,4),FGuid());
    Registration << uint64(1) << uint16(0);
    Dispatch(Registration);
    Dispatch(Registration); // Duplicate must not refresh the lease.
    const FGuid Lord(5,6,7,8);
    const uint64 Sequence = Router.Registration.BeginRequest();
    TestTrue(TEXT("Real receiver accepts a correlated ACK"), Router.AcceptLordEnvelope(Router.GetInstanceId(),Lord,true,Sequence));
    TestFalse(TEXT("Wrong boot envelope cannot use current readiness"), Router.AcceptLordEnvelope(Router.GetInstanceId(),FGuid(9,10,11,12),false));
    const auto After = TsRepIPv6Diagnostics::Snapshot();
    TestEqual(TEXT("Compatible registration counted"), After.Get(EEvent::RouterRegistrationAccepted)-Before.Get(EEvent::RouterRegistrationAccepted), uint64(1));
    TestEqual(TEXT("Legacy and duplicate registrations counted"), After.Get(EEvent::RouterRegistrationRejected)-Before.Get(EEvent::RouterRegistrationRejected), uint64(2));
    TestEqual(TEXT("Readiness transition counted once"), After.Get(EEvent::RouterReady)-Before.Get(EEvent::RouterReady), uint64(1));
    TestEqual(TEXT("Unauthorized envelope readiness failure counted"), After.Get(EEvent::RouterReadinessFailure)-Before.Get(EEvent::RouterReadinessFailure), uint64(1));
    Router.Stop(); Router.DoStop();
    return true;
}
#endif
