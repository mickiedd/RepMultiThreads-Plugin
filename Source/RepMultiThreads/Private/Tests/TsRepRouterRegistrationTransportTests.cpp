// Copyright 2026 Mickie Zhou. All Rights Reserved.

#if WITH_DEV_AUTOMATION_TESTS

#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"
#include "TsRepProtocal.h"
#include "TsRepRouter.h"
#include "TsRepSocket.h"
#include "Sockets.h"
#include "SocketSubsystem.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepRouterRegistrationTransportTest,
    "RepMultiThreads.Router.Protocol.RegistrationTransportRestart",
    EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepRouterRegistrationTransportTest::RunTest(const FString& Parameters)
{
    // Transport integration: real UDP and production registration/ACK serialization, without
    // starting the global router or claiming this is a separate-process restart acceptance run.
    // Every socket uses an ephemeral test-owned port; an active shared Lord is never touched.
    FTsRepRouterRunnable FirstLord, ReplacementLord, Slave, SuccessorSlave;
    FirstLord.Init(); ReplacementLord.Init(); Slave.Init(); SuccessorSlave.Init();
    ISocketSubsystem* Subsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    FSocket* LegacyOwner = nullptr;
    FSocket* ReplySocket = nullptr;
    FSocket* CompetingOwner = nullptr;
    auto CloseSocket = [Subsystem](FSocket*& Socket)
    {
        if (Socket) { Socket->Close(); Subsystem->DestroySocket(Socket); Socket = nullptr; }
    };
    ON_SCOPE_EXIT
    {
        FirstLord.Stop(); FirstLord.DoStop();
        ReplacementLord.Stop(); ReplacementLord.DoStop();
        Slave.Stop(); Slave.DoStop();
        SuccessorSlave.Stop(); SuccessorSlave.DoStop();
        CloseSocket(LegacyOwner); CloseSocket(ReplySocket); CloseSocket(CompetingOwner);
    };

    FString SocketError;
    auto Create = [&](FName Family, uint16 Port, bool bDualStack)
    {
        SocketError.Reset();
        FSocket* Socket = TsRepSocket::CreateBound(Family,Port,bDualStack,65536,65536,&SocketError);
        TestNotNull(*FString::Printf(TEXT("Create isolated %s UDP socket on %u (%s)"),
            *Family.ToString(),Port,*SocketError),Socket);
        return Socket;
    };
    LegacyOwner = Create(FNetworkProtocolTypes::IPv6,0,true);
    ReplySocket = Create(FNetworkProtocolTypes::IPv4,0,false);
    Slave.SlaveSendingSocket = Create(FNetworkProtocolTypes::IPv4,0,false);
    SuccessorSlave.SlaveSendingSocket = Create(FNetworkProtocolTypes::IPv4,0,false);
    if (!LegacyOwner || !ReplySocket || !Slave.SlaveSendingSocket || !SuccessorSlave.SlaveSendingSocket)
        return false;

    const uint16 LordPort = static_cast<uint16>(LegacyOwner->GetPortNo());
    const uint16 ReplyPort = static_cast<uint16>(ReplySocket->GetPortNo());
    constexpr uint16 DSPort = 7001;
    FTsRepEndpointKey LordEndpoint, ReplyEndpoint;
    if (!TestTrue(TEXT("Canonical IPv4 loopback destination"),
        FTsRepEndpointKey::Parse(TEXT("127.0.0.1"),LordPort,LordEndpoint,true)) ||
        !TestTrue(TEXT("Canonical IPv4 reply destination"),
        FTsRepEndpointKey::Parse(TEXT("127.0.0.1"),ReplyPort,ReplyEndpoint,true))) return false;
    Slave.LordRouterAddress = TsRepSocket::Destination(LordEndpoint,FNetworkProtocolTypes::IPv4);
    SuccessorSlave.LordRouterAddress = TsRepSocket::Destination(LordEndpoint,FNetworkProtocolTypes::IPv4);
    if (!TestTrue(TEXT("Both Slaves can address the isolated Lord"),
        Slave.LordRouterAddress.IsValid() && SuccessorSlave.LordRouterAddress.IsValid())) return false;

    auto Receive = [&](FSocket* Socket, TArray<uint8>& Bytes, FTsRepEndpointKey& Source)
    {
        Bytes.SetNumUninitialized(512);
        auto Address = Subsystem->CreateInternetAddr(Socket->GetProtocol());
        int32 BytesRead = 0;
        if (!TestTrue(TEXT("UDP datagram arrives within the bounded wait"),
            Socket->Wait(ESocketWaitConditions::WaitForRead,FTimespan::FromSeconds(1))) ||
            !TestTrue(TEXT("UDP datagram is read"),Socket->RecvFrom(Bytes.GetData(),Bytes.Num(),BytesRead,*Address)))
            return false;
        Bytes.SetNum(BytesRead);
        return TestTrue(TEXT("Observed UDP source canonicalizes"),
            FTsRepEndpointKey::FromInternetAddr(*Address,Source,true));
    };
    auto Send = [&](FSocket* Socket, const FTsRepEndpointKey& Destination, const TArray<uint8>& Bytes)
    {
        auto Address = TsRepSocket::Destination(Destination,Socket->GetProtocol());
        int32 BytesSent = 0;
        return TestTrue(TEXT("UDP replay destination is representable"),Address.IsValid()) &&
            TestTrue(TEXT("UDP datagram sends"),Socket->SendTo(Bytes.GetData(),Bytes.Num(),BytesSent,*Address)) &&
            TestEqual(TEXT("UDP datagram sends without truncation"),BytesSent,Bytes.Num());
    };
    auto Dispatch = [&](FTsRepRouterRunnable& Lord, const TArray<uint8>& Bytes, const FTsRepEndpointKey& Source)
    {
        FTsRepReader Reader(Bytes.GetData(),Bytes.Num(),false);
        ERouterMsgType Kind = static_cast<ERouterMsgType>(0xff);
        Reader << Kind;
        Lord.ProcessRouterMessage(Kind,Reader,Source,Bytes.GetData(),Bytes.Num());
    };
    auto Register = [&](FTsRepRouterRunnable& RegisteringSlave, FSocket* Receiver,
        TArray<uint8>& Bytes, FTsRepEndpointKey& Source)
    {
        RegisteringSlave.PushPortToLord(DSPort,ReplyPort,3);
        RegisteringSlave.ProcessLordPortRegistration();
        return Receive(Receiver,Bytes,Source);
    };
    auto AcceptAck = [&](FTsRepRouterRunnable& RegisteringSlave, const TArray<uint8>& Bytes,
        const FTsRepEndpointKey& Source, const FGuid& ExpectedLord, uint64 ExpectedSequence)
    {
        // The production receive path checks socket source before parsing. Use this test's
        // actual selected port rather than the process-wide shared-router default.
        if (!TestTrue(TEXT("ACK came from the canonical isolated Lord socket"),Source == LordEndpoint))
            return false;
        FTsRepReader_RouterData Reader(Bytes.GetData(),Bytes.Num());
        FTsRepEndpointKey Endpoint;
        ERouterMsgType Kind;
        if (!TestTrue(TEXT("Production ACK envelope parses"),Reader.ExtractData(Endpoint,Kind)) ||
            !TestTrue(TEXT("Registration ACK is control data"),Endpoint == FTsRepEndpointKey()) ||
            !TestEqual(TEXT("Registration ACK kind"),Kind,RouterMsg_SlaveHeartbeat) ||
            !TestEqual(TEXT("Registration ACK body has exact length"),Reader.GetSizeLeft(),SIZE_T(sizeof(uint64)+sizeof(uint16))))
            return false;
        uint64 Sequence = 0;
        uint16 Clients = 0;
        Reader << Sequence << Clients;
        if (!TestTrue(TEXT("ACK targets the requesting DS boot"),Reader.Instance == RegisteringSlave.GetInstanceId()) ||
            !TestTrue(TEXT("ACK identifies its Lord boot"),Reader.LordInstance == ExpectedLord) ||
            !TestEqual(TEXT("ACK preserves the request sequence"),Sequence,ExpectedSequence) ||
            !TestEqual(TEXT("ACK reports the installed client count"),Clients,uint16(3))) return false;
        return RegisteringSlave.AcceptLordEnvelope(Reader.Instance,Reader.LordInstance,true,Sequence);
    };

    CompetingOwner = TsRepSocket::CreateBound(FNetworkProtocolTypes::IPv6,LordPort,true,65536,65536,&SocketError);
    if (!TestNull(TEXT("A live legacy owner excludes another Lord on the same UDP port"),CompetingOwner)) return false;
    TArray<uint8> Request, Reply;
    FTsRepEndpointKey RequestSource, ReplySource;
    if (!Register(Slave,LegacyOwner,Request,RequestSource)) return false;
    TestFalse(TEXT("Sending registration alone never grants readiness"),Slave.IsReady());

    // Simulate the exact old packed-prefix ACK shape; no old executable is needed to prove
    // that receiving its bytes from the correct bound port still cannot authorize new traffic.
    FTsRepWriter LegacyAck;
    const uint64 PackedEndpoint = 0;
    const uint16 NumClients = 3;
    LegacyAck << PackedEndpoint << RouterMsg_SlaveHeartbeat << NumClients;
    Reply.Append(LegacyAck.GetBuffer(),LegacyAck.GetDataSize());
    if (!Send(LegacyOwner,ReplyEndpoint,Reply) || !Receive(ReplySocket,Reply,ReplySource)) return false;
    TestTrue(TEXT("Legacy reply really came from the selected owner"),ReplySource == LordEndpoint);
    FTsRepReader_RouterData LegacyReader(Reply.GetData(),Reply.Num());
    FTsRepEndpointKey LegacyEndpoint;
    ERouterMsgType LegacyKind;
    TestFalse(TEXT("Old Lord envelope fails closed"),LegacyReader.ExtractData(LegacyEndpoint,LegacyKind));
    TestFalse(TEXT("Old Lord cannot make the new Slave ready"),Slave.IsReady());

    CloseSocket(LegacyOwner);
    FirstLord.RouterReceivingSocket = Create(FNetworkProtocolTypes::IPv6,LordPort,true);
    if (!FirstLord.RouterReceivingSocket || !Register(Slave,FirstLord.RouterReceivingSocket,Request,RequestSource)) return false;
    Dispatch(FirstLord,Request,RequestSource);
    const auto* FirstRegistration = FirstLord.SlaveInfos.Find(DSPort);
    if (!TestNotNull(TEXT("Production dispatch installs the DS registration"),FirstRegistration)) return false;
    TestEqual(TEXT("Lord pins the actual sending socket port"),FirstRegistration->SourcePort,
        static_cast<uint16>(Slave.SlaveSendingSocket->GetPortNo()));
    TestTrue(TEXT("Mapped IPv4 ingress is canonical loopback"),RequestSource.IsIPv4());
    if (!Receive(ReplySocket,Reply,ReplySource) ||
        !TestTrue(TEXT("Production registration ACK grants readiness"),AcceptAck(Slave,Reply,ReplySource,FirstLord.GetInstanceId(),2))) return false;
    TestTrue(TEXT("Slave is ready after the real ACK roundtrip"),Slave.IsReady());
    const double OriginalAckTime = Slave.Registration.LastAckSeconds;
    FirstLord.LordHeartbeatTick();
    TestFalse(TEXT("Local heartbeat sweep does not retransmit an already acknowledged registration"),
        ReplySocket->Wait(ESocketWaitConditions::WaitForRead,FTimespan::FromMilliseconds(50)));
    TestEqual(TEXT("Local sweep cannot renew Slave readiness"),Slave.Registration.LastAckSeconds,OriginalAckTime);

    // Capture request 3, then receive but hold old-Lord ACK 4. After replacement accepts
    // request 3, ACK 4 is newer numerically: the retired boot guard must reject it anyway.
    TArray<uint8> ReorderedRequest, DelayedAck;
    FTsRepEndpointKey ReorderedSource, DelayedAckSource;
    if (!Register(Slave,FirstLord.RouterReceivingSocket,ReorderedRequest,ReorderedSource) ||
        !Register(Slave,FirstLord.RouterReceivingSocket,Request,RequestSource)) return false;
    Dispatch(FirstLord,Request,RequestSource);
    if (!Receive(ReplySocket,DelayedAck,DelayedAckSource)) return false;
    FirstLord.Stop(); FirstLord.DoStop();
    Slave.Registration.LastAckSeconds -= TsRepRouterProtocol::RegistrationLeaseSeconds+1;
    TestFalse(TEXT("Lost Lord expires Slave readiness"),Slave.IsReady());

    ReplacementLord.RouterReceivingSocket = Create(FNetworkProtocolTypes::IPv6,LordPort,true);
    if (!ReplacementLord.RouterReceivingSocket) return false;
    TestFalse(TEXT("Replacement data cannot grant readiness before registration"),
        Slave.AcceptLordEnvelope(Slave.GetInstanceId(),ReplacementLord.GetInstanceId(),false));
    if (!Send(Slave.SlaveSendingSocket,LordEndpoint,ReorderedRequest) ||
        !Receive(ReplacementLord.RouterReceivingSocket,Request,RequestSource)) return false;
    Dispatch(ReplacementLord,Request,RequestSource);
    if (!Receive(ReplySocket,Reply,ReplySource) ||
        !TestTrue(TEXT("Replacement's production ACK completes re-registration"),
            AcceptAck(Slave,Reply,ReplySource,ReplacementLord.GetInstanceId(),3))) return false;
    if (!Send(ReplacementLord.RouterReceivingSocket,ReplyEndpoint,DelayedAck) ||
        !Receive(ReplySocket,Reply,ReplySource)) return false;
    TestFalse(TEXT("Delayed higher-sequence old-Lord ACK cannot resurrect the retired Lord"),
        AcceptAck(Slave,Reply,ReplySource,FirstLord.GetInstanceId(),4));
    TestTrue(TEXT("Rejected old ACK leaves the replacement Lord selected"),
        Slave.Registration.LordInstance == ReplacementLord.GetInstanceId());
    TestEqual(TEXT("Rejected old ACK cannot advance the accepted sequence"),Slave.Registration.AcceptedSequence,uint64(3));
    if (!Register(Slave,ReplacementLord.RouterReceivingSocket,Request,RequestSource)) return false;
    Dispatch(ReplacementLord,Request,RequestSource);
    if (!Receive(ReplySocket,Reply,ReplySource) ||
        !TestTrue(TEXT("Current Lord still renews readiness after stale ACK rejection"),
            AcceptAck(Slave,Reply,ReplySource,ReplacementLord.GetInstanceId(),5))) return false;

    auto* CurrentRegistration = ReplacementLord.SlaveInfos.Find(DSPort);
    if (!TestNotNull(TEXT("Replacement retains the registered DS"),CurrentRegistration)) return false;
    if (!Register(SuccessorSlave,ReplacementLord.RouterReceivingSocket,Request,RequestSource)) return false;
    Dispatch(ReplacementLord,Request,RequestSource);
    TestFalse(TEXT("Another DS boot cannot replace a live owner or get its ACK"),
        ReplySocket->Wait(ESocketWaitConditions::WaitForRead,FTimespan::FromMilliseconds(50)));
    TestFalse(TEXT("Conflicting DS boot remains non-ready"),SuccessorSlave.IsReady());
    CurrentRegistration->Liveness.RecordActivity(FPlatformTime::Seconds()-100);
    if (!Register(SuccessorSlave,ReplacementLord.RouterReceivingSocket,Request,RequestSource)) return false;
    Dispatch(ReplacementLord,Request,RequestSource);
    if (!Receive(ReplySocket,Reply,ReplySource) ||
        !TestTrue(TEXT("Successor DS reuses the DSPort only after the predecessor lease expires"),
            AcceptAck(SuccessorSlave,Reply,ReplySource,ReplacementLord.GetInstanceId(),2))) return false;
    if (!Send(Slave.SlaveSendingSocket,LordEndpoint,ReorderedRequest) ||
        !Receive(ReplacementLord.RouterReceivingSocket,Request,RequestSource)) return false;
    Dispatch(ReplacementLord,Request,RequestSource);
    TestFalse(TEXT("Retired DS registration emits no ACK"),
        ReplySocket->Wait(ESocketWaitConditions::WaitForRead,FTimespan::FromMilliseconds(50)));
    const auto* SuccessorRegistration = ReplacementLord.SlaveInfos.Find(DSPort);
    if (!TestNotNull(TEXT("Successor registration remains installed"),SuccessorRegistration)) return false;
    TestTrue(TEXT("Replayed DS registration cannot restore predecessor ownership"),
        SuccessorRegistration->Instance == SuccessorSlave.GetInstanceId());
    TestTrue(TEXT("Successor is ready through the same isolated Lord port"),SuccessorSlave.IsReady());
    return true;
}

#endif
