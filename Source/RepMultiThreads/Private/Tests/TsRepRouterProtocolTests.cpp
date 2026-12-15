// Copyright 2026 Mickie Zhou. All Rights Reserved.

#if WITH_DEV_AUTOMATION_TESTS

#include "HAL/IConsoleManager.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"
#include "TsRepProtocal.h"
#include "TsRepRouter.h"
#include "TsRepSocket.h"
#include "TsRepWireCompat.h"
#include "Sockets.h"
#include "SocketSubsystem.h"

namespace
{
    const FGuid TestDS(11,12,13,14);
    const FGuid TestLord(21,22,23,24);

    FTsRepRouterRoute MakeRoute(const TCHAR* Address, uint16 DSPort = 7001)
    {
        FTsRepRouterRoute Route;
        Route.DSPort = DSPort;
        Route.DSInstance = TestDS;
        Route.PlayerId = 41;
        Route.PrimarySessionToken = 42;
        Route.EndpointGeneration = 43;
        Route.WireSessionId = 44;
        FTsRepEndpointKey::Parse(Address,8001,Route.Endpoint,true);
        return Route;
    }

    void WriteRegistration(FTsRepWriter& Writer, const FGuid& DS = TestDS, uint64 Sequence = 1)
    {
        TsRepRouterProtocol::WriteSlaveHeader(Writer,RouterMsg_SlaveHeartbeat,7001,7002,DS,FGuid());
        Writer << Sequence << uint16(3);
    }

    void WriteClientRecord(FTsRepWriter& Writer, const FTsRepRouterRoute& Route, SIZE_T PayloadSize = 9)
    {
        const FNetworkGUID NetGUID;
        Writer << RouterTransfer_ClientMessage << Route.DSPort << NetGUID;
        TsRepRouterProtocol::WriteRoute(Writer,Route);
        Writer << uint8(HIGH_PRIORITY);
        for (SIZE_T Index = 0; Index < PayloadSize; ++Index) Writer << uint8(Index);
    }

    bool ValidateSlave(const FTsRepWriter& Writer, TsRepWireCompat::FValidatedSlaveMessage& Result)
    {
        FTsRepReader Reader(Writer.GetData(),Writer.GetDataSize(),false);
        ERouterMsgType Kind;
        Reader << Kind;
        return TsRepWireCompat::ValidateSlaveMessagePayload(Kind,Reader,Writer.GetDataSize(),Result);
    }
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepRouterProtocolEnvelopeTest,
    "RepMultiThreads.Router.Protocol.EnvelopeAndBounds",
    EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepRouterProtocolEnvelopeTest::RunTest(const FString& Parameters)
{
    for (const TCHAR* Address : {TEXT("203.0.113.41"),TEXT("2001:db8::41"),TEXT("fe80::41%9")})
    {
        const FTsRepRouterRoute Route = MakeRoute(Address);
        TestTrue(TEXT("Test destination is valid"),Route.IsValid());
        FTsRepWriter RouteWriter;
        TsRepRouterProtocol::WriteRoute(RouteWriter,Route);
        TestEqual(TEXT("Exact serialized route budget"),RouteWriter.GetDataSize(),TsRepRouterProtocol::RouteBytes);
        FTsRepReader RouteReader(RouteWriter.GetData(),RouteWriter.GetDataSize(),false);
        FTsRepRouterRoute DecodedRoute;
        TestTrue(TEXT("Route decodes"),TsRepRouterProtocol::ReadRoute(RouteReader,DecodedRoute));
        TestTrue(TEXT("All address and identity fields survive"),DecodedRoute == Route);
        for (SIZE_T Size = 0; Size < RouteWriter.GetDataSize(); ++Size)
        {
            FTsRepReader Truncated(RouteWriter.GetData(),Size,false);
            TestFalse(TEXT("Every truncated route rejects"),TsRepRouterProtocol::ReadRoute(Truncated,DecodedRoute));
        }

        FTsRepWriter_RouterData Forwarded(Route.Endpoint,TestDS,TestLord);
        Forwarded << RouterMsg_ClientMessage << uint16(7001) << Route.PlayerId;
        FTsRepReader_RouterData Reader(Forwarded.GetData(),Forwarded.GetDataSize());
        FTsRepEndpointKey Observed;
        ERouterMsgType Kind;
        TestTrue(TEXT("Forwarded endpoint envelope decodes"),Reader.ExtractData(Observed,Kind));
        TestTrue(TEXT("Observed source endpoint preserved including scope"),Observed == Route.Endpoint);
        TestEqual(TEXT("Forwarded payload starts at declared offset"),Reader.GetSizeLeft(),sizeof(uint16)+sizeof(uint64));
        TestTrue(TEXT("Envelope identifies destination DS and sending Lord"),Reader.Instance == TestDS && Reader.LordInstance == TestLord);

        // Change the actual selected version, while leaving supported min/max compatible.
        TArray<uint8> BadVersion;
        BadVersion.Append(Forwarded.GetBuffer(),Forwarded.GetDataSize());
        BadVersion[TsRepRouterProtocol::CapabilityBytes] = TsRepRouterProtocol::EnvelopeVersion + 1;
        FTsRepReader_RouterData BadReader(BadVersion.GetData(),BadVersion.Num());
        TestFalse(TEXT("Unsupported selected envelope rejected"),BadReader.ExtractData(Observed,Kind));
    }

    FTsRepWriter Registration;
    WriteRegistration(Registration);
    TsRepWireCompat::FValidatedSlaveMessage Decoded;
    TestTrue(TEXT("Production registration schema accepted"),ValidateSlave(Registration,Decoded));
    TestEqual(TEXT("Registration exact byte budget"),Registration.GetDataSize(),TsRepRouterProtocol::SlavePrefixBytes+10);
    TestEqual(TEXT("Registration nonce survives"),Decoded.RegistrationSequence,uint64(1));
    for (SIZE_T Size = 1; Size < Registration.GetDataSize(); ++Size)
    {
        FTsRepReader Truncated(Registration.GetBuffer()+1,Size-1,false);
        TestFalse(TEXT("All registration truncations reject before state installation"),
            TsRepWireCompat::ValidateSlaveMessagePayload(RouterMsg_SlaveHeartbeat,Truncated,Size,Decoded));
    }
    // Capabilities offsets are relative to the first kind/DS/Slave fields.
    const int32 PrefixBytes = sizeof(ERouterMsgType)+2*sizeof(uint16);
    for (const int32 Offset : {0,4,6,7,8,9})
    {
        TArray<uint8> Mutated;
        Mutated.Append(Registration.GetBuffer(),Registration.GetDataSize());
        Mutated[PrefixBytes+Offset] ^= 0x40;
        FTsRepReader MutatedReader(Mutated.GetData()+1,Mutated.Num()-1,false);
        // A larger supported max revision remains compatible; all other mutations are invalid.
        const bool Valid = TsRepWireCompat::ValidateSlaveMessagePayload(RouterMsg_SlaveHeartbeat,
            MutatedReader,Mutated.Num(),Decoded);
        TestEqual(TEXT("Capabilities enforce magic, revision, range, family and datagram policy"),Valid,Offset == 7);
    }
    FTsRepWriter Legacy;
    Legacy << RouterMsg_SlaveHeartbeat << uint16(7001) << uint16(7002) << uint16(3);
    TestFalse(TEXT("Legacy kind-only registration rejected"),ValidateSlave(Legacy,Decoded));

    for (const SIZE_T PayloadSize : {SIZE_T(0),SIZE_T(TsRepRouterProtocol::MaxPublicDatagram),SIZE_T(TsRepRouterProtocol::MaxPublicDatagram+1)})
    {
        FTsRepWriter Record;
        WriteClientRecord(Record,MakeRoute(TEXT("2001:db8::41")),PayloadSize);
        TestEqual(TEXT("Public payload bounds survive the internal wrapper"),
            TsRepWireCompat::ValidateUniversalRecord(Record.GetData(),Record.GetDataSize()),
            PayloadSize == TsRepRouterProtocol::MaxPublicDatagram);
    }
    // Travel can use the larger process-local datagram, but must fit its Lord relay as well.
    FTsRepWriter LargestRecord;
    const FNetworkGUID NetGUID;
    LargestRecord << RouterTransfer_PlayerTravel << uint16(7003) << NetGUID << uint16(7003) << uint16(0);
    while (LargestRecord.GetDataSize() < TsRepRouterProtocol::MaxUniversalRecordBytes) LargestRecord << uint8(0);
    TestTrue(TEXT("Largest internal record accepted"),TsRepWireCompat::ValidateUniversalRecord(LargestRecord.GetData(),LargestRecord.GetDataSize()));
    FTsRepWriter_RouterData LargestRelay(RouterMsg_SlaveUniversalData,TestDS,TestLord);
    LargestRelay << uint16(7001);
    LargestRelay.CopyFrom(LargestRecord.GetData(),LargestRecord.GetDataSize());
    TestEqual(TEXT("Largest internal relay exactly fits UDP receive/send limit"),LargestRelay.GetDataSize(),SIZE_T(TsRepRouterProtocol::MaxInternalDatagram));
    LargestRecord << uint8(0);
    TestFalse(TEXT("One byte over relay limit rejected before copying"),TsRepWireCompat::ValidateUniversalRecord(LargestRecord.GetData(),LargestRecord.GetDataSize()));
    TestEqual(TEXT("IPv6 minimum MTU leaves exactly 1232 application bytes"),TsRepRouterProtocol::MaxPublicDatagram+40u+8u,1280u);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepRouterProtocolReadinessTest,
    "RepMultiThreads.Router.Protocol.ReadinessAndRestart",
    EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepRouterProtocolReadinessTest::RunTest(const FString& Parameters)
{
    TsRepRouterProtocol::FRegistrationState Registration;
    const FGuid ReplacementLord(31,32,33,34);
    const FGuid ReplacementDS(51,52,53,54);
    TestFalse(TEXT("Fresh slave is not ready"),Registration.IsReady(10));
    TestFalse(TEXT("Unsolicited ACK cannot grant readiness"),Registration.AcceptAck(TestDS,TestDS,TestLord,1,10));
    const uint64 First = Registration.BeginRequest();
    TestFalse(TEXT("A data envelope cannot grant readiness"),Registration.AcceptData(TestDS,TestDS,TestLord,10));
    TestFalse(TEXT("ACK for another DS boot rejected"),Registration.AcceptAck(TestDS,ReplacementDS,TestLord,First,10));
    TestTrue(TEXT("Matching registration ACK grants readiness"),Registration.AcceptAck(TestDS,TestDS,TestLord,First,10));
    TestFalse(TEXT("Duplicate ACK cannot renew the readiness lease"),Registration.AcceptAck(TestDS,TestDS,TestLord,First,11.9));
    TestEqual(TEXT("Duplicate leaves original lease time untouched"),Registration.LastAckSeconds,10.0);
    TestTrue(TEXT("Registered Lord data is accepted"),Registration.AcceptData(TestDS,TestDS,TestLord,10.5));
    TestFalse(TEXT("Replacement Lord cannot forward before its ACK"),Registration.AcceptData(TestDS,TestDS,ReplacementLord,10.5));
    TestFalse(TEXT("Lost Lord expires readiness"),Registration.IsReady(12.0));
    const uint64 Second = Registration.BeginRequest();
    const uint64 ReorderedThird = Registration.BeginRequest();
    TestTrue(TEXT("Replacement must answer a new registration request"),Registration.AcceptAck(TestDS,TestDS,ReplacementLord,Second,13));
    TestFalse(TEXT("Delayed predecessor ACK cannot change successor readiness"),Registration.AcceptAck(TestDS,TestDS,TestLord,First,13.1));
    TestFalse(TEXT("Reordered predecessor ACK cannot resurrect retired Lord even with a higher sequence"),Registration.AcceptAck(TestDS,TestDS,TestLord,ReorderedThird,13.1));
    TestFalse(TEXT("Predecessor Lord data cannot reuse successor registration"),Registration.AcceptData(TestDS,TestDS,TestLord,13.1));
    TestFalse(TEXT("Same DS port from a different boot cannot consume the envelope"),Registration.AcceptData(ReplacementDS,TestDS,ReplacementLord,13.1));
    TestTrue(TEXT("Current Lord remains ready"),Registration.AcceptData(TestDS,TestDS,ReplacementLord,13.1));
    TsRepRouterProtocol::FDSBootRegistry Boots;
    TestTrue(TEXT("First DS boot is admitted"),Boots.TryRegister(7001,TestDS,false));
    TestFalse(TEXT("An active DS cannot be replaced"),Boots.TryRegister(7001,ReplacementDS,true));
    TestTrue(TEXT("An expired DS can be replaced"),Boots.TryRegister(7001,ReplacementDS,false));
    TestFalse(TEXT("Retired boot cannot register even after successor lease expiry"),Boots.TryRegister(7001,TestDS,false));
    TestTrue(TEXT("Same current DS boot may rejoin after a pause"),Boots.TryRegister(7001,ReplacementDS,false));
    for (int32 Index=Boots.RetiredBoots.Num(); Index < TsRepRouterProtocol::FDSBootRegistry::MaxRetiredBoots; ++Index)
        Boots.RetiredBoots.Add(FGuid(100,Index+100,0,0));
    TestFalse(TEXT("Boot tombstones fail closed at the memory bound"),Boots.TryRegister(7001,TestLord,false));
    TestTrue(TEXT("Registry capacity cannot revoke an existing boot"),Boots.TryRegister(7001,ReplacementDS,false));

    FTsRepRouterRoute Route = MakeRoute(TEXT("203.0.113.41"));
    FTsRepRouterRoute Next = Route;
    ++Next.EndpointGeneration;
    Next.Endpoint.Port++;
    TestTrue(TEXT("Authenticated NAT remap advances generation"),TsRepRouterProtocol::CanReplace(Route,Next));
    TestFalse(TEXT("Delayed predecessor generation cannot overwrite remap"),TsRepRouterProtocol::CanReplace(Next,Route));
    Next = Route;
    Next.WireSessionId++;
    TestFalse(TEXT("Same generation cannot change wire session"),TsRepRouterProtocol::CanReplace(Route,Next));
    Next = Route;
    Next.PrimarySessionToken++;
    Next.EndpointGeneration = 1;
    TestTrue(TEXT("Reused player ID belongs to successor primary session"),TsRepRouterProtocol::CanReplace(Route,Next));
    TestFalse(TEXT("Delayed predecessor primary cannot overwrite ID reuse"),TsRepRouterProtocol::CanReplace(Next,Route));
    TMap<FTsRepRouterRoute,int32> Queues;
    Queues.Add(Route,1);
    Queues.Add(Next,2);
    Next.DSPort++;
    Queues.Add(Next,3);
    Next.DSInstance = ReplacementDS;
    Queues.Add(Next,4);
    TestEqual(TEXT("Queue identity separates sessions, DS ports and process boots"),Queues.Num(),4);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepRouterSendWindowTest,
    "RepMultiThreads.Router.Protocol.SendWindow",
    EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepRouterSendWindowTest::RunTest(const FString&)
{
    FTsRepRouterRunnable Router;
    Router.Init();
    ON_SCOPE_EXIT { Router.Stop(); Router.DoStop(); };
    // Send only to this isolated socket. Drive the budget clock directly so
    // the test never depends on thread scheduling or wall-clock sleeps.
    Router.RouterReceivingSocket = TsRepSocket::CreateBound(FNetworkProtocolTypes::IPv4, 0, false, 4096, 4096);
    if (!TestNotNull(TEXT("Loopback socket"), Router.RouterReceivingSocket)) return false;
    Router.bLord.AtomicSet(true);
    FTsRepRouterRoute Route = MakeRoute(TEXT("127.0.0.1"));
    Route.Endpoint.Port = static_cast<uint16>(Router.RouterReceivingSocket->GetPortNo());
    FLordSideSlaveInfo& Slave = Router.SlaveInfos.Add(Route.DSPort);
    Slave.Instance = Route.DSInstance;
    Slave.Routes.Add(Route.PlayerId, Route);
    Slave.Tick();

    const uint8 Bytes[9] = {};
    Router.SlaveTick(100.0);
    const SIZE_T Limit = Router.ClientBytesRemaining;
    if (!TestTrue(TEXT("Two packets fit in the window"), Limit >= 2 * sizeof(Bytes))) return false;
    Router.PushMessageToClient(Route, HIGH_PRIORITY, Bytes, sizeof(Bytes));
    Router.SlaveTick(100.001);
    Router.PushMessageToClient(Route, LOW_PRIORITY, Bytes, sizeof(Bytes));
    Router.SlaveTick(100.005);
    TestEqual(TEXT("Both wakes debit the same global allowance"), Router.ClientBytesRemaining, Limit - 2 * sizeof(Bytes));
    FClientBandwidthTracker* Tracker = Router.ClientBandwidthTrackers.Find(Route);
    if (!TestNotNull(TEXT("Peer tracked"), Tracker)) return false;
    TestEqual(TEXT("Both priorities debit the same peer allowance"), Tracker->BytesSentThisTick, 2 * sizeof(Bytes));

    Router.ClientBytesRemaining = 0;
    Router.PushMessageToClient(Route, HIGH_PRIORITY, Bytes, sizeof(Bytes));
    Router.SlaveTick(100.009);
    TestEqual(TEXT("Early wake cannot restore exhausted global budget"), Router.PendingClientMessageCount.Load(), 1);
    Router.SlaveTick(100.010);
    TestEqual(TEXT("Deferred packet drains at 10 ms"), Router.PendingClientMessageCount.Load(), 0);
    TestEqual(TEXT("Global budget refills once"), Router.ClientBytesRemaining, Limit - sizeof(Bytes));
    TestEqual(TEXT("Peer budget refills on the same boundary"), Tracker->BytesSentThisTick, sizeof(Bytes));
    const IConsoleVariable* PeerLimit = IConsoleManager::Get().FindConsoleVariable(TEXT("tsrep.PerClientMaxBytesPerTick"));
    if (PeerLimit && PeerLimit->GetInt() > 0)
    {
        // Exhaust only this peer's allowance, without changing global CVars.
        Tracker->RecordSent(MAX_int32);
        Router.PushMessageToClient(Route, HIGH_PRIORITY, Bytes, sizeof(Bytes));
        Router.SlaveTick(100.019);
        TestEqual(TEXT("Peer cap defers even with global room"), Router.PendingClientMessageCount.Load(), 1);
        Router.SlaveTick(100.021);
        TestEqual(TEXT("Next window releases the peer"), Router.PendingClientMessageCount.Load(), 0);
    }
    Router.SlaveTick(300.0);
    TestEqual(TEXT("Idle windows never bank credit"), Router.ClientBytesRemaining, Limit);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepRouterLocalRelayTest,
    "RepMultiThreads.Router.Protocol.LocalRelay",
    EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepRouterLocalRelayTest::RunTest(const FString&)
{
    FTsRepRouterRunnable Router;
    Router.Init();
    ON_SCOPE_EXIT { Router.Stop(); Router.DoStop(); };
    Router.DSPort = 7001;
    Router.TsRepPort = 7002;
    Router.LocalSourcePort = 9100;
    Router.bLord.AtomicSet(true);
    const FGuid Boot = Router.GetInstanceId();
    FLordSideSlaveInfo& Slave = Router.SlaveInfos.Add(Router.DSPort);
    Slave.DSPort = Router.DSPort;
    Slave.SlavePort = Router.TsRepPort;
    Slave.SourcePort = Router.LocalSourcePort;
    Slave.Instance = Slave.LordInstance = Boot;
    Slave.Tick();
    TestFalse(TEXT("No implicit registration"), Router.IsLocalSlave(Slave));
    Router.DSBootRegistry.TryRegister(Router.DSPort, Boot, false);
    TestFalse(TEXT("A boot alone cannot replace readiness"), Router.IsLocalSlave(Slave));
    const uint64 Sequence = Router.Registration.BeginRequest();
    TestTrue(TEXT("Confirmed registration"), Router.AcceptLordEnvelope(Boot, Boot, true, Sequence));
    TestTrue(TEXT("Local identity confirmed"), Router.IsLocalSlave(Slave));
    Slave.Instance = TestDS;
    TestFalse(TEXT("Other process uses the socket"), Router.IsLocalSlave(Slave));
    Slave.Instance = Boot;
    Slave.SourcePort++;
    TestFalse(TEXT("Source-port mismatch disables fast path"), Router.IsLocalSlave(Slave));
    Slave.SourcePort = Router.LocalSourcePort;

    FTsRepRouterRoute Route = MakeRoute(TEXT("203.0.113.41"));
    Route.DSInstance = Boot;
    auto Deliver = [&](const FTsRepRouterRoute& Destination)
    {
        FTsRepWriter Body;
        TsRepRouterProtocol::WriteRoute(Body, Destination);
        Body << uint8(HIGH_PRIORITY) << uint8(7);
        FServerSideUniversalData Transfer(RouterTransfer_ClientMessage, Destination.DSPort,
            FNetworkGUID(), Body.GetData(), Body.GetDataSize());
        return Router.RelayLocalClientTransfer(Transfer);
    };
    TestTrue(TEXT("Local reply reaches normal scheduler"), Deliver(Route));
    TestEqual(TEXT("One reply charged to client queue"), Router.PendingClientMessageCount.Load(), 1);
    --Route.EndpointGeneration;
    --Route.WireSessionId;
    Deliver(Route);
    TestEqual(TEXT("Stale generation cannot enqueue"), Router.PendingClientMessageCount.Load(), 1);

    const uint8 Datagram[] = {uint8(RouterMsg_ClientMessage), 4, 6, 8};
    TestTrue(TEXT("Inbound bytes queued"), Router.QueueLocalClientPacket(Route.Endpoint, Datagram, sizeof(Datagram)));
    TArray<uint8> Packet;
    if (!TestTrue(TEXT("One local packet available"), Router.PopLocalClientPacket(Packet))) return false;
    FTsRepReader_RouterData Reader(Packet.GetData(), Packet.Num());
    FTsRepEndpointKey From;
    ERouterMsgType Kind;
    TestTrue(TEXT("Standard envelope is readable"), Reader.ExtractData(From, Kind));
    TestTrue(TEXT("Preserves source and boot IDs"), From == Route.Endpoint &&
        Reader.Instance == Boot && Reader.LordInstance == Boot && Kind == RouterMsg_ClientMessage);
    TestTrue(TEXT("Preserves every public byte including trailer"),
        Packet.Num() == int32(RouterEndpointEnvelopeBytes + sizeof(Datagram)) &&
        FMemory::Memcmp(Packet.GetData() + RouterEndpointEnvelopeBytes, Datagram, sizeof(Datagram)) == 0);
    TestFalse(TEXT("Only one delivery"), Router.PopLocalClientPacket(Packet));
    Router.Registration.LastAckSeconds -= 30.0;
    TestFalse(TEXT("An expired lease disables the relay"), Router.IsLocalSlave(Slave));
    Router.Stop();
    TestFalse(TEXT("Shutdown closes admission"), Router.QueueLocalClientPacket(Route.Endpoint, Datagram, sizeof(Datagram)));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepRouterProtocolDispatchTest,
    "RepMultiThreads.Router.Protocol.ProductionDispatch",
    EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepRouterProtocolDispatchTest::RunTest(const FString& Parameters)
{
    FTsRepRouterRunnable Router;
    Router.Init(); // No runnable or socket is started; exercise the real dispatcher in isolation.
    FTsRepEndpointKey LocalSource,PublicSource;
    FTsRepEndpointKey::Parse(TEXT("::ffff:127.0.0.1"),9001,LocalSource,true);
    FTsRepEndpointKey::Parse(TEXT("2001:db8::51"),9001,PublicSource);
    auto Dispatch = [&](const FTsRepWriter& Writer, const FTsRepEndpointKey& Source)
    {
        FTsRepReader Reader(Writer.GetData(),Writer.GetDataSize(),false);
        ERouterMsgType Kind;
        Reader << Kind;
        Router.ProcessRouterMessage(Kind,Reader,Source,Writer.GetData(),Writer.GetDataSize());
    };
    FTsRepWriter Registration;
    WriteRegistration(Registration);
    Dispatch(Registration,PublicSource);
    TestEqual(TEXT("Public sources cannot register process-local Slaves"),Router.SlaveInfos.Num(),0);
    FTsRepWriter UnregisteredData;
    TsRepRouterProtocol::WriteSlaveHeader(UnregisteredData,RouterMsg_SlaveUniversalData,7001,7002,TestDS,Router.GetInstanceId());
    WriteClientRecord(UnregisteredData,MakeRoute(TEXT("203.0.113.41")));
    Dispatch(UnregisteredData,LocalSource);
    TestEqual(TEXT("Universal traffic cannot implicitly register a slave"),Router.SlaveInfos.Num(),0);
    Dispatch(Registration,LocalSource);
    TestEqual(TEXT("Mapped loopback plus compatible registration installs one slave"),Router.SlaveInfos.Num(),1);
    if (!Router.SlaveInfos.Contains(7001))
    {
        Router.Stop(); Router.DoStop();
        return false;
    }
    TestEqual(TEXT("Registration consumes the proper body and preserves client count"),Router.SlaveInfos[7001].NumClients,uint16(3));
    TestEqual(TEXT("Observed sending port is pinned"),Router.SlaveInfos[7001].SourcePort,LocalSource.Port);
    Router.SlaveInfos[7001].Liveness.RecordActivity(FPlatformTime::Seconds()-100);
    Dispatch(Registration,LocalSource);
    TestFalse(TEXT("Duplicate registration cannot revive an expired DS lease"),Router.SlaveInfos[7001].IsSlaveAlive(FPlatformTime::Seconds()));
    Dispatch(UnregisteredData,LocalSource);
    TestEqual(TEXT("Expired registration cannot authorize data after its duplicate"),Router.PendingClientMessageCount.Load(),0);
    FTsRepWriter FreshRegistration;
    WriteRegistration(FreshRegistration,TestDS,2);
    Dispatch(FreshRegistration,LocalSource);
    TestTrue(TEXT("Fresh registration sequence recovers the current DS lease"),Router.SlaveInfos[7001].IsSlaveAlive(FPlatformTime::Seconds()));
    TestEqual(TEXT("Recovered lease records the new sequence"),Router.SlaveInfos[7001].RegistrationSequence,uint64(2));
    Dispatch(UnregisteredData,LocalSource);
    TestEqual(TEXT("Full typed route reaches real egress queue"),Router.PendingClientMessageCount.Load(),1);
    if (!TestTrue(TEXT("Valid production record installs its route"),Router.SlaveInfos[7001].Routes.Contains(41)))
    {
        Router.Stop(); Router.DoStop();
        return false;
    }
    TestTrue(TEXT("Dispatcher retains endpoint from authenticated DS route"),Router.SlaveInfos[7001].Routes[41].Endpoint == MakeRoute(TEXT("203.0.113.41")).Endpoint);

    FTsRepWriter OldLordData;
    TsRepRouterProtocol::WriteSlaveHeader(OldLordData,RouterMsg_SlaveUniversalData,7001,7002,TestDS,TestLord);
    WriteClientRecord(OldLordData,MakeRoute(TEXT("2001:db8::41")));
    Dispatch(OldLordData,LocalSource);
    TestEqual(TEXT("Cached predecessor Lord readiness cannot authorize data on replacement"),Router.PendingClientMessageCount.Load(),1);
    FTsRepEndpointKey OtherPort=LocalSource;
    OtherPort.Port++;
    Dispatch(UnregisteredData,OtherPort);
    TestEqual(TEXT("A different process-local UDP source cannot inject traffic"),Router.PendingClientMessageCount.Load(),1);

    auto& Routes = Router.SlaveInfos[7001].Routes;
    const FTsRepRouterRoute BaseRoute = MakeRoute(TEXT("203.0.113.41"));
    for (int32 Index=1; Index <= TsRepRouterProtocol::MaxRoutesPerSlave; ++Index)
    {
        FTsRepRouterRoute Route = BaseRoute;
        Route.PlayerId = Index;
        Routes.Add(Route.PlayerId,Route);
    }
    FTsRepRouterRoute OverCapRoute = MakeRoute(TEXT("203.0.113.42"));
    OverCapRoute.PlayerId = TsRepRouterProtocol::MaxRoutesPerSlave+1;
    FTsRepWriter OverCap;
    TsRepRouterProtocol::WriteSlaveHeader(OverCap,RouterMsg_SlaveUniversalData,7001,7002,TestDS,Router.GetInstanceId());
    WriteClientRecord(OverCap,OverCapRoute);
    Router.SlaveInfos[7001].Tick();
    Dispatch(OverCap,LocalSource);
    TestEqual(TEXT("New route identities stop at the exact registry cap"),Routes.Num(),TsRepRouterProtocol::MaxRoutesPerSlave);
    TestEqual(TEXT("Over-cap route cannot consume egress queue capacity"),Router.PendingClientMessageCount.Load(),1);
    FTsRepRouterRoute Remap = MakeRoute(TEXT("2001:db8::41"));
    ++Remap.EndpointGeneration;
    FTsRepWriter AtCapReplacement;
    TsRepRouterProtocol::WriteSlaveHeader(AtCapReplacement,RouterMsg_SlaveUniversalData,7001,7002,TestDS,Router.GetInstanceId());
    WriteClientRecord(AtCapReplacement,Remap);
    Dispatch(AtCapReplacement,LocalSource);
    TestTrue(TEXT("Existing routes can still remap at the registry cap"),Routes[41] == Remap);
    TestEqual(TEXT("Replacement does not grow route registry"),Routes.Num(),TsRepRouterProtocol::MaxRoutesPerSlave);

    const FGuid ReplacementDS(61,62,63,64);
    FTsRepWriter NewRegistration;
    WriteRegistration(NewRegistration,ReplacementDS);
    Dispatch(NewRegistration,OtherPort);
    TestTrue(TEXT("Live predecessor lease cannot be hijacked by another registration"),Router.SlaveInfos[7001].Instance == TestDS);
    Router.SlaveInfos[7001].Liveness.RecordActivity(FPlatformTime::Seconds()-100);
    Dispatch(NewRegistration,OtherPort);
    TestTrue(TEXT("Replacement DS registers after predecessor lease expires"),Router.SlaveInfos[7001].Instance == ReplacementDS);
    TestEqual(TEXT("DS restart retires predecessor routes"),Router.SlaveInfos[7001].Routes.Num(),0);
    Dispatch(Registration,LocalSource);
    TestTrue(TEXT("Delayed predecessor registration cannot replace current DS boot"),Router.SlaveInfos[7001].Instance == ReplacementDS);
    Dispatch(UnregisteredData,LocalSource);
    TestEqual(TEXT("Predecessor data cannot recreate retired routes"),Router.SlaveInfos[7001].Routes.Num(),0);
    Router.SlaveInfos[7001].Liveness.RecordActivity(FPlatformTime::Seconds()-100);
    Dispatch(Registration,LocalSource);
    TestTrue(TEXT("Expired successor still cannot be replaced by a retired boot"),Router.SlaveInfos[7001].Instance == ReplacementDS);
    Router.SlaveInfos.Remove(7001);
    Dispatch(Registration,LocalSource);
    TestEqual(TEXT("Liveness eviction cannot erase predecessor tombstones"),Router.SlaveInfos.Num(),0);
    Router.Stop();
    Router.DoStop();
    TestEqual(TEXT("Stopped router drains owned egress payloads"),Router.PendingClientMessageCount.Load(),0);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepRouterProtocolEgressTest,
    "RepMultiThreads.Router.Protocol.FamilyNeutralEgress",
    EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepRouterProtocolEgressTest::RunTest(const FString& Parameters)
{
    FTsRepRouterRunnable Router;
    Router.Init();
    FString SocketError;
    Router.RouterReceivingSocket = TsRepSocket::CreateBound(FNetworkProtocolTypes::IPv6,0,true,4096,4096,&SocketError);
    if (!TestNotNull(*FString::Printf(TEXT("Isolated Lord send socket (%s)"),*SocketError),Router.RouterReceivingSocket))
    {
        Router.Stop(); Router.DoStop();
        return false;
    }
    Router.bLord.AtomicSet(true);
    FLordSideSlaveInfo& Slave = Router.SlaveInfos.FindOrAdd(7001);
    Slave.Init(7001,7002);
    Slave.Instance = TestDS;
    const uint8 Bytes[] = {0x39,1,2,3,4,5,6,7,8}; // A control-sized, wire-session-bearing reply.

    for (const FName Family : {FNetworkProtocolTypes::IPv4,FNetworkProtocolTypes::IPv6})
    {
        FSocket* Receiver = TsRepSocket::CreateBound(Family,0,false,4096,4096,&SocketError);
        if (!TestNotNull(*FString::Printf(TEXT("Isolated client receive socket (%s)"),*SocketError),Receiver)) continue;
        FTsRepRouterRoute Route = MakeRoute(Family == FNetworkProtocolTypes::IPv4 ? TEXT("127.0.0.1") : TEXT("::1"));
        Route.Endpoint.Port = static_cast<uint16>(Receiver->GetPortNo());
        ++Route.EndpointGeneration;
        Slave.Routes.Add(Route.PlayerId,Route);

        auto QueueBytes = [&](const FTsRepRouterRoute& CapturedRoute, const uint8* Data, int32 Size, bool bLowPriority)
        {
            TArray<uint8> Payload;
            Payload.Append(Data,Size);
            auto& Cache = bLowPriority ? Router.MessageToClientCacheLowPriority : Router.MessageToClientCacheHighPriority;
            auto& Active = bLowPriority ? Router.ActiveLowPriorityClients : Router.ActiveHighPriorityClients;
            Cache.FindOrAdd(CapturedRoute).PushLast(
                FMessageCachedSendToClient(MoveTemp(Payload),FPlatformTime::Seconds()));
            Active.PushLast(CapturedRoute);
            Router.ClientQueueUsage.Add(CapturedRoute,{1,Size});
            Router.PendingClientMessageCount++;
            Router.PendingClientMessageBytes += Size;
        };
        auto Queue = [&](const FTsRepRouterRoute& CapturedRoute)
        {
            QueueBytes(CapturedRoute,Bytes,UE_ARRAY_COUNT(Bytes),false);
        };
        auto Drain = [&](bool bLowPriority = false)
        {
            SIZE_T GlobalBytes = 4096;
            int32 WorkItems = 32;
            bool HitBudget = false;
            ++Router.ClientSendTickId;
            Slave.Tick();
            return Router.ProcessMessagesToClient(
                bLowPriority ? Router.MessageToClientCacheLowPriority : Router.MessageToClientCacheHighPriority,
                bLowPriority ? Router.ActiveLowPriorityClients : Router.ActiveHighPriorityClients,
                4096,32,bLowPriority ? 8192 : 1024,GlobalBytes,WorkItems,HitBudget);
        };
        Queue(Route);
        TestEqual(TEXT("Actual Lord egress sends full reply for either family"),Drain(),SIZE_T(UE_ARRAY_COUNT(Bytes)));
        uint8 Received[32] = {};
        int32 ReadBytes = 0;
        TSharedRef<FInternetAddr> From = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM)->CreateInternetAddr(Family);
        TestTrue(TEXT("Client socket receives the routed reply"),Receiver->Wait(ESocketWaitConditions::WaitForRead,FTimespan::FromSeconds(1)));
        TestTrue(TEXT("Client reads routed reply"),Receiver->RecvFrom(Received,sizeof(Received),ReadBytes,*From));
        TestEqual(TEXT("Typed metadata is removed before public send"),ReadBytes,int32(UE_ARRAY_COUNT(Bytes)));
        TestTrue(TEXT("Public reply bytes preserved exactly"),FMemory::Memcmp(Received,Bytes,UE_ARRAY_COUNT(Bytes)) == 0);

        // Large replication payloads use low priority; the existing high-priority control cap
        // is smaller. Exercise the real scheduler and SendTo path at the public size boundary.
        for (const int32 PayloadSize : {1231,1232})
        {
            TArray<uint8> Payload;
            Payload.SetNumUninitialized(PayloadSize);
            for (int32 Index = 0; Index < PayloadSize; ++Index) Payload[Index] = uint8(Index * 37 + PayloadSize);
            QueueBytes(Route,Payload.GetData(),Payload.Num(),true);
            TestEqual(TEXT("Low-priority scheduler sends the public payload boundary"),Drain(true),SIZE_T(PayloadSize));
            TArray<uint8> BoundaryReceived;
            BoundaryReceived.SetNumZeroed(PayloadSize+1);
            ReadBytes = 0;
            TestTrue(TEXT("Client receives maximum routed payload"),Receiver->Wait(ESocketWaitConditions::WaitForRead,FTimespan::FromSeconds(1)));
            TestTrue(TEXT("Client reads maximum routed payload"),Receiver->RecvFrom(BoundaryReceived.GetData(),BoundaryReceived.Num(),ReadBytes,*From));
            TestEqual(TEXT("Maximum public payload is neither truncated nor enlarged"),ReadBytes,PayloadSize);
            TestTrue(TEXT("Maximum routed bytes preserved exactly"),FMemory::Memcmp(BoundaryReceived.GetData(),Payload.GetData(),PayloadSize) == 0);
            TestEqual(TEXT("Boundary send releases message ownership"),Router.PendingClientMessageCount.Load(),0);
            TestEqual(TEXT("Boundary send releases byte ownership"),Router.PendingClientMessageBytes.Load(),int64(0));
        }

        Queue(Route);
        FTsRepRouterRoute Successor = Route;
        ++Successor.PrimarySessionToken;
        ++Successor.WireSessionId;
        Slave.Routes.Add(Successor.PlayerId,Successor);
        TestEqual(TEXT("Delayed egress cannot target successor session at the reused endpoint"),Drain(),SIZE_T(0));
        uint32 PendingBytes = 0;
        TestFalse(TEXT("Rejected stale work emitted no UDP packet"),Receiver->HasPendingData(PendingBytes));
        TestEqual(TEXT("Stale drop releases exact queue ownership"),Router.PendingClientMessageCount.Load(),0);
        Receiver->Close();
        ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM)->DestroySocket(Receiver);
    }
    Router.Stop(); Router.DoStop();

    // Two simultaneously active DS namespaces may use every same numeric player/session
    // value. Exercise production dispatch, FIFO admission and UDP scheduling together;
    // a standalone TMap-key check cannot catch an accidental player-only runtime lookup.
    FTsRepRouterRunnable SharedRouter;
    SharedRouter.Init();
    SharedRouter.bLord.AtomicSet(true);
    FSocket* ReceiverA = nullptr;
    FSocket* ReceiverB = nullptr;
    FSocket* InternalReplies = nullptr;
    ON_SCOPE_EXIT
    {
        SharedRouter.Stop(); SharedRouter.DoStop();
        for (FSocket* Socket : {ReceiverA,ReceiverB,InternalReplies})
            if (Socket) { Socket->Close(); ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM)->DestroySocket(Socket); }
    };
    SharedRouter.RouterReceivingSocket = TsRepSocket::CreateBound(FNetworkProtocolTypes::IPv6,0,true,4096,4096,&SocketError);
    ReceiverA = TsRepSocket::CreateBound(FNetworkProtocolTypes::IPv4,0,false,4096,4096,&SocketError);
    ReceiverB = TsRepSocket::CreateBound(FNetworkProtocolTypes::IPv6,0,false,4096,4096,&SocketError);
    InternalReplies = TsRepSocket::CreateBound(FNetworkProtocolTypes::IPv4,0,false,4096,4096,&SocketError);
    if (!TestTrue(*FString::Printf(TEXT("Same-ID two-DS isolated sockets (%s)"),*SocketError),
        SharedRouter.RouterReceivingSocket && ReceiverA && ReceiverB && InternalReplies)) return false;
    const uint16 ReplyPort = static_cast<uint16>(InternalReplies->GetPortNo());
    FTsRepRouterRoute RouteA = MakeRoute(TEXT("127.0.0.1"),8101);
    FTsRepRouterRoute RouteB = MakeRoute(TEXT("::1"),8102);
    RouteB.DSInstance = FGuid(71,72,73,74);
    RouteA.Endpoint.Port = static_cast<uint16>(ReceiverA->GetPortNo());
    RouteB.Endpoint.Port = static_cast<uint16>(ReceiverB->GetPortNo());
    FTsRepEndpointKey SourceA, SourceB;
    FTsRepEndpointKey::Parse(TEXT("127.0.0.1"),9101,SourceA,true);
    FTsRepEndpointKey::Parse(TEXT("127.0.0.1"),9102,SourceB,true);
    auto Dispatch = [&](const FTsRepWriter& Writer, const FTsRepEndpointKey& Source)
    {
        FTsRepReader Reader(Writer.GetData(),Writer.GetDataSize(),false);
        ERouterMsgType Kind;
        Reader << Kind;
        SharedRouter.ProcessRouterMessage(Kind,Reader,Source,Writer.GetData(),Writer.GetDataSize());
    };
    auto Register = [&](const FTsRepRouterRoute& Route, const FTsRepEndpointKey& Source)
    {
        FTsRepWriter Writer;
        TsRepRouterProtocol::WriteSlaveHeader(Writer,RouterMsg_SlaveHeartbeat,Route.DSPort,ReplyPort,Route.DSInstance,FGuid());
        Writer << uint64(1) << uint16(1);
        Dispatch(Writer,Source);
    };
    auto Queue = [&](const FTsRepRouterRoute& Route, const FTsRepEndpointKey& Source, uint8 Tag)
    {
        FTsRepWriter Writer;
        TsRepRouterProtocol::WriteSlaveHeader(Writer,RouterMsg_SlaveUniversalData,
            Route.DSPort,ReplyPort,Route.DSInstance,SharedRouter.GetInstanceId());
        const FNetworkGUID NetGUID;
        Writer << RouterTransfer_ClientMessage << Route.DSPort << NetGUID;
        TsRepRouterProtocol::WriteRoute(Writer,Route);
        Writer << uint8(HIGH_PRIORITY);
        for (int32 Index=0; Index<9; ++Index) Writer << uint8(Tag+Index);
        Dispatch(Writer,Source);
    };
    auto DrainShared = [&]()
    {
        for (auto& Pair : SharedRouter.SlaveInfos) Pair.Value.Tick();
        // The real tick drains all producer FIFOs and applies the shared scheduler budgets.
        // This isolated object has no local DSPort, so it sends no periodic registration.
        SharedRouter.SlaveTick();
    };
    auto ReceiveTagged = [&](FSocket* Socket, uint8 Tag)
    {
        uint8 Received[10] = {};
        int32 Count=0;
        auto From = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM)->CreateInternetAddr(Socket->GetProtocol());
        if (!TestTrue(TEXT("Correct DS client receives routed packet"),
            Socket->Wait(ESocketWaitConditions::WaitForRead,FTimespan::FromSeconds(1))) ||
            !TestTrue(TEXT("Correct DS client reads routed packet"),Socket->RecvFrom(Received,sizeof(Received),Count,*From)) ||
            !TestEqual(TEXT("Same-ID routed payload length"),Count,9)) return false;
        bool bMatches=true;
        for (int32 Index=0; Index<9; ++Index) bMatches &= Received[Index] == uint8(Tag+Index);
        return TestTrue(TEXT("Same-ID client receives only its DS payload"),bMatches);
    };
    Register(RouteA,SourceA);
    Register(RouteB,SourceB);
    if (!TestTrue(TEXT("Both DSs are registered simultaneously"),
        SharedRouter.SlaveInfos.Contains(RouteA.DSPort) && SharedRouter.SlaveInfos.Contains(RouteB.DSPort))) return false;
    TestEqual(TEXT("The two DSs intentionally reuse PlayerId"),RouteA.PlayerId,RouteB.PlayerId);
    Queue(RouteA,SourceA,0xA1);
    Queue(RouteB,SourceB,0xB1);
    TestEqual(TEXT("Same-ID routes consume separate queue records"),SharedRouter.PendingClientMessageCount.Load(),2);
    if (!TestTrue(TEXT("Each DS owns its full route tuple"),
        SharedRouter.SlaveInfos[RouteA.DSPort].Routes.FindRef(RouteA.PlayerId) == RouteA &&
        SharedRouter.SlaveInfos[RouteB.DSPort].Routes.FindRef(RouteB.PlayerId) == RouteB)) return false;
    DrainShared();
    TestEqual(TEXT("Both DS namespaces drain in the same scheduler tick"),SharedRouter.PendingClientMessageCount.Load(),0);
    if (!ReceiveTagged(ReceiverA,0xA1) || !ReceiveTagged(ReceiverB,0xB1)) return false;

    Queue(RouteA,SourceA,0xA2); // Hold predecessor A traffic while its DS instance is replaced.
    Queue(RouteB,SourceB,0xB2);
    SharedRouter.SlaveInfos[RouteA.DSPort].Liveness.RecordActivity(FPlatformTime::Seconds()-100);
    FTsRepRouterRoute SuccessorA = RouteA;
    SuccessorA.DSInstance = FGuid(81,82,83,84);
    Register(SuccessorA,SourceA);
    TestTrue(TEXT("DS A replacement retires its previous boot"),SharedRouter.DSBootRegistry.RetiredBoots.Contains(RouteA.DSInstance));
    TestTrue(TEXT("Replacing DS A preserves DS B route and boot"),
        SharedRouter.SlaveInfos[RouteB.DSPort].Instance == RouteB.DSInstance &&
        SharedRouter.SlaveInfos[RouteB.DSPort].Routes.FindRef(RouteB.PlayerId) == RouteB);
    Queue(SuccessorA,SourceA,0xA3);
    DrainShared();
    TestEqual(TEXT("DS A stale work drops while successor A and unchanged B drain"),SharedRouter.PendingClientMessageCount.Load(),0);
    if (!ReceiveTagged(ReceiverA,0xA3) || !ReceiveTagged(ReceiverB,0xB2)) return false;
    uint32 Pending=0;
    TestFalse(TEXT("Old DS A packet is never sent to its reused client endpoint"),ReceiverA->HasPendingData(Pending));
    TestFalse(TEXT("DS B receives no DS A or duplicate packet"),ReceiverB->HasPendingData(Pending));

    Queue(SuccessorA,SourceA,0xA4);
    Queue(RouteB,SourceB,0xB3);
    SharedRouter.SlaveInfos[RouteA.DSPort].Liveness.RecordActivity(FPlatformTime::Seconds()-100);
    SharedRouter.LordHeartbeatTick();
    TestFalse(TEXT("Expired DS A is removed by the production sweep"),SharedRouter.SlaveInfos.Contains(RouteA.DSPort));
    TestTrue(TEXT("Retiring DS A leaves DS B registered"),SharedRouter.SlaveInfos.Contains(RouteB.DSPort));
    DrainShared();
    TestEqual(TEXT("Retired A work cannot suppress live B work"),SharedRouter.PendingClientMessageCount.Load(),0);
    if (!ReceiveTagged(ReceiverB,0xB3)) return false;
    TestFalse(TEXT("Retired DS A emits no late public packet"),ReceiverA->HasPendingData(Pending));
    TestEqual(TEXT("Both namespaces release all queue items"),SharedRouter.PendingClientMessageCount.Load(),0);
    TestEqual(TEXT("Both namespaces release all queue bytes"),SharedRouter.PendingClientMessageBytes.Load(),int64(0));
    return true;
}

#endif
